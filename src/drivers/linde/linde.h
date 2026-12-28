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

// LindeAPI driver (lin_usb LIN adapter): `extern const DriverOps kLindeDriver` in linde.cpp.
// Only the wire-to-BusMessage conversion is exposed, for the unit test.

#pragma once

#include "core/bus_message.h"
#include "drivers/linde/lin_usb_protocol.h"

// Converts a device->host bus frame (not a SET_DATA_ACK) to a LIN BusMessage.
// Sets everything except iface and ts_ns.
void LindeFrameToMessage(const lin_usb_host_frame_t& frame, BusMessage& message) noexcept;
