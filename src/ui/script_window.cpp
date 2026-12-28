#include "ui/script_window.h"

#include <algorithm>
#include <cfloat>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>

#include <imgui.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/python_engine.h"
#include "ui/workspace_tabs.h"

// The bundled example scripts: examples/ of a source-tree build (build/src/../..), examples/
// next to the executable (the Windows zip, and a Windows build tree: the sources are elsewhere),
// Resources/examples of the macOS .app, /usr/share/kraken-explorer/examples when installed;
// empty (last used dir) when none exists.
std::string ExamplesDir()
{
    std::error_code ec;
    const std::filesystem::path exe = PlatformExePath();
    for (const std::filesystem::path dir : {exe.parent_path() / "../../examples", exe.parent_path() / "examples", exe.parent_path() / "../Resources/examples",
                                            std::filesystem::path("/usr/share/kraken-explorer/examples")})
    {
        if (std::filesystem::is_directory(dir, ec))
        {
            return std::filesystem::weakly_canonical(dir, ec).string();
        }
    }
    return {};
}

namespace
{

void ReloadIfModified(ScriptWindowState& script_window)
{
    if (script_window.file_path.empty())
    {
        return;
    }
    std::error_code ec;
    const auto modified = std::filesystem::last_write_time(script_window.file_path, ec);
    if (!ec && modified > script_window.loaded_time)
    {
        ScriptWindowLoadFile(script_window, script_window.file_path);
    }
}

std::vector<FileFilter> ScriptFilters()
{
    return {{"Python Files (*.py)", "*.py"}, {"All Files", "*"}};
}

void SaveAs(ScriptWindowState& script_window, const std::string& path)
{
    std::ofstream out(path, std::ios::binary);
    if (!out)
    {
        LogError(std::format("Cannot write {}", path));
        return;
    }
    out << script_window.code;
    script_window.file_path = path;
    std::error_code ec;
    script_window.loaded_time = std::filesystem::last_write_time(path, ec);
}

void DrawConsole(App& app, ScriptWindowState& script_window, ImVec2 size)
{
    PyState& py = app.python;
    bool changed = false;
    {
        const std::lock_guard lock(py.mutex); // the script's print() waits one draw
        if (py.console_total != script_window.console_seen)
        {
            script_window.console_seen = py.console_total;
            script_window.console_text.clear();
            for (const PyConsoleRun& run : py.console)
            {
                script_window.console_text += run.text;
            }
            changed = true;
        }
    }
    // ponytail: stderr loses its red in the text box; colour runs need a custom widget.
    ImGui::PushFont(app.fonts.mono, 0.0f);
    DrawConsoleBox("##console", script_window.console_text, size.x, size.y, changed, script_window.console_follow, script_window.console_active);
    ImGui::PopFont();
}

} // namespace

void DrawConsoleBox(const char* id, std::string& text, float width, float height, bool changed, bool& follow, bool& active)
{
    if (follow && !active)
    {
        ImGui::SetNextWindowScroll(ImVec2(-1.0f, 1e9f)); // clamped; FLT_MAX means "no target"
    }
    follow = changed;
    ImGui::InputTextMultiline(id, &text, ImVec2(width, height), ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap);
    active = ImGui::IsItemActive();
    ImGui::GetCurrentContext()->NextWindowData.ClearFlags(); // a clipped box never took the scroll
}

bool ScriptWindowCodeSaved(const ScriptWindowState& script_window)
{
    if (script_window.code.empty())
    {
        return true;
    }
    std::ifstream file(script_window.file_path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return !script_window.file_path.empty() && file && text.str() == script_window.code;
}

bool ScriptWindowLoadFile(ScriptWindowState& script_window, const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        LogError(std::format("Cannot read script {}", path));
        return false;
    }
    std::ostringstream text;
    text << file.rdbuf();
    script_window.code = text.str();
    script_window.file_path = path;
    std::error_code ec;
    script_window.loaded_time = std::filesystem::last_write_time(path, ec);
    return true;
}

void ScriptWindowRun(App& app, ScriptWindowState& script_window)
{
    ReloadIfModified(script_window);
    PythonRun(app, app.python, script_window.code, script_window.file_path.empty() ? "<script>" : std::filesystem::path(script_window.file_path).filename().string());
}

void DrawScriptWindow(App& app, ScriptWindowState& script_window, const WorkspaceTab& tab)
{
    PyState& py = app.python;
    PythonPoll(py);
    if (app.measuring != script_window.was_measuring)
    {
        script_window.was_measuring = app.measuring;
        if (app.measuring && script_window.autorun && !py.running)
        {
            ScriptWindowRun(app, script_window);
        }
        else if (!app.measuring && py.running)
        {
            PythonStop(py);
        }
    }

    if (!ImGui::Begin(WorkspaceWindowName(tab, "Python Script").c_str()))
    {
        ImGui::End();
        return;
    }
    const bool running = py.running;
    ImGui::BeginDisabled(running);
    if (ImGui::Button("Run"))
    {
        ScriptWindowRun(app, script_window);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!running || py.stop_requested);
    if (ImGui::Button("Stop"))
    {
        PythonStop(py);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("AutoRun", &script_window.autorun);
    ImGui::SetItemTooltip("Start script with measurement");
    // Load / Save / Clear right-aligned, as the old toolbar stretch.
    const float right = ImGui::CalcTextSize("Load").x + ImGui::CalcTextSize("Save").x + ImGui::CalcTextSize("Clear").x
                        + 6.0f * ImGui::GetStyle().FramePadding.x + 2.0f * ImGui::GetStyle().ItemSpacing.x;
    // The cursor is already on the next line here, so measure AutoRun's end; too narrow (large text) wraps.
    const float after = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetScrollX() + ImGui::GetStyle().ItemSpacing.x;
    const float target = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - right;
    if (target >= after)
    {
        ImGui::SameLine(target);
    }
    if (ImGui::Button("Load"))
    {
        FileDialogOpen(script_window.file_dialog, FileDialogMode::kOpen, "Load Python Script",
                         script_window.file_path.empty() ? ExamplesDir() : script_window.file_path, ScriptFilters());
    }
    ImGui::SameLine();
    if (ImGui::Button("Save"))
    {
        FileDialogOpen(script_window.file_dialog, FileDialogMode::kSave, "Save Python Script", script_window.file_path, ScriptFilters());
    }
    for (const auto& path : FileDialogDraw(script_window.file_dialog))
    {
        if (script_window.file_dialog.mode == FileDialogMode::kSave)
        {
            SaveAs(script_window, path);
        }
        else
        {
            ScriptWindowLoadFile(script_window, path);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Clear"))
    {
        PythonConsoleClear(py);
    }
    ImGui::SameLine();
    if (ImGui::Button("Copy output"))
    {
        ImGui::SetClipboardText(script_window.console_text.c_str());
    }
    ImGui::SetItemTooltip("The whole console to the clipboard (a part: select it in the console, Ctrl+C)");
    ImGui::TextDisabled("%s", script_window.file_path.empty() ? "No script loaded" : script_window.file_path.c_str());

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float body = avail.y - ImGui::GetFrameHeightWithSpacing();
    ImGui::PushFont(app.fonts.mono, 0.0f);
    ImGui::InputTextMultiline("##editor", &script_window.code, ImVec2(avail.x * 0.6f, body),
                              running ? ImGuiInputTextFlags_ReadOnly : ImGuiInputTextFlags_None);
    ImGui::PopFont();
    ImGui::SameLine();
    DrawConsole(app, script_window, ImVec2(-FLT_MIN, body));

    ImGui::BeginDisabled(!running);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::PushFont(app.fonts.mono, 0.0f);
    if (ImGui::InputTextWithHint("##input", "Script input (press Enter to send)...", &script_window.input,
                                 ImGuiInputTextFlags_EnterReturnsTrue))
    {
        PythonConsoleAppend(py, "> " + script_window.input + "\n", false);
        PythonInput(py, script_window.input);
        script_window.input.clear();
        ImGui::SetKeyboardFocusHere(-1);
    }
    ImGui::PopFont();
    ImGui::EndDisabled();
    ImGui::End();
}
