#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "ui/vim_nav.h"

// In-app file chooser (replaces portable-file-dialogs): an ImGui modal in the app theme.
// Asynchronous: FileDialogOpen() once, then FileDialogDraw() every frame from the same
// place (inside the parent popup when there is one). draw returns the chosen absolute
// paths on the frame the user confirms, empty otherwise (also on cancel).
//
//   if (ImGui::Button("Load")) FileDialogOpen(s.dialog, FileDialogMode::Open, "Load Trace", s.path, {{"ASC", "*.asc"}});
//   for (const auto& path : FileDialogDraw(s.dialog)) load(path);
//
// No <imgui.h> here: app.h (and through it the drivers) may include this header.

enum class FileDialogMode
{
    kOpen,         // one existing file
    kOpenMultiple, // one or more existing files (Ctrl+click)
    kSave,         // file name; asks before replacing, appends the filter's extension
    kSelectFolder, // a directory
};

// One entry of the type combo. patterns: space-separated globs ("*.asc *.log"), "*" = all.
struct FileFilter
{
    std::string name;
    std::string patterns;
};

// Trace files the replay parsers read (also Trace > Import full trace).
inline const std::vector<FileFilter> kTraceReadFilters = {
    {"All Supported", "*.asc *.blf *.candump *.log *.mf4 *.mdf *.pcap *.pcapng *.trc"}, {"Vector ASC", "*.asc"},
    {"Vector BLF", "*.blf"},                {"ASAM MDF4", "*.mf4 *.mdf"},
    {"Linux candump", "*.candump *.log"},   {"PCAP", "*.pcap"},          {"PCAPng", "*.pcapng"},
    {"PEAK PCAN trace", "*.trc"},           {"All Files", "*"}};

// CAN databases the setup loads (Setup dialog, Replay's prompt after a trace).
inline const std::vector<FileFilter> kCanDbReadFilters = {{"CAN Databases (*.dbc *.dbf *.sym)", "*.dbc *.dbf *.sym"},
                                                            {"All Files", "*"}};

struct FileEntry
{
    std::string name;
    bool is_dir = false;
    std::uintmax_t size = 0;
    std::filesystem::file_time_type modified{};
};

enum class FileSortColumn
{
    kName,
    kSize,
    kModified,
};

struct FileDialog
{
    FileDialogMode mode = FileDialogMode::kOpen;
    std::string title;
    std::vector<FileFilter> filters; // empty = all files
    int filter = 0;

    bool visible = false;      // between open and OK/Cancel
    bool open_request = false; // OpenPopup on the next draw
    std::filesystem::path dir;
    std::string location;      // the address bar's text while it is being edited
    bool edit_location = false;  // address bar shows a text field instead of the breadcrumbs
    bool focus_location = false; // Ctrl+L: activate that field in this frame (it is drawn after the request)
    float address_rest[4] = {};  // last frame's empty end of the breadcrumb row (min x, y, max x, y)
    std::string file_name;     // name field (Save, or typed name for Open)
    std::vector<FileEntry> entries;
    std::vector<std::string> selected; // names in dir
    std::string error;         // listing / validation error shown under the list
    bool unreadable = false;   // listing dir failed: "Cannot read folder" instead of "Empty folder"
    std::string confirm_path;  // Save: waiting for "Replace?"
    FileSortColumn sort = FileSortColumn::kName;
    bool ascending = true;
    bool show_hidden = false;
    VimNav vim;              // j/k/gg/G/Ctrl+d.. in the list, h = up, l = into dir, Enter = open
};

// start_path: a directory, a file (its directory, and its name for Save) or a bare name
// ("graph.csv"); empty or missing starts in the last used directory, else $HOME.
void FileDialogOpen(FileDialog& dialog, FileDialogMode mode, std::string title, const std::string& start_path,
                      std::vector<FileFilter> filters = {});
[[nodiscard]] std::vector<std::string> FileDialogDraw(FileDialog& dialog);

// Logic behind the dialog (testable without ImGui).
// Case-insensitive glob (* and ?) match of name against any of the space-separated patterns.
[[nodiscard]] bool FileFilterMatch(std::string_view patterns, std::string_view name);
// Directory contents without "." / ".."; hidden (dot) entries only when show_hidden.
// Sets error (and returns empty) when the directory cannot be read.
[[nodiscard]] std::vector<FileEntry> FileDialogList(const std::filesystem::path& dir, bool show_hidden,
                                                      std::string& error);
// Directories first, then by column (name ties broken by name, case-insensitive).
void FileDialogSort(std::vector<FileEntry>& entries, FileSortColumn column, bool ascending);
// Save target: dir / name, plus the extension of the first "*.ext" pattern when name has none.
[[nodiscard]] std::filesystem::path FileDialogSavePath(const std::filesystem::path& dir, const std::string& name,
                                                          std::string_view patterns);
// Save name after picking another file type: the extension becomes the type's first "*.ext"
// ("trace.asc" + "*.candump *.log" -> "trace.candump"); unchanged for an all-files type.
[[nodiscard]] std::string FileDialogRetype(const std::string& name, std::string_view patterns);
