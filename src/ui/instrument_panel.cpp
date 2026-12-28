#include "ui/instrument_panel.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <numeric>
#include <string>
#include <string_view>

#include <imgui-knobs.h>
#include <imgui.h>
#include <implot.h>
#include <misc/cpp/imgui_stdlib.h>
#include <pugixml.hpp>

#include "app.h"
#include "core/setup.h"
#include "core/trace.h"
#include "db/model/can_db.h"
#include "drivers/driver.h"
#include "ui/depth_gauge.h"
#include "ui/raw_tx.h"
#include "ui/workspace_tabs.h"

namespace
{

constexpr std::array<const char*, static_cast<std::size_t>(InstrumentKind::kCount)> kKindNames = {
    "Gauge", "Bar", "LED", "Numeric", "Text", "Trend", "Button", "Slider", "Checkbox", "Knob", "Lever"};
constexpr std::array<const char*, 3> kLedNames = {"nonzero", "above", "below"};
// The icons a widget can show, by their saved name.
struct PanelIcon
{
    Icon icon;
    const char* name;
};
constexpr std::array<PanelIcon, 16> kPanelIcons = {{
    {Icon::kThermometer, "thermometer"}, {Icon::kFuel, "fuel"},       {Icon::kBattery, "battery"}, {Icon::kGauge, "gauge"},
    {Icon::kZap, "zap"},                 {Icon::kDroplet, "droplet"}, {Icon::kFan, "fan"},         {Icon::kWind, "wind"},
    {Icon::kAnchor, "anchor"},           {Icon::kCompass, "compass"}, {Icon::kWaves, "waves"},     {Icon::kTimer, "timer"},
    {Icon::kPower, "power"},             {Icon::kLightbulb, "lightbulb"}, {Icon::kWarning, "warning"}, {Icon::kActivity, "activity"},
}};

const char* PanelIconName(Icon icon)
{
    const auto it = std::ranges::find(kPanelIcons, icon, &PanelIcon::icon);
    return it != kPanelIcons.end() ? it->name : "";
}

Icon PanelIconFromName(std::string_view name)
{
    const auto it = std::ranges::find(kPanelIcons, name, [](const PanelIcon& panel_icon) { return std::string_view(panel_icon.name); });
    return it != kPanelIcons.end() ? it->icon : Icon::kCount;
}

constexpr ImU32 kRedZone = IM_COL32(0xe0, 0x40, 0x40, 255);
// Instrument plate: deep-sea petrol, lighter at the top; sea-foam text.
constexpr ImU32 kPlateTop = IM_COL32(0x0e, 0x2e, 0x36, 255);
constexpr ImU32 kPlateBottom = IM_COL32(0x06, 0x16, 0x1b, 255);
constexpr ImU32 kPlateWell = IM_COL32(0x03, 0x0c, 0x10, 255); // bar / LED background
constexpr ImU32 kPlateText = IM_COL32(0xe6, 0xf4, 0xf1, 255);
constexpr ImU32 kPlateTextDim = IM_COL32(0x8f, 0xb5, 0xb0, 255);


float Fraction(const Instrument& inst, double value)
{
    return inst.max > inst.min ? static_cast<float>(std::clamp((value - inst.min) / (inst.max - inst.min), 0.0, 1.0)) : 0.0f;
}

const std::string& Title(const Instrument& inst)
{
    return inst.label.empty() ? inst.signal : inst.label;
}

std::string ValueText(const Instrument& inst)
{
    if (!inst.has_value)
    {
        return "-";
    }
    if (inst.names && inst.sig != nullptr)
    {
        if (const std::string_view name = CanSignalValueName(*inst.sig, inst.raw); !name.empty())
        {
            return std::string(name);
        }
    }
    const std::string_view unit = inst.sig != nullptr ? std::string_view(inst.sig->unit) : std::string_view{};
    std::string text = inst.decimals >= 0 ? std::format("{:.{}f}", inst.value, inst.decimals)
                    : inst.sig != nullptr ? CanSignalFormat(*inst.sig, inst.value)
                                          : std::format("{:.6g}", inst.value);
    if (text.starts_with('-') && text.find_first_not_of("-0.") == std::string::npos)
    {
        text.erase(0, 1); // no "-0.0"
    }
    return unit.empty() ? text : std::format("{} {}", text, unit);
}

bool LedLit(const Instrument& inst)
{
    switch (inst.led)
    {
    case LedCondition::kAbove:
        return inst.value > inst.threshold;
    case LedCondition::kBelow:
        return inst.value < inst.threshold;
    default:
        return inst.value != 0.0;
    }
}

void PushTrend(Instrument& inst, double value)
{
    const auto len = static_cast<std::size_t>(std::max(inst.trend_len, 2));
    if (inst.trend.size() < len)
    {
        inst.trend.push_back(static_cast<float>(value));
        return;
    }
    inst.trend.resize(len); // trend_len may have shrunk
    inst.trend_head %= len;
    inst.trend[inst.trend_head] = static_cast<float>(value);
    inst.trend_head = (inst.trend_head + 1) % len;
}

// Round gauge: thin dark rim, 270 degree scale min..max with a red zone, needle, value below the centre.
void DrawGauge(ImDrawList* draw_list, ImVec2 top_left, ImVec2 size, const Instrument& inst)
{
    const float font_size = ImGui::GetFontSize();
    // Without numbers: empty texts, so the dial takes the room of the labels.
    // ponytail: a dial too small for a value inside still keeps the value's line under it free.
    const std::string value_text = inst.numbers ? ValueText(inst) : "";
    const std::string min_text = inst.numbers ? std::format("{:g}", inst.min) : "";
    const std::string max_text = inst.numbers ? std::format("{:g}", inst.max) : "";
    const GaugeLayout gauge_layout = InstrumentGaugeLayout(size.x, size.y, font_size, ImGui::CalcTextSize(value_text.c_str()).x,
                                                  ImGui::CalcTextSize(min_text.c_str()).x, ImGui::CalcTextSize(max_text.c_str()).x);
    const float radius = gauge_layout.r;
    const ImVec2 center{top_left.x + gauge_layout.cx, top_left.y + gauge_layout.cy};
    const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    const ImU32 text = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    DialFace(draw_list, center, radius);
    if (inst.red_from < inst.max)
    {
        draw_list->PathArcTo(center, radius * 0.86f, kDialStart + kDialSpan * Fraction(inst, inst.red_from), kDialStart + kDialSpan, 24);
        draw_list->PathStroke(kRedZone, 0, radius * 0.08f);
    }
    DialTicks(draw_list, center, radius, 0.90f);
    if (gauge_layout.scale_labels) // outside the dial: the theme's text colour
    {
        draw_list->AddText({top_left.x + gauge_layout.lo.x0, top_left.y + gauge_layout.lo.y0}, text, min_text.c_str());
        draw_list->AddText({top_left.x + gauge_layout.hi.x0, top_left.y + gauge_layout.hi.y0}, text, max_text.c_str());
    }
    if (inst.has_value)
    {
        const float angle = kDialStart + kDialSpan * Fraction(inst, inst.value);
        const bool red = inst.red_from < inst.max && inst.value >= inst.red_from;
        draw_list->PathArcTo(center, radius * 0.62f, kDialStart, angle, 32); // water line up to the needle, with a glow
        draw_list->PathStroke(ImGui::GetColorU32(ImGuiCol_CheckMark, 0.12f), 0, std::max(5.0f, radius * 0.11f));
        draw_list->PathArcTo(center, radius * 0.62f, kDialStart, angle, 32);
        draw_list->PathStroke(ImGui::GetColorU32(ImGuiCol_CheckMark, 0.55f), 0, std::max(2.0f, radius * 0.04f));
        DialNeedle(draw_list, center, radius * 0.80f, angle, red ? kRedZone : accent);
    }
    DialHub(draw_list, center, radius);
    draw_list->AddText(ImGui::GetFont(), font_size * gauge_layout.value_scale, {top_left.x + gauge_layout.value.x0, top_left.y + gauge_layout.value.y0}, IM_COL32_WHITE, value_text.c_str());
}

// Title line with the icon (if any) left of it; an unbound widget shows the binding hint there instead.
void DrawTitle(const Instrument& inst)
{
    if (inst.sig == nullptr)
    {
        ImGui::TextDisabled("%s (right-click to bind)", InstrumentKindName(inst.kind));
        return;
    }
    if (inst.icon < Icon::kCount)
    {
        IconImage(inst.icon);
        ImGui::SameLine();
    }
    ImGui::TextUnformatted(Title(inst).c_str());
}

// Rotary knob (imgui-knobs): drag vertically or turn the wheel; sends the snapped position whenever it changes.
void DrawKnob(App& app, Instrument& inst, ImVec2 size)
{
    const float font_size = ImGui::GetFontSize();
    DrawTitle(inst);
    const float height = std::max(size.y - 2.0f * (font_size + ImGui::GetStyle().ItemSpacing.y), 8.0f);
    const float diameter = std::max(std::min(size.x, height), 8.0f);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (size.x - diameter) * 0.5f);
    float knob_value = static_cast<float>(inst.input);
    // imgui-knobs multiplies its size by the font scale; d is already in pixels.
    const bool dragged = ImGuiKnobs::Knob("##knob", &knob_value, static_cast<float>(inst.min), static_cast<float>(inst.max), 0.0f, "%g",
                                          ImGuiKnobVariant_WiperDot, diameter / ImGui::GetStyle().FontScaleMain,
                                          ImGuiKnobFlags_NoTitle | ImGuiKnobFlags_NoInput | ImGuiKnobFlags_DragVertical | ImGuiKnobFlags_AlwaysClamp);
    double value = dragged ? InstrumentSnap(inst, knob_value) : inst.input;
    if (!dragged && ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY) && ImGui::GetIO().MouseWheel != 0.0f) // imgui-knobs has no wheel
    {
        const double res = inst.sig != nullptr && inst.sig->value_type == SignalValueType::kInteger ? std::abs(inst.sig->factor) : 0.0;
        value = InstrumentSnap(inst, inst.input + ImGui::GetIO().MouseWheel * std::max((inst.max - inst.min) / 100.0, res));
    }
    if (value != inst.input)
    {
        inst.input = value;
        InstrumentSend(app, inst, value);
    }
    ImGui::TextDisabled("%s", ValueText(inst).c_str());
}

// The physical values of the signal's DBC value-table entries inside min..max, ascending.
std::vector<double> LeverDetents(const Instrument& inst)
{
    std::vector<double> out;
    if (inst.sig == nullptr)
    {
        return out;
    }
    const double low = std::min(inst.min, inst.max);
    const double high = std::max(inst.min, inst.max);
    for (const auto& [raw, name] : inst.sig->value_table)
    {
        if (const double value = CanSignalRawToPhysical(*inst.sig, raw); value >= low && value <= high)
        {
            out.push_back(value);
        }
    }
    std::ranges::sort(out);
    return out;
}

// Throttle lever: a heavy handle in a vertical slot (bottom = min, top = max), the slot filled up to
// it, marked at the DBC value-table entries (named, the handle snaps to them) or at quarters. Drag
// it, click a position, or turn the wheel (one detent or 1 % per notch); sends whenever it changes.
void DrawLever(App& app, Instrument& inst, ImVec2 size)
{
    const float font_size = ImGui::GetFontSize();
    DrawTitle(inst);
    const float height = std::max(size.y - 2.0f * (font_size + ImGui::GetStyle().ItemSpacing.y), font_size * 3.0f);
    const ImVec2 top_left = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##lever", {std::max(size.x, 8.0f), height});
    const float handle_h = std::clamp(height * 0.14f, font_size * 1.2f, font_size * 2.2f);
    const float top = top_left.y + handle_h * 0.5f;
    const float travel = std::max(height - handle_h, 1.0f);
    const std::vector<double> detents = LeverDetents(inst);
    double input_value = inst.input;
    if (ImGui::IsItemActive())
    {
        input_value = InstrumentLeverValue(inst, 1.0 - static_cast<double>((ImGui::GetIO().MousePos.y - top) / travel));
    }
    else if (ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY) && ImGui::GetIO().MouseWheel != 0.0f)
    {
        const bool wheel_up = ImGui::GetIO().MouseWheel > 0.0f;
        if (!detents.empty())
        {
            const auto it = wheel_up ? std::ranges::upper_bound(detents, inst.input) : std::ranges::lower_bound(detents, inst.input);
            input_value = wheel_up ? (it != detents.end() ? *it : detents.back()) : (it != detents.begin() ? *std::prev(it) : detents.front());
        }
        else
        {
            input_value = InstrumentSnap(inst, inst.input + (wheel_up ? 1.0 : -1.0) * (inst.max - inst.min) / 100.0);
        }
    }
    if (input_value != inst.input)
    {
        inst.input = input_value;
        InstrumentSend(app, inst, input_value);
    }

    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    const float handle_w = std::clamp(size.x * 0.45f, font_size * 2.5f, font_size * 6.0f);
    const float center_x = top_left.x + std::min(size.x * 0.4f, handle_w * 0.5f + font_size * 1.5f);
    const float slot_w = std::max(handle_w * 0.28f, 6.0f);
    const auto y_of = [&](double value) { return top + travel * (1.0f - Fraction(inst, value)); };
    const float y = y_of(inst.input);
    // Slot, filled from the bottom up to the handle.
    draw_list->AddRectFilled({center_x - slot_w * 0.5f, top}, {center_x + slot_w * 0.5f, top + travel}, kPlateWell, slot_w * 0.5f);
    draw_list->AddRectFilled({center_x - slot_w * 0.3f, y}, {center_x + slot_w * 0.3f, top + travel}, ImGui::GetColorU32(ImGuiCol_CheckMark, 0.45f), slot_w * 0.3f);
    // Marks and their names (or values) right of the handle's reach.
    const auto mark = [&](double value, const std::string& label)
    {
        const float mark_y = y_of(value);
        draw_list->AddLine({center_x + slot_w * 0.7f, mark_y}, {center_x + handle_w * 0.5f + font_size * 0.4f, mark_y}, kPlateTextDim, 1.5f);
        draw_list->AddText({center_x + handle_w * 0.5f + font_size * 0.6f, mark_y - font_size * 0.5f}, kPlateText, label.c_str());
    };
    if (!detents.empty())
    {
        for (const double detent : detents)
        {
            const auto raw = static_cast<uint64_t>(std::llround((detent - inst.sig->offset) / (inst.sig->factor != 0.0 ? inst.sig->factor : 1.0)));
            const std::string_view name = CanSignalValueName(*inst.sig, raw);
            mark(detent, name.empty() ? std::format("{:g}", detent) : std::string(name));
        }
    }
    else
    {
        for (int q = 0; q <= 4; ++q)
        {
            const double mark_value = inst.min + (inst.max - inst.min) * q / 4.0;
            mark(mark_value, std::format("{:g}", mark_value));
        }
    }
    // Handle: a wide block with a shadow, a brass rim and grip ridges.
    const ImVec2 handle_min{center_x - handle_w * 0.5f, y - handle_h * 0.5f};
    const ImVec2 handle_max{center_x + handle_w * 0.5f, y + handle_h * 0.5f};
    const float round = handle_h * 0.3f;
    draw_list->AddRectFilled({handle_min.x + 2.0f, handle_min.y + 3.0f}, {handle_max.x + 2.0f, handle_max.y + 3.0f}, IM_COL32(0, 0, 0, 0x60), round);
    draw_list->AddRectFilled(handle_min, handle_max, accent, round);
    draw_list->AddRect(handle_min, handle_max, kDialBrass, round, 0, std::max(1.5f, font_size * 0.12f));
    for (int k = -1; k <= 1; ++k)
    {
        const float ridge_y = y + static_cast<float>(k) * handle_h * 0.22f;
        draw_list->AddLine({handle_min.x + handle_w * 0.2f, ridge_y}, {handle_max.x - handle_w * 0.2f, ridge_y}, IM_COL32(0, 0, 0, 0x60), std::max(1.5f, font_size * 0.1f));
    }
    ImGui::TextDisabled("%s", ValueText(inst).c_str());
}

// Text as large as `fit` allows (never below the UI font, at most 8x), centred in `box`.
void DrawFitted(ImDrawList* draw_list, ImVec2 top_left, ImVec2 fit, ImVec2 box, ImU32 col, const std::string& text)
{
    const float font_size = ImGui::GetFontSize();
    const ImVec2 text_size = ImGui::CalcTextSize(text.c_str());
    const float scale = std::clamp(std::min(fit.x / std::max(text_size.x, 1.0f), fit.y / std::max(text_size.y, 1.0f)), 1.0f, 8.0f);
    draw_list->AddText(ImGui::GetFont(), font_size * scale, {top_left.x + (box.x - text_size.x * scale) * 0.5f, top_left.y + (box.y - text_size.y * scale) * 0.5f},
                col, text.c_str());
}

void DrawBar(ImDrawList* draw_list, ImVec2 top_left, ImVec2 size, const Instrument& inst)
{
    const float fraction = inst.has_value ? Fraction(inst, inst.value) : 0.0f;
    const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    const ImVec2 bottom_right{top_left.x + size.x, top_left.y + size.y};
    draw_list->AddRectFilled(top_left, bottom_right, kPlateWell, 3.0f);
    if (inst.vertical)
    {
        draw_list->AddRectFilled({top_left.x, bottom_right.y - size.y * fraction}, bottom_right, accent, 3.0f);
    }
    else
    {
        draw_list->AddRectFilled(top_left, {top_left.x + size.x * fraction, bottom_right.y}, accent, 3.0f);
    }
    DrawFitted(draw_list, top_left, {size.x * 0.9f, size.y * 0.8f}, size, ImGui::GetColorU32(ImGuiCol_Text), ValueText(inst));
}

void DrawLed(ImDrawList* draw_list, ImVec2 top_left, ImVec2 size, const Instrument& inst)
{
    const float radius = std::max(std::min(size.x, size.y) * 0.35f, 3.0f);
    const ImVec2 center{top_left.x + size.x * 0.5f, top_left.y + size.y * 0.5f};
    const bool lit = inst.has_value && LedLit(inst);
    const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    if (lit)
    {
        draw_list->AddCircleFilled(center, radius * 1.3f, ImGui::GetColorU32(ImGuiCol_CheckMark, 0.25f), 32); // glow
    }
    draw_list->AddCircleFilled(center, radius, lit ? accent : kPlateWell, 32);
}

// Filterable combo of every CAN signal in the setup's DBCs. Returns true when a signal was picked.
bool DrawSignalPicker(App& app, InstrumentPanel& panel, Instrument& inst)
{
    const std::string preview = inst.signal.empty() ? std::string("(none)") : std::format("{}.{}", inst.msg ? inst.msg->name : "?", inst.signal);
    bool picked = false;
    if (!ImGui::BeginCombo("Signal", preview.c_str(), ImGuiComboFlags_HeightLarge))
    {
        return false;
    }
    const bool appearing = ImGui::IsWindowAppearing();
    if (appearing)
    {
        panel.search.clear(); // one filter for every widget's combo: a stale one would re-bind on Enter
    }
    const SignalEntry* hit = SignalSearchInput(panel.picker, app.setup, "Filter...", panel.search, appearing, &app.signal_seen);
    for (int row = 0; row < static_cast<int>(panel.picker.hits.size()); ++row)
    {
        const SignalEntry& e = panel.picker.entries[static_cast<std::size_t>(panel.picker.hits[static_cast<std::size_t>(row)].entry)];
        ImGui::PushID(row);
        const std::string label = std::format("{}  ({})", e.label, app.setup.networks[e.network].name);
        if (ImGui::Selectable(label.c_str(), inst.sig == e.can_sig || (!panel.search.empty() && row == panel.picker.selected)))
        {
            hit = &e;
        }
        ImGui::PopID();
    }
    if (hit != nullptr)
    {
        const CanDbSignal& sig = *hit->can_sig;
        inst.network = app.setup.networks[hit->network].name;
        inst.raw_id = hit->raw_id;
        inst.signal = sig.name;
        inst.msg = hit->can_msg;
        inst.sig = &sig;
        inst.has_value = false;
        inst.has_frame = false;
        inst.trend.clear();
        if (sig.max > sig.min)
        {
            inst.min = sig.min;
            inst.max = sig.max;
            inst.red_from = sig.max;
        }
        picked = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndCombo();
    return picked;
}

// Right-click menu of one instrument: properties inline, Remove at the bottom. True = remove.
bool DrawProperties(App& app, InstrumentPanel& panel, Instrument& inst)
{
    const float field_width = ImGui::GetFontSize() * 14.0f;
    ImGui::SetNextItemWidth(field_width);
    int kind = static_cast<int>(inst.kind);
    if (ImGui::Combo("Type", &kind, kKindNames.data(), static_cast<int>(kKindNames.size())))
    {
        inst.kind = static_cast<InstrumentKind>(kind);
    }
    ImGui::SetNextItemWidth(field_width);
    ImGui::InputTextWithHint("Label", inst.signal.c_str(), &inst.label);
    ImGui::SetNextItemWidth(field_width);
    if (ImGui::BeginCombo("Icon", inst.icon < Icon::kCount ? PanelIconName(inst.icon) : "(none)"))
    {
        if (ImGui::Selectable("(none)", inst.icon == Icon::kCount))
        {
            inst.icon = Icon::kCount;
        }
        for (const PanelIcon& panel_icon : kPanelIcons)
        {
            ImGui::PushID(panel_icon.name);
            IconImage(panel_icon.icon);
            ImGui::SameLine();
            if (ImGui::Selectable(panel_icon.name, inst.icon == panel_icon.icon))
            {
                inst.icon = panel_icon.icon;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SetNextItemWidth(field_width);
    DrawSignalPicker(app, panel, inst);
    ImGui::SetNextItemWidth(field_width);
    if (ImGui::InputInt("Decimals", &inst.decimals))
    {
        inst.decimals = std::clamp(inst.decimals, -1, 9);
    }
    ImGui::SetItemTooltip("Digits after the decimal point; -1: from the DBC factor");
    ImGui::Checkbox("DBC value text", &inst.names);
    ImGui::SetItemTooltip("Show the DBC value table's text (VAL_) instead of the number when the value has one");
    if (InstrumentIsInput(inst.kind))
    {
        ImGui::SetNextItemWidth(field_width);
        DrawIfaceCombo("Interface", app, inst.iface, BusType::kCan);
    }
    ImGui::SetNextItemWidth(field_width);
    int grid[4] = {inst.col, inst.row, inst.col_span, inst.row_span};
    if (ImGui::InputInt4("Col Row W H", grid)) // fallback for dragging in the panel
    {
        inst.col = std::clamp(grid[0], 0, 63);
        inst.row = std::clamp(grid[1], 0, 255);
        InstrumentResize(inst, grid[2], grid[3]);
        InstrumentPanelSettle(panel, static_cast<std::size_t>(&inst - panel.items.data()));
    }
    switch (inst.kind)
    {
    case InstrumentKind::kGauge:
    case InstrumentKind::kBar:
    case InstrumentKind::kSlider:
    case InstrumentKind::kKnob:
    case InstrumentKind::kLever:
    {
        ImGui::SetNextItemWidth(field_width);
        double range[2] = {inst.min, inst.max};
        if (ImGui::InputScalarN("Min / Max", ImGuiDataType_Double, range, 2))
        {
            inst.min = range[0];
            inst.max = range[1];
        }
        if (inst.kind == InstrumentKind::kGauge)
        {
            ImGui::SetNextItemWidth(field_width);
            ImGui::InputDouble("Red zone from", &inst.red_from);
            ImGui::Checkbox("Show numbers", &inst.numbers);
        }
        if (inst.kind == InstrumentKind::kBar || inst.kind == InstrumentKind::kSlider)
        {
            ImGui::Checkbox("Vertical", &inst.vertical);
        }
        break;
    }
    case InstrumentKind::kLed:
    {
        ImGui::SetNextItemWidth(field_width);
        constexpr const char* kConds[] = {"value != 0", "value > threshold", "value < threshold"};
        int led = static_cast<int>(inst.led);
        if (ImGui::Combo("On when", &led, kConds, 3))
        {
            inst.led = static_cast<LedCondition>(led);
        }
        if (inst.led != LedCondition::kNonZero)
        {
            ImGui::SetNextItemWidth(field_width);
            ImGui::InputDouble("Threshold", &inst.threshold);
        }
        break;
    }
    case InstrumentKind::kTrend:
        ImGui::SetNextItemWidth(field_width);
        if (ImGui::InputInt("Samples", &inst.trend_len))
        {
            inst.trend_len = std::clamp(inst.trend_len, 2, 10000);
            inst.trend.clear();
            inst.trend_head = 0;
        }
        break;
    case InstrumentKind::kButton:
        ImGui::Checkbox("Toggle (latching)", &inst.toggle);
        [[fallthrough]];
    case InstrumentKind::kCheckbox:
    {
        ImGui::SetNextItemWidth(field_width);
        double vals[2] = {inst.on_value, inst.off_value};
        if (ImGui::InputScalarN("On / Off value", ImGuiDataType_Double, vals, 2))
        {
            inst.on_value = vals[0];
            inst.off_value = vals[1];
        }
        break;
    }
    default:
        break;
    }
    ImGui::Separator();
    return ImGui::MenuItem("Remove");
}

void DrawInput(App& app, const InstrumentPanel& panel, Instrument& inst, ImVec2 size)
{
    ImGui::BeginDisabled(panel.edit || inst.sig == nullptr);
    switch (inst.kind)
    {
    case InstrumentKind::kButton:
    {
        const bool toggled_on = inst.toggle && inst.input == inst.on_value;
        if (toggled_on)
        {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetColorU32(ImGuiCol_CheckMark));
        }
        // An icon goes above the name inside the button.
        const bool icon = inst.icon < Icon::kCount;
        const bool clicked = ImGui::Button(std::format("{}{}", icon ? "\n" : "", Title(inst)).c_str(), size);
        if (toggled_on)
        {
            ImGui::PopStyleColor();
        }
        if (icon)
        {
            const ImVec2 rect_min = ImGui::GetItemRectMin();
            const ImVec2 rect_max = ImGui::GetItemRectMax();
            const float icon_size = ImGui::GetFontSize() * 1.5f;
            IconDraw(ImGui::GetWindowDrawList(), inst.icon, {(rect_min.x + rect_max.x - icon_size) * 0.5f, (rect_min.y + rect_max.y) * 0.5f - icon_size}, icon_size,
                      ImGui::GetColorU32(ImGuiCol_Text));
        }
        if (inst.toggle && clicked)
        {
            inst.input = toggled_on ? inst.off_value : inst.on_value;
            InstrumentSend(app, inst, inst.input);
        }
        else if (!inst.toggle && ImGui::IsItemActivated())
        {
            InstrumentSend(app, inst, inst.on_value);
        }
        else if (!inst.toggle && ImGui::IsItemDeactivated())
        {
            InstrumentSend(app, inst, inst.off_value);
        }
        break;
    }
    case InstrumentKind::kSlider:
    {
        DrawTitle(inst);
        const float font_size = ImGui::GetFontSize();
        bool moved = false;
        if (inst.vertical)
        {
            const float width = std::min(size.x, font_size * 2.5f);
            const float height = std::max(size.y - 2.0f * (font_size + ImGui::GetStyle().ItemSpacing.y), font_size * 2.0f);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (size.x - width) * 0.5f);
            moved = ImGui::VSliderScalar("##v", {width, height}, ImGuiDataType_Double, &inst.input, &inst.min, &inst.max, "%g");
        }
        else
        {
            ImGui::SetNextItemWidth(size.x);
            moved = ImGui::SliderScalar("##v", ImGuiDataType_Double, &inst.input, &inst.min, &inst.max, "%g");
        }
        if (moved)
        {
            inst.input = InstrumentSnap(inst, inst.input); // show what is sent
            InstrumentSend(app, inst, inst.input);
        }
        ImGui::TextDisabled("%s", ValueText(inst).c_str());
        break;
    }
    case InstrumentKind::kCheckbox:
    {
        bool checked = inst.input == inst.on_value;
        if (inst.icon < Icon::kCount)
        {
            const float font_size = ImGui::GetFontSize();
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            IconDraw(ImGui::GetWindowDrawList(), inst.icon, {pos.x, pos.y + ImGui::GetStyle().FramePadding.y}, font_size, ImGui::GetColorU32(ImGuiCol_Text));
            ImGui::Dummy({font_size, ImGui::GetFrameHeight()});
            ImGui::SameLine();
        }
        if (ImGui::Checkbox(Title(inst).c_str(), &checked))
        {
            inst.input = checked ? inst.on_value : inst.off_value;
            InstrumentSend(app, inst, inst.input);
        }
        ImGui::TextDisabled("%s", ValueText(inst).c_str());
        break;
    }
    case InstrumentKind::kKnob:
        DrawKnob(app, inst, size);
        break;
    case InstrumentKind::kLever:
        DrawLever(app, inst, size);
        break;
    default:
        break;
    }
    ImGui::EndDisabled();
}

void DrawDisplay(Instrument& inst, ImVec2 size)
{
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const float font_size = ImGui::GetFontSize();
    DrawTitle(inst);
    const ImVec2 top_left = ImGui::GetCursorScreenPos();
    size.y = std::max(size.y - font_size - ImGui::GetStyle().ItemSpacing.y, 4.0f);
    switch (inst.kind)
    {
    case InstrumentKind::kGauge:
        DrawGauge(draw_list, top_left, size, inst);
        break;
    case InstrumentKind::kBar:
        DrawBar(draw_list, top_left, inst.vertical ? size : ImVec2{size.x, std::min(size.y, font_size * 4.0f)}, inst);
        break;
    case InstrumentKind::kLed:
        DrawLed(draw_list, top_left, size, inst);
        break;
    case InstrumentKind::kNumeric:
    {
        DrawFitted(draw_list, top_left, {size.x * 0.95f, size.y * 0.9f}, size, ImGui::GetColorU32(ImGuiCol_CheckMark), ValueText(inst));
        break;
    }
    case InstrumentKind::kText:
    {
        // Always the DBC value name when there is one, even with "DBC value text" off.
        const std::string_view name = inst.has_value && inst.sig ? CanSignalValueName(*inst.sig, inst.raw) : std::string_view{};
        const std::string text = name.empty() ? ValueText(inst) : std::string(name);
        DrawFitted(draw_list, top_left, {size.x * 0.95f, size.y * 0.9f}, size, ImGui::GetColorU32(ImGuiCol_Text), text);
        break;
    }
    case InstrumentKind::kTrend:
    {
        ImGui::TextDisabled("%s", ValueText(inst).c_str());
        const ImVec2 plot{size.x, std::max(size.y - font_size - ImGui::GetStyle().ItemSpacing.y, 4.0f)};
        if (ImPlot::BeginPlot("##trend", plot, ImPlotFlags_CanvasOnly | ImPlotFlags_NoInputs | ImPlotFlags_NoFrame))
        {
            ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations | ImPlotAxisFlags_AutoFit,
                              ImPlotAxisFlags_NoDecorations | ImPlotAxisFlags_AutoFit);
            ImPlotSpec spec;
            spec.LineColor = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
            const bool full = inst.trend.size() >= static_cast<std::size_t>(inst.trend_len);
            spec.Offset = full ? static_cast<int>(inst.trend_head) : 0;
            ImPlot::PlotLine("##v", inst.trend.data(), static_cast<int>(inst.trend.size()), 1.0, 0.0, spec);
            ImPlot::EndPlot();
        }
        return;
    }
    default:
        break;
    }
    ImGui::Dummy(size);
}

} // namespace

std::string InstrumentValueText(const Instrument& inst)
{
    return ValueText(inst);
}

const char* InstrumentKindName(InstrumentKind kind) noexcept
{
    return kind < InstrumentKind::kCount ? kKindNames[static_cast<std::size_t>(kind)] : "";
}

void InstrumentPanelResolve(InstrumentPanel& panel, const Setup& setup)
{
    for (Instrument& inst : panel.items)
    {
        inst.msg = nullptr;
        inst.sig = nullptr;
        for (const SetupNetwork& net : setup.networks)
        {
            if (net.name != inst.network)
            {
                continue;
            }
            for (const auto& db : net.can_dbs)
            {
                if (const CanDbMessage* msg = CanDbFindMessage(*db, inst.raw_id))
                {
                    if (const CanDbSignal* sig = CanDbFindSignal(*msg, inst.signal); sig && !inst.sig)
                    {
                        inst.msg = msg;
                        inst.sig = sig;
                    }
                }
            }
        }
    }
}

void InstrumentPanelIngest(InstrumentPanel& panel, const Setup& setup, const Trace& trace)
{
    if (panel.trace_clears != trace.clears)
    {
        panel.trace_clears = trace.clears;
        for (Instrument& inst : panel.items)
        {
            inst.has_value = false;
            inst.trend.clear();
            inst.trend_head = 0;
        }
    }
    if (panel.setup_generation != setup.generation)
    {
        panel.setup_generation = setup.generation;
        InstrumentPanelResolve(panel, setup);
    }
    const uint64_t first = trace.file.empty() ? std::max(panel.next_index, trace.begin) : trace.end; // a file view is not live
    panel.next_index = trace.end;
    if (panel.items.empty())
    {
        return;
    }
    for (uint64_t i = first; i < trace.end; ++i)
    {
        const BusMessage& message = TraceAt(trace, i);
        const CanDbMessage* msg = message.type == BusType::kCan && message.errors == 0 ? SetupFindCanMessage(setup, message) : nullptr;
        if (msg == nullptr)
        {
            continue;
        }
        for (Instrument& inst : panel.items)
        {
            if (inst.msg != msg)
            {
                continue;
            }
            inst.frame = message;
            inst.has_frame = true;
            if (!CanSignalPresent(*msg, *inst.sig, message))
            {
                continue;
            }
            inst.raw = CanSignalExtractRaw(*inst.sig, message);
            inst.value = CanSignalRawToPhysical(*inst.sig, inst.raw);
            inst.has_value = true;
            if (InstrumentIsInput(inst.kind))
            {
                inst.input = inst.value; // the widget shows what is on the bus, also when another node sets it
            }
            if (inst.kind == InstrumentKind::kTrend)
            {
                PushTrend(inst, inst.value);
            }
        }
    }
}

BusMessage InstrumentEncode(const Instrument& inst, double physical)
{
    BusMessage message{};
    if (inst.has_frame)
    {
        message = inst.frame;
    }
    else
    {
        message.id = inst.msg->raw_id & kCanIdMaskExtended;
        message.flags = (inst.msg->raw_id & 0x80000000u) != 0 ? bus_flag::kExtended : 0;
        SetLength(message, inst.msg->dlc);
        if (message.len > 8)
        {
            message.flags |= bus_flag::kFd;
        }
    }
    message.flags &= static_cast<uint16_t>(~bus_flag::kTx);
    message.iface = inst.iface;
    message.ts_ns = 0;
    // ponytail: a muxed signal is sent in the last seen frame's mux slot; set the muxer too if panels need it.
    CanSignalInjectPhysical(*inst.sig, message, physical);
    return message;
}

double InstrumentLeverValue(const Instrument& inst, double frac)
{
    const double value = inst.min + std::clamp(frac, 0.0, 1.0) * (inst.max - inst.min);
    const std::vector<double> detents = LeverDetents(inst);
    if (detents.empty())
    {
        return InstrumentSnap(inst, value);
    }
    return *std::ranges::min_element(detents, {}, [value](double detent) { return std::abs(detent - value); });
}

double InstrumentSnap(const Instrument& inst, double physical)
{
    double snapped = std::clamp(physical, std::min(inst.min, inst.max), std::max(inst.min, inst.max));
    if (inst.sig != nullptr && inst.sig->value_type == SignalValueType::kInteger && inst.sig->factor != 0.0)
    {
        snapped = inst.sig->offset + std::round((snapped - inst.sig->offset) / inst.sig->factor) * inst.sig->factor;
    }
    return snapped;
}

void InstrumentPanelMove(InstrumentPanel& panel, std::size_t i, int col, int row)
{
    Instrument& a = panel.items[i];
    col = std::clamp(col, 0, 63);
    row = std::clamp(row, 0, 255);
    for (std::size_t j = 0; j < panel.items.size(); ++j)
    {
        Instrument& instrument = panel.items[j];
        if (j != i && col >= instrument.col && col < instrument.col + instrument.col_span && row >= instrument.row && row < instrument.row + instrument.row_span)
        {
            instrument.col = a.col;
            instrument.row = a.row;
            break;
        }
    }
    a.col = col;
    a.row = row;
    InstrumentPanelSettle(panel, i);
}

void InstrumentPanelSettle(InstrumentPanel& panel, std::size_t keep)
{
    const auto overlap = [](const Instrument& a, const Instrument& b)
    {
        return a.col < b.col + b.col_span && b.col < a.col + a.col_span && a.row < b.row + b.row_span && b.row < a.row + a.row_span;
    };
    std::vector<std::size_t> order(panel.items.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    if (keep < order.size())
    {
        std::rotate(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(keep), order.begin() + static_cast<std::ptrdiff_t>(keep) + 1);
    }
    for (std::size_t k = 0; k < order.size(); ++k)
    {
        Instrument& instrument = panel.items[order[k]];
        instrument.col_span = std::min(instrument.col_span, panel.columns);
        instrument.col = std::clamp(instrument.col, 0, panel.columns - instrument.col_span);
        while (std::any_of(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(k),
                           [&](std::size_t j) { return overlap(instrument, panel.items[j]); }))
        {
            ++instrument.row;
        }
    }
}

void InstrumentResize(Instrument& inst, int col_span, int row_span)
{
    inst.col_span = std::clamp(col_span, 1, 16);
    inst.row_span = std::clamp(row_span, 1, 16);
}

GaugeLayout InstrumentGaugeLayout(float width, float height, float font_size, float value_w, float lo_w, float hi_w)
{
    constexpr float kPad = 3.0f;
    constexpr float kD = 0.7071068f + 0.05f; // arc end at 45 degrees, plus half the bezel width
    GaugeLayout gauge_layout;
    const float r_plain = std::max(std::min(width * 0.5f, (height - kPad) * 0.5f) - kPad, 4.0f);
    // Labels hang outside the arc ends, below-left and below-right of the dial.
    const float r_labels = std::min({(width * 0.5f - std::max(lo_w, hi_w) - 2.0f) / kD, (height - kPad - font_size - 2.0f) / (1.0f + kD), r_plain});
    gauge_layout.scale_labels = r_labels >= std::max(r_plain * 0.6f, font_size);
    gauge_layout.r = gauge_layout.scale_labels ? r_labels : r_plain;
    gauge_layout.cx = width * 0.5f;
    gauge_layout.cy = kPad + gauge_layout.r;
    if (gauge_layout.scale_labels)
    {
        const float x = gauge_layout.r * kD + 2.0f;
        const float y = gauge_layout.cy + gauge_layout.r * kD + 2.0f;
        gauge_layout.lo = {gauge_layout.cx - x - lo_w, y, gauge_layout.cx - x, y + font_size};
        gauge_layout.hi = {gauge_layout.cx + x, y, gauge_layout.cx + x + hi_w, y + font_size};
    }
    // In the wedge under the scale's ends, where the needle never points: top 0.45r, height <= 0.3r,
    // half width <= 0.45r. Grows with the dial.
    gauge_layout.value_scale = std::min(gauge_layout.r * 0.3f / font_size, gauge_layout.r * 0.9f / std::max(value_w, 1.0f));
    float value_y = gauge_layout.cy + gauge_layout.r * 0.45f;
    if (gauge_layout.value_scale < 0.8f) // too small to read inside: under a smaller dial at the UI size
    {
        gauge_layout.value_scale = std::min(1.0f, (width - 2.0f * kPad) / std::max(value_w, 1.0f));
        gauge_layout.scale_labels = false;
        gauge_layout.r = std::max(std::min(width * 0.5f - kPad, (height - 3.0f * kPad - font_size * gauge_layout.value_scale) * 0.5f), 2.0f);
        gauge_layout.cy = kPad + gauge_layout.r;
        value_y = gauge_layout.cy + gauge_layout.r + kPad;
    }
    const float value_width = value_w * gauge_layout.value_scale;
    gauge_layout.value = {gauge_layout.cx - value_width * 0.5f, value_y, gauge_layout.cx + value_width * 0.5f, value_y + font_size * gauge_layout.value_scale};
    return gauge_layout;
}

bool InstrumentSend(App& app, Instrument& inst, double physical)
{
    if (inst.sig == nullptr || inst.iface >= app.ifaces.size())
    {
        return false;
    }
    const BusMessage message = InstrumentEncode(inst, physical);
    inst.frame = message; // the next press builds on this, even before the TX echo arrives
    inst.has_frame = true;
    return IfaceSend(app.ifaces[inst.iface], message);
}

void DrawInstrumentPanel(App& app, const WorkspaceTab& tab, InstrumentPanel& panel)
{
    if (!panel.open)
    {
        return;
    }
    ImGui::SetNextWindowSize({ImGui::GetFontSize() * 40.0f, ImGui::GetFontSize() * 26.0f}, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(WorkspaceWindowName(tab, "Instrument Panel").c_str(), &panel.open))
    {
        ImGui::End();
        return;
    }
    const float font_size = ImGui::GetFontSize();
    if (ImGui::RadioButton("Edit", panel.edit))
    {
        panel.edit = true;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Run", !panel.edit))
    {
        panel.edit = false;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!panel.edit);
    if (ImGui::Button("Add..."))
    {
        ImGui::OpenPopup("add");
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(font_size * 6.0f);
    if (ImGui::InputInt("Columns", &panel.columns))
    {
        panel.columns = std::clamp(panel.columns, 1, 64);
        InstrumentPanelSettle(panel);
    }
    ImGui::EndDisabled();
    if (ImGui::BeginPopup("add"))
    {
        for (std::size_t k = 0; k < kKindNames.size(); ++k)
        {
            if (ImGui::MenuItem(kKindNames[k]))
            {
                int row = 0;
                for (const Instrument& inst : panel.items)
                {
                    row = std::max(row, inst.row + inst.row_span);
                }
                panel.items.push_back({.kind = static_cast<InstrumentKind>(k), .row = row});
            }
        }
        ImGui::EndPopup();
    }
    ImGui::Separator();

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float cell_w = std::max(ImGui::GetContentRegionAvail().x / static_cast<float>(panel.columns), font_size * 3.0f);
    const float cell_h = font_size * 7.0f;
    const float gap = ImGui::GetStyle().ItemSpacing.x * 0.5f;
    ImVec2 extent{0.0f, 0.0f};
    int remove = -1;
    // Edit-mode drag of one widget: move by its frame, resize by its bottom-right corner.
    struct Drag
    {
        int item = -1;
        bool resize = false;
        bool drop = false;
        int a = 0; // col / col_span
        int b = 0; // row / row_span
    } drag;
    for (std::size_t i = 0; i < panel.items.size(); ++i)
    {
        Instrument& inst = panel.items[i];
        const ImVec2 pos{origin.x + static_cast<float>(inst.col) * cell_w, origin.y + static_cast<float>(inst.row) * cell_h};
        const ImVec2 size{static_cast<float>(inst.col_span) * cell_w - gap, static_cast<float>(inst.row_span) * cell_h - gap};
        extent = {std::max(extent.x, pos.x + size.x - origin.x), std::max(extent.y, pos.y + size.y - origin.y)};
        ImGui::SetCursorScreenPos(pos);
        ImGui::PushID(static_cast<int>(i));
        // A bulkhead plate, the same in both themes, so its text is light in both. Rimless; the
        // accent rim only marks the cells in Edit mode.
        // The theme's colours, for the properties popup and the tooltip (plain theme windows).
        const std::array<ImVec4, 4> theme = {ImGui::GetStyleColorVec4(ImGuiCol_Border), ImGui::GetStyleColorVec4(ImGuiCol_ChildBg),
                                             ImGui::GetStyleColorVec4(ImGuiCol_Text), ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)};
        const auto push_theme = [&]
        {
            constexpr std::array kCols{ImGuiCol_Border, ImGuiCol_ChildBg, ImGuiCol_Text, ImGuiCol_TextDisabled};
            for (std::size_t k = 0; k < kCols.size(); ++k)
            {
                ImGui::PushStyleColor(kCols[k], theme[k]);
            }
        };
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::GetColorU32(ImGuiCol_CheckMark));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kPlateBottom);
        ImGui::PushStyleColor(ImGuiCol_Text, kPlateText);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, kPlateTextDim);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, std::max(1.5f, font_size / 10.0f));
        if (ImGui::BeginChild("cell", size, panel.edit ? ImGuiChildFlags_Borders : ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        {
            ImGui::GetWindowDrawList()->AddRectFilledMultiColor({pos.x + 2.0f, pos.y + 2.0f}, {pos.x + size.x - 2.0f, pos.y + size.y - 2.0f},
                                                                kPlateTop, kPlateTop, kPlateBottom, kPlateBottom);
            if (panel.edit)
            {
                // Submitted before the content so they own the hover; the grip first, it sits on top.
                const float grip = font_size * 0.8f;
                const ImVec2 corner{pos.x + size.x, pos.y + size.y};
                for (const bool resize : {true, false})
                {
                    ImGui::SetCursorScreenPos(resize ? ImVec2{corner.x - grip, corner.y - grip} : pos);
                    ImGui::InvisibleButton(resize ? "##resize" : "##move", resize ? ImVec2{grip, grip} : size);
                    if (ImGui::IsItemHovered() || ImGui::IsItemActive())
                    {
                        ImGui::SetMouseCursor(resize ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeAll);
                    }
                    if (ImGui::IsItemActive() || ImGui::IsItemDeactivated())
                    {
                        const ImVec2 delta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
                        const int delta_cols = static_cast<int>(std::lround(delta.x / cell_w));
                        const int delta_rows = static_cast<int>(std::lround(delta.y / cell_h));
                        drag = {static_cast<int>(i), resize, ImGui::IsItemDeactivated(),
                                resize ? inst.col_span + delta_cols : inst.col + delta_cols, resize ? inst.row_span + delta_rows : inst.row + delta_rows};
                    }
                }
                ImGui::GetWindowDrawList()->AddTriangleFilled({corner.x - grip, corner.y - 1.0f}, {corner.x - 1.0f, corner.y - grip},
                                                              {corner.x - 1.0f, corner.y - 1.0f}, kDialBrass);
                ImGui::SetCursorPos(ImGui::GetStyle().WindowPadding);
            }
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            if (InstrumentIsInput(inst.kind))
            {
                const bool fill = inst.kind == InstrumentKind::kButton || inst.kind == InstrumentKind::kKnob
                                  || inst.kind == InstrumentKind::kLever || (inst.kind == InstrumentKind::kSlider && inst.vertical);
                DrawInput(app, panel, inst, {avail.x, fill ? avail.y : 0.0f});
            }
            else
            {
                DrawDisplay(inst, avail);
            }
            if (inst.sig == nullptr && (inst.kind == InstrumentKind::kButton || inst.kind == InstrumentKind::kCheckbox))
            {
                ImGui::SetCursorPos({ImGui::GetStyle().WindowPadding.x, ImGui::GetStyle().WindowPadding.y + font_size * 1.2f});
                ImGui::TextDisabled("%s (right-click to bind)", InstrumentKindName(inst.kind));
            }
            push_theme(); // the plate's light text would vanish on a light-theme popup
            if (ImGui::BeginPopupContextWindow("props"))
            {
                if (DrawProperties(app, panel, inst))
                {
                    remove = static_cast<int>(i);
                }
                ImGui::EndPopup();
            }
            if (inst.has_value && ImGui::IsWindowHovered() && !ImGui::IsAnyItemActive())
            {
                ImGui::SetTooltip("%s.%s = %s", inst.msg ? inst.msg->name.c_str() : "?", inst.signal.c_str(), ValueText(inst).c_str());
            }
            ImGui::PopStyleColor(4);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);
        ImGui::PopID();
    }
    if (drag.item >= 0)
    {
        const auto drag_index = static_cast<std::size_t>(drag.item);
        Instrument instrument = panel.items[drag_index]; // drop target, for the highlight
        if (drag.resize)
        {
            InstrumentResize(instrument, drag.a, drag.b);
        }
        else
        {
            instrument.col = std::clamp(drag.a, 0, 63);
            instrument.row = std::clamp(drag.b, 0, 255);
        }
        const ImVec2 target_min{origin.x + static_cast<float>(instrument.col) * cell_w, origin.y + static_cast<float>(instrument.row) * cell_h};
        const ImVec2 target_max{target_min.x + static_cast<float>(instrument.col_span) * cell_w - gap, target_min.y + static_cast<float>(instrument.row_span) * cell_h - gap};
        ImDrawList* draw_list = ImGui::GetForegroundDrawList();
        draw_list->AddRectFilled(target_min, target_max, ImGui::GetColorU32(ImGuiCol_CheckMark, 0.2f), 4.0f);
        draw_list->AddRect(target_min, target_max, ImGui::GetColorU32(ImGuiCol_CheckMark), 4.0f, 0, 2.0f);
        if (drag.drop && drag.resize)
        {
            InstrumentResize(panel.items[drag_index], drag.a, drag.b);
            InstrumentPanelSettle(panel, drag_index);
        }
        else if (drag.drop)
        {
            InstrumentPanelMove(panel, drag_index, drag.a, drag.b);
        }
    }
    if (remove >= 0)
    {
        panel.items.erase(panel.items.begin() + remove);
    }
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(extent); // the window scrolls to the lowest widget
    if (panel.items.empty())
    {
        ImGui::TextDisabled("Add a widget, then right-click it to bind a signal.");
    }
    ImGui::End();
}

void InstrumentPanelSaveXml(const InstrumentPanel& panel, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    el.append_attribute("columns") = panel.columns;
    el.append_attribute("edit") = panel.edit;
    for (const Instrument& inst : panel.items)
    {
        pugi::xml_node element = el.append_child("instrument");
        element.append_attribute("kind") = InstrumentKindName(inst.kind);
        element.append_attribute("label") = inst.label.c_str();
        if (inst.icon < Icon::kCount)
        {
            element.append_attribute("icon") = PanelIconName(inst.icon);
        }
        element.append_attribute("col") = inst.col;
        element.append_attribute("row") = inst.row;
        element.append_attribute("colspan") = inst.col_span;
        element.append_attribute("rowspan") = inst.row_span;
        element.append_attribute("network") = inst.network.c_str();
        element.append_attribute("id") = inst.raw_id;
        element.append_attribute("signal") = inst.signal.c_str();
        if (inst.iface < ifaces.size())
        {
            element.append_attribute("driver") = ifaces[inst.iface].ops ? ifaces[inst.iface].ops->name : "";
            element.append_attribute("interface") = ifaces[inst.iface].info.name.c_str();
        }
        element.append_attribute("min") = inst.min;
        element.append_attribute("max") = inst.max;
        element.append_attribute("red") = inst.red_from;
        element.append_attribute("vertical") = inst.vertical;
        element.append_attribute("led") = kLedNames[static_cast<std::size_t>(inst.led)];
        element.append_attribute("threshold") = inst.threshold;
        element.append_attribute("toggle") = inst.toggle;
        element.append_attribute("on") = inst.on_value;
        element.append_attribute("off") = inst.off_value;
        element.append_attribute("samples") = inst.trend_len;
        element.append_attribute("decimals") = inst.decimals;
        element.append_attribute("names") = inst.names;
        element.append_attribute("numbers") = inst.numbers;
    }
}

void InstrumentPanelLoadXml(InstrumentPanel& panel, const std::deque<Iface>& ifaces, pugi::xml_node el)
{
    panel.columns = std::clamp(el.attribute("columns").as_int(4), 1, 64);
    panel.edit = el.attribute("edit").as_bool(true);
    panel.items.clear();
    panel.setup_generation = UINT64_MAX;
    for (const pugi::xml_node element : el.children("instrument"))
    {
        const std::string_view kind = element.attribute("kind").as_string();
        const auto kind_match = std::ranges::find(kKindNames, kind);
        if (kind_match == kKindNames.end())
        {
            continue; // unknown widget from a newer version
        }
        const std::string_view led = element.attribute("led").as_string();
        const auto led_match = std::ranges::find(kLedNames, led);
        const int index = IfacesFind(ifaces, element.attribute("driver").as_string(), element.attribute("interface").as_string());
        panel.items.push_back({
            .kind = static_cast<InstrumentKind>(kind_match - kKindNames.begin()),
            .label = element.attribute("label").as_string(),
            .icon = PanelIconFromName(element.attribute("icon").as_string()),
            .col = std::clamp(element.attribute("col").as_int(), 0, 63),
            .row = std::clamp(element.attribute("row").as_int(), 0, 255),
            .col_span = std::clamp(element.attribute("colspan").as_int(1), 1, 16),
            .row_span = std::clamp(element.attribute("rowspan").as_int(1), 1, 16),
            .network = element.attribute("network").as_string(),
            .raw_id = element.attribute("id").as_uint(),
            .signal = element.attribute("signal").as_string(),
            .iface = static_cast<uint16_t>(index >= 0 ? index : UINT16_MAX),
            .min = element.attribute("min").as_double(0.0),
            .max = element.attribute("max").as_double(100.0),
            .red_from = element.attribute("red").as_double(80.0),
            .vertical = element.attribute("vertical").as_bool(),
            .led = led_match != kLedNames.end() ? static_cast<LedCondition>(led_match - kLedNames.begin()) : LedCondition::kNonZero,
            .threshold = element.attribute("threshold").as_double(),
            .toggle = element.attribute("toggle").as_bool(),
            .on_value = element.attribute("on").as_double(1.0),
            .off_value = element.attribute("off").as_double(0.0),
            .trend_len = std::clamp(element.attribute("samples").as_int(100), 2, 10000),
            .decimals = std::clamp(element.attribute("decimals").as_int(-1), -1, 9),
            .names = element.attribute("names").as_bool(true),
            .numbers = element.attribute("numbers").as_bool(true),
        });
    }
}
