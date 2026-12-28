#include "ui/log_window.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <mutex>
#include <span>

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include "core/fuzzy.h"
#include "core/local_time.h"
#include "core/log.h"
#include "ui/icons.h"
#include "ui/theme.h"
#include "ui/vim_nav.h"
#include "ui/workspace_tabs.h"

namespace
{

std::string TimeText(std::chrono::system_clock::time_point timestamp)
{
    return std::format("{:%H:%M:%S}", ToLocalTime(std::chrono::floor<std::chrono::seconds>(timestamp)));
}

LogFilterLevel FilterLevel(LogLevel level)
{
    return static_cast<LogFilterLevel>(std::min(level, LogLevel::kError)); // same order, Error and above -> Error
}

// Warnings in brass (the Kraken button rim), errors in coral (the Stop button outline).
ImVec4 LevelColor(LogFilterLevel level)
{
    switch (level)
    {
    case LogFilterLevel::kDebug:
        return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    case LogFilterLevel::kWarning:
        return ImGui::ColorConvertU32ToFloat4(ThemeU32(ThemeKrakenButton().border));
    case LogFilterLevel::kError:
        return ImGui::ColorConvertU32ToFloat4(ThemeU32(ThemeStopButton().border));
    default:
        return ImGui::GetStyleColorVec4(ImGuiCol_Text);
    }
}

bool LinePasses(const LogWindowState& log_window, LogFilterLevel level, const LogEntry& log_entry)
{
    return log_window.show[static_cast<size_t>(level)] && SmartFind(log_entry.text, log_window.query) != std::string_view::npos;
}

// text with the bytes at pos (ascending) in highlight. ponytail: splits at byte positions, so a
// non-ASCII query can cut a UTF-8 sequence; snap segment ends to code points if that matters.
void TextHighlighted(std::string_view text, std::span<const int> pos, const ImVec4& highlight)
{
    if (pos.empty())
    {
        ImGui::TextUnformatted(text.data(), text.data() + text.size());
        return;
    }
    size_t k = 0;
    for (size_t i = 0; i < text.size();)
    {
        const bool matched = k < pos.size() && static_cast<size_t>(pos[k]) == i;
        size_t j = i;
        while (j < text.size() && (k < pos.size() && static_cast<size_t>(pos[k]) == j) == matched)
        {
            k += matched ? 1 : 0;
            ++j;
        }
        if (i != 0)
        {
            ImGui::SameLine(0.0f, 0.0f);
        }
        if (matched)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, highlight);
        }
        ImGui::TextUnformatted(text.data() + i, text.data() + j);
        if (matched)
        {
            ImGui::PopStyleColor();
        }
        i = j;
    }
}

void ExportLog(const std::string& path)
{
    std::ofstream out(path);
    if (!out)
    {
        LogError(std::format("Cannot write {}", path));
        return;
    }
    out << "Time\tLevel\tText\n------------------------------------------------------------\n";
    LogState& log = GetLogState();
    const std::lock_guard lock(log.mutex);
    for (size_t i = 0; i < log.entries.size(); ++i)
    {
        const LogEntry& log_entry = LogEntryAt(log, i);
        out << TimeText(log_entry.time) << '\t' << LogLevelName(log_entry.level) << '\t' << log_entry.text << '\n';
    }
}

} // namespace

void LogWindowUpdate(LogWindowState& log_window, const LogState& log)
{
    constexpr size_t kCap = LogState::kCapacity;
    log_window.level_ring.resize(kCap);
    const uint64_t base = log.total - log.entries.size();
    // Lines that left the ring (wrapped out or cleared) leave the counts and rows.
    if (base >= log_window.done)
    {
        log_window.counts = {};
    }
    else
    {
        for (uint64_t a = log_window.base; a < base; ++a)
        {
            --log_window.counts[log_window.level_ring[a % kCap]];
        }
    }
    while (!log_window.rows.empty() && log_window.rows.front() < base)
    {
        log_window.rows.pop_front();
    }
    log_window.base = base;
    if (log_window.query != log_window.applied_query || log_window.show != log_window.applied_show)
    {
        log_window.rows.clear();
        for (uint64_t a = base; a < log_window.done; ++a)
        {
            const LogEntry& log_entry = LogEntryAt(log, a - base);
            if (LinePasses(log_window, FilterLevel(log_entry.level), log_entry))
            {
                log_window.rows.push_back(a);
            }
        }
        log_window.applied_query = log_window.query;
        log_window.applied_show = log_window.show;
    }
    for (uint64_t a = std::max(log_window.done, base); a < log.total; ++a)
    {
        const LogEntry& log_entry = LogEntryAt(log, a - base);
        const LogFilterLevel level = FilterLevel(log_entry.level);
        log_window.level_ring[a % kCap] = static_cast<uint8_t>(level);
        ++log_window.counts[static_cast<size_t>(level)];
        if (LinePasses(log_window, level, log_entry))
        {
            log_window.rows.push_back(a);
        }
    }
    log_window.done = log.total;
}

void DrawLogWindow(LogWindowState& log_window, const WorkspaceTab& tab)
{
    if (!ImGui::Begin(WorkspaceWindowName(tab, "Log").c_str()))
    {
        ImGui::End();
        return;
    }
    LogState& log = GetLogState();
    {
        const std::lock_guard lock(log.mutex);
        LogWindowUpdate(log_window, log);
    }
    if (IconTextButton("Clear", Icon::kEditClear))
    {
        LogClear();
    }
    ImGui::SetItemTooltip("Clear the log");
    const auto row_text = [&](const LogEntry& e)
    {
        const std::string_view level = LogLevelName(e.level);
        return std::format("{}  {:<5}  {}\n", TimeText(e.time), level, e.text);
    };
    SameLineOrWrap(ImGui::CalcTextSize("Copy").x + ImGui::GetStyle().FramePadding.x * 2.0f);
    if (ImGui::Button("Copy"))
    {
        std::string all;
        const std::lock_guard lock(log.mutex);
        for (const uint64_t row_index : log_window.rows)
        {
            all += row_text(LogEntryAt(log, row_index - log_window.base));
        }
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SetItemTooltip("Copy the shown lines to the clipboard (right-click a line for just that one)");
    SameLineOrWrap(IconTextButtonWidth("Export..."));
    const bool export_clicked = IconTextButton("Export...", Icon::kDocumentSaveAs);
    ImGui::SetItemTooltip("Save the log to a file");
    if (export_clicked)
    {
        FileDialogOpen(log_window.export_dialog, FileDialogMode::kSave, "Export Logs", "",
                         {{"Log Files (*.log)", "*.log"}, {"Text Files (*.txt)", "*.txt"}, {"All Files", "*"}});
    }
    for (const auto& path : FileDialogDraw(log_window.export_dialog))
    {
        ExportLog(path);
    }

    static constexpr std::array<const char*, kLogFilterLevels> kLevelNames{"Debug", "Info", "Warn", "Error"};
    for (size_t i = 0; i < kLogFilterLevels; ++i)
    {
        const std::string label = std::format("{} {}##lvl{}", kLevelNames[i], log_window.counts[i], i);
        ImGui::SameLine();
        const bool shown = log_window.show[i];
        ImGui::PushStyleColor(ImGuiCol_Text, shown ? LevelColor(static_cast<LogFilterLevel>(i))
                                                : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(shown ? ImGuiCol_ButtonHovered : ImGuiCol_FrameBg));
        if (ImGui::Button(label.c_str()))
        {
            log_window.show[i] = !shown;
        }
        ImGui::PopStyleColor(2);
        ImGui::SetItemTooltip("%s %s lines", shown ? "Hide" : "Show", kLevelNames[i]);
    }
    ImGui::SameLine();
    if (log_window.focus_search)
    {
        ImGui::SetKeyboardFocusHere();
        log_window.focus_search = false;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##search", "Search (/)", &log_window.query);

    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_RowBg
                                      | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable;
    if (ImGui::BeginTable("##log", 3, kFlags))
    {
        const float em = ImGui::GetFontSize();
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, em * 5.0f);
        ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, em * 4.5f);
        ImGui::TableSetupColumn("Text", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();

        const bool at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
        const ImVec4 highlight = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
        const std::lock_guard lock(log.mutex); // log calls from other threads wait one draw
        LogWindowUpdate(log_window, log);             // Clear may have run since the update above
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(log_window.rows.size()));
        while (clipper.Step())
        {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
            {
                const LogEntry& log_entry = LogEntryAt(log, log_window.rows[static_cast<size_t>(row)] - log_window.base);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(row);
                ImGui::Selectable(TimeText(log_entry.time).c_str(), false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap);
                if (ImGui::BeginPopupContextItem("##row"))
                {
                    if (ImGui::MenuItem("Copy line"))
                    {
                        ImGui::SetClipboardText(row_text(log_entry).c_str());
                    }
                    ImGui::EndPopup();
                }
                ImGui::PopID();
                ImGui::TableNextColumn();
                const std::string_view level = LogLevelName(log_entry.level);
                ImGui::TextColored(LevelColor(FilterLevel(log_entry.level)), "%.*s", static_cast<int>(level.size()), level.data());
                ImGui::TableNextColumn();
                if (!log_window.query.empty())
                {
                    log_window.positions.clear();
                    const std::size_t match_start = SmartFind(log_entry.text, log_window.query);
                    for (std::size_t k = 0; match_start != std::string_view::npos && k < log_window.query.size(); ++k)
                    {
                        log_window.positions.push_back(static_cast<int>(match_start + k));
                    }
                }
                TextHighlighted(log_entry.text, log_window.query.empty() ? std::span<const int>{} : log_window.positions, highlight);
            }
        }
        const float row_h = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2.0f;
        int line = static_cast<int>(ImGui::GetScrollY() / row_h); // top visible line
        int h_delta = 0;
        if (HandleVimNav(log_window.vim, line, static_cast<int>(log_window.rows.size()), static_cast<int>(ImGui::GetWindowHeight() / row_h),
                    log_window.focus_search, h_delta))
        {
            ImGui::SetScrollY(static_cast<float>(line) * row_h);
        }
        if (h_delta != 0)
        {
            ImGui::SetScrollX(ImGui::GetScrollX() + static_cast<float>(h_delta) * em * 4.0f);
        }
        if (log.total != log_window.seen_total)
        {
            log_window.seen_total = log.total;
            if (at_bottom)
            {
                ImGui::SetScrollHereY(1.0f); // follow new lines unless scrolled up
            }
        }
        ImGui::EndTable();
    }
    ImGui::End();
}
