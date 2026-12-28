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
std::string QueryJson(std::string_view q)
{
    std::string out;
    for (const auto part : std::views::split(q, '&'))
    {
        const std::string_view kv(part.begin(), part.end());
        const std::size_t eq = kv.find('=');
        out += std::format("{}{}:{}", out.empty() ? "{" : ",", JsonString(kv.substr(0, eq)),
                           JsonString(eq == std::string_view::npos ? "" : kv.substr(eq + 1)));
    }
    return out.empty() ? "{}" : out + "}";
}

std::optional<uint64_t> Number(std::string_view v)
{
    uint64_t n = 0;
    const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
    return ec == std::errc{} && end == v.data() + v.size() ? std::optional(n) : std::nullopt;
}

// "0x123" or "123" (hex, as the Trace window shows ids).
std::optional<uint32_t> HexId(std::string_view v)
{
    v = Trim(v);
    if (v.starts_with("0x") || v.starts_with("0X"))
    {
        v.remove_prefix(2);
    }
    uint32_t id = 0;
    const auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), id, 16);
    return ec == std::errc{} && end == v.data() + v.size() && !v.empty() ? std::optional(id) : std::nullopt;
}

const Iface* IfaceByName(const App& app, std::string_view name)
{
    const auto it = std::ranges::find(app.ifaces, name, [](const Iface& i) { return std::string_view(i.info.name); });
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

std::string JsonNumber(double v)
{
    return std::isfinite(v) ? std::format("{}", v) : "null";
}

// --- Replay --------------------------------------------------------------------------------

std::string ReplayJson(App& app, Replay& r)
{
    ReplayLoadPoll(app, r); // the window does it every frame; a closed window does not draw
    const std::span<const FrameCacheRec> all = ReplayFrames(r.data);
    std::string channels;
    for (std::size_t ch = 0; ch < r.data.channels.size(); ++ch)
    {
        const int target = ch < r.mapping.size() ? r.mapping[ch] : kReplayTraceOnly;
        const bool on = std::ranges::any_of(r.data.rows, [&](const ReplayIdRow& row) { return row.channel == ch && (row.rx_on || row.tx_on); });
        channels += std::format("{}{{\"channel\":{},\"name\":{},\"iface\":{},\"enabled\":{}}}", channels.empty() ? "" : ",", ch,
                                JsonString(r.data.channels[ch]), JsonString(IfaceLabel(app, target)), on);
    }
    const bool running = r.running;
    const double duration = all.empty() ? 0.0 : static_cast<double>(all.back().ts_ns - all.front().ts_ns) / 1e9;
    return std::format("{{\"open\":{},\"path\":{},\"info\":{},\"loading\":{},\"load_fraction\":{},\"load_frames\":{},"
                       "\"frames\":{},\"duration\":{},\"channels\":[{}],\"running\":{},\"paused\":{},\"position\":{},"
                       "\"play_frames\":{},\"speed\":{},\"fast\":{},\"loop\":{},\"autoplay\":{},\"from\":{},\"to\":{},"
                       "\"break_at\":{}}}",
                       r.open, JsonString(r.data.path), JsonString(r.data.info), r.loader.joinable(),
                       JsonNumber(r.load_fraction.load()), r.load_frames.load(), all.size(), JsonNumber(duration), channels,
                       running, running && r.hold == kReplayPaused, r.position.load(),
                       running || r.position > 0 ? r.play_frames.size() : ReplayRange(all, r.range_from, r.range_to).size(),
                       JsonNumber(r.speed), r.fast, r.loop, r.autoplay, JsonString(r.range_from), JsonString(r.range_to),
                       JsonString(r.break_at));
}

// POST /replay/config: any of speed, fast, loop, autoplay, from, to, break_at.
std::string ReplayConfig(App& app, Replay& r, std::string_view body, int& status)
{
    const std::string speed = JsonGet(body, "speed");
    const std::string from = JsonGet(body, "from");
    const std::string to = JsonGet(body, "to");
    float s = r.speed;
    if (!speed.empty() && (FloatFromChars(speed.data(), speed.data() + speed.size(), s).ptr != speed.data() + speed.size()
                           || !(s >= 0.1f && s <= 10.0f)))
    {
        return Error(status, 400, "speed: 0.1 .. 10");
    }
    for (const std::string* t : {&from, &to})
    {
        if (!t->empty() && !ParseDuration(*t))
        {
            return Error(status, 400, "from / to: time since the first frame, \"90\", \"1:30\", \"2d 1:02:03\"");
        }
    }
    const auto has = [&](std::string_view key) { return body.find(std::format("\"{}\"", key)) != std::string_view::npos; };
    if (r.running && std::ranges::any_of(std::initializer_list<std::string_view>{"speed", "fast", "loop", "from", "to", "break_at"}, has))
    {
        return Error(status, 409, "stop the replay first (fixed while playing; only autoplay changes)");
    }
    r.speed = s;
    const auto flag = [&](const char* key, bool& out)
    {
        const std::string v = JsonGet(body, key);
        out = v.empty() ? out : v == "true";
    };
    flag("fast", r.fast);
    flag("loop", r.loop);
    flag("autoplay", r.autoplay);
    if (has("from"))
    {
        r.range_from = from;
    }
    if (has("to"))
    {
        r.range_to = to;
    }
    if (has("break_at"))
    {
        r.break_at = JsonGet(body, "break_at");
    }
    return ReplayJson(app, r);
}

// POST /replay/channel {"channel":"vcan0" or 0, "iface":"vcan1" ("" = trace only), "enabled":true}
std::string ReplayChannel(App& app, Replay& r, std::string_view body, int& status)
{
    ReplayLoadPoll(app, r);
    if (r.running)
    {
        return Error(status, 409, "stop the replay first (fixed while playing)");
    }
    const std::string name = JsonGet(body, "channel");
    auto it = std::ranges::find(r.data.channels, name);
    std::size_t ch = static_cast<std::size_t>(it - r.data.channels.begin());
    if (it == r.data.channels.end())
    {
        const auto n = Number(name);
        if (!n || *n >= r.data.channels.size())
        {
            return Error(status, 400, "no such channel (see GET /replay)");
        }
        ch = *n;
    }
    if (ch >= r.mapping.size())
    {
        return Error(status, 409, "the file is still loading");
    }
    if (body.find("\"iface\"") != std::string_view::npos)
    {
        const std::string target = JsonGet(body, "iface");
        if (target.empty())
        {
            r.mapping[ch] = kReplayTraceOnly;
        }
        else
        {
            const Iface* i = IfaceByName(app, target);
            if (i == nullptr || i->info.bus_type == BusType::kLin)
            {
                return Error(status, 400, "iface: a CAN interface (see /status), or \"\" for trace only");
            }
            if (ch < r.data.channel_lin.size() && r.data.channel_lin[ch] != 0)
            {
                return Error(status, 400, "LIN frames can only be replayed to the trace");
            }
            r.mapping[ch] = i->index;
        }
    }
    if (const std::string on = JsonGet(body, "enabled"); !on.empty())
    {
        for (ReplayIdRow& row : r.data.rows)
        {
            if (row.channel == ch)
            {
                row.rx_on = on == "true" && row.has_rx;
                row.tx_on = on == "true" && row.has_tx;
            }
        }
    }
    return ReplayJson(app, r);
}

std::optional<std::string> ReplayRoutes(App& app, WorkspaceTab& tab, std::string_view method, std::string_view path,
                                         std::string_view body, int& status)
{
    Replay& r = app.replays[tab.uid];
    if (method == "GET" && path == "/replay")
    {
        return ReplayJson(app, r);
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
        r.open = true; // docks next to the Log on its first draw (DrawReplay)
        ReplayLoad(app, r, std::filesystem::absolute(file, ec).string());
        Focus(tab, "Replay");
        return ReplayJson(app, r);
    }
    if (path == "/replay/open" || path == "/replay/close")
    {
        r.open = path == "/replay/open";
        if (r.open)
        {
            Focus(tab, "Replay");
        }
        return ReplayJson(app, r);
    }
    if (path == "/replay/config")
    {
        return ReplayConfig(app, r, body, status);
    }
    if (path == "/replay/channel")
    {
        return ReplayChannel(app, r, body, status);
    }
    ReplayLoadPoll(app, r);
    const bool paused = r.running && r.hold == kReplayPaused;
    if (path == "/replay/play" || path == "/replay/step")
    {
        if (path == "/replay/step" && paused)
        {
            ReplaySingleStep(r);
            return ReplayJson(app, r);
        }
        if (r.running)
        {
            return Error(status, 409, path == "/replay/play" ? "already playing (stop first)" : "pause first");
        }
        if (ReplayFrames(r.data).empty())
        {
            return Error(status, 409, r.loader.joinable() ? "the file is still loading" : "no trace file loaded (POST /replay/load)");
        }
        r.open = true; // closing the window stops the player (DrawReplay)
        ReplayStart(r, app.ifaces, app.tasks, path == "/replay/step" ? kReplayStepping : kReplayPlaying);
        return ReplayJson(app, r);
    }
    if (path == "/replay/pause" || path == "/replay/resume")
    {
        if (!r.running)
        {
            return Error(status, 409, "not playing");
        }
        path == "/replay/pause" ? ReplayPause(r) : ReplayResume(r);
        return ReplayJson(app, r);
    }
    if (path == "/replay/stop")
    {
        ReplayStop(r);
        return ReplayJson(app, r);
    }
    return std::nullopt;
}

// --- Trace window --------------------------------------------------------------------------

constexpr std::string_view kTabNames[] = {"monitor", "uds", "j1939", "n2k"};

std::string TraceFilterJson(const App& app, const TraceWindowState& s)
{
    std::string ids;
    for (const uint32_t id : s.filter.hidden_ids)
    {
        ids += std::format("{}\"0x{:X}\"", ids.empty() ? "" : ",", id);
    }
    std::string ifaces;
    for (const uint16_t i : s.filter.hidden_ifaces)
    {
        ifaces += std::format("{}{}", ifaces.empty() ? "" : ",", JsonString(IfaceLabel(app, i)));
    }
    return std::format("{{\"text\":{},\"rx\":{},\"tx\":{},\"hidden_ids\":[{}],\"hidden_ifaces\":[{}],\"tab\":\"{}\",\"view\":\"{}\"}}",
                       JsonString(s.filter_edit), s.filter.show_rx, s.filter.show_tx, ids, ifaces,
                       kTabNames[static_cast<int>(s.tab)],
                       s.modes[static_cast<int>(s.tab)] == TraceViewMode::kRolling ? "log" : "monitor");
}

// POST /trace/filter: text, rx, tx, hidden_ids ("0x123, 7E8"), hidden_ifaces ("vcan0, vcan1");
// a missing key keeps its setting.
std::string TraceFilterJson(const App& app, TraceWindowState& s, std::string_view body, int& status)
{
    std::set<uint32_t> ids = s.filter.hidden_ids;
    std::set<uint16_t> ifaces = s.filter.hidden_ifaces;
    if (body.find("\"hidden_ids\"") != std::string_view::npos)
    {
        ids.clear();
        const std::string hidden_ids = JsonGet(body, "hidden_ids");
        for (const auto part : std::views::split(std::string_view(hidden_ids), ','))
        {
            const std::string_view t = Trim(std::string_view(part.begin(), part.end()));
            const auto id = HexId(t);
            if (!t.empty() && !id)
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
            const std::string_view t = Trim(std::string_view(part.begin(), part.end()));
            const Iface* i = IfaceByName(app, t);
            if (!t.empty() && i == nullptr)
            {
                return Error(status, 400, std::format("hidden_ifaces: no such interface \"{}\" (see /status)", t));
            }
            if (i != nullptr)
            {
                ifaces.insert(i->index);
            }
        }
    }
    s.filter.hidden_ids = std::move(ids);
    s.filter.hidden_ifaces = std::move(ifaces);
    if (body.find("\"text\"") != std::string_view::npos)
    {
        s.filter_edit = s.filter.text = JsonGet(body, "text");
        s.filter_edited = {};
    }
    const std::string rx = JsonGet(body, "rx");
    const std::string tx = JsonGet(body, "tx");
    s.filter.show_rx = rx.empty() ? s.filter.show_rx : rx == "true";
    s.filter.show_tx = tx.empty() ? s.filter.show_tx : tx == "true";
    s.filter_dirty = true;
    return TraceFilterJson(app, s);
}

// POST /trace/view {"tab":"monitor|uds|j1939|n2k","view":"monitor|log"}: view applies to that tab.
std::string TraceView(const App& app, TraceWindowState& s, std::string_view body, int& status)
{
    int tab = static_cast<int>(s.tab);
    if (const std::string t = JsonGet(body, "tab"); !t.empty())
    {
        const auto it = std::ranges::find(kTabNames, t);
        if (it == std::end(kTabNames))
        {
            return Error(status, 400, "tab: monitor, uds, j1939 or n2k");
        }
        tab = static_cast<int>(it - std::begin(kTabNames));
        s.tab = static_cast<TraceTab>(tab);
        s.tab_goto = tab;
    }
    if (const std::string v = JsonGet(body, "view"); !v.empty())
    {
        if (v != "log" && v != "monitor")
        {
            return Error(status, 400, "view: monitor (aggregated) or log");
        }
        s.modes[tab] = v == "log" ? TraceViewMode::kRolling : TraceViewMode::kAggregated;
        s.scroll_pending = true;
        s.selected = -1;
    }
    return TraceFilterJson(app, s);
}

// GET /trace/frames?last=N or ?from=INDEX&count=N, decode=false for raw frames only.
std::string TraceFrames(const App& app, std::string_view q, int& status)
{
    const Trace& t = app.trace;
    const std::string from_text = JsonGet(q, "from");
    const std::string count_text = JsonGet(q, "count");
    const std::string last_text = JsonGet(q, "last");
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
    const bool decode = JsonGet(q, "decode") != "false";
    const int64_t t0 = TraceSize(t) > 0 ? TraceAt(t, t.begin).ts_ns : 0;
    std::string out;
    std::string data;
    for (uint64_t i = begin; i < end; ++i)
    {
        const BusMessage m = TraceAt(t, i);
        data.clear();
        AppendHexBytes(data, std::span(m.data.data(), m.len), " ");
        std::string signals;
        const CanDbMessage* msg = decode && m.type == BusType::kCan ? SetupFindCanMessage(app.setup, m) : nullptr;
        if (msg != nullptr)
        {
            for (const CanDbSignal& sig : msg->signals)
            {
                if (CanSignalPresent(*msg, sig, m))
                {
                    signals += std::format("{}{}:{}", signals.empty() ? "" : ",", JsonString(sig.name),
                                           JsonNumber(CanSignalExtractPhysical(sig, m)));
                }
            }
        }
        out += std::format("{}{{\"index\":{},\"ts_ns\":{},\"t\":{},\"iface\":{},\"id\":\"0x{:X}\",\"extended\":{},\"fd\":{},"
                           "\"tx\":{},\"error\":{},\"len\":{},\"data\":{}",
                           out.empty() ? "" : ",", i, m.ts_ns, JsonNumber(static_cast<double>(m.ts_ns - t0) / 1e9),
                           JsonString(IfaceLabel(app, m.iface)), CanId(m), HasFlag(m, bus_flag::kExtended),
                           HasFlag(m, bus_flag::kFd), HasFlag(m, bus_flag::kTx), IsErrorFrame(m), m.len, JsonString(data));
        out += msg != nullptr ? std::format(",\"name\":{},\"signals\":{{{}}}}}", JsonString(msg->name), signals) : "}";
    }
    return std::format("{{\"begin\":{},\"end\":{},\"frames\":[{}]}}", t.begin, t.end, out);
}

std::optional<std::string> TraceRoutes(App& app, WorkspaceTab& tab, std::string_view method, std::string_view path,
                                        std::string_view query, std::string_view body, int& status)
{
    TraceWindowState& s = app.trace_windows[tab.uid];
    if (method == "GET" && path == "/trace/frames")
    {
        return TraceFrames(app, query, status);
    }
    if (method == "GET" && path == "/trace/filter")
    {
        return TraceFilterJson(app, s);
    }
    if (method != "POST")
    {
        return std::nullopt;
    }
    if (path == "/trace/filter")
    {
        return TraceFilterJson(app, s, body, status);
    }
    if (path == "/trace/view")
    {
        return TraceView(app, s, body, status);
    }
    if (path == "/trace/goto")
    {
        const auto index = Number(JsonGet(body, "index"));
        if (!index || *index < app.trace.begin || *index >= app.trace.end)
        {
            return Error(status, 400, std::format("index: a trace index in [{}, {}) (see /trace/frames)", app.trace.begin, app.trace.end));
        }
        TraceWindowSelectFrame(s, app.trace, *index, 3);
        Focus(tab, "Trace");
        return std::format("{{\"index\":{}}}", *index);
    }
    return std::nullopt;
}

// --- Value search --------------------------------------------------------------------------

std::string ValueSearchState(const ValueSearch& v)
{
    return std::format("\"raw\":{},\"signal\":{},\"raw_id\":{},\"raw_data\":{},\"from\":{},\"to\":{},\"scanning\":{},"
                       "\"scanned\":{},\"to_scan\":{},\"status\":{},\"hits\":{},\"truncated\":{}",
                       v.raw, JsonString(v.signal ? v.signal->label : ""), JsonString(v.raw_id), JsonString(v.raw_data),
                       JsonString(v.from), JsonString(v.to), v.job.valid(), v.scanned.load(), v.to_scan, JsonString(v.status),
                       v.hits.size(), v.truncated);
}

// GET /value_search/hits?from=0&count=100
std::string ValueSearchHits(ValueSearch& v, std::string_view q, int& status)
{
    ValueSearchPoll(v);
    const std::string from_text = JsonGet(q, "from");
    const std::string count_text = JsonGet(q, "count");
    const auto from = Number(from_text.empty() ? "0" : from_text);
    const auto count = Number(count_text.empty() ? "100" : count_text);
    if (!from || !count)
    {
        return Error(status, 400, "from, count: whole numbers");
    }
    const std::size_t begin = std::min<std::size_t>(*from, v.hits.size());
    const std::size_t end = begin + std::min<std::size_t>({*count, 10000, v.hits.size() - begin});
    std::string out;
    for (std::size_t i = begin; i < end; ++i)
    {
        const ValueHit& h = v.hits[i];
        out += std::format("{}{{\"index\":{},\"ts_ns\":{},\"value\":{}}}", out.empty() ? "" : ",", h.index, h.ts_ns, JsonNumber(h.value));
    }
    return std::format("{{{},\"list\":[{}]}}", ValueSearchState(v), out);
}

std::optional<std::string> ValueSearchRoutes(App& app, WorkspaceTab& tab, std::string_view method, std::string_view path,
                                               std::string_view query, std::string_view body, int& status)
{
    ValueSearch& v = app.value_searches[tab.uid];
    if (method == "GET" && path == "/value_search/hits")
    {
        return ValueSearchHits(v, query, status);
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
        v.raw = true;
        v.raw_id = id;
        v.raw_data = data;
        v.hits.clear();
        v.status.clear();
        RawSearchStart(app, v);
        Focus(tab, "Value Search");
        return std::format("{{{}}}", ValueSearchState(v));
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> RestReplayRoutes(App& app, std::string_view method, std::string_view full_path, std::string_view body,
                                              int& status)
{
    const std::size_t q = full_path.find('?');
    const std::string_view path = full_path.substr(0, q);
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
    const std::string query = q == std::string_view::npos ? std::string(body) : QueryJson(full_path.substr(q + 1));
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
