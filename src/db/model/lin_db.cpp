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

#include "lin_db.h"

#include <algorithm>
#include <ranges>
#include <type_traits>
#include <unordered_map>

#include "db/ldf/ldf_parser.h"

namespace
{

// Fills the resolved fields of a schedule entry; an unknown frame keeps the defaults.
void ResolveEntry(LinScheduleEntry& entry, const ldf::LdfFile& ldf)
{
    if (const auto frame = std::ranges::find(ldf.frames, entry.frame_name, &ldf::Frame::name); frame != ldf.frames.end())
    {
        entry.frame_id = frame->id;
        entry.dlc = frame->length;
        entry.publisher_name = frame->publisher;
        entry.is_master_publisher = (frame->publisher == ldf.nodes.master);
    }
}

[[nodiscard]] LinScheduleTable ConvertSchedule(const ldf::ScheduleTable& tbl, const ldf::LdfFile& ldf)
{
    std::unordered_map<std::string, const ldf::SporadicFrame*> sporadic_by_name;
    for (const auto& sporadic : ldf.sporadic_frames)
    {
        sporadic_by_name.emplace(sporadic.name, &sporadic);
    }

    LinScheduleTable out{.name = tbl.name};
    for (const auto& table_entry : tbl.entries)
    {
        if (table_entry.frame_name.empty())
        {
            continue; // MasterReq / SlaveResp / configuration command
        }
        const auto delay_ms = static_cast<uint8_t>(std::clamp(table_entry.delay_s * 1000.0, 0.0, 255.0));

        // A sporadic group expands to one entry per underlying unconditional frame.
        if (const auto it = sporadic_by_name.find(table_entry.frame_name); it != sporadic_by_name.end())
        {
            for (const auto& name : it->second->frames)
            {
                LinScheduleEntry entry{.frame_name = name, .delay_ms = delay_ms, .is_sporadic = true};
                ResolveEntry(entry, ldf);
                out.entries.push_back(std::move(entry));
            }
            continue;
        }

        LinScheduleEntry entry{.frame_name = table_entry.frame_name, .delay_ms = delay_ms};
        ResolveEntry(entry, ldf);
        out.entries.push_back(std::move(entry));
    }
    return out;
}

} // namespace

bool LinDbLoad(LinDb& db, const std::string& path)
{
    auto result = ldf::ParseFile(path);
    if (!result)
    {
        db.last_error = result.error();
        return false;
    }
    const ldf::LdfFile& ldf = *result;

    LinDb out{
        .path = path,
        .protocol_version = ldf.lin_protocol_version,
        .speed_bps = ldf.lin_speed_bps,
        .master_node = ldf.nodes.master,
        .slave_nodes = ldf.nodes.slaves,
        .master_timebase_ms = ldf.nodes.master_time_base_s * 1000.0,
        .master_jitter_ms = ldf.nodes.master_jitter_s * 1000.0,
    };

    for (const auto& attr : ldf.node_attributes)
    {
        out.diag_timings[attr.name] = LinDiagTiming{
            .p2_min_ms = static_cast<uint16_t>(attr.p2_min_s * 1000.0),
            .st_min_ms = static_cast<uint16_t>(attr.st_min_s * 1000.0),
            .n_as_ms = static_cast<uint16_t>(attr.n_as_timeout_s * 1000.0),
            .n_cr_ms = static_cast<uint16_t>(attr.n_cr_timeout_s * 1000.0),
        };
        // Prefer configured_NAD, then initial_NAD, then NAD.
        out.node_nads[attr.name] = attr.configured_nad ? *attr.configured_nad
                                 : attr.initial_nad    ? *attr.initial_nad
                                                       : attr.nad;
    }

    for (const auto& tbl : ldf.schedule_tables)
    {
        out.schedule_tables.push_back(ConvertSchedule(tbl, ldf));
    }

    std::unordered_map<std::string, const ldf::SignalEncodingType*> sig_encoding;
    for (const auto& [enc_name, sig_names] : ldf.signal_representation)
    {
        const auto enc = std::ranges::find(ldf.signal_encoding_types, enc_name, &ldf::SignalEncodingType::name);
        if (enc == ldf.signal_encoding_types.end())
        {
            continue;
        }
        for (const auto& sig_name : sig_names)
        {
            sig_encoding.emplace(sig_name, &*enc);
        }
    }

    std::unordered_map<std::string, const ldf::Signal*> sig_defs;
    for (const auto& sig : ldf.signals)
    {
        sig_defs.emplace(sig.name, &sig);
    }

    for (const auto& ldf_frame : ldf.frames)
    {
        LinFrame frame{
            .id = ldf_frame.id,
            .name = ldf_frame.name,
            .publisher = ldf_frame.publisher,
            .length = ldf_frame.length,
        };

        for (const auto& ref : ldf_frame.signals)
        {
            LinSignal sig{.name = ref.signal_name, .bit_offset = static_cast<uint8_t>(ref.bit_offset)};

            if (const auto it = sig_defs.find(ref.signal_name); it != sig_defs.end())
            {
                sig.bit_length = static_cast<uint8_t>(it->second->bit_length);
                sig.publisher = it->second->publisher;
                sig.init_value = it->second->init_value;
            }

            if (const auto it = sig_encoding.find(ref.signal_name); it != sig_encoding.end())
            {
                for (const auto& enc_val : it->second->values)
                {
                    std::visit(
                        [&](const auto& encoding)
                        {
                            using T = std::decay_t<decltype(encoding)>;
                            if constexpr (std::is_same_v<T, ldf::PhysicalRange>)
                            {
                                sig.factor = encoding.scale;
                                sig.offset = encoding.offset;
                                sig.min = encoding.min_value;
                                sig.max = encoding.max_value;
                                sig.unit = encoding.unit;
                            }
                            else if constexpr (std::is_same_v<T, ldf::LogicalValue>)
                            {
                                sig.value_table[encoding.signal_value] = encoding.text;
                            }
                        },
                        enc_val);
                }
            }
            frame.signals.push_back(std::move(sig));
        }
        out.frames[ldf_frame.id] = std::move(frame);
    }

    db = std::move(out);
    return true;
}

const LinFrame* LinDbFindFrame(const LinDb& db, std::string_view name)
{
    const auto frames = db.frames | std::views::values;
    const auto it = std::ranges::find(frames, name, &LinFrame::name);
    return it != frames.end() ? &*it : nullptr;
}

std::string LinDbDiagNode(const LinDb& db, bool master, std::string_view slave)
{
    return master ? (db.slave_nodes.empty() ? std::string{} : db.slave_nodes.front()) : std::string(slave);
}

LinDiagTiming LinDbDiagTiming(const LinDb& db, std::string_view node)
{
    const auto it = db.diag_timings.find(node);
    return (it != db.diag_timings.end()) ? it->second : LinDiagTiming{};
}

uint8_t LinDbNodeNad(const LinDb& db, std::string_view node)
{
    const auto it = db.node_nads.find(node);
    return (it != db.node_nads.end()) ? it->second : 0;
}

const LinSignal* LinFrameFindSignal(const LinFrame& frame, std::string_view name)
{
    const auto it = std::ranges::find(frame.signals, name, &LinSignal::name);
    return it != frame.signals.end() ? &*it : nullptr;
}

uint64_t LinSignalExtractRaw(const LinSignal& sig, std::span<const uint8_t> data) noexcept
{
    uint64_t raw = 0;
    for (int i = 0; i < sig.bit_length && i < 64; ++i)
    {
        const uint32_t bit_pos = sig.bit_offset + static_cast<uint32_t>(i);
        const uint32_t byte_idx = bit_pos / 8;
        if (byte_idx < data.size() && ((data[byte_idx] >> (bit_pos % 8)) & 1u))
        {
            raw |= uint64_t{1} << i;
        }
    }
    return raw;
}

double LinSignalRawToPhysical(const LinSignal& sig, uint64_t raw) noexcept
{
    return static_cast<double>(raw) * sig.factor + sig.offset;
}

double LinSignalExtractPhysical(const LinSignal& sig, std::span<const uint8_t> data) noexcept
{
    return LinSignalRawToPhysical(sig, LinSignalExtractRaw(sig, data));
}

std::string_view LinSignalValueName(const LinSignal& sig, uint64_t value)
{
    const auto it = sig.value_table.find(value);
    return (it != sig.value_table.end()) ? std::string_view(it->second) : std::string_view();
}
