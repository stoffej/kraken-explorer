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

#include "db/dbf/dbf.h"

#include "core/charconv.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <format>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <vector>

namespace
{

constexpr uint32_t kExtendedFlag = 0x80000000u;

std::string_view Trim(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
    {
        text.remove_suffix(1);
    }
    return text;
}

// Comma-separated fields; a field in double quotes may hold commas ("ideal,1"). Quotes are kept.
std::vector<std::string_view> SplitFields(std::string_view text)
{
    std::vector<std::string_view> out;
    std::size_t start = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '"')
        {
            quoted = !quoted;
        }
        else if (text[i] == ',' && !quoted)
        {
            out.push_back(Trim(text.substr(start, i - start)));
            start = i + 1;
        }
    }
    out.push_back(Trim(text.substr(start)));
    return out;
}

std::string_view Unquote(std::string_view text)
{
    return text.size() >= 2 && text.front() == '"' && text.back() == '"' ? text.substr(1, text.size() - 2) : text;
}

template <class T>
bool Number(std::string_view text, T& t)
{
    text = Trim(text);
    if (!text.empty() && text.front() == '+')
    {
        text.remove_prefix(1);
    }
    std::from_chars_result result{};
    if constexpr (std::is_floating_point_v<T>)
    {
        result = FloatFromChars(text.data(), text.data() + text.size(), t);
    }
    else
    {
        result = std::from_chars(text.data(), text.data() + text.size(), t);
    }
    const auto [p, ec] = result;
    return ec == std::errc{} && p == text.data() + text.size();
}

// "[TAG] rest" -> rest when line starts with tag.
bool Tagged(std::string_view line, std::string_view tag, std::string_view& rest)
{
    if (!line.starts_with(tag))
    {
        return false;
    }
    rest = Trim(line.substr(tag.size()));
    return true;
}

// The text of `... "text";` (a DBC-style comment line), empty when there is none.
std::string_view CommentText(std::string_view line)
{
    const auto open_quote = line.find('"');
    const auto close_quote = line.rfind('"');
    return open_quote == std::string_view::npos || close_quote <= open_quote ? std::string_view{} : line.substr(open_quote + 1, close_quote - open_quote - 1);
}

// Raw value range of the signal's type, for signals without min / max.
std::pair<int64_t, int64_t> FullRange(const CanDbSignal& signal)
{
    if (signal.value_type != SignalValueType::kInteger || signal.length >= 64)
    {
        return signal.is_unsigned ? std::pair<int64_t, int64_t>{0, -1} : std::pair{INT64_MIN, INT64_MAX}; // U64 max prints -1, as BUSMASTER's %I64d
    }
    if (signal.is_unsigned)
    {
        return {0, static_cast<int64_t>((uint64_t{1} << signal.length) - 1)};
    }
    return {-(int64_t{1} << (signal.length - 1)), (int64_t{1} << (signal.length - 1)) - 1};
}

char FrameFormat(uint32_t raw_id)
{
    return (raw_id & kExtendedFlag) != 0 ? 'X' : 'S';
}

std::string Clean(std::string_view text) // one line, no double quotes
{
    std::string out(text);
    std::ranges::replace(out, '"', '\'');
    std::ranges::replace(out, '\n', ' ');
    std::erase(out, '\r');
    return out;
}

} // namespace

bool DbfParse(std::string_view text, CanDb& db, std::string* error)
{
    const auto fail = [&](int line_no, std::string_view why)
    {
        if (error != nullptr)
        {
            *error = std::format("line {}: {}", line_no, why);
        }
        return false;
    };
    db.messages.clear();
    CanDbMessage* msg = nullptr;
    CanDbSignal* sig = nullptr;
    double version = 1.3;
    enum class Desc { kNone, kMsg, kSig } desc = Desc::kNone;
    int line_no = 0;
    while (!text.empty())
    {
        const auto newline = text.find('\n');
        const std::string_view line = Trim(text.substr(0, newline));
        text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
        ++line_no;
        std::string_view rest;
        if (Tagged(line, "[DATABASE_VERSION]", rest))
        {
            (void)Number(rest, version);
        }
        else if (Tagged(line, "[START_MSG]", rest))
        {
            const auto fields = SplitFields(rest);
            uint32_t id = 0;
            unsigned length = 0;
            if (fields.size() < 6 || !Number(fields[1], id) || !Number(fields[2], length))
            {
                return fail(line_no, "bad [START_MSG]");
            }
            const uint32_t raw_id = (id & 0x1FFFFFFFu) | (fields[5].starts_with('X') ? kExtendedFlag : 0);
            msg = &db.messages[raw_id];
            *msg = CanDbMessage{.name = std::string(fields[0]), .raw_id = raw_id, .dlc = static_cast<uint8_t>(std::min(length, 64u)),
                                .sender = fields.size() > 6 ? std::string(fields[6]) : std::string()};
            sig = nullptr;
        }
        else if (Tagged(line, "[START_SIGNALS]", rest))
        {
            const auto fields = SplitFields(rest);
            unsigned length = 0, byte = 0, bit = 0, intel = 1;
            int64_t raw_max = 0, raw_min = 0;
            CanDbSignal signal{.name = fields.empty() ? std::string() : std::string(fields[0])};
            if (msg == nullptr || fields.size() < 11 || !Number(fields[1], length) || !Number(fields[2], byte) || !Number(fields[3], bit)
                || !Number(fields[5], raw_max) || !Number(fields[6], raw_min) || !Number(fields[7], intel) || !Number(fields[8], signal.offset)
                || !Number(fields[9], signal.factor) || length == 0 || length > 64 || byte == 0 || bit > 7)
            {
                return fail(line_no, "bad [START_SIGNALS]");
            }
            signal.length = static_cast<uint16_t>(length);
            signal.big_endian = intel == 0 && version >= 1.3; // BUSMASTER reads older files as all Intel
            const unsigned lsb = signal.big_endian ? 8 * (byte - 1) + 7 - bit : 8 * (byte - 1) + bit; // sequential MSB-first for Motorola
            if (signal.big_endian && lsb + 1 < length)
            {
                return fail(line_no, "Motorola signal starts before byte 1");
            }
            signal.start_bit = static_cast<uint16_t>(signal.big_endian ? lsb + 1 - length : lsb);
            const char type = fields[4].empty() ? 'U' : fields[4][0];
            signal.is_unsigned = type == 'U' || type == 'B';
            signal.value_type = type == 'F' ? SignalValueType::kFloat32 : type == 'D' ? SignalValueType::kFloat64 : SignalValueType::kInteger;
            const auto physical = [&](int64_t raw)
            {
                const double unscaled = signal.is_unsigned ? static_cast<double>(static_cast<uint64_t>(raw)) : static_cast<double>(raw);
                return unscaled * signal.factor + signal.offset;
            };
            signal.min = std::min(physical(raw_min), physical(raw_max));
            signal.max = std::max(physical(raw_min), physical(raw_max));
            signal.unit = std::string(Unquote(fields[10]));
            if (fields.size() > 11 && fields[11] == "M")
            {
                signal.is_muxer = true;
            }
            else if (fields.size() > 11 && fields[11].size() > 1 && fields[11][0] == 'm')
            {
                signal.is_muxed = Number(fields[11].substr(1), signal.mux_value);
            }
            msg->signals.push_back(std::move(signal));
            sig = &msg->signals.back();
        }
        else if (Tagged(line, "[VALUE_DESCRIPTION]", rest))
        {
            const auto fields = SplitFields(rest);
            int64_t value = 0;
            if (sig != nullptr && fields.size() >= 2 && Number(fields.back(), value))
            {
                // App files write `text,value` unquoted (the text ends at the last comma).
                const std::string_view label = fields.size() == 2 ? Unquote(fields[0]) : rest.substr(0, rest.rfind(','));
                sig->value_table[static_cast<uint64_t>(value)] = std::string(Trim(label));
            }
        }
        else if (line.starts_with("[END_MSG]"))
        {
            if (msg != nullptr)
            {
                const auto it = std::ranges::find_if(msg->signals, [](const CanDbSignal& s) { return s.is_muxer; });
                msg->muxer = it == msg->signals.end() ? -1 : static_cast<int>(it - msg->signals.begin());
            }
            msg = nullptr;
            sig = nullptr;
        }
        else if (line.starts_with("[START_DESC_MSG]") || line.starts_with("[START_DESC_SIG]"))
        {
            desc = line[12] == 'M' ? Desc::kMsg : Desc::kSig;
        }
        else if (line.starts_with("[END_DESC_"))
        {
            desc = Desc::kNone;
        }
        else if (desc != Desc::kNone && !line.empty() && line.front() != '[')
        {
            // `id S|X "text";` or `id S|X signal "text";`
            std::istringstream stream{std::string(line.substr(0, line.find('"')))};
            uint32_t id = 0;
            std::string format, name;
            stream >> id >> format >> name;
            const uint32_t raw_id = (id & 0x1FFFFFFFu) | (format == "X" ? kExtendedFlag : 0);
            if (CanDbMessage* message = CanDbFindMessage(db, raw_id); message != nullptr)
            {
                if (desc == Desc::kMsg)
                {
                    message->comment = std::string(CommentText(line));
                }
                else if (CanDbSignal* signal = CanDbFindSignal(*message, name); signal != nullptr)
                {
                    signal->comment = std::string(CommentText(line));
                }
            }
        }
    }
    return true;
}

bool DbfParseFile(const std::filesystem::path& path, CanDb& db, std::string* error)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        if (error != nullptr)
        {
            *error = "cannot open " + path.string();
        }
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(file)), {});
    if (!DbfParse(text, db, error))
    {
        return false;
    }
    db.path = path.string();
    return true;
}

void DbfWrite(const CanDb& db, std::ostream& out)
{
    std::string text = "//******************************BUSMASTER Messages and signals Database ******************************//\n\n"
                    "[DATABASE_VERSION] 1.3\n\n[PROTOCOL] CAN\n\n[BUSMASTER_VERSION] [3.2.2]\n\n";
    std::format_to(std::back_inserter(text), "[NUMBER_OF_MESSAGES] {}\n\n", db.messages.size());
    std::set<std::string> nodes;
    for (const auto& [raw_id, m] : db.messages)
    {
        std::format_to(std::back_inserter(text), "[START_MSG] {},{},{},{},1,{}{}{}\n", m.name, raw_id & 0x1FFFFFFFu, m.dlc, m.signals.size(),
                       FrameFormat(raw_id), m.sender.empty() ? "" : ",", m.sender);
        if (!m.sender.empty())
        {
            nodes.insert(m.sender);
        }
        for (const CanDbSignal& sig : m.signals)
        {
            // (byte, bit) of the least significant bit; Motorola's sequential start_bit is the MSB.
            const unsigned lsb = sig.big_endian ? sig.start_bit + sig.length - 1u : sig.start_bit;
            const unsigned byte = lsb / 8 + 1;
            const unsigned bit = sig.big_endian ? 7 - lsb % 8 : lsb % 8;
            const char type = sig.value_type == SignalValueType::kFloat32   ? 'F'
                              : sig.value_type == SignalValueType::kFloat64 ? 'D'
                              : sig.length == 1 && sig.is_unsigned          ? 'B'
                              : sig.is_unsigned                             ? 'U'
                                                                            : 'I';
            auto [raw_min, raw_max] = FullRange(sig);
            if ((sig.min != 0.0 || sig.max != 0.0) && sig.factor != 0.0)
            {
                const auto raw = [&](double physical) { return static_cast<int64_t>(std::llround((physical - sig.offset) / sig.factor)); };
                raw_min = std::min(raw(sig.min), raw(sig.max));
                raw_max = std::max(raw(sig.min), raw(sig.max));
            }
            const std::string mux = sig.is_muxer ? "M" : sig.is_muxed ? std::format("m{}", sig.mux_value) : std::string();
            std::format_to(std::back_inserter(text), "[START_SIGNALS] {},{},{},{},{},{},{},{},{},{},{},{},\n", sig.name, sig.length, byte, bit,
                           type, raw_max, raw_min, sig.big_endian ? 0 : 1, sig.offset, sig.factor, Clean(sig.unit), mux);
            for (const auto& [value, label] : sig.value_table)
            {
                std::format_to(std::back_inserter(text), "[VALUE_DESCRIPTION] \"{}\",{}\n", Clean(label), value);
            }
        }
        text += "[END_MSG]\n\n";
    }
    if (!nodes.empty())
    {
        text += "[NODE] ";
        for (auto it = nodes.begin(); it != nodes.end(); ++it)
        {
            text += (it == nodes.begin() ? "" : ",") + *it;
        }
        text += "\n\n";
    }
    text += "[START_DESC]\n[START_DESC_MSG]\n";
    for (const auto& [raw_id, m] : db.messages)
    {
        if (!m.comment.empty())
        {
            std::format_to(std::back_inserter(text), "{} {} \"{}\";\n", raw_id & 0x1FFFFFFFu, FrameFormat(raw_id), Clean(m.comment));
        }
    }
    text += "[END_DESC_MSG]\n[START_DESC_SIG]\n";
    for (const auto& [raw_id, message] : db.messages)
    {
        for (const CanDbSignal& sig : message.signals)
        {
            if (!sig.comment.empty())
            {
                std::format_to(std::back_inserter(text), "{} {} {} \"{}\";\n", raw_id & 0x1FFFFFFFu, FrameFormat(raw_id), sig.name,
                               Clean(sig.comment));
            }
        }
    }
    text += "[END_DESC_SIG]\n[END_DESC]\n";
    out << text;
}

bool DbfWriteFile(const CanDb& db, const std::filesystem::path& path, std::string* error)
{
    std::ofstream out(path, std::ios::binary);
    if (out)
    {
        DbfWrite(db, out);
    }
    if (!out)
    {
        if (error != nullptr)
        {
            *error = "cannot write " + path.string();
        }
        return false;
    }
    return true;
}
