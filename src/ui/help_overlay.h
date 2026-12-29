#pragma once

#include <imgui.h> // ImVec2

// "?" help overlay: every global shortcut (from the main menu's command table) and the vim
// motions (ui/vim_nav.h). "?" toggles it (typed character, any keyboard layout) while no text
// field has input and no popup is open; Esc or a click outside closes it. Costs nothing while closed.
// Call once per frame at the root of the frame (app_frame).
struct App;
struct MainMenu;
void draw_help_overlay(const MainMenu& menu);

// Opens the overlay from anywhere (Help > Keyboard shortcuts).
void help_overlay_open();

[[nodiscard]] bool help_overlay_is_open();

// "Meet the Kraken": a floating checklist from a cold start to decoded traffic (interfaces,
// database, start), each step with its current state and the button that does it. Opened by the
// control bar's Meet the Kraken button and the Help menu.
void getting_started_open();
void draw_getting_started(App& app);

// The very first start: a tentacle rises out of the control bar's water and points at the Meet the
// Kraken button until the checklist is opened. The bar draws it with the button's rectangle and its
// water line (screen coordinates); it sways for hint_animation seconds after the start, then moves
// only on frames drawn for something else (main.cpp keeps frames coming while it animates).
inline constexpr double hint_animation = 30.0;
void getting_started_hint();
[[nodiscard]] bool getting_started_hint_animating();
void draw_getting_started_hint(ImVec2 min, ImVec2 max, float sea);
