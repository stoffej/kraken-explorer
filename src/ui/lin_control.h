#pragma once

// LIN Control window (the old LinControlWindow): one row per LIN interface of the setup with
// schedule table, Sleep and Wakeup, plus a list of diagnostic requests sent on double-click.

#include <cstdint>
#include <deque>
#include <span>
#include <vector>

#include "ui/diag_dialog.h"

struct App;
struct Iface;
struct WorkspaceTab;
namespace pugi
{
class xml_node;
}

// Driver LIN calls guarded like iface_send: shared lock on io_mutex, only while the interface
// is open and the driver supports the call. False when nothing was sent.
bool LinSendSleepWakeup(Iface& iface, bool wakeup);
bool LinSendSetSchedule(Iface& iface, uint8_t table);
bool LinSendDiagRequest(Iface& iface, uint8_t nad, std::span<const uint8_t> data);

// Combo of the setup's LIN interfaces ("<network>: <interface>"); iface = App::ifaces index.
bool DrawLinIfaceCombo(const char* id, App& app, uint16_t& iface);

// State of one tab's LIN Control window.
struct LinControl
{
    bool open = false;
    std::vector<LinDiagRequest> requests;
    int selected = -1;
    DiagDialogState dialog;
};

// The "LIN Control" window of `tab` while lc.open.
void DrawLinControl(App& app, const WorkspaceTab& tab, LinControl& lin_control);

// Workspace persistence: one <DiagRequest name driver interface nad data/> per request, the
// interface resolved by driver + name against ifaces on load (UINT16_MAX when missing).
void LinControlSaveXml(const LinControl& lin_control, const std::deque<Iface>& ifaces, pugi::xml_node element);
void LinControlLoadXml(LinControl& lin_control, const std::deque<Iface>& ifaces, pugi::xml_node element);
