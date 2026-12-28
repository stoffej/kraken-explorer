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
#include "core/rest_api.h"
#include "core/rest_api_routes.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <utility>
#include <future>

#include "app.h"
#include "core/charconv.h"
#include "core/log.h"
#include "core/net.h"
#include "core/tasks.h"
#include "core/text.h"
#include "decoders/decoders.h"
#include "ui/diag_dialog.h"
#include "ui/graph.h"
#include "ui/value_search.h"
#include <imgui.h>
#include <imgui_internal.h>

std::string JsonString(std::string_view text)
{
    std::string out = "\"";
    for (const char character : text)
    {
        switch (character)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += character;
        }
    }
    return out + '"';
}

namespace
{

// ponytail: one connection at a time, HTTP/1.0, bodies up to 1 MB; enough for curl and scripts.
constexpr std::size_t kMaxRequest = 1 << 20;


std::string StatusJson(App& app)
{
    std::string ifaces;
    for (const Iface& iface : app.ifaces)
    {
        const SetupInterface* setup_interface = SetupOf(app.setup, iface);
        ifaces += std::format("{}{{\"index\":{},\"driver\":{},\"name\":{},\"open\":{},\"up\":{},\"enabled\":{}}}",
                              ifaces.empty() ? "" : ",", iface.index, JsonString(iface.ops ? iface.ops->name : ""),
                              JsonString(iface.info.name), iface.open && !iface.failed.load(), iface.info.up, setup_interface != nullptr && setup_interface->enabled);
    }
    return std::format("{{\"measuring\":{},\"recording\":{},\"record_armed\":{},\"trace_frames\":{},\"interfaces\":[{}]}}",
                       app.measuring, app.recorder.recording.load(), app.recorder.armed, TraceSize(app.trace), ifaces);
}

// {"iface":"vcan0","id":..,"data":"01 02",...} -> sent; the error text when not.
std::string SendJson(App& app, std::string_view body)
{
    const auto iface = std::ranges::find(app.ifaces, JsonGet(body, "iface"), [](const Iface& i) { return i.info.name; });
    if (iface == app.ifaces.end())
    {
        return "no such interface";
    }
    BusMessage message;
    const std::string id = JsonGet(body, "id");
    if (std::from_chars(id.data(), id.data() + id.size(), message.id).ec != std::errc{})
    {
        return "id missing";
    }
    message.iface = iface->index;
    message.flags |= JsonGet(body, "extended") == "true" ? bus_flag::kExtended : 0;
    message.flags |= JsonGet(body, "fd") == "true" ? bus_flag::kFd : 0;
    int len = 0;
    const std::string hex = JsonGet(body, "data");
    for (std::size_t i = 0; i < hex.size();)
    {
        if (hex[i] == ' ')
        {
            ++i;
            continue;
        }
        unsigned byte = 0;
        if (i + 2 > hex.size() || len == kBusMaxDataBytes
            || std::from_chars(hex.data() + i, hex.data() + i + 2, byte, 16).ec != std::errc{})
        {
            return "data: hex bytes like \"01 02 A3\"";
        }
        message.data[static_cast<std::size_t>(len++)] = static_cast<uint8_t>(byte);
        i += 2;
    }
    SetLength(message, static_cast<uint8_t>(len));
    return IfaceSend(*iface, message) ? "" : "interface not open";
}

// {"name":"vcan0"} (empty: the next free vcanN): creates the vcan (or brings an existing one up)
// and re-enumerates the interfaces. Runs on the server thread: `ip` goes through pkexec, which
// can wait for a password prompt unless the polkit rule (packaging/) is installed.
std::string VcanJson(App& app, std::string_view body, int& status)
{
    status = 400;
    if (!kSocketcanAvailable)
    {
        return "{\"error\":\"vcan needs SocketCAN (Linux)\"}";
    }
    std::string name = JsonGet(body, "name");
    if (name.empty())
    {
        name = NextVcanName([](const std::string& candidate) { return SocketcanLinkExists(candidate); });
    }
    // What the polkit rule allows (IFNAMSIZ - 1), and nothing ip could take as an option.
    if (name.size() > 15 || name.starts_with('-')
        || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") != std::string::npos)
    {
        return "{\"error\":\"name: up to 15 of A-Z a-z 0-9 _ . -\"}";
    }
    bool measuring = false;
    TasksRunOnMainBlocking(app.tasks, app, [&](App& a) { measuring = a.measuring; });
    if (measuring)
    {
        status = 409; // the interface list is not re-enumerated under open interfaces
        return "{\"error\":\"stop the measurement first\"}";
    }
    IpResult ip_result = IpResult::kOk;
    if (!SocketcanLinkExists(name))
    {
        ip_result = SocketcanRunIp(IpLinkArgs(LinkOp::kAddVcan, name));
    }
    else if (!SocketcanLinkUp(name))
    {
        ip_result = SocketcanRunIp(IpLinkArgs(LinkOp::kUp, name));
    }
    if (ip_result != IpResult::kOk)
    {
        status = ip_result == IpResult::kFailed ? 500 : 403;
        return std::format("{{\"error\":{}}}", JsonString(IpErrorText(ip_result, name)));
    }
    std::string out;
    TasksRunOnMainBlocking(app.tasks, app, [&](App& a)
    {
        if (!a.measuring)
        {
            IfacesEnumerate(a.ifaces);
        }
        out = StatusJson(a);
    });
    status = 200;
    return std::format("{{\"vcan\":{},{}", JsonString(name), out.substr(1));
}

// {"name":"vcan0","enabled":true}: the interface takes part in the next measurement. One not in
// the setup yet (a vcan created after the start) gets its own network, as Setup's Refresh does.
std::string InterfaceJson(App& app, std::string_view body, int& status)
{
    status = 400;
    if (app.measuring)
    {
        status = 409;
        return "{\"error\":\"stop the measurement first\"}";
    }
    const std::string name = JsonGet(body, "name");
    const auto it = std::ranges::find(app.ifaces, name, [](const Iface& iface) { return iface.info.name; });
    if (it == app.ifaces.end() || it->ops == nullptr)
    {
        return std::format("{{\"error\":{}}}", JsonString(std::format("no such interface \"{}\" (see /status)", name)));
    }
    const bool enable = JsonGet(body, "enabled") != "false";
    if (SetupInterface* setup_interface = SetupOf(app.setup, *it))
    {
        setup_interface->enabled = enable;
    }
    else if (enable)
    {
        std::string net;
        for (int i = 1; net.empty() || SetupFindNetwork(app.setup, net); ++i)
        {
            net = std::format("Network {}", i);
        }
        app.setup.networks.push_back(
            {.name = net, .interfaces = {{.driver = it->ops->name, .name = it->info.name, .bus_type = it->info.bus_type}}});
    }
    SetupRebuildCache(app.setup);
    status = 200;
    return StatusJson(app);
}

// {"path":"/abs/x.dbc","iface":"vcan0"}: a CAN database (DBC / DBF / SYM) on the network of
// the interface, as Setup's "Add Database..." does; a file already there is reloaded.
std::string DatabaseJson(App& app, std::string_view body, int& status)
{
    status = 400;
    const std::string file = JsonGet(body, "path");
    const std::string name = JsonGet(body, "iface");
    if (file.empty())
    {
        return "{\"error\":\"path missing\"}";
    }
    const auto net = std::ranges::find_if(app.setup.networks, [&](const SetupNetwork& network)
    {
        return std::ranges::contains(network.interfaces, name, &SetupInterface::name);
    });
    if (net == app.setup.networks.end())
    {
        return std::format("{{\"error\":{}}}", JsonString(std::format("\"{}\" is in no network: enable it first (/interface)", name)));
    }
    if (!SetupAddCanDb(*net, file))
    {
        return std::format("{{\"error\":{}}}", JsonString("cannot load " + file));
    }
    SetupRebuildCache(app.setup);
    const auto db = std::ranges::find(net->can_dbs, file, [](const auto& database) { return database->path; });
    status = 200;
    return std::format("{{\"path\":{},\"network\":{},\"messages\":{}}}", JsonString(file), JsonString(net->name),
                       (*db)->messages.size());
}

// "Message.Signal", or "Signal" when only one message has it, among the setup's databases.
std::optional<SignalEntry> FindSignal(SignalSearch& search, const Setup& setup, std::string_view name)
{
    SignalSearchUpdate(search, setup, std::string(name)); // also ranks s.hits for UnknownSignal
    std::optional<SignalEntry> found;
    for (const SignalEntry& entry : search.entries)
    {
        if (entry.label == name)
        {
            return entry;
        }
        if (entry.label.size() > name.size() && entry.label.ends_with(name) && entry.label[entry.label.size() - name.size() - 1] == '.')
        {
            if (found)
            {
                return std::nullopt; // ambiguous: the error lists the candidates
            }
            found = entry;
        }
    }
    return found;
}

std::string UnknownSignal(const SignalSearch& search, std::string_view name)
{
    std::string close;
    for (std::size_t i = 0; i < std::min<std::size_t>(search.hits.size(), 10); ++i)
    {
        close += (close.empty() ? "" : ", ") + search.entries[static_cast<std::size_t>(search.hits[i].entry)].label;
    }
    return std::format("{{\"error\":{}}}", JsonString(std::format("unknown signal \"{}\" (load a DBC first?){}{}", name,
                                                                   close.empty() ? "" : "; closest: ", close)));
}

// {"signals":"Msg.A, Msg.B","view":"time"|"xy"}: a new graph window in the current tab, as the
// trace window's "Add to New Graph". XY: the first signal is X, the others Y.
std::string GraphJson(App& app, std::string_view body, int& status)
{
    status = 400;
    WorkspaceTab* tab = WorkspaceCurrent(app.workspace);
    const std::string view = JsonGet(body, "view");
    const bool is_xy = view == "xy";
    if (!view.empty() && view != "time" && !is_xy)
    {
        return "{\"error\":\"view: time or xy\"}";
    }
    SignalSearch search;
    std::vector<SignalEntry> picked;
    const std::string list = JsonGet(body, "signals");
    for (std::string_view rest = list; !rest.empty();)
    {
        const std::size_t comma = rest.find(',');
        const std::string_view name = Trim(rest.substr(0, comma));
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        if (name.empty())
        {
            continue;
        }
        const auto match = FindSignal(search, app.setup, name);
        if (!match)
        {
            return UnknownSignal(search, name);
        }
        picked.push_back(*match);
    }
    // "graph": add to that existing window ("Graph", "Graph 2", ...) instead of opening a new one.
    const std::string target = JsonGet(body, "graph");
    if (picked.size() < (is_xy && target.empty() ? 2u : 1u))
    {
        return is_xy && target.empty() ? "{\"error\":\"xy needs two signals or more: X first, then Y\"}"
                                    : "{\"error\":\"signals missing (\\\"Message.Signal, ...\\\")\"}";
    }
    if (tab == nullptr)
    {
        status = 409;
        return "{\"error\":\"no workspace tab\"}";
    }
    const auto title = [](const GraphState& gs) { return gs.id == 0 ? std::string("Graph") : std::format("Graph {}", gs.id); };
    GraphState* target_graph = nullptr;
    if (!target.empty())
    {
        const auto found = std::ranges::find_if(tab->graphs, [&](const GraphState& gs) { return title(gs) == target; });
        if (found == tab->graphs.end())
        {
            return "{\"error\":\"no such graph (\\\"Graph\\\", \\\"Graph 2\\\", ...)\"}";
        }
        target_graph = &*found;
    }
    // The docked "Graph" while it is still empty, else a new graph docked beside it.
    const auto main = std::ranges::find(tab->graphs, 0u, &GraphState::id);
    GraphState& graph = target_graph != nullptr                                ? *target_graph
                    : main != tab->graphs.end() && main->signals.empty() ? *main
                                                                           : GraphNew(*tab);
    if (graph.id != 0 && target_graph == nullptr)
    {
        // A tab beside the docked "Graph", as its "+" button makes, not a floating window.
        const ImGuiWindow* docked = ImGui::FindWindowByName(WorkspaceWindowName(*tab, "Graph").c_str());
        graph.dock_into = docked != nullptr && docked->DockNode != nullptr ? docked->DockNode->ID : 0;
    }
    ImGui::SetWindowFocus(WorkspaceWindowName(*tab, title(graph).c_str()).c_str());
    if (target_graph == nullptr || !view.empty())
    {
        graph.view = is_xy ? GraphView::kXy : GraphView::kTimeSeries;
    }
    std::string labels;
    for (const SignalEntry& entry : picked)
    {
        GraphAddSignal(graph, app.setup, entry);
        labels += (labels.empty() ? "" : ",") + JsonString(entry.label);
    }
    status = 200;
    return std::format("{{\"graph\":{},\"view\":{},\"signals\":[{}]}}", JsonString(title(graph)),
                       JsonString(graph.view == GraphView::kXy ? "xy" : "time"), labels);
}

// {"signal":"Msg.Sig","from":10,"to":20}: the tab's Value Search, brought to the front, on that
// signal and range (missing bound = open). An unknown signal is left in its fuzzy search box.
std::string ValueSearchJson(App& app, std::string_view body, int& status)
{
    status = 400;
    WorkspaceTab* tab = WorkspaceCurrent(app.workspace);
    const std::string name = JsonGet(body, "signal");
    if (tab == nullptr)
    {
        status = 409;
        return "{\"error\":\"no workspace tab\"}";
    }
    if (name.empty())
    {
        return "{\"error\":\"signal missing\"}";
    }
    double bounds[2] = {-std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
    const std::string text[2] = {JsonGet(body, "from"), JsonGet(body, "to")};
    for (int i = 0; i < 2; ++i)
    {
        const char* end = text[i].data() + text[i].size();
        if (!text[i].empty() && FloatFromChars(text[i].data(), end, bounds[i]).ptr != end)
        {
            return std::format("{{\"error\":{}}}", JsonString(std::format("{}: a number", i == 0 ? "from" : "to")));
        }
    }
    ValueSearch& value_search = app.value_searches[tab->uid];
    ImGui::SetWindowFocus(WorkspaceWindowName(*tab, "Value Search").c_str());
    value_search.raw = false;
    SignalSearch search;
    const auto match = FindSignal(search, app.setup, name);
    if (!match)
    {
        value_search.query = name;
        return UnknownSignal(search, name);
    }
    value_search.query.clear();
    value_search.signal = *match;
    value_search.setup_generation = app.setup.generation; // else its first draw drops the pick as stale
    value_search.from = text[0];
    value_search.to = text[1];
    value_search.hits.clear();
    value_search.status.clear();
    ValueSearchStart(app, value_search, bounds[0], bounds[1], false);
    status = 200;
    return std::format("{{\"signal\":{},\"hits\":{},\"truncated\":{},\"scanning\":{},\"status\":{}}}", JsonString(match->label),
                       value_search.hits.size(), value_search.truncated, value_search.job.valid(), JsonString(value_search.status));
}

// A menu command by its label for /command(s). Not Exit (the API would end its own app) and
// not Open Recording Folder (its menu item has no handler yet).
Command RestCommand(std::string_view label)
{
    const Command cmd = CommandByLabel(label);
    return cmd == Command::kExit || cmd == Command::kRecordingOpenFolder ? Command::kCount : cmd;
}

// GET /setup: networks (interfaces, databases) and every signal of their databases, the names
// /graph and /value_search take.
std::string SetupJson(App& app)
{
    std::string nets;
    for (const SetupNetwork& n : app.setup.networks)
    {
        std::string ifs;
        for (const SetupInterface& setup_interface : n.interfaces)
        {
            ifs += std::format("{}{{\"name\":{},\"driver\":{},\"enabled\":{}}}", ifs.empty() ? "" : ",", JsonString(setup_interface.name),
                               JsonString(setup_interface.driver), setup_interface.enabled);
        }
        std::string dbs;
        for (const auto& db : n.can_dbs)
        {
            dbs += (dbs.empty() ? "" : ",") + JsonString(db->path);
        }
        for (const auto& db : n.lin_dbs)
        {
            dbs += (dbs.empty() ? "" : ",") + JsonString(db->path);
        }
        nets += std::format("{}{{\"name\":{},\"interfaces\":[{}],\"databases\":[{}]}}", nets.empty() ? "" : ",",
                            JsonString(n.name), ifs, dbs);
    }
    SignalSearch search;
    SignalSearchUpdate(search, app.setup, "");
    std::string sigs;
    for (const SignalEntry& entry : search.entries)
    {
        const std::string& unit = entry.can_sig != nullptr ? entry.can_sig->unit : entry.lin_sig != nullptr ? entry.lin_sig->unit : std::string{};
        sigs += std::format("{}{{\"name\":{},\"unit\":{},\"network\":{}}}", sigs.empty() ? "" : ",", JsonString(entry.label),
                            JsonString(unit), JsonString(app.setup.networks[entry.network].name));
    }
    return std::format("{{\"networks\":[{}],\"signals\":[{}]}}", nets, sigs);
}

// GET /windows: titles of the current tab's windows that were drawn last frame ("Trace", "Log",
// "Graph 2", ...), the names /focus takes. Docked ones count also behind another tab.
std::string WindowsJson(App& app)
{
    const WorkspaceTab* tab = WorkspaceCurrent(app.workspace);
    std::string out;
    for (const ImGuiWindow* window : ImGui::GetCurrentContext() != nullptr ? GImGui->Windows : ImVector<ImGuiWindow*>{})
    {
        const std::string_view name = window->Name;
        const std::size_t sep = name.find("###");
        if (tab != nullptr && sep != std::string_view::npos && name.ends_with(std::format("@{}", tab->uid))
            && (window->DockIsActive || (window->WasActive && (window->Flags & ImGuiWindowFlags_ChildWindow) == 0)))
        {
            out += (out.empty() ? "" : ",") + JsonString(name.substr(0, sep));
        }
    }
    return std::format("{{\"windows\":[{}]}}", out);
}

// "0x7E0", "7E0h" is not accepted; a JSON number is decimal.
std::optional<uint32_t> JsonId(std::string_view text)
{
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X"))
    {
        text.remove_prefix(2);
        base = 16;
    }
    uint32_t id = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), id, base);
    return ec == std::errc{} && end == text.data() + text.size() && id <= kCanIdMaskExtended ? std::optional(id) : std::nullopt;
}

// /uds and /uds/scan wait for ECUs, up to seconds: only the interface lookup runs on the main
// thread, the request itself on this one, so the UI keeps drawing meanwhile.
// /uds/dtc_file, /uds/did_file: write (or extend) a "<hex code> <text>" file, the format the UDS
// window's DTC text / DID text Load reads, one per product. codes: one "<code> <text>" per line.
std::string CodeFileJson(std::string_view path, std::string_view body, int& status)
{
    const std::string file = JsonGet(body, "path");
    if (file.empty())
    {
        status = 400;
        return "{\"error\":\"path missing\"}";
    }
    const bool dtc = path == "/uds/dtc_file";
    std::map<uint32_t, std::string> incoming;
    ParseCodeLines(JsonGet(body, "codes"), incoming);
    // The file's own lines stay as they are (comments, hand-written entries); a line whose code
    // is in `incoming` gets the new text, the rest of `incoming` is appended.
    std::string out;
    bool fresh = true;
    if (std::ifstream input(file); input && JsonGet(body, "replace") != "true")
    {
        fresh = false;
        for (std::string line; std::getline(input, line);)
        {
            std::map<uint32_t, std::string> one;
            if (ParseCodeLines(line, one) == 1 && incoming.contains(one.begin()->first))
            {
                const uint32_t code = one.begin()->first;
                line = std::format("{:0{}X} {}", code, dtc ? 6 : 4, incoming[code]);
                incoming.erase(code);
            }
            out += line;
            out += '\n';
        }
    }
    std::string product = JsonGet(body, "product");
    std::ranges::replace_if(product, [](char character) { return character == '\n' || character == '\r'; }, ' ');
    if (fresh && !product.empty())
    {
        out += std::format("# {} for {}\n", dtc ? "DTC texts" : "DID names", product);
    }
    for (const auto& [code, text] : incoming)
    {
        out += std::format("{:0{}X} {}\n", code, dtc ? 6 : 4, text);
    }
    std::ofstream output_file(file, std::ios::binary);
    if (!output_file)
    {
        status = 400;
        return std::format("{{\"error\":{}}}", JsonString("cannot write " + file));
    }
    output_file << out;
    std::map<uint32_t, std::string> all;
    ParseCodeLines(out, all);
    status = 200;
    return std::format("{{\"path\":{},\"codes\":{}}}", JsonString(file), all.size());
}

std::string UdsJson(App& app, std::string_view path, std::string_view body, int& status)
{
    if (path == "/uds/dtc_file" || path == "/uds/did_file")
    {
        return CodeFileJson(path, body, status);
    }
    static constexpr std::string_view kRoutes[] = {"/uds", "/uds/scan", "/uds/services", "/uds/dids", "/uds/session",
                                                  "/uds/tester_present", "/uds/reset", "/uds/security", "/uds/dtc",
                                                  "/uds/dtc/clear"};
    if (std::ranges::find(kRoutes, path) == std::end(kRoutes))
    {
        status = 404;
        return "{\"error\":\"no such route\"}";
    }
    int index = -1;
    const std::string name = JsonGet(body, "iface");
    TasksRunOnMainBlocking(app.tasks, app, [&](App& a)
    {
        const auto it = std::ranges::find(a.ifaces, name, [](const Iface& i) { return i.info.name; });
        index = it != a.ifaces.end() ? it->index : -1;
    });
    status = 400;
    if (index < 0)
    {
        return "{\"error\":\"no such interface\"}";
    }
    const auto send = [&app](const BusMessage& message) { return SendUdsFrame(app, message); };
    const bool ext = JsonGet(body, "extended") == "true";
    const auto ecu_json = [](const UdsEcu& e)
    {
        return std::format("{{\"tx\":\"0x{:X}\",\"rx\":\"0x{:X}\",\"extended\":{},\"guessed\":{}{}}}",
                           e.tx_id, e.rx_id, e.extended, e.guessed,
                           e.name.empty() ? "" : std::format(",\"name\":{}", JsonString(e.name)));
    };
    if (path == "/uds/scan")
    {
        std::vector<UdsEcu> ecus;
        if (JsonGet(body, "physical") == "true")
        {
            UdsSweep uds_sweep;
            uds_sweep.transport = {.iface = static_cast<uint16_t>(index), .extended = ext};
            if (const auto first_id = JsonId(JsonGet(body, "first")))
            {
                uds_sweep.first = *first_id;
            }
            if (const auto last_id = JsonId(JsonGet(body, "last")))
            {
                uds_sweep.last = *last_id;
            }
            if (const auto te = JsonId(JsonGet(body, "tester")))
            {
                uds_sweep.tester = static_cast<uint8_t>(*te);
            }
            ecus = RunUdsSweep(app.uds_client, send, uds_sweep);
        }
        else
        {
            const auto tester = JsonId(JsonGet(body, "tester"));
            ecus = UdsScan(app.uds_client, send, static_cast<uint16_t>(index), std::chrono::milliseconds(300), {},
                            tester ? static_cast<uint8_t>(*tester) : uint8_t{0xF2});
        }
        std::string out;
        for (const UdsEcu& ecu : ecus)
        {
            out += (out.empty() ? "" : ",") + ecu_json(ecu);
        }
        status = 200;
        return std::format("{{\"ecus\":[{}]}}", out);
    }

    // Transport shared by /uds, /uds/services and /uds/dids.
    const auto byte_of = [&](const char* key) -> std::optional<uint8_t>
    {
        const auto value = JsonId(JsonGet(body, key));
        return value && *value <= 0xFF ? std::optional<uint8_t>(static_cast<uint8_t>(*value)) : std::nullopt;
    };
    const auto tx = JsonId(JsonGet(body, "tx"));
    const auto rx = JsonId(JsonGet(body, "rx"));
    if (!tx || !rx)
    {
        return "{\"error\":\"need tx, rx (number or \\\"0x7E0\\\")\"}";
    }
    UdsTarget target{.iface = static_cast<uint16_t>(index), .tx_id = *tx, .rx_id = *rx, .extended = ext,
                .fd = JsonGet(body, "fd") == "true", .brs = JsonGet(body, "brs") == "true", .tx_len = 64};
    if (const auto p = byte_of("padding"))
    {
        target.padding = *p;
    }
    target.tx_ae = byte_of("tx_ae");
    target.rx_ae = byte_of("rx_ae");
    UdsTiming timing;
    const auto seconds = [&](const char* key, std::chrono::milliseconds& dst)
    {
        const std::string text = JsonGet(body, key);
        double sec = 0.0;
        if (!text.empty() && FloatFromChars(text.data(), text.data() + text.size(), sec).ec == std::errc{} && sec > 0.0)
        {
            dst = std::chrono::milliseconds(static_cast<int64_t>(sec * 1000.0));
        }
    };
    seconds("timeout", timing.p2);
    seconds("p2_star", timing.p2_star);

    if (path == "/uds/services")
    {
        std::string out;
        for (const UdsServiceProbe& uds_service_probe : UdsServiceScan(app.uds_client, send, target, timing))
        {
            if (uds_service_probe.Supported())
            {
                out += std::format("{}{{\"sid\":\"0x{:02X}\",\"name\":{}}}", out.empty() ? "" : ",", uds_service_probe.sid,
                                   JsonString(UdsServiceName(uds_service_probe.sid)));
            }
        }
        status = 200;
        return std::format("{{\"services\":[{}]}}", out);
    }
    if (path == "/uds/dids")
    {
        const auto first = JsonId(JsonGet(body, "first")).value_or(0xF180);
        const auto last = JsonId(JsonGet(body, "last")).value_or(0xF1FF);
        std::string out;
        for (const UdsDidValue& uds_did_value : UdsDidScan(app.uds_client, send, target, static_cast<uint16_t>(first),
                                                 static_cast<uint16_t>(last), timing))
        {
            out += std::format("{}{{\"did\":\"0x{:04X}\",\"name\":{},\"data\":{}}}", out.empty() ? "" : ",", uds_did_value.did,
                               JsonString(std::string(UdsDidName(uds_did_value.did))), JsonString(FormatHexBytes(uds_did_value.data)));
        }
        status = 200;
        return std::format("{{\"dids\":[{}]}}", out);
    }

    // The convenience routes build the request bytes; /uds takes them as given.
    std::optional<std::vector<uint8_t>> req;
    std::string bad; // a field the route could not use: 400 with its name
    const auto named = [&](const char* key, std::initializer_list<std::pair<const char*, uint8_t>> names, uint8_t fallback)
    {
        const std::string value = JsonGet(body, key);
        if (value.empty())
        {
            return fallback;
        }
        for (const auto& [name, sub] : names)
        {
            if (value == name)
            {
                return sub;
            }
        }
        if (const auto byte = byte_of(key))
        {
            return *byte;
        }
        bad = key;
        return fallback;
    };
    if (path == "/uds/session")
    {
        req = {0x10, named("session", {{"default", 1}, {"programming", 2}, {"extended", 3}, {"safety", 4}}, 3)};
    }
    else if (path == "/uds/tester_present")
    {
        req = {0x3E, 0x00};
    }
    else if (path == "/uds/reset")
    {
        req = {0x11, named("kind", {{"hard", 1}, {"keyOffOn", 2}, {"soft", 3}}, 1)};
    }
    else if (path == "/uds/security")
    {
        int level = 1;
        const std::string level_text = JsonGet(body, "level");
        std::from_chars(level_text.data(), level_text.data() + level_text.size(), level);
        level = std::max(1, level);
        const auto key = ParseHexBytes(JsonGet(body, "key"));
        req = {0x27, static_cast<uint8_t>(key && !key->empty() ? 2 * level : 2 * level - 1)};
        if (key)
        {
            req->insert(req->end(), key->begin(), key->end());
        }
    }
    else if (path == "/uds/dtc")
    {
        const std::string mask_text = JsonGet(body, "status_mask");
        const auto mask = ParseHexBytes(mask_text); // hex, "FF" or "0x2F"
        if (!mask_text.empty() && (!mask || mask->size() != 1))
        {
            bad = "status_mask";
        }
        req = {0x19, 0x02, mask && mask->size() == 1 ? mask->front() : uint8_t{0xFF}};
    }
    else if (path == "/uds/dtc/clear")
    {
        const std::string group_text = JsonGet(body, "group");
        const auto group = ParseHexBytes(group_text);
        if (!group_text.empty() && (!group || group->size() != 3))
        {
            bad = "group"; // never fall back to "all DTCs" on a typo
        }
        req = {0x14, 0xFF, 0xFF, 0xFF};
        if (group && group->size() == 3)
        {
            std::ranges::copy(*group, req->begin() + 1);
        }
    }
    else
    {
        req = ParseHexBytes(JsonGet(body, "data"));
    }
    if (!bad.empty())
    {
        return std::format("{{\"error\":{}}}", JsonString("bad " + bad));
    }
    if (!req || req->empty())
    {
        return "{\"error\":\"need data (hex bytes like \\\"22 F1 90\\\")\"}";
    }
    const UdsResult result = UdsRequest(app.uds_client, send, target, *req, timing);
    if (!result.error.empty())
    {
        status = result.error.starts_with("no response") ? 504 : 409;
        return std::format("{{\"error\":{}}}", JsonString(result.error));
    }
    status = 200;
    std::string extra;
    if (path == "/uds/dtc" && result.response.size() >= 3 && result.response[0] == 0x59)
    {
        // The list as the DTC text files spell the codes (6 hex digits), with the status byte.
        std::string list;
        for (std::size_t i = 3; i + 4 <= result.response.size(); i += 4)
        {
            list += std::format("{}{{\"code\":\"{:02X}{:02X}{:02X}\",\"status\":\"0x{:02X}\"}}", list.empty() ? "" : ",",
                                result.response[i], result.response[i + 1], result.response[i + 2], result.response[i + 3]);
        }
        extra = std::format(",\"dtcs\":[{}]", list);
    }
    return std::format("{{\"request\":{},\"response\":{},\"text\":{}{}}}", JsonString(FormatHexBytes(*req)),
                       JsonString(FormatHexBytes(result.response)), JsonString(UdsDescribe(*req, result.response)), extra);
}

void Serve(std::stop_token stop, RestApi& api, App& app)
{
    while (!stop.stop_requested())
    {
        if (NetWaitReadable(api.fd, 200) <= 0)
        {
            continue;
        }
        const int client = static_cast<int>(accept(api.fd, nullptr, nullptr));
        if (client < 0)
        {
            continue;
        }
        std::string request;
        std::size_t header_end = std::string::npos;
        std::size_t content_length = 0;
        for (char buf[4096]; request.size() < kMaxRequest;)
        {
            if (header_end == std::string::npos)
            {
                header_end = request.find("\r\n\r\n");
                if (header_end != std::string::npos)
                {
                    const std::size_t length_pos = request.find("Content-Length:");
                    if (length_pos != std::string::npos && length_pos < header_end)
                    {
                        content_length = std::strtoul(request.c_str() + length_pos + 15, nullptr, 10);
                    }
                }
            }
            if (header_end != std::string::npos && request.size() >= header_end + 4 + content_length)
            {
                break;
            }
            const auto received = recv(client, buf, sizeof(buf), 0);
            if (received <= 0)
            {
                break;
            }
            request.append(buf, static_cast<std::size_t>(received));
        }
        int status = 400;
        std::string body = "{\"error\":\"bad request\"}";
        if (header_end != std::string::npos)
        {
            const std::string_view line(request.data(), request.find("\r\n"));
            const std::size_t sp1 = line.find(' ');
            const std::size_t sp2 = line.find(' ', sp1 + 1);
            const std::string_view method = line.substr(0, sp1);
            const std::string_view path = sp1 == std::string_view::npos ? "" : line.substr(sp1 + 1, sp2 - sp1 - 1);
            const std::string_view content(request.data() + header_end + 4, std::min(content_length, request.size() - header_end - 4));
            try
            {
                if (method == "POST" && (path == "/uds" || path.starts_with("/uds/")))
                {
                    body = UdsJson(app, path, content, status);
                }
                else if (method == "POST" && path == "/vcan")
                {
                    body = VcanJson(app, content, status);
                }
                else
                {
                    TasksRunOnMainBlocking(app.tasks, app, [&](App& a) { body = RestApiHandle(a, method, path, content, status); });
                }
            }
            catch (const std::future_error&)
            {
                status = 503; // shutting down
                body = "{\"error\":\"shutting down\"}";
            }
        }
        const std::string response = std::format("HTTP/1.0 {} {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                                 status, status == 200 ? "OK" : "Error", body.size(), body);
        for (std::size_t sent = 0; sent < response.size();)
        {
            const auto written = send(client, response.data() + sent, static_cast<int>(response.size() - sent), 0);
            if (written <= 0)
            {
                break;
            }
            sent += static_cast<std::size_t>(written);
        }
        NetClose(client);
    }
    api.done = true;
}

} // namespace

std::string JsonGet(std::string_view body, std::string_view key)
{
    const std::string quoted = std::format("\"{}\"", key);
    std::size_t pos = 0;
    for (;;) // the key, not a string value spelled like it ({"name":"path","path":"x"})
    {
        pos = body.find(quoted, pos);
        if (pos == std::string_view::npos)
        {
            return "";
        }
        pos = body.find_first_not_of(" \t\r\n", pos + quoted.size());
        if (pos != std::string_view::npos && body[pos] == ':')
        {
            break;
        }
    }
    pos = body.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string_view::npos)
    {
        return "";
    }
    if (body[pos] != '"')
    {
        const std::size_t end = body.find_first_of(",}] \t\r\n", pos);
        return std::string(body.substr(pos, end - pos));
    }
    std::string out;
    for (++pos; pos < body.size() && body[pos] != '"'; ++pos)
    {
        if (body[pos] == '\\' && pos + 1 < body.size())
        {
            const char escaped = body[++pos];
            out += escaped == 'n' ? '\n' : escaped == 't' ? '\t' : escaped == 'r' ? '\r' : escaped;
            continue;
        }
        out += body[pos];
    }
    return out;
}

std::string RestApiHandle(App& app, std::string_view method, std::string_view path, std::string_view body, int& status)
{
    status = 200;
    const bool post = method == "POST";
    if (method == "GET" && path == "/status")
    {
        return StatusJson(app);
    }
    if (post && path == "/measurement/start")
    {
        AppMeasurementStart(app);
        if (!app.measuring && !app.measurement_error.empty())
        {
            // Refused (no interface / all down): the API caller gets the reason, not the GUI modal.
            status = 409;
            return std::format("{{\"error\":{}}}", JsonString(std::exchange(app.measurement_error, {})));
        }
        return StatusJson(app);
    }
    if (post && path == "/measurement/stop")
    {
        AppMeasurementStop(app);
        return StatusJson(app);
    }
    if (post && path == "/record")
    {
        app.menu.record_armed = JsonGet(body, "armed") == "true";
        RecorderSetArmed(app.recorder, app.menu.record_armed, app.measuring);
        return StatusJson(app);
    }
    if (post && path == "/trace/clear")
    {
        TraceClear(app.trace);
        return StatusJson(app);
    }
    if (post && path == "/trace/save")
    {
        const std::string file = JsonGet(body, "path");
        if (file.empty())
        {
            status = 400;
            return "{\"error\":\"path missing\"}";
        }
        AppTraceSave(app, file);
        return StatusJson(app);
    }
    if (post && path == "/send")
    {
        const std::string error = SendJson(app, body);
        status = error.empty() ? 200 : 400;
        return error.empty() ? "{\"sent\":true}" : std::format("{{\"error\":{}}}", JsonString(error));
    }
    if (method == "GET" && path == "/setup")
    {
        return SetupJson(app);
    }
    if (method == "GET" && path == "/windows")
    {
        return WindowsJson(app);
    }
    if (post && path == "/focus")
    {
        const WorkspaceTab* tab = WorkspaceCurrent(app.workspace);
        const std::string title = JsonGet(body, "window");
        const std::string name = tab != nullptr ? WorkspaceWindowName(*tab, title.c_str()) : "";
        if (title.empty() || ImGui::GetCurrentContext() == nullptr || ImGui::FindWindowByName(name.c_str()) == nullptr)
        {
            status = 400;
            return "{\"error\":\"no such window (see /windows)\"}";
        }
        ImGui::SetWindowFocus(name.c_str());
        return std::format("{{\"focused\":{}}}", JsonString(title));
    }
    if (method == "GET" && path == "/commands")
    {
        std::string out;
        for (std::size_t i = 0; i < static_cast<std::size_t>(Command::kCount); ++i)
        {
            const Command cmd = static_cast<Command>(i);
            const std::string_view label = CommandLabel(cmd);
            if (RestCommand(label) == cmd) // not "Graph View##widget": the same window as Graph View
            {
                out += std::format("{}{{\"name\":{},\"dialog\":{},\"enabled\":{}}}", out.empty() ? "" : ",",
                                   JsonString(label), label.ends_with("..."), MenuEnabled(app, cmd));
            }
        }
        return std::format("{{\"commands\":[{}]}}", out);
    }
    if (post && path == "/command")
    {
        const std::string label = JsonGet(body, "name");
        const Command cmd = RestCommand(label);
        if (cmd == Command::kCount)
        {
            status = 400;
            return "{\"error\":\"no such command (see /commands)\"}";
        }
        if (!MenuEnabled(app, cmd))
        {
            status = 409;
            return std::format("{{\"error\":{}}}", JsonString(label + " is disabled now (measurement running / not running)"));
        }
        // The menu item's action, pending until the frame's handler takes it (the same frame).
        MenuRun(app, cmd);
        return std::format("{{\"command\":{},\"dialog\":{}}}", JsonString(label), label.ends_with("..."));
    }
    if (post && path == "/interface")
    {
        return InterfaceJson(app, body, status);
    }
    if (post && path == "/database")
    {
        return DatabaseJson(app, body, status);
    }
    if (post && path == "/graph")
    {
        return GraphJson(app, body, status);
    }
    if (post && path == "/value_search")
    {
        return ValueSearchJson(app, body, status);
    }
    if (post && path == "/script")
    {
        const std::string code = JsonGet(body, "code");
        if (code.empty())
        {
            status = 400;
            return "{\"error\":\"code missing\"}";
        }
        const bool started = PythonRun(app, app.python, code, "<rest>");
        status = started ? 200 : 409;
        return started ? "{\"started\":true}" : "{\"error\":\"a script is running\"}";
    }
    for (const auto routes : {RestSetupRoutes, RestReplayRoutes, RestControlRoutes})
    {
        if (std::optional<std::string> response = routes(app, method, path, body, status))
        {
            return *response;
        }
    }
    status = 404;
    return "{\"error\":\"no such route\"}";
}

bool RestApiStart(RestApi& api, App& app, uint16_t port)
{
    api.fd = NetSocket(AF_INET, SOCK_STREAM, 0);
#ifndef _WIN32 // Winsock's SO_REUSEADDR lets a second process bind the same port; a closed port is free at once there
    const int reuse_addr = 1;
    NetSetsockopt(api.fd, SOL_SOCKET, SO_REUSEADDR, &reuse_addr, sizeof(reuse_addr));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (api.fd < 0 || bind(api.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(api.fd, 8) != 0
        || getsockname(api.fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
    {
        LogError(std::format("REST API: cannot listen on 127.0.0.1:{}: {}", port, NetErrorText()));
        return false;
    }
    api.port = ntohs(addr.sin_port);
    LogInfo(std::format("REST API listening on http://127.0.0.1:{}", api.port));
    api.thread = std::jthread(Serve, std::ref(api), std::ref(app));
    return true;
}

void RestApiStop(RestApi& api, App& app)
{
    if (!api.thread.joinable())
    {
        return;
    }
    api.thread.request_stop();
    while (!api.done)
    {
        TasksDrain(app.tasks, app); // a request waiting for the main thread
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    api.thread.join();
    NetClose(api.fd);
    api.fd = -1;
}
