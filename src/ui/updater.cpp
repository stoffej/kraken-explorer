/*
  Copyright (c) 2026 Schildkroet

  This file is part of Kraken Explorer.

  Kraken Explorer is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 2 of the License, or
  (at your option) any later version.

  Kraken Explorer is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with Kraken Explorer.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "ui/updater.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>

#include <imgui.h>

#include "app.h"
#include "core/platform.h"

namespace
{

constexpr const char* kApiUrl = "https://api.github.com/repos/stoffej/kraken-explorer/releases/latest";
constexpr const char* kRawUrl = "https://raw.githubusercontent.com/stoffej/kraken-explorer";
constexpr const char* kReleasesUrl = "https://github.com/stoffej/kraken-explorer/releases/latest";
constexpr auto kCheckInterval = std::chrono::hours(24);
constexpr auto kRetryInterval = std::chrono::hours(1); // after a failed check (offline)

std::string Utf8(const std::filesystem::path& p)
{
    const std::u8string text = p.u8string();
    return {text.begin(), text.end()};
}

// The string value of "key" at or after from; empty when missing.
std::string JsonStr(std::string_view json, std::string_view key, std::size_t from = 0, std::size_t* value_end = nullptr)
{
    const std::string needle = std::format("\"{}\"", key);
    std::size_t k = json.find(needle, from);
    while (k != std::string_view::npos)
    {
        std::size_t value_pos = json.find_first_not_of(" \t\r\n", k + needle.size());
        if (value_pos != std::string_view::npos && json[value_pos] == ':')
        {
            value_pos = json.find_first_not_of(" \t\r\n", value_pos + 1);
            if (value_pos != std::string_view::npos && json[value_pos] == '"')
            {
                const std::size_t end = json.find('"', value_pos + 1); // URLs and tags carry no escapes
                if (value_end != nullptr)
                {
                    *value_end = end;
                }
                return std::string(json.substr(value_pos + 1, end - value_pos - 1));
            }
        }
        k = json.find(needle, k + 1);
    }
    if (value_end != nullptr)
    {
        *value_end = std::string_view::npos;
    }
    return {};
}

std::vector<int> VersionParts(std::string_view text)
{
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V'))
    {
        text.remove_prefix(1);
    }
    std::vector<int> parts;
    while (!text.empty())
    {
        int number = 0;
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), number);
        if (ec != std::errc{})
        {
            break;
        }
        parts.push_back(number);
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        if (text.empty() || text.front() != '.')
        {
            break;
        }
        text.remove_prefix(1);
    }
    return parts;
}

using Wake = void (*)();

void Check(std::shared_ptr<UpdateShared> shared, InstallKind kind, std::filesystem::path, Wake wake)
{
    std::error_code ec;
    const std::filesystem::path dir = PlatformCacheDir() / "kraken-explorer";
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path out = dir / "latest-release.json";
    std::filesystem::remove(out, ec);
    const char* url = std::getenv("KRAKEN_UPDATE_URL"); // tests: a file:// release JSON
    const std::vector<std::string> args = {"curl", "-fsSL", "--max-time", "20", "-H", "Accept: application/vnd.github+json",
                                           "-H", "User-Agent: kraken-explorer/" VERSION_STRING, "-o", Utf8(out),
                                           url != nullptr && *url != '\0' ? url : kApiUrl};
    const int exit_code = PlatformRun(args);
    std::ostringstream json;
    json << std::ifstream(out, std::ios::binary).rdbuf();
    const UpdateRelease update_release = UpdaterParseRelease(json.str());

    const std::scoped_lock lock(shared->mutex);
    if (exit_code != 0 || update_release.version.empty())
    {
        shared->status = UpdateStatus::kFailed;
        shared->message = exit_code < 0 ? "The update check needs curl, which was not found."
                           : std::format("The update check failed (curl exit code {}).", exit_code);
    }
    else
    {
        shared->release = update_release;
        const UpdateAsset* update_asset = UpdaterPickAsset(update_release, kind);
        shared->asset = update_asset != nullptr ? *update_asset : UpdateAsset{};
        shared->status = UpdaterNewer(update_release.version, VERSION_STRING) ? UpdateStatus::kAvailable : UpdateStatus::kUpToDate;
        shared->message.clear();
    }
    if (wake != nullptr)
    {
        wake();
    }
}

// scripts/get.sh puts the MCP server (scripts/kraken_mcp.py) and the simulator it can start
// (examples/tentacle_sim.py + tentacle.dbc) in ~/.local/share/kraken-explorer; an AppImage update
// brings the ones of the new release. Only when get.sh installed it, and best
// effort: if the download fails the old script stays.
void UpdateMcpScript(const std::string& tag)
{
    const char* home = std::getenv("HOME");
    std::error_code ec;
    if (home == nullptr || *home == '\0' || tag.empty())
    {
        return;
    }
    const std::filesystem::path dir = std::filesystem::path(home) / ".local/share/kraken-explorer";
    if (!std::filesystem::exists(dir / "kraken_mcp.py", ec))
    {
        return;
    }
    std::filesystem::create_directories(dir / "examples", ec);
    // The same files get.sh fetches: the server and what its simulator tool runs.
    for (const char* file : {"scripts/kraken_mcp.py", "examples/tentacle_sim.py", "examples/tentacle.dbc"})
    {
        const std::string_view name(file);
        const std::filesystem::path target = dir / (name.starts_with("scripts/") ? name.substr(8) : name);
        std::filesystem::path part = target;
        part += ".part";
        const std::vector<std::string> args = {"curl", "-fsSL", "--max-time", "60", "-H", "User-Agent: kraken-explorer/" VERSION_STRING,
                                               "-o", Utf8(part), std::format("{}/{}/{}", kRawUrl, tag, file)};
        if (PlatformRun(args) == 0)
        {
            std::filesystem::rename(part, target, ec);
        }
        std::filesystem::remove(part, ec);
    }
}

void Download(std::shared_ptr<UpdateShared> shared, InstallKind kind, std::filesystem::path self, Wake wake)
{
    UpdateAsset asset;
    UpdateRelease release;
    {
        const std::scoped_lock lock(shared->mutex);
        asset = shared->asset;
        release = shared->release;
    }
    std::error_code ec;
    std::filesystem::path target;
    if (kind == InstallKind::kAppImage)
    {
        target = self; // next to it: the rename below is atomic and the running file keeps its inode
        target += ".update";
    }
    else
    {
        target = PlatformCacheDir() / "kraken-explorer" / asset.name;
        std::filesystem::create_directories(target.parent_path(), ec);
    }
    // curl writes a .part; a curl left behind by a quit mid-download (Windows keeps the file
    // open) then never blocks the next try.
    std::filesystem::path part = target;
    part += ".part";
    std::filesystem::remove(target, ec);
    std::filesystem::remove(part, ec);
    {
        const std::scoped_lock lock(shared->mutex);
        shared->download = part; // the progress reads its size
        shared->installed.clear();
    }
    const std::vector<std::string> args = {"curl", "-fsSL", "--max-time", "1800", "-H", "User-Agent: kraken-explorer/" VERSION_STRING,
                                           "-o", Utf8(part), asset.url};
    const int exit_code = PlatformRun(args);
    const uint64_t got = std::filesystem::file_size(part, ec);
    // ponytail: size check only, the transfer is HTTPS from GitHub; verify the asset's sha256
    // digest (the API lists it) once a hash function is at hand.
    bool ok = exit_code == 0 && !ec && (asset.size == 0 || got == asset.size);
    if (ok)
    {
        std::filesystem::rename(part, target, ec);
        ok = !ec;
    }
    std::filesystem::path installed;
    std::string error;
    if (!ok)
    {
        error = exit_code < 0 ? "curl was not found." : exit_code != 0 ? std::format("The download failed (curl exit code {}).", exit_code)
                                                         : "The download is incomplete.";
        if (exit_code == 23)
        {
            error = std::format("Cannot write {} (curl exit code 23).", Utf8(part.parent_path()));
        }
        std::filesystem::remove(part, ec);
        std::filesystem::remove(target, ec);
    }
    else if (kind == InstallKind::kAppImage)
    {
        using std::filesystem::perms;
        std::filesystem::permissions(target, perms::owner_all | perms::group_read | perms::group_exec | perms::others_read
                                                 | perms::others_exec, ec);
        // A file named after its version gets the new version's name.
        installed = self;
        std::string name = Utf8(self.filename());
        if (const std::size_t version_pos = name.find(VERSION_STRING); version_pos != std::string::npos)
        {
            name.replace(version_pos, std::string_view(VERSION_STRING).size(), release.version);
            installed = self.parent_path() / std::filesystem::path(std::u8string(name.begin(), name.end()));
        }
        std::filesystem::rename(target, installed, ec);
        if (ec)
        {
            error = std::format("Cannot replace {}: {}", Utf8(self), ec.message());
            std::filesystem::remove(target, ec);
        }
        else if (installed != self)
        {
            std::filesystem::remove(self, ec);
        }
        if (error.empty())
        {
            UpdateMcpScript(release.tag);
        }
    }
    {
        const std::scoped_lock lock(shared->mutex);
        shared->status = error.empty() ? UpdateStatus::kReady : UpdateStatus::kFailed;
        shared->message = error;
        shared->installed = installed;
        shared->download = target; // Windows: the installer to run
    }
    if (wake != nullptr)
    {
        wake();
    }
}

void Start(App& app, Updater& updater, void (*job)(std::shared_ptr<UpdateShared>, InstallKind, std::filesystem::path, Wake))
{
    std::thread(job, updater.shared, updater.kind, updater.self, app.tasks.wake).detach();
}

} // namespace

UpdateRelease UpdaterParseRelease(std::string_view json)
{
    UpdateRelease update_release;
    std::string tag = JsonStr(json, "tag_name");
    if (VersionParts(tag).empty())
    {
        return update_release;
    }
    update_release.tag = tag;
    if (tag.front() == 'v' || tag.front() == 'V')
    {
        tag.erase(0, 1);
    }
    update_release.version = tag;
    update_release.page = JsonStr(json, "html_url");
    std::size_t search_from = 0;
    for (;;)
    {
        std::size_t end = 0;
        const std::string url = JsonStr(json, "browser_download_url", search_from, &end);
        if (end == std::string_view::npos)
        {
            break;
        }
        // An asset object lists size before browser_download_url; one from an earlier object
        // (before this asset's, or its uploader's, opening brace) is not taken.
        UpdateAsset update_asset{.name = url.substr(url.rfind('/') + 1), .url = url};
        const std::size_t size_pos = json.rfind("\"size\"", end);
        const std::size_t digits_pos = size_pos != std::string_view::npos ? json.find_first_of("0123456789", size_pos) : std::string_view::npos;
        if (digits_pos != std::string_view::npos && size_pos > search_from && size_pos > json.rfind('{', end))
        {
            std::from_chars(json.data() + digits_pos, json.data() + json.size(), update_asset.size);
        }
        update_release.assets.push_back(update_asset);
        search_from = end;
    }
    return update_release;
}

bool UpdaterNewer(std::string_view lhs, std::string_view rhs)
{
    return VersionParts(lhs) > VersionParts(rhs);
}

const UpdateAsset* UpdaterPickAsset(const UpdateRelease& update_release, InstallKind kind)
{
    const std::string_view suffix = kind == InstallKind::kAppImage ? "-x86_64.AppImage"
                                    : kind == InstallKind::kInstaller ? "-win64-setup.exe" : "";
    if (suffix.empty())
    {
        return nullptr;
    }
    const auto it = std::ranges::find_if(update_release.assets, [&](const UpdateAsset& update_asset) { return update_asset.name.ends_with(suffix); });
    return it != update_release.assets.end() ? &*it : nullptr;
}

void UpdaterInit(Updater& updater, bool enabled)
{
    const char* off = std::getenv("KRAKEN_UPDATE_CHECK");
    updater.enabled = enabled && !(off != nullptr && std::string_view(off) == "0");
    updater.next_check = std::chrono::steady_clock::now();
#ifdef _WIN32
    // Inno Setup leaves its uninstaller next to the exe; the zip has none.
    const std::filesystem::path dir = PlatformExePath().parent_path();
    std::error_code ec;
    if (std::filesystem::exists(dir / "unins000.exe", ec))
    {
        updater.kind = InstallKind::kInstaller;
        updater.self = dir;
    }
#else
    if (const char* appimage = std::getenv("APPIMAGE"); appimage != nullptr && *appimage != '\0')
    {
        updater.kind = InstallKind::kAppImage;
        updater.self = appimage;
    }
#endif
}

void UpdaterPoll(App& app, Updater& updater, bool now)
{
    if (!updater.enabled && !now)
    {
        return;
    }
    const auto current_time = std::chrono::steady_clock::now();
    if (!now && current_time < updater.next_check)
    {
        return;
    }
    {
        UpdateShared& update_shared = *updater.shared;
        const std::scoped_lock lock(update_shared.mutex);
        if (update_shared.status == UpdateStatus::kChecking || update_shared.status == UpdateStatus::kDownloading || update_shared.status == UpdateStatus::kReady)
        {
            return;
        }
        update_shared.status = UpdateStatus::kChecking;
    }
    updater.next_check = current_time + kCheckInterval;
    Start(app, updater, Check);
}

bool UpdaterDownloading(const Updater& updater)
{
    const std::scoped_lock lock(updater.shared->mutex);
    return updater.shared->status == UpdateStatus::kDownloading;
}

std::string UpdaterLabel(const Updater& updater, bool& highlight)
{
    const UpdateShared& update_shared = *updater.shared;
    const std::scoped_lock lock(update_shared.mutex);
    highlight = true;
    switch (update_shared.status)
    {
    case UpdateStatus::kUpToDate:
        highlight = false;
        return "Up to date";
    case UpdateStatus::kAvailable:
        return "Update " + update_shared.release.version;
    case UpdateStatus::kDownloading:
    {
        std::error_code ec;
        const uint64_t got = std::filesystem::file_size(update_shared.download, ec);
        return update_shared.asset.size > 0 && !ec ? std::format("Updating {}%", got * 100 / update_shared.asset.size) : "Updating";
    }
    case UpdateStatus::kReady:
        return "Restart to update";
    case UpdateStatus::kFailed:
        // A failed check stays quiet (offline); a failed download still has its update.
        return UpdaterNewer(update_shared.release.version, VERSION_STRING) ? "Update " + update_shared.release.version : std::string{};
    default:
        return {};
    }
}

void DrawUpdater(App& app, Updater& updater)
{
    UpdateShared& update_shared = *updater.shared;
    UpdateStatus status;
    UpdateRelease release;
    UpdateAsset asset;
    std::string message;
    std::filesystem::path installed;
    std::filesystem::path downloaded;
    {
        const std::scoped_lock lock(update_shared.mutex);
        // Retry a failed check in an hour rather than a day.
        if (update_shared.status == UpdateStatus::kFailed && update_shared.release.version.empty()
            && updater.next_check - std::chrono::steady_clock::now() > kRetryInterval)
        {
            updater.next_check = std::chrono::steady_clock::now() + kRetryInterval;
        }
        status = update_shared.status;
        release = update_shared.release;
        asset = update_shared.asset;
        message = update_shared.message;
        installed = update_shared.installed;
        downloaded = update_shared.download;
    }
    if (!updater.popup)
    {
        return;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::Begin("Kraken Explorer update", &updater.popup,
                      ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking))
    {
        ImGui::End();
        return;
    }
    const std::string page = release.page.empty() ? kReleasesUrl : release.page;
    const bool newer = UpdaterNewer(release.version, VERSION_STRING);
    ImGui::Text("Running version %s", VERSION_STRING);
    switch (status)
    {
    case UpdateStatus::kChecking:
        ImGui::TextUnformatted("Checking for updates...");
        break;
    case UpdateStatus::kUpToDate:
        ImGui::Text("Up to date: %s is the latest release.", release.version.c_str());
        break;
    case UpdateStatus::kDownloading:
    {
        std::error_code ec;
        const uint64_t got = std::filesystem::file_size(downloaded, ec);
        ImGui::Text("Downloading %s ...", asset.name.c_str());
        ImGui::ProgressBar(asset.size > 0 && !ec ? static_cast<float>(got) / static_cast<float>(asset.size) : 0.0f,
                           ImVec2(ImGui::GetFontSize() * 22.0f, 0.0f));
        break;
    }
    case UpdateStatus::kReady:
        if (updater.kind == InstallKind::kAppImage)
        {
            ImGui::Text("Version %s is installed as\n%s", release.version.c_str(), Utf8(installed).c_str());
            if (ImGui::Button("Restart now"))
            {
                app.restart = {Utf8(installed)};
                app.quit = true;
            }
        }
        else
        {
            ImGui::Text("The installer of version %s is downloaded.", release.version.c_str());
            if (ImGui::Button("Install and restart"))
            {
                // Inno Setup: silent, and its [Run] entry for silent installs starts the app again.
                app.restart = {Utf8(downloaded), "/SILENT", "/SUPPRESSMSGBOXES", "/NORESTART"};
                app.quit = true;
            }
            ImGui::SetItemTooltip("Closes Kraken Explorer, installs %s and starts it", release.version.c_str());
        }
        ImGui::SameLine();
        if (ImGui::Button("Later"))
        {
            updater.popup = false;
        }
        break;
    case UpdateStatus::kAvailable:
    case UpdateStatus::kFailed:
    case UpdateStatus::kIdle:
        if (!message.empty())
        {
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_PlotHistogram), "%s", message.c_str());
        }
        if (newer)
        {
            ImGui::Text("Version %s is out.", release.version.c_str());
            if (!asset.url.empty())
            {
                if (ImGui::Button("Update now"))
                {
                    {
                        const std::scoped_lock lock(update_shared.mutex);
                        update_shared.status = UpdateStatus::kDownloading;
                        update_shared.message.clear();
                    }
                    Start(app, updater, Download);
                }
                ImGui::SetItemTooltip("%s", updater.kind == InstallKind::kAppImage
                                                ? "Downloads the new AppImage over this one; restart to use it"
                                                : "Downloads the installer; it runs when you restart");
                ImGui::SameLine();
            }
            else
            {
                ImGui::TextDisabled("This install updates from the release page (.deb, zip, .dmg).");
            }
        }
        break;
    }
    if (ImGui::Button("Release page"))
    {
        ImGui::GetPlatformIO().Platform_OpenInShellFn(ImGui::GetCurrentContext(), page.c_str());
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(status == UpdateStatus::kChecking || status == UpdateStatus::kDownloading || status == UpdateStatus::kReady);
    if (ImGui::Button("Check again"))
    {
        UpdaterPoll(app, updater, true);
    }
    ImGui::EndDisabled();
    ImGui::End();
}
