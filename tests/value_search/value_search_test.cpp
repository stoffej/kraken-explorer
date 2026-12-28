#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "test_env.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

#include "app.h"
#include "core/text.h"
#include <imgui_internal.h>
#include "db/dbc/dbc_parser.h"
#include "ui/frame_cache.h"
#include "ui/value_search.h"

namespace
{

constexpr uint32_t kAngleId = 0x111;
constexpr uint32_t kFlipId = 0x222;

// 0x111 every 20 ms: a 16-bit signed signal x0.01 rising 0..499 then falling 500..1 (1000 frames,
// 0..5 deg). 0x222 in between: byte 0 flips 0/1 every frame (1000 one-sample stretches of value 1).
std::string CandumpLog()
{
    std::string text;
    for (int i = 0; i < 2000; ++i)
    {
        const double seconds = static_cast<double>(i) * 0.01;
        if (i % 2 == 0)
        {
            const int k = i / 2;
            const int raw = k < 500 ? k : 1000 - k;
            text += std::format("({:.6f}) vcan0 {:03X}#{:02X}{:02X}000000000000\n", seconds, kAngleId, raw & 0xFF, raw >> 8);
        }
        else
        {
            text += std::format("({:.6f}) vcan0 {:03X}#{:02X}\n", seconds, kFlipId, (i / 2) & 1);
        }
    }
    return text;
}

constexpr std::string_view kDbc = R"(VERSION ""

NS_:

BS_:

BU_: Kraken

BO_ 273 Tentacle1: 8 Kraken
 SG_ Angle : 0|16@1- (0.01,0) [-180|180] "deg" Kraken

BO_ 546 Flip: 1 Kraken
 SG_ Bit : 0|8@1+ (1,0) [0|1] "" Kraken
)";

// The log as a file view (frame cache under a scratch XDG_CACHE_HOME) or appended live.
struct Fixture
{
    std::filesystem::path dir = std::filesystem::temp_directory_path() / std::format("kraken_value_search_{}", getpid());
    App app;
    std::shared_ptr<CanDb> db = std::make_shared<CanDb>();
    const CanDbMessage* angle_msg = nullptr;
    const CanDbSignal* angle = nullptr;
    const CanDbMessage* flip_msg = nullptr;
    const CanDbSignal* bit = nullptr;

    explicit Fixture(bool file_view)
    {
        REQUIRE(DbcParse(kDbc, *db));
        SetupNetwork net{.name = "Kraken"};
        net.can_dbs.push_back(db);
        app.setup.networks.push_back(std::move(net));
        SetupRebuildCache(app.setup);
        angle_msg = &db->messages.at(kAngleId);
        angle = CanDbFindSignal(*angle_msg, "Angle");
        flip_msg = &db->messages.at(kFlipId);
        bit = CanDbFindSignal(*flip_msg, "Bit");
        const ReplayFile parsed = ReplayParse(CandumpLog(), TraceFileFormat::kCanDump);
        REQUIRE(parsed.frames.size() == 2000);
        if (!file_view)
        {
            TraceAppend(app.trace, parsed.frames);
            return;
        }
        std::filesystem::create_directories(dir);
        TestSetenv("XDG_CACHE_HOME", dir);
        const std::filesystem::path src = dir / "value.log";
        std::ofstream(src, std::ios::binary) << CandumpLog();
        const std::filesystem::path kfc = FrameCachePath(src);
        {
            auto built = FrameCacheBuild(src, kfc, TraceFileFormat::kCanDump);
            REQUIRE(built.has_value());
            FrameCacheClose(*built);
            FrameCacheWaitSaved(); // tests reopen it from disk
        }
        auto cache = FrameCacheOpen(src, kfc);
        REQUIRE(cache.has_value());
        app.trace_file = std::make_shared<FrameCache>(*cache);
        TraceOpenFile(app.trace, app.trace_file->recs, app.trace_file->overflow);
    }

    ~Fixture()
    {
        app.trace_file.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    SignalEntry Entry() const
    {
        return {.label = "Tentacle1.Angle", .network = 0, .raw_id = kAngleId, .can_msg = angle_msg, .can_sig = angle};
    }
};

} // namespace

TEST_CASE("every sample of a value range, in the file view and in the live trace")
{
    for (const bool file_view : {true, false})
    {
        CAPTURE(file_view);
        Fixture fixture(file_view);
        const int64_t first_ts = TraceAt(fixture.app.trace, fixture.app.trace.begin).ts_ns;

        // 2..3 deg: raw 200..300 going up (frames 400..600) and 300..200 going down (1400..1600).
        const ValueResult result = ValueSearchRun(fixture.app, *fixture.angle_msg, *fixture.angle, 2.0, 3.0);
        REQUIRE(result.hits.size() == 202);
        CHECK_FALSE(result.truncated);
        CHECK(result.samples == 1000);
        CHECK(result.seen_min == doctest::Approx(0.0));
        CHECK(result.seen_max == doctest::Approx(5.0));
        CHECK(result.hits[0].index == fixture.app.trace.begin + 400);
        CHECK(result.hits[0].ts_ns == first_ts + 4'000'000'000);
        CHECK(result.hits[0].value == doctest::Approx(2.0));
        CHECK(result.hits[100].index == fixture.app.trace.begin + 600);
        CHECK(result.hits[100].value == doctest::Approx(3.0));
        CHECK(result.hits[101].index == fixture.app.trace.begin + 1400);
        CHECK(result.hits[201].index == fixture.app.trace.begin + 1600);
        CHECK(std::ranges::is_sorted(result.hits, {}, &ValueHit::ts_ns));

        // Open bounds: every sample. Nothing in range: no hit, the range still seen. One value: one hit.
        CHECK(ValueSearchRun(fixture.app, *fixture.angle_msg, *fixture.angle, -1e9, 1e9).hits.size() == 1000);
        const ValueResult none = ValueSearchRun(fixture.app, *fixture.angle_msg, *fixture.angle, 100.0, 200.0);
        CHECK(none.hits.empty());
        CHECK(none.samples == 1000);
        CHECK(none.seen_max == doctest::Approx(5.0));
        CHECK(ValueSearchRun(fixture.app, *fixture.angle_msg, *fixture.angle, 5.0, 5.0).hits.size() == 1);
    }
}

TEST_CASE("the hit cap")
{
    Fixture fixture(true);
    // Bit == 1 on every other 0x222 frame: 500 hits; capped at 5.
    const ValueResult capped = ValueSearchRun(fixture.app, *fixture.flip_msg, *fixture.bit, 1.0, 1.0, 5);
    CHECK(capped.hits.size() == 5);
    CHECK(capped.truncated);
    const ValueResult all = ValueSearchRun(fixture.app, *fixture.flip_msg, *fixture.bit, 1.0, 1.0);
    CHECK(all.hits.size() == 500);
    CHECK_FALSE(all.truncated);
    CHECK(all.hits[1].index - all.hits[0].index == 4); // every other 0x222 frame, 0x111 in between
}

TEST_CASE("the worker scan lands through poll; a newer scan replaces a running one")
{
    Fixture fixture(true);
    ValueSearch v;
    v.signal = fixture.Entry();
    // After a pick: the range only.
    ValueSearchStart(fixture.app, v, -1e9, 1e9, true);
    CHECK(v.job.valid());
    for (int i = 0; i < 500 && !ValueSearchPoll(v); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_FALSE(v.job.valid());
    CHECK(v.from == "0");
    CHECK(v.to == "5");
    CHECK(v.hits.empty());
    CHECK(v.status.starts_with("in the trace: 0 .. 5"));

    // A search: hits and status; starting another at once discards the first.
    ValueSearchStart(fixture.app, v, 2.0, 3.0, false);
    ValueSearchStart(fixture.app, v, 4.0, 5.0, false); // raw 400..500 up (101) and 499..400 down (100)
    for (int i = 0; i < 500 && !ValueSearchPoll(v); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(v.hits.size() == 201);
    CHECK(v.status.starts_with("201 hits"));
    CHECK(v.selected == -1);

    // Live trace: no worker, the result is there at once.
    Fixture live(false);
    ValueSearch value_search;
    value_search.signal = live.Entry();
    ValueSearchStart(live.app, value_search, 2.0, 3.0, false);
    CHECK_FALSE(value_search.job.valid());
    CHECK(value_search.hits.size() == 202);
}

TEST_CASE("a stop ends a scan early with what it had")
{
    Fixture fixture(true);
    const std::vector<uint32_t> list = FrameCacheMessageFrames(*fixture.app.trace_file, fixture.app.setup, fixture.angle_msg);
    REQUIRE(list.size() == 1000);
    std::stop_source stop;
    stop.request_stop();
    std::atomic<uint64_t> progress{0};
    // The stop is checked every 65536 frames, so a 1000-frame list completes; progress ends at the size.
    const ValueResult result = ValueSearchScan(*fixture.app.trace_file, list, *fixture.angle_msg, *fixture.angle, 2.0, 3.0, kValueSearchMaxHits,
                                            stop.get_token(), &progress);
    CHECK(result.hits.size() == 202);
    CHECK(progress == 1000);
}

TEST_CASE("raw patterns: id and data bytes with wildcards")
{
    const auto pattern = RawPatternParse("0x111", "01 ?? FF");
    REQUIRE(pattern.has_value());
    CHECK(pattern->id == 0x111);
    REQUIRE(pattern->bytes.size() == 3);
    CHECK(pattern->bytes[0] == 0x01);
    CHECK_FALSE(pattern->bytes[1].has_value());
    CHECK(pattern->bytes[2] == 0xFF);
    CHECK(RawPatternParse("", "01??FF")->bytes.size() == 3);
    CHECK_FALSE(RawPatternParse("", "")->id.has_value());
    CHECK(RawPatternParse("", "")->bytes.empty());
    CHECK_FALSE(RawPatternParse("zz", "").has_value());
    CHECK_FALSE(RawPatternParse("", "0").has_value());   // half a byte
    CHECK_FALSE(RawPatternParse("", "0G").has_value());
    BusMessage message{.id = 0x111};
    message.data = {0x01, 0x22, 0xFF, 0x00};
    SetLength(message, 4);
    CHECK(RawPatternMatches(*pattern, message));
    CHECK_FALSE(RawPatternMatches(*RawPatternParse("222", "01 ?? FF"), message));
    CHECK_FALSE(RawPatternMatches(*RawPatternParse("", "01 ?? FE"), message));
    CHECK_FALSE(RawPatternMatches(*RawPatternParse("", "01 ?? FF 00 05"), message)); // a set byte past the length
    CHECK(RawPatternMatches(*RawPatternParse("", "01 ?? FF 00 ??"), message));       // a wildcard past it is fine
    CHECK(RawPatternMatches(*RawPatternParse("", "?? ?? ?? 00"), message));
}

TEST_CASE("raw search by id, by data and by both, file view and live")
{
    for (const bool file_view : {true, false})
    {
        CAPTURE(file_view);
        Fixture fixture(file_view);
        // Every 0x222 frame (1000), every 0x222 with byte 0 == 1 (500), that byte over every id (500:
        // the 0x111 frames never have byte 0 == 1 except raw 1 and 257... raw 1 at k=1 and k=999, raw 257
        // at k=257 and k=743 -> 4 more).
        CHECK(RawSearchRun(fixture.app, *RawPatternParse("222", "")).hits.size() == 1000);
        CHECK(RawSearchRun(fixture.app, *RawPatternParse("222", "01")).hits.size() == 500);
        CHECK(RawSearchRun(fixture.app, *RawPatternParse("", "01")).hits.size() == 504);
        CHECK(RawSearchRun(fixture.app, *RawPatternParse("111", "?? 01")).hits.size() == 489); // byte 1 == 1: raw 256..511, up and down
        CHECK(RawSearchRun(fixture.app, *RawPatternParse("333", "")).hits.empty());
        const ValueResult hits = RawSearchRun(fixture.app, *RawPatternParse("222", "01"), 7);
        CHECK(hits.hits.size() == 7);
        CHECK(hits.truncated);
        CHECK(hits.hits[0].index == fixture.app.trace.begin + 3); // frame 3: i = 3 -> (3/2)&1 == 1
    }
}

#include "ui_test.h"
#include "ui/workspace_tabs.h"

TEST_CASE("hits from before a trace clear are dropped: their indices name frames that are gone")
{
    UiTest ui;
    Fixture fixture(false);
    ValueSearch value_search;
    value_search.setup_generation = fixture.app.setup.generation; // as after a pick: a changed setup also clears
    value_search.hits = ValueSearchRun(fixture.app, *fixture.angle_msg, *fixture.angle, 2.0, 3.0).hits;
    REQUIRE(value_search.hits.size() == 202);
    value_search.selected = 3;
    WorkspaceTab tab;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        ImGui::Begin("vs");
        DrawValueSearch(fixture.app, value_search, tab);
        ImGui::End();
        ImGui::EndFrame();
    };
    frame();
    CHECK(value_search.hits.size() == 202); // the trace is unchanged: kept
    TraceClear(fixture.app.trace); // begin jumps past every old index
    frame();
    CHECK(value_search.hits.empty());
    CHECK(value_search.selected == -1);
    CHECK_FALSE(value_search.status.empty());
}

#include <imgui.h>
#include <imgui_internal.h> // FindWindowByName, the popup window's rect

TEST_CASE("a right-click on a hit opens the copy menu: y copies time, value and index tab-separated")
{
    const UiTest ui({800.0f, 600.0f}, true, true);
    Fixture fixture(false);
    ValueSearch value_search;
    value_search.setup_generation = fixture.app.setup.generation;
    value_search.signal = fixture.Entry();
    value_search.hits = ValueSearchRun(fixture.app, *fixture.angle_msg, *fixture.angle, 2.0, 3.0).hits;
    REQUIRE(value_search.hits.size() >= 2);
    WorkspaceTab tab;
    tab.graphs.emplace_back();
    const auto frame = [&]
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({800, 600});
        DrawValueSearch(fixture.app, value_search, tab);
        ImGui::EndFrame();
    };
    frame();
    frame();
    // Row 1's Selectable is "<time>" under PushID(1) in the hits table.
    ImGuiWindow* window = nullptr;
    for (ImGuiWindow* win : ImGui::GetCurrentContext()->Windows)
    {
        if (std::string_view(win->Name).find("Value Search") != std::string_view::npos && !win->ParentWindow)
        {
            window = win;
        }
    }
    REQUIRE(window != nullptr);
    const int row = 1;
    const ImGuiID table = ImHashStr("##hits", 0, window->ID);
    const int64_t first_ts = TraceAt(fixture.app.trace, fixture.app.trace.begin).ts_ns;
    const std::string time = FormatDuration(static_cast<double>(value_search.hits[1].ts_ns - first_ts) / 1e9);
    const ImGuiID id = ImHashStr(time.c_str(), 0, ImHashData(&row, sizeof row, table));
    ImGuiIO& io = ImGui::GetIO();
    bool hovered = false;
    for (float y = 0.0f; !hovered && y < 600.0f; y += 3.0f)
    {
        io.AddMousePosEvent(60.0f, y);
        frame();
        hovered = ImGui::GetCurrentContext()->HoveredId == id;
    }
    REQUIRE(hovered);
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    frame();
    frame();
    CHECK(value_search.vim.yank_menu == 2);
    REQUIRE(value_search.yank_items.size() == 4); // Row, Time, Value, Index
    CHECK(value_search.yank_items[1].text == time);
    CHECK(value_search.selected == -1); // a right-click copies, it does not jump the Log / graph
    ImGui::SetClipboardText("");
    io.AddInputCharacter('y');
    frame();
    const std::string line = ImGui::GetClipboardText();
    CHECK(line == std::format("{}\t{:g}\t{}", time, value_search.hits[1].value, value_search.hits[1].index - fixture.app.trace.begin + 1));
    CHECK(value_search.vim.yank_menu == 0);
}

TEST_CASE("clicking a hit plots its signal when no graph has it, with the trace's history, centred and Y fitted")
{
    const UiTest ui({800.0f, 600.0f}, true, true); // implot: GraphNextColor picks from the colormap
    Fixture fixture(false);
    ValueSearch value_search;
    value_search.setup_generation = fixture.app.setup.generation;
    value_search.signal = fixture.Entry();
    value_search.hits = ValueSearchRun(fixture.app, *fixture.angle_msg, *fixture.angle, 2.0, 3.0).hits;
    REQUIRE(!value_search.hits.empty());
    WorkspaceTab tab;
    tab.graphs.emplace_back(); // the docked Graph, no signals yet
    const auto frame = [&]
    {
        ImGui::NewFrame();
        DrawValueSearch(fixture.app, value_search, tab);
        ImGui::EndFrame();
    };
    frame();

    // No graph has Angle: the click puts it into the tab's graph, no popup, no question.
    ValueSearchHitClicked(fixture.app, value_search, tab, 0);
    CHECK(value_search.selected == 0);
    REQUIRE(tab.graphs.size() == 1);
    GraphState& graph = tab.graphs.front();
    REQUIRE(graph.signals.size() == 1);
    CHECK(graph.signals[0].name == "Angle");
    CHECK(graph.signals[0].backfill);
    frame();
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);

    // The next ingest reads the live trace from its start, so the hit (in the past) is on the
    // curve, the window is centred on it with the cursors there and Y is being fitted.
    GraphIngest(graph, fixture.app);
    CHECK_FALSE(graph.signals[0].backfill);
    CHECK(graph.signals[0].t.size() == 1000); // every Angle frame of the log
    CHECK(graph.start_ns == TraceAt(fixture.app.trace, fixture.app.trace.begin).ts_ns);
    const double hit_t = static_cast<double>(value_search.hits[0].ts_ns - graph.start_ns) * 1e-9;
    CHECK(graph.cursor_on);
    CHECK(graph.cursor_a == doctest::Approx(hit_t));
    CHECK(graph.x_min == doctest::Approx(hit_t - 5.0));
    CHECK(graph.x_max == doctest::Approx(hit_t + 5.0));
    CHECK_FALSE(graph.follow);
    CHECK(graph.fit_y > 0);
    const std::size_t had = graph.signals[0].t.size();
    GraphIngest(graph, fixture.app); // nothing new, nothing re-read
    CHECK(graph.signals[0].t.size() == had);

    // A hit of a signal some graph already plots follows that graph: no new graph, no duplicate.
    ValueSearchHitClicked(fixture.app, value_search, tab, 1);
    CHECK(tab.graphs.size() == 1);
    CHECK(graph.signals.size() == 1);
    CHECK(graph.cursor_a == doctest::Approx(static_cast<double>(value_search.hits[1].ts_ns - graph.start_ns) * 1e-9));

    // A tab with no graph at all gets one.
    WorkspaceTab bare;
    ValueSearchHitClicked(fixture.app, value_search, bare, 0);
    REQUIRE(bare.graphs.size() == 1);
    REQUIRE(bare.graphs[0].signals.size() == 1);
    CHECK(bare.graphs[0].signals[0].name == "Angle");
}
