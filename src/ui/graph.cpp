#include "ui/graph.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <numbers>

#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>
#include <misc/cpp/imgui_stdlib.h>
#include <pugixml.hpp>

#include "app.h"
#include "core/log.h"
#include "db/model/can_db.h"
#include "db/model/lin_db.h"
#include "core/stats.h"
#include "core/text.h"
#include "ui/depth_gauge.h"
#include "ui/icons.h"
#include "ui/theme.h"

namespace
{

constexpr const char* kViewNames[] = {"Time Series", "XY", "Text", "Gauge"};
constexpr const char* kViewKeys[] = {"timeseries", "xy", "text", "gauge"};  // workspace XML, GraphView order
constexpr const char* kKindKeys[] = {"can", "lin", "busload"};             // GraphSignalKind order
constexpr const char* kDurationNames[] = {"All", "1 min", "5 min", "10 min", "15 min", "30 min"};
constexpr double kDurationSecs[] = {0.0, 60.0, 300.0, 600.0, 900.0, 1800.0};
constexpr double kBusLoadWindowS = 1.0;  // rolling window, as the Qt decoder worker
constexpr double kBusLoadSampleS = 0.05;
// ponytail: plain vectors capped by dropping the oldest half; a real ring buffer if the copy shows up.
constexpr std::size_t kMaxPoints = std::size_t{2} << 20;
constexpr const char* kDragPayload = "GRAPH_SIGNAL";

double WallSeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// X axis ticks and mouse readout: seconds below a minute ("12.5"), then m:ss, h:mm:ss, Nd hh:mm:ss.
// user_data: the GraphState. A window shorter than a day drops the day from every tick ("19:38:50",
// not "12d 19:38:50"): ImPlot spaces ticks without measuring them, and the long labels overlapped.
int FormatTimeTick(double value, char* buf, int size, void* user_data)
{
    if (std::abs(value) < 60.0)
    {
        return std::snprintf(buf, static_cast<std::size_t>(size), "%g", value);
    }
    const auto* graph = static_cast<const GraphState*>(user_data);
    if (graph != nullptr && graph->x_max - graph->x_min < 86400.0 && value >= 86400.0)
    {
        value = std::fmod(value, 86400.0);
    }
    const bool whole = std::abs(value - std::round(value)) < 1e-6;
    const std::string text = FormatDuration(value, whole ? 0 : 3);
    return std::snprintf(buf, static_cast<std::size_t>(size), "%s", text.c_str());
}

void PushSample(GraphSignal& signal, double time, double value)
{
    if (signal.t.size() >= kMaxPoints)
    {
        signal.t.erase(signal.t.begin(), signal.t.begin() + static_cast<std::ptrdiff_t>(kMaxPoints / 2));
        signal.v.erase(signal.v.begin(), signal.v.begin() + static_cast<std::ptrdiff_t>(kMaxPoints / 2));
    }
    signal.seen_min = signal.t.empty() ? value : std::min(signal.seen_min, value);
    signal.seen_max = signal.t.empty() ? value : std::max(signal.seen_max, value);
    signal.t.push_back(time);
    signal.v.push_back(value);
}

// Ages the rolling window up to t and emits a sample every kBusLoadSampleS.
void SampleBusLoad(GraphSignal& signal, double time)
{
    while (!signal.load_window.empty() && signal.load_window.front().first < time - kBusLoadWindowS)
    {
        signal.load_bits -= signal.load_window.front().second;
        signal.load_window.pop_front();
    }
    if (signal.bitrate == 0 || (signal.load_emitted >= 0.0 && time - signal.load_emitted < kBusLoadSampleS))
    {
        return;
    }
    signal.load_emitted = time;
    const double load = static_cast<double>(signal.load_bits) / (signal.bitrate * kBusLoadWindowS) * 100.0;
    PushSample(signal, time, std::min(load, 100.0));
}

void ClearSamples(GraphState& graph)
{
    for (auto& signal : graph.signals)
    {
        signal.t.clear();
        signal.v.clear();
        signal.load_window.clear();
        signal.load_bits = 0;
        signal.load_emitted = -1.0;
        signal.lod.reset(); // a new trace: the pyramid of the old file would only hold memory
        signal.lod_job.reset();
        signal.lod_file.reset();
    }
    graph.start_ns = -1;
    graph.last_t = 0.0;
    graph.follow = true;
    graph.file_key = {};
}

// Newest time on the X axis: while measuring it keeps running between frames.
double GraphNow(const GraphState& graph, bool measuring)
{
    return measuring && graph.start_ns >= 0 ? graph.last_t + (WallSeconds() - graph.last_wall) : graph.last_t;
}

// Cursor A: the theme's teal accent; B: its warning brass.
ImVec4 CursorColor(int k)
{
    return k == 0 ? ImGui::GetStyleColorVec4(ImGuiCol_CheckMark) : ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kWarn));
}

// A signal colour as the PNG export draws it: the app's palette is made for a dark background, so
// the light styles darken it (yellow and light teal on white were hard to read).
ImVec4 PngColor(const GraphPngOptions* png, ImVec4 color)
{
    if (png != nullptr && (png->style == GraphPngStyle::kLight || png->style == GraphPngStyle::kPrint))
    {
        return ImVec4(color.x * 0.72f, color.y * 0.72f, color.z * 0.72f, color.w);
    }
    return color;
}

void UpdateCursorValues(GraphState& graph)
{
    if (graph.cursor_on)
    {
        for (auto& signal : graph.signals)
        {
            GraphCursorValues(signal, graph.cursor_a, graph.cursor_b);
        }
    }
}

const std::vector<int>& GraphSlots(GraphState& graph)
{
    if (graph.slots_dirty || graph.slots.size() != graph.signals.size())
    {
        graph.slots = GraphAssignSlots(graph.signals);
        graph.slots_dirty = false;
    }
    return graph.slots;
}

// Re-resolves CAN signal pointers after a setup change; signals whose database is gone go too.
void ResolveSignals(GraphState& graph, const Setup& setup)
{
    graph.slots_dirty = true;
    std::erase_if(graph.signals, [&](GraphSignal& signal)
    {
        if (signal.kind != GraphSignalKind::kCan)
        {
            return false;
        }
        for (const auto& net : setup.networks)
        {
            if (net.name != signal.network)
            {
                continue;
            }
            for (const auto& db : net.can_dbs)
            {
                if (CanDbMessage* msg = CanDbFindMessage(*db, signal.can_raw_id))
                {
                    if (const CanDbSignal* sig = CanDbFindSignal(*msg, signal.name))
                    {
                        signal.can_msg = msg;
                        signal.can_sig = sig;
                        return false;
                    }
                }
            }
        }
        return true;
    });
}

} // namespace

// The first colormap colour no signal uses yet, so a removal does not make the next one repeat a curve.
uint32_t GraphNextColor(const GraphState& graph)
{
    const int color_count = ImPlot::GetColormapSize();
    for (int k = 0; k < color_count; ++k)
    {
        const uint32_t c = ImGui::ColorConvertFloat4ToU32(ImPlot::GetColormapColor(k));
        if (std::ranges::none_of(graph.signals, [&](const GraphSignal& signal) { return signal.color == c; }))
        {
            return c;
        }
    }
    return ImGui::ColorConvertFloat4ToU32(ImPlot::GetColormapColor(static_cast<int>(graph.signals.size())));
}

std::string GraphSignalLabel(const GraphSignal& signal)
{
    return signal.kind == GraphSignalKind::kBusLoad ? signal.name : signal.parent + '.' + signal.name;
}

// Removes signal i and keeps the XY X signal pointing at the same signal.
void GraphRemoveSignal(GraphState& graph, std::size_t i)
{
    const int k = static_cast<int>(i);
    graph.signals.erase(graph.signals.begin() + k);
    graph.x_signal -= k < graph.x_signal ? 1 : 0;
    graph.slots_dirty = true;
}

namespace
{

// Checkbox that adds/removes one signal of the tree; `match` finds it in graph.signals.
template <class Match, class Make>
void SignalCheckbox(GraphState& graph, const char* label, Match match, Make make)
{
    auto it = std::find_if(graph.signals.begin(), graph.signals.end(), match);
    bool checked = it != graph.signals.end();
    if (ImGui::Checkbox(label, &checked))
    {
        if (checked)
        {
            GraphSignal signal = make();
            signal.color = GraphNextColor(graph);
            graph.signals.push_back(std::move(signal));
            graph.slots_dirty = true;
        }
        else
        {
            GraphRemoveSignal(graph, static_cast<std::size_t>(it - graph.signals.begin()));
        }
    }
}

GraphSignal MakeCanSignal(const SetupNetwork& net, uint32_t raw_id, const CanDbMessage& msg, const CanDbSignal& sig)
{
    GraphSignal signal;
    signal.kind = GraphSignalKind::kCan;
    signal.network = net.name;
    signal.can_msg = &msg;
    signal.can_sig = &sig;
    signal.can_raw_id = raw_id;
    signal.name = sig.name;
    signal.parent = msg.name;
    signal.unit = sig.unit;
    signal.min = sig.min;
    signal.max = sig.max;
    return signal;
}

GraphSignal MakeLinSignal(const SetupNetwork& net, uint8_t id, const LinFrame& frame, const LinSignal& sig)
{
    GraphSignal signal;
    signal.kind = GraphSignalKind::kLin;
    signal.network = net.name;
    signal.lin_id = id;
    signal.name = sig.name;
    signal.parent = frame.name;
    signal.unit = sig.unit;
    signal.min = sig.min;
    signal.max = sig.max;
    return signal;
}

GraphSignal MakeBusLoadSignal(int index, const SetupInterface& setup_interface)
{
    GraphSignal signal;
    signal.kind = GraphSignalKind::kBusLoad;
    signal.iface = index;
    signal.bitrate = setup_interface.bus_type == BusType::kLin ? setup_interface.lin_baudrate : setup_interface.bitrate;
    signal.name = std::format("Bus Load - {}", setup_interface.name);
    signal.parent = "Bus Load";
    signal.unit = "%";
    signal.max = 100.0;
    return signal;
}

bool IsLinSignal(const GraphSignal& signal, const SetupNetwork& net, uint8_t id, const LinSignal& sig)
{
    return signal.kind == GraphSignalKind::kLin && signal.lin_id == id && signal.name == sig.name && signal.network == net.name;
}

} // namespace

bool GraphHasSignal(const GraphState& graph, const Setup& setup, const SignalEntry& entry)
{
    const SetupNetwork& net = setup.networks[entry.network];
    return std::any_of(graph.signals.begin(), graph.signals.end(), [&](const GraphSignal& signal)
    {
        return entry.can_sig != nullptr ? signal.kind == GraphSignalKind::kCan && signal.can_sig == entry.can_sig
                                    : IsLinSignal(signal, net, static_cast<uint8_t>(entry.raw_id), *entry.lin_sig);
    });
}

namespace
{

// Adds a search / palette hit unless the graph already has it.
void AddSearchHit(GraphState& graph, const Setup& setup, const SignalEntry& entry)
{
    if (GraphHasSignal(graph, setup, entry))
    {
        return;
    }
    const SetupNetwork& net = setup.networks[entry.network];
    GraphSignal signal = entry.can_sig != nullptr ? MakeCanSignal(net, entry.raw_id, *entry.can_msg, *entry.can_sig)
                                         : MakeLinSignal(net, static_cast<uint8_t>(entry.raw_id), *entry.lin_frame, *entry.lin_sig);
    signal.color = GraphNextColor(graph);
    signal.backfill = true;
    graph.signals.push_back(std::move(signal));
}

void DrawSignalTree(App& app, GraphState& graph)
{
    const bool list_all = graph.finder.list_all; // the search box's "List all signals" checkbox
    for (std::size_t ni = 0; ni < app.setup.networks.size(); ++ni)
    {
        const SetupNetwork& net = app.setup.networks[ni];
        ImGui::PushID(static_cast<int>(ni));
        if (!net.can_dbs.empty())
        {
            ImGui::SetNextItemOpen(true, ImGuiCond_Once);
            if (ImGui::TreeNode("can", "CAN - %s", net.name.c_str()))
            {
                for (const auto& db : net.can_dbs)
                {
                    for (const auto& [raw_id, msg] : db->messages)
                    {
                        // Like the search: only messages seen on the bus / in the loaded log, unless "List all signals".
                        const bool has_data = app.signal_seen.can.contains(raw_id);
                        if ((!list_all && !has_data) || !ImGui::TreeNode(&msg, "%s (0x%X)", msg.name.c_str(), raw_id & kCanIdMaskExtended))
                        {
                            continue;
                        }
                        for (const auto& sig : msg.signals)
                        {
                            ImGui::PushID(&sig);
                            SignalCheckbox(graph, sig.name.c_str(),
                                [&](const GraphSignal& s) { return s.kind == GraphSignalKind::kCan && s.can_sig == &sig; },
                                [&] { return MakeCanSignal(net, raw_id, msg, sig); });
                            ImGui::SetItemTooltip("%s  [%g .. %g] %s\n%s", sig.is_unsigned ? "Unsigned" : "Signed", sig.min,
                                                  sig.max, sig.unit.c_str(), sig.comment.c_str());
                            ImGui::PopID();
                        }
                        ImGui::TreePop();
                    }
                }
                ImGui::TreePop();
            }
        }
        if (!net.lin_dbs.empty())
        {
            ImGui::SetNextItemOpen(true, ImGuiCond_Once);
            if (ImGui::TreeNode("lin", "LIN - %s", net.name.c_str()))
            {
                for (const auto& db : net.lin_dbs)
                {
                    for (const auto& [id, frame] : db->frames)
                    {
                        const bool has_data = app.signal_seen.lin.contains(id);
                        if ((!list_all && !has_data) || !ImGui::TreeNode(&frame, "%s (0x%02X)", frame.name.c_str(), id))
                        {
                            continue;
                        }
                        for (const auto& sig : frame.signals)
                        {
                            ImGui::PushID(&sig);
                            SignalCheckbox(graph, sig.name.c_str(),
                                [&](const GraphSignal& s) { return IsLinSignal(s, net, id, sig); },
                                [&] { return MakeLinSignal(net, id, frame, sig); });
                            ImGui::PopID();
                        }
                        ImGui::TreePop();
                    }
                }
                ImGui::TreePop();
            }
        }
        ImGui::PopID();
    }
    if (ImGui::TreeNode("Virtual"))
    {
        for (const auto& net : app.setup.networks)
        {
            for (const auto& setup_interface : net.interfaces)
            {
                const int index = IfacesFind(app.ifaces, setup_interface.driver, setup_interface.name);
                if (index < 0)
                {
                    continue;
                }
                const std::string label = std::format("Bus Load - {}", setup_interface.name);
                ImGui::PushID(index);
                SignalCheckbox(graph, label.c_str(),
                    [&](const GraphSignal& signal) { return signal.kind == GraphSignalKind::kBusLoad && signal.iface == index; },
                    [&] { return MakeBusLoadSignal(index, setup_interface); });
                ImGui::SetItemTooltip("0..100 %%, 1 s rolling window");
                ImGui::PopID();
            }
        }
        ImGui::TreePop();
    }
}

// ponytail: recomputed when (x range, samples, newest t) changed, at most every 250 ms,
// so a following window under a flood costs one O(visible points) pass per 250 ms,
// not per frame. Incremental min/max/mean + a two-heap median if that is still too slow.
// Between the cursors when they are on (MCUViewer's "select range"), else the visible window.
void UpdateStats(const GraphState& graph, GraphSignal& signal)
{
    const double from = graph.cursor_on ? std::min(graph.cursor_a, graph.cursor_b) : graph.x_min;
    const double to = graph.cursor_on ? std::max(graph.cursor_a, graph.cursor_b) : graph.x_max;
    const std::array<double, 4> key{from, to, static_cast<double>(signal.t.size()), signal.t.empty() ? 0.0 : signal.t.back()};
    if (const double now = WallSeconds(); key != signal.stats_key && now - signal.stats_wall >= 0.25)
    {
        static std::vector<double> scratch; // main thread only, reused so it stops growing
        const auto low = std::lower_bound(signal.t.begin(), signal.t.end(), from);
        const auto high = std::upper_bound(low, signal.t.end(), to);
        const auto first = signal.v.begin() + (low - signal.t.begin());
        scratch.assign(first, first + (high - low));
        const Stats st = StatsOf(scratch);
        const double nan = std::numeric_limits<double>::quiet_NaN();
        signal.stats = scratch.empty() ? std::array{nan, nan, nan, nan, nan}
                                  : std::array{st.min, st.max, st.mean, st.median, st.stddev};
        signal.stats_key = key;
        signal.stats_wall = now;
    }
}

// The active signals: colour, value (A, B and B - A when the cursors are on), plot slot, with the
// selected signal's statistics below. Rows drag onto a Y axis; right-click for the axis, visibility
// and removal.
void DrawSignalList(GraphState& graph, std::span<const int> slots)
{
    const int slot_count = slots.empty() ? 1 : *std::max_element(slots.begin(), slots.end()) + 1;
    // j/k/gg/G pick a row, Space toggles its visibility; only while the list itself has focus,
    // so the fuzzy search list above keeps its own j/k.
    const int count = static_cast<int>(graph.signals.size());
    graph.selected = std::min(graph.selected, count - 1);
    bool moved = false;
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows))
    {
        bool focus_search = false;
        int h_delta = 0;
        const int page = std::max(1, static_cast<int>(ImGui::GetContentRegionAvail().y / ImGui::GetFrameHeightWithSpacing()));
        moved = HandleVimNav(graph.vim, graph.selected, count, page, focus_search, h_delta);
        if (graph.selected >= 0 && !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Space, false))
        {
            graph.signals[static_cast<std::size_t>(graph.selected)].hidden ^= true;
        }
    }
    if (graph.cursor_on)
    {
        UpdateCursorValues(graph);
        ImGui::TextUnformatted(GraphDeltaTText(graph.cursor_a, graph.cursor_b).c_str());
    }
    if (graph.cursor_y_on)
    {
        ImGui::TextUnformatted(std::format("\u0394Y = {:.6g}  (Y1 {:.6g}, Y2 {:.6g})", graph.cursor_y2 - graph.cursor_y1, graph.cursor_y1, graph.cursor_y2).c_str());
    }
    // No ScrollY: the ##list child scrolls the table and the statistics below it together.
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
    // Different ids per column count: ImGui keeps column state per table id.
    const int columns = 3 + (graph.cursor_on ? 2 : 0);
    const bool stats_on = graph.statistics && count > 0;
    const int stats_sel = stats_on ? std::max(graph.selected, 0) : -1; // none picked: the first signal
    if (!ImGui::BeginTable(std::format("##active{}", columns).c_str(), columns, kFlags))
    {
        return;
    }
    ImGui::TableSetupColumn("Signal", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    if (graph.cursor_on)
    {
        ImGui::TableSetupColumn("A", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("B", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("\u0394 (B-A)", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    }
    else
    {
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 1.5f);
    }
    ImGui::TableSetupColumn("Axis", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableHeadersRow();
    int remove = -1;
    for (int i = 0; i < static_cast<int>(graph.signals.size()); ++i)
    {
        GraphSignal& signal = graph.signals[static_cast<std::size_t>(i)];
        const int slot = slots[static_cast<std::size_t>(i)];
        ImGui::PushID(i);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        bool shown = !signal.hidden;
        if (ImGui::Checkbox("##shown", &shown))
        {
            signal.hidden = !shown;
        }
        ImGui::SameLine();
        ImVec4 col = ImGui::ColorConvertU32ToFloat4(signal.color);
        if (ImGui::ColorEdit4("##color", &col.x, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel))
        {
            signal.color = ImGui::ColorConvertFloat4ToU32(col);
        }
        ImGui::SameLine();
        if (signal.hidden)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        }
        const std::string label = GraphSignalLabel(signal);
        if (ImGui::Selectable(label.c_str(), i == graph.selected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
        {
            graph.selected = i;
        }
        if (moved && i == graph.selected)
        {
            ImGui::SetScrollHereY();
        }
        if (signal.hidden)
        {
            ImGui::PopStyleColor();
        }
        ImGui::SetItemTooltip("%s", label.c_str()); // the full name when the column clips it
        if (ImGui::BeginDragDropSource())
        {
            ImGui::SetDragDropPayload(kDragPayload, &i, sizeof i);
            ImGui::Text("%s -> drop on a Y axis", label.c_str());
            ImGui::EndDragDropSource();
        }
        if (ImGui::BeginPopupContextItem("##signal_menu"))
        {
            if (ImGui::MenuItem("Auto (by unit and range)", nullptr, signal.axis < 0))
            {
                signal.axis = -1;
                graph.slots_dirty = true;
            }
            for (int k = 0; k <= slot_count && k < 4 * kGraphAxesPerPlot; ++k)
            {
                const std::string label = std::format("Y{} of plot {}", k % kGraphAxesPerPlot + 1, k / kGraphAxesPerPlot + 1);
                if (ImGui::MenuItem(label.c_str(), nullptr, signal.axis == k))
                {
                    signal.axis = k;
                    graph.slots_dirty = true;
                }
            }
            ImGui::Separator();
            ImGui::MenuItem("Hidden", nullptr, &signal.hidden);
            if (ImGui::MenuItem("Remove"))
            {
                remove = i;
            }
            ImGui::EndPopup();
        }
        ImGui::TableNextColumn();
        if (graph.cursor_on)
        {
            ImGui::Text("%s %s", GraphFormatValue(signal, signal.at_cursor[0]).c_str(), signal.unit.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s %s", GraphFormatValue(signal, signal.at_cursor[1]).c_str(), signal.unit.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s %s", GraphFormatValue(signal, signal.at_cursor[2]).c_str(), signal.unit.c_str());
        }
        else
        {
            const double value = signal.v.empty() ? std::numeric_limits<double>::quiet_NaN() : signal.v.back();
            ImGui::Text("%s %s", GraphFormatValue(signal, value).c_str(), signal.unit.c_str());
        }
        ImGui::TableNextColumn();
        if (graph.view == GraphView::kXy)
        {
            ImGui::RadioButton("X##x", &graph.x_signal, i);
            ImGui::SetItemTooltip("Use as the X axis; the other signals are plotted against it");
        }
        else
        {
            ImGui::Text("%sY%d/%d", signal.axis < 0 ? "" : "*", slot % kGraphAxesPerPlot + 1, slot / kGraphAxesPerPlot + 1);
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
    if (stats_on)
    {
        GraphSignal& signal = graph.signals[static_cast<std::size_t>(stats_sel)];
        UpdateStats(graph, signal);
        // One row per value: 5 stat columns next to the signals made the list too wide.
        ImGui::TextUnformatted(std::format("Statistics: {}", GraphSignalLabel(signal)).c_str());
        if (ImGui::BeginTable("##stats", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
        {
            ImGui::TableSetupColumn("##stat", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
            constexpr std::array kLabels{"Min", "Max", "Mean", "Median", "Std dev"};
            for (std::size_t k = 0; k < kLabels.size(); ++k)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(kLabels[k]);
                ImGui::TableNextColumn();
                ImGui::Text("%s %s", GraphFormatValue(signal, signal.stats[k]).c_str(), signal.unit.c_str());
            }
            ImGui::EndTable();
        }
    }
    if (remove >= 0)
    {
        GraphRemoveSignal(graph, static_cast<std::size_t>(remove));
    }
}

// Time window [x_min, x_max] follows the newest data while `follow` is on.
void FollowWindow(const App& app, GraphState& graph)
{
    if (graph.follow)
    {
        const double duration_s = kDurationSecs[graph.duration];
        graph.x_max = std::max(GraphNow(graph, app.measuring), duration_s > 0.0 ? 0.0 : 1.0);
        graph.x_min = duration_s > 0.0 ? graph.x_max - duration_s : 0.0;
    }
}

// Every graph.downsample-th sample of s (the Downsample field), or s itself; the spans stay valid
// until the next call.
std::pair<std::span<const double>, std::span<const double>> Stride(GraphState& graph, const GraphSignal& signal)
{
    if (graph.downsample <= 1)
    {
        return {signal.t, signal.v};
    }
    graph.stride_t.clear();
    graph.stride_v.clear();
    for (std::size_t k = 0; k < signal.t.size(); k += static_cast<std::size_t>(graph.downsample))
    {
        graph.stride_t.push_back(signal.t[k]);
        graph.stride_v.push_back(signal.v[k]);
    }
    return {graph.stride_t, graph.stride_v};
}

// The user pans or zooms the current plot (not by dragging a cursor): stop following the newest data.
void StopFollowOnUserZoom(GraphState& graph, bool cursor_held)
{
    const ImGuiIO& io = ImGui::GetIO();
    if (ImPlot::IsPlotHovered() && !cursor_held
        && (ImGui::IsMouseDragging(ImGuiMouseButton_Left) || ImGui::IsMouseDragging(ImGuiMouseButton_Right) || io.MouseWheel != 0.0f))
    {
        graph.follow = false;
    }
}

// Y signals against the X signal over the time window, e.g. lat/lon track or RPM vs speed.
void DrawXy(App& app, GraphState& graph, const GraphPngOptions* png = nullptr)
{
    if (graph.signals.size() < 2)
    {
        ImGui::TextDisabled("XY needs two signals: pick one as X in the Axis column, the others are Y.");
        return;
    }
    graph.x_signal = std::clamp(graph.x_signal, 0, static_cast<int>(graph.signals.size()) - 1);
    const GraphSignal& xs = graph.signals[static_cast<std::size_t>(graph.x_signal)];
    const auto with_unit = [](const GraphSignal& s)
    { return s.unit.empty() ? GraphSignalLabel(s) : std::format("{} [{}]", GraphSignalLabel(s), s.unit); };
    std::string y_label;
    for (std::size_t i = 0; i < graph.signals.size(); ++i)
    {
        if (static_cast<int>(i) != graph.x_signal && !graph.signals[i].hidden)
        {
            y_label += (y_label.empty() ? "" : ", ") + with_unit(graph.signals[i]);
        }
    }
    if (!ImPlot::BeginPlot("##xy", ImGui::GetContentRegionAvail(), png != nullptr && !png->legend ? ImPlotFlags_NoLegend : ImPlotFlags_None))
    {
        return;
    }
    const std::string x_label = with_unit(xs);
    // Fit while following; a zoom or pan stops following (Reset Zoom resumes), as in the time series.
    // The PNG export shows the range on screen.
    const ImPlotAxisFlags fit = graph.follow && png == nullptr ? ImPlotAxisFlags_AutoFit : ImPlotAxisFlags_None;
    ImPlot::SetupAxes(x_label.c_str(), y_label.c_str(), fit, fit);
    if (png != nullptr && graph.xy_shown[1] > graph.xy_shown[0] && graph.xy_shown[3] > graph.xy_shown[2])
    {
        ImPlot::SetupAxesLimits(graph.xy_shown[0], graph.xy_shown[1], graph.xy_shown[2], graph.xy_shown[3], ImPlotCond_Always);
    }
    if (png == nullptr)
    {
        StopFollowOnUserZoom(graph, false);
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    UpdateCursorValues(graph);
    for (std::size_t i = 0; i < graph.signals.size(); ++i)
    {
        const GraphSignal& signal = graph.signals[i];
        if (static_cast<int>(i) == graph.x_signal || signal.hidden)
        {
            continue;
        }
        const auto [times, values] = Stride(graph, signal);
        GraphXyPair(xs.t, xs.v, times, values, graph.x_min, graph.x_max, graph.scratch_t, graph.scratch_v);
        const int point_count = static_cast<int>(graph.scratch_t.size());
        if (point_count == 0)
        {
            continue;
        }
        const ImVec4 color = PngColor(png, ImGui::ColorConvertU32ToFloat4(signal.color));
        const std::string label = std::format("{}##{}", GraphSignalLabel(signal), i);
        ImPlotSpec spec;
        spec.LineColor = color;
        spec.FillColor = color;
        spec.LineWeight = 2.0f * ui_scale;
        ImPlot::PlotLine(label.c_str(), graph.scratch_t.data(), graph.scratch_v.data(), point_count, spec);
        spec.Marker = ImPlotMarker_Circle;
        if (graph.dots) // the latest point
        {
            spec.MarkerSize = 5.0f * ui_scale;
            ImPlot::PlotScatter(label.c_str(), &graph.scratch_t.back(), &graph.scratch_v.back(), 1, spec);
        }
        for (int k = 0; graph.cursor_on && (png == nullptr || png->cursors) && k < 2; ++k) // the curve's point at cursor time A / B
        {
            const double x = xs.at_cursor[static_cast<std::size_t>(k)];
            const double y = signal.at_cursor[static_cast<std::size_t>(k)];
            if (!std::isnan(x) && !std::isnan(y))
            {
                spec.LineColor = spec.FillColor = CursorColor(k);
                spec.MarkerSize = 6.0f * ui_scale;
                ImPlot::PlotScatter(label.c_str(), &x, &y, 1, spec);
                ImPlot::Annotation(x, y, CursorColor(k), ImVec2(8.0f * ui_scale, -8.0f * ui_scale), true, "%s", k == 0 ? "A" : "B");
            }
        }
    }
    if (png == nullptr)
    {
        const ImPlotRect limits = ImPlot::GetPlotLimits();
        graph.xy_shown = {limits.X.Min, limits.X.Max, limits.Y.Min, limits.Y.Max};
    }
    ImPlot::EndPlot();
}

// png: drawn for the PNG export (off screen, no input): the Y ranges on screen, its own decimation,
// cursors as static lines, legend and cursor values as chosen.
void DrawPlots(App& app, GraphState& graph, std::span<const int> slots, const GraphPngOptions* png = nullptr)
{
    const int slot_count = slots.empty() ? 1 : *std::max_element(slots.begin(), slots.end()) + 1;
    const int rows = (slot_count + kGraphAxesPerPlot - 1) / kGraphAxesPerPlot;
    UpdateCursorValues(graph);

    // Title of a subplot: the units on it, as the screenshot's per-plot titles.
    const auto row_title = [&](int row)
    {
        std::string title;
        for (std::size_t i = 0; i < graph.signals.size(); ++i)
        {
            const std::string& u = graph.signals[i].unit.empty() ? graph.signals[i].parent : graph.signals[i].unit;
            if (slots[i] / kGraphAxesPerPlot == row && title.find(u) == std::string::npos)
            {
                title += title.empty() ? u : ", " + u;
            }
        }
        return std::format("{}##row{}", title.empty() ? "Graph" : title, row);
    };

    if (graph.y_shown.size() < static_cast<std::size_t>(rows * kGraphAxesPerPlot))
    {
        graph.y_shown.resize(static_cast<std::size_t>(rows * kGraphAxesPerPlot), {0.0, 0.0});
    }
    const float line_scale = png != nullptr && png->style == GraphPngStyle::kPrint ? 1.4f : 1.0f; // print: bolder curves
    const auto plot_row = [&](int row)
    {
        ImPlot::SetupAxis(ImAxis_X1, row == rows - 1 ? "time" : nullptr);
        ImPlot::SetupAxisFormat(ImAxis_X1, FormatTimeTick, &graph);
        ImPlot::SetupAxisLinks(ImAxis_X1, &graph.x_min, &graph.x_max);
        bool used[kGraphAxesPerPlot] = {};
        for (int k = 0; k < kGraphAxesPerPlot; ++k)
        {
            const int slot = row * kGraphAxesPerPlot + k;
            // Label: the units on the axis, "name [unit]" when one signal is alone on it; text in
            // the colour of its first signal so each curve finds its axis.
            std::string label;
            const GraphSignal* first = nullptr;
            int on_axis = 0;
            for (std::size_t i = 0; i < graph.signals.size(); ++i)
            {
                if (slots[i] != slot)
                {
                    continue;
                }
                if (first == nullptr || (first->hidden && !graph.signals[i].hidden))
                {
                    first = &graph.signals[i]; // a hidden signal must not colour the axis of a shown one
                }
                ++on_axis;
                if (label.find(graph.signals[i].unit) == std::string::npos)
                {
                    label += label.empty() ? graph.signals[i].unit : ", " + graph.signals[i].unit;
                }
            }
            if (first == nullptr && k > 0)
            {
                continue;
            }
            if (on_axis == 1)
            {
                label = first->unit.empty() ? GraphSignalLabel(*first) : std::format("{} [{}]", GraphSignalLabel(*first), first->unit);
            }
            ImPlotAxisFlags flags = k > 0 ? ImPlotAxisFlags_AuxDefault : ImPlotAxisFlags_None;
            // A file view keeps fitting Y to the visible window: its samples are that window only.
            flags |= png == nullptr && (graph.follow || graph.fit_y > 0 || !app.trace.file.empty())
                         ? ImPlotAxisFlags_AutoFit | ImPlotAxisFlags_RangeFit
                         : ImPlotAxisFlags_None;
            if (first != nullptr)
            {
                ImPlot::PushStyleColor(ImPlotCol_AxisText, PngColor(png, ImGui::ColorConvertU32ToFloat4(first->color)));
            }
            ImPlot::SetupAxis(ImAxis_Y1 + k, label.empty() ? nullptr : label.c_str(), flags);
            const std::array<double, 2>& shown = graph.y_shown[static_cast<std::size_t>(slot)];
            if (png != nullptr && shown[1] > shown[0])
            {
                ImPlot::SetupAxisLimits(ImAxis_Y1 + k, shown[0], shown[1], ImPlotCond_Always);
            }
            if (first != nullptr)
            {
                ImPlot::PopStyleColor();
            }
            used[k] = true;
        }
        ImPlot::SetupFinish();
        for (int k = 0; png == nullptr && k < kGraphAxesPerPlot; ++k)
        {
            if (used[k])
            {
                const ImPlotRange y = ImPlot::GetPlotLimits(ImAxis_X1, ImAxis_Y1 + k).Y;
                graph.y_shown[static_cast<std::size_t>(row * kGraphAxesPerPlot + k)] = {y.Min, y.Max};
            }
        }
        if (graph.log_t >= 0.0) // the Log's selected row or (file view) top row
        {
            ImPlotSpec line;
            line.LineColor = ImGui::GetStyleColorVec4(ImGuiCol_Text);
            line.LineWeight = 1.0f;
            ImPlot::SetAxes(ImAxis_X1, ImAxis_Y1);
            ImPlot::PlotInfLines("##log", &graph.log_t, 1, line);
        }
        if (png == nullptr && ImPlot::IsPlotHovered() && ImGui::IsMouseReleased(ImGuiMouseButton_Left)
            && ImGui::GetIO().MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] < 9.0f) // a click, not a pan
        {
            graph.click_t = ImPlot::GetPlotMousePos(ImAxis_X1).x;
        }

        const int buckets = std::max(1, static_cast<int>(ImPlot::GetPlotSize().x));
        if (png == nullptr)
        {
            graph.plot_px = buckets; // for the next file-view window (one frame late is fine)
        }
        std::vector<double> png_t; // the export's own decimation: the screen's cache stays as it is
        std::vector<double> png_v;
        const float ui_scale = ImGui::GetFontSize() / 15.0f;
        for (std::size_t i = 0; i < graph.signals.size(); ++i)
        {
            GraphSignal& signal = graph.signals[i];
            if (slots[i] / kGraphAxesPerPlot != row || signal.hidden)
            {
                continue;
            }
            ImPlot::SetAxes(ImAxis_X1, ImAxis_Y1 + slots[i] % kGraphAxesPerPlot);
            const auto [times, values] = Stride(graph, signal);
            // Decimated once per change of window / width / samples, not per frame (perf: 2-4 % of the
            // main thread went to re-decimating an unchanged view on every redraw).
            const std::array<double, 5> key{graph.x_min, graph.x_max, static_cast<double>(buckets), static_cast<double>(times.size()),
                                            static_cast<double>(graph.downsample)};
            if (png != nullptr)
            {
                GraphDecimate(times, values, graph.x_min, graph.x_max, buckets, png_t, png_v);
            }
            else if (key != signal.dec_key)
            {
                signal.dec_key = key;
                GraphDecimate(times, values, graph.x_min, graph.x_max, buckets, signal.dec_t, signal.dec_v);
            }
            const std::vector<double>& decimated_t = png != nullptr ? png_t : signal.dec_t;
            const std::vector<double>& decimated_v = png != nullptr ? png_v : signal.dec_v;
            const ImVec4 color = PngColor(png, ImGui::ColorConvertU32ToFloat4(signal.color));
            ImPlotSpec spec;
            spec.LineColor = color;
            spec.FillColor = color;
            // Dots only while the samples are sparse: after min/max decimation there are two points
            // per pixel column and markers would only thicken the line (and double the vertex count).
            if (graph.dots && decimated_t.size() < static_cast<std::size_t>(buckets) / 2)
            {
                // A marker shape per signal, so series are not told apart by hue alone (ui-ux-pro-max:
                // charts, accessibility); the shape cycles with the slot's colour index.
                constexpr ImPlotMarker kShapes[] = {ImPlotMarker_Circle, ImPlotMarker_Square, ImPlotMarker_Diamond,
                                                   ImPlotMarker_Up, ImPlotMarker_Down, ImPlotMarker_Cross};
                spec.Marker = kShapes[i % std::size(kShapes)];
                spec.MarkerSize = 2.5f * ui_scale;
            }
            spec.LineWeight = 2.5f * ui_scale * line_scale;
            const std::string label = std::format("{}##{}", GraphSignalLabel(signal), i);
            ImPlot::PlotLine(label.c_str(), decimated_t.data(), decimated_v.data(), static_cast<int>(decimated_t.size()), spec);
            for (int k = 0; graph.cursor_on && (png == nullptr || png->cursors) && k < 2; ++k)
            {
                const double y = signal.at_cursor[static_cast<std::size_t>(k)];
                if (!std::isnan(y))
                {
                    ImPlot::Annotation(k == 0 ? graph.cursor_a : graph.cursor_b, y, color, ImVec2(8.0f * ui_scale, -8.0f * ui_scale), true,
                                       "%s: %s %s", GraphSignalLabel(signal).c_str(), GraphFormatValue(signal, y).c_str(), signal.unit.c_str());
                }
            }
        }

        const auto accept = [&](int slot)
        {
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kDragPayload))
            {
                const int i = *static_cast<const int*>(payload->Data);
                if (i >= 0 && i < static_cast<int>(graph.signals.size()))
                {
                    graph.signals[static_cast<std::size_t>(i)].axis = slot;
                    graph.slots_dirty = true;
                }
            }
            ImGui::EndDragDropTarget();
        };
        if (png != nullptr)
        {
            // The export: cursors as plain lines with their tags, nothing to drag.
            for (int k = 0; graph.cursor_on && png->cursors && k < 2; ++k)
            {
                const double x = k == 0 ? graph.cursor_a : graph.cursor_b;
                ImPlotSpec line;
                line.LineColor = CursorColor(k);
                line.LineWeight = 1.5f * ui_scale;
                ImPlot::PlotInfLines(k == 0 ? "##A" : "##B", &x, 1, line);
                ImPlot::TagX(x, CursorColor(k), "%s %s%s", k == 0 ? "A" : "B", FormatDuration(x, 3).c_str(), std::abs(x) < 60.0 ? " s" : "");
            }
            return;
        }
        for (int k = 0; k < kGraphAxesPerPlot; ++k)
        {
            // Only axes set up above: an unused Y2/Y3 has id 0 and asserts in BeginDragDropTargetCustom.
            if (k > 0 && std::find(slots.begin(), slots.end(), row * kGraphAxesPerPlot + k) == slots.end())
            {
                continue;
            }
            if (ImPlot::BeginDragDropTargetAxis(ImAxis_Y1 + k))
            {
                accept(row * kGraphAxesPerPlot + k);
            }
        }
        if (ImPlot::BeginDragDropTargetPlot()) // the plot area: a new slot, i.e. a new axis or subplot
        {
            accept(slot_count);
        }

        if (graph.place_cursor_y && row == 0)
        {
            const ImPlotRange y = ImPlot::GetPlotLimits(ImAxis_X1, ImAxis_Y1).Y;
            graph.cursor_y1 = y.Min + y.Size() / 3.0;
            graph.cursor_y2 = y.Min + y.Size() * 2.0 / 3.0;
            graph.place_cursor_y = false;
        }
        bool cursor_held = false;
        for (int k = 0; graph.cursor_on && k < 2; ++k)
        {
            double& x = k == 0 ? graph.cursor_a : graph.cursor_b;
            bool held = false;
            ImPlot::DragLineX(k, &x, CursorColor(k), 1.5f, ImPlotDragToolFlags_None, nullptr, nullptr, &held);
            ImPlot::TagX(x, CursorColor(k), "%s %s%s", k == 0 ? "A" : "B", FormatDuration(x, 3).c_str(), std::abs(x) < 60.0 ? " s" : "");
            cursor_held |= held;
        }
        for (int k = 0; graph.cursor_y_on && row == 0 && k < 2; ++k)
        {
            double& y = k == 0 ? graph.cursor_y1 : graph.cursor_y2;
            bool held = false;
            ImPlot::SetAxes(ImAxis_X1, ImAxis_Y1);
            ImPlot::DragLineY(2 + k, &y, CursorColor(k), 1.5f, ImPlotDragToolFlags_None, nullptr, nullptr, &held);
            ImPlot::TagY(y, CursorColor(k), "%s %.6g", k == 0 ? "Y1" : "Y2", y);
            cursor_held |= held;
        }
        const ImGuiIO& io = ImGui::GetIO();
        // a / b over the plot put cursor A / B at the mouse (typed characters, as vim_nav: any layout;
        // vim_nav has no a/b and only acts on the focused list).
        if (ImPlot::IsPlotHovered() && !io.WantTextInput)
        {
            for (const ImWchar character : io.InputQueueCharacters)
            {
                if (character == 'a' || character == 'b')
                {
                    (character == 'a' ? graph.cursor_a : graph.cursor_b) = ImPlot::GetPlotMousePos(ImAxis_X1, ImAxis_Y1).x;
                    graph.cursor_on = true;
                }
            }
        }
        StopFollowOnUserZoom(graph, cursor_held);
    };

    const ImVec2 size = ImGui::GetContentRegionAvail();
    const ImPlotFlags plot_flags = png != nullptr && !png->legend ? ImPlotFlags_NoLegend : ImPlotFlags_None;
    if (rows == 1)
    {
        if (ImPlot::BeginPlot(row_title(0).c_str(), size, plot_flags))
        {
            plot_row(0);
            ImPlot::EndPlot();
        }
    }
    else if (ImPlot::BeginSubplots("##graphs", rows, 1, size, ImPlotSubplotFlags_LinkAllX | ImPlotSubplotFlags_NoTitle))
    {
        for (int row = 0; row < rows; ++row)
        {
            if (ImPlot::BeginPlot(row_title(row).c_str(), ImVec2(-1, 0), plot_flags))
            {
                plot_row(row);
                ImPlot::EndPlot();
            }
        }
        ImPlot::EndSubplots();
    }
}

// Long format: signal, t, value. One row per sample of every visible signal.
void ExportCsv(const GraphState& graph, const std::string& path)
{
    std::ofstream out(path, std::ios::binary);
    out << "signal,unit,time_s,value\n";
    for (const auto& signal : graph.signals)
    {
        if (signal.hidden)
        {
            continue;
        }
        const std::string label = GraphSignalLabel(signal);
        for (std::size_t i = 0; i < signal.t.size(); ++i)
        {
            out << label << ',' << signal.unit << ',' << std::format("{:.6f},{:.9g}", signal.t[i], signal.v[i]) << '\n';
        }
    }
    if (!out)
    {
        LogError(std::format("Graph: could not write {}", path));
    }
}

// Text cards and gauges share the grid; `cell` draws one signal.
template <class Cell>
void DrawGrid(GraphState& graph, Cell cell)
{
    if (!ImGui::BeginTable("##grid", std::max(1, graph.columns), ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_ScrollY))
    {
        return;
    }
    for (std::size_t i = 0; i < graph.signals.size(); ++i)
    {
        if (graph.signals[i].hidden)
        {
            continue;
        }
        ImGui::TableNextColumn();
        ImGui::PushID(static_cast<int>(i));
        cell(graph.signals[i]);
        ImGui::PopID();
    }
    ImGui::EndTable();
}

// Scale ends for a dial or a value box: DBC min/max, or the seen range when the DBC has none.
std::pair<double, double> ValueRange(const GraphSignal& signal)
{
    if (signal.max > signal.min)
    {
        return {signal.min, signal.max};
    }
    return {signal.seen_min, signal.seen_max > signal.seen_min ? signal.seen_max : signal.seen_min + 1.0};
}

// Width at font size `size` of the widest text the signal's value takes (its range ends and
// `now`). The number is right-aligned in a box this wide, so the decimal point stays put while
// the digits in front of it come and go.
float ValueBoxWidth(const GraphSignal& signal, float size, const std::string& now)
{
    const auto [low, high] = ValueRange(signal);
    float width = 0.0f;
    for (const std::string& text : {GraphFormatValue(signal, low), GraphFormatValue(signal, high), now})
    {
        width = std::max(width, ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x);
    }
    return width;
}

void DrawTextCard(const GraphSignal& signal)
{
    const float font = ImGui::GetFontSize();
    ImGui::PushStyleColor(ImGuiCol_Border, signal.color);
    if (ImGui::BeginChild("##card", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY))
    {
        ImGui::TextDisabled("%s", signal.parent.c_str());
        ImGui::TextUnformatted(signal.name.c_str());
        ImGui::PushFont(nullptr, font * 2.0f);
        const std::string value = GraphFormatValue(signal, signal.v.empty() ? std::numeric_limits<double>::quiet_NaN() : signal.v.back());
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ValueBoxWidth(signal, font * 2.0f, value) - ImGui::CalcTextSize(value.c_str()).x);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(signal.color), "%s", value.c_str());
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(signal.unit.c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

// Porthole dial as the instrument panel's gauge, with the signal's colour as the water line up to
// the needle. DBC min/max, or the seen range when the DBC has none. Text grows with the dial.
void DrawGauge(const GraphSignal& signal)
{
    const float font = ImGui::GetFontSize();
    const float width = ImGui::GetContentRegionAvail().x;
    const float radius = std::clamp(width * 0.42f, font * 3.0f, font * 14.0f);
    const ImVec2 top_left = ImGui::GetCursorScreenPos();
    const ImVec2 center(top_left.x + width * 0.5f, top_left.y + radius + 4.0f);
    const auto [low, high] = ValueRange(signal);
    const double value = signal.v.empty() ? low : signal.v.back();
    const float frac = static_cast<float>(std::clamp((value - low) / (high - low), 0.0, 1.0));
    const float angle = kDialStart + frac * kDialSpan;

    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    ImFont* face = ImGui::GetFont();
    const auto text_at = [&](float size, float x_anchor, float align, float y, ImU32 col, const std::string& text)
    {
        const float text_width = face->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
        draw_list->AddText(face, size, ImVec2(x_anchor - text_width * align, y), col, text.c_str());
    };
    DialFace(draw_list, center, radius);
    DialTicks(draw_list, center, radius, 0.78f);
    if (!signal.v.empty())
    {
        draw_list->PathArcTo(center, radius * 0.86f, kDialStart, angle, 48);
        draw_list->PathStroke(signal.color, ImDrawFlags_None, radius * 0.08f);
        DialNeedle(draw_list, center, radius * 0.76f, angle, IM_COL32(0xe6, 0xf4, 0xf1, 255));
    }
    DialHub(draw_list, center, radius);

    // Value inside the dial below the centre, as wide as the dial allows: in the wedge under the
    // scale's ends, where the needle never points. A value too long to be readable in there goes
    // on a line of its own under the name instead of sticking out of the dial.
    // The number is right-aligned in a box as wide as the widest value, the unit after it: neither
    // the text size nor the decimal point moves with the value.
    const std::string number = GraphFormatValue(signal, signal.v.empty() ? std::nan("") : value);
    const std::string unit = signal.unit.empty() ? "" : " " + signal.unit;
    const float box_w = ValueBoxWidth(signal, font, number);
    const float value_w = std::max(box_w + face->CalcTextSizeA(font, FLT_MAX, 0.0f, unit.c_str()).x, 1.0f);
    const auto value_at = [&](float size, float y, ImU32 col)
    {
        const float x = center.x - value_w * size / font * 0.5f + box_w * size / font; // the number's right edge
        text_at(size, x, 1.0f, y, col, number);
        text_at(size, x, 0.0f, y, col, unit);
    };
    const float value_size = std::min(radius * 0.3f, font * radius * 0.9f / value_w);
    const bool value_inside = value_size >= font * 0.8f;
    if (value_inside)
    {
        value_at(value_size, center.y + radius * 0.45f, IM_COL32_WHITE);
    }

    // Scale ends and name outside the dial, in the theme's text colours.
    const float small = std::clamp(radius * 0.16f, font, font * 1.6f);
    const float name_size = std::clamp(radius * 0.2f, font, font * 2.0f);
    const float bottom = center.y + radius * 0.82f;
    text_at(small, center.x - radius, 0.0f, bottom, ImGui::GetColorU32(ImGuiCol_TextDisabled), GraphFormatValue(signal, low));
    text_at(small, center.x + radius, 1.0f, bottom, ImGui::GetColorU32(ImGuiCol_TextDisabled), GraphFormatValue(signal, high));
    text_at(name_size, center.x, 0.5f, center.y + radius + small * 0.4f, ImGui::GetColorU32(ImGuiCol_Text), signal.name);
    float bottom_y = center.y + radius + small * 0.4f + name_size * 1.4f;
    if (!value_inside)
    {
        const float under = std::min(font, font * width / value_w); // never wider than the cell
        value_at(under, bottom_y, ImGui::GetColorU32(ImGuiCol_Text));
        bottom_y += under * 1.4f;
    }
    ImGui::Dummy(ImVec2(width, bottom_y - top_left.y));
}

struct PngSize
{
    const char* label;
    int w, h;
};
constexpr PngSize kPngSizes[] = {{"As on screen", 0, 0},          {"1280 x 720", 1280, 720},  {"1920 x 1080 (Full HD)", 1920, 1080},
                                 {"2560 x 1440", 2560, 1440},     {"3840 x 2160 (4K)", 3840, 2160}, {"Custom", 0, 0}};
constexpr const char* kPngScales[] = {"Auto", "1x", "1.5x", "2x", "3x"};
constexpr float kPngScaleValues[] = {0.0f, 1.0f, 1.5f, 2.0f, 3.0f};
constexpr int kPngMaxSide = 8192; // within any GL_MAX_TEXTURE_SIZE a desktop GPU has

// The visible signals' names, the export's default title.
std::string PngAutoTitle(const GraphState& graph)
{
    std::string title;
    for (const GraphSignal& signal : graph.signals)
    {
        if (!signal.hidden)
        {
            title += (title.empty() ? "" : ", ") + GraphSignalLabel(signal);
        }
    }
    return title.empty() ? std::string("Graph") : title;
}

void DrawPngDialog(GraphState& graph)
{
    constexpr const char* kPopup = "Export Graph as PNG";
    if (graph.png_dialog)
    {
        ImGui::OpenPopup(kPopup);
        graph.png_dialog = false;
    }
    if (!ImGui::BeginPopupModal(kPopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }
    GraphPngOptions& graph_png_options = graph.png;
    const float em = ImGui::GetFontSize();
    ImGui::SeparatorText("Image");
    ImGui::SetNextItemWidth(em * 14.0f);
    ImGui::Combo("Size", &graph_png_options.size, [](void*, int i) { return kPngSizes[i].label; }, nullptr, static_cast<int>(std::size(kPngSizes)));
    if (graph_png_options.size == static_cast<int>(std::size(kPngSizes)) - 1)
    {
        ImGui::SetNextItemWidth(em * 6.0f);
        ImGui::InputInt("##w", &graph_png_options.width, 0);
        ImGui::SameLine();
        ImGui::TextUnformatted("x");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 6.0f);
        ImGui::InputInt("##h", &graph_png_options.height, 0);
        graph_png_options.width = std::clamp(graph_png_options.width, 64, kPngMaxSide);
        graph_png_options.height = std::clamp(graph_png_options.height, 64, kPngMaxSide);
    }
    ImGui::SetNextItemWidth(em * 14.0f);
    ImGui::Combo("Text and lines", &graph_png_options.scale, kPngScales, static_cast<int>(std::size(kPngScales)));
    ImGui::SetItemTooltip("Auto grows with the height: 1x up to about 900 px, 2.4x at 4K");
    ImGui::SeparatorText("Style");
    int style = static_cast<int>(graph_png_options.style);
    ImGui::RadioButton("Kraken", &style, 0);
    ImGui::SetItemTooltip("The app's current theme");
    ImGui::SameLine();
    ImGui::RadioButton("Light", &style, 1);
    ImGui::SameLine();
    ImGui::RadioButton("Print", &style, 2);
    ImGui::SetItemTooltip("White, black text, bolder curves");
    ImGui::SameLine();
    ImGui::RadioButton("Transparent", &style, 3);
    ImGui::SetItemTooltip("No background, for slides");
    graph_png_options.style = static_cast<GraphPngStyle>(style);
    ImGui::SeparatorText("Contents");
    ImGui::SetNextItemWidth(em * 22.0f);
    ImGui::InputTextWithHint("Title", PngAutoTitle(graph).c_str(), &graph_png_options.title);
    ImGui::Checkbox("Time range under the title", &graph_png_options.subtitle);
    ImGui::Checkbox("Legend", &graph_png_options.legend);
    ImGui::BeginDisabled(!graph.cursor_on);
    ImGui::Checkbox("Cursors and their values", &graph_png_options.cursors);
    ImGui::EndDisabled();
    if (!graph.cursor_on)
    {
        ImGui::SetItemTooltip("Turn the cursors on in the graph first");
    }
    ImGui::Checkbox("Kraken Explorer watermark", &graph_png_options.watermark);
    const auto [width, height] = GraphPngSize(graph_png_options, graph.view_w, graph.view_h);
    ImGui::TextDisabled("%d x %d px, text and lines %.1fx", width, height, GraphPngScale(graph_png_options, height));
    ImGui::Separator();
    if (ImGui::Button("Save..."))
    {
        FileDialogOpen(graph.export_dialog, FileDialogMode::kSave, "Export plot as PNG", graph.png_last, {{"PNG image", "*.png"}});
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape))
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// The graph once more, in a window of the export's size that never reaches the screen: main.cpp
// renders its draw list into a framebuffer (App::PngExport). Same data, axes and cursors as on
// screen; the style's colours, a title, the scale's font size and line widths.
void DrawPngExport(App& app, GraphState& graph)
{
    const GraphPngOptions& graph_png_options = graph.png;
    const auto [width, height] = GraphPngSize(graph_png_options, graph.view_w, graph.view_h);
    const float scale = GraphPngScale(graph_png_options, height);
    const bool light = graph_png_options.style == GraphPngStyle::kLight || graph_png_options.style == GraphPngStyle::kPrint;
    const bool transparent = graph_png_options.style == GraphPngStyle::kTransparent;
    const ImVec4 ink = light ? ImVec4(0.09f, 0.14f, 0.16f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_Text);
    const ImVec4 dim = light ? ImVec4(0.33f, 0.40f, 0.43f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    const ImVec4 paper = graph_png_options.style == GraphPngStyle::kPrint ? ImVec4(1, 1, 1, 1)
                         : light                         ? ImVec4(0.97f, 0.98f, 0.98f, 1.0f)
                                                         : ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    // A window's clip rect is cut to its viewport: for this one Begin the main viewport is as big as
    // the image, so a 4K export from a smaller screen keeps all of it.
    const ImVec2 screen = viewport->Size;
    viewport->Size = ImVec2(std::max(viewport->Size.x, static_cast<float>(width)), std::max(viewport->Size.y, static_cast<float>(height)));
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(ImVec2(static_cast<float>(width), static_cast<float>(height)));
    ImGui::SetNextWindowViewport(viewport->ID);
    const float pad = 28.0f * scale;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ink);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    const float base = ImGui::GetStyle().FontSizeBase * scale;
    ImGui::PushFont(nullptr, base);
    ImPlot::PushStyleColor(ImPlotCol_FrameBg, ImVec4(0, 0, 0, 0));
    if (light || transparent)
    {
        ImPlot::PushStyleColor(ImPlotCol_PlotBg, transparent ? ImVec4(0, 0, 0, 0) : ImVec4(1, 1, 1, light ? 0.0f : 1.0f));
        ImPlot::PushStyleColor(ImPlotCol_AxisGrid, light ? ImVec4(0, 0, 0, 0.10f) : ImPlot::GetStyle().Colors[ImPlotCol_AxisGrid]);
        ImPlot::PushStyleColor(ImPlotCol_AxisText, ink);
        ImPlot::PushStyleColor(ImPlotCol_TitleText, ink);
        ImPlot::PushStyleColor(ImPlotCol_LegendText, ink);
        ImPlot::PushStyleColor(ImPlotCol_LegendBg, light ? ImVec4(1, 1, 1, 0.85f) : ImVec4(0, 0, 0, 0.35f));
        ImPlot::PushStyleColor(ImPlotCol_LegendBorder, light ? ImVec4(0, 0, 0, 0.15f) : ImVec4(1, 1, 1, 0.2f));
        ImPlot::PushStyleColor(ImPlotCol_PlotBorder, light ? ImVec4(0, 0, 0, 0.20f) : ImVec4(1, 1, 1, 0.25f));
    }
    const auto scaled = [scale](auto value)
    {
        if constexpr (std::is_same_v<decltype(value), ImVec2>)
        {
            return ImVec2(value.x * scale, value.y * scale);
        }
        else
        {
            return value * scale;
        }
    };
    ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, scaled(ImPlot::GetStyle().PlotPadding));
    ImPlot::PushStyleVar(ImPlotStyleVar_LabelPadding, scaled(ImPlot::GetStyle().LabelPadding));
    ImPlot::PushStyleVar(ImPlotStyleVar_LegendPadding, scaled(ImPlot::GetStyle().LegendPadding));
    ImPlot::PushStyleVar(ImPlotStyleVar_LegendInnerPadding, scaled(ImPlot::GetStyle().LegendInnerPadding));
    ImPlot::PushStyleVar(ImPlotStyleVar_LegendSpacing, scaled(ImPlot::GetStyle().LegendSpacing));
    ImPlot::PushStyleVar(ImPlotStyleVar_MajorTickLen, scaled(ImPlot::GetStyle().MajorTickLen));
    ImPlot::PushStyleVar(ImPlotStyleVar_MinorTickLen, scaled(ImPlot::GetStyle().MinorTickLen));
    ImPlot::PushStyleVar(ImPlotStyleVar_MajorTickSize, scaled(ImPlot::GetStyle().MajorTickSize));
    ImPlot::PushStyleVar(ImPlotStyleVar_MinorTickSize, scaled(ImPlot::GetStyle().MinorTickSize));
    ImPlot::PushStyleVar(ImPlotStyleVar_MajorGridSize, scaled(ImPlot::GetStyle().MajorGridSize));
    ImPlot::PushStyleVar(ImPlotStyleVar_PlotBorderSize, scaled(ImPlot::GetStyle().PlotBorderSize));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav
                                       | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoFocusOnAppearing
                                       | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground;
    if (ImGui::Begin("##graph_png", nullptr, kFlags))
    {
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        const ImVec2 top_left = ImGui::GetWindowPos();
        const ImVec2 bottom_right(top_left.x + static_cast<float>(width), top_left.y + static_cast<float>(height));
        if (!transparent)
        {
            draw_list->AddRectFilled(top_left, bottom_right, ImGui::GetColorU32(paper));
            if (!light) // a deep-sea glow from the bottom, as the app's chrome
            {
                const ImU32 glow = ImGui::GetColorU32(ImVec4(0.05f, 0.45f, 0.50f, 0.18f));
                draw_list->AddRectFilledMultiColor(ImVec2(top_left.x, bottom_right.y - height * 0.45f), bottom_right, IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0), glow, glow);
            }
        }
        ImGui::PushFont(nullptr, base * 1.7f);
        ImGui::TextUnformatted(graph_png_options.title.empty() ? PngAutoTitle(graph).c_str() : graph_png_options.title.c_str());
        ImGui::PopFont();
        if (graph_png_options.subtitle)
        {
            const double span = graph.x_max - graph.x_min;
            int shown = 0;
            for (const GraphSignal& signal : graph.signals)
            {
                shown += signal.hidden ? 0 : 1;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, dim);
            ImGui::Text("%s - %s  (%s%s)  ·  %d signal%s", FormatDuration(graph.x_min, 3).c_str(), FormatDuration(graph.x_max, 3).c_str(),
                        FormatDuration(span, 3).c_str(), span < 60.0 ? " s" : "", shown, shown == 1 ? "" : "s");
            ImGui::PopStyleColor();
        }
        ImGui::Dummy(ImVec2(0.0f, 8.0f * scale));
        const float mark_h = graph_png_options.watermark ? ImGui::GetTextLineHeightWithSpacing() : 0.0f;
        if (ImGui::BeginChild("##png_plot", ImVec2(0.0f, -mark_h), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground))
        {
            switch (graph.view)
            {
            case GraphView::kTimeSeries: DrawPlots(app, graph, GraphSlots(graph), &graph_png_options); break;
            case GraphView::kXy: DrawXy(app, graph, &graph_png_options); break;
            case GraphView::kText: DrawGrid(graph, DrawTextCard); break;
            case GraphView::kGauge: DrawGrid(graph, DrawGauge); break;
            }
        }
        ImGui::EndChild();
        if (graph_png_options.watermark)
        {
            char squid[5] = {};
            ImTextCharToUtf8(squid, kThemeSquidCodepoint);
            const std::string mark = std::string(squid) + " Kraken Explorer";
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(dim.x, dim.y, dim.z, 0.8f));
            ImGui::SetCursorPosX(static_cast<float>(width) - pad - ImGui::CalcTextSize(mark.c_str()).x);
            ImGui::TextUnformatted(mark.c_str());
            ImGui::PopStyleColor();
        }
        app.png_export = App::PngExport{.x = top_left.x, .y = top_left.y, .w = width, .h = height, .transparent = transparent, .path = graph.png_path};
    }
    const ImGuiWindow* root = ImGui::GetCurrentWindow();
    ImGui::End();
    if (app.png_export)
    {
        for (ImGuiWindow* win : ImGui::GetCurrentContext()->Windows) // the export window and its children, drawn this frame
        {
            if (win->RootWindow == root && win->Active)
            {
                app.png_export->lists.push_back(win->DrawList);
            }
        }
    }
    ImPlot::PopStyleVar(11);
    ImPlot::PopStyleColor(light || transparent ? 9 : 1);
    ImGui::PopFont();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    viewport->Size = screen;
    graph.png_path.clear();
}

void DrawToolbar(App& app, GraphState& graph)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    int view = static_cast<int>(graph.view);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("View Type:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f * ui_scale);
    if (ImGui::Combo("##view", &view, kViewNames, IM_ARRAYSIZE(kViewNames)))
    {
        graph.view = static_cast<GraphView>(view);
    }
    ImGui::SameLine();
    const bool plot = graph.view == GraphView::kTimeSeries || graph.view == GraphView::kXy;
    if (plot)
    {
        ImGui::TextUnformatted("Duration:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80.0f * ui_scale);
        if (ImGui::Combo("##duration", &graph.duration, kDurationNames, IM_ARRAYSIZE(kDurationNames)))
        {
            graph.follow = true;
        }
        ImGui::SameLine();
        const double mid = (graph.x_min + graph.x_max) * 0.5;
        const double half = (graph.x_max - graph.x_min) * 0.5;
        if (ImGui::Button("Zoom +"))
        {
            graph.follow = false;
            graph.x_min = mid - half * 0.5;
            graph.x_max = mid + half * 0.5;
        }
        ImGui::SameLine();
        if (ImGui::Button("Zoom -"))
        {
            graph.follow = false;
            graph.x_min = mid - half * 2.0;
            graph.x_max = mid + half * 2.0;
        }
        SameLineOrWrap(IconTextButtonWidth("Reset Zoom"));
        if (IconTextButton("Reset Zoom", Icon::kViewRefresh))
        {
            graph.follow = true;
        }
        ImGui::SetItemTooltip("Follow the newest data and fit the Y axes");
        // Live: lit while the window follows the newest data; a zoom or pan turns it off, a click toggles it.
        SameLineOrWrap(IconTextButtonWidth("Live"));
        const bool live = graph.follow;
        if (live)
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        }
        if (IconTextButton("Live", Icon::kActivity))
        {
            graph.follow = !graph.follow;
        }
        if (live)
        {
            ImGui::PopStyleColor();
        }
        ImGui::SetItemTooltip(live ? "Following the newest data. Click to freeze the view" : "Frozen. Click to follow the newest data again");
    }
    else
    {
        ImGui::TextUnformatted("Columns:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80.0f * ui_scale);
        ImGui::SliderInt("##columns", &graph.columns, 1, 4);
    }
    SameLineOrWrap(IconTextButtonWidth("Clear"));
    if (IconTextButton("Clear", Icon::kEditClear))
    {
        ClearSamples(graph);
        graph.next_index = app.trace.end;
    }
}

namespace
{

// The graph keeps to the Log (its Log view, Monitor tab). A selected row (j/k, a Value Search hit)
// is a line in the plot and the window centres on it whenever the selection moves (same zoom). In
// a file view without a selection the line is the Log's top row, the window follows it when it
// leaves the window, and a click in the plot puts the Log on that time. ponytail: the live Log
// scrolls in pixels, so live only a selection is followed.
void SyncWithLog(App& app, const WorkspaceTab& tab, GraphState& graph)
{
    graph.log_t = -1.0;
    const Trace& t = app.trace;
    const auto it = app.trace_windows.find(tab.uid);
    if (graph.start_ns < 0 || it == app.trace_windows.end())
    {
        graph.click_t = -1.0;
        return;
    }
    TraceWindowState& trace_window = it->second;
    const bool file = !t.file.empty();
    const bool filtered = file && !trace_window.file_filtered.empty();
    if (file && graph.click_t >= 0.0)
    {
        const int64_t click_ns = graph.start_ns + static_cast<int64_t>(graph.click_t * 1e9);
        TraceWindowGoto(trace_window, t, static_cast<uint64_t>(std::ranges::lower_bound(t.file, click_ns, {}, &FrameCacheRec::ts_ns) - t.file.begin()), 0);
        graph.log_sel = UINT64_MAX - 1; // moved to where the user clicked: no recentring
    }
    graph.click_t = -1.0;
    const bool log_view = trace_window.tab == TraceTab::kMonitor && trace_window.modes[static_cast<int>(TraceTab::kMonitor)] == TraceViewMode::kRolling;
    const uint64_t row_count = filtered ? trace_window.file_filtered.size() : file ? t.file.size() : trace_window.rolling.size();
    const auto frame_at = [&](uint64_t row) // trace index of Log row `row`
    {
        return file ? t.begin + (filtered ? trace_window.file_filtered[row] : row) : trace_window.rolling[row].index;
    };
    uint64_t sel = UINT64_MAX;
    if (log_view && trace_window.selected >= 0 && static_cast<uint64_t>(trace_window.selected) < row_count)
    {
        sel = frame_at(static_cast<uint64_t>(trace_window.selected));
    }
    const bool moved = sel != graph.log_sel && graph.log_sel != UINT64_MAX - 1;
    graph.log_sel = sel;
    if (sel == UINT64_MAX && (!file || row_count == 0))
    {
        return;
    }
    const uint64_t index = sel != UINT64_MAX ? sel : frame_at(std::min(trace_window.file_top, row_count - 1));
    if (index < t.begin || index >= t.begin + TraceSize(t))
    {
        return; // dropped from the trace since
    }
    graph.log_t = static_cast<double>(TraceAt(t, index).ts_ns - graph.start_ns) * 1e-9;
    if ((sel != UINT64_MAX && moved) || graph.log_t < graph.x_min || graph.log_t > graph.x_max)
    {
        const double half = (graph.x_max - graph.x_min) * 0.5;
        graph.follow = false;
        graph.x_min = graph.log_t - half;
        graph.x_max = graph.log_t + half;
    }
}

// [t0, t1] (absolute ns) with some margin, cursors A and B on its ends. Needs the time base.
void CentreOn(GraphState& graph, int64_t t0_ns, int64_t t1_ns)
{
    const double start = static_cast<double>(t0_ns - graph.start_ns) * 1e-9;
    const double end = static_cast<double>(t1_ns - graph.start_ns) * 1e-9;
    const double pad = std::max((end - start) * 0.25, 5.0); // a single sample: 10 s of context around it
    graph.follow = false;
    graph.fit_y = 3; // the samples of the new window arrive a frame later; fit Y to them, not to the old ones
    graph.x_min = start - pad;
    graph.x_max = end + pad;
    graph.cursor_on = true;
    graph.cursor_a = start;
    graph.cursor_b = end;
}

} // namespace

void DrawGraph(App& app, const WorkspaceTab& tab, GraphState& graph)
{
    for (GraphSignal& signal : graph.signals) // palette colours follow a theme switch (dark ones vanish on light)
    {
        signal.color = ThemeSignalColorRemap(signal.color);
    }
    const std::string title = graph.id == 0 ? std::string("Graph") : std::format("Graph {}", graph.id);
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    if (graph.id != 0)
    {
        ImGui::SetNextWindowSize(ImVec2(900.0f * ui_scale, 550.0f * ui_scale), ImGuiCond_FirstUseEver);
    }
    if (graph.standalone)
    {
        ImGuiWindowClass window_class;
        window_class.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge; // its own OS window
        ImGui::SetNextWindowClass(&window_class);
    }
    if (graph.dock_into != 0)
    {
        ImGui::SetNextWindowDockID(graph.dock_into, ImGuiCond_Always);
        graph.dock_into = 0;
    }
    const bool visible = ImGui::Begin(WorkspaceWindowName(tab, title.c_str()).c_str(), graph.id == 0 ? nullptr : &graph.open);
    if (visible)
    {
        DrawToolbar(app, graph);
        if (const TriggerState trig = ConditionalLoggingState(app.conditional_logging); trig != TriggerState::kOff)
        {
            const unsigned color = ThemeTextColor(trig == TriggerState::kArmed ? ThemeText::kWarn : ThemeText::kRec);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s%s", TriggerStateLabel(trig),
                               trig == TriggerState::kArmed ? " (the graph starts when the condition is met)" : "");
        }
        FollowWindow(app, graph); // every view: the statistics use the window in Text / Gauge too
        SyncWithLog(app, tab, graph);
        // The controls take at most 40 % of the window: in a narrow dock the plot stays visible.
        ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(ImGui::GetContentRegionAvail().x * 0.4f, FLT_MAX));
        if (ImGui::BeginChild("##side", ImVec2(280.0f * ui_scale, 0.0f), ImGuiChildFlags_ResizeX | ImGuiChildFlags_Borders))
        {
            ImGui::SetNextItemWidth(-FLT_MIN);
            // Only signals actually seen on the bus / in the loaded log are offered.
            const SignalEntry* hit = SignalSearchInput(graph.finder, app.setup, "Search signals...", graph.search, false, &app.signal_seen);
            if (ImGui::BeginChild("##tree", ImVec2(0.0f, ImGui::GetContentRegionAvail().y * 0.45f),
                                  ImGuiChildFlags_ResizeY | ImGuiChildFlags_Borders))
            {
                if (graph.search.empty())
                {
                    DrawSignalTree(app, graph);
                }
                else if (const SignalEntry* entry = SignalSearchList(graph.finder))
                {
                    hit = entry;
                }
            }
            ImGui::EndChild();
            if (hit != nullptr)
            {
                AddSearchHit(graph, app.setup, *hit);
            }
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Downsample:");
            ImGui::SameLine(110.0f * ui_scale);
            ImGui::SetNextItemWidth(80.0f * ui_scale);
            if (ImGui::InputInt("##downsample", &graph.downsample))
            {
                graph.downsample = std::max(1, graph.downsample);
            }
            ImGui::SetItemTooltip("Keep every Nth sample before drawing");
            ImGui::TextUnformatted("Cursors:");
            ImGui::SameLine(110.0f * ui_scale);
            if (ImGui::Checkbox("##cursors", &graph.cursor_on) && graph.cursor_on)
            {
                graph.cursor_a = graph.x_min + (graph.x_max - graph.x_min) / 3.0;
                graph.cursor_b = graph.x_min + (graph.x_max - graph.x_min) * 2.0 / 3.0;
            }
            ImGui::SetItemTooltip("Cursors A and B: drag them, or press a / b over the time series plot.\n"
                                  "XY shows each curve's point at the cursor times.");
            ImGui::TextUnformatted("Y cursors:");
            ImGui::SameLine(110.0f * ui_scale);
            if (ImGui::Checkbox("##cursors_y", &graph.cursor_y_on) && graph.cursor_y_on)
            {
                graph.place_cursor_y = true; // at 1/3 and 2/3 of the first plot's Y1 range, known while plotting
            }
            ImGui::SetItemTooltip("Horizontal cursors Y1 and Y2 on the first plot's left axis: drag them to read a level\n"
                                  "and the difference between two levels.");
            ImGui::TextUnformatted("Statistics:");
            ImGui::SameLine(110.0f * ui_scale);
            ImGui::Checkbox("##statistics", &graph.statistics);
            ImGui::SetItemTooltip("Min / max / mean / median / std dev per signal:\nbetween cursors A and B when they are on, else of the visible window.");
            ImGui::TextUnformatted("Dots:");
            ImGui::SameLine(110.0f * ui_scale);
            ImGui::Checkbox("##dots", &graph.dots);
            ImGui::SetItemTooltip("Mark every sample on the curves");
            const float button_h = ImGui::GetFrameHeightWithSpacing() * 2.0f; // CSV + PNG export
            if (ImGui::BeginChild("##list", ImVec2(0.0f, -button_h)))
            {
                // After the tree: a checkbox there may have added or removed a signal this frame.
                DrawSignalList(graph, GraphSlots(graph));
            }
            ImGui::EndChild();
            if (ImGui::Button("Export plot to *.csv", ImVec2(-FLT_MIN, 0.0f)))
            {
                FileDialogOpen(graph.export_dialog, FileDialogMode::kSave, "Export plot", "graph.csv", {{"CSV files", "*.csv"}});
            }
            if (ImGui::Button("Export to PNG...", ImVec2(-FLT_MIN, 0.0f)))
            {
                graph.png_dialog = true;
            }
            DrawPngDialog(graph);
            for (const auto& path : FileDialogDraw(graph.export_dialog))
            {
                if (path.ends_with(".png"))
                {
                    graph.png_path = graph.png_last = path; // drawn off screen at the end of this window, rendered by main.cpp
                }
                else
                {
                    ExportCsv(graph, path);
                }
            }
        }
        ImGui::EndChild();
        ImGui::SameLine();
        if (ImGui::BeginChild("##view"))
        {
            graph.view_w = ImGui::GetWindowSize().x;
            graph.view_h = ImGui::GetWindowSize().y;
            // The list may have removed a signal this frame; the slots must match again.
            const std::vector<int>& now_slots = GraphSlots(graph);
            switch (graph.view)
            {
            case GraphView::kTimeSeries:
                DrawPlots(app, graph, now_slots);
                break;
            case GraphView::kXy:
                DrawXy(app, graph);
                break;
            case GraphView::kText:
                DrawGrid(graph, DrawTextCard);
                break;
            case GraphView::kGauge:
                DrawGrid(graph, DrawGauge);
                break;
            }
            if (!graph.png_path.empty())
            {
                DrawPngExport(app, graph);
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

// Ctrl+P: centred "Find signal" popup; Enter / double-click adds the hit to the tab's default graph.
void DrawFindSignal(App& app, const WorkspaceTab& tab, GraphState& graph)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(520.0f * ui_scale, 380.0f * ui_scale), ImGuiCond_Appearing);
    if (!ImGui::BeginPopup("Find signal"))
    {
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) // one Esc closes, even from inside the search field
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::TextUnformatted("Find signal");
    ImGui::SetNextItemWidth(-FLT_MIN);
    const SignalEntry* hit = SignalSearchInput(graph.palette, app.setup, "Message.Signal...", graph.palette_query,
                                                 ImGui::IsWindowAppearing(), &app.signal_seen);
    if (ImGui::BeginChild("##hits", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders))
    {
        if (const SignalEntry* entry = SignalSearchList(graph.palette))
        {
            hit = entry;
        }
    }
    ImGui::EndChild();
    if (hit != nullptr)
    {
        AddSearchHit(graph, app.setup, *hit);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    if (hit != nullptr)
    {
        ImGui::SetWindowFocus(WorkspaceWindowName(tab, "Graph").c_str());
    }
}

// A <signal> of a saved graph back to a GraphSignal of the current setup; false when it is gone.
bool LoadSignal(const Setup& setup, const std::deque<Iface>& ifaces, pugi::xml_node element, GraphSignal& out)
{
    const std::string_view kind = element.attribute("kind").as_string();
    if (kind == "busload")
    {
        const std::string_view driver = element.attribute("driver").as_string();
        const std::string_view iface = element.attribute("iface").as_string();
        const int index = IfacesFind(ifaces, driver, iface);
        for (const auto& net : setup.networks)
        {
            for (const auto& setup_interface : net.interfaces)
            {
                if (index >= 0 && setup_interface.name == iface && setup_interface.driver == driver)
                {
                    out = MakeBusLoadSignal(index, setup_interface);
                    return true;
                }
            }
        }
        return false;
    }
    const std::string_view parent = element.attribute("message").as_string();
    const std::string_view name = element.attribute("name").as_string();
    for (const auto& net : setup.networks)
    {
        if (net.name != element.attribute("network").as_string())
        {
            continue;
        }
        for (const auto& db : net.can_dbs)
        {
            for (const auto& [raw_id, msg] : db->messages)
            {
                const CanDbSignal* sig = kind == "can" && msg.name == parent ? CanDbFindSignal(msg, name) : nullptr;
                if (sig != nullptr)
                {
                    out = MakeCanSignal(net, raw_id, msg, *sig);
                    return true;
                }
            }
        }
        for (const auto& db : net.lin_dbs)
        {
            for (const auto& [id, frame] : db->frames)
            {
                if (kind != "lin" || frame.name != parent)
                {
                    continue;
                }
                const auto sig = std::find_if(frame.signals.begin(), frame.signals.end(), [&](const LinSignal& signal) { return signal.name == name; });
                if (sig != frame.signals.end())
                {
                    out = MakeLinSignal(net, id, frame, *sig);
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace

std::pair<int, int> GraphPngSize(const GraphPngOptions& graph_png_options, float screen_w, float screen_h)
{
    const int last = static_cast<int>(std::size(kPngSizes)) - 1;
    const int i = std::clamp(graph_png_options.size, 0, last);
    if (i == 0)
    {
        return {std::clamp(static_cast<int>(screen_w), 64, kPngMaxSide), std::clamp(static_cast<int>(screen_h), 64, kPngMaxSide)};
    }
    if (i == last)
    {
        return {std::clamp(graph_png_options.width, 64, kPngMaxSide), std::clamp(graph_png_options.height, 64, kPngMaxSide)};
    }
    return {kPngSizes[i].w, kPngSizes[i].h};
}

float GraphPngScale(const GraphPngOptions& graph_png_options, int height)
{
    const int i = std::clamp(graph_png_options.scale, 0, static_cast<int>(std::size(kPngScales)) - 1);
    return i == 0 ? std::clamp(static_cast<float>(height) / 900.0f, 1.0f, 4.0f) : kPngScaleValues[i];
}

double GraphValueAt(std::span<const double> times, std::span<const double> values, double time)
{
    const auto it = std::upper_bound(times.begin(), times.end(), time);
    return it == times.begin() ? std::numeric_limits<double>::quiet_NaN() : values[static_cast<std::size_t>(it - times.begin() - 1)];
}

const std::array<double, 3>& GraphCursorValues(GraphSignal& signal, double time_a, double time_b)
{
    const std::array<double, 4> key{time_a, time_b, static_cast<double>(signal.t.size()), signal.t.empty() ? 0.0 : signal.t.back()};
    if (key != signal.cursor_key)
    {
        const double value_a = GraphValueAt(signal.t, signal.v, time_a);
        const double value_b = GraphValueAt(signal.t, signal.v, time_b);
        signal.at_cursor = {value_a, value_b, value_b - value_a};
        signal.cursor_key = key;
    }
    return signal.at_cursor;
}

std::string GraphDeltaTText(double time_a, double time_b)
{
    const double dt = time_b - time_a;
    return std::format("\u0394t = {:.6g} ms  (1/\u0394t = {} Hz)", dt * 1e3,
                       dt == 0.0 ? std::string("-") : std::format("{:.6g}", 1.0 / std::abs(dt)));
}

std::string GraphFormatValue(const GraphSignal& signal, double value)
{
    if (std::isnan(value))
    {
        return "-";
    }
    return signal.kind == GraphSignalKind::kCan && signal.can_sig != nullptr ? CanSignalFormat(*signal.can_sig, value) : std::format("{:.6g}", value);
}

void GraphSaveXml(std::span<const GraphState> graphs, const std::deque<Iface>& ifaces, pugi::xml_node tab)
{
    for (const GraphState& graph : graphs)
    {
        if (!graph.open)
        {
            continue;
        }
        pugi::xml_node el = tab.append_child("graph");
        el.append_attribute("id") = graph.id;
        el.append_attribute("standalone") = graph.standalone;
        el.append_attribute("view") = kViewKeys[static_cast<int>(graph.view)];
        el.append_attribute("duration") = graph.duration;
        el.append_attribute("columns") = graph.columns;
        el.append_attribute("x-signal") = graph.x_signal;
        el.append_attribute("downsample") = graph.downsample;
        el.append_attribute("cursors") = graph.cursor_on;
        el.append_attribute("cursor-a") = graph.cursor_a; // seconds since the measurement's first frame
        el.append_attribute("cursor-b") = graph.cursor_b;
        el.append_attribute("statistics") = graph.statistics;
        el.append_attribute("dots") = graph.dots;
        el.append_attribute("cursors-y") = graph.cursor_y_on;
        el.append_attribute("cursor-y1") = graph.cursor_y1;
        el.append_attribute("cursor-y2") = graph.cursor_y2;
        for (const GraphSignal& signal : graph.signals)
        {
            pugi::xml_node element = el.append_child("signal");
            element.append_attribute("kind") = kKindKeys[static_cast<int>(signal.kind)];
            if (signal.kind == GraphSignalKind::kBusLoad)
            {
                const bool known = signal.iface >= 0 && static_cast<std::size_t>(signal.iface) < ifaces.size();
                const Iface* iface = known ? &ifaces[static_cast<std::size_t>(signal.iface)] : nullptr;
                element.append_attribute("driver") = iface != nullptr && iface->ops != nullptr ? iface->ops->name : "";
                element.append_attribute("iface") = iface != nullptr ? iface->info.name.c_str() : "";
            }
            else
            {
                element.append_attribute("network") = signal.network.c_str();
                element.append_attribute("message") = signal.parent.c_str();
                element.append_attribute("name") = signal.name.c_str();
            }
            element.append_attribute("color") = std::format("0x{:08X}", signal.color).c_str();
            element.append_attribute("axis") = signal.axis;
            element.append_attribute("hidden") = signal.hidden;
        }
    }
}

void GraphLoadXml(std::vector<GraphState>& graphs, const Setup& setup, const std::deque<Iface>& ifaces,
                    pugi::xml_node tab)
{
    constexpr int kDurationCount = static_cast<int>(std::size(kDurationNames));
    for (const pugi::xml_node el : tab.children("graph"))
    {
        GraphState& graph = graphs.emplace_back();
        graph.id = el.attribute("id").as_uint();
        graph.standalone = el.attribute("standalone").as_bool();
        const std::string_view view = el.attribute("view").as_string();
        const auto* view_key = std::find(std::begin(kViewKeys), std::end(kViewKeys), view);
        graph.view = view_key == std::end(kViewKeys) ? GraphView::kTimeSeries : static_cast<GraphView>(view_key - std::begin(kViewKeys));
        graph.duration = std::clamp(el.attribute("duration").as_int(1), 0, kDurationCount - 1);
        graph.columns = std::clamp(el.attribute("columns").as_int(2), 1, 4);
        graph.downsample = std::max(1, el.attribute("downsample").as_int(1));
        graph.cursor_on = el.attribute("cursors").as_bool();
        graph.cursor_a = el.attribute("cursor-a").as_double();
        graph.cursor_b = el.attribute("cursor-b").as_double();
        graph.statistics = el.attribute("statistics").as_bool();
        graph.dots = el.attribute("dots").as_bool(true);
        graph.cursor_y_on = el.attribute("cursors-y").as_bool();
        graph.cursor_y1 = el.attribute("cursor-y1").as_double();
        graph.cursor_y2 = el.attribute("cursor-y2").as_double();
        int x_signal = el.attribute("x-signal").as_int();
        int index = 0;
        for (const pugi::xml_node element : el.children("signal"))
        {
            GraphSignal signal;
            if (!LoadSignal(setup, ifaces, element, signal))
            {
                LogWarning(std::format("Graph: signal {} {}.{} not in the setup, dropped", element.attribute("kind").as_string(),
                                        element.attribute("message").as_string(element.attribute("iface").as_string()),
                                        element.attribute("name").as_string()));
                x_signal -= index < x_signal ? 1 : 0;
                ++index;
                continue;
            }
            signal.color = element.attribute("color").as_uint(0xFFFFFFFF);
            signal.axis = std::clamp(element.attribute("axis").as_int(-1), -1, 4 * kGraphAxesPerPlot - 1);
            signal.hidden = element.attribute("hidden").as_bool();
            graph.signals.push_back(std::move(signal));
            ++index;
        }
        graph.x_signal = std::clamp(x_signal, 0, std::max(0, static_cast<int>(graph.signals.size()) - 1));
    }
}

std::vector<int> GraphAssignSlots(std::span<const GraphSignal> signals)
{
    // Per slot: unit and range of its first signal, and whether automatic signals may join it.
    struct Slot
    {
        std::string_view unit;
        double span = 0.0; // max - min, 0 = unknown (fits any)
        bool automatic = false;
        bool used = false;
    };
    std::vector<Slot> slot_info(4 * kGraphAxesPerPlot);
    const auto span_of = [](const GraphSignal& signal) { return signal.max > signal.min ? signal.max - signal.min : 0.0; };
    // |log10| of the range ratio, 0 when either range is unknown.
    const auto distance = [](double span_a, double span_b) { return span_a > 0.0 && span_b > 0.0 ? std::abs(std::log10(span_a / span_b)) : 0.0; };
    std::vector<int> slots(signals.size(), -1);
    for (std::size_t i = 0; i < signals.size(); ++i)
    {
        if (const auto axis = static_cast<std::size_t>(signals[i].axis); signals[i].axis >= 0 && axis < slot_info.size()
                                                                          && !slot_info[axis].used)
        {
            slot_info[axis] = {signals[i].unit, span_of(signals[i]), false, true};
        }
        slots[i] = signals[i].axis;
    }
    for (std::size_t i = 0; i < signals.size(); ++i)
    {
        if (slots[i] >= 0)
        {
            continue;
        }
        const double span = span_of(signals[i]);
        int best = -1;
        for (int k = 0; k < kGraphAxesPerPlot && best < 0; ++k) // same unit, range within 10x
        {
            const Slot& slot = slot_info[static_cast<std::size_t>(k)];
            best = slot.automatic && slot.unit == signals[i].unit && distance(slot.span, span) <= 1.0 ? k : -1;
        }
        for (int k = 0; k < kGraphAxesPerPlot && best < 0; ++k) // next free axis
        {
            if (!slot_info[static_cast<std::size_t>(k)].used)
            {
                best = k;
                slot_info[static_cast<std::size_t>(k)] = {signals[i].unit, span, true, true};
            }
        }
        if (best < 0) // Y1..Y3 all taken: nearest range
        {
            best = 0;
            for (int k = 1; k < kGraphAxesPerPlot; ++k)
            {
                if (distance(slot_info[static_cast<std::size_t>(k)].span, span) < distance(slot_info[static_cast<std::size_t>(best)].span, span))
                {
                    best = k;
                }
            }
        }
        slots[i] = best;
    }
    return slots;
}

void GraphDecimate(std::span<const double> times, std::span<const double> values, double x_min, double x_max, int buckets,
                    std::vector<double>& out_t, std::vector<double>& out_v)
{
    out_t.clear();
    out_v.clear();
    auto low = std::lower_bound(times.begin(), times.end(), x_min);
    auto high = std::upper_bound(low, times.end(), x_max);
    low = low == times.begin() ? low : low - 1; // one neighbour each side so the line reaches the edges
    high = high == times.end() ? high : high + 1;
    const auto begin_index = static_cast<std::size_t>(low - times.begin());
    const auto end_index = static_cast<std::size_t>(high - times.begin());
    buckets = std::max(buckets, 1);
    if (end_index - begin_index <= 2 * static_cast<std::size_t>(buckets))
    {
        out_t.assign(times.begin() + static_cast<std::ptrdiff_t>(begin_index), times.begin() + static_cast<std::ptrdiff_t>(end_index));
        out_v.assign(values.begin() + static_cast<std::ptrdiff_t>(begin_index), values.begin() + static_cast<std::ptrdiff_t>(end_index));
        return;
    }
    const double bucket_width = (x_max - x_min) / buckets;
    const auto bucket = [&](double x) { return std::clamp(static_cast<long>(std::floor((x - x_min) / bucket_width)), -1L, static_cast<long>(buckets)); };
    for (std::size_t i = begin_index; i < end_index;)
    {
        const long bucket_index = bucket(times[i]);
        std::size_t min_index = i;
        std::size_t max_index = i;
        std::size_t j = i + 1;
        for (; j < end_index && bucket(times[j]) == bucket_index; ++j)
        {
            min_index = values[j] < values[min_index] ? j : min_index;
            max_index = values[j] > values[max_index] ? j : max_index;
        }
        for (std::size_t k : {std::min(min_index, max_index), std::max(min_index, max_index)})
        {
            out_t.push_back(times[k]);
            out_v.push_back(values[k]);
            if (min_index == max_index)
            {
                break;
            }
        }
        i = j;
    }
}

GraphLod GraphLodBuild(std::vector<double> times, std::vector<double> values, std::size_t top)
{
    GraphLod lod;
    lod.t.push_back(std::move(times));
    lod.v.push_back(std::move(values));
    while (lod.t.back().size() / kGraphLodFan >= top)
    {
        const std::vector<double>& prev_t = lod.t.back();
        const std::vector<double>& prev_v = lod.v.back();
        std::vector<double> next_t;
        std::vector<double> next_v;
        next_t.reserve(2 * (prev_t.size() / kGraphLodFan + 1));
        next_v.reserve(next_t.capacity());
        for (std::size_t i = 0; i < prev_t.size(); i += kGraphLodFan)
        {
            const std::size_t end = std::min(i + kGraphLodFan, prev_t.size());
            std::size_t min_index = i;
            std::size_t max_index = i;
            for (std::size_t j = i + 1; j < end; ++j)
            {
                min_index = prev_v[j] < prev_v[min_index] ? j : min_index;
                max_index = prev_v[j] > prev_v[max_index] ? j : max_index;
            }
            for (std::size_t k : {std::min(min_index, max_index), std::max(min_index, max_index)}) // always two: buckets = points / 2
            {
                next_t.push_back(prev_t[k]);
                next_v.push_back(prev_v[k]);
            }
        }
        lod.t.push_back(std::move(next_t));
        lod.v.push_back(std::move(next_v));
    }
    return lod;
}

std::size_t GraphLodLevel(const GraphLod& lod, double x_min, double x_max, int pixels)
{
    const std::size_t need = 4 * static_cast<std::size_t>(std::max(pixels, 1));
    for (std::size_t level = lod.t.size(); level-- > 1;)
    {
        const std::vector<double>& times = lod.t[level];
        const auto low = std::lower_bound(times.begin(), times.end(), x_min);
        const auto high = std::upper_bound(low, times.end(), x_max);
        if (static_cast<std::size_t>(high - low) / 2 >= need)
        {
            return level;
        }
    }
    return 0;
}

void GraphLodWindow(const GraphLod& lod, std::size_t level, double x_min, double x_max, std::vector<double>& out_t,
                      std::vector<double>& out_v)
{
    const std::vector<double>& times = lod.t[level];
    const std::vector<double>& values = lod.v[level];
    auto low = std::lower_bound(times.begin(), times.end(), x_min);
    auto high = std::upper_bound(low, times.end(), x_max);
    low = low == times.begin() ? low : low - 1; // one neighbour each side so the line reaches the edges
    high = high == times.end() ? high : high + 1;
    out_t.assign(low, high);
    out_v.assign(values.begin() + (low - times.begin()), values.begin() + (high - times.begin()));
}

void GraphXyPair(std::span<const double> x_t, std::span<const double> x_v, std::span<const double> y_t,
                   std::span<const double> y_v, double start_time, double end_time, std::vector<double>& out_x,
                   std::vector<double>& out_y)
{
    out_x.clear();
    out_y.clear();
    const auto low = std::lower_bound(y_t.begin(), y_t.end(), start_time);
    const auto high = std::upper_bound(low, y_t.end(), end_time);
    // Two-pointer merge: one binary search to the window start, then next_x only moves forward.
    auto next_x = low == high ? x_t.end() : std::upper_bound(x_t.begin(), x_t.end(), *low);
    for (auto it = low; it != high; ++it)
    {
        while (next_x != x_t.end() && *next_x <= *it) // xi = first X after this Y; the one before it holds
        {
            ++next_x;
        }
        if (next_x == x_t.begin())
        {
            continue;
        }
        out_x.push_back(x_v[static_cast<std::size_t>(next_x - x_t.begin() - 1)]);
        out_y.push_back(y_v[static_cast<std::size_t>(it - y_t.begin())]);
    }
}

namespace
{

// Decodes s over the whole file into a pyramid on its own thread: the frame cache's per-id index
// gives the message's frames, the mapping stays alive through the shared_ptr, and the DB entries
// are copied so a DBC reload meanwhile cannot pull them away. The job is dropped (stop + join)
// with the signal, so the loop checks the stop token.
std::shared_ptr<GraphLodJob> StartLodJob(const App& app, const GraphSignal& signal, int64_t start_ns)
{
    const FrameCache& cache = *app.trace_file;
    std::vector<uint32_t> list = FrameCacheMessageFrames(cache, app.setup, signal.can_msg);
    auto job = std::make_shared<GraphLodJob>();
    job->thread = std::jthread([job = job.get(), keep = app.trace_file, list = std::move(list), msg = *signal.can_msg, name = signal.name, start_ns,
                                wake = app.tasks.wake](const std::stop_token& stop)
    {
        const CanDbSignal* sig = CanDbFindSignal(msg, name);
        std::vector<double> times;
        std::vector<double> values;
        for (std::size_t k = 0; sig != nullptr && k < list.size(); ++k)
        {
            if ((k & 0xFFFF) == 0 && stop.stop_requested())
            {
                return;
            }
            const BusMessage message = FrameCacheFrame(*keep, list[k]);
            if (CanSignalPresent(msg, *sig, message))
            {
                times.push_back(static_cast<double>(message.ts_ns - start_ns) * 1e-9);
                values.push_back(CanSignalExtractPhysical(*sig, message));
            }
        }
        job->result = std::make_shared<const GraphLod>(GraphLodBuild(std::move(times), std::move(values)));
        job->done.store(true, std::memory_order_release);
        if (wake != nullptr)
        {
            wake(); // the main loop is event-driven: draw the finished signal now
        }
    });
    return job;
}

// File view (a loaded file in the trace): every CAN signal gets a pyramid of the whole file
// (StartLodJob) and shows nothing until it is built; then each window change copies the
// coarsest level still finer than a quarter pixel into s.t / s.v, which GraphDecimate reduces
// per pixel as in live mode. Redone when the window, the plot width, the signal set or the setup
// changes. ponytail: statistics and cursor values read that window, so zoomed out they are of
// the bucket extremes, exact once a level-0 window fits.
void GraphFileWindow(GraphState& graph, const App& app)
{
    if (app.trace_file == nullptr)
    {
        return;
    }
    const FrameCache& cache = *app.trace_file;
    if (graph.start_ns < 0)
    {
        graph.start_ns = cache.recs.front().ts_ns;
        graph.last_t = static_cast<double>(cache.recs.back().ts_ns - graph.start_ns) * 1e-9;
        graph.last_wall = WallSeconds();
        graph.follow = false; // open on the whole file
        graph.x_min = 0.0;
        graph.x_max = std::max(graph.last_t, 1e-3);
    }
    bool arrived = false;
    for (GraphSignal& s : graph.signals)
    {
        if (s.kind != GraphSignalKind::kCan || s.can_msg == nullptr)
        {
            continue; // ponytail: LIN and bus load are live-only for now
        }
        if (s.lod_file.lock() != app.trace_file || s.lod_generation != app.setup.generation)
        {
            s.lod_file = app.trace_file;
            s.lod_generation = app.setup.generation;
            s.lod.reset();
            s.lod_job = StartLodJob(app, s, graph.start_ns);
        }
        if (s.lod_job != nullptr && s.lod_job->done.load(std::memory_order_acquire))
        {
            s.lod = s.lod_job->result;
            s.lod_job.reset();
            const std::vector<double>& top = s.lod->v.back(); // holds the extremes of the whole file
            s.seen_min = top.empty() ? 0.0 : *std::ranges::min_element(top);
            s.seen_max = top.empty() ? 0.0 : *std::ranges::max_element(top);
            arrived = true;
        }
    }
    const std::array<double, 5> key{graph.x_min, graph.x_max, static_cast<double>(graph.signals.size()),
                                    static_cast<double>(app.setup.generation), static_cast<double>(graph.plot_px)};
    if (key == graph.file_key && !arrived)
    {
        return;
    }
    graph.file_key = key;
    for (GraphSignal& signal : graph.signals)
    {
        signal.t.clear();
        signal.v.clear();
        signal.dec_key = {}; // new samples: a window of the same width can have the same count as the old one
        if (signal.lod != nullptr)
        {
            GraphLodWindow(*signal.lod, GraphLodLevel(*signal.lod, graph.x_min, graph.x_max, graph.plot_px), graph.x_min, graph.x_max, signal.t, signal.v);
        }
    }
}

} // namespace

namespace
{

void IngestFrames(GraphState& graph, const App& app)
{
    const Trace& tr = app.trace;
    if (graph.trace_clears != tr.clears)
    {
        graph.trace_clears = tr.clears;
        ClearSamples(graph);
    }
    if (graph.setup_generation != app.setup.generation)
    {
        graph.setup_generation = app.setup.generation;
        ResolveSignals(graph, app.setup);
    }
    if (!tr.file.empty())
    {
        GraphFileWindow(graph, app);
        graph.next_index = tr.end;
        return;
    }
    if (graph.signals.empty())
    {
        graph.next_index = tr.end;
        return;
    }
    if (ConditionalLoggingState(app.conditional_logging) == TriggerState::kArmed)
    {
        // The graph starts with the trigger: frames that arrive while armed are skipped.
        // ponytail: per app frame (condition_met after the newest frame), not per sample.
        graph.next_index = tr.end;
        return;
    }
    // A signal just added for a Value Search hit or "Add to Graph" takes the history the trace still
    // holds, so a hit in the past is on its curve. ponytail: with a time base already set, history
    // before it lands at negative t; the other signals keep their samples (nothing re-read for them).
    const uint64_t live_from = std::max(graph.next_index, tr.begin);
    const bool backfill = std::ranges::any_of(graph.signals, [](const GraphSignal& s) { return s.backfill; });
    const uint64_t first = backfill ? tr.begin : live_from;
    if (graph.start_ns < 0 && first < tr.end)
    {
        // t0 = earliest frame of the first batch, so no sample lands at a negative time.
        graph.start_ns = TraceAt(tr, first).ts_ns;
        for (uint64_t i = first + 1; i < tr.end; ++i)
        {
            graph.start_ns = std::min(graph.start_ns, TraceAt(tr, i).ts_ns);
        }
    }
    for (uint64_t i = first; i < tr.end; ++i)
    {
        const BusMessage& message = TraceAt(tr, i);
        const double time = static_cast<double>(message.ts_ns - graph.start_ns) * 1e-9;
        // Resolved in the DBC/LDF of m.iface's network, so a signal only takes its own
        // network's frames (interfaces in no network search every network).
        const CanDbMessage* can_db = SetupFindCanMessage(app.setup, message);
        const LinFrame* lin_frame = SetupFindLinFrame(app.setup, message);
        const int net = SetupNetworkOf(app.setup, message.iface);
        const auto in_network = [&](const GraphSignal& s)
        { return net < 0 || app.setup.networks[static_cast<std::size_t>(net)].name == s.network; };
        graph.last_t = std::max(graph.last_t, time);
        for (auto& signal : graph.signals)
        {
            if (i < live_from && !signal.backfill)
            {
                continue;
            }
            switch (signal.kind)
            {
            case GraphSignalKind::kCan:
                if (can_db != nullptr && can_db == signal.can_msg && CanSignalPresent(*signal.can_msg, *signal.can_sig, message))
                {
                    PushSample(signal, time, CanSignalExtractPhysical(*signal.can_sig, message));
                }
                break;
            case GraphSignalKind::kLin:
                if (lin_frame != nullptr && lin_frame->id == signal.lin_id && in_network(signal))
                {
                    const LinSignal* sig = LinFrameFindSignal(*lin_frame, signal.name);
                    if (sig != nullptr)
                    {
                        PushSample(signal, time, LinSignalExtractPhysical(*sig, {message.data.data(), message.len}));
                    }
                }
                break;
            case GraphSignalKind::kBusLoad:
                if (message.iface == signal.iface)
                {
                    const uint32_t bits = BusFrameBits(message);
                    signal.load_window.emplace_back(time, bits);
                    signal.load_bits += bits;
                    SampleBusLoad(signal, time);
                }
                break;
            }
        }
    }
    if (first < tr.end)
    {
        graph.last_wall = WallSeconds();
    }
    graph.next_index = tr.end;
    for (auto& s : graph.signals)
    {
        s.backfill = false;
    }
    // A quiet bus gets no frames of its own: age the bus-load windows so the curve falls to 0.
    if (app.measuring && graph.start_ns >= 0)
    {
        const double now = GraphNow(graph, true);
        for (auto& signal : graph.signals)
        {
            if (signal.kind == GraphSignalKind::kBusLoad)
            {
                SampleBusLoad(signal, now);
            }
        }
    }
}

} // namespace

void GraphIngest(GraphState& graph, const App& app)
{
    graph.fit_y = std::max(0, graph.fit_y - 1);
    IngestFrames(graph, app);
    if (graph.show_t0_ns >= 0 && graph.start_ns >= 0) // a Value Search hit plotted into a New Graph
    {
        CentreOn(graph, std::exchange(graph.show_t0_ns, -1), graph.show_t1_ns);
    }
}

namespace
{

// "+" after the last tab of the dock node that holds the docked "Graph": returns that node's id
// when clicked. Drawn into the node's host window, which owns the tab bar.
ImGuiID GraphTabAddButton(const App& app, const WorkspaceTab& tab)
{
    const ImGuiWindow* graph = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Graph").c_str());
    const ImGuiDockNode* node = graph != nullptr ? graph->DockNode : nullptr;
    if (node == nullptr || node->TabBar == nullptr || node->TabBar->Tabs.empty() || node->HostWindow == nullptr
        || !node->HostWindow->WasActive)
    {
        return 0;
    }
    const ImGuiTabBar& bar = *node->TabBar;
    const ImGuiTabItem& last = bar.Tabs.back();
    const ImVec2 pos(bar.BarRect.Min.x + last.Offset + last.Width - bar.ScrollingAnim, bar.BarRect.Min.y);
    ImGui::Begin(node->HostWindow->Name);
    ImGui::PushClipRect(bar.BarRect.Min, bar.BarRect.Max, false);
    ImGui::SetCursorScreenPos(pos);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    const bool clicked = ImGui::Button("+##graph_add", ImVec2(bar.BarRect.GetHeight(), bar.BarRect.GetHeight()));
    ImGui::PopStyleColor();
    ImGui::SetItemTooltip("New graph  %s", CommandShortcut(app.menu, Command::kNewGraphView));
    ImGui::PopClipRect();
    ImGui::End();
    return clicked ? node->ID : 0;
}

} // namespace

void DrawGraphWindows(App& app, WorkspaceTab* current)
{
    const bool view = MenuTake(app.menu, Command::kNewGraphView);
    const bool widget = MenuTake(app.menu, Command::kNewGraphWidget);
    const bool standalone = MenuTake(app.menu, Command::kStandaloneGraph);
    const ImGuiID dock_into = current != nullptr ? GraphTabAddButton(app, *current) : 0;
    if (current != nullptr && (view || widget || standalone || dock_into != 0))
    {
        GraphState& graph = GraphNew(*current);
        graph.standalone = standalone;
        graph.dock_into = dock_into;
    }
    // Replay clears the file view when it appends frames (TraceAppend). Restore it when the
    // replay ends so graph signals and value search can use the LOD pyramid without having to
    // replay the file again. Only then: a Clear, or a measurement's frames, must stay.
    const bool any_running = std::ranges::any_of(app.replays, [](const auto& entry) { return entry.second.running.load(); });
    if (app.replay_was_running && !any_running && app.trace.file.empty() && app.trace_file != nullptr && !app.measuring)
    {
        TraceOpenFile(app.trace, app.trace_file->recs, app.trace_file->overflow);
    }
    app.replay_was_running = any_running;
    for (auto& tab : app.workspace.tabs)
    {
        if (std::none_of(tab.graphs.begin(), tab.graphs.end(), [](const GraphState& g) { return g.id == 0; }))
        {
            tab.graphs.emplace(tab.graphs.begin()); // the docked default "Graph"
        }
        for (auto& graph : tab.graphs)
        {
            GraphIngest(graph, app);
        }
    }
    const bool find = MenuTake(app.menu, Command::kFindSignal);
    if (current == nullptr)
    {
        return;
    }
    for (auto& g : current->graphs)
    {
        DrawGraph(app, *current, g);
    }
    GraphState& main = *std::find_if(current->graphs.begin(), current->graphs.end(), [](const GraphState& g) { return g.id == 0; });
    if (find)
    {
        main.palette_query.clear();
        ImGui::OpenPopup("Find signal");
    }
    DrawFindSignal(app, *current, main);
    std::erase_if(current->graphs, [](const GraphState& graph) { return !graph.open; });
}

GraphState& GraphNew(WorkspaceTab& tab)
{
    unsigned id = 1;
    for (const auto& g : tab.graphs)
    {
        id = std::max(id, g.id + 1);
    }
    GraphState& graph = tab.graphs.emplace_back();
    graph.id = id;
    return graph;
}

void GraphAddSignal(GraphState& graph, const Setup& setup, const SignalEntry& entry)
{
    AddSearchHit(graph, setup, entry);
}

void GraphShowRange(GraphState& graph, const Setup& setup, const SignalEntry& entry, int64_t t0_ns, int64_t t1_ns)
{
    AddSearchHit(graph, setup, entry);
    if (graph.start_ns < 0)
    {
        graph.show_t0_ns = t0_ns; // no time base yet (a new graph): DrawGraph centres once it has one
        graph.show_t1_ns = t1_ns;
        return;
    }
    graph.show_t0_ns = -1;
    CentreOn(graph, t0_ns, t1_ns);
}

void GraphExportCsv(const GraphState& graph, const std::string& path)
{
    ExportCsv(graph, path);
}
