#include "ui/recording_dialog.h"

#include <algorithm>
#include <chrono>
#include <format>

#include <imgui.h>
#include <imgui_internal.h> // MarkIniSettingsDirty
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "core/local_time.h"
#include "ui/theme.h"

namespace
{

constexpr const char* kPopup = "Record Trace";

struct FormatItem
{
    TraceFileFormat format;
    const char* label;
};
constexpr FormatItem kFormats[] = {
    {TraceFileFormat::kVectorAsc, "Vector ASC (*.asc)"},
    {TraceFileFormat::kCanDump, "Linux candump (*.candump)"},
    {TraceFileFormat::kPcapNg, "PCAPng (*.pcapng)"},
    {TraceFileFormat::kTrc, "PEAK PCAN trace (*.trc)"},
    {TraceFileFormat::kVectorMdf, "ASAM MDF4 (*.mf4)"},
    {TraceFileFormat::kBlf, "Vector BLF, compressed (*.blf)"},
};

void DrawStatus(const Recorder& recorder)
{
    ImGui::SeparatorText("Status");
    if (recorder.recording)
    {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kRec)), "Recording");
        ImGui::TextWrapped("File: %s", recorder.file_path.c_str());
        ImGui::Text("%llu frames, %.1f MB, part %d", static_cast<unsigned long long>(recorder.frames_written),
                    static_cast<double>(recorder.total_bytes) / (1024.0 * 1024.0), recorder.file_index);
    }
    else
    {
        ImGui::TextUnformatted(recorder.armed ? "Armed, starts with the next measurement" : "Not armed (Ctrl+R to arm)");
    }
    if (recorder.dropped > 0)
    {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kWarn)), "%llu frames dropped (queue full)",
                           static_cast<unsigned long long>(recorder.dropped));
    }
    if (!recorder.last_error.empty())
    {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kError)), "%s", recorder.last_error.c_str());
    }
}

} // namespace

void DrawRecordingDialog(App& app, RecordingDialogState& recording_dialog)
{
    if (MenuTake(app.menu, Command::kRecordingOptions))
    {
        recording_dialog.edit = app.recorder.config;
        recording_dialog.split = recording_dialog.edit.split_size_mb > 0;
        recording_dialog.split_mb = recording_dialog.split ? recording_dialog.edit.split_size_mb : 100;
        ImGui::OpenPopup(kPopup);
    }
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(em * 34.0f, 0.0f), ImGuiCond_Appearing);
    bool open = true; // the title bar's X = Cancel
    if (!ImGui::BeginPopupModal(kPopup, &open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }
    ImGui::SeparatorText("Output");
    ImGui::SetNextItemWidth(em * 22.0f);
    ImGui::InputText("##folder", &recording_dialog.edit.folder);
    ImGui::SameLine();
    if (ImGui::Button("Browse..."))
    {
        FileDialogOpen(recording_dialog.folder_dialog, FileDialogMode::kSelectFolder, "Recording Folder", recording_dialog.edit.folder);
    }
    for (const auto& folder : FileDialogDraw(recording_dialog.folder_dialog))
    {
        recording_dialog.edit.folder = folder;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted("Folder");
    ImGui::SetNextItemWidth(em * 22.0f);
    ImGui::InputText("File name", &recording_dialog.edit.file_name_pattern);
    ImGui::SetItemTooltip("Placeholders: {date}, {time} (recording start) and {index} (file number when splitting)");
    const auto* current = std::ranges::find(kFormats, recording_dialog.edit.format, &FormatItem::format);
    ImGui::SetNextItemWidth(em * 22.0f);
    if (ImGui::BeginCombo("Format", current != std::end(kFormats) ? current->label : kFormats[0].label))
    {
        for (const auto& format_item : kFormats)
        {
            if (ImGui::Selectable(format_item.label, format_item.format == recording_dialog.edit.format))
            {
                recording_dialog.edit.format = format_item.format;
            }
        }
        ImGui::EndCombo();
    }
    const auto now = ToLocalTime(std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
    RecordingConfig example = recording_dialog.edit; // the split checkbox below only reaches s.edit on OK
    example.split_size_mb = recording_dialog.split ? recording_dialog.split_mb : 0;
    ImGui::TextDisabled("Example: %s", RecorderFileName(example, now, 1).c_str());

    ImGui::SeparatorText("Split Files");
    ImGui::Checkbox("Start a new file every", &recording_dialog.split);
    ImGui::SameLine();
    ImGui::BeginDisabled(!recording_dialog.split);
    ImGui::SetNextItemWidth(em * 8.0f);
    ImGui::InputInt("MB", &recording_dialog.split_mb);
    recording_dialog.split_mb = std::clamp(recording_dialog.split_mb, 1, 100000);
    ImGui::EndDisabled();

    ImGui::SeparatorText("Start");
    ImGui::Checkbox("Record every measurement (stay armed after stop)", &recording_dialog.edit.stay_armed);
    ImGui::PushTextWrapPos(em * 34.0f);
    ImGui::TextDisabled("Recording starts with the next measurement, or immediately if one is running. "
                        "Changed options apply from the next recording.");
    ImGui::PopTextWrapPos();

    DrawStatus(app.recorder);

    ImGui::Separator();
    ImGui::BeginDisabled(recording_dialog.edit.folder.empty());
    if (ImGui::Button("OK", ImVec2(em * 6.0f, 0.0f)))
    {
        recording_dialog.edit.split_size_mb = recording_dialog.split ? recording_dialog.split_mb : 0;
        app.recorder.config = recording_dialog.edit;
        ImGui::MarkIniSettingsDirty(); // recording/* is saved in the ini (settings.cpp)
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(em * 6.0f, 0.0f)) || ImGui::Shortcut(ImGuiKey_Escape))
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}
