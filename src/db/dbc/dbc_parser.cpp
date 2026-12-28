/*

  Copyright (c) 2015, 2016 Hubert Denkmair <hubert@denkmair.de>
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

#include "dbc_parser.h"

#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/text.h"

namespace
{

// Bit mask so readers can ask for several token types at once.
namespace tok
{
constexpr uint32_t kWhitespace = 1u << 0;
constexpr uint32_t kIdentifier = 1u << 1;
constexpr uint32_t kString = 1u << 2;
constexpr uint32_t kNumber = 1u << 3;
constexpr uint32_t kColon = 1u << 4;
constexpr uint32_t kPipe = 1u << 5;
constexpr uint32_t kAt = 1u << 6;
constexpr uint32_t kPlus = 1u << 7;
constexpr uint32_t kParenthOpen = 1u << 8;
constexpr uint32_t kParenthClose = 1u << 9;
constexpr uint32_t kBracketOpen = 1u << 10;
constexpr uint32_t kBracketClose = 1u << 11;
constexpr uint32_t kComma = 1u << 12;
constexpr uint32_t kSemicolon = 1u << 13;
constexpr uint32_t kMinus = 1u << 14;
constexpr uint32_t kAll = 0xFFFFFFFFu;
}

struct DbcToken
{
    uint32_t type = 0;
    std::string data;           // UTF-8
    int line = 0;               // 1-based line of the first character
    int line_breaks = 0;
    bool string_done = false;   // string tokens: closing quote seen
    bool string_escape = false; // string tokens: previous char was '\'
};

struct DbcCursor
{
    std::vector<DbcToken> tokens;
    size_t pos = 0;

    std::vector<DbcError>* errors = nullptr;
    bool failed = false;
    // The statement being parsed (a section keyword or an SG_ line): error prefix,
    // its line and the index of its keyword token, where recovery restarts.
    std::string stmt;
    int stmt_line = 0;
    size_t stmt_pos = 0;
};

// QChar::isSpace() over Latin-1.
[[nodiscard]] bool IsSpace(unsigned char character) noexcept
{
    return character == ' ' || (character >= '\t' && character <= '\r') || character == 0x85 || character == 0xA0;
}

[[nodiscard]] bool IsDigit(unsigned char c) noexcept { return c >= '0' && c <= '9'; }

[[nodiscard]] bool IsIdStart(unsigned char character) noexcept
{
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') || character == '_';
}

// Full match of ^\d+(\.\d*)?([eE][-+]?\d*)?$ - the number token grows while this holds.
[[nodiscard]] bool IsNumberText(std::string_view text) noexcept
{
    size_t i = 0;
    while (i < text.size() && IsDigit(text[i])) { ++i; }
    if (i == 0) { return false; }
    if (i < text.size() && text[i] == '.')
    {
        ++i;
        while (i < text.size() && IsDigit(text[i])) { ++i; }
    }
    if (i < text.size() && (text[i] == 'E' || text[i] == 'e'))
    {
        ++i;
        if (i < text.size() && (text[i] == '-' || text[i] == '+')) { ++i; }
        while (i < text.size() && IsDigit(text[i])) { ++i; }
    }
    return i == text.size();
}

[[nodiscard]] uint32_t SingleCharType(unsigned char character) noexcept
{
    switch (character)
    {
        case ':': return tok::kColon;
        case '|': return tok::kPipe;
        case '@': return tok::kAt;
        case '+': return tok::kPlus;
        case '-': return tok::kMinus;
        case '(': return tok::kParenthOpen;
        case ')': return tok::kParenthClose;
        case '[': return tok::kBracketOpen;
        case ']': return tok::kBracketClose;
        case ',': return tok::kComma;
        case ';': return tok::kSemicolon;
        default: return 0;
    }
}

// Type of a token starting with c, 0 if no token may start with it.
[[nodiscard]] uint32_t TokenTypeFor(unsigned char character) noexcept
{
    if (IsSpace(character)) { return tok::kWhitespace; }
    if (IsDigit(character)) { return tok::kNumber; }
    if (character == '"') { return tok::kString; }
    if (const uint32_t token_type = SingleCharType(character)) { return token_type; }
    if (IsIdStart(character)) { return tok::kIdentifier; }
    return 0;
}

// Updates string-token state as a side effect, like DbcStringToken::acceptsChar.
[[nodiscard]] bool TokenAccepts(DbcToken& dbc_token, unsigned char character)
{
    switch (dbc_token.type)
    {
        case tok::kWhitespace:
            return IsSpace(character);
        case tok::kIdentifier:
            return dbc_token.data.empty() ? IsIdStart(character) : (IsIdStart(character) || IsDigit(character));
        case tok::kNumber:
        {
            std::string candidate = dbc_token.data;
            candidate.push_back(static_cast<char>(character));
            return IsNumberText(candidate);
        }
        case tok::kString:
            if (dbc_token.string_done) { return false; }
            if (dbc_token.data.empty()) { return character == '"'; }
            if (dbc_token.string_escape)
            {
                dbc_token.string_escape = false;
            }
            else
            {
                dbc_token.string_escape = (character == '\\');
                dbc_token.string_done = (character == '"');
            }
            return true;
        default:
            return dbc_token.data.empty() && SingleCharType(character) == dbc_token.type;
    }
}

void TokenAppend(DbcToken& dbc_token, unsigned char character)
{
    if (character == '\n') { dbc_token.line_breaks++; }
    if (character < 0x80)
    {
        dbc_token.data.push_back(static_cast<char>(character));
    }
    else
    {
        // Latin-1 code point -> UTF-8
        dbc_token.data.push_back(static_cast<char>(0xC0 | (character >> 6)));
        dbc_token.data.push_back(static_cast<char>(0x80 | (character & 0x3F)));
    }
}

void Report(DbcCursor& cur, int line, std::string message)
{
    cur.failed = true;
    if (cur.errors)
    {
        cur.errors->push_back(DbcError{.line = line, .message = std::move(message)});
    }
}

// false when a character no token can start with was seen; such characters are
// reported (line and column) and skipped, the rest of the text is still tokenized.
// The pre-port tokenizer stopped at the first one.
[[nodiscard]] bool Tokenize(std::string_view text, DbcCursor& cur)
{
    DbcToken current;
    bool have_current = false;
    bool ok = true;
    int line = 1;
    int column = 0;

    for (const char raw_char : text)
    {
        const auto character = static_cast<unsigned char>(raw_char);
        const int at_line = line;   // a '\n' belongs to the line it ends
        if (character == '\n')
        {
            line++;
            column = 1;
        }
        else
        {
            column++;
        }

        if (have_current)
        {
            if (TokenAccepts(current, character))
            {
                TokenAppend(current, character);
                continue;
            }
            cur.tokens.push_back(std::move(current));
            have_current = false;
        }

        const uint32_t type = TokenTypeFor(character);
        if (type == 0)
        {
            ok = false;
            Report(cur, at_line, std::format("column {}: unexpected character 0x{:02X}", column, character));
            continue;
        }
        current = DbcToken{.type = type, .line = at_line};
        (void)TokenAccepts(current, character);   // arms the string-token state
        TokenAppend(current, character);
        have_current = true;
    }

    // The pre-port tokenizer dropped the last token. A trailing whitespace token is
    // still dropped: sections rely on "no more tokens" as their ending, and a lone
    // line break at EOF would otherwise fail them. Any other final token is kept.
    if (have_current && current.type != tok::kWhitespace)
    {
        cur.tokens.push_back(std::move(current));
    }
    return ok;
}

[[nodiscard]] bool AtEnd(const DbcCursor& cur) noexcept { return cur.pos >= cur.tokens.size(); }

[[nodiscard]] bool IsSectionEnding(const DbcToken* dbc_token, bool newline_is_ending = false) noexcept
{
    if (!dbc_token) { return true; }
    const int needed = newline_is_ending ? 1 : 2;
    return dbc_token->type == tok::kSemicolon || (dbc_token->type == tok::kWhitespace && dbc_token->line_breaks >= needed);
}

// Skipped whitespace stays consumed even when no token matched (as before the port).
[[nodiscard]] const DbcToken* ReadToken(DbcCursor& cur, uint32_t mask, bool skip_whitespace = true,
                                         bool skip_section_ending = false, bool newline_is_ending = false)
{
    while (!AtEnd(cur))
    {
        const DbcToken& dbc_token = cur.tokens[cur.pos];
        if (dbc_token.type & mask)
        {
            cur.pos++;
            return &dbc_token;
        }
        if (IsSectionEnding(&dbc_token, newline_is_ending))
        {
            if (!skip_section_ending) { return nullptr; }
            cur.pos++;
        }
        else if (skip_whitespace && dbc_token.type == tok::kWhitespace)
        {
            cur.pos++;
        }
        else
        {
            return nullptr;
        }
    }
    return nullptr;
}

[[nodiscard]] bool ExpectSectionEnding(DbcCursor& cur, bool newline_is_ending = false)
{
    if (AtEnd(cur)) { return true; }
    const DbcToken* dbc_token = ReadToken(cur, tok::kWhitespace | tok::kSemicolon);
    return dbc_token && IsSectionEnding(dbc_token, newline_is_ending);
}

// --- silent readers: optional parts, nothing is reported ------------------------------

[[nodiscard]] bool Skip(DbcCursor& cur, uint32_t type, bool skip_whitespace = true)
{
    return ReadToken(cur, type, skip_whitespace) != nullptr;
}

[[nodiscard]] bool ReadData(DbcCursor& cur, uint32_t type, std::string& out, bool skip_whitespace = true,
                             bool skip_section_ending = false, bool newline_is_ending = false)
{
    const DbcToken* dbc_token = ReadToken(cur, type, skip_whitespace, skip_section_ending, newline_is_ending);
    if (!dbc_token) { return false; }
    out = dbc_token->data;
    return true;
}

[[nodiscard]] bool ReadIdentifier(DbcCursor& cur, std::string& out, bool newline_is_ending = false)
{
    return ReadData(cur, tok::kIdentifier, out, true, false, newline_is_ending);
}

// Removes '\' escapes, then the surrounding quotes.
[[nodiscard]] bool ReadString(DbcCursor& cur, std::string& out)
{
    std::string quoted;
    if (!ReadData(cur, tok::kString, quoted)) { return false; }

    std::string unescaped;
    for (size_t i = 0; i < quoted.size(); ++i)
    {
        if (quoted[i] == '\\' && i + 1 < quoted.size() && quoted[i + 1] != '\n')
        {
            ++i;
        }
        unescaped.push_back(quoted[i]);
    }
    if (unescaped.size() < 2) { return false; }
    out = unescaped.substr(1, unescaped.size() - 2);
    return true;
}

// Optional sign token followed by a number token.
[[nodiscard]] bool ReadNumber(DbcCursor& cur, std::string& out)
{
    out.clear();
    if (Skip(cur, tok::kMinus))
    {
        out = "-";
    }
    else
    {
        (void)Skip(cur, tok::kPlus);
    }
    std::string digits;
    if (!ReadData(cur, tok::kNumber, digits)) { return false; }
    out += digits;
    return true;
}

// --- reporting readers: required parts, a miss is an error of the current statement ---

// Records "<statement>: <what>" at the statement's line; always false, for `return fail(...)`.
[[nodiscard]] bool Fail(DbcCursor& cur, std::string_view what)
{
    Report(cur, cur.stmt_line, std::format("{}: {}", cur.stmt, what));
    return false;
}

[[nodiscard]] bool Need(DbcCursor& cur, uint32_t type, std::string_view what)
{
    return Skip(cur, type) || Fail(cur, std::format("expected {}", what));
}

[[nodiscard]] bool NeedIdentifier(DbcCursor& cur, std::string& out, std::string_view what)
{
    return ReadIdentifier(cur, out) || Fail(cur, std::format("expected {}", what));
}

[[nodiscard]] bool NeedString(DbcCursor& cur, std::string& out, std::string_view what)
{
    return ReadString(cur, out) || Fail(cur, std::format("expected {} (quoted string)", what));
}

template <typename T>
[[nodiscard]] bool NeedValue(DbcCursor& cur, T& out, std::string_view what)
{
    std::string number_text;
    if (!ReadNumber(cur, number_text)) { return Fail(cur, std::format("expected {}", what)); }
    if (!ParseNumber(number_text, out)) { return Fail(cur, std::format("invalid {} '{}'", what, number_text)); }
    return true;
}

[[nodiscard]] bool NeedSectionEnding(DbcCursor& cur, bool newline_is_ending = false)
{
    return ExpectSectionEnding(cur, newline_is_ending) || Fail(cur, "expected end of statement");
}

// Starts a statement at the keyword token just read (cur.pos - 1).
void StmtBegin(DbcCursor& cur, const DbcToken& keyword)
{
    cur.stmt = keyword.data;
    cur.stmt_line = keyword.line;
    cur.stmt_pos = cur.pos - 1;
}

// --- recovery --------------------------------------------------------------------------

void SkipUntilSectionEnding(DbcCursor& cur)
{
    while (!AtEnd(cur))
    {
        const DbcToken* dbc_token = ReadToken(cur, tok::kAll, false, false);
        if (!dbc_token || IsSectionEnding(dbc_token)) { return; }
    }
}

// After a failed section: forget what it consumed and skip from behind its keyword to
// the section ending, so the next section starts clean.
void RecoverSection(DbcCursor& cur)
{
    cur.pos = cur.stmt_pos + 1;
    SkipUntilSectionEnding(cur);
}

// After a failed SG_ line: back to the end of that line (the first line break or ';'
// behind the keyword), left unconsumed so the BO_ loop sees a possible section ending.
void RecoverLine(DbcCursor& cur)
{
    cur.pos = cur.stmt_pos + 1;
    while (!AtEnd(cur))
    {
        const DbcToken& dbc_token = cur.tokens[cur.pos];
        if (dbc_token.type == tok::kSemicolon || (dbc_token.type == tok::kWhitespace && dbc_token.line_breaks > 0)) { return; }
        cur.pos++;
    }
}

// --- sections --------------------------------------------------------------------------

[[nodiscard]] bool ParseIdentifierList(DbcCursor& cur, std::vector<std::string>& list, bool newline_is_ending = false)
{
    if (!Need(cur, tok::kColon, "':'")) { return false; }
    std::string id;
    while (ReadIdentifier(cur, id, newline_is_ending))
    {
        list.push_back(id);
    }
    return NeedSectionEnding(cur, newline_is_ending);
}

[[nodiscard]] bool ParseVersion(DbcCursor& cur)
{
    std::string ignored;   // nothing reads the version
    return NeedString(cur, ignored, "version") && NeedSectionEnding(cur);
}

[[nodiscard]] bool ParseBs(DbcCursor& cur)
{
    return Need(cur, tok::kColon, "':'") && NeedSectionEnding(cur);
}

[[nodiscard]] bool ParseBu(DbcCursor& cur)
{
    std::vector<std::string> ignored;   // node names: nothing reads them
    return ParseIdentifierList(cur, ignored, true);
}

// The SG_ keyword has been read; `sig` is appended to `msg` only when the line is complete.
[[nodiscard]] bool ParseBoSg(DbcCursor& cur, CanDbMessage& msg)
{
    CanDbSignal sig;
    if (!NeedIdentifier(cur, sig.name, "signal name")) { return false; }
    cur.stmt += " " + sig.name;

    std::string mux;
    if (ReadIdentifier(cur, mux))
    {
        if (mux == "M")
        {
            sig.is_muxer = true;
        }
        else if (mux.starts_with('m') && ParseNumber(std::string_view(mux).substr(1), sig.mux_value))
        {
            sig.is_muxed = true;
        }
        else
        {
            return Fail(cur, std::format("invalid multiplexer indicator '{}' (M or m<value>)", mux));
        }
    }

    int start_bit = 0;
    int length = 0;
    int byte_order = 0;
    if (!Need(cur, tok::kColon, "':'")) { return false; }
    if (!NeedValue(cur, start_bit, "start bit")) { return false; }
    sig.start_bit = static_cast<uint16_t>(start_bit);
    if (!Need(cur, tok::kPipe, "'|' and length")) { return false; }
    if (!NeedValue(cur, length, "length")) { return false; }
    sig.length = static_cast<uint16_t>(length);
    if (!Need(cur, tok::kAt, "'@' and byte order")) { return false; }
    if (!NeedValue(cur, byte_order, "byte order")) { return false; }
    sig.big_endian = (byte_order == 0);

    // Motorola start bit (MSB in DBC sawtooth numbering) -> sequential MSB-first index.
    if (sig.big_endian)
    {
        const uint16_t row = sig.start_bit >> 3;
        const uint16_t column = sig.start_bit & 0b111;
        sig.start_bit = static_cast<uint16_t>((row * 8) + (7 - column));
    }

    if (Skip(cur, tok::kPlus))
    {
        sig.is_unsigned = true;
    }
    else if (Skip(cur, tok::kMinus))
    {
        sig.is_unsigned = false;
    }
    else
    {
        return Fail(cur, "expected sign '+' or '-'");
    }

    if (!Need(cur, tok::kParenthOpen, "'(' factor,offset ')'")) { return false; }
    if (!NeedValue(cur, sig.factor, "factor")) { return false; }
    if (!Need(cur, tok::kComma, "',' and offset")) { return false; }
    if (!NeedValue(cur, sig.offset, "offset")) { return false; }
    if (!Need(cur, tok::kParenthClose, "')'")) { return false; }

    if (!Need(cur, tok::kBracketOpen, "'[' min|max ']'")) { return false; }
    if (!NeedValue(cur, sig.min, "minimum")) { return false; }
    if (!Need(cur, tok::kPipe, "'|' and maximum")) { return false; }
    if (!NeedValue(cur, sig.max, "maximum")) { return false; }
    if (!Need(cur, tok::kBracketClose, "']'")) { return false; }

    if (!NeedString(cur, sig.unit, "unit")) { return false; }

    // Receivers are validated but not stored.
    std::string receiver;
    if (!NeedIdentifier(cur, receiver, "receiver")) { return false; }
    while (Skip(cur, tok::kComma, false))
    {
        if (!NeedIdentifier(cur, receiver, "receiver after ','")) { return false; }
    }

    msg.signals.push_back(std::move(sig));
    if (msg.signals.back().is_muxer)
    {
        msg.muxer = static_cast<int>(msg.signals.size() - 1);
    }
    return true;
}

[[nodiscard]] bool ParseBo(DbcCursor& cur, CanDb& db)
{
    long long can_id = 0;
    int dlc = 0;
    std::string name;
    std::string sender;

    if (!NeedValue(cur, can_id, "message id")) { return false; }
    cur.stmt += " " + std::to_string(can_id);
    if (!NeedIdentifier(cur, name, "message name")) { return false; }
    if (!Need(cur, tok::kColon, "':' after message name")) { return false; }
    if (!NeedValue(cur, dlc, "dlc")) { return false; }
    if (!NeedIdentifier(cur, sender, "sender")) { return false; }
    if (sender == "Vector__XXX") { sender.clear(); } // the DBC placeholder for "no node"

    const auto raw_id = static_cast<uint32_t>(can_id);
    CanDbMessage& msg = db.messages[raw_id];
    msg = CanDbMessage{
        .name = name,
        .raw_id = raw_id,
        .dlc = static_cast<uint8_t>(dlc),
        .sender = sender,
    };

    const std::string bo_stmt = cur.stmt;
    const int bo_line = cur.stmt_line;
    const size_t bo_pos = cur.stmt_pos;
    bool ok = true;
    while (!ExpectSectionEnding(cur))
    {
        const DbcToken* sub = ReadToken(cur, tok::kIdentifier);
        if (!sub || sub->data != "SG_")
        {
            std::string got = "end of file";
            if (sub) { got = sub->data; }
            else if (!AtEnd(cur)) { got = cur.tokens[cur.pos].data; }
            return Fail(cur, std::format("expected SG_ or end of message, got '{}'", got));
        }
        StmtBegin(cur, *sub);
        if (!ParseBoSg(cur, msg))
        {
            RecoverLine(cur);
            ok = false;
        }
        cur.stmt = bo_stmt;
        cur.stmt_line = bo_line;
        cur.stmt_pos = bo_pos;
    }
    // Bad signal lines are dropped, the message and its good signals are kept; the
    // caller's RecoverSection() then lands on the same section ending this loop did.
    return ok;
}

// The message a CM_, VAL_ or SIG_VALTYPE_ line names. Some tools write an extended id there as the
// bare 29-bit id, without the bit 31 its BO_ carries; cantools reads those files too.
CanDbMessage* FindReferencedMessage(CanDb& db, long long id)
{
    CanDbMessage* msg = CanDbFindMessage(db, static_cast<uint32_t>(id));
    if (msg == nullptr && id >= 0 && id <= 0x1FFFFFFF)
    {
        msg = CanDbFindMessage(db, static_cast<uint32_t>(id) | 0x80000000u);
    }
    return msg;
}

[[nodiscard]] bool ParseCm(DbcCursor& cur, CanDb& db)
{
    std::string s;
    if (ReadString(cur, s))   // file comment: not kept
    {
        return true;
    }

    std::string kind;
    std::string id;
    long long message_id = 0;
    if (!NeedIdentifier(cur, kind, "BU_, BO_ or SG_ or a quoted string")) { return false; }
    cur.stmt += " " + kind;

    if (kind == "BU_")
    {
        if (!NeedIdentifier(cur, id, "node name") || !NeedString(cur, s, "comment")) { return false; }   // node comment: not kept
        return NeedSectionEnding(cur);
    }
    if (kind == "BO_")
    {
        if (!NeedValue(cur, message_id, "message id") || !NeedString(cur, s, "comment")) { return false; }
        CanDbMessage* msg = FindReferencedMessage(db, message_id);
        if (!msg) { return Fail(cur, std::format("unknown message {}", message_id)); }
        msg->comment = s;
        return NeedSectionEnding(cur);
    }
    if (kind == "SG_")
    {
        if (!NeedValue(cur, message_id, "message id")) { return false; }
        if (!NeedIdentifier(cur, id, "signal name")) { return false; }
        CanDbMessage* msg = FindReferencedMessage(db, message_id);
        if (!msg) { return Fail(cur, std::format("unknown message {}", message_id)); }
        CanDbSignal* sig = CanDbFindSignal(*msg, id);
        if (!sig) { return Fail(cur, std::format("unknown signal {} of message {}", id, msg->name)); }
        if (!NeedString(cur, s, "comment")) { return false; }
        sig->comment = s;
        return NeedSectionEnding(cur);
    }
    return Fail(cur, std::format("unknown comment target '{}'", kind));
}

[[nodiscard]] bool ParseVal(DbcCursor& cur, CanDb& db)
{
    long long can_id = 0;
    std::string signal_name;
    if (!NeedValue(cur, can_id, "message id")) { return false; }
    cur.stmt += " " + std::to_string(can_id);
    if (!NeedIdentifier(cur, signal_name, "signal name")) { return false; }
    CanDbMessage* msg = FindReferencedMessage(db, can_id);
    CanDbSignal* sig = msg ? CanDbFindSignal(*msg, signal_name) : nullptr;
    if (!sig)
    {
        // A value table left over from a signal that is gone: skipped, as SIG_VALTYPE_ and
        // other DBC tools do, rather than refusing the whole file.
        LogWarning(std::format("dbc: VAL_ for unknown signal {} of message {}", signal_name, can_id));
    }

    while (!Skip(cur, tok::kSemicolon))
    {
        long long value = 0;
        std::string name;
        if (!NeedValue(cur, value, "value or ';'") || !NeedString(cur, name, "value name")) { return false; }
        if (sig)
        {
            sig->value_table[static_cast<uint64_t>(value)] = name;
        }
    }
    return true;
}

// SIG_VALTYPE_ <id> <signal> : 1|2 ;  (1 = IEEE float, 2 = IEEE double)
[[nodiscard]] bool ParseSigValtype(DbcCursor& cur, CanDb& db)
{
    long long can_id = 0;
    std::string signal_name;
    int type = 0;
    if (!NeedValue(cur, can_id, "message id") || !NeedIdentifier(cur, signal_name, "signal name")) { return false; }
    if (!Need(cur, tok::kColon, "':'") || !NeedValue(cur, type, "value type")) { return false; }
    CanDbMessage* msg = FindReferencedMessage(db, can_id);
    CanDbSignal* sig = msg ? CanDbFindSignal(*msg, signal_name) : nullptr;
    if (!sig)
    {
        LogWarning(std::format("dbc: SIG_VALTYPE_ for unknown signal {} of message {}", signal_name, can_id));
    }
    else if ((type == 1 && sig->length == 32) || (type == 2 && sig->length == 64))
    {
        sig->value_type = type == 1 ? SignalValueType::kFloat32 : SignalValueType::kFloat64;
    }
    else if (type != 0)
    {
        LogWarning(std::format("dbc: SIG_VALTYPE_ {} of {} needs length {}, has {}; read as integer",
                                type, signal_name, type == 1 ? 32 : 64, sig->length));
    }
    return NeedSectionEnding(cur);
}

// Every section, bad ones skipped. false when any failed.
[[nodiscard]] bool ParseSections(DbcCursor& cur, CanDb& db)
{
    while (!AtEnd(cur))
    {
        const DbcToken* keyword = ReadToken(cur, tok::kIdentifier, true, true);
        if (!keyword)
        {
            if (AtEnd(cur)) { break; }   // only section endings were left
            const DbcToken& dbc_token = cur.tokens[cur.pos];
            Report(cur, dbc_token.line, std::format("unexpected '{}', expected a section keyword", dbc_token.data));
            cur.pos++;
            SkipUntilSectionEnding(cur);
            continue;
        }
        StmtBegin(cur, *keyword);
        const std::string& section = keyword->data;

        bool ok = true;
        if (section == "VERSION") { ok = ParseVersion(cur); }
        else if (section == "NS_")
        {
            std::vector<std::string> ignored;
            ok = ParseIdentifierList(cur, ignored);
        }
        else if (section == "BS_") { ok = ParseBs(cur); }
        else if (section == "BU_") { ok = ParseBu(cur); }
        else if (section == "BO_") { ok = ParseBo(cur, db); }
        else if (section == "CM_") { ok = ParseCm(cur, db); }
        else if (section == "VAL_") { ok = ParseVal(cur, db); }
        else if (section == "SIG_VALTYPE_") { ok = ParseSigValtype(cur, db); }
        else { SkipUntilSectionEnding(cur); }

        if (!ok) { RecoverSection(cur); }
    }
    return !cur.failed;
}

[[nodiscard]] bool ParseText(std::string_view text, CanDb& db, std::string_view source, const std::string* path,
                              std::vector<DbcError>* errors)
{
    DbcCursor cur;
    std::vector<DbcError> found;
    cur.errors = &found;
    (void)Tokenize(text, cur);
    if (path) { db.path = *path; }
    (void)ParseSections(cur, db);

    if (found.empty()) { return true; }
    for (const DbcError& dbc_error : found)
    {
        LogError(std::format("dbc parse error in {} at line {}: {}", source, dbc_error.line, dbc_error.message));
    }
    if (errors) { errors->insert(errors->end(), found.begin(), found.end()); }
    return false;
}

} // namespace

bool DbcParse(std::string_view text, CanDb& db, std::vector<DbcError>* errors)
{
    return ParseText(text, db, "<text>", nullptr, errors);
}

bool DbcParseFile(const std::filesystem::path& path, CanDb& db, std::vector<DbcError>* errors)
{
    const std::string name = path.string();
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        LogError(std::format("error parsing dbc file {}: cannot open", name));
        if (errors) { errors->push_back(DbcError{.line = 0, .message = "cannot open file"}); }
        return false;
    }
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    return ParseText(text, db, name, &name, errors);
}
