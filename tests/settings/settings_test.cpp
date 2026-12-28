// Settings in the ImGui ini ([Kraken][Settings]) and workspace .kraken v2 round trips.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "test_env.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>
#include <vector>

#include <imgui.h>

#include "app.h"
#include "ui_test.h"

namespace
{

std::filesystem::path TempDir()
{
    auto dir = std::filesystem::temp_directory_path() / "kraken_settings_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

void Fill(App& app)
{
    app.settings.theme = ThemeMode::kDark;
    app.menu.canblaster = true;
    app.trace.max_size = 123456;
    app.menu.recent_files = {"/a/one.kraken", "/b/two.kraken"};
    app.recorder.config.folder = "/rec";
    app.recorder.config.file_name_pattern = "x_{date}";
    app.recorder.config.format = TraceFileFormat::kPcapNg;
    app.recorder.config.split_size_mb = 7;
    app.recorder.config.stay_armed = false;
    WorkspaceAddTab(app.workspace, "Trace", 3);
    WorkspaceAddTab(app.workspace, "My tab", 5);
    app.workspace.current = 1;
}

void Check(const App& app)
{
    CHECK(app.settings.theme == ThemeMode::kDark);
    CHECK(app.menu.canblaster);
    CHECK(app.trace.max_size == 123456);
    CHECK(app.menu.recent_files == std::vector<std::string>{"/a/one.kraken", "/b/two.kraken"});
    CHECK(app.recorder.config.folder == "/rec");
    CHECK(app.recorder.config.file_name_pattern == "x_{date}");
    CHECK(app.recorder.config.format == TraceFileFormat::kPcapNg);
    CHECK(app.recorder.config.split_size_mb == 7);
    CHECK_FALSE(app.recorder.config.stay_armed);
    REQUIRE(app.workspace.tabs.size() == 2);
    CHECK(app.workspace.tabs[0].uid == 3);
    CHECK(app.workspace.tabs[1].uid == 5);
    CHECK(app.workspace.tabs[1].title == "My tab");
    CHECK(app.workspace.current == 1);
    CHECK(app.workspace.next_uid == 6);
}

} // namespace

TEST_CASE("ini section round trip")
{
    App a;
    Fill(a);
    std::string ini;
    SettingsIniWrite(a, ini);

    App b;
    size_t pos = 0;
    while (pos < ini.size())
    {
        const size_t nl = ini.find('\n', pos);
        SettingsIniReadLine(b, std::string_view(ini).substr(pos, nl - pos));
        pos = nl + 1;
    }
    Check(b);
}

TEST_CASE("UDS transport and named ECUs round trip")
{
    App a;
    a.settings.uds_addr_ext = true;
    a.uds.fd = true;
    a.uds.tx_len_idx = 7;
    a.uds.padding = "AA";
    a.uds.p2 = "2000";
    a.uds.tester = "F5";
    UdsLearnerAdd(a.uds.learner, {.iface = 0, .extended = true, .tx_id = 0x18DA10F1, .rx_id = 0x18DAF110, .name = "PCU"});
    UdsLearnerAdd(a.uds.learner, {.iface = 0, .tx_id = 0x7E0, .rx_id = 0x7E8}); // unnamed: not persisted
    std::string ini;
    SettingsIniWrite(a, ini);
    CHECK(ini.find("uds/addr_ext=1\n") != std::string::npos);
    CHECK(ini.find("uds/ecu=0 1 18DA10F1 18DAF110 PCU\n") != std::string::npos);
    CHECK(ini.find("18DAF110 7E0") == std::string::npos); // the unnamed one is absent

    App b;
    size_t pos = 0;
    while (pos < ini.size())
    {
        const size_t nl = ini.find('\n', pos);
        SettingsIniReadLine(b, std::string_view(ini).substr(pos, nl - pos));
        pos = nl + 1;
    }
    CHECK(b.settings.uds_addr_ext);
    CHECK(b.uds.fd);
    CHECK(b.uds.tx_len_idx == 7);
    CHECK(b.uds.padding == "AA");
    CHECK(b.uds.p2 == "2000");
    CHECK(b.uds.tester == "F5");
    REQUIRE(b.uds.learner.ecus.size() == 1);
    CHECK(b.uds.learner.ecus[0].name == "PCU");
    CHECK(b.uds.learner.ecus[0].tx_id == 0x18DA10F1);
    CHECK(b.uds.learner.ecus[0].extended);
}

TEST_CASE("text size: default 110 %, round trip")
{
    App a;
    CHECK(a.settings.font_scale_pct == 110);
    a.settings.font_scale_pct = 150;
    std::string ini;
    SettingsIniWrite(a, ini);
    CHECK(ini.find("ui/font_scale=150\n") != std::string::npos);
    App b;
    SettingsIniReadLine(b, "ui/font_scale=150");
    CHECK(b.settings.font_scale_pct == 150);
    SettingsIniReadLine(b, "ui/font_scale=big");
    CHECK(b.settings.font_scale_pct == 150);
}

TEST_CASE("malformed ini lines are ignored")
{
    App app;
    for (const char* line : {"ui/theme=purple", "workspace/tab=abc Trace", "workspace/tab=0 Zero", "workspace/tab=4",
                             "recording/splitSizeMb=-3", "recording/format=wav", "workspace/currentTab=9", "garbage"})
    {
        SettingsIniReadLine(app, line);
    }
    CHECK(app.settings.theme == ThemeMode::kSystem);
    CHECK(app.workspace.tabs.empty());
    CHECK(app.recorder.config.split_size_mb == 0);
    CHECK(app.recorder.config.format == TraceFileFormat::kVectorAsc);
    SettingsIniReadLine(app, "workspace/tab=2 A");
    SettingsIniReadLine(app, "workspace/tab=2 Duplicate");
    CHECK(app.workspace.tabs.size() == 1);
}

TEST_CASE("strip removes only the Kraken sections")
{
    const std::string ini = "[Window][A]\nPos=1,2\n\n[Kraken][Settings]\nui/theme=dark\n\n[Docking][Data]\nDockSpace ID=0x1\n";
    CHECK(SettingsStripIni(ini) == "[Window][A]\nPos=1,2\n\n[Docking][Data]\nDockSpace ID=0x1\n");
}

TEST_CASE("settings_init + settings_save persist through the ini handler")
{
    const auto dir = TempDir();
    TestSetenv("XDG_CONFIG_HOME", dir);
    {
        ImGui::CreateContext();
        auto a = std::make_unique<App>();
        SettingsInit(*a);
        CHECK(a->settings.ini_path == (dir / "kraken-explorer" / "kraken-explorer.ini").string());
        Fill(*a);
        SettingsSave(*a);
        ImGui::DestroyContext(); // before the App: the handler points at it
    }
    ImGui::CreateContext();
    auto b = std::make_unique<App>();
    SettingsInit(*b);
    Check(*b);
    ImGui::DestroyContext();
}

// A docked layout in ImGui's own .ini format, exactly as SaveIniSettingsToMemory writes it
// back without a frame (no host Window= on the dockspace).
constexpr const char* kLayoutIni = "[Window][Trace@3]\n"
                                   "Pos=0,19\n"
                                   "Size=1280,500\n"
                                   "Collapsed=0\n"
                                   "DockId=0x00000001,0\n"
                                   "\n"
                                   "[Docking][Data]\n"
                                   "DockSpace   ID=0x8B93E3BD Pos=0,19 Size=1280,781 Split=Y\n"
                                   "  DockNode  ID=0x00000001 Parent=0x8B93E3BD SizeRef=1280,500 Selected=0x1C33C293\n"
                                   "  DockNode  ID=0x00000002 Parent=0x8B93E3BD SizeRef=1280,279\n"
                                   "\n";

TEST_CASE("workspace v2 save + load")
{
    const auto dir = TempDir();
    const std::string path = (dir / "ws.kraken").string();
    ImGui::CreateContext();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable; // else [Docking] is neither read nor written
    {
        App a;
        Fill(a);
        SetupInterface intf{.driver = "SocketCAN", .name = "vcan0", .bitrate = 250000};
        a.setup.networks.push_back({.name = "Net A", .interfaces = {intf}});
        TxCyclic row{.name = "Ping", .interval_ms = 250};
        row.msg.id = 0x123;
        row.msg.len = 2;
        row.msg.data[1] = 0xAB;
        a.tx_generators[5].rows.push_back(row);
        ImGui::LoadIniSettingsFromMemory(kLayoutIni); // as a running app would have it
        REQUIRE(WorkspaceSave(a, path));
        CHECK(a.settings.workspace_path == path);
        CHECK(a.menu.recent_files.front() == path);
    }
    std::ifstream f(path);
    const std::string xml((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(xml.find("workspace-version=\"2\"") != std::string::npos);
    CHECK(xml.find("<layout>") != std::string::npos);
    CHECK(xml.find("[Kraken]") == std::string::npos);
    CHECK(xml.find(kLayoutIni) != std::string::npos);

    ImGui::DestroyContext(); // the load must bring the layout back into a fresh context
    ImGui::CreateContext();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    App b;
    b.workspace.next_uid = 9;
    REQUIRE(WorkspaceLoad(b, path));
    REQUIRE(b.setup.networks.size() == 1);
    CHECK(b.setup.networks[0].name == "Net A");
    REQUIRE(b.setup.networks[0].interfaces.size() == 1);
    CHECK(b.setup.networks[0].interfaces[0].name == "vcan0");
    CHECK(b.setup.networks[0].interfaces[0].bitrate == 250000);
    REQUIRE(b.workspace.tabs.size() == 2);
    CHECK(b.workspace.tabs[1].uid == 5);
    CHECK(b.workspace.tabs[1].title == "My tab");
    CHECK(b.workspace.current == 0);
    CHECK(b.workspace.next_uid == 9);
    CHECK_FALSE(b.tx_generators.contains(3)); // no generator saved for that tab
    REQUIRE(b.tx_generators[5].rows.size() == 1);
    CHECK(b.tx_generators[5].rows[0].name == "Ping");
    CHECK(b.tx_generators[5].rows[0].interval_ms == 250);
    CHECK(b.tx_generators[5].rows[0].msg.id == 0x123);
    CHECK(b.tx_generators[5].rows[0].msg.data[1] == 0xAB);
    CHECK(b.settings.workspace_path == path);

    // Save again after the load: byte-identical file (setup, tabs and layout ini).
    const std::string path2 = (dir / "ws2.kraken").string();
    REQUIRE(WorkspaceSave(b, path2));
    std::ifstream f2(path2);
    const std::string xml2((std::istreambuf_iterator<char>(f2)), std::istreambuf_iterator<char>());
    CHECK(xml2 == xml);

    std::ofstream(dir / "v1.kraken") << "<kraken-workspace workspace-version=\"1\"><setup/></kraken-workspace>";
    CHECK_FALSE(WorkspaceLoad(b, (dir / "v1.kraken").string()));
    CHECK_FALSE(WorkspaceLoad(b, (dir / "missing.kraken").string()));
    CHECK(b.setup.networks.size() == 1); // untouched by the failed loads
    ImGui::DestroyContext();
}

TEST_CASE("settings dialog: Cancel reverts the live theme and text size")
{
    const UiTest ui;
    ImGuiIO& io = ImGui::GetIO();
    App app;
    app.settings.theme = ThemeMode::kLight;
    app.settings.font_scale_pct = 110;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        DrawSettingsDialog(app, app.settings_dialog);
        ImGui::EndFrame();
        app.menu.pending.reset();
    };
    frame(); // closed: the live theme is left alone (it was reverted to the defaults every frame)
    frame();
    CHECK(app.settings.theme == ThemeMode::kLight);
    CHECK(app.settings.font_scale_pct == 110);
    app.menu.pending.set(static_cast<std::size_t>(Command::kSettings));
    frame();
    frame();
    app.settings.theme = ThemeMode::kDark; // as the combos set them
    app.settings.font_scale_pct = 150;
    SettingsApplyTheme(app);
    frame();
    CHECK(ImGui::GetStyle().FontScaleMain == doctest::Approx(1.5f));

    io.AddKeyEvent(ImGuiKey_Escape, true); // Cancel
    frame();
    io.AddKeyEvent(ImGuiKey_Escape, false);
    frame();
    CHECK(app.settings.theme == ThemeMode::kLight);
    CHECK(app.settings.font_scale_pct == 110);
    CHECK(ImGui::GetStyle().FontScaleMain == doctest::Approx(1.1f));
    ImGui::NewFrame();
    CHECK_FALSE(ImGui::IsPopupOpen("Settings")); // needs a current window
    ImGui::EndFrame();

}

TEST_CASE("workspace dirty: tabs or setup differ from the snapshot")
{
    ImGui::CreateContext();
    App app;
    Fill(app);
    CHECK_FALSE(WorkspaceDirty(app)); // no snapshot taken yet
    app.settings.saved_snapshot = WorkspaceSnapshot(app);
    CHECK_FALSE(WorkspaceDirty(app));
    app.workspace.tabs[1].title = "Renamed";
    CHECK(WorkspaceDirty(app));
    app.workspace.tabs[1].title = "My tab";
    CHECK_FALSE(WorkspaceDirty(app));
    app.setup.networks.push_back({.name = "Net B"});
    CHECK(WorkspaceDirty(app));
    ImGui::DestroyContext();
}

TEST_CASE("workspace dirty: a signal added to a graph")
{
    ImGui::CreateContext();
    App app;
    Fill(app);
    app.workspace.tabs[1].graphs.emplace_back();
    app.settings.saved_snapshot = WorkspaceSnapshot(app);
    CHECK_FALSE(WorkspaceDirty(app));
    GraphSignal s;
    s.kind = GraphSignalKind::kBusLoad;
    app.workspace.tabs[1].graphs[0].signals.push_back(s);
    CHECK(WorkspaceDirty(app));
    app.workspace.tabs[1].graphs[0].signals.clear();
    CHECK_FALSE(WorkspaceDirty(app));
    app.workspace.tabs[1].graphs[0].statistics = true;
    CHECK(WorkspaceDirty(app));
    ImGui::DestroyContext();
}

TEST_CASE("workspace graphs: saved per tab, older workspaces without <graph> load as before")
{
    const auto dir = TempDir();
    ImGui::CreateContext();
    {
        App a;
        Fill(a);
        GraphState& g = a.workspace.tabs[1].graphs.emplace_back();
        g.view = GraphView::kGauge;
        g.statistics = true;
        a.workspace.tabs[1].graphs.emplace_back().id = 2;
        REQUIRE(WorkspaceSave(a, (dir / "g.kraken").string()));
    }
    App b;
    REQUIRE(WorkspaceLoad(b, (dir / "g.kraken").string()));
    REQUIRE(b.workspace.tabs.size() == 2);
    CHECK(b.workspace.tabs[0].graphs.empty());
    REQUIRE(b.workspace.tabs[1].graphs.size() == 2);
    CHECK(b.workspace.tabs[1].graphs[0].view == GraphView::kGauge);
    CHECK(b.workspace.tabs[1].graphs[0].statistics);
    CHECK(b.workspace.tabs[1].graphs[1].id == 2);

    std::ofstream(dir / "old.kraken") << "<kraken-workspace workspace-version=\"2\"><tabs><tab title=\"Old\" uid=\"4\"/>"
                                           "</tabs><setup/></kraken-workspace>";
    App c;
    REQUIRE(WorkspaceLoad(c, (dir / "old.kraken").string()));
    REQUIRE(c.workspace.tabs.size() == 1);
    CHECK(c.workspace.tabs[0].title == "Old");
    CHECK(c.workspace.tabs[0].graphs.empty()); // the frame adds the default graph, as before
    ImGui::DestroyContext();
}

TEST_CASE("workspace load: garbage, truncated and foreign files are refused and leave the app untouched")
{
    const auto dir = TempDir();
    ImGui::CreateContext();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    App a;
    Fill(a);
    a.setup.networks.push_back({.name = "Keep"});
    const std::string good = (dir / "good.kraken").string();
    REQUIRE(WorkspaceSave(a, good));
    std::ifstream f(good);
    const std::string xml((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());

    const std::vector<std::pair<const char*, std::string>> bad = {
        {"empty", ""},
        {"garbage", "not xml at all \x01\x02"},
        {"truncated", xml.substr(0, xml.size() / 2)},
        {"wrong root", "<other workspace-version=\"2\"><setup/></other>"},
        {"future version", "<kraken-workspace workspace-version=\"99\"><setup/></kraken-workspace>"},
        {"no version", "<kraken-workspace><setup/></kraken-workspace>"},
        {"version text", "<kraken-workspace workspace-version=\"two\"><setup/></kraken-workspace>"},
        {"binary", std::string(4096, '\0')},
    };
    for (const auto& [name, content] : bad)
    {
        CAPTURE(name);
        const std::string path = (dir / (std::string(name) + ".kraken")).string();
        {
            std::ofstream out(path, std::ios::binary);
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        App b;
        Fill(b);
        b.setup.networks.push_back({.name = "Keep"});
        CHECK_FALSE(WorkspaceLoad(b, path));
        Check(b);
        REQUIRE(b.setup.networks.size() == 1);
        CHECK(b.setup.networks[0].name == "Keep");
        CHECK(b.settings.workspace_path != path);
    }
    // A directory is no workspace either.
    App c;
    Fill(c);
    CHECK_FALSE(WorkspaceLoad(c, dir.string()));
    Check(c);
    ImGui::DestroyContext();
}
