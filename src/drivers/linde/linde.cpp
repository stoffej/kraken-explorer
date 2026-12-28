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

#include "drivers/linde/linde.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/log.h"
#include "drivers/driver.h"
#include "drivers/usb_vendor/usb_vendor.h"

namespace
{

constexpr int kMaxChannels = 4;
constexpr std::size_t kMaxQueuedFrames = 4096; // per channel, oldest dropped (overrun)
constexpr uint8_t kMaxTables = 8;
constexpr unsigned kCtrlTimeoutMs = 1000;
constexpr unsigned kBulkTimeoutMs = 50;

constexpr UsbVendorId kUsbId{
    .vid = LIN_USB_VID,
    .pid = LIN_USB_PID,
    .protocol = LIN_USB_ITF_PROTOCOL,
};

// One physical lin_usb device. All channels share one bulk IN endpoint, so one reader
// thread demultiplexes into per-channel queues that each channel's read() waits on.
struct LindeDevice
{
    int index = 0; // n-th device exposing the LIN interface
    UsbVendor usb;

    // From DEVICE_CONFIG; only change in device_open/_close while the reader is stopped.
    uint8_t channel_count = 0; // clamped to kMaxChannels
    uint8_t schedule_tables = 0;
    uint8_t schedule_entries = 0;
    uint32_t features = 0; // LIN_USB_FEATURE_*
    uint32_t sw_version = 0;
    uint32_t hw_version = 0;

    // Reference-counted open/close; held across a channel's whole open/close sequence so
    // two channels never interleave their EP0 configuration bursts.
    std::mutex open_mutex;
    int open_count = 0;

    std::shared_mutex handle_lock; // transfers shared, DeviceClose unique
    std::mutex write_mutex;        // one shared bulk OUT endpoint
    std::mutex control_mutex;      // EP0

    std::mutex queue_mutex; // guards the three arrays below
    std::condition_variable queue_cond;
    std::array<std::deque<lin_usb_host_frame_t>, kMaxChannels> rx_queues;
    std::array<bool, kMaxChannels> channel_open{};
    std::array<uint64_t, kMaxChannels> rx_overruns{};

    // Written on first open, before any listener of this device runs; read by listeners.
    uint32_t device_start_ms = 0;
    int64_t host_start_ns = 0;
    bool timestamp_valid = false;

    std::jthread reader;
};

// Per-channel state in Iface::impl.
struct LindeChannel
{
    std::shared_ptr<LindeDevice> dev;
    uint8_t ch = 0;
    std::atomic<uint64_t> rx{0};
    std::atomic<uint64_t> tx{0};
    std::atomic<uint64_t> rx_errors{0};
    std::atomic<uint64_t> tx_errors{0};
    std::atomic<uint32_t> device_dropped{0}; // refreshed by stats()
    std::array<uint8_t, kMaxTables> table_entry_counts{};
};

// Rebuilt by enumerate (main thread, no measurement running); open() looks devices up here.
std::vector<std::shared_ptr<LindeDevice>> devices;

template <class T>
bool ControlOut(LindeDevice& device, uint8_t breq, uint16_t value, const T& data)
{
    std::shared_lock handle(device.handle_lock);
    std::lock_guard lock(device.control_mutex);
    return UsbVendorControlOut(device.usb, breq, value, &data, sizeof(T), kCtrlTimeoutMs) == UsbStatus::kOk;
}

bool ControlIn(LindeDevice& device, uint8_t breq, uint16_t value, void* data, uint16_t len)
{
    std::shared_lock handle(device.handle_lock);
    std::lock_guard lock(device.control_mutex);
    return UsbVendorControlIn(device.usb, breq, value, data, len, kCtrlTimeoutMs) == UsbStatus::kOk;
}

bool SendFrame(LindeDevice& device, const lin_usb_host_frame_t& frame)
{
    std::shared_lock handle(device.handle_lock);
    std::lock_guard lock(device.write_mutex);
    return UsbVendorBulkWrite(device.usb, &frame, sizeof(frame), kCtrlTimeoutMs) == UsbStatus::kOk;
}

bool SetMode(LindeDevice& device, uint8_t channel, uint8_t mode)
{
    return ControlOut(device, LIN_USB_BREQ_MODE, channel, lin_usb_mode_t{.mode = mode});
}

bool ScheduleStart(LindeDevice& device, uint8_t channel, uint8_t table, uint8_t entry_count)
{
    return ControlOut(device, LIN_USB_BREQ_MODE, channel,
                       lin_usb_mode_t{.mode = LIN_USB_MODE_START, .table_id = table, .entry_count = entry_count});
}

bool UploadScheduleEntry(LindeDevice& device, uint8_t channel, uint8_t table, uint8_t slot, lin_usb_schedule_entry_t entry)
{
    entry.table_id = table;
    // wValue: slot index in the high byte, channel in the low byte
    return ControlOut(device, LIN_USB_BREQ_SCHEDULE, static_cast<uint16_t>((slot << 8) | channel), entry);
}

bool DeviceOpen(LindeDevice& device)
{
    if (!UsbVendorOpen(device.usb, kUsbId, device.index))
    {
        return false;
    }
    lin_usb_device_config_t cfg{};
    if (!ControlIn(device, LIN_USB_BREQ_DEVICE_CONFIG, 0, &cfg, sizeof(cfg)))
    {
        UsbVendorClose(device.usb);
        return false;
    }
    // Unsigned so icount 0xFF cannot wrap to zero channels.
    const unsigned reported = cfg.icount + 1u;
    if (reported > kMaxChannels)
    {
        LogWarning(std::format("LindeAPI: device reports {} channels, only the first {} are supported", reported,
                                kMaxChannels));
    }
    device.channel_count = static_cast<uint8_t>(std::min<unsigned>(reported, kMaxChannels));
    device.schedule_tables = cfg.schedule_tables;
    // Older firmware leaves the field zero; fall back to the historic value.
    device.schedule_entries = cfg.schedule_entries ? cfg.schedule_entries : uint8_t{LIN_USB_MAX_SCHEDULE_ENTRIES};
    device.features = cfg.features;
    device.sw_version = cfg.sw_version;
    device.hw_version = cfg.hw_version;

    std::lock_guard lock(device.queue_mutex);
    for (auto& queue : device.rx_queues)
    {
        queue.clear();
    }
    device.channel_open = {};
    device.rx_overruns = {};
    return true;
}

void DeviceClose(LindeDevice& device)
{
    std::unique_lock lock(device.handle_lock);
    UsbVendorClose(device.usb);
    device.channel_count = 0;
}

void ReaderLoop(std::stop_token stop, LindeDevice& device)
{
    bool error_logged = false;
    while (!stop.stop_requested())
    {
        lin_usb_host_frame_t frame{};
        int transferred = 0;
        const UsbStatus status = UsbVendorBulkRead(device.usb, &frame, sizeof(frame), transferred, kBulkTimeoutMs);
        if (status == UsbStatus::kTimeout)
        {
            continue;
        }
        if (status != UsbStatus::kOk)
        {
            // An unplugged device fails immediately: log once and back off.
            if (!error_logged)
            {
                LogError(std::format("LindeAPI: USB read failed: {}", UsbVendorLastError(device.usb)));
                error_logged = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(kBulkTimeoutMs));
            continue;
        }
        error_logged = false;
        if (transferred != static_cast<int>(sizeof(frame)))
        {
            continue;
        }
        const uint8_t ch = frame.channel;
        if (ch >= device.channel_count)
        {
            LogError(std::format("LindeAPI: received frame for invalid channel {}", ch));
            continue;
        }
        std::lock_guard lock(device.queue_mutex);
        // Frames for a closed channel would be delivered stale on its next open.
        if (!device.channel_open[ch])
        {
            continue;
        }
        auto& queue = device.rx_queues[ch];
        if (queue.size() >= kMaxQueuedFrames)
        {
            queue.pop_front();
            ++device.rx_overruns[ch];
        }
        queue.push_back(frame);
        device.queue_cond.notify_all();
    }
}

void ReaderStop(LindeDevice& device)
{
    device.reader = {};
    std::lock_guard lock(device.queue_mutex);
    for (auto& queue : device.rx_queues)
    {
        queue.clear();
    }
}

void SetChannelOpen(LindeDevice& device, uint8_t channel, bool open)
{
    std::lock_guard lock(device.queue_mutex);
    device.channel_open[channel] = open;
    device.rx_queues[channel].clear();
    if (open)
    {
        device.rx_overruns[channel] = 0;
    }
    device.queue_cond.notify_all();
}

void ResetTimestampEpoch(LindeDevice& device)
{
    uint32_t device_ms = 0;
    // The device clock is shared by all channels; channel 0 always exists.
    const bool ok = ControlIn(device, LIN_USB_BREQ_TIMESTAMP, 0, &device_ms, sizeof(device_ms));
    device.device_start_ms = device_ms;
    device.host_start_ns = NowNs();
    device.timestamp_valid = ok && (device.features & LIN_USB_FEATURE_TIMESTAMP);
}

// Undoes a channel's claim on its device; caller holds open_mutex.
void ReleaseDevice(LindeDevice& device, uint8_t channel)
{
    SetChannelOpen(device, channel, false);
    if (--device.open_count == 0)
    {
        ReaderStop(device);
        DeviceClose(device);
    }
}

std::string IfaceName(int device, int channel)
{
    return std::format("Linde{}_CH{}", device, channel);
}

void LindeEnumerate(std::vector<IfaceInfo>& out)
{
    devices.clear();
    // 1d50:606f is also gs_usb, so only devices that expose the LIN interface count.
    const int count = UsbVendorCount(kUsbId);
    for (int i = 0; i < count; ++i)
    {
        auto dev = std::make_shared<LindeDevice>();
        dev->index = i;
        // Brief open to read the channel count; channels reopen on measurement start.
        if (!DeviceOpen(*dev))
        {
            LogWarning(std::format("LindeAPI: cannot open device {}: {}", i, UsbVendorLastError(dev->usb)));
            continue;
        }
        const uint32_t sw = dev->sw_version; // major << 16 | minor << 8 | patch
        const std::string version =
            std::format("{}.{}.{} (HW {})", (sw >> 16) & 0xFFu, (sw >> 8) & 0xFFu, sw & 0xFFu, dev->hw_version);
        const uint8_t channels = dev->channel_count;
        DeviceClose(*dev);
        for (uint8_t ch = 0; ch < channels; ++ch)
        {
            IfaceInfo info{
                .name = IfaceName(i, ch),
                .details = std::format("LIN Interface CH{}", ch),
                .version = version,
                .bus_type = BusType::kLin,
                .capabilities = iface_cap::kLinMaster | iface_cap::kLinSlave,
            };
            for (unsigned rate : {1200u, 2400u, 4800u, 9600u, 10417u, 19200u, 20000u})
            {
                info.bitrates.push_back({.bitrate = rate, .sample_point = 0});
            }
            out.push_back(std::move(info));
        }
        devices.push_back(std::move(dev));
    }
}

// Payload the device transmits for a publisher slot, from the configured frame defaults.
void FillDefaultPayload(const IfaceConfig& config, lin_usb_schedule_entry_t& schedule_entry)
{
    if (auto it = config.lin_frame_defaults.find(schedule_entry.lin_id); it != config.lin_frame_defaults.end())
    {
        std::copy_n(it->second.begin(), std::min<std::size_t>({it->second.size(), schedule_entry.dlc, sizeof(schedule_entry.data)}), schedule_entry.data);
    }
}

// Master: uploads the LDF schedule tables and starts the selected one.
void UploadMasterSchedule(LindeChannel& linde_channel, const IfaceConfig& config, const LinDb& ldb)
{
    LindeDevice& device = *linde_channel.dev;
    const int device_tables = device.schedule_tables > 0 ? device.schedule_tables : kMaxTables;
    const int ldf_tables = static_cast<int>(ldb.schedule_tables.size());
    const int table_count = std::min({ldf_tables, device_tables, static_cast<int>(kMaxTables)});
    if (ldf_tables > table_count)
    {
        LogWarning(std::format("LindeAPI: LDF has {} schedule tables, device supports {}; extra tables ignored",
                                ldf_tables, table_count));
    }
    for (int t = 0; t < table_count; ++t)
    {
        const auto& entries = ldb.schedule_tables[static_cast<std::size_t>(t)].entries;
        const int entry_count = std::min(static_cast<int>(entries.size()), static_cast<int>(device.schedule_entries));
        if (static_cast<int>(entries.size()) > entry_count)
        {
            LogWarning(std::format("LindeAPI: schedule table {} has {} entries, device supports {}; extra entries ignored",
                                    t, entries.size(), device.schedule_entries));
        }
        for (int s = 0; s < entry_count; ++s)
        {
            const LinScheduleEntry& lin_schedule_entry = entries[static_cast<std::size_t>(s)];
            lin_usb_schedule_entry_t schedule_entry{
                .lin_id = lin_schedule_entry.frame_id,
                // 0 = device is publisher (TX), 1 = subscriber (RX)
                .direction = lin_schedule_entry.is_master_publisher ? uint8_t{0} : uint8_t{1},
                .dlc = lin_schedule_entry.dlc,
                .flags = lin_schedule_entry.is_sporadic ? uint8_t{LIN_USB_FRAME_FLAG_SPORADIC} : uint8_t{0},
                .period_ms = lin_schedule_entry.delay_ms,
            };
            if (lin_schedule_entry.is_master_publisher)
            {
                FillDefaultPayload(config, schedule_entry);
            }
            if (!UploadScheduleEntry(device, linde_channel.ch, static_cast<uint8_t>(t), static_cast<uint8_t>(s), schedule_entry))
            {
                LogWarning(std::format("LindeAPI: uploadScheduleEntry failed for table {} slot {}", t, s));
            }
        }
        linde_channel.table_entry_counts[static_cast<std::size_t>(t)] = static_cast<uint8_t>(entry_count);
    }
    if (table_count == 0)
    {
        LogWarning("LindeAPI: LDF has no schedule tables, master schedule not started");
        return;
    }
    const auto active = static_cast<uint8_t>(std::clamp(static_cast<int>(config.lin_schedule_table_index), 0, table_count - 1));
    if (!ScheduleStart(device, linde_channel.ch, active, linde_channel.table_entry_counts[active]))
    {
        LogWarning(std::format("LindeAPI: scheduleStart failed: {}", UsbVendorLastError(device.usb)));
    }
}

// Slave: the firmware only reacts to PIDs in the active table. Frames this node publishes
// go in as publisher entries (it answers them), every other LDF frame as a subscriber
// entry so it is reported. Deduplicated by id; if slots run out, publishing wins.
void UploadSlaveSchedule(LindeChannel& linde_channel, const IfaceConfig& config, const LinDb* ldb)
{
    constexpr uint8_t kSlaveTable = 0;
    LindeDevice& device = *linde_channel.dev;
    const unsigned max_slots = device.schedule_entries;
    uint8_t slot = 0;
    if (ldb)
    {
        std::set<uint8_t> uploaded;
        int dropped = 0;
        for (const bool publisher_pass : {true, false})
        {
            for (const auto& table : ldb->schedule_tables)
            {
                for (const LinScheduleEntry& lin_schedule_entry : table.entries)
                {
                    if ((lin_schedule_entry.publisher_name == config.lin_slave_node) != publisher_pass || uploaded.contains(lin_schedule_entry.frame_id))
                    {
                        continue;
                    }
                    if (slot >= max_slots)
                    {
                        ++dropped;
                        continue;
                    }
                    uploaded.insert(lin_schedule_entry.frame_id);
                    lin_usb_schedule_entry_t schedule_entry{
                        .lin_id = lin_schedule_entry.frame_id,
                        // 0 = this slave answers the header, 1 = another node does
                        .direction = publisher_pass ? uint8_t{0} : uint8_t{1},
                        .dlc = lin_schedule_entry.dlc,
                    };
                    if (publisher_pass)
                    {
                        FillDefaultPayload(config, schedule_entry);
                    }
                    if (!UploadScheduleEntry(device, linde_channel.ch, kSlaveTable, slot, schedule_entry))
                    {
                        LogWarning(std::format("LindeAPI: uploadScheduleEntry failed for slave slot {}", slot));
                    }
                    ++slot;
                }
            }
        }
        if (dropped > 0)
        {
            LogWarning(std::format(
                "LindeAPI: LDF has more frames than the device's {} slave slots, {} frame(s) not observable", max_slots,
                dropped));
        }
    }
    // Start even with no frames: the slave still reports diagnostic frames.
    linde_channel.table_entry_counts[kSlaveTable] = slot;
    ScheduleStart(device, linde_channel.ch, kSlaveTable, slot);
}

// Channel configuration after the device is open; false = release the claim.
bool ConfigureChannel(LindeChannel& linde_channel, const IfaceConfig& config)
{
    LindeDevice& device = *linde_channel.dev;
    SetChannelOpen(device, linde_channel.ch, true);
    ControlOut(device, LIN_USB_BREQ_HOST_FORMAT, linde_channel.ch, lin_usb_host_config_t{.byte_order = 0xEF});

    const bool master = config.lin_node_mode == LinNodeMode::kMaster;
    const bool listen_only = config.lin_listen_only || config.lin_node_mode == LinNodeMode::kMonitor;

    constexpr uint8_t kProtocolMap[] = {LIN_USB_VERSION_1_3, LIN_USB_VERSION_2_0, LIN_USB_VERSION_2_1,
                                        LIN_USB_VERSION_2_2, LIN_USB_VERSION_2_2A};
    const auto protocol = static_cast<std::size_t>(config.lin_protocol);
    lin_usb_bus_config_t bus{
        .baudrate = config.lin_baudrate,
        .lin_version = protocol < std::size(kProtocolMap) ? kProtocolMap[protocol] : uint8_t{LIN_USB_VERSION_2_1},
        .break_length = 13, // standard LIN break
        .timebase_ms = config.lin_timebase_ms,
        .jitter_us = config.lin_jitter_us,
        .flags = (master && !listen_only) ? uint8_t{LIN_USB_FLAG_MASTER} : uint8_t{0},
    };
    if (listen_only)
    {
        bus.flags |= LIN_USB_FLAG_LISTEN_ONLY;
        if (!(device.features & LIN_USB_FEATURE_LISTEN_ONLY))
        {
            LogWarning("LindeAPI: device does not support listen-only mode, it will act as a silent slave instead");
        }
    }

    std::unique_ptr<LinDb> ldb;
    if (!config.lin_ldf_path.empty())
    {
        ldb = std::make_unique<LinDb>();
        if (!LinDbLoad(*ldb, config.lin_ldf_path))
        {
            ldb.reset();
        }
    }
    if (ldb)
    {
        const std::string diag_node = LinDbDiagNode(*ldb, master, config.lin_slave_node);
        const LinDiagTiming timing = LinDbDiagTiming(*ldb, diag_node);
        bus.slave_nad = LinDbNodeNad(*ldb, diag_node);
        bus.diag_stmin_ms = timing.st_min_ms;
        bus.diag_p2min_ms = timing.p2_min_ms;
        bus.diag_nas_ms = timing.n_as_ms;
        bus.diag_ncr_ms = timing.n_cr_ms;
    }

    // Stop first: the channel may still run from an earlier session, and the bus config
    // reprograms the UART and drops the previous schedule.
    if (!SetMode(device, linde_channel.ch, LIN_USB_MODE_STOP))
    {
        LogError(std::format("LindeAPI: setMode failed: {}", UsbVendorLastError(device.usb)));
        return false;
    }
    if (!ControlOut(device, LIN_USB_BREQ_BAUDRATE, linde_channel.ch, bus))
    {
        LogError(std::format("LindeAPI: setBusConfig failed: {}", UsbVendorLastError(device.usb)));
        return false;
    }

    linde_channel.table_entry_counts = {};
    if (listen_only)
    {
        // Monitor: no schedule; entry_count 0 leaves the device's tables untouched.
        if (!ScheduleStart(device, linde_channel.ch, 0, 0))
        {
            LogWarning(std::format("LindeAPI: start (listen-only) failed: {}", UsbVendorLastError(device.usb)));
        }
    }
    else if (master && ldb)
    {
        UploadMasterSchedule(linde_channel, config, *ldb);
    }
    else if (!master)
    {
        UploadSlaveSchedule(linde_channel, config, ldb.get());
    }
    return true;
}

bool LindeOpen(Iface& iface, const IfaceConfig& config)
{
    int dev_index = -1;
    int channel = -1;
    if (std::sscanf(iface.info.name.c_str(), "Linde%d_CH%d", &dev_index, &channel) != 2 || channel < 0 || channel >= kMaxChannels)
    {
        return false;
    }
    const auto it = std::ranges::find_if(devices, [&](const auto& candidate) { return candidate->index == dev_index; });
    if (it == devices.end())
    {
        LogError(std::format("LindeAPI: device {} not found, rescan interfaces", dev_index));
        return false;
    }
    auto linde_channel = std::make_unique<LindeChannel>();
    linde_channel->dev = *it;
    linde_channel->ch = static_cast<uint8_t>(channel);
    LindeDevice& device = *linde_channel->dev;

    std::lock_guard lock(device.open_mutex);
    if (device.open_count == 0)
    {
        if (!DeviceOpen(device))
        {
            LogError(std::format("LindeAPI: open failed: {}", UsbVendorLastError(device.usb)));
            return false;
        }
        device.reader = std::jthread(ReaderLoop, std::ref(device));
        ResetTimestampEpoch(device);
    }
    ++device.open_count;
    if (linde_channel->ch >= device.channel_count)
    {
        LogError(std::format("LindeAPI: channel {} not available (device has {})", channel, device.channel_count));
        ReleaseDevice(device, linde_channel->ch);
        return false;
    }
    if (!ConfigureChannel(*linde_channel, config))
    {
        ReleaseDevice(device, linde_channel->ch);
        return false;
    }
    IfaceSetImpl(iface, std::move(linde_channel));
    return true;
}

void LindeClose(Iface& iface)
{
    auto& linde_channel = IfaceImpl<LindeChannel>(iface);
    LindeDevice& device = *linde_channel.dev;
    std::lock_guard lock(device.open_mutex);
    SetMode(device, linde_channel.ch, LIN_USB_MODE_STOP);
    ReleaseDevice(device, linde_channel.ch);
}

// LIN has no immediate transmit: this sets the payload the matching publisher slot sends on
// its next schedule event. The device acknowledges it (see read()); TX is counted when the
// frame actually goes out.
bool LindeSend(Iface& iface, const BusMessage& msg)
{
    auto& linde_channel = IfaceImpl<LindeChannel>(iface);
    lin_usb_host_frame_t frame{
        .lin_id = static_cast<uint8_t>(msg.id),
        .channel = linde_channel.ch,
        .dlc = static_cast<uint8_t>(std::min<int>(msg.len, 8)),
        .flags = HasFlag(msg, bus_flag::kLinSleep) ? uint8_t{LIN_USB_FRAME_FLAG_SLEEP} : uint8_t{0},
    };
    std::memcpy(frame.data, msg.data.data(), frame.dlc);
    if (!SendFrame(*linde_channel.dev, frame))
    {
        ++linde_channel.tx_errors;
        LogError(std::format("LindeAPI: set frame data failed: {}", UsbVendorLastError(linde_channel.dev->usb)));
        return false;
    }
    return true;
}

int LindeRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    auto& linde_channel = IfaceImpl<LindeChannel>(iface);
    LindeDevice& device = *linde_channel.dev;
    std::array<lin_usb_host_frame_t, 64> frames;
    std::size_t count = 0;
    {
        std::unique_lock lock(device.queue_mutex);
        auto& queue = device.rx_queues[linde_channel.ch];
        if (!device.queue_cond.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !queue.empty(); }))
        {
            return 0;
        }
        count = std::min({queue.size(), frames.size(), static_cast<std::size_t>(max)});
        std::copy_n(queue.begin(), count, frames.begin());
        queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(count));
    }

    int message_count = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        const lin_usb_host_frame_t& frame = frames[i];
        if (frame.echo_id == LIN_USB_ECHO_ID_SET_DATA_ACK)
        {
            // Acknowledgement of a send(), not a bus event.
            if (frame.flags & LIN_USB_FRAME_FLAG_ERROR)
            {
                ++linde_channel.tx_errors;
                LogWarning(std::format(
                    "LindeAPI: LIN ID 0x{:02x} is not a publisher frame in the running schedule, data not updated",
                    frame.lin_id));
            }
            continue;
        }
        BusMessage& message = out[message_count++];
        LindeFrameToMessage(frame, message);
        message.iface = iface.index;
        message.ts_ns = (frame.timestamp_ms != 0 && device.timestamp_valid)
                      ? device.host_start_ns + (static_cast<int64_t>(frame.timestamp_ms) - device.device_start_ms) * 1'000'000
                      : NowNs();
        ++(HasFlag(message, bus_flag::kTx) ? linde_channel.tx : linde_channel.rx);
        if (IsErrorFrame(message))
        {
            ++linde_channel.rx_errors;
        }
    }
    return message_count;
}

void LindeStats(Iface& iface, IfaceStats& out)
{
    auto& linde_channel = IfaceImpl<LindeChannel>(iface);
    LindeDevice& device = *linde_channel.dev;
    out.rx_frames = linde_channel.rx;
    out.tx_frames = linde_channel.tx;
    out.rx_errors = linde_channel.rx_errors;
    out.tx_errors = linde_channel.tx_errors;
    out.state = IfaceState::kOk;
    if (device.features & LIN_USB_FEATURE_BUS_STATE)
    {
        lin_usb_bus_state_t bus_state{};
        if (!ControlIn(device, LIN_USB_BREQ_BUS_STATE, linde_channel.ch, &bus_state, sizeof(bus_state)))
        {
            out.state = IfaceState::kUnknown;
        }
        else
        {
            linde_channel.device_dropped = bus_state.dropped;
            switch (bus_state.state)
            {
            case LIN_USB_BUS_STATE_OK:
                out.state = IfaceState::kOk;
                break;
            case LIN_USB_BUS_STATE_PASSIVE:
                out.state = IfaceState::kPassive;
                break;
            case LIN_USB_BUS_STATE_BUS_OFF:
                out.state = IfaceState::kBusOff;
                break;
            case LIN_USB_BUS_STATE_ERROR:
                out.state = IfaceState::kWarning;
                break;
            case LIN_USB_BUS_STATE_STOPPED:
            case LIN_USB_BUS_STATE_SLEEPING: // open, bus idle until the next wakeup
                out.state = IfaceState::kStopped;
                break;
            default:
                out.state = IfaceState::kUnknown;
                break;
            }
        }
    }
    std::lock_guard lock(device.queue_mutex);
    // Host queue drops plus frames the device itself could not queue.
    out.rx_overruns = device.rx_overruns[linde_channel.ch] + linde_channel.device_dropped;
}

// The LIN ops below may be called from the UI; like iface_send they need the interface open.
void LindeSleepWakeup(Iface& iface, bool wakeup)
{
    auto& linde_channel = IfaceImpl<LindeChannel>(iface);
    ControlOut(*linde_channel.dev, LIN_USB_BREQ_SLEEP_WAKEUP, linde_channel.ch,
                lin_usb_sleep_wakeup_t{.command = wakeup ? uint8_t{1} : uint8_t{0}});
}

void LindeSetSchedule(Iface& iface, uint8_t table)
{
    auto& linde_channel = IfaceImpl<LindeChannel>(iface);
    if (table >= kMaxTables)
    {
        LogWarning(std::format("LindeAPI: schedule table {} out of range", table));
        return;
    }
    SetMode(*linde_channel.dev, linde_channel.ch, LIN_USB_MODE_STOP);
    if (linde_channel.table_entry_counts[table] > 0)
    {
        ScheduleStart(*linde_channel.dev, linde_channel.ch, table, linde_channel.table_entry_counts[table]);
    }
}

void LindeDiagRequest(Iface& iface, uint8_t nad, std::span<const uint8_t> data)
{
    auto& linde_channel = IfaceImpl<LindeChannel>(iface);
    lin_usb_host_frame_t frame{.lin_id = 0x3C, .channel = linde_channel.ch, .dlc = 8}; // MasterReq
    frame.data[0] = nad;
    std::copy_n(data.begin(), std::min<std::size_t>(data.size(), 7), frame.data + 1);
    SendFrame(*linde_channel.dev, frame);
}

} // namespace

void LindeFrameToMessage(const lin_usb_host_frame_t& frame, BusMessage& message) noexcept
{
    message = BusMessage{
        // The firmware reports the protected id (parity in bits 6/7); BusMessage carries the plain id.
        .id = frame.lin_id & 0x3Fu,
        .type = BusType::kLin,
    };
    SetLength(message, std::min<int>(frame.dlc, 8));
    std::memcpy(message.data.data(), frame.data, message.len);
    // Every frame arrives with echo_id RX; SUBSCRIBER clear = this node put the data on the bus.
    if (!(frame.flags & LIN_USB_FRAME_FLAG_SUBSCRIBER))
    {
        message.flags |= bus_flag::kTx;
    }
    if (frame.flags & LIN_USB_FRAME_FLAG_SLEEP)
    {
        message.flags |= bus_flag::kLinSleep;
    }
    if (frame.flags & LIN_USB_FRAME_FLAG_WAKEUP)
    {
        message.flags |= bus_flag::kLinWakeup;
    }
    if (frame.flags & LIN_USB_FRAME_FLAG_ERROR)
    {
        // An unanswered frame also leaves VALID clear, so only an answered one has a checksum error.
        if (!(frame.flags & LIN_USB_FRAME_FLAG_RESPONDED))
        {
            message.errors = bus_error::kLinNotResponded;
        }
        else if (!(frame.flags & LIN_USB_FRAME_FLAG_VALID))
        {
            message.errors = bus_error::kLinChecksumError;
        }
        else
        {
            message.errors = bus_error::kGeneric;
        }
    }
}

extern const DriverOps kLindeDriver = {
    .name = "LindeAPI",
    .enumerate = LindeEnumerate,
    .open = LindeOpen,
    .close = LindeClose,
    .send = LindeSend,
    .read = LindeRead,
    .stats = LindeStats,
    .lin_sleep_wakeup = LindeSleepWakeup,
    .lin_set_schedule = LindeSetSchedule,
    .lin_diag_request = LindeDiagRequest,
};
