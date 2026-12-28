#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <thread>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

#include "core/platform.h"
#include "ui/file_dialog.h"
#include "test_env.h"
#include "ui_test.h"
#include <imgui_internal.h> // FindWindowByName, debug log

namespace fs = std::filesystem;

TEST_CASE("filter patterns")
{
    CHECK(FileFilterMatch("*.asc", "trace.asc"));
    CHECK(FileFilterMatch("*.asc", "TRACE.ASC")); // case-insensitive
    CHECK_FALSE(FileFilterMatch("*.asc", "trace.asc.bak"));
    CHECK(FileFilterMatch("*.asc *.candump *.log", "x.log"));
    CHECK_FALSE(FileFilterMatch("*.asc *.candump", "x.log"));
    CHECK(FileFilterMatch("*", "anything"));
    CHECK(FileFilterMatch("", "anything")); // no pattern = all
    CHECK(FileFilterMatch("trace_??.asc", "trace_01.asc"));
    CHECK_FALSE(FileFilterMatch("trace_??.asc", "trace_1.asc"));
    CHECK(FileFilterMatch("*a*b*", "xxaYYbzz"));
    CHECK_FALSE(FileFilterMatch("*.dbc", ""));
}

TEST_CASE("save path appends the filter extension")
{
    const fs::path dir = "/tmp/x";
    CHECK(FileDialogSavePath(dir, "work", "*.kraken") == "/tmp/x/work.kraken");
    CHECK(FileDialogSavePath(dir, "work.xml", "*.kraken") == "/tmp/x/work.xml");
    CHECK(FileDialogSavePath(dir, "log", "*") == "/tmp/x/log");
    CHECK(FileDialogSavePath(dir, "log", "*.log *.txt") == "/tmp/x/log.log");
    CHECK(FileDialogSavePath(dir, "/abs/name", "*.csv") == "/abs/name.csv");
}

TEST_CASE("picking another save type swaps the name's extension (T87b a1 F2: Save Trace wrote ASC)")
{
    CHECK(FileDialogRetype("trace.asc", "*.pcapng") == "trace.pcapng");
    CHECK(FileDialogRetype("trace.asc", "*.candump *.log") == "trace.candump");
    CHECK(FileDialogRetype("trace", "*.mf4") == "trace.mf4");
    CHECK(FileDialogRetype("sub/trace.asc", "*.trc") == "sub/trace.trc");
    CHECK(FileDialogRetype("trace.asc", "*") == "trace.asc");
    CHECK(FileDialogRetype("", "*.asc").empty());
}

TEST_CASE("listing and sorting a directory")
{
    const fs::path root = fs::temp_directory_path() / ("file_dialog_test_" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "alpha");
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // alpha is the older one even where the times below cannot be set
    fs::create_directories(root / "Zeta");
    const auto write = [&](const char* name, std::size_t bytes) { std::ofstream(root / name) << std::string(bytes, 'x'); };
    write("b.asc", 30);
    write("A.dbc", 10);
    write("c.log", 20);
    write(".hidden", 1);
    const auto now = fs::file_time_type::clock::now();
    fs::last_write_time(root / "b.asc", now - std::chrono::hours(3));
    fs::last_write_time(root / "A.dbc", now - std::chrono::hours(1));
    fs::last_write_time(root / "c.log", now - std::chrono::hours(2));
    std::error_code no_dir_times; // Windows: std::filesystem cannot set a directory's time
    fs::last_write_time(root / "alpha", now - std::chrono::hours(5), no_dir_times);
    fs::last_write_time(root / "Zeta", now - std::chrono::hours(4), no_dir_times);

    std::string error;
    auto entries = FileDialogList(root, false, error);
    CHECK(error.empty());
    REQUIRE(entries.size() == 5);
    const auto names = [&] {
        std::vector<std::string> listed;
        for (const auto& file_entry : entries)
        {
            listed.push_back(file_entry.name);
        }
        return listed;
    };

    FileDialogSort(entries, FileSortColumn::kName, true);
    CHECK(names() == std::vector<std::string>{"alpha", "Zeta", "A.dbc", "b.asc", "c.log"});
    CHECK(entries[0].is_dir);
    CHECK(entries[2].size == 10);
    FileDialogSort(entries, FileSortColumn::kName, false);
    CHECK(names() == std::vector<std::string>{"Zeta", "alpha", "c.log", "b.asc", "A.dbc"});
    FileDialogSort(entries, FileSortColumn::kSize, false);
    CHECK(names() == std::vector<std::string>{"Zeta", "alpha", "b.asc", "c.log", "A.dbc"});
    FileDialogSort(entries, FileSortColumn::kModified, true);
    CHECK(names() == std::vector<std::string>{"alpha", "Zeta", "b.asc", "c.log", "A.dbc"}); // oldest first

    CHECK(FileDialogList(root, true, error).size() == 6);

    error.clear();
    CHECK(FileDialogList(root / "missing", false, error).empty());
    CHECK_FALSE(error.empty());

#ifndef _WIN32 // std::filesystem cannot take read access away there
    if (geteuid() != 0) // root reads anything
    {
        fs::create_directories(root / "locked");
        fs::permissions(root / "locked", fs::perms::none);
        error.clear();
        CHECK(FileDialogList(root / "locked", false, error).empty());
        CHECK(error.find("Cannot open") != std::string::npos);
        fs::permissions(root / "locked", fs::perms::owner_all);
    }
#endif
    fs::remove_all(root);
}

TEST_CASE("folder with only hidden entries is empty, not unreadable")
{
    const fs::path root = fs::temp_directory_path() / ("file_dialog_hidden_" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / ".git");
    std::ofstream(root / ".hidden") << "x";
    std::string error;
    CHECK(FileDialogList(root, false, error).empty());
    CHECK(error.empty());

    FileDialog dialog;
    FileDialogOpen(dialog, FileDialogMode::kOpen, "Open", root.string(), {});
    CHECK(dialog.entries.empty());
    CHECK_FALSE(dialog.unreadable);
    dialog.error = "x is not a folder"; // a validation message must not turn the list into "Cannot read"
    CHECK_FALSE(dialog.unreadable);
    fs::remove_all(root);
}

// Address bar (Explorer-style): Ctrl+L or a click past the breadcrumbs edits the path with all
// of it selected, Ctrl+X / Ctrl+V move it through the clipboard, Enter goes to a folder or, for
// a file path (quotes and newline from "Copy as path" / a terminal tolerated), chooses the file.
TEST_CASE("address bar: cut, paste and Enter on a folder or file path")
{
    const UiTest ui;
    ImGuiIO& io = ImGui::GetIO();
    const fs::path tmp = fs::temp_directory_path() / ("kraken_fd_addr_" + std::to_string(getpid()));
    fs::create_directories(tmp / "a");
    fs::create_directories(tmp / "b");
    std::ofstream(tmp / "b" / "x.asc") << "date\n";

    FileDialog dialog;
    FileDialogOpen(dialog, FileDialogMode::kOpen, "Open", (tmp / "a").string());
    std::vector<std::string> result;
    const auto frame = [&]
    {
        ImGui::NewFrame();
        if (auto picked = FileDialogDraw(dialog); !picked.empty())
        {
            result = std::move(picked);
        }
        ImGui::EndFrame();
    };
    const auto press = [&](ImGuiKeyChord chord)
    {
        const auto key = static_cast<ImGuiKey>(chord & ~ImGuiMod_Mask_);
        for (const bool down : {true, false})
        {
            if (chord & ImGuiMod_Ctrl)
            {
                io.AddKeyEvent(ImGuiMod_Ctrl, down);
            }
            io.AddKeyEvent(key, down);
            frame();
        }
    };
    frame();
    frame();
    CHECK_FALSE(dialog.edit_location);

    press(ImGuiMod_Ctrl | ImGuiKey_L);
    frame();
    CHECK(dialog.edit_location);
    press(ImGuiMod_Ctrl | ImGuiKey_X); // the whole path is selected on entry
    CHECK(UiTest::Clipboard() == (tmp / "a").string());
    CHECK(dialog.location.empty());

    UiTest::Clipboard() = "\"" + (tmp / "b").string() + "\"\n";
    press(ImGuiMod_Ctrl | ImGuiKey_V);
    CHECK(dialog.location.contains((tmp / "b").string())); // whatever of the quotes / newline the field keeps, Enter strips
    press(ImGuiKey_Enter);
    CHECK(dialog.dir == tmp / "b");
    CHECK_FALSE(dialog.edit_location);
    CHECK(dialog.error.empty());

    press(ImGuiMod_Ctrl | ImGuiKey_L);
    frame();
    UiTest::Clipboard() = (tmp / "b" / "x.asc").string();
    press(ImGuiMod_Ctrl | ImGuiKey_V); // replaces the selected path
    press(ImGuiKey_Enter);
    CHECK(result == std::vector<std::string>{(tmp / "b" / "x.asc").string()});
    CHECK_FALSE(dialog.visible);

    // Reopened: Ctrl+L, Esc, Ctrl+L works again (a GTK bug that must not be ours), and Esc in
    // the field does not close the dialog.
    FileDialogOpen(dialog, FileDialogMode::kOpen, "Open", (tmp / "a").string());
    frame();
    frame();
    press(ImGuiMod_Ctrl | ImGuiKey_L);
    CHECK(dialog.edit_location);
    press(ImGuiKey_Escape);
    CHECK_FALSE(dialog.edit_location);
    CHECK(dialog.visible);
    press(ImGuiMod_Ctrl | ImGuiKey_L);
    CHECK(dialog.edit_location);
    press(ImGuiKey_Escape);

    // Nothing focused: a typed "/" starts a path with the caret after it, "~" is home.
    io.AddInputCharacter('/');
    frame();
    CHECK(dialog.edit_location);
    CHECK(dialog.location == "/");
    frame();
    io.AddInputCharactersUTF8("tmp");
    frame();
    CHECK(dialog.location == "/tmp");
    press(ImGuiKey_Escape);
    io.AddInputCharacter('~');
    frame();
    frame();
    press(ImGuiKey_Enter);
    CHECK(dialog.dir == PlatformHomeDir().lexically_normal());

    // Nothing focused: Ctrl+V puts the clipboard's path in the field, Enter goes there.
    UiTest::Clipboard() = "  '" + (tmp / "b").string() + "'\n";
    press(ImGuiMod_Ctrl | ImGuiKey_V);
    CHECK(dialog.edit_location);
    CHECK(dialog.location == (tmp / "b").string());
    press(ImGuiKey_Enter);
    CHECK(dialog.dir == tmp / "b");

    // A quoted full path pasted into the Name field opens that file (Explorer, GTK).
    dialog.file_name = "\"" + (tmp / "b" / "x.asc").string() + "\"";
    result.clear();
    press(ImGuiKey_Enter);
    CHECK(result == std::vector<std::string>{(tmp / "b" / "x.asc").string()});

    fs::remove_all(tmp);
}

TEST_CASE("address bar: a click past the breadcrumbs edits the path")
{
    const UiTest ui;
    ImGuiIO& io = ImGui::GetIO();
    FileDialog dialog;
    FileDialogOpen(dialog, FileDialogMode::kOpen, "Open", fs::temp_directory_path().string());
    const auto frame = [&]
    {
        ImGui::NewFrame();
        (void)FileDialogDraw(dialog);
        ImGui::EndFrame();
    };
    frame();
    frame();
    ImGuiWindow* window = ImGui::FindWindowByName("Open###file_dialog");
    REQUIRE(window != nullptr);
    // The empty end of the address bar: right side of the first row.
    io.AddMousePosEvent(window->Pos.x + window->Size.x - 30.0f, window->Pos.y + ImGui::GetFrameHeight() * 2.0f);
    frame();
    frame();
    CHECK(ImGui::GetMouseCursor() == ImGuiMouseCursor_TextInput);
    io.AddMouseButtonEvent(0, true);
    frame();
    io.AddMouseButtonEvent(0, false);
    frame();
    CHECK(dialog.edit_location);
    frame();
    frame();
    io.AddInputCharacter('Q');
    frame();
    CHECK(dialog.location == "Q"); // the whole path was selected, typing replaces it; not the name field
    CHECK(dialog.file_name.empty());
    io.AddKeyEvent(ImGuiKey_Escape, true);
    frame();
    io.AddKeyEvent(ImGuiKey_Escape, false);
    frame();
    CHECK_FALSE(dialog.edit_location); // back to the breadcrumbs, the dialog stays
    CHECK(dialog.visible);
    CHECK(dialog.location == dialog.dir.string()); // the shown folder again (Windows' temp path has a trailing separator) // the whole path was selected, typing replaces it
}

// The same driver as above, for the edge cases of the address bar and the Name field.
struct AddressBarRig
{
    const UiTest ui;
    ImGuiIO& io = ImGui::GetIO();
    fs::path tmp = fs::temp_directory_path() / ("kraken_fd_edge_" + std::to_string(getpid()));
    FileDialog d;
    std::vector<std::string> result;

    AddressBarRig()
    {
        fs::create_directories(tmp / "a");
        fs::create_directories(tmp / "with space" / "deep");
        std::ofstream(tmp / "a" / "x.asc") << "date\n";
        std::ofstream(tmp / "with space" / "y.asc") << "date\n";
    }
    ~AddressBarRig()
    {
        fs::remove_all(tmp);
    }
    void Open(FileDialogMode mode, const fs::path& start)
    {
        FileDialogOpen(d, mode, "Edge", start.string(), {{"ASC", "*.asc"}});
        Frame();
        Frame();
    }
    void Frame()
    {
        ImGui::NewFrame();
        if (auto picked = FileDialogDraw(d); !picked.empty())
        {
            result = std::move(picked);
        }
        ImGui::EndFrame();
    }
    void Press(ImGuiKeyChord chord)
    {
        const auto key = static_cast<ImGuiKey>(chord & ~ImGuiMod_Mask_);
        for (const bool down : {true, false})
        {
            if (chord & ImGuiMod_Ctrl)
            {
                io.AddKeyEvent(ImGuiMod_Ctrl, down);
            }
            io.AddKeyEvent(key, down);
            Frame();
        }
    }
    // Ctrl+L, then the text replaces the selected path, then Enter.
    void EnterPath(const std::string& text)
    {
        Press(ImGuiMod_Ctrl | ImGuiKey_L);
        REQUIRE(d.edit_location);
        io.AddInputCharactersUTF8(text.c_str());
        Frame();
        REQUIRE(d.location.contains(text.substr(0, text.find_first_of("\r\n")))); // the field drops newlines
        Press(ImGuiKey_Enter);
    }
    ImGuiWindow* Window()
    {
        ImGuiWindow* window = ImGui::FindWindowByName("Edge###file_dialog");
        REQUIRE(window != nullptr);
        return window;
    }
    void Click(float x, float y)
    {
        io.AddMousePosEvent(x, y);
        Frame();
        io.AddMouseButtonEvent(0, true);
        Frame();
        io.AddMouseButtonEvent(0, false);
        Frame();
    }
    // Click into the Name field (second row from the bottom, left part: the first spot from the
    // bottom where the mouse shows the text cursor) and type.
    void TypeName(const char* text)
    {
        ImGuiWindow* window = Window();
        bool found = false;
        for (float y = window->Pos.y + window->Size.y - 4.0f; y > window->Pos.y && !found; y -= 4.0f)
        {
            io.AddMousePosEvent(window->Pos.x + window->Size.x * 0.4f, y);
            Frame();
            found = ImGui::GetMouseCursor() == ImGuiMouseCursor_TextInput;
        }
        REQUIRE(found);
        io.AddMouseButtonEvent(0, true);
        Frame();
        io.AddMouseButtonEvent(0, false);
        Frame();
        Press(ImGuiMod_Ctrl | ImGuiKey_A); // the field keeps its text on focus: replace it
        io.AddInputCharactersUTF8(text);
        Frame();
    }
};

TEST_CASE("address bar: relative paths, trailing slash, quotes and spaces")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kOpen, address_bar_rig.tmp);
    address_bar_rig.EnterPath("a");
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "a");
    CHECK(address_bar_rig.d.error.empty());
    address_bar_rig.EnterPath("..");
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp);
    address_bar_rig.EnterPath((address_bar_rig.tmp / "a").string() + "/");
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "a");
    address_bar_rig.EnterPath("\"" + (address_bar_rig.tmp / "with space" / "deep").string() + "\"\r\n");
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "with space" / "deep");
    CHECK_FALSE(address_bar_rig.d.edit_location);
    address_bar_rig.EnterPath("'" + (address_bar_rig.tmp / "with space" / "y.asc").string() + "'");
    CHECK(address_bar_rig.result == std::vector<std::string>{(address_bar_rig.tmp / "with space" / "y.asc").string()});
    CHECK_FALSE(address_bar_rig.d.visible);
}

TEST_CASE("address bar: a missing path is an error that stays for the next Ctrl+L, an empty one does nothing")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kOpen, address_bar_rig.tmp);
    address_bar_rig.EnterPath((address_bar_rig.tmp / "nope").string());
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp);
    CHECK(address_bar_rig.d.error == (address_bar_rig.tmp / "nope").string() + " not found");
    CHECK_FALSE(address_bar_rig.d.edit_location);
    address_bar_rig.Press(ImGuiMod_Ctrl | ImGuiKey_L);
    CHECK(address_bar_rig.d.location == (address_bar_rig.tmp / "nope").string()); // to correct it
    address_bar_rig.Press(ImGuiKey_Escape);
    CHECK(address_bar_rig.d.visible);
    address_bar_rig.EnterPath(" ");
    CHECK(address_bar_rig.d.visible);
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp);
    CHECK(address_bar_rig.d.error.empty()); // an emptied field drops the rejected text and its error
    address_bar_rig.Press(ImGuiMod_Ctrl | ImGuiKey_L);
    CHECK(address_bar_rig.d.location == address_bar_rig.tmp.string());
    address_bar_rig.Press(ImGuiKey_Escape);
    address_bar_rig.EnterPath((address_bar_rig.tmp / "nope").string());
    CHECK_FALSE(address_bar_rig.d.error.empty());
    address_bar_rig.EnterPath("a");
    CHECK(address_bar_rig.d.error.empty()); // navigating clears it
}

TEST_CASE("address bar in Save mode: an existing file asks before replacing, a new file's path fills the name")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kSave, address_bar_rig.tmp / "out.asc");
    address_bar_rig.EnterPath((address_bar_rig.tmp / "a" / "x.asc").string());
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "a");
    CHECK(address_bar_rig.d.file_name == "x.asc");
    CHECK(address_bar_rig.d.confirm_path == (address_bar_rig.tmp / "a" / "x.asc").string()); // "Replace?"
    CHECK(address_bar_rig.result.empty());
    address_bar_rig.Press(ImGuiKey_Enter); // Replace
    CHECK(address_bar_rig.result == std::vector<std::string>{(address_bar_rig.tmp / "a" / "x.asc").string()});

    address_bar_rig.result.clear();
    address_bar_rig.Open(FileDialogMode::kSave, address_bar_rig.tmp / "out.asc");
    address_bar_rig.EnterPath((address_bar_rig.tmp / "with space" / "new").string());
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "with space");
    CHECK(address_bar_rig.d.file_name == "new");
    CHECK(address_bar_rig.result.empty());
    CHECK(address_bar_rig.d.visible);
    address_bar_rig.Press(ImGuiKey_Enter); // Save, with the filter's extension
    CHECK(address_bar_rig.result == std::vector<std::string>{(address_bar_rig.tmp / "with space" / "new.asc").string()});

    address_bar_rig.result.clear();
    address_bar_rig.Open(FileDialogMode::kSave, address_bar_rig.tmp / "out.asc");
    address_bar_rig.EnterPath((address_bar_rig.tmp / "missing" / "new.asc").string());
    CHECK(address_bar_rig.result.empty());
    CHECK(address_bar_rig.d.error == (address_bar_rig.tmp / "missing" / "new.asc").string() + " not found");
}

TEST_CASE("address bar in SelectFolder mode: a file path is refused, a folder is entered, Enter selects it")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kSelectFolder, address_bar_rig.tmp);
    address_bar_rig.EnterPath((address_bar_rig.tmp / "a" / "x.asc").string());
    CHECK(address_bar_rig.result.empty());
    CHECK(address_bar_rig.d.visible);
    CHECK(address_bar_rig.d.error == (address_bar_rig.tmp / "a" / "x.asc").string() + " is not a folder");
    address_bar_rig.EnterPath((address_bar_rig.tmp / "a").string());
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "a");
    CHECK(address_bar_rig.result.empty());
    address_bar_rig.Press(ImGuiKey_Enter); // Select
    CHECK(address_bar_rig.result == std::vector<std::string>{(address_bar_rig.tmp / "a").string()});
}

TEST_CASE("address bar: ~ expands to HOME, also with a sub path; typed ~/ in one frame is kept whole")
{
    AddressBarRig address_bar_rig;
    const char* old_home = std::getenv("HOME");
    const fs::path saved_home = old_home != nullptr ? old_home : "";
    TestSetenv("HOME", address_bar_rig.tmp / "with space");
    address_bar_rig.Open(FileDialogMode::kOpen, address_bar_rig.tmp);
    address_bar_rig.EnterPath("~");
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "with space");
    address_bar_rig.EnterPath("~/deep");
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "with space" / "deep");
    address_bar_rig.EnterPath("~/y.asc");
    CHECK(address_bar_rig.result == std::vector<std::string>{(address_bar_rig.tmp / "with space" / "y.asc").string()});

    // Save mode: a Name of "~" goes home, it does not save a ".asc" there.
    address_bar_rig.result.clear();
    address_bar_rig.Open(FileDialogMode::kSave, address_bar_rig.tmp / "out.asc");
    address_bar_rig.TypeName("~");
    REQUIRE(address_bar_rig.d.file_name == "~");
    address_bar_rig.Press(ImGuiKey_Enter);
    CHECK(address_bar_rig.result.empty());
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "with space");
    CHECK_FALSE(fs::exists(address_bar_rig.tmp / "with space" / ".asc"));

    // Fast typing lands two characters in one frame (no text field was active to trickle them).
    address_bar_rig.io.AddInputCharactersUTF8("~/de");
    address_bar_rig.Frame();
    CHECK(address_bar_rig.d.edit_location);
    CHECK(address_bar_rig.d.location == "~/de");
    address_bar_rig.Frame();
    address_bar_rig.io.AddInputCharactersUTF8("ep");
    address_bar_rig.Frame();
    CHECK(address_bar_rig.d.location == "~/deep");
    address_bar_rig.Press(ImGuiKey_Enter);
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "with space" / "deep");
    TestSetenv("HOME", saved_home);
}

TEST_CASE("address bar: Ctrl+V with multi-line text on the clipboard is not a path and does nothing")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kOpen, address_bar_rig.tmp);
    UiTest::Clipboard() = "line one\nline two\n";
    address_bar_rig.Press(ImGuiMod_Ctrl | ImGuiKey_V);
    CHECK_FALSE(address_bar_rig.d.edit_location);
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp);
    UiTest::Clipboard() = (address_bar_rig.tmp / "a").string() + "\n";
    address_bar_rig.Press(ImGuiMod_Ctrl | ImGuiKey_V);
    CHECK(address_bar_rig.d.edit_location);
    address_bar_rig.Press(ImGuiKey_Enter);
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "a");
}

TEST_CASE("address bar: a click elsewhere restores the breadcrumbs without navigating")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kOpen, address_bar_rig.tmp);
    address_bar_rig.Press(ImGuiMod_Ctrl | ImGuiKey_L);
    address_bar_rig.io.AddInputCharactersUTF8("/nowhere");
    address_bar_rig.Frame();
    CHECK(address_bar_rig.d.location == "/nowhere");
    ImGuiWindow* window = address_bar_rig.Window();
    address_bar_rig.Click(window->Pos.x + window->Size.x * 0.5f, window->Pos.y + window->Size.y * 0.5f); // the file list
    CHECK_FALSE(address_bar_rig.d.edit_location);
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp);
    CHECK(address_bar_rig.d.error.empty());
    CHECK(address_bar_rig.d.location == address_bar_rig.tmp.string()); // the abandoned text is gone
}

TEST_CASE("Ctrl+L while typing a name moves to the address bar; '/' typed into the name stays there")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kOpen, address_bar_rig.tmp);
    address_bar_rig.TypeName("a/b");
    CHECK(address_bar_rig.d.file_name == "a/b"); // not the address bar's '/'
    CHECK_FALSE(address_bar_rig.d.edit_location);
    address_bar_rig.Press(ImGuiMod_Ctrl | ImGuiKey_L);
    CHECK(address_bar_rig.d.edit_location);
    address_bar_rig.io.AddInputCharactersUTF8("a");
    address_bar_rig.Frame();
    CHECK(address_bar_rig.d.location == "a"); // typing continues in the address bar
    CHECK(address_bar_rig.d.file_name == "a/b");
    address_bar_rig.Press(ImGuiKey_Enter);
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "a");
}

TEST_CASE("Name field: a folder path navigates, a quoted file path with spaces opens it")
{
    AddressBarRig address_bar_rig;
    address_bar_rig.Open(FileDialogMode::kOpen, address_bar_rig.tmp);
    address_bar_rig.TypeName(("\"" + (address_bar_rig.tmp / "with space").string() + "\" ").c_str());
    address_bar_rig.Press(ImGuiKey_Enter);
    CHECK(address_bar_rig.d.dir == address_bar_rig.tmp / "with space");
    CHECK(address_bar_rig.result.empty());
    address_bar_rig.TypeName((" '" + (address_bar_rig.tmp / "with space" / "y.asc").string() + "'").c_str());
    address_bar_rig.Press(ImGuiKey_Enter);
    CHECK(address_bar_rig.result == std::vector<std::string>{(address_bar_rig.tmp / "with space" / "y.asc").string()});
}
