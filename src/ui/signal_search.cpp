#include "ui/signal_search.h"

#include <algorithm>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h> // ScrollToItem
#include <misc/cpp/imgui_stdlib.h>

#include "core/fuzzy.h"
#include "core/setup.h"
#include "core/trace.h"
#include "db/model/can_db.h"
#include "db/model/lin_db.h"
#include "ui/frame_cache.h"

namespace
{

void RebuildEntries(SignalSearch& search, const Setup& setup, const SignalSeen* seen)
{
    search.entries.clear();
    for (std::size_t network_index = 0; network_index < setup.networks.size(); ++network_index)
    {
        const SetupNetwork& network = setup.networks[network_index];
        for (const auto& database : network.can_dbs)
        {
            for (const auto& [raw_id, message] : database->messages)
            {
                if (seen != nullptr && !seen->can.contains(raw_id))
                {
                    continue; // never on the bus / in the log
                }
                for (const CanDbSignal& signal : message.signals)
                {
                    search.entries.push_back({.label = message.name + '.' + signal.name, .network = network_index, .raw_id = raw_id,
                                              .can_msg = &message, .can_sig = &signal});
                }
            }
        }
        if (search.can_only)
        {
            continue;
        }
        for (const auto& database : network.lin_dbs)
        {
            for (const auto& [id, frame] : database->frames)
            {
                if (seen != nullptr && !seen->lin.contains(id))
                {
                    continue;
                }
                for (const LinSignal& signal : frame.signals)
                {
                    search.entries.push_back({.label = frame.name + '.' + signal.name, .network = network_index, .raw_id = id,
                                              .lin_frame = &frame, .lin_sig = &signal});
                }
            }
        }
    }
}

const std::string& UnitOf(const SignalEntry& entry)
{
    return entry.can_sig != nullptr ? entry.can_sig->unit : entry.lin_sig->unit;
}

} // namespace

namespace
{

// Frecency: the labels picked most recently (any search box) rank first among equal
// matches. ponytail: last 16 picks, in memory only; persist in the ini if it should survive a restart.
std::vector<std::string> g_recent;

int RecencyBonus(const std::string& label)
{
    const auto it = std::ranges::find(g_recent, label);
    return it == g_recent.end() ? 0 : static_cast<int>(g_recent.size() - static_cast<std::size_t>(it - g_recent.begin()));
}

const SignalEntry* Picked(const SignalEntry* entry)
{
    if (entry != nullptr)
    {
        std::erase(g_recent, entry->label);
        g_recent.push_back(entry->label);
        if (g_recent.size() > 16)
        {
            g_recent.erase(g_recent.begin());
        }
    }
    return entry;
}

} // namespace

void SignalSeenUpdate(SignalSeen& seen, const Trace& trace, const FrameCache* cache)
{
    const void* file = trace.file.empty() ? nullptr : trace.file.data();
    if (trace.clears != seen.clears || file != seen.file || trace.end < seen.scanned)
    {
        seen.can.clear();
        seen.lin.clear();
        seen.scanned = trace.begin;
        seen.clears = trace.clears;
        seen.file = file;
        ++seen.generation;
    }
    // Pruned frames stay counted: "seen" means it occurred, not that it is still retained.
    seen.scanned = std::max(seen.scanned, trace.begin);
    if (seen.scanned >= trace.end)
    {
        return;
    }
    bool changed = false;
    const auto note = [&](BusType type, uint32_t id, uint16_t flags, uint16_t errors)
    {
        if (errors != 0)
        {
            return; // error frames carry no usable id
        }
        if (type == BusType::kCan)
        {
            const bool ext = (flags & bus_flag::kExtended) != 0;
            const uint32_t key = (id & (ext ? kCanIdMaskExtended : kCanIdMaskStandard))
                                 | (ext ? 0x80000000u : 0u); // the DBC raw-id key (SetupFindCanMessage)
            changed |= seen.can.insert(key).second;
        }
        else
        {
            changed |= seen.lin.insert(static_cast<uint8_t>(id & 0x3F)).second;
        }
    };
    if (cache != nullptr && !trace.file.empty() && cache->recs.data() == trace.file.data())
    {
        // File view of a frame cache: the first frame of each (channel, id) row, not every frame.
        // ponytail: a standard and an extended frame sharing an id on one channel share a row, and
        // only the first one's kind is seen; scan the row's frames if such logs turn up.
        for (const FrameCacheRow& row : cache->rows)
        {
            const FrameCacheRec& frame_cache_rec = cache->recs[cache->row_frames[row.first]];
            note(frame_cache_rec.type, frame_cache_rec.id, frame_cache_rec.flags, frame_cache_rec.errors);
        }
    }
    else if (!trace.file.empty())
    {
        // File view: the 32-byte records in place, no payload decode.
        for (uint64_t i = seen.scanned; i < trace.end; ++i)
        {
            const FrameCacheRec& frame_cache_rec = trace.file[i - trace.begin];
            note(frame_cache_rec.type, frame_cache_rec.id, frame_cache_rec.flags, frame_cache_rec.errors);
        }
    }
    else
    {
        for (uint64_t i = seen.scanned; i < trace.end; ++i)
        {
            const BusMessage message = TraceAt(trace, i);
            note(message.type, message.id, message.flags, message.errors);
        }
    }
    seen.scanned = trace.end;
    if (changed)
    {
        ++seen.generation;
    }
}

void SignalSearchUpdate(SignalSearch& search, const Setup& setup, const std::string& query, const SignalSeen* seen)
{
    const uint64_t seen_generation_now = seen != nullptr ? seen->generation : UINT64_MAX;
    const bool rebuilt = search.generation != setup.generation || search.seen_generation != seen_generation_now;
    if (rebuilt)
    {
        RebuildEntries(search, setup, seen);
        search.generation = setup.generation;
        search.seen_generation = seen_generation_now;
    }
    if (!rebuilt && query == search.query)
    {
        return;
    }
    search.query = query;
    search.hits.clear();
    for (std::size_t entry_index = 0; entry_index < search.entries.size(); ++entry_index)
    {
        const int score = FuzzyScore(query, search.entries[entry_index].label);
        if (score >= 0)
        {
            search.hits.push_back({.score = score + RecencyBonus(search.entries[entry_index].label), .entry = static_cast<int>(entry_index)});
        }
    }
    // Best score first, then the shorter label (fzf's tie-break); equal ones keep setup order.
    std::stable_sort(search.hits.begin(), search.hits.end(), [&](const SearchHit& left, const SearchHit& right)
    {
        if (left.score != right.score)
        {
            return left.score > right.score;
        }
        return search.entries[static_cast<std::size_t>(left.entry)].label.size() < search.entries[static_cast<std::size_t>(right.entry)].label.size();
    });
    search.selected = 0;
    search.scroll_to_selected = true;
}

const SignalEntry* SignalSearchInput(SignalSearch& search, const Setup& setup, const char* hint, std::string& query, bool focus,
                                       const SignalSeen* seen)
{
    if (focus || search.focus_input)
    {
        ImGui::SetKeyboardFocusHere();
        search.focus_input = false;
    }
    // CallbackHistory makes the input own Up/Down (keyboard nav would otherwise leave the field).
    int selection_step = 0;
    const auto history = [](ImGuiInputTextCallbackData* data)
    {
        *static_cast<int*>(data->UserData) += data->EventKey == ImGuiKey_DownArrow ? 1 : -1;
        return 0;
    };
    const bool enter_pressed = ImGui::InputTextWithHint("##signal_search", hint, &query,
                                                        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory, history, &selection_step);
    if (seen != nullptr)
    {
        ImGui::Checkbox("List all signals", &search.list_all);
        ImGui::SetItemTooltip("Off: only signals whose message occurs on the bus / in the loaded log");
    }
    SignalSearchUpdate(search, setup, query, search.list_all ? nullptr : seen);
    const int hit_count = static_cast<int>(search.hits.size());
    if (selection_step != 0 && hit_count > 0)
    {
        search.selected = std::clamp(search.selected + selection_step, 0, hit_count - 1);
        search.scroll_to_selected = true;
    }
    if (enter_pressed && !query.empty() && search.selected < hit_count)
    {
        return Picked(&search.entries[static_cast<std::size_t>(search.hits[static_cast<std::size_t>(search.selected)].entry)]);
    }
    return nullptr;
}

const SignalEntry* SignalSearchList(SignalSearch& search)
{
    const float row_h = ImGui::GetTextLineHeightWithSpacing();
    const int hit_count = static_cast<int>(search.hits.size());
    int h_delta = 0;
    if (HandleVimNav(search.vim, search.selected, hit_count, static_cast<int>(ImGui::GetWindowHeight() / row_h), search.focus_input, h_delta))
    {
        search.scroll_to_selected = true;
    }
    if (search.selected < 0 || search.selected >= hit_count)
    {
        search.scroll_to_selected = false;
    }
    if (search.hits.empty())
    {
        ImGui::TextDisabled("No matching signal");
        return nullptr;
    }
    const SignalEntry* chosen = nullptr;
    // Same focus rule as the j/k above (vim_nav): Enter takes the row they moved to.
    if (search.selected >= 0 && search.selected < hit_count && !ImGui::GetIO().WantTextInput
        && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows | ImGuiFocusedFlags_NoPopupHierarchy)
        && ImGui::IsKeyPressed(ImGuiKey_Enter, false))
    {
        chosen = &search.entries[static_cast<std::size_t>(search.hits[static_cast<std::size_t>(search.selected)].entry)];
    }
    const ImU32 text_col = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 match_col = ImGui::GetColorU32(ImGuiCol_CheckMark); // theme accent
    const ImU32 unit_col = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    ImGuiListClipper clipper;
    clipper.Begin(hit_count, row_h);
    if (search.scroll_to_selected)
    {
        clipper.IncludeItemByIndex(search.selected); // submitted even off-screen, so it can be scrolled to
    }
    while (clipper.Step())
    {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
        {
            const SignalEntry& e = search.entries[static_cast<std::size_t>(search.hits[static_cast<std::size_t>(row)].entry)];
            ImGui::PushID(row);
            if (ImGui::Selectable("##hit", row == search.selected, ImGuiSelectableFlags_AllowDoubleClick))
            {
                search.selected = row;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    chosen = &e;
                }
            }
            ImGui::PopID();
            if (row == search.selected && std::exchange(search.scroll_to_selected, false))
            {
                ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY); // as little as it takes
            }
            // The label in runs: matched characters in the accent colour, the rest as text.
            static_cast<void>(FuzzyScore(search.query, e.label, &search.positions));
            ImVec2 pos = ImGui::GetItemRectMin();
            const auto put = [&](ImU32 col, const char* begin, const char* end)
            {
                draw_list->AddText(pos, col, begin, end);
                pos.x += ImGui::CalcTextSize(begin, end).x;
            };
            const char* text = e.label.data();
            std::size_t next = 0;
            const auto matched = [&](std::size_t i) { return next < search.positions.size() && static_cast<std::size_t>(search.positions[next]) == i; };
            for (std::size_t i = 0; i < e.label.size();)
            {
                const bool match = matched(i);
                std::size_t j = i;
                for (; j < e.label.size() && matched(j) == match; ++j)
                {
                    next += match ? 1 : 0;
                }
                put(match ? match_col : text_col, text + i, text + j);
                i = j;
            }
            if (const std::string& unit = UnitOf(e); !unit.empty())
            {
                put(unit_col, " [", nullptr);
                put(unit_col, unit.data(), unit.data() + unit.size());
                put(unit_col, "]", nullptr);
            }
        }
    }
    return Picked(chosen);
}
