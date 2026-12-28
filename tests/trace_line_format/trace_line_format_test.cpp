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

// Text trace lines shared by the trace export and the TraceRecorder, and the ASC
// CAN FD parser used by the replay window.
//
// The CAN FD writer used to emit "<flags> 0 0 <len> <len>" instead of the Vector
// "<BRS> <ESI> <DLC> <len>". It survived because our own replay parser
// read exactly that wrong layout back. So the reference lines here are verbatim
// python-can 4.6.1 output (can.ASCWriter / can.CanutilsLogWriter), and the DLC
// table is ISO 11898-1:2015 Table 5 -- never Kraken Explorer output.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "core/bus_message.h"
#include "core/trace_line_format.h"

namespace
{

std::vector<std::string_view> Tokens(std::string_view line)
{
    std::vector<std::string_view> out;
    size_t i = 0;
    while (i < line.size())
    {
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) { ++i; }
        const size_t start = i;
        while (i < line.size() && !std::isspace(static_cast<unsigned char>(line[i]))) { ++i; }
        if (i > start)
        {
            out.push_back(line.substr(start, i - start));
        }
    }
    return out;
}

// First `count` tokens joined by single spaces, upper-cased.
std::string Normalized(std::string_view line, size_t count = SIZE_MAX)
{
    const auto parts = Tokens(line);
    std::string out;
    for (size_t i = 0; i < parts.size() && i < count; ++i)
    {
        if (i) { out += ' '; }
        out += parts[i];
    }
    std::ranges::transform(out, out.begin(), [](unsigned char character) { return static_cast<char>(std::toupper(character)); });
    return out;
}

std::vector<uint8_t> Sequence(int count)
{
    std::vector<uint8_t> bytes;
    for (int i = 0; i < count; ++i)
    {
        bytes.push_back(static_cast<uint8_t>(i));
    }
    return bytes;
}

std::string Repeated(std::string_view text, int count, std::string_view sep = "")
{
    std::string out;
    for (int i = 0; i < count; ++i)
    {
        if (i) { out += sep; }
        out += text;
    }
    return out;
}

BusMessage FdMessage(uint32_t id, bool extended, bool brs, bool rx, int64_t timestamp_us, const std::vector<uint8_t>& data)
{
    BusMessage message{ .id = id, .flags = bus_flag::kFd, .ts_ns = timestamp_us * 1000 };
    if (extended) { message.flags |= bus_flag::kExtended; }
    if (brs)      { message.flags |= bus_flag::kBrs; }
    if (!rx)      { message.flags |= bus_flag::kTx; }
    SetLength(message, static_cast<int>(data.size()));
    std::ranges::copy(data, message.data.begin());
    return message;
}

// python-can can.ASCWriter, verbatim, for:
//   Message(timestamp=0.00, arbitration_id=0x456,      is_fd, bitrate_switch, channel=1, rx, data=00..0B)
//   Message(timestamp=0.01, arbitration_id=0x18DAF110, is_fd, extended,       channel=0, tx, data=A5 x 64)
//   Message(timestamp=0.02, arbitration_id=0x7E0,      is_fd, bitrate_switch, channel=0, rx, data=01 02 03)
// (python-can channels are 0-based, ASC channels 1-based.)
const std::string kAscFd12 =
    " 0.000000 CANFD   2 Rx        456                                   1 0 9 12 "
    "00 01 02 03 04 05 06 07 08 09 0A 0B        0    0     3000        0        0        0        0        0";
const std::string kAscFd64 = " 0.010000 CANFD   1 Tx   18DAF110x                                   0 0 f 64 "
    + Repeated("A5", 64, " ")
    + "        0    0     1000        0        0        0        0        0";
const std::string kAscFd3 =
    " 0.020000 CANFD   1 Rx        7E0                                   1 0 3  3 "
    "01 02 03        0    0     3000        0        0        0        0        0";

}


TEST_CASE("CAN FD length to DLC rounds up")
{
    struct Row { int length; int dlc; };
    constexpr Row kRows[] = {
        { 0, 0 }, { 8, 8 }, { 12, 9 }, { 13, 10 }, { 20, 11 }, { 24, 12 }, { 25, 13 }, { 48, 14 }, { 49, 15 }, { 64, 15 },
    };
    for (const Row& row : kRows)
    {
        CAPTURE(row.length);
        CHECK(BusLengthToDlc(row.length) == row.dlc);
    }
}

TEST_CASE("ASC CAN FD line matches python-can")
{
    struct Row
    {
        const char* name;
        const std::string& reference;
        uint32_t id;
        bool extended, brs, rx;
        int channel;
        int64_t timestamp_us;
        std::vector<uint8_t> data;
    };
    const Row rows[] = {
        { "12 bytes, BRS", kAscFd12, 0x456, false, true, true, 2, 0, Sequence(12) },
        { "64 bytes, extended, TX", kAscFd64, 0x18DAF110, true, false, false, 1, 10000, std::vector<uint8_t>(64, 0xA5) },
        { "3 bytes", kAscFd3, 0x7E0, false, true, true, 1, 20000, { 1, 2, 3 } },
    };
    for (const Row& row : rows)
    {
        SUBCASE(row.name)
        {
            const BusMessage message = FdMessage(row.id, row.extended, row.brs, row.rx, row.timestamp_us, row.data);
            std::string line;
            AppendAscLine(line, message, 0, row.channel);
            // time CANFD channel dir id BRS ESI DLC length data...; python-can appends
            // optional duration/CRC/bit-timing fields after the data, which Kraken Explorer omits.
            CHECK(Normalized(line) == Normalized(row.reference, 9 + row.data.size()));
        }
    }
}

TEST_CASE("ASC remote frame line matches python-can: DLC, no data (T87b a1 F7)")
{
    // python-can 4.6 can.ASCWriter for Message(timestamp=0, arbitration_id=0x124, is_remote_frame=True,
    // dlc=3, channel=0), verbatim; Kraken Explorer adds the "Length = ..." suffix after it.
    const std::string reference = " 0.000000 1  124             Rx   r 3 ";
    BusMessage message{ .id = 0x124, .flags = bus_flag::kRtr };
    SetLength(message, 3);
    std::ranges::fill(message.data, 0xAA); // must not leak into the line
    std::string line;
    AppendAscLine(line, message, 0, 1);
    CHECK(Normalized(line.substr(0, line.find("Length"))) == Normalized(reference));
}

TEST_CASE("candump CAN FD line matches python-can")
{
    struct Row
    {
        const char* name;
        std::string reference;
        const char* iface;
        uint32_t id;
        bool extended, brs;
        std::vector<uint8_t> data;
    };
    // python-can can.CanutilsLogWriter; its trailing R/T direction marker is not
    // part of the candump -L format and is ignored.
    const Row rows[] = {
        { "12 bytes, BRS", "(0.000000) can1 456##1000102030405060708090A0B R", "can1", 0x456, false, true, Sequence(12) },
        { "64 bytes, extended", "(0.000000) can0 18DAF110##0" + Repeated("A5", 64) + " T", "can0", 0x18DAF110, true, false,
          std::vector<uint8_t>(64, 0xA5) },
        { "3 bytes", "(0.000000) can0 7E0##1010203 R", "can0", 0x7E0, false, true, { 1, 2, 3 } },
    };
    for (const Row& row : rows)
    {
        SUBCASE(row.name)
        {
            const BusMessage message = FdMessage(row.id, row.extended, row.brs, true, 0, row.data);
            std::string line;
            AppendCandumpLine(line, message, row.iface);
            auto reference = Tokens(row.reference);
            reference.resize(3);
            CHECK(Tokens(line) == reference);
        }
    }
}

TEST_CASE("candump error frame per linux/can/error.h")
{
    struct Row { const char* name; uint16_t errors; const char* expected; };
    // can_id = CAN_ERR_FLAG | error classes, 8-byte payload, per <linux/can/error.h>.
    // python-can's CanutilsLogWriter writes an unclassified error as 20000080#.
    constexpr Row kRows[] = {
        { "generic", bus_error::kGeneric, "(0.000000) can0 20000080#0000000000000000" },
        { "bus off: CAN_ERR_BUSOFF", bus_error::kBusOff, "(0.000000) can0 20000040#0000000000000000" },
        { "restarted: CAN_ERR_RESTARTED", bus_error::kRestarted, "(0.000000) can0 20000100#0000000000000000" },
        { "warning: CAN_ERR_CRTL, data[1] RX_WARNING | TX_WARNING", bus_error::kErrorWarning,
          "(0.000000) can0 20000004#000C000000000000" },
        { "passive: CAN_ERR_CRTL, data[1] RX_PASSIVE | TX_PASSIVE", bus_error::kErrorPassive,
          "(0.000000) can0 20000004#0030000000000000" },
        { "active: CAN_ERR_CRTL, data[1] CAN_ERR_CRTL_ACTIVE", bus_error::kErrorActive,
          "(0.000000) can0 20000004#0040000000000000" },
        { "stuff: CAN_ERR_PROT | BUSERROR, data[2] CAN_ERR_PROT_STUFF", bus_error::kStuff,
          "(0.000000) can0 20000088#0000040000000000" },
        { "crc: CAN_ERR_PROT | BUSERROR, data[3] CAN_ERR_PROT_LOC_CRC_SEQ", bus_error::kCrc,
          "(0.000000) can0 20000088#0000000800000000" },
        { "overrun: CAN_ERR_CRTL, data[1] CAN_ERR_CRTL_RX_OVERFLOW", bus_error::kOverrun,
          "(0.000000) can0 20000004#0001000000000000" },
        { "ack + bit: CAN_ERR_ACK | PROT | BUSERROR, data[2] CAN_ERR_PROT_BIT", bus_error::kAck | bus_error::kBit,
          "(0.000000) can0 200000A8#0000010000000000" },
        { "tx timeout: CAN_ERR_TX_TIMEOUT", bus_error::kTxTimeout, "(0.000000) can0 20000001#0000000000000000" },
    };
    for (const Row& row : kRows)
    {
        CAPTURE(row.name);
        const BusMessage message{ .errors = row.errors };
        REQUIRE(IsErrorFrame(message));
        std::string line;
        AppendCandumpLine(line, message, "can0");
        CHECK(line == row.expected);
    }
}

TEST_CASE("candump timestamp is exact seconds.microseconds")
{
    const BusMessage message{ .id = 0x123, .ts_ns = 1700000000123456789LL };
    std::string line;
    AppendCandumpLine(line, message, "vcan0");
    CHECK(line == "(1700000000.123456) vcan0 123#");
}

TEST_CASE("candump interface names keep one field")
{
    const BusMessage message{ .id = 0x123 };
    std::string line;
    AppendCandumpLine(line, message, "PCAN-USB (USB1)");
    CHECK(line == "(0.000000) PCAN-USB_(USB1) 123#");
}

TEST_CASE("parse ASC CAN FD line")
{
    struct Row
    {
        const char* name;
        std::string line;
        uint32_t id;
        bool extended, brs, rx;
        int channel;
        std::vector<uint8_t> data;
    };
    const Row rows[] = {
        { "python-can 12 bytes", kAscFd12, 0x456, false, true, true, 2, Sequence(12) },
        { "python-can 64 bytes", kAscFd64, 0x18DAF110, true, false, false, 1, std::vector<uint8_t>(64, 0xA5) },
        { "python-can 3 bytes", kAscFd3, 0x7E0, false, true, true, 1, { 1, 2, 3 } },
        // Vector allows a symbolic frame name between id and BRS.
        { "symbolic name", " 0.020000 CANFD   1 Rx        7E0  EngineData  1 0 3  3 01 02 03", 0x7E0, false, true, true, 1,
          { 1, 2, 3 } },
        // Written by older versions before the writer was fixed; existing traces must keep loading.
        { "legacy layout",
          "   0.030000 CANFD   2 Rx             456 1 0 0 12 12 00 01 02 03 04 05 06 07 08 09 0A 0B ", 0x456, false, true,
          true, 2, Sequence(12) },
    };
    for (const Row& row : rows)
    {
        SUBCASE(row.name)
        {
            BusMessage message;
            REQUIRE(ParseAscCanfdLine(Tokens(row.line), message));
            CHECK(HasFlag(message, bus_flag::kFd));
            CHECK(message.id == row.id);
            CHECK(HasFlag(message, bus_flag::kExtended) == row.extended);
            CHECK(HasFlag(message, bus_flag::kBrs) == row.brs);
            CHECK(!HasFlag(message, bus_flag::kTx) == row.rx);
            CHECK(message.iface == row.channel);
            REQUIRE(message.len == row.data.size());
            CHECK(std::equal(row.data.begin(), row.data.end(), message.data.begin()));
        }
    }
}

TEST_CASE("parse ASC CAN FD rejects malformed lines")
{
    const std::string twelve_bytes = "00 01 02 03 04 05 06 07 08 09 0A 0B";
    const std::string lines[] = {
        " 0.0 CANFD 1 Rx 456 1 0 8 12 " + twelve_bytes,   // DLC disagrees with length
        " 0.0 CANFD 1 Rx 456 1 0 9 12 00 01 02",           // data truncated
        " 0.0 CANFD 1 Rx zz 1 0 3 3 01 02 03",             // bad id
        " 0.0 CANFD 1 Rx 456 1 0 3 3 01 1FF 03",           // byte out of range
        " 0.0 CANFD 1 Rx",                                 // too short
        "   0.000000 1  123             Rx   d 8 11 22 33 44 55 66 77 88",  // classic CAN line
    };
    for (const std::string& line : lines)
    {
        CAPTURE(line);
        BusMessage message;
        CHECK_FALSE(ParseAscCanfdLine(Tokens(line), message));
    }
}

// PEAK .trc. Expected values are python-can 4.6.1 can.TRCReader output for the
// same lines (;$STARTTIME=45000.5 -> 1678881600 s); reference lines are verbatim
// can.TRCWriter output, except that PEAK numbers messages from 1, python-can from 0.
namespace
{

constexpr int64_t kTrcStartNs = 1678881600LL * 1000000000LL;

TrcLayout MakeTrcLayout(std::initializer_list<std::string_view> header)
{
    TrcLayout layout;
    for (const std::string_view line : header)
    {
        ParseTrcHeaderLine(line, layout);
    }
    return layout;
}

struct TrcRow
{
    const char* line;
    int64_t offset_ns;
    uint32_t id;
    uint16_t flags;
    int bus;
    std::vector<uint8_t> data;  // RTR: length only
};

void CheckTrc(const TrcLayout& layout, const TrcRow& trc_row)
{
    CAPTURE(trc_row.line);
    BusMessage message;
    REQUIRE(ParseTrcLine(Tokens(trc_row.line), layout, message));
    CHECK(message.ts_ns == kTrcStartNs + trc_row.offset_ns);
    CHECK(message.id == trc_row.id);
    CHECK(message.flags == trc_row.flags);
    CHECK(message.iface == trc_row.bus);
    CHECK(!IsErrorFrame(message));
    REQUIRE(message.len == trc_row.data.size());
    CHECK(std::equal(trc_row.data.begin(), trc_row.data.end(), message.data.begin()));
}

}

TEST_CASE("parse TRC 1.1 lines")
{
    using namespace bus_flag;
    const TrcLayout layout = MakeTrcLayout({ ";$FILEVERSION=1.1\r", ";$STARTTIME=45000.5\r" });
    CHECK(layout.start_ns == kTrcStartNs);
    const TrcRow rows[] = {
        { "     1)      1059.9  Rx         0300  7  00 00 00 00 04 00 00", 1059900000, 0x300, 0, 1, { 0, 0, 0, 0, 4, 0, 0 } },
        { "     2)      1283.2  Tx     18EFC867  8  01 02 03 04 05 06 07 08", 1283200000, 0x18EFC867, kExtended | kTx, 1,
          { 1, 2, 3, 4, 5, 6, 7, 8 } },
        { "     3)      1500.0  Rx         0400  4  RTR", 1500000000, 0x400, kRtr, 1, { 0, 0, 0, 0 } },
    };
    for (const TrcRow& trc_row : rows)
    {
        CheckTrc(layout, trc_row);
    }
    BusMessage message;
    CHECK_FALSE(ParseTrcLine(Tokens("    11)     21017.0  Warng  FFFFFFFF  4  00 00 00 08  BUSHEAVY"), layout, message));
}

TEST_CASE("parse TRC 2.0 lines")
{
    using namespace bus_flag;
    const TrcLayout layout = MakeTrcLayout({ ";$FILEVERSION=2.0", ";$STARTTIME=45000.5", ";$COLUMNS=N,O,T,I,d,l,D" });
    const TrcRow rows[] = {
        { "      1      1059.900 DT     0300 Rx 7  00 00 00 00 04 00 00", 1059900000, 0x300, 0, 1, { 0, 0, 0, 0, 4, 0, 0 } },
        { "      2      1753.227 FD     0400 Rx 12  01 02 03 04 05 06 07 08 09 0A 0B 0C", 1753227000, 0x400, kFd, 1,
          { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 } },
        { "      3      1800.001 FB 18EFC867 Tx 3  AA BB CC", 1800001000, 0x18EFC867, kExtended | kTx | kFd | kBrs, 1,
          { 0xAA, 0xBB, 0xCC } },
        { "      4      1900.000 RR     0123 Rx 2", 1900000000, 0x123, kRtr, 1, { 0, 0 } },
    };
    for (const TrcRow& trc_row : rows)
    {
        CheckTrc(layout, trc_row);
    }
}

TEST_CASE("parse TRC 2.1 lines")
{
    using namespace bus_flag;
    const TrcLayout layout = MakeTrcLayout({ ";$FILEVERSION=2.1", ";$STARTTIME=45000.5", ";$COLUMNS=N,O,T,B,I,d,R,L,D" });
    const TrcRow rows[] = {
        { "      1      1059.900 DT 1     0300 Rx -  7    00 00 00 00 04 00 00", 1059900000, 0x300, 0, 1,
          { 0, 0, 0, 0, 4, 0, 0 } },
        // L is the DLC code: 9 = 12 bytes.
        { "      2      1753.227 FB 2     0400 Tx -  9    01 02 03 04 05 06 07 08 09 0A 0B 0C", 1753227000, 0x400,
          kTx | kFd | kBrs, 2, { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 } },
        // FE / BI: ESI set (not tracked by BusMessage).
        { "      3      1800.001 FE 1 18EFC867 Rx -  3    AA BB CC", 1800001000, 0x18EFC867, kExtended | kFd | kBrs, 1,
          { 0xAA, 0xBB, 0xCC } },
        { "      4      1900.000 RR 2     0123 Rx -  2", 1900000000, 0x123, kRtr, 2, { 0, 0 } },
    };
    for (const TrcRow& trc_row : rows)
    {
        CheckTrc(layout, trc_row);
    }

    // Error frames: python-can skips ER lines; per the PEAK TRC spec they carry
    // error type, direction, position and the two error counters.
    BusMessage message;
    REQUIRE(ParseTrcLine(Tokens("      5      2000.000 ER 1     -    Rx -  5    04 00 08 00 00"), layout, message));
    CHECK(IsErrorFrame(message));
    CHECK(message.ts_ns == kTrcStartNs + 2000000000);

    CHECK_FALSE(ParseTrcLine(Tokens("      6      2100.000 DT 1     0300 Rx -  3    00 01"), layout, message));   // truncated
    CHECK_FALSE(ParseTrcLine(Tokens("      7      2200.000 ST 1     -    Rx -  4    00 00 00 04"), layout, message)); // status
    CHECK_FALSE(ParseTrcLine(Tokens("      8      2300.000 DT 1     zz   Rx -  1    00"), layout, message));         // bad id
}

TEST_CASE("TRC line matches python-can")
{
    // can.TRCWriter: "      0         0.000 DT  1     0123 Rx -  3    11 22 33"
    //                "      1        10.500 DT  2 18DAF110 Tx -  3    AA BB CC"
    const int64_t start = 1757000000LL * 1000000000LL;
    BusMessage a{ .id = 0x123, .ts_ns = start };
    SetLength(a, 3);
    a.data = { 0x11, 0x22, 0x33 };
    BusMessage message{ .id = 0x18DAF110, .flags = bus_flag::kExtended | bus_flag::kTx, .ts_ns = start + 10500000 };
    SetLength(message, 3);
    message.data = { 0xAA, 0xBB, 0xCC };

    std::string line;
    AppendTrcLine(line, a, 1, start, 1);
    CHECK(line == "      1         0.000 DT  1     0123 Rx -  3    11 22 33");
    line.clear();
    AppendTrcLine(line, message, 2, start, 2);
    CHECK(line == "      2        10.500 DT  2 18DAF110 Tx -  3    AA BB CC");

    // Header: python-can writes the same three key lines for this start time.
    std::string header;
    AppendTrcHeader(header, start);
    CHECK(header.starts_with(";$FILEVERSION=2.1\r\n;$STARTTIME=45904.648148148146\r\n;$COLUMNS=N,O,T,B,I,d,R,L,D\r\n"));
}
