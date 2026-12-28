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
    InkState s;
    Frame();
    const ImGuiKey code[] = {ImGuiKey_I, ImGuiKey_N, ImGuiKey_K};
    // "in", then "i" again: a new attempt from its first letter.
    for (ImGuiKey k : {ImGuiKey_I, ImGuiKey_N})
    {
        ImGui::GetIO().AddKeyEvent(k, true);
        ImGui::NewFrame();
        InkFrame(s);
        ImGui::EndFrame();
        ImGui::GetIO().AddKeyEvent(k, false);
        Frame();
    }
    CHECK(s.typed == 2);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_I, true);
    ImGui::NewFrame();
    InkFrame(s);
    ImGui::EndFrame();
    ImGui::GetIO().AddKeyEvent(ImGuiKey_I, false);
    Frame();
    CHECK(s.typed == 1);
    CHECK_FALSE(InkActive(s));

    for (ImGuiKey k : code)
    {
        ImGui::GetIO().AddKeyEvent(k, true);
        ImGui::NewFrame();
        InkFrame(s);
        ImGui::EndFrame();
        ImGui::GetIO().AddKeyEvent(k, false);
        Frame();
    }
    CHECK(InkActive(s));
    CHECK(s.blobs.size() == 12);
    CHECK(s.tentacles.size() == 5);
    // 60 fps: gone after kInkLife + 0.5 s.
    for (int i = 0; i < static_cast<int>((kInkLife + 1.0f) * 60.0f); ++i)
    {
        ImGui::NewFrame();
        InkFrame(s);
        ImGui::EndFrame();
    }
    CHECK_FALSE(InkActive(s));
    CHECK(s.blobs.empty());
    CHECK(s.tentacles.empty());
}
