// ui/tx_generator: the cyclic sender jthread (deadline scheduling, disable on send failure,
// clean stop) against a fake driver, and real frames on vcan0 read by a second socket.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <array>
#include <cstdio>
#include <atomic>
#include <chrono>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include <thread>

#include <imgui.h>
#include <imgui_internal.h> // FocusWindow, the child windows by name
#include <pugixml.hpp>

#include "app.h"
#include "db/dbc/dbc_parser.h"
#include "drivers/driver.h"
#include "ui_test.h"
#include "ui/tx_generator.h"

#ifdef __linux__
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#endif
#include <unistd.h>

extern const DriverOps kSocketcanDriver;

namespace
{

void Enable(TxGenerator& gen, std::size_t row)
{
    std::scoped_lock lock(gen.mutex);
    gen.rows[row].enabled = true;
    gen.rows[row].next_due = {};
    gen.changed = true;
    gen.wake.notify_one();
}

// One headless frame; focus = a window name (or a child's "/##name_" part) to focus first.
void UiFrame(App& app, const WorkspaceTab& tab, TxGenerator& gen, std::string_view focus = {})
{
    ImGui::NewFrame();
    if (!focus.empty())
    {
        for (ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
        {
            if (std::string_view(window->Name).find(focus) != std::string_view::npos)
            {
                ImGui::FocusWindow(window);
            }
        }
    }
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize({1400, 800});
    DrawTxGenerator(app, tab, gen);
    ImGui::EndFrame();
}

void Type(App& app, const WorkspaceTab& tab, TxGenerator& gen, ImWchar character)
{
    ImGui::GetIO().AddInputCharacter(character);
    UiFrame(app, tab, gen);
}

void Press(App& app, const WorkspaceTab& tab, TxGenerator& gen, ImGuiKey key)
{
    ImGui::GetIO().AddKeyEvent(key, true);
    UiFrame(app, tab, gen);
    ImGui::GetIO().AddKeyEvent(key, false);
    UiFrame(app, tab, gen);
}

} // namespace

TEST_CASE("cyclic sender keeps the interval, disables rows whose send fails, stops cleanly")
{
    std::deque<Iface> ifaces;
    Iface& i = ifaces.emplace_back();
    i.ops = &kFakeDriver;
    i.info.name = "fake0";
    Setup setup;
    setup.networks.push_back({.interfaces = {{.driver = "Fake", .name = "fake0"}}});
    REQUIRE(IfacesStart(ifaces, setup, {}, nullptr) == 1);

    {
        TxGenerator gen;
        gen.rows.push_back({.msg = BusMessage{.id = 0x100, .iface = 0}, .interval_ms = 10});
        gen.rows.push_back({.msg = BusMessage{.id = 0x101, .iface = 7}, .interval_ms = 10}); // no such interface
        TxGeneratorStart(gen, ifaces);
        const auto start = std::chrono::steady_clock::now();
        Enable(gen, 0);
        Enable(gen, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const int sent = fake_sent.load();
        // Against the time that really passed: a loaded CI (GitHub's macOS runner) oversleeps by
        // 100 ms and more while the real-time sender keeps its interval.
        const auto due = static_cast<int>((std::chrono::steady_clock::now() - start) / std::chrono::milliseconds(10));
        CHECK(sent >= due / 2);     // a stalled sender, not a slow CI (Windows made 19 of 30)
        CHECK(sent <= due + 2);     // the first frame goes out at once; no bursts
        {
            std::scoped_lock lock(gen.mutex);
            CHECK(gen.rows[0].enabled);
            CHECK_FALSE(gen.rows[1].enabled);
        }
        TxGeneratorStopAll(gen);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const int after_stop = fake_sent.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(fake_sent.load() == after_stop);
        // Destructor: request_stop wakes the condition wait, join returns.
        const auto destroy_start = std::chrono::steady_clock::now();
        gen.sender = {};
        CHECK(std::chrono::steady_clock::now() - destroy_start < std::chrono::milliseconds(100));
    }
    IfacesStop(ifaces);
}

TEST_CASE("workspace <frame> round trip, Qt files without driver attribute")
{
    std::deque<Iface> ifaces;
    ifaces.emplace_back().info.name = "other";
    Iface& i = ifaces.emplace_back();
    i.ops = &kFakeDriver;
    i.info.name = "fake0";

    TxGenerator gen;
    BusMessage message{.id = 0x18FF1234, .flags = bus_flag::kExtended | bus_flag::kFd | bus_flag::kBrs, .iface = 1};
    SetLength(message, 12);
    message.data[0] = 0xAB;
    message.data[11] = 0x01;
    gen.rows.push_back({.msg = message, .name = "Engine", .interval_ms = 250, .enabled = true});
    gen.rows.push_back({.msg = message, .name = "Resp", .trigger = TxTrigger::kOnReceive, .rx_id = 0x7E0, .rx_iface = 1, .delay_ms = 15});
    gen.rows.push_back({.msg = message, .name = "Btn", .trigger = TxTrigger::kManual});
    pugi::xml_document doc;
    TxGeneratorSaveXml(gen, ifaces, doc.append_child("tx"));
    const pugi::xml_node element = doc.child("tx").child("frame");
    CHECK(std::string_view(element.attribute("id").as_string()) == "0x18FF1234");
    CHECK(std::string_view(element.attribute("data").as_string()) == "AB 00 00 00 00 00 00 00 00 00 00 01");

    CHECK(element.attribute("trigger").empty()); // Cyclic rows stay as before

    TxGenerator back;
    TxGeneratorLoadXml(back, ifaces, doc.child("tx"));
    REQUIRE(back.rows.size() == 3);
    CHECK(back.rows[1].trigger == TxTrigger::kOnReceive);
    CHECK(back.rows[1].rx_id == 0x7E0);
    CHECK_FALSE(back.rows[1].rx_extended);
    CHECK(back.rows[1].rx_iface == 1);
    CHECK(back.rows[1].delay_ms == 15);
    CHECK(back.rows[2].trigger == TxTrigger::kManual);
    const TxCyclic& tx_cyclic = back.rows[0];
    CHECK(tx_cyclic.trigger == TxTrigger::kCyclic);
    CHECK(tx_cyclic.name == "Engine");
    CHECK(tx_cyclic.interval_ms == 250);
    CHECK_FALSE(tx_cyclic.enabled);
    CHECK(tx_cyclic.msg.id == 0x18FF1234);
    CHECK(tx_cyclic.msg.flags == message.flags);
    CHECK(tx_cyclic.msg.len == 12);
    CHECK(tx_cyclic.msg.iface == 1);
    CHECK(tx_cyclic.msg.data == message.data);

    // Qt-written frame: no driver attribute, unknown interface stays unresolved.
    pugi::xml_document qt_document;
    qt_document.load_string(R"(<w><frame id="0x123" name="A" dlc="2" extended="0" fd="0" brs="0" interval="50" interface="fake0" data="01 02"/>)"
                   R"(<frame id="0x124" dlc="1" interface="gone" data="FF"/></w>)");
    TxGeneratorLoadXml(back, ifaces, qt_document.child("w"));
    REQUIRE(back.rows.size() == 2);
    CHECK(back.rows[0].msg.iface == 1);
    CHECK(back.rows[0].msg.data[1] == 0x02);
    CHECK(back.rows[1].msg.iface == UINT16_MAX);
}

// Expected bytes from cantools 0.x (Message.encode, one signal per frame, the others raw 0),
// never from Kraken itself.
TEST_CASE("physical signal values encode like cantools, clamped to the DBC range")
{
    CanDb db;
    REQUIRE(DbcParseFile(DEMO_DBC, db));
    const CanDbMessage* engine = CanDbFindMessage(std::as_const(db), 256);
    REQUIRE(engine != nullptr);
    const auto encode = [&](std::string_view name, double value)
    {
        BusMessage message{.id = 256};
        SetLength(message, 8);
        TxSignalSet(*CanDbFindSignal(*engine, name), message, value);
        return std::vector<uint8_t>(message.data.begin(), message.data.begin() + 8);
    };
    using B = std::vector<uint8_t>;
    CHECK(encode("EngineSpeed", 1234) == B{0x00, 0x09, 0xA4, 0, 0, 0, 0, 0});
    CHECK(encode("EngineTemp", 90) == B{0x00, 0x00, 0x01, 0x04, 0, 0, 0, 0});
    CHECK(encode("OilPressure", 4.5) == B{0x00, 0x00, 0x00, 0x00, 0x5A, 0, 0, 0});
    CHECK(encode("EngineSpeed", 8000) == B{0x00, 0x3E, 0x80, 0, 0, 0, 0, 0});
    CHECK(encode("EngineSpeed", 9000) == encode("EngineSpeed", 8000)); // [0|8000]
    CHECK(encode("EngineTemp", -100) == encode("EngineTemp", -40));   // [-40|215] -> raw 0
}

// Motorola signals that don't start at a byte's LSB (demo.dbc TransmissionData / AmbientData).
// Expected bytes from cantools (Message.encode, one signal per frame, the others raw 0).
TEST_CASE("Motorola signals in the middle of a byte encode like cantools")
{
    CanDb db;
    REQUIRE(DbcParseFile(DEMO_DBC, db));
    const auto encode = [&](uint32_t id, std::string_view name, double value)
    {
        const CanDbMessage* msg = CanDbFindMessage(std::as_const(db), id);
        REQUIRE(msg != nullptr);
        BusMessage message{.id = id};
        SetLength(message, msg->dlc);
        TxSignalSet(*CanDbFindSignal(*msg, name), message, value);
        return std::vector<uint8_t>(message.data.begin(), message.data.begin() + msg->dlc);
    };
    using B = std::vector<uint8_t>;
    CHECK(encode(512, "GearPos", 3) == B{0x30, 0x00, 0x00, 0x00});
    CHECK(encode(512, "VehicleSpeed", 123.4) == B{0x04, 0xD2, 0x00, 0x00});
    CHECK(encode(768, "OutsideTemp", 21) == B{0x3D, 0x00});
    CHECK(encode(768, "Humidity", 65) == B{0x00, 0x82});
}

TEST_CASE("multiplexed message: the mux value selects the signals shown and encoded")
{
    CanDb db;
    REQUIRE(DbcParse(R"(VERSION ""

NS_:

BS_:

BU_: X

BO_ 1024 Muxed: 8 X
 SG_ Mux M : 0|8@1+ (1,0) [0|255] "" X
 SG_ A m1 : 8|16@1+ (0.5,0) [0|1000] "V" X
 SG_ B m2 : 8|16@1- (1,-100) [-1000|1000] "A" X
)",
                      db));
    const CanDbMessage& msg = db.messages.at(1024);
    const CanDbSignal& mux = *CanDbFindSignal(msg, "Mux");
    const CanDbSignal& a = *CanDbFindSignal(msg, "A");
    const CanDbSignal& signal = *CanDbFindSignal(msg, "B");
    BusMessage message{.id = 1024};
    SetLength(message, 8);

    CanSignalInjectRaw(mux, message, 2); // what the mux combo does
    CHECK_FALSE(CanSignalPresent(msg, a, message));
    REQUIRE(CanSignalPresent(msg, signal, message));
    TxSignalSet(signal, message, -150);
    CHECK(std::vector<uint8_t>(message.data.begin(), message.data.begin() + 8) == std::vector<uint8_t>{0x02, 0xCE, 0xFF, 0, 0, 0, 0, 0});

    message.data = {};
    CanSignalInjectRaw(mux, message, 1);
    CHECK(CanSignalPresent(msg, a, message));
    CHECK_FALSE(CanSignalPresent(msg, signal, message));
    TxSignalSet(a, message, 12.5);
    CHECK(std::vector<uint8_t>(message.data.begin(), message.data.begin() + 8) == std::vector<uint8_t>{0x01, 0x19, 0, 0, 0, 0, 0, 0});
}

TEST_CASE("on-receive trigger arms matching rows with their delay")
{
    TxGenerator gen; // no sender thread: only the arming logic
    TxCyclic trig{.name = "resp", .enabled = true, .trigger = TxTrigger::kOnReceive, .rx_id = 0x123, .rx_iface = 1, .delay_ms = 50};
    gen.rows.push_back(trig);
    trig.rx_extended = true;
    gen.rows.push_back(trig); // same id but extended: must not fire on a standard frame
    trig.rx_extended = false;
    trig.enabled = false;
    gen.rows.push_back(trig); // not armed (stopped)
    gen.rows.push_back({.name = "cyclic", .enabled = true});

    const auto t0 = std::chrono::steady_clock::now();
    const BusMessage other_iface{.id = 0x123, .iface = 0};
    const BusMessage echo{.id = 0x123, .flags = bus_flag::kTx, .iface = 1};
    const BusMessage err{.id = 0x123, .errors = 1, .iface = 1};
    TxGeneratorOnRx(gen, std::array{other_iface, echo, err}, t0);
    CHECK_FALSE(gen.rows[0].pending);

    const BusMessage hit{.id = 0x123, .iface = 1};
    TxGeneratorOnRx(gen, std::span(&hit, 1), t0);
    CHECK(gen.rows[0].pending);
    CHECK(gen.rows[0].next_due == t0 + std::chrono::milliseconds(50));
    CHECK_FALSE(gen.rows[1].pending);
    CHECK_FALSE(gen.rows[2].pending);
    CHECK_FALSE(gen.rows[3].pending);
    CHECK(gen.changed);

    // A second frame while pending does not move the deadline.
    TxGeneratorOnRx(gen, std::span(&hit, 1), t0 + std::chrono::milliseconds(10));
    CHECK(gen.rows[0].next_due == t0 + std::chrono::milliseconds(50));

    // Edited trigger: index rebuilt once rx_dirty is set.
    gen.rows[1].rx_extended = false;
    gen.rx_dirty = true;
    TxGeneratorOnRx(gen, std::span(&hit, 1), t0);
    CHECK(gen.rows[1].pending);
}

// T87b a2 F10: the frame was received 30 ms before this UI frame; a 50 ms delay is due 20 ms
// from now, not 50. A stale timestamp (older than 1 s, e.g. replayed) counts as received now.
TEST_CASE("on-receive delay runs from the frame's reception time")
{
    TxGenerator gen;
    gen.rows.push_back({.name = "resp", .enabled = true, .trigger = TxTrigger::kOnReceive, .rx_id = 0x123, .rx_iface = 1, .delay_ms = 50});
    const auto t0 = std::chrono::steady_clock::now();
    constexpr int64_t kWall = 1757000000000000000LL;
    const BusMessage late{.id = 0x123, .iface = 1, .ts_ns = kWall - 30000000};
    TxGeneratorOnRx(gen, std::span(&late, 1), t0, kWall);
    CHECK(gen.rows[0].next_due == t0 + std::chrono::milliseconds(20));

    gen.rows[0].pending = false;
    const BusMessage stale{.id = 0x123, .iface = 1, .ts_ns = kWall - 5000000000};
    TxGeneratorOnRx(gen, std::span(&stale, 1), t0, kWall);
    CHECK(gen.rows[0].next_due == t0 + std::chrono::milliseconds(50));
}

TEST_CASE("on-receive row is sent once per trigger by the sender thread")
{
    std::deque<Iface> ifaces;
    Iface& i = ifaces.emplace_back();
    i.ops = &kFakeDriver;
    i.info.name = "fake0";
    Setup setup;
    setup.networks.push_back({.interfaces = {{.driver = "Fake", .name = "fake0"}}});
    REQUIRE(IfacesStart(ifaces, setup, {}, nullptr) == 1);
    {
        TxGenerator gen;
        gen.rows.push_back({.msg = BusMessage{.id = 0x200, .iface = 0}, .enabled = true, .trigger = TxTrigger::kOnReceive,
                            .rx_id = 0x100, .rx_iface = 0, .delay_ms = 20});
        gen.rows.push_back({.msg = BusMessage{.id = 0x201, .iface = 0}, .enabled = true, .trigger = TxTrigger::kManual});
        TxGeneratorStart(gen, ifaces);
        const int before = fake_sent.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(fake_sent.load() == before); // nothing armed, Manual never sent by the thread
        const BusMessage hit{.id = 0x100, .iface = 0};
        const auto armed = std::chrono::steady_clock::now();
        TxGeneratorOnRx(gen, std::span(&hit, 1));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (std::chrono::steady_clock::now() - armed < std::chrono::milliseconds(15)) // a loaded CI oversleeps past the delay
        {
            CHECK(fake_sent.load() == before); // still within the delay
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        CHECK(fake_sent.load() == before + 1);
        {
            std::scoped_lock lock(gen.mutex);
            CHECK_FALSE(gen.rows[0].pending);
        }
    }
    IfacesStop(ifaces);
}

#ifdef __linux__ // SocketCAN
TEST_CASE("cyclic frames come out on vcan0")
{
    if (if_nametoindex("vcan0") == 0)
    {
        MESSAGE("vcan0 not up, skipped");
        return;
    }
    constexpr uint32_t kTestId = 0x5A7; // own id: vcan0 is shared with other test runs
    const int peer = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    REQUIRE(peer >= 0);
    const can_filter filter{.can_id = kTestId, .can_mask = CAN_SFF_MASK | CAN_EFF_FLAG | CAN_RTR_FLAG};
    setsockopt(peer, SOL_CAN_RAW, CAN_RAW_FILTER, &filter, sizeof(filter));
    sockaddr_can addr{};
    addr.can_family = AF_CAN;
    addr.can_ifindex = static_cast<int>(if_nametoindex("vcan0"));
    REQUIRE(bind(peer, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    std::deque<Iface> ifaces;
    Iface& i = ifaces.emplace_back();
    i.ops = &kSocketcanDriver;
    i.info.name = "vcan0";
    i.info.details = "vcan"; // as enumerate: never `ip link set` (pkexec) the shared vcan
    Setup setup;
    setup.networks.push_back({.interfaces = {{.driver = "SocketCAN", .name = "vcan0"}}});
    REQUIRE(IfacesStart(ifaces, setup, {}, nullptr) == 1);

    int got = 0;
    {
        TxGenerator gen;
        BusMessage message{.id = kTestId, .iface = 0};
        SetLength(message, 2);
        message.data[0] = 0xCA;
        message.data[1] = 0xFE;
        gen.rows.push_back({.msg = message, .interval_ms = 20});
        TxGeneratorStart(gen, ifaces);
        Enable(gen, 0);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        while (std::chrono::steady_clock::now() < deadline)
        {
            pollfd poll_entry{.fd = peer, .events = POLLIN, .revents = 0};
            if (poll(&poll_entry, 1, 20) > 0)
            {
                can_frame frame{};
                if (read(peer, &frame, sizeof(frame)) == static_cast<ssize_t>(sizeof(frame)) && frame.can_id == kTestId)
                {
                    CHECK(frame.len == 2);
                    CHECK(frame.data[1] == 0xFE);
                    ++got;
                }
            }
        }
        TxGeneratorStopAll(gen);
    } // jthread joined here, before the interface closes
    IfacesStop(ifaces);
    close(peer);
    MESSAGE("vcan0: ", got, " cyclic frames in 300 ms");
    CHECK(got >= 8);  // 15 due
    CHECK(got <= 18);
}
#endif

TEST_CASE("vim keys in Active Cyclic Transmissions: j/k select, Space runs/stops, Enter expands, / searches")
{
    const UiTest ui({1600, 900});
    App app;
    app.measuring = true;
    const WorkspaceTab tab{.uid = 5};
    TxGenerator gen; // after app: its sender thread is joined first
    // OnReceive rows: the sender thread leaves them alone until a frame arms them.
    for (const uint32_t id : {0x300u, 0x301u, 0x302u})
    {
        gen.rows.push_back({.msg = BusMessage{.id = id}, .name = "r", .trigger = TxTrigger::kOnReceive, .rx_id = 0x7FF});
    }
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen, WorkspaceWindowName(tab, "Generator View")); // e.g. after Ctrl+w
    const auto enabled = [&](std::size_t i)
    {
        std::scoped_lock lock(gen.mutex);
        return gen.rows[i].enabled;
    };

    Type(app, tab, gen, 'j');
    CHECK(gen.current == 0);
    Type(app, tab, gen, 'j');
    CHECK(gen.current == 1);
    CHECK(gen.rows[1].selected);
    CHECK_FALSE(gen.rows[0].selected);
    Press(app, tab, gen, ImGuiKey_Space);
    CHECK(enabled(1));
    CHECK_FALSE(enabled(0));
    CHECK_FALSE(enabled(2));
    Press(app, tab, gen, ImGuiKey_Space);
    CHECK_FALSE(enabled(1));
    Type(app, tab, gen, 'G');
    CHECK(gen.current == 2);
    Type(app, tab, gen, 'k');
    Type(app, tab, gen, 'k');
    CHECK(gen.current == 0);
    Press(app, tab, gen, ImGuiKey_Enter);
    CHECK(gen.rows[0].expanded);
    CHECK_FALSE(gen.rows[1].expanded);

    app.measuring = false; // starting needs a measurement, like the disabled ▶
    Press(app, tab, gen, ImGuiKey_Space);
    CHECK_FALSE(enabled(0));

    Type(app, tab, gen, '/');
    CHECK(gen.focus_search); // taken by the search field next frame
    UiFrame(app, tab, gen);
    CHECK_FALSE(gen.focus_search);
}

TEST_CASE("vim keys in Available Messages: j selects, Enter adds the DBC message")
{
    const UiTest ui({1600, 900});
    App app;
    Iface& iface = app.ifaces.emplace_back();
    iface.ops = &kFakeDriver;
    iface.info.name = "fake0";
    auto db = std::make_shared<CanDb>();
    REQUIRE(DbcParseFile(DEMO_DBC, *db));
    SetupNetwork net;
    net.interfaces.push_back({.driver = "Fake", .name = "fake0"});
    net.can_dbs.push_back(db);
    app.setup.networks.push_back(std::move(net));
    const WorkspaceTab tab{.uid = 6};
    TxGenerator gen;
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen, "/##available_");

    Type(app, tab, gen, 'j');
    const CanDbMessage& first = db->messages.begin()->second;
    REQUIRE(gen.layout_msg == &first);
    CHECK(gen.avail_selected == std::vector<const CanDbMessage*>{&first});
    Press(app, tab, gen, ImGuiKey_Enter);
    REQUIRE(gen.rows.size() == 1);
    CHECK(gen.rows[0].name == first.name);
    CHECK(gen.rows[0].msg.id == (first.raw_id & kCanIdMaskExtended));
    CHECK(gen.current == 0); // the new row is current, so Message View shows it at once
}

// A DBC in a network without interfaces (a log analysed offline): its messages are still listed,
// so they can be added and edited in Message View.
TEST_CASE("Available Messages lists every DBC when no network uses the interface")
{
    const UiTest ui({1600, 900});
    App app;
    auto db = std::make_shared<CanDb>();
    REQUIRE(DbcParseFile(DEMO_DBC, *db));
    SetupNetwork net;
    net.can_dbs.push_back(db);
    app.setup.networks.push_back(std::move(net));
    const WorkspaceTab tab{.uid = 8};
    TxGenerator gen;
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen, "/##available_");
    Type(app, tab, gen, 'j');
    REQUIRE(gen.layout_msg == &db->messages.begin()->second);
    Press(app, tab, gen, ImGuiKey_Enter);
    CHECK(gen.rows.size() == 1);
}

// T87b a2 F1: the DBC keeps bit 31 on extended ids (0x98FEEE00); the list shows and searches 0x18FEEE00.
TEST_CASE("Available Messages lists and finds extended ids without the DBC's bit 31")
{
    const UiTest ui({1600, 900});
    App app;
    auto db = std::make_shared<CanDb>();
    std::vector<DbcError> errors;
    const bool parsed = DbcParse("VERSION \"\"\n\nNS_ :\n\nBS_:\n\nBU_: X\n\n"
                      "BO_ 256 Other: 8 X\n SG_ A : 0|8@1+ (1,0) [0|255] \"\" X\n\n"
                      "BO_ 2566843904 Temp: 8 X\n SG_ B : 0|8@1+ (1,0) [0|255] \"\" X\n",
                      *db, &errors);
    CHECK(errors.empty());
    REQUIRE(parsed);
    Iface& iface = app.ifaces.emplace_back();
    iface.ops = &kFakeDriver;
    iface.info.name = "fake0";
    SetupNetwork net;
    net.interfaces.push_back({.driver = "Fake", .name = "fake0"});
    net.can_dbs.push_back(db);
    app.setup.networks.push_back(std::move(net));
    const WorkspaceTab tab{.uid = 7};
    TxGenerator gen;
    std::snprintf(gen.search, sizeof gen.search, "18feee");
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen, "/##available_");
    Type(app, tab, gen, 'j');
    REQUIRE(gen.layout_msg != nullptr);
    CHECK(gen.layout_msg->name == "Temp");
}

// T87b a2 F4: RUN / ▶ on a selection never enables its Manual rows (they only send on Send),
// so a later trigger change can't start sending on its own.
TEST_CASE("starting a selection leaves its Manual rows stopped")
{
    const UiTest ui({1600, 900});
    App app;
    app.measuring = true;
    const WorkspaceTab tab{.uid = 8};
    TxGenerator gen;
    gen.rows.push_back({.msg = BusMessage{.id = 0x300}, .name = "r", .selected = true, .trigger = TxTrigger::kOnReceive, .rx_id = 0x7FF});
    gen.rows.push_back({.msg = BusMessage{.id = 0x301}, .name = "m", .selected = true, .trigger = TxTrigger::kManual});
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen, WorkspaceWindowName(tab, "Generator View"));
    gen.current = 0;
    Press(app, tab, gen, ImGuiKey_Space);
    std::scoped_lock lock(gen.mutex);
    CHECK(gen.rows[0].enabled);
    CHECK_FALSE(gen.rows[1].enabled);
}

// K58's IntelF vector from cantools 44.1 (tests/can_db_signal): 0|32@1 float32 = 3.14159 -> d00f4940.
// The signal editor's InputDouble feeds TxSignalSet, which must store the IEEE bit pattern.
TEST_CASE("a float32 signal set from the editor stores the IEEE-754 bit pattern like cantools")
{
    const CanDbSignal intel_f{.start_bit = 0, .length = 32, .value_type = SignalValueType::kFloat32};
    BusMessage message{.id = 0x10};
    SetLength(message, 8);
    TxSignalSet(intel_f, message, 3.14159);
    CHECK(std::vector<uint8_t>(message.data.begin(), message.data.begin() + 8) == std::vector<uint8_t>{0xd0, 0x0f, 0x49, 0x40, 0, 0, 0, 0});
    CHECK(CanSignalExtractPhysical(intel_f, message) == 3.141590118408203);
}

// T87b a2: the expanded row's On-receive settings and signal table were squeezed into the Name
// column (labels clipped, "deg(" for units); they span the whole table width now.
TEST_CASE("expanded row details span the table width, not the Name column")
{
    const UiTest ui({1600, 900});
    App app;
    const WorkspaceTab tab{.uid = 6};
    TxGenerator gen;
    gen.rows.push_back({.msg = BusMessage{.id = 0x300}, .name = "r", .trigger = TxTrigger::kOnReceive, .rx_id = 0x7FF, .expanded = true});
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen);
    const auto window_width = [](std::string_view part)
    {
        for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
        {
            if (std::string_view(window->Name).find(part) != std::string_view::npos)
            {
                return window->Size.x;
            }
        }
        return 0.0f;
    };
    const float table = window_width("##active");
    const float details = window_width("##details");
    REQUIRE(table > 0.0f);
    CHECK(details >= table * 0.9f);
}

TEST_CASE("J1939: a row's source address comes from the traffic seen on the bus")
{
    TxGenerator gen;
    // EEC1 (PGN 0xF004) broadcast by the real ECU at SA 0x29.
    BusMessage rx{.id = 0x18F00429, .flags = bus_flag::kExtended};
    SetLength(rx, 8);
    TxGeneratorOnRx(gen, std::array{rx});

    // The DBC carries the placeholder SA 0xFE: sending must use the learned 0x29.
    BusMessage msg{.id = 0x18F004FE, .flags = bus_flag::kExtended};
    TxApplyJ1939Sa(gen, msg);
    CHECK(msg.id == 0x18F00429);

    // A standard-id frame is not J1939: untouched.
    BusMessage std_msg{.id = 0x123};
    TxApplyJ1939Sa(gen, std_msg);
    CHECK(std_msg.id == 0x123);

    // A PGN never seen on the bus keeps the DBC's address.
    BusMessage other{.id = 0x18FEF1FE, .flags = bus_flag::kExtended};
    TxApplyJ1939Sa(gen, other);
    CHECK(other.id == 0x18FEF1FE);

    // Our own TX echoes and error frames teach nothing.
    BusMessage echo{.id = 0x18FEF133, .flags = bus_flag::kExtended | bus_flag::kTx};
    BusMessage err{.id = 0x18FEF144, .flags = bus_flag::kExtended, .errors = bus_error::kGeneric};
    SetLength(echo, 8);
    SetLength(err, 8);
    TxGeneratorOnRx(gen, std::array{echo, err});
    TxApplyJ1939Sa(gen, other);
    CHECK(other.id == 0x18FEF1FE);

    // A newer sender of the same PGN wins (last seen on the bus).
    BusMessage rx2{.id = 0x18F00431, .flags = bus_flag::kExtended};
    SetLength(rx2, 8);
    TxGeneratorOnRx(gen, std::array{rx2});
    BusMessage msg2{.id = 0x18F004FE, .flags = bus_flag::kExtended};
    TxApplyJ1939Sa(gen, msg2);
    CHECK(msg2.id == 0x18F00431);
}

TEST_CASE("J1939 PDU1: the destination byte is neither learned as SA nor overwritten")
{
    TxGenerator gen;
    // TP.CM (PGN 0xEC00, PF 0xEC < 240 = PDU1): DA 0x25 in the PS byte, SA 0x29.
    BusMessage rx{.id = 0x18EC2529, .flags = bus_flag::kExtended};
    SetLength(rx, 8);
    TxGeneratorOnRx(gen, std::array{rx});

    // DBC row with DA 0x00 and placeholder SA 0xFE: only the SA byte changes, the DA stays.
    BusMessage msg{.id = 0x18EC00FE, .flags = bus_flag::kExtended};
    TxApplyJ1939Sa(gen, msg);
    CHECK(msg.id == 0x18EC0029);

    // A different PDU1 PGN (0xEB00) with the same DA was never seen: untouched.
    BusMessage other{.id = 0x18EB25FE, .flags = bus_flag::kExtended};
    TxApplyJ1939Sa(gen, other);
    CHECK(other.id == 0x18EB25FE);
}

TEST_CASE("mouse click on an active row selects it and sets the Message View row")
{
    const UiTest ui({1600, 900});
    App app;
    const WorkspaceTab tab{.uid = 5};
    TxGenerator gen;
    gen.rows.push_back({.msg = BusMessage{.id = 0x100}, .name = "KrakenStatus"});
    gen.rows.push_back({.msg = BusMessage{.id = 0x111}, .name = "Tentacle1"});
    UiFrame(app, tab, gen);
    // The floating Message View defaults on top of the Generator View: park it aside, as
    // in the app where it is docked elsewhere.
    ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(tab, "Message View").c_str());
    REQUIRE(window != nullptr);
    ImGui::SetWindowPos(window, ImVec2(1400.0f, 820.0f), ImGuiCond_Always);
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen);

    // The Active table: 7 columns inside the Generator View window.
    ImGuiContext& context = *ImGui::GetCurrentContext();
    const ImGuiTable* active = nullptr;
    for (int i = 0; i < context.Tables.GetMapSize(); ++i)
    {
        if (const ImGuiTable* table = context.Tables.TryGetMapData(i))
        {
            if (table->ColumnsCount == 7 && table->OuterWindow != nullptr
                && std::string_view(table->OuterWindow->Name).find("Generator View") != std::string_view::npos)
            {
                active = table;
            }
        }
    }
    REQUIRE(active != nullptr);
    // RowPosY1/Y2 are the last submitted row: row 1 (Tentacle1), a safe target.
    const ImVec2 cell(active->Columns[1].MinX + 5.0f, (active->RowPosY1 + active->RowPosY2) * 0.5f);

    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(cell.x, cell.y);
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen);
    INFO("hovered window: ", std::string(context.HoveredWindow != nullptr ? context.HoveredWindow->Name : "none"),
         " hovered id: ", context.HoveredId, " pos ", cell.x, ",", cell.y);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    UiFrame(app, tab, gen);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    UiFrame(app, tab, gen);
    UiFrame(app, tab, gen);

    CHECK(gen.current == 1);
    CHECK(gen.rows[1].selected);
}
