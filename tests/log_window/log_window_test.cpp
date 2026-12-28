#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"
#include "ui/log_window.h"

namespace
{

void Update(LogWindowState& log_window)
{
    LogState& log = GetLogState();
    const std::lock_guard lock(log.mutex);
    LogWindowUpdate(log_window, log);
}

// Texts of the shown lines, oldest first.
std::vector<std::string> Shown(const LogWindowState& log_window)
{
    LogState& log = GetLogState();
    const std::lock_guard lock(log.mutex);
    std::vector<std::string> out;
    for (const uint64_t row_index : log_window.rows)
    {
        out.push_back(LogEntryAt(log, row_index - log_window.base).text);
    }
    return out;
}

void Fill()
{
    LogClear();
    LogDebug("probe tick");
    LogInfo("opened vcan0");
    LogInfo("measurement started");
    LogWarning("bus load 90%");
    LogError("cannot open can1");
    LogError("driver crashed");
}

} // namespace

TEST_CASE("level counts and toggles")
{
    Fill();
    LogWindowState log_window;
    Update(log_window);
    CHECK(log_window.counts == std::array<size_t, 4>{1, 2, 1, 2});
    CHECK(log_window.rows.size() == 6);

    log_window.show[static_cast<size_t>(LogFilterLevel::kInfo)] = false;
    Update(log_window);
    CHECK(log_window.rows.size() == 4);
    log_window.show[static_cast<size_t>(LogFilterLevel::kDebug)] = false;
    log_window.show[static_cast<size_t>(LogFilterLevel::kWarning)] = false;
    Update(log_window);
    CHECK(Shown(log_window) == std::vector<std::string>{"cannot open can1", "driver crashed"});
    CHECK(log_window.counts == std::array<size_t, 4>{1, 2, 1, 2}); // counts ignore the filter

    log_window.show = {true, true, true, true};
    Update(log_window);
    CHECK(log_window.rows.size() == 6);
}

TEST_CASE("query: ripgrep smart-case substring")
{
    Fill();
    LogWindowState log_window;
    log_window.query = "open"; // lower case: any case
    Update(log_window);
    CHECK(Shown(log_window) == std::vector<std::string>{"opened vcan0", "cannot open can1"});
    log_window.query = "opcan"; // a substring, not a subsequence
    Update(log_window);
    CHECK(log_window.rows.empty());
    log_window.query = "Measurement"; // an upper-case letter: exact case
    Update(log_window);
    CHECK(log_window.rows.empty());
    log_window.query = "started";
    Update(log_window);
    CHECK(Shown(log_window) == std::vector<std::string>{"measurement started"});
    log_window.query = "zzz";
    Update(log_window);
    CHECK(log_window.rows.empty());
}

TEST_CASE("incremental filtering matches only new lines")
{
    Fill();
    LogWindowState log_window;
    log_window.query = "open";
    Update(log_window);
    REQUIRE(Shown(log_window).size() == 2);
    {
        // Change an old line behind the window's back: an incremental update must not re-match it.
        LogState& log = GetLogState();
        const std::lock_guard lock(log.mutex);
        log.entries[log.head + 1].text = "renamed";
    }
    LogInfo("open again");
    LogInfo("unrelated");
    Update(log_window);
    CHECK(log_window.rows.size() == 3); // old match kept, one new match appended
    CHECK(Shown(log_window).back() == "open again");
    CHECK(log_window.counts[static_cast<size_t>(LogFilterLevel::kInfo)] == 4);

    log_window.query = "ope"; // query change: full refilter now drops the renamed line
    Update(log_window);
    CHECK(Shown(log_window) == std::vector<std::string>{"cannot open can1", "open again"});

    LogClear();
    Update(log_window);
    CHECK(log_window.rows.empty());
    CHECK(log_window.counts == std::array<size_t, 4>{});
}

TEST_CASE("ring wrap evicts rows and counts")
{
    LogClear();
    LogWindowState log_window;
    LogError("first error");
    Update(log_window);
    for (size_t i = 0; i < LogState::kCapacity; ++i)
    {
        LogInfo("x");
    }
    Update(log_window);
    CHECK(log_window.counts == std::array<size_t, 4>{0, LogState::kCapacity, 0, 0});
    CHECK(log_window.rows.size() == LogState::kCapacity);
    LogWarning("w");
    Update(log_window);
    CHECK(log_window.counts == std::array<size_t, 4>{0, LogState::kCapacity - 1, 1, 0});
    CHECK(log_window.rows.size() == LogState::kCapacity);
}
