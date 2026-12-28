#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "core/python_engine.h"
#include "core/setup.h"
#include "core/tasks.h"
#include "core/trace.h"
#include "core/trace_recorder.h"
#include "drivers/driver.h"
#include "ui/can_status.h"
#include "ui/conditional_logging.h"
#include "ui/dbc_editor.h"
#include "ui/lin_control.h"
#include "ui/log_window.h"
#include "ui/macros.h"
#include "ui/instrument_panel.h"
#include "ui/main_menu.h"
#include "ui/convert.h"
#include "ui/recording_dialog.h"
#include "ui/file_dialog.h"
#include "ui/frame_cache.h"
#include "ui/replay.h"
#include "ui/script_window.h"
#include "ui/settings.h"
#include "ui/settings_dialog.h"
#include "ui/setup_dialog.h"
#include "ui/status_bar.h"
#include "ui/theme.h"
#include "ui/tx_generator.h"
#include "ui/ink.h"
#include "ui/value_search.h"
#include "ui/watch_window.h"
#include "ui/vim_nav.h"
#include "ui/trace_window.h"
#include "ui/uds_window.h"
#include "ui/updater.h"
#include "ui/workspace_tabs.h"

// All application state. Grows as the port proceeds (trace, setup, interfaces, ...).
struct ImDrawList;

struct App
{
    bool quit = false;
    bool measuring = false; // measurement running; set by measurement start/stop (T16)
    // Why measurement start refused to start, with what to do about it; shown as a modal
    // ("Cannot start measurement") by AppFrame until the user closes it.
    std::string measurement_error;
    MainMenu menu;          // menu/control-bar commands, recent files, record toggle
    InkState ink;           // the "ink" easter egg (ui/ink.h)
    Settings settings;      // ini-backed settings + current workspace file
    WorkspaceTabs workspace; // bottom tabs, one dockspace each
    ThemeFonts fonts; // fonts.mono for hex/data columns
    Tasks tasks;      // work posted from other threads; tasks.wake doubles as the RX wake-up
    Trace trace;
    SignalSeen signal_seen; // ids seen in the trace, kept current by AppFrame; filters the Graph's signal search
    std::shared_ptr<const FrameCache> trace_file; // keeps the mapping of trace.file (a loaded file) alive
    bool replay_was_running = false;  // last frame: the file view is restored when a replay ends
    std::unordered_map<unsigned, TraceWindowState> trace_windows; // per workspace tab uid
    std::unordered_map<unsigned, ValueSearch> value_searches;     // per workspace tab uid
    Recorder recorder; // follows menu.record_armed; not movable, so App stays put
    std::chrono::steady_clock::time_point recorder_drained{};
    LogWindowState log_window;       // shared by every tab's Log window
    CanStatusState can_status;       // counters polled while measuring
    VimNav vim_windows;              // Ctrl+w window moves (ui/vim_nav)
    RecordingDialogState recording_dialog;
    ConvertState convert;
    SettingsDialogState settings_dialog;
    StatusBarState status_bar;       // bottom status line + menu bar connection corner
    Setup setup;
    SetupDialogState setup_dialog; // Measurement > Setup; edits a copy of setup
    std::deque<Iface> ifaces;              // every enumerated channel, index = BusMessage::iface
    std::vector<RxConsumer> rx_consumers;  // run on the RX threads, changed only while they are stopped
    std::vector<BusMessage> rx_scratch;
    // CAN frames received per interface (index = Iface index): [0] 11-bit ids, [1] 29-bit. Pre-selects the
    // id width in the frame editors. ponytail: counted since start, reset on reopen if channels change buses.
    std::vector<std::array<uint64_t, 2>> rx_id_width;
    std::map<unsigned, TxGenerator> tx_generators; // key: WorkspaceTab::uid; after ifaces (its thread sends on them)
    std::map<unsigned, Replay> replays;      // key: WorkspaceTab::uid; after ifaces (its thread sends on them)
    FileDialog trace_file_dialog;            // Trace > Save Trace to file / Export full trace / Import full trace
    // Graph > Export to PNG: main.cpp reads this rectangle (ImGui screen coordinates, main
    // viewport only) from the framebuffer after the frame is rendered and writes the file.
    // Graph "Export to PNG": a window drawn off screen this frame (ui/graph); main.cpp takes its
    // draw lists out of the main viewport and renders them into a framebuffer of w x h.
    struct PngExport
    {
        std::vector<ImDrawList*> lists; // the window's and its children's (the plot is a child window)
        float x = 0.0f, y = 0.0f;       // the window's position (the draw lists' origin)
        int w = 0, h = 0;
        bool transparent = false;
        std::string path;
    };
    std::optional<PngExport> png_export;
    std::map<unsigned, LinControl> lin_controls; // key: WorkspaceTab::uid
    std::map<unsigned, InstrumentPanel> instrument_panels; // key: WorkspaceTab::uid; after ifaces (sends on them)
    std::map<unsigned, WatchWindow> watch_windows;         // key: WorkspaceTab::uid
    Macros macros;                                         // of the workspace; after ifaces and tasks (their runs send and post)
    std::map<unsigned, DbcEditorState> dbc_editors;        // key: WorkspaceTab::uid; edits a copy of a DBC
    ConditionalLogging conditional_logging;  // fed from the trace every frame
    PyState python;                          // an RX consumer; one interpreter, one script at a time
    ScriptWindowState script;                // the "Python Script" window, shared by every tab
    UdsClient uds_client;                    // an RX consumer; UDS requests of the window, Python and REST
    UdsWindow uds;                           // the "UDS Diagnostics" window, shared by every tab; after uds_client
    Updater updater;                         // GitHub release check, menu bar "Update" / "Up to date"
    std::vector<std::string> restart;        // started by main() after shutdown: the updated app or its installer
};

// Enumerates the drivers and, if the setup is empty, fills it with one network per interface.
void AppInitInterfaces(App& app);
// When no network has an interface (nothing was up at startup, a vcan was created later, or only
// a database was loaded): one network per interface that is up, as at startup, so Start works
// without a visit to the setup dialog. Databases already loaded go into the first network.
void AppEnsureDefaultSetup(App& app);

// Opens every enabled setup interface and starts its listener thread. With no interface
// enabled, or none of the enabled ones opening, the measurement is refused and
// App::measurement_error says why and what to do.
void AppMeasurementStart(App& app);
// The "Cannot start measurement" modal while measurement_error is set; part of AppFrame.
void DrawMeasurementError(App& app);
// Joins the listener threads and closes the interfaces. Call before glfwTerminate.
void AppMeasurementStop(App& app);

// Work that must not run inside a frame (loading a workspace replaces the dock layout).
// Called right before ImGui::NewFrame().
void AppBeforeFrame(App& app);

// Draws one frame of the UI. Called between ImGui::NewFrame() and ImGui::Render().
// Writes every frame of the trace store to path, format from its extension; errors go to the log.
void AppTraceSave(App& app, const std::string& path);
void AppFrame(App& app);
