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

#include "ui/uds_window.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <charconv>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>

#include <imgui.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "core/text.h"
#include "ui/diag_dialog.h"
#include "ui/icons.h"
#include "ui/raw_tx.h"
#include "ui/script_window.h"
#include "ui/theme.h"
#include "ui/uds_hints.h"
#include "ui/workspace_tabs.h"

namespace
{

constexpr auto kTesterPresentPeriod = std::chrono::seconds(2);
constexpr auto kScanWindow = std::chrono::milliseconds(300);
constexpr std::array<int, 8> kFdLengths = {8, 12, 16, 20, 24, 32, 48, 64};

std::string AsciiOf(std::span<const uint8_t> bytes);
std::string DtcListNamed(std::span<const uint8_t> resp, const std::map<uint32_t, std::string>& names);

// An amber warning sign after the last item when `text` is not empty, `text` as its tooltip. The
// value is still sent: the hint only says where it leaves the standard (ui/uds_hints.h).
void Hint(const std::string& text)
{
    if (text.empty())
    {
        return;
    }
    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::PushStyleColor(ImGuiCol_Text, ThemeTextColor(ThemeText::kWarn));
    IconImage(Icon::kWarning);
    ImGui::PopStyleColor();
    ImGui::SetItemTooltip("%s", text.c_str());
}

// Transport (CAN FD, padding, address extension) read from the window onto a target.
void ApplyTransport(UdsTarget& target, const UdsWindow& uds_window)
{
    target.fd = uds_window.fd;
    target.brs = uds_window.brs;
    target.tx_len = static_cast<uint8_t>(kFdLengths[std::clamp(uds_window.tx_len_idx, 0, 7)]);
    target.padding = UdsParseU8Hex(uds_window.padding).value_or(0xCC);
    target.tx_ae = uds_window.tx_ae.empty() ? std::nullopt : UdsParseU8Hex(uds_window.tx_ae);
    target.rx_ae = uds_window.rx_ae.empty() ? std::nullopt : UdsParseU8Hex(uds_window.rx_ae);
}

UdsTiming TimingOf(const UdsWindow& uds_window)
{
    return {.p2 = std::chrono::milliseconds(UdsParseInt(uds_window.p2, 1000)),
            .p2_star = std::chrono::milliseconds(UdsParseInt(uds_window.p2_star, 5000)),
            .n_bs = std::chrono::milliseconds(UdsParseInt(uds_window.n_bs, 1000)),
            .n_cr = std::chrono::milliseconds(UdsParseInt(uds_window.n_cr, 1000))};
}

void LogLine(App& app, UdsWindow& uds_window, const std::string& line)
{
    {
        const std::scoped_lock lock(uds_window.mutex);
        if (uds_window.log.empty())
        {
            uds_window.log_start = std::chrono::steady_clock::now();
        }
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - uds_window.log_start).count();
        uds_window.log.push_back(std::format("{:9.3f}  {}", elapsed, line));
        ++uds_window.log_total;
    }
    if (app.tasks.wake != nullptr)
    {
        app.tasks.wake();
    }
}

std::string TargetText(const UdsTarget& target)
{
    return std::format("{:0{}X} -> {:0{}X}", target.tx_id, target.extended ? 8 : 3, target.rx_id, target.extended ? 8 : 3);
}

void WorkerLoop(std::stop_token stop, App& app, UdsWindow& uds_window)
{
    auto next_tp = std::chrono::steady_clock::now();
    while (!stop.stop_requested())
    {
        std::function<void()> job;
        UdsTarget tp_target;
        bool send_tester_present = false;
        {
            std::unique_lock lock(uds_window.mutex);
            uds_window.cv.wait_until(lock, stop, next_tp, [&] { return !uds_window.jobs.empty(); });
            if (stop.stop_requested())
            {
                return;
            }
            if (!uds_window.jobs.empty())
            {
                job = std::move(uds_window.jobs.front());
                uds_window.jobs.pop_front();
                uds_window.busy = true;
            }
            send_tester_present = uds_window.tester_present;
            tp_target = uds_window.target;
        }
        if (job)
        {
            job();
            const std::scoped_lock lock(uds_window.mutex);
            uds_window.busy = !uds_window.jobs.empty();
        }
        if (std::chrono::steady_clock::now() >= next_tp)
        {
            next_tp = std::chrono::steady_clock::now() + kTesterPresentPeriod;
            if (send_tester_present)
            {
                const std::array<uint8_t, 2> req = {0x3E, 0x80}; // no answer wanted
                (void)UdsRequest(app.uds_client, [&app](const BusMessage& message) { return SendUdsFrame(app, message); }, tp_target, req);
            }
        }
    }
}

void EnsureWorker(App& app, UdsWindow& uds_window)
{
    if (!uds_window.worker.joinable())
    {
        uds_window.worker = std::jthread([&app, &uds_window](std::stop_token stop) { WorkerLoop(stop, app, uds_window); });
    }
}

void Post(App& app, UdsWindow& uds_window, std::function<void()> job)
{
    EnsureWorker(app, uds_window);
    {
        const std::scoped_lock lock(uds_window.mutex);
        uds_window.jobs.push_back(std::move(job));
        uds_window.busy = true;
    }
    uds_window.cv.notify_all();
}

// The selected ECU, or the manual ids when they parse; transport is folded in either way.
std::optional<UdsTarget> CurrentTarget(const UdsWindow& uds_window)
{
    UdsTarget target;
    if (uds_window.ecu >= 0 && uds_window.ecu < static_cast<int>(uds_window.learner.ecus.size()))
    {
        const UdsEcu& e = uds_window.learner.ecus[static_cast<std::size_t>(uds_window.ecu)];
        target = {.iface = e.iface, .tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended};
    }
    else
    {
        const auto tx = UdsParseHexId(uds_window.tx_text);
        const auto rx = UdsParseHexId(uds_window.rx_text);
        if (!tx || !rx || (!uds_window.extended && (*tx > kCanIdMaskStandard || *rx > kCanIdMaskStandard)))
        {
            return std::nullopt;
        }
        target = {.iface = uds_window.iface, .tx_id = *tx, .rx_id = *rx, .extended = uds_window.extended};
    }
    ApplyTransport(target, uds_window);
    return target;
}

// " (name)" of the DID a 22 / 2E / 2F request addresses when the loaded DID text file names it.
std::string DidNote(const std::map<uint32_t, std::string>& names, std::span<const uint8_t> req)
{
    if (names.empty() || req.size() < 3 || (req[0] != 0x22 && req[0] != 0x2E && req[0] != 0x2F))
    {
        return {};
    }
    const auto it = names.find(static_cast<uint32_t>(req[1] << 8 | req[2]));
    return it != names.end() && !it->second.empty() ? std::format(" ({})", it->second) : std::string();
}

void SendRequest(App& app, UdsWindow& uds_window, std::vector<uint8_t> req)
{
    const std::optional<UdsTarget> current_target = CurrentTarget(uds_window);
    if (!current_target || req.empty())
    {
        return;
    }
    const UdsTiming timing = TimingOf(uds_window);
    auto dtc_names = uds_window.dtc_names; // snapshot: the worker must not read the map the main thread edits
    auto defs = uds_window.dtc_defs;
    std::string did = DidNote(uds_window.did_names, req);
    Post(app, uds_window, [&app, &uds_window, target = *current_target, req = std::move(req), timing, dtc_names = std::move(dtc_names), defs = std::move(defs), did = std::move(did)]
    {
        LogLine(app, uds_window, std::format("{}  >> {}  {}{}", TargetText(target), FormatHexBytes(req), UdsDescribeRequest(req), did));
        const UdsResult result = UdsRequest(app.uds_client, [&app](const BusMessage& message) { return SendUdsFrame(app, message); }, target, req, timing);
        if (!result.error.empty())
        {
            LogLine(app, uds_window, "   " + result.error);
            return;
        }
        if (result.suppressed)
        {
            LogLine(app, uds_window, "   sent (no response requested)");
            return;
        }
        std::string text;
        // A DTC list with a loaded DTC text file shows the code and its description.
        if (!dtc_names.empty() && result.response.size() >= 2 && result.response[0] == 0x59
            && (result.response[1] == 0x02 || result.response[1] == 0x0A))
        {
            text = DtcListNamed(result.response, dtc_names);
        }
        else if (!defs.Empty() && result.response.size() >= 6 && result.response[0] == 0x59 && (result.response[1] == 0x04 || result.response[1] == 0x06))
        {
            text = UdsDtcRecordText(result.response, defs);
        }
        else
        {
            text = UdsDescribe(req, result.response) + did;
        }
        for (std::size_t at = text.find('\n'); at != std::string::npos; at = text.find('\n', at + 1))
        {
            text.insert(at + 1, 13, ' '); // DTC lists: every line under the first
        }
        LogLine(app, uds_window, std::format("   << {}\n             {}", FormatHexBytes(result.response), text));
    });
}

std::string EcuLabel(const App& app, const UdsEcu& ecu)
{
    const std::string iface = ecu.iface < app.ifaces.size() ? app.ifaces[ecu.iface].info.name : std::to_string(ecu.iface);
    return std::format("{}: {}{}{}", iface, TargetText({.tx_id = ecu.tx_id, .rx_id = ecu.rx_id, .extended = ecu.extended}),
                       ecu.guessed ? " ?" : "", ecu.name.empty() ? "" : "  " + ecu.name);
}

// Functional TesterPresent on 11 and 29 bit, then each answer's name (DID F197, else VIN F190).
void Scan(App& app, UdsWindow& uds_window, uint16_t iface)
{
    const UdsTiming timing = TimingOf(uds_window);
    UdsTarget transport;
    ApplyTransport(transport, uds_window);
    const uint8_t tester = UdsParseU8Hex(uds_window.tester).value_or(0xF2);
    Post(app, uds_window, [&app, &uds_window, iface, transport, tester]
    {
        const auto send = [&app](const BusMessage& message) { return SendUdsFrame(app, message); };
        LogLine(app, uds_window, std::format("scan: 7DF and 18DB33{:02X} >> 3E 00", tester));
        std::vector<UdsEcu> found = UdsScan(app.uds_client, send, iface, kScanWindow, transport, tester);
        const UdsTiming quick{.p2 = std::chrono::milliseconds(300), .p2_star = std::chrono::milliseconds(2000)};
        for (UdsEcu& ecu : found)
        {
            UdsTarget target{.iface = ecu.iface, .tx_id = ecu.tx_id, .rx_id = ecu.rx_id, .extended = ecu.extended};
            ApplyTransport(target, uds_window);
            for (const uint16_t did : {0xF197, 0xF190})
            {
                const std::array<uint8_t, 3> req = {0x22, static_cast<uint8_t>(did >> 8), static_cast<uint8_t>(did)};
                const UdsResult result = UdsRequest(app.uds_client, send, target, req, quick);
                if (result.response.size() > 3 && result.response[0] == 0x62)
                {
                    for (auto it = result.response.begin() + 3; it != result.response.end(); ++it)
                    {
                        if (*it >= 0x20 && *it < 0x7F)
                        {
                            ecu.name += static_cast<char>(*it);
                        }
                    }
                    break;
                }
            }
            LogLine(app, uds_window, std::format("   found {}{}{}", TargetText(target), ecu.guessed ? " (request id guessed)" : "",
                                         ecu.name.empty() ? "" : "  " + ecu.name));
            const std::scoped_lock lock(uds_window.mutex);
            uds_window.found.push_back(ecu);
        }
        if (found.empty())
        {
            LogLine(app, uds_window, "   no ECU answered");
        }
    });
}

void RunSweep(App& app, UdsWindow& uds_window, UdsSweep sweep)
{
    uds_window.cancel.store(false);
    Post(app, uds_window, [&app, &uds_window, sweep = std::move(sweep)]
    {
        const auto send = [&app](const BusMessage& message) { return SendUdsFrame(app, message); };
        LogLine(app, uds_window, sweep.transport.extended
                             ? std::format("sweep 29-bit: 18DA<node>{:02X} >> 3E 00 ({} candidates)",
                                           sweep.tester, sweep.candidates.empty() ? 256 : sweep.candidates.size())
                             : std::format("sweep 11-bit: {:03X}..{:03X} >> 3E 00", sweep.first, sweep.last));
        const auto on_found = [&app, &uds_window](const UdsEcu& ecu)
        {
            LogLine(app, uds_window, std::format("   found {}{}",
                                         TargetText({.tx_id = ecu.tx_id, .rx_id = ecu.rx_id, .extended = ecu.extended}),
                                         ecu.guessed ? " (request id guessed)" : ""));
            const std::scoped_lock lock(uds_window.mutex);
            uds_window.found.push_back(ecu);
        };
        const auto found = RunUdsSweep(app.uds_client, send, sweep, on_found, &uds_window.cancel);
        LogLine(app, uds_window, uds_window.cancel.load() ? "   stopped" : std::format("   done, {} ECU(s)", found.size()));
    });
}

void ServiceScan(App& app, UdsWindow& uds_window, UdsTarget target)
{
    uds_window.cancel.store(false);
    const UdsTiming timing = TimingOf(uds_window);
    Post(app, uds_window, [&app, &uds_window, target, timing]
    {
        const auto send = [&app](const BusMessage& message) { return SendUdsFrame(app, message); };
        LogLine(app, uds_window, std::format("{}  services >>", TargetText(target)));
        const auto probes = UdsServiceScan(app.uds_client, send, target, timing, &uds_window.cancel);
        std::string list;
        for (const UdsServiceProbe& uds_service_probe : probes)
        {
            if (uds_service_probe.Supported())
            {
                list += (list.empty() ? "" : " ") + UdsServiceName(uds_service_probe.sid);
            }
        }
        LogLine(app, uds_window, "   " + (list.empty() ? "none" : list));
        const std::scoped_lock lock(uds_window.mutex);
        for (UdsEcu& ecu : uds_window.learner.ecus)
        {
            if (ecu.iface == target.iface && ecu.extended == target.extended && ecu.rx_id == target.rx_id)
            {
                ecu.services = list;
            }
        }
    });
}

// target_info: the answers also go to uds_window.target_info (the DID tab's Read target info).
void DidScan(App& app, UdsWindow& uds_window, UdsTarget target, uint16_t first, uint16_t last, bool target_info = false)
{
    uds_window.cancel.store(false);
    if (target_info)
    {
        const std::scoped_lock lock(uds_window.mutex);
        uds_window.target_info.clear();
    }
    const UdsTiming timing = TimingOf(uds_window);
    Post(app, uds_window, [&app, &uds_window, target, first, last, timing, target_info]
    {
        const auto send = [&app](const BusMessage& message) { return SendUdsFrame(app, message); };
        LogLine(app, uds_window, std::format("{}  DIDs {:04X}..{:04X} >>", TargetText(target), first, last));
        const auto on_found = [&app, &uds_window, target_info](const UdsDidValue& uds_did_value)
        {
            const std::string_view did_name = UdsDidName(uds_did_value.did);
            LogLine(app, uds_window, std::format("   {:04X}{} = {}  \"{}\"", uds_did_value.did, did_name.empty() ? "" : std::format(" {}", did_name),
                                         FormatHexBytes(uds_did_value.data), AsciiOf(uds_did_value.data)));
            if (target_info)
            {
                const std::scoped_lock lock(uds_window.mutex);
                uds_window.target_info.push_back(uds_did_value);
            }
        };
        const auto dids = UdsDidScan(app.uds_client, send, target, first, last, timing, on_found, &uds_window.cancel);
        LogLine(app, uds_window, uds_window.cancel.load() ? "   stopped" : std::format("   done, {} DID(s)", dids.size()));
    });
}

// A DID value as text ('.' for the odd binary byte) when at least half of it is printable
// characters, hex otherwise (also when it is only padding: blanks, 00, FF).
std::string DidValueText(std::span<const uint8_t> data)
{
    const auto text = std::ranges::count_if(data, [](uint8_t byte) { return byte > 0x20 && byte < 0x7F; });
    if (text == 0 || text * 2 < static_cast<std::ptrdiff_t>(data.size()))
    {
        return FormatHexBytes(data);
    }
    return std::string(Trim(AsciiOf(data)));
}

// Right half of the DID tab: Read, then DID / name / value of every identification DID answered.
void DrawTargetInfo(App& app, UdsWindow& uds_window)
{
    const std::optional<UdsTarget> current_target = CurrentTarget(uds_window);
    std::vector<UdsDidValue> info;
    bool busy = false;
    {
        const std::scoped_lock lock(uds_window.mutex);
        info = uds_window.target_info;
        busy = uds_window.busy;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Target");
    ImGui::SameLine();
    ImGui::BeginDisabled(busy || !current_target);
    if (ImGui::Button("Read target info"))
    {
        DidScan(app, uds_window, *current_target, 0xF180, 0xF19F, true); // the ISO 14229 identification DIDs
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("22 F180..F19F: part numbers, versions, serial number, VIN, ...");
    if (info.empty())
    {
        return;
    }
    const auto did_name = [&uds_window](uint16_t did)
    {
        const auto it = uds_window.did_names.find(did);
        return it != uds_window.did_names.end() ? it->second : std::string(UdsDidName(did));
    };
    ImGui::SameLine();
    if (ImGui::Button("Copy all"))
    {
        std::string all;
        for (const UdsDidValue& uds_did_value : info)
        {
            std::format_to(std::back_inserter(all), "{:04X}\t{}\t{}\n", uds_did_value.did, did_name(uds_did_value.did), DidValueText(uds_did_value.data));
        }
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SetItemTooltip("DID, name and value of every row, tab separated");
    if (ImGui::BeginTable("##target_info", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
    {
        ImGui::TableSetupColumn("DID", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Value");
        ImGui::TableHeadersRow();
        for (const UdsDidValue& uds_did_value : info)
        {
            const std::string value = DidValueText(uds_did_value.data);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            // The whole row is one selectable: a click copies the value.
            if (ImGui::Selectable(std::format("{:04X}", uds_did_value.did).c_str(), false, ImGuiSelectableFlags_SpanAllColumns))
            {
                ImGui::SetClipboardText(value.c_str());
            }
            ImGui::SetItemTooltip("Click: copy the value\n%s", FormatHexBytes(uds_did_value.data).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(did_name(uds_did_value.did).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
        }
        ImGui::EndTable();
    }
}

std::string DtcListNamed(std::span<const uint8_t> resp, const std::map<uint32_t, std::string>& names);

// Reads DTCs (19 02 FF) from every learned ECU in one sweep, logging each node's codes.
void ReadAllDtcs(App& app, UdsWindow& uds_window)
{
    uds_window.cancel.store(false);
    std::vector<UdsEcu> ecus;
    {
        const std::scoped_lock lock(uds_window.mutex);
        ecus = uds_window.learner.ecus;
    }
    auto names = uds_window.dtc_names;
    UdsTarget transport;
    ApplyTransport(transport, uds_window);
    const UdsTiming timing = TimingOf(uds_window);
    Post(app, uds_window, [&app, &uds_window, ecus = std::move(ecus), names = std::move(names), transport, timing]
    {
        const auto send = [&app](const BusMessage& message) { return SendUdsFrame(app, message); };
        LogLine(app, uds_window, std::format("read DTCs from {} node(s) >>", ecus.size()));
        const std::array<uint8_t, 3> req = {0x19, 0x02, 0xFF};
        for (const UdsEcu& ecu : ecus)
        {
            if (uds_window.cancel.load())
            {
                break;
            }
            UdsTarget target = transport;
            target.iface = ecu.iface;
            target.tx_id = ecu.tx_id;
            target.rx_id = ecu.rx_id;
            target.extended = ecu.extended;
            const UdsResult result = UdsRequest(app.uds_client, send, target, req, timing);
            const std::string who = std::format("{}{}", TargetText(target), ecu.name.empty() ? "" : "  " + ecu.name);
            if (!result.error.empty())
            {
                LogLine(app, uds_window, std::format("   {}: {}", who, result.error));
            }
            else if (result.response.size() >= 3 && result.response[0] == 0x59)
            {
                std::string text = names.empty() ? UdsDescribe(req, result.response) : DtcListNamed(result.response, names);
                for (std::size_t at = text.find('\n'); at != std::string::npos; at = text.find('\n', at + 1))
                {
                    text.insert(at + 1, 6, ' ');
                }
                LogLine(app, uds_window, std::format("   {}: {}", who, text));
            }
        }
        LogLine(app, uds_window, uds_window.cancel.load() ? "   stopped" : "   done");
    });
}

// Printable form of raw bytes: non-printable bytes become '.', so a DID value never dumps control
// characters into the log.
std::string AsciiOf(std::span<const uint8_t> bytes)
{
    std::string text;
    for (const uint8_t byte : bytes)
    {
        text += (byte >= 0x20 && byte < 0x7F) ? static_cast<char>(byte) : '.';
    }
    return text;
}

// Loads a DTC text file: one "code text" per line, code a hex trouble code (F00016, 0xF00016),
// the rest free text; '#' lines and blanks are skipped. Returns how many codes were read, -1 on
// a file that could not be opened.
int LoadDtcFile(std::map<uint32_t, std::string>& out, const std::string& path, UdsDtcDefs* defs = nullptr)
{
    std::ifstream file(path);
    if (!file)
    {
        return -1;
    }
    std::ostringstream text;
    text << file.rdbuf();
    out.clear();
    ParseCodeLines(text.str(), out);
    if (defs)
    {
        *defs = {};
        ParseDtcDefs(text.str(), *defs);
    }
    return static_cast<int>(out.size());
}

// A 19 02 / 19 0A DTC list with the loaded text appended per code.
std::string DtcListNamed(std::span<const uint8_t> resp, const std::map<uint32_t, std::string>& names)
{
    std::string lines;
    int count = 0;
    for (std::size_t i = 3; i + 4 <= resp.size(); i += 4, ++count)
    {
        const uint32_t code = (static_cast<uint32_t>(resp[i]) << 16) | (static_cast<uint32_t>(resp[i + 1]) << 8) | resp[i + 2];
        const auto it = names.find(code);
        lines += std::format("\n  {:06X} status 0x{:02X}{}", code, resp[i + 3],
                         it != names.end() ? "  " + it->second : "");
    }
    return std::format("{} DTC{}{}", count, count == 1 ? "" : "s", lines);
}

// Hex text of n bytes as a big-endian number (DID, routine id).
std::optional<std::vector<uint8_t>> HexField(const std::string& text, std::size_t length)
{
    auto bytes = ParseHexBytes(text);
    if (!bytes || bytes->size() != length)
    {
        return std::nullopt;
    }
    return bytes;
}

std::vector<uint8_t> Concat(std::initializer_list<uint8_t> head, std::span<const uint8_t> first, std::span<const uint8_t> second = {})
{
    std::vector<uint8_t> out(head);
    out.insert(out.end(), first.begin(), first.end());
    out.insert(out.end(), second.begin(), second.end());
    return out;
}

// --- tabs ---

// One service tab: its body is disabled without a target.
bool BeginSection(const char* label, bool ok)
{
    if (!ImGui::BeginTabItem(label))
    {
        return false;
    }
    ImGui::Spacing();
    ImGui::BeginDisabled(!ok);
    return true;
}

void EndSection()
{
    ImGui::EndDisabled();
    ImGui::EndTabItem();
}

// The service tabs of the window's tab bar (the caller has begun it), DTC first: reading and
// clearing trouble codes is what the window is mostly used for.
void DrawServiceTabs(App& app, UdsWindow& uds_window, bool ok)
{
    const float em = ImGui::GetFontSize();
    const ImGuiStyle& style = ImGui::GetStyle();
    // More air than the default style: the rows are dense button strips.
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemSpacing.x * 1.5f, style.ItemSpacing.y * 2.0f));

    if (BeginSection("DTC", ok))
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Report");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 12.0f);
        ImGui::Combo("##dtcreport", &uds_window.dtc_report,
                     "count (01)\0by status (02)\0supported (0A)\0snapshot (04)\0extended (06)\0");
        ImGui::SameLine();
        ImGui::TextUnformatted("Status mask");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 3.0f);
        ImGui::InputText("##dtcmask", &uds_window.dtc_mask, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SetItemTooltip("status mask for 01/02/0A");
        if (uds_window.dtc_report <= 2)
        {
            Hint(UdsHintDtcMask(uds_window.dtc_mask));
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("DTC");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputTextWithHint("##dtccode", "DTC", &uds_window.dtc_code, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SetItemTooltip("3-byte DTC for 04/06");

        const ImVec2 big(em * 9.0f, ImGui::GetFrameHeight() * 1.4f);
        if (ImGui::Button("Read DTCs", big))
        {
            static constexpr std::array<uint8_t, 5> kSub = {0x01, 0x02, 0x0A, 0x04, 0x06};
            const uint8_t subfunction = kSub[static_cast<std::size_t>(std::clamp(uds_window.dtc_report, 0, 4))];
            if (subfunction == 0x04 || subfunction == 0x06) // need a DTC + (04) record number / (06) record 0xFF
            {
                const auto code = HexField(uds_window.dtc_code, 3);
                if (code)
                {
                    SendRequest(app, uds_window, Concat({0x19, subfunction}, *code, std::array<uint8_t, 1>{0xFF}));
                }
            }
            else
            {
                const uint8_t mask = UdsParseU8Hex(uds_window.dtc_mask).value_or(0xFF);
                SendRequest(app, uds_window, {0x19, subfunction, mask});
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Clear DTCs", big))
        {
            SendRequest(app, uds_window, {0x14, 0xFF, 0xFF, 0xFF});
        }
        ImGui::SetItemTooltip("14 FF FF FF: all groups");

        // DTC text file: codes read by "Read DTCs" get their description from it.
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("DTC text");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 20.0f);
        ImGui::InputTextWithHint("##dtcfile", "path to a 'code text' file", &uds_window.dtc_file);
        ImGui::SameLine();
        if (ImGui::Button("Load##dtc"))
        {
            const int loaded_count = LoadDtcFile(uds_window.dtc_names, uds_window.dtc_file, &uds_window.dtc_defs);
            LogLine(app, uds_window, loaded_count < 0 ? std::format("DTC file: cannot open {}", uds_window.dtc_file)
                                   : std::format("DTC file: loaded {} code(s), {} extended data record layout(s), {} snapshot DID(s) from {}",
                                                 loaded_count, uds_window.dtc_defs.ext.size(), uds_window.dtc_defs.snap.size(), uds_window.dtc_file));
        }
        ImGui::SetItemTooltip("One \"<hex code> <text>\" per line, e.g. \"F00016 Oil pressure low\".\n"
                              "# lines are comments. Read DTCs then shows each code's text.\n"
                              "\"ext <record> <name>:<type> ...\" lines (types u8 u16 u24 u32 time, optional *scale +offset)\n"
                              "describe the extended data records (19 06), e.g. \"ext 02 first:time last:time\";\n"
                              "\"snap <DID> <name>:<type>\" lines the DIDs of the snapshot records (19 04).");
        if (!uds_window.dtc_names.empty() || !uds_window.dtc_defs.Empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%zu codes, %zu ext, %zu snap", uds_window.dtc_names.size(), uds_window.dtc_defs.ext.size(), uds_window.dtc_defs.snap.size());
        }
        EndSection();
    }

    if (BeginSection("Session", ok))
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Session");
        ImGui::SameLine();
        for (const auto& [label, sub] : {std::pair{"Default", 0x01}, {"Programming", 0x02}, {"Extended", 0x03}})
        {
            if (ImGui::Button(label))
            {
                SendRequest(app, uds_window, {0x10, static_cast<uint8_t>(sub)});
            }
            ImGui::SameLine();
        }
        {
            const std::scoped_lock lock(uds_window.mutex);
            ImGui::Checkbox("Tester present", &uds_window.tester_present);
        }
        ImGui::SetItemTooltip("3E 80 every 2 s to the selected ECU, keeps a non-default session open");
        ImGui::SameLine();
        if (ImGui::Button("Tester Present"))
        {
            SendRequest(app, uds_window, {0x3E, 0x00});
        }
        ImGui::SetItemTooltip("one 3E 00 now");

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Reset");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::Combo("##reset", &uds_window.reset_kind, "hard\0keyOffOn\0soft\0");
        ImGui::SameLine();
        if (ImGui::Button("ECU Reset"))
        {
            SendRequest(app, uds_window, {0x11, static_cast<uint8_t>(uds_window.reset_kind + 1)});
        }
        EndSection();
    }
    if (uds_window.tester_present)
    {
        EnsureWorker(app, uds_window); // it sends them, also while the section is folded
    }

    if (BeginSection("DID", ok))
    {
        // Two halves: DID read / write on the left, what the target is (identification DIDs) on the right.
        const bool split = ImGui::BeginTable("##did_split", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV);
        if (split)
        {
            ImGui::TableNextColumn();
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("DID");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 4.0f);
        ImGui::InputText("##did", &uds_window.did, ImGuiInputTextFlags_CharsHexadecimal);
        if (!uds_window.did_names.empty())
        {
            // The DIDs of the loaded DID text file: picking one fills the field.
            ImGui::SameLine(0.0f, 0.0f);
            if (ImGui::BeginCombo("##didpick", nullptr, ImGuiComboFlags_NoPreview | ImGuiComboFlags_HeightLarge))
            {
                for (const auto& [did_id, name] : uds_window.did_names)
                {
                    const std::string hex = std::format("{:04X}", did_id);
                    if (ImGui::Selectable(std::format("{}  {}", hex, name).c_str(), hex == uds_window.did))
                    {
                        uds_window.did = hex;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("DIDs from the DID text file");
        }
        const auto did = HexField(uds_window.did, 2);
        const uint16_t did_value = did ? static_cast<uint16_t>((*did)[0] << 8 | (*did)[1]) : 0;
        if (did)
        {
            Hint(UdsHintDid(did_value, false));
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!did);
        if (ImGui::Button("Read"))
        {
            SendRequest(app, uds_window, Concat({0x22}, *did));
        }
        if (did)
        {
            // The DID's name: the per-product file first, then the ISO 14229 standard DIDs.
            const uint16_t did_id = static_cast<uint16_t>((*did)[0] << 8 | (*did)[1]);
            const auto it = uds_window.did_names.find(did_id);
            const std::string_view name = it != uds_window.did_names.end() ? std::string_view(it->second) : UdsDidName(did_id);
            if (!name.empty())
            {
                ImGui::SameLine();
                ImGui::TextDisabled("%.*s", static_cast<int>(name.size()), name.data());
            }
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Data");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 14.0f);
        ImGui::InputTextWithHint("##did_data", "data (hex)", &uds_window.did_data);
        const auto did_data = ParseHexBytes(uds_window.did_data);
        ImGui::SameLine();
        ImGui::BeginDisabled(!did_data || did_data->empty());
        if (ImGui::Button("Write"))
        {
            SendRequest(app, uds_window, Concat({0x2E}, *did, *did_data));
        }
        ImGui::EndDisabled();
        if (did && did_value == 0xF186)
        {
            Hint(UdsHintDid(did_value, true));
        }
        ImGui::EndDisabled();

        // DID text file, per product: the names shown next to the field and in the log.
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("DID text");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 20.0f);
        ImGui::InputTextWithHint("##didfile", "path to a 'DID name' file", &uds_window.did_file);
        const auto load_did_file = [&]
        {
            const int loaded_count = LoadDtcFile(uds_window.did_names, uds_window.did_file);
            LogLine(app, uds_window, loaded_count < 0 ? std::format("DID file: cannot open {}", uds_window.did_file)
                                   : std::format("DID file: loaded {} DID(s) from {}", loaded_count, uds_window.did_file));
        };
        ImGui::SameLine();
        if (ImGui::Button("Browse...##did"))
        {
            FileDialogOpen(uds_window.did_dialog, FileDialogMode::kOpen, "DID Text File", uds_window.did_file,
                             {{"Text (*.txt)", "*.txt"}, {"All Files", "*"}});
        }
        for (const std::string& picked : FileDialogDraw(uds_window.did_dialog))
        {
            uds_window.did_file = picked;
            load_did_file();
        }
        ImGui::SameLine();
        if (ImGui::Button("Load##did"))
        {
            load_did_file();
        }
        ImGui::SetItemTooltip("One \"<hex DID> <name>\" per line, e.g. \"F190 VIN\", # lines are comments.\n"
                              "scripts/kraken_mcp.py write_did_file writes one per product.");
        if (!uds_window.did_names.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%zu DIDs", uds_window.did_names.size());
        }
        if (split)
        {
            ImGui::TableNextColumn();
            DrawTargetInfo(app, uds_window);
            ImGui::EndTable();
        }
        EndSection();
    }

    if (BeginSection("Routine / I/O / Memory", ok))
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Routine");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 4.0f);
        ImGui::InputText("##rid", &uds_window.routine, ImGuiInputTextFlags_CharsHexadecimal);
        const auto rid = HexField(uds_window.routine, 2);
        if (rid)
        {
            Hint(UdsHintRid(static_cast<uint16_t>((*rid)[0] << 8 | (*rid)[1])));
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::InputTextWithHint("##rid_data", "options (hex)", &uds_window.routine_data);
        const auto rid_data = ParseHexBytes(uds_window.routine_data);
        ImGui::BeginDisabled(!rid || !rid_data);
        for (const auto& [label, sub] : {std::pair{"Start", 0x01}, {"Stop", 0x02}, {"Results", 0x03}})
        {
            ImGui::SameLine();
            if (ImGui::Button(label))
            {
                SendRequest(app, uds_window, Concat({0x31, static_cast<uint8_t>(sub)}, *rid, *rid_data));
            }
        }
        ImGui::EndDisabled();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("I/O");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 4.0f);
        ImGui::InputText("##io_did", &uds_window.io_did, ImGuiInputTextFlags_CharsHexadecimal);
        const auto io_did = HexField(uds_window.io_did, 2);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::InputTextWithHint("##io_data", "control+state (hex)", &uds_window.io_data);
        const auto io_data = ParseHexBytes(uds_window.io_data);
        ImGui::SameLine();
        ImGui::BeginDisabled(!io_did);
        if (ImGui::Button("returnControl"))
        {
            SendRequest(app, uds_window, Concat({0x2F}, *io_did, std::array<uint8_t, 1>{0x00}));
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!io_data || io_data->empty());
        if (ImGui::Button("shortTermAdjust"))
        {
            SendRequest(app, uds_window, Concat({0x2F}, *io_did, Concat({0x03}, *io_data)));
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Memory");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 8.0f);
        ImGui::InputTextWithHint("##mem_addr", "addr", &uds_window.mem_addr, ImGuiInputTextFlags_CharsHexadecimal);
        const auto maddr = ParseHexBytes(uds_window.mem_addr);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputTextWithHint("##mem_size", "size", &uds_window.mem_size, ImGuiInputTextFlags_CharsHexadecimal);
        const auto msize = ParseHexBytes(uds_window.mem_size);
        ImGui::SameLine();
        ImGui::BeginDisabled(!maddr || !msize || maddr->empty() || msize->empty() || maddr->size() > 15 || msize->size() > 15);
        if (ImGui::Button("Read mem"))
        {
            // 23 <ALFID> <addr..> <size..>: ALFID high nibble = size bytes, low nibble = addr bytes.
            const uint8_t alfid = static_cast<uint8_t>((msize->size() << 4) | maddr->size());
            SendRequest(app, uds_window, Concat({0x23, alfid}, *maddr, *msize));
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::InputTextWithHint("##mem_data", "data (hex)", &uds_window.mem_data);
        const auto mdata = ParseHexBytes(uds_window.mem_data);
        ImGui::SameLine();
        ImGui::BeginDisabled(!mdata || mdata->empty());
        if (ImGui::Button("Write mem"))
        {
            const uint8_t alfid = static_cast<uint8_t>((msize->size() << 4) | maddr->size());
            SendRequest(app, uds_window, Concat({0x3D, alfid}, *maddr, Concat({}, *msize, *mdata)));
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        EndSection();
    }

    if (BeginSection("Security", ok))
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Level");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 3.0f);
        ImGui::InputText("##sec_level", &uds_window.sec_level, ImGuiInputTextFlags_CharsHexadecimal);
        const auto level = UdsParseU8Hex(uds_window.sec_level);
        Hint(UdsHintSecurityLevel(uds_window.sec_level));
        ImGui::SameLine();
        ImGui::BeginDisabled(!level);
        if (ImGui::Button("Request seed"))
        {
            SendRequest(app, uds_window, {0x27, static_cast<uint8_t>(*level | 1)}); // odd sub-function requests the seed
        }
        ImGui::EndDisabled();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Key");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 12.0f);
        ImGui::InputTextWithHint("##sec_key", "key (hex)", &uds_window.sec_key);
        const auto key = ParseHexBytes(uds_window.sec_key);
        ImGui::SameLine();
        ImGui::BeginDisabled(!level || !key || key->empty());
        if (ImGui::Button("Send key"))
        {
            SendRequest(app, uds_window, Concat({0x27, static_cast<uint8_t>((*level | 1) + 1)}, *key));
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("No key algorithm is built in: compute the key from the seed yourself\n"
                              "(or in a Python script) and paste it here. Last seed is shown in the log.");
        EndSection();
    }

    if (BeginSection("Raw", ok))
    {
        const auto raw = ParseHexBytes(uds_window.raw);
        ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Send").x - style.FramePadding.x * 2.0f - style.ItemSpacing.x * 1.5f);
        const bool enter = ImGui::InputTextWithHint("##raw", "request bytes (hex), Enter sends", &uds_window.raw, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        ImGui::BeginDisabled(!raw || raw->empty());
        if ((ImGui::Button("Send") || enter) && raw && !raw->empty())
        {
            SendRequest(app, uds_window, *raw);
        }
        ImGui::EndDisabled();
        // What the typed bytes mean, so a hand-written request can be checked before it goes out.
        const std::string meaning = !uds_window.raw.empty() && !raw ? std::string("not hex bytes")
            : raw && !raw->empty() ? UdsDescribeRequest(*raw) + DidNote(uds_window.did_names, *raw) : std::string();
        if (!meaning.empty())
        {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", meaning.c_str());
            ImGui::PopTextWrapPos();
        }
        if (raw)
        {
            if (const std::string hint = UdsHintRaw(*raw); !hint.empty())
            {
                Hint(hint);
                ImGui::SameLine();
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kWarn)), "%s", hint.c_str());
            }
        }
        EndSection();
    }

    ImGui::PopStyleVar();
}

void DrawScanTab(App& app, UdsWindow& uds_window, bool busy)
{
    const float em = ImGui::GetFontSize();
    const uint16_t iface = uds_window.ecu >= 0 && uds_window.ecu < static_cast<int>(uds_window.learner.ecus.size())
        ? uds_window.learner.ecus[static_cast<std::size_t>(uds_window.ecu)].iface : uds_window.iface;

    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Functional"))
    {
        Scan(app, uds_window, iface);
    }
    ImGui::SetItemTooltip("TesterPresent to 0x7DF and 0x18DB33<tester>; every ECU that answers is added and named");
    ImGui::SameLine();
    ImGui::TextUnformatted("tester");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputText("##tester", &uds_window.tester, ImGuiInputTextFlags_CharsHexadecimal);
    ImGui::SetItemTooltip("29-bit tester address of Functional and Sweep 29-bit (0x18DA<node><tester>)");
    Hint(UdsHintByte(uds_window.tester, 0xF2));
    ImGui::SameLine();
    if (ImGui::Button("Sweep 11-bit"))
    {
        UdsSweep uds_sweep;
        uds_sweep.transport = {.iface = iface};
        ApplyTransport(uds_sweep.transport, uds_window);
        uds_sweep.first = UdsParseHexId(uds_window.sweep_first).value_or(0x700);
        uds_sweep.last = UdsParseHexId(uds_window.sweep_last).value_or(0x7FF);
        uds_sweep.wait = std::chrono::milliseconds(UdsParseInt(uds_window.sweep_wait, 40));
        RunSweep(app, uds_window, std::move(uds_sweep));
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##swfirst", &uds_window.sweep_first, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintHexId(uds_window.sweep_first, 0x700, kCanIdMaskStandard));
    ImGui::SameLine();
    ImGui::TextUnformatted("..");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##swlast", &uds_window.sweep_last, ImGuiInputTextFlags_CharsHexadecimal);
    if (std::string h = UdsHintHexId(uds_window.sweep_last, 0x7FF, kCanIdMaskStandard); !h.empty())
    {
        Hint(h);
    }
    else if (UdsParseHexId(uds_window.sweep_first).value_or(0x700) > UdsParseHexId(uds_window.sweep_last).value_or(0x7FF))
    {
        Hint("The first id is above the last: nothing is swept.");
    }

    if (ImGui::Button("Sweep 29-bit"))
    {
        UdsSweep uds_sweep;
        uds_sweep.transport = {.iface = iface, .extended = true};
        ApplyTransport(uds_sweep.transport, uds_window);
        uds_sweep.tester = UdsParseU8Hex(uds_window.tester).value_or(0xF2);
        uds_sweep.wait = std::chrono::milliseconds(UdsParseInt(uds_window.sweep_wait, 40));
        if (uds_window.sweep_j1939)
        {
            uds_sweep.candidates = uds_window.learner.j1939_sources; // the source addresses seen on the bus
        }
        RunSweep(app, uds_window, std::move(uds_sweep));
    }
    ImGui::SetItemTooltip("Requests 18DA<node><tester> for each candidate node address");
    ImGui::SameLine();
    ImGui::Checkbox("J1939 nodes only", &uds_window.sweep_j1939);
    ImGui::SetItemTooltip(uds_window.learner.j1939_sources.empty()
                              ? "No 29-bit source addresses seen yet; off = sweep all 256"
                              : "Sweep only the source addresses seen in the 29-bit traffic; off = all 256");

    ImGui::SameLine();
    ImGui::TextUnformatted("wait");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##swwait", &uds_window.sweep_wait);
    ImGui::SetItemTooltip("milliseconds to listen after each request");
    Hint(UdsHintMs(uds_window.sweep_wait, 40, 0, false, ""));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!busy);
    if (ImGui::Button("Stop"))
    {
        uds_window.cancel.store(true);
    }
    ImGui::EndDisabled();

    // DID sweep on the selected ECU.
    const std::optional<UdsTarget> current_target = CurrentTarget(uds_window);
    ImGui::BeginDisabled(busy || !current_target);
    if (ImGui::Button("Scan DIDs"))
    {
        DidScan(app, uds_window, *current_target, UdsParseHexId(uds_window.did_first).value_or(0xF180), UdsParseHexId(uds_window.did_last).value_or(0xF1FF));
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##didfirst", &uds_window.did_first, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintHexId(uds_window.did_first, 0xF180, 0xFFFF));
    ImGui::SameLine();
    ImGui::TextUnformatted("..");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##didlast", &uds_window.did_last, ImGuiInputTextFlags_CharsHexadecimal);
    ImGui::SetItemTooltip("ReadDataByIdentifier for each DID of the range on the selected ECU");
    if (std::string hint = UdsHintHexId(uds_window.did_last, 0xF1FF, 0xFFFF); !hint.empty())
    {
        Hint(hint);
    }
    else if (UdsParseHexId(uds_window.did_first).value_or(0xF180) > UdsParseHexId(uds_window.did_last).value_or(0xF1FF))
    {
        Hint("The first DID is above the last: nothing is read.");
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(busy || uds_window.learner.ecus.empty());
    if (ImGui::Button("Read DTCs (all nodes)"))
    {
        ReadAllDtcs(app, uds_window);
    }
    ImGui::SetItemTooltip("19 02 FF to every node in the table below; uses the loaded DTC text file for names");
    ImGui::EndDisabled();

    ImGui::Separator();

    // The learned / found ECU table: name, services, select.
    if (ImGui::BeginTable("##ecus", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0.0f, em * 9.0f)))
    {
        ImGui::TableSetupColumn("Interface", ImGuiTableColumnFlags_WidthFixed, em * 6.0f);
        ImGui::TableSetupColumn("Request -> Response", ImGuiTableColumnFlags_WidthFixed, em * 11.0f);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, em * 12.0f);
        ImGui::TableSetupColumn("Services", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, em * 9.0f);
        ImGui::TableHeadersRow();
        // Borders on the Name field and the Services button: the frame and button colours are close
        // to the alternate row's, so on every other row they vanished.
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        for (std::size_t i = 0; i < uds_window.learner.ecus.size(); ++i)
        {
            UdsEcu& e = uds_window.learner.ecus[i];
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));
            // Every cell on the Name field's frame height, so the row's texts and widgets line up.
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted((e.iface < app.ifaces.size() ? app.ifaces[e.iface].info.name
                                                                : std::to_string(e.iface)).c_str());
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            if (ImGui::Selectable(std::format("{}{}", TargetText({.tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended}),
                                              e.guessed ? " ?" : "").c_str(),
                                  uds_window.ecu == static_cast<int>(i), ImGuiSelectableFlags_SpanAllColumns))
            {
                uds_window.ecu = static_cast<int>(i);
            }
            if (VimYankRightClick(uds_window.vim)) // the row's cells to the copy menu
            {
                const std::string target = TargetText({.tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended});
                const std::string iface = e.iface < app.ifaces.size() ? app.ifaces[e.iface].info.name : std::to_string(e.iface);
                uds_window.yank_items = {{.label = "Row", .text = std::format("{}\t{}\t{}\t{}", iface, target, e.name, e.services)},
                                {.label = "Interface", .text = iface},
                                {.label = "Request -> Response", .text = target},
                                {.label = "Name", .text = e.name},
                                {.label = "Services", .text = e.services}};
            }
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##name", &e.name);
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(e.services.c_str());
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(busy);
            if (ImGui::Button("Services"))
            {
                UdsTarget target{.iface = e.iface, .tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended};
                ApplyTransport(target, uds_window);
                ServiceScan(app, uds_window, target);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        ImGui::EndTable();
        VimYankMenu(uds_window.vim, uds_window.yank_items);
    }
}

void DrawTransportTab(UdsWindow& uds_window)
{
    const float em = ImGui::GetFontSize();
    ImGui::Checkbox("CAN FD", &uds_window.fd);
    ImGui::SameLine();
    ImGui::BeginDisabled(!uds_window.fd);
    ImGui::Checkbox("BRS", &uds_window.brs);
    ImGui::SameLine();
    ImGui::TextUnformatted("Max frame");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 6.0f);
    static constexpr const char* kLenItems[] = {"8", "12", "16", "20", "24", "32", "48", "64"};
    ImGui::Combo("##txlen", &uds_window.tx_len_idx, kLenItems, IM_ARRAYSIZE(kLenItems));
    ImGui::EndDisabled();

    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputText("Padding byte", &uds_window.padding, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintByte(uds_window.padding, 0xCC));

    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputTextWithHint("Tx address ext.", "off", &uds_window.tx_ae, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintByte(uds_window.tx_ae, 0, true));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputTextWithHint("Rx address ext.", "off", &uds_window.rx_ae, ImGuiInputTextFlags_CharsHexadecimal);
    ImGui::SetItemTooltip("Extended / mixed addressing: a leading address byte on every frame.\n"
                          "Leave empty for normal (11-bit) or normal fixed (29-bit) addressing.");
    Hint(UdsHintByte(uds_window.rx_ae, 0, true));

    ImGui::SeparatorText("Timing (ms)");
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("P2", &uds_window.p2);
    Hint(UdsHintMs(uds_window.p2, 1000, 50, true, "P2server_max"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("P2*", &uds_window.p2_star);
    Hint(UdsHintMs(uds_window.p2_star, 5000, 5000, true, "P2*server_max"));
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("N_Bs", &uds_window.n_bs);
    Hint(UdsHintMs(uds_window.n_bs, 1000, 1000, false, "N_Bs"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("N_Cr", &uds_window.n_cr);
    Hint(UdsHintMs(uds_window.n_cr, 1000, 1000, false, "N_Cr"));
}

} // namespace

bool SendUdsFrame(App& app, const BusMessage& message)
{
    return message.iface < app.ifaces.size() && IfaceSend(app.ifaces[message.iface], message);
}

void UdsWindowOnRx(UdsWindow& uds_window, std::span<const BusMessage> batch)
{
    for (const BusMessage& message : batch)
    {
        (void)UdsLearn(uds_window.learner, message);
    }
}

void UdsWindowShutdown(App& app, UdsWindow& uds_window)
{
    uds_window.cancel.store(true);
    UdsClientCancel(app.uds_client);
    uds_window.worker = {}; // request_stop + join
}

void DrawUdsWindow(App& app, UdsWindow& uds_window, const WorkspaceTab& tab)
{
    // Scan results and the log come from the worker.
    bool changed = false;
    bool busy = false;
    {
        const std::scoped_lock lock(uds_window.mutex);
        for (const UdsEcu& ecu : uds_window.found)
        {
            UdsLearnerAdd(uds_window.learner, ecu);
        }
        uds_window.found.clear();
        if (uds_window.log_total != uds_window.log_seen)
        {
            uds_window.log_seen = uds_window.log_total;
            if (uds_window.log_clears != uds_window.log_clears_seen)
            {
                uds_window.log_clears_seen = uds_window.log_clears;
                uds_window.log_view.clear();
            }
            // Only the new entries are copied: a sweep logs thousands of lines.
            uds_window.log_view.insert(uds_window.log_view.end(), uds_window.log.begin() + static_cast<std::ptrdiff_t>(uds_window.log_view.size()), uds_window.log.end());
            changed = true;
        }
        busy = uds_window.busy;
    }
    if (!uds_window.extended_chosen && !busy) // never switch width under a running request or sweep
    {
        uds_window.extended = IfaceRxExtended(app, uds_window.iface).value_or(false);
    }
    const std::optional<UdsTarget> target = CurrentTarget(uds_window);
    if (target)
    {
        const std::scoped_lock lock(uds_window.mutex);
        uds_window.target = *target; // tester present follows the selection
    }
    if (!uds_window.open)
    {
        return;
    }
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(em * 50.0f, em * 38.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(WorkspaceWindowName(tab, "UDS Diagnostics").c_str(), &uds_window.open))
    {
        ImGui::End();
        return;
    }

    // --- Target header (shared by every tab) ---
    const std::string preview = uds_window.ecu >= 0 && uds_window.ecu < static_cast<int>(uds_window.learner.ecus.size())
        ? EcuLabel(app, uds_window.learner.ecus[static_cast<std::size_t>(uds_window.ecu)]) : std::string("Manual");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("ECU");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 22.0f);
    if (ImGui::BeginCombo("##ecu", preview.c_str()))
    {
        if (ImGui::Selectable("Manual", uds_window.ecu < 0))
        {
            uds_window.ecu = -1;
        }
        for (std::size_t i = 0; i < uds_window.learner.ecus.size(); ++i)
        {
            const std::string label = EcuLabel(app, uds_window.learner.ecus[i]) + std::format("##{}", i);
            if (ImGui::Selectable(label.c_str(), uds_window.ecu == static_cast<int>(i)))
            {
                uds_window.ecu = static_cast<int>(i);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("ECUs learned from the traffic (request/response pairs) and found by Scan.\n"
                          "? marks a request id guessed as response id - 8.");
    if (uds_window.ecu < 0)
    {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 8.0f);
        DrawIfaceCombo("##iface", app, uds_window.iface, BusType::kCan);
        ImGui::SameLine();
        ImGui::TextUnformatted("Req");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputText("##tx", &uds_window.tx_text, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SameLine();
        ImGui::TextUnformatted("Resp");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputText("##rx", &uds_window.rx_text, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SameLine();
        uds_window.extended_chosen |= DrawIdWidth(app, uds_window.iface, uds_window.extended);
        if (target)
        {
            Hint(UdsHintIds(target->tx_id, target->rx_id, target->extended));
        }
    }
    const bool ok = target.has_value();
    if (!ok)
    {
        ImGui::TextDisabled("Request and response ids must be hex (11-bit up to 7FF unless 29-bit)");
    }

    // The tabs live in a scrolling child so the log below always keeps at least a third of the
    // window (never less than ~9 lines): a tall Services tab must not push the log out of sight.
    const float avail = ImGui::GetContentRegionAvail().y;
    const float log_h = std::max(em * 9.0f, avail * 0.35f);
    const float tabs_h = std::max(em * 6.0f, avail - log_h - ImGui::GetFrameHeightWithSpacing() * 2.0f);
    if (ImGui::BeginChild("##uds_tabs_area", ImVec2(0.0f, tabs_h), ImGuiChildFlags_None, ImGuiWindowFlags_None))
    {
        if (ImGui::BeginTabBar("##uds_tabs"))
        {
            DrawServiceTabs(app, uds_window, ok);
            if (ImGui::BeginTabItem("Scan"))
            {
                DrawScanTab(app, uds_window, busy);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Transport"))
            {
                DrawTransportTab(uds_window);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (ImGui::Button("Clear log"))
    {
        const std::scoped_lock lock(uds_window.mutex);
        uds_window.log.clear();
        ++uds_window.log_total;
        ++uds_window.log_clears;
    }
    if (busy)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("waiting for the ECU...");
    }

    ImGui::SameLine();
    if (ImGui::Button("Copy log"))
    {
        std::string all;
        for (const std::string& entry : uds_window.log_view)
        {
            all += entry;
            all += '\n';
        }
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SetItemTooltip("The whole log to the clipboard. Text inside one entry can also be selected and copied with Ctrl+C.");

    // One striped row per entry, each a read-only text box so text can be selected and copied.
    // Rows outside the view are skipped by their cached heights: a sweep logs thousands of entries.
    ImGui::PushFont(app.fonts.mono, 0.0f);
    if (ImGui::BeginChild("##log", ImVec2(-FLT_MIN, -FLT_MIN), ImGuiChildFlags_Borders))
    {
        const ImGuiStyle& style = ImGui::GetStyle();
        ImGui::PushStyleColor(ImGuiCol_FrameBg, 0); // the stripe is the background
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(style.ItemSpacing.x, 0.0f)); // rows stack by their heights
        const float width = ImGui::GetContentRegionAvail().x;
        const float wrap = width - style.FramePadding.x * 2.0f;
        if (wrap != uds_window.log_wrap)
        {
            uds_window.log_heights.clear();
            uds_window.log_wrap = wrap;
        }
        uds_window.log_heights.resize(std::min(uds_window.log_heights.size(), uds_window.log_view.size()));
        for (std::size_t i = uds_window.log_heights.size(); i < uds_window.log_view.size(); ++i)
        {
            uds_window.log_heights.push_back(ImGui::CalcTextSize(uds_window.log_view[i].c_str(), nullptr, false, wrap).y + style.FramePadding.y * 2.0f);
        }
        const float top = ImGui::GetScrollY();
        const float bottom = top + ImGui::GetWindowHeight();
        const ImU32 stripe[2] = {ImGui::GetColorU32(ImGuiCol_TableRowBg), ImGui::GetColorU32(ImGuiCol_TableRowBgAlt)};
        float y = 0.0f;
        float skipped = 0.0f;
        for (std::size_t i = 0; i < uds_window.log_view.size(); ++i)
        {
            const float row_height = uds_window.log_heights[i];
            if (y + row_height < top || y > bottom)
            {
                skipped += row_height;
            }
            else
            {
                if (skipped > 0.0f)
                {
                    ImGui::Dummy(ImVec2(0.0f, skipped));
                    skipped = 0.0f;
                }
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + row_height), stripe[i & 1]);
                ImGui::PushID(static_cast<int>(i));
                ImGui::InputTextMultiline("##e", &uds_window.log_view[i], ImVec2(-FLT_MIN, row_height), ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap);
                ImGui::PopID();
            }
            y += row_height;
        }
        if (skipped > 0.0f)
        {
            ImGui::Dummy(ImVec2(0.0f, skipped));
        }
        if (changed && uds_window.log_follow)
        {
            ImGui::SetScrollHereY(1.0f);
        }
        uds_window.log_follow = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopFont();
    ImGui::End();
}
