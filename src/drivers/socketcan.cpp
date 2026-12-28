/*
  Copyright (c) 2015, 2016 Hubert Denkmair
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

// SocketCAN: raw CAN sockets for I/O, libnl for enumeration and statistics, `ip link`
// (through pkexec when not root) for the bit timing.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/socket_can.h"
#include "drivers/driver.h"

#include <net/if.h> // before any <linux/if.h>, see <linux/libc-compat.h>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <linux/can.h>
#include <linux/can/error.h>
#include <linux/can/netlink.h>
#include <linux/can/raw.h>
#include <linux/if_arp.h>
#include <netlink/route/link.h>
#include <netlink/version.h>
#include <netlink/route/link/can.h>

extern char** environ;

namespace
{

struct SocketCan
{
    int fd = -1;
    int ifindex = 0;
    bool canfd = false;
    std::atomic<uint32_t> socket_drops{0}; // SO_RXQ_OVFL: frames the socket buffer dropped
};

// One libnl route socket + link cache for the duration of a call.
struct NlLinks
{
    nl_sock* sock = nullptr;
    nl_cache* cache = nullptr;
};

bool NlLinksOpen(NlLinks& nl_links)
{
    nl_links.sock = nl_socket_alloc();
    if (!nl_links.sock || nl_connect(nl_links.sock, NETLINK_ROUTE) < 0)
    {
        return false;
    }
    const int result = rtnl_link_alloc_cache(nl_links.sock, AF_UNSPEC, &nl_links.cache);
    if (result < 0)
    {
        LogError(std::format("Could not access netlink device list: {}", result));
        return false;
    }
    return true;
}

void NlLinksClose(NlLinks& nl_links)
{
    if (nl_links.cache)
    {
        nl_cache_free(nl_links.cache);
    }
    if (nl_links.sock)
    {
        nl_close(nl_links.sock);
        nl_socket_free(nl_links.sock);
    }
}

bool LinkIsVcan(rtnl_link* link)
{
    const char* type = rtnl_link_get_type(link);
    return type && std::strcmp(type, "vcan") == 0;
}

constexpr unsigned kClassicBitrates[] = {10000, 20000, 50000, 83333, 100000, 125000, 250000, 500000, 800000, 1000000};

std::vector<CanTiming> SocketcanBitrates(bool canfd)
{
    constexpr unsigned kSamplePoints[] = {500, 625, 750, 875};
    constexpr unsigned kFdBitrates[] = {500000, 1000000, 2000000, 4000000, 5000000, 8000000};
    std::vector<CanTiming> out;
    for (unsigned br : kClassicBitrates)
    {
        for (unsigned sp : kSamplePoints)
        {
            out.push_back({.bitrate = br, .sample_point = sp});
        }
    }
    if (canfd)
    {
        for (unsigned br : kClassicBitrates)
        {
            for (unsigned fdbr : kFdBitrates)
            {
                out.push_back({.bitrate = br, .bitrate_fd = fdbr, .sample_point = 800, .sample_point_fd = 800});
            }
        }
    }
    return out;
}

void SocketcanEnumerate(std::vector<IfaceInfo>& out)
{
    utsname uts{};
    const std::string version = uname(&uts) == 0 ? uts.release : "";

    NlLinks nl_links;
    if (NlLinksOpen(nl_links))
    {
        for (nl_object* obj = nl_cache_get_first(nl_links.cache); obj; obj = nl_cache_get_next(obj))
        {
            auto* link = reinterpret_cast<rtnl_link*>(obj);
            if (rtnl_link_get_arptype(link) != ARPHRD_CAN)
            {
                continue;
            }
            const bool vcan = LinkIsVcan(link);
            const bool canfd = vcan || rtnl_link_get_mtu(link) >= CANFD_MTU; // CAN XL links (mtu 2060) do FD too
            uint32_t caps = iface_cap::kConfigOs | iface_cap::kListenOnly | iface_cap::kAutoRestart;
            if (canfd)
            {
                caps |= iface_cap::kCanfd;
            }
            const char* type = rtnl_link_get_type(link);
            out.push_back({
                .name = rtnl_link_get_name(link),
                .details = type ? type : "can",
                .version = version,
                .capabilities = caps,
                .bitrates = SocketcanBitrates(canfd),
                .up = (rtnl_link_get_flags(link) & IFF_UP) != 0,
            });
        }
    }
    NlLinksClose(nl_links);
}

} // namespace

// ponytail: at Start (SocketcanConfigure) this blocks the main thread while pkexec asks for
// a password, as the Qt version did; the GUI link buttons run it on a worker thread. Run Start on link_worker too if the freeze matters.
IpResult SocketcanRunIp(const std::vector<std::string>& args)
{
    std::vector<std::string> cmd = IpCommand(args, geteuid() == 0);

    std::string line;
    std::vector<char*> argv;
    for (auto& arg : cmd)
    {
        argv.push_back(arg.data());
        line += (line.empty() ? "" : " ") + arg;
    }
    argv.push_back(nullptr);
    LogInfo(line);

    int err_pipe[2];
    if (pipe2(err_pipe, O_CLOEXEC) != 0)
    {
        LogError(std::format("ip command failed: pipe: {}", std::strerror(errno)));
        return IpResult::kFailed;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
    pid_t pid = 0;
    const int spawn_error = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(err_pipe[1]);
    if (spawn_error != 0)
    {
        close(err_pipe[0]);
        LogError(std::format("ip command failed: cannot start {}: {}", argv[0], std::strerror(spawn_error)));
        return IpResult::kFailed;
    }

    std::string err;
    char buf[256];
    for (;;)
    {
        const ssize_t bytes_read = read(err_pipe[0], buf, sizeof(buf));
        if (bytes_read > 0)
        {
            err.append(buf, static_cast<std::size_t>(bytes_read));
        }
        else if (bytes_read == 0 || errno != EINTR)
        {
            break;
        }
    }
    close(err_pipe[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    const IpResult result = IpResultClassify(WIFEXITED(status) ? WEXITSTATUS(status) : -1, err);
    if (result != IpResult::kOk)
    {
        while (!err.empty() && std::isspace(static_cast<unsigned char>(err.back())))
        {
            err.pop_back();
        }
        LogError(std::format("ip command failed: {}", err));
    }
    return result;
}

namespace
{

// `ip link set down`, then up with the bit timing of c.
void SocketcanSetTiming(const std::string& name, const IfaceConfig& config)
{
    SocketcanRunIp({"link", "set", name, "down"});
    SocketcanRunIp(IpLinkArgs(LinkOp::kUp, name, &config));
}

void SocketcanConfigure(const std::string& name, const IfaceConfig& config)
{
    if (!config.configure)
    {
        LogInfo(std::format("interface {} not managed by Kraken Explorer, not touching configuration", name));
        return;
    }
    LogInfo(std::format("reconfiguring interface {}", name));
    SocketcanSetTiming(name, config);
}

// Raw CAN socket bound to ifindex with error frames enabled; -1 (logged) when that fails.
int OpenRaw(const std::string& name, int ifindex)
{
    const int fd = socket(PF_CAN, SOCK_RAW | SOCK_CLOEXEC, CAN_RAW);
    if (fd < 0)
    {
        LogError(std::format("SocketCAN: error while opening socket: {}", std::strerror(errno)));
        return -1;
    }
    sockaddr_can addr{};
    addr.can_family = AF_CAN;
    addr.can_ifindex = ifindex;
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0)
    {
        LogError(std::format("SocketCAN: error in socket bind for {}: {}", name, std::strerror(errno)));
        close(fd);
        return -1;
    }
    // The default error filter is 0 (no error frames at all); an analyzer must see them.
    const can_err_mask_t err_mask = CAN_ERR_MASK;
    if (setsockopt(fd, SOL_CAN_RAW, CAN_RAW_ERR_FILTER, &err_mask, sizeof(err_mask)) != 0)
    {
        LogWarning(std::format("SocketCAN: could not enable error frames for {}: {}", name, std::strerror(errno)));
    }
    return fd;
}

bool SocketcanOpen(Iface& iface, const IfaceConfig& config)
{
    const std::string& name = iface.info.name;
    // vcan has no bit timing: `ip link ... type can` would only fail there.
    if (iface.info.details != "vcan")
    {
        SocketcanConfigure(name, config);
    }
    // A socket bound to a down link only reports ENETDOWN: not managing the link (or reopening
    // after it went down), stay closed until it is up. Quiet: the listener retries every second.
    if (!config.configure && !SocketcanLinkUp(name))
    {
        return false;
    }

    const int ifindex = static_cast<int>(if_nametoindex(name.c_str()));
    if (ifindex == 0)
    {
        LogError(std::format("SocketCAN: no interface {}: {}", name, std::strerror(errno)));
        return false;
    }
    const int fd = OpenRaw(name, ifindex);
    if (fd < 0)
    {
        return false;
    }

    const int enable = 1;
    const bool canfd = setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &enable, sizeof(enable)) == 0;
    if (!canfd)
    {
        LogWarning(std::format("SocketCAN: could not enable CAN FD for {}: {}", name, std::strerror(errno)));
    }
    // Own frames come back flagged MSG_CONFIRM with the kernel TX timestamp: that is the
    // TX report, so send() needs no queue of its own.
    setsockopt(fd, SOL_CAN_RAW, CAN_RAW_RECV_OWN_MSGS, &enable, sizeof(enable));
    setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &enable, sizeof(enable));
    setsockopt(fd, SOL_SOCKET, SO_RXQ_OVFL, &enable, sizeof(enable));
    // The default ~200 kB holds only a few hundred frames (skb truesize ~800 B each), so a
    // listener descheduled for a millisecond drops frames under a flood. FORCE needs
    // CAP_NET_ADMIN; plain SO_RCVBUF is capped at net.core.rmem_max.
    const int rcvbuf = 32 * 1024 * 1024;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof(rcvbuf)) != 0)
    {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }

    auto can_socket = std::make_unique<SocketCan>();
    can_socket->fd = fd;
    can_socket->ifindex = ifindex;
    can_socket->canfd = canfd && (iface.info.capabilities & iface_cap::kCanfd);
    IfaceSetImpl(iface, std::move(can_socket));
    return true;
}

void SocketcanClose(Iface& iface)
{
    if (auto* socket_can = static_cast<SocketCan*>(iface.impl.get()); socket_can && socket_can->fd >= 0)
    {
        close(socket_can->fd);
        socket_can->fd = -1;
    }
}

bool SocketcanSend(Iface& iface, const BusMessage& msg)
{
    auto& can_socket = IfaceImpl<SocketCan>(iface);
    canfd_frame frame{};
    frame.can_id = socket_can::FrameId(msg);
    std::size_t size = CAN_MTU;
    if (HasFlag(msg, bus_flag::kFd) || (can_socket.canfd && msg.len > CAN_MAX_DLEN))
    {
        size = CANFD_MTU;
        frame.len = msg.len;
        if (HasFlag(msg, bus_flag::kBrs))
        {
            frame.flags |= CANFD_BRS;
        }
    }
    else
    {
        frame.len = std::min<uint8_t>(msg.len, CAN_MAX_DLEN);
    }
    if (IsErrorFrame(msg))
    {
        const auto error_frame = socket_can::MakeErrorFrame(msg);
        frame.len = socket_can::kErrDlc;
        std::copy(error_frame.data.begin(), error_frame.data.end(), frame.data);
    }
    else if (!HasFlag(msg, bus_flag::kRtr))
    {
        std::copy_n(msg.data.begin(), frame.len, frame.data);
    }
    if (write(can_socket.fd, &frame, size) < 0)
    {
        LogError(std::format("SocketCAN: error writing frame to {}: {}", iface.info.name, std::strerror(errno)));
        return false;
    }
    return true;
}

// <linux/can/error.h> error classes + payload -> bus_error bits.
uint16_t DecodeError(uint32_t classes, const uint8_t* data)
{
    uint16_t errors = 0;
    if (classes & CAN_ERR_TX_TIMEOUT) { errors |= bus_error::kTxTimeout; }
    if (classes & CAN_ERR_ACK)        { errors |= bus_error::kAck; }
    if (classes & CAN_ERR_BUSOFF)     { errors |= bus_error::kBusOff; }
    if (classes & CAN_ERR_RESTARTED)  { errors |= bus_error::kRestarted; }
    if (classes & CAN_ERR_CRTL)
    {
        if (data[1] & 0x03) { errors |= bus_error::kOverrun; }
        if (data[1] & 0x0C) { errors |= bus_error::kErrorWarning; }
        if (data[1] & 0x30) { errors |= bus_error::kErrorPassive; }
        if (data[1] & 0x40) { errors |= bus_error::kErrorActive; }
    }
    if (classes & CAN_ERR_PROT)
    {
        if (data[2] & 0x19) { errors |= bus_error::kBit; }
        if (data[2] & 0x02) { errors |= bus_error::kForm; }
        if (data[2] & 0x04) { errors |= bus_error::kStuff; }
        if (data[3] == 0x08) { errors |= bus_error::kCrc; }
    }
    return errors ? errors : bus_error::kGeneric;
}

int SocketcanRead(Iface& iface, BusMessage* out, int max, int timeout_ms)
{
    auto& can_socket = IfaceImpl<SocketCan>(iface);
    pollfd pfd{.fd = can_socket.fd, .events = POLLIN, .revents = 0};
    const int ready = poll(&pfd, 1, timeout_ms);
    if (ready < 0)
    {
        return errno == EINTR ? 0 : -1;
    }
    if (ready == 0)
    {
        return 0;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
    {
        return -1; // e.g. the netdev went away
    }

    // One recvmmsg drains the whole batch: a syscall per frame was the RX thread's main cost.
    constexpr int kBatch = 256;
    constexpr size_t kCtrlLen = CMSG_SPACE(sizeof(timespec)) + CMSG_SPACE(sizeof(uint32_t));
    canfd_frame frames[kBatch];
    iovec iovs[kBatch];
    alignas(cmsghdr) char ctrls[kBatch][kCtrlLen];
    mmsghdr mhs[kBatch];
    const int want = std::min(max, kBatch);
    for (int k = 0; k < want; ++k)
    {
        iovs[k] = iovec{.iov_base = &frames[k], .iov_len = sizeof(canfd_frame)};
        mhs[k] = mmsghdr{};
        mhs[k].msg_hdr.msg_iov = &iovs[k];
        mhs[k].msg_hdr.msg_iovlen = 1;
        mhs[k].msg_hdr.msg_control = ctrls[k];
        mhs[k].msg_hdr.msg_controllen = kCtrlLen;
    }
    const int got = recvmmsg(can_socket.fd, mhs, static_cast<unsigned>(want), MSG_DONTWAIT, nullptr);
    if (got < 0)
    {
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    }

    int count = 0;
    for (int k = 0; k < got; ++k)
    {
        const canfd_frame& frame = frames[k];
        msghdr& msg_header = mhs[k].msg_hdr;
        const auto nbytes = static_cast<ssize_t>(mhs[k].msg_len);
        if (nbytes != CAN_MTU && nbytes != CANFD_MTU)
        {
            continue;
        }

        BusMessage& message = out[count++];
        message = BusMessage{.iface = iface.index};
        for (cmsghdr* c = CMSG_FIRSTHDR(&msg_header); c; c = CMSG_NXTHDR(&msg_header, c))
        {
            if (c->cmsg_level != SOL_SOCKET)
            {
                continue;
            }
            if (c->cmsg_type == SCM_TIMESTAMPNS)
            {
                timespec timestamp{};
                std::memcpy(&timestamp, CMSG_DATA(c), sizeof(timestamp));
                message.ts_ns = static_cast<int64_t>(timestamp.tv_sec) * 1000000000 + timestamp.tv_nsec;
            }
            else if (c->cmsg_type == SO_RXQ_OVFL)
            {
                uint32_t drops = 0;
                std::memcpy(&drops, CMSG_DATA(c), sizeof(drops));
                can_socket.socket_drops.store(drops, std::memory_order_relaxed);
            }
        }
        if (message.ts_ns == 0)
        {
            message.ts_ns = NowNs();
        }
        if (msg_header.msg_flags & MSG_CONFIRM)
        {
            message.flags |= bus_flag::kTx;
        }
        const uint32_t can_id =
            socket_can::DecodeFrame(reinterpret_cast<const uint8_t*>(&frame), static_cast<size_t>(nbytes), message);
        if (can_id & CAN_ERR_FLAG)
        {
            // The id carries error classes, not a CAN id: don't show or decode it as one.
            message.errors = DecodeError(can_id & CAN_ERR_MASK, frame.data);
        }
    }
    return count;
}

IfaceState StateFromCan(uint32_t state)
{
    switch (state)
    {
    case CAN_STATE_ERROR_ACTIVE:
        return IfaceState::kOk;
    case CAN_STATE_ERROR_WARNING:
        return IfaceState::kWarning;
    case CAN_STATE_ERROR_PASSIVE:
        return IfaceState::kPassive;
    case CAN_STATE_BUS_OFF:
        return IfaceState::kBusOff;
    case CAN_STATE_STOPPED:
        return IfaceState::kStopped;
    default:
        return IfaceState::kUnknown;
    }
}

void SocketcanStats(Iface& iface, IfaceStats& out)
{
    auto& can_socket = IfaceImpl<SocketCan>(iface);
    out = {};
    out.rx_overruns = can_socket.socket_drops.load(std::memory_order_relaxed);
    NlLinks nl_links;
    rtnl_link* link = nullptr;
    if (NlLinksOpen(nl_links) && rtnl_link_get_kernel(nl_links.sock, can_socket.ifindex, nullptr, &link) == 0)
    {
        out.rx_frames = rtnl_link_get_stat(link, RTNL_LINK_RX_PACKETS);
        out.rx_overruns += rtnl_link_get_stat(link, RTNL_LINK_RX_OVER_ERR);
        out.tx_frames = rtnl_link_get_stat(link, RTNL_LINK_TX_PACKETS);
        out.tx_dropped = rtnl_link_get_stat(link, RTNL_LINK_TX_DROPPED);
        if (rtnl_link_is_can(link))
        {
            uint32_t state = 0;
            if (rtnl_link_can_state(link, &state) == 0)
            {
                out.state = StateFromCan(state);
            }
            out.rx_errors = static_cast<uint64_t>(std::max(0, rtnl_link_can_berr_rx(link)));
            out.tx_errors = static_cast<uint64_t>(std::max(0, rtnl_link_can_berr_tx(link)));
            // Already in the link dump: no extra syscall. Fails (stays 0) without bit timing.
            rtnl_link_can_get_bitrate(link, &out.bitrate);
#if LIBNL_VER_NUM >= LIBNL_VER(3, 7)
            // ponytail: libnl < 3.7 (Ubuntu 22.04: 3.5) has no data bittiming getter, FD data rate
            // stays unknown there; parse IFLA_CAN_DATA_BITTIMING ourselves if that ever matters.
            uint32_t ctrlmode = 0;
            can_bittiming data{};
            if (rtnl_link_can_get_ctrlmode(link, &ctrlmode) == 0 && (ctrlmode & CAN_CTRLMODE_FD) &&
                rtnl_link_can_get_data_bittiming(link, &data) == 0)
            {
                out.data_bitrate = data.bitrate;
            }
#endif
        }
        else if (LinkIsVcan(link))
        {
            out.state = IfaceState::kOk;
        }
        rtnl_link_put(link);
    }
    NlLinksClose(nl_links);
}

// ponytail: fixed listen window per rate; a bus slower than ~2 frames per 500 ms reads as
// idle. Make it longer (or a setting) if sparse buses matter.
constexpr auto kAutobaudWindow = std::chrono::milliseconds(500);

// ip: set when an `ip` call failed for a reason other than the controller refusing bitrate.
BaudProbe AutobaudProbe(const std::string& name, unsigned bitrate, IpResult& ip)
{
    BaudProbe baud_probe;
    ip = SocketcanRunIp({"link", "set", name, "down"});
    if (ip != IpResult::kOk)
    {
        return baud_probe;
    }
    // listen-only: never ACKs, never disturbs the bus
    const IpResult ip_result = SocketcanRunIp({"link", "set", name, "up", "type", "can", "bitrate", std::to_string(bitrate), "listen-only", "on"});
    if (ip_result != IpResult::kOk)
    {
        ip = ip_result == IpResult::kFailed ? IpResult::kOk : ip_result; // plain failure: bitrate refused, a miss
        return baud_probe;
    }
    const int fd = OpenRaw(name, static_cast<int>(if_nametoindex(name.c_str())));
    if (fd < 0)
    {
        return baud_probe;
    }
    const auto end = std::chrono::steady_clock::now() + kAutobaudWindow;
    for (auto now = std::chrono::steady_clock::now(); now < end; now = std::chrono::steady_clock::now())
    {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - now);
        can_frame frame{};
        if (::poll(&pfd, 1, static_cast<int>(left.count())) > 0 && ::read(fd, &frame, sizeof(frame)) == sizeof(frame))
        {
            ++((frame.can_id & CAN_ERR_FLAG) ? baud_probe.errors : baud_probe.frames);
        }
    }
    close(fd);
    LogInfo(std::format("auto-baud {} at {} bit/s: {} frames, {} error frames", name, bitrate, baud_probe.frames, baud_probe.errors));
    return baud_probe;
}

} // namespace

// every `ip` call goes through pkexec when not root; without the netdev polkit
// rule (packaging/) that is a password prompt per call, up to ~2 per rate.
AutobaudResult SocketcanAutobaud(const std::string& name, IfaceConfig timing)
{
    LogInfo(std::format("auto-baud {}: scanning", name));
    for (auto it = std::rbegin(kClassicBitrates); it != std::rend(kClassicBitrates); ++it)
    {
        IpResult ip_result = IpResult::kOk;
        const BaudProbe baud_probe = AutobaudProbe(name, *it, ip_result);
        if (ip_result != IpResult::kOk)
        {
            LogError(std::format("auto-baud {}: stopped, ip failed", name));
            return {.ip = ip_result};
        }
        if (AutobaudHit(baud_probe))
        {
            LogInfo(std::format("auto-baud {}: {} bit/s", name, *it));
            timing.bitrate = *it;
            timing.listen_only = false; // readable traffic: the link comes up active at that rate
            SocketcanSetTiming(name, timing);
            return {.bitrate = *it};
        }
    }
    LogInfo(std::format("auto-baud {}: no traffic or no matching bitrate", name));
    SocketcanRunIp({"link", "set", name, "down"});
    std::vector<std::string> restore = IpLinkArgs(LinkOp::kUp, name, &timing);
    restore.erase(restore.begin() + 3); // drop "up": restore the timing, leave the link down
    SocketcanRunIp(restore);
    return {};
}

bool SocketcanLinkUp(const std::string& name)
{
    std::ifstream file("/sys/class/net/" + name + "/flags");
    unsigned flags = 0;
    return file >> std::hex >> flags && (flags & IFF_UP) != 0;
}

bool SocketcanLinkExists(const std::string& name)
{
    std::error_code ec;
    return std::filesystem::exists("/sys/class/net/" + name, ec);
}

extern const DriverOps kSocketcanDriver = {
    .name = "SocketCAN",
    .enumerate = SocketcanEnumerate,
    .open = SocketcanOpen,
    .close = SocketcanClose,
    .send = SocketcanSend,
    .read = SocketcanRead,
    .stats = SocketcanStats,
};
