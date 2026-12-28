#pragma once

// Headless ImGui context for tests: no platform/renderer backend, 800x600 display, 60 fps.
// Feed input with io.AddInputCharacter / io.AddKeyEvent, then ImGui::NewFrame() ... EndFrame().
// Same config flags as main.cpp, so keyboard nav and docking behave as in the app.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <imgui.h>
#include <implot.h>

#include "drivers/driver.h" // the shared fake driver below
#include "ui/theme.h"       // theme_test and the font-dependent windows

// Shared fake bus driver: opens, counts every send in fake_sent (per test binary), and read
// sleeps like an idle bus so the listener thread does not spin.
inline std::atomic<int> fake_sent{0};

inline const DriverOps kFakeDriver = {
    .name = "Fake",
    .open = [](Iface&, const IfaceConfig&) { return true; },
    .close = [](Iface&) {},
    .send = [](Iface&, const BusMessage&) { ++fake_sent; return true; },
    .read =
        [](Iface&, BusMessage*, int, int timeout_ms)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 5)));
        return 0;
    },
};

// The same driver with the link down: open is refused, nothing is sent.
inline const DriverOps kFakeDownDriver = {
    .name = "Fake",
    .open = [](Iface&, const IfaceConfig&) { return false; },
    .close = [](Iface&) {},
    .send = [](Iface&, const BusMessage&) { return false; },
    .read = [](Iface&, BusMessage*, int, int) { return 0; },
};

struct UiTest
{
    // docking: ImGuiConfigFlags_DockingEnable (workspace tabs, layouts). implot: an ImPlot context
    // too (Graph windows).
    explicit UiTest(ImVec2 display = ImVec2(800.0f, 600.0f), bool docking = true, bool implot = false)
    {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = display;
        io.DeltaTime = 1.0f / 60.0f;
        io.IniFilename = nullptr;
        io.ConfigMacOSXBehaviors = false; // on macOS ImGui swaps Ctrl and Cmd; the tests send Ctrl as on Linux
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | (docking ? ImGuiConfigFlags_DockingEnable : 0);
        // No renderer backend: ImGui 1.92 then wants a pre-built atlas (RendererHasTextures off).
        unsigned char* pixels = nullptr;
        int width = 0;
        int height = 0;
        io.Fonts->GetTexDataAsAlpha8(&pixels, &width, &height);
        // The clipboard stays inside the test: on Windows ImGui's default is the real one, shared
        // with every other test process and whatever the user copies meanwhile.
        ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
        pio.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) { Clipboard() = text; };
        pio.Platform_GetClipboardTextFn = [](ImGuiContext*) { return Clipboard().c_str(); };
        if (implot)
        {
            ImPlot::CreateContext();
        }
    }
    ~UiTest()
    {
        if (ImPlot::GetCurrentContext() != nullptr)
        {
            ImPlot::DestroyContext();
        }
        ImGui::DestroyContext();
    }
    static std::string& Clipboard()
    {
        static std::string text;
        return text;
    }
    UiTest(const UiTest&) = delete;
    UiTest& operator=(const UiTest&) = delete;
};
