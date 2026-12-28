// UDS client (decoders/uds_client): ISO-TP send and receive against a fake ECU that answers
// from inside the send callback, functional scans, address learning and response text.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <atomic>
#include <functional>
#include <initializer_list>
#include <map>
#include <vector>

#include "decoders/uds_client.h"

namespace
{

using Bytes = std::vector<uint8_t>;

BusMessage Frame(uint32_t id, std::initializer_list<uint8_t> bytes, bool ext = false, uint16_t iface = 0, int64_t timestamp_ns = 0)
{
    BusMessage message{};
    message.id = id;
    message.iface = iface;
    message.flags = ext ? bus_flag::kExtended : 0;
    message.ts_ns = timestamp_ns;
    std::size_t i = 0;
    for (const uint8_t byte : bytes)
    {
        message.data[i++] = byte;
    }
    SetLength(message, 8);
    return message;
}

// The ECU side: sees every frame the tester sends, answers through UdsClientRx.
struct Ecu
{
    UdsClient client;
    std::vector<BusMessage> sent; // by the tester
    std::function<void(Ecu&, const BusMessage&)> on_frame;

    UdsSend Send()
    {
        return [this](const BusMessage& message)
        {
            sent.push_back(message);
            if (on_frame)
            {
                on_frame(*this, message);
            }
            return true;
        };
    }
    void Reply(uint32_t id, std::initializer_list<uint8_t> bytes, bool ext = false)
    {
        UdsClientRx(&client, Frame(id, bytes, ext));
    }
};

const UdsTarget kEngine{.tx_id = 0x7E0, .rx_id = 0x7E8};
const UdsTiming kQuick{.p2 = std::chrono::milliseconds(50), .p2_star = std::chrono::milliseconds(200),
                      .n_bs = std::chrono::milliseconds(50), .n_cr = std::chrono::milliseconds(50)};

} // namespace

TEST_CASE("single frame request and response, padded to 8 bytes")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage&) { e.Reply(0x7E8, {0x06, 0x50, 0x03, 0x00, 0x32, 0x01, 0xF4}); };
    const Bytes req = {0x10, 0x03};
    const UdsResult result = UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick);
    CHECK(result.error.empty());
    CHECK(result.response == Bytes{0x50, 0x03, 0x00, 0x32, 0x01, 0xF4});
    REQUIRE(ecu.sent.size() == 1);
    CHECK(ecu.sent[0].id == 0x7E0);
    CHECK(ecu.sent[0].len == 8);
    CHECK(ecu.sent[0].data[0] == 0x02);
    CHECK(ecu.sent[0].data[3] == 0xCC);
    CHECK(UdsDescribe(req, result.response) == "session 0x03 active, P2 50 ms P2* 5000 ms");
}

TEST_CASE("multi-frame response: the tester sends a flow control, the rest is reassembled")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage& message)
    {
        if (message.data[1] == 0x22)
        {
            e.Reply(0x7E8, {0x10, 0x14, 0x62, 0xF1, 0x90, 'W', 'K', 'R'}); // 20 bytes
        }
        else if ((message.data[0] >> 4) == 3)
        {
            e.Reply(0x7E8, {0x21, 'A', 'K', 'E', 'N', '0', '1', '2'});
            e.Reply(0x7E8, {0x22, '3', '4', '5', '6', '7', '8', '9'});
        }
    };
    const Bytes req = {0x22, 0xF1, 0x90};
    const UdsResult result = UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick);
    REQUIRE(result.error.empty());
    CHECK(result.response.size() == 20);
    CHECK(UdsDescribe(req, result.response).ends_with("\"WKRAKEN0123456789\""));
    REQUIRE(ecu.sent.size() == 2);
    CHECK(ecu.sent[1].data[0] == 0x30); // clear to send, no block limit
}

TEST_CASE("multi-frame request honours block size and waits for the next flow control")
{
    Ecu ecu;
    int cfs = 0;
    ecu.on_frame = [&cfs](Ecu& e, const BusMessage& message)
    {
        const uint8_t pci = message.data[0] >> 4;
        if (pci == 1)
        {
            e.Reply(0x7E8, {0x31}); // WAIT first: the tester keeps waiting
            e.Reply(0x7E8, {0x30, 0x02, 0x01}); // then go, two frames per block, 1 ms apart
        }
        else if (pci == 2 && ++cfs % 2 == 0 && cfs < 3)
        {
            e.Reply(0x7E8, {0x30, 0x02, 0x01});
        }
        if (pci == 2 && cfs == 3)
        {
            e.Reply(0x7E8, {0x03, 0x6E, 0xF1, 0x90});
        }
    };
    Bytes req = {0x2E, 0xF1, 0x90};
    for (int i = 0; i < 21; ++i)
    {
        req.push_back(static_cast<uint8_t>('A' + i));
    }
    const UdsResult result = UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick);
    CHECK(result.error.empty());
    CHECK(result.response == Bytes{0x6E, 0xF1, 0x90});
    REQUIRE(ecu.sent.size() == 4); // FF + 3 CF (6 + 7 + 7 + 4 = 24)
    CHECK(ecu.sent[0].data[0] == 0x10);
    CHECK(ecu.sent[0].data[1] == 24);
    CHECK(ecu.sent[1].data[0] == 0x21);
    CHECK(ecu.sent[3].data[0] == 0x23);
    CHECK(ecu.sent[3].data[4] == 'U');
    CHECK(ecu.sent[3].data[5] == 0xCC); // padding after the last byte
}

TEST_CASE("flow control overflow and a missing flow control end the request")
{
    Ecu ecu;
    const Bytes req(12, 0x2E);
    ecu.on_frame = [](Ecu& e, const BusMessage&) { e.Reply(0x7E8, {0x32}); };
    CHECK(UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick).error.find("overflow") != std::string::npos);
    ecu.on_frame = nullptr;
    CHECK(UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick).error.find("N_Bs") != std::string::npos);
}

TEST_CASE("response pending extends the wait, a negative response is a response")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage&)
    {
        e.Reply(0x7E8, {0x03, 0x7F, 0x31, 0x78});
        e.Reply(0x7E8, {0x05, 0x71, 0x01, 0xFF, 0x00, 0x00});
    };
    const Bytes routine = {0x31, 0x01, 0xFF, 0x00};
    UdsResult result = UdsRequest(ecu.client, ecu.Send(), kEngine, routine, kQuick);
    CHECK(result.response == Bytes{0x71, 0x01, 0xFF, 0x00, 0x00});
    CHECK(UdsDescribe(routine, result.response) == "routine FF00 sub 0x01: 00");

    ecu.on_frame = [](Ecu& e, const BusMessage&) { e.Reply(0x7E8, {0x03, 0x7F, 0x22, 0x31}); };
    const Bytes read = {0x22, 0x12, 0x34};
    result = UdsRequest(ecu.client, ecu.Send(), kEngine, read, kQuick);
    CHECK(result.error.empty());
    CHECK(result.response == Bytes{0x7F, 0x22, 0x31});
    CHECK(UdsDescribe(read, result.response) == "NRC 0x31 Request Out Of Range");
}

TEST_CASE("no answer, an answer to another service or on another id: timeout")
{
    Ecu ecu;
    const Bytes req = {0x22, 0xF1, 0x90};
    CHECK(UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick).error == "no response within 50 ms");
    ecu.on_frame = [](Ecu& e, const BusMessage&)
    {
        e.Reply(0x7E8, {0x02, 0x7E, 0x00}); // someone else's tester present
        e.Reply(0x7E9, {0x03, 0x62, 0xF1, 0x90});
    };
    CHECK(UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick).error.starts_with("no response"));
    CHECK(ecu.client.active.load() == 0); // the waiter is gone
}

TEST_CASE("suppressPosRspMsgIndicationBit: sent, nothing awaited")
{
    Ecu ecu;
    const Bytes req = {0x3E, 0x80};
    const UdsResult result = UdsRequest(ecu.client, ecu.Send(), kEngine, req, kQuick);
    CHECK(result.suppressed);
    CHECK(result.error.empty());
    CHECK(ecu.sent.size() == 1);
}

TEST_CASE("functional request collects every answering ECU once")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage&)
    {
        e.Reply(0x7E8, {0x02, 0x7E, 0x00});
        e.Reply(0x7E9, {0x02, 0x7E, 0x00});
        e.Reply(0x7E8, {0x02, 0x7E, 0x00}); // twice: listed once
        e.Reply(0x123, {0x08, 0x01, 0x02});  // other traffic
    };
    const Bytes bytes = {0x3E, 0x00};
    const UdsTarget target{.tx_id = 0x7DF};
    const auto found = UdsFunctional(ecu.client, ecu.Send(), target, bytes, std::chrono::milliseconds(30));
    REQUIRE(found.size() == 2);
    CHECK(found[0].rx_id == 0x7E8);
    CHECK(found[1].rx_id == 0x7E9);
    const UdsEcu e = UdsEcuFromResponder(target, 0x7E9);
    CHECK(e.tx_id == 0x7E1);
    CHECK(e.guessed);

    // 29-bit: only answers to this tester (0x18DAF1xx) count, and their address is exact.
    ecu.on_frame = [](Ecu& e, const BusMessage&)
    {
        e.Reply(0x18DAF110, {0x02, 0x7E, 0x00}, true);
        e.Reply(0x18DAF210, {0x02, 0x7E, 0x00}, true);
        e.Reply(0x7E8, {0x02, 0x7E, 0x00});
    };
    const UdsTarget fn29{.tx_id = 0x18DB33F1, .extended = true};
    const auto found29 = UdsFunctional(ecu.client, ecu.Send(), fn29, bytes, std::chrono::milliseconds(30));
    REQUIRE(found29.size() == 1);
    const UdsEcu body = UdsEcuFromResponder(fn29, found29[0].rx_id);
    CHECK(body.tx_id == 0x18DA10F1);
    CHECK(body.rx_id == 0x18DAF110);
    CHECK(!body.guessed);
}

TEST_CASE("functional scan sends from the tester address and keeps only its answers")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage& message)
    {
        if (message.id == 0x18DB33F5)
        {
            e.Reply(0x18DAF510, {0x02, 0x7E, 0x00}, true);
            e.Reply(0x18DAF111, {0x02, 0x7E, 0x00}, true); // another tester's answer
        }
    };
    const auto found = UdsScan(ecu.client, ecu.Send(), 0, std::chrono::milliseconds(30), {}, 0xF5);
    REQUIRE(found.size() == 1);
    CHECK(found[0].tx_id == 0x18DA10F5);
    CHECK(found[0].rx_id == 0x18DAF510);
}

TEST_CASE("a functional request refuses a multi-frame answer, cancel ends a wait")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage&) { e.Reply(0x7E8, {0x10, 0x14, 0x62, 0xF1, 0x90, 'W', 'K', 'R'}); };
    const Bytes req = {0x22, 0xF1, 0x90};
    const UdsTarget target{.tx_id = 0x7DF, .rx_id = 0x7E8};
    CHECK(UdsRequest(ecu.client, ecu.Send(), target, req, kQuick).error.find("physical") != std::string::npos);
    CHECK(ecu.sent.size() == 1); // no flow control went out

    ecu.on_frame = [](Ecu& e, const BusMessage&) { UdsClientCancel(e.client); };
    const UdsTiming slow{.p2 = std::chrono::seconds(10)};
    CHECK(UdsRequest(ecu.client, ecu.Send(), kEngine, req, slow).error == "cancelled");
}

TEST_CASE("DTC list text")
{
    const Bytes req = {0x19, 0x02, 0xFF};
    const Bytes rsp = {0x59, 0x02, 0xFF, 0x01, 0x23, 0x00, 0x2F, 0xC1, 0x55, 0x10, 0x09};
    CHECK(UdsDescribe(req, rsp) == "2 DTCs\n  P0123-00  status 0x2F testFailed|testFailedThisCycle|pending|confirmed|testFailedSinceClear\n  U0155-10  status 0x09 testFailed|confirmed");
}

TEST_CASE("extended data and snapshot records: raw, and split by the DTC text file's ext / snap lines")
{
    const Bytes req = {0x19, 0x06, 0x01, 0x01, 0x00, 0xFF};
    // P0101 status 0x09, record 01 (counters), record 02 (two timestamps), record 03 (odometer, hours, 0.1 V)
    const Bytes rsp = {0x59, 0x06, 0x01, 0x01, 0x00, 0x09, 0x01, 0x03, 0x02, 0x02, 0x69, 0x0F, 0x5A, 0x00, 0x69, 0x0F, 0x6E,
                       0x40, 0x03, 0x01, 0xE2, 0x40, 0x04, 0xD2, 0x8A};
    CHECK(UdsDescribe(req, rsp) == "DTC P0101-00  status 0x09 testFailed|confirmed\n  records: 01 03 02 02 69 0F 5A 00 69 0F 6E 40 03 01 E2 40 04 D2 8A");
    CHECK(UdsDescribe(Bytes{0x19, 0x06, 0x01, 0x01, 0x00, 0x01}, Bytes{0x59, 0x06, 0x01, 0x01, 0x00, 0x09, 0x01, 0x03, 0x02})
          == "DTC P0101-00  status 0x09 testFailed|confirmed\n  record 0x01: 03 02");

    UdsDtcDefs defs;
    CHECK(ParseDtcDefs("# texts\n010100 MAF\next 01 occurrences:u8 aging:u8\next 02 first:time last:time\n"
                         "ext 03 odometer_km:u24 hours:u16 voltage_V:u8*0.1\next zz bad:u8\n"
                         "snap F40C rpm:u16*0.25\nsnap F40D speed_kmh:u8\nsnap F405 coolant_C:u8-40\n", defs) == 6);
    CHECK(defs.ext.at(0x02).size == 8);
    CHECK(defs.snap.at(0xF405).offset == -40.0);
    CHECK(UdsDtcRecordText(rsp, defs) == "DTC P0101-00  status 0x09 testFailed|confirmed\n  record 0x01: occurrences 3 aging 2"
                                            "\n  record 0x02: first 2025-11-08 14:56:00Z last 2025-11-08 16:22:24Z"
                                            "\n  record 0x03: odometer_km 123456 hours 1234 voltage_V 13.8");
    // An undefined record ends the split: its length is unknown.
    defs.ext.erase(0x02);
    CHECK(UdsDtcRecordText(rsp, defs) == "DTC P0101-00  status 0x09 testFailed|confirmed\n  record 0x01: occurrences 3 aging 2"
                                            "\n  record 0x02: 69 0F 5A 00 69 0F 6E 40 03 01 E2 40 04 D2 8A");

    // Snapshot: record 01 with three DIDs (rpm 3000, 79 km/h, 90 C), record 02 with one unknown DID.
    const Bytes snap = {0x59, 0x04, 0x01, 0x01, 0x00, 0x09, 0x01, 0x03, 0xF4, 0x0C, 0x2E, 0xE0, 0xF4, 0x0D, 0x4F, 0xF4, 0x05, 0x82,
                        0x02, 0x01, 0xAA, 0xBB, 0x01};
    CHECK(UdsDescribe(Bytes{0x19, 0x04, 0x01, 0x01, 0x00, 0x01}, Bytes{0x59, 0x04, 0x01, 0x01, 0x00, 0x09, 0x01, 0x01, 0xF4, 0x0D, 0x4F})
          == "DTC P0101-00  status 0x09 testFailed|confirmed\n  snapshot 0x01: 01 F4 0D 4F");
    CHECK(UdsDtcRecordText(snap, defs) == "DTC P0101-00  status 0x09 testFailed|confirmed"
                                             "\n  snapshot 0x01: rpm 3000 speed_kmh 79 coolant_C 90"
                                             "\n  snapshot 0x02: AA BB 01");
}

TEST_CASE("CAN FD: long single frame and 64-byte consecutive frames")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage& m)
    {
        if ((m.data[0] >> 4) == 0) // our long single frame (0x00, len, ...)
        {
            BusMessage message{};
            message.id = 0x7E8;
            message.flags = bus_flag::kFd;
            message.data[0] = 0x00;
            message.data[1] = 0x03;
            message.data[2] = 0x6E;
            message.data[3] = 0xF1;
            message.data[4] = 0x90;
            SetLength(message, 12);
            UdsClientRx(&e.client, message);
        }
    };
    UdsTarget target = kEngine;
    target.fd = true;
    target.tx_len = 64;
    Bytes req = {0x2E, 0xF1, 0x90};
    for (int i = 0; i < 37; ++i) req.push_back(static_cast<uint8_t>(i));
    const UdsResult result = UdsRequest(ecu.client, ecu.Send(), target, req, kQuick);
    CHECK(result.error.empty());
    CHECK(result.response == Bytes{0x6E, 0xF1, 0x90});
    REQUIRE(ecu.sent.size() == 1);        // 40 bytes fit one 64-byte FD single frame
    CHECK(ecu.sent[0].data[0] == 0x00);   // FD long single frame escape
    CHECK(ecu.sent[0].data[1] == 40);
    CHECK(HasFlag(ecu.sent[0], bus_flag::kFd));
}

TEST_CASE("extended addressing: an address byte leads every frame")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage& message)
    {
        CHECK(message.data[0] == 0xF1);          // our tx address extension
        e.Reply(0x7E8, {0x10, 0x03, 0x62, 0xF1, 0x90});
    };
    UdsTarget target = kEngine;
    target.tx_ae = 0xF1;
    target.rx_ae = 0x10;
    const Bytes req = {0x22, 0xF1, 0x90};
    const UdsResult result = UdsRequest(ecu.client, ecu.Send(), target, req, kQuick);
    REQUIRE(result.error.empty());
    CHECK(result.response == Bytes{0x62, 0xF1, 0x90});
    CHECK(ecu.sent[0].data[0] == 0xF1);
    CHECK(ecu.sent[0].data[1] == 0x03);    // single frame PCI after the address byte
    ecu.on_frame = [](Ecu& e, const BusMessage&) { e.Reply(0x7E8, {0x99, 0x03, 0x62, 0xF1, 0x90}); };
    CHECK(UdsRequest(ecu.client, ecu.Send(), target, req, kQuick).error.starts_with("no response"));
}

TEST_CASE("address extension keeps every byte: 7-byte single frame and a segmented request")
{
    Ecu ecu;
    std::vector<BusMessage> seen;
    ecu.on_frame = [&seen](Ecu& e, const BusMessage& message)
    {
        seen.push_back(message);
        if ((message.data[1] >> 4) == 1) // our first frame (after the address byte): clear to send
        {
            e.Reply(0x7E8, {0x10, 0x30, 0x00, 0x00});
        }
        else if ((message.data[1] >> 4) == 0 || (message.data[1] >> 4) == 2)
        {
            e.Reply(0x7E8, {0x10, 0x02, 0x6E, 0x00});
        }
    };
    UdsTarget t = kEngine;
    t.tx_ae = 0xF1;
    t.rx_ae = 0x10;
    // 6 bytes fit one frame with the address byte (AE + PCI + 6 = 8); the 7th byte must not be lost.
    const Bytes six = {0x2E, 0x01, 0x02, 0x03, 0x04, 0x05};
    CHECK(UdsRequest(ecu.client, ecu.Send(), t, six, kQuick).error.empty());
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].data[1] == 0x06);
    CHECK(seen[0].data[7] == 0x05); // last payload byte present
    seen.clear();
    // 7 bytes no longer fit: first frame (5 bytes) + one consecutive frame (2 bytes).
    const Bytes seven = {0x2E, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    CHECK(UdsRequest(ecu.client, ecu.Send(), t, seven, kQuick).error.empty());
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].data[1] == 0x10);
    CHECK(seen[0].data[2] == 0x07);
    CHECK(seen[0].data[7] == 0x04); // FF carries 5 bytes: 2E 01 02 03 04
    CHECK(seen[1].data[1] == 0x21);
    CHECK(seen[1].data[2] == 0x05);
    CHECK(seen[1].data[3] == 0x06); // nothing dropped
    // Functional: 7 bytes with an address byte do not fit a single frame -> refused, nothing sent.
    seen.clear();
    UdsTarget target = t;
    target.tx_id = 0x7DF;
    CHECK(UdsFunctional(ecu.client, ecu.Send(), target, seven, std::chrono::milliseconds(10)).empty());
    CHECK(seen.empty());
}

TEST_CASE("29-bit sweep ignores J1939 traffic and answers to other testers")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage& message)
    {
        if (message.id == 0x18DA10F2)
        {
            e.Reply(0x18FEF100, {0x02, 0x7E, 0x00}, true); // J1939 PGN FEF1, looks like a UDS answer
            e.Reply(0x18DAF110, {0x02, 0x7E, 0x00}, true); // answer to tester F1, not us
            e.Reply(0x18DAF210, {0x02, 0x7E, 0x00}, true); // the real one
        }
    };
    UdsSweep uds_sweep;
    uds_sweep.transport.extended = true;
    uds_sweep.candidates = {0x10};
    uds_sweep.wait = std::chrono::milliseconds(20);
    const auto found = RunUdsSweep(ecu.client, ecu.Send(), uds_sweep);
    REQUIRE(found.size() == 1);
    CHECK(found[0].rx_id == 0x18DAF210);
    CHECK(found[0].tx_id == 0x18DA10F2);
}

TEST_CASE("sweep: 11-bit range finds nodes, stop ends it, 29-bit is exact")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage& m)
    {
        if (m.id == 0x700) e.Reply(0x708, {0x02, 0x7E, 0x00}); // exact: rx = tx + 8
        if (m.id == 0x701) e.Reply(0x790, {0x02, 0x7E, 0x00}); // odd id: guessed pairing
    };
    UdsSweep uds_sweep;
    uds_sweep.transport.iface = 0;
    uds_sweep.first = 0x700;
    uds_sweep.last = 0x702;
    uds_sweep.wait = std::chrono::milliseconds(20);
    const auto found = RunUdsSweep(ecu.client, ecu.Send(), uds_sweep);
    REQUIRE(found.size() == 2);
    CHECK(found[0].rx_id == 0x708);
    CHECK(found[0].tx_id == 0x700);
    CHECK(!found[0].guessed);
    CHECK(found[1].rx_id == 0x790);
    CHECK(found[1].guessed);

    ecu.on_frame = [](Ecu& e, const BusMessage& message)
    {
        // Only a proper single frame (PCI 02, then 3E 00) is answered.
        if (message.id == 0x18DA10F2 && message.data[0] == 0x02 && message.data[1] == 0x3E) e.Reply(0x18DAF210, {0x02, 0x7E, 0x00}, true);
    };
    UdsSweep sw29;
    sw29.transport.extended = true;
    sw29.candidates = {0x10, 0x11};
    sw29.wait = std::chrono::milliseconds(20);
    const auto f29 = RunUdsSweep(ecu.client, ecu.Send(), sw29);
    REQUIRE(f29.size() == 1);
    CHECK(f29[0].tx_id == 0x18DA10F2);
    CHECK(f29[0].rx_id == 0x18DAF210);
    CHECK(!f29[0].guessed);

    std::atomic<bool> stop{true};
    CHECK(RunUdsSweep(ecu.client, ecu.Send(), uds_sweep, {}, &stop).empty());
}

TEST_CASE("service scan: not-supported vs supported, reads only")
{
    Ecu ecu;
    std::vector<uint8_t> sent;
    ecu.on_frame = [&sent](Ecu& e, const BusMessage& message)
    {
        const uint8_t sid = message.data[1];
        sent.push_back(sid);
        if (sid == 0x22) e.Reply(0x7E8, {0x03, 0x62, 0x00, 0x00});
        else if (sid == 0x19) e.Reply(0x7E8, {0x03, 0x7F, 0x19, 0x12});
        else e.Reply(0x7E8, {0x03, 0x7F, sid, 0x11});
    };
    const auto probes = UdsServiceScan(ecu.client, ecu.Send(), kEngine, kQuick);
    const auto probe_for = [&](uint8_t service_id) { return *std::ranges::find(probes, service_id, &UdsServiceProbe::sid); };
    CHECK(probe_for(0x22).Supported());
    CHECK(probe_for(0x19).Supported());
    CHECK(!probe_for(0x23).Supported());
    CHECK(probe_for(0x23).answered);
    // Nothing that writes, resets or runs anything is sent.
    CHECK(sent == std::vector<uint8_t>{0x19, 0x22, 0x23, 0x24, 0x3E});
}

TEST_CASE("DID scan collects positive answers, skips out-of-range")
{
    Ecu ecu;
    ecu.on_frame = [](Ecu& e, const BusMessage& message)
    {
        const uint16_t did = static_cast<uint16_t>(message.data[2] << 8 | message.data[3]);
        if (did == 0xF190) e.Reply(0x7E8, {0x06, 0x62, 0xF1, 0x90, 'A', 'B', 'C'});
        else e.Reply(0x7E8, {0x03, 0x7F, 0x22, 0x31});
    };
    const auto dids = UdsDidScan(ecu.client, ecu.Send(), kEngine, 0xF18F, 0xF191, kQuick);
    REQUIRE(dids.size() == 1);
    CHECK(dids[0].did == 0xF190);
    CHECK(dids[0].data == Bytes{'A', 'B', 'C'});
}

TEST_CASE("DID and service names in descriptions")
{
    CHECK(UdsDidName(0xF190) == "VIN");
    CHECK(UdsDescribeRequest(Bytes{0x22, 0xF1, 0x90}) == "ReadDataByIdentifier F190 VIN");
    CHECK(UdsDescribeRequest(Bytes{0x10, 0x83}) == "DiagnosticSessionControl 0x03 extendedDiagnosticSession (suppress positive response)");
    CHECK(UdsDescribeRequest(Bytes{0x11, 0x01}) == "EcuReset 0x01 hardReset");
    CHECK(UdsDescribeRequest(Bytes{0x19, 0x02, 0xFF}) == "ReadDTCInformation 0x02 reportDTCByStatusMask, status mask 0xFF");
    CHECK(UdsDescribeRequest(Bytes{0x19, 0x04, 0xF0, 0x00, 0x16, 0xFF}) == "ReadDTCInformation 0x04 reportDTCSnapshotRecordByDTCNumber, DTC F00016 record 0xFF (all)");
    CHECK(UdsDescribeRequest(Bytes{0x14, 0xFF, 0xFF, 0xFF}) == "ClearDiagnosticInformation group FFFFFF (all DTCs)");
    CHECK(UdsDescribeRequest(Bytes{0x27, 0x03}) == "SecurityAccess 0x03 requestSeed level 2");
    CHECK(UdsDescribeRequest(Bytes{0x27, 0x02, 0xAB, 0xCD}) == "SecurityAccess 0x02 sendKey level 1, key AB CD");
    CHECK(UdsDescribeRequest(Bytes{0x31, 0x01, 0xFF, 0x00, 0x05}) == "RoutineControl 0x01 startRoutine, routine FF00, options 05");
    CHECK(UdsDescribeRequest(Bytes{0x23, 0x24, 0x10, 0x00, 0x00, 0x00, 0x00, 0x04}) == "ReadMemoryByAddress address 0x10000000 size 0x4");
    CHECK(UdsDescribeRequest(Bytes{0x2F, 0x01, 0x02, 0x03, 0x7F}) == "InputOutputControlByIdentifier 0102 0x03 shortTermAdjustment, state 7F");
    CHECK(UdsDescribe(Bytes{0x22, 0xF1, 0x90}, Bytes{0x62, 0xF1, 0x90, 'X'}).starts_with("DID F190 VIN = 58"));
    CHECK(UdsDescribe({}, Bytes{0x59, 0x01, 0xFF, 0x01, 0x00, 0x05}) == "DTC count 5");
}

TEST_CASE("learning: 11-bit pairs, functional guesses refined, 29-bit from the answer")
{
    UdsLearner uds_learner;
    // Request on 0x7E0, answer on 0x7E8 within the window: an exact pair.
    CHECK(!UdsLearn(uds_learner, Frame(0x7E0, {0x02, 0x10, 0x03}, false, 0, 1'000)));
    CHECK(UdsLearn(uds_learner, Frame(0x7E8, {0x06, 0x50, 0x03, 0x00, 0x32, 0x01, 0xF4}, false, 0, 2'000)));
    REQUIRE(uds_learner.ecus.size() == 1);
    CHECK(uds_learner.ecus[0].tx_id == 0x7E0);
    CHECK(uds_learner.ecus[0].rx_id == 0x7E8);
    CHECK(!uds_learner.ecus[0].guessed);
    // The same answer again teaches nothing new.
    CHECK(!UdsLearn(uds_learner, Frame(0x7E8, {0x02, 0x7E, 0x00}, false, 0, 3'000)));

    // Functional request: the answer's request id is guessed, later replaced by the real one.
    UdsLearn(uds_learner, Frame(0x7DF, {0x02, 0x3E, 0x00}, false, 0, 10'000));
    CHECK(UdsLearn(uds_learner, Frame(0x7EA, {0x02, 0x7E, 0x00}, false, 0, 11'000)));
    CHECK(uds_learner.ecus[1].tx_id == 0x7E2);
    CHECK(uds_learner.ecus[1].guessed);
    UdsLearn(uds_learner, Frame(0x7E2, {0x03, 0x22, 0xF1, 0x90}, false, 0, 20'000));
    CHECK(UdsLearn(uds_learner, Frame(0x7EA, {0x10, 0x14, 0x62, 0xF1, 0x90, 1, 2, 3}, false, 0, 21'000)));
    CHECK(uds_learner.ecus[1].tx_id == 0x7E2);
    CHECK(!uds_learner.ecus[1].guessed);

    // Two requests outstanding: the answer on request + 8 belongs to that one, which is consumed.
    UdsLearn(uds_learner, Frame(0x7E0, {0x02, 0x10, 0x03}, false, 0, 25'000));
    UdsLearn(uds_learner, Frame(0x7E3, {0x02, 0x10, 0x03}, false, 0, 25'500));
    CHECK(!UdsLearn(uds_learner, Frame(0x7E8, {0x02, 0x50, 0x03}, false, 0, 26'000))); // known already
    CHECK(UdsLearn(uds_learner, Frame(0x7EB, {0x02, 0x50, 0x03}, false, 0, 26'500)));
    CHECK(uds_learner.ecus.back().tx_id == 0x7E3);
    CHECK(!UdsLearn(uds_learner, Frame(0x7EC, {0x02, 0x50, 0x03}, false, 0, 27'000))); // nothing left to answer

    // An answer long after its request (or with no request) pairs with nothing.
    UdsLearn(uds_learner, Frame(0x700, {0x02, 0x10, 0x01}, false, 0, 30'000));
    CHECK(!UdsLearn(uds_learner, Frame(0x708, {0x02, 0x50, 0x01}, false, 0, 30'000 + 3'000'000'000LL)));

    // Another interface is another ECU, even on the same ids.
    UdsLearn(uds_learner, Frame(0x7E0, {0x02, 0x10, 0x03}, false, 1, 40'000));
    CHECK(UdsLearn(uds_learner, Frame(0x7E8, {0x02, 0x50, 0x03}, false, 1, 41'000)));
    CHECK(uds_learner.ecus.size() == 4);

    // 29-bit normal fixed addressing: the answer names both ends. Requests alone do not count.
    CHECK(!UdsLearn(uds_learner, Frame(0x18DA10F1, {0x02, 0x3E, 0x00}, true)));
    CHECK(UdsLearn(uds_learner, Frame(0x18DAF110, {0x02, 0x7E, 0x00}, true)));
    CHECK(uds_learner.ecus.back().tx_id == 0x18DA10F1);
    CHECK(uds_learner.ecus.back().extended);

    // Not UDS: plain data, J1939, error frames.
    CHECK(!UdsLearn(uds_learner, Frame(0x123, {0x08, 0x01, 0x02, 0x03})));
    CHECK(!UdsLearn(uds_learner, Frame(0x18FEF100, {0x02, 0x7E, 0x00}, true)));
    BusMessage err = Frame(0x7E8, {0x02, 0x7E, 0x00});
    err.errors = bus_error::kBit;
    CHECK(!UdsLearn(uds_learner, err));
}
