/*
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

// REST setup routes: /interface/<name> settings, LDF, link, /can_status, /setup/reload.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "app.h"
#include "core/rest_api.h"
#include "drivers/driver.h"
#include "ui_test.h" // kFakeDriver

namespace
{

Iface& AddFake(App& app, const char* name, BusType bus = BusType::kCan)
{
    Iface& iface = app.ifaces.emplace_back();
    iface.ops = &kFakeDriver;
    iface.index = static_cast<uint16_t>(app.ifaces.size() - 1);
    iface.info.name = name;
    iface.info.bus_type = bus;
    if (app.setup.networks.empty())
    {
        app.setup.networks.push_back({.name = "Net"});
    }
    app.setup.networks[0].interfaces.push_back({.driver = "Fake", .name = name, .bus_type = bus});
    return iface;
}

bool Has(const std::string& body, std::string_view part)
{
    return body.find(part) != std::string::npos;
}

} // namespace

TEST_CASE("GET /interface/<name>: the full setup; unknown names and routes")
{
    App app;
    AddFake(app, "fake0");
    int status = 0;
    std::string body = RestApiHandle(app, "GET", "/interface/fake0", "", status);
    CHECK(status == 200);
    CHECK(Has(body, "\"bitrate\":500000"));
    CHECK(Has(body, "\"network\":\"Net\""));
    CHECK(Has(body, "\"lin_protocol\":\"2.2A\""));

    (void)RestApiHandle(app, "GET", "/interface/nope", "", status);
    CHECK(status == 404);
    (void)RestApiHandle(app, "GET", "/interface/fake0/ldf", "", status);
    CHECK(status == 404); // GET of a POST-only sub route: no such route
    (void)RestApiHandle(app, "POST", "/interface/fake0/bogus", "{}", status);
    CHECK(status == 404);
}

TEST_CASE("POST /interface/<name>: CAN fields, validation, 409 while measuring")
{
    App app;
    Iface& iface = AddFake(app, "fake0");
    iface.info.capabilities = iface_cap::kCanfd;
    int status = 0;
    std::string body = RestApiHandle(app, "POST", "/interface/fake0", R"({"listen_only": false})", status);
    CHECK(status == 200);
    CHECK_FALSE(app.setup.networks[0].interfaces[0].can_fd); // untouched FD fields leave FD off
    body = RestApiHandle(app, "POST", "/interface/fake0",
                                       R"({"bitrate": 250000, "sample_point": 800, "listen_only": true, "one_shot": true,
                                           "auto_restart": true, "auto_restart_ms": 50, "fd_bitrate": 4000000})",
                                       status);
    CHECK(status == 200);
    const SetupInterface& setup_interface = app.setup.networks[0].interfaces[0];
    CHECK(setup_interface.bitrate == 250000);
    CHECK(setup_interface.sample_point == 800);
    CHECK(setup_interface.listen_only);
    CHECK(setup_interface.one_shot);
    CHECK(setup_interface.auto_restart);
    CHECK(setup_interface.auto_restart_ms == 50);
    CHECK(setup_interface.can_fd); // no bitrate list: taken as given
    CHECK(Has(body, "\"fd_bitrate\":4000000"));

    (void)RestApiHandle(app, "POST", "/interface/fake0", R"({"can_fd": false})", status);
    CHECK(status == 200);
    CHECK_FALSE(setup_interface.can_fd);
    CHECK(setup_interface.fd_bitrate == 0);

    // Bad values leave the setup untouched.
    body = RestApiHandle(app, "POST", "/interface/fake0", R"({"bitrate": 100000, "listen_only": "maybe"})", status);
    CHECK(status == 400);
    CHECK(Has(body, "listen_only"));
    CHECK(setup_interface.bitrate == 250000);
    (void)RestApiHandle(app, "POST", "/interface/fake0", R"({"sample_point": 1001})", status);
    CHECK(status == 400);
    (void)RestApiHandle(app, "POST", "/interface/fake0", R"({"bitrate": "12x"})", status);
    CHECK(status == 400);
    iface.info.capabilities = 0;
    (void)RestApiHandle(app, "POST", "/interface/fake0", R"({"can_fd": true})", status);
    CHECK(status == 400); // no iface_cap::canfd
    CHECK_FALSE(setup_interface.can_fd);

    // An interface listing its bit timings: a rate it does not offer is refused with the choices.
    iface.info.bitrates = {{.bitrate = 500000, .sample_point = 875}, {.bitrate = 1000000, .sample_point = 750}};
    body = RestApiHandle(app, "POST", "/interface/fake0", R"({"bitrate": 125000})", status);
    CHECK(status == 400);
    CHECK(Has(body, "[500000,1000000]"));
    (void)RestApiHandle(app, "POST", "/interface/fake0", R"({"bitrate": 1000000, "sample_point": 750})", status);
    CHECK(status == 200);
    CHECK(setup_interface.bitrate == 1000000);

    app.measuring = true;
    (void)RestApiHandle(app, "POST", "/interface/fake0", R"({"bitrate": 500000})", status);
    CHECK(status == 409);
    (void)RestApiHandle(app, "GET", "/interface/fake0", "", status);
    CHECK(status == 200);
    app.measuring = false;

    // Present but in no network.
    Iface& other = app.ifaces.emplace_back();
    other.ops = &kFakeDriver;
    other.info.name = "fake9";
    body = RestApiHandle(app, "POST", "/interface/fake9", "{}", status);
    CHECK(status == 400);
    CHECK(Has(body, "no network"));
}

TEST_CASE("POST /interface/<name>: LIN fields")
{
    App app;
    AddFake(app, "lin0", BusType::kLin);
    int status = 0;
    (void)RestApiHandle(app, "POST", "/interface/lin0",
                    R"({"lin_baudrate": 10400, "lin_protocol": "2.1", "lin_node_mode": "Slave", "lin_checksum_classic": true,
                        "lin_slave_node": "SlaveA", "lin_jitter_us": 100})",
                    status);
    CHECK(status == 200);
    const SetupInterface& setup_interface = app.setup.networks[0].interfaces[0];
    CHECK(setup_interface.lin_baudrate == 10400);
    CHECK(setup_interface.lin_protocol == LinProtocolVersion::kV21);
    CHECK(setup_interface.lin_node_mode == LinNodeMode::kSlave);
    CHECK(setup_interface.lin_checksum_classic);
    CHECK(setup_interface.lin_slave_node == "SlaveA");
    CHECK(setup_interface.lin_jitter_us == 100);
    const std::string body = RestApiHandle(app, "POST", "/interface/lin0", R"({"lin_protocol": "3.0"})", status);
    CHECK(status == 400);
    CHECK(Has(body, "2.2A"));
}

TEST_CASE("POST /interface/<name>/ldf and /setup/reload")
{
    const auto dir = std::filesystem::temp_directory_path() / "kraken_rest_setup_test";
    std::filesystem::create_directories(dir);
    const std::string ldf = (dir / "t.ldf").string();
    std::ofstream(ldf) << R"(LIN_description_file;
LIN_protocol_version = "2.1";
LIN_language_version = "2.1";
LIN_speed = 9.6 kbps;
Nodes {
    Master: MasterNode, 10 ms, 0.1 ms ;
    Slaves: SlaveA ;
}
Signals {
    MotorSpeed: 16, 0, MasterNode, SlaveA;
}
Frames {
    MasterFrame: 0x10, MasterNode, 2 {
        MotorSpeed, 0;
    }
}
)";
    App app;
    AddFake(app, "lin0", BusType::kLin);
    int status = 0;
    std::string body = RestApiHandle(app, "POST", "/interface/lin0/ldf", "{}", status);
    CHECK(status == 400);
    body = RestApiHandle(app, "POST", "/interface/lin0/ldf", R"({"path": "/no/such.ldf"})", status);
    CHECK(status == 400);
    body = RestApiHandle(app, "POST", "/interface/lin0/ldf", std::format(R"({{"path": {}}})", JsonString(ldf)), status);
    REQUIRE(status == 200);
    CHECK(app.setup.networks[0].lin_dbs.size() == 1);
    const SetupInterface& setup_interface = app.setup.networks[0].interfaces[0];
    CHECK(setup_interface.lin_baudrate == 9600);
    CHECK(setup_interface.lin_timebase_ms == 10);
    CHECK(setup_interface.lin_protocol == LinProtocolVersion::kV21);
    CHECK(setup_interface.lin_ldf_path == ldf);
    // Loading it again replaces it.
    (void)RestApiHandle(app, "POST", "/interface/lin0/ldf", std::format(R"({{"path": {}}})", JsonString(ldf)), status);
    CHECK(app.setup.networks[0].lin_dbs.size() == 1);

    body = RestApiHandle(app, "POST", "/setup/reload", "", status);
    CHECK(status == 200);
    CHECK(Has(body, "\"reloaded\":true"));
    std::filesystem::remove(ldf);
    body = RestApiHandle(app, "POST", "/setup/reload", "", status);
    CHECK(status == 400);
    CHECK(Has(body, "t.ldf"));
    app.measuring = true;
    (void)RestApiHandle(app, "POST", "/setup/reload", "", status);
    CHECK(status == 409);
    std::filesystem::remove_all(dir);
}

TEST_CASE("POST /interface/<name>/link and GET /can_status")
{
    App app;
    AddFake(app, "fake0");
    int status = 0;
    std::string body = RestApiHandle(app, "POST", "/interface/fake0/link", "{}", status);
    CHECK(status == 400);
    CHECK(Has(body, "up missing"));
    body = RestApiHandle(app, "POST", "/interface/fake0/link", R"({"up": false})", status);
    CHECK(status == 400);
    CHECK(Has(body, "SocketCAN"));

    body = RestApiHandle(app, "GET", "/can_status", "", status);
    CHECK(status == 200);
    CHECK(Has(body, "\"name\":\"fake0\""));
    CHECK(Has(body, "\"seen\":false"));
    app.can_status.rows.resize(1);
    app.can_status.rows[0].seen = true;
    app.can_status.rows[0].stats.rx_frames = 42;
    app.can_status.rows[0].error_frames = 3;
    body = RestApiHandle(app, "GET", "/can_status", "", status);
    CHECK(Has(body, "\"rx_frames\":42"));
    CHECK(Has(body, "\"error_frames\":3"));
}
