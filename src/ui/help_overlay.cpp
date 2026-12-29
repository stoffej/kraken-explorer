#include "ui/help_overlay.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>
#include <string>

#include <imgui.h>
#include <imgui_internal.h> // BeginPopupEx, ImHashStr, FindRenderedTextEnd

#include "app.h"
#include "core/log.h"
#include "ui/can_status.h" // setup_of, draw_new_vcan_button
#include "ui/depth_gauge.h"
#include "ui/theme.h"
#include "ui/main_menu.h"
#include "ui/setup_dialog.h"
#include "ui/tentacle_sim.h"
#include "ui/vim_nav.h"

namespace
{

// Fixed popup id, so help_overlay_open() works from any window's id stack (the Help menu).
ImGuiID popup_id()
{
    return ImHashStr("help_overlay");
}

bool typed_question_mark()
{
    const ImGuiIO& io = ImGui::GetIO();
    return !io.WantTextInput && std::find(io.InputQueueCharacters.begin(), io.InputQueueCharacters.end(), ImWchar('?')) != io.InputQueueCharacters.end();
}

void row(const char* keys, const char* action)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(keys);
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(action, ImGui::FindRenderedTextEnd(action)); // "Graph View##widget"
    vim_yank_table_row({{.label = "Key", .text = keys}, {.label = "Action", .text = std::string(action, ImGui::FindRenderedTextEnd(action))}});
}

bool begin_group(const char* title)
{
    ImGui::SeparatorText(title);
    // NoHostExtendX: inside an auto-resizing popup a table would otherwise be clamped to the host
    // width, which is measured from the table: neither can grow and the text gets clipped.
    if (!ImGui::BeginTable(title, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX))
    {
        return false;
    }
    ImGui::TableSetupColumn("Key");
    ImGui::TableSetupColumn("Action");
    return true;
}

// Commands [first, last] that have a shortcut; nothing when none has one.
void command_group(const MainMenu& menu, const char* title, Command first, Command last)
{
    bool any = false;
    for (auto c = static_cast<int>(first); c <= static_cast<int>(last) && !any; ++c)
    {
        any = *command_shortcut(menu, static_cast<Command>(c)) != '\0';
    }
    if (!any || !begin_group(title))
    {
        return;
    }
    for (auto c = static_cast<int>(first); c <= static_cast<int>(last); ++c)
    {
        const auto cmd = static_cast<Command>(c);
        const char* keys = command_shortcut(menu, cmd);
        if (*keys != '\0')
        {
            row(keys, command_label(cmd)); // keys is used before the next command_shortcut call
        }
    }
    vim_yank_end_table();
}

} // namespace

void help_overlay_open()
{
    ImGui::OpenPopup(popup_id());
}

bool help_overlay_is_open()
{
    return ImGui::IsPopupOpen(popup_id(), ImGuiPopupFlags_None);
}

void draw_help_overlay(const MainMenu& menu)
{
    const bool open = help_overlay_is_open();
    if (!open)
    {
        if (!typed_question_mark() || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
        {
            return;
        }
        help_overlay_open();
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    if (!ImGui::BeginPopupEx(popup_id(), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar
                                             | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove))
    {
        return;
    }
    // The global Esc (Trace Clear) is skipped while a popup is open, so Esc only closes this.
    if (open && (typed_question_mark() || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
    {
        ImGui::CloseCurrentPopup();
    }
    ImGui::TextUnformatted("Keyboard Shortcuts");
    if (ImGui::BeginTable("##help_columns", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_NoHostExtendX))
    {
        ImGui::TableNextColumn();
        command_group(menu, "Measurement", Command::MeasurementStart, Command::ReloadInterfaces);
        command_group(menu, "Trace", Command::TraceClear, Command::TraceImportFull);
        command_group(menu, "Workspace", Command::WorkspaceNew, Command::Exit);
        command_group(menu, "Windows", Command::NewTraceView, Command::ConditionalLogging);
        command_group(menu, "Graph", Command::FindSignal, Command::FindSignal);
        if (begin_group("Help"))
        {
            row("?", "Show / hide this overlay");
            vim_yank_end_table();
        }
        ImGui::TableNextColumn();
        if (begin_group("Navigation (vim)"))
        {
            for (const VimKey& k : vim_keys)
            {
                row(k.keys, k.action);
            }
            vim_yank_end_table();
        }
        vim_yank_end_table();
    }
    ImGui::EndPopup();
}

namespace
{
bool g_getting_started = false;
bool g_hint = false; // the first start's tentacle pointing at the Meet the Kraken button

// The setup entry of `iface`; one created or brought up after the start (New vcan) is in no network
// yet and gets a network of its own, as ifaces_default_setup gives every interface up at the start.
SetupInterface& setup_entry(App& app, const Iface& iface)
{
    if (SetupInterface* si = setup_of(app.setup, iface))
    {
        return *si;
    }
    std::string name;
    for (std::size_t n = app.setup.networks.size() + 1; name.empty() || setup_find_network(app.setup, name) != nullptr; ++n)
    {
        name = std::format("Network {}", n);
    }
    app.setup.networks.push_back({.name = name,
                                  .interfaces = {{.driver = iface.ops->name, .name = iface.info.name, .bus_type = iface.info.bus_type}}});
    return app.setup.networks.back().interfaces.back();
}

// No hardware: the built-in tentacle simulator on a vcan (a ticked one first), with tentacle.dbc on the
// vcan's network and the vcan ticked, so steps 1 and 2 are done and Start shows decoded frames.
void draw_tentacle_sim_button(App& app)
{
    if (!socketcan_available)
    {
        return;
    }
    TentacleSim& sim = app.tentacle_sim;
    if (sim.thread.joinable())
    {
        if (ImGui::Button("Stop tentacle simulator"))
        {
            tentacle_sim_stop(sim);
        }
        ImGui::SetItemTooltip("Sending on %s", sim.iface.c_str());
        return;
    }
    const Iface* vcan = nullptr;
    for (const Iface& iface : app.ifaces)
    {
        if (iface.info.details == "vcan" && iface.info.up && iface.ops != nullptr
            && (vcan == nullptr || (setup_of(app.setup, iface) != nullptr && setup_of(app.setup, iface)->enabled)))
        {
            vcan = &iface;
        }
    }
    ImGui::BeginDisabled(vcan == nullptr);
    const bool start = ImGui::Button("Tentacle simulator");
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("%s", vcan == nullptr ? "Needs a vcan: New vcan makes one"
                                                : ("A simulated kraken on " + vcan->info.name + ", with its database").c_str());
    if (start)
    {
        SetupInterface& si = setup_entry(app, *vcan);
        si.enabled = true;
        SetupNetwork& net = *std::ranges::find_if(app.setup.networks, [&si](const SetupNetwork& n)
                                                  { return std::ranges::any_of(n.interfaces, [&si](const SetupInterface& i) { return &i == &si; }); });
        const std::string dbc = tentacle_sim_dbc();
        if (dbc.empty() || !setup_add_can_db(net, dbc))
        {
            sim.error = "Could not load tentacle.dbc into " + net.name;
        }
        else
        {
            setup_rebuild_cache(app.setup);
            sim.error = tentacle_sim_start(sim, vcan->info.name);
        }
        if (sim.error.empty())
        {
            log_info(std::format("Tentacle simulator sending on {}, {} loaded into {}", vcan->info.name, dbc, net.name));
        }
        else
        {
            log_error("Tentacle simulator: " + sim.error);
        }
    }
    if (!sim.error.empty())
    {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(theme_text(ThemeText::error)), "%s", sim.error.c_str());
    }
}

float smoothstep(float x)
{
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

} // namespace

void getting_started_open()
{
    g_getting_started = true;
    g_hint = false; // found it
}

void getting_started_hint()
{
    g_hint = true;
}

bool getting_started_hint_animating()
{
    return g_hint && ImGui::GetTime() < hint_animation;
}

void draw_getting_started_hint(ImVec2 min, ImVec2 max, float sea)
{
    if (!g_hint)
    {
        return;
    }
    // A tentacle up from the deep right of the button, through the control bar's water line, its tip
    // hooked at the button. Dimmed below the water, solid above. It rises at the start and the middle
    // sways while the tip stays on the button. Foreground: no input, over the (empty) Trace for a moment.
    constexpr int segments = 64;
    const float em = ImGui::GetFontSize();
    const auto now = static_cast<float>(ImGui::GetTime());
    const float sink = (1.0f - smoothstep(now / 1.4f)) * 10.0f * em; // still in the deep at the start
    const float mid = (min.y + max.y) * 0.5f;
    const ImVec2 p0(max.x + 5.5f * em, sea + 7.5f * em + sink);
    const ImVec2 p1(max.x + 6.5f * em, sea - 1.0f * em + sink);
    const ImVec2 p2(max.x + 2.6f * em, mid - 2.2f * em + sink);
    const ImVec2 p3(max.x + 0.3f * em, mid + sink);
    const auto bezier = [&](float t)
    {
        const float u = 1.0f - t;
        return ImVec2(u * u * u * p0.x + 3 * u * u * t * p1.x + 3 * u * t * t * p2.x + t * t * t * p3.x,
                      u * u * u * p0.y + 3 * u * u * t * p1.y + 3 * u * t * t * p2.y + t * t * t * p3.y);
    };
    // The unit normal on the inside of the hook (left of the way to the tip, y down).
    const auto inside = [&](float t)
    {
        const ImVec2 a = bezier(std::max(0.0f, t - 0.01f));
        const ImVec2 b = bezier(std::min(1.0f, t + 0.01f));
        const float len = std::max(1e-3f, std::hypot(b.x - a.x, b.y - a.y));
        return ImVec2((b.y - a.y) / len, -(b.x - a.x) / len);
    };
    const auto centre = [&](float t)
    {
        const float sway = std::sin(t * 6.0f - now * 2.6f) * std::sin(t * std::numbers::pi_v<float>) * 0.45f * em; // the ends stay put
        const ImVec2 c = bezier(t);
        const ImVec2 n = inside(t);
        return ImVec2(c.x + n.x * sway, c.y + n.y * sway);
    };
    const auto half = [&](float t) { return 0.7f * em * std::pow(1.0f - t, 0.8f) + 0.06f * em; };
    const auto side_point = [&](float t, float side) // side: -1 outside edge .. 1 inside edge
    {
        const ImVec2 c = centre(t);
        const ImVec2 n = inside(t);
        return ImVec2(c.x + n.x * half(t) * side, c.y + n.y * half(t) * side);
    };
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const auto draw = [&](float alpha)
    {
        // Faded toward the base: it comes out of the deep, no cut end. Per segment: a convex quad (the
        // concave fill of the whole outline breaks on this curve) without anti-aliased fill, or the
        // seams between quads show; the edge lines smooth the outline.
        const auto colour = [alpha](int r, int g, int b, float t)
        { return IM_COL32(r, g, b, static_cast<int>(255.0f * alpha * smoothstep(t / 0.45f))); };
        const ImDrawListFlags flags = dl->Flags;
        dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
        for (int i = 0; i < segments; ++i)
        {
            const float t0 = static_cast<float>(i) / segments;
            const float t1 = static_cast<float>(i + 1) / segments;
            dl->AddQuadFilled(side_point(t0, -1.0f), side_point(t1, -1.0f), side_point(t1, 1.0f), side_point(t0, 1.0f),
                              colour(24, 160, 150, t1));
        }
        dl->Flags = flags;
        for (int i = 0; i < segments; ++i)
        {
            const float t0 = static_cast<float>(i) / segments;
            const float t1 = static_cast<float>(i + 1) / segments;
            for (const float side : {-1.0f, 1.0f})
            {
                dl->AddLine(side_point(t0, side), side_point(t1, side), colour(4, 44, 48, t1), std::max(1.5f, em * 0.1f));
            }
        }
        for (int i = 2; i < segments * 9 / 10; i += 3) // two staggered rows on the inside
        {
            const float t = static_cast<float>(i) / segments;
            const float row = (i / 3) % 2 == 0 ? 0.55f : 0.2f;
            const ImVec2 at = side_point(t, row);
            const float r = half(t) * (row > 0.5f ? 0.34f : 0.26f);
            dl->AddCircleFilled(at, r, colour(215, 248, 242, t));
            dl->AddCircleFilled(at, r * 0.4f, colour(4, 44, 48, t));
        }
    };
    dl->PushClipRect(ImVec2(-1e5f, sea), ImVec2(1e5f, 1e5f), false);
    draw(0.4f); // under the water
    dl->PopClipRect();
    dl->PushClipRect(ImVec2(-1e5f, -1e5f), ImVec2(1e5f, sea), false);
    draw(1.0f);
    dl->PopClipRect();
}

void draw_getting_started(App& app)
{
    if (!g_getting_started)
    {
        return;
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // Roomy: wide margins, and air between the rows and around every step (see `gap`).
    const float font = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(font * 1.6f, font * 1.2f));
    const bool shown = ImGui::Begin("Meet the Kraken", &g_getting_started,
                                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking
                                        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse);
    ImGui::PopStyleVar();
    if (!shown)
    {
        ImGui::End();
        return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(font * 0.6f, font * 0.6f));
    const auto gap = [font] { ImGui::Dummy(ImVec2(0.0f, font * 0.9f)); }; // above each step's title
    std::size_t databases = 0;
    for (const SetupNetwork& net : app.setup.networks)
    {
        databases += net.can_dbs.size() + net.lin_dbs.size();
    }
    // Header: the kraken, and the sea strip of the Replay window as the progress through the three
    // steps, its tentacle swaying once frames arrive.
    const bool listening = std::ranges::any_of(app.ifaces, [&app](const Iface& iface)
    {
        const SetupInterface* si = setup_of(app.setup, iface);
        return si != nullptr && si->enabled;
    });
    const float em = ImGui::GetFontSize();
    theme_logo(em * 4.0f);
    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::Dummy(ImVec2(0.0f, em * 1.3f));
    ImGui::TextUnformatted("Three steps to release the Kraken.");
    ImGui::EndGroup();
    draw_depth_gauge(0.0f, static_cast<float>(listening + (databases > 0) + app.measuring) / 3.0f,
                     ImVec2(em * 24.0f, depth_gauge_min_height()), app.measuring);

    // A step: its title, then its state (faded while not done) and the button that does it.
    const auto step = [&gap](const char* title, bool done, const std::string& state)
    {
        gap();
        ImGui::SeparatorText(title);
        if (done)
        {
            ImGui::TextUnformatted(state.c_str());
        }
        else
        {
            ImGui::TextDisabled("%s", state.c_str());
        }
    };
    // The setup dialog on one page of the first network (its tree reaches the others).
    const auto setup_page = [&app](const char* label, SetupSel page)
    {
        ImGui::BeginDisabled(!menu_enabled(app, Command::Setup));
        if (ImGui::Button(label))
        {
            SetupDialogState& s = app.setup_dialog;
            setup_dialog_open(app, s);
            if (!s.work.networks.empty())
            {
                s.sel = page;
                s.net = 0;
            }
        }
        ImGui::EndDisabled();
    };

    // A dropdown of every interface found, ticked = listened on (SetupInterface::enabled, as in the
    // setup dialog); it stays open while ticking, the preview names the ticked ones.
    gap();
    ImGui::SeparatorText("1. Interfaces");
    std::string enabled;
    for (const Iface& iface : app.ifaces)
    {
        if (const SetupInterface* si = setup_of(app.setup, iface); si != nullptr && si->enabled)
        {
            enabled += (enabled.empty() ? "" : ", ") + iface.info.name;
        }
    }
    const char* preview = app.ifaces.empty() ? "No interface found" : enabled.empty() ? "Choose..." : enabled.c_str();
    ImGui::BeginDisabled(app.measuring || app.ifaces.empty());
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22.0f);
    if (ImGui::BeginCombo("##interfaces", preview))
    {
        for (const Iface& iface : app.ifaces)
        {
            const std::string label = iface.info.name + "  (" + (iface.ops ? iface.ops->name : "") + ")";
            const SetupInterface* si = setup_of(app.setup, iface);
            bool on = si != nullptr && si->enabled;
            if (ImGui::Checkbox(label.c_str(), &on) && iface.ops != nullptr)
            {
                setup_entry(app, iface).enabled = on;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    // The bitrate of every ticked CAN interface; sample point, CAN FD and the rest are on its setup page.
    ImGui::BeginDisabled(app.measuring);
    for (const Iface& iface : app.ifaces)
    {
        SetupInterface* si = setup_of(app.setup, iface);
        if (si == nullptr || !si->enabled || si->bus_type != BusType::CAN)
        {
            continue;
        }
        SetupInterface probe = *si; // can_setup_snap adjusts what it is given: only a pick changes the setup
        const std::vector<unsigned> rates = can_setup_snap(iface.info, probe).bitrates;
        if (rates.empty() || iface.info.details == "vcan") // as CAN Status: a vcan has none
        {
            continue;
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(iface.info.name.c_str());
        ImGui::SameLine(ImGui::GetFontSize() * 8.0f);
        const auto kbit = [](unsigned v)
        { return v % 1000 == 0 ? std::to_string(v / 1000) + " kbit/s" : std::to_string(v) + " bit/s"; };
        ImGui::PushID(iface.index);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
        if (ImGui::BeginCombo("Bitrate", kbit(si->bitrate).c_str()))
        {
            for (const unsigned v : rates)
            {
                if (ImGui::Selectable(kbit(v).c_str(), v == si->bitrate))
                {
                    si->bitrate = v;
                    can_setup_snap(iface.info, *si); // sample point / FD rate to ones this bitrate offers
                }
            }
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    setup_page("Interfaces...", SetupSel::Interfaces);
    ImGui::SameLine();
    draw_new_vcan_button(app); // no hardware: a virtual bus to try things on
    draw_tentacle_sim_button(app); // ... and something on it

    step("2. Database (optional)", databases > 0, databases > 0 ? std::to_string(databases) + " loaded" : "None");
    setup_page("Databases...", SetupSel::Databases);

    step("3. Start", app.measuring, app.measuring ? std::to_string(app.trace.end) + " frames" : "Stopped");
    ImGui::BeginDisabled(!menu_enabled(app, Command::MeasurementStart));
    if (ImGui::Button("Start"))
    {
        menu_run(app, Command::MeasurementStart);
    }
    ImGui::EndDisabled();
    ImGui::PopStyleVar();
    ImGui::End();
}
