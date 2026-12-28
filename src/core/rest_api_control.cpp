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
#include <charconv>
#include <filesystem>
#include <format>
#include <future>

#include "app.h"
#include "core/charconv.h"
#include "core/rest_api.h"
#include "core/text.h"
#include "core/trace_file_format.h"
#include "ui/graph.h"
#include <imgui.h>

namespace
{

std::string Error(int& status, int code, std::string_view text)
{
    status = code;
    return std::format("{{\"error\":{}}}", JsonString(text));
}

std::optional<int> JsonInt(std::string_view body, std::string_view key)
{
    const std::string text = JsonGet(body, key);
    int out = 0;
    if (text.empty() || std::from_chars(text.data(), text.data() + text.size(), out).ec != std::errc{})
    {
        return std::nullopt;
    }
    return out;
}

// "tab" by title, else the current tab.
WorkspaceTab* FindTab(App& app, std::string_view body)
{
    const std::string title = JsonGet(body, "tab");
    if (title.empty())
    {
        return WorkspaceCurrent(app.workspace);
    }
    const auto it = std::ranges::find(app.workspace.tabs, title, &WorkspaceTab::title);
    return it == app.workspace.tabs.end() ? nullptr : &*it;
}

// "Message.Signal", or "Signal" when only one message has it (as /graph does).
std::optional<SignalEntry> FindSignal(const Setup& setup, std::string_view name)
{
    SignalSearch search;
    SignalSearchUpdate(search, setup, "");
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
                return std::nullopt; // ambiguous
            }
            found = entry;
        }
    }
    return found;
}

std::string HexBytes(const BusMessage& message)
{
    std::string out;
    for (int i = 0; i < message.len; ++i)
    {
        out += std::format("{}{:02X}", i == 0 ? "" : " ", message.data[static_cast<std::size_t>(i)]);
    }
    return out;
}

// ---- Generator: GET /generator, POST /generator/add|remove|enable|signal ----

std::string GeneratorJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    WorkspaceTab* tab = FindTab(app, body);
    if (tab == nullptr)
    {
        return Error(status, 400, "no such tab");
    }
    TxGenerator& gen = app.tx_generators[tab->uid];
    TxGeneratorStart(gen, app.ifaces);
    std::scoped_lock lock(gen.mutex);
    if (sub == "add")
    {
        TxCyclic row{.interval_ms = std::clamp(JsonInt(body, "interval_ms").value_or(100), 1, 60000)};
        const std::string iface_name = JsonGet(body, "iface");
        const auto iface = std::ranges::find(app.ifaces, iface_name, [](const Iface& i) { return i.info.name; });
        if (!iface_name.empty() && iface == app.ifaces.end())
        {
            return Error(status, 400, "no such interface");
        }
        row.msg.iface = iface != app.ifaces.end() ? iface->index : gen.iface;
        if (const std::string name = JsonGet(body, "message"); !name.empty())
        {
            for (const SetupNetwork& network : app.setup.networks)
            {
                for (const auto& db : network.can_dbs)
                {
                    for (const auto& [raw_id, message] : db->messages)
                    {
                        if (row.db == nullptr && message.name == name)
                        {
                            row.db = &message;
                        }
                    }
                }
            }
            if (row.db == nullptr)
            {
                return Error(status, 400, std::format("no DBC message \"{}\" (load a DBC first?)", name));
            }
            row.name = row.db->name;
            row.msg.id = row.db->raw_id & kCanIdMaskExtended;
            row.msg.flags = (row.db->raw_id & 0x80000000u) != 0 ? bus_flag::kExtended : 0;
            SetLength(row.msg, row.db->dlc);
            TxApplyJ1939Sa(gen, row.msg);
        }
        else
        {
            const std::string id = JsonGet(body, "id");
            const bool hex = id.starts_with("0x") || id.starts_with("0X");
            if (id.empty() || std::from_chars(id.data() + (hex ? 2 : 0), id.data() + id.size(), row.msg.id, hex ? 16 : 10).ec != std::errc{}
                || row.msg.id > kCanIdMaskExtended)
            {
                return Error(status, 400, "message (DBC name) or id missing");
            }
            row.name = "Manual";
            row.msg.flags = row.msg.id > kCanIdMaskStandard || JsonGet(body, "extended") == "true" ? bus_flag::kExtended : 0;
            SetLength(row.msg, kBusDlcLengths[BusLengthToDlc(std::clamp(JsonInt(body, "dlc").value_or(8), 0, kBusMaxDataBytes))]);
        }
        if (row.msg.len > 8)
        {
            row.msg.flags |= bus_flag::kFd;
        }
        gen.rows.push_back(row);
        gen.rx_dirty = true;
        gen.changed = true;
        return std::format("{{\"index\":{}}}", gen.rows.size() - 1);
    }
    if (sub.empty())
    {
        std::string rows;
        for (std::size_t i = 0; i < gen.rows.size(); ++i)
        {
            const TxCyclic& tx_cyclic = gen.rows[i];
            rows += std::format("{}{{\"index\":{},\"name\":{},\"id\":{},\"iface\":{},\"interval_ms\":{},\"enabled\":{},\"data\":{}}}",
                                rows.empty() ? "" : ",", i, JsonString(tx_cyclic.name), tx_cyclic.msg.id,
                                JsonString(tx_cyclic.msg.iface < app.ifaces.size() ? app.ifaces[tx_cyclic.msg.iface].info.name : ""),
                                tx_cyclic.interval_ms, tx_cyclic.enabled, JsonString(HexBytes(tx_cyclic.msg)));
        }
        return std::format("{{\"tab\":{},\"rows\":[{}]}}", JsonString(tab->title), rows);
    }
    // The other routes act on one row: "index", or for /signal the first row of the signal's message.
    std::optional<int> index = JsonInt(body, "index");
    std::optional<SignalEntry> sig;
    if (sub == "signal")
    {
        const std::string name = JsonGet(body, "signal");
        sig = FindSignal(app.setup, name);
        if (!sig || sig->can_sig == nullptr)
        {
            return Error(status, 400, std::format("unknown or ambiguous CAN signal \"{}\" (\"Message.Signal\")", name));
        }
        if (!index)
        {
            const auto it = std::ranges::find(gen.rows, sig->can_msg, &TxCyclic::db);
            index = it == gen.rows.end() ? std::nullopt : std::optional<int>(static_cast<int>(it - gen.rows.begin()));
        }
    }
    if (!index || *index < 0 || *index >= static_cast<int>(gen.rows.size()))
    {
        return Error(status, 400, "no such row (index, see GET /generator)");
    }
    TxCyclic& row = gen.rows[static_cast<std::size_t>(*index)];
    if (sub == "remove")
    {
        gen.rows.erase(gen.rows.begin() + *index);
        gen.current = -1;
        gen.edit_row = -1;
        gen.rx_dirty = true;
    }
    else if (sub == "enable")
    {
        const bool on = JsonGet(body, "enabled") != "false";
        if (const auto ms = JsonInt(body, "interval_ms"))
        {
            row.interval_ms = std::clamp(*ms, 1, 60000);
        }
        // As the row's ▶: cyclic sending needs a measurement and a timed trigger.
        if (on && (!app.measuring || row.trigger == TxTrigger::kManual))
        {
            return Error(status, 409, app.measuring ? "a Manual row only sends with its Send button" : "start the measurement first");
        }
        if (on && !row.enabled)
        {
            row.next_due = {};
            row.pending = false;
        }
        row.enabled = on;
    }
    else if (sub == "signal")
    {
        const std::string text = JsonGet(body, "value");
        double value = 0.0;
        if (row.db != sig->can_msg || text.empty() || FloatFromChars(text.data(), text.data() + text.size(), value).ec != std::errc{})
        {
            return Error(status, 400, row.db != sig->can_msg ? "the row is not that signal's message" : "value missing");
        }
        TxSignalSet(*sig->can_sig, row.msg, value);
    }
    else
    {
        return Error(status, 404, "no such route");
    }
    gen.changed = true;
    gen.wake.notify_all();
    return std::format("{{\"index\":{},\"rows\":{}}}", *index, gen.rows.size());
}

// ---- Macros ----

std::string MacrosJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    if (sub.empty())
    {
        std::string out;
        for (const Macro& macro : app.macros.items)
        {
            out += std::format("{}{{\"name\":{},\"steps\":{},\"running\":{}}}", out.empty() ? "" : ",", JsonString(macro.name),
                               macro.steps.size(), macro.running->load());
        }
        return std::format("{{\"macros\":[{}]}}", out);
    }
    const std::string name = JsonGet(body, "name");
    const auto found = std::ranges::find(app.macros.items, name, &Macro::name);
    if (found == app.macros.items.end())
    {
        return Error(status, 400, "no such macro (see GET /macros)");
    }
    if (sub == "run")
    {
        return MacroStart(app, *found) ? "{\"running\":true}" : Error(status, 409, "the macro is running");
    }
    if (sub == "stop")
    {
        MacroStop(*found);
        return "{\"running\":false}";
    }
    return Error(status, 404, "no such route");
}

// ---- Python script ----

std::string ScriptJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    PyState& py = app.python;
    if (sub == "stop")
    {
        PythonStop(py);
        return "{\"stopping\":true}";
    }
    if (sub == "output")
    {
        std::string text;
        uint64_t total = 0;
        {
            std::scoped_lock lock(py.mutex);
            for (const PyConsoleRun& py_console_run : py.console)
            {
                text += py_console_run.text;
            }
            total = py.console_total;
        }
        return std::format("{{\"running\":{},\"autorun\":{},\"file\":{},\"appends\":{},\"output\":{}}}", py.running.load(),
                           app.script.autorun, JsonString(app.script.file_path), total, JsonString(text));
    }
    if (sub == "file")
    {
        const std::string path = JsonGet(body, "path");
        if (path.empty() || !std::filesystem::is_regular_file(path))
        {
            return Error(status, 400, "path: no such file");
        }
        if (py.running)
        {
            return Error(status, 409, "a script is running");
        }
        if (!ScriptWindowLoadFile(app.script, path))
        {
            return Error(status, 400, "cannot read the file");
        }
        if (const std::string autorun = JsonGet(body, "autorun"); !autorun.empty())
        {
            app.script.autorun = autorun == "true";
        }
        if (JsonGet(body, "run") == "false")
        {
            return "{\"loaded\":true,\"running\":false}";
        }
        ScriptWindowRun(app, app.script);
        return py.running ? "{\"loaded\":true,\"running\":true}" : Error(status, 409, "the script did not start (see GET /script/output)");
    }
    return Error(status, 404, "no such route");
}

// ---- Workspace and tabs ----

std::string TabsJson(const App& app)
{
    std::string out;
    for (const WorkspaceTab& tab : app.workspace.tabs)
    {
        out += (out.empty() ? "" : ",") + JsonString(tab.title);
    }
    return std::format("{{\"tabs\":[{}],\"current\":{},\"workspace\":{}}}", out, app.workspace.current,
                       JsonString(app.settings.workspace_path));
}

std::string WorkspaceJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    const std::string path = JsonGet(body, "path");
    if (sub == "open")
    {
        if (path.empty() || !std::filesystem::is_regular_file(path))
        {
            return Error(status, 400, "path: no such file");
        }
        // Replaces the dock layout, so it loads before the next frame (AppBeforeFrame), not here.
        app.settings.pending_open = path;
        return std::format("{{\"opening\":{}}}", JsonString(path));
    }
    if (sub == "save")
    {
        const std::string file = path.empty() ? app.settings.workspace_path : path;
        if (file.empty())
        {
            return Error(status, 400, "path missing (never saved)");
        }
        return WorkspaceSave(app, file) ? std::format("{{\"saved\":{}}}", JsonString(file))
                                         : Error(status, 500, "cannot write " + file);
    }
    return Error(status, 404, "no such route");
}

std::string TabJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    WorkspaceTabs& ws = app.workspace;
    if (sub == "new")
    {
        const std::string title = JsonGet(body, "title");
        WorkspaceAddTab(ws, title.empty() ? WorkspaceUniqueTitle(ws) : title);
        return TabsJson(app);
    }
    if (!sub.empty())
    {
        // "title" or "index" names the tab.
        const std::string title = JsonGet(body, "title");
        const std::optional<int> index = JsonInt(body, "index");
        int i = index.value_or(-1);
        if (!title.empty())
        {
            const auto it = std::ranges::find(ws.tabs, title, &WorkspaceTab::title);
            i = it == ws.tabs.end() ? -1 : static_cast<int>(it - ws.tabs.begin());
        }
        if (i < 0 || i >= static_cast<int>(ws.tabs.size()))
        {
            return Error(status, 400, "no such tab (title or index, see GET /tab)");
        }
        WorkspaceTab& tab = ws.tabs[static_cast<std::size_t>(i)];
        if (sub == "switch")
        {
            ws.current = i;
            ws.select_current = true;
        }
        else if (sub == "rename")
        {
            const std::string name = JsonGet(body, "name");
            if (name.empty())
            {
                return Error(status, 400, "name missing");
            }
            tab.title = name;
        }
        else if (sub == "close")
        {
            if (ws.tabs.size() < 2)
            {
                return Error(status, 409, "the last tab cannot be closed");
            }
            WorkspaceCloseTab(app, tab.uid);
        }
        else
        {
            return Error(status, 404, "no such route");
        }
    }
    return TabsJson(app);
}

// ---- Graph export: {"graph":"Graph 2","path":"x.csv|x.png"} ----

// The graph window named by body's "graph" ("Graph", "Graph 2", ...; missing: "Graph") in body's tab.
GraphState* FindGraph(App& app, std::string_view body)
{
    WorkspaceTab* tab = FindTab(app, body);
    if (tab == nullptr)
    {
        return nullptr;
    }
    const std::string name = JsonGet(body, "graph");
    const auto found = std::ranges::find_if(tab->graphs, [&](const GraphState& graph)
    {
        return (graph.id == 0 ? std::string("Graph") : std::format("Graph {}", graph.id)) == (name.empty() ? "Graph" : name);
    });
    return found == tab->graphs.end() ? nullptr : &*found;
}

std::string GraphExportJson(App& app, std::string_view body, int& status)
{
    GraphState* graph = FindGraph(app, body);
    const std::string path = JsonGet(body, "path");
    if (graph == nullptr)
    {
        return Error(status, 400, "no such tab or graph (\"Graph\", \"Graph 2\", ...)");
    }
    if (path.empty())
    {
        return Error(status, 400, "path missing (.csv or .png)");
    }
    if (Iequals(std::filesystem::path(path).extension().string(), ".png"))
    {
        // Drawn off screen at the end of the graph window, rendered by main.cpp after the frame.
        graph->png_path = graph->png_last = path;
        return std::format("{{\"png\":{},\"pending\":true}}", JsonString(path));
    }
    GraphExportCsv(*graph, path);
    return std::filesystem::exists(path) ? std::format("{{\"csv\":{}}}", JsonString(path)) : Error(status, 500, "cannot write " + path);
}

// /graph/remove {"graph":"Graph 2","signals":"Msg.A, B"}: drop those signals ("Message.Signal", or a
// bare name: every signal of that name). /graph/close {"graph":"Graph 2"}: close the window, as its
// x does; the docked "Graph" has none (409).
std::string GraphEditJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    GraphState* graph = FindGraph(app, body);
    if (graph == nullptr)
    {
        return Error(status, 400, "no such tab or graph (\"Graph\", \"Graph 2\", ...)");
    }
    if (sub == "/close")
    {
        if (graph->id == 0)
        {
            return Error(status, 409, "the docked \"Graph\" cannot be closed; remove its signals instead");
        }
        graph->open = false; // erased after the next frame's draw, like the window's x
        return "{\"closed\":true}";
    }
    const std::string list = JsonGet(body, "signals");
    std::string removed;
    for (std::string_view rest = list; !rest.empty();)
    {
        const std::size_t comma = rest.find(',');
        const std::string_view name = Trim(rest.substr(0, comma));
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        for (std::size_t i = graph->signals.size(); i-- > 0;)
        {
            const std::string label = GraphSignalLabel(graph->signals[i]);
            if (!name.empty() && (label == name || graph->signals[i].name == name))
            {
                removed += (removed.empty() ? "" : ",") + JsonString(label);
                GraphRemoveSignal(*graph, i);
            }
        }
    }
    if (removed.empty())
    {
        return Error(status, 400, "no such signal in the graph (\"Message.Signal, ...\")");
    }
    return std::format("{{\"removed\":[{}]}}", removed);
}

// ---- Convert ----

std::string ConvertJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    ConvertState& s = app.convert;
    const bool busy = s.worker.joinable() && s.log_result.valid();
    if (busy && s.log_result.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        s.log_status = s.log_result.get(); // as the Convert window does, when it is closed
        s.worker = {};
    }
    const std::string in = JsonGet(body, "in");
    const std::string out = JsonGet(body, "out");
    if (sub == "database" || sub == "log")
    {
        if (in.empty() || out.empty())
        {
            return Error(status, 400, "in and out missing");
        }
    }
    if (sub == "database")
    {
        const std::string result = ConvertDatabase(in, out);
        return result.starts_with("Error") ? Error(status, 400, result) : std::format("{{\"status\":{}}}", JsonString(result));
    }
    if (sub == "log")
    {
        if (s.worker.joinable())
        {
            return Error(status, 409, "a conversion is running");
        }
        const auto format = TraceFormatFromPath(out);
        const auto it = format ? std::ranges::find(kTraceFileFormats, *format) : kTraceFileFormats.end();
        if (it == kTraceFileFormats.end())
        {
            return Error(status, 400, "unknown output format (by out's extension: .asc, .blf, .log, .mf4, .pcapng, .trc, ...)");
        }
        // Blocking: on the worker thread, as the Convert window's button.
        s.log_in = in;
        s.log_out = out;
        s.log_format = static_cast<int>(it - kTraceFileFormats.begin());
        s.log_status.clear();
        std::promise<std::string> done;
        s.log_result = done.get_future();
        s.worker = std::jthread([&s, in, out, format_index = s.log_format, done = std::move(done)](const std::stop_token& stop) mutable
        {
            done.set_value(ConvertLog(in, out, format_index, s, stop));
        });
        return "{\"started\":true}";
    }
    if (sub == "status")
    {
        return std::format("{{\"busy\":{},\"read_frames\":{},\"written\":{},\"total\":{},\"status\":{},\"database\":{}}}",
                           s.worker.joinable(), s.read_frames.load(), s.written.load(), s.total.load(),
                           JsonString(s.log_status), JsonString(s.db_status));
    }
    if (sub == "cancel")
    {
        s.worker.request_stop();
        return "{\"cancelling\":true}";
    }
    return Error(status, 404, "no such route");
}

// ---- Watch: GET /watch, POST /watch/add {"signals":"A, B"}, /watch/reset ----

std::string WatchJson(App& app, std::string_view sub, std::string_view body, int& status)
{
    WorkspaceTab* tab = FindTab(app, body);
    if (tab == nullptr)
    {
        return Error(status, 400, "no such tab");
    }
    WatchWindow& watch_window = app.watch_windows[tab->uid];
    if (sub == "add")
    {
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
            const auto entry = FindSignal(app.setup, name);
            if (!entry || entry->can_sig == nullptr)
            {
                return Error(status, 400, std::format("unknown or ambiguous CAN signal \"{}\" (\"Message.Signal\")", name));
            }
            WatchAdd(watch_window, app.setup, *entry);
        }
        watch_window.open = true;
    }
    else if (sub == "reset")
    {
        WatchReset(watch_window);
    }
    else if (!sub.empty())
    {
        return Error(status, 404, "no such route");
    }
    std::string out;
    for (const WatchItem& watch_item : watch_window.items)
    {
        out += std::format("{}{{\"signal\":{},\"has_value\":{},\"value\":{},\"min\":{},\"max\":{},\"count\":{}}}",
                           out.empty() ? "" : ",", JsonString(watch_item.msg != nullptr ? watch_item.msg->name + "." + watch_item.signal : watch_item.signal),
                           watch_item.has_value, watch_item.value, watch_item.min, watch_item.max, watch_item.count);
    }
    return std::format("{{\"items\":[{}]}}", out);
}

// ---- Settings: theme and font scale ----

std::string SettingsJson(App& app, std::string_view method, std::string_view body, int& status)
{
    constexpr std::array<std::string_view, 3> kThemes{"system", "light", "dark"};
    if (method == "POST")
    {
        const std::string theme = JsonGet(body, "theme");
        const auto found = std::ranges::find(kThemes, theme);
        if (!theme.empty() && found == kThemes.end())
        {
            return Error(status, 400, "theme: system, light or dark");
        }
        const std::optional<int> scale = JsonInt(body, "font_scale");
        if (!JsonGet(body, "font_scale").empty() && (!scale || *scale < 100 || *scale > 175))
        {
            return Error(status, 400, "font_scale: 100..175 (percent)");
        }
        if (found != kThemes.end())
        {
            app.settings.theme = static_cast<ThemeMode>(found - kThemes.begin());
        }
        app.settings.font_scale_pct = scale.value_or(app.settings.font_scale_pct);
        if (ImGui::GetCurrentContext() != nullptr)
        {
            SettingsApplyTheme(app);
        }
        SettingsSave(app);
    }
    return std::format("{{\"theme\":{},\"font_scale\":{}}}", JsonString(kThemes[static_cast<std::size_t>(app.settings.theme)]),
                       app.settings.font_scale_pct);
}

// "/a/b" under prefix "/a": "b"; "/a": ""; anything else: nullopt.
std::optional<std::string_view> Under(std::string_view path, std::string_view prefix)
{
    if (path == prefix)
    {
        return std::string_view{};
    }
    if (path.starts_with(prefix) && path.size() > prefix.size() + 1 && path[prefix.size()] == '/')
    {
        return path.substr(prefix.size() + 1);
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> RestControlRoutes(App& app, std::string_view method, std::string_view path,
                                               std::string_view body, int& status)
{
    const bool get = method == "GET";
    const bool post = method == "POST";
    // GET for the bare listing, POST for every action below it.
    const auto route = [&](std::string_view prefix) -> std::optional<std::string_view>
    {
        const auto sub = Under(path, prefix);
        return sub && (sub->empty() ? get : post) ? sub : std::nullopt;
    };
    if (const auto sub = route("/generator"))
    {
        return GeneratorJson(app, *sub, body, status);
    }
    if (const auto sub = route("/macros"))
    {
        return MacrosJson(app, *sub, body, status);
    }
    if (post && (path == "/script/stop" || path == "/script/file"))
    {
        return ScriptJson(app, path.substr(8), body, status);
    }
    if (get && path == "/script/output")
    {
        return ScriptJson(app, "output", body, status);
    }
    if (post && (path == "/workspace/open" || path == "/workspace/save"))
    {
        return WorkspaceJson(app, path.substr(11), body, status);
    }
    if (const auto sub = route("/tab"))
    {
        return TabJson(app, *sub, body, status);
    }
    if (post && path == "/graph/export")
    {
        return GraphExportJson(app, body, status);
    }
    if (post && (path == "/graph/remove" || path == "/graph/close"))
    {
        return GraphEditJson(app, path.substr(6), body, status);
    }
    if ((post && (path == "/convert/database" || path == "/convert/log" || path == "/convert/cancel"))
        || (get && path == "/convert/status"))
    {
        return ConvertJson(app, path.substr(9), body, status);
    }
    if (const auto sub = route("/watch"))
    {
        return WatchJson(app, *sub, body, status);
    }
    if ((get || post) && path == "/settings")
    {
        return SettingsJson(app, method, body, status);
    }
    return std::nullopt;
}
