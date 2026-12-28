#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include <string>
#include <string_view>
#include <imgui.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>
#include "ui_test.h"

// The right-click menu every std::string text field gets from src/imgui_stdlib.cpp.
namespace
{

struct Field
{
    std::string text = "hello world";
    std::string ro = "read only";
    bool edited = false;
    void Draw()
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({400, 300});
        ImGui::Begin("Form");
        edited = ImGui::InputText("##field", &text);
        ImGui::InputTextMultiline("##log", &ro, ImVec2(300, 100), ImGuiInputTextFlags_ReadOnly);
        ImGui::End();
        ImGui::EndFrame();
    }
};

// Right-click the item whose id is `id` (found by its rect) and run `item` of the menu that opens.
void MenuPick(Field& field, const char* window_item, const char* item)
{
    ImGuiIO& io = ImGui::GetIO();
    const ImGuiWindow* window = ImGui::FindWindowByName("Form");
    REQUIRE(window != nullptr);
    const ImGuiID id = ImHashStr(window_item, 0, window->ID);
    // Sweep down the form until that item is hovered, then right-click it.
    bool hovered = false;
    for (float y = window->Pos.y + 2.0f; !hovered && y < window->Pos.y + window->Size.y; y += 4.0f)
    {
        io.AddMousePosEvent(window->Pos.x + 50.0f, y);
        field.Draw();
        hovered = ImGui::GetCurrentContext()->HoveredId == id; // of the frame just drawn, not the one before
    }
    REQUIRE(hovered);
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    field.Draw();
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    field.Draw();
    field.Draw();
    ImGuiContext& context = *ImGui::GetCurrentContext();
    REQUIRE(context.OpenPopupStack.Size == 1);
    REQUIRE(context.OpenPopupStack[0].Window != nullptr);
    ImGui::ActivateItemByID(ImHashStr(item, 0, context.OpenPopupStack[0].Window->ID));
    field.Draw();
    field.Draw();
}

} // namespace

TEST_CASE("right-click menu: copy / paste / cut the whole text of a field that is not being edited")
{
    const UiTest ui;
    Field field;
    field.Draw();
    ImGui::SetClipboardText("");
    MenuPick(field, "##field", "Copy");
    CHECK(std::string_view(ImGui::GetClipboardText()) == "hello world");
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);

    ImGui::SetClipboardText("pasted");
    MenuPick(field, "##field", "Paste");
    CHECK(field.text == "pasted"); // no selection, not editing: the whole text is replaced
    field.Draw();

    MenuPick(field, "##field", "Cut");
    CHECK(field.text.empty());
    CHECK(std::string_view(ImGui::GetClipboardText()) == "pasted");
}

TEST_CASE("right-click menu: a read-only field copies, Paste and Cut are disabled")
{
    const UiTest ui;
    Field field;
    field.Draw();
    ImGui::SetClipboardText("");
    MenuPick(field, "##log", "Copy");
    CHECK(std::string_view(ImGui::GetClipboardText()) == "read only");
    ImGui::SetClipboardText("x");
    MenuPick(field, "##log", "Paste"); // disabled item: nothing happens, the menu stays
    CHECK(field.ro == "read only");
}

TEST_CASE("right-click menu: Select All activates the field with everything selected")
{
    const UiTest ui;
    Field field;
    field.Draw();
    MenuPick(field, "##field", "Select All");
    for (int i = 0; i < 3; ++i)
    {
        field.Draw();
    }
    const ImGuiWindow* window = ImGui::FindWindowByName("Form");
    const ImGuiID id = ImHashStr("##field", 0, window->ID);
    ImGuiInputTextState* state = ImGui::GetInputTextState(id);
    REQUIRE(state != nullptr);
    CHECK(ImGui::GetCurrentContext()->ActiveId == id);
    CHECK(state->HasSelection());
    CHECK(std::abs(state->GetSelectionEnd() - state->GetSelectionStart()) == static_cast<int>(field.text.size()));
}
