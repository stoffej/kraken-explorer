#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "test_env.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

#include "app.h"
#include "core/trace_file_writer.h"
#include "core/trace.h"
#include "ui/frame_cache.h"
#include "ui/signal_search.h"
#include "ui/trace_window.h"

namespace
{

std::filesystem::path Scratch(const char* name)
{
    return std::filesystem::temp_directory_path() / std::format("kraken_fc_{}_{}", getpid(), name);
}

void Write(const std::filesystem::path& p, const std::string& content)
{
    std::ofstream(p, std::ios::binary) << content;
}

// A /proc/self/status field in MB: VmHWM = peak RSS (mapped file pages included, the OS can
// drop those), RssAnon = heap now (what really costs RAM).
long StatusMb(std::string_view field)
{
    std::ifstream file("/proc/self/status");
    for (std::string line; std::getline(file, line);)
    {
        if (line.starts_with(field))
        {
            return std::strtol(line.c_str() + field.size(), nullptr, 10) / 1024;
        }
    }
    return -1;
}

std::string Mem() { return std::format("peak RSS {} MB, heap {} MB", StatusMb("VmHWM:"), StatusMb("RssAnon:")); }

double SecondsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

TEST_CASE("frame cache matches replay_parse, sorted, with a per-id index")
{
    const std::string log = "(1.000000) vcan0 111#01\n"
                            "(3.000000) vcan1 222#02\n"
                            "(2.000000) vcan0 111#03\n" // out of order
                            "(2.500000) vcan0 444##1000102030405060708090A0B0C0D0E0F10111213\n" // CAN FD, 20 bytes: overflow
                            "garbage\n"
                            "(4.000000) vcan0 333#04\n"
                            "(5.000000) vcan0 111#05\n";
    const auto src = Scratch("a.log");
    const auto cache = Scratch("a.kfc");
    Write(src, log);
    {
        auto built = FrameCacheBuild(src, cache, TraceFileFormat::kCanDump);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved(); // tests reopen it from disk
    }
    auto frame_cache = FrameCacheOpen(src, cache);
    REQUIRE(frame_cache.has_value());

    const ReplayFile ref = ReplayParse(log, TraceFileFormat::kCanDump);
    REQUIRE(frame_cache->recs.size() == ref.frames.size());
    CHECK(frame_cache->channels == ref.channels);
    for (std::size_t i = 0; i + 1 < frame_cache->recs.size(); ++i)
    {
        CHECK(frame_cache->recs[i].ts_ns <= frame_cache->recs[i + 1].ts_ns);
    }
    CHECK(frame_cache->recs[1].data[0] == 3);
    // The FD frame's payload is in the overflow area, its record keeps the index; decoded whole.
    REQUIRE(frame_cache->overflow.size() == 1);
    CHECK(frame_cache->recs[2].len == 20);
    const BusMessage fd = FrameCacheFrame(*frame_cache, 2);
    CHECK(fd.id == 0x444);
    CHECK(fd.len == 20);
    CHECK(HasFlag(fd, bus_flag::kFd));
    CHECK(fd.data[0] == 0x00);
    CHECK(fd.data[19] == 0x13);
    CHECK(fd.data[20] == 0);
    CHECK(FrameCacheFrame(*frame_cache, 1).data[0] == 3);
    CHECK(FrameCacheFrame(*frame_cache, 1).data[1] == 0);

    // Index: every frame exactly once, in its row, in time order.
    REQUIRE(frame_cache->rows.size() == 4);
    CHECK(frame_cache->rows[0].id == 0x111);
    CHECK(frame_cache->rows[0].count == 3);
    // Cycle stats: 0x111 at 1, 2, 5 s -> cycles 1 s and 3 s; a lone frame has none.
    CHECK(frame_cache->rows[0].cycle_min_ns == 1'000'000'000);
    CHECK(frame_cache->rows[0].cycle_max_ns == 3'000'000'000);
    CHECK(frame_cache->rows[0].cycle_sum_ns / static_cast<int64_t>(frame_cache->rows[0].count - 1) == 2'000'000'000);
    CHECK(frame_cache->rows[1].count == 1);
    CHECK(frame_cache->rows[1].cycle_sum_ns == 0);
    std::size_t total = 0;
    for (const FrameCacheRow& row : frame_cache->rows)
    {
        for (uint64_t k = 0; k < row.count; ++k)
        {
            const BusMessage message = FrameCacheFrame(*frame_cache, frame_cache->row_frames[row.first + k]);
            CHECK(message.id == row.id);
            CHECK(message.iface == row.channel);
            if (k > 0)
            {
                CHECK(frame_cache->row_frames[row.first + k - 1] < frame_cache->row_frames[row.first + k]);
            }
        }
        total += row.count;
    }
    CHECK(total == frame_cache->recs.size());

    FrameCacheClose(*frame_cache);

    // Touched (new mtime), same content: the cache stays, and the next open needs no hash.
    std::filesystem::last_write_time(src, std::filesystem::last_write_time(src) + std::chrono::seconds(5));
    auto touched = FrameCacheOpen(src, cache);
    REQUIRE(touched.has_value());
    FrameCacheClose(*touched);
    // Same size, other content: stale. Other size: stale.
    std::string edited = log;
    edited[edited.find("111#05")] = '2';
    Write(src, edited);
    CHECK(FrameCacheOpen(src, cache).error() == "Stale cache");
    Write(src, log + "(6.000000) vcan0 111#06\n");
    CHECK(FrameCacheOpen(src, cache).error() == "Stale cache");
    // Another format version: rebuilt, but not reported as a changed file.
    {
        std::fstream file(cache, std::ios::in | std::ios::out | std::ios::binary);
        const uint32_t old_version = kFrameCacheVersion - 1;
        file.seekp(offsetof(FrameCacheHeader, version));
        file.write(reinterpret_cast<const char*>(&old_version), sizeof old_version);
    }
    CHECK(FrameCacheOpen(src, cache).error() == "Old cache");

    std::filesystem::remove(src);
    std::filesystem::remove(cache);
}

TEST_CASE("frame cache splits big text files at line ends")
{
    // > 64 MB so the block loop runs more than once; every frame must survive the cut.
    const auto src = Scratch("big.log");
    const auto cache = Scratch("big.kfc");
    std::size_t frame_count = 0;
    {
        std::ofstream out(src, std::ios::binary);
        std::string line;
        for (std::size_t bytes = 0; bytes < (std::size_t{66} << 20); ++frame_count)
        {
            line = std::format("({}.{:06}) vcan0 {:03X}#0011223344556677\n", 1000 + frame_count / 1000, frame_count % 1000 * 1000, frame_count % 0x7FF);
            out << line;
            bytes += line.size();
        }
    }
    {
        auto built = FrameCacheBuild(src, cache, TraceFileFormat::kCanDump);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved(); // tests reopen it from disk
    }
    auto frame_cache = FrameCacheOpen(src, cache);
    REQUIRE(frame_cache.has_value());
    CHECK(frame_cache->recs.size() == frame_count);
    CHECK(frame_cache->recs.back().id == (frame_count - 1) % 0x7FF);
    CHECK(frame_cache->overflow.empty());
    // The index and cycle stats, built in parallel slices, against one pass over the records.
    std::map<uint32_t, std::vector<uint32_t>> want;
    for (uint32_t i = 0; i < frame_cache->recs.size(); ++i)
    {
        want[frame_cache->recs[i].id].push_back(i);
    }
    REQUIRE(frame_cache->rows.size() == want.size());
    for (const FrameCacheRow& row : frame_cache->rows)
    {
        const std::vector<uint32_t>& list = want[row.id];
        REQUIRE(std::ranges::equal(frame_cache->row_frames.subspan(row.first, row.count), list));
        int64_t min_cycle = INT64_MAX, max_cycle = 0, sum = 0;
        for (std::size_t k = 1; k < list.size(); ++k)
        {
            const int64_t cycle = frame_cache->recs[list[k]].ts_ns - frame_cache->recs[list[k - 1]].ts_ns;
            min_cycle = std::min(min_cycle, cycle);
            max_cycle = std::max(max_cycle, cycle);
            sum += cycle;
        }
        CHECK(row.cycle_min_ns == min_cycle);
        CHECK(row.cycle_max_ns == max_cycle);
        CHECK(row.cycle_sum_ns == sum);
    }
    // Classic CAN: 32 bytes per record and 4 per index entry, plus the header, rows and names.
    const uint64_t size = std::filesystem::file_size(cache);
    CHECK(size >= 36 * frame_count);
    CHECK(size <= 4096 + 36 * frame_count + 0x7FF * sizeof(FrameCacheRow) + 64);
    FrameCacheClose(*frame_cache);
    std::filesystem::remove(src);
    std::filesystem::remove(cache);
}

TEST_CASE("file view: the trace shows the cache, a filter merges the per-id lists")
{
    const std::string log = "(1.0) vcan0 111#01\n(2.0) vcan0 222#02\n(3.0) vcan0 111#03\n(4.0) vcan0 333#04\n(5.0) vcan0 222#05\n";
    const auto src = Scratch("view.log");
    const auto cache = Scratch("view.kfc");
    Write(src, log);
    {
        auto built = FrameCacheBuild(src, cache, TraceFileFormat::kCanDump);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved(); // tests reopen it from disk
    }
    auto frame_cache = FrameCacheOpen(src, cache);
    REQUIRE(frame_cache.has_value());
    App app;
    app.trace_file = std::make_shared<FrameCache>(*frame_cache); // closed by hand below
    TraceOpenFile(app.trace, app.trace_file->recs, app.trace_file->overflow);
    CHECK(TraceSize(app.trace) == 5);
    CHECK(TraceAt(app.trace, app.trace.begin + 3).id == 0x333);

    TraceWindowState trace_window;
    TraceWindowUpdate(trace_window, app);
    REQUIRE(trace_window.agg.size() == 3); // one Monitor row per id, from the index
    CHECK(trace_window.agg[0].cycle.count == 1); // 0x111 at 1 and 3 s
    CHECK(trace_window.agg[0].cycle.min_ns == 2'000'000'000);
    CHECK(CycleStatsMedian(trace_window.agg[0].cycle) == 2e9);
    CHECK(trace_window.agg[1].cycle.count == 1); // 0x222 at 2 and 5 s
    CHECK(trace_window.agg[1].cycle.min_ns == 3'000'000'000);
    CHECK(trace_window.agg[2].cycle.count == 0); // 0x333 once
    // The merge runs on a worker; the update after it is done takes the list (the app's frame loop).
    const auto filter = [&](const char* text)
    {
        trace_window.filter.text = text;
        trace_window.filter_dirty = true;
        TraceWindowUpdate(trace_window, app);
        for (int i = 0; i < 5000 && trace_window.file_filter_result.valid(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            TraceWindowUpdate(trace_window, app);
        }
        CHECK_FALSE(trace_window.file_filter_result.valid());
    };
    filter("0x222");
    CHECK(trace_window.file_filtered == std::vector<uint32_t>{1, 4});
    filter("0x");
    CHECK(trace_window.file_filtered == std::vector<uint32_t>{0, 1, 2, 3, 4}); // merged back into time order
    trace_window.filter.text = "0x222";
    trace_window.filter_dirty = true;
    TraceWindowUpdate(trace_window, app); // a merge starts...
    filter("0x333");             // ...and a newer filter replaces it, finished or not
    CHECK(trace_window.file_filtered == std::vector<uint32_t>{3});

    const BusMessage live = FrameCacheFrame(*frame_cache, 0);
    TraceAppend(app.trace, std::span(&live, 1)); // live frames end the file view
    CHECK(app.trace.file.empty());
    CHECK(TraceSize(app.trace) == 1);
    FrameCacheClose(*frame_cache);
    std::filesystem::remove(src);
    std::filesystem::remove(cache);
}

namespace
{

// Every frame of the cache equals the parse of the whole file, in order.
void CheckSameAsParse(const std::filesystem::path& src, const std::string& bytes, TraceFileFormat format)
{
    const auto cache = Scratch("blocks.kfc");
    Write(src, bytes);
    {
        auto built = FrameCacheBuild(src, cache, format);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved(); // tests reopen it from disk
    }
    auto frame_cache = FrameCacheOpen(src, cache);
    REQUIRE(frame_cache.has_value());
    const ReplayFile ref = ReplayParse(bytes, format);
    REQUIRE(frame_cache->recs.size() == ref.frames.size());
    CHECK(frame_cache->channels == ref.channels);
    std::size_t mismatches = 0;
    for (std::size_t i = 0; i < ref.frames.size(); ++i)
    {
        const BusMessage a = FrameCacheFrame(*frame_cache, i);
        const BusMessage& message = ref.frames[i];
        mismatches += a.ts_ns != message.ts_ns || a.id != message.id || a.flags != message.flags || a.len != message.len || a.iface != message.iface
                      || a.errors != message.errors || !std::equal(a.data.begin(), a.data.begin() + a.len, message.data.begin());
    }
    CHECK(mismatches == 0);
    FrameCacheClose(*frame_cache);
    std::filesystem::remove(src);
    std::filesystem::remove(cache);
}

void Le32(std::string& out, uint32_t value)
{
    for (int i = 0; i < 4; ++i)
    {
        out += static_cast<char>(value >> (8 * i));
    }
}

} // namespace

TEST_CASE("frame cache splits a pcap between records")
{
    // > 32 MB of records of two sizes (classic and FD), so three blocks and cuts that do not fall
    // on a record boundary by chance; the global header (byte order, time unit) is passed to every block.
    std::string pcap;
    Le32(pcap, 0xA1B23C4D); // nanosecond magic
    Le32(pcap, 4 << 16 | 2);
    Le32(pcap, 0);
    Le32(pcap, 0);
    Le32(pcap, 65535);
    Le32(pcap, 227); // LINKTYPE_CAN_SOCKETCAN
    std::size_t frame_count = 0;
    for (; pcap.size() < (std::size_t{34} << 20); ++frame_count)
    {
        const bool fd = frame_count % 3 == 0;
        Le32(pcap, static_cast<uint32_t>(1000 + frame_count / 1000));
        Le32(pcap, static_cast<uint32_t>(frame_count % 1000 * 1000));
        Le32(pcap, fd ? 72 : 16);
        Le32(pcap, fd ? 72 : 16);
        const uint32_t id = static_cast<uint32_t>(frame_count % 0x7FF);
        pcap += static_cast<char>(id >> 24);
        pcap += static_cast<char>(id >> 16);
        pcap += static_cast<char>(id >> 8);
        pcap += static_cast<char>(id);
        pcap += static_cast<char>(fd ? 64 : 8); // len
        pcap.append(3, '\0');
        for (int i = 0; i < (fd ? 64 : 8); ++i)
        {
            pcap += static_cast<char>(frame_count + static_cast<std::size_t>(i));
        }
    }
    CheckSameAsParse(Scratch("blocks.pcap"), pcap, TraceFileFormat::kPcap);
}

TEST_CASE("frame cache splits a BLF between top-level objects")
{
    // > 32 MB from our writer: 128 KB stored containers whose object stream runs across container
    // ends, so a cut inside a container would lose frames; the "LOGG" header (start time) is passed
    // to every block.
    std::vector<BusMessage> frames;
    for (std::size_t n = 0; n < 750'000; ++n)
    {
        BusMessage message;
        message.ts_ns = 1'700'000'000'000'000'000 + static_cast<int64_t>(n) * 100'000;
        message.id = static_cast<uint32_t>(n % 0x7FF);
        message.iface = static_cast<uint16_t>(n % 2);
        message.flags = n % 5 == 0 ? bus_flag::kTx : 0;
        SetLength(message, 8);
        for (std::size_t i = 0; i < 8; ++i)
        {
            message.data[i] = static_cast<uint8_t>(n + i);
        }
        frames.push_back(message);
    }
    std::ostringstream out;
    WriteTraceFile(out, TraceFileFormat::kBlf, frames, [](uint16_t) { return std::string(); });
    REQUIRE(out.str().size() > (std::size_t{32} << 20));
    CheckSameAsParse(Scratch("blocks.blf"), out.str(), TraceFileFormat::kBlf);
}

TEST_CASE("frame cache prune drops the least recently opened .kfc files, keeps the newest build")
{
    const auto dir = Scratch("cache_home");
    std::filesystem::create_directories(dir);
    TestSetenv("XDG_CACHE_HOME", dir);
    const auto src_old = Scratch("old.log");
    const auto src_new = Scratch("new.log");
    Write(src_old, "(1.0) vcan0 111#01\n");
    Write(src_new, "(1.0) vcan0 222#02\n");
    const auto old_cache = FrameCachePath(src_old);
    const auto new_cache = FrameCachePath(src_new);
    {
        auto built = FrameCacheBuild(src_old, old_cache, TraceFileFormat::kCanDump);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved(); // tests reopen it from disk
    }
    std::filesystem::last_write_time(old_cache, std::filesystem::file_time_type::clock::now() - std::chrono::hours(2));
    {
        auto built = FrameCacheBuild(src_new, new_cache, TraceFileFormat::kCanDump);
        REQUIRE(built.has_value());
        FrameCacheClose(*built);
        FrameCacheWaitSaved(); // tests reopen it from disk
    }
    const auto other = old_cache.parent_path() / "notes.txt";
    const auto stale_tmp = old_cache.parent_path() / "x.kfc.1.tmp";
    Write(other, "x");
    Write(stale_tmp, "x");
    std::filesystem::last_write_time(stale_tmp, std::filesystem::file_time_type::clock::now() - std::chrono::hours(2));
    CHECK(std::filesystem::exists(old_cache));

    FrameCachePrune(old_cache.parent_path(), 1, new_cache);
    CHECK(!std::filesystem::exists(old_cache));
    CHECK(std::filesystem::exists(new_cache));
    CHECK(std::filesystem::exists(other));
    CHECK(!std::filesystem::exists(stale_tmp));
    std::filesystem::remove_all(dir);
    std::filesystem::remove(src_old);
    std::filesystem::remove(src_new);
}

// Not a test: KRAKEN_BENCH_FILE=big.log build/tests/frame_cache/frame_cache_test -tc="*bench*"
// KRAKEN_BENCH_BASELINE=1 instead measures the old path (whole file in RAM + replay_parse).
TEST_CASE("frame cache bench")
{
    const char* file = std::getenv("KRAKEN_BENCH_FILE");
    if (file == nullptr)
    {
        return;
    }
    const std::filesystem::path src = file;
    const auto format = TraceFormatFromPath(src.string()).value_or(TraceFileFormat::kVectorAsc);
    const double file_mb = static_cast<double>(std::filesystem::file_size(src)) / (1 << 20);
    auto start = std::chrono::steady_clock::now();

    if (std::getenv("KRAKEN_BENCH_BASELINE") != nullptr)
    {
        std::ifstream stream(src, std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(stream)), {});
        const double read_s = SecondsSince(start);
        const ReplayFile replay_file = ReplayParse(data, format);
        const double parse_s = SecondsSince(start) - read_s;
        const auto rows = ReplayIdRows(replay_file);
        std::printf("baseline %.0f MB: read %.2f s, parse %.2f s, id rows %.2f s, total %.2f s, %zu frames, %s\n",
                    file_mb, read_s, parse_s, SecondsSince(start) - read_s - parse_s, SecondsSince(start), replay_file.frames.size(), Mem().c_str());
        return;
    }

    const auto cache = FrameCachePath(src);
    if (!FrameCacheOpen(src, cache).has_value())
    {
        auto built = FrameCacheBuild(src, cache, format);
        REQUIRE(built.has_value());
        const double build_s = SecondsSince(start);
        FrameCacheClose(*built);
        FrameCacheWaitSaved();
        std::printf("build %.0f MB: %.2f s (%.0f MB/s), saved after %.2f s, cache %.0f MB, %s\n", file_mb, build_s, file_mb / build_s,
                    SecondsSince(start), static_cast<double>(std::filesystem::file_size(cache)) / (1 << 20), Mem().c_str());
    }
    start = std::chrono::steady_clock::now();
    auto frame_cache = FrameCacheOpen(src, cache);
    REQUIRE(frame_cache.has_value());
    std::printf("open: %.3f ms, %zu frames, %zu ids\n", SecondsSince(start) * 1e3, frame_cache->recs.size(), frame_cache->rows.size());

    // 1000 random jumps: seek to a time, read a page of 50 rows and the previous frame of each one's id.
    std::mt19937_64 rng(1);
    const int64_t t_first = frame_cache->recs.front().ts_ns;
    const int64_t t_span = frame_cache->recs.back().ts_ns - t_first;
    uint64_t sink = 0;
    start = std::chrono::steady_clock::now();
    for (int j = 0; j < 1000; ++j)
    {
        const int64_t seek_ns = t_first + static_cast<int64_t>(rng() % static_cast<uint64_t>(t_span + 1));
        const auto top = static_cast<std::size_t>(std::ranges::lower_bound(frame_cache->recs, seek_ns, {}, &FrameCacheRec::ts_ns) - frame_cache->recs.begin());
        for (std::size_t i = top; i < std::min(top + 50, frame_cache->recs.size()); ++i)
        {
            const BusMessage message = FrameCacheFrame(*frame_cache, i);
            const auto row = std::ranges::lower_bound(frame_cache->rows, std::pair{message.iface, message.id}, {},
                                                      [](const FrameCacheRow& r) { return std::pair{r.channel, r.id}; });
            const auto list = frame_cache->row_frames.subspan(row->first, row->count);
            sink += static_cast<uint64_t>(std::ranges::lower_bound(list, static_cast<uint32_t>(i)) - list.begin()) + message.data[0];
        }
    }
    const double jumps_s = SecondsSince(start);
    std::printf("jump + 50 rows with Δt: %.1f us per jump (sink %llu)\n", jumps_s * 1e3, static_cast<unsigned long long>(sink % 10));

    // Graph window: decode one id over the whole file (worst case zoomed out).
    start = std::chrono::steady_clock::now();
    const FrameCacheRow& row = frame_cache->rows.front();
    double acc = 0.0;
    for (uint64_t k = 0; k < row.count; ++k)
    {
        acc += static_cast<double>(ExtractRawSignal(FrameCacheFrame(*frame_cache, frame_cache->row_frames[row.first + k]), 0, 16, false));
    }
    std::printf("decode id 0x%X over the whole file: %llu frames in %.1f ms (acc %.0f), %s\n", row.id,
                static_cast<unsigned long long>(row.count), SecondsSince(start) * 1e3, acc / static_cast<double>(row.count), Mem().c_str());

    // The Graph search's seen-id filter when the file opens (one app frame): the row index vs every record.
    Trace view;
    TraceOpenFile(view, frame_cache->recs, frame_cache->overflow);
    start = std::chrono::steady_clock::now();
    SignalSeen by_rows;
    SignalSeenUpdate(by_rows, view, &*frame_cache);
    const double rows_s = SecondsSince(start);
    start = std::chrono::steady_clock::now();
    SignalSeen by_frames;
    SignalSeenUpdate(by_frames, view);
    std::printf("seen ids: %.3f ms from the row index, %.1f ms scanning every frame (%zu ids)\n", rows_s * 1e3,
                SecondsSince(start) * 1e3, by_rows.can.size() + by_rows.lin.size());
    CHECK(by_rows.can == by_frames.can);
    FrameCacheClose(*frame_cache);
}
