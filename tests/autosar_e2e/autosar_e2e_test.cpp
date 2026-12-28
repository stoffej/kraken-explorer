// AUTOSAR E2E Profile 2 CRC (CRC-8H2F).
//
// A wrong CRC here is invisible in Kraken Explorer itself -- it only shows up as a real
// ECU silently rejecting every frame the TX generator sends. The anchors are
// therefore external: the check value from the AUTOSAR CRC specification, and a
// bitwise reimplementation that shares no code with the lookup table under test.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string_view>

#include "core/autosar_e2e.h"

namespace
{

// Bitwise CRC-8H2F, deliberately not table driven: poly 0x2F, init 0xFF,
// non-reflected, final xor 0xFF.
[[nodiscard]] uint8_t ReferenceCrc8h2f(std::string_view data)
{
    uint8_t crc = 0xFF;
    for (const char byte : data)
    {
        crc ^= static_cast<uint8_t>(byte);
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc & 0x80u) ? static_cast<uint8_t>((crc << 1) ^ 0x2Fu) : static_cast<uint8_t>(crc << 1);
        }
    }
    return crc ^ 0xFFu;
}

[[nodiscard]] BusMessage MessageFromHex(std::string_view hex)
{
    const auto nibble = [](char digit) { return static_cast<uint8_t>(digit <= '9' ? digit - '0' : (digit | 0x20) - 'a' + 10); };
    BusMessage msg;
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
    {
        msg.data[i / 2] = static_cast<uint8_t>((nibble(hex[i]) << 4) | nibble(hex[i + 1]));
    }
    SetLength(msg, static_cast<int>(hex.size() / 2));
    return msg;
}

} // namespace

// The AUTOSAR CRC specification gives 0xDF as the CRC-8H2F check value for the
// ASCII string "123456789" (init 0xFF, final xor 0xFF). If the polynomial or the
// table is wrong, this is the assertion that says so.
TEST_CASE("spec check value")
{
    constexpr std::string_view kInput = "123456789";
    uint8_t crc = 0xFF;
    for (const char byte : kInput)
    {
        crc = Crc8h2fByte(crc, static_cast<uint8_t>(byte));
    }
    CHECK(static_cast<uint8_t>(crc ^ 0xFFu) == 0xDF);
    CHECK(ReferenceCrc8h2f(kInput) == 0xDF);
}

// The header builds its table with consteval; recompute it bitwise here so a
// mistake in the table generator cannot hide behind itself.
TEST_CASE("table matches bitwise implementation")
{
    for (int i = 0; i < 256; ++i)
    {
        auto expected = static_cast<uint8_t>(i);
        for (int bit = 0; bit < 8; ++bit)
        {
            expected = (expected & 0x80u) ? static_cast<uint8_t>((expected << 1) ^ 0x2Fu)
                                          : static_cast<uint8_t>(expected << 1);
        }
        CAPTURE(i);
        // Crc8h2fByte(0, i) is a plain table lookup at index i.
        CHECK(Crc8h2fByte(0, static_cast<uint8_t>(i)) == expected);
    }
}

// Values from an independent bitwise implementation of the Profile 2 input
// sequence: DataID low, DataID high, 0x00, then data[1..length-1].
TEST_CASE("profile 2 crc")
{
    struct Row
    {
        const char* name;
        const char* payload_hex;
        uint16_t data_id;
        uint8_t expected;
    };
    constexpr Row kRows[] = {
        {.name = "all zero, id 0", .payload_hex = "0000000000000000", .data_id = 0x0000, .expected = 0xE4},
        {.name = "all ff, id 0", .payload_hex = "FFFFFFFFFFFFFFFF", .data_id = 0x0000, .expected = 0xDD},
        {.name = "counter only", .payload_hex = "0003000000000000", .data_id = 0x0123, .expected = 0xAC},
        {.name = "ramp", .payload_hex = "0001020304050607", .data_id = 0x0234, .expected = 0xB8},
        {.name = "high data id", .payload_hex = "000ADEADBEEF0011", .data_id = 0xBEEF, .expected = 0x8A},
        {.name = "minimum dlc 2", .payload_hex = "0005", .data_id = 0x0042, .expected = 0x33},
    };
    for (const auto& row : kRows)
    {
        CAPTURE(row.name);
        CHECK(E2eP2ComputeCrc(MessageFromHex(row.payload_hex), row.data_id) == row.expected);
    }
}

// Byte 0 holds the CRC itself, so it must be fed to the CRC as 0x00 regardless
// of what the frame currently carries there.
TEST_CASE("crc ignores byte zero")
{
    const uint8_t crc = E2eP2ComputeCrc(MessageFromHex("0001020304050607"), 0x1234);
    CHECK(E2eP2ComputeCrc(MessageFromHex("FF01020304050607"), 0x1234) == crc);
    CHECK(E2eP2ComputeCrc(MessageFromHex("A501020304050607"), 0x1234) == crc);
}

TEST_CASE("crc depends on counter nibble")
{
    BusMessage msg = MessageFromHex("0000000000000000");
    const uint8_t crc0 = E2eP2ComputeCrc(msg, 0x1234);
    msg.data[1] = 0x01;
    CHECK(E2eP2ComputeCrc(msg, 0x1234) != crc0);
}

TEST_CASE("crc depends on data id")
{
    const BusMessage msg = MessageFromHex("0001020304050607");
    CHECK(E2eP2ComputeCrc(msg, 0x0000) != E2eP2ComputeCrc(msg, 0x0001));
    // Both DataID bytes must be mixed in, in the documented low-then-high order.
    CHECK(E2eP2ComputeCrc(msg, 0x0100) != E2eP2ComputeCrc(msg, 0x0001));
}

// The CRC runs to the frame's length, so a shorter frame must produce a different
// value even when the underlying buffer bytes are identical.
TEST_CASE("crc depends on length")
{
    BusMessage msg = MessageFromHex("0001020304050607");
    const uint8_t crc8 = E2eP2ComputeCrc(msg, 0x1234);
    SetLength(msg, 4);
    CHECK(E2eP2ComputeCrc(msg, 0x1234) != crc8);
}

TEST_CASE("crc covers full FD payload")
{
    BusMessage msg;
    SetLength(msg, 64);
    for (int i = 1; i < 64; i++)
    {
        msg.data[i] = static_cast<uint8_t>((i * 7) & 0xFF);
    }
    CHECK(E2eP2ComputeCrc(msg, 0x1337) == 0x90);

    // Changing the very last byte must change the CRC: proof the loop reaches it.
    msg.data[63] ^= 0xFF;
    CHECK(E2eP2ComputeCrc(msg, 0x1337) != 0x90);
}

// A len beyond the 64-byte buffer (corrupt input, Python binding) must not read past it.
TEST_CASE("crc stops at the buffer end")
{
    BusMessage msg;
    SetLength(msg, 64);
    const uint8_t crc = E2eP2ComputeCrc(msg, 0x1337);
    msg.len = 200;
    CHECK(E2eP2ComputeCrc(msg, 0x1337) == crc);
}
