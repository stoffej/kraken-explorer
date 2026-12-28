#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include "ui/file_dialog.h"

struct App;
struct WorkspaceTab;

// The docked "Python Script" window (old ScriptWindow): editor and console side by side,
// a stdin line below, Run / Stop / AutoRun / Load / Save / Clear above. One state for
// every tab, since there is one interpreter and one script at a time.
struct ScriptWindowState
{
    std::string code;
    std::string file_path;                          // empty: nothing loaded
    std::filesystem::file_time_type loaded_time{};  // Run reloads the file when it changed since
    bool autorun = false;                           // start the script with the measurement
    bool was_measuring = false;                     // to see the measurement start/stop edges
    std::string input;                              // the stdin line being typed
    uint64_t console_seen = 0;                      // PyState::console_total last drawn: auto-scroll
    std::string console_text;                       // PyState::console joined, for the read-only text box
    bool console_follow = false;                    // new output last frame: scroll to the bottom
    bool console_active = false;                    // the user is selecting in the console
    FileDialog file_dialog;                         // Load / Save
};

void DrawScriptWindow(App& app, ScriptWindowState& script_window, const WorkspaceTab& tab);

// A read-only text box of `text` (the current font), so output can be selected and copied.
// Scrolls to the bottom when `changed` (a frame late: the scroll clamps to last frame's height)
// unless the user is selecting in it; follow / active are the caller's state across frames.
void DrawConsoleBox(const char* id, std::string& text, float width, float height, bool changed, bool& follow, bool& active);

// Directory of the bundled example scripts, "" when none is found.
[[nodiscard]] std::string ExamplesDir();

// The editor is empty or holds exactly what its file has on disk: loading another script loses nothing.
[[nodiscard]] bool ScriptWindowCodeSaved(const ScriptWindowState& script_window);

// Loads a script file into the editor. Logs and returns false when it cannot be read.
bool ScriptWindowLoadFile(ScriptWindowState& script_window, const std::string& path);

// Run: reloads a modified file, then starts the script.
void ScriptWindowRun(App& app, ScriptWindowState& script_window);
