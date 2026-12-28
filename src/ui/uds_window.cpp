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

std::string AsciiOf(std::span<const uint8_t> b);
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
void ApplyTransport(UdsTarget& t, const UdsWindow& w)
{
    t.fd = w.fd;
    t.brs = w.brs;
    t.tx_len = static_cast<uint8_t>(kFdLengths[std::clamp(w.tx_len_idx, 0, 7)]);
    t.padding = UdsParseU8Hex(w.padding).value_or(0xCC);
    t.tx_ae = w.tx_ae.empty() ? std::nullopt : UdsParseU8Hex(w.tx_ae);
    t.rx_ae = w.rx_ae.empty() ? std::nullopt : UdsParseU8Hex(w.rx_ae);
}

UdsTiming TimingOf(const UdsWindow& w)
{
    return {.p2 = std::chrono::milliseconds(UdsParseInt(w.p2, 1000)),
            .p2_star = std::chrono::milliseconds(UdsParseInt(w.p2_star, 5000)),
            .n_bs = std::chrono::milliseconds(UdsParseInt(w.n_bs, 1000)),
            .n_cr = std::chrono::milliseconds(UdsParseInt(w.n_cr, 1000))};
}

void LogLine(App& app, UdsWindow& w, const std::string& line)
{
    {
        const std::scoped_lock lock(w.mutex);
        if (w.log.empty())
        {
            w.log_start = std::chrono::steady_clock::now();
        }
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - w.log_start).count();
        w.log.push_back(std::format("{:9.3f}  {}", t, line));
        ++w.log_total;
    }
    if (app.tasks.wake != nullptr)
    {
        app.tasks.wake();
    }
}

std::string TargetText(const UdsTarget& t)
{
    return std::format("{:0{}X} -> {:0{}X}", t.tx_id, t.extended ? 8 : 3, t.rx_id, t.extended ? 8 : 3);
}

void WorkerLoop(std::stop_token stop, App& app, UdsWindow& w)
{
    auto next_tp = std::chrono::steady_clock::now();
    while (!stop.stop_requested())
    {
        std::function<void()> job;
        UdsTarget tp_target;
        bool tp = false;
        {
            std::unique_lock lock(w.mutex);
            w.cv.wait_until(lock, stop, next_tp, [&] { return !w.jobs.empty(); });
            if (stop.stop_requested())
            {
                return;
            }
            if (!w.jobs.empty())
            {
                job = std::move(w.jobs.front());
                w.jobs.pop_front();
                w.busy = true;
            }
            tp = w.tester_present;
            tp_target = w.target;
        }
        if (job)
        {
            job();
            const std::scoped_lock lock(w.mutex);
            w.busy = !w.jobs.empty();
        }
        if (std::chrono::steady_clock::now() >= next_tp)
        {
            next_tp = std::chrono::steady_clock::now() + kTesterPresentPeriod;
            if (tp)
            {
                const std::array<uint8_t, 2> req = {0x3E, 0x80}; // no answer wanted
                (void)UdsRequest(app.uds_client, [&app](const BusMessage& m) { return SendUdsFrame(app, m); }, tp_target, req);
            }
        }
    }
}

void EnsureWorker(App& app, UdsWindow& w)
{
    if (!w.worker.joinable())
    {
        w.worker = std::jthread([&app, &w](std::stop_token stop) { WorkerLoop(stop, app, w); });
    }
}

void Post(App& app, UdsWindow& w, std::function<void()> job)
{
    EnsureWorker(app, w);
    {
        const std::scoped_lock lock(w.mutex);
        w.jobs.push_back(std::move(job));
        w.busy = true;
    }
    w.cv.notify_all();
}

// The selected ECU, or the manual ids when they parse; transport is folded in either way.
std::optional<UdsTarget> CurrentTarget(const UdsWindow& w)
{
    UdsTarget t;
    if (w.ecu >= 0 && w.ecu < static_cast<int>(w.learner.ecus.size()))
    {
        const UdsEcu& e = w.learner.ecus[static_cast<std::size_t>(w.ecu)];
        t = {.iface = e.iface, .tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended};
    }
    else
    {
        const auto tx = UdsParseHexId(w.tx_text);
        const auto rx = UdsParseHexId(w.rx_text);
        if (!tx || !rx || (!w.extended && (*tx > kCanIdMaskStandard || *rx > kCanIdMaskStandard)))
        {
            return std::nullopt;
        }
        t = {.iface = w.iface, .tx_id = *tx, .rx_id = *rx, .extended = w.extended};
    }
    ApplyTransport(t, w);
    return t;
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

void SendRequest(App& app, UdsWindow& w, std::vector<uint8_t> req)
{
    const std::optional<UdsTarget> t = CurrentTarget(w);
    if (!t || req.empty())
    {
        return;
    }
    const UdsTiming timing = TimingOf(w);
    auto dtc_names = w.dtc_names; // snapshot: the worker must not read the map the main thread edits
    auto defs = w.dtc_defs;
    std::string did = DidNote(w.did_names, req);
    Post(app, w, [&app, &w, t = *t, req = std::move(req), timing, dtc_names = std::move(dtc_names), defs = std::move(defs), did = std::move(did)]
    {
        LogLine(app, w, std::format("{}  >> {}  {}{}", TargetText(t), FormatHexBytes(req), UdsDescribeRequest(req), did));
        const UdsResult r = UdsRequest(app.uds_client, [&app](const BusMessage& m) { return SendUdsFrame(app, m); }, t, req, timing);
        if (!r.error.empty())
        {
            LogLine(app, w, "   " + r.error);
            return;
        }
        if (r.suppressed)
        {
            LogLine(app, w, "   sent (no response requested)");
            return;
        }
        std::string text;
        // A DTC list with a loaded DTC text file shows the code and its description.
        if (!dtc_names.empty() && r.response.size() >= 2 && r.response[0] == 0x59
            && (r.response[1] == 0x02 || r.response[1] == 0x0A))
        {
            text = DtcListNamed(r.response, dtc_names);
        }
        else if (!defs.Empty() && r.response.size() >= 6 && r.response[0] == 0x59 && (r.response[1] == 0x04 || r.response[1] == 0x06))
        {
            text = UdsDtcRecordText(r.response, defs);
        }
        else
        {
            text = UdsDescribe(req, r.response) + did;
        }
        for (std::size_t at = text.find('\n'); at != std::string::npos; at = text.find('\n', at + 1))
        {
            text.insert(at + 1, 13, ' '); // DTC lists: every line under the first
        }
        LogLine(app, w, std::format("   << {}\n             {}", FormatHexBytes(r.response), text));
    });
}

std::string EcuLabel(const App& app, const UdsEcu& e)
{
    const std::string iface = e.iface < app.ifaces.size() ? app.ifaces[e.iface].info.name : std::to_string(e.iface);
    return std::format("{}: {}{}{}", iface, TargetText({.tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended}),
                       e.guessed ? " ?" : "", e.name.empty() ? "" : "  " + e.name);
}

// Functional TesterPresent on 11 and 29 bit, then each answer's name (DID F197, else VIN F190).
void Scan(App& app, UdsWindow& w, uint16_t iface)
{
    const UdsTiming timing = TimingOf(w);
    UdsTarget transport;
    ApplyTransport(transport, w);
    const uint8_t tester = UdsParseU8Hex(w.tester).value_or(0xF2);
    Post(app, w, [&app, &w, iface, transport, tester]
    {
        const auto send = [&app](const BusMessage& m) { return SendUdsFrame(app, m); };
        LogLine(app, w, std::format("scan: 7DF and 18DB33{:02X} >> 3E 00", tester));
        std::vector<UdsEcu> found = UdsScan(app.uds_client, send, iface, kScanWindow, transport, tester);
        const UdsTiming quick{.p2 = std::chrono::milliseconds(300), .p2_star = std::chrono::milliseconds(2000)};
        for (UdsEcu& e : found)
        {
            UdsTarget t{.iface = e.iface, .tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended};
            ApplyTransport(t, w);
            for (const uint16_t did : {0xF197, 0xF190})
            {
                const std::array<uint8_t, 3> req = {0x22, static_cast<uint8_t>(did >> 8), static_cast<uint8_t>(did)};
                const UdsResult r = UdsRequest(app.uds_client, send, t, req, quick);
                if (r.response.size() > 3 && r.response[0] == 0x62)
                {
                    for (auto it = r.response.begin() + 3; it != r.response.end(); ++it)
                    {
                        if (*it >= 0x20 && *it < 0x7F)
                        {
                            e.name += static_cast<char>(*it);
                        }
                    }
                    break;
                }
            }
            LogLine(app, w, std::format("   found {}{}{}", TargetText(t), e.guessed ? " (request id guessed)" : "",
                                         e.name.empty() ? "" : "  " + e.name));
            const std::scoped_lock lock(w.mutex);
            w.found.push_back(e);
        }
        if (found.empty())
        {
            LogLine(app, w, "   no ECU answered");
        }
    });
}

void RunSweep(App& app, UdsWindow& w, UdsSweep sweep)
{
    w.cancel.store(false);
    Post(app, w, [&app, &w, sweep = std::move(sweep)]
    {
        const auto send = [&app](const BusMessage& m) { return SendUdsFrame(app, m); };
        LogLine(app, w, sweep.transport.extended
                             ? std::format("sweep 29-bit: 18DA<node>{:02X} >> 3E 00 ({} candidates)",
                                           sweep.tester, sweep.candidates.empty() ? 256 : sweep.candidates.size())
                             : std::format("sweep 11-bit: {:03X}..{:03X} >> 3E 00", sweep.first, sweep.last));
        const auto on_found = [&app, &w](const UdsEcu& e)
        {
            LogLine(app, w, std::format("   found {}{}",
                                         TargetText({.tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended}),
                                         e.guessed ? " (request id guessed)" : ""));
            const std::scoped_lock lock(w.mutex);
            w.found.push_back(e);
        };
        const auto found = RunUdsSweep(app.uds_client, send, sweep, on_found, &w.cancel);
        LogLine(app, w, w.cancel.load() ? "   stopped" : std::format("   done, {} ECU(s)", found.size()));
    });
}

void ServiceScan(App& app, UdsWindow& w, UdsTarget t)
{
    w.cancel.store(false);
    const UdsTiming timing = TimingOf(w);
    Post(app, w, [&app, &w, t, timing]
    {
        const auto send = [&app](const BusMessage& m) { return SendUdsFrame(app, m); };
        LogLine(app, w, std::format("{}  services >>", TargetText(t)));
        const auto probes = UdsServiceScan(app.uds_client, send, t, timing, &w.cancel);
        std::string list;
        for (const UdsServiceProbe& p : probes)
        {
            if (p.Supported())
            {
                list += (list.empty() ? "" : " ") + UdsServiceName(p.sid);
            }
        }
        LogLine(app, w, "   " + (list.empty() ? "none" : list));
        const std::scoped_lock lock(w.mutex);
        for (UdsEcu& e : w.learner.ecus)
        {
            if (e.iface == t.iface && e.extended == t.extended && e.rx_id == t.rx_id)
            {
                e.services = list;
            }
        }
    });
}

// target_info: the answers also go to w.target_info (the DID tab's Read target info).
void DidScan(App& app, UdsWindow& w, UdsTarget t, uint16_t first, uint16_t last, bool target_info = false)
{
    w.cancel.store(false);
    if (target_info)
    {
        const std::scoped_lock lock(w.mutex);
        w.target_info.clear();
    }
    const UdsTiming timing = TimingOf(w);
    Post(app, w, [&app, &w, t, first, last, timing, target_info]
    {
        const auto send = [&app](const BusMessage& m) { return SendUdsFrame(app, m); };
        LogLine(app, w, std::format("{}  DIDs {:04X}..{:04X} >>", TargetText(t), first, last));
        const auto on_found = [&app, &w, target_info](const UdsDidValue& v)
        {
            const std::string_view nm = UdsDidName(v.did);
            LogLine(app, w, std::format("   {:04X}{} = {}  \"{}\"", v.did, nm.empty() ? "" : std::format(" {}", nm),
                                         FormatHexBytes(v.data), AsciiOf(v.data)));
            if (target_info)
            {
                const std::scoped_lock lock(w.mutex);
                w.target_info.push_back(v);
            }
        };
        const auto dids = UdsDidScan(app.uds_client, send, t, first, last, timing, on_found, &w.cancel);
        LogLine(app, w, w.cancel.load() ? "   stopped" : std::format("   done, {} DID(s)", dids.size()));
    });
}

// A DID value as text ('.' for the odd binary byte) when at least half of it is printable
// characters, hex otherwise (also when it is only padding: blanks, 00, FF).
std::string DidValueText(std::span<const uint8_t> data)
{
    const auto text = std::ranges::count_if(data, [](uint8_t c) { return c > 0x20 && c < 0x7F; });
    if (text == 0 || text * 2 < static_cast<std::ptrdiff_t>(data.size()))
    {
        return FormatHexBytes(data);
    }
    return std::string(Trim(AsciiOf(data)));
}

// Right half of the DID tab: Read, then DID / name / value of every identification DID answered.
void DrawTargetInfo(App& app, UdsWindow& w)
{
    const std::optional<UdsTarget> t = CurrentTarget(w);
    std::vector<UdsDidValue> info;
    bool busy = false;
    {
        const std::scoped_lock lock(w.mutex);
        info = w.target_info;
        busy = w.busy;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Target");
    ImGui::SameLine();
    ImGui::BeginDisabled(busy || !t);
    if (ImGui::Button("Read target info"))
    {
        DidScan(app, w, *t, 0xF180, 0xF19F, true); // the ISO 14229 identification DIDs
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("22 F180..F19F: part numbers, versions, serial number, VIN, ...");
    if (info.empty())
    {
        return;
    }
    const auto did_name = [&w](uint16_t did)
    {
        const auto it = w.did_names.find(did);
        return it != w.did_names.end() ? it->second : std::string(UdsDidName(did));
    };
    ImGui::SameLine();
    if (ImGui::Button("Copy all"))
    {
        std::string all;
        for (const UdsDidValue& v : info)
        {
            std::format_to(std::back_inserter(all), "{:04X}\t{}\t{}\n", v.did, did_name(v.did), DidValueText(v.data));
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
        for (const UdsDidValue& v : info)
        {
            const std::string value = DidValueText(v.data);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            // The whole row is one selectable: a click copies the value.
            if (ImGui::Selectable(std::format("{:04X}", v.did).c_str(), false, ImGuiSelectableFlags_SpanAllColumns))
            {
                ImGui::SetClipboardText(value.c_str());
            }
            ImGui::SetItemTooltip("Click: copy the value\n%s", FormatHexBytes(v.data).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(did_name(v.did).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
        }
        ImGui::EndTable();
    }
}

std::string DtcListNamed(std::span<const uint8_t> resp, const std::map<uint32_t, std::string>& names);

// Reads DTCs (19 02 FF) from every learned ECU in one sweep, logging each node's codes.
void ReadAllDtcs(App& app, UdsWindow& w)
{
    w.cancel.store(false);
    std::vector<UdsEcu> ecus;
    {
        const std::scoped_lock lock(w.mutex);
        ecus = w.learner.ecus;
    }
    auto names = w.dtc_names;
    UdsTarget transport;
    ApplyTransport(transport, w);
    const UdsTiming timing = TimingOf(w);
    Post(app, w, [&app, &w, ecus = std::move(ecus), names = std::move(names), transport, timing]
    {
        const auto send = [&app](const BusMessage& m) { return SendUdsFrame(app, m); };
        LogLine(app, w, std::format("read DTCs from {} node(s) >>", ecus.size()));
        const std::array<uint8_t, 3> req = {0x19, 0x02, 0xFF};
        for (const UdsEcu& e : ecus)
        {
            if (w.cancel.load())
            {
                break;
            }
            UdsTarget t = transport;
            t.iface = e.iface;
            t.tx_id = e.tx_id;
            t.rx_id = e.rx_id;
            t.extended = e.extended;
            const UdsResult r = UdsRequest(app.uds_client, send, t, req, timing);
            const std::string who = std::format("{}{}", TargetText(t), e.name.empty() ? "" : "  " + e.name);
            if (!r.error.empty())
            {
                LogLine(app, w, std::format("   {}: {}", who, r.error));
            }
            else if (r.response.size() >= 3 && r.response[0] == 0x59)
            {
                std::string text = names.empty() ? UdsDescribe(req, r.response) : DtcListNamed(r.response, names);
                for (std::size_t at = text.find('\n'); at != std::string::npos; at = text.find('\n', at + 1))
                {
                    text.insert(at + 1, 6, ' ');
                }
                LogLine(app, w, std::format("   {}: {}", who, text));
            }
        }
        LogLine(app, w, w.cancel.load() ? "   stopped" : "   done");
    });
}

// Printable form of raw bytes: non-printable bytes become '.', so a DID value never dumps control
// characters into the log.
std::string AsciiOf(std::span<const uint8_t> b)
{
    std::string s;
    for (const uint8_t c : b)
    {
        s += (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '.';
    }
    return s;
}

// Loads a DTC text file: one "code text" per line, code a hex trouble code (F00016, 0xF00016),
// the rest free text; '#' lines and blanks are skipped. Returns how many codes were read, -1 on
// a file that could not be opened.
int LoadDtcFile(std::map<uint32_t, std::string>& out, const std::string& path, UdsDtcDefs* defs = nullptr)
{
    std::ifstream in(path);
    if (!in)
    {
        return -1;
    }
    std::ostringstream text;
    text << in.rdbuf();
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
    std::string s;
    int n = 0;
    for (std::size_t i = 3; i + 4 <= resp.size(); i += 4, ++n)
    {
        const uint32_t code = (static_cast<uint32_t>(resp[i]) << 16) | (static_cast<uint32_t>(resp[i + 1]) << 8) | resp[i + 2];
        const auto it = names.find(code);
        s += std::format("\n  {:06X} status 0x{:02X}{}", code, resp[i + 3],
                         it != names.end() ? "  " + it->second : "");
    }
    return std::format("{} DTC{}{}", n, n == 1 ? "" : "s", s);
}

// Hex text of n bytes as a big-endian number (DID, routine id).
std::optional<std::vector<uint8_t>> HexField(const std::string& text, std::size_t n)
{
    auto b = ParseHexBytes(text);
    if (!b || b->size() != n)
    {
        return std::nullopt;
    }
    return b;
}

std::vector<uint8_t> Concat(std::initializer_list<uint8_t> head, std::span<const uint8_t> a, std::span<const uint8_t> b = {})
{
    std::vector<uint8_t> out(head);
    out.insert(out.end(), a.begin(), a.end());
    out.insert(out.end(), b.begin(), b.end());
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
void DrawServiceTabs(App& app, UdsWindow& w, bool ok)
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
        ImGui::Combo("##dtcreport", &w.dtc_report,
                     "count (01)\0by status (02)\0supported (0A)\0snapshot (04)\0extended (06)\0");
        ImGui::SameLine();
        ImGui::TextUnformatted("Status mask");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 3.0f);
        ImGui::InputText("##dtcmask", &w.dtc_mask, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SetItemTooltip("status mask for 01/02/0A");
        if (w.dtc_report <= 2)
        {
            Hint(UdsHintDtcMask(w.dtc_mask));
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("DTC");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputTextWithHint("##dtccode", "DTC", &w.dtc_code, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SetItemTooltip("3-byte DTC for 04/06");

        const ImVec2 big(em * 9.0f, ImGui::GetFrameHeight() * 1.4f);
        if (ImGui::Button("Read DTCs", big))
        {
            static constexpr std::array<uint8_t, 5> kSub = {0x01, 0x02, 0x0A, 0x04, 0x06};
            const uint8_t s = kSub[static_cast<std::size_t>(std::clamp(w.dtc_report, 0, 4))];
            if (s == 0x04 || s == 0x06) // need a DTC + (04) record number / (06) record 0xFF
            {
                const auto code = HexField(w.dtc_code, 3);
                if (code)
                {
                    SendRequest(app, w, Concat({0x19, s}, *code, std::array<uint8_t, 1>{0xFF}));
                }
            }
            else
            {
                const uint8_t mask = UdsParseU8Hex(w.dtc_mask).value_or(0xFF);
                SendRequest(app, w, {0x19, s, mask});
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Clear DTCs", big))
        {
            SendRequest(app, w, {0x14, 0xFF, 0xFF, 0xFF});
        }
        ImGui::SetItemTooltip("14 FF FF FF: all groups");

        // DTC text file: codes read by "Read DTCs" get their description from it.
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("DTC text");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 20.0f);
        ImGui::InputTextWithHint("##dtcfile", "path to a 'code text' file", &w.dtc_file);
        ImGui::SameLine();
        if (ImGui::Button("Load##dtc"))
        {
            const int n = LoadDtcFile(w.dtc_names, w.dtc_file, &w.dtc_defs);
            LogLine(app, w, n < 0 ? std::format("DTC file: cannot open {}", w.dtc_file)
                                   : std::format("DTC file: loaded {} code(s), {} extended data record layout(s), {} snapshot DID(s) from {}",
                                                 n, w.dtc_defs.ext.size(), w.dtc_defs.snap.size(), w.dtc_file));
        }
        ImGui::SetItemTooltip("One \"<hex code> <text>\" per line, e.g. \"F00016 Oil pressure low\".\n"
                              "# lines are comments. Read DTCs then shows each code's text.\n"
                              "\"ext <record> <name>:<type> ...\" lines (types u8 u16 u24 u32 time, optional *scale +offset)\n"
                              "describe the extended data records (19 06), e.g. \"ext 02 first:time last:time\";\n"
                              "\"snap <DID> <name>:<type>\" lines the DIDs of the snapshot records (19 04).");
        if (!w.dtc_names.empty() || !w.dtc_defs.Empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%zu codes, %zu ext, %zu snap", w.dtc_names.size(), w.dtc_defs.ext.size(), w.dtc_defs.snap.size());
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
                SendRequest(app, w, {0x10, static_cast<uint8_t>(sub)});
            }
            ImGui::SameLine();
        }
        {
            const std::scoped_lock lock(w.mutex);
            ImGui::Checkbox("Tester present", &w.tester_present);
        }
        ImGui::SetItemTooltip("3E 80 every 2 s to the selected ECU, keeps a non-default session open");
        ImGui::SameLine();
        if (ImGui::Button("Tester Present"))
        {
            SendRequest(app, w, {0x3E, 0x00});
        }
        ImGui::SetItemTooltip("one 3E 00 now");

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Reset");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::Combo("##reset", &w.reset_kind, "hard\0keyOffOn\0soft\0");
        ImGui::SameLine();
        if (ImGui::Button("ECU Reset"))
        {
            SendRequest(app, w, {0x11, static_cast<uint8_t>(w.reset_kind + 1)});
        }
        EndSection();
    }
    if (w.tester_present)
    {
        EnsureWorker(app, w); // it sends them, also while the section is folded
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
        ImGui::InputText("##did", &w.did, ImGuiInputTextFlags_CharsHexadecimal);
        if (!w.did_names.empty())
        {
            // The DIDs of the loaded DID text file: picking one fills the field.
            ImGui::SameLine(0.0f, 0.0f);
            if (ImGui::BeginCombo("##didpick", nullptr, ImGuiComboFlags_NoPreview | ImGuiComboFlags_HeightLarge))
            {
                for (const auto& [d, name] : w.did_names)
                {
                    const std::string hex = std::format("{:04X}", d);
                    if (ImGui::Selectable(std::format("{}  {}", hex, name).c_str(), hex == w.did))
                    {
                        w.did = hex;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("DIDs from the DID text file");
        }
        const auto did = HexField(w.did, 2);
        const uint16_t did_value = did ? static_cast<uint16_t>((*did)[0] << 8 | (*did)[1]) : 0;
        if (did)
        {
            Hint(UdsHintDid(did_value, false));
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!did);
        if (ImGui::Button("Read"))
        {
            SendRequest(app, w, Concat({0x22}, *did));
        }
        if (did)
        {
            // The DID's name: the per-product file first, then the ISO 14229 standard DIDs.
            const uint16_t d = static_cast<uint16_t>((*did)[0] << 8 | (*did)[1]);
            const auto it = w.did_names.find(d);
            const std::string_view name = it != w.did_names.end() ? std::string_view(it->second) : UdsDidName(d);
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
        ImGui::InputTextWithHint("##did_data", "data (hex)", &w.did_data);
        const auto did_data = ParseHexBytes(w.did_data);
        ImGui::SameLine();
        ImGui::BeginDisabled(!did_data || did_data->empty());
        if (ImGui::Button("Write"))
        {
            SendRequest(app, w, Concat({0x2E}, *did, *did_data));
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
        ImGui::InputTextWithHint("##didfile", "path to a 'DID name' file", &w.did_file);
        const auto load_did_file = [&]
        {
            const int n = LoadDtcFile(w.did_names, w.did_file);
            LogLine(app, w, n < 0 ? std::format("DID file: cannot open {}", w.did_file)
                                   : std::format("DID file: loaded {} DID(s) from {}", n, w.did_file));
        };
        ImGui::SameLine();
        if (ImGui::Button("Browse...##did"))
        {
            FileDialogOpen(w.did_dialog, FileDialogMode::kOpen, "DID Text File", w.did_file,
                             {{"Text (*.txt)", "*.txt"}, {"All Files", "*"}});
        }
        for (const std::string& picked : FileDialogDraw(w.did_dialog))
        {
            w.did_file = picked;
            load_did_file();
        }
        ImGui::SameLine();
        if (ImGui::Button("Load##did"))
        {
            load_did_file();
        }
        ImGui::SetItemTooltip("One \"<hex DID> <name>\" per line, e.g. \"F190 VIN\", # lines are comments.\n"
                              "scripts/kraken_mcp.py write_did_file writes one per product.");
        if (!w.did_names.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%zu DIDs", w.did_names.size());
        }
        if (split)
        {
            ImGui::TableNextColumn();
            DrawTargetInfo(app, w);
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
        ImGui::InputText("##rid", &w.routine, ImGuiInputTextFlags_CharsHexadecimal);
        const auto rid = HexField(w.routine, 2);
        if (rid)
        {
            Hint(UdsHintRid(static_cast<uint16_t>((*rid)[0] << 8 | (*rid)[1])));
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::InputTextWithHint("##rid_data", "options (hex)", &w.routine_data);
        const auto rid_data = ParseHexBytes(w.routine_data);
        ImGui::BeginDisabled(!rid || !rid_data);
        for (const auto& [label, sub] : {std::pair{"Start", 0x01}, {"Stop", 0x02}, {"Results", 0x03}})
        {
            ImGui::SameLine();
            if (ImGui::Button(label))
            {
                SendRequest(app, w, Concat({0x31, static_cast<uint8_t>(sub)}, *rid, *rid_data));
            }
        }
        ImGui::EndDisabled();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("I/O");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 4.0f);
        ImGui::InputText("##io_did", &w.io_did, ImGuiInputTextFlags_CharsHexadecimal);
        const auto io_did = HexField(w.io_did, 2);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::InputTextWithHint("##io_data", "control+state (hex)", &w.io_data);
        const auto io_data = ParseHexBytes(w.io_data);
        ImGui::SameLine();
        ImGui::BeginDisabled(!io_did);
        if (ImGui::Button("returnControl"))
        {
            SendRequest(app, w, Concat({0x2F}, *io_did, std::array<uint8_t, 1>{0x00}));
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!io_data || io_data->empty());
        if (ImGui::Button("shortTermAdjust"))
        {
            SendRequest(app, w, Concat({0x2F}, *io_did, Concat({0x03}, *io_data)));
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Memory");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 8.0f);
        ImGui::InputTextWithHint("##mem_addr", "addr", &w.mem_addr, ImGuiInputTextFlags_CharsHexadecimal);
        const auto maddr = ParseHexBytes(w.mem_addr);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputTextWithHint("##mem_size", "size", &w.mem_size, ImGuiInputTextFlags_CharsHexadecimal);
        const auto msize = ParseHexBytes(w.mem_size);
        ImGui::SameLine();
        ImGui::BeginDisabled(!maddr || !msize || maddr->empty() || msize->empty() || maddr->size() > 15 || msize->size() > 15);
        if (ImGui::Button("Read mem"))
        {
            // 23 <ALFID> <addr..> <size..>: ALFID high nibble = size bytes, low nibble = addr bytes.
            const uint8_t alfid = static_cast<uint8_t>((msize->size() << 4) | maddr->size());
            SendRequest(app, w, Concat({0x23, alfid}, *maddr, *msize));
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 10.0f);
        ImGui::InputTextWithHint("##mem_data", "data (hex)", &w.mem_data);
        const auto mdata = ParseHexBytes(w.mem_data);
        ImGui::SameLine();
        ImGui::BeginDisabled(!mdata || mdata->empty());
        if (ImGui::Button("Write mem"))
        {
            const uint8_t alfid = static_cast<uint8_t>((msize->size() << 4) | maddr->size());
            SendRequest(app, w, Concat({0x3D, alfid}, *maddr, Concat({}, *msize, *mdata)));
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
        ImGui::InputText("##sec_level", &w.sec_level, ImGuiInputTextFlags_CharsHexadecimal);
        const auto level = UdsParseU8Hex(w.sec_level);
        Hint(UdsHintSecurityLevel(w.sec_level));
        ImGui::SameLine();
        ImGui::BeginDisabled(!level);
        if (ImGui::Button("Request seed"))
        {
            SendRequest(app, w, {0x27, static_cast<uint8_t>(*level | 1)}); // odd sub-function requests the seed
        }
        ImGui::EndDisabled();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Key");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 12.0f);
        ImGui::InputTextWithHint("##sec_key", "key (hex)", &w.sec_key);
        const auto key = ParseHexBytes(w.sec_key);
        ImGui::SameLine();
        ImGui::BeginDisabled(!level || !key || key->empty());
        if (ImGui::Button("Send key"))
        {
            SendRequest(app, w, Concat({0x27, static_cast<uint8_t>((*level | 1) + 1)}, *key));
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("No key algorithm is built in: compute the key from the seed yourself\n"
                              "(or in a Python script) and paste it here. Last seed is shown in the log.");
        EndSection();
    }

    if (BeginSection("Raw", ok))
    {
        const auto raw = ParseHexBytes(w.raw);
        ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Send").x - style.FramePadding.x * 2.0f - style.ItemSpacing.x * 1.5f);
        const bool enter = ImGui::InputTextWithHint("##raw", "request bytes (hex), Enter sends", &w.raw, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        ImGui::BeginDisabled(!raw || raw->empty());
        if ((ImGui::Button("Send") || enter) && raw && !raw->empty())
        {
            SendRequest(app, w, *raw);
        }
        ImGui::EndDisabled();
        // What the typed bytes mean, so a hand-written request can be checked before it goes out.
        const std::string meaning = !w.raw.empty() && !raw ? std::string("not hex bytes")
            : raw && !raw->empty() ? UdsDescribeRequest(*raw) + DidNote(w.did_names, *raw) : std::string();
        if (!meaning.empty())
        {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", meaning.c_str());
            ImGui::PopTextWrapPos();
        }
        if (raw)
        {
            if (const std::string h = UdsHintRaw(*raw); !h.empty())
            {
                Hint(h);
                ImGui::SameLine();
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kWarn)), "%s", h.c_str());
            }
        }
        EndSection();
    }

    ImGui::PopStyleVar();
}

void DrawScanTab(App& app, UdsWindow& w, bool busy)
{
    const float em = ImGui::GetFontSize();
    const uint16_t iface = w.ecu >= 0 && w.ecu < static_cast<int>(w.learner.ecus.size())
        ? w.learner.ecus[static_cast<std::size_t>(w.ecu)].iface : w.iface;

    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Functional"))
    {
        Scan(app, w, iface);
    }
    ImGui::SetItemTooltip("TesterPresent to 0x7DF and 0x18DB33<tester>; every ECU that answers is added and named");
    ImGui::SameLine();
    ImGui::TextUnformatted("tester");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputText("##tester", &w.tester, ImGuiInputTextFlags_CharsHexadecimal);
    ImGui::SetItemTooltip("29-bit tester address of Functional and Sweep 29-bit (0x18DA<node><tester>)");
    Hint(UdsHintByte(w.tester, 0xF2));
    ImGui::SameLine();
    if (ImGui::Button("Sweep 11-bit"))
    {
        UdsSweep s;
        s.transport = {.iface = iface};
        ApplyTransport(s.transport, w);
        s.first = UdsParseHexId(w.sweep_first).value_or(0x700);
        s.last = UdsParseHexId(w.sweep_last).value_or(0x7FF);
        s.wait = std::chrono::milliseconds(UdsParseInt(w.sweep_wait, 40));
        RunSweep(app, w, std::move(s));
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##swfirst", &w.sweep_first, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintHexId(w.sweep_first, 0x700, kCanIdMaskStandard));
    ImGui::SameLine();
    ImGui::TextUnformatted("..");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##swlast", &w.sweep_last, ImGuiInputTextFlags_CharsHexadecimal);
    if (std::string h = UdsHintHexId(w.sweep_last, 0x7FF, kCanIdMaskStandard); !h.empty())
    {
        Hint(h);
    }
    else if (UdsParseHexId(w.sweep_first).value_or(0x700) > UdsParseHexId(w.sweep_last).value_or(0x7FF))
    {
        Hint("The first id is above the last: nothing is swept.");
    }

    if (ImGui::Button("Sweep 29-bit"))
    {
        UdsSweep s;
        s.transport = {.iface = iface, .extended = true};
        ApplyTransport(s.transport, w);
        s.tester = UdsParseU8Hex(w.tester).value_or(0xF2);
        s.wait = std::chrono::milliseconds(UdsParseInt(w.sweep_wait, 40));
        if (w.sweep_j1939)
        {
            s.candidates = w.learner.j1939_sources; // the source addresses seen on the bus
        }
        RunSweep(app, w, std::move(s));
    }
    ImGui::SetItemTooltip("Requests 18DA<node><tester> for each candidate node address");
    ImGui::SameLine();
    ImGui::Checkbox("J1939 nodes only", &w.sweep_j1939);
    ImGui::SetItemTooltip(w.learner.j1939_sources.empty()
                              ? "No 29-bit source addresses seen yet; off = sweep all 256"
                              : "Sweep only the source addresses seen in the 29-bit traffic; off = all 256");

    ImGui::SameLine();
    ImGui::TextUnformatted("wait");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##swwait", &w.sweep_wait);
    ImGui::SetItemTooltip("milliseconds to listen after each request");
    Hint(UdsHintMs(w.sweep_wait, 40, 0, false, ""));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!busy);
    if (ImGui::Button("Stop"))
    {
        w.cancel.store(true);
    }
    ImGui::EndDisabled();

    // DID sweep on the selected ECU.
    const std::optional<UdsTarget> t = CurrentTarget(w);
    ImGui::BeginDisabled(busy || !t);
    if (ImGui::Button("Scan DIDs"))
    {
        DidScan(app, w, *t, UdsParseHexId(w.did_first).value_or(0xF180), UdsParseHexId(w.did_last).value_or(0xF1FF));
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##didfirst", &w.did_first, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintHexId(w.did_first, 0xF180, 0xFFFF));
    ImGui::SameLine();
    ImGui::TextUnformatted("..");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 4.0f);
    ImGui::InputText("##didlast", &w.did_last, ImGuiInputTextFlags_CharsHexadecimal);
    ImGui::SetItemTooltip("ReadDataByIdentifier for each DID of the range on the selected ECU");
    if (std::string h = UdsHintHexId(w.did_last, 0xF1FF, 0xFFFF); !h.empty())
    {
        Hint(h);
    }
    else if (UdsParseHexId(w.did_first).value_or(0xF180) > UdsParseHexId(w.did_last).value_or(0xF1FF))
    {
        Hint("The first DID is above the last: nothing is read.");
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(busy || w.learner.ecus.empty());
    if (ImGui::Button("Read DTCs (all nodes)"))
    {
        ReadAllDtcs(app, w);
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
        for (std::size_t i = 0; i < w.learner.ecus.size(); ++i)
        {
            UdsEcu& e = w.learner.ecus[i];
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
                                  w.ecu == static_cast<int>(i), ImGuiSelectableFlags_SpanAllColumns))
            {
                w.ecu = static_cast<int>(i);
            }
            if (VimYankRightClick(w.vim)) // the row's cells to the copy menu
            {
                const std::string target = TargetText({.tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended});
                const std::string iface = e.iface < app.ifaces.size() ? app.ifaces[e.iface].info.name : std::to_string(e.iface);
                w.yank_items = {{.label = "Row", .text = std::format("{}\t{}\t{}\t{}", iface, target, e.name, e.services)},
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
                UdsTarget t2{.iface = e.iface, .tx_id = e.tx_id, .rx_id = e.rx_id, .extended = e.extended};
                ApplyTransport(t2, w);
                ServiceScan(app, w, t2);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        ImGui::EndTable();
        VimYankMenu(w.vim, w.yank_items);
    }
}

void DrawTransportTab(UdsWindow& w)
{
    const float em = ImGui::GetFontSize();
    ImGui::Checkbox("CAN FD", &w.fd);
    ImGui::SameLine();
    ImGui::BeginDisabled(!w.fd);
    ImGui::Checkbox("BRS", &w.brs);
    ImGui::SameLine();
    ImGui::TextUnformatted("Max frame");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 6.0f);
    static constexpr const char* kLenItems[] = {"8", "12", "16", "20", "24", "32", "48", "64"};
    ImGui::Combo("##txlen", &w.tx_len_idx, kLenItems, IM_ARRAYSIZE(kLenItems));
    ImGui::EndDisabled();

    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputText("Padding byte", &w.padding, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintByte(w.padding, 0xCC));

    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputTextWithHint("Tx address ext.", "off", &w.tx_ae, ImGuiInputTextFlags_CharsHexadecimal);
    Hint(UdsHintByte(w.tx_ae, 0, true));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 3.0f);
    ImGui::InputTextWithHint("Rx address ext.", "off", &w.rx_ae, ImGuiInputTextFlags_CharsHexadecimal);
    ImGui::SetItemTooltip("Extended / mixed addressing: a leading address byte on every frame.\n"
                          "Leave empty for normal (11-bit) or normal fixed (29-bit) addressing.");
    Hint(UdsHintByte(w.rx_ae, 0, true));

    ImGui::SeparatorText("Timing (ms)");
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("P2", &w.p2);
    Hint(UdsHintMs(w.p2, 1000, 50, true, "P2server_max"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("P2*", &w.p2_star);
    Hint(UdsHintMs(w.p2_star, 5000, 5000, true, "P2*server_max"));
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("N_Bs", &w.n_bs);
    Hint(UdsHintMs(w.n_bs, 1000, 1000, false, "N_Bs"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 5.0f);
    ImGui::InputText("N_Cr", &w.n_cr);
    Hint(UdsHintMs(w.n_cr, 1000, 1000, false, "N_Cr"));
}

} // namespace

bool SendUdsFrame(App& app, const BusMessage& m)
{
    return m.iface < app.ifaces.size() && IfaceSend(app.ifaces[m.iface], m);
}

void UdsWindowOnRx(UdsWindow& w, std::span<const BusMessage> batch)
{
    for (const BusMessage& m : batch)
    {
        (void)UdsLearn(w.learner, m);
    }
}

void UdsWindowShutdown(App& app, UdsWindow& w)
{
    w.cancel.store(true);
    UdsClientCancel(app.uds_client);
    w.worker = {}; // request_stop + join
}

void DrawUdsWindow(App& app, UdsWindow& w, const WorkspaceTab& tab)
{
    // Scan results and the log come from the worker.
    bool changed = false;
    bool busy = false;
    {
        const std::scoped_lock lock(w.mutex);
        for (const UdsEcu& e : w.found)
        {
            UdsLearnerAdd(w.learner, e);
        }
        w.found.clear();
        if (w.log_total != w.log_seen)
        {
            w.log_seen = w.log_total;
            if (w.log_clears != w.log_clears_seen)
            {
                w.log_clears_seen = w.log_clears;
                w.log_view.clear();
            }
            // Only the new entries are copied: a sweep logs thousands of lines.
            w.log_view.insert(w.log_view.end(), w.log.begin() + static_cast<std::ptrdiff_t>(w.log_view.size()), w.log.end());
            changed = true;
        }
        busy = w.busy;
    }
    if (!w.extended_chosen && !busy) // never switch width under a running request or sweep
    {
        w.extended = IfaceRxExtended(app, w.iface).value_or(false);
    }
    const std::optional<UdsTarget> target = CurrentTarget(w);
    if (target)
    {
        const std::scoped_lock lock(w.mutex);
        w.target = *target; // tester present follows the selection
    }
    if (!w.open)
    {
        return;
    }
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(em * 50.0f, em * 38.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(WorkspaceWindowName(tab, "UDS Diagnostics").c_str(), &w.open))
    {
        ImGui::End();
        return;
    }

    // --- Target header (shared by every tab) ---
    const std::string preview = w.ecu >= 0 && w.ecu < static_cast<int>(w.learner.ecus.size())
        ? EcuLabel(app, w.learner.ecus[static_cast<std::size_t>(w.ecu)]) : std::string("Manual");
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("ECU");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 22.0f);
    if (ImGui::BeginCombo("##ecu", preview.c_str()))
    {
        if (ImGui::Selectable("Manual", w.ecu < 0))
        {
            w.ecu = -1;
        }
        for (std::size_t i = 0; i < w.learner.ecus.size(); ++i)
        {
            const std::string label = EcuLabel(app, w.learner.ecus[i]) + std::format("##{}", i);
            if (ImGui::Selectable(label.c_str(), w.ecu == static_cast<int>(i)))
            {
                w.ecu = static_cast<int>(i);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("ECUs learned from the traffic (request/response pairs) and found by Scan.\n"
                          "? marks a request id guessed as response id - 8.");
    if (w.ecu < 0)
    {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 8.0f);
        DrawIfaceCombo("##iface", app, w.iface, BusType::kCan);
        ImGui::SameLine();
        ImGui::TextUnformatted("Req");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputText("##tx", &w.tx_text, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SameLine();
        ImGui::TextUnformatted("Resp");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(em * 5.0f);
        ImGui::InputText("##rx", &w.rx_text, ImGuiInputTextFlags_CharsHexadecimal);
        ImGui::SameLine();
        w.extended_chosen |= DrawIdWidth(app, w.iface, w.extended);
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
            DrawServiceTabs(app, w, ok);
            if (ImGui::BeginTabItem("Scan"))
            {
                DrawScanTab(app, w, busy);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Transport"))
            {
                DrawTransportTab(w);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (ImGui::Button("Clear log"))
    {
        const std::scoped_lock lock(w.mutex);
        w.log.clear();
        ++w.log_total;
        ++w.log_clears;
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
        for (const std::string& e : w.log_view)
        {
            all += e;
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
        if (wrap != w.log_wrap)
        {
            w.log_heights.clear();
            w.log_wrap = wrap;
        }
        w.log_heights.resize(std::min(w.log_heights.size(), w.log_view.size()));
        for (std::size_t i = w.log_heights.size(); i < w.log_view.size(); ++i)
        {
            w.log_heights.push_back(ImGui::CalcTextSize(w.log_view[i].c_str(), nullptr, false, wrap).y + style.FramePadding.y * 2.0f);
        }
        const float top = ImGui::GetScrollY();
        const float bottom = top + ImGui::GetWindowHeight();
        const ImU32 stripe[2] = {ImGui::GetColorU32(ImGuiCol_TableRowBg), ImGui::GetColorU32(ImGuiCol_TableRowBgAlt)};
        float y = 0.0f;
        float skipped = 0.0f;
        for (std::size_t i = 0; i < w.log_view.size(); ++i)
        {
            const float h = w.log_heights[i];
            if (y + h < top || y > bottom)
            {
                skipped += h;
            }
            else
            {
                if (skipped > 0.0f)
                {
                    ImGui::Dummy(ImVec2(0.0f, skipped));
                    skipped = 0.0f;
                }
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h), stripe[i & 1]);
                ImGui::PushID(static_cast<int>(i));
                ImGui::InputTextMultiline("##e", &w.log_view[i], ImVec2(-FLT_MIN, h), ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap);
                ImGui::PopID();
            }
            y += h;
        }
        if (skipped > 0.0f)
        {
            ImGui::Dummy(ImVec2(0.0f, skipped));
        }
        if (changed && w.log_follow)
        {
            ImGui::SetScrollHereY(1.0f);
        }
        w.log_follow = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopFont();
    ImGui::End();
}
