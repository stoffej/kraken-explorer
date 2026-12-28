#include "ui/status_bar.h"

#include <algorithm>
#include <format>
#include <string>

#include <imgui.h>
#include <imgui_internal.h> // BeginViewportSideBar

#include "app.h"
#include "ui/theme.h"

namespace
{

enum class Link
{
    kIdle,
    kConnected, // every enabled interface is open and running
    kPartial,   // some are ("k/n up")
    kFailed
};

Link LinkState(const App& app, const LinkCount& link_count)
{
    if (!app.measuring)
    {
        return Link::kIdle;
    }
    return link_count.up == 0 ? Link::kFailed : link_count.up < link_count.total ? Link::kPartial : Link::kConnected;
}

} // namespace

void StatusBarSample(StatusBarState& status_bar, bool measuring, uint64_t frames, std::chrono::steady_clock::time_point now)
{
    const double elapsed_s = std::chrono::duration<double>(now - status_bar.sampled).count();
    if (!measuring || !status_bar.measuring || frames < status_bar.frames)
    {
        // Idle, or the first frame of a measurement: re-base, so no earlier frames count.
        status_bar.rate = 0.0;
        status_bar.measuring = measuring;
    }
    else if (elapsed_s >= 1.0)
    {
        status_bar.rate = static_cast<double>(frames - status_bar.frames) / elapsed_s;
        status_bar.measuring = true;
    }
    else
    {
        return;
    }
    status_bar.frames = frames; // fields one by one: a whole-struct assignment would drop the notice
    status_bar.sampled = now;
}

void StatusBarNotice(StatusBarState& status_bar, std::string text, double seconds)
{
    status_bar.notice = std::move(text);
    status_bar.notice_until = std::chrono::steady_clock::now()
                     + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds));
}

void DrawStatusBar(App& app, StatusBarState& status_bar)
{
    // Frames this app took into its trace (the interfaces of the measurement, TX echoes
    // included), not the kernel counters of every system interface.
    StatusBarSample(status_bar, app.measuring, app.trace.end, std::chrono::steady_clock::now());

    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings
                                       | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse;
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    // One frame-height line plus a pad of 1 px above and below, so the window border does not
    // clip the text's descenders (T42).
    const ImVec2 pad(8.0f * ui_scale, std::max(1.0f, ui_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad);
    const float height = ImGui::GetFrameHeight() + pad.y * 2.0f;
    if (ImGui::BeginViewportSideBar("##status_bar", ImGui::GetMainViewport(), ImGuiDir_Down, height, kFlags))
    {
        const char* text = app.recorder.recording ? "Recording" : app.measuring ? "Measuring" : "Ready";
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        if (!status_bar.notice.empty() && std::chrono::steady_clock::now() < status_bar.notice_until)
        {
            ImGui::SameLine(0.0f, 24.0f * ui_scale);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kWarn)), "%s", status_bar.notice.c_str());
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

bool DrawMenuStatus(const App& app, const StatusBarState& status_bar)
{
    const LinkCount count = IfacesLinkCount(app.ifaces, app.setup);
    const Link link = LinkState(app, count);
    const std::string partial = std::format("{}/{} up", count.up, count.total);
    const char* label = link == Link::kConnected ? "Connected"
                        : link == Link::kPartial ? partial.c_str()
                        : link == Link::kFailed  ? "No interface"
                                                : "Disconnected";
    const std::string rate = std::format("{:.0f} frames/s", status_bar.rate);
    const TriggerState trig = ConditionalLoggingState(app.conditional_logging);
    const ImGuiStyle& style = ImGui::GetStyle();
    const auto pill_w = [&](const char* text) { return ImGui::CalcTextSize(text).x + style.FramePadding.x * 2.0f; };
    bool update_highlight = false;
    const std::string update = UpdaterLabel(app.updater, update_highlight);
    float total_width = pill_w(label) + style.ItemSpacing.x + ImGui::CalcTextSize(rate.c_str()).x + style.ItemSpacing.x * 2.0f;
    if (trig != TriggerState::kOff)
    {
        total_width += pill_w(TriggerStateLabel(trig)) + style.ItemSpacing.x;
    }
    if (!update.empty())
    {
        total_width += pill_w(update.c_str()) + style.ItemSpacing.x;
    }
    float x = ImGui::GetWindowContentRegionMax().x - total_width;
    if (x <= ImGui::GetCursorPosX())
    {
        return false; // window too narrow, the menus win
    }
    // A rounded pill at x: text on background. Returns its width.
    const auto pill = [&](float start_x, const char* text, ImU32 background, ImU32 foreground)
    {
        ImGui::SetCursorPosX(start_x);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const ImVec2 size(pill_w(text), ImGui::GetFrameHeight());
        ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), background, size.y * 0.5f);
        ImGui::PushStyleColor(ImGuiCol_Text, foreground);
        ImGui::SetCursorPosX(start_x + style.FramePadding.x);
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
        return size.x;
    };
    constexpr ImU32 kDarkText = IM_COL32(0x1a, 0x12, 0x02, 255);
    bool clicked = false;
    if (!update.empty())
    {
        // Brass like the Kraken button's rim when there is an update to take, else quiet.
        const ImVec2 update_pos = ImGui::GetCursorScreenPos();
        const float update_width = pill(x, update.c_str(), update_highlight ? ThemeU32(ThemeKrakenButton().border) : ImGui::GetColorU32(ImGuiCol_FrameBg),
                              update_highlight ? kDarkText : ImGui::GetColorU32(ImGuiCol_TextDisabled));
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetWindowPos().x + x - ImGui::GetScrollX(), update_pos.y));
        clicked = ImGui::InvisibleButton("##update", ImVec2(update_width, ImGui::GetFrameHeight()));
        ImGui::SetItemTooltip("%s", update_highlight ? "A new Kraken Explorer release: click to update" : "Click to check again");
        x += update_width + style.ItemSpacing.x;
        ImGui::SameLine(x);
    }
    if (trig != TriggerState::kOff)
    {
        // Conditional logging: brass while armed (waiting), coral once triggered (CSV being written).
        const ImU32 trigger_background = trig == TriggerState::kArmed ? ThemeU32(ThemeKrakenButton().border) : ThemeU32(ThemeStopButton().border);
        x += pill(x, TriggerStateLabel(trig), trigger_background, kDarkText) + style.ItemSpacing.x;
        ImGui::SameLine(x);
    }
    // Pills: teal = all up, brass = partial, coral = none; idle blends into the frame.
    const ImU32 link_background = link == Link::kConnected ? ThemeU32(ThemeKrakenButton().fill)
                     : link == Link::kPartial ? ThemeU32(ThemeKrakenButton().border)
                     : link == Link::kFailed  ? ThemeU32(ThemeStopButton().border)
                                             : ImGui::GetColorU32(ImGuiCol_FrameBg);
    const ImU32 link_foreground = link == Link::kConnected ? ThemeU32(ThemeKrakenButton().text)
                     : link == Link::kIdle    ? ImGui::GetColorU32(ImGuiCol_Text)
                                             : kDarkText;
    const float link_width = pill(x, label, link_background, link_foreground);
    ImGui::SameLine(x + link_width + style.ItemSpacing.x * 2.0f);
    ImGui::TextUnformatted(rate.c_str());
    return clicked;
}
