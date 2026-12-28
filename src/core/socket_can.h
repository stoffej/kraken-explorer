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

// SocketCAN representation of a BusMessage, per <linux/can.h> and
// <linux/can/error.h>: the canid_t with its flag bits and, for error frames,
// the error class bits and 8-byte error payload. Shared by the candump, pcap,
// pcapng and MDF4 writers so every format describes a frame the same way.
//
// Names are lower-case on purpose: <linux/can.h> defines CAN_EFF_FLAG & co as
// macros, which would break these declarations in any file including both.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "core/bus_message.h"

namespace socket_can
{

// <linux/can.h>
inline constexpr uint32_t kEffFlag = 0x80000000U;
inline constexpr uint32_t kRtrFlag = 0x40000000U;
inline constexpr uint32_t kErrFlag = 0x20000000U;
inline constexpr uint32_t kEffMask = 0x1FFFFFFFU;

// <linux/can.h>: sizeof(struct can_frame) / sizeof(struct canfd_frame), canfd_frame::flags
inline constexpr std::size_t kCanMtu = 16;
inline constexpr std::size_t kCanfdMtu = 72;
inline constexpr uint8_t kCanfdBrs = 0x01;

// <linux/can/error.h>: error classes in can_id
inline constexpr uint32_t kErrTxTimeout = 0x00000001U;
inline constexpr uint32_t kErrCrtl       = 0x00000004U;
inline constexpr uint32_t kErrProt       = 0x00000008U;
inline constexpr uint32_t kErrAck        = 0x00000020U;
inline constexpr uint32_t kErrBusoff     = 0x00000040U;
inline constexpr uint32_t kErrBuserror   = 0x00000080U;
inline constexpr uint32_t kErrRestarted  = 0x00000100U;

// <linux/can/error.h>: error payload
inline constexpr int kErrDlc = 8;
inline constexpr uint8_t kErrCrtlRxOverflow  = 0x01;  // data[1]
inline constexpr uint8_t kErrCrtlRxWarning   = 0x04;  // data[1]
inline constexpr uint8_t kErrCrtlTxWarning   = 0x08;  // data[1]
inline constexpr uint8_t kErrCrtlRxPassive   = 0x10;  // data[1]
inline constexpr uint8_t kErrCrtlTxPassive   = 0x20;  // data[1]
inline constexpr uint8_t kErrCrtlActive       = 0x40;  // data[1]
inline constexpr uint8_t kErrProtBit          = 0x01;  // data[2]
inline constexpr uint8_t kErrProtForm         = 0x02;  // data[2]
inline constexpr uint8_t kErrProtStuff        = 0x04;  // data[2]
inline constexpr uint8_t kErrProtLocCrcSeq  = 0x08;  // data[3]

struct ErrorFrame
{
    uint32_t classes = 0;
    std::array<uint8_t, kErrDlc> data{};
};

// Error classes and payload for an error frame's bus_error bits.
[[nodiscard]] constexpr ErrorFrame MakeErrorFrame(const BusMessage& message) noexcept
{
    const uint16_t e = message.errors;
    ErrorFrame error;

    if (e & bus_error::kBit)
    {
        error.classes |= kErrProt | kErrBuserror;
        error.data[2] |= kErrProtBit;
    }
    if (e & bus_error::kForm)
    {
        error.classes |= kErrProt | kErrBuserror;
        error.data[2] |= kErrProtForm;
    }
    if (e & bus_error::kStuff)
    {
        error.classes |= kErrProt | kErrBuserror;
        error.data[2] |= kErrProtStuff;
    }
    if (e & bus_error::kCrc)
    {
        error.classes |= kErrProt | kErrBuserror;
        error.data[3] = kErrProtLocCrcSeq;
    }
    if (e & bus_error::kAck)
    {
        error.classes |= kErrAck | kErrBuserror;
    }
    if (e & bus_error::kBusOff)
    {
        error.classes |= kErrBusoff;
    }
    if (e & bus_error::kOverrun)
    {
        error.classes |= kErrCrtl;
        error.data[1] |= kErrCrtlRxOverflow;
    }
    if (e & bus_error::kTxTimeout)
    {
        error.classes |= kErrTxTimeout;
    }
    if (e & bus_error::kRestarted)
    {
        error.classes |= kErrRestarted;
    }
    // bus_error does not record whether TX or RX errors caused the state
    // change, so both directions are flagged.
    if (e & bus_error::kErrorWarning)
    {
        error.classes |= kErrCrtl;
        error.data[1] |= kErrCrtlRxWarning | kErrCrtlTxWarning;
    }
    if (e & bus_error::kErrorPassive)
    {
        error.classes |= kErrCrtl;
        error.data[1] |= kErrCrtlRxPassive | kErrCrtlTxPassive;
    }
    if (e & bus_error::kErrorActive)
    {
        error.classes |= kErrCrtl;
        error.data[1] |= kErrCrtlActive;
    }

    // Generic or otherwise unclassified: an unspecified bus error, which is also
    // how python-can writes error frames. Without any class bit readers such as
    // python-can do not recognise the frame as an error frame at all.
    if (error.classes == 0)
    {
        error.classes = kErrBuserror;
    }
    return error;
}

// canid_t: identifier plus EFF / RTR flags, or ERR flag plus error classes.
[[nodiscard]] constexpr uint32_t FrameId(const BusMessage& message) noexcept
{
    if (IsErrorFrame(message))
    {
        return kErrFlag | MakeErrorFrame(message).classes;
    }
    uint32_t id = CanId(message);
    if (HasFlag(message, bus_flag::kExtended)) { id |= kEffFlag; }
    if (HasFlag(message, bus_flag::kRtr))      { id |= kRtrFlag; }
    return id;
}

// The reverse: a struct can_frame (kCanMtu bytes) or canfd_frame (kCanfdMtu bytes) in host
// byte order into m: id with the EFF / RTR flags, FD / BRS, length clamped to the frame, data.
// An error frame gets errors = generic and no id. Returns the raw can_id so a caller can
// refine the error classes from it.
inline uint32_t DecodeFrame(const uint8_t* bytes, std::size_t nbytes, BusMessage& message) noexcept
{
    uint32_t id = 0;
    std::memcpy(&id, bytes, sizeof(id));
    const bool fd = nbytes == kCanfdMtu;
    if (id & kErrFlag)
    {
        message.errors = bus_error::kGeneric;
    }
    else
    {
        message.id = id & kEffMask;
        if (id & kEffFlag) { message.flags |= bus_flag::kExtended; }
        if (id & kRtrFlag) { message.flags |= bus_flag::kRtr; }
    }
    if (fd)
    {
        message.flags |= bus_flag::kFd;
        if (bytes[5] & kCanfdBrs) { message.flags |= bus_flag::kBrs; }
    }
    const uint8_t len = std::min<uint8_t>(bytes[4], fd ? 64 : 8);
    SetLength(message, len);
    if (!HasFlag(message, bus_flag::kRtr)) // RTR: len is the requested DLC, the payload bytes are undefined
    {
        std::copy_n(bytes + 8, len, message.data.begin());
    }
    return id;
}

}
