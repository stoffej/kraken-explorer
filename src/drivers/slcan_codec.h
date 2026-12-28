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

#pragma once

// Pure SLCAN (Lawicel) ASCII frame decoding, kept apart from the serial driver so
// it can be exercised without a port. A line of ASCII goes in, frame fields come
// out. The DLC table is kBusDlcLengths / BusLengthToDlc() from bus_message.h.

#include <cstdint>
#include <string_view>

#include "core/bus_message.h"

namespace slcan
{

inline constexpr int kStdIdLen = 3;
inline constexpr int kExtIdLen = 8;

[[nodiscard]] constexpr char HexNibble(uint8_t value) noexcept
{
    return value < 10 ? static_cast<char>('0' + value) : static_cast<char>('A' + value - 10);
}

[[nodiscard]] constexpr int FromHexNibble(char character) noexcept
{
    if (character >= '0' && character <= '9') { return character - '0'; }
    if (character >= 'A' && character <= 'F') { return character - 'A' + 10; }
    if (character >= 'a' && character <= 'f') { return character - 'a' + 10; }
    return -1;
}

// Decodes one SLCAN frame line (without the trailing '\r') into msg.
//
// Sets id, flags (extended/rtr/fd/brs, no tx), errors (0), len/dlc and data; the
// data area beyond the payload is zeroed. Timestamp, iface and direction are the
// caller's. Returns false and leaves msg unspecified if the line is not a valid
// frame -- including a data line whose payload is shorter than its DLC claims.
// A standard id spelled above 0x7FF is masked to 11 bits.
//
// Remote frames ('r'/'R') carry a DLC but no payload.
[[nodiscard]] constexpr bool ParseFrameLine(std::string_view line, BusMessage& msg) noexcept
{
    if (line.empty()) { return false; }

    uint16_t flags = 0;
    switch (line[0])
    {
        case 't':                                                                 break;
        case 'T': flags = bus_flag::kExtended;                                     break;
        case 'r': flags = bus_flag::kRtr;                                          break;
        case 'R': flags = bus_flag::kExtended | bus_flag::kRtr;                     break;
        case 'd': flags = bus_flag::kFd;                                           break;
        case 'D': flags = bus_flag::kExtended | bus_flag::kFd;                      break;
        case 'b': flags = bus_flag::kFd | bus_flag::kBrs;                           break;
        case 'B': flags = bus_flag::kExtended | bus_flag::kFd | bus_flag::kBrs;      break;
        default:
            return false;
    }

    const bool extended = (flags & bus_flag::kExtended) != 0;
    const bool fd = (flags & bus_flag::kFd) != 0;
    const int id_len = extended ? kExtIdLen : kStdIdLen;
    const size_t min_len = 1 + id_len + 1; // type + id + DLC

    if (line.size() < min_len) { return false; }

    uint32_t id = 0;
    for (int i = 1; i <= id_len; ++i)
    {
        const int nibble = FromHexNibble(line[i]);
        if (nibble < 0) { return false; }
        id = (id << 4) | static_cast<uint32_t>(nibble);
    }

    const int dlc = FromHexNibble(line[1 + id_len]);
    if (dlc < 0 || (!fd && dlc > 8))
    {
        return false;
    }

    // A remote frame requests data instead of carrying it: its DLC states how
    // many bytes are being asked for, and no payload digits follow it.
    const int data_len = kBusDlcLengths[dlc];
    const int payload_bytes = (flags & bus_flag::kRtr) ? 0 : data_len;

    if (line.size() < min_len + static_cast<size_t>(payload_bytes) * 2) { return false; }

    msg.id = id & (extended ? kCanIdMaskExtended : kCanIdMaskStandard);
    msg.flags = flags;
    msg.errors = 0;
    msg.type = BusType::kCan;
    SetLength(msg, data_len);
    msg.data = {};

    for (int i = 0; i < payload_bytes; ++i)
    {
        const int high = FromHexNibble(line[min_len + 2 * i]);
        const int low = FromHexNibble(line[min_len + 2 * i + 1]);
        if (high < 0 || low < 0) { return false; }
        msg.data[i] = static_cast<uint8_t>((high << 4) | low);
    }

    return true;
}

} // namespace slcan
