#include "ui/dbc_editor.h"

#include <algorithm>
#include <cfloat>
#include <format>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h> // ScrollToItem
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"

#include "core/fuzzy.h"
#include "core/log.h"
#include "core/setup.h"
#include "core/text.h"
#include "db/dbc/dbc_check.h"
#include "db/dbc/dbc_writer.h"
#include "ui/workspace_tabs.h"
#include "ui/vim_nav.h"

namespace
{

constexpr uint32_t kExtendedBit = 0x80000000u;
constexpr uint32_t kNoSelection = UINT32_MAX; // sel_id: bit 31 + every id bit, never a real message
const std::vector<FileFilter> kDbcFilters = {{"DBC", "*.dbc"}, {"All Files", "*"}};

std::string FileName(const std::string& path)
{
    return std::filesystem::path(path).filename().string();
}

std::string IdLabel(uint32_t raw_id)
{
    const uint32_t id = raw_id & ~kExtendedBit;
    return (raw_id & kExtendedBit) != 0 ? std::format("0x{:08X}", id) : std::format("0x{:03X}", id);
}

// Best score of the query against the name and the id spelled "0x123", "123" (hex) and "291".
int MessageScore(std::string_view query, const CanDbMessage& message)
{
    const uint32_t id = message.raw_id & ~kExtendedBit;
    int best = FuzzyScore(query, message.name);
    for (const std::string& text : {std::format("0x{:X}", id), std::format("{:X}", id), std::format("{}", id)})
    {
        best = std::max(best, FuzzyScore(query, text));
    }
    return best;
}

int RowCount(const DbcEditorState& editor)
{
    return static_cast<int>(editor.rows.size());
}

void SetMux(CanDbMessage& message, int index, int mode) // 0 none, 1 multiplexer, 2 multiplexed
{
    CanDbSignal& sig = message.signals[static_cast<std::size_t>(index)];
    sig.is_muxer = mode == 1;
    sig.is_muxed = mode == 2;
    if (mode == 1)
    {
        for (CanDbSignal& other : message.signals)
        {
            other.is_muxer = &other == &sig;
        }
        message.muxer = index;
    }
    else if (message.muxer == index)
    {
        message.muxer = -1;
    }
}

void DrawToolbar(App& app, DbcEditorState& editor)
{
    if (ImGui::Button("Open..."))
    {
        FileDialogOpen(editor.dialog, FileDialogMode::kOpen, "Open DBC", editor.path, kDbcFilters);
    }
    ImGui::SameLine();
    if (ImGui::Button("From setup"))
    {
        ImGui::OpenPopup("from_setup");
    }
    if (ImGui::BeginPopup("from_setup"))
    {
        bool any = false;
        for (const SetupNetwork& net : app.setup.networks)
        {
            for (const auto& db : net.can_dbs)
            {
                any = true;
                ImGui::PushID(db.get());
                if (ImGui::MenuItem(std::format("{}: {}", net.name, FileName(db->path)).c_str()))
                {
                    DbcEditorLoad(editor, *db, db->path); // a copy: the setup's database is never edited live
                }
                ImGui::PopID();
            }
        }
        if (!any)
        {
            ImGui::TextDisabled("No DBC in the setup");
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(editor.path.empty());
    if (ImGui::Button("Save"))
    {
        static_cast<void>(DbcEditorSave(app, editor, editor.path));
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Save As..."))
    {
        FileDialogOpen(editor.dialog, FileDialogMode::kSave, "Save DBC As", editor.path.empty() ? "database.dbc" : editor.path, kDbcFilters);
    }
    ImGui::SameLine();
    if (ImGui::Button("Check"))
    {
        DbcEditorCheck(editor);
    }
    ImGui::SameLine();
    if (ImGui::Button("Add message"))
    {
        static_cast<void>(DbcEditorAddMessage(editor));
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(DbcEditorSelectedMessage(editor) == nullptr);
    if (ImGui::Button("Add signal"))
    {
        static_cast<void>(DbcEditorAddSignal(editor));
    }
    ImGui::SameLine();
    if (ImGui::Button("Delete"))
    {
        static_cast<void>(DbcEditorDeleteSelected(editor));
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("%s%s", editor.path.empty() ? "unsaved" : FileName(editor.path).c_str(), editor.dirty ? " *" : "");

    for (const auto& path : FileDialogDraw(editor.dialog))
    {
        if (editor.dialog.mode == FileDialogMode::kSave)
        {
            static_cast<void>(DbcEditorSave(app, editor, path));
        }
        else
        {
            static_cast<void>(DbcEditorOpenFile(editor, path));
        }
    }
}

void DrawList(DbcEditorState& editor)
{
    const float row_h = ImGui::GetTextLineHeightWithSpacing();
    const int row_count = RowCount(editor);
    int sel = editor.selected;
    int h_delta = 0;
    if (HandleVimNav(editor.vim, sel, row_count, static_cast<int>(ImGui::GetWindowHeight() / row_h), editor.focus_search, h_delta))
    {
        DbcEditorSelect(editor, sel);
        editor.scroll_to_selected = true;
    }
    if (row_count == 0)
    {
        ImGui::TextDisabled(editor.db.messages.empty() ? "No messages" : "No match");
        return;
    }
    if (editor.selected < 0)
    {
        editor.scroll_to_selected = false;
    }
    ImGuiListClipper clipper;
    clipper.Begin(row_count, row_h);
    if (editor.scroll_to_selected)
    {
        clipper.IncludeItemByIndex(editor.selected); // submitted even off-screen, so it can be scrolled to
    }
    while (clipper.Step())
    {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
        {
            ImGui::PushID(row);
            if (ImGui::Selectable(editor.rows[static_cast<std::size_t>(row)].label.c_str(), row == editor.selected))
            {
                DbcEditorSelect(editor, row);
            }
            ImGui::PopID();
            if (row == editor.selected && std::exchange(editor.scroll_to_selected, false))
            {
                ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
            }
        }
    }
}

void DrawMessageForm(DbcEditorState& editor, CanDbMessage& message)
{
    const float font_size = ImGui::GetFontSize();
    bool changed = false;
    ImGui::SeparatorText("Message");
    ImGui::PushItemWidth(font_size * 16.0f);
    changed |= ImGui::InputText("Name", &message.name);
    if (editor.id_text_for != message.raw_id)
    {
        editor.id_text = std::format("{:X}", message.raw_id & ~kExtendedBit);
        editor.id_text_for = message.raw_id;
        editor.id_conflict = false;
    }
    bool extended = (message.raw_id & kExtendedBit) != 0;
    ImGui::InputText("Id (hex)", &editor.id_text, ImGuiInputTextFlags_CharsHexadecimal);
    if (ImGui::IsItemDeactivatedAfterEdit()) // Enter or leaving the field; not on every prefix typed
    {
        uint32_t id = 0;
        const bool valid = ParseNumber(editor.id_text, id, 16) && id <= (extended ? 0x1FFFFFFFu : 0x7FFu);
        const uint32_t raw = id | (extended ? kExtendedBit : 0u);
        // The message object keeps its address across the re-key (map node handle), so `m` stays valid.
        editor.id_conflict = !valid || !DbcEditorSetMessageId(editor, message.raw_id, raw);
        if (!editor.id_conflict)
        {
            editor.id_text_for = raw;
        }
    }
    if (editor.id_conflict)
    {
        ImGui::SameLine();
        ImGui::TextColored({0.9f, 0.3f, 0.3f, 1.0f}, "invalid or in use");
    }
    if (ImGui::Checkbox("Extended", &extended))
    {
        const uint32_t raw = (message.raw_id & ~kExtendedBit) | (extended ? kExtendedBit : 0u);
        editor.id_conflict = !DbcEditorSetMessageId(editor, message.raw_id, raw);
        editor.id_text_for = kNoSelection; // re-derive the text (also on a conflict: nothing changed)
    }
    int dlc = message.dlc;
    if (ImGui::InputInt("DLC", &dlc))
    {
        message.dlc = static_cast<uint8_t>(std::clamp(dlc, 1, 64));
        changed = true;
    }
    changed |= ImGui::InputText("Sender", &message.sender);
    ImGui::PopItemWidth();
    changed |= ImGui::InputTextMultiline("Comment", &message.comment, {-FLT_MIN, font_size * 5.0f});
    ImGui::TextDisabled("%zu signals", message.signals.size());
    if (changed)
    {
        DbcEditorMark(editor);
    }
}

void DrawSignalForm(DbcEditorState& editor, CanDbMessage& message, int index)
{
    CanDbSignal& sig = message.signals[static_cast<std::size_t>(index)];
    const float font_size = ImGui::GetFontSize();
    bool changed = false;
    ImGui::SeparatorText(std::format("Signal of {}", message.name).c_str());
    ImGui::PushItemWidth(font_size * 16.0f);
    changed |= ImGui::InputText("Name", &sig.name);
    int start = static_cast<int>(DbcStartBit(sig)); // DBC numbering, not the parser's Motorola index
    if (ImGui::InputInt("Start bit", &start))
    {
        DbcSetStartBit(sig, static_cast<unsigned>(std::clamp(start, 0, 511)));
        changed = true;
    }
    int length = sig.length;
    if (ImGui::InputInt("Length", &length))
    {
        sig.length = static_cast<uint16_t>(std::clamp(length, 1, 64));
        changed = true;
    }
    int order = sig.big_endian ? 1 : 0;
    if (ImGui::Combo("Byte order", &order, "Intel (little endian)\0Motorola (big endian)\0"))
    {
        const unsigned dbc_bit = DbcStartBit(sig);
        sig.big_endian = order == 1;
        DbcSetStartBit(sig, dbc_bit); // the shown start bit stays
        changed = true;
    }
    bool is_signed = !sig.is_unsigned;
    if (ImGui::Checkbox("Signed", &is_signed))
    {
        sig.is_unsigned = !is_signed;
        changed = true;
    }
    int value_type = static_cast<int>(sig.value_type);
    if (ImGui::Combo("Value type", &value_type, "Integer\0Float32\0Float64\0"))
    {
        sig.value_type = static_cast<SignalValueType>(value_type);
        changed = true;
    }
    changed |= ImGui::InputDouble("Factor", &sig.factor, 0.0, 0.0, "%g");
    changed |= ImGui::InputDouble("Offset", &sig.offset, 0.0, 0.0, "%g");
    changed |= ImGui::InputDouble("Min", &sig.min, 0.0, 0.0, "%g");
    changed |= ImGui::InputDouble("Max", &sig.max, 0.0, 0.0, "%g");
    changed |= ImGui::InputText("Unit", &sig.unit);
    int mux = sig.is_muxer ? 1 : (sig.is_muxed ? 2 : 0);
    if (ImGui::Combo("Multiplex", &mux, "None\0Multiplexer\0Multiplexed\0"))
    {
        SetMux(message, index, mux);
        changed = true;
    }
    if (sig.is_muxed)
    {
        int mux_value = static_cast<int>(sig.mux_value);
        if (ImGui::InputInt("Mux value", &mux_value))
        {
            sig.mux_value = static_cast<uint32_t>(std::max(mux_value, 0));
            changed = true;
        }
    }
    ImGui::PopItemWidth();
    changed |= ImGui::InputTextMultiline("Comment", &sig.comment, {-FLT_MIN, font_size * 4.0f});

    ImGui::SeparatorText("Value table");
    if (ImGui::BeginTable("value_table", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
    {
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, font_size * 7.0f);
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("##remove", ImGuiTableColumnFlags_WidthFixed, font_size * 3.0f);
        ImGui::TableHeadersRow();
        bool has_remove = false;
        uint64_t remove_value = 0;
        for (auto& [value, name] : sig.value_table)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(std::format("{}", value).c_str());
            ImGui::TableNextColumn();
            ImGui::PushID(&name); // map nodes keep their address
            ImGui::SetNextItemWidth(-FLT_MIN);
            changed |= ImGui::InputText("##name", &name);
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("x"))
            {
                has_remove = true;
                remove_value = value;
            }
            VimYankTableRow({{.label = "Value", .text = std::format("{}", value)}, {.label = "Name", .text = name}});
            ImGui::PopID();
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputScalar("##vt_value", ImGuiDataType_U64, &editor.vt_value);
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##vt_name", "new value name", &editor.vt_name);
        ImGui::TableNextColumn();
        if (ImGui::SmallButton("Add"))
        {
            sig.value_table[editor.vt_value] = editor.vt_name;
            editor.vt_name.clear();
            ++editor.vt_value;
            changed = true;
        }
        VimYankEndTable();
        if (has_remove)
        {
            sig.value_table.erase(remove_value);
            changed = true;
        }
    }
    if (changed)
    {
        DbcEditorMark(editor);
    }
}

void DrawForm(DbcEditorState& editor)
{
    CanDbMessage* message = DbcEditorSelectedMessage(editor);
    if (message == nullptr)
    {
        ImGui::TextDisabled("Select a message or a signal");
        return;
    }
    if (DbcEditorSelectedSignal(editor) != nullptr)
    {
        DrawSignalForm(editor, *message, editor.rows[static_cast<std::size_t>(editor.selected)].signal);
    }
    else
    {
        DrawMessageForm(editor, *message);
    }
}

void DrawProblems(const DbcEditorState& editor)
{
    const int parse = static_cast<int>(editor.parse_errors.size());
    const int problem_count = parse + static_cast<int>(editor.check_errors.size());
    ImGui::TextUnformatted(std::format("Problems ({})", problem_count).c_str());
    ImGui::Separator();
    if (problem_count == 0)
    {
        ImGui::TextDisabled("No problems");
        return;
    }
    ImGuiListClipper clipper;
    clipper.Begin(problem_count);
    while (clipper.Step())
    {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
        {
            const DbcError& dbc_error = i < parse ? editor.parse_errors[static_cast<std::size_t>(i)] : editor.check_errors[static_cast<std::size_t>(i - parse)];
            if (dbc_error.line > 0)
            {
                ImGui::TextUnformatted(std::format("line {}: {}", dbc_error.line, dbc_error.message).c_str());
            }
            else
            {
                ImGui::TextUnformatted(dbc_error.message.c_str());
            }
        }
    }
}

} // namespace

void DbcEditorLoad(DbcEditorState& editor, const CanDb& db, std::string path)
{
    editor.db = db;
    editor.db.path = path;
    editor.path = std::move(path);
    editor.dirty = false;
    editor.parse_errors.clear();
    editor.check_errors = DbcCheck(editor.db);
    editor.sel_id = kNoSelection;
    editor.sel_signal = -1;
    editor.id_text_for = kNoSelection;
    DbcEditorRebuildRows(editor);
}

bool DbcEditorOpenFile(DbcEditorState& editor, const std::filesystem::path& path)
{
    CanDb fresh;
    std::vector<DbcError> errors;
    const bool ok = DbcParseFile(path, fresh, &errors);
    DbcEditorLoad(editor, fresh, path.string()); // whatever parsed, so a broken file can still be fixed here
    editor.parse_errors = std::move(errors);
    if (!ok)
    {
        LogWarning(std::format("DBC Editor: {} has {} syntax problem(s)", path.string(), editor.parse_errors.size()));
    }
    return ok;
}

void DbcEditorCheck(DbcEditorState& editor)
{
    editor.parse_errors.clear();
    if (!editor.path.empty())
    {
        CanDb scratch;
        static_cast<void>(DbcParseFile(editor.path, scratch, &editor.parse_errors));
    }
    editor.check_errors = DbcCheck(editor.db);
}

void DbcEditorMark(DbcEditorState& editor)
{
    editor.dirty = true;
    editor.check_errors = DbcCheck(editor.db);
    DbcEditorRebuildRows(editor); // names / ids in the labels may have changed
}

void DbcEditorRebuildRows(DbcEditorState& editor)
{
    struct Group
    {
        int score = 0;
        std::vector<DbcEditorRow> rows;
    };
    const bool all = editor.query.empty();
    const auto by_score = [](const auto& lhs, const auto& rhs) { return lhs.score > rhs.score; };
    std::vector<Group> groups;
    for (const auto& [raw_id, message] : editor.db.messages)
    {
        Group group{.score = all ? 0 : MessageScore(editor.query, message)};
        group.rows.push_back({.raw_id = raw_id, .signal = -1, .score = group.score,
                          .label = std::format("{}  {}  [{}]", IdLabel(raw_id), message.name, message.dlc)});
        for (int i = 0; i < static_cast<int>(message.signals.size()); ++i)
        {
            const CanDbSignal& sig = message.signals[static_cast<std::size_t>(i)];
            int score = 0;
            if (!all)
            {
                score = FuzzyScore(editor.query, message.name + '.' + sig.name);
                if (score < 0)
                {
                    continue;
                }
            }
            group.score = std::max(group.score, score);
            group.rows.push_back({.raw_id = raw_id, .signal = i, .score = score, .label = "    " + sig.name});
        }
        if (group.score < 0)
        {
            continue; // neither the message nor one of its signals matched
        }
        group.rows.front().score = group.score;
        if (!all)
        {
            std::stable_sort(group.rows.begin() + 1, group.rows.end(), by_score);
        }
        groups.push_back(std::move(group));
    }
    if (!all)
    {
        std::stable_sort(groups.begin(), groups.end(), by_score); // equal scores keep id order
    }
    editor.rows.clear();
    for (Group& group : groups)
    {
        editor.rows.insert(editor.rows.end(), std::move_iterator(group.rows.begin()), std::move_iterator(group.rows.end()));
    }
    editor.applied_query = editor.query;
    editor.selected = -1;
    for (int i = 0; i < RowCount(editor); ++i)
    {
        const DbcEditorRow& dbc_editor_row = editor.rows[static_cast<std::size_t>(i)];
        if (dbc_editor_row.raw_id == editor.sel_id && dbc_editor_row.signal == editor.sel_signal)
        {
            editor.selected = i;
            break;
        }
    }
}

void DbcEditorSelect(DbcEditorState& editor, int row)
{
    if (row < 0 || row >= RowCount(editor))
    {
        editor.selected = -1;
        editor.sel_id = kNoSelection;
        editor.sel_signal = -1;
        return;
    }
    editor.selected = row;
    editor.sel_id = editor.rows[static_cast<std::size_t>(row)].raw_id;
    editor.sel_signal = editor.rows[static_cast<std::size_t>(row)].signal;
}

CanDbMessage* DbcEditorSelectedMessage(DbcEditorState& editor)
{
    if (editor.selected < 0 || editor.selected >= RowCount(editor))
    {
        return nullptr;
    }
    return CanDbFindMessage(editor.db, editor.rows[static_cast<std::size_t>(editor.selected)].raw_id);
}

CanDbSignal* DbcEditorSelectedSignal(DbcEditorState& editor)
{
    CanDbMessage* message = DbcEditorSelectedMessage(editor);
    if (message == nullptr)
    {
        return nullptr;
    }
    const int i = editor.rows[static_cast<std::size_t>(editor.selected)].signal;
    return i >= 0 && i < static_cast<int>(message->signals.size()) ? &message->signals[static_cast<std::size_t>(i)] : nullptr;
}

bool DbcEditorSetMessageId(DbcEditorState& editor, uint32_t old_raw, uint32_t new_raw)
{
    if (old_raw == new_raw)
    {
        return true;
    }
    const auto it = editor.db.messages.find(old_raw);
    if (it == editor.db.messages.end() || editor.db.messages.contains(new_raw))
    {
        return false;
    }
    auto node = editor.db.messages.extract(it); // the CanDbMessage keeps its address
    node.key() = new_raw;
    node.mapped().raw_id = new_raw;
    editor.db.messages.insert(std::move(node));
    if (editor.sel_id == old_raw)
    {
        editor.sel_id = new_raw;
    }
    DbcEditorMark(editor);
    return true;
}

uint32_t DbcEditorAddMessage(DbcEditorState& editor)
{
    uint32_t id = 0;
    while (editor.db.messages.contains(id))
    {
        ++id;
    }
    editor.db.messages[id] = {.name = "NewMessage", .raw_id = id, .dlc = 8};
    editor.query.clear(); // so the new message is listed
    editor.sel_id = id;
    editor.sel_signal = -1;
    editor.scroll_to_selected = true;
    DbcEditorMark(editor);
    return id;
}

bool DbcEditorAddSignal(DbcEditorState& editor)
{
    CanDbMessage* message = DbcEditorSelectedMessage(editor);
    if (message == nullptr)
    {
        return false;
    }
    message->signals.push_back({.name = "NewSignal", .length = 8, .is_unsigned = true});
    editor.query.clear();
    editor.sel_id = message->raw_id;
    editor.sel_signal = static_cast<int>(message->signals.size()) - 1;
    editor.scroll_to_selected = true;
    DbcEditorMark(editor);
    return true;
}

bool DbcEditorDeleteSelected(DbcEditorState& editor)
{
    CanDbMessage* message = DbcEditorSelectedMessage(editor);
    if (message == nullptr)
    {
        return false;
    }
    const int sig = editor.rows[static_cast<std::size_t>(editor.selected)].signal;
    if (sig >= 0 && sig < static_cast<int>(message->signals.size()))
    {
        message->signals.erase(message->signals.begin() + sig);
        if (message->muxer == sig)
        {
            message->muxer = -1;
        }
        else if (message->muxer > sig)
        {
            --message->muxer;
        }
        editor.sel_signal = -1; // the message stays selected
    }
    else
    {
        editor.db.messages.erase(message->raw_id);
        editor.sel_id = kNoSelection;
    }
    DbcEditorMark(editor);
    return true;
}

bool DbcEditorSave(App& app, DbcEditorState& editor, const std::filesystem::path& path)
{
    std::string error;
    if (!DbcWriteFile(editor.db, path, &error))
    {
        LogError(std::format("DBC Editor: cannot write {}: {}", path.string(), error));
        return false;
    }
    editor.path = path.string();
    editor.db.path = editor.path;
    editor.dirty = false;
    // ponytail: paths are compared as stored; a setup that references the file through another spelling
    // (relative, symlink) is not reloaded. Upgrade: std::filesystem::equivalent.
    const bool referenced = std::ranges::any_of(app.setup.networks, [&](const SetupNetwork& net)
    {
        return std::ranges::any_of(net.can_dbs, [&](const auto& db) { return db->path == editor.path; });
    });
    if (referenced)
    {
        std::vector<std::string> errors;
        if (!SetupReloadDatabases(app.setup, &errors))
        {
            for (const std::string& reload_error : errors)
            {
                LogError(std::format("DBC Editor: reload after save: {}", reload_error));
            }
        }
    }
    LogInfo(std::format("DBC Editor: saved {}", editor.path));
    return true;
}

void DrawDbcEditor(App& app, DbcEditorState& editor, const WorkspaceTab& tab)
{
    if (!editor.open)
    {
        return;
    }
    ImGui::SetNextWindowSize({ImGui::GetFontSize() * 60.0f, ImGui::GetFontSize() * 40.0f}, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(WorkspaceWindowName(tab, "DBC Editor").c_str(), &editor.open))
    {
        ImGui::End();
        return;
    }
    const float font_size = ImGui::GetFontSize();
    DrawToolbar(app, editor);
    if (editor.focus_search)
    {
        ImGui::SetKeyboardFocusHere();
        editor.focus_search = false;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##search", "Search messages / signals: name, 0x123, 291, Message.Signal (/)", &editor.query);
    if (editor.query != editor.applied_query)
    {
        DbcEditorRebuildRows(editor);
        editor.scroll_to_selected = true;
    }
    const float problems_h = font_size * 8.0f;
    if (ImGui::BeginChild("list", {font_size * 24.0f, -problems_h}, ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX))
    {
        DrawList(editor);
    }
    ImGui::EndChild();
    ImGui::SameLine();
    if (ImGui::BeginChild("form", {0.0f, -problems_h}, ImGuiChildFlags_Borders))
    {
        DrawForm(editor);
    }
    ImGui::EndChild();
    if (ImGui::BeginChild("problems", {0.0f, 0.0f}, ImGuiChildFlags_Borders))
    {
        DrawProblems(editor);
    }
    ImGui::EndChild();
    ImGui::End();
}
