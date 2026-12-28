// ui/dbc_editor: fuzzy rows over messages / signals / ids, selection helpers, message re-key,
// add / delete, the dirty flag and one headless draw of the window with a selection.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <sstream>
#include <string>

#include <imgui.h>
#include <imgui_internal.h> // FindWindowByName

#include "app.h"

#include "db/dbc/dbc_parser.h"
#include "db/dbc/dbc_writer.h"
#include "db/model/can_db.h"
#include "ui/dbc_editor.h"
#include "ui/workspace_tabs.h"
#include "ui_test.h"

namespace
{

// Two messages, three signals: EngineData (0x100: EngineSpeed, EngineTemp) and BrakeStatus (0x200: BrakePressure).
CanDb SampleDb()
{
    CanDb db;
    CanDbMessage engine{.name = "EngineData", .raw_id = 0x100, .dlc = 8, .sender = "ECU"};
    engine.signals.push_back({.name = "EngineSpeed", .start_bit = 0, .length = 16, .is_unsigned = true, .factor = 0.25, .unit = "rpm"});
    engine.signals.push_back({.name = "EngineTemp", .start_bit = 16, .length = 8, .is_unsigned = true, .offset = -40.0, .unit = "degC"});
    CanDbMessage brake{.name = "BrakeStatus", .raw_id = 0x200, .dlc = 4, .sender = "BCM"};
    brake.signals.push_back({.name = "BrakePressure", .start_bit = 0, .length = 16, .is_unsigned = true, .factor = 0.1, .unit = "bar"});
    db.messages[engine.raw_id] = engine;
    db.messages[brake.raw_id] = brake;
    return db;
}

DbcEditorState Loaded()
{
    DbcEditorState s;
    DbcEditorLoad(s, SampleDb(), "");
    return s;
}

int RowOf(const DbcEditorState& s, uint32_t raw_id, int signal)
{
    const auto it = std::ranges::find_if(s.rows, [&](const DbcEditorRow& r) { return r.raw_id == raw_id && r.signal == signal; });
    return it == s.rows.end() ? -1 : static_cast<int>(it - s.rows.begin());
}

} // namespace

TEST_CASE("an empty query lists every message by id with all its signals")
{
    DbcEditorState s = Loaded();
    REQUIRE(s.rows.size() == 5);
    CHECK(s.rows[0].raw_id == 0x100);
    CHECK(s.rows[0].signal == -1);
    CHECK(s.rows[0].label == "0x100  EngineData  [8]");
    CHECK(s.rows[1].signal == 0);
    CHECK(s.rows[2].signal == 1);
    CHECK(s.rows[3].raw_id == 0x200);
    CHECK(s.rows[3].signal == -1);
    CHECK(s.rows[4].label.find("BrakePressure") != std::string::npos);
    CHECK(!s.dirty);
}

TEST_CASE("\"eng\" ranks EngineData and its signals first and drops the brake message")
{
    DbcEditorState s = Loaded();
    s.query = "eng";
    DbcEditorRebuildRows(s);
    REQUIRE(s.rows.size() >= 2);
    CHECK(s.rows[0].raw_id == 0x100);
    CHECK(s.rows[0].signal == -1);
    CHECK(s.rows[1].raw_id == 0x100);
    CHECK(s.rows[1].signal >= 0);
    CHECK(RowOf(s, 0x200, -1) == -1);
    CHECK(RowOf(s, 0x200, 0) == -1);

    s.query = "brake.press"; // Message.Signal
    DbcEditorRebuildRows(s);
    REQUIRE(s.rows.size() == 2);
    CHECK(s.rows[0].raw_id == 0x200);
    CHECK(s.rows[1].signal == 0);
}

TEST_CASE("ids match as 0x-hex, bare hex and decimal")
{
    DbcEditorState s = Loaded();
    s.query = "0x1";
    DbcEditorRebuildRows(s);
    REQUIRE(!s.rows.empty());
    CHECK(std::ranges::all_of(s.rows, [](const DbcEditorRow& r) { return r.raw_id == 0x100; }));
    CHECK(s.rows[0].signal == -1);

    s.query = "512"; // 0x200 in decimal
    DbcEditorRebuildRows(s);
    CHECK(RowOf(s, 0x200, -1) >= 0);
    CHECK(RowOf(s, 0x100, -1) == -1);

    s.query = "200"; // bare hex
    DbcEditorRebuildRows(s);
    CHECK(RowOf(s, 0x200, -1) >= 0);
}

TEST_CASE("selection helpers follow the rows and survive a rebuild")
{
    DbcEditorState s = Loaded();
    DbcEditorSelect(s, 2); // EngineTemp
    REQUIRE(DbcEditorSelectedMessage(s) != nullptr);
    CHECK(DbcEditorSelectedMessage(s)->name == "EngineData");
    REQUIRE(DbcEditorSelectedSignal(s) != nullptr);
    CHECK(DbcEditorSelectedSignal(s)->name == "EngineTemp");

    s.query = "temp";
    DbcEditorRebuildRows(s);
    REQUIRE(s.selected >= 0);
    CHECK(DbcEditorSelectedSignal(s)->name == "EngineTemp");

    s.query = "brake"; // the selection is filtered out: nothing selected, no dangling row
    DbcEditorRebuildRows(s);
    CHECK(s.selected == -1);
    CHECK(DbcEditorSelectedMessage(s) == nullptr);

    DbcEditorSelect(s, -1);
    CHECK(DbcEditorSelectedSignal(s) == nullptr);
}

TEST_CASE("changing a message id re-keys the map entry and keeps the selection")
{
    DbcEditorState s = Loaded();
    DbcEditorSelect(s, 0);
    CHECK(DbcEditorSetMessageId(s, 0x100, 0x300));
    CHECK(!s.db.messages.contains(0x100));
    REQUIRE(s.db.messages.contains(0x300));
    CHECK(s.db.messages.at(0x300).raw_id == 0x300);
    CHECK(s.db.messages.at(0x300).name == "EngineData");
    CHECK(s.db.messages.at(0x300).signals.size() == 2);
    CHECK(s.dirty);
    REQUIRE(DbcEditorSelectedMessage(s) != nullptr);
    CHECK(DbcEditorSelectedMessage(s)->raw_id == 0x300);
    CHECK(s.rows[s.selected].label == "0x300  EngineData  [8]"); // rows follow the id order: 0x200 first
    CHECK(s.rows[0].raw_id == 0x200);

    CHECK(!DbcEditorSetMessageId(s, 0x300, 0x200)); // taken
    CHECK(s.db.messages.contains(0x300));
    CHECK(!DbcEditorSetMessageId(s, 0x777, 0x400)); // no such message
    CHECK(DbcEditorSetMessageId(s, 0x300, 0x300));  // no-op

    // Extended flag = bit 31; the label shows 8 hex digits.
    CHECK(DbcEditorSetMessageId(s, 0x300, 0x300 | 0x80000000u));
    CHECK(s.rows[s.selected].label == "0x00000300  EngineData  [8]");
}

TEST_CASE("add and delete edit the copy, mark it dirty and re-check")
{
    DbcEditorState s = Loaded();
    CHECK(s.check_errors.empty());
    const uint32_t id = DbcEditorAddMessage(s);
    CHECK(id == 0);
    CHECK(s.dirty);
    REQUIRE(DbcEditorSelectedMessage(s) != nullptr);
    CHECK(DbcEditorSelectedMessage(s)->name == "NewMessage");
    CHECK(s.rows.size() == 6);

    REQUIRE(DbcEditorAddSignal(s));
    REQUIRE(DbcEditorSelectedSignal(s) != nullptr);
    CHECK(DbcEditorSelectedSignal(s)->name == "NewSignal");
    CHECK(s.db.messages.at(0).signals.size() == 1);

    // A second message with the same name is a semantic problem dbc_check reports.
    DbcEditorSelectedMessage(s)->name = "EngineData";
    DbcEditorMark(s);
    CHECK(!s.check_errors.empty());

    REQUIRE(DbcEditorDeleteSelected(s)); // the signal; the message stays selected
    CHECK(s.db.messages.at(0).signals.empty());
    REQUIRE(DbcEditorSelectedMessage(s) != nullptr);
    CHECK(DbcEditorSelectedSignal(s) == nullptr);
    REQUIRE(DbcEditorDeleteSelected(s)); // the message
    CHECK(!s.db.messages.contains(0));
    CHECK(s.selected == -1);
    CHECK(!DbcEditorDeleteSelected(s));
    CHECK(s.rows.size() == 5);
}

TEST_CASE("deleting the multiplexer signal clears the message's muxer index")
{
    DbcEditorState s = Loaded();
    CanDbMessage& m = s.db.messages.at(0x100);
    m.signals[0].is_muxer = true;
    m.muxer = 0;
    m.signals[1].is_muxed = true;
    DbcEditorRebuildRows(s);
    DbcEditorSelect(s, 1); // EngineSpeed = the muxer
    REQUIRE(DbcEditorDeleteSelected(s));
    CHECK(m.muxer == -1);
    CHECK(m.signals.size() == 1);
}

TEST_CASE("the window draws headless with a message and a signal selected")
{
    const UiTest ui;
    App app;
    const WorkspaceTab& tab = WorkspaceAddTab(app.workspace);
    DbcEditorState& s = app.dbc_editors[tab.uid];
    DbcEditorLoad(s, SampleDb(), "");
    s.open = true;
    s.parse_errors.push_back({.line = 3, .message = "unexpected token"});
    for (const int row : {-1, 0, 1})
    {
        DbcEditorSelect(s, row);
        for (int i = 0; i < 3; ++i)
        {
            ImGui::NewFrame();
            DrawDbcEditor(app, s, tab);
            ImGui::EndFrame();
        }
    }
    CHECK(ImGui::FindWindowByName(WorkspaceWindowName(tab, "DBC Editor").c_str()) != nullptr);
    CHECK(!s.dirty); // drawing alone never edits
}

TEST_CASE("the form's start bit is the DBC's, also for Motorola (T87b a3 F6)")
{
    // kraken_tentacles.dbc: InkPressure 23|16@0+ (MSB bit 23 = byte 2 bit 7), InkLevel 7|16@0+.
    CanDb db;
    REQUIRE(DbcParse("BO_ 513 Ink: 8 Vector__XXX\n"
                      " SG_ InkLevel : 7|16@0+ (1,0) [0|65535] \"\" Vector__XXX\n"
                      " SG_ InkPressure : 23|16@0+ (1,0) [0|65535] \"\" Vector__XXX\n",
                      db));
    CanDbSignal& level = db.messages.at(513).signals[0];
    CanDbSignal& pressure = db.messages.at(513).signals[1];
    CHECK(DbcStartBit(level) == 7);
    CHECK(DbcStartBit(pressure) == 23);
    DbcSetStartBit(pressure, 39); // byte 4 bit 7
    std::ostringstream out;
    DbcWrite(db, out);
    CHECK(out.str().find("SG_ InkPressure : 39|16@0+") != std::string::npos);
    CHECK(out.str().find("SG_ InkLevel : 7|16@0+") != std::string::npos);
}

namespace
{

// The form child's window (its ids hang off it), found by name "<editor>/form_<id>".
ImGuiWindow* FormWindow()
{
    for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
    {
        if (std::string_view(w->Name).find("/form_") != std::string_view::npos)
        {
            return w;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("typing a new message id re-keys once, when the field is left (T87b a3 F7)")
{
    const UiTest ui;
    App app;
    const WorkspaceTab& tab = WorkspaceAddTab(app.workspace);
    DbcEditorState& s = app.dbc_editors[tab.uid];
    DbcEditorLoad(s, SampleDb(), "");
    s.open = true;
    DbcEditorSelect(s, RowOf(s, 0x100, -1));
    const auto frame = [&]
    {
        ImGui::NewFrame();
        DrawDbcEditor(app, s, tab);
        ImGui::EndFrame();
    };
    frame();
    frame();
    ImGuiWindow* form = FormWindow();
    REQUIRE(form != nullptr);
    ImGui::ActivateItemByID(form->GetID("Id (hex)"));
    ImGui::GetCurrentContext()->NavNextActivateFlags = ImGuiActivateFlags_PreferInput; // as a click / Tab would
    frame();
    frame();
    for (const char c : std::string_view("250"))
    {
        ImGui::GetIO().AddInputCharacter(static_cast<unsigned>(c));
        frame();
        CHECK(s.db.messages.count(0x100) == 1); // "2" and "25" must not move it to 0x002 / 0x025
        CHECK(s.db.messages.size() == 2);
    }
    CHECK(s.id_text == "250");
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
    frame();
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
    frame();
    CHECK(s.db.messages.count(0x100) == 0);
    REQUIRE(s.db.messages.count(0x250) == 1);
    CHECK(s.db.messages.at(0x250).name == "EngineData");
    CHECK_FALSE(s.id_conflict);
}
