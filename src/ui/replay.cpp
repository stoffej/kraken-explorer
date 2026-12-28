#include "ui/replay.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <future>
#include <iterator>
#include <mutex>
#include <optional>
#include <ranges>

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>
#include <zlib.h>

#include "app.h"
#include "core/local_time.h"
#include "core/platform.h"
#include "core/text.h"
#include "core/trace_line_format.h"
#include "ui/depth_gauge.h"
#include "ui/frame_cache.h"
#include "ui/icons.h"
#include "ui/theme.h"
#include "ui/status_bar.h"
#include "ui/vim_nav.h"

namespace
{

// ---------------------------------------------------------------- parsing helpers

// "12.345678" -> ns, exact for up to 9 fractional digits.
bool ParseSecondsNs(std::string_view text, int64_t& result_ns)
{
    const auto dot = text.find('.');
    int64_t sec = 0;
    if (!ParseNumber(text.substr(0, dot), sec))
    {
        return false;
    }
    int64_t frac = 0;
    if (dot != std::string_view::npos)
    {
        std::string_view fraction_digits = text.substr(dot + 1, 9);
        if (!fraction_digits.empty() && !ParseNumber(fraction_digits, frac))
        {
            return false;
        }
        for (std::size_t i = fraction_digits.size(); i < 9; ++i)
        {
            frac *= 10;
        }
    }
    result_ns = sec * 1000000000 + frac;
    return true;
}

// The parts live until the next call on this thread: one vector reused instead of one per line
// (the allocation was the parsers' biggest cost under perf).
const std::vector<std::string_view>& SplitWs(std::string_view line)
{
    thread_local std::vector<std::string_view> parts;
    parts.clear();
    std::size_t i = 0;
    while (i < line.size())
    {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r'))
        {
            ++i;
        }
        const std::size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r')
        {
            ++i;
        }
        if (i > start)
        {
            parts.push_back(line.substr(start, i - start));
        }
    }
    return parts;
}

// No std::string per frame: a view is compared, and the channel of the previous frame is tried
// first (nearly every line has it). The name is only copied when it is new.
uint16_t ChannelIndex(ReplayFile& replay_file, std::string_view name)
{
    if (replay_file.last_channel < replay_file.channels.size() && replay_file.channels[replay_file.last_channel] == name)
    {
        return static_cast<uint16_t>(replay_file.last_channel);
    }
    const auto it = std::ranges::find(replay_file.channels, name);
    if (it != replay_file.channels.end())
    {
        replay_file.last_channel = static_cast<std::size_t>(it - replay_file.channels.begin());
        return static_cast<uint16_t>(replay_file.last_channel);
    }
    replay_file.channels.emplace_back(name);
    replay_file.last_channel = replay_file.channels.size() - 1;
    return static_cast<uint16_t>(replay_file.last_channel);
}

// "CH <n>" without a std::string allocation per frame.
uint16_t NumberedChannel(ReplayFile& replay_file, unsigned number)
{
    char buf[16];
    const int len = std::snprintf(buf, sizeof buf, "CH %u", number);
    return ChannelIndex(replay_file, std::string_view(buf, static_cast<std::size_t>(len)));
}

bool ParseHexBytes(std::string_view hex, BusMessage& message)
{
    if (hex.size() % 2 != 0 || hex.size() / 2 > kBusMaxDataBytes)
    {
        return false;
    }
    const auto nibble = [](char digit) -> int
    {
        return digit >= '0' && digit <= '9' ? digit - '0' : digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : digit >= 'A' && digit <= 'F' ? digit - 'A' + 10 : -1;
    };
    for (std::size_t i = 0; i < hex.size() / 2; ++i)
    {
        const int high = nibble(hex[i * 2]);
        const int low = nibble(hex[i * 2 + 1]);
        if (high < 0 || low < 0)
        {
            return false;
        }
        message.data[i] = static_cast<uint8_t>(high << 4 | low);
    }
    SetLength(message, static_cast<int>(hex.size() / 2));
    return true;
}

// Every 4096 calls: false on a stop request (the frame cache build publishes the progress itself).
bool ParseTick(const ReplayParseProgress& replay_parse_progress, std::size_t& ticks)
{
    return ++ticks % 4096 != 0 || !replay_parse_progress.stop.stop_requested();
}

template <class F>
void ForEachLine(std::string_view data, const ReplayParseProgress& replay_parse_progress, F&& f)
{
    const std::size_t total = data.size();
    std::size_t ticks = 0;
    while (!data.empty() && ParseTick(replay_parse_progress, ticks))
    {
        const auto newline = data.find('\n');
        f(data.substr(0, newline));
        data = newline == std::string_view::npos ? std::string_view{} : data.substr(newline + 1);
    }
}

// "(ts) iface ID#DATA", "ID##<flags>DATA" (FD), "ID#R[len]" (RTR); error flag in the id.
// "(sec.frac) iface id#payload", scanned in place: splitting every line into fields was a fifth of
// the parse (perf), and candump is the format the big logs come in.
void ParseCandump(std::string_view data, ReplayFile& replay_file, const ReplayParseProgress& replay_parse_progress)
{
    const auto is_space = [](char character) { return character == ' ' || character == '\t' || character == '\r'; };
    ForEachLine(data, replay_parse_progress, [&](std::string_view line)
    {
        const auto close = line.find(')');
        if (line.size() < 5 || line.front() != '(' || close == std::string_view::npos)
        {
            return;
        }
        BusMessage message;
        if (!ParseSecondsNs(line.substr(1, close - 1), message.ts_ns))
        {
            return;
        }
        std::size_t i = close + 1;
        while (i < line.size() && is_space(line[i]))
        {
            ++i;
        }
        std::size_t end = i;
        while (end < line.size() && !is_space(line[end]))
        {
            ++end;
        }
        const std::string_view iface = line.substr(i, end - i);
        for (i = end; i < line.size() && is_space(line[i]); ++i)
        {
        }
        for (end = i; end < line.size() && !is_space(line[end]); ++end)
        {
        }
        const std::string_view frame = line.substr(i, end - i);
        if (iface.empty() || frame.empty())
        {
            return;
        }
        const auto hash = frame.find('#');
        uint32_t raw = 0;
        if (hash == std::string_view::npos || !ParseNumber(frame.substr(0, hash), raw, 16))
        {
            return;
        }
        std::string_view payload = frame.substr(hash + 1);
        if ((raw & 0x20000000u) != 0) // CAN_ERR_FLAG
        {
            message.errors = bus_error::kGeneric;
            message.id = raw & kCanIdMaskExtended;
        }
        else
        {
            message.id = raw & kCanIdMaskExtended;
            if (hash == 8 || message.id > kCanIdMaskStandard)
            {
                message.flags |= bus_flag::kExtended;
            }
            if (!payload.empty() && payload.front() == '#')
            {
                uint8_t fd_flags = 0;
                if (payload.size() < 2 || !ParseNumber(payload.substr(1, 1), fd_flags, 16))
                {
                    return;
                }
                message.flags |= bus_flag::kFd | ((fd_flags & 1) != 0 ? bus_flag::kBrs : 0);
                if (!ParseHexBytes(payload.substr(2), message))
                {
                    return;
                }
            }
            else if (!payload.empty() && (payload.front() == 'R' || payload.front() == 'r'))
            {
                int len = 0;
                if (payload.size() > 1 && !ParseNumber(payload.substr(1), len))
                {
                    return;
                }
                message.flags |= bus_flag::kRtr;
                SetLength(message, std::min(len, 8));
            }
            else if (!ParseHexBytes(payload, message) || message.len > 8)
            {
                return;
            }
        }
        message.iface = ChannelIndex(replay_file, iface);
        replay_file.frames.push_back(message);
    });
}

// Vector ASC events: classic, CANFD, LIN and ErrorFrame lines; everything else is skipped.
// ASC "date Tue Nov 14 10:13:20.000 pm 2023" (Qt / our writer) or "date Tue Nov 14 22:13:20 2023"
// (24 h) in local time -> ns since the epoch; 0 when the line does not parse. Frame times count from it.
int64_t AscDateNs(std::string_view header)
{
    const auto date_start = header.find("date ");
    if (date_start == std::string_view::npos)
    {
        return 0;
    }
    const auto& fields = SplitWs(header.substr(date_start + 5, header.find('\n', date_start) - date_start - 5));
    static constexpr std::string_view kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const auto month = fields.size() >= 5 ? std::ranges::find_if(kMonths, [&](std::string_view name) { return Iequals(name, fields[1].substr(0, 3)); })
                                     : std::end(kMonths);
    unsigned day = 0, hour = 0, min = 0;
    int year = 0;
    int64_t sec_ns = 0;
    const std::string_view clock = fields.size() >= 5 ? fields[3] : std::string_view{};
    const auto first_colon = clock.find(':');
    const auto last_colon = clock.rfind(':');
    if (month == std::end(kMonths) || !ParseNumber(fields[2], day) || first_colon == std::string_view::npos || last_colon == first_colon
        || !ParseNumber(clock.substr(0, first_colon), hour) || !ParseNumber(clock.substr(first_colon + 1, last_colon - first_colon - 1), min)
        || !ParseSecondsNs(clock.substr(last_colon + 1), sec_ns) || !ParseNumber(fields.back(), year))
    {
        return 0;
    }
    if (fields.size() >= 6 && (Iequals(fields[4], "pm") || Iequals(fields[4], "am")))
    {
        hour = hour % 12 + (Iequals(fields[4], "pm") ? 12 : 0);
    }
    using namespace std::chrono;
    const local_time<nanoseconds> local = local_days{year_month_day{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month - std::begin(kMonths)) + 1},
                                                                    std::chrono::day{day}}}
                                          + hours{hour} + minutes{min} + nanoseconds{sec_ns};
    return ToSysTime(local).time_since_epoch().count();
}

void ParseAsc(std::string_view header, std::string_view data, ReplayFile& replay_file, const ReplayParseProgress& replay_parse_progress)
{
    const int64_t base = AscDateNs(header);
    ForEachLine(data, replay_parse_progress, [&](std::string_view line)
    {
        const auto& parts = SplitWs(line);
        BusMessage message;
        if (parts.size() < 3 || !ParseSecondsNs(parts[0], message.ts_ns))
        {
            return;
        }
        std::string_view channel = parts[1];
        if (Iequals(parts[2], "ErrorFrame"))
        {
            message.errors = bus_error::kGeneric;
        }
        else if (Iequals(parts[1], "CANFD"))
        {
            const int64_t timestamp_ns = message.ts_ns;
            if (!ParseAscCanfdLine(parts, message))
            {
                return;
            }
            message.ts_ns = timestamp_ns;
            channel = parts[2];
        }
        else if (Iequals(parts[2], "LIN") && parts.size() >= 6)
        {
            // <t> <ch> LIN <id> <Rx|Tx> d <len> <bytes...> checksum = ..., or LIN_<error>
            message.type = BusType::kLin;
            if (!ParseNumber(parts[3], message.id, 16))
            {
                return;
            }
            message.id &= 0x3F;
            message.flags |= Iequals(parts[4], "Tx") ? bus_flag::kTx : 0;
            if (parts[5].starts_with("LIN_"))
            {
                message.errors = bus_error::kLinChecksumError;
            }
            else
            {
                int len = 0;
                if (!Iequals(parts[5], "d") || parts.size() < 7 || !ParseNumber(parts[6], len) || len > 8)
                {
                    return;
                }
                SetLength(message, len);
                for (int i = 0; i < len && 7 + i < static_cast<int>(parts.size()); ++i)
                {
                    if (!ParseNumber(parts[7 + i], message.data[i], 16))
                    {
                        break; // "checksum"
                    }
                }
            }
        }
        else
        {
            // <t> <ch> <id>[x] <Rx|Tx> <d|r> <dlc> <bytes...>
            if (parts.size() < 6)
            {
                return;
            }
            std::string_view id = parts[2];
            if (id.ends_with('x') || id.ends_with('X'))
            {
                id.remove_suffix(1);
                message.flags |= bus_flag::kExtended;
            }
            int len = 0;
            if (!ParseNumber(id, message.id, 16) || !ParseNumber(parts[5], len) || len > 8)
            {
                return;
            }
            message.flags |= Iequals(parts[3], "Tx") ? bus_flag::kTx : 0;
            message.flags |= Iequals(parts[4], "r") ? bus_flag::kRtr : 0;
            SetLength(message, len);
            if (!HasFlag(message, bus_flag::kRtr))
            {
                for (int i = 0; i < len; ++i)
                {
                    if (6 + i >= static_cast<int>(parts.size()) || !ParseNumber(parts[6 + i], message.data[i], 16))
                    {
                        return;
                    }
                }
            }
        }
        thread_local std::string name; // "CH <n>" without an allocation per line
        name.assign("CH ").append(channel);
        message.iface = ChannelIndex(replay_file, name);
        replay_file.frames.push_back(message);
    });
    if (base != 0)
    {
        for (BusMessage& message : replay_file.frames)
        {
            message.ts_ns += base;
        }
    }
}

// PEAK PCAN trace: ";" header / comment lines, then one frame per line (see ParseTrcLine).
void ParseTrc(std::string_view data, ReplayFile& replay_file, const ReplayParseProgress& replay_parse_progress)
{
    TrcLayout layout;
    ForEachLine(data, replay_parse_progress, [&](std::string_view line)
    {
        if (line.starts_with(';'))
        {
            ParseTrcHeaderLine(line, layout);
            return;
        }
        BusMessage message;
        if (ParseTrcLine(SplitWs(line), layout, message))
        {
            message.iface = NumberedChannel(replay_file, message.iface);
            replay_file.frames.push_back(message);
        }
    });
}

// Bounds-checked little/big-endian reads from the file bytes.
struct Bytes
{
    std::string_view d;
    bool swap = false;

    [[nodiscard]] bool Has(std::size_t off, std::size_t length) const { return off <= d.size() && length <= d.size() - off; }
    [[nodiscard]] uint32_t U32(std::size_t off) const
    {
        const auto* raw = reinterpret_cast<const uint8_t*>(d.data() + off);
        return swap ? (uint32_t{raw[0]} << 24 | uint32_t{raw[1]} << 16 | uint32_t{raw[2]} << 8 | raw[3])
                    : (uint32_t{raw[3]} << 24 | uint32_t{raw[2]} << 16 | uint32_t{raw[1]} << 8 | raw[0]);
    }
    [[nodiscard]] uint16_t U16(std::size_t off) const
    {
        const auto* raw = reinterpret_cast<const uint8_t*>(d.data() + off);
        return static_cast<uint16_t>(swap ? (raw[0] << 8 | raw[1]) : (raw[1] << 8 | raw[0]));
    }
};

constexpr uint32_t kLinktypeSocketcan = 227;

// struct can_frame / canfd_frame; can_id in network byte order (LINKTYPE_CAN_SOCKETCAN).
bool ParseSocketcan(std::string_view pkt, BusMessage& message)
{
    if (pkt.size() < 8)
    {
        return false;
    }
    const auto* raw = reinterpret_cast<const uint8_t*>(pkt.data());
    const uint32_t can_id = uint32_t{raw[0]} << 24 | uint32_t{raw[1]} << 16 | uint32_t{raw[2]} << 8 | raw[3];
    const bool can_fd = pkt.size() == 72;
    message.id = can_id & kCanIdMaskExtended;
    message.flags |= (can_id & 0x80000000u) != 0 ? bus_flag::kExtended : 0;
    if ((can_id & 0x20000000u) != 0)
    {
        message.errors = bus_error::kGeneric;
        return true;
    }
    message.flags |= (can_id & 0x40000000u) != 0 ? bus_flag::kRtr : 0;
    if (can_fd)
    {
        message.flags |= bus_flag::kFd | ((raw[5] & 1) != 0 ? bus_flag::kBrs : 0);
    }
    const int len = std::min<int>(raw[4], can_fd ? 64 : 8);
    if (len > static_cast<int>(pkt.size()) - 8)
    {
        return false;
    }
    SetLength(message, len);
    if (!HasFlag(message, bus_flag::kRtr))
    {
        std::memcpy(message.data.data(), raw + 8, static_cast<std::size_t>(len));
    }
    return true;
}

// header: the 24-byte global header; data: the records after it (a whole file's, or one block of them).
void ParsePcap(std::string_view header, std::string_view data, ReplayFile& replay_file, const ReplayParseProgress& replay_parse_progress)
{
    Bytes hdr{header};
    if (!hdr.Has(0, 24))
    {
        return;
    }
    const uint32_t magic = hdr.U32(0);
    bool nano = false;
    if (magic == 0xA1B2C3D4 || magic == 0xA1B23C4D)
    {
        nano = magic == 0xA1B23C4D;
    }
    else if (magic == 0xD4C3B2A1 || magic == 0x4D3CB2A1)
    {
        hdr.swap = true;
        nano = magic == 0x4D3CB2A1;
    }
    else
    {
        return;
    }
    if (hdr.U32(20) != kLinktypeSocketcan)
    {
        return;
    }
    const Bytes bytes{data, hdr.swap};
    const uint16_t channel = ChannelIndex(replay_file, "pcap0");
    std::size_t ticks = 0;
    for (std::size_t off = 0; bytes.Has(off, 16) && ParseTick(replay_parse_progress, ticks);)
    {
        const uint32_t incl = bytes.U32(off + 8);
        if (!bytes.Has(off + 16, incl))
        {
            break;
        }
        BusMessage message;
        message.ts_ns = int64_t{bytes.U32(off)} * 1000000000 + int64_t{bytes.U32(off + 4)} * (nano ? 1 : 1000);
        if (ParseSocketcan(data.substr(off + 16, incl), message))
        {
            message.iface = channel;
            replay_file.frames.push_back(message);
        }
        off += 16 + incl;
    }
}

// Windows SYSTEMTIME (year, month, day of week, day, hour, minute, second, ms) as UTC ns.
int64_t BlfSystemtimeNs(const Bytes& bytes, std::size_t off)
{
    using namespace std::chrono;
    const auto day = year{bytes.U16(off)} / month{bytes.U16(off + 2)} / std::chrono::day{bytes.U16(off + 6)};
    if (!day.ok())
    {
        return 0;
    }
    const auto utc_time = sys_days{day} + hours{bytes.U16(off + 8)} + minutes{bytes.U16(off + 10)} + seconds{bytes.U16(off + 12)}
                   + milliseconds{bytes.U16(off + 14)};
    return duration_cast<nanoseconds>(utc_time.time_since_epoch()).count();
}

// One BLF object (from its "LOBJ"): CAN, CAN FD and CAN error frames, LIN frames, checksum
// errors and sleep/wake events (layouts as in Vector's binlog.h), everything else skipped.
// ponytail: LIN_RCV_ERROR / LIN_SND_ERROR (slave did not respond) are skipped, add them if
// a capture with them shows up.
void BlfObject(std::string_view obj, int64_t start_ns, ReplayFile& replay_file)
{
    const Bytes bytes{obj};
    const uint16_t header_size = bytes.U16(4);
    const uint32_t type = bytes.U32(12);
    if (!bytes.Has(0, 32) || !bytes.Has(0, header_size))
    {
        return;
    }
    // Header v1 and v2 both keep flags at 16 and the timestamp at 24; flag 1 = 10 us units, else ns.
    const uint64_t raw_timestamp = uint64_t{bytes.U32(24)} | uint64_t{bytes.U32(28)} << 32;
    const Bytes body{obj.substr(header_size)};
    BusMessage message;
    message.ts_ns = start_ns + static_cast<int64_t>(raw_timestamp * (bytes.U32(16) == 1 ? 10000 : 1));
    uint16_t channel = 0;
    std::size_t data_off = 0;
    int len = 0;
    switch (type)
    {
        case 1:  // CAN_MESSAGE
        case 86: // CAN_MESSAGE2
        {
            if (!body.Has(0, 16))
            {
                return;
            }
            channel = body.U16(0);
            const uint8_t flags = static_cast<uint8_t>(body.d[2]);
            message.flags |= (flags & 0x01) != 0 ? bus_flag::kTx : 0;
            message.flags |= (flags & 0x80) != 0 ? bus_flag::kRtr : 0;
            len = std::min(static_cast<uint8_t>(body.d[3]) & 0x0F, 8);
            message.id = body.U32(4);
            data_off = 8;
            break;
        }
        case 100: // CAN_FD_MESSAGE
        {
            if (!body.Has(0, 84))
            {
                return;
            }
            channel = body.U16(0);
            const uint8_t flags = static_cast<uint8_t>(body.d[2]);
            const uint8_t fd_flags = static_cast<uint8_t>(body.d[13]);
            message.flags |= (flags & 0x01) != 0 ? bus_flag::kTx : 0;
            message.flags |= (flags & 0x80) != 0 ? bus_flag::kRtr : 0;
            message.flags |= (fd_flags & 0x01) != 0 ? bus_flag::kFd : 0;
            message.flags |= (fd_flags & 0x02) != 0 ? bus_flag::kBrs : 0;
            len = std::min<int>(static_cast<uint8_t>(body.d[14]), 64);
            message.id = body.U32(4);
            data_off = 20;
            break;
        }
        case 101: // CAN_FD_MESSAGE_64
        {
            if (!body.Has(0, 40))
            {
                return;
            }
            channel = static_cast<uint8_t>(body.d[0]);
            const uint32_t flags = body.U32(12);
            message.flags |= body.d[34] == 1 ? bus_flag::kTx : 0;
            message.flags |= (flags & 0x0010) != 0 ? bus_flag::kRtr : 0;
            message.flags |= (flags & 0x1000) != 0 ? bus_flag::kFd : 0;
            message.flags |= (flags & 0x2000) != 0 ? bus_flag::kBrs : 0;
            len = std::min<int>(static_cast<uint8_t>(body.d[2]), 64);
            message.id = body.U32(4);
            data_off = 40;
            break;
        }
        case 2:  // CAN_ERROR
        case 73: // CAN_ERROR_EXT
            if (!body.Has(0, 2))
            {
                return;
            }
            channel = body.U16(0);
            message.errors = bus_error::kGeneric;
            break;
        case 11: // LIN_MESSAGE
        case 12: // LIN_CRC_ERROR, same layout: channel, id, dlc, data[8], fsm id/state, header/full time, crc, dir
        {
            if (!body.Has(0, 20))
            {
                return;
            }
            message.type = BusType::kLin;
            channel = body.U16(0);
            message.id = static_cast<uint8_t>(body.d[2]);
            len = std::min<int>(static_cast<uint8_t>(body.d[3]), 8);
            message.flags |= body.d[18] == 1 ? bus_flag::kTx : 0;
            message.errors = type == 12 ? bus_error::kLinChecksumError : 0;
            data_off = 4;
            break;
        }
        case 57: // LIN_MESSAGE2
        case 60: // LIN_CRC_ERROR2: LinDatabyteTimestampEvent (bus event with channel at 12, synch field,
                 // descriptor with id/dlc at 37/38, nine databyte timestamps), then data[8], crc, dir
        {
            if (!body.Has(0, 123))
            {
                return;
            }
            message.type = BusType::kLin;
            channel = body.U16(12);
            message.id = static_cast<uint8_t>(body.d[37]);
            len = std::min<int>(static_cast<uint8_t>(body.d[38]), 8);
            message.flags |= body.d[122] == 1 ? bus_flag::kTx : 0;
            message.errors = type == 60 ? bus_error::kLinChecksumError : 0;
            data_off = 112;
            break;
        }
        case 20: // LIN_SLEEP: channel, reason, flags (bit 1: the bus is awake after this event)
            if (!body.Has(0, 4))
            {
                return;
            }
            message.type = BusType::kLin;
            channel = body.U16(0);
            message.flags |= (body.d[3] & 0x02) != 0 ? bus_flag::kLinWakeup : bus_flag::kLinSleep;
            break;
        default:
            return;
    }
    if (message.type == BusType::kLin)
    {
        message.id &= 0x3F; // the id byte carries the parity bits
    }
    else
    {
        message.flags |= (message.id & 0x80000000u) != 0 ? bus_flag::kExtended : 0;
        message.id &= kCanIdMaskExtended;
    }
    if (!HasFlag(message, bus_flag::kRtr) && len > 0)
    {
        if (!body.Has(data_off, static_cast<std::size_t>(len)))
        {
            return;
        }
        std::memcpy(message.data.data(), body.d.data() + data_off, static_cast<std::size_t>(len));
    }
    SetLength(message, len); // a LIN checksum error keeps the bytes it was received with, like the drivers
    message.iface = NumberedChannel(replay_file, channel);
    replay_file.frames.push_back(message);
}

// The whole objects at the front of s; returns the bytes used (an object cut by the end of a
// container waits for the next one).
std::size_t BlfObjects(std::string_view stream, int64_t start_ns, ReplayFile& replay_file)
{
    std::size_t pos = 0;
    for (;;)
    {
        pos = stream.find("LOBJ", pos);
        if (pos == std::string_view::npos || stream.size() - pos < 16)
        {
            return pos == std::string_view::npos ? stream.size() : pos;
        }
        const uint32_t size = Bytes{stream}.U32(pos + 8);
        if (size < 16)
        {
            pos += 4;
            continue;
        }
        if (stream.size() - pos < size)
        {
            return pos;
        }
        BlfObject(stream.substr(pos, size), start_ns, replay_file);
        pos += size;
    }
}

// Vector BLF: "LOGG" header, then LOBJ objects; LOG_CONTAINER (type 10) objects carry a stream of
// more objects, stored (method 0) or zlib-compressed (2), which may continue in the next container.
// header: the "LOGG" header; data: the top-level objects after it (a whole file's, or one block
// of them: a cut between top-level objects keeps every container, and so its stream, whole).
void ParseBlf(std::string_view header, std::string_view data, ReplayFile& replay_file, const ReplayParseProgress& replay_parse_progress)
{
    const Bytes hdr{header};
    if (!hdr.Has(0, 72) || !header.starts_with("LOGG"))
    {
        return;
    }
    const int64_t start_ns = BlfSystemtimeNs(hdr, 40);
    const Bytes bytes{data};
    std::string pending; // container bytes not parsed yet
    std::string unpacked;
    bool head_seen = false; // the stream's first "LOBJ" found: what came before it is blf_head
    std::size_t ticks = 0;
    for (std::size_t off = 0; bytes.Has(off, 16) && ParseTick(replay_parse_progress, ticks);)
    {
        if (data.substr(off, 4) != "LOBJ")
        {
            const auto next = data.find("LOBJ", off + 1);
            if (next == std::string_view::npos)
            {
                break;
            }
            off = next;
            continue;
        }
        const uint32_t size = bytes.U32(off + 8);
        if (size < 16 || !bytes.Has(off, size))
        {
            break;
        }
        const std::string_view obj = data.substr(off, size);
        if (bytes.U32(off + 12) == 10 && size >= 32) // LOG_CONTAINER
        {
            const uint16_t method = bytes.U16(off + 16);
            const std::string_view payload = obj.substr(32);
            if (method == 0)
            {
                pending.append(payload);
            }
            else if (method == 2)
            {
                uLongf out_size = bytes.U32(off + 24);
                unpacked.resize(out_size);
                if (uncompress(reinterpret_cast<Bytef*>(unpacked.data()), &out_size,
                               reinterpret_cast<const Bytef*>(payload.data()), static_cast<uLong>(payload.size())) == Z_OK)
                {
                    pending.append(unpacked.data(), out_size);
                }
            }
            if (!head_seen)
            {
                // A block cut between containers starts inside the object the previous block's
                // stream ended with: its tail here, its head in blf_tail there (the frame cache
                // build parses the two together).
                const auto first = pending.find("LOBJ");
                head_seen = first != std::string::npos;
                if (head_seen)
                {
                    replay_file.blf_head.assign(pending, 0, first);
                }
            }
            if (head_seen)
            {
                pending.erase(0, BlfObjects(pending, start_ns, replay_file));
            }
        }
        else
        {
            BlfObjects(obj, start_ns, replay_file);
        }
        off += size + size % 4;
    }
    replay_file.blf_tail = std::move(pending);
}

// --- ASAM MDF4 ---------------------------------------------------------------------------

// One MDF4 block: "##XX" id, length, links, then its data section.
struct MdfBlock
{
    std::string_view id;
    std::vector<uint64_t> links;
    Bytes data{};
};

std::optional<MdfBlock> ReadMdfBlock(const Bytes& bytes, uint64_t off)
{
    if (off == 0 || !bytes.Has(off, 24) || bytes.d.substr(off, 2) != "##")
    {
        return std::nullopt;
    }
    const uint64_t length = bytes.U32(off + 8) | uint64_t{bytes.U32(off + 12)} << 32;
    const uint64_t count = bytes.U32(off + 16) | uint64_t{bytes.U32(off + 20)} << 32;
    if (length < 24 + count * 8 || !bytes.Has(off, length))
    {
        return std::nullopt;
    }
    MdfBlock blk{.id = bytes.d.substr(off + 2, 2)};
    for (uint64_t i = 0; i < count; ++i)
    {
        const std::size_t link_offset = off + 24 + i * 8;
        blk.links.push_back(bytes.U32(link_offset) | uint64_t{bytes.U32(link_offset + 4)} << 32);
    }
    blk.data = Bytes{bytes.d.substr(off + 24 + count * 8, length - 24 - count * 8)};
    return blk;
}

uint64_t MdfLink(const MdfBlock& blk, std::size_t i) { return i < blk.links.size() ? blk.links[i] : 0; }

uint64_t MdfU64(const Bytes& b, std::size_t off) { return b.Has(off, 8) ? b.U32(off) | uint64_t{b.U32(off + 4)} << 32 : 0; }

std::string MdfText(const Bytes& bytes, uint64_t off)
{
    const auto blk = ReadMdfBlock(bytes, off);
    return blk ? std::string(blk->data.d.substr(0, blk->data.d.find('\0'))) : std::string();
}

// The records of a data group (or the signal data of a VLSD channel): DT/SD, DZ (deflate,
// optionally transposed), DL lists and HL headers, concatenated. open_dt: the file is unfinalized
// with a stale last-DT length (CANedge writes "##DT" of length 24, then records up to EOF).
// ponytail: the whole group in RAM, stream DL entries if huge MF4 files show up.
void MdfData(const Bytes& bytes, uint64_t off, std::string& out, bool open_dt = false, int depth = 0)
{
    for (int guard = 0; off != 0 && depth < 8 && guard < 1'000'000; ++guard)
    {
        const auto blk = ReadMdfBlock(bytes, off);
        if (!blk)
        {
            return;
        }
        if (blk->id == "DT" || blk->id == "DV" || blk->id == "SD")
        {
            // The DT still being written is the one no block follows (blocks start 8-byte aligned).
            const std::size_t end = blk->data.d.data() + blk->data.d.size() - bytes.d.data();
            const std::size_t next = (end + 7) & ~std::size_t{7};
            if (open_dt && blk->id == "DT" && end < bytes.d.size() && !(bytes.Has(next, 2) && bytes.d.substr(next, 2) == "##"))
            {
                out.append(bytes.d.substr(end - blk->data.d.size()));
                return;
            }
            out.append(blk->data.d);
            return;
        }
        if (blk->id == "DZ" && blk->data.Has(0, 24))
        {
            const uint8_t zip = static_cast<uint8_t>(blk->data.d[2]);
            const uint32_t columns = blk->data.U32(4);
            uLongf size = MdfU64(blk->data, 8);
            const std::string_view packed = blk->data.d.substr(24);
            std::string raw(size, '\0');
            if (uncompress(reinterpret_cast<Bytef*>(raw.data()), &size, reinterpret_cast<const Bytef*>(packed.data()),
                           static_cast<uLong>(packed.size())) != Z_OK)
            {
                return;
            }
            raw.resize(size);
            if (zip == 1 && columns > 0) // transposed: rows were stored column by column
            {
                const std::size_t rows = raw.size() / columns;
                std::string transposed(raw);
                for (std::size_t r = 0; r < rows; ++r)
                {
                    for (std::size_t c = 0; c < columns; ++c)
                    {
                        transposed[r * columns + c] = raw[c * rows + r];
                    }
                }
                raw = std::move(transposed);
            }
            out.append(raw);
            return;
        }
        if (blk->id == "HL")
        {
            off = MdfLink(*blk, 0);
            continue;
        }
        if (blk->id == "DL")
        {
            for (std::size_t i = 1; i < blk->links.size(); ++i)
            {
                MdfData(bytes, blk->links[i], out, open_dt, depth + 1);
            }
            off = MdfLink(*blk, 0);
            continue;
        }
        return;
    }
}

// A fixed-length channel of a record: byte/bit position and size.
struct MdfField
{
    bool present = false;
    uint32_t byte = 0;
    uint8_t bit = 0;
    uint32_t bits = 0;
    uint8_t type = 0; // cn_data_type: 0 = UINT LE, 4 = REAL LE, 10 = bytes
};

uint64_t MdfUint(std::string_view rec, const MdfField& mdf_field)
{
    uint64_t value = 0;
    const std::size_t byte_count = std::min<std::size_t>((mdf_field.bit + mdf_field.bits + 7) / 8, 8);
    if (!mdf_field.present || mdf_field.byte + byte_count > rec.size())
    {
        return 0;
    }
    for (std::size_t i = 0; i < byte_count; ++i)
    {
        value |= uint64_t{static_cast<uint8_t>(rec[mdf_field.byte + i])} << (8 * i);
    }
    value >>= mdf_field.bit;
    return mdf_field.bits >= 64 ? value : value & ((uint64_t{1} << mdf_field.bits) - 1);
}

double MdfTime(std::string_view rec, const MdfField& mdf_field)
{
    if (!mdf_field.present || mdf_field.byte + mdf_field.bits / 8 > rec.size())
    {
        return 0.0;
    }
    if (mdf_field.type == 4 || mdf_field.type == 5)
    {
        if (mdf_field.bits == 32)
        {
            float value;
            std::memcpy(&value, rec.data() + mdf_field.byte, 4);
            return value;
        }
        double value;
        std::memcpy(&value, rec.data() + mdf_field.byte, 8);
        return value;
    }
    return static_cast<double>(MdfUint(rec, mdf_field));
}

// The frame channels of one channel group: the ASAM bus logging layout (CAN_DataFrame.ID, ...;
// also CAN_ErrorFrame / CAN_RemoteFrame groups, and LIN_Frame / LIN_ChecksumError), or Kraken
// Explorer's own export (CAN_ID as a SocketCAN canid_t, DLC = length, Dir, DataBytes).
struct MdfCanGroup
{
    uint64_t record_id = 0;
    uint32_t size = 0; // data + invalidation bytes
    bool vlsd = false;
    bool error = false;
    bool remote = false;
    bool canid_t = false; // our export
    bool lin = false;
    bool lin_error = false;
    bool data_vlsd = false; // DataBytes is a VLSD channel: the record holds an offset into sd
    std::string sd;         // its signal data, u32 length + bytes per sample
    uint64_t cg_off = 0;    // this group's CG block
    uint64_t data_cg = 0;   // DataBytes' samples are the records of this VLSD channel group (CANedge)
    MdfField time, channel, id, ide, dlc, length, data, dir, edl, brs;
    double time_offset = 0.0, time_factor = 1.0; // linear conversion of time (CANedge: ns, factor 1e-9)
};

void MdfChannels(const Bytes& bytes, uint64_t off, MdfCanGroup& mdf_can_group, int depth = 0)
{
    for (int guard = 0; off != 0 && depth < 4 && guard < 10000; ++guard)
    {
        const auto cn = ReadMdfBlock(bytes, off);
        if (!cn || cn->id != "CN" || !cn->data.Has(0, 16))
        {
            return;
        }
        const std::string name = MdfText(bytes, MdfLink(*cn, 2));
        const MdfField mdf_field{.present = true, .byte = cn->data.U32(4), .bit = static_cast<uint8_t>(cn->data.d[3]),
                         .bits = cn->data.U32(8), .type = static_cast<uint8_t>(cn->data.d[2])};
        const uint8_t cn_type = static_cast<uint8_t>(cn->data.d[0]);
        const auto dot = name.rfind('.');
        const std::string_view leaf = dot == std::string::npos ? std::string_view(name) : std::string_view(name).substr(dot + 1);
        mdf_can_group.error = mdf_can_group.error || name.starts_with("CAN_ErrorFrame");
        mdf_can_group.remote = mdf_can_group.remote || name.starts_with("CAN_RemoteFrame");
        mdf_can_group.lin = mdf_can_group.lin || name.starts_with("LIN_");
        mdf_can_group.lin_error = mdf_can_group.lin_error || name.starts_with("LIN_ChecksumError");
        if (cn_type == 2 || cn_type == 3)
        {
            mdf_can_group.time = mdf_field;
            // cn_cc_conversion: a linear CC (cc_type 1) holds offset, factor from byte 24 of its data.
            // ponytail: linear only; other conversion types on a time channel are taken as identity.
            const auto cc = ReadMdfBlock(bytes, MdfLink(*cn, 4));
            if (cc && cc->id == "CC" && cc->data.Has(24, 16) && cc->data.d[0] == 1)
            {
                std::memcpy(&mdf_can_group.time_offset, cc->data.d.data() + 24, 8);
                std::memcpy(&mdf_can_group.time_factor, cc->data.d.data() + 32, 8);
            }
        }
        else if (leaf == "BusChannel") mdf_can_group.channel = mdf_field;
        else if (leaf == "ID") mdf_can_group.id = mdf_field;
        else if (leaf == "CAN_ID") { mdf_can_group.id = mdf_field; mdf_can_group.canid_t = true; }
        else if (leaf == "IDE") mdf_can_group.ide = mdf_field;
        else if (leaf == "DLC") mdf_can_group.dlc = mdf_field;
        else if (leaf == "DataLength") mdf_can_group.length = mdf_field;
        else if (leaf == "DataBytes" && (cn_type == 0 || cn_type == 1))
        {
            mdf_can_group.data = mdf_field;
            mdf_can_group.data_vlsd = cn_type == 1;
            // cn_data: SD block(s), DZ/DL of them, or a VLSD channel group in the same data group.
            const auto target = mdf_can_group.data_vlsd ? ReadMdfBlock(bytes, MdfLink(*cn, 5)) : std::nullopt;
            if (target && target->id == "CG")
            {
                mdf_can_group.data_cg = MdfLink(*cn, 5);
            }
            else if (mdf_can_group.data_vlsd)
            {
                MdfData(bytes, MdfLink(*cn, 5), mdf_can_group.sd);
            }
        }
        else if (leaf == "Dir") mdf_can_group.dir = mdf_field;
        else if (leaf == "EDL") mdf_can_group.edl = mdf_field;
        else if (leaf == "BRS") mdf_can_group.brs = mdf_field;
        MdfChannels(bytes, MdfLink(*cn, 1), mdf_can_group, depth + 1); // composition: CAN_DataFrame's members
        off = MdfLink(*cn, 0);
    }
}

void MdfFrame(std::string_view rec, const MdfCanGroup& mdf_can_group, int64_t start_ns, ReplayFile& replay_file)
{
    BusMessage message;
    message.ts_ns = start_ns + static_cast<int64_t>(std::llround((mdf_can_group.time_offset + mdf_can_group.time_factor * MdfTime(rec, mdf_can_group.time)) * 1e9));
    uint64_t id = MdfUint(rec, mdf_can_group.id);
    int len = 0;
    if (mdf_can_group.lin)
    {
        message.type = BusType::kLin;
        message.errors = mdf_can_group.lin_error ? bus_error::kLinChecksumError : 0;
        len = mdf_can_group.length.present ? static_cast<int>(MdfUint(rec, mdf_can_group.length)) : std::min<int>(static_cast<int>(MdfUint(rec, mdf_can_group.dlc)), 8);
    }
    else if (mdf_can_group.canid_t)
    {
        message.flags |= (id & 0x80000000u) != 0 ? bus_flag::kExtended : 0;
        message.flags |= (id & 0x40000000u) != 0 ? bus_flag::kRtr : 0;
        message.errors = (id & 0x20000000u) != 0 ? bus_error::kGeneric : 0;
        len = static_cast<int>(MdfUint(rec, mdf_can_group.dlc));
        message.flags |= len > 8 ? bus_flag::kFd : 0;
    }
    else
    {
        message.flags |= MdfUint(rec, mdf_can_group.ide) != 0 || (id & 0x80000000u) != 0 ? bus_flag::kExtended : 0;
        message.flags |= mdf_can_group.remote ? bus_flag::kRtr : 0;
        message.flags |= MdfUint(rec, mdf_can_group.edl) != 0 ? bus_flag::kFd : 0;
        message.flags |= MdfUint(rec, mdf_can_group.brs) != 0 ? bus_flag::kBrs : 0;
        message.errors = mdf_can_group.error ? bus_error::kGeneric : 0;
        const auto dlc = static_cast<int>(MdfUint(rec, mdf_can_group.dlc) & 0x0F);
        len = mdf_can_group.length.present && !mdf_can_group.remote ? static_cast<int>(MdfUint(rec, mdf_can_group.length))
              : HasFlag(message, bus_flag::kFd) ? kBusDlcLengths[static_cast<std::size_t>(dlc)] : std::min(dlc, 8);
    }
    message.id = static_cast<uint32_t>(id) & (mdf_can_group.lin ? 0x3Fu : kCanIdMaskExtended);
    message.flags |= MdfUint(rec, mdf_can_group.dir) == 1 ? bus_flag::kTx : 0;
    len = std::clamp(len, 0, 64);
    if (message.errors == 0 || mdf_can_group.lin) // a LIN checksum error keeps the bytes it was received with
    {
        SetLength(message, len);
        if (!HasFlag(message, bus_flag::kRtr) && mdf_can_group.data.present && mdf_can_group.data.byte <= rec.size())
        {
            std::string_view bytes = rec.substr(mdf_can_group.data.byte);
            if (mdf_can_group.data_vlsd)
            {
                const Bytes sd{mdf_can_group.sd};
                const uint64_t offset = MdfUint(rec, mdf_can_group.data);
                bytes = sd.Has(offset, 4) ? sd.d.substr(offset + 4, sd.U32(offset)) : std::string_view();
            }
            std::copy_n(bytes.data(), std::min(bytes.size(), static_cast<std::size_t>(len)), message.data.begin());
        }
    }
    const auto ch = mdf_can_group.channel.present ? MdfUint(rec, mdf_can_group.channel) : 0;
    message.iface = NumberedChannel(replay_file, static_cast<unsigned>(ch));
    replay_file.frames.push_back(message);
}

// ASAM MDF 4.x CAN bus logging: every channel group with an ID channel is read as CAN frames,
// sorted or unsorted (record ids) data groups, DT/DZ/DL/HL data. Frames come out per group,
// the frame cache sorts them by time.
void ParseMf4(std::string_view data, ReplayFile& replay_file, const ReplayParseProgress& replay_parse_progress)
{
    const Bytes bytes{data};
    // "UnFinMF ": an unfinalized file (CANedge loggers write only these, for power safety).
    if (!bytes.Has(0, 64) || !(data.starts_with("MDF     ") || data.starts_with("UnFinMF ")))
    {
        return;
    }
    // id_unfin_flags bit 2: the last DT block's length was never updated. The cycle counters
    // (bits 0, 1) are not read anyway; a record cut off at EOF is dropped by the framing below.
    const bool open_dt = data.starts_with("UnFinMF ") && (bytes.U16(60) & 0x04) != 0;
    const auto hd = ReadMdfBlock(bytes, 64);
    if (!hd || hd->id != "HD")
    {
        return;
    }
    // hd_time_flags bit 0: the start is local time; bit 1: tz/dst offsets (minutes) are valid.
    // Local time without offsets (python-can) is taken in this machine's zone, as asammdf does.
    auto start_ns = static_cast<int64_t>(MdfU64(hd->data, 0));
    const uint8_t time_flags = hd->data.Has(12, 1) ? static_cast<uint8_t>(hd->data.d[12]) : 0;
    if ((time_flags & 3) == 3)
    {
        start_ns -= (int64_t{static_cast<int16_t>(hd->data.U16(8))} + static_cast<int16_t>(hd->data.U16(10))) * 60'000'000'000;
    }
    else if ((time_flags & 1) != 0)
    {
        const std::chrono::local_time<std::chrono::nanoseconds> local{std::chrono::nanoseconds{start_ns}};
        start_ns = ToSysTime(local).time_since_epoch().count(); // UTC without tzdata
    }
    std::string records;
    std::size_t ticks = 0;
    for (uint64_t dg_off = MdfLink(*hd, 0); dg_off != 0;)
    {
        const auto dg = ReadMdfBlock(bytes, dg_off);
        if (!dg || dg->id != "DG" || !ParseTick(replay_parse_progress, ticks))
        {
            break;
        }
        const uint8_t id_size = dg->data.Has(0, 1) ? static_cast<uint8_t>(dg->data.d[0]) : 0;
        std::vector<MdfCanGroup> groups;
        for (uint64_t cg_off = MdfLink(*dg, 1); cg_off != 0;)
        {
            const auto cg = ReadMdfBlock(bytes, cg_off);
            if (!cg || cg->id != "CG" || !cg->data.Has(0, 32))
            {
                break;
            }
            MdfCanGroup mdf_can_group{.record_id = MdfU64(cg->data, 0), .size = cg->data.U32(24) + cg->data.U32(28),
                          .vlsd = (cg->data.U16(16) & 1) != 0, .cg_off = cg_off};
            MdfChannels(bytes, MdfLink(*cg, 1), mdf_can_group);
            groups.push_back(std::move(mdf_can_group));
            cg_off = MdfLink(*cg, 0);
        }
        records.clear();
        MdfData(bytes, MdfLink(*dg, 2), records, open_dt);
        std::vector<std::pair<std::size_t, std::size_t>> deferred; // group index, record position
        for (std::size_t pos = 0; pos < records.size();)
        {
            uint64_t rid = 0;
            if (id_size > 0)
            {
                if (pos + id_size > records.size())
                {
                    break;
                }
                for (std::size_t i = 0; i < std::min<std::size_t>(id_size, 8); ++i)
                {
                    rid |= uint64_t{static_cast<uint8_t>(records[pos + i])} << (8 * i);
                }
                pos += id_size;
            }
            const auto group = std::ranges::find_if(groups, [&](const MdfCanGroup& x) { return id_size == 0 || x.record_id == rid; });
            if (group == groups.end())
            {
                break; // unknown record id: the rest cannot be framed
            }
            if (group->vlsd) // variable length record: u32 length + bytes, kept as the group's signal data
            {
                if (pos + 4 > records.size() || pos + 4 + Bytes{records}.U32(pos) > records.size())
                {
                    break;
                }
                const std::size_t n_sd = 4 + Bytes{records}.U32(pos);
                group->sd.append(records, pos, n_sd);
                pos += n_sd;
                continue;
            }
            if (group->size == 0 || pos + group->size > records.size())
            {
                break;
            }
            if (group->id.present && group->data_cg != 0)
            {
                deferred.emplace_back(group - groups.begin(), pos); // its data may still follow
            }
            else if (group->id.present)
            {
                MdfFrame(std::string_view(records).substr(pos, group->size), *group, start_ns, replay_file);
            }
            pos += group->size;
        }
        // Offsets of the frame records point into the VLSD group's records. Moved, not copied: in a
        // CANedge file that is nearly all the data. A second frame group on the same VLSD group copies
        // from the first, the VLSD group is emptied by then.
        for (auto g = groups.begin(); g != groups.end(); ++g)
        {
            const auto src = std::ranges::find(groups, g->data_cg, &MdfCanGroup::cg_off);
            if (g->data_cg == 0 || src == groups.end())
            {
                continue;
            }
            const auto first = std::ranges::find(groups.begin(), g, g->data_cg, &MdfCanGroup::data_cg);
            if (first != g)
            {
                g->sd = first->sd;
            }
            else
            {
                g->sd = std::move(src->sd);
            }
        }
        for (const auto& [group_index, position] : deferred)
        {
            MdfFrame(std::string_view(records).substr(position, groups[group_index].size), groups[group_index], start_ns, replay_file);
        }
        dg_off = MdfLink(*dg, 0);
    }
}

void ParsePcapng(std::string_view data, ReplayFile& replay_file, const ReplayParseProgress& replay_parse_progress)
{
    struct Idb
    {
        uint16_t channel = 0;
        uint16_t link = 0;
        uint8_t tsresol = 6;
    };
    std::vector<Idb> idbs;
    Bytes bytes{data};
    std::size_t ticks = 0;
    for (std::size_t off = 0; bytes.Has(off, 12) && ParseTick(replay_parse_progress, ticks);)
    {
        if (bytes.U32(off) == 0x0A0D0D0A) // SHB: its byte-order magic decides the endianness
        {
            bytes.swap = false;
            if (bytes.U32(off + 8) != 0x1A2B3C4D)
            {
                bytes.swap = true;
                if (bytes.U32(off + 8) != 0x1A2B3C4D)
                {
                    return;
                }
            }
            idbs.clear();
        }
        const uint32_t type = bytes.U32(off);
        const uint32_t total = bytes.U32(off + 4);
        if (total < 12 || total % 4 != 0 || !bytes.Has(off, total))
        {
            return;
        }
        if (type == 1 && total >= 20) // IDB: link type, options if_name (2), if_tsresol (9)
        {
            Idb idb{.link = bytes.U16(off + 8)};
            std::string name = std::format("if{}", idbs.size());
            for (std::size_t o = off + 16; o + 4 <= off + total - 4;)
            {
                const uint16_t code = bytes.U16(o);
                const uint16_t len = bytes.U16(o + 2);
                if (code == 0 || o + 4 + len > off + total - 4)
                {
                    break;
                }
                if (code == 2 && len > 0)
                {
                    name = std::string(data.substr(o + 4, len));
                    name.erase(std::ranges::find(name, '\0'), name.end());
                }
                else if (code == 9 && len == 1)
                {
                    idb.tsresol = static_cast<uint8_t>(data[o + 4]);
                }
                o += 4 + ((len + 3u) & ~3u);
            }
            idb.channel = ChannelIndex(replay_file, name);
            idbs.push_back(idb);
        }
        else if (type == 6 && total >= 32) // EPB
        {
            const uint32_t if_id = bytes.U32(off + 8);
            const uint32_t incl = bytes.U32(off + 20);
            if (if_id < idbs.size() && idbs[if_id].link == kLinktypeSocketcan && 28 + uint64_t{incl} <= total)
            {
                const Idb& idb = idbs[if_id];
                const uint64_t raw = uint64_t{bytes.U32(off + 12)} << 32 | bytes.U32(off + 16);
                BusMessage message;
                if ((idb.tsresol & 0x80) == 0 && idb.tsresol <= 9)
                {
                    uint64_t scale = 1;
                    for (int i = idb.tsresol; i < 9; ++i)
                    {
                        scale *= 10;
                    }
                    message.ts_ns = static_cast<int64_t>(raw * scale);
                }
                else // ponytail: power-of-2 or sub-ns resolutions, via double; exact integer math if a capture uses them
                {
                    const double unit = (idb.tsresol & 0x80) != 0 ? 1.0 / static_cast<double>(1ull << (idb.tsresol & 0x7F))
                                                                   : 1.0 / std::pow(10.0, idb.tsresol);
                    message.ts_ns = static_cast<int64_t>(static_cast<double>(raw) * unit * 1e9);
                }
                if (ParseSocketcan(data.substr(off + 28, incl), message))
                {
                    message.iface = idb.channel;
                    replay_file.frames.push_back(message);
                }
            }
        }
        off += total;
    }
}

// ---------------------------------------------------------------- UI helpers

const ReplayIdRow* FindRow(const std::vector<ReplayIdRow>& rows, const BusMessage& message)
{
    const uint32_t id = IsErrorFrame(message) ? kReplayErrorId : message.id;
    const auto it = std::ranges::lower_bound(rows, std::pair{message.iface, id}, {},
                                             [](const ReplayIdRow& replay_id_row) { return std::pair{replay_id_row.channel, replay_id_row.id}; });
    return it == rows.end() || it->channel != message.iface || it->id != id ? nullptr : &*it;
}

bool RowEnabled(const std::vector<ReplayIdRow>& rows, const BusMessage& message)
{
    const ReplayIdRow* row = FindRow(rows, message);
    return row != nullptr && (HasFlag(message, bus_flag::kTx) ? row->tx_on : row->rx_on);
}

void DrawFilterTable(App& app, Replay& replay)
{
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY
                                      | ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("##filter", 7, kFlags))
    {
        return;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Interface / CAN ID", ImGuiTableColumnFlags_WidthFixed, 150.0f * ui_scale);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("RX", ImGuiTableColumnFlags_WidthFixed, 30.0f * ui_scale);
    ImGui::TableSetupColumn("TX", ImGuiTableColumnFlags_WidthFixed, 30.0f * ui_scale);
    ImGui::TableSetupColumn("Break", ImGuiTableColumnFlags_WidthFixed, 45.0f * ui_scale);
    ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 60.0f * ui_scale);
    ImGui::TableSetupColumn("Output", ImGuiTableColumnFlags_WidthFixed, 150.0f * ui_scale);
    ImGui::TableHeadersRow();

    for (uint16_t ch = 0; ch < replay.data.channels.size(); ++ch)
    {
        ImGui::PushID(ch);
        const bool lin = replay.data.channel_lin[ch] != 0;
        const auto first = std::ranges::find_if(replay.data.rows, [&](const ReplayIdRow& row) { return row.channel == ch; });
        const auto last = std::find_if(first, replay.data.rows.end(), [&](const ReplayIdRow& row) { return row.channel != ch; });
        int total = 0;
        bool all_on = true;
        for (auto it = first; it != last; ++it)
        {
            total += it->count;
            all_on = all_on && (it->rx_on || !it->has_rx) && (it->tx_on || !it->has_tx);
        }

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const bool expanded = ImGui::TreeNodeEx("##ch", ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAllColumns
                                                                | ImGuiTreeNodeFlags_AllowOverlap); // checkbox + Output combo get their clicks
        ImGui::SameLine();
        bool channel_on = all_on;
        if (ImGui::Checkbox(std::format("{} ({})", replay.data.channels[ch], lin ? "LIN" : "CAN").c_str(), &channel_on))
        {
            for (auto it = first; it != last; ++it)
            {
                it->rx_on = channel_on && it->has_rx;
                it->tx_on = channel_on && it->has_tx;
            }
        }
        ImGui::TableSetColumnIndex(5);
        ImGui::Text("%d", total);
        ImGui::TableSetColumnIndex(6);
        ImGui::SetNextItemWidth(-FLT_MIN);
        const int target = replay.mapping[ch];
        const std::string preview = target >= 0 && static_cast<std::size_t>(target) < app.ifaces.size()
            ? app.ifaces[static_cast<std::size_t>(target)].info.name : "Trace only";
        ImGui::BeginDisabled(lin);
        if (ImGui::BeginCombo("##out", preview.c_str()))
        {
            if (ImGui::Selectable("Trace only", target < 0))
            {
                replay.mapping[ch] = kReplayTraceOnly;
            }
            for (const Iface& iface : app.ifaces)
            {
                if (iface.info.bus_type != BusType::kLin && ImGui::Selectable(iface.info.name.c_str(), target == iface.index))
                {
                    replay.mapping[ch] = iface.index;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (lin)
        {
            ImGui::SetItemTooltip("LIN frames can only be replayed to the trace");
        }

        if (expanded)
        {
            for (auto it = first; it != last; ++it)
            {
                ReplayIdRow& row = *it;
                ImGui::PushID(static_cast<int>(row.id));
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Indent();
                if (row.id == kReplayErrorId)
                {
                    ImGui::TextUnformatted("ERROR");
                }
                else
                {
                    ImGui::Text("0x%X", row.id);
                }
                ImGui::Unindent();
                ImGui::TableNextColumn();
                std::string db_name;
                if (row.id != kReplayErrorId && !lin)
                {
                    // Looked up in the DBC of the mapped interface's network (trace only: any network).
                    const BusMessage probe{.id = row.id,
                                           .flags = row.extended ? bus_flag::kExtended : uint16_t{0},
                                           .iface = static_cast<uint16_t>(target >= 0 ? target : UINT16_MAX)};
                    if (const CanDbMessage* db = SetupFindCanMessage(app.setup, probe))
                    {
                        db_name = db->name;
                        ImGui::TextUnformatted(db->name.c_str());
                    }
                }
                ImGui::TableNextColumn();
                if (row.has_rx)
                {
                    ImGui::Checkbox("##rx", &row.rx_on);
                }
                ImGui::TableNextColumn();
                if (row.has_tx)
                {
                    ImGui::Checkbox("##tx", &row.tx_on);
                }
                ImGui::TableNextColumn();
                ImGui::Checkbox("##brk", &row.brk);
                ImGui::SetItemTooltip("Breakpoint: pause the replay before every frame with this id");
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.count);
                VimYankTableRow({{.label = "ID", .text = row.id == kReplayErrorId ? std::string("ERROR") : std::format("0x{:X}", row.id)},
                                    {.label = "Name", .text = db_name},
                                    {.label = "Count", .text = std::to_string(row.count)}});
                ImGui::PopID();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    VimYankEndTable();
}

} // namespace

std::size_t ReplayHeaderSize(std::string_view data, TraceFileFormat format)
{
    if (format == TraceFileFormat::kPcap)
    {
        return std::min<std::size_t>(24, data.size());
    }
    if (format == TraceFileFormat::kBlf && data.size() >= 72 && data.starts_with("LOGG"))
    {
        return std::min<std::size_t>(Bytes{data}.U32(4), data.size());
    }
    if (format == TraceFileFormat::kVectorAsc)
    {
        // Through the "date" line (the time the frame times count from), when the header has one.
        const std::string_view head = data.substr(0, std::min<std::size_t>(data.size(), 4096));
        const auto date_start = head.starts_with("date ") ? 0 : head.find("\ndate ");
        const auto end = date_start == std::string_view::npos ? date_start : head.find('\n', date_start + 1);
        return end == std::string_view::npos ? 0 : end + 1;
    }
    return 0;
}

void ReplayParseInto(std::string_view header, std::string_view data, TraceFileFormat format, ReplayFile& replay_file,
                       const ReplayParseProgress& progress)
{
    replay_file.frames.clear(); // keeps its capacity: the frame cache build parses block after block into the same files
    replay_file.channels.clear();
    replay_file.blf_head.clear();
    replay_file.blf_tail.clear();
    if (format == TraceFileFormat::kCanDump || format == TraceFileFormat::kVectorAsc || format == TraceFileFormat::kTrc)
    {
        // >= ~30 bytes a line: one reservation instead of regrowing (and copying) the vector. Text
        // only: a binary file is one block, its reservation could reach the whole file.
        replay_file.frames.reserve(data.size() / 30);
    }
    switch (format)
    {
        case TraceFileFormat::kCanDump:   ParseCandump(data, replay_file, progress); break;
        case TraceFileFormat::kVectorAsc: ParseAsc(header, data, replay_file, progress); break;
        case TraceFileFormat::kPcap:      ParsePcap(header, data, replay_file, progress); break;
        case TraceFileFormat::kPcapNg:    ParsePcapng(data, replay_file, progress); break;
        case TraceFileFormat::kTrc:       ParseTrc(data, replay_file, progress); break;
        case TraceFileFormat::kBlf:       ParseBlf(header, data, replay_file, progress); break;
        case TraceFileFormat::kVectorMdf: ParseMf4(data, replay_file, progress); break;
    }
}

void ReplayParseInto(std::string_view data, TraceFileFormat format, ReplayFile& replay_file, const ReplayParseProgress& progress)
{
    const std::size_t header = ReplayHeaderSize(data, format);
    ReplayParseInto(data.substr(0, header), data.substr(header), format, replay_file, progress);
}

ReplayFile ReplayParse(std::string_view data, TraceFileFormat format, const ReplayParseProgress& progress)
{
    ReplayFile replay_file;
    ReplayParseInto(data, format, replay_file, progress);
    return replay_file;
}

std::vector<ReplayIdRow> ReplayIdRows(const ReplayFile& file)
{
    std::vector<ReplayIdRow> rows;
    for (const BusMessage& message : file.frames)
    {
        const uint32_t id = IsErrorFrame(message) ? kReplayErrorId : message.id;
        auto it = std::ranges::find_if(rows, [&](const ReplayIdRow& r) { return r.channel == message.iface && r.id == id; });
        if (it == rows.end())
        {
            it = rows.insert(rows.end(), {.channel = message.iface, .id = id, .extended = HasFlag(message, bus_flag::kExtended)});
        }
        ++it->count;
        (HasFlag(message, bus_flag::kTx) ? it->has_tx : it->has_rx) = true;
    }
    for (ReplayIdRow& r : rows)
    {
        r.rx_on = r.has_rx;
        r.tx_on = r.has_tx;
    }
    std::ranges::sort(rows, {}, [](const ReplayIdRow& replay_id_row) { return std::pair{replay_id_row.channel, replay_id_row.id}; });
    return rows;
}

bool MakeReplayStep(const BusMessage& message, int64_t start_ns, const std::vector<ReplayIdRow>& rows, const std::vector<int>& mapping,
                 ReplayStep& step)
{
    if (!RowEnabled(rows, message))
    {
        return false;
    }
    const int mapped = message.iface < mapping.size() ? mapping[message.iface] : kReplayTraceOnly;
    const bool sendable = message.type == BusType::kCan && !IsErrorFrame(message);
    step = {.msg = message, .at_ns = std::max<int64_t>(0, message.ts_ns - start_ns), .target = sendable ? mapped : kReplayTraceOnly};
    return true;
}


std::span<const FrameCacheRec> ReplayRange(std::span<const FrameCacheRec> frames, std::string_view from, std::string_view to)
{
    if (frames.empty())
    {
        return frames;
    }
    const int64_t start_ns = frames.front().ts_ns;
    const auto absolute_time = [start_ns](std::string_view text) -> std::optional<int64_t>
    {
        const auto seconds = ParseDuration(text);
        return seconds ? std::optional(start_ns + static_cast<int64_t>(*seconds * 1e9)) : std::nullopt;
    };
    const auto low = absolute_time(from) ? std::ranges::lower_bound(frames, *absolute_time(from), {}, &FrameCacheRec::ts_ns) : frames.begin();
    const auto high = absolute_time(to) ? std::ranges::upper_bound(frames, *absolute_time(to), {}, &FrameCacheRec::ts_ns) : frames.end();
    return low < high ? std::span(low, high) : std::span<const FrameCacheRec>{};
}

std::span<const FrameCacheRec> ReplayFrames(const ReplayLoaded& replay_loaded)
{
    return replay_loaded.cache != nullptr ? replay_loaded.cache->recs : std::span<const FrameCacheRec>{};
}

void ReplayRun(std::stop_token stop, Replay& replay, std::deque<Iface>& ifaces, Tasks& tasks, double speed, bool loop)
{
    PlatformFineTimers();
    using namespace std::chrono;
    std::mutex mutex;
    std::condition_variable_any condition; // only to sleep until the deadline or the stop request
    bool any = false; // a frame after the first one is enabled: looping makes sense
    // Trace-only frames go to the main thread in batches when not paced (speed 0): one task per
    // frame would flood it with millions of tasks.
    std::vector<BusMessage> batch;
    const auto flush = [&]
    {
        if (!batch.empty())
        {
            TasksPost(tasks, [messages = std::move(batch)](App& app) { TraceAppend(app.trace, messages); });
            batch.clear();
        }
    };
    do
    {
        const std::span<const FrameCacheRec> frames = replay.play_frames;
        const std::span<const FrameCachePayload> overflow = // play_frames are the cache's records, it holds their payloads
            replay.play_cache != nullptr ? replay.play_cache->overflow : std::span<const FrameCachePayload>{};
        auto start = steady_clock::now();
        ReplayStep step;
        bool brk_pending = false; // a time breakpoint on a frame the filter skips: the next sent frame pauses
        for (std::size_t i = 0; i < frames.size(); ++i)
        {
            if (!MakeReplayStep(FrameCacheDecode(frames[i], overflow), frames.front().ts_ns, replay.play_rows, replay.play_mapping, step))
            {
                replay.position = i + 1;
                brk_pending = brk_pending || std::ranges::binary_search(replay.play_breaks, i);
                continue;
            }
            any = any || step.at_ns > 0;
            const auto offset = duration_cast<steady_clock::duration>(duration<double, std::nano>(speed > 0.0 ? static_cast<double>(step.at_ns) / speed : 0.0));
            const ReplayIdRow* row = FindRow(replay.play_rows, step.msg);
            if ((row != nullptr && row->brk) || brk_pending || std::ranges::binary_search(replay.play_breaks, i))
            {
                brk_pending = false;
                int playing = kReplayPlaying; // a step onto the frame pauses after it anyway
                replay.hold.compare_exchange_strong(playing, kReplayPaused);
            }
            bool held = false;
            const auto hold_here = [&]
            {
                if (replay.hold != kReplayPaused)
                {
                    return;
                }
                flush(); // the trace shows everything before the pause
                if (tasks.wake != nullptr)
                {
                    tasks.wake();
                }
                // ReplayStop requests the stop before it releases the hold: no wait is entered after it.
                while (replay.hold == kReplayPaused && !stop.stop_requested())
                {
                    replay.hold.wait(kReplayPaused);
                }
                held = true;
            };
            hold_here();
            if (speed > 0.0 && !held && replay.hold == kReplayPlaying)
            {
                std::unique_lock lock(mutex);
                condition.wait_until(lock, stop, start + offset, [] { return false; });
                lock.unlock();
                hold_here(); // paused during the wait: the frame is due, it goes out on resume
            }
            if (stop.stop_requested())
            {
                replay.running = false;
                return;
            }
            if (held || replay.hold == kReplayStepping)
            {
                start = steady_clock::now() - offset; // this frame is "now": the rest keeps its spacing
            }
            int stepping = kReplayStepping; // one frame per step: paused again before the next
            replay.hold.compare_exchange_strong(stepping, kReplayPaused);
            BusMessage msg = step.msg;
            msg.flags &= static_cast<uint16_t>(~bus_flag::kTx);
            if (step.target >= 0 && static_cast<std::size_t>(step.target) < ifaces.size())
            {
                msg.iface = static_cast<uint16_t>(step.target);
                if (IfaceSend(ifaces[static_cast<std::size_t>(step.target)], msg))
                {
                    replay.position = i + 1; // the TX echo puts it in the trace
                    continue;
                }
            }
            // Trace only, or the interface is closed: show it in the trace as the old window did,
            // at the time it was played; unpaced, the file's own time (wall time would squash it).
            if (speed > 0.0)
            {
                msg.ts_ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
            }
            batch.push_back(msg);
            if (speed > 0.0 || batch.size() >= 4096)
            {
                flush();
            }
            replay.position = i + 1;
        }
        flush();
    } while (loop && any && !stop.stop_requested());
    flush();
    replay.running = false;
}

namespace
{

// Loader thread body: opens the file's frame cache, building it first when the file is new or
// changed (the slow part, once per file), and hands the result over through done. A stop request
// ends it without a result (only after ReplayLoadCancel dropped the future).
void ReplayLoadRun(std::stop_token stop, std::promise<ReplayLoaded> done, Replay& replay, std::string path, void (*wake)())
{
    ReplayLoaded out;
    const std::filesystem::path cache_path = FrameCachePath(path);
    auto cache = FrameCacheOpen(path, cache_path);
    replay.load_changed = !cache && cache.error() == "Stale cache";
    if (!cache)
    {
        cache = FrameCacheBuild(path, cache_path, TraceFormatFromPath(path).value_or(TraceFileFormat::kVectorAsc),
                                  {.stop = stop, .fraction = &replay.load_fraction, .frames = &replay.load_frames});
        if (stop.stop_requested())
        {
            if (cache)
            {
                FrameCacheClose(*cache);
            }
            return;
        }
        out.parsed = true;
    }
    if (!cache)
    {
        out.info = "Error: " + cache.error();
    }
    else
    {
        out.cache = std::shared_ptr<const FrameCache>(new FrameCache(*cache), [](const FrameCache* c)
        {
            FrameCacheClose(*const_cast<FrameCache*>(c));
            delete c;
        });
        const std::span<const FrameCacheRec> frames = out.cache->recs;
        out.channels = out.cache->channels;
        out.channel_lin.assign(out.channels.size(), 0);
        for (const FrameCacheRow& row : out.cache->rows)
        {
            out.rows.push_back({.channel = row.channel, .id = row.id, .extended = row.extended != 0,
                                .count = static_cast<int>(std::min<uint64_t>(row.count, INT32_MAX)),
                                .has_rx = (row.dirs & 1) != 0, .has_tx = (row.dirs & 2) != 0,
                                .rx_on = (row.dirs & 1) != 0, .tx_on = (row.dirs & 2) != 0});
            if (frames[out.cache->row_frames[row.first]].type == BusType::kLin)
            {
                out.channel_lin[row.channel] = 1;
            }
        }
        const double duration = static_cast<double>(frames.back().ts_ns - frames.front().ts_ns) / 1e9;
        std::string count;
        AppendGrouped(count, frames.size());
        out.info = std::format("{} messages  ·  {}{}", count, FormatDuration(duration), duration < 60.0 ? " s" : "");
        out.path = std::move(path);
    }
    replay.load_fraction = 1.0f;
    done.set_value(std::move(out));
    if (wake != nullptr)
    {
        wake();
    }
}

} // namespace

void ReplayLoadCancel(Replay& replay)
{
    replay.loader = {}; // request_stop + join
    replay.loading = {};
}

void ReplayLoad(App& app, Replay& replay, const std::string& path)
{
    ReplayStop(replay);
    ReplayLoadCancel(replay);
    replay.data = {};
    replay.mapping.clear();
    replay.play_frames = {};
    replay.play_cache = nullptr;
    replay.position = 0;
    replay.load_fraction = 0.0f;
    replay.load_frames = 0;
    replay.load_started = std::chrono::steady_clock::now();
    std::error_code size_ec;
    replay.load_bytes = std::filesystem::file_size(path, size_ec);
    replay.data.info = std::format("Diving into {}...", std::filesystem::path(path).filename().string());
    std::promise<ReplayLoaded> done;
    replay.loading = done.get_future();
    replay.loader = std::jthread(ReplayLoadRun, std::move(done), std::ref(replay), path, app.tasks.wake);
}

void ReplayAddDatabases(App& app, const Replay& replay, const std::vector<std::string>& paths)
{
    // The network of the first mapped interface; trace-only replays (the default, and while the
    // file is still loading) decode from any network, so the first one does.
    int net = -1;
    for (const int target : replay.mapping)
    {
        if (target >= 0 && (net = SetupNetworkOf(app.setup, static_cast<uint16_t>(target))) >= 0)
        {
            break;
        }
    }
    if (net < 0)
    {
        if (app.setup.networks.empty())
        {
            app.setup.networks.push_back({.name = "Network 1"});
        }
        net = 0;
    }
    for (const auto& path : paths)
    {
        if (!SetupAddCanDb(app.setup.networks[static_cast<std::size_t>(net)], path))
        {
            StatusBarNotice(app.status_bar, std::format("Failed to load database {}", path));
        }
    }
    SetupRebuildCache(app.setup);
}

bool ReplayLoadPoll(App& app, Replay& replay)
{
    if (!replay.loading.valid() || replay.loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    {
        return false;
    }
    replay.data = replay.loading.get();
    replay.loader.join();
    if (replay.data.cache != nullptr)
    {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - replay.load_started).count();
        replay.data.info += std::format("  ·  loaded in {}{}", FormatDuration(secs, secs < 10.0 ? 2 : 0), secs < 60.0 ? " s" : "");
    }
    if (replay.load_changed && replay.data.cache != nullptr)
    {
        std::string count;
        AppendGrouped(count, replay.data.cache->recs.size());
        StatusBarNotice(app.status_bar, std::format("{} changed on disk: reloaded, {} messages",
                                                      std::filesystem::path(replay.data.path).filename().string(), count));
    }
    std::error_code ec;
    replay.watched_size = replay.data.path.empty() ? 0 : std::filesystem::file_size(replay.data.path, ec);
    replay.watched_mtime = replay.data.path.empty() ? 0 : std::filesystem::last_write_time(replay.data.path, ec).time_since_epoch().count();
    if (replay.data.cache != nullptr && !app.measuring && app.trace.file.data() != replay.data.cache->recs.data())
    {
        // The whole file in the trace, mapped (a measurement owns the trace while it runs).
        TraceOpenFile(app.trace, replay.data.cache->recs, replay.data.cache->overflow);
        app.trace_file = replay.data.cache;
    }
    // Default output: the interface with the channel's name (e.g. candump "vcan0"), else trace only.
    for (uint16_t ch = 0; ch < replay.data.channels.size(); ++ch)
    {
        int target = kReplayTraceOnly;
        for (const Iface& iface : app.ifaces)
        {
            if (iface.info.name == replay.data.channels[ch] && iface.info.bus_type == BusType::kCan && replay.data.channel_lin[ch] == 0)
            {
                target = iface.index;
            }
        }
        replay.mapping.push_back(target);
    }
    if (replay.autoplay && app.measuring && !replay.running && !ReplayFrames(replay.data).empty())
    {
        ReplayStart(replay, app.ifaces, app.tasks); // --replay FILE --measure: the measurement started first
    }
    return true;
}

void ReplayStart(Replay& replay, std::deque<Iface>& ifaces, Tasks& tasks, int hold)
{
    ReplayStop(replay);
    const std::span<const FrameCacheRec> all = ReplayFrames(replay.data);
    replay.play_frames = ReplayRange(all, replay.range_from, replay.range_to);
    replay.play_cache = replay.data.cache;
    replay.play_rows = replay.data.rows;
    replay.play_mapping = replay.mapping;
    replay.play_breaks.clear();
    for (const auto part : std::views::split(std::string_view(replay.break_at), ','))
    {
        // The first frame at or after the time, as an index into the part being played.
        if (const auto secs = ParseDuration(Trim(std::string_view(part))); secs && !replay.play_frames.empty())
        {
            const int64_t break_ns = all.front().ts_ns + static_cast<int64_t>(*secs * 1e9);
            const auto it = std::ranges::lower_bound(replay.play_frames, break_ns, {}, &FrameCacheRec::ts_ns);
            if (it != replay.play_frames.end())
            {
                replay.play_breaks.push_back(static_cast<std::size_t>(it - replay.play_frames.begin()));
            }
        }
    }
    std::ranges::sort(replay.play_breaks);
    replay.hold = hold;
    replay.position = 0;
    replay.running = true;
    replay.player = std::jthread(ReplayRun, std::ref(replay), std::ref(ifaces), std::ref(tasks),
                            replay.fast ? 0.0 : std::clamp(static_cast<double>(replay.speed), 0.1, 10.0), replay.loop);
}

void ReplayStop(Replay& replay)
{
    replay.player.request_stop(); // before the hold is released: a paused player must not pause again
    replay.hold = kReplayPlaying;
    replay.hold.notify_all();
    replay.player = {}; // join
    replay.running = false;
}

void ReplayPause(Replay& replay)
{
    int playing = kReplayPlaying;
    replay.hold.compare_exchange_strong(playing, kReplayPaused);
}

void ReplayResume(Replay& replay)
{
    replay.hold = kReplayPlaying;
    replay.hold.notify_all();
}

void ReplaySingleStep(Replay& replay)
{
    replay.hold = kReplayStepping;
    replay.hold.notify_all();
}

void ReplayWatch(App& app, Replay& replay)
{
    // The loaded file changed on disk (a logger still writing it, a new export): reload it once
    // a second's check sees it, unless it is playing. Only a content change reloads: the hash runs
    // off the main thread (FrameCacheOpen keeps the cache of a touched file) and wakes the loop.
    const auto now = std::chrono::steady_clock::now();
    if (!replay.data.path.empty() && !replay.loader.joinable() && !replay.running && now - replay.watched >= std::chrono::seconds(1))
    {
        replay.watched = now;
        std::error_code ec;
        const uint64_t size = std::filesystem::file_size(replay.data.path, ec);
        const int64_t mtime = std::filesystem::last_write_time(replay.data.path, ec).time_since_epoch().count();
        if (!ec && (size != replay.watched_size || mtime != replay.watched_mtime) && !replay.watch_check.valid())
        {
            replay.watched_size = size;
            replay.watched_mtime = mtime;
            replay.watch_check = std::async(std::launch::async, [path = replay.data.path, wake = app.tasks.wake]
            {
                auto cache = FrameCacheOpen(path, FrameCachePath(path));
                if (cache)
                {
                    FrameCacheClose(*cache);
                }
                if (wake != nullptr)
                {
                    wake(); // the next frame picks the verdict up
                }
                return !cache.has_value();
            });
        }
    }
    if (replay.watch_check.valid() && replay.watch_check.wait_for(std::chrono::seconds(0)) == std::future_status::ready
        && replay.watch_check.get() && !replay.running)
    {
        ReplayLoad(app, replay, std::string(replay.data.path));
    }
}

void DrawReplay(App& app, WorkspaceTab& tab, Replay& replay)
{
    // Autoplay follows the measurement, whether or not the window is shown.
    if (app.measuring != replay.was_measuring)
    {
        replay.was_measuring = app.measuring;
        if (replay.autoplay && app.measuring && !replay.running && !ReplayFrames(replay.data).empty())
        {
            ReplayStart(replay, app.ifaces, app.tasks);
        }
        else if (replay.autoplay && !app.measuring && replay.running)
        {
            ReplayStop(replay);
            replay.position = 0;
        }
    }
    if (!replay.running && replay.player.joinable())
    {
        replay.player.join(); // finished on its own
    }
    ReplayLoadPoll(app, replay);
    ReplayWatch(app, replay);
    if (replay.loader.joinable() && replay.load_changed)
    {
        StatusBarNotice(app.status_bar, std::format("File changed on disk, reloading... {:.0f} %", replay.load_fraction * 100.0f), 1.0);
    }
    if (replay.was_open && !replay.open && replay.loader.joinable())
    {
        ReplayLoadCancel(replay); // window closed while diving (a reload of a changed file goes on closed)
        replay.data.info.clear();
    }
    replay.was_open = replay.open;
    if (!replay.open && replay.running)
    {
        ReplayStop(replay); // closed with its X: nothing may keep sending unseen (T87b a3 F4)
    }
    const WorkspaceTab* current = WorkspaceCurrent(app.workspace);
    if (!replay.open || current == nullptr || current->uid != tab.uid)
    {
        return;
    }
    const float px = ImGui::GetFontSize() / 15.0f; // the size is in 1x pixels: scale with the font (HiDPI)
    ImGui::SetNextWindowSize(ImVec2(640.0f * px, 480.0f * px), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowDockID(WorkspaceDockTarget(tab), ImGuiCond_FirstUseEver); // a tab with Log, not floating
    if (ImGui::Begin(WorkspaceWindowName(tab, "Replay").c_str(), &replay.open))
    {
        const bool running = replay.running;
        ImGui::BeginDisabled(running);
        if (IconTextButton("Load", Icon::kDocumentOpen))
        {
            FileDialogOpen(replay.load_dialog, FileDialogMode::kOpen, "Load Trace File", replay.data.path, kTraceReadFilters);
        }
        for (const auto& path : FileDialogDraw(replay.load_dialog))
        {
            ReplayLoad(app, replay, path);
            FileDialogOpen(replay.db_dialog, FileDialogMode::kOpenMultiple, "Load CAN Databases for the Replay (Cancel: none)", "",
                             kCanDbReadFilters);
        }
        if (const std::vector<std::string> dbs = FileDialogDraw(replay.db_dialog); !dbs.empty())
        {
            ReplayAddDatabases(app, replay, dbs);
        }
        SameLineOrWrap(IconTextButtonWidth("Play"));
        ImGui::BeginDisabled(ReplayFrames(replay.data).empty());
        if (IconTextButton("Play", Icon::kPlaybackStart))
        {
            ReplayStart(replay, app.ifaces, app.tasks);
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        const bool paused = running && replay.hold == kReplayPaused;
        SameLineOrWrap(IconTextButtonWidth("Continue"));
        ImGui::BeginDisabled(!running);
        if (paused ? IconTextButton("Continue", Icon::kPlaybackStart) : IconTextButton("Pause", Icon::kPlaybackPause))
        {
            paused ? ReplayResume(replay) : ReplayPause(replay);
        }
        ImGui::EndDisabled();
        SameLineOrWrap(IconTextButtonWidth("Step"));
        ImGui::BeginDisabled(running ? !paused : ReplayFrames(replay.data).empty());
        if (IconTextButton("Step", Icon::kPlaybackStep))
        {
            if (paused)
            {
                ReplaySingleStep(replay);
            }
            else
            {
                ReplayStart(replay, app.ifaces, app.tasks, kReplayStepping);
            }
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Send the next message and pause");
        SameLineOrWrap(IconTextButtonWidth("Stop"));
        ImGui::BeginDisabled(!running);
        if (IconTextButton("Stop", Icon::kPlaybackStop))
        {
            ReplayStop(replay);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Checkbox("Autoplay", &replay.autoplay);
        ImGui::SetItemTooltip("Automatically start/stop replay with measurement");
        ImGui::SameLine();
        ImGui::BeginDisabled(running);
        ImGui::Checkbox("Loop", &replay.loop);
        ImGui::SetItemTooltip("Restart replay after all messages were sent");
        const float check = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x;
        SameLineOrWrap(check + ImGui::CalcTextSize("As fast as possible").x);
        ImGui::Checkbox("As fast as possible", &replay.fast);
        ImGui::SetItemTooltip("No timing: every frame right after the previous one, with the file's timestamps\n"
                              "in the trace (a real bus may drop frames)");
        SameLineOrWrap(ImGui::GetFontSize() * 6.0f + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize("Speed").x);
        ImGui::BeginDisabled(replay.fast);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
        ImGui::SliderFloat("Speed", &replay.speed, 0.1f, 10.0f, "%.1fx", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("Playback speed multiplier, 1.0x = normal speed");
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        // The file by name (the whole path in its tooltip), then the strip, then the figures.
        if (replay.data.path.empty())
        {
            ImGui::TextDisabled("No trace file loaded");
        }
        else
        {
            ImGui::TextUnformatted(std::filesystem::path(replay.data.path).filename().string().c_str());
            ImGui::SetItemTooltip("%s", replay.data.path.c_str());
        }
        const std::string from0 = replay.range_from; // A / B before this frame's edits (markers or fields)
        const std::string to0 = replay.range_to;
        const std::size_t in_range = ReplayRange(ReplayFrames(replay.data), replay.range_from, replay.range_to).size();
        if (replay.loader.joinable())
        {
            const float fraction = replay.load_fraction;
            DrawDepthGauge(0.0f, fraction, ImVec2(-FLT_MIN, 0.0f), true);
            ImGui::SetItemTooltip("Diving... %.0f %% loaded", fraction * 100.0f);
        }
        else
        {
            // The strip is the file's time axis: markers A / B are the replay's start and end (the
            // "Play from / to" fields, kept in step both ways), the water runs from A to the frame
            // being played.
            const std::span<const FrameCacheRec> all = ReplayFrames(replay.data);
            const double duration = all.empty() ? 0.0 : static_cast<double>(all.back().ts_ns - all.front().ts_ns) / 1e9;
            const auto to_fraction = [&](const std::string& text, float open) -> float
            {
                const auto secs = ParseDuration(text);
                return secs && duration > 0.0 ? static_cast<float>(std::clamp(*secs / duration, 0.0, 1.0)) : open;
            };
            float marker_a = to_fraction(replay.range_from, 0.0f);
            float marker_b = std::max(marker_a, to_fraction(replay.range_to, 1.0f));
            const float previous_a = marker_a;
            const float previous_b = marker_b;
            float played = marker_a;
            if ((running || replay.position > 0) && replay.position > 0 && duration > 0.0)
            {
                const auto& cur = replay.play_frames[std::min<std::size_t>(replay.position, replay.play_frames.size()) - 1];
                played = static_cast<float>(std::clamp(static_cast<double>(cur.ts_ns - all.front().ts_ns) / 1e9 / duration, 0.0, 1.0));
            }
            ImGui::BeginDisabled(running); // the range is fixed while playing
            DrawDepthGauge(marker_a, played, ImVec2(-FLT_MIN, 0.0f), running, &marker_a, &marker_b);
            ImGui::EndDisabled();
            if (marker_a != previous_a)
            {
                replay.range_from = marker_a > 0.0f ? FormatDuration(marker_a * duration) : std::string();
            }
            if (marker_b != previous_b)
            {
                replay.range_to = marker_b < 1.0f ? FormatDuration(marker_b * duration) : std::string();
            }
            const std::size_t total = running || replay.position > 0 ? replay.play_frames.size() : in_range;
            ImGui::SetItemTooltip("%s", std::format("{} / {} messages\nA {}  B {}  (drag the markers)", static_cast<std::size_t>(replay.position), total,
                                                    FormatDuration(marker_a * duration), FormatDuration(marker_b * duration)).c_str());
        }
        if (replay.loader.joinable())
        {
            // Counts up while the file is read; the total is estimated from the bytes read so far.
            const uint64_t read = replay.load_frames;
            const double share = replay.load_fraction / 0.9;
            std::string line = "Messages: ";
            AppendGrouped(line, read);
            if (read > 0 && share > 0.0 && share < 1.0)
            {
                line += " / ~";
                AppendGrouped(line, static_cast<uint64_t>(static_cast<double>(read) / share));
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - replay.load_started).count();
            const double megabytes = static_cast<double>(replay.load_bytes) / 1e6 * share;
            ImGui::TextUnformatted(replay.data.info.c_str()); // "Diving into ..."
            ImGui::TextUnformatted(line.c_str());
            ImGui::Text("Time: %s%s  ·  %.0f MB/s", FormatDuration(secs, 1).c_str(), secs < 60.0 ? " s" : "",
                        secs > 0.0 ? megabytes / secs : 0.0);
        }
        else
        {
            ImGui::TextDisabled("%s", replay.data.info.empty() ? "Trace file info..." : replay.data.info.c_str());
        }
        {
            const auto now = std::chrono::steady_clock::now();
            const std::size_t pos = replay.position;
            if (running && !replay.rate_running) // a run starts
            {
                replay.rate_started = replay.rate_at = now;
                replay.rate_from = pos;
                replay.rate_fps = 0.0;
            }
            const double since = std::chrono::duration<double>(now - replay.rate_at).count();
            if (running && since >= 0.5)
            {
                replay.rate_fps = static_cast<double>(pos - std::min(pos, replay.rate_from)) / since;
                replay.rate_from = pos;
                replay.rate_at = now;
            }
            else if (!running && replay.rate_running) // it ended: the run's average
            {
                const double total = std::chrono::duration<double>(now - replay.rate_started).count();
                replay.rate_fps = total > 0.0 ? static_cast<double>(pos) / total : 0.0;
            }
            replay.rate_running = running;
        }
        if (const std::size_t next = replay.position; paused && next < replay.play_frames.size())
        {
            std::string index;
            AppendGrouped(index, next + 1);
            const double paused_at = static_cast<double>(replay.play_frames[next].ts_ns - ReplayFrames(replay.data).front().ts_ns) / 1e9;
            ImGui::Text("Paused before message %s at %s", index.c_str(), FormatDuration(paused_at, 3).c_str());
        }
        else if (running || replay.position > 0)
        {
            std::string rate;
            AppendGrouped(rate, static_cast<uint64_t>(replay.rate_fps + 0.5));
            ImGui::Text("%s frames/s%s", rate.c_str(), running ? "" : " (average)");
        }

        ImGui::BeginDisabled(running);
        const float ui_scale = ImGui::GetFontSize() / 15.0f;
        const auto time_field = [ui_scale](const char* id, const char* hint, std::string& text)
        {
            ImGui::SetNextItemWidth(130.0f * ui_scale);
            const bool bad = !text.empty() && !ParseDuration(text);
            if (bad)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ThemeTextColor(ThemeText::kError));
            }
            ImGui::InputTextWithHint(id, hint, &text);
            if (bad)
            {
                ImGui::PopStyleColor();
            }
            ImGui::SetItemTooltip("Time since the first frame: 90, 1:30, 1:02:03.5 or 2d 1:02:03");
        };
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Play from");
        ImGui::SameLine();
        time_field("##range_from", "start", replay.range_from);
        ImGui::SameLine();
        ImGui::TextUnformatted("to");
        ImGui::SameLine();
        time_field("##range_to", "end", replay.range_to);
        if (const std::span<const FrameCacheRec> all = ReplayFrames(replay.data);
            (replay.range_from != from0 || replay.range_to != to0) && !all.empty())
        {
            // A / B moved: the tab's graphs show that stretch, with their cursors on its ends.
            const double end = static_cast<double>(all.back().ts_ns - all.front().ts_ns) * 1e-9;
            const double from_seconds = std::clamp(ParseDuration(replay.range_from).value_or(0.0), 0.0, end);
            const double to_seconds = std::clamp(ParseDuration(replay.range_to).value_or(end), from_seconds, end);
            for (GraphState& graph : tab.graphs)
            {
                if (graph.start_ns < 0)
                {
                    continue; // nothing ingested yet: no time base
                }
                const double base = static_cast<double>(all.front().ts_ns - graph.start_ns) * 1e-9;
                graph.follow = false;
                graph.x_min = base + from_seconds;
                graph.x_max = base + std::max(to_seconds, from_seconds + 1e-3);
                graph.cursor_on = true;
                graph.cursor_a = base + from_seconds;
                graph.cursor_b = base + to_seconds;
            }
        }
        ImGui::SameLine();
        std::string count;
        AppendGrouped(count, in_range);
        ImGui::TextDisabled("%s messages", count.c_str());
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Break at");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##break_at", "times since the first frame, e.g. 1:30, 2:10.5", &replay.break_at);
        ImGui::SetItemTooltip("Breakpoints: the replay pauses before the first message at or after each time.\n"
                              "The Break column below pauses before every message of an id.");
        ImGui::EndDisabled();

        ImGui::BeginDisabled(running); // ponytail: filters and mapping are snapshotted at Play; make them live if editing mid-playback is wanted
        const bool select_all = ImGui::Button("Select All");
        ImGui::SameLine();
        if (ImGui::Button("Deselect All") || select_all)
        {
            for (ReplayIdRow& row : replay.data.rows)
            {
                row.rx_on = select_all && row.has_rx;
                row.tx_on = select_all && row.has_tx;
            }
        }
        DrawFilterTable(app, replay);
        ImGui::EndDisabled();
    }
    ImGui::End();
}
