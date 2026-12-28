// core/serial against a pseudo-terminal pair: the slave end behaves like a tty device.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <string>

#include "core/serial.h"

#ifdef __APPLE__
#include <util.h> // openpty
#else
#include <pty.h>
#endif
#include <unistd.h>

using namespace std::chrono_literals;

TEST_CASE("open, write, read and time out on a pty")
{
    int master = -1;
    int slave = -1;
    char name[256] = {};
    REQUIRE(openpty(&master, &slave, name, nullptr, nullptr) == 0);

    SerialPort port;
    REQUIRE_MESSAGE(SerialOpen(port, name, 1000000), port.error);
    CHECK(SerialIsOpen(port));

    char buf[64] = {};
    CHECK(SerialRead(port, buf, sizeof(buf), 20ms) == 0); // nothing sent yet

    REQUIRE(::write(master, "t1238\r", 6) == 6);
    const long read_count = SerialRead(port, buf, sizeof(buf), 500ms);
    CHECK(std::string(buf, read_count > 0 ? static_cast<size_t>(read_count) : 0) == "t1238\r");

    CHECK(SerialWrite(port, "O\r", 2));
    char out[8] = {};
    CHECK(::read(master, out, sizeof(out)) == 2);
    CHECK(std::memcmp(out, "O\r", 2) == 0);

    SerialClear(port);
    SerialClose(port);
    CHECK_FALSE(SerialIsOpen(port));
    SerialClose(port); // double close is harmless
    ::close(slave);
    ::close(master);
}

TEST_CASE("open failures set an error")
{
    SerialPort port;
    CHECK_FALSE(SerialOpen(port, "/dev/does-not-exist", 115200));
    CHECK_FALSE(port.error.empty());
    CHECK_FALSE(SerialIsOpen(port));
    CHECK_FALSE(SerialOpen(port, "/dev/null", 12345)); // unsupported baud
}

TEST_CASE("port listing does not crash and gives /dev paths")
{
    for (const auto &serial_port_info : SerialListPorts())
    {
        CHECK(serial_port_info.name.starts_with("/dev/"));
        // No serial8250 placeholder without a UART (sysfs type 0) may be listed.
        std::ifstream type("/sys/class/tty/" + serial_port_info.name.substr(5) + "/type");
        std::string type_text;
        CHECK_FALSE((serial_port_info.name.starts_with("/dev/ttyS") && std::getline(type, type_text) && type_text == "0"));
    }
}
