#pragma once

// fzf-style fuzzy matching (the fzf "v1" algorithm): case-insensitive subsequence match,
// scored on the shortest window found by a forward then a backward scan. No allocation
// except the optional positions vector, which is cleared and reused.

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "core/text.h"

namespace fuzzy_detail
{

enum class CharClass
{
    kSeparator, // '.', '_', ' ', '-', '/' and anything that isn't alphanumeric
    kLower,
    kUpper,
    kDigit,
};

constexpr int kScoreMatch = 16;
constexpr int kGapStart = -3;
constexpr int kGapExtension = -1;
constexpr int kBonusBoundary = 8;    // first char, or after a separator
constexpr int kBonusCamel = 7;       // lower -> Upper, letter -> digit
constexpr int kBonusConsecutive = 4; // = -(kGapStart + kGapExtension): a run never loses to a gap
constexpr int kFirstCharMultiplier = 2;

constexpr CharClass Classify(char character) noexcept
{
    if (character >= 'a' && character <= 'z')
    {
        return CharClass::kLower;
    }
    if (character >= 'A' && character <= 'Z')
    {
        return CharClass::kUpper;
    }
    if (character >= '0' && character <= '9')
    {
        return CharClass::kDigit;
    }
    return CharClass::kSeparator;
}

constexpr int BonusFor(CharClass prev, CharClass cur) noexcept
{
    if (cur == CharClass::kSeparator)
    {
        return 0;
    }
    if (prev == CharClass::kSeparator)
    {
        return kBonusBoundary;
    }
    if ((prev == CharClass::kLower && cur == CharClass::kUpper) || (prev != CharClass::kDigit && cur == CharClass::kDigit))
    {
        return kBonusCamel;
    }
    return 0;
}

} // namespace fuzzy_detail

// -1 = pattern is not a subsequence of text; otherwise higher is better. An empty pattern
// matches everything with score 0. positions (optional) receives the matched text indices.
[[nodiscard]] inline int FuzzyScore(std::string_view pattern, std::string_view text, std::vector<int>* positions = nullptr)
{
    using namespace fuzzy_detail;
    if (positions != nullptr)
    {
        positions->clear();
    }
    if (pattern.empty())
    {
        return 0;
    }
    // Forward: the earliest end of a subsequence match.
    std::size_t pattern_index = 0;
    std::size_t end = 0;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (AsciiLower(text[i]) == AsciiLower(pattern[pattern_index]) && ++pattern_index == pattern.size())
        {
            end = i + 1;
            break;
        }
    }
    if (pattern_index < pattern.size())
    {
        return -1;
    }
    // Backward from there: the latest start, i.e. the shortest window ending at `end`.
    std::size_t begin = end;
    for (std::size_t i = end; i-- > 0;)
    {
        if (AsciiLower(text[i]) == AsciiLower(pattern[pattern_index - 1]) && --pattern_index == 0)
        {
            begin = i;
            break;
        }
    }
    int score = 0;
    int consecutive = 0;
    int first_bonus = 0;
    bool in_gap = false;
    CharClass prev = begin == 0 ? CharClass::kSeparator : Classify(text[begin - 1]);
    for (std::size_t i = begin; i < end; ++i)
    {
        const CharClass cls = Classify(text[i]);
        if (pattern_index < pattern.size() && AsciiLower(text[i]) == AsciiLower(pattern[pattern_index]))
        {
            int bonus = BonusFor(prev, cls);
            if (consecutive == 0)
            {
                first_bonus = bonus;
            }
            else
            {
                // A run keeps the bonus of its start (a boundary inside the run takes over).
                if (bonus >= kBonusBoundary && bonus > first_bonus)
                {
                    first_bonus = bonus;
                }
                bonus = std::max({bonus, first_bonus, kBonusConsecutive});
            }
            score += kScoreMatch + (pattern_index == 0 ? bonus * kFirstCharMultiplier : bonus);
            in_gap = false;
            ++consecutive;
            ++pattern_index;
            if (positions != nullptr)
            {
                positions->push_back(static_cast<int>(i));
            }
        }
        else
        {
            score += in_gap ? kGapExtension : kGapStart;
            in_gap = true;
            consecutive = 0;
            first_bonus = 0;
        }
        prev = cls;
    }
    return score;
}

// ripgrep's --smart-case substring search: case-insensitive unless the pattern has an upper-case
// letter. Index of the first match, npos when none; an empty pattern matches at 0.
[[nodiscard]] inline std::size_t SmartFind(std::string_view text, std::string_view pattern) noexcept
{
    if (std::ranges::any_of(pattern, [](char character) { return character >= 'A' && character <= 'Z'; }))
    {
        return text.find(pattern);
    }
    const auto hit = std::ranges::search(text, pattern, {}, AsciiLower, AsciiLower);
    return hit.empty() && !pattern.empty() ? std::string_view::npos : static_cast<std::size_t>(hit.begin() - text.begin());
}
