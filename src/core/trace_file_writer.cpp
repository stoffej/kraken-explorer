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

void AppendRaw(std::vector<uint8_t>& out, std::string_view s)
{
    out.insert(out.end(), s.begin(), s.end());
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
    const std::size_t n = std::ranges::size(messages);
    const std::size_t chunks = (n + kChunk - 1) / kChunk;
    const std::size_t threads = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 16);
    std::vector<Buffer> bufs(threads);
    std::vector<std::future<void>> inflight(threads);
    const auto launch = [&](std::size_t k)
    {
        inflight[k % threads] = std::async(std::launch::async, [&, k]
        {
            Buffer& b = bufs[k % threads];
            b.clear();
            for (std::size_t i = k * kChunk; i < std::min(n, (k + 1) * kChunk); ++i)
            {
                encode(b, messages[i], i);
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
    EncodeParallel<std::string>(messages, line, [&](const std::string& t) { out.write(t.data(), static_cast<std::streamsize>(t.size())); });
}

template <class Frames, class Encode>
void WriteRecords(std::ostream& out, const Frames& messages, const Encode& encode)
{
    EncodeParallel<std::vector<uint8_t>>(messages, encode, [&](const std::vector<uint8_t>& b) { WriteBytes(out, b); });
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
    WriteLines(out, messages, [&](std::string& t, const BusMessage& m, std::size_t)
    {
        AppendCandumpLine(t, m, names[m.iface]);
        t += '\n';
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
    WriteLines(out, messages, [&](std::string& t, const BusMessage& m, std::size_t)
    {
        AppendAscLine(t, m, start_ns, channel[m.iface]);
        t += '\n';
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
    WriteLines(out, messages, [&](std::string& t, const BusMessage& m, std::size_t index)
    {
        static thread_local uint64_t number = 0; // this thread's chunk: CAN frames so far
        if (index % kLineChunk == 0)
        {
            number = number_at[index / kMark];
        }
        if (m.type != BusType::kCan)
        {
            return;
        }
        AppendTrcLine(t, m, ++number, start_ns, bus[m.iface]);
        t += "\r\n";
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
    std::vector<uint8_t> b;
    (void)AppendMdfHeader(b, t_start_ns, static_cast<uint64_t>(messages.size()), false);
    WriteBytes(out, b);
    WriteRecords(out, messages, [&](std::vector<uint8_t>& r, const BusMessage& m, std::size_t)
    {
        AppendMdfRecord(r, m, t_start_ns);
    });
}

// Windows SYSTEMTIME of a UTC ns timestamp: year, month, day of week, day, hour, minute, second, ms.
void AppendSystemtime(std::vector<uint8_t>& b, int64_t ns)
{
    using namespace std::chrono;
    const sys_time<nanoseconds> t{nanoseconds{ns}};
    const auto day = floor<days>(t);
    const year_month_day ymd{day};
    const hh_mm_ss hms{floor<milliseconds>(t - day)};
    for (const unsigned v : {static_cast<unsigned>(static_cast<int>(ymd.year())), static_cast<unsigned>(ymd.month()),
                             weekday{day}.c_encoding(), static_cast<unsigned>(ymd.day()),
                             static_cast<unsigned>(hms.hours().count()), static_cast<unsigned>(hms.minutes().count()),
                             static_cast<unsigned>(hms.seconds().count()), static_cast<unsigned>(hms.subseconds().count())})
    {
        AppendLe(b, static_cast<uint16_t>(v));
    }
}

// Vector BLF: CAN_MESSAGE, CAN_FD_MESSAGE_64 and CAN_ERROR_EXT objects, LIN_MESSAGE /
// LIN_CRC_ERROR / LIN_SLEEP for LIN frames (header v1, ns timestamps since the file start: the
// first frame's whole millisecond, as SYSTEMTIME holds no less) in stored (uncompressed)
// LOG_CONTAINERs of 128 KiB. Channel = iface + 1.
// ponytail: no zlib containers (files ~5x bigger than Vector's); a LIN frame nobody answered
// goes out as a LIN_MESSAGE (Vector has LIN_RCV_ERROR for it).
// One BLF object (CAN, CAN FD, error, LIN, LIN sleep/wakeup) of m, padded as the readers expect.
// Returns its size, so a first pass can size the file without building it.
std::size_t AppendBlfObject(std::vector<uint8_t>* inner_ptr, const BusMessage& m, int64_t start)
{
    const bool fd = HasFlag(m, bus_flag::kFd);
    const bool lin = m.type == BusType::kLin;
    const uint32_t type = lin ? (HasFlag(m, bus_flag::kLinSleep | bus_flag::kLinWakeup) ? 20
                                 : (m.errors & bus_error::kLinChecksumError) != 0 ? 12 : 11)
                              : IsErrorFrame(m) ? 73 : fd ? 101 : 1;
    const uint32_t body = type == 73 ? 32 : type == 101 ? 40u + m.len : type == 20 ? 8 : lin ? 24 : 16;
    const uint32_t id = CanId(m) | (HasFlag(m, bus_flag::kExtended) ? 0x80000000u : 0);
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
    AppendLe(inner, static_cast<uint64_t>(std::max<int64_t>(0, m.ts_ns - start)));
    const auto channel = static_cast<uint16_t>(m.iface + 1);
    if (type == 73)
    {
        AppendLe(inner, channel);
        AppendLe(inner, uint16_t{0});     // length
        inner.resize(inner.size() + 28);   // flags, ecc, position, dlc, frame length, id, ext flags, data
    }
    else if (type == 101)
    {
        inner.push_back(static_cast<uint8_t>(channel));
        inner.push_back(m.dlc);
        inner.push_back(m.len);            // valid data bytes
        inner.push_back(0);                // tx count
        AppendLe(inner, id);
        AppendLe(inner, uint32_t{0});     // frame length
        AppendLe(inner, uint32_t{0x1000u | (HasFlag(m, bus_flag::kBrs) ? 0x2000u : 0u)}); // EDL, BRS
        inner.resize(inner.size() + 18);   // bit timings, offsets, bit count
        inner.push_back(HasFlag(m, bus_flag::kTx) ? 1 : 0);
        inner.push_back(0);                // ext data offset
        AppendLe(inner, uint32_t{0});     // crc
        inner.insert(inner.end(), m.data.begin(), m.data.begin() + m.len);
    }
    else if (type == 20)
    {
        AppendLe(inner, channel);
        inner.push_back(0);                // reason
        inner.push_back(HasFlag(m, bus_flag::kLinWakeup) ? 0x02 : 0); // flags bit 1: awake after this event
        AppendLe(inner, uint32_t{0});
    }
    else if (lin)
    {
        AppendLe(inner, channel);
        inner.push_back(static_cast<uint8_t>(m.id));
        inner.push_back(m.len);
        inner.insert(inner.end(), m.data.begin(), m.data.begin() + 8);
        inner.resize(inner.size() + 4);    // fsm id, fsm state, header time, full time
        AppendLe(inner, uint16_t{0});     // crc
        inner.push_back(HasFlag(m, bus_flag::kTx) ? 1 : 0);
        inner.resize(inner.size() + 5);    // reserved
    }
    else
    {
        AppendLe(inner, channel);
        inner.push_back(static_cast<uint8_t>((HasFlag(m, bus_flag::kTx) ? 0x01 : 0) | (HasFlag(m, bus_flag::kRtr) ? 0x80 : 0)));
        inner.push_back(m.dlc);
        AppendLe(inner, id);
        inner.insert(inner.end(), m.data.begin(), m.data.begin() + 8);
    }
    inner.resize(inner.size() + body % 4); // padding, as the readers expect
    return 32 + body + body % 4;
}

template <class Frames>
void WriteBlf(std::ostream& out, const Frames& messages)
{
    const int64_t first = messages.empty() ? NowNs() : messages.front().ts_ns;
    const int64_t start = first - (first % 1'000'000 + 1'000'000) % 1'000'000;
    // First pass: the objects' total size and count, for the file header; then the containers are
    // written as they fill (objects may straddle two containers, as in Vector's files).
    uint64_t total = 0;
    uint32_t count = 0;
    for (const BusMessage& m : messages)
    {
        total += AppendBlfObject(nullptr, m, start);
        ++count;
    }

    constexpr std::size_t kChunk = 128 * 1024;
    std::vector<uint8_t> b;
    AppendRaw(b, "LOGG");
    AppendLe(b, uint32_t{144});               // header size
    b.insert(b.end(), {0, 0, 0, 0, 2, 6, 8, 1}); // application id + version, BLF 2.6.8.1
    const uint64_t containers = (total + kChunk - 1) / kChunk;
    const uint64_t tail = total - (containers == 0 ? 0 : (containers - 1) * kChunk);
    AppendLe(b, static_cast<uint64_t>(144 + containers * 32 + total + tail % 4)); // file size
    AppendLe(b, static_cast<uint64_t>(144 + containers * 32 + total));            // uncompressed size
    AppendLe(b, count);
    AppendLe(b, uint32_t{0});                 // objects read
    AppendSystemtime(b, start);
    AppendSystemtime(b, messages.empty() ? start : messages.back().ts_ns);
    b.resize(144);
    WriteBytes(out, b);

    std::vector<uint8_t> inner;
    const auto container = [&](const uint8_t* bytes, std::size_t n)
    {
        b.clear();
        AppendRaw(b, "LOBJ");
        AppendLe(b, uint16_t{16});            // base header only
        AppendLe(b, uint16_t{1});
        AppendLe(b, static_cast<uint32_t>(32 + n));
        AppendLe(b, uint32_t{10});            // LOG_CONTAINER
        AppendLe(b, uint16_t{0});             // stored
        b.resize(b.size() + 6);
        AppendLe(b, static_cast<uint32_t>(n)); // uncompressed size
        b.resize(b.size() + 4);
        b.insert(b.end(), bytes, bytes + n);
        b.resize(b.size() + n % 4);
        WriteBytes(out, b);
    };
    EncodeParallel<std::vector<uint8_t>>(
        messages, [&](std::vector<uint8_t>& objects, const BusMessage& m, std::size_t) { AppendBlfObject(&objects, m, start); },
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
    std::vector<uint8_t> b;
    AppendLe(b, uint32_t{0xA1B2C3D4});  // magic: microsecond timestamps
    AppendLe(b, uint16_t{2});
    AppendLe(b, uint16_t{4});
    AppendLe(b, int32_t{0});            // thiszone: UTC
    AppendLe(b, uint32_t{0});           // sigfigs
    AppendLe(b, uint32_t{72});          // snaplen: CANFD_MTU
    AppendLe(b, uint32_t{227});         // LINKTYPE_CAN_SOCKETCAN

    WriteBytes(out, b);
    WriteRecords(out, messages, [](std::vector<uint8_t>& r, const BusMessage& m, std::size_t)
    {
        const std::size_t at = r.size();
        r.resize(at + 16); // record header, filled in once the frame's size is known
        AppendSocketcanFrame(r, m);
        const auto size = static_cast<uint32_t>(r.size() - at - 16);
        const int64_t ts_us = m.ts_ns / 1000;
        const uint32_t head[4] = {static_cast<uint32_t>(ts_us / 1000000), static_cast<uint32_t>(ts_us % 1000000), size, size}; // incl_len, orig_len
        for (int k = 0; k < 16; ++k)
        {
            r[at + k] = static_cast<uint8_t>(head[k / 4] >> (8 * (k % 4)));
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

    std::vector<uint8_t> b;
    PcapngAppendSectionHeader(b);
    for (const uint16_t iface : order)
    {
        PcapngAppendInterface(b, iface_name(iface));
    }
    WriteBytes(out, b);
    WriteRecords(out, messages, [&](std::vector<uint8_t>& r, const BusMessage& m, std::size_t) { PcapngAppendPacket(r, m, index.at(m.iface)); });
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

    std::vector<uint8_t>& b = out;
    const std::size_t base = b.size();

    auto zeros = [&b](size_t count) { b.insert(b.end(), count, 0); };
    auto block_header = [&b](std::string_view id, uint64_t length, uint64_t link_count)
    {
        AppendRaw(b, id);
        AppendLe(b, uint32_t{0});  // reserved
        AppendLe(b, length);
        AppendLe(b, link_count);
    };
    auto text_block = [&](std::string_view id, std::string_view text)
    {
        const uint64_t size = MdfTextBlockSize(text);
        block_header(id, size, 0);
        AppendRaw(b, text);
        zeros(static_cast<size_t>(size - 24 - text.size()));  // NUL terminator + padding
    };

    // ===== IDBLOCK (no common header) =====
    AppendRaw(b, unfinalized ? "UnFinMF " : "MDF     ");
    AppendRaw(b, "4.10    ");
    AppendRaw(b, "Kraken  ");  // id_prog: 8 chars, space padded
    zeros(4);                        // id_reserved1
    AppendLe(b, uint16_t{410});     // id_ver
    zeros(30);                       // id_reserved2
    AppendLe(b, uint16_t{unfinalized ? kMdfUnfinFlags : uint16_t{0}}); // id_unfin_flags
    AppendLe(b, uint16_t{0});       // id_custom_unfin_flags

    // ===== HDBLOCK =====
    block_header("##HD", kSzHd, 6);
    AppendLe(b, o_dg);              // hd_dg_first
    AppendLe(b, o_fh);              // hd_fh_first
    AppendLe(b, uint64_t{0});       // hd_ch_first
    AppendLe(b, uint64_t{0});       // hd_at_first
    AppendLe(b, uint64_t{0});       // hd_ev_first
    AppendLe(b, uint64_t{0});       // hd_md_comment
    AppendLe(b, start_time_ns);     // hd_start_time_ns (UTC)
    AppendLe(b, int16_t{0});        // hd_tz_offset_min
    AppendLe(b, int16_t{0});        // hd_dst_offset_min
    AppendLe(b, uint8_t{0});        // hd_time_flags: UTC, offsets not valid
    AppendLe(b, uint8_t{0});        // hd_time_class: local PC reference time
    AppendLe(b, uint8_t{0});        // hd_flags: start angle / distance not valid
    AppendLe(b, uint8_t{0});        // hd_reserved
    AppendLe(b, 0.0);               // hd_start_angle_rad
    AppendLe(b, 0.0);               // hd_start_distance_m

    // ===== FHBLOCK =====
    block_header("##FH", kSzFh, 2);
    AppendLe(b, uint64_t{0});       // fh_fh_next
    AppendLe(b, o_md_fh);           // fh_md_comment
    AppendLe(b, start_time_ns);     // fh_time_ns
    AppendLe(b, int16_t{0});        // fh_tz_offset_min
    AppendLe(b, int16_t{0});        // fh_dst_offset_min
    AppendLe(b, uint8_t{0});        // fh_time_flags
    zeros(3);                        // fh_reserved
    text_block("##MD", fh_comment);

    // ===== DGBLOCK =====
    block_header("##DG", kSzDg, 4);
    AppendLe(b, uint64_t{0});       // dg_dg_next
    AppendLe(b, o_cg);              // dg_cg_first
    AppendLe(b, o_dt);              // dg_data
    AppendLe(b, uint64_t{0});       // dg_md_comment
    AppendLe(b, uint8_t{0});        // dg_rec_id_size: single channel group
    zeros(7);                        // dg_reserved

    // ===== CGBLOCK =====
    block_header("##CG", kSzCg, 6);
    AppendLe(b, uint64_t{0});       // cg_cg_next
    AppendLe(b, channels[0].offset);// cg_cn_first
    AppendLe(b, o_tx_cg);           // cg_tx_acq_name
    AppendLe(b, uint64_t{0});       // cg_si_acq_source
    AppendLe(b, uint64_t{0});       // cg_sr_first
    AppendLe(b, uint64_t{0});       // cg_md_comment
    AppendLe(b, uint64_t{0});       // cg_record_id
    layout.cycle_count_at = b.size() - base;
    AppendLe(b, record_count);      // cg_cycle_count
    AppendLe(b, uint16_t{0});       // cg_flags
    AppendLe(b, uint16_t{0});       // cg_path_separator
    zeros(4);                        // cg_reserved
    AppendLe(b, kMdfRecordSize);   // cg_data_bytes
    AppendLe(b, uint32_t{0});       // cg_inval_bytes
    text_block("##TX", kAcquisitionName);

    // ===== CNBLOCKs =====
    for (size_t i = 0; i < channels.size(); ++i)
    {
        const MdfChannel& ch = channels[i];
        block_header("##CN", kSzCn, 8);
        AppendLe(b, i + 1 < channels.size() ? channels[i + 1].offset : uint64_t{0});  // cn_cn_next
        AppendLe(b, uint64_t{0});   // cn_composition
        AppendLe(b, ch.name_offset);// cn_tx_name
        AppendLe(b, uint64_t{0});   // cn_si_source
        AppendLe(b, uint64_t{0});   // cn_cc_conversion
        AppendLe(b, uint64_t{0});   // cn_data
        AppendLe(b, ch.unit_offset);// cn_md_unit
        AppendLe(b, uint64_t{0});   // cn_md_comment
        AppendLe(b, ch.type);
        AppendLe(b, ch.sync_type);
        AppendLe(b, ch.data_type);
        AppendLe(b, uint8_t{0});    // cn_bit_offset
        AppendLe(b, ch.byte_offset);
        AppendLe(b, ch.bit_count);
        AppendLe(b, uint32_t{0});   // cn_flags: ranges and limits not valid
        AppendLe(b, uint32_t{0});   // cn_inval_bit_pos
        AppendLe(b, uint8_t{0});    // cn_precision
        AppendLe(b, uint8_t{0});    // cn_reserved
        AppendLe(b, uint16_t{0});   // cn_attachment_count
        for (int k = 0; k < 6; ++k)
        {
            AppendLe(b, 0.0);       // value range, limit, extended limit
        }
        text_block("##TX", ch.name);
        if (!ch.unit.empty())
        {
            text_block("##TX", ch.unit);
        }
    }

    // ===== DTBLOCK =====
    layout.dt_length_at = b.size() - base + 8;
    block_header("##DT", 24 + (unfinalized ? 0 : record_count * kMdfRecordSize), 0);
    return layout;
}

void AppendMdfRecord(std::vector<uint8_t>& r, const BusMessage& m, int64_t start_ns)
{
    const uint8_t len = std::min<uint8_t>(m.len, 64);
    // canid_t as in <linux/can.h>: standard and extended frames with the same
    // number stay distinct, error frames keep their error class.
    // Microsecond resolution, as the trace timestamps always had.
    AppendLe(r, static_cast<double>(m.ts_ns / 1000 - start_ns / 1000) / 1e6);
    AppendLe(r, socket_can::FrameId(m));
    AppendLe(r, len);
    AppendLe(r, uint8_t{HasFlag(m, bus_flag::kTx) ? uint8_t{1} : uint8_t{0}});
    r.insert(r.end(), m.data.begin(), m.data.begin() + len);
    r.resize(r.size() + 64 - len);
}

bool MdfFinalize(std::ostream& out, const MdfLayout& layout, uint64_t record_count)
{
    std::vector<uint8_t> b;
    const auto patch = [&](uint64_t at, auto value)
    {
        b.clear();
        AppendLe(b, value);
        out.seekp(static_cast<std::streamoff>(at));
        WriteBytes(out, b);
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
            WriteFrames(out, format, recs | std::views::transform([&](const FrameCacheRec& r)
            {
                if (++mine == 0x10000)
                {
                    mine = 0;
                    batch();
                }
                return FrameCacheDecode(r, overflow);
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
