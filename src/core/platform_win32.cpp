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

#include "core/platform.h"

#include <algorithm>
#include <cstdlib>
#include <string>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <mmsystem.h> // timeBeginPeriod

namespace
{

HANDLE HandleOf(PlatformFile f) { return reinterpret_cast<HANDLE>(f); }

std::filesystem::path EnvPath(const char* name)
{
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::filesystem::path(value) : std::filesystem::path{};
}

constexpr uint64_t kGranularity = 64 * 1024; // views start at multiples of the allocation granularity

// Placeholder API (Windows 10 1803): looked up at run time, MinGW has no import library for it.
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
constexpr ULONG kMemReservePlaceholder = 0x00040000;
constexpr ULONG kMemReplacePlaceholder = 0x00004000;
constexpr ULONG kMemPreservePlaceholder = 0x00000002;

template <typename Fn>
Fn Kernelbase(const char* name)
{
    const HMODULE dll = GetModuleHandleW(L"kernelbase.dll");
    return dll != nullptr ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(dll, name))) : nullptr;
}

} // namespace

PlatformFile FileOpen(const std::filesystem::path& p, FileMode mode)
{
    // Share everything, delete included: a cache is renamed into place while it is mapped.
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD access = mode == FileMode::kRead ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
    const HANDLE handle = CreateFileW(p.c_str(), access, share, nullptr, mode == FileMode::kCreate ? CREATE_ALWAYS : OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    return handle == INVALID_HANDLE_VALUE ? kPlatformNoFile : reinterpret_cast<PlatformFile>(handle);
}

void FileClose(PlatformFile file)
{
    if (file != kPlatformNoFile)
    {
        CloseHandle(HandleOf(file));
    }
}

bool FileReadAt(PlatformFile file, void* data, std::size_t size, uint64_t off)
{
    auto* cursor = static_cast<char*>(data);
    while (size > 0)
    {
        OVERLAPPED overlapped{};
        overlapped.Offset = static_cast<DWORD>(off);
        overlapped.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD bytes_read = 0;
        if (!ReadFile(HandleOf(file), cursor, static_cast<DWORD>(std::min<std::size_t>(size, 1u << 30)), &bytes_read, &overlapped) || bytes_read == 0)
        {
            return false;
        }
        cursor += bytes_read;
        off += bytes_read;
        size -= bytes_read;
    }
    return true;
}

bool FileWriteAt(PlatformFile file, const void* data, std::size_t size, uint64_t off)
{
    const auto* cursor = static_cast<const char*>(data);
    while (size > 0)
    {
        OVERLAPPED overlapped{};
        overlapped.Offset = static_cast<DWORD>(off);
        overlapped.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD bytes_written = 0;
        if (!WriteFile(HandleOf(file), cursor, static_cast<DWORD>(std::min<std::size_t>(size, 1u << 30)), &bytes_written, &overlapped) || bytes_written == 0)
        {
            return false;
        }
        cursor += bytes_written;
        off += bytes_written;
        size -= bytes_written;
    }
    return true;
}

bool FileResize(PlatformFile file, uint64_t size)
{
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(HandleOf(file), FileEndOfFileInfo, &info, sizeof info) != 0;
}

PlatformFile FileRam()
{
    return kPlatformNoFile;
}

PlatformFile FileDup(PlatformFile file)
{
    HANDLE out = nullptr;
    const HANDLE self = GetCurrentProcess();
    return DuplicateHandle(self, HandleOf(file), self, &out, 0, FALSE, DUPLICATE_SAME_ACCESS) ? reinterpret_cast<PlatformFile>(out)
                                                                                           : kPlatformNoFile;
}

bool FileCopyTo(PlatformFile file, uint64_t size, const std::filesystem::path& out_path)
{
    // Only the RAM-built cache is saved this way, and FileRam() has none here: a plain copy loop.
    const PlatformFile out = FileOpen(out_path, FileMode::kCreate);
    std::vector<char> buf(std::size_t{4} << 20);
    bool ok = out != kPlatformNoFile;
    for (uint64_t off = 0; ok && off < size; off += buf.size())
    {
        const auto chunk = static_cast<std::size_t>(std::min<uint64_t>(buf.size(), size - off));
        ok = FileReadAt(file, buf.data(), chunk, off) && FileWriteAt(out, buf.data(), chunk, off);
    }
    FileClose(out);
    return ok;
}

void* FileMap(PlatformFile file, std::size_t size, bool write)
{
    if (size == 0)
    {
        return nullptr;
    }
    const HANDLE section = CreateFileMappingW(HandleOf(file), nullptr, write ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
    if (section == nullptr)
    {
        return nullptr;
    }
    void* address = MapViewOfFile(section, write ? FILE_MAP_READ | FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, size);
    CloseHandle(section); // the view keeps the section
    return address;
}

void FileUnmap(void* address, std::size_t)
{
    if (address != nullptr)
    {
        UnmapViewOfFile(address);
    }
}

bool GrowMapOpen(GrowMap& grow_map, PlatformFile f, std::size_t reserve, bool ram)
{
    // A placeholder reserves the address space; every grow step replaces its next part with a
    // view of the (longer) file, so the views are contiguous.
    static const auto kVirtualAlloc2 = Kernelbase<VirtualAlloc2Fn>("VirtualAlloc2");
    void* address = kVirtualAlloc2 != nullptr
                  ? kVirtualAlloc2(nullptr, nullptr, reserve, MEM_RESERVE | kMemReservePlaceholder, PAGE_NOACCESS, nullptr, 0)
                  : nullptr;
    if (address == nullptr)
    {
        return false;
    }
    grow_map = {.base = static_cast<std::byte*>(address), .reserved = reserve, .size = 0, .file = f, .ram = ram, .views = {}};
    return true;
}

bool GrowMapGrow(GrowMap& grow_map, uint64_t size)
{
    static const auto kMapView3 = Kernelbase<MapViewOfFile3Fn>("MapViewOfFile3");
    size = (size + kGranularity - 1) & ~(kGranularity - 1);
    if (size <= grow_map.size)
    {
        return true;
    }
    if (kMapView3 == nullptr || size >= grow_map.reserved)
    {
        return false;
    }
    // Creating the section extends the file (NTFS allocates the clusters: a full disk fails here).
    const HANDLE section = CreateFileMappingW(HandleOf(grow_map.file), nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                                              static_cast<DWORD>(size), nullptr);
    if (section == nullptr)
    {
        return false;
    }
    std::byte* start = grow_map.base + grow_map.size;
    const std::size_t len = static_cast<std::size_t>(size - grow_map.size);
    // Split [at, at + len) off the placeholder, then put the view there.
    void* view = VirtualFree(start, len, MEM_RELEASE | kMemPreservePlaceholder)
                     ? kMapView3(section, nullptr, start, grow_map.size, len, kMemReplacePlaceholder, PAGE_READWRITE, nullptr, 0)
                     : nullptr;
    CloseHandle(section);
    if (view == nullptr)
    {
        return false;
    }
    grow_map.views.push_back(view);
    grow_map.size = size;
    return true;
}

void GrowMapClose(GrowMap& grow_map)
{
    for (void* view : grow_map.views)
    {
        UnmapViewOfFile(view);
    }
    if (grow_map.base != nullptr)
    {
        VirtualFree(grow_map.base + grow_map.size, 0, MEM_RELEASE); // what is left of the placeholder
    }
    grow_map = {};
}

void MemSequential(void*, std::size_t)
{
}

void MemRelease(const void* address, std::size_t size)
{
    // Unlocking pages that are not locked removes them from the working set (they stay in the
    // standby list, which the system reuses first).
    constexpr uintptr_t kPage = 4096;
    const auto from = (reinterpret_cast<uintptr_t>(address) + kPage - 1) & ~(kPage - 1);
    const auto to = (reinterpret_cast<uintptr_t>(address) + size) & ~(kPage - 1);
    if (to > from)
    {
        VirtualUnlock(reinterpret_cast<void*>(from), to - from);
    }
}

bool MemPrefetch(PlatformFile, void* map, uint64_t off, std::size_t size)
{
    WIN32_MEMORY_RANGE_ENTRY range{.VirtualAddress = static_cast<char*>(map) + off, .NumberOfBytes = size};
    PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0); // big reads; nothing for cached pages
    return true; // a failed hint is not a read error: the parse faults the pages in itself
}

uint64_t PlatformAvailableRam()
{
    MEMORYSTATUSEX memory_status{};
    memory_status.dwLength = sizeof memory_status;
    return GlobalMemoryStatusEx(&memory_status) ? memory_status.ullAvailPhys : 0; // free + standby (the droppable cache)
}

int PlatformPid()
{
    return static_cast<int>(GetCurrentProcessId());
}

void PlatformFineTimers()
{
    static const MMRESULT kOnce = []
    {
        // Windows 11 ignores timeBeginPeriod while the window is minimized or covered unless the
        // process opts out of that throttling: cyclic TX and Replay would fall back to 15.6 ms.
        // ProcessPowerThrottling = 4, PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION = 4;
        // older Windows refuses the call, which changes nothing there.
        struct { ULONG version, control_mask, state_mask; } throttling{1, 4, 0};
        SetProcessInformation(GetCurrentProcess(), static_cast<PROCESS_INFORMATION_CLASS>(4), &throttling, sizeof throttling);
        return timeBeginPeriod(1); // for the life of the process
    }();
    (void)kOnce;
}

std::filesystem::path PlatformHomeDir()
{
    std::filesystem::path home = EnvPath("HOME");
    return home.empty() ? EnvPath("USERPROFILE") : home;
}

std::filesystem::path PlatformConfigDir()
{
    std::filesystem::path xdg = EnvPath("XDG_CONFIG_HOME");
    return xdg.empty() ? EnvPath("APPDATA") : xdg;
}

std::filesystem::path PlatformCacheDir()
{
    std::filesystem::path xdg = EnvPath("XDG_CACHE_HOME");
    return xdg.empty() ? EnvPath("LOCALAPPDATA") : xdg;
}

std::vector<std::filesystem::path> PlatformRoots()
{
    std::vector<std::filesystem::path> roots;
    const DWORD drives = GetLogicalDrives(); // bit 0: A:
    for (int i = 0; i < 26; ++i)
    {
        if ((drives >> i) & 1)
        {
            roots.emplace_back(std::string{static_cast<char>('A' + i), ':', '\\'});
        }
    }
    return roots;
}

std::filesystem::path PlatformExePath()
{
    std::wstring buf(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(length);
    return buf;
}

namespace
{

// CommandLineToArgvW rules: quotes around args with spaces, backslashes before a quote doubled.
std::wstring CommandLine(std::span<const std::string> args)
{
    std::wstring line;
    for (const std::string& arg : args)
    {
        const std::wstring wide = std::filesystem::path(std::u8string(arg.begin(), arg.end())).wstring();
        if (!line.empty())
        {
            line += L' ';
        }
        if (!wide.empty() && wide.find_first_of(L" \t\"") == std::wstring::npos)
        {
            line += wide;
            continue;
        }
        line += L'"';
        std::size_t slashes = 0;
        for (const wchar_t character : wide)
        {
            if (character == L'\\')
            {
                ++slashes;
                continue;
            }
            line.append(character == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            line += character;
        }
        line.append(slashes * 2, L'\\');
        line += L'"';
    }
    return line;
}

bool Start(std::span<const std::string> args, DWORD flags, PROCESS_INFORMATION& process_info)
{
    if (args.empty())
    {
        return false;
    }
    std::wstring line = CommandLine(args);
    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    return CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &startup_info, &process_info) != 0;
}

} // namespace

int PlatformRun(std::span<const std::string> args)
{
    PROCESS_INFORMATION process_info{};
    if (!Start(args, CREATE_NO_WINDOW, process_info))
    {
        return -1;
    }
    WaitForSingleObject(process_info.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process_info.hProcess, &code);
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    return static_cast<int>(code);
}

bool PlatformSpawn(std::span<const std::string> args)
{
    PROCESS_INFORMATION process_info{};
    if (!Start(args, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, process_info))
    {
        return false;
    }
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    return true;
}
