#include "ui/theme.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h> // ThemeOsPrefersDark: registry
#endif

#include <GLFW/glfw3.h>
#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h> // ThemeApply: the title bar
#include <dwmapi.h>
#endif
#include <imgui.h>
#include <imgui_internal.h> // ImFontLoader, atlas packing
#include <implot.h>
#include <nanosvg.h>
#include <nanosvgrast.h>

#include "NotoSans.h"
#include "NotoSansMono.h"
#include "kraken_svg.inc"

// 0xRRGGBB -> ImVec4 with alpha
static ImVec4 Rgb(unsigned hex, float alpha = 1.0f)
{
    ImVec4 color = ImGui::ColorConvertU32ToFloat4(ThemeU32(hex));
    color.w = alpha;
    return color;
}

// A font source with one glyph, U+1F991 (squid), drawn from kraken.svg's alpha so it takes the text
// colour: no colour-emoji font here, and stb_truetype could not render one anyway.
static bool SquidContains(ImFontAtlas*, ImFontConfig*, ImWchar codepoint)
{
    return codepoint == kThemeSquidCodepoint;
}

static bool SquidLoad(ImFontAtlas* atlas, ImFontConfig* src, ImFontBaked* baked, void*, ImWchar codepoint, ImFontGlyph* out_glyph, float* out_advance_x)
{
    if (codepoint != kThemeSquidCodepoint)
    {
        return false;
    }
    const float size = baked->Size; // square, one em
    if (out_advance_x != nullptr)
    {
        *out_advance_x = size;
        return true;
    }
    const float density = src->RasterizerDensity * baked->RasterizerDensity;
    const int pixels = std::max(1, static_cast<int>(size * density + 0.5f));
    std::vector<unsigned char> rgba;
    const ImFontAtlasRectId id = ThemeAppIcon(rgba, pixels) ? ImFontAtlasPackAddRect(atlas, pixels, pixels) : ImFontAtlasRectId_Invalid;
    if (id == ImFontAtlasRectId_Invalid)
    {
        return false;
    }
    std::vector<unsigned char> alpha(static_cast<std::size_t>(pixels) * static_cast<std::size_t>(pixels));
    for (std::size_t i = 0; i < alpha.size(); ++i)
    {
        alpha[i] = rgba[i * 4 + 3];
    }
    const float top = static_cast<float>(IM_ROUND(baked->Ascent)) - size * 0.85f; // sits on the baseline like a capital
    *out_glyph = {};
    out_glyph->Codepoint = codepoint;
    out_glyph->AdvanceX = size;
    out_glyph->X0 = 0.0f;
    out_glyph->Y0 = top;
    out_glyph->X1 = static_cast<float>(pixels) / density;
    out_glyph->Y1 = top + static_cast<float>(pixels) / density;
    out_glyph->Visible = true;
    out_glyph->PackId = id;
    ImFontAtlasBakedSetFontGlyphBitmap(atlas, baked, src, out_glyph, ImFontAtlasPackGetRect(atlas, id), alpha.data(), ImTextureFormat_Alpha8, pixels);
    return true;
}

static const ImFontLoader* SquidLoader()
{
    static const ImFontLoader kLoader = []
    {
        ImFontLoader loader;
        loader.Name = "kraken squid";
        loader.FontSrcContainsGlyph = SquidContains;
        loader.FontBakedLoadGlyph = SquidLoad;
        return loader;
    }();
    return &kLoader;
}

ThemeFonts ThemeLoadFonts(float size_px)
{
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig plain;
    plain.FontDataOwnedByAtlas = false; // the embedded arrays, used in place
    ImFontConfig merge = plain;
    merge.MergeMode = true;
    const auto add_squid = [&]
    {
        ImFontConfig squid = merge;
        squid.FontLoader = SquidLoader();
        io.Fonts->AddFont(&squid);
    };
    const auto add_ttf = [&](const unsigned char* data, unsigned int size, ImFontConfig config)
    {
        return io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(data), static_cast<int>(size), size_px, &config);
    };
    ImFont* ui = add_ttf(NotoSans_data, NotoSans_size, plain);
    // Noto Sans has no math operators (≈ U+2248 ...): Noto Sans Mono fills in what it lacks.
    add_ttf(NotoSansMono_data, NotoSansMono_size, merge);
    add_squid();
    ImFont* mono = add_ttf(NotoSansMono_data, NotoSansMono_size, plain);
    add_squid();
    return {.ui = ui, .mono = mono};
}

// Both palettes fill every slot through one table so light/dark cannot drift apart.
struct Palette
{
    unsigned text, text_dim, bg, deep, alt, popup, frame, frame_hov, frame_act, title, title_act;
    unsigned button, border, grid, accent, accent_hi, select, select_hov;
    ThemeButton kraken_button, stop_button;
    unsigned text_error, text_warn;
};

// "Abyss": deep blue-teal water, bioluminescent teal accent, sea-foam text.
static constexpr Palette kAbyss = {
    // text_dim >= 4.5:1 on the alternate table row (alt), 7:1 on bg (WCAG AA for the dim info text).
    .text = 0xd8f3ef, .text_dim = 0x7fb0b5, .bg = 0x0a1f26, .deep = 0x061418, .alt = 0x123640,
    .popup = 0x08191e, .frame = 0x10303a, .frame_hov = 0x16414d, .frame_act = 0x1b5260,
    .title = 0x08191e, .title_act = 0x0e2e36, .button = 0x123843, .border = 0x1e4a55,
    .grid = 0x143640, .accent = 0x19d3c5, .accent_hi = 0x5ff0e4, .select = 0x0f6b73,
    .select_hov = 0x14434e,
    .kraken_button = {.fill = 0x0f6b73, .hover = 0x138690, .active = 0x0a4f56, .border = 0xe0a84a, .text = 0xf2fffd},
    .stop_button = {.fill = 0x123843, .hover = 0x3a3434, .active = 0x5a3a30, .border = 0xff7a59, .text = 0xff9a7f},
    .text_error = 0xff7a59, .text_warn = 0xe0a84a,
};

// "Shallow water": pale sand and sea glass, the teal darkened until it reads on white: text_dim and
// accent >= 4.5:1, border >= 3:1 on the popup / field colour (frames get a border here, see ThemeApply).
static constexpr Palette kShallows = {
    .text = 0x0b2a30, .text_dim = 0x566865, .bg = 0xf3eee2, .deep = 0xfdfbf6, .alt = 0xe3efea,
    .popup = 0xfdfbf6, .frame = 0xfdfbf6, .frame_hov = 0xdcf2ee, .frame_act = 0xbfe8e3,
    .title = 0xe6dfcf, .title_act = 0xd6e9e4, .button = 0xe9f1ec, .border = 0x7d948f,
    .grid = 0xd9e3df, .accent = 0x08727c, .accent_hi = 0x055860, .select = 0x19d3c5,
    .select_hov = 0x19d3c5,
    .kraken_button = {.fill = 0x0b6f79, .hover = 0x0e8591, .active = 0x085760, .border = 0xc08a2e, .text = 0xffffff},
    .stop_button = {.fill = 0xfdf3ee, .hover = 0xfbe0d6, .active = 0xf6c4b3, .border = 0xd4502f, .text = 0xb8401f},
    .text_error = 0xc0392b, .text_warn = 0x8a5a00,
};

static void ApplyPalette(ImVec4* colors, bool dark, const Palette& palette)
{
    colors[ImGuiCol_Text] = Rgb(palette.text);
    colors[ImGuiCol_TextDisabled] = Rgb(palette.text_dim);
    colors[ImGuiCol_WindowBg] = Rgb(palette.bg);
    colors[ImGuiCol_ChildBg] = Rgb(palette.bg, 0.0f);
    colors[ImGuiCol_PopupBg] = Rgb(palette.popup);
    colors[ImGuiCol_Border] = Rgb(palette.border);
    colors[ImGuiCol_BorderShadow] = Rgb(0, 0.0f);
    colors[ImGuiCol_FrameBg] = Rgb(palette.frame);
    colors[ImGuiCol_FrameBgHovered] = Rgb(palette.frame_hov);
    colors[ImGuiCol_FrameBgActive] = Rgb(palette.frame_act);
    colors[ImGuiCol_TitleBg] = Rgb(palette.title);
    colors[ImGuiCol_TitleBgActive] = Rgb(palette.title_act);
    colors[ImGuiCol_TitleBgCollapsed] = Rgb(palette.title);
    colors[ImGuiCol_MenuBarBg] = Rgb(palette.title);
    colors[ImGuiCol_ScrollbarBg] = Rgb(palette.bg);
    colors[ImGuiCol_ScrollbarGrab] = Rgb(palette.border);
    colors[ImGuiCol_ScrollbarGrabHovered] = Rgb(palette.accent, 0.6f);
    colors[ImGuiCol_ScrollbarGrabActive] = Rgb(palette.accent);
    colors[ImGuiCol_CheckMark] = Rgb(palette.accent);
    colors[ImGuiCol_SliderGrab] = Rgb(palette.accent);
    colors[ImGuiCol_SliderGrabActive] = Rgb(palette.accent_hi);
    colors[ImGuiCol_Button] = Rgb(palette.button);
    colors[ImGuiCol_ButtonHovered] = Rgb(palette.frame_hov);
    colors[ImGuiCol_ButtonActive] = Rgb(palette.accent, 0.7f);
    // Selection stays translucent in light mode so dark text on it keeps its contrast.
    colors[ImGuiCol_Header] = Rgb(palette.select, dark ? 1.0f : 0.45f);
    colors[ImGuiCol_HeaderHovered] = Rgb(palette.select_hov, dark ? 1.0f : 0.25f);
    colors[ImGuiCol_HeaderActive] = Rgb(palette.accent, dark ? 0.8f : 0.6f);
    colors[ImGuiCol_Separator] = Rgb(palette.border);
    colors[ImGuiCol_SeparatorHovered] = Rgb(palette.accent);
    colors[ImGuiCol_SeparatorActive] = Rgb(palette.accent_hi);
    colors[ImGuiCol_ResizeGrip] = Rgb(palette.border, 0.4f);
    colors[ImGuiCol_ResizeGripHovered] = Rgb(palette.accent, 0.6f);
    colors[ImGuiCol_ResizeGripActive] = Rgb(palette.accent);
    colors[ImGuiCol_InputTextCursor] = Rgb(palette.accent_hi);
    // Selected tab: the lighter field colour under a full accent overline, whether or not the
    // tab bar has focus; unselected tabs stay title-dark.
    colors[ImGuiCol_Tab] = Rgb(palette.title);
    colors[ImGuiCol_TabHovered] = Rgb(palette.frame_hov);
    colors[ImGuiCol_TabSelected] = Rgb(palette.frame_act);
    colors[ImGuiCol_TabSelectedOverline] = Rgb(palette.accent);
    colors[ImGuiCol_TabDimmed] = Rgb(palette.title);
    colors[ImGuiCol_TabDimmedSelected] = Rgb(palette.frame_act);
    colors[ImGuiCol_TabDimmedSelectedOverline] = Rgb(palette.accent);
    colors[ImGuiCol_DockingPreview] = Rgb(palette.accent, 0.5f);
    colors[ImGuiCol_DockingEmptyBg] = Rgb(palette.bg);
    colors[ImGuiCol_PlotLines] = Rgb(palette.accent);
    colors[ImGuiCol_PlotLinesHovered] = Rgb(palette.accent_hi);
    colors[ImGuiCol_PlotHistogram] = Rgb(palette.accent);
    colors[ImGuiCol_PlotHistogramHovered] = Rgb(palette.accent_hi);
    colors[ImGuiCol_TableHeaderBg] = Rgb(palette.title_act);
    colors[ImGuiCol_TableBorderStrong] = Rgb(palette.border);
    colors[ImGuiCol_TableBorderLight] = Rgb(palette.grid);
    colors[ImGuiCol_TableRowBg] = Rgb(palette.deep);
    colors[ImGuiCol_TableRowBgAlt] = Rgb(palette.alt);
    colors[ImGuiCol_TextLink] = Rgb(palette.accent);
    colors[ImGuiCol_TextSelectedBg] = Rgb(palette.accent, 0.35f);
    colors[ImGuiCol_TreeLines] = Rgb(palette.border);
    colors[ImGuiCol_DragDropTarget] = Rgb(palette.accent);
    colors[ImGuiCol_DragDropTargetBg] = Rgb(0, 0.0f);
    colors[ImGuiCol_UnsavedMarker] = Rgb(palette.text);
    colors[ImGuiCol_NavCursor] = Rgb(palette.accent);
    colors[ImGuiCol_NavWindowingHighlight] = Rgb(palette.accent, 0.7f);
    colors[ImGuiCol_NavWindowingDimBg] = Rgb(0x000000, dark ? 0.3f : 0.2f);
    colors[ImGuiCol_ModalWindowDimBg] = Rgb(palette.deep, dark ? 0.55f : 0.25f);
}

// Teal-first qualitative colormaps for graphs: teal, coral, sand gold, sky, violet, kelp, pink, ice.
static constexpr ImU32 kAbyssMap[] = {
    IM_COL32(0x19, 0xd3, 0xc5, 255), IM_COL32(0xff, 0x7a, 0x59, 255), IM_COL32(0xf6, 0xc8, 0x5f, 255),
    IM_COL32(0x7f, 0xb3, 0xff, 255), IM_COL32(0xc3, 0x8b, 0xff, 255), IM_COL32(0x9b, 0xe5, 0x64, 255),
    IM_COL32(0xff, 0x5c, 0x8a, 255), IM_COL32(0xb8, 0xf2, 0xff, 255),
};
static constexpr ImU32 kShallowsMap[] = {
    IM_COL32(0x08, 0x72, 0x7c, 255), IM_COL32(0xe0, 0x5a, 0x38, 255), IM_COL32(0x94, 0x64, 0x00, 255),
    IM_COL32(0x2f, 0x6f, 0xd6, 255), IM_COL32(0x8a, 0x4f, 0xd8, 255), IM_COL32(0x4c, 0x9a, 0x2a, 255),
    IM_COL32(0xd6, 0x33, 0x6c, 255), IM_COL32(0x0b, 0x5f, 0x6a, 255),
};

static void ApplyPlotColormap(bool dark)
{
    if (!ImPlot::GetCurrentContext()) // headless UI tests without ImPlot
    {
        return;
    }
    const char* name = dark ? "Kraken Abyss" : "Kraken Shallows";
    ImPlotColormap map = ImPlot::GetColormapIndex(name);
    if (map == -1)
    {
        map = dark ? ImPlot::AddColormap(name, kAbyssMap, IM_ARRAYSIZE(kAbyssMap))
                   : ImPlot::AddColormap(name, kShallowsMap, IM_ARRAYSIZE(kShallowsMap));
    }
    ImPlot::GetStyle().Colormap = map;
    // Plot area a shade deeper than the window, grid in the palette's grid colour; the rest
    // (axis text, legend, frame) stays ImPlot's auto colours derived from the ImGui style.
    const Palette& palette = dark ? kAbyss : kShallows;
    // Auto-fit leaves 5 % of the Y range free above and below, so a curve at the edge reads as
    // its real peak and not as clipped.
    ImPlot::GetStyle().FitPadding = ImVec2(0.0f, 0.05f);
    ImPlot::GetStyle().Colors[ImPlotCol_PlotBg] = Rgb(palette.deep);
    ImPlot::GetStyle().Colors[ImPlotCol_AxisGrid] = Rgb(palette.border, 0.8f);
}

static const Palette* g_palette = &kAbyss;

ThemeButton ThemeKrakenButton() noexcept
{
    return g_palette->kraken_button;
}

ThemeButton ThemeStopButton() noexcept
{
    return g_palette->stop_button;
}

void ThemePushButton(const ThemeButton& theme_button)
{
    ImGui::PushStyleColor(ImGuiCol_Button, ThemeU32(theme_button.fill));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ThemeU32(theme_button.hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ThemeU32(theme_button.active));
    ImGui::PushStyleColor(ImGuiCol_Border, ThemeU32(theme_button.border));
    ImGui::PushStyleColor(ImGuiCol_Text, ThemeU32(theme_button.text));
}

void ThemePopButton()
{
    ImGui::PopStyleColor(5);
}

unsigned ThemeTextColor(ThemeText theme_text) noexcept
{
    const Palette& palette = *g_palette;
    switch (theme_text)
    {
    case ThemeText::kError:
        return ThemeU32(palette.text_error);
    case ThemeText::kWarn:
        return ThemeU32(palette.text_warn);
    case ThemeText::kRec:
        break;
    }
    return ThemeU32(palette.stop_button.text);
}

unsigned ThemeSignalColor(unsigned i) noexcept
{
    return (g_palette == &kAbyss ? kAbyssMap : kShallowsMap)[i % 8];
}

unsigned ThemeSignalColorRemap(unsigned color) noexcept
{
    for (unsigned i = 0; i < 8; ++i)
    {
        if (color == kAbyssMap[i] || color == kShallowsMap[i])
        {
            return ThemeSignalColor(i);
        }
    }
    return color;
}

void ThemeApply(bool dark)
{
    g_palette = dark ? &kAbyss : &kShallows;
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 5.0f;
    style.ChildRounding = 5.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 5.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 5.0f;
    style.TabBarOverlineSize = 3.0f; // the selected tab's accent line, thick enough to spot
    // Flat: no frame around buttons and fields, a little more air (T79h, "looked like Qt").
    style.FrameBorderSize = dark ? 0.0f : 1.0f; // light: field == popup colour, only the border shows it
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.TabBarBorderSize = 0.0f;
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.DockingSeparatorSize = 4.0f;
    style.ScrollbarSize = 16.0f; // wide enough to see and grab in long trace tables
    ApplyPalette(style.Colors, dark, dark ? kAbyss : kShallows);
    ApplyPlotColormap(dark);
#ifdef _WIN32
    // The title bar follows the theme (Windows 10 2004 and later, older ones refuse the attribute).
    // No window in the headless tests.
    if (GLFWwindow* window = glfwGetCurrentContext())
    {
        const BOOL dark_mode = dark;
        DwmSetWindowAttribute(glfwGetWin32Window(window), 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark_mode, sizeof dark_mode);
    }
#endif
}

namespace
{

// The app icon, or the same picture waving hello: the right tentacle (the shapes with id="wave"
// in kraken.svg) tilted out about its base, two motion strokes at its tip in the suckers' coral.
// That reaches past the 64 px drawing, so the waving one is drawn 73 units wide.
bool RasterizeLogo(std::vector<unsigned char>& rgba, int size, bool waving)
{
    std::string text = kKrakenSvg; // nsvgParse writes into its input
    if (waving)
    {
        constexpr std::string_view kWaveAttribute = "id=\"wave\"";
        for (std::size_t found = text.find(kWaveAttribute); found != std::string::npos; found = text.find(kWaveAttribute, found + kWaveAttribute.size()))
        {
            text.insert(found + kWaveAttribute.size(), " transform=\"rotate(12 48 52)\"");
        }
        text.insert(text.rfind("</svg>"), "<path fill=\"none\" stroke=\"#FF7A59\" stroke-width=\"1.4\" stroke-linecap=\"round\" "
                                          "d=\"M63.7 2.8 A9.5 9.5 0 0 1 68.4 9.6 M65.2 0.9 A12.5 12.5 0 0 1 71.4 9.1\"/>");
    }
    NSVGimage* image = nsvgParse(text.data(), "px", 96.0f);
    if (!image || image->width <= 0.0f)
    {
        nsvgDelete(image);
        return false;
    }
    NSVGrasterizer* rasterizer = nsvgCreateRasterizer();
    rgba.assign(static_cast<size_t>(size) * size * 4, 0);
    nsvgRasterize(rasterizer, image, 0, 0, static_cast<float>(size) / (waving ? 73.0f : image->width), rgba.data(), size, size, size * 4);
    nsvgDeleteRasterizer(rasterizer);
    nsvgDelete(image);
    return true;
}

GLuint UploadLogoTexture(const std::vector<unsigned char>& rgba, int size)
{
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return texture;
}

GLuint g_logo = 0;
GLuint g_logo_wave = 0;

} // namespace

bool ThemeAppIcon(std::vector<unsigned char>& rgba, int size)
{
    return RasterizeLogo(rgba, size, false);
}

ThemeLogoPixels ThemeRasterizeLogos(int size)
{
    ThemeLogoPixels logos{.size = size};
    if (!RasterizeLogo(logos.still, size, false) || !RasterizeLogo(logos.waving, size, true)
        || !RasterizeLogo(logos.window_icon, kThemeWindowIconSize, false))
    {
        return {};
    }
    return logos;
}

void ThemeLogoInit(GLFWwindow* window, const ThemeLogoPixels& logos)
{
    if (logos.size == 0)
    {
        return;
    }
#ifndef __APPLE__ // macOS windows have no icon: the Dock shows the .app's icns
    const GLFWimage image{kThemeWindowIconSize, kThemeWindowIconSize, const_cast<unsigned char*>(logos.window_icon.data())};
    glfwSetWindowIcon(window, 1, &image);
#else
    (void)window;
#endif
    g_logo = UploadLogoTexture(logos.still, logos.size);
    g_logo_wave = UploadLogoTexture(logos.waving, logos.size);
}

namespace
{

void DrawLogo(GLuint texture, float size)
{
    if (texture == 0) // headless tests: keep the layout, draw nothing
    {
        ImGui::Dummy(ImVec2(size, size));
        return;
    }
    ImGui::Image(static_cast<ImTextureID>(texture), ImVec2(size, size));
}

} // namespace

void ThemeLogo(float size)
{
    DrawLogo(g_logo, size);
}

void ThemeLogoWaving(float size)
{
    DrawLogo(g_logo_wave, size);
}

bool ThemeOsPrefersDark()
{
#ifdef _WIN32
    // Settings > Personalization > Colors > app mode. One read at startup, as below.
    DWORD light = 1;
    DWORD size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light == 0;
#elif defined(__APPLE__)
    // AppleInterfaceStyle is "Dark" in dark mode and absent in light mode.
    // ponytail: `defaults` subprocess instead of AppKit; one call at startup, no live updates.
    FILE* p = popen("defaults read -g AppleInterfaceStyle 2>/dev/null", "r");
    if (!p)
    {
        return false;
    }
    char out[32] = {};
    const size_t n = std::fread(out, 1, sizeof(out) - 1, p);
    pclose(p);
    return n >= 4 && std::strncmp(out, "Dark", 4) == 0;
#else
    // org.freedesktop.appearance color-scheme: 0 no preference, 1 dark, 2 light.
    // ponytail: gdbus subprocess instead of linking libdbus; one call at startup, no live updates. Portal signal via libdbus if live switching is wanted.
    FILE* file = popen("gdbus call --session --timeout 1 --dest org.freedesktop.portal.Desktop"
                    " --object-path /org/freedesktop/portal/desktop"
                    " --method org.freedesktop.portal.Settings.ReadOne"
                    " org.freedesktop.appearance color-scheme 2>/dev/null",
                    "r");
    if (!file)
    {
        return false;
    }
    char out[128] = {};
    const size_t length = std::fread(out, 1, sizeof(out) - 1, file);
    pclose(file);
    const char* match = std::strstr(out, "uint32 ");
    return length > 0 && match && match[7] == '1';
#endif
}
