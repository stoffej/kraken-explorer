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

// REST routes of the Replay view, the Trace window (filter, view, goto, frames) and Value Search
// (hits, raw search). Everything acts on the current workspace tab.

#include "core/rest_api_routes.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <ranges>

#include <imgui.h>

#include "app.h"
#include "core/charconv.h"
#include "core/rest_api.h"
#include "core/text.h"
#include "db/model/can_db.h"
#include "ui/replay.h"
#include "ui/trace_window.h"
#include "ui/value_search.h"
#include "ui/workspace_tabs.h"

namespace
{

std::string Error(int& status, int code, std::string_view text)
{
    status = code;
    return std::format("{{\"error\":{}}}", JsonString(text));
}

// "a=1&b=x" -> {"a":"1","b":"x"} for json_get. ponytail: no %XX decoding; numbers and names only.
std::string QueryJson(std::string_view query)
{
    std::string out;
    for (const auto part : std::views::split(query, '&'))
    {
        const std::string_view key_value(part.begin(), part.end());
        const std::size_t equals_at = key_value.find('=');
        out += std::format("{}{}:{}", out.empty() ? "{" : ",", JsonString(key_value.substr(0, equals_at)),
                           JsonString(equals_at == std::string_view::npos ? "" : key_value.substr(equals_at + 1)));
    }
    return out.empty() ? "{}" : out + "}";
}

std::optional<uint64_t> Number(std::string_view text)
{
    uint64_t value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && end == text.data() + text.size() ? std::optional(value) : std::nullopt;
}

// "0x123" or "123" (hex, as the Trace window shows ids).
std::optional<uint32_t> HexId(std::string_view text)
{
    text = Trim(text);
    if (text.starts_with("0x") || text.starts_with("0X"))
    {
        text.remove_prefix(2);
    }
    uint32_t id = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), id, 16);
    return ec == std::errc{} && end == text.data() + text.size() && !text.empty() ? std::optional(id) : std::nullopt;
}

const Iface* IfaceByName(const App& app, std::string_view name)
{
    const auto it = std::ranges::find(app.ifaces, name, [](const Iface& iface) { return std::string_view(iface.info.name); });
    return it == app.ifaces.end() ? nullptr : &*it;
}

std::string_view IfaceLabel(const App& app, int index)
{
    return index >= 0 && static_cast<std::size_t>(index) < app.ifaces.size() ? std::string_view(app.ifaces[static_cast<std::size_t>(index)].info.name)
                                                                               : std::string_view{};
}

void Focus(const WorkspaceTab& tab, const char* title)
{
    if (ImGui::GetCurrentContext() != nullptr)
    {
        ImGui::SetWindowFocus(WorkspaceWindowName(tab, title).c_str());
    }
}

std::string JsonNumber(double value)
{
    return std::isfinite(value) ? std::format("{}", value) : "null";
}

// --- Replay --------------------------------------------------------------------------------

std::string ReplayJson(App& app, Replay& replay)
{
    ReplayLoadPoll(app, replay); // the window does it every frame; a closed window does not draw
    const std::span<const FrameCacheRec> all = ReplayFrames(replay.data);
    std::string channels;
    for (std::size_t ch = 0; ch < replay.data.channels.size(); ++ch)
    {
        const int target = ch < replay.mapping.size() ? replay.mapping[ch] : kReplayTraceOnly;
        const bool enabled = std::ranges::any_of(replay.data.rows, [&](const ReplayIdRow& row) { return row.channel == ch && (row.rx_on || row.tx_on); });
        channels += std::format("{}{{\"channel\":{},\"name\":{},\"iface\":{},\"enabled\":{}}}", channels.empty() ? "" : ",", ch,
                                JsonString(replay.data.channels[ch]), JsonString(IfaceLabel(app, target)), enabled);
    }
    const bool running = replay.running;
    const double duration = all.empty() ? 0.0 : static_cast<double>(all.back().ts_ns - all.front().ts_ns) / 1e9;
    return std::format("{{\"open\":{},\"path\":{},\"info\":{},\"loading\":{},\"load_fraction\":{},\"load_frames\":{},"
                       "\"frames\":{},\"duration\":{},\"channels\":[{}],\"running\":{},\"paused\":{},\"position\":{},"
                       "\"play_frames\":{},\"speed\":{},\"fast\":{},\"loop\":{},\"autoplay\":{},\"from\":{},\"to\":{},"
                       "\"break_at\":{}}}",
                       replay.open, JsonString(replay.data.path), JsonString(replay.data.info), replay.loader.joinable(),
                       JsonNumber(replay.load_fraction.load()), replay.load_frames.load(), all.size(), JsonNumber(duration), channels,
                       running, running && replay.hold == kReplayPaused, replay.position.load(),
                       running || replay.position > 0 ? replay.play_frames.size() : ReplayRange(all, replay.range_from, replay.range_to).size(),
                       JsonNumber(replay.speed), replay.fast, replay.loop, replay.autoplay, JsonString(replay.range_from), JsonString(replay.range_to),
                       JsonString(replay.break_at));
}

// POST /replay/config: any of speed, fast, loop, autoplay, from, to, break_at.
std::string ReplayConfig(App& app, Replay& replay, std::string_view body, int& status)
{
    const std::string speed = JsonGet(body, "speed");
    const std::string from = JsonGet(body, "from");
    const std::string to = JsonGet(body, "to");
    float new_speed = replay.speed;
    if (!speed.empty() && (FloatFromChars(speed.data(), speed.data() + speed.size(), new_speed).ptr != speed.data() + speed.size()
                           || !(new_speed >= 0.1f && new_speed <= 10.0f)))
    {
        return Error(status, 400, "speed: 0.1 .. 10");
    }
    for (const std::string* range_text : {&from, &to})
    {
        if (!range_text->empty() && !ParseDuration(*range_text))
        {
            return Error(status, 400, "from / to: time since the first frame, \"90\", \"1:30\", \"2d 1:02:03\"");
        }
    }
    const auto has = [&](std::string_view key) { return body.find(std::format("\"{}\"", key)) != std::string_view::npos; };
    if (replay.running && std::ranges::any_of(std::initializer_list<std::string_view>{"speed", "fast", "loop", "from", "to", "break_at"}, has))
    {
        return Error(status, 409, "stop the replay first (fixed while playing; only autoplay changes)");
    }
    replay.speed = new_speed;
    const auto flag = [&](const char* key, bool& out)
    {
        const std::string value = JsonGet(body, key);
        out = value.empty() ? out : value == "true";
    };
    flag("fast", replay.fast);
    flag("loop", replay.loop);
    flag("autoplay", replay.autoplay);
    if (has("from"))
    {
        replay.range_from = from;
    }
    if (has("to"))
    {
        replay.range_to = to;
    }
    if (has("break_at"))
    {
        replay.break_at = JsonGet(body, "break_at");
    }
    return ReplayJson(app, replay);
}

// POST /replay/channel {"channel":"vcan0" or 0, "iface":"vcan1" ("" = trace only), "enabled":true}
std::string ReplayChannel(App& app, Replay& replay, std::string_view body, int& status)
{
    ReplayLoadPoll(app, replay);
    if (replay.running)
    {
        return Error(status, 409, "stop the replay first (fixed while playing)");
    }
    const std::string name = JsonGet(body, "channel");
    auto it = std::ranges::find(replay.data.channels, name);
    std::size_t ch = static_cast<std::size_t>(it - replay.data.channels.begin());
    if (it == replay.data.channels.end())
    {
        const auto channel_number = Number(name);
        if (!channel_number || *channel_number >= replay.data.channels.size())
        {
            return Error(status, 400, "no such channel (see GET /replay)");
        }
        ch = *channel_number;
    }
    if (ch >= replay.mapping.size())
    {
        return Error(status, 409, "the file is still loading");
    }
    if (body.find("\"iface\"") != std::string_view::npos)
    {
        const std::string target = JsonGet(body, "iface");
        if (target.empty())
        {
            replay.mapping[ch] = kReplayTraceOnly;
        }
        else
        {
            const Iface* iface = IfaceByName(app, target);
            if (iface == nullptr || iface->info.bus_type == BusType::kLin)
            {
                return Error(status, 400, "iface: a CAN interface (see /status), or \"\" for trace only");
            }
            if (ch < replay.data.channel_lin.size() && replay.data.channel_lin[ch] != 0)
            {
                return Error(status, 400, "LIN frames can only be replayed to the trace");
            }
            replay.mapping[ch] = iface->index;
        }
    }
    if (const std::string enabled = JsonGet(body, "enabled"); !enabled.empty())
    {
        for (ReplayIdRow& row : replay.data.rows)
        {
            if (row.channel == ch)
            {
                row.rx_on = enabled == "true" && row.has_rx;
                row.tx_on = enabled == "true" && row.has_tx;
            }
        }
    }
    return ReplayJson(app, replay);
}

std::optional<std::string> ReplayRoutes(App& app, WorkspaceTab& tab, std::string_view method, std::string_view path,
                                         std::string_view body, int& status)
{
    Replay& replay = app.replays[tab.uid];
    if (method == "GET" && path == "/replay")
    {
        return ReplayJson(app, replay);
    }
    if (method != "POST")
    {
        return std::nullopt;
    }
    if (path == "/replay/load")
    {
        const std::string file = JsonGet(body, "path");
        std::error_code ec;
        if (file.empty() || !std::filesystem::is_regular_file(file, ec))
        {
            return Error(status, 400, "path: an existing trace file (.asc, .blf, .candump, .log, .mf4, .pcap, .pcapng, .trc)");
        }
        replay.open = true; // docks next to the Log on its first draw (DrawReplay)
        ReplayLoad(app, replay, std::filesystem::absolute(file, ec).string());
        Focus(tab, "Replay");
        return ReplayJson(app, replay);
    }
    if (path == "/replay/open" || path == "/replay/close")
    {
        replay.open = path == "/replay/open";
        if (replay.open)
        {
            Focus(tab, "Replay");
        }
        return ReplayJson(app, replay);
    }
    if (path == "/replay/config")
    {
        return ReplayConfig(app, replay, body, status);
    }
    if (path == "/replay/channel")
    {
        return ReplayChannel(app, replay, body, status);
    }
    ReplayLoadPoll(app, replay);
    const bool paused = replay.running && replay.hold == kReplayPaused;
    if (path == "/replay/play" || path == "/replay/step")
    {
        if (path == "/replay/step" && paused)
        {
            ReplaySingleStep(replay);
            return ReplayJson(app, replay);
        }
        if (replay.running)
        {
            return Error(status, 409, path == "/replay/play" ? "already playing (stop first)" : "pause first");
        }
        if (ReplayFrames(replay.data).empty())
        {
            return Error(status, 409, replay.loader.joinable() ? "the file is still loading" : "no trace file loaded (POST /replay/load)");
        }
        replay.open = true; // closing the window stops the player (DrawReplay)
        ReplayStart(replay, app.ifaces, app.tasks, path == "/replay/step" ? kReplayStepping : kReplayPlaying);
        return ReplayJson(app, replay);
    }
    if (path == "/replay/pause" || path == "/replay/resume")
    {
        if (!replay.running)
        {
            return Error(status, 409, "not playing");
        }
        path == "/replay/pause" ? ReplayPause(replay) : ReplayResume(replay);
        return ReplayJson(app, replay);
    }
    if (path == "/replay/stop")
    {
        ReplayStop(replay);
        return ReplayJson(app, replay);
    }
    return std::nullopt;
}

// --- Trace window --------------------------------------------------------------------------

constexpr std::string_view kTabNames[] = {"monitor", "uds", "j1939", "n2k"};

std::string TraceFilterJson(const App& app, const TraceWindowState& trace_window)
{
    std::string ids;
    for (const uint32_t id : trace_window.filter.hidden_ids)
    {
        ids += std::format("{}\"0x{:X}\"", ids.empty() ? "" : ",", id);
    }
    std::string ifaces;
    for (const uint16_t i : trace_window.filter.hidden_ifaces)
    {
        ifaces += std::format("{}{}", ifaces.empty() ? "" : ",", JsonString(IfaceLabel(app, i)));
    }
    return std::format("{{\"text\":{},\"rx\":{},\"tx\":{},\"hidden_ids\":[{}],\"hidden_ifaces\":[{}],\"tab\":\"{}\",\"view\":\"{}\"}}",
                       JsonString(trace_window.filter_edit), trace_window.filter.show_rx, trace_window.filter.show_tx, ids, ifaces,
                       kTabNames[static_cast<int>(trace_window.tab)],
                       trace_window.modes[static_cast<int>(trace_window.tab)] == TraceViewMode::kRolling ? "log" : "monitor");
}

// POST /trace/filter: text, rx, tx, hidden_ids ("0x123, 7E8"), hidden_ifaces ("vcan0, vcan1");
// a missing key keeps its setting.
std::string TraceFilterJson(const App& app, TraceWindowState& trace_window, std::string_view body, int& status)
{
    std::set<uint32_t> ids = trace_window.filter.hidden_ids;
    std::set<uint16_t> ifaces = trace_window.filter.hidden_ifaces;
    if (body.find("\"hidden_ids\"") != std::string_view::npos)
    {
        ids.clear();
        const std::string hidden_ids = JsonGet(body, "hidden_ids");
        for (const auto part : std::views::split(std::string_view(hidden_ids), ','))
        {
            const std::string_view id_text = Trim(std::string_view(part.begin(), part.end()));
            const auto id = HexId(id_text);
            if (!id_text.empty() && !id)
            {
                return Error(status, 400, "hidden_ids: hex ids, comma separated (\"0x123, 7E8\")");
            }
            if (id)
            {
                ids.insert(*id);
            }
        }
    }
    if (body.find("\"hidden_ifaces\"") != std::string_view::npos)
    {
        ifaces.clear();
        const std::string hidden_ifaces = JsonGet(body, "hidden_ifaces");
        for (const auto part : std::views::split(std::string_view(hidden_ifaces), ','))
        {
            const std::string_view iface_name = Trim(std::string_view(part.begin(), part.end()));
            const Iface* iface = IfaceByName(app, iface_name);
            if (!iface_name.empty() && iface == nullptr)
            {
                return Error(status, 400, std::format("hidden_ifaces: no such interface \"{}\" (see /status)", iface_name));
            }
            if (iface != nullptr)
            {
                ifaces.insert(iface->index);
            }
        }
    }
    trace_window.filter.hidden_ids = std::move(ids);
    trace_window.filter.hidden_ifaces = std::move(ifaces);
    if (body.find("\"text\"") != std::string_view::npos)
    {
        trace_window.filter_edit = trace_window.filter.text = JsonGet(body, "text");
        trace_window.filter_edited = {};
    }
    const std::string rx = JsonGet(body, "rx");
    const std::string tx = JsonGet(body, "tx");
    trace_window.filter.show_rx = rx.empty() ? trace_window.filter.show_rx : rx == "true";
    trace_window.filter.show_tx = tx.empty() ? trace_window.filter.show_tx : tx == "true";
    trace_window.filter_dirty = true;
    return TraceFilterJson(app, trace_window);
}

// POST /trace/view {"tab":"monitor|uds|j1939|n2k","view":"monitor|log"}: view applies to that tab.
std::string TraceView(const App& app, TraceWindowState& trace_window, std::string_view body, int& status)
{
    int tab = static_cast<int>(trace_window.tab);
    if (const std::string tab_name = JsonGet(body, "tab"); !tab_name.empty())
    {
        const auto it = std::ranges::find(kTabNames, tab_name);
        if (it == std::end(kTabNames))
        {
            return Error(status, 400, "tab: monitor, uds, j1939 or n2k");
        }
        tab = static_cast<int>(it - std::begin(kTabNames));
        trace_window.tab = static_cast<TraceTab>(tab);
        trace_window.tab_goto = tab;
    }
    if (const std::string view_name = JsonGet(body, "view"); !view_name.empty())
    {
        if (view_name != "log" && view_name != "monitor")
        {
            return Error(status, 400, "view: monitor (aggregated) or log");
        }
        trace_window.modes[tab] = view_name == "log" ? TraceViewMode::kRolling : TraceViewMode::kAggregated;
        trace_window.scroll_pending = true;
        trace_window.selected = -1;
    }
    return TraceFilterJson(app, trace_window);
}

// GET /trace/frames?last=N or ?from=INDEX&count=N, decode=false for raw frames only.
std::string TraceFrames(const App& app, std::string_view query, int& status)
{
    const Trace& t = app.trace;
    const std::string from_text = JsonGet(query, "from");
    const std::string count_text = JsonGet(query, "count");
    const std::string last_text = JsonGet(query, "last");
    const auto from = Number(from_text);
    const auto count = Number(count_text.empty() ? "100" : count_text);
    const auto last = Number(last_text.empty() ? "20" : last_text);
    if ((!from_text.empty() && !from) || !count || !last)
    {
        return Error(status, 400, "from, count, last: whole numbers");
    }
    constexpr uint64_t kMaxFrames = 1000; // ponytail: one page per request; ask again with from
    uint64_t begin = 0;
    uint64_t end = 0;
    if (from)
    {
        begin = std::clamp(*from, t.begin, t.end);
        end = begin + std::min({*count, kMaxFrames, t.end - begin});
    }
    else
    {
        end = t.end;
        begin = end - std::min({*last, kMaxFrames, TraceSize(t)});
    }
    const bool decode = JsonGet(query, "decode") != "false";
    const int64_t first_ts = TraceSize(t) > 0 ? TraceAt(t, t.begin).ts_ns : 0;
    std::string out;
    std::string data;
    for (uint64_t i = begin; i < end; ++i)
    {
        const BusMessage message = TraceAt(t, i);
        data.clear();
        AppendHexBytes(data, std::span(message.data.data(), message.len), " ");
        std::string signals;
        const CanDbMessage* msg = decode && message.type == BusType::kCan ? SetupFindCanMessage(app.setup, message) : nullptr;
        if (msg != nullptr)
        {
            for (const CanDbSignal& sig : msg->signals)
            {
                if (CanSignalPresent(*msg, sig, message))
                {
                    signals += std::format("{}{}:{}", signals.empty() ? "" : ",", JsonString(sig.name),
                                           JsonNumber(CanSignalExtractPhysical(sig, message)));
                }
            }
        }
        out += std::format("{}{{\"index\":{},\"ts_ns\":{},\"t\":{},\"iface\":{},\"id\":\"0x{:X}\",\"extended\":{},\"fd\":{},"
                           "\"tx\":{},\"error\":{},\"len\":{},\"data\":{}",
                           out.empty() ? "" : ",", i, message.ts_ns, JsonNumber(static_cast<double>(message.ts_ns - first_ts) / 1e9),
                           JsonString(IfaceLabel(app, message.iface)), CanId(message), HasFlag(message, bus_flag::kExtended),
                           HasFlag(message, bus_flag::kFd), HasFlag(message, bus_flag::kTx), IsErrorFrame(message), message.len, JsonString(data));
        out += msg != nullptr ? std::format(",\"name\":{},\"signals\":{{{}}}}}", JsonString(msg->name), signals) : "}";
    }
    return std::format("{{\"begin\":{},\"end\":{},\"frames\":[{}]}}", t.begin, t.end, out);
}

std::optional<std::string> TraceRoutes(App& app, WorkspaceTab& tab, std::string_view method, std::string_view path,
                                        std::string_view query, std::string_view body, int& status)
{
    TraceWindowState& trace_window = app.trace_windows[tab.uid];
    if (method == "GET" && path == "/trace/frames")
    {
        return TraceFrames(app, query, status);
    }
    if (method == "GET" && path == "/trace/filter")
    {
        return TraceFilterJson(app, trace_window);
    }
    if (method != "POST")
    {
        return std::nullopt;
    }
    if (path == "/trace/filter")
    {
        return TraceFilterJson(app, trace_window, body, status);
    }
    if (path == "/trace/view")
    {
        return TraceView(app, trace_window, body, status);
    }
    if (path == "/trace/goto")
    {
        const auto index = Number(JsonGet(body, "index"));
        if (!index || *index < app.trace.begin || *index >= app.trace.end)
        {
            return Error(status, 400, std::format("index: a trace index in [{}, {}) (see /trace/frames)", app.trace.begin, app.trace.end));
        }
        TraceWindowSelectFrame(trace_window, app.trace, *index, 3);
        Focus(tab, "Trace");
        return std::format("{{\"index\":{}}}", *index);
    }
    return std::nullopt;
}

// --- Value search --------------------------------------------------------------------------

std::string ValueSearchState(const ValueSearch& value_search)
{
    return std::format("\"raw\":{},\"signal\":{},\"raw_id\":{},\"raw_data\":{},\"from\":{},\"to\":{},\"scanning\":{},"
                       "\"scanned\":{},\"to_scan\":{},\"status\":{},\"hits\":{},\"truncated\":{}",
                       value_search.raw, JsonString(value_search.signal ? value_search.signal->label : ""), JsonString(value_search.raw_id), JsonString(value_search.raw_data),
                       JsonString(value_search.from), JsonString(value_search.to), value_search.job.valid(), value_search.scanned.load(), value_search.to_scan, JsonString(value_search.status),
                       value_search.hits.size(), value_search.truncated);
}

// GET /value_search/hits?from=0&count=100
std::string ValueSearchHits(ValueSearch& value_search, std::string_view query, int& status)
{
    ValueSearchPoll(value_search);
    const std::string from_text = JsonGet(query, "from");
    const std::string count_text = JsonGet(query, "count");
    const auto from = Number(from_text.empty() ? "0" : from_text);
    const auto count = Number(count_text.empty() ? "100" : count_text);
    if (!from || !count)
    {
        return Error(status, 400, "from, count: whole numbers");
    }
    const std::size_t begin = std::min<std::size_t>(*from, value_search.hits.size());
    const std::size_t end = begin + std::min<std::size_t>({*count, 10000, value_search.hits.size() - begin});
    std::string out;
    for (std::size_t i = begin; i < end; ++i)
    {
        const ValueHit& value_hit = value_search.hits[i];
        out += std::format("{}{{\"index\":{},\"ts_ns\":{},\"value\":{}}}", out.empty() ? "" : ",", value_hit.index, value_hit.ts_ns, JsonNumber(value_hit.value));
    }
    return std::format("{{{},\"list\":[{}]}}", ValueSearchState(value_search), out);
}

std::optional<std::string> ValueSearchRoutes(App& app, WorkspaceTab& tab, std::string_view method, std::string_view path,
                                               std::string_view query, std::string_view body, int& status)
{
    ValueSearch& value_search = app.value_searches[tab.uid];
    if (method == "GET" && path == "/value_search/hits")
    {
        return ValueSearchHits(value_search, query, status);
    }
    if (method == "POST" && path == "/value_search/raw")
    {
        const std::string id = JsonGet(body, "id");
        const std::string data = JsonGet(body, "data");
        if (id.empty() && data.empty())
        {
            return Error(status, 400, "id and / or data missing");
        }
        if (!RawPatternParse(id, data))
        {
            return Error(status, 400, "id: hex (\"123\", \"1ABCDEF0\"); data: hex pairs, ?? for any byte (\"01 ?? FF\")");
        }
        value_search.raw = true;
        value_search.raw_id = id;
        value_search.raw_data = data;
        value_search.hits.clear();
        value_search.status.clear();
        RawSearchStart(app, value_search);
        Focus(tab, "Value Search");
        return std::format("{{{}}}", ValueSearchState(value_search));
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> RestReplayRoutes(App& app, std::string_view method, std::string_view full_path, std::string_view body,
                                              int& status)
{
    const std::size_t query_start = full_path.find('?');
    const std::string_view path = full_path.substr(0, query_start);
    const bool mine = path == "/replay" || path.starts_with("/replay/") || path == "/trace/filter" || path == "/trace/view"
        || path == "/trace/goto" || path == "/trace/frames" || path == "/value_search/hits" || path == "/value_search/raw";
    if (!mine)
    {
        return std::nullopt;
    }
    WorkspaceTab* tab = WorkspaceCurrent(app.workspace);
    if (tab == nullptr)
    {
        return Error(status, 409, "no workspace tab");
    }
    // GET parameters from the query string, else from a JSON body.
    const std::string query = query_start == std::string_view::npos ? std::string(body) : QueryJson(full_path.substr(query_start + 1));
    status = 200;
    if (path.starts_with("/replay"))
    {
        return ReplayRoutes(app, *tab, method, path, body, status);
    }
    if (path.starts_with("/trace/"))
    {
        return TraceRoutes(app, *tab, method, path, query, body, status);
    }
    return ValueSearchRoutes(app, *tab, method, path, query, body, status);
}
