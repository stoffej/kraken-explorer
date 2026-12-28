#include "ui/settings.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <system_error>

#include <imgui_internal.h> // ImGuiSettingsHandler, ImHashStr
#include <pugixml.hpp>

#include "app.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/text.h"

namespace
{

constexpr int kWorkspaceVersion = 2;
constexpr std::string_view kIniType = "Kraken";

constexpr std::string_view kThemeNames[] = {"system", "light", "dark"};

void* IniReadOpen(ImGuiContext*, ImGuiSettingsHandler* handler, const char* name)
{
    return std::string_view(name) == "Settings" ? handler->UserData : nullptr;
}

void IniReadLine(ImGuiContext*, ImGuiSettingsHandler*, void* entry, const char* line)
{
    SettingsIniReadLine(*static_cast<App*>(entry), line);
}

void IniWriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf)
{
    std::string body;
    SettingsIniWrite(*static_cast<const App*>(handler->UserData), body);
    buf->appendf("[%s][Settings]\n", kIniType.data());
    buf->append(body.c_str());
    buf->append("\n");
}

std::filesystem::path ConfigDir()
{
    const std::filesystem::path dir = PlatformConfigDir();
    return dir.empty() ? dir : dir / "kraken-explorer";
}

} // namespace

void SettingsIniWrite(const App& app, std::string& out)
{
    const auto line = [&out](std::string_view key, const auto& value) { out += std::format("{}={}\n", key, value); };
    line("ui/theme", kThemeNames[static_cast<int>(app.settings.theme)]);
    line("ui/font_scale", app.settings.font_scale_pct);
    line("update/check", app.settings.update_check ? 1 : 0);
    line("uds/addr_ext", app.settings.uds_addr_ext ? 1 : 0);
    line("n2k/enabled", app.settings.n2k ? 1 : 0);
    line("uds/fd", app.uds.fd ? 1 : 0);
    line("uds/brs", app.uds.brs ? 1 : 0);
    line("uds/txlen", app.uds.tx_len_idx);
    line("uds/padding", app.uds.padding);
    line("uds/p2", app.uds.p2);
    line("uds/p2star", app.uds.p2_star);
    line("uds/tester", app.uds.tester);
    for (const UdsEcu& ecu : app.uds.learner.ecus)
    {
        if (!ecu.name.empty()) // only the ones the user named are worth keeping
        {
            line("uds/ecu", std::format("{} {} {:X} {:X} {}", ecu.iface, ecu.extended ? 1 : 0, ecu.tx_id, ecu.rx_id, ecu.name));
        }
    }
    line("mainWindow/CANblaster", app.menu.canblaster ? 1 : 0);
    for (std::size_t i = 0; i < app.menu.chords.size(); ++i)
    {
        if (app.menu.chords[i] != kChordDefault)
        {
            const std::string_view label = CommandLabel(static_cast<Command>(i));
            line(std::format("shortcut/{}", label.substr(0, label.find("##"))), ChordName(app.menu.chords[i]));
        }
    }
    line("trace/maxSize", app.trace.max_size);
    const RecordingConfig& rec = app.recorder.config;
    line("recording/folder", rec.folder);
    line("recording/fileNamePattern", rec.file_name_pattern);
    line("recording/format", TraceFormatName(rec.format));
    line("recording/splitSizeMb", rec.split_size_mb);
    line("recording/stayArmed", rec.stay_armed ? 1 : 0);
    for (const auto& path : app.menu.recent_files)
    {
        line("recentFiles/list", path); // repeated, newest first
    }
    // Tabs of the last session, so the dock layout in the same ini finds its dockspaces again.
    for (const auto& tab : app.workspace.tabs)
    {
        line("workspace/tab", std::format("{} {}", tab.uid, tab.title));
    }
    line("workspace/currentTab", app.workspace.current);
}

void SettingsIniReadLine(App& app, std::string_view line)
{
    const auto equals_pos = line.find('=');
    if (equals_pos == std::string_view::npos)
    {
        return;
    }
    const std::string_view key = line.substr(0, equals_pos);
    const std::string_view value = line.substr(equals_pos + 1);
    RecordingConfig& rec = app.recorder.config;
    int number = 0;
    if (key == "ui/theme")
    {
        if (const auto* it = std::ranges::find(kThemeNames, value); it != std::end(kThemeNames))
        {
            app.settings.theme = static_cast<ThemeMode>(it - std::begin(kThemeNames));
        }
    }
    else if (key == "ui/font_scale" && ParseNumber(value, number))
    {
        app.settings.font_scale_pct = std::clamp(number, 50, 300);
    }
    else if (key == "update/check")
    {
        app.settings.update_check = value == "1";
    }
    else if (key == "uds/addr_ext")
    {
        app.settings.uds_addr_ext = value == "1";
    }
    else if (key == "n2k/enabled")
    {
        app.settings.n2k = value == "1";
    }
    else if (key == "uds/fd")
    {
        app.uds.fd = value == "1";
    }
    else if (key == "uds/brs")
    {
        app.uds.brs = value == "1";
    }
    else if (key == "uds/txlen" && ParseNumber(value, number))
    {
        app.uds.tx_len_idx = std::clamp(number, 0, 7);
    }
    else if (key == "uds/padding")
    {
        app.uds.padding = value;
    }
    else if (key == "uds/p2")
    {
        app.uds.p2 = value;
    }
    else if (key == "uds/p2star")
    {
        app.uds.p2_star = value;
    }
    else if (key == "uds/tester")
    {
        app.uds.tester = value;
    }
    else if (key == "uds/ecu")
    {
        // "<iface> <ext> <txHex> <rxHex> <name...>"
        std::string ecu_text(value);
        unsigned iface = 0, ext = 0;
        uint32_t tx = 0, rx = 0;
        char name[128] = {0};
        if (std::sscanf(ecu_text.c_str(), "%u %u %x %x %127[^\n]", &iface, &ext, &tx, &rx, name) >= 4)
        {
            UdsLearnerAdd(app.uds.learner, {.iface = static_cast<uint16_t>(iface), .extended = ext != 0,
                                              .tx_id = tx, .rx_id = rx, .name = name});
        }
    }
    else if (key == "mainWindow/CANblaster")
    {
        app.menu.canblaster = value == "1";
    }
    else if (key.starts_with("shortcut/"))
    {
        const Command cmd = CommandByLabel(key.substr(9));
        if (const int chord = ChordParse(value); cmd != Command::kCount && chord >= 0)
        {
            app.menu.chords[static_cast<std::size_t>(cmd)] = chord;
        }
    }
    else if (key == "trace/maxSize" && ParseNumber(value, number) && number >= 1000)
    {
        app.trace.max_size = static_cast<uint64_t>(std::min(number, 10000000));
    }
    else if (key == "recording/folder")
    {
        rec.folder = value;
    }
    else if (key == "recording/fileNamePattern" && !value.empty())
    {
        rec.file_name_pattern = value;
    }
    else if (key == "recording/format")
    {
        rec.format = TraceFormatFromName(value).value_or(rec.format);
    }
    else if (key == "recording/splitSizeMb" && ParseNumber(value, number) && number >= 0)
    {
        rec.split_size_mb = number;
    }
    else if (key == "recording/stayArmed")
    {
        rec.stay_armed = value == "1";
    }
    else if (key == "recentFiles/list" && !value.empty() && app.menu.recent_files.size() < kMaxRecentFiles)
    {
        app.menu.recent_files.emplace_back(value);
    }
    else if (key == "workspace/tab")
    {
        unsigned uid = 0;
        const auto space_pos = value.find(' ');
        const auto dup = [&] { return std::ranges::any_of(app.workspace.tabs, [&](const WorkspaceTab& tab) { return tab.uid == uid; }); };
        if (space_pos != std::string_view::npos && ParseNumber(value.substr(0, space_pos), uid) && uid > 0 && !dup())
        {
            WorkspaceAddTab(app.workspace, std::string(value.substr(space_pos + 1)), uid);
        }
    }
    else if (key == "workspace/currentTab" && ParseNumber(value, number) && number >= 0
             && number < static_cast<int>(app.workspace.tabs.size()))
    {
        app.workspace.current = number;
    }
}

std::string SettingsStripIni(std::string_view ini)
{
    std::string out;
    bool skip = false;
    while (!ini.empty())
    {
        const auto newline_pos = ini.find('\n');
        const std::string_view line = ini.substr(0, newline_pos == std::string_view::npos ? ini.size() : newline_pos + 1);
        ini.remove_prefix(line.size());
        if (line.starts_with('['))
        {
            skip = line.starts_with(std::format("[{}]", kIniType));
        }
        if (!skip)
        {
            out += line;
        }
    }
    return out;
}

void SettingsInit(App& app)
{
    ImGuiSettingsHandler handler;
    handler.TypeName = kIniType.data();
    handler.TypeHash = ImHashStr(handler.TypeName);
    handler.ReadOpenFn = IniReadOpen;
    handler.ReadLineFn = IniReadLine;
    handler.WriteAllFn = IniWriteAll;
    handler.UserData = &app;
    ImGui::AddSettingsHandler(&handler);

    app.settings.os_dark = ThemeOsPrefersDark();
    const std::filesystem::path dir = ConfigDir();
    std::error_code ec;
    if (dir.empty() || (std::filesystem::create_directories(dir, ec), ec))
    {
        LogWarning(std::format("No config directory ({}), settings are not saved", ec.message()));
        return;
    }
    app.settings.ini_path = (dir / "kraken-explorer.ini").string();
    ImGui::LoadIniSettingsFromDisk(app.settings.ini_path.c_str()); // no-op when the file is missing
}

void SettingsSave(App& app)
{
    if (app.settings.ini_path.empty())
    {
        return;
    }
    // Write + rename: a crash or a second instance never leaves a half-written ini behind.
    const std::string tmp = app.settings.ini_path + ".tmp";
    std::error_code ec;
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        file << ImGui::SaveIniSettingsToMemory(); // also clears io.WantSaveIniSettings
        if (!file.flush())
        {
            ec = std::make_error_code(std::errc::io_error);
        }
    }
    if (!ec)
    {
        std::filesystem::rename(tmp, app.settings.ini_path, ec);
    }
    if (ec)
    {
        LogWarning(std::format("Cannot save settings to {}: {}", app.settings.ini_path, ec.message()));
        std::filesystem::remove(tmp, ec);
    }
}

void SettingsSaveIfWanted(App& app)
{
    if (ImGui::GetIO().WantSaveIniSettings)
    {
        SettingsSave(app);
        ImGui::GetIO().WantSaveIniSettings = false; // also when not persisted
    }
}

void SettingsApplyTheme(App& app)
{
    const ThemeMode mode = app.settings.theme;
    ThemeApply(mode == ThemeMode::kDark || (mode == ThemeMode::kSystem && app.settings.os_dark));
    // Platform windows: square corners and an opaque background, as imgui's examples do.
    ImGui::GetStyle().WindowRounding = 0.0f;
    ImGui::GetStyle().Colors[ImGuiCol_WindowBg].w = 1.0f;
    // imgui 1.92 rasterises glyphs at the scaled size, so this stays sharp (no FontGlobalScale blur).
    ImGui::GetStyle().FontScaleMain = static_cast<float>(app.settings.font_scale_pct) / 100.0f;
}

namespace
{

// <kraken-workspace> with <tabs> and <setup>; WorkspaceSave adds <layout>.
void WorkspaceXml(const App& app, pugi::xml_document& doc)
{
    pugi::xml_node root = doc.append_child("kraken-workspace");
    root.append_attribute("kraken-version") = VERSION_STRING;
    root.append_attribute("workspace-version") = kWorkspaceVersion;
    pugi::xml_node tabs = root.append_child("tabs");
    for (const auto& tab : app.workspace.tabs)
    {
        pugi::xml_node element = tabs.append_child("tab");
        element.append_attribute("title") = tab.title.c_str();
        element.append_attribute("uid") = tab.uid; // keys the dockspace ids in <layout>
        if (const auto gen = app.tx_generators.find(tab.uid); gen != app.tx_generators.end())
        {
            TxGeneratorSaveXml(gen->second, app.ifaces, element.append_child("txgeneratorwindow"));
        }
        if (const auto lin = app.lin_controls.find(tab.uid); lin != app.lin_controls.end() && lin->second.open)
        {
            LinControlSaveXml(lin->second, app.ifaces, element.append_child("lincontrolwindow"));
        }
        if (const auto panel = app.instrument_panels.find(tab.uid); panel != app.instrument_panels.end() && panel->second.open)
        {
            InstrumentPanelSaveXml(panel->second, app.ifaces, element.append_child("instrumentpanel"));
        }
        if (const auto watch = app.watch_windows.find(tab.uid); watch != app.watch_windows.end() && watch->second.open)
        {
            WatchSaveXml(watch->second, element.append_child("watchwindow"));
        }
        if (const auto trace_window = app.trace_windows.find(tab.uid); trace_window != app.trace_windows.end())
        {
            TraceWindowSaveXml(trace_window->second, app.ifaces, element.append_child("tracewindow"));
        }
        GraphSaveXml(tab.graphs, app.ifaces, element);
    }
    if (!app.macros.items.empty())
    {
        MacrosSaveXml(app.macros, app.ifaces, root.append_child("macros"));
    }
    pugi::xml_node setup = root.append_child("setup");
    SetupSaveXml(app.setup, setup);
}

} // namespace

std::string WorkspaceSnapshot(const App& app)
{
    pugi::xml_document doc;
    WorkspaceXml(app, doc);
    std::ostringstream out;
    doc.save(out, "", pugi::format_raw);
    return std::move(out).str();
}

bool WorkspaceDirty(const App& app)
{
    return !app.settings.saved_snapshot.empty() && WorkspaceSnapshot(app) != app.settings.saved_snapshot;
}

bool WorkspaceSave(App& app, const std::string& path)
{
    pugi::xml_document doc;
    WorkspaceXml(app, doc);
    pugi::xml_node root = doc.child("kraken-workspace");
    root.append_child("layout").append_child(pugi::node_cdata).set_value(
        SettingsStripIni(ImGui::SaveIniSettingsToMemory()).c_str());
    ImGui::GetIO().WantSaveIniSettings = true; // SaveIniSettingsToMemory cleared it
    if (!doc.save_file(path.c_str(), "  "))
    {
        LogError(std::format("Cannot open workspace file for writing: {}", path));
        return false;
    }
    app.settings.workspace_path = path;
    app.settings.saved_snapshot = WorkspaceSnapshot(app);
    MenuAddRecent(app.menu, path);
    LogInfo(std::format("Saved workspace settings to file: {}", path));
    return true;
}

bool WorkspaceLoad(App& app, const std::string& path)
{
    pugi::xml_document doc;
    if (const pugi::xml_parse_result res = doc.load_file(path.c_str()); !res)
    {
        LogError(std::format("Cannot load workspace file {}: {}", path, res.description()));
        return false;
    }
    const pugi::xml_node root = doc.child("kraken-workspace");
    if (!root)
    {
        LogError(std::format("Invalid workspace file format: {}", path));
        return false;
    }
    if (const int version = root.attribute("workspace-version").as_int(1); version != kWorkspaceVersion)
    {
        LogError(std::format("Unsupported workspace version {} (expected {}): {}", version, kWorkspaceVersion, path));
        return false;
    }

    Setup setup;
    SetupLoadXml(setup, root.child("setup"));
    app.setup = std::move(setup);

    WorkspaceTabs& ws = app.workspace;
    ws.tabs.clear();
    app.tx_generators.clear(); // joins their sender threads
    for (auto& [uid, replay] : app.replays)
    {
        ReplayStop(replay); // the loaded file's uids are reused: the old tabs' players must not reappear
    }
    app.replays.clear();
    app.value_searches.clear();
    app.dbc_editors.clear();
    app.lin_controls.clear();
    app.instrument_panels.clear();
    app.watch_windows.clear();
    app.trace_windows.clear(); // the views rebuild from the trace
    const unsigned next_uid = ws.next_uid;
    for (const pugi::xml_node el : root.child("tabs").children("tab"))
    {
        const unsigned uid = el.attribute("uid").as_uint();
        const bool dup = std::ranges::any_of(ws.tabs, [uid](const WorkspaceTab& t) { return t.uid == uid; });
        WorkspaceTab& tab = WorkspaceAddTab(ws, el.attribute("title").as_string("Trace"), uid > 0 && !dup ? uid : 0);
        GraphLoadXml(tab.graphs, app.setup, app.ifaces, el); // none in older workspaces: the default graph
        if (const pugi::xml_node tw = el.child("tracewindow"); tw)
        {
            TraceWindowLoadXml(app.trace_windows[tab.uid], app.ifaces, tw);
        }
        if (const pugi::xml_node gen = el.child("txgeneratorwindow"); gen)
        {
            TxGeneratorLoadXml(app.tx_generators[tab.uid], app.ifaces, gen); // ifaces enumerated by now
        }
        if (const pugi::xml_node lin = el.child("lincontrolwindow"); lin)
        {
            LinControl& lin_control = app.lin_controls[tab.uid];
            lin_control.open = true;
            LinControlLoadXml(lin_control, app.ifaces, lin);
        }
        if (const pugi::xml_node ip = el.child("instrumentpanel"); ip)
        {
            InstrumentPanel& panel = app.instrument_panels[tab.uid];
            panel.open = true;
            InstrumentPanelLoadXml(panel, app.ifaces, ip);
        }
        if (const pugi::xml_node element = el.child("watchwindow"); element)
        {
            WatchWindow& watch = app.watch_windows[tab.uid];
            watch.open = true;
            WatchLoadXml(watch, element);
        }
    }
    ws.next_uid = std::max(ws.next_uid, next_uid);
    ws.current = 0;
    // The dock nodes are cleared and rebuilt from here; tabs without a node get the default layout.
    MacrosLoadXml(app.macros, app.ifaces, root.child("macros"));
    if (const pugi::xml_node layout = root.child("layout"); layout)
    {
        const std::string ini = SettingsStripIni(layout.text().get());
        ImGui::LoadIniSettingsFromMemory(ini.c_str(), ini.size());
    }

    app.settings.workspace_path = path;
    MenuAddRecent(app.menu, path);
    ImGui::MarkIniSettingsDirty();
    app.settings.snapshot_in = 2; // after a frame has created the tabs' default window state
    LogInfo(std::format("Loaded workspace: {}", path));
    return true;
}

void WorkspaceOpenDialog(App& app)
{
    FileDialogOpen(app.settings.workspace_dialog, FileDialogMode::kOpen, "Open workspace configuration",
                     app.settings.workspace_path, {{"Workspace config files", "*.kraken"}, {"All Files", "*"}});
}

void WorkspaceSaveDialog(App& app)
{
    // The dialog appends ".kraken" to a name without extension.
    FileDialogOpen(app.settings.workspace_dialog, FileDialogMode::kSave, "Save workspace configuration",
                     app.settings.workspace_path, {{"Workspace config files", "*.kraken"}});
}

void DrawWorkspaceDialog(App& app)
{
    for (const auto& path : FileDialogDraw(app.settings.workspace_dialog))
    {
        if (app.settings.workspace_dialog.mode == FileDialogMode::kSave)
        {
            WorkspaceSave(app, path);
        }
        else
        {
            app.settings.pending_open = path;
        }
    }
}
