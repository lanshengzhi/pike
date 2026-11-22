#include "TuiAppInternal.hpp"

#include "pike/ai/ModelResolver.hpp"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {

// ---- Interactive Actions --------------------------------------------------

void TuiApp::DequeuePromptsToEditor() {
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
    combined += "\n\n" + editor_.text();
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

std::vector<pike::ai::ThinkingLevel> TuiApp::AvailableThinkingLevels() const {
  std::vector<pike::ai::ThinkingLevel> levels{
      pike::ai::ThinkingLevel::kOff,
  };
  const auto info = runtime_.Session().CurrentModelInfo();
  if (info.has_value() && !info->reasoning_levels.empty()) {
    for (const pike::ai::ThinkingLevel lvl : info->reasoning_levels) {
      if (lvl != pike::ai::ThinkingLevel::kOff) {
        levels.push_back(lvl);
      }
    }
    return levels;
  }
  const pike::ai::ThinkingLevel max_lvl = info.has_value()
                                              ? info->thinking.max_level
                                              : pike::ai::ThinkingLevel::kMax;
  static constexpr pike::ai::ThinkingLevel kAll[] = {
      pike::ai::ThinkingLevel::kMinimal, pike::ai::ThinkingLevel::kLow,
      pike::ai::ThinkingLevel::kMedium,  pike::ai::ThinkingLevel::kHigh,
      pike::ai::ThinkingLevel::kXHigh,   pike::ai::ThinkingLevel::kMax,
  };
  for (const pike::ai::ThinkingLevel lvl : kAll) {
    if (static_cast<int>(lvl) <= static_cast<int>(max_lvl)) {
      levels.push_back(lvl);
    }
  }
  return levels;
}

void TuiApp::SetThinkingLevel(pike::ai::ThinkingLevel level) {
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

void TuiApp::CycleThinkingLevel() {
  const auto levels = AvailableThinkingLevels();
  if (levels.size() <= 1) {
    status_message_ = "model does not support thinking levels";
    Render();
    return;
  }
  const pike::ai::ThinkingLevel current =
      pike::ai::ParseThinkingLevel(base_.thinking_level)
          .value_or(pike::ai::ThinkingLevel::kOff);
  std::size_t idx = 0;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    if (levels[i] == current) {
      idx = i;
      break;
    }
  }
  SetThinkingLevel(levels[(idx + 1) % levels.size()]);
}

void TuiApp::CycleModel(int delta) {
  if (base_.status == pike::session::SessionStatus::kRunning) {
    status_message_ = "cannot switch model while a run is active";
    Render();
    return;
  }
  std::vector<std::string> ids;
  if (!runtime_.ScopedModels().empty()) {
    for (const auto& sm : runtime_.ScopedModels()) {
      ids.push_back(sm.model.id);
    }
  } else {
    ids = runtime_.ModelIds();
  }
  if (ids.size() <= 1) {
    status_message_ = "only one model available";
    Render();
    return;
  }
  const std::string_view active = runtime_.ActiveModel();
  std::size_t idx = 0;
  for (std::size_t i = 0; i < ids.size(); ++i) {
    if (ids[i] == active) {
      idx = i;
      break;
    }
  }
  const std::size_t next =
      (idx + ids.size() + static_cast<std::size_t>(delta >= 0 ? 1 : -1)) %
      ids.size();
  SelectModel(ids[next]);
}

void TuiApp::SelectModel(const std::string& model) {
  auto submitted = runtime_.SwitchModel(model);
  if (!submitted.has_value()) {
    status_message_ = ResultMessage(submitted.error());
  } else {
    status_message_ = "model=" + model;
  }
  CloseOverlay();
  Render();
}

void TuiApp::SelectModelByPattern(const std::string& pattern) {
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

void TuiApp::RefreshCompletion(bool allow_exact) {
  if (overlay_ != Overlay::kNone && overlay_ != Overlay::kComplete) {
    return;
  }
  const std::optional<CompletionRequest> request =
      DetectCompletion(editor_.text(), editor_.cursor());
  if (!request.has_value()) {
    CloseCompletion();
    return;
  }
  std::vector<CompletionItem> items =
      request->kind == CompletionRequest::Kind::kSlashCommand
          ? CompleteSlashCommands(request->token)
          : CompleteFilePaths(request->token,
                              std::string{runtime_.WorkspaceRoot()},
                              completion_limits_);
  if (request->kind == CompletionRequest::Kind::kSlashCommand) {
    for (const pike::session::ReadPromptTemplate& tmpl :
         base_.resources.prompt_templates) {
      const std::string cmd = "/" + tmpl.name;
      if (cmd.starts_with(request->token)) {
        items.push_back(CompletionItem{
            .label = cmd + "  " + tmpl.description,
            .insert = cmd,
            .directory = false,
        });
      }
    }
    if (base_.resources.enable_skill_commands) {
      for (const pike::session::ReadSkill& skill : base_.resources.skills) {
        const std::string cmd = "/skill:" + skill.name;
        if (cmd.starts_with(request->token)) {
          items.push_back(CompletionItem{
              .label = cmd + "  " + skill.description,
              .insert = cmd,
              .directory = false,
          });
        }
      }
    }
  }
  if (items.empty()) {
    CloseCompletion();
    return;
  }
  if (!allow_exact && std::none_of(items.begin(), items.end(),
                                   [&request](const CompletionItem& item) {
                                     return item.insert != request->token;
                                   })) {
    CloseCompletion();
    return;
  }
  const bool same_request =
      overlay_ == Overlay::kComplete &&
      request->kind == completion_request_.kind &&
      request->token == completion_request_.token &&
      request->replace_begin == completion_request_.replace_begin;
  completion_request_ = *request;
  completion_items_ = std::move(items);
  if (!same_request || completion_index_ >= completion_items_.size()) {
    completion_index_ = 0;
  }
  overlay_ = Overlay::kComplete;
}

void TuiApp::MoveCompletion(int delta) {
  if (completion_items_.empty()) return;
  const std::size_t count = completion_items_.size();
  completion_index_ = delta < 0 ? (completion_index_ + count - 1) % count
                                : (completion_index_ + 1) % count;
  Render();
}

void TuiApp::AcceptCompletion() {
  if (overlay_ != Overlay::kComplete || completion_items_.empty()) return;
  const CompletionItem item = completion_items_[completion_index_];
  std::string text = editor_.text();
  const std::size_t begin =
      std::min(completion_request_.replace_begin, text.size());
  const std::size_t end =
      std::min(std::max(completion_request_.replace_end, begin), text.size());
  const std::string insert =
      completion_request_.kind == CompletionRequest::Kind::kFilePath
          ? "@" + item.insert
          : item.insert;
  text.replace(begin, end - begin, insert);
  editor_.SetText(std::move(text), begin + insert.size());
  CloseOverlay();
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

// ---- Prompt Submission & Slash Commands -----------------------------------

void TuiApp::AdmitFollowUp() {
  SubmitEditorPrompt(pike::session::PromptDelivery::kFollowUp);
}

void TuiApp::SubmitEditor() {
  SubmitEditorPrompt(pike::session::PromptDelivery::kSteer);
}

bool TuiApp::IsPromptTemplateOrSkillInvocation(std::string_view line) const {
  if (!line.starts_with('/')) return false;
  const std::size_t space = line.find_first_of(" \t\r\n");
  const std::string_view cmd =
      space == std::string_view::npos ? line : line.substr(0, space);
  if (cmd.starts_with("/skill:")) {
    if (!base_.resources.enable_skill_commands) return false;
    const std::string_view skill_name = cmd.substr(7);
    for (const pike::session::ReadSkill& s : base_.resources.skills) {
      if (s.name == skill_name) return true;
    }
    return false;
  }
  const std::string_view tmpl_name = cmd.substr(1);
  for (const pike::session::ReadPromptTemplate& pt :
       base_.resources.prompt_templates) {
    if (pt.name == tmpl_name) return true;
  }
  return false;
}

void TuiApp::SubmitPromptLine(const std::string& line,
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

void TuiApp::SubmitEditorPrompt(pike::session::PromptDelivery delivery) {
  const std::string line = TrimAscii(editor_.text());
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

bool TuiApp::HandleImmediateSlash(const std::string& command,
                                  const std::string& argument) {
  if (command == "/exit" || command == "/quit") {
    RequestExit(0);
    return true;
  }
  if (command == "/help") {
    status_message_ =
        "/new /resume /model /thinking /scoped-models /settings /tree /fork "
        "/clone /name /session /compact /copy /export /import /trust /mcp "
        "/reload /hotkeys /quit";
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
  return false;
}

bool TuiApp::HandleSessionSlash(const std::string& command,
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

bool TuiApp::HandleWorkspaceSlash(const std::string& command,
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
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::ExportSession{.output_path = argument}});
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
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::ReloadResources{}});
    if (!res.has_value()) {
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

void TuiApp::HandleSlash(const std::string& line,
                         pike::session::PromptDelivery delivery) {
  const std::size_t space = line.find_first_of(" \t\r\n");
  const std::string command =
      space == std::string::npos ? line : line.substr(0, space);
  const std::string argument = space == std::string::npos
                                   ? std::string{}
                                   : TrimAscii(line.substr(space + 1));

  if (HandleImmediateSlash(command, argument)) {
    return;
  }

  static constexpr std::string_view kIdleBuiltins[] = {
      "/model", "/new",    "/resume", "/name",    "/session", "/tree",  "/fork",
      "/clone", "/import", "/export", "/compact", "/reload",  "/trust", "/mcp",
  };
  const bool is_idle_builtin =
      std::find(std::begin(kIdleBuiltins), std::end(kIdleBuiltins), command) !=
      std::end(kIdleBuiltins);
  if (is_idle_builtin &&
      base_.status == pike::session::SessionStatus::kRunning) {
    status_message_ = "a run is active; Esc/Ctrl+C interrupts";
    Render();
    return;
  }

  if (HandleSessionSlash(command, argument) ||
      HandleWorkspaceSlash(command, argument)) {
    return;
  }

  if (IsPromptTemplateOrSkillInvocation(line)) {
    SubmitPromptLine(line, delivery);
    return;
  }
  status_message_ = "unknown command " + command;
  ClearEditor();
  Render();
}

void TuiApp::ShowSessionStats() {
  const auto model_info = runtime_.Session().CurrentModelInfo();
  const SessionUsageSummary u = ComputeSessionUsage(base_, model_info);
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
    const int pct = static_cast<int>(std::min<std::int64_t>(
        100, (u.context_tokens * 100) / u.context_window));
    body += "\nContext: " + FormatCompactCount(u.context_tokens) + " / " +
            FormatCompactCount(u.context_window) + " (" + std::to_string(pct) +
            "%)";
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

void TuiApp::HandleMcpSubcommand(const std::string& argument) {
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

void TuiApp::HandleShell(std::string command, bool exclude_from_context) {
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
  auto submitted = runtime_.Session().Submit(
      pike::session::SessionCommand{pike::session::RunUserBash{
          .command = std::move(command),
          .exclude_from_context = exclude_from_context}});
  if (!submitted.has_value()) {
    status_message_ = ResultMessage(submitted.error());
  }
  Render();
}

void TuiApp::InterruptRun() {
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
        pike::EventLoop::Milliseconds{10}, [this]() {
          if (!exit_requested_ &&
              base_.status == pike::session::SessionStatus::kRunning) {
            InterruptRun();
          }
        });
  }
}

void TuiApp::SwitchSession(const std::string& session_path_or_id) {
  auto res = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::ResumeSession{.session_path_or_id = session_path_or_id}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
    Render();
  }
}

void TuiApp::StartNewSession() {
  auto res = runtime_.Session().Submit(
      pike::session::SessionCommand{pike::session::NewSession{}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
    Render();
  }
}

}  // namespace pike::tui::detail
