// lin_usb device->host frame -> BusMessage. Flag semantics from lin_usb_protocol.h
// (the firmware's wire contract), not from Kraken Explorer output.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "drivers/linde/linde.h"

TEST_CASE("protected id is masked, subscriber frame is RX")
{
    lin_usb_host_frame_t f{.echo_id = LIN_USB_ECHO_ID_RX, .lin_id = 0x80 | 0x40 | 0x21, .dlc = 2,
                           .flags = LIN_USB_FRAME_FLAG_SUBSCRIBER | LIN_USB_FRAME_FLAG_RESPONDED | LIN_USB_FRAME_FLAG_VALID,
                           .data = {0xAB, 0xCD}};
    BusMessage m;
    LindeFrameToMessage(f, m);
    CHECK(m.type == BusType::kLin);
    CHECK(m.id == 0x21);
    CHECK(m.len == 2);
    CHECK(m.data[0] == 0xAB);
    CHECK(m.data[1] == 0xCD);
    CHECK_FALSE(HasFlag(m, bus_flag::kTx));
    CHECK(m.errors == 0);
}

TEST_CASE("publisher frame is TX, sleep/wakeup flags")
{
    lin_usb_host_frame_t f{.lin_id = 0x3C, .dlc = 8, .flags = LIN_USB_FRAME_FLAG_SLEEP | LIN_USB_FRAME_FLAG_WAKEUP};
    BusMessage m;
    LindeFrameToMessage(f, m);
    CHECK(HasFlag(m, bus_flag::kTx));
    CHECK(HasFlag(m, bus_flag::kLinSleep));
    CHECK(HasFlag(m, bus_flag::kLinWakeup));
    CHECK(m.len == 8);
}

TEST_CASE("error classification")
{
    BusMessage m;
    lin_usb_host_frame_t f{.flags = LIN_USB_FRAME_FLAG_ERROR};
    LindeFrameToMessage(f, m);
    CHECK(m.errors == bus_error::kLinNotResponded);

    f.flags = LIN_USB_FRAME_FLAG_ERROR | LIN_USB_FRAME_FLAG_RESPONDED;
    LindeFrameToMessage(f, m);
    CHECK(m.errors == bus_error::kLinChecksumError);

    f.flags = LIN_USB_FRAME_FLAG_ERROR | LIN_USB_FRAME_FLAG_RESPONDED | LIN_USB_FRAME_FLAG_VALID;
    LindeFrameToMessage(f, m);
    CHECK(m.errors == bus_error::kGeneric);
}

TEST_CASE("dlc beyond 8 is clamped")
{
    lin_usb_host_frame_t f{.dlc = 200};
    BusMessage m;
    LindeFrameToMessage(f, m);
    CHECK(m.len == 8);
}
