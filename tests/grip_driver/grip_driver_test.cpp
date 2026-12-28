// drivers/grip: GrIP wire codec and the GrIP-CANIL driver against a pseudo terminal
// standing in for the CANIL. CRC vector: CRC-8/SAE-J1850 check value from the reveng
// CRC catalogue; packet layouts from the firmware structs of the Qt GrIPHandler.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <optional>
#include <poll.h>
#ifdef __APPLE__
#include <util.h> // openpty
#else
#include <pty.h>
#endif
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "app.h"
#include "drivers/grip.h"

namespace
{

using namespace std::chrono_literals;

std::span<const uint8_t> Bytes(std::string_view text)
{
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

std::vector<uint8_t> Sys(uint8_t cmd, std::vector<uint8_t> fields, uint8_t data = 0)
{
    std::vector<uint8_t> packet = {1, cmd, static_cast<uint8_t>(fields.size()), data};
    packet.insert(packet.end(), fields.begin(), fields.end());
    return packet;
}

void Le32(std::vector<uint8_t>& bytes, uint32_t x)
{
    for (int i = 0; i < 4; ++i)
    {
        bytes.push_back(static_cast<uint8_t>(x >> (8 * i)));
    }
}

uint32_t Get32(const GripPacket& grip_packet, std::size_t offset)
{
    return static_cast<uint32_t>(grip_packet.data[offset]) | static_cast<uint32_t>(grip_packet.data[offset + 1]) << 8 |
           static_cast<uint32_t>(grip_packet.data[offset + 2]) << 16 | static_cast<uint32_t>(grip_packet.data[offset + 3]) << 24;
}

// Fake CANIL: 1 classic CAN + 1 LIN channel, answers info, capability and send requests.
struct FakeDevice
{
    int master = -1;
    std::string slave;
    std::mutex mutex;
    std::vector<GripPacket> received;   // every system command from the host
    std::atomic<bool> stop{false};
    std::thread thread;
};

void FakeWrite(FakeDevice& fake_device, uint8_t msg_type, std::span<const uint8_t> payload)
{
    std::string wire;
    REQUIRE(GripEncode(wire, msg_type, grip::kRetOk, payload));
    std::lock_guard lock(fake_device.mutex);
    REQUIRE(write(fake_device.master, wire.data(), wire.size()) == static_cast<ssize_t>(wire.size()));
}

void FakeRun(FakeDevice& fake_device)
{
    GripParser parser;
    while (!fake_device.stop)
    {
        pollfd pfd{.fd = fake_device.master, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, 20) <= 0 || !(pfd.revents & POLLIN))
        {
            continue;
        }
        uint8_t buf[512];
        const ssize_t bytes_read = read(fake_device.master, buf, sizeof(buf));
        if (bytes_read <= 0)
        {
            continue;
        }
        GripParse(parser, std::span(buf, static_cast<std::size_t>(bytes_read)));
        for (const auto& pkt : parser.packets)
        {
            if (pkt.msg_type != grip::kMsgSystemCmd)
            {
                continue;
            }
            {
                std::lock_guard lock(fake_device.mutex);
                fake_device.received.push_back(pkt);
            }
            const uint8_t cmd = pkt.data[1];
            if (cmd == 0) // SYSTEM_REPORT_INFO
            {
                auto reply = Sys(0, {1, 2, 0, /*CAN*/ 1, /*CANFD*/ 0, /*LIN*/ 1, 0, 0, /*tables*/ 4, /*cyclic*/ 8});
                for (char character : std::string_view("2026-01-01"))
                {
                    reply.push_back(static_cast<uint8_t>(character));
                }
                reply.push_back(0);
                FakeWrite(fake_device, grip::kMsgSystemCmd, reply);
            }
            else if (cmd == 34) // SYSTEM_GET_CHANNEL_CAPABILITIES -> DATA_CHANNEL_CAPABILITIES
            {
                const uint8_t bus = pkt.data[4];
                const uint32_t caps = bus == 0 ? (grip_cap::kCanBaud500k | grip_cap::kCanBaud1m | grip_cap::kCanListenOnly |
                                                  grip_cap::kCanAbom | grip_cap::kCanFd)
                                               : grip_cap::kLinModeMaster;
                std::vector<uint8_t> fields = {bus, pkt.data[5]};
                Le32(fields, caps);
                FakeWrite(fake_device, grip::kMsgData, Sys(251, fields));
            }
            else if (cmd == 30) // SYSTEM_SEND_CAN_FRAME -> TX echo 209 with the hash from Time
            {
                std::vector<uint8_t> fields;
                Le32(fields, Get32(pkt, 12));
                FakeWrite(fake_device, grip::kMsgData, Sys(209, fields));
            }
        }
        parser.packets.clear();
        parser.acks.clear();
    }
}

void FakeStart(FakeDevice& fake_device)
{
    int slave = -1;
    char name[256] = {};
    REQUIRE(openpty(&fake_device.master, &slave, name, nullptr, nullptr) == 0);
    close(slave); // the driver opens it by name
    fake_device.slave = name;
    fake_device.thread = std::thread(FakeRun, std::ref(fake_device));
}

void FakeStop(FakeDevice& fake_device)
{
    fake_device.stop = true;
    fake_device.thread.join();
    close(fake_device.master);
}

// Last system command `cmd` the fake device received.
std::optional<GripPacket> FindCmd(FakeDevice& fake_device, uint8_t cmd)
{
    std::lock_guard lock(fake_device.mutex);
    for (auto it = fake_device.received.rbegin(); it != fake_device.received.rend(); ++it)
    {
        if (it->data[1] == cmd)
        {
            return *it;
        }
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("crc8 is CRC-8/SAE-J1850")
{
    CHECK(grip::Crc8(Bytes("123456789")) == 0x4B);
    CHECK(grip::Crc8({}) == 0x00);
}

TEST_CASE("encode produces SOH, hex header, SOT, hex payload, EOT")
{
    std::string wire;
    const uint8_t payload[] = {0x01, 0x00, 0x00, 0x00};
    REQUIRE(GripEncode(wire, grip::kMsgSystemCmd, grip::kRetOk, payload));
    const uint8_t crc_data = grip::Crc8(payload);
    const uint8_t hdr[] = {4, 0, 0, 0, 4, 0};
    const uint8_t crc_hdr = grip::Crc8(hdr);
    const std::string expect = std::format("\x01" "040000000400{:02X}{:02X}\x02" "01000000\x03", crc_hdr, crc_data);
    CHECK(wire == expect);

    std::string big;
    const std::vector<uint8_t> too_long(257);
    CHECK_FALSE(GripEncode(big, grip::kMsgData, grip::kRetOk, too_long));
    CHECK(big.empty());
}

TEST_CASE("parse: round trip, acks, noise and corruption")
{
    const uint8_t payload[] = {1, 254, 3, 0, 0xAA, 0xBB, 0xCC};

    SUBCASE("data packet with noise in front is decoded and acknowledged")
    {
        std::string wire = "xx\x03";
        REQUIRE(GripEncode(wire, grip::kMsgData, grip::kRetOk, payload));
        GripParser grip_parser;
        // byte by byte: the state machine must not depend on read boundaries
        for (uint8_t byte : Bytes(wire))
        {
            GripParse(grip_parser, std::span(&byte, 1));
        }
        REQUIRE(grip_parser.packets.size() == 1);
        CHECK(grip_parser.packets[0].msg_type == grip::kMsgData);
        CHECK(grip_parser.packets[0].length == sizeof(payload));
        CHECK(std::equal(std::begin(payload), std::end(payload), grip_parser.packets[0].data.begin()));
        CHECK(grip_parser.acks == std::vector<uint8_t>{grip::kRetOk});
    }
    SUBCASE("no ack for MSG_DATA_NO_RESPONSE, responses are dropped")
    {
        std::string wire;
        REQUIRE(GripEncode(wire, grip::kMsgDataNoResponse, grip::kRetOk, payload));
        REQUIRE(GripEncode(wire, grip::kMsgResponse, grip::kRetOk, {}));
        GripParser grip_parser;
        GripParse(grip_parser, Bytes(wire));
        CHECK(grip_parser.packets.size() == 1);
        CHECK(grip_parser.acks.empty());
    }
    SUBCASE("header-only packet")
    {
        std::string wire;
        REQUIRE(GripEncode(wire, grip::kMsgSystemCmd, grip::kRetOk, {}));
        GripParser grip_parser;
        GripParse(grip_parser, Bytes(wire));
        REQUIRE(grip_parser.packets.size() == 1);
        CHECK(grip_parser.packets[0].length == 0);
    }
    SUBCASE("payload CRC mismatch drops the packet, next packet still decodes")
    {
        std::string wire;
        REQUIRE(GripEncode(wire, grip::kMsgData, grip::kRetOk, payload));
        wire[wire.size() - 2] = wire[wire.size() - 2] == '0' ? '1' : '0';
        REQUIRE(GripEncode(wire, grip::kMsgData, grip::kRetOk, payload));
        GripParser grip_parser;
        GripParse(grip_parser, Bytes(wire));
        CHECK(grip_parser.crc_errors == 1);
        CHECK(grip_parser.packets.size() == 1);
    }
    SUBCASE("header CRC mismatch")
    {
        std::string wire;
        REQUIRE(GripEncode(wire, grip::kMsgData, grip::kRetOk, payload));
        wire[1] = '5';   // version 0x54
        GripParser grip_parser;
        GripParse(grip_parser, Bytes(wire));
        CHECK(grip_parser.packets.empty());
        wire.clear();
        REQUIRE(GripEncode(wire, grip::kMsgData, grip::kRetOk, payload));
        wire[4] = wire[4] == '0' ? '1' : '0';   // protocol byte, CRC no longer matches
        GripParse(grip_parser, Bytes(wire));
        CHECK(grip_parser.packets.empty());
        CHECK(grip_parser.crc_errors == 1);
    }
    SUBCASE("non-hex payload is answered with RET_WRONG_PARAM")
    {
        std::string wire;
        REQUIRE(GripEncode(wire, grip::kMsgData, grip::kRetOk, payload));
        wire[wire.find('\x02') + 1] = 'G';
        GripParser grip_parser;
        GripParse(grip_parser, Bytes(wire));
        CHECK(grip_parser.packets.empty());
        CHECK(grip_parser.acks == std::vector<uint8_t>{grip::kRetWrongParam});
    }
}

TEST_CASE("caps map to setup capabilities and bitrates")
{
    IfaceInfo info;
    GripApplyCaps(info, false, false, grip_cap::kCanBaud500k | grip_cap::kCanListenOnly);
    CHECK(info.capabilities == iface_cap::kListenOnly);
    REQUIRE(info.bitrates.size() == 1);
    CHECK(info.bitrates[0].bitrate == 500000);

    GripApplyCaps(info, false, true, 0);   // unknown caps: every rate incl. 800k, FD from the channel type
    CHECK(info.capabilities == (iface_cap::kAutoRestart | iface_cap::kListenOnly | iface_cap::kCanfd));
    CHECK(info.bitrates.size() == 9 * 2);

    GripApplyCaps(info, true, false, grip_cap::kLinModeMaster | grip_cap::kLinModeSlave);
    CHECK(info.capabilities == (iface_cap::kLinMaster | iface_cap::kLinSlave));
    CHECK(info.bitrates.empty());
}

TEST_CASE("GrIP-CANIL driver against a fake device")
{
    FakeDevice fake;
    FakeStart(fake);
    App app;
    GripAttach(app.tasks, app.ifaces);
    grip_port = fake.slave;

    SUBCASE("device info and capabilities")
    {
        auto dev = GripDeviceOpen(fake.slave);
        REQUIRE(dev);
        {
            std::lock_guard lock(dev->mutex);
            CHECK(dev->info_received);
            CHECK(dev->info.version == "1.2-<2026-01-01>");
            CHECK(dev->info.can == 1);
            CHECK(dev->info.lin == 1);
            CHECK(dev->info.lin_tables == 4);
        }
        CHECK(GripRequestCaps(*dev, 1, 0, 500ms) == grip_cap::kLinModeMaster);
    }

    SUBCASE("CAN channel: config, RX, TX echo, GPIO via tasks")
    {
        Iface iface;
        iface.ops = &kGripDriver;
        iface.index = 3;
        iface.info.name = "CANIL-CAN0";
        IfaceConfig cfg{.bitrate = 500000, .fd_bitrate = 2000000, .listen_only = true, .auto_restart = true};
        REQUIRE(kGripDriver.open(iface, cfg));
        std::this_thread::sleep_for(100ms); // let the fake device read the last commands
        auto dev = GripOpenDevice();
        REQUIRE(dev);

        // Device has FD caps -> SYSTEM_SEND_CANFD_CFG: Channel, Arb, Data, EchoTx, ABOM, Listen
        const auto fdcfg = FindCmd(fake, 35);
        REQUIRE(fdcfg);
        CHECK(fdcfg->data[2] == 12);
        CHECK(fdcfg->data[4] == 0);
        CHECK(Get32(*fdcfg, 5) == 500000);
        CHECK(Get32(*fdcfg, 9) == 2000000);
        CHECK(fdcfg->data[13] == 1);
        CHECK(fdcfg->data[14] == 1);
        CHECK(fdcfg->data[15] == 1);
        const auto start = FindCmd(fake, 22);   // SYSTEM_START_CAN {ch0, ch1}
        REQUIRE(start);
        CHECK(start->data[4] == 1);

        // RX: DATA_REPORT_CAN_MSG, extended FD frame with BRS and 12 data bytes
        std::vector<uint8_t> fields = {0};
        Le32(fields, 0x18DAF110);
        fields.insert(fields.end(), {12, 0x01 | 0x02 | 0x08, 0});
        Le32(fields, 0);
        for (uint8_t b = 0; b < 64; ++b)
        {
            fields.push_back(b < 12 ? static_cast<uint8_t>(0xA0 + b) : 0);
        }
        FakeWrite(fake, grip::kMsgData, Sys(254, fields));

        BusMessage out[8];
        int count = 0;
        for (int i = 0; i < 20 && count == 0; ++i)
        {
            count = kGripDriver.read(iface, out, 8, 50);
        }
        REQUIRE(count == 1);
        CHECK(out[0].id == 0x18DAF110);
        CHECK(out[0].flags == (bus_flag::kExtended | bus_flag::kFd | bus_flag::kBrs));
        CHECK(out[0].len == 12);
        CHECK(out[0].dlc == 9);
        CHECK(out[0].data[11] == 0xAB);
        CHECK(out[0].iface == 3);
        CHECK(out[0].errors == 0);

        // Error flags: ACK + bit dominant
        fields[7] = 0x04 | 0x10; // ErrFlags
        FakeWrite(fake, grip::kMsgData, Sys(254, fields));
        count = 0;
        for (int i = 0; i < 20 && count == 0; ++i)
        {
            count = kGripDriver.read(iface, out, 8, 50);
        }
        REQUIRE(count == 1);
        CHECK(out[0].errors == (bus_error::kAck | bus_error::kBit));

        // TX: the frame comes back through the echo report
        BusMessage tx{.id = 0x123, .type = BusType::kCan};
        SetLength(tx, 2);
        tx.data[0] = 0x11;
        tx.data[1] = 0x22;
        REQUIRE(kGripDriver.send(iface, tx));
        count = 0;
        for (int i = 0; i < 20 && count == 0; ++i)
        {
            count = kGripDriver.read(iface, out, 8, 50);
        }
        REQUIRE(count == 1);
        CHECK(out[0].id == 0x123);
        CHECK(HasFlag(out[0], bus_flag::kTx));
        CHECK(out[0].data[1] == 0x22);
        const auto sent = FindCmd(fake, 30);
        REQUIRE(sent);
        CHECK(sent->data[2] == 1 + 4 + 1 + 1 + 1 + 4 + 2);
        CHECK(Get32(*sent, 5) == 0x123);
        CHECK(sent->data[9] == 2);

        IfaceStats st;
        kGripDriver.stats(iface, st);
        CHECK(st.rx_frames == 2);
        CHECK(st.tx_frames == 1);

        // GPIO report reaches dev->gpio through the task queue
        std::vector<uint8_t> gpio_fields = {0x05, 0x80};
        for (uint16_t mv = 100; mv < 900; mv += 100)
        {
            gpio_fields.push_back(static_cast<uint8_t>(mv));
            gpio_fields.push_back(static_cast<uint8_t>(mv >> 8));
        }
        FakeWrite(fake, grip::kMsgData, Sys(252, gpio_fields));
        for (int i = 0; i < 50 && dev->gpio.reports == 0; ++i)
        {
            std::this_thread::sleep_for(10ms);
            TasksDrain(app.tasks, app);
        }
        CHECK(dev->gpio.reports == 1);
        CHECK(dev->gpio.pins == 0x8005);
        CHECK(dev->gpio.mv[7] == 800);

        GripGpioOutput(*dev, 0x00F0);
        std::this_thread::sleep_for(100ms);
        const auto gout = FindCmd(fake, 33);
        REQUIRE(gout);
        CHECK(gout->data[4] == 0xF0);

        kGripDriver.close(iface);
        iface.impl.reset();
        dev.reset();
        CHECK_FALSE(GripOpenDevice()); // last channel closed -> port closed
    }

    SUBCASE("unknown channel does not open")
    {
        Iface iface;
        iface.ops = &kGripDriver;
        iface.info.name = "CANIL-CAN5";
        CHECK_FALSE(kGripDriver.open(iface, IfaceConfig{}));
    }

    grip_port.clear();
    FakeStop(fake);
}
