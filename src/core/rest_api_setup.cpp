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

#include "core/rest_api_routes.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <memory>

#include "app.h"
#include "core/rest_api.h"
#include "core/setup.h"
#include "db/model/lin_db.h"
#include "ui/can_status.h"
#include "ui/setup_dialog.h"

namespace
{

constexpr std::string_view kLinVersions[] = {"1.3", "2.0", "2.1", "2.2", "2.2A"}; // index = LinProtocolVersion
constexpr std::string_view kLinModes[] = {"monitor", "master", "slave"};         // index = LinNodeMode

std::string ErrorJson(std::string_view text)
{
    return std::format("{{\"error\":{}}}", JsonString(text));
}

std::string UintList(const std::vector<unsigned>& values)
{
    std::string out;
    for (const unsigned x : values)
    {
        out += std::format("{}{}", out.empty() ? "" : ",", x);
    }
    return "[" + out + "]";
}

// The fields of one request body, read into a SetupInterface; the first bad value wins `error`.
struct Fields
{
    std::string_view body;
    std::string error;
};

// Decimal, or hex with 0x (custom bit timing registers). Missing: untouched, false.
template <class T>
bool Num(Fields& fields, std::string_view key, T& out, uint64_t max)
{
    const std::string text = JsonGet(fields.body, key);
    if (text.empty())
    {
        return false;
    }
    const bool hex = text.starts_with("0x") || text.starts_with("0X");
    uint64_t value = 0;
    const char* first = text.data() + (hex ? 2 : 0);
    const auto [p, ec] = std::from_chars(first, text.data() + text.size(), value, hex ? 16 : 10);
    if (ec != std::errc{} || p != text.data() + text.size() || value > max)
    {
        fields.error = fields.error.empty() ? std::format("{}: a number up to {}", key, max) : fields.error;
        return false;
    }
    out = static_cast<T>(value);
    return true;
}

bool Flag(Fields& fields, std::string_view key, bool& out)
{
    const std::string text = JsonGet(fields.body, key);
    if (text.empty())
    {
        return false;
    }
    if (text != "true" && text != "false")
    {
        fields.error = fields.error.empty() ? std::format("{}: true or false", key) : fields.error;
        return false;
    }
    out = text == "true";
    return true;
}

template <class E, std::size_t N>
void Choice(Fields& fields, std::string_view key, E& out, const std::string_view (&names)[N])
{
    const std::string text = JsonGet(fields.body, key);
    if (text.empty())
    {
        return;
    }
    const auto it = std::ranges::find_if(names, [&](std::string_view n)
    {
        return std::ranges::equal(n, text, [](char lhs, char rhs) { return std::tolower(lhs) == std::tolower(rhs); });
    });
    if (it == std::end(names))
    {
        std::string all;
        for (const std::string_view name : names)
        {
            all += std::format("{}{}", all.empty() ? "" : ", ", name);
        }
        fields.error = fields.error.empty() ? std::format("{}: one of {}", key, all) : fields.error;
        return;
    }
    out = static_cast<E>(it - std::begin(names));
}

std::string InterfaceJson(const Iface& iface, const SetupInterface& setup_interface, const std::string& network)
{
    SetupInterface snapped = setup_interface;
    const CanTimingLists lists = CanSetupSnap(iface.info, snapped);
    return std::format(
        "{{\"name\":{},\"driver\":{},\"network\":{},\"bus_type\":{},\"up\":{},\"capabilities\":{},"
        "\"offered\":{{\"bitrates\":{},\"sample_points\":{},\"fd_bitrates\":{},\"fd_sample_points\":{}}},"
        "\"enabled\":{},\"configure\":{},\"bitrate\":{},\"sample_point\":{},\"can_fd\":{},\"fd_bitrate\":{},"
        "\"fd_sample_point\":{},\"listen_only\":{},\"one_shot\":{},\"triple_sampling\":{},\"auto_restart\":{},"
        "\"auto_restart_ms\":{},\"is_custom_bitrate\":{},\"custom_bitrate\":{},\"is_custom_fd_bitrate\":{},"
        "\"custom_fd_bitrate\":{},\"lin_baudrate\":{},\"lin_protocol\":{},\"lin_node_mode\":{},\"lin_listen_only\":{},"
        "\"lin_checksum_classic\":{},\"lin_ldf_path\":{},\"lin_schedule_table\":{},\"lin_slave_node\":{},"
        "\"lin_timebase_ms\":{},\"lin_jitter_us\":{}}}",
        JsonString(setup_interface.name), JsonString(setup_interface.driver), JsonString(network),
        JsonString(setup_interface.bus_type == BusType::kLin ? "LIN" : "CAN"), iface.info.up, iface.info.capabilities,
        UintList(lists.bitrates), UintList(lists.sample_points), UintList(lists.fd_bitrates),
        UintList(lists.fd_sample_points), setup_interface.enabled, setup_interface.configure, setup_interface.bitrate, setup_interface.sample_point, setup_interface.can_fd,
        setup_interface.fd_bitrate, setup_interface.fd_sample_point, setup_interface.listen_only, setup_interface.one_shot, setup_interface.triple_sampling, setup_interface.auto_restart,
        setup_interface.auto_restart_ms, setup_interface.is_custom_bitrate, setup_interface.custom_bitrate, setup_interface.is_custom_fd_bitrate, setup_interface.custom_fd_bitrate,
        setup_interface.lin_baudrate, JsonString(kLinVersions[static_cast<int>(setup_interface.lin_protocol)]),
        JsonString(kLinModes[static_cast<int>(setup_interface.lin_node_mode)]), setup_interface.lin_listen_only, setup_interface.lin_checksum_classic,
        JsonString(setup_interface.lin_ldf_path), JsonString(setup_interface.lin_schedule_table), JsonString(setup_interface.lin_slave_node),
        setup_interface.lin_timebase_ms, setup_interface.lin_jitter_us);
}

// Applies the fields of `body` to a copy of si, snaps CAN timing to what the interface offers and
// refuses a requested value it does not offer. "" on success.
std::string ApplyFields(const Iface& iface, SetupInterface& si, std::string_view body)
{
    SetupInterface setup_interface = si;
    Fields fields{body};
    const bool bitrate_given = Num(fields, "bitrate", setup_interface.bitrate, 10'000'000);
    const bool sample_point_given = Num(fields, "sample_point", setup_interface.sample_point, 1000);
    const bool fd_bitrate_given = Num(fields, "fd_bitrate", setup_interface.fd_bitrate, 20'000'000);
    const bool fsp = Num(fields, "fd_sample_point", setup_interface.fd_sample_point, 1000);
    bool fd = true;
    const bool fd_given = Flag(fields, "can_fd", fd);
    Flag(fields, "enabled", setup_interface.enabled);
    Flag(fields, "configure", setup_interface.configure);
    Flag(fields, "listen_only", setup_interface.listen_only);
    Flag(fields, "one_shot", setup_interface.one_shot);
    Flag(fields, "triple_sampling", setup_interface.triple_sampling);
    Flag(fields, "auto_restart", setup_interface.auto_restart);
    Num(fields, "auto_restart_ms", setup_interface.auto_restart_ms, 60'000);
    Flag(fields, "is_custom_bitrate", setup_interface.is_custom_bitrate);
    Num(fields, "custom_bitrate", setup_interface.custom_bitrate, 0xFFFFFF);
    Flag(fields, "is_custom_fd_bitrate", setup_interface.is_custom_fd_bitrate);
    Num(fields, "custom_fd_bitrate", setup_interface.custom_fd_bitrate, 0xFFFFFF);
    Num(fields, "lin_baudrate", setup_interface.lin_baudrate, 20'000);
    Choice(fields, "lin_protocol", setup_interface.lin_protocol, kLinVersions);
    Choice(fields, "lin_node_mode", setup_interface.lin_node_mode, kLinModes);
    Flag(fields, "lin_listen_only", setup_interface.lin_listen_only);
    Flag(fields, "lin_checksum_classic", setup_interface.lin_checksum_classic);
    Num(fields, "lin_timebase_ms", setup_interface.lin_timebase_ms, 255);
    Num(fields, "lin_jitter_us", setup_interface.lin_jitter_us, 65535);
    // Strings: a key that is present sets them, also to "".
    if (body.find("\"lin_schedule_table\"") != std::string_view::npos)
    {
        setup_interface.lin_schedule_table = JsonGet(body, "lin_schedule_table");
    }
    if (body.find("\"lin_slave_node\"") != std::string_view::npos)
    {
        setup_interface.lin_slave_node = JsonGet(body, "lin_slave_node");
    }
    if (!fields.error.empty())
    {
        return fields.error;
    }
    setup_interface.custom_bitrate = CustomBitrateClamp(setup_interface.custom_bitrate);
    setup_interface.custom_fd_bitrate = CustomFdBitrateClamp(setup_interface.custom_fd_bitrate);
    if (setup_interface.bus_type == BusType::kCan)
    {
        if (fd_given && fd && setup_interface.fd_bitrate == 0 && !setup_interface.is_custom_fd_bitrate)
        {
            setup_interface.fd_bitrate = 2'000'000; // FD on without a rate: the default, snapped below
        }
        const SetupInterface asked = setup_interface;
        const CanTimingLists lists = CanSetupSnap(iface.info, setup_interface);
        const auto refused = [](bool given, unsigned want, unsigned got, std::string_view key, const std::vector<unsigned>& offered)
        {
            return given && want != got ? std::format("{} {} not offered by the interface: {}", key, want, UintList(offered)) : "";
        };
        for (std::string error : {refused(bitrate_given, asked.bitrate, setup_interface.bitrate, "bitrate", lists.bitrates),
                              refused(sample_point_given, asked.sample_point, setup_interface.sample_point, "sample_point", lists.sample_points),
                              refused(fd_bitrate_given, asked.fd_bitrate, setup_interface.fd_bitrate, "fd_bitrate", lists.fd_bitrates),
                              refused(fsp, asked.fd_sample_point, setup_interface.fd_sample_point, "fd_sample_point", lists.fd_sample_points)})
        {
            if (!error.empty())
            {
                return error;
            }
        }
        if (fd_given && !fd)
        {
            setup_interface.fd_bitrate = 0; // ponytail: the setup dialog snaps it back on when it lists FD rates
            setup_interface.is_custom_fd_bitrate = false;
        }
        // As the dialog's CAN page: FD follows the data rate (snap already did that when it had lists).
        if (fd_given || fd_bitrate_given || !lists.bitrates.empty() || body.find("\"is_custom_fd_bitrate\"") != std::string_view::npos)
        {
            setup_interface.can_fd = setup_interface.fd_bitrate > 0 || setup_interface.is_custom_fd_bitrate;
        }
        if (setup_interface.can_fd && !si.can_fd && (iface.info.capabilities & iface_cap::kCanfd) == 0)
        {
            return "can_fd: the interface has no CAN FD";
        }
    }
    si = setup_interface;
    return "";
}

// POST /interface/<name>/ldf {"path": "/abs/x.ldf"}: the LDF onto the interface's network, as
// Setup's "Add Database..." on a LIN network does (a file already there is replaced).
std::string LdfJson(App& app, const Iface& iface, SetupNetwork& net, SetupInterface& setup_interface, std::string_view body, int& status)
{
    const std::string path = JsonGet(body, "path");
    if (path.empty())
    {
        return ErrorJson("path missing");
    }
    auto db = std::make_shared<LinDb>();
    if (!LinDbLoad(*db, path))
    {
        return ErrorJson(std::format("cannot load {}: {}", path, db->last_error));
    }
    std::erase_if(net.lin_dbs, [&](const auto& existing) { return existing->path == path; });
    for (SetupInterface& other : net.interfaces)
    {
        if (other.bus_type == BusType::kLin && (&other == &setup_interface || other.lin_ldf_path.empty()))
        {
            LinSetupApplyLdf(*db, other);
        }
    }
    net.lin_dbs.push_back(std::move(db));
    SetupRebuildCache(app.setup);
    status = 200;
    return InterfaceJson(iface, setup_interface, net.name);
}

// POST /interface/<name>/link {"up": true}: SocketCAN link up / down on the link worker (pkexec
// may prompt there, never here on the main thread). 202: started, poll GET /status for "up".
std::string LinkJson(App& app, const Iface& iface, std::string_view body, int& status)
{
    bool up = true;
    Fields fields{body};
    if (!Flag(fields, "up", up))
    {
        return ErrorJson(fields.error.empty() ? "up missing" : fields.error);
    }
    if (iface.ops == nullptr || std::string_view(iface.ops->name) != "SocketCAN")
    {
        return ErrorJson("link up / down is for SocketCAN interfaces only");
    }
    if (iface.info.up == up)
    {
        status = 200;
        return std::format("{{\"name\":{},\"up\":{},\"changed\":false}}", JsonString(iface.info.name), up);
    }
    if (app.can_status.link_busy)
    {
        status = 409;
        return ErrorJson("another link command is running");
    }
    ToggleLink(app, iface);
    status = 202;
    return std::format("{{\"name\":{},\"up\":{},\"pending\":true}}", JsonString(iface.info.name), up);
}

// GET /can_status: the CAN Status window's counters per interface (since its last open).
std::string CanStatusJson(const App& app)
{
    std::string out;
    for (const Iface& iface : app.ifaces)
    {
        const CanStatusRow row = iface.index < app.can_status.rows.size() ? app.can_status.rows[iface.index] : CanStatusRow{};
        const IfaceStats& s = row.stats;
        out += std::format("{}{{\"index\":{},\"name\":{},\"driver\":{},\"seen\":{},\"state\":{},\"rx_frames\":{},"
                           "\"rx_errors\":{},\"tx_frames\":{},\"tx_errors\":{},\"rx_overruns\":{},\"tx_dropped\":{},"
                           "\"bitrate\":{},\"data_bitrate\":{},\"load\":{},\"error_frames\":{}}}",
                           out.empty() ? "" : ",", iface.index, JsonString(iface.info.name),
                           JsonString(iface.ops != nullptr ? iface.ops->name : ""), row.seen, JsonString(IfaceStateName(s.state)),
                           s.rx_frames, s.rx_errors, s.tx_frames, s.tx_errors, s.rx_overruns, s.tx_dropped, s.bitrate,
                           s.data_bitrate, JsonString(row.load), row.error_frames);
    }
    return std::format("{{\"interfaces\":[{}]}}", out);
}

} // namespace

std::optional<std::string> RestSetupRoutes(App& app, std::string_view method, std::string_view path,
                                             std::string_view body, int& status)
{
    const bool post = method == "POST";
    if (method == "GET" && path == "/can_status")
    {
        status = 200;
        return CanStatusJson(app);
    }
    if (post && path == "/setup/reload")
    {
        if (app.measuring)
        {
            status = 409; // LinFrame* held by a running measurement do not survive a reload
            return ErrorJson("stop the measurement first");
        }
        std::vector<std::string> errors;
        const bool ok = SetupReloadDatabases(app.setup, &errors);
        std::string list;
        for (const std::string& error : errors)
        {
            list += (list.empty() ? "" : ",") + JsonString(error);
        }
        status = ok ? 200 : 400;
        return std::format("{{\"reloaded\":{},\"errors\":[{}]}}", ok, list);
    }
    constexpr std::string_view kPrefix = "/interface/";
    if (!path.starts_with(kPrefix) || (method != "GET" && !post))
    {
        return std::nullopt;
    }
    std::string_view name = path.substr(kPrefix.size());
    std::string_view sub;
    if (const std::size_t slash = name.find('/'); slash != std::string_view::npos)
    {
        sub = name.substr(slash + 1);
        name = name.substr(0, slash);
    }
    if ((sub != "" && sub != "ldf" && sub != "link") || (!post && sub != ""))
    {
        return std::nullopt;
    }
    status = 400;
    const auto it = std::ranges::find(app.ifaces, name, [](const Iface& iface) { return iface.info.name; });
    if (it == app.ifaces.end() || it->ops == nullptr)
    {
        status = 404;
        return ErrorJson(std::format("no such interface \"{}\" (see /status)", name));
    }
    if (post && app.measuring)
    {
        status = 409;
        return ErrorJson("stop the measurement first");
    }
    if (sub == "link")
    {
        return LinkJson(app, *it, body, status);
    }
    SetupInterface* setup_interface = SetupOf(app.setup, *it);
    if (setup_interface == nullptr)
    {
        return ErrorJson(std::format("\"{}\" is in no network: enable it first (/interface)", name));
    }
    SetupNetwork* owner = &*std::ranges::find_if(app.setup.networks, [&](const SetupNetwork& network)
    {
        return setup_interface >= network.interfaces.data() && setup_interface < network.interfaces.data() + network.interfaces.size();
    });
    if (sub == "ldf")
    {
        return LdfJson(app, *it, *owner, *setup_interface, body, status);
    }
    if (post)
    {
        if (std::string error = ApplyFields(*it, *setup_interface, body); !error.empty())
        {
            return ErrorJson(error);
        }
        SetupRebuildCache(app.setup);
    }
    status = 200;
    return InterfaceJson(*it, *setup_interface, owner->name);
}
