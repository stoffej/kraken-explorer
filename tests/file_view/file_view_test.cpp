// ui/trace_window + ui/value_search over a loaded file: the Log's file view (vim keys, wheel and
// "Go to" move the page of a mapped frame cache) and Value Search (stretches of a signal's value
// range, a click on one syncs the Log and the Graph). Headless ImGui, no display.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "test_env.h"

#include <chrono>
#include <thread>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <unistd.h>

#include <imgui.h>
#include <imgui_internal.h> // ActivateItemByID, FindWindowByName, ImHash*

#include "app.h"
#include "core/text.h"
#include "db/dbc/dbc_parser.h"
#include "ui_test.h"
#include "ui/frame_cache.h"
#include "ui/graph.h"
#include "ui/trace_window.h"
#include "ui/value_search.h"
#include "ui/workspace_tabs.h"

namespace
{

constexpr int kFrameCount = 2000;      // 0x111 and 0x222 alternate, 10 ms apart: 20 s
constexpr uint32_t kAngleId = 0x111;   // Tentacle1 in the DBC below
constexpr int kAngleFrames = kFrameCount / 2;

// A candump log whose Tentacle1.Angle (16-bit signed, 0.01 deg, bytes 0-1) is a triangle over
// its 1000 frames: raw 0..499 then 500..1, so a value range holds two stretches of the file.
std::string CandumpLog()
{
    std::string s;
    for (int i = 0; i < kFrameCount; ++i)
    {
        const double t = static_cast<double>(i) * 0.01;
        if (i % 2 == 0)
        {
            const int k = i / 2;
            const int raw = k < 500 ? k : 1000 - k;
            s += std::format("({:.6f}) vcan0 {:03X}#{:02X}{:02X}000000000000\n", t, kAngleId, raw & 0xFF, raw >> 8);
        }
        else
        {
            s += std::format("({:.6f}) vcan0 222#{:02X}\n", t, i & 0xFF);
        }
    }
    return s;
}

constexpr std::string_view kTentacleDbc = R"(VERSION ""

NS_:

BS_:

BU_: Kraken

BO_ 273 Tentacle1: 8 Kraken
 SG_ Angle : 0|16@1- (0.01,0) [-180|180] "deg" Kraken
 SG_ Curl : 16|8@1+ (0.5,0) [0|100] "%" Kraken
)";

// The log, its frame cache (built under XDG_CACHE_HOME = the scratch dir, as the app would) and
// an App showing the file, with the DBC in one setup network and one Graph in the tab.
struct FileView
{
    std::filesystem::path dir = std::filesystem::temp_directory_path() / std::format("kraken_file_view_{}", getpid());
    App app;
    WorkspaceTab tab{.title = "Trace", .uid = 1};
    const CanDbMessage* msg = nullptr;
    const CanDbSignal* angle = nullptr;

    FileView()
    {
        std::filesystem::create_directories(dir);
        TestSetenv("XDG_CACHE_HOME", dir);
        const std::filesystem::path src = dir / "two_ids.log";
        std::ofstream(src, std::ios::binary) << CandumpLog();
        const std::filesystem::path kfc = FrameCachePath(src);
        REQUIRE(kfc.string().starts_with(dir.string()));
        {
            auto built = FrameCacheBuild(src, kfc, TraceFileFormat::kCanDump);
            REQUIRE(built.has_value());
            FrameCacheClose(*built);
            FrameCacheWaitSaved(); // tests reopen it from disk
        }
        auto c = FrameCacheOpen(src, kfc);
        REQUIRE(c.has_value());
        // Owns the mapping as replay does: a graph LOD job still running when the test ends keeps
        // it alive until the job is joined with app.
        app.trace_file = std::shared_ptr<const FrameCache>(new FrameCache(*c), [](const FrameCache* p)
        {
            FrameCacheClose(*const_cast<FrameCache*>(p));
            delete p;
        });
        TraceOpenFile(app.trace, app.trace_file->recs, app.trace_file->overflow);
        REQUIRE(TraceSize(app.trace) == kFrameCount);

        auto db = std::make_shared<CanDb>();
        REQUIRE(DbcParse(kTentacleDbc, *db));
        SetupNetwork net{.name = "Kraken"};
        net.can_dbs.push_back(db);
        app.setup.networks.push_back(std::move(net));
        SetupRebuildCache(app.setup);
        msg = &db->messages.at(kAngleId);
        angle = CanDbFindSignal(*msg, "Angle");
        REQUIRE(angle != nullptr);
        tab.graphs.emplace_back();
    }
    ~FileView()
    {
        // Graph LOD jobs hold the mapping: join them, then unmap (Windows cannot delete a mapped file).
        tab.graphs.clear();
        app.workspace.tabs.clear();
        app.trace_file.reset();
        std::filesystem::remove_all(dir);
    }

    TraceWindowState& Log() { return app.trace_windows[tab.uid]; }
    ValueSearch& Search() { return app.value_searches[tab.uid]; }
    SignalEntry Entry() const
    {
        return {.label = "Tentacle1.Angle", .network = 0, .raw_id = kAngleId, .can_msg = msg, .can_sig = angle};
    }

    // One headless frame: Trace (focused on request) above Value Search, the Graph ingesting as
    // DrawGraph would.
    void Frame(bool focus_trace = false)
    {
        ImGui::NewFrame();
        if (focus_trace)
        {
            ImGui::SetNextWindowFocus();
        }
        ImGui::SetNextWindowPos({0.0f, 0.0f});
        ImGui::SetNextWindowSize({1000.0f, 600.0f});
        DrawTraceWindow(app, Log(), tab);
        ImGui::SetNextWindowPos({0.0f, 600.0f});
        ImGui::SetNextWindowSize({1000.0f, 300.0f});
        DrawValueSearch(app, Search(), tab);
        GraphIngest(tab.graphs.front(), app);
        ImGui::EndFrame();
    }
    void Type(std::string_view chars)
    {
        for (const char c : chars)
        {
            ImGui::GetIO().AddInputCharacter(static_cast<ImWchar>(c));
            Frame();
        }
    }
    void Press(ImGuiKey key, bool ctrl = false)
    {
        ImGuiIO& io = ImGui::GetIO();
        if (ctrl)
        {
            io.AddKeyEvent(ImGuiMod_Ctrl, true);
        }
        io.AddKeyEvent(key, true);
        Frame();
        io.AddKeyEvent(key, false);
        if (ctrl)
        {
            io.AddKeyEvent(ImGuiMod_Ctrl, false);
        }
        Frame();
    }
    ImGuiWindow* Window(const char* title) const
    {
        ImGuiWindow* w = ImGui::FindWindowByName(WorkspaceWindowName(tab, title).c_str());
        REQUIRE(w != nullptr);
        return w;
    }
};

} // namespace

TEST_CASE("DBC changes remap a loaded file and rebuild its name filter without reloading")
{
    const UiTest ui({1600, 900}, true, true);
    FileView f;
    TraceWindowState& s = f.Log();
    s.modes[static_cast<int>(TraceTab::kMonitor)] = TraceViewMode::kRolling;
    s.filter.text = "Tentacle1";
    const auto finish_filter = [&]
    {
        TraceWindowUpdate(s, f.app);
        REQUIRE(s.file_filter_result.valid());
        REQUIRE(s.file_filter_result.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        TraceWindowUpdate(s, f.app);
    };
    finish_filter();
    REQUIRE(s.file_filtered.size() == kAngleFrames);
    const auto cache = f.app.trace_file;
    const FrameCacheRec* records = cache->recs.data();
    const auto dbc = f.dir / "replacement.dbc";
    std::ofstream(dbc) << "VERSION \"\"\n\nNS_:\n\nBS_:\n\nBU_: NewECU\n\nBO_ 273 Renamed: 8 NewECU\n"
                         " SG_ Angle : 0|16@1- (0.1,0) [-180|180] \"deg\" NewECU\n";
    REQUIRE(TraceWindowAddDatabases(f.app, 0, {dbc.string()}));
    finish_filter();
    CHECK(s.file_filtered.empty()); // no old-name rows remain
    CHECK(f.app.trace_file == cache);
    CHECK(f.app.trace_file->recs.data() == records);
    CHECK(TraceSize(f.app.trace) == kFrameCount);
    const BusMessage m = TraceAt(f.app.trace, f.app.trace.begin + 400);
    const CanDbMessage* msg = SetupFindCanMessage(f.app.setup, m);
    REQUIRE(msg != nullptr);
    CHECK(msg->name == "Renamed");
    const CanDbSignal* angle = CanDbFindSignal(*msg, "Angle");
    REQUIRE(angle != nullptr);
    CHECK(CanSignalRawToPhysical(*angle, 200) == doctest::Approx(20.0));

    s.filter.text = "Renamed";
    s.filter_dirty = true;
    finish_filter();
    REQUIRE(s.file_filtered.size() == kAngleFrames);
    CHECK(s.file_filtered.front() == 0);
    CHECK(s.file_filtered.back() == kFrameCount - 2);
    s.filter.hidden_nodes.insert("NewECU");
    s.filter_dirty = true;
    finish_filter();
    CHECK(s.file_filtered.empty());
}

TEST_CASE("file view Log: vim keys, the wheel and Go to move the page")
{
    const UiTest ui({1600, 900}, true, true);
    FileView f;
    TraceWindowState& s = f.Log();
    s.modes[static_cast<int>(TraceTab::kMonitor)] = TraceViewMode::kRolling;
    f.Frame();
    f.Frame(true); // both windows exist; the Trace window takes the keys from here on

    // Autoscroll (the default) pins the page to the end of the file.
    REQUIRE(s.autoscroll);
    REQUIRE(s.file_top > 0);
    REQUIRE(s.file_top < kFrameCount);
    const uint64_t end_top = s.file_top;

    f.Type("j"); // first row selected: the page goes to it, reading back stops following
    CHECK(s.selected == 0);
    CHECK(s.file_top == 0);
    CHECK_FALSE(s.autoscroll);

    f.Press(ImGuiKey_D, true); // half a page down: the selection moves, the page keeps it visible
    CHECK(s.selected > 0);
    CHECK(s.file_top <= static_cast<uint64_t>(s.selected));
    CHECK(static_cast<uint64_t>(s.selected) < s.file_top + end_top); // within a page below the top

    f.Type("G"); // last row: autoscroll again, the page at the end
    CHECK(s.selected == kFrameCount - 1);
    CHECK(s.autoscroll);
    CHECK(s.file_top == end_top);

    f.Type("gg");
    CHECK(s.selected == 0);
    CHECK(s.file_top == 0);
    CHECK_FALSE(s.autoscroll);

    // One wheel notch over the table scrolls three rows.
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(500.0f, 400.0f);
    f.Frame();
    io.AddMouseWheelEvent(0.0f, -1.0f);
    f.Frame();
    CHECK(s.file_top == 3);

    // "Go to": the InputText "##goto" sits under the Monitor tab item (PushID 0) of "##trace_tabs".
    ImGuiWindow* w = f.Window("Trace");
    const ImGuiID tab_bar = ImHashStr("##trace_tabs", 0, w->ID);
    const ImGuiID monitor = ImHashStr("Monitor", 0, tab_bar);
    const int zero = 0;
    const ImGuiID goto_id = ImHashStr("##goto", 0, ImHashData(&zero, sizeof zero, monitor));
    ImGui::ActivateItemByID(goto_id);
    f.Frame();
    REQUIRE(ImGui::GetActiveID() == goto_id);
    f.Type("0:10"); // m:ss, 10 s = frame 1000 exactly
    f.Press(ImGuiKey_Enter);
    CHECK(s.file_goto == "10.000"); // normalised
    CHECK(s.selected == 1000);
    CHECK(s.file_top == 1000);
    CHECK_FALSE(s.autoscroll);
    CHECK(ImGui::GetActiveID() != goto_id); // Enter leaves the field

    // Between two frames: the first frame at or after the time. A malformed time keeps the field.
    ImGui::ActivateItemByID(goto_id);
    f.Frame();
    s.file_goto.clear();
    f.Type("5.005");
    f.Press(ImGuiKey_Enter);
    CHECK(s.selected == 501);
    CHECK(s.file_top == 501);
    ImGui::ActivateItemByID(goto_id);
    f.Frame();
    s.file_goto.clear();
    f.Type("1:2:3:4");
    f.Press(ImGuiKey_Enter);
    CHECK(s.file_goto == "1:2:3:4");
    CHECK(s.selected == 501);
    CHECK(ImGui::GetActiveID() == goto_id); // still editing
}

TEST_CASE("Value Search: the stretches of a value range, a click syncs the Log and the Graph")
{
    const UiTest ui({1600, 900}, true, true);
    FileView f;
    const int64_t first_ts = TraceAt(f.app.trace, f.app.trace.begin).ts_ns;

    // The search itself, through the cache's per-id index: the triangle crosses [2, 3] twice,
    // raw 200..300 on the way up (frames 400..600) and 300..200 on the way down (1400..1600).
    // 2..3 deg: raw 200..300 going up (frames 400..600) and 300..200 going down (1400..1600):
    // one hit per sample, in time order.
    const ValueResult found = ValueSearchRun(f.app, *f.msg, *f.angle, 2.0, 3.0);
    const std::vector<ValueHit>& hits = found.hits;
    CHECK_FALSE(found.truncated);
    REQUIRE(hits.size() == 202);
    CHECK(hits[0].index == f.app.trace.begin + 400);
    CHECK(hits[0].ts_ns == first_ts + 4'000'000'000);
    CHECK(hits[0].value == doctest::Approx(2.0));
    CHECK(hits[100].index == f.app.trace.begin + 600);
    CHECK(hits[100].value == doctest::Approx(3.0));
    CHECK(hits[101].index == f.app.trace.begin + 1400);
    CHECK(hits[101].ts_ns == first_ts + 14'000'000'000);
    CHECK(ValueSearchRun(f.app, *f.msg, *f.angle, -1e9, 1e9).hits.size() == 1000);
    CHECK(ValueSearchRun(f.app, *f.msg, *f.angle, 100.0, 200.0).hits.empty());

    // The window: signal picked, bounds typed, Find pressed (activated by id, as a click would).
    ValueSearch& v = f.Search();
    f.Frame();
    v.signal = f.Entry();
    v.setup_generation = f.app.setup.generation; // the pick happened after the setup was built
    v.from = "2.99"; // raw 299..300 going up (frames 598, 600) and down (1400, 1402): four rows, all drawn
    v.to = "3";
    ImGuiWindow* w = f.Window("Value Search");
    ImGui::ActivateItemByID(ImHashStr("Find", 0, w->ID));
    f.Frame();
    // A file view scans on the worker: frames until the result landed.
    for (int i = 0; i < 500 && v.job.valid(); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        f.Frame();
    }
    REQUIRE(v.hits.size() == 4);
    CHECK(v.status.starts_with("4 hits"));
    CHECK(v.selected == -1);
    f.Frame(); // the hits table is drawn with its rows now

    // Click hit 2 (the first sample of the way down): its Selectable is "<time>" under PushID(row).
    GraphState& g = f.tab.graphs.front();
    REQUIRE(g.start_ns == first_ts); // ingested from the file, so GraphShowRange has a time base
    f.Log().modes[static_cast<int>(TraceTab::kMonitor)] = TraceViewMode::kRolling; // the Log view
    const int row = 2;
    const ImGuiID table = ImHashStr("##hits", 0, w->ID);
    const std::string start = FormatDuration(static_cast<double>(v.hits[2].ts_ns - first_ts) / 1e9);
    CHECK(start == "14.000");
    ImGui::ActivateItemByID(ImHashStr(start.c_str(), 0, ImHashData(&row, sizeof row, table)));
    f.Frame();
    REQUIRE(v.selected == 2);

    // Angle is in no graph yet: the click puts it into the tab's graph itself, no popup to answer.
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);
    f.Frame();

    // The Log: the frame selected with three rows of context above it, no longer following the end.
    const TraceWindowState& s = f.Log();
    CHECK(s.modes[static_cast<int>(TraceTab::kMonitor)] == TraceViewMode::kRolling);
    CHECK(s.tab_goto == static_cast<int>(TraceTab::kMonitor));
    CHECK(s.selected == 1400);
    CHECK(s.file_top == 1397);
    CHECK_FALSE(s.autoscroll);

    // The Graph: the signal added, the window around the sample, both cursors on it.
    REQUIRE(g.signals.size() == 1);
    CHECK(g.signals[0].can_sig == f.angle);
    CHECK_FALSE(g.follow);
    CHECK(g.cursor_on);
    CHECK(g.cursor_a == doctest::Approx(14.0));
    CHECK(g.cursor_b == doctest::Approx(14.0));
    CHECK(g.x_min == doctest::Approx(9.0)); // 5 s of context each side
    CHECK(g.x_max == doctest::Approx(19.0));
    // The pyramid is built off the main thread: draw frames until it landed (ASan builds take a
    // few hundred ms), then the visible window is a slice of it: only those samples (plus a
    // neighbour each side).
    for (int i = 0; i < 500 && g.signals[0].lod == nullptr; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        f.Frame();
    }
    f.Frame();
    const GraphSignal& sig = g.signals[0];
    REQUIRE_FALSE(sig.t.empty());
    CHECK(sig.t.size() < 1200);
    CHECK(sig.t.front() >= 8.9);
    CHECK(sig.t.back() <= 19.1);
    CHECK(GraphValueAt(sig.t, sig.v, 14.005) == doctest::Approx(3.0)); // frame 1400: raw 1000 - 700
}

// DrawGraphWindows restores the file view after replay clears it so a signal added after replay
// still gets data via the LOD pyramid without replaying again.
TEST_CASE("graph: file view restored after replay clears it, new signal gets data")
{
    const UiTest ui({1600, 900}, true, true);
    FileView f;

    // Put the tab in the workspace so DrawGraphWindows processes it.
    f.app.workspace.tabs.push_back(f.tab);
    WorkspaceTab& wtab = f.app.workspace.tabs.front();
    GraphState& g = wtab.graphs.front(); // default graph (id 0)

    // Confirm we start in file view.
    REQUIRE_FALSE(f.app.trace.file.empty());
    REQUIRE(f.app.trace_file != nullptr);

    // --- Simulate replay: TraceAppend clears the file view. ---
    BusMessage m{};
    m.ts_ns = f.app.trace_file->recs.front().ts_ns;
    TraceAppend(f.app.trace, std::span<const BusMessage>(&m, 1));
    REQUIRE(f.app.trace.file.empty()); // replay cleared it

    // Frame: GraphIngest detects the clear and enters live mode.
    ImGui::NewFrame();
    DrawGraphWindows(f.app, nullptr);
    ImGui::EndFrame();

    // --- Add a graph signal while in live mode (no historical data available). ---
    GraphSignal s;
    s.kind = GraphSignalKind::kCan;
    s.can_msg = f.msg;
    s.can_sig = f.angle;
    s.network = "Kraken";
    s.name = "Angle";
    g.signals.push_back(s);

    // A Clear (or a measurement's frames) is not a replay: the file does not come back by itself.
    ImGui::NewFrame();
    DrawGraphWindows(f.app, nullptr);
    ImGui::EndFrame();
    REQUIRE(f.app.trace.file.empty());

    // Frame: a replay was running last frame and ended: DrawGraphWindows restores the file view.
    f.app.replay_was_running = true;
    ImGui::NewFrame();
    DrawGraphWindows(f.app, nullptr);
    ImGui::EndFrame();

    // File view must be back.
    REQUIRE_FALSE(f.app.trace.file.empty());

    // Next frame: GraphIngest sees the restored file view and starts a LOD job for the signal.
    ImGui::NewFrame();
    DrawGraphWindows(f.app, nullptr);
    ImGui::EndFrame();

    REQUIRE(g.signals[0].lod_job != nullptr); // LOD job started

    // Wait for the LOD job to finish (off-thread).
    for (int i = 0; i < 500 && g.signals[0].lod == nullptr; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ImGui::NewFrame();
        DrawGraphWindows(f.app, nullptr);
        ImGui::EndFrame();
    }

    REQUIRE(g.signals[0].lod != nullptr);     // pyramid built
    REQUIRE_FALSE(g.signals[0].t.empty());    // visible window populated
}

TEST_CASE("Value Search: a hit of an unplotted signal lands in the tab's graph, centred once it has a time base")
{
    const UiTest ui({1600, 900}, true, true);
    FileView f;
    const int64_t first_ts = TraceAt(f.app.trace, f.app.trace.begin).ts_ns;
    ValueSearch& v = f.Search();
    f.Frame();
    v.signal = f.Entry();
    v.setup_generation = f.app.setup.generation;
    v.hits = ValueSearchRun(f.app, *f.msg, *f.angle, 2.99, 3.0).hits; // frames 598, 600, 1400, 1402
    REQUIRE(v.hits.size() == 4);
    f.Frame();

    REQUIRE(f.tab.graphs.size() == 1);
    REQUIRE(f.tab.graphs[0].signals.empty());
    ValueSearchHitClicked(f.app, v, f.tab, 2); // 14 s, no graph plots Angle: the tab's graph gets it
    REQUIRE(f.tab.graphs.size() == 1);
    REQUIRE(f.tab.graphs[0].signals.size() == 1);
    CHECK(f.tab.graphs[0].signals[0].name == "Angle");
    f.Frame();
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);
    for (int i = 0; i < 4; ++i) // as DrawGraphWindows: every graph ingests (time base, then the centring)
    {
        ImGui::NewFrame();
        for (GraphState& gs : f.tab.graphs)
        {
            GraphIngest(gs, f.app);
        }
        ImGui::EndFrame();
    }
    const GraphState& g = f.tab.graphs[0];
    REQUIRE(g.start_ns == first_ts);
    CHECK(g.show_t0_ns == -1); // applied
    CHECK(g.cursor_on);
    CHECK(g.cursor_a == doctest::Approx(14.0));
    CHECK(g.x_min == doctest::Approx(9.0));
    CHECK(g.x_max == doctest::Approx(19.0));
    f.tab.graphs.clear();
}

TEST_CASE("seen ids of a loaded log come from the cache's row index, same set as a full scan")
{
    FileView f;
    SignalSeen by_rows;
    SignalSeenUpdate(by_rows, f.app.trace, f.app.trace_file.get());
    SignalSeen by_frames;
    SignalSeenUpdate(by_frames, f.app.trace); // no cache: every record
    CHECK(by_rows.can == by_frames.can);
    CHECK(by_rows.lin == by_frames.lin);
    CHECK(by_rows.can.contains(kAngleId));
    CHECK(by_rows.scanned == f.app.trace.end);
    const uint64_t gen = by_rows.generation;
    SignalSeenUpdate(by_rows, f.app.trace, f.app.trace_file.get()); // nothing new: no rescan, no change
    CHECK(by_rows.generation == gen);
}
