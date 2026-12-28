// REST API control routes: generator, macros, script, workspace / tabs, graph export, convert,
// watch, settings. Route handling only, on the test thread as the main thread.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include "app.h"
#include "core/rest_api.h"
#include "drivers/driver.h"
#include "ui_test.h" // kFakeDriver

namespace
{

namespace fs = std::filesystem;

bool Has(const std::string& body, std::string_view part)
{
    return body.find(part) != std::string::npos;
}

// One tab, the fake interface and a DBC with Status (Depth, Rate) loaded on it.
struct Fixture
{
    UiTest ui{ImVec2(800.0f, 600.0f), true, true};
    App app;
    fs::path dir = fs::temp_directory_path() / "kraken_rest_api_control_test";
    int status = 0;

    Fixture()
    {
        fs::create_directories(dir);
        WorkspaceAddTab(app.workspace);
        Iface& i = app.ifaces.emplace_back();
        i.ops = &kFakeDriver;
        i.info.name = "fake0";
        std::ofstream(dir / "t.dbc") << "VERSION \"\"\n\nBU_: N\n\nBO_ 256 Status: 8 N\n"
                                        " SG_ Depth : 0|16@1+ (0.1,0) [0|6553.5] \"m\" N\n"
                                        " SG_ Rate : 16|8@1+ (1,0) [0|255] \"bpm\" N\n";
        RestApiHandle(app, "POST", "/interface", R"({"name":"fake0"})", status);
        RestApiHandle(app, "POST", "/database", std::format(R"({{"path":"{}","iface":"fake0"}})", (dir / "t.dbc").generic_string()), status);
        REQUIRE(status == 200);
    }
    ~Fixture()
    {
        AppMeasurementStop(app);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::string Req(std::string_view method, std::string_view path, std::string_view body = "")
    {
        return RestApiHandle(app, method, path, body, status);
    }
};

} // namespace

TEST_CASE("generator: add, list, signal value, enable, remove")
{
    Fixture fixture;
    std::string body = fixture.Req("POST", "/generator/add", R"({"message":"Nope"})");
    CHECK(fixture.status == 400);
    fixture.Req("POST", "/generator/add", R"({"id":"zz"})");
    CHECK(fixture.status == 400);
    fixture.Req("POST", "/generator/add", R"({"message":"Status","iface":"nope"})");
    CHECK(fixture.status == 400);
    body = fixture.Req("POST", "/generator/add", R"({"message":"Status","iface":"fake0","interval_ms":50})");
    CHECK(fixture.status == 200);
    CHECK(Has(body, "\"index\":0"));
    body = fixture.Req("POST", "/generator/add", R"({"id":"0x123","dlc":2,"iface":"fake0"})");
    CHECK(Has(body, "\"index\":1"));
    body = fixture.Req("GET", "/generator");
    CHECK(Has(body, R"("name":"Status","id":256,"iface":"fake0","interval_ms":50,"enabled":false)"));
    CHECK(Has(body, R"("name":"Manual","id":291)"));

    fixture.Req("POST", "/generator/signal", R"({"signal":"Status.Nope","value":1})");
    CHECK(fixture.status == 400);
    fixture.Req("POST", "/generator/signal", R"({"signal":"Status.Depth"})");
    CHECK(fixture.status == 400); // value missing
    fixture.Req("POST", "/generator/signal", R"({"signal":"Depth","value":100,"index":1})");
    CHECK(fixture.status == 400); // row 1 is not Status
    fixture.Req("POST", "/generator/signal", R"({"signal":"Depth","value":100})");
    CHECK(fixture.status == 200);
    const TxGenerator& gen = fixture.app.tx_generators[fixture.app.workspace.tabs[0].uid];
    CHECK(gen.rows[0].msg.data[0] == 0xE8); // 1000 raw
    CHECK(gen.rows[0].msg.data[1] == 0x03);

    fixture.Req("POST", "/generator/enable", R"({"index":0})");
    CHECK(fixture.status == 409); // no measurement
    fixture.Req("POST", "/measurement/start");
    REQUIRE(fixture.app.measuring);
    fixture.Req("POST", "/generator/enable", R"({"index":0,"interval_ms":20})");
    CHECK(fixture.status == 200);
    CHECK(gen.rows[0].enabled);
    CHECK(gen.rows[0].interval_ms == 20);
    fixture.Req("POST", "/generator/enable", R"({"index":0,"enabled":false})");
    CHECK_FALSE(gen.rows[0].enabled);

    fixture.Req("POST", "/generator/remove", R"({"index":5})");
    CHECK(fixture.status == 400);
    body = fixture.Req("POST", "/generator/remove", R"({"index":0})");
    CHECK(fixture.status == 200);
    CHECK(gen.rows.size() == 1);
    fixture.Req("POST", "/generator/remove", R"({"index":0,"tab":"nope"})");
    CHECK(fixture.status == 400);
}

TEST_CASE("macros, script, settings")
{
    Fixture fixture;
    CHECK(fixture.Req("GET", "/macros") == "{\"macros\":[]}");
    fixture.Req("POST", "/macros/run", R"({"name":"m"})");
    CHECK(fixture.status == 400);
    Macro& macro = fixture.app.macros.items.emplace_back();
    macro.name = "m";
    macro.steps.push_back({.kind = MacroStepKind::kWait, .wait_ms = 10000});
    fixture.Req("POST", "/macros/run", R"({"name":"m"})");
    CHECK(fixture.status == 200);
    CHECK(Has(fixture.Req("GET", "/macros"), R"({"name":"m","steps":1,"running":true})"));
    fixture.Req("POST", "/macros/run", R"({"name":"m"})");
    CHECK(fixture.status == 409);
    fixture.Req("POST", "/macros/stop", R"({"name":"m"})");
    CHECK_FALSE(macro.running->load());

    fixture.Req("POST", "/script/file", R"({"path":"/nonexistent.py"})");
    CHECK(fixture.status == 400);
    std::ofstream(fixture.dir / "s.py", std::ios::binary) << "print(1)\n";
    fixture.Req("POST", "/script/file", std::format(R"({{"path":"{}","run":false,"autorun":true}})", (fixture.dir / "s.py").generic_string()));
    CHECK(fixture.status == 200);
    CHECK(fixture.app.script.code == "print(1)\n");
    CHECK(fixture.app.script.autorun);
    CHECK(Has(fixture.Req("GET", "/script/output"), "\"running\":false,\"autorun\":true"));
    fixture.Req("POST", "/script/stop");
    CHECK(fixture.status == 200);

    fixture.Req("POST", "/settings", R"({"theme":"blue"})");
    CHECK(fixture.status == 400);
    fixture.Req("POST", "/settings", R"({"font_scale":500})");
    CHECK(fixture.status == 400);
    CHECK(fixture.Req("POST", "/settings", R"({"theme":"dark","font_scale":120})") == R"({"theme":"dark","font_scale":120})");
    CHECK(fixture.app.settings.theme == ThemeMode::kDark);
    CHECK(fixture.Req("GET", "/settings") == R"({"theme":"dark","font_scale":120})");
}

TEST_CASE("workspace and tabs")
{
    Fixture fixture;
    fixture.Req("POST", "/workspace/save");
    CHECK(fixture.status == 400); // never saved
    const std::string workspace_path = (fixture.dir / "w.kraken").generic_string();
    fixture.Req("POST", "/workspace/save", std::format(R"({{"path":"{}"}})", workspace_path));
    CHECK(fixture.status == 200);
    CHECK(fs::exists(workspace_path));
    fixture.Req("POST", "/workspace/open", R"({"path":"/nonexistent.kraken"})");
    CHECK(fixture.status == 400);
    fixture.Req("POST", "/workspace/open", std::format(R"({{"path":"{}"}})", workspace_path));
    CHECK(fixture.status == 200);
    CHECK(fixture.app.settings.pending_open == workspace_path);

    fixture.Req("POST", "/tab/close", R"({"index":0})");
    CHECK(fixture.status == 409); // the last one
    std::string body = fixture.Req("POST", "/tab/new", R"({"title":"Two"})");
    CHECK(Has(body, R"("tabs":["Trace","Two"],"current":1)"));
    fixture.Req("POST", "/tab/switch", R"({"title":"Nope"})");
    CHECK(fixture.status == 400);
    body = fixture.Req("POST", "/tab/switch", R"({"title":"Trace"})");
    CHECK(Has(body, "\"current\":0"));
    fixture.Req("POST", "/tab/rename", R"({"title":"Two"})");
    CHECK(fixture.status == 400); // name missing
    body = fixture.Req("POST", "/tab/rename", R"({"title":"Two","name":"Second"})");
    CHECK(Has(body, R"(["Trace","Second"])"));
    body = fixture.Req("POST", "/tab/close", R"({"title":"Second"})");
    CHECK(fixture.status == 200);
    CHECK(Has(fixture.Req("GET", "/tab"), R"("tabs":["Trace"])"));
}

TEST_CASE("graph export, convert, watch")
{
    Fixture fixture;
    fixture.Req("POST", "/graph", R"({"signals":"Status.Depth"})");
    REQUIRE(fixture.status == 200);
    fixture.Req("POST", "/graph/export", R"({"graph":"Graph 9","path":"x.csv"})");
    CHECK(fixture.status == 400);
    const std::string csv = (fixture.dir / "g.csv").generic_string();
    fixture.Req("POST", "/graph/export", std::format(R"({{"graph":"Graph 1","path":"{}"}})", csv));
    CHECK(fixture.status == 200);
    std::string head;
    std::getline(std::ifstream(csv) >> std::ws, head);
    CHECK(head == "signal,unit,time_s,value");
    fixture.Req("POST", "/graph/export", R"({"graph":"Graph 1","path":"/tmp/p.png"})");
    CHECK(fixture.app.workspace.tabs[0].graphs[0].png_path == "/tmp/p.png");

    // Add to, remove from and close an existing graph window.
    auto& graphs = fixture.app.workspace.tabs[0].graphs;
    std::string added = fixture.Req("POST", "/graph", R"({"signals":"Status.Rate","graph":"Graph 1"})");
    CHECK(fixture.status == 200);
    CHECK(Has(added, "\"graph\":\"Graph 1\""));
    REQUIRE(graphs.size() == 1); // no new window
    CHECK(graphs[0].signals.size() == 2);
    fixture.Req("POST", "/graph", R"({"signals":"Status.Rate","graph":"Graph 9"})");
    CHECK(fixture.status == 400);
    fixture.Req("POST", "/graph/remove", R"({"graph":"Graph 1","signals":"Status.Nope"})");
    CHECK(fixture.status == 400);
    added = fixture.Req("POST", "/graph/remove", R"({"graph":"Graph 1","signals":"Depth"})");
    CHECK(fixture.status == 200);
    CHECK(Has(added, R"("removed":["Status.Depth"])"));
    REQUIRE(graphs[0].signals.size() == 1);
    CHECK(graphs[0].signals[0].name == "Rate");
    fixture.Req("POST", "/graph/close", R"({"graph":"Graph"})");
    CHECK(fixture.status == 400); // no docked "Graph" in this fixture
    fixture.Req("POST", "/graph/close", R"({"graph":"Graph 1"})");
    CHECK(fixture.status == 200);
    CHECK_FALSE(graphs[0].open);
    graphs.emplace(graphs.begin()); // the docked "Graph" (id 0) has no close button
    fixture.Req("POST", "/graph/close", R"({"graph":"Graph"})");
    CHECK(fixture.status == 409);

    fixture.Req("POST", "/convert/database", R"({"in":"a.dbc"})");
    CHECK(fixture.status == 400);
    std::string body = fixture.Req("POST", "/convert/database",
                             std::format(R"({{"in":"{}","out":"{}"}})", (fixture.dir / "t.dbc").generic_string(), (fixture.dir / "t.dbf").generic_string()));
    CHECK(fixture.status == 200);
    CHECK(fs::exists(fixture.dir / "t.dbf"));
    fixture.Req("POST", "/convert/log", R"({"in":"a.asc","out":"b.xyz"})");
    CHECK(fixture.status == 400);
    CHECK(Has(fixture.Req("GET", "/convert/status"), "\"busy\":false"));

    fixture.Req("POST", "/watch/add", R"({"signals":"Status.Nope"})");
    CHECK(fixture.status == 400);
    fixture.Req("POST", "/watch/add", R"({"signals":"Status.Depth, Rate"})");
    CHECK(fixture.status == 200);
    BusMessage message{.id = 256};
    message.data[0] = 0x10; // 1000 m
    message.data[1] = 0x27;
    SetLength(message, 8);
    TraceAppend(fixture.app.trace, {&message, 1});
    WatchWindow& watch_window = fixture.app.watch_windows[fixture.app.workspace.tabs[0].uid];
    CHECK(watch_window.open);
    WatchIngest(watch_window, fixture.app.setup, fixture.app.trace); // AppFrame does this every frame
    body = fixture.Req("GET", "/watch");
    CHECK(Has(body, R"({"signal":"Status.Depth","has_value":true,"value":1000,"min":1000,"max":1000,"count":1})"));
    CHECK(Has(body, R"("signal":"Status.Rate")"));
    fixture.Req("POST", "/watch/reset");
    CHECK(Has(fixture.Req("GET", "/watch"), "\"count\":0"));
}
