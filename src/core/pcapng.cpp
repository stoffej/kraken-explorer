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

#include "pcapng.h"

#include <algorithm>

#include "core/socket_can.h"

namespace
{

constexpr uint32_t kBtShb = 0x0A0D0D0A;
constexpr uint32_t kBtIdb = 0x00000001;
constexpr uint32_t kBtEpb = 0x00000006;

constexpr uint32_t kByteOrderMagic = 0x1A2B3C4D;
constexpr uint16_t kVersionMajor = 1;
constexpr uint16_t kVersionMinor = 0;

constexpr uint16_t kLinktypeCanSocketcan = 227;
constexpr uint32_t kSnaplen = 72;

constexpr uint8_t kCanfdBrs = 0x01;

constexpr uint16_t kOptEndofopt = 0;
constexpr uint16_t kOptIfName = 2;
constexpr uint16_t kOptShbUserappl = 4;

constexpr uint32_t kCanMtu = 16;
constexpr uint32_t kCanfdMtu = 72;

[[nodiscard]] constexpr uint32_t Padded4(uint32_t len) noexcept
{
    return (len + 3) & ~uint32_t{3};
}

void Pad4(std::vector<uint8_t>& out, uint32_t unpadded)
{
    out.insert(out.end(), Padded4(unpadded) - unpadded, 0);
}

// Option: code (2) + length (2) + value + padding.
void AppendOption(std::vector<uint8_t>& out, uint16_t code, std::string_view value)
{
    AppendLe(out, code);
    AppendLe(out, static_cast<uint16_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
    Pad4(out, static_cast<uint32_t>(value.size()));
}

void AppendEndOfOptions(std::vector<uint8_t>& out)
{
    AppendLe(out, kOptEndofopt);
    AppendLe(out, uint16_t{0});
}

}

void AppendSocketcanFrame(std::vector<uint8_t>& out, const BusMessage& message)
{
    // struct can_frame   { canid_t can_id; __u8 len; __u8 __pad; __u8 __res0; __u8 len8_dlc; __u8 data[8]; };
    // struct canfd_frame { canid_t can_id; __u8 len; __u8 flags; __u8 __res0; __u8 __res1; __u8 data[64]; };
    // can_id is in network byte order for LINKTYPE_CAN_SOCKETCAN. len8_dlc is
    // only meaningful for classic DLC codes above 8, which BusMessage cannot hold.
    const bool error = IsErrorFrame(message);
    const bool fd = HasFlag(message, bus_flag::kFd) && !error;
    const size_t begin = out.size();
    out.resize(begin + (fd ? kCanfdMtu : kCanMtu), 0);
    uint8_t* frame = out.data() + begin;

    const uint32_t id = socket_can::FrameId(message);
    frame[0] = static_cast<uint8_t>(id >> 24);
    frame[1] = static_cast<uint8_t>(id >> 16);
    frame[2] = static_cast<uint8_t>(id >> 8);
    frame[3] = static_cast<uint8_t>(id);

    if (error)
    {
        // Error frames are classic frames carrying the 8-byte error payload.
        const socket_can::ErrorFrame error_frame = socket_can::MakeErrorFrame(message);
        frame[4] = static_cast<uint8_t>(socket_can::kErrDlc);
        std::copy(error_frame.data.begin(), error_frame.data.end(), frame + 8);
        return;
    }

    const uint8_t len = std::min<uint8_t>(message.len, fd ? 64 : 8);
    frame[4] = len;
    if (fd && HasFlag(message, bus_flag::kBrs))
    {
        frame[5] = kCanfdBrs;
    }
    std::copy_n(message.data.begin(), len, frame + 8);
}

void PcapngAppendSectionHeader(std::vector<uint8_t>& out)
{
    constexpr std::string_view kAppName = "Kraken Explorer";
    constexpr uint32_t kOptLen = 4 + Padded4(kAppName.size()) + 4;  // userappl + endofopt
    // type(4) + total_length(4) + bom(4) + major(2) + minor(2) + section_length(8) + options + total_length(4)
    constexpr uint32_t kTotalLen = 4 + 4 + 4 + 2 + 2 + 8 + kOptLen + 4;

    AppendLe(out, kBtShb);
    AppendLe(out, kTotalLen);
    AppendLe(out, kByteOrderMagic);
    AppendLe(out, kVersionMajor);
    AppendLe(out, kVersionMinor);
    AppendLe(out, UINT64_MAX);  // section length: unspecified
    AppendOption(out, kOptShbUserappl, kAppName);
    AppendEndOfOptions(out);
    AppendLe(out, kTotalLen);
}

void PcapngAppendInterface(std::vector<uint8_t>& out, std::string_view name)
{
    const uint32_t opt_len = 4 + Padded4(static_cast<uint32_t>(name.size())) + 4;  // if_name + endofopt
    // type(4) + total_length(4) + linktype(2) + reserved(2) + snaplen(4) + options + total_length(4)
    const uint32_t total_len = 4 + 4 + 2 + 2 + 4 + opt_len + 4;

    AppendLe(out, kBtIdb);
    AppendLe(out, total_len);
    AppendLe(out, kLinktypeCanSocketcan);
    AppendLe(out, uint16_t{0});  // reserved
    AppendLe(out, kSnaplen);
    AppendOption(out, kOptIfName, name);
    AppendEndOfOptions(out);
    AppendLe(out, total_len);
}

void PcapngAppendPacket(std::vector<uint8_t>& out, const BusMessage& message, uint32_t iface_index)
{
    // Timestamp in the interface's ts_resol, default microseconds.
    const auto ts_us = static_cast<uint64_t>(message.ts_ns / 1000);
    const uint32_t captured_len = (HasFlag(message, bus_flag::kFd) && !IsErrorFrame(message)) ? kCanfdMtu : kCanMtu;
    // type(4) + total_length(4) + interface_id(4) + ts_high(4) + ts_low(4)
    // + captured_len(4) + original_len(4) + packet data (padded) + total_length(4)
    const uint32_t total_len = 4 + 4 + 4 + 4 + 4 + 4 + 4 + Padded4(captured_len) + 4;

    AppendLe(out, kBtEpb);
    AppendLe(out, total_len);
    AppendLe(out, iface_index);
    AppendLe(out, static_cast<uint32_t>(ts_us >> 32));
    AppendLe(out, static_cast<uint32_t>(ts_us));
    AppendLe(out, captured_len);
    AppendLe(out, captured_len);  // original length
    AppendSocketcanFrame(out, message);
    Pad4(out, captured_len);
    AppendLe(out, total_len);
}
