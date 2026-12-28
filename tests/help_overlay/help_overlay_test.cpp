#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>

#include <imgui.h>
#include <imgui_internal.h> // LogToBuffer, GImGui->LogBuffer
#include <misc/cpp/imgui_stdlib.h>

#include "ui/help_overlay.h"
#include "ui/main_menu.h"
#include "ui_test.h"

namespace
{

std::string field;

// One frame: a window with a text field (focused when focus_field), then the overlay.
// Returns everything the frame rendered as text.
std::string Frame(bool focus_field = false)
{
    ImGui::NewFrame();
    ImGui::LogToBuffer();
    ImGui::Begin("host");
    if (focus_field)
    {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::InputText("##field", &field);
    ImGui::End();
    DrawHelpOverlay(MainMenu{});
    std::string text = GImGui->LogBuffer.c_str();
    ImGui::LogFinish();
    ImGui::EndFrame();
    return text;
}

void Type(ImWchar character)
{
    ImGui::GetIO().AddInputCharacter(character);
}

} // namespace

TEST_CASE("? opens the shortcut overlay, Esc and ? close it, text fields keep their ?")
{
    const UiTest ui;
    ImGuiIO& io = ImGui::GetIO();
    {
        Frame();
        CHECK_FALSE(HelpOverlayIsOpen());

        Type('?');
        std::string text = Frame();
        REQUIRE(HelpOverlayIsOpen());
        text += Frame();
        for (Command cmd : {Command::kMeasurementStart, Command::kMeasurementStop, Command::kRecord, Command::kFindSignal})
        {
            const std::string keys = CommandShortcut(MainMenu{}, cmd);
            REQUIRE_FALSE(keys.empty());
            CHECK_MESSAGE(text.find(keys) != std::string::npos, keys);
            CHECK_MESSAGE(text.find(CommandLabel(cmd)) != std::string::npos, CommandLabel(cmd));
        }
        CHECK(text.find("Shift+F5") != std::string::npos); // Stop Measurement
        CHECK(text.find("gg / G") != std::string::npos);   // vim table

        io.AddKeyEvent(ImGuiKey_Escape, true);
        Frame();
        io.AddKeyEvent(ImGuiKey_Escape, false);
        Frame();
        CHECK_FALSE(HelpOverlayIsOpen());

        Type('?'); // toggles
        Frame();
        REQUIRE(HelpOverlayIsOpen());
        Type('?');
        Frame();
        Frame();
        CHECK_FALSE(HelpOverlayIsOpen());

        // With a text field active the ? is typed into it.
        Frame(true); // focus lands a frame later, io.WantTextInput one more after that
        Frame();
        Frame();
        REQUIRE(io.WantTextInput);
        Type('?');
        Frame();
        Frame();
        CHECK_FALSE(HelpOverlayIsOpen());
        CHECK(field == "?");
    }
}
