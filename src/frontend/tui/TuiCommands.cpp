#include "TuiController.hpp"

#include "TextLayout.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

// ---- Interactive Actions --------------------------------------------------

void TuiController::DequeuePromptsToEditor() {
  if (base_.queued_prompts.empty()) {
    status_message_ = "no queued prompts to restore";
    Render();
    return;
  }
  std::string combined;
  for (const pike::session::QueuedPrompt& qp : base_.queued_prompts) {
    if (!combined.empty()) combined += "\n\n";
    combined += qp.text;
  }
  if (!editor_.empty()) {
    combined += "\n\n" + editor_.ExpandedText();
  }
  auto cleared = runtime_.Session().Submit(
      pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
  if (!cleared.has_value()) {
    status_message_ = ResultMessage(cleared.error());
    Render();
    return;
  }
  editor_.SetText(std::move(combined), kEditorEnd);
  status_message_ = "restored queued prompts to editor";
  Render();
}

void TuiController::SetThinkingLevel(pike::ai::ThinkingLevel level) {
  auto res = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = level}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
  } else {
    status_message_ =
        "thinking=" + std::string{pike::ai::ThinkingLevelName(level)};
  }
  Render();
}

void TuiController::CycleThinkingLevel() {
  auto cycled = runtime_.CycleThinkingLevel();
  if (!cycled.has_value()) {
    status_message_ = ResultMessage(cycled.error());
  } else if (!cycled->has_value()) {
    status_message_ = "model does not support thinking levels";
  } else {
    status_message_ =
        "thinking=" + std::string{pike::ai::ThinkingLevelName(**cycled)};
  }
  Render();
}

void TuiController::CycleModel(int delta) {
  auto cycled = runtime_.CycleModel(/*backward=*/delta < 0);
  if (!cycled.has_value()) {
    status_message_ = ResultMessage(cycled.error());
    Render();
    return;
  }
  if (!cycled->has_value()) {
    status_message_ = runtime_.ScopedModels().empty()
                          ? "only one model available"
                          : "only one model in scope";
    Render();
    return;
  }
  const pike::frontend::FrontendRuntime::ModelCycleResult& res = **cycled;
  status_message_ = "model=" + res.model.id;
  if (res.model.SupportsReasoning() &&
      res.thinking_level != pike::ai::ThinkingLevel::kOff) {
    status_message_ +=
        " (thinking=" +
        std::string{pike::ai::ThinkingLevelName(res.thinking_level)} + ")";
  }
  overlays_.Close();
  Render();
}

void TuiController::SelectModel(const std::string& model) {
  auto submitted = runtime_.SwitchModel(model);
  if (!submitted.has_value()) {
    status_message_ = ResultMessage(submitted.error());
  } else {
    status_message_ = "model=" + model;
  }
  overlays_.Close();
  Render();
}

void TuiController::SelectModelByPattern(const std::string& pattern) {
  if (!runtime_.AvailableModels().empty()) {
    const auto res = pike::ai::ResolveCliModel(
        pattern, runtime_.AvailableModels(), std::nullopt);
    if (!res.error.empty()) {
      status_message_ = res.error;
      Render();
      return;
    }
    if (res.model.has_value()) {
      SelectModel(res.model->id);
      if (res.thinking_level.has_value()) {
        SetThinkingLevel(*res.thinking_level);
      }
      return;
    }
  }
  SelectModel(pattern);
}

// ---- Completion -----------------------------------------------------------

void TuiController::RefreshCompletion(bool allow_exact) {
  if (overlays_.IsModalOpen()) {
    return;
  }
  const std::optional<CompletionRequest> request =
      DetectCompletion(editor_.text(), editor_.cursor());
  if (!request.has_value()) {
    overlays_.CloseCompletion();
    return;
  }
  std::vector<CompletionItem> items;
  if (request->kind == CompletionRequest::Kind::kSlashCommand) {
    const std::string_view query =
        request->token.starts_with('/')
            ? std::string_view{request->token}.substr(1)
            : std::string_view{request->token};
    struct ScoredSlashItem {
      CompletionItem item{};
      double score{0.0};
      bool from_bare_skill{false};
    };
    std::vector<ScoredSlashItem> scored;
    std::set<std::string> seen_inserts;
    for (const SlashCommandSpec& command : BuiltinSlashCommands()) {
      const std::string_view name =
          command.name.starts_with('/') ? command.name.substr(1) : command.name;
      const FuzzyMatchResult match = FuzzyMatch(query, name);
      if (!match.matches) {
        continue;
      }
      std::string insert{command.name};
      seen_inserts.insert(insert);
      scored.push_back(ScoredSlashItem{
          .item =
              CompletionItem{
                  .label = insert + "  " + std::string{command.description},
                  .insert = std::move(insert),
                  .directory = false,
              },
          .score = match.score,
          .from_bare_skill = false,
      });
    }
    for (const pike::session::ResourceCommand& rc :
         pike::session::ListResourceCommands(base_)) {
      const std::string cmd = "/" + rc.name;
      if (seen_inserts.contains(cmd)) {
        continue;
      }
      const std::string_view rc_view{rc.name};
      const bool is_skill = rc_view.starts_with("skill:");
      const std::string_view bare = is_skill ? rc_view.substr(6) : rc_view;
      const FuzzyMatchResult bare_match = FuzzyMatch(query, bare);
      const FuzzyMatchResult full_match =
          is_skill ? FuzzyMatch(query, rc_view) : FuzzyMatchResult{};
      if (!bare_match.matches && !full_match.matches) {
        continue;
      }
      const bool matched_bare = bare_match.matches;
      const double score = matched_bare ? bare_match.score : full_match.score;
      seen_inserts.insert(cmd);
      scored.push_back(ScoredSlashItem{
          .item =
              CompletionItem{
                  .label = cmd + "  " + rc.description,
                  .insert = cmd,
                  .directory = false,
              },
          .score = score,
          .from_bare_skill = is_skill && !matched_bare,
      });
    }
    std::sort(scored.begin(), scored.end(),
              [](const ScoredSlashItem& a, const ScoredSlashItem& b) {
                if (a.from_bare_skill != b.from_bare_skill) {
                  return !a.from_bare_skill;
                }
                if (a.score != b.score) {
                  return a.score < b.score;
                }
                return a.item.insert < b.item.insert;
              });
    items.reserve(scored.size());
    for (ScoredSlashItem& entry : scored) {
      items.push_back(std::move(entry.item));
    }
  } else {
    items =
        CompleteFilePaths(request->token, std::string{runtime_.WorkspaceRoot()},
                          completion_limits_);
  }
  if (items.empty()) {
    overlays_.CloseCompletion();
    return;
  }
  const bool exact_slash_match =
      request->kind == CompletionRequest::Kind::kSlashCommand &&
      items.front().insert == request->token;
  if (!allow_exact && (exact_slash_match ||
                       std::none_of(items.begin(), items.end(),
                                    [&request](const CompletionItem& item) {
                                      return item.insert != request->token;
                                    }))) {
    overlays_.CloseCompletion();
    return;
  }
  overlays_.OpenCompletion(*request, std::move(items));
}

// ---- Prompt Submission & Slash Commands -----------------------------------

void TuiController::AdmitFollowUp() {
  SubmitEditorPrompt(pike::session::PromptDelivery::kFollowUp);
}

void TuiController::SubmitEditor() {
  SubmitEditorPrompt(pike::session::PromptDelivery::kSteer);
}

bool TuiController::IsPromptTemplateOrSkillInvocation(
    std::string_view line) const {
  if (!line.starts_with('/')) return false;
  const std::size_t space = line.find_first_of(" \t\r\n");
  const std::string_view name =
      (space == std::string_view::npos ? line : line.substr(0, space))
          .substr(1);
  for (const pike::session::ResourceCommand& rc :
       pike::session::ListResourceCommands(base_)) {
    if (rc.name == name) return true;
  }
  return false;
}

void TuiController::SubmitPromptLine(const std::string& line,
                                     pike::session::PromptDelivery delivery) {
  const bool queued = base_.status == pike::session::SessionStatus::kRunning;
  ClearEditor();
  status_message_ = queued
                        ? (delivery == pike::session::PromptDelivery::kFollowUp
                               ? "follow-up queued"
                               : "steering queued")
                        : std::string{};
  const std::uint64_t prompt_runs_before = base_.prompt_runs;
  auto submitted = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::SubmitPrompt{.prompt = line, .delivery = delivery}});
  if (!submitted.has_value()) {
    editor_.SetText(line, kEditorEnd);
    const bool run_ended_aborted =
        base_.prompt_runs == prompt_runs_before + 1 &&
        base_.last_outcome == pike::session::RunOutcome::kAborted;
    if (!run_ended_aborted) {
      status_message_ = ResultMessage(submitted.error());
    }
    RefreshCompletion(/*allow_exact=*/false);
    Render();
    return;
  }
  history_.Add(line);
  ResetHistoryCursor(history_cursor_, history_);
  Render();
}

void TuiController::SubmitEditorPrompt(pike::session::PromptDelivery delivery) {
  const std::string line = TrimAscii(editor_.ExpandedText());
  if (line.empty()) return;
  if (line.front() == '/') {
    HandleSlash(line, delivery);
    return;
  }
  if (line.front() == '!') {
    if (line.size() >= 2 && line[1] == '!') {
      HandleShell(line.substr(2), /*exclude_from_context=*/true);
    } else {
      HandleShell(line.substr(1), /*exclude_from_context=*/false);
    }
    return;
  }
  SubmitPromptLine(line, delivery);
}

bool TuiController::HandleImmediateSlash(const std::string& command,
                                         const std::string& argument) {
  if (command == "/exit" || command == "/quit") {
    RequestExit(0);
    return true;
  }
  if (command == "/help") {
    status_message_ = FormatSlashHelpLine();
    ClearEditor();
    Render();
    return true;
  }
  if (command == "/hotkeys") {
    ClearEditor();
    OpenHotkeysOverlay();
    return true;
  }
  if (command == "/copy") {
    ClearEditor();
    CopyLastAssistantMessage();
    return true;
  }
  if (command == "/settings") {
    ClearEditor();
    OpenSettingsOverlay();
    return true;
  }
  if (command == "/scoped-models") {
    ClearEditor();
    OpenScopedModelsOverlay();
    return true;
  }
  if (command == "/thinking") {
    ClearEditor();
    if (argument.empty()) {
      OpenThinkingSelector();
    } else if (const auto parsed = pike::ai::ParseThinkingLevel(argument)) {
      SetThinkingLevel(*parsed);
    } else {
      status_message_ =
          "usage: /thinking [off|minimal|low|medium|high|xhigh|max]";
      Render();
    }
    return true;
  }
  if (command == "/name") {
    ClearEditor();
    if (argument.empty()) {
      status_message_ = base_.session_name.empty()
                            ? "session has no name (use /name <name>)"
                            : "session name: " + base_.session_name;
    } else {
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetSessionName{.name = argument}});
      status_message_ = res.has_value() ? "session named: " + argument
                                        : ResultMessage(res.error());
    }
    Render();
    return true;
  }
  if (command == "/session") {
    ClearEditor();
    ShowSessionStats();
    return true;
  }
  return false;
}

bool TuiController::HandleSessionSlash(const std::string& command,
                                       const std::string& argument) {
  if (command == "/model") {
    ClearEditor();
    argument.empty() ? OpenModelSelector() : SelectModelByPattern(argument);
    return true;
  }
  if (command == "/new") {
    ClearEditor();
    StartNewSession();
    return true;
  }
  if (command == "/resume") {
    ClearEditor();
    argument.empty() ? OpenSessionSelector(/*all_dirs=*/false)
                     : SwitchSession(argument);
    return true;
  }
  if (command == "/tree") {
    ClearEditor();
    if (argument.empty()) {
      OpenTreeSelector();
    } else {
      const std::string target = argument == "root" ? std::string{} : argument;
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SwitchBranch{.record_id = target}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
      }
      Render();
    }
    return true;
  }
  if (command == "/fork") {
    ClearEditor();
    if (argument.empty()) {
      OpenForkSelector();
    } else {
      auto res = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::ForkSession{.entry_id = argument, .at_entry = false}});
      if (!res.has_value()) {
        status_message_ = ResultMessage(res.error());
        Render();
      }
    }
    return true;
  }
  if (command == "/clone") {
    ClearEditor();
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::CloneSession{}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      Render();
    }
    return true;
  }
  return false;
}

bool TuiController::HandleWorkspaceSlash(const std::string& command,
                                         const std::string& argument) {
  if (command == "/import") {
    ClearEditor();
    if (argument.empty()) {
      status_message_ = "usage: /import <path.jsonl>";
      Render();
      return true;
    }
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::ImportSession{.input_path = argument}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      Render();
    }
    return true;
  }
  if (command == "/export") {
    ClearEditor();
    const ThemeExportColors& export_colors = theme_.ExportHtmlColors();
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::ExportSession{
            .output_path = argument,
            .theme_colors =
                pike::session::HtmlExportColors{
                    .page_bg = export_colors.page_bg,
                    .card_bg = export_colors.card_bg,
                    .info_bg = export_colors.info_bg},
        }});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
    }
    Render();
    return true;
  }
  if (command == "/compact") {
    ClearEditor();
    auto submitted = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::CompactSession{.instructions = argument}});
    status_message_ = submitted.has_value() ? "compaction boundary recorded"
                                            : ResultMessage(submitted.error());
    Render();
    return true;
  }
  if (command == "/reload") {
    ClearEditor();
    pending_model_refresh_after_reload_ = true;
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::ReloadResources{}});
    if (!res.has_value()) {
      pending_model_refresh_after_reload_ = false;
      status_message_ = ResultMessage(res.error());
    }
    Render();
    return true;
  }
  if (command == "/trust") {
    ClearEditor();
    if (argument.empty()) {
      OpenTrustSelector();
      return true;
    }
    const auto action = ParseProjectTrustAction(argument);
    if (!action.has_value()) {
      status_message_ =
          "usage: /trust [approve|parent|session|deny|deny-session|clear]";
      Render();
      return true;
    }
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetProjectTrust{.action = *action}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
    }
    Render();
    return true;
  }
  if (command == "/mcp") {
    ClearEditor();
    if (argument.empty()) {
      OpenMcpOverlay();
    } else {
      HandleMcpSubcommand(argument);
    }
    return true;
  }
  return false;
}

void TuiController::HandleSlash(const std::string& line,
                                pike::session::PromptDelivery delivery) {
  const std::size_t space = line.find_first_of(" \t\r\n");
  const std::string command =
      space == std::string::npos ? line : line.substr(0, space);
  const std::string argument = space == std::string::npos
                                   ? std::string{}
                                   : TrimAscii(line.substr(space + 1));

  if (const SlashCommandSpec* spec = FindBuiltinSlashCommand(command);
      spec != nullptr) {
    if (!spec->allow_while_running &&
        base_.status == pike::session::SessionStatus::kRunning) {
      status_message_ = "a run is active; Esc/Ctrl+C interrupts";
      Render();
      return;
    }
    if (HandleImmediateSlash(command, argument) ||
        HandleSessionSlash(command, argument) ||
        HandleWorkspaceSlash(command, argument)) {
      return;
    }
  }

  if (IsPromptTemplateOrSkillInvocation(line)) {
    SubmitPromptLine(line, delivery);
    return;
  }
  status_message_ = "unknown command " + command;
  ClearEditor();
  Render();
}

void TuiController::ShowSessionStats() {
  const auto model_info = runtime_.CurrentModelInfo();
  const pike::session::SessionStats u =
      pike::session::ComputeSessionStats(base_, model_info);
  char cost_buf[32];
  std::snprintf(cost_buf, sizeof(cost_buf), "$%.4f", u.total_cost_usd);

  std::string body = "ID: " + base_.session_id;
  if (!base_.session_name.empty()) {
    body += "  (" + base_.session_name + ")";
  }
  body += "\nFile: " + (base_.session_file.empty() ? std::string{"(in-memory)"}
                                                   : base_.session_file);
  body += "\nModel: " +
          (base_.model.empty() ? std::string{runtime_.ActiveModel()}
                               : base_.model) +
          "  Thinking: " + base_.thinking_level;
  body += "\nMessages: user=" + std::to_string(u.user_messages) +
          " assistant=" + std::to_string(u.assistant_messages) +
          " tools=" + std::to_string(u.tool_results) +
          " bash=" + std::to_string(u.bash_commands) +
          " total_records=" + std::to_string(base_.records.size());
  body += "\nTokens: in=" + std::to_string(u.input_tokens) +
          " out=" + std::to_string(u.output_tokens) +
          " cacheRead=" + std::to_string(u.cache_read_tokens) +
          " cacheWrite=" + std::to_string(u.cache_write_tokens) +
          " total=" + std::to_string(u.total_tokens) + "  Cost: " + cost_buf;
  if (u.context_window > 0) {
    if (u.context_tokens.has_value()) {
      const int pct = static_cast<int>(std::min<std::int64_t>(
          100, (*u.context_tokens * 100) / u.context_window));
      body += "\nContext: " + FormatCompactCount(*u.context_tokens) + " / " +
              FormatCompactCount(u.context_window) + " (" +
              std::to_string(pct) + "%)";
    } else {
      body += "\nContext: ? / " + FormatCompactCount(u.context_window);
    }
  }
  transcript_.AddNotice(TranscriptNotice{
      .kind = TranscriptNotice::Kind::kInfo,
      .title = "Session statistics",
      .body = std::move(body),
  });
  status_message_ = "session " + base_.session_id +
                    "  records=" + std::to_string(base_.records.size());
  Render();
}

void TuiController::HandleMcpSubcommand(const std::string& argument) {
  pike::session::ManageMcp mcp_cmd;
  if (argument == "status") {
    mcp_cmd.action = pike::session::McpAction::kStatus;
  } else {
    const std::size_t sp1 = argument.find_first_of(" \t");
    const std::string sub =
        sp1 == std::string::npos ? argument : argument.substr(0, sp1);
    const std::string rest = sp1 == std::string::npos
                                 ? std::string{}
                                 : TrimAscii(argument.substr(sp1 + 1));
    if (sub == "reconnect") {
      mcp_cmd.action = pike::session::McpAction::kReconnect;
      mcp_cmd.server = rest;
    } else if (sub == "enable" && !rest.empty()) {
      mcp_cmd.action = pike::session::McpAction::kEnable;
      mcp_cmd.server = rest;
    } else if (sub == "disable" && !rest.empty()) {
      mcp_cmd.action = pike::session::McpAction::kDisable;
      mcp_cmd.server = rest;
    } else if (sub == "logout" && !rest.empty()) {
      mcp_cmd.action = pike::session::McpAction::kLogout;
      mcp_cmd.server = rest;
    } else if (sub == "exposure") {
      const std::size_t sp2 = rest.find_first_of(" \t");
      if (sp2 == std::string::npos) {
        status_message_ =
            "usage: /mcp exposure <server> "
            "<codemode|deferred|direct|hidden>";
        Render();
        return;
      }
      mcp_cmd.action = pike::session::McpAction::kSetExposure;
      mcp_cmd.server = rest.substr(0, sp2);
      mcp_cmd.exposure = TrimAscii(rest.substr(sp2 + 1));
    } else {
      status_message_ =
          "usage: /mcp [status|reconnect [srv]|enable <srv>|disable "
          "<srv>|exposure <srv> <mode>|logout <srv>]";
      Render();
      return;
    }
  }
  auto res = runtime_.Session().Submit(
      pike::session::SessionCommand{std::move(mcp_cmd)});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
  }
  Render();
}

void TuiController::HandleShell(std::string command,
                                bool exclude_from_context) {
  command = TrimAscii(command);
  if (command.empty()) {
    status_message_ = "usage: !<shell command> or !!<shell command>";
    Render();
    return;
  }
  if (base_.status != pike::session::SessionStatus::kIdle) {
    status_message_ = "a run is active; Esc/Ctrl+C interrupts";
    Render();
    return;
  }
  ClearEditor();
  status_message_ = "running shell command";
  const std::string cmd_copy = command;
  auto submitted = runtime_.Session().Submit(
      pike::session::SessionCommand{pike::session::RunUserBash{
          .command = std::move(command),
          .exclude_from_context = exclude_from_context}});
  if (!submitted.has_value()) {
    status_message_ = ResultMessage(submitted.error());
  } else {
    OnUserBashStarted(cmd_copy, exclude_from_context);
  }
  Render();
}

void TuiController::InterruptRun() {
  status_message_ = "stopping";
  auto submitted = runtime_.Session().Submit(
      pike::session::SessionCommand{pike::session::InterruptRun{}});
  if (!submitted.has_value()) {
    status_message_ = ResultMessage(submitted.error());
  }
  Render();
  if (base_.status == pike::session::SessionStatus::kRunning &&
      interrupt_retries_ < 50) {
    ++interrupt_retries_;
    (void)runtime_.Loop().ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{10}, [this, alive = alive_]() {
          if (*alive && !exit_requested_ &&
              base_.status == pike::session::SessionStatus::kRunning) {
            InterruptRun();
          }
        });
  }
}

void TuiController::SwitchSession(const std::string& session_path_or_id) {
  auto res = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::ResumeSession{.session_path_or_id = session_path_or_id}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
    Render();
  }
}

void TuiController::StartNewSession() {
  auto res = runtime_.Session().Submit(
      pike::session::SessionCommand{pike::session::NewSession{}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
    Render();
  }
}

// ---- Overlay Openers & Settings / MCP State -------------------------------

std::vector<SelectorItem> TuiController::BuildModelSelectorItems() const {
  std::vector<SelectorItem> items;
  std::set<std::string> scoped_ids;
  for (const auto& sm : runtime_.ScopedModels()) {
    scoped_ids.insert(sm.model.id);
  }

  if (!runtime_.AvailableModels().empty()) {
    for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
      std::string detail;
      if (!m.provider.empty()) detail += m.provider;
      if (m.context_window > 0) {
        if (!detail.empty()) detail += " ";
        detail += FormatCompactCount(m.context_window);
      }
      if (m.SupportsReasoning()) {
        if (!detail.empty()) detail += " ";
        detail += "[thinking]";
      }
      if (scoped_ids.contains(m.id)) {
        if (!detail.empty()) detail += " ";
        detail += "*";
      }
      items.push_back(SelectorItem{
          .label = m.id, .value = m.id, .detail = std::move(detail)});
    }
  } else {
    for (const std::string& id : runtime_.ModelIds()) {
      if (!id.empty()) {
        items.push_back(SelectorItem{.label = id, .value = id});
      }
    }
  }
  if (items.empty()) {
    items.push_back(SelectorItem{.label = "mock (built-in)", .value = "mock"});
  }
  return items;
}

std::vector<SelectorItem> TuiController::BuildScopedModelSelectorItems() const {
  std::vector<SelectorItem> items;
  std::set<std::string> enabled;
  for (const auto& sm : runtime_.ScopedModels()) {
    enabled.insert(sm.model.id);
  }
  if (!runtime_.AvailableModels().empty()) {
    for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
      items.push_back(SelectorItem{
          .label = m.id,
          .value = m.id,
          .detail = m.provider,
          .checked = enabled.contains(m.id),
      });
    }
  } else {
    for (const std::string& id : runtime_.ModelIds()) {
      items.push_back(SelectorItem{
          .label = id,
          .value = id,
          .checked = enabled.contains(id),
      });
    }
  }
  return items;
}

void TuiController::RefreshModelsAsync() {
  active_model_refresh_op_.Cancel();
  active_model_refresh_op_ = {};
  auto in_sync = std::make_shared<bool>(true);
  active_model_refresh_op_ = runtime_.RefreshModels(
      [this, alive = alive_, in_sync](pike::Result<std::size_t> res) {
        if (!*alive) {
          return;
        }
        if (!*in_sync) {
          active_model_refresh_op_ = {};
        }
        if (!res.has_value()) {
          status_message_ = "model refresh failed: " + res.error().message;
          if (!*in_sync) {
            Render();
          }
          return;
        }
        if (*in_sync) {
          return;
        }
        if (overlays_.Kind() == OverlayKind::kModel) {
          overlays_.UpdateSelectorItems(BuildModelSelectorItems());
          Render();
        } else if (overlays_.Kind() == OverlayKind::kScopedModels) {
          overlays_.UpdateSelectorItems(BuildScopedModelSelectorItems());
          Render();
        }
      });
  *in_sync = false;
}

void TuiController::OpenModelSelector() {
  std::vector<SelectorItem> items = BuildModelSelectorItems();
  std::size_t initial_idx = 0;
  const std::string_view active = runtime_.ActiveModel();
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (items[i].value == active) {
      initial_idx = i;
      break;
    }
  }
  overlays_.OpenSelector(OverlayKind::kModel, std::move(items), initial_idx);
  Render();
  RefreshModelsAsync();
}

void TuiController::OpenThinkingSelector() {
  std::vector<SelectorItem> items;
  std::size_t initial_idx = 0;
  for (const pike::ai::ThinkingLevel lvl : runtime_.AvailableThinkingLevels()) {
    const std::string name{pike::ai::ThinkingLevelName(lvl)};
    items.push_back(SelectorItem{.label = name, .value = name});
    if (name == base_.thinking_level) {
      initial_idx = items.size() - 1;
    }
  }
  overlays_.OpenSelector(OverlayKind::kThinking, std::move(items), initial_idx);
  Render();
}

void TuiController::OpenScopedModelsOverlay() {
  overlays_.OpenSelector(OverlayKind::kScopedModels,
                         BuildScopedModelSelectorItems());
  Render();
  RefreshModelsAsync();
}

std::vector<SelectorItem> TuiController::BuildSettingsItems() const {
  std::vector<SelectorItem> items;
  const pike::config::Settings& s = base_.resources.settings;
  auto add = [&](std::string key, std::string label, std::string value) {
    items.push_back(SelectorItem{
        .label = std::move(label),
        .value = std::move(key),
        .detail = "[" + value + "]",
    });
  };
  add("theme", "Theme", active_theme_selector_);
  add("thinking", "Thinking level", base_.thinking_level);
  add("tuiMode", "TUI mode",
      renderer_.mode() == TuiMode::kFullscreen ? "fullscreen" : "regular");
  add("fullscreenExitOutput", "Fullscreen exit output",
      s.fullscreen_exit_output);
  add("fullscreenScrollbar", "Fullscreen scrollbar", s.fullscreen_scrollbar);
  add("fullscreenCopyOnSelect", "Copy on select",
      renderer_.copy_on_select() ? "true" : "false");
  add("hideThinkingBlock", "Hide thinking blocks",
      hide_thinking_ ? "true" : "false");
  add("steeringMode", "Steering queue mode", base_.steering_mode);
  add("followUpMode", "Follow-up queue mode", base_.follow_up_mode);
  add("autoCompaction", "Auto compaction",
      base_.auto_compaction_enabled ? "true" : "false");
  add("autoRetry", "Auto retry", base_.auto_retry_enabled ? "true" : "false");
  add("showImages", "Inline images", s.terminal.show_images ? "true" : "false");
  add("showHardwareCursor", "Hardware cursor",
      caps_.hardware_cursor ? "true" : "false");
  add("clearOnShrink", "Clear on shrink",
      caps_.clear_on_shrink ? "true" : "false");
  return items;
}

void TuiController::OpenSettingsOverlay() {
  overlays_.OpenSelector(OverlayKind::kSettings, BuildSettingsItems(), 0);
  Render();
}

bool TuiController::CycleDisplaySetting(const std::string& key,
                                        pike::config::UserSettingsPatch& patch,
                                        std::string& next_status) {
  const pike::config::Settings& s = base_.resources.settings;
  if (key == "theme") {
    std::vector<std::string> names{"system", "dark", "light"};
    for (const auto& t : base_.resources.themes) {
      if (std::find(names.begin(), names.end(), t.name) == names.end()) {
        names.push_back(t.name);
      }
    }
    std::size_t idx = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (names[i] == active_theme_selector_) {
        idx = i;
        break;
      }
    }
    active_theme_selector_ = names[(idx + 1) % names.size()];
    patch.theme = active_theme_selector_;
    theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                            terminal_colors_, caps_.true_color);
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
    next_status = "theme=" + active_theme_selector_;
    return true;
  }
  if (key == "tuiMode") {
    const TuiMode next = renderer_.mode() == TuiMode::kFullscreen
                             ? TuiMode::kRegular
                             : TuiMode::kFullscreen;
    renderer_.SetMode(next);
    const std::string mode_str =
        next == TuiMode::kFullscreen ? "fullscreen" : "regular";
    patch.tui_mode = mode_str;
    next_status = "tuiMode=" + mode_str;
    return true;
  }
  if (key == "fullscreenExitOutput") {
    const std::string next_out =
        s.fullscreen_exit_output == "transcript" ? "resume-hint" : "transcript";
    renderer_.SetExitOutput(ParseExitOutput(next_out));
    patch.fullscreen_exit_output = next_out;
    next_status = "fullscreenExitOutput=" + next_out;
    return true;
  }
  if (key == "fullscreenScrollbar") {
    std::string next_sb = "auto";
    if (s.fullscreen_scrollbar == "auto") {
      next_sb = "always";
    } else if (s.fullscreen_scrollbar == "always") {
      next_sb = "never";
    }
    renderer_.SetScrollbarMode(ParseScrollbarMode(next_sb));
    patch.fullscreen_scrollbar = next_sb;
    next_status = "fullscreenScrollbar=" + next_sb;
    return true;
  }
  if (key == "fullscreenCopyOnSelect") {
    const bool next = !renderer_.copy_on_select();
    renderer_.SetCopyOnSelect(next);
    patch.fullscreen_copy_on_select = next;
    next_status =
        std::string{"fullscreenCopyOnSelect="} + (next ? "true" : "false");
    return true;
  }
  if (key == "hideThinkingBlock") {
    hide_thinking_ = !hide_thinking_;
    patch.hide_thinking_block = hide_thinking_;
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
    next_status =
        std::string{"hideThinkingBlock="} + (hide_thinking_ ? "true" : "false");
    return true;
  }
  if (key == "showImages") {
    const bool next = !s.terminal.show_images;
    patch.show_images = next;
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
    next_status = std::string{"showImages="} + (next ? "true" : "false");
    return true;
  }
  if (key == "showHardwareCursor") {
    caps_.hardware_cursor = !caps_.hardware_cursor;
    renderer_.SetCapabilities(caps_);
    patch.show_hardware_cursor = caps_.hardware_cursor;
    next_status = std::string{"showHardwareCursor="} +
                  (caps_.hardware_cursor ? "true" : "false");
    return true;
  }
  if (key == "clearOnShrink") {
    caps_.clear_on_shrink = !caps_.clear_on_shrink;
    renderer_.SetCapabilities(caps_);
    patch.clear_on_shrink = caps_.clear_on_shrink;
    next_status = std::string{"clearOnShrink="} +
                  (caps_.clear_on_shrink ? "true" : "false");
    return true;
  }
  return false;
}

bool TuiController::CycleSessionSetting(const std::string& key,
                                        pike::config::UserSettingsPatch& patch,
                                        std::string& next_status) {
  if (key == "thinking") {
    CycleThinkingLevel();
    patch.default_thinking_level = base_.thinking_level;
    next_status = status_message_;
    return true;
  }
  if (key == "steeringMode") {
    const auto next = base_.steering_mode == "all"
                          ? pike::config::QueueDeliveryMode::kOneAtATime
                          : pike::config::QueueDeliveryMode::kAll;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetQueueMode{.steering_mode = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.steering_mode = next;
    next_status =
        std::string{"steeringMode="} +
        (next == pike::config::QueueDeliveryMode::kAll ? "all"
                                                       : "one-at-a-time");
    return true;
  }
  if (key == "followUpMode") {
    const auto next = base_.follow_up_mode == "all"
                          ? pike::config::QueueDeliveryMode::kOneAtATime
                          : pike::config::QueueDeliveryMode::kAll;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetQueueMode{.follow_up_mode = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.follow_up_mode = next;
    next_status =
        std::string{"followUpMode="} +
        (next == pike::config::QueueDeliveryMode::kAll ? "all"
                                                       : "one-at-a-time");
    return true;
  }
  if (key == "autoCompaction") {
    const bool next = !base_.auto_compaction_enabled;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetAutoCompaction{.enabled = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.auto_compaction_enabled = next;
    next_status = std::string{"autoCompaction="} + (next ? "true" : "false");
    return true;
  }
  if (key == "autoRetry") {
    const bool next = !base_.auto_retry_enabled;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetAutoRetry{.enabled = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.auto_retry_enabled = next;
    next_status = std::string{"autoRetry="} + (next ? "true" : "false");
    return true;
  }
  return false;
}

void TuiController::CycleSettingItem(const std::string& key) {
  pike::config::UserSettingsPatch patch;
  std::string next_status;
  const bool need_persist = CycleDisplaySetting(key, patch, next_status) ||
                            CycleSessionSetting(key, patch, next_status);

  if (need_persist) {
    status_message_ = next_status;
    if (!base_.resources.agent_dir.empty()) {
      auto updated = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::UpdateUserSettings{.patch = std::move(patch)}});
      if (!updated.has_value()) {
        status_message_ = ResultMessage(updated.error());
      } else if (!next_status.empty()) {
        status_message_ = next_status;
      }
    }
  }
  overlays_.UpdateSelectorItems(BuildSettingsItems());
  Render();
}

void TuiController::OpenSessionSelector(bool all_dirs) {
  std::vector<SelectorItem> items;
  std::size_t initial_idx = 0;
  items.push_back(SelectorItem{.label = "+ new session", .value = "@new"});
  auto sessions = all_dirs ? pike::session::ListAllPersistedSessions(
                                 std::string{runtime_.SessionDir()})
                           : pike::session::ListPersistedSessions(
                                 std::string{runtime_.SessionDir()},
                                 std::string{runtime_.WorkspaceRoot()});
  if (!sessions.has_value()) {
    status_message_ = ResultMessage(sessions.error());
  } else {
    for (const pike::session::SessionSummary& session : *sessions) {
      const std::string title =
          session.title.empty() ? "(untitled)" : session.title;
      std::string label = ShortSessionId(session.session_id) + "  " + title +
                          "  [" + std::to_string(session.record_count) + "]";
      std::string detail;
      if (all_dirs && !session.cwd.empty()) {
        detail = ShortenHomePath(session.cwd);
      }
      items.push_back(SelectorItem{
          .label = std::move(label),
          .value = session.path.empty() ? session.session_id : session.path,
          .detail = std::move(detail),
      });
      if (session.session_id == base_.session_id) {
        initial_idx = items.size() - 1;
      }
    }
  }
  overlays_.OpenSelector(OverlayKind::kSession, std::move(items), initial_idx,
                         all_dirs);
  Render();
}

void TuiController::OpenTreeSelector() {
  std::vector<SelectorItem> items;
  std::size_t initial_idx = 0;

  std::unordered_map<std::string_view, std::string_view> labels_by_id;
  for (const auto& lbl : base_.labels) {
    labels_by_id.emplace(lbl.target_id, lbl.label);
  }

  std::unordered_map<std::string, std::vector<const pike::session::ReadRecord*>>
      children;
  for (const pike::session::ReadRecord& rec : base_.records) {
    children[rec.parent_id].push_back(&rec);
  }

  items.push_back(SelectorItem{
      .label = base_.active_cursor.empty() ? "* (root)" : "  (root)",
      .value = "",
  });

  std::function<void(const std::string&, int)> visit =
      [&](const std::string& parent_id, int depth) {
        const auto it = children.find(parent_id);
        if (it == children.end()) return;
        for (const pike::session::ReadRecord* rec : it->second) {
          std::string preview{
              pike::session::ConversationRecordKind(rec->record)};
          if (const auto* u =
                  std::get_if<pike::session::UserPromptRecord>(&rec->record)) {
            preview += ": " + TruncateToWidth(OneLine(u->text), 46);
          } else if (const auto* a =
                         std::get_if<pike::session::AssistantTurnRecord>(
                             &rec->record)) {
            preview += ": " + TruncateToWidth(OneLine(a->text), 46);
          }
          const bool is_cur = (rec->id == base_.active_cursor);
          std::string indent(static_cast<std::size_t>(std::min(depth, 8) * 2),
                             ' ');
          std::string detail;
          if (const auto lit = labels_by_id.find(rec->id);
              lit != labels_by_id.end()) {
            detail = "[" + std::string{lit->second} + "]";
          }
          items.push_back(SelectorItem{
              .label = std::string{is_cur ? "* " : "  "} + indent +
                       ShortSessionId(rec->id) + "  " + preview,
              .value = rec->id,
              .detail = std::move(detail),
          });
          if (is_cur) {
            initial_idx = items.size() - 1;
          }
          visit(rec->id, depth + 1);
        }
      };
  visit("", 0);
  overlays_.OpenSelector(OverlayKind::kTree, std::move(items), initial_idx);
  Render();
}

void TuiController::OpenForkSelector() {
  std::vector<SelectorItem> items;
  for (const pike::session::ForkableUserMessage& msg :
       pike::session::ListForkableUserMessages(base_)) {
    items.push_back(SelectorItem{
        .label = ShortSessionId(msg.entry_id) + "  " +
                 TruncateToWidth(OneLine(msg.text), 60),
        .value = msg.entry_id,
    });
  }
  if (items.empty()) {
    overlays_.Close();
    status_message_ = "no user messages to fork";
  } else {
    overlays_.OpenSelector(OverlayKind::kFork, std::move(items));
  }
  Render();
}

void TuiController::OpenTrustSelector() {
  std::vector<SelectorItem> items{
      SelectorItem{.label = "Trust (save to trust.json)", .value = "trust"},
      SelectorItem{.label = "Trust parent folder (save to trust.json)",
                   .value = "parent"},
      SelectorItem{.label = "Trust (this session only)", .value = "session"},
      SelectorItem{.label = "Do not trust (save to trust.json)",
                   .value = "untrust"},
      SelectorItem{.label = "Do not trust (this session only)",
                   .value = "deny-session"},
      SelectorItem{.label = "Clear saved decision", .value = "clear"},
  };
  overlays_.OpenSelector(OverlayKind::kTrust, std::move(items));
  Render();
}

std::vector<SelectorItem> TuiController::BuildMcpItems() const {
  std::vector<SelectorItem> items;
  for (const pike::session::ReadMcpServer& srv : base_.mcp_servers) {
    items.push_back(SelectorItem{
        .label = srv.name + " (" + srv.state + ")",
        .value = srv.name,
        .detail = srv.exposure + " tools=" + std::to_string(srv.tool_count),
        .checked = srv.enabled,
    });
  }
  return items;
}

void TuiController::OpenMcpOverlay() {
  overlays_.OpenSelector(OverlayKind::kMcp, BuildMcpItems());
  Render();
}

void TuiController::OpenHotkeysOverlay() {
  overlays_.OpenHotkeys(keybindings_.FormatHotkeysLines());
  Render();
}

}  // namespace pike::tui::detail
