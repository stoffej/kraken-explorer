#include "ui/conditional_logging.h"

#include <algorithm>
#include <cfloat>
#include <filesystem>
#include <format>
#include <iterator>
#include <span>
#include <unordered_set>

#include <imgui.h>
#include <imgui_internal.h> // ImGuiItemFlags_MixedValue
#include <misc/cpp/imgui_stdlib.h>

#include "app.h"
#include "core/log.h"
#include "ui/theme.h"
#include "ui/vim_nav.h"

namespace
{

constexpr const char* kOpNames[] = {">", "<", "==", ">=", "<=", "!="}; // ConditionOp order
static_assert(std::size(kOpNames) == static_cast<std::size_t>(ConditionOp::kCount));

void WriteHeader(ConditionalLogging& logging)
{
    logging.file << "Timestamp";
    for (const CanDbSignal* sig : logging.config.log_signals)
    {
        logging.file << ',' << sig->name;
        if (!sig->unit.empty())
        {
            logging.file << " [" << sig->unit << ']';
        }
    }
    logging.file << '\n';
}

void WriteRow(ConditionalLogging& logging, double timestamp, const SignalValues& values)
{
    logging.file << std::format("{:.6f}", timestamp);
    for (const CanDbSignal* sig : logging.config.log_signals)
    {
        const auto it = values.find(sig);
        logging.file << ',' << (it == values.end() ? std::string("NaN") : std::format("{}", it->second));
    }
    logging.file << '\n';
}

void OpenFile(ConditionalLogging& logging)
{
    const std::string& path = logging.config.log_file_path;
    if (path.empty())
    {
        return;
    }
    std::error_code ec;
    const bool empty = !std::filesystem::exists(path, ec) || std::filesystem::file_size(path, ec) == 0;
    logging.file.open(path, std::ios::app);
    if (!logging.file.is_open())
    {
        LogError(std::format("Conditional logging: cannot open {}", path));
        return;
    }
    if (empty)
    {
        WriteHeader(logging);
    }
    for (const auto& [timestamp_s, values] : logging.pre_buffer)
    {
        WriteRow(logging, timestamp_s, values);
    }
    logging.pre_buffer.clear();
    logging.file.flush();
}

// All signals of the setup, for pruning and the dialog combos.
struct SignalRef
{
    const CanDbSignal* signal;
    std::string label; // "Message.Signal"
};

std::vector<SignalRef> SetupSignals(const Setup& setup)
{
    std::vector<SignalRef> out;
    for (const SetupNetwork& net : setup.networks)
    {
        for (const auto& db : net.can_dbs)
        {
            for (const auto& [raw_id, msg] : db->messages)
            {
                for (const CanDbSignal& sig : msg.signals)
                {
                    out.push_back({&sig, std::format("{}.{}", msg.name, sig.name)});
                }
            }
        }
    }
    return out;
}

// --- dialog ---------------------------------------------------------------

void SetChecked(std::vector<const CanDbSignal*>& list, const CanDbSignal* sig, bool checked)
{
    if (checked && !std::ranges::contains(list, sig))
    {
        list.push_back(sig);
    }
    else if (!checked)
    {
        std::erase(list, sig);
    }
}

// Tri-state checkbox over a group of signals; a click checks all or, if all are checked, none.
void GroupCheckbox(const char* id, std::vector<const CanDbSignal*>& list, std::span<const CanDbSignal* const> group)
{
    const auto checked = static_cast<std::size_t>(std::ranges::count_if(group, [&](const CanDbSignal* s) { return std::ranges::contains(list, s); }));
    bool all = !group.empty() && checked == group.size();
    const bool mixed = checked > 0 && !all;
    if (mixed)
    {
        ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, true);
    }
    if (ImGui::Checkbox(id, &all))
    {
        for (const CanDbSignal* signal : group)
        {
            SetChecked(list, signal, all);
        }
    }
    if (mixed)
    {
        ImGui::PopItemFlag();
    }
}

void DrawSignalTree(const Setup& setup, ConditionalLoggingConfig& cfg)
{
    std::vector<const CanDbSignal*> group;
    for (const SetupNetwork& net : setup.networks)
    {
        ImGui::PushID(&net);
        group.clear();
        for (const auto& db : net.can_dbs)
        {
            for (const auto& [raw_id, msg] : db->messages)
            {
                for (const CanDbSignal& sig : msg.signals)
                {
                    group.push_back(&sig);
                }
            }
        }
        GroupCheckbox("##net", cfg.log_signals, group);
        ImGui::SameLine();
        if (ImGui::TreeNode(net.name.c_str()))
        {
            for (const auto& db : net.can_dbs)
            {
                for (const auto& [raw_id, msg] : db->messages)
                {
                    ImGui::PushID(&msg);
                    group.clear();
                    for (const CanDbSignal& sig : msg.signals)
                    {
                        group.push_back(&sig);
                    }
                    GroupCheckbox("##msg", cfg.log_signals, group);
                    ImGui::SameLine();
                    if (ImGui::TreeNode(msg.name.c_str()))
                    {
                        for (const CanDbSignal& sig : msg.signals)
                        {
                            bool checked = std::ranges::contains(cfg.log_signals, &sig);
                            if (ImGui::Checkbox(sig.name.c_str(), &checked))
                            {
                                SetChecked(cfg.log_signals, &sig, checked);
                            }
                        }
                        ImGui::TreePop();
                    }
                    ImGui::PopID();
                }
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
}

// "Any" or one enumerated interface.
void DrawConditionIface(const App& app, uint16_t& iface)
{
    const char* preview = iface < app.ifaces.size() ? app.ifaces[iface].info.name.c_str() : "Any";
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##iface", preview))
    {
        if (ImGui::Selectable("Any", iface >= app.ifaces.size()))
        {
            iface = kLogConditionAnyIface;
        }
        for (std::size_t i = 0; i < app.ifaces.size(); ++i)
        {
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(app.ifaces[i].info.name.c_str(), i == iface))
            {
                iface = static_cast<uint16_t>(i);
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
}

void DrawConditions(const App& app, ConditionalLogging& logging, const std::vector<SignalRef>& signals)
{
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("##conditions", 4, kFlags, ImVec2(0.0f, ImGui::GetFrameHeightWithSpacing() * 5.0f)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Signal", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Interface", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Operator", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Threshold", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < static_cast<int>(logging.edit.conditions.size()); ++i)
        {
            LogCondition& cond = logging.edit.conditions[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const auto ref = std::ranges::find(signals, cond.signal, &SignalRef::signal);
            const char* preview = ref != signals.end() ? ref->label.c_str() : "-";
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##sig", preview))
            {
                for (const SignalRef& signal_ref : signals)
                {
                    if (ImGui::Selectable(signal_ref.label.c_str(), signal_ref.signal == cond.signal))
                    {
                        cond.signal = signal_ref.signal;
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemClicked())
            {
                logging.selected_condition = i;
            }
            ImGui::TableNextColumn();
            DrawConditionIface(app, cond.iface);
            if (ImGui::IsItemClicked())
            {
                logging.selected_condition = i;
            }
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            int op_index = static_cast<int>(cond.op);
            if (ImGui::Combo("##op", &op_index, kOpNames, static_cast<int>(ConditionOp::kCount)))
            {
                cond.op = static_cast<ConditionOp>(op_index);
            }
            if (ImGui::IsItemClicked())
            {
                logging.selected_condition = i;
            }
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputDouble("##th", &cond.threshold, 0.0, 0.0, "%g");
            if (ImGui::IsItemActivated())
            {
                logging.selected_condition = i;
            }
            VimYankTableRow({{.label = "Signal", .text = preview},
                                {.label = "Operator", .text = kOpNames[op_index]},
                                {.label = "Threshold", .text = std::format("{:g}", cond.threshold)}});
            ImGui::PopID();
        }
        VimYankEndTable();
    }
    if (ImGui::Button("Add Condition"))
    {
        logging.edit.conditions.push_back({.signal = signals.empty() ? nullptr : signals.front().signal});
        logging.selected_condition = static_cast<int>(logging.edit.conditions.size()) - 1;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(logging.selected_condition < 0 || logging.selected_condition >= static_cast<int>(logging.edit.conditions.size()));
    if (ImGui::Button("Remove Condition"))
    {
        logging.edit.conditions.erase(logging.edit.conditions.begin() + logging.selected_condition);
        logging.selected_condition = -1;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("Use AND logic for all conditions", &logging.edit.and_logic);
}

} // namespace

bool ConditionHolds(ConditionOp condition_op, double value, double threshold) noexcept
{
    switch (condition_op)
    {
    case ConditionOp::kGreater:
        return value > threshold;
    case ConditionOp::kLess:
        return value < threshold;
    case ConditionOp::kEqual:
        return value == threshold;
    case ConditionOp::kGreaterEqual:
        return value >= threshold;
    case ConditionOp::kLessEqual:
        return value <= threshold;
    case ConditionOp::kNotEqual:
        return value != threshold;
    default:
        return false;
    }
}

bool ConditionsMet(const std::vector<LogCondition>& conds, bool and_logic, const SignalValues& values,
                    const IfaceSignalValues& iface_values)
{
    if (conds.empty())
    {
        return false;
    }
    const auto value = [&](const LogCondition& c) -> const double*
    {
        if (c.iface == kLogConditionAnyIface)
        {
            const auto it = values.find(c.signal);
            return it != values.end() ? &it->second : nullptr;
        }
        const auto it = iface_values.find({c.iface, c.signal});
        return it != iface_values.end() ? &it->second : nullptr;
    };
    for (const LogCondition& log_condition : conds)
    {
        const double* current_value = value(log_condition);
        const bool met = current_value != nullptr && ConditionHolds(log_condition.op, *current_value, log_condition.threshold);
        if (and_logic && !met)
        {
            return false;
        }
        if (!and_logic && met)
        {
            return true;
        }
    }
    return and_logic;
}

TriggerState ConditionalLoggingState(const ConditionalLogging& logging) noexcept
{
    return !logging.config.enabled ? TriggerState::kOff : logging.condition_met ? TriggerState::kTriggered : TriggerState::kArmed;
}

const char* TriggerStateLabel(TriggerState trigger) noexcept
{
    return trigger == TriggerState::kArmed ? "Armed: waiting for trigger" : trigger == TriggerState::kTriggered ? "Triggered: logging" : "";
}

void ConditionalLoggingEvaluate(ConditionalLogging& logging)
{
    const bool met = logging.config.enabled && ConditionsMet(logging.config.conditions, logging.config.and_logic, logging.values, logging.iface_values);
    if (met == logging.condition_met)
    {
        return;
    }
    logging.condition_met = met;
    if (met)
    {
        OpenFile(logging);
    }
    else
    {
        logging.file.close();
    }
}

void ConditionalLoggingProcess(ConditionalLogging& logging, const Setup& setup, const BusMessage& message,
                                 std::chrono::steady_clock::time_point now)
{
    if (!logging.config.enabled)
    {
        return;
    }
    const CanDbMessage* dbmsg = SetupFindCanMessage(setup, message);
    if (dbmsg == nullptr)
    {
        return;
    }
    bool relevant = false;
    for (const CanDbSignal& sig : dbmsg->signals)
    {
        if (CanSignalPresent(*dbmsg, sig, message))
        {
            const double physical = CanSignalExtractPhysical(sig, message);
            logging.values[&sig] = physical;
            logging.updated[&sig] = now;
            logging.iface_values[{message.iface, &sig}] = physical;
            logging.iface_updated[{message.iface, &sig}] = now;
            relevant = true;
        }
    }
    if (!relevant)
    {
        return;
    }
    const double timestamp_s = static_cast<double>(message.ts_ns) / 1e9;
    if (!logging.condition_met && !logging.config.log_file_path.empty())
    {
        logging.pre_buffer.emplace_back(timestamp_s, logging.values);
        while (!logging.pre_buffer.empty() && timestamp_s - logging.pre_buffer.front().first > kConditionalLoggingPreSeconds)
        {
            logging.pre_buffer.pop_front();
        }
    }
    const bool was_met = logging.condition_met;
    ConditionalLoggingEvaluate(logging);
    // On the rising edge this sample went out with the pre-buffer already.
    if (logging.condition_met && was_met && logging.file.is_open())
    {
        WriteRow(logging, timestamp_s, logging.values);
    }
}

bool ConditionalLoggingTimeout(ConditionalLogging& logging, std::chrono::steady_clock::time_point now)
{
    bool dropped = false;
    for (auto it = logging.updated.begin(); it != logging.updated.end();)
    {
        if (now - it->second > kConditionalLoggingStale)
        {
            logging.values.erase(it->first);
            it = logging.updated.erase(it);
            dropped = true;
        }
        else
        {
            ++it;
        }
    }
    dropped |= std::erase_if(logging.iface_updated,
                             [&](const auto& entry)
                             {
                                 if (now - entry.second <= kConditionalLoggingStale)
                                 {
                                     return false;
                                 }
                                 logging.iface_values.erase(entry.first);
                                 return true;
                             }) > 0;
    if (dropped)
    {
        ConditionalLoggingEvaluate(logging);
        if (logging.file.is_open())
        {
            logging.file.flush();
        }
    }
    return dropped;
}

void ConditionalLoggingApply(ConditionalLogging& logging, ConditionalLoggingConfig config)
{
    logging.file.close();
    logging.condition_met = false;
    logging.pre_buffer.clear();
    logging.config = std::move(config);
    if (!logging.config.enabled)
    {
        logging.values.clear();
        logging.updated.clear();
        logging.iface_values.clear();
        logging.iface_updated.clear();
    }
    ConditionalLoggingEvaluate(logging);
}

void ConditionalLoggingPrune(ConditionalLogging& logging, const Setup& setup)
{
    std::unordered_set<const CanDbSignal*> valid;
    for (const SignalRef& signal_ref : SetupSignals(setup))
    {
        valid.insert(signal_ref.signal);
    }
    const auto gone = [&](const CanDbSignal* s) { return !valid.contains(s); };
    const auto before = logging.config.conditions.size() + logging.config.log_signals.size();
    std::erase_if(logging.config.conditions, [&](const LogCondition& log_condition) { return gone(log_condition.signal); });
    std::erase_if(logging.config.log_signals, gone);
    std::erase_if(logging.values, [&](const auto& kv) { return gone(kv.first); });
    std::erase_if(logging.updated, [&](const auto& kv) { return gone(kv.first); });
    std::erase_if(logging.iface_values, [&](const auto& kv) { return gone(kv.first.second); });
    std::erase_if(logging.iface_updated, [&](const auto& entry) { return gone(entry.first.second); });
    if (before != logging.config.conditions.size() + logging.config.log_signals.size())
    {
        logging.file.close(); // the column set changed: the header would no longer match
        logging.condition_met = false;
        logging.pre_buffer.clear();
        ConditionalLoggingEvaluate(logging);
    }
}

void ConditionalLoggingFrame(App& app, ConditionalLogging& logging)
{
    if (logging.setup_generation != app.setup.generation)
    {
        logging.setup_generation = app.setup.generation;
        ConditionalLoggingPrune(logging, app.setup);
    }
    const Trace& t = app.trace;
    logging.processed = std::clamp(logging.processed, t.begin, t.end);
    if (!logging.config.enabled || !t.file.empty()) // a file view is not live traffic
    {
        logging.processed = t.end;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    for (; logging.processed < t.end; ++logging.processed)
    {
        ConditionalLoggingProcess(logging, app.setup, TraceAt(t, logging.processed), now);
    }
    if (now - logging.timeout_checked >= std::chrono::seconds(1))
    {
        logging.timeout_checked = now;
        ConditionalLoggingTimeout(logging, now);
        if (logging.file.is_open())
        {
            logging.file.flush();
        }
    }
}

void ConditionalLoggingOpen(ConditionalLogging& logging)
{
    logging.edit = logging.config;
    logging.selected_condition = -1;
    logging.error.clear();
    logging.open = true;
}

void DrawConditionalLogging(App& app, ConditionalLogging& logging)
{
    if (!logging.open)
    {
        return;
    }
    const float ui_scale = ImGui::GetFontSize() / 15.0f;
    ImGui::SetNextWindowSize(ImVec2(600.0f * ui_scale, 600.0f * ui_scale), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Conditional Logging Configuration", &logging.open))
    {
        ImGui::End();
        return;
    }
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput
        && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        logging.open = false; // like Cancel
    }
    const std::vector<SignalRef> signals = SetupSignals(app.setup);

    ImGui::TextUnformatted("Conditions (Trigger Logging)");
    DrawConditions(app, logging, signals);

    ImGui::Spacing();
    ImGui::TextUnformatted("CAN Selection (Network / Message / Signal)");
    const float footer = ImGui::GetFrameHeightWithSpacing() * 3.0f + ImGui::GetTextLineHeightWithSpacing();
    if (ImGui::BeginChild("##tree", ImVec2(0.0f, -footer), ImGuiChildFlags_Borders))
    {
        DrawSignalTree(app.setup, logging.edit);
    }
    ImGui::EndChild();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Log File Path (Optional for filtering):");
    ImGui::SameLine();
    const float browse_w = ImGui::CalcTextSize("Browse...").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SetNextItemWidth(-browse_w - ImGui::GetStyle().ItemSpacing.x);
    ImGui::InputText("##path", &logging.edit.log_file_path, ImGuiInputTextFlags_ReadOnly);
    ImGui::SameLine();
    if (ImGui::Button("Browse..."))
    {
        FileDialogOpen(logging.file_dialog, FileDialogMode::kSave, "Select Log File", logging.edit.log_file_path,
                         {{"CSV Files", "*.csv"}});
    }
    for (const auto& path : FileDialogDraw(logging.file_dialog))
    {
        logging.edit.log_file_path = path;
    }
    ImGui::Checkbox("Enable Conditional Logging (File Output)", &logging.edit.enabled);
    if (const TriggerState trig = ConditionalLoggingState(logging); trig != TriggerState::kOff)
    {
        ImGui::SameLine();
        const unsigned color = ThemeTextColor(trig == TriggerState::kArmed ? ThemeText::kWarn : ThemeText::kRec);
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(color), "%s", TriggerStateLabel(trig));
    }
    if (!logging.error.empty())
    {
        ImGui::SameLine();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemeTextColor(ThemeText::kError)), "%s", logging.error.c_str());
    }
    if (ImGui::Button("OK"))
    {
        if (logging.edit.enabled && logging.edit.log_file_path.empty())
        {
            logging.error = "Please select an output file for logging.";
        }
        else
        {
            logging.error.clear();
            ConditionalLoggingApply(logging, logging.edit);
            logging.open = false;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
    {
        logging.open = false;
    }
    ImGui::End();
}
