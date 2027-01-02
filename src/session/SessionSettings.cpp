#include "pike/session/SessionSettings.hpp"

#include <algorithm>
#include <utility>

namespace pike::session {

namespace {

template <typename T>
void SetIf(std::optional<T>& current, const std::optional<T>& next) {
  if (next) {
    current = next;
  }
}

// A saved value reaches the session through `config.json`, so an override of
// the same setting has served its purpose. Keep one only when the file does not
// produce the value just asked for, i.e. the project overrides it.
template <typename T>
void Settle(std::optional<T>& override_value, const std::optional<T>& asked,
            const std::optional<T>& configured) {
  if (asked) {
    override_value = configured == asked ? std::nullopt : asked;
  }
}

std::size_t TokenCount(auto tokens) {
  return tokens > 0 ? static_cast<std::size_t>(tokens) : 0;
}

}  // namespace

SessionSettings::SessionSettings(const pike::ai::ModelRuntime& models,
                                 LaunchSettings launch)
    : models_(models), launch_(std::move(launch)) {
  effective_.provider = launch_.provider;
  effective_.model = launch_.model;
  context_window_tokens_ = launch_.compaction.context_window_tokens;
  max_output_tokens_ = launch_.compaction.max_output_tokens;
  MoveToModel(launch_.model, launch_.provider);
  launch_.provider = effective_.provider;
  launch_.model = effective_.model;
  DropOverrides();
  Restore({}, /*launching=*/true);
  Resolve();
}

SettingsDelta SessionSettings::Apply(const SettingsChange& change) {
  const EffectiveSettings before = effective_;
  std::visit([this](const auto& c) { On(c); }, change);
  Resolve();
  const EffectiveSettings& now = effective_;
  return {
      .provider = now.provider != before.provider,
      .model = now.model != before.model,
      .thinking = now.thinking != before.thinking,
      .cache_retention = now.cache_retention != before.cache_retention,
      .prompt_cache_scope = now.prompt_cache_scope != before.prompt_cache_scope,
      .steering_mode = now.steering_mode != before.steering_mode,
      .follow_up_mode = now.follow_up_mode != before.follow_up_mode,
      .auto_compaction = now.compaction.enabled != before.compaction.enabled,
      .auto_retry = now.auto_retry != before.auto_retry,
  };
}

ThinkingLevelChangeRecord SessionSettings::ThinkingRecord() const {
  ThinkingLevelChangeRecord record{
      .thinking_level =
          std::string{pike::ai::ThinkingLevelName(effective_.thinking)}};
  if (const auto chosen = chosen_thinking_.value_or(DefaultThinking());
      chosen != effective_.thinking) {
    record.requested_level = std::string{pike::ai::ThinkingLevelName(chosen)};
  }
  return record;
}

void SessionSettings::MarkThinkingRecorded() {
  // A recorded level is the choice, here and on resume.
  chosen_thinking_ = chosen_thinking_.value_or(DefaultThinking());
  thinking_unrecorded_ = false;
}

// ---- Changes ----------------------------------------------------------------

void SessionSettings::On(const SetThinkingLevel& change) {
  chosen_thinking_ = target_thinking_ = change.level;
  thinking_unrecorded_ = true;
}

void SessionSettings::On(const SetCachePolicy& change) {
  SetIf(overrides_.cache_retention, change.cache_retention);
  if (change.prompt_cache_scope || change.clear_prompt_cache_scope) {
    overrides_.prompt_cache_scope = change.prompt_cache_scope;
  }
}

void SessionSettings::On(const SetAutoCompaction& change) {
  overrides_.auto_compaction = change.enabled;
}

void SessionSettings::On(const SetAutoRetry& change) {
  overrides_.auto_retry = change.enabled;
}

void SessionSettings::On(const SetQueueMode& change) {
  SetIf(overrides_.steering_mode, change.steering_mode);
  SetIf(overrides_.follow_up_mode, change.follow_up_mode);
}

void SessionSettings::On(const ModelSwitched& change) {
  // Hosts re-select the current model on every attach; that is not a switch,
  // so it must not undo a level picked since.
  const bool same_model = IsActiveModel(change.model);
  MoveToModel(change.model, effective_.provider);
  if (change.thinking) {
    On(SetThinkingLevel{.level = *change.thinking});
  } else if (!same_model || change.scoped_thinking) {
    ResolveThinkingForModel(change.scoped_thinking);
  }
}

void SessionSettings::On(const ModelCleared& /*change*/) {
  effective_.model.clear();
  effective_.provider.clear();
  ClearWindow();
  // Without a model there is nothing to clamp to; keep the level as it stands.
  target_thinking_ = effective_.thinking;
}

void SessionSettings::On(const CatalogRefreshed& /*change*/) {
  if (effective_.model.empty()) {
    return;
  }
  ClearWindow();
  if (const auto info =
          models_.get().Catalog().ResolveModel(effective_.model)) {
    AdoptMetadata(*info);
  }
}

void SessionSettings::On(const ConfigLoaded& change) {
  config_ = change.merged;
  if (!chosen_thinking_ && !change.branch_has_thinking) {
    ResolveThinkingForModel();
  }
}

void SessionSettings::On(const UserSettingsSaved& change) {
  SetIf(config_, change.merged);
  const auto configured = [&](auto value) {
    return change.merged ? std::optional{value(*change.merged)} : std::nullopt;
  };
  const auto& patch = change.patch;
  Settle(overrides_.auto_compaction, patch.auto_compaction_enabled,
         configured([](const auto& s) { return s.compaction.enabled; }));
  Settle(overrides_.auto_retry, patch.auto_retry_enabled,
         configured([](const auto& s) { return s.retry.enabled; }));
  Settle(overrides_.steering_mode, patch.steering_mode,
         configured([](const auto& s) { return s.steering_mode; }));
  Settle(overrides_.follow_up_mode, patch.follow_up_mode,
         configured([](const auto& s) { return s.follow_up_mode; }));
}

void SessionSettings::On(const HistoryOpened& change) {
  DropOverrides();
  Restore(change.recorded, change.launching);
}

void SessionSettings::On(const BranchEntered& change) {
  Restore(change.recorded, /*launching=*/false);
}

// ---- Sources ----------------------------------------------------------------

void SessionSettings::DropOverrides() {
  overrides_ = {.cache_retention = launch_.cache_retention,
                .prompt_cache_scope = launch_.prompt_cache_scope};
}

void SessionSettings::Restore(const BranchSettings& recorded, bool launching) {
  const bool keep_launch_model =
      launching && launch_.explicit_model && !launch_.model.empty();
  const auto pick = [&](const std::string& from_branch,
                        const std::string& from_launch) {
    return keep_launch_model || from_branch.empty() ? from_launch : from_branch;
  };
  MoveToModel(pick(recorded.model, launch_.model),
              pick(recorded.provider, launch_.provider));

  chosen_thinking_ =
      pike::ai::ParseThinkingLevel(recorded.chosen_thinking_level);
  thinking_unrecorded_ = false;
  const auto level = pike::ai::ParseThinkingLevel(recorded.thinking_level);
  const bool launch_outranks = launching && launch_.explicit_thinking;
  if (launch_.thinking && (!level || launch_outranks)) {
    chosen_thinking_ = target_thinking_ = *launch_.thinking;
    thinking_unrecorded_ = true;
  } else if (level) {
    target_thinking_ = *level;
  } else {
    ResolveThinkingForModel();
  }
  if (!launch_outranks && keep_launch_model && !recorded.model.empty() &&
      !IsActiveModel(recorded.model)) {
    ResolveThinkingForModel();
    thinking_unrecorded_ = true;
  }
}

void SessionSettings::MoveToModel(std::string model, std::string provider) {
  const bool changed = effective_.model != model;
  effective_.model = std::move(model);
  effective_.provider = std::move(provider);
  if (const auto info =
          models_.get().Catalog().ResolveModel(effective_.model)) {
    AdoptMetadata(*info);
  } else if (changed) {
    // An unknown model has an unknown window, never the previous model's.
    ClearWindow();
  }
}

void SessionSettings::AdoptMetadata(const pike::ai::ModelInfo& info) {
  if (effective_.model.empty()) {
    effective_.model = info.id;
  }
  if (!info.provider.empty()) {
    effective_.provider = info.provider;
  }
  context_window_tokens_ = TokenCount(info.context_window);
  max_output_tokens_ = TokenCount(info.max_output_tokens);
}

void SessionSettings::ClearWindow() noexcept {
  context_window_tokens_ = 0;
  max_output_tokens_ = 0;
}

void SessionSettings::ResolveThinkingForModel(
    std::optional<pike::ai::ThinkingLevel> scoped) {
  if (!scoped) {
    scoped = ModelThinking();
  }
  target_thinking_ =
      scoped ? *scoped : chosen_thinking_.value_or(DefaultThinking());
}

// ---- Resolution -------------------------------------------------------------

pike::ai::ThinkingLevel SessionSettings::DefaultThinking() const {
  if (!config_ || !config_->default_thinking) {
    return pike::ai::ThinkingLevel::kOff;
  }
  return pike::ai::ParseThinkingLevel(*config_->default_thinking)
      .value_or(pike::ai::ThinkingLevel::kOff);
}

// The active model's entry in `tui.model_thinking_levels`.
std::optional<pike::ai::ThinkingLevel> SessionSettings::ModelThinking() const {
  if (!config_ || config_->tui.model_thinking_levels.empty()) {
    return std::nullopt;
  }
  const auto& levels = config_->tui.model_thinking_levels;
  const auto info = models_.get().Catalog().ResolveModel(effective_.model);
  const auto it =
      levels.find(info ? info->provider + "/" + info->id
                       : effective_.provider + "/" + effective_.model);
  return it != levels.end() ? pike::ai::ParseThinkingLevel(it->second)
                            : std::nullopt;
}

pike::ai::CacheRetention SessionSettings::ResolveCacheRetention() const {
  if (overrides_.cache_retention) {
    return *overrides_.cache_retention;
  }
  if (config_ && config_->cache_retention) {
    if (const auto parsed =
            pike::ai::ParseCacheRetention(*config_->cache_retention)) {
      return *parsed;
    }
  }
  return pike::ai::CacheRetention::kShort;
}

pike::ai::PromptCacheScope SessionSettings::ResolvePromptCacheScope() const {
  if (overrides_.prompt_cache_scope) {
    return *overrides_.prompt_cache_scope;
  }
  const auto catalog = models_.get().Catalog();
  if (!config_) {
    return catalog.PromptCacheScopeFor(effective_.model, effective_.provider);
  }
  // The catalog keeps the scopes `config.json` had at startup, so the current
  // file answers first and the catalog only supplies the provider's default.
  const auto info = catalog.ResolveModel(effective_.model);
  const auto it = config_->providers.find(
      info && !info->provider.empty() ? info->provider : effective_.provider);
  for (const auto& configured :
       {it != config_->providers.end() ? it->second.prompt_cache_scope
                                       : std::optional<std::string>{},
        config_->prompt_cache_scope}) {
    if (!configured) {
      continue;
    }
    if (const auto parsed = pike::ai::ParsePromptCacheScope(*configured)) {
      return *parsed;
    }
  }
  return catalog.DefaultPromptCacheScopeFor(effective_.model,
                                            effective_.provider);
}

bool SessionSettings::IsActiveModel(const std::string& model) const {
  if (model == effective_.model) {
    return true;
  }
  const auto left = models_.get().Catalog().ResolveModel(effective_.model);
  const auto right = models_.get().Catalog().ResolveModel(model);
  return left && right && left->id == right->id &&
         left->provider == right->provider;
}

void SessionSettings::Resolve() {
  const auto info = models_.get().Catalog().ResolveModel(effective_.model);
  effective_.thinking =
      info ? info->ClampThinking(target_thinking_) : target_thinking_;
  effective_.cache_retention = ResolveCacheRetention();
  effective_.prompt_cache_scope = ResolvePromptCacheScope();

  CompactionConfig compaction = launch_.compaction;
  compaction.context_window_tokens = context_window_tokens_;
  compaction.max_output_tokens = max_output_tokens_;
  effective_.steering_mode = launch_.steering_mode;
  effective_.follow_up_mode = launch_.follow_up_mode;
  effective_.auto_retry = launch_.auto_retry;
  effective_.recovery = launch_.recovery;
  if (config_) {
    compaction.enabled = config_->compaction.enabled;
    compaction.reserve_tokens = config_->compaction.reserve_tokens;
    compaction.keep_recent_tokens = config_->compaction.keep_recent_tokens;
    compaction.model_overrides = config_->compaction.model_overrides;
    effective_.steering_mode = config_->steering_mode;
    effective_.follow_up_mode = config_->follow_up_mode;
    effective_.auto_retry = config_->retry.enabled;
    effective_.recovery.max_retries =
        launch_.retry_budget.value_or(config_->retry.max_retries);
    effective_.recovery.base_retry_delay =
        std::chrono::milliseconds{config_->retry.base_delay_ms};
    effective_.recovery.max_retry_delay =
        std::chrono::milliseconds{config_->retry.max_agent_delay_ms};
  }
  compaction.enabled = overrides_.auto_compaction.value_or(compaction.enabled);
  effective_.steering_mode =
      overrides_.steering_mode.value_or(effective_.steering_mode);
  effective_.follow_up_mode =
      overrides_.follow_up_mode.value_or(effective_.follow_up_mode);
  effective_.auto_retry = overrides_.auto_retry.value_or(effective_.auto_retry);
  effective_.compaction = compaction.ResolvedForModel(
      info && !info->provider.empty() ? info->provider : effective_.provider,
      info && !info->id.empty() ? info->id : effective_.model);
}

}  // namespace pike::session
