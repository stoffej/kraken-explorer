#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "drivers/driver.h"
#include "drivers/kvaser_canlib.h"

extern const DriverOps kKvaserDriver;

// Without linuxcan's libcanlib the driver must be a quiet no-op: no channels, a failed open, no
// crash. With it (a developer box with the SDK), every function the driver needs must resolve.
TEST_CASE("Kvaser driver with or without libcanlib")
{
    const Canlib* canlib = canlib_load();
    CHECK(canlib_load() == canlib); // loaded once
    std::vector<IfaceInfo> infos;
    kKvaserDriver.enumerate(infos);
    if (canlib == nullptr)
    {
        CHECK(infos.empty());
        Iface iface;
        iface.ops = &kKvaserDriver;
        iface.info.name = "Kvaser Leaf (ch0)";
        CHECK_FALSE(kKvaserDriver.open(iface, IfaceConfig{}));
        return;
    }
    CHECK(canlib->canOpenChannel != nullptr);
    CHECK(canlib->canSetBusParamsFd != nullptr);
    CHECK(canlib->canReadWait != nullptr);
    for (const IfaceInfo& info : infos)
    {
        CHECK(info.name.ends_with(")"));
        CHECK_FALSE(info.bitrates.empty());
    }
}

TEST_CASE("CANlib constants match the public API")
{
    // Spot checks against canlib.h: a wrong value here would open channels with the wrong flags.
    CHECK(canOPEN_ACCEPT_VIRTUAL == 0x20);
    CHECK(canOPEN_CAN_FD == 0x400);
    CHECK(canMSG_EXT == 4);
    CHECK(canFDMSG_FDF == 0x10000);
    CHECK(canBITRATE_500K == -2);
    CHECK(canFD_BITRATE_2M_80P == -1002);
    CHECK(canCHANNELDATA_DEVDESCR_ASCII == 26);
}
