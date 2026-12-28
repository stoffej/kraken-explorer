#include "ui/main_menu.h"

#include <algorithm>
#include <array>
#include <cfloat> // FLT_MAX
#include <cmath>
#include <cstring>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <implot.h> // IMPLOT_VERSION for About
#include <imgui_internal.h> // BeginViewportSideBar, GetKeyChordName

#include "app.h"
#include "ui/graph.h"
#include "ui/help_overlay.h"
#include "ui/icons.h"
#include "ui/signal_search.h"
#include "ui/theme.h"

namespace
{

struct CommandInfo
{
    const char* label;
    ImGuiKeyChord chord = ImGuiKey_None;
};

// Labels and shortcuts of mainwindow.ui / mainwindow.cpp, in enum order.
constexpr std::array<CommandInfo, static_cast<std::size_t>(Command::Count)> command_info = {{
    {"New Workspace...", ImGuiMod_Ctrl | ImGuiKey_N},
    {"Open Workspace...", ImGuiMod_Ctrl | ImGuiKey_O},
    {"Open Recent"},
    {"Save Workspace", ImGuiMod_Ctrl | ImGuiKey_S},
    {"Save Workspace As...", ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_S},
    {"Settings..."},
    {"Exit", ImGuiMod_Alt | ImGuiKey_F4},
    {"Start Measurement", ImGuiKey_F5},
    {"Stop Measurement", ImGuiMod_Shift | ImGuiKey_F5},
    {"Record Trace to File", ImGuiMod_Ctrl | ImGuiKey_R},
    {"Recording Options..."},
    {"Open Recording Folder"},
    {"Setup...", ImGuiMod_Ctrl | ImGuiMod_Alt | ImGuiKey_S},
    {"Reload Interfaces"},
    {"Clear", ImGuiKey_Escape},
    {"Save Trace to File..."},
    {"Export Full Trace..."},
    {"Import Full Trace..."},
    {"Tab", ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_T},
    {"Graph View", ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_G},
    {"Graph View##widget"},
    {"Replay"},
    {"LIN Control"},
    {"Instrument Panel"},
    {"Watch"},
    {"UDS Diagnostics"},
    {"DBC Editor"},
    {"Standalone Graph", ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_B},
    {"Reset Window Layout"},
    {"Dock Floating Windows"},
    {"Conditional Logging..."},
    {"Macros..."},
    {"Find Signal...", ImGuiMod_Ctrl | ImGuiKey_P},
    {"Convert..."},
    {"Get Started"},
    {"About"},
}};

const CommandInfo& info(Command cmd)
{
    return command_info[static_cast<std::size_t>(cmd)];
}

bool enabled(const App& app, Command cmd)
{
    switch (cmd)
    {
    case Command::MeasurementStart:
    case Command::Setup:
        return !app.measuring;
    case Command::MeasurementStop:
        return app.measuring;
    default:
        return true;
    }
}

void run(App& app, Command cmd)
{
    switch (cmd)
    {
    case Command::Exit:
        app.quit = true;
        break;
    case Command::TraceClear:
        trace_clear(app.trace);
        break;
    case Command::Record:
        app.menu.record_armed = !app.menu.record_armed;
        break;
    default:
        break;
    }
    app.menu.pending.set(static_cast<std::size_t>(cmd));
}

void menu_item(App& app, Command cmd)
{
    const CommandInfo& ci = info(cmd);
    const int chord = command_chord(app.menu, cmd);
    const char* shortcut = chord != ImGuiKey_None ? ImGui::GetKeyChordName(chord) : nullptr;
    const bool selected = cmd == Command::Record && app.menu.record_armed;
    if (ImGui::MenuItem(ci.label, shortcut, selected, enabled(app, cmd)))
    {
        run(app, cmd);
    }
}

void poll_shortcuts(App& app)
{
    // Esc (Trace Clear) must not fire while it closes a popup or menu.
    // Escape is also "close this": a popup, the help overlay or a text field take it first, and a
    // loaded file (file view) is never dropped by it, only by the Clear button (an Esc meant for the
    // copy menu cleared an 8 GB view in a GUI test).
    const bool popup_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) || help_overlay_is_open()
                            || ImGui::GetIO().WantTextInput || !app.trace.file.empty() || app.conditional_logging.open;
    // A modal (Setup, Settings, a file dialog) owns the keyboard: F5 behind Setup would start on
    // the old setup, Ctrl+Alt+S behind Settings would replace it.
    const bool modal_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (app.menu.capturing_shortcut || app.macros.capture)
    {
        return; // the key being recorded must not run a command
    }
    for (std::size_t i = 0; i < command_info.size(); ++i)
    {
        const auto cmd = static_cast<Command>(i);
        const ImGuiKeyChord chord = command_chord(app.menu, cmd);
        if (chord == ImGuiKey_None || modal_open || (chord == ImGuiKey_Escape && popup_open) || !enabled(app, cmd))
        {
            continue;
        }
        if (ImGui::Shortcut(chord, ImGuiInputFlags_RouteGlobal))
        {
            run(app, cmd);
        }
    }
}

void draw_menu_bar(App& app)
{
    if (!ImGui::BeginMainMenuBar())
    {
        return;
    }
    theme_logo(ImGui::GetFontSize() * 1.2f);
    if (ImGui::BeginMenu("File"))
    {
        menu_item(app, Command::WorkspaceNew);
        ImGui::Separator();
        menu_item(app, Command::WorkspaceOpen);
        if (ImGui::BeginMenu("Open Recent", !app.menu.recent_files.empty()))
        {
            for (const auto& path : app.menu.recent_files)
            {
                const auto slash = path.find_last_of("/\\");
                ImGui::PushID(path.c_str());
                if (ImGui::MenuItem(slash == std::string::npos ? path.c_str() : path.c_str() + slash + 1))
                {
                    app.menu.recent_path = path;
                    run(app, Command::WorkspaceOpenRecent);
                }
                ImGui::SetItemTooltip("%s", path.c_str());
                ImGui::PopID();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Clear Recent Files"))
            {
                app.menu.recent_files.clear();
            }
            ImGui::EndMenu();
        }
        ImGui::Separator();
        menu_item(app, Command::WorkspaceSave);
        menu_item(app, Command::WorkspaceSaveAs);
        ImGui::Separator();
        menu_item(app, Command::Convert);
        ImGui::Separator();
        menu_item(app, Command::Settings);
        ImGui::Separator();
        menu_item(app, Command::Exit);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Measurement"))
    {
        menu_item(app, Command::MeasurementStart);
        menu_item(app, Command::MeasurementStop);
        ImGui::Separator();
        menu_item(app, Command::Record);
        menu_item(app, Command::RecordingOptions);
        ImGui::Separator();
        menu_item(app, Command::Setup);
        menu_item(app, Command::ReloadInterfaces);
        menu_item(app, Command::ConditionalLogging);
        menu_item(app, Command::Macros);
        if (ImGui::BeginMenu("Driver"))
        {
            ImGui::MenuItem("CANblaster", nullptr, &app.menu.canblaster);
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Trace"))
    {
        menu_item(app, Command::TraceClear);
        ImGui::Separator();
        menu_item(app, Command::TraceSave);
        menu_item(app, Command::TraceExportFull);
        menu_item(app, Command::TraceImportFull);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Window"))
    {
        if (ImGui::BeginMenu("New"))
        {
            for (auto cmd = Command::NewTraceView; cmd <= Command::NewDbcEditor;
                 cmd = static_cast<Command>(static_cast<int>(cmd) + 1))
            {
                // Graph View##widget is the same window as Graph View; Replay and DBC Editor sit one level up
                if (cmd != Command::NewGraphWidget && cmd != Command::NewReplayView && cmd != Command::NewDbcEditor)
                {
                    menu_item(app, cmd);
                }
            }
            ImGui::EndMenu();
        }
        menu_item(app, Command::NewReplayView);
        menu_item(app, Command::NewDbcEditor);
        ImGui::Separator();
        menu_item(app, Command::StandaloneGraph);
        menu_item(app, Command::FindSignal);
        ImGui::Separator();
        menu_item(app, Command::ResetLayout);
        menu_item(app, Command::DockFloating);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help"))
    {
        if (ImGui::MenuItem("Keyboard Shortcuts", "?"))
        {
            help_overlay_open();
        }
        menu_item(app, Command::GetStarted);
        menu_item(app, Command::About);
        ImGui::EndMenu();
    }
    if (draw_menu_status(app, app.status_bar)) // "Connected" + frames/s in the right corner, the update pill
    {
        app.updater.popup = true;
        bool highlight = false;
        if (const std::string label = updater_label(app.updater, highlight); !highlight)
        {
            updater_poll(app, app.updater, true); // "Up to date": check again
        }
    }
    ImGui::EndMainMenuBar();
}

// Start/Stop: theme colours (ThemeButton) with the theme's rounding; disabled they fall back to
// the theme's normal disabled button.
void pill_button(App& app, const char* label, Icon icon, Command cmd, const ThemeButton& c, float border, float px)
{
    const bool on = enabled(app, cmd);
    if (on)
    {
        theme_push_button(c);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(15.0f * px, ImGui::GetStyle().FramePadding.y));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, on ? border : ImGui::GetStyle().FrameBorderSize);
    ImGui::BeginDisabled(!on);
    if (icon_text_button(label, icon))
    {
        run(app, cmd);
    }
    ImGui::EndDisabled();
    ImGui::PopStyleVar(2);
    if (on)
    {
        theme_pop_button();
    }
}

void command_tooltip(const MainMenu& menu, Command cmd)
{
    const CommandInfo& ci = info(cmd);
    const int chord = command_chord(menu, cmd); // the user's binding, not the default
    const char* label = ci.label;
    const auto hidden = std::string_view(label).find("##"); // "Graph View##widget"
    const int len = static_cast<int>(hidden == std::string_view::npos ? std::strlen(label) : hidden);
    if (chord == ImGuiKey_None)
    {
        ImGui::SetItemTooltip("%.*s", len, label);
    }
    else
    {
        ImGui::SetItemTooltip("%.*s (%s)", len, label, ImGui::GetKeyChordName(chord));
    }
}

void draw_record_button(App& app)
{
    const bool armed = app.menu.record_armed;
    if (armed)
    {
        theme_push_button(theme_stop_button()); // armed: the coral Stop style
    }
    command_button(app, Command::Record, Icon::Record, "Record");
    const float left = ImGui::GetItemRectMin().x;
    ImGui::SameLine(0.0f, 0.0f);
    if (ImGui::ArrowButton("##record_menu", ImGuiDir_Down))
    {
        ImGui::OpenPopup("##record_popup");
    }
    ImGui::SetItemTooltip("Recording options");
    if (armed)
    {
        theme_pop_button();
    }
    ImGui::SetNextWindowPos(ImVec2(left, ImGui::GetItemRectMax().y)); // under the button, not at the mouse
    if (ImGui::BeginPopup("##record_popup"))
    {
        menu_item(app, Command::RecordingOptions);
        menu_item(app, Command::RecordingOpenFolder);
        ImGui::EndPopup();
    }
}

// REC line of the recorder, or a hint while recording is armed.
void draw_record_status(const App& app)
{
    const bool armed = app.menu.record_armed;
    const bool status = !app.menu.record_status.empty();
    if (status || armed)
    {
        const char* text = status ? app.menu.record_status.c_str() : "Recording armed, starts with measurement";
        same_line_or_wrap(ImGui::CalcTextSize(text).x);
        ImGui::AlignTextToFramePadding();
        if (status)
        {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(theme_text(ThemeText::rec)), "%s", text);
        }
        else
        {
            ImGui::TextUnformatted(text);
        }
    }
}

constexpr const char* kraken_label = "Release the Kraken";

// same_line_or_wrap() with a wider gap, for the start of a button group.
// A pill's width: icon_text_button with the pill's 15 px side padding.
float pill_width(const char* label, float px)
{
    return icon_text_button_width(label) - ImGui::GetStyle().FramePadding.x * 2.0f + 30.0f * px;
}

void group_gap(float next_width, float gap)
{
    ImGui::SameLine(0.0f, gap);
    if (ImGui::GetContentRegionAvail().x < next_width)
    {
        ImGui::NewLine();
    }
}

// Control bar: workspace | measurement | setup, record, trace, windows. Wraps on narrow windows;
// the bar takes the height its content needed last frame.
void draw_control_bar(App& app)
{
    const float px = ImGui::GetFontSize() / 15.0f; // theme_load_fonts(15 * dpi)
    const ImVec2 pad(8.0f * px, 4.0f * px);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, 5.0f * px));
    constexpr const char* name = "##control_bar";
    const ImGuiWindow* prev = ImGui::FindWindowByName(name);
    // Last frame's cursor extent: ContentSize is only refreshed inside Begin(), one frame later.
    const float used = prev != nullptr ? prev->DC.CursorMaxPos.y - prev->DC.CursorStartPos.y : 0.0f;
    const float content = used > 0.0f ? used : ImGui::GetFrameHeight();
    const float sea = 8.0f * px; // the water strip under the buttons
    const float height = content + pad.y * 2.0f + sea;
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings
                                       | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::BeginViewportSideBar(name, ImGui::GetMainViewport(), ImGuiDir_Up, height, flags))
    {
        // Two layers: the buttons on top (1), the sea drawn after them goes underneath (0).
        ImGui::GetWindowDrawList()->ChannelsSplit(2);
        ImGui::GetWindowDrawList()->ChannelsSetCurrent(1);
        const float group = 20.0f * px; // gap between button groups
        // The Start pill is 8 px taller: centre the normal buttons of its row on it.
        const float dy = 4.0f * px;
        const float row_y = ImGui::GetCursorPosY();
        ImGui::SetCursorPosY(row_y + dy);
        command_button(app, Command::WorkspaceOpen, Icon::DocumentOpen, "Open");
        same_line_or_wrap(command_button_width("Save"));
        command_button(app, Command::WorkspaceSave, Icon::DocumentSave, "Save");
        group_gap(pill_width(kraken_label, px), group);
        if (ImGui::GetCursorPosY() == row_y + dy)
        {
            ImGui::SetCursorPosY(row_y); // the pill stayed on the first row
        }
        // Measurement Start/Stop: taller than every other button (frame padding 9 px instead of 5 px).
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, 9.0f * px));
        pill_button(app, kraken_label, Icon::PlaybackStart, Command::MeasurementStart, theme_kraken_button(), 2.0f * px, px);
        ImGui::PopStyleVar();
        command_tooltip(app.menu, Command::MeasurementStart);
        const float pill_y = ImGui::GetItemRectMin().y - ImGui::GetWindowPos().y + ImGui::GetScrollY();
        same_line_or_wrap(pill_width("Stop", px));
        if (ImGui::GetCursorPosY() == pill_y)
        {
            ImGui::SetCursorPosY(pill_y + dy); // the rest of the row follows Stop's y through SameLine
        }
        pill_button(app, "Stop", Icon::PlaybackStop, Command::MeasurementStop, theme_stop_button(), 1.5f * px, px);
        command_tooltip(app.menu, Command::MeasurementStop);

        const char* setup = "Setup Interface...";
        group_gap(command_button_width(setup), group);
        command_button(app, Command::Setup, Icon::PreferencesSystem, setup);
        same_line_or_wrap(command_button_width("Record") + ImGui::GetFrameHeight());
        draw_record_button(app);
        group_gap(command_button_width("Replay"), group);
        command_button(app, Command::NewReplayView, Icon::Replay, "Replay");
        same_line_or_wrap(command_button_width("DBC Editor"));
        command_button(app, Command::NewDbcEditor, Icon::Database, "DBC Editor");
        same_line_or_wrap(command_button_width("Convert"));
        command_button(app, Command::Convert, Icon::Convert, "Convert");
        group_gap(command_button_width("Get Started"), group);
        command_button(app, Command::GetStarted, Icon::Compass, "Get Started");
        draw_record_status(app);

        // Sea level: the bar floats on water. Translucent water from the crest down to the
        // bottom edge, a long faint swell behind and a sharper crest in front, each the sum of
        // two sines so the waves are irregular.
        const ImVec2 wp = ImGui::GetWindowPos();
        const float x1 = wp.x + ImGui::GetWindowWidth();
        const float bottom = wp.y + ImGui::GetWindowHeight();
        const float level = bottom - sea;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->ChannelsSetCurrent(0);
        const float step = 3.0f * px;
        const auto swell = [&](float x)
        { return level + (std::sin(x / (26.0f * px)) * 1.6f + std::sin(x / (9.0f * px) + 1.0f) * 1.0f) * px; };
        const auto crest = [&](float x)
        { return level + (std::sin(x / (11.0f * px) + 2.0f) * 2.2f + std::sin(x / (31.0f * px)) * 1.2f) * px; };
        const ImDrawListFlags aa = dl->Flags;
        dl->Flags &= ~ImDrawListFlags_AntiAliasedFill; // adjacent quads: AA would show seams
        const ImU32 water = ImGui::GetColorU32(ImGuiCol_CheckMark, 0.22f);
        for (float x = wp.x; x < x1; x += step)
        {
            const float xn = std::min(x + step, x1);
            dl->AddQuadFilled(ImVec2(x, crest(x)), ImVec2(xn, crest(xn)), ImVec2(xn, bottom), ImVec2(x, bottom), water);
        }
        dl->Flags = aa;
        for (float x = wp.x; x <= x1; x += step)
        {
            dl->PathLineTo(ImVec2(x, swell(x)));
        }
        dl->PathStroke(ImGui::GetColorU32(ImGuiCol_CheckMark, 0.35f), ImDrawFlags_None, 1.0f * px);
        for (float x = wp.x; x <= x1; x += step)
        {
            dl->PathLineTo(ImVec2(x, crest(x)));
        }
        dl->PathStroke(ImGui::GetColorU32(ImGuiCol_CheckMark, 0.85f), ImDrawFlags_None, 1.5f * px);
        dl->ChannelsMerge();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

// Help > About: name, version and how fast the app redraws, updated live (T57).
void draw_about(App& app)
{
    constexpr const char* title = "About Kraken Explorer";
    if (menu_take(app.menu, Command::About))
    {
        ImGui::OpenPopup(title);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 44.0f, 0.0f), ImVec2(FLT_MAX, FLT_MAX)); // wide, not tall
    bool open = true; // title-bar X: ImGui closes the modal itself when it clears this
    if (ImGui::BeginPopupModal(title, &open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        const float fps = ImGui::GetIO().Framerate;
        const float font = ImGui::GetFontSize();
        ImGui::Spacing();
        theme_logo(font * 6.0f);
        ImGui::SameLine(0.0f, font * 1.5f);
        ImGui::BeginGroup(); // name and slogan are in the window title already
        ImGui::Text("Version " VERSION_STRING "   \xc2\xb7   %.1f fps (%.2f ms/frame)", fps,
                    fps > 0.0f ? 1000.0f / fps : 0.0f);
        ImGui::TextDisabled("Dear ImGui %s (docking)   \xc2\xb7   ImPlot %s   \xc2\xb7   GLFW / OpenGL 3", IMGUI_VERSION, IMPLOT_VERSION);
        ImGui::Spacing();
        ImGui::TextWrapped("Others chase the peak and float off into the cloud. The Kraken goes to the bottom of things.");
        ImGui::EndGroup();
        ImGui::Spacing();
        ImGui::Separator();
        if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape))
        {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// Help > Get Started and the control bar button: the first steps, doable from the window itself.
void draw_get_started(App& app)
{
    constexpr const char* title = "Get to know Kraken";
    if (menu_take(app.menu, Command::GetStarted))
    {
        ImGui::OpenPopup(title);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool open = true;
    if (ImGui::BeginPopupModal(title, &open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        theme_logo_waving(7.0f * ImGui::GetFontSize()); // the About kraken, waving hello
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.5f * ImGui::GetFontSize());
        ImGui::TextUnformatted("Hi! Three steps to your first frames:");
        // Three steps, one way each; everything else is in the manual and the "?" overlay.
        const auto step = [](int n, const char* text)
        {
            ImGui::Spacing();
            ImGui::Text("%d.  %s", n, text);
        };
        step(1, "Connect a CAN interface. These were found:");
        ImGui::Indent();
        if (app.ifaces.empty())
        {
            ImGui::TextDisabled("None yet. Plug one in, then Measurement > Reload Interfaces.");
        }
        else if (ImGui::BeginTable("##ifaces", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX))
        {
            ImGui::TableSetupColumn("Driver");
            ImGui::TableSetupColumn("Interface");
            ImGui::TableSetupColumn("Bitrate");
            ImGui::TableHeadersRow();
            for (const Iface& iface : app.ifaces)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(iface.ops ? iface.ops->name : "");
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(iface.info.name.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(iface.index < app.can_status.bitrate.size() ? app.can_status.bitrate[iface.index].c_str() : "");
            }
            ImGui::EndTable();
        }
        draw_new_vcan_button(app); // Linux: a virtual interface to try things on; nothing elsewhere
        ImGui::Unindent();
        step(2, "Start listening. Frames show up in the Trace window.");
        ImGui::Indent();
        ImGui::BeginDisabled(!enabled(app, Command::MeasurementStart));
        if (ImGui::Button(kraken_label))
        {
            run(app, Command::MeasurementStart); // taken by app_frame right after the menu, later this frame
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::Unindent();
        step(3, "Drop a .dbc file on the Trace window to see signal names and values.");

        ImGui::Spacing();
        ImGui::Spacing();
        ImGui::TextDisabled("No bus at hand? Try the example:");
        ImGui::SameLine();
        const std::string example = examples_dir() + "/tentacle_sim.py";
        if (ImGui::TextLink("tentacle_sim.py") && script_window_load_file(app.script, example))
        {
            // Its database too, into the network of vcan0 (the simulator's default interface),
            // else the first network, else a database-only one.
            if (app.setup.networks.empty())
            {
                ifaces_default_setup(app.ifaces, app.setup);
            }
            int network = app.setup.networks.empty() ? -1 : 0;
            for (std::size_t n = 0; n < app.setup.networks.size(); ++n)
            {
                for (const SetupInterface& si : app.setup.networks[n].interfaces)
                {
                    network = si.name == "vcan0" ? static_cast<int>(n) : network;
                }
            }
            trace_window_add_databases(app, network, {examples_dir() + "/tentacle.dbc"});
            if (WorkspaceTab* tab = workspace_current(app.workspace))
            {
                ImGui::SetWindowFocus(workspace_window_name(*tab, "Python Script").c_str());
                // One signal straight onto the docked Graph, so something moves at once.
                SignalSearch search;
                signal_search_update(search, app.setup, "");
                const auto signal = std::ranges::find(search.entries, "Tentacle1.Angle", &SignalEntry::label);
                const auto graph = std::ranges::find(tab->graphs, 0u, &GraphState::id);
                if (signal != search.entries.end() && graph != tab->graphs.end() && !graph_has_signal(*graph, app.setup, *signal))
                {
                    graph_add_signal(*graph, app.setup, *signal);
                }
            }
            // And off it goes: the script sends on vcan0 from the embedded interpreter (without a
            // vcan0 its console says so), the measurement receives it. Stop ends both.
            script_window_run(app, app.script);
            if (enabled(app, Command::MeasurementStart))
            {
                run(app, Command::MeasurementStart);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemTooltip("%s\nLoads it and tentacle.dbc, runs it, starts the measurement and graphs Tentacle1.Angle (needs vcan0: New vcan above)", example.c_str());
        ImGui::Spacing();
        ImGui::Separator();
        if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape))
        {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace

bool menu_take(MainMenu& menu, Command cmd) noexcept
{
    const auto i = static_cast<std::size_t>(cmd);
    const bool set = menu.pending.test(i);
    menu.pending.reset(i);
    return set;
}

void command_button(App& app, Command cmd, Icon icon, const char* label)
{
    ImGui::BeginDisabled(!enabled(app, cmd));
    const bool pressed = icon_text_button(label, icon);
    ImGui::EndDisabled();
    command_tooltip(app.menu, cmd);
    if (pressed)
    {
        run(app, cmd);
    }
}

float command_button_width(const char* label)
{
    return icon_text_button_width(label);
}

void menu_add_recent(MainMenu& menu, std::string path)
{
    std::erase(menu.recent_files, path);
    menu.recent_files.insert(menu.recent_files.begin(), std::move(path));
    if (menu.recent_files.size() > max_recent_files)
    {
        menu.recent_files.resize(max_recent_files);
    }
}

const char* command_label(Command cmd) noexcept
{
    return info(cmd).label;
}

int chord_capture()
{
    const ImGuiIO& io = ImGui::GetIO();
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k)
    {
        const auto key = static_cast<ImGuiKey>(k);
        const bool modifier = (key >= ImGuiKey_LeftCtrl && key <= ImGuiKey_RightSuper) || key >= ImGuiKey_ReservedForModCtrl;
        const bool mouse = key >= ImGuiKey_MouseLeft && key <= ImGuiKey_MouseWheelY; // aliased to keys: a click or a wheel tick is no chord
        if (modifier || mouse || !ImGui::IsKeyPressed(key, false))
        {
            continue;
        }
        if (key == ImGuiKey_Escape)
        {
            return chord_capture_cancelled;
        }
        const int mods = (io.KeyCtrl ? ImGuiMod_Ctrl : 0) | (io.KeyShift ? ImGuiMod_Shift : 0)
                         | (io.KeyAlt ? ImGuiMod_Alt : 0) | (io.KeySuper ? ImGuiMod_Super : 0);
        return key == ImGuiKey_Backspace ? ImGuiKey_None : (mods | k);
    }
    return chord_capture_waiting;
}

void menu_run(App& app, Command cmd)
{
    if (enabled(app, cmd))
    {
        run(app, cmd);
    }
}

bool menu_enabled(const App& app, Command cmd)
{
    return enabled(app, cmd);
}

const char* command_shortcut(const MainMenu& menu, Command cmd)
{
    const int chord = command_chord(menu, cmd);
    return chord != ImGuiKey_None ? ImGui::GetKeyChordName(chord) : "";
}

int command_chord(const MainMenu& menu, Command cmd) noexcept
{
    const int user = menu.chords[static_cast<std::size_t>(cmd)];
    return user != chord_default ? user : static_cast<int>(info(cmd).chord);
}

std::string chord_name(int chord)
{
    return chord != ImGuiKey_None ? ImGui::GetKeyChordName(chord) : "None";
}

int chord_parse(std::string_view text)
{
    if (text.empty() || text == "None")
    {
        return ImGuiKey_None;
    }
    int chord = 0;
    for (std::size_t pos = 0; pos <= text.size();)
    {
        const std::size_t plus = text.find('+', pos);
        const std::string_view part = text.substr(pos, plus == std::string_view::npos ? std::string_view::npos : plus - pos);
        const bool last = plus == std::string_view::npos;
        if (!last && part == "Ctrl") { chord |= ImGuiMod_Ctrl; }
        else if (!last && part == "Shift") { chord |= ImGuiMod_Shift; }
        else if (!last && part == "Alt") { chord |= ImGuiMod_Alt; }
        else if (!last && part == "Super") { chord |= ImGuiMod_Super; }
        else if (last)
        {
            for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k)
            {
                if (part == ImGui::GetKeyName(static_cast<ImGuiKey>(k)))
                {
                    return chord | k;
                }
            }
            return -1;
        }
        else
        {
            return -1;
        }
        pos = plus + 1;
    }
    return -1;
}

Command command_by_label(std::string_view label) noexcept
{
    for (std::size_t i = 0; i < command_info.size(); ++i)
    {
        const std::string_view l = command_info[i].label;
        if (l.substr(0, l.find("##")) == label)
        {
            return static_cast<Command>(i);
        }
    }
    return Command::Count;
}

void draw_main_menu(App& app)
{
    poll_shortcuts(app);
    draw_menu_bar(app);
    draw_control_bar(app);
    draw_about(app);
    draw_get_started(app);
}
