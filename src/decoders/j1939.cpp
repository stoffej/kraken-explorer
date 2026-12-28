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

#include <algorithm>
#include <format>

#include "decoders/decoders.h"

namespace
{

// RX and TX traffic get independent session slots (see SessionKey() in
// uds.cpp for why), and the interface/channel is folded in too, since SA/DA
// pairs can collide across separate buses. DA is part of the key so concurrent
// BAM and RTS sessions from the same SA stay apart.
[[nodiscard]] uint64_t TpSessionKey(const BusMessage& frame) noexcept
{
    const uint8_t source_address = frame.id & 0xFF;
    const uint8_t destination_address = (frame.id >> 8) & 0xFF;
    uint32_t key32 = (static_cast<uint32_t>(source_address) << 8) | destination_address;
    if (HasFlag(frame, bus_flag::kTx))
    {
        key32 |= 0x10000u;
    }
    return (static_cast<uint64_t>(frame.iface) << 32) | key32;
}

void FillHeaderMetadata(ProtocolMessage& out, uint32_t id)
{
    out.metadata.clear();
    out.metadata["Priority"] = (id >> 26) & 0x7;
    out.metadata["Reserved"] = (id >> 25) & 1;
    out.metadata["Data Page"] = (id >> 24) & 1;
    out.metadata["PDU Format"] = (id >> 16) & 0xFF;
    out.metadata["PDU Specific"] = (id >> 8) & 0xFF;
    out.metadata["Source Address"] = id & 0xFF;
}

} // namespace

DecodeStatus J1939Decode(J1939Decoder& j1939_decoder, const BusMessage& frame, ProtocolMessage& out)
{
    if (IsErrorFrame(frame) || HasFlag(frame, bus_flag::kRtr) || !HasFlag(frame, bus_flag::kExtended))
    {
        return DecodeStatus::kIgnored;
    }

    const int len = std::min<int>(frame.len, kBusMaxDataBytes);
    const auto& b = frame.data;
    const uint32_t id = frame.id;
    const uint32_t pgn = J1939Pgn(id);
    const uint64_t key = TpSessionKey(frame);

    if (pgn == 0x00EC00) // TP.CM
    {
        if (len < 8)
        {
            return DecodeStatus::kIgnored;
        }
        const uint8_t control = b[0];

        if (control == 32 || control == 16) // BAM (32) or RTS (16)
        {
            auto& session = j1939_decoder.sessions[key];
            session.pgn = b[5] | (static_cast<uint32_t>(b[6]) << 8) | (static_cast<uint32_t>(b[7]) << 16);
            session.expected_size = b[1] | (b[2] << 8);
            session.expected_packets = b[3];
            session.received_packets = 0;
            session.data.clear();
            session.frames.assign(1, frame);
            return DecodeStatus::kConsumed;
        }

        // CTS (17), End of Message Ack (19), Connection Abort (255)
        if (control == 255)
        {
            j1939_decoder.sessions.erase(key);
        }
        return j1939_decoder.sessions.contains(key) ? DecodeStatus::kConsumed : DecodeStatus::kIgnored;
    }

    if (pgn == 0x00EB00) // TP.DT
    {
        const auto it = j1939_decoder.sessions.find(key);
        if (it == j1939_decoder.sessions.end())
        {
            return DecodeStatus::kIgnored;
        }
        auto& j1939_session = it->second;

        // J1939-21: DT byte 0 = packet number, 1-based
        if (len < 1 || b[0] != static_cast<uint8_t>(j1939_session.received_packets + 1))
        {
            j1939_decoder.sessions.erase(it);
            return DecodeStatus::kIgnored;
        }

        j1939_session.received_packets++;
        j1939_session.frames.push_back(frame);

        // Guard against malformed DT frames with DLC < 8
        for (int i = 1; i < std::min(8, len) && static_cast<int>(j1939_session.data.size()) < j1939_session.expected_size; ++i)
        {
            j1939_session.data.push_back(b[i]);
        }

        if (j1939_session.received_packets < j1939_session.expected_packets && static_cast<int>(j1939_session.data.size()) < j1939_session.expected_size)
        {
            return DecodeStatus::kConsumed;
        }

        out.ts_ns = j1939_session.frames.front().ts_ns;
        out.protocol = "J1939";
        out.id = j1939_session.pgn;
        out.type = MessageType::kRequest;
        out.name = J1939PgnName(j1939_session.pgn);
        out.description.clear();
        FillHeaderMetadata(out, j1939_session.frames.front().id); // from the TP.CM header frame
        out.payload = std::move(j1939_session.data);
        out.raw_frames = std::move(j1939_session.frames);
        j1939_decoder.sessions.erase(it);
        return DecodeStatus::kCompleted;
    }

    // Single-packet PGN
    const uint8_t source_address = id & 0xFF;
    const uint8_t pdu_format = (id >> 16) & 0xFF;
    const uint8_t pdu_specific = (id >> 8) & 0xFF;

    // PGNs 0xDA00/0xDB00 (PDU1) are reserved for peer-to-peer diagnostic
    // communication. ISO 15765-4/UDS-on-CAN extended addressing reuses
    // this exact 29-bit ID scheme (e.g. 0x18DAxxyy), so single frames
    // here are UDS traffic, not generic J1939 data - let the UDS decoder
    // have a chance at them instead of swallowing them as J1939.
    if (pdu_format == 0xDA || pdu_format == 0xDB)
    {
        return DecodeStatus::kIgnored;
    }

    out.payload.assign(b.begin(), b.begin() + len);
    out.raw_frames.assign(1, frame);
    out.protocol = "J1939";
    out.ts_ns = frame.ts_ns;
    out.id = pgn;
    out.type = MessageType::kRequest;
    out.name = J1939PgnName(pgn);
    out.description = (pdu_format < 240)
        ? std::format("PDU1 (Peer-to-Peer) from SA [0x{:02x}] to DA [0x{:02x}]", source_address, pdu_specific)
        : std::format("PDU2 (Broadcast) from SA [0x{:02x}]", source_address);
    FillHeaderMetadata(out, id);
    return DecodeStatus::kCompleted;
}

uint32_t J1939Pgn(uint32_t id) noexcept
{
    const uint32_t pdu_format = (id >> 16) & 0xFF;
    uint32_t pgn = (id >> 8) & 0x3FF00; // EDP, DP and PF
    if (pdu_format >= 240)
    {
        pgn |= (id >> 8) & 0xFF; // PDU2: PS is a group extension
    }
    return pgn;
}

std::string J1939PgnName(uint32_t pgn)
{
    switch (pgn)
    {
        case 0xFEEC: return "Vehicle Identification (VIN)";
        case 0xF004: return "Electronic Engine Controller 1 (EEC1)";
        case 0xFEEF: return "Engine Fluid Level/Pressure";
        case 0xFEE5: return "Engine Hours/Revolutions";
        case 0xFEF1: return "Cruise Control/Vehicle Speed";
        case 0xF000: return "Torque/Speed Control";
        case 0xFECA: return "Active Diagnostic Trouble Codes";
        case 0xFECB: return "Previously Active DTCs";
        case 0xFEDA: return "Software Identification";
        case 0xFEDB: return "ECU Identification Information";
        default:     return std::format("PGN: 0x{:04x}", pgn);
    }
}
