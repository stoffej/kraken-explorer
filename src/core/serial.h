// Thin serial port wrapper: termios (serial.cpp), Win32 COM ports (serial_win32.cpp).
// Always 8N1, no flow control, raw mode - the only setup SLCAN and GrIP use.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct SerialPort
{
    intptr_t fd = -1; // file descriptor; a HANDLE on Windows
    std::string error; // last error message, set when a call fails
};

struct SerialPortInfo
{
    std::string name;   // "/dev/ttyACM0" (Windows: "COM7"), passed as is to SerialOpen()
    uint16_t vid = 0;   // 0 when not a USB device
    uint16_t pid = 0;
    std::string serial; // USB serial number, empty when unknown
};

[[nodiscard]] bool SerialOpen(SerialPort &port, const std::string &name, int baud);
void SerialClose(SerialPort &port) noexcept;
[[nodiscard]] bool SerialIsOpen(const SerialPort &port) noexcept;

// Blocks until everything is written. Returns false on error.
bool SerialWrite(SerialPort &port, const void *data, size_t size);

// Waits up to `timeout` for data, then reads what is available (at most `size`).
// Returns bytes read, 0 on timeout, -1 on error (e.g. device unplugged).
[[nodiscard]] long SerialRead(SerialPort &port, void *data, size_t size, std::chrono::milliseconds timeout);

// Drops unread input (stale replies). Written output is left alone: on macOS it can still be
// queued when this runs, a pty's until the other end reads it.
void SerialClear(SerialPort &port) noexcept;

[[nodiscard]] std::vector<SerialPortInfo> SerialListPorts();
