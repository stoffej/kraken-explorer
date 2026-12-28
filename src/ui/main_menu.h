#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

struct App;
enum class Icon;

// Everything the main menu, its shortcuts and the control bar can trigger. Exit, Trace Clear,
// Record and About are handled in place; the rest is left in MainMenu::pending for the owning
// module (workspace, measurement, windows, ...) to pick up with MenuTake() in the same frame.
enum class Command
{
    kWorkspaceNew,
    kWorkspaceOpen,
    kWorkspaceOpenRecent, // path in MainMenu::recent_path
    kWorkspaceSave,
    kWorkspaceSaveAs,
    kSettings,
    kExit,
    kMeasurementStart,
    kMeasurementStop,
    kRecord, // toggles MainMenu::record_armed
    kRecordingOptions,
    kRecordingOpenFolder,
    kSetup,
    kReloadInterfaces,
    kTraceClear,
    kTraceSave,
    kTraceExportFull,
    kTraceImportFull,
    kNewTraceView,
    kNewGraphView,
    kNewGraphWidget,
    kNewReplayView,
    kNewLinControl,
    kNewInstrumentPanel,
    kNewWatchWindow,
    kNewUdsDiagnostics,
    kNewDbcEditor,
    kStandaloneGraph,
    kResetLayout, // Window > Reset Window Layout, ui/workspace_tabs
    kDockFloating, // Window > Dock Floating Windows, ui/workspace_tabs
    kConditionalLogging,
    kMacros,     // Measurement > Macros..., ui/macros
    kFindSignal, // Ctrl+P palette, handled by ui/graph
    kConvert,    // File > Convert..., ui/convert
    kGetStarted, // Help > Get Started and the control bar button
    kAbout,
    kCount
};

inline constexpr std::size_t kMaxRecentFiles = 8;
inline constexpr int kChordDefault = -1; // MainMenu::chords entry: use the command table's shortcut

struct MainMenu
{
    std::bitset<static_cast<std::size_t>(Command::kCount)> pending; // cleared at the end of every frame
    std::string recent_path;                                       // for Command::WorkspaceOpenRecent
    std::vector<std::string> recent_files;                         // newest first, at most kMaxRecentFiles
    bool record_armed = false;                                     // Ctrl+R; the recorder (T09) follows it
    std::string record_status;                                     // REC line, filled by the recorder (T09)
    bool canblaster = false;                                       // Measurement > Driver > CANblaster
    // User shortcuts (Settings > Shortcuts, ini "shortcut/<label>"): ImGuiKeyChord as int, 0 = none,
    // kChordDefault = the command table's.
    std::array<int, static_cast<std::size_t>(Command::kCount)> chords = []
    {
        std::array<int, static_cast<std::size_t>(Command::kCount)> defaults{};
        defaults.fill(kChordDefault);
        return defaults;
    }();
    bool capturing_shortcut = false; // the settings dialog is recording a key: global shortcuts pause
    std::string example_problem;     // Get Started: why the example did not run, "" = nothing to say
};

// The effective shortcut of cmd (user override or the command table's), 0 = none.
[[nodiscard]] int CommandChord(const MainMenu& menu, Command cmd) noexcept;
// "Ctrl+Shift+T" <-> chord. chord_parse: 0 for "None"/empty, -1 for text it does not understand.
[[nodiscard]] std::string ChordName(int chord);
[[nodiscard]] int ChordParse(std::string_view text);
// Recording a chord (Settings > Shortcuts, Macros): the chord pressed this frame (0 for Backspace =
// none), kChordCaptureCancelled for Esc, kChordCaptureWaiting while no key came.
inline constexpr int kChordCaptureWaiting = -1;
inline constexpr int kChordCaptureCancelled = -2;
[[nodiscard]] int ChordCapture();
// The command whose menu label (without any "##" suffix) is `label`, Command::Count when none.
[[nodiscard]] Command CommandByLabel(std::string_view label) noexcept;

// Triggers cmd as its menu item does; nothing when the command is disabled now (a macro step).
void MenuRun(App& app, Command cmd);
// False while cmd is disabled (Start while measuring, Stop while not, Setup while measuring).
[[nodiscard]] bool MenuEnabled(const App& app, Command cmd);
// Returns true once if cmd was triggered this frame.
[[nodiscard]] bool MenuTake(MainMenu& menu, Command cmd) noexcept;

// Moves path to the front of the Open Recent list.
void MenuAddRecent(MainMenu& menu, std::string path);

// Toolbar icon + label button that triggers cmd like its menu item: same enabled state, tooltip =
// menu label + shortcut.
void CommandButton(App& app, Command cmd, Icon icon, const char* label);
[[nodiscard]] float CommandButtonWidth(const char* label);

// Menu label (may carry a "##" suffix) and effective shortcut name ("Ctrl+R", "" when none) of
// cmd (help overlay). The shortcut string is valid until the next call.
[[nodiscard]] const char* CommandLabel(Command cmd) noexcept;
[[nodiscard]] const char* CommandShortcut(const MainMenu& menu, Command cmd);

// Main menu bar, global shortcuts and the control bar below it (Start/Stop pills, Setup
// Interface..., Graph, Record). Call before the dockspace so it gets the rest.
void DrawMainMenu(App& app);
