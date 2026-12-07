// UDS window hints: each rule warns on a value that leaves the standard and stays quiet otherwise.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <vector>

#include "ui/uds_hints.h"

TEST_CASE("ids")
{
    CHECK(uds_hint_ids(0x7E0, 0x7E8, false).empty());
    CHECK(uds_hint_ids(0x700, 0x708, false).empty()); // not OBD: any pair
    CHECK(!uds_hint_ids(0x7E0, 0x7E0, false).empty());
    CHECK(uds_hint_ids(0x7E1, 0x7E8, false).find("7E9") != std::string::npos);
    CHECK(!uds_hint_ids(0x7DF, 0x7E8, false).empty());
    CHECK(uds_hint_ids(0x18DA10F1, 0x18DAF110, true).empty());
    CHECK(uds_hint_ids(0x14DA10F1, 0x14DAF110, true).empty()); // other priority
    CHECK(uds_hint_ids(0x18DA10F1, 0x18DAF111, true).find("18DAF110") != std::string::npos);
    CHECK(!uds_hint_ids(0x18DB33F1, 0x18DAF110, true).empty());
    CHECK(!uds_hint_ids(0x18EF10F1, 0x18EFF110, true).empty());
}

TEST_CASE("fallback fields")
{
    CHECK(uds_hint_byte("CC", 0xCC).empty());
    CHECK(uds_hint_byte("1CC", 0xCC).find("CC is sent") != std::string::npos);
    CHECK(uds_hint_byte("", 0xCC).find("CC is sent") != std::string::npos);
    CHECK(uds_hint_byte("", 0, true).empty());
    CHECK(!uds_hint_byte("ZZ", 0, true).empty());
    CHECK(uds_hint_hex_id("7FF", 0x7FF, 0x7FF).empty());
    CHECK(!uds_hint_hex_id("800", 0x7FF, 0x7FF).empty());
    CHECK(uds_hint_hex_id("", 0x700, 0x7FF).find("700 is used") != std::string::npos);
    CHECK(uds_hint_dtc_mask("FF").empty());
    CHECK(!uds_hint_dtc_mask("00").empty());
    CHECK(!uds_hint_dtc_mask("").empty());
}

TEST_CASE("timing")
{
    CHECK(uds_hint_ms("1000", 1000, 50, true, "P2server_max").empty());
    CHECK(uds_hint_ms("50", 1000, 50, true, "P2server_max").empty());
    CHECK(!uds_hint_ms("20", 1000, 50, true, "P2server_max").empty());
    CHECK(uds_hint_ms("x", 1000, 50, true, "P2").find("1000 ms is used") != std::string::npos);
    CHECK(uds_hint_ms("1000", 1000, 1000, false, "N_Bs").empty());
    CHECK(!uds_hint_ms("1500", 1000, 1000, false, "N_Bs").empty());
    CHECK(uds_hint_ms("40", 40, 0, false, "").empty());
}

TEST_CASE("DID, routine, security")
{
    CHECK(uds_hint_did(0xF190, false).empty());
    CHECK(!uds_hint_did(0x0010, false).empty());
    CHECK(!uds_hint_did(0xF210, false).empty());
    CHECK(!uds_hint_did(0xF310, true).empty());
    CHECK(uds_hint_did(0xF186, false).empty());
    CHECK(!uds_hint_did(0xF186, true).empty());
    CHECK(uds_hint_rid(0x0203).empty());
    CHECK(!uds_hint_rid(0x0001).empty());
    CHECK(!uds_hint_rid(0xFF00).empty());
    CHECK(uds_hint_security_level("01").empty());
    CHECK(uds_hint_security_level("11").empty());
    CHECK(uds_hint_security_level("02").find("03 is sent") != std::string::npos);
    CHECK(!uds_hint_security_level("00").empty());
    CHECK(!uds_hint_security_level("7F").empty());
    CHECK(!uds_hint_security_level("81").empty());
    CHECK(!uds_hint_security_level("43").empty());
    CHECK(!uds_hint_security_level("").empty());
}

TEST_CASE("raw")
{
    const auto h = [](std::initializer_list<uint8_t> b) { return uds_hint_raw(std::vector<uint8_t>(b)); };
    CHECK(h({0x22, 0xF1, 0x90}).empty());
    CHECK(h({0x22, 0xF1, 0x90, 0xF1, 0x8C}).empty());
    CHECK(!h({0x22, 0xF1}).empty());
    CHECK(!h({0x22, 0xF1, 0x90, 0xF1}).empty());
    CHECK(h({0x10, 0x03}).empty());
    CHECK(!h({0x10}).empty());
    CHECK(!h({0x10, 0x03, 0x00}).empty());
    CHECK(h({0x62, 0xF1, 0x90}).find("request 22") != std::string::npos);
    CHECK(!h({0x7F, 0x22, 0x31}).empty());
    CHECK(h({0x27, 0x01}).empty());
    CHECK(!h({0x27, 0x02}).empty());
    CHECK(h({0x27, 0x02, 0xAB}).empty());
    CHECK(h({0x31, 0x01, 0x02, 0x03}).empty());
    CHECK(!h({0x31, 0x01, 0x02}).empty());
    CHECK(h({0xAA, 0xBB}).empty()); // unknown service: no rule
}
