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

// Small text helpers shared by the trace, DBC and replay parsers.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cmath>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

#include "core/charconv.h"

// Whole-string conversion: fails on empty input or trailing characters.
template <typename T>
[[nodiscard]] bool ParseNumber(std::string_view text, T& value, int base = 10)
{
    const char* end = text.data() + text.size();
    std::from_chars_result result{};
    if constexpr (std::is_floating_point_v<T>)
    {
        result = FloatFromChars(text.data(), end, value);
    }
    else
    {
        result = std::from_chars(text.data(), end, value, base);
    }
    return result.ec == std::errc{} && result.ptr == end;
}

[[nodiscard]] constexpr char AsciiLower(char character) noexcept
{
    return (character >= 'A' && character <= 'Z') ? static_cast<char>(character - 'A' + 'a') : character;
}

// ASCII case-insensitive equality.
[[nodiscard]] constexpr bool Iequals(std::string_view lhs, std::string_view rhs) noexcept
{
    return std::ranges::equal(lhs, rhs, {}, AsciiLower, AsciiLower);
}

// Strips leading and trailing whitespace.
[[nodiscard]] constexpr std::string_view Trim(std::string_view text) noexcept
{
    constexpr std::string_view kSpace = " \t\n\r\f\v";
    const auto first = text.find_first_not_of(kSpace);
    return first == std::string_view::npos ? std::string_view{} : text.substr(first, text.find_last_not_of(kSpace) - first + 1);
}

// Elapsed seconds the way people read them: "12.345" below a minute, then "4:05.250",
// "3:04:05.250" and "2d 03:04:05.250". decimals: digits after the seconds' point.
inline void AppendDuration(std::string& out, double seconds, int decimals = 3)
{
    if (seconds < 0.0)
    {
        out += '-';
        seconds = -seconds;
    }
    const double scale = std::pow(10.0, decimals);
    const auto ticks = static_cast<long long>(std::llround(seconds * scale)); // rounded once, so 59.9996 shows as 1:00.000
    const long long whole = ticks / static_cast<long long>(scale);
    const long long frac = ticks % static_cast<long long>(scale);
    const long long days = whole / 86400;
    const long long hours = whole / 3600 % 24;
    const long long minutes = whole / 60 % 60;
    const long long sec = whole % 60;
    auto it = std::back_inserter(out);
    if (days > 0)
    {
        std::format_to(it, "{}d {:02}:{:02}:{:02}", days, hours, minutes, sec);
    }
    else if (hours > 0)
    {
        std::format_to(it, "{}:{:02}:{:02}", hours, minutes, sec);
    }
    else if (minutes > 0)
    {
        std::format_to(it, "{}:{:02}", minutes, sec);
    }
    else
    {
        std::format_to(it, "{}", sec);
    }
    if (decimals > 0)
    {
        std::format_to(it, ".{:0{}}", frac, decimals);
    }
}

[[nodiscard]] inline std::string FormatDuration(double seconds, int decimals = 3)
{
    std::string out;
    AppendDuration(out, seconds, decimals);
    return out;
}

// The inverse, for input fields: "90", "1:30", "1:02:03.5", "2d 1:02:03", "2d"; nullopt when malformed.
// After days two fields are h:m ("1d 0:10" = 10 minutes), as days are always shown with hh:mm:ss.
[[nodiscard]] inline std::optional<double> ParseDuration(std::string_view text)
{
    text = Trim(text);
    double total = 0.0;
    bool days = false;
    if (const auto day_pos = text.find('d'); day_pos != std::string_view::npos)
    {
        long long count = 0;
        if (!ParseNumber(Trim(text.substr(0, day_pos)), count) || count < 0)
        {
            return std::nullopt;
        }
        total = static_cast<double>(count) * 86400.0;
        days = true;
        text = Trim(text.substr(day_pos + 1));
        if (text.empty())
        {
            return total;
        }
    }
    double part = 0.0;
    double clock = 0.0;
    int fields = 0;
    for (;;)
    {
        const auto colon = text.find(':');
        if (++fields > 3 || !ParseNumber(text.substr(0, colon), part) || part < 0.0 || !std::isfinite(part))
        {
            return std::nullopt; // "inf" and "nan" parse as numbers but are no time
        }
        clock = clock * 60.0 + part;
        if (colon == std::string_view::npos)
        {
            return total + (days && fields == 2 ? clock * 60.0 : clock);
        }
        text = text.substr(colon + 1);
    }
}

// Thousands grouped with a space for readability: 1234567 -> "1 234 567".
inline void AppendGrouped(std::string& out, uint64_t value)
{
    const std::string digits = std::to_string(value);
    for (std::size_t i = 0; i < digits.size(); ++i)
    {
        if (i > 0 && (digits.size() - i) % 3 == 0)
        {
            out += ' ';
        }
        out += digits[i];
    }
}
