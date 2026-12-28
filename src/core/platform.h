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

// What differs between Linux, macOS and Windows, as free functions: files and mappings for the
// frame cache (ui/frame_cache.cpp), memory hints, well-known directories. platform_posix.cpp
// (Linux and macOS) and platform_win32.cpp implement it; sockets are in core/net.h, serial ports
// in core/serial.h.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

// An open file: a file descriptor on Linux, a HANDLE on Windows.
using PlatformFile = intptr_t;
inline constexpr PlatformFile kPlatformNoFile = -1;

enum class FileMode
{
    kRead,       // existing file, read only
    kReadWrite, // existing file
    kCreate,     // new or truncated, read-write
};

[[nodiscard]] PlatformFile FileOpen(const std::filesystem::path& p, FileMode mode);
void FileClose(PlatformFile file);
// The whole range or false.
[[nodiscard]] bool FileReadAt(PlatformFile file, void* data, std::size_t size, uint64_t off);
bool FileWriteAt(PlatformFile file, const void* data, std::size_t size, uint64_t off);
// Sets the file's size. Windows refuses while any mapping of the file exists.
[[nodiscard]] bool FileResize(PlatformFile file, uint64_t size);

// An anonymous file in RAM (Linux memfd), or kPlatformNoFile where there is none (Windows: a
// pagefile section cannot grow, and mapped file writes are not throttled there anyway; macOS:
// no memfd).
[[nodiscard]] PlatformFile FileRam();
// Another handle on the same file (survives FileClose of f).
[[nodiscard]] PlatformFile FileDup(PlatformFile file);
// Copies the first `size` bytes of `in` to a new file `out` (Linux: sendfile, in the kernel).
[[nodiscard]] bool FileCopyTo(PlatformFile file, uint64_t size, const std::filesystem::path& out_path);

// Maps [0, size) of f shared (writes reach the file); nullptr on failure. The mapping outlives
// FileClose(f). On Windows a mapped file can be renamed but not deleted or replaced.
[[nodiscard]] void* FileMap(PlatformFile file, std::size_t size, bool write);
void FileUnmap(void* address, std::size_t size);

// A writable mapping of a file that grows: `reserved` bytes of address space from the start, so
// pointers into it stay valid while GrowMapGrow extends the file under it.
struct GrowMap
{
    std::byte* base = nullptr;
    std::size_t reserved = 0;
    uint64_t size = 0; // [0, size) is backed by the file and writable
    PlatformFile file = kPlatformNoFile;
    bool ram = false;          // FileRam(): grown without reserving disk blocks
    std::vector<void*> views;  // Windows: one view per grow step
};
[[nodiscard]] bool GrowMapOpen(GrowMap& grow_map, PlatformFile f, std::size_t reserve, bool ram);
// The file is at least `size` bytes, really allocated (a full disk fails here, not as a fault on a
// mapped write later), and [0, size) is writable. May round size up (Windows: to 64 KB).
[[nodiscard]] bool GrowMapGrow(GrowMap& grow_map, uint64_t size);
void GrowMapClose(GrowMap& grow_map);

// Hints on a read-only file mapping. All best effort.
void MemSequential(void* address, std::size_t size);        // will be read front to back
void MemRelease(const void* address, std::size_t size);     // whole pages of the range are not needed again
// Brings [off, off + size) of the file mapped at `map` into the page cache with large reads
// (nothing is read when it is cached already). False on a read error.
bool MemPrefetch(PlatformFile file, void* map, uint64_t off, std::size_t size);

// RAM a new allocation can use without swapping: free plus droppable page cache.
[[nodiscard]] uint64_t PlatformAvailableRam();
[[nodiscard]] int PlatformPid();
// Timed waits of the calling thread wake within about a millisecond: Windows rounds them to its
// 15.6 ms tick unless the process asks, macOS coalesces them unless the thread is real-time. The
// threads that pace frames (cyclic transmit, replay, macros) call this first thing.
void PlatformFineTimers();

// Directories. $XDG_CONFIG_HOME / $XDG_CACHE_HOME win everywhere when set (tests and
// benchmarks point them at scratch directories); otherwise ~/.config and ~/.cache on Linux,
// ~/Library/Application Support and ~/Library/Caches on macOS, %APPDATA% and %LOCALAPPDATA% on
// Windows. Empty when nothing is known.
[[nodiscard]] std::filesystem::path PlatformHomeDir();
[[nodiscard]] std::filesystem::path PlatformConfigDir();
[[nodiscard]] std::filesystem::path PlatformCacheDir();
// Where browsing the file system starts: "/" on Linux, the drives ("C:\\", ...) on Windows.
[[nodiscard]] std::vector<std::filesystem::path> PlatformRoots();
// The running executable; empty when unknown.
[[nodiscard]] std::filesystem::path PlatformExePath();

// Processes, args[0] looked up in PATH, no console window on Windows.
// Runs and waits; the exit code, -1 when it could not start.
[[nodiscard]] int PlatformRun(std::span<const std::string> args);
// Starts and lets go (own session / process group): it outlives this process.
bool PlatformSpawn(std::span<const std::string> args);
