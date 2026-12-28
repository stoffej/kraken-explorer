/*

  Copyright (c) 2026 Schildkroet

  This file is part of Kraken Explorer.

  Kraken Explorer is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 2 of the License, or
  (at your option) any later version.

  Kraken Explorer is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with Kraken Explorer.  If not, see <http://www.gnu.org/licenses/>.

*/

// Recorder: arming, file naming, splitting and the structure of every part.
//
// Structure checks follow the formats themselves (Vector ASC header and footer,
// candump -L line shape, pcapng block framing with interfaces described before
// use) and the input frames. Line and block encoding is covered separately by
// trace_line_format and pcapng_format; tests/format_compat reads recorder output
// back with python-can and scapy.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "core/bus_message.h"
#include "core/trace_file_writer.h"
#include "core/trace_recorder.h"

#include <zlib.h>

namespace fs = std::filesystem;

namespace
{

constexpr int64_t kBaseNs = 1757000000000000000LL;

std::string IfaceName(uint16_t id)
{
    return std::format("can{}", id);
}

BusMessage BulkFrame(int i)
{
    BusMessage message{
        .id = static_cast<uint32_t>(0x100 + i % 0x600),
        .iface = static_cast<uint16_t>(i % 2),
        .ts_ns = kBaseNs + i * 1000000LL,
    };
    SetLength(message, 8);
    for (uint8_t k = 0; k < 8; ++k)
    {
        message.data[k] = static_cast<uint8_t>(i + k);
    }
    return message;
}

// Removed again when the test ends.
struct TempDir
{
    fs::path path;
    TempDir()
    {
        std::random_device entropy;
        path = fs::temp_directory_path() / std::format("kraken_rec_{:08x}{:08x}", entropy(), entropy());
        fs::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void Configure(Recorder& recorder, const fs::path& folder, TraceFileFormat format, int split_mb = 0)
{
    recorder.iface_name = IfaceName;
    recorder.config = RecordingConfig{
        .folder = folder.string(),
        .file_name_pattern = "rec",
        .format = format,
        .split_size_mb = split_mb,
        .stay_armed = true,
    };
}

std::vector<fs::path> FilesIn(const fs::path& folder)
{
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(folder))
    {
        if (entry.is_regular_file())
        {
            files.push_back(entry.path());
        }
    }
    std::ranges::sort(files);
    return files;
}

std::string ReadAll(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

std::vector<std::string> LinesOf(const std::string& content)
{
    std::vector<std::string> lines;
    std::istringstream stream(content);
    for (std::string line; std::getline(stream, line);)
    {
        if (!line.empty())
        {
            lines.push_back(line);
        }
    }
    return lines;
}

std::string Trimmed(const std::string& text)
{
    const auto first = text.find_first_not_of(' ');
    return first == std::string::npos ? std::string{} : text.substr(first, text.find_last_not_of(' ') - first + 1);
}

uint32_t Le32(const std::string& bytes, size_t off)
{
    return static_cast<uint32_t>(static_cast<uint8_t>(bytes[off])) | static_cast<uint32_t>(static_cast<uint8_t>(bytes[off + 1])) << 8
         | static_cast<uint32_t>(static_cast<uint8_t>(bytes[off + 2])) << 16 | static_cast<uint32_t>(static_cast<uint8_t>(bytes[off + 3])) << 24;
}

// Frame count of a Vector ASC file, or -1 if header or footer are broken.
int AscFrames(const std::string& content)
{
    const auto lines = LinesOf(content);
    if (lines.size() < 7 || !lines[0].starts_with("date ") || lines[1] != "base hex  timestamps absolute"
        || !lines[4].starts_with("Begin Triggerblock ") || Trimmed(lines[5]) != "0.000000 Start of measurement"
        || lines.back() != "End TriggerBlock")
    {
        return -1;
    }
    return static_cast<int>(lines.size()) - 7;
}

// Frame count of a candump -L file, or -1 if any line has the wrong shape.
int CandumpFrames(const std::string& content)
{
    static const std::regex kShape(R"(^\(\d+\.\d{6}\) can[01] [0-9A-F]{3}#[0-9A-F]{16}$)");
    const auto lines = LinesOf(content);
    for (const auto& line : lines)
    {
        if (!std::regex_match(line, kShape))
        {
            return -1;
        }
    }
    return static_cast<int>(lines.size());
}

// Enhanced packet count of a pcapng file, or -1 for broken block framing, a
// missing section header, or a packet whose interface was not described first.
int PcapngFrames(const std::string& content)
{
    if (content.size() < 12 || Le32(content, 0) != 0x0A0D0D0A)
    {
        return -1;
    }
    size_t pos = 0;
    uint32_t interfaces = 0;
    int packets = 0;
    while (pos < content.size())
    {
        if (pos + 12 > content.size())
        {
            return -1;
        }
        const uint32_t type = Le32(content, pos);
        const uint32_t length = Le32(content, pos + 4);
        if (length < 12 || length % 4 != 0 || pos + length > content.size() || Le32(content, pos + length - 4) != length)
        {
            return -1;
        }
        if (type == 1)
        {
            ++interfaces;
        }
        else if (type == 6)
        {
            if (Le32(content, pos + 8) >= interfaces)
            {
                return -1;
            }
            ++packets;
        }
        pos += length;
    }
    return packets;
}

// Records of our MF4 layout; -1 unless finalized (a clean stop finalizes) and the DT block, the
// file's last, holds exactly its stated records.
int Mf4Frames(const std::string& content)
{
    const std::size_t dt_offset = content.rfind("##DT");
    if (!content.starts_with("MDF     ") || dt_offset == std::string::npos || dt_offset + 24 > content.size())
    {
        return -1;
    }
    const uint64_t length = Le32(content, dt_offset + 8) | uint64_t{Le32(content, dt_offset + 12)} << 32;
    return length == content.size() - dt_offset && (length - 24) % kMdfRecordSize == 0
        ? static_cast<int>((length - 24) / kMdfRecordSize) : -1;
}

// Objects in a BLF file's containers (zlib or stored; an object may straddle two), or -1 unless
// the header's file size and object count match what is there.
int BlfFrames(const std::string& content)
{
    if (content.size() < kBlfHeaderSize || !content.starts_with("LOGG") || Le32(content, 16) != content.size()
        || Le32(content, 20) != 0)
    {
        return -1;
    }
    std::string objects;
    for (std::size_t pos = kBlfHeaderSize; pos < content.size();)
    {
        if (pos + 32 > content.size() || content.compare(pos, 4, "LOBJ") != 0 || Le32(content, pos + 12) != 10)
        {
            return -1;
        }
        const uint32_t size = Le32(content, pos + 8);
        std::string inner(Le32(content, pos + 24), '\0');
        uLongf inner_size = inner.size();
        if ((Le32(content, pos + 16) & 0xffff) == 0)
        {
            inner = content.substr(pos + 32, size - 32);
        }
        else if (uncompress(reinterpret_cast<Bytef*>(inner.data()), &inner_size,
                            reinterpret_cast<const Bytef*>(content.data() + pos + 32), size - 32) != Z_OK)
        {
            return -1;
        }
        objects += inner;
        pos += size + size % 4;
    }
    int count = 0;
    for (std::size_t at = 0; at < objects.size(); at += Le32(objects, at + 8) + Le32(objects, at + 8) % 4)
    {
        if (at + 16 > objects.size() || objects.compare(at, 4, "LOBJ") != 0)
        {
            return -1;
        }
        ++count;
    }
    return count == static_cast<int>(Le32(content, 32)) ? count : -1;
}

int FramesIn(TraceFileFormat format, const std::string& content)
{
    switch (format)
    {
        case TraceFileFormat::kVectorAsc: return AscFrames(content);
        case TraceFileFormat::kPcapNg:    return PcapngFrames(content);
        case TraceFileFormat::kVectorMdf: return Mf4Frames(content);
        case TraceFileFormat::kBlf:       return BlfFrames(content);
        default:                         return CandumpFrames(content);
    }
}

constexpr TraceFileFormat kRecordable[] = {TraceFileFormat::kVectorAsc, TraceFileFormat::kCanDump, TraceFileFormat::kPcapNg,
                                          TraceFileFormat::kVectorMdf, TraceFileFormat::kBlf};

}

TEST_CASE("recorder_file_name")
{
    struct Row
    {
        const char* name;
        const char* pattern;
        TraceFileFormat format;
        int split_mb;
        int index;
        const char* expected;
    };
    constexpr Row kRows[] = {
        {"date and time", "trace_{date}_{time}", TraceFileFormat::kVectorAsc, 0, 1, "trace_20260913_140509.asc"},
        {"split adds index", "trace_{date}_{time}", TraceFileFormat::kVectorAsc, 100, 2, "trace_20260913_140509_002.asc"},
        {"explicit index", "run_{index}", TraceFileFormat::kCanDump, 100, 12, "run_012.candump"},
        {"path separators", "a/b\\c", TraceFileFormat::kPcapNg, 0, 1, "a_b_c.pcapng"},
        {"empty pattern", "", TraceFileFormat::kVectorAsc, 0, 1, "trace_20260913_140509.asc"},
    };

    using namespace std::chrono;
    const local_seconds start = local_days{2026y / 9 / 13} + 14h + 5min + 9s;
    for (const Row& row : kRows)
    {
        CAPTURE(row.name);
        const RecordingConfig cfg{.file_name_pattern = row.pattern, .format = row.format, .split_size_mb = row.split_mb};
        CHECK(RecorderFileName(cfg, start, row.index) == row.expected);
    }
}

TEST_CASE("records only while measuring")
{
    TempDir dir;
    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kCanDump);

    RecorderSetArmed(recorder, true, false);
    CHECK(recorder.armed);
    CHECK(!recorder.recording);
    for (int i = 0; i < 5; ++i)
    {
        RecorderEnqueue(recorder, BulkFrame(i));   // armed, but no measurement yet
    }

    RecorderMeasurementStarting(recorder);
    CHECK(recorder.recording);
    for (int i = 5; i < 8; ++i)
    {
        RecorderRxConsumer(&recorder, BulkFrame(i));
    }
    RecorderMeasurementStopped(recorder);
    CHECK(!recorder.recording);

    // Frames after stopping are ignored as well.
    RecorderEnqueue(recorder, BulkFrame(8));

    CHECK(recorder.frames_written == 3);
    const auto files = FilesIn(dir.path);
    REQUIRE(files.size() == 1);
    const std::string content = ReadAll(files[0]);
    CHECK(CandumpFrames(content) == 3);
    CHECK(content.starts_with("(1757000000.005000) can1 105#"));
}

TEST_CASE("arming during a measurement starts immediately")
{
    TempDir dir;
    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kCanDump);

    RecorderSetArmed(recorder, true, true);
    CHECK(recorder.recording);
    RecorderEnqueue(recorder, BulkFrame(0));
    RecorderDrain(recorder);

    // Disarming stops and finishes the file.
    RecorderSetArmed(recorder, false, true);
    CHECK(!recorder.recording);
    CHECK(recorder.frames_written == 1);
    const auto files = FilesIn(dir.path);
    REQUIRE(files.size() == 1);
    CHECK(CandumpFrames(ReadAll(files[0])) == 1);
}

TEST_CASE("empty recording is valid")
{
    for (const TraceFileFormat fmt : kRecordable)
    {
        CAPTURE(TraceFormatName(fmt));
        TempDir dir;
        Recorder recorder;
        Configure(recorder, dir.path, fmt);
        RecorderSetArmed(recorder, true, false);
        RecorderMeasurementStarting(recorder);
        RecorderMeasurementStopped(recorder);

        const auto files = FilesIn(dir.path);
        REQUIRE(files.size() == 1);
        CHECK(FramesIn(fmt, ReadAll(files[0])) == 0);
    }
}

TEST_CASE("splits into valid parts")
{
    constexpr int kFrameCount = 30000;
    constexpr int64_t kSplitBytes = 1024 * 1024;

    for (const TraceFileFormat fmt : kRecordable)
    {
        CAPTURE(TraceFormatName(fmt));
        TempDir dir;
        Recorder recorder;
        Configure(recorder, dir.path, fmt, 1);
        RecorderSetArmed(recorder, true, false);
        RecorderMeasurementStarting(recorder);
        const int frame_count = fmt == TraceFileFormat::kBlf ? 5 * kFrameCount : kFrameCount; // ~6x smaller
        for (int i = 0; i < frame_count; ++i)
        {
            RecorderEnqueue(recorder, BulkFrame(i));
            if (i % 5000 == 4999)
            {
                RecorderDrain(recorder);   // split across drain batches as well as within one
            }
        }
        RecorderMeasurementStopped(recorder);
        CHECK(recorder.frames_written == frame_count);

        const auto files = FilesIn(dir.path);
        REQUIRE(files.size() >= 2);
        CHECK(files[0].stem() == "rec_001");

        int total = 0;
        for (const auto& path : files)
        {
            CAPTURE(path.string());
            const std::string content = ReadAll(path);
            // A part may overshoot the limit by the one record that crossed it plus the footer;
            // BLF by the container that crossed it.
            CHECK(static_cast<int64_t>(content.size()) <= kSplitBytes + (fmt == TraceFileFormat::kBlf ? kBlfContainerMax : 256));

            const int frames = FramesIn(fmt, content);
            CHECK(frames > 0);
            total += frames;

            if (fmt == TraceFileFormat::kVectorAsc)
            {
                // Every part is a complete trace whose times start at its own first frame.
                CHECK(Trimmed(LinesOf(content).at(6)).starts_with("0.000000 "));
            }
        }
        CHECK(total == frame_count);
    }
}

TEST_CASE("never overwrites")
{
    TempDir dir;
    std::ofstream(dir.path / "rec.candump", std::ios::binary) << "keep\n";

    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kCanDump);
    RecorderSetArmed(recorder, true, false);
    RecorderMeasurementStarting(recorder);
    RecorderEnqueue(recorder, BulkFrame(0));
    RecorderMeasurementStopped(recorder);

    CHECK(ReadAll(dir.path / "rec.candump") == "keep\n");
    CHECK(CandumpFrames(ReadAll(dir.path / "rec_2.candump")) == 1);
}

TEST_CASE("stay armed")
{
    TempDir dir;
    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kCanDump);

    RecorderSetArmed(recorder, true, false);
    RecorderMeasurementStarting(recorder);
    RecorderMeasurementStopped(recorder);
    CHECK(recorder.armed);

    RecorderMeasurementStarting(recorder);
    CHECK(recorder.recording);
    recorder.config.stay_armed = false;
    RecorderMeasurementStopped(recorder);
    CHECK(!recorder.armed);

    // Each measurement produced its own file.
    CHECK(FilesIn(dir.path).size() == 2);
}

TEST_CASE("MF4 recording is unfinalized while it runs, finalized at the end")
{
    TempDir dir;
    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kVectorMdf);
    RecorderSetArmed(recorder, true, false);
    RecorderMeasurementStarting(recorder);
    for (int i = 0; i < 100; ++i)
    {
        RecorderEnqueue(recorder, BulkFrame(i));
    }
    RecorderDrain(recorder);

    // What a crash now would leave: "UnFinMF ", the DT length open, the records so far after it.
    const auto files = FilesIn(dir.path);
    REQUIRE(files.size() == 1);
    std::string open = ReadAll(files[0]);
    CHECK(open.starts_with("UnFinMF "));
    CHECK(Le32(open, 60) % 0x10000 == kMdfUnfinFlags);
    const std::size_t dt_offset = open.rfind("##DT");
    REQUIRE(dt_offset != std::string::npos);
    CHECK(Le32(open, dt_offset + 8) == 24);
    CHECK((open.size() - dt_offset - 24) % kMdfRecordSize == 0);
    CHECK(open.size() - dt_offset - 24 > 0);

    RecorderMeasurementStopped(recorder);
    CHECK(Mf4Frames(ReadAll(files[0])) == 100);
}

TEST_CASE("BLF recording is compressed, and readable after every drain")
{
    TempDir dir;
    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kBlf);
    RecorderSetArmed(recorder, true, false);
    RecorderMeasurementStarting(recorder);
    for (int i = 0; i < 20000; ++i)
    {
        RecorderEnqueue(recorder, BulkFrame(i));
    }
    RecorderDrain(recorder);

    // What a crash now would leave: the header of an empty file, then whole containers.
    const auto files = FilesIn(dir.path);
    REQUIRE(files.size() == 1);
    const std::string open = ReadAll(files[0]);
    CHECK(open.starts_with("LOGG"));
    CHECK(Le32(open, 32) == 0);
    CHECK(open.size() > kBlfHeaderSize);

    RecorderMeasurementStopped(recorder);
    const std::string done = ReadAll(files[0]);
    CHECK(BlfFrames(done) == 20000);
    // The same frames exported uncompressed (each CAN object is 48 bytes).
    CHECK(done.size() * 3 < std::size_t{20000} * 48);
}

TEST_CASE("unusable folder disarms")
{
    TempDir dir;
    std::ofstream(dir.path / "not_a_folder") << "";

    Recorder recorder;
    Configure(recorder, dir.path / "not_a_folder" / "sub", TraceFileFormat::kCanDump);
    RecorderSetArmed(recorder, true, false);
    RecorderMeasurementStarting(recorder);

    CHECK(!recorder.recording);
    CHECK(!recorder.armed);
}

TEST_CASE("unsupported format disarms")
{
    TempDir dir;
    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kPcap);
    RecorderSetArmed(recorder, true, false);
    RecorderMeasurementStarting(recorder);

    CHECK(!recorder.recording);
    CHECK(!recorder.armed);
    CHECK(FilesIn(dir.path).empty());
}

// RX threads of several interfaces queue interleaved and a little late relative to each other
// (up to 1.66 ms seen, T87b a1 F6): a later drain batch can hold an older frame. The drain keeps
// the newest Recorder::kReorderWindow queued, so the file stays in time order.
TEST_CASE("ASC recording of frames queued out of order across drains is time-ordered")
{
    TempDir dir;
    Recorder recorder;
    Configure(recorder, dir.path, TraceFileFormat::kVectorAsc);
    RecorderSetArmed(recorder, true, true);
    for (const int i : {3, 1, 2})
    {
        RecorderEnqueue(recorder, BulkFrame(i));
    }
    RecorderDrain(recorder);                    // all within 50 ms of the newest: nothing written yet
    RecorderEnqueue(recorder, BulkFrame(0));   // 1 ms older than everything queued so far
    RecorderEnqueue(recorder, BulkFrame(100));
    RecorderDrain(recorder);                    // 0..3 ms are older than 100 - 50 ms: written, sorted
    CHECK(recorder.frames_written == 4);
    RecorderSetArmed(recorder, false, true);   // the end of the recording flushes the rest

    const auto files = FilesIn(dir.path);
    REQUIRE(files.size() == 1);
    const auto lines = LinesOf(ReadAll(files[0]));
    REQUIRE(AscFrames(ReadAll(files[0])) == 5);
    std::vector<std::string> times;
    for (std::size_t i = 6; i < lines.size() - 1; ++i)
    {
        times.push_back(Trimmed(lines[i]).substr(0, Trimmed(lines[i]).find(' ')));
    }
    CHECK(times == std::vector<std::string>{"0.000000", "0.001000", "0.002000", "0.003000", "0.100000"});
}

TEST_CASE("an aborted start (no interface opened) leaves no file and keeps the arming")
{
    for (const TraceFileFormat fmt : kRecordable)
    {
        CAPTURE(TraceFormatName(fmt));
        TempDir dir;
        Recorder recorder;
        Configure(recorder, dir.path, fmt);
        recorder.config.stay_armed = false; // a stop would disarm: an abort must not
        RecorderSetArmed(recorder, true, false);
        RecorderMeasurementStarting(recorder);
        REQUIRE(recorder.recording);
        REQUIRE(FilesIn(dir.path).size() == 1);
        RecorderMeasurementAborted(recorder);
        CHECK_FALSE(recorder.recording);
        CHECK(recorder.armed);
        CHECK(FilesIn(dir.path).empty());

        // The next real start records as usual.
        RecorderMeasurementStarting(recorder);
        RecorderRxConsumer(&recorder, BulkFrame(0));
        RecorderMeasurementStopped(recorder);
        REQUIRE(FilesIn(dir.path).size() == 1);
        CHECK(FramesIn(fmt, ReadAll(FilesIn(dir.path)[0])) == 1);
    }
}
