#include "ui/tx_generator.h"

#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <format>
#include <functional>
#include <iterator>
#include <optional>
#include <random>
#include <span>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <pugixml.hpp>

#include "app.h"
#include "core/fuzzy.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/text.h"
#include "db/model/can_db.h"
#include "decoders/decoders.h" // J1939Pgn
#include "ui/bit_matrix.h"
#include "ui/icons.h"
#include "ui/raw_tx.h"
#include "ui/theme.h"
#include "ui/vim_nav.h"

namespace
{

using TxClock = std::chrono::steady_clock;
constexpr std::chrono::seconds kMaxRxAge{1};

[[nodiscard]] std::string IfaceLabel(const std::deque<Iface>& ifaces, uint16_t index)
{
    return index < ifaces.size() ? ifaces[index].info.name : std::format("#{}", index);
}

// Caller holds gen.mutex. Starting needs a running measurement and a timed trigger (a Manual row
// only sends on its Send button); stopping always works.
void SetEnabled(TxGenerator& gen, TxCyclic& row, bool enabled, bool measuring)
{
    if (enabled && (!measuring || row.trigger == TxTrigger::kManual))
    {
        return;
    }
    if (enabled && !row.enabled)
    {
        row.next_due = {}; // fresh schedule, first frame at once
        row.pending = false;
    }
    row.enabled = enabled;
    gen.changed = true;
}

// Caller holds gen.mutex. A shorter cycle takes effect now, not after the old deadline.
void SetInterval(TxGenerator& gen, TxCyclic& row, int interval_ms)
{
    row.interval_ms = std::clamp(interval_ms, 1, 60000); // as the Interval field under the table
    const auto latest = TxClock::now() + std::chrono::milliseconds(row.interval_ms);
    if (row.next_due > latest)
    {
        row.next_due = latest;
    }
    gen.changed = true;
}

void SendOnce(App& app, const TxCyclic& row)
{
    if (row.msg.iface >= app.ifaces.size() || !IfaceSend(app.ifaces[row.msg.iface], row.msg))
    {
        LogError(std::format("TxGenerator: Interface {} is not open.", IfaceLabel(app.ifaces, row.msg.iface)));
    }
}

// The row's ▶/■ (and Space on it): applies to the whole selection when the row is part of it.
void ToggleRun(TxGenerator& gen, TxCyclic& row, bool measuring)
{
    const bool target = !row.enabled;
    if (row.selected)
    {
        for (TxCyclic& tx_cyclic : gen.rows)
        {
            if (tx_cyclic.selected)
            {
                SetEnabled(gen, tx_cyclic, target, measuring);
            }
        }
    }
    else
    {
        SetEnabled(gen, row, target, measuring);
    }
}

[[nodiscard]] bool EnterPressed()
{
    return ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
}

// Rows an action applies to: the selected ones, else the current one.
template <class F>
void ForTargets(TxGenerator& gen, F&& f)
{
    bool any = false;
    for (TxCyclic& row : gen.rows)
    {
        if (row.selected)
        {
            f(row);
            any = true;
        }
    }
    if (!any && gen.current >= 0 && gen.current < static_cast<int>(gen.rows.size()))
    {
        f(gen.rows[static_cast<std::size_t>(gen.current)]);
    }
}

// A button in a theme_*_button() style; disabled (on == false) it is the theme's normal disabled button.
bool ThemedButton(const char* label, const ThemeButton& theme_button, bool enabled = true)
{
    if (!enabled)
    {
        return ImGui::Button(label);
    }
    ThemePushButton(theme_button);
    const bool pressed = ImGui::Button(label);
    ThemePopButton();
    return pressed;
}

// Outlined ▶ (Kraken style, start) / ■ (Stop style) toggle, filled on hover like the Qt buttons.
bool StatusButton(bool running)
{
    const float height = ImGui::GetFrameHeight();
    const ImVec2 size(height * 1.6f, height);
    const ImVec2 top_left = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##status", size);
    const bool hovered = ImGui::IsItemHovered(); // false while disabled
    const ThemeButton theme_button = running ? ThemeStopButton() : ThemeKrakenButton();
    const auto col = [alpha = ImGui::GetStyle().Alpha](unsigned hex)
    {
        ImVec4 color = ImGui::ColorConvertU32ToFloat4(ThemeU32(hex));
        color.w = alpha;
        return ImGui::ColorConvertFloat4ToU32(color);
    };
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const ImVec2 bottom_right(top_left.x + size.x, top_left.y + size.y);
    const float rounding = ImGui::GetStyle().FrameRounding;
    if (hovered)
    {
        draw_list->AddRectFilled(top_left, bottom_right, col(theme_button.hover), rounding);
    }
    draw_list->AddRect(top_left, bottom_right, col(theme_button.border), rounding);
    const ImU32 glyph = col(hovered ? theme_button.text : theme_button.border);
    const ImVec2 center((top_left.x + bottom_right.x) * 0.5f, (top_left.y + bottom_right.y) * 0.5f);
    const float radius = height * 0.22f;
    if (running)
    {
        draw_list->AddRectFilled(ImVec2(center.x - radius, center.y - radius), ImVec2(center.x + radius, center.y + radius), glyph);
    }
    else
    {
        draw_list->AddTriangleFilled(ImVec2(center.x - radius, center.y - radius * 1.15f), ImVec2(center.x - radius, center.y + radius * 1.15f), ImVec2(center.x + radius * 1.2f, center.y), glyph);
    }
    ImGui::SetItemTooltip(running ? "Stop" : "Start");
    return pressed;
}

constexpr const char* kTriggerNames[] = {"Cyclic", "Manual", "On receive"};

// One signal's physical value: a combo for value tables and multiplexers, else an input
// clamped to the DBC range. Encodes into msg only when the value changes.
void DrawSignalValue(const CanDbMessage& db, const CanDbSignal& sig, BusMessage& msg)
{
    const uint64_t raw = CanSignalExtractRaw(sig, msg);
    char buf[32];
    const auto fmt = [&buf](uint64_t number)
    {
        *std::format_to_n(buf, sizeof(buf) - 1, "{}", number).out = '\0';
        return buf;
    };
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (!sig.value_table.empty())
    {
        const auto it = sig.value_table.find(raw);
        if (ImGui::BeginCombo("##v", it != sig.value_table.end() ? it->second.c_str() : fmt(raw)))
        {
            for (const auto& [value, name] : sig.value_table)
            {
                if (ImGui::Selectable(name.c_str(), value == raw) && value != raw)
                {
                    CanSignalInjectRaw(sig, msg, value);
                }
            }
            ImGui::EndCombo();
        }
        return;
    }
    if (sig.is_muxer)
    {
        if (ImGui::BeginCombo("##v", fmt(raw)))
        {
            for (auto s = db.signals.begin(); s != db.signals.end(); ++s)
            {
                const bool first = s->is_muxed && std::none_of(db.signals.begin(), s, [&](const CanDbSignal& signal)
                                                                { return signal.is_muxed && signal.mux_value == s->mux_value; });
                if (first && ImGui::Selectable(fmt(s->mux_value), s->mux_value == raw) && s->mux_value != raw)
                {
                    CanSignalInjectRaw(sig, msg, s->mux_value);
                }
            }
            ImGui::EndCombo();
        }
        return;
    }
    double value = CanSignalRawToPhysical(sig, raw);
    if (ImGui::InputDouble("##v", &value, 0.0, 0.0, "%g"))
    {
        TxSignalSet(sig, msg, value);
    }
}

// Expanded row: OnReceive settings and the signals of the DBC message (only the ones the
// current multiplexer value selects).
void DrawRowDetails(App& app, TxGenerator& gen, TxCyclic& row)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    if (row.trigger == TxTrigger::kOnReceive)
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("On");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.0f * ui_scale);
        gen.rx_dirty |= DrawIfaceCombo("##rx_iface", app, row.rx_iface);
        SameLineOrWrap(90.0f * ui_scale);
        ImGui::SetNextItemWidth(90.0f * ui_scale);
        if (ImGui::InputScalar("##rx_id", ImGuiDataType_U32, &row.rx_id, nullptr, nullptr, "%03X",
                               ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsUppercase))
        {
            row.rx_id &= row.rx_extended ? kCanIdMaskExtended : kCanIdMaskStandard;
            gen.rx_dirty = true;
        }
        ImGui::SetItemTooltip("Received ID (hex)");
        ImGui::SameLine();
        if (ImGui::Checkbox("Ext", &row.rx_extended))
        {
            row.rx_id &= row.rx_extended ? kCanIdMaskExtended : kCanIdMaskStandard;
            gen.rx_dirty = true;
        }
        SameLineOrWrap(ImGui::CalcTextSize("Delay (ms)").x + 90.0f * ui_scale);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Delay (ms)");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90.0f * ui_scale);
        if (ImGui::InputInt("##delay", &row.delay_ms, 0))
        {
            row.delay_ms = std::clamp(row.delay_ms, 0, 600000);
        }
    }
    if (row.db == nullptr || row.db->signals.empty())
    {
        ImGui::TextDisabled("No DBC signals: edit the bytes in Message View (double-click the row).");
        return;
    }
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##signals", 3, kFlags))
    {
        ImGui::TableSetupColumn("Signal", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Unit", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        int i = 0;
        for (const CanDbSignal& sig : row.db->signals)
        {
            ++i;
            if (!CanSignalPresent(*row.db, sig, row.msg)) // inactive mux branch, or beyond the DLC
            {
                continue;
            }
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(sig.name.c_str());
            if (!sig.comment.empty())
            {
                ImGui::SetItemTooltip("%s", sig.comment.c_str());
            }
            ImGui::TableNextColumn();
            DrawSignalValue(*row.db, sig, row.msg);
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(sig.unit.c_str());
            VimYankTableRow({{.label = "Signal", .text = sig.name},
                                {.label = "Value", .text = CanSignalFormat(sig, CanSignalExtractPhysical(sig, row.msg))},
                                {.label = "Unit", .text = sig.unit}});
            ImGui::PopID();
        }
        VimYankEndTable();
    }
}

TxCyclic RowFromDb(const TxGenerator& gen, const CanDbMessage& db)
{
    TxCyclic row{.name = db.name, .db = &db};
    row.msg.id = db.raw_id & kCanIdMaskExtended;
    row.msg.flags = (db.raw_id & 0x80000000u) != 0 ? bus_flag::kExtended : 0;
    SetLength(row.msg, db.dlc);
    if (row.msg.len > 8)
    {
        row.msg.flags |= bus_flag::kFd;
    }
    row.msg.iface = gen.iface;
    TxApplyJ1939Sa(gen, row.msg); // J1939: the SA seen on the bus, not the DBC placeholder
    return row;
}

void DrawAvailable(App& app, TxGenerator& gen)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
    ImGui::SeparatorText("Available Messages (DBC)");

    // DBC messages of the networks that use the selected interface; when none does (no interface
    // yet, or a DBC in a network without interfaces) every network's, so there is something to
    // add and edit in Message View.
    const auto uses_iface = [&](const SetupNetwork& net)
    {
        return std::ranges::any_of(net.interfaces, [&](const SetupInterface& setup_interface)
                                   { return IfacesFind(app.ifaces, setup_interface.driver, setup_interface.name) == gen.iface; });
    };
    const bool any_network = std::ranges::any_of(app.setup.networks, uses_iface);
    std::vector<const CanDbMessage*> messages;
    for (const SetupNetwork& net : app.setup.networks)
    {
        if (any_network && !uses_iface(net))
        {
            continue;
        }
        for (const auto& db : net.can_dbs)
        {
            for (const auto& [raw_id, msg] : db->messages)
            {
                messages.push_back(&msg);
            }
        }
    }
    std::erase_if(gen.avail_selected, [&](const CanDbMessage* m) { return std::ranges::find(messages, m) == messages.end(); });
    if (std::ranges::find(messages, gen.layout_msg) == messages.end())
    {
        gen.layout_msg = nullptr;
    }

    // The controls below wrap on narrow windows, so leave room for last frame's height.
    const float footer = gen.avail_footer > 0.0f ? gen.avail_footer : ImGui::GetFrameHeightWithSpacing() * 2.0f;
    // At least a few list rows even in a short panel: the footer then scrolls into reach
    // instead of squeezing the table to nothing.
    const auto body_h = [footer] { return std::max(ImGui::GetFrameHeightWithSpacing() * 4.0f,
                                                   ImGui::GetContentRegionAvail().y - footer); };
    if (ImGui::BeginTabBar("##avail_tabs"))
    {
        if (ImGui::BeginTabItem("Message List"))
        {
            if (std::exchange(gen.focus_search, false))
            {
                ImGui::SetKeyboardFocusHere();
            }
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##search", "Message Name or ID...", gen.search, sizeof(gen.search));
            const std::string_view needle = gen.search;
            std::vector<const CanDbMessage*> shown; // the rows that pass the search, for vim_nav's count
            shown.reserve(messages.size());
            std::string hay;
            std::vector<std::pair<int, const CanDbMessage*>> scored; // fzf-style, as the signal search
            for (const CanDbMessage* m : messages)
            {
                hay.clear();
                std::format_to(std::back_inserter(hay), "0x{:03x} {}", m->raw_id & kCanIdMaskExtended, m->name);
                if (const int score = FuzzyScore(needle, hay); score >= 0)
                {
                    scored.emplace_back(score, m);
                }
            }
            // Best match first; equal scores (and an empty search) keep the database order.
            std::ranges::stable_sort(scored, std::greater{}, &std::pair<int, const CanDbMessage*>::first);
            for (const auto& [score, match] : scored)
            {
                shown.push_back(match);
            }
            // j/k/gg/G move the cursor (layout_msg) and select it alone; Enter adds it.
            const int count = static_cast<int>(shown.size());
            int cur = static_cast<int>(std::ranges::find(shown, gen.layout_msg) - shown.begin());
            cur = cur < count ? cur : -1;
            bool focus_search = false;
            int h_delta = 0;
            const int page = std::max(1, static_cast<int>(ImGui::GetContentRegionAvail().y / ImGui::GetTextLineHeightWithSpacing()));
            const bool moved = focused && HandleVimNav(gen.vim_avail, cur, count, page, focus_search, h_delta);
            gen.focus_search |= focus_search;
            if (moved)
            {
                gen.layout_msg = shown[static_cast<std::size_t>(cur)];
                gen.avail_selected.assign(1, gen.layout_msg);
            }
            const CanDbMessage* add = nullptr;
            if (focused && cur >= 0 && !ImGui::GetIO().WantTextInput && EnterPressed())
            {
                add = shown[static_cast<std::size_t>(cur)];
            }
            constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY
                                              | ImGuiTableFlags_Resizable;
            if (ImGui::BeginTable("##avail", 2, kFlags, ImVec2(0.0f, body_h())))
            {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 90.0f * ui_scale);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();
                for (const CanDbMessage* message : shown)
                {
                    const std::string id = std::format("0x{:03X}", message->raw_id & kCanIdMaskExtended);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    const bool selected = std::ranges::find(gen.avail_selected, message) != gen.avail_selected.end();
                    ImGui::PushID(message);
                    if (ImGui::Selectable(id.c_str(), selected,
                                          ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick))
                    {
                        if (ImGui::GetIO().KeyCtrl)
                        {
                            if (selected)
                            {
                                std::erase(gen.avail_selected, message);
                            }
                            else
                            {
                                gen.avail_selected.push_back(message);
                            }
                        }
                        else
                        {
                            gen.avail_selected.assign(1, message);
                        }
                        gen.layout_msg = message;
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        {
                            add = message;
                        }
                    }
                    VimYankTableRow({{.label = "ID", .text = id}, {.label = "Name", .text = message->name}}, true);
                    if (moved && message == gen.layout_msg)
                    {
                        ImGui::SetScrollHereY();
                    }
                    ImGui::PopID();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(message->name.c_str());
                }
                VimYankEndTable();
                if (add != nullptr)
                {
                    gen.rows.push_back(RowFromDb(gen, *add));
                    gen.current = static_cast<int>(gen.rows.size()) - 1; // Message View shows it at once
                    gen.rx_dirty = true;
                }
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Layout View"))
        {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Zoom:");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(160.0f * ui_scale);
            ImGui::SliderInt("##zoom", &gen.zoom, 30, 120);
            if (ImGui::BeginChild("##layout", ImVec2(0.0f, body_h()), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar))
            {
                DrawBitMatrix(gen.layout_msg, static_cast<float>(gen.zoom));
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    const float footer_top = ImGui::GetCursorPosY();
    ImGui::BeginDisabled(gen.avail_selected.empty());
    if (ImGui::Button("Add DBC Message"))
    {
        for (const CanDbMessage* message : gen.avail_selected)
        {
            gen.rows.push_back(RowFromDb(gen, *message));
        }
        gen.current = static_cast<int>(gen.rows.size()) - 1; // Message View shows the last added
        gen.rx_dirty = true;
    }
    ImGui::EndDisabled();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("ID (Hex):");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90.0f * ui_scale);
    ImGui::InputScalar("##manual_id", ImGuiDataType_U32, &gen.manual_id, nullptr, nullptr, "%03X",
                       ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsUppercase);
    gen.manual_id = std::min(gen.manual_id, kCanIdMaskExtended);
    const ImGuiStyle& style = ImGui::GetStyle();
    SameLineOrWrap(ImGui::CalcTextSize("DLC:").x + style.ItemSpacing.x + 90.0f * ui_scale);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("DLC:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90.0f * ui_scale);
    ImGui::InputInt("##manual_dlc", &gen.manual_dlc);
    gen.manual_dlc = std::clamp(gen.manual_dlc, 0, kBusMaxDataBytes);
    SameLineOrWrap(ButtonWidth("Add Manual"));
    if (ImGui::Button("Add Manual"))
    {
        TxCyclic row{.name = "Manual", .interval_ms = gen.interval_ms};
        row.msg.id = gen.manual_id;
        const bool ext = gen.manual_id > kCanIdMaskStandard || IfaceRxExtended(app, gen.iface).value_or(false);
        row.msg.flags = static_cast<uint16_t>((ext ? bus_flag::kExtended : 0)
                                              | (gen.manual_dlc > 8 ? bus_flag::kFd : 0));
        // Round up to a valid CAN FD length (e.g. 10 -> 12).
        SetLength(row.msg, kBusDlcLengths[BusLengthToDlc(gen.manual_dlc)]);
        row.msg.iface = gen.iface;
        gen.rows.push_back(row);
        gen.current = static_cast<int>(gen.rows.size()) - 1;
        gen.rx_dirty = true;
    }
    gen.avail_footer = ImGui::GetCursorPosY() - footer_top;
}

void DrawActive(App& app, TxGenerator& gen, bool root_focused)
{
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::SeparatorText("Active Cyclic Transmissions");
    // Keys go here when this box or the bare Generator window (e.g. after Ctrl+w) has focus:
    // j/k/gg/G move the current row (selected alone), Enter expands it, Space is its ▶/■.
    const bool focused = root_focused || ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
    const int count = static_cast<int>(gen.rows.size());
    int cur = gen.current < count ? gen.current : -1;
    bool focus_search = false;
    int h_delta = 0;
    const int page = std::max(1, static_cast<int>(ImGui::GetContentRegionAvail().y / ImGui::GetFrameHeightWithSpacing()));
    const bool moved = focused && HandleVimNav(gen.vim_active, cur, count, page, focus_search, h_delta);
    gen.focus_search |= focus_search;
    if (moved)
    {
        for (TxCyclic& tx_cyclic : gen.rows)
        {
            tx_cyclic.selected = false;
        }
        TxCyclic& row = gen.rows[static_cast<std::size_t>(cur)];
        row.selected = true;
        gen.current = cur;
        gen.interval_ms = row.interval_ms;
    }
    if (focused && cur >= 0 && !ImGui::GetIO().WantTextInput)
    {
        TxCyclic& row = gen.rows[static_cast<std::size_t>(cur)];
        if (EnterPressed())
        {
            row.expanded = !row.expanded;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Space, false) && row.trigger != TxTrigger::kManual)
        {
            ToggleRun(gen, row, app.measuring);
        }
    }
    bool open_edit = false; // OpenPopup must run in the popup's ID scope, outside the table
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY
                                      | ImGuiTableFlags_Resizable;
    const float footer = gen.active_footer > 0.0f ? gen.active_footer : ImGui::GetFrameHeightWithSpacing();
    const float table_right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x; // for the details rows
    if (ImGui::BeginTable("##active", 7, kFlags, ImVec2(0.0f, -footer)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 50.0f * ui_scale);
        ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 90.0f * ui_scale);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Interface", ImGuiTableColumnFlags_WidthFixed, 110.0f * ui_scale);
        ImGui::TableSetupColumn("DLC", ImGuiTableColumnFlags_WidthFixed, 40.0f * ui_scale);
        ImGui::TableSetupColumn("Trigger", ImGuiTableColumnFlags_WidthFixed, 100.0f * ui_scale);
        ImGui::TableSetupColumn("Interval (ms)", ImGuiTableColumnFlags_WidthFixed, 100.0f * ui_scale);
        ImGui::TableHeadersRow();
        for (std::size_t i = 0; i < gen.rows.size(); ++i)
        {
            TxCyclic& row = gen.rows[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (row.trigger == TxTrigger::kManual)
            {
                ImGui::BeginDisabled(!app.measuring);
                if (ImGui::Button("Send"))
                {
                    SendOnce(app, row);
                }
                ImGui::EndDisabled();
            }
            ImGui::BeginDisabled(!row.enabled && !app.measuring);
            if (row.trigger != TxTrigger::kManual && StatusButton(row.enabled))
            {
                ToggleRun(gen, row, app.measuring);
            }
            ImGui::EndDisabled();

            ImGui::TableNextColumn();
            const std::string id = std::format("0x{:03X}", row.msg.id);
            ImGui::AlignTextToFramePadding();
            if (ImGui::Selectable(id.c_str(), row.selected,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap
                                      | ImGuiSelectableFlags_AllowDoubleClick))
            {
                // Click selects one row, Ctrl+click toggles (ExtendedSelection without Shift ranges).
                if (ImGui::GetIO().KeyCtrl)
                {
                    row.selected = !row.selected;
                }
                else
                {
                    for (TxCyclic& other : gen.rows)
                    {
                        other.selected = &other == &row;
                    }
                }
                gen.current = static_cast<int>(i);
                gen.interval_ms = row.interval_ms;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                {
                    gen.edit_row = static_cast<int>(i);
                    gen.edit_msg = row.msg;
                    open_edit = true;
                }
            }
            VimYankTableRow({{.label = "ID", .text = id},
                                {.label = "Name", .text = row.name},
                                {.label = "Interface", .text = row.msg.iface < app.ifaces.size() ? app.ifaces[row.msg.iface].info.name : "Unknown"},
                                {.label = "DLC", .text = std::to_string(row.msg.len)},
                                {.label = "Trigger", .text = kTriggerNames[static_cast<int>(row.trigger)]},
                                {.label = "Interval (ms)", .text = std::to_string(row.interval_ms)}},
                               true);
            if (moved && static_cast<int>(i) == gen.current)
            {
                ImGui::SetScrollHereY();
            }
            ImGui::TableNextColumn();
            if (ImGui::ArrowButton("##expand", row.expanded ? ImGuiDir_Down : ImGuiDir_Right))
            {
                row.expanded = !row.expanded;
            }
            ImGui::SetItemTooltip("Signals and trigger settings");
            ImGui::SameLine();
            ImGui::TextUnformatted(row.name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(row.msg.iface < app.ifaces.size() ? app.ifaces[row.msg.iface].info.name.c_str() : "Unknown");
            ImGui::TableNextColumn();
            ImGui::Text("%u", row.msg.len);
            ImGui::TableNextColumn();
            int trigger = static_cast<int>(row.trigger);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::Combo("##trigger", &trigger, kTriggerNames, IM_ARRAYSIZE(kTriggerNames)))
            {
                row.trigger = static_cast<TxTrigger>(trigger);
                row.pending = false;
                if (row.trigger == TxTrigger::kOnReceive)
                {
                    row.expanded = true; // its settings are there
                    row.rx_iface = row.rx_iface == UINT16_MAX ? row.msg.iface : row.rx_iface;
                }
                row.enabled = false; // a new trigger starts stopped, only RUN / ▶ send
                gen.changed = true;
                gen.rx_dirty = true;
            }
            ImGui::TableNextColumn();
            int interval = row.interval_ms;
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::BeginDisabled(row.trigger != TxTrigger::kCyclic);
            const bool interval_edited = ImGui::InputInt("##interval", &interval, 0);
            ImGui::EndDisabled();
            if (interval_edited && interval > 0)
            {
                // Applies to the whole selection when the edited row is part of it.
                if (row.selected)
                {
                    for (TxCyclic& tx_cyclic : gen.rows)
                    {
                        if (tx_cyclic.selected)
                        {
                            SetInterval(gen, tx_cyclic, interval);
                        }
                    }
                }
                else
                {
                    SetInterval(gen, row, interval);
                }
            }
            if (row.expanded)
            {
                // The details span the whole row (tables have no column span): a child from the
                // first cell to the table's right edge, with the cell clipping widened to match.
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                const ImVec2 cell_origin = ImGui::GetCursorScreenPos();
                const float width = std::max(table_right - cell_origin.x - ImGui::GetStyle().CellPadding.x * 2.0f, 1.0f);
                ImDrawList* draw_list = ImGui::GetWindowDrawList();
                ImGui::PushClipRect({cell_origin.x, draw_list->GetClipRectMin().y}, {cell_origin.x + width, draw_list->GetClipRectMax().y}, false);
                if (ImGui::BeginChild("##details", {width, 0.0f}, ImGuiChildFlags_AutoResizeY,
                                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground))
                {
                    DrawRowDetails(app, gen, row);
                }
                ImGui::EndChild();
                ImGui::PopClipRect();
            }
            ImGui::PopID();
        }
        VimYankEndTable();
    }

    // Edit dialog (double-click on a row): the Message View editor on a copy, OK applies it.
    const float footer_height = ImGui::GetFrameHeightWithSpacing();
    if (open_edit)
    {
        ImGui::OpenPopup("Edit Message###edit");
    }
    ImGui::SetNextWindowSize(ImVec2(750.0f * ui_scale, 480.0f * ui_scale), ImGuiCond_Appearing);
    bool edit_open = true; // the title bar's X = Cancel
    if (ImGui::BeginPopupModal("Edit Message###edit", &edit_open))
    {
        const bool valid = gen.edit_row >= 0 && gen.edit_row < static_cast<int>(gen.rows.size());
        if (valid)
        {
            const TxCyclic& row = gen.rows[static_cast<std::size_t>(gen.edit_row)];
            ImGui::Text("Edit Message: 0x%03X - %s", row.msg.id, row.name.c_str());
            if (ImGui::BeginChild("##editor", ImVec2(0.0f, -footer_height)))
            {
                DrawRawTx(app, gen.edit_msg, row.db);
            }
            ImGui::EndChild();
        }
        if (ImGui::Button("OK") && valid)
        {
            gen.rows[static_cast<std::size_t>(gen.edit_row)].msg = gen.edit_msg;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::Shortcut(ImGuiKey_Escape) || !valid)
        {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // Controls row, wrapped on narrow windows
    const float footer_top = ImGui::GetCursorPosY();
    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::BeginDisabled(!app.measuring);
    if (ThemedButton("RUN", ThemeKrakenButton(), app.measuring))
    {
        ForTargets(gen, [&](TxCyclic& r) { SetEnabled(gen, r, true, app.measuring); });
    }
    ImGui::EndDisabled();
    SameLineOrWrap(ButtonWidth("STOP"));
    if (ThemedButton("STOP", ThemeStopButton()))
    {
        ForTargets(gen, [&](TxCyclic& r) { SetEnabled(gen, r, false, app.measuring); });
    }
    SameLineOrWrap(ButtonWidth("Randomize Data"));
    if (ImGui::Button("Randomize Data"))
    {
        static std::mt19937 rng{std::random_device{}()};
        ForTargets(gen, [&](TxCyclic& r) { std::generate_n(r.msg.data.begin(), r.msg.len, [&] { return static_cast<uint8_t>(rng()); }); });
    }
    ImGui::SetItemTooltip("Randomize data bytes for selected messages");
    SameLineOrWrap(ImGui::CalcTextSize("Interval:").x + style.ItemSpacing.x + 110.0f * ui_scale);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Interval:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f * ui_scale);
    if (ImGui::InputInt("##interval_all", &gen.interval_ms, 10, 100))
    {
        gen.interval_ms = std::clamp(gen.interval_ms, 1, 60000);
        ForTargets(gen, [&](TxCyclic& r) { SetInterval(gen, r, gen.interval_ms); });
    }
    SameLineOrWrap(ButtonWidth("Send"));
    ImGui::BeginDisabled(!app.measuring);
    if (ImGui::Button("Send"))
    {
        ForTargets(gen, [&](TxCyclic& r) { SendOnce(app, r); });
    }
    ImGui::EndDisabled();
    SameLineOrWrap(ButtonWidth("Select All Rows"));
    if (ImGui::Button("Select All Rows"))
    {
        std::ranges::for_each(gen.rows, [](TxCyclic& r) { r.selected = true; });
    }
    SameLineOrWrap(ButtonWidth("Deselect All"));
    if (ImGui::Button("Deselect All"))
    {
        std::ranges::for_each(gen.rows, [](TxCyclic& r) { r.selected = false; });
    }
    SameLineOrWrap(ButtonWidth("Remove"));
    if (ImGui::Button("Remove"))
    {
        const bool any = std::ranges::any_of(gen.rows, [](const TxCyclic& r) { return r.selected; });
        if (any)
        {
            std::erase_if(gen.rows, [](const TxCyclic& tx_cyclic) { return tx_cyclic.selected; });
        }
        else if (gen.current >= 0 && gen.current < static_cast<int>(gen.rows.size()))
        {
            gen.rows.erase(gen.rows.begin() + gen.current);
        }
        gen.current = -1;
        gen.edit_row = -1;
        gen.changed = true;
        gen.rx_dirty = true;
    }
    gen.active_footer = ImGui::GetCursorPosY() - footer_top;
}

} // namespace

void TxSignalSet(const CanDbSignal& sig, BusMessage& msg, double physical) noexcept
{
    if (sig.max > sig.min)
    {
        physical = std::clamp(physical, sig.min, sig.max);
    }
    CanSignalInjectPhysical(sig, msg, physical);
}

void TxApplyJ1939Sa(const TxGenerator& gen, BusMessage& msg) noexcept
{
    if (msg.type != BusType::kCan || !HasFlag(msg, bus_flag::kExtended))
    {
        return; // J1939 is 29-bit CAN only
    }
    const auto it = gen.j1939_sa.find(J1939Pgn(CanId(msg)));
    if (it != gen.j1939_sa.end())
    {
        msg.id = (CanId(msg) & ~0xFFu) | it->second;
    }
}

void TxGeneratorOnRx(TxGenerator& gen, std::span<const BusMessage> msgs, TxClock::time_point now, int64_t wall_now_ns)
{
    if (msgs.empty())
    {
        return;
    }
    for (const BusMessage& m : msgs)
    {
        // J1939: remember who really sends each PGN, so new rows take that source address
        // instead of the DBC's placeholder. Own TX echoes teach nothing.
        // ponytail: last sender wins and every 29-bit frame counts; per-SA choice if mixed
        // 29-bit non-J1939 traffic ever misleads it.
        if (m.type == BusType::kCan && HasFlag(m, bus_flag::kExtended)
            && !HasFlag(m, bus_flag::kTx) && !IsErrorFrame(m))
        {
            gen.j1939_sa[J1939Pgn(CanId(m))] = static_cast<uint8_t>(m.id & 0xFF);
        }
    }
    std::scoped_lock lock(gen.mutex);
    if (gen.rx_dirty)
    {
        gen.rx_dirty = false;
        gen.rx_index.clear(); // keeps its buckets
        for (std::size_t i = 0; i < gen.rows.size(); ++i)
        {
            const TxCyclic& row = gen.rows[i];
            if (row.trigger == TxTrigger::kOnReceive)
            {
                gen.rx_index.emplace(TxRxKey(row.rx_iface, row.rx_id, row.rx_extended), i);
            }
        }
    }
    if (gen.rx_index.empty())
    {
        return;
    }
    bool armed = false;
    for (const BusMessage& message : msgs)
    {
        if (HasFlag(message, bus_flag::kTx) || IsErrorFrame(message))
        {
            continue; // our own sends must not re-trigger
        }
        const auto [first, last] = gen.rx_index.equal_range(TxRxKey(message.iface, message.id, HasFlag(message, bus_flag::kExtended)));
        for (auto it = first; it != last; ++it)
        {
            TxCyclic& row = gen.rows[it->second];
            // ponytail: one pending send per row, frames arriving within the delay merge into it;
            // a small queue of deadlines if every trigger must answer.
            if (row.enabled && !row.pending)
            {
                row.pending = true;
                // The delay runs from reception, not from this UI frame (up to a frame later).
                // An age beyond kMaxRxAge means the timestamp is not live (replayed file): ignore it.
                std::chrono::nanoseconds age{wall_now_ns - message.ts_ns};
                if (age < std::chrono::nanoseconds::zero() || age > kMaxRxAge)
                {
                    age = {};
                }
                row.next_due = now + std::chrono::milliseconds(row.delay_ms)
                               - std::chrono::duration_cast<TxClock::duration>(age);
                armed = true;
            }
        }
    }
    if (armed)
    {
        gen.changed = true;
        gen.wake.notify_one();
    }
}

void TxSenderLoop(std::stop_token stop, TxGenerator& gen)
{
    PlatformFineTimers();
    std::unique_lock lock(gen.mutex);
    while (!stop.stop_requested())
    {
        const auto now = TxClock::now();
        std::optional<TxClock::time_point> earliest;
        for (TxCyclic& row : gen.rows)
        {
            if (!row.enabled || row.trigger == TxTrigger::kManual || (row.trigger == TxTrigger::kOnReceive && !row.pending))
            {
                continue;
            }
            const auto period = std::chrono::milliseconds(std::max(1, row.interval_ms));
            if (row.next_due == TxClock::time_point{})
            {
                row.next_due = now;
            }
            if (row.next_due <= now)
            {
                Iface* iface = gen.ifaces != nullptr && row.msg.iface < gen.ifaces->size() ? &(*gen.ifaces)[row.msg.iface] : nullptr;
                if (iface == nullptr || !IfaceSend(*iface, row.msg))
                {
                    // Disabled to avoid error spam; the user has to start it again.
                    row.enabled = false;
                    LogError(std::format("TxGenerator: Interface {} is not open.",
                                          iface != nullptr ? iface->info.name : std::to_string(row.msg.iface)));
                    continue;
                }
                if (row.trigger == TxTrigger::kOnReceive)
                {
                    row.pending = false; // one shot per received frame
                    continue;
                }
                // Advance from the deadline, not from the send time, so latency cannot drift
                // the cycle; more than a period behind: skip the missed slots, no burst.
                row.next_due += period;
                if (row.next_due <= now)
                {
                    row.next_due += period * ((now - row.next_due) / period + 1);
                }
            }
            if (!earliest || row.next_due < *earliest)
            {
                earliest = row.next_due;
            }
        }
        gen.changed = false;
        const auto woken = [&gen] { return gen.changed; };
        if (earliest)
        {
            gen.wake.wait_until(lock, stop, *earliest, woken);
        }
        else
        {
            gen.wake.wait(lock, stop, woken);
        }
    }
}

void TxGeneratorStart(TxGenerator& gen, std::deque<Iface>& ifaces)
{
    if (!gen.sender.joinable())
    {
        gen.ifaces = &ifaces;
        gen.sender = std::jthread([&gen](std::stop_token stop) { TxSenderLoop(stop, gen); });
    }
}

void TxGeneratorStopAll(TxGenerator& gen)
{
    std::scoped_lock lock(gen.mutex);
    for (TxCyclic& row : gen.rows)
    {
        row.enabled = false;
    }
    gen.changed = true;
    gen.wake.notify_one();
}

void DrawTxGenerator(App& app, const WorkspaceTab& tab, TxGenerator& gen)
{
    TxGeneratorStart(gen, app.ifaces);
    // ponytail: the rows stay locked while both windows are drawn, which can delay a due
    // frame by one table draw (well under a millisecond); copy the rows out if that shows.
    std::scoped_lock lock(gen.mutex);

    // Re-linked every frame: a replaced setup (workspace load, setup dialog) frees the old
    // CanDbMessage objects, and an edited ID should show its own layout (Qt: resolveDbMessages).
    for (TxCyclic& row : gen.rows)
    {
        row.db = SetupFindCanMessage(app.setup, row.msg);
    }

    if (gen.iface >= app.ifaces.size())
    {
        for (const SetupNetwork& net : app.setup.networks)
        {
            for (const SetupInterface& setup_interface : net.interfaces)
            {
                if (const int index = IfacesFind(app.ifaces, setup_interface.driver, setup_interface.name); index >= 0 && gen.iface >= app.ifaces.size())
                {
                    gen.iface = static_cast<uint16_t>(index);
                }
            }
        }
    }

    if (ImGui::Begin(WorkspaceWindowName(tab, "Generator View").c_str()))
    {
        const float ui_scale = ImGui::GetFontSize() / 15.0f;
        const bool root_focused = ImGui::IsWindowFocused(); // the window itself, none of its children
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Interface:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(std::min(220.0f * ui_scale, ImGui::GetContentRegionAvail().x));
        DrawIfaceCombo("##gen_iface", app, gen.iface);

        // Side by side like the Qt window; stacked when too narrow for both control rows (T48),
        // the list then gets at least room for a few rows above its wrapped controls.
        // Separate ids: the resizable side-by-side child keeps its first size per id.
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const bool stacked = avail.x < 700.0f * ui_scale;
        // Proportional split so the Active box (and its Add'ed rows) never falls below the
        // fold; the children scroll when a short panel cannot fit their content.
        const float list_h = avail.y * 0.55f;
        const bool open = stacked ? ImGui::BeginChild("##available_v", ImVec2(0.0f, list_h), ImGuiChildFlags_Borders)
                                  : ImGui::BeginChild("##available", ImVec2(avail.x * 0.4f, 0.0f),
                                                      ImGuiChildFlags_ResizeX | ImGuiChildFlags_Borders);
        if (open)
        {
            DrawAvailable(app, gen);
        }
        ImGui::EndChild();
        if (!stacked)
        {
            ImGui::SameLine();
        }
        if (ImGui::BeginChild("##active_box", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders))
        {
            DrawActive(app, gen, root_focused);
        }
        ImGui::EndChild();
    }
    ImGui::End();

    // Message View: the RawTx editor on the generator's current row, edited live.
    if (ImGui::Begin(WorkspaceWindowName(tab, "Message View").c_str()))
    {
        const bool valid = gen.current >= 0 && gen.current < static_cast<int>(gen.rows.size());
        BusMessage none;
        ImGui::BeginDisabled(!valid);
        if (valid)
        {
            TxCyclic& row = gen.rows[static_cast<std::size_t>(gen.current)];
            DrawRawTx(app, row.msg, row.db);
        }
        else
        {
            DrawRawTx(app, none, nullptr);
        }
        ImGui::EndDisabled();
    }
    ImGui::End();

    if (gen.changed)
    {
        gen.wake.notify_one();
    }
}

void TxGeneratorSaveXml(const TxGenerator& gen, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    for (const TxCyclic& row : gen.rows)
    {
        const BusMessage& message = row.msg;
        std::string data;
        AppendHexBytes(data, std::span(message.data).first(message.len), " ");
        pugi::xml_node element = el.append_child("frame");
        element.append_attribute("id") = std::format("0x{:X}", message.id).c_str();
        element.append_attribute("name") = row.name.c_str();
        element.append_attribute("dlc") = message.len;
        element.append_attribute("extended") = HasFlag(message, bus_flag::kExtended) ? 1 : 0;
        element.append_attribute("fd") = HasFlag(message, bus_flag::kFd) ? 1 : 0;
        element.append_attribute("brs") = HasFlag(message, bus_flag::kBrs) ? 1 : 0;
        element.append_attribute("interval") = row.interval_ms;
        element.append_attribute("interface") = message.iface < ifaces.size() ? ifaces[message.iface].info.name.c_str() : "";
        element.append_attribute("driver") = message.iface < ifaces.size() && ifaces[message.iface].ops != nullptr ? ifaces[message.iface].ops->name : "";
        element.append_attribute("data") = data.c_str();
        if (row.trigger != TxTrigger::kCyclic)
        {
            element.append_attribute("trigger") = row.trigger == TxTrigger::kManual ? "manual" : "receive";
        }
        if (row.trigger == TxTrigger::kOnReceive)
        {
            element.append_attribute("rx_id") = std::format("0x{:X}", row.rx_id).c_str();
            element.append_attribute("rx_extended") = row.rx_extended ? 1 : 0;
            element.append_attribute("rx_interface") = row.rx_iface < ifaces.size() ? ifaces[row.rx_iface].info.name.c_str() : "";
            element.append_attribute("rx_driver") = row.rx_iface < ifaces.size() && ifaces[row.rx_iface].ops != nullptr ? ifaces[row.rx_iface].ops->name : "";
            element.append_attribute("delay") = row.delay_ms;
        }
    }
}

void TxGeneratorLoadXml(TxGenerator& gen, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    std::scoped_lock lock(gen.mutex);
    gen.rows.clear();
    gen.current = -1;
    gen.edit_row = -1;
    for (const pugi::xml_node element : el.children("frame"))
    {
        TxCyclic row{.name = element.attribute("name").as_string(), .interval_ms = std::max(1, element.attribute("interval").as_int(100))};
        BusMessage& message = row.msg;
        message.id = static_cast<uint32_t>(std::strtoul(element.attribute("id").as_string(), nullptr, 16)) & kCanIdMaskExtended;
        message.flags = static_cast<uint16_t>((element.attribute("extended").as_int() != 0 ? bus_flag::kExtended : 0)
                                        | (element.attribute("fd").as_int() != 0 ? bus_flag::kFd : 0)
                                        | (element.attribute("brs").as_int() != 0 ? bus_flag::kBrs : 0));
        SetLength(message, std::clamp(element.attribute("dlc").as_int(), 0, kBusMaxDataBytes));
        // Qt files have no driver attribute: match the interface name on any driver then.
        // Unresolved = UINT16_MAX: sending logs an error and stops the row.
        const auto resolve = [&ifaces](std::string_view name, std::string_view driver)
        {
            for (std::size_t i = 0; i < ifaces.size(); ++i)
            {
                if (ifaces[i].info.name == name && (driver.empty() || (ifaces[i].ops != nullptr && driver == ifaces[i].ops->name)))
                {
                    return static_cast<uint16_t>(i);
                }
            }
            return static_cast<uint16_t>(UINT16_MAX);
        };
        message.iface = resolve(element.attribute("interface").as_string(), element.attribute("driver").as_string());
        const std::string_view trigger = element.attribute("trigger").as_string();
        row.trigger = trigger == "manual" ? TxTrigger::kManual : trigger == "receive" ? TxTrigger::kOnReceive : TxTrigger::kCyclic;
        row.rx_extended = element.attribute("rx_extended").as_int() != 0;
        row.rx_id = static_cast<uint32_t>(std::strtoul(element.attribute("rx_id").as_string(), nullptr, 16))
                    & (row.rx_extended ? kCanIdMaskExtended : kCanIdMaskStandard);
        row.rx_iface = row.trigger == TxTrigger::kOnReceive
                           ? resolve(element.attribute("rx_interface").as_string(), element.attribute("rx_driver").as_string())
                           : UINT16_MAX;
        row.delay_ms = std::clamp(element.attribute("delay").as_int(), 0, 600000);
        std::string_view data = element.attribute("data").as_string();
        for (std::size_t i = 0; i < message.len && !data.empty(); ++i)
        {
            const auto space = data.find(' ');
            message.data[i] = static_cast<uint8_t>(std::strtoul(std::string(data.substr(0, space)).c_str(), nullptr, 16));
            data = space == std::string_view::npos ? std::string_view{} : data.substr(space + 1);
        }
        gen.rows.push_back(row); // enabled = false: never auto-start on load
    }
    gen.changed = true;
    gen.rx_dirty = true;
    gen.wake.notify_one();
}
