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

#include "ui/tentacle_sim.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numbers>

#include "core/platform.h"

#ifdef __linux__
#include <cerrno>
#include <linux/can.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "tentacle_dbc.inc" // const char* tentacle_dbc: examples/tentacle.dbc (src/ui/CMakeLists.txt)

namespace
{

constexpr uint32_t status_id = 0x100;   // KrakenStatus, every 4th tick
constexpr uint32_t tentacle_id = 0x111; // Tentacle1..8 = 0x111..0x118, every tick
constexpr int tentacles = 8;

void put16(uint8_t* p, long v)
{
    const auto u = static_cast<uint16_t>(v); // the int16 Angle as its two's complement
    p[0] = static_cast<uint8_t>(u & 0xFF);
    p[1] = static_cast<uint8_t>(u >> 8);
}

// ponytail: the waveforms are copied from examples/tentacle_sim.py (which stays for the MCP server and
// the benchmark logs); change both together, or let the script read these frames from the app.
std::array<uint8_t, 8> tentacle_frame(int n, double t)
{
    const double ph = n * 2.0 * std::numbers::pi / tentacles;
    const double angle = 150.0 * std::sin(0.5 * t + ph);       // deg
    const double curl = 50.0 + 50.0 * std::sin(0.8 * t + ph);  // %
    const double grip = std::max(0.0, 300.0 * std::sin(0.3 * t + ph)); // N, only when curled
    const int state = grip > 200.0 ? 2 : grip > 0.0 ? 1 : 0;
    std::array<uint8_t, 8> d{};
    put16(&d[0], std::lround(angle / 0.01));
    d[2] = static_cast<uint8_t>(std::lround(curl / 0.5));
    put16(&d[3], std::lround(grip / 0.1));
    d[5] = static_cast<uint8_t>(static_cast<int>(200.0 * curl / 100.0)); // suckers
    d[6] = static_cast<uint8_t>(state);
    return d;
}

std::array<uint8_t, 8> status_frame(double t, unsigned counter)
{
    const double depth = 1000.0 + 800.0 * std::sin(0.05 * t);   // m
    const double hr = 20.0 + 10.0 * std::sin(0.2 * t);          // bpm
    const double ink = std::max(0.0, 100.0 - std::fmod(t, 120.0)); // % drains, refills every 2 min
    const int mood = static_cast<int>(t / 10.0) % 5;
    std::array<uint8_t, 8> d{};
    put16(&d[0], std::lround(depth / 0.1));
    d[2] = static_cast<uint8_t>(std::lround(hr));
    d[3] = static_cast<uint8_t>(std::lround(ink / 0.5));
    d[4] = static_cast<uint8_t>(mood | (counter << 4));
    return d;
}

} // namespace

std::vector<std::pair<uint32_t, std::array<uint8_t, 8>>> tentacle_sim_frames(double t, unsigned tick)
{
    std::vector<std::pair<uint32_t, std::array<uint8_t, 8>>> out;
    for (int n = 0; n < tentacles; ++n)
    {
        out.emplace_back(tentacle_id + static_cast<uint32_t>(n), tentacle_frame(n, t));
    }
    if (tick % 4 == 0)
    {
        out.emplace_back(status_id, status_frame(t, (tick / 4) & 0xF));
    }
    return out;
}

std::string tentacle_sim_start(TentacleSim& sim, const std::string& iface)
{
    tentacle_sim_stop(sim);
#ifdef __linux__
    sockaddr_can addr{};
    addr.can_family = AF_CAN;
    addr.can_ifindex = static_cast<int>(if_nametoindex(iface.c_str()));
    if (addr.can_ifindex == 0)
    {
        return iface + ": " + std::strerror(ENODEV);
    }
    const int fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd < 0)
    {
        return iface + ": CAN socket: " + std::strerror(errno);
    }
    if (bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0)
    {
        const std::string err = iface + ": " + std::strerror(errno);
        close(fd);
        return err;
    }
    sim.iface = iface;
    sim.thread = std::jthread([fd](const std::stop_token& stop)
    {
        constexpr auto period = std::chrono::milliseconds(50); // a tick: every tentacle once
        platform_fine_timers();
        const auto t0 = std::chrono::steady_clock::now();
        for (unsigned tick = 0; !stop.stop_requested(); ++tick)
        {
            const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            for (const auto& [id, data] : tentacle_sim_frames(t, tick))
            {
                can_frame f{};
                f.can_id = id;
                f.len = 8;
                std::memcpy(f.data, data.data(), 8);
                (void)!write(fd, &f, sizeof f); // a full queue or a deleted link drops the frame, as on a bus
            }
            std::this_thread::sleep_until(t0 + (tick + 1) * period);
        }
        close(fd);
    });
    return {};
#else
    (void)iface;
    return "the tentacle simulator needs SocketCAN (Linux)";
#endif
}

void tentacle_sim_stop(TentacleSim& sim)
{
    sim.thread = {}; // request_stop + join: at most one tick
    sim.iface.clear();
}

std::string tentacle_sim_dbc()
{
    const std::filesystem::path base = platform_config_dir();
    if (base.empty())
    {
        return {};
    }
    std::error_code ec;
    const std::filesystem::path dir = base / "kraken-explorer";
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path = dir / "tentacle.dbc";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << tentacle_dbc;
    if (!out.flush())
    {
        return {};
    }
    const std::u8string s = path.u8string();
    return {s.begin(), s.end()};
}
