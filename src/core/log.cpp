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

#include "log.h"

#include <utility>

LogState& GetLogState()
{
    static LogState state;
    return state;
}

const LogEntry& LogEntryAt(const LogState& state, size_t i)
{
    return state.entries[(state.head + i) % state.entries.size()];
}

void LogClear()
{
    auto& log = GetLogState();
    std::scoped_lock lock(log.mutex);
    log.entries.clear();
    log.head = 0;
}

std::string_view LogLevelName(LogLevel level)
{
    switch (level)
    {
        case LogLevel::kDebug:    return "debug";
        case LogLevel::kInfo:     return "info";
        case LogLevel::kWarning:  return "warning";
        case LogLevel::kError:    return "error";
    }
    return "";
}

void LogMsg(LogLevel level, std::string msg)
{
    LogEntry entry{ .time = std::chrono::system_clock::now(), .level = level, .text = std::move(msg) };

    auto& log = GetLogState();
    std::scoped_lock lock(log.mutex);
    if (log.entries.size() < LogState::kCapacity)
    {
        log.entries.push_back(std::move(entry));
    }
    else
    {
        log.entries[log.head] = std::move(entry);
        log.head = (log.head + 1) % LogState::kCapacity;
    }
    ++log.total;
}
