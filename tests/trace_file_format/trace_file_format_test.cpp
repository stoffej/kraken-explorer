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

// Trace export format resolution.
//
// Both the GUI save dialog and kraken.save_trace() route through this mapping,
// so picking the wrong format here means silently writing a file whose contents
// do not match its extension. The ".pcap" / ".pcapng" pair is the trap: one is a
// suffix of the other, and an ordering mistake writes plain pcap into a .pcapng.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>

#include "core/trace_file_format.h"

TEST_CASE("format from path")
{
    struct Row { const char* path; TraceFileFormat expected; };
    constexpr Row kRows[] = {
        { "/tmp/run.candump", TraceFileFormat::kCanDump },
        { "/tmp/run.log",     TraceFileFormat::kCanDump },
        { "/tmp/run.asc",     TraceFileFormat::kVectorAsc },
        { "/tmp/run.mf4",     TraceFileFormat::kVectorMdf },
        { "/tmp/run.mdf",     TraceFileFormat::kVectorMdf },
        { "/tmp/run.mdf4",    TraceFileFormat::kVectorMdf },
        { "/tmp/run.pcap",    TraceFileFormat::kPcap },
        { "/tmp/run.pcapng",  TraceFileFormat::kPcapNg },
        { "/tmp/run.trc",     TraceFileFormat::kTrc },
        { "run.asc",          TraceFileFormat::kVectorAsc },   // bare name
    };
    for (const Row& row : kRows)
    {
        CAPTURE(row.path);
        CHECK(TraceFormatFromPath(row.path) == row.expected);
    }
}

TEST_CASE("format from path is case-insensitive")
{
    for (const char* path : { "/tmp/RUN.ASC", "/tmp/run.Asc", "/tmp/run.aSC" })
    {
        CAPTURE(path);
        CHECK(TraceFormatFromPath(path) == TraceFileFormat::kVectorAsc);
    }
    CHECK(TraceFormatFromPath("/tmp/run.PCAPNG") == TraceFileFormat::kPcapNg);
}

// "pcap" is a suffix of "pcapng"; a naive ends_with chain gets this wrong.
TEST_CASE("pcapng is not mistaken for pcap")
{
    CHECK(TraceFormatFromPath("/tmp/capture.pcapng") == TraceFileFormat::kPcapNg);
    CHECK(TraceFormatFromPath("/tmp/capture.pcap") == TraceFileFormat::kPcap);

    // A name that merely contains "pcap" must key off the real extension.
    CHECK(TraceFormatFromPath("/tmp/pcap-notes.asc") == TraceFileFormat::kVectorAsc);
    CHECK(TraceFormatFromPath("/tmp/my.pcapng.asc") == TraceFileFormat::kVectorAsc);
}

// Callers report an error rather than guessing; the GUI applies its own ASC
// default on top of a nullopt, the scripting API raises.
TEST_CASE("format from path rejects unknown extensions")
{
    for (const char* path : { "/tmp/run", "/tmp/run.", "/tmp/run.txt", "/tmp/run.csv",
                              "", "." })
    {
        CAPTURE(path);
        CHECK_FALSE(TraceFormatFromPath(path).has_value());
    }
}

// The last dot decides, not the first -- a dotted directory must not be read as
// the extension.
TEST_CASE("format from path handles dots in directories")
{
    CHECK(TraceFormatFromPath("/home/u/my.traces/run.asc") == TraceFileFormat::kVectorAsc);
    CHECK_FALSE(TraceFormatFromPath("/home/u/my.traces/run").has_value());
}

TEST_CASE("format from name")
{
    struct Row { const char* name; TraceFileFormat expected; };
    constexpr Row kRows[] = {
        { "candump", TraceFileFormat::kCanDump },
        { "asc",     TraceFileFormat::kVectorAsc },
        { "mdf",     TraceFileFormat::kVectorMdf },
        { "pcap",    TraceFileFormat::kPcap },
        { "pcapng",  TraceFileFormat::kPcapNg },
        { "trc",     TraceFileFormat::kTrc },
        // aliases
        { "log",        TraceFileFormat::kCanDump },
        { "vector_asc", TraceFileFormat::kVectorAsc },
        { "mf4",        TraceFileFormat::kVectorMdf },
        { "mdf4",       TraceFileFormat::kVectorMdf },
        // case and surrounding whitespace
        { "ASC",       TraceFileFormat::kVectorAsc },
        { "PcapNg",    TraceFileFormat::kPcapNg },
        { "  asc  ",   TraceFileFormat::kVectorAsc },
        { "\tpcap\n",  TraceFileFormat::kPcap },
    };
    for (const Row& row : kRows)
    {
        CAPTURE(row.name);
        CHECK(TraceFormatFromName(row.name) == row.expected);
    }
}

TEST_CASE("format from name rejects unknown names")
{
    for (const char* name : { "", "  ", "csv", "vector", "asc2", "pcap ng" })
    {
        CAPTURE(name);
        CHECK_FALSE(TraceFormatFromName(name).has_value());
    }
}

// Guards against a new enumerator being added without its name/extension case,
// which the switch statements would otherwise return an empty string for.
TEST_CASE("every format has a name and an extension")
{
    for (const TraceFileFormat format : kTraceFileFormats)
    {
        CHECK_FALSE(TraceFormatName(format).empty());
        CHECK_FALSE(TraceFormatExtension(format).empty());
    }
}

// Every name the error messages advertise must actually resolve.
TEST_CASE("canonical names are all supported")
{
    for (const TraceFileFormat format : kTraceFileFormats)
    {
        const std::string_view name = TraceFormatName(format);
        CAPTURE(name);
        CHECK(TraceFormatFromName(name) == format);
    }
}

// A file named with a format's own extension must resolve back to that format.
TEST_CASE("extensions round-trip through format from path")
{
    for (const TraceFileFormat format : kTraceFileFormats)
    {
        const std::string path = "/tmp/trace." + std::string(TraceFormatExtension(format));
        CAPTURE(path);
        CHECK(TraceFormatFromPath(path) == format);
    }
}
