#include "ui/workspace_tabs.h"

#include <algorithm>
#include <format>
#include <utility>

#include <imgui_internal.h> // DockBuilder*, BeginViewportSideBar, ImHashStr, DockNodeWindowMenuHandler
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"

namespace
{

// Trace on top of the left column, one tabbed node with Log / Generator / Message / Python under
// it, and CAN Status in full column width at the bottom so its counter columns fit. Graph on the right.
void build_default_layout(WorkspaceTab& tab, ImVec2 size)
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
    { ImGui::DockBuilderDockWindow(workspace_window_name(tab, title).c_str(), node); };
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

ImGuiID g_menu_minimize = 0; // the node whose window menu (its tab bar's arrow) said "Minimize panel"

void window_menu(ImGuiContext* ctx, ImGuiDockNode* node, ImGuiTabBar* tab_bar)
{
    ImGui::DockNodeWindowMenuHandler_Default(ctx, node, tab_bar);
    ImGui::Separator();
    if (ImGui::MenuItem("Minimize panel"))
    {
        g_menu_minimize = node->ID;
    }
}

// "-" at the right end of every dock tab bar of the tab: minimizes the panel (all its tabs) to the
// shelf in the workspace bar. ImGui only collapses floating windows, so this is drawn into the
// node's host window, which owns the tab bar (as Graph's "+" is). ImGui reserves no room for it in
// the bar, so it is left out when the tabs fill the bar; the window menu has "Minimize panel" too.
// ponytail: a node with a hidden tab bar (Trace) has neither, the Window menu hides it.
void draw_minimize_buttons(WorkspaceTab& tab)
{
    ImGui::GetCurrentContext()->DockNodeWindowMenuHandler = &window_menu;
    const ImGuiID menu_minimize = std::exchange(g_menu_minimize, 0);
    const std::string suffix = std::format("@{}", tab.uid);
    const auto title_of = [&](const ImGuiWindow* w) // "" for a window that is not one of the tab's
    {
        const std::string_view name = w->Name;
        const std::size_t sep = name.find("###");
        return sep != std::string_view::npos && name.ends_with(suffix) ? std::string(name.substr(0, sep)) : std::string();
    };
    // A copy: the button's tooltip is a new window, and adding it reallocates the context's list.
    const std::vector<ImGuiWindow*> windows(ImGui::GetCurrentContext()->Windows.begin(), ImGui::GetCurrentContext()->Windows.end());
    for (const ImGuiWindow* w : windows)
    {
        const ImGuiDockNode* node = w->WasActive ? w->DockNode : nullptr;
        const std::string front = title_of(w);
        if (front.empty() || node == nullptr || node->TabBar == nullptr || node->IsHiddenTabBar()
            || node->TabBar->VisibleTabId != w->TabId || node->HostWindow == nullptr || !node->HostWindow->WasActive)
        {
            continue;
        }
        const ImRect bar = node->TabBar->BarRect;
        const float h = bar.GetHeight();
        bool clicked = node->ID == menu_minimize;
        if (node->TabBar->WidthAllTabs + 2.0f * h <= bar.GetWidth()) // room after the tabs (and Graph's "+")
        {
            ImGui::Begin(node->HostWindow->Name);
            ImGui::PushClipRect(bar.Min, bar.Max, false);
            ImGui::SetCursorScreenPos(ImVec2(bar.Max.x - h, bar.Min.y));
            ImGui::PushID(static_cast<int>(node->ID)); // the host windows of one dockspace share an id stack
            clicked |= ImGui::Button("##minimize", ImVec2(h, h));
            ImGui::PopID();
            ImGui::SetItemTooltip("Minimize this panel");
            const ImVec2 lo = ImGui::GetItemRectMin();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(lo.x + h * 0.3f, lo.y + h * 0.68f), ImVec2(lo.x + h * 0.7f, lo.y + h * 0.68f),
                                                ImGui::GetColorU32(ImGuiCol_Text), std::max(1.0f, h / 14.0f));
            ImGui::PopClipRect();
            ImGui::End();
        }
        if (clicked)
        {
            std::vector<std::string> panel{front};
            for (const ImGuiWindow* other : node->Windows)
            {
                if (const std::string title = title_of(other); other != w && !title.empty())
                {
                    panel.push_back(title);
                }
            }
            workspace_minimize_panel(tab, std::move(panel));
            break; // one click a frame
        }
    }
}

// ImGui always shows the central node, also an empty one: with Graph minimized that leaves a hole
// where the other windows should grow. So the emptied central node gives up the role, and the
// node Graph returns to takes it again (Graph then follows window size changes as before).
void update_central_node(const WorkspaceTab& tab)
{
    const ImGuiDockNode* root = ImGui::DockBuilderGetNode(tab.dockspace);
    if (root == nullptr || !root->IsSplitNode())
    {
        return;
    }
    if (ImGuiDockNode* central = root->CentralNode)
    {
        if (workspace_hidden(tab, "Graph") && central->IsLeafNode() && central->Windows.Size == 0)
        {
            central->SetLocalFlags(central->LocalFlags & ~ImGuiDockNodeFlags_CentralNode);
        }
        return;
    }
    const ImGuiWindow* graph = ImGui::FindWindowByName(workspace_window_name(tab, "Graph").c_str());
    if (graph != nullptr && graph->WasActive && graph->DockNode != nullptr && ImGui::DockNodeGetRootNode(graph->DockNode) == root)
    {
        graph->DockNode->SetLocalFlags(graph->DockNode->LocalFlags | ImGuiDockNodeFlags_CentralNode);
    }
}

} // namespace

WorkspaceTab& workspace_add_tab(WorkspaceTabs& ws, std::string title, unsigned uid)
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

std::string workspace_unique_title(const WorkspaceTabs& ws)
{
    for (std::size_t n = ws.tabs.size() + 1;; ++n)
    {
        std::string title = std::format("Tab {}", n);
        if (std::ranges::none_of(ws.tabs, [&](const WorkspaceTab& t) { return t.title == title; }))
        {
            return title;
        }
    }
}

void workspace_close_tab(App& app, unsigned uid)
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
    if (const auto r = app.replays.find(uid); r != app.replays.end())
    {
        replay_stop(r->second); // a paused player waits on its hold: the jthread's join alone would hang
        app.replays.erase(r);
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

std::string workspace_window_name(const WorkspaceTab& tab, const char* title)
{
    return std::format("{0}###{0}@{1}", title, tab.uid);
}

bool workspace_minimized(const WorkspaceTab& tab, std::string_view title)
{
    return std::ranges::any_of(tab.minimized, [&](const auto& panel) { return std::ranges::find(panel, title) != panel.end(); });
}

bool workspace_closed(const WorkspaceTab& tab, std::string_view title)
{
    return std::ranges::find(tab.closed, title) != tab.closed.end();
}

bool workspace_hidden(const WorkspaceTab& tab, std::string_view title)
{
    return workspace_closed(tab, title) || workspace_minimized(tab, title);
}

void workspace_close(WorkspaceTab& tab, std::string_view title)
{
    if (!workspace_hidden(tab, title))
    {
        tab.closed.emplace_back(title);
        if (ImGui::GetCurrentContext() != nullptr)
        {
            ImGui::MarkIniSettingsDirty();
        }
    }
}

void workspace_minimize_panel(WorkspaceTab& tab, std::vector<std::string> titles)
{
    std::erase_if(titles, [&](const std::string& t) { return workspace_hidden(tab, t); });
    if (titles.empty())
    {
        return;
    }
    tab.minimized.push_back(std::move(titles));
    if (ImGui::GetCurrentContext() != nullptr)
    {
        ImGui::MarkIniSettingsDirty(); // the shelf is saved with the layout
    }
}

void workspace_minimize(WorkspaceTab& tab, std::string_view title, bool on)
{
    if (on)
    {
        workspace_minimize_panel(tab, {std::string(title)});
        return;
    }
    if (std::erase(tab.closed, title) != 0 && ImGui::GetCurrentContext() != nullptr)
    {
        ImGui::MarkIniSettingsDirty();
    }
    const auto panel = std::ranges::find_if(tab.minimized, [&](const auto& p) { return std::ranges::find(p, title) != p.end(); });
    if (panel == tab.minimized.end())
    {
        return;
    }
    // Every window of the panel appears in the same frame and the last one drawn would end up in
    // front: put the one that was in front (or the one asked for) there once the tab bar exists.
    tab.raise = panel->size() > 1 ? std::string(title) : std::string();
    tab.raise_frames = tab.raise.empty() ? 0 : 4;
    tab.minimized.erase(panel);
    if (ImGui::GetCurrentContext() != nullptr)
    {
        ImGui::MarkIniSettingsDirty();
    }
}

bool workspace_begin(WorkspaceTab& tab, const char* title)
{
    bool shown = true;
    const bool visible = workspace_begin(tab, title, &shown);
    if (!shown)
    {
        workspace_close(tab, title);
    }
    return visible;
}

bool workspace_begin(const WorkspaceTab& tab, const char* title, bool* open)
{
    if (workspace_hidden(tab, title))
    {
        ImGui::GetCurrentContext()->NextWindowData.ClearFlags(); // a SetNextWindow* meant for it must not hit the next Begin
        return false;
    }
    const bool visible = ImGui::Begin(workspace_window_name(tab, title).c_str(), open);
    if (!visible)
    {
        ImGui::End();
    }
    return visible;
}

void workspace_focus(WorkspaceTab& tab, const char* title)
{
    workspace_minimize(tab, title, false);
    ImGui::SetWindowFocus(workspace_window_name(tab, title).c_str());
}

unsigned workspace_dock_target(const WorkspaceTab& tab)
{
    const ImGuiWindow* anchor = ImGui::FindWindowByName(workspace_window_name(tab, "Value Search").c_str());
    const bool anchored = anchor != nullptr && anchor->DockNode != nullptr
        && ImGui::DockNodeGetRootNode(anchor->DockNode)->ID == tab.dockspace; // not when Value Search floats too
    return anchored ? anchor->DockNode->ID : tab.dockspace;
}

WorkspaceTab* workspace_current(WorkspaceTabs& ws)
{
    if (ws.current < 0 || ws.current >= static_cast<int>(ws.tabs.size()))
    {
        return nullptr;
    }
    return &ws.tabs[static_cast<std::size_t>(ws.current)];
}

WorkspaceTab* draw_workspace(App& app)
{
    WorkspaceTabs& ws = app.workspace;
    if (menu_take(app.menu, Command::NewTraceView) || ws.tabs.empty())
    {
        workspace_add_tab(ws, ws.tabs.empty() ? "Trace" : workspace_unique_title(ws));
    }

    const float px = ImGui::GetFontSize() / 15.0f;
    const ImVec2 pad(4.0f * px, 2.0f * px);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad);
    const float height = ImGui::GetFrameHeight() + pad.y * 2.0f;
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings
                                       | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse;
    // Digit 1-9 selects that tab (yazi style), read as a typed character so any layout works.
    if (ImGuiIO& io = ImGui::GetIO(); !io.WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        const auto digit = std::find_if(io.InputQueueCharacters.begin(), io.InputQueueCharacters.end(), [&](ImWchar c)
                                        { return c >= '1' && c <= '9' && c - '1' < static_cast<int>(ws.tabs.size()); });
        if (digit != io.InputQueueCharacters.end())
        {
            ws.current = *digit - '1';
            ws.select_current = true;
            io.InputQueueCharacters.erase(digit);
        }
    }
    if (ImGui::BeginViewportSideBar("##workspace_tabs", ImGui::GetMainViewport(), ImGuiDir_Up, height, flags))
    {
        unsigned close_uid = 0;
        bool open_rename = false;
        bool add_tab = false;
        // The shelf: the current tab's minimized panels, right-aligned in the bar. The tab bar ends
        // where it starts (it would cover the shelf, and the "+" with it, once the tabs fill the bar).
        const WorkspaceTab* shelf_tab = workspace_current(ws);
        const unsigned shelf_uid = shelf_tab != nullptr ? shelf_tab->uid : 0; // reordering tabs below moves them
        std::vector<std::string> labels;
        float shelf_width = 0.0f;
        for (const auto& panel : shelf_tab != nullptr ? shelf_tab->minimized : std::vector<std::vector<std::string>>{})
        {
            labels.push_back(panel.size() > 1 ? std::format("{} +{}", panel.front(), panel.size() - 1) : panel.front());
            shelf_width += ImGui::CalcTextSize(labels.back().c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f
                + ImGui::GetStyle().ItemSpacing.x;
        }
        shelf_width += labels.empty() ? 0.0f : pad.x;
        ImGuiWindow* bar_window = ImGui::GetCurrentWindow();
        const float work_max_x = bar_window->WorkRect.Max.x;
        bar_window->WorkRect.Max.x = std::max(bar_window->WorkRect.Min.x, work_max_x - shelf_width); // BeginTabBar's width
        const bool tab_bar = ImGui::BeginTabBar("##workspaces", ImGuiTabBarFlags_Reorderable | ImGuiTabBarFlags_FittingPolicyScroll);
        bar_window->WorkRect.Max.x = work_max_x;
        if (tab_bar)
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
            ImGui::SetItemTooltip("New tab  %s", command_shortcut(app.menu, Command::NewTraceView));
            // A drag reorders only ImGui's tabs: apply it now and put ws.tabs in the same order, so
            // numbers, digit keys and the saved workspace follow what is shown.
            if (ImGuiTabBar* bar = ImGui::GetCurrentTabBar(); bar->ReorderRequestTabId != 0)
            {
                const bool moved = ImGui::TabBarProcessReorder(bar);
                bar->ReorderRequestTabId = 0;
                if (moved)
                {
                    const unsigned current_uid = ws.tabs[static_cast<std::size_t>(ws.current)].uid;
                    std::vector<std::size_t> index;
                    for (const ImGuiTabItem& t : bar->Tabs)
                    {
                        if (const auto k = std::ranges::find(ids, t.ID); k != ids.end())
                        {
                            index.push_back(static_cast<std::size_t>(k - ids.begin()));
                        }
                    }
                    if (index.size() == ws.tabs.size()) // every tab submitted this frame (moved only then)
                    {
                        std::vector<WorkspaceTab> order;
                        for (const std::size_t i : index)
                        {
                            order.push_back(std::move(ws.tabs[i]));
                        }
                        ws.tabs = std::move(order);
                        ws.current = static_cast<int>(std::ranges::find(ws.tabs, current_uid, &WorkspaceTab::uid) - ws.tabs.begin());
                    }
                }
            }
            ImGui::EndTabBar();
        }
        ws.select_current = false;
        // A click restores one. Labels from before the tab bar: a tab switch in it shows the old tab's shelf this frame.
        const auto shelf = std::ranges::find(ws.tabs, shelf_uid, &WorkspaceTab::uid);
        if (WorkspaceTab* cur = shelf != ws.tabs.end() ? &*shelf : nullptr; cur != nullptr && !labels.empty()
            && labels.size() == cur->minimized.size())
        {
            ImGui::SetCursorPos(ImVec2(std::max(0.0f, ImGui::GetWindowWidth() - shelf_width), pad.y));
            ImGui::PushID("shelf");
            std::string restore;
            for (std::size_t i = 0; i < labels.size(); ++i)
            {
                const auto& panel = cur->minimized[i];
                if (ImGui::Button(labels[i].c_str()))
                {
                    restore = panel.front();
                }
                // ponytail: a window that went away while minimized (an extra graph after a restart) leaves its button; a click removes it
                if (ImGui::BeginItemTooltip())
                {
                    ImGui::TextUnformatted("Minimized: click to show again");
                    for (const std::string& title : panel)
                    {
                        ImGui::BulletText("%s", title.c_str());
                    }
                    ImGui::EndTooltip();
                }
                ImGui::SameLine();
            }
            ImGui::PopID();
            if (!restore.empty())
            {
                workspace_focus(*cur, restore.c_str());
            }
        }
        if (add_tab)
        {
            ws.hold_close = true;
            workspace_add_tab(ws, workspace_unique_title(ws)); // selected on the next frame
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
            workspace_close_tab(app, close_uid);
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

    WorkspaceTab* tab = workspace_current(ws);
    if (tab == nullptr)
    {
        return nullptr;
    }
    ImGuiViewport* vp = ImGui::GetMainViewport();
    if (!tab->layout_built)
    {
        // A layout restored from the ini or a workspace file already has the node; keep it.
        if (ImGui::DockBuilderGetNode(tab->dockspace) == nullptr)
        {
            build_default_layout(*tab, vp->WorkSize);
        }
        tab->layout_built = true;
    }
    if (menu_take(app.menu, Command::ResetLayout))
    {
        build_default_layout(*tab, vp->WorkSize); // extra windows (Replay, Watch, ...) float until docked again
        tab->minimized.clear();
        tab->closed.clear();
    }
    // Floating windows (a Replay dragged out, a window opened as its own OS window) are awkward to
    // drag back into the dock: this puts every floating window of the tab into the tabbed node.
    if (menu_take(app.menu, Command::DockFloating))
    {
        const std::string suffix = std::format("@{}", tab->uid);
        const ImGuiID target = workspace_dock_target(*tab);
        for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
        {
            const std::string_view name = w->Name;
            if (w->Flags & ImGuiWindowFlags_ChildWindow || !name.ends_with(suffix) || !w->WasActive)
            {
                continue;
            }
            const ImGuiDockNode* root = w->DockNode != nullptr ? ImGui::DockNodeGetRootNode(w->DockNode) : nullptr;
            if (root == nullptr || root->ID != tab->dockspace)
            {
                ImGui::DockBuilderDockWindow(w->Name, target);
            }
        }
    }
    ImGui::DockSpaceOverViewport(tab->dockspace, vp);
    update_central_node(*tab);
    draw_minimize_buttons(*tab);
    if (tab->raise_frames > 0 && --tab->raise_frames == 0)
    {
        // Focus, not only the tab: a window that grabs the keyboard when it appears (UDS Diagnostics) would take the front back.
        ImGui::SetWindowFocus(workspace_window_name(*tab, tab->raise.c_str()).c_str());
    }
    // Size to fit: once CAN Status knows the width of all its columns, the left column of a fresh
    // default layout takes that width (at most 70 % of the viewport), Graph the rest.
    if (tab->column_node != 0 && app.can_status.fit_width > 0.0f)
    {
        ImGuiDockNode* column = ImGui::DockBuilderGetNode(tab->column_node);
        ImGuiDockNode* graph = ImGui::DockBuilderGetNode(tab->graph_node);
        if (column != nullptr && graph != nullptr)
        {
            const float w = std::min(app.can_status.fit_width, vp->WorkSize.x * 0.7f);
            ImGui::DockBuilderSetNodeSize(tab->column_node, ImVec2(w, column->Size.y));
            ImGui::DockBuilderSetNodeSize(tab->graph_node, ImVec2(vp->WorkSize.x - w, graph->Size.y));
        }
        tab->column_node = tab->graph_node = 0;
    }

    // New windows take focus, so the last one docked would be the front tab. Once the tab bars
    // exist (a frame later), select the screenshot's front tabs and focus Trace.
    if (tab->focus_front > 0 && --tab->focus_front == 0)
    {
        for (const char* title : {"Generator View", "CAN Status"})
        {
            const ImGuiWindow* w = ImGui::FindWindowByName(workspace_window_name(*tab, title).c_str());
            if (w != nullptr && w->DockNode != nullptr && w->DockNode->TabBar != nullptr)
            {
                w->DockNode->TabBar->NextSelectedTabId = w->TabId;
            }
        }
        ImGui::SetWindowFocus(workspace_window_name(*tab, "Trace").c_str());
    }
    return tab;
}
