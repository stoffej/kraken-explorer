#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <string>

#include "core/text.h"

TEST_CASE("durations read as seconds, minutes, hours and days")
{
    CHECK(FormatDuration(0.0) == "0.000");
    CHECK(FormatDuration(12.3456) == "12.346");
    CHECK(FormatDuration(59.9996) == "1:00.000"); // rounded before splitting
    CHECK(FormatDuration(245.25) == "4:05.250");
    CHECK(FormatDuration(11045.25) == "3:04:05.250");
    CHECK(FormatDuration(1107664.0) == "12d 19:41:04.000");
    CHECK(FormatDuration(1107664.0, 0) == "12d 19:41:04");
    CHECK(FormatDuration(-90.5, 1) == "-1:30.5");

    CHECK(ParseDuration("90") == 90.0);
    CHECK(ParseDuration(" 1:30 ") == 90.0);
    CHECK(ParseDuration("1:02:03.5") == 3723.5);
    CHECK(ParseDuration("2d 1:02:03") == 2 * 86400.0 + 3723.0);
    CHECK(ParseDuration("2d") == 2 * 86400.0);
    CHECK(ParseDuration("1d 0:10") == 86400.0 + 600.0); // after days: h:m
    CHECK(ParseDuration("1d 5") == 86405.0);
    CHECK(ParseDuration(FormatDuration(1107664.25)) == 1107664.25);
    CHECK_FALSE(ParseDuration("").has_value());
    CHECK_FALSE(ParseDuration("1:2:3:4").has_value());
    CHECK_FALSE(ParseDuration("abc").has_value());
    CHECK_FALSE(ParseDuration("-5").has_value());
}

TEST_CASE("big numbers are grouped by thousands")
{
    const auto grouped = [](uint64_t value)
    {
        std::string text;
        AppendGrouped(text, value);
        return text;
    };
    CHECK(grouped(0) == "0");
    CHECK(grouped(999) == "999");
    CHECK(grouped(1000) == "1 000");
    CHECK(grouped(182764569) == "182 764 569");
    CHECK(grouped(1000000000) == "1 000 000 000");
}

TEST_CASE("durations: format and parse agree for any value and decimals; odd inputs are refused")
{
    for (const int decimals : {0, 1, 3, 6})
    {
        const double step = std::pow(10.0, -decimals);
        for (const double seconds : {0.0, step, 59.0, 59.0 + 59 * step, 60.0, 3599.0, 3600.0, 86399.0, 86400.0,
                                     86400.0 + 59.0, 86400.0 + 600.0, 3 * 86400.0 + 3723.0, 1107664.0 + 7 * step})
        {
            CAPTURE(decimals);
            CAPTURE(seconds);
            const std::string text = FormatDuration(seconds, decimals);
            const auto back = ParseDuration(text);
            REQUIRE(back.has_value());
            CHECK(std::abs(*back - seconds) < step * 0.5 + 1e-9);
        }
    }
    CHECK(ParseDuration("1:30.25") == 90.25);
    CHECK(ParseDuration("0:0:5") == 5.0);
    CHECK(ParseDuration("1d") == 86400.0);
    CHECK(ParseDuration("  3  ") == 3.0);
    CHECK_FALSE(ParseDuration("inf").has_value());
    CHECK_FALSE(ParseDuration("nan").has_value());
    CHECK_FALSE(ParseDuration("1:inf").has_value());
    CHECK_FALSE(ParseDuration(":30").has_value());
    CHECK_FALSE(ParseDuration("1:").has_value());
    CHECK_FALSE(ParseDuration("1::30").has_value());
    CHECK_FALSE(ParseDuration("d").has_value());
    CHECK_FALSE(ParseDuration("1d d").has_value());
    CHECK_FALSE(ParseDuration("-1d").has_value());
    CHECK_FALSE(ParseDuration("1:-30").has_value());
    CHECK_FALSE(ParseDuration("0x10").has_value());
    CHECK_FALSE(ParseDuration("1,5").has_value());
    CHECK_FALSE(ParseDuration("1 30").has_value());
}

TEST_CASE("parse_number: whole string only, both signs for signed, bases, no leading plus or spaces")
{
    int i = 0;
    CHECK(ParseNumber("-12", i));
    CHECK(i == -12);
    CHECK_FALSE(ParseNumber("+12", i));
    CHECK_FALSE(ParseNumber(" 12", i));
    CHECK_FALSE(ParseNumber("12 ", i));
    CHECK_FALSE(ParseNumber("", i));
    CHECK_FALSE(ParseNumber("99999999999", i)); // overflow
    uint8_t byte = 0;
    CHECK(ParseNumber("ff", byte, 16));
    CHECK(byte == 0xFF);
    CHECK_FALSE(ParseNumber("100", byte, 16));
    CHECK_FALSE(ParseNumber("-1", byte, 16));
    double value = 0.0;
    CHECK(ParseNumber("1e3", value));
    CHECK(value == 1000.0);
    CHECK(ParseNumber(".5", value));
    CHECK_FALSE(ParseNumber("1.5x", value));
    CHECK(Trim("\t a b \r\n") == "a b");
    CHECK(Trim("   ").empty());
    CHECK(Iequals("AbC", "aBc"));
    CHECK_FALSE(Iequals("abc", "abcd"));
    std::string text;
    AppendGrouped(text, 0);
    CHECK(text == "0");
    text.clear();
    AppendGrouped(text, 999);
    CHECK(text == "999");
    text.clear();
    AppendGrouped(text, 1000);
    CHECK(text == "1 000");
    text.clear();
    AppendGrouped(text, UINT64_MAX);
    CHECK(text == "18 446 744 073 709 551 615");
}
