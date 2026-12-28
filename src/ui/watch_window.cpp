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

#include "ui/watch_window.h"

#include <algorithm>
#include <format>
#include <string>
#include <utility>

#include <imgui.h>
#include <pugixml.hpp>

#include "app.h"
#include "core/setup.h"
#include "core/text.h"
#include "core/trace.h"
#include "db/model/can_db.h"
#include "ui/theme.h"
#include "ui/workspace_tabs.h"

namespace
{

void Resolve(WatchWindow& watch_window, const Setup& setup)
{
    for (WatchItem& item : watch_window.items)
    {
        item.msg = nullptr;
        item.sig = nullptr;
        for (const SetupNetwork& net : setup.networks)
        {
            if (net.name != item.network)
            {
                continue;
            }
            for (const auto& db : net.can_dbs)
            {
                if (const CanDbMessage* msg = CanDbFindMessage(*db, item.raw_id))
                {
                    if (const CanDbSignal* sig = CanDbFindSignal(*msg, item.signal); sig && !item.sig)
                    {
                        item.msg = msg;
                        item.sig = sig;
                    }
                }
            }
        }
    }
}

// The value as the trace shows it: the value table's name when the raw value has one.
std::string ValueText(const WatchItem& item)
{
    if (const std::string_view name = CanSignalValueName(*item.sig, item.raw); !name.empty())
    {
        return std::format("{} ({})", name, CanSignalFormat(*item.sig, item.value));
    }
    return CanSignalFormat(*item.sig, item.value);
}

// "Add signal..." combo: the fuzzy finder over every CAN signal of the setup.
void DrawAddCombo(App& app, WatchWindow& watch_window)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    if (!ImGui::BeginCombo("##add", "Add signal...", ImGuiComboFlags_HeightLarge))
    {
        return;
    }
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing)
    {
        watch_window.search.clear();
    }
    const SignalEntry* hit = SignalSearchInput(watch_window.picker, app.setup, "Filter...", watch_window.search, appearing, &app.signal_seen);
    for (int row = 0; row < static_cast<int>(watch_window.picker.hits.size()); ++row)
    {
        const SignalEntry& e = watch_window.picker.entries[static_cast<std::size_t>(watch_window.picker.hits[static_cast<std::size_t>(row)].entry)];
        ImGui::PushID(row);
        const std::string label = std::format("{}  ({})", e.label, app.setup.networks[e.network].name);
        // The combo stays open: several signals in one go.
        if (ImGui::Selectable(label.c_str(), !watch_window.search.empty() && row == watch_window.picker.selected, ImGuiSelectableFlags_NoAutoClosePopups))
        {
            hit = &e;
        }
        ImGui::PopID();
    }
    if (hit != nullptr)
    {
        WatchAdd(watch_window, app.setup, *hit);
    }
    ImGui::EndCombo();
}

} // namespace

bool WatchAdd(WatchWindow& watch_window, const Setup& setup, const SignalEntry& entry)
{
    if (entry.can_sig == nullptr || entry.network >= setup.networks.size())
    {
        return false;
    }
    const std::string& network = setup.networks[entry.network].name;
    if (std::ranges::any_of(watch_window.items, [&](const WatchItem& watch_item)
                            { return watch_item.network == network && watch_item.raw_id == entry.raw_id && watch_item.signal == entry.can_sig->name; }))
    {
        return false;
    }
    watch_window.items.push_back({.network = network, .raw_id = entry.raw_id, .signal = entry.can_sig->name, .msg = entry.can_msg, .sig = entry.can_sig});
    return true;
}

void WatchReset(WatchWindow& watch_window)
{
    for (WatchItem& item : watch_window.items)
    {
        item.has_value = false;
        item.changed = false;
        item.count = 0;
    }
}

void WatchIngest(WatchWindow& watch_window, const Setup& setup, const Trace& trace)
{
    if (watch_window.trace_clears != trace.clears)
    {
        watch_window.trace_clears = trace.clears;
        WatchReset(watch_window);
    }
    if (watch_window.setup_generation != setup.generation)
    {
        watch_window.setup_generation = setup.generation;
        Resolve(watch_window, setup);
    }
    const uint64_t first = trace.file.empty() ? std::max(watch_window.next_index, trace.begin) : trace.end; // a file view is not live
    watch_window.next_index = trace.end;
    if (watch_window.items.empty())
    {
        return;
    }
    for (uint64_t i = first; i < trace.end; ++i)
    {
        const BusMessage& message = TraceAt(trace, i);
        const CanDbMessage* msg = message.type == BusType::kCan && message.errors == 0 ? SetupFindCanMessage(setup, message) : nullptr;
        if (msg == nullptr)
        {
            continue;
        }
        for (WatchItem& item : watch_window.items)
        {
            if (item.msg != msg || !CanSignalPresent(*msg, *item.sig, message))
            {
                continue;
            }
            const uint64_t raw = CanSignalExtractRaw(*item.sig, message);
            const double value = CanSignalRawToPhysical(*item.sig, raw);
            item.changed = item.has_value && raw != item.raw;
            item.min = item.has_value ? std::min(item.min, value) : value;
            item.max = item.has_value ? std::max(item.max, value) : value;
            item.raw = raw;
            item.value = value;
            item.has_value = true;
            ++item.count;
        }
    }
}

void DrawWatchWindow(App& app, const WorkspaceTab& tab, WatchWindow& watch_window)
{
    const WorkspaceTab* current = WorkspaceCurrent(app.workspace);
    if (!watch_window.open || current == nullptr || current->uid != tab.uid)
    {
        return;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::SetNextWindowSize(ImVec2(560.0f * ui_scale, 320.0f * ui_scale), ImGuiCond_FirstUseEver);
    if (ImGui::Begin(WorkspaceWindowName(tab, "Watch").c_str(), &watch_window.open))
    {
        DrawAddCombo(app, watch_window);
        ImGui::SameLine();
        if (ImGui::Button("Reset"))
        {
            WatchReset(watch_window);
        }
        ImGui::SetItemTooltip("Forget the values, min / max and counts");
        if (watch_window.items.empty())
        {
            ImGui::TextDisabled("No signals: add the ones to keep an eye on.");
        }
        constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY
                                          | ImGuiTableFlags_Resizable;
        if (!watch_window.items.empty() && ImGui::BeginTable("##watch", 6, kFlags))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Signal", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 130.0f * ui_scale);
            ImGui::TableSetupColumn("Unit", ImGuiTableColumnFlags_WidthFixed, 50.0f * ui_scale);
            ImGui::TableSetupColumn("Min", ImGuiTableColumnFlags_WidthFixed, 80.0f * ui_scale);
            ImGui::TableSetupColumn("Max", ImGuiTableColumnFlags_WidthFixed, 80.0f * ui_scale);
            ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 70.0f * ui_scale);
            ImGui::TableHeadersRow();
            std::size_t remove = SIZE_MAX;
            std::pair<std::size_t, std::size_t> swap{SIZE_MAX, SIZE_MAX};
            for (std::size_t i = 0; i < watch_window.items.size(); ++i)
            {
                const WatchItem& item = watch_window.items[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                const std::string name = std::format("{}.{}", item.msg != nullptr ? item.msg->name : "?", item.signal);
                ImGui::BeginDisabled(item.sig == nullptr); // not in the loaded databases (any more)
                ImGui::Selectable(name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap);
                ImGui::EndDisabled();
                if (ImGui::BeginPopupContextItem("##row"))
                {
                    const std::string value = item.sig != nullptr && item.has_value ? ValueText(item) : std::string();
                    if (ImGui::MenuItem("Copy Value", nullptr, false, !value.empty()))
                    {
                        ImGui::SetClipboardText(value.c_str());
                    }
                    if (ImGui::MenuItem("Copy Name=Value", nullptr, false, !value.empty()))
                    {
                        ImGui::SetClipboardText((name + '=' + value).c_str());
                    }
                    if (ImGui::MenuItem("Copy Row", nullptr, false, !value.empty()))
                    {
                        std::string count;
                        AppendGrouped(count, item.count);
                        ImGui::SetClipboardText(std::format("{}\t{}\t{}\t{}\t{}\t{}", name, value, item.sig->unit,
                                                            CanSignalFormat(*item.sig, item.min),
                                                            CanSignalFormat(*item.sig, item.max), count).c_str());
                    }
                    ImGui::Separator();
                    if (ImGui::MenuItem("Remove"))
                    {
                        remove = i;
                    }
                    if (ImGui::MenuItem("Move up", nullptr, false, i > 0))
                    {
                        swap = {i, i - 1};
                    }
                    if (ImGui::MenuItem("Move down", nullptr, false, i + 1 < watch_window.items.size()))
                    {
                        swap = {i, i + 1};
                    }
                    ImGui::EndPopup();
                }
                if (item.sig != nullptr && item.has_value)
                {
                    ImGui::TableNextColumn();
                    if (item.changed) // since the reception before: stands out like changed bytes in the trace
                    {
                        ImGui::PushStyleColor(ImGuiCol_Text, ThemeTextColor(ThemeText::kWarn));
                    }
                    ImGui::TextUnformatted(ValueText(item).c_str());
                    if (item.changed)
                    {
                        ImGui::PopStyleColor();
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(item.sig->unit.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(CanSignalFormat(*item.sig, item.min).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(CanSignalFormat(*item.sig, item.max).c_str());
                    ImGui::TableNextColumn();
                    std::string count;
                    AppendGrouped(count, item.count);
                    ImGui::TextUnformatted(count.c_str());
                }
                else
                {
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", item.sig == nullptr ? "not in the databases" : "-");
                }
                ImGui::PopID();
            }
            if (remove != SIZE_MAX)
            {
                watch_window.items.erase(watch_window.items.begin() + static_cast<std::ptrdiff_t>(remove));
            }
            if (swap.first != SIZE_MAX)
            {
                std::swap(watch_window.items[swap.first], watch_window.items[swap.second]);
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}

void WatchSaveXml(const WatchWindow& watch_window, pugi::xml_node el)
{
    for (const WatchItem& item : watch_window.items)
    {
        pugi::xml_node element = el.append_child("signal");
        element.append_attribute("network") = item.network.c_str();
        element.append_attribute("id") = item.raw_id;
        element.append_attribute("signal") = item.signal.c_str();
    }
}

void WatchLoadXml(WatchWindow& watch_window, pugi::xml_node el)
{
    watch_window.items.clear();
    watch_window.setup_generation = UINT64_MAX;
    for (const pugi::xml_node element : el.children("signal"))
    {
        watch_window.items.push_back({.network = element.attribute("network").as_string(), .raw_id = element.attribute("id").as_uint(), .signal = element.attribute("signal").as_string()});
    }
}
