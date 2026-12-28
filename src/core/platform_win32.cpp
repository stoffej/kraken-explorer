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
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? std::filesystem::path(v) : std::filesystem::path{};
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
    const HANDLE h = CreateFileW(p.c_str(), access, share, nullptr, mode == FileMode::kCreate ? CREATE_ALWAYS : OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    return h == INVALID_HANDLE_VALUE ? kPlatformNoFile : reinterpret_cast<PlatformFile>(h);
}

void FileClose(PlatformFile f)
{
    if (f != kPlatformNoFile)
    {
        CloseHandle(HandleOf(f));
    }
}

bool FileReadAt(PlatformFile f, void* data, std::size_t size, uint64_t off)
{
    auto* p = static_cast<char*>(data);
    while (size > 0)
    {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(off);
        at.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD n = 0;
        if (!ReadFile(HandleOf(f), p, static_cast<DWORD>(std::min<std::size_t>(size, 1u << 30)), &n, &at) || n == 0)
        {
            return false;
        }
        p += n;
        off += n;
        size -= n;
    }
    return true;
}

bool FileWriteAt(PlatformFile f, const void* data, std::size_t size, uint64_t off)
{
    const auto* p = static_cast<const char*>(data);
    while (size > 0)
    {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(off);
        at.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD n = 0;
        if (!WriteFile(HandleOf(f), p, static_cast<DWORD>(std::min<std::size_t>(size, 1u << 30)), &n, &at) || n == 0)
        {
            return false;
        }
        p += n;
        off += n;
        size -= n;
    }
    return true;
}

bool FileResize(PlatformFile f, uint64_t size)
{
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(HandleOf(f), FileEndOfFileInfo, &info, sizeof info) != 0;
}

PlatformFile FileRam()
{
    return kPlatformNoFile;
}

PlatformFile FileDup(PlatformFile f)
{
    HANDLE out = nullptr;
    const HANDLE self = GetCurrentProcess();
    return DuplicateHandle(self, HandleOf(f), self, &out, 0, FALSE, DUPLICATE_SAME_ACCESS) ? reinterpret_cast<PlatformFile>(out)
                                                                                           : kPlatformNoFile;
}

bool FileCopyTo(PlatformFile in, uint64_t size, const std::filesystem::path& out_path)
{
    // Only the RAM-built cache is saved this way, and FileRam() has none here: a plain copy loop.
    const PlatformFile out = FileOpen(out_path, FileMode::kCreate);
    std::vector<char> buf(std::size_t{4} << 20);
    bool ok = out != kPlatformNoFile;
    for (uint64_t off = 0; ok && off < size; off += buf.size())
    {
        const auto n = static_cast<std::size_t>(std::min<uint64_t>(buf.size(), size - off));
        ok = FileReadAt(in, buf.data(), n, off) && FileWriteAt(out, buf.data(), n, off);
    }
    FileClose(out);
    return ok;
}

void* FileMap(PlatformFile f, std::size_t size, bool write)
{
    if (size == 0)
    {
        return nullptr;
    }
    const HANDLE section = CreateFileMappingW(HandleOf(f), nullptr, write ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
    if (section == nullptr)
    {
        return nullptr;
    }
    void* p = MapViewOfFile(section, write ? FILE_MAP_READ | FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, size);
    CloseHandle(section); // the view keeps the section
    return p;
}

void FileUnmap(void* p, std::size_t)
{
    if (p != nullptr)
    {
        UnmapViewOfFile(p);
    }
}

bool GrowMapOpen(GrowMap& m, PlatformFile f, std::size_t reserve, bool ram)
{
    // A placeholder reserves the address space; every grow step replaces its next part with a
    // view of the (longer) file, so the views are contiguous.
    static const auto kVirtualAlloc2 = Kernelbase<VirtualAlloc2Fn>("VirtualAlloc2");
    void* p = kVirtualAlloc2 != nullptr
                  ? kVirtualAlloc2(nullptr, nullptr, reserve, MEM_RESERVE | kMemReservePlaceholder, PAGE_NOACCESS, nullptr, 0)
                  : nullptr;
    if (p == nullptr)
    {
        return false;
    }
    m = {.base = static_cast<std::byte*>(p), .reserved = reserve, .size = 0, .file = f, .ram = ram, .views = {}};
    return true;
}

bool GrowMapGrow(GrowMap& m, uint64_t size)
{
    static const auto kMapView3 = Kernelbase<MapViewOfFile3Fn>("MapViewOfFile3");
    size = (size + kGranularity - 1) & ~(kGranularity - 1);
    if (size <= m.size)
    {
        return true;
    }
    if (kMapView3 == nullptr || size >= m.reserved)
    {
        return false;
    }
    // Creating the section extends the file (NTFS allocates the clusters: a full disk fails here).
    const HANDLE section = CreateFileMappingW(HandleOf(m.file), nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                                              static_cast<DWORD>(size), nullptr);
    if (section == nullptr)
    {
        return false;
    }
    std::byte* at = m.base + m.size;
    const std::size_t len = static_cast<std::size_t>(size - m.size);
    // Split [at, at + len) off the placeholder, then put the view there.
    void* view = VirtualFree(at, len, MEM_RELEASE | kMemPreservePlaceholder)
                     ? kMapView3(section, nullptr, at, m.size, len, kMemReplacePlaceholder, PAGE_READWRITE, nullptr, 0)
                     : nullptr;
    CloseHandle(section);
    if (view == nullptr)
    {
        return false;
    }
    m.views.push_back(view);
    m.size = size;
    return true;
}

void GrowMapClose(GrowMap& m)
{
    for (void* view : m.views)
    {
        UnmapViewOfFile(view);
    }
    if (m.base != nullptr)
    {
        VirtualFree(m.base + m.size, 0, MEM_RELEASE); // what is left of the placeholder
    }
    m = {};
}

void MemSequential(void*, std::size_t)
{
}

void MemRelease(const void* p, std::size_t size)
{
    // Unlocking pages that are not locked removes them from the working set (they stay in the
    // standby list, which the system reuses first).
    constexpr uintptr_t kPage = 4096;
    const auto from = (reinterpret_cast<uintptr_t>(p) + kPage - 1) & ~(kPage - 1);
    const auto to = (reinterpret_cast<uintptr_t>(p) + size) & ~(kPage - 1);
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
    MEMORYSTATUSEX st{};
    st.dwLength = sizeof st;
    return GlobalMemoryStatusEx(&st) ? st.ullAvailPhys : 0; // free + standby (the droppable cache)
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
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return buf;
}

namespace
{

// CommandLineToArgvW rules: quotes around args with spaces, backslashes before a quote doubled.
std::wstring CommandLine(std::span<const std::string> args)
{
    std::wstring line;
    for (const std::string& a : args)
    {
        const std::wstring w = std::filesystem::path(std::u8string(a.begin(), a.end())).wstring();
        if (!line.empty())
        {
            line += L' ';
        }
        if (!w.empty() && w.find_first_of(L" \t\"") == std::wstring::npos)
        {
            line += w;
            continue;
        }
        line += L'"';
        std::size_t slashes = 0;
        for (const wchar_t c : w)
        {
            if (c == L'\\')
            {
                ++slashes;
                continue;
            }
            line.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            line += c;
        }
        line.append(slashes * 2, L'\\');
        line += L'"';
    }
    return line;
}

bool Start(std::span<const std::string> args, DWORD flags, PROCESS_INFORMATION& pi)
{
    if (args.empty())
    {
        return false;
    }
    std::wstring line = CommandLine(args);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi) != 0;
}

} // namespace

int PlatformRun(std::span<const std::string> args)
{
    PROCESS_INFORMATION pi{};
    if (!Start(args, CREATE_NO_WINDOW, pi))
    {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

bool PlatformSpawn(std::span<const std::string> args)
{
    PROCESS_INFORMATION pi{};
    if (!Start(args, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, pi))
    {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
