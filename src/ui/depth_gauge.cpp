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


#include "ui/depth_gauge.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>


namespace
{

// Water colour from the surface (0) to the deep (1).
ImU32 Water(float depth)
{
    const ImVec4 top{0.10f, 0.83f, 0.77f, 1.0f}; // #19D3C5
    const ImVec4 deep{0.02f, 0.05f, 0.16f, 1.0f};
    return ImGui::ColorConvertFloat4ToU32(
        {top.x + (deep.x - top.x) * depth, top.y + (deep.y - top.y) * depth, top.z + (deep.z - top.z) * depth, 1.0f});
}

// A kraken tentacle along the strip, behind the water: a thick base at the left tapering to a tip
// that curls up and sways, two rows of suckers with white rims on the underside, a dark edge.
void DrawTentacle(ImDrawList* draw_list, ImVec2 top_left, ImVec2 bottom_right, bool sweeping)
{
    constexpr int kSegments = 64;
    const float height = bottom_right.y - top_left.y;
    const float phase = sweeping ? static_cast<float>(ImGui::GetTime()) * 1.4f : 0.0f;
    // Dark, muscular limb with pale suckers: it has to read through the water fill.
    const ImU32 skin = IM_COL32(28, 62, 70, 215);
    const ImU32 sucker = IM_COL32(60, 150, 150, 230);
    const ImU32 rim = IM_COL32(240, 250, 248, 200);
    const ImU32 edge = IM_COL32(6, 20, 26, 230);
    const auto centre = [&](float t)
    {
        const float sway = std::sin(t * 7.0f - phase) * (0.06f + 0.22f * t); // the tip swings most
        const float curl = -0.55f * t * t * t * t;                           // the tip curls up
        return ImVec2(top_left.x + (bottom_right.x - top_left.x) * t, top_left.y + height * (0.62f + sway + curl));
    };
    const auto half = [&](float t) { return height * 0.42f * std::pow(1.0f - t, 0.6f) + 1.0f; };
    draw_list->PushClipRect(top_left, bottom_right, true);
    for (int i = 0; i <= kSegments; ++i)
    {
        const float fraction = static_cast<float>(i) / kSegments;
        draw_list->PathLineTo({centre(fraction).x, centre(fraction).y - half(fraction)});
    }
    for (int i = kSegments; i >= 0; --i)
    {
        const float fraction = static_cast<float>(i) / kSegments;
        draw_list->PathLineTo({centre(fraction).x, centre(fraction).y + half(fraction)});
    }
    draw_list->PathFillConcave(skin);
    for (const float side : {-1.0f, 1.0f}) // the two edges, darker: the limb reads as a body
    {
        for (int i = 0; i <= kSegments; ++i)
        {
            const float fraction = static_cast<float>(i) / kSegments;
            draw_list->PathLineTo({centre(fraction).x, centre(fraction).y + side * half(fraction)});
        }
        draw_list->PathStroke(edge, 0, 2.5f);
    }
    for (int i = 2; i < kSegments * 9 / 10; i += 3) // suckers in two staggered rows along the underside
    {
        const float fraction = static_cast<float>(i) / kSegments;
        const float row = (i / 3) % 2 == 0 ? 0.55f : 0.15f;
        const ImVec2 sucker_center{centre(fraction).x, centre(fraction).y + half(fraction) * row};
        const float sucker_radius = half(fraction) * (row > 0.5f ? 0.42f : 0.30f);
        draw_list->AddCircleFilled(sucker_center, sucker_radius, sucker);
        draw_list->AddCircle(sucker_center, sucker_radius, rim, 0, std::max(1.5f, sucker_radius * 0.35f));
        draw_list->AddCircleFilled(sucker_center, sucker_radius * 0.35f, edge); // the cup
    }
    draw_list->PopClipRect();
}

ImU32 Mix(ImU32 from, ImU32 to, float amount)
{
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(from);
    const ImVec4 y = ImGui::ColorConvertU32ToFloat4(to);
    return ImGui::ColorConvertFloat4ToU32({x.x + (y.x - x.x) * amount, x.y + (y.y - x.y) * amount, x.z + (y.z - x.z) * amount, x.w + (y.w - x.w) * amount});
}

// A ring shaded by a light from the top left: `light` where it faces the light, `dark` opposite.
void LitRing(ImDrawList* draw_list, ImVec2 center, float radius, float width, ImU32 light, ImU32 dark)
{
    constexpr int kN = 48;
    constexpr float kStep = 2.0f * std::numbers::pi_v<float> / kN;
    for (int i = 0; i < kN; ++i)
    {
        const float angle = kStep * static_cast<float>(i);
        const float mid = angle + kStep * 0.5f;
        const float brightness = 0.5f - 0.5f * (std::cos(mid) + std::sin(mid)) * 0.7071068f; // screen y points down
        draw_list->PathArcTo(center, radius, angle, angle + kStep * 1.15f, 3); // a little overlap: no seams between the segments
        draw_list->PathStroke(Mix(dark, light, brightness), ImDrawFlags_None, width);
    }
}

} // namespace

void DialFace(ImDrawList* draw_list, ImVec2 center, float radius)
{
    // Shadow the instrument casts on the panel.
    for (int i = 1; i <= 5; ++i)
    {
        draw_list->AddCircleFilled({center.x, center.y + radius * 0.035f}, radius * (1.0f + 0.012f * static_cast<float>(i)), IM_COL32(0, 0, 0, 22), 64);
    }
    // The face: dark at the rim, lighter toward the centre.
    constexpr int kSteps = 12;
    for (int i = 0; i < kSteps; ++i)
    {
        const float fraction = static_cast<float>(i) / kSteps;
        draw_list->AddCircleFilled(center, radius * 0.95f * (1.0f - fraction), Mix(IM_COL32(0x07, 0x0c, 0x0f, 255), IM_COL32(0x14, 0x20, 0x26, 255), fraction), 64);
    }
    // The rim's shadow on the face, the thin dark rim itself and a fine accent ring inside it.
    LitRing(draw_list, center, radius * 0.89f, radius * 0.08f, IM_COL32(0, 0, 0, 80), IM_COL32(0, 0, 0, 0));
    LitRing(draw_list, center, radius * 0.98f, radius * 0.04f, IM_COL32(0x5c, 0x68, 0x6c, 255), IM_COL32(0x08, 0x0c, 0x0e, 255));
    draw_list->AddCircle(center, radius * 0.955f, ImGui::GetColorU32(ImGuiCol_CheckMark, 0.55f), 64, std::max(1.0f, radius * 0.012f));
    draw_list->AddCircle(center, radius, IM_COL32(0, 0, 0, 170), 64, 1.0f);
}

void DialHub(ImDrawList* draw_list, ImVec2 center, float radius)
{
    const float hub_radius = radius * 0.085f;
    draw_list->AddCircleFilled({center.x + radius * 0.015f, center.y + radius * 0.025f}, hub_radius * 1.15f, IM_COL32(0, 0, 0, 90), 24);
    draw_list->AddCircleFilled(center, hub_radius, IM_COL32(0x12, 0x1b, 0x20, 255), 24);
    draw_list->AddCircle(center, hub_radius, ImGui::GetColorU32(ImGuiCol_CheckMark), 24, std::max(1.0f, radius * 0.015f));
}

void DialTicks(ImDrawList* draw_list, ImVec2 center, float radius, float outer)
{
    for (int i = 0; i <= 10; ++i)
    {
        const float angle = kDialStart + kDialSpan * static_cast<float>(i) / 10.0f;
        const float inner = outer - (i % 5 == 0 ? 0.23f : 0.13f);
        draw_list->AddLine({center.x + std::cos(angle) * radius * inner, center.y + std::sin(angle) * radius * inner},
                    {center.x + std::cos(angle) * radius * outer, center.y + std::sin(angle) * radius * outer},
                    IM_COL32(0xe6, 0xf4, 0xf1, 0xb0), 1.5f); // the face is dark in both themes
    }
}

void DialNeedle(ImDrawList* draw_list, ImVec2 center, float radius, float angle, ImU32 col)
{
    const ImVec2 end{center.x + std::cos(angle) * radius, center.y + std::sin(angle) * radius};
    const float thickness = std::max(2.0f, radius * 0.035f);
    draw_list->AddLine({center.x + radius * 0.02f, center.y + radius * 0.035f}, {end.x + radius * 0.02f, end.y + radius * 0.035f}, IM_COL32(0, 0, 0, 80), thickness); // shadow
    draw_list->AddLine(center, end, (col & ~IM_COL32_A_MASK) | (40u << IM_COL32_A_SHIFT), thickness * 3.0f);                              // glow
    draw_list->AddLine(center, end, col, thickness);
    draw_list->AddCircleFilled(end, thickness * 0.5f, col, 12);
}

float DepthGaugeMinHeight()
{
    return ImGui::GetFontSize() * 2.8f;
}

void DrawDepthGauge(float fill_from, float fill_to, ImVec2 size, bool sweeping, float* mark_a, float* mark_b)
{
    fill_from = std::clamp(fill_from, 0.0f, 1.0f);
    fill_to = std::clamp(fill_to, fill_from, 1.0f);
    if (size.x <= 0.0f)
    {
        size.x = std::max(ImGui::GetContentRegionAvail().x + size.x, 4.0f);
    }
    size.y = std::max(size.y, DepthGaugeMinHeight());
    const ImVec2 top_left = ImGui::GetCursorScreenPos();
    const ImVec2 bottom_right{top_left.x + size.x, top_left.y + size.y};
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    ImGui::InvisibleButton("##strip", size); // the item: tooltips, and the marker drag below

    // Markers: on press the nearest one within a thumb's width takes the drag until release.
    ImGuiStorage* store = ImGui::GetStateStorage();
    const ImGuiID drag_id = ImGui::GetID("##strip_drag");
    if (mark_a != nullptr && mark_b != nullptr)
    {
        const float mouse = (ImGui::GetIO().MousePos.x - top_left.x) / size.x;
        if (ImGui::IsItemActivated())
        {
            const float distance_a = std::abs(mouse - *mark_a) * size.x;
            const float distance_b = std::abs(mouse - *mark_b) * size.x;
            const float reach = ImGui::GetFontSize();
            store->SetInt(drag_id, std::min(distance_a, distance_b) > reach ? 0 : distance_a <= distance_b ? 1 : 2);
        }
        const int which = ImGui::IsItemActive() ? store->GetInt(drag_id, 0) : 0;
        if (which == 1)
        {
            *mark_a = std::clamp(mouse, 0.0f, *mark_b);
        }
        else if (which == 2)
        {
            *mark_b = std::clamp(mouse, *mark_a, 1.0f);
        }
    }

    // The sea: dusk at the surface fading to the deep, the played part lit from the left in the
    // theme's bioluminescent teal, bubbles rising while something moves, the tentacle through it.
    const ImU32 surface = IM_COL32(16, 64, 74, 255);
    const ImU32 deep = IM_COL32(4, 14, 20, 255);
    draw_list->AddRectFilledMultiColor(top_left, bottom_right, surface, surface, deep, deep);
    if (fill_to > fill_from)
    {
        const ImVec2 fill_top_left{top_left.x + size.x * fill_from, top_left.y};
        const ImVec2 fill_bottom_right{top_left.x + size.x * fill_to, bottom_right.y};
        draw_list->AddRectFilledMultiColor(fill_top_left, fill_bottom_right, Water(fill_from), Water(fill_to), Water(fill_to), Water(fill_from));
        draw_list->AddRectFilledMultiColor(fill_top_left, fill_bottom_right, IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0), deep & 0x00FFFFFF | 0x80000000u,
                                    deep & 0x00FFFFFF | 0x80000000u); // darker towards the bottom, as water is
    }
    DrawTentacle(draw_list, top_left, bottom_right, sweeping);
    const double now = sweeping ? ImGui::GetTime() : 0.0;
    for (int i = 0; i < 14; ++i) // bubbles: fixed columns, rising on a loop
    {
        const float column = static_cast<float>((i * 37 + 11) % 100) / 100.0f;
        const float rise = static_cast<float>(std::fmod(now * (0.08 + 0.04 * (i % 3)) + i * 0.17, 1.0));
        const float bubble_radius = 1.0f + static_cast<float>(i % 3);
        const ImVec2 bubble_center{top_left.x + size.x * column, bottom_right.y - size.y * rise};
        draw_list->AddCircle(bubble_center, bubble_radius, IM_COL32(160, 230, 225, 70), 8, 1.0f);
    }
    draw_list->AddRect(top_left, bottom_right, ImGui::GetColorU32(ImGuiCol_Border), 3.0f);
    const ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
    if (mark_a != nullptr && mark_b != nullptr)
    {
        const float buoy_size = size.y * 0.32f; // brass marker buoys, as the dials' bezels
        for (const auto [mark, label] : {std::pair{*mark_a, "A"}, std::pair{*mark_b, "B"}})
        {
            const float x = top_left.x + size.x * mark;
            draw_list->AddLine({x, top_left.y}, {x, bottom_right.y}, kDialBrass, 1.5f);
            draw_list->AddTriangleFilled({x - buoy_size * 0.6f, top_left.y}, {x + buoy_size * 0.6f, top_left.y}, {x, top_left.y + buoy_size}, kDialBrass);
            const float label_x = std::min(x + 4.0f, bottom_right.x - ImGui::GetFontSize() - 2.0f); // B at the end stays inside
            draw_list->AddText({label_x, bottom_right.y - ImGui::GetFontSize() - 2.0f}, kDialBrass, label);
        }
    }
    if (fill_to > fill_from) // the percent only while something plays or loads
    {
        const std::string pct = std::format("{:.0f} %", fill_to * 100.0f);
        const ImVec2 text_size = ImGui::CalcTextSize(pct.c_str());
        draw_list->AddText({bottom_right.x - text_size.x - ImGui::GetFontSize() * 1.2f, top_left.y + ImGui::GetFontSize() * 0.3f}, text, pct.c_str());
    }
    ImGui::Spacing();
}
