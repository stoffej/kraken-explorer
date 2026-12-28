#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

#include "ui/graph.h"

namespace
{

GraphSignal Sig(const char* unit, int axis = -1, double min = 0.0, double max = 0.0)
{
    GraphSignal signal;
    signal.unit = unit;
    signal.axis = axis;
    signal.min = min;
    signal.max = max;
    return signal;
}

} // namespace

TEST_CASE("slots: one per unit, manual axis wins and is skipped by automatic ones")
{
    const std::vector<GraphSignal> signals{Sig("V"), Sig("A"), Sig("V"), Sig("rpm", 0), Sig("%"), Sig("C"), Sig("bar")};
    // slot 0 is taken by the manual rpm -> V=1, A=2; Y1..Y3 are then full and no range is known,
    // so %, C and bar join the first slot. Manual slots beyond Y3 still make a second plot.
    CHECK(GraphAssignSlots(signals) == std::vector<int>{1, 2, 1, 0, 0, 0, 0});
    CHECK(GraphAssignSlots(std::vector<GraphSignal>{Sig("V"), Sig("A", 4)}) == std::vector<int>{0, 4});
}

TEST_CASE("slots: automatic axis by unit and range, at most Y1..Y3, then nearest range")
{
    // rpm 0..8000, degC -40..150, bar 0..10: three units -> three axes; the second degC shares.
    CHECK(GraphAssignSlots(std::vector<GraphSignal>{Sig("rpm", -1, 0, 8000), Sig("degC", -1, -40, 150), Sig("bar", -1, 0, 10),
                                                      Sig("degC", -1, 0, 120)})
          == std::vector<int>{0, 1, 2, 1});
    // Same unit, ranges 100x apart: own axis.
    CHECK(GraphAssignSlots(std::vector<GraphSignal>{Sig("V", -1, 0, 5), Sig("V", -1, 0, 500)}) == std::vector<int>{0, 1});
    // Same unit within 10x: shared.
    CHECK(GraphAssignSlots(std::vector<GraphSignal>{Sig("V", -1, 0, 5), Sig("V", -1, 0, 40)}) == std::vector<int>{0, 0});
    // Full: a 4th unit (0..9000) goes to the rpm axis (0..8000), the nearest range.
    CHECK(GraphAssignSlots(std::vector<GraphSignal>{Sig("rpm", -1, 0, 8000), Sig("degC", -1, -40, 150), Sig("bar", -1, 0, 10),
                                                      Sig("m", -1, 0, 9000)})
          == std::vector<int>{0, 1, 2, 0});
}

TEST_CASE("cursors: sample-and-hold value at A and B, B - A, delta-t text")
{
    GraphSignal signal;
    signal.t = {1.0, 2.0, 3.0};
    signal.v = {10.0, 20.0, 35.0};
    CHECK(std::isnan(GraphValueAt(signal.t, signal.v, 0.5))); // before the first sample: none
    CHECK(GraphValueAt(signal.t, signal.v, 1.0) == 10.0);      // exactly on a sample
    CHECK(GraphValueAt(signal.t, signal.v, 2.9) == 20.0);      // held until the next one
    CHECK(GraphValueAt(signal.t, signal.v, 99.0) == 35.0);
    CHECK(std::isnan(GraphValueAt({}, {}, 1.0)));
    CHECK(GraphCursorValues(signal, 1.5, 3.0) == std::array<double, 3>{10.0, 35.0, 25.0});
    CHECK(GraphCursorValues(signal, 3.0, 1.5) == std::array<double, 3>{35.0, 10.0, -25.0});
    // Cached until a cursor moves or samples are added.
    signal.v[2] = 99.0;
    CHECK(GraphCursorValues(signal, 3.0, 1.5)[0] == 35.0);
    signal.t.push_back(4.0);
    signal.v.push_back(40.0);
    CHECK(GraphCursorValues(signal, 3.0, 1.5)[0] == 99.0);
    const auto none = GraphCursorValues(signal, 0.0, 2.0);
    CHECK(std::isnan(none[0]));
    CHECK(none[1] == 20.0);
    CHECK(std::isnan(none[2]));

    CHECK(GraphDeltaTText(1.0, 1.0125) == "\u0394t = 12.5 ms  (1/\u0394t = 80 Hz)");
    CHECK(GraphDeltaTText(2.0, 1.5) == "\u0394t = -500 ms  (1/\u0394t = 2 Hz)");
    CHECK(GraphDeltaTText(3.0, 3.0) == "\u0394t = 0 ms  (1/\u0394t = - Hz)");
}

TEST_CASE("decimate: few points pass through with one neighbour each side")
{
    const std::vector<double> times{0, 1, 2, 3, 4, 5};
    const std::vector<double> values{0, 10, 20, 30, 40, 50};
    std::vector<double> out_times, out_values;
    GraphDecimate(times, values, 2.0, 3.0, 100, out_times, out_values);
    CHECK(out_times == std::vector<double>{1, 2, 3, 4});
    CHECK(out_values == std::vector<double>{10, 20, 30, 40});
}

TEST_CASE("decimate: many points keep min and max per bucket in time order")
{
    std::vector<double> times, values;
    for (int i = 0; i < 1000; ++i)
    {
        times.push_back(i * 0.01);         // 0 .. 9.99
        values.push_back(i == 123 ? 99.0 : i == 456 ? -99.0 : 0.0);
    }
    std::vector<double> out_times, out_values;
    GraphDecimate(times, values, 0.0, 10.0, 10, out_times, out_values);
    CHECK(out_times.size() <= 2 * 12);
    CHECK(std::is_sorted(out_times.begin(), out_times.end()));
    CHECK(std::count(out_values.begin(), out_values.end(), 99.0) == 1);
    CHECK(std::count(out_values.begin(), out_values.end(), -99.0) == 1);
}

TEST_CASE("lod: a window at every level keeps a spike's min and max; the level obeys 4 x pixels")
{
    // 64 * 64 * 8 samples at 1 ms with one spike up and one down; top = 4 gives three levels.
    const std::size_t count = kGraphLodFan * kGraphLodFan * 8;
    std::vector<double> times(count), values(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        times[i] = static_cast<double>(i) * 1e-3;
        values[i] = std::sin(static_cast<double>(i) * 0.01);
    }
    values[12345] = 50.0;
    values[23456] = -50.0;
    const GraphLod lod = GraphLodBuild(times, values, 4);
    REQUIRE(lod.t.size() == 3);
    CHECK(lod.t[1].size() == 2 * count / kGraphLodFan);             // 512 buckets, two points each
    CHECK(lod.t[2].size() == 2 * lod.t[1].size() / kGraphLodFan); // 16 buckets
    std::vector<double> out_times, out_values;
    for (std::size_t level = 0; level < lod.t.size(); ++level)
    {
        GraphLodWindow(lod, level, 10.0, 30.0, out_times, out_values); // both spikes (12.345 s, 23.456 s) inside
        CHECK(std::is_sorted(out_times.begin(), out_times.end()));
        CHECK(out_times.front() <= 10.0);
        CHECK(out_times.back() >= 30.0);
        CHECK(*std::max_element(out_values.begin(), out_values.end()) == 50.0);
        CHECK(*std::min_element(out_values.begin(), out_values.end()) == -50.0);
        GraphLodWindow(lod, level, 13.0, 20.0, out_times, out_values); // neither (but the neighbour before 13 s may be the 12.345 s spike)
        for (std::size_t i = 0; i < out_times.size(); ++i)
        {
            CHECK((out_times[i] < 13.0 || out_times[i] > 20.0 || std::abs(out_values[i]) < 50.0));
        }
        CHECK(out_times.front() <= 13.0);
        CHECK(out_times.back() >= 20.0);
    }
    // Level 2 has 16 buckets over the whole series: enough for 4 pixels, not 5; level 1 has 512.
    CHECK(GraphLodLevel(lod, 0.0, 40.0, 4) == 2);
    CHECK(GraphLodLevel(lod, 0.0, 40.0, 5) == 1);
    CHECK(GraphLodLevel(lod, 0.0, 40.0, 129) == 0);
    const auto buckets = [&](std::size_t level, double start_time, double end_time)
    {
        const std::vector<double>& level_times = lod.t[level];
        const auto low = std::lower_bound(level_times.begin(), level_times.end(), start_time);
        const auto high = std::upper_bound(low, level_times.end(), end_time);
        return static_cast<std::size_t>(high - low) / (level == 0 ? 1 : 2);
    };
    for (const int pixels : {1, 2, 3, 4, 5, 50, 77, 78, 79, 100, 2000, 10000})
    {
        const std::size_t level = GraphLodLevel(lod, 5.0, 25.0, pixels);
        CHECK((level == 0 || buckets(level, 5.0, 25.0) >= 4 * static_cast<std::size_t>(pixels)));
        CHECK((level + 1 == lod.t.size() || buckets(level + 1, 5.0, 25.0) < 4 * static_cast<std::size_t>(pixels)));
    }
    CHECK(GraphLodBuild({}, {}).t.size() == 1); // an empty series is one empty level
}

TEST_CASE("xy pair: each Y takes the latest X at or before its time (sample-and-hold)")
{
    // X: 0,1,2,3 at 0,10,20,30 ms; Y: 10,11,12 at 5,15,25 ms -> (0,10), (1,11), (2,12) by hand
    const std::vector<double> x_times{0.000, 0.010, 0.020, 0.030};
    const std::vector<double> x_values{0, 1, 2, 3};
    const std::vector<double> y_times{0.005, 0.015, 0.025};
    const std::vector<double> y_values{10, 11, 12};
    std::vector<double> out_x, out_y;
    GraphXyPair(x_times, x_values, y_times, y_values, 0.0, 1.0, out_x, out_y);
    CHECK(out_x == std::vector<double>{0, 1, 2});
    CHECK(out_y == std::vector<double>{10, 11, 12});

    // Y at exactly an X time pairs with that X; Y before the first X is dropped; window clips Y.
    const std::vector<double> yt2{-0.001, 0.010, 0.030, 0.040};
    const std::vector<double> yv2{9, 20, 30, 40};
    GraphXyPair(x_times, x_values, yt2, yv2, -1.0, 0.035, out_x, out_y);
    CHECK(out_x == std::vector<double>{1, 3});
    CHECK(out_y == std::vector<double>{20, 30});
    GraphXyPair(x_times, x_values, y_times, y_values, 0.012, 0.030, out_x, out_y); // window starts mid-series
    CHECK(out_x == std::vector<double>{1, 2});
    CHECK(out_y == std::vector<double>{11, 12});
}

// Headless frames of the real window: 4 units -> 2 subplots (linked X), Y1..Y3 on the first.
#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>
#include <implot_internal.h>

#include "app.h"
#include "ui/theme.h"
#include "ui/workspace_tabs.h"

TEST_CASE("graph window draws three Y axes plus a second subplot without asserting")
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);

    App app;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        WorkspaceTab* tab = DrawWorkspace(app);
        DrawGraphWindows(app, tab);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame(); // creates the tab and its docked "Graph"
    REQUIRE(app.workspace.tabs.size() == 1);
    REQUIRE(app.workspace.tabs[0].graphs.size() == 1);
    GraphState& graph = app.workspace.tabs[0].graphs[0];
    for (const char* unit : {"V", "A", "rpm", "%", "V"})
    {
        GraphSignal signal = Sig(unit, std::string_view(unit) == "%" ? 3 : -1); // % on Y1 of a second plot
        signal.name = std::string("sig_") + unit + std::to_string(graph.signals.size());
        signal.kind = GraphSignalKind::kBusLoad; // no DBC needed: ingest only matches iface -1
        signal.iface = -1;
        for (int i = 0; i < 5000; ++i)
        {
            signal.t.push_back(i * 0.01);
            signal.v.push_back(std::sin(i * 0.05) * (1.0 + static_cast<double>(graph.signals.size())));
        }
        graph.signals.push_back(std::move(signal));
    }
    graph.cursor_on = true;
    graph.cursor_a = 25.0;
    graph.cursor_b = 30.0;
    graph.statistics = true;
    graph.downsample = 2;
    for (int i = 0; i < 6; ++i)
    {
        frame();
    }
    CHECK(GraphAssignSlots(graph.signals) == std::vector<int>{0, 1, 2, 3, 0});
    const ImPlotContext* ctx = ImPlot::GetCurrentContext();
    CHECK(ctx->Subplots.GetBufSize() == 1);
    CHECK(ctx->Plots.GetBufSize() >= 2);
    CHECK(ImGui::FindWindowByName(WorkspaceWindowName(app.workspace.tabs[0], "Graph").c_str()) != nullptr);
    for (GraphView view : {GraphView::kXy, GraphView::kText, GraphView::kGauge})
    {
        graph.view = view;
        frame();
    }
    // PNG export: every view and style draws a 4K window off screen; its draw lists (the plot is a
    // child window) go to main.cpp, the Y ranges are the ones on screen.
    graph.view = GraphView::kTimeSeries;
    frame();
    REQUIRE(graph.y_shown.size() >= 4);
    CHECK(graph.y_shown[0][1] > graph.y_shown[0][0]);
    graph.png.size = 4; // 3840 x 2160
    for (GraphView view : {GraphView::kTimeSeries, GraphView::kXy, GraphView::kText, GraphView::kGauge})
    {
        for (GraphPngStyle style : {GraphPngStyle::kKraken, GraphPngStyle::kLight, GraphPngStyle::kPrint, GraphPngStyle::kTransparent})
        {
            INFO(static_cast<int>(view), " ", static_cast<int>(style));
            graph.view = view;
            graph.png.style = style;
            graph.png_path = "/tmp/x.png";
            frame();
            REQUIRE(app.png_export.has_value());
            CHECK(app.png_export->w == 3840);
            CHECK(app.png_export->h == 2160);
            CHECK(app.png_export->transparent == (style == GraphPngStyle::kTransparent));
            CHECK(app.png_export->lists.size() >= 2); // the window and the plot's child
            int vertices = 0;
            for (const ImDrawList* draw_list : app.png_export->lists)
            {
                vertices += draw_list->VtxBuffer.Size;
            }
            CHECK(vertices > (view == GraphView::kText ? 200 : 1000)); // Text: value cards only
            CHECK(graph.png_path.empty());
            app.png_export.reset();
        }
    }
    CHECK(GraphPngScale(graph.png, 2160) == doctest::Approx(2.4f));
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}

TEST_CASE("statistics: window min/max/mean/median, cached until range or data change, max every 250 ms")
{
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);

    App app;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        WorkspaceTab* tab = DrawWorkspace(app);
        DrawGraphWindows(app, tab);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame();
    REQUIRE(app.workspace.tabs.size() == 1);
    GraphState& graph = app.workspace.tabs[0].graphs[0];
    GraphSignal s = Sig("V");
    s.kind = GraphSignalKind::kBusLoad;
    s.name = "stat";
    s.t = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    s.v = {5, 1, 4, 2, 3, 10, 20, 30, 40, 50};
    graph.signals.push_back(std::move(s));
    graph.statistics = true;
    graph.follow = false;
    graph.x_min = 0.0;
    graph.x_max = 4.0;
    frame();
    const GraphSignal& signal = graph.signals[0];
    REQUIRE(graph.x_max == 4.0);
    CHECK(std::array{signal.stats[0], signal.stats[1], signal.stats[2], signal.stats[3]} == std::array<double, 4>{1, 5, 3, 3}); // {5,1,4,2,3} by hand
    CHECK(signal.stats[4] == doctest::Approx(1.4142136)); // std dev: sqrt((4 + 4 + 1 + 1 + 0) / 5)

    graph.x_max = 9.0;
    frame(); // range changed, but the last recompute was < 250 ms ago: still the old window
    CHECK(std::array{signal.stats[0], signal.stats[1], signal.stats[2], signal.stats[3]} == std::array<double, 4>{1, 5, 3, 3});
    graph.signals[0].stats_wall = -1e9; // as if 250 ms passed
    frame();
    CHECK(std::array{signal.stats[0], signal.stats[1], signal.stats[2], signal.stats[3]} == std::array<double, 4>{1, 50, 16.5, 7.5}); // mean 165/10, median (5+10)/2

    // Cursors on: the statistics cover A..B (either order), not the visible window.
    graph.cursor_on = true;
    graph.cursor_a = 9.0;
    graph.cursor_b = 5.0;
    graph.signals[0].stats_wall = -1e9;
    frame();
    CHECK(std::array{signal.stats[0], signal.stats[1], signal.stats[2], signal.stats[3]} == std::array<double, 4>{10, 50, 30, 30}); // {10,20,30,40,50}
    graph.cursor_on = false;

    graph.x_min = 20.0;
    graph.x_max = 30.0;
    graph.signals[0].stats_wall = -1e9;
    frame();
    CHECK(std::isnan(signal.stats[0])); // empty window
    CHECK(std::isnan(signal.stats[4]));
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}

TEST_CASE("a drag-drop payload over a plot with unused Y2/Y3 does not assert")
{
    // Moving a floating window (a docking payload) over the plot asserted 'id != 0' in
    // BeginDragDropTargetCustom: the drop target was asked for Y2/Y3 that were never set up.
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);

    App app;
    bool drag = false;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        if (drag && ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceExtern))
        {
            ImGui::SetDragDropPayload("TEST_PAYLOAD", nullptr, 0);
            ImGui::EndDragDropSource();
        }
        WorkspaceTab* tab = DrawWorkspace(app);
        DrawGraphWindows(app, tab);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame();
    REQUIRE(app.workspace.tabs.size() == 1);
    GraphState& graph = app.workspace.tabs[0].graphs[0];
    GraphSignal signal = Sig("V");
    signal.kind = GraphSignalKind::kBusLoad;
    signal.t = {0.0, 1.0};
    signal.v = {0.0, 1.0};
    graph.signals.push_back(std::move(signal)); // Y1 only
    frame();
    const ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(app.workspace.tabs[0], "Graph").c_str());
    REQUIRE(window != nullptr);
    io.AddMousePosEvent(window->Pos.x + window->Size.x * 0.75f, window->Pos.y + window->Size.y * 0.5f); // over the plot
    drag = true;
    for (int i = 0; i < 4; ++i)
    {
        frame();
    }
    CHECK(ImGui::GetDragDropPayload() != nullptr);
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}

#include <deque>
#include <memory>
#include <string>
#include <string_view>

#include <pugixml.hpp>

#include "db/model/can_db.h"
#include "ui_test.h" // kFakeDriver

namespace
{

// Net A: Engine (0x100) with Rpm + Temp, interface fake0 on the Fake driver at 250 kbit/s.
void MakeSetup(Setup& setup, std::deque<Iface>& ifaces, bool with_temp = true)
{
    auto db = std::make_shared<CanDb>();
    CanDbMessage& msg = db->messages[0x100];
    msg.name = "Engine";
    msg.raw_id = 0x100;
    msg.signals.push_back({.name = "Rpm", .length = 16, .unit = "rpm"});
    if (with_temp)
    {
        msg.signals.push_back({.name = "Temp", .start_bit = 16, .length = 8, .unit = "C"});
    }
    SetupNetwork net{.name = "Net A"};
    net.interfaces.push_back({.driver = "Fake", .name = "fake0", .bitrate = 250000});
    net.can_dbs.push_back(db);
    setup.networks.push_back(std::move(net));
    Iface& iface = ifaces.emplace_back();
    iface.ops = &kFakeDriver;
    iface.info.name = "fake0";
}

GraphSignal CanSigOf(const Setup& setup, const char* name, uint32_t color)
{
    const CanDbMessage& msg = setup.networks[0].can_dbs[0]->messages.at(0x100);
    GraphSignal signal;
    signal.kind = GraphSignalKind::kCan;
    signal.network = "Net A";
    signal.can_msg = &msg;
    signal.can_sig = CanDbFindSignal(msg, name);
    signal.can_raw_id = 0x100;
    signal.name = name;
    signal.parent = "Engine";
    signal.color = color;
    return signal;
}

} // namespace

TEST_CASE("workspace XML: graph config round trip, missing signals dropped")
{
    Setup setup;
    std::deque<Iface> ifaces;
    MakeSetup(setup, ifaces);
    std::vector<GraphState> graphs(2);
    graphs[1].id = 3;
    graphs[1].standalone = true;
    GraphState& g = graphs[0];
    g.view = GraphView::kXy;
    g.x_signal = 1;
    g.statistics = true;
    g.cursor_on = true;
    g.cursor_a = 1.25;
    g.cursor_b = -3.5e-4;
    g.duration = 4;
    g.downsample = 5;
    g.columns = 3;
    g.signals.push_back(CanSigOf(setup, "Rpm", 0xFF0000FF));
    g.signals.push_back(CanSigOf(setup, "Temp", 0xFF00FF00));
    g.signals.back().axis = 4;
    g.signals.back().hidden = true;
    GraphSignal load;
    load.kind = GraphSignalKind::kBusLoad;
    load.iface = 0;
    load.name = "Bus Load - fake0";
    load.color = 0x80FFFFFF;
    g.signals.push_back(load);

    pugi::xml_document doc;
    GraphSaveXml(graphs, ifaces, doc.append_child("tab"));
    std::vector<GraphState> back;
    GraphLoadXml(back, setup, ifaces, doc.child("tab"));
    REQUIRE(back.size() == 2);
    CHECK(back[1].id == 3);
    CHECK(back[1].standalone);
    CHECK(back[1].view == GraphView::kTimeSeries);
    CHECK(back[1].signals.empty());
    const GraphState& graph = back[0];
    CHECK(graph.id == 0);
    CHECK_FALSE(graph.standalone);
    CHECK(graph.view == GraphView::kXy);
    CHECK(graph.x_signal == 1);
    CHECK(graph.statistics);
    CHECK(graph.cursor_on);
    CHECK(graph.cursor_a == 1.25);
    CHECK(graph.cursor_b == -3.5e-4);
    CHECK(back[1].cursor_a == 0.0);
    CHECK(graph.duration == 4);
    CHECK(graph.downsample == 5);
    CHECK(graph.columns == 3);
    REQUIRE(graph.signals.size() == 3);
    const CanDbMessage& msg = setup.networks[0].can_dbs[0]->messages.at(0x100);
    CHECK(graph.signals[0].kind == GraphSignalKind::kCan);
    CHECK(graph.signals[0].can_sig == &msg.signals[0]);
    CHECK(graph.signals[0].can_msg == &msg);
    CHECK(graph.signals[0].network == "Net A");
    CHECK(graph.signals[0].unit == "rpm");
    CHECK(graph.signals[0].color == 0xFF0000FF);
    CHECK(graph.signals[0].axis == -1);
    CHECK_FALSE(graph.signals[0].hidden);
    CHECK(graph.signals[1].can_sig == &msg.signals[1]);
    CHECK(graph.signals[1].axis == 4);
    CHECK(graph.signals[1].hidden);
    CHECK(graph.signals[2].kind == GraphSignalKind::kBusLoad);
    CHECK(graph.signals[2].iface == 0);
    CHECK(graph.signals[2].bitrate == 250000);
    CHECK(graph.signals[2].name == "Bus Load - fake0");
    CHECK(graph.signals[2].color == 0x80FFFFFF);

    // Same file against a setup without Temp: Temp (the X signal) is dropped with a warning.
    Setup other;
    std::deque<Iface> other_ifaces;
    MakeSetup(other, other_ifaces, false);
    std::vector<GraphState> partial;
    GraphLoadXml(partial, other, other_ifaces, doc.child("tab"));
    REQUIRE(partial.size() == 2);
    REQUIRE(partial[0].signals.size() == 2);
    CHECK(partial[0].signals[0].name == "Rpm");
    CHECK(partial[0].signals[1].kind == GraphSignalKind::kBusLoad);
    CHECK(partial[0].x_signal == 1); // the dropped X (index 1) falls back onto the next signal

    // A tab without <graph> (older workspaces) adds nothing.
    std::vector<GraphState> none;
    GraphLoadXml(none, setup, ifaces, doc.append_child("tab2"));
    CHECK(none.empty());
}

TEST_CASE("value text: float32 at float precision, integer signals at the decimals of their factor")
{
    CanDbSignal f32{.value_type = SignalValueType::kFloat32};
    CanDbSignal f64{.value_type = SignalValueType::kFloat64};
    CanDbSignal i32{.factor = 0.5};
    GraphSignal signal;
    signal.can_sig = &f32;
    CHECK(GraphFormatValue(signal, static_cast<double>(0.1f)) == "0.1");
    CHECK(GraphFormatValue(signal, static_cast<double>(123456.7f)) == "123456.7");
    CHECK(GraphFormatValue(signal, static_cast<double>(1.5e-8f)) == "1.5e-08");
    signal.can_sig = &f64;
    CHECK(GraphFormatValue(signal, 0.1 + 0.2) == "0.3");
    CHECK(GraphFormatValue(signal, 123456.789012) == "123456.789012");
    CHECK(GraphFormatValue(signal, std::nan("")) == "-");
    signal.can_sig = &i32;
    CHECK(GraphFormatValue(signal, 1234.5) == "1234.5");
    // T87b F1: %.6g cut a 1e-07 latitude to 89.909 and 0.01 m depth to 11000
    CanDbSignal lat{.length = 32, .factor = 1e-07};
    signal.can_sig = &lat;
    CHECK(GraphFormatValue(signal, CanSignalRawToPhysical(lat, 899089582)) == "89.9089582");
    CanDbSignal depth{.length = 32, .is_unsigned = true, .factor = 0.01};
    signal.can_sig = &depth;
    CHECK(GraphFormatValue(signal, CanSignalRawToPhysical(depth, 1099999)) == "10999.99");
    // computed values (cursor B - A, mean) without float noise: "2.83", not "2.83000000000000"
    CHECK(GraphFormatValue(signal, CanSignalRawToPhysical(depth, 1099999) - CanSignalRawToPhysical(depth, 1099716)) == "2.83");
    CHECK(GraphFormatValue(signal, -0.001) == "0.00");
    CanDbSignal deg{.length = 16, .factor = 0.0057};
    signal.can_sig = &deg;
    CHECK(GraphFormatValue(signal, 5.1 - 0.0000000001) == "5.1000");
    signal.kind = GraphSignalKind::kBusLoad;
    signal.can_sig = nullptr;
    CHECK(GraphFormatValue(signal, 42.0) == "42");
}

TEST_CASE("signal list: j/k select a row, Space toggles its visibility")
{
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);

    App app;
    ImGuiWindow* list = nullptr;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        if (list != nullptr)
        {
            ImGui::FocusWindow(list);
        }
        WorkspaceTab* tab = DrawWorkspace(app);
        DrawGraphWindows(app, tab);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame();
    REQUIRE(app.workspace.tabs.size() == 1);
    GraphState& graph = app.workspace.tabs[0].graphs[0];
    for (const char* name : {"a", "b", "c"})
    {
        GraphSignal signal = Sig("V");
        signal.kind = GraphSignalKind::kBusLoad;
        signal.name = name;
        graph.signals.push_back(std::move(signal));
    }
    frame();
    for (ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
    {
        if (std::string_view(window->Name).find("/##list_") != std::string_view::npos && window->ParentWindow != nullptr
            && std::string_view(window->ParentWindow->Name).find("/##side_") != std::string_view::npos)
        {
            list = window;
        }
    }
    REQUIRE(list != nullptr);
    const auto type = [&](char character)
    {
        io.AddInputCharacter(static_cast<unsigned>(character));
        frame();
    };
    CHECK(graph.selected == -1);
    type('j');
    CHECK(graph.selected == 0);
    type('j');
    type('j');
    type('j'); // clamped at the last row
    CHECK(graph.selected == 2);
    type('k');
    CHECK(graph.selected == 1);
    io.AddKeyEvent(ImGuiKey_Space, true);
    frame();
    io.AddKeyEvent(ImGuiKey_Space, false);
    frame();
    CHECK(graph.signals[1].hidden);
    CHECK_FALSE(graph.signals[0].hidden);
    CHECK_FALSE(graph.signals[2].hidden);
    io.AddKeyEvent(ImGuiKey_Space, true);
    frame();
    io.AddKeyEvent(ImGuiKey_Space, false);
    frame();
    CHECK_FALSE(graph.signals[1].hidden);

    // Unfocused list: the keys belong to someone else.
    list = nullptr;
    ImGui::NewFrame();
    ImGui::FocusWindow(nullptr);
    ImGui::EndFrame();
    type('k');
    CHECK(graph.selected == 1);
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}

TEST_CASE("legend and signal list: equal signal names of different messages read Message.Signal")
{
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);

    App app;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        WorkspaceTab* tab = DrawWorkspace(app);
        DrawGraphWindows(app, tab);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame();
    REQUIRE(app.workspace.tabs.size() == 1);
    GraphState& graph = app.workspace.tabs[0].graphs[0];
    for (const char* parent : {"IMU_axisX_80", "IMU_axisY_80"})
    {
        GraphSignal signal = Sig("deg");
        signal.kind = GraphSignalKind::kLin; // no DBC needed, and not re-resolved away like a CAN signal
        signal.parent = parent;
        signal.name = "Angle";
        signal.t = {0.0, 1.0};
        signal.v = {1.0, 2.0};
        graph.signals.push_back(std::move(signal));
    }
    CHECK(GraphSignalLabel(graph.signals[0]) == "IMU_axisX_80.Angle"); // the signal list's row text
    CHECK(GraphSignalLabel(graph.signals[1]) == "IMU_axisY_80.Angle");
    for (int i = 0; i < 3; ++i)
    {
        frame();
    }
    std::vector<std::string> legend;
    ImPlotContext& plot_context = *ImPlot::GetCurrentContext();
    for (int k = 0; k < plot_context.Plots.GetBufSize(); ++k)
    {
        ImPlotItemGroup& items = plot_context.Plots.GetByIndex(k)->Items;
        for (int j = 0; j < items.GetLegendCount(); ++j)
        {
            const std::string_view label = items.GetLegendLabel(j);
            legend.emplace_back(label.substr(0, label.find("##")));
        }
    }
    CHECK(std::ranges::count(legend, "IMU_axisX_80.Angle") == 1);
    CHECK(std::ranges::count(legend, "IMU_axisY_80.Angle") == 1);
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}

TEST_CASE("remove keeps the XY X signal; a new signal gets an unused colour; Text view follows the window")
{
    ImGui::CreateContext();
    ImPlot::CreateContext();
    GraphState graph;
    for (int k = 0; k < 4; ++k)
    {
        GraphSignal signal = Sig("V");
        signal.name = std::string(1, static_cast<char>('a' + k));
        signal.color = GraphNextColor(graph);
        graph.signals.push_back(std::move(signal));
    }
    graph.x_signal = 2; // "c"
    GraphRemoveSignal(graph, 0);
    REQUIRE(graph.signals.size() == 3);
    CHECK(graph.signals[static_cast<std::size_t>(graph.x_signal)].name == "c");
    GraphRemoveSignal(graph, 2); // after X: X stays
    CHECK(graph.signals[static_cast<std::size_t>(graph.x_signal)].name == "c");

    // "a" (colour 0) and "d" (colour 3) are gone: the next two take exactly those colours.
    const uint32_t first_color = ImGui::ColorConvertFloat4ToU32(ImPlot::GetColormapColor(0));
    CHECK(GraphNextColor(graph) == first_color);
    for (const GraphSignal& signal : graph.signals)
    {
        CHECK(signal.color != first_color);
    }
    ImPlot::DestroyContext();
    ImGui::DestroyContext();

    // Finding 2: the time window also advances in Text view (statistics use it).
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);
    App app;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        WorkspaceTab* tab = DrawWorkspace(app);
        DrawGraphWindows(app, tab);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame();
    GraphState& main = app.workspace.tabs[0].graphs[0];
    main.view = GraphView::kText;
    main.follow = true;
    main.duration = 0; // All: [0, max(now, 1)]
    main.x_min = 5.0;
    main.x_max = 60.0;
    frame();
    CHECK(main.x_min == 0.0);
    CHECK(main.x_max == 1.0);
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>
#include <unistd.h>

#include "db/dbc/dbc_parser.h"
#include "ui/frame_cache.h"

TEST_CASE("conditional logging: no live frames are taken while armed, the graph starts when triggered")
{
    App app;
    SetupNetwork& net = app.setup.networks.emplace_back();
    net.name = "net";
    net.can_dbs.push_back(std::make_shared<CanDb>());
    REQUIRE(DbcParse("BO_ 273 Msg: 1 ECU\n SG_ Sig : 0|8@1+ (1,0) [0|255] \"\" Vector__XXX\n", *net.can_dbs[0]));
    SetupRebuildCache(app.setup);
    GraphState graph;
    GraphSignal& signal = graph.signals.emplace_back();
    signal.network = "net";
    signal.name = "Sig";
    signal.can_raw_id = 0x111;
    const auto push = [&](int64_t timestamp_ns, uint8_t byte)
    {
        BusMessage message{.id = 0x111, .ts_ns = timestamp_ns};
        SetLength(message, 1);
        message.data[0] = byte;
        TraceAppend(app.trace, {&message, 1});
    };
    app.conditional_logging.config.enabled = true; // armed: no condition holds yet
    push(1'000'000, 1);
    GraphIngest(graph, app);
    CHECK(signal.t.empty());
    app.conditional_logging.condition_met = true;
    push(2'000'000, 2);
    GraphIngest(graph, app);
    REQUIRE(signal.v.size() == 1);
    CHECK(signal.v[0] == 2.0);
}

TEST_CASE("file view: a signal's pyramid is built off the main thread; a zoomed-out window keeps the spike")
{
    // 64 * 4096 frames of 0x111 at 1 ms, byte 0 = a sawtooth with one 255 spike: level 1 gets 4096 buckets.
    const std::size_t frame_count = kGraphLodFan * kGraphLodTop;
    const std::size_t spike = 123'456;
    const auto src = std::filesystem::temp_directory_path() / std::format("kraken_graph_{}.log", getpid());
    const auto cache = std::filesystem::temp_directory_path() / std::format("kraken_graph_{}.kfc", getpid());
    {
        std::ofstream out(src, std::ios::binary);
        for (std::size_t i = 0; i < frame_count; ++i)
        {
            out << std::format("({:.6f}) vcan0 111#{:02X}\n", static_cast<double>(i) * 1e-3, i == spike ? 255 : i % 100);
        }
    }
    {
        auto built = FrameCacheBuild(src, cache, TraceFileFormat::kCanDump);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved(); // tests reopen it from disk
    }
    auto frame_cache = FrameCacheOpen(src, cache);
    REQUIRE(frame_cache.has_value());
    App app;
    app.trace_file = std::make_shared<FrameCache>(*frame_cache); // closed by hand below
    TraceOpenFile(app.trace, app.trace_file->recs, app.trace_file->overflow);
    SetupNetwork& net = app.setup.networks.emplace_back();
    net.name = "net";
    net.can_dbs.push_back(std::make_shared<CanDb>());
    REQUIRE(DbcParse("BO_ 273 Msg: 1 ECU\n SG_ Sig : 0|8@1+ (1,0) [0|255] \"\" Vector__XXX\n", *net.can_dbs[0]));
    SetupRebuildCache(app.setup);

    GraphState graph;
    GraphSignal& signal = graph.signals.emplace_back();
    signal.network = "net";
    signal.name = "Sig";
    signal.can_raw_id = 0x111;
    graph.plot_px = 100; // wants 400 buckets: the whole file fits level 1 (4096), a 1 s window does not
    const auto settle = [&]
    {
        for (int i = 0; i < 1000 && (signal.lod == nullptr || signal.t.empty()); ++i)
        {
            GraphIngest(graph, app);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    settle();
    REQUIRE(signal.lod != nullptr);
    REQUIRE(signal.lod->t.size() == 2);
    CHECK(signal.lod->t[0].size() == frame_count);
    CHECK(graph.x_min == 0.0);
    CHECK(graph.x_max == doctest::Approx(static_cast<double>(frame_count - 1) * 1e-3));
    CHECK(signal.t.size() == signal.lod->t[1].size()); // the whole file: level 1
    CHECK(std::count(signal.v.begin(), signal.v.end(), 255.0) == 1);
    CHECK(signal.seen_min == 0.0);
    CHECK(signal.seen_max == 255.0);

    graph.x_min = 123.0; // 1 s around the spike: level 0, every sample
    graph.x_max = 124.0;
    GraphIngest(graph, app);
    CHECK((signal.t.size() >= 1001 && signal.t.size() <= 1003)); // 1 s of 1 ms samples plus a neighbour each side
    CHECK(signal.v[static_cast<std::size_t>(std::lower_bound(signal.t.begin(), signal.t.end(), 123.456) - signal.t.begin())] == 255.0);
    graph.x_min = 200.0; // away from it
    graph.x_max = 201.0;
    GraphIngest(graph, app);
    CHECK(std::count(signal.v.begin(), signal.v.end(), 255.0) == 0);

    app.setup.generation++; // a setup change rebuilds the pyramid
    signal.t.clear();
    settle();
    CHECK(signal.lod_generation == app.setup.generation);
    CHECK((signal.t.size() >= 1001 && signal.t.size() <= 1003)); // 1 s of 1 ms samples plus a neighbour each side

    graph.signals.clear(); // drops the pyramid (and would stop a running job) before the mapping goes
    app.trace_file.reset();
    FrameCacheClose(*frame_cache);
    std::filesystem::remove(src);
    std::filesystem::remove(cache);
}

#include "ui/trace_window.h"

TEST_CASE("file view: the graph centres on the Log's selected row (Value Search hit, j/k), not on a scroll")
{
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);

    // 10 000 frames at 1 ms: frame i is at i ms on the graph's X axis.
    const std::size_t frame_count = 10'000;
    const auto src = std::filesystem::temp_directory_path() / std::format("kraken_graph_sel_{}.log", getpid());
    const auto cache = std::filesystem::temp_directory_path() / std::format("kraken_graph_sel_{}.kfc", getpid());
    {
        std::ofstream out(src, std::ios::binary);
        for (std::size_t i = 0; i < frame_count; ++i)
        {
            out << std::format("({:.6f}) vcan0 111#{:02X}\n", static_cast<double>(i) * 1e-3, i % 100);
        }
    }
    {
        auto built = FrameCacheBuild(src, cache, TraceFileFormat::kCanDump);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved();
    }
    auto frame_cache = FrameCacheOpen(src, cache);
    REQUIRE(frame_cache.has_value());
    {
        App app;
        app.trace_file = std::make_shared<FrameCache>(*frame_cache);
        TraceOpenFile(app.trace, app.trace_file->recs, app.trace_file->overflow);
        SetupNetwork& net = app.setup.networks.emplace_back();
        net.name = "net";
        net.can_dbs.push_back(std::make_shared<CanDb>());
        REQUIRE(DbcParse("BO_ 273 Msg: 1 ECU\n SG_ Sig : 0|8@1+ (1,0) [0|255] \"\" Vector__XXX\n", *net.can_dbs[0]));
        SetupRebuildCache(app.setup);
        const auto frame = [&]
        {
            ImGui::NewFrame();
            WorkspaceTab* tab = DrawWorkspace(app);
            DrawGraphWindows(app, tab);
            ImGui::EndFrame();
            app.menu.pending.reset();
        };
        frame();
        REQUIRE(app.workspace.tabs.size() == 1);
        GraphState& graph = app.workspace.tabs[0].graphs[0];
        REQUIRE(graph.start_ns >= 0);
        GraphSignal& sig = graph.signals.emplace_back();
        sig.network = "net";
        sig.name = "Sig";
        sig.can_raw_id = 0x111;
        app.setup.generation++; // resolves the signal against the DBC
        for (int i = 0; i < 1000 && sig.lod == nullptr; ++i) // the pyramid is built off the main thread
        {
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(sig.lod != nullptr);
        // The curve drawn spans [low, high] (1 ms samples, one neighbour each side), not a stale part of it.
        const auto drawn_in = [&](double low, double high)
        {
            return !sig.dec_t.empty() && std::abs(sig.dec_t.front() - low) <= 2e-3 && std::abs(sig.dec_t.back() - high) <= 2e-3;
        };
        TraceWindowState& trace_window = app.trace_windows[app.workspace.tabs[0].uid];
        trace_window.modes[static_cast<int>(TraceTab::kMonitor)] = TraceViewMode::kRolling; // the Log view
        graph.x_min = 0.0; // zoomed to 2 s
        graph.x_max = 2.0;
        frame();
        CHECK(graph.x_min == 0.0); // nothing selected, the top row (0 s) is visible: unchanged
        CHECK(graph.log_t == 0.0);

        // A Value Search hit puts the Log on frame 5000 with 3 rows above: the graph centres on
        // the hit, not on the top row, and keeps its zoom.
        TraceWindowSelectFrame(trace_window, app.trace, app.trace.begin + 5000, 3);
        frame();
        CHECK(graph.log_t == doctest::Approx(5.0));
        CHECK(graph.x_min == doctest::Approx(4.0));
        CHECK(graph.x_max == doctest::Approx(6.0));

        // j/k: a move inside the window still centres.
        trace_window.selected = 5500;
        frame();
        CHECK(graph.x_min == doctest::Approx(4.5));
        CHECK(graph.x_max == doctest::Approx(6.5));
        frame(); // the window moved mid-frame: its samples, as many as the old window's, arrive now
        CHECK(drawn_in(4.5, 6.5));

        // A pan with the same selection stays where the user put it.
        graph.x_min = 5.0;
        graph.x_max = 7.0;
        frame();
        CHECK(graph.x_min == 5.0);

        // The aggregated Monitor has no frame per row: the selection is not followed, the line
        // falls back to the Log's top row (4.997 s), which is visible.
        graph.x_min = 4.0;
        graph.x_max = 6.0;
        trace_window.modes[static_cast<int>(TraceTab::kMonitor)] = TraceViewMode::kAggregated;
        trace_window.selected = 7000;
        frame();
        CHECK(graph.log_t == doctest::Approx(4.997));
        CHECK(graph.x_min == 4.0);
        // A Value Search hit in the aggregated view still moves the Log's file position (its
        // top row), so the graph goes to the hit: window around 8 s.
        TraceWindowSelectFrame(trace_window, app.trace, app.trace.begin + 8000, 3);
        frame();
        CHECK(graph.log_t == doctest::Approx(7.997));
        CHECK(graph.x_min == doctest::Approx(6.997));
        app.workspace.tabs[0].graphs.clear();
        app.trace_file.reset();
    }
    FrameCacheClose(*frame_cache);
    std::filesystem::remove(src);
    std::filesystem::remove(cache);
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}

// --- Graph search filtered by what the bus / log actually carried ------------------------------

#include "core/frame_cache_rec.h"
#include "core/trace.h"

namespace
{

// Net with Engine (0x123), Brake (0x200) and the extended Ext29 (0x18FF0001).
Setup SeenSetup()
{
    auto db = std::make_shared<CanDb>();
    CanDbMessage& engine = db->messages[0x123];
    engine.name = "Engine";
    engine.raw_id = 0x123;
    engine.signals.push_back({.name = "Rpm", .length = 16, .unit = "rpm"});
    CanDbMessage& brake = db->messages[0x200];
    brake.name = "Brake";
    brake.raw_id = 0x200;
    brake.signals.push_back({.name = "Pressure", .length = 8, .unit = "bar"});
    CanDbMessage& ext = db->messages[0x18FF0001 | 0x80000000u];
    ext.name = "Ext29";
    ext.raw_id = 0x18FF0001 | 0x80000000u;
    ext.signals.push_back({.name = "Value", .length = 8});
    Setup setup;
    setup.networks.push_back({.name = "Net", .can_dbs = {db}});
    return setup;
}

std::vector<std::string> Labels(const SignalSearch& search)
{
    std::vector<std::string> out;
    for (const SignalEntry& entry : search.entries)
    {
        out.push_back(entry.label);
    }
    std::ranges::sort(out);
    return out;
}

} // namespace

TEST_CASE("graph search lists only signals seen in the trace, not the whole DBC")
{
    const Setup setup = SeenSetup();
    Trace trace;
    BusMessage m{.id = 0x123};
    SetLength(m, 8);
    TraceAppend(trace, std::array{m});

    SignalSeen seen;
    SignalSeenUpdate(seen, trace);
    SignalSearch search;
    SignalSearchUpdate(search, setup, "", &seen);
    CHECK(Labels(search) == std::vector<std::string>{"Engine.Rpm"}); // Brake / Ext29 never on the bus

    // The extended frame arrives (29-bit id, maps to the DBC's bit-31 key) -> it appears.
    BusMessage message{.id = 0x18FF0001, .flags = bus_flag::kExtended};
    SetLength(message, 8);
    TraceAppend(trace, std::array{message});
    SignalSeenUpdate(seen, trace);
    SignalSearchUpdate(search, setup, "", &seen);
    CHECK(Labels(search) == std::vector<std::string>{"Engine.Rpm", "Ext29.Value"});

    // A standard frame with the same low bits as Ext29 must not match the extended entry.
    CHECK(seen.can.contains(0x80000000u | 0x18FF0001));
    CHECK_FALSE(seen.can.contains(0x200));

    // Trace cleared -> nothing is on the bus -> nothing is offered.
    TraceClear(trace);
    SignalSeenUpdate(seen, trace);
    SignalSearchUpdate(search, setup, "", &seen);
    CHECK(search.entries.empty());

    // Without a seen filter (Instrument Panel, Watch, Ctrl+P) everything stays listed.
    SignalSearch all;
    SignalSearchUpdate(all, setup, "");
    CHECK(all.entries.size() == 3);
}

TEST_CASE("signal_seen_update scans a file view (loaded log) and re-ranks the query")
{
    const Setup setup = SeenSetup();
    std::vector<FrameCacheRec> recs;
    BusMessage message{.id = 0x200};
    SetLength(message, 8);
    recs.push_back(FrameCacheEncode(message, 0));
    Trace trace;
    trace.file = recs;
    trace.begin = 0;
    trace.end = recs.size();

    SignalSeen seen;
    SignalSeenUpdate(seen, trace);
    SignalSearch search;
    SignalSearchUpdate(search, setup, "press", &seen);
    REQUIRE(Labels(search) == std::vector<std::string>{"Brake.Pressure"});
    REQUIRE(search.hits.size() == 1); // the query matched against the filtered entries
    CHECK(search.entries[static_cast<std::size_t>(search.hits[0].entry)].label == "Brake.Pressure");
}

TEST_CASE("signal list: a mouse click focuses it, then j moves and Space toggles (keyboard nav on, as in the app)")
{
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1400, 900};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard; // main.cpp's flags
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);

    App app;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        WorkspaceTab* tab = DrawWorkspace(app);
        DrawGraphWindows(app, tab);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame();
    GraphState& graph = app.workspace.tabs[0].graphs[0];
    for (const char* name : {"a", "b", "c"})
    {
        GraphSignal signal = Sig("V");
        signal.kind = GraphSignalKind::kBusLoad;
        signal.name = name;
        graph.signals.push_back(std::move(signal));
    }
    graph.search = "zzz"; // text left in the search box, as after adding a hit: its list is drawn too
    frame();
    frame();
    const ImGuiTable* table = nullptr;
    for (int i = 0; i < ImGui::GetCurrentContext()->Tables.GetMapSize(); ++i)
    {
        const ImGuiTable* t = ImGui::GetCurrentContext()->Tables.TryGetMapData(i);
        if (t != nullptr && t->OuterWindow != nullptr && std::string_view(t->OuterWindow->Name).find("/##list_") != std::string_view::npos)
        {
            table = t;
        }
    }
    REQUIRE(table != nullptr);
    const float row_h = table->RowPosY2 - table->RowPosY1;
    const ImVec2 row0(table->Columns[1].MinX + 4.0f, table->RowPosY1 - 2.0f * row_h + row_h * 0.5f); // last drawn row is row 2
    io.AddMousePosEvent(row0.x, row0.y);
    frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    frame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    frame();
    frame();
    REQUIRE(graph.selected == 0);

    io.AddInputCharacter('j');
    frame();
    CHECK(graph.selected == 1);
    io.AddKeyEvent(ImGuiKey_Space, true);
    frame();
    io.AddKeyEvent(ImGuiKey_Space, false);
    frame();
    CHECK(graph.signals[1].hidden);
    CHECK_FALSE(graph.signals[0].hidden);
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
}
