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
uint64_t DeltaKey(const BusMessage& message) noexcept
{
    return static_cast<uint64_t>(message.iface) << 33 | static_cast<uint64_t>(!HasFlag(message, bus_flag::kTx)) << 32
           | static_cast<uint64_t>(HasFlag(message, bus_flag::kExtended)) << 31
           | static_cast<uint64_t>(message.type) << 29 | (message.id & kCanIdMaskExtended);
}

// AggregatedTraceViewModel::makeUniqueKey: error frames (id 0) stay apart from a real 0x000.
uint64_t AggKey(const BusMessage& message) noexcept
{
    return static_cast<uint64_t>(!HasFlag(message, bus_flag::kTx)) << 63 | static_cast<uint64_t>(IsErrorFrame(message)) << 62
           | static_cast<uint64_t>(message.iface) << 32 | static_cast<uint64_t>(message.type) << 30
           | (static_cast<uint64_t>(message.id) & 0x3FFFFFFFull);
}

bool IsProtocol(const ProtocolMessage& protocol_message, std::string_view name)
{
    return Iequals(protocol_message.protocol, name);
}

uint64_t ProtoAggKey(const ProtocolMessage& protocol_message)
{
    const BusMessage* message = protocol_message.raw_frames.empty() ? nullptr : &protocol_message.raw_frames.front();
    const uint64_t iface = message != nullptr ? message->iface : 0;
    if (IsProtocol(protocol_message, "J1939") || IsProtocol(protocol_message, "N2K"))
    {
        const auto source_address = protocol_message.metadata.find("Source Address");
        return iface << 32 | static_cast<uint64_t>(protocol_message.id) << 8 | (source_address != protocol_message.metadata.end() ? source_address->second & 0xFF : 0);
    }
    return iface << 48 | static_cast<uint64_t>(message != nullptr ? message->id : 0) << 16 | (protocol_message.id & 0xFFFF);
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

void AppendType(std::string& out, const BusMessage& message)
{
    if (message.type == BusType::kLin)
    {
        out += HasFlag(message, bus_flag::kLinSleep) ? "LIN.SLP" : HasFlag(message, bus_flag::kLinWakeup) ? "LIN.WUP" : "LIN";
        return;
    }
    if (IsErrorFrame(message))
    {
        out += "ERR";
        return;
    }
    out += HasFlag(message, bus_flag::kFd) ? "FD." : "";
    out += HasFlag(message, bus_flag::kExtended) ? "EXT" : "STD";
    out += HasFlag(message, bus_flag::kRtr) ? ".RTR" : "";
    out += HasFlag(message, bus_flag::kBrs) ? ".BRS" : "";
}

// A CAN error frame carries error classes instead of an id; a LIN error frame is a real frame.
void AppendFrameId(std::string& out, const BusMessage& message)
{
    if (IsErrorFrame(message) && message.type == BusType::kCan)
    {
        out += '-';
        return;
    }
    AppendId(out, message);
}

// Decimal bytes "18 171 0", separated like append_bytes' hex.
void AppendDecBytes(std::string& out, std::span<const uint8_t> bytes)
{
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        char digits[3];
        out.append(i > 0 ? " " : "");
        out.append(digits, std::to_chars(digits, digits + sizeof digits, bytes[i]).ptr);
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
        const LinFrame* frame = SetupFindLinFrame(app.setup, m);
        return frame != nullptr ? DbText{.name = frame->name, .sender = frame->publisher} : DbText{};
    }
    const CanDbMessage* message = SetupFindCanMessage(app.setup, m);
    return message != nullptr ? DbText{.name = message->name, .sender = message->sender, .comment = message->comment} : DbText{};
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

bool DialogAccepts(const TraceFilter& trace_filter, const BusMessage& message)
{
    if (HasFlag(message, bus_flag::kTx) ? !trace_filter.show_tx : !trace_filter.show_rx)
    {
        return false;
    }
    if (message.type == BusType::kLin ? trace_filter.hidden_lin_ids.contains(message.id) : trace_filter.hidden_ids.contains(CanId(message)))
    {
        return false;
    }
    return !trace_filter.hidden_ifaces.contains(message.iface);
}

// Filter > Nodes: frames whose DBC sender / LDF publisher is unticked are hidden.
bool NodeAccepts(const TraceFilter& trace_filter, const App& app, const BusMessage& message)
{
    return trace_filter.hidden_nodes.empty() || !trace_filter.hidden_nodes.contains(MakeDbText(app, message).sender);
}

// Columns the old TraceFilterModel searched: ID (as shown: hex or decimal), name, channel, sender, type.
bool TextMatches(const App& app, std::string_view text, const BusMessage& message, bool decimal)
{
    static std::string buf; // main thread only
    buf.clear();
    TraceAppendId(buf, message, decimal);
    buf += '\n';
    AppendType(buf, message);
    const DbText db = MakeDbText(app, message);
    return Icontains(buf, text) || SmartContains(db.name, text) || SmartContains(db.sender, text)
           || SmartContains(IfaceName(app, message.iface), text);
}

bool ProtoAccepts(const TraceWindowState& trace_window, const App& app, const ProtocolMessage& protocol_message)
{
    if (protocol_message.raw_frames.empty())
    {
        return trace_window.filter.text.empty();
    }
    const BusMessage& message = protocol_message.raw_frames.front();
    return DialogAccepts(trace_window.filter, message) && NodeAccepts(trace_window.filter, app, message)
           && (trace_window.filter.text.empty() || SmartContains(protocol_message.name, trace_window.filter.text) || TextMatches(app, trace_window.filter.text, message, trace_window.decimal));
}

// --- model update -------------------------------------------------------------------------

void MonitorAdd(TraceWindowState& trace_window, const App& app, uint64_t index)
{
    const BusMessage& message = TraceAt(app.trace, index);
    auto [it, inserted] = trace_window.last_by_key.try_emplace(DeltaKey(message), index);
    const uint64_t prev = inserted ? UINT64_MAX : std::exchange(it->second, index);
    if (TraceFilterAccepts(trace_window, app, message))
    {
        trace_window.rolling.push_back({.index = index, .prev = prev});
        trace_window.scroll_pending = true;
    }
}

void ProtoRebuildVisible(const TraceWindowState& trace_window, const App& app, ProtoView& proto_view)
{
    proto_view.visible.clear();
    for (uint32_t i = 0; i < proto_view.rolling.size(); ++i)
    {
        if (ProtoAccepts(trace_window, app, proto_view.rolling[i].msg))
        {
            proto_view.visible.push_back(i);
        }
    }
}

void ProtoAdd(TraceWindowState& trace_window, const App& app, ProtoView& proto_view, ProtocolMessage&& protocol_message)
{
    ProtoRow row{.order = proto_view.next_order++};
    const uint64_t dkey = protocol_message.raw_frames.empty() ? 0 : DeltaKey(protocol_message.raw_frames.front());
    auto [ts_it, first] = proto_view.last_ts.try_emplace(dkey, protocol_message.ts_ns);
    row.prev_ts_ns = first ? 0 : std::exchange(ts_it->second, protocol_message.ts_ns);
    row.msg = std::move(protocol_message);

    auto [agg_it, inserted] = proto_view.agg_index.try_emplace(ProtoAggKey(row.msg), static_cast<uint32_t>(proto_view.aggregated.size()));
    if (inserted)
    {
        proto_view.aggregated.push_back(row);
    }
    else
    {
        ProtoRow& proto_row = proto_view.aggregated[agg_it->second];
        proto_row.prev_ts_ns = proto_row.msg.ts_ns;
        proto_row.msg = row.msg;
    }

    proto_view.rolling.push_back(std::move(row));
    if (ProtoAccepts(trace_window, app, proto_view.rolling.back().msg))
    {
        proto_view.visible.push_back(static_cast<uint32_t>(proto_view.rolling.size() - 1));
        trace_window.scroll_pending = true;
    }
    if (proto_view.rolling.size() > trace_window.max_proto_rows)
    {
        proto_view.rolling.erase(proto_view.rolling.begin(), proto_view.rolling.begin() + static_cast<std::ptrdiff_t>(trace_window.max_proto_rows / 5));
        ProtoRebuildVisible(trace_window, app, proto_view);
    }
}

void ProcessFrame(TraceWindowState& trace_window, const App& app, uint64_t index)
{
    const BusMessage& message = TraceAt(app.trace, index);
    if (trace_window.first_ts_ns == 0)
    {
        trace_window.first_ts_ns = message.ts_ns;
    }
    MonitorAdd(trace_window, app, index);

    auto [it, inserted] = trace_window.agg_index.try_emplace(AggKey(message), static_cast<uint32_t>(trace_window.agg.size()));
    if (inserted)
    {
        trace_window.agg.push_back({.last = message, .order = static_cast<uint32_t>(trace_window.agg.size() + 1)});
        trace_window.agg_dirty = true;
    }
    else
    {
        AggRow& row = trace_window.agg[it->second];
        row.prev = row.last;
        row.last = message;
        row.has_prev = true;
        ++row.count;
        if (message.ts_ns >= row.prev.ts_ns && (row.prev.ts_ns >= trace_window.cycle_cut_ns || message.ts_ns < trace_window.cycle_cut_ns)) // not across a stop
        {
            CycleStatsAdd(row.cycle, message.ts_ns - row.prev.ts_ns);
        }
    }

    ProtocolMessage protocol_message;
    trace_window.decoder.uds.addr_ext = app.settings.uds_addr_ext; // cheap; survives ProtocolReset
    if (ProtocolDecode(trace_window.decoder, message, protocol_message) == DecodeStatus::kCompleted)
    {
        if (IsProtocol(protocol_message, "uds"))
        {
            ProtoAdd(trace_window, app, trace_window.uds, std::move(protocol_message));
        }
        else if (IsProtocol(protocol_message, "J1939"))
        {
            ProtoAdd(trace_window, app, trace_window.j1939, std::move(protocol_message));
        }
    }
    // NMEA 2000 runs on J1939: the same frame also goes to the N2K tab.
    if (ProtocolMessage n2k; app.settings.n2k && N2kDecode(trace_window.decoder.n2k, message, n2k) == DecodeStatus::kCompleted)
    {
        ProtoAdd(trace_window, app, trace_window.n2k, std::move(n2k));
    }
}

void ResetViews(TraceWindowState& trace_window, uint64_t begin)
{
    trace_window.processed = begin;
    trace_window.index_base = begin;
    trace_window.first_ts_ns = 0;
    trace_window.rolling.clear();
    trace_window.last_by_key.clear();
    trace_window.agg.clear();
    trace_window.agg_index.clear();
    trace_window.agg_order.clear();
    trace_window.agg_dirty = true;
    ProtocolReset(trace_window.decoder);
    trace_window.uds = {};
    trace_window.j1939 = {};
    trace_window.n2k = {};
}

// Any filter set (text, TX/RX, hidden ids or interfaces)?
bool TraceFilterActive(const TraceFilter& trace_filter) noexcept
{
    return !trace_filter.text.empty() || !trace_filter.show_tx || !trace_filter.show_rx || !trace_filter.hidden_ids.empty() || !trace_filter.hidden_lin_ids.empty()
           || !trace_filter.hidden_ifaces.empty() || !trace_filter.hidden_nodes.empty();
}

// File view: one aggregated row per (channel, id) of the cache index, with its last two frames and
// the cycle stats the build summed up (the median window from the tail of the row's frame list).
// Indexing the whole file through ProcessFrame would take seconds.
void FileViewAgg(TraceWindowState& trace_window, const App& app)
{
    const Trace& t = app.trace;
    trace_window.first_ts_ns = TraceAt(t, t.begin).ts_ns;
    if (app.trace_file == nullptr)
    {
        return;
    }
    const FrameCache& cache = *app.trace_file;
    for (const FrameCacheRow& r : cache.rows)
    {
        AggRow row{.last = FrameCacheFrame(cache, cache.row_frames[r.first + r.count - 1]), .order = static_cast<uint32_t>(trace_window.agg.size() + 1), .count = r.count};
        if (r.count > 1)
        {
            row.prev = FrameCacheFrame(cache, cache.row_frames[r.first + r.count - 2]);
            row.has_prev = true;
            row.cycle = {.min_ns = r.cycle_min_ns, .max_ns = r.cycle_max_ns, .sum_ns = r.cycle_sum_ns, .count = r.count - 1};
            const uint64_t recent_count = std::min<uint64_t>(row.cycle.count, CycleStats::kWindow);
            for (uint64_t j = 0, k = r.first + r.count - recent_count; j < recent_count; ++j, ++k)
            {
                row.cycle.recent[j] = cache.recs[cache.row_frames[k]].ts_ns - cache.recs[cache.row_frames[k - 1]].ts_ns;
            }
        }
        trace_window.agg_index.try_emplace(AggKey(row.last), static_cast<uint32_t>(trace_window.agg.size()));
        trace_window.agg.push_back(row);
    }
    trace_window.agg_dirty = true;
}

// Drops the filtered list of a file view and a merge still running for it (stopped and joined).
void FileFilterCancel(TraceWindowState& trace_window)
{
    trace_window.file_filtered.clear();
    trace_window.file_filter_result = {};
    trace_window.file_filter_worker = {};
}

// File view with a filter: the accepted frames in time order, from the cache's per-id index. The
// filter looks at id, name, sender, channel and type, all fixed per (channel, id) row, so each row
// is decided once (here) and the accepted rows' frame lists are merged on a worker (~1 s per 100M
// frames); only the direction is per frame. 4 bytes per accepted frame and no pass over the file.
void FileViewFilter(TraceWindowState& trace_window, const App& app)
{
    FileFilterCancel(trace_window);
    if (app.trace_file == nullptr)
    {
        return;
    }
    const FrameCache& c = *app.trace_file;
    std::vector<std::span<const uint32_t>> lists;
    std::size_t total = 0;
    for (const FrameCacheRow& row : c.rows)
    {
        BusMessage message = FrameCacheFrame(c, c.row_frames[row.first]);
        message.flags = static_cast<uint16_t>((message.flags & ~bus_flag::kTx) | (trace_window.filter.show_rx ? 0 : bus_flag::kTx));
        if (TraceFilterAccepts(trace_window, app, message))
        {
            lists.push_back(c.row_frames.subspan(row.first, row.count));
            total += row.count;
        }
    }
    trace_window.file_filter_total = total;
    trace_window.file_filter_done = 0;
    // The spans point into the mapping, kept alive by the captured cache. A newer filter stops
    // this merge (checked every 1M frames) and its partial list is dropped.
    std::packaged_task<std::vector<uint32_t>(std::stop_token)> merge(
        [cache = app.trace_file, lists = std::move(lists), total, show_tx = trace_window.filter.show_tx, show_rx = trace_window.filter.show_rx,
         done = &trace_window.file_filter_done, wake = app.tasks.wake](const std::stop_token& stop) -> std::vector<uint32_t>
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
                const auto [frame, list_index] = heap.top();
                heap.pop();
                if (!by_direction || ((cache->recs[frame].flags & bus_flag::kTx) != 0 ? show_tx : show_rx))
                {
                    out.push_back(frame);
                }
                if (next[list_index] < lists[list_index].size())
                {
                    heap.emplace(lists[list_index][next[list_index]++], list_index);
                }
            }
            done->store(total);
            if (wake != nullptr)
            {
                wake(); // the next frame's TraceWindowUpdate takes the list
            }
            return out;
        });
    trace_window.file_filter_result = merge.get_future();
    trace_window.file_filter_worker = std::jthread(std::move(merge));
}

} // namespace

void TraceWindowSelectFrame(TraceWindowState& trace_window, const Trace& trace, uint64_t index, uint64_t context_rows)
{
    trace_window.tab_goto = static_cast<int>(TraceTab::kMonitor);
    trace_window.autoscroll = false;
    if (!trace.file.empty())
    {
        // The Log's position, also behind the aggregated view: the graph follows it, and a
        // switch to the Log view lands on the frame.
        TraceWindowGoto(trace_window, trace, index - trace.begin, context_rows);
    }
    if (trace_window.modes[static_cast<int>(TraceTab::kMonitor)] == TraceViewMode::kAggregated)
    {
        // The aggregated row of this frame's id, where it is in the sorted display order (a row
        // the filter hides is left alone).
        const auto it = trace_window.agg_index.find(AggKey(TraceAt(trace, index)));
        const auto pos = it != trace_window.agg_index.end() ? std::ranges::find(trace_window.agg_order, it->second) : trace_window.agg_order.end();
        if (pos != trace_window.agg_order.end())
        {
            trace_window.selected = static_cast<int>(pos - trace_window.agg_order.begin());
            trace_window.nav_scroll = true;
        }
        return;
    }
    if (!trace.file.empty())
    {
        return;
    }
    const auto it = std::ranges::lower_bound(trace_window.rolling, index, {}, &TraceRow::index);
    trace_window.selected = static_cast<int>(it - trace_window.rolling.begin());
    trace_window.nav_scroll = true;
}

void TraceWindowGoto(TraceWindowState& trace_window, const Trace& trace, uint64_t file_index, uint64_t context_rows)
{
    const bool filtered = !trace_window.file_filtered.empty();
    const uint64_t row_count = filtered ? trace_window.file_filtered.size() : trace.file.size();
    uint64_t row = filtered ? static_cast<uint64_t>(std::ranges::lower_bound(trace_window.file_filtered, static_cast<uint32_t>(file_index))
                                                     - trace_window.file_filtered.begin())
                            : file_index;
    row = std::min(row, row_count > 0 ? row_count - 1 : 0);
    if (trace_window.modes[static_cast<int>(TraceTab::kMonitor)] == TraceViewMode::kRolling)
    {
        trace_window.selected = static_cast<int>(std::min<uint64_t>(row, INT32_MAX)); // a Log row; the aggregated view has its own
    }
    trace_window.file_top = row > context_rows ? row - context_rows : 0;
    trace_window.autoscroll = false;
}

void CycleStatsAdd(CycleStats& cycle_stats, int64_t cycle_ns) noexcept
{
    cycle_stats.recent[cycle_stats.count % CycleStats::kWindow] = cycle_ns;
    cycle_stats.min_ns = std::min(cycle_stats.min_ns, cycle_ns);
    cycle_stats.max_ns = std::max(cycle_stats.max_ns, cycle_ns);
    cycle_stats.sum_ns += cycle_ns;
    ++cycle_stats.count;
}

double CycleStatsMedian(const CycleStats& cycle_stats)
{
    const std::size_t sample_count = std::min<uint64_t>(cycle_stats.count, CycleStats::kWindow);
    if (sample_count == 0)
    {
        return 0.0;
    }
    std::array<int64_t, CycleStats::kWindow> samples = cycle_stats.recent;
    const auto first = samples.begin();
    const auto mid = first + static_cast<std::ptrdiff_t>(sample_count / 2);
    std::nth_element(first, mid, first + static_cast<std::ptrdiff_t>(sample_count));
    if (sample_count % 2 != 0)
    {
        return static_cast<double>(*mid);
    }
    return (static_cast<double>(*std::max_element(first, mid)) + static_cast<double>(*mid)) / 2.0;
}

bool TraceFilterAccepts(const TraceWindowState& trace_window, const App& app, const BusMessage& message)
{
    return DialogAccepts(trace_window.filter, message) && NodeAccepts(trace_window.filter, app, message)
           && (trace_window.filter.text.empty() || TextMatches(app, trace_window.filter.text, message, trace_window.decimal));
}

std::vector<uint16_t> TraceFilterIfaces(const TraceWindowState& trace_window, const App& app)
{
    std::vector<uint16_t> out;
    for (const Iface& i : app.ifaces)
    {
        const bool in_setup = i.ops != nullptr && std::ranges::any_of(app.setup.networks, [&i](const SetupNetwork& net)
        {
            return std::ranges::any_of(net.interfaces, [&i](const SetupInterface& setup_interface)
            {
                return setup_interface.enabled && setup_interface.driver == i.ops->name && setup_interface.name == i.info.name;
            });
        });
        if (in_setup || std::ranges::any_of(trace_window.agg, [&i](const AggRow& agg_row) { return agg_row.last.iface == i.index; }))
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

void TraceWindowUpdate(TraceWindowState& trace_window, const App& app)
{
    const Trace& t = app.trace;
    if (trace_window.setup_gen != app.setup.generation)
    {
        trace_window.setup_gen = app.setup.generation;
        trace_window.filter_dirty = true;
    }
    if (trace_window.filter_edited != std::chrono::steady_clock::time_point{}
        && std::chrono::steady_clock::now() - trace_window.filter_edited >= kFilterDebounce)
    {
        trace_window.filter_edited = {};
        trace_window.filter.text = trace_window.filter_edit;
        trace_window.filter_dirty = true;
    }
    if (t.clears != trace_window.clears)
    {
        trace_window.clears = t.clears;
        ResetViews(trace_window, t.begin);
        trace_window.file_top = 0;
    }
    if (trace_window.was_measuring && !app.measuring)
    {
        // Every frame of the stopped measurement is in the trace by now (stop joins the RX threads).
        // ponytail: a stop and restart while this window is not drawn (its tab hidden) is not seen;
        // a measurement counter in App would catch that too.
        trace_window.cycle_cut_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count();
    }
    trace_window.was_measuring = app.measuring;
    if (trace_window.processed < t.begin)
    {
        trace_window.processed = t.begin; // pruned before this window saw it (e.g. its tab was hidden)
    }
    // Pruning drops whole chunks from the front; the rolling rows are sorted by index.
    const auto pruned = std::ranges::lower_bound(trace_window.rolling, t.begin, {}, &TraceRow::index);
    trace_window.rolling.erase(trace_window.rolling.begin(), pruned);

    const bool file_view = !t.file.empty();
    if (trace_window.file_filter_result.valid()
        && (!file_view || trace_window.file_filter_result.wait_for(std::chrono::seconds(0)) == std::future_status::ready))
    {
        // The merge is done (or the file view ended, live frames came in: not wanted any more).
        trace_window.file_filtered = file_view ? trace_window.file_filter_result.get() : std::vector<uint32_t>{};
        trace_window.file_filter_result = {};
        trace_window.file_filter_worker = {};
    }
    if (file_view && trace_window.processed < t.end)
    {
        FileViewAgg(trace_window, app);
        trace_window.processed = t.end;
        trace_window.filter_dirty = true; // the filtered Log of a file view is built by the refilter below
    }
    if (trace_window.filter_dirty)
    {
        trace_window.filter_dirty = false;
        trace_window.rolling.clear();
        trace_window.last_by_key.clear();
        // A file view draws its rows straight from the trace, or from file_filtered (DrawFileRolling).
        trace_window.refilter = file_view ? UINT64_MAX : t.begin;
        FileFilterCancel(trace_window);
        if (file_view && TraceFilterActive(trace_window.filter))
        {
            FileViewFilter(trace_window, app);
        }
        trace_window.agg_dirty = true;
        ProtoRebuildVisible(trace_window, app, trace_window.uds);
        ProtoRebuildVisible(trace_window, app, trace_window.j1939);
        ProtoRebuildVisible(trace_window, app, trace_window.n2k);
        trace_window.scroll_pending = true;
    }
    if (trace_window.refilter != UINT64_MAX)
    {
        // Rebuild the rolling log in slices. New frames wait in the trace until it has caught
        // up, so rows stay sorted by index and last_by_key stays in order.
        trace_window.refilter = std::max(trace_window.refilter, t.begin);
        const uint64_t refilter_stop = std::min(trace_window.processed, trace_window.refilter + kRefilterRowsPerFrame);
        for (; trace_window.refilter < refilter_stop; ++trace_window.refilter)
        {
            MonitorAdd(trace_window, app, trace_window.refilter);
        }
        if (trace_window.refilter < trace_window.processed)
        {
            return;
        }
        trace_window.refilter = UINT64_MAX;
    }
    // Bounded per frame: a window catching up on millions of frames (tab shown again during a
    // flood) would otherwise stall the UI for seconds. Steady state is ~5k frames per UI frame.
    // ponytail: fixed cap, make it time-based if 100k frames ever take too long per UI frame.
    const uint64_t stop = std::min(t.end, trace_window.processed + 100'000);
    for (; trace_window.processed < stop; ++trace_window.processed)
    {
        ProcessFrame(trace_window, app, trace_window.processed);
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
    const ImGuiContext& context = *ImGui::GetCurrentContext();
    for (int i = context.Windows.Size - 1; i >= 0; --i)
    {
        const ImGuiWindow* window = context.Windows[i];
        if (!window->WasActive || window->Hidden || !window->OuterRectClipped.Contains(ImVec2(x, y)))
        {
            continue;
        }
        for (const WorkspaceTab& tab : app.workspace.tabs)
        {
            if (window->RootWindow == ImGui::FindWindowByName(WorkspaceWindowName(tab, "Trace").c_str()))
            {
                TraceWindowState& trace_window = app.trace_windows[tab.uid];
                if (trace_window.dbc_dialog.visible || !trace_window.dbc_paths.empty())
                {
                    StatusBarNotice(app.status_bar, "Finish the current DBC selection before dropping another file");
                }
                else
                {
                    trace_window.dbc_paths = paths;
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
    const ImVec4 background = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    const bool dark = background.x + background.y + background.z < 1.5f;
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
    if (const Align align = ColumnAlign(col); align != Align::kLeft)
    {
        const float text_width = ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
        const float free = ImGui::GetContentRegionAvail().x - text_width;
        if (free > 0.0f)
        {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (align == Align::kCenter ? free * 0.5f : free));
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
void YankFinish(Ctx& context)
{
    if (g_yank == nullptr)
    {
        return;
    }
    if (!context.yank_line.empty())
    {
        context.s.yank_items[0].text = context.yank_line;
        context.s.vim.yank_menu = 1; // drawn by DrawTraceWindow
        context.s.yank_pending = false;
    }
    g_yank = nullptr;
    g_yank_cells = nullptr;
}

// Data column in the mono font; bytes set in `changed` in orange (DataColumnDelegate). The first
// `pad` characters are alignment only and are left out of 'y'.
void DataCell(Ctx& context, std::string_view text, uint64_t changed, float alpha, std::size_t pad = 0)
{
    if (!ImGui::TableSetColumnIndex(kColData) || text.empty())
    {
        return;
    }
    YankCell(text.substr(pad));
    if (context.app.fonts.mono != nullptr)
    {
        ImGui::PushFont(context.app.fonts.mono, 0.0f);
    }
    if (changed == 0)
    {
        ImGui::TextUnformatted(text.data(), text.data() + text.size());
    }
    else
    {
        // One token per byte ("AB " hex, "A " ascii); mono font, so x = chars * glyph width.
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float char_width = ImGui::CalcTextSize("0").x;
        ImVec4 highlight = context.colors.changed;
        highlight.w *= alpha;
        const ImU32 normal = ImGui::GetColorU32(ImGuiCol_Text);
        const ImU32 orange = ImGui::GetColorU32(highlight);
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        std::size_t token_start = 0;
        for (int byte = 0; token_start < text.size(); ++byte)
        {
            std::size_t token_end = text.find(' ', token_start);
            token_end = token_end == std::string_view::npos ? text.size() : token_end;
            const bool hit = byte < 64 && ((changed >> byte) & 1) != 0;
            draw_list->AddText(ImVec2(pos.x + static_cast<float>(token_start) * char_width, pos.y), hit ? orange : normal, text.data() + token_start,
                        text.data() + token_end);
            token_start = token_end + 1;
        }
        ImGui::Dummy(ImVec2(static_cast<float>(text.size()) * char_width, ImGui::GetTextLineHeight()));
    }
    if (context.app.fonts.mono != nullptr)
    {
        ImGui::PopFont();
    }
}

// Row color: red for error frames, alpha for the aggregated view's stale fade.
void PushRowColor(const Ctx& context, const BusMessage& message, float alpha)
{
    ImVec4 col = IsErrorFrame(message) ? context.colors.error : context.colors.text;
    col.w *= alpha;
    ImGui::PushStyleColor(ImGuiCol_Text, col);
}

void AppendSignals(std::string& out, const App& app, const BusMessage& m);

// Every column of a frame except Index. prev_ts: for Delta; prev: for changed bytes (or null).
bool FrameCells(Ctx& context, const BusMessage& message, int64_t prev_ts, const BusMessage* prev, float alpha,
                 std::string_view name_override = {}, uint32_t tree_id = 0)
{
    std::string& text = context.buf;
    text.clear();
    AppendTime(text, context.s.ts_mode, message.ts_ns, prev_ts, context.s.first_ts_ns);
    Cell(kColTime, text);
    Cell(kColChannel, IfaceName(context.app, message.iface));
    Cell(kColDirection, HasFlag(message, bus_flag::kTx) ? "TX" : "RX");
    text.clear();
    AppendType(text, message);
    Cell(kColType, text);
    text.clear();
    TraceAppendId(text, message, context.s.decimal);
    bool open = false;
    if (tree_id != 0)
    {
        const bool id_visible = ImGui::TableSetColumnIndex(kColId);
        if (id_visible)
        {
            YankCell(text);
        }
        open = ImGui::TreeNodeEx(reinterpret_cast<const void*>(static_cast<uintptr_t>(tree_id)),
                                 ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen, "%s", text.c_str());
    }
    else
    {
        Cell(kColId, text);
    }
    const DbText db = MakeDbText(context.app, message);
    Cell(kColSender, db.sender);
    Cell(kColName, name_override.empty() ? db.name : name_override);
    text.clear();
    std::format_to(std::back_inserter(text), "{}", message.len);
    Cell(kColDlc, text);
    text.clear();
    if (context.s.decimal || HasFlag(message, bus_flag::kRtr))
    {
        TraceAppendData(text, message, true); // an RTR's DLC is only the requested length: no bytes
    }
    else
    {
        AppendData(text, message, context.s.ascii);
    }
    if (text.empty() && IsErrorFrame(message))
    {
        AppendErrorFlags(text, message.errors); // append_data writes nothing for an empty error frame
    }
    DataCell(context, text, prev != nullptr ? TraceChangedMask(message, *prev) : 0, alpha);
    if (ImGui::TableGetColumnFlags(kColSignals) & ImGuiTableColumnFlags_IsEnabled)
    {
        text.clear();
        AppendSignals(text, context.app, message);
        Cell(kColSignals, text);
    }
    std::string_view comment = db.comment;
    Cell(kColComment, comment.substr(0, comment.find('\n')));
    return open;
}

// Cycle min/max/mean/median in ms, 3 decimals like the Time column; blank before two frames.
void CycleCells(Ctx& context, const CycleStats& cycle_stats)
{
    if (cycle_stats.count == 0)
    {
        return;
    }
    const auto ms_cell = [&](int col, double duration_ns)
    {
        context.buf.clear();
        std::format_to(std::back_inserter(context.buf), "{:.3f}", duration_ns / 1e6);
        Cell(col, context.buf);
    };
    ms_cell(kColCycleMin, static_cast<double>(cycle_stats.min_ns));
    ms_cell(kColCycleMax, static_cast<double>(cycle_stats.max_ns));
    ms_cell(kColCycleMean, static_cast<double>(cycle_stats.sum_ns) / static_cast<double>(cycle_stats.count));
    if (ImGui::TableGetColumnFlags(kColCycleMedian) & ImGuiTableColumnFlags_IsEnabled) // hidden: skip nth_element
    {
        ms_cell(kColCycleMedian, CycleStatsMedian(cycle_stats));
    }
}

void IndexCell(Ctx& context, uint64_t number)
{
    context.buf.clear();
    AppendGrouped(context.buf, number); // "182 764 569"
    Cell(kColIndex, context.buf);
}

void SetupColumns(bool sortable, int count)
{
    const float* widths = FixedWidths();
    for (int i = 0; i < count; ++i)
    {
        ImGuiTableColumnFlags flags = StretchColumn(i) ? ImGuiTableColumnFlags_WidthStretch : ImGuiTableColumnFlags_WidthFixed;
        if (sortable && i == kColId)
        {
            flags |= ImGuiTableColumnFlags_DefaultSort;
        }
        if (count == kColAggCount && i == kColSignals)
        {
            flags |= ImGuiTableColumnFlags_Disabled; // Monitor decodes under the expanded id; the column is for the Log view
        }
        if (!sortable || i == kColCycleMedian) // median sorting would nth_element per compare
        {
            flags |= ImGuiTableColumnFlags_NoSort;
        }
        if ((i == kColIndex && count != kColAggCount) || (i == kColId && count == kColAggCount))
        {
            flags |= ImGuiTableColumnFlags_NoHide;
        }
        if (kColumns[i].hidden || (i == kColIndex && count == kColAggCount))
        {
            flags |= ImGuiTableColumnFlags_DefaultHide;
        }
        const float width = widths[i] + (i == kColId && count == kColAggCount
                                             ? ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.x * 2.0f : 0.0f);
        ImGui::TableSetupColumn(kColumns[i].label, flags, StretchColumn(i) ? kColumns[i].weight : width,
                                static_cast<ImGuiID>(i));
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
}

// width: 0 = the whole content region, negative = all but that much (ImGui item width rules).
bool BeginTable(const char* id, float ui_scale, bool sortable, bool decimal, int count = kColCount, float width = 0.0f)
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
        const float column_width = i == kColData && decimal ? kStretchMinWidth * ui_scale * 4.0f / 3.0f // "255 " vs "FF "
                        : StretchColumn(i)       ? kStretchMinWidth * ui_scale
                        : known && prev->Columns[i].WidthRequest > 0.0f ? prev->Columns[i].WidthRequest
                                                                        : widths[i] + (i == kColId && count == kColAggCount
                                                                            ? ImGui::GetFontSize() + style.FramePadding.x * 2.0f : 0.0f);
        min_width += column_width + style.CellPadding.x * 2.0f + 1.0f; // + padding and the vertical border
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
void TableNav(Ctx& context, int count, bool rolling)
{
    TraceWindowState& trace_window = context.s;
    int h_delta = 0;
    const int page = static_cast<int>(ImGui::GetWindowHeight() / ImGui::GetTextLineHeightWithSpacing());
    if (HandleVimNav(trace_window.vim, trace_window.selected, count, page, trace_window.focus_filter, h_delta))
    {
        trace_window.nav_scroll = true;
        if (rolling)
        {
            trace_window.autoscroll = trace_window.selected == count - 1; // reading back through the log stops following it
        }
    }
    if (trace_window.selected >= 0 && VimYank())
    {
        trace_window.yank_pending = true;
        trace_window.nav_scroll = true; // bring the row into the clipper so its cells get drawn
    }
    // Held until the tab bar has switched (SetSelected lands a frame later, maybe on an earlier tab).
    const TraceTab last = context.app.settings.n2k ? TraceTab::kN2k : TraceTab::kJ1939; // the N2K tab only when on
    if (const int target_tab = std::clamp(static_cast<int>(trace_window.tab) + h_delta, 0, static_cast<int>(last));
        target_tab != static_cast<int>(trace_window.tab))
    {
        trace_window.tab_goto = target_tab;
    }
}

// 'y' capture of row r. Call before its first cell: the selected row's cells (and child rows) are
// all drawn once the next row starts.
void YankRow(Ctx& context, int row)
{
    if (row != context.s.selected)
    {
        YankFinish(context);
        return;
    }
    if (context.s.yank_pending)
    {
        context.yank_line.clear();
        g_yank = &context.yank_line;
        context.s.yank_items.assign({{.label = "Row"}});
        g_yank_cells = &context.s.yank_items;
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
void NavRow(Ctx& context, int row)
{
    // A right-click on the row selects it and opens the copy menu at the mouse: the row's cells
    // are captured when it is drawn next frame, as after 'y'.
    if (ImGui::TableGetHoveredRow() == ImGui::TableGetRowIndex() && ImGui::IsMouseReleased(ImGuiMouseButton_Right)
        && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        context.s.selected = row;
        context.s.yank_pending = true;
        context.s.vim.yank_x = ImGui::GetMousePos().x;
        context.s.vim.yank_y = ImGui::GetMousePos().y;
    }
    if (row != context.s.selected)
    {
        return;
    }
    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, ImGui::GetColorU32(ImGuiCol_Header));
    if (context.s.nav_scroll)
    {
        ImGui::SetScrollHereY();
        context.s.nav_scroll = false;
    }
}

void Autoscroll(Ctx& context)
{
    if (context.s.autoscroll && context.s.scroll_pending)
    {
        ImGui::SetScrollHereY(1.0f);
    }
}

void AppendSignalValue(std::string& out, uint64_t raw, std::string_view value_name, double phys,
                         std::string_view unit, bool float32)
{
    if (!value_name.empty())
    {
        std::format_to(std::back_inserter(out), "{} - {}", raw, value_name);
        return;
    }
    if (float32)
    {
        std::format_to(std::back_inserter(out), "{}", static_cast<float>(phys)); // shortest float round-trip
    }
    else
    {
        std::format_to(std::back_inserter(out), "{:.15g}", phys);
    }
    if (!unit.empty())
    {
        out += ' ';
        out += unit;
    }
}

// "Speed=12.5 km/h  Gear=Drive (3)": the decodable signals of the frame, muxed-out ones skipped.
void AppendSignals(std::string& out, const App& app, const BusMessage& m)
{
    const auto sep = [&] { if (!out.empty()) { out += "  "; } };
    if (m.type == BusType::kLin)
    {
        const LinFrame* frame = SetupFindLinFrame(app.setup, m);
        if (frame == nullptr)
        {
            return;
        }
        for (const LinSignal& sig : frame->signals)
        {
            sep();
            out += sig.name;
            out += '=';
            const uint64_t raw = LinSignalExtractRaw(sig, std::span(m.data.data(), m.len));
            AppendSignalValue(out, raw, LinSignalValueName(sig, raw), LinSignalRawToPhysical(sig, raw), sig.unit, false);
        }
        return;
    }
    const CanDbMessage* message = SetupFindCanMessage(app.setup, m);
    if (message == nullptr)
    {
        return;
    }
    for (const CanDbSignal& sig : message->signals)
    {
        if (!CanSignalPresent(*message, sig, m))
        {
            continue;
        }
        sep();
        out += sig.name;
        out += '=';
        TraceAppendSignalValue(out, sig, CanSignalExtractRaw(sig, m));
    }
}

// Right-click on a signal row of the Monitor: copy its value / name, plot it in one of the tab's graphs.
void SignalContextMenu(Ctx& context, const BusMessage& m, const CanDbMessage& message, const CanDbSignal& sig)
{
    ImGui::PushID(&sig);
    if (ImGui::TableGetHoveredRow() == ImGui::TableGetRowIndex() && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
    {
        ImGui::OpenPopup("##signal");
    }
    if (ImGui::BeginPopup("##signal"))
    {
        // The entry the graph re-resolves the signal by: the network whose database holds d.
        const Setup& setup = context.app.setup;
        std::optional<std::size_t> network;
        for (std::size_t n = 0; n < setup.networks.size() && !network; ++n)
        {
            for (const auto& db : setup.networks[n].can_dbs)
            {
                if (const auto it = db->messages.find(message.raw_id); it != db->messages.end() && &it->second == &message)
                {
                    network = n;
                    break;
                }
            }
        }
        WorkspaceTab* tab = WorkspaceCurrent(context.app.workspace);
        const SignalEntry entry{.label = message.name + '.' + sig.name, .network = network.value_or(0), .raw_id = message.raw_id,
                            .can_msg = &message, .can_sig = &sig};
        ImGui::TextDisabled("%s", entry.label.c_str());
        ImGui::Separator();
        std::string value;
        if (CanSignalPresent(message, sig, m))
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
            for (GraphState& graph : tab->graphs)
            {
                const std::string title = graph.id == 0 ? std::string("Add to Graph") : std::format("Add to Graph {}", graph.id);
                const bool has = GraphHasSignal(graph, setup, entry);
                if (ImGui::MenuItem(title.c_str(), nullptr, has, !has))
                {
                    GraphAddSignal(graph, setup, entry);
                }
            }
            if (ImGui::MenuItem("Add to New Graph"))
            {
                GraphAddSignal(GraphNew(*tab), setup, entry);
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

// Signal child rows under an aggregated frame (DBC / LDF), faded when muxed out.
void SignalRows(Ctx& context, const BusMessage& m, float alpha)
{
    std::string& text = context.buf;
    if (m.type == BusType::kLin)
    {
        const LinFrame* frame = SetupFindLinFrame(context.app.setup, m);
        if (frame == nullptr)
        {
            return;
        }
        for (const LinSignal& sig : frame->signals)
        {
            ChildRow();
            Cell(kColName, sig.name);
            const uint64_t raw = LinSignalExtractRaw(sig, std::span(m.data.data(), m.len));
            text.clear();
            AppendSignalValue(text, raw, LinSignalValueName(sig, raw), LinSignalRawToPhysical(sig, raw), sig.unit,
                                false);
            DataCell(context, text, 0, alpha);
        }
        return;
    }
    const CanDbMessage* message = SetupFindCanMessage(context.app.setup, m);
    if (message == nullptr)
    {
        return;
    }
    for (const CanDbSignal& sig : message->signals)
    {
        ChildRow();
        // ponytail: muxed-out signals are left blank; the old mux cache (last value per mux) is not ported. Port it if blanks are a complaint.
        const bool present = CanSignalPresent(*message, sig, m);
        ImVec4 faded = context.colors.faded;
        faded.w *= alpha;
        if (!present)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, faded);
        }
        Cell(kColName, sig.name);
        if (present)
        {
            const uint64_t raw = CanSignalExtractRaw(sig, m);
            text.clear();
            // Pad to the DBC range so the unit does not move as the value grows a digit (mono font).
            const std::size_t width = sig.min < sig.max ? std::max(CanSignalFormat(sig, sig.min).size(),
                                                                   CanSignalFormat(sig, sig.max).size())
                                                        : 0;
            TraceAppendSignalValue(text, sig, raw, width);
            DataCell(context, text, 0, alpha, std::min(text.find_first_not_of(' '), text.size()));
        }
        std::string_view comment = sig.comment;
        Cell(kColComment, comment.substr(0, comment.find('\n')));
        if (!present)
        {
            ImGui::PopStyleColor();
        }
        SignalContextMenu(context, m, *message, sig);
    }
}

bool HasSignals(const App& app, const BusMessage& m)
{
    if (m.type == BusType::kLin)
    {
        const LinFrame* frame = SetupFindLinFrame(app.setup, m);
        return frame != nullptr && !frame->signals.empty();
    }
    const CanDbMessage* message = SetupFindCanMessage(app.setup, m);
    return message != nullptr && !message->signals.empty();
}

// Index cell with a tree node when the row has children; returns whether it is open.
// id: the row's order of appearance; a pointer into the row vector dies when it grows.
bool TreeIndexCell(Ctx& context, uint64_t number, bool has_children, uint32_t id)
{
    if (!has_children)
    {
        IndexCell(context, number);
        return false;
    }
    ImGui::TableSetColumnIndex(kColIndex);
    context.buf.clear();
    AppendGrouped(context.buf, number);
    YankCell(context.buf);
    return ImGui::TreeNodeEx(reinterpret_cast<const void*>(static_cast<uintptr_t>(id)), ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen, "%s",
                             context.buf.c_str());
}

bool AggLess(const App& app, const AggRow& a, const AggRow& agg_row, int col)
{
    const BusMessage& x = a.last;
    const BusMessage& y = agg_row.last;
    switch (col)
    {
    case kColIndex: return a.order < agg_row.order;
    case kColTime: return x.ts_ns < y.ts_ns;
    case kColChannel: return x.iface < y.iface;
    case kColDirection: return HasFlag(x, bus_flag::kTx) < HasFlag(y, bus_flag::kTx);
    case kColType: return x.flags < y.flags;
    case kColSender: return MakeDbText(app, x).sender < MakeDbText(app, y).sender;
    case kColName:
    case kColSignals: return MakeDbText(app, x).name < MakeDbText(app, y).name;
    case kColDlc: return x.len < y.len;
    case kColData: return std::ranges::lexicographical_compare(std::span(x.data.data(), x.len), std::span(y.data.data(), y.len));
    case kColCycleMin: return a.cycle.min_ns < agg_row.cycle.min_ns;
    case kColCycleMax: return a.cycle.max_ns < agg_row.cycle.max_ns;
    case kColRxCount: return a.count < agg_row.count;
    case kColCycleMean:
        return static_cast<double>(a.cycle.sum_ns) * static_cast<double>(agg_row.cycle.count)
               < static_cast<double>(agg_row.cycle.sum_ns) * static_cast<double>(a.cycle.count);
    default: return std::pair(x.type, CanId(x)) < std::pair(y.type, CanId(y));
    }
}

void DrawMonitorAggregated(Ctx& context, float ui_scale)
{
    TraceWindowState& trace_window = context.s;
    if (!BeginTable("##agg", ui_scale, true, trace_window.decimal, kColAggCount))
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
    if (trace_window.agg_dirty || trace_window.agg_setup_gen != context.app.setup.generation || (specs != nullptr && specs->SpecsDirty)
        || (live_key && now - trace_window.agg_sorted_time >= kAggResortS))
    {
        trace_window.agg_dirty = false;
        trace_window.agg_setup_gen = context.app.setup.generation;
        trace_window.agg_sorted_time = now;
        ++trace_window.agg_sorts;
        if (specs != nullptr)
        {
            specs->SpecsDirty = false;
        }
        trace_window.agg_order.clear();
        for (uint32_t i = 0; i < trace_window.agg.size(); ++i)
        {
            if (TraceFilterAccepts(trace_window, context.app, trace_window.agg[i].last))
            {
                trace_window.agg_order.push_back(i);
            }
        }
        if (spec != nullptr)
        {
            const bool desc = spec->SortDirection == ImGuiSortDirection_Descending;
            std::ranges::stable_sort(trace_window.agg_order, [&](uint32_t lhs, uint32_t rhs)
                                     {
                                         const AggRow& x = trace_window.agg[desc ? rhs : lhs];
                                         const AggRow& y = trace_window.agg[desc ? lhs : rhs];
                                         return AggLess(context.app, x, y, spec->ColumnIndex);
                                     });
        }
    }
    // ponytail: the selection is a display position, so a re-sort can put another row under it;
    // track the agg index if that ever matters.
    TableNav(context, static_cast<int>(trace_window.agg_order.size()), false);
    for (int r = 0; r < static_cast<int>(trace_window.agg_order.size()); ++r)
    {
        const uint32_t i = trace_window.agg_order[static_cast<std::size_t>(r)];
        const AggRow& row = trace_window.agg[i];
        // Stale rows fade while measuring (58 alpha steps per second, floor 80), as before.
        float alpha = 1.0f;
        if (context.app.measuring)
        {
            const double age = static_cast<double>(context.now_ns - row.last.ts_ns) / 1e9;
            alpha = static_cast<float>(std::clamp(255.0 - age * 58.0, 160.0, 255.0) / 255.0); // stale rows stay readable
        }
        ImGui::TableNextRow(0, ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2.0f);
        PushRowColor(context, row.last, alpha);
        ImGui::PushID(static_cast<int>(i));
        ImGui::TableSetColumnIndex(kColIndex); // cursor at this row's first cell, even when hidden
        const float y = ImGui::GetCursorScreenPos().y;
        const bool visible = y + ImGui::GetTextLineHeightWithSpacing() >= ImGui::GetWindowPos().y
                             && y <= ImGui::GetWindowPos().y + ImGui::GetWindowHeight();
        YankRow(context, r);
        IndexCell(context, row.order);
        NavRow(context, r);
        bool open = false;
        const uint32_t tree_id = HasSignals(context.app, row.last) ? row.order : 0;
        const bool was_open = tree_id != 0 && ImGui::GetStateStorage()->GetInt(
            ImGui::GetID(reinterpret_cast<const void*>(static_cast<uintptr_t>(tree_id))), 0) != 0;
        // Off-screen closed rows keep one line without formatting every cell.
        if (visible || was_open)
        {
            open = FrameCells(context, row.last, row.has_prev ? row.prev.ts_ns : 0, row.has_prev ? &row.prev : nullptr, alpha,
                               {}, tree_id);
            CycleCells(context, row.cycle);
            context.buf.clear();
            std::format_to(std::back_inserter(context.buf), "{}", row.count);
            Cell(kColRxCount, context.buf);
        }
        if (open)
        {
            SignalRows(context, row.last, alpha);
        }
        ImGui::PopID();
        ImGui::PopStyleColor();
    }
    ImGui::EndTable();
    YankFinish(context);
}

void DrawMonitorRolling(Ctx& context, float ui_scale)
{
    TraceWindowState& trace_window = context.s;
    if (!BeginTable("##rolling", ui_scale, false, context.s.decimal))
    {
        return;
    }
    const Trace& t = context.app.trace;
    TableNav(context, static_cast<int>(trace_window.rolling.size()), true);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(trace_window.rolling.size()));
    if (trace_window.nav_scroll && trace_window.selected >= 0)
    {
        clipper.IncludeItemByIndex(trace_window.selected);
    }
    while (clipper.Step())
    {
        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
        {
            const TraceRow& row = trace_window.rolling[static_cast<std::size_t>(r)];
            const BusMessage message = TraceAt(t, row.index);
            const bool has_prev = row.prev != UINT64_MAX && row.prev >= t.begin;
            const BusMessage prev = has_prev ? TraceAt(t, row.prev) : BusMessage{};
            ImGui::TableNextRow();
            PushRowColor(context, message, 1.0f);
            YankRow(context, r);
            IndexCell(context, row.index - trace_window.index_base + 1);
            NavRow(context, r);
            FrameCells(context, message, has_prev ? prev.ts_ns : 0, has_prev ? &prev : nullptr, 1.0f);
            ImGui::PopStyleColor();
        }
    }
    Autoscroll(context);
    ImGui::EndTable();
    YankFinish(context);
}

// Previous frame with m's delta key (Delta time, changed bytes): the cache's per-id index gives the
// row's frames in time order, so it is two binary searches, exact for any id rate.
std::optional<BusMessage> FilePrev(const App& app, uint64_t index, const BusMessage& m)
{
    const FrameCache* cache = app.trace_file.get();
    if (cache == nullptr)
    {
        return std::nullopt;
    }
    const uint32_t id = IsErrorFrame(m) ? kReplayErrorId : m.id;
    const auto row = std::ranges::lower_bound(cache->rows, std::pair{m.iface, id}, {},
                                              [](const FrameCacheRow& r) { return std::pair{r.channel, r.id}; });
    if (row == cache->rows.end() || row->channel != m.iface || row->id != id)
    {
        return std::nullopt;
    }
    const auto list = cache->row_frames.subspan(row->first, row->count);
    const uint64_t key = DeltaKey(m);
    for (auto it = std::ranges::lower_bound(list, static_cast<uint32_t>(index - app.trace.begin)); it != list.begin();)
    {
        if (const BusMessage message = FrameCacheFrame(*cache, *--it); DeltaKey(message) == key) // the row mixes RX and TX
        {
            return message;
        }
    }
    return std::nullopt;
}

// Vertical scroll indicator right of the file view's Log table, linear in rows: ImGui's scrollbar
// widget with 64-bit positions (its window scrolling is float pixels, too coarse for 100M rows).
void FileScrollbar(TraceWindowState& trace_window, uint64_t row_count, uint64_t page, float width)
{
    ImGui::SameLine(0.0f, 0.0f);
    const ImVec2 top_left = ImGui::GetCursorScreenPos();
    const ImRect bounds(top_left, ImVec2(top_left.x + width, top_left.y + ImGui::GetItemRectSize().y));
    ImS64 top = static_cast<ImS64>(trace_window.file_top);
    if (ImGui::ScrollbarEx(bounds, ImGui::GetID("##file_scroll"), ImGuiAxis_Y, &top, static_cast<ImS64>(page), static_cast<ImS64>(row_count),
                           ImDrawFlags_RoundCornersAll))
    {
        trace_window.file_top = static_cast<uint64_t>(top);
        trace_window.autoscroll = false;
    }
    ImGui::Dummy(bounds.GetSize());
}

// Unfiltered Log of a file view: the page of rows at file_top, read from the mapping. Wheel,
// vim keys, the position slider and "Go to" move file_top; Autoscroll pins it to the end.
void DrawFileRolling(Ctx& context, float ui_scale)
{
    TraceWindowState& trace_window = context.s;
    const Trace& t = context.app.trace;
    if (trace_window.file_filter_result.valid())
    {
        return; // the merge runs: the toolbar shows "Filtering... N %", the list lands in TraceWindowUpdate
    }
    const std::vector<uint32_t>* list = TraceFilterActive(trace_window.filter) ? &trace_window.file_filtered : nullptr;
    const uint64_t row_count = list != nullptr ? list->size() : TraceSize(t);
    const auto frame_of = [&](uint64_t row) { return list != nullptr ? (*list)[row] : row; }; // row -> file index
    if (row_count == 0)
    {
        ImGui::TextDisabled("No frames match the filter");
        return;
    }
    const int64_t first_ts = TraceAt(t, t.begin).ts_ns;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Go to");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f * ui_scale);
    if (ImGui::InputTextWithHint("##goto", "d h:m:s", &trace_window.file_goto, ImGuiInputTextFlags_EnterReturnsTrue))
    {
        const std::optional<double> offset_s = ParseDuration(trace_window.file_goto);
        if (!offset_s)
        {
            ImGui::SetKeyboardFocusHere(-1); // keep editing a malformed time
            return;
        }
        trace_window.file_goto = FormatDuration(*offset_s);
        const auto target_ns = first_ts + static_cast<int64_t>(*offset_s * 1e9);
        TraceWindowGoto(trace_window, t, static_cast<uint64_t>(std::ranges::lower_bound(t.file, target_ns, {}, &FrameCacheRec::ts_ns) - t.file.begin()), 0);
    }
    ImGui::SetItemTooltip("Time since the first frame (90, 1:30, 1:02:03.5, 2d 1:02:03), Enter jumps there");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    const uint64_t zero = 0;
    const uint64_t last = row_count - 1;
    const double top_s = static_cast<double>(TraceAt(t, t.begin + frame_of(std::min(trace_window.file_top, last))).ts_ns - first_ts) / 1e9;
    std::string position = "row ";
    AppendGrouped(position, trace_window.file_top + 1);
    position += "  at  " + FormatDuration(top_s); // shown as is: no printf specifier in it
    if (ImGui::SliderScalar("##position", ImGuiDataType_U64, &trace_window.file_top, &zero, &last, position.c_str()))
    {
        trace_window.autoscroll = false;
    }

    const ImGuiStyle& style = ImGui::GetStyle();
    const float row_h = ImGui::GetTextLineHeight() + style.CellPadding.y * 2.0f;
    const uint64_t page = static_cast<uint64_t>(std::max(1.0f, ImGui::GetContentRegionAvail().y / row_h - 2.0f)); // - header
    const float bar_w = style.ScrollbarSize;
    if (!BeginTable("##file_rolling", ui_scale, false, trace_window.decimal, kColCount, -bar_w))
    {
        return;
    }
    // ponytail: vim selection is an int, so rows past 2^31 are reached with the slider only.
    const int count = static_cast<int>(std::min<uint64_t>(row_count, INT32_MAX));
    TableNav(context, count, true);
    if (trace_window.nav_scroll && trace_window.selected >= 0) // keep the moved selection on the page
    {
        const auto sel = static_cast<uint64_t>(trace_window.selected);
        trace_window.file_top = sel < trace_window.file_top ? sel : sel >= trace_window.file_top + page ? sel - page + 1 : trace_window.file_top;
    }
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f)
    {
        const auto step = static_cast<int64_t>(-ImGui::GetIO().MouseWheel * 3.0f);
        trace_window.file_top = static_cast<uint64_t>(std::max<int64_t>(0, static_cast<int64_t>(trace_window.file_top) + step));
        trace_window.autoscroll = false;
    }
    if (trace_window.autoscroll)
    {
        trace_window.file_top = row_count > page ? row_count - page : 0;
    }
    trace_window.file_top = std::min(trace_window.file_top, row_count > page ? row_count - page : 0);
    for (uint64_t r = trace_window.file_top; r < std::min(row_count, trace_window.file_top + page); ++r)
    {
        const uint64_t index = t.begin + frame_of(r);
        const BusMessage message = TraceAt(t, index);
        const std::optional<BusMessage> prev = FilePrev(context.app, index, message);
        ImGui::TableNextRow();
        PushRowColor(context, message, 1.0f);
        YankRow(context, static_cast<int>(r));
        IndexCell(context, index - t.begin + 1);
        NavRow(context, static_cast<int>(r));
        FrameCells(context, message, prev ? prev->ts_ns : 0, prev ? &*prev : nullptr, 1.0f);
        ImGui::PopStyleColor();
    }
    ImGui::EndTable();
    YankFinish(context);
    FileScrollbar(trace_window, row_count, page, bar_w);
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
void AppendTpName(std::string& out, const BusMessage& message)
{
    const uint8_t pci = message.len > 0 ? message.data[0] : 0;
    switch (pci >> 4)
    {
    case 0x0: out += "[tp] Single Frame"; break;
    case 0x1: out += "[tp] First Frame"; break;
    case 0x2: std::format_to(std::back_inserter(out), "[tp] Consecutive Frame (SN: {})", pci & 0x0F); break;
    case 0x3: out += "[tp] Flow Control"; break;
    default: break;
    }
}

void ProtoCells(Ctx& context, const ProtoRow& row)
{
    const ProtocolMessage& protocol_message = row.msg;
    const BusMessage* message = protocol_message.raw_frames.empty() ? nullptr : &protocol_message.raw_frames.front();
    const bool n2k = IsProtocol(protocol_message, "N2K");
    const bool j1939 = n2k || IsProtocol(protocol_message, "J1939"); // NMEA 2000 has J1939 ids
    std::string& text = context.buf;
    text.clear();
    AppendTime(text, context.s.ts_mode, protocol_message.ts_ns, row.prev_ts_ns, context.s.first_ts_ns);
    Cell(kColTime, text);
    if (message != nullptr)
    {
        Cell(kColChannel, IfaceName(context.app, message->iface));
        Cell(kColDirection, HasFlag(*message, bus_flag::kTx) ? "TX" : "RX");
    }
    Cell(kColType, n2k ? (protocol_message.raw_frames.size() > 1 ? "Fast" : "Single") : j1939 ? (((protocol_message.id >> 8) & 0xFF) < 240 ? "PDU1" : "PDU2") : "UDS");
    text.clear();
    const uint32_t raw_id = message != nullptr ? message->id : 0;
    if (n2k)
    {
        std::format_to(std::back_inserter(text), "0x{:X} (PGN:{})", raw_id, protocol_message.id); // NMEA 2000 PGNs are decimal
    }
    else if (j1939)
    {
        std::format_to(std::back_inserter(text), "0x{:X} (PGN:{:X})", raw_id, protocol_message.id);
    }
    else
    {
        std::format_to(std::back_inserter(text), "0x{:X} (SID:{:02X})", raw_id, protocol_message.id);
    }
    Cell(kColId, text);
    if (!j1939)
    {
        Cell(kColSender, protocol_message.type == MessageType::kRequest ? "Tester" : "ECU");
    }
    Cell(kColName, protocol_message.name);
    text.clear();
    std::format_to(std::back_inserter(text), "{}", protocol_message.payload.size());
    Cell(kColDlc, text);
    text.clear();
    if (context.s.decimal)
    {
        AppendDecBytes(text, protocol_message.payload);
    }
    else
    {
        AppendBytes(text, protocol_message.payload, context.s.ascii);
    }
    DataCell(context, text, 0, 1.0f);
    Cell(kColComment, protocol_message.description);
}

ImVec4 ProtoColor(const Ctx& context, const ProtocolMessage& protocol_message)
{
    switch (protocol_message.type)
    {
    case MessageType::kRequest: return context.colors.request;
    case MessageType::kPositiveResponse: return context.colors.positive;
    case MessageType::kNegativeResponse: return context.colors.negative;
    default: return context.colors.text;
    }
}

void DrawProtoRolling(Ctx& context, ProtoView& proto_view, float ui_scale)
{
    if (!BeginTable("##proto_rolling", ui_scale, false, context.s.decimal))
    {
        return;
    }
    TableNav(context, static_cast<int>(proto_view.visible.size()), true);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(proto_view.visible.size()));
    if (context.s.nav_scroll && context.s.selected >= 0)
    {
        clipper.IncludeItemByIndex(context.s.selected);
    }
    while (clipper.Step())
    {
        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
        {
            const ProtoRow& row = proto_view.rolling[proto_view.visible[static_cast<std::size_t>(r)]];
            ImGui::TableNextRow();
            ImGui::PushStyleColor(ImGuiCol_Text, ProtoColor(context, row.msg));
            YankRow(context, r);
            IndexCell(context, row.order);
            NavRow(context, r);
            ProtoCells(context, row);
            ImGui::PopStyleColor();
        }
    }
    Autoscroll(context);
    ImGui::EndTable();
    YankFinish(context);
}

// Aggregated protocol rows (one per UDS id/SID or J1939 PGN/SA) with metadata and raw frames
// as children.
void DrawProtoAggregated(Ctx& context, ProtoView& proto_view, float ui_scale)
{
    if (!BeginTable("##proto_agg", ui_scale, false, context.s.decimal))
    {
        return;
    }
    int shown = 0; // rows passing the filter; the row count for TableNav after the loop
    for (std::size_t i = 0; i < proto_view.aggregated.size(); ++i)
    {
        const ProtoRow& row = proto_view.aggregated[i];
        const ProtocolMessage& protocol_message = row.msg;
        if (!ProtoAccepts(context.s, context.app, protocol_message))
        {
            continue;
        }
        ImGui::TableNextRow();
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_Text, ProtoColor(context, protocol_message));
        YankRow(context, shown);
        const bool open = TreeIndexCell(context, row.order, !protocol_message.metadata.empty() || !protocol_message.raw_frames.empty(), row.order);
        NavRow(context, shown++);
        ProtoCells(context, row);
        ImGui::PopStyleColor();
        if (open)
        {
            for (const auto& [name, value] : protocol_message.metadata)
            {
                ChildRow();
                Cell(kColType, MetadataAbbrev(name));
                Cell(kColName, name);
                context.buf.clear();
                std::format_to(std::back_inserter(context.buf), "{}", value);
                DataCell(context, context.buf, 0, 1.0f);
            }
            const bool uds = IsProtocol(protocol_message, "uds");
            int64_t prev_ts = protocol_message.ts_ns;
            for (const BusMessage& message : protocol_message.raw_frames)
            {
                ChildRow();
                PushRowColor(context, message, 1.0f);
                context.name_buf.clear();
                if (uds)
                {
                    AppendTpName(context.name_buf, message);
                }
                FrameCells(context, message, prev_ts, nullptr, 1.0f, context.name_buf);
                prev_ts = message.ts_ns;
                ImGui::PopStyleColor();
            }
        }
        ImGui::PopID();
    }
    TableNav(context, shown, false); // a move shows (and scrolls) from the next frame
    ImGui::EndTable();
    YankFinish(context);
}

void DrawFilterPopup(Ctx& context)
{
    if (!ImGui::BeginPopup("##trace_filter"))
    {
        return;
    }
    TraceFilter& trace_filter = context.s.filter;
    bool changed = ImGui::Checkbox("Show TX", &trace_filter.show_tx);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Show RX", &trace_filter.show_rx);

    ImGui::SeparatorText("Interfaces");
    for (const uint16_t i : TraceFilterIfaces(context.s, context.app))
    {
        const Iface& iface = context.app.ifaces[i];
        bool shown = !trace_filter.hidden_ifaces.contains(i);
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::Checkbox(iface.info.name.c_str(), &shown))
        {
            if (shown)
            {
                trace_filter.hidden_ifaces.erase(i);
            }
            else
            {
                trace_filter.hidden_ifaces.insert(i);
            }
            changed = true;
        }
        ImGui::PopID();
    }

    // Nodes: the senders (DBC) / publishers (LDF) of the frames seen so far.
    std::set<std::string_view> nodes;
    for (const AggRow& row : context.s.agg)
    {
        if (const std::string_view sender = MakeDbText(context.app, row.last).sender; !sender.empty())
        {
            nodes.insert(sender);
        }
    }
    if (!nodes.empty())
    {
        ImGui::SeparatorText("Nodes");
        for (const std::string_view node : nodes)
        {
            bool shown = !trace_filter.hidden_nodes.contains(node);
            ImGui::PushID(node.data(), node.data() + node.size());
            if (ImGui::Checkbox(std::string(node).c_str(), &shown))
            {
                if (shown)
                {
                    trace_filter.hidden_nodes.erase(trace_filter.hidden_nodes.find(node));
                }
                else
                {
                    trace_filter.hidden_nodes.emplace(node);
                }
                changed = true;
            }
            ImGui::PopID();
        }
    }

    // ponytail: lists the ids seen in this trace, not every DBC/LDF message. Merge the setup's messages in if wanted.
    ImGui::SeparatorText("Messages");
    std::set<std::pair<bool, uint32_t>> seen; // (LIN, id)
    for (const AggRow& row : context.s.agg)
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
        trace_filter.hidden_ids.clear();
        trace_filter.hidden_lin_ids.clear();
        if (show_all)
        {
            trace_filter.hidden_nodes.clear();
        }
        for (const auto& [lin, id] : seen)
        {
            if (hide_all)
            {
                (lin ? trace_filter.hidden_lin_ids : trace_filter.hidden_ids).insert(id);
            }
        }
        changed = true;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    if (ImGui::BeginChild("##ids", ImVec2(320.0f * ui_scale, std::min(300.0f * ui_scale, (static_cast<float>(seen.size()) + 1.0f) * ImGui::GetFrameHeightWithSpacing())),
                          ImGuiChildFlags_Borders))
    {
        for (const auto& [lin, id] : seen)
        {
            auto& hidden = lin ? trace_filter.hidden_lin_ids : trace_filter.hidden_ids;
            bool shown = !hidden.contains(id);
            BusMessage probe{.id = id, .flags = id > kCanIdMaskStandard ? bus_flag::kExtended : uint16_t{0},
                             .type = lin ? BusType::kLin : BusType::kCan};
            context.buf.clear();
            AppendId(context.buf, probe);
            if (const DbText db = MakeDbText(context.app, probe); !db.name.empty())
            {
                context.buf += "  ";
                context.buf += db.name;
            }
            context.buf += lin ? "  (LIN)" : "";
            ImGui::PushID(static_cast<int>(id | (lin ? 0x80000000u : 0u)));
            if (ImGui::Checkbox(context.buf.c_str(), &shown))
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
        context.s.filter_dirty = true;
    }
    ImGui::EndPopup();
}

void DrawDbcSelector(Ctx& context)
{
    TraceWindowState& trace_window = context.s;
    if (const auto paths = FileDialogDraw(trace_window.dbc_dialog); !paths.empty())
    {
        trace_window.dbc_paths = paths;
    }
    if (trace_window.dbc_paths.empty())
    {
        return;
    }
    std::vector<int> networks;
    for (std::size_t i = 0; i < context.app.setup.networks.size(); ++i)
    {
        const SetupNetwork& net = context.app.setup.networks[i];
        if (net.interfaces.empty() || std::ranges::any_of(net.interfaces, [](const SetupInterface& intf)
            { return intf.bus_type == BusType::kCan; }))
        {
            networks.push_back(static_cast<int>(i));
        }
    }
    const auto load = [&](int network)
    {
        TraceWindowAddDatabases(context.app, network, trace_window.dbc_paths);
        trace_window.dbc_paths.clear();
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
            if (ImGui::Selectable(context.app.setup.networks[static_cast<std::size_t>(network)].name.c_str()))
            {
                load(network);
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        if (ImGui::Button("Cancel"))
        {
            trace_window.dbc_paths.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void DrawToolbar(Ctx& context, float ui_scale)
{
    TraceWindowState& trace_window = context.s;
    TraceViewMode& mode = trace_window.modes[static_cast<int>(trace_window.tab)];
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("View");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f * ui_scale);
    int mode_index = static_cast<int>(mode);
    if (ImGui::Combo("##view", &mode_index, "Monitor\0Log\0"))
    {
        mode = static_cast<TraceViewMode>(mode_index);
        trace_window.scroll_pending = true;
        trace_window.selected = -1;
    }
    const ImGuiStyle& style = ImGui::GetStyle();
    // Label and combo wrap together when the window gets narrow (T48).
    SameLineOrWrap(ImGui::CalcTextSize("Timestamps").x + style.ItemSpacing.x + 130.0f * ui_scale);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Timestamps");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130.0f * ui_scale);
    // Combo order of the old window; values are TimestampMode.
    constexpr TimestampMode kTsItems[] = {TimestampMode::kAbsolute, TimestampMode::kAbsoluteUtc, TimestampMode::kRelative,
                                          TimestampMode::kDelta};
    constexpr const char* kTsLabels[] = {"Absolute", "Absolute (UTC)", "Relative", "Delta"};
    const auto cur = std::ranges::find(kTsItems, trace_window.ts_mode) - std::begin(kTsItems);
    if (ImGui::BeginCombo("##timestamps", kTsLabels[cur < 4 ? cur : 0]))
    {
        for (int i = 0; i < 4; ++i)
        {
            if (ImGui::Selectable(kTsLabels[i], i == cur))
            {
                trace_window.ts_mode = kTsItems[i];
            }
        }
        ImGui::EndCombo();
    }
    SameLineOrWrap(ImGui::CalcTextSize("Hex").x + style.FramePadding.x * 2.0f);
    if (ImGui::Button(trace_window.decimal ? "Dec###radix" : "Hex###radix"))
    {
        trace_window.decimal = !trace_window.decimal;
        trace_window.filter_dirty = trace_window.filter_dirty || !trace_window.filter.text.empty(); // the ID text the filter matches changed
    }
    ImGui::SetItemTooltip("Data and ID columns in hex or decimal");
    SameLineOrWrap(ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize("Autoscroll").x);
    ImGui::Checkbox("Autoscroll", &trace_window.autoscroll);
    SameLineOrWrap(IconTextButtonWidth("Clear"));
    CommandButton(context.app, Command::kTraceClear, Icon::kEditClear, "Clear"); // clears the trace, tooltip with Esc
    const float filter_btn = IconTextButtonWidth("Filter") + style.ItemSpacing.x;
    const float dbc_btn = IconTextButtonWidth("DBC") + style.ItemSpacing.x;
    SameLineOrWrap(80.0f * ui_scale + filter_btn + dbc_btn);
    ImGui::SetNextItemWidth(std::max(80.0f * ui_scale, ImGui::GetContentRegionAvail().x - filter_btn - dbc_btn));
    if (trace_window.focus_filter)
    {
        ImGui::SetKeyboardFocusHere();
        trace_window.focus_filter = false;
    }
    if (ImGui::InputTextWithHint("##filter", "Filter", &trace_window.filter_edit))
    {
        trace_window.filter_edited = std::chrono::steady_clock::now();
    }
    ImGui::SameLine();
    if (IconTextButton("Filter", Icon::kFilter))
    {
        ImGui::OpenPopup("##trace_filter");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!trace_window.dbc_paths.empty());
    if (IconTextButton("DBC", Icon::kDatabase))
    {
        FileDialogOpen(trace_window.dbc_dialog, FileDialogMode::kOpenMultiple, "Load DBC", "", {{"DBC", "*.dbc"}});
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Choose DBC files, or drop them anywhere in this window\n(file drop is experimental: not yet verified on every platform)");
    int pct = -1; // a running refilter (live log) or file view merge (worker)
    if (trace_window.refilter != UINT64_MAX && trace_window.processed > context.app.trace.begin)
    {
        const uint64_t begin = context.app.trace.begin;
        pct = static_cast<int>((std::max(trace_window.refilter, begin) - begin) * 100 / (trace_window.processed - begin));
    }
    else if (trace_window.file_filter_result.valid())
    {
        pct = trace_window.file_filter_total == 0 ? 100 : static_cast<int>(trace_window.file_filter_done.load() * 100 / trace_window.file_filter_total);
    }
    if (pct >= 0)
    {
        SameLineOrWrap(ImGui::CalcTextSize("Filtering... 100 %").x);
        ImGui::TextDisabled("Filtering... %d %%", pct);
    }
    DrawFilterPopup(context);
    DrawDbcSelector(context);
}

} // namespace

void TraceAppendData(std::string& out, const BusMessage& message, bool decimal)
{
    if (IsErrorFrame(message))
    {
        AppendErrorFlags(out, message.errors);
        return;
    }
    if (HasFlag(message, bus_flag::kRtr))
    {
        return; // len is the requested DLC, the frame carries no data
    }
    if (!decimal)
    {
        AppendData(out, message, false);
        return;
    }
    AppendDecBytes(out, std::span(message.data).first(message.len));
}

void TraceAppendId(std::string& out, const BusMessage& message, bool decimal)
{
    if (!decimal || (IsErrorFrame(message) && message.type == BusType::kCan))
    {
        AppendFrameId(out, message);
        return;
    }
    char digits[10];
    out.append(digits, std::to_chars(digits, digits + sizeof digits, message.type == BusType::kLin ? message.id & 0x3F : CanId(message)).ptr);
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
    const std::string formatted = CanSignalFormat(sig, CanSignalRawToPhysical(sig, raw));
    out.append(width > formatted.size() ? width - formatted.size() : 0, ' ');
    out += formatted;
    if (!sig.unit.empty())
    {
        out += ' ';
        out += sig.unit;
    }
}

void DrawTraceWindow(App& app, TraceWindowState& trace_window, const WorkspaceTab& tab)
{
    TraceWindowUpdate(trace_window, app);
    const std::string title = WorkspaceWindowName(tab, "Trace");
    if (!ImGui::Begin(title.c_str()))
    {
        ImGui::End();
        return;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    Ctx context{.app = app,
          .s = trace_window,
          .colors = ThemeColors(),
          .now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count()};
    DrawToolbar(context, ui_scale);
    if (trace_window.clears != app.trace.clears || trace_window.setup_gen != app.setup.generation)
    {
        // Clear and DBC loading run mid-draw: refresh invalidated rows before drawing the table.
        TraceWindowUpdate(trace_window, app);
    }
    if (ImGui::BeginTabBar("##trace_tabs"))
    {
        for (int i = 0; i < static_cast<int>(TraceTab::kCount); ++i)
        {
            if (i == static_cast<int>(TraceTab::kN2k) && !app.settings.n2k)
            {
                continue; // Settings > NMEA 2000 off
            }
            if (!ImGui::BeginTabItem(kTabLabels[i], nullptr, i == trace_window.tab_goto ? ImGuiTabItemFlags_SetSelected : 0))
            {
                continue;
            }
            if (trace_window.tab != static_cast<TraceTab>(i))
            {
                trace_window.tab = static_cast<TraceTab>(i);
                trace_window.scroll_pending = true;
                if (trace_window.tab_goto != i || !trace_window.nav_scroll)
                {
                    trace_window.selected = -1; // a goto (Value Search hit) selected the row it lands on: kept
                }
                trace_window.tab_goto = -1;
            }
            const bool rolling = trace_window.modes[i] == TraceViewMode::kRolling;
            ImGui::PushID(i);
            switch (trace_window.tab)
            {
            case TraceTab::kMonitor:
                if (rolling && !app.trace.file.empty())
                {
                    DrawFileRolling(context, ui_scale);
                }
                else
                {
                    rolling ? DrawMonitorRolling(context, ui_scale) : DrawMonitorAggregated(context, ui_scale);
                }
                break;
            case TraceTab::kUds: rolling ? DrawProtoRolling(context, trace_window.uds, ui_scale) : DrawProtoAggregated(context, trace_window.uds, ui_scale); break;
            case TraceTab::kJ1939: rolling ? DrawProtoRolling(context, trace_window.j1939, ui_scale) : DrawProtoAggregated(context, trace_window.j1939, ui_scale); break;
            default: rolling ? DrawProtoRolling(context, trace_window.n2k, ui_scale) : DrawProtoAggregated(context, trace_window.n2k, ui_scale); break;
            }
            ImGui::PopID();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    VimYankMenu(trace_window.vim, trace_window.yank_items);
    trace_window.scroll_pending = false;
    ImGui::End();
}

namespace
{

constexpr const char* kViewAttrs[] = {"monitor-view", "uds-view", "j1939-view", "n2k-view"};

} // namespace

void TraceWindowSaveXml(const TraceWindowState& trace_window, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    for (int i = 0; i < static_cast<int>(TraceTab::kCount); ++i)
    {
        el.append_attribute(kViewAttrs[i]) = trace_window.modes[i] == TraceViewMode::kRolling ? "log" : "monitor";
    }
    el.append_attribute("timestamps") = static_cast<int>(trace_window.ts_mode);
    el.append_attribute("decimal") = trace_window.decimal;
    el.append_attribute("filter") = trace_window.filter.text.c_str();
    el.append_attribute("show-tx") = trace_window.filter.show_tx;
    el.append_attribute("show-rx") = trace_window.filter.show_rx;
    for (const uint16_t i : trace_window.filter.hidden_ifaces)
    {
        if (i < ifaces.size() && ifaces[i].ops != nullptr)
        {
            pugi::xml_node element = el.append_child("hidden-interface");
            element.append_attribute("driver") = ifaces[i].ops->name;
            element.append_attribute("interface") = ifaces[i].info.name.c_str();
        }
    }
    for (const std::string& node : trace_window.filter.hidden_nodes)
    {
        el.append_child("hidden-node").append_attribute("name") = node.c_str();
    }
}

void TraceWindowLoadXml(TraceWindowState& trace_window, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    for (int i = 0; i < static_cast<int>(TraceTab::kCount); ++i)
    {
        if (const pugi::xml_attribute view_attribute = el.attribute(kViewAttrs[i]); view_attribute)
        {
            trace_window.modes[i] = std::string_view(view_attribute.as_string()) == "log" ? TraceViewMode::kRolling : TraceViewMode::kAggregated;
        }
    }
    const int timestamp_mode = el.attribute("timestamps").as_int(static_cast<int>(trace_window.ts_mode));
    if (timestamp_mode >= 0 && timestamp_mode <= static_cast<int>(TimestampMode::kAbsoluteUtc))
    {
        trace_window.ts_mode = static_cast<TimestampMode>(timestamp_mode);
    }
    trace_window.decimal = el.attribute("decimal").as_bool(trace_window.decimal);
    trace_window.filter.text = el.attribute("filter").as_string();
    trace_window.filter_edit = trace_window.filter.text;
    trace_window.filter.show_tx = el.attribute("show-tx").as_bool(true);
    trace_window.filter.show_rx = el.attribute("show-rx").as_bool(true);
    trace_window.filter.hidden_ifaces.clear();
    for (const pugi::xml_node h : el.children("hidden-interface"))
    {
        if (const int i = IfacesFind(ifaces, h.attribute("driver").as_string(), h.attribute("interface").as_string()); i >= 0)
        {
            trace_window.filter.hidden_ifaces.insert(static_cast<uint16_t>(i));
        }
    }
    trace_window.filter.hidden_nodes.clear();
    for (const pugi::xml_node element : el.children("hidden-node"))
    {
        trace_window.filter.hidden_nodes.emplace(element.attribute("name").as_string());
    }
    trace_window.filter_dirty = true;
}

int64_t TraceWriteCsv(const App& app, const std::string& path)
{
    std::ofstream out(std::filesystem::path(path), std::ios::binary);
    if (!out)
    {
        return -1;
    }
    const auto quoted = [](std::string_view text) -> std::string
    {
        if (text.find_first_of(",\"\n") == std::string_view::npos)
        {
            return std::string(text);
        }
        std::string result = "\"";
        for (const char ch : text)
        {
            result += ch;
            if (ch == '"')
            {
                result += '"';
            }
        }
        return result + '"';
    };
    out << "time,utc,channel,dir,type,id,sender,name,dlc,data,signals,comment\n";
    const uint64_t frame_count = TraceSize(app.trace);
    const int64_t first_ts = frame_count > 0 ? TraceAt(app.trace, 0).ts_ns : 0;
    std::string field;
    std::string line;
    for (uint64_t i = 0; i < frame_count; ++i)
    {
        const BusMessage message = TraceAt(app.trace, i);
        const DbText db = MakeDbText(app, message);
        line.clear();
        std::format_to(std::back_inserter(line), "{:.6f},", static_cast<double>(message.ts_ns - first_ts) * 1e-9);
        {
            using namespace std::chrono;
            std::format_to(std::back_inserter(line), "{:%Y-%m-%d %H:%M:%S},",
                           floor<milliseconds>(sys_time<nanoseconds>(nanoseconds(message.ts_ns))));
        }
        line += quoted(IfaceName(app, message.iface));
        line += HasFlag(message, bus_flag::kTx) ? ",TX," : ",RX,";
        AppendType(line, message);
        line += ',';
        TraceAppendId(line, message, false);
        line += ',';
        line += quoted(db.sender);
        line += ',';
        line += quoted(db.name);
        std::format_to(std::back_inserter(line), ",{},", message.len);
        field.clear();
        TraceAppendData(field, message, false);
        line += field;
        line += ',';
        field.clear();
        AppendSignals(field, app, message);
        line += quoted(field);
        line += ',';
        line += quoted(db.comment.substr(0, db.comment.find('\n')));
        line += '\n';
        out << line;
    }
    return static_cast<int64_t>(frame_count);
}
