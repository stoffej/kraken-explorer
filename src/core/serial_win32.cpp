#include "serial.h"

#include <algorithm>
#include <cstdlib>
#include <string>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <initguid.h> // before the GUID headers: defines GUID_DEVINTERFACE_COMPORT here
#include <devguid.h>
#include <ntddser.h>
#include <setupapi.h>

// Win32 COM port backend of core/serial.h. The handle is overlapped so a write (main thread)
// does not wait behind the listener thread's blocking read, as it would on a synchronous handle.

static HANDLE HandleOf(const SerialPort &port)
{
    return reinterpret_cast<HANDLE>(port.fd);
}

static std::string ErrorText(DWORD code = GetLastError())
{
    char buf[256] = {};
    const DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, buf, sizeof buf, nullptr);
    std::string text(buf, length);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '.'))
    {
        text.pop_back();
    }
    return text.empty() ? "error " + std::to_string(code) : text;
}

// Runs one overlapped ReadFile/WriteFile to completion. Bytes transferred, or -1 with `error` set.
// ponytail: an event per call, keep one per direction in SerialPort if a profile ever shows it
template <typename Io>
static long OverlappedIo(SerialPort &port, Io &&io)
{
    OVERLAPPED overlapped{};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD transferred = 0;
    bool ok = overlapped.hEvent != nullptr && (io(&overlapped) || GetLastError() == ERROR_IO_PENDING);
    ok = ok && GetOverlappedResult(HandleOf(port), &overlapped, &transferred, TRUE);
    if (!ok)
    {
        port.error = ErrorText();
    }
    if (overlapped.hEvent != nullptr)
    {
        CloseHandle(overlapped.hEvent);
    }
    return ok ? static_cast<long>(transferred) : -1;
}

bool SerialOpen(SerialPort &port, const std::string &name, int baud)
{
    SerialClose(port);
    if (baud <= 0)
    {
        port.error = name + ": unsupported baud rate " + std::to_string(baud);
        return false;
    }
    // "\\.\COM10": the device namespace, needed above COM9 and harmless below.
    const std::string path = name.starts_with("\\\\") ? name : "\\\\.\\" + name;
    const HANDLE handle = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        port.error = name + ": " + ErrorText();
        return false;
    }
    DCB dcb{};
    dcb.DCBlength = sizeof dcb;
    bool ok = GetCommState(handle, &dcb) != 0;
    dcb.BaudRate = static_cast<DWORD>(baud);
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fNull = FALSE;
    dcb.fAbortOnError = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE; // as Linux asserts DTR/RTS on open (USB CDC adapters wait for DTR)
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    ok = ok && SetCommState(handle, &dcb) != 0;
    // A read returns at once with what is there, or waits up to the constant for the first byte
    // (set per call in SerialRead); writes do not time out.
    COMMTIMEOUTS timeouts{.ReadIntervalTimeout = MAXDWORD, .ReadTotalTimeoutMultiplier = MAXDWORD, .ReadTotalTimeoutConstant = 1,
                    .WriteTotalTimeoutMultiplier = 0, .WriteTotalTimeoutConstant = 0};
    ok = ok && SetCommTimeouts(handle, &timeouts) != 0;
    if (!ok)
    {
        port.error = name + ": " + ErrorText();
        CloseHandle(handle);
        return false;
    }
    SetupComm(handle, 1 << 16, 1 << 16);
    port.fd = reinterpret_cast<intptr_t>(handle);
    port.error.clear();
    return true;
}

void SerialClose(SerialPort &port) noexcept
{
    if (SerialIsOpen(port))
    {
        CloseHandle(HandleOf(port));
    }
    port.fd = -1;
}

bool SerialWrite(SerialPort &port, const void *data, size_t size)
{
    const auto *cursor = static_cast<const char *>(data);
    while (size > 0)
    {
        const long written = OverlappedIo(port, [&](OVERLAPPED *overlapped) { return WriteFile(HandleOf(port), cursor, static_cast<DWORD>(size), nullptr, overlapped) != 0; });
        if (written <= 0)
        {
            return false;
        }
        cursor += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

long SerialRead(SerialPort &port, void *data, size_t size, std::chrono::milliseconds timeout)
{
    // Only the listener thread reads, so changing the timeout here does not race another read.
    COMMTIMEOUTS timeouts{.ReadIntervalTimeout = MAXDWORD, .ReadTotalTimeoutMultiplier = MAXDWORD,
                    .ReadTotalTimeoutConstant = static_cast<DWORD>(std::clamp<long long>(timeout.count(), 1, MAXDWORD - 1)),
                    .WriteTotalTimeoutMultiplier = 0, .WriteTotalTimeoutConstant = 0};
    if (!SetCommTimeouts(HandleOf(port), &timeouts))
    {
        port.error = ErrorText(); // an unplugged USB adapter fails here
        return -1;
    }
    return OverlappedIo(port, [&](OVERLAPPED *overlapped) { return ReadFile(HandleOf(port), data, static_cast<DWORD>(size), nullptr, overlapped) != 0; });
}

void SerialClear(SerialPort &port) noexcept
{
    PurgeComm(HandleOf(port), PURGE_RXCLEAR | PURGE_TXCLEAR);
}

// "USB\VID_1A86&PID_55D3\5A1B2C3D": ids and the serial number (the last part, unless Windows made
// one up for a device without: those contain '&').
static void ParseInstanceId(const std::string &id, SerialPortInfo &info)
{
    const auto hex_after = [&id](const char *key) -> uint16_t
    {
        const auto position = id.find(key);
        return position == std::string::npos ? 0 : static_cast<uint16_t>(std::strtoul(id.c_str() + position + 4, nullptr, 16));
    };
    info.vid = hex_after("VID_");
    info.pid = hex_after("PID_");
    const auto slash = id.rfind('\\');
    if (info.vid != 0 && slash != std::string::npos && id.find('&', slash) == std::string::npos)
    {
        info.serial = id.substr(slash + 1);
    }
}

std::vector<SerialPortInfo> SerialListPorts()
{
    std::vector<SerialPortInfo> ports;
    const HDEVINFO devs = SetupDiGetClassDevsA(&GUID_DEVINTERFACE_COMPORT, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE)
    {
        return ports;
    }
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof dev;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devs, i, &dev); ++i)
    {
        SerialPortInfo info;
        const HKEY key = SetupDiOpenDevRegKey(devs, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (key != INVALID_HANDLE_VALUE)
        {
            char name[64] = {};
            DWORD size = sizeof name - 1;
            if (RegQueryValueExA(key, "PortName", nullptr, nullptr, reinterpret_cast<BYTE *>(name), &size) == ERROR_SUCCESS)
            {
                info.name = name;
            }
            RegCloseKey(key);
        }
        if (info.name.empty())
        {
            continue;
        }
        char id[512] = {};
        if (SetupDiGetDeviceInstanceIdA(devs, &dev, id, sizeof id - 1, nullptr))
        {
            ParseInstanceId(id, info);
        }
        ports.push_back(std::move(info));
    }
    SetupDiDestroyDeviceInfoList(devs);
    return ports;
}

bool SerialIsOpen(const SerialPort &port) noexcept
{
    return port.fd != -1;
}
