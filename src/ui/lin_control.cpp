#include "ui/lin_control.h"

#include <cfloat>
#include <format>
#include <shared_mutex>
#include <string>

#include <imgui.h>
#include <pugixml.hpp>

#include "app.h"
#include "ui/raw_tx.h"
#include "ui/vim_nav.h"

namespace
{

struct LinRow
{
    int index;                 // App::ifaces
    SetupNetwork* net;
    SetupInterface* intf;
    std::string label;         // "Network: name"
};

std::vector<LinRow> LinRows(App& app)
{
    std::vector<LinRow> out;
    for (SetupNetwork& net : app.setup.networks)
    {
        for (SetupInterface& setup_interface : net.interfaces)
        {
            const int index = IfacesFind(app.ifaces, setup_interface.driver, setup_interface.name);
            if (setup_interface.bus_type == BusType::kLin && index >= 0)
            {
                out.push_back({index, &net, &setup_interface, std::format("{}: {}", net.name, setup_interface.name)});
            }
        }
    }
    return out;
}

std::string RequestLabel(const App& app, const LinDiagRequest& req)
{
    const std::string iface = req.iface < app.ifaces.size() ? app.ifaces[req.iface].info.name : std::string{};
    return iface.empty() ? req.name : std::format("[{}]   {}", iface, req.name);
}

// Schedule tables of the network's LDFs (index = SetupInterface::lin_schedule_table_index).
std::vector<const LinScheduleTable*> ScheduleTables(const SetupNetwork& net)
{
    std::vector<const LinScheduleTable*> out;
    for (const auto& db : net.lin_dbs)
    {
        for (const LinScheduleTable& lin_schedule_table : db->schedule_tables)
        {
            out.push_back(&lin_schedule_table);
        }
    }
    return out;
}

void DrawInterfaceRows(App& app)
{
    const std::vector<LinRow> rows = LinRows(app);
    if (rows.empty())
    {
        ImGui::TextDisabled("No LIN interfaces configured");
        return;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::BeginDisabled(!app.measuring);
    for (const LinRow& row : rows)
    {
        ImGui::PushID(row.index);
        Iface& iface = app.ifaces[static_cast<std::size_t>(row.index)];
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(row.label.c_str());
        const std::vector<const LinScheduleTable*> tables = ScheduleTables(*row.net);
        if (!tables.empty())
        {
            ImGui::SameLine(160.0f * ui_scale);
            const std::size_t current = row.intf->lin_schedule_table_index;
            const char* preview = current < tables.size() ? tables[current]->name.c_str() : "-";
            ImGui::SetNextItemWidth(150.0f * ui_scale);
            if (ImGui::BeginCombo("##table", preview))
            {
                for (std::size_t i = 0; i < tables.size(); ++i)
                {
                    if (ImGui::Selectable(tables[i]->name.c_str(), i == current))
                    {
                        row.intf->lin_schedule_table = tables[i]->name;
                        row.intf->lin_schedule_table_index = static_cast<uint8_t>(i);
                        LinSendSetSchedule(iface, static_cast<uint8_t>(i));
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Active schedule table");
        }
        const float buttons = (ImGui::CalcTextSize("Wakeup").x + ImGui::CalcTextSize("Sleep").x)
                              + ImGui::GetStyle().FramePadding.x * 4.0f + ImGui::GetStyle().ItemSpacing.x;
        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - buttons);
        if (ImGui::Button("Sleep"))
        {
            LinSendSleepWakeup(iface, false);
        }
        ImGui::SameLine();
        if (ImGui::Button("Wakeup"))
        {
            LinSendSleepWakeup(iface, true);
        }
        ImGui::PopID();
    }
    ImGui::EndDisabled();
}

void SendRequest(App& app, const LinDiagRequest& req)
{
    if (req.iface < app.ifaces.size())
    {
        LinSendDiagRequest(app.ifaces[req.iface], req.nad, req.data);
    }
}

void DrawRequests(App& app, LinControl& lin_control)
{
    ImGui::TextUnformatted("Diagnostic Requests");
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    const float button_w = 90.0f * ui_scale;
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("##requests", 1, kFlags, ImVec2(-button_w - ImGui::GetStyle().ItemSpacing.x, 0.0f)))
    {
        for (int i = 0; i < static_cast<int>(lin_control.requests.size()); ++i)
        {
            const LinDiagRequest& req = lin_control.requests[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(RequestLabel(app, req).c_str(), lin_control.selected == i, ImGuiSelectableFlags_AllowDoubleClick))
            {
                lin_control.selected = i;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    SendRequest(app, req);
                }
            }
            ImGui::SetItemTooltip("NAD 0x%02X: %s (double-click to send)", req.nad, FormatHexBytes(req.data).c_str());
            VimYankTableRow({{.label = "Request", .text = RequestLabel(app, req)},
                                {.label = "NAD", .text = std::format("{:02X}", req.nad)},
                                {.label = "Data", .text = FormatHexBytes(req.data)}},
                               true);
            ImGui::PopID();
        }
        VimYankEndTable();
    }
    ImGui::SameLine();
    ImGui::BeginGroup();
    if (ImGui::Button("Add...", ImVec2(button_w, 0.0f)))
    {
        DiagDialogOpen(lin_control.dialog, nullptr);
    }
    const bool has_selection = lin_control.selected >= 0 && lin_control.selected < static_cast<int>(lin_control.requests.size());
    ImGui::BeginDisabled(!has_selection);
    if (ImGui::Button("Edit...", ImVec2(button_w, 0.0f)))
    {
        DiagDialogOpen(lin_control.dialog, &lin_control.requests[static_cast<std::size_t>(lin_control.selected)]);
    }
    if (ImGui::Button("Remove", ImVec2(button_w, 0.0f)))
    {
        lin_control.requests.erase(lin_control.requests.begin() + lin_control.selected);
        lin_control.selected = -1;
    }
    ImGui::EndDisabled();
    ImGui::EndGroup();

    LinDiagRequest result;
    if (DrawDiagDialog(app, lin_control.dialog, result))
    {
        if (lin_control.dialog.editing && has_selection)
        {
            lin_control.requests[static_cast<std::size_t>(lin_control.selected)] = std::move(result);
        }
        else
        {
            lin_control.requests.push_back(std::move(result));
        }
    }
}

} // namespace

bool LinSendSleepWakeup(Iface& iface, bool wakeup)
{
    std::shared_lock lock(iface.io_mutex);
    if (!iface.open || iface.ops == nullptr || iface.ops->lin_sleep_wakeup == nullptr)
    {
        return false;
    }
    iface.ops->lin_sleep_wakeup(iface, wakeup);
    return true;
}

bool LinSendSetSchedule(Iface& iface, uint8_t table)
{
    std::shared_lock lock(iface.io_mutex);
    if (!iface.open || iface.ops == nullptr || iface.ops->lin_set_schedule == nullptr)
    {
        return false;
    }
    iface.ops->lin_set_schedule(iface, table);
    return true;
}

bool LinSendDiagRequest(Iface& iface, uint8_t nad, std::span<const uint8_t> data)
{
    std::shared_lock lock(iface.io_mutex);
    if (!iface.open || iface.ops == nullptr || iface.ops->lin_diag_request == nullptr || data.empty())
    {
        return false;
    }
    iface.ops->lin_diag_request(iface, nad, data);
    return true;
}

bool DrawLinIfaceCombo(const char* id, App& app, uint16_t& iface)
{
    if (iface >= app.ifaces.size())
    {
        const std::vector<LinRow> rows = LinRows(app);
        if (!rows.empty())
        {
            iface = static_cast<uint16_t>(rows.front().index); // as the Qt combo: first entry preselected
        }
    }
    return DrawIfaceCombo(id, app, iface, BusType::kLin);
}

void DrawLinControl(App& app, const WorkspaceTab& tab, LinControl& lin_control)
{
    if (!lin_control.open)
    {
        return;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::SetNextWindowSize(ImVec2(480.0f * ui_scale, 360.0f * ui_scale), ImGuiCond_FirstUseEver);
    if (ImGui::Begin(WorkspaceWindowName(tab, "LIN Control").c_str(), &lin_control.open))
    {
        const float rows_h = ImGui::GetContentRegionAvail().y * 0.4f;
        if (ImGui::BeginChild("##rows", ImVec2(0.0f, rows_h), ImGuiChildFlags_None))
        {
            DrawInterfaceRows(app);
        }
        ImGui::EndChild();
        ImGui::Separator();
        DrawRequests(app, lin_control);
    }
    ImGui::End();
}

void LinControlSaveXml(const LinControl& lin_control, const std::deque<Iface>& ifaces, pugi::xml_node element)
{
    for (const LinDiagRequest& req : lin_control.requests)
    {
        pugi::xml_node node = element.append_child("DiagRequest");
        node.append_attribute("name") = req.name.c_str();
        if (req.iface < ifaces.size())
        {
            node.append_attribute("driver") = ifaces[req.iface].ops ? ifaces[req.iface].ops->name : "";
            node.append_attribute("interface") = ifaces[req.iface].info.name.c_str();
        }
        node.append_attribute("nad") = req.nad;
        node.append_attribute("data") = FormatHexBytes(req.data).c_str();
    }
}

void LinControlLoadXml(LinControl& lin_control, const std::deque<Iface>& ifaces, pugi::xml_node element)
{
    lin_control.requests.clear();
    lin_control.selected = -1;
    for (pugi::xml_node node : element.children("DiagRequest"))
    {
        const int index = IfacesFind(ifaces, node.attribute("driver").as_string(), node.attribute("interface").as_string());
        lin_control.requests.push_back({
            .name = node.attribute("name").as_string(),
            .iface = static_cast<uint16_t>(index >= 0 ? index : UINT16_MAX),
            .nad = static_cast<uint8_t>(node.attribute("nad").as_uint()),
            .data = ParseHexBytes(node.attribute("data").as_string()).value_or(std::vector<uint8_t>{}),
        });
    }
}
