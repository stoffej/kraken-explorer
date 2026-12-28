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
    for (uint8_t byte : bytes)
    {
        out += slcan::HexNibble(byte >> 4);
        out += slcan::HexNibble(byte & 0x0F);
    }
}

uint16_t Get16(std::span<const uint8_t> data, std::size_t offset) noexcept
{
    return static_cast<uint16_t>(data[offset] | data[offset + 1] << 8);
}

uint32_t Get32(std::span<const uint8_t> data, std::size_t offset) noexcept
{
    return static_cast<uint32_t>(data[offset]) | static_cast<uint32_t>(data[offset + 1]) << 8 | static_cast<uint32_t>(data[offset + 2]) << 16 |
           static_cast<uint32_t>(data[offset + 3]) << 24;
}

// System command payload: 4-byte header {version, command, length, data} + fields.
struct Payload
{
    std::array<uint8_t, grip::kMaxPayload> b{};
    std::size_t n = 0;
};

Payload SysCmd(uint8_t cmd, uint8_t data = 0)
{
    Payload payload;
    payload.b[0] = kSysHeaderVersion;
    payload.b[1] = cmd;
    payload.b[3] = data;
    payload.n = 4;
    return payload;
}

void Put8(Payload& payload, uint8_t value) noexcept
{
    if (payload.n < payload.b.size())
    {
        payload.b[payload.n++] = value;
    }
}

void Put16(Payload& payload, uint16_t value) noexcept
{
    Put8(payload, static_cast<uint8_t>(value));
    Put8(payload, static_cast<uint8_t>(value >> 8));
}

void Put32(Payload& payload, uint32_t value) noexcept
{
    Put16(payload, static_cast<uint16_t>(value));
    Put16(payload, static_cast<uint16_t>(value >> 16));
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

bool SendCmd(GripDevice& dev, Payload payload)
{
    payload.b[2] = static_cast<uint8_t>(payload.n - 4); // length of the fields after the header
    return WritePacket(dev, grip::kMsgSystemCmd, grip::kRetOk, std::span(payload.b.data(), payload.n));
}

uint16_t ErrorBits(uint8_t error_flags) noexcept
{
    uint16_t errors = 0;
    errors |= (error_flags & 0x01) ? bus_error::kStuff : 0;
    errors |= (error_flags & 0x02) ? bus_error::kForm : 0;
    errors |= (error_flags & 0x04) ? bus_error::kAck : 0;
    errors |= (error_flags & 0x18) ? bus_error::kBit : 0;   // bit recessive / dominant
    errors |= (error_flags & 0x20) ? bus_error::kCrc : 0;
    errors |= (error_flags & 0x40) ? bus_error::kGeneric : 0;
    return static_cast<uint16_t>(errors);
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
std::deque<BusMessage>* RxQueue(GripDevice& dev, bool lin, uint8_t channel)
{
    auto& queues = lin ? dev.lin_rx : dev.can_rx;
    return channel < queues.size() ? &queues[channel] : nullptr;
}

// ---------------------------------------------------------------------------
// Worker: packets from the device (caller holds dev.mutex)
// ---------------------------------------------------------------------------

void ProcessInfo(GripDevice& dev, std::span<const uint8_t> d)
{
    auto& grip_device_info = dev.info;
    const auto date = reinterpret_cast<const char*>(d.data() + 14);
    grip_device_info.version = std::format("{}.{}-<{}>", d[4], d[5], std::string_view(date, strnlen(date, 128)));
    grip_device_info.can = d[7];
    grip_device_info.canfd = d[8];
    grip_device_info.lin = d[9];
    grip_device_info.lin_tables = d[12];
    const auto can = static_cast<std::size_t>(grip_device_info.can + grip_device_info.canfd);
    const auto lin = static_cast<std::size_t>(grip_device_info.lin);
    dev.can_rx.assign(can, {});
    dev.can_enabled.assign(can, false);
    dev.can_state.assign(can, kGripCanOff);
    dev.can_rx_drops.assign(can, 0);
    dev.lin_rx.assign(lin, {});
    dev.lin_enabled.assign(lin, false);
    dev.lin_state.assign(lin, kGripCanOff);
    dev.info_received = true;
}

void ProcessCanFrame(GripDevice& dev, std::span<const uint8_t> d, int64_t timestamp_ns)
{
    // Channel, ID u32, DLC (bytes), Flags, ErrFlags, Time u32, Data[64]
    const uint8_t channel = d[4];
    const uint8_t flags = d[10];
    BusMessage message{.id = Get32(d, 5), .errors = ErrorBits(d[11]), .type = BusType::kCan, .ts_ns = timestamp_ns};
    message.flags |= (flags & kCanFlagExt) ? bus_flag::kExtended : 0;
    message.flags |= (flags & kCanFlagFd) ? bus_flag::kFd : 0;
    message.flags |= (flags & kCanFlagRtr) ? bus_flag::kRtr : 0;
    message.flags |= (flags & kCanFlagBrs) ? bus_flag::kBrs : 0;
    SetLength(message, d[9]);
    std::copy_n(d.begin() + 16, message.len, message.data.begin());
    if (channel < dev.can_enabled.size() && dev.can_enabled[channel])
    {
        dev.can_rx[channel].push_back(message);
    }
}

void ProcessLinFrame(GripDevice& dev, std::span<const uint8_t> d, int64_t timestamp_ns)
{
    // Channel, ID, DLC, Direction (1 = subscriber response / RX), Delay, Flags, Time u32, Data[8]
    const uint8_t channel = d[4];
    const uint8_t flags = d[9];
    BusMessage message{.id = d[5], .type = BusType::kLin, .ts_ns = timestamp_ns};
    if (flags & (kLinFlagSleep | kLinFlagWakeup))
    {
        message.flags |= (flags & kLinFlagSleep) ? bus_flag::kLinSleep : 0;
        message.flags |= (flags & kLinFlagWakeup) ? bus_flag::kLinWakeup : 0;
    }
    else if (!(flags & kLinFlagResponded))
    {
        message.errors = bus_error::kLinNotResponded;
    }
    else if (!(flags & kLinFlagValidChecksum))
    {
        message.errors = bus_error::kLinChecksumError;
    }
    message.flags |= d[7] == 1 ? 0 : bus_flag::kTx;
    SetLength(message, std::min<int>(d[6], 8));
    std::copy_n(d.begin() + 14, message.len, message.data.begin());
    if (channel < dev.lin_enabled.size() && dev.lin_enabled[channel])
    {
        dev.lin_rx[channel].push_back(message);
    }
}

void PostGpio(const std::weak_ptr<GripDevice>& self, std::span<const uint8_t> data)
{
    if (!g_tasks)
    {
        return;
    }
    GripGpio grip_gpio{.pins = Get16(data, 4)};
    for (int i = 0; i < kGripGpioAnalogPins; ++i)
    {
        grip_gpio.mv[static_cast<std::size_t>(i)] = Get16(data, 6 + 2 * static_cast<std::size_t>(i));
    }
    TasksPost(*g_tasks, [self, grip_gpio](App&) {
        if (auto dev = self.lock())
        {
            dev->gpio = {.pins = grip_gpio.pins, .mv = grip_gpio.mv, .reports = dev->gpio.reports + 1};
        }
    });
}

// Channel capabilities that change after enumerate (or arrive late) update the Iface info.
void PostCaps(bool lin, uint8_t channel, uint32_t caps)
{
    if (!g_tasks)
    {
        return;
    }
    TasksPost(*g_tasks, [lin, channel, caps](App&) {
        for (auto& iface : *g_ifaces)
        {
            const ChannelId id = ParseChannel(iface.info.name);
            if (iface.ops == &kGripDriver && id.lin == lin && id.ch == channel)
            {
                GripApplyCaps(iface.info, lin, id.fd, caps);
            }
        }
    });
}

void ProcessPacket(GripDevice& dev, const GripPacket& pkt, int64_t timestamp_ns, const std::weak_ptr<GripDevice>& self)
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
        ProcessCanFrame(dev, d, timestamp_ns);
        break;
    case kDataLinMsg:
        ProcessLinFrame(dev, d, timestamp_ns);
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
            auto& grip_tx_pending = it->second;
            grip_tx_pending.msg.errors = ErrorBits(d[3]);
            if (grip_tx_pending.ch < dev.can_rx.size())
            {
                dev.can_rx[grip_tx_pending.ch].push_back(grip_tx_pending.msg);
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
        auto& grip_tx_pending = it->second;
        const auto age = now - grip_tx_pending.sent;
        if (age >= 5s)
        {
            it = dev.tx_pending.erase(it);
            continue;
        }
        if (age >= 1s && !grip_tx_pending.error_reported)
        {
            grip_tx_pending.error_reported = true;
            BusMessage message = grip_tx_pending.msg;
            message.errors |= bus_error::kTxTimeout;
            if (grip_tx_pending.ch < dev.can_rx.size())
            {
                dev.can_rx[grip_tx_pending.ch].push_back(message);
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
        const long bytes_read = SerialRead(dev.port, buf.data(), buf.size(), 20ms);
        if (bytes_read < 0)
        {
            LogError(std::format("GrIP {}: {}", dev.port_name, dev.port.error));
            std::lock_guard lock(dev.mutex);
            dev.failed = true;
            dev.cv.notify_all();
            return;
        }
        const int64_t timestamp_ns = NowNs();
        GripParse(parser, std::span(buf.data(), static_cast<std::size_t>(bytes_read)));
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
            ProcessPacket(dev, pkt, timestamp_ns, self);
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

void CanEnable(GripDevice& dev, uint8_t channel, bool enable)
{
    auto payload = SysCmd(kSysStartCan);
    {
        std::lock_guard lock(dev.mutex);
        if (channel >= dev.can_enabled.size())
        {
            return;
        }
        dev.can_enabled[channel] = enable;
        if (!enable)
        {
            dev.can_rx[channel].clear();
        }
        // The firmware takes the state of both channels at once.
        Put8(payload, dev.can_enabled.size() > 0 && dev.can_enabled[0]);
        Put8(payload, dev.can_enabled.size() > 1 && dev.can_enabled[1]);
    }
    SendCmd(dev, payload);
}

void LinEnable(GripDevice& dev, uint8_t channel, bool enable)
{
    {
        std::lock_guard lock(dev.mutex);
        if (channel >= dev.lin_enabled.size())
        {
            return;
        }
        dev.lin_enabled[channel] = enable;
        if (!enable)
        {
            dev.lin_rx[channel].clear();
        }
    }
    auto payload = SysCmd(kSysStartLin);
    Put8(payload, channel);
    Put8(payload, enable);
    SendCmd(dev, payload);
}

void LinSetTable(GripDevice& dev, uint8_t channel, uint8_t table)
{
    auto payload = SysCmd(kSysLinSetTable);
    Put8(payload, channel);
    Put8(payload, table);
    SendCmd(dev, payload);
}

void OpenCan(GripDevice& dev, uint8_t channel, uint32_t caps, const IfaceConfig& cfg)
{
    CanEnable(dev, channel, false);
    std::this_thread::sleep_for(2ms);

    const uint32_t baud = cfg.is_custom_bitrate ? cfg.custom_bitrate : cfg.bitrate;
    const uint32_t arb = baud > 0 ? baud : 500000;
    const bool fd = (caps & grip_cap::kCanFd) != 0;
    auto payload = SysCmd(fd ? kSysSendCanfdCfg : kSysSendCanCfg);
    Put8(payload, channel);
    Put32(payload, arb);
    if (fd)
    {
        const uint32_t data = cfg.is_custom_fd_bitrate ? cfg.custom_fd_bitrate : cfg.fd_bitrate;
        Put32(payload, data > 0 ? data : arb);
    }
    Put8(payload, 1);   // TX echo: TX frames come back through the 209 echo report
    Put8(payload, cfg.auto_restart);
    Put8(payload, cfg.listen_only);
    SendCmd(dev, payload);

    std::this_thread::sleep_for(20ms);
    CanEnable(dev, channel, true);
}

void OpenLin(GripDevice& dev, uint8_t channel, int max_tables, const IfaceConfig& cfg)
{
    LinEnable(dev, channel, false);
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
        const LinDiagTiming lin_diag_timing = LinDbDiagTiming(ldb, diag_node);

        // Channel, Baudrate u16, Timebase, Jitter u16, Mode, Protocol, STmin, P2min, NAs, NCr (u16), SlaveNAD
        auto p = SysCmd(kSysSendLinCfg);
        Put8(p, channel);
        Put16(p, static_cast<uint16_t>(cfg.lin_baudrate));
        Put8(p, cfg.lin_timebase_ms);
        Put16(p, cfg.lin_jitter_us);
        Put8(p, master ? 0 : (listen_only ? 2 : 1));
        Put8(p, static_cast<uint8_t>(cfg.lin_protocol));
        Put16(p, lin_diag_timing.st_min_ms);
        Put16(p, lin_diag_timing.p2_min_ms);
        Put16(p, lin_diag_timing.n_as_ms);
        Put16(p, lin_diag_timing.n_cr_ms);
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
                LinSetTable(dev, channel, static_cast<uint8_t>(ti));
                std::this_thread::sleep_for(2ms);
                for (const auto& lin_schedule_entry : ldb.schedule_tables[static_cast<std::size_t>(ti)].entries)
                {
                    if (!master && lin_schedule_entry.publisher_name != slave)
                    {
                        continue;
                    }
                    const bool rx = master ? lin_schedule_entry.is_master_publisher : lin_schedule_entry.publisher_name == slave;
                    const uint8_t dlc = std::min<uint8_t>(lin_schedule_entry.dlc, 8);
                    // Channel, ID, DLC, Direction (0 = we publish), Delay, Flags, Time u32, Data[8]
                    auto payload = SysCmd(kSysAddLinFrame);
                    Put8(payload, channel);
                    Put8(payload, lin_schedule_entry.frame_id);
                    Put8(payload, dlc);
                    Put8(payload, rx ? 0 : 1);
                    Put8(payload, lin_schedule_entry.delay_ms);
                    Put8(payload, lin_schedule_entry.is_sporadic ? kLinFlagSporadic : 0);
                    Put32(payload, 0);
                    std::array<uint8_t, 8> data{};
                    if (auto it = cfg.lin_frame_defaults.find(lin_schedule_entry.frame_id); it != cfg.lin_frame_defaults.end())
                    {
                        std::copy_n(it->second.begin(), std::min<std::size_t>(it->second.size(), dlc), data.begin());
                    }
                    for (uint8_t byte : data)
                    {
                        Put8(payload, byte);
                    }
                    SendCmd(dev, payload);
                }
            }
            LinSetTable(dev, channel, cfg.lin_schedule_table_index);
            std::this_thread::sleep_for(2ms);
        }
    }
    else
    {
        LogError(std::format("GrIP: cannot load LDF {}: {}", cfg.lin_ldf_path, ldb.last_error));
    }
    std::this_thread::sleep_for(10ms);
    LinEnable(dev, channel, true);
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
        auto add = [&](std::string name, bool lin, bool fd, int channel) {
            IfaceInfo i{.name = std::move(name), .version = info.version, .bus_type = lin ? BusType::kLin : BusType::kCan};
            GripApplyCaps(i, lin, fd, GripRequestCaps(*dev, lin ? 1 : 0, static_cast<uint8_t>(channel), 50ms));
            out.push_back(std::move(i));
        };
        int can_index = 0;
        for (int i = 0; i < info.can; ++i, ++can_index)
        {
            add(std::format("CANIL-CAN{}", can_index), false, false, can_index);
        }
        for (int i = 0; i < info.canfd; ++i, ++can_index)
        {
            add(std::format("CANIL-CANFD{}", can_index), false, true, can_index);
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
    const auto channel = static_cast<uint8_t>(id.ch);
    int max_tables = 0;
    {
        std::lock_guard lock(dev->mutex);
        if (!RxQueue(*dev, id.lin, channel))
        {
            LogError(std::format("GrIP {}: device has no channel {}", dev->port_name, iface.info.name));
            return false;
        }
        max_tables = dev->info.lin_tables;
    }
    const uint32_t caps = GripRequestCaps(*dev, id.lin ? 1 : 0, channel, 50ms);
    if (id.lin)
    {
        OpenLin(*dev, channel, max_tables, cfg);
    }
    else
    {
        OpenCan(*dev, channel, caps, cfg);
    }
    auto grip_channel = std::make_unique<GripChannel>();
    grip_channel->dev = std::move(dev);
    grip_channel->ch = channel;
    grip_channel->lin = id.lin;
    IfaceSetImpl(iface, std::move(grip_channel));
    return true;
}

void GripClose(Iface& iface)
{
    auto& grip_channel = IfaceImpl<GripChannel>(iface);
    if (grip_channel.lin)
    {
        LinEnable(*grip_channel.dev, grip_channel.ch, false);
    }
    else
    {
        CanEnable(*grip_channel.dev, grip_channel.ch, false);
    }
}

bool GripSend(Iface& iface, const BusMessage& msg)
{
    auto& grip_channel = IfaceImpl<GripChannel>(iface);
    auto& dev = *grip_channel.dev;
    bool ok = false;
    if (grip_channel.lin)
    {
        // Channel, ID, Data[8]
        auto payload = SysCmd(kSysSetLinData);
        Put8(payload, grip_channel.ch);
        Put8(payload, static_cast<uint8_t>(msg.id));
        for (int i = 0; i < 8; ++i)
        {
            Put8(payload, i < msg.len ? msg.data[static_cast<std::size_t>(i)] : 0);
        }
        ok = SendCmd(dev, payload);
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
        auto mix = [&](uint64_t value, int bytes) {
            for (int i = 0; i < bytes; ++i)
            {
                hash = (hash ^ static_cast<uint8_t>(value >> (8 * i))) * 16777619u;
            }
        };
        const auto sent = std::chrono::steady_clock::now();
        mix(grip_channel.ch, 1);
        mix(msg.id, 4);
        mix(len, 1);
        mix(flags, 1);
        mix(static_cast<uint64_t>(sent.time_since_epoch().count()), 8);

        // Channel, ID u32, DLC, Flags, ErrFlags, Time u32 (= hash), Data[len]
        auto payload = SysCmd(kSysSendCanFrame);
        Put8(payload, grip_channel.ch);
        Put32(payload, msg.id);
        Put8(payload, len);
        Put8(payload, flags);
        Put8(payload, 0);
        Put32(payload, hash);
        for (int i = 0; i < len; ++i)
        {
            Put8(payload, msg.data[static_cast<std::size_t>(i)]);
        }
        {
            BusMessage echo = msg;
            echo.flags |= bus_flag::kTx;
            echo.iface = iface.index;
            echo.ts_ns = NowNs();
            std::lock_guard lock(dev.mutex);
            dev.tx_pending.insert_or_assign(hash, GripTxPending{.ch = grip_channel.ch, .msg = echo, .sent = sent});
        }
        ok = SendCmd(dev, payload);
    }
    if (!ok)
    {
        grip_channel.tx_errors.fetch_add(1, std::memory_order_relaxed);
    }
    return ok;
}

int GripRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    auto& grip_channel = IfaceImpl<GripChannel>(iface);
    auto& dev = *grip_channel.dev;
    std::unique_lock lock(dev.mutex);
    dev.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        const auto* queue = RxQueue(dev, grip_channel.lin, grip_channel.ch);
        return dev.failed || (queue && !queue->empty());
    });
    if (dev.failed)
    {
        return -1;
    }
    auto* queue = RxQueue(dev, grip_channel.lin, grip_channel.ch);
    int count = 0;
    while (queue && !queue->empty() && count < max)
    {
        BusMessage& message = out[count++];
        message = queue->front();
        queue->pop_front();
        message.iface = iface.index;
        if (!HasFlag(message, bus_flag::kTx))
        {
            grip_channel.rx_frames.fetch_add(1, std::memory_order_relaxed);
        }
        else if (IsErrorFrame(message) && message.type == BusType::kCan)
        {
            grip_channel.tx_errors.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            grip_channel.tx_frames.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return count;
}

void GripStats(Iface& iface, IfaceStats& out)
{
    auto& grip_channel = IfaceImpl<GripChannel>(iface);
    auto& dev = *grip_channel.dev;
    uint8_t state = kGripCanOff;
    {
        std::lock_guard lock(dev.mutex);
        const auto& states = grip_channel.lin ? dev.lin_state : dev.can_state;
        if (grip_channel.ch < states.size())
        {
            state = states[grip_channel.ch];
        }
        if (!grip_channel.lin && grip_channel.ch < dev.can_rx_drops.size())
        {
            out.rx_overruns = dev.can_rx_drops[grip_channel.ch];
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
    out.rx_frames = grip_channel.rx_frames;
    out.tx_frames = grip_channel.tx_frames;
    out.tx_errors = grip_channel.tx_errors;
}

void GripLinSleepWakeup(Iface& iface, bool wakeup)
{
    auto& grip_channel = IfaceImpl<GripChannel>(iface);
    if (grip_channel.lin)
    {
        auto payload = SysCmd(kSysLinSleepWakeup);
        Put8(payload, grip_channel.ch);
        Put8(payload, wakeup ? 1 : 0);
        SendCmd(*grip_channel.dev, payload);
    }
}

void GripLinSetSchedule(Iface& iface, uint8_t table)
{
    auto& grip_channel = IfaceImpl<GripChannel>(iface);
    if (grip_channel.lin)
    {
        LinSetTable(*grip_channel.dev, grip_channel.ch, table);
    }
}

void GripLinDiagRequest(Iface& iface, uint8_t nad, std::span<const uint8_t> data)
{
    auto& grip_channel = IfaceImpl<GripChannel>(iface);
    if (!grip_channel.lin || data.empty() || data.size() > 250)
    {
        return;
    }
    // Channel, NAD, SID + request bytes; the firmware adds the PCI
    auto payload = SysCmd(kSysLinDiagReq);
    Put8(payload, grip_channel.ch);
    Put8(payload, nad);
    for (uint8_t byte : data)
    {
        Put8(payload, byte);
    }
    SendCmd(*grip_channel.dev, payload);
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

void GripParse(GripParser& grip_parser, std::span<const uint8_t> bytes)
{
    using State = GripParser::State;
    for (uint8_t byte : bytes)
    {
        switch (grip_parser.state)
        {
        case State::kIdle:
            if (byte == kSoh)
            {
                grip_parser.state = State::kHeader;
                grip_parser.count = 0;
            }
            break; // anything else (EOT, noise) is dropped

        case State::kHeader:
        {
            grip_parser.hex[grip_parser.count++] = static_cast<char>(byte);
            if (grip_parser.count < 16)
            {
                break;
            }
            std::array<uint8_t, 8> header{};
            for (std::size_t i = 0; i < 8; ++i)
            {
                header[i] = static_cast<uint8_t>(std::max(slcan::FromHexNibble(grip_parser.hex[2 * i]), 0) << 4 |
                                            std::max(slcan::FromHexNibble(grip_parser.hex[2 * i + 1]), 0));
            }
            grip_parser.state = State::kIdle;
            if (header[0] != grip::kVersion || header[2] >= grip::kMsgMax)
            {
                break;
            }
            if (header[6] != grip::Crc8(std::span(header).first(6)))
            {
                ++grip_parser.crc_errors;
                break;
            }
            grip_parser.pkt = GripPacket{.msg_type = header[2], .length = Get16(header, 4)};
            grip_parser.crc_data = header[7];
            if (grip_parser.pkt.length > grip::kMaxPayload)
            {
                break;
            }
            if (grip_parser.pkt.msg_type == grip::kMsgResponse || grip_parser.pkt.msg_type == grip::kMsgSync ||
                grip_parser.pkt.msg_type == grip::kMsgError)
            {
                break; // acknowledgements of our own packets carry nothing we use
            }
            if (grip_parser.pkt.length == 0)
            {
                grip_parser.packets.push_back(grip_parser.pkt);
                break;
            }
            grip_parser.state = State::kWaitSot;
            break;
        }

        case State::kWaitSot:
            grip_parser.state = byte == kSot ? State::kData : (byte == kSoh ? State::kHeader : State::kIdle);
            grip_parser.count = 0;
            break;

        case State::kData:
        {
            grip_parser.hex[grip_parser.count % 2] = static_cast<char>(byte);
            if (++grip_parser.count % 2 != 0)
            {
                break;
            }
            const int high = slcan::FromHexNibble(grip_parser.hex[0]);
            const int low = slcan::FromHexNibble(grip_parser.hex[1]);
            if (high < 0 || low < 0)
            {
                grip_parser.acks.push_back(grip::kRetWrongParam);
                grip_parser.state = State::kIdle;
                break;
            }
            const std::size_t i = grip_parser.count / 2 - 1;
            grip_parser.pkt.data[i] = static_cast<uint8_t>(high << 4 | low);
            if (i + 1 < grip_parser.pkt.length)
            {
                break;
            }
            grip_parser.state = State::kIdle;
            if (grip::Crc8(std::span(grip_parser.pkt.data).first(grip_parser.pkt.length)) != grip_parser.crc_data)
            {
                ++grip_parser.crc_errors;
                break;
            }
            grip_parser.packets.push_back(grip_parser.pkt);
            if (grip_parser.pkt.msg_type != grip::kMsgDataNoResponse)
            {
                grip_parser.acks.push_back(grip::kRetOk);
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
    std::shared_ptr<GripDevice> dev(new GripDevice, [](GripDevice* device) {
        device->worker = {};
        SerialClose(device->port);
        delete device;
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

uint32_t GripRequestCaps(GripDevice& dev, uint8_t bus_type, uint8_t channel, std::chrono::milliseconds timeout)
{
    const auto key = static_cast<uint16_t>(bus_type << 8 | channel);
    uint32_t known = 0;
    {
        std::lock_guard lock(dev.mutex);
        if (auto it = dev.caps.find(key); it != dev.caps.end())
        {
            known = it->second;
            dev.caps.erase(it); // wait for a fresh answer below
        }
    }
    auto payload = SysCmd(kSysGetChannelCaps);
    Put8(payload, bus_type);
    Put8(payload, channel);
    Put32(payload, 0);
    SendCmd(dev, payload);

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
    auto payload = SysCmd(kSysSendGpioCfg, enable ? 1 : 0);
    Put8(payload, cycle_ms);
    Put16(payload, dir_mask);
    SendCmd(dev, payload);
}

void GripGpioOutput(GripDevice& dev, uint16_t mask)
{
    auto payload = SysCmd(kSysSetGpioOutput);
    Put16(payload, mask);
    SendCmd(dev, payload);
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
