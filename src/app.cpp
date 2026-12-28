#include "app.h"

#include <imgui.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <utility>

#include "core/log.h"
#include "core/text.h"
#include "core/platform.h"
#include "core/trace_file_writer.h"
#include "drivers/grip.h"
#include "ui/raw_tx.h"
#include "ui/help_overlay.h"

namespace
{

void AppWorkspaceRun(App& app, Command cmd, const std::string& recent_path)
{
    if (cmd == Command::kWorkspaceNew)
    {
        AppMeasurementStop(app);
        TraceClear(app.trace);
        app.workspace.tabs.clear(); // DrawWorkspace adds a fresh default tab
        app.tx_generators.clear();  // else orphaned generators keep their rows (and threads)
        for (auto& [uid, replay] : app.replays)
        {
            ReplayStop(replay); // else the player keeps filling the new trace, with no window to stop it
        }
        app.replays.clear();
        app.trace_windows.clear();
        app.lin_controls.clear();
        app.value_searches.clear();
        app.instrument_panels.clear();
        app.watch_windows.clear();
        app.macros.items.clear();
        app.dbc_editors.clear();
        app.setup = {};
        IfacesDefaultSetup(app.ifaces, app.setup);
        app.settings.workspace_path.clear();
        app.settings.snapshot_in = 2;
    }
    else if (cmd == Command::kWorkspaceOpen)
    {
        WorkspaceOpenDialog(app);
    }
    else
    {
        app.settings.pending_open = recent_path;
    }
}

void AppWorkspaceCommands(App& app)
{
    constexpr const char* kUnsavedPopup = "Save changes?##workspace";
    if (app.settings.snapshot_in > 0 && --app.settings.snapshot_in == 0)
    {
        app.settings.saved_snapshot = WorkspaceSnapshot(app);
    }
    for (const Command cmd : {Command::kWorkspaceNew, Command::kWorkspaceOpen, Command::kWorkspaceOpenRecent})
    {
        if (!MenuTake(app.menu, cmd))
        {
            continue;
        }
        if (WorkspaceDirty(app))
        {
            app.settings.unsaved_command = cmd;
            app.settings.unsaved_path = app.menu.recent_path;
            ImGui::OpenPopup(kUnsavedPopup);
        }
        else
        {
            AppWorkspaceRun(app, cmd, app.menu.recent_path);
        }
    }
    bool unsaved_open = true; // the title bar's X = Cancel
    if (ImGui::BeginPopupModal(kUnsavedPopup, &unsaved_open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextUnformatted("The workspace has unsaved changes. Save them first?");
        const float button_width = ImGui::GetFontSize() * 6.0f;
        int choice = 0; // 1 Save, 2 Discard, 3 Cancel
        choice = ImGui::Button("Save", ImVec2(button_width, 0.0f)) ? 1 : choice;
        ImGui::SameLine();
        choice = ImGui::Button("Discard", ImVec2(button_width, 0.0f)) ? 2 : choice;
        ImGui::SameLine();
        choice = ImGui::Button("Cancel", ImVec2(button_width, 0.0f)) || ImGui::Shortcut(ImGuiKey_Escape) ? 3 : choice;
        if (choice != 0)
        {
            ImGui::CloseCurrentPopup();
        }
        if (choice == 1 && app.settings.workspace_path.empty())
        {
            // ponytail: never saved -> Save As, and the New/Open is dropped; the user repeats it. Chain it after the save if that annoys.
            WorkspaceSaveDialog(app);
        }
        else if (choice == 2 || (choice == 1 && WorkspaceSave(app, app.settings.workspace_path)))
        {
            AppWorkspaceRun(app, app.settings.unsaved_command, app.settings.unsaved_path);
        }
        ImGui::EndPopup();
    }
    const bool save_as = MenuTake(app.menu, Command::kWorkspaceSaveAs);
    if (MenuTake(app.menu, Command::kWorkspaceSave) || save_as)
    {
        if (save_as || app.settings.workspace_path.empty())
        {
            WorkspaceSaveDialog(app);
        }
        else
        {
            WorkspaceSave(app, app.settings.workspace_path);
        }
    }
    DrawWorkspaceDialog(app);
}

} // namespace

void AppBeforeFrame(App& app)
{
    if (app.settings.pending_open.empty())
    {
        return;
    }
    const std::string path = std::exchange(app.settings.pending_open, {});
    AppMeasurementStop(app);
    TraceClear(app.trace);
    WorkspaceLoad(app, path);
}

void AppTraceSave(App& app, const std::string& path)
{
    // CSV carries the DBC columns (sender, name, decoded signals) next to the raw data: the view of
    // the trace window, for a spreadsheet or pandas. The bus formats below carry frames only.
    if (Iequals(std::filesystem::path(path).extension().string(), ".csv"))
    {
        const int64_t frame_count = TraceWriteCsv(app, path);
        if (frame_count < 0)
        {
            LogError(std::format("Cannot write {}", path));
        }
        else
        {
            LogInfo(std::format("Saved {} frames with decoded signals to {}", frame_count, path));
        }
        return;
    }
    const auto format = TraceFormatFromPath(path);
    if (!format)
    {
        LogError(std::format("Unknown trace format for {} (use .asc, .blf, .candump, .csv, .log, .mf4, .pcap, .pcapng or .trc)", path));
        return;
    }
    // ponytail: the whole trace in RAM (88 B per frame, a file view decoded); a chunked writer if
    // exports of 100M-frame files matter.
    const std::vector<BusMessage> msgs = TraceCopy(app.trace);
    std::ofstream out(std::filesystem::path(path), std::ios::binary);
    if (!out)
    {
        LogError(std::format("Cannot write {}", path));
        return;
    }
    WriteTraceFile(out, *format, msgs, [&app](uint16_t iface)
    {
        return iface < app.ifaces.size() ? app.ifaces[iface].info.name : std::to_string(iface);
    });
    LogInfo(std::format("Saved {} frames to {}", msgs.size(), path));
}

void AppFrame(App& app)
{
    TasksDrain(app.tasks, app);
    for (auto& iface : app.ifaces)
    {
        InboxTake(iface.inbox, app.rx_scratch);
    }
    RxIdWidthUpdate(app); // 11 / 29-bit pre-selection in the frame editors
    for (auto& [uid, gen] : app.tx_generators)
    {
        TxGeneratorOnRx(gen, app.rx_scratch); // Generator rows triggered "On receive"
    }
    UdsWindowOnRx(app.uds, app.rx_scratch); // learns ECU addresses from the traffic
    TraceAppendSorted(app.trace, app.rx_scratch);
    SignalSeenUpdate(app.signal_seen, app.trace, app.trace_file.get()); // incremental; a file by its id index
    for (auto& [uid, panel] : app.instrument_panels)
    {
        InstrumentPanelIngest(panel, app.setup, app.trace); // only the frames appended since last time
    }
    for (auto& [uid, watch] : app.watch_windows)
    {
        WatchIngest(watch, app.setup, app.trace);
    }
    DrawMainMenu(app);
    AppWorkspaceCommands(app);
    if (MenuTake(app.menu, Command::kMeasurementStart))
    {
        AppMeasurementStart(app);
    }
    if (MenuTake(app.menu, Command::kMeasurementStop))
    {
        AppMeasurementStop(app);
    }
    if (MenuTake(app.menu, Command::kRecord))
    {
        RecorderSetArmed(app.recorder, app.menu.record_armed, app.measuring);
    }
    if (const auto now = std::chrono::steady_clock::now(); now - app.recorder_drained >= Recorder::kDrainInterval)
    {
        app.recorder_drained = now;
        RecorderDrain(app.recorder);
    }
    // The recorder disarms itself on write errors and, without stay_armed, after a measurement.
    app.menu.record_armed = app.recorder.armed;
    app.menu.record_status = app.recorder.recording
        ? std::format("REC {} ({} frames)", app.recorder.file_path, app.recorder.frames_written)
        : std::string{};
    if (MenuTake(app.menu, Command::kReloadInterfaces) && !app.measuring)
    {
        canblast_enabled = app.menu.canblaster; // Driver > CANblaster applies on reload
        IfacesEnumerate(app.ifaces);
    }
    if (MenuTake(app.menu, Command::kSetup) && !app.measuring)
    {
        SetupDialogOpen(app, app.setup_dialog);
    }
    UpdaterPoll(app, app.updater);
    DrawUpdater(app, app.updater);
    DrawStatusBar(app, app.status_bar);
    DrawMeasurementError(app);
    if (WorkspaceTab* tab = DrawWorkspace(app))
    {
        VimWindowNav(app.vim_windows, tab->uid); // Ctrl+w h/j/k/l/w, before the windows take the keys
        DrawTraceWindow(app, app.trace_windows[tab->uid], *tab);
        DrawLogWindow(app.log_window, *tab);
        DrawCanStatus(app, app.can_status, *tab);
        DrawTxGenerator(app, *tab, app.tx_generators[tab->uid]);
        DrawScriptWindow(app, app.script, *tab);
        DrawValueSearch(app, app.value_searches[tab->uid], *tab);
        if (MenuTake(app.menu, Command::kNewReplayView))
        {
            app.replays[tab->uid].open = true;
        }
        // Trace > Save / Export write the whole trace store (the same thing: the view keeps no
        // separate filtered copy); Import opens the file in this tab's Replay view.
        if (MenuTake(app.menu, Command::kTraceSave) || MenuTake(app.menu, Command::kTraceExportFull))
        {
            FileDialogOpen(app.trace_file_dialog, FileDialogMode::kSave, "Save Trace", app.recorder.config.folder + "/trace.asc",
                             {{"Vector ASC", "*.asc"}, {"Linux candump", "*.candump *.log"}, {"MDF4", "*.mf4"},
                              {"PCAP", "*.pcap"}, {"PCAPng", "*.pcapng"}, {"PEAK PCAN trace", "*.trc"},
                              {"CSV with DBC columns", "*.csv"}});
        }
        if (MenuTake(app.menu, Command::kTraceImportFull))
        {
            FileDialogOpen(app.trace_file_dialog, FileDialogMode::kOpen, "Import Trace", app.recorder.config.folder, kTraceReadFilters);
        }
        for (const auto& path : FileDialogDraw(app.trace_file_dialog))
        {
            if (app.trace_file_dialog.mode == FileDialogMode::kSave)
            {
                AppTraceSave(app, path);
            }
            else
            {
                Replay& replay = app.replays[tab->uid];
                replay.open = true;
                ReplayLoad(app, replay, path);
            }
        }
        if (MenuTake(app.menu, Command::kNewLinControl))
        {
            app.lin_controls[tab->uid].open = true;
        }
        if (const auto it = app.lin_controls.find(tab->uid); it != app.lin_controls.end())
        {
            DrawLinControl(app, *tab, it->second);
        }
        if (MenuTake(app.menu, Command::kNewInstrumentPanel))
        {
            app.instrument_panels[tab->uid].open = true;
        }
        if (const auto it = app.instrument_panels.find(tab->uid); it != app.instrument_panels.end())
        {
            DrawInstrumentPanel(app, *tab, it->second);
        }
        if (MenuTake(app.menu, Command::kNewWatchWindow))
        {
            app.watch_windows[tab->uid].open = true;
        }
        if (const auto it = app.watch_windows.find(tab->uid); it != app.watch_windows.end())
        {
            DrawWatchWindow(app, *tab, it->second);
        }
        if (MenuTake(app.menu, Command::kNewUdsDiagnostics))
        {
            app.uds.open = true;
            ImGui::SetWindowFocus(WorkspaceWindowName(*tab, "UDS Diagnostics").c_str()); // open by default: bring the tab to the front
        }
        DrawUdsWindow(app, app.uds, *tab);
        if (MenuTake(app.menu, Command::kNewDbcEditor))
        {
            DbcEditorState& editor = app.dbc_editors[tab->uid];
            editor.open = true;
            // An empty editor starts on the setup's active DBC (the first; "From setup" picks another).
            if (editor.path.empty() && editor.db.messages.empty() && !editor.dirty)
            {
                for (const SetupNetwork& net : app.setup.networks)
                {
                    if (!net.can_dbs.empty())
                    {
                        DbcEditorLoad(editor, *net.can_dbs.front(), net.can_dbs.front()->path);
                        break;
                    }
                }
            }
        }
        if (const auto it = app.dbc_editors.find(tab->uid); it != app.dbc_editors.end())
        {
            DrawDbcEditor(app, it->second, *tab);
        }
    }
    if (MenuTake(app.menu, Command::kConditionalLogging))
    {
        ConditionalLoggingOpen(app.conditional_logging);
    }
    MacrosFrame(app, app.macros);
    ConditionalLoggingFrame(app, app.conditional_logging);
    DrawConditionalLogging(app, app.conditional_logging);
    DrawGraphWindows(app, WorkspaceCurrent(app.workspace));
    DrawSetupDialog(app, app.setup_dialog);
    DrawRecordingDialog(app, app.recording_dialog);
    DrawConvert(app, app.convert);
    DrawSettingsDialog(app, app.settings_dialog);
    for (auto& [uid, replay] : app.replays)
    {
        if (const auto it = std::ranges::find(app.workspace.tabs, uid, &WorkspaceTab::uid); it != app.workspace.tabs.end())
        {
            DrawReplay(app, *it, replay); // also runs autoplay for tabs not shown
        }
    }
    DrawHelpOverlay(app.menu); // "?"
    InkFrame(app.ink);          // "ink" typed: ink over everything
    // Handlers in this frame take their commands with MenuTake(); whatever nobody took expires here.
    app.menu.pending.reset();
}

void AppInitInterfaces(App& app)
{
    GripAttach(app.tasks, app.ifaces); // GrIP GPIO reports / capability updates
    app.recorder.iface_name = [&app](uint16_t i) { return i < app.ifaces.size() ? app.ifaces[i].info.name : std::string{}; };
    if (app.recorder.config.folder.empty()) // not in the settings ini yet
    {
        const std::filesystem::path home = PlatformHomeDir();
        app.recorder.config.folder = ((home.empty() ? "." : home) / "Documents" / "KrakenExplorer").string();
    }
    app.rx_consumers.push_back({.fn = RecorderRxConsumer, .user = &app.recorder});
    app.rx_consumers.push_back({.fn = PythonRxConsumer, .user = &app.python});
    app.rx_consumers.push_back({.fn = UdsClientRx, .user = &app.uds_client});
    canblast_enabled = app.menu.canblaster;
    IfacesEnumerate(app.ifaces);
    if (app.setup.networks.empty())
    {
        IfacesDefaultSetup(app.ifaces, app.setup);
    }
}

void DrawMeasurementError(App& app)
{
    constexpr const char* kTitle = "Cannot start measurement";
    if (!app.measurement_error.empty() && !ImGui::IsPopupOpen(kTitle))
    {
        ImGui::OpenPopup(kTitle);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(kTitle, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }
    ImGui::TextUnformatted(app.measurement_error.c_str());
    ImGui::Separator();
    if (ImGui::Button("Setup Interface..."))
    {
        app.measurement_error.clear();
        ImGui::CloseCurrentPopup();
        SetupDialogOpen(app, app.setup_dialog);
    }
    ImGui::SameLine();
    if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape))
    {
        app.measurement_error.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void AppEnsureDefaultSetup(App& app)
{
    if (std::ranges::any_of(app.setup.networks, [](const SetupNetwork& network) { return !network.interfaces.empty(); }))
    {
        return;
    }
    Setup defaults;
    IfacesDefaultSetup(app.ifaces, defaults);
    if (defaults.networks.empty())
    {
        return;
    }
    // Databases loaded before any interface (a database-only network) move into the first network.
    SetupNetwork& first = defaults.networks.front();
    for (SetupNetwork& network : app.setup.networks)
    {
        first.can_dbs.insert(first.can_dbs.end(), network.can_dbs.begin(), network.can_dbs.end());
        first.lin_dbs.insert(first.lin_dbs.end(), network.lin_dbs.begin(), network.lin_dbs.end());
    }
    app.setup.networks = std::move(defaults.networks);
    SetupRebuildCache(app.setup);
}

void AppMeasurementStart(App& app)
{
    if (app.measuring)
    {
        return;
    }
    AppEnsureDefaultSetup(app);
    int enabled = 0;
    for (const auto& net : app.setup.networks)
    {
        for (const auto& setup_interface : net.interfaces)
        {
            enabled += setup_interface.enabled;
        }
    }
    if (enabled == 0)
    {
        app.measurement_error = "No interface is selected.\n"
                                "Open Setup Interface... and enable the bus to listen on.";
        LogWarning("Measurement not started: no interface selected");
        return;
    }
    LogInfo("Starting measurement");
    RecorderMeasurementStarting(app.recorder); // before the RX threads, so no first frame is missed
    const int opened = IfacesStart(app.ifaces, app.setup, app.rx_consumers, app.tasks.wake);
    std::string down;
    for (const auto& net : app.setup.networks)
    {
        for (const auto& setup_interface : net.interfaces)
        {
            if (setup_interface.enabled && (setup_interface.iface < 0 || !app.ifaces[static_cast<size_t>(setup_interface.iface)].open))
            {
                down += std::format("{}{}/{}", down.empty() ? "" : ", ", setup_interface.driver, setup_interface.name);
            }
        }
    }
    if (opened == 0)
    {
        RecorderMeasurementAborted(app.recorder); // nothing started: no empty file, still armed
        app.measurement_error = std::format("Could not open: {}.\n"
                                            "The interface is down or missing. Bring the link up "
                                            "(e.g. sudo ip link set can0 up),\n"
                                            "or pick another one in Setup Interface...", down);
        LogWarning(std::format("Measurement not started, could not open: {}", down));
        return;
    }
    if (!down.empty())
    {
        down = std::format("Measurement started without: {}", down);
        StatusBarNotice(app.status_bar, down);
        LogWarning(down);
    }
    app.measuring = true;
}

void AppMeasurementStop(App& app)
{
    if (!app.measuring)
    {
        return;
    }
    for (auto& [uid, gen] : app.tx_generators)
    {
        TxGeneratorStopAll(gen); // cyclic rows off before their interfaces close
    }
    IfacesStop(app.ifaces);
    for (auto& iface : app.ifaces)
    {
        InboxTake(iface.inbox, app.rx_scratch); // the last batches after the join
    }
    TraceAppendSorted(app.trace, app.rx_scratch);
    app.measuring = false;
    RecorderMeasurementStopped(app.recorder); // after the join: flushes the queue, writes the footer
    LogInfo(std::format("Measurement stopped, {} frames in trace", TraceSize(app.trace)));
}
