#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>

#include <imgui.h>
#include <imgui_internal.h> // FindWindowByName, ActivateItemByID

#include "app.h"
#include "ui_test.h"
#include "ui/script_window.h"
#include "ui/workspace_tabs.h"

// No python_init: the console is a plain mutex + vector, and PythonPoll only joins a finished
// worker, so the window draws without an interpreter.
static void DrawFrame(App& app, const WorkspaceTab& tab)
{
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize({800, 600});
    DrawScriptWindow(app, app.script, tab);
    ImGui::EndFrame();
}

static void Key(ImGuiKey key, bool down)
{
    ImGui::GetIO().AddKeyEvent(key, down);
}

TEST_CASE("the console text box shows the runs joined, clears with the console, and copies")
{
    const UiTest ui;
    App app;
    const WorkspaceTab tab{.title = "Script", .uid = 1};

    PythonConsoleAppend(app.python, "hello\n", false);
    PythonConsoleAppend(app.python, "boom\n", true);
    DrawFrame(app, tab);
    DrawFrame(app, tab);
    CHECK(app.script.console_text == "hello\nboom\n");

    SUBCASE("Clear empties the box")
    {
        PythonConsoleClear(app.python);
        DrawFrame(app, tab);
        CHECK(app.script.console_text.empty());
    }

    SUBCASE("Ctrl+A, Ctrl+C in the focused box copies the output")
    {
        ImGuiWindow* win = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Python Script").c_str());
        REQUIRE(win != nullptr);
        ImGui::ActivateItemByID(win->GetID("##console"));
        DrawFrame(app, tab); // activation is processed when the item is drawn again
        DrawFrame(app, tab); // the active box requests its Ctrl+A / Ctrl+C routes; granted a frame later
        ImGui::SetClipboardText("");
        for (const ImGuiKey key : {ImGuiKey_A, ImGuiKey_C})
        {
            Key(ImGuiMod_Ctrl, true);
            Key(key, true);
            DrawFrame(app, tab);
            Key(key, false);
            Key(ImGuiMod_Ctrl, false);
            DrawFrame(app, tab);
        }
        CHECK(std::string(ImGui::GetClipboardText()) == "hello\nboom\n");
    }
}
