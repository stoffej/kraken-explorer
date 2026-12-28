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

// PEAK PCAN adapters on Windows through PCAN-Basic (PCANBasic.dll of the PEAK driver package), and
// on macOS through MacCAN's libPCBUSB (PEAK's endorsed macOS library, same API), loaded at run
// time like CANlib in kvaser.cpp: nothing of PEAK's is needed to build or package.
// The declarations below are PCAN-Basic's public, stable API (PCANBasic.h), only what is used.
// On Linux the kernel's peak_usb driver makes the same adapters SocketCAN interfaces.
// A channel that reports FEATURE_FD_CAPABLE opens through CAN_InitializeFD and then speaks
// CAN_ReadFD / CAN_WriteFD only (PCAN-Basic refuses the classic calls on it); classic frames pass
// through the same calls.
// ponytail: the FD path is written against the PCAN-Basic documentation and has not seen a
// PCAN-USB FD yet; bit timing assumes the 80 MHz clock every PEAK FD adapter offers.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "core/log.h"
#include "drivers/driver.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define PCAN_API __stdcall
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/select.h>
#include <unistd.h>
#define PCAN_API
#endif

namespace
{

using PcanHandle = uint16_t;
using PcanStatus = uint32_t;

constexpr PcanStatus kPcanOk = 0;
constexpr PcanStatus kPcanBusLight = 0x4;
constexpr PcanStatus kPcanBusHeavy = 0x8;       // error warning
constexpr PcanStatus kPcanBusOff = 0x10;
constexpr PcanStatus kPcanQueueEmpty = 0x20;
constexpr PcanStatus kPcanBusPassive = 0x40000;
constexpr PcanStatus kPcanIllHandle = 0x1C00;   // mask: hardware, net or client handle invalid
constexpr PcanStatus kPcanNotInitialized = 0x4000000;
#ifdef __APPLE__
// libPCBUSB adds the bus state to the result of a read that did return a frame.
constexpr PcanStatus kPcanReadBusState = kPcanBusLight | kPcanBusHeavy | kPcanBusOff | kPcanBusPassive;
#else
constexpr PcanStatus kPcanReadBusState = 0;
#endif

constexpr uint8_t kPcanReceiveEvent = 0x03;
constexpr uint8_t kPcanListenOnly = 0x08;
constexpr uint8_t kPcanChannelCondition = 0x0D;
constexpr uint8_t kPcanHardwareName = 0x0E;
constexpr uint8_t kPcanChannelVersion = 0x06;
constexpr uint8_t kPcanChannelFeatures = 0x16;
constexpr uint32_t kPcanFeatureFd = 0x01;
constexpr uint32_t kPcanChannelUnavailable = 0;

constexpr uint8_t kPcanMsgRtr = 0x01;
constexpr uint8_t kPcanMsgExtended = 0x02;
constexpr uint8_t kPcanMsgFd = 0x04;
constexpr uint8_t kPcanMsgBrs = 0x08;
constexpr uint8_t kPcanMsgErrframe = 0x40;
constexpr uint8_t kPcanMsgStatus = 0x80;

struct PcanMsg
{
    uint32_t id;
    uint8_t type;
    uint8_t len;
    uint8_t data[8];
};

struct PcanMsgFd
{
    uint32_t id;
    uint8_t type;
    uint8_t dlc;      // the DLC code 0..15, not a byte count
    uint8_t data[64];
};

struct PcanTimestamp // since Windows started
{
    uint32_t millis;
    uint16_t millis_overflow;
    uint16_t micros;
};

struct PcanBasic
{
    PcanStatus (PCAN_API *can_initialize)(PcanHandle channel, uint16_t btr0btr1, uint8_t hw_type, uint32_t io_port, uint16_t interrupt);
    PcanStatus (PCAN_API *can_uninitialize)(PcanHandle channel);
    PcanStatus (PCAN_API *can_read)(PcanHandle channel, PcanMsg* msg, PcanTimestamp* timestamp);
    PcanStatus (PCAN_API *can_write)(PcanHandle channel, PcanMsg* msg);
    PcanStatus (PCAN_API *can_get_status)(PcanHandle channel);
    PcanStatus (PCAN_API *can_get_value)(PcanHandle channel, uint8_t parameter, void* buffer, uint32_t size);
    PcanStatus (PCAN_API *can_set_value)(PcanHandle channel, uint8_t parameter, void* buffer, uint32_t size);
    // PCAN-Basic 4.0 (2014) and later; nullptr in an older DLL, which then has no FD channels.
    PcanStatus (PCAN_API *can_initialize_fd)(PcanHandle channel, char* bitrate);
    PcanStatus (PCAN_API *can_read_fd)(PcanHandle channel, PcanMsgFd* msg, uint64_t* ts_us);
    PcanStatus (PCAN_API *can_write_fd)(PcanHandle channel, PcanMsgFd* msg);
};

// nullptr when PCAN-Basic is not installed, which the driver reports as "no channels".
const PcanBasic* PcanLoad()
{
    static const PcanBasic* lib = []() -> const PcanBasic*
    {
#ifdef _WIN32
        const HMODULE dll = LoadLibraryA("PCANBasic.dll");
        if (dll == nullptr)
        {
            LogInfo("PCAN: PCANBasic.dll not found, install the PEAK driver package (with PCAN-Basic) for PEAK adapters");
            return nullptr;
        }
        const auto dlsym = [](HMODULE lib, const char* name) { return reinterpret_cast<void*>(GetProcAddress(lib, name)); };
#else
        // MacCAN's installer puts it in /usr/local/lib.
        void* dll = nullptr;
        for (const char* path : {"libPCBUSB.dylib", "/usr/local/lib/libPCBUSB.dylib", "/opt/homebrew/lib/libPCBUSB.dylib"})
        {
            if ((dll = dlopen(path, RTLD_NOW | RTLD_LOCAL)) != nullptr)
            {
                break;
            }
        }
        if (dll == nullptr)
        {
            LogInfo("PCAN: libPCBUSB not found, install MacCAN's PCBUSB library (mac-can.github.io) for PEAK adapters");
            return nullptr;
        }
#endif
        static PcanBasic pcan_basic;
        bool ok = true;
        const auto load = [&](auto& entry_point, const char* name)
        {
            entry_point = reinterpret_cast<std::remove_reference_t<decltype(entry_point)>>(dlsym(dll, name));
            ok = ok && entry_point != nullptr;
        };
        load(pcan_basic.can_initialize, "CAN_Initialize");
        load(pcan_basic.can_uninitialize, "CAN_Uninitialize");
        load(pcan_basic.can_read, "CAN_Read");
        load(pcan_basic.can_write, "CAN_Write");
        load(pcan_basic.can_get_status, "CAN_GetStatus");
        load(pcan_basic.can_get_value, "CAN_GetValue");
        load(pcan_basic.can_set_value, "CAN_SetValue");
        if (!ok)
        {
            LogError("PCAN: the PCAN-Basic library is missing a function this build needs");
            return nullptr;
        }
        load(pcan_basic.can_initialize_fd, "CAN_InitializeFD");
        load(pcan_basic.can_read_fd, "CAN_ReadFD");
        load(pcan_basic.can_write_fd, "CAN_WriteFD");
        if (!ok)
        {
            pcan_basic.can_initialize_fd = nullptr; // PcanEnumerate: no channel gets iface_cap::canfd
        }
        return &pcan_basic;
    }();
    return lib;
}

struct PcanChannel
{
    PcanHandle handle;
    const char* label;
};

// PCAN-Basic has no channel list: every handle it defines is asked for its condition.
std::vector<PcanChannel> PcanHandles()
{
    std::vector<PcanChannel> out;
    static const std::string kLabels = []
    {
        std::string labels;
        for (const char* bus : {"USB", "PCI", "LAN"})
        {
            for (int i = 1; i <= 16; ++i)
            {
                labels += std::format("{}{}", bus, i);
                labels += '\0';
            }
        }
        return labels;
    }();
    const char* label = kLabels.c_str();
    for (const uint16_t base : {0x50, 0x40, 0x800}) // PCAN_USBBUS1 = 0x51, PCAN_PCIBUS1 = 0x41, PCAN_LANBUS1 = 0x801
    {
        for (uint16_t i = 1; i <= 16; ++i)
        {
            // USB and PCI 9..16 were added later as 0x509.. and 0x409..
            const uint16_t handle = base != 0x800 && i > 8 ? static_cast<uint16_t>(base * 0x10 + i) : static_cast<uint16_t>(base + i);
            out.push_back({handle, label});
            label += std::char_traits<char>::length(label) + 1;
        }
    }
    return out;
}

std::string PcanChannelName(const PcanBasic& pcan_basic, const PcanChannel& channel)
{
    char hardware_name[64] = {};
    pcan_basic.can_get_value(channel.handle, kPcanHardwareName, hardware_name, sizeof hardware_name);
    return std::format("{} ({})", hardware_name[0] != '\0' ? hardware_name : "PCAN", channel.label);
}

constexpr unsigned kPcanBitrates[] = {5000, 10000, 20000, 33333, 47619, 50000, 83333, 95238, 100000, 125000, 250000, 500000, 800000, 1000000};

// BTR0BTR1 of the SJA1000 at 16 MHz: PCAN-Basic's PCAN_BAUD_* constants.
uint16_t PcanBtr(unsigned bitrate)
{
    switch (bitrate)
    {
    case 5000:    return 0x7F7F;
    case 10000:   return 0x672F;
    case 20000:   return 0x532F;
    case 33333:   return 0x8B2F;
    case 47619:   return 0x1414;
    case 50000:   return 0x472F;
    case 83333:   return 0x852B;
    case 95238:   return 0xC34E;
    case 100000:  return 0x432F;
    case 125000:  return 0x031C;
    case 250000:  return 0x011C;
    case 800000:  return 0x0016;
    case 1000000: return 0x0014;
    default:
        if (bitrate != 500000)
        {
            LogWarning(std::format("PCAN: bitrate {} not supported, using 500000", bitrate));
        }
        return 0x001C;
    }
}

constexpr unsigned kPcanFdBitrates[] = {500000, 1000000, 2000000, 4000000, 5000000, 8000000};
constexpr uint64_t kPcanFdClock = 80'000'000;

struct PcanTiming
{
    unsigned brp = 0;
    unsigned tseg1 = 0;
    unsigned tseg2 = 0;
};

// Bit timing at the 80 MHz clock: the smallest prescaler (most time quanta, finest sample
// point) whose segments fit the controller, within 0.1 % of the rate.
bool PcanFdTiming(unsigned bitrate, unsigned sample_point, unsigned max_tseg1, unsigned max_tseg2, PcanTiming& out)
{
    if (bitrate == 0)
    {
        return false;
    }
    if (sample_point == 0 || sample_point >= 1000)
    {
        sample_point = 800;
    }
    for (unsigned brp = 1; brp <= 1024; ++brp)
    {
        const uint64_t tq_rate = static_cast<uint64_t>(brp) * bitrate;
        const uint64_t quanta = (kPcanFdClock + tq_rate / 2) / tq_rate;
        if (quanta < 4)
        {
            break;
        }
        const uint64_t actual = kPcanFdClock / (brp * quanta);
        if ((actual > bitrate ? actual - bitrate : bitrate - actual) * 1000 > bitrate)
        {
            continue;
        }
        const uint64_t tseg2 = quanta - (quanta * sample_point + 500) / 1000;
        if (tseg2 < 1 || tseg2 > max_tseg2 || quanta < tseg2 + 2 || quanta - 1 - tseg2 > max_tseg1)
        {
            continue;
        }
        out = {.brp = brp, .tseg1 = static_cast<unsigned>(quanta - 1 - tseg2), .tseg2 = static_cast<unsigned>(tseg2)};
        return true;
    }
    return false;
}

// Wakes read(): set by PCAN-Basic when the receive queue gets a frame, and by send(). Windows
// hands PCAN-Basic an auto-reset event; libPCBUSB instead gives out a descriptor that is readable
// while frames are queued, and a pipe stands in for send()'s SetEvent.
struct RxEvent
{
#ifdef _WIN32
    HANDLE event = nullptr;
#else
    int queue = -1;              // libPCBUSB's, closed by CAN_Uninitialize
    int wake[2] = {-1, -1};
#endif
};

#ifdef _WIN32
PcanStatus RxEventOpen(RxEvent& rx_event, const PcanBasic& pcan_basic, PcanHandle handle)
{
    rx_event.event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    return pcan_basic.can_set_value(handle, kPcanReceiveEvent, &rx_event.event, sizeof rx_event.event);
}

void RxEventClose(RxEvent& rx_event)
{
    CloseHandle(rx_event.event);
    rx_event.event = nullptr;
}

void RxEventSet(RxEvent& rx_event)
{
    SetEvent(rx_event.event);
}

void RxEventWait(RxEvent& rx_event, int timeout_ms)
{
    WaitForSingleObject(rx_event.event, static_cast<DWORD>(timeout_ms));
}
#else
PcanStatus RxEventOpen(RxEvent& rx_event, const PcanBasic& pcan_basic, PcanHandle handle)
{
    if (const PcanStatus status = pcan_basic.can_get_value(handle, kPcanReceiveEvent, &rx_event.queue, sizeof rx_event.queue); status != kPcanOk)
    {
        return status;
    }
    if (pipe(rx_event.wake) != 0 || rx_event.queue >= FD_SETSIZE || rx_event.wake[0] >= FD_SETSIZE) // select() cannot wait on higher descriptors
    {
        return kPcanIllHandle;
    }
    for (const int fd : rx_event.wake)
    {
        fcntl(fd, F_SETFL, O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return kPcanOk;
}

void RxEventClose(RxEvent& rx_event)
{
    close(rx_event.wake[0]);
    close(rx_event.wake[1]);
    rx_event = {};
}

void RxEventSet(RxEvent& rx_event)
{
    const char byte = 0;
    (void)write(rx_event.wake[1], &byte, 1); // a full pipe is already set
}

void RxEventWait(RxEvent& rx_event, int timeout_ms)
{
    fd_set in;
    FD_ZERO(&in);
    FD_SET(rx_event.queue, &in);
    FD_SET(rx_event.wake[0], &in);
    timeval timeout{.tv_sec = timeout_ms / 1000, .tv_usec = timeout_ms % 1000 * 1000};
    if (select(std::max(rx_event.queue, rx_event.wake[0]) + 1, &in, nullptr, nullptr, &timeout) > 0 && FD_ISSET(rx_event.wake[0], &in))
    {
        char buffer[64];
        while (read(rx_event.wake[0], buffer, sizeof buffer) > 0)
        {
        }
    }
}
#endif

struct Pcan
{
    PcanHandle handle = 0;
    bool fd = false;             // opened with CAN_InitializeFD: CAN_ReadFD / CAN_WriteFD only
    uint32_t data_bitrate = 0;
    RxEvent event;
    bool open = false;
    int64_t offset_ns = 0;       // host time - device time, taken at the first frame
    int64_t opened_ns = 0;       // host time at open: a stale first frame may re-anchor offset_ns for a second
    uint32_t bitrate = 0;

    std::mutex tx_mutex;
    std::deque<BusMessage> tx_done;   // sent frames, reported by read()

    std::atomic<uint64_t> rx_frames{0};
    std::atomic<uint64_t> rx_errors{0};
    std::atomic<uint64_t> tx_frames{0};
    std::atomic<uint64_t> tx_errors{0};
};

void PcanEnumerate(std::vector<IfaceInfo>& out)
{
    const PcanBasic* pcan_basic = PcanLoad();
    if (pcan_basic == nullptr)
    {
        return;
    }
    std::vector<CanTiming> bitrates;
    std::vector<CanTiming> fd_bitrates; // every data rate from the nominal rate up
    for (const unsigned bitrate : kPcanBitrates)
    {
        bitrates.push_back({.bitrate = bitrate});
        for (const unsigned data : kPcanFdBitrates)
        {
            if (PcanTiming timing; data >= bitrate && PcanFdTiming(bitrate, 875, 256, 128, timing))
            {
                fd_bitrates.push_back({.bitrate = bitrate, .bitrate_fd = data, .sample_point = 875, .sample_point_fd = 750});
            }
        }
    }
    for (const PcanChannel& channel : PcanHandles())
    {
        uint32_t condition = kPcanChannelUnavailable;
        if (pcan_basic->can_get_value(channel.handle, kPcanChannelCondition, &condition, sizeof condition) != kPcanOk || condition == kPcanChannelUnavailable)
        {
            continue;
        }
        char version[256] = {};
        pcan_basic->can_get_value(channel.handle, kPcanChannelVersion, version, sizeof version);
        const std::string_view first_line(version, std::string_view(version).find('\n'));
        uint32_t features = 0;
        pcan_basic->can_get_value(channel.handle, kPcanChannelFeatures, &features, sizeof features);
        const bool fd = pcan_basic->can_initialize_fd != nullptr && (features & kPcanFeatureFd) != 0;
        out.push_back({
            .name = PcanChannelName(*pcan_basic, channel),
            .details = std::format("PEAK channel {}", channel.label),
            .version = std::string(first_line),
            .capabilities = iface_cap::kListenOnly | (fd ? iface_cap::kCanfd : 0u),
            .bitrates = fd ? fd_bitrates : bitrates,
        });
    }
}

bool PcanOpen(Iface& iface, const IfaceConfig& config)
{
    const PcanBasic* pcan_basic = PcanLoad();
    if (pcan_basic == nullptr)
    {
        return false;
    }
    const std::string& name = iface.info.name;
    const std::vector<PcanChannel> handles = PcanHandles();
    const auto channel = std::ranges::find_if(handles, [&](const PcanChannel& candidate) { return name.ends_with(std::format("({})", candidate.label)); });
    if (channel == handles.end())
    {
        LogError(std::format("PCAN: channel {} is gone", name));
        return false;
    }
    uint32_t listen = config.listen_only ? 1 : 0;
    pcan_basic->can_set_value(channel->handle, kPcanListenOnly, &listen, sizeof listen); // before Initialize: no frame is acked in between
    const bool fd = config.can_fd && (iface.info.capabilities & iface_cap::kCanfd) != 0;
    if (fd)
    {
        PcanTiming nom;
        PcanTiming data;
        if (!PcanFdTiming(config.bitrate, config.sample_point, 256, 128, nom) ||
            !PcanFdTiming(config.fd_bitrate, config.fd_sample_point, 32, 16, data))
        {
            LogError(std::format("PCAN {}: no bit timing for {} / {} bit/s", name, config.bitrate, config.fd_bitrate));
            return false;
        }
        std::string bitrate = std::format("f_clock_mhz=80, nom_brp={}, nom_tseg1={}, nom_tseg2={}, nom_sjw={}, "
                                          "data_brp={}, data_tseg1={}, data_tseg2={}, data_sjw={}",
                                          nom.brp, nom.tseg1, nom.tseg2, nom.tseg2, data.brp, data.tseg1, data.tseg2, data.tseg2);
        if (const PcanStatus status = pcan_basic->can_initialize_fd(channel->handle, bitrate.data()); status != kPcanOk)
        {
            LogError(std::format("PCAN {}: CAN_InitializeFD({}) failed: 0x{:X} (in use by another program?)", name, bitrate, status));
            return false;
        }
    }
    else if (const PcanStatus status = pcan_basic->can_initialize(channel->handle, PcanBtr(config.bitrate), 0, 0, 0); status != kPcanOk)
    {
        LogError(std::format("PCAN {}: CAN_Initialize failed: 0x{:X} (in use by another program?)", name, status));
        return false;
    }
    auto pcan = std::make_unique<Pcan>();
    pcan->handle = channel->handle;
    pcan->fd = fd;
    pcan->bitrate = config.bitrate;
    pcan->data_bitrate = fd ? config.fd_bitrate : 0;
    pcan->opened_ns = NowNs();
    if (const PcanStatus status = RxEventOpen(pcan->event, *pcan_basic, channel->handle); status != kPcanOk)
    {
        LogError(std::format("PCAN {}: receive event refused: 0x{:X}", name, status));
        pcan_basic->can_uninitialize(channel->handle);
        RxEventClose(pcan->event);
        return false;
    }
    pcan->open = true;
    IfaceSetImpl(iface, std::move(pcan));
    return true;
}

void PcanClose(Iface& iface)
{
    const PcanBasic* pcan_basic = PcanLoad();
    if (auto* pcan = static_cast<Pcan*>(iface.impl.get()); pcan_basic != nullptr && pcan != nullptr && pcan->open)
    {
        pcan_basic->can_uninitialize(pcan->handle);
        RxEventClose(pcan->event);
        pcan->open = false;
    }
}

bool PcanSend(Iface& iface, const BusMessage& msg)
{
    const PcanBasic& pcan_basic = *PcanLoad();
    auto& pcan = IfaceImpl<Pcan>(iface);
    const bool fd = pcan.fd && HasFlag(msg, bus_flag::kFd);
    const bool rtr = !fd && HasFlag(msg, bus_flag::kRtr);
    const uint8_t dlc = BusLengthToDlc(std::min<int>(msg.len, fd ? 64 : 8));
    const uint8_t type = static_cast<uint8_t>((HasFlag(msg, bus_flag::kExtended) ? kPcanMsgExtended : 0) | (rtr ? kPcanMsgRtr : 0) |
                                              (fd ? kPcanMsgFd : 0) | (fd && HasFlag(msg, bus_flag::kBrs) ? kPcanMsgBrs : 0));
    PcanStatus status = kPcanOk;
    if (pcan.fd)
    {
        PcanMsgFd out{.id = CanId(msg), .type = type, .dlc = dlc, .data = {}};
        std::copy_n(msg.data.begin(), rtr ? 0 : kBusDlcLengths[dlc], out.data); // FD pads to the DLC's length with 0
        status = pcan_basic.can_write_fd(pcan.handle, &out);
    }
    else
    {
        PcanMsg out{.id = CanId(msg), .type = type, .len = dlc, .data = {}};
        std::copy_n(msg.data.begin(), rtr ? 0 : dlc, out.data);
        status = pcan_basic.can_write(pcan.handle, &out);
    }
    if (status != kPcanOk)
    {
        LogError(std::format("PCAN {}: CAN_Write failed: 0x{:X}", iface.info.name, status));
        ++pcan.tx_errors;
        return false;
    }
    ++pcan.tx_frames;
    BusMessage tx = msg;
    tx.iface = iface.index;
    tx.flags |= bus_flag::kTx;
    tx.ts_ns = NowNs();
    {
        std::lock_guard lock(pcan.tx_mutex);
        pcan.tx_done.push_back(tx);
    }
    RxEventSet(pcan.event); // read() reports it now, not after its timeout
    return true;
}

int PcanRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    const PcanBasic& pcan_basic = *PcanLoad();
    auto& pcan = IfaceImpl<Pcan>(iface);
    RxEventWait(pcan.event, timeout_ms);
    int count = 0;
    {
        std::lock_guard lock(pcan.tx_mutex);
        while (count < max && !pcan.tx_done.empty())
        {
            out[count++] = pcan.tx_done.front();
            pcan.tx_done.pop_front();
        }
    }
    while (count < max)
    {
        PcanMsgFd msg{};
        int64_t device_ns = 0;
        PcanStatus status = kPcanOk;
        if (pcan.fd)
        {
            uint64_t ts_us = 0;
            status = pcan_basic.can_read_fd(pcan.handle, &msg, &ts_us);
            device_ns = static_cast<int64_t>(ts_us) * 1000;
        }
        else
        {
            PcanMsg classic{};
            PcanTimestamp timestamp{};
            status = pcan_basic.can_read(pcan.handle, &classic, &timestamp);
            msg = {.id = classic.id, .type = classic.type, .dlc = std::min<uint8_t>(classic.len, 8), .data = {}};
            std::copy_n(classic.data, 8, msg.data);
            device_ns = (static_cast<int64_t>(timestamp.millis_overflow) << 32 | timestamp.millis) * 1000000 + timestamp.micros * 1000ll;
        }
        if ((status & (kPcanIllHandle | kPcanNotInitialized)) != 0)
        {
            LogError(std::format("PCAN {}: CAN_Read failed: 0x{:X}", iface.info.name, status));
            return count > 0 ? count : -1;
        }
        if ((status & ~kPcanReadBusState) != kPcanOk) // queue empty, or a bus state: stats() reports that
        {
            break;
        }
        if ((msg.type & kPcanMsgStatus) != 0)
        {
            continue;
        }
        if ((msg.type & kPcanMsgErrframe) != 0)
        {
            ++pcan.rx_errors;
            continue;
        }
        // ponytail: the first frame's delivery delay (about 1 ms) becomes a constant offset;
        // QueryPerformanceCounter against the device clock at open if it matters. A first frame
        // left over from before the open (libPCBUSB hands one over at times) sets it too far back:
        // within the first second a frame that arrives sooner than that allows takes over. Only
        // then: later the device clock's drift would re-anchor and step every timestamp back.
        const int64_t now = NowNs();
        if (const int64_t offset = now - device_ns;
            pcan.offset_ns == 0 || (now - pcan.opened_ns < 1'000'000'000 && offset < pcan.offset_ns - 100'000'000))
        {
            pcan.offset_ns = offset;
        }
        BusMessage& message = out[count++];
        message = BusMessage{.id = msg.id & kCanIdMaskExtended, .iface = iface.index};
        if ((msg.type & kPcanMsgExtended) != 0)
        {
            message.flags |= bus_flag::kExtended;
        }
        if ((msg.type & kPcanMsgRtr) != 0)
        {
            message.flags |= bus_flag::kRtr;
        }
        const bool fd = (msg.type & kPcanMsgFd) != 0;
        if (fd)
        {
            message.flags |= bus_flag::kFd | ((msg.type & kPcanMsgBrs) != 0 ? bus_flag::kBrs : 0);
        }
        message.ts_ns = device_ns + pcan.offset_ns;
        SetLength(message, fd ? kBusDlcLengths[msg.dlc & 0xF] : std::min<int>(msg.dlc, 8));
        std::copy_n(msg.data, message.len, message.data.begin());
        ++pcan.rx_frames;
    }
    if (count == max)
    {
        RxEventSet(pcan.event); // more may be queued: the event is only set when the queue goes non-empty
    }
    return count;
}

void PcanStats(Iface& iface, IfaceStats& out)
{
    const PcanBasic& pcan_basic = *PcanLoad();
    auto& pcan = IfaceImpl<Pcan>(iface);
    out = {
        .state = IfaceState::kOk,
        .rx_frames = pcan.rx_frames,
        .rx_errors = pcan.rx_errors,
        .tx_frames = pcan.tx_frames,
        .tx_errors = pcan.tx_errors,
        .bitrate = pcan.bitrate,
        .data_bitrate = pcan.data_bitrate,
    };
    const PcanStatus status = pcan_basic.can_get_status(pcan.handle);
    if ((status & kPcanBusOff) != 0)
    {
        out.state = IfaceState::kBusOff;
    }
    else if ((status & kPcanBusPassive) != 0)
    {
        out.state = IfaceState::kPassive;
    }
    else if ((status & (kPcanBusHeavy | kPcanBusLight)) != 0)
    {
        out.state = IfaceState::kWarning;
    }
}

} // namespace

extern const DriverOps kPcanDriver = {
    .name = "PCAN",
    .enumerate = PcanEnumerate,
    .open = PcanOpen,
    .close = PcanClose,
    .send = PcanSend,
    .read = PcanRead,
    .stats = PcanStats,
};
