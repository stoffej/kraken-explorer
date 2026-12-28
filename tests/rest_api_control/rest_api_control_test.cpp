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

bool Has(const std::string& body, std::string_view s)
{
    return body.find(s) != std::string::npos;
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
    Fixture f;
    std::string body = f.Req("POST", "/generator/add", R"({"message":"Nope"})");
    CHECK(f.status == 400);
    f.Req("POST", "/generator/add", R"({"id":"zz"})");
    CHECK(f.status == 400);
    f.Req("POST", "/generator/add", R"({"message":"Status","iface":"nope"})");
    CHECK(f.status == 400);
    body = f.Req("POST", "/generator/add", R"({"message":"Status","iface":"fake0","interval_ms":50})");
    CHECK(f.status == 200);
    CHECK(Has(body, "\"index\":0"));
    body = f.Req("POST", "/generator/add", R"({"id":"0x123","dlc":2,"iface":"fake0"})");
    CHECK(Has(body, "\"index\":1"));
    body = f.Req("GET", "/generator");
    CHECK(Has(body, R"("name":"Status","id":256,"iface":"fake0","interval_ms":50,"enabled":false)"));
    CHECK(Has(body, R"("name":"Manual","id":291)"));

    f.Req("POST", "/generator/signal", R"({"signal":"Status.Nope","value":1})");
    CHECK(f.status == 400);
    f.Req("POST", "/generator/signal", R"({"signal":"Status.Depth"})");
    CHECK(f.status == 400); // value missing
    f.Req("POST", "/generator/signal", R"({"signal":"Depth","value":100,"index":1})");
    CHECK(f.status == 400); // row 1 is not Status
    f.Req("POST", "/generator/signal", R"({"signal":"Depth","value":100})");
    CHECK(f.status == 200);
    const TxGenerator& gen = f.app.tx_generators[f.app.workspace.tabs[0].uid];
    CHECK(gen.rows[0].msg.data[0] == 0xE8); // 1000 raw
    CHECK(gen.rows[0].msg.data[1] == 0x03);

    f.Req("POST", "/generator/enable", R"({"index":0})");
    CHECK(f.status == 409); // no measurement
    f.Req("POST", "/measurement/start");
    REQUIRE(f.app.measuring);
    f.Req("POST", "/generator/enable", R"({"index":0,"interval_ms":20})");
    CHECK(f.status == 200);
    CHECK(gen.rows[0].enabled);
    CHECK(gen.rows[0].interval_ms == 20);
    f.Req("POST", "/generator/enable", R"({"index":0,"enabled":false})");
    CHECK_FALSE(gen.rows[0].enabled);

    f.Req("POST", "/generator/remove", R"({"index":5})");
    CHECK(f.status == 400);
    body = f.Req("POST", "/generator/remove", R"({"index":0})");
    CHECK(f.status == 200);
    CHECK(gen.rows.size() == 1);
    f.Req("POST", "/generator/remove", R"({"index":0,"tab":"nope"})");
    CHECK(f.status == 400);
}

TEST_CASE("macros, script, settings")
{
    Fixture f;
    CHECK(f.Req("GET", "/macros") == "{\"macros\":[]}");
    f.Req("POST", "/macros/run", R"({"name":"m"})");
    CHECK(f.status == 400);
    Macro& m = f.app.macros.items.emplace_back();
    m.name = "m";
    m.steps.push_back({.kind = MacroStepKind::kWait, .wait_ms = 10000});
    f.Req("POST", "/macros/run", R"({"name":"m"})");
    CHECK(f.status == 200);
    CHECK(Has(f.Req("GET", "/macros"), R"({"name":"m","steps":1,"running":true})"));
    f.Req("POST", "/macros/run", R"({"name":"m"})");
    CHECK(f.status == 409);
    f.Req("POST", "/macros/stop", R"({"name":"m"})");
    CHECK_FALSE(m.running->load());

    f.Req("POST", "/script/file", R"({"path":"/nonexistent.py"})");
    CHECK(f.status == 400);
    std::ofstream(f.dir / "s.py", std::ios::binary) << "print(1)\n";
    f.Req("POST", "/script/file", std::format(R"({{"path":"{}","run":false,"autorun":true}})", (f.dir / "s.py").generic_string()));
    CHECK(f.status == 200);
    CHECK(f.app.script.code == "print(1)\n");
    CHECK(f.app.script.autorun);
    CHECK(Has(f.Req("GET", "/script/output"), "\"running\":false,\"autorun\":true"));
    f.Req("POST", "/script/stop");
    CHECK(f.status == 200);

    f.Req("POST", "/settings", R"({"theme":"blue"})");
    CHECK(f.status == 400);
    f.Req("POST", "/settings", R"({"font_scale":500})");
    CHECK(f.status == 400);
    CHECK(f.Req("POST", "/settings", R"({"theme":"dark","font_scale":120})") == R"({"theme":"dark","font_scale":120})");
    CHECK(f.app.settings.theme == ThemeMode::kDark);
    CHECK(f.Req("GET", "/settings") == R"({"theme":"dark","font_scale":120})");
}

TEST_CASE("workspace and tabs")
{
    Fixture f;
    f.Req("POST", "/workspace/save");
    CHECK(f.status == 400); // never saved
    const std::string ws = (f.dir / "w.kraken").generic_string();
    f.Req("POST", "/workspace/save", std::format(R"({{"path":"{}"}})", ws));
    CHECK(f.status == 200);
    CHECK(fs::exists(ws));
    f.Req("POST", "/workspace/open", R"({"path":"/nonexistent.kraken"})");
    CHECK(f.status == 400);
    f.Req("POST", "/workspace/open", std::format(R"({{"path":"{}"}})", ws));
    CHECK(f.status == 200);
    CHECK(f.app.settings.pending_open == ws);

    f.Req("POST", "/tab/close", R"({"index":0})");
    CHECK(f.status == 409); // the last one
    std::string body = f.Req("POST", "/tab/new", R"({"title":"Two"})");
    CHECK(Has(body, R"("tabs":["Trace","Two"],"current":1)"));
    f.Req("POST", "/tab/switch", R"({"title":"Nope"})");
    CHECK(f.status == 400);
    body = f.Req("POST", "/tab/switch", R"({"title":"Trace"})");
    CHECK(Has(body, "\"current\":0"));
    f.Req("POST", "/tab/rename", R"({"title":"Two"})");
    CHECK(f.status == 400); // name missing
    body = f.Req("POST", "/tab/rename", R"({"title":"Two","name":"Second"})");
    CHECK(Has(body, R"(["Trace","Second"])"));
    body = f.Req("POST", "/tab/close", R"({"title":"Second"})");
    CHECK(f.status == 200);
    CHECK(Has(f.Req("GET", "/tab"), R"("tabs":["Trace"])"));
}

TEST_CASE("graph export, convert, watch")
{
    Fixture f;
    f.Req("POST", "/graph", R"({"signals":"Status.Depth"})");
    REQUIRE(f.status == 200);
    f.Req("POST", "/graph/export", R"({"graph":"Graph 9","path":"x.csv"})");
    CHECK(f.status == 400);
    const std::string csv = (f.dir / "g.csv").generic_string();
    f.Req("POST", "/graph/export", std::format(R"({{"graph":"Graph 1","path":"{}"}})", csv));
    CHECK(f.status == 200);
    std::string head;
    std::getline(std::ifstream(csv) >> std::ws, head);
    CHECK(head == "signal,unit,time_s,value");
    f.Req("POST", "/graph/export", R"({"graph":"Graph 1","path":"/tmp/p.png"})");
    CHECK(f.app.workspace.tabs[0].graphs[0].png_path == "/tmp/p.png");

    // Add to, remove from and close an existing graph window.
    auto& graphs = f.app.workspace.tabs[0].graphs;
    std::string added = f.Req("POST", "/graph", R"({"signals":"Status.Rate","graph":"Graph 1"})");
    CHECK(f.status == 200);
    CHECK(Has(added, "\"graph\":\"Graph 1\""));
    REQUIRE(graphs.size() == 1); // no new window
    CHECK(graphs[0].signals.size() == 2);
    f.Req("POST", "/graph", R"({"signals":"Status.Rate","graph":"Graph 9"})");
    CHECK(f.status == 400);
    f.Req("POST", "/graph/remove", R"({"graph":"Graph 1","signals":"Status.Nope"})");
    CHECK(f.status == 400);
    added = f.Req("POST", "/graph/remove", R"({"graph":"Graph 1","signals":"Depth"})");
    CHECK(f.status == 200);
    CHECK(Has(added, R"("removed":["Status.Depth"])"));
    REQUIRE(graphs[0].signals.size() == 1);
    CHECK(graphs[0].signals[0].name == "Rate");
    f.Req("POST", "/graph/close", R"({"graph":"Graph"})");
    CHECK(f.status == 400); // no docked "Graph" in this fixture
    f.Req("POST", "/graph/close", R"({"graph":"Graph 1"})");
    CHECK(f.status == 200);
    CHECK_FALSE(graphs[0].open);
    graphs.emplace(graphs.begin()); // the docked "Graph" (id 0) has no close button
    f.Req("POST", "/graph/close", R"({"graph":"Graph"})");
    CHECK(f.status == 409);

    f.Req("POST", "/convert/database", R"({"in":"a.dbc"})");
    CHECK(f.status == 400);
    std::string body = f.Req("POST", "/convert/database",
                             std::format(R"({{"in":"{}","out":"{}"}})", (f.dir / "t.dbc").generic_string(), (f.dir / "t.dbf").generic_string()));
    CHECK(f.status == 200);
    CHECK(fs::exists(f.dir / "t.dbf"));
    f.Req("POST", "/convert/log", R"({"in":"a.asc","out":"b.xyz"})");
    CHECK(f.status == 400);
    CHECK(Has(f.Req("GET", "/convert/status"), "\"busy\":false"));

    f.Req("POST", "/watch/add", R"({"signals":"Status.Nope"})");
    CHECK(f.status == 400);
    f.Req("POST", "/watch/add", R"({"signals":"Status.Depth, Rate"})");
    CHECK(f.status == 200);
    BusMessage m{.id = 256};
    m.data[0] = 0x10; // 1000 m
    m.data[1] = 0x27;
    SetLength(m, 8);
    TraceAppend(f.app.trace, {&m, 1});
    WatchWindow& w = f.app.watch_windows[f.app.workspace.tabs[0].uid];
    CHECK(w.open);
    WatchIngest(w, f.app.setup, f.app.trace); // AppFrame does this every frame
    body = f.Req("GET", "/watch");
    CHECK(Has(body, R"({"signal":"Status.Depth","has_value":true,"value":1000,"min":1000,"max":1000,"count":1})"));
    CHECK(Has(body, R"("signal":"Status.Rate")"));
    f.Req("POST", "/watch/reset");
    CHECK(Has(f.Req("GET", "/watch"), "\"count\":0"));
}
