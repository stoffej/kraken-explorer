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

#include "ui/macros.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string_view>

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>
#include <pugixml.hpp>

#include "app.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/tasks.h"
#include "drivers/driver.h"
#include "ui/raw_tx.h"
#include "ui/script_window.h"
#include "ui/theme.h"
#include "ui/vim_nav.h"

namespace
{

constexpr std::array<const char*, static_cast<std::size_t>(MacroStepKind::kCount)> kKindNames = {"send", "wait", "command", "script"};
constexpr std::array<const char*, static_cast<std::size_t>(MacroStepKind::kCount)> kKindLabels = {"Send", "Wait", "Command", "Script"};

std::string_view PlainLabel(Command cmd)
{
    const std::string_view label = CommandLabel(cmd);
    return label.substr(0, label.find("##"));
}

std::string FrameText(const App& app, const BusMessage& message)
{
    std::string out = std::format("0x{:X}  [{}]  ", message.id, message.len);
    AppendHexBytes(out, std::span(message.data).first(message.len), " ");
    out += message.iface < app.ifaces.size() ? std::format("  on {}", app.ifaces[message.iface].info.name) : std::string("  (no interface)");
    return out;
}

void DrawStep(App& app, MacroStep& step)
{
    switch (step.kind)
    {
    case MacroStepKind::kSend:
        if (ImGui::Button(FrameText(app, step.frame).c_str(), ImVec2(-FLT_MIN, 0.0f)))
        {
            ImGui::OpenPopup("##frame");
        }
        if (ImGui::BeginPopup("##frame"))
        {
            DrawRawTx(app, step.frame, nullptr);
            ImGui::EndPopup();
        }
        break;
    case MacroStepKind::kWait:
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
        ImGui::InputInt("ms", &step.wait_ms, 10, 100);
        step.wait_ms = std::clamp(step.wait_ms, 0, 3'600'000);
        break;
    case MacroStepKind::kCommand:
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##command", std::string(PlainLabel(step.command)).c_str()))
        {
            for (int c = 0; c < static_cast<int>(Command::kCount); ++c)
            {
                const auto cmd = static_cast<Command>(c);
                if (cmd != Command::kWorkspaceOpenRecent // needs a path
                    && ImGui::Selectable(std::format("{}##{}", PlainLabel(cmd), c).c_str(), cmd == step.command))
                {
                    step.command = cmd;
                }
            }
            ImGui::EndCombo();
        }
        break;
    case MacroStepKind::kScript:
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##script", "path of a Python script", &step.script);
        ImGui::SetItemTooltip("Loaded into the Python Script window and run there (one script at a time)");
        break;
    case MacroStepKind::kCount:
        break;
    }
}

void DrawMacro(App& app, Macros& macros, Macro& macro)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    ImGui::InputTextWithHint("##name", "Name", &macro.name);
    ImGui::SameLine();
    if (ImGui::Button(macros.capture ? "Press keys..." : (macro.chord != 0 ? ChordName(macro.chord).c_str() : "No key"), ImVec2(ImGui::GetFontSize() * 9.0f, 0.0f)))
    {
        macros.capture = !macros.capture;
    }
    ImGui::SetItemTooltip("The key that runs this macro, e.g. F7 or Ctrl+Shift+1.\nClick, then press it; Backspace = none, Esc = keep.");
    if (macros.capture)
    {
        if (const int chord = ChordCapture(); chord != kChordCaptureWaiting)
        {
            macro.chord = chord == kChordCaptureCancelled ? macro.chord : chord;
            macros.capture = false;
        }
    }
    ImGui::SameLine();
    const bool running = *macro.running;
    if (ImGui::Button(running ? "Stop" : "Run"))
    {
        running ? MacroStop(macro) : static_cast<void>(MacroStart(app, macro));
    }
    if (macro.chord != 0)
    {
        for (int c = 0; c < static_cast<int>(Command::kCount); ++c)
        {
            if (CommandChord(app.menu, static_cast<Command>(c)) == macro.chord)
            {
                ImGui::SameLine();
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kWarn)), "also runs \"%s\"",
                                   std::string(PlainLabel(static_cast<Command>(c))).c_str());
            }
        }
    }

    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
    const float footer = ImGui::GetFrameHeightWithSpacing();
    if (ImGui::BeginTable("##steps", 4, kFlags, ImVec2(0.0f, -footer)))
    {
        const float em = ImGui::GetFontSize();
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, em * 1.5f);
        ImGui::TableSetupColumn("Step", ImGuiTableColumnFlags_WidthFixed, em * 7.0f);
        ImGui::TableSetupColumn("What", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##edit", ImGuiTableColumnFlags_WidthFixed, em * 6.0f);
        ImGui::TableHeadersRow();
        std::size_t remove = SIZE_MAX;
        std::size_t move_up = SIZE_MAX;
        for (std::size_t i = 0; i < macro.steps.size(); ++i)
        {
            MacroStep& step = macro.steps[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%zu", i + 1);
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            int kind = static_cast<int>(step.kind);
            if (ImGui::Combo("##kind", &kind, kKindLabels.data(), static_cast<int>(kKindLabels.size())))
            {
                step.kind = static_cast<MacroStepKind>(kind);
            }
            ImGui::TableNextColumn();
            DrawStep(app, step);
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(i == 0);
            if (ImGui::ArrowButton("##up", ImGuiDir_Up))
            {
                move_up = i;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(i + 1 == macro.steps.size());
            if (ImGui::ArrowButton("##down", ImGuiDir_Down))
            {
                move_up = i + 1;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("x"))
            {
                remove = i;
            }
            VimYankTableRow({{.label = "#", .text = std::to_string(i + 1)},
                                {.label = "Step", .text = kKindLabels[static_cast<std::size_t>(kind)]}});
            ImGui::PopID();
        }
        VimYankEndTable();
        if (move_up != SIZE_MAX)
        {
            std::swap(macro.steps[move_up], macro.steps[move_up - 1]);
        }
        if (remove != SIZE_MAX)
        {
            macro.steps.erase(macro.steps.begin() + static_cast<std::ptrdiff_t>(remove));
        }
    }
    for (int k = 0; k < static_cast<int>(MacroStepKind::kCount); ++k)
    {
        if (k > 0)
        {
            ImGui::SameLine();
        }
        if (ImGui::Button(std::format("+ {}", kKindLabels[static_cast<std::size_t>(k)]).c_str()))
        {
            MacroStep step{.kind = static_cast<MacroStepKind>(k)};
            // A new frame goes where the one before it went.
            const auto prev = std::ranges::find(macro.steps.rbegin(), macro.steps.rend(), MacroStepKind::kSend, &MacroStep::kind);
            step.frame.iface = prev != macro.steps.rend() ? prev->frame.iface : (app.ifaces.empty() ? UINT16_MAX : uint16_t{0});
            if (IfaceRxExtended(app, step.frame.iface).value_or(false))
            {
                step.frame.flags |= bus_flag::kExtended;
            }
            macro.steps.push_back(std::move(step));
        }
    }
}

} // namespace

void MacroRun(std::stop_token stop, std::vector<MacroStep> steps, std::deque<Iface>& ifaces, Tasks& tasks,
               std::shared_ptr<std::atomic<bool>> running)
{
    PlatformFineTimers();
    std::mutex mutex;
    std::condition_variable_any condition; // only to sleep until the wait is over or the stop request
    for (const MacroStep& step : steps)
    {
        if (stop.stop_requested())
        {
            break;
        }
        switch (step.kind)
        {
        case MacroStepKind::kSend:
            if (step.frame.iface >= ifaces.size() || !IfaceSend(ifaces[step.frame.iface], step.frame))
            {
                LogWarning(std::format("Macro: frame 0x{:X} not sent (no open interface)", step.frame.id));
            }
            break;
        case MacroStepKind::kWait:
        {
            std::unique_lock lock(mutex);
            condition.wait_for(lock, stop, std::chrono::milliseconds(step.wait_ms), [] { return false; });
            break;
        }
        case MacroStepKind::kCommand:
            TasksPost(tasks, [cmd = step.command](App& app) { MenuRun(app, cmd); });
            break;
        case MacroStepKind::kScript:
            TasksPost(tasks, [path = step.script](App& app)
            {
                if (ScriptWindowLoadFile(app.script, path))
                {
                    ScriptWindowRun(app, app.script);
                }
            });
            break;
        case MacroStepKind::kCount:
            break;
        }
    }
    *running = false;
    if (tasks.wake != nullptr)
    {
        tasks.wake(); // the Run button comes back
    }
}

bool MacroStart(App& app, Macro& macro)
{
    if (*macro.running)
    {
        return false;
    }
    *macro.running = true;
    macro.worker = std::jthread(MacroRun, macro.steps, std::ref(app.ifaces), std::ref(app.tasks), macro.running);
    return true;
}

void MacroStop(Macro& macro)
{
    macro.worker = {}; // request_stop + join
}

void MacrosFrame(App& app, Macros& macros)
{
    if (MenuTake(app.menu, Command::kMacros))
    {
        macros.open = true;
    }
    macros.capture = macros.capture && macros.open;
    if (!macros.capture && !app.menu.capturing_shortcut)
    {
        for (Macro& macro : macros.items)
        {
            if (macro.chord != 0 && ImGui::Shortcut(macro.chord, ImGuiInputFlags_RouteGlobal))
            {
                MacroStart(app, macro);
            }
        }
    }
    if (!macros.open)
    {
        return;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::SetNextWindowSize(ImVec2(760.0f * ui_scale, 420.0f * ui_scale), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Macros", &macros.open))
    {
        const float em = ImGui::GetFontSize();
        ImGui::BeginChild("##list", ImVec2(em * 13.0f, 0.0f), ImGuiChildFlags_Borders);
        if (ImGui::Button("New"))
        {
            macros.items.push_back({.name = std::format("Macro {}", macros.items.size() + 1)});
            macros.selected = static_cast<int>(macros.items.size()) - 1;
            macros.capture = false;
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(macros.selected < 0 || macros.selected >= static_cast<int>(macros.items.size()));
        if (ImGui::Button("Delete"))
        {
            macros.items.erase(macros.items.begin() + macros.selected); // joins a run in progress
            macros.selected = std::min(macros.selected, static_cast<int>(macros.items.size()) - 1);
            macros.capture = false;
        }
        ImGui::EndDisabled();
        ImGui::Separator();
        for (int i = 0; i < static_cast<int>(macros.items.size()); ++i)
        {
            const Macro& macro = macros.items[static_cast<std::size_t>(i)];
            const std::string label = std::format("{}{}{}##{}", *macro.running ? "> " : "", macro.name,
                                                  macro.chord != 0 ? std::format("  [{}]", ChordName(macro.chord)) : std::string(), i);
            if (ImGui::Selectable(label.c_str(), i == macros.selected))
            {
                macros.selected = i;
                macros.capture = false;
            }
        }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##macro");
        if (macros.selected >= 0 && macros.selected < static_cast<int>(macros.items.size()))
        {
            DrawMacro(app, macros, macros.items[static_cast<std::size_t>(macros.selected)]);
        }
        else
        {
            ImGui::TextDisabled("A macro is a list of steps run by a key:\nsend a frame, wait, a menu command, a Python script.\nSaved with the workspace.");
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

void MacrosSaveXml(const Macros& macros, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    for (const Macro& macro : macros.items)
    {
        pugi::xml_node mn = el.append_child("macro");
        mn.append_attribute("name") = macro.name.c_str();
        mn.append_attribute("key") = ChordName(macro.chord).c_str();
        for (const MacroStep& step : macro.steps)
        {
            pugi::xml_node element = mn.append_child("step");
            element.append_attribute("kind") = kKindNames[static_cast<std::size_t>(step.kind)];
            switch (step.kind)
            {
            case MacroStepKind::kSend:
            {
                const BusMessage& message = step.frame;
                std::string data;
                AppendHexBytes(data, std::span(message.data).first(message.len), " ");
                element.append_attribute("id") = std::format("0x{:X}", message.id).c_str();
                element.append_attribute("dlc") = message.len;
                element.append_attribute("extended") = HasFlag(message, bus_flag::kExtended) ? 1 : 0;
                element.append_attribute("rtr") = HasFlag(message, bus_flag::kRtr) ? 1 : 0;
                element.append_attribute("fd") = HasFlag(message, bus_flag::kFd) ? 1 : 0;
                element.append_attribute("brs") = HasFlag(message, bus_flag::kBrs) ? 1 : 0;
                element.append_attribute("interface") = message.iface < ifaces.size() ? ifaces[message.iface].info.name.c_str() : "";
                element.append_attribute("driver") = message.iface < ifaces.size() && ifaces[message.iface].ops != nullptr ? ifaces[message.iface].ops->name : "";
                element.append_attribute("data") = data.c_str();
                break;
            }
            case MacroStepKind::kWait:
                element.append_attribute("ms") = step.wait_ms;
                break;
            case MacroStepKind::kCommand:
                element.append_attribute("command") = std::string(PlainLabel(step.command)).c_str();
                break;
            case MacroStepKind::kScript:
                element.append_attribute("path") = step.script.c_str();
                break;
            case MacroStepKind::kCount:
                break;
            }
        }
    }
}

void MacrosLoadXml(Macros& macros, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    macros.items.clear(); // joins runs in progress
    macros.selected = -1;
    macros.capture = false;
    for (const pugi::xml_node mn : el.children("macro"))
    {
        Macro macro{.name = mn.attribute("name").as_string(), .chord = std::max(0, ChordParse(mn.attribute("key").as_string()))};
        for (const pugi::xml_node element : mn.children("step"))
        {
            const auto kind_name = std::ranges::find(kKindNames, std::string_view(element.attribute("kind").as_string()));
            if (kind_name == kKindNames.end())
            {
                continue; // a step kind of a newer version
            }
            MacroStep step{.kind = static_cast<MacroStepKind>(kind_name - kKindNames.begin())};
            BusMessage& message = step.frame;
            message.id = static_cast<uint32_t>(std::strtoul(element.attribute("id").as_string(), nullptr, 16)) & kCanIdMaskExtended;
            message.flags = static_cast<uint16_t>((element.attribute("extended").as_int() != 0 ? bus_flag::kExtended : 0)
                                            | (element.attribute("rtr").as_int() != 0 ? bus_flag::kRtr : 0)
                                            | (element.attribute("fd").as_int() != 0 ? bus_flag::kFd : 0)
                                            | (element.attribute("brs").as_int() != 0 ? bus_flag::kBrs : 0));
            SetLength(message, std::clamp(element.attribute("dlc").as_int(), 0, kBusMaxDataBytes));
            std::string_view data = element.attribute("data").as_string();
            for (std::size_t i = 0; i < message.len && !data.empty(); ++i)
            {
                const auto space = data.find(' ');
                message.data[i] = static_cast<uint8_t>(std::strtoul(std::string(data.substr(0, space)).c_str(), nullptr, 16));
                data = space == std::string_view::npos ? std::string_view{} : data.substr(space + 1);
            }
            const int index = IfacesFind(ifaces, element.attribute("driver").as_string(), element.attribute("interface").as_string());
            message.iface = static_cast<uint16_t>(index >= 0 ? index : UINT16_MAX);
            step.wait_ms = std::clamp(element.attribute("ms").as_int(100), 0, 3'600'000);
            const Command cmd = CommandByLabel(element.attribute("command").as_string());
            step.command = cmd != Command::kCount ? cmd : Command::kMeasurementStart;
            step.script = element.attribute("path").as_string();
            macro.steps.push_back(std::move(step));
        }
        macros.items.push_back(std::move(macro));
    }
}
