/*
  Copyright (c) 2024 - 2026 Schildkroet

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

// GrIP-CANIL driver. Replaces GrIPDriver, GrIPInterface, GrIPHandler, GrIP.cpp and CRC.c.
// Every multi-byte field on the wire is little-endian (packed structs on the STM32).

#include "drivers/grip.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>

#include "core/log.h"
#include "core/tasks.h"
#include "db/model/lin_db.h"
#include "drivers/slcan_codec.h"

std::string grip_port;

namespace
{

using namespace std::chrono_literals;

constexpr uint16_t kGripVid = 0x1A86;
constexpr uint16_t kGripPid = 0x55D3;
constexpr int kGripBaud = 3000000;

constexpr uint8_t kSoh = 0x01;
constexpr uint8_t kSot = 0x02;
constexpr uint8_t kEot = 0x03;

// System command ids (Protocol_SystemHeader_t::Command)
constexpr uint8_t kSysReportInfo = 0;
constexpr uint8_t kSysSendCanCfg = 20;
constexpr uint8_t kSysSendLinCfg = 21;
constexpr uint8_t kSysStartCan = 22;
constexpr uint8_t kSysStartLin = 23;
constexpr uint8_t kSysAddLinFrame = 25;
constexpr uint8_t kSysLinSetTable = 28;
constexpr uint8_t kSysSendCanFrame = 30;
constexpr uint8_t kSysSetLinData = 31;
constexpr uint8_t kSysSendGpioCfg = 32;
constexpr uint8_t kSysSetGpioOutput = 33;
constexpr uint8_t kSysGetChannelCaps = 34;
constexpr uint8_t kSysSendCanfdCfg = 35;
constexpr uint8_t kSysLinSleepWakeup = 36;
constexpr uint8_t kSysLinDiagReq = 37;
constexpr uint8_t kSysHeaderVersion = 1;

// Data report ids (MSG_DATA sub-command)
constexpr uint8_t kDataCanMsg = 254;
constexpr uint8_t kDataLinMsg = 253;
constexpr uint8_t kDataGpio = 252;
constexpr uint8_t kDataChannelCaps = 251;
constexpr uint8_t kDataCanStatus = 220;
constexpr uint8_t kDataLinStatus = 219;
constexpr uint8_t kDataCanTxEcho = 209;

constexpr uint8_t kCanFlagExt = 0x01;
constexpr uint8_t kCanFlagFd = 0x02;
constexpr uint8_t kCanFlagRtr = 0x04;
constexpr uint8_t kCanFlagBrs = 0x08;

constexpr uint8_t kLinFlagResponded = 0x01;
constexpr uint8_t kLinFlagValidChecksum = 0x02;
constexpr uint8_t kLinFlagSleep = 0x04;
constexpr uint8_t kLinFlagWakeup = 0x08;
constexpr uint8_t kLinFlagSporadic = 0x10;

// ---------------------------------------------------------------------------
// Byte helpers
// ---------------------------------------------------------------------------

void AppendHex(std::string& out, std::span<const uint8_t> bytes)
{
    for (uint8_t b : bytes)
    {
        out += slcan::HexNibble(b >> 4);
        out += slcan::HexNibble(b & 0x0F);
    }
}

uint16_t Get16(std::span<const uint8_t> d, std::size_t at) noexcept
{
    return static_cast<uint16_t>(d[at] | d[at + 1] << 8);
}

uint32_t Get32(std::span<const uint8_t> d, std::size_t at) noexcept
{
    return static_cast<uint32_t>(d[at]) | static_cast<uint32_t>(d[at + 1]) << 8 | static_cast<uint32_t>(d[at + 2]) << 16 |
           static_cast<uint32_t>(d[at + 3]) << 24;
}

// System command payload: 4-byte header {version, command, length, data} + fields.
struct Payload
{
    std::array<uint8_t, grip::kMaxPayload> b{};
    std::size_t n = 0;
};

Payload SysCmd(uint8_t cmd, uint8_t data = 0)
{
    Payload p;
    p.b[0] = kSysHeaderVersion;
    p.b[1] = cmd;
    p.b[3] = data;
    p.n = 4;
    return p;
}

void Put8(Payload& p, uint8_t v) noexcept
{
    if (p.n < p.b.size())
    {
        p.b[p.n++] = v;
    }
}

void Put16(Payload& p, uint16_t v) noexcept
{
    Put8(p, static_cast<uint8_t>(v));
    Put8(p, static_cast<uint8_t>(v >> 8));
}

void Put32(Payload& p, uint32_t v) noexcept
{
    Put16(p, static_cast<uint16_t>(v));
    Put16(p, static_cast<uint16_t>(v >> 16));
}

bool WritePacket(GripDevice& dev, uint8_t msg_type, uint8_t ret, std::span<const uint8_t> payload)
{
    std::string wire;
    if (!GripEncode(wire, msg_type, ret, payload))
    {
        return false;
    }
    std::lock_guard lock(dev.write_mutex);
    return SerialWrite(dev.port, wire.data(), wire.size());
}

bool SendCmd(GripDevice& dev, Payload p)
{
    p.b[2] = static_cast<uint8_t>(p.n - 4); // length of the fields after the header
    return WritePacket(dev, grip::kMsgSystemCmd, grip::kRetOk, std::span(p.b.data(), p.n));
}

uint16_t ErrorBits(uint8_t ef) noexcept
{
    uint16_t e = 0;
    e |= (ef & 0x01) ? bus_error::kStuff : 0;
    e |= (ef & 0x02) ? bus_error::kForm : 0;
    e |= (ef & 0x04) ? bus_error::kAck : 0;
    e |= (ef & 0x18) ? bus_error::kBit : 0;   // bit recessive / dominant
    e |= (ef & 0x20) ? bus_error::kCrc : 0;
    e |= (ef & 0x40) ? bus_error::kGeneric : 0;
    return static_cast<uint16_t>(e);
}

// ---------------------------------------------------------------------------
// Channel naming: "CANIL-CAN<n>", "CANIL-CANFD<n>" (n counts classic + FD), "CANIL-LIN<n>"
// ---------------------------------------------------------------------------

struct ChannelId
{
    bool lin = false;
    bool fd = false;
    int ch = -1;
};

ChannelId ParseChannel(std::string_view name)
{
    ChannelId id{.lin = name.starts_with("CANIL-LIN"), .fd = name.starts_with("CANIL-CANFD")};
    const auto digits = name.find_last_not_of("0123456789");
    if (name.starts_with("CANIL-") && digits != std::string_view::npos && digits + 1 < name.size())
    {
        std::from_chars(name.data() + digits + 1, name.data() + name.size(), id.ch);
    }
    return id;
}

// Main thread only.
std::weak_ptr<GripDevice> g_device;   // device of the running measurement
std::deque<Iface>* g_ifaces = nullptr;   // GripAttach(): where capability updates go
// Set once before any device opens, read by the workers.
Tasks* g_tasks = nullptr;

struct GripChannel
{
    std::shared_ptr<GripDevice> dev;
    uint8_t ch = 0;
    bool lin = false;
    std::atomic<uint64_t> rx_frames{0};
    std::atomic<uint64_t> tx_frames{0};
    std::atomic<uint64_t> tx_errors{0};
};

// Caller holds dev.mutex. Null when the device reported fewer channels.
std::deque<BusMessage>* RxQueue(GripDevice& dev, bool lin, uint8_t ch)
{
    auto& qs = lin ? dev.lin_rx : dev.can_rx;
    return ch < qs.size() ? &qs[ch] : nullptr;
}

// ---------------------------------------------------------------------------
// Worker: packets from the device (caller holds dev.mutex)
// ---------------------------------------------------------------------------

void ProcessInfo(GripDevice& dev, std::span<const uint8_t> d)
{
    auto& i = dev.info;
    const auto date = reinterpret_cast<const char*>(d.data() + 14);
    i.version = std::format("{}.{}-<{}>", d[4], d[5], std::string_view(date, strnlen(date, 128)));
    i.can = d[7];
    i.canfd = d[8];
    i.lin = d[9];
    i.lin_tables = d[12];
    const auto can = static_cast<std::size_t>(i.can + i.canfd);
    const auto lin = static_cast<std::size_t>(i.lin);
    dev.can_rx.assign(can, {});
    dev.can_enabled.assign(can, false);
    dev.can_state.assign(can, kGripCanOff);
    dev.can_rx_drops.assign(can, 0);
    dev.lin_rx.assign(lin, {});
    dev.lin_enabled.assign(lin, false);
    dev.lin_state.assign(lin, kGripCanOff);
    dev.info_received = true;
}

void ProcessCanFrame(GripDevice& dev, std::span<const uint8_t> d, int64_t ts)
{
    // Channel, ID u32, DLC (bytes), Flags, ErrFlags, Time u32, Data[64]
    const uint8_t ch = d[4];
    const uint8_t flags = d[10];
    BusMessage m{.id = Get32(d, 5), .errors = ErrorBits(d[11]), .type = BusType::kCan, .ts_ns = ts};
    m.flags |= (flags & kCanFlagExt) ? bus_flag::kExtended : 0;
    m.flags |= (flags & kCanFlagFd) ? bus_flag::kFd : 0;
    m.flags |= (flags & kCanFlagRtr) ? bus_flag::kRtr : 0;
    m.flags |= (flags & kCanFlagBrs) ? bus_flag::kBrs : 0;
    SetLength(m, d[9]);
    std::copy_n(d.begin() + 16, m.len, m.data.begin());
    if (ch < dev.can_enabled.size() && dev.can_enabled[ch])
    {
        dev.can_rx[ch].push_back(m);
    }
}

void ProcessLinFrame(GripDevice& dev, std::span<const uint8_t> d, int64_t ts)
{
    // Channel, ID, DLC, Direction (1 = subscriber response / RX), Delay, Flags, Time u32, Data[8]
    const uint8_t ch = d[4];
    const uint8_t flags = d[9];
    BusMessage m{.id = d[5], .type = BusType::kLin, .ts_ns = ts};
    if (flags & (kLinFlagSleep | kLinFlagWakeup))
    {
        m.flags |= (flags & kLinFlagSleep) ? bus_flag::kLinSleep : 0;
        m.flags |= (flags & kLinFlagWakeup) ? bus_flag::kLinWakeup : 0;
    }
    else if (!(flags & kLinFlagResponded))
    {
        m.errors = bus_error::kLinNotResponded;
    }
    else if (!(flags & kLinFlagValidChecksum))
    {
        m.errors = bus_error::kLinChecksumError;
    }
    m.flags |= d[7] == 1 ? 0 : bus_flag::kTx;
    SetLength(m, std::min<int>(d[6], 8));
    std::copy_n(d.begin() + 14, m.len, m.data.begin());
    if (ch < dev.lin_enabled.size() && dev.lin_enabled[ch])
    {
        dev.lin_rx[ch].push_back(m);
    }
}

void PostGpio(const std::weak_ptr<GripDevice>& self, std::span<const uint8_t> d)
{
    if (!g_tasks)
    {
        return;
    }
    GripGpio g{.pins = Get16(d, 4)};
    for (int i = 0; i < kGripGpioAnalogPins; ++i)
    {
        g.mv[static_cast<std::size_t>(i)] = Get16(d, 6 + 2 * static_cast<std::size_t>(i));
    }
    TasksPost(*g_tasks, [self, g](App&) {
        if (auto dev = self.lock())
        {
            dev->gpio = {.pins = g.pins, .mv = g.mv, .reports = dev->gpio.reports + 1};
        }
    });
}

// Channel capabilities that change after enumerate (or arrive late) update the Iface info.
void PostCaps(bool lin, uint8_t ch, uint32_t caps)
{
    if (!g_tasks)
    {
        return;
    }
    TasksPost(*g_tasks, [lin, ch, caps](App&) {
        for (auto& i : *g_ifaces)
        {
            const ChannelId id = ParseChannel(i.info.name);
            if (i.ops == &kGripDriver && id.lin == lin && id.ch == ch)
            {
                GripApplyCaps(i.info, lin, id.fd, caps);
            }
        }
    });
}

void ProcessPacket(GripDevice& dev, const GripPacket& pkt, int64_t ts, const std::weak_ptr<GripDevice>& self)
{
    const std::span<const uint8_t> d(pkt.data);
    const uint8_t cmd = d[1];
    if (pkt.msg_type == grip::kMsgSystemCmd && cmd == kSysReportInfo)
    {
        ProcessInfo(dev, d);
        return;
    }
    if (pkt.msg_type == grip::kMsgNotification)
    {
        // [0] = notification type, [1..] = text
        const auto text = reinterpret_cast<const char*>(d.data() + 1);
        LogDebug(std::format("GrIP device: {}", std::string_view(text, strnlen(text, d.size() - 1))));
        return;
    }
    if (pkt.msg_type != grip::kMsgData && pkt.msg_type != grip::kMsgDataNoResponse)
    {
        return;
    }
    switch (cmd)
    {
    case kDataCanMsg:
        ProcessCanFrame(dev, d, ts);
        break;
    case kDataLinMsg:
        ProcessLinFrame(dev, d, ts);
        break;
    case kDataCanStatus:   // BusState[8], RxDropCount u16[8]
        for (std::size_t i = 0; i < dev.can_state.size() && i < 8; ++i)
        {
            dev.can_state[i] = d[4 + i];
            dev.can_rx_drops[i] = Get16(d, 12 + 2 * i);
        }
        break;
    case kDataLinStatus:
        for (std::size_t i = 0; i < dev.lin_state.size() && i < 8; ++i)
        {
            dev.lin_state[i] = d[4 + i];
        }
        break;
    case kDataCanTxEcho:   // header data = error flags, Hash u32
        if (auto it = dev.tx_pending.find(Get32(d, 4)); it != dev.tx_pending.end())
        {
            auto& e = it->second;
            e.msg.errors = ErrorBits(d[3]);
            if (e.ch < dev.can_rx.size())
            {
                dev.can_rx[e.ch].push_back(e.msg);
            }
            dev.tx_pending.erase(it);
        }
        break;
    case kDataGpio:   // PinState u16, Voltage_mV u16[8]
        PostGpio(self, d);
        break;
    case kDataChannelCaps:   // BusType, Channel, Capabilities u32
    {
        const auto key = static_cast<uint16_t>(d[4] << 8 | d[5]);
        const uint32_t caps = Get32(d, 6);
        const auto old = dev.caps.find(key);
        const bool changed = old != dev.caps.end() && old->second != caps;
        dev.caps[key] = caps;
        if (changed)
        {
            PostCaps(d[4] == 1, d[5], caps);
        }
        break;
    }
    default:
        LogDebug(std::format("GrIP: unknown data report {}", cmd));
        break;
    }
}

// TX frames without echo: reported as error after 1 s, forgotten after 5 s.
void PurgeTxPending(GripDevice& dev, std::chrono::steady_clock::time_point now)
{
    for (auto it = dev.tx_pending.begin(); it != dev.tx_pending.end();)
    {
        auto& e = it->second;
        const auto age = now - e.sent;
        if (age >= 5s)
        {
            it = dev.tx_pending.erase(it);
            continue;
        }
        if (age >= 1s && !e.error_reported)
        {
            e.error_reported = true;
            BusMessage m = e.msg;
            m.errors |= bus_error::kTxTimeout;
            if (e.ch < dev.can_rx.size())
            {
                dev.can_rx[e.ch].push_back(m);
            }
        }
        ++it;
    }
}

void Worker(std::stop_token stop, GripDevice& dev, std::weak_ptr<GripDevice> self)
{
    GripParser parser;
    std::array<uint8_t, 4096> buf;
    auto last_purge = std::chrono::steady_clock::now();
    while (!stop.stop_requested())
    {
        const long n = SerialRead(dev.port, buf.data(), buf.size(), 20ms);
        if (n < 0)
        {
            LogError(std::format("GrIP {}: {}", dev.port_name, dev.port.error));
            std::lock_guard lock(dev.mutex);
            dev.failed = true;
            dev.cv.notify_all();
            return;
        }
        const int64_t ts = NowNs();
        GripParse(parser, std::span(buf.data(), static_cast<std::size_t>(n)));
        for (uint8_t ret : parser.acks)
        {
            WritePacket(dev, grip::kMsgResponse, ret, {});
        }
        parser.acks.clear();

        const auto now = std::chrono::steady_clock::now();
        const bool purge = now - last_purge >= 100ms;
        if (parser.packets.empty() && !purge)
        {
            continue;
        }
        std::lock_guard lock(dev.mutex);
        for (const auto& pkt : parser.packets)
        {
            ProcessPacket(dev, pkt, ts, self);
        }
        parser.packets.clear();
        if (purge)
        {
            PurgeTxPending(dev, now);
            last_purge = now;
        }
        dev.cv.notify_all();
    }
}

// ---------------------------------------------------------------------------
// Device commands
// ---------------------------------------------------------------------------

void CanEnable(GripDevice& dev, uint8_t ch, bool enable)
{
    auto p = SysCmd(kSysStartCan);
    {
        std::lock_guard lock(dev.mutex);
        if (ch >= dev.can_enabled.size())
        {
            return;
        }
        dev.can_enabled[ch] = enable;
        if (!enable)
        {
            dev.can_rx[ch].clear();
        }
        // The firmware takes the state of both channels at once.
        Put8(p, dev.can_enabled.size() > 0 && dev.can_enabled[0]);
        Put8(p, dev.can_enabled.size() > 1 && dev.can_enabled[1]);
    }
    SendCmd(dev, p);
}

void LinEnable(GripDevice& dev, uint8_t ch, bool enable)
{
    {
        std::lock_guard lock(dev.mutex);
        if (ch >= dev.lin_enabled.size())
        {
            return;
        }
        dev.lin_enabled[ch] = enable;
        if (!enable)
        {
            dev.lin_rx[ch].clear();
        }
    }
    auto p = SysCmd(kSysStartLin);
    Put8(p, ch);
    Put8(p, enable);
    SendCmd(dev, p);
}

void LinSetTable(GripDevice& dev, uint8_t ch, uint8_t table)
{
    auto p = SysCmd(kSysLinSetTable);
    Put8(p, ch);
    Put8(p, table);
    SendCmd(dev, p);
}

void OpenCan(GripDevice& dev, uint8_t ch, uint32_t caps, const IfaceConfig& cfg)
{
    CanEnable(dev, ch, false);
    std::this_thread::sleep_for(2ms);

    const uint32_t baud = cfg.is_custom_bitrate ? cfg.custom_bitrate : cfg.bitrate;
    const uint32_t arb = baud > 0 ? baud : 500000;
    const bool fd = (caps & grip_cap::kCanFd) != 0;
    auto p = SysCmd(fd ? kSysSendCanfdCfg : kSysSendCanCfg);
    Put8(p, ch);
    Put32(p, arb);
    if (fd)
    {
        const uint32_t data = cfg.is_custom_fd_bitrate ? cfg.custom_fd_bitrate : cfg.fd_bitrate;
        Put32(p, data > 0 ? data : arb);
    }
    Put8(p, 1);   // TX echo: TX frames come back through the 209 echo report
    Put8(p, cfg.auto_restart);
    Put8(p, cfg.listen_only);
    SendCmd(dev, p);

    std::this_thread::sleep_for(20ms);
    CanEnable(dev, ch, true);
}

void OpenLin(GripDevice& dev, uint8_t ch, int max_tables, const IfaceConfig& cfg)
{
    LinEnable(dev, ch, false);
    std::this_thread::sleep_for(2ms);
    if (cfg.lin_ldf_path.empty())
    {
        return; // as before: without an LDF the channel stays disabled
    }

    LinDb ldb;
    if (LinDbLoad(ldb, cfg.lin_ldf_path))
    {
        const bool master = cfg.lin_node_mode == LinNodeMode::kMaster;
        const bool listen_only = cfg.lin_listen_only;
        const std::string& slave = cfg.lin_slave_node;
        const std::string diag_node = LinDbDiagNode(ldb, master, slave);
        const LinDiagTiming t = LinDbDiagTiming(ldb, diag_node);

        // Channel, Baudrate u16, Timebase, Jitter u16, Mode, Protocol, STmin, P2min, NAs, NCr (u16), SlaveNAD
        auto p = SysCmd(kSysSendLinCfg);
        Put8(p, ch);
        Put16(p, static_cast<uint16_t>(cfg.lin_baudrate));
        Put8(p, cfg.lin_timebase_ms);
        Put16(p, cfg.lin_jitter_us);
        Put8(p, master ? 0 : (listen_only ? 2 : 1));
        Put8(p, static_cast<uint8_t>(cfg.lin_protocol));
        Put16(p, t.st_min_ms);
        Put16(p, t.p2_min_ms);
        Put16(p, t.n_as_ms);
        Put16(p, t.n_cr_ms);
        Put8(p, LinDbNodeNad(ldb, diag_node));
        SendCmd(dev, p);
        std::this_thread::sleep_for(5ms);

        if (!listen_only)
        {
            int tables = static_cast<int>(ldb.schedule_tables.size());
            if (max_tables > 0 && tables > max_tables)
            {
                LogWarning(std::format("GrIP: LDF contains {} schedule tables but device supports only {}, truncating",
                                        tables, max_tables));
                tables = max_tables;
            }
            for (int ti = 0; ti < tables; ++ti)
            {
                LinSetTable(dev, ch, static_cast<uint8_t>(ti));
                std::this_thread::sleep_for(2ms);
                for (const auto& e : ldb.schedule_tables[static_cast<std::size_t>(ti)].entries)
                {
                    if (!master && e.publisher_name != slave)
                    {
                        continue;
                    }
                    const bool rx = master ? e.is_master_publisher : e.publisher_name == slave;
                    const uint8_t dlc = std::min<uint8_t>(e.dlc, 8);
                    // Channel, ID, DLC, Direction (0 = we publish), Delay, Flags, Time u32, Data[8]
                    auto f = SysCmd(kSysAddLinFrame);
                    Put8(f, ch);
                    Put8(f, e.frame_id);
                    Put8(f, dlc);
                    Put8(f, rx ? 0 : 1);
                    Put8(f, e.delay_ms);
                    Put8(f, e.is_sporadic ? kLinFlagSporadic : 0);
                    Put32(f, 0);
                    std::array<uint8_t, 8> data{};
                    if (auto it = cfg.lin_frame_defaults.find(e.frame_id); it != cfg.lin_frame_defaults.end())
                    {
                        std::copy_n(it->second.begin(), std::min<std::size_t>(it->second.size(), dlc), data.begin());
                    }
                    for (uint8_t b : data)
                    {
                        Put8(f, b);
                    }
                    SendCmd(dev, f);
                }
            }
            LinSetTable(dev, ch, cfg.lin_schedule_table_index);
            std::this_thread::sleep_for(2ms);
        }
    }
    else
    {
        LogError(std::format("GrIP: cannot load LDF {}: {}", cfg.lin_ldf_path, ldb.last_error));
    }
    std::this_thread::sleep_for(10ms);
    LinEnable(dev, ch, true);
}

// ---------------------------------------------------------------------------
// DriverOps
// ---------------------------------------------------------------------------

void GripEnumerate(std::vector<IfaceInfo>& out)
{
    for (const auto& port : SerialListPorts())
    {
        if (port.vid != kGripVid || port.pid != kGripPid)
        {
            continue;
        }
        // ponytail: first CANIL only (as the Qt driver); channel names are not per device; port->device map when a second CANIL shows up (T52b5).
        grip_port = port.name;
        auto dev = g_device.lock();
        if (!dev || dev->port_name != port.name)
        {
            dev = GripDeviceOpen(port.name);
        }
        if (!dev)
        {
            return;
        }
        GripDeviceInfo info;
        {
            std::lock_guard lock(dev->mutex);
            if (!dev->info_received)
            {
                LogWarning(std::format("GrIP {}: no answer to the info request", port.name));
                return;
            }
            info = dev->info;
        }
        auto add = [&](std::string name, bool lin, bool fd, int ch) {
            IfaceInfo i{.name = std::move(name), .version = info.version, .bus_type = lin ? BusType::kLin : BusType::kCan};
            GripApplyCaps(i, lin, fd, GripRequestCaps(*dev, lin ? 1 : 0, static_cast<uint8_t>(ch), 50ms));
            out.push_back(std::move(i));
        };
        int n = 0;
        for (int i = 0; i < info.can; ++i, ++n)
        {
            add(std::format("CANIL-CAN{}", n), false, false, n);
        }
        for (int i = 0; i < info.canfd; ++i, ++n)
        {
            add(std::format("CANIL-CANFD{}", n), false, true, n);
        }
        for (int i = 0; i < info.lin; ++i)
        {
            add(std::format("CANIL-LIN{}", i), true, false, i);
        }
        return;
    }
}

bool GripOpen(Iface& iface, const IfaceConfig& cfg)
{
    const ChannelId id = ParseChannel(iface.info.name);
    auto dev = g_device.lock();
    if (!dev && !grip_port.empty())
    {
        dev = GripDeviceOpen(grip_port);
        g_device = dev;
    }
    if (!dev || id.ch < 0)
    {
        return false;
    }
    const auto ch = static_cast<uint8_t>(id.ch);
    int max_tables = 0;
    {
        std::lock_guard lock(dev->mutex);
        if (!RxQueue(*dev, id.lin, ch))
        {
            LogError(std::format("GrIP {}: device has no channel {}", dev->port_name, iface.info.name));
            return false;
        }
        max_tables = dev->info.lin_tables;
    }
    const uint32_t caps = GripRequestCaps(*dev, id.lin ? 1 : 0, ch, 50ms);
    if (id.lin)
    {
        OpenLin(*dev, ch, max_tables, cfg);
    }
    else
    {
        OpenCan(*dev, ch, caps, cfg);
    }
    auto c = std::make_unique<GripChannel>();
    c->dev = std::move(dev);
    c->ch = ch;
    c->lin = id.lin;
    IfaceSetImpl(iface, std::move(c));
    return true;
}

void GripClose(Iface& iface)
{
    auto& c = IfaceImpl<GripChannel>(iface);
    if (c.lin)
    {
        LinEnable(*c.dev, c.ch, false);
    }
    else
    {
        CanEnable(*c.dev, c.ch, false);
    }
}

bool GripSend(Iface& iface, const BusMessage& msg)
{
    auto& c = IfaceImpl<GripChannel>(iface);
    auto& dev = *c.dev;
    bool ok = false;
    if (c.lin)
    {
        // Channel, ID, Data[8]
        auto p = SysCmd(kSysSetLinData);
        Put8(p, c.ch);
        Put8(p, static_cast<uint8_t>(msg.id));
        for (int i = 0; i < 8; ++i)
        {
            Put8(p, i < msg.len ? msg.data[static_cast<std::size_t>(i)] : 0);
        }
        ok = SendCmd(dev, p);
    }
    else
    {
        const uint8_t len = std::min<uint8_t>(msg.len, 64);
        uint8_t flags = 0;
        flags |= HasFlag(msg, bus_flag::kExtended) ? kCanFlagExt : 0;
        flags |= HasFlag(msg, bus_flag::kFd) ? kCanFlagFd : 0;
        flags |= HasFlag(msg, bus_flag::kBrs) ? kCanFlagBrs : 0;
        flags |= HasFlag(msg, bus_flag::kRtr) ? kCanFlagRtr : 0;

        // FNV-1a over the key fields and the time: correlation token the device echoes back.
        uint32_t hash = 2166136261u;
        auto mix = [&](uint64_t v, int bytes) {
            for (int i = 0; i < bytes; ++i)
            {
                hash = (hash ^ static_cast<uint8_t>(v >> (8 * i))) * 16777619u;
            }
        };
        const auto sent = std::chrono::steady_clock::now();
        mix(c.ch, 1);
        mix(msg.id, 4);
        mix(len, 1);
        mix(flags, 1);
        mix(static_cast<uint64_t>(sent.time_since_epoch().count()), 8);

        // Channel, ID u32, DLC, Flags, ErrFlags, Time u32 (= hash), Data[len]
        auto p = SysCmd(kSysSendCanFrame);
        Put8(p, c.ch);
        Put32(p, msg.id);
        Put8(p, len);
        Put8(p, flags);
        Put8(p, 0);
        Put32(p, hash);
        for (int i = 0; i < len; ++i)
        {
            Put8(p, msg.data[static_cast<std::size_t>(i)]);
        }
        {
            BusMessage echo = msg;
            echo.flags |= bus_flag::kTx;
            echo.iface = iface.index;
            echo.ts_ns = NowNs();
            std::lock_guard lock(dev.mutex);
            dev.tx_pending.insert_or_assign(hash, GripTxPending{.ch = c.ch, .msg = echo, .sent = sent});
        }
        ok = SendCmd(dev, p);
    }
    if (!ok)
    {
        c.tx_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return ok;
}

int GripRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    auto& c = IfaceImpl<GripChannel>(iface);
    auto& dev = *c.dev;
    std::unique_lock lock(dev.mutex);
    dev.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        const auto* q = RxQueue(dev, c.lin, c.ch);
        return dev.failed || (q && !q->empty());
    });
    if (dev.failed)
    {
        return -1;
    }
    auto* q = RxQueue(dev, c.lin, c.ch);
    int n = 0;
    while (q && !q->empty() && n < max)
    {
        BusMessage& m = out[n++];
        m = q->front();
        q->pop_front();
        m.iface = iface.index;
        if (!HasFlag(m, bus_flag::kTx))
        {
            c.rx_frames.fetch_add(1, std::memory_order_relaxed);
        }
        else if (IsErrorFrame(m) && m.type == BusType::kCan)
        {
            c.tx_errors.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            c.tx_frames.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return n;
}

void GripStats(Iface& iface, IfaceStats& out)
{
    auto& c = IfaceImpl<GripChannel>(iface);
    auto& dev = *c.dev;
    uint8_t state = kGripCanOff;
    {
        std::lock_guard lock(dev.mutex);
        const auto& states = c.lin ? dev.lin_state : dev.can_state;
        if (c.ch < states.size())
        {
            state = states[c.ch];
        }
        if (!c.lin && c.ch < dev.can_rx_drops.size())
        {
            out.rx_overruns = dev.can_rx_drops[c.ch];
        }
    }
    switch (state)
    {
    case kGripCanActive:
        out.state = IfaceState::kOk;
        break;
    case kGripCanErrorWarning:
        out.state = IfaceState::kWarning;
        break;
    case kGripCanErrorPassive:
        out.state = IfaceState::kPassive;
        break;
    case kGripCanOff:
        out.state = IfaceState::kBusOff;
        break;
    case kGripCanStopped:
        out.state = IfaceState::kStopped;
        break;
    default:
        out.state = IfaceState::kUnknown;
        break;
    }
    out.rx_frames = c.rx_frames;
    out.tx_frames = c.tx_frames;
    out.tx_errors = c.tx_errors;
}

void GripLinSleepWakeup(Iface& iface, bool wakeup)
{
    auto& c = IfaceImpl<GripChannel>(iface);
    if (c.lin)
    {
        auto p = SysCmd(kSysLinSleepWakeup);
        Put8(p, c.ch);
        Put8(p, wakeup ? 1 : 0);
        SendCmd(*c.dev, p);
    }
}

void GripLinSetSchedule(Iface& iface, uint8_t table)
{
    auto& c = IfaceImpl<GripChannel>(iface);
    if (c.lin)
    {
        LinSetTable(*c.dev, c.ch, table);
    }
}

void GripLinDiagRequest(Iface& iface, uint8_t nad, std::span<const uint8_t> data)
{
    auto& c = IfaceImpl<GripChannel>(iface);
    if (!c.lin || data.empty() || data.size() > 250)
    {
        return;
    }
    // Channel, NAD, SID + request bytes; the firmware adds the PCI
    auto p = SysCmd(kSysLinDiagReq);
    Put8(p, c.ch);
    Put8(p, nad);
    for (uint8_t b : data)
    {
        Put8(p, b);
    }
    SendCmd(*c.dev, p);
}

} // namespace

// ---------------------------------------------------------------------------
// Codec
// ---------------------------------------------------------------------------

bool GripEncode(std::string& out, uint8_t msg_type, uint8_t ret, std::span<const uint8_t> payload)
{
    if (payload.size() > grip::kMaxPayload)
    {
        return false;
    }
    const auto len = static_cast<uint16_t>(payload.size());
    std::array<uint8_t, 8> hdr = {grip::kVersion, 0, msg_type, ret, static_cast<uint8_t>(len),
                                  static_cast<uint8_t>(len >> 8), 0, 0};
    hdr[7] = len > 0 ? grip::Crc8(payload) : 0;
    hdr[6] = grip::Crc8(std::span(hdr).first(6));
    out += static_cast<char>(kSoh);
    AppendHex(out, hdr);
    if (len > 0)
    {
        out += static_cast<char>(kSot);
        AppendHex(out, payload);
    }
    out += static_cast<char>(kEot);
    return true;
}

void GripParse(GripParser& p, std::span<const uint8_t> bytes)
{
    using State = GripParser::State;
    for (uint8_t c : bytes)
    {
        switch (p.state)
        {
        case State::kIdle:
            if (c == kSoh)
            {
                p.state = State::kHeader;
                p.count = 0;
            }
            break; // anything else (EOT, noise) is dropped

        case State::kHeader:
        {
            p.hex[p.count++] = static_cast<char>(c);
            if (p.count < 16)
            {
                break;
            }
            std::array<uint8_t, 8> h{};
            for (std::size_t i = 0; i < 8; ++i)
            {
                h[i] = static_cast<uint8_t>(std::max(slcan::FromHexNibble(p.hex[2 * i]), 0) << 4 |
                                            std::max(slcan::FromHexNibble(p.hex[2 * i + 1]), 0));
            }
            p.state = State::kIdle;
            if (h[0] != grip::kVersion || h[2] >= grip::kMsgMax)
            {
                break;
            }
            if (h[6] != grip::Crc8(std::span(h).first(6)))
            {
                ++p.crc_errors;
                break;
            }
            p.pkt = GripPacket{.msg_type = h[2], .length = Get16(h, 4)};
            p.crc_data = h[7];
            if (p.pkt.length > grip::kMaxPayload)
            {
                break;
            }
            if (p.pkt.msg_type == grip::kMsgResponse || p.pkt.msg_type == grip::kMsgSync ||
                p.pkt.msg_type == grip::kMsgError)
            {
                break; // acknowledgements of our own packets carry nothing we use
            }
            if (p.pkt.length == 0)
            {
                p.packets.push_back(p.pkt);
                break;
            }
            p.state = State::kWaitSot;
            break;
        }

        case State::kWaitSot:
            p.state = c == kSot ? State::kData : (c == kSoh ? State::kHeader : State::kIdle);
            p.count = 0;
            break;

        case State::kData:
        {
            p.hex[p.count % 2] = static_cast<char>(c);
            if (++p.count % 2 != 0)
            {
                break;
            }
            const int hi = slcan::FromHexNibble(p.hex[0]);
            const int lo = slcan::FromHexNibble(p.hex[1]);
            if (hi < 0 || lo < 0)
            {
                p.acks.push_back(grip::kRetWrongParam);
                p.state = State::kIdle;
                break;
            }
            const std::size_t i = p.count / 2 - 1;
            p.pkt.data[i] = static_cast<uint8_t>(hi << 4 | lo);
            if (i + 1 < p.pkt.length)
            {
                break;
            }
            p.state = State::kIdle;
            if (grip::Crc8(std::span(p.pkt.data).first(p.pkt.length)) != p.crc_data)
            {
                ++p.crc_errors;
                break;
            }
            p.packets.push_back(p.pkt);
            if (p.pkt.msg_type != grip::kMsgDataNoResponse)
            {
                p.acks.push_back(grip::kRetOk);
            }
            break;
        }
        }
    }
}

// ---------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------

std::shared_ptr<GripDevice> GripDeviceOpen(const std::string& port_name)
{
    std::shared_ptr<GripDevice> dev(new GripDevice, [](GripDevice* d) {
        d->worker = {};
        SerialClose(d->port);
        delete d;
    });
    dev->port_name = port_name;
    if (!SerialOpen(dev->port, port_name, kGripBaud))
    {
        LogError(std::format("GrIP: {}", dev->port.error));
        return nullptr;
    }
    // Stale bytes of a previous session would only produce framing noise.
    SerialClear(dev->port);
    dev->worker = std::jthread(Worker, std::ref(*dev), std::weak_ptr<GripDevice>(dev));

    SendCmd(*dev, SysCmd(kSysReportInfo));
    std::unique_lock lock(dev->mutex);
    dev->cv.wait_for(lock, 200ms, [&] { return dev->info_received || dev->failed; });
    return dev;
}

uint32_t GripRequestCaps(GripDevice& dev, uint8_t bus_type, uint8_t ch, std::chrono::milliseconds timeout)
{
    const auto key = static_cast<uint16_t>(bus_type << 8 | ch);
    uint32_t known = 0;
    {
        std::lock_guard lock(dev.mutex);
        if (auto it = dev.caps.find(key); it != dev.caps.end())
        {
            known = it->second;
            dev.caps.erase(it); // wait for a fresh answer below
        }
    }
    auto p = SysCmd(kSysGetChannelCaps);
    Put8(p, bus_type);
    Put8(p, ch);
    Put32(p, 0);
    SendCmd(dev, p);

    std::unique_lock lock(dev.mutex);
    dev.cv.wait_for(lock, timeout, [&] { return dev.failed || dev.caps.contains(key); });
    if (auto it = dev.caps.find(key); it != dev.caps.end())
    {
        return it->second;
    }
    dev.caps[key] = known;   // no answer: keep the previous bits
    return known;
}

void GripAttach(Tasks& tasks, std::deque<Iface>& ifaces)
{
    g_tasks = &tasks;
    g_ifaces = &ifaces;
}

std::shared_ptr<GripDevice> GripOpenDevice()
{
    return g_device.lock();
}

void GripGpioConfig(GripDevice& dev, bool enable, uint8_t cycle_ms, uint16_t dir_mask)
{
    auto p = SysCmd(kSysSendGpioCfg, enable ? 1 : 0);
    Put8(p, cycle_ms);
    Put16(p, dir_mask);
    SendCmd(dev, p);
}

void GripGpioOutput(GripDevice& dev, uint16_t mask)
{
    auto p = SysCmd(kSysSetGpioOutput);
    Put16(p, mask);
    SendCmd(dev, p);
}

void GripApplyCaps(IfaceInfo& info, bool lin, bool fd_channel, uint32_t caps)
{
    info.bitrates.clear();
    if (lin)
    {
        info.details = "CANIL with LIN support";
        info.capabilities = 0;
        info.capabilities |= (caps & grip_cap::kLinModeMaster) ? iface_cap::kLinMaster : 0;
        info.capabilities |= (caps & grip_cap::kLinModeSlave) ? iface_cap::kLinSlave : 0;
        return;
    }
    const bool fd = caps != 0 ? (caps & grip_cap::kCanFd) != 0 : fd_channel;
    info.details = (caps & grip_cap::kCanFd) ? "CANIL with CANFD support" : "CANIL with standard CAN support";
    if (caps == 0)
    {
        info.capabilities = iface_cap::kAutoRestart | iface_cap::kListenOnly | (fd ? iface_cap::kCanfd : 0);
    }
    else
    {
        info.capabilities = 0;
        info.capabilities |= (caps & grip_cap::kCanListenOnly) ? iface_cap::kListenOnly : 0;
        info.capabilities |= (caps & grip_cap::kCanAbom) ? iface_cap::kAutoRestart : 0;
        info.capabilities |= fd ? iface_cap::kCanfd : 0;
    }

    struct Rate
    {
        unsigned rate;
        uint32_t cap;   // 0: no firmware bit, only offered while the caps are unknown
    };
    static constexpr Rate kRates[] = {
        {10000, grip_cap::kCanBaud10k},   {20000, grip_cap::kCanBaud20k},   {50000, grip_cap::kCanBaud50k},
        {100000, grip_cap::kCanBaud100k}, {125000, grip_cap::kCanBaud125k}, {250000, grip_cap::kCanBaud250k},
        {500000, grip_cap::kCanBaud500k}, {800000, 0},                       {1000000, grip_cap::kCanBaud1m},
    };
    for (const auto& r : kRates)
    {
        if (caps != 0 && (r.cap == 0 || !(caps & r.cap)))
        {
            continue;
        }
        if (!fd)
        {
            info.bitrates.push_back({.bitrate = r.rate});
            continue;
        }
        for (unsigned data : {2000000u, 5000000u})
        {
            info.bitrates.push_back({.bitrate = r.rate, .bitrate_fd = data, .sample_point = 875, .sample_point_fd = 750});
        }
    }
}

extern const DriverOps kGripDriver = {
    .name = "GrIP-CANIL",
    .enumerate = GripEnumerate,
    .open = GripOpen,
    .close = GripClose,
    .send = GripSend,
    .read = GripRead,
    .stats = GripStats,
    .lin_sleep_wakeup = GripLinSleepWakeup,
    .lin_set_schedule = GripLinSetSchedule,
    .lin_diag_request = GripLinDiagRequest,
};
