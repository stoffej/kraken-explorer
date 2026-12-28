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

// Kvaser CANlib (linuxcan), classic CAN only.
// Built with -DKRAKEN_KVASER=ON.

#include <algorithm>
#include <atomic>
#include <chrono>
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
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "drivers/kvaser_canlib.h"

const Canlib* canlib_load()
{
    static const Canlib* lib = []() -> const Canlib*
    {
#ifdef _WIN32
        // canlib32.dll is the 64-bit library too; the Kvaser driver installer puts it in System32.
        const HMODULE so = LoadLibraryA("canlib32.dll");
        if (so == nullptr)
        {
            LogInfo("Kvaser: canlib32.dll not found, install the Kvaser drivers for Kvaser channels");
            return nullptr;
        }
        const auto dlsym = [](HMODULE dll, const char* name) { return reinterpret_cast<void*>(GetProcAddress(dll, name)); };
#else
        void* so = dlopen("libcanlib.so.1", RTLD_NOW | RTLD_LOCAL);
        if (so == nullptr)
        {
            so = dlopen("libcanlib.so", RTLD_NOW | RTLD_LOCAL);
        }
        if (so == nullptr)
        {
            LogInfo("Kvaser: libcanlib not installed, native Kvaser channels unavailable (USB devices still work through SocketCAN's kvaser_usb)");
            return nullptr;
        }
#endif
        static Canlib canlib;
        bool ok = true;
        const auto load = [&](auto& entry_point, const char* name)
        {
            entry_point = reinterpret_cast<std::remove_reference_t<decltype(entry_point)>>(dlsym(so, name));
            ok = ok && entry_point != nullptr;
        };
        load(canlib.canInitializeLibrary, "canInitializeLibrary");
        load(canlib.canGetNumberOfChannels, "canGetNumberOfChannels");
        load(canlib.canGetChannelData, "canGetChannelData");
        load(canlib.canOpenChannel, "canOpenChannel");
        load(canlib.canSetBusParams, "canSetBusParams");
        load(canlib.canSetBusParamsFd, "canSetBusParamsFd");
        load(canlib.canSetBusOutputControl, "canSetBusOutputControl");
        load(canlib.canBusOn, "canBusOn");
        load(canlib.canBusOff, "canBusOff");
        load(canlib.canClose, "canClose");
        load(canlib.canWrite, "canWrite");
        load(canlib.canReadWait, "canReadWait");
        load(canlib.canRequestChipStatus, "canRequestChipStatus");
        load(canlib.canReadStatus, "canReadStatus");
        load(canlib.canIoCtl, "canIoCtl");
        if (!ok)
        {
            LogError("Kvaser: libcanlib is missing a function this build needs (an old linuxcan?)");
            return nullptr;
        }
        canlib.canInitializeLibrary();
        return &canlib;
    }();
    return lib;
}

namespace
{

// Device timestamps count from canBusOn, 1 us per tick on linuxcan (set at open on Windows,
// where a tick is 1 ms unless asked).
constexpr int64_t kKvaserTickNs = 1000;

struct Kvaser
{
    canHandle handle = -1;
    int64_t open_ns = 0;   // host time at canBusOn, base for device timestamps
    bool fd = false;
    unsigned long last_ts = 0;   // read(): the previous device timestamp
    uint64_t ts_wraps = 0;       // times it wrapped (32-bit unsigned long on Windows: every 71.6 min)

    std::mutex tx_mutex;
    std::deque<BusMessage> tx_done;   // sent frames, reported by read()

    std::atomic<uint64_t> rx_frames{0};
    std::atomic<uint64_t> rx_errors{0};
    std::atomic<uint64_t> tx_frames{0};
    std::atomic<uint64_t> tx_errors{0};
};

std::string KvaserChannelName(const Canlib& canlib, int channel)
{
    char dev[256] = {};
    canlib.canGetChannelData(channel, canCHANNELDATA_DEVDESCR_ASCII, dev, sizeof(dev));
    return std::format("{} (ch{})", dev, channel);
}

void KvaserEnumerate(std::vector<IfaceInfo>& out)
{
    const Canlib* canlib = canlib_load();
    if (canlib == nullptr)
    {
        return;
    }
    int channels = 0;
    if (const canStatus status = canlib->canGetNumberOfChannels(&channels); status != canOK)
    {
        LogError(std::format("Kvaser: canGetNumberOfChannels failed: {}", status));
        return;
    }
    std::vector<CanTiming> bitrates;
    for (unsigned br : {10000u, 50000u, 62500u, 83333u, 100000u, 125000u, 250000u, 500000u, 1000000u})
    {
        bitrates.push_back({.bitrate = br, .bitrate_fd = 2000000});
    }
    for (int ch = 0; ch < channels; ++ch)
    {
        unsigned caps = 0;
        canlib->canGetChannelData(ch, canCHANNELDATA_CHANNEL_CAP, &caps, sizeof caps);
        out.push_back({
            .name = KvaserChannelName(*canlib, ch),
            .details = std::format("Kvaser channel {}", ch),
            .version = "",
            .capabilities = iface_cap::kListenOnly | ((caps & canCHANNEL_CAP_CAN_FD) != 0 ? iface_cap::kCanfd : 0u),
            .bitrates = bitrates,
        });
    }
}

long KvaserBitrate(unsigned bitrate)
{
    switch (bitrate)
    {
    case 10000:   return canBITRATE_10K;
    case 50000:   return canBITRATE_50K;
    case 62500:   return canBITRATE_62K;
    case 83333:   return canBITRATE_83K;
    case 100000:  return canBITRATE_100K;
    case 125000:  return canBITRATE_125K;
    case 250000:  return canBITRATE_250K;
    case 1000000: return canBITRATE_1M;
    default:
        // ponytail: 20k/800k have no canBITRATE_* constant, would need explicit tseg values
        if (bitrate != 500000)
        {
            LogWarning(std::format("Kvaser: bitrate {} not supported, using 500000", bitrate));
        }
        return canBITRATE_500K;
    }
}

// The data phase bitrate as CANlib's predefined constants (80 % sample point).
long KvaserFdBitrate(unsigned bitrate)
{
    switch (bitrate)
    {
    case 500000:  return canFD_BITRATE_500K_80P;
    case 1000000: return canFD_BITRATE_1M_80P;
    case 4000000: return canFD_BITRATE_4M_80P;
    case 8000000: return canFD_BITRATE_8M_80P;
    default:
        if (bitrate != 2000000)
        {
            LogWarning(std::format("Kvaser: FD bitrate {} not supported, using 2000000", bitrate));
        }
        return canFD_BITRATE_2M_80P;
    }
}

bool KvaserOpen(Iface& iface, const IfaceConfig& config)
{
    const Canlib* canlib = canlib_load();
    if (canlib == nullptr)
    {
        return false;
    }
    const std::string& name = iface.info.name;
    int channels = 0;
    canlib->canGetNumberOfChannels(&channels);
    int channel = 0;
    while (channel < channels && KvaserChannelName(*canlib, channel) != name)
    {
        ++channel;
    }
    if (channel == channels)
    {
        LogError(std::format("Kvaser: channel {} is gone", name));
        return false;
    }

    const bool fd = config.can_fd && (iface.info.capabilities & iface_cap::kCanfd) != 0;
    const canHandle h = canlib->canOpenChannel(channel, canOPEN_ACCEPT_VIRTUAL | (fd ? canOPEN_CAN_FD : 0));
    if (h < 0)
    {
        LogError(std::format("Kvaser {}: canOpenChannel failed: {}", name, h));
        return false;
    }
#ifdef _WIN32
    uint32_t tick_us = kKvaserTickNs / 1000;
    canlib->canIoCtl(h, canIOCTL_SET_TIMER_SCALE, &tick_us, sizeof tick_us);
#endif
    if (config.configure)
    {
        if (const canStatus st = canlib->canSetBusParams(h, KvaserBitrate(config.bitrate), 0, 0, 0, 0, 0); st != canOK)
        {
            LogError(std::format("Kvaser {}: canSetBusParams failed: {}", name, st));
            canlib->canClose(h);
            return false;
        }
        if (fd)
        {
            if (const canStatus status = canlib->canSetBusParamsFd(h, KvaserFdBitrate(config.fd_bitrate), 0, 0, 0); status != canOK)
            {
                LogError(std::format("Kvaser {}: canSetBusParamsFd failed: {}", name, status));
                canlib->canClose(h);
                return false;
            }
        }
        canlib->canSetBusOutputControl(h, config.listen_only ? canDRIVER_SILENT : canDRIVER_NORMAL);
    }
    if (const canStatus status = canlib->canBusOn(h); status != canOK)
    {
        LogError(std::format("Kvaser {}: canBusOn failed: {}", name, status));
        canlib->canClose(h);
        return false;
    }

    auto kvaser = std::make_unique<Kvaser>();
    kvaser->handle = h;
    kvaser->open_ns = NowNs();
    kvaser->fd = fd;
    IfaceSetImpl(iface, std::move(kvaser));
    return true;
}

void KvaserClose(Iface& iface)
{
    const Canlib* canlib = canlib_load();
    if (auto* kvaser = static_cast<Kvaser*>(iface.impl.get()); canlib != nullptr && kvaser != nullptr && kvaser->handle >= 0)
    {
        canlib->canBusOff(kvaser->handle);
        canlib->canClose(kvaser->handle);
        kvaser->handle = -1;
    }
}

bool KvaserSend(Iface& iface, const BusMessage& msg)
{
    const Canlib& canlib = *canlib_load();
    auto& kvaser = IfaceImpl<Kvaser>(iface);
    unsigned flags = HasFlag(msg, bus_flag::kExtended) ? canMSG_EXT : canMSG_STD;
    if (HasFlag(msg, bus_flag::kRtr))
    {
        flags |= canMSG_RTR;
    }
    const bool can_fd = kvaser.fd && HasFlag(msg, bus_flag::kFd);
    if (can_fd)
    {
        flags |= canFDMSG_FDF | (HasFlag(msg, bus_flag::kBrs) ? canFDMSG_BRS : 0);
    }
    const unsigned len = std::min<unsigned>(msg.len, can_fd ? 64 : 8);
    uint8_t data[64] = {};
    if (!HasFlag(msg, bus_flag::kRtr))
    {
        std::copy_n(msg.data.begin(), len, data);
    }
    if (const canStatus status = canlib.canWrite(kvaser.handle, static_cast<long>(CanId(msg)), data, len, flags); status != canOK)
    {
        LogError(std::format("Kvaser {}: canWrite failed: {}", iface.info.name, status));
        ++kvaser.tx_errors;
        return false;
    }
    ++kvaser.tx_frames;
    BusMessage tx = msg;
    tx.iface = iface.index;
    tx.flags |= bus_flag::kTx;
    tx.ts_ns = NowNs();
    std::lock_guard lock(kvaser.tx_mutex);
    kvaser.tx_done.push_back(tx);
    return true;
}

int KvaserRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    const Canlib& canlib = *canlib_load();
    auto& kvaser = IfaceImpl<Kvaser>(iface);
    int count = 0;
    {
        std::lock_guard lock(kvaser.tx_mutex);
        while (count < max && !kvaser.tx_done.empty())
        {
            out[count++] = kvaser.tx_done.front();
            kvaser.tx_done.pop_front();
        }
    }
    // ponytail: a send during the wait is reported after the timeout (<= 100 ms late); shorter wait if TX echo latency matters.
    unsigned long wait = count > 0 ? 0 : static_cast<unsigned long>(timeout_ms);
    while (count < max)
    {
        long id = 0;
        uint8_t data[64] = {};
        unsigned dlc = 0;
        unsigned flags = 0;
        unsigned long timestamp = 0;
        const canStatus status = canlib.canReadWait(kvaser.handle, &id, data, &dlc, &flags, &timestamp, wait);
        wait = 0;
        if (status == canERR_NOMSG || status == canERR_TIMEOUT)
        {
            break;
        }
        if (status != canOK)
        {
            LogError(std::format("Kvaser {}: canReadWait failed: {}", iface.info.name, status));
            return count > 0 ? count : -1;
        }
        if (flags & canMSG_ERROR_FRAME)
        {
            ++kvaser.rx_errors;
            continue;
        }
        BusMessage& message = out[count++];
        message = BusMessage{.id = static_cast<uint32_t>(id) & kCanIdMaskExtended, .iface = iface.index};
        if (flags & canMSG_EXT)
        {
            message.flags |= bus_flag::kExtended;
        }
        if (flags & canMSG_RTR)
        {
            message.flags |= bus_flag::kRtr;
        }
        const bool can_fd = (flags & canFDMSG_FDF) != 0;
        if (can_fd)
        {
            message.flags |= bus_flag::kFd | ((flags & canFDMSG_BRS) != 0 ? bus_flag::kBrs : 0);
        }
        // Half the range back is a wrap, less is frames of two queues slightly out of order.
        if (sizeof timestamp == 4 && timestamp < kvaser.last_ts && kvaser.last_ts - timestamp > 0x80000000ul)
        {
            ++kvaser.ts_wraps;
        }
        kvaser.last_ts = timestamp;
        message.ts_ns = kvaser.open_ns + static_cast<int64_t>((kvaser.ts_wraps << 32) + timestamp) * kKvaserTickNs;
        SetLength(message, static_cast<int>(std::min(dlc, can_fd ? 64u : 8u))); // CANlib reports FD lengths in bytes
        std::copy_n(data, message.len, message.data.begin());
        ++kvaser.rx_frames;
    }
    return count;
}

void KvaserStats(Iface& iface, IfaceStats& out)
{
    const Canlib& canlib = *canlib_load();
    auto& kvaser = IfaceImpl<Kvaser>(iface);
    out = {
        .state = IfaceState::kOk,
        .rx_frames = kvaser.rx_frames,
        .rx_errors = kvaser.rx_errors,
        .tx_frames = kvaser.tx_frames,
        .tx_errors = kvaser.tx_errors,
    };
    unsigned long flags = 0;
    canlib.canRequestChipStatus(kvaser.handle);
    canlib.canReadStatus(kvaser.handle, &flags);
    if (flags & canSTAT_BUS_OFF)
    {
        out.state = IfaceState::kBusOff;
    }
    else if (flags & canSTAT_ERROR_PASSIVE)
    {
        out.state = IfaceState::kPassive;
    }
    else if (flags & canSTAT_ERROR_WARNING)
    {
        out.state = IfaceState::kWarning;
    }
}

} // namespace

extern const DriverOps kKvaserDriver = {
    .name = "Kvaser",
    .enumerate = KvaserEnumerate,
    .open = KvaserOpen,
    .close = KvaserClose,
    .send = KvaserSend,
    .read = KvaserRead,
    .stats = KvaserStats,
};
