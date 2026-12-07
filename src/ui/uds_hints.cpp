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

#include "ui/uds_hints.h"

#include <charconv>
#include <format>

#include "core/bus_message.h"

// ponytail: the rules are from ISO 14229-1:2013 / 15765-2:2016 / 15765-4 as remembered, not checked
// against the texts; correct a range here when the standard says otherwise.

std::optional<uint32_t> uds_parse_hex_id(std::string_view s)
{
    while (!s.empty() && s.front() == ' ')
    {
        s.remove_prefix(1);
    }
    if (s.starts_with("0x") || s.starts_with("0X"))
    {
        s.remove_prefix(2);
    }
    uint32_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size() || v > can_id_mask_extended)
    {
        return std::nullopt;
    }
    return v;
}

std::optional<uint8_t> uds_parse_u8_hex(std::string_view s)
{
    const auto v = uds_parse_hex_id(s);
    return v && *v <= 0xFF ? std::optional<uint8_t>(static_cast<uint8_t>(*v)) : std::nullopt;
}

int uds_parse_int(std::string_view s, int fallback)
{
    int v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return ec == std::errc{} && end == s.data() + s.size() && v >= 0 ? v : fallback;
}

std::string uds_hint_ids(uint32_t tx, uint32_t rx, bool extended)
{
    if (tx == rx)
    {
        return "Request and response id are the same: the tester cannot tell its requests from the answers.";
    }
    if (!extended)
    {
        if (tx == 0x7DF)
        {
            return "7DF is the OBD functional (broadcast) request id (ISO 15765-4); physical requests use 7E0-7E7.\n"
                   "A multi-frame request cannot be sent functionally.";
        }
        if (tx >= 0x7E0 && tx <= 0x7E7 && rx != tx + 8)
        {
            return std::format("ISO 15765-4 pairs request 7E0-7E7 with response 7E8-7EF (request + 8): expected {:03X}.", tx + 8);
        }
        return {};
    }
    // Normal fixed addressing: priority, PF 0xDA (physical) / 0xDB (functional), target, source.
    const uint32_t pf_tx = (tx >> 16) & 0xFF;
    if (pf_tx == 0xDB)
    {
        return "PF DB is functional addressing (ISO 15765-2 normal fixed); physical requests use 18DA<target><tester>.\n"
               "A multi-frame request cannot be sent functionally.";
    }
    if (pf_tx != 0xDA)
    {
        return "Not ISO 15765-2 normal fixed addressing (18DA<target><tester>): fine for a vendor scheme, "
               "but the response id is not implied.";
    }
    const uint32_t swapped = (tx & 0x1FFF0000) | ((tx & 0xFF) << 8) | ((tx >> 8) & 0xFF);
    if ((rx & 0x00FFFFFF) != (swapped & 0x00FFFFFF))
    {
        return std::format("Normal fixed addressing answers with target and source swapped: expected {:08X}.", swapped);
    }
    return {};
}

std::string uds_hint_byte(std::string_view text, uint8_t fallback, bool empty_ok)
{
    if (text.empty() && empty_ok)
    {
        return {};
    }
    if (!uds_parse_u8_hex(text))
    {
        return empty_ok ? std::string("Not a hex byte (00-FF): sent as if empty (off).")
                        : std::format("Not a hex byte (00-FF): {:02X} is sent.", fallback);
    }
    return {};
}

std::string uds_hint_hex_id(std::string_view text, uint32_t fallback, uint32_t max)
{
    const auto v = uds_parse_hex_id(text);
    if (!v)
    {
        return std::format("Not a hex number: {:X} is used.", fallback);
    }
    if (*v > max)
    {
        return std::format("Above {:X}, the largest value here.", max);
    }
    return {};
}

std::string uds_hint_ms(std::string_view text, int fallback, int iso, bool iso_is_min, std::string_view what)
{
    int v = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc{} || end != text.data() + text.size() || v < 0)
    {
        return std::format("Not a number of milliseconds: {} ms is used.", fallback);
    }
    if (iso > 0 && (iso_is_min ? v < iso : v != iso))
    {
        return iso_is_min ? std::format("Below the ISO {} of {} ms: an ECU answering within the standard can time out.", what, iso)
                          : std::format("ISO 15765-2 sets {} to {} ms.", what, iso);
    }
    return {};
}

std::string uds_hint_dtc_mask(std::string_view text)
{
    const auto v = uds_parse_u8_hex(text);
    if (!v)
    {
        return "Not a hex byte (00-FF): FF is sent.";
    }
    if (*v == 0)
    {
        return "Status mask 00 matches no DTC (ISO 14229-1 19 02): the answer is always empty.";
    }
    return {};
}

std::string uds_hint_did(uint16_t did, bool write)
{
    if (did <= 0x00FF)
    {
        return "DIDs 0000-00FF are reserved by ISO 14229-1.";
    }
    if (did >= 0xF200 && did <= 0xF2FF)
    {
        return "F200-F2FF are periodic DIDs: read with ReadDataByPeriodicIdentifier (2A), not 22 / 2E.";
    }
    if (did >= 0xF300 && did <= 0xF3FF)
    {
        return "F300-F3FF are dynamically defined DIDs: they exist only after DynamicallyDefineDataIdentifier (2C).";
    }
    if (write && did == 0xF186)
    {
        return "F186 (active diagnostic session) is read-only: change the session with 10.";
    }
    return {};
}

std::string uds_hint_rid(uint16_t rid)
{
    if (rid <= 0x00FF)
    {
        return "Routine ids 0000-00FF are reserved by ISO 14229-1.";
    }
    if (rid == 0xFF00)
    {
        return "FF00 is eraseMemory (ISO 14229-1): normally only in the programming session, after security access.";
    }
    if (rid == 0xFF01)
    {
        return "FF01 is checkProgrammingDependencies (ISO 14229-1): used at the end of programming.";
    }
    return {};
}

std::string uds_hint_security_level(std::string_view text)
{
    const auto v = uds_parse_u8_hex(text);
    if (!v)
    {
        return "Not a hex byte (00-FF): nothing can be sent.";
    }
    const uint8_t seed = *v | 1;
    std::string out;
    if ((*v & 1) == 0)
    {
        out = std::format("requestSeed uses odd sub-functions: {:02X} is sent (sendKey {:02X}).\n", seed, seed + 1);
    }
    if (*v == 0x00 || seed == 0x7F)
    {
        out += "00 and 7F are reserved by ISO 14229-1.";
    }
    else if (*v >= 0x80)
    {
        out += "Bit 7 is suppressPosRspMsgIndication: the ECU sends no seed back.";
    }
    else if (seed >= 0x43 && seed <= 0x5E)
    {
        out += "43-5E are reserved by ISO 14229-1 (ISO 26021-2).";
    }
    while (!out.empty() && out.back() == '\n')
    {
        out.pop_back();
    }
    return out;
}

std::string uds_hint_raw(std::span<const uint8_t> req)
{
    if (req.empty())
    {
        return {};
    }
    const uint8_t sid = req[0];
    if (sid == 0x7F)
    {
        return "7F is the negative response SID, not a request.";
    }
    if ((sid >= 0x50 && sid <= 0x7E) || (sid >= 0xC3 && sid <= 0xC8))
    {
        return std::format("{:02X} is a positive response SID (request {:02X} + 40), not a request.", sid, sid - 0x40);
    }
    // Lengths of the services whose requests have a fixed shape.
    const std::size_t n = req.size();
    const auto need = [&](bool ok, std::string_view shape)
    { return ok ? std::string() : std::format("{:02X} request is {}; this one has {} byte{}.", sid, shape, n, n == 1 ? "" : "s"); };
    switch (sid)
    {
    case 0x10:
        return need(n == 2, "2 bytes: 10 <session>");
    case 0x11:
        return need(n == 2, "2 bytes: 11 <reset type>");
    case 0x3E:
        return need(n == 2, "2 bytes: 3E 00 / 3E 80");
    case 0x14:
        return need(n == 4, "4 bytes: 14 <3-byte group>");
    case 0x22:
        return need(n >= 3 && n % 2 == 1, "22 followed by one or more 2-byte DIDs");
    case 0x2E:
        return need(n >= 4, "at least 4 bytes: 2E <DID> <data>");
    case 0x27:
        if (n >= 2 && (req[1] & 0x7F) % 2 == 0)
        {
            return need(n >= 3, "sendKey (even sub-function) with the key: 27 <level+1> <key>");
        }
        return need(n >= 2, "at least 2 bytes: 27 <level>");
    case 0x31:
        return need(n >= 4, "at least 4 bytes: 31 <01|02|03> <routine id>");
    case 0x19:
    case 0x85:
        return need(n >= 2, std::format("at least 2 bytes: {:02X} <sub-function>", sid));
    case 0x28:
        return need(n >= 3, "at least 3 bytes: 28 <control> <communication type>");
    default:
        return {};
    }
}
