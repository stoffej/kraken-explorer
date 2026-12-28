/*
  Copyright (c) 2022 Ethan Zonca
  Copyright (c) 2024 CANgaroo Contributors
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

// SLCAN (Lawicel ASCII) over core/serial: CANable 1.0/2.0 and WeAct Studio USB2CAN.
// Frame decoding lives in slcan_codec.h. send() writes the line directly; the TX
// report is handed back by read() once the device confirms it (bare CR, BEL = NACK),
// or right away for devices that send no confirmations.

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/log.h"
#include "core/serial.h"
#include "drivers/driver.h"
#include "drivers/slcan_codec.h"

namespace
{

using namespace std::chrono_literals;

constexpr int kPortBaud = 1000000; // USB CDC: ignored by the device, any valid value works

struct Slcan
{
    SerialPort port;
    bool no_confirm = false;   // set in open(), read-only afterwards
    std::string rx_line;       // listener thread only

    std::mutex tx_mutex;             // serialises writes and guards both queues
    std::deque<BusMessage> tx_wait;  // written, waiting for the device's CR / BEL
    std::deque<BusMessage> tx_done;  // written, report without confirmation (no_confirm)

    std::atomic<uint64_t> rx_frames{0};
    std::atomic<uint64_t> rx_errors{0};
    std::atomic<uint64_t> tx_frames{0};
    std::atomic<uint64_t> tx_errors{0};
    std::atomic<uint64_t> tx_dropped{0};
};

struct RateCmd
{
    unsigned bitrate;
    const char* cmd;
};

// Nominal bitrate -> 'S' command, FD data bitrate -> 'Y' command.
constexpr RateCmd kBitrateCmds[] = {
    {1000000, "S8"}, {800000, "S7"}, {500000, "S6"}, {250000, "S5"}, {125000, "S4"},
    {100000, "S3"},  {83333, "S9"},  {75000, "SA"},  {62500, "SB"},  {50000, "S2"},
    {33333, "SC"},   {20000, "S1"},  {10000, "S0"},  {5000, "SD"},
};
constexpr RateCmd kFdBitrateCmds[] = {
    {1000000, "Y1"}, {2000000, "Y2"}, {3000000, "Y3"}, {4000000, "Y4"}, {5000000, "Y5"},
};

struct Model
{
    uint16_t vid;
    uint16_t pid;
    const char* serial_prefix;   // nullptr = any
    bool canfd;
    bool weact;
    const char* details;
};

constexpr Model kModels[] = {
    {0xAD50, 0x60C4, nullptr, false, false, "CANable with standard CAN support"},
    {0x0403, 0x6015, nullptr, false, false, "CANable with standard CAN support"},
    {0x16D0, 0x117E, nullptr, true, false, "CANable with CANFD support"},
    {0x0483, 0x5740, "AAA", true, true, "WeAct Studio USB2CAN with CANFD support"},
};

std::vector<CanTiming> ModelBitrates(const Model& model)
{
    static constexpr unsigned kCanable[] = {10000, 20000, 50000, 83333, 100000, 125000, 250000, 500000, 800000, 1000000};
    static constexpr unsigned kCanableFd[] = {2000000, 5000000};
    static constexpr unsigned kWeact[] = {5000,   10000,  20000,  33333,  50000,  62500,  75000,
                                         83333,  100000, 125000, 250000, 500000, 800000, 1000000};
    static constexpr unsigned kWeactFd[] = {1000000, 2000000, 3000000, 4000000, 5000000};
    const std::span<const unsigned> bitrates = model.weact ? std::span<const unsigned>(kWeact) : kCanable;
    const std::span<const unsigned> fd_bitrates = model.weact ? std::span<const unsigned>(kWeactFd) : kCanableFd;
    std::vector<CanTiming> out;
    for (unsigned b : bitrates)
    {
        for (unsigned fd_bitrate : fd_bitrates)
        {
            out.push_back({.bitrate = b, .bitrate_fd = fd_bitrate, .sample_point = 875, .sample_point_fd = 750});
        }
    }
    return out;
}

void SlcanEnumerate(std::vector<IfaceInfo>& out)
{
    for (const auto& serial_port_info : SerialListPorts())
    {
        for (const auto& model : kModels)
        {
            if (serial_port_info.vid != model.vid || serial_port_info.pid != model.pid || (model.serial_prefix && !serial_port_info.serial.starts_with(model.serial_prefix)))
            {
                continue;
            }
            uint32_t caps = model.weact ? iface_cap::kListenOnly | iface_cap::kCustomBitrate | iface_cap::kCustomCanfdBitrate
                                    : iface_cap::kConfigOs | iface_cap::kAutoRestart | iface_cap::kListenOnly;
            if (model.canfd)
            {
                caps |= iface_cap::kCanfd;
            }
            // Workspaces store the bare port name ("ttyACM0", "COM3"), as the Qt version did.
            out.push_back({.name = std::filesystem::path(serial_port_info.name).filename().string(),
                           .details = model.details,
                           .version = {},
                           .bus_type = BusType::kCan,
                           .capabilities = caps,
                           .bitrates = ModelBitrates(model)});
            break;
        }
    }
}

std::string PortPath(const std::string& name)
{
#ifdef _WIN32
    return name; // "COM7"
#else
    return name.starts_with('/') ? name : "/dev/" + name;
#endif
}

void WriteCmd(Slcan& slcan, std::string_view cmd)
{
    std::string line(cmd);
    line += '\r';
    SerialWrite(slcan.port, line.data(), line.size());
}

// Reads until '\r' or the timeout; returns the line without it.
std::string ReadReply(Slcan& slcan, std::chrono::milliseconds timeout)
{
    std::string reply;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    char byte = 0;
    while (std::chrono::steady_clock::now() < deadline)
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (SerialRead(slcan.port, &byte, 1, std::max(left, 1ms)) != 1 || byte == '\r')
        {
            break;
        }
        reply += byte;
    }
    return reply;
}

void WriteRate(Slcan& slcan, char prefix, bool custom, uint32_t custom_value, unsigned bitrate, std::span<const RateCmd> table,
                const char* fallback)
{
    if (custom)
    {
        WriteCmd(slcan, std::format("{}{:06X}", prefix, custom_value & 0xFFFFFF));
        return;
    }
    for (const auto& entry : table)
    {
        if (entry.bitrate == bitrate)
        {
            WriteCmd(slcan, entry.cmd);
            return;
        }
    }
    WriteCmd(slcan, fallback);
}

bool SlcanOpen(Iface& iface, const IfaceConfig& config)
{
    auto slcan = std::make_unique<Slcan>();
    const std::string path = PortPath(iface.info.name);
    if (!SerialOpen(slcan->port, path, kPortBaud))
    {
        LogError(std::format("SLCAN: failed to open {}: {}", path, slcan->port.error));
        return false;
    }
    SerialClear(slcan->port);

    // Close any open channel; a device in confirm mode answers with CR (or BEL).
    WriteCmd(*slcan, "C");
    char buf[64];
    slcan->no_confirm = SerialRead(slcan->port, buf, sizeof(buf), 50ms) <= 0;

    SerialClear(slcan->port);
    WriteCmd(*slcan, "V");
    iface.info.version = ReadReply(*slcan, 50ms);

    WriteRate(*slcan, 'S', config.is_custom_bitrate, config.custom_bitrate, config.bitrate, kBitrateCmds, "S6");
    if (iface.info.capabilities & iface_cap::kCanfd)
    {
        WriteRate(*slcan, 'Y', config.is_custom_fd_bitrate, config.custom_fd_bitrate, config.fd_bitrate, kFdBitrateCmds,
                   "Y2");
    }
    WriteCmd(*slcan, config.listen_only ? "M1" : "M0");
    WriteCmd(*slcan, "O");
    // Discard the replies to the setup commands.
    while (SerialRead(slcan->port, buf, sizeof(buf), 10ms) > 0)
    {
    }
    IfaceSetImpl(iface, std::move(slcan));
    return true;
}

void SlcanClose(Iface& iface)
{
    auto* slcan = static_cast<Slcan*>(iface.impl.get());
    if (!slcan || !SerialIsOpen(slcan->port))
    {
        return;
    }
    WriteCmd(*slcan, "C");
    char buf[64];
    (void)SerialRead(slcan->port, buf, sizeof(buf), 20ms);
    SerialClear(slcan->port);
    SerialClose(slcan->port);
}

// SLCAN line incl. the trailing CR; empty if the frame cannot be expressed.
std::string EncodeFrame(const BusMessage& msg)
{
    const bool ext = HasFlag(msg, bus_flag::kExtended);
    const bool fd = HasFlag(msg, bus_flag::kFd);
    const bool rtr = HasFlag(msg, bus_flag::kRtr);
    if (msg.len > kBusMaxDataBytes || (fd && rtr) || (!fd && msg.len > 8))
    {
        return {};
    }
    char type = 't';
    if (fd)
    {
        type = HasFlag(msg, bus_flag::kBrs) ? 'b' : 'd';
    }
    else if (rtr)
    {
        type = 'r';
    }
    if (ext)
    {
        type = static_cast<char>(type - 'a' + 'A'); // same letters ParseFrameLine() reads
    }
    const int id_len = ext ? slcan::kExtIdLen : slcan::kStdIdLen;
    std::string line(1, type);
    uint32_t id = CanId(msg);
    line.resize(1 + id_len);
    for (int i = id_len; i >= 1; --i, id >>= 4)
    {
        line[i] = slcan::HexNibble(static_cast<uint8_t>(id & 0xF));
    }
    const uint8_t dlc = BusLengthToDlc(msg.len);
    line += slcan::HexNibble(dlc);
    if (!rtr)
    {
        for (int i = 0; i < kBusDlcLengths[dlc]; ++i) // FD lengths round up, data is zero-padded
        {
            line += slcan::HexNibble(msg.data[i] >> 4);
            line += slcan::HexNibble(msg.data[i] & 0xF);
        }
    }
    line += '\r';
    return line;
}

bool SlcanSend(Iface& iface, const BusMessage& msg)
{
    auto& slcan = IfaceImpl<Slcan>(iface);
    const std::string line = EncodeFrame(msg);
    if (line.empty())
    {
        ++slcan.tx_dropped;
        return false;
    }
    // Held across the write so a confirmation can never overtake the queue entry.
    std::scoped_lock lock(slcan.tx_mutex);
    if (!SerialWrite(slcan.port, line.data(), line.size()))
    {
        ++slcan.tx_errors;
        ++slcan.tx_dropped;
        LogError(std::format("SLCAN: error writing to {}: {}", iface.info.name, slcan.port.error));
        return false;
    }
    BusMessage tx = msg;
    tx.flags |= bus_flag::kTx;
    tx.iface = iface.index;
    (slcan.no_confirm ? slcan.tx_done : slcan.tx_wait).push_back(tx);
    return true;
}

// Moves the oldest unconfirmed TX frame to out (ACK) or counts it failed (NACK).
void ConfirmTx(Slcan& slcan, BusMessage* out, int& count, bool ok)
{
    std::scoped_lock lock(slcan.tx_mutex);
    if (slcan.tx_wait.empty())
    {
        return; // reply to a setup command
    }
    BusMessage tx = slcan.tx_wait.front();
    slcan.tx_wait.pop_front();
    if (!ok)
    {
        ++slcan.tx_errors;
        return;
    }
    tx.ts_ns = NowNs();
    out[count++] = tx;
    ++slcan.tx_frames;
}

int SlcanRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    auto& s = IfaceImpl<Slcan>(iface);
    int count = 0;
    {
        std::scoped_lock lock(s.tx_mutex);
        const int64_t timestamp_ns = NowNs();
        for (; count < max && !s.tx_done.empty(); ++count)
        {
            out[count] = s.tx_done.front();
            out[count].ts_ns = timestamp_ns;
            s.tx_done.pop_front();
            ++s.tx_frames;
        }
    }
    if (count == max)
    {
        return count;
    }

    // Every byte completes at most one frame, so max - n bytes can never overflow out.
    char buf[4096];
    const auto want = std::min<std::size_t>(sizeof(buf), static_cast<std::size_t>(max - count));
    const long got = SerialRead(s.port, buf, want, std::chrono::milliseconds(count > 0 ? 0 : timeout_ms));
    if (got < 0)
    {
        LogError(std::format("SLCAN: {} lost: {}", iface.info.name, s.port.error));
        return -1;
    }
    const int64_t timestamp_ns = NowNs();
    for (long i = 0; i < got; ++i)
    {
        const char byte = buf[i];
        if (byte == '\r')
        {
            if (s.rx_line.empty())
            {
                if (!s.no_confirm)
                {
                    ConfirmTx(s, out, count, true);
                }
            }
            else if (BusMessage msg; slcan::ParseFrameLine(s.rx_line, msg))
            {
                msg.iface = iface.index;
                msg.ts_ns = timestamp_ns;
                out[count++] = msg;
                ++s.rx_frames;
            }
            else
            {
                ++s.rx_errors;
            }
            s.rx_line.clear();
        }
        else if (byte == '\x07')
        {
            if (!s.rx_line.empty())
            {
                ++s.rx_errors; // partial RX line discarded
            }
            else if (!s.no_confirm)
            {
                ConfirmTx(s, out, count, false);
            }
            s.rx_line.clear();
        }
        else if (s.rx_line.size() < 256) // longest valid line: B + 8 id + dlc + 128 data
        {
            s.rx_line += byte;
        }
    }
    return count;
}

void SlcanStats(Iface& iface, IfaceStats& out)
{
    auto& slcan = IfaceImpl<Slcan>(iface);
    out.state = IfaceState::kOk;
    out.rx_frames = slcan.rx_frames;
    out.rx_errors = slcan.rx_errors;
    out.tx_frames = slcan.tx_frames;
    out.tx_errors = slcan.tx_errors;
    out.tx_dropped = slcan.tx_dropped;
}

} // namespace

extern const DriverOps kSlcanDriver = {
    .name = "SLCAN",
    .enumerate = SlcanEnumerate,
    .open = SlcanOpen,
    .close = SlcanClose,
    .send = SlcanSend,
    .read = SlcanRead,
    .stats = SlcanStats,
};
