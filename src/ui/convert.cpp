/*
  Copyright (c) 2026 Schildkroet

  This file is part of Kraken Explorer.

  Kraken Explorer is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 2 of the License, or
  (at your option) any later version.

  Kraken Explorer is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with Kraken Explorer.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "ui/convert.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <vector>

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "core/text.h"
#include "core/trace_file_format.h"
#include "core/trace_file_writer.h"
#include "db/dbc/dbc_writer.h"
#include "db/dbf/dbf.h"
#include "db/sym/sym_parser.h"
#include "ui/frame_cache.h"
#include "ui/main_menu.h"
#include "ui/theme.h"

namespace
{

struct DbFormat
{
    const char* label;
    const char* extension;
};
constexpr DbFormat kConvertDbFormats[] = {{"DBC (*.dbc)", ".dbc"}, {"BUSMASTER DBF (*.dbf)", ".dbf"}};
const std::vector<FileFilter> kDbReadFilters = {{"CAN Databases", "*.dbc *.dbf *.sym"}, {"All Files", "*"}};

const char* TraceFormatLabel(TraceFileFormat trace_file_format)
{
    switch (trace_file_format)
    {
        case TraceFileFormat::kCanDump:   return "Linux candump (*.candump)";
        case TraceFileFormat::kVectorAsc: return "Vector ASC (*.asc)";
        case TraceFileFormat::kVectorMdf: return "ASAM MDF4 (*.mf4)";
        case TraceFileFormat::kPcap:      return "PCAP (*.pcap)";
        case TraceFileFormat::kPcapNg:    return "PCAPng (*.pcapng)";
        case TraceFileFormat::kTrc:       return "PEAK PCAN trace (*.trc)";
        case TraceFileFormat::kBlf:       return "Vector BLF (*.blf)";
    }
    return "";
}

// in with its extension replaced (the output path follows the input and the format until edited).
std::string WithExtension(const std::string& in, std::string_view ext)
{
    return in.empty() ? std::string() : std::filesystem::path(in).replace_extension(ext).string();
}

// A path field with a Browse button that opens d.
void PathField(const char* id, std::string& path, FileDialog& dialog, FileDialogMode mode, const char* title,
                const std::vector<FileFilter>& filters)
{
    ImGui::PushID(id);
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Browse...").x - ImGui::GetStyle().FramePadding.x * 2 - ImGui::GetStyle().ItemSpacing.x);
    ImGui::InputText("##path", &path);
    ImGui::SameLine();
    if (ImGui::Button("Browse..."))
    {
        FileDialogOpen(dialog, mode, title, path, filters);
    }
    for (const std::string& picked : FileDialogDraw(dialog))
    {
        path = picked;
    }
    ImGui::PopID();
}

void StatusLine(const std::string& status)
{
    if (status.empty())
    {
        return;
    }
    if (status.starts_with("Error") || status.starts_with("Cancelled"))
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kError)));
        ImGui::TextWrapped("%s", status.c_str());
        ImGui::PopStyleColor();
        return;
    }
    ImGui::TextWrapped("%s", status.c_str());
}

void DrawLogTab(ConvertState& convert)
{
    const bool busy = convert.worker.joinable() && convert.log_result.valid();
    ImGui::BeginDisabled(busy);
    ImGui::TextUnformatted("Input");
    const std::string before = convert.log_in;
    PathField("in", convert.log_in, convert.log_in_dialog, FileDialogMode::kOpen, "Log to Convert", kTraceReadFilters);
    const TraceFileFormat format = kTraceFileFormats[static_cast<std::size_t>(convert.log_format)];
    if (convert.log_in != before && !convert.log_in.empty())
    {
        convert.log_out = WithExtension(convert.log_in, std::string(".") + std::string(TraceFormatExtension(format)));
    }
    ImGui::TextUnformatted("Output format");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##format", TraceFormatLabel(format)))
    {
        for (int i = 0; i < static_cast<int>(kTraceFileFormats.size()); ++i)
        {
            if (ImGui::Selectable(TraceFormatLabel(kTraceFileFormats[static_cast<std::size_t>(i)]), i == convert.log_format))
            {
                convert.log_format = i;
                convert.log_out = WithExtension(convert.log_out.empty() ? convert.log_in : convert.log_out,
                                           std::string(".") + std::string(TraceFormatExtension(kTraceFileFormats[static_cast<std::size_t>(i)])));
            }
        }
        ImGui::EndCombo();
    }
    ImGui::TextUnformatted("Output");
    PathField("out", convert.log_out, convert.log_out_dialog, FileDialogMode::kSave, "Converted Log",
               {{TraceFormatLabel(format), std::string("*.") + std::string(TraceFormatExtension(format))}, {"All Files", "*"}});
    ImGui::EndDisabled();

    if (!busy)
    {
        ImGui::BeginDisabled(convert.log_in.empty() || convert.log_out.empty());
        if (ImGui::Button("Convert"))
        {
            convert.log_status.clear();
            std::promise<std::string> done;
            convert.log_result = done.get_future();
            convert.worker = std::jthread([&convert, input_path = convert.log_in, out = convert.log_out, format_index = convert.log_format, done = std::move(done)](const std::stop_token& stop) mutable
            {
                done.set_value(ConvertLog(input_path, out, format_index, convert, stop));
            });
        }
        ImGui::EndDisabled();
    }
    else
    {
        const uint64_t total = convert.total.load();
        const float fraction = total == 0 ? 0.5f * convert.read_fraction.load() : 0.5f + 0.5f * static_cast<float>(convert.written.load()) / static_cast<float>(total);
        std::string done_count;
        AppendGrouped(done_count, total == 0 ? convert.read_frames.load() : convert.written.load());
        const std::string label = std::format("{} {} frames", total == 0 ? "Reading" : "Writing", done_count);
        ImGui::ProgressBar(fraction, ImVec2(-ImGui::CalcTextSize("Cancel").x - ImGui::GetStyle().FramePadding.x * 2 - ImGui::GetStyle().ItemSpacing.x, 0.0f),
                           label.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            convert.worker.request_stop();
        }
        if (convert.log_result.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            convert.log_status = convert.log_result.get();
            convert.worker = {};
        }
    }
    StatusLine(convert.log_status);
}

void DrawDbTab(ConvertState& convert)
{
    ImGui::TextUnformatted("Input (DBC, DBF or SYM)");
    const std::string before = convert.db_in;
    PathField("dbin", convert.db_in, convert.db_in_dialog, FileDialogMode::kOpen, "Database to Convert", kDbReadFilters);
    if (convert.db_in != before && !convert.db_in.empty())
    {
        // The other format by default: .dbc -> .dbf, anything else -> .dbc.
        convert.db_format = std::filesystem::path(convert.db_in).extension() == ".dbc" ? 1 : 0;
        convert.db_out = WithExtension(convert.db_in, kConvertDbFormats[convert.db_format].extension);
    }
    ImGui::TextUnformatted("Output format");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##dbformat", kConvertDbFormats[convert.db_format].label))
    {
        for (int i = 0; i < static_cast<int>(std::size(kConvertDbFormats)); ++i)
        {
            if (ImGui::Selectable(kConvertDbFormats[i].label, i == convert.db_format))
            {
                convert.db_format = i;
                convert.db_out = WithExtension(convert.db_out.empty() ? convert.db_in : convert.db_out, kConvertDbFormats[i].extension);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::TextUnformatted("Output");
    PathField("dbout", convert.db_out, convert.db_out_dialog, FileDialogMode::kSave, "Converted Database",
               {{kConvertDbFormats[convert.db_format].label, std::string("*") + kConvertDbFormats[convert.db_format].extension}, {"All Files", "*"}});
    ImGui::BeginDisabled(convert.db_in.empty() || convert.db_out.empty());
    if (ImGui::Button("Convert##db"))
    {
        convert.db_status = ConvertDatabase(convert.db_in, convert.db_out);
    }
    ImGui::EndDisabled();
    StatusLine(convert.db_status);
}

} // namespace

std::string ConvertLog(const std::string& src, const std::string& dst, int format_index, ConvertState& convert, const std::stop_token& stop)
{
    const auto start_time = std::chrono::steady_clock::now();
    convert.read_fraction = 0.0f;
    convert.read_frames = 0;
    convert.written = 0;
    convert.total = 0;
    std::error_code ec;
    if (std::filesystem::equivalent(src, dst, ec))
    {
        return "Error: the output is the input file";
    }
    const auto format = kTraceFileFormats[static_cast<std::size_t>(format_index)];
    const std::filesystem::path cache_path = FrameCachePath(src);
    auto cache = FrameCacheOpen(src, cache_path);
    if (!cache)
    {
        cache = FrameCacheBuild(src, cache_path, TraceFormatFromPath(src).value_or(TraceFileFormat::kVectorAsc),
                                  {.stop = stop, .fraction = &convert.read_fraction, .frames = &convert.read_frames});
    }
    if (stop.stop_requested())
    {
        if (cache)
        {
            FrameCacheClose(*cache);
        }
        return "Cancelled";
    }
    if (!cache)
    {
        return "Error: " + cache.error();
    }
    convert.total = cache->recs.size();
    bool ok = false;
    {
        std::vector<char> buffer(std::size_t{4} << 20);
        std::ofstream out;
        out.rdbuf()->pubsetbuf(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        out.open(dst, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            FrameCacheClose(*cache);
            return "Error: cannot write " + dst;
        }
        const std::vector<std::string>& names = cache->channels;
        ok = WriteTraceFile(out, format, cache->recs, cache->overflow,
                              [&names](uint16_t i) { return i < names.size() ? names[i] : std::to_string(i); }, &convert.written, stop);
        out.close();
        ok = ok && !out.fail();
    }
    const uint64_t frames = cache->recs.size();
    FrameCacheClose(*cache);
    if (!ok)
    {
        std::filesystem::remove(dst, ec);
        return stop.stop_requested() ? "Cancelled" : "Error: writing " + dst + " failed (disk full?)";
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
    std::string count;
    AppendGrouped(count, frames);
    const double megabytes = static_cast<double>(std::filesystem::file_size(dst, ec)) / (1 << 20);
    return std::format("Wrote {} frames to {} ({:.0f} MB) in {}{}", count, std::filesystem::path(dst).filename().string(), megabytes,
                       FormatDuration(secs, secs < 10.0 ? 2 : 0), secs < 60.0 ? " s" : "");
}

std::string ConvertDatabase(const std::string& src, const std::string& dst)
{
    CanDb db;
    if (!CanDbParseFile(src, db))
    {
        return "Error: cannot read " + src + " (details in the Log window)";
    }
    std::string error;
    std::error_code ec;
    if (std::filesystem::equivalent(src, dst, ec))
    {
        return "Error: the output is the input file";
    }
    const bool dbf = std::filesystem::path(dst).extension() == ".dbf";
    if (!(dbf ? DbfWriteFile(db, dst, &error) : DbcWriteFile(db, dst, &error)))
    {
        return "Error: " + error;
    }
    std::size_t signals = 0;
    for (const auto& [id, message] : db.messages)
    {
        signals += message.signals.size();
    }
    return std::format("Wrote {} messages, {} signals to {}", db.messages.size(), signals, std::filesystem::path(dst).filename().string());
}

void DrawConvert(App& app, ConvertState& convert)
{
    if (MenuTake(app.menu, Command::kConvert))
    {
        convert.open = true;
        ImGui::SetWindowFocus("Convert");
    }
    if (!convert.open)
    {
        return;
    }
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(em * 36.0f, 0.0f), ImGuiCond_Appearing);
    if (ImGui::Begin("Convert", &convert.open, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_AlwaysAutoResize))
    {
        if (ImGui::BeginTabBar("##convert"))
        {
            if (ImGui::BeginTabItem("Log"))
            {
                DrawLogTab(convert);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Database"))
            {
                DrawDbTab(convert);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
}
