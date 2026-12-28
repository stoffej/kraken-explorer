// Instrument Panel window: display and input widgets bound to DBC signals, placed on a grid.
// Plain data plus free functions. No <imgui.h> here: app.h includes this header.

#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "core/bus_message.h"
#include "ui/icons.h"
#include "ui/signal_search.h"

struct App;
struct CanDbMessage;
struct CanDbSignal;
struct Iface;
struct Setup;
struct Trace;
struct WorkspaceTab;
namespace pugi
{
class xml_node;
}

// Display widgets first, then input widgets (InstrumentIsInput). Saved by name, so the order may change.
enum class InstrumentKind : uint8_t { kGauge, kBar, kLed, kNumeric, kText, kTrend, kButton, kSlider, kCheckbox, kKnob, kLever, kCount };
// LED lit when: value != 0, value > threshold, value < threshold.
enum class LedCondition : uint8_t { kNonZero, kAbove, kBelow };

[[nodiscard]] const char* InstrumentKindName(InstrumentKind kind) noexcept;
// The reading as shown: the DBC value text (if names and the value has one), else the number with
// `decimals` (or the DBC's resolution) and the unit; "-" before the first value.
[[nodiscard]] std::string InstrumentValueText(const struct Instrument& inst);
[[nodiscard]] constexpr bool InstrumentIsInput(InstrumentKind kind) noexcept
{
    return kind >= InstrumentKind::kButton && kind < InstrumentKind::kCount;
}

struct Instrument
{
    InstrumentKind kind = InstrumentKind::kGauge;
    std::string label;          // empty: the signal name
    Icon icon = Icon::kCount;    // left of the title; Count: none
    int col = 0;                // grid cell of the top-left corner
    int row = 0;
    int col_span = 1;
    int row_span = 1;
    // Binding: network + DBC raw id + signal name, re-resolved when Setup::generation changes.
    std::string network;
    uint32_t raw_id = 0;
    std::string signal;
    const CanDbMessage* msg = nullptr;
    const CanDbSignal* sig = nullptr;
    uint16_t iface = UINT16_MAX; // input widgets: App::ifaces index to send on
    double min = 0.0;            // gauge / bar / slider scale
    double max = 100.0;
    double red_from = 80.0;      // gauge red zone [red_from, max]; >= max = none
    bool vertical = false;       // bar, slider
    LedCondition led = LedCondition::kNonZero;
    double threshold = 0.0;      // LED Above / Below
    bool toggle = false;         // button: latching instead of momentary
    double on_value = 1.0;       // button / checkbox physical values sent
    double off_value = 0.0;
    int trend_len = 100;         // trend: samples kept
    int decimals = -1;           // digits after the point; -1: from the DBC factor (CanSignalFormat)
    bool names = true;           // a value with a DBC value-table entry shows its text
    bool numbers = true;         // gauge: the value and the scale's min / max as text
    // Runtime, not saved.
    bool has_value = false;
    double value = 0.0;          // last physical value
    uint64_t raw = 0;            // its raw value (value-table lookup)
    BusMessage frame{};          // last frame of the bound message: base for sending (keeps the other signals)
    bool has_frame = false;
    double input = 0.0;          // slider / knob position, button + checkbox state; follows the received value
    std::vector<float> trend;    // ring buffer of trend_len values
    std::size_t trend_head = 0;
};

struct InstrumentPanel
{
    bool open = false;
    bool edit = true;            // Edit: layout + properties, inputs do not send. Run: inputs send.
    int columns = 4;
    std::vector<Instrument> items;
    std::string search;          // signal picker filter
    SignalSearch picker{.can_only = true, .list_all = true}; // fuzzy ranking of `search`; widgets bind signals that may not be on the bus yet
    uint64_t next_index = 0;     // next trace index to decode
    uint64_t trace_clears = 0;
    uint64_t setup_generation = UINT64_MAX; // forces a resolve on the first ingest
};

// Clamps `physical` to [min, max] and, for an integer signal, rounds it to the signal's resolution
// (offset + n * factor).
[[nodiscard]] double InstrumentSnap(const Instrument& inst, double physical);
// Lever value at `frac` (0 = bottom = min, 1 = top = max): the nearest DBC
// value-table entry inside min..max when the signal has some (its detents), otherwise snapped.
[[nodiscard]] double InstrumentLeverValue(const Instrument& inst, double frac);
// Edit-mode layout: moves item `i` to cell (col, row); an item covering that cell takes i's old place.
void InstrumentPanelMove(InstrumentPanel& panel, std::size_t i, int col, int row);
// No widget overlaps another or sticks out past `columns`: item `keep` stays (clamped into the
// columns), the others in order move down to the first free row. Run after every move / resize.
void InstrumentPanelSettle(InstrumentPanel& panel, std::size_t keep = SIZE_MAX);
void InstrumentResize(Instrument& inst, int col_span, int row_span);

// Gauge layout inside a w x h area (below the title line), relative to its top-left. Text widths
// are measured at font size fs. The value sits below the dial centre inside the dial, scaled by
// value_scale; the min / max labels sit outside the arc ends and are dropped when they don't fit.
struct InstrumentRect
{
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
};
struct GaugeLayout
{
    float cx = 0.0f;
    float cy = 0.0f;
    float r = 0.0f;
    float value_scale = 1.0f; // >= 0.8 (or the cell width): inside the dial, or under it on a small one
    InstrumentRect value;
    bool scale_labels = false;
    InstrumentRect lo;
    InstrumentRect hi;
};
[[nodiscard]] GaugeLayout InstrumentGaugeLayout(float width, float height, float font_size, float value_w, float lo_w, float hi_w);

// Re-resolves every binding against `setup`; unresolved instruments stay (shown unbound).
void InstrumentPanelResolve(InstrumentPanel& panel, const Setup& setup);
// Decodes the trace frames appended since the last call into the instruments' last values; an
// input widget's position (Instrument::input) follows them too, so it shows what is on the bus.
// O(new frames x instruments); drawing never touches the trace.
void InstrumentPanelIngest(InstrumentPanel& panel, const Setup& setup, const Trace& trace);
// Frame that sets the instrument's signal to `physical`: the last seen frame of its message,
// otherwise a zeroed frame of the DBC length. Requires a resolved binding.
[[nodiscard]] BusMessage InstrumentEncode(const Instrument& inst, double physical);
// Encodes and sends on inst.iface. False when unbound, no interface, or iface_send fails.
bool InstrumentSend(App& app, Instrument& inst, double physical);

// The "Instrument Panel" window of `tab` while p.open.
void DrawInstrumentPanel(App& app, const WorkspaceTab& tab, InstrumentPanel& panel);

// Workspace persistence; the interface is saved as driver + name and resolved on load.
void InstrumentPanelSaveXml(const InstrumentPanel& panel, const std::deque<Iface>& ifaces, pugi::xml_node el);
void InstrumentPanelLoadXml(InstrumentPanel& panel, const std::deque<Iface>& ifaces, pugi::xml_node el);
