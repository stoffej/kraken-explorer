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

#include "decoders/uds_client.h"

#include "core/text.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <map>
#include <optional>
#include <thread>
#include <utility>

#include "decoders/decoders.h"

namespace
{

using Clock = std::chrono::steady_clock;

constexpr int64_t kPairingWindowNs = 2'000'000'000; // an 11-bit answer belongs to a request this recent
constexpr std::size_t kMaxPending = 32;
constexpr int kMaxFcWait = 10; // N_WFTmax: flow control WAITs in a row before giving up

// The SIDs ISO 14229-1 assigns to requests.
constexpr std::array<uint8_t, 27> kRequestSids = {
    0x10, 0x11, 0x14, 0x19, 0x22, 0x23, 0x24, 0x27, 0x28, 0x29, 0x2A, 0x2C, 0x2E, 0x2F,
    0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x3D, 0x3E, 0x83, 0x84, 0x85, 0x86, 0x87};

// The services the service scan probes: only reads (and TesterPresent). A probe of a write,
// reset, routine or download service can change the ECU (a short 2E / 14 / 31 an ECU takes
// as valid), so those are never sent; they show up as not probed.
constexpr std::array<uint8_t, 5> kReadSids = {0x19, 0x22, 0x23, 0x24, 0x3E};

bool FunctionalId(const UdsTarget& target)
{
    return target.extended ? ((target.tx_id >> 16) & 0xFF) == 0xDB : target.tx_id == 0x7DF;
}

// Services with a sub-function byte, whose bit 7 is suppressPosRspMsgIndicationBit.
bool HasSuppressBit(uint8_t sid)
{
    switch (sid)
    {
    case 0x10: case 0x11: case 0x19: case 0x27: case 0x28: case 0x29: case 0x2C: case 0x31: case 0x3E:
    case 0x83: case 0x85: case 0x86: case 0x87:
        return true;
    default:
        return false;
    }
}

// The SIDs ISO 14229-1 assigns; anything else in a first byte is not a UDS request.
bool IsRequestSid(uint8_t sid)
{
    return std::ranges::find(kRequestSids, sid) != kRequestSids.end();
}

// Smallest frame length (CAN FD step, or 8) that holds `used` bytes on a target.
int PadLen(const UdsTarget& target, int used)
{
    if (!target.fd)
    {
        return 8;
    }
    const int cap = std::clamp<int>(target.tx_len, 8, kBusMaxDataBytes);
    return std::min<int>(kBusDlcLengths[BusLengthToDlc(used)], cap);
}

// Largest ISO-TP frame this target sends (classic 8, else the chosen CAN FD length).
int FrameCap(const UdsTarget& target)
{
    return target.fd ? std::clamp<int>(target.tx_len, 8, kBusMaxDataBytes) : 8;
}

// Registered for its lifetime, so a reply that comes before the request call returns from
// send() is not missed.
struct WaiterScope
{
    UdsClient& c;
    UdsWaiter w;

    WaiterScope(UdsClient& client, UdsWaiter waiter) : c(client), w(std::move(waiter))
    {
        const std::scoped_lock lock(c.mutex);
        c.waiters.push_back(&w);
        c.active.store(static_cast<int>(c.waiters.size()), std::memory_order_relaxed);
    }
    ~WaiterScope()
    {
        const std::scoped_lock lock(c.mutex);
        std::erase(c.waiters, &w);
        c.active.store(static_cast<int>(c.waiters.size()), std::memory_order_relaxed);
    }
    WaiterScope(const WaiterScope&) = delete;
    WaiterScope& operator=(const WaiterScope&) = delete;

    std::optional<BusMessage> Next(Clock::time_point deadline)
    {
        std::unique_lock lock(c.mutex);
        if (!c.cv.wait_until(lock, deadline, [this] { return !w.frames.empty() || c.cancel.load(); }) || c.cancel.load())
        {
            return std::nullopt;
        }
        const BusMessage message = w.frames.front();
        w.frames.erase(w.frames.begin());
        return message;
    }
};

// A frame on `id` carrying `bytes` (already including the ISO-TP PCI and any address extension
// byte), padded to a legal length with the target's padding byte.
BusMessage MakeFrame(const UdsTarget& target, uint32_t id, std::span<const uint8_t> bytes)
{
    BusMessage message{};
    message.id = id;
    message.iface = target.iface;
    message.flags = static_cast<uint16_t>((target.extended ? bus_flag::kExtended : 0)
                                    | (target.fd ? bus_flag::kFd : 0) | (target.fd && target.brs ? bus_flag::kBrs : 0));
    const int cap = FrameCap(target);
    const int byte_count = std::min<int>(static_cast<int>(bytes.size()), cap);
    message.data.fill(target.padding);
    std::copy_n(bytes.begin(), byte_count, message.data.begin());
    SetLength(message, PadLen(target, byte_count));
    return message;
}

// Prepends the address extension byte (when the target uses one) to an ISO-TP PDU and sends it.
bool SendPdu(const UdsSend& send, const UdsTarget& target, uint32_t id, std::span<const uint8_t> pdu)
{
    if (!target.tx_ae)
    {
        return send(MakeFrame(target, id, pdu));
    }
    std::array<uint8_t, kBusMaxDataBytes> buf{};
    buf[0] = *target.tx_ae;
    const int byte_count = std::min<int>(static_cast<int>(pdu.size()), kBusMaxDataBytes - 1);
    std::copy_n(pdu.begin(), byte_count, buf.begin() + 1);
    return send(MakeFrame(target, id, std::span(buf).first(byte_count + 1)));
}

// The ISO-TP bytes of a received frame (past the address extension byte), and its length.
std::span<const uint8_t> TpBytes(const UdsTarget& target, const BusMessage& message)
{
    const int off = target.rx_ae ? 1 : 0;
    const int len = std::min<int>(message.len, kBusMaxDataBytes);
    if (len <= off)
    {
        return {};
    }
    return std::span<const uint8_t>(message.data.data() + off, static_cast<std::size_t>(len - off));
}

// First UDS byte of an ISO-TP single or first frame (nullopt for CF / FC / anything else).
// addr_ext_len is the number of address-extension bytes leading the frame (0 or 1).
std::optional<std::span<const uint8_t>> FirstPayload(const BusMessage& message, int addr_ext_len = 0)
{
    const int len = std::min<int>(message.len, kBusMaxDataBytes) - addr_ext_len;
    const uint8_t* bytes = message.data.data() + addr_ext_len;
    if (len < 2)
    {
        return std::nullopt;
    }
    const uint8_t pci = bytes[0] >> 4;
    if (pci == 0)
    {
        int payload_len = bytes[0] & 0x0F;
        int off = 1;
        if (payload_len == 0 && len > 1) // CAN FD long single frame
        {
            payload_len = bytes[1];
            off = 2;
        }
        if (payload_len < 1 || payload_len > len - off)
        {
            return std::nullopt;
        }
        return std::span<const uint8_t>(bytes + off, static_cast<std::size_t>(payload_len));
    }
    if (pci == 1 && len >= 3)
    {
        int off = 2;
        if ((bytes[0] & 0x0F) == 0 && bytes[1] == 0 && len >= 6) // CAN FD long first frame
        {
            off = 6;
        }
        if (off >= len)
        {
            return std::nullopt;
        }
        return std::span<const uint8_t>(bytes + off, static_cast<std::size_t>(len - off));
    }
    return std::nullopt;
}

// STmin byte of a flow control (ISO 15765-2): 0..0x7F ms, 0xF1..0xF9 100..900 us, else 127 ms.
std::chrono::microseconds StMin(uint8_t raw)
{
    if (raw <= 0x7F)
    {
        return std::chrono::milliseconds(raw);
    }
    if (raw >= 0xF1 && raw <= 0xF9)
    {
        return std::chrono::microseconds((raw - 0xF0) * 100);
    }
    return std::chrono::milliseconds(127);
}

} // namespace

void UdsClientCancel(UdsClient& client)
{
    client.cancel.store(true);
    client.cv.notify_all();
}

void UdsClientRx(void* client, const BusMessage& msg)
{
    UdsClient& c = *static_cast<UdsClient*>(client);
    if (c.active.load(std::memory_order_relaxed) == 0 || HasFlag(msg, bus_flag::kTx) || IsErrorFrame(msg)
        || HasFlag(msg, bus_flag::kRtr) || msg.type != BusType::kCan)
    {
        return;
    }
    const bool ext = HasFlag(msg, bus_flag::kExtended);
    bool queued = false;
    {
        const std::scoped_lock lock(c.mutex);
        for (UdsWaiter* uds_waiter : c.waiters)
        {
            if (uds_waiter->iface != msg.iface || uds_waiter->extended != ext || !(uds_waiter->any_id || uds_waiter->id == CanId(msg)))
            {
                continue;
            }
            if (uds_waiter->ae && (msg.len < 1 || msg.data[0] != *uds_waiter->ae))
            {
                continue;
            }
            uds_waiter->frames.push_back(msg);
            queued = true;
        }
    }
    if (queued)
    {
        c.cv.notify_all();
    }
}

UdsResult UdsRequest(UdsClient& client, const UdsSend& send, const UdsTarget& target, std::span<const uint8_t> request,
                      const UdsTiming& timing)
{
    UdsResult result;
    if (request.empty() || request.size() > 4095)
    {
        result.error = "request must be 1..4095 bytes";
        return result;
    }
    const uint8_t sid = request[0];
    // ISO-TP bytes a frame can carry: the whole frame, minus the address extension byte that
    // SendPdu puts in front (without this a 7-byte request with tx_ae lost its last byte).
    const int cap = FrameCap(target) - (target.tx_ae ? 1 : 0);
    const int rx_offset = target.rx_ae ? 1 : 0;               // address-extension offset on received frames
    const auto send_error = [&target] { return std::format("interface {} not open or send failed", target.iface); };
    WaiterScope scope(client, {.iface = target.iface, .extended = target.extended, .id = target.rx_id, .ae = target.rx_ae});

    // Largest single frame payload: classic 1-byte PCI, FD long form uses a 2-byte PCI.
    const int sf_small = cap - 1;
    if (static_cast<int>(request.size()) <= sf_small && request.size() <= 7)
    {
        std::array<uint8_t, kBusMaxDataBytes> single_frame{};
        single_frame[0] = static_cast<uint8_t>(request.size());
        std::copy(request.begin(), request.end(), single_frame.begin() + 1);
        if (!SendPdu(send, target, target.tx_id, std::span(single_frame).first(request.size() + 1)))
        {
            result.error = send_error();
            return result;
        }
    }
    else if (target.fd && static_cast<int>(request.size()) <= cap - 2)
    {
        // CAN FD long single frame: 0x00, length, payload.
        std::array<uint8_t, kBusMaxDataBytes> single_frame{};
        single_frame[0] = 0x00;
        single_frame[1] = static_cast<uint8_t>(request.size());
        std::copy(request.begin(), request.end(), single_frame.begin() + 2);
        if (!SendPdu(send, target, target.tx_id, std::span(single_frame).first(request.size() + 2)))
        {
            result.error = send_error();
            return result;
        }
    }
    else
    {
        std::array<uint8_t, kBusMaxDataBytes> first_frame{};
        first_frame[0] = static_cast<uint8_t>(0x10 | (request.size() >> 8));
        first_frame[1] = static_cast<uint8_t>(request.size() & 0xFF);
        const int first = std::min<int>(cap - 2, static_cast<int>(request.size()));
        std::copy_n(request.begin(), first, first_frame.begin() + 2);
        if (!SendPdu(send, target, target.tx_id, std::span(first_frame).first(first + 2)))
        {
            result.error = send_error();
            return result;
        }
        std::size_t position = static_cast<std::size_t>(first);
        uint8_t sequence = 1;
        while (position < request.size())
        {
            // Wait for the flow control: CTS (go), WAIT (keep waiting), overflow (give up).
            uint8_t block = 0;
            std::chrono::microseconds gap{};
            int waits = 0;
            for (auto deadline = Clock::now() + timing.n_bs;;)
            {
                const std::optional<BusMessage> frame = scope.Next(deadline);
                if (!frame)
                {
                    result.error = client.cancel.load() ? "cancelled" : "no flow control from the ECU (N_Bs)";
                    return result;
                }
                const std::span<const uint8_t> fcb = TpBytes(target, *frame);
                if (fcb.size() < 3 || (fcb[0] >> 4) != 3)
                {
                    continue;
                }
                const uint8_t flow_status = fcb[0] & 0x0F;
                if (flow_status == 1)
                {
                    if (++waits > kMaxFcWait)
                    {
                        result.error = "the ECU kept asking to wait (N_WFTmax)";
                        return result;
                    }
                    deadline = Clock::now() + timing.n_bs;
                    continue;
                }
                if (flow_status != 0)
                {
                    result.error = "the ECU refused the request size (flow control overflow)";
                    return result;
                }
                block = fcb[1];
                gap = StMin(fcb[2]);
                break;
            }
            for (int sent = 0; position < request.size() && (block == 0 || sent < block); ++sent)
            {
                std::array<uint8_t, kBusMaxDataBytes> consecutive_frame{};
                consecutive_frame[0] = static_cast<uint8_t>(0x20 | sequence);
                const std::size_t chunk_len = std::min<std::size_t>(static_cast<std::size_t>(cap - 1), request.size() - position);
                std::copy_n(request.begin() + position, chunk_len, consecutive_frame.begin() + 1);
                if (!SendPdu(send, target, target.tx_id, std::span(consecutive_frame).first(chunk_len + 1)))
                {
                    result.error = send_error();
                    return result;
                }
                position += chunk_len;
                sequence = static_cast<uint8_t>((sequence + 1) & 0x0F);
                if (position < request.size() && gap.count() > 0)
                {
                    std::this_thread::sleep_for(gap);
                }
            }
        }
    }

    if (request.size() >= 2 && HasSuppressBit(sid) && (request[1] & 0x80) != 0)
    {
        result.suppressed = true;
        return result;
    }

    bool pending = false; // NRC 0x78 seen: the wait is P2*
    for (auto deadline = Clock::now() + timing.p2;;)
    {
        const std::optional<BusMessage> frame = scope.Next(deadline);
        if (!frame)
        {
            result.error = client.cancel.load() ? "cancelled"
                                      : std::format("no response within {} ms{}", (pending ? timing.p2_star : timing.p2).count(),
                                                    pending ? " after response pending" : "");
            return result;
        }
        const int len = std::min<int>(frame->len, kBusMaxDataBytes) - rx_offset;
        if (len < 1)
        {
            continue;
        }
        const uint8_t* bytes = frame->data.data() + rx_offset;
        const uint8_t pci = bytes[0] >> 4;
        std::vector<uint8_t> payload;
        if (pci == 0)
        {
            int payload_len = bytes[0] & 0x0F;
            int off = 1;
            if (payload_len == 0 && len > 1) // CAN FD long single frame
            {
                payload_len = bytes[1];
                off = 2;
            }
            payload_len = std::min(payload_len, len - off);
            payload.assign(bytes + off, bytes + off + std::max(payload_len, 0));
        }
        else if (pci == 1 && len >= 3)
        {
            std::size_t size = static_cast<std::size_t>((bytes[0] & 0x0F) << 8 | bytes[1]);
            int off = 2;
            if ((bytes[0] & 0x0F) == 0 && bytes[1] == 0 && len >= 6) // CAN FD long first frame: 32-bit length
            {
                size = (static_cast<std::size_t>(bytes[2]) << 24) | (static_cast<std::size_t>(bytes[3]) << 16)
                       | (static_cast<std::size_t>(bytes[4]) << 8) | bytes[5];
                off = 6;
            }
            if (size <= static_cast<std::size_t>(len - off))
            {
                continue; // not a valid first frame
            }
            if (FunctionalId(target))
            {
                // A flow control may not go to a functional address: the caller needs the physical id.
                result.error = "multi-frame response to a functional request: use the ECU's physical request id";
                return result;
            }
            payload.assign(bytes + off, bytes + len);
            // Clear to send everything, no gap: the tester reads as fast as frames come.
            const std::array<uint8_t, 3> flow_control = {0x30, 0x00, 0x00};
            if (!SendPdu(send, target, target.tx_id, flow_control))
            {
                result.error = send_error();
                return result;
            }
            uint8_t sequence = 1;
            while (payload.size() < size)
            {
                const std::optional<BusMessage> consecutive_frame = scope.Next(Clock::now() + timing.n_cr);
                if (!consecutive_frame)
                {
                    result.error = std::format("response cut off after {} of {} bytes (N_Cr)", payload.size(), size);
                    return result;
                }
                const int clen = std::min<int>(consecutive_frame->len, kBusMaxDataBytes) - rx_offset;
                if (clen < 1)
                {
                    continue;
                }
                const uint8_t* consecutive_bytes = consecutive_frame->data.data() + rx_offset;
                if ((consecutive_bytes[0] >> 4) != 2)
                {
                    continue;
                }
                if ((consecutive_bytes[0] & 0x0F) != sequence)
                {
                    result.error = std::format("consecutive frame {} where {} was expected", consecutive_bytes[0] & 0x0F, sequence);
                    return result;
                }
                const int chunk_len = std::min<int>(clen - 1, static_cast<int>(size - payload.size()));
                payload.insert(payload.end(), consecutive_bytes + 1, consecutive_bytes + 1 + std::max(chunk_len, 0));
                sequence = static_cast<uint8_t>((sequence + 1) & 0x0F);
            }
        }
        if (payload.empty())
        {
            continue; // flow control, stray consecutive frame
        }
        if (payload[0] == 0x7F && payload.size() >= 3 && payload[1] == sid)
        {
            if (payload[2] == 0x78) // response pending
            {
                pending = true;
                deadline = Clock::now() + timing.p2_star;
                continue;
            }
            result.response = std::move(payload);
            return result;
        }
        if (payload[0] == static_cast<uint8_t>(sid + 0x40))
        {
            result.response = std::move(payload);
            return result;
        }
        // Someone else's answer on the same id: keep waiting for ours.
    }
}

std::vector<UdsResponder> UdsFunctional(UdsClient& client, const UdsSend& send, const UdsTarget& target,
                                         std::span<const uint8_t> request, std::chrono::milliseconds window)
{
    std::vector<UdsResponder> out;
    // One single frame: 7 ISO-TP bytes on classic CAN, one fewer with an address extension byte.
    if (request.empty() || request.size() + (target.tx_ae ? 1 : 0) > 7)
    {
        return out;
    }
    const uint8_t sid = request[0];
    const int rx_offset = target.rx_ae ? 1 : 0;
    WaiterScope scope(client, {.iface = target.iface, .extended = target.extended, .any_id = true, .ae = target.rx_ae});
    std::array<uint8_t, 8> single_frame{};
    single_frame[0] = static_cast<uint8_t>(request.size());
    std::copy(request.begin(), request.end(), single_frame.begin() + 1);
    if (!SendPdu(send, target, target.tx_id, std::span(single_frame).first(request.size() + 1)))
    {
        return out;
    }
    const uint8_t tester = static_cast<uint8_t>(target.tx_id & 0xFF);
    for (const auto deadline = Clock::now() + window;;)
    {
        const std::optional<BusMessage> frame = scope.Next(deadline);
        if (!frame)
        {
            return out;
        }
        const uint32_t id = CanId(*frame);
        // 29-bit: only physical answers to this tester (0x18DA<tester><ECU>).
        if (target.extended && (((id >> 16) & 0xFF) != 0xDA || ((id >> 8) & 0xFF) != tester))
        {
            continue;
        }
        const auto payload = FirstPayload(*frame, rx_offset);
        if (!payload || ((frame->data[rx_offset] >> 4) != 0))
        {
            continue;
        }
        const std::span<const uint8_t> bytes = *payload;
        const bool answer = bytes[0] == static_cast<uint8_t>(sid + 0x40) || (bytes[0] == 0x7F && bytes.size() >= 2 && bytes[1] == sid);
        if (answer && std::ranges::none_of(out, [id](const UdsResponder& uds_responder) { return uds_responder.rx_id == id; }))
        {
            out.push_back({.rx_id = id, .response = {bytes.begin(), bytes.end()}});
        }
    }
}

std::vector<UdsEcu> UdsScan(UdsClient& client, const UdsSend& send, uint16_t iface, std::chrono::milliseconds window,
                             const UdsTarget& transport, uint8_t tester)
{
    std::vector<UdsEcu> found;
    const std::array<uint8_t, 2> tester_present = {0x3E, 0x00};
    for (const bool ext : {false, true})
    {
        UdsTarget target = transport;
        target.iface = iface;
        target.tx_id = ext ? (0x18DB3300u | tester) : 0x7DFu;
        target.extended = ext;
        for (const UdsResponder& uds_responder : UdsFunctional(client, send, target, tester_present, window))
        {
            found.push_back(UdsEcuFromResponder(target, uds_responder.rx_id));
        }
    }
    return found;
}

std::vector<UdsEcu> RunUdsSweep(UdsClient& client, const UdsSend& send, const UdsSweep& sweep,
                              const std::function<void(const UdsEcu&)>& on_found, const std::atomic<bool>* stop)
{
    std::vector<UdsEcu> found;
    const int rx_offset = sweep.transport.rx_ae ? 1 : 0;
    if (sweep.request.empty() || sweep.request.size() + (sweep.transport.tx_ae ? 1 : 0) > 7)
    {
        return found; // the probe must fit one single frame
    }
    std::array<uint8_t, 8> single_frame{}; // single frame: PCI length byte, then the request
    single_frame[0] = static_cast<uint8_t>(sweep.request.size());
    std::ranges::copy(sweep.request, single_frame.begin() + 1);
    const auto probe = std::span(single_frame).first(sweep.request.size() + 1);

    const auto report = [&](const UdsEcu& e)
    {
        if (std::ranges::any_of(found, [&](const UdsEcu& f) { return f.rx_id == e.rx_id && f.extended == e.extended; }))
        {
            return;
        }
        found.push_back(e);
        if (on_found)
        {
            on_found(e);
        }
    };

    // Every id tried in turn; one waiter catches answers on any id while we move on.
    WaiterScope scope(client, {.iface = sweep.transport.iface, .extended = sweep.transport.extended,
                          .any_id = true, .ae = sweep.transport.rx_ae});

    const auto drain = [&](uint32_t tx_id, Clock::time_point until)
    {
        for (;;)
        {
            const std::optional<BusMessage> frame = scope.Next(until);
            if (!frame)
            {
                return;
            }
            const uint32_t id = CanId(*frame);
            const auto payload = FirstPayload(*frame, rx_offset);
            if (!payload)
            {
                continue;
            }
            const uint8_t response_sid = (*payload)[0];
            const bool uds = response_sid == 0x7F || (response_sid >= 0x40 && IsRequestSid(static_cast<uint8_t>(response_sid - 0x40)));
            if (!uds)
            {
                continue;
            }
            UdsEcu ecu{.iface = sweep.transport.iface, .extended = sweep.transport.extended, .rx_id = id};
            if (sweep.transport.extended)
            {
                // Only physical answers to this tester count, 0x18DA<tester><node>: J1939 traffic
                // on the bus (0x18FExxyy ...) can look like UDS and must not become an ECU.
                if (((id >> 16) & 0xFF) != 0xDA || ((id >> 8) & 0xFF) != sweep.tester)
                {
                    continue;
                }
                // The ECU answered on 0x18DA<tester><node>; its request id is 0x18DA<node><tester>.
                const uint32_t node = id & 0xFF;
                const uint32_t tester = (id >> 8) & 0xFF;
                ecu.tx_id = (id & 0x1FFF0000u) | (node << 8) | tester;
            }
            else
            {
                // The request went to the id just sent; an answer that is not exactly tx + 8 (the
                // OBD convention) makes the pairing a guess.
                ecu.tx_id = tx_id;
                ecu.guessed = id != tx_id + 8;
            }
            report(ecu);
        }
    };

    if (sweep.transport.extended)
    {
        std::vector<uint8_t> sas = sweep.candidates;
        if (sas.empty())
        {
            sas.resize(256);
            for (int i = 0; i < 256; ++i)
            {
                sas[static_cast<std::size_t>(i)] = static_cast<uint8_t>(i);
            }
        }
        for (const uint8_t source_address : sas)
        {
            if (stop && stop->load())
            {
                break;
            }
            UdsTarget target = sweep.transport;
            target.tx_id = 0x18DA0000u | (static_cast<uint32_t>(source_address) << 8) | sweep.tester;
            (void)SendPdu(send, target, target.tx_id, probe);
            drain(target.tx_id, Clock::now() + sweep.wait);
        }
    }
    else
    {
        for (uint32_t id = sweep.first; id <= sweep.last && id <= kCanIdMaskStandard; ++id)
        {
            if (stop && stop->load())
            {
                break;
            }
            UdsTarget target = sweep.transport;
            target.tx_id = id;
            (void)SendPdu(send, target, id, probe);
            drain(id, Clock::now() + sweep.wait);
        }
    }
    return found;
}

std::vector<UdsServiceProbe> UdsServiceScan(UdsClient& client, const UdsSend& send, const UdsTarget& target,
                                              const UdsTiming& timing, const std::atomic<bool>* stop)
{
    std::vector<UdsServiceProbe> out;
    for (const uint8_t sid : kReadSids)
    {
        if (stop && stop->load())
        {
            break;
        }
        // The smallest well-formed request: services with a sub-function get 0x00, the rest just the SID.
        std::vector<uint8_t> req = {sid};
        if (HasSuppressBit(sid) || sid == 0x22)
        {
            req.push_back(0x00);
        }
        const UdsResult result = UdsRequest(client, send, target, req, timing);
        UdsServiceProbe uds_service_probe{.sid = sid};
        if (result.error.empty())
        {
            uds_service_probe.answered = true;
            uds_service_probe.nrc = (result.response.size() >= 3 && result.response[0] == 0x7F) ? result.response[2] : 0;
        }
        else if (!result.error.starts_with("no response"))
        {
            // A transport failure (interface closed) is worth stopping for.
            break;
        }
        out.push_back(uds_service_probe);
    }
    return out;
}

std::vector<UdsDidValue> UdsDidScan(UdsClient& client, const UdsSend& send, const UdsTarget& target, uint16_t first,
                                      uint16_t last, const UdsTiming& timing,
                                      const std::function<void(const UdsDidValue&)>& on_found,
                                      const std::atomic<bool>* stop)
{
    std::vector<UdsDidValue> out;
    for (uint32_t did = first; did <= last; ++did)
    {
        if (stop && stop->load())
        {
            break;
        }
        const std::array<uint8_t, 3> req = {0x22, static_cast<uint8_t>(did >> 8), static_cast<uint8_t>(did)};
        const UdsResult result = UdsRequest(client, send, target, req, timing);
        if (!result.error.empty())
        {
            if (!result.error.starts_with("no response"))
            {
                break;
            }
            continue;
        }
        if (result.response.size() >= 4 && result.response[0] == 0x62 && result.response[1] == (did >> 8)
            && result.response[2] == (did & 0xFF))
        {
            UdsDidValue uds_did_value{.did = static_cast<uint16_t>(did), .data = {result.response.begin() + 3, result.response.end()}};
            out.push_back(uds_did_value);
            if (on_found)
            {
                on_found(uds_did_value);
            }
        }
    }
    return out;
}

// --- Text ---

namespace
{

std::string HexBytes(std::span<const uint8_t> bytes)
{
    std::string text;
    for (const uint8_t byte : bytes)
    {
        text += std::format("{}{:02X}", text.empty() ? "" : " ", byte);
    }
    return text;
}

std::string AsciiBytes(std::span<const uint8_t> bytes)
{
    std::string text;
    for (const uint8_t byte : bytes)
    {
        text += byte >= 0x20 && byte < 0x7F ? static_cast<char>(byte) : '.';
    }
    return text;
}

// DTC status byte (ISO 14229-1 D.2) as the bits that are set.
std::string DtcStatus(uint8_t status)
{
    static constexpr std::array<const char*, 8> kNames = {
        "testFailed", "testFailedThisCycle", "pending", "confirmed",
        "testNotCompleteSinceClear", "testFailedSinceClear", "testNotCompleteThisCycle", "warningIndicator"};
    std::string text;
    for (int i = 0; i < 8; ++i)
    {
        if (status & (1 << i))
        {
            text += std::format("{}{}", text.empty() ? "" : "|", kNames[static_cast<std::size_t>(i)]);
        }
    }
    return text.empty() ? "none" : text;
}

// One "code status" entry: the ISO 15031-6 letter is in the top two bits (P C B U), the rest as digits.
std::string DtcEntry(std::span<const uint8_t> entry)
{
    const uint8_t high_byte = entry[0];
    return std::format("{}{:01X}{:01X}{:02X}-{:02X}  status 0x{:02X} {}", "PCBU"[high_byte >> 6], (high_byte >> 4) & 0x3, high_byte & 0x0F,
                       entry[1], entry[2], entry[3], DtcStatus(entry[3]));
}

std::string DtcList(std::span<const uint8_t> dtcs)
{
    std::string text;
    int count = 0;
    for (std::size_t i = 0; i + 4 <= dtcs.size(); i += 4, ++count)
    {
        text += "\n  " + DtcEntry(dtcs.subspan(i, 4));
    }
    return std::format("{} DTC{}{}", count, count == 1 ? "" : "s", text);
}

// 59 04 / 59 06 without record layouts: the DTC, then the raw records. A single requested record
// is named; "all" (0xFF) cannot be split without knowing each record's length.
std::string DtcRecordRaw(std::span<const uint8_t> request, std::span<const uint8_t> response)
{
    if (response.size() < 6)
    {
        return std::format("DTC record: {}", HexBytes(response.subspan(1)));
    }
    const std::span<const uint8_t> records = response.subspan(6);
    const bool single_record = request.size() >= 6 && request[5] != 0xFF && !records.empty();
    const char* kind = response[1] == 0x04 ? "snapshot" : "record";
    if (single_record)
    {
        return std::format("DTC {}\n  {} 0x{:02X}: {}", DtcEntry(response.subspan(2, 4)), kind, records[0], HexBytes(records.subspan(1)));
    }
    return std::format("DTC {}\n  {}s: {}", DtcEntry(response.subspan(2, 4)), kind, HexBytes(records));
}

} // namespace

std::string_view UdsDidName(uint16_t did)
{
    switch (did)
    {
    case 0xF180: return "BootSoftwareIdentification";
    case 0xF181: return "ApplicationSoftwareIdentification";
    case 0xF182: return "ApplicationDataIdentification";
    case 0xF183: return "BootSoftwareFingerprint";
    case 0xF184: return "ApplicationSoftwareFingerprint";
    case 0xF185: return "ApplicationDataFingerprint";
    case 0xF186: return "ActiveDiagnosticSession";
    case 0xF187: return "VehicleManufacturerSparePartNumber";
    case 0xF188: return "VehicleManufacturerECUSoftwareNumber";
    case 0xF189: return "VehicleManufacturerECUSoftwareVersionNumber";
    case 0xF18A: return "SystemSupplierIdentifier";
    case 0xF18B: return "ECUManufacturingDate";
    case 0xF18C: return "ECUSerialNumber";
    case 0xF18D: return "SupportedFunctionalUnits";
    case 0xF18E: return "VehicleManufacturerKitAssemblyPartNumber";
    case 0xF190: return "VIN";
    case 0xF191: return "VehicleManufacturerECUHardwareNumber";
    case 0xF192: return "SystemSupplierECUHardwareNumber";
    case 0xF193: return "SystemSupplierECUHardwareVersionNumber";
    case 0xF194: return "SystemSupplierECUSoftwareNumber";
    case 0xF195: return "SystemSupplierECUSoftwareVersionNumber";
    case 0xF196: return "ExhaustRegulationOrTypeApprovalNumber";
    case 0xF197: return "SystemNameOrEngineType";
    case 0xF198: return "RepairShopCodeOrTesterSerialNumber";
    case 0xF199: return "ProgrammingDate";
    case 0xF19A: return "CalibrationRepairShopCodeOrCalibrationEquipmentSerialNumber";
    case 0xF19B: return "CalibrationDate";
    case 0xF19C: return "CalibrationEquipmentSoftwareNumber";
    case 0xF19D: return "ECUInstallationDate";
    case 0xF19E: return "ODXFile";
    case 0xF19F: return "Entity";
    default: return {};
    }
}

// Sub-function names of the services that have one (ISO 14229-1), "" when unknown.
const char* UdsSubName(uint8_t sid, uint8_t sub)
{
    sub &= 0x7F; // without suppressPosRspMsgIndicationBit
    switch (sid)
    {
    case 0x10:
        switch (sub)
        {
        case 0x01: return "defaultSession";
        case 0x02: return "programmingSession";
        case 0x03: return "extendedDiagnosticSession";
        case 0x04: return "safetySystemDiagnosticSession";
        default: return "";
        }
    case 0x11:
        switch (sub)
        {
        case 0x01: return "hardReset";
        case 0x02: return "keyOffOnReset";
        case 0x03: return "softReset";
        case 0x04: return "enableRapidPowerShutDown";
        case 0x05: return "disableRapidPowerShutDown";
        default: return "";
        }
    case 0x19:
        switch (sub)
        {
        case 0x01: return "reportNumberOfDTCByStatusMask";
        case 0x02: return "reportDTCByStatusMask";
        case 0x03: return "reportDTCSnapshotIdentification";
        case 0x04: return "reportDTCSnapshotRecordByDTCNumber";
        case 0x05: return "reportDTCStoredDataByRecordNumber";
        case 0x06: return "reportDTCExtDataRecordByDTCNumber";
        case 0x0A: return "reportSupportedDTC";
        case 0x0B: return "reportFirstTestFailedDTC";
        case 0x0C: return "reportFirstConfirmedDTC";
        case 0x0D: return "reportMostRecentTestFailedDTC";
        case 0x0E: return "reportMostRecentConfirmedDTC";
        case 0x14: return "reportDTCFaultDetectionCounter";
        case 0x15: return "reportDTCWithPermanentStatus";
        default: return "";
        }
    case 0x27: return sub & 1 ? "requestSeed" : "sendKey";
    case 0x28:
        switch (sub)
        {
        case 0x00: return "enableRxAndTx";
        case 0x01: return "enableRxAndDisableTx";
        case 0x02: return "disableRxAndEnableTx";
        case 0x03: return "disableRxAndTx";
        default: return "";
        }
    case 0x2F: // control parameter, not a sub-function, but named the same way
        switch (sub)
        {
        case 0x00: return "returnControlToECU";
        case 0x01: return "resetToDefault";
        case 0x02: return "freezeCurrentState";
        case 0x03: return "shortTermAdjustment";
        default: return "";
        }
    case 0x31:
        switch (sub)
        {
        case 0x01: return "startRoutine";
        case 0x02: return "stopRoutine";
        case 0x03: return "requestRoutineResults";
        default: return "";
        }
    case 0x3E: return sub == 0 ? "zeroSubFunction" : "";
    case 0x85: return sub == 1 ? "on" : sub == 2 ? "off" : "";
    default: return "";
    }
}

std::string UdsDescribeRequest(std::span<const uint8_t> request)
{
    if (request.empty())
    {
        return {};
    }
    const uint8_t sid = request[0];
    const std::string name = UdsServiceName(sid);
    const auto did = [&](std::size_t at) -> std::string
    {
        if (request.size() < at + 2)
        {
            return {};
        }
        const uint16_t data_id = static_cast<uint16_t>(request[at] << 8 | request[at + 1]);
        const std::string_view did_name = UdsDidName(data_id);
        return did_name.empty() ? std::format(" {:04X}", data_id) : std::format(" {:04X} {}", data_id, did_name);
    };
    // "0x01 hardReset", plus the suppress bit when set.
    const auto sub = [&](std::size_t offset = 1) -> std::string
    {
        if (request.size() < offset + 1)
        {
            return {};
        }
        const uint8_t sub_function = request[offset];
        std::string out = std::format(" 0x{:02X}", sub_function & 0x7F);
        if (const char* sub_name = UdsSubName(sid, sub_function); *sub_name != '\0')
        {
            out += std::format(" {}", sub_name);
        }
        if (sub_function & 0x80)
        {
            out += " (suppress positive response)";
        }
        return out;
    };
    const auto rest = [&](std::size_t from, const char* what) -> std::string
    {
        if (request.size() <= from)
        {
            return {};
        }
        return std::format(", {} {}", what, HexBytes(request.subspan(from)));
    };
    // 23 / 3D: addressAndLengthFormatIdentifier, then the address and size bytes.
    const auto memory = [&]() -> std::string
    {
        if (request.size() < 2)
        {
            return name;
        }
        const std::size_t address_len = request[1] & 0x0F;
        const std::size_t size_len = request[1] >> 4;
        if (address_len == 0 || size_len == 0 || request.size() < 2 + address_len + size_len)
        {
            return std::format("{} (ALFID 0x{:02X}: {} address + {} size bytes expected)", name, request[1], address_len, size_len);
        }
        uint64_t addr = 0;
        uint64_t size = 0;
        for (std::size_t i = 0; i < address_len; ++i)
        {
            addr = addr << 8 | request[2 + i];
        }
        for (std::size_t i = 0; i < size_len; ++i)
        {
            size = size << 8 | request[2 + address_len + i];
        }
        return std::format("{} address 0x{:X} size 0x{:X}", name, addr, size) + rest(2 + address_len + size_len, "data");
    };
    switch (sid)
    {
    case 0x10: case 0x11: case 0x3E: case 0x28: case 0x85:
        return name + sub();
    case 0x14:
        if (request.size() >= 4)
        {
            const uint32_t group = static_cast<uint32_t>(request[1] << 16 | request[2] << 8 | request[3]);
            return std::format("{} group {:06X}{}", name, group, group == 0xFFFFFF ? " (all DTCs)" : "");
        }
        return name;
    case 0x22:
        return name + did(1);
    case 0x2E:
        return name + did(1) + rest(3, "data");
    case 0x2F: // byte 3 is the control parameter: no suppress bit
        return name + did(1)
            + (request.size() >= 4 ? std::format(" 0x{:02X} {}", request[3], UdsSubName(0x2F, request[3])) : std::string())
            + rest(4, "state");
    case 0x19:
    {
        std::string out = name + sub();
        const uint8_t sub_function = request.size() >= 2 ? request[1] & 0x7F : 0;
        if ((sub_function == 0x01 || sub_function == 0x02 || sub_function == 0x0F || sub_function == 0x11 || sub_function == 0x12 || sub_function == 0x13) && request.size() >= 3)
        {
            out += std::format(", status mask 0x{:02X}", request[2]);
        }
        else if (sub_function == 0x05 && request.size() >= 3)
        {
            out += std::format(", record 0x{:02X}", request[2]);
        }
        else if ((sub_function == 0x03 || sub_function == 0x04 || sub_function == 0x06 || sub_function == 0x10) && request.size() >= 5)
        {
            out += std::format(", DTC {:02X}{:02X}{:02X}", request[2], request[3], request[4]);
            if (request.size() >= 6)
            {
                out += std::format(" record 0x{:02X}{}", request[5], request[5] == 0xFF ? " (all)" : "");
            }
        }
        return out;
    }
    case 0x31:
        return name + sub() + (request.size() >= 4 ? std::format(", routine {:02X}{:02X}", request[2], request[3]) : "")
            + rest(4, "options");
    case 0x27:
        if (request.size() >= 2)
        {
            const uint8_t sub_function = request[1] & 0x7F;
            return std::format("{}{} level {}", name, sub(), (sub_function + 1) / 2) + rest(2, sub_function & 1 ? "data" : "key");
        }
        return name;
    case 0x23: case 0x3D:
        return memory();
    case 0x36:
        return request.size() >= 2 ? std::format("{} block 0x{:02X}", name, request[1]) + rest(2, "data") : name;
    case 0x7F:
        return request.size() >= 3 ? std::format("{} to {}: NRC 0x{:02X} {}", name, UdsServiceName(request[1]),
                                                 request[2], UdsNrcName(request[2]))
                                   : name;
    default:
        return name + rest(1, "data");
    }
}

std::string UdsDescribe(std::span<const uint8_t> request, std::span<const uint8_t> response)
{
    if (response.empty())
    {
        return {};
    }
    if (response[0] == 0x7F)
    {
        return response.size() >= 3 ? std::format("NRC 0x{:02X} {}", response[2], UdsNrcName(response[2]))
                                    : "negative response";
    }
    switch (response[0])
    {
    case 0x50:
        if (response.size() >= 4)
        {
            return std::format("session 0x{:02X} active, P2 {} ms P2* {} ms", response[1],
                               response[2] << 8 | response[3],
                               response.size() >= 6 ? (response[4] << 8 | response[5]) * 10 : 0);
        }
        return response.size() >= 2 ? std::format("session 0x{:02X} active", response[1]) : "session changed";
    case 0x51:
        return response.size() >= 2 ? std::format("ECU reset 0x{:02X} accepted", response[1]) : "ECU reset accepted";
    case 0x54:
        return "DTCs cleared";
    case 0x62:
        if (response.size() >= 3)
        {
            const uint16_t data_id = static_cast<uint16_t>(response[1] << 8 | response[2]);
            const std::string_view did_name = UdsDidName(data_id);
            const auto data = response.subspan(3);
            return std::format("DID {:04X}{} = {}  \"{}\"", data_id, did_name.empty() ? "" : std::format(" {}", did_name),
                               HexBytes(data), AsciiBytes(data));
        }
        break;
    case 0x6E:
        if (response.size() >= 3)
        {
            return std::format("DID {:02X}{:02X} written", response[1], response[2]);
        }
        break;
    case 0x6F:
        if (response.size() >= 3)
        {
            return std::format("I/O control DID {:02X}{:02X}", response[1], response[2]);
        }
        break;
    case 0x63:
        return std::format("memory read: {}", HexBytes(response.subspan(1)));
    case 0x7D:
        return "memory written";
    case 0x68:
        return "communication control done";
    case 0xC5:
        return "DTC setting changed";
    case 0x71:
        if (response.size() >= 4)
        {
            return std::format("routine {:02X}{:02X} sub 0x{:02X}{}{}", response[2], response[3], response[1],
                               response.size() > 4 ? ": " : "", HexBytes(response.subspan(4)));
        }
        break;
    case 0x59:
    {
        // The report type is echoed in response[1], so the request is not needed to read it:
        // 01/07/11 (count), 02/0A (list by status), 04/06 (snapshot / extended data).
        const uint8_t sub = response.size() >= 2 ? response[1] : 0;
        if ((sub == 0x01 || sub == 0x07 || sub == 0x11) && response.size() >= 6)
        {
            return std::format("DTC count {}", response[4] << 8 | response[5]);
        }
        if ((sub == 0x02 || sub == 0x0A) && response.size() >= 3)
        {
            return DtcList(response.subspan(3));
        }
        if (sub == 0x04 || sub == 0x06)
        {
            return DtcRecordRaw(request, response);
        }
        break;
    }
    case 0x7E:
        return "tester present";
    case 0x67:
        if (response.size() >= 2)
        {
            return response[1] % 2 == 1 ? std::format("seed {}", HexBytes(response.subspan(2))) : "security access granted";
        }
        break;
    default:
        break;
    }
    return std::format("positive response to {}", UdsServiceName(static_cast<uint8_t>(response[0] - 0x40)));
}

UdsEcu UdsEcuFromResponder(const UdsTarget& target, uint32_t rx_id)
{
    UdsEcu e{.iface = target.iface, .extended = target.extended, .rx_id = rx_id};
    if (target.extended)
    {
        // 0x18DA<TA=tester><SA=ECU> answers 0x18DA<ECU><tester>.
        const uint32_t ecu = rx_id & 0xFF;
        const uint32_t tester = (rx_id >> 8) & 0xFF;
        e.tx_id = (rx_id & 0x1FFF0000u) | (ecu << 8) | tester;
    }
    else
    {
        e.tx_id = rx_id >= 8 ? rx_id - 8 : rx_id;
        e.guessed = true;
    }
    return e;
}

bool UdsLearnerAdd(UdsLearner& uds_learner, const UdsEcu& ecu)
{
    for (UdsEcu& e : uds_learner.ecus)
    {
        if (e.iface == ecu.iface && e.extended == ecu.extended && e.rx_id == ecu.rx_id)
        {
            bool changed = false;
            if (e.guessed && !ecu.guessed)
            {
                e.tx_id = ecu.tx_id;
                e.guessed = false;
                changed = true;
            }
            if (!ecu.name.empty() && e.name != ecu.name)
            {
                e.name = ecu.name;
                changed = true;
            }
            if (!ecu.services.empty() && e.services != ecu.services)
            {
                e.services = ecu.services;
                changed = true;
            }
            return changed;
        }
    }
    uds_learner.ecus.push_back(ecu);
    return true;
}

bool UdsLearn(UdsLearner& uds_learner, const BusMessage& frame)
{
    if (frame.type != BusType::kCan || IsErrorFrame(frame) || HasFlag(frame, bus_flag::kRtr))
    {
        return false;
    }
    const int rx_offset = uds_learner.addr_ext ? 1 : 0;
    if (HasFlag(frame, bus_flag::kExtended))
    {
        // Track J1939 source addresses (low byte) as sweep candidates, 0xFE/0xFF aside.
        const uint8_t source_address = static_cast<uint8_t>(frame.id & 0xFF);
        if (source_address != 0xFE && source_address != 0xFF)
        {
            const auto position = std::ranges::lower_bound(uds_learner.j1939_sources, source_address);
            if (position == uds_learner.j1939_sources.end() || *position != source_address)
            {
                uds_learner.j1939_sources.insert(position, source_address);
            }
        }
    }
    const auto payload = FirstPayload(frame, rx_offset);
    if (!payload)
    {
        return false;
    }
    const std::span<const uint8_t> bytes = *payload;
    const uint32_t id = CanId(frame);
    const bool response = bytes[0] == 0x7F || (bytes[0] >= 0x40 && IsRequestSid(static_cast<uint8_t>(bytes[0] - 0x40)));
    const uint8_t sid = bytes[0] == 0x7F ? (bytes.size() >= 2 ? bytes[1] : 0) : response ? static_cast<uint8_t>(bytes[0] - 0x40) : bytes[0];
    if (!IsRequestSid(sid))
    {
        return false;
    }

    if (HasFlag(frame, bus_flag::kExtended))
    {
        // Normal fixed addressing, 0x18DA<TA><SA>: an answer names both ends.
        if (((id >> 16) & 0xFF) != 0xDA || !response)
        {
            return false;
        }
        const uint32_t ecu = id & 0xFF;
        const uint32_t tester = (id >> 8) & 0xFF;
        return UdsLearnerAdd(uds_learner, {.iface = frame.iface, .extended = true,
                                   .tx_id = (id & 0x1FFF0000u) | (ecu << 8) | tester, .rx_id = id});
    }

    std::erase_if(uds_learner.pending, [&](const UdsLearner::Pending& request) { return frame.ts_ns - request.ts_ns > kPairingWindowNs; });
    if (!response)
    {
        if (uds_learner.pending.size() >= kMaxPending)
        {
            uds_learner.pending.erase(uds_learner.pending.begin());
        }
        uds_learner.pending.push_back({.iface = frame.iface, .id = id, .sid = sid, .ts_ns = frame.ts_ns});
        return false;
    }
    // The request answered: the one on id - 8 (the OBD convention) when it is pending, else the
    // newest of this service on the same bus. It is consumed, unless the answer was "pending".
    auto match = uds_learner.pending.end();
    for (auto it = uds_learner.pending.begin(); it != uds_learner.pending.end(); ++it)
    {
        if (it->iface == frame.iface && it->sid == sid && it->id != id
            && (match == uds_learner.pending.end() || it->id + 8 == id || match->id + 8 != id))
        {
            match = it;
        }
    }
    if (match == uds_learner.pending.end())
    {
        return false;
    }
    const bool functional = match->id == 0x7DF;
    const UdsEcu ecu{.iface = frame.iface, .tx_id = functional ? (id >= 8 ? id - 8 : id) : match->id, .rx_id = id,
                   .guessed = functional};
    if (!(bytes[0] == 0x7F && bytes.size() >= 3 && bytes[2] == 0x78) && !functional)
    {
        uds_learner.pending.erase(match);
    }
    return UdsLearnerAdd(uds_learner, ecu);
}

int ParseCodeLines(std::string_view text, std::map<uint32_t, std::string>& out)
{
    int count = 0;
    for (std::size_t at = 0; at < text.size();)
    {
        std::size_t end = text.find('\n', at);
        end = end == std::string_view::npos ? text.size() : end;
        const std::string_view line = Trim(text.substr(at, end - at));
        at = end + 1;
        if (line.empty() || line.front() == '#')
        {
            continue;
        }
        const std::size_t separator = line.find_first_of(" \t,;");
        std::string_view code = line.substr(0, separator);
        if (code.starts_with("0x") || code.starts_with("0X"))
        {
            code.remove_prefix(2);
        }
        uint32_t id = 0;
        if (!ParseNumber(code, id, 16))
        {
            continue;
        }
        const std::size_t name_start = separator == std::string_view::npos ? std::string_view::npos : line.find_first_not_of(" \t,;", separator);
        out[id] = name_start == std::string_view::npos ? std::string() : std::string(line.substr(name_start));
        ++count;
    }
    return count;
}

namespace
{

// The first blank-separated word of `rest`, removed from it ("" when rest is empty).
std::string_view NextWord(std::string_view& rest)
{
    rest = Trim(rest);
    const std::size_t blank = rest.find_first_of(" \t");
    const std::string_view word = rest.substr(0, blank);
    rest = blank == std::string_view::npos ? std::string_view() : rest.substr(blank);
    return word;
}

// "u8" / "u16" / "u24" / "u32" / "time" -> the field's size (and time flag); false for anything else.
bool ParseFieldType(std::string_view type_name, UdsExtField& field)
{
    static constexpr std::pair<std::string_view, uint8_t> kSizes[] = {{"u8", 1}, {"u16", 2}, {"u24", 3}, {"u32", 4}, {"time", 4}};
    for (const auto& [name, size] : kSizes)
    {
        if (type_name == name)
        {
            field.size = size;
            field.time = name == "time";
            return true;
        }
    }
    return false;
}

// "*0.25-40": every "*scale", "+offset" or "-offset" in turn.
void ParseFieldModifiers(std::string_view modifiers, UdsExtField& field)
{
    while (!modifiers.empty())
    {
        const char sign = modifiers[0];
        const std::size_t next = modifiers.find_first_of("*+-", 1);
        const std::string_view number_text = modifiers.substr(1, next == std::string_view::npos ? next : next - 1);
        double number = 0.0;
        if (ParseNumber(number_text, number))
        {
            if (sign == '*')
            {
                field.scale = number;
            }
            else
            {
                field.offset = sign == '-' ? -number : number;
            }
        }
        modifiers = next == std::string_view::npos ? std::string_view() : modifiers.substr(next);
    }
}

// "<name>:<type>[*scale][+offset]" -> field; false when the word is not of that form.
bool ParseField(std::string_view word, UdsExtField& field)
{
    const std::size_t colon = word.find(':');
    if (colon == std::string_view::npos)
    {
        return false;
    }
    field.name = std::string(word.substr(0, colon));
    const std::string_view type_and_modifiers = word.substr(colon + 1);
    const std::size_t first_modifier = type_and_modifiers.find_first_of("*+-");
    if (first_modifier != std::string_view::npos)
    {
        ParseFieldModifiers(type_and_modifiers.substr(first_modifier), field);
    }
    return ParseFieldType(type_and_modifiers.substr(0, first_modifier), field);
}

// " name value" for one field read big endian from bytes (bytes.size() >= field.size).
void AppendFieldValue(std::string& out, const UdsExtField& field, std::span<const uint8_t> bytes)
{
    uint64_t raw = 0;
    for (std::size_t i = 0; i < field.size; ++i)
    {
        raw = raw << 8 | bytes[i];
    }
    if (field.time)
    {
        const std::chrono::sys_seconds when{std::chrono::seconds{raw}};
        out += std::format(" {} {:%Y-%m-%d %H:%M:%S}Z", field.name, when);
    }
    else if (field.scale != 1.0 || field.offset != 0.0)
    {
        out += std::format(" {} {:g}", field.name, static_cast<double>(raw) * field.scale + field.offset);
    }
    else
    {
        out += std::format(" {} {}", field.name, raw);
    }
}

// One extended data record at the front of `bytes`: appends its line and returns how many bytes it
// took, 0 when its layout is unknown (the rest cannot be split then).
std::size_t AppendExtendedRecord(std::string& out, std::span<const uint8_t> bytes, const UdsDtcDefs& defs)
{
    const uint8_t record_number = bytes[0];
    const auto layout = defs.ext.find(record_number);
    if (layout == defs.ext.end() || bytes.size() < 1 + layout->second.size)
    {
        return 0;
    }
    out += std::format("\n  record 0x{:02X}:", record_number);
    std::size_t offset = 1;
    for (const UdsExtField& field : layout->second.fields)
    {
        AppendFieldValue(out, field, bytes.subspan(offset));
        offset += field.size;
    }
    return offset;
}

// One snapshot record at the front of `bytes`: record number, number of DIDs, then DID (2 bytes)
// + value each. Appends its line and returns the bytes taken, 0 when a DID has no definition.
std::size_t AppendSnapshotRecord(std::string& out, std::span<const uint8_t> bytes, const UdsDtcDefs& defs)
{
    if (bytes.size() < 2)
    {
        return 0;
    }
    const uint8_t record_number = bytes[0];
    const int did_count = bytes[1];
    std::string line = std::format("\n  snapshot 0x{:02X}:", record_number);
    std::size_t offset = 2;
    for (int i = 0; i < did_count; ++i)
    {
        if (offset + 2 > bytes.size())
        {
            return 0;
        }
        const auto did = static_cast<uint16_t>(bytes[offset] << 8 | bytes[offset + 1]);
        const auto field = defs.snap.find(did);
        if (field == defs.snap.end() || offset + 2 + field->second.size > bytes.size())
        {
            return 0;
        }
        AppendFieldValue(line, field->second, bytes.subspan(offset + 2));
        offset += 2 + field->second.size;
    }
    out += line;
    return offset;
}

} // namespace

int ParseDtcDefs(std::string_view text, UdsDtcDefs& out)
{
    int defined = 0;
    for (std::size_t at = 0; at < text.size();)
    {
        std::size_t end = text.find('\n', at);
        end = end == std::string_view::npos ? text.size() : end;
        std::string_view rest = text.substr(at, end - at);
        at = end + 1;

        const std::string_view keyword = NextWord(rest);
        const bool extended = keyword == "ext";
        const bool snapshot = keyword == "snap";
        if (!extended && !snapshot)
        {
            continue;
        }
        uint32_t id = 0; // the record number (ext) or the DID (snap)
        if (!ParseNumber(NextWord(rest), id, 16) || id > (extended ? 0xFFu : 0xFFFFu))
        {
            continue;
        }
        UdsExtRecord record;
        for (std::string_view word = NextWord(rest); !word.empty(); word = NextWord(rest))
        {
            UdsExtField field;
            if (ParseField(word, field))
            {
                record.size += field.size;
                record.fields.push_back(std::move(field));
            }
        }
        if (record.fields.empty())
        {
            continue;
        }
        if (extended)
        {
            out.ext[static_cast<uint8_t>(id)] = std::move(record);
        }
        else
        {
            out.snap[static_cast<uint16_t>(id)] = std::move(record.fields.front()); // one DID, one field
        }
        ++defined;
    }
    return defined;
}

std::string UdsDtcRecordText(std::span<const uint8_t> response, const UdsDtcDefs& defs)
{
    if (response.size() < 6 || response[0] != 0x59 || (response[1] != 0x04 && response[1] != 0x06))
    {
        return UdsDescribe({}, response);
    }
    const bool snapshot = response[1] == 0x04;
    std::string out = "DTC " + DtcEntry(response.subspan(2, 4));
    std::span<const uint8_t> rest = response.subspan(6);
    while (!rest.empty())
    {
        const std::size_t taken = snapshot ? AppendSnapshotRecord(out, rest, defs) : AppendExtendedRecord(out, rest, defs);
        if (taken == 0) // no definition for this record: its length is unknown, the rest stays hex
        {
            const std::size_t header = std::min<std::size_t>(snapshot ? 2 : 1, rest.size()); // record number (+ DID count)
            out += std::format("\n  {} 0x{:02X}: {}", snapshot ? "snapshot" : "record", rest[0], HexBytes(rest.subspan(header)));
            break;
        }
        rest = rest.subspan(taken);
    }
    return out;
}
