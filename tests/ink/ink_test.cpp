// ui/ink: typing "ink" splats ink; it is gone after kInkLife seconds; a wrong key resets.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ui/ink.h"
#include "ui_test.h"

namespace
{

void Frame()
{
    ImGui::NewFrame();
    ImGui::EndFrame();
}

} // namespace

TEST_CASE("typing ink triggers the ink, a wrong key resets the sequence, the ink fades out")
{
    UiTest ui;
    InkState ink;
    Frame();
    const ImGuiKey code[] = {ImGuiKey_I, ImGuiKey_N, ImGuiKey_K};
    // "in", then "i" again: a new attempt from its first letter.
    for (ImGuiKey k : {ImGuiKey_I, ImGuiKey_N})
    {
        ImGui::GetIO().AddKeyEvent(k, true);
        ImGui::NewFrame();
        InkFrame(ink);
        ImGui::EndFrame();
        ImGui::GetIO().AddKeyEvent(k, false);
        Frame();
    }
    CHECK(ink.typed == 2);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_I, true);
    ImGui::NewFrame();
    InkFrame(ink);
    ImGui::EndFrame();
    ImGui::GetIO().AddKeyEvent(ImGuiKey_I, false);
    Frame();
    CHECK(ink.typed == 1);
    CHECK_FALSE(InkActive(ink));

    for (ImGuiKey key : code)
    {
        ImGui::GetIO().AddKeyEvent(key, true);
        ImGui::NewFrame();
        InkFrame(ink);
        ImGui::EndFrame();
        ImGui::GetIO().AddKeyEvent(key, false);
        Frame();
    }
    CHECK(InkActive(ink));
    CHECK(ink.blobs.size() == 12);
    CHECK(ink.tentacles.size() == 5);
    // 60 fps: gone after kInkLife + 0.5 s.
    for (int i = 0; i < static_cast<int>((kInkLife + 1.0f) * 60.0f); ++i)
    {
        ImGui::NewFrame();
        InkFrame(ink);
        ImGui::EndFrame();
    }
    CHECK_FALSE(InkActive(ink));
    CHECK(ink.blobs.empty());
    CHECK(ink.tentacles.empty());
}
