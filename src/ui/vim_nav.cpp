#include "ui/vim_nav.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h> // ImGuiContext::Windows / NavWindow

namespace
{

constexpr double kGgTimeout = 0.5; // seconds between the two g of gg
constexpr double kCtrlWTimeout = 1.0;

bool Listening()
{
    return !ImGui::GetIO().WantTextInput;
}

// The window move of a key after Ctrl+w: a typed letter, or the letter with Ctrl still held.
bool WindowDir(VimDir& dir)
{
    ImGuiIO& io = ImGui::GetIO();
    constexpr std::array<std::pair<ImGuiKey, VimDir>, 5> kKeys = {{
        {ImGuiKey_H, VimDir::kLeft},
        {ImGuiKey_J, VimDir::kDown},
        {ImGuiKey_K, VimDir::kUp},
        {ImGuiKey_L, VimDir::kRight},
        {ImGuiKey_W, VimDir::kNext},
    }};
    if (io.KeyCtrl)
    {
        for (const auto& [key, direction] : kKeys)
        {
            if (ImGui::IsKeyPressed(key, false))
            {
                dir = direction;
                return true;
            }
        }
        return false;
    }
    if (io.InputQueueCharacters.empty())
    {
        return false;
    }
    const ImWchar typed = io.InputQueueCharacters[0];
    io.InputQueueCharacters.resize(0); // the key belongs to the window move, not the focused list
    switch (typed)
    {
    case 'h': dir = VimDir::kLeft; return true;
    case 'j': dir = VimDir::kDown; return true;
    case 'k': dir = VimDir::kUp; return true;
    case 'l': dir = VimDir::kRight; return true;
    case 'w': dir = VimDir::kNext; return true;
    default: return false;
    }
}

// The list's window or a child of it has focus. NoPopupHierarchy: an open popup (the copy
// menu) takes the keys away from the list under it.
bool ListFocused()
{
    return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows | ImGuiFocusedFlags_NoPopupHierarchy);
}

// Menu letter of every item: y for the first, else the first letter of the label not taken
// yet ("Rx Frames" r, "Rx Errors" x, "Rx Overrun" o), 0 when the label has none left.
std::string YankKeys(std::span<const VimYankItem> items)
{
    std::string keys(items.size(), '\0');
    std::string used = "y";
    for (std::size_t i = 1; i < items.size(); ++i)
    {
        for (const char letter : items[i].label)
        {
            const char key = static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
            if (std::isalpha(static_cast<unsigned char>(key)) && used.find(key) == std::string::npos)
            {
                keys[i] = key;
                used += key;
                break;
            }
        }
    }
    if (!items.empty())
    {
        keys[0] = 'y';
    }
    return keys;
}

} // namespace

bool HandleVimNav(VimNav& nav, int& selected, int count, int page_rows, bool& focus_search, int& h_delta)
{
    if (!Listening() || !ListFocused())
    {
        return false;
    }
    const ImGuiIO& io = ImGui::GetIO();
    const double now = ImGui::GetTime();
    const int page = std::max(page_rows, 1);
    int target = selected;
    bool jumped = false; // gg / G move even when selected is -1
    for (const ImWchar typed : io.InputQueueCharacters)
    {
        if (typed == 'g')
        {
            if (nav.g_time >= 0.0 && now - nav.g_time <= kGgTimeout)
            {
                target = 0;
                jumped = true;
                nav.g_time = -1.0;
            }
            else
            {
                nav.g_time = now;
            }
            continue;
        }
        nav.g_time = -1.0;
        switch (typed)
        {
        case 'j': target = std::max(target, -1) + 1; break;
        case 'k': target -= 1; break;
        case 'G': target = count - 1; jumped = true; break;
        case 'h': --h_delta; break;
        case 'l': ++h_delta; break;
        case '/': focus_search = true; break;
        default: break;
        }
    }
    if (io.KeyCtrl && !io.KeyShift && !io.KeyAlt)
    {
        target += ImGui::IsKeyPressed(ImGuiKey_D) ? page / 2 + page % 2 : 0;
        target -= ImGui::IsKeyPressed(ImGuiKey_U) ? page / 2 + page % 2 : 0;
        target += ImGui::IsKeyPressed(ImGuiKey_F) ? page : 0;
        target -= ImGui::IsKeyPressed(ImGuiKey_B) ? page : 0;
    }
    if (count <= 0 || (target == selected && !jumped))
    {
        return false;
    }
    target = std::clamp(target, 0, count - 1);
    const bool moved = target != selected;
    selected = target;
    return moved;
}

int VimPickWindow(std::span<const VimRect> rects, int from, VimDir dir, int prefer) noexcept
{
    const int count = static_cast<int>(rects.size());
    if (count == 0)
    {
        return -1;
    }
    if (from < 0 || from >= count)
    {
        return 0;
    }
    if (dir == VimDir::kNext)
    {
        return count > 1 ? (from + 1) % count : -1;
    }
    const auto centre = [&](int i, float& x, float& y) {
        const VimRect& vim_rect = rects[static_cast<std::size_t>(i)];
        x = (vim_rect.x0 + vim_rect.x1) * 0.5f;
        y = (vim_rect.y0 + vim_rect.y1) * 0.5f;
    };
    float from_x = 0.0f;
    float from_y = 0.0f;
    centre(from, from_x, from_y);
    int best = -1;
    float best_d = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        float x = 0.0f;
        float y = 0.0f;
        centre(i, x, y);
        const float dx = x - from_x;
        const float dy = y - from_y;
        const bool ahead = dir == VimDir::kLeft ? dx < 0.0f : dir == VimDir::kRight ? dx > 0.0f
                         : dir == VimDir::kUp   ? dy < 0.0f
                                               : dy > 0.0f;
        if (i != from && ahead && i == prefer)
        {
            return i;
        }
        const float distance_sq = dx * dx + dy * dy;
        if (i != from && ahead && (best < 0 || distance_sq < best_d))
        {
            best = i;
            best_d = distance_sq;
        }
    }
    return best;
}

bool VimYank()
{
    if (!Listening() || !ListFocused())
    {
        return false;
    }
    ImVector<ImWchar>& queue = ImGui::GetIO().InputQueueCharacters;
    const auto it = std::find(queue.begin(), queue.end(), ImWchar('y'));
    if (it == queue.end())
    {
        return false;
    }
    queue.erase(it);
    return true;
}

void VimYankMenu(VimNav& nav, std::span<const VimYankItem> items)
{
    if (nav.yank_menu == 1)
    {
        ImGui::OpenPopup("##yank");
        nav.yank_menu = 2;
    }
    if (nav.yank_menu != 2)
    {
        return;
    }
    if (nav.yank_x >= 0.0f) // a right-click: the menu opens at the mouse, like a context menu
    {
        ImGui::SetNextWindowPos(ImVec2(nav.yank_x, nav.yank_y), ImGuiCond_Appearing);
    }
    else
    {
        const ImVec2 pos = ImGui::GetWindowPos();
        ImGui::SetNextWindowPos(ImVec2(pos.x, pos.y + ImGui::GetWindowSize().y), ImGuiCond_Appearing, ImVec2(0.0f, 1.0f));
    }
    if (!ImGui::BeginPopup("##yank")) // Esc / click outside closed it
    {
        nav.yank_menu = 0;
        nav.yank_x = nav.yank_y = -1.0f;
        return;
    }
    const std::string keys = YankKeys(items);
    int pick = -1;
    for (const ImWchar typed : ImGui::GetIO().InputQueueCharacters)
    {
        if (const auto it = std::find(keys.begin(), keys.end(), static_cast<char>(typed)); typed < 128 && it != keys.end())
        {
            pick = static_cast<int>(it - keys.begin());
        }
    }
    ImGui::TextDisabled("Copy");
    if (ImGui::BeginTable("##items", 3, ImGuiTableFlags_SizingFixedFit))
    {
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable("##pick", false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
            {
                pick = static_cast<int>(i);
            }
            ImGui::PopID();
            ImGui::SameLine();
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "%c", keys[i] != '\0' ? keys[i] : ' ');
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(items[i].label.c_str());
            ImGui::TableNextColumn();
            // One line of the text, cut at ~40 characters; the clipboard gets all of it.
            const std::string_view text = items[i].text;
            const std::size_t end = std::min(text.find('\n'), std::size_t{40});
            ImGui::TextDisabled("%.*s%s", static_cast<int>(std::min(end, text.size())), text.data(), end < text.size() ? "…" : "");
        }
        ImGui::EndTable();
    }
    if (pick >= 0)
    {
        ImGui::SetClipboardText(items[static_cast<std::size_t>(pick)].text.c_str());
        ImGui::GetIO().InputQueueCharacters.resize(0); // the letter was the menu's, not the list's
        ImGui::CloseCurrentPopup();
        nav.yank_menu = 0;
        nav.yank_x = nav.yank_y = -1.0f;
    }
    ImGui::EndPopup();
}

bool VimYankRightClick(VimNav& nav)
{
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) || !ImGui::IsMouseReleased(ImGuiMouseButton_Right))
    {
        return false;
    }
    const ImVec2 mouse = ImGui::GetMousePos();
    nav.yank_x = mouse.x;
    nav.yank_y = mouse.y;
    nav.yank_menu = 1;
    return true;
}

namespace
{
VimNav g_table_nav; // VimYankTableRow / VimYankEndTable: the shared menu of tables without their own
std::vector<VimYankItem> g_table_items;
ImGuiID g_table_id = 0; // the table whose row armed it: only its VimYankEndTable draws the menu (several
                        // tables share one window, and a BeginPopup elsewhere would close it)
} // namespace

void VimYankTableRow(std::initializer_list<VimYankItem> columns, bool item)
{
    bool hit = false;
    if (item)
    {
        hit = VimYankRightClick(g_table_nav);
    }
    else if (ImGui::TableGetHoveredRow() == ImGui::TableGetRowIndex() && ImGui::IsMouseReleased(ImGuiMouseButton_Right)
             && ImGui::GetCurrentContext()->HoveredId == 0 && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        const ImVec2 mouse = ImGui::GetMousePos();
        g_table_nav.yank_x = mouse.x;
        g_table_nav.yank_y = mouse.y;
        g_table_nav.yank_menu = 1;
        hit = true;
    }
    if (!hit)
    {
        return;
    }
    g_table_id = ImGui::GetCurrentTable()->ID;
    g_table_items.assign({{.label = "Row"}});
    for (const VimYankItem& vim_yank_item : columns)
    {
        g_table_items[0].text += (g_table_items.size() > 1 ? "\t" : "") + vim_yank_item.text;
        g_table_items.push_back(vim_yank_item);
    }
}

void VimYankEndTable()
{
    const ImGuiID table = ImGui::GetCurrentTable()->ID;
    ImGui::EndTable();
    if (table == g_table_id)
    {
        VimYankMenu(g_table_nav, g_table_items);
    }
}

void VimWindowNav(VimNav& nav, unsigned tab_uid)
{
    ImGuiIO& io = ImGui::GetIO();
    if (!Listening() || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        nav.w_time = -1.0;
        return;
    }
    const double now = ImGui::GetTime();
    VimDir dir = VimDir::kNext;
    if (nav.w_time >= 0.0 && now - nav.w_time <= kCtrlWTimeout)
    {
        if (!WindowDir(dir))
        {
            return;
        }
        nav.w_time = -1.0;
    }
    else
    {
        nav.w_time = -1.0;
        if (io.KeyCtrl && !io.KeyShift && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_W, false))
        {
            nav.w_time = now;
            return;
        }
        // Shift+h/j/k/l: the typed character arrives upper-case, so any keyboard layout works.
        ImVector<ImWchar>& queue = io.InputQueueCharacters;
        const auto it = std::find_if(queue.begin(), queue.end(), [](ImWchar typed) { return typed == 'H' || typed == 'J' || typed == 'K' || typed == 'L'; });
        if (it == queue.end() || !io.KeyShift)
        {
            return;
        }
        dir = *it == 'H' ? VimDir::kLeft : *it == 'J' ? VimDir::kDown : *it == 'K' ? VimDir::kUp : VimDir::kRight;
        queue.erase(it);
    }

    // Last frame's windows of this tab: top-level, drawn and not a hidden dock tab.
    std::array<char, 16> suffix_buf{};
    const auto end = std::format_to_n(suffix_buf.data(), suffix_buf.size(), "@{}", tab_uid).out;
    const std::string_view suffix(suffix_buf.data(), end);
    constexpr std::size_t kMaxWindows = 32;
    std::array<VimRect, kMaxWindows> rects{};
    std::array<ImGuiWindow*, kMaxWindows> windows{};
    std::size_t window_count = 0;
    int from = -1;
    const ImGuiContext& context = *ImGui::GetCurrentContext();
    const ImGuiWindow* focused = context.NavWindow != nullptr ? context.NavWindow->RootWindow : nullptr;
    for (ImGuiWindow* window : context.Windows)
    {
        if (window_count == kMaxWindows)
        {
            break;
        }
        // A docked window carries ImGuiWindowFlags_ChildWindow too (BeginDocked), and DockIsActive
        // is false for a node holding a single window: skip only windows docked nowhere. Hidden
        // covers the unselected tabs of a tabbed node.
        const bool child = (window->Flags & ImGuiWindowFlags_ChildWindow) != 0 && window->DockNode == nullptr;
        if (!window->WasActive || window->Hidden || child || !std::string_view(window->Name).ends_with(suffix))
        {
            continue;
        }
        from = window == focused ? static_cast<int>(window_count) : from;
        rects[window_count] = {.x0 = window->Pos.x, .y0 = window->Pos.y, .x1 = window->Pos.x + window->Size.x, .y1 = window->Pos.y + window->Size.y};
        windows[window_count++] = window;
    }
    int prefer = -1;
    for (std::size_t i = 0; i < window_count; ++i)
    {
        prefer = windows[i]->ID == nav.w_came_from ? static_cast<int>(i) : prefer;
    }
    const int target = VimPickWindow(std::span(rects.data(), window_count), from, dir, prefer);
    if (target >= 0)
    {
        nav.w_came_from = from >= 0 ? windows[static_cast<std::size_t>(from)]->ID : 0;
        ImGui::SetWindowFocus(windows[static_cast<std::size_t>(target)]->Name);
    }
}
