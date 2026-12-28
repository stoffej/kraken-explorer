/*
  Copyright (c) 2015, 2016 Hubert Denkmair <hubert@denkmair.de>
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

#include "trace_file_writer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <ostream>
#include <string_view>
#include <ranges>
#include <unordered_map>
#include <vector>

#include "core/pcapng.h"
#include "core/socket_can.h"
#include "core/trace_line_format.h"

#include <zlib.h>

// VERSION_STRING is a global compile definition for the application; keep a fallback.
#ifndef VERSION_STRING
#define VERSION_STRING "dev"
#endif

namespace
{

void WriteBytes(std::ostream& out, const std::vector<uint8_t>& bytes)
{
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void AppendRaw(std::vector<uint8_t>& out, std::string_view text)
{
    out.insert(out.end(), text.begin(), text.end());
}

// TXBLOCK / MDBLOCK size: 24-byte header + text + NUL, padded to 8 bytes.
[[nodiscard]] constexpr uint64_t MdfTextBlockSize(std::string_view text) noexcept
{
    return (24 + static_cast<uint64_t>(text.size()) + 1 + 7) & ~uint64_t{7};
}

struct MdfChannel
{
    std::string_view name;
    std::string_view unit;
    uint8_t type;        // cn_type: 0 = fixed length, 2 = master
    uint8_t sync_type;   // cn_sync_type: 0 = none, 1 = time
    uint8_t data_type;   // cn_data_type: 0 = UINT LE, 4 = REAL LE, 10 = byte array
    uint32_t byte_offset;
    uint32_t bit_count;
    uint64_t offset = 0;
    uint64_t name_offset = 0;
    uint64_t unit_offset = 0;
};


[[nodiscard]] int64_t NowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

constexpr std::size_t kLineChunk = std::size_t{1} << 16; // frames per chunk; a chunk starts at a multiple

// Every frame's bytes, encoded on up to 16 threads in chunks of kLineChunk frames and handed to
// sink in file order: one thread formatted ~3.7M text lines/s (a 2 GB candump took 12 s), the
// binary records are as independent. encode(buf, m, i) appends frame i's bytes and may only read
// shared state. Exceptions from a chunk (a stopped write) reach the caller.
template <class Buffer, class Frames, class Encode, class Sink>
void EncodeParallel(const Frames& messages, const Encode& encode, const Sink& sink)
{
    constexpr std::size_t kChunk = kLineChunk;
    const std::size_t frame_count = std::ranges::size(messages);
    const std::size_t chunks = (frame_count + kChunk - 1) / kChunk;
    const std::size_t threads = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 16);
    std::vector<Buffer> bufs(threads);
    std::vector<std::future<void>> inflight(threads);
    const auto launch = [&](std::size_t k)
    {
        inflight[k % threads] = std::async(std::launch::async, [&, k]
        {
            Buffer& buffer = bufs[k % threads];
            buffer.clear();
            for (std::size_t i = k * kChunk; i < std::min(frame_count, (k + 1) * kChunk); ++i)
            {
                encode(buffer, messages[i], i);
            }
        });
    };
    for (std::size_t k = 0; k < std::min(threads, chunks); ++k)
    {
        launch(k);
    }
    for (std::size_t k = 0; k < chunks; ++k)
    {
        inflight[k % threads].get();
        sink(bufs[k % threads]);
        if (k + threads < chunks)
        {
            launch(k + threads);
        }
    }
}

template <class Frames, class Line>
void WriteLines(std::ostream& out, const Frames& messages, const Line& line)
{
    EncodeParallel<std::string>(messages, line, [&](const std::string& text) { out.write(text.data(), static_cast<std::streamsize>(text.size())); });
}

template <class Frames, class Encode>
void WriteRecords(std::ostream& out, const Frames& messages, const Encode& encode)
{
    EncodeParallel<std::vector<uint8_t>>(messages, encode, [&](const std::vector<uint8_t>& bytes) { WriteBytes(out, bytes); });
}

// Linux candump -L lines.
template <class Frames>
void WriteCandump(std::ostream& out, const Frames& messages, const IfaceNameFn& iface_name)
{
    std::vector<std::string> names; // iface_name per interface, looked up once (it returns a new string)
    for (const BusMessage& m : messages)
    {
        if (m.iface >= names.size())
        {
            names.resize(m.iface + 1u);
        }
        if (names[m.iface].empty())
        {
            names[m.iface] = iface_name(m.iface);
        }
    }
    WriteLines(out, messages, [&](std::string& text, const BusMessage& message, std::size_t)
    {
        AppendCandumpLine(text, message, names[message.iface]);
        text += '\n';
    });
}

// Vector ASC; times relative to the earliest message (the trace may be unsorted), channels numbered 1.. in order
// of first appearance. An empty trace still gets header and footer.
template <class Frames>
void WriteVectorAsc(std::ostream& out, const Frames& messages)
{
    using namespace std::chrono;
    // One pass for the earliest time and the channel numbers (1.. in order of first appearance).
    int64_t start_ns = messages.empty() ? NowNs() : INT64_MAX;
    std::vector<int> channel; // per iface, 0 = not seen
    int channels = 0;
    for (const BusMessage& m : messages)
    {
        start_ns = std::min(start_ns, m.ts_ns);
        if (m.iface >= channel.size())
        {
            channel.resize(m.iface + 1u, 0);
        }
        if (channel[m.iface] == 0)
        {
            channel[m.iface] = ++channels;
        }
    }

    std::string line;
    AppendAscHeader(line, system_clock::time_point(duration_cast<system_clock::duration>(nanoseconds(start_ns))));
    out << line;
    WriteLines(out, messages, [&](std::string& text, const BusMessage& message, std::size_t)
    {
        AppendAscLine(text, message, start_ns, channel[message.iface]);
        text += '\n';
    });
    out << kAscFooter << '\n';
}

// PEAK PCAN trace 2.1; like ASC, times relative to the earliest message and buses numbered 1.. in order of first
// appearance. LIN frames have no TRC representation and are left out.
template <class Frames>
void WriteTrc(std::ostream& out, const Frames& messages)
{
    // One pass for the earliest time, the bus numbers (1.. in order of first appearance) and the
    // message numbers (CAN frames only) at each 64k-frame mark, so the lines format in parallel.
    constexpr std::size_t kMark = kLineChunk;
    int64_t start_ns = messages.empty() ? NowNs() : INT64_MAX;
    std::vector<int> bus;
    int buses = 0;
    std::vector<uint64_t> number_at; // CAN frames before frame k * mark
    uint64_t can_frames = 0;
    std::size_t i = 0;
    for (const BusMessage& m : messages)
    {
        if (i++ % kMark == 0)
        {
            number_at.push_back(can_frames);
        }
        start_ns = std::min(start_ns, m.ts_ns);
        if (m.type != BusType::kCan)
        {
            continue;
        }
        ++can_frames;
        if (m.iface >= bus.size())
        {
            bus.resize(m.iface + 1u, 0);
        }
        if (bus[m.iface] == 0)
        {
            bus[m.iface] = ++buses;
        }
    }

    std::string line;
    AppendTrcHeader(line, start_ns);
    out << line;
    WriteLines(out, messages, [&](std::string& text, const BusMessage& message, std::size_t index)
    {
        static thread_local uint64_t number = 0; // this thread's chunk: CAN frames so far
        if (index % kLineChunk == 0)
        {
            number = number_at[index / kMark];
        }
        if (message.type != BusType::kCan)
        {
            return;
        }
        AppendTrcLine(text, message, ++number, start_ns, bus[message.iface]);
        text += "\r\n";
    });
}

// ASAM MDF 4.10 with one channel group of fixed-size records:
//   t (REAL, seconds since the first message, master)
//   | CAN_ID (canid_t, see core/socket_can.h: flags, error classes for error frames)
//   | DLC (payload length) | Dir (0 = Rx, 1 = Tx) | DataBytes (64-byte array)
template <class Frames>
void WriteVectorMdf(std::ostream& out, const Frames& messages)
{
    // The master channel t must be non-decreasing; frames of several interfaces may not be.
    if (!std::ranges::is_sorted(messages, {}, &BusMessage::ts_ns))
    {
        std::vector<BusMessage> sorted(messages.begin(), messages.end());
        std::ranges::stable_sort(sorted, {}, &BusMessage::ts_ns);
        WriteVectorMdf(out, std::span<const BusMessage>(sorted));
        return;
    }
    const int64_t t_start_ns = messages.empty() ? NowNs() / 1000000 * 1000000 : messages.front().ts_ns;
    std::vector<uint8_t> header;
    (void)AppendMdfHeader(header, t_start_ns, static_cast<uint64_t>(messages.size()), false);
    WriteBytes(out, header);
    WriteRecords(out, messages, [&](std::vector<uint8_t>& record, const BusMessage& message, std::size_t)
    {
        AppendMdfRecord(record, message, t_start_ns);
    });
}

// Windows SYSTEMTIME of a UTC ns timestamp: year, month, day of week, day, hour, minute, second, ms.
void AppendSystemtime(std::vector<uint8_t>& out, int64_t timestamp_ns)
{
    using namespace std::chrono;
    const sys_time<nanoseconds> utc_time{nanoseconds{timestamp_ns}};
    const auto day = floor<days>(utc_time);
    const year_month_day ymd{day};
    const hh_mm_ss hms{floor<milliseconds>(utc_time - day)};
    for (const unsigned field : {static_cast<unsigned>(static_cast<int>(ymd.year())), static_cast<unsigned>(ymd.month()),
                             weekday{day}.c_encoding(), static_cast<unsigned>(ymd.day()),
                             static_cast<unsigned>(hms.hours().count()), static_cast<unsigned>(hms.minutes().count()),
                             static_cast<unsigned>(hms.seconds().count()), static_cast<unsigned>(hms.subseconds().count())})
    {
        AppendLe(out, static_cast<uint16_t>(field));
    }
}

// Vector BLF: CAN_MESSAGE, CAN_FD_MESSAGE_64 and CAN_ERROR_EXT objects, LIN_MESSAGE /
// LIN_CRC_ERROR / LIN_SLEEP for LIN frames (header v1, ns timestamps since the file start: the
// first frame's whole millisecond, as SYSTEMTIME holds no less) in LOG_CONTAINERs of 128 KiB:
// stored when exported, zlib-compressed when recorded. Channel = iface + 1.
// ponytail: exports are not compressed (files ~5x bigger than Vector's); a LIN frame nobody
// answered goes out as a LIN_MESSAGE (Vector has LIN_RCV_ERROR for it).
// One BLF object (CAN, CAN FD, error, LIN, LIN sleep/wakeup) of m, padded as the readers expect.
// Returns its size, so a first pass can size the file without building it.
std::size_t AppendBlfObject(std::vector<uint8_t>* inner_ptr, const BusMessage& message, int64_t start)
{
    const bool fd = HasFlag(message, bus_flag::kFd);
    const bool lin = message.type == BusType::kLin;
    const uint32_t type = lin ? (HasFlag(message, bus_flag::kLinSleep | bus_flag::kLinWakeup) ? 20
                                 : (message.errors & bus_error::kLinChecksumError) != 0 ? 12 : 11)
                              : IsErrorFrame(message) ? 73 : fd ? 101 : 1;
    const uint32_t body = type == 73 ? 32 : type == 101 ? 40u + message.len : type == 20 ? 8 : lin ? 24 : 16;
    const uint32_t id = CanId(message) | (HasFlag(message, bus_flag::kExtended) ? 0x80000000u : 0);
    if (inner_ptr == nullptr)
    {
        return 32 + body + body % 4;
    }
    std::vector<uint8_t>& inner = *inner_ptr;
    AppendRaw(inner, "LOBJ");
    AppendLe(inner, uint16_t{32});        // header size
    AppendLe(inner, uint16_t{1});         // header version
    AppendLe(inner, uint32_t{32 + body}); // object size
    AppendLe(inner, type);
    AppendLe(inner, uint32_t{2});         // flags: TIME_ONE_NANS
    AppendLe(inner, uint16_t{0});         // client index
    AppendLe(inner, uint16_t{0});         // object version
    AppendLe(inner, static_cast<uint64_t>(std::max<int64_t>(0, message.ts_ns - start)));
    const auto channel = static_cast<uint16_t>(message.iface + 1);
    if (type == 73)
    {
        AppendLe(inner, channel);
        AppendLe(inner, uint16_t{0});     // length
        inner.resize(inner.size() + 28);   // flags, ecc, position, dlc, frame length, id, ext flags, data
    }
    else if (type == 101)
    {
        inner.push_back(static_cast<uint8_t>(channel));
        inner.push_back(message.dlc);
        inner.push_back(message.len);            // valid data bytes
        inner.push_back(0);                // tx count
        AppendLe(inner, id);
        AppendLe(inner, uint32_t{0});     // frame length
        AppendLe(inner, uint32_t{0x1000u | (HasFlag(message, bus_flag::kBrs) ? 0x2000u : 0u)}); // EDL, BRS
        inner.resize(inner.size() + 18);   // bit timings, offsets, bit count
        inner.push_back(HasFlag(message, bus_flag::kTx) ? 1 : 0);
        inner.push_back(0);                // ext data offset
        AppendLe(inner, uint32_t{0});     // crc
        inner.insert(inner.end(), message.data.begin(), message.data.begin() + message.len);
    }
    else if (type == 20)
    {
        AppendLe(inner, channel);
        inner.push_back(0);                // reason
        inner.push_back(HasFlag(message, bus_flag::kLinWakeup) ? 0x02 : 0); // flags bit 1: awake after this event
        AppendLe(inner, uint32_t{0});
    }
    else if (lin)
    {
        AppendLe(inner, channel);
        inner.push_back(static_cast<uint8_t>(message.id));
        inner.push_back(message.len);
        inner.insert(inner.end(), message.data.begin(), message.data.begin() + 8);
        inner.resize(inner.size() + 4);    // fsm id, fsm state, header time, full time
        AppendLe(inner, uint16_t{0});     // crc
        inner.push_back(HasFlag(message, bus_flag::kTx) ? 1 : 0);
        inner.resize(inner.size() + 5);    // reserved
    }
    else
    {
        AppendLe(inner, channel);
        inner.push_back(static_cast<uint8_t>((HasFlag(message, bus_flag::kTx) ? 0x01 : 0) | (HasFlag(message, bus_flag::kRtr) ? 0x80 : 0)));
        inner.push_back(message.dlc);
        AppendLe(inner, id);
        inner.insert(inner.end(), message.data.begin(), message.data.begin() + 8);
    }
    inner.resize(inner.size() + body % 4); // padding, as the readers expect
    return 32 + body + body % 4;
}

template <class Frames>
void WriteBlf(std::ostream& out, const Frames& messages)
{
    const int64_t start = BlfStartNs(messages.empty() ? NowNs() : messages.front().ts_ns);
    // First pass: the objects' total size and count, for the file header; then the containers are
    // written as they fill (objects may straddle two containers, as in Vector's files).
    uint64_t total = 0;
    uint32_t count = 0;
    for (const BusMessage& m : messages)
    {
        total += AppendBlfObject(nullptr, m, start);
        ++count;
    }

    constexpr std::size_t kChunk = kBlfContainerMax;
    std::vector<uint8_t> block;
    const uint64_t containers = (total + kChunk - 1) / kChunk;
    const uint64_t tail = total - (containers == 0 ? 0 : (containers - 1) * kChunk);
    AppendBlfHeader(block, {.start_ns = start,
                            .last_ns = messages.empty() ? start : messages.back().ts_ns,
                            .file_size = kBlfHeaderSize + containers * 32 + total + tail % 4,
                            .uncompressed_size = kBlfHeaderSize + containers * 32 + total,
                            .object_count = count});
    WriteBytes(out, block);

    std::vector<uint8_t> inner;
    const auto container = [&](const uint8_t* bytes, std::size_t length)
    {
        block.clear();
        AppendBlfContainer(block, {bytes, length}, false);
        WriteBytes(out, block);
    };
    EncodeParallel<std::vector<uint8_t>>(
        messages, [&](std::vector<uint8_t>& objects, const BusMessage& message, std::size_t) { AppendBlfObject(&objects, message, start); },
        [&](const std::vector<uint8_t>& objects)
        {
            inner.insert(inner.end(), objects.begin(), objects.end());
            std::size_t used = 0;
            for (; inner.size() - used >= kChunk; used += kChunk)
            {
                container(inner.data() + used, kChunk);
            }
            inner.erase(inner.begin(), inner.begin() + static_cast<std::ptrdiff_t>(used));
        });
    if (!inner.empty())
    {
        container(inner.data(), inner.size());
    }
}

// libpcap, microsecond timestamps, LINKTYPE_CAN_SOCKETCAN.
template <class Frames>
void WritePcap(std::ostream& out, const Frames& messages)
{
    std::vector<uint8_t> header;
    AppendLe(header, uint32_t{0xA1B2C3D4});  // magic: microsecond timestamps
    AppendLe(header, uint16_t{2});
    AppendLe(header, uint16_t{4});
    AppendLe(header, int32_t{0});            // thiszone: UTC
    AppendLe(header, uint32_t{0});           // sigfigs
    AppendLe(header, uint32_t{72});          // snaplen: CANFD_MTU
    AppendLe(header, uint32_t{227});         // LINKTYPE_CAN_SOCKETCAN

    WriteBytes(out, header);
    WriteRecords(out, messages, [](std::vector<uint8_t>& record, const BusMessage& message, std::size_t)
    {
        const std::size_t record_start = record.size();
        record.resize(record_start + 16); // record header, filled in once the frame's size is known
        AppendSocketcanFrame(record, message);
        const auto size = static_cast<uint32_t>(record.size() - record_start - 16);
        const int64_t ts_us = message.ts_ns / 1000;
        const uint32_t head[4] = {static_cast<uint32_t>(ts_us / 1000000), static_cast<uint32_t>(ts_us % 1000000), size, size}; // incl_len, orig_len
        for (int k = 0; k < 16; ++k)
        {
            record[record_start + k] = static_cast<uint8_t>(head[k / 4] >> (8 * (k % 4)));
        }
    });
}

// pcapng: one section, one interface description per interface in order of
// first appearance, then one enhanced packet per message.
template <class Frames>
void WritePcapng(std::ostream& out, const Frames& messages, const IfaceNameFn& iface_name)
{
    std::unordered_map<uint16_t, uint32_t> index;
    std::vector<uint16_t> order;
    for (const BusMessage& m : messages)
    {
        if (index.try_emplace(m.iface, static_cast<uint32_t>(order.size())).second)
        {
            order.push_back(m.iface);
        }
    }

    std::vector<uint8_t> header;
    PcapngAppendSectionHeader(header);
    for (const uint16_t iface : order)
    {
        PcapngAppendInterface(header, iface_name(iface));
    }
    WriteBytes(out, header);
    WriteRecords(out, messages, [&](std::vector<uint8_t>& record, const BusMessage& message, std::size_t) { PcapngAppendPacket(record, message, index.at(message.iface)); });
}

template <class Frames>
void WriteFrames(std::ostream& out, TraceFileFormat format, const Frames& messages, const IfaceNameFn& iface_name)
{
    switch (format)
    {
        case TraceFileFormat::kCanDump:   WriteCandump(out, messages, iface_name); return;
        case TraceFileFormat::kVectorAsc: WriteVectorAsc(out, messages); return;
        case TraceFileFormat::kVectorMdf: WriteVectorMdf(out, messages); return;
        case TraceFileFormat::kPcap:      WritePcap(out, messages); return;
        case TraceFileFormat::kPcapNg:    WritePcapng(out, messages, iface_name); return;
        case TraceFileFormat::kTrc:       WriteTrc(out, messages); return;
        case TraceFileFormat::kBlf:       WriteBlf(out, messages); return;
    }
}

struct WriteStopped
{
};

} // namespace

void AppendBlfHeader(std::vector<uint8_t>& out, const BlfHeader& header)
{
    const std::size_t begin = out.size();
    AppendRaw(out, "LOGG");
    AppendLe(out, static_cast<uint32_t>(kBlfHeaderSize));
    out.insert(out.end(), {0, 0, 0, 0, 2, 6, 8, 1}); // application id + version, BLF 2.6.8.1
    AppendLe(out, header.file_size);
    AppendLe(out, header.uncompressed_size);
    AppendLe(out, header.object_count);
    AppendLe(out, uint32_t{0});                       // objects read
    AppendSystemtime(out, header.start_ns);
    AppendSystemtime(out, header.last_ns);
    out.resize(begin + kBlfHeaderSize);
}

std::size_t AppendBlfObject(std::vector<uint8_t>& out, const BusMessage& message, int64_t start_ns)
{
    return AppendBlfObject(&out, message, start_ns);
}

uint64_t AppendBlfContainer(std::vector<uint8_t>& out, std::span<const uint8_t> objects, bool compress)
{
    std::vector<uint8_t> packed;
    if (compress)
    {
        uLongf size = compressBound(static_cast<uLong>(objects.size()));
        packed.resize(size);
        if (compress2(packed.data(), &size, objects.data(), static_cast<uLong>(objects.size()), Z_DEFAULT_COMPRESSION) == Z_OK)
        {
            packed.resize(size);
        }
        else
        {
            compress = false; // out of memory: store it instead
        }
    }
    const std::span<const uint8_t> payload = compress ? std::span<const uint8_t>(packed) : objects;
    AppendRaw(out, "LOBJ");
    AppendLe(out, uint16_t{16});                      // base header only
    AppendLe(out, uint16_t{1});
    AppendLe(out, static_cast<uint32_t>(32 + payload.size()));
    AppendLe(out, uint32_t{10});                      // LOG_CONTAINER
    AppendLe(out, static_cast<uint16_t>(compress ? 2 : 0)); // zlib or stored
    out.resize(out.size() + 6);
    AppendLe(out, static_cast<uint32_t>(objects.size())); // uncompressed size
    out.resize(out.size() + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    out.resize(out.size() + payload.size() % 4);      // padding, as the readers expect
    return 32 + objects.size();
}

MdfLayout AppendMdfHeader(std::vector<uint8_t>& out, int64_t start_ns, uint64_t record_count, bool unfinalized)
{
    MdfLayout layout;
    // Block sizes follow the ASAM MDF 4.1 block definitions: 24-byte common
    // header, 8 bytes per link, then the block's data section.
    constexpr uint64_t kSzId = 64;
    constexpr uint64_t kSzHd = 104;  // 6 links + 32 data
    constexpr uint64_t kSzFh = 56;   // 2 links + 16 data
    constexpr uint64_t kSzDg = 64;   // 4 links + 8 data
    constexpr uint64_t kSzCg = 104;  // 6 links + 32 data
    constexpr uint64_t kSzCn = 160;  // 8 links + 72 data

    // Microsecond resolution, as the trace timestamps always had.
    const auto start_time_ns = static_cast<uint64_t>(start_ns / 1000) * 1000;

    // The file history comment must be an MDBLOCK with <FHcomment>.
    const std::string fh_comment =
        std::string("<FHcomment xmlns=\"http://www.asam.net/mdf/v4\"><TX>Kraken Explorer trace export</TX>"
                    "<tool_id>Kraken Explorer</tool_id><tool_vendor>Kraken Explorer</tool_vendor><tool_version>")
        + VERSION_STRING + "</tool_version></FHcomment>";
    constexpr std::string_view kAcquisitionName = "CAN";

    std::array<MdfChannel, 5> channels = {{
        { "t",         "s", 2, 1, 4,  0,  64  },
        { "CAN_ID",    "",  0, 0, 0,  8,  32  },
        { "DLC",       "",  0, 0, 0,  12, 8   },
        { "Dir",       "",  0, 0, 0,  13, 8   },
        { "DataBytes", "",  0, 0, 10, 14, 512 },
    }};

    // --- Block offsets ---
    uint64_t off = kSzId + kSzHd;
    const uint64_t o_fh = off;      off += kSzFh;
    const uint64_t o_md_fh = off;   off += MdfTextBlockSize(fh_comment);
    const uint64_t o_dg = off;      off += kSzDg;
    const uint64_t o_cg = off;      off += kSzCg;
    const uint64_t o_tx_cg = off;   off += MdfTextBlockSize(kAcquisitionName);
    for (MdfChannel& ch : channels)
    {
        ch.offset = off;            off += kSzCn;
        ch.name_offset = off;       off += MdfTextBlockSize(ch.name);
        if (!ch.unit.empty())
        {
            ch.unit_offset = off;   off += MdfTextBlockSize(ch.unit);
        }
    }
    const uint64_t o_dt = off;

    std::vector<uint8_t>& bytes = out;
    const std::size_t base = bytes.size();

    auto zeros = [&bytes](size_t count) { bytes.insert(bytes.end(), count, 0); };
    auto block_header = [&bytes](std::string_view id, uint64_t length, uint64_t link_count)
    {
        AppendRaw(bytes, id);
        AppendLe(bytes, uint32_t{0});  // reserved
        AppendLe(bytes, length);
        AppendLe(bytes, link_count);
    };
    auto text_block = [&](std::string_view id, std::string_view text)
    {
        const uint64_t size = MdfTextBlockSize(text);
        block_header(id, size, 0);
        AppendRaw(bytes, text);
        zeros(static_cast<size_t>(size - 24 - text.size()));  // NUL terminator + padding
    };

    // ===== IDBLOCK (no common header) =====
    AppendRaw(bytes, unfinalized ? "UnFinMF " : "MDF     ");
    AppendRaw(bytes, "4.10    ");
    AppendRaw(bytes, "Kraken  ");  // id_prog: 8 chars, space padded
    zeros(4);                        // id_reserved1
    AppendLe(bytes, uint16_t{410});     // id_ver
    zeros(30);                       // id_reserved2
    AppendLe(bytes, uint16_t{unfinalized ? kMdfUnfinFlags : uint16_t{0}}); // id_unfin_flags
    AppendLe(bytes, uint16_t{0});       // id_custom_unfin_flags

    // ===== HDBLOCK =====
    block_header("##HD", kSzHd, 6);
    AppendLe(bytes, o_dg);              // hd_dg_first
    AppendLe(bytes, o_fh);              // hd_fh_first
    AppendLe(bytes, uint64_t{0});       // hd_ch_first
    AppendLe(bytes, uint64_t{0});       // hd_at_first
    AppendLe(bytes, uint64_t{0});       // hd_ev_first
    AppendLe(bytes, uint64_t{0});       // hd_md_comment
    AppendLe(bytes, start_time_ns);     // hd_start_time_ns (UTC)
    AppendLe(bytes, int16_t{0});        // hd_tz_offset_min
    AppendLe(bytes, int16_t{0});        // hd_dst_offset_min
    AppendLe(bytes, uint8_t{0});        // hd_time_flags: UTC, offsets not valid
    AppendLe(bytes, uint8_t{0});        // hd_time_class: local PC reference time
    AppendLe(bytes, uint8_t{0});        // hd_flags: start angle / distance not valid
    AppendLe(bytes, uint8_t{0});        // hd_reserved
    AppendLe(bytes, 0.0);               // hd_start_angle_rad
    AppendLe(bytes, 0.0);               // hd_start_distance_m

    // ===== FHBLOCK =====
    block_header("##FH", kSzFh, 2);
    AppendLe(bytes, uint64_t{0});       // fh_fh_next
    AppendLe(bytes, o_md_fh);           // fh_md_comment
    AppendLe(bytes, start_time_ns);     // fh_time_ns
    AppendLe(bytes, int16_t{0});        // fh_tz_offset_min
    AppendLe(bytes, int16_t{0});        // fh_dst_offset_min
    AppendLe(bytes, uint8_t{0});        // fh_time_flags
    zeros(3);                        // fh_reserved
    text_block("##MD", fh_comment);

    // ===== DGBLOCK =====
    block_header("##DG", kSzDg, 4);
    AppendLe(bytes, uint64_t{0});       // dg_dg_next
    AppendLe(bytes, o_cg);              // dg_cg_first
    AppendLe(bytes, o_dt);              // dg_data
    AppendLe(bytes, uint64_t{0});       // dg_md_comment
    AppendLe(bytes, uint8_t{0});        // dg_rec_id_size: single channel group
    zeros(7);                        // dg_reserved

    // ===== CGBLOCK =====
    block_header("##CG", kSzCg, 6);
    AppendLe(bytes, uint64_t{0});       // cg_cg_next
    AppendLe(bytes, channels[0].offset);// cg_cn_first
    AppendLe(bytes, o_tx_cg);           // cg_tx_acq_name
    AppendLe(bytes, uint64_t{0});       // cg_si_acq_source
    AppendLe(bytes, uint64_t{0});       // cg_sr_first
    AppendLe(bytes, uint64_t{0});       // cg_md_comment
    AppendLe(bytes, uint64_t{0});       // cg_record_id
    layout.cycle_count_at = bytes.size() - base;
    AppendLe(bytes, record_count);      // cg_cycle_count
    AppendLe(bytes, uint16_t{0});       // cg_flags
    AppendLe(bytes, uint16_t{0});       // cg_path_separator
    zeros(4);                        // cg_reserved
    AppendLe(bytes, kMdfRecordSize);   // cg_data_bytes
    AppendLe(bytes, uint32_t{0});       // cg_inval_bytes
    text_block("##TX", kAcquisitionName);

    // ===== CNBLOCKs =====
    for (size_t i = 0; i < channels.size(); ++i)
    {
        const MdfChannel& mdf_channel = channels[i];
        block_header("##CN", kSzCn, 8);
        AppendLe(bytes, i + 1 < channels.size() ? channels[i + 1].offset : uint64_t{0});  // cn_cn_next
        AppendLe(bytes, uint64_t{0});   // cn_composition
        AppendLe(bytes, mdf_channel.name_offset);// cn_tx_name
        AppendLe(bytes, uint64_t{0});   // cn_si_source
        AppendLe(bytes, uint64_t{0});   // cn_cc_conversion
        AppendLe(bytes, uint64_t{0});   // cn_data
        AppendLe(bytes, mdf_channel.unit_offset);// cn_md_unit
        AppendLe(bytes, uint64_t{0});   // cn_md_comment
        AppendLe(bytes, mdf_channel.type);
        AppendLe(bytes, mdf_channel.sync_type);
        AppendLe(bytes, mdf_channel.data_type);
        AppendLe(bytes, uint8_t{0});    // cn_bit_offset
        AppendLe(bytes, mdf_channel.byte_offset);
        AppendLe(bytes, mdf_channel.bit_count);
        AppendLe(bytes, uint32_t{0});   // cn_flags: ranges and limits not valid
        AppendLe(bytes, uint32_t{0});   // cn_inval_bit_pos
        AppendLe(bytes, uint8_t{0});    // cn_precision
        AppendLe(bytes, uint8_t{0});    // cn_reserved
        AppendLe(bytes, uint16_t{0});   // cn_attachment_count
        for (int k = 0; k < 6; ++k)
        {
            AppendLe(bytes, 0.0);       // value range, limit, extended limit
        }
        text_block("##TX", mdf_channel.name);
        if (!mdf_channel.unit.empty())
        {
            text_block("##TX", mdf_channel.unit);
        }
    }

    // ===== DTBLOCK =====
    layout.dt_length_at = bytes.size() - base + 8;
    block_header("##DT", 24 + (unfinalized ? 0 : record_count * kMdfRecordSize), 0);
    return layout;
}

void AppendMdfRecord(std::vector<uint8_t>& out, const BusMessage& message, int64_t start_ns)
{
    const uint8_t len = std::min<uint8_t>(message.len, 64);
    // canid_t as in <linux/can.h>: standard and extended frames with the same
    // number stay distinct, error frames keep their error class.
    // Microsecond resolution, as the trace timestamps always had.
    AppendLe(out, static_cast<double>(message.ts_ns / 1000 - start_ns / 1000) / 1e6);
    AppendLe(out, socket_can::FrameId(message));
    AppendLe(out, len);
    AppendLe(out, uint8_t{HasFlag(message, bus_flag::kTx) ? uint8_t{1} : uint8_t{0}});
    out.insert(out.end(), message.data.begin(), message.data.begin() + len);
    out.resize(out.size() + 64 - len);
}

bool MdfFinalize(std::ostream& out, const MdfLayout& layout, uint64_t record_count)
{
    std::vector<uint8_t> bytes;
    const auto patch = [&](uint64_t offset, auto value)
    {
        bytes.clear();
        AppendLe(bytes, value);
        out.seekp(static_cast<std::streamoff>(offset));
        WriteBytes(out, bytes);
    };
    const auto end = out.tellp();
    out.seekp(0);
    out.write("MDF     ", 8);
    patch(60, uint16_t{0}); // id_unfin_flags
    patch(layout.cycle_count_at, record_count);
    patch(layout.dt_length_at, uint64_t{24} + record_count * kMdfRecordSize);
    out.seekp(end);
    return static_cast<bool>(out);
}

void WriteTraceFile(std::ostream& out, TraceFileFormat format, std::span<const BusMessage> messages,
                      const IfaceNameFn& iface_name)
{
    WriteFrames(out, format, messages, iface_name);
}

bool WriteTraceFile(std::ostream& out, TraceFileFormat format, std::span<const FrameCacheRec> recs,
                      std::span<const FrameCachePayload> overflow, const IfaceNameFn& iface_name,
                      std::atomic<uint64_t>* done, const std::stop_token& stop)
{
    // Every writer but candump and pcap reads the frames twice (start time, sizes or interfaces
    // first): progress counts reads, reported as frames.
    const uint64_t passes = format == TraceFileFormat::kCanDump || format == TraceFileFormat::kPcap ? 1 : 2;
    // Text formats decode on several threads (WriteLines): each thread counts its own reads and adds
    // them in batches. The binary writers read on this thread only and keep a plain counter, which
    // measured faster (thread_local per frame cost them ~50 %).
    std::atomic<uint64_t> reads{0};
    const auto batch = [&]
    {
        if (stop.stop_requested())
        {
            throw WriteStopped{}; // out of the writer's loop without a stop check in each one
        }
        const uint64_t total = reads.fetch_add(0x10000, std::memory_order_relaxed) + 0x10000;
        if (done != nullptr)
        {
            done->store(std::min<uint64_t>(total / passes, recs.size()), std::memory_order_relaxed);
        }
    };
    const bool text = format == TraceFileFormat::kCanDump || format == TraceFileFormat::kVectorAsc || format == TraceFileFormat::kTrc;
    try
    {
        if (text)
        {
            WriteFrames(out, format, recs | std::views::transform([&](const FrameCacheRec& r)
            {
                static thread_local uint32_t mine = 0;
                if (++mine == 0x10000)
                {
                    mine = 0;
                    batch();
                }
                return FrameCacheDecode(r, overflow);
            }), iface_name);
        }
        else
        {
            uint32_t mine = 0;
            WriteFrames(out, format, recs | std::views::transform([&](const FrameCacheRec& frame_cache_rec)
            {
                if (++mine == 0x10000)
                {
                    mine = 0;
                    batch();
                }
                return FrameCacheDecode(frame_cache_rec, overflow);
            }), iface_name);
        }
    }
    catch (const WriteStopped&)
    {
        return false;
    }
    if (done != nullptr)
    {
        done->store(recs.size(), std::memory_order_relaxed);
    }
    return true;
}
