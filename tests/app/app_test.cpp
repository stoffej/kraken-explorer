// AppMeasurementStart: pressing "Release the Kraken" with no interface selected, or with
// every enabled interface down, must refuse to start and tell the user what to do.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <thread>

#include <imgui.h>

#include "app.h"
#include "drivers/driver.h"
#include "ui/raw_tx.h"
#include "ui_test.h"

namespace
{

void AddFake(App& app, const DriverOps& ops, const char* name, bool enabled = true)
{
    Iface& iface = app.ifaces.emplace_back();
    iface.ops = &ops;
    iface.index = static_cast<uint16_t>(app.ifaces.size() - 1);
    iface.info.name = name;
    if (app.setup.networks.empty())
    {
        app.setup.networks.push_back({.name = "Net"});
    }
    app.setup.networks[0].interfaces.push_back({.driver = "Fake", .name = name, .enabled = enabled});
}

} // namespace

TEST_CASE("start with no interface selected is refused with an actionable error")
{
    const UiTest ui;
    App app;
    AppMeasurementStart(app);
    CHECK_FALSE(app.measuring);                                             // nothing to measure on
    CHECK(app.measurement_error.find("Setup Interface") != std::string::npos); // ... and this is the fix
    AppMeasurementStop(app);
}

TEST_CASE("start without any network makes the default one from the interfaces that are up")
{
    const UiTest ui;
    App app;
    Iface& iface = app.ifaces.emplace_back();
    iface.ops = &kFakeDriver;
    iface.info.name = "fake0";
    iface.info.up = true;
    AppMeasurementStart(app);
    CHECK(app.measuring);
    CHECK(app.setup.networks.size() == 1);
    AppMeasurementStop(app);
}

TEST_CASE("a database-only network does not block the default one; its database moves into it")
{
    const UiTest ui;
    App app;
    Iface& iface = app.ifaces.emplace_back();
    iface.ops = &kFakeDriver;
    iface.info.name = "fake0";
    iface.info.up = true;
    // A DBC dropped before any interface was up: a network with a database and no interface.
    app.setup.networks.push_back({.name = "CAN Database", .can_dbs = {std::make_shared<CanDb>()}});
    AppMeasurementStart(app);
    CHECK(app.measuring);
    REQUIRE(app.setup.networks.size() == 1);
    CHECK(app.setup.networks[0].interfaces.size() == 1);
    CHECK(app.setup.networks[0].can_dbs.size() == 1);
    AppMeasurementStop(app);
}

TEST_CASE("start with every enabled interface down is refused and names the interface")
{
    const UiTest ui;
    App app;
    AddFake(app, kFakeDownDriver, "fake0");
    app.setup.networks[0].interfaces.push_back({.driver = "Fake", .name = "gone0", .enabled = true}); // not enumerated
    AppMeasurementStart(app);
    CHECK_FALSE(app.measuring);
    CHECK(app.measurement_error.find("fake0") != std::string::npos);
    CHECK(app.measurement_error.find("gone0") != std::string::npos);
    AppMeasurementStop(app);
}

TEST_CASE("start with one interface up and one down still starts, with a notice")
{
    const UiTest ui;
    App app;
    AddFake(app, kFakeDriver, "fake0");
    AddFake(app, kFakeDownDriver, "fake1");
    AppMeasurementStart(app);
    CHECK(app.measuring);
    CHECK(app.measurement_error.empty()); // a notice, not the blocking error
    AppMeasurementStop(app);
}

TEST_CASE("the refused start shows the Cannot start measurement modal until closed")
{
    const UiTest ui;
    App app;
    app.measurement_error = "No interface selected.";
    for (int i = 0; i < 2; ++i)
    {
        ImGui::NewFrame();
        DrawMeasurementError(app);
        ImGui::EndFrame();
    }
    ImGui::NewFrame();
    CHECK(ImGui::IsPopupOpen("Cannot start measurement"));
    DrawMeasurementError(app);
    ImGui::EndFrame();
}

TEST_CASE("the id width the frame editors pre-select follows the received traffic")
{
    App app;
    CHECK_FALSE(IfaceRxExtended(app, 1).has_value()); // nothing received: no suggestion
    BusMessage ext{.id = 0x0EFF0080, .flags = bus_flag::kExtended, .iface = 1};
    BusMessage std11{.id = 0x100, .iface = 1};
    BusMessage tx_echo{.id = 0x200, .flags = bus_flag::kTx, .iface = 1};
    app.rx_scratch = {ext, ext, std11, tx_echo, tx_echo}; // own TX echoes do not count
    RxIdWidthUpdate(app);
    CHECK(IfaceRxExtended(app, 1) == true);
    CHECK_FALSE(IfaceRxExtended(app, 0).has_value());
    app.rx_scratch = {std11, std11};
    RxIdWidthUpdate(app);
    CHECK(IfaceRxExtended(app, 1) == false); // 2 x 29-bit vs 3 x 11-bit
}
