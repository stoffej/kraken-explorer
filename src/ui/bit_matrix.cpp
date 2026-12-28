#include "ui/bit_matrix.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdint>
#include <format>
#include <string>

#include <imgui.h>

#include "db/model/can_db.h"
#include "ui/theme.h"

namespace
{

[[nodiscard]] bool IsBright(ImU32 color)
{
    const unsigned r = color & 0xFF;
    const unsigned g = (color >> 8) & 0xFF;
    const unsigned b = (color >> 16) & 0xFF;
    return (r * 299 + g * 587 + b * 114) / 1000 > 128;
}

[[nodiscard]] int ByteRows(const CanDbMessage* msg)
{
    return msg != nullptr ? std::clamp<int>(msg->dlc, 8, 64) : 8;
}

// Signal index owning each payload bit (byte * 8 + bit, bit 0 = LSB), -1 = unused.
// Overlapping (multiplexed) signals: the first one in the message wins.
using BitOwners = std::array<int16_t, 64 * 8>;

void BitMatrixOwners(const CanDbMessage& msg, BitOwners& out)
{
    out.fill(-1);
    const auto claim = [&](int bit, int16_t owner)
    {
        if (bit >= 0 && bit < static_cast<int>(out.size()) && out[static_cast<std::size_t>(bit)] < 0)
        {
            out[static_cast<std::size_t>(bit)] = owner;
        }
    };
    int16_t index = 0;
    for (const CanDbSignal& sig : msg.signals)
    {
        if (!sig.big_endian)
        {
            for (int i = 0; i < sig.length; ++i)
            {
                claim(sig.start_bit + i, index);
            }
        }
        else
        {
            // start_bit is the parser's sequential index (msb_byte * 8 + 7 - msb_bit); walk
            // from the MSB towards the LSB, wrapping from bit 0 to bit 7 of the next byte.
            int bit = (sig.start_bit / 8) * 8 + (7 - sig.start_bit % 8);
            for (int i = 0; i < sig.length; ++i)
            {
                claim(bit, index);
                bit = bit % 8 == 0 ? bit + 15 : bit - 1;
            }
        }
        ++index;
    }
}

} // namespace

void DrawBitMatrix(const CanDbMessage* msg, float cell_size)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    const float cell_h = cell_size * ui_scale;
    const float cell_w = cell_h * 1.8f;
    const float label = 40.0f * ui_scale;
    const float margin = 10.0f * ui_scale;
    const int rows = ByteRows(msg);

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(margin * 2 + label + 8 * cell_w, margin * 2 + label + rows * cell_h));
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const ImVec2 grid(origin.x + margin + label, origin.y + margin + label);
    const ImU32 text_col = ImGui::GetColorU32(ImGuiCol_Text);

    // Header: bit numbers 7..0 on top, byte numbers on the left.
    for (int col = 0; col < 8; ++col)
    {
        const std::string bit_text = std::to_string(7 - col);
        const ImVec2 text_size = ImGui::CalcTextSize(bit_text.c_str());
        draw_list->AddText(ImVec2(grid.x + col * cell_w + (cell_w - text_size.x) * 0.5f, origin.y + margin + (label - text_size.y) * 0.5f),
                    text_col, bit_text.c_str());
    }
    for (int row = 0; row < rows; ++row)
    {
        const std::string byte_text = std::to_string(row);
        const ImVec2 text_size = ImGui::CalcTextSize(byte_text.c_str());
        draw_list->AddText(ImVec2(origin.x + margin + (label - text_size.x) * 0.5f, grid.y + row * cell_h + (cell_h - text_size.y) * 0.5f),
                    text_col, byte_text.c_str());
    }

    const ImU32 grid_col = ImGui::GetColorU32(ImGuiCol_Text, 40.0f / 255.0f);
    for (int row = 0; row < rows; ++row)
    {
        for (int col = 0; col < 8; ++col)
        {
            const ImVec2 cell_min(grid.x + col * cell_w, grid.y + row * cell_h);
            draw_list->AddRect(cell_min, ImVec2(cell_min.x + cell_w, cell_min.y + cell_h), grid_col);
        }
    }
    if (msg == nullptr)
    {
        return;
    }

    BitOwners owners;
    BitMatrixOwners(*msg, owners);
    ImFont* font = ImGui::GetFont();
    const float font_size = std::max(ImGui::GetFontSize(), cell_h * 0.3f); // the UI's text size, larger when zoomed in
    int index = 0;
    for (const CanDbSignal& sig : msg->signals)
    {
        const ImU32 signal_color = ThemeSignalColor(static_cast<unsigned>(index));
        const bool bright = IsBright(signal_color);
        for (int row = 0; row < rows; ++row)
        {
            // Visual span of the signal in this byte: leftmost (bit 7 side) to rightmost bit.
            int left = -1;
            int right = 8;
            for (int b = 7; b >= 0; --b)
            {
                if (owners[static_cast<std::size_t>(row * 8 + b)] == index)
                {
                    left = std::max(left, b);
                    right = std::min(right, b);
                }
            }
            if (left < 0)
            {
                continue;
            }
            const int wide = left - right + 1;
            const ImVec2 top_left(grid.x + (7 - left) * cell_w, grid.y + row * cell_h);
            const ImVec2 bottom_right(top_left.x + wide * cell_w, top_left.y + cell_h);
            draw_list->AddRectFilled(top_left, bottom_right, signal_color);
            const ImU32 sep = bright ? IM_COL32(0, 0, 0, 40) : IM_COL32(255, 255, 255, 40);
            for (int i = 1; i < wide; ++i)
            {
                draw_list->AddLine(ImVec2(top_left.x + i * cell_w, top_left.y), ImVec2(top_left.x + i * cell_w, bottom_right.y), sep);
            }
            draw_list->AddRect(top_left, bottom_right, bright ? IM_COL32(0, 0, 0, 80) : IM_COL32(255, 255, 255, 80));

            // Arrows only when there is plenty of room, otherwise just the name (wrapped).
            const float box_w = bottom_right.x - top_left.x;
            std::string text = std::format("<-- {} -->", sig.name);
            if (font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, text.c_str()).x >= box_w * 0.9f)
            {
                text = sig.name;
            }
            const ImVec2 text_size = font->CalcTextSizeA(font_size, FLT_MAX, box_w, text.c_str());
            const ImVec4 clip(top_left.x, top_left.y, bottom_right.x, bottom_right.y);
            draw_list->AddText(font, font_size, ImVec2(top_left.x + std::max(0.0f, (box_w - text_size.x) * 0.5f), top_left.y + std::max(0.0f, (cell_h - text_size.y) * 0.5f)),
                        bright ? IM_COL32_BLACK : IM_COL32_WHITE, text.c_str(), nullptr, box_w, &clip);
        }
        ++index;
    }
}
