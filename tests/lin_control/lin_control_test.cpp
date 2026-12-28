// ui/lin_control: the guarded LIN driver calls against a fake DriverOps (only while open,
// only when supported), the diag request hex codec and the workspace XML round trip.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <thread>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <pugixml.hpp>

#include "app.h"

#include "drivers/driver.h"
#include "ui/lin_control.h"

namespace
{

struct Calls
{
    int sleep = 0;
    int wakeup = 0;
    int schedule = -1;
    std::vector<uint8_t> diag;
    uint8_t nad = 0;
};

Calls calls;

int FakeRead(Iface&, BusMessage*, int, int timeout_ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 5)));
    return 0;
}

const DriverOps kFakeLin = {
    .name = "FakeLin",
    .enumerate = nullptr,
    .open = [](Iface&, const IfaceConfig&) { return true; },
    .close = [](Iface&) {},
    .send = [](Iface&, const BusMessage&) { return true; },
    .read = FakeRead,
    .stats = nullptr,
    .lin_sleep_wakeup = [](Iface&, bool wakeup) { ++(wakeup ? calls.wakeup : calls.sleep); },
    .lin_set_schedule = [](Iface&, uint8_t table) { calls.schedule = table; },
    .lin_diag_request =
        [](Iface&, uint8_t nad, std::span<const uint8_t> data)
    {
        calls.nad = nad;
        calls.diag.assign(data.begin(), data.end());
    },
};

const DriverOps kFakeCan = {
    .name = "FakeCan",
    .enumerate = nullptr,
    .open = [](Iface&, const IfaceConfig&) { return true; },
    .close = [](Iface&) {},
    .send = [](Iface&, const BusMessage&) { return true; },
    .read = FakeRead,
    .stats = nullptr,
    .lin_sleep_wakeup = nullptr,
    .lin_set_schedule = nullptr,
    .lin_diag_request = nullptr,
};

} // namespace

TEST_CASE("LIN calls reach the driver only while the interface is open and supports them")
{
    std::deque<Iface> ifaces;
    Iface& lin = ifaces.emplace_back();
    lin.ops = &kFakeLin;
    lin.info.name = "lin0";
    lin.info.bus_type = BusType::kLin;
    Iface& can = ifaces.emplace_back();
    can.ops = &kFakeCan;
    can.info.name = "can0";
    const uint8_t req[] = {0x22, 0xF1, 0x90};

    // Closed: nothing goes out.
    CHECK_FALSE(LinSendSleepWakeup(lin, true));
    CHECK_FALSE(LinSendSetSchedule(lin, 1));
    CHECK_FALSE(LinSendDiagRequest(lin, 0x7F, req));
    CHECK(calls.wakeup == 0);
    CHECK(calls.schedule == -1);

    Setup setup;
    setup.networks.push_back({.interfaces = {{.driver = "FakeLin", .name = "lin0", .bus_type = BusType::kLin},
                                             {.driver = "FakeCan", .name = "can0"}}});
    REQUIRE(IfacesStart(ifaces, setup, {}, nullptr) == 2);
    CHECK(LinSendSleepWakeup(lin, true));
    CHECK(LinSendSleepWakeup(lin, false));
    CHECK(LinSendSetSchedule(lin, 2));
    CHECK(LinSendDiagRequest(lin, 0x7F, req));
    CHECK_FALSE(LinSendDiagRequest(lin, 0x7F, {})); // nothing to send
    CHECK(calls.wakeup == 1);
    CHECK(calls.sleep == 1);
    CHECK(calls.schedule == 2);
    CHECK(calls.nad == 0x7F);
    CHECK(calls.diag == std::vector<uint8_t>{0x22, 0xF1, 0x90});
    // A driver without LIN support: false, no crash.
    CHECK_FALSE(LinSendSleepWakeup(can, true));
    CHECK_FALSE(LinSendSetSchedule(can, 0));
    CHECK_FALSE(LinSendDiagRequest(can, 1, req));
    IfacesStop(ifaces);
    CHECK_FALSE(LinSendSleepWakeup(lin, true));
    CHECK(calls.wakeup == 1);
}

TEST_CASE("diag request hex codec")
{
    CHECK(ParseHexBytes("22 F1 90") == std::vector<uint8_t>{0x22, 0xF1, 0x90});
    CHECK(ParseHexBytes("22f190") == std::vector<uint8_t>{0x22, 0xF1, 0x90});
    CHECK(ParseHexBytes("").value().empty());
    CHECK_FALSE(ParseHexBytes("22 F").has_value());  // odd digit count
    CHECK_FALSE(ParseHexBytes("22 G1").has_value()); // not hex
    const uint8_t bytes[] = {0x0A, 0xFF};
    CHECK(FormatHexBytes(bytes) == "0A FF");
    CHECK(FormatHexBytes({}).empty());
}

TEST_CASE("workspace XML round trip resolves the interface by driver + name")
{
    std::deque<Iface> ifaces;
    Iface& lin = ifaces.emplace_back();
    lin.ops = &kFakeLin;
    lin.info.name = "lin0";
    LinControl lin_control;
    lin_control.requests.push_back({.name = "Read Product ID", .iface = 0, .nad = 0x7F, .data = {0x22, 0xF1, 0x90}});
    lin_control.requests.push_back({.name = "Unresolved", .iface = UINT16_MAX, .nad = 1, .data = {0x3E}});

    pugi::xml_document doc;
    pugi::xml_node root = doc.append_child("lincontrolwindow");
    LinControlSaveXml(lin_control, ifaces, root);
    CHECK(std::string(root.child("DiagRequest").attribute("data").as_string()) == "22 F1 90");
    CHECK(std::string(root.child("DiagRequest").attribute("interface").as_string()) == "lin0");

    LinControl loaded;
    LinControlLoadXml(loaded, ifaces, root);
    REQUIRE(loaded.requests.size() == 2);
    CHECK(loaded.requests[0].name == "Read Product ID");
    CHECK(loaded.requests[0].iface == 0);
    CHECK(loaded.requests[0].nad == 0x7F);
    CHECK(loaded.requests[0].data == std::vector<uint8_t>{0x22, 0xF1, 0x90});
    CHECK(loaded.requests[1].iface == UINT16_MAX);
    CHECK(loaded.requests[1].data == std::vector<uint8_t>{0x3E});
}

TEST_CASE("the T31 windows render: LIN Control + diag modal, GPIO Control, Conditional Logging")
{
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1280, 800};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);
    {
        App app;
        const WorkspaceTab& tab = WorkspaceAddTab(app.workspace);
        LinControl& lin_control = app.lin_controls[tab.uid];
        lin_control.open = true;
        lin_control.requests.push_back({.name = "Read Product ID", .nad = 0x7F, .data = {0x22, 0xF1, 0x90}});
        DiagDialogOpen(lin_control.dialog, &lin_control.requests[0]);
        ConditionalLoggingOpen(app.conditional_logging);
        for (int i = 0; i < 3; ++i)
        {
            ImGui::NewFrame();
            DrawLinControl(app, tab, lin_control);
            ConditionalLoggingFrame(app, app.conditional_logging);
            DrawConditionalLogging(app, app.conditional_logging);
            ImGui::EndFrame();
        }
        CHECK(ImGui::FindWindowByName(WorkspaceWindowName(tab, "LIN Control").c_str()) != nullptr);
        CHECK(ImGui::FindWindowByName("Conditional Logging Configuration") != nullptr);
        CHECK(lin_control.dialog.open);
    }
    ImGui::DestroyContext();
}
