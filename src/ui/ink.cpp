/*

  Copyright (c) 2016 Hubert Denkmair <hubert@denkmair.de>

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


#include "ui/ink.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>
#include <random>

#include <imgui.h>

bool InkActive(const InkState& ink) noexcept
{
    return ink.started >= 0.0;
}

void InkTrigger(InkState& ink)
{
    std::minstd_rand rng(static_cast<unsigned>(ImGui::GetTime() * 1000.0) + 1u);
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    const ImVec2 size = ImGui::GetMainViewport()->Size;
    constexpr float kTau = 2.0f * std::numbers::pi_v<float>;
    ink.blobs.clear();
    for (int i = 0; i < 12; ++i)
    {
        InkBlob ink_blob{.x = size.x * (0.05f + 0.9f * unit(rng)),
                  .y = size.y * (0.05f + 0.9f * unit(rng)),
                  .r = size.y * (0.06f + 0.13f * unit(rng)),
                  .delay = 0.25f + 0.6f * unit(rng), // the tentacles come first, then the squirts
                  .drip = 0.05f + 0.15f * unit(rng)};
        for (int k = 0; k < 12; ++k)
        {
            const bool droplet = k >= 6; // the first 6 lobes sit on the rim, the rest fly off it
            ink_blob.lobes[static_cast<std::size_t>(k * 3)] = (static_cast<float>(k) + unit(rng)) * kTau / 12.0f;
            ink_blob.lobes[static_cast<std::size_t>(k * 3 + 1)] = droplet ? 1.4f + 1.4f * unit(rng) : 0.6f + 0.3f * unit(rng);
            ink_blob.lobes[static_cast<std::size_t>(k * 3 + 2)] = droplet ? 0.06f + 0.12f * unit(rng) : 0.3f + 0.3f * unit(rng);
        }
        for (int k = 0; k < 10; ++k)
        {
            ink_blob.streaks[static_cast<std::size_t>(k * 3)] = (static_cast<float>(k) + unit(rng)) * kTau / 10.0f;
            ink_blob.streaks[static_cast<std::size_t>(k * 3 + 1)] = 1.3f + 1.4f * unit(rng);
            ink_blob.streaks[static_cast<std::size_t>(k * 3 + 2)] = 0.06f + 0.14f * unit(rng);
        }
        ink.blobs.push_back(ink_blob);
    }
    ink.tentacles.clear();
    for (int i = 0; i < 5; ++i)
    {
        ink.tentacles.push_back({.x = size.x * ((static_cast<float>(i) + 0.2f + 0.6f * unit(rng)) / 5.0f),
                               .reach = size.y * (0.5f + 0.4f * unit(rng)),
                               .sway = 0.08f + 0.1f * unit(rng),
                               .curl = (unit(rng) < 0.5f ? -1.0f : 1.0f) * (0.3f + 0.4f * unit(rng)),
                               .phase = kTau * unit(rng)});
    }
    ink.started = ImGui::GetTime();
}

namespace
{

void WatchTyped(InkState& ink)
{
    constexpr ImGuiKey kCode[] = {ImGuiKey_I, ImGuiKey_N, ImGuiKey_K};
    if (ImGui::GetIO().WantTextInput)
    {
        return;
    }
    if (ImGui::IsKeyPressed(kCode[ink.typed], false))
    {
        if (++ink.typed == static_cast<int>(std::size(kCode)))
        {
            ink.typed = 0;
            InkTrigger(ink);
        }
        return;
    }
    for (ImGuiKey key : kCode)
    {
        if (ImGui::IsKeyPressed(key, false))
        {
            ink.typed = key == kCode[0] ? 1 : 0; // out of order: start over (an "i" may begin a new attempt)
        }
    }
}

float Smoothstep(float x)
{
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

// A tentacle up from the bottom edge: it rises in the first second, whips about, and sinks back as
// the ink fades. Dark skin, darker edges, teal suckers along the inner side.
void DrawTentacle(ImDrawList* draw_list, const InkTentacle& ink_tentacle, float now, float fade, float bottom)
{
    constexpr int kSegments = 48;
    const float rise = Smoothstep(now / 0.9f) * fade;
    if (rise <= 0.01f)
    {
        return;
    }
    const float reach = ink_tentacle.reach * rise;
    const auto alpha = static_cast<int>(255.0f * std::min(1.0f, fade * 1.5f));
    const ImU32 skin = IM_COL32(14, 26, 36, alpha);
    const ImU32 edge = IM_COL32(3, 6, 12, alpha);
    const ImU32 sucker = IM_COL32(60, 140, 140, alpha);
    const ImU32 cup = IM_COL32(8, 20, 24, alpha);
    const auto centre = [&](float t)
    {
        const float sway = std::sin(t * 6.0f - now * 4.0f + ink_tentacle.phase) * ink_tentacle.sway * t * reach;
        const float curl = ink_tentacle.curl * t * t * t * reach * 0.6f;
        return ImVec2(ink_tentacle.x + sway + curl, bottom - reach * t);
    };
    const auto half = [&](float t) { return reach * 0.11f * std::pow(1.0f - t, 0.7f) + 1.5f; };
    for (int i = 0; i <= kSegments; ++i)
    {
        const float t = static_cast<float>(i) / kSegments;
        draw_list->PathLineTo({centre(t).x - half(t), centre(t).y});
    }
    for (int i = kSegments; i >= 0; --i)
    {
        const float t = static_cast<float>(i) / kSegments;
        draw_list->PathLineTo({centre(t).x + half(t), centre(t).y});
    }
    draw_list->PathFillConcave(skin);
    for (const float side : {-1.0f, 1.0f})
    {
        for (int i = 0; i <= kSegments; ++i)
        {
            const float t = static_cast<float>(i) / kSegments;
            draw_list->PathLineTo({centre(t).x + side * half(t), centre(t).y});
        }
        draw_list->PathStroke(edge, 0, 3.0f);
    }
    const float inner = ink_tentacle.curl < 0.0f ? -1.0f : 1.0f; // suckers face the way the tip curls
    for (int i = 2; i < kSegments * 9 / 10; i += 3)
    {
        const float t = static_cast<float>(i) / kSegments;
        const float row = (i / 3) % 2 == 0 ? 0.55f : 0.15f;
        const ImVec2 position{centre(t).x + inner * half(t) * row, centre(t).y};
        const float radius = half(t) * (row > 0.5f ? 0.4f : 0.28f);
        draw_list->AddCircleFilled(position, radius, sucker);
        draw_list->AddCircleFilled(position, radius * 0.4f, cup);
    }
}

void DrawBlob(ImDrawList* draw_list, const InkBlob& ink_blob, float now, float fade)
{
    const float elapsed = now - ink_blob.delay;
    if (elapsed < 0.0f)
    {
        return;
    }
    const float grow = 1.0f - std::exp(-elapsed * 9.0f); // splash: fast in, then still
    const auto alpha = static_cast<int>(235.0f * fade);
    const ImU32 ink = IM_COL32(8, 10, 24, alpha);
    const float radius = ink_blob.r * grow;
    const float y = ink_blob.y + ink_blob.drip * ink_blob.r * elapsed; // runs down the screen
    const ImVec2 centre(ink_blob.x, y);
    draw_list->AddCircleFilled(centre, radius, ink, 48);
    // Spray: thin streaks shooting out from the rim, longest at the splash.
    for (int k = 0; k < 10; ++k)
    {
        const float ang = ink_blob.streaks[static_cast<std::size_t>(k * 3)];
        const float len = ink_blob.streaks[static_cast<std::size_t>(k * 3 + 1)] * radius;
        const float width = ink_blob.streaks[static_cast<std::size_t>(k * 3 + 2)] * radius;
        const ImVec2 dir(std::cos(ang), std::sin(ang));
        const ImVec2 nrm(-dir.y * width, dir.x * width);
        const ImVec2 base(centre.x + dir.x * radius * 0.8f, centre.y + dir.y * radius * 0.8f);
        draw_list->AddTriangleFilled(ImVec2(base.x + nrm.x, base.y + nrm.y), ImVec2(base.x - nrm.x, base.y - nrm.y),
                              ImVec2(centre.x + dir.x * len, centre.y + dir.y * len), ink);
        draw_list->AddCircleFilled(ImVec2(centre.x + dir.x * len, centre.y + dir.y * len), width * 0.9f, ink, 12);
    }
    // The drips: tails below the centre, longer and thinner with time.
    for (const float offset_x : {-0.35f, 0.0f, 0.4f})
    {
        const float width = radius * (offset_x == 0.0f ? 0.18f : 0.1f);
        const float len = radius * (0.3f + (offset_x == 0.0f ? 0.6f : 0.35f) * std::min(elapsed, 2.5f));
        draw_list->AddRectFilled(ImVec2(centre.x + offset_x * radius - width, centre.y), ImVec2(centre.x + offset_x * radius + width, centre.y + len), ink, width);
        draw_list->AddCircleFilled(ImVec2(centre.x + offset_x * radius, centre.y + len), width * 1.3f, ink, 16);
    }
    for (int k = 0; k < 12; ++k)
    {
        const float ang = ink_blob.lobes[static_cast<std::size_t>(k * 3)];
        const float dist = ink_blob.lobes[static_cast<std::size_t>(k * 3 + 1)] * radius;
        const float rad = ink_blob.lobes[static_cast<std::size_t>(k * 3 + 2)] * radius;
        const float fall = k >= 6 ? ink_blob.r * 1.2f * elapsed * elapsed : 0.0f; // droplets fly off, then fall
        draw_list->AddCircleFilled(ImVec2(centre.x + std::cos(ang) * dist, centre.y + std::sin(ang) * dist + fall), rad, ink, 24);
    }
}

void DrawInk(InkState& ink)
{
    const float now = static_cast<float>(ImGui::GetTime() - ink.started);
    if (now > kInkLife + 0.5f)
    {
        ink.started = -1.0;
        ink.blobs.clear();
        ink.tentacles.clear();
        return;
    }
    const float fade = std::clamp((kInkLife - now) / 1.2f, 0.0f, 1.0f);
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw_list = ImGui::GetForegroundDrawList(viewport);
    for (const InkTentacle& ink_tentacle : ink.tentacles)
    {
        DrawTentacle(draw_list, ink_tentacle, now, fade, viewport->Pos.y + viewport->Size.y);
    }
    for (const InkBlob& ink_blob : ink.blobs)
    {
        DrawBlob(draw_list, ink_blob, now, fade);
    }
}

} // namespace

void InkFrame(InkState& ink)
{
    WatchTyped(ink);
    if (InkActive(ink))
    {
        DrawInk(ink);
    }
}
