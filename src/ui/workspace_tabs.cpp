#include "ui/workspace_tabs.h"

#include <algorithm>
#include <format>

#include <imgui_internal.h> // DockBuilder*, BeginViewportSideBar, ImHashStr
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"

namespace
{

// Trace on top of the left column, one tabbed node with Log / Generator / Message / Python under
// it, and CAN Status in full column width at the bottom so its counter columns fit. Graph on the right.
void BuildDefaultLayout(WorkspaceTab& tab, ImVec2 size)
{
    ImGui::DockBuilderRemoveNode(tab.dockspace);
    ImGui::DockBuilderAddNode(tab.dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(tab.dockspace, size);
    // Default layout: Graph is the main area (right ~60 %), everything else in the left column.
    // Graph inherits the central node, so it takes up size changes and the column keeps its width.
    // With the column central, a layout saved on a wider screen squeezes it to WindowMinSize (T58).
    ImGuiID graph = 0;
    const ImGuiID column = ImGui::DockBuilderSplitNode(tab.dockspace, ImGuiDir_Left, 0.40f, nullptr, &graph);
    ImGuiID top = 0;
    // The tabbed node needs real height: Generator View shows its lists, Message View its
    // signal table. CAN Status is a short counter table, so it takes the small share.
    ImGuiID bottom = ImGui::DockBuilderSplitNode(column, ImGuiDir_Down, 0.55f, nullptr, &top);
    ImGuiID mid = 0;
    const ImGuiID status = ImGui::DockBuilderSplitNode(bottom, ImGuiDir_Down, 0.30f, nullptr, &mid);
    ImGui::DockBuilderGetNode(top)->LocalFlags |= ImGuiDockNodeFlags_HiddenTabBar; // the old central widget

    const auto dock = [&](const char* title, ImGuiID node)
    { ImGui::DockBuilderDockWindow(WorkspaceWindowName(tab, title).c_str(), node); };
    dock("Trace", top);
    dock("CAN Status", status);
    dock("Log", mid);
    dock("Generator View", mid);
    dock("Message View", mid);
    dock("Python Script", mid);
    dock("Value Search", mid);
    dock("UDS Diagnostics", mid); // opened on demand; lands as the tab after Value Search
    dock("Graph", graph);
    ImGui::DockBuilderFinish(tab.dockspace);
    tab.focus_front = 2;
    tab.column_node = column;
    tab.graph_node = graph;
}

} // namespace

WorkspaceTab& WorkspaceAddTab(WorkspaceTabs& ws, std::string title, unsigned uid)
{
    WorkspaceTab& tab = ws.tabs.emplace_back();
    tab.title = std::move(title);
    tab.uid = uid != 0 ? uid : ws.next_uid;
    ws.next_uid = std::max(ws.next_uid, tab.uid + 1);
    const std::string key = std::format("workspace{}v6", tab.uid); // v6: UDS tab in the tabbed node; bump to re-layout old inis
    tab.dockspace = ImHashStr(key.c_str());
    ws.current = static_cast<int>(ws.tabs.size()) - 1;
    ws.select_current = true;
    return tab;
}

std::string WorkspaceUniqueTitle(const WorkspaceTabs& ws)
{
    for (std::size_t n = ws.tabs.size() + 1;; ++n)
    {
        std::string title = std::format("Tab {}", n);
        if (std::ranges::none_of(ws.tabs, [&](const WorkspaceTab& tab) { return tab.title == title; }))
        {
            return title;
        }
    }
}

void WorkspaceCloseTab(App& app, unsigned uid)
{
    WorkspaceTabs& ws = app.workspace;
    const auto it = std::ranges::find(ws.tabs, uid, &WorkspaceTab::uid);
    if (ws.tabs.size() < 2 || it == ws.tabs.end())
    {
        return;
    }
    const int index = static_cast<int>(it - ws.tabs.begin());
    if (ImGui::GetCurrentContext() != nullptr)
    {
        ImGui::DockBuilderRemoveNode(it->dockspace); // its windows are never drawn again
    }
    ws.tabs.erase(it);
    app.trace_windows.erase(uid);
    app.tx_generators.erase(uid); // joins its sender thread
    if (const auto replay = app.replays.find(uid); replay != app.replays.end())
    {
        ReplayStop(replay->second); // a paused player waits on its hold: the jthread's join alone would hang
        app.replays.erase(replay);
    }
    app.lin_controls.erase(uid);
    app.instrument_panels.erase(uid);
    app.watch_windows.erase(uid);
    app.value_searches.erase(uid);
    app.dbc_editors.erase(uid);
    if (index < ws.current || ws.current >= static_cast<int>(ws.tabs.size()))
    {
        --ws.current;
    }
    ws.select_current = true;
}

std::string WorkspaceWindowName(const WorkspaceTab& tab, const char* title)
{
    return std::format("{0}###{0}@{1}", title, tab.uid);
}

unsigned WorkspaceDockTarget(const WorkspaceTab& tab)
{
    const ImGuiWindow* anchor = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Value Search").c_str());
    const bool anchored = anchor != nullptr && anchor->DockNode != nullptr
        && ImGui::DockNodeGetRootNode(anchor->DockNode)->ID == tab.dockspace; // not when Value Search floats too
    return anchored ? anchor->DockNode->ID : tab.dockspace;
}

WorkspaceTab* WorkspaceCurrent(WorkspaceTabs& ws)
{
    if (ws.current < 0 || ws.current >= static_cast<int>(ws.tabs.size()))
    {
        return nullptr;
    }
    return &ws.tabs[static_cast<std::size_t>(ws.current)];
}

WorkspaceTab* DrawWorkspace(App& app)
{
    WorkspaceTabs& ws = app.workspace;
    if (MenuTake(app.menu, Command::kNewTraceView) || ws.tabs.empty())
    {
        WorkspaceAddTab(ws, ws.tabs.empty() ? "Trace" : WorkspaceUniqueTitle(ws));
    }

    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    const ImVec2 pad(4.0f * ui_scale, 2.0f * ui_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad);
    const float height = ImGui::GetFrameHeight() + pad.y * 2.0f;
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings
                                       | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse;
    // Digit 1-9 selects that tab (yazi style), read as a typed character so any layout works.
    if (ImGuiIO& io = ImGui::GetIO(); !io.WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        const auto digit = std::find_if(io.InputQueueCharacters.begin(), io.InputQueueCharacters.end(), [&](ImWchar character)
                                        { return character >= '1' && character <= '9' && character - '1' < static_cast<int>(ws.tabs.size()); });
        if (digit != io.InputQueueCharacters.end())
        {
            ws.current = *digit - '1';
            ws.select_current = true;
            io.InputQueueCharacters.erase(digit);
        }
    }
    if (ImGui::BeginViewportSideBar("##workspace_tabs", ImGui::GetMainViewport(), ImGuiDir_Up, height, kFlags))
    {
        unsigned close_uid = 0;
        bool open_rename = false;
        bool add_tab = false;
        if (ImGui::BeginTabBar("##workspaces", ImGuiTabBarFlags_Reorderable | ImGuiTabBarFlags_FittingPolicyScroll))
        {
            // The last tab stays. After "+" the first tab's close X lands where "+" was: no X until
            // the mouse has left the bar, so a double click on "+" can't close a tab.
            if (ws.hold_close && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
            {
                ws.hold_close = false;
            }
            const bool closable = ws.tabs.size() > 1 && !ws.hold_close;
            std::vector<ImGuiID> ids(ws.tabs.size()); // ImGui's tab ids, to follow a drag reorder
            for (int i = 0; i < static_cast<int>(ws.tabs.size()); ++i)
            {
                WorkspaceTab& tab = ws.tabs[static_cast<std::size_t>(i)];
                const std::string label = std::format("{} {}###tab{}", i + 1, tab.title, tab.uid);
                const ImGuiTabItemFlags tab_flags =
                    ws.select_current && i == ws.current ? ImGuiTabItemFlags_SetSelected : 0;
                bool open = true;
                const bool selected = ImGui::BeginTabItem(label.c_str(), closable ? &open : nullptr, tab_flags);
                ids[static_cast<std::size_t>(i)] = ImGui::GetItemID();
                if (selected)
                {
                    if (!ws.select_current)
                    {
                        ws.current = i;
                    }
                    ImGui::EndTabItem();
                }
                ImGui::PushID(static_cast<int>(tab.uid));
                if (ImGui::BeginPopupContextItem("##tab_menu"))
                {
                    if (ImGui::MenuItem("Rename..."))
                    {
                        ws.rename_uid = tab.uid;
                        ws.rename_buf = tab.title;
                        open_rename = true;
                    }
                    if (ImGui::MenuItem("Close", nullptr, false, closable))
                    {
                        open = false;
                    }
                    ImGui::EndPopup();
                }
                ImGui::PopID();
                if (!open)
                {
                    close_uid = tab.uid;
                }
            }
            add_tab = ImGui::TabItemButton("+", ImGuiTabItemFlags_Trailing | ImGuiTabItemFlags_NoTooltip);
            ImGui::SetItemTooltip("New tab  %s", CommandShortcut(app.menu, Command::kNewTraceView));
            // A drag reorders only ImGui's tabs: apply it now and put ws.tabs in the same order, so
            // numbers, digit keys and the saved workspace follow what is shown.
            if (ImGuiTabBar* bar = ImGui::GetCurrentTabBar(); bar->ReorderRequestTabId != 0)
            {
                const bool moved = ImGui::TabBarProcessReorder(bar);
                bar->ReorderRequestTabId = 0;
                if (moved)
                {
                    const unsigned current_uid = ws.tabs[static_cast<std::size_t>(ws.current)].uid;
                    std::vector<WorkspaceTab> order;
                    for (const ImGuiTabItem& tab_item : bar->Tabs)
                    {
                        if (const auto found = std::ranges::find(ids, tab_item.ID); found != ids.end())
                        {
                            order.push_back(std::move(ws.tabs[static_cast<std::size_t>(found - ids.begin())]));
                        }
                    }
                    if (order.size() == ws.tabs.size()) // every tab submitted this frame
                    {
                        ws.tabs = std::move(order);
                        ws.current = static_cast<int>(std::ranges::find(ws.tabs, current_uid, &WorkspaceTab::uid) - ws.tabs.begin());
                    }
                }
            }
            ImGui::EndTabBar();
        }
        ws.select_current = false;
        if (add_tab)
        {
            ws.hold_close = true;
            WorkspaceAddTab(ws, WorkspaceUniqueTitle(ws)); // selected on the next frame
        }
        if (open_rename)
        {
            ImGui::OpenPopup("Rename tab##workspace");
        }
        if (ImGui::BeginPopup("Rename tab##workspace"))
        {
            if (ImGui::IsWindowAppearing())
            {
                ImGui::SetKeyboardFocusHere();
            }
            const bool done = ImGui::InputText("##name", &ws.rename_buf, ImGuiInputTextFlags_EnterReturnsTrue
                                                                           | ImGuiInputTextFlags_AutoSelectAll);
            if (done || ImGui::IsItemDeactivatedAfterEdit())
            {
                const auto it = std::ranges::find(ws.tabs, ws.rename_uid, &WorkspaceTab::uid);
                if (it != ws.tabs.end() && !ws.rename_buf.empty())
                {
                    it->title = ws.rename_buf;
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        if (close_uid != 0)
        {
            WorkspaceCloseTab(app, close_uid);
        }
        // Windows docked in hidden tabs stay docked only while their dockspace is kept alive.
        for (int i = 0; i < static_cast<int>(ws.tabs.size()); ++i)
        {
            if (i != ws.current)
            {
                ImGui::DockSpace(ws.tabs[static_cast<std::size_t>(i)].dockspace, ImVec2(0.0f, 0.0f),
                                 ImGuiDockNodeFlags_KeepAliveOnly);
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();

    WorkspaceTab* tab = WorkspaceCurrent(ws);
    if (tab == nullptr)
    {
        return nullptr;
    }
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!tab->layout_built)
    {
        // A layout restored from the ini or a workspace file already has the node; keep it.
        if (ImGui::DockBuilderGetNode(tab->dockspace) == nullptr)
        {
            BuildDefaultLayout(*tab, viewport->WorkSize);
        }
        tab->layout_built = true;
    }
    if (MenuTake(app.menu, Command::kResetLayout))
    {
        BuildDefaultLayout(*tab, viewport->WorkSize); // extra windows (Replay, Watch, ...) float until docked again
    }
    // Floating windows (a Replay dragged out, a window opened as its own OS window) are awkward to
    // drag back into the dock: this puts every floating window of the tab into the tabbed node.
    if (MenuTake(app.menu, Command::kDockFloating))
    {
        const std::string suffix = std::format("@{}", tab->uid);
        const ImGuiID target = WorkspaceDockTarget(*tab);
        for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
        {
            const std::string_view name = window->Name;
            if (window->Flags & ImGuiWindowFlags_ChildWindow || !name.ends_with(suffix) || !window->WasActive)
            {
                continue;
            }
            const ImGuiDockNode* root = window->DockNode != nullptr ? ImGui::DockNodeGetRootNode(window->DockNode) : nullptr;
            if (root == nullptr || root->ID != tab->dockspace)
            {
                ImGui::DockBuilderDockWindow(window->Name, target);
            }
        }
    }
    ImGui::DockSpaceOverViewport(tab->dockspace, viewport);
    // Size to fit: once CAN Status knows the width of all its columns, the left column of a fresh
    // default layout takes that width (at most 60 % of the viewport: Graph keeps room to plot), Graph the rest.
    if (tab->column_node != 0 && app.can_status.fit_width > 0.0f)
    {
        ImGuiDockNode* column = ImGui::DockBuilderGetNode(tab->column_node);
        ImGuiDockNode* graph = ImGui::DockBuilderGetNode(tab->graph_node);
        if (column != nullptr && graph != nullptr)
        {
            const float column_width = std::min(app.can_status.fit_width, viewport->WorkSize.x * 0.6f);
            ImGui::DockBuilderSetNodeSize(tab->column_node, ImVec2(column_width, column->Size.y));
            ImGui::DockBuilderSetNodeSize(tab->graph_node, ImVec2(viewport->WorkSize.x - column_width, graph->Size.y));
        }
        tab->column_node = tab->graph_node = 0;
    }

    // New windows take focus, so the last one docked would be the front tab. Once the tab bars
    // exist (a frame later), select the screenshot's front tabs and focus Trace.
    if (tab->focus_front > 0 && --tab->focus_front == 0)
    {
        for (const char* title : {"Generator View", "CAN Status"})
        {
            const ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(*tab, title).c_str());
            if (window != nullptr && window->DockNode != nullptr && window->DockNode->TabBar != nullptr)
            {
                window->DockNode->TabBar->NextSelectedTabId = window->TabId;
            }
        }
        ImGui::SetWindowFocus(WorkspaceWindowName(*tab, "Trace").c_str());
    }
    return tab;
}
