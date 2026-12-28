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

// Complete trace files in every export format, written from a plain list of
// messages to a std::ostream (open it in binary mode). Free of App so whole files
// can be unit-tested and checked against reference readers.

#include <atomic>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "core/bus_message.h"
#include "core/frame_cache_rec.h"
#include "core/trace_file_format.h"

// Our ASAM MDF4 layout in pieces, for the streaming recorder: the blocks up to and including the DT
// block's header, then one record per frame (times relative to start_ns). unfinalized writes
// "UnFinMF " with the DT length and cycle count left open, which is what a crash leaves behind and
// what CSS Electronics' CANedge writes; MdfFinalize patches them into a plain MDF file.
inline constexpr uint32_t kMdfRecordSize = 8 + 4 + 1 + 1 + 64;  // t, CAN_ID, DLC, Dir, DataBytes
inline constexpr uint16_t kMdfUnfinFlags = 0x05;                // cycle counters, last DT length
struct MdfLayout
{
    uint64_t cycle_count_at = 0; // file offsets of cg_cycle_count and the DT block's length
    uint64_t dt_length_at = 0;
};
MdfLayout AppendMdfHeader(std::vector<uint8_t>& out, int64_t start_ns, uint64_t record_count, bool unfinalized);
void AppendMdfRecord(std::vector<uint8_t>& out, const BusMessage& message, int64_t start_ns);
bool MdfFinalize(std::ostream& out, const MdfLayout& layout, uint64_t record_count);

// Vector BLF in pieces, for the streaming recorder: the 144-byte file header (rewritten with the
// final sizes when the file is closed), one object per frame (times relative to start_ns), and
// LOG_CONTAINERs that carry the objects, zlib-compressed or stored.
inline constexpr std::size_t kBlfHeaderSize = 144;
inline constexpr std::size_t kBlfContainerMax = 128 * 1024; // uncompressed bytes per container
struct BlfHeader
{
    int64_t start_ns = 0;            // BlfStartNs of the first frame
    int64_t last_ns = 0;             // the last frame's time
    uint64_t file_size = kBlfHeaderSize;
    uint64_t uncompressed_size = kBlfHeaderSize;
    uint32_t object_count = 0;
};
// The whole millisecond at or before first_ns: the file start (SYSTEMTIME holds no less).
[[nodiscard]] constexpr int64_t BlfStartNs(int64_t first_ns) noexcept
{
    return first_ns - (first_ns % 1'000'000 + 1'000'000) % 1'000'000;
}
void AppendBlfHeader(std::vector<uint8_t>& out, const BlfHeader& header);
// Returns the object's size.
std::size_t AppendBlfObject(std::vector<uint8_t>& out, const BusMessage& message, int64_t start_ns);
// One LOG_CONTAINER of objects (at most kBlfContainerMax bytes); returns the bytes it adds to the
// header's uncompressed size.
uint64_t AppendBlfContainer(std::vector<uint8_t>& out, std::span<const uint8_t> objects, bool compress);

// Interface label for candump lines and pcapng interface descriptions.
using IfaceNameFn = std::function<std::string(uint16_t iface)>;

void WriteTraceFile(std::ostream& out, TraceFileFormat format, std::span<const BusMessage> messages,
                      const IfaceNameFn& iface_name);

// The same from a frame cache's records (core/frame_cache_rec.h), decoded one at a time and written
// in pieces: a 12 GB log converts without its frames as BusMessages in RAM. done (optional) gets the
// frames written so far now and then; a stop request ends the write early and returns false (the
// output is then incomplete).
bool WriteTraceFile(std::ostream& out, TraceFileFormat format, std::span<const FrameCacheRec> recs,
                      std::span<const FrameCachePayload> overflow, const IfaceNameFn& iface_name,
                      std::atomic<uint64_t>* done = nullptr, const std::stop_token& stop = {});

