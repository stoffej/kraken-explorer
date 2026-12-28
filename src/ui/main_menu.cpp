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
constexpr std::array<CommandInfo, static_cast<std::size_t>(Command::kCount)> kCommandInfo = {{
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

const CommandInfo& Info(Command cmd)
{
    return kCommandInfo[static_cast<std::size_t>(cmd)];
}

bool Enabled(const App& app, Command cmd)
{
    switch (cmd)
    {
    case Command::kMeasurementStart:
    case Command::kSetup:
        return !app.measuring;
    case Command::kMeasurementStop:
        return app.measuring;
    default:
        return true;
    }
}

void Run(App& app, Command cmd)
{
    switch (cmd)
    {
    case Command::kExit:
        app.quit = true;
        break;
    case Command::kTraceClear:
        TraceClear(app.trace);
        break;
    case Command::kRecord:
        app.menu.record_armed = !app.menu.record_armed;
        break;
    default:
        break;
    }
    app.menu.pending.set(static_cast<std::size_t>(cmd));
}

void MenuItem(App& app, Command cmd)
{
    const CommandInfo& command_info = Info(cmd);
    const int chord = CommandChord(app.menu, cmd);
    const char* shortcut = chord != ImGuiKey_None ? ImGui::GetKeyChordName(chord) : nullptr;
    const bool selected = cmd == Command::kRecord && app.menu.record_armed;
    if (ImGui::MenuItem(command_info.label, shortcut, selected, Enabled(app, cmd)))
    {
        Run(app, cmd);
    }
}

void PollShortcuts(App& app)
{
    // Esc (Trace Clear) must not fire while it closes a popup or menu.
    // Escape is also "close this": a popup, the help overlay or a text field take it first, and a
    // loaded file (file view) is never dropped by it, only by the Clear button (an Esc meant for the
    // copy menu cleared an 8 GB view in a GUI test).
    const bool popup_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) || HelpOverlayIsOpen()
                            || ImGui::GetIO().WantTextInput || !app.trace.file.empty() || app.conditional_logging.open;
    // A modal (Setup, Settings, a file dialog) owns the keyboard: F5 behind Setup would start on
    // the old setup, Ctrl+Alt+S behind Settings would replace it.
    const bool modal_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (app.menu.capturing_shortcut || app.macros.capture)
    {
        return; // the key being recorded must not run a command
    }
    for (std::size_t i = 0; i < kCommandInfo.size(); ++i)
    {
        const auto cmd = static_cast<Command>(i);
        const ImGuiKeyChord chord = CommandChord(app.menu, cmd);
        if (chord == ImGuiKey_None || modal_open || (chord == ImGuiKey_Escape && popup_open) || !Enabled(app, cmd))
        {
            continue;
        }
        if (ImGui::Shortcut(chord, ImGuiInputFlags_RouteGlobal))
        {
            Run(app, cmd);
        }
    }
}

void DrawMenuBar(App& app)
{
    if (!ImGui::BeginMainMenuBar())
    {
        return;
    }
    ThemeLogo(ImGui::GetFontSize() * 1.2f);
    if (ImGui::BeginMenu("File"))
    {
        MenuItem(app, Command::kWorkspaceNew);
        ImGui::Separator();
        MenuItem(app, Command::kWorkspaceOpen);
        if (ImGui::BeginMenu("Open Recent", !app.menu.recent_files.empty()))
        {
            for (const auto& path : app.menu.recent_files)
            {
                const auto slash = path.find_last_of("/\\");
                ImGui::PushID(path.c_str());
                if (ImGui::MenuItem(slash == std::string::npos ? path.c_str() : path.c_str() + slash + 1))
                {
                    app.menu.recent_path = path;
                    Run(app, Command::kWorkspaceOpenRecent);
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
        MenuItem(app, Command::kWorkspaceSave);
        MenuItem(app, Command::kWorkspaceSaveAs);
        ImGui::Separator();
        MenuItem(app, Command::kConvert);
        ImGui::Separator();
        MenuItem(app, Command::kSettings);
        ImGui::Separator();
        MenuItem(app, Command::kExit);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Measurement"))
    {
        MenuItem(app, Command::kMeasurementStart);
        MenuItem(app, Command::kMeasurementStop);
        ImGui::Separator();
        MenuItem(app, Command::kRecord);
        MenuItem(app, Command::kRecordingOptions);
        ImGui::Separator();
        MenuItem(app, Command::kSetup);
        MenuItem(app, Command::kReloadInterfaces);
        MenuItem(app, Command::kConditionalLogging);
        MenuItem(app, Command::kMacros);
        if (ImGui::BeginMenu("Driver"))
        {
            ImGui::MenuItem("CANblaster", nullptr, &app.menu.canblaster);
            ImGui::EndMenu();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Trace"))
    {
        MenuItem(app, Command::kTraceClear);
        ImGui::Separator();
        MenuItem(app, Command::kTraceSave);
        MenuItem(app, Command::kTraceExportFull);
        MenuItem(app, Command::kTraceImportFull);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Window"))
    {
        if (ImGui::BeginMenu("New"))
        {
            for (auto cmd = Command::kNewTraceView; cmd <= Command::kNewDbcEditor;
                 cmd = static_cast<Command>(static_cast<int>(cmd) + 1))
            {
                // Graph View##widget is the same window as Graph View; Replay and DBC Editor sit one level up
                if (cmd != Command::kNewGraphWidget && cmd != Command::kNewReplayView && cmd != Command::kNewDbcEditor)
                {
                    MenuItem(app, cmd);
                }
            }
            ImGui::EndMenu();
        }
        MenuItem(app, Command::kNewReplayView);
        MenuItem(app, Command::kNewDbcEditor);
        ImGui::Separator();
        MenuItem(app, Command::kStandaloneGraph);
        MenuItem(app, Command::kFindSignal);
        ImGui::Separator();
        MenuItem(app, Command::kResetLayout);
        MenuItem(app, Command::kDockFloating);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help"))
    {
        if (ImGui::MenuItem("Keyboard Shortcuts", "?"))
        {
            HelpOverlayOpen();
        }
        MenuItem(app, Command::kGetStarted);
        MenuItem(app, Command::kAbout);
        ImGui::EndMenu();
    }
    if (DrawMenuStatus(app, app.status_bar)) // "Connected" + frames/s in the right corner, the update pill
    {
        app.updater.popup = true;
        bool highlight = false;
        if (const std::string label = UpdaterLabel(app.updater, highlight); !highlight)
        {
            UpdaterPoll(app, app.updater, true); // "Up to date": check again
        }
    }
    ImGui::EndMainMenuBar();
}

// Start/Stop: theme colours (ThemeButton) with the theme's rounding; disabled they fall back to
// the theme's normal disabled button.
void PillButton(App& app, const char* label, Icon icon, Command cmd, const ThemeButton& theme_button, float border, float ui_scale)
{
    const bool enabled = Enabled(app, cmd);
    if (enabled)
    {
        ThemePushButton(theme_button);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(15.0f * ui_scale, ImGui::GetStyle().FramePadding.y));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, enabled ? border : ImGui::GetStyle().FrameBorderSize);
    ImGui::BeginDisabled(!enabled);
    if (IconTextButton(label, icon))
    {
        Run(app, cmd);
    }
    ImGui::EndDisabled();
    ImGui::PopStyleVar(2);
    if (enabled)
    {
        ThemePopButton();
    }
}

void CommandTooltip(const MainMenu& menu, Command cmd)
{
    const CommandInfo& command_info = Info(cmd);
    const int chord = CommandChord(menu, cmd); // the user's binding, not the default
    const char* label = command_info.label;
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

void DrawRecordButton(App& app)
{
    const bool armed = app.menu.record_armed;
    if (armed)
    {
        ThemePushButton(ThemeStopButton()); // armed: the coral Stop style
    }
    CommandButton(app, Command::kRecord, Icon::kRecord, "Record");
    const float left = ImGui::GetItemRectMin().x;
    ImGui::SameLine(0.0f, 0.0f);
    if (ImGui::ArrowButton("##record_menu", ImGuiDir_Down))
    {
        ImGui::OpenPopup("##record_popup");
    }
    ImGui::SetItemTooltip("Recording options");
    if (armed)
    {
        ThemePopButton();
    }
    ImGui::SetNextWindowPos(ImVec2(left, ImGui::GetItemRectMax().y)); // under the button, not at the mouse
    if (ImGui::BeginPopup("##record_popup"))
    {
        MenuItem(app, Command::kRecordingOptions);
        MenuItem(app, Command::kRecordingOpenFolder);
        ImGui::EndPopup();
    }
}

// REC line of the recorder, or a hint while recording is armed.
void DrawRecordStatus(const App& app)
{
    const bool armed = app.menu.record_armed;
    const bool status = !app.menu.record_status.empty();
    if (status || armed)
    {
        const char* text = status ? app.menu.record_status.c_str() : "Recording armed, starts with measurement";
        SameLineOrWrap(ImGui::CalcTextSize(text).x);
        ImGui::AlignTextToFramePadding();
        if (status)
        {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kRec)), "%s", text);
        }
        else
        {
            ImGui::TextUnformatted(text);
        }
    }
}

constexpr const char* kKrakenLabel = "Release the Kraken";

// SameLineOrWrap() with a wider gap, for the start of a button group.
// A pill's width: IconTextButton with the pill's 15 px side padding.
float PillWidth(const char* label, float ui_scale)
{
    return IconTextButtonWidth(label) - ImGui::GetStyle().FramePadding.x * 2.0f + 30.0f * ui_scale;
}

void GroupGap(float next_width, float gap)
{
    ImGui::SameLine(0.0f, gap);
    if (ImGui::GetContentRegionAvail().x < next_width)
    {
        ImGui::NewLine();
    }
}

// Control bar: workspace | measurement | setup, record, trace, windows. Wraps on narrow windows;
// the bar takes the height its content needed last frame.
void DrawControlBar(App& app)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f; // ThemeLoadFonts(15 * dpi)
    const ImVec2 pad(8.0f * ui_scale, 4.0f * ui_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, 5.0f * ui_scale));
    constexpr const char* kName = "##control_bar";
    const ImGuiWindow* prev = ImGui::FindWindowByName(kName);
    // Last frame's cursor extent: ContentSize is only refreshed inside Begin(), one frame later.
    const float used = prev != nullptr ? prev->DC.CursorMaxPos.y - prev->DC.CursorStartPos.y : 0.0f;
    const float content = used > 0.0f ? used : ImGui::GetFrameHeight();
    const float sea = 8.0f * ui_scale; // the water strip under the buttons
    const float height = content + pad.y * 2.0f + sea;
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings
                                       | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::BeginViewportSideBar(kName, ImGui::GetMainViewport(), ImGuiDir_Up, height, kFlags))
    {
        // Two layers: the buttons on top (1), the sea drawn after them goes underneath (0).
        ImGui::GetWindowDrawList()->ChannelsSplit(2);
        ImGui::GetWindowDrawList()->ChannelsSetCurrent(1);
        const float group = 20.0f * ui_scale; // gap between button groups
        // The Start pill is 8 px taller: centre the normal buttons of its row on it.
        const float button_offset_y = 4.0f * ui_scale;
        const float row_y = ImGui::GetCursorPosY();
        ImGui::SetCursorPosY(row_y + button_offset_y);
        CommandButton(app, Command::kWorkspaceOpen, Icon::kDocumentOpen, "Open");
        SameLineOrWrap(CommandButtonWidth("Save"));
        CommandButton(app, Command::kWorkspaceSave, Icon::kDocumentSave, "Save");
        GroupGap(PillWidth(kKrakenLabel, ui_scale), group);
        if (ImGui::GetCursorPosY() == row_y + button_offset_y)
        {
            ImGui::SetCursorPosY(row_y); // the pill stayed on the first row
        }
        // Measurement Start/Stop: taller than every other button (frame padding 9 px instead of 5 px).
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, 9.0f * ui_scale));
        PillButton(app, kKrakenLabel, Icon::kPlaybackStart, Command::kMeasurementStart, ThemeKrakenButton(), 2.0f * ui_scale, ui_scale);
        ImGui::PopStyleVar();
        CommandTooltip(app.menu, Command::kMeasurementStart);
        const float pill_y = ImGui::GetItemRectMin().y - ImGui::GetWindowPos().y + ImGui::GetScrollY();
        SameLineOrWrap(PillWidth("Stop", ui_scale));
        if (ImGui::GetCursorPosY() == pill_y)
        {
            ImGui::SetCursorPosY(pill_y + button_offset_y); // the rest of the row follows Stop's y through SameLine
        }
        PillButton(app, "Stop", Icon::kPlaybackStop, Command::kMeasurementStop, ThemeStopButton(), 1.5f * ui_scale, ui_scale);
        CommandTooltip(app.menu, Command::kMeasurementStop);

        const char* setup = "Setup Interface...";
        GroupGap(CommandButtonWidth(setup), group);
        CommandButton(app, Command::kSetup, Icon::kPreferencesSystem, setup);
        SameLineOrWrap(CommandButtonWidth("Record") + ImGui::GetFrameHeight());
        DrawRecordButton(app);
        GroupGap(CommandButtonWidth("Replay"), group);
        CommandButton(app, Command::kNewReplayView, Icon::kReplay, "Replay");
        SameLineOrWrap(CommandButtonWidth("DBC Editor"));
        CommandButton(app, Command::kNewDbcEditor, Icon::kDatabase, "DBC Editor");
        SameLineOrWrap(CommandButtonWidth("Convert"));
        CommandButton(app, Command::kConvert, Icon::kConvert, "Convert");
        GroupGap(CommandButtonWidth("Get Started"), group);
        CommandButton(app, Command::kGetStarted, Icon::kCompass, "Get Started");
        DrawRecordStatus(app);

        // Sea level: the bar floats on water. Translucent water from the crest down to the
        // bottom edge, a long faint swell behind and a sharper crest in front, each the sum of
        // two sines so the waves are irregular.
        const ImVec2 window_pos = ImGui::GetWindowPos();
        const float end_x = window_pos.x + ImGui::GetWindowWidth();
        const float bottom = window_pos.y + ImGui::GetWindowHeight();
        const float level = bottom - sea;
        ImDrawList* draw_list = ImGui::GetWindowDrawList();
        draw_list->ChannelsSetCurrent(0);
        const float step = 3.0f * ui_scale;
        const auto swell = [&](float x)
        { return level + (std::sin(x / (26.0f * ui_scale)) * 1.6f + std::sin(x / (9.0f * ui_scale) + 1.0f) * 1.0f) * ui_scale; };
        const auto crest = [&](float x)
        { return level + (std::sin(x / (11.0f * ui_scale) + 2.0f) * 2.2f + std::sin(x / (31.0f * ui_scale)) * 1.2f) * ui_scale; };
        const ImDrawListFlags saved_flags = draw_list->Flags;
        draw_list->Flags &= ~ImDrawListFlags_AntiAliasedFill; // adjacent quads: AA would show seams
        const ImU32 water = ImGui::GetColorU32(ImGuiCol_CheckMark, 0.22f);
        for (float x = window_pos.x; x < end_x; x += step)
        {
            const float next_x = std::min(x + step, end_x);
            draw_list->AddQuadFilled(ImVec2(x, crest(x)), ImVec2(next_x, crest(next_x)), ImVec2(next_x, bottom), ImVec2(x, bottom), water);
        }
        draw_list->Flags = saved_flags;
        for (float x = window_pos.x; x <= end_x; x += step)
        {
            draw_list->PathLineTo(ImVec2(x, swell(x)));
        }
        draw_list->PathStroke(ImGui::GetColorU32(ImGuiCol_CheckMark, 0.35f), ImDrawFlags_None, 1.0f * ui_scale);
        for (float x = window_pos.x; x <= end_x; x += step)
        {
            draw_list->PathLineTo(ImVec2(x, crest(x)));
        }
        draw_list->PathStroke(ImGui::GetColorU32(ImGuiCol_CheckMark, 0.85f), ImDrawFlags_None, 1.5f * ui_scale);
        draw_list->ChannelsMerge();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

// Help > About: name, version and how fast the app redraws, updated live (T57).
void DrawAbout(App& app)
{
    constexpr const char* kTitle = "About Kraken Explorer";
    if (MenuTake(app.menu, Command::kAbout))
    {
        ImGui::OpenPopup(kTitle);
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 44.0f, 0.0f), ImVec2(FLT_MAX, FLT_MAX)); // wide, not tall
    bool open = true; // title-bar X: ImGui closes the modal itself when it clears this
    if (ImGui::BeginPopupModal(kTitle, &open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        const float fps = ImGui::GetIO().Framerate;
        const float font = ImGui::GetFontSize();
        ImGui::Spacing();
        ThemeLogo(font * 6.0f);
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

// The Get Started example: tentacle_sim.py sends on vcan0 from the embedded interpreter, its DBC
// goes onto vcan0's network, one signal onto the docked Graph, and the measurement starts. Returns
// why it cannot run, "" when it runs. It changes nothing until it knows it can run, and puts the
// DBC only where vcan0 is, never on a real bus.
std::string RunTentacleExample(App& app, const std::string& example)
{
    const auto vcan0 = std::ranges::find_if(app.ifaces, [](const Iface& iface) { return iface.info.name == "vcan0" && iface.info.up; });
    if (vcan0 == app.ifaces.end())
    {
        return "It needs vcan0: click New vcan above first.";
    }
    if (app.measuring)
    {
        return "Stop the measurement first.";
    }
    if (app.python.running)
    {
        return "A script is running: stop it in the Python Script window first.";
    }
    if (!ScriptWindowCodeSaved(app.script))
    {
        return "The Python Script window has unsaved code: save or clear it first.";
    }

    // vcan0's network, enabled; a network of its own when no network has it.
    AppEnsureDefaultSetup(app);
    int network = -1;
    for (std::size_t n = 0; n < app.setup.networks.size(); ++n)
    {
        for (SetupInterface& setup_interface : app.setup.networks[n].interfaces)
        {
            if (setup_interface.name == "vcan0")
            {
                setup_interface.enabled = true;
                network = static_cast<int>(n);
            }
        }
    }
    if (network < 0)
    {
        app.setup.networks.push_back({.name = "Tentacle example",
                                      .interfaces = {{.driver = vcan0->ops->name, .name = "vcan0", .bus_type = vcan0->info.bus_type}}});
        SetupRebuildCache(app.setup);
        network = static_cast<int>(app.setup.networks.size()) - 1;
    }
    TraceWindowAddDatabases(app, network, {ExamplesDir() + "/tentacle.dbc"});
    if (WorkspaceTab* tab = WorkspaceCurrent(app.workspace))
    {
        // One signal straight onto the docked Graph, so something moves at once.
        SignalSearch search;
        SignalSearchUpdate(search, app.setup, "");
        const auto signal = std::ranges::find(search.entries, "Tentacle1.Angle", &SignalEntry::label);
        const auto graph = std::ranges::find(tab->graphs, 0u, &GraphState::id);
        if (signal != search.entries.end() && graph != tab->graphs.end() && !GraphHasSignal(*graph, app.setup, *signal))
        {
            GraphAddSignal(*graph, app.setup, *signal);
        }
    }

    // Listen first: the simulator only runs when something receives it (Stop ends both).
    AppMeasurementStart(app);
    if (!app.measuring)
    {
        return ""; // the measurement error dialog says why
    }
    if (!ScriptWindowLoadFile(app.script, example))
    {
        return "Cannot read " + example;
    }
    if (WorkspaceTab* tab = WorkspaceCurrent(app.workspace))
    {
        ImGui::SetWindowFocus(WorkspaceWindowName(*tab, "Python Script").c_str());
    }
    ScriptWindowRun(app, app.script);
    return "";
}

// Help > Get Started and the control bar button: the first steps, doable from the window itself.
void DrawGetStarted(App& app)
{
    constexpr const char* kTitle = "Get to know Kraken";
    if (MenuTake(app.menu, Command::kGetStarted))
    {
        ImGui::OpenPopup(kTitle);
        app.menu.example_problem.clear();
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool open = true;
    if (ImGui::BeginPopupModal(kTitle, &open, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ThemeLogoWaving(7.0f * ImGui::GetFontSize()); // the About kraken, waving hello
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.5f * ImGui::GetFontSize());
        ImGui::TextUnformatted("Hi! Three steps to your first frames:");
        // Three steps, one way each; everything else is in the manual and the "?" overlay.
        const auto step = [](int number, const char* text)
        {
            ImGui::Spacing();
            ImGui::Text("%d.  %s", number, text);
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
        DrawNewVcanButton(app); // Linux: a virtual interface to try things on; nothing elsewhere
        ImGui::Unindent();
        step(2, "Start listening. Frames show up in the Trace window.");
        ImGui::Indent();
        ImGui::BeginDisabled(!Enabled(app, Command::kMeasurementStart));
        if (ImGui::Button(kKrakenLabel))
        {
            Run(app, Command::kMeasurementStart); // taken by AppFrame right after the menu, later this frame
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::Unindent();
        step(3, "Drop a .dbc file on the Trace window to see signal names and values.");

        ImGui::Spacing();
        ImGui::Spacing();
        ImGui::TextDisabled("No bus at hand? Try the example:");
        ImGui::SameLine();
        const std::string example = ExamplesDir() + "/tentacle_sim.py";
        if (ImGui::TextLink("tentacle_sim.py"))
        {
            app.menu.example_problem = RunTentacleExample(app, example);
            if (app.menu.example_problem.empty())
            {
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SetItemTooltip("%s\nLoads it and tentacle.dbc, runs it, starts the measurement and graphs Tentacle1.Angle (needs vcan0: New vcan above)", example.c_str());
        if (!app.menu.example_problem.empty())
        {
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kError)), "%s", app.menu.example_problem.c_str());
        }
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

bool MenuTake(MainMenu& menu, Command cmd) noexcept
{
    const auto i = static_cast<std::size_t>(cmd);
    const bool set = menu.pending.test(i);
    menu.pending.reset(i);
    return set;
}

void CommandButton(App& app, Command cmd, Icon icon, const char* label)
{
    ImGui::BeginDisabled(!Enabled(app, cmd));
    const bool pressed = IconTextButton(label, icon);
    ImGui::EndDisabled();
    CommandTooltip(app.menu, cmd);
    if (pressed)
    {
        Run(app, cmd);
    }
}

float CommandButtonWidth(const char* label)
{
    return IconTextButtonWidth(label);
}

void MenuAddRecent(MainMenu& menu, std::string path)
{
    std::erase(menu.recent_files, path);
    menu.recent_files.insert(menu.recent_files.begin(), std::move(path));
    if (menu.recent_files.size() > kMaxRecentFiles)
    {
        menu.recent_files.resize(kMaxRecentFiles);
    }
}

const char* CommandLabel(Command cmd) noexcept
{
    return Info(cmd).label;
}

int ChordCapture()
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
            return kChordCaptureCancelled;
        }
        const int mods = (io.KeyCtrl ? ImGuiMod_Ctrl : 0) | (io.KeyShift ? ImGuiMod_Shift : 0)
                         | (io.KeyAlt ? ImGuiMod_Alt : 0) | (io.KeySuper ? ImGuiMod_Super : 0);
        return key == ImGuiKey_Backspace ? ImGuiKey_None : (mods | k);
    }
    return kChordCaptureWaiting;
}

void MenuRun(App& app, Command cmd)
{
    if (Enabled(app, cmd))
    {
        Run(app, cmd);
    }
}

bool MenuEnabled(const App& app, Command cmd)
{
    return Enabled(app, cmd);
}

const char* CommandShortcut(const MainMenu& menu, Command cmd)
{
    const int chord = CommandChord(menu, cmd);
    return chord != ImGuiKey_None ? ImGui::GetKeyChordName(chord) : "";
}

int CommandChord(const MainMenu& menu, Command cmd) noexcept
{
    const int user = menu.chords[static_cast<std::size_t>(cmd)];
    return user != kChordDefault ? user : static_cast<int>(Info(cmd).chord);
}

std::string ChordName(int chord)
{
    return chord != ImGuiKey_None ? ImGui::GetKeyChordName(chord) : "None";
}

int ChordParse(std::string_view text)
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

Command CommandByLabel(std::string_view label) noexcept
{
    for (std::size_t i = 0; i < kCommandInfo.size(); ++i)
    {
        const std::string_view entry_label = kCommandInfo[i].label;
        if (entry_label.substr(0, entry_label.find("##")) == label)
        {
            return static_cast<Command>(i);
        }
    }
    return Command::kCount;
}

void DrawMainMenu(App& app)
{
    PollShortcuts(app);
    DrawMenuBar(app);
    DrawControlBar(app);
    DrawAbout(app);
    DrawGetStarted(app);
}
