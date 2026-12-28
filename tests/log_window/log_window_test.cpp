#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"
#include "ui/log_window.h"

namespace
{

void Update(LogWindowState& s)
{
    LogState& log = GetLogState();
    const std::lock_guard lock(log.mutex);
    LogWindowUpdate(s, log);
}

// Texts of the shown lines, oldest first.
std::vector<std::string> Shown(const LogWindowState& s)
{
    LogState& log = GetLogState();
    const std::lock_guard lock(log.mutex);
    std::vector<std::string> out;
    for (const uint64_t a : s.rows)
    {
        out.push_back(LogEntryAt(log, a - s.base).text);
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
    LogWindowState s;
    Update(s);
    CHECK(s.counts == std::array<size_t, 4>{1, 2, 1, 2});
    CHECK(s.rows.size() == 6);

    s.show[static_cast<size_t>(LogFilterLevel::kInfo)] = false;
    Update(s);
    CHECK(s.rows.size() == 4);
    s.show[static_cast<size_t>(LogFilterLevel::kDebug)] = false;
    s.show[static_cast<size_t>(LogFilterLevel::kWarning)] = false;
    Update(s);
    CHECK(Shown(s) == std::vector<std::string>{"cannot open can1", "driver crashed"});
    CHECK(s.counts == std::array<size_t, 4>{1, 2, 1, 2}); // counts ignore the filter

    s.show = {true, true, true, true};
    Update(s);
    CHECK(s.rows.size() == 6);
}

TEST_CASE("query: ripgrep smart-case substring")
{
    Fill();
    LogWindowState s;
    s.query = "open"; // lower case: any case
    Update(s);
    CHECK(Shown(s) == std::vector<std::string>{"opened vcan0", "cannot open can1"});
    s.query = "opcan"; // a substring, not a subsequence
    Update(s);
    CHECK(s.rows.empty());
    s.query = "Measurement"; // an upper-case letter: exact case
    Update(s);
    CHECK(s.rows.empty());
    s.query = "started";
    Update(s);
    CHECK(Shown(s) == std::vector<std::string>{"measurement started"});
    s.query = "zzz";
    Update(s);
    CHECK(s.rows.empty());
}

TEST_CASE("incremental filtering matches only new lines")
{
    Fill();
    LogWindowState s;
    s.query = "open";
    Update(s);
    REQUIRE(Shown(s).size() == 2);
    {
        // Change an old line behind the window's back: an incremental update must not re-match it.
        LogState& log = GetLogState();
        const std::lock_guard lock(log.mutex);
        log.entries[log.head + 1].text = "renamed";
    }
    LogInfo("open again");
    LogInfo("unrelated");
    Update(s);
    CHECK(s.rows.size() == 3); // old match kept, one new match appended
    CHECK(Shown(s).back() == "open again");
    CHECK(s.counts[static_cast<size_t>(LogFilterLevel::kInfo)] == 4);

    s.query = "ope"; // query change: full refilter now drops the renamed line
    Update(s);
    CHECK(Shown(s) == std::vector<std::string>{"cannot open can1", "open again"});

    LogClear();
    Update(s);
    CHECK(s.rows.empty());
    CHECK(s.counts == std::array<size_t, 4>{});
}

TEST_CASE("ring wrap evicts rows and counts")
{
    LogClear();
    LogWindowState s;
    LogError("first error");
    Update(s);
    for (size_t i = 0; i < LogState::kCapacity; ++i)
    {
        LogInfo("x");
    }
    Update(s);
    CHECK(s.counts == std::array<size_t, 4>{0, LogState::kCapacity, 0, 0});
    CHECK(s.rows.size() == LogState::kCapacity);
    LogWarning("w");
    Update(s);
    CHECK(s.counts == std::array<size_t, 4>{0, LogState::kCapacity - 1, 1, 0});
    CHECK(s.rows.size() == LogState::kCapacity);
}
