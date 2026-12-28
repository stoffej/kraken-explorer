#include "ui/help_overlay.h"

#include <algorithm>
#include <string>

#include <imgui.h>
#include <imgui_internal.h> // BeginPopupEx, ImHashStr, FindRenderedTextEnd

#include "ui/main_menu.h"
#include "ui/vim_nav.h"

namespace
{

// Fixed popup id, so HelpOverlayOpen() works from any window's id stack (the Help menu).
ImGuiID PopupId()
{
    return ImHashStr("help_overlay");
}

bool TypedQuestionMark()
{
    const ImGuiIO& io = ImGui::GetIO();
    return !io.WantTextInput && std::find(io.InputQueueCharacters.begin(), io.InputQueueCharacters.end(), ImWchar('?')) != io.InputQueueCharacters.end();
}

void Row(const char* keys, const char* action)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(keys);
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(action, ImGui::FindRenderedTextEnd(action)); // "Graph View##widget"
    VimYankTableRow({{.label = "Key", .text = keys}, {.label = "Action", .text = std::string(action, ImGui::FindRenderedTextEnd(action))}});
}

bool BeginGroup(const char* title)
{
    ImGui::SeparatorText(title);
    // NoHostExtendX: inside an auto-resizing popup a table would otherwise be clamped to the host
    // width, which is measured from the table: neither can grow and the text gets clipped.
    if (!ImGui::BeginTable(title, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX))
    {
        return false;
    }
    ImGui::TableSetupColumn("Key");
    ImGui::TableSetupColumn("Action");
    return true;
}

// Commands [first, last] that have a shortcut; nothing when none has one.
void CommandGroup(const MainMenu& menu, const char* title, Command first, Command last)
{
    bool any = false;
    for (auto c = static_cast<int>(first); c <= static_cast<int>(last) && !any; ++c)
    {
        any = *CommandShortcut(menu, static_cast<Command>(c)) != '\0';
    }
    if (!any || !BeginGroup(title))
    {
        return;
    }
    for (auto c = static_cast<int>(first); c <= static_cast<int>(last); ++c)
    {
        const auto cmd = static_cast<Command>(c);
        const char* keys = CommandShortcut(menu, cmd);
        if (*keys != '\0')
        {
            Row(keys, CommandLabel(cmd)); // keys is used before the next CommandShortcut call
        }
    }
    VimYankEndTable();
}

} // namespace

void HelpOverlayOpen()
{
    ImGui::OpenPopup(PopupId());
}

bool HelpOverlayIsOpen()
{
    return ImGui::IsPopupOpen(PopupId(), ImGuiPopupFlags_None);
}

void DrawHelpOverlay(const MainMenu& menu)
{
    const bool open = HelpOverlayIsOpen();
    if (!open)
    {
        if (!TypedQuestionMark() || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
        {
            return;
        }
        HelpOverlayOpen();
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    if (!ImGui::BeginPopupEx(PopupId(), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar
                                             | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove))
    {
        return;
    }
    // The global Esc (Trace Clear) is skipped while a popup is open, so Esc only closes this.
    if (open && (TypedQuestionMark() || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::TextUnformatted("Keyboard Shortcuts");
    if (ImGui::BeginTable("##help_columns", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_NoHostExtendX))
    {
        ImGui::TableNextColumn();
        CommandGroup(menu, "Measurement", Command::kMeasurementStart, Command::kReloadInterfaces);
        CommandGroup(menu, "Trace", Command::kTraceClear, Command::kTraceImportFull);
        CommandGroup(menu, "Workspace", Command::kWorkspaceNew, Command::kExit);
        CommandGroup(menu, "Windows", Command::kNewTraceView, Command::kConditionalLogging);
        CommandGroup(menu, "Graph", Command::kFindSignal, Command::kFindSignal);
        if (BeginGroup("Help"))
        {
            Row("?", "Show / hide this overlay");
            VimYankEndTable();
        }
        ImGui::TableNextColumn();
        if (BeginGroup("Navigation (vim)"))
        {
            for (const VimKey& vim_key : kVimKeys)
            {
                Row(vim_key.keys, vim_key.action);
            }
            VimYankEndTable();
        }
        VimYankEndTable();
    }
    ImGui::EndPopup();
}
