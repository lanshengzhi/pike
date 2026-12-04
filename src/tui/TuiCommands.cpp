#include "TuiController.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Task.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {
namespace {

template <std::size_t N>
std::string NextCycleValue(std::string_view current,
                           const std::array<std::string_view, N>& values) {
  for (std::size_t i = 0; i < N; ++i) {
    if (current == values[i]) {
      return std::string{values[(i + 1) % N]};
    }
  }
  return std::string{values[0]};
}

template <typename T, std::size_t N>
T NextCycleEnumOrInt(const T& current, const std::array<T, N>& values) {
  for (std::size_t i = 0; i < N; ++i) {
    if (current == values[i]) {
      return values[(i + 1) % N];
    }
  }
  return values[0];
}

std::string MakeModelKey(std::string_view provider, std::string_view model_id) {
  if (provider.empty()) {
    return std::string{model_id};
  }
  return std::string{provider} + "/" + std::string{model_id};
}

std::string FormatHttpIdleTimeoutLabel(std::optional<std::uint64_t> ms) {
  if (ms.has_value()) {
    switch (*ms) {
      case 0:
        return "disabled";
      case 30000:
        return "30 sec";
      case 60000:
        return "1 min";
      case 120000:
        return "2 min";
      case 300000:
        return "5 min";
      default:
        return std::to_string(*ms / 1000) + " sec";
    }
  }
  return "5 min";
}

std::string DefaultProjectTrustLabel(
    pike::config::DefaultProjectTrust trust) noexcept {
  switch (trust) {
    case pike::config::DefaultProjectTrust::kAsk:
      return "Ask";
    case pike::config::DefaultProjectTrust::kAlways:
      return "Always trust";
    case pike::config::DefaultProjectTrust::kNever:
      return "Never trust";
  }
  return "Ask";
}

std::string BoolStr(bool value) { return value ? "true" : "false"; }

std::string ModelThinkingSummary(
    const std::map<std::string, std::string>& overrides) {
  if (overrides.empty()) {
    return "none";
  }
  return std::to_string(overrides.size()) + " configured";
}

std::vector<std::string> CollectAvailableThemeNames(
    const std::vector<pike::config::ThemeResource>& custom_themes) {
  std::vector<std::string> names{"system", "dark", "light"};
  std::vector<std::string> extras;
  for (const pike::config::ThemeResource& t : custom_themes) {
    if (!t.name.empty() && t.name != "system" && t.name != "dark" &&
        t.name != "light" &&
        std::find(extras.begin(), extras.end(), t.name) == extras.end()) {
      extras.push_back(t.name);
    }
  }
  std::sort(extras.begin(), extras.end());
  names.insert(names.end(), extras.begin(), extras.end());
  return names;
}

std::string FormatActiveBackgroundJobsSummary(
    const pike::session::ReadModelBase& base) {
  if (base.active_background_jobs.empty()) {
    return "no active background jobs";
  }
  std::string summary = "bg jobs: ";
  for (std::size_t i = 0; i < base.active_background_jobs.size(); ++i) {
    if (i > 0) {
      summary += ", ";
    }
    const pike::session::ActiveBackgroundJob& job =
        base.active_background_jobs[i];
    summary += job.job_id;
    if (!job.display_command.empty()) {
      summary += " (" + SanitizeUntrustedOneLine(job.display_command) + ")";
    }
  }
  return summary;
}

std::string ExecuteJobsSlash(const pike::session::ReadModelBase& base,
                             pike::frontend::SessionChannel& channel,
                             std::string_view argument) {
  const std::string arg = TrimAscii(argument);
  if (arg.empty() || arg == "list") {
    return FormatActiveBackgroundJobsSummary(base);
  }
  if (arg == "stop" || arg == "stop all") {
    auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::StopBackgroundJob{.job_id = {}}});
    return res.has_value() ? std::string{"stopping all background jobs"}
                           : ResultMessage(res.error());
  }
  constexpr std::string_view kStopPrefix = "stop ";
  if (arg.starts_with(kStopPrefix)) {
    const std::string target = TrimAscii(arg.substr(kStopPrefix.size()));
    const std::string job_id = target == "all" ? std::string{} : target;
    auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::StopBackgroundJob{.job_id = job_id}});
    if (!res.has_value()) {
      return ResultMessage(res.error());
    }
    return job_id.empty() ? std::string{"stopping all background jobs"}
                          : ("stopping background job " + job_id);
  }
  return "usage: /jobs [list | stop <job_id|all>]";
}

}  // namespace

// ---- Interactive Actions --------------------------------------------------

void TuiController::DequeuePromptsToEditor() {
  if (base_.queued_prompts.empty()) {
    SetTransientStatus("no queued prompts to restore");
    Render();
    return;
  }
  std::string combined;
  for (const pike::session::QueuedPrompt& qp : base_.queued_prompts) {
    if (qp.synthetic) {
      continue;
    }
    if (!combined.empty()) combined += "\n\n";
    combined += qp.text;
  }
  if (combined.empty()) {
    SetTransientStatus("no user queued prompts to restore");
    Render();
    return;
  }
  if (!editor_.empty()) {
    combined += "\n\n" + editor_.ExpandedText();
  }
  auto cleared = channel_.Submit(
      pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
  if (!cleared.has_value()) {
    SetPersistentStatus(ResultMessage(cleared.error()));
    Render();
    return;
  }
  editor_.SetText(std::move(combined), kEditorEnd);
  SetTransientStatus("restored queued prompts to editor");
  Render();
}

void TuiController::SetThinkingLevel(pike::ai::ThinkingLevel level) {
  auto res = channel_.Submit(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = level}});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
  } else {
    SetTransientStatus("thinking=" +
                       std::string{pike::ai::ThinkingLevelName(level)});
  }
  Render();
}

void TuiController::CycleThinkingLevel() {
  auto cycled = channel_.CycleThinkingLevel();
  if (!cycled.has_value()) {
    SetPersistentStatus(ResultMessage(cycled.error()));
  } else if (!cycled->has_value()) {
    SetTransientStatus("model does not support thinking levels");
  } else {
    SetTransientStatus("thinking=" +
                       std::string{pike::ai::ThinkingLevelName(**cycled)});
  }
  Render();
}

void TuiController::CycleModel(int delta) {
  auto cycled = channel_.CycleModel(/*backward=*/delta < 0);
  if (!cycled.has_value()) {
    SetPersistentStatus(ResultMessage(cycled.error()));
    Render();
    return;
  }
  if (!cycled->has_value()) {
    SetTransientStatus(channel_.Models().Catalog().ScopedModels().empty()
                           ? "only one model available"
                           : "only one model in scope");
    Render();
    return;
  }
  const pike::frontend::SessionChannel::ModelCycleResult& res = **cycled;
  std::string msg = "model=" + res.model.id;
  if (res.model.SupportsReasoning() &&
      res.thinking_level != pike::ai::ThinkingLevel::kOff) {
    msg += " (thinking=" +
           std::string{pike::ai::ThinkingLevelName(res.thinking_level)} + ")";
  }
  SetTransientStatus(std::move(msg));
  overlays_.Close();
  Render();
}

void TuiController::ApplyModelThinkingOverrideAfterSwitch(
    std::string_view chosen_provider, const std::string& model_id,
    const std::optional<pike::ai::ModelInfo>& chosen_info) {
  if (chosen_provider.empty()) {
    return;
  }
  const std::string key = MakeModelKey(chosen_provider, model_id);
  const auto& overrides = EffectiveSettings().tui.model_thinking_levels;
  const auto ov = overrides.find(key);
  if (ov == overrides.end()) {
    return;
  }
  const auto parsed = pike::ai::ParseThinkingLevel(ov->second);
  if (!parsed.has_value()) {
    return;
  }
  const pike::ai::ThinkingLevel effective =
      chosen_info.has_value() ? chosen_info->ClampThinking(*parsed) : *parsed;
  auto th_res = channel_.Submit(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = effective}});
  if (th_res.has_value()) {
    SetTransientStatus(status_message_ + " (thinking=" +
                       std::string{pike::ai::ThinkingLevelName(effective)} +
                       ")");
  }
}

void TuiController::SelectModel(const std::string& model) {
  auto submitted = channel_.Submit(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = model}});
  if (!submitted.has_value()) {
    SetPersistentStatus(ResultMessage(submitted.error()));
  } else {
    SetTransientStatus("model=" + model);
    std::optional<pike::ai::ModelInfo> chosen_info = CurrentModelInfo();
    std::string chosen_provider;
    if (chosen_info.has_value() && chosen_info->id == model) {
      chosen_provider = chosen_info->provider;
    } else {
      for (const pike::ai::ModelInfo& m : AvailableChatModels()) {
        if (m.id == model) {
          chosen_info = m;
          chosen_provider = m.provider;
          break;
        }
      }
    }
    ApplyModelThinkingOverrideAfterSwitch(chosen_provider, model, chosen_info);
  }
  overlays_.Close();
  Render();
}

void TuiController::OnSelectModel(const std::string& model) {
  SelectModel(model);
}

void TuiController::OnSelectDefaultModel(const std::string& provider,
                                         const std::string& model_id) {
  auto submitted = channel_.Submit(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = model_id}});
  if (!submitted.has_value()) {
    SetPersistentStatus(ResultMessage(submitted.error()));
    overlays_.Close();
    Render();
    return;
  }
  const std::string eff_provider =
      provider.empty() ? std::string{CurrentProviderName()} : provider;
  std::optional<pike::ai::ModelInfo> chosen_info = CurrentModelInfo();
  if (!chosen_info.has_value() || chosen_info->id != model_id) {
    for (const pike::ai::ModelInfo& m : AvailableChatModels()) {
      if (m.id == model_id &&
          (eff_provider.empty() || m.provider == eff_provider)) {
        chosen_info = m;
        break;
      }
    }
  }
  pike::config::UserSettingsPatch patch;
  patch.default_provider = eff_provider;
  patch.default_model = model_id;
  SetTransientStatus("model=" + model_id + " (saved as default)");
  ApplyModelThinkingOverrideAfterSwitch(eff_provider, model_id, chosen_info);

  if (!base_.resources.config_dir.empty()) {
    auto updated = channel_.Submit(pike::session::SessionCommand{
        pike::session::UpdateUserSettings{.patch = std::move(patch)}});
    if (!updated.has_value()) {
      SetPersistentStatus(ResultMessage(updated.error()));
    }
  } else {
    local_settings_.tui.default_provider = eff_provider;
    local_settings_.default_model = model_id;
  }
  overlays_.Close();
  Render();
}

void TuiController::OnSelectThinking(pike::ai::ThinkingLevel level) {
  SetThinkingLevel(level);
}

void TuiController::OnSaveDefaultThinking(pike::ai::ThinkingLevel level) {
  auto res = channel_.Submit(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = level}});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
    Render();
    return;
  }
  const std::string level_name{pike::ai::ThinkingLevelName(level)};
  std::string current_provider{CurrentProviderName()};
  std::string current_id{CurrentActiveModel()};
  if (const auto info = CurrentModelInfo(); info.has_value()) {
    current_provider = info->provider;
    current_id = info->id;
  } else if (current_id.empty()) {
    current_id = base_.model;
  }
  const std::string model_key = MakeModelKey(current_provider, current_id);
  const bool has_model_override =
      !model_key.empty() &&
      EffectiveSettings().tui.model_thinking_levels.contains(model_key);

  pike::config::UserSettingsPatch patch;
  if (has_model_override) {
    patch.model_thinking_levels.emplace(model_key, level_name);
  } else {
    patch.default_thinking = level_name;
  }
  SetTransientStatus("thinking=" + level_name + " (saved as default)");
  if (!base_.resources.config_dir.empty()) {
    auto updated = channel_.Submit(pike::session::SessionCommand{
        pike::session::UpdateUserSettings{.patch = std::move(patch)}});
    if (!updated.has_value()) {
      SetPersistentStatus(ResultMessage(updated.error()));
    }
  } else if (has_model_override) {
    local_settings_.tui.model_thinking_levels[model_key] = level_name;
  } else {
    local_settings_.default_thinking = level_name;
  }
  Render();
}

void TuiController::OnApplyScopedModels(
    const std::optional<std::vector<std::string>>& enabled_model_ids,
    bool persist) {
  const std::vector<pike::ai::ModelInfo> available = BuildAvailableModelsList();
  std::vector<pike::ai::ScopedModel> scoped;
  if (enabled_model_ids.has_value()) {
    user_cleared_scoped_models_ = enabled_model_ids->empty();
    for (const std::string& pattern : *enabled_model_ids) {
      for (const pike::ai::ModelInfo& m : available) {
        if (MakeModelKey(m.provider, m.id) == pattern || m.id == pattern) {
          scoped.push_back(pike::ai::ScopedModel{.model = m});
          break;
        }
      }
    }
  } else {
    user_cleared_scoped_models_ = false;
  }
  channel_.Models().Catalog().SetScopedModels(std::move(scoped));
  RefreshStartupHeader();

  if (persist) {
    pike::config::UserSettingsPatch patch;
    if (!enabled_model_ids.has_value()) {
      patch.clear_enabled_models = true;
      SetTransientStatus("saved scoped models: all enabled");
    } else {
      patch.enabled_models = *enabled_model_ids;
      SetTransientStatus("saved " + std::to_string(enabled_model_ids->size()) +
                         " scoped model(s)");
    }
    if (!base_.resources.config_dir.empty()) {
      auto updated = channel_.Submit(pike::session::SessionCommand{
          pike::session::UpdateUserSettings{.patch = std::move(patch)}});
      if (!updated.has_value()) {
        SetPersistentStatus(ResultMessage(updated.error()));
      }
    } else {
      local_settings_.enabled_models = enabled_model_ids.has_value()
                                           ? *enabled_model_ids
                                           : std::vector<std::string>{};
    }
  } else {
    SetTransientStatus(enabled_model_ids.has_value()
                           ? std::to_string(enabled_model_ids->size()) +
                                 " scoped model(s) active"
                           : std::string{"all models enabled"});
  }
  Render();
}

void TuiController::OnCycleSetting(const std::string& key) {
  CycleSettingItem(key);
}

void TuiController::OnPreviewTheme(const std::string& theme_selector) {
  theme_ =
      Theme::Resolve(theme_selector, base_.resources.themes, terminal_colors_,
                     caps_.true_color, nullptr, terminal_appearance_hint_);
  transcript_.InvalidateAll();
  RefreshStartupHeader();
  renderer_.RequestFullRedraw();
  Render();
}

void TuiController::OnApplyTheme(const std::string& theme_selector) {
  if (!base_.resources.config_dir.empty()) {
    pike::config::UserSettingsPatch patch;
    patch.theme = theme_selector;
    auto updated = channel_.Submit(pike::session::SessionCommand{
        pike::session::UpdateUserSettings{.patch = std::move(patch)}});
    if (!updated.has_value()) {
      SetPersistentStatus(ResultMessage(updated.error()));
      Render();
      return;
    }
  } else {
    local_settings_.tui.theme = theme_selector;
  }

  cli_use_theme_.clear();
  active_theme_selector_ = theme_selector;
  theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                          terminal_colors_, caps_.true_color, nullptr,
                          terminal_appearance_hint_);
  transcript_.InvalidateAll();
  RefreshStartupHeader();
  renderer_.RequestFullRedraw();
  SetTransientStatus("theme=" + active_theme_selector_);

  if (overlays_.Kind() == OverlayKind::kSettings) {
    const pike::config::Settings& eff = EffectiveSettings();
    overlays_.RefreshSettingsOverlay(BuildSettingsItems(),
                                     eff.tui.model_thinking_levels,
                                     eff.default_thinking.value_or("off"));
  }
  Render();
}

void TuiController::OnSetModelThinkingLevel(
    const std::string& provider, const std::string& model_id,
    const std::optional<pike::ai::ThinkingLevel>& level) {
  const std::string key = MakeModelKey(provider, model_id);
  pike::config::UserSettingsPatch patch;
  if (level.has_value()) {
    patch.model_thinking_levels.emplace(
        key, std::string{pike::ai::ThinkingLevelName(*level)});
  } else {
    patch.model_thinking_levels.emplace(key, std::nullopt);
  }

  if (!base_.resources.config_dir.empty()) {
    auto updated = channel_.Submit(pike::session::SessionCommand{
        pike::session::UpdateUserSettings{.patch = std::move(patch)}});
    if (!updated.has_value()) {
      SetPersistentStatus(ResultMessage(updated.error()));
      Render();
      return;
    }
  } else if (level.has_value()) {
    local_settings_.tui.model_thinking_levels[key] =
        std::string{pike::ai::ThinkingLevelName(*level)};
  } else {
    local_settings_.tui.model_thinking_levels.erase(key);
  }

  if (level.has_value()) {
    const std::string level_name{pike::ai::ThinkingLevelName(*level)};
    SetTransientStatus(key + " thinking=" + level_name);
    std::string cur_provider{CurrentProviderName()};
    std::string cur_id{CurrentActiveModel()};
    if (const auto info = CurrentModelInfo(); info.has_value()) {
      cur_provider = info->provider;
      cur_id = info->id;
    }
    if (cur_id == model_id && (provider.empty() || cur_provider.empty() ||
                               cur_provider == provider)) {
      (void)channel_.Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = *level}});
    }
  } else {
    SetTransientStatus("cleared thinking override for " + key);
  }

  if (overlays_.Kind() == OverlayKind::kSettings) {
    const pike::config::Settings& eff = EffectiveSettings();
    overlays_.RefreshSettingsOverlay(BuildSettingsItems(),
                                     eff.tui.model_thinking_levels,
                                     eff.default_thinking.value_or("off"));
  }
  Render();
}

void TuiController::SelectModelByPattern(const std::string& pattern) {
  const std::vector<pike::ai::ModelInfo> available = AvailableChatModels();
  if (!available.empty()) {
    const auto res =
        pike::ai::ResolveCliModel(pattern, available, std::nullopt);
    if (!res.error.empty()) {
      SetPersistentStatus(res.error);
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
    const std::vector<pike::session::ResourceCommand> resource_commands =
        pike::session::ListResourceCommands(base_);
    std::vector<ExtraSlashCommand> extras;
    extras.reserve(resource_commands.size());
    for (const pike::session::ResourceCommand& rc : resource_commands) {
      extras.push_back(ExtraSlashCommand{
          .name = rc.name,
          .description = rc.description,
      });
    }
    items = CompleteSlashCommands(request->token, extras);
  } else {
    items =
        CompleteFilePaths(request->token, std::string{channel_.WorkspaceRoot()},
                          completion_limits_);
  }
  if (items.empty()) {
    overlays_.CloseCompletion();
    return;
  }
  const bool exact_slash_match =
      request->kind == CompletionRequest::Kind::kSlashCommand &&
      items.front().insert == request->token &&
      std::none_of(items.begin() + 1, items.end(),
                   [&request](const CompletionItem& item) {
                     return item.insert.starts_with(request->token);
                   });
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
  std::vector<pike::ai::ImageBlock> images = std::move(pending_images_);
  std::vector<PendingImageMeta> image_meta = std::move(pending_image_meta_);
  ClearEditor();
  if (queued) {
    SetTransientStatus(delivery == pike::session::PromptDelivery::kFollowUp
                           ? "follow-up queued"
                           : "steering queued");
  } else {
    ClearStatus();
  }
  const std::uint64_t prompt_runs_before = base_.prompt_runs;
  pike::session::SessionCommand submit_command{pike::session::SubmitPrompt{
      .prompt = line, .images = std::move(images), .delivery = delivery}};
  auto submitted = channel_.Submit(submit_command);
  if (!submitted.has_value()) {
    editor_.SetText(line, kEditorEnd);
    const bool run_ended_aborted =
        base_.prompt_runs == prompt_runs_before + 1 &&
        base_.last_outcome == pike::session::RunOutcome::kAborted;
    if (!run_ended_aborted) {
      pending_images_ = std::move(
          std::get<pike::session::SubmitPrompt>(submit_command).images);
      pending_image_meta_ = std::move(image_meta);
      SetPersistentStatus(ResultMessage(submitted.error()));
    }
    RefreshCompletion(/*allow_exact=*/false);
    Render();
    return;
  }
  if (!line.empty()) {
    history_.Add(line);
  }
  ResetHistoryCursor(history_cursor_, history_);
  Render();
}

void TuiController::SubmitEditorPrompt(pike::session::PromptDelivery delivery) {
  const std::string line = TrimAscii(editor_.ExpandedText());
  if (line.empty() && pending_images_.empty()) return;
  if (!line.empty() && line.front() == '/') {
    HandleSlash(line, delivery);
    return;
  }
  if (!line.empty() && line.front() == '!') {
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
  (void)argument;
  if (command == "/quit") {
    RequestExit(0);
    return true;
  }
  if (command == "/help") {
    SetTransientStatus(FormatSlashHelpLine());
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
      SetTransientStatus(
          "usage: /thinking [off|minimal|low|medium|high|xhigh|max]");
      Render();
    }
    return true;
  }
  if (command == "/name") {
    ClearEditor();
    if (argument.empty()) {
      SetTransientStatus(base_.session_name.empty()
                             ? "session has no name (use /name <name>)"
                             : "session name: " + base_.session_name);
    } else {
      auto res = channel_.Submit(pike::session::SessionCommand{
          pike::session::SetSessionName{.name = argument}});
      if (res.has_value()) {
        SetTransientStatus("session named: " + argument);
      } else {
        SetPersistentStatus(ResultMessage(res.error()));
      }
    }
    Render();
    return true;
  }
  if (command == "/session") {
    ClearEditor();
    ShowSessionStats();
    return true;
  }
  if (command == "/jobs") {
    ClearEditor();
    SetTransientStatus(ExecuteJobsSlash(base_, channel_, argument));
    Render();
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
      auto res = channel_.Submit(pike::session::SessionCommand{
          pike::session::SwitchBranch{.record_id = target}});
      if (!res.has_value()) {
        SetPersistentStatus(ResultMessage(res.error()));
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
      auto res = channel_.Submit(pike::session::SessionCommand{
          pike::session::ForkSession{.entry_id = argument, .at_entry = false}});
      if (!res.has_value()) {
        SetPersistentStatus(ResultMessage(res.error()));
        Render();
      }
    }
    return true;
  }
  if (command == "/clone") {
    ClearEditor();
    auto res = channel_.Submit(
        pike::session::SessionCommand{pike::session::CloneSession{}});
    if (!res.has_value()) {
      SetPersistentStatus(ResultMessage(res.error()));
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
      SetTransientStatus("usage: /import <path.jsonl>");
      Render();
      return true;
    }
    auto res = channel_.Submit(pike::session::SessionCommand{
        pike::session::ImportSession{.input_path = argument}});
    if (!res.has_value()) {
      SetPersistentStatus(ResultMessage(res.error()));
      Render();
    }
    return true;
  }
  if (command == "/export") {
    ClearEditor();
    auto res = channel_.Submit(pike::session::SessionCommand{
        pike::session::ExportSession{.output_path = argument}});
    if (!res.has_value()) {
      SetPersistentStatus(ResultMessage(res.error()));
    }
    Render();
    return true;
  }
  if (command == "/compact") {
    ClearEditor();
    auto submitted = channel_.Submit(pike::session::SessionCommand{
        pike::session::CompactSession{.instructions = argument}});
    if (submitted.has_value()) {
      SetTransientStatus("compaction boundary recorded");
    } else {
      SetPersistentStatus(ResultMessage(submitted.error()));
    }
    Render();
    return true;
  }
  if (command == "/reload") {
    ClearEditor();
    pending_model_refresh_after_reload_ = true;
    auto res = channel_.Submit(
        pike::session::SessionCommand{pike::session::ReloadResources{}});
    if (!res.has_value()) {
      pending_model_refresh_after_reload_ = false;
      SetPersistentStatus(ResultMessage(res.error()));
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
      SetTransientStatus(
          "usage: /trust [approve|parent|session|deny|deny_session|clear]");
      Render();
      return true;
    }
    auto res = channel_.Submit(pike::session::SessionCommand{
        pike::session::SetProjectTrust{.action = *action}});
    if (!res.has_value()) {
      SetPersistentStatus(ResultMessage(res.error()));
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
  if (command == "/provider") {
    ClearEditor();
    OpenProviderOverlay();
    return true;
  }
  if (command == "/login") {
    ClearEditor();
    OpenProviderOverlay(argument);
    return true;
  }
  if (command == "/logout") {
    ClearEditor();
    if (argument.empty()) {
      OpenProviderOverlay();
    } else {
      OnProviderLogout(argument);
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
      SetTransientStatus("a run is active; Esc/Ctrl+C interrupts");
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
  SetTransientStatus("unknown command " + command);
  ClearEditor();
  Render();
}

void TuiController::ShowSessionStats() {
  const auto model_info = CurrentModelInfo();
  const pike::session::SessionStats u =
      pike::session::ComputeSessionStats(base_, model_info);
  std::string cost_display = "—";
  if (u.has_known_cost) {
    std::array<char, 32> cost_buf{};
    std::snprintf(cost_buf.data(), cost_buf.size(), "$%.4f", u.total_cost_usd);
    cost_display = cost_buf.data();
  }

  std::string body = "ID: " + base_.session_id;
  if (!base_.session_name.empty()) {
    body += "  (" + base_.session_name + ")";
  }
  body += "\nLocator: " + (base_.session_locator.empty()
                               ? std::string{"(in-memory)"}
                               : base_.session_locator);
  body +=
      "\nModel: " +
      (base_.model.empty() ? std::string{CurrentActiveModel()} : base_.model) +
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
          " total=" + std::to_string(u.total_tokens) +
          "  Cost: " + cost_display;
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
  } else if (u.context_tokens.has_value()) {
    body += "\nContext: " + FormatCompactCount(*u.context_tokens) +
            " (window unknown)";
  }
  transcript_.AddNotice(TranscriptNotice{
      .kind = TranscriptNotice::Kind::kInfo,
      .title = "Session statistics",
      .body = std::move(body),
  });
  SetTransientStatus("session " + base_.session_id +
                     "  records=" + std::to_string(base_.records.size()));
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
        SetTransientStatus(
            "usage: /mcp exposure <server> "
            "<deferred|direct|hidden>");
        Render();
        return;
      }
      mcp_cmd.action = pike::session::McpAction::kSetExposure;
      mcp_cmd.server = rest.substr(0, sp2);
      mcp_cmd.exposure = TrimAscii(rest.substr(sp2 + 1));
    } else {
      SetTransientStatus(
          "usage: /mcp [status|reconnect [srv]|enable <srv>|disable "
          "<srv>|exposure <srv> <mode>|logout <srv>]");
      Render();
      return;
    }
  }
  auto res = channel_.Submit(pike::session::SessionCommand{std::move(mcp_cmd)});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
  }
  Render();
}

void TuiController::HandleShell(std::string command,
                                bool exclude_from_context) {
  command = TrimAscii(command);
  if (command.empty()) {
    SetTransientStatus("usage: !<shell command> or !!<shell command>");
    Render();
    return;
  }
  if (base_.status != pike::session::SessionStatus::kIdle) {
    SetTransientStatus("a run is active; Esc/Ctrl+C interrupts");
    Render();
    return;
  }
  ClearEditor();
  SetTransientStatus("running shell command");
  const std::string cmd_copy = command;
  auto submitted =
      channel_.Submit(pike::session::SessionCommand{pike::session::RunUserBash{
          .command = std::move(command),
          .exclude_from_context = exclude_from_context}});
  if (!submitted.has_value()) {
    SetPersistentStatus(ResultMessage(submitted.error()));
  } else {
    OnUserBashStarted(cmd_copy, exclude_from_context);
  }
  Render();
}

void TuiController::InterruptRun() {
  ClearTransientStatus();
  auto submitted = channel_.Submit(
      pike::session::SessionCommand{pike::session::InterruptRun{}});
  if (!submitted.has_value()) {
    SetPersistentStatus(ResultMessage(submitted.error()));
  }
  Render();
  if (base_.status == pike::session::SessionStatus::kRunning &&
      interrupt_retries_ < 50) {
    ++interrupt_retries_;
    const auto weak = lifetime_.Weak();
    (void)channel_.Loop().ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{10}, [weak]() {
          if (TuiController* self = weak.Get();
              self != nullptr && !self->exit_requested_ &&
              self->base_.status == pike::session::SessionStatus::kRunning) {
            self->InterruptRun();
          }
        });
  }
}

void TuiController::SwitchSession(const std::string& session_path_or_id) {
  auto res = channel_.Submit(pike::session::SessionCommand{
      pike::session::ResumeSession{.session_path_or_id = session_path_or_id}});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
    Render();
  }
}

void TuiController::StartNewSession() {
  auto res = channel_.Submit(
      pike::session::SessionCommand{pike::session::NewSession{}});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
    Render();
  }
}

// ---- Overlay Openers & Settings / MCP State -------------------------------

std::string_view TuiController::CurrentActiveModel() const noexcept {
  const std::string& model =
      !base_.model.empty() ? base_.model : channel_.Snapshot().model;
  return model;
}

std::string_view TuiController::CurrentProviderName() const noexcept {
  if (!base_.provider.empty()) {
    return base_.provider;
  }
  const std::string& snap_provider = channel_.Snapshot().provider;
  if (!snap_provider.empty()) {
    return snap_provider;
  }
  if (channel_.Models().Inference().IsMock()) {
    return "mock";
  }
  return {};
}

std::optional<pike::ai::ModelInfo> TuiController::CurrentModelInfo() const {
  const std::string_view active = CurrentActiveModel();
  if (active.empty()) {
    return std::nullopt;
  }
  return channel_.Models().Catalog().ResolveModel(active);
}

std::vector<pike::ai::ModelInfo> TuiController::AvailableChatModels() const {
  std::vector<pike::ai::ModelInfo> out;
  for (pike::ai::ModelInfo& m : channel_.Models().Catalog().AvailableModels()) {
    if (m.kind == pike::ai::ModelKind::kChat) {
      out.push_back(std::move(m));
    }
  }
  return out;
}

std::vector<pike::ai::ModelInfo> TuiController::BuildAvailableModelsList()
    const {
  std::vector<pike::ai::ModelInfo> out = AvailableChatModels();
  if (out.empty() &&
      (channel_.Models().Inference().IsMock() || base_.provider == "mock")) {
    out.push_back(pike::ai::ModelInfo{
        .id = "mock",
        .name = "Mock Model",
        .provider = "mock",
    });
  }
  return out;
}

void TuiController::RefreshModelsAsync() {
  const std::uint64_t gen = active_model_refresh_op_.Begin();
  auto in_sync = std::make_shared<bool>(true);
  const auto weak = lifetime_.Weak();
  auto task = channel_.Models().Catalog().Refresh(
      pike::ai::CatalogRefreshOptions{.force_refresh = true,
                                      .save_cache = true},
      active_model_refresh_op_.cancel.Token());
  active_model_refresh_op_.AttachOp(
      gen,
      pike::StartTask(
          channel_.Loop(), std::move(task),
          [weak, gen,
           in_sync](pike::Result<pike::ai::CatalogRefreshReport> res) {
            TuiController* self = weak.Get();
            if (self == nullptr ||
                !self->active_model_refresh_op_.IsCurrent(gen)) {
              return;
            }
            self->active_model_refresh_op_.Clear(gen);
            if (!res.has_value()) {
              self->SetPersistentStatus("model refresh failed: " +
                                        res.error().message);
              if (!*in_sync) {
                std::vector<pike::ai::ModelInfo> avail =
                    self->BuildAvailableModelsList();
                if (self->overlays_.Kind() == OverlayKind::kModel) {
                  std::vector<pike::ai::ModelInfo> scoped;
                  for (const auto& sm :
                       self->channel_.Models().Catalog().ScopedModels()) {
                    scoped.push_back(sm.model);
                  }
                  self->overlays_.RefreshModelOverlay(
                      std::move(avail), std::move(scoped), "", false,
                      "Could not refresh model catalogs: " +
                          res.error().message);
                } else if (self->overlays_.Kind() ==
                           OverlayKind::kScopedModels) {
                  self->overlays_.RefreshScopedModelsOverlay(
                      std::move(avail),
                      "Model refresh failed; showing cached models.", false,
                      true);
                }
                self->Render();
              }
              return;
            }
            if (*in_sync) {
              return;
            }
            std::vector<pike::ai::ModelInfo> avail =
                self->BuildAvailableModelsList();
            if (self->overlays_.Kind() == OverlayKind::kModel) {
              std::vector<pike::ai::ModelInfo> scoped;
              for (const auto& sm :
                   self->channel_.Models().Catalog().ScopedModels()) {
                scoped.push_back(sm.model);
              }
              self->overlays_.RefreshModelOverlay(
                  std::move(avail), std::move(scoped), "", true, "");
              self->Render();
            } else if (self->overlays_.Kind() == OverlayKind::kScopedModels) {
              self->overlays_.RefreshScopedModelsOverlay(std::move(avail), "",
                                                         true, false);
              self->Render();
            }
          }));
  *in_sync = false;
}

void TuiController::OpenModelSelector() {
  ModelOverlayState state;
  const pike::config::Settings& eff = EffectiveSettings();
  state.all_models = BuildAvailableModelsList();
  for (const pike::ai::ScopedModel& sm :
       channel_.Models().Catalog().ScopedModels()) {
    state.scoped_models.push_back(sm.model);
  }
  state.current_provider = std::string{CurrentProviderName()};
  state.current_model_id = std::string{CurrentActiveModel()};
  if (const auto info = CurrentModelInfo(); info.has_value()) {
    state.current_provider = info->provider;
    state.current_model_id = info->id;
  }
  state.default_provider = eff.tui.default_provider.value_or("");
  state.default_model_id = eff.default_model.value_or("");
  overlays_.OpenModelOverlay(std::move(state));
  Render();
  RefreshModelsAsync();
}

void TuiController::OpenThinkingSelector() {
  ThinkingOverlayState state;
  const pike::config::Settings& eff = EffectiveSettings();
  const std::string_view active_model = CurrentActiveModel();
  state.levels =
      channel_.Models().Catalog().AvailableThinkingLevels(active_model);
  state.current_level = base_.thinking_level;

  std::string cur_provider{CurrentProviderName()};
  std::string cur_id{active_model};
  if (const auto info = CurrentModelInfo(); info.has_value()) {
    cur_provider = info->provider;
    cur_id = info->id;
  }
  const std::string key = MakeModelKey(cur_provider, cur_id);
  if (const auto ov = eff.tui.model_thinking_levels.find(key);
      ov != eff.tui.model_thinking_levels.end()) {
    state.default_level = ov->second;
  } else {
    state.default_level = eff.default_thinking;
  }
  overlays_.OpenThinkingOverlay(std::move(state));
  Render();
}

void TuiController::OpenScopedModelsOverlay() {
  ScopedModelsOverlayState state;
  state.all_models = BuildAvailableModelsList();

  std::unordered_map<std::string, std::string> by_short_id;
  for (const pike::ai::ModelInfo& m : state.all_models) {
    by_short_id.try_emplace(m.id, MakeModelKey(m.provider, m.id));
  }

  const auto& cfg_enabled = EffectiveSettings().enabled_models;
  const std::vector<pike::ai::ScopedModel> runtime_scoped =
      channel_.Models().Catalog().ScopedModels();
  if (!runtime_scoped.empty()) {
    std::vector<std::string> ids;
    for (const pike::ai::ScopedModel& sm : runtime_scoped) {
      ids.push_back(MakeModelKey(sm.model.provider, sm.model.id));
    }
    state.enabled_ids = std::move(ids);
  } else if (!cfg_enabled.empty()) {
    std::vector<std::string> ids;
    for (const std::string& pat : cfg_enabled) {
      if (pat.find('/') == std::string::npos) {
        if (const auto it = by_short_id.find(pat); it != by_short_id.end()) {
          ids.push_back(it->second);
          continue;
        }
      }
      ids.push_back(pat);
    }
    state.enabled_ids = std::move(ids);
  } else if (user_cleared_scoped_models_) {
    state.enabled_ids = std::vector<std::string>{};
  }

  overlays_.OpenScopedModelsOverlay(std::move(state));
  Render();
  RefreshModelsAsync();
}

std::vector<SettingsItemSpec> TuiController::BuildSettingsItems() const {
  const pike::config::Settings& s = EffectiveSettings();
  return {
      {"theme", "Theme", active_theme_selector_,
       "Color theme for the interface", true},
      {"model_thinking_levels", "Default thinking level per model",
       ModelThinkingSummary(s.tui.model_thinking_levels),
       "Override the default thinking level for specific models", true},
      {"default_thinking", "Thinking level", base_.thinking_level,
       "Reasoning level for models that support extended thinking", false},
      {"auto_compaction", "Auto-compact",
       BoolStr(base_.auto_compaction_enabled),
       "Automatically compact context when it gets too large", false},
      {"auto_retry", "Auto retry", BoolStr(base_.auto_retry_enabled),
       "Automatically retry transient provider errors with backoff", false},
      {"steering_mode", "Steering mode", base_.steering_mode,
       "Enter while streaming queues steering messages ('one_at_a_time' or "
       "'all')",
       false},
      {"follow_up_mode", "Follow-up mode", base_.follow_up_mode,
       "Alt+Enter queues follow-up messages until agent stops "
       "('one_at_a_time' or 'all')",
       false},
      {"http_idle_timeout_ms", "HTTP idle timeout",
       FormatHttpIdleTimeoutLabel(s.http_idle_timeout_ms),
       "Maximum idle gap while waiting for HTTP headers or body chunks", false},
      {"hide_thinking_block", "Hide thinking", BoolStr(hide_thinking_),
       "Hide thinking blocks in assistant responses", false},
      {"markdown_mermaid", "Mermaid diagrams", s.tui.markdown.mermaid,
       "Render Mermaid code blocks as Unicode diagrams", false},
      {"show_cache_miss_notices", "Cache miss notices",
       BoolStr(s.tui.show_cache_miss_notices),
       "Show transcript notices for cache costs and recovery diagnostics",
       false},
      {"quiet_startup", "Quiet startup", s.tui.quiet_startup,
       "Disable verbose printing at startup (header: keep startup header)",
       false},
      {"default_project_trust", "Default project trust",
       DefaultProjectTrustLabel(s.default_project_trust),
       "Fallback behavior when no saved trust decision applies", false},
      {"double_escape_action", "Double-escape action",
       s.tui.double_escape_action,
       "Action when pressing Escape twice with empty editor", false},
      {"tree_filter_mode", "Tree filter mode", s.tui.tree_filter_mode,
       "Default filter when opening /tree", false},
      {"enable_skill_commands", "Skill commands",
       BoolStr(s.tui.enable_skill_commands),
       "Register skills as /skill:name commands", false},
      {"show_images", "Show images", BoolStr(s.tui.terminal.show_images),
       "Render images inline in terminal", false},
      {"image_width_cells", "Image width",
       std::to_string(s.tui.terminal.image_width_cells),
       "Preferred inline image width in terminal cells", false},
      {"auto_resize_images", "Auto-resize images",
       BoolStr(s.tui.images.auto_resize),
       "Resize large images to 2000x2000 max for model compatibility", false},
      {"block_images", "Block images", BoolStr(s.tui.images.block_images),
       "Prevent images from being sent to LLM providers", false},
      {"show_hardware_cursor", "Show hardware cursor",
       BoolStr(caps_.hardware_cursor),
       "Use the terminal cursor instead of Pike's drawn cursor", false},
      {"editor_padding_x", "Editor padding",
       std::to_string(s.tui.editor_padding_x),
       "Horizontal padding for input editor (0-3)", false},
      {"output_pad", "Output padding", std::to_string(s.tui.output_pad),
       "Horizontal padding for messages, tool output, and command output",
       false},
      {"autocomplete_max_visible", "Autocomplete max items",
       std::to_string(overlays_.AutocompleteMaxVisible()),
       "Max visible items in autocomplete dropdown (3-20)", false},
      {"clear_on_shrink", "Clear on shrink", BoolStr(caps_.clear_on_shrink),
       "Clear empty rows when content shrinks (may cause flicker)", false},
      {"show_terminal_progress", "Terminal progress",
       BoolStr(s.tui.terminal.show_terminal_progress),
       "Show OSC 9;4 progress indicators in the terminal tab bar", false},
      {"tui_mode", "TUI mode",
       renderer_.mode() == TuiMode::kFullscreen ? "fullscreen" : "regular",
       "Interface layout; regular mode uses the terminal's normal scrollback",
       false},
      {"fullscreen_exit_output", "Fullscreen exit output",
       s.tui.fullscreen_exit_output,
       "Print the transcript or resume hint when exiting fullscreen mode",
       false},
      {"fullscreen_scrollbar", "Fullscreen scrollbar",
       s.tui.fullscreen_scrollbar, "Scrollbar behavior in fullscreen mode",
       false},
      {"fullscreen_copy_on_select", "Fullscreen copy on select",
       BoolStr(renderer_.viewport().copy_on_select()),
       "Automatically copy selected text in fullscreen mode", false},
      {"fullscreen_wheel_scroll_lines", "Fullscreen wheel scrolling",
       s.tui.fullscreen_wheel_scroll_lines,
       "Lines per mouse-wheel event in fullscreen mode; 'auto' scales velocity",
       false},
  };
}

SettingsOverlayState TuiController::BuildSettingsOverlayState() const {
  const pike::config::Settings& s = EffectiveSettings();
  SettingsOverlayState state;
  state.items = BuildSettingsItems();
  state.available_themes = CollectAvailableThemeNames(base_.resources.themes);
  state.available_models = BuildAvailableModelsList();
  state.current_provider = std::string{CurrentProviderName()};
  state.current_model_id = std::string{CurrentActiveModel()};
  if (const auto info = CurrentModelInfo(); info.has_value()) {
    state.current_provider = info->provider;
    state.current_model_id = info->id;
  }
  state.default_provider = s.tui.default_provider.value_or("");
  state.default_model_id = s.default_model.value_or("");
  state.global_default_thinking = s.default_thinking.value_or("off");
  state.model_thinking_levels = s.tui.model_thinking_levels;
  state.terminal_appearance = CurrentTerminalAppearance();
  return state;
}

void TuiController::OpenSettingsOverlay() {
  overlays_.OpenSettingsOverlay(BuildSettingsOverlayState());
  Render();
}

namespace {

struct SettingCyclePlan {
  pike::config::UserSettingsPatch patch{};
  std::string next_status{};
  bool redraw_transcript{false};
  bool refresh_header{false};
  std::optional<TuiMode> new_tui_mode{};
  std::optional<bool> new_hide_thinking{};
  std::optional<bool> new_hw_cursor{};
  std::optional<bool> new_clear_on_shrink{};
  std::optional<int> new_autocomplete_max{};
};

bool BuildDisplayCyclePlan(std::string_view key,
                           const pike::config::Settings& s, TuiMode cur_mode,
                           bool cur_copy_on_select, bool cur_hide_thinking,
                           const TerminalCapabilities& caps,
                           int cur_autocomplete_max, SettingCyclePlan& out) {
  if (key == "tui_mode") {
    const TuiMode next = cur_mode == TuiMode::kFullscreen
                             ? TuiMode::kRegular
                             : TuiMode::kFullscreen;
    const std::string mode_str =
        next == TuiMode::kFullscreen ? "fullscreen" : "regular";
    out.new_tui_mode = next;
    out.patch.tui_mode = mode_str;
    out.next_status = "tui_mode=" + mode_str;
    return true;
  }
  if (key == "fullscreen_exit_output") {
    const std::string next = s.tui.fullscreen_exit_output == "transcript"
                                 ? "resume_hint"
                                 : "transcript";
    out.patch.fullscreen_exit_output = next;
    out.next_status = "fullscreen_exit_output=" + next;
    return true;
  }
  if (key == "fullscreen_scrollbar") {
    static constexpr std::array<std::string_view, 3> kModes = {"auto", "always",
                                                               "hidden"};
    const std::string next = NextCycleValue(s.tui.fullscreen_scrollbar, kModes);
    out.patch.fullscreen_scrollbar = next;
    out.next_status = "fullscreen_scrollbar=" + next;
    return true;
  }
  if (key == "fullscreen_copy_on_select") {
    const bool next = !cur_copy_on_select;
    out.patch.fullscreen_copy_on_select = next;
    out.next_status = "fullscreen_copy_on_select=" + BoolStr(next);
    return true;
  }
  if (key == "fullscreen_wheel_scroll_lines") {
    static constexpr std::array<std::string_view, 6> kLines = {
        "auto", "1", "2", "3", "5", "10"};
    const std::string next =
        NextCycleValue(s.tui.fullscreen_wheel_scroll_lines, kLines);
    out.patch.fullscreen_wheel_scroll_lines = next;
    out.next_status = "fullscreen_wheel_scroll_lines=" + next;
    return true;
  }
  if (key == "hide_thinking_block") {
    out.new_hide_thinking = !cur_hide_thinking;
    out.patch.hide_thinking_block = out.new_hide_thinking;
    out.redraw_transcript = true;
    out.next_status = "hide_thinking_block=" + BoolStr(*out.new_hide_thinking);
    return true;
  }
  if (key == "markdown_mermaid") {
    static constexpr std::array<std::string_view, 3> kMermaid = {"off", "final",
                                                                 "streaming"};
    const std::string next = NextCycleValue(s.tui.markdown.mermaid, kMermaid);
    out.patch.markdown_mermaid = next;
    out.redraw_transcript = true;
    out.next_status = "markdown_mermaid=" + next;
    return true;
  }
  if (key == "show_images") {
    const bool next = !s.tui.terminal.show_images;
    out.patch.show_images = next;
    out.redraw_transcript = true;
    out.next_status = "show_images=" + BoolStr(next);
    return true;
  }
  if (key == "image_width_cells") {
    static constexpr std::array<std::uint32_t, 3> kWidths = {60u, 80u, 120u};
    const std::uint32_t next =
        NextCycleEnumOrInt(s.tui.terminal.image_width_cells, kWidths);
    out.patch.image_width_cells = next;
    out.redraw_transcript = true;
    out.next_status = "image_width_cells=" + std::to_string(next);
    return true;
  }
  if (key == "auto_resize_images") {
    const bool next = !s.tui.images.auto_resize;
    out.patch.auto_resize_images = next;
    out.next_status = "auto_resize_images=" + BoolStr(next);
    return true;
  }
  if (key == "block_images") {
    const bool next = !s.tui.images.block_images;
    out.patch.block_images = next;
    out.next_status = "block_images=" + BoolStr(next);
    return true;
  }
  if (key == "show_hardware_cursor") {
    out.new_hw_cursor = !caps.hardware_cursor;
    out.patch.show_hardware_cursor = out.new_hw_cursor;
    out.next_status = "show_hardware_cursor=" + BoolStr(*out.new_hw_cursor);
    return true;
  }
  if (key == "editor_padding_x") {
    static constexpr std::array<std::uint32_t, 4> kPads = {0u, 1u, 2u, 3u};
    const std::uint32_t next =
        NextCycleEnumOrInt(s.tui.editor_padding_x, kPads);
    out.patch.editor_padding_x = next;
    out.next_status = "editor_padding_x=" + std::to_string(next);
    return true;
  }
  if (key == "output_pad") {
    const std::uint32_t next = s.tui.output_pad == 0 ? 1u : 0u;
    out.patch.output_pad = next;
    out.redraw_transcript = true;
    out.next_status = "output_pad=" + std::to_string(next);
    return true;
  }
  if (key == "autocomplete_max_visible") {
    static constexpr std::array<std::uint32_t, 6> kMaxItems = {3u,  5u,  7u,
                                                               10u, 15u, 20u};
    const std::uint32_t next = NextCycleEnumOrInt(
        static_cast<std::uint32_t>(cur_autocomplete_max), kMaxItems);
    out.new_autocomplete_max = static_cast<int>(next);
    out.patch.autocomplete_max_visible = next;
    out.next_status = "autocomplete_max_visible=" + std::to_string(next);
    return true;
  }
  if (key == "clear_on_shrink") {
    out.new_clear_on_shrink = !caps.clear_on_shrink;
    out.patch.clear_on_shrink = out.new_clear_on_shrink;
    out.next_status = "clear_on_shrink=" + BoolStr(*out.new_clear_on_shrink);
    return true;
  }
  if (key == "show_terminal_progress") {
    const bool next = !s.tui.terminal.show_terminal_progress;
    out.patch.show_terminal_progress = next;
    out.next_status = "show_terminal_progress=" + BoolStr(next);
    return true;
  }
  return false;
}

bool BuildBehaviorCyclePlan(std::string_view key,
                            const pike::config::Settings& s,
                            const pike::session::ReadModelBase& base,
                            SettingCyclePlan& out) {
  if (key == "http_idle_timeout_ms") {
    static constexpr std::array<std::uint64_t, 5> kTimeouts = {
        30000ULL, 60000ULL, 120000ULL, 300000ULL, 0ULL};
    const std::uint64_t next = NextCycleEnumOrInt(
        s.http_idle_timeout_ms.value_or(300000ULL), kTimeouts);
    out.patch.http_idle_timeout_ms = next;
    out.next_status =
        "http_idle_timeout_ms=" + FormatHttpIdleTimeoutLabel(next);
    return true;
  }
  if (key == "show_cache_miss_notices") {
    const bool next = !s.tui.show_cache_miss_notices;
    out.patch.show_cache_miss_notices = next;
    out.next_status = "show_cache_miss_notices=" + BoolStr(next);
    return true;
  }
  if (key == "quiet_startup") {
    static constexpr std::array<std::string_view, 3> kQuiet = {"false", "true",
                                                               "header"};
    const std::string next = NextCycleValue(s.tui.quiet_startup, kQuiet);
    out.patch.quiet_startup = next;
    out.refresh_header = true;
    out.next_status = "quiet_startup=" + next;
    return true;
  }
  if (key == "default_project_trust") {
    static constexpr std::array<pike::config::DefaultProjectTrust, 3> kTrust = {
        pike::config::DefaultProjectTrust::kAsk,
        pike::config::DefaultProjectTrust::kAlways,
        pike::config::DefaultProjectTrust::kNever};
    const auto next = NextCycleEnumOrInt(s.default_project_trust, kTrust);
    out.patch.default_project_trust = next;
    out.next_status = "default_project_trust=" + DefaultProjectTrustLabel(next);
    return true;
  }
  if (key == "double_escape_action") {
    static constexpr std::array<std::string_view, 3> kActions = {"tree", "fork",
                                                                 "none"};
    const std::string next =
        NextCycleValue(s.tui.double_escape_action, kActions);
    out.patch.double_escape_action = next;
    out.next_status = "double_escape_action=" + next;
    return true;
  }
  if (key == "tree_filter_mode") {
    static constexpr std::array<std::string_view, 5> kFilters = {
        "default", "no_tools", "user_only", "labeled_only", "all"};
    const std::string next = NextCycleValue(s.tui.tree_filter_mode, kFilters);
    out.patch.tree_filter_mode = next;
    out.next_status = "tree_filter_mode=" + next;
    return true;
  }
  if (key == "enable_skill_commands") {
    const bool next = !s.tui.enable_skill_commands;
    out.patch.enable_skill_commands = next;
    out.next_status = "enable_skill_commands=" + BoolStr(next);
    return true;
  }
  if (key == "steering_mode") {
    const auto next = base.steering_mode == "all"
                          ? pike::config::QueueDeliveryMode::kOneAtATime
                          : pike::config::QueueDeliveryMode::kAll;
    out.patch.steering_mode = next;
    out.next_status = std::string{"steering_mode="} +
                      std::string{pike::config::QueueDeliveryModeName(next)};
    return true;
  }
  if (key == "follow_up_mode") {
    const auto next = base.follow_up_mode == "all"
                          ? pike::config::QueueDeliveryMode::kOneAtATime
                          : pike::config::QueueDeliveryMode::kAll;
    out.patch.follow_up_mode = next;
    out.next_status = std::string{"follow_up_mode="} +
                      std::string{pike::config::QueueDeliveryModeName(next)};
    return true;
  }
  if (key == "auto_compaction") {
    const bool next = !base.auto_compaction_enabled;
    out.patch.auto_compaction_enabled = next;
    out.next_status = "auto_compaction=" + BoolStr(next);
    return true;
  }
  if (key == "auto_retry") {
    const bool next = !base.auto_retry_enabled;
    out.patch.auto_retry_enabled = next;
    out.next_status = "auto_retry=" + BoolStr(next);
    return true;
  }
  return false;
}

void ApplyPatchToLocalSettings(const pike::config::UserSettingsPatch& patch,
                               pike::config::Settings& local,
                               DifferentialRenderer& renderer,
                               pike::frontend::SessionChannel& channel) {
  if (patch.tui_mode.has_value()) local.tui.mode = *patch.tui_mode;
  if (patch.fullscreen_exit_output.has_value()) {
    local.tui.fullscreen_exit_output = *patch.fullscreen_exit_output;
    renderer.SetExitOutput(ParseExitOutput(*patch.fullscreen_exit_output));
  }
  if (patch.fullscreen_scrollbar.has_value()) {
    local.tui.fullscreen_scrollbar = *patch.fullscreen_scrollbar;
    renderer.viewport().SetScrollbarMode(
        ParseScrollbarMode(*patch.fullscreen_scrollbar));
  }
  if (patch.fullscreen_copy_on_select.has_value()) {
    local.tui.fullscreen_copy_on_select = *patch.fullscreen_copy_on_select;
    renderer.viewport().SetCopyOnSelect(*patch.fullscreen_copy_on_select);
  }
  if (patch.fullscreen_wheel_scroll_lines.has_value()) {
    local.tui.fullscreen_wheel_scroll_lines =
        *patch.fullscreen_wheel_scroll_lines;
    renderer.viewport().SetWheelScrollLines(
        ParseWheelScrollLines(*patch.fullscreen_wheel_scroll_lines));
  }
  if (patch.markdown_mermaid.has_value())
    local.tui.markdown.mermaid = *patch.markdown_mermaid;
  if (patch.show_images.has_value())
    local.tui.terminal.show_images = *patch.show_images;
  if (patch.image_width_cells.has_value())
    local.tui.terminal.image_width_cells = *patch.image_width_cells;
  if (patch.auto_resize_images.has_value())
    local.tui.images.auto_resize = *patch.auto_resize_images;
  if (patch.block_images.has_value())
    local.tui.images.block_images = *patch.block_images;
  if (patch.editor_padding_x.has_value())
    local.tui.editor_padding_x = *patch.editor_padding_x;
  if (patch.output_pad.has_value()) local.tui.output_pad = *patch.output_pad;
  if (patch.show_terminal_progress.has_value())
    local.tui.terminal.show_terminal_progress = *patch.show_terminal_progress;
  if (patch.http_idle_timeout_ms.has_value())
    local.http_idle_timeout_ms = patch.http_idle_timeout_ms;
  if (patch.show_cache_miss_notices.has_value())
    local.tui.show_cache_miss_notices = *patch.show_cache_miss_notices;
  if (patch.quiet_startup.has_value())
    local.tui.quiet_startup = *patch.quiet_startup;
  if (patch.default_project_trust.has_value())
    local.default_project_trust = *patch.default_project_trust;
  if (patch.double_escape_action.has_value())
    local.tui.double_escape_action = *patch.double_escape_action;
  if (patch.tree_filter_mode.has_value())
    local.tui.tree_filter_mode = *patch.tree_filter_mode;
  if (patch.enable_skill_commands.has_value())
    local.tui.enable_skill_commands = *patch.enable_skill_commands;
  if (patch.default_thinking.has_value())
    local.default_thinking = *patch.default_thinking;
  if (patch.steering_mode.has_value() || patch.follow_up_mode.has_value()) {
    (void)channel.Submit(pike::session::SessionCommand{
        pike::session::SetQueueMode{.steering_mode = patch.steering_mode,
                                    .follow_up_mode = patch.follow_up_mode}});
  }
  if (patch.auto_compaction_enabled.has_value()) {
    (void)channel.Submit(
        pike::session::SessionCommand{pike::session::SetAutoCompaction{
            .enabled = *patch.auto_compaction_enabled}});
  }
  if (patch.auto_retry_enabled.has_value()) {
    (void)channel.Submit(pike::session::SessionCommand{
        pike::session::SetAutoRetry{.enabled = *patch.auto_retry_enabled}});
  }
}

}  // namespace

void TuiController::CycleSettingItem(const std::string& key) {
  SettingCyclePlan plan;
  const pike::config::Settings& s = EffectiveSettings();
  bool matched = false;
  if (key == "default_thinking") {
    CycleThinkingLevel();
    plan.patch.default_thinking = base_.thinking_level;
    plan.next_status = status_message_;
    matched = true;
  } else {
    matched = BuildDisplayCyclePlan(key, s, renderer_.mode(),
                                    renderer_.viewport().copy_on_select(),
                                    hide_thinking_, caps_,
                                    overlays_.AutocompleteMaxVisible(), plan) ||
              BuildBehaviorCyclePlan(key, s, base_, plan);
  }
  if (!matched) {
    return;
  }

  if (!base_.resources.config_dir.empty()) {
    auto updated = channel_.Submit(pike::session::SessionCommand{
        pike::session::UpdateUserSettings{.patch = plan.patch}});
    if (!updated.has_value()) {
      SetPersistentStatus(ResultMessage(updated.error()));
      Render();
      return;
    }
  } else {
    ApplyPatchToLocalSettings(plan.patch, local_settings_, renderer_, channel_);
    if (plan.patch.show_terminal_progress.has_value()) {
      SyncTerminalProgress();
    }
  }

  if (plan.new_tui_mode.has_value()) renderer_.SetMode(*plan.new_tui_mode);
  if (plan.new_hide_thinking.has_value())
    hide_thinking_ = *plan.new_hide_thinking;
  if (plan.new_hw_cursor.has_value() || plan.new_clear_on_shrink.has_value()) {
    if (plan.new_hw_cursor.has_value())
      caps_.hardware_cursor = *plan.new_hw_cursor;
    if (plan.new_clear_on_shrink.has_value())
      caps_.clear_on_shrink = *plan.new_clear_on_shrink;
    renderer_.SetCapabilities(caps_);
  }
  if (plan.new_autocomplete_max.has_value()) {
    overlays_.SetAutocompleteMaxVisible(*plan.new_autocomplete_max);
  }
  if (plan.patch.show_terminal_progress.has_value()) UpdateProgramStatus();
  if (plan.refresh_header) RefreshStartupHeader();
  if (plan.redraw_transcript) {
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
  }
  SetTransientStatus(plan.next_status);
  const pike::config::Settings& eff = EffectiveSettings();
  overlays_.RefreshSettingsOverlay(BuildSettingsItems(),
                                   eff.tui.model_thinking_levels,
                                   eff.default_thinking.value_or("off"));
  Render();
}

void TuiController::OpenSessionSelector(bool all_dirs, bool preserve_view) {
  std::vector<pike::session::SessionSummary> list;
  auto sessions = all_dirs ? pike::session::ListAllPersistedSessions(
                                 std::string{channel_.SessionDir()})
                           : pike::session::ListPersistedSessions(
                                 std::string{channel_.SessionDir()},
                                 std::string{channel_.WorkspaceRoot()});
  if (!sessions.has_value()) {
    SetPersistentStatus(ResultMessage(sessions.error()));
  } else {
    list = std::move(*sessions);
  }
  if (preserve_view && overlays_.Kind() == OverlayKind::kSession) {
    overlays_.RefreshSessionOverlay(std::move(list), all_dirs);
  } else {
    overlays_.OpenSessionOverlay(std::move(list), all_dirs,
                                 base_.session_locator, base_.session_id);
  }
  Render();
}

void TuiController::OpenTreeSelector(std::string_view initial_selected_id) {
  std::vector<TreeNode> nodes = BuildTreeNodes(base_);
  const TreeFilterMode initial_mode =
      ParseTreeFilterMode(EffectiveSettings().tui.tree_filter_mode);
  overlays_.OpenTreeOverlay(std::move(nodes), base_.active_cursor, initial_mode,
                            initial_selected_id);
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
    SetTransientStatus("no user messages to fork");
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
                   .value = "deny_session"},
      SelectorItem{.label = "Clear saved decision", .value = "clear"},
  };
  overlays_.OpenSelector(OverlayKind::kTrust, std::move(items));
  Render();
}

void TuiController::OpenMcpOverlay() {
  overlays_.OpenMcpOverlay(base_.mcp_servers);
  Render();
}

void TuiController::OpenHotkeysOverlay() {
  overlays_.OpenHotkeys(keybindings_.FormatHotkeysLines());
  Render();
}

}  // namespace pike::tui::detail
