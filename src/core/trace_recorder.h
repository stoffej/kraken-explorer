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

#pragma once

// Streams every trace message to disk while armed and a measurement runs, so
// long recordings are not limited by the in-memory trace.
//
// RecorderEnqueue() is called from the RX threads (register RecorderRxConsumer
// in App::rx_consumers) and only copies the message into a queue. Everything else,
// including RecorderDrain() every kDrainInterval, runs on the main thread.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "core/bus_message.h"
#include "core/trace_file_format.h"
#include "core/trace_file_writer.h"

struct RecordingConfig
{
    std::string folder;
    std::string file_name_pattern = "trace_{date}_{time}";
    TraceFileFormat format = TraceFileFormat::kVectorAsc;
    int split_size_mb = 0;    // 0 = never start a new file
    bool stay_armed = true;   // keep recording armed for the next measurement
};

struct Recorder
{
    static constexpr std::chrono::milliseconds kDrainInterval{250};
    static constexpr size_t kMaxPending = 1000000;
    // ponytail: a frame reaching the queue later than this behind a newer one of another
    // interface is still written out of order; raise it if a slow driver shows that.
    static constexpr std::chrono::milliseconds kReorderWindow{50};

    IfaceNameFn iface_name;   // labels candump lines and pcapng interfaces
    RecordingConfig config;   // takes effect with the next recording
    RecordingConfig active;   // snapshot of config for the running recording

    bool armed = false;
    std::atomic<bool> recording{false};

    std::mutex pending_mutex;
    std::vector<BusMessage> pending;
    uint64_t dropped = 0;

    std::ofstream file;
    std::string file_path;
    std::string last_error;
    std::chrono::local_seconds session_start{};
    std::map<uint16_t, int> channels;              // ASC channel per interface, stable across parts
    std::map<uint16_t, uint32_t> pcap_interfaces;  // IDB index per interface in the current file
    MdfLayout mdf;                                 // MF4: what FinishFile patches to finalize
    BlfHeader blf;                                 // BLF: what FinishFile writes over the header
    std::vector<uint8_t> blf_objects;              // BLF: objects not in a container yet
    int64_t file_start_ns = 0;
    int file_index = 0;
    int64_t file_bytes = 0;
    uint64_t file_frames = 0;
    int64_t total_bytes = 0;
    uint64_t frames_written = 0;
};

[[nodiscard]] constexpr bool RecorderFormatSupported(TraceFileFormat format) noexcept
{
    return format == TraceFileFormat::kVectorAsc || format == TraceFileFormat::kCanDump
        || format == TraceFileFormat::kPcapNg || format == TraceFileFormat::kTrc || format == TraceFileFormat::kVectorMdf
        || format == TraceFileFormat::kBlf;
}

// File name (without folder) of part `index` (1-based) of a recording that
// started at local time `start`. Placeholders: {date}, {time}, {index}.
[[nodiscard]] std::string RecorderFileName(const RecordingConfig& config, std::chrono::local_seconds start, int index);

// Arming while `measurement_running` starts recording immediately; disarming stops it.
void RecorderSetArmed(Recorder& recorder, bool armed, bool measurement_running);

// Called before the listeners start / after they have finished, so no frame at
// either end of a measurement is missed.
void RecorderMeasurementStarting(Recorder& recorder);
void RecorderMeasurementStopped(Recorder& recorder);
// The measurement that RecorderMeasurementStarting began never started (no interface opened):
// the recording file, empty, is removed and the arming kept, as if Start had not been pressed.
void RecorderMeasurementAborted(Recorder& recorder);

// Thread-safe.
void RecorderEnqueue(Recorder& recorder, const BusMessage& message);
inline void RecorderRxConsumer(void* user, const BusMessage& message)
{
    RecorderEnqueue(*static_cast<Recorder*>(user), message);
}

// Writes the queued frames in time order, all but the newest kReorderWindow (written by the
// next drain or at the end of the recording). Main thread, every Recorder::kDrainInterval.
void RecorderDrain(Recorder& recorder);
