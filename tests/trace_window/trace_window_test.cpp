#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <initializer_list>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h> // FindWindowByName, HoveredIdPreviousFrame
#include <pugixml.hpp>

#include "app.h"
#include "db/dbc/dbc_parser.h"
#include "db/model/can_db.h"
#include "drivers/driver.h"
#include "ui_test.h"
#include "ui/trace_window.h"
#include "ui/workspace_tabs.h"

static BusMessage Frame(uint32_t id, std::initializer_list<uint8_t> bytes, uint16_t flags = 0, int64_t timestamp_ns = 1)
{
    BusMessage message{.id = id, .flags = flags, .ts_ns = timestamp_ns};
    for (uint8_t byte : bytes)
    {
        message.data[message.len++] = byte;
    }
    return message;
}

TEST_CASE("changed mask marks differing and new bytes, never error frames")
{
    const BusMessage message = Frame(0x100, {1, 2, 3});
    CHECK(TraceChangedMask(Frame(0x100, {1, 9, 3, 4}), message) == 0b1010);
    CHECK(TraceChangedMask(message, message) == 0);
    CHECK(TraceChangedMask(message, BusMessage{}) == 0); // no previous frame
    BusMessage err = Frame(0, {1});
    err.errors = bus_error::kAck;
    CHECK(TraceChangedMask(err, message) == 0);
}

TEST_CASE("data and id columns render in hex or decimal")
{
    const BusMessage message = Frame(0x123, {0x12, 0xAB, 0x00, 0xFF, 0x07});
    std::string out;
    TraceAppendData(out, message, false);
    CHECK(out == "12 AB 00 FF 07");
    out.clear();
    TraceAppendData(out, message, true);
    CHECK(out == "18 171 0 255 7");
    out.clear();
    TraceAppendId(out, message, false);
    CHECK(out == "0x123");
    out.clear();
    TraceAppendId(out, message, true);
    CHECK(out == "291");

    // A remote frame: DLC 3 requested, no payload (candump 124#R3). Nothing in the Data column.
    BusMessage rtr = Frame(0x124, {}, bus_flag::kRtr);
    SetLength(rtr, 3);
    for (const bool dec : {false, true})
    {
        out.clear();
        TraceAppendData(out, rtr, dec);
        CHECK(out.empty());
    }

    const BusMessage ext = Frame(0x18FEF100, {}, bus_flag::kExtended);
    out.clear();
    TraceAppendId(out, ext, true);
    CHECK(out == "419361024");
    out.clear();
    TraceAppendData(out, ext, true);
    CHECK(out.empty());

    BusMessage err = Frame(0, {});
    err.errors = bus_error::kAck;
    out.clear();
    TraceAppendId(out, err, true);
    TraceAppendData(out, err, true);
    CHECK(out == "-ERROR: ACK");
}

TEST_CASE("update aggregates per id, filters and follows a clear")
{
    App app;
    TraceWindowState trace_window;
    const BusMessage msgs[] = {Frame(0x100, {1}, 0, 10), Frame(0x200, {2}, 0, 20), Frame(0x100, {3}, 0, 30),
                               Frame(0x100, {3}, bus_flag::kTx, 40)};
    TraceAppend(app.trace, msgs);
    TraceWindowUpdate(trace_window, app);
    CHECK(trace_window.rolling.size() == 4);
    REQUIRE(trace_window.agg.size() == 3); // TX 0x100 is its own row
    CHECK(trace_window.agg[0].last.data[0] == 3);
    CHECK(trace_window.agg[0].prev.data[0] == 1);
    CHECK(trace_window.agg[0].count == 2); // Count column
    CHECK(trace_window.agg[1].count == 1);
    CHECK(trace_window.rolling[2].prev == 0); // previous 0x100 RX frame is trace index 0
    CHECK(trace_window.rolling[3].prev == UINT64_MAX);

    trace_window.filter.show_tx = false;
    trace_window.filter.hidden_ids.insert(0x200);
    trace_window.filter_dirty = true;
    TraceWindowUpdate(trace_window, app);
    CHECK(trace_window.rolling.size() == 2);

    TraceClear(app.trace);
    TraceWindowUpdate(trace_window, app);
    CHECK(trace_window.rolling.empty());
    CHECK(trace_window.agg.empty());
}

TEST_CASE("aggregated rows keep cycle time min, max, mean and median")
{
    App app;
    TraceWindowState trace_window;
    // Cycles 10, 20, 30, 40 ms: min 10, max 40, mean 100/4 = 25, median (20+30)/2 = 25.
    constexpr int64_t kMs = 1'000'000;
    const BusMessage msgs[] = {Frame(0x123, {1}, 0, 1000 * kMs), Frame(0x123, {1}, 0, 1010 * kMs),
                               Frame(0x123, {1}, 0, 1030 * kMs), Frame(0x123, {1}, 0, 1060 * kMs),
                               Frame(0x123, {1}, 0, 1100 * kMs)};
    TraceAppend(app.trace, msgs);
    TraceWindowUpdate(trace_window, app);
    REQUIRE(trace_window.agg.size() == 1);
    const CycleStats& c = trace_window.agg[0].cycle;
    CHECK(c.count == 4);
    CHECK(c.min_ns == 10 * kMs);
    CHECK(c.max_ns == 40 * kMs);
    CHECK(static_cast<double>(c.sum_ns) / static_cast<double>(c.count) == doctest::Approx(25.0 * kMs));
    CHECK(CycleStatsMedian(c) == doctest::Approx(25.0 * kMs));

    // The median only sees the newest 256 cycles: 256 more of 5 ms push the old ones out.
    CycleStats cycle_stats = c;
    for (int i = 0; i < 256; ++i)
    {
        CycleStatsAdd(cycle_stats, 5 * kMs);
    }
    CHECK(CycleStatsMedian(cycle_stats) == doctest::Approx(5.0 * kMs));
    CHECK(cycle_stats.max_ns == 40 * kMs);

    TraceClear(app.trace);
    TraceWindowUpdate(trace_window, app);
    CHECK(trace_window.agg.empty());
}

TEST_CASE("filter popup lists setup interfaces and interfaces with frames only")
{
    static const DriverOps kFakeOps{.name = "Fake"};
    App app;
    for (const char* name : {"vcan0", "vcan1", "vcan2", "can0"})
    {
        Iface& iface = app.ifaces.emplace_back();
        iface.ops = &kFakeOps;
        iface.info.name = name;
        iface.index = static_cast<uint16_t>(app.ifaces.size() - 1);
    }
    app.setup.networks.push_back({.name = "n", .interfaces = {{.driver = "Fake", .name = "vcan1"},
                                                              {.driver = "Other", .name = "vcan2"},
                                                              {.driver = "Fake", .name = "can0", .enabled = false}}});
    TraceWindowState trace_window;
    CHECK(TraceFilterIfaces(trace_window, app) == std::vector<uint16_t>{1});

    BusMessage message = Frame(0x100, {1});
    message.iface = 3; // not enabled in the setup, but it has frames
    TraceAppend(app.trace, {&message, 1});
    TraceWindowUpdate(trace_window, app);
    CHECK(TraceFilterIfaces(trace_window, app) == std::vector<uint16_t>{1, 3});
}

TEST_CASE("refilter runs in slices and ends with the same rows as a full scan")
{
    App app;
    app.trace.max_size = 3'000'000;
    constexpr uint32_t kTotal = 2'000'000;
    std::vector<BusMessage> msgs;
    msgs.reserve(kTotal);
    for (uint32_t i = 0; i < kTotal; ++i)
    {
        msgs.push_back(Frame(0x100 + i % 8, {static_cast<uint8_t>(i)}, i % 5 == 0 ? bus_flag::kTx : uint16_t{0},
                             static_cast<int64_t>(i) + 1));
    }
    TraceAppend(app.trace, msgs);

    TraceWindowState trace_window;
    while (trace_window.processed < app.trace.end)
    {
        TraceWindowUpdate(trace_window, app);
    }
    REQUIRE(trace_window.rolling.size() == kTotal);

    trace_window.filter.show_tx = false;
    trace_window.filter.hidden_ids.insert(0x103);
    trace_window.filter_dirty = true;
    TraceWindowUpdate(trace_window, app);
    CHECK(trace_window.refilter == 500'000); // one slice per update
    CHECK(trace_window.rolling.size() < kTotal / 4);

    // Frames arriving meanwhile wait until the refilter has caught up.
    const BusMessage late[] = {Frame(0x101, {1}, 0, kTotal + 1), Frame(0x103, {1}, 0, kTotal + 2)};
    TraceAppend(app.trace, late);
    int updates = 1;
    while (trace_window.refilter != UINT64_MAX || trace_window.processed < app.trace.end)
    {
        TraceWindowUpdate(trace_window, app);
        ++updates;
    }
    CHECK(updates >= 4);

    TraceWindowState full;
    full.filter = trace_window.filter;
    while (full.processed < app.trace.end)
    {
        TraceWindowUpdate(full, app);
    }
    REQUIRE(trace_window.rolling.size() == full.rolling.size());
    bool same = true;
    for (std::size_t i = 0; i < trace_window.rolling.size(); ++i)
    {
        same = same && trace_window.rolling[i].index == full.rolling[i].index && trace_window.rolling[i].prev == full.rolling[i].prev;
    }
    CHECK(same);
}

static void DrawFrame(App& app, TraceWindowState& trace_window, const WorkspaceTab& tab, float width = 1000.0f,
                       bool focus = false)
{
    ImGui::NewFrame();
    if (focus)
    {
        ImGui::SetNextWindowFocus();
    }
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize({width, 600});
    DrawTraceWindow(app, trace_window, tab);
    ImGui::EndFrame();
    app.menu.pending.reset();
}

namespace
{
struct MonitorDbc
{
    std::filesystem::path path = std::filesystem::temp_directory_path()
        / ("kraken_monitor_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".dbc");

    void Write(const char* name, double factor = 1.0)
    {
        std::ofstream(path) << "VERSION \"\"\n\nNS_:\n\nBS_:\n\nBU_: ECU\n\nBO_ 256 " << name
                           << ": 1 ECU\n SG_ Value : 0|8@1+ (" << factor << ",0) [0|255] \"V\" ECU\n";
    }
    ~MonitorDbc() { std::filesystem::remove(path); }
};
} // namespace

TEST_CASE("DBC loading remaps existing log frames and name filters without new traffic")
{
    App app;
    MonitorDbc dbc;
    dbc.Write("Before");
    REQUIRE(TraceWindowAddDatabases(app, -1, {dbc.path.string()}));
    REQUIRE(app.setup.networks.size() == 1);
    TraceWindowState trace_window;
    trace_window.filter.text = "After";
    const BusMessage msgs[] = {Frame(0x100, {3}), Frame(0x100, {4}, 0, 2)};
    TraceAppend(app.trace, msgs);
    TraceWindowUpdate(trace_window, app);
    REQUIRE(trace_window.rolling.empty());
    REQUIRE(trace_window.agg.size() == 1);
    const uint64_t generation = app.setup.generation;
    const CanDbMessage* before = SetupFindCanMessage(app.setup, msgs[0]);

    dbc.Write("After", 2.0);
    REQUIRE(TraceWindowAddDatabases(app, 0, {dbc.path.string()}));
    CHECK(app.setup.generation > generation);
    CHECK(app.setup.networks[0].can_dbs.size() == 1);
    CHECK(SetupFindCanMessage(app.setup, msgs[0]) == before); // reload preserves held pointers
    TraceWindowUpdate(trace_window, app);
    REQUIRE(trace_window.rolling.size() == 2);
    CHECK(trace_window.rolling[1].prev == 0);
    REQUIRE(before != nullptr);
    CHECK(before->name == "After");
    const CanDbSignal* sig = CanDbFindSignal(*before, "Value");
    REQUIRE(sig != nullptr);
    std::string value;
    TraceAppendSignalValue(value, *sig, 3);
    CHECK(value == "6 V");
    CHECK(TraceSize(app.trace) == 2);

    trace_window.filter.hidden_nodes.insert("ECU");
    trace_window.filter_dirty = true;
    TraceWindowUpdate(trace_window, app);
    CHECK(trace_window.rolling.empty());
    app.setup.networks[0].can_dbs.clear();
    SetupRebuildCache(app.setup);
    trace_window.filter.text.clear();
    TraceWindowUpdate(trace_window, app);
    CHECK(trace_window.rolling.size() == 2); // the stale sender filter no longer hides raw frames
}

TEST_CASE("invalid DBC loads leave the setup and existing decoding intact")
{
    App app;
    MonitorDbc dbc;
    CHECK_FALSE(TraceWindowAddDatabases(app, -1, {dbc.path.string()}));
    CHECK(app.setup.networks.empty());
    dbc.Write("Valid");
    REQUIRE(TraceWindowAddDatabases(app, -1, {dbc.path.string()}));
    const uint64_t generation = app.setup.generation;
    CHECK_FALSE(TraceWindowAddDatabases(app, 5, {dbc.path.string()}));
    std::ofstream(dbc.path) << "BO_ broken\n";
    CHECK_FALSE(TraceWindowAddDatabases(app, 0, {dbc.path.string()}));
    CHECK(app.setup.generation == generation);
    const CanDbMessage* msg = SetupFindCanMessage(app.setup, Frame(0x100, {3}));
    REQUIRE(msg != nullptr);
    CHECK(msg->name == "Valid");
    CHECK_FALSE(app.status_bar.notice.empty());
}

TEST_CASE("drop targets the visible Trace and asks which CAN network receives the DBC")
{
    const UiTest ui;
    App app;
    WorkspaceTab& tab = WorkspaceAddTab(app.workspace, "Trace", 1);
    TraceWindowState& trace_window = app.trace_windows[tab.uid];
    app.setup.networks = {{.name = "CAN A", .interfaces = {{.iface = 0}}},
                          {.name = "LIN", .interfaces = {{.iface = 1, .bus_type = BusType::kLin}}},
                          {.name = "CAN B", .interfaces = {{.iface = 2}}}};
    MonitorDbc dbc;
    dbc.Write("Selected");
    DrawFrame(app, trace_window, tab);
    DrawFrame(app, trace_window, tab);
    TraceWindowDropFiles(app, {dbc.path.string()}, 1500, 800);
    CHECK(trace_window.dbc_paths.empty());
    TraceWindowDropFiles(app, {dbc.path.string()}, 500, 400);
    REQUIRE(trace_window.dbc_paths.size() == 1);
    DrawFrame(app, trace_window, tab);
    DrawFrame(app, trace_window, tab);
    REQUIRE(ImGui::IsPopupOpen("Choose CAN network for DBC", ImGuiPopupFlags_AnyPopupId));
    CHECK(app.setup.networks[0].can_dbs.empty());
    CHECK(app.setup.networks[2].can_dbs.empty());
    ImGuiWindow* popup = ImGui::FindWindowByName("Choose CAN network for DBC");
    REQUIRE(popup != nullptr);
    const int network = 2;
    ImGui::ActivateItemByID(ImHashStr("CAN B", 0, ImHashData(&network, sizeof network, popup->ID)));
    DrawFrame(app, trace_window, tab);
    CHECK(trace_window.dbc_paths.empty());
    CHECK(app.setup.networks[0].can_dbs.empty());
    CHECK(app.setup.networks[1].can_dbs.empty());
    REQUIRE(app.setup.networks[2].can_dbs.size() == 1);

    BusMessage selected = Frame(0x100, {1});
    selected.iface = 2;
    REQUIRE(SetupFindCanMessage(app.setup, selected) != nullptr);
    selected.iface = 0;
    CHECK(SetupFindCanMessage(app.setup, selected) == nullptr);
}

TEST_CASE("DBC button opens the file chooser beside Filter on a reduced-width toolbar")
{
    const UiTest ui({1400, 700});
    App app;
    TraceWindowState trace_window;
    const WorkspaceTab tab{.title = "Trace", .uid = 1};
    DrawFrame(app, trace_window, tab, 1300);
    DrawFrame(app, trace_window, tab, 1300);
    ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Trace").c_str());
    REQUIRE(window != nullptr);
    const ImGuiID dbc = ImHashStr("##icon_text", 0, window->GetID("DBC"));
    const ImGuiID filter = ImHashStr("##icon_text", 0, window->GetID("Filter"));
    ImVec2 filter_pos{-1, -1};
    ImVec2 dbc_pos{-1, -1};
    ImGuiIO& io = ImGui::GetIO();
    for (float y = 25; y < 120 && dbc_pos.x < 0; y += 6)
    {
        for (float x = 6; x < 1300; x += 6)
        {
            io.AddMousePosEvent(x, y);
            DrawFrame(app, trace_window, tab, 1300);
            const ImGuiID hovered = ImGui::GetCurrentContext()->HoveredIdPreviousFrame;
            if (hovered == filter && filter_pos.x < 0)
            {
                filter_pos = {x, y};
            }
            if (hovered == dbc)
            {
                dbc_pos = {x, y};
                break;
            }
        }
    }
    REQUIRE(filter_pos.x >= 0);
    REQUIRE(dbc_pos.x > filter_pos.x);
    CHECK(dbc_pos.y == filter_pos.y);
    io.AddMouseButtonEvent(0, true);
    DrawFrame(app, trace_window, tab, 1300);
    io.AddMouseButtonEvent(0, false);
    DrawFrame(app, trace_window, tab, 1300);
    CHECK(trace_window.dbc_dialog.visible);
    CHECK(trace_window.dbc_dialog.filters[0].patterns == "*.dbc");
}

TEST_CASE("toolbar Clear in the rolling log drops the rows in the same frame")
{
    const UiTest ui;
    ImGuiIO& io = ImGui::GetIO();
    {
        App app;
        TraceWindowState trace_window;
        trace_window.modes[static_cast<int>(TraceTab::kMonitor)] = TraceViewMode::kRolling;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        for (int i = 0; i < 100; ++i)
        {
            const BusMessage message = Frame(0x100 + static_cast<uint32_t>(i % 4), {static_cast<uint8_t>(i)}, 0, i + 1);
            TraceAppend(app.trace, {&message, 1});
        }
        DrawFrame(app, trace_window, tab);
        DrawFrame(app, trace_window, tab);
        REQUIRE(trace_window.rolling.size() == 100);

        // Hover along the toolbar until the Clear button is hot, then click it (press on release).
        ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Trace").c_str());
        REQUIRE(window != nullptr);
        const ImGuiID clear = ImHashStr("##icon_text", 0, window->GetID("Clear"));
        bool clicked = false;
        for (float y = window->Pos.y + 2.0f; !clicked && y < window->Pos.y + ImGui::GetFrameHeight() * 4.0f; y += 6.0f)
        {
            for (float x = window->Pos.x + 2.0f; !clicked && x < window->Pos.x + window->Size.x; x += 6.0f)
            {
                io.AddMousePosEvent(x, y);
                DrawFrame(app, trace_window, tab);
                if (ImGui::GetCurrentContext()->HoveredIdPreviousFrame == clear)
                {
                    io.AddMouseButtonEvent(0, true);
                    DrawFrame(app, trace_window, tab);
                    io.AddMouseButtonEvent(0, false);
                    DrawFrame(app, trace_window, tab); // trace_clear runs here, mid-draw; used to SIGSEGV in TraceAt
                    clicked = true;
                }
            }
        }
        REQUIRE(clicked);
        CHECK(TraceSize(app.trace) == 0);
        CHECK(trace_window.rolling.empty()); // already in the clicking frame, not only on the next update

        DrawFrame(app, trace_window, tab);
        CHECK(trace_window.rolling.empty());

        // New traffic after the clear: fresh rows, Index restarts at 1.
        const BusMessage message = Frame(0x123, {1}, 0, 1000);
        TraceAppend(app.trace, {&message, 1});
        DrawFrame(app, trace_window, tab);
        REQUIRE(trace_window.rolling.size() == 1);
        CHECK(trace_window.rolling[0].index == 100);
        CHECK(trace_window.index_base == 100);
    }
}

// The aggregated table (the only one with the cycle columns) as ImGui laid it out last frame.
static const ImGuiTable* AggTable()
{
    ImGuiContext& context = *ImGui::GetCurrentContext();
    for (int i = 0; i < context.Tables.GetMapSize(); ++i)
    {
        if (const ImGuiTable* table = context.Tables.TryGetMapData(i); table != nullptr && table->ColumnsCount == 17)
        {
            return table;
        }
    }
    return nullptr;
}

TEST_CASE("monitor default columns fit a narrow dock, ScrollX only below the minimum widths")
{
    const UiTest ui({2000, 800});
    {
        App app;
        TraceWindowState trace_window;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        const BusMessage message = Frame(0x123, {1, 2, 3, 4, 5, 6, 7, 8}, 0, 1);
        TraceAppend(app.trace, {&message, 1});

        // Default-visible: Time, ID, Name, DLC, Data, Cycle (mean), Count; Signals is disabled in Monitor.
        constexpr bool kShown[17] = {false, true, false, false, false, true, false, true, true,
                                    true, false, false, false, false, true, false, true};
        struct Layout
        {
            float total, outer;
            bool scroll, data_widest;
            float data;
        };
        const auto layout = [&](float width)
        {
            for (int i = 0; i < 3; ++i)
            {
                DrawFrame(app, trace_window, tab, width);
            }
            const ImGuiTable* table = AggTable();
            REQUIRE(table != nullptr);
            CHECK_FALSE((table->Columns[0].Flags & ImGuiTableColumnFlags_NoHide));
            CHECK((table->Columns[5].Flags & ImGuiTableColumnFlags_NoHide));
            Layout layout{0.0f, table->OuterRect.GetWidth(), table->InnerWindow->ScrollbarX, true, table->Columns[9].WidthGiven};
            for (int c = 0; c < table->ColumnsCount; ++c)
            {
                CHECK(table->Columns[c].IsEnabled == kShown[c]);
                if (table->Columns[c].IsEnabled)
                {
                    layout.total += table->Columns[c].WidthGiven;
                    layout.data_widest = layout.data_widest && (c == 9 || table->Columns[c].WidthGiven < layout.data);
                }
            }
            return layout;
        };

        const Layout wide = layout(1600.0f);
        CHECK_FALSE(wide.scroll);
        CHECK(wide.total <= wide.outer + 1.0f);
        CHECK(wide.total > wide.outer - 7 * 2 * ImGui::GetStyle().CellPadding.x - 20.0f); // fills the width
        CHECK(wide.data_widest);

        // The default Trace dock: everything fits, Data still gets the most room.
        const Layout dock = layout(600.0f);
        CHECK_FALSE(dock.scroll);
        CHECK(dock.total <= dock.outer + 1.0f);
        CHECK(dock.data_widest);

        // 300 px is below the sum of minimum widths: the text columns shrink and ScrollX takes over.
        const Layout narrow = layout(300.0f);
        CHECK(narrow.scroll);
        CHECK(narrow.total > narrow.outer);
        CHECK(narrow.data < dock.data);

        // Back to wide: the scrollbar goes away again.
        CHECK_FALSE(layout(1600.0f).scroll);
    }
}

TEST_CASE("signal rows print physical values without float noise")
{
    const auto text = [](const CanDbSignal& sig, uint64_t raw)
    {
        std::string out;
        TraceAppendSignalValue(out, sig, raw);
        return out;
    };
    CHECK(text({.length = 8, .is_unsigned = true, .factor = 0.1}, 3) == "0.3");
    // Fixed decimals from the factor: the decimal point does not jump between 99 and 85.5.
    CHECK(text({.length = 8, .is_unsigned = true, .factor = 0.5}, 198) == "99.0");
    CanDbSignal pct{.length = 8, .is_unsigned = true, .factor = 0.5, .unit = "%"};
    std::string padded;
    TraceAppendSignalValue(padded, pct, 3, 5);
    CHECK(padded == "  1.5 %");
    CHECK(text({.length = 32, .is_unsigned = true}, 1234567) == "1234567");
    CHECK(text({.length = 8}, 0xFF) == "-1");
    CHECK(text({.length = 8, .is_unsigned = true, .value_table = {{2, "On"}}}, 2) == "2 - On");
    const CanDbSignal f32{.length = 32, .value_type = SignalValueType::kFloat32};
    CHECK(text(f32, 0x40490FDB) == "3.1415927");
    CHECK(text(f32, 0xC0000000) == "-2");
    CanDbSignal volts = f32;
    volts.unit = "V";
    CHECK(text(volts, 0x3DCCCCCD) == "0.1 V");
    const CanDbSignal f64{.length = 64, .value_type = SignalValueType::kFloat64};
    CHECK(text(f64, 0x3FB999999999999A) == "0.1");
    CHECK(text(f64, 0x3E112E0BE826D695) == "1e-09");
    CanDbSignal speed = f64;
    speed.factor = 2.0;
    speed.unit = "km/h";
    CHECK(text(speed, 0x3FF8000000000000) == "3 km/h");
}

// What a click on a header does: set the aggregated table's sort column (the table of last frame).
static void SortAgg(int column, ImGuiSortDirection dir)
{
    ImGuiContext& context = *ImGui::GetCurrentContext();
    ImGuiTable* prev = context.CurrentTable;
    context.CurrentTable = const_cast<ImGuiTable*>(AggTable());
    REQUIRE(context.CurrentTable != nullptr);
    ImGui::TableSetColumnSortDirection(column, dir, false);
    context.CurrentTable = prev;
}

TEST_CASE("aggregated order is re-sorted on spec or row set changes, a live key every 250 ms")
{
    const UiTest ui;
    {
        App app;
        TraceWindowState trace_window;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        const BusMessage msgs[] = {Frame(0x300, {1}, 0, 1), Frame(0x100, {1}, 0, 2), Frame(0x200, {1}, 0, 3)};
        TraceAppend(app.trace, msgs);
        DrawFrame(app, trace_window, tab);
        DrawFrame(app, trace_window, tab);
        CHECK(trace_window.agg_order == std::vector<uint32_t>{1, 2, 0}); // default: ID ascending

        const uint64_t sorts = trace_window.agg_sorts;
        for (int i = 0; i < 30; ++i)
        {
            DrawFrame(app, trace_window, tab);
        }
        CHECK(trace_window.agg_sorts == sorts); // nothing changed, ID never changes: no sort

        const BusMessage added = Frame(0x050, {1}, 0, 4);
        TraceAppend(app.trace, {&added, 1});
        DrawFrame(app, trace_window, tab);
        CHECK(trace_window.agg_sorts == sorts + 1);
        CHECK(trace_window.agg_order == std::vector<uint32_t>{3, 1, 2, 0});

        const BusMessage update = Frame(0x300, {2}, 0, 5);
        TraceAppend(app.trace, {&update, 1});
        DrawFrame(app, trace_window, tab);
        CHECK(trace_window.agg_sorts == sorts + 1); // a new value of an existing row, sorted on ID

        SortAgg(1, ImGuiSortDirection_Descending); // Time, newest first
        DrawFrame(app, trace_window, tab);
        CHECK(trace_window.agg_sorts == sorts + 2);
        CHECK(trace_window.agg_order == std::vector<uint32_t>{0, 3, 2, 1});

        const BusMessage newest = Frame(0x100, {2}, 0, 6);
        TraceAppend(app.trace, {&newest, 1});
        DrawFrame(app, trace_window, tab);
        CHECK(trace_window.agg_order == std::vector<uint32_t>{0, 3, 2, 1}); // within 250 ms: not yet
        for (int i = 0; i < 20; ++i) // 21 frames at 60 Hz = 350 ms
        {
            DrawFrame(app, trace_window, tab);
        }
        CHECK(trace_window.agg_sorts == sorts + 3);
        CHECK(trace_window.agg_order == std::vector<uint32_t>{1, 0, 3, 2});
    }
}

TEST_CASE("vim keys select aggregated rows, / focuses the filter, h/l switch tabs")
{
    const UiTest ui;
    {
        App app;
        TraceWindowState trace_window;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        const BusMessage msgs[] = {Frame(0x100, {1}, 0, 1), Frame(0x200, {1}, 0, 2), Frame(0x300, {1}, 0, 3)};
        TraceAppend(app.trace, msgs);
        DrawFrame(app, trace_window, tab, 1000.0f, true);
        DrawFrame(app, trace_window, tab);
        ImGuiIO& io = ImGui::GetIO();
        const auto keys = [&](const char* typed)
        {
            io.AddInputCharactersUTF8(typed);
            DrawFrame(app, trace_window, tab);
        };
        CHECK(trace_window.selected == -1);
        keys("j");
        CHECK(trace_window.selected == 0);
        keys("j");
        CHECK(trace_window.selected == 1);
        keys("k");
        CHECK(trace_window.selected == 0);
        keys("G");
        CHECK(trace_window.selected == 2);
        keys("gg");
        CHECK(trace_window.selected == 0);
        keys("kkk");
        CHECK(trace_window.selected == 0); // clamped

        keys("l");
        DrawFrame(app, trace_window, tab);
        CHECK(trace_window.tab == TraceTab::kUds);
        CHECK(trace_window.selected == -1);
        keys("h");
        DrawFrame(app, trace_window, tab);
        DrawFrame(app, trace_window, tab); // an earlier tab: its SetSelected is only submitted next frame
        CHECK(trace_window.tab == TraceTab::kMonitor);

        ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Trace").c_str());
        REQUIRE(window != nullptr);
        keys("/");
        DrawFrame(app, trace_window, tab);
        DrawFrame(app, trace_window, tab);
        CHECK(ImGui::GetCurrentContext()->ActiveId == window->GetID("##filter"));
        keys("j"); // typed into the filter now, not a motion
        CHECK(trace_window.selected == -1);
        CHECK(trace_window.filter_edit == "j");
    }
}

TEST_CASE("y copies the selected row's cells to the clipboard, tab-separated")
{
    const UiTest ui;
    {
        App app;
        TraceWindowState trace_window;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        const BusMessage msgs[] = {Frame(0x100, {1}, 0, 1), Frame(0x200, {0xAB, 0xCD}, 0, 2)};
        TraceAppend(app.trace, msgs);
        DrawFrame(app, trace_window, tab, 1000.0f, true);
        DrawFrame(app, trace_window, tab);
        ImGuiIO& io = ImGui::GetIO();
        const auto keys = [&](const char* typed)
        {
            io.AddInputCharactersUTF8(typed);
            DrawFrame(app, trace_window, tab);
        };
        ImGui::SetClipboardText("");
        keys("y"); // nothing selected: nothing copied
        CHECK(std::string(ImGui::GetClipboardText()).empty());
        keys("jj");
        REQUIRE(trace_window.selected == 1);
        keys("y");
        for (int i = 0; i < 3 && trace_window.yank_pending; ++i)
        {
            DrawFrame(app, trace_window, tab); // the row is drawn (and captured) once it is in view
        }
        ImGui::GetIO().AddInputCharacter('y'); // the copy menu is open: y = the whole row
        DrawFrame(app, trace_window, tab);
        const std::string line = ImGui::GetClipboardText();
        CHECK(line.find("0x200") != std::string::npos);
        CHECK(line.find("AB CD") != std::string::npos);
        CHECK(line.find('\t') != std::string::npos);
        CHECK_FALSE(trace_window.yank_pending);
    }
}

TEST_CASE("a right-click on a row selects it and opens the copy menu at the mouse")
{
    const UiTest ui;
    {
        App app;
        TraceWindowState trace_window;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        const BusMessage msgs[] = {Frame(0x100, {1}, 0, 1), Frame(0x200, {0xAB, 0xCD}, 0, 2), Frame(0x300, {7}, 0, 3)};
        TraceAppend(app.trace, msgs);
        DrawFrame(app, trace_window, tab, 1000.0f, true);
        DrawFrame(app, trace_window, tab);
        ImGuiIO& io = ImGui::GetIO();
        ImGui::SetClipboardText("");

        // Sweep down the window, right-clicking, until the 0x200 row (row 1) is the one selected.
        float y = 20.0f;
        for (; y < 600.0f && trace_window.selected != 1; y += 4.0f)
        {
            io.AddMousePosEvent(300.0f, y);
            DrawFrame(app, trace_window, tab);
            io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
            DrawFrame(app, trace_window, tab);
            io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
            DrawFrame(app, trace_window, tab);
        }
        REQUIRE(trace_window.selected == 1);
        for (int i = 0; i < 4 && trace_window.vim.yank_menu != 2; ++i)
        {
            DrawFrame(app, trace_window, tab); // the row is captured when drawn, then the menu opens
        }
        CHECK_FALSE(trace_window.yank_pending);
        REQUIRE(trace_window.vim.yank_menu == 2);
        ImGuiContext& context = *ImGui::GetCurrentContext();
        REQUIRE(context.OpenPopupStack.Size == 1);
        REQUIRE(context.OpenPopupStack[0].Window != nullptr);
        CHECK(context.OpenPopupStack[0].Window->Pos.x == doctest::Approx(300.0f));
        CHECK(context.OpenPopupStack[0].Window->Pos.y == doctest::Approx(y - 4.0f));
        REQUIRE(trace_window.yank_items.size() > 1); // the whole row, then one item per column

        io.AddInputCharacter('y'); // the whole row
        DrawFrame(app, trace_window, tab);
        const std::string line = ImGui::GetClipboardText();
        CHECK(line.find("0x200") != std::string::npos);
        CHECK(line.find("AB CD") != std::string::npos);
        CHECK(line.find("0x100") == std::string::npos);
        CHECK(trace_window.vim.yank_menu == 0);
        CHECK(trace_window.vim.yank_x < 0.0f);
    }
}

TEST_CASE("Filter text matches the ID as shown: decimal in Dec mode")
{
    App app;
    TraceWindowState trace_window;
    const BusMessage msgs[] = {Frame(0x555, {1}, 0, 10), Frame(0x100, {2}, 0, 20)};
    TraceAppend(app.trace, msgs);
    trace_window.filter.text = "1365"; // 0x555
    trace_window.decimal = true;
    TraceWindowUpdate(trace_window, app);
    REQUIRE(trace_window.rolling.size() == 1);
    CHECK(trace_window.rolling[0].index == 0);
    trace_window.decimal = false;
    trace_window.filter_dirty = true;
    while (trace_window.refilter != UINT64_MAX || trace_window.filter_dirty)
    {
        TraceWindowUpdate(trace_window, app);
    }
    CHECK(trace_window.rolling.empty());
    trace_window.filter.text = "555";
    trace_window.filter_dirty = true;
    while (trace_window.refilter != UINT64_MAX || trace_window.filter_dirty)
    {
        TraceWindowUpdate(trace_window, app);
    }
    CHECK(trace_window.rolling.size() == 1);
}

TEST_CASE("cycle statistics leave out the stopped time between two measurements")
{
    App app;
    TraceWindowState trace_window;
    constexpr int64_t kMs = 1'000'000;
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
    app.measuring = true;
    const BusMessage first[] = {Frame(0x123, {1}, 0, now - 300 * kMs), Frame(0x123, {1}, 0, now - 200 * kMs)};
    TraceAppend(app.trace, first);
    TraceWindowUpdate(trace_window, app);
    app.measuring = false; // stopped ...
    TraceWindowUpdate(trace_window, app);
    app.measuring = true; // ... and started again 10 s later
    const BusMessage second[] = {Frame(0x123, {1}, 0, now + 10'000 * kMs), Frame(0x123, {1}, 0, now + 10'100 * kMs)};
    TraceAppend(app.trace, second);
    TraceWindowUpdate(trace_window, app);
    REQUIRE(trace_window.agg.size() == 1);
    const CycleStats& cycle_stats = trace_window.agg[0].cycle;
    CHECK(cycle_stats.count == 2); // 100 ms before the stop, 100 ms after the start
    CHECK(cycle_stats.max_ns == 100 * kMs);
}

namespace
{

// Clipboard text after 'y' on the row `downs` j presses down (vim selection), in the current view.
std::string YankAfter(App& app, TraceWindowState& trace_window, const WorkspaceTab& tab, int downs)
{
    ImGuiIO& io = ImGui::GetIO();
    for (int i = 0; i < downs; ++i)
    {
        io.AddInputCharactersUTF8("j");
        DrawFrame(app, trace_window, tab);
    }
    ImGui::SetClipboardText("");
    io.AddInputCharactersUTF8("y");
    DrawFrame(app, trace_window, tab);
    for (int i = 0; i < 3 && trace_window.yank_pending; ++i)
    {
        DrawFrame(app, trace_window, tab);
    }
    ImGui::GetIO().AddInputCharacter('y'); // the copy menu is open: y = the whole row
    DrawFrame(app, trace_window, tab);
    return ImGui::GetClipboardText();
}

} // namespace

TEST_CASE("y copies the selected row, with Index in the Log view")
{
    const UiTest ui;
    for (const TraceViewMode mode : {TraceViewMode::kAggregated, TraceViewMode::kRolling})
    {
        CAPTURE(static_cast<int>(mode));
        App app;
        TraceWindowState trace_window;
        trace_window.modes[0] = mode;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        const BusMessage msgs[] = {Frame(0x100, {1}, 0, 1), Frame(0x200, {0xAB}, 0, 2), Frame(0x300, {3}, 0, 3)};
        TraceAppend(app.trace, msgs);
        DrawFrame(app, trace_window, tab, 1000.0f, true);
        DrawFrame(app, trace_window, tab);
        const std::string line = YankAfter(app, trace_window, tab, 2); // row 2 of 3: 0x200
        CHECK(line.starts_with("2\t") == (mode == TraceViewMode::kRolling));
        CHECK(line.find("0x200") != std::string::npos);
        CHECK(line.find("AB") != std::string::npos);
        CHECK_FALSE(line.ends_with("\t3"));
        CHECK(line.find('\n') == std::string::npos);
    }
}

TEST_CASE("y on a Monitor row with DBC signals includes expanded signal rows")
{
    const UiTest ui;
    {
        App app;
        auto db = std::make_shared<CanDb>();
        REQUIRE(DbcParse("VERSION \"\"\n\nBU_: ECU\n\nBO_ 256 Engine: 2 ECU\n"
                          " SG_ Speed : 0|8@1+ (1,0) [0|255] \"rpm\" ECU\n"
                          " SG_ Temp : 8|8@1+ (1,-40) [-40|215] \"degC\" ECU\n",
                          *db));
        app.setup.networks.push_back({.name = "Net", .can_dbs = {db}});
        SetupRebuildCache(app.setup);
        TraceWindowState trace_window;
        const WorkspaceTab tab{.title = "Trace", .uid = 1};
        const BusMessage msgs[] = {Frame(0x100, {7, 60}, 0, 1), Frame(0x200, {1}, 0, 2)};
        TraceAppend(app.trace, msgs);
        DrawFrame(app, trace_window, tab, 1000.0f, true);
        DrawFrame(app, trace_window, tab);
        std::string line = YankAfter(app, trace_window, tab, 1);
        CHECK_FALSE(line.starts_with("1\t"));
        CHECK(line.find("Engine") != std::string::npos);
        CHECK_FALSE(line.ends_with("\t2"));

        // Expand row 0 (tree node id: table id -> PushID(agg index) -> the row's order as a
        // pointer, in the table's scroll window).
        const ImGuiTable* table = AggTable();
        REQUIRE(table != nullptr);
        const int agg_index = 0;
        const ImGuiID row_seed = ImHashData(&agg_index, sizeof(int), table->ID);
        const void* ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(trace_window.agg[0].order));
        const ImGuiID tree = ImHashData(&ptr, sizeof(void*), row_seed);
        ImGui::ActivateItemByID(tree);
        DrawFrame(app, trace_window, tab);
        CHECK(table->InnerWindow->StateStorage.GetInt(tree) == 1);
        ImGui::SetClipboardText("");
        ImGui::GetIO().AddInputCharactersUTF8("y");
        DrawFrame(app, trace_window, tab);
        for (int i = 0; i < 3 && trace_window.yank_pending; ++i)
        {
            DrawFrame(app, trace_window, tab);
        }
        ImGui::GetIO().AddInputCharacter('y'); // the copy menu is open: y = the whole row
        DrawFrame(app, trace_window, tab);
        line = ImGui::GetClipboardText();
        CHECK_FALSE(line.starts_with("1\t"));
        CHECK(line.find("\nSpeed\t7 rpm") != std::string::npos);
        CHECK(line.find("\nTemp\t20 degC") != std::string::npos);
        CHECK(line.find("0x200") == std::string::npos);

        // The header menu can still enable Index, without losing the expanded signals.
        const_cast<ImGuiTable*>(table)->Columns[0].IsUserEnabledNextFrame = true;
        DrawFrame(app, trace_window, tab);
        CHECK(table->Columns[0].IsEnabled);
        CHECK(table->InnerWindow->StateStorage.GetInt(tree) == 1);
    }
}

TEST_CASE("trace window settings round-trip through the workspace XML")
{
    std::deque<Iface> ifaces;
    static const DriverOps kFake = {.name = "Fake"};
    for (const char* name : {"fake0", "fake1"})
    {
        Iface& iface = ifaces.emplace_back();
        iface.ops = &kFake;
        iface.info.name = name;
    }
    TraceWindowState a;
    a.modes[0] = TraceViewMode::kRolling;
    a.modes[2] = TraceViewMode::kRolling;
    a.ts_mode = TimestampMode::kAbsoluteUtc;
    a.decimal = true;
    a.filter.text = "Engine";
    a.filter.show_tx = false;
    a.filter.hidden_ifaces = {1};
    pugi::xml_document doc;
    TraceWindowSaveXml(a, ifaces, doc.append_child("tracewindow"));
    const pugi::xml_node element = doc.child("tracewindow");
    CHECK(std::string(element.attribute("monitor-view").as_string()) == "log");
    CHECK(std::string(element.child("hidden-interface").attribute("interface").as_string()) == "fake1");

    TraceWindowState trace_window;
    TraceWindowLoadXml(trace_window, ifaces, element);
    CHECK(trace_window.modes[0] == TraceViewMode::kRolling);
    CHECK(trace_window.modes[1] == TraceViewMode::kRolling); // the UDS default, saved as "log"
    CHECK(trace_window.modes[2] == TraceViewMode::kRolling);
    CHECK(trace_window.ts_mode == TimestampMode::kAbsoluteUtc);
    CHECK(trace_window.decimal);
    CHECK(trace_window.filter.text == "Engine");
    CHECK(trace_window.filter_edit == "Engine");
    CHECK_FALSE(trace_window.filter.show_tx);
    CHECK(trace_window.filter.show_rx);
    CHECK(trace_window.filter.hidden_ifaces == std::set<uint16_t>{1});
}
