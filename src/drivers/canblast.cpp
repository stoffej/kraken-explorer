/*
  Copyright (c) 2022 Ethan Zonca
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

// CANblaster: CAN frames streamed over UDP by a CANblaster server.
//   discovery  server -> multicast 239.255.43.21:20000  {"protocol":"CANblaster","version":1}
//   frames     server -> client :20001                   struct can_frame / canfd_frame
//   heartbeat  client -> server :20002                   "Heartbeat" once per second

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <regex>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/net.h"
#include "core/socket_can.h"
#include "drivers/driver.h"

bool canblast_enabled = false;

// Discovery datagram: exactly {"protocol":"CANblaster","version":1}, either key order, any
// whitespace. Not in the anonymous namespace so tests/canblast can call it directly.
bool IsDiscovery(const char* data, std::size_t size)
{
    static const std::regex kRe(R"(\s*\{\s*(?:"protocol"\s*:\s*"CANblaster"\s*,\s*"version"\s*:\s*1)"
                               R"(|"version"\s*:\s*1\s*,\s*"protocol"\s*:\s*"CANblaster")\s*\}\s*)");
    return std::regex_match(data, data + size, kRe);
}

namespace
{

using Clock = std::chrono::steady_clock;

constexpr uint16_t kDiscoveryPort = 20000;
constexpr uint16_t kFramePort = 20001;
constexpr uint16_t kHeartbeatPort = 20002;
constexpr const char* kDiscoveryGroup = "239.255.43.21";
constexpr auto kDiscoveryTime = std::chrono::seconds(2);
constexpr auto kHeartbeatInterval = std::chrono::seconds(1);

struct CanBlast
{
    int fd = -1;
    sockaddr_in server{};
    Clock::time_point last_heartbeat{};
    std::atomic<uint64_t> rx_frames{0};
    std::atomic<uint64_t> rx_errors{0};
    std::atomic<uint64_t> tx_dropped{0};
};

// UDP socket bound to INADDR_ANY:port, -1 on failure.
int BindUdp(uint16_t port, bool share)
{
    const int fd = NetSocket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0)
    {
        return -1;
    }
    if (share)
    {
        const int one = 1;
        NetSetsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        NetClose(fd);
        return -1;
    }
    return fd;
}

void CanblastEnumerate(std::vector<IfaceInfo>& out)
{
    if (!canblast_enabled)
    {
        return;
    }
    const int fd = BindUdp(kDiscoveryPort, true);
    if (fd < 0)
    {
        LogWarning(std::format("CANblaster: cannot listen on UDP port {}", kDiscoveryPort));
        return;
    }
    ip_mreq group{};
    inet_pton(AF_INET, kDiscoveryGroup, &group.imr_multiaddr);
    group.imr_interface.s_addr = htonl(INADDR_ANY);
    NetSetsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group));

    // ponytail: blocks the main thread for the whole discovery window, as the Qt driver did; a worker if the freeze at Reload bothers.
    std::vector<std::string> servers;
    const auto deadline = Clock::now() + kDiscoveryTime;
    for (auto now = Clock::now(); now < deadline; now = Clock::now())
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (NetWaitReadable(fd, static_cast<int>(left) + 1) <= 0)
        {
            continue;
        }
        std::array<char, 1024> buf{};
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const auto received = NetRecvfrom(fd, buf.data(), buf.size(), false, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (received <= 0)
        {
            continue;
        }
        if (!IsDiscovery(buf.data(), static_cast<std::size_t>(received)))
        {
            LogWarning("CANblaster: ignoring invalid discovery datagram");
            continue;
        }
        std::array<char, INET_ADDRSTRLEN> address{};
        inet_ntop(AF_INET, &from.sin_addr, address.data(), address.size());
        if (std::ranges::find(servers, address.data()) == servers.end())
        {
            servers.emplace_back(address.data());
        }
    }
    NetClose(fd);
    LogInfo(std::format("CANblaster: found {} server(s)", servers.size()));

    std::vector<CanTiming> bitrates;
    for (unsigned br : {10000U, 20000U, 50000U, 83333U, 100000U, 125000U, 250000U, 500000U, 800000U, 1000000U})
    {
        for (unsigned br_fd : {0U, 2000000U, 5000000U})
        {
            bitrates.push_back({.bitrate = br, .bitrate_fd = br_fd});
        }
    }
    for (auto& server : servers)
    {
        out.push_back({
            .name = server,
            .details = std::format("CANblaster server at {}", server),
            .version = "1",
            .bus_type = BusType::kCan,
            .capabilities = iface_cap::kConfigOs | iface_cap::kListenOnly | iface_cap::kAutoRestart,
            .bitrates = bitrates,
        });
    }
}

bool CanblastOpen(Iface& iface, const IfaceConfig&)
{
    auto can_blast = std::make_unique<CanBlast>();
    can_blast->server.sin_family = AF_INET;
    can_blast->server.sin_port = htons(kHeartbeatPort);
    if (inet_pton(AF_INET, iface.info.name.c_str(), &can_blast->server.sin_addr) != 1)
    {
        LogError(std::format("CANblaster: invalid server address {}", iface.info.name));
        return false;
    }
    // ponytail: one socket per interface on a fixed port, so only one CANblaster server
    // can be open at a time (as before); demux on the sender address if that matters
    can_blast->fd = BindUdp(kFramePort, false);
    if (can_blast->fd < 0)
    {
        LogError(std::format("CANblaster: cannot bind UDP port {}", kFramePort));
        return false;
    }
    IfaceSetImpl(iface, std::move(can_blast));
    return true;
}

void CanblastClose(Iface& iface)
{
    if (iface.impl)
    {
        NetClose(IfaceImpl<CanBlast>(iface).fd);
    }
    iface.impl.reset();
}

// The CANblaster protocol has no TX direction.
bool CanblastSend(Iface& iface, const BusMessage&)
{
    ++IfaceImpl<CanBlast>(iface).tx_dropped;
    return false;
}

void Heartbeat(CanBlast& can_blast)
{
    const auto now = Clock::now();
    if (now - can_blast.last_heartbeat < kHeartbeatInterval)
    {
        return;
    }
    can_blast.last_heartbeat = now;
    constexpr char kMsg[] = "Heartbeat";
    ::sendto(can_blast.fd, kMsg, sizeof(kMsg) - 1, 0, reinterpret_cast<const sockaddr*>(&can_blast.server), sizeof(can_blast.server));
}

int CanblastRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    auto& can_blast = IfaceImpl<CanBlast>(iface);
    Heartbeat(can_blast);

    const int ready = NetWaitReadable(can_blast.fd, std::min(timeout_ms, 1000));
    if (ready <= 0)
    {
        return ready == 0 ? 0 : -1;
    }

    int count = 0;
    while (count < max)
    {
        std::array<uint8_t, socket_can::kCanfdMtu> buf{};
        sockaddr_in from{};
        socklen_t from_len = sizeof(from);
        const auto nbytes = NetRecvfrom(can_blast.fd, buf.data(), buf.size(), true, reinterpret_cast<sockaddr*>(&from), &from_len);
        if (nbytes < 0)
        {
            break; // EAGAIN; a UDP socket has no hang-up to report
        }
        const auto size = static_cast<std::size_t>(nbytes);
        if (from.sin_addr.s_addr != can_blast.server.sin_addr.s_addr
            || (size != socket_can::kCanMtu && size != socket_can::kCanfdMtu))
        {
            ++can_blast.rx_errors;
            continue;
        }

        BusMessage& message = out[count++];
        message = BusMessage{.iface = iface.index};
        message.ts_ns = NowNs();
        socket_can::DecodeFrame(buf.data(), size, message); // host byte order, as the Qt driver read it
        ++can_blast.rx_frames;
    }
    return count;
}

void CanblastStats(Iface& iface, IfaceStats& out)
{
    const auto& can_blast = IfaceImpl<CanBlast>(iface);
    out.state = IfaceState::kOk;
    out.rx_frames = can_blast.rx_frames;
    out.rx_errors = can_blast.rx_errors;
    out.tx_dropped = can_blast.tx_dropped;
}

} // namespace

extern const DriverOps kCanblastDriver = {
    .name = "CANblaster",
    .enumerate = CanblastEnumerate,
    .open = CanblastOpen,
    .close = CanblastClose,
    .send = CanblastSend,
    .read = CanblastRead,
    .stats = CanblastStats,
};
