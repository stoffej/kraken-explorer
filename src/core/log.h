/*

  Copyright (c) 2016 Hubert Denkmair <hubert@denkmair.de>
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

// Application log: a fixed-size ring buffer behind a mutex, callable from any thread.
// Usage: LogInfo(std::format("opened {}", name));
// The Log window locks GetLogState().mutex and walks the entries with LogEntryAt().

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

enum class LogLevel : uint8_t
{
    kDebug,
    kInfo,
    kWarning,
    kError,
};

struct LogEntry
{
    std::chrono::system_clock::time_point time;
    LogLevel level = LogLevel::kInfo;
    std::string text;
};

struct LogState
{
    static constexpr size_t kCapacity = 5000;

    std::mutex mutex;
    std::vector<LogEntry> entries;   // ring, grows to capacity then wraps at head
    size_t head = 0;                 // oldest entry once the ring is full
    uint64_t total = 0;              // entries ever logged; lets the UI detect new ones
};

[[nodiscard]] LogState& GetLogState();

// i-th oldest entry, 0 <= i < entries.size(). Caller holds state.mutex.
[[nodiscard]] const LogEntry& LogEntryAt(const LogState& state, size_t i);

void LogClear();
[[nodiscard]] std::string_view LogLevelName(LogLevel level);

void LogMsg(LogLevel level, std::string msg);
inline void LogDebug(std::string msg)    { LogMsg(LogLevel::kDebug, std::move(msg)); }
inline void LogInfo(std::string msg)     { LogMsg(LogLevel::kInfo, std::move(msg)); }
inline void LogWarning(std::string msg)  { LogMsg(LogLevel::kWarning, std::move(msg)); }
inline void LogError(std::string msg)    { LogMsg(LogLevel::kError, std::move(msg)); }
