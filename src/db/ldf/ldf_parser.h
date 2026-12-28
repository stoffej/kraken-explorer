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
// ============================================================
//  ldf_parser.hpp  –  LIN Description File Parser (C++23)
//  Single-header, no external dependencies
// ============================================================
//
//  Supported sections
//  ------------------
//  LIN_description_file
//  LIN_protocol_version, LIN_speed
//  Node_attributes   (NAD, configured_NAD, initial_NAD, P2_min,
//                     ST_min, N_As_timeout, N_Cr_timeout)
//  Nodes             (Master / Slaves)
//  Signals           (scalar init value; array init values are skipped)
//  Frames            (unconditional)
//  Sporadic_frames
//  Signal_encoding_types  (logical, physical)
//  Signal_representation
//  Schedule_tables   (frame entries; diagnostic / configuration
//                     commands are kept with an empty frame_name)
//
//  Everything else (Channel_name, Event_triggered_frames,
//  Diagnostic_frames, product_id, ...) is skipped brace-aware.
//
//  Unit handling
//  -------------
//  Numbers  : decimal, hex (0x…), binary (0b…), float
//  Suffixes : k / K  → ×1 000
//             M      → ×1 000 000
//  Time     : value alone → seconds
//             ms          → milliseconds  → stored as seconds
//             us / µs     → microseconds  → stored as seconds
//             kbps / bps  → stored as bps (double)
//
//  Usage
//  -----
//  #include "ldf_parser.hpp"
//
//  auto result = ldf::ParseFile("my_bus.ldf");
//  if (!result) { std::cerr << result.error() << '\n'; return 1; }
//  const ldf::LdfFile& ldf = *result;
//
// ============================================================

#include <charconv>
#include <cstdint>
#include <expected>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <exception>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "core/charconv.h"

namespace ldf
{

// ============================================================
//  Data structures
// ============================================================

struct Signal
{
    std::string name;
    uint32_t bit_length = 0;
    uint64_t init_value = 0; // 0 for array init values
    std::string publisher;
};

struct FrameSignalRef
{
    std::string signal_name;
    uint32_t bit_offset = 0;
};

struct Frame
{
    std::string name;
    uint8_t id = 0;
    std::string publisher;
    uint8_t length = 0; // bytes
    std::vector<FrameSignalRef> signals;
};

struct SporadicFrame
{
    std::string name;
    std::vector<std::string> frames;
};

// ---------- Schedule table entries ----------

struct ScheduleTableEntry
{
    std::string frame_name; // empty for MasterReq / SlaveResp / configuration commands
    double delay_s = 0.0;   // in seconds
};

struct ScheduleTable
{
    std::string name;
    std::vector<ScheduleTableEntry> entries;
};

// ---------- Signal encoding ----------

struct LogicalValue
{
    uint32_t signal_value = 0;
    std::string text;
};

struct PhysicalRange
{
    double min_value = 0;
    double max_value = 0;
    double scale = 1;
    double offset = 0;
    std::string unit;
};

using EncodingValue = std::variant<LogicalValue, PhysicalRange>;

struct SignalEncodingType
{
    std::string name;
    std::vector<EncodingValue> values;
};

// ---------- Node attributes ----------

struct NodeAttribute
{
    std::string name;
    uint8_t nad = 0;
    std::optional<uint8_t> configured_nad;
    std::optional<uint8_t> initial_nad;
    double p2_min_s = 0;
    double st_min_s = 0;
    double n_as_timeout_s = 0;
    double n_cr_timeout_s = 0;
};

// ---------- Top-level ----------

struct Nodes
{
    std::string master;
    double master_time_base_s = 0;
    double master_jitter_s = 0;
    std::vector<std::string> slaves;
};

struct LdfFile
{
    std::string lin_protocol_version;
    double lin_speed_bps = 19200; // default 19.2 kbaud

    Nodes nodes;
    std::vector<Signal> signals;
    std::vector<Frame> frames;
    std::vector<SporadicFrame> sporadic_frames;
    std::vector<ScheduleTable> schedule_tables;
    std::vector<SignalEncodingType> signal_encoding_types;
    std::unordered_map<std::string, std::vector<std::string>> signal_representation; // encoding → signals

    std::vector<NodeAttribute> node_attributes;
};

// ============================================================
//  Lexer / tokeniser helpers
// ============================================================

namespace detail
{

// Thrown on syntax errors; a plain struct, caught by type in ldf::parse().
struct ParseError
{
    std::string message;
};

// ---------- character utilities ----------

static bool IsWs(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
static bool IsAlpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static bool IsDigit(char c)
{
    return c >= '0' && c <= '9';
}
static bool IsHexDigit(char c)
{
    return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static bool IsAlnum(char c)
{
    return IsAlpha(c) || IsDigit(c);
}
static bool IsIdent(char c)
{
    return IsAlnum(c) || c == '_' || c == '-' || c == '.';
}

// ============================================================
//  Parser state
// ============================================================

struct LdfParser
{
    std::string src;
    size_t pos = 0;
    int line = 1;
};

// --------------------------------------------------------
//  Low-level helpers
// --------------------------------------------------------

inline char Peek(const LdfParser& parser, size_t off = 0)
{
    size_t i = parser.pos + off;
    return i < parser.src.size() ? parser.src[i] : '\0';
}
inline char Advance(LdfParser& parser)
{
    char character = parser.src[parser.pos++];
    if (character == '\n') ++parser.line;
    return character;
}
inline bool AtEnd(const LdfParser& parser)
{
    return parser.pos >= parser.src.size();
}

inline void SkipWsComments(LdfParser& parser)
{
    while (!AtEnd(parser))
    {
        // whitespace
        if (IsWs(Peek(parser)))
        {
            Advance(parser);
            continue;
        }
        // C++ line comment
        if (Peek(parser) == '/' && Peek(parser, 1) == '/')
        {
            while (!AtEnd(parser) && Peek(parser) != '\n') Advance(parser);
            continue;
        }
        // C block comment
        if (Peek(parser) == '/' && Peek(parser, 1) == '*')
        {
            Advance(parser);
            Advance(parser);
            while (!AtEnd(parser))
            {
                if (Peek(parser) == '*' && Peek(parser, 1) == '/')
                {
                    Advance(parser);
                    Advance(parser);
                    break;
                }
                Advance(parser);
            }
            continue;
        }
        break;
    }
}

inline void Expect(LdfParser& parser, char expected)
{
    SkipWsComments(parser);
    if (AtEnd(parser) || Peek(parser) != expected)
        throw ParseError{std::format("Line {}: expected '{}' got '{}'", parser.line, expected, AtEnd(parser) ? '\0' : Peek(parser))};
    Advance(parser);
    SkipWsComments(parser);
}

inline bool TryChar(LdfParser& parser, char expected)
{
    SkipWsComments(parser);
    if (!AtEnd(parser) && Peek(parser) == expected)
    {
        Advance(parser);
        SkipWsComments(parser);
        return true;
    }
    return false;
}

inline bool TryKeyword(LdfParser& parser, std::string_view keyword)
{
    SkipWsComments(parser);
    if (parser.src.compare(parser.pos, keyword.size(), keyword) == 0 &&
        (parser.pos + keyword.size() >= parser.src.size() || !IsIdent(parser.src[parser.pos + keyword.size()])))
    {
        parser.pos += keyword.size();
        SkipWsComments(parser);
        return true;
    }
    return false;
}

inline std::string ReadIdentifier(LdfParser& parser)
{
    SkipWsComments(parser);
    if (AtEnd(parser) || !IsIdent(Peek(parser)))
        throw ParseError{std::format("Line {}: expected identifier got '{}'", parser.line, Peek(parser))};
    std::string id;
    while (!AtEnd(parser) && IsIdent(Peek(parser))) id += Advance(parser);
    SkipWsComments(parser);
    return id;
}

inline std::string ReadQuotedString(LdfParser& parser)
{
    SkipWsComments(parser);
    // Accept both "2.1" and 2.1 / 2_1 / identifier
    if (Peek(parser) == '"')
    {
        Advance(parser);
        std::string text;
        while (!AtEnd(parser) && Peek(parser) != '"')
        {
            char character = Advance(parser);
            if (character == '\\' && !AtEnd(parser)) text += Advance(parser);
            else text += character;
        }
        if (AtEnd(parser)) throw ParseError{std::string("Unterminated string literal")};
        Advance(parser); // closing "
        SkipWsComments(parser);
        return text;
    }
    // unquoted: read until whitespace, ';', ',', '{'
    if (AtEnd(parser) || (!IsIdent(Peek(parser)) && Peek(parser) != '-' && Peek(parser) != '+'))
        throw ParseError{std::format("Line {}: expected string or identifier, got '{}'", parser.line, Peek(parser))};
    std::string text;
    while (!AtEnd(parser) && Peek(parser) != ';' && Peek(parser) != ',' && Peek(parser) != '{' && !IsWs(Peek(parser))) text += Advance(parser);
    SkipWsComments(parser);
    return text;
}

// --------------------------------------------------------
//  Number / unit parsing
// --------------------------------------------------------

// Read a raw numeric string (decimal / hex / binary / float).
// Returns the value as double and whether it had a decimal point.
inline double ReadRawNumber(LdfParser& parser)
{
    SkipWsComments(parser);
    if (AtEnd(parser)) throw ParseError{std::format("Line {}: expected number", parser.line)};

    // hex
    if (Peek(parser) == '0' && (Peek(parser, 1) == 'x' || Peek(parser, 1) == 'X'))
    {
        parser.pos += 2;
        if (!IsHexDigit(Peek(parser))) throw ParseError{std::format("Line {}: invalid hex literal", parser.line)};
        std::string digits;
        while (IsHexDigit(Peek(parser))) digits += Advance(parser);
        uint64_t value = std::stoull(digits, nullptr, 16);
        return static_cast<double>(value);
    }
    // binary
    if (Peek(parser) == '0' && (Peek(parser, 1) == 'b' || Peek(parser, 1) == 'B'))
    {
        parser.pos += 2;
        std::string digits;
        while (Peek(parser) == '0' || Peek(parser) == '1') digits += Advance(parser);
        if (digits.empty()) throw ParseError{std::format("Line {}: invalid binary literal", parser.line)};
        return static_cast<double>(std::stoull(digits, nullptr, 2));
    }
    // decimal / float
    std::string literal;
    if (Peek(parser) == '-' || Peek(parser) == '+') literal += Advance(parser);
    while (!AtEnd(parser) && (IsDigit(Peek(parser)) || Peek(parser) == '.')) literal += Advance(parser);
    // exponent
    if (!AtEnd(parser) && (Peek(parser) == 'e' || Peek(parser) == 'E'))
    {
        literal += Advance(parser);
        if (!AtEnd(parser) && (Peek(parser) == '+' || Peek(parser) == '-')) literal += Advance(parser);
        while (!AtEnd(parser) && IsDigit(Peek(parser))) literal += Advance(parser);
    }
    double value = 0.0;
    FloatFromChars(literal.data(), literal.data() + literal.size(), value);
    return value;
}

// Multiplier suffix:  k/K → 1e3,  M → 1e6,  (none) → 1
inline double ReadMultiplierSuffix(LdfParser& parser)
{
    if (AtEnd(parser)) return 1.0;
    char suffix = Peek(parser);
    if (suffix == 'k' || suffix == 'K')
    {
        Advance(parser);
        return 1e3;
    }
    if (suffix == 'M')
    {
        Advance(parser);
        return 1e6;
    }
    return 1.0;
}

// Read a speed value → always returns bps as double
// Accepts: 19200  /  19.2k  /  19200 bps  /  19.2 kbps
inline double ReadSpeed(LdfParser& parser)
{
    double speed = ReadRawNumber(parser);
    double mul = ReadMultiplierSuffix(parser);
    speed *= mul;
    // optional unit: bps / kbps
    SkipWsComments(parser);
    if (TryKeyword(parser, "kbps")) speed *= 1e3;
    else TryKeyword(parser, "bps");
    return speed;
}

// Read a time value → returns seconds
// Accepts: 5  /  5ms  /  5 ms  /  500us  /  500 us  /  500µs
inline double ReadTimeS(LdfParser& parser)
{
    double value = ReadRawNumber(parser);
    SkipWsComments(parser);
    // suffix (no whitespace between value and suffix in many LDF files)
    if (TryKeyword(parser, "ms")) return value * 1e-3;
    if (TryKeyword(parser, "us")) return value * 1e-6;
    // µ is multi-byte UTF-8: 0xC2 0xB5
    if ((unsigned char)Peek(parser) == 0xC2 && (unsigned char)Peek(parser, 1) == 0xB5)
    {
        parser.pos += 2;
        SkipWsComments(parser);
        TryKeyword(parser, "s");
        return value * 1e-6;
    }
    if (TryKeyword(parser, "s")) return value;
    return value; // assume seconds
}

// Read an integer (hex / binary / decimal)
inline uint64_t ReadInteger(LdfParser& parser)
{
    return static_cast<uint64_t>(ReadRawNumber(parser));
}

// --------------------------------------------------------
//  Block helpers
// --------------------------------------------------------

inline void SkipUnknownBlock(LdfParser& parser)
{
    // skip until '{' then match braces
    while (!AtEnd(parser) && Peek(parser) != '{') Advance(parser);
    if (AtEnd(parser)) return;
    int depth = 0;
    while (!AtEnd(parser))
    {
        char character = Advance(parser);
        if (character == '{') ++depth;
        else if (character == '}')
        {
            if (--depth == 0) break;
        }
    }
    SkipWsComments(parser);
}

// Skips an unknown "key = value;" or "key { ... }" field (brace-aware).
inline void SkipUnknownField(LdfParser& parser)
{
    while (!AtEnd(parser) && Peek(parser) != ';' && Peek(parser) != '{' && Peek(parser) != '}') Advance(parser);
    if (Peek(parser) == '{') SkipUnknownBlock(parser);
    else TryChar(parser, ';');
}

// identifier {, identifier} ;
inline std::vector<std::string> ReadIdentList(LdfParser& parser)
{
    std::vector<std::string> out;
    do
    {
        out.push_back(ReadIdentifier(parser));
    } while (TryChar(parser, ','));
    Expect(parser, ';');
    return out;
}

// --------------------------------------------------------
//  Section parsers
// --------------------------------------------------------

// --- Nodes ---
inline void LdfParseNodes(LdfParser& parser, Nodes& nodes)
{
    Expect(parser, '{');
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        std::string keyword = ReadIdentifier(parser);
        if (keyword == "Master")
        {
            Expect(parser, ':');
            nodes.master = ReadIdentifier(parser);
            Expect(parser, ',');
            nodes.master_time_base_s = ReadTimeS(parser);
            Expect(parser, ',');
            nodes.master_jitter_s = ReadTimeS(parser);
            Expect(parser, ';');
        }
        else if (keyword == "Slaves")
        {
            Expect(parser, ':');
            nodes.slaves = ReadIdentList(parser);
        }
        else { SkipUnknownField(parser); }
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

// --- Signals ---
inline void LdfParseSignals(LdfParser& parser, std::vector<Signal>& sigs)
{
    Expect(parser, '{');
    SkipWsComments(parser);
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        Signal signal;
        signal.name = ReadIdentifier(parser);
        Expect(parser, ':');
        signal.bit_length = static_cast<uint32_t>(ReadInteger(parser));
        Expect(parser, ',');

        // init value: scalar, or { b0, b1, … } which is consumed and discarded
        if (TryChar(parser, '{'))
        {
            do
            {
                ReadInteger(parser);
            } while (TryChar(parser, ','));
            Expect(parser, '}');
        }
        else { signal.init_value = ReadInteger(parser); }
        Expect(parser, ',');
        signal.publisher = ReadIdentifier(parser);
        // optional subscriber list – discarded
        while (TryChar(parser, ',')) ReadIdentifier(parser);
        Expect(parser, ';');
        sigs.push_back(std::move(signal));
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

// --- Frames ---
inline void LdfParseFrames(LdfParser& parser, std::vector<Frame>& frames)
{
    Expect(parser, '{');
    SkipWsComments(parser);
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        Frame frame;
        frame.name = ReadIdentifier(parser);
        Expect(parser, ':');
        frame.id = static_cast<uint8_t>(ReadInteger(parser));
        Expect(parser, ',');
        frame.publisher = ReadIdentifier(parser);
        Expect(parser, ',');
        frame.length = static_cast<uint8_t>(ReadInteger(parser));
        Expect(parser, '{');
        SkipWsComments(parser);
        while (!AtEnd(parser) && Peek(parser) != '}')
        {
            FrameSignalRef ref;
            ref.signal_name = ReadIdentifier(parser);
            Expect(parser, ',');
            ref.bit_offset = static_cast<uint32_t>(ReadInteger(parser));
            Expect(parser, ';');
            frame.signals.push_back(ref);
            SkipWsComments(parser);
        }
        Expect(parser, '}');
        frames.push_back(std::move(frame));
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

// --- Sporadic frames ---
inline void LdfParseSporadicFrames(LdfParser& parser, std::vector<SporadicFrame>& sporadic_frames)
{
    Expect(parser, '{');
    SkipWsComments(parser);
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        SporadicFrame sporadic_frame;
        sporadic_frame.name = ReadIdentifier(parser);
        Expect(parser, ':');
        sporadic_frame.frames = ReadIdentList(parser);
        sporadic_frames.push_back(std::move(sporadic_frame));
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

// --- Schedule tables ---
inline void LdfParseScheduleTables(LdfParser& parser, std::vector<ScheduleTable>& tables)
{
    Expect(parser, '{');
    SkipWsComments(parser);
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        ScheduleTable schedule_table;
        schedule_table.name = ReadIdentifier(parser);
        Expect(parser, '{');
        SkipWsComments(parser);
        while (!AtEnd(parser) && Peek(parser) != '}')
        {
            ScheduleTableEntry schedule_table_entry;
            std::string cmd = ReadIdentifier(parser);

            // MasterReq / SlaveResp and every "Cmd { args }" configuration command
            // are not frames: skip their arguments and leave frame_name empty.
            if (Peek(parser) == '{') SkipUnknownBlock(parser);
            else if (cmd != "MasterReq" && cmd != "SlaveResp") schedule_table_entry.frame_name = std::move(cmd);

            // delay
            if (!TryKeyword(parser, "delay")) throw ParseError{std::format("Line {}: expected 'delay'", parser.line)};
            schedule_table_entry.delay_s = ReadTimeS(parser);
            Expect(parser, ';');
            schedule_table.entries.push_back(std::move(schedule_table_entry));
            SkipWsComments(parser);
        }
        Expect(parser, '}');
        tables.push_back(std::move(schedule_table));
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

// --- Signal encoding types ---
inline void LdfParseSignalEncodingTypes(LdfParser& parser, std::vector<SignalEncodingType>& enc)
{
    Expect(parser, '{');
    SkipWsComments(parser);
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        SignalEncodingType signal_encoding_type;
        signal_encoding_type.name = ReadIdentifier(parser);
        Expect(parser, '{');
        SkipWsComments(parser);
        while (!AtEnd(parser) && Peek(parser) != '}')
        {
            std::string kind = ReadIdentifier(parser);
            if (kind == "logical_value")
            {
                Expect(parser, ',');
                LogicalValue logical_value;
                logical_value.signal_value = static_cast<uint32_t>(ReadInteger(parser));
                if (Peek(parser) == ',')
                {
                    Advance(parser);
                    SkipWsComments(parser);
                    logical_value.text = ReadQuotedString(parser);
                }
                Expect(parser, ';');
                signal_encoding_type.values.push_back(logical_value);
            }
            else if (kind == "physical_value")
            {
                Expect(parser, ',');
                PhysicalRange physical_range;
                physical_range.min_value = ReadRawNumber(parser);
                Expect(parser, ',');
                physical_range.max_value = ReadRawNumber(parser);
                Expect(parser, ',');
                physical_range.scale = ReadRawNumber(parser);
                Expect(parser, ',');
                physical_range.offset = ReadRawNumber(parser);
                if (Peek(parser) == ',')
                {
                    Advance(parser);
                    SkipWsComments(parser);
                    physical_range.unit = ReadQuotedString(parser);
                }
                Expect(parser, ';');
                signal_encoding_type.values.push_back(physical_range);
            }
            else { SkipUnknownField(parser); } // bcd_value, ascii_value, ...
            SkipWsComments(parser);
        }
        Expect(parser, '}');
        enc.push_back(std::move(signal_encoding_type));
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

// --- Signal representation ---
inline void LdfParseSignalRepresentation(LdfParser& parser,
                                            std::unordered_map<std::string, std::vector<std::string>>& rep)
{
    Expect(parser, '{');
    SkipWsComments(parser);
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        std::string enc = ReadIdentifier(parser);
        Expect(parser, ':');
        auto sigs = ReadIdentList(parser);
        auto& list = rep[enc];
        list.insert(list.end(), sigs.begin(), sigs.end());
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

// --- Node attributes ---
inline void LdfParseNodeAttributes(LdfParser& parser, std::vector<NodeAttribute>& attrs)
{
    Expect(parser, '{');
    SkipWsComments(parser);
    while (!AtEnd(parser) && Peek(parser) != '}')
    {
        NodeAttribute node_attribute;
        node_attribute.name = ReadIdentifier(parser);
        Expect(parser, '{');
        SkipWsComments(parser);
        while (!AtEnd(parser) && Peek(parser) != '}')
        {
            std::string keyword = ReadIdentifier(parser);
            if (keyword == "configured_NAD")
            {
                Expect(parser, '=');
                node_attribute.configured_nad = static_cast<uint8_t>(ReadInteger(parser));
                Expect(parser, ';');
            }
            else if (keyword == "initial_NAD")
            {
                Expect(parser, '=');
                node_attribute.initial_nad = static_cast<uint8_t>(ReadInteger(parser));
                Expect(parser, ';');
            }
            else if (keyword == "NAD")
            {
                Expect(parser, '=');
                node_attribute.nad = static_cast<uint8_t>(ReadInteger(parser));
                Expect(parser, ';');
            }
            else if (keyword == "P2_min")
            {
                Expect(parser, '=');
                node_attribute.p2_min_s = ReadTimeS(parser);
                Expect(parser, ';');
            }
            else if (keyword == "ST_min")
            {
                Expect(parser, '=');
                node_attribute.st_min_s = ReadTimeS(parser);
                Expect(parser, ';');
            }
            else if (keyword == "N_As_timeout")
            {
                Expect(parser, '=');
                node_attribute.n_as_timeout_s = ReadTimeS(parser);
                Expect(parser, ';');
            }
            else if (keyword == "N_Cr_timeout")
            {
                Expect(parser, '=');
                node_attribute.n_cr_timeout_s = ReadTimeS(parser);
                Expect(parser, ';');
            }
            else { SkipUnknownField(parser); } // LIN_protocol, product_id, response_error, configurable_frames, ...
            SkipWsComments(parser);
        }
        Expect(parser, '}');
        attrs.push_back(std::move(node_attribute));
        SkipWsComments(parser);
    }
    Expect(parser, '}');
}

inline LdfFile LdfParse(LdfParser& parser)
{
    LdfFile ldf;
    SkipWsComments(parser);

    // The file MUST begin with "LIN_description_file"
    if (!TryKeyword(parser, "LIN_description_file"))
        throw ParseError{std::string("Expected 'LIN_description_file' at start")};
    Expect(parser, ';');
    SkipWsComments(parser);

    while (parser.pos < parser.src.size())
    {
        std::string keyword = ReadIdentifier(parser);
        SkipWsComments(parser);

        if (keyword == "LIN_protocol_version")
        {
            Expect(parser, '=');
            ldf.lin_protocol_version = ReadQuotedString(parser);
            Expect(parser, ';');
        }
        else if (keyword == "LIN_speed")
        {
            Expect(parser, '=');
            ldf.lin_speed_bps = ReadSpeed(parser);
            Expect(parser, ';');
        }
        else if (keyword == "Nodes") { LdfParseNodes(parser, ldf.nodes); }
        else if (keyword == "Signals") { LdfParseSignals(parser, ldf.signals); }
        else if (keyword == "Frames") { LdfParseFrames(parser, ldf.frames); }
        else if (keyword == "Sporadic_frames") { LdfParseSporadicFrames(parser, ldf.sporadic_frames); }
        else if (keyword == "Schedule_tables") { LdfParseScheduleTables(parser, ldf.schedule_tables); }
        else if (keyword == "Signal_encoding_types") { LdfParseSignalEncodingTypes(parser, ldf.signal_encoding_types); }
        else if (keyword == "Signal_representation") { LdfParseSignalRepresentation(parser, ldf.signal_representation); }
        else if (keyword == "Node_attributes") { LdfParseNodeAttributes(parser, ldf.node_attributes); }
        else
        {
            // Unknown "key = value;" or section – skipped brace-aware
            SkipUnknownField(parser);
        }
        SkipWsComments(parser);
    }
    return ldf;
}

} // namespace detail

// ============================================================
//  Public API
// ============================================================

/// Parse an LDF string.
/// Returns a populated LdfFile on success, or an error message.
[[nodiscard]]
inline std::expected<LdfFile, std::string> Parse(const std::string& source)
{
    try
    {
        detail::LdfParser parser{.src = source};
        return detail::LdfParse(parser);
    }
    catch (const detail::ParseError& e)
    {
        return std::unexpected(e.message);
    }
    catch (const std::exception& e)
    {
        return std::unexpected(std::string("Exception: ") + e.what());
    }
}

/// Parse an LDF file by path.
[[nodiscard]]
inline std::expected<LdfFile, std::string> ParseFile(const std::string& path)
{
    std::ifstream file(path, std::ios::in);
    if (!file) return std::unexpected("Cannot open file: " + path);
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return Parse(buffer.str());
}

} // namespace ldf
