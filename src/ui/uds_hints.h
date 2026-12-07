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

// Hints for the UDS window's fields: does a value follow ISO 14229-1 (UDS), ISO 15765-2 (ISO-TP)
// and ISO 15765-4 (OBD on CAN)? Every function returns "" when it does, otherwise a tooltip text.
// They only warn: the window still sends what was typed. No ImGui here, so the rules are testable.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// The window's field parsers, so a hint judges exactly what is sent.
// Hex, optional 0x and leading spaces, at most 29 bits.
[[nodiscard]] std::optional<uint32_t> uds_parse_hex_id(std::string_view s);
[[nodiscard]] std::optional<uint8_t> uds_parse_u8_hex(std::string_view s);
// Decimal >= 0, else `fallback`.
[[nodiscard]] int uds_parse_int(std::string_view s, int fallback);

// Request / response id pair of the manual target (ids already parsed).
[[nodiscard]] std::string uds_hint_ids(uint32_t tx, uint32_t rx, bool extended);
// A one-byte hex field whose unparsable text silently becomes `fallback`; `empty_ok`: empty = off.
[[nodiscard]] std::string uds_hint_byte(std::string_view text, uint8_t fallback, bool empty_ok = false);
// A hex id field (sweep range, DID scan range) whose unparsable text becomes `fallback`; above
// `max` it is out of range.
[[nodiscard]] std::string uds_hint_hex_id(std::string_view text, uint32_t fallback, uint32_t max);
// A millisecond field whose unparsable text becomes `fallback`. `iso` > 0: the ISO value, and
// `iso_is_min`: lower values are below it (P2 / P2*), else any other value differs (N_Bs / N_Cr).
[[nodiscard]] std::string uds_hint_ms(std::string_view text, int fallback, int iso, bool iso_is_min, std::string_view what);
[[nodiscard]] std::string uds_hint_dtc_mask(std::string_view text);
[[nodiscard]] std::string uds_hint_did(uint16_t did, bool write);
[[nodiscard]] std::string uds_hint_rid(uint16_t rid);
// SecurityAccess level as typed (hex): the seed request sends level | 1.
[[nodiscard]] std::string uds_hint_security_level(std::string_view text);
// A hand-written request (Raw tab).
[[nodiscard]] std::string uds_hint_raw(std::span<const uint8_t> req);
