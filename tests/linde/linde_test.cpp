// lin_usb device->host frame -> BusMessage. Flag semantics from lin_usb_protocol.h
// (the firmware's wire contract), not from Kraken Explorer output.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "drivers/linde/linde.h"

TEST_CASE("protected id is masked, subscriber frame is RX")
{
    lin_usb_host_frame_t frame{.echo_id = LIN_USB_ECHO_ID_RX, .lin_id = 0x80 | 0x40 | 0x21, .dlc = 2,
                           .flags = LIN_USB_FRAME_FLAG_SUBSCRIBER | LIN_USB_FRAME_FLAG_RESPONDED | LIN_USB_FRAME_FLAG_VALID,
                           .data = {0xAB, 0xCD}};
    BusMessage message;
    LindeFrameToMessage(frame, message);
    CHECK(message.type == BusType::kLin);
    CHECK(message.id == 0x21);
    CHECK(message.len == 2);
    CHECK(message.data[0] == 0xAB);
    CHECK(message.data[1] == 0xCD);
    CHECK_FALSE(HasFlag(message, bus_flag::kTx));
    CHECK(message.errors == 0);
}

TEST_CASE("publisher frame is TX, sleep/wakeup flags")
{
    lin_usb_host_frame_t frame{.lin_id = 0x3C, .dlc = 8, .flags = LIN_USB_FRAME_FLAG_SLEEP | LIN_USB_FRAME_FLAG_WAKEUP};
    BusMessage message;
    LindeFrameToMessage(frame, message);
    CHECK(HasFlag(message, bus_flag::kTx));
    CHECK(HasFlag(message, bus_flag::kLinSleep));
    CHECK(HasFlag(message, bus_flag::kLinWakeup));
    CHECK(message.len == 8);
}

TEST_CASE("error classification")
{
    BusMessage message;
    lin_usb_host_frame_t frame{.flags = LIN_USB_FRAME_FLAG_ERROR};
    LindeFrameToMessage(frame, message);
    CHECK(message.errors == bus_error::kLinNotResponded);

    frame.flags = LIN_USB_FRAME_FLAG_ERROR | LIN_USB_FRAME_FLAG_RESPONDED;
    LindeFrameToMessage(frame, message);
    CHECK(message.errors == bus_error::kLinChecksumError);

    frame.flags = LIN_USB_FRAME_FLAG_ERROR | LIN_USB_FRAME_FLAG_RESPONDED | LIN_USB_FRAME_FLAG_VALID;
    LindeFrameToMessage(frame, message);
    CHECK(message.errors == bus_error::kGeneric);
}

TEST_CASE("dlc beyond 8 is clamped")
{
    lin_usb_host_frame_t frame{.dlc = 200};
    BusMessage message;
    LindeFrameToMessage(frame, message);
    CHECK(message.len == 8);
}
