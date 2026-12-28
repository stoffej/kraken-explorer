// ui/replay: trace file parsing (vectors written by hand from the candump, Vector ASC,
// pcap and pcapng formats, not from Kraken Explorer's writers), the filter/plan, and playback
// on vcan0 with the original timing (skipped when vcan0 is not up).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "test_env.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include "app.h"
#include "core/local_time.h"
#include "core/trace_file_writer.h"
#include "ui/frame_cache.h"
#include "ui/replay.h"
#include "ui/workspace_tabs.h"
#include "ui_test.h"

#ifdef __linux__
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif
#include <unistd.h>

extern const DriverOps kSocketcanDriver;

namespace
{

void Le32(std::string& out, uint32_t value)
{
    for (int i = 0; i < 4; ++i)
    {
        out += static_cast<char>(value >> (8 * i));
    }
}

void Le16(std::string& out, uint16_t value)
{
    out += static_cast<char>(value);
    out += static_cast<char>(value >> 8);
}

// struct can_frame with can_id in network byte order (LINKTYPE_CAN_SOCKETCAN).
std::string SocketcanFrame(uint32_t can_id, std::vector<uint8_t> data)
{
    std::string frame;
    for (int i = 3; i >= 0; --i)
    {
        frame += static_cast<char>(can_id >> (8 * i));
    }
    frame += static_cast<char>(data.size());
    frame.append(3, '\0');
    data.resize(8);
    frame.append(data.begin(), data.end());
    return frame;
}

// Unique across processes: getpid() alone collides between PID-namespaced sandboxes that
// share /tmp (every run is pid 2 or 3 there), and one run then truncates the other's file.
std::filesystem::path TempTrace(std::string_view stem)
{
    return std::filesystem::temp_directory_path()
        / std::format("{}_{}_{:08x}{:08x}.candump", stem, getpid(), std::random_device{}(), std::random_device{}());
}

// Loads `text` as a candump through the frame cache on the loader thread, as the Replay View
// does (the player walks the cache's records). The mapping is the loader's default: trace only
// unless app.ifaces has the channel.
void LoadCandump(App& app, Replay& replay, const std::string& text, std::string_view stem)
{
    TestSetenv("XDG_CACHE_HOME", std::filesystem::temp_directory_path());
    const auto path = TempTrace(stem);
    std::ofstream(path, std::ios::binary) << text;
    ReplayLoad(app, replay, path.string());
    while (!ReplayLoadPoll(app, replay))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(replay.data.cache != nullptr);
    std::filesystem::remove(path);
}

} // namespace

TEST_CASE("candump -L lines")
{
    const ReplayFile replay_file = ReplayParse("(1700000000.000000) vcan0 123#DEADBEEF\n"
                                      "(1700000000.010000) vcan0 00000456#00\n"
                                      "(1700000000.020000) vcan1 321##1AABB\n"
                                      "(1700000000.030000) vcan0 7FF#R\n"
                                      "(1700000000.040000) vcan0 20000004#0000000000000000\n"
                                      "garbage\n",
                                      TraceFileFormat::kCanDump);
    REQUIRE(replay_file.frames.size() == 5);
    REQUIRE(replay_file.channels == std::vector<std::string>{"vcan0", "vcan1"});
    CHECK(replay_file.frames[0].id == 0x123);
    CHECK(replay_file.frames[0].ts_ns == 1700000000000000000);
    CHECK(replay_file.frames[0].len == 4);
    CHECK(replay_file.frames[0].data[3] == 0xEF);
    CHECK(!HasFlag(replay_file.frames[0], bus_flag::kExtended));
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kExtended)); // 8 hex digits
    CHECK(replay_file.frames[1].ts_ns - replay_file.frames[0].ts_ns == 10000000);
    CHECK(replay_file.frames[2].iface == 1);
    CHECK(HasFlag(replay_file.frames[2], bus_flag::kFd));
    CHECK(HasFlag(replay_file.frames[2], bus_flag::kBrs));
    CHECK(replay_file.frames[2].len == 2);
    CHECK(replay_file.frames[2].data[1] == 0xBB);
    CHECK(HasFlag(replay_file.frames[3], bus_flag::kRtr));
    CHECK(IsErrorFrame(replay_file.frames[4]));
}

TEST_CASE("Vector ASC events")
{
    const ReplayFile replay_file = ReplayParse("date Mon Sep 25 10:00:00.000 am 2026\n"
                                      "base hex  timestamps absolute\n"
                                      "Begin TriggerBlock Mon Sep 25 10:00:00.000 am 2026\n"
                                      "   0.000000 1  123             Rx   d 2 11 22  Length = 0 BitCount = 0 ID = 291\n"
                                      "   0.500000 2  1ABCDEFx        Tx   d 1 FF\n"
                                      "   1.000000 1  ErrorFrame\n"
                                      "   1.500000 CANFD   1 Rx        456 1 0 9 12 00 01 02 03 04 05 06 07 08 09 0A 0B\n"
                                      "   2.000000 1  LIN 3c Rx d 2 01 02 checksum = 4a\n"
                                      "End TriggerBlock\n",
                                      TraceFileFormat::kVectorAsc);
    REQUIRE(replay_file.frames.size() == 5);
    CHECK(replay_file.channels == std::vector<std::string>{"CH 1", "CH 2"});
    CHECK(replay_file.frames[0].id == 0x123);
    CHECK(replay_file.frames[0].data[1] == 0x22);
    CHECK(replay_file.frames[1].id == 0x1ABCDEF);
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kExtended));
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kTx));
    CHECK(replay_file.frames[1].iface == 1);
    CHECK(replay_file.frames[1].ts_ns - replay_file.frames[0].ts_ns == 500000000);
    // Frame times count from the header's date (local time).
    using namespace std::chrono;
    const auto date = ToSysTime(local_days{2026y / September / 25} + 10h);
    CHECK(replay_file.frames[0].ts_ns == duration_cast<nanoseconds>(date.time_since_epoch()).count());
    CHECK(IsErrorFrame(replay_file.frames[2]));
    CHECK(HasFlag(replay_file.frames[3], bus_flag::kFd));
    CHECK(replay_file.frames[3].len == 12);
    CHECK(replay_file.frames[3].data[11] == 0x0B);
    CHECK(replay_file.frames[3].iface == 0);
    CHECK(replay_file.frames[4].type == BusType::kLin);
    CHECK(replay_file.frames[4].id == 0x3C);
    CHECK(replay_file.frames[4].len == 2);
}

TEST_CASE("PEAK TRC 2.1")
{
    // Values as python-can's can.TRCReader reads these lines (STARTTIME 45000.5 = 1678881600 s).
    const ReplayFile replay_file = ReplayParse(";$FILEVERSION=2.1\r\n"
                                      ";$STARTTIME=45000.5\r\n"
                                      ";$COLUMNS=N,O,T,B,I,d,R,L,D\r\n"
                                      ";   comment\r\n"
                                      "      1      1059.900 DT 1     0300 Rx -  7    00 00 00 00 04 00 00\r\n"
                                      "      2      1753.227 FB 2     0400 Tx -  9    01 02 03 04 05 06 07 08 09 0A 0B 0C\r\n"
                                      "      3      1900.000 RR 2     0123 Rx -  2\r\n"
                                      "      4      2000.000 ER 1     -    Rx -  5    04 00 08 00 00\r\n"
                                      "      5      2100.000 ST 1     -    Rx -  4    00 00 00 04\r\n",
                                      TraceFileFormat::kTrc);
    REQUIRE(replay_file.frames.size() == 4);
    CHECK(replay_file.channels == std::vector<std::string>{"CH 1", "CH 2"});
    CHECK(replay_file.frames[0].ts_ns == 1678881601059900000);
    CHECK(replay_file.frames[0].id == 0x300);
    CHECK(replay_file.frames[0].len == 7);
    CHECK(replay_file.frames[0].data[4] == 0x04);
    CHECK(replay_file.frames[1].iface == 1);
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kFd));
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kBrs));
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kTx));
    CHECK(replay_file.frames[1].len == 12);
    CHECK(replay_file.frames[1].data[11] == 0x0C);
    CHECK(HasFlag(replay_file.frames[2], bus_flag::kRtr));
    CHECK(replay_file.frames[2].len == 2);
    CHECK(IsErrorFrame(replay_file.frames[3]));
    CHECK(replay_file.frames[3].iface == 0);
}

TEST_CASE("pcap, LINKTYPE_CAN_SOCKETCAN")
{
    std::string d;
    Le32(d, 0xA1B2C3D4);
    Le16(d, 2);
    Le16(d, 4);
    Le32(d, 0);
    Le32(d, 0);
    Le32(d, 65535);
    Le32(d, 227);
    const std::string frame = SocketcanFrame(0x80001234, {1, 2, 3});
    Le32(d, 10);
    Le32(d, 500);
    Le32(d, 16);
    Le32(d, 16);
    d += frame;
    const ReplayFile replay_file = ReplayParse(d, TraceFileFormat::kPcap);
    REQUIRE(replay_file.frames.size() == 1);
    CHECK(replay_file.frames[0].id == 0x1234);
    CHECK(HasFlag(replay_file.frames[0], bus_flag::kExtended));
    CHECK(replay_file.frames[0].len == 3);
    CHECK(replay_file.frames[0].data[2] == 3);
    CHECK(replay_file.frames[0].ts_ns == 10000500000);
}

TEST_CASE("pcapng with if_name")
{
    std::string d;
    // SHB
    Le32(d, 0x0A0D0D0A);
    Le32(d, 28);
    Le32(d, 0x1A2B3C4D);
    Le16(d, 1);
    Le16(d, 0);
    Le32(d, 0xFFFFFFFF);
    Le32(d, 0xFFFFFFFF);
    Le32(d, 28);
    // IDB: if_name "vcan0" (padded to 8) + kOptEndofopt
    Le32(d, 1);
    Le32(d, 36);
    Le16(d, 227);
    Le16(d, 0);
    Le32(d, 0);
    Le16(d, 2);
    Le16(d, 5);
    d += std::string("vcan0\0\0\0", 8);
    Le32(d, 0);
    Le32(d, 36);
    // EPB, microseconds
    Le32(d, 6);
    Le32(d, 48);
    Le32(d, 0);
    Le32(d, 0);
    Le32(d, 2000000);
    Le32(d, 16);
    Le32(d, 16);
    d += SocketcanFrame(0x7FF, {0xAA});
    Le32(d, 48);
    const ReplayFile replay_file = ReplayParse(d, TraceFileFormat::kPcapNg);
    REQUIRE(replay_file.frames.size() == 1);
    CHECK(replay_file.channels == std::vector<std::string>{"vcan0"});
    CHECK(replay_file.frames[0].id == 0x7FF);
    CHECK(replay_file.frames[0].data[0] == 0xAA);
    CHECK(replay_file.frames[0].ts_ns == 2000000000);
}

TEST_CASE("filter rows and plan")
{
    const ReplayFile replay_file = ReplayParse("(10.000000) a 100#01\n"
                                      "(10.100000) a 200#02\n"
                                      "(10.200000) b 100#03\n"
                                      "(10.300000) a 100#04\n"
                                      "(10.400000) a 20000004#0000000000000000\n",
                                      TraceFileFormat::kCanDump);
    std::vector<ReplayIdRow> rows = ReplayIdRows(replay_file);
    REQUIRE(rows.size() == 4); // a:100, a:200, a:error, b:100
    CHECK(rows[0].count == 2);
    CHECK(rows[2].id == kReplayErrorId);
    CHECK(rows[3].channel == 1);
    rows[1].rx_on = false; // a:200 off

    std::vector<ReplayStep> plan;
    for (const BusMessage& message : replay_file.frames)
    {
        if (ReplayStep step; MakeReplayStep(message, replay_file.frames.front().ts_ns, rows, {3, kReplayTraceOnly}, step))
        {
            plan.push_back(step);
        }
    }
    REQUIRE(plan.size() == 4);
    CHECK(plan[0].at_ns == 0);
    CHECK(plan[0].target == 3);
    CHECK(plan[1].at_ns == 200000000);
    CHECK(plan[1].target == kReplayTraceOnly); // channel b unmapped
    CHECK(plan[2].msg.data[0] == 4);
    CHECK(plan[3].target == kReplayTraceOnly); // error frames are never sent
}

#ifdef __linux__ // SocketCAN
TEST_CASE("replay a candump file onto vcan0 with its timing")
{
    if (if_nametoindex("vcan0") == 0)
    {
        MESSAGE("vcan0 not up, skipped");
        return;
    }
    std::deque<Iface> ifaces;
    auto& iface = ifaces.emplace_back();
    iface.ops = &kSocketcanDriver;
    iface.info.name = "vcan0";
    iface.info.details = "vcan"; // as enumerate: never `ip link set` (pkexec) the shared vcan
    Setup setup;
    setup.networks.push_back({.interfaces = {{.driver = "SocketCAN", .name = "vcan0"}}});
    REQUIRE(IfacesStart(ifaces, setup, {}, nullptr) == 1);

    const int peer = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    REQUIRE(peer >= 0);
    timeval timeout{.tv_sec = 1, .tv_usec = 0};
    setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_can addr{};
    addr.can_family = AF_CAN;
    addr.can_ifindex = static_cast<int>(if_nametoindex("vcan0"));
    REQUIRE(bind(peer, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    // vcan0 is shared with other runs: tag the frames with our pid.
    const auto pid = static_cast<uint32_t>(getpid());
    const std::string tag = std::format("{:08X}", pid);
    const std::string text = std::format("(100.000000) vcan0 5A1#{0}01\n"
                                         "(100.050000) vcan0 5A1#{0}02\n"
                                         "(100.150000) vcan0 5A1#{0}03\n",
                                         tag);
    App app;
    Replay replay;
    LoadCandump(app, replay, text, "replay_vcan");
    replay.mapping = {0};
    Tasks tasks;
    const auto start = std::chrono::steady_clock::now();
    ReplayStart(replay, ifaces, tasks);

    std::vector<std::pair<uint8_t, std::chrono::steady_clock::duration>> got;
    while (got.size() < 3)
    {
        can_frame frame{};
        if (read(peer, &frame, sizeof(frame)) != CAN_MTU)
        {
            break;
        }
        if (frame.can_id == 0x5A1 && frame.len == 5 && std::format("{:02X}{:02X}{:02X}{:02X}", frame.data[0], frame.data[1], frame.data[2], frame.data[3]) == tag)
        {
            got.emplace_back(frame.data[4], std::chrono::steady_clock::now() - start);
        }
    }
    close(peer);
    REQUIRE(got.size() == 3);
    CHECK(got[0].first == 1);
    CHECK(got[2].first == 3);
    // 150 ms file time; allow scheduling slack under the sanitizers.
    CHECK(got[2].second - got[0].second >= std::chrono::milliseconds(140));
    CHECK(got[2].second - got[0].second < std::chrono::milliseconds(400));
    for (int t = 0; t < 100 && replay.running; ++t)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(!replay.running);
    CHECK(replay.position == 3);
    CHECK(tasks.queue.empty()); // everything went out on the interface
    ReplayStop(replay);
    IfacesStop(ifaces);
}
#endif

TEST_CASE("stop interrupts a long wait at once")
{
    App app;
    Replay replay;
    LoadCandump(app, replay, "(0.0) x 1#01\n(60.0) x 1#02\n", "replay_wait");
    replay.mapping = {kReplayTraceOnly};
    std::deque<Iface> ifaces;
    Tasks tasks;
    ReplayStart(replay, ifaces, tasks);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto before_stop = std::chrono::steady_clock::now();
    ReplayStop(replay);
    CHECK(std::chrono::steady_clock::now() - before_stop < std::chrono::milliseconds(500));
    CHECK(replay.position == 1);
    CHECK(tasks.queue.size() == 1); // trace-only frame posted to the main thread
}

TEST_CASE("as fast as possible skips the file's timing and batches trace-only frames")
{
    App app;
    Replay replay;
    LoadCandump(app, replay, "(0.0) x 1#01\n(60.0) x 1#02\n(3600.0) x 1#03\n", "replay_fast");
    replay.mapping = {kReplayTraceOnly};
    replay.fast = true;
    std::deque<Iface> ifaces;
    Tasks tasks;
    ReplayStart(replay, ifaces, tasks);
    for (int t = 0; t < 100 && replay.running; ++t)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(!replay.running); // an hour of file time, done at once
    CHECK(replay.position == 3);
    CHECK(tasks.queue.size() == 1); // one batch, not one task per frame
    ReplayStop(replay);
    TasksDrain(tasks, app); // the live frames replace the file view
    REQUIRE(TraceSize(app.trace) == 3);
    CHECK(TraceAt(app.trace, app.trace.begin + 2).ts_ns == 3'600'000'000'000); // the file's time, not the wall clock
}

namespace
{

// The player is at `position`, paused there (or finished when `running` is false).
bool WaitForPlayer(const Replay& replay, std::size_t position, bool running = true)
{
    for (int t = 0; t < 500; ++t)
    {
        if (replay.position == position && (running ? replay.hold == kReplayPaused : !replay.running))
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

} // namespace

TEST_CASE("a breakpoint on an id pauses before its frames; step and continue go on from there")
{
    App app;
    Replay replay;
    LoadCandump(app, replay, "(0.0) x 1#01\n(0.1) x 2#02\n(0.2) x 1#03\n(0.3) x 2#04\n", "replay_break");
    replay.mapping = {kReplayTraceOnly};
    replay.fast = true;
    REQUIRE(replay.data.rows.size() == 2);
    replay.data.rows[1].brk = true; // id 2
    std::deque<Iface> ifaces;
    Tasks tasks;
    ReplayStart(replay, ifaces, tasks);
    REQUIRE(WaitForPlayer(replay, 1)); // 1#01 played, held before 2#02
    CHECK(replay.running);
    ReplaySingleStep(replay);
    REQUIRE(WaitForPlayer(replay, 2)); // the breakpoint's own frame, nothing more
    ReplayResume(replay);
    REQUIRE(WaitForPlayer(replay, 3)); // 1#03, then the next frame of id 2
    ReplayResume(replay);
    REQUIRE(WaitForPlayer(replay, 4, false));
    ReplayStop(replay);
    TasksDrain(tasks, app);
    CHECK(TraceSize(app.trace) == 4);
}

TEST_CASE("a breakpoint by time, a step from stopped, and stop while paused")
{
    App app;
    Replay replay;
    LoadCandump(app, replay, "(5.0) x 1#01\n(5.1) x 1#02\n(5.2) x 1#03\n(65.0) x 1#04\n", "replay_break_at");
    replay.mapping = {kReplayTraceOnly};
    replay.break_at = "junk, 0.15, 1:00";
    std::deque<Iface> ifaces;
    Tasks tasks;
    ReplayStart(replay, ifaces, tasks);
    REQUIRE(replay.play_breaks == std::vector<std::size_t>{2, 3}); // the first frame at or after each time
    REQUIRE(WaitForPlayer(replay, 2)); // with the file's timing: 0.1 s in
    ReplayPause(replay); // already paused: no effect
    ReplayResume(replay);
    REQUIRE(WaitForPlayer(replay, 3)); // held at 1:00 without waiting for it: a breakpoint is checked before the wait
    const auto before_stop = std::chrono::steady_clock::now();
    ReplayStop(replay);
    CHECK(std::chrono::steady_clock::now() - before_stop < std::chrono::milliseconds(500));
    CHECK(!replay.running);

    replay.break_at.clear();
    ReplayStart(replay, ifaces, tasks, kReplayStepping);
    REQUIRE(WaitForPlayer(replay, 1));
    ReplaySingleStep(replay);
    REQUIRE(WaitForPlayer(replay, 2)); // at once, not after the file's 0.1 s
    ReplayStop(replay);
}

namespace
{

// 300k candump lines on two channels, in a temp file; returns the text too.
std::string WriteBigCandump(const std::filesystem::path& path)
{
    std::string text;
    for (int i = 0; i < 300000; ++i)
    {
        text += std::format("({}.{:06}) {} {:03X}#{:02X}{:02X}0102\n", 1000 + i / 1000, (i % 1000) * 1000,
                            i % 3 == 0 ? "vcanX" : "vcanY", 0x100 + i % 50, i & 0xFF, (i >> 8) & 0xFF);
    }
    std::ofstream(path, std::ios::binary) << text;
    return text;
}

bool SameFrame(const BusMessage& a, const BusMessage& message)
{
    return a.id == message.id && a.flags == message.flags && a.errors == message.errors && a.iface == message.iface && a.len == message.len
        && a.dlc == message.dlc && a.type == message.type && a.ts_ns == message.ts_ns && a.data == message.data;
}

} // namespace

TEST_CASE("replay_load parses a big file on the loader thread")
{
    TestSetenv("XDG_CACHE_HOME", std::filesystem::temp_directory_path()); // frame caches go there, not to ~/.cache
    const auto path = TempTrace("replay_big");
    const std::string text = WriteBigCandump(path);
    const ReplayFile sync = ReplayParse(text, TraceFileFormat::kCanDump);
    REQUIRE(sync.frames.size() == 300000);

    App app;
    Replay replay;
    replay.open = true;
    const auto load_start = std::chrono::steady_clock::now();
    ReplayLoad(app, replay, path.string());
    CHECK(std::chrono::steady_clock::now() - load_start < std::chrono::milliseconds(100)); // returns at once
    CHECK(replay.loader.joinable());
    CHECK(ReplayFrames(replay.data).empty());
    float last = 0.0f;
    bool monotonic = true;
    while (!ReplayLoadPoll(app, replay) && std::chrono::steady_clock::now() - load_start < std::chrono::seconds(60))
    {
        const float fraction = replay.load_fraction;
        monotonic = monotonic && fraction >= last;
        last = fraction;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(monotonic);
    CHECK(replay.load_fraction == 1.0f);
    CHECK(!replay.loader.joinable());
    CHECK(replay.data.path == path.string());
    REQUIRE(ReplayFrames(replay.data).size() == sync.frames.size());
    CHECK(replay.data.channels == sync.channels);
    bool same = true;
    for (std::size_t i = 0; i < sync.frames.size(); ++i)
    {
        same = same && SameFrame(FrameCacheFrame(*replay.data.cache, i), sync.frames[i]);
    }
    CHECK(same);
    CHECK(replay.data.rows.size() == 100);
    CHECK(replay.mapping == std::vector<int>{kReplayTraceOnly, kReplayTraceOnly});
    CHECK(replay.data.channel_lin == std::vector<char>{0, 0});
    CHECK(replay.data.info.find("300 000 messages") != std::string::npos);
    std::filesystem::remove(path);
}

TEST_CASE("replay_load: cancel, restart and destroy mid-load leave no threads")
{
    TestSetenv("XDG_CACHE_HOME", std::filesystem::temp_directory_path());
    const auto path = TempTrace("replay_cancel");
    WriteBigCandump(path);
    App app;
    {
        Replay replay;
        ReplayLoad(app, replay, path.string());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto before_cancel = std::chrono::steady_clock::now();
        ReplayLoadCancel(replay);
        CHECK(std::chrono::steady_clock::now() - before_cancel < std::chrono::milliseconds(500));
        CHECK(!replay.loader.joinable());
        CHECK(!ReplayLoadPoll(app, replay));
        CHECK(ReplayFrames(replay.data).empty());

        // A new load cancels the running one; only the second result arrives.
        ReplayLoad(app, replay, "/nonexistent/replay.candump");
        ReplayLoad(app, replay, path.string());
        while (!ReplayLoadPoll(app, replay))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(ReplayFrames(replay.data).size() == 300000);

        ReplayLoad(app, replay, path.string()); // destroyed while loading: the jthread joins
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    Replay missing;
    ReplayLoad(app, missing, "/nonexistent/replay.candump");
    while (!ReplayLoadPoll(app, missing))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(missing.data.info == "Error: Cannot open file.");
    CHECK(missing.data.path.empty());
    std::filesystem::remove(path);
}

TEST_CASE("closing the Replay window stops the playback (T87b a3 F4)")
{
    App app;
    app.workspace.tabs.push_back({.uid = 7});
    Replay replay;
    LoadCandump(app, replay, "(0.0) x 1#01\n(60.0) x 1#02\n", "replay_close");
    replay.mapping = {kReplayTraceOnly};
    ReplayStart(replay, app.ifaces, app.tasks);
    REQUIRE(replay.running);
    replay.open = false; // the window's X
    DrawReplay(app, app.workspace.tabs[0], replay);
    CHECK_FALSE(replay.running);
    CHECK_FALSE(replay.player.joinable());
}

namespace
{

void ReplayFrame(App& app, Replay& replay)
{
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize({900, 600});
    DrawReplay(app, app.workspace.tabs[0], replay);
    ImGui::EndFrame();
}

} // namespace

TEST_CASE("the channel checkbox in the filter table takes the click, not the tree node (T87b a3 F5)")
{
    UiTest ctx({1000, 700});
    App app;
    app.workspace.tabs.push_back({.uid = 8});
    Replay replay;
    replay.open = true;
    replay.data.rows = ReplayIdRows(ReplayParse("(0.0) a 100#01\n(0.1) a 200#02\n", TraceFileFormat::kCanDump));
    replay.data.channels = {"a"};
    replay.data.channel_lin = {0};
    replay.mapping = {kReplayTraceOnly};
    REQUIRE(replay.data.rows.size() == 2);
    REQUIRE(replay.data.rows[0].rx_on);
    ReplayFrame(app, replay);
    ReplayFrame(app, replay);
    ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(app.workspace.tabs[0], "Replay").c_str());
    REQUIRE(window != nullptr);
    ImGuiTable* table = ImGui::TableFindByID(window->GetID("##filter"));
    REQUIRE(table != nullptr);
    const ImGuiStyle& style = ImGui::GetStyle();
    // On the label of the channel checkbox ("a (CAN)"), right of the tree arrow, in the first body row.
    const ImVec2 click_pos{table->Columns[0].MinX + style.CellPadding.x + ImGui::GetTreeNodeToLabelSpacing() + style.ItemSpacing.x
                        + ImGui::GetFrameHeight() + 12.0f,
                    table->OuterRect.Min.y + ImGui::GetTextLineHeight() + style.CellPadding.y * 3.0f + ImGui::GetFrameHeight() * 0.5f};
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(click_pos.x, click_pos.y);
    ReplayFrame(app, replay);
    io.AddMouseButtonEvent(0, true);
    ReplayFrame(app, replay);
    io.AddMouseButtonEvent(0, false);
    ReplayFrame(app, replay);
    CHECK_FALSE(replay.data.rows[0].rx_on); // unticked the whole channel
    CHECK_FALSE(replay.data.rows[1].rx_on);
}

TEST_CASE("editing A / B (Play from / to) moves the tab's graph window and cursors there")
{
    UiTest ctx({1000, 700});
    App app;
    app.workspace.tabs.push_back({.uid = 9});
    Replay replay;
    replay.open = true;
    LoadCandump(app, replay, "(100.0) a 1#01\n(110.0) a 1#02\n(160.0) a 1#03\n", "replay_ab_graph");
    replay.mapping = {kReplayTraceOnly};
    GraphState& graph = app.workspace.tabs[0].graphs.emplace_back();
    graph.start_ns = 100'000'000'000; // the file view's time base: the first frame
    ReplayFrame(app, replay);
    ReplayFrame(app, replay);
    const double x_min0 = graph.x_min;

    const auto type_into = [&](const char* id, const char* text)
    {
        ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(app.workspace.tabs[0], "Replay").c_str());
        REQUIRE(window != nullptr);
        ImGui::ActivateItemByID(window->GetID(id));
        ReplayFrame(app, replay);
        for (const char* c = text; *c != '\0'; ++c)
        {
            ImGui::GetIO().AddInputCharacter(static_cast<ImWchar>(*c));
            ReplayFrame(app, replay);
        }
    };
    type_into("##range_from", "10");
    CHECK(replay.range_from == "10");
    CHECK(graph.x_min != x_min0);
    CHECK(graph.x_min == doctest::Approx(10.0));
    CHECK(graph.x_max == doctest::Approx(60.0)); // B open: the end of the file
    CHECK(graph.cursor_on);
    CHECK(graph.cursor_a == doctest::Approx(10.0));
    CHECK_FALSE(graph.follow);

    type_into("##range_to", "30");
    CHECK(graph.x_min == doctest::Approx(10.0));
    CHECK(graph.x_max == doctest::Approx(30.0));
    CHECK(graph.cursor_b == doctest::Approx(30.0));
}

// tests/.../gen_ref.py: python-can 4.6.1 BLFWriter (zlib containers, header v1, CAN_MESSAGE,
// CAN_FD_MESSAGE_64, CAN_ERROR_EXT), six frames at 1700000000.00 + 10 ms steps.
constexpr unsigned char kPythonCanBlf[] = {
      0x4c, 0x4f, 0x47, 0x47, 0x90, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
      0x02, 0x06, 0x08, 0x01, 0x4e, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x24, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xe7, 0x07, 0x0b, 0x00, 0x02, 0x00, 0x0e, 0x00,
      0x16, 0x00, 0x0d, 0x00, 0x14, 0x00, 0x00, 0x00, 0xe7, 0x07, 0x0b, 0x00,
      0x02, 0x00, 0x0e, 0x00, 0x16, 0x00, 0x0d, 0x00, 0x14, 0x00, 0x32, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x4c, 0x4f, 0x42, 0x4a, 0x10, 0x00, 0x01, 0x00, 0xbb, 0x00, 0x00, 0x00,
      0x0a, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x74, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78, 0x9c, 0xf3, 0xf1,
      0x77, 0xf2, 0x52, 0x60, 0x60, 0x64, 0x30, 0x60, 0x60, 0x00, 0x92, 0x0c,
      0x0c, 0x4c, 0x0c, 0xa8, 0x00, 0x28, 0xc6, 0xac, 0xcc, 0xc8, 0xd0, 0xc0,
      0xc8, 0xc4, 0x0c, 0xe6, 0xfb, 0xe0, 0x50, 0x5f, 0x36, 0x6d, 0x06, 0x98,
      0x06, 0xf2, 0x39, 0x3e, 0xdc, 0xdb, 0x33, 0x8b, 0x01, 0xa8, 0x81, 0x85,
      0x95, 0x8d, 0x1d, 0x97, 0xfa, 0x37, 0x3a, 0x86, 0x8c, 0x10, 0xf3, 0x1b,
      0x58, 0xfe, 0xb3, 0x33, 0x34, 0xc0, 0xec, 0x83, 0xa9, 0x2f, 0x01, 0xb2,
      0x53, 0x90, 0xd4, 0x27, 0x1f, 0x3e, 0x09, 0x55, 0xcf, 0xc0, 0x1d, 0xc6,
      0x02, 0x55, 0xcf, 0x2c, 0x02, 0x75, 0x24, 0xc4, 0x2e, 0x0e, 0x4e, 0x2e,
      0x6e, 0x1e, 0x5e, 0x3e, 0x7e, 0x01, 0x41, 0x21, 0x61, 0x06, 0x12, 0x00,
      0xcc, 0x4e, 0x07, 0x20, 0xdb, 0x13, 0xc9, 0xce, 0x9b, 0x91, 0x49, 0x4c,
      0x0c, 0x58, 0xc2, 0x04, 0x08, 0x1a, 0x90, 0x39, 0xb8, 0xfc, 0x18, 0xf0,
      0xe1, 0x17, 0x13, 0xc4, 0xcd, 0x8c, 0x8c, 0x8a, 0xcc, 0x0c, 0x0d, 0xab,
      0xa0, 0xe2, 0x00, 0xc8, 0x12, 0x1c, 0x23, 0x00, 0x00, 0x00
};

TEST_CASE("BLF: python-can's file, and our writer read back")
{
    const std::string_view ref(reinterpret_cast<const char*>(kPythonCanBlf), sizeof kPythonCanBlf);
    CHECK(TraceFormatFromPath("x.blf") == TraceFileFormat::kBlf);
    const ReplayFile replay_file = ReplayParse(ref, TraceFileFormat::kBlf);
    REQUIRE(replay_file.frames.size() == 6);
    CHECK(replay_file.channels == std::vector<std::string>{"CH 1", "CH 2"});
    for (std::size_t i = 0; i < replay_file.frames.size(); ++i)
    {
        // python-can turns float seconds into ns: ~10 ns off in the file itself.
        CHECK(std::abs(replay_file.frames[i].ts_ns - (1'700'000'000'000'000'000 + static_cast<int64_t>(i) * 10'000'000)) < 1000);
    }
    const BusMessage& std_frame = replay_file.frames[0];
    CHECK(std_frame.id == 0x123);
    CHECK(std_frame.len == 3);
    CHECK(std_frame.data[2] == 3);
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kExtended));
    CHECK(replay_file.frames[1].id == 0x1ABCDEF0);
    CHECK(replay_file.frames[1].iface == 1);
    CHECK(HasFlag(replay_file.frames[2], bus_flag::kRtr));
    CHECK(replay_file.frames[2].len == 4);
    CHECK(HasFlag(replay_file.frames[3], bus_flag::kFd));
    CHECK(HasFlag(replay_file.frames[3], bus_flag::kBrs));
    CHECK(replay_file.frames[3].len == 20);
    CHECK(replay_file.frames[3].data[19] == 19);
    CHECK(IsErrorFrame(replay_file.frames[4]));
    CHECK(HasFlag(replay_file.frames[5], bus_flag::kTx));

    // Our writer (stored containers) gives the same frames back.
    std::ostringstream out;
    WriteTraceFile(out, TraceFileFormat::kBlf, replay_file.frames, [](uint16_t) { return std::string(); });
    const ReplayFile back = ReplayParse(out.str(), TraceFileFormat::kBlf);
    REQUIRE(back.frames.size() == replay_file.frames.size());
    for (std::size_t i = 0; i < replay_file.frames.size(); ++i)
    {
        CHECK(SameFrame(back.frames[i], replay_file.frames[i]));
        CHECK(back.frames[i].iface == replay_file.frames[i].iface);
    }

    // So do the recorder's zlib containers, even under the empty-file header a crash leaves.
    const int64_t start = BlfStartNs(replay_file.frames.front().ts_ns);
    std::vector<uint8_t> blf;
    std::vector<uint8_t> objects;
    AppendBlfHeader(blf, {.start_ns = start});
    for (const BusMessage& message : replay_file.frames)
    {
        AppendBlfObject(objects, message, start);
    }
    AppendBlfContainer(blf, objects, true);
    const ReplayFile packed = ReplayParse({reinterpret_cast<const char*>(blf.data()), blf.size()}, TraceFileFormat::kBlf);
    REQUIRE(packed.frames.size() == replay_file.frames.size());
    for (std::size_t i = 0; i < replay_file.frames.size(); ++i)
    {
        CHECK(SameFrame(packed.frames[i], replay_file.frames[i]));
        CHECK(packed.frames[i].ts_ns == replay_file.frames[i].ts_ns);
    }
}

TEST_CASE("BLF: LIN frames, checksum errors and sleep events round-trip through our writer")
{
    constexpr int64_t kT0 = 1'700'000'000'000'000'000;
    const auto lin = [&](int i, uint32_t id, std::vector<uint8_t> data, uint16_t flags, uint16_t errors, uint16_t iface)
    {
        BusMessage message{.id = id, .flags = flags, .errors = errors, .iface = iface, .type = BusType::kLin, .ts_ns = kT0 + i * 10'000'000};
        SetLength(message, static_cast<int>(data.size()));
        std::ranges::copy(data, message.data.begin());
        return message;
    };
    std::vector<BusMessage> frames = {
        lin(0, 0x3C, {0, 1, 2, 3, 4, 5, 6, 7}, 0, 0, 0),
        lin(1, 0x10, {0xAA, 0xBB}, bus_flag::kTx, 0, 1),
        lin(2, 0x22, {9, 8, 7}, 0, bus_error::kLinChecksumError, 0),
        lin(3, 0, {}, bus_flag::kLinSleep, 0, 0),
        lin(4, 0, {}, bus_flag::kLinWakeup, 0, 1),
    };
    BusMessage can{.id = 0x123, .iface = 0, .ts_ns = kT0 + 50'000'000};
    SetLength(can, 1);
    frames.push_back(can);
    std::ostringstream out;
    WriteTraceFile(out, TraceFileFormat::kBlf, frames, [](uint16_t) { return std::string(); });
    const ReplayFile back = ReplayParse(out.str(), TraceFileFormat::kBlf);
    CHECK(back.channels == std::vector<std::string>{"CH 1", "CH 2"});
    REQUIRE(back.frames.size() == frames.size());
    for (std::size_t i = 0; i < frames.size(); ++i)
    {
        CAPTURE(i);
        CHECK(SameFrame(back.frames[i], frames[i]));
    }
}

TEST_CASE("BLF: LIN_MESSAGE2, LIN_CRC_ERROR2 and LIN_SLEEP objects as Vector writes them")
{
    // "LOGG" header: size 144, SYSTEMTIME 2023-11-14 22:13:20 (1700000000) at 40, then bare objects.
    std::string file = "LOGG";
    Le32(file, 144);
    file.resize(40);
    for (const uint16_t time_field : {2023, 11, 2, 14, 22, 13, 20, 0})
    {
        Le16(file, time_field);
    }
    file.resize(144);
    const auto object = [&](uint32_t type, uint64_t ts_ns, std::string body)
    {
        body.resize(body.size() + body.size() % 4);
        file += "LOBJ";
        Le16(file, 32);                                   // header size
        Le16(file, 1);                                    // header version
        Le32(file, static_cast<uint32_t>(32 + body.size()));
        Le32(file, type);
        Le32(file, 2);                                    // flags: ns timestamps
        Le32(file, 0);                                    // client index, object version
        Le32(file, static_cast<uint32_t>(ts_ns));
        Le32(file, static_cast<uint32_t>(ts_ns >> 32));
        file += body;
    };
    // LinDatabyteTimestampEvent: bus event (sof, baudrate, channel at 12), synch field (two u64),
    // descriptor (supplier, message id, nad, id at 37, dlc at 38, checksum model), 9 databyte
    // timestamps; then data[8] at 112, crc at 120, dir at 122.
    std::string msg2(132, '\0');
    msg2[12] = 2;
    msg2[37] = static_cast<char>(0xBC);                // id 0x3C with its parity bits
    msg2[38] = 3;
    msg2[112] = 0x11;
    msg2[113] = 0x22;
    msg2[114] = 0x33;
    msg2[122] = 1;                                     // dir: tx
    object(57, 5'000'000, msg2);
    std::string crc2(128, '\0');
    crc2[12] = 1;
    crc2[37] = 0x22;
    crc2[38] = 2;
    crc2[112] = static_cast<char>(0xAA);
    crc2[113] = static_cast<char>(0xBB);
    object(60, 6'000'000, crc2);
    std::string sleep(8, '\0');
    sleep[0] = 2;
    sleep[3] = 0x02;                                   // flags: awake now
    object(20, 7'000'000, sleep);
    object(13, 8'000'000, std::string(20, '\0'));      // LIN_DLC_INFO: skipped

    const ReplayFile replay_file = ReplayParse(file, TraceFileFormat::kBlf);
    REQUIRE(replay_file.frames.size() == 3);
    CHECK(replay_file.channels == std::vector<std::string>{"CH 2", "CH 1"});
    const BusMessage& m = replay_file.frames[0];
    CHECK(m.type == BusType::kLin);
    CHECK(m.ts_ns == 1'700'000'000'005'000'000);
    CHECK(m.id == 0x3C);
    CHECK(m.len == 3);
    CHECK(m.data[0] == 0x11);
    CHECK(m.data[2] == 0x33);
    CHECK(HasFlag(m, bus_flag::kTx));
    CHECK(m.errors == 0);
    CHECK(m.iface == 0);
    const BusMessage& message = replay_file.frames[1];
    CHECK(message.type == BusType::kLin);
    CHECK(message.errors == bus_error::kLinChecksumError);
    CHECK(message.id == 0x22);
    CHECK(message.len == 2);
    CHECK(message.data[1] == 0xBB);
    CHECK(!HasFlag(message, bus_flag::kTx));
    CHECK(message.iface == 1);
    CHECK(replay_file.frames[2].type == BusType::kLin);
    CHECK(HasFlag(replay_file.frames[2], bus_flag::kLinWakeup));
    CHECK(replay_file.frames[2].len == 0);
    CHECK(replay_file.frames[2].ts_ns == 1'700'000'000'007'000'000);
}

TEST_CASE("MF4: python-can's bus logging file, asammdf's DZ variant, and our own export")
{
    const auto read = [](const char* name)
    {
        std::ifstream in(std::filesystem::path(REPLAY_DATA_DIR) / name, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), {});
    };
    for (const char* name : {"python_can.mf4", "python_can_dz.mf4"})
    {
        CAPTURE(name);
        ReplayFile replay_file = ReplayParse(read(name), TraceFileFormat::kVectorMdf);
        REQUIRE(replay_file.frames.size() == 6);
        // One channel group per frame kind: sort by time as the frame cache does.
        std::ranges::stable_sort(replay_file.frames, {}, &BusMessage::ts_ns);
        // python-can stamps the header with the writer's local wall-clock time and no UTC offset
        // (hd_time_flags = 1), so the reader resolves it in its own zone. The file was written in
        // CEST (UTC+2), where the first frame reads as 1'700'000'000 s; elsewhere it is off by the
        // difference to that zone (no time zone database: the parser keeps the header as UTC).
        int64_t first_ns = 1'700'000'000'000'000'000 + int64_t{7200} * 1'000'000'000;
        using namespace std::chrono;
        const local_seconds written{1'790'961'382s}; // the header's start time, as in the file
        first_ns -= duration_cast<nanoseconds>(written.time_since_epoch() - ToSysTime(written).time_since_epoch()).count();
        for (std::size_t i = 0; i < replay_file.frames.size(); ++i)
        {
            CHECK(std::abs(replay_file.frames[i].ts_ns - (first_ns + static_cast<int64_t>(i) * 10'000'000)) < 1000);
        }
        CHECK(replay_file.frames[0].id == 0x123);
        CHECK(replay_file.frames[0].len == 3);
        CHECK(replay_file.frames[0].data[2] == 3);
        CHECK(HasFlag(replay_file.frames[1], bus_flag::kExtended));
        CHECK(replay_file.frames[1].id == 0x1ABCDEF0);
        CHECK(replay_file.channels[replay_file.frames[1].iface] == "CH 1");
        CHECK(HasFlag(replay_file.frames[2], bus_flag::kRtr));
        CHECK(replay_file.frames[2].len == 4);
        CHECK(HasFlag(replay_file.frames[3], bus_flag::kFd));
        CHECK(HasFlag(replay_file.frames[3], bus_flag::kBrs));
        CHECK(replay_file.frames[3].len == 20);
        CHECK(replay_file.frames[3].data[19] == 19);
        CHECK(IsErrorFrame(replay_file.frames[4]));
        CHECK(HasFlag(replay_file.frames[5], bus_flag::kTx));
    }

    // Our MF4 export (CAN_ID as canid_t) reads back.
    ReplayFile replay_file = ReplayParse(read("python_can.mf4"), TraceFileFormat::kVectorMdf);
    std::ranges::stable_sort(replay_file.frames, {}, &BusMessage::ts_ns);
    std::ostringstream out;
    WriteTraceFile(out, TraceFileFormat::kVectorMdf, replay_file.frames, [](uint16_t) { return std::string(); });
    const ReplayFile back = ReplayParse(out.str(), TraceFileFormat::kVectorMdf);
    REQUIRE(back.frames.size() == replay_file.frames.size());
    for (std::size_t i = 0; i < replay_file.frames.size(); ++i)
    {
        CAPTURE(i);
        CHECK(back.frames[i].errors == replay_file.frames[i].errors);
        if (!IsErrorFrame(replay_file.frames[i])) // an error canid_t carries its error class in the id bits
        {
            CHECK(back.frames[i].id == replay_file.frames[i].id);
            CHECK(back.frames[i].len == replay_file.frames[i].len);
            CHECK(back.frames[i].data == replay_file.frames[i].data);
            CHECK(HasFlag(back.frames[i], bus_flag::kExtended) == HasFlag(replay_file.frames[i], bus_flag::kExtended));
        }
        CHECK(HasFlag(back.frames[i], bus_flag::kTx) == HasFlag(replay_file.frames[i], bus_flag::kTx));
        CHECK(std::abs(back.frames[i].ts_ns - replay_file.frames[i].ts_ns) < 1000);
    }
}

TEST_CASE("MF4: unfinalized as CANedge writes it (stale DT length, record cut off at EOF)")
{
    std::vector<BusMessage> frames;
    for (uint32_t i = 0; i < 5; ++i)
    {
        frames.push_back(BusMessage{.id = 0x100 + i, .dlc = 8, .len = 8, .ts_ns = 1'700'000'000'000'000'000 + int64_t{i} * 1'000'000});
    }
    std::ostringstream out;
    WriteTraceFile(out, TraceFileFormat::kVectorMdf, frames, [](uint16_t) { return std::string(); });
    std::string file = out.str();
    // Our DT block is the file's last: make it the open one of an unfinalized file.
    const std::size_t dt_offset = file.rfind("##DT");
    REQUIRE(dt_offset != std::string::npos);
    file.replace(0, 8, "UnFinMF ");
    file[60] = 0x05; // id_unfin_flags: cycle counters and last DT length not updated
    file.replace(dt_offset + 8, 8, std::string("\x18\0\0\0\0\0\0\0", 8));
    const std::size_t record = (file.size() - dt_offset - 24) / frames.size();
    file.resize(file.size() - record / 2); // power cut in the middle of the last record

    const ReplayFile replay_file = ReplayParse(file, TraceFileFormat::kVectorMdf);
    REQUIRE(replay_file.frames.size() == 4);
    CHECK(replay_file.frames[3].id == 0x103);

    // A DT ending unaligned within the file's last 8 bytes: no room for a next block, so it is the
    // open one (this used to throw std::out_of_range).
    file = out.str();
    file.replace(0, 8, "UnFinMF ");
    file[60] = 0x05;
    const uint64_t len = 24 + 3 * record; // 3 records of 78 bytes: ends 2 bytes past an 8-byte boundary
    file.replace(dt_offset + 8, 8, std::string(reinterpret_cast<const char*>(&len), 8));
    file.resize(dt_offset + len + 3);
    CHECK(ReplayParse(file, TraceFileFormat::kVectorMdf).frames.size() == 3);
}

TEST_CASE("MF4: DataBytes in a VLSD channel group, shared by two frame groups (CANedge layout)")
{
    // Built byte by byte from fictional frames: CANedge stores DataBytes as offsets into the records
    // of a VLSD channel group in the same data group, and the time as ns through a linear conversion.
    // The frame records come before the VLSD records, and two frame groups share the VLSD group.
    std::string file(64, '\0');
    file.replace(0, 8, "MDF     ");
    const auto le64 = [](std::string& s, uint64_t v)
    {
        Le32(s, static_cast<uint32_t>(v));
        Le32(s, static_cast<uint32_t>(v >> 32));
    };
    const auto f64 = [](std::string& out, double value)
    {
        char raw[8];
        std::memcpy(raw, &value, 8);
        out.append(raw, 8);
    };
    // Header, zeroed links (set with link()), data, padded to 8 bytes. Returns the block's offset.
    const auto block = [&](std::string_view id, uint64_t links, const std::string& data)
    {
        const uint64_t off = file.size();
        file += "##";
        file += id;
        Le32(file, 0);
        le64(file, 24 + links * 8 + data.size());
        le64(file, links);
        file.append(links * 8, '\0');
        file += data;
        file.resize((file.size() + 7) & ~std::size_t{7}, '\0');
        return off;
    };
    const auto link = [&](uint64_t blk, std::size_t i, uint64_t target)
    {
        std::string encoded;
        le64(encoded, target);
        file.replace(blk + 24 + i * 8, 8, encoded);
    };
    // cn_type, cn_sync_type, cn_data_type, cn_bit_offset, cn_byte_offset, cn_bit_count; cn_tx_name.
    const auto channel = [&](std::string_view name, uint8_t type, uint8_t sync, uint8_t data_type, uint32_t byte, uint32_t bits)
    {
        std::string data{static_cast<char>(type), static_cast<char>(sync), static_cast<char>(data_type), '\0'};
        Le32(data, byte);
        Le32(data, bits);
        data.resize(72, '\0');
        const uint64_t channel_block = block("CN", 8, data);
        link(channel_block, 2, block("TX", 0, std::string(name) + '\0'));
        return channel_block;
    };
    // cg_record_id, cg_cycle_count, cg_flags (bit 0: VLSD), cg_path_separator, reserved, cg_data_bytes, cg_inval_bytes.
    const auto group = [&](uint64_t record_id, uint64_t cycles, uint16_t flags, uint32_t data_bytes)
    {
        std::string data;
        le64(data, record_id);
        le64(data, cycles);
        Le16(data, flags);
        Le16(data, 0);
        Le32(data, 0);
        Le32(data, data_bytes);
        Le32(data, 0);
        return block("CG", 6, data);
    };

    constexpr int64_t kStartNs = 1'700'000'000'000'000'000;
    std::string hd_data;
    le64(hd_data, kStartNs);
    hd_data.resize(32, '\0'); // UTC, no offsets
    const uint64_t header_block = block("HD", 6, hd_data);

    std::string cc_data{'\x01', '\0'}; // cc_type 1: linear, phys = offset + factor * raw
    Le16(cc_data, 0);
    Le16(cc_data, 0);
    Le16(cc_data, 2);                  // cc_val_count
    f64(cc_data, 0.0);
    f64(cc_data, 0.0);
    f64(cc_data, 0.0);                 // offset
    f64(cc_data, 1e-9);                // factor: ns to s
    const uint64_t conversion_block = block("CC", 4, cc_data);

    // Record: u64 time (ns), u32 ID, u8 DLC, u64 offset of DataBytes in the VLSD group = 21 bytes.
    const uint64_t time_channel = channel("Timestamp", 2, 1, 0, 0, 64);
    const uint64_t id = channel("CAN_DataFrame.ID", 0, 0, 0, 8, 32);
    const uint64_t dlc = channel("CAN_DataFrame.DLC", 0, 0, 0, 12, 8);
    const uint64_t bytes = channel("CAN_DataFrame.DataBytes", 1, 0, 10, 13, 64);
    link(time_channel, 4, conversion_block);
    link(time_channel, 0, id);
    link(id, 0, dlc);
    link(dlc, 0, bytes);

    const uint64_t cg1 = group(1, 2, 0, 21);
    const uint64_t cg3 = group(3, 2, 0, 21);
    const uint64_t vlsd = group(2, 4, 1, 0);
    link(cg1, 1, time_channel);
    link(cg3, 1, time_channel); // same channels: both groups point their DataBytes at the one VLSD group
    link(cg1, 0, cg3);
    link(cg3, 0, vlsd);
    link(bytes, 5, vlsd);

    const uint64_t data_group = block("DG", 4, std::string("\x01\0\0\0\0\0\0\0", 8)); // 1-byte record ids
    link(data_group, 1, cg1);
    link(header_block, 0, data_group);

    std::string records;
    for (uint32_t k = 0; k < 4; ++k)
    {
        records += static_cast<char>(k < 2 ? 1 : 3);
        le64(records, uint64_t{k} * 1'000'000);
        Le32(records, 0x100 + k);
        records += '\x08';
        le64(records, uint64_t{k} * 12); // u32 length + 8 bytes per VLSD record
    }
    for (uint32_t k = 0; k < 4; ++k)
    {
        records += '\x02';
        Le32(records, 8);
        records += static_cast<char>(k);
        records += static_cast<char>(0xA0 + k);
        records.append(6, '\0');
    }
    link(data_group, 2, block("DT", 0, records));

    const ReplayFile replay_file = ReplayParse(file, TraceFileFormat::kVectorMdf);
    REQUIRE(replay_file.frames.size() == 4);
    for (const BusMessage& message : replay_file.frames)
    {
        const uint32_t k = message.id - 0x100;
        REQUIRE(k < 4);
        CHECK(message.len == 8);
        CHECK(message.ts_ns == kStartNs + int64_t{k} * 1'000'000);
        CHECK(message.data[0] == k);
        CHECK(message.data[1] == 0xA0 + k);
    }
}

TEST_CASE("MF4: asammdf's LIN_Frame and LIN_ChecksumError groups")
{
    std::ifstream in(std::filesystem::path(REPLAY_DATA_DIR) / "asammdf_lin.mf4", std::ios::binary);
    ReplayFile replay_file = ReplayParse(std::string((std::istreambuf_iterator<char>(in)), {}), TraceFileFormat::kVectorMdf);
    REQUIRE(replay_file.frames.size() == 4);
    std::ranges::stable_sort(replay_file.frames, {}, &BusMessage::ts_ns);
    for (std::size_t i = 0; i < replay_file.frames.size(); ++i)
    {
        CAPTURE(i);
        CHECK(replay_file.frames[i].type == BusType::kLin);
        CHECK(std::abs(replay_file.frames[i].ts_ns - (1'700'000'000'000'000'000 + static_cast<int64_t>(i) * 10'000'000)) < 1000);
    }
    CHECK(replay_file.frames[0].id == 0x3C);
    CHECK(replay_file.frames[0].len == 8);
    CHECK(replay_file.frames[0].data[7] == 7);
    CHECK(!HasFlag(replay_file.frames[0], bus_flag::kTx));
    CHECK(replay_file.channels[replay_file.frames[0].iface] == "CH 1");
    CHECK(replay_file.frames[1].id == 0x10);
    CHECK(replay_file.frames[1].len == 2);
    CHECK(replay_file.frames[1].data[1] == 0xBB);
    CHECK(HasFlag(replay_file.frames[1], bus_flag::kTx));
    CHECK(replay_file.frames[2].id == 0x3F);
    CHECK(replay_file.frames[2].len == 4);
    CHECK(replay_file.channels[replay_file.frames[2].iface] == "CH 2");
    CHECK(replay_file.frames[3].errors == bus_error::kLinChecksumError);
    CHECK(replay_file.frames[3].id == 0x22);
    CHECK(replay_file.frames[3].len == 3);
    CHECK(replay_file.frames[3].data[0] == 9);
}

TEST_CASE("MF4: VLSD DataBytes (asammdf), plain and deflated SD blocks")
{
    for (const char* name : {"asammdf_vlsd.mf4", "asammdf_vlsd_dz.mf4"})
    {
        CAPTURE(name);
        std::ifstream in(std::filesystem::path(REPLAY_DATA_DIR) / name, std::ios::binary);
        const ReplayFile replay_file = ReplayParse(std::string((std::istreambuf_iterator<char>(in)), {}), TraceFileFormat::kVectorMdf);
        REQUIRE(replay_file.frames.size() == 3);
        CHECK(replay_file.frames[0].id == 0x123);
        CHECK(replay_file.frames[0].len == 3);
        CHECK(replay_file.frames[0].data[0] == 1);
        CHECK(replay_file.frames[0].data[2] == 3);
        CHECK(replay_file.frames[0].data[3] == 0);
        CHECK(replay_file.frames[1].id == 0x1ABCDEF0);
        CHECK(HasFlag(replay_file.frames[1], bus_flag::kExtended));
        CHECK(replay_file.frames[1].len == 8);
        CHECK(replay_file.frames[1].data[0] == 1);
        CHECK(replay_file.frames[1].data[7] == 8);
        CHECK(replay_file.frames[2].id == 0x7FF);
        CHECK(replay_file.frames[2].len == 1);
        CHECK(replay_file.frames[2].data[0] == 0xAA);
        CHECK(HasFlag(replay_file.frames[2], bus_flag::kTx));
        CHECK(replay_file.channels[replay_file.frames[2].iface] == "CH 2");
        CHECK(std::abs(replay_file.frames[2].ts_ns - 1'700'000'000'020'000'000) < 1000);
    }
}

TEST_CASE("replay_range picks the part of the file between two times")
{
    const ReplayFile replay_file = ReplayParse("(100.0) x 1#01\n(130.0) x 1#02\n(190.0) x 1#03\n(3700.0) x 1#04\n",
                                      TraceFileFormat::kCanDump);
    std::vector<FrameCacheRec> all;
    for (const BusMessage& message : replay_file.frames)
    {
        all.push_back(FrameCacheEncode(message, 0));
    }
    CHECK(ReplayRange(all, "", "").size() == 4);
    CHECK(ReplayRange(all, "30", "").front().data[0] == 2);
    CHECK(ReplayRange(all, "0:30", "1:30").size() == 2);     // 130 and 190 s
    CHECK(ReplayRange(all, "1:00:00", "").front().data[0] == 4);
    CHECK(ReplayRange(all, "2d", "").empty());
    CHECK(ReplayRange(all, "1:31", "1:30").empty());
    CHECK(ReplayRange(all, "nonsense", "0").size() == 1);   // malformed = start
}

TEST_CASE("replay bench")
{
    // KRAKEN_BENCH_FILE=<log>: load as the Replay window does (parse into the frame cache when new,
    // map it when cached), then play the whole file "as fast as possible" into the trace with the
    // main thread draining tasks as AppFrame does. Run twice: the second load is from the cache.
    const char* file = std::getenv("KRAKEN_BENCH_FILE");
    if (file == nullptr)
    {
        return;
    }
    for (int round = 0; round < 2; ++round)
    {
        App app;
        Replay replay;
        replay.open = true;
        auto phase_start = std::chrono::steady_clock::now();
        ReplayLoad(app, replay, file);
        while (!ReplayLoadPoll(app, replay))
        {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        const double load_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - phase_start).count();
        REQUIRE(replay.data.cache != nullptr);
        const std::size_t frames = replay.data.cache->recs.size();
        replay.fast = true;
        std::deque<Iface> ifaces;
        Tasks tasks;
        phase_start = std::chrono::steady_clock::now();
        ReplayStart(replay, ifaces, tasks);
        while (replay.running || !tasks.queue.empty())
        {
            TasksDrain(tasks, app);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        const double play_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - phase_start).count();
        ReplayStop(replay);
        std::printf("replay %s: load %.3f s (%s), play as fast as possible %.2f s = %.1f M frames/s, %zu frames\n",
                    std::filesystem::path(file).filename().c_str(), load_s, round == 0 ? "new or cached" : "cached", play_s,
                    static_cast<double>(frames) / play_s / 1e6, frames);
    }
}
