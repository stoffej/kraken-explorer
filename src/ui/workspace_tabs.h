#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "ui/graph.h"

struct App;

// One workspace tab (the old QMainWindow page in mainTabs): its own dockspace and window set.
struct WorkspaceTab
{
    std::string title;
    unsigned uid = 0;          // stable per tab, keys the dockspace id and the window names
    unsigned dockspace = 0;    // ImGuiID; app.h is included by targets without imgui
    bool layout_built = false; // default layout applied once; ImGui keeps it from then on
    int focus_front = 0;       // frames until the default front tabs are focused (0 = done)
    unsigned column_node = 0;  // default layout: the left column / Graph nodes, sized once by CAN Status' fit width
    unsigned graph_node = 0;
    // Panels put on the shelf: the titles ("Graph 2") of the windows that shared a dock tab bar,
    // the front one first. None of them is drawn until the panel is restored.
    std::vector<std::vector<std::string>> minimized;
    std::vector<std::string> closed; // fixed windows (workspace_windows) closed with their "x": hidden, the Window menu reopens them
    std::string raise;    // restored panel: the window to put in front again once its tab bar exists
    int raise_frames = 0; // frames until then (0 = nothing to raise)
    std::vector<GraphState> graphs; // the docked "Graph" (id 0) plus New Graph View windows
};

// The tab bar at the bottom of the main window, with the version text on its right.
struct WorkspaceTabs
{
    std::vector<WorkspaceTab> tabs;
    int current = 0;     // index into tabs; windows of other tabs are not drawn
    bool select_current = false; // force the tab bar onto `current` next frame (new tab)
    bool hold_close = false;     // no close buttons until the mouse leaves the bar (after "+")
    unsigned next_uid = 1;
    unsigned rename_uid = 0; // tab being renamed in the "Rename tab" popup (0 = none)
    std::string rename_buf;
};

// Adds a tab with the default Trace layout (createTraceWindow) and makes it current.
// uid 0 takes the next free one; settings/workspace loading pass the saved uid.
WorkspaceTab& workspace_add_tab(WorkspaceTabs& ws, std::string title = "Trace", unsigned uid = 0);

// First free "Tab N" (N from tabs.size() + 1) for a new tab.
[[nodiscard]] std::string workspace_unique_title(const WorkspaceTabs& ws);

// Closes the tab with this uid unless it is the last one, and drops its per-tab window state
// (trace window, generator, replay, LIN control, instrument panel) and its dock nodes.
void workspace_close_tab(App& app, unsigned uid);

// Name of a docked window in a tab: "<title>###<title>@<uid>", unique per tab.
// Windows docked by the default layout: Trace, CAN Status, Log, Generator View,
// Message View, Graph, Python Script.
[[nodiscard]] std::string workspace_window_name(const WorkspaceTab& tab, const char* title);

// The windows every tab has exactly one of. Their "x" only hides them (WorkspaceTab::closed);
// the ticked list in the Window menu shows them again.
inline constexpr const char* workspace_windows[] = {"Trace",        "Graph",         "Log",          "Generator View",
                                                    "Message View", "Python Script", "Value Search", "CAN Status"};

// A minimized panel ("-" on its dock tab bar) is not drawn: the others take its space and it
// waits as one button on the shelf in the workspace bar. Titles as given to workspace_window_name.
[[nodiscard]] bool workspace_minimized(const WorkspaceTab& tab, std::string_view title);
// Closed with its X or unticked in the Window menu (not minimized: that waits on the shelf).
[[nodiscard]] bool workspace_closed(const WorkspaceTab& tab, std::string_view title);
// Minimized or closed: not drawn.
[[nodiscard]] bool workspace_hidden(const WorkspaceTab& tab, std::string_view title);
// on: the window alone, as a panel of its own. off: shown again, with the whole panel it was
// minimized with; also reopens a closed fixed window.
void workspace_minimize(WorkspaceTab& tab, std::string_view title, bool on);
// The "x" of a fixed window: hidden without a place on the shelf.
void workspace_close(WorkspaceTab& tab, std::string_view title);
// The windows of one dock tab bar together, the front one first.
void workspace_minimize_panel(WorkspaceTab& tab, std::vector<std::string> titles);

// ImGui::Begin for a window of the tab. False when there is nothing to draw (hidden, or a dock
// tab behind another one): the End is done then, so no ImGui::End. The first is for a fixed
// window, whose close button hides it; the second for one that goes away with `open`.
bool workspace_begin(WorkspaceTab& tab, const char* title);
bool workspace_begin(const WorkspaceTab& tab, const char* title, bool* open);

// Shows the window again when it was minimized or closed and brings it to the front.
void workspace_focus(WorkspaceTab& tab, const char* title);

// Current tab or nullptr when there is none.
[[nodiscard]] WorkspaceTab* workspace_current(WorkspaceTabs& ws);

// The tabbed node extra windows dock into (Value Search's: Log, Python Script, ...), the tab's
// dockspace when that floats. Dock Floating Windows and a new Replay use it.
[[nodiscard]] unsigned workspace_dock_target(const WorkspaceTab& tab);

// Draws the bottom tab bar and the current tab's dockspace; keeps the other tabs' dockspaces
// alive. Call after draw_main_menu and before the tab's windows. Returns the current tab.
WorkspaceTab* draw_workspace(App& app);
