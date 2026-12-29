/*

  Copyright (c) 2016 Hubert Denkmair <hubert@denkmair.de>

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

// The tentacle simulator, built in: what examples/tentacle_sim.py sends (8 tentacles every 50 ms,
// KrakenStatus every 200 ms, matching examples/tentacle.dbc), from a thread with its own SocketCAN
// socket, so the app receives it like any other node. Linux only (vcan).

#include <array>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct TentacleSim
{
    std::jthread thread; // sending while joinable
    std::string iface;   // the interface it sends on
    std::string error;   // why the last start failed, shown under its button
};

// One 50 ms tick at t seconds since the start: (CAN id, payload), as tentacle_sim.py's frames().
[[nodiscard]] std::vector<std::pair<uint32_t, std::array<uint8_t, 8>>> tentacle_sim_frames(double t, unsigned tick);

// Starts sending on SocketCAN interface `iface` (stops a running one first); the error text when
// the socket cannot be opened, empty on success.
[[nodiscard]] std::string tentacle_sim_start(TentacleSim& sim, const std::string& iface);
void tentacle_sim_stop(TentacleSim& sim);

// examples/tentacle.dbc (embedded) written to the config directory; its path, empty on failure.
[[nodiscard]] std::string tentacle_sim_dbc();
