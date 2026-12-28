/*
  Copyright (c) 2026 Schildkroet

  This file is part of Kraken Explorer.

  Kraken Explorer is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 2 of the License, or
  (at your option) any later version.

  Kraken Explorer is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with Kraken Explorer.  If not, see <http://www.gnu.org/licenses/>.
*/


#include "ui/value_search.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <cfloat>
#include <format>
#include <limits>

#include <imgui.h>
#include <imgui_internal.h> // dock builder, window settings lookup
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "core/text.h"
#include "db/model/can_db.h"
#include "ui/icons.h"
#include "ui/workspace_tabs.h"

namespace
{

double ParseBound(const std::string& text, double open)
{
    double value = 0.0;
    return ParseNumber(Trim(text), value) ? value : open;
}

// Shows trace index `index` in this tab's Trace window, in whatever Monitor mode it has.
void LogGoto(App& app, const WorkspaceTab& tab, uint64_t index)
{
    TraceWindowSelectFrame(app.trace_windows[tab.uid], app.trace, index, 3); // a few rows of context above
}

} // namespace

void ValueSearchHitClicked(App& app, ValueSearch& value_search, WorkspaceTab& tab, int hit)
{
    value_search.selected = hit;
    const ValueHit& value_hit = value_search.hits[static_cast<std::size_t>(hit)];
    // Log on the frame, and the graph that plots the signal centres on the sample (cursors on it, Y
    // fitted). A signal no graph plots goes into the tab's first graph (a new one when it has none)
    // with the trace's history, so the clicked value is always on screen.
    LogGoto(app, tab, value_hit.index);
    if (value_search.raw || !value_search.signal)
    {
        return;
    }
    const auto has = std::ranges::find_if(tab.graphs, [&](const GraphState& g)
                                          { return GraphHasSignal(g, app.setup, *value_search.signal); });
    GraphState& graph = has != tab.graphs.end() ? *has : tab.graphs.empty() ? GraphNew(tab) : tab.graphs.front();
    GraphShowRange(graph, app.setup, *value_search.signal, value_hit.ts_ns, value_hit.ts_ns);
}

namespace
{

// Folds one sample into the result: the seen range, and a hit when the value is in range.
struct Fold
{
    double lo;
    double hi;
    std::size_t max_hits;
    ValueResult& r;
};

void FoldValue(Fold& fold, uint64_t index, const BusMessage& message, double v)
{
    ValueResult& result = fold.r;
    if (result.samples++ == 0)
    {
        result.seen_min = result.seen_max = v;
    }
    result.seen_min = std::min(result.seen_min, v);
    result.seen_max = std::max(result.seen_max, v);
    if (v < fold.lo || v > fold.hi)
    {
        return;
    }
    if (result.hits.size() == fold.max_hits)
    {
        result.truncated = true;
        return;
    }
    result.hits.push_back({.index = index, .ts_ns = message.ts_ns, .value = v});
}

std::string StatusOf(const ValueResult& result)
{
    std::string count;
    AppendGrouped(count, result.hits.size());
    return std::format("{} hits{}", count, result.truncated ? std::format(" (first {})", kValueSearchMaxHits) : "");
}

} // namespace

ValueResult ValueSearchScan(const FrameCache& cache, std::span<const uint32_t> list, const CanDbMessage& msg, const CanDbSignal& sig,
                              double low, double high, std::size_t max_hits, std::stop_token stop, std::atomic<uint64_t>* progress)
{
    ValueResult result;
    Fold fold{.lo = low, .hi = high, .max_hits = max_hits, .r = result};
    for (std::size_t k = 0; k < list.size(); ++k)
    {
        if (k % 65536 == 0 && k > 0)
        {
            if (stop.stop_requested())
            {
                return result;
            }
            if (progress != nullptr)
            {
                progress->store(k);
            }
        }
        const BusMessage message = FrameCacheFrame(cache, list[k]);
        if (CanSignalPresent(msg, sig, message))
        {
            FoldValue(fold, list[k], message, CanSignalExtractPhysical(sig, message));
        }
    }
    if (progress != nullptr)
    {
        progress->store(list.size());
    }
    return result;
}

ValueResult ValueSearchRun(const App& app, const CanDbMessage& msg, const CanDbSignal& sig, double low, double high,
                             std::size_t max_hits)
{
    const Trace& t = app.trace;
    if (!t.file.empty() && app.trace_file != nullptr)
    {
        ValueResult result = ValueSearchScan(*app.trace_file, FrameCacheMessageFrames(*app.trace_file, app.setup, &msg), msg, sig,
                                          low, high, max_hits);
        for (ValueHit& value_hit : result.hits)
        {
            value_hit.index += t.begin; // trace index, as the live path reports
        }
        return result;
    }
    ValueResult result;
    Fold fold{.lo = low, .hi = high, .max_hits = max_hits, .r = result};
    for (uint64_t i = t.begin; i < t.end; ++i)
    {
        const BusMessage message = TraceAt(t, i);
        if (message.type == BusType::kCan && SetupFindCanMessage(app.setup, message) == &msg && CanSignalPresent(msg, sig, message))
        {
            FoldValue(fold, i, message, CanSignalExtractPhysical(sig, message));
        }
    }
    return result;
}

std::optional<RawPattern> RawPatternParse(std::string_view id_text, std::string_view data_text)
{
    RawPattern raw_pattern;
    if (const std::string_view id = Trim(id_text); !id.empty())
    {
        uint32_t parsed_id = 0;
        if (!ParseNumber(id.starts_with("0x") || id.starts_with("0X") ? id.substr(2) : id, parsed_id, 16))
        {
            return std::nullopt;
        }
        raw_pattern.id = parsed_id;
    }
    // Hex pairs, spaces optional: "01 ?? FF", "01??FF"; ?? / XX / .. match any byte.
    std::string compact;
    for (const char character : data_text)
    {
        if (character != ' ' && character != '\t')
        {
            compact += character;
        }
    }
    if (compact.size() % 2 != 0 || compact.size() / 2 > kBusMaxDataBytes)
    {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < compact.size(); i += 2)
    {
        const std::string_view pair(compact.data() + i, 2);
        if (pair == "??" || pair == "xx" || pair == "XX" || pair == "..")
        {
            raw_pattern.bytes.push_back(std::nullopt);
            continue;
        }
        uint8_t byte = 0;
        if (!ParseNumber(pair, byte, 16))
        {
            return std::nullopt;
        }
        raw_pattern.bytes.push_back(byte);
    }
    return raw_pattern;
}

bool RawPatternMatches(const RawPattern& raw_pattern, const BusMessage& message) noexcept
{
    if (raw_pattern.id && CanId(message) != *raw_pattern.id)
    {
        return false;
    }
    for (std::size_t i = 0; i < raw_pattern.bytes.size(); ++i)
    {
        if (raw_pattern.bytes[i] && (i >= message.len || message.data[i] != *raw_pattern.bytes[i]))
        {
            return false;
        }
    }
    return true;
}

ValueResult RawSearchScan(const FrameCache& cache, std::span<const uint32_t> list, bool all, const RawPattern& pattern,
                            std::size_t max_hits, std::stop_token stop, std::atomic<uint64_t>* progress)
{
    ValueResult result;
    const std::size_t frame_count = all ? cache.recs.size() : list.size();
    for (std::size_t k = 0; k < frame_count; ++k)
    {
        if (k % 65536 == 0 && k > 0)
        {
            if (stop.stop_requested())
            {
                return result;
            }
            if (progress != nullptr)
            {
                progress->store(k);
            }
        }
        const uint32_t i = all ? static_cast<uint32_t>(k) : list[k];
        const BusMessage message = FrameCacheFrame(cache, i);
        ++result.samples;
        if (!RawPatternMatches(pattern, message))
        {
            continue;
        }
        if (result.hits.size() == max_hits)
        {
            result.truncated = true;
            break;
        }
        result.hits.push_back({.index = i, .ts_ns = message.ts_ns, .value = 0.0});
    }
    if (progress != nullptr)
    {
        progress->store(frame_count);
    }
    return result;
}

namespace
{

// File view: the frames to look at for a raw pattern: the id's rows (every channel), or everything.
std::vector<uint32_t> RawCandidates(const FrameCache& cache, const RawPattern& raw_pattern)
{
    std::vector<uint32_t> out;
    if (!raw_pattern.id)
    {
        return out; // empty = all of the cache
    }
    std::size_t rows = 0;
    for (const FrameCacheRow& row : cache.rows)
    {
        if (row.id == *raw_pattern.id || (row.id & kCanIdMaskExtended) == *raw_pattern.id)
        {
            const auto list = cache.row_frames.subspan(row.first, row.count);
            out.insert(out.end(), list.begin(), list.end());
            ++rows;
        }
    }
    if (rows > 1)
    {
        std::ranges::sort(out);
    }
    if (out.empty())
    {
        out.push_back(UINT32_MAX); // no such id: scan nothing (an empty list would mean everything)
    }
    return out;
}

} // namespace

ValueResult RawSearchRun(const App& app, const RawPattern& pattern, std::size_t max_hits)
{
    const Trace& t = app.trace;
    if (!t.file.empty() && app.trace_file != nullptr)
    {
        std::vector<uint32_t> list = RawCandidates(*app.trace_file, pattern);
        if (list.size() == 1 && list[0] == UINT32_MAX)
        {
            return {};
        }
        ValueResult result = RawSearchScan(*app.trace_file, list, list.empty(), pattern, max_hits);
        for (ValueHit& value_hit : result.hits)
        {
            value_hit.index += t.begin;
        }
        return result;
    }
    ValueResult result;
    for (uint64_t i = t.begin; i < t.end; ++i)
    {
        const BusMessage message = TraceAt(t, i);
        ++result.samples;
        if (!RawPatternMatches(pattern, message))
        {
            continue;
        }
        if (result.hits.size() == max_hits)
        {
            result.truncated = true;
            break;
        }
        result.hits.push_back({.index = i, .ts_ns = message.ts_ns, .value = 0.0});
    }
    return result;
}

namespace
{

// A finished scan into v: the bounds after a pick, else the table.
void TakeResult(ValueSearch& value_search, ValueResult result)
{
    if (value_search.range_only)
    {
        if (result.samples == 0)
        {
            value_search.status = "no samples in the trace";
            return;
        }
        value_search.from = std::format("{}", result.seen_min);
        value_search.to = std::format("{}", result.seen_max);
        value_search.status = std::format("in the trace: {} .. {}", value_search.from, value_search.to);
        return;
    }
    value_search.truncated = result.truncated;
    value_search.status = StatusOf(result);
    value_search.hits = std::move(result.hits);
    value_search.selected = -1;
}

} // namespace

void ValueSearchStart(App& app, ValueSearch& value_search, double low, double high, bool range_only)
{
    value_search.worker = {}; // a running scan is stopped and joined
    value_search.job = {};
    value_search.range_only = range_only;
    if (!value_search.signal || value_search.signal->can_sig == nullptr)
    {
        return;
    }
    const CanDbMessage& msg = *value_search.signal->can_msg;
    const CanDbSignal& sig = *value_search.signal->can_sig;
    if (app.trace.file.empty() || app.trace_file == nullptr)
    {
        TakeResult(value_search, ValueSearchRun(app, msg, sig, low, high)); // live trace: main thread only
        return;
    }
    std::vector<uint32_t> list = FrameCacheMessageFrames(*app.trace_file, app.setup, &msg);
    value_search.to_scan = list.size();
    value_search.scanned = 0;
    value_search.status = "Scanning...";
    // Copies of the DBC objects: a reload on the main thread must not pull them from under the scan.
    std::packaged_task<ValueResult(std::stop_token)> task(
        [cache = app.trace_file, list = std::move(list), msg = msg, sig = sig, low, high, progress = &value_search.scanned, begin = app.trace.begin,
         wake = app.tasks.wake](std::stop_token stop)
        {
            ValueResult result = ValueSearchScan(*cache, list, msg, sig, low, high, kValueSearchMaxHits, stop, progress);
            for (ValueHit& value_hit : result.hits)
            {
                value_hit.index += begin;
            }
            if (wake != nullptr)
            {
                wake(); // the next frame polls the result
            }
            return result;
        });
    value_search.job = task.get_future();
    value_search.worker = std::jthread(std::move(task));
}

void RawSearchStart(App& app, ValueSearch& value_search)
{
    value_search.worker = {};
    value_search.job = {};
    value_search.range_only = false;
    const auto pattern = RawPatternParse(value_search.raw_id, value_search.raw_data);
    if (!pattern)
    {
        value_search.status = "ID: hex; Data: hex pairs, ?? for any byte";
        return;
    }
    if (app.trace.file.empty() || app.trace_file == nullptr)
    {
        TakeResult(value_search, RawSearchRun(app, *pattern));
        return;
    }
    std::vector<uint32_t> list = RawCandidates(*app.trace_file, *pattern);
    if (list.size() == 1 && list[0] == UINT32_MAX)
    {
        TakeResult(value_search, {});
        return;
    }
    const bool all = list.empty();
    value_search.to_scan = all ? app.trace_file->recs.size() : list.size();
    value_search.scanned = 0;
    value_search.status = "Scanning...";
    std::packaged_task<ValueResult(std::stop_token)> task(
        [cache = app.trace_file, list = std::move(list), all, pattern = *pattern, progress = &value_search.scanned, begin = app.trace.begin,
         wake = app.tasks.wake](std::stop_token stop)
        {
            ValueResult result = RawSearchScan(*cache, list, all, pattern, kValueSearchMaxHits, stop, progress);
            for (ValueHit& value_hit : result.hits)
            {
                value_hit.index += begin;
            }
            if (wake != nullptr)
            {
                wake();
            }
            return result;
        });
    value_search.job = task.get_future();
    value_search.worker = std::jthread(std::move(task));
}

bool ValueSearchPoll(ValueSearch& value_search)
{
    if (!value_search.job.valid() || value_search.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    {
        return false;
    }
    TakeResult(value_search, value_search.job.get());
    value_search.worker = {};
    return true;
}

namespace
{

// The hits table: Time, then the value (signal) or the frame's id and data (raw), and the Index as
// the Log shows it. A click shows the frame in the Trace window and the Graph around it (plotting
// the signal there first when no graph has it).
void DrawHits(App& app, ValueSearch& value_search, WorkspaceTab& tab)
{
    // Hits name frames that are gone: all of them when the trace was cleared or left its file
    // view (begin jumps past every old index), the oldest when a live trace pruned a chunk.
    if (!value_search.hits.empty() && (value_search.hits.front().index < app.trace.begin || value_search.hits.back().index >= app.trace.end))
    {
        const auto first = value_search.hits.back().index < app.trace.end
                               ? std::ranges::lower_bound(value_search.hits, app.trace.begin, {}, &ValueHit::index)
                               : value_search.hits.end();
        const auto dropped = static_cast<int>(first - value_search.hits.begin());
        value_search.hits.erase(value_search.hits.begin(), first);
        value_search.selected = value_search.selected >= dropped ? value_search.selected - dropped : -1;
        if (value_search.hits.empty())
        {
            value_search.status = "the trace changed: search again";
        }
    }
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuter
                                      | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("##hits", value_search.raw ? 4 : 3, kFlags))
    {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Time");
    if (value_search.raw)
    {
        ImGui::TableSetupColumn("ID");
        ImGui::TableSetupColumn("Data");
    }
    else
    {
        ImGui::TableSetupColumn("Value");
    }
    ImGui::TableSetupColumn("Index");
    ImGui::TableHeadersRow();
    const int64_t first_ts = TraceSize(app.trace) > 0 ? TraceAt(app.trace, app.trace.begin).ts_ns : 0;
    std::string cell_text;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(value_search.hits.size()));
    while (clipper.Step())
    {
        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
        {
            const ValueHit& value_hit = value_search.hits[static_cast<std::size_t>(r)];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            cell_text = FormatDuration(static_cast<double>(value_hit.ts_ns - first_ts) / 1e9);
            ImGui::PushID(r);
            if (ImGui::Selectable(cell_text.c_str(), r == value_search.selected, ImGuiSelectableFlags_SpanAllColumns))
            {
                ValueSearchHitClicked(app, value_search, tab, r);
            }
            if (VimYankRightClick(value_search.vim)) // the row's cells to the copy menu
            {
                std::vector<VimYankItem>& items = value_search.yank_items;
                items.assign({{.label = "Row"}, {.label = "Time", .text = cell_text}});
                if (value_search.raw)
                {
                    const BusMessage message = TraceAt(app.trace, value_hit.index);
                    std::string id;
                    AppendId(id, message);
                    std::string data;
                    AppendData(data, message, false);
                    items.push_back({.label = "ID", .text = id});
                    items.push_back({.label = "Data", .text = data});
                }
                else
                {
                    items.push_back({.label = "Value", .text = std::format("{:g}", value_hit.value)});
                }
                std::string index;
                AppendGrouped(index, value_hit.index - app.trace.begin + 1);
                items.push_back({.label = "Index", .text = index});
                for (std::size_t i = 1; i < items.size(); ++i)
                {
                    items[0].text += (i > 1 ? "\t" : "") + items[i].text;
                }
            }
            ImGui::PopID();
            ImGui::TableNextColumn();
            if (value_search.raw)
            {
                const BusMessage message = TraceAt(app.trace, value_hit.index);
                cell_text.clear();
                AppendId(cell_text, message);
                ImGui::TextUnformatted(cell_text.c_str());
                ImGui::TableNextColumn();
                cell_text.clear();
                AppendData(cell_text, message, false);
                ImGui::TextUnformatted(cell_text.c_str());
            }
            else
            {
                ImGui::Text("%g", value_hit.value);
            }
            ImGui::TableNextColumn();
            cell_text.clear();
            AppendGrouped(cell_text, value_hit.index - app.trace.begin + 1); // as the Log's Index column
            ImGui::TextUnformatted(cell_text.c_str());
        }
    }
    ImGui::EndTable();
    VimYankMenu(value_search.vim, value_search.yank_items);
}

// Raw mode: an id and / or a data byte pattern.
void DrawRawSearch(App& app, ValueSearch& value_search)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ValueSearchPoll(value_search);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("ID");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90.0f * ui_scale);
    bool run = ImGui::InputTextWithHint("##raw_id", "any (hex)", &value_search.raw_id, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    ImGui::TextUnformatted("Data");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200.0f * ui_scale);
    run |= ImGui::InputTextWithHint("##raw_data", "01 ?? FF (?? = any byte)", &value_search.raw_data, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SetItemTooltip("Hex byte pairs from byte 0, ?? matches any value; shorter patterns leave the rest free");
    SameLineOrWrap(ImGui::CalcTextSize("Find").x + ImGui::GetStyle().FramePadding.x * 2.0f);
    const bool scanning = value_search.job.valid();
    ImGui::BeginDisabled(scanning);
    run |= ImGui::Button("Find");
    ImGui::EndDisabled();
    if (run && !scanning)
    {
        RawSearchStart(app, value_search);
    }
    if (scanning)
    {
        const uint64_t done = value_search.scanned;
        const std::string text = std::format("Scanning... {} %", value_search.to_scan == 0 ? 100 : static_cast<int>(done * 100 / value_search.to_scan));
        SameLineOrWrap(ImGui::CalcTextSize(text.c_str()).x);
        ImGui::TextDisabled("%s", text.c_str());
    }
    else if (!value_search.status.empty())
    {
        SameLineOrWrap(ImGui::CalcTextSize(value_search.status.c_str()).x);
        ImGui::TextDisabled("%s", value_search.status.c_str());
    }
}

} // namespace

void DrawValueSearch(App& app, ValueSearch& value_search, WorkspaceTab& tab)
{
    const std::string name = WorkspaceWindowName(tab, "Value Search");
    // Value Search is a tab with Log and Python Script. A layout saved before it existed has no
    // place for it, and one saved before it moved has it split off to the right of Python Script:
    // put it in Python Script's node once, as the default layout does. A spot the user picked stays.
    if (!value_search.dock_checked)
    {
        const ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Python Script").c_str());
        if (window != nullptr && window->DockId != 0)
        {
            value_search.dock_checked = true;
            // Before its first Begin the window only exists as saved settings.
            const ImGuiWindow* self = ImGui::FindWindowByName(name.c_str());
            const ImGuiWindowSettings* saved = ImGui::FindWindowSettingsByID(ImHashStr(name.c_str()));
            const ImGuiID own_id = self != nullptr ? self->DockId : saved != nullptr ? saved->DockId : 0;
            const ImGuiDockNode* own = ImGui::DockBuilderGetNode(own_id);
            const ImGuiDockNode* pyn = ImGui::DockBuilderGetNode(window->DockId);
            const bool unplaced = self == nullptr && saved == nullptr;
            const bool old_split = own != nullptr && pyn != nullptr && own != pyn && own->ParentNode != nullptr
                && own->ParentNode == pyn->ParentNode && own->Windows.Size <= 1;
            if (unplaced || old_split)
                ImGui::DockBuilderDockWindow(name.c_str(), window->DockId);
        }
    }
    if (!ImGui::Begin(name.c_str()))
    {
        ImGui::End();
        return;
    }
    if (value_search.setup_generation != app.setup.generation)
    {
        value_search.setup_generation = app.setup.generation;
        value_search.signal.reset(); // its pointers die with the old setup
        value_search.hits.clear();
        value_search.selected = -1;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    // Two ways to search: a signal's value, or the raw frame (id, data bytes).
    if (ImGui::RadioButton("Signal", !value_search.raw))
    {
        value_search.raw = false;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Raw", value_search.raw))
    {
        value_search.raw = true;
    }
    if (value_search.raw)
    {
        DrawRawSearch(app, value_search);
        DrawHits(app, value_search, tab);
        ImGui::End();
        return;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    const SignalEntry* picked = SignalSearchInput(value_search.finder, app.setup, "Find signal (fuzzy)...", value_search.query, false, &app.signal_seen);
    if (!value_search.query.empty())
    {
        if (ImGui::BeginChild("##signals", ImVec2(0.0f, 6.5f * ImGui::GetTextLineHeightWithSpacing()), ImGuiChildFlags_Borders))
        {
            if (const SignalEntry* entry = SignalSearchList(value_search.finder))
            {
                picked = entry;
            }
        }
        ImGui::EndChild();
    }
    if (picked != nullptr)
    {
        value_search.signal = *picked;
        value_search.query.clear();
        value_search.hits.clear();
        value_search.selected = -1;
        value_search.status.clear();
        value_search.from.clear();
        value_search.to.clear();
        // The range the signal really takes in this trace, as the start.
        ValueSearchStart(app, value_search, -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), true);
    }
    ValueSearchPoll(value_search);

    const bool can = value_search.signal && value_search.signal->can_sig != nullptr;
    ImGui::AlignTextToFramePadding();
    if (value_search.signal)
    {
        ImGui::Text("Signal: %s", value_search.signal->label.c_str());
        if (value_search.signal->can_sig != nullptr && value_search.signal->can_sig->max > value_search.signal->can_sig->min)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("(DBC %g .. %g)", value_search.signal->can_sig->min, value_search.signal->can_sig->max);
        }
        if (!can)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("(LIN signals are not searched yet)");
        }
    }
    else
    {
        ImGui::TextDisabled("Pick a signal above");
    }
    ImGui::BeginDisabled(!can);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Value from");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f * ui_scale);
    bool run = ImGui::InputTextWithHint("##from", "-inf", &value_search.from, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    ImGui::TextUnformatted("to");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f * ui_scale);
    run |= ImGui::InputTextWithHint("##to", "+inf", &value_search.to, ImGuiInputTextFlags_EnterReturnsTrue);
    if (can && !value_search.signal->can_sig->unit.empty())
    {
        ImGui::SameLine();
        ImGui::TextUnformatted(value_search.signal->can_sig->unit.c_str());
    }
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    SameLineOrWrap(ImGui::CalcTextSize("Find").x + ImGui::GetStyle().FramePadding.x * 2.0f);
    const bool scanning = value_search.job.valid();
    ImGui::BeginDisabled(scanning);
    run |= ImGui::Button("Find");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (run && can && !scanning)
    {
        ValueSearchStart(app, value_search, ParseBound(value_search.from, -std::numeric_limits<double>::infinity()),
                           ParseBound(value_search.to, std::numeric_limits<double>::infinity()), false);
    }
    if (scanning)
    {
        const uint64_t done = value_search.scanned;
        const std::string text = std::format("Scanning... {} %", value_search.to_scan == 0 ? 100 : static_cast<int>(done * 100 / value_search.to_scan));
        SameLineOrWrap(ImGui::CalcTextSize(text.c_str()).x);
        ImGui::TextDisabled("%s", text.c_str());
    }
    else if (!value_search.status.empty())
    {
        SameLineOrWrap(ImGui::CalcTextSize(value_search.status.c_str()).x);
        ImGui::TextDisabled("%s", value_search.status.c_str());
    }

    DrawHits(app, value_search, tab);
    ImGui::End();
}

