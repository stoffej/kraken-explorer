// UDS window hints: each rule warns on a value that leaves the standard and stays quiet otherwise.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <vector>

#include "ui/uds_hints.h"

TEST_CASE("ids")
{
    CHECK(UdsHintIds(0x7E0, 0x7E8, false).empty());
    CHECK(UdsHintIds(0x700, 0x708, false).empty()); // not OBD: any pair
    CHECK(!UdsHintIds(0x7E0, 0x7E0, false).empty());
    CHECK(UdsHintIds(0x7E1, 0x7E8, false).find("7E9") != std::string::npos);
    CHECK(!UdsHintIds(0x7DF, 0x7E8, false).empty());
    CHECK(UdsHintIds(0x18DA10F1, 0x18DAF110, true).empty());
    CHECK(UdsHintIds(0x14DA10F1, 0x14DAF110, true).empty()); // other priority
    CHECK(UdsHintIds(0x18DA10F1, 0x18DAF111, true).find("18DAF110") != std::string::npos);
    CHECK(!UdsHintIds(0x18DB33F1, 0x18DAF110, true).empty());
    CHECK(!UdsHintIds(0x18EF10F1, 0x18EFF110, true).empty());
}

TEST_CASE("fallback fields")
{
    CHECK(UdsHintByte("CC", 0xCC).empty());
    CHECK(UdsHintByte("1CC", 0xCC).find("CC is sent") != std::string::npos);
    CHECK(UdsHintByte("", 0xCC).find("CC is sent") != std::string::npos);
    CHECK(UdsHintByte("", 0, true).empty());
    CHECK(!UdsHintByte("ZZ", 0, true).empty());
    CHECK(UdsHintHexId("7FF", 0x7FF, 0x7FF).empty());
    CHECK(!UdsHintHexId("800", 0x7FF, 0x7FF).empty());
    CHECK(UdsHintHexId("", 0x700, 0x7FF).find("700 is used") != std::string::npos);
    CHECK(UdsHintDtcMask("FF").empty());
    CHECK(!UdsHintDtcMask("00").empty());
    CHECK(!UdsHintDtcMask("").empty());
}

TEST_CASE("timing")
{
    CHECK(UdsHintMs("1000", 1000, 50, true, "P2server_max").empty());
    CHECK(UdsHintMs("50", 1000, 50, true, "P2server_max").empty());
    CHECK(!UdsHintMs("20", 1000, 50, true, "P2server_max").empty());
    CHECK(UdsHintMs("x", 1000, 50, true, "P2").find("1000 ms is used") != std::string::npos);
    CHECK(UdsHintMs("1000", 1000, 1000, false, "N_Bs").empty());
    CHECK(!UdsHintMs("1500", 1000, 1000, false, "N_Bs").empty());
    CHECK(UdsHintMs("40", 40, 0, false, "").empty());
}

TEST_CASE("DID, routine, security")
{
    CHECK(UdsHintDid(0xF190, false).empty());
    CHECK(!UdsHintDid(0x0010, false).empty());
    CHECK(!UdsHintDid(0xF210, false).empty());
    CHECK(!UdsHintDid(0xF310, true).empty());
    CHECK(UdsHintDid(0xF186, false).empty());
    CHECK(!UdsHintDid(0xF186, true).empty());
    CHECK(UdsHintRid(0x0203).empty());
    CHECK(!UdsHintRid(0x0001).empty());
    CHECK(!UdsHintRid(0xFF00).empty());
    CHECK(UdsHintSecurityLevel("01").empty());
    CHECK(UdsHintSecurityLevel("11").empty());
    CHECK(UdsHintSecurityLevel("02").find("03 is sent") != std::string::npos);
    CHECK(!UdsHintSecurityLevel("00").empty());
    CHECK(!UdsHintSecurityLevel("7F").empty());
    CHECK(!UdsHintSecurityLevel("81").empty());
    CHECK(!UdsHintSecurityLevel("43").empty());
    CHECK(!UdsHintSecurityLevel("").empty());
}

TEST_CASE("raw")
{
    const auto hint = [](std::initializer_list<uint8_t> bytes) { return UdsHintRaw(std::vector<uint8_t>(bytes)); };
    CHECK(hint({0x22, 0xF1, 0x90}).empty());
    CHECK(hint({0x22, 0xF1, 0x90, 0xF1, 0x8C}).empty());
    CHECK(!hint({0x22, 0xF1}).empty());
    CHECK(!hint({0x22, 0xF1, 0x90, 0xF1}).empty());
    CHECK(hint({0x10, 0x03}).empty());
    CHECK(!hint({0x10}).empty());
    CHECK(!hint({0x10, 0x03, 0x00}).empty());
    CHECK(hint({0x62, 0xF1, 0x90}).find("request 22") != std::string::npos);
    CHECK(!hint({0x7F, 0x22, 0x31}).empty());
    CHECK(hint({0x27, 0x01}).empty());
    CHECK(!hint({0x27, 0x02}).empty());
    CHECK(hint({0x27, 0x02, 0xAB}).empty());
    CHECK(hint({0x31, 0x01, 0x02, 0x03}).empty());
    CHECK(!hint({0x31, 0x01, 0x02}).empty());
    CHECK(hint({0xAA, 0xBB}).empty()); // unknown service: no rule
}
