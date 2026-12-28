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
bool ControlOut(LindeDevice& d, uint8_t breq, uint16_t value, const T& data)
{
    std::shared_lock handle(d.handle_lock);
    std::lock_guard lock(d.control_mutex);
    return UsbVendorControlOut(d.usb, breq, value, &data, sizeof(T), kCtrlTimeoutMs) == UsbStatus::kOk;
}

bool ControlIn(LindeDevice& d, uint8_t breq, uint16_t value, void* data, uint16_t len)
{
    std::shared_lock handle(d.handle_lock);
    std::lock_guard lock(d.control_mutex);
    return UsbVendorControlIn(d.usb, breq, value, data, len, kCtrlTimeoutMs) == UsbStatus::kOk;
}

bool SendFrame(LindeDevice& d, const lin_usb_host_frame_t& frame)
{
    std::shared_lock handle(d.handle_lock);
    std::lock_guard lock(d.write_mutex);
    return UsbVendorBulkWrite(d.usb, &frame, sizeof(frame), kCtrlTimeoutMs) == UsbStatus::kOk;
}

bool SetMode(LindeDevice& d, uint8_t ch, uint8_t mode)
{
    return ControlOut(d, LIN_USB_BREQ_MODE, ch, lin_usb_mode_t{.mode = mode});
}

bool ScheduleStart(LindeDevice& d, uint8_t ch, uint8_t table, uint8_t entry_count)
{
    return ControlOut(d, LIN_USB_BREQ_MODE, ch,
                       lin_usb_mode_t{.mode = LIN_USB_MODE_START, .table_id = table, .entry_count = entry_count});
}

bool UploadScheduleEntry(LindeDevice& d, uint8_t ch, uint8_t table, uint8_t slot, lin_usb_schedule_entry_t entry)
{
    entry.table_id = table;
    // wValue: slot index in the high byte, channel in the low byte
    return ControlOut(d, LIN_USB_BREQ_SCHEDULE, static_cast<uint16_t>((slot << 8) | ch), entry);
}

bool DeviceOpen(LindeDevice& d)
{
    if (!UsbVendorOpen(d.usb, kUsbId, d.index))
    {
        return false;
    }
    lin_usb_device_config_t cfg{};
    if (!ControlIn(d, LIN_USB_BREQ_DEVICE_CONFIG, 0, &cfg, sizeof(cfg)))
    {
        UsbVendorClose(d.usb);
        return false;
    }
    // Unsigned so icount 0xFF cannot wrap to zero channels.
    const unsigned reported = cfg.icount + 1u;
    if (reported > kMaxChannels)
    {
        LogWarning(std::format("LindeAPI: device reports {} channels, only the first {} are supported", reported,
                                kMaxChannels));
    }
    d.channel_count = static_cast<uint8_t>(std::min<unsigned>(reported, kMaxChannels));
    d.schedule_tables = cfg.schedule_tables;
    // Older firmware leaves the field zero; fall back to the historic value.
    d.schedule_entries = cfg.schedule_entries ? cfg.schedule_entries : uint8_t{LIN_USB_MAX_SCHEDULE_ENTRIES};
    d.features = cfg.features;
    d.sw_version = cfg.sw_version;
    d.hw_version = cfg.hw_version;

    std::lock_guard lock(d.queue_mutex);
    for (auto& q : d.rx_queues)
    {
        q.clear();
    }
    d.channel_open = {};
    d.rx_overruns = {};
    return true;
}

void DeviceClose(LindeDevice& d)
{
    std::unique_lock lock(d.handle_lock);
    UsbVendorClose(d.usb);
    d.channel_count = 0;
}

void ReaderLoop(std::stop_token stop, LindeDevice& d)
{
    bool error_logged = false;
    while (!stop.stop_requested())
    {
        lin_usb_host_frame_t frame{};
        int transferred = 0;
        const UsbStatus status = UsbVendorBulkRead(d.usb, &frame, sizeof(frame), transferred, kBulkTimeoutMs);
        if (status == UsbStatus::kTimeout)
        {
            continue;
        }
        if (status != UsbStatus::kOk)
        {
            // An unplugged device fails immediately: log once and back off.
            if (!error_logged)
            {
                LogError(std::format("LindeAPI: USB read failed: {}", UsbVendorLastError(d.usb)));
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
        if (ch >= d.channel_count)
        {
            LogError(std::format("LindeAPI: received frame for invalid channel {}", ch));
            continue;
        }
        std::lock_guard lock(d.queue_mutex);
        // Frames for a closed channel would be delivered stale on its next open.
        if (!d.channel_open[ch])
        {
            continue;
        }
        auto& q = d.rx_queues[ch];
        if (q.size() >= kMaxQueuedFrames)
        {
            q.pop_front();
            ++d.rx_overruns[ch];
        }
        q.push_back(frame);
        d.queue_cond.notify_all();
    }
}

void ReaderStop(LindeDevice& d)
{
    d.reader = {};
    std::lock_guard lock(d.queue_mutex);
    for (auto& q : d.rx_queues)
    {
        q.clear();
    }
}

void SetChannelOpen(LindeDevice& d, uint8_t ch, bool open)
{
    std::lock_guard lock(d.queue_mutex);
    d.channel_open[ch] = open;
    d.rx_queues[ch].clear();
    if (open)
    {
        d.rx_overruns[ch] = 0;
    }
    d.queue_cond.notify_all();
}

void ResetTimestampEpoch(LindeDevice& d)
{
    uint32_t ts = 0;
    // The device clock is shared by all channels; channel 0 always exists.
    const bool ok = ControlIn(d, LIN_USB_BREQ_TIMESTAMP, 0, &ts, sizeof(ts));
    d.device_start_ms = ts;
    d.host_start_ns = NowNs();
    d.timestamp_valid = ok && (d.features & LIN_USB_FEATURE_TIMESTAMP);
}

// Undoes a channel's claim on its device; caller holds open_mutex.
void ReleaseDevice(LindeDevice& d, uint8_t ch)
{
    SetChannelOpen(d, ch, false);
    if (--d.open_count == 0)
    {
        ReaderStop(d);
        DeviceClose(d);
    }
}

std::string IfaceName(int device, int ch)
{
    return std::format("Linde{}_CH{}", device, ch);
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
void FillDefaultPayload(const IfaceConfig& config, lin_usb_schedule_entry_t& se)
{
    if (auto it = config.lin_frame_defaults.find(se.lin_id); it != config.lin_frame_defaults.end())
    {
        std::copy_n(it->second.begin(), std::min<std::size_t>({it->second.size(), se.dlc, sizeof(se.data)}), se.data);
    }
}

// Master: uploads the LDF schedule tables and starts the selected one.
void UploadMasterSchedule(LindeChannel& c, const IfaceConfig& config, const LinDb& ldb)
{
    LindeDevice& d = *c.dev;
    const int device_tables = d.schedule_tables > 0 ? d.schedule_tables : kMaxTables;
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
        const int entry_count = std::min(static_cast<int>(entries.size()), static_cast<int>(d.schedule_entries));
        if (static_cast<int>(entries.size()) > entry_count)
        {
            LogWarning(std::format("LindeAPI: schedule table {} has {} entries, device supports {}; extra entries ignored",
                                    t, entries.size(), d.schedule_entries));
        }
        for (int s = 0; s < entry_count; ++s)
        {
            const LinScheduleEntry& le = entries[static_cast<std::size_t>(s)];
            lin_usb_schedule_entry_t se{
                .lin_id = le.frame_id,
                // 0 = device is publisher (TX), 1 = subscriber (RX)
                .direction = le.is_master_publisher ? uint8_t{0} : uint8_t{1},
                .dlc = le.dlc,
                .flags = le.is_sporadic ? uint8_t{LIN_USB_FRAME_FLAG_SPORADIC} : uint8_t{0},
                .period_ms = le.delay_ms,
            };
            if (le.is_master_publisher)
            {
                FillDefaultPayload(config, se);
            }
            if (!UploadScheduleEntry(d, c.ch, static_cast<uint8_t>(t), static_cast<uint8_t>(s), se))
            {
                LogWarning(std::format("LindeAPI: uploadScheduleEntry failed for table {} slot {}", t, s));
            }
        }
        c.table_entry_counts[static_cast<std::size_t>(t)] = static_cast<uint8_t>(entry_count);
    }
    if (table_count == 0)
    {
        LogWarning("LindeAPI: LDF has no schedule tables, master schedule not started");
        return;
    }
    const auto active = static_cast<uint8_t>(std::clamp(static_cast<int>(config.lin_schedule_table_index), 0, table_count - 1));
    if (!ScheduleStart(d, c.ch, active, c.table_entry_counts[active]))
    {
        LogWarning(std::format("LindeAPI: scheduleStart failed: {}", UsbVendorLastError(d.usb)));
    }
}

// Slave: the firmware only reacts to PIDs in the active table. Frames this node publishes
// go in as publisher entries (it answers them), every other LDF frame as a subscriber
// entry so it is reported. Deduplicated by id; if slots run out, publishing wins.
void UploadSlaveSchedule(LindeChannel& c, const IfaceConfig& config, const LinDb* ldb)
{
    constexpr uint8_t kSlaveTable = 0;
    LindeDevice& d = *c.dev;
    const unsigned max_slots = d.schedule_entries;
    uint8_t slot = 0;
    if (ldb)
    {
        std::set<uint8_t> uploaded;
        int dropped = 0;
        for (const bool publisher_pass : {true, false})
        {
            for (const auto& table : ldb->schedule_tables)
            {
                for (const LinScheduleEntry& le : table.entries)
                {
                    if ((le.publisher_name == config.lin_slave_node) != publisher_pass || uploaded.contains(le.frame_id))
                    {
                        continue;
                    }
                    if (slot >= max_slots)
                    {
                        ++dropped;
                        continue;
                    }
                    uploaded.insert(le.frame_id);
                    lin_usb_schedule_entry_t se{
                        .lin_id = le.frame_id,
                        // 0 = this slave answers the header, 1 = another node does
                        .direction = publisher_pass ? uint8_t{0} : uint8_t{1},
                        .dlc = le.dlc,
                    };
                    if (publisher_pass)
                    {
                        FillDefaultPayload(config, se);
                    }
                    if (!UploadScheduleEntry(d, c.ch, kSlaveTable, slot, se))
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
    c.table_entry_counts[kSlaveTable] = slot;
    ScheduleStart(d, c.ch, kSlaveTable, slot);
}

// Channel configuration after the device is open; false = release the claim.
bool ConfigureChannel(LindeChannel& c, const IfaceConfig& config)
{
    LindeDevice& d = *c.dev;
    SetChannelOpen(d, c.ch, true);
    ControlOut(d, LIN_USB_BREQ_HOST_FORMAT, c.ch, lin_usb_host_config_t{.byte_order = 0xEF});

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
        if (!(d.features & LIN_USB_FEATURE_LISTEN_ONLY))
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
    if (!SetMode(d, c.ch, LIN_USB_MODE_STOP))
    {
        LogError(std::format("LindeAPI: setMode failed: {}", UsbVendorLastError(d.usb)));
        return false;
    }
    if (!ControlOut(d, LIN_USB_BREQ_BAUDRATE, c.ch, bus))
    {
        LogError(std::format("LindeAPI: setBusConfig failed: {}", UsbVendorLastError(d.usb)));
        return false;
    }

    c.table_entry_counts = {};
    if (listen_only)
    {
        // Monitor: no schedule; entry_count 0 leaves the device's tables untouched.
        if (!ScheduleStart(d, c.ch, 0, 0))
        {
            LogWarning(std::format("LindeAPI: start (listen-only) failed: {}", UsbVendorLastError(d.usb)));
        }
    }
    else if (master && ldb)
    {
        UploadMasterSchedule(c, config, *ldb);
    }
    else if (!master)
    {
        UploadSlaveSchedule(c, config, ldb.get());
    }
    return true;
}

bool LindeOpen(Iface& iface, const IfaceConfig& config)
{
    int dev_index = -1;
    int ch = -1;
    if (std::sscanf(iface.info.name.c_str(), "Linde%d_CH%d", &dev_index, &ch) != 2 || ch < 0 || ch >= kMaxChannels)
    {
        return false;
    }
    const auto it = std::ranges::find_if(devices, [&](const auto& d) { return d->index == dev_index; });
    if (it == devices.end())
    {
        LogError(std::format("LindeAPI: device {} not found, rescan interfaces", dev_index));
        return false;
    }
    auto c = std::make_unique<LindeChannel>();
    c->dev = *it;
    c->ch = static_cast<uint8_t>(ch);
    LindeDevice& d = *c->dev;

    std::lock_guard lock(d.open_mutex);
    if (d.open_count == 0)
    {
        if (!DeviceOpen(d))
        {
            LogError(std::format("LindeAPI: open failed: {}", UsbVendorLastError(d.usb)));
            return false;
        }
        d.reader = std::jthread(ReaderLoop, std::ref(d));
        ResetTimestampEpoch(d);
    }
    ++d.open_count;
    if (c->ch >= d.channel_count)
    {
        LogError(std::format("LindeAPI: channel {} not available (device has {})", ch, d.channel_count));
        ReleaseDevice(d, c->ch);
        return false;
    }
    if (!ConfigureChannel(*c, config))
    {
        ReleaseDevice(d, c->ch);
        return false;
    }
    IfaceSetImpl(iface, std::move(c));
    return true;
}

void LindeClose(Iface& iface)
{
    auto& c = IfaceImpl<LindeChannel>(iface);
    LindeDevice& d = *c.dev;
    std::lock_guard lock(d.open_mutex);
    SetMode(d, c.ch, LIN_USB_MODE_STOP);
    ReleaseDevice(d, c.ch);
}

// LIN has no immediate transmit: this sets the payload the matching publisher slot sends on
// its next schedule event. The device acknowledges it (see read()); TX is counted when the
// frame actually goes out.
bool LindeSend(Iface& iface, const BusMessage& msg)
{
    auto& c = IfaceImpl<LindeChannel>(iface);
    lin_usb_host_frame_t frame{
        .lin_id = static_cast<uint8_t>(msg.id),
        .channel = c.ch,
        .dlc = static_cast<uint8_t>(std::min<int>(msg.len, 8)),
        .flags = HasFlag(msg, bus_flag::kLinSleep) ? uint8_t{LIN_USB_FRAME_FLAG_SLEEP} : uint8_t{0},
    };
    std::memcpy(frame.data, msg.data.data(), frame.dlc);
    if (!SendFrame(*c.dev, frame))
    {
        ++c.tx_errors;
        LogError(std::format("LindeAPI: set frame data failed: {}", UsbVendorLastError(c.dev->usb)));
        return false;
    }
    return true;
}

int LindeRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    auto& c = IfaceImpl<LindeChannel>(iface);
    LindeDevice& d = *c.dev;
    std::array<lin_usb_host_frame_t, 64> frames;
    std::size_t count = 0;
    {
        std::unique_lock lock(d.queue_mutex);
        auto& q = d.rx_queues[c.ch];
        if (!d.queue_cond.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !q.empty(); }))
        {
            return 0;
        }
        count = std::min({q.size(), frames.size(), static_cast<std::size_t>(max)});
        std::copy_n(q.begin(), count, frames.begin());
        q.erase(q.begin(), q.begin() + static_cast<std::ptrdiff_t>(count));
    }

    int n = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        const lin_usb_host_frame_t& f = frames[i];
        if (f.echo_id == LIN_USB_ECHO_ID_SET_DATA_ACK)
        {
            // Acknowledgement of a send(), not a bus event.
            if (f.flags & LIN_USB_FRAME_FLAG_ERROR)
            {
                ++c.tx_errors;
                LogWarning(std::format(
                    "LindeAPI: LIN ID 0x{:02x} is not a publisher frame in the running schedule, data not updated",
                    f.lin_id));
            }
            continue;
        }
        BusMessage& m = out[n++];
        LindeFrameToMessage(f, m);
        m.iface = iface.index;
        m.ts_ns = (f.timestamp_ms != 0 && d.timestamp_valid)
                      ? d.host_start_ns + (static_cast<int64_t>(f.timestamp_ms) - d.device_start_ms) * 1'000'000
                      : NowNs();
        ++(HasFlag(m, bus_flag::kTx) ? c.tx : c.rx);
        if (IsErrorFrame(m))
        {
            ++c.rx_errors;
        }
    }
    return n;
}

void LindeStats(Iface& iface, IfaceStats& out)
{
    auto& c = IfaceImpl<LindeChannel>(iface);
    LindeDevice& d = *c.dev;
    out.rx_frames = c.rx;
    out.tx_frames = c.tx;
    out.rx_errors = c.rx_errors;
    out.tx_errors = c.tx_errors;
    out.state = IfaceState::kOk;
    if (d.features & LIN_USB_FEATURE_BUS_STATE)
    {
        lin_usb_bus_state_t hw{};
        if (!ControlIn(d, LIN_USB_BREQ_BUS_STATE, c.ch, &hw, sizeof(hw)))
        {
            out.state = IfaceState::kUnknown;
        }
        else
        {
            c.device_dropped = hw.dropped;
            switch (hw.state)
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
    std::lock_guard lock(d.queue_mutex);
    // Host queue drops plus frames the device itself could not queue.
    out.rx_overruns = d.rx_overruns[c.ch] + c.device_dropped;
}

// The LIN ops below may be called from the UI; like iface_send they need the interface open.
void LindeSleepWakeup(Iface& iface, bool wakeup)
{
    auto& c = IfaceImpl<LindeChannel>(iface);
    ControlOut(*c.dev, LIN_USB_BREQ_SLEEP_WAKEUP, c.ch,
                lin_usb_sleep_wakeup_t{.command = wakeup ? uint8_t{1} : uint8_t{0}});
}

void LindeSetSchedule(Iface& iface, uint8_t table)
{
    auto& c = IfaceImpl<LindeChannel>(iface);
    if (table >= kMaxTables)
    {
        LogWarning(std::format("LindeAPI: schedule table {} out of range", table));
        return;
    }
    SetMode(*c.dev, c.ch, LIN_USB_MODE_STOP);
    if (c.table_entry_counts[table] > 0)
    {
        ScheduleStart(*c.dev, c.ch, table, c.table_entry_counts[table]);
    }
}

void LindeDiagRequest(Iface& iface, uint8_t nad, std::span<const uint8_t> data)
{
    auto& c = IfaceImpl<LindeChannel>(iface);
    lin_usb_host_frame_t frame{.lin_id = 0x3C, .channel = c.ch, .dlc = 8}; // MasterReq
    frame.data[0] = nad;
    std::copy_n(data.begin(), std::min<std::size_t>(data.size(), 7), frame.data + 1);
    SendFrame(*c.dev, frame);
}

} // namespace

void LindeFrameToMessage(const lin_usb_host_frame_t& f, BusMessage& m) noexcept
{
    m = BusMessage{
        // The firmware reports the protected id (parity in bits 6/7); BusMessage carries the plain id.
        .id = f.lin_id & 0x3Fu,
        .type = BusType::kLin,
    };
    SetLength(m, std::min<int>(f.dlc, 8));
    std::memcpy(m.data.data(), f.data, m.len);
    // Every frame arrives with echo_id RX; SUBSCRIBER clear = this node put the data on the bus.
    if (!(f.flags & LIN_USB_FRAME_FLAG_SUBSCRIBER))
    {
        m.flags |= bus_flag::kTx;
    }
    if (f.flags & LIN_USB_FRAME_FLAG_SLEEP)
    {
        m.flags |= bus_flag::kLinSleep;
    }
    if (f.flags & LIN_USB_FRAME_FLAG_WAKEUP)
    {
        m.flags |= bus_flag::kLinWakeup;
    }
    if (f.flags & LIN_USB_FRAME_FLAG_ERROR)
    {
        // An unanswered frame also leaves VALID clear, so only an answered one has a checksum error.
        if (!(f.flags & LIN_USB_FRAME_FLAG_RESPONDED))
        {
            m.errors = bus_error::kLinNotResponded;
        }
        else if (!(f.flags & LIN_USB_FRAME_FLAG_VALID))
        {
            m.errors = bus_error::kLinChecksumError;
        }
        else
        {
            m.errors = bus_error::kGeneric;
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
