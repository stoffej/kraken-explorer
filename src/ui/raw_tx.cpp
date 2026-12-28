#include "ui/raw_tx.h"

#include <algorithm>
#include <cfloat>
#include <format>
#include <string>

#include <imgui.h>

#include "app.h"
#include "db/model/can_db.h"
#include "ui/tx_generator.h"
#include "ui/vim_nav.h"

namespace
{

// Toggles one bus_flag bit with a checkbox.
bool FlagCheckbox(const char* label, BusMessage& msg, uint16_t flag)
{
    bool enabled = HasFlag(msg, flag);
    if (!ImGui::Checkbox(label, &enabled))
    {
        return false;
    }
    msg.flags = static_cast<uint16_t>(enabled ? msg.flags | flag : msg.flags & ~flag);
    return true;
}

} // namespace

bool DrawIfaceCombo(const char* id, App& app, uint16_t& iface, std::optional<BusType> bus)
{
    const std::string current = iface < app.ifaces.size() ? app.ifaces[iface].info.name : std::string{};
    bool changed = false;
    if (ImGui::BeginCombo(id, current.c_str()))
    {
        for (const SetupNetwork& net : app.setup.networks)
        {
            for (const SetupInterface& setup_interface : net.interfaces)
            {
                const int index = IfacesFind(app.ifaces, setup_interface.driver, setup_interface.name);
                if (index < 0 || (bus && setup_interface.bus_type != *bus))
                {
                    continue;
                }
                const std::string label = std::format("{}: {}##{}", net.name, setup_interface.name, index);
                if (ImGui::Selectable(label.c_str(), index == iface))
                {
                    changed = iface != index;
                    iface = static_cast<uint16_t>(index);
                }
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

void RxIdWidthUpdate(App& app)
{
    for (const BusMessage& message : app.rx_scratch)
    {
        if (message.type == BusType::kCan && !HasFlag(message, bus_flag::kTx) && !IsErrorFrame(message))
        {
            if (message.iface >= app.rx_id_width.size())
            {
                app.rx_id_width.resize(message.iface + std::size_t{1});
            }
            ++app.rx_id_width[message.iface][HasFlag(message, bus_flag::kExtended) ? 1 : 0];
        }
    }
}

std::optional<bool> IfaceRxExtended(const App& app, uint16_t iface)
{
    if (iface >= app.rx_id_width.size() || app.rx_id_width[iface][0] + app.rx_id_width[iface][1] == 0)
    {
        return std::nullopt;
    }
    return app.rx_id_width[iface][1] > app.rx_id_width[iface][0];
}

bool DrawIdWidth(const App& app, uint16_t iface, bool& extended)
{
    const std::optional<bool> traffic = IfaceRxExtended(app, iface);
    bool changed = false;
    for (const bool ext : {false, true})
    {
        if (ext)
        {
            ImGui::SameLine();
        }
        const bool dim = traffic.has_value() && *traffic != ext;
        if (dim)
        {
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.5f);
        }
        if (ImGui::RadioButton(ext ? "29-bit" : "11-bit", extended == ext)) // a click on the selected one is a choice too
        {
            extended = ext;
            changed = true;
        }
        if (dim)
        {
            ImGui::PopStyleVar();
        }
        if (traffic)
        {
            ImGui::SetItemTooltip("Received on this interface: mostly %s ids", *traffic ? "29-bit" : "11-bit");
        }
    }
    return changed;
}

bool DrawRawTx(App& app, BusMessage& msg, const CanDbMessage* db)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    bool changed = false;
    const bool canfd = msg.iface < app.ifaces.size() && (app.ifaces[msg.iface].info.capabilities & iface_cap::kCanfd) != 0;

    // --- Header: ID, DLC, flags, interface ---
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("ID (Hex):");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90.0f * ui_scale);
    uint32_t id = msg.id;
    if (ImGui::InputScalar("##id", ImGuiDataType_U32, &id, nullptr, nullptr, "%X",
                           ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsUppercase))
    {
        msg.id = std::min(id, kCanIdMaskExtended);
        if (msg.id > kCanIdMaskStandard)
        {
            msg.flags |= bus_flag::kExtended;
        }
        changed = true;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted("DLC:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(60.0f * ui_scale);
    if (ImGui::BeginCombo("##dlc", std::to_string(msg.len).c_str()))
    {
        const int options = canfd || HasFlag(msg, bus_flag::kFd) ? 16 : 9;
        for (int d = 0; d < options; ++d)
        {
            const int len = kBusDlcLengths[static_cast<std::size_t>(d)];
            if (ImGui::Selectable(std::to_string(len).c_str(), len == msg.len))
            {
                SetLength(msg, len);
                if (len > 8)
                {
                    msg.flags = static_cast<uint16_t>((msg.flags | bus_flag::kFd) & ~bus_flag::kRtr);
                }
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    // An id above 0x7FF only exists as extended: unticking would send a different (masked) id.
    ImGui::BeginDisabled(msg.id > kCanIdMaskStandard);
    bool ext = HasFlag(msg, bus_flag::kExtended);
    if (DrawIdWidth(app, msg.iface, ext))
    {
        msg.flags = static_cast<uint16_t>(ext ? msg.flags | bus_flag::kExtended : msg.flags & ~bus_flag::kExtended);
        changed = true;
    }
    ImGui::EndDisabled();
    if (msg.id > kCanIdMaskStandard)
    {
        ImGui::SetItemTooltip("Ids above 7FF are always 29-bit");
    }
    ImGui::SameLine();
    const bool fd = HasFlag(msg, bus_flag::kFd);
    ImGui::BeginDisabled(fd);
    changed |= FlagCheckbox("RTR", msg, bus_flag::kRtr);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!canfd || msg.len > 8); // more than 8 bytes forces FD
    if (FlagCheckbox("FD", msg, bus_flag::kFd))
    {
        msg.flags = static_cast<uint16_t>(HasFlag(msg, bus_flag::kFd) ? msg.flags & ~bus_flag::kRtr : msg.flags & ~bus_flag::kBrs);
        changed = true;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!HasFlag(msg, bus_flag::kFd));
    changed |= FlagCheckbox("BRS", msg, bus_flag::kBrs);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextUnformatted("Interface:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(180.0f * ui_scale);
    changed |= DrawIfaceCombo("##iface", app, msg.iface);

    // --- Data hex grid: 8 bytes per row, row header = offset ---
    const int rows = std::max(1, (msg.len + 7) / 8);
    constexpr ImGuiTableFlags kGridFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX;
    ImGui::PushFont(app.fonts.mono, 0.0f);
    if (ImGui::BeginTable("##data", 9, kGridFlags))
    {
        const float cell_w = ImGui::CalcTextSize("000").x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("00").x);
        for (int c = 0; c < 8; ++c)
        {
            ImGui::TableSetupColumn(std::to_string(c).c_str(), ImGuiTableColumnFlags_WidthFixed, cell_w);
        }
        ImGui::TableHeadersRow();
        for (int r = 0; r < rows; ++r)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%d", r * 8);
            for (int c = 0; c < 8; ++c)
            {
                ImGui::TableNextColumn();
                const int i = r * 8 + c;
                ImGui::PushID(i);
                ImGui::BeginDisabled(i >= msg.len);
                ImGui::SetNextItemWidth(-FLT_MIN);
                changed |= ImGui::InputScalar("##b", ImGuiDataType_U8, &msg.data[static_cast<std::size_t>(i)], nullptr,
                                              nullptr, "%02X",
                                              ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsUppercase);
                ImGui::EndDisabled();
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::PopFont();

    // --- Signal table (only with a DBC message) ---
    if (db != nullptr && !db->signals.empty())
    {
        constexpr ImGuiTableFlags kSigFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable
                                              | ImGuiTableFlags_ScrollY;
        if (ImGui::BeginTable("##signals", 3, kSigFlags))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Signal", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 120.0f * ui_scale);
            ImGui::TableSetupColumn("Unit", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            int i = 0;
            for (const CanDbSignal& sig : db->signals)
            {
                ImGui::PushID(i++);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(sig.name.c_str());
                ImGui::TableNextColumn();
                double value = CanSignalExtractPhysical(sig, msg);
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::InputDouble("##v", &value, 0.0, 0.0, CanSignalPrintf(sig).c_str())) // 1e-07 scales stay visible
                {
                    TxSignalSet(sig, msg, value); // clamped to the DBC range, as the Generator row editor
                    changed = true;
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(sig.unit.c_str());
                VimYankTableRow({{.label = "Signal", .text = sig.name},
                                    {.label = "Value", .text = CanSignalFormat(sig, CanSignalExtractPhysical(sig, msg))},
                                    {.label = "Unit", .text = sig.unit}});
                ImGui::PopID();
            }
            VimYankEndTable();
        }
    }
    return changed;
}
