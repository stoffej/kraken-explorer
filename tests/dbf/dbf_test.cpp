#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <sstream>
#include <string>

#include "db/dbc/dbc_parser.h"
#include "db/dbc/dbc_writer.h"
#include "db/dbf/dbf.h"

// BUSMASTER's Tests/AutoIt/Module_AutomationV2/TestData/StdExtDB.dbf, verbatim.
constexpr const char* kStdExtDb = R"(//******************************BUSMASTER Messages and signals Database ******************************//

[DATABASE_VERSION] 1.3

[PROTOCOL] CAN

[BUSMASTER_VERSION] [1.6.5]

[NUMBER_OF_MESSAGES] 4

[START_MSG] MsgStdLil,257,8,1,1,S
[START_SIGNALS] Sigstd1,64,1,0,U,-1,0,1,0.000000,1.000000,,
[END_MSG]

[START_MSG] MsgStdBig,258,8,1,1,S
[START_SIGNALS] Sigstd2,64,8,0,I,9223372036854775807,-9223372036854775808,0,3.100000,1.000000,,
[END_MSG]

[START_MSG] MsgExtLil,259,8,1,1,X
[START_SIGNALS] SigExt1,1,1,0,B,1,0,1,0.000000,1.000000,,
[END_MSG]

[START_MSG] MsgExtBig,260,8,1,1,X
[START_SIGNALS] SigExt2,64,8,0,I,9223372036854775807,-9223372036854775808,0,1.800000,1.000000,,
[END_MSG]
)";

TEST_CASE("BUSMASTER's own sample: ids, frame formats, byte orders")
{
    CanDb db;
    std::string error;
    REQUIRE(DbfParse(kStdExtDb, db, &error));
    REQUIRE(db.messages.size() == 4);
    const CanDbMessage* big = CanDbFindMessage(db, 258);
    REQUIRE(big != nullptr);
    CHECK(big->signals[0].big_endian);
    CHECK(big->signals[0].start_bit == 0); // 64-bit Motorola: LSB in byte 8 -> MSB is the first bit
    CHECK(big->signals[0].offset == doctest::Approx(3.1));
    CHECK(CanDbFindMessage(db, 259 | 0x80000000u) != nullptr); // X = extended
    const CanDbSignal& signal = CanDbFindMessage(db, 259 | 0x80000000u)->signals[0];
    CHECK(signal.is_unsigned);
    CHECK(signal.length == 1);
    CHECK(signal.max == 1.0);
}

TEST_CASE("app-style value descriptions and older versions")
{
    CanDb db;
    REQUIRE(DbfParse("[DATABASE_VERSION] 1.3\n[NUMBER_OF_MESSAGES] 1\n[START_MSG] Msg1,85,8,1,1,S\n"
                      "[START_SIGNALS] Sig1,8,1,0,I,127,-128,1,0.000000,1.000000,,\n[VALUE_DESCRIPTION] Test1,22\n"
                      "[VALUE_DESCRIPTION] \"ideal,1\",1\n[END_MSG]\n",
                      db));
    const CanDbSignal& signal = db.messages.at(85).signals[0];
    CHECK(signal.value_table.at(22) == "Test1");
    CHECK(signal.value_table.at(1) == "ideal,1");
    CHECK(signal.min == -128.0);
    CHECK(signal.max == 127.0);
    // Version 1.2: BUSMASTER loads every signal as Intel.
    REQUIRE(DbfParse("[DATABASE_VERSION] 1.2\n[START_MSG] M,1,8,1,1,S\n[START_SIGNALS] S,8,2,0,U,255,0,0,0,1,,\n[END_MSG]\n", db));
    CHECK_FALSE(db.messages.at(1).signals[0].big_endian);
}

constexpr const char* kDbc = R"(VERSION ""

BU_: ECU Tester

BO_ 291 Status: 8 ECU
 SG_ Speed : 7|12@0+ (0.1,0) [0|409.5] "km/h" Tester
 SG_ Mode : 1|6@0+ (1,0) [0|63] "" Tester
 SG_ Temp : 16|8@1- (0.5,-40) [-104|23.5] "degC" Tester
 SG_ Ratio : 32|32@1- (1,0) [0|0] "" Tester

BO_ 2147484160 Ext: 8 Tester
 SG_ Sel M : 0|8@1+ (1,0) [0|255] "" ECU
 SG_ A m1 : 8|16@1+ (0.001,0) [0|65.535] "V" ECU
 SG_ B m2 : 15|16@0- (1,10) [-32758|32777] "" ECU

CM_ BO_ 291 "Vehicle status";
CM_ SG_ 291 Speed "Wheel speed, filtered";
SIG_VALTYPE_ 291 Ratio : 1;
VAL_ 291 Mode 0 "Off" 1 "On, normal" 2 "Service" ;
)";

TEST_CASE("DBC -> DBF -> CanDb keeps every signal decoding the same")
{
    CanDb a;
    REQUIRE(DbcParse(kDbc, a));
    std::ostringstream out;
    DbfWrite(a, out);
    CanDb db;
    std::string error;
    REQUIRE(DbfParse(out.str(), db, &error));
    REQUIRE(db.messages.size() == a.messages.size());
    for (const auto& [id, original] : a.messages)
    {
        const CanDbMessage& mb = db.messages.at(id);
        CHECK(mb.name == original.name);
        CHECK(mb.dlc == original.dlc);
        CHECK(mb.sender == original.sender);
        CHECK(mb.comment == original.comment);
        CHECK(mb.muxer == original.muxer);
        REQUIRE(mb.signals.size() == original.signals.size());
        for (std::size_t i = 0; i < original.signals.size(); ++i)
        {
            const CanDbSignal& sa = original.signals[i];
            const CanDbSignal& signal = mb.signals[i];
            INFO(sa.name);
            CHECK(signal.name == sa.name);
            CHECK(signal.start_bit == sa.start_bit);
            CHECK(signal.length == sa.length);
            CHECK(signal.big_endian == sa.big_endian);
            CHECK(signal.is_unsigned == sa.is_unsigned);
            CHECK(signal.value_type == sa.value_type);
            CHECK(signal.factor == sa.factor);
            CHECK(signal.offset == sa.offset);
            CHECK(signal.unit == sa.unit);
            CHECK(signal.is_muxer == sa.is_muxer);
            CHECK(signal.is_muxed == sa.is_muxed);
            CHECK(signal.mux_value == sa.mux_value);
            CHECK(signal.comment == sa.comment);
            CHECK(signal.value_table == sa.value_table);
            if (sa.min != 0.0 || sa.max != 0.0)
            {
                CHECK(signal.min == doctest::Approx(sa.min));
                CHECK(signal.max == doctest::Approx(sa.max));
            }
            // Same bits out of a frame.
            BusMessage message{.len = 8};
            for (int k = 0; k < 8; ++k)
            {
                message.data[k] = static_cast<uint8_t>(0x3C + 37 * k);
            }
            CHECK(CanSignalExtractRaw(signal, message) == CanSignalExtractRaw(sa, message));
        }
    }
    // BUSMASTER's DBC->DBF placement of a Motorola signal: DBC start 1, length 6 -> byte 2, bit 4
    // (its LSB), checked by hand against DBFSignal.cpp.
    CHECK(out.str().find("[START_SIGNALS] Mode,6,2,4,U,63,0,0,0,1,,,") != std::string::npos);
    CHECK(out.str().find("[START_SIGNALS] Speed,12,2,4,U,4095,0,0,0,0.1,km/h,,") != std::string::npos);
    CHECK(out.str().find("[NUMBER_OF_MESSAGES] 2") != std::string::npos);
    CHECK(out.str().find("[START_MSG] Ext,512,8,3,1,X,Tester") != std::string::npos);
}
