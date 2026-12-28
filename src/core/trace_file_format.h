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

#pragma once

// Trace export formats and the mapping between them, file extensions and the
// format names used by the Python API. Kept free of the trace so the mapping can
// be tested on its own, and shared so the GUI save dialog and the scripting API
// cannot drift apart.

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

enum class TraceFileFormat
{
    kCanDump,    // Linux candump text
    kVectorAsc,  // Vector ASCII
    kVectorMdf,  // Vector MDF4
    kPcap,       // pcap, LINKTYPE_CAN_SOCKETCAN
    kPcapNg,     // pcapng, LINKTYPE_CAN_SOCKETCAN
    kTrc,        // PEAK PCAN trace, version 2.1
    kBlf         // Vector binary logging format
};

inline constexpr std::array<TraceFileFormat, 7> kTraceFileFormats = {
    TraceFileFormat::kCanDump, TraceFileFormat::kVectorAsc, TraceFileFormat::kVectorMdf,
    TraceFileFormat::kPcap, TraceFileFormat::kPcapNg, TraceFileFormat::kTrc, TraceFileFormat::kBlf,
};

// File extension for a format, without the leading dot.
[[nodiscard]] constexpr std::string_view TraceFormatExtension(TraceFileFormat format) noexcept
{
    switch (format)
    {
        case TraceFileFormat::kCanDump:   return "candump";
        case TraceFileFormat::kVectorAsc: return "asc";
        case TraceFileFormat::kVectorMdf: return "mf4";
        case TraceFileFormat::kPcap:      return "pcap";
        case TraceFileFormat::kPcapNg:    return "pcapng";
        case TraceFileFormat::kTrc:       return "trc";
        case TraceFileFormat::kBlf:       return "blf";
    }
    return {};
}

// Format name accepted by the scripting API.
[[nodiscard]] constexpr std::string_view TraceFormatName(TraceFileFormat format) noexcept
{
    return format == TraceFileFormat::kVectorMdf ? "mdf" : TraceFormatExtension(format);
}

// Resolves an explicit format name. Accepts the canonical names above plus a few
// obvious aliases, ignoring case and surrounding whitespace. Returns nullopt for
// anything else -- callers report the error rather than guessing.
[[nodiscard]] inline std::optional<TraceFileFormat> TraceFormatFromName(std::string_view name)
{
    constexpr std::string_view kSpace = " \t\n\r\f\v";
    const auto first = name.find_first_not_of(kSpace);
    if (first == std::string_view::npos)
    {
        return std::nullopt;
    }
    // ponytail: trim duplicates core/text.h; including it here clashes with ui/replay.cpp's iequals until T70.
    std::string key(name.substr(first, name.find_last_not_of(kSpace) - first + 1));
    std::ranges::transform(key, key.begin(), [](unsigned char character) { return static_cast<char>(std::tolower(character)); });

    if (key == "candump" || key == "log")                  { return TraceFileFormat::kCanDump; }
    if (key == "asc" || key == "vector_asc")               { return TraceFileFormat::kVectorAsc; }
    if (key == "mdf" || key == "mf4" || key == "mdf4")     { return TraceFileFormat::kVectorMdf; }
    if (key == "pcap")                                     { return TraceFileFormat::kPcap; }
    if (key == "pcapng")                                   { return TraceFileFormat::kPcapNg; }
    if (key == "trc")                                      { return TraceFileFormat::kTrc; }
    if (key == "blf")                                      { return TraceFileFormat::kBlf; }
    return std::nullopt;
}

// Infers the format from a file name's extension (text after the last dot).
[[nodiscard]] inline std::optional<TraceFileFormat> TraceFormatFromPath(std::string_view path)
{
    const auto dot = path.rfind('.');
    return dot == std::string_view::npos ? std::nullopt : TraceFormatFromName(path.substr(dot + 1));
}
