#include "SessionInternal.hpp"
#include "UserBashResult.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/BashDetailsWire.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {

namespace coord_detail {

std::vector<std::string> ProjectLineage(const Lineage& lineage) {
  return {lineage.begin(), lineage.end()};
}

std::vector<ReadLabel> ProjectLabels(const ConversationHistory& history) {
  std::vector<ReadLabel> labels;
  labels.reserve(history.ResolvedLabels().size());
  for (const auto& [target_id, pair] : history.ResolvedLabels()) {
    labels.push_back({.target_id = target_id,
                      .label = pair.first,
                      .timestamp = pair.second});
  }
  std::sort(labels.begin(), labels.end(),
            [](const ReadLabel& a, const ReadLabel& b) {
              return a.target_id < b.target_id;
            });
  return labels;
}

std::vector<ReadRecord> ProjectRecords(const ConversationHistory& history) {
  std::vector<ReadRecord> records;
  records.reserve(history.entries().size());
  for (const HistoryEntry& e : history.entries()) {
    records.push_back({.id = e.id,
                       .parent_id = e.parent_id,
                       .record = e.record,
                       .timestamp = e.timestamp,
                       .turn_id = e.turn_id});
  }
  return records;
}

std::string QueueModeName(pike::config::QueueDeliveryMode mode) {
  return std::string{pike::config::QueueDeliveryModeName(mode)};
}

std::string JoinNonEmpty(const std::vector<std::string>& parts) {
  std::string out;
  for (const std::string& p : parts) {
    if (p.empty()) {
      continue;
    }
    if (!out.empty()) {
      out += "\n\n";
    }
    out += p;
  }
  return out;
}

LaunchSettings LaunchSettingsFrom(const SessionCoordinator::Config& config) {
  return {.provider = config.provider,
          .model = config.model,
          .thinking = config.thinking,
          .explicit_model = config.explicit_model,
          .explicit_thinking = config.explicit_thinking,
          .cache_retention = config.cache_retention,
          .prompt_cache_scope = config.prompt_cache_scope,
          .steering_mode = config.steering_mode,
          .follow_up_mode = config.follow_up_mode,
          .compaction = config.compaction,
          .auto_retry = config.auto_retry_enabled,
          .recovery = config.recovery,
          .retry_budget = config.env_recovery_max_retries};
}

std::string_view StripDataUrlPrefix(std::string_view input) noexcept {
  if (!input.starts_with("data:")) {
    return input;
  }
  if (const std::size_t comma = input.find(',');
      comma != std::string_view::npos) {
    return input.substr(comma + 1U);
  }
  return input;
}

std::string BasenameOfPath(std::string_view path) {
  const std::filesystem::path p{path};
  std::string name = p.filename().string();
  return name.empty() ? std::string{path} : name;
}

pike::tools::ExecutionPolicy ResolveExecutionPolicyReadRoots(
    pike::tools::ExecutionPolicy policy, std::string_view cwd) {
  if (cwd.empty() || policy.extra_read_roots.empty()) {
    return policy;
  }
  for (std::string& root : policy.extra_read_roots) {
    if (root.empty()) continue;
    if (auto res = pike::ResolvePathToCwd(root, cwd); res.has_value()) {
      root = std::move(*res);
    }
  }
  return policy;
}

void ApplyHooksToResourceOptions(const SessionCoordinator::Config& config,
                                 pike::config::ResourceLoaderOptions& opts) {
  if (config.no_hooks) {
    opts.no_hooks = true;
  }
  if (!config.hooks_config_path.empty()) {
    opts.hooks_config_path = config.hooks_config_path;
  }
}

pike::Result<pike::config::LoadedHooksConfig> LoadCoordinatorInitialHooks(
    std::string_view cwd, const SessionCoordinator::Config& config,
    std::span<const std::string> registered) {
  const std::string resolved_cwd =
      cwd.empty() ? pike::config::ResolvePath(".") : std::string{cwd};
  std::string cfg_dir;
  if (auto c = pike::config::ResolveConfigDir({}); c.has_value()) {
    cfg_dir = std::move(*c);
  }
  const auto user_only =
      pike::config::LoadSettings(resolved_cwd, cfg_dir, false);
  const auto trust = pike::config::ResolveProjectTrust({
      .cwd = resolved_cwd,
      .config_dir = cfg_dir,
      .default_project_trust = user_only.user.default_project_trust,
      .has_ui = false,
  });
  return pike::config::LoadHooksConfig({
      .cwd = resolved_cwd,
      .config_dir = cfg_dir,
      .project_trusted = trust.trusted,
      .no_hooks = config.no_hooks,
      .explicit_path = config.hooks_config_path,
      .registered_tool_names = registered,
  });
}

ReadResources ProjectResources(
    const pike::config::ResourceSnapshot& snap, std::uint64_t reload_generation,
    const std::vector<std::string>& disabled_skills = {}) {
  return {
      .config_dir = snap.config_dir,
      .project_trusted = snap.trust.trusted,
      .project_trust_state = snap.trust.state,
      .has_trust_requiring_resources = snap.trust.has_trust_requiring_resources,
      .detected_local_resources = snap.trust.detected_local_resources,
      .reload_generation = reload_generation,
      .context_files = snap.context_files,
      .skills = snap.skills,
      .disabled_skills = disabled_skills,
      .prompt_templates = snap.prompt_templates,
      .slash_commands = snap.slash_commands,
      .themes = snap.themes,
      .keybindings = snap.keybindings,
      .settings = snap.settings.merged,
      .diagnostics = snap.diagnostics,
  };
}

void SyncUnknownContextWindowDiagnostic(ReadResources& resources,
                                        const EffectiveSettings& settings) {
  std::erase_if(resources.diagnostics,
                [](const pike::config::ResourceDiagnostic& d) {
                  return d.scope == "compaction";
                });
  if (!settings.compaction.enabled || settings.model.empty() ||
      settings.compaction.context_window_tokens > 0) {
    return;
  }
  std::string provider_label = settings.provider;
  if (provider_label.empty()) {
    const std::size_t slash = settings.model.find('/');
    provider_label = (slash != std::string::npos && slash > 0)
                         ? settings.model.substr(0, slash)
                         : "<name>";
  }
  resources.diagnostics.push_back({
      .severity = pike::config::DiagnosticSeverity::kWarning,
      .scope = "compaction",
      .path = !resources.config_dir.empty()
                  ? (resources.config_dir + "/config.json")
                  : "config.json",
      .message =
          "Proactive compaction disabled for model '" + settings.model +
          "': context_window is unknown (reactive overflow compaction remains "
          "active). Declare providers." +
          provider_label +
          ".models[].context_window in config.json to enable proactive "
          "compaction.",
  });
}

std::optional<std::string> LatestActiveLineageTurnId(
    const ReadModelBase& base) {
  const auto lineage = ActiveLineageRecords(base);
  for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
    const auto& tid = (*it)->turn_id;
    if (tid && !tid->empty()) {
      return tid;
    }
  }
  return std::nullopt;
}

TurnTelemetryOptions ResolveTelemetryOptions(
    const EffectiveSettings& settings, const pike::ai::ModelRuntime& models,
    std::optional<pike::ai::CacheRetention> retention_override) {
  const auto info = models.Catalog().ResolveModel(settings.model);
  const std::string& provider =
      info && !info->provider.empty() ? info->provider : settings.provider;
  std::optional<pike::ai::ProviderProtocol> protocol;
  if (!provider.empty()) {
    if (const auto st = models.Catalog().FindProvider(provider)) {
      protocol = st->protocol;
    }
  }
  return TurnTelemetryOptions{
      .active_model = info,
      .protocol = protocol,
      .cache_retention = retention_override.value_or(settings.cache_retention),
      .reserve_tokens = settings.compaction.reserve_tokens,
      .auto_compaction_enabled = settings.compaction.enabled,
  };
}

ReadModelBase BuildInitialReadModel(
    const ConversationHistory& history, pike::ai::ModelRuntime& models,
    pike::tools::ToolPipeline& pipeline, SessionCoordinator::Config& config,
    const JsonlSessionStore* store,
    std::unique_ptr<pike::config::ResourceLoader>& resource_loader,
    std::optional<pike::config::ResourceSnapshot>& current_resources,
    SessionSettings& settings, PromptPrefix& prefix,
    pike::config::LoadedHooksConfig& initial_hooks) {
  prefix.SyncBranch(history.ActiveRecordRefs(), pipeline, false);
  if (config.resources) {
    pike::config::ResourceLoaderOptions opts = *config.resources;
    if (!history.cwd().empty() && opts.cwd != history.cwd()) {
      opts.cwd = std::string{history.cwd()};
    }
    ApplyHooksToResourceOptions(config, opts);
    *config.resources = opts;
    resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
    current_resources = std::move(config.initial_resources);
    if (current_resources)
      (void)settings.Apply(
          ConfigLoaded{.merged = current_resources->settings.merged});
  }

  (void)settings.Apply(
      HistoryOpened{.recorded = history.RecordedSettings(), .launching = true});
  const EffectiveSettings& now = settings.Effective();

  ReadModelBase base;
  base.session_id = std::string{history.session_id()};
  base.session_timestamp = history.header().timestamp;
  base.session_locator = std::string{history.session_locator()};
  base.session_dir =
      store != nullptr ? std::string{store->session_dir()} : std::string{};
  base.cwd = std::string{history.cwd()};
  base.parent_session = std::string{history.parent_session()};
  base.session_name = history.SessionName();
  base.provider = now.provider;
  base.model = now.model;
  base.thinking_level = std::string{pike::ai::ThinkingLevelName(now.thinking)};
  base.cache_retention =
      std::string{pike::ai::CacheRetentionName(now.cache_retention)};
  base.prompt_cache_scope =
      std::string{pike::ai::PromptCacheScopeName(now.prompt_cache_scope)};
  base.steering_mode = QueueModeName(now.steering_mode);
  base.follow_up_mode = QueueModeName(now.follow_up_mode);
  base.auto_compaction_enabled = now.compaction.enabled;
  base.auto_retry_enabled = now.auto_retry;
  base.persisted = store != nullptr && store->is_persisted();
  base.active_cursor = std::string{history.active_cursor()};
  base.lineage = ProjectLineage(history.LineageIds());
  base.records = ProjectRecords(history);
  base.unsupported_record_count = history.unsupported_record_count();
  base.has_deferred_prefix = history.has_deferred_prefix();
  base.deferred_turn_ids = history.deferred_turn_ids();
  base.has_committed_genesis = prefix.HasGenesis();
  base.labels = ProjectLabels(history);
  const std::vector<std::string> initial_disabled_skills =
      config.resources
          ? pike::config::NormalizeSkillNames(config.resources->disabled_skills)
          : std::vector<std::string>{};
  if (current_resources) {
    base.resources =
        ProjectResources(*current_resources, 0, initial_disabled_skills);
  } else {
    base.resources.disabled_skills = initial_disabled_skills;
    base.resources.slash_commands =
        pike::config::BuildSlashCommandRegistry({}, {}).commands;
    base.resources.diagnostics = std::move(initial_hooks.diagnostics);
  }
  SyncUnknownContextWindowDiagnostic(base.resources, now);
  base.execution_policy = config.execution_policy;
  const TurnTelemetryOptions tel_opts =
      ResolveTelemetryOptions(now, models, std::nullopt);
  base.context_occupancy = ComputeContextOccupancy(base, tel_opts);
  if (const auto latest_tid = LatestActiveLineageTurnId(base)) {
    base.turn_telemetry = ComputeTurnTelemetry(base, *latest_tid, tel_opts);
  }
  base.recovery.compaction_count = history.CompactionCount();
  return base;
}

struct ReloadCandidate {
  bool trusted{false};
  pike::Result<pike::config::ResourceSnapshot> snapshot;
};

pike::Task<pike::Result<ReloadCandidate>> RunOffloadedResourceReload(
    pike::OffloadPool& pool, pike::config::ResourceLoaderOptions opts,
    std::optional<bool> session_trust_override, pike::CancelToken token) {
  opts.has_ui = false;
  opts.trust_prompt = {};
  co_return co_await pool.Run(
      [opts = std::move(opts), session_trust_override]() mutable {
        pike::config::ResourceLoader loader{std::move(opts)};
        loader.SetSessionTrustOverride(session_trust_override);
        ReloadCandidate candidate;
        candidate.snapshot = loader.Reload(&candidate.trusted);
        return pike::Result<ReloadCandidate>{std::move(candidate)};
      },
      std::move(token));
}

Result<ConversationHistory> FinishOpenedHistory(ConversationHistory history,
                                                const SessionOpenSpec& spec) {
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

std::vector<StoredRecord> HistoryToStoredRecords(
    const ConversationHistory& history) {
  std::vector<StoredRecord> records;
  records.reserve(history.entries().size());
  std::int64_t seq = 1;
  for (const HistoryEntry& e : history.entries()) {
    if (!e.record) {
      continue;
    }
    records.push_back({
        .id = e.id,
        .parent_id = e.parent_id,
        .seq = seq++,
        .timestamp = e.timestamp,
        .created_at_ms =
            detail::ParseIsoTimestampMs(e.timestamp).value_or(detail::NowMs()),
        .turn_id = e.turn_id,
        .record = *e.record,
    });
  }
  return records;
}

bool IsProviderReadyForModel(
    const pike::ai::ModelRuntime::ConstCatalogView& catalog,
    std::string_view provider, bool is_mock) {
  if (is_mock || provider.empty()) {
    return true;
  }
  const auto st = catalog.FindProvider(provider);
  return !st || st->ready;
}

std::string SelectFallbackModelKey(
    const pike::ai::ModelRuntime::ConstCatalogView& catalog,
    std::span<const pike::ai::ModelInfo> available, bool is_mock) {
  if (!available.empty()) {
    if (const auto sel = catalog.ResolveSelection(pike::ai::SelectionSpec{});
        sel && !sel->model_key.empty() &&
        IsProviderReadyForModel(catalog, sel->provider, is_mock)) {
      return sel->model_key;
    }
    for (const pike::ai::ModelInfo& m : available) {
      if (m.kind == pike::ai::ModelKind::kChat) {
        return (!is_mock && !m.provider.empty()) ? (m.provider + "/" + m.id)
                                                 : m.id;
      }
    }
    return {};
  }
  if (is_mock) {
    return {};
  }
  const std::string def = catalog.DefaultModel();
  if (def.empty()) {
    return {};
  }
  const auto info = catalog.ResolveModel(def);
  if (!info || info->provider.empty()) {
    return {};
  }
  const auto st = catalog.FindProvider(info->provider);
  return (st && st->ready) ? def : std::string{};
}

enum class CommandAdmission : std::uint8_t {
  kAlways = 0,
  kOpenSession,
  kIdleOnly
};

CommandAdmission AdmissionFor(const SessionCommand& command) noexcept {
  return std::visit(
      []<typename T>(const T&) -> CommandAdmission {
        if constexpr (std::is_same_v<T, InterruptRun> ||
                      std::is_same_v<T, AbortRetry> ||
                      std::is_same_v<T, AbortUserBash> ||
                      std::is_same_v<T, ClearQueuedPrompts>) {
          return CommandAdmission::kAlways;
        } else if constexpr (std::is_same_v<T, SubmitPrompt> ||
                             std::is_same_v<T, SetThinkingLevel> ||
                             std::is_same_v<T, SetCachePolicy> ||
                             std::is_same_v<T, SetExecutionPolicy> ||
                             std::is_same_v<T, SetDisabledSkills> ||
                             std::is_same_v<T, ResolveInteraction> ||
                             std::is_same_v<T, SetQueueMode> ||
                             std::is_same_v<T, SetAutoCompaction> ||
                             std::is_same_v<T, SetAutoRetry> ||
                             std::is_same_v<T, UpdateUserSettings> ||
                             std::is_same_v<T, SetSessionName> ||
                             std::is_same_v<T, ReconcileMcpServers>) {
          return CommandAdmission::kOpenSession;
        } else {
          return CommandAdmission::kIdleOnly;
        }
      },
      command);
}

std::string FormatMcpStartupStatus(
    const std::vector<pike::tools::McpServerSnapshot>& snapshots) {
  if (snapshots.empty()) {
    return {};
  }
  std::size_t connected = 0, connecting = 0, failed = 0, needs_auth = 0;
  for (const auto& s : snapshots) {
    switch (s.state) {
      case pike::tools::McpServerState::kConnected:
        ++connected;
        break;
      case pike::tools::McpServerState::kConnecting:
        ++connecting;
        break;
      case pike::tools::McpServerState::kFailed:
        ++failed;
        break;
      case pike::tools::McpServerState::kNeedsAuth:
        ++needs_auth;
        break;
      case pike::tools::McpServerState::kDisabled:
        break;
    }
  }
  if (connected == 0 && connecting == 0 && failed == 0 && needs_auth == 0) {
    return {};
  }
  std::string msg = "MCP: " + std::to_string(connected) + "/" +
                    std::to_string(snapshots.size()) + " connected";
  if (connecting > 0) {
    msg += ", " + std::to_string(connecting) + " connecting";
  }
  if (needs_auth > 0) {
    msg += ", " + std::to_string(needs_auth) + " needs auth";
  }
  if (failed > 0) {
    msg += ", " + std::to_string(failed) + " failed";
  }
  return msg;
}

Result<std::string> ResolveSwitchBranchTarget(
    const ConversationHistory& history, const SwitchBranch& value) {
  if (!value.record_id.empty() && !value.turn_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "switch_branch cannot specify both 'record_id' and 'turn_id'");
  }
  if (!value.turn_id.empty()) {
    std::string resolved;
    for (const HistoryEntry* entry : history.ActiveLineage()) {
      if (entry != nullptr && entry->turn_id.has_value() &&
          *entry->turn_id == value.turn_id) {
        resolved = entry->id;
      }
    }
    if (resolved.empty()) {
      return Fail(ErrorCode::kNotFound, "turn_id '" + value.turn_id +
                                            "' not found on active lineage");
    }
    return resolved;
  }
  if (!value.record_id.empty()) {
    if (history.Find(value.record_id) == nullptr) {
      return Fail(ErrorCode::kNotFound,
                  "record '" + value.record_id +
                      "' is not part of this conversation history");
    }
    return value.record_id;
  }
  return std::string{};
}

}  // namespace coord_detail

void SessionCoordinator::Impl::FinalizeUserBash(
    pike::WeakHandle<Impl> weak, UserBashRecord record,
    const std::optional<std::string>& request_id) {
  Impl* self = weak.Get();
  if (self == nullptr) {
    return;
  }
  const auto committed = self->CommitRecord(ConversationRecord{record});
  self = weak.Get();
  if (self == nullptr) {
    return;
  }
  self->Publish(UserBashFinished{
      .request_id = request_id,
      .record = std::move(record),
      .persist_error = committed ? std::string{} : committed.error().message,
  });
  if (auto* live = weak.Get()) {
    live->MaybeStartNextQueuedPrompt();
  }
}

// ---- SessionCoordinator::Impl::Owned ----------------------------------------

Result<ConversationHistory> SessionCoordinator::Impl::Owned::LoadHistory(
    std::string_view session_id_or_path,
    std::unique_ptr<JsonlSessionStore>* previous_external_out,
    pike::AdvisoryFileLock* existing_lock) {
  if (session_id_or_path.ends_with(".jsonl") ||
      session_id_or_path.find('/') != std::string_view::npos ||
      session_id_or_path.find('\\') != std::string_view::npos) {
    const std::string norm =
        detail::NormalizePath(session_id_or_path, store->cwd());
    const std::string parent_dir =
        std::filesystem::path{norm}.parent_path().string();
    if (!parent_dir.empty() && store->is_persisted() &&
        !detail::PathsEqual(parent_dir, store->session_dir())) {
      PIKE_ASSIGN_OR_RETURN(JsonlSessionStore opened,
                            JsonlSessionStore::Open(parent_dir, store->cwd()));
      auto staged = std::make_unique<JsonlSessionStore>(std::move(opened));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(*staged, norm, existing_lock));
      if (previous_external_out != nullptr) {
        *previous_external_out = std::move(external_store);
      }
      external_store = std::move(staged);
      store = external_store.get();
      return loaded;
    }
    return ConversationHistory::Load(*store, norm, existing_lock);
  }
  return ConversationHistory::Load(*store, session_id_or_path, existing_lock);
}

Result<ConversationHistory>
SessionCoordinator::Impl::Owned::OpenExistingHistory(
    const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  if (spec.session_arg.ends_with(".jsonl")) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory h, LoadHistory(spec.session_arg));
    return coord_detail::FinishOpenedHistory(std::move(h), spec);
  }
  if (!store->is_persisted()) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory h,
                          ConversationHistory::Load(*store, spec.session_arg));
    return coord_detail::FinishOpenedHistory(std::move(h), spec);
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, spec.session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + spec.session_arg + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(ConversationHistory h, LoadHistory(resolved.path));
  return coord_detail::FinishOpenedHistory(std::move(h), spec);
}

Result<ConversationHistory> SessionCoordinator::Impl::Owned::OpenHistory(
    const SessionOpenSpec& spec, std::string_view session_dir_arg) {
  switch (spec.mode) {
    case SessionOpenSpec::Mode::kNew:
    case SessionOpenSpec::Mode::kInMemory:
      return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                         spec.parent_session_id, spec.cwd);
    case SessionOpenSpec::Mode::kContinue: {
      PIKE_ASSIGN_OR_RETURN(auto most_recent,
                            FindMostRecentSession(spec.cwd, session_dir_arg));
      if (!most_recent) {
        return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                           spec.parent_session_id, spec.cwd);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory h, LoadHistory(*most_recent));
      return coord_detail::FinishOpenedHistory(std::move(h), spec);
    }
    case SessionOpenSpec::Mode::kOpen:
      return OpenExistingHistory(spec);
    case SessionOpenSpec::Mode::kFork: {
      if (spec.session_arg.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "--fork requires a session path or id");
      }
      if (!spec.session_id.empty()) {
        PIKE_ASSIGN_OR_RETURN(
            auto existing,
            FindSessionByExactId(spec.session_id, spec.cwd, session_dir_arg));
        if (existing) {
          return Fail(
              ErrorCode::kAlreadyExists,
              "session already exists with id '" + spec.session_id + "'");
        }
      }
      PIKE_ASSIGN_OR_RETURN(
          ResolvedSessionPath resolved,
          ResolveSessionPath(spec.session_arg, spec.cwd, session_dir_arg));
      if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
        return Fail(ErrorCode::kNotFound,
                    "no session found matching '" + spec.session_arg + "'");
      }
      PIKE_ASSIGN_OR_RETURN(
          std::string forked_path,
          store->ForkSession(resolved.path, spec.cwd, spec.session_id));
      PIKE_ASSIGN_OR_RETURN(ConversationHistory h,
                            ConversationHistory::Load(*store, forked_path));
      return coord_detail::FinishOpenedHistory(std::move(h), spec);
    }
    case SessionOpenSpec::Mode::kSessionId: {
      if (spec.session_id.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "--session-id requires a valid session id");
      }
      PIKE_ASSIGN_OR_RETURN(
          auto existing,
          FindSessionByExactId(spec.session_id, spec.cwd, session_dir_arg));
      if (existing) {
        PIKE_ASSIGN_OR_RETURN(ConversationHistory h, LoadHistory(*existing));
        return coord_detail::FinishOpenedHistory(std::move(h), spec);
      }
      if (auto exact = store->FindFileForSessionId(spec.session_id)) {
        PIKE_ASSIGN_OR_RETURN(ConversationHistory h,
                              ConversationHistory::Load(*store, *exact));
        return coord_detail::FinishOpenedHistory(std::move(h), spec);
      }
      return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                         spec.parent_session_id, spec.cwd);
    }
  }
  return ConversationHistory::Create(*store, spec.name, spec.session_id,
                                     spec.parent_session_id, spec.cwd);
}

// ---- SessionCoordinator::Impl::McpRuntime -----------------------------------

struct SessionCoordinator::Impl::McpRuntime {
  struct StartupWaiter {
    pike::OpId op{0};
    bool cancelled{false};
    bool declarations_only{false};
    std::move_only_function<void(Status)> callback{};
  };

  SessionCoordinator::Impl& owner;
  pike::tools::McpElicitationHandler on_elicitation{};
  std::string workspace_root{};
  std::string config_dir{};
  std::vector<pike::tools::McpServerDefinition> explicit_servers{};
  pike::tools::McpHost mcp_host{};
  pike::ActiveTaskSlot startup_slot{};
  std::optional<Status> last_startup_status{};
  std::vector<std::shared_ptr<StartupWaiter>> startup_waiters{};
  pike::ActiveTaskSlot reload_slot{};
  pike::ActiveTaskSlot reconnect_slot{};
  pike::ActiveTaskSlot reconcile_slot{};
  std::optional<pike::Error>* sync_start_error{nullptr};
  bool stopped{false};
  bool host_active{false};

  explicit McpRuntime(SessionCoordinator::Impl& owner_ref)
      : owner(owner_ref),
        explicit_servers(owner_ref.config.mcp.explicit_servers) {
    if (owner.config.allow_interactions) {
      const auto coord_weak = owner.lifetime.Weak();
      on_elicitation = [coord_weak](
                           pike::tools::McpElicitationRequest req,
                           pike::tools::McpElicitationCallback on_complete)
          -> pike::AsyncOp {
        SessionCoordinator::Impl* cur = coord_weak.Get();
        if (cur == nullptr) {
          if (on_complete) {
            on_complete(
                pike::Fail(pike::ErrorCode::kCancelled, "session destroyed"));
          }
          return {};
        }
        return cur->StartMcpElicitation(std::move(req), std::move(on_complete));
      };
    }
  }

  ~McpRuntime() { ShutdownHost(); }
  McpRuntime(const McpRuntime&) = delete;
  McpRuntime& operator=(const McpRuntime&) = delete;
  McpRuntime(McpRuntime&&) = delete;
  McpRuntime& operator=(McpRuntime&&) = delete;

  [[nodiscard]] bool IsDisabled() const noexcept {
    return owner.config.mcp.mode == SessionMcpMode::kDisabled;
  }

  void FinishStartup(Status status) {
    last_startup_status = status;
    SettleWatchers(status, false);
  }
  void SettleWatchers(const Status& status, bool declarations_only) {
    auto waiters = std::exchange(startup_waiters, {});
    // Initial startup and a later reconciliation can overlap. Each watcher
    // settles against its own readiness condition.
    const bool pending = status && mcp_host.HasPendingDeclarations();
    std::erase_if(waiters, [&](const auto& w) {
      const bool keep = w->declarations_only ? pending : declarations_only;
      if (keep) startup_waiters.push_back(w);
      return keep;
    });
    pike::EventLoop& loop_ref = owner.loop;
    for (const auto& w : waiters) {
      if (w->cancelled) {
        continue;
      }
      w->cancelled = true;
      if (auto cb = std::move(w->callback)) {
        cb(status);
      }
      if (w->op != 0) {
        loop_ref.Complete(w->op);
      }
    }
  }

  void ShutdownHost() noexcept {
    if (stopped) {
      return;
    }
    stopped = true;
    startup_slot.Cancel();
    reload_slot.Cancel();
    reconnect_slot.Cancel();
    reconcile_slot.Cancel();
    FinishStartup(Fail(ErrorCode::kCancelled,
                       "MCP host stopped before startup finished"));
    mcp_host.Stop();
    host_active = false;
    on_elicitation = {};
  }

  [[nodiscard]] pike::tools::McpHost::StartOptions MakeHostOptions(
      bool fail_fast) const {
    const auto weak = owner.lifetime.Weak();
    return {
        .shared_http = owner.config.mcp.shared_http,
        .on_oauth = owner.config.mcp.on_oauth,
        .on_auth_refresh = owner.config.mcp.on_auth_refresh,
        .on_state_changed =
            [weak, fail_fast]() {
              if (Impl* self = weak.Get();
                  self && self->mcp && !self->mcp->stopped) {
                self->mcp->SyncStateToOwner(!fail_fast);
                self = weak.Get();
                if (self && self->mcp &&
                    !self->mcp->mcp_host.HasPendingDeclarations()) {
                  self->mcp->SettleWatchers(Ok(), true);
                }
              }
            },
        .on_diagnostic = owner.config.mcp.on_diagnostic,
        .on_elicitation = on_elicitation,
        .fail_fast = fail_fast,
    };
  }

  void EnsureLiveHost(bool fail_fast) {
    if (host_active) {
      return;
    }
    mcp_host = pike::tools::McpHost::Create(owner.loop, owner.pipeline,
                                            MakeHostOptions(fail_fast));
    host_active = true;
  }

  Result<pike::tools::McpConfig> BuildMcpConfig(bool project_trusted) const {
    pike::tools::McpConfig cfg;
    if (owner.config.mcp.mode == SessionMcpMode::kDiscoverConfig) {
      PIKE_ASSIGN_OR_RETURN(cfg, pike::tools::LoadMcpConfig(
                                     {.cwd = workspace_root,
                                      .config_dir = config_dir,
                                      .project_trusted = project_trusted}));
    }
    for (pike::tools::McpServerDefinition srv : explicit_servers) {
      srv.scope = pike::tools::McpConfigScope::kExplicit;
      srv.source_path.clear();
      srv.override_path.clear();
      auto it =
          std::find_if(cfg.servers.begin(), cfg.servers.end(),
                       [&](const auto& d) { return d.Name() == srv.Name(); });
      if (it != cfg.servers.end()) {
        *it = std::move(srv);
      } else {
        cfg.servers.push_back(std::move(srv));
      }
    }
    return cfg;
  }

  void ReportNonFatalStartupFailure(const std::string& msg) {
    const auto weak = owner.lifetime.Weak();
    if (auto on_diag = owner.config.mcp.on_diagnostic) {
      on_diag(msg);
    }
    if (!weak.Alive()) {
      return;
    }
    owner.SyncMcpState("MCP startup failed: " + msg);
  }

  void SyncStateToOwner(bool with_status_message) {
    if (stopped || owner.broker.State().status == SessionStatus::kClosed) {
      return;
    }
    const auto snapshots = mcp_host.ServerSnapshots();
    owner.SyncMcpState(with_status_message
                           ? coord_detail::FormatMcpStartupStatus(snapshots)
                           : std::string{});
  }

  Status Start(bool project_trusted, bool fail_fast) {
    if (IsDisabled()) {
      last_startup_status = Ok();
      return Ok();
    }
    const auto& snap = owner.broker.State();
    if (workspace_root.empty()) {
      workspace_root = !snap.cwd.empty()
                           ? snap.cwd
                           : owner.config.user_bash_working_directory;
    }
    if (config_dir.empty()) {
      config_dir = !snap.resources.config_dir.empty()
                       ? snap.resources.config_dir
                       : owner.config.mcp.default_config_dir;
    }
    const auto weak = owner.lifetime.Weak();
    if (startup_slot.Active()) {
      startup_slot.Cancel();
      if (!weak.Alive()) {
        return Ok();
      }
      FinishStartup(
          Fail(ErrorCode::kCancelled, "MCP startup superseded by restart"));
      if (!weak.Alive()) {
        return Ok();
      }
    }
    last_startup_status.reset();
    auto cfg = BuildMcpConfig(project_trusted);
    if (!cfg) {
      if (fail_fast || owner.config.mcp.strict_config) {
        last_startup_status = std::unexpected(cfg.error());
        return std::unexpected(std::move(cfg.error()));
      }
      ReportNonFatalStartupFailure(cfg.error().message);
      if (!weak.Alive()) {
        return Ok();
      }
      if (explicit_servers.empty()) {
        last_startup_status = Ok();
        return Ok();
      }
      // Fall back to starting host-injected explicit servers even when disk
      // mcp.json failed to parse in non-fail-fast mode.
      pike::tools::McpConfig fallback_cfg;
      for (pike::tools::McpServerDefinition srv : explicit_servers) {
        srv.scope = pike::tools::McpConfigScope::kExplicit;
        srv.source_path.clear();
        srv.override_path.clear();
        fallback_cfg.servers.push_back(std::move(srv));
      }
      cfg = std::move(fallback_cfg);
    }
    mcp_host = pike::tools::McpHost::Create(owner.loop, owner.pipeline,
                                            MakeHostOptions(fail_fast));
    host_active = true;
    if (cfg->servers.empty()) {
      last_startup_status = Ok();
      return Ok();
    }
    const std::uint64_t gen = startup_slot.Begin();
    std::optional<pike::Error> sync_error;
    sync_start_error = &sync_error;
    pike::AsyncOp op = mcp_host.StartInitialServers(
        *cfg, [weak, gen, fail_fast](Status res) mutable {
          Impl* self = weak.Get();
          if (!self || !self->mcp || !self->mcp->startup_slot.IsCurrent(gen) ||
              self->mcp->stopped) {
            return;
          }
          McpRuntime& rt = *self->mcp;
          rt.startup_slot.Clear(gen);
          if (self->broker.State().status == SessionStatus::kClosed) {
            rt.mcp_host.Stop();
            rt.host_active = false;
            rt.FinishStartup(Fail(ErrorCode::kCancelled, "session closed"));
            return;
          }
          if (!res) {
            if (fail_fast) {
              if (rt.sync_start_error) {
                *rt.sync_start_error = res.error();
              }
              rt.FinishStartup(std::unexpected(std::move(res.error())));
              return;
            }
            rt.ReportNonFatalStartupFailure(res.error().message);
            if (!weak.Alive()) {
              return;
            }
            rt.FinishStartup(Ok());
            return;
          }
          const auto snapshots = rt.mcp_host.ServerSnapshots();
          if (fail_fast) {
            if (rt.mcp_host.ToolCount() > 0 || !snapshots.empty()) {
              rt.SyncStateToOwner(false);
            }
          } else if (!snapshots.empty() || !rt.sync_start_error) {
            rt.SyncStateToOwner(true);
          }
          if (!weak.Alive()) {
            return;
          }
          rt.FinishStartup(Ok());
        });
    if (weak.Alive()) {
      sync_start_error = nullptr;
      if (startup_slot.IsCurrent(gen)) {
        startup_slot.AttachOp(gen, std::move(op));
      } else {
        op.Cancel();
      }
    } else {
      op.Cancel();
    }
    return sync_error ? Status{std::unexpected(std::move(*sync_error))} : Ok();
  }

  pike::AsyncOp WatchStartup(std::move_only_function<void(Status)> on_complete,
                             bool declarations_only) {
    if (stopped || (declarations_only ? !mcp_host.HasPendingDeclarations()
                                      : !startup_slot.Active())) {
      if (on_complete) {
        on_complete(stopped ? Fail(ErrorCode::kCancelled, "MCP host stopped")
                            : last_startup_status.value_or(Ok()));
      }
      return {};
    }
    const pike::OpId op = owner.loop.CreateOp();
    auto waiter = std::make_shared<StartupWaiter>();
    waiter->op = op;
    waiter->declarations_only = declarations_only;
    waiter->callback = std::move(on_complete);
    startup_waiters.push_back(waiter);
    const auto weak = owner.lifetime.Weak();
    return {.op = op, .cancel = [weak, waiter]() {
              if (waiter->cancelled) {
                return;
              }
              waiter->cancelled = true;
              waiter->callback = {};
              if (Impl* self = weak.Get(); self && self->mcp) {
                std::erase(self->mcp->startup_waiters, waiter);
                if (waiter->op != 0) {
                  self->loop.Complete(waiter->op);
                }
              }
            }};
  }

  std::move_only_function<void()> HandleReload(
      bool project_trusted,
      std::move_only_function<void(Result<std::size_t>)> done) {
    const auto weak = owner.lifetime.Weak();
    if (startup_slot.Active()) {
      startup_slot.Cancel();
      if (!weak.Alive()) {
        return {};
      }
      FinishStartup(
          Fail(ErrorCode::kCancelled, "MCP startup superseded by reload"));
      if (!weak.Alive()) {
        return {};
      }
    }
    if (IsDisabled() || stopped) {
      done(std::size_t{0});
      return {};
    }
    auto cfg = BuildMcpConfig(project_trusted);
    if (!cfg) {
      done(std::unexpected(std::move(cfg.error())));
      return {};
    }
    EnsureLiveHost(/*fail_fast=*/false);
    const std::uint64_t gen = reload_slot.Begin();
    pike::AsyncOp op = mcp_host.StartReconcileConfig(
        *cfg, [weak, gen, done = std::move(done)](Status res) mutable {
          Impl* self = weak.Get();
          if (!self || !self->mcp || !self->mcp->reload_slot.IsCurrent(gen) ||
              self->mcp->stopped) {
            return;
          }
          self->mcp->reload_slot.Clear(gen);
          if (!res) {
            done(std::unexpected(std::move(res.error())));
            return;
          }
          done(self->mcp->mcp_host.ToolCount());
        });
    if (!weak.Alive() || !reload_slot.IsCurrent(gen)) {
      op.Cancel();
      return {};
    }
    if (!op.cancel) {
      return {};
    }
    reload_slot.AttachOp(gen, std::move(op));
    return [weak, gen]() {
      if (Impl* self = weak.Get();
          self && self->mcp && self->mcp->reload_slot.IsCurrent(gen)) {
        self->mcp->reload_slot.Cancel();
      }
    };
  }

  std::move_only_function<void()> HandleManage(
      const ManageMcp& cmd,
      std::move_only_function<void(Result<std::string>)> done) {
    if (IsDisabled()) {
      done(Fail(ErrorCode::kInvalidArgument, "MCP is disabled"));
      return {};
    }
    if (startup_slot.Active() && cmd.action != McpAction::kStatus) {
      if (cmd.action == McpAction::kReconnect && cmd.server.empty()) {
        const bool trusted = owner.broker.State().resources.project_trusted;
        return HandleReload(trusted, [done = std::move(done)](
                                         Result<std::size_t> reloaded) mutable {
          done(reloaded ? Result<std::string>{std::string{
                              "reconnected all enabled MCP servers"}}
                        : std::unexpected(std::move(reloaded.error())));
        });
      }
      done(Fail(ErrorCode::kInvalidArgument,
                "MCP servers are still starting up; retry once startup "
                "finishes or reload resources"));
      return {};
    }
    switch (cmd.action) {
      case McpAction::kStatus:
        done(std::string{"MCP status refreshed"});
        return {};
      case McpAction::kDisable: {
        const Status st = mcp_host.DisableServer(cmd.server);
        done(
            st ? Result<std::string>{"MCP server '" + cmd.server + "' disabled"}
               : std::unexpected(st.error()));
        return {};
      }
      case McpAction::kSetExposure: {
        auto parsed = pike::tools::ParseToolExposure(cmd.exposure);
        if (!parsed) {
          done(std::unexpected(parsed.error()));
          return {};
        }
        const Status st = mcp_host.SetServerExposure(cmd.server, *parsed);
        done(st ? Result<std::string>{"MCP server '" + cmd.server +
                                      "' exposure set to " +
                                      std::string{
                                          pike::tools::ToolExposureToString(
                                              *parsed)}}
                : std::unexpected(st.error()));
        return {};
      }
      case McpAction::kLogout: {
        const auto url = mcp_host.ServerHttpUrl(cmd.server);
        if (!url) {
          done(Fail(ErrorCode::kNotFound,
                    "MCP HTTP server '" + cmd.server + "' not found"));
          return {};
        }
        auto removed = pike::tools::McpHost::RemoveOAuthCredential(*url);
        if (!removed) {
          done(std::unexpected(removed.error()));
          return {};
        }
        done(*removed
                 ? ("logged out of MCP server '" + cmd.server + "'")
                 : ("no stored OAuth credentials for '" + cmd.server + "'"));
        return {};
      }
      case McpAction::kEnable:
      case McpAction::kReconnect: {
        const bool enable = cmd.action == McpAction::kEnable;
        const std::uint64_t gen = reconnect_slot.Begin();
        const auto weak = owner.lifetime.Weak();
        pike::AsyncOp op = mcp_host.StartReconnect(
            owner.loop, cmd.server,
            [weak, gen, server = cmd.server, enable,
             done = std::move(done)](Status st) mutable {
              Impl* self = weak.Get();
              if (!self || !self->mcp ||
                  !self->mcp->reconnect_slot.IsCurrent(gen) ||
                  self->mcp->stopped) {
                return;
              }
              self->mcp->reconnect_slot.Clear(gen);
              if (!st) {
                done(std::unexpected(st.error()));
                return;
              }
              done(server.empty()
                       ? std::string{"reconnected all enabled MCP servers"}
                       : ((enable ? "enabled MCP server '"
                                  : "reconnected MCP server '") +
                          server + "'"));
            },
            enable);
        if (!weak.Alive() || !reconnect_slot.IsCurrent(gen)) {
          op.Cancel();
          return {};
        }
        if (!op.cancel) {
          return {};
        }
        reconnect_slot.AttachOp(gen, std::move(op));
        return [weak, gen]() {
          if (Impl* self = weak.Get();
              self && self->mcp && self->mcp->reconnect_slot.IsCurrent(gen)) {
            self->mcp->reconnect_slot.Cancel();
          }
        };
      }
    }
    return {};
  }

  std::move_only_function<void()> HandleReconcile(
      const ReconcileMcpServers& cmd,
      std::move_only_function<void(Status)> done) {
    if (IsDisabled() || stopped) {
      done(Fail(ErrorCode::kInvalidArgument, "MCP is disabled"));
      return {};
    }
    // Keep explicit_servers overlay in sync for future `/reload` calls.
    for (const pike::tools::McpReconcileOp& op : cmd.operations) {
      if (op.kind == pike::tools::McpReconcileOpKind::kRemove) {
        std::erase_if(explicit_servers, [&](const auto& d) {
          return d.Name() == op.server_name;
        });
      } else if (op.kind == pike::tools::McpReconcileOpKind::kUpsert) {
        pike::tools::McpServerDefinition def = op.server;
        if (def.Name().empty() && !op.server_name.empty()) {
          if (def.transport == pike::tools::McpTransport::kStdio) {
            def.stdio.name = op.server_name;
          } else {
            def.http.name = op.server_name;
          }
        }
        def.scope = pike::tools::McpConfigScope::kExplicit;
        def.source_path.clear();
        def.override_path.clear();
        auto it =
            std::find_if(explicit_servers.begin(), explicit_servers.end(),
                         [&](const auto& d) { return d.Name() == def.Name(); });
        if (it != explicit_servers.end()) {
          *it = std::move(def);
        } else {
          explicit_servers.push_back(std::move(def));
        }
      }
    }
    // Lazily initialize McpHost if the session started with 0 servers.
    const auto weak = owner.lifetime.Weak();
    if (!host_active && !startup_slot.Active()) {
      EnsureLiveHost(/*fail_fast=*/false);
    }
    const std::uint64_t gen = reconcile_slot.Begin();
    pike::AsyncOp op = mcp_host.StartReconcile(
        cmd.operations,
        [weak, gen, done = std::move(done)](Status res) mutable {
          auto cb = std::move(done);
          Impl* self = weak.Get();
          if (!self || !self->mcp ||
              !self->mcp->reconcile_slot.IsCurrent(gen) || self->mcp->stopped) {
            if (cb) cb(Fail(ErrorCode::kCancelled, "Operation aborted"));
            return;
          }
          self->mcp->reconcile_slot.Clear(gen);
          if (cb) cb(std::move(res));
        });
    if (!weak.Alive() || !reconcile_slot.IsCurrent(gen)) {
      op.Cancel();
      return {};
    }
    if (!op.cancel) {
      return {};
    }
    reconcile_slot.AttachOp(gen, std::move(op));
    return [weak, gen]() {
      if (Impl* self = weak.Get();
          self && self->mcp && self->mcp->reconcile_slot.IsCurrent(gen)) {
        self->mcp->reconcile_slot.Cancel();
      }
    };
  }
};

// ---- SessionCoordinator::Impl core ------------------------------------------

SessionCoordinator::Impl::Impl(pike::EventLoop& loop_ref,
                               pike::ai::ModelRuntime& models_ref,
                               pike::tools::ToolPipeline& pipeline_ref,
                               std::unique_ptr<Owned> owned_in,
                               SessionCoordinator::Config cfg)
    : loop(loop_ref),
      models(models_ref),
      pipeline(pipeline_ref),
      user_bash_procs(loop_ref),
      owned(std::move(owned_in)),
      history(owned->history),
      config(std::move(cfg)),
      settings(models, coord_detail::LaunchSettingsFrom(config)),
      mcp(std::make_unique<McpRuntime>(*this)),
      broker(coord_detail::BuildInitialReadModel(
          history, models, pipeline, config, owned->store, resource_loader,
          current_resources, settings, prefix, owned->initial_hooks)) {
  FinishConstruction();
}

SessionCoordinator::Impl::~Impl() = default;

Status SessionCoordinator::Impl::StartInitialMcp() {
  if (mcp) {
    PIKE_TRY(mcp->Start(broker.State().resources.project_trusted,
                        config.mcp.fail_fast));
    if (mcp->startup_slot.Active()) return Ok();
  }
  return ValidateHookSelections(*active_hooks);
}

void SessionCoordinator::Impl::ShutdownMcp() noexcept {
  if (mcp) {
    mcp->ShutdownHost();
  }
}

bool SessionCoordinator::Impl::IsMcpEnabled() const noexcept {
  return mcp != nullptr && !mcp->IsDisabled();
}

std::string SessionCoordinator::Impl::RenderMcpServersSection() const {
  return mcp != nullptr ? mcp->mcp_host.RenderMcpServersSection()
                        : std::string{};
}

std::vector<pike::tools::McpServerSnapshot>
SessionCoordinator::Impl::SnapshotMcpServers() const {
  return mcp != nullptr ? mcp->mcp_host.ServerSnapshots()
                        : std::vector<pike::tools::McpServerSnapshot>{};
}

pike::AsyncOp SessionCoordinator::Impl::WatchMcpStartup(
    std::move_only_function<void(pike::Status)> on_complete,
    bool declarations_only) {
  if (!mcp) {
    if (on_complete) {
      on_complete(Ok());
    }
    return {};
  }
  return mcp->WatchStartup(std::move(on_complete), declarations_only);
}

void SessionCoordinator::Impl::SyncMcpState(std::string status_message) {
  if (!lifetime.Alive() || broker.State().status == SessionStatus::kClosed) {
    return;
  }
  PublishMcpState(McpStateUpdated{
      .servers = SnapshotMcpServers(),
      .status_message = std::move(status_message),
  });
}

void SessionCoordinator::Impl::FinishConstruction() {
  active_disabled_skills = broker.State().resources.disabled_skills;
  if (!config.data_dir.empty()) {
    media.UseDurableStore(config.data_dir);
  } else if (owned->store != nullptr && owned->store->is_persisted()) {
    if (auto d = pike::config::DefaultDataDir(); d.has_value() && !d->empty()) {
      media.UseDurableStore(std::move(*d));
    }
  }
  if (!config.execution_policy.extra_read_roots.empty() &&
      !broker.State().cwd.empty()) {
    config.execution_policy = coord_detail::ResolveExecutionPolicyReadRoots(
        std::move(config.execution_policy), broker.State().cwd);
    pipeline.SetExecutionPolicy(config.execution_policy);
  }
  if (const std::string& cwd = broker.State().cwd;
      !config.user_bash_working_directory.empty() && !cwd.empty() &&
      cwd != config.user_bash_working_directory) {
    SyncRuntimeWorkspace(cwd);
  }
  const auto weak = lifetime.Weak();
  catalog_subscription = models.Catalog().SubscribeUpdated([weak]() {
    if (Impl* self = weak.Get()) {
      self->OnCatalogUpdated();
    }
  });
  AttachPipelineObservers();
  hook_runner = std::make_shared<pike::tools::HookRunner>(loop);
  hook_runner->SetObservers(
      [weak](const pike::tools::HookStarted& s) {
        if (Impl* self = weak.Get();
            self != nullptr &&
            self->broker.State().status != SessionStatus::kClosed) {
          self->Publish(s);
        }
      },
      [weak](const pike::tools::HookCompleted& c) {
        if (Impl* self = weak.Get();
            self != nullptr &&
            self->broker.State().status != SessionStatus::kClosed) {
          self->Publish(c);
        }
      });
  pipeline.SetHookRunner(hook_runner);
  SyncHooksToPipeline();
}

void SessionCoordinator::Impl::SyncRuntimeWorkspace(std::string_view cwd) {
  config.user_bash_working_directory = std::string{cwd};
  pipeline.UpdateWorkspaceRoot(std::string{cwd});
  if (mcp != nullptr && !cwd.empty()) {
    mcp->workspace_root = std::string{cwd};
  }
}

void SessionCoordinator::Impl::Publish(ReadModelPatchPayload payload) {
  broker.Publish(std::move(payload));
}

void SessionCoordinator::Impl::PublishMcpState(McpStateUpdated patch) {
  // Suppress no-op repeats: MCP startup completion and late state-change
  // notifications can publish identical snapshots and race with concurrent
  // commands (order depends on timing under optimization), which made golden
  // transcripts and downstream projections nondeterministic.
  if (last_mcp_state_published_.has_value() &&
      *last_mcp_state_published_ == patch) {
    return;
  }
  last_mcp_state_published_ = patch;
  Publish(std::move(patch));
}

pike::tools::ToolBatchContext SessionCoordinator::Impl::BeginToolBatch() {
  const auto info = models.Catalog().ResolveModel(settings.Effective().model);
  std::optional<std::uint32_t> max_image_dim;
  if (info.has_value() &&
      (info->provider == "anthropic" || info->id.starts_with("claude"))) {
    max_image_dim = 1568U;
  }
  return {
      .bash_session_env = BuildBashSessionEnv(),
      .supports_image_input = info && info->SupportsImageInput(),
      .auto_resize_images =
          current_resources
              ? std::optional<bool>{current_resources->settings.merged.tui
                                        .images.auto_resize}
              : std::nullopt,
      .max_image_dimension = max_image_dim,
      .codemode_store = history.CollectCodemodeStore(),
  };
}

void SessionCoordinator::Impl::OnPromptRunFinished(
    const void* run_ptr, RunOutcome outcome, std::optional<pike::Error> error) {
  if (active_run.get() == run_ptr) {
    active_run.reset();
  }
  // An interrupt already held the queue. A prompt submitted since then has
  // released it.
  if (outcome != RunOutcome::kCompleted && !IsInterruptRequested()) {
    prompt_queue_held = true;
  }
  last_run_error = std::move(error);
}

void SessionCoordinator::Impl::AttachPipelineObservers() {
  const auto weak = lifetime.Weak();
  pipeline.SetExecutionObserver(
      [weak](const pike::tools::ToolCallRequest& call,
             pike::tools::ToolPipeline::ExecutionPhase phase) {
        Impl* self = weak.Get();
        if (!self) {
          return;
        }
        if (phase == pike::tools::ToolPipeline::ExecutionPhase::kStarted) {
          self->Publish(
              ToolStarted{.tool = {.tool_call_id = call.id,
                                   .tool_name = call.name,
                                   .arguments_json = call.arguments}});
        } else {
          self->Publish(
              ToolPhaseChanged{.tool_call_id = call.id, .running = false});
        }
      });
  pipeline.SetOutputObserver([weak](const pike::tools::ToolOutputChunk& chunk) {
    if (Impl* self = weak.Get()) {
      self->Publish(ToolOutputDelta{
          .tool_call_id = chunk.tool_call_id,
          .stream = chunk.stream == pike::tools::ToolOutputStream::kStdout
                        ? ReadToolStream::kStdout
                        : ReadToolStream::kStderr,
          .text = chunk.text,
      });
    }
  });
  pipeline.SetProgressObserver(
      [weak](const pike::tools::ToolProgressUpdate& u) {
        if (Impl* self = weak.Get();
            self && self->broker.State().status != SessionStatus::kClosed) {
          self->Publish(ToolProgressUpdated{.tool_call_id = u.tool_call_id,
                                            .progress_json = u.progress_json});
        }
      });
  pipeline.SetExecutionPolicy(config.execution_policy);
  if (config.allow_interactions) {
    auto request_approval = [](pike::WeakHandle<Impl> owner,
                               pike::tools::ToolApprovalRequest request,
                               pike::CancelToken token)
        -> pike::Task<pike::Result<pike::tools::ToolApprovalDecision>> {
      co_return co_await pike::AwaitAsyncOp<
          pike::Result<pike::tools::ToolApprovalDecision>>(
          std::move(owner),
          [req = std::move(request)](
              Impl& cur, std::move_only_function<void(
                             pike::Result<pike::tools::ToolApprovalDecision>)>
                             done) mutable -> pike::AsyncOp {
            return cur.interactions.StartToolApproval(std::move(req),
                                                      std::move(done));
          },
          []() -> pike::Result<pike::tools::ToolApprovalDecision> {
            return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
          },
          std::move(token));
    };
    pipeline.SetApprovalHandler(
        [weak, request_approval](pike::tools::ToolApprovalRequest request,
                                 pike::CancelToken token) {
          return request_approval(weak, std::move(request), std::move(token));
        });
  } else {
    pipeline.SetApprovalHandler({});
  }
}

void SessionCoordinator::Impl::MaybeStartNextQueuedPrompt() {
  const auto weak = lifetime.Weak();
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed ||
      prompt_queue_held || active_run != nullptr || HasActiveWork() ||
      broker.State().queued_prompts.empty() || !history.CheckWritable()) {
    return;
  }
  auto queued = broker.State().queued_prompts;
  QueuedPrompt next = std::move(queued.front());
  queued.erase(queued.begin());
  PublishQueue(std::move(queued));
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed ||
      active_run != nullptr || HasActiveWork()) {
    return;
  }
  last_run_error.reset();
  const std::string turn_id = detail::GenerateSessionId();
  const std::string raw = next.raw_text.empty() ? next.text : next.raw_text;
  const std::string expanded = (next.text != raw) ? next.text : std::string{};
  const std::string delivery =
      next.delivery == PromptDelivery::kSteer ? "steer" : "follow_up";
  Publish(PromptAdmitted{.prompt = raw, .turn_id = turn_id});
  if (weak.Alive() && broker.State().status != SessionStatus::kClosed) {
    StartPromptRun(turn_id,
                   UserPromptRecord{
                       .text = raw,
                       .expanded_text = expanded,
                       .invoked_skills = std::move(next.invoked_skills),
                       .template_name = std::move(next.template_name),
                       .attachments = std::move(next.attachments),
                       .timestamp_ms = detail::NowMs(),
                   },
                   delivery);
  }
}

pike::tools::BashSessionEnv SessionCoordinator::Impl::BuildBashSessionEnv()
    const {
  const auto info = models.Catalog().ResolveModel(settings.Effective().model);
  return {
      .session_id = std::string{history.session_id()},
      .session_locator = std::string{history.session_locator()},
      .model = settings.Effective().model,
      .reasoning_level = std::string{pike::ai::ThinkingLevelName(
          settings.Effective().thinking)},
      .provider = (info && !info->provider.empty()) ? info->provider : "",
      .turn_id = broker.State().active_turn_id,
  };
}

Result<std::vector<std::string>> SessionCoordinator::Impl::CommitRecords(
    std::span<const ConversationRecord> records, std::string_view turn_id) {
  if (records.empty()) {
    return std::vector<std::string>{};
  }
  const HistoryMark mark = MarkHistory();
  PIKE_ASSIGN_OR_RETURN(std::vector<std::string> ids,
                        history.AppendBatch(records, turn_id));
  PublishRecordsSince(mark);
  return ids;
}

SessionCoordinator::Impl::HistoryMark SessionCoordinator::Impl::MarkHistory()
    const {
  return {.entry_count = history.entries().size(),
          .session_locator = broker.State().session_locator};
}

void SessionCoordinator::Impl::PublishRecordsSince(const HistoryMark& mark) {
  const auto weak = lifetime.Weak();
  if (const std::string after_file{history.session_locator()};
      after_file != mark.session_locator) {
    Publish(SessionSettingsChanged{.session_locator = after_file});
    if (!weak.Alive()) {
      return;
    }
  }
  bool touched_telemetry = false;
  std::optional<std::string> telemetry_turn_id;
  for (std::size_t idx = mark.entry_count; idx < history.entries().size();
       ++idx) {
    const HistoryEntry& e = history.entries()[idx];
    if (!e.record) {
      continue;
    }
    if (const auto* asst = std::get_if<AssistantTurnRecord>(e.record.get())) {
      touched_telemetry = true;
      if (asst->usage && asst->stop_reason != "aborted" &&
          asst->stop_reason != "error" &&
          detail::CalculateContextTokens(*asst->usage) > 0) {
        last_assistant_cache_retention = ActiveRunCacheRetention().value_or(
            settings.Effective().cache_retention);
      }
      if (e.turn_id && !e.turn_id->empty()) {
        telemetry_turn_id = e.turn_id;
      }
    } else if (std::holds_alternative<UsageRecord>(*e.record) ||
               std::holds_alternative<CompactionBoundaryRecord>(*e.record) ||
               std::holds_alternative<BranchSummaryRecord>(*e.record)) {
      if (std::holds_alternative<CompactionBoundaryRecord>(*e.record)) {
        observation_masking_latched = false;
      }
      touched_telemetry = true;
      if (e.turn_id && !e.turn_id->empty()) {
        telemetry_turn_id = e.turn_id;
      }
    }
    if (const auto* tool = std::get_if<ToolExecutionRecord>(e.record.get())) {
      Publish(ToolCompleted{.tool_call_id = tool->tool_call_id,
                            .record_id = e.id,
                            .parent_id = e.parent_id,
                            .record = *e.record,
                            .timestamp = e.timestamp,
                            .turn_id = e.turn_id});
    } else {
      Publish(RecordAppended{.record_id = e.id,
                             .parent_id = e.parent_id,
                             .record = *e.record,
                             .timestamp = e.timestamp,
                             .turn_id = e.turn_id});
    }
    if (!weak.Alive()) {
      return;
    }
  }
  if (touched_telemetry) {
    PublishTurnTelemetryIfChanged(
        telemetry_turn_id ? std::optional<std::string_view>{*telemetry_turn_id}
                          : std::nullopt);
  }
}

Result<std::string> SessionCoordinator::Impl::CommitRecord(
    const ConversationRecord& record, std::string_view turn_id) {
  PIKE_ASSIGN_OR_RETURN(
      auto ids,
      CommitRecords(std::span<const ConversationRecord>{&record, 1}, turn_id));
  return ids.empty() ? std::string{} : std::move(ids.back());
}

void SessionCoordinator::Impl::PublishQueue(std::vector<QueuedPrompt> prompts) {
  Publish(QueuedPromptsChanged{.prompts = std::move(prompts)});
}

Result<void> SessionCoordinator::Impl::EnqueuePrompt(PreparedPrompt prepared,
                                                     PromptDelivery delivery) {
  if (broker.State().queued_prompts.size() >= config.max_queued_prompts) {
    return Fail(ErrorCode::kInvalidArgument, "prompt queue is full");
  }
  auto queued = broker.State().queued_prompts;
  const std::string effective_text = !prepared.expanded_text.empty()
                                         ? prepared.expanded_text
                                         : prepared.raw_text;
  queued.push_back({.id = next_queued_prompt_id++,
                    .delivery = delivery,
                    .text = effective_text,
                    .raw_text = std::move(prepared.raw_text),
                    .invoked_skills = std::move(prepared.invoked_skills),
                    .template_name = std::move(prepared.template_name),
                    .attachments = std::move(prepared.attachments)});
  prompt_queue_held = false;
  PublishQueue(std::move(queued));
  return Ok();
}

std::vector<QueuedPrompt> SessionCoordinator::Impl::TakeQueuedPrompts(
    PromptDelivery delivery) {
  const auto mode = delivery == PromptDelivery::kSteer
                        ? settings.Effective().steering_mode
                        : settings.Effective().follow_up_mode;
  std::vector<QueuedPrompt> taken, remaining;
  remaining.reserve(broker.State().queued_prompts.size());
  for (const QueuedPrompt& item : broker.State().queued_prompts) {
    if (item.delivery == delivery &&
        (mode == pike::config::QueueDeliveryMode::kAll || taken.empty())) {
      taken.push_back(item);
    } else {
      remaining.push_back(item);
    }
  }
  if (!taken.empty()) {
    PublishQueue(std::move(remaining));
  }
  return taken;
}

// ---- Resource & MCP sync ----------------------------------------------------

void SessionCoordinator::Impl::EnsureResourceLoader() {
  if (resource_loader) {
    return;
  }
  auto opts = config.resources.value_or(pike::config::ResourceLoaderOptions{});
  if (opts.cwd.empty() && !broker.State().cwd.empty()) {
    opts.cwd = broker.State().cwd;
  }
  coord_detail::ApplyHooksToResourceOptions(config, opts);
  opts.registered_tool_names = pipeline.AllToolNames();
  resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
}

pike::tools::HookCommonContext SessionCoordinator::Impl::BuildHookCommonContext(
    std::string_view turn_id) const {
  const auto& snap = broker.State();
  std::string effective_turn{turn_id};
  if (effective_turn.empty()) effective_turn = snap.active_turn_id;
  if (effective_turn.empty()) effective_turn = snap.last_turn_id;
  if (effective_turn.empty()) effective_turn = detail::GenerateSessionId();
  std::string cwd = snap.cwd;
  if (cwd.empty()) cwd = pipeline.WorkspaceRoot();
  pike::tools::HookCommonContext ctx{};
  ctx.session_id = std::string{history.session_id()};
  ctx.turn_id = std::move(effective_turn);
  ctx.cwd = std::move(cwd);
  if (!snap.session_locator.empty()) {
    ctx.session_locator = snap.session_locator;
  }
  ctx.model = settings.Effective().model;
  ctx.execution_policy = config.execution_policy.preset;
  return ctx;
}

void SessionCoordinator::Impl::PopulateCompactionHooks(
    CompactionRunSpec& spec, std::string_view turn_id) const {
  spec.hook_runner = hook_runner;
  spec.active_hooks = active_hooks;
  spec.hook_context = BuildHookCommonContext(turn_id);
  spec.hook_artifacts_dir = pipeline.ArtifactsDir();
}

void SessionCoordinator::Impl::SyncHooksToPipeline() {
  auto next_hooks = std::make_shared<pike::config::HooksConfig>();
  std::vector<std::string> extra_env_unset;
  if (current_resources.has_value()) {
    *next_hooks = current_resources->hooks;
    for (const auto& [name, ep] :
         current_resources->settings.merged.providers) {
      (void)name;
      if (!ep.api_key_env.empty()) extra_env_unset.push_back(ep.api_key_env);
    }
  } else {
    *next_hooks = std::move(owned->initial_hooks.config);
  }
  active_hooks = std::move(next_hooks);
  pipeline.SetHooksConfig(active_hooks);
  if (hook_runner) hook_runner->SetExtraEnvUnset(std::move(extra_env_unset));
}

void SessionCoordinator::Impl::ApplyResourceSnapshot(
    pike::config::ResourceSnapshot snapshot) {
  const auto weak = lifetime.Weak();
  if (const Status st =
          models.Providers().SetProject(snapshot.cwd, snapshot.trust.trusted);
      !st) {
    snapshot.diagnostics.push_back(
        {.severity = pike::config::DiagnosticSeverity::kError,
         .scope = "providers",
         .message = st.error().message});
  }
  if (!weak.Alive()) return;
  const SettingsDelta changed = settings.Apply(
      ConfigLoaded{.merged = snapshot.settings.merged,
                   .branch_has_thinking =
                       !history.RecordedSettings().thinking_level.empty()});
  pipeline.ReloadDefaultTools(snapshot.settings.merged.default_tools);
  const auto& resources = current_resources.emplace(std::move(snapshot));
  SyncHooksToPipeline();
  ++reload_generation;
  ReadResources projected = coord_detail::ProjectResources(
      resources, reload_generation, active_disabled_skills);
  coord_detail::SyncUnknownContextWindowDiagnostic(projected,
                                                   settings.Effective());
  Publish(ResourcesReloaded{.resources = std::move(projected)});
  if (weak.Alive()) {
    PublishSettings(changed);
  }
}

RetryPolicySource SessionCoordinator::Impl::LiveRetryPolicy() const {
  return [weak = lifetime.Weak()]() -> RetryPolicy {
    const Impl* self = weak.Get();
    if (self == nullptr) {
      return {.enabled = false};
    }
    const EffectiveSettings& now = self->settings.Effective();
    return {.enabled = now.auto_retry, .recovery = now.recovery};
  };
}

namespace coord_detail {
namespace {

// Carries the current values, not the ones at the time of the change: a
// subscriber may have changed a setting again since.
SessionSettingsChanged SettingsPatch(const SettingsDelta& changed,
                                     const EffectiveSettings& now) {
  SessionSettingsChanged patch;
  if (changed.provider) patch.provider = now.provider;
  if (changed.model) patch.model = now.model;
  if (changed.thinking) {
    patch.thinking_level = pike::ai::ThinkingLevelName(now.thinking);
  }
  if (changed.cache_retention) {
    patch.cache_retention = pike::ai::CacheRetentionName(now.cache_retention);
  }
  if (changed.prompt_cache_scope) {
    patch.prompt_cache_scope =
        pike::ai::PromptCacheScopeName(now.prompt_cache_scope);
  }
  if (changed.steering_mode) {
    patch.steering_mode = QueueModeName(now.steering_mode);
  }
  if (changed.follow_up_mode) {
    patch.follow_up_mode = QueueModeName(now.follow_up_mode);
  }
  if (changed.auto_compaction) {
    patch.auto_compaction_enabled = now.compaction.enabled;
  }
  if (changed.auto_retry) patch.auto_retry_enabled = now.auto_retry;
  return patch;
}

}  // namespace
}  // namespace coord_detail

void SessionCoordinator::Impl::PublishSettings(const SettingsDelta& changed) {
  const auto weak = lifetime.Weak();
  if (changed != SettingsDelta{}) {
    Publish(coord_detail::SettingsPatch(changed, settings.Effective()));
  }
  if (weak.Alive()) {
    PublishUnknownContextDiagnosticIfChanged();
  }
  if (weak.Alive()) {
    PublishTurnTelemetryIfChanged();
  }
}

Result<void> SessionCoordinator::Impl::ApplyAndPublish(
    const SettingsChange& change) {
  PublishSettings(settings.Apply(change));
  return Ok();
}

void SessionCoordinator::Impl::PublishMediaDiagnostics(
    const std::vector<pike::config::ResourceDiagnostic>& diagnostics) {
  if (diagnostics.empty()) {
    return;
  }
  ReadResources updated = broker.State().resources;
  std::erase_if(updated.diagnostics,
                [](const pike::config::ResourceDiagnostic& d) {
                  return d.scope == "media";
                });
  updated.diagnostics.insert(updated.diagnostics.end(), diagnostics.begin(),
                             diagnostics.end());
  if (updated.diagnostics != broker.State().resources.diagnostics) {
    Publish(ResourcesReloaded{.resources = std::move(updated)});
  }
}

std::optional<pike::ai::ProviderProtocol>
SessionCoordinator::Impl::ActiveProviderProtocol() const {
  const auto info = models.Catalog().ResolveModel(settings.Effective().model);
  std::string provider = settings.Effective().provider;
  if (info && !info->provider.empty()) {
    provider = info->provider;
  }
  if (provider.empty()) {
    return std::nullopt;
  }
  if (const auto st = models.Catalog().FindProvider(provider)) {
    return st->protocol;
  }
  return std::nullopt;
}

namespace {

struct LoadedAttachmentInput {
  std::string raw_bytes{};
  std::string filename{};
  std::string reference_label{};
};

Result<LoadedAttachmentInput> LoadAttachmentBytes(
    const pike::AttachmentInput& att, std::size_t idx,
    std::string_view session_cwd) {
  const bool has_path = att.path.has_value() && !att.path->empty();
  const bool has_data = att.data.has_value() && !att.data->empty();
  if (!has_path && !has_data) {
    return Fail(ErrorCode::kInvalidArgument,
                "attachment[" + std::to_string(idx) +
                    "] requires non-empty 'path' or 'data'");
  }
  if (has_path && has_data) {
    return Fail(ErrorCode::kInvalidArgument,
                "attachment[" + std::to_string(idx) +
                    "] cannot specify both 'path' and 'data'");
  }
  LoadedAttachmentInput out;
  out.filename = att.filename.value_or("");
  if (has_path) {
    std::string resolved_path = pike::config::ExpandTilde(*att.path);
    if (!resolved_path.empty() && resolved_path.front() != '/' &&
        !session_cwd.empty()) {
      if (auto res = pike::ResolvePathToCwd(resolved_path, session_cwd);
          res.has_value()) {
        resolved_path = std::move(*res);
      }
    }
    PIKE_ASSIGN_OR_RETURN(out.raw_bytes,
                          pike::ReadMediaFileBounded(
                              resolved_path, pike::kMaxPdfAttachmentBytes));
    if (out.filename.empty()) {
      out.filename = coord_detail::BasenameOfPath(resolved_path);
    }
    out.reference_label = std::move(resolved_path);
  } else {
    PIKE_ASSIGN_OR_RETURN(
        out.raw_bytes,
        pike::Base64Decode(coord_detail::StripDataUrlPrefix(*att.data)));
    if (out.filename.empty()) {
      out.filename = "attachment-" + std::to_string(idx + 1U);
    }
    out.reference_label = out.filename;
  }
  return out;
}

Result<std::string> ExpandInvokedSkillsList(
    std::span<const std::string> requested,
    std::span<const std::string> disabled_skills,
    const std::optional<pike::config::ResourceSnapshot>& current_resources,
    std::vector<std::string>& invoked_out) {
  std::string prefix;
  if (requested.empty()) {
    return prefix;
  }
  std::unordered_set<std::string_view> disabled_set(disabled_skills.begin(),
                                                    disabled_skills.end());
  std::unordered_set<std::string> seen_skills;
  seen_skills.reserve(requested.size());
  for (const std::string& raw_name : requested) {
    const std::string_view name = pike::TrimAscii(raw_name);
    if (name.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invoked_skills entries must be non-empty");
    }
    if (!seen_skills.emplace(name).second) {
      continue;
    }
    if (disabled_set.contains(name)) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Skill '" + std::string{name} + "' is disabled in this session");
    }
    if (!current_resources) {
      return Fail(ErrorCode::kNotFound,
                  "Unknown skill '" + std::string{name} + "'");
    }
    const auto it = std::ranges::find(current_resources->skills, name,
                                      &pike::config::Skill::name);
    if (it == current_resources->skills.end()) {
      return Fail(ErrorCode::kNotFound,
                  "Unknown skill '" + std::string{name} + "'");
    }
    PIKE_ASSIGN_OR_RETURN(const std::string block,
                          pike::config::ExpandSkillBlock(*it));
    if (!prefix.empty()) {
      prefix += "\n\n";
    }
    prefix += block;
    invoked_out.emplace_back(name);
  }
  return prefix;
}

std::string ExpandTemplateIfApplicable(
    const std::string& prompt,
    const std::optional<pike::config::ResourceSnapshot>& current_resources,
    std::optional<std::string>& template_name_out) {
  if (!current_resources || !prompt.starts_with('/')) {
    return prompt;
  }
  const std::size_t sp = prompt.find_first_of(" \t\r\n");
  const std::string_view cmd_name =
      sp == std::string_view::npos
          ? std::string_view{prompt}.substr(1U)
          : std::string_view{prompt}.substr(1U, sp - 1U);
  if (cmd_name.empty() ||
      pike::config::IsBuiltinHeadlessSlashCommand(cmd_name)) {
    return prompt;
  }
  const auto it =
      std::ranges::find(current_resources->prompt_templates, cmd_name,
                        &pike::config::PromptTemplate::name);
  if (it == current_resources->prompt_templates.end()) {
    return prompt;
  }
  template_name_out = std::string{cmd_name};
  return pike::config::ExpandPromptTemplate(
      prompt, current_resources->prompt_templates);
}

}  // namespace

Result<SessionCoordinator::Impl::PreparedPrompt>
SessionCoordinator::Impl::PreparePromptSubmission(const SubmitPrompt& command) {
  PreparedPrompt out;
  out.raw_text = command.prompt;

  PIKE_ASSIGN_OR_RETURN(
      std::string expanded_skills_prefix,
      ExpandInvokedSkillsList(command.invoked_skills, active_disabled_skills,
                              current_resources, out.invoked_skills));
  std::string body_text = ExpandTemplateIfApplicable(
      command.prompt, current_resources, out.template_name);

  std::string compiled_text;
  if (!expanded_skills_prefix.empty()) {
    compiled_text = std::move(expanded_skills_prefix);
    if (!body_text.empty()) {
      compiled_text += "\n\n";
      compiled_text += body_text;
    }
  } else {
    compiled_text = std::move(body_text);
  }

  if (!command.attachments.empty()) {
    if (command.attachments.size() > pike::kMaxAttachmentsPerTurn) {
      return Fail(ErrorCode::kInvalidArgument,
                  "attachments exceed limit of " +
                      std::to_string(pike::kMaxAttachmentsPerTurn) +
                      " per turn");
    }

    const auto model_info =
        models.Catalog().ResolveModel(settings.Effective().model);
    const bool known_modalities =
        model_info.has_value() && model_info->input_modalities_provenance !=
                                      pike::ai::MetadataProvenance::kUnknown;
    const bool has_text =
        pike::HasNonWhitespace(command.prompt) || !out.invoked_skills.empty();

    std::unordered_set<std::string> seen_sha256;
    seen_sha256.reserve(command.attachments.size());
    std::size_t total_image_bytes = 0U;

    for (std::size_t i = 0; i < command.attachments.size(); ++i) {
      PIKE_ASSIGN_OR_RETURN(
          LoadedAttachmentInput loaded,
          LoadAttachmentBytes(command.attachments[i], i, broker.State().cwd));
      const std::span<const std::uint8_t> byte_span{
          reinterpret_cast<const std::uint8_t*>(loaded.raw_bytes.data()),
          loaded.raw_bytes.size()};
      PIKE_ASSIGN_OR_RETURN(const pike::ValidatedMedia validated,
                            pike::ValidateMediaBytes(byte_span));

      if (!seen_sha256.insert(validated.sha256).second) {
        continue;
      }

      const bool is_pdf = (validated.mime_type == "application/pdf");
      if (!is_pdf) {
        if (total_image_bytes + loaded.raw_bytes.size() >
            pike::kMaxTotalImageBytesPerTurn) {
          return Fail(ErrorCode::kInvalidArgument,
                      "total image attachments exceed 80 MiB per-turn limit");
        }
        total_image_bytes += loaded.raw_bytes.size();
      }

      if (known_modalities) {
        const bool supported = is_pdf ? model_info->SupportsDocumentInput()
                                      : model_info->SupportsImageInput();
        if (!supported) {
          if (!has_text) {
            return Fail(ErrorCode::kInvalidArgument,
                        "Model '" + model_info->id + "' does not support " +
                            std::string{is_pdf ? "PDF document" : "image"} +
                            " input");
          }
          if (!compiled_text.empty() && !compiled_text.ends_with('\n')) {
            compiled_text.push_back('\n');
          }
          compiled_text += std::string{is_pdf ? "[PDF attachment: "
                                              : "[Image attachment: "} +
                           loaded.reference_label + "]";
          out.media_diagnostics.push_back(pike::config::ResourceDiagnostic{
              .severity = pike::config::DiagnosticSeverity::kWarning,
              .scope = "media",
              .path = loaded.reference_label,
              .message = "Active model '" + model_info->id +
                         "' does not support " +
                         std::string{is_pdf ? "document" : "image"} +
                         " input; stripped inline attachment '" +
                         loaded.filename + "' and retained path reference",
          });
          continue;
        }
      }

      PIKE_ASSIGN_OR_RETURN(pike::MediaRef ref,
                            media.Store(byte_span, std::move(loaded.filename)));
      out.attachments.push_back(std::move(ref));
    }
  }

  if (compiled_text != command.prompt) {
    out.expanded_text = std::move(compiled_text);
  }
  return out;
}

void SessionCoordinator::Impl::CancelInFlightMcpWork() {
  const auto weak = lifetime.Weak();
  pending_reconciles.clear();
  active_reconcile.Cancel();
  if (!weak.Alive()) {
    return;
  }
  active_reload.Cancel();
  if (!weak.Alive()) return;
  if (auto reply = std::exchange(reload_response, {})) {
    reply(Fail(ErrorCode::kCancelled, "resource reload cancelled"));
  }
  if (weak.Alive()) {
    active_mcp.Cancel();
  }
}

PrefixInput SessionCoordinator::Impl::BuildPrefixInput() const {
  PrefixInput input;
  const EffectiveSettings& now = settings.Effective();
  input.host_instructions = config.host_instructions;
  input.disabled_skills = active_disabled_skills;
  input.model_id = now.model;
  input.model_provider = now.provider;
  if (!now.model.empty()) {
    if (const auto info = models.Catalog().ResolveModel(now.model)) {
      if (!info->id.empty()) {
        input.model_id = info->id;
      }
      if (!info->name.empty()) {
        input.model_name = info->name;
      }
      if (!info->provider.empty()) {
        input.model_provider = info->provider;
      }
    }
  }
  input.tool_schemas = pipeline.ToolSchemas();
  input.active_tools = pipeline.ActiveToolNames();
  input.promoted_tools = pipeline.PromotedToolNames();
  input.codemode_section = pipeline.RenderCodemodeSection();
  input.mcp_servers_section = RenderMcpServersSection();
  input.mcp_reconnecting =
      mcp != nullptr && mcp->mcp_host.IsReplacingConnection();
  if (current_resources.has_value()) {
    const pike::config::ResourceSnapshot& res = *current_resources;
    input.structured = true;
    input.custom_prompt = res.system_prompt;
    input.append_system_prompt =
        coord_detail::JoinNonEmpty(res.append_system_prompt);
    input.cwd = res.cwd;
    input.context_files = res.context_files;
    input.discovered_skills = res.discovered_skills;
  } else {
    input.structured = false;
    input.opaque_prompt = config.system_prompt;
  }
  return input;
}

void SessionCoordinator::Impl::PublishUnknownContextDiagnosticIfChanged() {
  ReadResources updated = broker.State().resources;
  coord_detail::SyncUnknownContextWindowDiagnostic(updated,
                                                   settings.Effective());
  if (updated.diagnostics != broker.State().resources.diagnostics) {
    Publish(ResourcesReloaded{.resources = std::move(updated)});
  }
}

TurnTelemetryOptions SessionCoordinator::Impl::BuildTurnTelemetryOptions(
    std::optional<pike::ai::CacheRetention> retention_override) const {
  return coord_detail::ResolveTelemetryOptions(
      settings.Effective(), models,
      retention_override.has_value() ? retention_override
                                     : last_assistant_cache_retention);
}

void SessionCoordinator::Impl::PublishTurnTelemetryIfChanged(
    std::optional<std::string_view> preferred_turn_id) {
  const ReadModelBase& state = broker.State();
  const TurnTelemetryOptions opts = BuildTurnTelemetryOptions();
  std::optional<ContextOccupancy> next_occ =
      ComputeContextOccupancy(state, opts);
  std::optional<TurnTelemetry> next_tel;
  std::string target_turn_id;
  if (preferred_turn_id.has_value()) {
    target_turn_id.assign(*preferred_turn_id);
  } else if (state.turn_telemetry && !state.turn_telemetry->turn_id.empty()) {
    target_turn_id = state.turn_telemetry->turn_id;
  } else if (const auto latest =
                 coord_detail::LatestActiveLineageTurnId(state)) {
    target_turn_id = *latest;
  }
  if (!target_turn_id.empty()) {
    next_tel = ComputeTurnTelemetry(state, target_turn_id, opts);
  }
  if (next_occ != state.context_occupancy || next_tel != state.turn_telemetry) {
    Publish(TurnTelemetryUpdated{.context_occupancy = std::move(next_occ),
                                 .turn_telemetry = std::move(next_tel)});
  }
}

void SessionCoordinator::Impl::FinishReloadWithSnapshot(
    pike::config::ResourceSnapshot next) {
  if (!lifetime.Alive()) {
    return;
  }
  const auto weak = lifetime.Weak();
  if (!IsMcpEnabled()) {
    ApplyResourceSnapshot(std::move(next));
    if (Impl* live = weak.Get()) {
      live->MaybeStartNextQueuedPrompt();
    }
    return;
  }
  const std::uint64_t gen = active_reload.Begin();
  auto next_ptr =
      std::make_shared<pike::config::ResourceSnapshot>(std::move(next));
  auto cancel = mcp->HandleReload(
      next_ptr->trust.trusted,
      [weak, gen, next_ptr](pike::Result<std::size_t> mcp_res) {
        Impl* self = weak.Get();
        if (!self || !self->active_reload.IsCurrent(gen)) {
          return;
        }
        self->active_reload.Clear(gen);
        if (!mcp_res) {
          next_ptr->diagnostics.push_back(
              {.severity = pike::config::DiagnosticSeverity::kError,
               .scope = "mcp",
               .message = mcp_res.error().message});
        }
        self->ApplyResourceSnapshot(std::move(*next_ptr));
        self = weak.Get();
        if (self == nullptr) {
          return;
        }
        if (self->IsMcpEnabled()) {
          self->PublishMcpState(
              McpStateUpdated{.servers = self->SnapshotMcpServers()});
        }
        if (Impl* live = weak.Get()) {
          live->MaybeStartNextQueuedPrompt();
        }
      });
  if (weak.Alive() && active_reload.IsCurrent(gen) && cancel) {
    active_reload.AttachCancel(gen, std::move(cancel));
  }
}

// ---- Lifecycle ops ----------------------------------------------------------

void SessionCoordinator::Impl::PublishSessionReplaced(
    std::string reason, std::string forked_editor_text, bool launching) {
  interactions.CancelAll(InteractionCloseReason::kSessionClosed, true);
  pipeline.ClearSessionGrants();
  const auto weak = lifetime.Weak();
  const std::string previous_cwd = broker.State().cwd;
  cached_suffix_cwd.clear();
  cached_system_suffix.clear();
  last_assistant_cache_retention.reset();
  observation_masking_latched = false;
  SettingsDelta changed = settings.Apply(HistoryOpened{
      .recorded = history.RecordedSettings(), .launching = launching});
  // `SessionReplaced` carries these itself.
  changed.provider = changed.model = changed.thinking = false;
  prefix.SyncBranch(history.ActiveRecordRefs(), pipeline);
  auto next_lineage = coord_detail::ProjectLineage(history.LineageIds());
  auto next_records = coord_detail::ProjectRecords(history);
  ReadModelBase preview{.lineage = next_lineage, .records = next_records};
  const TurnTelemetryOptions tel_opts = BuildTurnTelemetryOptions();
  auto next_occ = ComputeContextOccupancy(preview, tel_opts);
  std::optional<TurnTelemetry> next_tel;
  if (const auto latest = coord_detail::LatestActiveLineageTurnId(preview)) {
    next_tel = ComputeTurnTelemetry(preview, *latest, tel_opts);
  }
  Publish(SessionReplaced{
      .reason = std::move(reason),
      .session_id = std::string{history.session_id()},
      .session_timestamp = history.header().timestamp,
      .session_locator = std::string{history.session_locator()},
      .session_dir = (owned && owned->store)
                         ? std::string{owned->store->session_dir()}
                         : std::string{},
      .cwd = std::string{history.cwd()},
      .parent_session = std::string{history.parent_session()},
      .session_name = history.SessionName(),
      .provider = settings.Effective().provider,
      .model = settings.Effective().model,
      .thinking_level = std::string{pike::ai::ThinkingLevelName(
          settings.Effective().thinking)},
      .persisted = owned && owned->store && owned->store->is_persisted(),
      .active_cursor = std::string{history.active_cursor()},
      .lineage = std::move(next_lineage),
      .records = std::move(next_records),
      .unsupported_record_count = history.unsupported_record_count(),
      .has_deferred_prefix = history.has_deferred_prefix(),
      .deferred_turn_ids = history.deferred_turn_ids(),
      .labels = coord_detail::ProjectLabels(history),
      .forked_editor_text = std::move(forked_editor_text),
      .context_occupancy = std::move(next_occ),
      .turn_telemetry = std::move(next_tel),
      .compaction_count = history.CompactionCount(),
  });
  if (weak.Alive()) {
    PublishSettings(changed);
  }
  if (!weak.Alive()) {
    return;
  }
  if (const std::string_view next_cwd = history.cwd();
      next_cwd != previous_cwd) {
    SyncRuntimeWorkspace(next_cwd);
    if (!next_cwd.empty() && (resource_loader || config.resources)) {
      auto opts =
          resource_loader ? resource_loader->options() : *config.resources;
      opts.cwd = std::string{next_cwd};
      if (config.resources) {
        config.resources->cwd = opts.cwd;
      }
      session_trust_override.reset();
      resource_loader =
          std::make_unique<pike::config::ResourceLoader>(std::move(opts));
      (void)SubmitReloadResources({});
    }
  }
}

Result<void> SessionCoordinator::Impl::EnsureFullHistoryLoaded() {
  if (!history.has_deferred_prefix()) {
    return Ok();
  }
  PIKE_TRY(history.HydrateFullHistory());
  Publish(SessionHistoryHydrated{
      .session_name = history.SessionName(),
      .active_cursor = std::string{history.active_cursor()},
      .lineage = coord_detail::ProjectLineage(history.LineageIds()),
      .records = coord_detail::ProjectRecords(history),
      .unsupported_record_count = history.unsupported_record_count(),
      .labels = coord_detail::ProjectLabels(history),
  });
  return Ok();
}

Result<SessionCoordinator::InjectHistoryResult>
SessionCoordinator::Impl::SubmitInjectHistory(
    const pike::session::InjectHistory& command) {
  if (broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (HasActiveWork()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot execute command while work is active");
  }
  if (!broker.State().queued_prompts.empty()) {
    return Fail(ErrorCode::kBusy,
                "cannot switch model while queued prompts are pending");
  }
  if (command.context.empty() && command.messages.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "inject_history requires non-empty 'context' or 'messages'");
  }
  for (const ContextHandoffMessage& msg : command.messages) {
    if (msg.role != "user" && msg.role != "assistant") {
      return Fail(ErrorCode::kInvalidArgument,
                  "inject_history message role must be 'user' or 'assistant'");
    }
  }

  std::optional<std::string> normalized_handoff_id;
  if (command.handoff_id.has_value() && !command.handoff_id->empty()) {
    normalized_handoff_id = *command.handoff_id;
    auto find_on_active_lineage =
        [&](std::string_view target_id) -> std::optional<std::string> {
      for (const HistoryEntry* entry : history.ActiveLineage()) {
        if (entry == nullptr || !entry->record) {
          continue;
        }
        const auto* h = std::get_if<ContextHandoffRecord>(entry->record.get());
        if (h != nullptr && h->handoff_id.has_value() &&
            *h->handoff_id == target_id) {
          return entry->id;
        }
      }
      return std::nullopt;
    };
    if (auto existing = find_on_active_lineage(*normalized_handoff_id);
        existing.has_value()) {
      return SessionCoordinator::InjectHistoryResult{
          .record_id = std::move(*existing),
          .deduplicated = true,
          .active_cursor = std::string{history.active_cursor()},
      };
    }
    if (history.has_deferred_prefix()) {
      const auto weak = lifetime.Weak();
      PIKE_TRY(EnsureFullHistoryLoaded());
      if (!weak.Alive()) {
        return Fail(ErrorCode::kInvalidArgument, "session is closed");
      }
      if (auto existing = find_on_active_lineage(*normalized_handoff_id);
          existing.has_value()) {
        return SessionCoordinator::InjectHistoryResult{
            .record_id = std::move(*existing),
            .deduplicated = true,
            .active_cursor = std::string{history.active_cursor()},
        };
      }
    }
  }

  const auto weak = lifetime.Weak();
  PIKE_ASSIGN_OR_RETURN(std::string record_id,
                        CommitRecord(ContextHandoffRecord{
                            .handoff_id = std::move(normalized_handoff_id),
                            .context = command.context,
                            .messages = command.messages,
                            .timestamp_ms = detail::NowMs(),
                        }));
  if (!weak.Alive()) {
    return SessionCoordinator::InjectHistoryResult{
        .record_id = record_id,
        .deduplicated = false,
        .active_cursor = record_id,
    };
  }
  return SessionCoordinator::InjectHistoryResult{
      .record_id = std::move(record_id),
      .deduplicated = false,
      .active_cursor = std::string{history.active_cursor()},
  };
}

Result<void> SessionCoordinator::Impl::SubmitNewSession(
    const NewSession& command) {
  const auto weak = lifetime.Weak();
  PIKE_ASSIGN_OR_RETURN(ConversationHistory next,
                        ConversationHistory::Create(
                            *owned->store, command.name, command.session_id,
                            command.parent_session, history.cwd()));
  if (!weak.Alive()) {
    return Ok();
  }
  owned->history = std::move(next);
  PublishSessionReplaced("new");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitResumeSession(
    const ResumeSession& command) {
  const auto weak = lifetime.Weak();
  if (command.session_path_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  if (!owned || !owned->store) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot resume persisted sessions on a detached history");
  }
  std::unique_ptr<JsonlSessionStore> previous_external;
  std::optional<ConversationHistory> loaded;
  if (!owned->store->is_persisted()) {
    PIKE_ASSIGN_OR_RETURN(
        loaded,
        ConversationHistory::Load(*owned->store, command.session_path_or_id));
  } else {
    PIKE_ASSIGN_OR_RETURN(
        ResolvedSessionPath resolved,
        ResolveSessionPath(command.session_path_or_id, history.cwd(),
                           owned->store->session_dir()));
    if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
      return Fail(
          ErrorCode::kNotFound,
          "session '" + command.session_path_or_id + "' does not exist");
    }
    pike::AdvisoryFileLock* same_lock =
        (history.is_persisted() && !history.session_locator().empty() &&
         detail::PathsEqual(resolved.path, history.session_locator()))
            ? &history.FileLock()
            : nullptr;
    PIKE_ASSIGN_OR_RETURN(
        loaded,
        owned->LoadHistory(resolved.path, &previous_external, same_lock));
  }
  if (!weak.Alive()) {
    return Ok();
  }
  owned->history = std::move(*loaded);
  PublishSessionReplaced("resume", {}, command.keep_launch_choices);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitForkSession(
    const ForkSession& command) {
  const auto weak = lifetime.Weak();
  PIKE_TRY(EnsureFullHistoryLoaded());
  if (!weak.Alive()) {
    return Ok();
  }
  std::string target_leaf_id;
  std::string forked_editor_text;
  if (!command.entry_id.empty()) {
    const HistoryEntry* selected = history.Find(command.entry_id);
    if (!selected) {
      return Fail(ErrorCode::kNotFound,
                  "entry '" + command.entry_id + "' not found for forking");
    }
    if (command.at_entry) {
      target_leaf_id = selected->id;
    } else {
      const auto* user = std::get_if<UserPromptRecord>(selected->record.get());
      if (!user) {
        return Fail(ErrorCode::kInvalidArgument,
                    "entry '" + command.entry_id +
                        "' is not a user message for before-entry forking");
      }
      target_leaf_id = selected->parent_id;
      forked_editor_text = user->text;
    }
  }
  if (!weak.Alive()) {
    return Ok();
  }
  if (command.entry_id.empty()) {
    target_leaf_id = std::string{history.active_cursor()};
  }
  const std::string prev_loc{history.session_locator().empty()
                                 ? history.session_id()
                                 : history.session_locator()};
  if (target_leaf_id.empty()) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory next,
                          ConversationHistory::Create(*owned->store, {}, {},
                                                      prev_loc, history.cwd()));
    owned->history = std::move(next);
  } else {
    std::vector<StoredRecord> branch_entries;
    for (const HistoryEntry* e : history.BranchLineage(target_leaf_id)) {
      if (e->record) {
        branch_entries.push_back({
            .id = e->id,
            .parent_id = e->parent_id,
            .timestamp = e->timestamp,
            .turn_id = e->turn_id,
            .record = *e->record,
        });
      }
    }
    PIKE_ASSIGN_OR_RETURN(std::string forked_ref,
                          owned->store->CreateBranchedSession(
                              history.header(), prev_loc, branch_entries,
                              history.ResolvedLabels()));
    PIKE_ASSIGN_OR_RETURN(ConversationHistory loaded,
                          ConversationHistory::Load(*owned->store, forked_ref));
    owned->history = std::move(loaded);
  }
  PublishSessionReplaced("fork", std::move(forked_editor_text));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitCloneSession(
    const CloneSession& /*command*/) {
  const auto weak = lifetime.Weak();
  PIKE_TRY(EnsureFullHistoryLoaded());
  if (!weak.Alive()) {
    return Ok();
  }
  if (!weak.Alive()) {
    return Ok();
  }
  const std::string prev_loc{history.session_locator().empty()
                                 ? history.session_id()
                                 : history.session_locator()};
  if (history.entries().empty()) {
    PIKE_ASSIGN_OR_RETURN(
        ConversationHistory next,
        ConversationHistory::Create(*owned->store, history.SessionName(), {},
                                    prev_loc, history.cwd()));
    owned->history = std::move(next);
  } else {
    const auto all = coord_detail::HistoryToStoredRecords(history);
    PIKE_ASSIGN_OR_RETURN(
        std::string cloned_ref,
        owned->store->CloneSession(history.header(), prev_loc, all,
                                   history.active_cursor()));
    PIKE_ASSIGN_OR_RETURN(ConversationHistory loaded,
                          ConversationHistory::Load(*owned->store, cloned_ref));
    owned->history = std::move(loaded);
  }
  PublishSessionReplaced("clone");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitImportSession(
    const ImportSession& command) {
  const auto weak = lifetime.Weak();
  if (command.input_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "import path must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(std::string imported_ref,
                        owned->store->ImportJsonlFile(command.input_path));
  PIKE_ASSIGN_OR_RETURN(ConversationHistory loaded,
                        ConversationHistory::Load(*owned->store, imported_ref));
  if (!weak.Alive()) {
    return Ok();
  }
  owned->history = std::move(loaded);
  PublishSessionReplaced("import");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitExportSession(
    const ExportSession& command) {
  const auto weak = lifetime.Weak();
  PIKE_TRY(EnsureFullHistoryLoaded());
  if (!weak.Alive()) {
    return Ok();
  }
  const std::string_view export_cwd =
      !history.cwd().empty() ? history.cwd()
                             : ((owned && owned->store) ? owned->store->cwd()
                                                        : std::string_view{});
  const auto records = coord_detail::HistoryToStoredRecords(history);
  PIKE_ASSIGN_OR_RETURN(std::string written,
                        JsonlSessionStore::ExportToJsonlFile(
                            history.header(), records, export_cwd,
                            command.output_path, history.session_locator()));
  Publish(SessionExported{.output_path = written});
  return Ok();
}

// ---- Command handlers -------------------------------------------------------

namespace {

std::optional<std::string> ParseSlashCommandArgs(std::string_view raw,
                                                 std::string_view prefix) {
  auto is_ws = [](char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
  };
  while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
  while (!raw.empty() && is_ws(raw.back())) raw.remove_suffix(1);
  if (!raw.starts_with(prefix)) return std::nullopt;
  if (raw.size() == prefix.size()) return std::string{};
  if (!is_ws(raw[prefix.size()])) return std::nullopt;
  raw.remove_prefix(prefix.size());
  while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
  return std::string{raw};
}

std::optional<ProjectTrustAction> ParseHeadlessTrustAction(
    std::string_view raw) {
  if (raw.empty() || raw == "approve" || raw == "trust") {
    return ProjectTrustAction::kTrust;
  }
  if (raw == "parent") return ProjectTrustAction::kTrustParent;
  if (raw == "session") return ProjectTrustAction::kTrustSessionOnly;
  if (raw == "deny" || raw == "untrust") return ProjectTrustAction::kUntrust;
  if (raw == "deny_session" || raw == "untrust_session") {
    return ProjectTrustAction::kUntrustSessionOnly;
  }
  if (raw == "clear") return ProjectTrustAction::kClear;
  return std::nullopt;
}

}  // namespace
Result<void> SessionCoordinator::Impl::AdmitOrEnqueuePrompt(
    const SubmitPrompt& command) {
  PIKE_ASSIGN_OR_RETURN(PreparedPrompt prepared,
                        PreparePromptSubmission(command));
  const auto weak = lifetime.Weak();
  if (!prepared.media_diagnostics.empty()) {
    PublishMediaDiagnostics(prepared.media_diagnostics);
    if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
      return Ok();
    }
  }
  if (HasActiveWork()) {
    return EnqueuePrompt(std::move(prepared), command.delivery);
  }
  const std::string turn_id = detail::GenerateSessionId();
  prompt_queue_held = false;
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = prepared.raw_text, .turn_id = turn_id});
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
    return Ok();
  }
  StartPromptRun(turn_id,
                 UserPromptRecord{
                     .text = std::move(prepared.raw_text),
                     .expanded_text = std::move(prepared.expanded_text),
                     .invoked_skills = std::move(prepared.invoked_skills),
                     .template_name = std::move(prepared.template_name),
                     .attachments = std::move(prepared.attachments),
                     .timestamp_ms = detail::NowMs(),
                 });
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitPromptRun(
    const SubmitPrompt& command) {
  if (command.reject_if_busy &&
      (HasActiveWork() || !broker.State().queued_prompts.empty())) {
    return Fail(ErrorCode::kBusy, "Prompt already in progress");
  }
  if (command.attachments.empty() && command.invoked_skills.empty()) {
    if (auto compact_instructions =
            ParseSlashCommandArgs(command.prompt, "/compact");
        compact_instructions.has_value()) {
      if (HasActiveWork()) {
        return Fail(ErrorCode::kBusy,
                    "Cannot run /compact while a run is active");
      }
      return SubmitCompact(
          CompactSession{.instructions = std::move(*compact_instructions)});
    }
    if (auto reload_args = ParseSlashCommandArgs(command.prompt, "/reload");
        reload_args.has_value()) {
      if (HasActiveWork()) {
        return Fail(ErrorCode::kBusy,
                    "Cannot run /reload while a run is active");
      }
      return SubmitReloadResources(ReloadResources{});
    }
    if (auto trust_args = ParseSlashCommandArgs(command.prompt, "/trust");
        trust_args.has_value()) {
      if (HasActiveWork()) {
        return Fail(ErrorCode::kBusy,
                    "Cannot run /trust while a run is active");
      }
      const auto action = ParseHeadlessTrustAction(*trust_args);
      if (!action.has_value()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "invalid /trust action '" + *trust_args +
                        "' (expected approve|parent|session|deny|deny_session|"
                        "clear)");
      }
      return SubmitSetProjectTrust(SetProjectTrust{.action = *action});
    }
  }
  return AdmitOrEnqueuePrompt(command);
}

Result<void> SessionCoordinator::Impl::SubmitSwitchModel(
    const SwitchModel& command,
    std::optional<pike::ai::ThinkingLevel> scoped_thinking) {
  if (command.model != settings.Effective().model &&
      !broker.State().queued_prompts.empty()) {
    return Fail(ErrorCode::kBusy,
                "cannot switch model while queued prompts are pending");
  }
  const auto catalog = models.Catalog();
  const auto previous_info = catalog.ResolveModel(settings.Effective().model);
  const auto selected_info = catalog.ResolveModel(command.model);
  if (previous_info && !selected_info) {
    return Fail(ErrorCode::kNotFound,
                "model '" + command.model +
                    "' has no resolvable metadata in the active model catalog");
  }
  PIKE_ASSIGN_OR_RETURN(auto model, catalog.PrepareModel(command.model));
  SessionSettings candidate = settings;
  const SettingsDelta changed =
      candidate.Apply(ModelSwitched{.model = command.model,
                                    .scoped_thinking = scoped_thinking,
                                    .thinking = command.thinking});
  std::vector<ConversationRecord> records;
  if (!history.entries().empty()) {
    records.emplace_back(
        ModelChangeRecord{.provider = candidate.Effective().provider,
                          .model_id = candidate.Effective().model});
    if (changed.thinking || command.thinking) {
      records.emplace_back(candidate.ThinkingRecord());
      candidate.MarkThinkingRecorded();
    }
  }
  return CommitSettings(std::move(candidate), changed, records,
                        std::move(model));
}

Result<void> SessionCoordinator::Impl::CommitSettings(
    SessionSettings candidate, const SettingsDelta& changed,
    std::span<const ConversationRecord> records,
    std::optional<pike::ai::ModelRuntime::CatalogView::PreparedModel> model) {
  const HistoryMark mark = MarkHistory();
  if (auto saved = history.AppendBatch(records); !saved) {
    // A thinking change can fail during a run. Stop any pending continuation
    // if the store could not establish the previous committed position.
    if (!history.CheckWritable()) (void)SubmitInterruptRun({});
    return std::unexpected(std::move(saved.error()));
  }
  if (model) models.Catalog().ActivateModel(std::move(*model));
  settings = std::move(candidate);
  broker.PublishBatch([&] {
    PublishSettings(changed);
    PublishRecordsSince(mark);
  });
  return Ok();
}

void SessionCoordinator::Impl::OnCatalogUpdated() {
  if (broker.State().status == SessionStatus::kClosed ||
      !history.CheckWritable()) {
    return;
  }
  const auto catalog = models.Catalog();
  const bool is_mock = models.Inference().IsMock();
  const auto available = catalog.AvailableModels();
  if (is_mock && available.empty()) {
    RefreshModelMetadata();
    return;
  }
  const auto resolved = !settings.Effective().model.empty()
                            ? catalog.ResolveModel(settings.Effective().model)
                            : std::nullopt;
  if ((resolved && coord_detail::IsProviderReadyForModel(
                       catalog, resolved->provider, is_mock)) ||
      HasActiveWork() || !broker.State().queued_prompts.empty()) {
    RefreshModelMetadata();
    return;
  }
  if (std::string fb =
          coord_detail::SelectFallbackModelKey(catalog, available, is_mock);
      !fb.empty()) {
    (void)SubmitSwitchModel({.model = std::move(fb)});
    return;
  }
  ClearActiveModel();
}

void SessionCoordinator::Impl::RefreshModelMetadata() {
  const std::string& model = settings.Effective().model;
  if (broker.State().status == SessionStatus::kClosed || model.empty()) {
    return;
  }
  const SettingsDelta changed = settings.Apply(CatalogRefreshed{});
  PublishSettings(changed);
}

void SessionCoordinator::Impl::ClearActiveModel() {
  if (broker.State().status == SessionStatus::kClosed) {
    return;
  }
  const SettingsDelta changed = settings.Apply(ModelCleared{});
  PublishSettings(changed);
}

Result<std::optional<SessionCoordinator::ModelCycleResult>>
SessionCoordinator::Impl::CycleModel(bool backward) {
  PIKE_TRY(history.CheckWritable());
  if (broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (HasActiveWork()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot execute command while work is active");
  }
  if (!broker.State().queued_prompts.empty()) {
    return Fail(ErrorCode::kBusy,
                "cannot switch model while queued prompts are pending");
  }
  const auto& snap = broker.State();
  const std::string_view active_id =
      !snap.model.empty() ? snap.model : settings.Effective().model;
  const auto plan = models.Catalog().PlanModelCycle(active_id, backward);
  if (!plan) {
    return std::optional<SessionCoordinator::ModelCycleResult>{std::nullopt};
  }
  const auto weak = lifetime.Weak();
  PIKE_TRY(
      SubmitSwitchModel({.model = plan->model_key}, plan->scoped_thinking));
  if (!weak.Alive()) {
    return Fail(ErrorCode::kCancelled, "session closed while switching models");
  }
  return std::optional<SessionCoordinator::ModelCycleResult>{
      {.model = plan->model,
       .thinking_level = settings.Effective().thinking,
       .is_scoped = plan->is_scoped}};
}

Result<std::optional<pike::ai::ThinkingLevel>>
SessionCoordinator::Impl::CycleThinkingLevel() {
  PIKE_TRY(history.CheckWritable());
  if (broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  const auto& snap = broker.State();
  const std::string_view active_id =
      !snap.model.empty() ? snap.model : settings.Effective().model;
  const auto next = models.Catalog().PlanThinkingCycle(
      active_id, settings.Effective().thinking);
  if (!next) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  PIKE_TRY(SubmitSetThinkingLevel({.level = *next}));
  return next;
}

Result<void> SessionCoordinator::Impl::SubmitSetThinkingLevel(
    const SetThinkingLevel& command) {
  if (history.entries().empty()) return ApplyAndPublish(command);
  SessionSettings candidate = settings;
  const SettingsDelta changed = candidate.Apply(command);
  const ConversationRecord record = candidate.ThinkingRecord();
  candidate.MarkThinkingRecorded();
  return CommitSettings(std::move(candidate), changed, {&record, 1});
}

pike::AsyncOp SessionCoordinator::Impl::StartMcpElicitation(
    pike::tools::McpElicitationRequest request,
    pike::tools::McpElicitationCallback on_complete) {
  if (!config.allow_interactions) {
    if (on_complete) {
      on_complete(pike::Fail(
          pike::ErrorCode::kPermissionDenied,
          "MCP elicitation is disabled in non-interactive sessions"));
    }
    return {};
  }
  if (broker.State().status == SessionStatus::kClosed) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kCancelled, "session closed"));
    }
    return {};
  }

  return interactions.StartMcpElicitation(std::move(request),
                                          std::move(on_complete));
}

InteractionQueue::Hooks SessionCoordinator::Impl::MakeInteractionHooks() {
  return InteractionQueue::Hooks{
      .publish =
          [this](ReadModelPatchPayload patch) { Publish(std::move(patch)); },
      .active_turn_id = [this]() { return broker.State().active_turn_id; },
      .interrupt_run = [this]() { (void)SubmitInterruptRun(InterruptRun{}); },
  };
}

Result<void> SessionCoordinator::Impl::SubmitSetExecutionPolicy(
    const SetExecutionPolicy& command) {
  const auto weak = lifetime.Weak();
  config.execution_policy = coord_detail::ResolveExecutionPolicyReadRoots(
      command.policy, broker.State().cwd);
  pipeline.SetExecutionPolicy(config.execution_policy);
  Publish(ExecutionPolicyChanged{.policy = config.execution_policy});
  if (!weak.Alive()) {
    return Ok();
  }
  interactions.ReevaluateOpenApproval();
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitResolveInteraction(
    const ResolveInteraction& command) {
  return interactions.Resolve(command);
}

namespace {

std::string FormatWorkspaceSystemSuffix(const std::string& cwd) {
  if (cwd.empty()) return {};
  constexpr std::size_t kMaxEntries = 24U;
  const WorkspaceSnapshot snap = InspectWorkspaceSnapshot(cwd, kMaxEntries);
  if (!snap.readable) {
    return "<cwd>\n" + cwd + "\n</cwd>";
  }
  std::string out =
      "<cwd>\n" + cwd + "\ngit_repo: " + (snap.is_git_repo ? "true" : "false");
  if (!snap.top_entries.empty()) {
    out += "\nentries: ";
    for (std::size_t i = 0U; i < snap.top_entries.size(); ++i) {
      if (i > 0U) out += ", ";
      out += snap.top_entries[i];
    }
    if (snap.entries_truncated) out += ", ...";
  }
  out += "\n</cwd>";
  return out;
}

}  // namespace

std::string SessionCoordinator::Impl::EffectiveWorkspaceSystemSuffix() {
  const std::string_view cwd = history.cwd();
  const std::string_view host_suffix =
      pike::TrimAscii(config.host_system_suffix);
  if (cwd.empty() && host_suffix.empty()) return {};
  if (cached_suffix_initialized && cached_suffix_cwd == cwd) {
    return cached_system_suffix;
  }
  cached_suffix_cwd.assign(cwd);
  std::string suffix = cwd.empty()
                           ? std::string{}
                           : FormatWorkspaceSystemSuffix(cached_suffix_cwd);
  if (!host_suffix.empty()) {
    if (!suffix.empty()) suffix += "\n\n";
    suffix.append(host_suffix);
  }
  cached_system_suffix = std::move(suffix);
  cached_suffix_initialized = true;
  return cached_system_suffix;
}

Result<void> SessionCoordinator::Impl::SubmitCompact(
    const CompactSession& command) {
  const auto weak = lifetime.Weak();
  Publish(CompactionStarted{
      .reason = "manual", .compaction_attempt = 1, .trigger = "manual"});
  if (!weak.Alive()) {
    return Ok();
  }
  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  (void)active_compact.Start(
      loop,
      [this, weak,
       instructions = command.instructions](pike::CancelToken token) mutable {
        PromptPrefixFallback fallback =
            PromptPrefix::MakeFallback(BuildPrefixInput());
        CompactionRunSpec spec{
            .reason = "manual",
            .provider = settings.Effective().provider,
            .model = settings.Effective().model,
            .system_prompt = std::move(fallback.system_prompt),
            .fallback_tools = std::move(fallback.tools),
            .custom_instructions = std::move(instructions),
            .loop = &loop,
            .retry_policy = LiveRetryPolicy(),
        };
        PopulateCompactionHooks(spec, /*turn_id=*/"");
        return RunCompactionCommit(
            settings.Effective().compaction, history, models.Inference(),
            std::move(spec), [weak]() { return weak.Alive(); },
            [this](const ConversationRecord& rec) -> pike::Status {
              PIKE_TRY(CommitRecord(rec));
              return pike::Ok();
            },
            [this](ReadModelPatchPayload payload) {
              Publish(std::move(payload));
            },
            std::move(token));
      },
      [weak, sync_result](Result<bool> outcome) {
        Impl* self = weak.Get();
        if (!self) {
          return;
        }
        *sync_result = outcome ? Result<void>{Ok()}
                               : Result<void>{std::unexpected(outcome.error())};
        self->MaybeStartNextQueuedPrompt();
      });
  if (!weak.Alive()) {
    return Ok();
  }
  // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
  // prove the synchronous completion callback populated the optional.
  const auto& sync = *sync_result;
  if (!sync.has_value()) {
    // The completion callback has not run yet (async op still in flight);
    // the submission itself succeeded.
    return Ok();
  }
  return sync->has_value() ? Ok() : std::unexpected(sync->error());
}

Result<void> SessionCoordinator::Impl::SubmitUserBash(
    const RunUserBash& command) {
  if (command.command.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "user bash command must not be empty");
  }
  const auto timeout = command.timeout_ms
                           ? std::chrono::milliseconds{*command.timeout_ms}
                           : config.user_bash_timeout;
  pike::ProcDriver::SpawnConfig spawn{
      .deadline = pike::EventLoop::Now() + timeout,
      .termination_grace = std::chrono::seconds{2},
      .env_unset = {"PIKE_SESSION_ID", "PIKE_SESSION_LOCATOR", "PIKE_MODEL",
                    "PIKE_REASONING_LEVEL", "PIKE_PROVIDER"},
  };
  if (!config.user_bash_working_directory.empty()) {
    std::error_code ec;
    const auto st =
        std::filesystem::status(config.user_bash_working_directory, ec);
    if (ec || st.type() != std::filesystem::file_type::directory) {
      return Fail(ErrorCode::kSubprocessFailed,
                  "user bash working directory '" +
                      config.user_bash_working_directory +
                      "' does not exist or is not a directory")
          .WithSysOrHttpCode(ec ? ec.value() : ENOTDIR);
    }
    spawn.working_directory = config.user_bash_working_directory;
  }
  const auto weak = lifetime.Weak();
  const std::uint64_t gen = active_user_bash.Begin();
  const bool exclude = command.exclude_from_context;
  auto spawned = user_bash_procs.Spawn(
      {"/bin/sh", "-c", command.command}, std::move(spawn),
      [weak, gen, req_id = command.request_id](pike::ProcDriver::Stream stream,
                                               std::string_view data) {
        if (Impl* self = weak.Get();
            self && self->active_user_bash.IsCurrent(gen) && !data.empty()) {
          self->Publish(UserBashOutputDelta{
              .request_id = req_id,
              .stream = stream == pike::ProcDriver::Stream::kStderr
                            ? ReadToolStream::kStderr
                            : ReadToolStream::kStdout,
              .text = std::string{data}});
        }
      },
      [weak, gen, cmd = command.command, exclude, req_id = command.request_id](
          pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        Impl* self = weak.Get();
        if (!self || !self->active_user_bash.IsCurrent(gen)) {
          return;
        }
        self->active_user_bash.Clear(gen);
        const bool cancelled =
            outcome.reason == pike::ProcDriver::ExitReason::kCancelled;
        const bool exited =
            outcome.reason == pike::ProcDriver::ExitReason::kExited;
        Impl::FinalizeUserBash(
            weak,
            {.command = cmd,
             .output = coord_detail::UserBashOutput(outcome),
             .exit_code =
                 exited ? std::optional{outcome.exit_code} : std::nullopt,
             .success = exited && outcome.exit_code == 0,
             .cancelled = cancelled,
             .truncated = outcome.stdout_truncated || outcome.stderr_truncated,
             .exclude_from_context = exclude,
             .timestamp_ms = detail::NowMs(),
             .signal = outcome.reason == pike::ProcDriver::ExitReason::kSignaled
                           ? std::optional{outcome.term_signal}
                           : std::nullopt,
             .incomplete_output =
                 outcome.orphaned_pipe ? std::optional{true} : std::nullopt,
             .execution_stop = coord_detail::UserBashStop(outcome.reason)},
            req_id);
      });
  if (!spawned) {
    active_user_bash.Clear(gen);
    return std::unexpected(spawned.error());
  }
  if (!weak.Alive()) {
    return Ok();
  }
  if (active_user_bash.IsCurrent(gen)) {
    active_user_bash.AttachCancel(
        gen, [weak, op = *spawned, cmd = command.command, exclude,
              req_id = command.request_id]() {
          Impl* self = weak.Get();
          if (!self) {
            return;
          }
          (void)self->user_bash_procs.Cancel(op);
          Impl::FinalizeUserBash(
              weak,
              {.command = cmd,
               .output = "Operation aborted. Output may be incomplete",
               .exit_code = std::nullopt,
               .success = false,
               .cancelled = true,
               .exclude_from_context = exclude,
               .timestamp_ms = detail::NowMs(),
               .incomplete_output = true},
              req_id);
        });
    Publish(UserBashStarted{.request_id = command.request_id,
                            .command = command.command,
                            .exclude_from_context = exclude});
  }
  return Ok();
}

void SessionCoordinator::Impl::AbortBranchSummary() {
  if (!active_branch_summary.Active()) {
    return;
  }
  const auto weak = lifetime.Weak();
  active_branch_summary.Cancel();
  if (weak.Alive()) {
    Publish(BranchSummaryFinished{.success = false, .aborted = true});
  }
}

bool SessionCoordinator::Impl::HasActiveWork() const noexcept {
  return broker.State().status == SessionStatus::kRunning ||
         active_user_bash.Active() || active_compact.Active() ||
         active_branch_summary.Active() || active_reload.Active() ||
         active_mcp.Active();
}

Result<void> SessionCoordinator::Impl::SubmitInterruptRun(
    const InterruptRun& command) {
  const auto weak = lifetime.Weak();
  prompt_queue_held = true;
  if (command.clear_user_queue) {
    ClearAllQueuedPrompts(/*cancel_hook_wait=*/false);
    if (!weak.Alive()) {
      return Ok();
    }
  }
  active_user_bash.Cancel();
  if (!weak.Alive()) {
    return Ok();
  }
  active_compact.Cancel();
  if (!weak.Alive()) {
    return Ok();
  }
  AbortBranchSummary();
  if (!weak.Alive()) {
    return Ok();
  }
  CancelInFlightMcpWork();
  if (!weak.Alive()) {
    return Ok();
  }
  if (broker.State().status == SessionStatus::kRunning) {
    Publish(InterruptRequested{});
    if (!weak.Alive()) {
      return Ok();
    }
    CancelActiveRun();
    if (!weak.Alive()) {
      return Ok();
    }
    (void)pipeline.CancelActive();
    if (!weak.Alive()) {
      return Ok();
    }
  }
  interactions.CancelAll(InteractionCloseReason::kInterrupted, true);
  return Ok();
}

Result<void> SessionCoordinator::Impl::CompleteSwitchBranch(
    const std::string& target_id, const std::string& previous_leaf,
    std::string summary, std::optional<pike::ai::TokenUsage> usage,
    std::string details_json) {
  if (!broker.State().queued_prompts.empty()) {
    return Fail(ErrorCode::kBusy,
                "cannot switch branch while queued prompts are pending");
  }
  const std::string previous_cursor{history.active_cursor()};
  const HistoryMark mark = MarkHistory();
  if (target_id.empty()) {
    history.ResetCursor();
  } else {
    PIKE_TRY(history.Fork(target_id));
  }
  std::vector<ConversationRecord> records;
  if (!history.entries().empty()) {
    records.emplace_back(BranchHeadRecord{
        .target_id = target_id.empty() ? std::nullopt
                                       : std::optional<std::string>{target_id},
    });
  }
  if (!summary.empty()) {
    const bool from_model = usage.has_value();
    records.emplace_back(BranchSummaryRecord{
        .summary = std::move(summary),
        .source_branch_id = std::string{history.session_id()},
        .source_record_id = previous_leaf.empty() ? "root" : previous_leaf,
        .details_json = std::move(details_json),
        .usage = std::move(usage),
        .provider = from_model ? settings.Effective().provider : std::string{},
        .model = from_model ? settings.Effective().model : std::string{},
    });
  }
  if (const auto appended = history.AppendBatch(records); !appended) {
    // Stay on the old branch, which all other state still describes.
    PIKE_TRY(history.MoveCursor(previous_cursor));
    return std::unexpected(appended.error());
  }
  SettingsDelta changed =
      settings.Apply(BranchEntered{.recorded = history.RecordedSettings()});
  // `BranchSwitched` carries these itself.
  changed.provider = changed.model = changed.thinking = false;
  prefix.SyncBranch(history.ActiveRecordRefs(), pipeline);
  broker.PublishBatch([&] {
    PublishRecordsSince(mark);
    auto next_lineage = coord_detail::ProjectLineage(history.LineageIds());
    Publish(BranchSwitched{
        .active_cursor = std::string{history.active_cursor()},
        .lineage = std::move(next_lineage),
        .session_name = history.SessionName(),
        .provider = settings.Effective().provider,
        .model = settings.Effective().model,
        .thinking_level = std::string{pike::ai::ThinkingLevelName(
            settings.Effective().thinking)},
        .compaction_count = history.CompactionCount(),
    });
    last_assistant_cache_retention.reset();
    observation_masking_latched = false;
    const auto branch_turn =
        coord_detail::LatestActiveLineageTurnId(broker.State());
    PublishTurnTelemetryIfChanged(
        branch_turn ? std::optional<std::string_view>{*branch_turn}
                    : std::optional<std::string_view>{""});
    PublishSettings(changed);
  });
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchBranch(
    const SwitchBranch& value) {
  if (!broker.State().queued_prompts.empty()) {
    return Fail(ErrorCode::kBusy,
                "cannot switch branch while queued prompts are pending");
  }
  const auto weak = lifetime.Weak();
  PIKE_TRY(EnsureFullHistoryLoaded());
  if (!weak.Alive()) {
    return Ok();
  }
  PIKE_ASSIGN_OR_RETURN(
      std::string resolved_target_id,
      coord_detail::ResolveSwitchBranchTarget(history, value));
  const std::string previous_leaf{history.active_cursor()};

  if (!value.generate_summary || !value.summary.empty()) {
    return CompleteSwitchBranch(resolved_target_id, previous_leaf,
                                value.summary, std::nullopt);
  }
  Publish(BranchSummaryStarted{});
  if (!weak.Alive()) {
    return Ok();
  }
  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  BranchSummaryRequest req{
      .model = settings.Effective().model,
      .old_leaf_id = previous_leaf,
      .target_id = resolved_target_id,
      .custom_instructions = value.summary_instructions,
      .reserve_tokens =
          broker.State().resources.settings.tui.branch_summary.reserve_tokens,
      .loop = &loop,
      .retry_policy = LiveRetryPolicy(),
  };
  (void)active_branch_summary.Start(
      loop,
      [this, req = std::move(req)](pike::CancelToken token) mutable {
        return ContextCompaction{settings.Effective().compaction}
            .SummarizeBranch(history, models.Inference(), std::move(req),
                             std::move(token));
      },
      [weak, sync_result, target_id = std::move(resolved_target_id),
       previous_leaf](
          Result<std::optional<BranchSummaryResult>> outcome) mutable {
        Impl* self = weak.Get();
        if (!self) {
          return;
        }
        auto finish = [&](Result<void> done,
                          std::optional<UsageRecord> usage = std::nullopt) {
          const bool aborted =
              !done && done.error().code == ErrorCode::kCancelled;
          if (!done && !aborted) {
            self->last_run_error = done.error();
          }
          BranchSummaryFinished finished{.success = done.has_value(),
                                         .aborted = aborted};
          if (!done && !aborted) {
            finished.error_code = std::string{ErrorCodeName(done.error().code)};
            finished.error_message = done.error().message;
          }
          if (!done) finished.uncommitted_usage = std::move(usage);
          *sync_result = std::move(done);
          self->Publish(std::move(finished));
          if (Impl* live = weak.Get()) {
            live->MaybeStartNextQueuedPrompt();
          }
        };
        if (!outcome) {
          finish(std::unexpected(std::move(outcome.error())));
          return;
        }
        std::optional<UsageRecord> usage;
        if (*outcome && (*outcome)->usage) {
          usage = UsageRecord{.kind = "branch_summary",
                              .provider = self->settings.Effective().provider,
                              .model = self->settings.Effective().model,
                              .usage = *(*outcome)->usage};
        }
        auto done_res =
            *outcome
                ? self->CompleteSwitchBranch(
                      target_id, previous_leaf, std::move((*outcome)->summary),
                      std::move((*outcome)->usage),
                      std::move((*outcome)->details_json))
                : self->CompleteSwitchBranch(target_id, previous_leaf, {},
                                             std::nullopt);
        self = weak.Get();
        if (self == nullptr) {
          return;
        }
        finish(std::move(done_res), std::move(usage));
      });
  if (!weak.Alive()) {
    return Ok();
  }
  // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
  // prove the synchronous completion callback populated the optional.
  const auto& sync = *sync_result;
  if (!sync.has_value()) {
    // The completion callback has not run yet (async op still in flight);
    // the submission itself succeeded.
    return Ok();
  }
  return sync->has_value() ? Ok() : std::unexpected(sync->error());
}

Result<void> SessionCoordinator::Impl::SubmitSetProjectTrust(
    const SetProjectTrust& command) {
  EnsureResourceLoader();
  const std::string cwd = pike::config::ResolvePath(
      !resource_loader->options().cwd.empty() ? resource_loader->options().cwd
                                              : broker.State().cwd);
  PIKE_ASSIGN_OR_RETURN(
      std::string config_dir,
      pike::config::ResolveConfigDir(resource_loader->options().config_dir));
  const pike::config::ProjectTrustStore store{config_dir};
  auto clear_overrides = [&]() {
    resource_loader->ClearCliTrustOverride();
    resource_loader->SetSessionTrustOverride(std::nullopt);
    session_trust_override.reset();
  };
  switch (command.action) {
    case ProjectTrustAction::kTrust:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kTrusted));
      clear_overrides();
      break;
    case ProjectTrustAction::kTrustParent:
      if (const auto parent = pike::config::GetProjectTrustParentPath(cwd)) {
        PIKE_TRY(store.SetMany({
            {.path = *parent,
             .decision = pike::config::TrustDecision::kTrusted},
            {.path = cwd, .decision = pike::config::TrustDecision::kUndecided},
        }));
      } else {
        PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kTrusted));
      }
      clear_overrides();
      break;
    case ProjectTrustAction::kTrustSessionOnly:
      resource_loader->SetSessionTrustOverride(true);
      session_trust_override = true;
      break;
    case ProjectTrustAction::kUntrust:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kUntrusted));
      clear_overrides();
      break;
    case ProjectTrustAction::kUntrustSessionOnly:
      resource_loader->SetSessionTrustOverride(false);
      session_trust_override = false;
      break;
    case ProjectTrustAction::kClear:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kUndecided));
      clear_overrides();
      break;
  }
  if (command.action == ProjectTrustAction::kUntrust ||
      command.action == ProjectTrustAction::kUntrustSessionOnly ||
      command.action == ProjectTrustAction::kClear) {
    WithdrawProjectHooks();
  }
  return SubmitReloadResources({});
}

void SessionCoordinator::Impl::WithdrawProjectHooks() {
  if (!active_hooks) return;
  auto retained = std::make_shared<pike::config::HooksConfig>(*active_hooks);
  for (const auto& slot : pike::config::HookEventSlots()) {
    std::erase_if(retained.get()->*slot.member, [](const auto& def) {
      return def.source == pike::config::HookSource::kProject;
    });
  }
  active_hooks = std::move(retained);
  pipeline.SetHooksConfig(active_hooks);
}

Result<void> SessionCoordinator::Impl::SubmitReloadResources(
    const ReloadResources& command) {
  const auto weak = lifetime.Weak();
  CancelInFlightMcpWork();
  if (!weak.Alive())
    return Fail(ErrorCode::kCancelled, "session closed during reload");
  EnsureResourceLoader();
  if (config.offload_pool != nullptr && !config.offload_pool->IsInline()) {
    auto opts = resource_loader->options();
    reload_response = command.on_validated;
    (void)active_reload.Start(
        loop,
        [this, opts = std::move(opts)](pike::CancelToken token) mutable {
          return coord_detail::RunOffloadedResourceReload(
              *config.offload_pool, std::move(opts), session_trust_override,
              std::move(token));
        },
        [weak](pike::Result<coord_detail::ReloadCandidate> candidate) {
          Impl* self = weak.Get();
          if (!self) {
            return;
          }
          auto reply = std::exchange(self->reload_response, {});
          if (candidate && !candidate->trusted) self->WithdrawProjectHooks();
          auto loaded = candidate
                            ? std::move(candidate->snapshot)
                            : pike::Result<pike::config::ResourceSnapshot>{
                                  std::unexpected(candidate.error())};
          if (loaded) {
            if (auto status = self->ValidateHookSelections(loaded->hooks);
                !status)
              loaded = std::unexpected(status.error());
          }
          if (loaded) {
            if (auto status = pike::tools::HookRunner::Prepare(loaded->hooks);
                !status) {
              loaded = std::unexpected(status.error());
            }
          }
          if (!loaded) {
            if (reply) reply(std::unexpected(loaded.error()));
            if (!weak.Alive()) return;
            if (loaded.error().code != ErrorCode::kCancelled) {
              self->last_run_error = loaded.error();
              auto resources = self->broker.State().resources;
              std::erase_if(resources.diagnostics,
                            [](const auto& d) { return d.scope == "reload"; });
              resources.diagnostics.push_back(
                  {.severity = pike::config::DiagnosticSeverity::kError,
                   .scope = "reload",
                   .message = loaded.error().message});
              self->Publish(
                  ResourcesReloaded{.resources = std::move(resources)});
              if (!weak.Alive()) return;
            }
            self->MaybeStartNextQueuedPrompt();
            return;
          }
          self->FinishReloadWithSnapshot(std::move(*loaded));
          if (reply) reply(Ok());
        });
    return Ok();
  }
  bool trusted = false;
  auto loaded = resource_loader->Reload(&trusted);
  if (!trusted) WithdrawProjectHooks();
  PIKE_ASSIGN_OR_RETURN(auto next, std::move(loaded));
  PIKE_TRY(ValidateHookSelections(next.hooks));
  PIKE_TRY(pike::tools::HookRunner::Prepare(next.hooks));
  auto reply = command.on_validated;
  FinishReloadWithSnapshot(std::move(next));
  if (reply) reply(Ok());
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetDisabledSkills(
    const SetDisabledSkills& command) {
  const std::vector<std::string> next_disabled =
      pike::config::NormalizeSkillNames(command.disabled_skills);
  if (next_disabled == active_disabled_skills) {
    return Ok();
  }

  active_disabled_skills = next_disabled;
  if (config.resources.has_value()) {
    config.resources->disabled_skills = active_disabled_skills;
  }
  if (resource_loader) {
    resource_loader->SetDisabledSkills(active_disabled_skills);
  }

  if (current_resources.has_value()) {
    pike::config::ResourceSnapshot& res = *current_resources;
    res.skills = pike::config::EnabledSkills(res.discovered_skills,
                                             active_disabled_skills);
    auto reg = pike::config::BuildSlashCommandRegistry(res.prompt_templates,
                                                       res.skills);
    res.slash_commands = std::move(reg.commands);
    std::erase_if(res.diagnostics,
                  [](const pike::config::ResourceDiagnostic& d) {
                    return d.scope == "command";
                  });
    res.diagnostics.insert(res.diagnostics.end(), reg.diagnostics.begin(),
                           reg.diagnostics.end());
    ReadResources projected = coord_detail::ProjectResources(
        res, reload_generation, active_disabled_skills);
    coord_detail::SyncUnknownContextWindowDiagnostic(projected,
                                                     settings.Effective());
    Publish(ResourcesReloaded{.resources = std::move(projected)});
  } else {
    ReadResources updated = broker.State().resources;
    updated.disabled_skills = active_disabled_skills;
    Publish(ResourcesReloaded{.resources = std::move(updated)});
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitManageMcp(
    const ManageMcp& command) {
  if (command.action == McpAction::kStatus) {
    auto servers =
        IsMcpEnabled() ? SnapshotMcpServers() : broker.State().mcp_servers;
    std::string msg = "no MCP servers configured";
    if (!servers.empty()) {
      const std::size_t connected = static_cast<std::size_t>(
          std::count_if(servers.begin(), servers.end(), [](const auto& s) {
            return s.state == pike::tools::McpServerState::kConnected;
          }));
      msg = "MCP: " + std::to_string(connected) + "/" +
            std::to_string(servers.size()) + " connected";
    }
    PublishMcpState(McpStateUpdated{.servers = std::move(servers),
                                    .status_message = std::move(msg)});
    return Ok();
  }
  if (!IsMcpEnabled()) {
    return Fail(ErrorCode::kInvalidArgument, "MCP is disabled");
  }
  const std::uint64_t gen = active_mcp.Begin();
  const auto weak = lifetime.Weak();
  auto cancel =
      mcp->HandleManage(command, [weak, gen](pike::Result<std::string> res) {
        Impl* self = weak.Get();
        if (!self || !self->active_mcp.IsCurrent(gen)) {
          return;
        }
        self->active_mcp.Clear(gen);
        self->PublishMcpState(McpStateUpdated{
            .servers = self->SnapshotMcpServers(),
            .status_message = res ? *res : pike::FormatError(res.error()),
        });
        if (Impl* live = weak.Get()) {
          live->MaybeStartNextQueuedPrompt();
        }
      });
  if (weak.Alive() && active_mcp.IsCurrent(gen) && cancel) {
    active_mcp.AttachCancel(gen, std::move(cancel));
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitReconcileMcpServers(
    const ReconcileMcpServers& command) {
  if (!IsMcpEnabled()) {
    return Fail(ErrorCode::kInvalidArgument, "MCP is disabled");
  }
  if (active_reconcile.Active()) {
    pending_reconciles.push_back(command);
    return Ok();
  }
  pending_reconciles.push_back(command);
  StartNextReconcile();
  return Ok();
}

void SessionCoordinator::Impl::StartNextReconcile() {
  if (active_reconcile.Active() || pending_reconciles.empty() ||
      !IsMcpEnabled() || broker.State().status == SessionStatus::kClosed) {
    return;
  }
  ReconcileMcpServers next = std::move(pending_reconciles.front());
  pending_reconciles.pop_front();
  const std::uint64_t gen = active_reconcile.Begin();
  const auto weak = lifetime.Weak();
  auto cancel = mcp->HandleReconcile(next, [weak, gen](pike::Status res) {
    Impl* self = weak.Get();
    if (!self || !self->active_reconcile.IsCurrent(gen)) {
      return;
    }
    self->active_reconcile.Clear(gen);
    auto servers = self->SnapshotMcpServers();
    std::string status_msg = res ? coord_detail::FormatMcpStartupStatus(servers)
                                 : pike::FormatError(res.error());
    self->PublishMcpState(
        McpStateUpdated{.servers = std::move(servers),
                        .status_message = std::move(status_msg)});
    if (Impl* live = weak.Get()) {
      live->StartNextReconcile();
    }
  });
  if (weak.Alive() && active_reconcile.IsCurrent(gen) && cancel) {
    active_reconcile.AttachCancel(gen, std::move(cancel));
  } else if (cancel) {
    cancel();
  }
}

Result<void> SessionCoordinator::Impl::SubmitUpdateUserSettings(
    const UpdateUserSettings& command) {
  std::string config_dir;
  if (current_resources && !current_resources->config_dir.empty()) {
    config_dir = current_resources->config_dir;
  } else {
    EnsureResourceLoader();
    PIKE_ASSIGN_OR_RETURN(
        config_dir,
        pike::config::ResolveConfigDir(resource_loader->options().config_dir));
  }
  if (config_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "config directory is not configured");
  }
  PIKE_TRY(pike::config::UpdateUserSettings(config_dir, command.patch));
  UserSettingsSaved saved{.patch = command.patch};
  if (current_resources) {
    current_resources->settings = pike::config::ApplyUserSettingsPatch(
        current_resources->settings, command.patch);
    saved.merged = current_resources->settings.merged;
  }
  SessionSettingsChanged ev =
      coord_detail::SettingsPatch(settings.Apply(saved), settings.Effective());
  ev.user_settings = saved.merged
                         ? std::move(*saved.merged)
                         : pike::config::LoadSettings(history.cwd(), config_dir,
                                                      /*project_trusted=*/false)
                               .merged;
  const auto weak = lifetime.Weak();
  Publish(std::move(ev));
  if (weak.Alive()) {
    PublishSettings({});
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::Submit(const SessionCommand& command) {
  const auto admission = coord_detail::AdmissionFor(command);
  if (admission != coord_detail::CommandAdmission::kAlways &&
      !std::holds_alternative<CloseSession>(command) &&
      !std::holds_alternative<ExportSession>(command)) {
    PIKE_TRY(history.CheckWritable());
  }
  if (admission != coord_detail::CommandAdmission::kAlways &&
      broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (admission == coord_detail::CommandAdmission::kIdleOnly &&
      HasActiveWork()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot execute command while work is active");
  }
  return std::visit(
      pike::Overloaded{
          [&](const SubmitPrompt& c) { return SubmitPromptRun(c); },
          [&](const InterruptRun& c) { return SubmitInterruptRun(c); },
          [&](const ResumeRun& c) { return SubmitResumeRun(c); },
          [&](const SwitchBranch& c) { return SubmitSwitchBranch(c); },
          [&](const RunUserBash& c) { return SubmitUserBash(c); },
          [&](const AbortUserBash&) -> Result<void> {
            active_user_bash.Cancel();
            return Ok();
          },
          [&](const SwitchModel& c) { return SubmitSwitchModel(c); },
          [&](const SetThinkingLevel& c) { return SubmitSetThinkingLevel(c); },
          [&](const SetCachePolicy& c) { return ApplyAndPublish(c); },
          [&](const SetExecutionPolicy& c) {
            return SubmitSetExecutionPolicy(c);
          },
          [&](const ResolveInteraction& c) {
            return SubmitResolveInteraction(c);
          },
          [&](const CompactSession& c) { return SubmitCompact(c); },
          [&](const SetAutoCompaction& c) { return ApplyAndPublish(c); },
          [&](const SetQueueMode& c) { return ApplyAndPublish(c); },
          [&](const SetAutoRetry& c) { return ApplyAndPublish(c); },
          [&](const AbortRetry&) -> Result<void> {
            AbortActiveRetry();
            return Ok();
          },
          [&](const ClearQueuedPrompts&) -> Result<void> {
            ClearAllQueuedPrompts();
            return Ok();
          },
          [&](const AppendBranchSummary& c) -> Result<void> {
            PIKE_TRY(CommitRecord(BranchSummaryRecord{
                .summary = c.summary,
                .source_branch_id = c.source_branch_id.empty()
                                        ? std::string{history.session_id()}
                                        : c.source_branch_id,
                .source_record_id = c.source_record_id.empty()
                                        ? std::string{history.active_cursor()}
                                        : c.source_record_id,
            }));
            return Ok();
          },
          [&](const NewSession& c) { return SubmitNewSession(c); },
          [&](const ResumeSession& c) { return SubmitResumeSession(c); },
          [&](const SetSessionName& c) -> Result<void> {
            PIKE_TRY(CommitRecord(SessionInfoRecord{.name = c.name}));
            return Ok();
          },
          [&](const SetEntryLabel& c) -> Result<void> {
            const auto weak = lifetime.Weak();
            if (history.Find(c.target_id) == nullptr &&
                history.has_deferred_prefix()) {
              PIKE_TRY(EnsureFullHistoryLoaded());
              if (!weak.Alive()) {
                return Ok();
              }
            }
            if (history.Find(c.target_id) == nullptr) {
              return Fail(ErrorCode::kNotFound,
                          "entry '" + c.target_id + "' not found");
            }
            PIKE_TRY(CommitRecord(
                LabelRecord{.target_id = c.target_id, .label = c.label}));
            return Ok();
          },
          [&](const ForkSession& c) { return SubmitForkSession(c); },
          [&](const CloneSession& c) { return SubmitCloneSession(c); },
          [&](const ImportSession& c) { return SubmitImportSession(c); },
          [&](const ExportSession& c) { return SubmitExportSession(c); },
          [&](const SetProjectTrust& c) { return SubmitSetProjectTrust(c); },
          [&](const ReloadResources& c) { return SubmitReloadResources(c); },
          [&](const SetDisabledSkills& c) {
            return SubmitSetDisabledSkills(c);
          },
          [&](const ManageMcp& c) { return SubmitManageMcp(c); },
          [&](const ReconcileMcpServers& c) {
            return SubmitReconcileMcpServers(c);
          },
          [&](const UpdateUserSettings& c) {
            return SubmitUpdateUserSettings(c);
          },
          [&](const pike::session::InjectHistory& c) -> Result<void> {
            PIKE_TRY(SubmitInjectHistory(c));
            return Ok();
          },
          [&](const CloseSession&) -> Result<void> {
            const auto weak = lifetime.Weak();
            interactions.CancelAll(InteractionCloseReason::kSessionClosed,
                                   true);
            if (!weak.Alive()) {
              return Ok();
            }
            CancelInFlightMcpWork();
            if (!weak.Alive()) {
              return Ok();
            }
            ShutdownMcp();
            if (!weak.Alive()) {
              return Ok();
            }
            pipeline.ClearSessionGrants();
            if (hook_runner) hook_runner->Shutdown();
            if (weak.Alive()) {
              history.ReleaseLock();
              Publish(SessionClosed{});
            }
            return Ok();
          },
      },
      command);
}

ReadModelSubscription SessionCoordinator::Impl::Subscribe(
    std::function<void(const ReadModelEvent&)> live) {
  return ReadModelSubscription{coordinator_lifetime.Weak(),
                               broker.Subscribe(std::move(live))};
}

// ---- SessionCoordinator public facade ---------------------------------------

Result<std::unique_ptr<SessionCoordinator>> SessionCoordinator::Open(
    pike::EventLoop& loop, pike::ai::ModelRuntime& models,
    pike::tools::ToolPipeline& pipeline, Config config, SessionOpenSpec spec) {
  if (!spec.session_id.empty() && !IsValidSessionId(spec.session_id)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "Session id must be non-empty, contain only alphanumeric characters, "
        "'-', '_', and '.', and start and end with an alphanumeric character");
  }
  auto owned = std::make_unique<Impl::Owned>();
  if (config.resources) {
    auto& opts = *config.resources;
    coord_detail::ApplyHooksToResourceOptions(config, opts);
    opts.registered_tool_names = pipeline.AllToolNames();
    if (!spec.cwd.empty()) opts.cwd = spec.cwd;
    if (!config.initial_resources ||
        config.initial_resources->cwd != opts.cwd || opts.no_hooks ||
        !opts.hooks_config_path.empty()) {
      pike::config::ResourceLoader loader{opts};
      PIKE_ASSIGN_OR_RETURN(config.initial_resources, loader.Reload());
    }
    PIKE_TRY(pike::tools::HookRunner::Prepare(config.initial_resources->hooks));
  } else {
    PIKE_ASSIGN_OR_RETURN(owned->initial_hooks,
                          coord_detail::LoadCoordinatorInitialHooks(
                              spec.cwd, config, pipeline.AllToolNames()));
    PIKE_TRY(pike::tools::HookRunner::Prepare(owned->initial_hooks.config));
  }
  if (spec.mode == SessionOpenSpec::Mode::kInMemory) {
    owned->owned_store.emplace(JsonlSessionStore::InMemory(spec.cwd));
    // optional::emplace returns the contained reference, so no optional
    // dereference is needed at all.
    owned->store =
        &owned->owned_store.emplace(JsonlSessionStore::InMemory(spec.cwd));
    PIKE_ASSIGN_OR_RETURN(
        owned->history,
        ConversationHistory::Create(*owned->store, spec.name, spec.session_id,
                                    spec.parent_session_id, spec.cwd));
  } else {
    PIKE_ASSIGN_OR_RETURN(std::string session_dir,
                          ResolveSessionDir(spec.session_dir, spec.cwd));
    PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                          JsonlSessionStore::Open(session_dir, spec.cwd));
    // optional::emplace returns the contained reference, so no optional
    // dereference is needed at all.
    owned->store = &owned->owned_store.emplace(std::move(store));
    PIKE_ASSIGN_OR_RETURN(owned->history,
                          owned->OpenHistory(spec, spec.session_dir));
  }
  auto coordinator = std::make_unique<SessionCoordinator>(
      PassKey{}, std::make_unique<Impl>(loop, models, pipeline,
                                        std::move(owned), std::move(config)));
  PIKE_TRY(coordinator->impl_->StartInitialMcp());
  return coordinator;
}

SessionCoordinator::SessionCoordinator(PassKey, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {
  impl_->coordinator_lifetime.Reset(this);
}

SessionCoordinator::~SessionCoordinator() {
  impl_->coordinator_lifetime.Invalidate();
  impl_->lifetime.Invalidate();
  impl_->interactions.Close();
  impl_->catalog_subscription.Reset();
  if (impl_->hook_runner) {
    impl_->hook_runner->Shutdown();
  }
  impl_->pipeline.SetHookRunner({});
  impl_->pipeline.SetHooksConfig({});
  impl_->hook_runner.reset();
  impl_->pipeline.SetApprovalHandler({});
  impl_->interactions.CancelAll(InteractionCloseReason::kSessionClosed, false);
  impl_->ShutdownActiveRun();
  impl_->active_user_bash.Cancel();
  impl_->active_compact.Cancel();
  impl_->active_branch_summary.Cancel();
  impl_->CancelInFlightMcpWork();
  impl_->ShutdownMcp();
  (void)impl_->user_bash_procs.CancelAll();
  // A reactor callback or facade call further up this stack may still be
  // running inside Impl (a Read Model subscriber destroying its coordinator is
  // the common case). Drop now what reaches into objects the owner may destroy
  // next (pipeline, offload pool, model runtime); free the rest, including the
  // session file lock, once every frame has unwound.
  impl_->mcp.reset();
  impl_->resource_loader.reset();
  impl_->active_run.reset();
  pike::EventLoop& loop = impl_->loop;
  loop.ReleaseAfterFrames(
      [impl = std::move(impl_)]() mutable { impl.reset(); });
}

Result<void> SessionCoordinator::Submit(const SessionCommand& command) {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return impl_->Submit(command);
}
bool SessionCoordinator::HasActiveWork() const noexcept {
  return impl_->HasActiveWork();
}
bool SessionCoordinator::turn_settled() const noexcept {
  return impl_->broker.State().turn_settled();
}
std::optional<pike::Error> SessionCoordinator::LastRunError() const {
  return impl_->last_run_error;
}
const ReadModelBase& SessionCoordinator::Snapshot() const noexcept {
  return impl_->broker.State();
}
std::optional<pike::ai::ModelInfo> SessionCoordinator::CurrentModelInfo()
    const {
  return impl_->models.Catalog().ResolveModel(
      impl_->settings.Effective().model);
}
Result<std::optional<SessionCoordinator::ModelCycleResult>>
SessionCoordinator::CycleModel(bool backward) {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return impl_->CycleModel(backward);
}
Result<std::optional<pike::ai::ThinkingLevel>>
SessionCoordinator::CycleThinkingLevel() {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return impl_->CycleThinkingLevel();
}
Result<void> SessionCoordinator::EnsureFullHistoryLoaded() {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return impl_->EnsureFullHistoryLoaded();
}

Result<bool> SessionCoordinator::HasTurnOnActiveBranch(
    std::string_view turn_id) {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return ActiveBranchHasTurn(Snapshot(), turn_id);
}
Result<SessionCoordinator::InjectHistoryResult>
SessionCoordinator::InjectHistory(const session::InjectHistory& command) {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return impl_->SubmitInjectHistory(command);
}

Result<ForkSnapshotResult> SessionCoordinator::ForkSnapshot(
    const ForkSnapshotRequest& request) const {
  PIKE_TRY(impl_->history.CheckWritable());
  return impl_->history.ForkSnapshot(request);
}
pike::AsyncOp SessionCoordinator::WatchMcpStartup(
    std::move_only_function<void(pike::Status)> on_complete) {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return impl_->WatchMcpStartup(
      [weak = impl_->lifetime.Weak(),
       done = std::move(on_complete)](Status status) mutable {
        if (auto* self = weak.Get(); self && status)
          status = self->ValidateHookSelections(*self->active_hooks);
        if (done) done(std::move(status));
      });
}

ReadModelSubscription SessionCoordinator::Subscribe(
    std::function<void(const ReadModelEvent&)> live) {
  const pike::EventLoop::CallFrame frame{impl_->loop};
  return impl_->Subscribe(std::move(live));
}

ReadModelSubscription::~ReadModelSubscription() { Reset(); }

ReadModelSubscription::ReadModelSubscription(
    ReadModelSubscription&& other) noexcept
    : owner_(std::move(other.owner_)), id_(std::exchange(other.id_, 0)) {
  other.owner_ = {};
}

ReadModelSubscription& ReadModelSubscription::operator=(
    ReadModelSubscription&& other) noexcept {
  if (this != &other) {
    Reset();
    owner_ = std::move(other.owner_);
    other.owner_ = {};
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

void ReadModelSubscription::Reset() noexcept {
  if (SessionCoordinator* owner = owner_.Get()) {
    owner->impl_->broker.Unsubscribe(id_);
  }
  owner_ = {};
  id_ = 0;
}

}  // namespace pike::session
