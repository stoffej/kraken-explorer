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

inline char Peek(const LdfParser& p, size_t off = 0)
{
    size_t i = p.pos + off;
    return i < p.src.size() ? p.src[i] : '\0';
}
inline char Advance(LdfParser& p)
{
    char c = p.src[p.pos++];
    if (c == '\n') ++p.line;
    return c;
}
inline bool AtEnd(const LdfParser& p)
{
    return p.pos >= p.src.size();
}

inline void SkipWsComments(LdfParser& p)
{
    while (!AtEnd(p))
    {
        // whitespace
        if (IsWs(Peek(p)))
        {
            Advance(p);
            continue;
        }
        // C++ line comment
        if (Peek(p) == '/' && Peek(p, 1) == '/')
        {
            while (!AtEnd(p) && Peek(p) != '\n') Advance(p);
            continue;
        }
        // C block comment
        if (Peek(p) == '/' && Peek(p, 1) == '*')
        {
            Advance(p);
            Advance(p);
            while (!AtEnd(p))
            {
                if (Peek(p) == '*' && Peek(p, 1) == '/')
                {
                    Advance(p);
                    Advance(p);
                    break;
                }
                Advance(p);
            }
            continue;
        }
        break;
    }
}

inline void Expect(LdfParser& p, char c)
{
    SkipWsComments(p);
    if (AtEnd(p) || Peek(p) != c)
        throw ParseError{std::format("Line {}: expected '{}' got '{}'", p.line, c, AtEnd(p) ? '\0' : Peek(p))};
    Advance(p);
    SkipWsComments(p);
}

inline bool TryChar(LdfParser& p, char c)
{
    SkipWsComments(p);
    if (!AtEnd(p) && Peek(p) == c)
    {
        Advance(p);
        SkipWsComments(p);
        return true;
    }
    return false;
}

inline bool TryKeyword(LdfParser& p, std::string_view kw)
{
    SkipWsComments(p);
    if (p.src.compare(p.pos, kw.size(), kw) == 0 &&
        (p.pos + kw.size() >= p.src.size() || !IsIdent(p.src[p.pos + kw.size()])))
    {
        p.pos += kw.size();
        SkipWsComments(p);
        return true;
    }
    return false;
}

inline std::string ReadIdentifier(LdfParser& p)
{
    SkipWsComments(p);
    if (AtEnd(p) || !IsIdent(Peek(p)))
        throw ParseError{std::format("Line {}: expected identifier got '{}'", p.line, Peek(p))};
    std::string id;
    while (!AtEnd(p) && IsIdent(Peek(p))) id += Advance(p);
    SkipWsComments(p);
    return id;
}

inline std::string ReadQuotedString(LdfParser& p)
{
    SkipWsComments(p);
    // Accept both "2.1" and 2.1 / 2_1 / identifier
    if (Peek(p) == '"')
    {
        Advance(p);
        std::string s;
        while (!AtEnd(p) && Peek(p) != '"')
        {
            char c = Advance(p);
            if (c == '\\' && !AtEnd(p)) s += Advance(p);
            else s += c;
        }
        if (AtEnd(p)) throw ParseError{std::string("Unterminated string literal")};
        Advance(p); // closing "
        SkipWsComments(p);
        return s;
    }
    // unquoted: read until whitespace, ';', ',', '{'
    if (AtEnd(p) || (!IsIdent(Peek(p)) && Peek(p) != '-' && Peek(p) != '+'))
        throw ParseError{std::format("Line {}: expected string or identifier, got '{}'", p.line, Peek(p))};
    std::string s;
    while (!AtEnd(p) && Peek(p) != ';' && Peek(p) != ',' && Peek(p) != '{' && !IsWs(Peek(p))) s += Advance(p);
    SkipWsComments(p);
    return s;
}

// --------------------------------------------------------
//  Number / unit parsing
// --------------------------------------------------------

// Read a raw numeric string (decimal / hex / binary / float).
// Returns the value as double and whether it had a decimal point.
inline double ReadRawNumber(LdfParser& p)
{
    SkipWsComments(p);
    if (AtEnd(p)) throw ParseError{std::format("Line {}: expected number", p.line)};

    // hex
    if (Peek(p) == '0' && (Peek(p, 1) == 'x' || Peek(p, 1) == 'X'))
    {
        p.pos += 2;
        if (!IsHexDigit(Peek(p))) throw ParseError{std::format("Line {}: invalid hex literal", p.line)};
        std::string s;
        while (IsHexDigit(Peek(p))) s += Advance(p);
        uint64_t v = std::stoull(s, nullptr, 16);
        return static_cast<double>(v);
    }
    // binary
    if (Peek(p) == '0' && (Peek(p, 1) == 'b' || Peek(p, 1) == 'B'))
    {
        p.pos += 2;
        std::string s;
        while (Peek(p) == '0' || Peek(p) == '1') s += Advance(p);
        if (s.empty()) throw ParseError{std::format("Line {}: invalid binary literal", p.line)};
        return static_cast<double>(std::stoull(s, nullptr, 2));
    }
    // decimal / float
    std::string s;
    if (Peek(p) == '-' || Peek(p) == '+') s += Advance(p);
    while (!AtEnd(p) && (IsDigit(Peek(p)) || Peek(p) == '.')) s += Advance(p);
    // exponent
    if (!AtEnd(p) && (Peek(p) == 'e' || Peek(p) == 'E'))
    {
        s += Advance(p);
        if (!AtEnd(p) && (Peek(p) == '+' || Peek(p) == '-')) s += Advance(p);
        while (!AtEnd(p) && IsDigit(Peek(p))) s += Advance(p);
    }
    double v = 0.0;
    FloatFromChars(s.data(), s.data() + s.size(), v);
    return v;
}

// Multiplier suffix:  k/K → 1e3,  M → 1e6,  (none) → 1
inline double ReadMultiplierSuffix(LdfParser& p)
{
    if (AtEnd(p)) return 1.0;
    char c = Peek(p);
    if (c == 'k' || c == 'K')
    {
        Advance(p);
        return 1e3;
    }
    if (c == 'M')
    {
        Advance(p);
        return 1e6;
    }
    return 1.0;
}

// Read a speed value → always returns bps as double
// Accepts: 19200  /  19.2k  /  19200 bps  /  19.2 kbps
inline double ReadSpeed(LdfParser& p)
{
    double v = ReadRawNumber(p);
    double mul = ReadMultiplierSuffix(p);
    v *= mul;
    // optional unit: bps / kbps
    SkipWsComments(p);
    if (TryKeyword(p, "kbps")) v *= 1e3;
    else TryKeyword(p, "bps");
    return v;
}

// Read a time value → returns seconds
// Accepts: 5  /  5ms  /  5 ms  /  500us  /  500 us  /  500µs
inline double ReadTimeS(LdfParser& p)
{
    double v = ReadRawNumber(p);
    SkipWsComments(p);
    // suffix (no whitespace between value and suffix in many LDF files)
    if (TryKeyword(p, "ms")) return v * 1e-3;
    if (TryKeyword(p, "us")) return v * 1e-6;
    // µ is multi-byte UTF-8: 0xC2 0xB5
    if ((unsigned char)Peek(p) == 0xC2 && (unsigned char)Peek(p, 1) == 0xB5)
    {
        p.pos += 2;
        SkipWsComments(p);
        TryKeyword(p, "s");
        return v * 1e-6;
    }
    if (TryKeyword(p, "s")) return v;
    return v; // assume seconds
}

// Read an integer (hex / binary / decimal)
inline uint64_t ReadInteger(LdfParser& p)
{
    return static_cast<uint64_t>(ReadRawNumber(p));
}

// --------------------------------------------------------
//  Block helpers
// --------------------------------------------------------

inline void SkipUnknownBlock(LdfParser& p)
{
    // skip until '{' then match braces
    while (!AtEnd(p) && Peek(p) != '{') Advance(p);
    if (AtEnd(p)) return;
    int depth = 0;
    while (!AtEnd(p))
    {
        char c = Advance(p);
        if (c == '{') ++depth;
        else if (c == '}')
        {
            if (--depth == 0) break;
        }
    }
    SkipWsComments(p);
}

// Skips an unknown "key = value;" or "key { ... }" field (brace-aware).
inline void SkipUnknownField(LdfParser& p)
{
    while (!AtEnd(p) && Peek(p) != ';' && Peek(p) != '{' && Peek(p) != '}') Advance(p);
    if (Peek(p) == '{') SkipUnknownBlock(p);
    else TryChar(p, ';');
}

// identifier {, identifier} ;
inline std::vector<std::string> ReadIdentList(LdfParser& p)
{
    std::vector<std::string> out;
    do
    {
        out.push_back(ReadIdentifier(p));
    } while (TryChar(p, ','));
    Expect(p, ';');
    return out;
}

// --------------------------------------------------------
//  Section parsers
// --------------------------------------------------------

// --- Nodes ---
inline void LdfParseNodes(LdfParser& p, Nodes& n)
{
    Expect(p, '{');
    while (!AtEnd(p) && Peek(p) != '}')
    {
        std::string kw = ReadIdentifier(p);
        if (kw == "Master")
        {
            Expect(p, ':');
            n.master = ReadIdentifier(p);
            Expect(p, ',');
            n.master_time_base_s = ReadTimeS(p);
            Expect(p, ',');
            n.master_jitter_s = ReadTimeS(p);
            Expect(p, ';');
        }
        else if (kw == "Slaves")
        {
            Expect(p, ':');
            n.slaves = ReadIdentList(p);
        }
        else { SkipUnknownField(p); }
        SkipWsComments(p);
    }
    Expect(p, '}');
}

// --- Signals ---
inline void LdfParseSignals(LdfParser& p, std::vector<Signal>& sigs)
{
    Expect(p, '{');
    SkipWsComments(p);
    while (!AtEnd(p) && Peek(p) != '}')
    {
        Signal s;
        s.name = ReadIdentifier(p);
        Expect(p, ':');
        s.bit_length = static_cast<uint32_t>(ReadInteger(p));
        Expect(p, ',');

        // init value: scalar, or { b0, b1, … } which is consumed and discarded
        if (TryChar(p, '{'))
        {
            do
            {
                ReadInteger(p);
            } while (TryChar(p, ','));
            Expect(p, '}');
        }
        else { s.init_value = ReadInteger(p); }
        Expect(p, ',');
        s.publisher = ReadIdentifier(p);
        // optional subscriber list – discarded
        while (TryChar(p, ',')) ReadIdentifier(p);
        Expect(p, ';');
        sigs.push_back(std::move(s));
        SkipWsComments(p);
    }
    Expect(p, '}');
}

// --- Frames ---
inline void LdfParseFrames(LdfParser& p, std::vector<Frame>& frames)
{
    Expect(p, '{');
    SkipWsComments(p);
    while (!AtEnd(p) && Peek(p) != '}')
    {
        Frame f;
        f.name = ReadIdentifier(p);
        Expect(p, ':');
        f.id = static_cast<uint8_t>(ReadInteger(p));
        Expect(p, ',');
        f.publisher = ReadIdentifier(p);
        Expect(p, ',');
        f.length = static_cast<uint8_t>(ReadInteger(p));
        Expect(p, '{');
        SkipWsComments(p);
        while (!AtEnd(p) && Peek(p) != '}')
        {
            FrameSignalRef ref;
            ref.signal_name = ReadIdentifier(p);
            Expect(p, ',');
            ref.bit_offset = static_cast<uint32_t>(ReadInteger(p));
            Expect(p, ';');
            f.signals.push_back(ref);
            SkipWsComments(p);
        }
        Expect(p, '}');
        frames.push_back(std::move(f));
        SkipWsComments(p);
    }
    Expect(p, '}');
}

// --- Sporadic frames ---
inline void LdfParseSporadicFrames(LdfParser& p, std::vector<SporadicFrame>& sf)
{
    Expect(p, '{');
    SkipWsComments(p);
    while (!AtEnd(p) && Peek(p) != '}')
    {
        SporadicFrame s;
        s.name = ReadIdentifier(p);
        Expect(p, ':');
        s.frames = ReadIdentList(p);
        sf.push_back(std::move(s));
        SkipWsComments(p);
    }
    Expect(p, '}');
}

// --- Schedule tables ---
inline void LdfParseScheduleTables(LdfParser& p, std::vector<ScheduleTable>& tables)
{
    Expect(p, '{');
    SkipWsComments(p);
    while (!AtEnd(p) && Peek(p) != '}')
    {
        ScheduleTable t;
        t.name = ReadIdentifier(p);
        Expect(p, '{');
        SkipWsComments(p);
        while (!AtEnd(p) && Peek(p) != '}')
        {
            ScheduleTableEntry e;
            std::string cmd = ReadIdentifier(p);

            // MasterReq / SlaveResp and every "Cmd { args }" configuration command
            // are not frames: skip their arguments and leave frame_name empty.
            if (Peek(p) == '{') SkipUnknownBlock(p);
            else if (cmd != "MasterReq" && cmd != "SlaveResp") e.frame_name = std::move(cmd);

            // delay
            if (!TryKeyword(p, "delay")) throw ParseError{std::format("Line {}: expected 'delay'", p.line)};
            e.delay_s = ReadTimeS(p);
            Expect(p, ';');
            t.entries.push_back(std::move(e));
            SkipWsComments(p);
        }
        Expect(p, '}');
        tables.push_back(std::move(t));
        SkipWsComments(p);
    }
    Expect(p, '}');
}

// --- Signal encoding types ---
inline void LdfParseSignalEncodingTypes(LdfParser& p, std::vector<SignalEncodingType>& enc)
{
    Expect(p, '{');
    SkipWsComments(p);
    while (!AtEnd(p) && Peek(p) != '}')
    {
        SignalEncodingType t;
        t.name = ReadIdentifier(p);
        Expect(p, '{');
        SkipWsComments(p);
        while (!AtEnd(p) && Peek(p) != '}')
        {
            std::string kind = ReadIdentifier(p);
            if (kind == "logical_value")
            {
                Expect(p, ',');
                LogicalValue lv;
                lv.signal_value = static_cast<uint32_t>(ReadInteger(p));
                if (Peek(p) == ',')
                {
                    Advance(p);
                    SkipWsComments(p);
                    lv.text = ReadQuotedString(p);
                }
                Expect(p, ';');
                t.values.push_back(lv);
            }
            else if (kind == "physical_value")
            {
                Expect(p, ',');
                PhysicalRange pr;
                pr.min_value = ReadRawNumber(p);
                Expect(p, ',');
                pr.max_value = ReadRawNumber(p);
                Expect(p, ',');
                pr.scale = ReadRawNumber(p);
                Expect(p, ',');
                pr.offset = ReadRawNumber(p);
                if (Peek(p) == ',')
                {
                    Advance(p);
                    SkipWsComments(p);
                    pr.unit = ReadQuotedString(p);
                }
                Expect(p, ';');
                t.values.push_back(pr);
            }
            else { SkipUnknownField(p); } // bcd_value, ascii_value, ...
            SkipWsComments(p);
        }
        Expect(p, '}');
        enc.push_back(std::move(t));
        SkipWsComments(p);
    }
    Expect(p, '}');
}

// --- Signal representation ---
inline void LdfParseSignalRepresentation(LdfParser& p,
                                            std::unordered_map<std::string, std::vector<std::string>>& rep)
{
    Expect(p, '{');
    SkipWsComments(p);
    while (!AtEnd(p) && Peek(p) != '}')
    {
        std::string enc = ReadIdentifier(p);
        Expect(p, ':');
        auto sigs = ReadIdentList(p);
        auto& list = rep[enc];
        list.insert(list.end(), sigs.begin(), sigs.end());
        SkipWsComments(p);
    }
    Expect(p, '}');
}

// --- Node attributes ---
inline void LdfParseNodeAttributes(LdfParser& p, std::vector<NodeAttribute>& attrs)
{
    Expect(p, '{');
    SkipWsComments(p);
    while (!AtEnd(p) && Peek(p) != '}')
    {
        NodeAttribute a;
        a.name = ReadIdentifier(p);
        Expect(p, '{');
        SkipWsComments(p);
        while (!AtEnd(p) && Peek(p) != '}')
        {
            std::string kw = ReadIdentifier(p);
            if (kw == "configured_NAD")
            {
                Expect(p, '=');
                a.configured_nad = static_cast<uint8_t>(ReadInteger(p));
                Expect(p, ';');
            }
            else if (kw == "initial_NAD")
            {
                Expect(p, '=');
                a.initial_nad = static_cast<uint8_t>(ReadInteger(p));
                Expect(p, ';');
            }
            else if (kw == "NAD")
            {
                Expect(p, '=');
                a.nad = static_cast<uint8_t>(ReadInteger(p));
                Expect(p, ';');
            }
            else if (kw == "P2_min")
            {
                Expect(p, '=');
                a.p2_min_s = ReadTimeS(p);
                Expect(p, ';');
            }
            else if (kw == "ST_min")
            {
                Expect(p, '=');
                a.st_min_s = ReadTimeS(p);
                Expect(p, ';');
            }
            else if (kw == "N_As_timeout")
            {
                Expect(p, '=');
                a.n_as_timeout_s = ReadTimeS(p);
                Expect(p, ';');
            }
            else if (kw == "N_Cr_timeout")
            {
                Expect(p, '=');
                a.n_cr_timeout_s = ReadTimeS(p);
                Expect(p, ';');
            }
            else { SkipUnknownField(p); } // LIN_protocol, product_id, response_error, configurable_frames, ...
            SkipWsComments(p);
        }
        Expect(p, '}');
        attrs.push_back(std::move(a));
        SkipWsComments(p);
    }
    Expect(p, '}');
}

inline LdfFile LdfParse(LdfParser& p)
{
    LdfFile ldf;
    SkipWsComments(p);

    // The file MUST begin with "LIN_description_file"
    if (!TryKeyword(p, "LIN_description_file"))
        throw ParseError{std::string("Expected 'LIN_description_file' at start")};
    Expect(p, ';');
    SkipWsComments(p);

    while (p.pos < p.src.size())
    {
        std::string kw = ReadIdentifier(p);
        SkipWsComments(p);

        if (kw == "LIN_protocol_version")
        {
            Expect(p, '=');
            ldf.lin_protocol_version = ReadQuotedString(p);
            Expect(p, ';');
        }
        else if (kw == "LIN_speed")
        {
            Expect(p, '=');
            ldf.lin_speed_bps = ReadSpeed(p);
            Expect(p, ';');
        }
        else if (kw == "Nodes") { LdfParseNodes(p, ldf.nodes); }
        else if (kw == "Signals") { LdfParseSignals(p, ldf.signals); }
        else if (kw == "Frames") { LdfParseFrames(p, ldf.frames); }
        else if (kw == "Sporadic_frames") { LdfParseSporadicFrames(p, ldf.sporadic_frames); }
        else if (kw == "Schedule_tables") { LdfParseScheduleTables(p, ldf.schedule_tables); }
        else if (kw == "Signal_encoding_types") { LdfParseSignalEncodingTypes(p, ldf.signal_encoding_types); }
        else if (kw == "Signal_representation") { LdfParseSignalRepresentation(p, ldf.signal_representation); }
        else if (kw == "Node_attributes") { LdfParseNodeAttributes(p, ldf.node_attributes); }
        else
        {
            // Unknown "key = value;" or section – skipped brace-aware
            SkipUnknownField(p);
        }
        SkipWsComments(p);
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
        detail::LdfParser p{.src = source};
        return detail::LdfParse(p);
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
    std::ifstream f(path, std::ios::in);
    if (!f) return std::unexpected("Cannot open file: " + path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return Parse(ss.str());
}

} // namespace ldf
