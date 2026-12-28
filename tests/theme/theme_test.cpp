#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include <imgui.h>

#include "ui_test.h"

// Expected colors are the Kraken palette hex values (abyss / shallow water).
static bool IsRgb(const ImVec4& color, unsigned hex)
{
    return ImGui::ColorConvertFloat4ToU32(color) == ImGui::ColorConvertFloat4ToU32(
               {((hex >> 16) & 0xff) / 255.0f, ((hex >> 8) & 0xff) / 255.0f, (hex & 0xff) / 255.0f, 1.0f});
}

TEST_CASE("themes and embedded fonts")
{
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    const ThemeFonts fonts = ThemeLoadFonts(15.0f);
    REQUIRE(fonts.ui != nullptr);
    REQUIRE(fonts.mono != nullptr);
    CHECK(io.Fonts->Fonts.Size == 2);
    // Glyphs are rasterised on demand in 1.92: a frame proves the compressed data decodes.
    io.DisplaySize = {800, 600};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ImGui::NewFrame();
    CHECK(ImGui::CalcTextSize("0x7FF").x > 0.0f);
    ImGui::PushFont(fonts.mono, 0.0f);
    CHECK(ImGui::CalcTextSize("i").x == doctest::Approx(ImGui::CalcTextSize("W").x));
    ImGui::PopFont();
    // T87b: ≈ (U+2248, only in Noto Sans Mono) and the squid U+1F991 (no emoji font) were drawn as U+FFFD.
    for (ImFont* font : {fonts.ui, fonts.mono})
    {
        ImFontBaked* baked = font->GetFontBaked(15.0f);
        const ImFontGlyph* approx = baked->FindGlyphNoFallback(0x2248);
        REQUIRE(approx != nullptr);
        CHECK(approx->Visible);
        const ImFontGlyph* squid = baked->FindGlyphNoFallback(0x1F991);
        REQUIRE(squid != nullptr);
        CHECK(squid->Visible);
        CHECK(squid->AdvanceX == doctest::Approx(15.0f));
        CHECK(baked->FindGlyphNoFallback(0x1F419) == nullptr); // octopus: still nobody's
    }
    CHECK(ImGui::CalcTextSize("\xF0\x9F\xA6\x91").x == doctest::Approx(15.0f)); // UTF-8 squid: one glyph, one em
    ImGui::EndFrame();

    const ImVec4* colors = ImGui::GetStyle().Colors;
    ThemeApply(true);
    CHECK(IsRgb(colors[ImGuiCol_WindowBg], 0x0a1f26));
    CHECK(IsRgb(colors[ImGuiCol_Text], 0xd8f3ef));
    CHECK(IsRgb(colors[ImGuiCol_TableRowBg], 0x061418));
    CHECK(IsRgb(colors[ImGuiCol_TabSelectedOverline], 0x19d3c5));
    CHECK(IsRgb(colors[ImGuiCol_CheckMark], 0x19d3c5));

    ThemeApply(false);
    CHECK(IsRgb(colors[ImGuiCol_WindowBg], 0xf3eee2));
    CHECK(IsRgb(colors[ImGuiCol_Text], 0x0b2a30));
    CHECK(IsRgb(colors[ImGuiCol_TabSelectedOverline], 0x08727c));
    CHECK(ImGui::GetStyle().FrameRounding == 4.0f);
    CHECK(ImGui::GetStyle().DockingSeparatorSize == 4.0f);
    ImGui::DestroyContext();
}

TEST_CASE("kraken app icon rasterises teal on transparent")
{
    std::vector<unsigned char> rgba;
    REQUIRE(ThemeAppIcon(rgba));
    REQUIRE(rgba.size() == 64u * 64u * 4u);
    CHECK(rgba[3] == 0); // top-left corner is transparent
    const unsigned char* head = &rgba[(12 * 64 + 32) * 4]; // top of the mantle, above the spots and shading: #19D3C5
    CHECK(head[0] == 0x19);
    CHECK(head[1] == 0xd3);
    CHECK(head[2] == 0xc5);
    CHECK(head[3] == 255);
}

// WCAG 2 relative luminance of an ImU32 colour, and the contrast ratio of two colours.
static double Luminance(unsigned u32)
{
    const ImVec4 color = ImGui::ColorConvertU32ToFloat4(u32);
    const auto lin = [](float channel) { return channel <= 0.03928f ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4); };
    return 0.2126 * lin(color.x) + 0.7152 * lin(color.y) + 0.0722 * lin(color.z);
}

static double Contrast(unsigned color_a, unsigned color_b)
{
    const double luminance_a = Luminance(color_a);
    const double luminance_b = Luminance(color_b);
    return (std::max(luminance_a, luminance_b) + 0.05) / (std::min(luminance_a, luminance_b) + 0.05);
}

TEST_CASE("status text colours follow the theme and stay readable")
{
    const UiTest ui;
    const ThemeText all[] = {ThemeText::kError, ThemeText::kWarn, ThemeText::kRec};
    unsigned dark[3];
    ThemeApply(true);
    const unsigned dark_bg = ImGui::GetColorU32(ImGuiCol_WindowBg);
    for (int i = 0; i < 3; ++i)
    {
        dark[i] = ThemeTextColor(all[i]);
        CAPTURE(i);
        CHECK(Contrast(dark[i], dark_bg) >= 3.0);
    }
    CHECK(ThemeTextColor(ThemeText::kRec) == ThemeU32(ThemeStopButton().text));
    CHECK(ThemeSignalColor(0) == ThemeU32(0x19d3c5)); // teal first
    CHECK(ThemeSignalColor(8) == ThemeSignalColor(0));

    ThemeApply(false);
    const unsigned light_bg = ImGui::GetColorU32(ImGuiCol_WindowBg);
    for (int i = 0; i < 3; ++i)
    {
        CAPTURE(i);
        CHECK(ThemeTextColor(all[i]) != dark[i]);
        CHECK(Contrast(ThemeTextColor(all[i]), light_bg) >= 3.0);
    }
    CHECK(ThemeSignalColor(0) == ThemeU32(0x08727c));
    CHECK(ThemeSignalColorRemap(ThemeU32(0x19d3c5)) == ThemeU32(0x08727c)); // dark slot 0 -> light slot 0
    CHECK(ThemeSignalColorRemap(0xFF4AA8E0u) == 0xFF4AA8E0u);                 // own colours stay

    // Hints, accent text/lines and field borders stay readable in both themes (GUI test F3-F5).
    for (const bool is_dark : {true, false})
    {
        CAPTURE(is_dark);
        ThemeApply(is_dark);
        const unsigned background = ImGui::GetColorU32(ImGuiCol_WindowBg);
        const unsigned popup = ImGui::GetColorU32(ImGuiCol_PopupBg);
        CHECK(Contrast(ImGui::GetColorU32(ImGuiCol_TextDisabled), background) >= 4.5);
        CHECK(Contrast(ImGui::GetColorU32(ImGuiCol_TextDisabled), popup) >= 4.5);
        CHECK(Contrast(ImGui::GetColorU32(ImGuiCol_CheckMark), ImGui::GetColorU32(ImGuiCol_FrameBg)) >= 3.0);
        for (unsigned i = 0; i < 8; ++i)
        {
            CAPTURE(i);
            CHECK(Contrast(ThemeSignalColor(i), popup) >= 3.0); // the plot bg is deep, as dark as the popup
        }
        if (!is_dark)
        {
            CHECK(ImGui::GetStyle().FrameBorderSize > 0.0f);
            CHECK(Contrast(ImGui::GetColorU32(ImGuiCol_Border), popup) >= 3.0);
        }
    }
    CHECK(Contrast(ThemeU32(0x000000), ThemeU32(0xffffff)) == doctest::Approx(21.0));
}
