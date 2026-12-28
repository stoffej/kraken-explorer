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

#include "ui/frame_cache.h"

#include "core/platform.h"
#include "core/setup.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <atomic>
#include <future>
#include <memory>
#include <numeric>
#include <optional>
#include <thread>

namespace
{

constexpr std::size_t kBlockSize = std::size_t{1} << 20; // 16 MB: 1.05 s per warm 2 GB, 1 MB: 0.92 s (a block's frames stay in cache)

int64_t MtimeNs(const std::filesystem::path& p, std::error_code& ec)
{
    const auto write_time = std::filesystem::last_write_time(p, ec);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(write_time.time_since_epoch()).count();
}

uint64_t Align8(uint64_t value) { return (value + 7) & ~uint64_t{7}; }

uint64_t RowKey(const FrameCacheRec& frame_cache_rec)
{
    const uint32_t id = frame_cache_rec.errors != 0 ? kReplayErrorId : frame_cache_rec.id;
    return (uint64_t{frame_cache_rec.iface} << 32) | id;
}

// RowKey -> row number, open addressing with linear probes: a per-frame std::unordered_map lookup
// was a third of a warm build. Keys never equal `empty` (iface is 16 bits).
struct RowIndex
{
    static constexpr uint64_t kEmpty = UINT64_MAX;
    std::vector<uint64_t> keys = std::vector<uint64_t>(64, kEmpty);
    std::vector<uint32_t> vals = std::vector<uint32_t>(64);
    std::size_t size = 0;

    // key's row, or `fresh` stored for it (second = true) when key is new.
    std::pair<uint32_t, bool> Emplace(uint64_t key, uint32_t fresh)
    {
        const std::size_t mask = keys.size() - 1;
        for (std::size_t i = ((key * 0x9E3779B97F4A7C15ull) >> 40) & mask;; i = (i + 1) & mask)
        {
            if (keys[i] == key)
            {
                return {vals[i], false};
            }
            if (keys[i] == kEmpty)
            {
                if (2 * (size + 1) > keys.size())
                {
                    Grow();
                    return Emplace(key, fresh);
                }
                keys[i] = key;
                vals[i] = fresh;
                ++size;
                return {fresh, true};
            }
        }
    }
    void Grow()
    {
        RowIndex big;
        big.keys.assign(keys.size() * 2, kEmpty);
        big.vals.resize(keys.size() * 2);
        for (std::size_t i = 0; i < keys.size(); ++i)
        {
            if (keys[i] != kEmpty)
            {
                big.Emplace(keys[i], vals[i]);
            }
        }
        *this = std::move(big);
    }
    void Clear()
    {
        std::ranges::fill(keys, kEmpty);
        size = 0;
    }
};

// One parse worker's block: parsed, then encoded to records with the block's own channel numbers,
// payload indices and rows, so the main thread only renumbers and writes. Reused block after block.
struct BuildSlot
{
    ReplayFile f;
    std::vector<FrameCacheRec> recs;
    std::vector<FrameCachePayload> payloads; // of the recs with len > 8, indexed from 0
    std::vector<FrameCacheRow> rows;         // channel = the block's channel index
    RowIndex index;
    bool sorted = true;
    std::byte* write_to = nullptr; // set by the main thread: where recs go in the output mapping
};

// Copies a block's records to their place in the output (on the slot's worker, in parallel).
void WriteBlock(BuildSlot& build_slot)
{
    if (build_slot.write_to != nullptr)
    {
        std::memcpy(build_slot.write_to, build_slot.recs.data(), build_slot.recs.size() * sizeof(FrameCacheRec));
        build_slot.write_to = nullptr;
    }
}

void EncodeBlock(BuildSlot& build_slot)
{
    build_slot.recs.clear();
    build_slot.payloads.clear();
    build_slot.rows.clear();
    build_slot.index.Clear();
    build_slot.sorted = true;
    build_slot.recs.reserve(build_slot.f.frames.size());
    int64_t last = INT64_MIN;
    for (const BusMessage& message : build_slot.f.frames)
    {
        const FrameCacheRec& rec = build_slot.recs.emplace_back(FrameCacheEncode(message, static_cast<uint32_t>(build_slot.payloads.size())));
        if (message.len > 8)
        {
            build_slot.payloads.push_back(message.data);
        }
        const auto [row_index, added] = build_slot.index.Emplace(RowKey(rec), static_cast<uint32_t>(build_slot.rows.size()));
        if (added)
        {
            build_slot.rows.push_back({.id = static_cast<uint32_t>(RowKey(rec)), .channel = rec.iface,
                              .extended = static_cast<uint8_t>(HasFlag(message, bus_flag::kExtended))});
        }
        ++build_slot.rows[row_index].count;
        build_slot.rows[row_index].dirs |= HasFlag(message, bus_flag::kTx) ? 2 : 1;
        build_slot.sorted = build_slot.sorted && message.ts_ns >= last;
        last = message.ts_ns;
    }
}

// A mapping of a whole file, unmapped on scope exit.
struct Mapping
{
    void* p = nullptr;
    std::size_t size = 0;
    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() { FileUnmap(p, size); }
};

bool MapFile(Mapping& mapping, PlatformFile file, std::size_t size, bool write)
{
    mapping.size = size;
    mapping.p = FileMap(file, size, write);
    return mapping.p != nullptr;
}

// A file closed on scope exit.
struct File
{
    PlatformFile f = kPlatformNoFile;
    explicit File(PlatformFile file) : f(file) {}
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { FileClose(f); }
};

void GrowMapClosePtr(GrowMap* grow_map) { GrowMapClose(*grow_map); }

// tmp becomes cache. A cache that is still mapped (the same log open in another tab or instance)
// cannot be replaced on Windows, only renamed: it is moved aside as a .tmp, which
// FrameCachePrune removes once nobody maps it. Each gets its own name: an earlier one may still
// be mapped. A few retries, for a virus scanner holding the new file for a moment.
bool ReplaceCache(const std::filesystem::path& tmp, const std::filesystem::path& cache)
{
    static std::atomic<unsigned> moved_aside{0};
    std::error_code ec;
    std::filesystem::rename(tmp, cache, ec);
    for (int attempt = 0; ec && attempt < 5; ++attempt)
    {
        std::filesystem::rename(cache, cache.string() + std::format(".{}.{}.old.tmp", PlatformPid(), moved_aside++), ec);
        std::filesystem::rename(tmp, cache, ec);
        if (ec)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    return !ec;
}

uint32_t U32At(std::string_view buffer, std::size_t off, bool big_endian)
{
    const auto* bytes = reinterpret_cast<const uint8_t*>(buffer.data() + off);
    return big_endian ? (uint32_t{bytes[0]} << 24 | uint32_t{bytes[1]} << 16 | uint32_t{bytes[2]} << 8 | bytes[3])
                      : (uint32_t{bytes[3]} << 24 | uint32_t{bytes[2]} << 16 | uint32_t{bytes[1]} << 8 | bytes[0]);
}

// Bytes of the pcap record at off (16-byte record header, incl_len at +8); 0 at the end or on a
// truncated record.
std::size_t PcapRecordSize(std::string_view all, std::size_t off, bool big_endian)
{
    if (all.size() - off < 16)
    {
        return 0;
    }
    const std::size_t record_size = 16 + U32At(all, off + 8, big_endian);
    return record_size <= all.size() - off ? record_size : 0;
}

// Bytes of the top-level BLF object at off, padding included (as ParseBlf steps); 0 when off is
// not at an "LOBJ" or the object is cut off.
std::size_t BlfObjectSize(std::string_view all, std::size_t off)
{
    if (all.size() - off < 16 || all.substr(off, 4) != "LOBJ")
    {
        return 0;
    }
    const std::size_t size = U32At(all, off + 8, false);
    if (size < 16 || size > all.size() - off)
    {
        return 0;
    }
    return std::min(size + size % 4, all.size() - off);
}

// The blocks a file is parsed (and hashed) in: text logs without header state split at line ends
// after every kBlockSize bytes; pcap and BLF split between records (top-level objects: a BLF
// container stays whole, an object its stream continues in the next container is parsed from the
// two blocks' ReplayFile::blf_tail/blf_head) after every kBlockSize bytes, the first block holding
// the file header that every block's parse gets (ReplayHeaderSize). TRC (its header defines the
// columns), pcapng (interface blocks anywhere) and MF4 are one block.
// ponytail: one block holds every frame of a pcapng/TRC/MF4 in RAM; pcapng could split between
// blocks with the SHB + IDBs seen so far passed along as its header.
std::vector<std::string_view> SplitBlocks(std::string_view all, TraceFileFormat format)
{
    const bool by_lines = format == TraceFileFormat::kCanDump || format == TraceFileFormat::kVectorAsc;
    const bool by_records = format == TraceFileFormat::kPcap || format == TraceFileFormat::kBlf;
    const bool big_endian = format == TraceFileFormat::kPcap && !all.empty() && static_cast<uint8_t>(all[0]) == 0xA1;
    std::size_t record = by_records ? ReplayHeaderSize(all, format) : 0; // the record walk: next record boundary
    std::vector<std::string_view> blocks;
    for (std::size_t pos = 0; pos < all.size();)
    {
        std::size_t end = all.size();
        if (by_lines && all.size() - pos > kBlockSize)
        {
            end = all.find('\n', pos + kBlockSize);
            end = end == std::string_view::npos ? all.size() : end + 1;
        }
        else if (by_records && all.size() - pos > kBlockSize)
        {
            // Records are walked header by header (no sync marker to seek to); a bad record ends
            // the walk and the rest is one block, parsed as before.
            while (record < pos + kBlockSize)
            {
                const std::size_t record_size = format == TraceFileFormat::kPcap ? PcapRecordSize(all, record, big_endian)
                                                                      : BlfObjectSize(all, record);
                if (record_size == 0)
                {
                    record = all.size();
                    break;
                }
                record += record_size;
            }
            end = record;
        }
        blocks.push_back(all.substr(pos, end - pos));
        pos = end;
    }
    return blocks;
}

// Four independent lanes of 8 bytes (one multiply chain was latency-bound at ~2 GB/s and took a
// quarter of a warm build), tail bytes folded in. Not cryptographic, only detects a changed log.
uint64_t BlockHash(std::string_view block)
{
    constexpr uint64_t k_ = 0xBF58476D1CE4E5B9ull;
    uint64_t lane[4] = {0x9E3779B97F4A7C15ull ^ block.size(), 0xD1B54A32D192ED03ull, 0x8CB92BA72F3D8DD7ull, 0xA0761D6478BD642Full};
    const char* cursor = block.data();
    std::size_t remaining = block.size();
    for (; remaining >= 32; remaining -= 32, cursor += 32)
    {
        uint64_t words[4];
        std::memcpy(words, cursor, 32);
        for (int i = 0; i < 4; ++i)
        {
            lane[i] = (lane[i] ^ words[i]) * k_;
            lane[i] ^= lane[i] >> 31;
        }
    }
    uint64_t tail[4] = {};
    std::memcpy(tail, cursor, remaining);
    uint64_t hash = 0;
    for (int i = 0; i < 4; ++i)
    {
        hash = (hash ^ ((lane[i] ^ tail[i]) * k_)) * 0x94D049BB133111EBull;
        hash ^= hash >> 29;
    }
    return hash;
}

// The content hash: the blocks' hashes combined in order (FNV-1a over them). The build hashes each
// block in its parse worker while the bytes are in cache, so the file is read once.
uint64_t CombineHashes(std::span<const uint64_t> parts)
{
    uint64_t hash = 1469598103934665603ull;
    for (const uint64_t part : parts)
    {
        hash = (hash ^ part) * 1099511628211ull;
    }
    return hash;
}

// Hash of a whole file's content (mmap'ed), as the build stored it (blocks hashed on up to 8 threads).
std::optional<uint64_t> FileHash(const std::filesystem::path& p, uint64_t size)
{
    const TraceFileFormat format = TraceFormatFromPath(p.string()).value_or(TraceFileFormat::kVectorAsc); // as the loader builds
    const File file(FileOpen(p, FileMode::kRead));
    Mapping mapping;
    if (file.f == kPlatformNoFile || !MapFile(mapping, file.f, size, false))
    {
        return std::nullopt;
    }
    const std::vector<std::string_view> blocks = SplitBlocks({static_cast<const char*>(mapping.p), size}, format);
    std::vector<uint64_t> parts(blocks.size());
    std::atomic<std::size_t> next{0};
    {
        std::vector<std::jthread> pool;
        for (std::size_t t = 0; t < std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 8); ++t)
        {
            pool.emplace_back([&]
            {
                for (std::size_t i; (i = next++) < parts.size();)
                {
                    parts[i] = BlockHash(blocks[i]);
                }
            });
        }
    } // joined
    return CombineHashes(parts);
}

// c's spans into its mapping, as laid out by h.
void SetViews(FrameCache& cache, const FrameCacheHeader& frame_cache_header)
{
    const auto* base = static_cast<const std::byte*>(cache.map);
    cache.recs = {reinterpret_cast<const FrameCacheRec*>(base + frame_cache_header.frames_off), frame_cache_header.frame_count};
    cache.overflow = {reinterpret_cast<const FrameCachePayload*>(base + frame_cache_header.overflow_off), frame_cache_header.overflow_count};
    cache.rows = {reinterpret_cast<const FrameCacheRow*>(base + frame_cache_header.rows_off), frame_cache_header.row_count};
    cache.row_frames = {reinterpret_cast<const uint32_t*>(base + frame_cache_header.row_frames_off), frame_cache_header.frame_count};
    std::string_view names(reinterpret_cast<const char*>(base + frame_cache_header.channels_off), frame_cache_header.channels_size);
    while (!names.empty())
    {
        const auto newline_pos = names.find('\n');
        cache.channels.emplace_back(names.substr(0, newline_pos));
        names = newline_pos == std::string_view::npos ? std::string_view{} : names.substr(newline_pos + 1);
    }
}

std::atomic<int> g_saving{0}; // background saves in flight

// Copies the in-memory cache (memfd) to tmp, then renames it to cache. Detached: the build has
// returned and the app already shows the file. An exit mid-save leaves a .tmp that
// FrameCachePrune removes; the next open builds again.
void SaveInBackground(PlatformFile memfd, uint64_t size, std::filesystem::path tmp, std::filesystem::path cache)
{
    const PlatformFile file = FileDup(memfd);
    if (file == kPlatformNoFile)
    {
        return;
    }
    ++g_saving;
    std::thread([file, size, tmp = std::move(tmp), cache = std::move(cache)]
    {
        const bool ok = FileCopyTo(file, size, tmp);
        FileClose(file);
        if (ok && ReplaceCache(tmp, cache))
        {
            FrameCachePrune(cache.parent_path(), kFrameCacheMaxBytes, cache);
        }
        else
        {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
        }
        if (--g_saving == 0)
        {
            g_saving.notify_all();
        }
    }).detach();
}

} // namespace

void FrameCacheWaitSaved()
{
    for (int n; (n = g_saving.load()) != 0;)
    {
        g_saving.wait(n);
    }
}

std::filesystem::path FrameCachePath(const std::filesystem::path& src)
{
    // One cache per file: a changed file (size, mtime in the header) rebuilds it in place.
    std::error_code ec;
    const std::string key = std::filesystem::weakly_canonical(src, ec).string();
    std::filesystem::path dir = PlatformCacheDir();
    if (dir.empty())
    {
        dir = std::filesystem::temp_directory_path();
    }
    return dir / "kraken-explorer" / std::format("{:016x}.kfc", std::hash<std::string>{}(key));
}

std::expected<FrameCache, std::string> FrameCacheOpen(const std::filesystem::path& src, const std::filesystem::path& cache)
{
    std::error_code ec;
    const uint64_t src_size = std::filesystem::file_size(src, ec);
    const int64_t src_mtime = MtimeNs(src, ec);
    if (ec)
    {
        return std::unexpected("Cannot stat " + src.string());
    }
    File file(FileOpen(cache, FileMode::kReadWrite)); // read-write to note a touched source's new mtime
    if (file.f == kPlatformNoFile)
    {
        file.f = FileOpen(cache, FileMode::kRead);
    }
    FrameCacheHeader frame_cache_header;
    if (file.f == kPlatformNoFile || !FileReadAt(file.f, &frame_cache_header, sizeof frame_cache_header, 0))
    {
        return std::unexpected("No cache");
    }
    const FrameCacheHeader want;
    const uint64_t size = std::filesystem::file_size(cache, ec);
    if (std::memcmp(frame_cache_header.magic, want.magic, sizeof frame_cache_header.magic) != 0 || frame_cache_header.version != want.version || frame_cache_header.msg_size != want.msg_size)
    {
        return std::unexpected("Old cache"); // another format version: rebuilt, but the file did not change
    }
    const bool valid = frame_cache_header.src_size == src_size && !ec && frame_cache_header.channels_off + frame_cache_header.channels_size <= size;
    bool fresh = valid && frame_cache_header.src_mtime == src_mtime;
    if (valid && !fresh && FileHash(src, src_size) == frame_cache_header.src_hash)
    {
        fresh = true; // touched, same content
        frame_cache_header.src_mtime = src_mtime;
        FileWriteAt(file.f, &frame_cache_header, sizeof frame_cache_header, 0); // best effort: a read-only cache just hashes again next time
    }
    FrameCache c;
    c.map_size = size;
    if (!fresh)
    {
        return std::unexpected("Stale cache");
    }
    c.map = FileMap(file.f, size, false); // the mapping keeps the file
    if (c.map == nullptr)
    {
        return std::unexpected("Cannot map cache");
    }
    std::filesystem::last_write_time(cache, std::filesystem::file_time_type::clock::now(), ec); // LRU mark for FrameCachePrune
    SetViews(c, frame_cache_header);
    return c;
}

std::expected<FrameCache, std::string> FrameCacheBuild(const std::filesystem::path& src, const std::filesystem::path& cache,
                                                         TraceFileFormat format, const ReplayParseProgress& progress)
{
    std::error_code ec;
    FrameCacheHeader frame_cache_header;
    frame_cache_header.src_size = std::filesystem::file_size(src, ec);
    frame_cache_header.src_mtime = MtimeNs(src, ec);
    const File file(FileOpen(src, FileMode::kRead));
    Mapping data;
    if (ec || file.f == kPlatformNoFile || !MapFile(data, file.f, frame_cache_header.src_size, false))
    {
        return std::unexpected("Cannot open file.");
    }
    MemSequential(data.p, data.size);

    std::filesystem::create_directories(cache.parent_path(), ec);
    static std::atomic<unsigned> build_seq{0}; // two builds of one file in this process (load + convert) must not share a tmp
    const std::filesystem::path tmp = cache.string() + std::format(".{}.{}.tmp", PlatformPid(), build_seq++);
    // Declared before the files and mappings: Windows cannot remove a file that is open or mapped.
    struct Remove
    {
        const std::filesystem::path& p;
        bool keep = false;
        ~Remove()
        {
            if (!keep)
            {
                std::error_code e;
                std::filesystem::remove(p, e);
            }
        }
    } remove_tmp{tmp};
    // In memory when the cache (about 0.8 x a candump, less for binary formats) fits in half the
    // free RAM: the disk then only has to keep up in the background. Windows has no growable RAM
    // file and does not throttle writes through a mapping, so it always builds in tmp.
    File out(frame_cache_header.src_size < PlatformAvailableRam() / 2 ? FileRam() : kPlatformNoFile);
    const bool in_ram = out.f != kPlatformNoFile;
    if (!in_ram)
    {
        out.f = FileOpen(tmp, FileMode::kCreate);
    }
    if (out.f == kPlatformNoFile)
    {
        return std::unexpected("Cannot write " + tmp.string());
    }
    // Payloads longer than 8 bytes go to a second temporary file while the record count is still
    // unknown, and are copied after the records once it is (nothing for a classic CAN log).
    const std::filesystem::path tmp_overflow = std::filesystem::path(tmp).replace_extension(".ovf.tmp"); // pruned like tmp
    Remove remove_overflow{tmp_overflow};
    std::unique_ptr<FILE, int (*)(FILE*)> overflow(std::fopen(tmp_overflow.string().c_str(), "w+b"), &std::fclose);
    if (!overflow)
    {
        return std::unexpected("Cannot write " + tmp_overflow.string());
    }
    std::setvbuf(overflow.get(), nullptr, _IOFBF, std::size_t{1} << 20);

    // Pass 1: parse and encode blocks on worker threads, append them in file order.
    frame_cache_header.frames_off = 4096;
    std::vector<std::string> channels;
    std::vector<FrameCacheRow> rows;
    RowIndex row_of;
    bool sorted = true;
    int64_t last_ts = INT64_MIN;
    const std::string_view all(static_cast<const char*>(data.p), data.size);
    const std::vector<std::string_view> blocks = SplitBlocks(all, format);
    const std::string_view header = all.substr(0, ReplayHeaderSize(all, format)); // in blocks[0], which is parsed without it
    std::vector<uint64_t> hashes(blocks.size());
    // A sliding window of `threads` blocks in flight: as soon as the oldest is appended, its slot
    // parses the block `threads` further on (bounds the frames held in RAM, no wave barrier).
    const std::size_t threads = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 16); // flat beyond 12 (memory bound)
    std::size_t parsed_bytes = 0;
    std::vector<BuildSlot> slots(threads);
    std::vector<uint16_t> to_global;
    // The records go straight into the output through one mapping reserved far beyond any cache
    // (address space only), grown on disk as blocks come in: the workers copy their own records,
    // so the main thread no longer writes 1.5 GB per 2 GB of log through stdio.
    GrowMap out_map;
    if (!GrowMapOpen(out_map, out.f, std::size_t{1} << 40, in_ram))
    {
        return std::unexpected("Cannot map " + tmp.string());
    }
    const std::unique_ptr<GrowMap, void (*)(GrowMap*)> close_out_map(&out_map, &GrowMapClosePtr);
    // Appends an encoded block: channels and rows renumbered to the file's. False: write failed.
    const auto append = [&](BuildSlot& s)
    {
        if (s.recs.empty())
        {
            return true;
        }
        to_global.resize(s.f.channels.size());
        bool identity = true;
        for (std::size_t i = 0; i < s.f.channels.size(); ++i)
        {
            const auto it = std::ranges::find(channels, s.f.channels[i]);
            to_global[i] = static_cast<uint16_t>(it - channels.begin());
            identity = identity && to_global[i] == i;
            if (it == channels.end())
            {
                channels.push_back(s.f.channels[i]);
            }
        }
        for (FrameCacheRec& rec : identity && s.payloads.empty() ? std::span<FrameCacheRec>{} : std::span(s.recs))
        {
            if (!identity)
            {
                rec.iface = to_global[rec.iface];
            }
            if (rec.len > 8 && !s.payloads.empty())
            {
                uint32_t index = 0;
                std::memcpy(&index, rec.data, sizeof index);
                index += static_cast<uint32_t>(frame_cache_header.overflow_count);
                std::memcpy(rec.data, &index, sizeof index);
            }
        }
        if (!s.payloads.empty()
            && std::fwrite(s.payloads.data(), sizeof(FrameCachePayload), s.payloads.size(), overflow.get()) != s.payloads.size())
        {
            return false;
        }
        frame_cache_header.overflow_count += s.payloads.size();
        for (FrameCacheRow row : s.rows)
        {
            row.channel = to_global[row.channel];
            const auto [global_row, added] = row_of.Emplace((uint64_t{row.channel} << 32) | row.id, static_cast<uint32_t>(rows.size()));
            if (added)
            {
                rows.push_back(row);
            }
            else
            {
                rows[global_row].count += row.count;
                rows[global_row].dirs |= row.dirs;
            }
        }
        sorted = sorted && s.sorted && s.recs.front().ts_ns >= last_ts;
        last_ts = s.recs.back().ts_ns;
        const uint64_t end = frame_cache_header.frames_off + (frame_cache_header.frame_count + s.recs.size()) * sizeof(FrameCacheRec);
        // Blocks really allocated (a full disk fails here, not as SIGBUS on a mapped write later).
        if (end > out_map.size && !GrowMapGrow(out_map, std::max<uint64_t>(end, out_map.size * 2)))
        {
            return false;
        }
        s.write_to = out_map.base + frame_cache_header.frames_off + frame_cache_header.frame_count * sizeof(FrameCacheRec);
        frame_cache_header.frame_count += s.recs.size();
        return true;
    };
    // One thread reads the source ahead of the parse in big sequential chunks: 16 workers faulting
    // their blocks in made small reads (12 GB cold: 17.5 s -> 15 s, dd needs 12.6 s; two or four
    // reader threads measured no better).
    std::atomic<uint64_t> consumed{0}; // source bytes appended so far
    const std::jthread prefetch([&](const std::stop_token& stop)
    {
        constexpr uint64_t kChunk = uint64_t{16} << 20;
        constexpr uint64_t kWindow = uint64_t{1} << 30; // ponytail: fixed 1 GB ahead of the parse, tune if a faster disk outruns it
        for (uint64_t off = 0; off < frame_cache_header.src_size && !stop.stop_requested();)
        {
            if (off > consumed.load(std::memory_order_relaxed) + kWindow)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            if (!MemPrefetch(file.f, data.p, off, static_cast<std::size_t>(std::min(kChunk, frame_cache_header.src_size - off))))
            {
                break;
            }
            off += kChunk;
        }
    });
    std::vector<std::future<void>> inflight(threads);
    const auto launch = [&](std::size_t k)
    {
        inflight[k % threads] = std::async(std::launch::async, [&, k]
        {
            BuildSlot& build_slot = slots[k % threads];
            WriteBlock(build_slot); // the previous block of this slot
            hashes[k] = BlockHash(blocks[k]); // first: the parse then reads the bytes from cache
            const std::string_view records = k == 0 ? blocks[0].substr(header.size()) : blocks[k];
            ReplayParseInto(header, records, format, build_slot.f, {.stop = progress.stop});
            MemRelease(blocks[k].data(), blocks[k].size());
            EncodeBlock(build_slot);
            if (progress.frames != nullptr)
            {
                progress.frames->fetch_add(build_slot.recs.size()); // counts up as blocks finish
            }
        });
    };
    for (std::size_t k = 0; k < std::min(threads, blocks.size()); ++k)
    {
        launch(k);
    }
    std::string tail; // BLF: the previous block's stream after its last whole object (an object's head)
    BuildSlot seam;
    for (std::size_t k = 0; k < blocks.size(); ++k)
    {
        inflight[k % threads].get();
        BuildSlot& build_slot = slots[k % threads];
        if (progress.stop.stop_requested())
        {
            return std::unexpected("Cancelled"); // the other futures join in their destructors
        }
        if (!tail.empty() || !build_slot.f.blf_head.empty())
        {
            // The object a block boundary cut inside a container stream: its head ended the
            // previous block, its tail starts this one. Parsed as a (top-level) object of its own.
            ReplayParseInto(header, tail + build_slot.f.blf_head, format, seam.f);
            EncodeBlock(seam);
            if (!append(seam))
            {
                return std::unexpected("Write failed (disk full?)");
            }
            WriteBlock(seam);
        }
        tail = std::move(build_slot.f.blf_tail);
        if (!append(build_slot))
        {
            return std::unexpected("Write failed (disk full?)");
        }
        if (k + threads < blocks.size())
        {
            launch(k + threads);
        }
        parsed_bytes += blocks[k].size();
        consumed.store(parsed_bytes, std::memory_order_relaxed);
        if (progress.fraction != nullptr)
        {
            progress.fraction->store(0.9f * static_cast<float>(static_cast<double>(parsed_bytes) / static_cast<double>(all.size())));
        }
    }
    {
        std::vector<std::jthread> last; // the window's last blocks were appended but not copied yet
        for (BuildSlot& build_slot : slots)
        {
            last.emplace_back([&build_slot] { WriteBlock(build_slot); });
        }
    }
    frame_cache_header.src_hash = CombineHashes(hashes);
    if (frame_cache_header.frame_count == 0)
    {
        return std::unexpected("Failed to parse trace file or file is empty.");
    }

    // Layout of the rest, then map the whole file and fill it in place.
    std::string names;
    for (const std::string& channel_name : channels)
    {
        names += channel_name + '\n';
    }
    frame_cache_header.overflow_off = Align8(frame_cache_header.frames_off + frame_cache_header.frame_count * sizeof(FrameCacheRec));
    frame_cache_header.row_count = rows.size();
    frame_cache_header.rows_off = Align8(frame_cache_header.overflow_off + frame_cache_header.overflow_count * sizeof(FrameCachePayload));
    frame_cache_header.row_frames_off = frame_cache_header.rows_off + frame_cache_header.row_count * sizeof(FrameCacheRow);
    frame_cache_header.channels_off = frame_cache_header.row_frames_off + frame_cache_header.frame_count * sizeof(uint32_t);
    frame_cache_header.channels_size = names.size();
    const uint64_t total = frame_cache_header.channels_off + frame_cache_header.channels_size;
    if (!GrowMapGrow(out_map, total))
    {
        return std::unexpected("Write failed (disk full?)");
    }
    GrowMapClose(out_map); // Windows resizes no file that is mapped
    Mapping map;
    if (!FileResize(out.f, total) || !MapFile(map, out.f, total, true))
    {
        return std::unexpected("Cannot map " + tmp.string());
    }
    auto* base = static_cast<std::byte*>(map.p);
    std::rewind(overflow.get()); // the long payloads go after the records
    if (std::fread(base + frame_cache_header.overflow_off, sizeof(FrameCachePayload), frame_cache_header.overflow_count, overflow.get()) != frame_cache_header.overflow_count)
    {
        return std::unexpected("Write failed (disk full?)");
    }
    const std::span frames(reinterpret_cast<FrameCacheRec*>(base + frame_cache_header.frames_off), frame_cache_header.frame_count);
    if (!sorted)
    {
        std::ranges::stable_sort(frames, {}, &FrameCacheRec::ts_ns); // the overflow indices stay valid
    }

    // Pass 2: rows by (channel, id), each row's frame indices (counting sort, time order).
    std::vector<uint32_t> order(rows.size());
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::sort(order, {}, [&](uint32_t i) { return std::pair{rows[i].channel, rows[i].id}; });
    const std::span out_rows(reinterpret_cast<FrameCacheRow*>(base + frame_cache_header.rows_off), frame_cache_header.row_count);
    std::vector<uint64_t> next(out_rows.size()); // per row: where its next frame index goes
    RowIndex sorted_row; // RowKey -> row in out_rows
    uint64_t first = 0;
    for (std::size_t k = 0; k < order.size(); ++k)
    {
        out_rows[k] = rows[order[k]];
        out_rows[k].first = next[k] = first;
        first += out_rows[k].count;
        sorted_row.Emplace((uint64_t{out_rows[k].channel} << 32) | out_rows[k].id, static_cast<uint32_t>(k));
    }
    auto* row_frames = reinterpret_cast<uint32_t*>(base + frame_cache_header.row_frames_off);
    // In parallel over slices of the frames: count each slice's frames per row, give every slice its
    // place in each row's list, fill the lists, then join the slices' cycle stats in order (the
    // cycle across a slice boundary is the previous slice's last frame to this one's first).
    struct Slice
    {
        std::vector<uint64_t> at;            // per row: count, then where the slice's next index goes
        std::vector<int64_t> first_ts, last_ts;
        std::vector<FrameCacheRow> cycles;   // per row: cycle_min / max / sum inside the slice
    };
    const std::size_t pieces = std::max<std::size_t>(1, std::min<std::size_t>(threads, frames.size() >> 16));
    std::vector<Slice> slices(pieces);
    const auto slice_range = [&](std::size_t t) { return std::pair{frames.size() * t / pieces, frames.size() * (t + 1) / pieces}; };
    const auto each_slice = [&](auto&& body)
    {
        std::vector<std::jthread> pool;
        for (std::size_t t = 0; t < pieces; ++t)
        {
            pool.emplace_back([&, t] { body(t); });
        }
    };
    each_slice([&](std::size_t t)
    {
        Slice& slice = slices[t];
        slice.at.assign(out_rows.size(), 0);
        RowIndex index = sorted_row;
        const auto [slice_begin, slice_end] = slice_range(t);
        for (std::size_t i = slice_begin; i < slice_end; ++i)
        {
            ++slice.at[index.Emplace(RowKey(frames[i]), 0).first];
        }
    });
    for (std::size_t k = 0; k < out_rows.size(); ++k)
    {
        for (Slice& slice : slices)
        {
            const uint64_t slice_count = slice.at[k];
            slice.at[k] = next[k];
            next[k] += slice_count;
        }
    }
    each_slice([&](std::size_t slice_index)
    {
        Slice& slice = slices[slice_index];
        slice.first_ts.assign(out_rows.size(), INT64_MIN);
        slice.last_ts.assign(out_rows.size(), INT64_MIN);
        slice.cycles.assign(out_rows.size(), FrameCacheRow{});
        RowIndex index = sorted_row;
        const auto [slice_begin, slice_end] = slice_range(slice_index);
        for (std::size_t i = slice_begin; i < slice_end; ++i)
        {
            const uint32_t k = index.Emplace(RowKey(frames[i]), 0).first;
            row_frames[slice.at[k]++] = static_cast<uint32_t>(i);
            const int64_t timestamp_ns = frames[i].ts_ns;
            if (slice.last_ts[k] == INT64_MIN)
            {
                slice.first_ts[k] = timestamp_ns;
            }
            else
            {
                FrameCacheRow& row = slice.cycles[k];
                const int64_t cycle = timestamp_ns - slice.last_ts[k]; // >= 0, frames are sorted
                row.cycle_min_ns = std::min(row.cycle_min_ns, cycle);
                row.cycle_max_ns = std::max(row.cycle_max_ns, cycle);
                row.cycle_sum_ns += cycle;
            }
            slice.last_ts[k] = timestamp_ns;
        }
    });
    for (std::size_t k = 0; k < out_rows.size(); ++k)
    {
        FrameCacheRow& r = out_rows[k];
        int64_t last = INT64_MIN;
        for (const Slice& slice : slices)
        {
            if (slice.first_ts[k] == INT64_MIN)
            {
                continue;
            }
            const FrameCacheRow& row = slice.cycles[k];
            r.cycle_min_ns = std::min(r.cycle_min_ns, row.cycle_min_ns);
            r.cycle_max_ns = std::max(r.cycle_max_ns, row.cycle_max_ns);
            r.cycle_sum_ns += row.cycle_sum_ns;
            if (last != INT64_MIN)
            {
                const int64_t cycle = slice.first_ts[k] - last;
                r.cycle_min_ns = std::min(r.cycle_min_ns, cycle);
                r.cycle_max_ns = std::max(r.cycle_max_ns, cycle);
                r.cycle_sum_ns += cycle;
            }
            last = slice.last_ts[k];
        }
    }
    std::memcpy(base + frame_cache_header.channels_off, names.data(), names.size());
    std::memcpy(base, &frame_cache_header, sizeof frame_cache_header);
    if (progress.stop.stop_requested())
    {
        return std::unexpected("Cancelled");
    }
    FrameCache c;
    c.map_size = total;
    c.map = FileMap(out.f, total, false);
    if (c.map == nullptr)
    {
        return std::unexpected("Cannot map " + tmp.string());
    }
    FileUnmap(map.p, map.size);
    map.p = nullptr;
    SetViews(c, frame_cache_header);
    if (in_ram)
    {
        remove_tmp.keep = true; // tmp is the background save's now
        SaveInBackground(out.f, total, tmp, cache);
    }
    else
    {
        FileClose(out.f);
        out.f = kPlatformNoFile;
        if (!ReplaceCache(tmp, cache))
        {
            FrameCacheClose(c);
            return std::unexpected("Cannot write " + cache.string());
        }
        remove_tmp.keep = true;
        FrameCachePrune(cache.parent_path(), kFrameCacheMaxBytes, cache);
    }
    if (progress.fraction != nullptr)
    {
        progress.fraction->store(1.0f);
    }
    return c;
}

void FrameCachePrune(const std::filesystem::path& dir, uint64_t max_bytes, const std::filesystem::path& keep)
{
    struct Entry
    {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
        uint64_t size;
    };
    std::error_code ec;
    std::vector<Entry> caches;
    uint64_t total = 0;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (const auto& dir_entry : std::filesystem::directory_iterator(dir, ec))
    {
        const auto mtime = dir_entry.last_write_time(ec);
        if (dir_entry.path().extension() == ".tmp" && now - mtime > std::chrono::hours(1))
        {
            std::filesystem::remove(dir_entry.path(), ec); // a crashed build; a running one is newer
        }
        else if (dir_entry.path().extension() == ".kfc" && dir_entry.is_regular_file(ec))
        {
            caches.push_back({dir_entry.path(), mtime, dir_entry.file_size(ec)});
            total += caches.back().size;
        }
    }
    std::ranges::sort(caches, {}, &Entry::mtime); // mtime is "last opened": FrameCacheOpen touches it
    for (const Entry& entry : caches)
    {
        if (total <= max_bytes)
        {
            break;
        }
        if (entry.path.filename() != keep.filename() && std::filesystem::remove(entry.path, ec))
        {
            total -= entry.size;
        }
    }
}

void FrameCacheClose(FrameCache& cache)
{
    FileUnmap(cache.map, cache.map_size);
    cache = {};
}

std::vector<uint32_t> FrameCacheMessageFrames(const FrameCache& cache, const Setup& setup, const CanDbMessage* msg)
{
    std::vector<uint32_t> out;
    std::size_t rows = 0;
    for (const FrameCacheRow& row : cache.rows)
    {
        if (msg != nullptr && SetupFindCanMessage(setup, FrameCacheFrame(cache, cache.row_frames[row.first])) == msg)
        {
            const auto list = cache.row_frames.subspan(row.first, row.count);
            out.insert(out.end(), list.begin(), list.end());
            ++rows;
        }
    }
    if (rows > 1)
    {
        std::ranges::sort(out); // ponytail: sort instead of a k-way merge; several channels is the rare case
    }
    return out;
}
