// REST API routes of Replay, the Trace window and Value Search (core/rest_api_replay.cpp).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <thread>

#include <unistd.h>

#include "app.h"
#include "core/rest_api.h"
#include "test_env.h"
#include "ui/workspace_tabs.h"

namespace
{

// RestApiHandle without [[nodiscard]]: many checks only look at the status.
std::string Api(App& app, std::string_view method, std::string_view path, std::string_view body, int& status)
{
    return RestApiHandle(app, method, path, body, status);
}

bool Has(const std::string& body, std::string_view part)
{
    return body.find(part) != std::string::npos;
}

std::filesystem::path WriteCandump()
{
    TestSetenv("XDG_CACHE_HOME", std::filesystem::temp_directory_path()); // frame caches go there
    const auto path = std::filesystem::temp_directory_path()
        / std::format("rest_replay_{}_{:08x}.candump", getpid(), std::random_device{}());
    std::ofstream(path) << "(1700000000.000000) vcan0 123#0102\n"
                           "(1700000000.100000) vcan0 456#AABBCC\n"
                           "(1700000000.200000) vcan1 123#0103\n"
                           "(1700000000.300000) vcan0 7E8#01FF\n";
    return path;
}

// GET /replay until the load has landed.
std::string Load(App& app, const std::filesystem::path& path)
{
    int status = 0;
    std::string body = Api(app, "POST", "/replay/load", std::format(R"({{"path":{}}})", JsonString(path.string())), status);
    REQUIRE(status == 200);
    const auto t0 = std::chrono::steady_clock::now();
    while (Has(body, "\"loading\":true") && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        body = Api(app, "GET", "/replay", "", status);
    }
    return body;
}

} // namespace

TEST_CASE("replay routes: errors without a tab, a file or a load")
{
    App app;
    int status = 0;
    Api(app, "GET", "/replay", "", status);
    CHECK(status == 409); // no workspace tab
    WorkspaceAddTab(app.workspace);
    std::string body = Api(app, "GET", "/replay", "", status);
    CHECK(status == 200);
    CHECK(Has(body, "\"open\":false"));
    CHECK(Has(body, "\"frames\":0"));
    Api(app, "POST", "/replay/load", R"({"path":"/nonexistent.asc"})", status);
    CHECK(status == 400);
    Api(app, "POST", "/replay/play", "", status);
    CHECK(status == 409);
    Api(app, "POST", "/replay/pause", "", status);
    CHECK(status == 409);
    Api(app, "POST", "/replay/config", R"({"speed":20})", status);
    CHECK(status == 400);
    Api(app, "POST", "/replay/config", R"({"from":"abc"})", status);
    CHECK(status == 400);
    Api(app, "POST", "/replay/channel", R"({"channel":"vcan9"})", status);
    CHECK(status == 400);
    Api(app, "POST", "/replay/nope", "", status);
    CHECK(status == 404);
}

TEST_CASE("replay routes: load, config, channel, step / pause / stop")
{
    App app;
    WorkspaceAddTab(app.workspace);
    const auto path = WriteCandump();
    std::string body = Load(app, path);
    CHECK(Has(body, "\"open\":true"));
    CHECK(Has(body, "\"frames\":4"));
    CHECK(Has(body, R"("name":"vcan0")"));
    CHECK(Has(body, R"("name":"vcan1")"));

    int status = 0;
    body = Api(app, "POST", "/replay/config", R"({"speed":2.5,"loop":true,"from":"0.1","break_at":"0.2"})", status);
    CHECK(status == 200);
    const Replay& r = app.replays[WorkspaceCurrent(app.workspace)->uid];
    CHECK(r.speed == doctest::Approx(2.5));
    CHECK(r.loop);
    CHECK(r.range_from == "0.1");
    CHECK(r.break_at == "0.2");
    CHECK(Has(body, "\"play_frames\":3")); // from 0.1 s on
    Api(app, "POST", "/replay/config", R"({"from":"","loop":false})", status);
    CHECK(r.range_from.empty());
    CHECK_FALSE(r.loop);

    body = Api(app, "POST", "/replay/channel", R"({"channel":"vcan1","enabled":false})", status);
    CHECK(status == 200);
    CHECK(Has(body, R"("name":"vcan1","iface":"","enabled":false)"));
    Api(app, "POST", "/replay/channel", R"({"channel":0,"iface":"nope"})", status);
    CHECK(status == 400);

    body = Api(app, "POST", "/replay/step", "", status); // starts paused after one frame
    CHECK(status == 200);
    CHECK(Has(body, "\"running\":true"));
    Api(app, "POST", "/replay/play", "", status);
    CHECK(status == 409);
    Api(app, "POST", "/replay/config", R"({"speed":1})", status);
    CHECK(status == 409); // fixed while playing
    Api(app, "POST", "/replay/config", R"({"autoplay":true})", status);
    CHECK(status == 200);
    body = Api(app, "POST", "/replay/stop", "", status);
    CHECK(Has(body, "\"running\":false"));
    app.replays.clear();
    std::filesystem::remove(path);
}

TEST_CASE("trace routes: frames, filter, view, goto")
{
    App app;
    WorkspaceAddTab(app.workspace);
    int status = 0;
    BusMessage m{.id = 0x123, .ts_ns = 1'000'000'000};
    SetLength(m, 2);
    m.data[0] = 0xAB;
    TraceAppend(app.trace, {&m, 1});
    m.id = 0x456;
    m.ts_ns += 500'000'000;
    TraceAppend(app.trace, {&m, 1});

    std::string body = Api(app, "GET", "/trace/frames?last=1", "", status);
    CHECK(status == 200);
    CHECK(Has(body, R"("index":1,"ts_ns":1500000000,"t":0.5)"));
    CHECK(Has(body, R"("id":"0x456")"));
    CHECK(Has(body, R"("data":"AB 00")"));
    CHECK_FALSE(Has(body, "0x123"));
    body = Api(app, "GET", "/trace/frames?from=0&count=5", "", status);
    CHECK(Has(body, "0x123"));
    CHECK(Has(body, "0x456"));
    Api(app, "GET", "/trace/frames?last=x", "", status);
    CHECK(status == 400);

    body = Api(app, "POST", "/trace/filter", R"({"text":"45","tx":false,"hidden_ids":"0x123, 7E8"})", status);
    CHECK(status == 200);
    const TraceWindowState& s = app.trace_windows[WorkspaceCurrent(app.workspace)->uid];
    CHECK(s.filter.text == "45");
    CHECK_FALSE(s.filter.show_tx);
    CHECK(s.filter.hidden_ids == std::set<uint32_t>{0x123, 0x7E8});
    CHECK(Has(body, R"("hidden_ids":["0x123","0x7E8"])"));
    Api(app, "POST", "/trace/filter", R"({"hidden_ids":"xyz"})", status);
    CHECK(status == 400);
    Api(app, "POST", "/trace/filter", R"({"hidden_ifaces":"nope"})", status);
    CHECK(status == 400);
    CHECK(s.filter.hidden_ids.size() == 2); // a refused request changes nothing

    body = Api(app, "POST", "/trace/view", R"({"tab":"uds","view":"log"})", status);
    CHECK(status == 200);
    CHECK(s.tab == TraceTab::kUds);
    CHECK(s.modes[static_cast<int>(TraceTab::kUds)] == TraceViewMode::kRolling);
    Api(app, "POST", "/trace/view", R"({"tab":"can"})", status);
    CHECK(status == 400);

    Api(app, "POST", "/trace/goto", R"({"index":1})", status);
    CHECK(status == 200);
    CHECK(s.tab_goto == static_cast<int>(TraceTab::kMonitor));
    Api(app, "POST", "/trace/goto", R"({"index":7})", status);
    CHECK(status == 400);

    // Not mine: the existing routes still answer.
    Api(app, "POST", "/trace/clear", "", status);
    CHECK(status == 200);
}

TEST_CASE("value search routes: raw search over a loaded file, hits")
{
    App app;
    WorkspaceAddTab(app.workspace);
    const auto path = WriteCandump();
    Load(app, path);
    int status = 0;
    Api(app, "POST", "/value_search/raw", "{}", status);
    CHECK(status == 400);
    Api(app, "POST", "/value_search/raw", R"({"data":"0G"})", status);
    CHECK(status == 400);
    std::string body = Api(app, "POST", "/value_search/raw", R"({"id":"123","data":"01 ??"})", status);
    CHECK(status == 200);
    CHECK(Has(body, "\"raw\":true"));
    const auto t0 = std::chrono::steady_clock::now();
    do
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        body = Api(app, "GET", "/value_search/hits?count=1", "", status);
    } while (Has(body, "\"scanning\":true") && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));
    CHECK(status == 200);
    CHECK(Has(body, "\"hits\":2"));
    CHECK(Has(body, R"("list":[{"index":0,)"));
    CHECK_FALSE(Has(body, R"("index":2,)")); // count=1
    body = Api(app, "GET", "/value_search/hits?from=1", "", status);
    CHECK(Has(body, R"("list":[{"index":2,)"));
    app.value_searches.clear();
    app.replays.clear();
    std::filesystem::remove(path);
}
