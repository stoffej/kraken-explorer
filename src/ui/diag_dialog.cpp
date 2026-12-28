#include "ui/diag_dialog.h"

#include <cfloat>
#include <format>

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "drivers/slcan_codec.h"
#include "ui/lin_control.h"
#include "ui/theme.h"
#include "ui/vim_nav.h"

namespace
{

// Label cell of a two-column form table, the value cell follows.
void FormLabel(const char* text)
{
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text);
    ImGui::TableNextColumn();
}

} // namespace

std::optional<std::vector<uint8_t>> ParseHexBytes(std::string_view text)
{
    std::vector<uint8_t> out;
    int pending = -1;
    for (const char digit : text)
    {
        if (digit == ' ' || digit == '\t')
        {
            continue;
        }
        const int nibble = slcan::FromHexNibble(digit);
        if (nibble < 0)
        {
            return std::nullopt;
        }
        if (pending < 0)
        {
            pending = nibble;
        }
        else
        {
            out.push_back(static_cast<uint8_t>(pending << 4 | nibble));
            pending = -1;
        }
    }
    if (pending >= 0)
    {
        return std::nullopt;
    }
    return out;
}

std::string FormatHexBytes(std::span<const uint8_t> data)
{
    std::string out;
    for (const uint8_t byte : data)
    {
        out += std::format("{}{:02X}", out.empty() ? "" : " ", byte);
    }
    return out;
}

void DiagDialogOpen(DiagDialogState& diag_dialog, const LinDiagRequest* existing)
{
    diag_dialog.editing = existing != nullptr;
    diag_dialog.name = existing ? existing->name : std::string{};
    diag_dialog.iface = existing ? existing->iface : UINT16_MAX;
    diag_dialog.nad = existing ? existing->nad : 0;
    diag_dialog.data_hex = existing ? FormatHexBytes(existing->data) : std::string{};
    diag_dialog.error.clear();
    diag_dialog.open = true;
}

bool DrawDiagDialog(App& app, DiagDialogState& diag_dialog, LinDiagRequest& out)
{
    const char* title = diag_dialog.editing ? "Edit Diagnostic Request" : "Add Diagnostic Request";
    if (!diag_dialog.open)
    {
        return false;
    }
    if (!ImGui::IsPopupOpen(title))
    {
        ImGui::OpenPopup(title);
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::SetNextWindowSize(ImVec2(380.0f * ui_scale, 0.0f), ImGuiCond_Appearing);
    bool accepted = false;
    if (!ImGui::BeginPopupModal(title, &diag_dialog.open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return false;
    }
    if (ImGui::BeginTable("##form", 2, ImGuiTableFlags_SizingStretchProp))
    {
        ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
        FormLabel("Name:");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##name", "e.g. Read Product ID", &diag_dialog.name);
        VimYankTableRow({{.label = "Name", .text = diag_dialog.name}});
        FormLabel("Interface:");
        ImGui::SetNextItemWidth(-FLT_MIN);
        DrawLinIfaceCombo("##iface", app, diag_dialog.iface);
        FormLabel("NAD:");
        ImGui::SetNextItemWidth(80.0f * ui_scale);
        uint8_t nad = static_cast<uint8_t>(diag_dialog.nad);
        if (ImGui::InputScalar("##nad", ImGuiDataType_U8, &nad, nullptr, nullptr, "%02X", ImGuiInputTextFlags_CharsHexadecimal))
        {
            diag_dialog.nad = nad;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(%d dec)", diag_dialog.nad);
        VimYankTableRow({{.label = "NAD", .text = std::format("{:02X}", diag_dialog.nad)}});
        FormLabel("Data (SID + params):");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##data", "SID + params (no PCI), e.g. 22 F1 90", &diag_dialog.data_hex);
        ImGui::SetItemTooltip("Service data bytes starting with the SID (max 6 bytes).\n"
                              "The PCI byte is added automatically - do not include it.");
        VimYankTableRow({{.label = "Data", .text = diag_dialog.data_hex}});
        VimYankEndTable();
    }
    if (!diag_dialog.error.empty())
    {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kError)), "%s", diag_dialog.error.c_str());
    }
    if (ImGui::Button("OK", ImVec2(80.0f * ui_scale, 0.0f)))
    {
        const auto data = ParseHexBytes(diag_dialog.data_hex);
        if (diag_dialog.name.find_first_not_of(" \t") == std::string::npos)
        {
            diag_dialog.error = "Please enter a name.";
        }
        else if (diag_dialog.iface >= app.ifaces.size())
        {
            diag_dialog.error = "No LIN interface available.";
        }
        else if (!data)
        {
            diag_dialog.error = "Data must be hex byte pairs.";
        }
        else if (data->empty())
        {
            diag_dialog.error = "Please enter at least one data byte.";
        }
        else
        {
            out = {.name = diag_dialog.name, .iface = diag_dialog.iface, .nad = static_cast<uint8_t>(diag_dialog.nad), .data = *data};
            accepted = true;
            diag_dialog.open = false;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(80.0f * ui_scale, 0.0f)) || ImGui::Shortcut(ImGuiKey_Escape))
    {
        diag_dialog.open = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    return accepted;
}
