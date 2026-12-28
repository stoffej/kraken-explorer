#include "ui/trace_window.h"

#include <algorithm>
#include <cfloat>
#include <climits>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <queue>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h> // TableFindByID: last frame's column state for the ScrollX fallback
#include <misc/cpp/imgui_stdlib.h>
#include <pugixml.hpp>

#include "app.h"
#include "core/local_time.h"
#include "core/log.h"
#include "core/setup.h"
#include "core/fuzzy.h"
#include "core/text.h"
#include "db/model/can_db.h"
#include "db/model/lin_db.h"
#include "drivers/driver.h"
#include "ui/icons.h"
#include "ui/signal_search.h"
#include "ui/theme.h"
#include "ui/vim_nav.h"

namespace
{

using namespace std::chrono_literals;

constexpr auto kFilterDebounce = 250ms;
// ponytail: fixed row cap per UI frame for a filter change (a 23M-row trace takes ~46 frames),
// make it time-based if one slice ever stalls a frame.
constexpr uint64_t kRefilterRowsPerFrame = 500'000;
// ponytail: aggregated rows sorted on a changing value (Time, Data, Cycle, ...) re-sort at most
// this often; the row set and sort spec changes re-sort at once. Lower kAggResortS if the lag is visible.
constexpr double kAggResortS = 0.25;

enum Column
{
    kColIndex,
    kColTime,
    kColChannel,
    kColDirection,
    kColType,
    kColId,
    kColSender,
    kColName,
    kColDlc,
    kColData,
    kColSignals,
    kColComment,
    kColCount, // columns of every table; the cycle columns below exist in the aggregated one only
    kColCycleMin = kColCount,
    kColCycleMax,
    kColCycleMean,
    kColCycleMedian,
    kColRxCount,
    kColAggCount,
};

struct ColumnDef
{
    const char* label;
    const char* sample; // widest typical value: sizes a fixed column; nullptr for the text columns
    float weight;       // stretch weight of the text columns
    bool hidden;        // off by default (header context menu turns it on), so the table fits ~500 px
};

constexpr ColumnDef kColumns[kColAggCount] = {
    {"Index", "000 000 000", 0, false},
    {"Time", "00:00:00.000", 0, false},
    {"Channel", "vcan0", 0, true},
    {"RX/TX", "TX", 0, true},
    {"Type", "FD.EXT.BRS", 0, true},
    {"ID", "0x1FFFFFFF", 0, false},
    {"Sender", nullptr, 150, true},
    {"Name", nullptr, 150, false},
    {"DLC", "64", 0, false},
    {"Data", nullptr, 260, false},
    {"Signals", nullptr, 300, false},
    {"Comment", nullptr, 120, true},
    {"Cycle min", "1000.000", 0, true},
    {"Cycle max", "1000.000", 0, true},
    {"Cycle", "1000.000", 0, false}, // mean
    {"Cycle median", "1000.000", 0, true},
    {"Count", "000000", 0, false},
};

// Free-text columns share the width left by the fixed ones, weighted by their weight above.
constexpr bool StretchColumn(int i) noexcept
{
    return kColumns[i].sample == nullptr;
}
constexpr float kStretchMinWidth = 40; // logical px; below the sum of minimums the table scrolls

// Fixed column widths from the current font: max(label + sort arrow, sample); recomputed per font size.
const float* FixedWidths()
{
    static float widths[kColAggCount] = {};
    static float font_size = 0.0f;
    if (font_size != ImGui::GetFontSize())
    {
        font_size = ImGui::GetFontSize();
        const float arrow = ImFloor(font_size * 0.65f + ImGui::GetStyle().FramePadding.x); // as TableHeader
        for (int i = 0; i < kColAggCount; ++i)
        {
            widths[i] = StretchColumn(i) ? 0.0f
                                          : std::max(ImGui::CalcTextSize(kColumns[i].label).x + arrow,
                                                     ImGui::CalcTextSize(kColumns[i].sample).x);
        }
    }
    return widths;
}

constexpr const char* kTabLabels[] = {"Monitor", "UDS Protocol", "J1939", "NMEA 2000"};

// --- keys ---------------------------------------------------------------------------------

// UnifiedTraceViewModel::makeDeltaKey: interface, direction, extended, bus type, id.
uint64_t DeltaKey(const BusMessage& m) noexcept
{
    return static_cast<uint64_t>(m.iface) << 33 | static_cast<uint64_t>(!HasFlag(m, bus_flag::kTx)) << 32
           | static_cast<uint64_t>(HasFlag(m, bus_flag::kExtended)) << 31
           | static_cast<uint64_t>(m.type) << 29 | (m.id & kCanIdMaskExtended);
}

// AggregatedTraceViewModel::makeUniqueKey: error frames (id 0) stay apart from a real 0x000.
uint64_t AggKey(const BusMessage& m) noexcept
{
    return static_cast<uint64_t>(!HasFlag(m, bus_flag::kTx)) << 63 | static_cast<uint64_t>(IsErrorFrame(m)) << 62
           | static_cast<uint64_t>(m.iface) << 32 | static_cast<uint64_t>(m.type) << 30
           | (static_cast<uint64_t>(m.id) & 0x3FFFFFFFull);
}

bool IsProtocol(const ProtocolMessage& pm, std::string_view name)
{
    return Iequals(pm.protocol, name);
}

uint64_t ProtoAggKey(const ProtocolMessage& pm)
{
    const BusMessage* f = pm.raw_frames.empty() ? nullptr : &pm.raw_frames.front();
    const uint64_t iface = f != nullptr ? f->iface : 0;
    if (IsProtocol(pm, "J1939") || IsProtocol(pm, "N2K"))
    {
        const auto sa = pm.metadata.find("Source Address");
        return iface << 32 | static_cast<uint64_t>(pm.id) << 8 | (sa != pm.metadata.end() ? sa->second & 0xFF : 0);
    }
    return iface << 48 | static_cast<uint64_t>(f != nullptr ? f->id : 0) << 16 | (pm.id & 0xFFFF);
}

// --- text ---------------------------------------------------------------------------------

std::string_view IfaceName(const App& app, uint16_t i)
{
    return i < app.ifaces.size() ? std::string_view(app.ifaces[i].info.name) : std::string_view{};
}

bool Icontains(std::string_view hay, std::string_view needle)
{
    return needle.empty() || !std::ranges::search(hay, needle, {}, AsciiLower, AsciiLower).empty();
}

// Names, senders and channels: ripgrep smart case. Ids stay case-insensitive (hex is not text).
bool SmartContains(std::string_view hay, std::string_view needle)
{
    return SmartFind(hay, needle) != std::string_view::npos;
}

void AppendType(std::string& out, const BusMessage& m)
{
    if (m.type == BusType::kLin)
    {
        out += HasFlag(m, bus_flag::kLinSleep) ? "LIN.SLP" : HasFlag(m, bus_flag::kLinWakeup) ? "LIN.WUP" : "LIN";
        return;
    }
    if (IsErrorFrame(m))
    {
        out += "ERR";
        return;
    }
    out += HasFlag(m, bus_flag::kFd) ? "FD." : "";
    out += HasFlag(m, bus_flag::kExtended) ? "EXT" : "STD";
    out += HasFlag(m, bus_flag::kRtr) ? ".RTR" : "";
    out += HasFlag(m, bus_flag::kBrs) ? ".BRS" : "";
}

// A CAN error frame carries error classes instead of an id; a LIN error frame is a real frame.
void AppendFrameId(std::string& out, const BusMessage& m)
{
    if (IsErrorFrame(m) && m.type == BusType::kCan)
    {
        out += '-';
        return;
    }
    AppendId(out, m);
}

// Decimal bytes "18 171 0", separated like append_bytes' hex.
void AppendDecBytes(std::string& out, std::span<const uint8_t> bytes)
{
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        char t[3];
        out.append(i > 0 ? " " : "");
        out.append(t, std::to_chars(t, t + sizeof t, bytes[i]).ptr);
    }
}

struct DbText
{
    std::string_view name, sender, comment;
};

DbText MakeDbText(const App& app, const BusMessage& m)
{
    if (m.type == BusType::kLin)
    {
        if (HasFlag(m, bus_flag::kLinSleep))
        {
            return {.name = "Sleep"};
        }
        if (HasFlag(m, bus_flag::kLinWakeup))
        {
            return {.name = "Wakeup"};
        }
        const LinFrame* f = SetupFindLinFrame(app.setup, m);
        return f != nullptr ? DbText{.name = f->name, .sender = f->publisher} : DbText{};
    }
    const CanDbMessage* d = SetupFindCanMessage(app.setup, m);
    return d != nullptr ? DbText{.name = d->name, .sender = d->sender, .comment = d->comment} : DbText{};
}

void AppendTime(std::string& out, TimestampMode mode, int64_t ts, int64_t prev_ts, int64_t first_ts)
{
    using namespace std::chrono;
    const auto sys = floor<milliseconds>(sys_time<nanoseconds>(nanoseconds(ts)));
    switch (mode)
    {
    case TimestampMode::kAbsolute: // UTC when there is no tzdata
        std::format_to(std::back_inserter(out), "{:%H:%M:%S}", ToLocalTime(sys));
        return;
    case TimestampMode::kAbsoluteUtc:
        std::format_to(std::back_inserter(out), "{:%H:%M:%S}", sys);
        return;
    case TimestampMode::kRelative: // seconds, or m:ss / h:mm:ss / Nd hh:mm:ss once that long
        AppendDuration(out, ts >= first_ts ? static_cast<double>(ts - first_ts) / 1e9 : 0.0);
        return;
    case TimestampMode::kDelta:
        AppendDuration(out, prev_ts > 0 && ts >= prev_ts ? static_cast<double>(ts - prev_ts) / 1e9 : 0.0);
        return;
    }
}

// --- filter -------------------------------------------------------------------------------

bool DialogAccepts(const TraceFilter& f, const BusMessage& m)
{
    if (HasFlag(m, bus_flag::kTx) ? !f.show_tx : !f.show_rx)
    {
        return false;
    }
    if (m.type == BusType::kLin ? f.hidden_lin_ids.contains(m.id) : f.hidden_ids.contains(CanId(m)))
    {
        return false;
    }
    return !f.hidden_ifaces.contains(m.iface);
}

// Filter > Nodes: frames whose DBC sender / LDF publisher is unticked are hidden.
bool NodeAccepts(const TraceFilter& f, const App& app, const BusMessage& m)
{
    return f.hidden_nodes.empty() || !f.hidden_nodes.contains(MakeDbText(app, m).sender);
}

// Columns the old TraceFilterModel searched: ID (as shown: hex or decimal), name, channel, sender, type.
bool TextMatches(const App& app, std::string_view text, const BusMessage& m, bool decimal)
{
    static std::string buf; // main thread only
    buf.clear();
    TraceAppendId(buf, m, decimal);
    buf += '\n';
    AppendType(buf, m);
    const DbText db = MakeDbText(app, m);
    return Icontains(buf, text) || SmartContains(db.name, text) || SmartContains(db.sender, text)
           || SmartContains(IfaceName(app, m.iface), text);
}

bool ProtoAccepts(const TraceWindowState& s, const App& app, const ProtocolMessage& pm)
{
    if (pm.raw_frames.empty())
    {
        return s.filter.text.empty();
    }
    const BusMessage& f = pm.raw_frames.front();
    return DialogAccepts(s.filter, f) && NodeAccepts(s.filter, app, f)
           && (s.filter.text.empty() || SmartContains(pm.name, s.filter.text) || TextMatches(app, s.filter.text, f, s.decimal));
}

// --- model update -------------------------------------------------------------------------

void MonitorAdd(TraceWindowState& s, const App& app, uint64_t index)
{
    const BusMessage& m = TraceAt(app.trace, index);
    auto [it, inserted] = s.last_by_key.try_emplace(DeltaKey(m), index);
    const uint64_t prev = inserted ? UINT64_MAX : std::exchange(it->second, index);
    if (TraceFilterAccepts(s, app, m))
    {
        s.rolling.push_back({.index = index, .prev = prev});
        s.scroll_pending = true;
    }
}

void ProtoRebuildVisible(const TraceWindowState& s, const App& app, ProtoView& v)
{
    v.visible.clear();
    for (uint32_t i = 0; i < v.rolling.size(); ++i)
    {
        if (ProtoAccepts(s, app, v.rolling[i].msg))
        {
            v.visible.push_back(i);
        }
    }
}

void ProtoAdd(TraceWindowState& s, const App& app, ProtoView& v, ProtocolMessage&& pm)
{
    ProtoRow row{.order = v.next_order++};
    const uint64_t dkey = pm.raw_frames.empty() ? 0 : DeltaKey(pm.raw_frames.front());
    auto [ts_it, first] = v.last_ts.try_emplace(dkey, pm.ts_ns);
    row.prev_ts_ns = first ? 0 : std::exchange(ts_it->second, pm.ts_ns);
    row.msg = std::move(pm);

    auto [agg_it, inserted] = v.agg_index.try_emplace(ProtoAggKey(row.msg), static_cast<uint32_t>(v.aggregated.size()));
    if (inserted)
    {
        v.aggregated.push_back(row);
    }
    else
    {
        ProtoRow& a = v.aggregated[agg_it->second];
        a.prev_ts_ns = a.msg.ts_ns;
        a.msg = row.msg;
    }

    v.rolling.push_back(std::move(row));
    if (ProtoAccepts(s, app, v.rolling.back().msg))
    {
        v.visible.push_back(static_cast<uint32_t>(v.rolling.size() - 1));
        s.scroll_pending = true;
    }
    if (v.rolling.size() > s.max_proto_rows)
    {
        v.rolling.erase(v.rolling.begin(), v.rolling.begin() + static_cast<std::ptrdiff_t>(s.max_proto_rows / 5));
        ProtoRebuildVisible(s, app, v);
    }
}

void ProcessFrame(TraceWindowState& s, const App& app, uint64_t index)
{
    const BusMessage& m = TraceAt(app.trace, index);
    if (s.first_ts_ns == 0)
    {
        s.first_ts_ns = m.ts_ns;
    }
    MonitorAdd(s, app, index);

    auto [it, inserted] = s.agg_index.try_emplace(AggKey(m), static_cast<uint32_t>(s.agg.size()));
    if (inserted)
    {
        s.agg.push_back({.last = m, .order = static_cast<uint32_t>(s.agg.size() + 1)});
        s.agg_dirty = true;
    }
    else
    {
        AggRow& row = s.agg[it->second];
        row.prev = row.last;
        row.last = m;
        row.has_prev = true;
        ++row.count;
        if (m.ts_ns >= row.prev.ts_ns && (row.prev.ts_ns >= s.cycle_cut_ns || m.ts_ns < s.cycle_cut_ns)) // not across a stop
        {
            CycleStatsAdd(row.cycle, m.ts_ns - row.prev.ts_ns);
        }
    }

    ProtocolMessage pm;
    s.decoder.uds.addr_ext = app.settings.uds_addr_ext; // cheap; survives ProtocolReset
    if (ProtocolDecode(s.decoder, m, pm) == DecodeStatus::kCompleted)
    {
        if (IsProtocol(pm, "uds"))
        {
            ProtoAdd(s, app, s.uds, std::move(pm));
        }
        else if (IsProtocol(pm, "J1939"))
        {
            ProtoAdd(s, app, s.j1939, std::move(pm));
        }
    }
    // NMEA 2000 runs on J1939: the same frame also goes to the N2K tab.
    if (ProtocolMessage n2k; app.settings.n2k && N2kDecode(s.decoder.n2k, m, n2k) == DecodeStatus::kCompleted)
    {
        ProtoAdd(s, app, s.n2k, std::move(n2k));
    }
}

void ResetViews(TraceWindowState& s, uint64_t begin)
{
    s.processed = begin;
    s.index_base = begin;
    s.first_ts_ns = 0;
    s.rolling.clear();
    s.last_by_key.clear();
    s.agg.clear();
    s.agg_index.clear();
    s.agg_order.clear();
    s.agg_dirty = true;
    ProtocolReset(s.decoder);
    s.uds = {};
    s.j1939 = {};
    s.n2k = {};
}

// Any filter set (text, TX/RX, hidden ids or interfaces)?
bool TraceFilterActive(const TraceFilter& f) noexcept
{
    return !f.text.empty() || !f.show_tx || !f.show_rx || !f.hidden_ids.empty() || !f.hidden_lin_ids.empty()
           || !f.hidden_ifaces.empty() || !f.hidden_nodes.empty();
}

// File view: one aggregated row per (channel, id) of the cache index, with its last two frames and
// the cycle stats the build summed up (the median window from the tail of the row's frame list).
// Indexing the whole file through ProcessFrame would take seconds.
void FileViewAgg(TraceWindowState& s, const App& app)
{
    const Trace& t = app.trace;
    s.first_ts_ns = TraceAt(t, t.begin).ts_ns;
    if (app.trace_file == nullptr)
    {
        return;
    }
    const FrameCache& c = *app.trace_file;
    for (const FrameCacheRow& r : c.rows)
    {
        AggRow row{.last = FrameCacheFrame(c, c.row_frames[r.first + r.count - 1]), .order = static_cast<uint32_t>(s.agg.size() + 1), .count = r.count};
        if (r.count > 1)
        {
            row.prev = FrameCacheFrame(c, c.row_frames[r.first + r.count - 2]);
            row.has_prev = true;
            row.cycle = {.min_ns = r.cycle_min_ns, .max_ns = r.cycle_max_ns, .sum_ns = r.cycle_sum_ns, .count = r.count - 1};
            const uint64_t n = std::min<uint64_t>(row.cycle.count, CycleStats::kWindow);
            for (uint64_t j = 0, k = r.first + r.count - n; j < n; ++j, ++k)
            {
                row.cycle.recent[j] = c.recs[c.row_frames[k]].ts_ns - c.recs[c.row_frames[k - 1]].ts_ns;
            }
        }
        s.agg_index.try_emplace(AggKey(row.last), static_cast<uint32_t>(s.agg.size()));
        s.agg.push_back(row);
    }
    s.agg_dirty = true;
}

// Drops the filtered list of a file view and a merge still running for it (stopped and joined).
void FileFilterCancel(TraceWindowState& s)
{
    s.file_filtered.clear();
    s.file_filter_result = {};
    s.file_filter_worker = {};
}

// File view with a filter: the accepted frames in time order, from the cache's per-id index. The
// filter looks at id, name, sender, channel and type, all fixed per (channel, id) row, so each row
// is decided once (here) and the accepted rows' frame lists are merged on a worker (~1 s per 100M
// frames); only the direction is per frame. 4 bytes per accepted frame and no pass over the file.
void FileViewFilter(TraceWindowState& s, const App& app)
{
    FileFilterCancel(s);
    if (app.trace_file == nullptr)
    {
        return;
    }
    const FrameCache& c = *app.trace_file;
    std::vector<std::span<const uint32_t>> lists;
    std::size_t total = 0;
    for (const FrameCacheRow& r : c.rows)
    {
        BusMessage m = FrameCacheFrame(c, c.row_frames[r.first]);
        m.flags = static_cast<uint16_t>((m.flags & ~bus_flag::kTx) | (s.filter.show_rx ? 0 : bus_flag::kTx));
        if (TraceFilterAccepts(s, app, m))
        {
            lists.push_back(c.row_frames.subspan(r.first, r.count));
            total += r.count;
        }
    }
    s.file_filter_total = total;
    s.file_filter_done = 0;
    // The spans point into the mapping, kept alive by the captured cache. A newer filter stops
    // this merge (checked every 1M frames) and its partial list is dropped.
    std::packaged_task<std::vector<uint32_t>(std::stop_token)> merge(
        [cache = app.trace_file, lists = std::move(lists), total, show_tx = s.filter.show_tx, show_rx = s.filter.show_rx,
         done = &s.file_filter_done, wake = app.tasks.wake](const std::stop_token& stop) -> std::vector<uint32_t>
        {
            std::vector<uint32_t> out;
            out.reserve(total);
            const bool by_direction = !show_tx || !show_rx;
            using Head = std::pair<uint32_t, std::size_t>; // (frame, list)
            std::priority_queue<Head, std::vector<Head>, std::greater<>> heap;
            std::vector<std::size_t> next(lists.size(), 1);
            for (std::size_t i = 0; i < lists.size(); ++i)
            {
                heap.emplace(lists[i][0], i);
            }
            for (uint64_t n = 0; !heap.empty(); ++n)
            {
                if (n % (uint64_t{1} << 20) == 0 && n > 0)
                {
                    if (stop.stop_requested())
                    {
                        return {};
                    }
                    done->store(n);
                    if (wake != nullptr)
                    {
                        wake(); // the toolbar's "Filtering... N %" in an event-driven loop
                    }
                }
                const auto [frame, i] = heap.top();
                heap.pop();
                if (!by_direction || ((cache->recs[frame].flags & bus_flag::kTx) != 0 ? show_tx : show_rx))
                {
                    out.push_back(frame);
                }
                if (next[i] < lists[i].size())
                {
                    heap.emplace(lists[i][next[i]++], i);
                }
            }
            done->store(total);
            if (wake != nullptr)
            {
                wake(); // the next frame's TraceWindowUpdate takes the list
            }
            return out;
        });
    s.file_filter_result = merge.get_future();
    s.file_filter_worker = std::jthread(std::move(merge));
}

} // namespace

void TraceWindowSelectFrame(TraceWindowState& s, const Trace& t, uint64_t index, uint64_t context_rows)
{
    s.tab_goto = static_cast<int>(TraceTab::kMonitor);
    s.autoscroll = false;
    if (!t.file.empty())
    {
        // The Log's position, also behind the aggregated view: the graph follows it, and a
        // switch to the Log view lands on the frame.
        TraceWindowGoto(s, t, index - t.begin, context_rows);
    }
    if (s.modes[static_cast<int>(TraceTab::kMonitor)] == TraceViewMode::kAggregated)
    {
        // The aggregated row of this frame's id, where it is in the sorted display order (a row
        // the filter hides is left alone).
        const auto it = s.agg_index.find(AggKey(TraceAt(t, index)));
        const auto pos = it != s.agg_index.end() ? std::ranges::find(s.agg_order, it->second) : s.agg_order.end();
        if (pos != s.agg_order.end())
        {
            s.selected = static_cast<int>(pos - s.agg_order.begin());
            s.nav_scroll = true;
        }
        return;
    }
    if (!t.file.empty())
    {
        return;
    }
    const auto it = std::ranges::lower_bound(s.rolling, index, {}, &TraceRow::index);
    s.selected = static_cast<int>(it - s.rolling.begin());
    s.nav_scroll = true;
}

void TraceWindowGoto(TraceWindowState& s, const Trace& t, uint64_t file_index, uint64_t context_rows)
{
    const bool filtered = !s.file_filtered.empty();
    const uint64_t n = filtered ? s.file_filtered.size() : t.file.size();
    uint64_t row = filtered ? static_cast<uint64_t>(std::ranges::lower_bound(s.file_filtered, static_cast<uint32_t>(file_index))
                                                     - s.file_filtered.begin())
                            : file_index;
    row = std::min(row, n > 0 ? n - 1 : 0);
    if (s.modes[static_cast<int>(TraceTab::kMonitor)] == TraceViewMode::kRolling)
    {
        s.selected = static_cast<int>(std::min<uint64_t>(row, INT32_MAX)); // a Log row; the aggregated view has its own
    }
    s.file_top = row > context_rows ? row - context_rows : 0;
    s.autoscroll = false;
}

void CycleStatsAdd(CycleStats& c, int64_t cycle_ns) noexcept
{
    c.recent[c.count % CycleStats::kWindow] = cycle_ns;
    c.min_ns = std::min(c.min_ns, cycle_ns);
    c.max_ns = std::max(c.max_ns, cycle_ns);
    c.sum_ns += cycle_ns;
    ++c.count;
}

double CycleStatsMedian(const CycleStats& c)
{
    const std::size_t n = std::min<uint64_t>(c.count, CycleStats::kWindow);
    if (n == 0)
    {
        return 0.0;
    }
    std::array<int64_t, CycleStats::kWindow> v = c.recent;
    const auto first = v.begin();
    const auto mid = first + static_cast<std::ptrdiff_t>(n / 2);
    std::nth_element(first, mid, first + static_cast<std::ptrdiff_t>(n));
    if (n % 2 != 0)
    {
        return static_cast<double>(*mid);
    }
    return (static_cast<double>(*std::max_element(first, mid)) + static_cast<double>(*mid)) / 2.0;
}

bool TraceFilterAccepts(const TraceWindowState& s, const App& app, const BusMessage& m)
{
    return DialogAccepts(s.filter, m) && NodeAccepts(s.filter, app, m)
           && (s.filter.text.empty() || TextMatches(app, s.filter.text, m, s.decimal));
}

std::vector<uint16_t> TraceFilterIfaces(const TraceWindowState& s, const App& app)
{
    std::vector<uint16_t> out;
    for (const Iface& i : app.ifaces)
    {
        const bool in_setup = i.ops != nullptr && std::ranges::any_of(app.setup.networks, [&i](const SetupNetwork& net)
        {
            return std::ranges::any_of(net.interfaces, [&i](const SetupInterface& si)
            {
                return si.enabled && si.driver == i.ops->name && si.name == i.info.name;
            });
        });
        if (in_setup || std::ranges::any_of(s.agg, [&i](const AggRow& r) { return r.last.iface == i.index; }))
        {
            out.push_back(i.index);
        }
    }
    return out;
}

uint64_t TraceChangedMask(const BusMessage& cur, const BusMessage& prev) noexcept
{
    if (prev.len == 0 || IsErrorFrame(cur) || IsErrorFrame(prev))
    {
        return 0; // error frames show flags, not bytes
    }
    uint64_t mask = 0;
    for (int i = 0; i < cur.len; ++i)
    {
        mask |= static_cast<uint64_t>(i >= prev.len || cur.data[i] != prev.data[i]) << i;
    }
    return mask;
}

void TraceWindowUpdate(TraceWindowState& s, const App& app)
{
    const Trace& t = app.trace;
    if (s.setup_gen != app.setup.generation)
    {
        s.setup_gen = app.setup.generation;
        s.filter_dirty = true;
    }
    if (s.filter_edited != std::chrono::steady_clock::time_point{}
        && std::chrono::steady_clock::now() - s.filter_edited >= kFilterDebounce)
    {
        s.filter_edited = {};
        s.filter.text = s.filter_edit;
        s.filter_dirty = true;
    }
    if (t.clears != s.clears)
    {
        s.clears = t.clears;
        ResetViews(s, t.begin);
        s.file_top = 0;
    }
    if (s.was_measuring && !app.measuring)
    {
        // Every frame of the stopped measurement is in the trace by now (stop joins the RX threads).
        // ponytail: a stop and restart while this window is not drawn (its tab hidden) is not seen;
        // a measurement counter in App would catch that too.
        s.cycle_cut_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count();
    }
    s.was_measuring = app.measuring;
    if (s.processed < t.begin)
    {
        s.processed = t.begin; // pruned before this window saw it (e.g. its tab was hidden)
    }
    // Pruning drops whole chunks from the front; the rolling rows are sorted by index.
    const auto pruned = std::ranges::lower_bound(s.rolling, t.begin, {}, &TraceRow::index);
    s.rolling.erase(s.rolling.begin(), pruned);

    const bool file_view = !t.file.empty();
    if (s.file_filter_result.valid()
        && (!file_view || s.file_filter_result.wait_for(std::chrono::seconds(0)) == std::future_status::ready))
    {
        // The merge is done (or the file view ended, live frames came in: not wanted any more).
        s.file_filtered = file_view ? s.file_filter_result.get() : std::vector<uint32_t>{};
        s.file_filter_result = {};
        s.file_filter_worker = {};
    }
    if (file_view && s.processed < t.end)
    {
        FileViewAgg(s, app);
        s.processed = t.end;
        s.filter_dirty = true; // the filtered Log of a file view is built by the refilter below
    }
    if (s.filter_dirty)
    {
        s.filter_dirty = false;
        s.rolling.clear();
        s.last_by_key.clear();
        // A file view draws its rows straight from the trace, or from file_filtered (DrawFileRolling).
        s.refilter = file_view ? UINT64_MAX : t.begin;
        FileFilterCancel(s);
        if (file_view && TraceFilterActive(s.filter))
        {
            FileViewFilter(s, app);
        }
        s.agg_dirty = true;
        ProtoRebuildVisible(s, app, s.uds);
        ProtoRebuildVisible(s, app, s.j1939);
        ProtoRebuildVisible(s, app, s.n2k);
        s.scroll_pending = true;
    }
    if (s.refilter != UINT64_MAX)
    {
        // Rebuild the rolling log in slices. New frames wait in the trace until it has caught
        // up, so rows stay sorted by index and last_by_key stays in order.
        s.refilter = std::max(s.refilter, t.begin);
        const uint64_t refilter_stop = std::min(s.processed, s.refilter + kRefilterRowsPerFrame);
        for (; s.refilter < refilter_stop; ++s.refilter)
        {
            MonitorAdd(s, app, s.refilter);
        }
        if (s.refilter < s.processed)
        {
            return;
        }
        s.refilter = UINT64_MAX;
    }
    // Bounded per frame: a window catching up on millions of frames (tab shown again during a
    // flood) would otherwise stall the UI for seconds. Steady state is ~5k frames per UI frame.
    // ponytail: fixed cap, make it time-based if 100k frames ever take too long per UI frame.
    const uint64_t stop = std::min(t.end, s.processed + 100'000);
    for (; s.processed < stop; ++s.processed)
    {
        ProcessFrame(s, app, s.processed);
    }
}

// --- drawing ------------------------------------------------------------------------------

bool TraceWindowAddDatabases(App& app, int network, const std::vector<std::string>& paths)
{
    const auto fail = [&](const std::string& text)
    {
        LogError(text);
        StatusBarNotice(app.status_bar, text);
    };
    if (network < -1 || (network >= 0 && static_cast<std::size_t>(network) >= app.setup.networks.size()))
    {
        fail("Cannot load DBC: the selected network no longer exists");
        return false;
    }
    SetupNetwork fresh{.name = "CAN Database"};
    SetupNetwork& net = network < 0 ? fresh : app.setup.networks[static_cast<std::size_t>(network)];
    bool ok = true;
    bool changed = false;
    for (const std::string& path : paths)
    {
        if (!FileFilterMatch("*.dbc", path) || !SetupAddCanDb(net, path))
        {
            fail("Failed to load DBC " + path);
            ok = false;
            continue;
        }
        changed = true;
        LogInfo(std::format("Loaded DBC {} into {}", path, net.name));
    }
    if (changed)
    {
        if (network < 0)
        {
            app.setup.networks.push_back(std::move(fresh));
        }
        SetupRebuildCache(app.setup);
    }
    return ok;
}

void TraceWindowDropFiles(App& app, const std::vector<std::string>& paths, float x, float y)
{
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    for (int i = g.Windows.Size - 1; i >= 0; --i)
    {
        const ImGuiWindow* w = g.Windows[i];
        if (!w->WasActive || w->Hidden || !w->OuterRectClipped.Contains(ImVec2(x, y)))
        {
            continue;
        }
        for (const WorkspaceTab& tab : app.workspace.tabs)
        {
            if (w->RootWindow == ImGui::FindWindowByName(WorkspaceWindowName(tab, "Trace").c_str()))
            {
                TraceWindowState& s = app.trace_windows[tab.uid];
                if (s.dbc_dialog.visible || !s.dbc_paths.empty())
                {
                    StatusBarNotice(app.status_bar, "Finish the current DBC selection before dropping another file");
                }
                else
                {
                    s.dbc_paths = paths;
                }
                return;
            }
        }
        break; // an unrelated window or popup covers the Trace
    }
    StatusBarNotice(app.status_bar, "Drop DBC files in the CAN Monitor / Trace window");
}

namespace
{

struct Colors
{
    ImVec4 text, error, changed, faded, request, positive, negative;
};

Colors ThemeColors()
{
    const ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    const bool dark = bg.x + bg.y + bg.z < 1.5f;
    const auto rgb = [](unsigned hex) { return ImGui::ColorConvertU32ToFloat4(ThemeU32(hex)); };
    // faded = the theme's hint colour (>= 4.5:1); changed bytes >= 4.5:1 on the alternate row too.
    const ImVec4 faded = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    return dark ? Colors{ImGui::GetStyleColorVec4(ImGuiCol_Text), rgb(0xff6464), rgb(0xd27800),
                         faded, rgb(0x64b4ff), rgb(0x78ff78), rgb(0xff7878)}
                : Colors{ImGui::GetStyleColorVec4(ImGuiCol_Text), rgb(0xff0000), rgb(0x9a4c00),
                         faded, rgb(0x00008b), rgb(0x006400), rgb(0x8b0000)};
}

enum class Align
{
    kLeft,
    kCenter,
    kRight,
};

constexpr Align ColumnAlign(int col)
{
    switch (col)
    {
    case kColTime:
    case kColCycleMin:
    case kColCycleMax:
    case kColCycleMean:
    case kColCycleMedian:
    case kColRxCount: return Align::kRight;
    case kColName:
    case kColData:
    case kColSignals:
    case kColComment: return Align::kLeft;
    default: return Align::kCenter;
    }
}

// 'y' capture: while set, every drawn cell of the selected row is appended here (tab-separated).
// ponytail: cells of columns clipped out of view are skipped by TableSetColumnIndex, so they are
// not copied either; format the row from data instead if that ever matters.
std::string* g_yank = nullptr;
std::vector<VimYankItem>* g_yank_cells = nullptr; // the row's own cells, one item each (column name, text)
bool g_yank_child = false;                        // in a child row: its cells only go to the line

void YankCell(std::string_view text)
{
    if (g_yank != nullptr)
    {
        if (!g_yank->empty() && g_yank->back() != '\n')
        {
            *g_yank += '\t';
        }
        *g_yank += text;
        if (!g_yank_child)
        {
            g_yank_cells->push_back({.label = ImGui::TableGetColumnName(), .text = std::string(text)});
        }
    }
}

void Cell(int col, std::string_view text)
{
    if (!ImGui::TableSetColumnIndex(col) || text.empty())
    {
        return;
    }
    YankCell(text);
    if (const Align a = ColumnAlign(col); a != Align::kLeft)
    {
        const float w = ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
        const float free = ImGui::GetContentRegionAvail().x - w;
        if (free > 0.0f)
        {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (a == Align::kCenter ? free * 0.5f : free));
        }
    }
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

// Per-frame drawing context.
struct Ctx
{
    App& app;
    TraceWindowState& s;
    Colors colors;
    std::string buf;
    std::string name_buf; // name column override, kept apart from buf which FrameCells reuses
    std::string yank_line;
    int64_t now_ns = 0;
};

// Ends a 'y' capture: the row's text goes to the clipboard. An empty capture (the selected row
// was scrolled into view but its cells not drawn yet) keeps yank_pending for the next frame.
void YankFinish(Ctx& c)
{
    if (g_yank == nullptr)
    {
        return;
    }
    if (!c.yank_line.empty())
    {
        c.s.yank_items[0].text = c.yank_line;
        c.s.vim.yank_menu = 1; // drawn by DrawTraceWindow
        c.s.yank_pending = false;
    }
    g_yank = nullptr;
    g_yank_cells = nullptr;
}

// Data column in the mono font; bytes set in `changed` in orange (DataColumnDelegate). The first
// `pad` characters are alignment only and are left out of 'y'.
void DataCell(Ctx& c, std::string_view text, uint64_t changed, float alpha, std::size_t pad = 0)
{
    if (!ImGui::TableSetColumnIndex(kColData) || text.empty())
    {
        return;
    }
    YankCell(text.substr(pad));
    if (c.app.fonts.mono != nullptr)
    {
        ImGui::PushFont(c.app.fonts.mono, 0.0f);
    }
    if (changed == 0)
    {
        ImGui::TextUnformatted(text.data(), text.data() + text.size());
    }
    else
    {
        // One token per byte ("AB " hex, "A " ascii); mono font, so x = chars * glyph width.
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float cw = ImGui::CalcTextSize("0").x;
        ImVec4 hi = c.colors.changed;
        hi.w *= alpha;
        const ImU32 normal = ImGui::GetColorU32(ImGuiCol_Text);
        const ImU32 orange = ImGui::GetColorU32(hi);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        std::size_t p = 0;
        for (int byte = 0; p < text.size(); ++byte)
        {
            std::size_t e = text.find(' ', p);
            e = e == std::string_view::npos ? text.size() : e;
            const bool hit = byte < 64 && ((changed >> byte) & 1) != 0;
            dl->AddText(ImVec2(pos.x + static_cast<float>(p) * cw, pos.y), hit ? orange : normal, text.data() + p,
                        text.data() + e);
            p = e + 1;
        }
        ImGui::Dummy(ImVec2(static_cast<float>(text.size()) * cw, ImGui::GetTextLineHeight()));
    }
    if (c.app.fonts.mono != nullptr)
    {
        ImGui::PopFont();
    }
}

// Row color: red for error frames, alpha for the aggregated view's stale fade.
void PushRowColor(const Ctx& c, const BusMessage& m, float alpha)
{
    ImVec4 col = IsErrorFrame(m) ? c.colors.error : c.colors.text;
    col.w *= alpha;
    ImGui::PushStyleColor(ImGuiCol_Text, col);
}

void AppendSignals(std::string& b, const App& app, const BusMessage& m);

// Every column of a frame except Index. prev_ts: for Delta; prev: for changed bytes (or null).
bool FrameCells(Ctx& c, const BusMessage& m, int64_t prev_ts, const BusMessage* prev, float alpha,
                 std::string_view name_override = {}, uint32_t tree_id = 0)
{
    std::string& b = c.buf;
    b.clear();
    AppendTime(b, c.s.ts_mode, m.ts_ns, prev_ts, c.s.first_ts_ns);
    Cell(kColTime, b);
    Cell(kColChannel, IfaceName(c.app, m.iface));
    Cell(kColDirection, HasFlag(m, bus_flag::kTx) ? "TX" : "RX");
    b.clear();
    AppendType(b, m);
    Cell(kColType, b);
    b.clear();
    TraceAppendId(b, m, c.s.decimal);
    bool open = false;
    if (tree_id != 0)
    {
        const bool id_visible = ImGui::TableSetColumnIndex(kColId);
        if (id_visible)
        {
            YankCell(b);
        }
        open = ImGui::TreeNodeEx(reinterpret_cast<const void*>(static_cast<uintptr_t>(tree_id)),
                                 ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen, "%s", b.c_str());
    }
    else
    {
        Cell(kColId, b);
    }
    const DbText db = MakeDbText(c.app, m);
    Cell(kColSender, db.sender);
    Cell(kColName, name_override.empty() ? db.name : name_override);
    b.clear();
    std::format_to(std::back_inserter(b), "{}", m.len);
    Cell(kColDlc, b);
    b.clear();
    if (c.s.decimal || HasFlag(m, bus_flag::kRtr))
    {
        TraceAppendData(b, m, true); // an RTR's DLC is only the requested length: no bytes
    }
    else
    {
        AppendData(b, m, c.s.ascii);
    }
    if (b.empty() && IsErrorFrame(m))
    {
        AppendErrorFlags(b, m.errors); // append_data writes nothing for an empty error frame
    }
    DataCell(c, b, prev != nullptr ? TraceChangedMask(m, *prev) : 0, alpha);
    if (ImGui::TableGetColumnFlags(kColSignals) & ImGuiTableColumnFlags_IsEnabled)
    {
        b.clear();
        AppendSignals(b, c.app, m);
        Cell(kColSignals, b);
    }
    std::string_view comment = db.comment;
    Cell(kColComment, comment.substr(0, comment.find('\n')));
    return open;
}

// Cycle min/max/mean/median in ms, 3 decimals like the Time column; blank before two frames.
void CycleCells(Ctx& c, const CycleStats& st)
{
    if (st.count == 0)
    {
        return;
    }
    const auto ms_cell = [&](int col, double ns)
    {
        c.buf.clear();
        std::format_to(std::back_inserter(c.buf), "{:.3f}", ns / 1e6);
        Cell(col, c.buf);
    };
    ms_cell(kColCycleMin, static_cast<double>(st.min_ns));
    ms_cell(kColCycleMax, static_cast<double>(st.max_ns));
    ms_cell(kColCycleMean, static_cast<double>(st.sum_ns) / static_cast<double>(st.count));
    if (ImGui::TableGetColumnFlags(kColCycleMedian) & ImGuiTableColumnFlags_IsEnabled) // hidden: skip nth_element
    {
        ms_cell(kColCycleMedian, CycleStatsMedian(st));
    }
}

void IndexCell(Ctx& c, uint64_t n)
{
    c.buf.clear();
    AppendGrouped(c.buf, n); // "182 764 569"
    Cell(kColIndex, c.buf);
}

void SetupColumns(bool sortable, int count)
{
    const float* widths = FixedWidths();
    for (int i = 0; i < count; ++i)
    {
        ImGuiTableColumnFlags f = StretchColumn(i) ? ImGuiTableColumnFlags_WidthStretch : ImGuiTableColumnFlags_WidthFixed;
        if (sortable && i == kColId)
        {
            f |= ImGuiTableColumnFlags_DefaultSort;
        }
        if (count == kColAggCount && i == kColSignals)
        {
            f |= ImGuiTableColumnFlags_Disabled; // Monitor decodes under the expanded id; the column is for the Log view
        }
        if (!sortable || i == kColCycleMedian) // median sorting would nth_element per compare
        {
            f |= ImGuiTableColumnFlags_NoSort;
        }
        if ((i == kColIndex && count != kColAggCount) || (i == kColId && count == kColAggCount))
        {
            f |= ImGuiTableColumnFlags_NoHide;
        }
        if (kColumns[i].hidden || (i == kColIndex && count == kColAggCount))
        {
            f |= ImGuiTableColumnFlags_DefaultHide;
        }
        const float width = widths[i] + (i == kColId && count == kColAggCount
                                             ? ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.x * 2.0f : 0.0f);
        ImGui::TableSetupColumn(kColumns[i].label, f, StretchColumn(i) ? kColumns[i].weight : width,
                                static_cast<ImGuiID>(i));
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
}

// width: 0 = the whole content region, negative = all but that much (ImGui item width rules).
bool BeginTable(const char* id, float px, bool sortable, bool decimal, int count = kColCount, float width = 0.0f)
{
    ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable
                            | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg
                            | ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuter
                            | ImGuiTableFlags_SizingFixedFit;
    if (sortable)
    {
        flags |= ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate;
    }
    // Columns fit the window; ScrollX only once the enabled columns' minimum widths (fixed ones as
    // resized, from last frame) no longer fit.
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImGuiTable* prev = ImGui::TableFindByID(ImGui::GetID(id));
    const float* widths = FixedWidths();
    float min_width = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        const bool known = prev != nullptr && i < prev->ColumnsCount;
        if (known ? !prev->Columns[i].IsEnabled : kColumns[i].hidden || (i == kColIndex && count == kColAggCount))
        {
            continue;
        }
        const float w = i == kColData && decimal ? kStretchMinWidth * px * 4.0f / 3.0f // "255 " vs "FF "
                        : StretchColumn(i)       ? kStretchMinWidth * px
                        : known && prev->Columns[i].WidthRequest > 0.0f ? prev->Columns[i].WidthRequest
                                                                        : widths[i] + (i == kColId && count == kColAggCount
                                                                            ? ImGui::GetFontSize() + style.FramePadding.x * 2.0f : 0.0f);
        min_width += w + style.CellPadding.x * 2.0f + 1.0f; // + padding and the vertical border
    }
    const float inner_width = min_width > ImGui::GetContentRegionAvail().x ? min_width : 0.0f;
    if (!ImGui::BeginTable(id, count, flags, ImVec2(width, 0.0f), inner_width))
    {
        return false;
    }
    SetupColumns(sortable, count);
    return true;
}

// j/k/gg/G/Ctrl+d/u/f/b select a row of the current table (count rows in display order), / focuses
// the Filter field, h/l switch the Monitor/UDS/J1939 tabs. Call inside the table.
void TableNav(Ctx& c, int count, bool rolling)
{
    TraceWindowState& s = c.s;
    int h = 0;
    const int page = static_cast<int>(ImGui::GetWindowHeight() / ImGui::GetTextLineHeightWithSpacing());
    if (HandleVimNav(s.vim, s.selected, count, page, s.focus_filter, h))
    {
        s.nav_scroll = true;
        if (rolling)
        {
            s.autoscroll = s.selected == count - 1; // reading back through the log stops following it
        }
    }
    if (s.selected >= 0 && VimYank())
    {
        s.yank_pending = true;
        s.nav_scroll = true; // bring the row into the clipper so its cells get drawn
    }
    // Held until the tab bar has switched (SetSelected lands a frame later, maybe on an earlier tab).
    const TraceTab last = c.app.settings.n2k ? TraceTab::kN2k : TraceTab::kJ1939; // the N2K tab only when on
    if (const int to = std::clamp(static_cast<int>(s.tab) + h, 0, static_cast<int>(last));
        to != static_cast<int>(s.tab))
    {
        s.tab_goto = to;
    }
}

// 'y' capture of row r. Call before its first cell: the selected row's cells (and child rows) are
// all drawn once the next row starts.
void YankRow(Ctx& c, int r)
{
    if (r != c.s.selected)
    {
        YankFinish(c);
        return;
    }
    if (c.s.yank_pending)
    {
        c.yank_line.clear();
        g_yank = &c.yank_line;
        c.s.yank_items.assign({{.label = "Row"}});
        g_yank_cells = &c.s.yank_items;
        g_yank_child = false;
    }
}

// A child row (signal, metadata, raw frame) under the row being captured: its own line.
void ChildRow()
{
    ImGui::TableNextRow();
    if (g_yank != nullptr)
    {
        *g_yank += '\n';
        g_yank_child = true;
    }
}

// Highlights row r when selected and scrolls to it after a move. Call after its first cell.
void NavRow(Ctx& c, int r)
{
    // A right-click on the row selects it and opens the copy menu at the mouse: the row's cells
    // are captured when it is drawn next frame, as after 'y'.
    if (ImGui::TableGetHoveredRow() == ImGui::TableGetRowIndex() && ImGui::IsMouseReleased(ImGuiMouseButton_Right)
        && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        c.s.selected = r;
        c.s.yank_pending = true;
        c.s.vim.yank_x = ImGui::GetMousePos().x;
        c.s.vim.yank_y = ImGui::GetMousePos().y;
    }
    if (r != c.s.selected)
    {
        return;
    }
    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImGuiCol_Header));
    if (c.s.nav_scroll)
    {
        ImGui::SetScrollHereY();
        c.s.nav_scroll = false;
    }
}

void Autoscroll(Ctx& c)
{
    if (c.s.autoscroll && c.s.scroll_pending)
    {
        ImGui::SetScrollHereY(1.0f);
    }
}

void AppendSignalValue(std::string& b, uint64_t raw, std::string_view value_name, double phys,
                         std::string_view unit, bool float32)
{
    if (!value_name.empty())
    {
        std::format_to(std::back_inserter(b), "{} - {}", raw, value_name);
        return;
    }
    if (float32)
    {
        std::format_to(std::back_inserter(b), "{}", static_cast<float>(phys)); // shortest float round-trip
    }
    else
    {
        std::format_to(std::back_inserter(b), "{:.15g}", phys);
    }
    if (!unit.empty())
    {
        b += ' ';
        b += unit;
    }
}

// "Speed=12.5 km/h  Gear=Drive (3)": the decodable signals of the frame, muxed-out ones skipped.
void AppendSignals(std::string& b, const App& app, const BusMessage& m)
{
    const auto sep = [&] { if (!b.empty()) { b += "  "; } };
    if (m.type == BusType::kLin)
    {
        const LinFrame* f = SetupFindLinFrame(app.setup, m);
        if (f == nullptr)
        {
            return;
        }
        for (const LinSignal& sig : f->signals)
        {
            sep();
            b += sig.name;
            b += '=';
            const uint64_t raw = LinSignalExtractRaw(sig, std::span(m.data.data(), m.len));
            AppendSignalValue(b, raw, LinSignalValueName(sig, raw), LinSignalRawToPhysical(sig, raw), sig.unit, false);
        }
        return;
    }
    const CanDbMessage* d = SetupFindCanMessage(app.setup, m);
    if (d == nullptr)
    {
        return;
    }
    for (const CanDbSignal& sig : d->signals)
    {
        if (!CanSignalPresent(*d, sig, m))
        {
            continue;
        }
        sep();
        b += sig.name;
        b += '=';
        TraceAppendSignalValue(b, sig, CanSignalExtractRaw(sig, m));
    }
}

// Right-click on a signal row of the Monitor: copy its value / name, plot it in one of the tab's graphs.
void SignalContextMenu(Ctx& c, const BusMessage& m, const CanDbMessage& d, const CanDbSignal& sig)
{
    ImGui::PushID(&sig);
    if (ImGui::TableGetHoveredRow() == ImGui::TableGetRowIndex() && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
    {
        ImGui::OpenPopup("##signal");
    }
    if (ImGui::BeginPopup("##signal"))
    {
        // The entry the graph re-resolves the signal by: the network whose database holds d.
        const Setup& setup = c.app.setup;
        std::optional<std::size_t> network;
        for (std::size_t n = 0; n < setup.networks.size() && !network; ++n)
        {
            for (const auto& db : setup.networks[n].can_dbs)
            {
                if (const auto it = db->messages.find(d.raw_id); it != db->messages.end() && &it->second == &d)
                {
                    network = n;
                    break;
                }
            }
        }
        WorkspaceTab* tab = WorkspaceCurrent(c.app.workspace);
        const SignalEntry e{.label = d.name + '.' + sig.name, .network = network.value_or(0), .raw_id = d.raw_id,
                            .can_msg = &d, .can_sig = &sig};
        ImGui::TextDisabled("%s", e.label.c_str());
        ImGui::Separator();
        std::string value;
        if (CanSignalPresent(d, sig, m))
        {
            TraceAppendSignalValue(value, sig, CanSignalExtractRaw(sig, m));
        }
        if (ImGui::MenuItem("Copy Value"))
        {
            ImGui::SetClipboardText(value.c_str());
        }
        if (ImGui::MenuItem("Copy Name"))
        {
            ImGui::SetClipboardText(sig.name.c_str());
        }
        if (ImGui::MenuItem("Copy Name=Value"))
        {
            ImGui::SetClipboardText((sig.name + '=' + value).c_str());
        }
        if (tab != nullptr && network)
        {
            ImGui::Separator();
            for (GraphState& g : tab->graphs)
            {
                const std::string title = g.id == 0 ? std::string("Add to Graph") : std::format("Add to Graph {}", g.id);
                const bool has = GraphHasSignal(g, setup, e);
                if (ImGui::MenuItem(title.c_str(), nullptr, has, !has))
                {
                    GraphAddSignal(g, setup, e);
                }
            }
            if (ImGui::MenuItem("Add to New Graph"))
            {
                GraphAddSignal(GraphNew(*tab), setup, e);
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

// Signal child rows under an aggregated frame (DBC / LDF), faded when muxed out.
void SignalRows(Ctx& c, const BusMessage& m, float alpha)
{
    std::string& b = c.buf;
    if (m.type == BusType::kLin)
    {
        const LinFrame* f = SetupFindLinFrame(c.app.setup, m);
        if (f == nullptr)
        {
            return;
        }
        for (const LinSignal& sig : f->signals)
        {
            ChildRow();
            Cell(kColName, sig.name);
            const uint64_t raw = LinSignalExtractRaw(sig, std::span(m.data.data(), m.len));
            b.clear();
            AppendSignalValue(b, raw, LinSignalValueName(sig, raw), LinSignalRawToPhysical(sig, raw), sig.unit,
                                false);
            DataCell(c, b, 0, alpha);
        }
        return;
    }
    const CanDbMessage* d = SetupFindCanMessage(c.app.setup, m);
    if (d == nullptr)
    {
        return;
    }
    for (const CanDbSignal& sig : d->signals)
    {
        ChildRow();
        // ponytail: muxed-out signals are left blank; the old mux cache (last value per mux) is not ported. Port it if blanks are a complaint.
        const bool present = CanSignalPresent(*d, sig, m);
        ImVec4 faded = c.colors.faded;
        faded.w *= alpha;
        if (!present)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, faded);
        }
        Cell(kColName, sig.name);
        if (present)
        {
            const uint64_t raw = CanSignalExtractRaw(sig, m);
            b.clear();
            // Pad to the DBC range so the unit does not move as the value grows a digit (mono font).
            const std::size_t width = sig.min < sig.max ? std::max(CanSignalFormat(sig, sig.min).size(),
                                                                   CanSignalFormat(sig, sig.max).size())
                                                        : 0;
            TraceAppendSignalValue(b, sig, raw, width);
            DataCell(c, b, 0, alpha, std::min(b.find_first_not_of(' '), b.size()));
        }
        std::string_view comment = sig.comment;
        Cell(kColComment, comment.substr(0, comment.find('\n')));
        if (!present)
        {
            ImGui::PopStyleColor();
        }
        SignalContextMenu(c, m, *d, sig);
    }
}

bool HasSignals(const App& app, const BusMessage& m)
{
    if (m.type == BusType::kLin)
    {
        const LinFrame* f = SetupFindLinFrame(app.setup, m);
        return f != nullptr && !f->signals.empty();
    }
    const CanDbMessage* d = SetupFindCanMessage(app.setup, m);
    return d != nullptr && !d->signals.empty();
}

// Index cell with a tree node when the row has children; returns whether it is open.
// id: the row's order of appearance; a pointer into the row vector dies when it grows.
bool TreeIndexCell(Ctx& c, uint64_t n, bool has_children, uint32_t id)
{
    if (!has_children)
    {
        IndexCell(c, n);
        return false;
    }
    ImGui::TableSetColumnIndex(kColIndex);
    c.buf.clear();
    AppendGrouped(c.buf, n);
    YankCell(c.buf);
    return ImGui::TreeNodeEx(reinterpret_cast<const void*>(static_cast<uintptr_t>(id)), ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen, "%s",
                             c.buf.c_str());
}

bool AggLess(const App& app, const AggRow& a, const AggRow& b, int col)
{
    const BusMessage& x = a.last;
    const BusMessage& y = b.last;
    switch (col)
    {
    case kColIndex: return a.order < b.order;
    case kColTime: return x.ts_ns < y.ts_ns;
    case kColChannel: return x.iface < y.iface;
    case kColDirection: return HasFlag(x, bus_flag::kTx) < HasFlag(y, bus_flag::kTx);
    case kColType: return x.flags < y.flags;
    case kColSender: return MakeDbText(app, x).sender < MakeDbText(app, y).sender;
    case kColName:
    case kColSignals: return MakeDbText(app, x).name < MakeDbText(app, y).name;
    case kColDlc: return x.len < y.len;
    case kColData: return std::ranges::lexicographical_compare(std::span(x.data.data(), x.len), std::span(y.data.data(), y.len));
    case kColCycleMin: return a.cycle.min_ns < b.cycle.min_ns;
    case kColCycleMax: return a.cycle.max_ns < b.cycle.max_ns;
    case kColRxCount: return a.count < b.count;
    case kColCycleMean:
        return static_cast<double>(a.cycle.sum_ns) * static_cast<double>(b.cycle.count)
               < static_cast<double>(b.cycle.sum_ns) * static_cast<double>(a.cycle.count);
    default: return std::pair(x.type, CanId(x)) < std::pair(y.type, CanId(y));
    }
}

void DrawMonitorAggregated(Ctx& c, float px)
{
    TraceWindowState& s = c.s;
    if (!BeginTable("##agg", px, true, s.decimal, kColAggCount))
    {
        return;
    }
    // Refilter and sort only when the row set, filter, setup or sort spec changed, or (sorted on a
    // value that new frames change) every kAggResortS: the sort cost ~0.8 % of a flood per frame.
    ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs();
    const ImGuiTableColumnSortSpecs* spec = specs != nullptr && specs->SpecsCount > 0 ? &specs->Specs[0] : nullptr;
    const bool live_key = spec != nullptr && spec->ColumnIndex != kColIndex && spec->ColumnIndex != kColChannel
                          && spec->ColumnIndex != kColDirection && spec->ColumnIndex != kColId;
    const double now = ImGui::GetTime();
    if (s.agg_dirty || s.agg_setup_gen != c.app.setup.generation || (specs != nullptr && specs->SpecsDirty)
        || (live_key && now - s.agg_sorted_time >= kAggResortS))
    {
        s.agg_dirty = false;
        s.agg_setup_gen = c.app.setup.generation;
        s.agg_sorted_time = now;
        ++s.agg_sorts;
        if (specs != nullptr)
        {
            specs->SpecsDirty = false;
        }
        s.agg_order.clear();
        for (uint32_t i = 0; i < s.agg.size(); ++i)
        {
            if (TraceFilterAccepts(s, c.app, s.agg[i].last))
            {
                s.agg_order.push_back(i);
            }
        }
        if (spec != nullptr)
        {
            const bool desc = spec->SortDirection == ImGuiSortDirection_Descending;
            std::ranges::stable_sort(s.agg_order, [&](uint32_t a, uint32_t b)
                                     {
                                         const AggRow& x = s.agg[desc ? b : a];
                                         const AggRow& y = s.agg[desc ? a : b];
                                         return AggLess(c.app, x, y, spec->ColumnIndex);
                                     });
        }
    }
    // ponytail: the selection is a display position, so a re-sort can put another row under it;
    // track the agg index if that ever matters.
    TableNav(c, static_cast<int>(s.agg_order.size()), false);
    for (int r = 0; r < static_cast<int>(s.agg_order.size()); ++r)
    {
        const uint32_t i = s.agg_order[static_cast<std::size_t>(r)];
        const AggRow& row = s.agg[i];
        // Stale rows fade while measuring (58 alpha steps per second, floor 80), as before.
        float alpha = 1.0f;
        if (c.app.measuring)
        {
            const double age = static_cast<double>(c.now_ns - row.last.ts_ns) / 1e9;
            alpha = static_cast<float>(std::clamp(255.0 - age * 58.0, 160.0, 255.0) / 255.0); // stale rows stay readable
        }
        ImGui::TableNextRow(0, ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2.0f);
        PushRowColor(c, row.last, alpha);
        ImGui::PushID(static_cast<int>(i));
        ImGui::TableSetColumnIndex(kColIndex); // cursor at this row's first cell, even when hidden
        const float y = ImGui::GetCursorScreenPos().y;
        const bool visible = y + ImGui::GetTextLineHeightWithSpacing() >= ImGui::GetWindowPos().y
                             && y <= ImGui::GetWindowPos().y + ImGui::GetWindowHeight();
        YankRow(c, r);
        IndexCell(c, row.order);
        NavRow(c, r);
        bool open = false;
        const uint32_t tree_id = HasSignals(c.app, row.last) ? row.order : 0;
        const bool was_open = tree_id != 0 && ImGui::GetStateStorage()->GetInt(
            ImGui::GetID(reinterpret_cast<const void*>(static_cast<uintptr_t>(tree_id))), 0) != 0;
        // Off-screen closed rows keep one line without formatting every cell.
        if (visible || was_open)
        {
            open = FrameCells(c, row.last, row.has_prev ? row.prev.ts_ns : 0, row.has_prev ? &row.prev : nullptr, alpha,
                               {}, tree_id);
            CycleCells(c, row.cycle);
            c.buf.clear();
            std::format_to(std::back_inserter(c.buf), "{}", row.count);
            Cell(kColRxCount, c.buf);
        }
        if (open)
        {
            SignalRows(c, row.last, alpha);
        }
        ImGui::PopID();
        ImGui::PopStyleColor();
    }
    ImGui::EndTable();
    YankFinish(c);
}

void DrawMonitorRolling(Ctx& c, float px)
{
    TraceWindowState& s = c.s;
    if (!BeginTable("##rolling", px, false, c.s.decimal))
    {
        return;
    }
    const Trace& t = c.app.trace;
    TableNav(c, static_cast<int>(s.rolling.size()), true);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(s.rolling.size()));
    if (s.nav_scroll && s.selected >= 0)
    {
        clipper.IncludeItemByIndex(s.selected);
    }
    while (clipper.Step())
    {
        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
        {
            const TraceRow& row = s.rolling[static_cast<std::size_t>(r)];
            const BusMessage m = TraceAt(t, row.index);
            const bool has_prev = row.prev != UINT64_MAX && row.prev >= t.begin;
            const BusMessage prev = has_prev ? TraceAt(t, row.prev) : BusMessage{};
            ImGui::TableNextRow();
            PushRowColor(c, m, 1.0f);
            YankRow(c, r);
            IndexCell(c, row.index - s.index_base + 1);
            NavRow(c, r);
            FrameCells(c, m, has_prev ? prev.ts_ns : 0, has_prev ? &prev : nullptr, 1.0f);
            ImGui::PopStyleColor();
        }
    }
    Autoscroll(c);
    ImGui::EndTable();
    YankFinish(c);
}

// Previous frame with m's delta key (Delta time, changed bytes): the cache's per-id index gives the
// row's frames in time order, so it is two binary searches, exact for any id rate.
std::optional<BusMessage> FilePrev(const App& app, uint64_t index, const BusMessage& m)
{
    const FrameCache* c = app.trace_file.get();
    if (c == nullptr)
    {
        return std::nullopt;
    }
    const uint32_t id = IsErrorFrame(m) ? kReplayErrorId : m.id;
    const auto row = std::ranges::lower_bound(c->rows, std::pair{m.iface, id}, {},
                                              [](const FrameCacheRow& r) { return std::pair{r.channel, r.id}; });
    if (row == c->rows.end() || row->channel != m.iface || row->id != id)
    {
        return std::nullopt;
    }
    const auto list = c->row_frames.subspan(row->first, row->count);
    const uint64_t key = DeltaKey(m);
    for (auto it = std::ranges::lower_bound(list, static_cast<uint32_t>(index - app.trace.begin)); it != list.begin();)
    {
        if (const BusMessage p = FrameCacheFrame(*c, *--it); DeltaKey(p) == key) // the row mixes RX and TX
        {
            return p;
        }
    }
    return std::nullopt;
}

// Vertical scroll indicator right of the file view's Log table, linear in rows: ImGui's scrollbar
// widget with 64-bit positions (its window scrolling is float pixels, too coarse for 100M rows).
void FileScrollbar(TraceWindowState& s, uint64_t n, uint64_t page, float width)
{
    ImGui::SameLine(0.0f, 0.0f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImRect bb(p0, ImVec2(p0.x + width, p0.y + ImGui::GetItemRectSize().y));
    ImS64 top = static_cast<ImS64>(s.file_top);
    if (ImGui::ScrollbarEx(bb, ImGui::GetID("##file_scroll"), ImGuiAxis_Y, &top, static_cast<ImS64>(page), static_cast<ImS64>(n),
                           ImDrawFlags_RoundCornersAll))
    {
        s.file_top = static_cast<uint64_t>(top);
        s.autoscroll = false;
    }
    ImGui::Dummy(bb.GetSize());
}

// Unfiltered Log of a file view: the page of rows at file_top, read from the mapping. Wheel,
// vim keys, the position slider and "Go to" move file_top; Autoscroll pins it to the end.
void DrawFileRolling(Ctx& c, float px)
{
    TraceWindowState& s = c.s;
    const Trace& t = c.app.trace;
    if (s.file_filter_result.valid())
    {
        return; // the merge runs: the toolbar shows "Filtering... N %", the list lands in TraceWindowUpdate
    }
    const std::vector<uint32_t>* list = TraceFilterActive(s.filter) ? &s.file_filtered : nullptr;
    const uint64_t n = list != nullptr ? list->size() : TraceSize(t);
    const auto frame_of = [&](uint64_t r) { return list != nullptr ? (*list)[r] : r; }; // row -> file index
    if (n == 0)
    {
        ImGui::TextDisabled("No frames match the filter");
        return;
    }
    const int64_t first_ts = TraceAt(t, t.begin).ts_ns;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Go to");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f * px);
    if (ImGui::InputTextWithHint("##goto", "d h:m:s", &s.file_goto, ImGuiInputTextFlags_EnterReturnsTrue))
    {
        const std::optional<double> at = ParseDuration(s.file_goto);
        if (!at)
        {
            ImGui::SetKeyboardFocusHere(-1); // keep editing a malformed time
            return;
        }
        s.file_goto = FormatDuration(*at);
        const auto ts = first_ts + static_cast<int64_t>(*at * 1e9);
        TraceWindowGoto(s, t, static_cast<uint64_t>(std::ranges::lower_bound(t.file, ts, {}, &FrameCacheRec::ts_ns) - t.file.begin()), 0);
    }
    ImGui::SetItemTooltip("Time since the first frame (90, 1:30, 1:02:03.5, 2d 1:02:03), Enter jumps there");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    const uint64_t zero = 0;
    const uint64_t last = n - 1;
    const double top_s = static_cast<double>(TraceAt(t, t.begin + frame_of(std::min(s.file_top, last))).ts_ns - first_ts) / 1e9;
    std::string position = "row ";
    AppendGrouped(position, s.file_top + 1);
    position += "  at  " + FormatDuration(top_s); // shown as is: no printf specifier in it
    if (ImGui::SliderScalar("##position", ImGuiDataType_U64, &s.file_top, &zero, &last, position.c_str()))
    {
        s.autoscroll = false;
    }

    const ImGuiStyle& style = ImGui::GetStyle();
    const float row_h = ImGui::GetTextLineHeight() + style.CellPadding.y * 2.0f;
    const uint64_t page = static_cast<uint64_t>(std::max(1.0f, ImGui::GetContentRegionAvail().y / row_h - 2.0f)); // - header
    const float bar_w = style.ScrollbarSize;
    if (!BeginTable("##file_rolling", px, false, s.decimal, kColCount, -bar_w))
    {
        return;
    }
    // ponytail: vim selection is an int, so rows past 2^31 are reached with the slider only.
    const int count = static_cast<int>(std::min<uint64_t>(n, INT32_MAX));
    TableNav(c, count, true);
    if (s.nav_scroll && s.selected >= 0) // keep the moved selection on the page
    {
        const auto sel = static_cast<uint64_t>(s.selected);
        s.file_top = sel < s.file_top ? sel : sel >= s.file_top + page ? sel - page + 1 : s.file_top;
    }
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f)
    {
        const auto step = static_cast<int64_t>(-ImGui::GetIO().MouseWheel * 3.0f);
        s.file_top = static_cast<uint64_t>(std::max<int64_t>(0, static_cast<int64_t>(s.file_top) + step));
        s.autoscroll = false;
    }
    if (s.autoscroll)
    {
        s.file_top = n > page ? n - page : 0;
    }
    s.file_top = std::min(s.file_top, n > page ? n - page : 0);
    for (uint64_t r = s.file_top; r < std::min(n, s.file_top + page); ++r)
    {
        const uint64_t index = t.begin + frame_of(r);
        const BusMessage m = TraceAt(t, index);
        const std::optional<BusMessage> prev = FilePrev(c.app, index, m);
        ImGui::TableNextRow();
        PushRowColor(c, m, 1.0f);
        YankRow(c, static_cast<int>(r));
        IndexCell(c, index - t.begin + 1);
        NavRow(c, static_cast<int>(r));
        FrameCells(c, m, prev ? prev->ts_ns : 0, prev ? &*prev : nullptr, 1.0f);
        ImGui::PopStyleColor();
    }
    ImGui::EndTable();
    YankFinish(c);
    FileScrollbar(s, n, page, bar_w);
}

const char* MetadataAbbrev(std::string_view name)
{
    if (name == "Priority") return "P";
    if (name == "Reserved") return "R";
    if (name == "Data Page") return "DP";
    if (name == "PDU Format") return "PF";
    if (name == "PDU Specific") return "PS";
    if (name == "Source Address") return "SA";
    return "";
}

// ISO-TP frame kind of a raw UDS frame (child rows of a protocol message).
void AppendTpName(std::string& out, const BusMessage& m)
{
    const uint8_t pci = m.len > 0 ? m.data[0] : 0;
    switch (pci >> 4)
    {
    case 0x0: out += "[tp] Single Frame"; break;
    case 0x1: out += "[tp] First Frame"; break;
    case 0x2: std::format_to(std::back_inserter(out), "[tp] Consecutive Frame (SN: {})", pci & 0x0F); break;
    case 0x3: out += "[tp] Flow Control"; break;
    default: break;
    }
}

void ProtoCells(Ctx& c, const ProtoRow& row)
{
    const ProtocolMessage& pm = row.msg;
    const BusMessage* f = pm.raw_frames.empty() ? nullptr : &pm.raw_frames.front();
    const bool n2k = IsProtocol(pm, "N2K");
    const bool j1939 = n2k || IsProtocol(pm, "J1939"); // NMEA 2000 has J1939 ids
    std::string& b = c.buf;
    b.clear();
    AppendTime(b, c.s.ts_mode, pm.ts_ns, row.prev_ts_ns, c.s.first_ts_ns);
    Cell(kColTime, b);
    if (f != nullptr)
    {
        Cell(kColChannel, IfaceName(c.app, f->iface));
        Cell(kColDirection, HasFlag(*f, bus_flag::kTx) ? "TX" : "RX");
    }
    Cell(kColType, n2k ? (pm.raw_frames.size() > 1 ? "Fast" : "Single") : j1939 ? (((pm.id >> 8) & 0xFF) < 240 ? "PDU1" : "PDU2") : "UDS");
    b.clear();
    const uint32_t raw_id = f != nullptr ? f->id : 0;
    if (n2k)
    {
        std::format_to(std::back_inserter(b), "0x{:X} (PGN:{})", raw_id, pm.id); // NMEA 2000 PGNs are decimal
    }
    else if (j1939)
    {
        std::format_to(std::back_inserter(b), "0x{:X} (PGN:{:X})", raw_id, pm.id);
    }
    else
    {
        std::format_to(std::back_inserter(b), "0x{:X} (SID:{:02X})", raw_id, pm.id);
    }
    Cell(kColId, b);
    if (!j1939)
    {
        Cell(kColSender, pm.type == MessageType::kRequest ? "Tester" : "ECU");
    }
    Cell(kColName, pm.name);
    b.clear();
    std::format_to(std::back_inserter(b), "{}", pm.payload.size());
    Cell(kColDlc, b);
    b.clear();
    if (c.s.decimal)
    {
        AppendDecBytes(b, pm.payload);
    }
    else
    {
        AppendBytes(b, pm.payload, c.s.ascii);
    }
    DataCell(c, b, 0, 1.0f);
    Cell(kColComment, pm.description);
}

ImVec4 ProtoColor(const Ctx& c, const ProtocolMessage& pm)
{
    switch (pm.type)
    {
    case MessageType::kRequest: return c.colors.request;
    case MessageType::kPositiveResponse: return c.colors.positive;
    case MessageType::kNegativeResponse: return c.colors.negative;
    default: return c.colors.text;
    }
}

void DrawProtoRolling(Ctx& c, ProtoView& v, float px)
{
    if (!BeginTable("##proto_rolling", px, false, c.s.decimal))
    {
        return;
    }
    TableNav(c, static_cast<int>(v.visible.size()), true);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(v.visible.size()));
    if (c.s.nav_scroll && c.s.selected >= 0)
    {
        clipper.IncludeItemByIndex(c.s.selected);
    }
    while (clipper.Step())
    {
        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
        {
            const ProtoRow& row = v.rolling[v.visible[static_cast<std::size_t>(r)]];
            ImGui::TableNextRow();
            ImGui::PushStyleColor(ImGuiCol_Text, ProtoColor(c, row.msg));
            YankRow(c, r);
            IndexCell(c, row.order);
            NavRow(c, r);
            ProtoCells(c, row);
            ImGui::PopStyleColor();
        }
    }
    Autoscroll(c);
    ImGui::EndTable();
    YankFinish(c);
}

// Aggregated protocol rows (one per UDS id/SID or J1939 PGN/SA) with metadata and raw frames
// as children.
void DrawProtoAggregated(Ctx& c, ProtoView& v, float px)
{
    if (!BeginTable("##proto_agg", px, false, c.s.decimal))
    {
        return;
    }
    int shown = 0; // rows passing the filter; the row count for TableNav after the loop
    for (std::size_t i = 0; i < v.aggregated.size(); ++i)
    {
        const ProtoRow& row = v.aggregated[i];
        const ProtocolMessage& pm = row.msg;
        if (!ProtoAccepts(c.s, c.app, pm))
        {
            continue;
        }
        ImGui::TableNextRow();
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_Text, ProtoColor(c, pm));
        YankRow(c, shown);
        const bool open = TreeIndexCell(c, row.order, !pm.metadata.empty() || !pm.raw_frames.empty(), row.order);
        NavRow(c, shown++);
        ProtoCells(c, row);
        ImGui::PopStyleColor();
        if (open)
        {
            for (const auto& [name, value] : pm.metadata)
            {
                ChildRow();
                Cell(kColType, MetadataAbbrev(name));
                Cell(kColName, name);
                c.buf.clear();
                std::format_to(std::back_inserter(c.buf), "{}", value);
                DataCell(c, c.buf, 0, 1.0f);
            }
            const bool uds = IsProtocol(pm, "uds");
            int64_t prev_ts = pm.ts_ns;
            for (const BusMessage& f : pm.raw_frames)
            {
                ChildRow();
                PushRowColor(c, f, 1.0f);
                c.name_buf.clear();
                if (uds)
                {
                    AppendTpName(c.name_buf, f);
                }
                FrameCells(c, f, prev_ts, nullptr, 1.0f, c.name_buf);
                prev_ts = f.ts_ns;
                ImGui::PopStyleColor();
            }
        }
        ImGui::PopID();
    }
    TableNav(c, shown, false); // a move shows (and scrolls) from the next frame
    ImGui::EndTable();
    YankFinish(c);
}

void DrawFilterPopup(Ctx& c)
{
    if (!ImGui::BeginPopup("##trace_filter"))
    {
        return;
    }
    TraceFilter& f = c.s.filter;
    bool changed = ImGui::Checkbox("Show TX", &f.show_tx);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Show RX", &f.show_rx);

    ImGui::SeparatorText("Interfaces");
    for (const uint16_t i : TraceFilterIfaces(c.s, c.app))
    {
        const Iface& iface = c.app.ifaces[i];
        bool shown = !f.hidden_ifaces.contains(i);
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::Checkbox(iface.info.name.c_str(), &shown))
        {
            if (shown)
            {
                f.hidden_ifaces.erase(i);
            }
            else
            {
                f.hidden_ifaces.insert(i);
            }
            changed = true;
        }
        ImGui::PopID();
    }

    // Nodes: the senders (DBC) / publishers (LDF) of the frames seen so far.
    std::set<std::string_view> nodes;
    for (const AggRow& row : c.s.agg)
    {
        if (const std::string_view sender = MakeDbText(c.app, row.last).sender; !sender.empty())
        {
            nodes.insert(sender);
        }
    }
    if (!nodes.empty())
    {
        ImGui::SeparatorText("Nodes");
        for (const std::string_view node : nodes)
        {
            bool shown = !f.hidden_nodes.contains(node);
            ImGui::PushID(node.data(), node.data() + node.size());
            if (ImGui::Checkbox(std::string(node).c_str(), &shown))
            {
                if (shown)
                {
                    f.hidden_nodes.erase(f.hidden_nodes.find(node));
                }
                else
                {
                    f.hidden_nodes.emplace(node);
                }
                changed = true;
            }
            ImGui::PopID();
        }
    }

    // ponytail: lists the ids seen in this trace, not every DBC/LDF message. Merge the setup's messages in if wanted.
    ImGui::SeparatorText("Messages");
    std::set<std::pair<bool, uint32_t>> seen; // (LIN, id)
    for (const AggRow& row : c.s.agg)
    {
        if (!IsErrorFrame(row.last) || row.last.type == BusType::kLin)
        {
            seen.emplace(row.last.type == BusType::kLin, row.last.type == BusType::kLin ? row.last.id : CanId(row.last));
        }
    }
    const bool show_all = ImGui::Button("Show all");
    ImGui::SameLine();
    const bool hide_all = ImGui::Button("Hide all");
    if (show_all || hide_all)
    {
        f.hidden_ids.clear();
        f.hidden_lin_ids.clear();
        if (show_all)
        {
            f.hidden_nodes.clear();
        }
        for (const auto& [lin, id] : seen)
        {
            if (hide_all)
            {
                (lin ? f.hidden_lin_ids : f.hidden_ids).insert(id);
            }
        }
        changed = true;
    }
    const float px = ImGui::GetFontSize() / 15.0f;
    if (ImGui::BeginChild("##ids", ImVec2(320.0f * px, std::min(300.0f * px, (static_cast<float>(seen.size()) + 1.0f) * ImGui::GetFrameHeightWithSpacing())),
                          ImGuiChildFlags_Borders))
    {
        for (const auto& [lin, id] : seen)
        {
            auto& hidden = lin ? f.hidden_lin_ids : f.hidden_ids;
            bool shown = !hidden.contains(id);
            BusMessage probe{.id = id, .flags = id > kCanIdMaskStandard ? bus_flag::kExtended : uint16_t{0},
                             .type = lin ? BusType::kLin : BusType::kCan};
            c.buf.clear();
            AppendId(c.buf, probe);
            if (const DbText db = MakeDbText(c.app, probe); !db.name.empty())
            {
                c.buf += "  ";
                c.buf += db.name;
            }
            c.buf += lin ? "  (LIN)" : "";
            ImGui::PushID(static_cast<int>(id | (lin ? 0x80000000u : 0u)));
            if (ImGui::Checkbox(c.buf.c_str(), &shown))
            {
                if (shown)
                {
                    hidden.erase(id);
                }
                else
                {
                    hidden.insert(id);
                }
                changed = true;
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (changed)
    {
        c.s.filter_dirty = true;
    }
    ImGui::EndPopup();
}

void DrawDbcSelector(Ctx& c)
{
    TraceWindowState& s = c.s;
    if (const auto paths = FileDialogDraw(s.dbc_dialog); !paths.empty())
    {
        s.dbc_paths = paths;
    }
    if (s.dbc_paths.empty())
    {
        return;
    }
    std::vector<int> networks;
    for (std::size_t i = 0; i < c.app.setup.networks.size(); ++i)
    {
        const SetupNetwork& net = c.app.setup.networks[i];
        if (net.interfaces.empty() || std::ranges::any_of(net.interfaces, [](const SetupInterface& intf)
            { return intf.bus_type == BusType::kCan; }))
        {
            networks.push_back(static_cast<int>(i));
        }
    }
    const auto load = [&](int network)
    {
        TraceWindowAddDatabases(c.app, network, s.dbc_paths);
        s.dbc_paths.clear();
    };
    if (networks.size() <= 1)
    {
        load(networks.empty() ? -1 : networks.front());
        return;
    }
    ImGui::OpenPopup("Choose CAN network for DBC");
    if (ImGui::BeginPopupModal("Choose CAN network for DBC", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextUnformatted("Load the selected DBC files into:");
        for (const int network : networks)
        {
            ImGui::PushID(network);
            if (ImGui::Selectable(c.app.setup.networks[static_cast<std::size_t>(network)].name.c_str()))
            {
                load(network);
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        if (ImGui::Button("Cancel"))
        {
            s.dbc_paths.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void DrawToolbar(Ctx& c, float px)
{
    TraceWindowState& s = c.s;
    TraceViewMode& mode = s.modes[static_cast<int>(s.tab)];
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("View");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f * px);
    int m = static_cast<int>(mode);
    if (ImGui::Combo("##view", &m, "Monitor\0Log\0"))
    {
        mode = static_cast<TraceViewMode>(m);
        s.scroll_pending = true;
        s.selected = -1;
    }
    const ImGuiStyle& style = ImGui::GetStyle();
    // Label and combo wrap together when the window gets narrow (T48).
    SameLineOrWrap(ImGui::CalcTextSize("Timestamps").x + style.ItemSpacing.x + 130.0f * px);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Timestamps");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130.0f * px);
    // Combo order of the old window; values are TimestampMode.
    constexpr TimestampMode kTsItems[] = {TimestampMode::kAbsolute, TimestampMode::kAbsoluteUtc, TimestampMode::kRelative,
                                          TimestampMode::kDelta};
    constexpr const char* kTsLabels[] = {"Absolute", "Absolute (UTC)", "Relative", "Delta"};
    const auto cur = std::ranges::find(kTsItems, s.ts_mode) - std::begin(kTsItems);
    if (ImGui::BeginCombo("##timestamps", kTsLabels[cur < 4 ? cur : 0]))
    {
        for (int i = 0; i < 4; ++i)
        {
            if (ImGui::Selectable(kTsLabels[i], i == cur))
            {
                s.ts_mode = kTsItems[i];
            }
        }
        ImGui::EndCombo();
    }
    SameLineOrWrap(ImGui::CalcTextSize("Hex").x + style.FramePadding.x * 2.0f);
    if (ImGui::Button(s.decimal ? "Dec###radix" : "Hex###radix"))
    {
        s.decimal = !s.decimal;
        s.filter_dirty = s.filter_dirty || !s.filter.text.empty(); // the ID text the filter matches changed
    }
    ImGui::SetItemTooltip("Data and ID columns in hex or decimal");
    SameLineOrWrap(ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize("Autoscroll").x);
    ImGui::Checkbox("Autoscroll", &s.autoscroll);
    SameLineOrWrap(IconTextButtonWidth("Clear"));
    CommandButton(c.app, Command::kTraceClear, Icon::kEditClear, "Clear"); // clears the trace, tooltip with Esc
    const float filter_btn = IconTextButtonWidth("Filter") + style.ItemSpacing.x;
    const float dbc_btn = IconTextButtonWidth("DBC") + style.ItemSpacing.x;
    SameLineOrWrap(80.0f * px + filter_btn + dbc_btn);
    ImGui::SetNextItemWidth(std::max(80.0f * px, ImGui::GetContentRegionAvail().x - filter_btn - dbc_btn));
    if (s.focus_filter)
    {
        ImGui::SetKeyboardFocusHere();
        s.focus_filter = false;
    }
    if (ImGui::InputTextWithHint("##filter", "Filter", &s.filter_edit))
    {
        s.filter_edited = std::chrono::steady_clock::now();
    }
    ImGui::SameLine();
    if (IconTextButton("Filter", Icon::kFilter))
    {
        ImGui::OpenPopup("##trace_filter");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!s.dbc_paths.empty());
    if (IconTextButton("DBC", Icon::kDatabase))
    {
        FileDialogOpen(s.dbc_dialog, FileDialogMode::kOpenMultiple, "Load DBC", "", {{"DBC", "*.dbc"}});
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Choose DBC files, or drop them anywhere in this window\n(file drop is experimental: not yet verified on every platform)");
    int pct = -1; // a running refilter (live log) or file view merge (worker)
    if (s.refilter != UINT64_MAX && s.processed > c.app.trace.begin)
    {
        const uint64_t begin = c.app.trace.begin;
        pct = static_cast<int>((std::max(s.refilter, begin) - begin) * 100 / (s.processed - begin));
    }
    else if (s.file_filter_result.valid())
    {
        pct = s.file_filter_total == 0 ? 100 : static_cast<int>(s.file_filter_done.load() * 100 / s.file_filter_total);
    }
    if (pct >= 0)
    {
        SameLineOrWrap(ImGui::CalcTextSize("Filtering... 100 %").x);
        ImGui::TextDisabled("Filtering... %d %%", pct);
    }
    DrawFilterPopup(c);
    DrawDbcSelector(c);
}

} // namespace

void TraceAppendData(std::string& out, const BusMessage& m, bool decimal)
{
    if (IsErrorFrame(m))
    {
        AppendErrorFlags(out, m.errors);
        return;
    }
    if (HasFlag(m, bus_flag::kRtr))
    {
        return; // len is the requested DLC, the frame carries no data
    }
    if (!decimal)
    {
        AppendData(out, m, false);
        return;
    }
    AppendDecBytes(out, std::span(m.data).first(m.len));
}

void TraceAppendId(std::string& out, const BusMessage& m, bool decimal)
{
    if (!decimal || (IsErrorFrame(m) && m.type == BusType::kCan))
    {
        AppendFrameId(out, m);
        return;
    }
    char t[10];
    out.append(t, std::to_chars(t, t + sizeof t, m.type == BusType::kLin ? m.id & 0x3F : CanId(m)).ptr);
}

void TraceAppendSignalValue(std::string& out, const CanDbSignal& sig, uint64_t raw, std::size_t width)
{
    const std::string_view name = CanSignalValueName(sig, raw);
    if (!name.empty() || sig.value_type != SignalValueType::kInteger)
    {
        AppendSignalValue(out, raw, name, CanSignalRawToPhysical(sig, raw), sig.unit,
                            sig.value_type == SignalValueType::kFloat32 && sig.length == 32);
        return;
    }
    const std::string v = CanSignalFormat(sig, CanSignalRawToPhysical(sig, raw));
    out.append(width > v.size() ? width - v.size() : 0, ' ');
    out += v;
    if (!sig.unit.empty())
    {
        out += ' ';
        out += sig.unit;
    }
}

void DrawTraceWindow(App& app, TraceWindowState& s, const WorkspaceTab& tab)
{
    TraceWindowUpdate(s, app);
    const std::string title = WorkspaceWindowName(tab, "Trace");
    if (!ImGui::Begin(title.c_str()))
    {
        ImGui::End();
        return;
    }
    const float px = ImGui::GetFontSize() / 15.0f;
    Ctx c{.app = app,
          .s = s,
          .colors = ThemeColors(),
          .now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count()};
    DrawToolbar(c, px);
    if (s.clears != app.trace.clears || s.setup_gen != app.setup.generation)
    {
        // Clear and DBC loading run mid-draw: refresh invalidated rows before drawing the table.
        TraceWindowUpdate(s, app);
    }
    if (ImGui::BeginTabBar("##trace_tabs"))
    {
        for (int i = 0; i < static_cast<int>(TraceTab::kCount); ++i)
        {
            if (i == static_cast<int>(TraceTab::kN2k) && !app.settings.n2k)
            {
                continue; // Settings > NMEA 2000 off
            }
            if (!ImGui::BeginTabItem(kTabLabels[i], nullptr, i == s.tab_goto ? ImGuiTabItemFlags_SetSelected : 0))
            {
                continue;
            }
            if (s.tab != static_cast<TraceTab>(i))
            {
                s.tab = static_cast<TraceTab>(i);
                s.scroll_pending = true;
                if (s.tab_goto != i || !s.nav_scroll)
                {
                    s.selected = -1; // a goto (Value Search hit) selected the row it lands on: kept
                }
                s.tab_goto = -1;
            }
            const bool rolling = s.modes[i] == TraceViewMode::kRolling;
            ImGui::PushID(i);
            switch (s.tab)
            {
            case TraceTab::kMonitor:
                if (rolling && !app.trace.file.empty())
                {
                    DrawFileRolling(c, px);
                }
                else
                {
                    rolling ? DrawMonitorRolling(c, px) : DrawMonitorAggregated(c, px);
                }
                break;
            case TraceTab::kUds: rolling ? DrawProtoRolling(c, s.uds, px) : DrawProtoAggregated(c, s.uds, px); break;
            case TraceTab::kJ1939: rolling ? DrawProtoRolling(c, s.j1939, px) : DrawProtoAggregated(c, s.j1939, px); break;
            default: rolling ? DrawProtoRolling(c, s.n2k, px) : DrawProtoAggregated(c, s.n2k, px); break;
            }
            ImGui::PopID();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    VimYankMenu(s.vim, s.yank_items);
    s.scroll_pending = false;
    ImGui::End();
}

namespace
{

constexpr const char* kViewAttrs[] = {"monitor-view", "uds-view", "j1939-view", "n2k-view"};

} // namespace

void TraceWindowSaveXml(const TraceWindowState& s, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    for (int i = 0; i < static_cast<int>(TraceTab::kCount); ++i)
    {
        el.append_attribute(kViewAttrs[i]) = s.modes[i] == TraceViewMode::kRolling ? "log" : "monitor";
    }
    el.append_attribute("timestamps") = static_cast<int>(s.ts_mode);
    el.append_attribute("decimal") = s.decimal;
    el.append_attribute("filter") = s.filter.text.c_str();
    el.append_attribute("show-tx") = s.filter.show_tx;
    el.append_attribute("show-rx") = s.filter.show_rx;
    for (const uint16_t i : s.filter.hidden_ifaces)
    {
        if (i < ifaces.size() && ifaces[i].ops != nullptr)
        {
            pugi::xml_node h = el.append_child("hidden-interface");
            h.append_attribute("driver") = ifaces[i].ops->name;
            h.append_attribute("interface") = ifaces[i].info.name.c_str();
        }
    }
    for (const std::string& node : s.filter.hidden_nodes)
    {
        el.append_child("hidden-node").append_attribute("name") = node.c_str();
    }
}

void TraceWindowLoadXml(TraceWindowState& s, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    for (int i = 0; i < static_cast<int>(TraceTab::kCount); ++i)
    {
        if (const pugi::xml_attribute a = el.attribute(kViewAttrs[i]); a)
        {
            s.modes[i] = std::string_view(a.as_string()) == "log" ? TraceViewMode::kRolling : TraceViewMode::kAggregated;
        }
    }
    const int ts = el.attribute("timestamps").as_int(static_cast<int>(s.ts_mode));
    if (ts >= 0 && ts <= static_cast<int>(TimestampMode::kAbsoluteUtc))
    {
        s.ts_mode = static_cast<TimestampMode>(ts);
    }
    s.decimal = el.attribute("decimal").as_bool(s.decimal);
    s.filter.text = el.attribute("filter").as_string();
    s.filter_edit = s.filter.text;
    s.filter.show_tx = el.attribute("show-tx").as_bool(true);
    s.filter.show_rx = el.attribute("show-rx").as_bool(true);
    s.filter.hidden_ifaces.clear();
    for (const pugi::xml_node h : el.children("hidden-interface"))
    {
        if (const int i = IfacesFind(ifaces, h.attribute("driver").as_string(), h.attribute("interface").as_string()); i >= 0)
        {
            s.filter.hidden_ifaces.insert(static_cast<uint16_t>(i));
        }
    }
    s.filter.hidden_nodes.clear();
    for (const pugi::xml_node h : el.children("hidden-node"))
    {
        s.filter.hidden_nodes.emplace(h.attribute("name").as_string());
    }
    s.filter_dirty = true;
}

int64_t TraceWriteCsv(const App& app, const std::string& path)
{
    std::ofstream out(std::filesystem::path(path), std::ios::binary);
    if (!out)
    {
        return -1;
    }
    const auto quoted = [](std::string_view v) -> std::string
    {
        if (v.find_first_of(",\"\n") == std::string_view::npos)
        {
            return std::string(v);
        }
        std::string q = "\"";
        for (const char ch : v)
        {
            q += ch;
            if (ch == '"')
            {
                q += '"';
            }
        }
        return q + '"';
    };
    out << "time,utc,channel,dir,type,id,sender,name,dlc,data,signals,comment\n";
    const uint64_t n = TraceSize(app.trace);
    const int64_t first_ts = n > 0 ? TraceAt(app.trace, 0).ts_ns : 0;
    std::string b;
    std::string line;
    for (uint64_t i = 0; i < n; ++i)
    {
        const BusMessage m = TraceAt(app.trace, i);
        const DbText db = MakeDbText(app, m);
        line.clear();
        std::format_to(std::back_inserter(line), "{:.6f},", static_cast<double>(m.ts_ns - first_ts) * 1e-9);
        {
            using namespace std::chrono;
            std::format_to(std::back_inserter(line), "{:%Y-%m-%d %H:%M:%S},",
                           floor<milliseconds>(sys_time<nanoseconds>(nanoseconds(m.ts_ns))));
        }
        line += quoted(IfaceName(app, m.iface));
        line += HasFlag(m, bus_flag::kTx) ? ",TX," : ",RX,";
        AppendType(line, m);
        line += ',';
        TraceAppendId(line, m, false);
        line += ',';
        line += quoted(db.sender);
        line += ',';
        line += quoted(db.name);
        std::format_to(std::back_inserter(line), ",{},", m.len);
        b.clear();
        TraceAppendData(b, m, false);
        line += b;
        line += ',';
        b.clear();
        AppendSignals(b, app, m);
        line += quoted(b);
        line += ',';
        line += quoted(db.comment.substr(0, db.comment.find('\n')));
        line += '\n';
        out << line;
    }
    return static_cast<int64_t>(n);
}
