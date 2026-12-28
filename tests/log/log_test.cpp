// core/log ring buffer: order, wrap-around at capacity, clear.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <format>
#include <string>

#include "core/log.h"

TEST_CASE("log ring keeps the newest entries in order")
{
    LogClear();
    auto& s = GetLogState();
    const auto total_before = s.total;

    const size_t n = LogState::kCapacity + 7;
    for (size_t i = 0; i < n; ++i)
    {
        LogInfo(std::format("msg {}", i));
    }

    std::scoped_lock lock(s.mutex);
    CHECK(s.total - total_before == n);
    REQUIRE(s.entries.size() == LogState::kCapacity);
    CHECK(LogEntryAt(s, 0).text == "msg 7");
    CHECK(LogEntryAt(s, LogState::kCapacity - 1).text == std::format("msg {}", n - 1));
    CHECK(LogEntryAt(s, 0).level == LogLevel::kInfo);
}

TEST_CASE("log_clear empties the ring")
{
    LogWarning("x");
    LogClear();
    CHECK(GetLogState().entries.empty());
    LogError("y");
    std::scoped_lock lock(GetLogState().mutex);
    CHECK(LogEntryAt(GetLogState(), 0).text == "y");
    CHECK(LogLevelName(LogEntryAt(GetLogState(), 0).level) == "error");
}
