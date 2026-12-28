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

// ui/macros: the steps in order on the worker (frames through iface_send, commands through
// tasks, waits that a stop ends at once), no second run while one is in progress, and the
// workspace XML round trip.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <pugixml.hpp>

#include "app.h"

#include "drivers/driver.h"
#include "ui/macros.h"
#include "ui/theme.h"

namespace
{

std::vector<BusMessage> sent;

int FakeRead(Iface&, BusMessage*, int, int timeout_ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 5)));
    return 0;
}

const DriverOps kFakeCan = {
    .name = "FakeCan",
    .enumerate = nullptr,
    .open = [](Iface&, const IfaceConfig&) { return true; },
    .close = [](Iface&) {},
    .send = [](Iface&, const BusMessage& message)
    {
        sent.push_back(message);
        return true;
    },
    .read = FakeRead,
    .stats = nullptr,
    .lin_sleep_wakeup = nullptr,
    .lin_set_schedule = nullptr,
    .lin_diag_request = nullptr,
};

MacroStep Send(uint32_t id, uint8_t byte)
{
    MacroStep macro_step{.kind = MacroStepKind::kSend};
    macro_step.frame.id = id;
    macro_step.frame.iface = 0;
    SetLength(macro_step.frame, 1);
    macro_step.frame.data[0] = byte;
    return macro_step;
}

bool WaitDone(const Macro& macro)
{
    for (int t = 0; t < 1000 && *macro.running; ++t)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !*macro.running;
}

} // namespace

TEST_CASE("a macro sends its frames in order with the wait between them and posts its command")
{
    App app;
    Iface& can = app.ifaces.emplace_back();
    can.ops = &kFakeCan;
    can.info.name = "can0";
    app.setup.networks.push_back({.name = "Net"});
    app.setup.networks[0].interfaces.push_back({.driver = "FakeCan", .name = "can0"});
    REQUIRE(IfacesStart(app.ifaces, app.setup, {}, nullptr) == 1);
    sent.clear();

    Macro macro{.name = "wake"};
    macro.steps = {Send(0x100, 1), {.kind = MacroStepKind::kWait, .wait_ms = 60}, Send(0x200, 2),
               {.kind = MacroStepKind::kCommand, .command = Command::kRecord}};
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(MacroStart(app, macro));
    CHECK_FALSE(MacroStart(app, macro)); // still running: the key does nothing
    REQUIRE(WaitDone(macro));
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(60));
    REQUIRE(sent.size() == 2);
    CHECK(sent[0].id == 0x100);
    CHECK(sent[1].data[0] == 2);
    CHECK_FALSE(app.menu.record_armed);
    TasksDrain(app.tasks, app); // the command runs on the main thread, as from the menu
    CHECK(app.menu.record_armed);
    CHECK(MacroStart(app, macro)); // finished: runs again
    REQUIRE(WaitDone(macro));
    CHECK(sent.size() == 4);
    MacroStop(macro);
    IfacesStop(app.ifaces);
}

TEST_CASE("stop ends a long wait at once; a frame without an open interface is skipped")
{
    App app;
    sent.clear();
    Macro macro;
    macro.steps = {Send(0x100, 1), {.kind = MacroStepKind::kWait, .wait_ms = 60000}, Send(0x200, 2)};
    REQUIRE(MacroStart(app, macro));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto start = std::chrono::steady_clock::now();
    MacroStop(macro);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
    CHECK_FALSE(*macro.running);
    CHECK(sent.empty());
}

TEST_CASE("workspace XML round trip keeps names, keys and every step kind")
{
    ImGui::CreateContext(); // chord names
    {
        App app;
        Iface& can = app.ifaces.emplace_back();
        can.ops = &kFakeCan;
        can.info.name = "can0";
        Macros macros;
        Macro& macro = macros.items.emplace_back();
        macro.name = "Wake up";
        macro.chord = ImGuiMod_Ctrl | ImGuiKey_F7;
        MacroStep frame = Send(0x18FF0001, 0xAB);
        frame.frame.flags = bus_flag::kExtended | bus_flag::kFd;
        SetLength(frame.frame, 12);
        frame.frame.data[11] = 0xCD;
        macro.steps = {frame, {.kind = MacroStepKind::kWait, .wait_ms = 250}, {.kind = MacroStepKind::kCommand, .command = Command::kMeasurementStop},
                   {.kind = MacroStepKind::kScript, .script = "C:/scripts/reset.py"}};
        macros.items.emplace_back().name = "Empty";

        pugi::xml_document doc;
        pugi::xml_node element = doc.append_child("macros");
        MacrosSaveXml(macros, app.ifaces, element);
        Macros q;
        MacrosLoadXml(q, app.ifaces, element);
        REQUIRE(q.items.size() == 2);
        CHECK(q.items[0].name == "Wake up");
        CHECK(q.items[0].chord == (ImGuiMod_Ctrl | ImGuiKey_F7));
        REQUIRE(q.items[0].steps.size() == 4);
        const BusMessage& message = q.items[0].steps[0].frame;
        CHECK(message.id == 0x18FF0001);
        CHECK(message.flags == (bus_flag::kExtended | bus_flag::kFd));
        CHECK(message.len == 12);
        CHECK(message.data[0] == 0xAB);
        CHECK(message.data[11] == 0xCD);
        CHECK(message.iface == 0);
        CHECK(q.items[0].steps[1].wait_ms == 250);
        CHECK(q.items[0].steps[2].command == Command::kMeasurementStop);
        CHECK(q.items[0].steps[3].script == "C:/scripts/reset.py");
        CHECK(q.items[1].chord == 0);
        CHECK(q.items[1].steps.empty());
    }
    ImGui::DestroyContext();
}

TEST_CASE("the Macros window draws headless and the macro's key starts it")
{
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1280, 800};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);
    {
        App app;
        app.macros.open = true;
        Macro& macro = app.macros.items.emplace_back();
        macro.name = "Record";
        macro.chord = ImGuiKey_F7;
        macro.steps = {{.kind = MacroStepKind::kCommand, .command = Command::kRecord}, Send(0x1, 0), {.kind = MacroStepKind::kWait},
                   {.kind = MacroStepKind::kScript}};
        macro.steps[2].wait_ms = 0;
        macro.steps[3].kind = MacroStepKind::kWait;
        macro.steps[3].wait_ms = 0;
        app.macros.selected = 0;
        for (int i = 0; i < 4; ++i)
        {
            if (i == 2)
            {
                io.AddKeyEvent(ImGuiKey_F7, true);
            }
            ImGui::NewFrame();
            MacrosFrame(app, app.macros);
            ImGui::EndFrame();
        }
        io.AddKeyEvent(ImGuiKey_F7, false);
        REQUIRE(WaitDone(macro));
        TasksDrain(app.tasks, app);
        CHECK(app.menu.record_armed);
        CHECK(ImGui::FindWindowByName("Macros") != nullptr);
    }
    ImGui::DestroyContext();
}
