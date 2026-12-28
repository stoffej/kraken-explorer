#include "ui/setup_dialog.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <memory>

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "db/sym/sym_parser.h"
#include "drivers/driver.h"
#include "ui/theme.h"
#include "ui/vim_nav.h"

#ifdef __linux__
#include <unistd.h>
#endif

namespace
{

// Sorted unique values of the timings matching `keep`.
template <class Keep, class Value>
std::vector<unsigned> TimingValues(const std::vector<CanTiming>& timings, Keep keep, Value value)
{
    std::vector<unsigned> out;
    for (const auto& can_timing : timings)
    {
        if (keep(can_timing))
        {
            out.push_back(value(can_timing));
        }
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool Contains(const std::vector<unsigned>& values, unsigned x)
{
    return std::ranges::find(values, x) != values.end();
}

void DrawCanSetupPage(const IfaceInfo& info, SetupInterface& intf);
void DrawLinSetupPage(const IfaceInfo& info, const SetupNetwork& net, SetupInterface& intf,
                         LinFrameDefaultsState& lin_frame_defaults);
void DrawLinFrameDefaults(const LinDb& db, SetupInterface& intf, LinFrameDefaultsState& fd);

// Combo over `values`; label via fmt(value). Returns true when the selection changed.
template <class Fmt>
bool ValueCombo(const char* id, unsigned& current, const std::vector<unsigned>& values, Fmt fmt)
{
    bool changed = false;
    if (ImGui::BeginCombo(id, values.empty() ? "" : fmt(current).c_str()))
    {
        for (unsigned value : values)
        {
            if (ImGui::Selectable(fmt(value).c_str(), value == current))
            {
                current = value;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

std::string BitrateStr(unsigned bitrate) { return std::to_string(bitrate); }
std::string SamplePointStr(unsigned sample_point) { return std::format("{:.1f}%", sample_point / 10.0); }

bool Has(uint32_t caps, uint32_t bit) { return (caps & bit) != 0; }

void InterfaceHeader(const IfaceInfo& info, const SetupInterface& intf)
{
    ImGui::TextDisabled("Driver:");
    ImGui::SameLine(140);
    ImGui::TextUnformatted(intf.driver.c_str());
    ImGui::TextDisabled("Interface:");
    ImGui::SameLine(140);
    ImGui::TextUnformatted(intf.name.c_str());
    ImGui::TextDisabled("Interface Details:");
    ImGui::SameLine(140);
    ImGui::TextWrapped("%s", info.details.c_str());
    ImGui::Separator();
}

std::string FileName(const std::string& path) { return std::filesystem::path(path).filename().string(); }
std::string Directory(const std::string& path) { return std::filesystem::path(path).parent_path().string(); }

// Hex field for a Div+Seg1+Seg2 value; clamped when editing ends.
void CustomField(const char* id, uint32_t& value, uint32_t (*clamp)(uint32_t) noexcept)
{
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
    ImGui::InputScalar(id, ImGuiDataType_U32, &value, nullptr, nullptr, "%06X", ImGuiInputTextFlags_CharsHexadecimal);
    if (ImGui::IsItemDeactivatedAfterEdit())
    {
        value = clamp(value);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Div+Seg1+Seg2 (Hex)");
}

// Opens the file dialog; DrawSetupDialog hands the chosen files to AddDatabases.
void ChooseDatabases(SetupDialogState& dialog, int net_index)
{
    const SetupNetwork& net = dialog.work.networks[static_cast<std::size_t>(net_index)];
    dialog.db_net = net_index;
    dialog.db_lin = std::ranges::any_of(net.interfaces, [](const SetupInterface& setup_interface) { return setup_interface.bus_type == BusType::kLin; });
    if (dialog.db_lin)
    {
        FileDialogOpen(dialog.db_dialog, FileDialogMode::kOpenMultiple, "Load LIN Databases", "",
                         {{"LIN Description Files (*.ldf)", "*.ldf"}, {"All Files", "*"}});
    }
    else
    {
        FileDialogOpen(dialog.db_dialog, FileDialogMode::kOpenMultiple, "Load CAN Databases", "", kCanDbReadFilters);
    }
}

void AddDatabases(SetupDialogState& dialog, SetupNetwork& net, const std::vector<std::string>& files)
{
    const bool lin = dialog.db_lin;
    for (const auto& path : files)
    {
        if (lin)
        {
            auto db = std::make_shared<LinDb>();
            if (!LinDbLoad(*db, path))
            {
                dialog.message = std::format("Failed to load LDF file {}: {}", path, db->last_error);
                continue;
            }
            // A duplicate is reloaded: the fresh copy replaces the old one.
            std::erase_if(net.lin_dbs, [&](const auto& database) { return database->path == path; });
            // Configure LIN interfaces that have no LDF yet, so starting works without visiting each page.
            for (auto& intf : net.interfaces)
            {
                if (intf.bus_type == BusType::kLin && intf.lin_ldf_path.empty())
                {
                    LinSetupApplyLdf(*db, intf);
                }
            }
            net.lin_dbs.push_back(std::move(db));
            continue;
        }
        if (!SetupAddCanDb(net, path))
        {
            dialog.message = std::format("Failed to load DBC file {}", path);
        }
    }
    SetupRebuildCache(dialog.work);
}

void Select(SetupDialogState& dialog, SetupSel sel, int net, int item = -1)
{
    dialog.sel = sel;
    dialog.net = net;
    dialog.item = item;
    dialog.row = -1;
}

void DrawTree(App& app, SetupDialogState& dialog)
{
    enum class Action { kNone, kAddInterface, kDeleteInterface, kAddDb, kDeleteCanDb, kDeleteLinDb, kReloadDbs };
    Action action = Action::kNone;
    int action_net = -1;
    int action_item = -1;
    const auto leaf = ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth;
    const auto branch = ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
    const auto sel_flag = [&](SetupSel sel, int n, int item = -1)
    { return dialog.sel == sel && dialog.net == n && dialog.item == item ? ImGuiTreeNodeFlags_Selected : 0; };
    const auto clicked = [&](SetupSel sel, int n, int item = -1)
    {
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left) || ImGui::IsItemClicked(ImGuiMouseButton_Right))
        {
            Select(dialog, sel, n, item);
        }
    };
    const auto menu = [&](const char* label, Action a, int net_index, int item = -1)
    {
        if (ImGui::MenuItem(label))
        {
            action = a;
            action_net = net_index;
            action_item = item;
        }
    };

    for (int n = 0; n < static_cast<int>(dialog.work.networks.size()); ++n)
    {
        SetupNetwork& net = dialog.work.networks[static_cast<std::size_t>(n)];
        ImGui::PushID(n);
        const bool net_open = ImGui::TreeNodeEx("##net", branch | sel_flag(SetupSel::kNetwork, n), "%s", net.name.c_str());
        clicked(SetupSel::kNetwork, n);
        if (net_open)
        {
            const bool if_open = ImGui::TreeNodeEx("##ifs", branch | sel_flag(SetupSel::kInterfaces, n), "Interfaces");
            clicked(SetupSel::kInterfaces, n);
            if (ImGui::BeginPopupContextItem())
            {
                menu("Add...", Action::kAddInterface, n);
                ImGui::EndPopup();
            }
            if (if_open)
            {
                for (int i = 0; i < static_cast<int>(net.interfaces.size()); ++i)
                {
                    const auto& intf = net.interfaces[static_cast<std::size_t>(i)];
                    const bool known = IfacesFind(app.ifaces, intf.driver, intf.name) >= 0;
                    ImGui::PushID(i);
                    ImGui::TreeNodeEx("##if", leaf | sel_flag(SetupSel::kInterface, n, i), "%s%s",
                                      known ? "" : "(unavailable) ", intf.name.c_str());
                    clicked(SetupSel::kInterface, n, i);
                    if (ImGui::BeginPopupContextItem())
                    {
                        menu("Delete", Action::kDeleteInterface, n, i);
                        ImGui::EndPopup();
                    }
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            const bool db_open = ImGui::TreeNodeEx("##dbs", branch | sel_flag(SetupSel::kDatabases, n), "Database");
            clicked(SetupSel::kDatabases, n);
            if (ImGui::BeginPopupContextItem())
            {
                menu("Add...", Action::kAddDb, n);
                ImGui::EndPopup();
            }
            if (db_open)
            {
                for (int i = 0; i < static_cast<int>(net.can_dbs.size()); ++i)
                {
                    ImGui::PushID(i);
                    ImGui::TreeNodeEx("##can", leaf | sel_flag(SetupSel::kCanDb, n, i), "%s",
                                      FileName(net.can_dbs[static_cast<std::size_t>(i)]->path).c_str());
                    clicked(SetupSel::kCanDb, n, i);
                    if (ImGui::BeginPopupContextItem())
                    {
                        menu("Delete", Action::kDeleteCanDb, n, i);
                        menu("Reload", Action::kReloadDbs, n, i);
                        ImGui::EndPopup();
                    }
                    ImGui::PopID();
                }
                for (int i = 0; i < static_cast<int>(net.lin_dbs.size()); ++i)
                {
                    ImGui::PushID(1000 + i);
                    ImGui::TreeNodeEx("##lin", leaf | sel_flag(SetupSel::kLinDb, n, i), "%s",
                                      FileName(net.lin_dbs[static_cast<std::size_t>(i)]->path).c_str());
                    clicked(SetupSel::kLinDb, n, i);
                    if (ImGui::BeginPopupContextItem())
                    {
                        menu("Delete", Action::kDeleteLinDb, n, i);
                        ImGui::EndPopup();
                    }
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }

    // Applied after the loop, so no vector changes while it is being drawn.
    if (action == Action::kNone)
    {
        return;
    }
    SetupNetwork& net = dialog.work.networks[static_cast<std::size_t>(action_net)];
    const auto item = static_cast<std::size_t>(action_item);
    switch (action)
    {
    case Action::kAddInterface:
        Select(dialog, SetupSel::kInterfaces, action_net);
        dialog.add_request = true; // opened by the page, where the popup lives
        break;
    case Action::kDeleteInterface:
        net.interfaces.erase(net.interfaces.begin() + static_cast<std::ptrdiff_t>(item));
        Select(dialog, SetupSel::kInterfaces, action_net);
        break;
    case Action::kAddDb:
        Select(dialog, SetupSel::kDatabases, action_net);
        ChooseDatabases(dialog, action_net);
        break;
    case Action::kDeleteCanDb:
        net.can_dbs.erase(net.can_dbs.begin() + static_cast<std::ptrdiff_t>(item));
        Select(dialog, SetupSel::kDatabases, action_net);
        SetupRebuildCache(dialog.work);
        break;
    case Action::kDeleteLinDb:
        net.lin_dbs.erase(net.lin_dbs.begin() + static_cast<std::ptrdiff_t>(item));
        Select(dialog, SetupSel::kDatabases, action_net);
        SetupRebuildCache(dialog.work);
        break;
    case Action::kReloadDbs:
    {
        std::vector<std::string> errors;
        if (!SetupReloadDatabases(dialog.work, &errors))
        {
            dialog.message = "Failed to reload: " + errors.front();
        }
        app.setup.generation++; // the CanDbs are shared with app.setup: signal pointers into them died
        Select(dialog, SetupSel::kDatabases, action_net);
        break;
    }
    case Action::kNone:
        break;
    }
}

// Multi-select list of the enumerated interfaces not yet in any network.
void DrawAddInterfacesPopup(App& app, SetupDialogState& dialog, SetupNetwork& net)
{
    bool open = true;
    if (!ImGui::BeginPopupModal("Add Interfaces", &open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        if (!open) // the title bar's X = Cancel
        {
            dialog.add_candidates.clear();
            dialog.add_checked.clear();
        }
        return;
    }
    if (dialog.add_candidates.empty() && dialog.add_checked.empty())
    {
        for (int i = 0; i < static_cast<int>(app.ifaces.size()); ++i)
        {
            const Iface& iface = app.ifaces[static_cast<std::size_t>(i)];
            if (!SetupInterfaceUsed(dialog.work, iface.ops->name, iface.info.name))
            {
                dialog.add_candidates.push_back(i);
            }
        }
        dialog.add_checked.assign(dialog.add_candidates.size(), 0);
    }
    if (ImGui::BeginTable("##cand", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(ImGui::GetFontSize() * 36, ImGui::GetFontSize() * 14)))
    {
        ImGui::TableSetupColumn("Device");
        ImGui::TableSetupColumn("Driver");
        ImGui::TableSetupColumn("Description");
        ImGui::TableHeadersRow();
        for (std::size_t k = 0; k < dialog.add_candidates.size(); ++k)
        {
            const Iface& iface = app.ifaces[static_cast<std::size_t>(dialog.add_candidates[k])];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(k));
            if (ImGui::Selectable(iface.info.name.c_str(), dialog.add_checked[k] != 0, ImGuiSelectableFlags_SpanAllColumns))
            {
                dialog.add_checked[k] = dialog.add_checked[k] ? 0 : 1;
            }
            VimYankTableRow({{.label = "Device", .text = iface.info.name}, {.label = "Driver", .text = iface.ops->name},
                                {.label = "Description", .text = iface.info.details}},
                               true);
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(iface.ops->name);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(iface.info.details.c_str());
        }
        VimYankEndTable();
    }
    const bool ok = ImGui::Button("OK", ImVec2(ImGui::GetFontSize() * 6, 0));
    ImGui::SameLine();
    if (ok || ImGui::Button("Cancel", ImVec2(ImGui::GetFontSize() * 6, 0)) || ImGui::Shortcut(ImGuiKey_Escape))
    {
        for (std::size_t k = 0; ok && k < dialog.add_candidates.size(); ++k)
        {
            if (dialog.add_checked[k])
            {
                const Iface& iface = app.ifaces[static_cast<std::size_t>(dialog.add_candidates[k])];
                net.interfaces.push_back({.driver = iface.ops->name, .name = iface.info.name, .bus_type = iface.info.bus_type});
            }
        }
        dialog.add_candidates.clear();
        dialog.add_checked.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void DrawInterfacesPage(App& app, SetupDialogState& dialog, SetupNetwork& net)
{
    ImGui::TextUnformatted("Interfaces assigned to this network:");
    if (ImGui::BeginTable("##ifs", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0, -ImGui::GetFrameHeightWithSpacing())))
    {
        ImGui::TableSetupColumn("Device");
        ImGui::TableSetupColumn("Driver");
        ImGui::TableSetupColumn("Bitrate");
        ImGui::TableSetupColumn("Link");
        ImGui::TableHeadersRow();
        for (int i = 0; i < static_cast<int>(net.interfaces.size()); ++i)
        {
            const auto& intf = net.interfaces[static_cast<std::size_t>(i)];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            if (ImGui::Selectable(intf.name.c_str(), dialog.row == i, ImGuiSelectableFlags_SpanAllColumns))
            {
                dialog.row = i;
            }
            VimYankTableRow({{.label = "Device", .text = intf.name}, {.label = "Driver", .text = intf.driver},
                                {.label = "Bitrate", .text = std::to_string(intf.bus_type == BusType::kLin ? intf.lin_baudrate : intf.bitrate)}},
                               true);
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(intf.driver.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%u", intf.bus_type == BusType::kLin ? intf.lin_baudrate : intf.bitrate);
            ImGui::TableNextColumn();
            if (const int idx = IfacesFind(app.ifaces, intf.driver, intf.name); idx >= 0)
            {
                DrawLinkButtons(app, app.ifaces[static_cast<std::size_t>(idx)]);
            }
        }
        VimYankEndTable();
    }
    if (ImGui::Button("Add Interface...") || dialog.add_request)
    {
        dialog.add_request = false;
        dialog.add_candidates.clear();
        dialog.add_checked.clear();
        ImGui::OpenPopup("Add Interfaces");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(dialog.row < 0 || dialog.row >= static_cast<int>(net.interfaces.size()));
    if (ImGui::Button("Remove Interface"))
    {
        net.interfaces.erase(net.interfaces.begin() + dialog.row);
        dialog.row = -1;
    }
    ImGui::EndDisabled();
    if (kSocketcanAvailable)
    {
        ImGui::SameLine();
    }
    DrawNewVcanButton(app); // then "Add Interface..." picks it up
    DrawAddInterfacesPopup(app, dialog, net);
}

void DrawDatabasesPage(App& app, SetupDialogState& dialog, SetupNetwork& net)
{
    const int can_count = static_cast<int>(net.can_dbs.size());
    const int total = can_count + static_cast<int>(net.lin_dbs.size());
    if (ImGui::BeginTable("##dbs", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0, -ImGui::GetFrameHeightWithSpacing())))
    {
        ImGui::TableSetupColumn("Filename");
        ImGui::TableSetupColumn("Path");
        ImGui::TableHeadersRow();
        for (int i = 0; i < total; ++i)
        {
            const std::string& path = i < can_count ? net.can_dbs[static_cast<std::size_t>(i)]->path
                                                    : net.lin_dbs[static_cast<std::size_t>(i - can_count)]->path;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            if (ImGui::Selectable(FileName(path).c_str(), dialog.row == i, ImGuiSelectableFlags_SpanAllColumns))
            {
                dialog.row = i;
            }
            VimYankTableRow({{.label = "Filename", .text = FileName(path)}, {.label = "Path", .text = path}}, true);
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(Directory(path).c_str());
        }
        VimYankEndTable();
    }
    if (ImGui::Button("Add Database..."))
    {
        ChooseDatabases(dialog, dialog.net);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(dialog.row < 0 || dialog.row >= total);
    if (ImGui::Button("Remove Database"))
    {
        if (dialog.row < can_count)
        {
            net.can_dbs.erase(net.can_dbs.begin() + dialog.row);
        }
        else
        {
            net.lin_dbs.erase(net.lin_dbs.begin() + (dialog.row - can_count));
        }
        dialog.row = -1;
        SetupRebuildCache(dialog.work);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Reload DBC"))
    {
        std::vector<std::string> errors;
        if (!SetupReloadDatabases(dialog.work, &errors))
        {
            dialog.message = "Failed to reload: " + errors.front();
        }
        app.setup.generation++; // the CanDbs are shared with app.setup: signal pointers into them died
    }
}

void DrawPageWidgets(App& app, SetupDialogState& dialog, SetupNetwork& net)
{
    switch (dialog.sel)
    {
    case SetupSel::kNetwork:
        ImGui::TextUnformatted("Network name:");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##name", &net.name);
        break;
    case SetupSel::kInterfaces:
        DrawInterfacesPage(app, dialog, net);
        break;
    case SetupSel::kDatabases:
    case SetupSel::kCanDb:
    case SetupSel::kLinDb:
        DrawDatabasesPage(app, dialog, net);
        break;
    case SetupSel::kInterface:
    {
        if (dialog.item < 0 || dialog.item >= static_cast<int>(net.interfaces.size()))
        {
            break;
        }
        SetupInterface& intf = net.interfaces[static_cast<std::size_t>(dialog.item)];
        const int idx = IfacesFind(app.ifaces, intf.driver, intf.name);
        static const IfaceInfo kUnavailable{.details = "(interface not available)"};
        const Iface* iface = idx >= 0 ? &app.ifaces[static_cast<std::size_t>(idx)] : nullptr;
        const IfaceInfo& info = iface ? iface->info : kUnavailable;
        if (intf.bus_type == BusType::kLin)
        {
            DrawLinSetupPage(info, net, intf, dialog.frame_defaults);
        }
        else
        {
            DrawCanSetupPage(info, intf);
        }
        break;
    }
    case SetupSel::kNone:
        break;
    }
}

void DrawPage(App& app, SetupDialogState& dialog)
{
    if (dialog.net < 0 || dialog.net >= static_cast<int>(dialog.work.networks.size()))
    {
        return;
    }
    SetupNetwork& net = dialog.work.networks[static_cast<std::size_t>(dialog.net)];
    // Ids per network and item: a field still active when the tree selects another network
    // would otherwise write its buffer into that one (same "##name" id).
    ImGui::PushID(dialog.net);
    ImGui::PushID(dialog.item);
    DrawPageWidgets(app, dialog, net);
    ImGui::PopID();
    ImGui::PopID();
}

} // namespace

void SetupDialogOpen(App& app, SetupDialogState& dialog)
{
    dialog.work = app.setup;
#ifdef __linux__ // SocketCAN only there
    // Without root SocketCAN interfaces default to "configured by OS", as in the Qt build.
    if (geteuid() != 0)
    {
        for (auto& net : dialog.work.networks)
        {
            for (auto& intf : net.interfaces)
            {
                if (intf.driver == "SocketCAN")
                {
                    intf.configure = false;
                }
            }
        }
    }
#endif
    Select(dialog, dialog.work.networks.empty() ? SetupSel::kNone : SetupSel::kNetwork, dialog.work.networks.empty() ? -1 : 0);
    dialog.message.clear();
    dialog.open_request = true;
}

void DrawSetupDialog(App& app, SetupDialogState& dialog)
{
    if (dialog.open_request)
    {
        ImGui::OpenPopup("Measurement Setup");
        dialog.open_request = false;
    }
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(em * 60, em * 36), ImGuiCond_Appearing);
    bool open = true; // the title bar's X = Cancel; s.work is copied afresh on the next open
    if (!ImGui::BeginPopupModal("Measurement Setup", &open))
    {
        return;
    }
    const float footer = ImGui::GetFrameHeightWithSpacing() * 2;
    ImGui::BeginChild("##left", ImVec2(em * 16, -footer), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
    DrawTree(app, dialog);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##page", ImVec2(0, -footer), ImGuiChildFlags_Borders);
    DrawPage(app, dialog);
    ImGui::EndChild();
    if (const auto files = FileDialogDraw(dialog.db_dialog);
        !files.empty() && dialog.db_net >= 0 && dialog.db_net < static_cast<int>(dialog.work.networks.size()))
    {
        AddDatabases(dialog, dialog.work.networks[static_cast<std::size_t>(dialog.db_net)], files);
    }

    if (ImGui::Button("Add Network"))
    {
        std::string name;
        for (int i = 1; name.empty() || SetupFindNetwork(dialog.work, name); ++i)
        {
            name = std::format("Network {}", i);
        }
        dialog.work.networks.push_back({.name = name});
        Select(dialog, SetupSel::kNetwork, static_cast<int>(dialog.work.networks.size()) - 1);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(dialog.sel != SetupSel::kNetwork);
    if (ImGui::Button("Remove Network"))
    {
        dialog.work.networks.erase(dialog.work.networks.begin() + dialog.net);
        SetupRebuildCache(dialog.work);
        Select(dialog, SetupSel::kNone, -1);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Refresh"))
    {
        IfacesDefaultSetup(app.ifaces, dialog.work); // the Qt "refresh networks": one network per interface
        Select(dialog, dialog.work.networks.empty() ? SetupSel::kNone : SetupSel::kNetwork, dialog.work.networks.empty() ? -1 : 0);
    }
    if (!dialog.message.empty())
    {
        ImGui::SameLine();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kError)), "%s", dialog.message.c_str());
    }

    const float button_width = em * 6;
    ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - button_width * 2 - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::Button("OK", ImVec2(button_width, 0)))
    {
        app.setup = std::move(dialog.work);
        SetupRebuildCache(app.setup); // bumps generation past the copy's: consumers re-resolve
        dialog.work = {};
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(button_width, 0)) || ImGui::Shortcut(ImGuiKey_Escape))
    {
        dialog.work = {};
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

CanTimingLists CanSetupSnap(const IfaceInfo& info, SetupInterface& intf)
{
    CanTimingLists lists;
    const auto& timings = info.bitrates;
    if (timings.empty())
    {
        return lists;
    }
    const auto snap = [](unsigned& value, const std::vector<unsigned>& values)
    {
        if (!values.empty() && !Contains(values, value))
        {
            value = values.front();
        }
    };
    lists.bitrates = TimingValues(timings, [](const CanTiming&) { return true; }, [](const CanTiming& c) { return c.bitrate; });
    snap(intf.bitrate, lists.bitrates);
    lists.sample_points = TimingValues(timings, [&](const CanTiming& c) { return c.bitrate == intf.bitrate; },
                                        [](const CanTiming& c) { return c.sample_point; });
    snap(intf.sample_point, lists.sample_points);
    lists.fd_bitrates = TimingValues(timings, [&](const CanTiming& c) { return c.bitrate == intf.bitrate && c.bitrate_fd > 0; },
                                      [](const CanTiming& c) { return c.bitrate_fd; });
    if (!Contains(lists.fd_bitrates, intf.fd_bitrate))
    {
        intf.fd_bitrate = lists.fd_bitrates.empty() ? 0 : lists.fd_bitrates.front();
    }
    lists.fd_sample_points = TimingValues(timings, [&](const CanTiming& c) { return c.bitrate_fd == intf.fd_bitrate; },
                                           [](const CanTiming& can_timing) { return can_timing.sample_point_fd; });
    snap(intf.fd_sample_point, lists.fd_sample_points);
    intf.can_fd = intf.fd_bitrate > 0 || intf.is_custom_fd_bitrate;
    return lists;
}

uint32_t CustomBitrateClamp(uint32_t value) noexcept
{
    const uint32_t div = std::max<uint32_t>((value >> 16) & 0xFF, 1);
    const uint32_t seg1 = std::max<uint32_t>((value >> 8) & 0xFF, 2);
    const uint32_t seg2 = std::clamp<uint32_t>(value & 0xFF, 2, 128);
    return div << 16 | seg1 << 8 | seg2;
}

uint32_t CustomFdBitrateClamp(uint32_t value) noexcept
{
    const uint32_t div = std::clamp<uint32_t>((value >> 16) & 0xFF, 1, 32);
    const uint32_t seg1 = std::clamp<uint32_t>((value >> 8) & 0xFF, 1, 32);
    const uint32_t seg2 = std::clamp<uint32_t>(value & 0xFF, 1, 16);
    return div << 16 | seg1 << 8 | seg2;
}

namespace
{

void DrawCanSetupPage(const IfaceInfo& info, SetupInterface& intf)
{
    const CanTimingLists lists = CanSetupSnap(info, intf);
    InterfaceHeader(info, intf);
    const uint32_t caps = info.capabilities;

    ImGui::SeparatorText("CAN Setting / CAN FD Arbitration Phase Setting");
    ImGui::BeginDisabled(intf.is_custom_bitrate);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    ValueCombo("Bitrate", intf.bitrate, lists.bitrates, BitrateStr);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
    ValueCombo("Sample Point", intf.sample_point, lists.sample_points, SamplePointStr);
    ImGui::EndDisabled();

    ImGui::SeparatorText("CAN FD Data Phase Setting");
    ImGui::BeginDisabled(intf.is_custom_fd_bitrate || !Has(caps, iface_cap::kCanfd));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    ValueCombo("Data Bitrate", intf.fd_bitrate, lists.fd_bitrates, BitrateStr);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
    ValueCombo("Data Sample Point", intf.fd_sample_point, lists.fd_sample_points, SamplePointStr);
    ImGui::EndDisabled();

    ImGui::SeparatorText("Options");
    bool by_os = !intf.configure;
    ImGui::BeginDisabled(!Has(caps, iface_cap::kConfigOs));
    if (ImGui::Checkbox("Configured by OS", &by_os))
    {
        intf.configure = !by_os;
    }
    ImGui::EndDisabled();
    const auto option = [&](const char* label, bool& flag, uint32_t cap)
    {
        ImGui::BeginDisabled(!intf.configure || !Has(caps, cap));
        ImGui::Checkbox(label, &flag);
        ImGui::EndDisabled();
    };
    option("Bus Monitoring Mode (Listen Only)", intf.listen_only, iface_cap::kListenOnly);
    option("Auto-Restart on Bus-Off Condition", intf.auto_restart, iface_cap::kAutoRestart);
    option("Custom Bitrate + Sample Point", intf.is_custom_bitrate, iface_cap::kCustomBitrate);
    ImGui::BeginDisabled(!intf.is_custom_bitrate);
    CustomField("##custom", intf.custom_bitrate, CustomBitrateClamp);
    ImGui::EndDisabled();
    option("Custom CAN FD Data Bitrate + Sample Point", intf.is_custom_fd_bitrate, iface_cap::kCustomCanfdBitrate);
    ImGui::BeginDisabled(!intf.is_custom_fd_bitrate);
    CustomField("##customfd", intf.custom_fd_bitrate, CustomFdBitrateClamp);
    ImGui::EndDisabled();
    intf.can_fd = intf.fd_bitrate > 0 || intf.is_custom_fd_bitrate;
}

} // namespace

void LinSetupApplyLdf(const LinDb& db, SetupInterface& intf)
{
    static constexpr std::pair<std::string_view, LinProtocolVersion> kVersions[] = {
        {"1.3", LinProtocolVersion::kV13}, {"2.0", LinProtocolVersion::kV20}, {"2.1", LinProtocolVersion::kV21},
        {"2.2", LinProtocolVersion::kV22}, {"2.2A", LinProtocolVersion::kV22A},
    };
    intf.lin_ldf_path = db.path;
    intf.lin_baudrate = static_cast<unsigned>(db.speed_bps);
    intf.lin_timebase_ms = static_cast<uint8_t>(std::clamp(db.master_timebase_ms, 0.0, 255.0));
    intf.lin_jitter_us = static_cast<uint16_t>(std::clamp(db.master_jitter_ms * 1000.0, 0.0, 65535.0));
    for (const auto& [name, version] : kVersions)
    {
        if (db.protocol_version == name)
        {
            intf.lin_protocol = version;
        }
    }
}

namespace
{

void DrawLinSetupPage(const IfaceInfo& info, const SetupNetwork& net, SetupInterface& intf, LinFrameDefaultsState& lin_frame_defaults)
{
    InterfaceHeader(info, intf);
    const bool cap_master = Has(info.capabilities, iface_cap::kLinMaster);
    const bool cap_slave = Has(info.capabilities, iface_cap::kLinSlave);

    ImGui::SeparatorText("Options");
    ImGui::Checkbox("Use Classic Checksum (LIN 1.x)", &intf.lin_checksum_classic);
    if (cap_slave)
    {
        ImGui::Checkbox("Listen Only (Slave)", &intf.lin_listen_only);
    }
    else
    {
        intf.lin_listen_only = false;
    }

    ImGui::SeparatorText("LIN Configuration");
    const bool has_ldfs = !net.lin_dbs.empty();
    ImGui::BeginDisabled(!has_ldfs);
    int ldf = 0;
    for (int i = 0; i < static_cast<int>(net.lin_dbs.size()); ++i)
    {
        if (net.lin_dbs[static_cast<std::size_t>(i)]->path == intf.lin_ldf_path)
        {
            ldf = i;
        }
    }
    const LinDb* db = has_ldfs ? net.lin_dbs[static_cast<std::size_t>(ldf)].get() : nullptr;
    if (db && intf.lin_ldf_path != db->path)
    {
        LinSetupApplyLdf(*db, intf); // first visit or a stale path: take the LDF's settings
    }
    const float combo_width = ImGui::GetFontSize() * 12;
    ImGui::SetNextItemWidth(combo_width);
    if (ImGui::BeginCombo("LDF File", db ? FileName(db->path).c_str() : ""))
    {
        for (int i = 0; i < static_cast<int>(net.lin_dbs.size()); ++i)
        {
            const LinDb& d = *net.lin_dbs[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            if (ImGui::Selectable(FileName(d.path).c_str(), i == ldf) && i != ldf)
            {
                LinSetupApplyLdf(d, intf);
                db = &d;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }

    std::vector<unsigned> bauds = {1000, 2400, 4800, 9600, 19200, 20000};
    if (!Contains(bauds, intf.lin_baudrate))
    {
        bauds.push_back(intf.lin_baudrate);
    }
    ImGui::SetNextItemWidth(combo_width);
    ValueCombo("Baud Rate", intf.lin_baudrate, bauds, BitrateStr);

    static constexpr const char* kProtocols[] = {"LIN 1.3", "LIN 2.0", "LIN 2.1", "LIN 2.2", "LIN 2.2A"};
    int proto = std::clamp(static_cast<int>(intf.lin_protocol), 0, 4);
    ImGui::SetNextItemWidth(combo_width);
    if (ImGui::Combo("Protocol Version", &proto, kProtocols, 5))
    {
        intf.lin_protocol = static_cast<LinProtocolVersion>(proto);
    }

    // Schedule table by name; falls back to the first table.
    if (db && !db->schedule_tables.empty())
    {
        const auto& tables = db->schedule_tables;
        auto it = std::ranges::find(tables, intf.lin_schedule_table, &LinScheduleTable::name);
        if (it == tables.end())
        {
            it = tables.begin();
        }
        intf.lin_schedule_table = it->name;
        intf.lin_schedule_table_index = static_cast<uint8_t>(it - tables.begin());
    }
    ImGui::SetNextItemWidth(combo_width);
    if (ImGui::BeginCombo("Schedule Table", intf.lin_schedule_table.c_str()))
    {
        for (std::size_t i = 0; db && i < db->schedule_tables.size(); ++i)
        {
            const auto& name = db->schedule_tables[i].name;
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(name.c_str(), name == intf.lin_schedule_table))
            {
                intf.lin_schedule_table = name;
                intf.lin_schedule_table_index = static_cast<uint8_t>(i);
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }

    // Node mode: forced when the device supports only one, or by listen-only.
    if (db)
    {
        if (cap_master && !cap_slave)
        {
            intf.lin_node_mode = LinNodeMode::kMaster;
        }
        else if ((cap_slave && !cap_master) || intf.lin_listen_only)
        {
            intf.lin_node_mode = LinNodeMode::kSlave;
        }
        else if (intf.lin_node_mode == LinNodeMode::kMonitor)
        {
            intf.lin_node_mode = LinNodeMode::kMaster;
        }
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Node Mode:");
    ImGui::SameLine();
    ImGui::BeginDisabled(!cap_master || intf.lin_listen_only);
    if (ImGui::RadioButton("Master", intf.lin_node_mode == LinNodeMode::kMaster))
    {
        intf.lin_node_mode = LinNodeMode::kMaster;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!cap_slave && cap_master);
    if (ImGui::RadioButton("Slave", intf.lin_node_mode == LinNodeMode::kSlave))
    {
        intf.lin_node_mode = LinNodeMode::kSlave;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool slave = intf.lin_node_mode == LinNodeMode::kSlave;
    if (db && slave && !db->slave_nodes.empty() && std::ranges::find(db->slave_nodes, intf.lin_slave_node) == db->slave_nodes.end())
    {
        intf.lin_slave_node = db->slave_nodes.front();
    }
    if (!slave)
    {
        intf.lin_slave_node.clear();
    }
    ImGui::BeginDisabled(!slave);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    if (ImGui::BeginCombo("##slave", intf.lin_slave_node.c_str()))
    {
        for (std::size_t i = 0; db && i < db->slave_nodes.size(); ++i)
        {
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(db->slave_nodes[i].c_str(), db->slave_nodes[i] == intf.lin_slave_node))
            {
                intf.lin_slave_node = db->slave_nodes[i];
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();

    ImGui::TextDisabled("Timebase:");
    ImGui::SameLine();
    ImGui::TextUnformatted(db ? std::format("{} ms", db->master_timebase_ms).c_str() : "-");
    ImGui::SameLine(0, ImGui::GetFontSize() * 2);
    ImGui::TextDisabled("Jitter:");
    ImGui::SameLine();
    ImGui::TextUnformatted(db ? std::format("{} ms", db->master_jitter_ms).c_str() : "-");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Frame Defaults:");
    ImGui::SameLine();
    if (ImGui::Button("Configure...") && db)
    {
        lin_frame_defaults.node = slave ? intf.lin_slave_node : db->master_node;
        lin_frame_defaults.frame = 0;
        lin_frame_defaults.open_request = true;
    }
    ImGui::EndDisabled();
    if (db)
    {
        DrawLinFrameDefaults(*db, intf, lin_frame_defaults);
    }
}

} // namespace

void LinSignalWriteRaw(std::span<uint8_t> data, const LinSignal& sig, uint64_t raw) noexcept
{
    for (unsigned i = 0; i < sig.bit_length && i < 64; ++i)
    {
        const unsigned pos = sig.bit_offset + i;
        if (pos / 8 >= data.size())
        {
            break;
        }
        const auto mask = static_cast<uint8_t>(1u << (pos % 8));
        data[pos / 8] = static_cast<uint8_t>(((raw >> i) & 1u) ? data[pos / 8] | mask : data[pos / 8] & ~mask);
    }
}

std::vector<uint8_t> LinFrameInitData(const LinFrame& frame)
{
    std::vector<uint8_t> data(frame.length, 0);
    for (const auto& sig : frame.signals)
    {
        LinSignalWriteRaw(data, sig, sig.init_value);
    }
    return data;
}

namespace
{

void DrawLinFrameDefaults(const LinDb& db, SetupInterface& intf, LinFrameDefaultsState& fd)
{
    if (fd.open_request)
    {
        ImGui::OpenPopup("LIN Frame Default Data");
        fd.open_request = false;
    }
    ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 36, 0), ImGuiCond_Appearing);
    bool open = true; // edits apply live, so X and Esc are OK
    if (!ImGui::BeginPopupModal("LIN Frame Default Data", &open))
    {
        return;
    }
    std::vector<const LinFrame*> frames;
    for (const auto& [id, lin_frame] : db.frames)
    {
        if (fd.node.empty() || lin_frame.publisher == fd.node)
        {
            frames.push_back(&lin_frame);
        }
    }
    fd.frame = frames.empty() ? 0 : std::clamp(fd.frame, 0, static_cast<int>(frames.size()) - 1);
    const auto label = [](const LinFrame& f) { return std::format("{} (0x{:02X})", f.name, f.id); };
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##frame", frames.empty() ? "" : label(*frames[static_cast<std::size_t>(fd.frame)]).c_str()))
    {
        for (int i = 0; i < static_cast<int>(frames.size()); ++i)
        {
            ImGui::PushID(i);
            if (ImGui::Selectable(label(*frames[static_cast<std::size_t>(i)]).c_str(), i == fd.frame))
            {
                fd.frame = i;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }

    if (!frames.empty())
    {
        const LinFrame& frame = *frames[static_cast<std::size_t>(fd.frame)];
        auto& data = intf.lin_frame_defaults[frame.id];
        if (data.size() != frame.length)
        {
            data.assign(frame.length, 0);
        }
        ImGui::SeparatorText("Bytes (hex)");
        for (std::size_t i = 0; i < data.size(); ++i)
        {
            ImGui::PushID(static_cast<int>(i));
            if (i > 0)
            {
                ImGui::SameLine();
            }
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 2);
            ImGui::InputScalar("##b", ImGuiDataType_U8, &data[i], nullptr, nullptr, "%02X", ImGuiInputTextFlags_CharsHexadecimal);
            ImGui::PopID();
        }
        ImGui::SeparatorText("Signals");
        if (ImGui::BeginTable("##sigs", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
        {
            ImGui::TableSetupColumn("Signal", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Raw Value");
            ImGui::TableSetupColumn("Physical");
            ImGui::TableSetupColumn("Unit");
            ImGui::TableHeadersRow();
            for (std::size_t i = 0; i < frame.signals.size(); ++i)
            {
                const LinSignal& sig = frame.signals[i];
                uint64_t raw = LinSignalExtractRaw(sig, data);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(sig.name.c_str());
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(i));
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
                if (ImGui::InputScalar("##raw", ImGuiDataType_U64, &raw))
                {
                    const uint64_t max = sig.bit_length >= 64 ? ~0ull : (1ull << sig.bit_length) - 1;
                    LinSignalWriteRaw(data, sig, std::min(raw, max));
                }
                ImGui::PopID();
                ImGui::TableNextColumn();
                ImGui::Text("%.3f", LinSignalRawToPhysical(sig, LinSignalExtractRaw(sig, data)));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(sig.unit.c_str());
                VimYankTableRow({{.label = "Signal", .text = sig.name},
                                    {.label = "Raw Value", .text = std::to_string(LinSignalExtractRaw(sig, data))},
                                    {.label = "Physical", .text = std::format("{:.3f}", LinSignalRawToPhysical(sig, LinSignalExtractRaw(sig, data)))},
                                    {.label = "Unit", .text = sig.unit}});
            }
            VimYankEndTable();
        }
        if (ImGui::Button("Reset Values"))
        {
            data = LinFrameInitData(frame);
        }
        ImGui::SameLine();
    }
    if (ImGui::Button("OK", ImVec2(ImGui::GetFontSize() * 6, 0)) || ImGui::Shortcut(ImGuiKey_Escape))
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace

bool SetupInterfaceUsed(const Setup& setup, std::string_view driver, std::string_view name)
{
    return std::ranges::any_of(setup.networks, [&](const SetupNetwork& network)
                               { return std::ranges::any_of(network.interfaces, [&](const SetupInterface& setup_interface)
                                                            { return setup_interface.driver == driver && setup_interface.name == name; }); });
}
