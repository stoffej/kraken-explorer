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

// ui/watch_window: values, min / max, count and the changed mark from new trace frames, the
// workspace XML round trip and headless drawing. Expected values by hand from the DBC below.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <memory>

#include <imgui.h>
#include <imgui_internal.h>
#include <string>
#include <string_view>
#include <pugixml.hpp>

#include "app.h"

#include "core/trace.h"
#include "db/dbc/dbc_parser.h"
#include "db/model/can_db.h"
#include "ui/theme.h"
#include "ui/watch_window.h"
#include "ui/workspace_tabs.h"

namespace
{

// Speed: Intel bytes 2-3, 0.25 rpm. Gear: byte 4 with a value table.
constexpr const char* kDbc = R"(VERSION ""

BU_: ECU

BO_ 291 Engine: 8 ECU
 SG_ Speed : 16|16@1+ (0.25,0) [0|16383.75] "rpm" ECU
 SG_ Gear : 32|8@1+ (1,0) [0|8] "" ECU

VAL_ 291 Gear 0 "Neutral" 1 "First" ;
)";

void AddDb(Setup& setup)
{
    auto db = std::make_shared<CanDb>();
    REQUIRE(DbcParse(kDbc, *db));
    setup.networks.push_back({.name = "Net", .can_dbs = {db}});
    SetupRebuildCache(setup);
}

void Add(WatchWindow& w, const Setup& setup, std::string_view label)
{
    SignalSearchUpdate(w.picker, setup, "");
    const auto e = std::ranges::find(w.picker.entries, label, &SignalEntry::label);
    REQUIRE(e != w.picker.entries.end());
    WatchAdd(w, setup, *e);
}

void EngineFrame(Trace& trace, uint8_t speed_lo, uint8_t speed_hi, uint8_t gear)
{
    BusMessage m{.id = 0x123};
    SetLength(m, 8);
    m.data[2] = speed_lo;
    m.data[3] = speed_hi;
    m.data[4] = gear;
    TraceAppend(trace, std::array{m});
}

} // namespace

TEST_CASE("values, min / max, count and the changed mark follow the trace")
{
    Setup setup;
    AddDb(setup);
    WatchWindow w;
    Add(w, setup, "Engine.Speed");
    Add(w, setup, "Engine.Gear");
    Add(w, setup, "Engine.Speed"); // already listed
    REQUIRE(w.items.size() == 2);
    Trace trace;
    WatchIngest(w, setup, trace);
    CHECK_FALSE(w.items[0].has_value);

    EngineFrame(trace, 0xB0, 0x36, 1); // 0x36B0 = 14000 -> 3500 rpm
    WatchIngest(w, setup, trace);
    CHECK(w.items[0].value == doctest::Approx(3500.0));
    CHECK_FALSE(w.items[0].changed); // the first value has nothing before it
    CHECK(w.items[1].raw == 1);

    EngineFrame(trace, 0xA0, 0x0F, 1); // 0x0FA0 = 4000 -> 1000 rpm, the gear stays
    WatchIngest(w, setup, trace);
    CHECK(w.items[0].value == doctest::Approx(1000.0));
    CHECK(w.items[0].changed);
    CHECK(w.items[0].min == doctest::Approx(1000.0));
    CHECK(w.items[0].max == doctest::Approx(3500.0));
    CHECK(w.items[0].count == 2);
    CHECK_FALSE(w.items[1].changed);
    WatchIngest(w, setup, trace); // nothing new
    CHECK(w.items[0].count == 2);

    TraceClear(trace);
    WatchIngest(w, setup, trace);
    CHECK_FALSE(w.items[0].has_value);
    CHECK(w.items[0].count == 0);
}

TEST_CASE("workspace XML round trip keeps the signals, a signal gone from the databases stays listed")
{
    Setup setup;
    AddDb(setup);
    WatchWindow w;
    Add(w, setup, "Engine.Gear");
    w.items.push_back({.network = "Net", .raw_id = 291, .signal = "Gone"});
    pugi::xml_document doc;
    pugi::xml_node el = doc.append_child("watchwindow");
    WatchSaveXml(w, el);
    WatchWindow q;
    WatchLoadXml(q, el);
    REQUIRE(q.items.size() == 2);
    CHECK(q.items[0].network == "Net");
    CHECK(q.items[0].raw_id == 291);
    CHECK(q.items[0].signal == "Gear");
    Trace trace;
    WatchIngest(q, setup, trace);
    CHECK(q.items[0].sig != nullptr);
    CHECK(q.items[1].sig == nullptr);
}

TEST_CASE("right-click on a watch row: Copy Value puts the shown value on the clipboard")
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
        AddDb(app.setup);
        const WorkspaceTab& tab = WorkspaceAddTab(app.workspace);
        WatchWindow& w = app.watch_windows[tab.uid];
        w.open = true;
        Add(w, app.setup, "Engine.Speed");
        EngineFrame(app.trace, 0xB0, 0x36, 1);
        const auto frame = [&]
        {
            ImGui::NewFrame();
            WatchIngest(w, app.setup, app.trace);
            DrawWatchWindow(app, tab, w);
            ImGui::EndFrame();
        };
        frame();
        frame();
        REQUIRE(w.items[0].has_value);
        // The row's Selectable is the signal's name under PushID(0) in the "##watch" table of the window.
        ImGuiWindow* win = nullptr;
        for (ImGuiWindow* candidate : ImGui::GetCurrentContext()->Windows)
        {
            if (std::string_view(candidate->Name).starts_with("Watch") && !candidate->ParentWindow)
            {
                win = candidate;
            }
        }
        REQUIRE(win != nullptr);
        const int row = 0;
        const ImGuiID table = ImHashStr("##watch", 0, win->ID);
        const ImGuiID id = ImHashStr("Engine.Speed", 0, ImHashData(&row, sizeof row, table));
        bool hovered = false;
        for (float y = win->Pos.y; !hovered && y < win->Pos.y + win->Size.y; y += 3.0f)
        {
            io.AddMousePosEvent(win->Pos.x + 40.0f, y);
            frame();
            hovered = ImGui::GetCurrentContext()->HoveredId == id;
        }
        REQUIRE(hovered);
        io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        frame();
        frame();
        ImGuiContext& g = *ImGui::GetCurrentContext();
        REQUIRE(g.OpenPopupStack.Size == 1);
        REQUIRE(g.OpenPopupStack[0].Window != nullptr);
        ImGui::SetClipboardText("");
        ImGui::ActivateItemByID(ImHashStr("Copy Value", 0, g.OpenPopupStack[0].Window->ID));
        frame();
        frame();
        const std::string copied = ImGui::GetClipboardText();
        CHECK_FALSE(copied.empty());
        CHECK(copied == CanSignalFormat(*w.items[0].sig, w.items[0].value)); // 0x36B0 * 0.25 rpm
    }
    ImGui::DestroyContext();
}

TEST_CASE("the window draws headless: values, a value-table name and an unresolved row")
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
        AddDb(app.setup);
        const WorkspaceTab& tab = WorkspaceAddTab(app.workspace);
        WatchWindow& w = app.watch_windows[tab.uid];
        w.open = true;
        Add(w, app.setup, "Engine.Speed");
        Add(w, app.setup, "Engine.Gear");
        w.items.push_back({.network = "Net", .raw_id = 291, .signal = "Gone"});
        EngineFrame(app.trace, 0xB0, 0x36, 1);
        EngineFrame(app.trace, 0xA0, 0x0F, 0);
        for (int i = 0; i < 3; ++i)
        {
            ImGui::NewFrame();
            WatchIngest(w, app.setup, app.trace);
            DrawWatchWindow(app, tab, w);
            ImGui::EndFrame();
        }
        CHECK(w.items[1].changed);
        CHECK(w.items[2].sig == nullptr);
    }
    ImGui::DestroyContext();
}
