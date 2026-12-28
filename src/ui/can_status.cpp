#include "ui/can_status.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <iterator>
#include <optional>
#include <utility>

#include <imgui.h>

#include "app.h"
#include "core/trace.h"
#include "ui/theme.h"

namespace
{

constexpr auto kPollInterval = std::chrono::milliseconds(100); // the old QTimer
constexpr auto kLoadInterval = std::chrono::milliseconds(500); // load averaged for stability
constexpr auto kLinkInterval = std::chrono::seconds(1);        // sysfs link state refresh

bool IsSocketcan(const Iface& iface)
{
    return iface.ops && std::strcmp(iface.ops->name, "SocketCAN") == 0;
}

constexpr const char* kNoBitrate = "\u2014";

void AppendRate(std::string& out, unsigned bps, bool custom = false)
{
    if (custom)
    {
        out += "custom";
    }
    else if (bps >= 1000000)
    {
        std::format_to(std::back_inserter(out), "{:g}M", bps / 1e6);
    }
    else
    {
        std::format_to(std::back_inserter(out), "{:g}k", bps / 1e3);
    }
}

// The controller's actual bitrate when the driver reports one (SocketCAN bit timing), else the
// configured one from the interface's Setup entry ("500k", "500k / 2M", LIN "19.2k");
// kNoBitrate for vcan, interfaces the OS configures and ones not in the setup.
std::string BitrateText(const Setup& setup, const Iface& iface, const IfaceStats& stats)
{
    if (!iface.ops || iface.info.details == "vcan")
    {
        return kNoBitrate;
    }
    if (stats.bitrate)
    {
        std::string out;
        AppendRate(out, stats.bitrate);
        if (stats.data_bitrate)
        {
            out += " / ";
            AppendRate(out, stats.data_bitrate);
        }
        return out;
    }
    for (const auto& net : setup.networks)
    {
        for (const auto& setup_interface : net.interfaces)
        {
            if (setup_interface.driver != iface.ops->name || setup_interface.name != iface.info.name)
            {
                continue;
            }
            if (!setup_interface.configure)
            {
                return kNoBitrate;
            }
            std::string out;
            if (setup_interface.bus_type == BusType::kLin)
            {
                AppendRate(out, setup_interface.lin_baudrate);
                return out;
            }
            AppendRate(out, setup_interface.bitrate, setup_interface.is_custom_bitrate);
            if (setup_interface.can_fd)
            {
                out += " / ";
                AppendRate(out, setup_interface.fd_bitrate, setup_interface.is_custom_fd_bitrate);
            }
            return out;
        }
    }
    return kNoBitrate;
}

// Theme colour of a bus state: accent teal, brass, coral, red-coral, disabled text.
ImVec4 StateColor(IfaceState state)
{
    switch (state)
    {
    case IfaceState::kOk:
        return ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    case IfaceState::kWarning:
        return ImGui::ColorConvertU32ToFloat4(ThemeU32(ThemeKrakenButton().border));
    case IfaceState::kPassive:
        return ImGui::ColorConvertU32ToFloat4(ThemeU32(ThemeStopButton().text));
    case IfaceState::kBusOff:
        return ImGui::ColorConvertU32ToFloat4(ThemeU32(ThemeStopButton().border));
    case IfaceState::kStopped:
    case IfaceState::kUnknown:
        break;
    }
    return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
}

// Picks up link changes made outside Kraken Explorer (`ip link` in a terminal) and after our commands.
void RefreshLinks(App& app, CanStatusState& can_status)
{
    const auto now = std::chrono::steady_clock::now();
    if (now - can_status.link_polled < kLinkInterval)
    {
        return;
    }
    can_status.link_polled = now;
    can_status.link_exists.resize(app.ifaces.size(), 1);
    can_status.bitrate.resize(app.ifaces.size());
    can_status.sort_dirty = true; // names change on a reload
    for (auto& iface : app.ifaces)
    {
        can_status.bitrate[iface.index] = BitrateText(app.setup, iface, iface.index < can_status.rows.size() ? can_status.rows[iface.index].stats : IfaceStats{});
        if (IsSocketcan(iface))
        {
            can_status.link_exists[iface.index] = SocketcanLinkExists(iface.info.name);
            iface.info.up = SocketcanLinkUp(iface.info.name);
        }
    }
}

// Bitrate the setup opens the interface with (LIN: baud rate), 0 = unknown.
unsigned SetupBitrate(const Setup& setup, int index)
{
    for (const auto& net : setup.networks)
    {
        for (const auto& setup_interface : net.interfaces)
        {
            if (setup_interface.iface == index)
            {
                return setup_interface.bus_type == BusType::kLin ? setup_interface.lin_baudrate : setup_interface.bitrate;
            }
        }
    }
    return 0;
}

SetupInterface* SetupSocketcan(Setup& setup, const std::string& name)
{
    for (auto& net : setup.networks)
    {
        for (auto& setup_interface : net.interfaces)
        {
            if (setup_interface.driver == "SocketCAN" && setup_interface.name == name)
            {
                return &setup_interface;
            }
        }
    }
    return nullptr;
}

// Bit timing for `ip link set ... up`: the setup's, else the SetupInterface defaults (500k / 87.5%).
IfaceConfig SetupTiming(Setup& setup, const std::string& name)
{
    const SetupInterface* setup_interface = SetupSocketcan(setup, name);
    return setup_interface ? *setup_interface : IfaceConfig{};
}

void Poll(App& app, CanStatusState& can_status)
{
    const auto now = std::chrono::steady_clock::now();
    can_status.rows.resize(app.ifaces.size());
    can_status.sort_dirty = true;
    for (auto& iface : app.ifaces)
    {
        CanStatusRow& row = can_status.rows[iface.index];
        if (iface.failed) // link down or device gone: the listener reopens it when it is back
        {
            row = {.stats = {.state = IfaceState::kStopped}, .seen = true}; // counters from zero again then
            continue;
        }
        IfaceStats stats;
        if (!ReadIfaceStats(iface, stats))
        {
            continue; // closed: keep the last values
        }
        const uint64_t bits = iface.total_bits.load(std::memory_order_relaxed);
        if (!row.seen || row.load_time == std::chrono::steady_clock::time_point{}) // first poll after the (re)open
        {
            row = {.base = stats, .bits = bits, .load_bits = bits, .load_time = now, .seen = true};
        }
        row.stats = stats;
        row.stats.rx_frames -= row.base.rx_frames; // the cumulative ones; rx/tx_errors are the controller's counters
        row.stats.tx_frames -= row.base.tx_frames;
        row.stats.rx_overruns -= row.base.rx_overruns;
        row.stats.tx_dropped -= row.base.tx_dropped;
        row.bits = bits;
        if (row.load_time == now)
        {
            continue;
        }
        const auto elapsed_s = std::chrono::duration<double>(now - row.load_time).count();
        if (now - row.load_time < kLoadInterval)
        {
            continue;
        }
        const unsigned bitrate = row.stats.bitrate ? row.stats.bitrate : SetupBitrate(app.setup, iface.index);
        row.load = bitrate > 0 ? std::format("{:.1f}%", std::min(100.0, static_cast<double>(row.bits - row.load_bits) / bitrate / elapsed_s * 100.0))
                               : "---";
        row.load_bits = row.bits;
        row.load_time = now;
    }
}

} // namespace

// Status text for a failed `ip` call; "short: detail" is drawn short with detail as tooltip.
std::string IpErrorText(IpResult ip_result, const std::string& name)
{
    switch (ip_result)
    {
    case IpResult::kOk:
        return "";
    case IpResult::kDenied:
        return "Authorization cancelled";
    case IpResult::kNoAgent:
        // Nobody to ask for the password. With the rule in place members of netdev need none:
        // one command, once (scripts/get.sh installs the same file; the new group counts after the next login).
        // The rule of this version's tag; groupadd -f for distros without a netdev group (Fedora, Arch).
        return "No polkit agent to ask for the password. Install the polkit rule once, in a terminal: "
               "sudo sh -c 'curl -fsSL https://raw.githubusercontent.com/stoffej/kraken-explorer/" VERSION_STRING "/packaging/10-kraken-explorer-socketcan.rules"
               " -o /usr/share/polkit-1/rules.d/10-kraken-explorer-socketcan.rules && groupadd -f netdev && usermod -aG netdev $SUDO_USER'";
    case IpResult::kFailed:
        break;
    }
    return std::format("ip failed on {}, see Log", name);
}

namespace
{

// Draws text up to its first ": " (the whole text as tooltip) or all of it.
void DrawStatusText(const std::string& text, const ImVec4* color = nullptr)
{
    const std::size_t cut = text.find(": ");
    const std::string shown = text.substr(0, cut);
    if (color)
    {
        ImGui::TextColored(*color, "%s", shown.c_str());
    }
    else
    {
        ImGui::TextUnformatted(shown.c_str());
    }
    if (cut != std::string::npos)
    {
        ImGui::SetItemTooltip("%s", text.c_str());
    }
}

// Main thread, after a link worker: re-enable the buttons, refresh the link state now, reload.
void LinkDone(App& app)
{
    app.can_status.link_busy = false;
    app.can_status.link_polled = {};
    app.menu.pending.set(static_cast<std::size_t>(Command::kReloadInterfaces));
}

// Starts work on the link worker thread; false (nothing started) while another command runs.
// The worker ends with LinkDone posted to the main thread.
bool LinkStart(CanStatusState& can_status, auto&& work)
{
    if (can_status.link_busy)
    {
        return false;
    }
    can_status.link_busy = true;
    can_status.link_worker = std::jthread(std::forward<decltype(work)>(work));
    return true;
}

// Runs `[pkexec] ip` for link_op on a worker thread, then reloads the interfaces (on the main
// thread, Command::ReloadInterfaces). Ignored while another command runs. timing: see IpLinkArgs.
void LinkCommand(App& app, LinkOp link_op, const std::string& name, const IfaceConfig* timing = nullptr)
{
    LinkStart(app.can_status,
        [&tasks = app.tasks, args = IpLinkArgs(link_op, name, timing), name]
        {
            const IpResult ip_result = SocketcanRunIp(args); // logs stderr on failure
            TasksPost(tasks,
                       [ip_result, name](App& app)
                       {
                           app.can_status.link_error = IpErrorText(ip_result, name);
                           LinkDone(app);
                       });
        });
}

// Scans the bitrate of a physical SocketCAN interface listen-only on a worker thread; a hit is
// stored in the interface's Setup entry. Ignored while another link command runs.
void AutobaudCommand(App& app, const std::string& name)
{
    CanStatusState& s = app.can_status;
    const bool started = LinkStart(s,
        [&tasks = app.tasks, name, timing = SetupTiming(app.setup, name)]
        {
            const AutobaudResult res = SocketcanAutobaud(name, timing);
            TasksPost(tasks,
                       [bitrate = res.bitrate, ip_result = res.ip, name](App& app)
                       {
                           app.can_status.autobaud_result = bitrate ? std::format("{:g} kbit/s", *bitrate / 1000.0)
                                                            : ip_result != IpResult::kOk ? IpErrorText(ip_result, name)
                                                                                 : "no match";
                           if (SetupInterface* setup_interface = bitrate ? SetupSocketcan(app.setup, name) : nullptr)
                           {
                               setup_interface->bitrate = *bitrate; // Start and Up use it from now on
                               setup_interface->listen_only = false; // the scan left the link up active
                           }
                           LinkDone(app);
                       });
        });
    if (started)
    {
        s.autobaud_iface = name;
        s.autobaud_result = "Auto-baud...";
    }
}

// The same for a driver that opens its own channel (PCAN, Kvaser, ...): IfaceAutobaud, listen-only.
void AutobaudCommand(App& app, Iface& iface)
{
    CanStatusState& s = app.can_status;
    const std::string driver = iface.ops != nullptr ? iface.ops->name : "";
    const auto find = [driver, name = iface.info.name](Setup& setup) -> SetupInterface*
    {
        for (auto& net : setup.networks)
        {
            for (auto& setup_interface : net.interfaces)
            {
                if (setup_interface.driver == driver && setup_interface.name == name)
                {
                    return &setup_interface;
                }
            }
        }
        return nullptr;
    };
    const SetupInterface* setup_interface = find(app.setup);
    const bool started = LinkStart(s,
        [&tasks = app.tasks, &iface, find, config = setup_interface != nullptr ? *setup_interface : IfaceConfig{}] // ifaces is a deque: the reference stays
        {
            const std::optional<unsigned> bitrate = IfaceAutobaud(iface, config);
            TasksPost(tasks,
                       [bitrate, find](App& app)
                       {
                           app.can_status.autobaud_result = bitrate ? std::format("{:g} kbit/s", *bitrate / 1000.0) : "no match";
                           if (SetupInterface* found = bitrate ? find(app.setup) : nullptr)
                           {
                               found->bitrate = *bitrate; // Start uses it from now on,
                               found->listen_only = false; // active: readable traffic at that rate
                           }
                           LinkDone(app);
                       });
        });
    if (started)
    {
        s.autobaud_iface = iface.info.name;
        s.autobaud_result = "Auto-baud...";
    }
}

} // namespace

// The Up/Down button (and Enter/Space on the selected row): physical CAN needs bit timing to
// come up; vcan has none.
void ToggleLink(App& app, const Iface& iface)
{
    const IfaceConfig timing = SetupTiming(app.setup, iface.info.name);
    LinkCommand(app, iface.info.up ? LinkOp::kDown : LinkOp::kUp, iface.info.name,
                 iface.info.details == "vcan" ? nullptr : &timing);
}

// The interface's entry in the setup (driver + name), nullptr when it is in no network.
SetupInterface* SetupOf(Setup& setup, const Iface& iface)
{
    const std::string_view driver = iface.ops != nullptr ? iface.ops->name : "";
    for (auto& net : setup.networks)
    {
        for (auto& setup_interface : net.interfaces)
        {
            if (setup_interface.driver == driver && setup_interface.name == iface.info.name)
            {
                return &setup_interface;
            }
        }
    }
    return nullptr;
}

namespace
{

// The Active / Passive button: flips the setup's listen-only for the interface. The next
// measurement opens it that way; a SocketCAN link that is up is taken down and up again in the
// new mode right away (the kernel only changes the mode on a link that is down).
void ToggleListenOnly(App& app, const Iface& iface)
{
    SetupInterface* setup_interface = SetupOf(app.setup, iface);
    if (setup_interface == nullptr)
    {
        return;
    }
    setup_interface->listen_only = !setup_interface->listen_only;
    if (IsSocketcan(iface) && iface.info.up)
    {
        LinkStart(app.can_status,
            [&tasks = app.tasks, name = iface.info.name, timing = *setup_interface]
            {
                IpResult ip_result = SocketcanRunIp({"link", "set", name, "down"});
                if (ip_result == IpResult::kOk)
                {
                    ip_result = SocketcanRunIp(IpLinkArgs(LinkOp::kUp, name, &timing));
                }
                TasksPost(tasks,
                           [ip_result, name](App& app)
                           {
                               app.can_status.link_error = IpErrorText(ip_result, name);
                               LinkDone(app);
                           });
            });
    }
}

// Drawn inside the disabled-while-busy block of DrawLinkButtons, for a CAN interface of the
// setup whose driver has a listen-only mode.
void DrawModeButton(App& app, const Iface& iface)
{
    if (iface.info.bus_type != BusType::kCan || (iface.info.capabilities & iface_cap::kListenOnly) == 0 || iface.info.details == "vcan")
    {
        return;
    }
    const SetupInterface* setup_interface = SetupOf(app.setup, iface);
    if (setup_interface == nullptr)
    {
        return;
    }
    if (ImGui::SmallButton(setup_interface->listen_only ? "Passive" : "Active"))
    {
        ToggleListenOnly(app, iface);
    }
    ImGui::SetItemTooltip("%s", setup_interface->listen_only ? "Passive (listen-only): receives, never acknowledges or sends. Click for active."
                                                : "Active: acknowledges frames and can send. Click for passive (listen-only).");
    ImGui::SameLine();
}

// Whether ToggleLink may run: a SocketCAN link that exists, no command running, not measuring.
bool CanToggle(const App& app, const Iface& iface)
{
    const CanStatusState& s = app.can_status;
    return IsSocketcan(iface) && !(iface.index < s.link_exists.size() && !s.link_exists[iface.index]) && !s.link_busy
        && !app.measuring;
}

} // namespace

void SortCanStatus(CanStatusState& can_status, const std::deque<Iface>& ifaces)
{
    can_status.order.resize(ifaces.size());
    for (std::size_t i = 0; i < ifaces.size(); ++i)
    {
        can_status.order[i] = static_cast<uint16_t>(i);
    }
    const auto stats = [&can_status](uint16_t i) -> IfaceStats
    { return i < can_status.rows.size() && can_status.rows[i].seen ? can_status.rows[i].stats : IfaceStats{}; };
    const auto key = [&](uint16_t i)
    {
        const IfaceStats st = stats(i);
        switch (can_status.sort_key)
        {
        case CanStatusSort::kState:
            return static_cast<uint64_t>(st.state);
        case CanStatusSort::kRxFrames:
            return st.rx_frames;
        case CanStatusSort::kRxErrors:
            return st.rx_errors;
        case CanStatusSort::kTxFrames:
            return st.tx_frames;
        case CanStatusSort::kTxErrors:
            return st.tx_errors;
        case CanStatusSort::kInterface:
            break;
        }
        return uint64_t{0};
    };
    std::stable_sort(can_status.order.begin(), can_status.order.end(),
                     [&](uint16_t lhs, uint16_t rhs)
                     {
                         if (can_status.sort_desc)
                         {
                             std::swap(lhs, rhs);
                         }
                         if (can_status.sort_key == CanStatusSort::kInterface)
                         {
                             return ifaces[lhs].info.name < ifaces[rhs].info.name;
                         }
                         return key(lhs) < key(rhs);
                     });
    can_status.sort_dirty = false;
}

void DrawLinkButtons(App& app, const Iface& iface)
{
    if (!IsSocketcan(iface))
    {
        // No link to bring up or down; auto-baud only where the driver can listen without acking.
        if (iface.info.bus_type == BusType::kCan && (iface.info.capabilities & iface_cap::kListenOnly) != 0)
        {
            ImGui::PushID(iface.index);
            ImGui::BeginDisabled(app.can_status.link_busy || app.measuring);
            DrawModeButton(app, iface);
            if (ImGui::SmallButton("Auto-baud"))
            {
                AutobaudCommand(app, app.ifaces[iface.index]);
            }
            ImGui::SetItemTooltip("Finds the bitrate listen-only: nothing is sent or acknowledged on the bus.\n"
                                  "A match is stored in the setup and the interface set to active mode.");
            ImGui::EndDisabled();
            if (app.can_status.autobaud_iface == iface.info.name)
            {
                ImGui::SameLine();
                DrawStatusText(app.can_status.autobaud_result);
            }
            ImGui::PopID();
        }
        return;
    }
    const CanStatusState& s = app.can_status;
    if (iface.index < s.link_exists.size() && !s.link_exists[iface.index])
    {
        ImGui::TextDisabled("removed");
        return;
    }
    ImGui::PushID(iface.index);
    // The measurement owns open interfaces; a reload is refused while it runs anyway.
    ImGui::BeginDisabled(s.link_busy || app.measuring);
    if (ImGui::SmallButton(iface.info.up ? "Down" : "Up"))
    {
        ToggleLink(app, iface);
    }
    if (app.measuring && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("Stop the measurement first");
    }
    if (iface.info.details == "vcan")
    {
        ImGui::SameLine();
        if (ImGui::SmallButton("Delete"))
        {
            ImGui::OpenPopup("confirm_delete"); // right next to Down, and vcan may be shared
        }
    }
    else
    {
        ImGui::SameLine();
        DrawModeButton(app, iface);
        if (ImGui::SmallButton("Auto-baud"))
        {
            AutobaudCommand(app, iface.info.name);
        }
    }
    ImGui::EndDisabled();
    if (ImGui::BeginPopup("confirm_delete"))
    {
        ImGui::Text("Delete %s?", iface.info.name.c_str());
        if (ImGui::Button("Delete"))
        {
            LinkCommand(app, LinkOp::kDelete, iface.info.name);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
        {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    ImGui::TextColored(ImGui::GetStyleColorVec4(iface.info.up ? ImGuiCol_CheckMark : ImGuiCol_TextDisabled), "%s",
                       iface.info.up ? "UP" : "DOWN");
    if (s.autobaud_iface == iface.info.name)
    {
        ImGui::SameLine();
        DrawStatusText(s.autobaud_result);
    }
    ImGui::PopID();
}

void DrawNewVcanButton(App& app)
{
    if (!kSocketcanAvailable)
    {
        return;
    }
    ImGui::BeginDisabled(app.can_status.link_busy || app.measuring);
    if (ImGui::Button("New vcan"))
    {
        LinkCommand(app, LinkOp::kAddVcan,
                     NextVcanName([](const std::string& name) { return SocketcanLinkExists(name); }));
    }
    ImGui::EndDisabled();
    if (app.can_status.link_busy)
    {
        ImGui::SameLine();
        ImGui::TextDisabled("running ip...");
    }
    else if (!app.can_status.link_error.empty())
    {
        ImGui::SameLine();
        const ImVec4 red = ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kError));
        const std::string& error = app.can_status.link_error;
        const std::size_t command_at = error.find(": sudo ");
        if (command_at == std::string::npos)
        {
            DrawStatusText(error, &red);
        }
        else // a command to run instead (IpErrorText): on its own line, selectable, with a Copy button
        {
            ImGui::TextColored(red, "%s", error.substr(0, command_at + 1).c_str());
            std::string command = error.substr(command_at + 2);
            if (ImGui::Button("Copy"))
            {
                ImGui::SetClipboardText(command.c_str());
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-FLT_MIN); // the command is long: the rest of the row, it scrolls
            ImGui::InputText("##link_command", command.data(), command.size() + 1, ImGuiInputTextFlags_ReadOnly);
        }
    }
}

void DrawCanStatus(App& app, CanStatusState& can_status, const WorkspaceTab& tab)
{
    // Rows are rebuilt when a measurement starts and updated while it runs, even when hidden.
    if (app.measuring && !can_status.was_measuring)
    {
        can_status.rows.clear();
        can_status.trace_done = app.trace.end;
    }
    const auto now = std::chrono::steady_clock::now();
    if (app.measuring || can_status.was_measuring) // one last poll right after the stop
    {
        if (now - can_status.polled >= kPollInterval || !app.measuring)
        {
            can_status.polled = now;
            Poll(app, can_status);
        }
    }
    can_status.was_measuring = app.measuring;
    // Error frames: only the trace rows appended since the last call.
    // A file view (Replay load) is not live: its error frames are not this measurement's.
    for (uint64_t i = app.trace.file.empty() ? std::max(can_status.trace_done, app.trace.begin) : app.trace.end; i < app.trace.end; ++i)
    {
        const BusMessage& message = TraceAt(app.trace, i);
        if (message.errors != 0 && message.iface < can_status.rows.size())
        {
            ++can_status.rows[message.iface].error_frames;
        }
    }
    can_status.trace_done = app.trace.end;
    RefreshLinks(app, can_status);

    if (!ImGui::Begin(WorkspaceWindowName(tab, "CAN Status").c_str()))
    {
        ImGui::End();
        return;
    }
    DrawNewVcanButton(app);
    struct Column
    {
        const char* name;
        float width; // em
        int sort;    // CanStatusSort, -1 = not sortable
        bool hide = false; // hidden until enabled in the header's right-click menu
    };
    constexpr Column kColumns[] = {
        {"Driver", 6.0f, -1},
        {"Interface", 6.0f, static_cast<int>(CanStatusSort::kInterface)},
        {"Link", 16.0f, -1},
        {"Bitrate", 6.0f, -1},
        {"State", 6.0f, static_cast<int>(CanStatusSort::kState)},
        {"Rx Frames", 6.0f, static_cast<int>(CanStatusSort::kRxFrames)},
        {"Rx Errors", 6.0f, static_cast<int>(CanStatusSort::kRxErrors)},
        {"Rx Overrun", 6.0f, -1, true},
        {"Error Frames", 7.0f, -1},
        {"Tx Frames", 6.0f, static_cast<int>(CanStatusSort::kTxFrames)},
        {"Tx Errors", 6.0f, static_cast<int>(CanStatusSort::kTxErrors)},
        {"Tx Dropped", 6.0f, -1, true},
        {"Load (%)", 6.0f, -1},
        {"Bits", 6.0f, -1, true},
    };
    // Stretch columns (weights = the em widths), no horizontal scrolling: the table always fits the window.
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg
                                      | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable
                                      | ImGuiTableFlags_Hideable;
    {
        // The width the default columns need, for the startup size-to-fit of the left dock column.
        const ImGuiStyle& style = ImGui::GetStyle();
        float w = style.WindowPadding.x * 2.0f + style.ScrollbarSize;
        for (const Column& column : kColumns)
        {
            w += column.hide ? 0.0f : column.width * ImGui::GetFontSize() + style.CellPadding.x * 2.0f;
        }
        can_status.fit_width = w;
    }
    if (ImGui::BeginTable("##can_status", IM_ARRAYSIZE(kColumns), kFlags))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        for (const Column& column : kColumns)
        {
            // The first column carries the row's Selectable, so it cannot be hidden.
            ImGui::TableSetupColumn(column.name,
                                    ImGuiTableColumnFlags_WidthStretch | (column.sort < 0 ? ImGuiTableColumnFlags_NoSort : 0)
                                        | (column.hide ? ImGuiTableColumnFlags_DefaultHide : 0)
                                        | (&column == kColumns ? ImGuiTableColumnFlags_NoHide : 0),
                                    column.width, static_cast<ImGuiID>(column.sort));
        }
        if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs != nullptr && specs->SpecsDirty)
        {
            if (specs->SpecsCount > 0)
            {
                can_status.sort_key = static_cast<CanStatusSort>(specs->Specs[0].ColumnUserID);
                can_status.sort_desc = specs->Specs[0].SortDirection == ImGuiSortDirection_Descending;
            }
            specs->SpecsDirty = false;
            can_status.sort_dirty = true;
        }
        if (can_status.sort_dirty || can_status.order.size() != app.ifaces.size())
        {
            SortCanStatus(can_status, app.ifaces);
        }

        // j/k/gg/G on the display order; Enter/Space toggles the selected link like its Up/Down.
        const int count = static_cast<int>(can_status.order.size());
        int cur = static_cast<int>(std::find(can_status.order.begin(), can_status.order.end(), can_status.selected) - can_status.order.begin());
        cur = cur < count ? cur : -1;
        bool focus_search = false;
        int h_delta = 0;
        const int page = std::max(1, static_cast<int>(ImGui::GetContentRegionAvail().y / ImGui::GetTextLineHeightWithSpacing()));
        const bool moved = HandleVimNav(can_status.vim, cur, count, page, focus_search, h_delta);
        if (moved)
        {
            can_status.selected = can_status.order[static_cast<std::size_t>(cur)];
        }
        if (cur >= 0 && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows | ImGuiFocusedFlags_NoPopupHierarchy) && !ImGui::GetIO().WantTextInput
            && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)
                || ImGui::IsKeyPressed(ImGuiKey_Space, false)))
        {
            const Iface& iface = app.ifaces[can_status.order[static_cast<std::size_t>(cur)]];
            if (CanToggle(app, iface))
            {
                ToggleLink(app, iface);
            }
        }
        // The copy menu's items for the interface at `index`: the whole row, then one per column.
        const auto yank_items_of = [&](uint16_t index)
        {
            const Iface& iface = app.ifaces[index];
            std::vector<VimYankItem> items = {{.label = "Row"},
                                              {.label = "Driver", .text = iface.ops ? iface.ops->name : ""},
                                              {.label = "Interface", .text = iface.info.name},
                                              {.label = "Bitrate", .text = index < can_status.bitrate.size() ? can_status.bitrate[index] : kNoBitrate}};
            if (index < can_status.rows.size() && can_status.rows[index].seen)
            {
                const CanStatusRow& row = can_status.rows[index];
                items.push_back({.label = "State", .text = IfaceStateName(row.stats.state)});
                const std::pair<const char*, uint64_t> counters[] = {
                    {"Rx Frames", row.stats.rx_frames}, {"Rx Errors", row.stats.rx_errors},
                    {"Rx Overrun", row.stats.rx_overruns}, {"Error Frames", row.error_frames},
                    {"Tx Frames", row.stats.tx_frames}, {"Tx Errors", row.stats.tx_errors},
                    {"Tx Dropped", row.stats.tx_dropped}};
                for (const auto& [label, value] : counters)
                {
                    items.push_back({.label = label, .text = std::to_string(value)});
                }
                items.push_back({.label = "Load (%)", .text = row.load});
                items.push_back({.label = "Bits", .text = std::to_string(row.bits)});
            }
            for (std::size_t i = 1; i < items.size(); ++i)
            {
                items[0].text += (i > 1 ? "\t" : "") + items[i].text;
            }
            return items;
        };
        if (cur >= 0 && VimYank())
        {
            can_status.yank_items = yank_items_of(can_status.order[static_cast<std::size_t>(cur)]);
            can_status.vim.yank_menu = 1;
        }
        VimYankMenu(can_status.vim, can_status.yank_items);

        ImGui::TableHeadersRow();
        const auto right = [](const std::string& text)
        {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(text.c_str()).x);
            ImGui::TextUnformatted(text.c_str());
        };
        // Every interface is listed (for its link buttons); counters only once it was measured.
        for (const uint16_t index : can_status.order)
        {
            const Iface& iface = app.ifaces[index];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(index);
            if (ImGui::Selectable("##row", can_status.selected == index,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
            {
                can_status.selected = index;
            }
            if (VimYankRightClick(can_status.vim)) // right-click: the copy menu at the mouse, as 'y'
            {
                can_status.selected = index;
                can_status.yank_items = yank_items_of(index);
            }
            if (moved && can_status.selected == index)
            {
                ImGui::SetScrollHereY();
            }
            ImGui::PopID();
            ImGui::SameLine();
            ImGui::TextUnformatted(iface.ops ? iface.ops->name : "");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(iface.info.name.c_str());
            if (ImGui::IsItemHovered() && (!iface.info.details.empty() || !iface.info.version.empty()))
            {
                ImGui::SetTooltip("%s%s%s", iface.info.details.c_str(), iface.info.version.empty() ? "" : "\nVersion: ",
                                  iface.info.version.c_str());
            }
            ImGui::TableNextColumn();
            DrawLinkButtons(app, iface);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(index < can_status.bitrate.size() ? can_status.bitrate[index].c_str() : kNoBitrate);
            if (index >= can_status.rows.size() || !can_status.rows[index].seen)
            {
                continue;
            }
            const CanStatusRow& row = can_status.rows[index];
            ImGui::TableNextColumn();
            ImGui::TextColored(StateColor(row.stats.state), "%s", IfaceStateName(row.stats.state));
            for (const uint64_t counter : {row.stats.rx_frames, row.stats.rx_errors, row.stats.rx_overruns, row.error_frames,
                                     row.stats.tx_frames, row.stats.tx_errors, row.stats.tx_dropped})
            {
                ImGui::TableNextColumn();
                right(std::to_string(counter));
            }
            ImGui::TableNextColumn();
            right(row.load);
            ImGui::TableNextColumn();
            right(std::to_string(row.bits));
        }
        ImGui::EndTable();
    }
    ImGui::End();
}
