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

// The parts of SocketCAN link control that only build command lines and classify results
// (driver.h): portable, so the CAN Status window and its tests build everywhere. Windows and macOS
// have no SocketCAN: there the calls that would run `ip` report failure and no link exists.

#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include "drivers/driver.h"

namespace
{

// First existing absolute path: pkexec's polkit rule (packaging/) matches on it.
std::string IpExecutable()
{
    std::error_code ec;
    for (const char* path : {"/usr/sbin/ip", "/sbin/ip", "/usr/bin/ip", "/bin/ip"})
    {
        if (std::filesystem::exists(path, ec))
        {
            return path;
        }
    }
    return "ip";
}

std::string SamplePointArg(unsigned per_mille)
{
    return std::format("{:.3f}", per_mille / 1000.0);
}

// `ip link set <name> up type can ...` with the bit timing of c (ip-link(8) CAN syntax).
std::vector<std::string> CanUpArgs(const std::string& name, const IfaceConfig& config)
{
    std::vector<std::string> args = {"link", "set", name, "up", "type", "can",
                                   "bitrate", std::to_string(config.bitrate), "sample-point", SamplePointArg(config.sample_point)};
    if (config.can_fd)
    {
        args.insert(args.end(), {"dbitrate", std::to_string(config.fd_bitrate), "dsample-point",
                             SamplePointArg(config.fd_sample_point), "fd", "on"});
    }
    // Always explicit: the kernel keeps a ctrlmode flag until told otherwise (auto-baud sets it).
    args.insert(args.end(), {"listen-only", config.listen_only ? "on" : "off",
                         "restart-ms", config.auto_restart ? std::to_string(config.auto_restart_ms) : "0"});
    return args;
}

} // namespace

std::vector<std::string> IpLinkArgs(LinkOp link_op, const std::string& name, const IfaceConfig* timing)
{
    switch (link_op)
    {
    case LinkOp::kUp:
        if (timing)
        {
            return CanUpArgs(name, *timing);
        }
        return {"link", "set", name, "up"};
    case LinkOp::kDown:
        return {"link", "set", name, "down"};
    case LinkOp::kAddVcan:
        return {"link", "add", "dev", name, "up", "type", "vcan"}; // up at once: a new vcan is otherwise created down
    case LinkOp::kDelete:
        return {"link", "delete", name};
    }
    return {};
}

std::vector<std::string> IpCommand(const std::vector<std::string>& args, bool root)
{
    std::vector<std::string> cmd;
    if (!root)
    {
        cmd.emplace_back("pkexec");
    }
    cmd.push_back(IpExecutable());
    cmd.insert(cmd.end(), args.begin(), args.end());
    return cmd;
}

std::string NextVcanName(bool (*taken)(const std::string& name))
{
    for (unsigned n = 0;; ++n)
    {
        std::string name = std::format("vcan{}", n);
        if (!taken(name))
        {
            return name;
        }
    }
}

IpResult IpResultClassify(int exit_code, std::string_view err) noexcept
{
    if (exit_code == 0)
    {
        return IpResult::kOk;
    }
    if (exit_code == 126)
    {
        return IpResult::kDenied;
    }
    if (exit_code == 127 && err.find("authentication agent") != std::string_view::npos)
    {
        return IpResult::kNoAgent;
    }
    return IpResult::kFailed;
}

bool AutobaudHit(const BaudProbe& baud_probe) noexcept
{
    return baud_probe.frames >= 2 && baud_probe.errors == 0;
}

#ifndef __linux__
IpResult SocketcanRunIp(const std::vector<std::string>&)
{
    return IpResult::kFailed;
}

AutobaudResult SocketcanAutobaud(const std::string&, IfaceConfig)
{
    return {.bitrate = std::nullopt, .ip = IpResult::kFailed};
}

bool SocketcanLinkUp(const std::string&)
{
    return false;
}

bool SocketcanLinkExists(const std::string&)
{
    return false;
}
#endif
