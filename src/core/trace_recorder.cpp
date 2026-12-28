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

#include "trace_recorder.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <utility>

#include "core/local_time.h"
#include "core/log.h"
#include "core/pcapng.h"
#include "core/text.h"
#include "core/trace_line_format.h"

namespace fs = std::filesystem;
using namespace std::chrono;

namespace
{

void ReplaceAll(std::string& text, std::string_view from, std::string_view to)
{
    for (size_t pos = text.find(from); pos != std::string::npos; pos = text.find(from, pos + to.size()))
    {
        text.replace(pos, from.size(), to);
    }
}

system_clock::time_point ToTimePoint(int64_t ts_ns)
{
    return system_clock::time_point(duration_cast<system_clock::duration>(nanoseconds(ts_ns)));
}

void SetIoError(Recorder& recorder, std::string_view what)
{
    recorder.last_error = std::format("cannot {} {}: {}", what, recorder.file_path, std::strerror(errno));
}

bool WriteChunk(Recorder& recorder, const std::string& chunk)
{
    if (chunk.empty())
    {
        return true;
    }
    recorder.file.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    if (!recorder.file)
    {
        SetIoError(recorder, "write");
        return false;
    }
    recorder.file_bytes += static_cast<int64_t>(chunk.size());
    recorder.total_bytes += static_cast<int64_t>(chunk.size());
    return true;
}

// BLF: the objects queued since the last call as zlib-compressed containers, onto chunk. Called
// once per drain, so a crash loses at most one drain interval, as with the other formats; the file
// header keeps the sizes of an empty file until FinishFile writes the real ones.
void FlushBlf(Recorder& recorder, std::string& chunk)
{
    std::vector<uint8_t> containers;
    const std::span<const uint8_t> objects(recorder.blf_objects);
    for (std::size_t offset = 0; offset < objects.size(); offset += kBlfContainerMax)
    {
        const std::size_t size = std::min(kBlfContainerMax, objects.size() - offset);
        recorder.blf.uncompressed_size += AppendBlfContainer(containers, objects.subspan(offset, size), true);
    }
    recorder.blf_objects.clear();
    chunk.append(reinterpret_cast<const char*>(containers.data()), containers.size());
}

std::string NextFilePath(const Recorder& recorder)
{
    const fs::path path = fs::path(recorder.active.folder) / RecorderFileName(recorder.active, recorder.session_start, recorder.file_index);
    if (!fs::exists(path))
    {
        return path.string();
    }
    // Never overwrite an earlier recording: add a counter before the extension.
    const fs::path base = path.parent_path() / path.stem();
    const std::string ext = path.extension().string();
    for (int n = 2; ; ++n)
    {
        const std::string candidate = std::format("{}_{}{}", base.string(), n, ext);
        if (!fs::exists(candidate))
        {
            return candidate;
        }
    }
}

bool OpenNextFile(Recorder& recorder)
{
    std::error_code ec;
    if (recorder.active.folder.empty() || (fs::create_directories(recorder.active.folder, ec), ec)
        || !fs::is_directory(recorder.active.folder))
    {
        recorder.last_error = std::format("cannot create folder '{}'", recorder.active.folder);
        return false;
    }

    ++recorder.file_index;
    recorder.file_path = NextFilePath(recorder);
    recorder.file.open(recorder.file_path, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!recorder.file.is_open())
    {
        SetIoError(recorder, "open");
        return false;
    }

    recorder.file_bytes = 0;
    recorder.file_frames = 0;
    recorder.pcap_interfaces.clear();
    recorder.blf_objects.clear(); // left over if the last file failed
    return true;
}

bool FinishFile(Recorder& recorder)
{
    if (!recorder.file.is_open())
    {
        return true;
    }

    std::string tail;
    if (recorder.active.format == TraceFileFormat::kVectorAsc)
    {
        // A file without frames still gets a header so it is a valid ASC trace.
        if (recorder.file_frames == 0)
        {
            AppendAscHeader(tail, system_clock::now());
        }
        tail += kAscFooter;
        tail += '\n';
    }
    else if (recorder.active.format == TraceFileFormat::kTrc && recorder.file_frames == 0)
    {
        AppendTrcHeader(tail, duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count());
    }
    else if (recorder.active.format == TraceFileFormat::kVectorMdf && recorder.file_frames == 0)
    {
        std::vector<uint8_t> header;
        recorder.mdf = AppendMdfHeader(header, duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count(), 0, true);
        tail.append(reinterpret_cast<const char*>(header.data()), header.size());
    }
    else if (recorder.active.format == TraceFileFormat::kPcapNg && recorder.file_frames == 0)
    {
        // A pcapng file must at least contain its section header.
        std::vector<uint8_t> shb;
        PcapngAppendSectionHeader(shb);
        tail.append(reinterpret_cast<const char*>(shb.data()), shb.size());
    }
    else if (recorder.active.format == TraceFileFormat::kBlf && recorder.file_frames == 0)
    {
        const int64_t now_ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
        recorder.blf = {.start_ns = BlfStartNs(now_ns), .last_ns = now_ns};
        std::vector<uint8_t> header;
        AppendBlfHeader(header, recorder.blf);
        tail.append(reinterpret_cast<const char*>(header.data()), header.size());
    }
    else if (recorder.active.format == TraceFileFormat::kBlf)
    {
        FlushBlf(recorder, tail);
    }

    bool ok = WriteChunk(recorder, tail);
    // BLF: the header written with the first frame gets the final sizes, count and end time.
    if (ok && recorder.active.format == TraceFileFormat::kBlf && recorder.file_frames > 0)
    {
        recorder.blf.file_size = static_cast<uint64_t>(recorder.file_bytes);
        std::vector<uint8_t> header;
        AppendBlfHeader(header, recorder.blf);
        recorder.file.seekp(0);
        recorder.file.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
        if (!recorder.file)
        {
            SetIoError(recorder, "write");
            ok = false;
        }
    }
    // MF4 is written unfinalized, so a crash leaves a readable file; a clean end finalizes it.
    if (ok && recorder.active.format == TraceFileFormat::kVectorMdf && !MdfFinalize(recorder.file, recorder.mdf, recorder.file_frames))
    {
        SetIoError(recorder, "write");
        ok = false;
    }
    if (ok && !recorder.file.flush())
    {
        SetIoError(recorder, "write");
        ok = false;
    }
    recorder.file.close();
    return ok;
}

// The queued frames ordered by time. RX threads of several interfaces append interleaved and a
// little late relative to each other, so unless `all` (end of recording) the newest
// Recorder::kReorderWindow stays queued and is merged with what arrives until the next drain.
std::vector<BusMessage> TakePending(Recorder& recorder, bool all)
{
    const std::scoped_lock lock(recorder.pending_mutex);
    std::vector<BusMessage> batch = std::exchange(recorder.pending, {});
    std::ranges::stable_sort(batch, {}, &BusMessage::ts_ns);
    if (!all && !batch.empty())
    {
        const int64_t cut = batch.back().ts_ns - std::chrono::nanoseconds(Recorder::kReorderWindow).count();
        const auto keep = std::ranges::upper_bound(batch, cut, {}, &BusMessage::ts_ns);
        recorder.pending.assign(keep, batch.end());
        batch.erase(keep, batch.end());
    }
    return batch;
}

bool WriteMessages(Recorder& recorder, const std::vector<BusMessage>& messages)
{
    if (messages.empty())
    {
        return true;
    }

    const int64_t split_bytes = int64_t{recorder.active.split_size_mb} * 1024 * 1024;
    std::string chunk;
    std::vector<uint8_t> bin;

    for (const BusMessage& m : messages)
    {
        if (split_bytes > 0 && recorder.file_frames > 0 && recorder.file_bytes + static_cast<int64_t>(chunk.size()) >= split_bytes)
        {
            if (!WriteChunk(recorder, chunk) || !FinishFile(recorder) || !OpenNextFile(recorder))
            {
                return false;
            }
            chunk.clear();
            LogInfo(std::format("Recording continues in {}", recorder.file_path));
        }

        switch (recorder.active.format)
        {
            case TraceFileFormat::kVectorAsc:
            {
                if (recorder.file_frames == 0)
                {
                    // Like the one-shot export, times are relative to the file's first frame.
                    recorder.file_start_ns = m.ts_ns;
                    AppendAscHeader(chunk, ToTimePoint(m.ts_ns));
                }
                const auto [it, inserted] = recorder.channels.try_emplace(m.iface, static_cast<int>(recorder.channels.size()) + 1);
                // Batches are sorted, but a later batch can hold a slightly older frame: clamp to 0.
                AppendAscLine(chunk, m, std::min(recorder.file_start_ns, m.ts_ns), it->second);
                chunk += '\n';
                break;
            }

            case TraceFileFormat::kPcapNg:
            {
                bin.clear();
                if (recorder.file_frames == 0)
                {
                    PcapngAppendSectionHeader(bin);
                }
                // Each file is its own section: interfaces are described the first
                // time they appear in it, before their first packet.
                const auto [it, inserted] =
                    recorder.pcap_interfaces.try_emplace(m.iface, static_cast<uint32_t>(recorder.pcap_interfaces.size()));
                if (inserted)
                {
                    PcapngAppendInterface(bin, recorder.iface_name(m.iface));
                }
                PcapngAppendPacket(bin, m, it->second);
                chunk.append(reinterpret_cast<const char*>(bin.data()), bin.size());
                break;
            }

            case TraceFileFormat::kVectorMdf:
            {
                bin.clear();
                if (recorder.file_frames == 0)
                {
                    recorder.file_start_ns = m.ts_ns;
                    recorder.mdf = AppendMdfHeader(bin, m.ts_ns, 0, true);
                }
                BusMessage message = m; // a later batch can hold a slightly older frame: clamp to 0
                message.ts_ns = std::max(m.ts_ns, recorder.file_start_ns);
                AppendMdfRecord(bin, message, recorder.file_start_ns);
                chunk.append(reinterpret_cast<const char*>(bin.data()), bin.size());
                break;
            }

            case TraceFileFormat::kTrc:
            {
                if (recorder.file_frames == 0)
                {
                    recorder.file_start_ns = m.ts_ns;
                    AppendTrcHeader(chunk, m.ts_ns);
                }
                if (m.type != BusType::kCan)
                {
                    break;  // no LIN in TRC; leaves a gap in the message numbers
                }
                const auto [it, inserted] = recorder.channels.try_emplace(m.iface, static_cast<int>(recorder.channels.size()) + 1);
                AppendTrcLine(chunk, m, recorder.file_frames + 1, recorder.file_start_ns, it->second);
                chunk += "\r\n";
                break;
            }

            case TraceFileFormat::kBlf:
            {
                if (recorder.file_frames == 0)
                {
                    recorder.blf = {.start_ns = BlfStartNs(m.ts_ns), .last_ns = m.ts_ns};
                    bin.clear();
                    AppendBlfHeader(bin, recorder.blf); // FinishFile writes the real sizes over it
                    chunk.append(reinterpret_cast<const char*>(bin.data()), bin.size());
                }
                AppendBlfObject(recorder.blf_objects, m, recorder.blf.start_ns); // clamps an older frame to 0
                recorder.blf.last_ns = std::max(recorder.blf.last_ns, m.ts_ns);
                ++recorder.blf.object_count;
                if (recorder.blf_objects.size() >= kBlfContainerMax)
                {
                    FlushBlf(recorder, chunk); // a full container: the split below sees its size
                }
                break;
            }

            default:
                AppendCandumpLine(chunk, m, recorder.iface_name(m.iface));
                chunk += '\n';
                break;
        }

        ++recorder.file_frames;
        ++recorder.frames_written;
    }

    if (recorder.active.format == TraceFileFormat::kBlf)
    {
        FlushBlf(recorder, chunk);
    }
    if (!WriteChunk(recorder, chunk))
    {
        return false;
    }
    // Flush every batch so a crash loses at most one drain interval.
    if (!recorder.file.flush())
    {
        SetIoError(recorder, "write");
        return false;
    }
    return true;
}

void ReportFailure(Recorder& recorder)
{
    recorder.recording = false;
    {
        const std::scoped_lock lock(recorder.pending_mutex);
        recorder.pending.clear();
    }
    recorder.file.close();

    LogError(std::format("Trace recording failed: {}", recorder.last_error));
    recorder.armed = false;
}

void StartRecording(Recorder& recorder)
{
    if (recorder.recording)
    {
        return;
    }

    recorder.active = recorder.config;
    if (!RecorderFormatSupported(recorder.active.format))
    {
        recorder.last_error = std::format("{} cannot be recorded continuously", TraceFormatName(recorder.active.format));
        ReportFailure(recorder);
        return;
    }

    {
        const std::scoped_lock lock(recorder.pending_mutex);
        recorder.pending.clear();
        recorder.dropped = 0;
    }
    recorder.session_start = floor<seconds>(ToLocalTime(system_clock::now()));
    recorder.channels.clear();
    recorder.file_index = 0;
    recorder.total_bytes = 0;
    recorder.frames_written = 0;

    if (!OpenNextFile(recorder))
    {
        ReportFailure(recorder);
        return;
    }

    recorder.recording = true;
    LogInfo(std::format("Recording trace to {}", recorder.file_path));
}

void StopRecording(Recorder& recorder)
{
    if (!recorder.recording.exchange(false))
    {
        return;
    }

    if (!WriteMessages(recorder, TakePending(recorder, true)) || !FinishFile(recorder))
    {
        ReportFailure(recorder);
        return;
    }

    LogInfo(std::format("Recording stopped: {} frames ({:.1f} MiB) in {} file(s)", recorder.frames_written,
                         static_cast<double>(recorder.total_bytes) / (1024.0 * 1024.0), recorder.file_index));

    uint64_t dropped = 0;
    {
        const std::scoped_lock lock(recorder.pending_mutex);
        dropped = recorder.dropped;
    }
    if (dropped > 0)
    {
        LogWarning(std::format("Recording could not keep up with the bus: {} frames were dropped", dropped));
    }
}

}

std::string RecorderFileName(const RecordingConfig& config, local_seconds start, int index)
{
    std::string name(Trim(config.file_name_pattern));
    if (name.empty())
    {
        name = RecordingConfig{}.file_name_pattern;
    }

    // Split parts need distinct names even if the pattern does not ask for it.
    if (config.split_size_mb > 0 && name.find("{index}") == std::string::npos)
    {
        name += "_{index}";
    }

    ReplaceAll(name, "{date}", std::format("{:%Y%m%d}", start));
    ReplaceAll(name, "{time}", std::format("{:%H%M%S}", start));
    ReplaceAll(name, "{index}", std::format("{:03}", index));
    ReplaceAll(name, "/", "_");
    ReplaceAll(name, "\\", "_");

    return std::format("{}.{}", name, TraceFormatExtension(config.format));
}

void RecorderSetArmed(Recorder& recorder, bool armed, bool measurement_running)
{
    if (armed == recorder.armed)
    {
        return;
    }
    recorder.armed = armed;

    if (!armed)
    {
        StopRecording(recorder);
    }
    else if (measurement_running)
    {
        StartRecording(recorder);
    }
}

void RecorderMeasurementStarting(Recorder& recorder)
{
    if (recorder.armed)
    {
        StartRecording(recorder);
    }
}

void RecorderMeasurementAborted(Recorder& recorder)
{
    if (!recorder.recording.exchange(false))
    {
        return;
    }
    recorder.file.close(); // no listener ran, nothing was received: drop the file rather than finish it
    std::error_code ec;
    fs::remove(recorder.file_path, ec);
    LogInfo(std::format("Recording discarded, the measurement did not start: {}", recorder.file_path));
}

void RecorderMeasurementStopped(Recorder& recorder)
{
    StopRecording(recorder);
    if (recorder.armed && !recorder.config.stay_armed)
    {
        recorder.armed = false;
    }
}

void RecorderEnqueue(Recorder& recorder, const BusMessage& message)
{
    if (!recorder.recording.load(std::memory_order_relaxed))
    {
        return;
    }

    const std::scoped_lock lock(recorder.pending_mutex);
    if (recorder.pending.size() >= Recorder::kMaxPending)
    {
        ++recorder.dropped;
        return;
    }
    recorder.pending.push_back(message);
}

void RecorderDrain(Recorder& recorder)
{
    if (recorder.recording && !WriteMessages(recorder, TakePending(recorder, false)))
    {
        ReportFailure(recorder);
    }
}
