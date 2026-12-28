// dbc_check: semantic problems of an in-memory CanDb, one case per check. Databases are
// built by hand so cases the parser would refuse (length 0, float32 of 16 bits) are
// reachable. Bit positions follow the DBC spec: an Intel signal's start bit is its LSB
// counted LSB-first per byte, a Motorola signal is stored by the parser as a sequential
// MSB-first index (CanDbSignal::start_bit), so byte 0 is Intel bits 0..7 and Motorola
// (internal) bits 0..7 in opposite order.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "db/dbc/dbc_check.h"
#include "db/model/can_db.h"

namespace
{

[[nodiscard]] CanDbSignal Sig(std::string name, uint16_t start_bit, uint16_t length, bool big_endian = false)
{
    return CanDbSignal{.name = std::move(name), .start_bit = start_bit, .length = length, .is_unsigned = true,
                       .big_endian = big_endian, .max = 1.0};
}

[[nodiscard]] CanDbSignal Muxer(std::string name, uint16_t start_bit, uint16_t length)
{
    CanDbSignal signal = Sig(std::move(name), start_bit, length);
    signal.is_muxer = true;
    return signal;
}

[[nodiscard]] CanDbSignal Muxed(std::string name, uint16_t start_bit, uint16_t length, uint32_t mux_value)
{
    CanDbSignal signal = Sig(std::move(name), start_bit, length);
    signal.is_muxed = true;
    signal.mux_value = mux_value;
    return signal;
}

// Wires msg.muxer like the parser does.
[[nodiscard]] CanDbMessage Message(std::string name, uint32_t raw_id, std::initializer_list<CanDbSignal> signals,
                                   uint8_t dlc = 8)
{
    CanDbMessage msg{.name = std::move(name), .raw_id = raw_id, .dlc = dlc};
    for (const CanDbSignal& signal : signals)
    {
        msg.signals.push_back(signal);
        if (signal.is_muxer) { msg.muxer = static_cast<int>(msg.signals.size() - 1); }
    }
    return msg;
}

[[nodiscard]] CanDb DbOf(std::initializer_list<CanDbMessage> messages)
{
    CanDb db;
    for (const CanDbMessage& message : messages) { db.messages[message.raw_id] = message; }
    return db;
}

// A finding containing `text`; semantic findings are never tied to a line.
[[nodiscard]] bool Has(const std::vector<DbcError>& errors, std::string_view text)
{
    for (const DbcError& dbc_error : errors)
    {
        if (dbc_error.line == 0 && dbc_error.message.find(text) != std::string::npos) { return true; }
    }
    return false;
}

// For INFO(): every message on its own line, shown when an assertion fails.
[[nodiscard]] std::string Joined(const std::vector<DbcError>& errors)
{
    std::string all;
    for (const DbcError& dbc_error : errors) { all += dbc_error.message + "\n"; }
    return all;
}

} // namespace

TEST_CASE("a consistent database has no findings")
{
    const CanDb db = DbOf({
        Message("Plain", 0x100, {Sig("A", 0, 16), Sig("B", 16, 8, true), Sig("C", 24, 8), Sig("D", 63, 1, true)}),
        // Muxed signals with different mux values may share bits; the muxer itself may not.
        Message("Mux", 0x200, {Muxer("Mode", 0, 8), Muxed("V0", 8, 16, 0), Muxed("V1", 8, 16, 1), Muxed("W1", 24, 8, 1)}),
        Message("Ext", 0x80000123u, {Sig("E", 0, 8)}, 1),
    });
    const auto errors = DbcCheck(db);
    INFO(Joined(errors));
    CHECK(errors.empty());
}

TEST_CASE("duplicate message names")
{
    const auto errors = DbcCheck(DbOf({Message("Same", 0x100, {}), Message("Same", 0x200, {}), Message("Other", 0x300, {})}));
    INFO(Joined(errors));
    CHECK(errors.size() == 1);
    CHECK(Has(errors, "Same: duplicate message name"));
    CHECK(Has(errors, "256"));
    CHECK(Has(errors, "512"));
}

TEST_CASE("duplicate signal names within a message")
{
    const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Sig("X", 0, 8), Sig("X", 8, 8)}),
                                         Message("N", 0x200, {Sig("X", 0, 8)})}));   // same name elsewhere is fine
    INFO(Joined(errors));
    CHECK(errors.size() == 1);
    CHECK(Has(errors, "M.X: duplicate signal name"));
}

TEST_CASE("signal length 0")
{
    const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Sig("Empty", 8, 0)})}));
    INFO(Joined(errors));
    CHECK(errors.size() == 1);
    CHECK(Has(errors, "M.Empty: length 0"));
}

TEST_CASE("signal bits outside dlc")
{
    SUBCASE("intel")
    {
        const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Sig("Late", 60, 8)})}));
        INFO(Joined(errors));
        CHECK(errors.size() == 1);
        CHECK(Has(errors, "M.Late: bits 60..67 exceed dlc 8"));
    }
    SUBCASE("motorola")
    {
        const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Sig("Late", 8, 16, true)}, 2)}));
        INFO(Joined(errors));
        CHECK(errors.size() == 1);
        CHECK(Has(errors, "M.Late: bits 8..23 exceed dlc 2"));
    }
    SUBCASE("exactly filling the payload is fine")
    {
        CHECK(DbcCheck(DbOf({Message("M", 0x100, {Sig("Full", 0, 16), Sig("Top", 16, 16, true)}, 4)})).empty());
    }
}

TEST_CASE("overlapping plain signals")
{
    SUBCASE("intel over intel")
    {
        const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Sig("A", 0, 16), Sig("B", 8, 8)})}));
        INFO(Joined(errors));
        CHECK(errors.size() == 1);
        CHECK(Has(errors, "M.A: bits 0..15 overlap B (bits 8..15)"));
    }
    SUBCASE("motorola over motorola")
    {
        const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Sig("A", 40, 16, true), Sig("B", 48, 16, true)})}));
        INFO(Joined(errors));
        CHECK(errors.size() == 1);
        CHECK(Has(errors, "M.A: bits 40..55 overlap B (bits 48..63)"));
    }
    SUBCASE("intel against motorola in the same byte")
    {
        // Motorola internal 0..3 = DBC 7|4@0 = the high nibble of byte 0; Intel 4|4@1 is the
        // same nibble, Intel 0|4@1 the low nibble.
        const auto clash = DbcCheck(DbOf({Message("M", 0x100, {Sig("Hi", 0, 4, true), Sig("Also", 4, 4)})}));
        INFO(Joined(clash));
        CHECK(clash.size() == 1);
        CHECK(Has(clash, "M.Hi: bits 0..3 overlap Also (bits 4..7)"));

        CHECK(DbcCheck(DbOf({Message("M", 0x100, {Sig("Hi", 0, 4, true), Sig("Lo", 0, 4)})})).empty());
    }
}

TEST_CASE("overlapping multiplexed signals")
{
    SUBCASE("muxed against a plain signal")
    {
        const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Muxer("Mode", 0, 8), Sig("Plain", 8, 8), Muxed("V0", 8, 16, 0)})}));
        INFO(Joined(errors));
        CHECK(errors.size() == 1);
        CHECK(Has(errors, "M.Plain: bits 8..15 overlap V0 (bits 8..23)"));
    }
    SUBCASE("muxed against the muxer")
    {
        const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Muxer("Mode", 0, 8), Muxed("V0", 4, 8, 0)})}));
        INFO(Joined(errors));
        CHECK(errors.size() == 1);
        CHECK(Has(errors, "M.Mode: bits 0..7 overlap V0 (bits 4..11)"));
    }
    SUBCASE("same mux value")
    {
        const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Muxer("Mode", 0, 8), Muxed("V0", 8, 16, 3), Muxed("W0", 16, 8, 3)})}));
        INFO(Joined(errors));
        CHECK(errors.size() == 1);
        CHECK(Has(errors, "M.V0: bits 8..23 overlap W0 (bits 16..23)"));
    }
    SUBCASE("different mux values may overlap")
    {
        CHECK(DbcCheck(DbOf({Message("M", 0x100, {Muxer("Mode", 0, 8), Muxed("V0", 8, 16, 0), Muxed("V1", 8, 16, 1)})})).empty());
    }
}

TEST_CASE("muxed signal without a multiplexer")
{
    const auto errors = DbcCheck(DbOf({Message("M", 0x100, {Sig("Plain", 0, 8), Muxed("V2", 8, 8, 2)})}));
    INFO(Joined(errors));
    CHECK(errors.size() == 1);
    CHECK(Has(errors, "M.V2: multiplexed (m2) but M has no multiplexer"));
}

TEST_CASE("factor 0")
{
    CanDbSignal flat = Sig("Flat", 0, 8);
    flat.factor = 0.0;
    const auto errors = DbcCheck(DbOf({Message("M", 0x100, {flat})}));
    INFO(Joined(errors));
    CHECK(errors.size() == 1);
    CHECK(Has(errors, "M.Flat: factor 0"));
}

TEST_CASE("min greater than max")
{
    CanDbSignal inverted = Sig("Inv", 0, 8);
    inverted.min = 10.0;
    inverted.max = 5.0;
    const auto errors = DbcCheck(DbOf({Message("M", 0x100, {inverted})}));
    INFO(Joined(errors));
    CHECK(errors.size() == 1);
    CHECK(Has(errors, "M.Inv: min 10 > max 5"));

    CanDbSignal equal = Sig("Eq", 0, 8);   // min == max (the DBC "unspecified" [0|0]) is fine
    equal.max = 0.0;
    CHECK(DbcCheck(DbOf({Message("M", 0x100, {equal})})).empty());
}

TEST_CASE("float signals of the wrong length")
{
    CanDbSignal f = Sig("F", 0, 16);
    f.value_type = SignalValueType::kFloat32;
    CanDbSignal signal = Sig("D", 16, 32);
    signal.value_type = SignalValueType::kFloat64;
    const auto errors = DbcCheck(DbOf({Message("M", 0x100, {f, signal})}));
    INFO(Joined(errors));
    CHECK(errors.size() == 2);
    CHECK(Has(errors, "M.F: float32 needs length 32, has 16"));
    CHECK(Has(errors, "M.D: float64 needs length 64, has 32"));

    CanDbSignal ok_f = Sig("F", 0, 32);
    ok_f.value_type = SignalValueType::kFloat32;
    CanDbSignal ok_d = Sig("D", 0, 64);
    ok_d.value_type = SignalValueType::kFloat64;
    CHECK(DbcCheck(DbOf({Message("A", 0x100, {ok_f}), Message("B", 0x200, {ok_d})})).empty());
}
