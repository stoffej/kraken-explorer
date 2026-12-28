#include "sym_parser.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/text.h"
#include "db/dbf/dbf.h"
#include "db/dbc/dbc_parser.h"

namespace
{

using Enums = std::map<std::string, std::map<uint64_t, std::string>, std::less<>>;

// Valid UTF-8 stays as is; anything else is taken as Latin-1 (PCAN writes ANSI).
std::string ToUtf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size())
    {
        const auto lead = static_cast<unsigned char>(text[i]);
        const std::size_t sequence_length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 0;
        if (sequence_length == 0 || i + sequence_length > text.size()) { break; }
        bool ok = true;
        for (std::size_t k = 1; k < sequence_length; ++k) { ok = ok && (static_cast<unsigned char>(text[i + k]) >> 6) == 0x2; }
        if (!ok) { break; }
        i += sequence_length;
    }
    if (i == text.size()) { return std::string(text); }
    std::string out;
    out.reserve(text.size() + text.size() / 8);
    for (const char character : text)
    {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x80) { out.push_back(character); continue; }
        out.push_back(static_cast<char>(0xC0 | (byte >> 6)));
        out.push_back(static_cast<char>(0x80 | (byte & 0x3F)));
    }
    return out;
}

// Position of "//" outside quotes, npos if none.
std::size_t CommentPos(std::string_view line)
{
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i)
    {
        if (line[i] == '"') { quoted = !quoted; }
        else if (!quoted && line[i] == '/' && i + 1 < line.size() && line[i + 1] == '/') { return i; }
    }
    return std::string_view::npos;
}

// Splits on whitespace and ',' outside quotes; quotes stay in the token.
std::vector<std::string_view> Split(std::string_view text)
{
    std::vector<std::string_view> out;
    bool quoted = false;
    std::size_t start = std::string_view::npos;
    for (std::size_t i = 0; i <= text.size(); ++i)
    {
        const bool end = i == text.size();
        const char character = end ? ' ' : text[i];
        if (character == '"') { quoted = !quoted; }
        const bool sep = end || (!quoted && (character == ' ' || character == '\t' || character == ','));
        if (sep && start != std::string_view::npos) { out.push_back(text.substr(start, i - start)); start = std::string_view::npos; }
        else if (!sep && start == std::string_view::npos) { start = i; }
    }
    return out;
}

std::string_view Unquote(std::string_view text)
{
    return text.size() >= 2 && text.front() == '"' && text.back() == '"' ? text.substr(1, text.size() - 2) : text;
}

// Decimal, or hex with a trailing 'h' ("1Fh").
template <typename T>
bool ParseInt(std::string_view text, T& t)
{
    if (!text.empty() && (text.back() == 'h' || text.back() == 'H')) { return ParseNumber(text.substr(0, text.size() - 1), t, 16); }
    return ParseNumber(text, t);
}

struct Line
{
    std::string key;
    std::string value;
    std::string comment;
};

struct Block
{
    std::string name;
    std::vector<Line> lines;
};

struct Ctx
{
    CanDb& db;
    Enums enums;
    std::map<std::string, CanDbSignal, std::less<>> signal_defs;   // {SIGNALS}
    std::map<std::string, uint32_t, std::less<>> by_name;          // symbol name -> raw id (later mux blocks)
};

// Type + optional explicit length; false for an unknown type that is no enum.
bool ApplyType(Ctx& ctx, CanDbSignal& sig, std::string_view type, std::optional<uint16_t> length)
{
    sig.is_unsigned = type != "signed";
    if (type == "bit") { sig.length = 1; sig.max = 1; }
    else if (type == "char") { sig.length = 8; }
    else if (type == "float") { sig.length = 32; sig.value_type = SignalValueType::kFloat32; }
    else if (type == "double") { sig.length = 64; sig.value_type = SignalValueType::kFloat64; }
    else
    {
        sig.length = length.value_or(0);
        if (type != "signed" && type != "unsigned" && type != "string" && type != "raw")
        {
            const auto found = ctx.enums.find(type);
            if (found == ctx.enums.end()) { return false; }
            sig.value_table = found->second;
        }
    }
    return true;
}

// Flags and /x: attributes from tokens[i..].
void ApplyAttrs(Ctx& ctx, CanDbSignal& sig, std::span<const std::string_view> tokens)
{
    for (const std::string_view token : tokens)
    {
        auto num = [&](std::string_view prefix, double& value)
        {
            if (token.starts_with(prefix) && !ParseNumber(token.substr(prefix.size()), value))
            {
                LogWarning(std::format("sym: bad number in '{}' of signal {}", token, sig.name));
            }
        };
        if (token == "-m") { sig.big_endian = true; }
        else if (token.starts_with("/u:")) { sig.unit = Unquote(token.substr(3)); }
        else if (token.starts_with("/e:"))
        {
            const auto found = ctx.enums.find(token.substr(3));
            if (found != ctx.enums.end()) { sig.value_table = found->second; }
            else { LogWarning(std::format("sym: enum {} of signal {} is not defined", token.substr(3), sig.name)); }
        }
        else if (token.starts_with("/ln:") && sig.comment.empty()) { sig.comment = Unquote(token.substr(4)); }
        else
        {
            num("/f:", sig.factor);
            num("/o:", sig.offset);
            num("/min:", sig.min);
            num("/max:", sig.max);
        }
        // -h -b -s -v -t -p, /d: /p: /spn: carry display/default data the model has no place for.
    }
}

// "Name type start,length flags attrs" (Var) or "Name start" (Sig reference).
bool ParseSignal(Ctx& ctx, const Line& line, CanDbSignal& sig)
{
    const auto fields = Split(line.value);
    if (line.key == "Sig")
    {
        uint16_t start = 0;
        const auto def = fields.size() >= 2 ? ctx.signal_defs.find(fields[0]) : ctx.signal_defs.end();
        if (def == ctx.signal_defs.end() || !ParseNumber(fields[1], start)) { return false; }
        sig = def->second;
        sig.start_bit = start;
        return true;
    }
    uint16_t length = 0;
    if (fields.size() < 4 || !ParseNumber(fields[2], sig.start_bit) || !ParseNumber(fields[3], length)) { return false; }
    sig.name = fields[0];
    sig.comment = line.comment;
    if (!ApplyType(ctx, sig, fields[1], length)) { return false; }
    ApplyAttrs(ctx, sig, std::span(fields).subspan(4));
    // Motorola: .sym numbers the MSB like cantools' sym.py, which flips the bit within its
    // byte to reach the DBC start bit; CanDb's sequential index flips it back, so it is 1:1.
    return true;
}

void FlushBlock(Ctx& ctx, const Block& block)
{
    if (block.name.empty()) { return; }
    auto find = [&](std::string_view key) -> const Line*
    {
        for (const Line& line : block.lines) { if (line.key == key) { return &line; } }
        return nullptr;
    };

    CanDbMessage* msg = nullptr;
    if (const Line* id = find("ID"))
    {
        // ponytail: an id range "100h-10Fh" maps to its first id only; expand when someone ships one.
        const auto tokens = Split(id->value);
        const std::string_view first = tokens.empty() ? std::string_view{} : tokens[0].substr(0, tokens[0].find('-', 1));
        uint32_t raw = 0;
        if (!ParseInt(first, raw))
        {
            LogWarning(std::format("sym: bad ID '{}' in [{}]", id->value, block.name));
            return;
        }
        const Line* type = find("Type");
        const bool extended = first.size() == 9 || (type && (Iequals(Trim(type->value), "Extended") || Iequals(Trim(type->value), "FDExtended")));
        if (extended) { raw |= 0x80000000u; }
        uint32_t len = 8;
        if (const Line* line = find("Len")) { (void)ParseNumber(Trim(line->value), len); }
        msg = &ctx.db.messages[raw];
        msg->name = block.name;
        msg->raw_id = raw;
        msg->dlc = static_cast<uint8_t>(len);
        msg->comment = id->comment;
        ctx.by_name[block.name] = raw;
    }
    else if (const auto it = ctx.by_name.find(block.name); it != ctx.by_name.end())
    {
        msg = &ctx.db.messages[it->second];
    }
    else
    {
        LogWarning(std::format("sym: [{}] has no ID", block.name));
        return;
    }

    std::optional<uint32_t> mux_value;
    if (const Line* mux = find("Mux"))
    {
        // "Name start,length value [-m] [-t]"
        const auto fields = Split(mux->value);
        CanDbSignal signal{.name = fields.empty() ? std::string{} : std::string(fields[0]), .is_unsigned = true, .is_muxer = true, .comment = mux->comment};
        uint32_t value = 0;
        if (fields.size() < 4 || !ParseNumber(fields[1], signal.start_bit) || !ParseNumber(fields[2], signal.length) || !ParseInt(fields[3], value))
        {
            LogWarning(std::format("sym: bad Mux '{}' in [{}]", mux->value, block.name));
            return;
        }
        signal.big_endian = std::ranges::find(fields, std::string_view("-m")) != fields.end();
        if (msg->muxer < 0)
        {
            msg->signals.push_back(std::move(signal));
            msg->muxer = static_cast<int>(msg->signals.size() - 1);
        }
        mux_value = value;
    }

    for (const Line& line : block.lines)
    {
        if (line.key != "Var" && line.key != "Sig") { continue; }
        CanDbSignal sig;
        if (!ParseSignal(ctx, line, sig))
        {
            LogWarning(std::format("sym: skipped {}={} in [{}]", line.key, line.value, block.name));
            continue;
        }
        if (mux_value)
        {
            sig.is_muxed = true;
            sig.mux_value = *mux_value;
        }
        msg->signals.push_back(std::move(sig));
    }
}

// "Name(0="a", 1="b")", parentheses already balanced.
void ParseEnum(Ctx& ctx, std::string_view text)
{
    const auto open = text.find('(');
    const auto close = text.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) { return; }
    auto& table = ctx.enums[std::string(Trim(text.substr(0, open)))];
    for (const std::string_view item : Split(text.substr(open + 1, close - open - 1)))
    {
        const auto equals_pos = item.find('=');
        int64_t value = 0;
        if (equals_pos == std::string_view::npos || !ParseInt(item.substr(0, equals_pos), value)) { continue; }
        table[static_cast<uint64_t>(value)] = Unquote(item.substr(equals_pos + 1));
    }
}

// {SIGNALS}: "Name type [length] [-m] attrs".
void ParseSignalDef(Ctx& ctx, std::string_view text)
{
    const auto fields = Split(text);
    if (fields.size() < 2) { return; }
    CanDbSignal sig{.name = std::string(fields[0])};
    std::optional<uint16_t> length;
    std::size_t next = 2;
    if (uint16_t parsed_length = 0; fields.size() > 2 && ParseNumber(fields[2], parsed_length)) { length = parsed_length; next = 3; }
    if (!ApplyType(ctx, sig, fields[1], length))
    {
        LogWarning(std::format("sym: unknown type {} of signal {}", fields[1], sig.name));
        return;
    }
    ApplyAttrs(ctx, sig, std::span(fields).subspan(next));
    ctx.signal_defs[sig.name] = std::move(sig);
}

} // namespace

bool SymParse(std::string_view input, CanDb& db)
{
    const std::string text = ToUtf8(input);
    if (!text.contains("FormatVersion"))
    {
        LogError("sym: no FormatVersion, not a PCAN symbol file");
        return false;
    }
    Ctx ctx{.db = db};
    std::string section;
    Block block;
    std::string pending_enum;   // an Enum= that spans lines

    std::size_t pos = 0;
    while (pos < text.size())
    {
        const auto newline = text.find('\n', pos);
        std::string_view raw = std::string_view(text).substr(pos, newline == std::string::npos ? std::string::npos : newline - pos);
        pos = newline == std::string::npos ? text.size() : newline + 1;

        const auto cpos = CommentPos(raw);
        const std::string_view comment = cpos == std::string_view::npos ? std::string_view{} : Trim(raw.substr(cpos + 2));
        const std::string_view line = Trim(raw.substr(0, cpos));
        if (line.empty()) { continue; }

        if (!pending_enum.empty() || (section == "{ENUMS}" && line.starts_with("Enum=")))
        {
            pending_enum.append(line).push_back(' ');
            if (std::ranges::count(pending_enum, '(') <= std::ranges::count(pending_enum, ')'))
            {
                ParseEnum(ctx, std::string_view(pending_enum).substr(pending_enum.find('=') + 1));
                pending_enum.clear();
            }
            continue;
        }
        if (line.front() == '{')
        {
            FlushBlock(ctx, block);
            block = {};
            section = line;
            continue;
        }
        if (line.front() == '[' && line.back() == ']')
        {
            FlushBlock(ctx, block);
            block = {.name = std::string(line.substr(1, line.size() - 2))};
            continue;
        }
        const auto equals_pos = line.find('=');
        if (equals_pos == std::string_view::npos) { continue; }
        const std::string_view key = Trim(line.substr(0, equals_pos));
        const std::string_view value = Trim(line.substr(equals_pos + 1));
        // Header (FormatVersion, Title): file metadata, nothing reads it.
        if (section == "{SIGNALS}" && key == "Sig") { ParseSignalDef(ctx, value); }
        else if ((section == "{SEND}" || section == "{RECEIVE}" || section == "{SENDRECEIVE}") && !block.name.empty())
        {
            block.lines.push_back({std::string(key), std::string(value), std::string(comment)});
        }
        // {VIRTUALVARS} and unknown sections: skipped.
    }
    FlushBlock(ctx, block);
    return true;
}

bool SymParseFile(const std::filesystem::path& path, CanDb& db)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        LogError(std::format("error parsing sym file {}: cannot open", path.string()));
        return false;
    }
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (!SymParse(text, db)) { return false; }
    db.path = path.string();
    return true;
}

bool CanDbParseFile(const std::filesystem::path& path, CanDb& db)
{
    const std::string ext = path.extension().string();
    if (Iequals(ext, ".dbf"))
    {
        std::string error;
        if (!DbfParseFile(path, db, &error))
        {
            LogError(std::format("{}: {}", path.string(), error));
            return false;
        }
        return true;
    }
    return Iequals(ext, ".sym") ? SymParseFile(path, db) : DbcParseFile(path, db);
}
