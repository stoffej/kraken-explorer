#pragma once

#include <cstdint>
#include <vector>

struct ImDrawList;
struct ImVec2;

// Toolbar/menu icons: src/assets SVGs, rasterised once with nanosvg into one texture atlas.
// Glyphs are white with the SVG's alpha, so the draw-time tint (ImGuiCol_Text) colours them
// for both themes. Order must match ICON_SVGS in src/ui/CMakeLists.txt.
enum class Icon
{
    kDocumentOpen,
    kDocumentSaveAs,
    kDocumentSave,
    kEditClear,
    kPlaybackStart,
    kPlaybackStop,
    kPreferencesSystem,
    kViewRefresh,
    kGraph,
    kFilter,
    kFolder,
    kFile,
    kGoUp,
    kGoHome,
    kRecord,
    kReplay,
    kDatabase,
    kConvert,
    kPlaybackPause,
    kPlaybackStep,
    // Instrument panel widget icons
    kThermometer,
    kFuel,
    kBattery,
    kGauge,
    kZap,
    kDroplet,
    kFan,
    kWind,
    kAnchor,
    kCompass,
    kWaves,
    kTimer,
    kPower,
    kLightbulb,
    kWarning,
    kActivity,
    kCount
};

struct IconAtlasPixels
{
    int width = 0;
    int height = 0;
    int cell = 0;                // square glyph size in pixels
    std::vector<uint8_t> rgba;   // width * height * 4
};

// CPU part, testable without a GL context. scale is 1 or 2 (glyphs are 16 * scale px).
IconAtlasPixels IconsRasterize(int scale);

// Uploads the atlas for the current GL context. dpi_scale is the window content scale;
// anything above 1 rasterises at 2x.
void IconsInit(float dpi_scale);
void IconsShutdown();

// Draw helpers, size in logical pixels (0 = current font size), tinted with ImGuiCol_Text.
void IconImage(Icon icon, float size = 0.0f);
// On a draw list at `pos` (top-left), size x size pixels, tinted `col`; submits no item.
void IconDraw(ImDrawList* draw_list, Icon icon, const ImVec2& pos, float size, unsigned int col);
bool IconButton(const char* id, Icon icon, float size = 0.0f);

// Button with an icon left of label (label is also the ImGui id, so keep it unique per window).
bool IconTextButton(const char* label, Icon icon);
float IconTextButtonWidth(const char* label);

// Toolbar wrapping: SameLine() when the next next_width pixels still fit in the window,
// otherwise the item starts a new line. ButtonWidth() is the width of ImGui::Button(label).
void SameLineOrWrap(float next_width);
float ButtonWidth(const char* label);
