#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>

#include <imgui.h>
#include <imgui_internal.h> // FindWindowByName, HoveredIdPreviousFrame

#include "app.h"
#include "ui/main_menu.h"
#include "ui_test.h"

TEST_CASE("open recent keeps 8 unique paths, newest first")
{
    MainMenu menu;
    for (int i = 0; i < 10; ++i)
    {
        MenuAddRecent(menu, "/w/" + std::to_string(i) + ".kraken");
    }
    MenuAddRecent(menu, "/w/5.kraken");
    REQUIRE(menu.recent_files.size() == kMaxRecentFiles);
    CHECK(menu.recent_files[0] == "/w/5.kraken");
    CHECK(menu.recent_files[1] == "/w/9.kraken");
    CHECK(menu.recent_files.back() == "/w/2.kraken"); // 0 and 1 fell off
}

static void Frame(App& app)
{
    ImGui::NewFrame();
    DrawMainMenu(app);
    ImGui::EndFrame();
}

// Presses chord for one frame (routes are resolved from the previous frame, so warm up first).
static void Press(App& app, ImGuiKeyChord chord)
{
    ImGuiIO& io = ImGui::GetIO();
    const auto key = static_cast<ImGuiKey>(chord & ~ImGuiMod_Mask_);
    for (bool down : {true, false})
    {
        for (ImGuiKey mod : {ImGuiMod_Ctrl, ImGuiMod_Shift, ImGuiMod_Alt})
        {
            if (chord & mod)
            {
                io.AddKeyEvent(mod, down);
            }
        }
        io.AddKeyEvent(key, down);
        Frame(app);
    }
}

TEST_CASE("shortcuts of mainwindow.cpp trigger their commands")
{
    const UiTest ui;
    {
        App app;
        Frame(app);

        Press(app, ImGuiKey_F5);
        CHECK(MenuTake(app.menu, Command::kMeasurementStart));
        CHECK_FALSE(MenuTake(app.menu, Command::kMeasurementStart)); // taken once

        app.measuring = true; // Start and Setup are disabled while measuring
        Press(app, ImGuiKey_F5);
        Press(app, ImGuiMod_Ctrl | ImGuiMod_Alt | ImGuiKey_S);
        CHECK_FALSE(MenuTake(app.menu, Command::kMeasurementStart));
        CHECK_FALSE(MenuTake(app.menu, Command::kSetup));
        Press(app, ImGuiMod_Shift | ImGuiKey_F5);
        CHECK(MenuTake(app.menu, Command::kMeasurementStop));

        Press(app, ImGuiMod_Ctrl | ImGuiKey_R);
        CHECK(app.menu.record_armed);
        Press(app, ImGuiMod_Ctrl | ImGuiKey_R);
        CHECK_FALSE(app.menu.record_armed);

        Press(app, ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_S);
        CHECK(MenuTake(app.menu, Command::kWorkspaceSaveAs));
        CHECK_FALSE(MenuTake(app.menu, Command::kWorkspaceSave));
        Press(app, ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_B);
        CHECK(MenuTake(app.menu, Command::kStandaloneGraph));

        const BusMessage message{.id = 0x123};
        TraceAppend(app.trace, {&message, 1});
        Press(app, ImGuiKey_Escape);
        CHECK(TraceSize(app.trace) == 0);
        CHECK(MenuTake(app.menu, Command::kTraceClear));

        Press(app, ImGuiMod_Alt | ImGuiKey_F4);
        CHECK(app.quit);
    }
}

// Moves the mouse along the control bar until the item with id is hovered, then clicks it.
// Disabled items are hovered too (ImGui sets HoveredId for their tooltips) but ignore the click.
static bool ClickControlBar(App& app, const char* id, const char* inner = nullptr)
{
    ImGuiIO& io = ImGui::GetIO();
    ImGuiWindow* bar = ImGui::FindWindowByName("##control_bar");
    REQUIRE(bar != nullptr);
    const ImGuiID target = inner == nullptr ? bar->GetID(id) : ImHashStr(inner, 0, bar->GetID(id));
    for (float y = bar->Pos.y + 2.0f; y < bar->Pos.y + bar->Size.y; y += 8.0f)
    {
        for (float x = bar->Pos.x + 2.0f; x < bar->Pos.x + bar->Size.x; x += 6.0f)
        {
            io.AddMousePosEvent(x, y);
            Frame(app);
            if (ImGui::GetCurrentContext()->HoveredIdPreviousFrame == target)
            {
                io.AddMouseButtonEvent(0, true);
                Frame(app);
                io.AddMouseButtonEvent(0, false);
                Frame(app);
                return true;
            }
        }
    }
    return false;
}

TEST_CASE("control bar buttons trigger their commands, also when it wraps")
{
    const UiTest ui;
    ImGuiIO& io = ImGui::GetIO();
    for (float width : {1280.0f, 400.0f})
    {
        CAPTURE(width);
        io.DisplaySize = {width, 800};
        App app;
        Frame(app);
        Frame(app); // the bar takes last frame's content height

        const ImGuiWindow* bar = ImGui::FindWindowByName("##control_bar");
        const float height = bar->Size.y;
        if (width < 500.0f)
        {
            CHECK(height > ImGui::GetFrameHeight() * 2.0f); // wrapped onto more rows
        }

        // Icon + text buttons: the id is "##icon_text" under the label.
        REQUIRE(ClickControlBar(app, "Open", "##icon_text"));
        CHECK(MenuTake(app.menu, Command::kWorkspaceOpen));
        CHECK(app.menu.pending.none()); // nothing else fired while the mouse moved
        REQUIRE(ClickControlBar(app, "Save", "##icon_text"));
        CHECK(MenuTake(app.menu, Command::kWorkspaceSave));

        // The Start pill is taller than a normal frame, so the bar is too.
        CHECK(height > ImGui::GetFrameHeight() + 8.0f);
        REQUIRE(ClickControlBar(app, "Release the Kraken", "##icon_text"));
        CHECK(MenuTake(app.menu, Command::kMeasurementStart));

        REQUIRE(ClickControlBar(app, "Record", "##icon_text"));
        CHECK(app.menu.record_armed);
        CHECK(MenuTake(app.menu, Command::kRecord));

        REQUIRE(ClickControlBar(app, "Setup Interface...", "##icon_text"));
        CHECK(MenuTake(app.menu, Command::kSetup));
        REQUIRE(ClickControlBar(app, "Replay", "##icon_text"));
        CHECK(MenuTake(app.menu, Command::kNewReplayView));
        REQUIRE(ClickControlBar(app, "DBC Editor", "##icon_text"));
        CHECK(MenuTake(app.menu, Command::kNewDbcEditor));
        REQUIRE(ClickControlBar(app, "Convert", "##icon_text"));
        CHECK(MenuTake(app.menu, Command::kConvert));
        app.measuring = true; // disabled like the menu item while measuring (still hovered)
        REQUIRE(ClickControlBar(app, "Setup Interface...", "##icon_text"));
        CHECK_FALSE(MenuTake(app.menu, Command::kSetup));
    }
}


TEST_CASE("shortcuts: chord names parse back, user overrides win, labels find commands")
{
    const UiTest ui;
    CHECK(ChordParse("Ctrl+Shift+T") == (ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_T));
    CHECK(ChordParse("F5") == ImGuiKey_F5);
    CHECK(ChordParse("None") == ImGuiKey_None);
    CHECK(ChordParse("") == ImGuiKey_None);
    CHECK(ChordParse("Ctrl+Nope") == -1);
    CHECK(ChordParse("Bogus+T") == -1);
    for (const int chord : {ImGuiMod_Ctrl | ImGuiKey_R, ImGuiMod_Alt | ImGuiKey_F4, ImGuiMod_Ctrl | ImGuiMod_Alt | ImGuiKey_S, int{ImGuiKey_Escape}})
    {
        CHECK(ChordParse(ChordName(chord)) == chord);
    }
    MainMenu menu;
    CHECK(CommandChord(menu, Command::kNewTraceView) == (ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_T));
    menu.chords[static_cast<std::size_t>(Command::kNewTraceView)] = ImGuiMod_Ctrl | ImGuiKey_K;
    CHECK(CommandChord(menu, Command::kNewTraceView) == (ImGuiMod_Ctrl | ImGuiKey_K));
    CHECK(std::string(CommandShortcut(menu, Command::kNewTraceView)) == "Ctrl+K");
    menu.chords[static_cast<std::size_t>(Command::kNewTraceView)] = ImGuiKey_None;
    CHECK(std::string(CommandShortcut(menu, Command::kNewTraceView)).empty());
    CHECK(CommandByLabel("Tab") == Command::kNewTraceView);
    CHECK(CommandByLabel("Graph View") == Command::kNewGraphView); // not the "##widget" one
    CHECK(CommandByLabel("Nope") == Command::kCount);
}

TEST_CASE("shortcuts: every capturable key round-trips through chord_name / chord_parse with any modifiers")
{
    const UiTest ui;
    int checked = 0;
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k)
    {
        const auto key = static_cast<ImGuiKey>(k);
        const bool modifier = (key >= ImGuiKey_LeftCtrl && key <= ImGuiKey_RightSuper) || key >= ImGuiKey_ReservedForModCtrl;
        const bool mouse = key >= ImGuiKey_MouseLeft && key <= ImGuiKey_MouseWheelY;
        if (modifier || mouse) // ChordCapture never returns these
        {
            continue;
        }
        for (const int mods : {0, int{ImGuiMod_Ctrl}, ImGuiMod_Ctrl | ImGuiMod_Shift, ImGuiMod_Alt | ImGuiMod_Super,
                               ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiMod_Alt | ImGuiMod_Super})
        {
            const int chord = mods | k;
            const std::string name = ChordName(chord);
            INFO("key ", k, " name '", name, "'");
            CHECK(ChordParse(name) == chord); // what Settings writes to the ini must read back
            ++checked;
        }
    }
    CHECK(checked > 400);
    CHECK(ChordParse("Shift+Ctrl+T") == (ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_T)); // any modifier order
    CHECK(ChordParse("Ctrl+") == -1);
    CHECK(ChordParse("+T") == -1);
    CHECK(ChordParse("Ctrl+Ctrl+T") == (ImGuiMod_Ctrl | ImGuiKey_T));
    CHECK(ChordParse("ctrl+t") == -1); // case matters, as GetKeyName spells them
}
