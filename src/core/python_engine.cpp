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

#include "core/python_engine.h"

#include <pybind11/embed.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <ranges>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <utility>

#include "app.h"
#include "core/text.h"
#include "core/autosar_e2e.h"
#include "decoders/decoders.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/trace_file_format.h"
#include "core/trace_file_writer.h"

namespace py = pybind11;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// LeakSanitizer reads this at start-up (ignored without sanitizers): CPython keeps interned
// objects and module state alive past Py_Finalize. Linked into every binary that embeds Python.
extern "C" const char* LsanDefaultSuppressions()
{
    return "leak:libpython\nleak:_PyObject_\nleak:PyObject_\nleak:_PyMem_\nleak:PyMem_\n";
}

namespace
{

constexpr std::size_t kConsoleMaxBytes = 1 << 20;
constexpr std::size_t kRxQueueMax = 10000;

// One interpreter, one engine: the module functions reach the App through these.
App* g_app = nullptr;
PyState* g_state = nullptr;

// Runs callback on the main thread and waits, with the GIL released so the main thread (and other
// Python threads) can run meanwhile. Call with the GIL held.
void OnMain(const std::function<void(App&)>& callback)
{
    py::gil_scoped_release release;
    TasksRunOnMainBlocking(g_app->tasks, *g_app, [&callback](App& app) { callback(app); });
}

// Refreshes the worker-side copy of the setup and the interface names, at most once a
// second. The databases are shared with the main thread's setup: a DBC reload while a
// script runs is the same benign race as before the port.
// ponytail: time based, since Setup::generation is not readable off the main thread. Atomic generation if the interval shows.
void RefreshSnapshot(PyState& python)
{
    const auto now = std::chrono::steady_clock::now();
    if (now - python.snapshot_time < 1s)
    {
        return;
    }
    Setup setup;
    std::vector<std::string> names;
    OnMain([&](App& app)
    {
        setup = app.setup;
        for (const Iface& iface : app.ifaces)
        {
            names.push_back(iface.info.name);
        }
    });
    // Back with the GIL: nothing else reads the snapshot meanwhile.
    python.setup = std::move(setup);
    python.iface_names = std::move(names);
    python.snapshot_time = now;
}

// No interface to go by: searches every network, first match wins. An int matches the
// id with or without the extended bit (bit 31 of the DBC raw id).
const CanDbMessage* FindCanMessage(const Setup& setup, const py::object& name_or_id)
{
    const bool by_name = py::isinstance<py::str>(name_or_id);
    const std::string name = by_name ? name_or_id.cast<std::string>() : std::string{};
    const uint32_t id = by_name ? 0 : name_or_id.cast<uint32_t>() & kCanIdMaskExtended;
    for (const SetupNetwork& net : setup.networks)
    {
        for (const CanDbMessage* message : net.can_messages | std::views::values)
        {
            if (by_name ? message->name == name : (message->raw_id & kCanIdMaskExtended) == id)
            {
                return message;
            }
        }
    }
    return nullptr;
}

// The signal-definition dict used by lookup() and find_message().
py::dict MessageDict(const CanDbMessage& msg)
{
    py::list sigs;
    for (const CanDbSignal& sig : msg.signals)
    {
        py::dict signal_dict;
        signal_dict["name"] = sig.name;
        signal_dict["start_bit"] = sig.start_bit;
        signal_dict["length"] = sig.length;
        signal_dict["is_big_endian"] = sig.big_endian;
        signal_dict["is_unsigned"] = sig.is_unsigned;
        signal_dict["factor"] = sig.factor;
        signal_dict["offset"] = sig.offset;
        signal_dict["min"] = sig.min;
        signal_dict["max"] = sig.max;
        signal_dict["unit"] = sig.unit;
        signal_dict["comment"] = sig.comment;
        if (sig.is_muxed)
        {
            signal_dict["mux_value"] = sig.mux_value;
        }
        if (sig.is_muxer)
        {
            signal_dict["is_muxer"] = true;
        }
        sigs.append(signal_dict);
    }
    py::dict result;
    result["message"] = msg.name;
    result["id"] = msg.raw_id;
    result["dlc"] = msg.dlc;
    result["comment"] = msg.comment;
    result["signals"] = sigs;
    if (!msg.sender.empty())
    {
        result["sender"] = msg.sender;
    }
    return result;
}

py::dict LinFrameDict(const LinFrame& frame)
{
    py::list sigs;
    for (const LinSignal& sig : frame.signals)
    {
        py::dict signal_dict;
        signal_dict["name"] = sig.name;
        signal_dict["bit_offset"] = sig.bit_offset;
        signal_dict["bit_length"] = sig.bit_length;
        signal_dict["factor"] = sig.factor;
        signal_dict["offset"] = sig.offset;
        signal_dict["min"] = sig.min;
        signal_dict["max"] = sig.max;
        signal_dict["unit"] = sig.unit;
        signal_dict["publisher"] = sig.publisher;
        signal_dict["init_value"] = sig.init_value;
        sigs.append(signal_dict);
    }
    py::dict result;
    result["id"] = frame.id;
    result["name"] = frame.name;
    result["publisher"] = frame.publisher;
    result["length"] = frame.length;
    result["signals"] = sigs;
    return result;
}

std::string FormatNames()
{
    std::string out;
    for (const TraceFileFormat format : kTraceFileFormats)
    {
        out += out.empty() ? "" : ", ";
        out += TraceFormatName(format);
    }
    return out;
}

// kraken.send / send_periodic / lin_* without interface_id: the first open interface (the
// measurement's; ids of interfaces outside the setup come first and are never open), LIN calls the
// first open LIN one; else 0.
uint16_t SendIface(std::optional<uint16_t> interface_id, bool lin = false)
{
    if (interface_id)
    {
        return *interface_id;
    }
    py::gil_scoped_release release;
    for (Iface& iface : g_app->ifaces)
    {
        std::shared_lock lock(iface.io_mutex);
        if (iface.open && (!lin || iface.info.bus_type == BusType::kLin))
        {
            return iface.index;
        }
    }
    return 0;
}

bool PythonUdsSend(const BusMessage& message)
{
    return message.iface < g_app->ifaces.size() && IfaceSend(g_app->ifaces[message.iface], message);
}

// LIN control calls follow the iface_send contract: shared io lock, only while open.
template <class Fn>
void WithOpenIface(uint16_t interface_id, Fn fn)
{
    if (interface_id >= g_app->ifaces.size())
    {
        return;
    }
    Iface& iface = g_app->ifaces[interface_id];
    py::gil_scoped_release release;
    std::shared_lock lock(iface.io_mutex);
    if (iface.open)
    {
        fn(iface);
    }
}

std::string ReadInputLine(PyState& python)
{
    std::unique_lock lock(python.mutex);
    python.input_cv.wait(lock, [&python] { return !python.input_queue.empty() || python.stop_requested; });
    if (python.stop_requested)
    {
        return {};
    }
    std::string line = std::move(python.input_queue.front());
    python.input_queue.pop_front();
    return line;
}

void StopAllPeriodic(PyState& python)
{
    std::map<int, std::jthread> tasks;
    {
        std::scoped_lock lock(python.periodic_mutex);
        tasks.swap(python.periodic);
    }
    for (auto& [handle, thread] : tasks)
    {
        thread.request_stop();
    }
    tasks.clear(); // joins
}

// A Python standard library shipped next to the executable (<app>/lib/pythonX.Y, or
// <prefix>/lib/pythonX.Y with the binary in <prefix>/bin as in an AppImage, or the
// Python.framework in a macOS .app's Contents/Frameworks) wins over the compiled-in prefix.
// Distro installs have none and keep libpython's own.
void SetBundledPythonHome()
{
    if (const char* home = std::getenv("PYTHONHOME"); home != nullptr && *home != '\0')
    {
        return;
    }
#ifndef _WIN32 // there Python finds a runtime shipped next to the executable (python3xx.dll) by itself
    std::error_code ec;
    const fs::path exe = PlatformExePath();
    if (exe.empty())
    {
        return;
    }
    const std::string version = std::format("{}.{}", PY_MAJOR_VERSION, PY_MINOR_VERSION);
    const fs::path landmark = fs::path("lib") / ("python" + version) / "os.py";
    const fs::path framework = exe.parent_path().parent_path() / "Frameworks/Python.framework/Versions" / version;
    for (const fs::path prefix : {exe.parent_path(), exe.parent_path().parent_path(), framework})
    {
        if (fs::exists(prefix / landmark, ec))
        {
            setenv("PYTHONHOME", prefix.c_str(), 1);
            return;
        }
    }
#endif
}

constexpr const char* kPrelude = R"(
import io
import sys

class _SignalWriter:
    def __init__(self, is_err):
        self._is_err = is_err
    def write(self, text):
        if text:
            _kraken_output(text, self._is_err)
    def flush(self):
        pass

sys.stdout = _SignalWriter(False)
sys.stderr = _SignalWriter(True)

class _SignalReader(io.TextIOBase):
    def __init__(self):
        super().__init__()
        self._buffer = ""
    def readline(self, size=-1):
        if not self._buffer:
            self._buffer = _kraken_input()
            if not self._buffer and _kraken_stop_check():
                raise KeyboardInterrupt("Script stopped by user")
        if size is None or size < 0:
            line, self._buffer = self._buffer, ""
            return line
        line, self._buffer = self._buffer[:size], self._buffer[size:]
        return line
    def readable(self):
        return True
    def isatty(self):
        return True

sys.stdin = _SignalReader()

import threading as _threading

def _kraken_trace(frame, event, arg):
    if _kraken_stop_check():
        raise KeyboardInterrupt("Script stopped by user")
    return _kraken_trace

sys.settrace(_kraken_trace)
_threading.settrace(_kraken_trace)

# time.sleep is a C call the trace hook can't interrupt: wait on the engine instead, so Stop and
# Exit end a sleeping script (and its threads) at once.
import time as _time
def _kraken_time_sleep(secs):
    if secs < 0:
        raise ValueError("sleep length must be non-negative")
    if _kraken_sleep(secs):
        raise KeyboardInterrupt("Script stopped by user")
_time.sleep = _kraken_time_sleep

# Stop raises KeyboardInterrupt in the script's threads too: end them quietly.
_kraken_excepthook_orig = _threading.excepthook
def _kraken_excepthook(args):
    if not issubclass(args.exc_type, KeyboardInterrupt):
        _kraken_excepthook_orig(args)
_threading.excepthook = _kraken_excepthook
)";

void WorkerMain(PyState& python, App& app, std::string code, std::string name)
{
    const PyGILState_STATE gstate = PyGILState_Ensure();
    try
    {
        py::dict globals = py::globals();
        globals["_kraken_output"] = py::cpp_function(
            [&python](const std::string& text, bool is_err) { PythonConsoleAppend(python, text, is_err); });
        globals["_kraken_stop_check"] = py::cpp_function([&python]() -> bool { return python.stop_requested.load(); });
        globals["_kraken_input"] = py::cpp_function([&python]() -> std::string { return ReadInputLine(python); },
                                                      py::call_guard<py::gil_scoped_release>());
        globals["_kraken_sleep"] = py::cpp_function([&python](double secs) -> bool
        {
            std::unique_lock lock(python.mutex);
            python.rx_cv.wait_for(lock, std::chrono::duration<double>(secs), [&python] { return python.stop_requested.load(); });
            return python.stop_requested.load();
        }, py::call_guard<py::gil_scoped_release>());
        py::exec(kPrelude);
        try
        {
            const py::module_ builtins = py::module_::import("builtins");
            builtins.attr("exec")(builtins.attr("compile")(code, name, "exec"), globals);
        }
        catch (py::error_already_set& e)
        {
            const std::string what = e.what();
            if (what.find("KeyboardInterrupt") == std::string::npos)
            {
                PythonConsoleAppend(python, what + "\n", true);
            }
        }
        // Threads the script started (daemon ones too) stop at their next traced line: wait
        // for them, or a sleeping one would wake into the next run once stop_requested clears.
        PythonStop(python); // also wakes threads sleeping in time.sleep
        PyEval_SetTrace(nullptr, nullptr); // this thread's own lines must not raise now
        const py::object script_threads = py::eval(
            "lambda: [t for t in _threading.enumerate()"
            " if t is not _threading.main_thread() and not isinstance(t, _threading._DummyThread)]");
        // ponytail: a thread stuck in another long C call (socket recv) is left behind after 2 s. PyThreadState_SetAsyncExc if a leaked thread matters.
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (py::len(script_threads()) > 0 && std::chrono::steady_clock::now() < deadline)
        {
            const py::gil_scoped_release release;
            std::this_thread::sleep_for(10ms);
        }
    }
    catch (const std::exception& e)
    {
        PythonConsoleAppend(python, std::string(e.what()) + "\n", true);
    }
    PyGILState_Release(gstate);

    python.stop_requested = true; // also when the prelude failed
    StopAllPeriodic(python);
    python.running = false;
    if (app.tasks.wake != nullptr)
    {
        app.tasks.wake(); // repaint, so the window shows the end of the run at once
    }
}

// Python property pair for one bus_flag bit (extended / fd / rtr / brs).
auto FlagGetter(uint16_t flag)
{
    return [flag](const BusMessage& msg) { return HasFlag(msg, flag); };
}

auto FlagSetter(uint16_t flag)
{
    return [flag](BusMessage& msg, bool enabled) { msg.flags = enabled ? msg.flags | flag : msg.flags & ~flag; };
}

// Payload length for Message.dlc / set_data: a CAN FD length (0-8, 12, 16, ... 64), LIN 0-8.
// Anything else raises instead of going out as an invalid frame.
int CheckedLength(long long len, bool lin)
{
    if (len < 0 || (lin ? len > 8 : std::ranges::find(kBusDlcLengths, len) == kBusDlcLengths.end()))
    {
        throw py::value_error(lin ? std::format("{} bytes: a LIN frame has 0-8", len)
                                  : std::format("{} bytes is not a CAN FD length (0-8, 12, 16, 20, 24, 32, 48, 64)", len));
    }
    return static_cast<int>(len);
}

} // namespace

// ---------------------------------------------------------------------------
// The embedded "kraken" module. Every function runs on a script thread with the GIL.
// ---------------------------------------------------------------------------
PYBIND11_EMBEDDED_MODULE(kraken, m)
{
    py::class_<BusMessage>(m, "Message")
        .def(py::init<>())
        .def(py::init([](uint32_t id)
        {
            BusMessage msg;
            msg.id = id;
            return msg;
        }))
        .def_property("id", [](const BusMessage& msg) { return msg.id; },
                      [](BusMessage& msg, uint32_t id) { msg.id = id; })
        .def_property("dlc", [](const BusMessage& msg) { return msg.len; },
                      [](BusMessage& msg, int len) { SetLength(msg, CheckedLength(len, msg.type == BusType::kLin)); })
        .def_property("extended", FlagGetter(bus_flag::kExtended), FlagSetter(bus_flag::kExtended))
        .def_property("fd", FlagGetter(bus_flag::kFd), FlagSetter(bus_flag::kFd))
        .def_property("rtr", FlagGetter(bus_flag::kRtr), FlagSetter(bus_flag::kRtr))
        .def_property("brs", FlagGetter(bus_flag::kBrs), FlagSetter(bus_flag::kBrs))
        .def_property_readonly("interface_id", [](const BusMessage& msg) { return msg.iface; })
        .def_property_readonly("timestamp", [](const BusMessage& msg) { return static_cast<double>(msg.ts_ns) / 1e9; })
        .def_property_readonly("is_rx", [](const BusMessage& msg) { return !HasFlag(msg, bus_flag::kTx); })
        .def_property_readonly("is_lin_sleep", [](const BusMessage& msg) { return HasFlag(msg, bus_flag::kLinSleep); })
        .def_property_readonly("is_lin_wakeup", [](const BusMessage& msg) { return HasFlag(msg, bus_flag::kLinWakeup); })
        .def("get_byte", [](const BusMessage& msg, int i) -> uint8_t
        {
            return i >= 0 && i < kBusMaxDataBytes ? msg.data[static_cast<std::size_t>(i)] : 0;
        })
        .def("set_byte", [](BusMessage& msg, int i, uint8_t value)
        {
            if (i >= 0 && i < kBusMaxDataBytes)
            {
                msg.data[static_cast<std::size_t>(i)] = value;
            }
        })
        .def("get_data", [](const BusMessage& msg)
        {
            return py::bytes(reinterpret_cast<const char*>(msg.data.data()), msg.len);
        })
        .def("set_data", [](BusMessage& msg, const py::bytes& data)
        {
            const std::string payload = data;
            const int length = CheckedLength(static_cast<long long>(payload.size()), msg.type == BusType::kLin);
            SetLength(msg, length);
            msg.data.fill(0);
            std::copy_n(payload.data(), length, reinterpret_cast<char*>(msg.data.data()));
        })
        .def_property("bustype",
            [](const BusMessage& msg) -> std::string { return msg.type == BusType::kLin ? "LIN" : "CAN"; },
            [](BusMessage& msg, const std::string& type_name) { msg.type = type_name == "LIN" ? BusType::kLin : BusType::kCan; })
        .def("__repr__", [](const BusMessage& msg)
        {
            std::string text = msg.type == BusType::kLin ? "<kraken.LinMessage id=" : "<kraken.Message id=";
            AppendId(text, msg);
            text += std::format(" dlc={} data=", msg.len);
            AppendBytes(text, std::span<const uint8_t>(msg.data.data(), msg.len), false);
            text += ">";
            return text;
        });

    m.def("make_lin_message", [](uint8_t id, uint8_t dlc)
    {
        BusMessage msg{.id = id, .type = BusType::kLin};
        SetLength(msg, CheckedLength(dlc, true));
        return msg;
    }, py::arg("id"), py::arg("dlc") = 0);

    // --- send / receive ---

    m.def("lin_sleep", [](std::optional<uint16_t> interface_id)
    {
        WithOpenIface(SendIface(interface_id, true), [](Iface& i)
        {
            if (i.ops->lin_sleep_wakeup != nullptr) i.ops->lin_sleep_wakeup(i, false);
        });
    }, py::arg("interface_id") = py::none());

    m.def("lin_wakeup", [](std::optional<uint16_t> interface_id)
    {
        WithOpenIface(SendIface(interface_id, true), [](Iface& i)
        {
            if (i.ops->lin_sleep_wakeup != nullptr) i.ops->lin_sleep_wakeup(i, true);
        });
    }, py::arg("interface_id") = py::none());

    m.def("lin_set_schedule_table", [](uint8_t table_index, std::optional<uint16_t> interface_id)
    {
        WithOpenIface(SendIface(interface_id, true), [table_index](Iface& i)
        {
            if (i.ops->lin_set_schedule != nullptr) i.ops->lin_set_schedule(i, table_index);
        });
    }, py::arg("table_index"), py::arg("interface_id") = py::none());

    m.def("send", [](BusMessage& msg, std::optional<uint16_t> iface_arg)
    {
        const uint16_t interface_id = SendIface(iface_arg);
        if (interface_id >= g_app->ifaces.size())
        {
            throw py::value_error(std::format("no interface with id {}", interface_id));
        }
        msg.iface = interface_id;
        const BusMessage copy = msg;
        bool sent = false;
        {
            py::gil_scoped_release release;
            sent = IfaceSend(g_app->ifaces[interface_id], copy);
        }
        if (!sent)
        {
            throw std::runtime_error(std::format("interface {} not open or send failed", interface_id));
        }
    }, "Send a Message on interface `interface_id` (see interfaces(); default: the first interface of "
       "the running measurement). Raises ValueError for "
       "an unknown id and RuntimeError when the interface is not open (no measurement "
       "running) or the driver rejects the frame.",
       py::arg("msg"), py::arg("interface_id") = py::none());

    m.def("receive", [](double timeout_sec)
    {
        PyState& python = *g_state;
        std::vector<BusMessage> got;
        {
            py::gil_scoped_release release; // an RX thread may be waiting for s.mutex
            std::unique_lock lock(python.mutex);
            python.rx_cv.wait_for(lock, std::chrono::duration<double>(timeout_sec),
                             [&python] { return !python.rx_queue.empty() || python.stop_requested; });
            got.assign(python.rx_queue.begin(), python.rx_queue.end());
            python.rx_queue.clear();
        }
        return got;
    }, py::arg("timeout") = 1.0);

    // --- RX filter, applied before frames enter the receive() queue ---

    m.def("set_filter", [](uint32_t id, uint32_t mask, const py::object& extended, const py::object& interface_id)
    {
        std::scoped_lock lock(g_state->mutex);
        g_state->filter = {.id = id, .mask = mask,
                           .extended = extended.is_none() ? std::nullopt : std::optional<bool>(extended.cast<bool>()),
                           .iface = interface_id.is_none() ? std::nullopt : std::optional<uint16_t>(interface_id.cast<uint16_t>()),
                           .active = true};
    }, "Accept only frames with (id & mask) == (filter id & mask); extended=True/False limits to "
       "extended/standard frames, interface_id to one interface (None: all).",
       py::arg("id"), py::arg("mask") = 0xFFFFFFFFu, py::arg("extended") = py::none(),
       py::arg("interface_id") = py::none());

    m.def("rx_dropped", []() { return g_state->rx_dropped.load(); },
          "Frames dropped this run because the receive() queue was full.");

    m.def("clear_filter", []()
    {
        std::scoped_lock lock(g_state->mutex);
        g_state->filter.active = false;
    });

    // TX echoes are left out of receive() unless enabled.
    m.def("enable_tx_echo", [](bool enabled) { g_state->echo_tx = enabled; }, py::arg("enabled") = true);

    // --- Periodic TX ---

    m.def("send_periodic", [](BusMessage msg, unsigned interval_ms, std::optional<uint16_t> iface_arg) -> int
    {
        const uint16_t interface_id = SendIface(iface_arg);
        PyState& python = *g_state;
        msg.iface = interface_id;
        std::scoped_lock lock(python.periodic_mutex);
        const int handle = python.next_periodic++;
        python.periodic.emplace(handle, std::jthread([&python, msg, interval_ms, interface_id](std::stop_token stop)
        {
            while (!stop.stop_requested() && !python.stop_requested)
            {
                if (interface_id < g_app->ifaces.size())
                {
                    IfaceSend(g_app->ifaces[interface_id], msg);
                }
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval_ms);
                while (std::chrono::steady_clock::now() < deadline)
                {
                    if (stop.stop_requested() || python.stop_requested) return;
                    std::this_thread::sleep_for(10ms);
                }
            }
        }));
        return handle;
    }, py::arg("msg"), py::arg("interval_ms"), py::arg("interface_id") = py::none());

    m.def("stop_periodic", [](int handle)
    {
        py::gil_scoped_release release; // joining must not hold the GIL
        std::scoped_lock lock(g_state->periodic_mutex);
        g_state->periodic.erase(handle); // jthread: request_stop + join
    }, py::arg("handle"));

    // --- UDS (ISO 14229 over ISO-TP; decoders/uds_client.h) ---

    const auto uds_target = [](uint32_t tx_id, uint32_t rx_id, bool extended, std::optional<uint16_t> iface_arg,
                               bool fd, bool brs, std::optional<int> tx_ae, std::optional<int> rx_ae, int padding)
    {
        UdsTarget target{.iface = SendIface(iface_arg), .tx_id = tx_id, .rx_id = rx_id, .extended = extended,
                    .padding = static_cast<uint8_t>(padding), .fd = fd, .brs = brs, .tx_len = 64};
        if (tx_ae)
        {
            target.tx_ae = static_cast<uint8_t>(*tx_ae);
        }
        if (rx_ae)
        {
            target.rx_ae = static_cast<uint8_t>(*rx_ae);
        }
        return target;
    };

    m.def("uds_request", [uds_target](const py::bytes& data, uint32_t tx_id, uint32_t rx_id, bool extended,
                            std::optional<uint16_t> iface_arg, double timeout, bool fd, bool brs,
                            std::optional<int> tx_ae, std::optional<int> rx_ae, int padding, double p2_star) -> py::bytes
    {
        const UdsTarget target = uds_target(tx_id, rx_id, extended, iface_arg, fd, brs, tx_ae, rx_ae, padding);
        const std::string req = data;
        UdsTiming timing;
        timing.p2 = std::chrono::milliseconds(static_cast<int64_t>(timeout * 1000.0));
        timing.p2_star = std::chrono::milliseconds(static_cast<int64_t>(p2_star * 1000.0));
        UdsResult result;
        {
            py::gil_scoped_release release;
            result = UdsRequest(g_app->uds_client, PythonUdsSend, target,
                            std::span(reinterpret_cast<const uint8_t*>(req.data()), req.size()), timing);
        }
        if (result.error.starts_with("no response"))
        {
            PyErr_SetString(PyExc_TimeoutError, result.error.c_str());
            throw py::error_already_set();
        }
        if (!result.error.empty())
        {
            throw std::runtime_error(result.error);
        }
        return {reinterpret_cast<const char*>(result.response.data()), result.response.size()};
    }, "Send a UDS request (bytes, SID first) to tx_id and return the ECU's response from rx_id: "
       "positive (SID + 0x40, ...) or negative (0x7F, SID, NRC). Segments long requests and reassembles "
       "long responses (ISO-TP flow control, CAN FD when fd=True), waits through NRC 0x78 'response "
       "pending'. tx_ae / rx_ae give the leading address byte for extended / mixed addressing. Returns "
       "b'' when the suppress-positive-response bit is set. Raises TimeoutError without an answer within "
       "`timeout` seconds and RuntimeError when the interface is not open.",
       py::arg("data"), py::arg("tx_id") = 0x7E0, py::arg("rx_id") = 0x7E8, py::arg("extended") = false,
       py::arg("interface_id") = py::none(), py::arg("timeout") = 1.0, py::arg("fd") = false, py::arg("brs") = false,
       py::arg("tx_ae") = py::none(), py::arg("rx_ae") = py::none(), py::arg("padding") = 0xCC,
       py::arg("p2_star") = 5.0);

    const auto ecu_dict = [](const UdsEcu& e)
    {
        py::dict result;
        result["tx_id"] = e.tx_id;
        result["rx_id"] = e.rx_id;
        result["extended"] = e.extended;
        result["guessed"] = e.guessed;
        return result;
    };

    m.def("uds_scan", [ecu_dict](std::optional<uint16_t> iface_arg, std::optional<bool> physical,
                                 std::optional<bool> extended, uint32_t first, uint32_t last,
                                 const std::vector<uint8_t>& candidates, uint8_t tester, double wait)
    {
        const uint16_t interface_id = SendIface(iface_arg);
        std::vector<py::dict> out;
        std::vector<UdsEcu> found;
        const auto wait_duration = std::chrono::milliseconds(static_cast<int64_t>(wait * 1000.0));
        {
            py::gil_scoped_release release;
            if (physical.value_or(false))
            {
                for (const bool ext : {false, true})
                {
                    if (extended && *extended != ext)
                    {
                        continue;
                    }
                    UdsSweep uds_sweep;
                    uds_sweep.transport = {.iface = interface_id, .extended = ext};
                    uds_sweep.first = first;
                    uds_sweep.last = last;
                    uds_sweep.tester = tester;
                    uds_sweep.candidates = candidates;
                    uds_sweep.wait = wait_duration;
                    const auto sweep_result = RunUdsSweep(g_app->uds_client, PythonUdsSend, uds_sweep);
                    found.insert(found.end(), sweep_result.begin(), sweep_result.end());
                }
            }
            else
            {
                found = UdsScan(g_app->uds_client, PythonUdsSend, interface_id,
                                 wait_duration.count() ? wait_duration : std::chrono::milliseconds(300), {}, tester);
            }
        }
        for (const UdsEcu& ecu : found)
        {
            out.push_back(ecu_dict(ecu));
        }
        return out;
    }, "Find ECUs. Default: functional TesterPresent to 0x7DF and 0x18DB33<tester>. physical=True instead "
       "sweeps every physical id (11-bit first..last, or 29-bit 0x18DA<node><tester> for each candidate "
       "node, empty = all 256). One dict per ECU: tx_id, rx_id, extended, guessed.",
       py::arg("interface_id") = py::none(), py::arg("physical") = py::none(), py::arg("extended") = py::none(),
       py::arg("first") = 0x700, py::arg("last") = 0x7FF, py::arg("candidates") = std::vector<uint8_t>{},
       py::arg("tester") = 0xF2, py::arg("wait") = 0.0);

    m.def("uds_service_scan", [uds_target](uint32_t tx_id, uint32_t rx_id, bool extended,
                                           std::optional<uint16_t> iface_arg, double timeout)
    {
        const UdsTarget target = uds_target(tx_id, rx_id, extended, iface_arg, false, false, std::nullopt, std::nullopt, 0xCC);
        UdsTiming timing;
        timing.p2 = std::chrono::milliseconds(static_cast<int64_t>(timeout * 1000.0));
        std::vector<UdsServiceProbe> probes;
        {
            py::gil_scoped_release release;
            probes = UdsServiceScan(g_app->uds_client, PythonUdsSend, target, timing);
        }
        std::vector<py::dict> out;
        for (const UdsServiceProbe& uds_service_probe : probes)
        {
            if (!uds_service_probe.Supported())
            {
                continue;
            }
            py::dict entry;
            entry["sid"] = uds_service_probe.sid;
            entry["name"] = UdsServiceName(uds_service_probe.sid);
            out.push_back(entry);
        }
        return out;
    }, "Which services an ECU supports: one dict (sid, name) per supported service.",
       py::arg("tx_id") = 0x7E0, py::arg("rx_id") = 0x7E8, py::arg("extended") = false,
       py::arg("interface_id") = py::none(), py::arg("timeout") = 0.3);

    m.def("uds_did_scan", [uds_target](uint32_t first, uint32_t last, uint32_t tx_id, uint32_t rx_id, bool extended,
                                       std::optional<uint16_t> iface_arg, double timeout)
    {
        const UdsTarget target = uds_target(tx_id, rx_id, extended, iface_arg, false, false, std::nullopt, std::nullopt, 0xCC);
        UdsTiming timing;
        timing.p2 = std::chrono::milliseconds(static_cast<int64_t>(timeout * 1000.0));
        std::vector<UdsDidValue> dids;
        {
            py::gil_scoped_release release;
            dids = UdsDidScan(g_app->uds_client, PythonUdsSend, target, static_cast<uint16_t>(first),
                                static_cast<uint16_t>(last), timing);
        }
        std::vector<py::dict> out;
        for (const UdsDidValue& uds_did_value : dids)
        {
            py::dict entry;
            entry["did"] = uds_did_value.did;
            entry["name"] = std::string(UdsDidName(uds_did_value.did));
            entry["data"] = py::bytes(reinterpret_cast<const char*>(uds_did_value.data.data()), uds_did_value.data.size());
            out.push_back(entry);
        }
        return out;
    }, "ReadDataByIdentifier over a DID range; one dict (did, name, data bytes) per positive answer.",
       py::arg("first") = 0xF180, py::arg("last") = 0xF1FF, py::arg("tx_id") = 0x7E0, py::arg("rx_id") = 0x7E8,
       py::arg("extended") = false, py::arg("interface_id") = py::none(), py::arg("timeout") = 0.3);

    m.def("uds_describe", [](const py::bytes& request, const py::bytes& response)
    {
        const std::string request_bytes = request;
        const std::string response_bytes = response;
        return UdsDescribe(std::span(reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size()),
                            std::span(reinterpret_cast<const uint8_t*>(response_bytes.data()), response_bytes.size()));
    }, "Readable text for a UDS response (DID / DTC / NRC names).",
       py::arg("request"), py::arg("response"));

    m.def("uds_did_name", [](uint16_t did) { return std::string(UdsDidName(did)); },
          "ISO 14229-1 name of a standard data identifier (empty if not standard).", py::arg("did"));

    // --- Trace access (main thread) ---

    m.def("get_trace", [](int count)
    {
        std::vector<BusMessage> snapshot;
        OnMain([&](App& a) { snapshot = TraceCopy(a.trace); });
        if (count > 0 && static_cast<size_t>(count) < snapshot.size())
        {
            snapshot.erase(snapshot.begin(), snapshot.end() - count);
        }
        return snapshot;
    }, py::arg("count") = 0);

    m.def("trace_size", []() -> int
    {
        uint64_t size = 0;
        OnMain([&](App& a) { size = TraceSize(a.trace); });
        return static_cast<int>(size);
    });

    m.def("clear_trace", []() { OnMain([](App& a) { TraceClear(a.trace); }); });

    m.def("save_trace", [](const std::string& path, const py::object& format)
    {
        // An explicit format wins; otherwise infer from the extension. Unlike the GUI save
        // dialog an unrecognised name is an error, not a silent fallback to ASC.
        std::optional<TraceFileFormat> resolved;
        if (format.is_none() && Iequals(std::filesystem::path(path).extension().string(), ".csv"))
        {
            // ponytail: the CSV writer (DBC columns) lives in the UI layer; kraken_python cannot link it.
            throw py::value_error("CSV with decoded signals is written by Trace > Save Trace to File or REST POST /trace/save");
        }
        if (format.is_none())
        {
            resolved = TraceFormatFromPath(path);
            if (!resolved)
            {
                throw py::value_error(std::format("cannot infer trace format from '{}'; pass format=... (one of {})",
                                                  path, FormatNames()));
            }
        }
        else
        {
            const std::string name = format.cast<std::string>();
            resolved = TraceFormatFromName(name);
            if (!resolved)
            {
                throw py::value_error(std::format("unknown trace format '{}'; expected one of {}", name, FormatNames()));
            }
        }
        PyState& python = *g_state;
        RefreshSnapshot(python);
        const std::vector<std::string> names = python.iface_names;
        std::vector<BusMessage> msgs;
        OnMain([&](App& a) { msgs = TraceCopy(a.trace); });
        py::gil_scoped_release release; // plain file IO from here on
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            throw std::runtime_error(std::format("cannot open '{}' for writing", path));
        }
        WriteTraceFile(out, *resolved, msgs,
                         [&names](uint16_t i) { return i < names.size() ? names[i] : std::string{}; });
        out.close();
        if (!out)
        {
            throw std::runtime_error(std::format("error writing '{}'", path));
        }
    }, py::arg("path"), py::arg("format") = py::none(),
       "Save the current trace to a file. The format is taken from `format` "
       "('candump', 'asc', 'mdf', 'pcap', 'pcapng') or inferred from the file "
       "extension. Raises ValueError for an unknown format and RuntimeError if the "
       "file cannot be written.");

    // --- Measurement control (main thread; start/stop go the way of F5/F6) ---

    m.def("measurement_running", []() -> bool
    {
        bool running = false;
        OnMain([&](App& a) { running = a.measuring; });
        return running;
    });

    m.def("start_measurement", []() -> bool
    {
        // AppFrame takes the command after its task drain, so the next task sees the result.
        OnMain([](App& a) { a.menu.pending.set(static_cast<std::size_t>(Command::kMeasurementStart)); });
        bool running = false;
        OnMain([&](App& a) { running = a.measuring; });
        return running;
    });

    m.def("stop_measurement", []() -> bool
    {
        OnMain([](App& a) { a.menu.pending.set(static_cast<std::size_t>(Command::kMeasurementStop)); });
        bool running = false;
        OnMain([&](App& a) { running = a.measuring; });
        return !running;
    });

    // --- Interfaces ---

    m.def("interfaces", []()
    {
        struct Row
        {
            uint16_t id;
            std::string name;
            bool lin;
            std::string state;
        };
        std::vector<Row> rows;
        OnMain([&](App& a)
        {
            for (Iface& iface : a.ifaces)
            {
                const bool in_setup = std::ranges::any_of(a.setup.networks, [&iface](const SetupNetwork& net)
                {
                    return std::ranges::any_of(net.interfaces, [&iface](const SetupInterface& setup_interface)
                    {
                        return setup_interface.enabled && setup_interface.driver == iface.ops->name && setup_interface.name == iface.info.name;
                    });
                });
                if (!in_setup)
                {
                    continue;
                }
                IfaceStats stats;
                rows.push_back({.id = iface.index, .name = iface.info.name, .lin = iface.info.bus_type == BusType::kLin,
                                .state = ReadIfaceStats(iface, stats) ? IfaceStateName(stats.state) : ""});
            }
        });
        py::list result;
        for (const Row& row : rows)
        {
            py::dict entry;
            entry["id"] = row.id;
            entry["name"] = row.name;
            entry["bus_type"] = row.lin ? "LIN" : "CAN";
            entry["state"] = row.state;
            result.append(entry);
        }
        return result;
    }, "The enabled interfaces of the measurement setup as dicts {id, name, bus_type, state}; "
       "`id` is what send() takes. `state` is empty while the interface is not open.");

    m.def("interface_name", [](uint16_t id) -> std::string
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        return id < python.iface_names.size() ? python.iface_names[id] : std::string{};
    });

    m.def("interface_state", [](uint16_t interface_id) -> std::string
    {
        std::string state;
        OnMain([&](App& app)
        {
            IfaceStats stats;
            if (interface_id < app.ifaces.size() && ReadIfaceStats(app.ifaces[interface_id], stats))
            {
                state = IfaceStateName(stats.state);
            }
        });
        return state;
    }, py::arg("interface_id"));

    // --- Logging ---

    m.def("log", [](const std::string& text) { LogInfo(text); });
    m.def("log_info", [](const std::string& text) { LogInfo(text); });
    m.def("log_warning", [](const std::string& text) { LogWarning(text); });
    m.def("log_error", [](const std::string& text) { LogError(text); });

    // --- DBC access (worker-side snapshot of the setup) ---

    m.def("databases", []()
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        py::list result;
        for (const SetupNetwork& net : python.setup.networks)
        {
            for (const auto& db : net.can_dbs)
            {
                py::dict info;
                info["file"] = fs::path(db->path).filename().string();
                info["path"] = db->path;
                info["network"] = net.name;
                py::list msgs;
                for (const auto& [raw_id, msg] : db->messages)
                {
                    py::dict m_info;
                    m_info["name"] = msg.name;
                    m_info["id"] = msg.raw_id;
                    m_info["dlc"] = msg.dlc;
                    py::list names;
                    for (const CanDbSignal& sig : msg.signals)
                    {
                        names.append(sig.name);
                    }
                    m_info["signals"] = names;
                    msgs.append(m_info);
                }
                info["messages"] = msgs;
                result.append(info);
            }
        }
        return result;
    });

    // { "message", "id", "sender"?, "signals": { name: { "value", "raw", "unit", "min", "max", "value_name"? } } } or None
    m.def("decode", [](const BusMessage& msg) -> py::object
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        const CanDbMessage* db = SetupFindCanMessage(python.setup, msg);
        if (db == nullptr)
        {
            return py::none();
        }
        py::dict sigs;
        for (const CanDbSignal& sig : db->signals)
        {
            if (!CanSignalPresent(*db, sig, msg))
            {
                continue;
            }
            const uint64_t raw = CanSignalExtractRaw(sig, msg);
            py::dict info;
            info["value"] = CanSignalRawToPhysical(sig, raw);
            info["raw"] = raw;
            info["unit"] = sig.unit;
            info["min"] = sig.min;
            info["max"] = sig.max;
            if (const std::string_view name = CanSignalValueName(sig, raw); !name.empty())
            {
                info["value_name"] = std::string(name);
            }
            sigs[py::cast(sig.name)] = info;
        }
        py::dict result;
        result["message"] = db->name;
        result["id"] = db->raw_id;
        result["signals"] = sigs;
        if (!db->sender.empty())
        {
            result["sender"] = db->sender;
        }
        return result;
    }, py::arg("msg"));

    m.def("lookup", [](const BusMessage& msg) -> py::object
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        const CanDbMessage* db = SetupFindCanMessage(python.setup, msg);
        return db != nullptr ? py::object(MessageDict(*db)) : py::none();
    }, py::arg("msg"));

    // By name (str) or raw id (int); the same dict as lookup(), or None.
    m.def("find_message", [](const py::object& name_or_id) -> py::object
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        const CanDbMessage* db = FindCanMessage(python.setup, name_or_id);
        return db != nullptr ? py::object(MessageDict(*db)) : py::none();
    }, py::arg("name_or_id"));

    m.def("signal_value", [](const BusMessage& msg, const std::string& signal_name) -> py::object
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        const CanDbMessage* db = SetupFindCanMessage(python.setup, msg);
        const CanDbSignal* sig = db != nullptr ? CanDbFindSignal(*db, signal_name) : nullptr;
        return sig != nullptr ? py::cast(CanSignalExtractPhysical(*sig, msg)) : py::none();
    }, py::arg("msg"), py::arg("signal_name"));

    // Builds a Message with the DBC id and DLC from physical signal values.
    m.def("encode", [](const py::object& name_or_id, const py::dict& values) -> BusMessage
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        const CanDbMessage* db = FindCanMessage(python.setup, name_or_id);
        if (db == nullptr)
        {
            throw py::value_error("message not found in loaded DBC databases");
        }
        BusMessage msg{.id = db->raw_id & kCanIdMaskExtended};
        if ((db->raw_id & 0x80000000u) != 0)
        {
            msg.flags |= bus_flag::kExtended;
        }
        SetLength(msg, db->dlc);
        for (const auto& item : values)
        {
            const std::string name = item.first.cast<std::string>();
            const CanDbSignal* sig = CanDbFindSignal(*db, name);
            if (sig == nullptr)
            {
                throw py::value_error("signal not found in DBC: " + name);
            }
            if (sig->factor == 0.0)
            {
                throw py::value_error(std::format("signal '{}' has factor=0 in DBC - cannot encode", name));
            }
            CanSignalInjectPhysical(*sig, msg, item.second.cast<double>());
        }
        return msg;
    }, py::arg("name_or_id"), py::arg("values"));

    // --- LIN database access ---

    m.def("lin_databases", []()
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        py::list result;
        for (const SetupNetwork& net : python.setup.networks)
        {
            for (const auto& db : net.lin_dbs)
            {
                py::dict info;
                info["file"] = fs::path(db->path).filename().string();
                info["path"] = db->path;
                info["network"] = net.name;
                info["speed"] = static_cast<int>(db->speed_bps);
                info["master"] = db->master_node;
                py::list frames;
                for (const auto& [id, frame] : db->frames)
                {
                    frames.append(LinFrameDict(frame));
                }
                info["frames"] = frames;
                result.append(info);
            }
        }
        return result;
    });

    m.def("find_lin_frame", [](const py::object& name_or_id) -> py::object
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        for (const SetupNetwork& net : python.setup.networks)
        {
            for (const auto& db : net.lin_dbs)
            {
                const LinFrame* frame = nullptr;
                if (py::isinstance<py::str>(name_or_id))
                {
                    frame = LinDbFindFrame(*db, name_or_id.cast<std::string>());
                }
                else if (const auto it = db->frames.find(static_cast<uint8_t>(name_or_id.cast<int>())); it != db->frames.end())
                {
                    frame = &it->second;
                }
                if (frame != nullptr)
                {
                    return LinFrameDict(*frame);
                }
            }
        }
        return py::none();
    }, py::arg("name_or_id"));

    // { "frame", "id", "signals": { name: { "value", "raw", "unit", "value_name"? } } } or None
    m.def("decode_lin", [](const BusMessage& msg) -> py::object
    {
        PyState& python = *g_state;
        RefreshSnapshot(python);
        const LinFrame* frame = SetupFindLinFrame(python.setup, msg);
        if (frame == nullptr)
        {
            return py::none();
        }
        const std::span<const uint8_t> payload(msg.data.data(), msg.len);
        py::dict sigs;
        for (const LinSignal& sig : frame->signals)
        {
            const uint64_t raw = LinSignalExtractRaw(sig, payload);
            py::dict info;
            info["value"] = LinSignalRawToPhysical(sig, raw);
            info["raw"] = raw;
            info["unit"] = sig.unit;
            if (const std::string_view name = LinSignalValueName(sig, raw); !name.empty())
            {
                info["value_name"] = std::string(name);
            }
            sigs[py::cast(sig.name)] = info;
        }
        py::dict result;
        result["frame"] = frame->name;
        result["id"] = frame->id;
        result["signals"] = sigs;
        return result;
    }, py::arg("msg"));

    // --- AUTOSAR E2E Profile 2 ---

    m.def("e2e_p2_compute_crc", [](const BusMessage& msg, uint16_t data_id) -> uint8_t
    {
        return E2eP2ComputeCrc(msg, data_id);
    }, py::arg("msg"), py::arg("data_id"),
       "Compute AUTOSAR E2E Profile 2 CRC-8H2F over msg. Byte 0 is treated as 0x00; byte 1 "
       "must already hold the counter nibble. Returns the CRC byte without modifying the message.");

    m.def("e2e_p2_protect", [](BusMessage& msg, uint16_t data_id, uint8_t counter)
    {
        msg.data[1] = counter & 0x0Fu;
        msg.data[0] = E2eP2ComputeCrc(msg, data_id);
    }, py::arg("msg"), py::arg("data_id"), py::arg("counter"),
       "Write the AUTOSAR E2E Profile 2 header into msg in place: counter nibble in byte 1, "
       "then the CRC in byte 0.");
}

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------

void PythonConsoleAppend(PyState& python, std::string text, bool error)
{
    if (text.empty())
    {
        return;
    }
    std::scoped_lock lock(python.mutex);
    python.console_bytes += text.size();
    if (!python.console.empty() && python.console.back().error == error)
    {
        python.console.back().text += text;
    }
    else
    {
        python.console.push_back({.text = std::move(text), .error = error});
    }
    while (python.console_bytes > kConsoleMaxBytes)
    {
        std::string& front = python.console.front().text;
        if (python.console.size() > 1)
        {
            python.console_bytes -= front.size();
            python.console.erase(python.console.begin());
        }
        else
        {
            const std::size_t drop = front.size() - kConsoleMaxBytes / 2;
            front.erase(0, drop);
            python.console_bytes -= drop;
        }
    }
    ++python.console_total;
}

void PythonConsoleClear(PyState& python)
{
    std::scoped_lock lock(python.mutex);
    python.console.clear();
    python.console_bytes = 0;
    ++python.console_total;
}

void PythonRxConsumer(void* user, const BusMessage& msg)
{
    PyState& python = *static_cast<PyState*>(user);
    if (!python.running.load(std::memory_order_relaxed))
    {
        return;
    }
    if (msg.type == BusType::kCan && HasFlag(msg, bus_flag::kTx) && !python.echo_tx.load(std::memory_order_relaxed))
    {
        return;
    }
    {
        std::scoped_lock lock(python.mutex);
        const PyRxFilter& py_rx_filter = python.filter;
        if (py_rx_filter.active && ((msg.id & py_rx_filter.mask) != (py_rx_filter.id & py_rx_filter.mask)
                         || (py_rx_filter.extended.has_value() && HasFlag(msg, bus_flag::kExtended) != *py_rx_filter.extended)
                         || (py_rx_filter.iface.has_value() && msg.iface != *py_rx_filter.iface)))
        {
            return;
        }
        if (python.rx_queue.size() < kRxQueueMax)
        {
            python.rx_queue.push_back(msg);
            python.rx_cv.notify_one();
            return;
        }
    }
    if (python.rx_dropped.fetch_add(1, std::memory_order_relaxed) == 0)
    {
        LogWarning("Python: receive() queue full (" + std::to_string(kRxQueueMax)
                    + " frames), dropping frames; see kraken.rx_dropped()");
    }
}

void PythonInput(PyState& python, std::string line)
{
    if (!python.running)
    {
        return;
    }
    if (line.empty() || line.back() != '\n')
    {
        line += '\n';
    }
    std::scoped_lock lock(python.mutex);
    python.input_queue.push_back(std::move(line));
    python.input_cv.notify_one();
}

bool PythonRun(App& app, PyState& python, std::string code, std::string name)
{
    g_app = &app;
    g_state = &python;
    if (python.running)
    {
        PythonConsoleAppend(python, "A script is already running.\n", true);
        return false;
    }
    PythonPoll(python);
    PythonConsoleClear(python);
    if (python.main_thread_state == nullptr)
    {
        if (python.init_error.empty())
        {
            SetBundledPythonHome();
            try
            {
                py::initialize_interpreter(false); // no SIGINT handler: Ctrl+C still ends the app
            }
            catch (const std::exception& e)
            {
                python.init_error = e.what();
            }
        }
        if (!python.init_error.empty())
        {
            PythonConsoleAppend(python, "Python interpreter failed to initialize: " + python.init_error + "\n", true);
            return false;
        }
        python.main_thread_state = PyEval_SaveThread(); // the main thread never holds the GIL again
    }
    {
        std::scoped_lock lock(python.mutex);
        python.rx_queue.clear();
        python.input_queue.clear();
        python.filter = {}; // set_filter() lasts one run
    }
    python.rx_dropped = 0;
    python.stop_requested = false;
    python.running = true;
    python.worker = std::jthread([&python, &app, code = std::move(code), name = std::move(name)]() mutable
                            { WorkerMain(python, app, std::move(code), std::move(name)); });
    return true;
}

void PythonStop(PyState& python)
{
    python.stop_requested = true;
    std::scoped_lock lock(python.mutex);
    python.rx_cv.notify_all();
    python.input_cv.notify_all();
}

void PythonPoll(PyState& python)
{
    if (!python.running && python.worker.joinable())
    {
        python.worker.join();
    }
}

void PythonShutdown(App& app, PyState& python)
{
    PythonStop(python);
    // ponytail: time.sleep() is interruptible (prelude); a script blocked in another C call (socket recv) delays exit until it returns.
    while (python.running)
    {
        TasksDrain(app.tasks, app); // the script may be waiting on a main-thread call
        std::this_thread::sleep_for(10ms);
    }
    PythonPoll(python);
    StopAllPeriodic(python);
    if (python.main_thread_state != nullptr)
    {
        PyEval_RestoreThread(static_cast<PyThreadState*>(python.main_thread_state));
        python.main_thread_state = nullptr;
        py::finalize_interpreter();
    }
}
