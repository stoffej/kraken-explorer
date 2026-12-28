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

// Frame-level BusMessage behaviour: payload length and DLC, identifier/flag
// separation and the display formatters. These are the invariants every driver
// relies on when it builds a frame, so a change here breaks all of them at once.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <string>

#include "core/bus_message.h"

TEST_CASE("default constructed frame is an empty classic CAN RX frame")
{
    const BusMessage message;

    CHECK(message.id == 0);
    CHECK(message.flags == 0);
    CHECK(message.errors == 0);
    CHECK(message.len == 0);
    CHECK(message.dlc == 0);
    CHECK(message.type == BusType::kCan);
    CHECK(!IsErrorFrame(message));
    CHECK(!HasFlag(message, bus_flag::kTx));
}

// set_length stores a byte count, not a DLC code: 12 means 12 bytes (DLC 9).
TEST_CASE("set_length stores the length verbatim and keeps dlc in sync")
{
    // Classic CAN, then the CAN FD steps, then the boundary.
    // ISO 11898-1:2015 Table 5 DLC for each length (a partial FD step rounds up).
    constexpr struct { int len; uint8_t dlc; } kRows[] = {
        { 0, 0 }, { 1, 1 }, { 8, 8 }, { 12, 9 }, { 16, 10 }, { 20, 11 },
        { 24, 12 }, { 32, 13 }, { 48, 14 }, { 49, 15 }, { 63, 15 }, { 64, 15 },
    };
    for (const auto& row : kRows)
    {
        CAPTURE(row.len);
        BusMessage message;
        SetLength(message, row.len);
        CHECK(message.len == row.len);
        CHECK(message.dlc == row.dlc);
    }
}

// Documents a deliberately surprising fallback: a length outside 0..64 is
// coerced to 8, not clamped to 64 and not rejected.
TEST_CASE("out-of-range length falls back to eight")
{
    for (const int length : { -1, 65, 100, 255 })
    {
        CAPTURE(length);
        BusMessage message;
        SetLength(message, length);
        CHECK(message.len == 8);
        CHECK(message.dlc == 8);
    }
}

// The DLC code table and bus_length_to_dlc must be inverses for the valid FD
// lengths; otherwise a frame sent out comes back with a different length.
TEST_CASE("dlc table and bus_length_to_dlc round trip")
{
    constexpr std::array<uint8_t, 16> kIsoLengths = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64 };
    CHECK(kBusDlcLengths == kIsoLengths);

    for (uint8_t dlc = 0; dlc < 16; ++dlc)
    {
        CAPTURE(dlc);
        CHECK(BusLengthToDlc(kIsoLengths[dlc]) == dlc);
    }
}

TEST_CASE("can_id masks to 11 or 29 bits by the extended flag")
{
    CHECK(CanId(BusMessage{ .id = 0x123 }) == 0x123);
    CHECK(CanId(BusMessage{ .id = 0x1FFFFFFF, .flags = bus_flag::kExtended }) == 0x1FFFFFFF);
    CHECK(CanId(BusMessage{ .id = 0xFFFFFFFF, .flags = bus_flag::kExtended }) == 0x1FFFFFFF);

    // The stored id is untouched; only the view is masked.
    BusMessage message{ .id = 0x1ABCDEF, .flags = bus_flag::kExtended | bus_flag::kRtr };
    message.flags &= ~bus_flag::kExtended;
    CHECK(CanId(message) == 0x5EF);
    message.flags |= bus_flag::kExtended;
    CHECK(CanId(message) == 0x1ABCDEF);
    CHECK(HasFlag(message, bus_flag::kRtr));
}

// Unlike the pre-port setId(), a large id does NOT imply an extended frame: the
// parser or driver sets bus_flag::extended explicitly (DBC: bit 31 of the raw id).
TEST_CASE("large id does not imply extended")
{
    const BusMessage message{ .id = 0x800 };
    CHECK(!HasFlag(message, bus_flag::kExtended));
    CHECK(CanId(message) == 0x000);
}

TEST_CASE("error frame is any errors bit, independent of flags")
{
    BusMessage message{ .id = 0x1FFFFFFF, .flags = bus_flag::kFd | bus_flag::kBrs };
    CHECK(!IsErrorFrame(message));

    message.errors = bus_error::kCrc;
    CHECK(IsErrorFrame(message));
    CHECK(HasFlag(message, bus_flag::kFd));
    CHECK(HasFlag(message, bus_flag::kBrs));
    CHECK(message.id == 0x1FFFFFFF);

    message.errors = 0;
    CHECK(!IsErrorFrame(message));
}

TEST_CASE("append_id")
{
    std::string text;
    AppendId(text, BusMessage{ .id = 0x12 });
    CHECK(text == "0x012");

    text.clear();
    AppendId(text, BusMessage{ .id = 0x1ABCDEF0, .flags = bus_flag::kExtended });
    CHECK(text == "0x1ABCDEF0");

    text.clear();
    AppendId(text, BusMessage{ .id = 0x3C, .type = BusType::kLin });
    CHECK(text == "0x3C");

    // Appends rather than overwrites, so a reused buffer can build a row.
    AppendId(text, BusMessage{ .id = 0x7FF });
    CHECK(text == "0x3C0x7FF");
}

// Settings "Data display: Hex / ASCII": non-printable bytes render as '.', one
// token per byte (space-separated) so per-byte colouring still works.
TEST_CASE("append_bytes hex and ascii")
{
    constexpr uint8_t kBytes[] = { 'A', 0x00, '!', 0x7F, 0x01, 0xFF };

    std::string text;
    AppendBytes(text, kBytes, true);
    CHECK(text == "A . ! . . . ");

    text.clear();
    AppendBytes(text, kBytes, false);
    CHECK(text == "41 00 21 7F 01 FF");

    text.clear();
    AppendBytes(text, {}, false);
    AppendBytes(text, {}, true);
    CHECK(text.empty());
}

TEST_CASE("append_error_flags")
{
    std::string text;
    AppendErrorFlags(text, bus_error::kAck | bus_error::kCrc);
    CHECK(text == "ERROR: ACK+CRC");

    text.clear();
    AppendErrorFlags(text, 0);
    CHECK(text == "ERROR");
}

TEST_CASE("append_data picks payload, error flags or nothing")
{
    BusMessage message{ .id = 0x100 };
    std::string text;
    AppendData(text, message, false);
    CHECK(text.empty());

    SetLength(message, 3);
    message.data[0] = 0x01;
    message.data[1] = 'B';
    message.data[2] = 0xFF;
    AppendData(text, message, false);
    CHECK(text == "01 42 FF");

    text.clear();
    AppendData(text, message, true);
    CHECK(text == ". B . ");

    text.clear();
    message.errors = bus_error::kBusOff;
    AppendData(text, message, false);
    CHECK(text == "ERROR: BUSOFF");
}
