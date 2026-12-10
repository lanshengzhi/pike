#include "SessionInternal.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/BashDetailsWire.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {

RuntimeContextDeltaRecord MakePlanModeDeltaRecord(bool enabled) {
  return RuntimeContextDeltaRecord{
      .kind = "plan_mode_changed",
      .content = enabled
                     ? "Plan Mode is now active (read-only). Inspect the "
                       "workspace and propose a plan without editing files. "
                       "Write/edit tools and non-exempt mutating MCP tools are "
                       "denied, and bash requires explicit operator approval."
                     : "Plan Mode is now inactive. Normal workspace execution "
                       "policy applies.",
      .timestamp_ms = detail::NowMs(),
      .details_json =
          enabled ? R"({"plan_mode":true})" : R"({"plan_mode":false})",
  };
}

std::optional<bool> ReplayPlanModeFromLineage(
    std::span<const HistoryEntry* const> lineage) {
  for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
    const HistoryEntry* entry = *it;
    if (entry == nullptr || !entry->record) {
      continue;
    }
    const auto* delta =
        std::get_if<RuntimeContextDeltaRecord>(entry->record.get());
    if (delta == nullptr || delta->kind != "plan_mode_changed" ||
        delta->details_json.empty()) {
      continue;
    }
    auto doc = pike::json::ParseDoc(delta->details_json);
    if (doc.has_value()) {
      if (const auto pm = doc->Root().GetBool("plan_mode"); pm.has_value()) {
        return pm;
      }
    }
  }
  return std::nullopt;
}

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

void ApplySettingsToConfig(SessionCoordinator::Config& config,
                           const pike::config::Settings& merged) {
  config.compaction.enabled = merged.compaction.enabled;
  config.compaction.reserve_tokens = merged.compaction.reserve_tokens;
  config.compaction.keep_recent_tokens = merged.compaction.keep_recent_tokens;
  config.compaction.model_overrides = merged.compaction.model_overrides;
  config.steering_mode = merged.steering_mode;
  config.follow_up_mode = merged.follow_up_mode;
  config.auto_retry_enabled = merged.retry.enabled;
  config.recovery.max_retries =
      config.env_recovery_max_retries
          ? *config.env_recovery_max_retries
          : (merged.retry.enabled ? merged.retry.max_retries : 0);
  config.recovery.base_retry_delay =
      std::chrono::milliseconds{merged.retry.base_delay_ms};
  config.recovery.max_retry_delay =
      std::chrono::milliseconds{merged.retry.max_agent_delay_ms};
}

std::optional<std::string> ApplyDefaultThinkingFromSettings(
    SessionCoordinator::Config& config, const pike::config::Settings& merged,
    bool history_empty) {
  if (config.thinking != pike::ai::ThinkingLevel::kOff ||
      !merged.default_thinking) {
    return std::nullopt;
  }
  const auto parsed = pike::ai::ParseThinkingLevel(*merged.default_thinking);
  if (!parsed) {
    return std::nullopt;
  }
  config.thinking = *parsed;
  if (history_empty) {
    return std::string{pike::ai::ThinkingLevelName(*parsed)};
  }
  return std::nullopt;
}

void RebuildSystemPromptForSnapshot(
    SessionCoordinator::Config& config,
    const pike::tools::ToolPipeline& pipeline,
    const pike::config::ResourceSnapshot& snapshot) {
  std::vector<std::string> selected_tools;
  std::map<std::string, std::string> tool_snippets;
  for (const pike::ai::ToolSchema& schema : pipeline.ToolSchemas()) {
    selected_tools.push_back(schema.name);
    if (const std::string_view snippet =
            pike::tools::BuiltinToolPromptSnippet(schema.name);
        !snippet.empty()) {
      tool_snippets.emplace(schema.name, std::string{snippet});
    }
  }
  config.system_prompt_sections = pike::config::BuildSystemPromptSections({
      .custom_prompt = snapshot.system_prompt,
      .append_system_prompt = JoinNonEmpty(snapshot.append_system_prompt),
      .host_instructions = config.host_instructions,
      .selected_tools = std::move(selected_tools),
      .tool_snippets = std::move(tool_snippets),
      .has_mcp_tools =
          config.mcp_runtime != nullptr && config.mcp_runtime->HasTools(),
      .mcp_servers_section = config.mcp_runtime != nullptr
                                 ? config.mcp_runtime->RenderServersSection()
                                 : std::string{},
      .cwd = snapshot.cwd,
      .context_files = snapshot.context_files,
      .skills = snapshot.skills,
  });
  config.system_prompt =
      pike::config::RenderSystemPromptSections(config.system_prompt_sections);
}

ReadResources ProjectResources(const pike::config::ResourceSnapshot& snap,
                               std::uint64_t reload_generation) {
  return {
      .config_dir = snap.config_dir,
      .project_trusted = snap.trust.trusted,
      .project_trust_state = snap.trust.state,
      .has_trust_requiring_resources = snap.trust.has_trust_requiring_resources,
      .detected_local_resources = snap.trust.detected_local_resources,
      .enable_skill_commands = snap.settings.merged.tui.enable_skill_commands,
      .reload_generation = reload_generation,
      .context_files = snap.context_files,
      .skills = snap.skills,
      .prompt_templates = snap.prompt_templates,
      .themes = snap.themes,
      .keybindings = snap.keybindings,
      .settings = snap.settings.merged,
      .diagnostics = snap.diagnostics,
  };
}

void SyncUnknownContextWindowDiagnostic(
    ReadResources& resources, const SessionCoordinator::Config& config) {
  std::erase_if(resources.diagnostics,
                [](const pike::config::ResourceDiagnostic& d) {
                  return d.scope == "compaction";
                });
  if (!config.compaction.enabled || config.model.empty() ||
      config.compaction.context_window_tokens > 0) {
    return;
  }
  std::string provider_label = config.provider;
  if (provider_label.empty()) {
    const std::size_t slash = config.model.find('/');
    provider_label = (slash != std::string::npos && slash > 0)
                         ? config.model.substr(0, slash)
                         : "<name>";
  }
  resources.diagnostics.push_back({
      .severity = pike::config::DiagnosticSeverity::kWarning,
      .scope = "compaction",
      .path = !resources.config_dir.empty()
                  ? (resources.config_dir + "/config.json")
                  : "config.json",
      .message =
          "Proactive compaction disabled for model '" + config.model +
          "': context_window is unknown (reactive overflow compaction remains "
          "active). Declare providers." +
          provider_label +
          ".models[].context_window in config.json to enable proactive "
          "compaction.",
  });
}

void ApplyModelMetadataToConfig(SessionCoordinator::Config& config,
                                const pike::ai::ModelInfo& info) {
  if (config.model.empty()) {
    config.model = info.id;
  }
  if (!info.provider.empty()) {
    config.provider = info.provider;
  }
  config.compaction.context_window_tokens =
      info.context_window > 0 ? static_cast<std::size_t>(info.context_window)
                              : 0;
}

pike::ai::CacheRetention ResolveEffectiveCacheRetention(
    const SessionCoordinator::Config& config,
    const std::optional<pike::config::ResourceSnapshot>& resources) noexcept {
  if (config.cache_retention.has_value()) {
    return *config.cache_retention;
  }
  if (resources && resources->settings.merged.cache_retention) {
    if (const auto parsed = pike::ai::ParseCacheRetention(
            *resources->settings.merged.cache_retention)) {
      return *parsed;
    }
  }
  return pike::ai::CacheRetention::kShort;
}

pike::ai::PromptCacheScope ResolveEffectivePromptCacheScope(
    const SessionCoordinator::Config& config,
    const pike::ai::ModelRuntime& models,
    const std::optional<pike::config::ResourceSnapshot>& resources) {
  if (config.prompt_cache_scope.has_value()) {
    return *config.prompt_cache_scope;
  }
  const pike::ai::PromptCacheScope catalog_scope =
      models.Catalog().PromptCacheScopeFor(config.model, config.provider);
  if (catalog_scope != pike::ai::PromptCacheScope::kPrefix) {
    return catalog_scope;
  }
  if (resources && resources->settings.merged.prompt_cache_scope) {
    std::string provider = config.provider;
    if (const auto info = models.Catalog().ResolveModel(config.model);
        info && !info->provider.empty()) {
      provider = info->provider;
    }
    const auto it = resources->settings.merged.providers.find(provider);
    const bool route_explicit =
        it != resources->settings.merged.providers.end() &&
        it->second.prompt_cache_scope.has_value();
    if (!route_explicit) {
      if (const auto parsed = pike::ai::ParsePromptCacheScope(
              *resources->settings.merged.prompt_cache_scope)) {
        return *parsed;
      }
    }
  }
  return catalog_scope;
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
    const SessionCoordinator::Config& config,
    const pike::ai::ModelRuntime& models,
    const std::optional<pike::config::ResourceSnapshot>& resources,
    std::optional<pike::ai::CacheRetention> retention_override) {
  const auto info = models.Catalog().ResolveModel(config.model);
  std::string provider = config.provider;
  std::string model_id = config.model;
  if (info) {
    if (!info->provider.empty()) {
      provider = info->provider;
    }
    if (!info->id.empty()) {
      model_id = info->id;
    }
  }
  std::optional<pike::ai::ProviderProtocol> protocol;
  if (!provider.empty()) {
    if (const auto st = models.Catalog().FindProvider(provider)) {
      protocol = st->protocol;
    }
  }
  const CompactionConfig eff_comp =
      config.compaction.ResolvedForModel(provider, model_id);
  return TurnTelemetryOptions{
      .active_model = info,
      .protocol = protocol,
      .cache_retention = retention_override.value_or(
          ResolveEffectiveCacheRetention(config, resources)),
      .reserve_tokens = eff_comp.reserve_tokens,
      .auto_compaction_enabled = eff_comp.enabled,
  };
}

std::string EffectiveThinkingLevel(const SessionContextSettings& ctx,
                                   pike::ai::ThinkingLevel fallback) {
  return (!ctx.thinking_level.empty() && ctx.thinking_level != "off")
             ? ctx.thinking_level
             : std::string{pike::ai::ThinkingLevelName(fallback)};
}

struct BranchBaselineDefaults {
  std::string* provider{nullptr};
  std::string* model{nullptr};
  pike::ai::ThinkingLevel* thinking{nullptr};
  bool* plan_mode{nullptr};
};

ReadModelBase BuildInitialReadModel(
    const ConversationHistory& history, pike::ai::ModelRuntime& models,
    pike::tools::ToolPipeline& pipeline, SessionCoordinator::Config& config,
    const JsonlSessionStore* store,
    std::unique_ptr<pike::config::ResourceLoader>& resource_loader,
    std::optional<pike::config::ResourceSnapshot>& current_resources,
    BranchBaselineDefaults baseline = {}) {
  if (const auto info = models.Catalog().ResolveModel(config.model)) {
    ApplyModelMetadataToConfig(config, *info);
  }

  std::optional<std::string> initial_thinking;
  if (config.resources) {
    pike::config::ResourceLoaderOptions opts = *config.resources;
    if (!history.cwd().empty() && opts.cwd != history.cwd()) {
      opts.cwd = std::string{history.cwd()};
      config.resources->cwd = opts.cwd;
    }
    resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
    std::optional<pike::config::ResourceSnapshot> snapshot;
    if (config.initial_resources && config.initial_resources->cwd == opts.cwd) {
      snapshot = std::move(*config.initial_resources);
    } else if (auto loaded = resource_loader->Reload()) {
      snapshot = std::move(*loaded);
    }
    config.initial_resources.reset();
    if (snapshot) {
      ApplySettingsToConfig(config, snapshot->settings.merged);
      initial_thinking = ApplyDefaultThinkingFromSettings(
          config, snapshot->settings.merged, history.entries().empty());
      RebuildSystemPromptForSnapshot(config, pipeline, *snapshot);
      current_resources = std::move(*snapshot);
    }
  } else if (const std::string_view host_inst =
                 pike::TrimAscii(config.host_instructions);
             !host_inst.empty()) {
    if (config.system_prompt_sections.empty()) {
      if (!config.system_prompt.empty()) {
        config.system_prompt_sections.push_back(
            {.name = "preamble", .text = config.system_prompt});
      }
      config.system_prompt_sections.push_back(
          {.name = "host_instructions",
           .text = "<host_instructions>\n" + std::string{host_inst} +
                   "\n</host_instructions>"});
      config.system_prompt = pike::config::RenderSystemPromptSections(
          config.system_prompt_sections);
    }
  }

  if (baseline.provider != nullptr) {
    *baseline.provider = config.provider;
  }
  if (baseline.model != nullptr) {
    *baseline.model = config.model;
  }
  if (baseline.thinking != nullptr) {
    *baseline.thinking = config.thinking;
  }
  if (baseline.plan_mode != nullptr) {
    *baseline.plan_mode = config.plan_mode;
  }

  const SessionContextSettings ctx = history.ContextSettings();
  if (!ctx.provider.empty()) {
    config.provider = ctx.provider;
  }
  if (!ctx.model_id.empty()) {
    config.model = ctx.model_id;
    if (const auto info = models.Catalog().ResolveModel(config.model)) {
      ApplyModelMetadataToConfig(config, *info);
    }
  }
  const std::string resolved_thinking =
      initial_thinking.value_or(EffectiveThinkingLevel(ctx, config.thinking));
  if (const auto parsed = pike::ai::ParseThinkingLevel(resolved_thinking)) {
    config.thinking = *parsed;
  }

  ReadModelBase base;
  base.session_id = std::string{history.session_id()};
  base.session_timestamp = history.header().timestamp;
  base.session_locator = std::string{history.session_locator()};
  base.session_dir =
      store != nullptr ? std::string{store->session_dir()} : std::string{};
  base.cwd = std::string{history.cwd()};
  base.parent_session = std::string{history.parent_session()};
  base.session_name = history.SessionName();
  base.provider = !ctx.provider.empty() ? ctx.provider : config.provider;
  base.model = !ctx.model_id.empty() ? ctx.model_id : config.model;
  base.thinking_level = resolved_thinking;
  base.cache_retention = std::string{pike::ai::CacheRetentionName(
      ResolveEffectiveCacheRetention(config, current_resources))};
  base.prompt_cache_scope = std::string{pike::ai::PromptCacheScopeName(
      ResolveEffectivePromptCacheScope(config, models, current_resources))};
  base.steering_mode = QueueModeName(config.steering_mode);
  base.follow_up_mode = QueueModeName(config.follow_up_mode);
  base.auto_compaction_enabled = config.compaction.enabled;
  base.auto_retry_enabled = config.auto_retry_enabled;
  base.persisted = store != nullptr && store->is_persisted();
  base.active_cursor = std::string{history.active_cursor()};
  base.lineage = ProjectLineage(history.LineageIds());
  base.records = ProjectRecords(history);
  base.unsupported_record_count = history.unsupported_record_count();
  base.has_deferred_prefix = history.has_deferred_prefix();
  base.has_committed_genesis = std::ranges::any_of(
      history.ActiveLineage(), [](const HistoryEntry* entry) {
        return entry != nullptr && entry->record &&
               std::holds_alternative<SessionGenesisRecord>(*entry->record);
      });
  base.labels = ProjectLabels(history);
  if (current_resources) {
    base.resources = ProjectResources(*current_resources, 0);
  }
  SyncUnknownContextWindowDiagnostic(base.resources, config);
  if (config.mcp_runtime != nullptr) {
    base.mcp_servers = config.mcp_runtime->SnapshotServers();
  }
  base.active_background_jobs = pipeline.ActiveBackgroundJobs();
  base.execution_policy = config.execution_policy;
  const bool effective_plan_mode =
      ReplayPlanModeFromLineage(history.ActiveLineage())
          .value_or(config.plan_mode);
  config.plan_mode = effective_plan_mode;
  pipeline.SetPlanMode(effective_plan_mode);
  base.plan_mode = effective_plan_mode;
  const TurnTelemetryOptions tel_opts =
      ResolveTelemetryOptions(config, models, current_resources, std::nullopt);
  base.context_occupancy = ComputeContextOccupancy(base, tel_opts);
  if (const auto latest_tid = LatestActiveLineageTurnId(base)) {
    base.turn_telemetry = ComputeTurnTelemetry(base, *latest_tid, tel_opts);
  }
  base.todo_list = ReplayTodoList(base);
  base.proposed_plan = ReplayProposedPlan(base);
  base.recovery.compaction_count = history.CompactionCount();
  return base;
}

pike::Task<pike::Result<pike::config::ResourceSnapshot>>
RunOffloadedResourceReload(pike::OffloadPool& pool,
                           pike::config::ResourceLoaderOptions opts,
                           std::optional<bool> session_trust_override,
                           pike::CancelToken token) {
  opts.has_ui = false;
  opts.trust_prompt = {};
  co_return co_await pool.Run(
      [opts = std::move(opts), session_trust_override]() mutable {
        pike::config::ResourceLoader loader{std::move(opts)};
        loader.SetSessionTrustOverride(session_trust_override);
        return loader.Reload();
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

std::string UserBashOutput(const pike::ProcDriver::Outcome& outcome) {
  if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
    return outcome.SpawnError("failed to exec subprocess").message;
  }
  std::string output = outcome.stdout_data;
  if (!outcome.stderr_data.empty()) {
    if (!output.empty() && output.back() != '\n') {
      output += '\n';
    }
    output += "[stderr]\n" + outcome.stderr_data;
  }
  if (outcome.stdout_truncated || outcome.stderr_truncated) {
    output += "\n[output truncated]\n";
  }
  return output;
}

std::string FormatBackgroundJobCompletedMessage(
    const pike::tools::BackgroundJobCompleted& completed) {
  const auto& s = completed.summary;
  const auto sig_name = s.signal_name
                            ? std::optional<std::string_view>{*s.signal_name}
                            : std::nullopt;
  std::string out = "Background job " + s.job_id + " finished (" +
                    pike::tools::bash_kernel::DescribeBashStopStatus(
                        s.execution_stop, s.exit_code, s.signal, sig_name) +
                    "; wall_time_ms=" + std::to_string(s.wall_time_ms) + ").\n";
  if (!s.display_command.empty()) {
    out += "Command: " + s.display_command + "\n";
  }
  if (s.spill_path && !s.spill_path->empty()) {
    out += "Output log: " + *s.spill_path + "\n";
  }
  if (!completed.rendered_output.empty()) {
    out += "\n" + completed.rendered_output;
  }
  return out;
}

std::string FormatBackgroundJobCleanupNote(
    std::span<const pike::tools::BackgroundJobSnapshot> terminated,
    std::string_view reason) {
  std::string out = "Terminated " + std::to_string(terminated.size()) +
                    (terminated.size() == 1U ? " running background job ("
                                             : " running background jobs (") +
                    std::string{reason} +
                    "); these jobs are no longer running:\n";
  for (const auto& job : terminated) {
    out += "- " + job.job_id;
    if (!job.display_command.empty()) {
      out += ": " + job.display_command;
    }
    if (job.spill_path && !job.spill_path->empty()) {
      out += " (log: " + *job.spill_path + ")";
    }
    out += "\n";
  }
  return out;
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
      []<typename T>(const T& value) -> CommandAdmission {
        if constexpr (std::is_same_v<T, InterruptRun> ||
                      std::is_same_v<T, AbortRetry> ||
                      std::is_same_v<T, AbortUserBash> ||
                      std::is_same_v<T, ClearQueuedPrompts>) {
          return CommandAdmission::kAlways;
        } else if constexpr (std::is_same_v<T, SubmitPrompt> ||
                             std::is_same_v<T, StopBackgroundJob> ||
                             std::is_same_v<T, SetThinkingLevel> ||
                             std::is_same_v<T, SetCachePolicy> ||
                             std::is_same_v<T, SetExecutionPolicy> ||
                             std::is_same_v<T, SetPlanMode> ||
                             std::is_same_v<T, ResolveInteraction> ||
                             std::is_same_v<T, SetQueueMode> ||
                             std::is_same_v<T, SetAutoCompaction> ||
                             std::is_same_v<T, SetAutoRetry> ||
                             std::is_same_v<T, UpdateUserSettings> ||
                             std::is_same_v<T, SetSessionName> ||
                             std::is_same_v<T, ReconcileMcpServers>) {
          return CommandAdmission::kOpenSession;
        } else if constexpr (std::is_same_v<T, ManageMcp>) {
          return value.action == McpAction::kSync
                     ? CommandAdmission::kOpenSession
                     : CommandAdmission::kIdleOnly;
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

bool HasResumableContext(const ConversationHistory& history) {
  const auto entries = detail::CollectLineageEntries(history);
  if (entries.empty()) {
    return false;
  }
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  if (window.last_boundary < entries.size()) {
    return true;
  }
  for (std::size_t i = window.span_start; i < entries.size(); ++i) {
    if (detail::IsVisibleContent(*entries[i].record)) {
      return true;
    }
  }
  return false;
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
      broker(coord_detail::BuildInitialReadModel(
          history, models, pipeline, config, owned->store, resource_loader,
          current_resources,
          {.provider = &baseline_provider,
           .model = &baseline_model,
           .thinking = &baseline_thinking,
           .plan_mode = &baseline_plan_mode})) {
  FinishConstruction();
}

void SessionCoordinator::Impl::FinishConstruction() {
  if (config.system_prompt.empty() && !config.system_prompt_sections.empty()) {
    config.system_prompt =
        pike::config::RenderSystemPromptSections(config.system_prompt_sections);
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
}

void SessionCoordinator::Impl::SyncRuntimeWorkspace(std::string_view cwd) {
  config.user_bash_working_directory = std::string{cwd};
  pipeline.UpdateWorkspaceRoot(std::string{cwd});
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
  const auto info = models.Catalog().ResolveModel(config.model);
  return {
      .bash_session_env = BuildBashSessionEnv(),
      .supports_image_input = info && info->SupportsImageInput(),
      .codemode_store = history.CollectCodemodeStore(),
  };
}

void SessionCoordinator::Impl::OnPromptRunFinished(
    const void* run_ptr, std::optional<pike::Error> error) {
  if (active_run.get() == run_ptr) {
    active_run.reset();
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
  pipeline.SetBackgroundJobStartedObserver(
      [weak](const pike::tools::BackgroundJobSnapshot& snap) {
        if (Impl* self = weak.Get();
            self && self->broker.State().status != SessionStatus::kClosed) {
          self->Publish(BackgroundJobStarted{.job = snap});
        }
      });
  pipeline.SetBackgroundJobCompletedObserver(
      [weak](const pike::tools::BackgroundJobCompleted& completed) {
        if (Impl* self = weak.Get()) {
          self->HandleBackgroundJobCompleted(completed);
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
            return cur.StartToolApproval(std::move(req), std::move(done));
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
    auto request_question = [](pike::WeakHandle<Impl> owner,
                               pike::tools::StructuredQuestionRequest request,
                               pike::CancelToken token)
        -> pike::Task<pike::Result<pike::tools::StructuredQuestionResponse>> {
      co_return co_await pike::AwaitAsyncOp<
          pike::Result<pike::tools::StructuredQuestionResponse>>(
          std::move(owner),
          [req = std::move(request)](
              Impl& cur,
              std::move_only_function<void(
                  pike::Result<pike::tools::StructuredQuestionResponse>)>
                  done) mutable -> pike::AsyncOp {
            return cur.StartStructuredQuestion(std::move(req), std::move(done));
          },
          []() -> pike::Result<pike::tools::StructuredQuestionResponse> {
            return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
          },
          std::move(token));
    };
    pipeline.SetQuestionHandler(
        [weak, request_question](pike::tools::StructuredQuestionRequest request,
                                 pike::CancelToken token) {
          return request_question(weak, std::move(request), std::move(token));
        });
  } else {
    pipeline.SetApprovalHandler({});
    pipeline.SetQuestionHandler({});
  }
}

void SessionCoordinator::Impl::EnqueueSyntheticFollowUp(
    std::string kind, std::string text, std::string details_json) {
  auto queued = broker.State().queued_prompts;
  queued.push_back({.id = next_queued_prompt_id++,
                    .delivery = PromptDelivery::kFollowUp,
                    .text = text,
                    .raw_text = std::move(text),
                    .synthetic = true,
                    .synthetic_kind = std::move(kind),
                    .details_json = std::move(details_json)});
  PublishQueue(std::move(queued));
}

void SessionCoordinator::Impl::HandleBackgroundJobCompleted(
    const pike::tools::BackgroundJobCompleted& completed) {
  const auto weak = lifetime.Weak();
  const auto& summary = completed.summary;
  Publish(BackgroundJobFinished{.job = summary});
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed ||
      summary.stopped_by_request) {
    return;
  }
  std::string body =
      coord_detail::FormatBackgroundJobCompletedMessage(completed);
  if (broker.State().turn_settled() && !HasActiveWork()) {
    const std::string turn_id = detail::GenerateSessionId();
    last_run_error.reset();
    Publish(PromptAdmitted{
        .prompt = "[background job " + summary.job_id + " completed]",
        .synthetic = true,
        .turn_id = turn_id});
    if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
      return;
    }
    StartSyntheticPromptRun(turn_id, {.kind = "background_job_completed",
                                      .content = std::move(body),
                                      .timestamp_ms = detail::NowMs(),
                                      .details_json = summary.details_json});
    return;
  }
  EnqueueSyntheticFollowUp("background_job_completed", std::move(body),
                           summary.details_json);
}

void SessionCoordinator::Impl::MaybeStartNextQueuedPrompt() {
  const auto weak = lifetime.Weak();
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed ||
      active_run != nullptr || HasActiveWork() ||
      broker.State().queued_prompts.empty()) {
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
  if (next.synthetic) {
    const std::string kind = next.synthetic_kind.empty()
                                 ? "background_job_completed"
                                 : std::move(next.synthetic_kind);
    Publish(PromptAdmitted{.prompt = kind == "background_job_completed"
                                         ? "[background job completed]"
                                         : ("[" + kind + "]"),
                           .synthetic = true,
                           .turn_id = turn_id});
    if (weak.Alive() && broker.State().status != SessionStatus::kClosed) {
      StartSyntheticPromptRun(turn_id,
                              {.kind = kind,
                               .content = std::move(next.text),
                               .timestamp_ms = detail::NowMs(),
                               .details_json = std::move(next.details_json)});
    }
    return;
  }
  Publish(PromptAdmitted{.prompt = next.text, .turn_id = turn_id});
  if (weak.Alive() && broker.State().status != SessionStatus::kClosed) {
    StartPromptRun(turn_id, next.text, std::move(next.images));
  }
}

pike::tools::BashSessionEnv SessionCoordinator::Impl::BuildBashSessionEnv()
    const {
  const auto info = models.Catalog().ResolveModel(config.model);
  return {
      .session_id = std::string{history.session_id()},
      .session_locator = std::string{history.session_locator()},
      .model = config.model,
      .reasoning_level =
          std::string{pike::ai::ThinkingLevelName(config.thinking)},
      .provider = (info && !info->provider.empty()) ? info->provider : "",
  };
}

const std::vector<pike::config::SystemPromptSection>*
SessionCoordinator::Impl::FindPromptSections(
    std::string_view record_id) const noexcept {
  if (record_id.empty()) {
    return nullptr;
  }
  const auto it = prompt_sections_by_record_id.find(std::string{record_id});
  return it != prompt_sections_by_record_id.end() ? &it->second : nullptr;
}

void SessionCoordinator::Impl::RecordPromptSections(
    std::string record_id,
    std::vector<pike::config::SystemPromptSection> sections) {
  if (!record_id.empty() && !sections.empty()) {
    prompt_sections_by_record_id.insert_or_assign(std::move(record_id),
                                                  std::move(sections));
  }
}

Result<std::vector<std::string>> SessionCoordinator::Impl::CommitRecords(
    std::span<const ConversationRecord> records, std::string_view turn_id) {
  if (records.empty()) {
    return std::vector<std::string>{};
  }
  const auto weak = lifetime.Weak();
  const std::size_t before = history.entries().size();
  const std::string before_file = broker.State().session_locator;
  PIKE_ASSIGN_OR_RETURN(std::vector<std::string> ids,
                        history.AppendBatch(records, turn_id));
  if (const std::string after_file{history.session_locator()};
      after_file != before_file) {
    Publish(SessionSettingsChanged{.session_locator = after_file});
    if (!weak.Alive()) {
      return ids;
    }
  }
  bool touched_telemetry = false;
  std::optional<std::string> telemetry_turn_id;
  for (std::size_t idx = before; idx < history.entries().size(); ++idx) {
    const HistoryEntry& e = history.entries()[idx];
    if (!e.record) {
      continue;
    }
    if (const auto* asst = std::get_if<AssistantTurnRecord>(e.record.get())) {
      touched_telemetry = true;
      if (asst->usage && asst->stop_reason != "aborted" &&
          asst->stop_reason != "error" &&
          detail::CalculateContextTokens(*asst->usage) > 0) {
        last_assistant_cache_retention =
            ActiveRunCacheRetention().value_or(EffectiveCacheRetention());
      }
      if (e.turn_id && !e.turn_id->empty()) {
        telemetry_turn_id = e.turn_id;
      }
    } else if (std::holds_alternative<UsageRecord>(*e.record) ||
               std::holds_alternative<CompactionBoundaryRecord>(*e.record) ||
               std::holds_alternative<BranchSummaryRecord>(*e.record)) {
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
      return ids;
    }
  }
  if (touched_telemetry) {
    PublishTurnTelemetryIfChanged(
        telemetry_turn_id ? std::optional<std::string_view>{*telemetry_turn_id}
                          : std::nullopt);
  }
  return ids;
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

void SessionCoordinator::Impl::ClearUserQueuedPrompts() {
  if (broker.State().queued_prompts.empty()) {
    return;
  }
  std::vector<QueuedPrompt> remaining;
  for (const auto& qp : broker.State().queued_prompts) {
    if (qp.synthetic) {
      remaining.push_back(qp);
    }
  }
  if (remaining.size() != broker.State().queued_prompts.size()) {
    PublishQueue(std::move(remaining));
  }
}

Result<void> SessionCoordinator::Impl::EnqueuePrompt(
    const SubmitPrompt& command) {
  if (broker.State().queued_prompts.size() >= config.max_queued_prompts) {
    return Fail(ErrorCode::kInvalidArgument, "prompt queue is full");
  }
  auto queued = broker.State().queued_prompts;
  queued.push_back({.id = next_queued_prompt_id++,
                    .delivery = command.delivery,
                    .text = ExpandUserPrompt(command.prompt),
                    .raw_text = command.prompt,
                    .images = command.images});
  PublishQueue(std::move(queued));
  return Ok();
}

std::vector<QueuedPrompt> SessionCoordinator::Impl::TakeQueuedPrompts(
    PromptDelivery delivery) {
  const auto mode = delivery == PromptDelivery::kSteer ? config.steering_mode
                                                       : config.follow_up_mode;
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
  resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
}

void SessionCoordinator::Impl::ApplySettingsToRuntime(
    const pike::config::Settings& merged) {
  coord_detail::ApplySettingsToConfig(config, merged);
}

void SessionCoordinator::Impl::RebuildSystemPromptSections() {
  if (current_resources) {
    coord_detail::RebuildSystemPromptForSnapshot(config, pipeline,
                                                 *current_resources);
  }
}

void SessionCoordinator::Impl::ApplyResourceSnapshot(
    pike::config::ResourceSnapshot snapshot) {
  const auto& merged = snapshot.settings.merged;
  ApplySettingsToRuntime(merged);
  auto updated_thinking = coord_detail::ApplyDefaultThinkingFromSettings(
      config, merged, history.entries().empty());
  coord_detail::RebuildSystemPromptForSnapshot(config, pipeline, snapshot);
  ++reload_generation;
  ReadResources projected =
      coord_detail::ProjectResources(snapshot, reload_generation);
  coord_detail::SyncUnknownContextWindowDiagnostic(projected, config);
  current_resources = std::move(snapshot);
  const auto weak = lifetime.Weak();
  Publish(ResourcesReloaded{
      .resources = std::move(projected),
      .thinking_level = std::move(updated_thinking),
      .cache_retention =
          std::string{pike::ai::CacheRetentionName(EffectiveCacheRetention())},
      .prompt_cache_scope = std::string{
          pike::ai::PromptCacheScopeName(EffectivePromptCacheScope())}});
  if (weak.Alive()) {
    PublishTurnTelemetryIfChanged();
  }
}

std::string SessionCoordinator::Impl::ExpandUserPrompt(std::string_view text) {
  if (!current_resources) {
    return std::string{text};
  }
  std::string expanded{text};
  if (current_resources->settings.merged.tui.enable_skill_commands) {
    expanded =
        pike::config::ExpandSkillCommand(expanded, current_resources->skills);
  }
  return pike::config::ExpandPromptTemplate(
      expanded, current_resources->prompt_templates);
}

void SessionCoordinator::Impl::CancelInFlightMcpWork() {
  const auto weak = lifetime.Weak();
  pending_reconciles.clear();
  active_reconcile.Cancel();
  if (!weak.Alive()) {
    return;
  }
  active_reload.Cancel();
  if (weak.Alive()) {
    active_mcp.Cancel();
  }
}

bool SessionCoordinator::Impl::HasCommittedGenesis() const noexcept {
  for (const HistoryEntry* entry : history.ActiveLineage()) {
    if (entry != nullptr && entry->record != nullptr &&
        std::holds_alternative<SessionGenesisRecord>(*entry->record)) {
      return true;
    }
  }
  return false;
}

std::vector<std::pair<RuntimeContextDeltaRecord,
                      std::vector<pike::config::SystemPromptSection>>>
SessionCoordinator::Impl::TakePendingMcpTopologyDeltas() {
  return std::exchange(pending_mcp_topology_deltas, {});
}

void SessionCoordinator::Impl::PublishUnknownContextDiagnosticIfChanged() {
  ReadResources updated = broker.State().resources;
  coord_detail::SyncUnknownContextWindowDiagnostic(updated, config);
  if (updated.diagnostics != broker.State().resources.diagnostics) {
    Publish(ResourcesReloaded{.resources = std::move(updated)});
  }
}

TurnTelemetryOptions SessionCoordinator::Impl::BuildTurnTelemetryOptions(
    std::optional<pike::ai::CacheRetention> retention_override) const {
  return coord_detail::ResolveTelemetryOptions(
      config, models, current_resources,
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
  if (config.mcp_runtime == nullptr) {
    ApplyResourceSnapshot(std::move(next));
    if (Impl* live = weak.Get()) {
      live->MaybeStartNextQueuedPrompt();
    }
    return;
  }
  const std::uint64_t gen = active_reload.Begin();
  auto next_ptr =
      std::make_shared<pike::config::ResourceSnapshot>(std::move(next));
  auto cancel = config.mcp_runtime->StartReload(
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
        if (self->config.mcp_runtime != nullptr) {
          self->PublishMcpState(McpStateUpdated{
              .servers = self->config.mcp_runtime->SnapshotServers()});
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
    std::string reason, std::string forked_editor_text) {
  CancelAllPendingInteractions(InteractionCloseReason::kSessionClosed, true);
  pipeline.ClearSessionGrants();
  const auto weak = lifetime.Weak();
  const std::string previous_cwd = broker.State().cwd;
  prompt_sections_by_record_id.clear();
  pending_mcp_topology_deltas.clear();
  cached_suffix_cwd.clear();
  cached_system_suffix.clear();
  last_assistant_cache_retention.reset();
  const SessionContextSettings ctx = history.ContextSettings();
  const std::string next_provider =
      !ctx.provider.empty() ? ctx.provider : baseline_provider;
  const std::string next_model =
      !ctx.model_id.empty() ? ctx.model_id : baseline_model;
  const std::string next_thinking =
      !ctx.thinking_level.empty()
          ? ctx.thinking_level
          : std::string{pike::ai::ThinkingLevelName(baseline_thinking)};
  config.provider = next_provider;
  config.model = next_model;
  if (!config.model.empty()) {
    if (const auto info = models.Catalog().ResolveModel(config.model)) {
      coord_detail::ApplyModelMetadataToConfig(config, *info);
    }
  }
  config.thinking =
      pike::ai::ParseThinkingLevel(next_thinking).value_or(baseline_thinking);
  auto next_lineage = coord_detail::ProjectLineage(history.LineageIds());
  auto next_records = coord_detail::ProjectRecords(history);
  ReadModelBase preview{.lineage = next_lineage, .records = next_records};
  const TurnTelemetryOptions tel_opts = BuildTurnTelemetryOptions();
  auto next_occ = ComputeContextOccupancy(preview, tel_opts);
  std::optional<TurnTelemetry> next_tel;
  if (const auto latest = coord_detail::LatestActiveLineageTurnId(preview)) {
    next_tel = ComputeTurnTelemetry(preview, *latest, tel_opts);
  }
  const bool next_plan_mode =
      ReplayPlanModeFromLineage(history.ActiveLineage()).value_or(false);
  config.plan_mode = next_plan_mode;
  pipeline.SetPlanMode(next_plan_mode);
  auto next_todo = ReplayTodoList(preview);
  auto next_plan = ReplayProposedPlan(preview);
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
      .provider = next_provider,
      .model = next_model,
      .thinking_level = next_thinking,
      .plan_mode = next_plan_mode,
      .persisted = owned && owned->store && owned->store->is_persisted(),
      .active_cursor = std::string{history.active_cursor()},
      .lineage = std::move(next_lineage),
      .records = std::move(next_records),
      .unsupported_record_count = history.unsupported_record_count(),
      .has_deferred_prefix = history.has_deferred_prefix(),
      .labels = coord_detail::ProjectLabels(history),
      .forked_editor_text = std::move(forked_editor_text),
      .context_occupancy = std::move(next_occ),
      .turn_telemetry = std::move(next_tel),
      .todo_list = std::move(next_todo),
      .proposed_plan = std::move(next_plan),
      .compaction_count = history.CompactionCount(),
  });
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

Result<bool> SessionCoordinator::Impl::HasTurnOnActiveBranch(
    std::string_view turn_id) {
  if (turn_id.empty()) {
    return false;
  }
  if (ActiveBranchHasTurn(broker.State(), turn_id)) {
    return true;
  }
  if (!history.has_deferred_prefix()) {
    return false;
  }
  const auto weak = lifetime.Weak();
  const std::string target{turn_id};
  PIKE_TRY(EnsureFullHistoryLoaded());
  if (!weak.Alive()) {
    return false;
  }
  return ActiveBranchHasTurn(broker.State(), target);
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
  TerminateBackgroundJobsForLeave("new_session", true);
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
  TerminateBackgroundJobsForLeave("resume_session", true);
  if (!weak.Alive()) {
    return Ok();
  }
  owned->history = std::move(*loaded);
  PublishSessionReplaced("resume");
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
  TerminateBackgroundJobsForLeave("fork_session", true);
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
  TerminateBackgroundJobsForLeave("clone_session", true);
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
  TerminateBackgroundJobsForLeave("import_session", true);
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
  Publish(SessionExported{.format = "jsonl", .output_path = written});
  return Ok();
}

// ---- Command handlers -------------------------------------------------------

namespace {

struct ParsedPlanSlashCommand {
  bool target_plan_mode{false};
  std::optional<std::string> follow_on_prompt{};
};

std::optional<ParsedPlanSlashCommand> TryParsePlanSlashCommand(
    std::string_view raw_prompt, bool current_plan_mode) {
  const std::string_view trimmed = pike::TrimAscii(raw_prompt);
  if (!trimmed.starts_with("/plan")) {
    return std::nullopt;
  }
  const std::string_view rest = trimmed.substr(5U);
  if (rest.empty()) {
    return ParsedPlanSlashCommand{.target_plan_mode = !current_plan_mode};
  }
  const char sep = rest.front();
  if (sep != ' ' && sep != '\t' && sep != '\n' && sep != '\r') {
    return std::nullopt;
  }
  const std::string_view arg = pike::TrimAscii(rest);
  if (arg.empty()) {
    return ParsedPlanSlashCommand{.target_plan_mode = !current_plan_mode};
  }
  if (arg == "on") {
    return ParsedPlanSlashCommand{.target_plan_mode = true};
  }
  if (arg == "off") {
    return ParsedPlanSlashCommand{.target_plan_mode = false};
  }
  return ParsedPlanSlashCommand{.target_plan_mode = true,
                                .follow_on_prompt = std::string{arg}};
}

std::optional<std::string> ParseCompactSlashCommand(std::string_view raw) {
  auto is_ws = [](char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
  };
  while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
  while (!raw.empty() && is_ws(raw.back())) raw.remove_suffix(1);
  constexpr std::string_view kPrefix = "/compact";
  if (!raw.starts_with(kPrefix)) return std::nullopt;
  if (raw.size() == kPrefix.size()) return std::string{};
  if (!is_ws(raw[kPrefix.size()])) return std::nullopt;
  raw.remove_prefix(kPrefix.size());
  while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
  return std::string{raw};
}

}  // namespace
Result<void> SessionCoordinator::Impl::SubmitPromptRun(
    const SubmitPrompt& command) {
  if (const auto parsed_plan =
          TryParsePlanSlashCommand(command.prompt, config.plan_mode)) {
    if (!parsed_plan->follow_on_prompt.has_value()) {
      return SubmitSetPlanMode(
          SetPlanMode{.plan_mode = parsed_plan->target_plan_mode});
    }
    if (command.reject_if_busy &&
        (HasActiveWork() || !broker.State().queued_prompts.empty())) {
      return Fail(ErrorCode::kBusy, "Prompt already in progress");
    }
    const auto weak = lifetime.Weak();
    PIKE_TRY(SubmitSetPlanMode(
        SetPlanMode{.plan_mode = parsed_plan->target_plan_mode}));
    if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
      return Ok();
    }
    SubmitPrompt rewritten = command;
    rewritten.prompt = *parsed_plan->follow_on_prompt;
    if (HasActiveWork()) {
      return EnqueuePrompt(rewritten);
    }
    const std::string expanded = ExpandUserPrompt(rewritten.prompt);
    const std::string turn_id = detail::GenerateSessionId();
    last_run_error.reset();
    Publish(PromptAdmitted{.prompt = expanded, .turn_id = turn_id});
    if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
      return Ok();
    }
    StartPromptRun(turn_id, expanded, rewritten.images);
    return Ok();
  }
  if (command.reject_if_busy &&
      (HasActiveWork() || !broker.State().queued_prompts.empty())) {
    return Fail(ErrorCode::kBusy, "Prompt already in progress");
  }
  if (command.images.empty()) {
    if (auto compact_instructions = ParseCompactSlashCommand(command.prompt);
        compact_instructions.has_value()) {
      if (HasActiveWork()) {
        return Fail(ErrorCode::kBusy,
                    "Cannot run /compact while a run is active");
      }
      return SubmitCompact(
          CompactSession{.instructions = std::move(*compact_instructions)});
    }
  }
  if (HasActiveWork()) {
    return EnqueuePrompt(command);
  }
  const auto weak = lifetime.Weak();
  const std::string expanded = ExpandUserPrompt(command.prompt);
  const std::string turn_id = detail::GenerateSessionId();
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = expanded, .turn_id = turn_id});
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
    return Ok();
  }
  StartPromptRun(turn_id, expanded, command.images);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitResumeRun(
    const ResumeRun& /*command*/) {
  if (!coord_detail::HasResumableContext(history)) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot resume run: active branch has no conversation context");
  }
  const auto weak = lifetime.Weak();
  const std::string turn_id = detail::GenerateSessionId();
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = {}, .synthetic = false, .turn_id = turn_id});
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
    return Ok();
  }
  StartResumeRun(turn_id);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchModel(
    const SwitchModel& command) {
  const auto catalog = models.Catalog();
  const auto previous_info = catalog.ResolveModel(config.model);
  const auto selected_info = catalog.ResolveModel(command.model);
  if (previous_info && !selected_info) {
    return Fail(ErrorCode::kNotFound,
                "model '" + command.model +
                    "' has no resolvable metadata in the active model catalog");
  }
  PIKE_ASSIGN_OR_RETURN(const auto selected,
                        catalog.SelectModel(command.model));
  config.model = command.model;
  if (const auto& eff = selected ? selected : selected_info) {
    coord_detail::ApplyModelMetadataToConfig(config, *eff);
  }
  const auto weak = lifetime.Weak();
  const std::string eff_scope{
      pike::ai::PromptCacheScopeName(EffectivePromptCacheScope())};
  if (!history.entries().empty()) {
    PIKE_TRY(CommitRecord(ModelChangeRecord{.provider = config.provider,
                                            .model_id = config.model}));
    if (!weak.Alive()) {
      return Ok();
    }
    if (eff_scope != broker.State().prompt_cache_scope) {
      Publish(SessionSettingsChanged{.prompt_cache_scope = eff_scope});
      if (!weak.Alive()) {
        return Ok();
      }
    }
  } else {
    Publish(SessionSettingsChanged{.provider = config.provider,
                                   .model = config.model,
                                   .prompt_cache_scope = eff_scope});
    if (!weak.Alive()) {
      return Ok();
    }
  }
  PublishUnknownContextDiagnosticIfChanged();
  if (weak.Alive()) {
    PublishTurnTelemetryIfChanged();
  }
  return Ok();
}

void SessionCoordinator::Impl::OnCatalogUpdated() {
  if (broker.State().status == SessionStatus::kClosed) {
    return;
  }
  const auto catalog = models.Catalog();
  const bool is_mock = models.Inference().IsMock();
  const auto available = catalog.AvailableModels();
  if (is_mock && available.empty()) {
    RefreshModelMetadata();
    return;
  }
  const auto resolved =
      !config.model.empty() ? catalog.ResolveModel(config.model) : std::nullopt;
  if ((resolved && coord_detail::IsProviderReadyForModel(
                       catalog, resolved->provider, is_mock)) ||
      HasActiveWork()) {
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
  if (broker.State().status == SessionStatus::kClosed || config.model.empty()) {
    return;
  }
  const auto weak = lifetime.Weak();
  if (const auto info = models.Catalog().ResolveModel(config.model)) {
    const std::string prev = config.provider;
    coord_detail::ApplyModelMetadataToConfig(config, *info);
    if (config.provider != prev) {
      Publish(SessionSettingsChanged{.provider = config.provider});
      if (!weak.Alive()) {
        return;
      }
    }
  } else {
    config.compaction.context_window_tokens = 0;
  }
  PublishUnknownContextDiagnosticIfChanged();
  if (weak.Alive()) {
    PublishTurnTelemetryIfChanged();
  }
}

void SessionCoordinator::Impl::ClearActiveModel() {
  if (broker.State().status == SessionStatus::kClosed) {
    return;
  }
  const auto weak = lifetime.Weak();
  const bool changed = !config.model.empty() || !config.provider.empty() ||
                       !broker.State().model.empty() ||
                       !broker.State().provider.empty();
  config.model.clear();
  config.provider.clear();
  config.compaction.context_window_tokens = 0;
  if (changed) {
    Publish(SessionSettingsChanged{.provider = std::string{},
                                   .model = std::string{}});
    if (!weak.Alive()) {
      return;
    }
  }
  PublishUnknownContextDiagnosticIfChanged();
  if (weak.Alive()) {
    PublishTurnTelemetryIfChanged();
  }
}

Result<std::optional<SessionCoordinator::ModelCycleResult>>
SessionCoordinator::Impl::CycleModel(bool backward) {
  if (broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (HasActiveWork()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot execute command while work is active");
  }
  const auto& snap = broker.State();
  const std::string_view active_id =
      !snap.model.empty() ? snap.model : config.model;
  const auto active_thinking = pike::ai::ParseThinkingLevel(snap.thinking_level)
                                   .value_or(config.thinking);
  const auto plan =
      models.Catalog().PlanModelCycle(active_id, active_thinking, backward);
  if (!plan) {
    return std::optional<SessionCoordinator::ModelCycleResult>{std::nullopt};
  }
  PIKE_TRY(SubmitSwitchModel({.model = plan->model_key}));
  if (plan->set_thinking) {
    PIKE_TRY(SubmitSetThinkingLevel({.level = *plan->set_thinking}));
  }
  return std::optional<SessionCoordinator::ModelCycleResult>{
      {.model = plan->model,
       .thinking_level = plan->effective_thinking,
       .is_scoped = plan->is_scoped}};
}

Result<std::optional<pike::ai::ThinkingLevel>>
SessionCoordinator::Impl::CycleThinkingLevel() {
  if (broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  const auto& snap = broker.State();
  const std::string_view active_id =
      !snap.model.empty() ? snap.model : config.model;
  const auto active_thinking = pike::ai::ParseThinkingLevel(snap.thinking_level)
                                   .value_or(config.thinking);
  const auto next =
      models.Catalog().PlanThinkingCycle(active_id, active_thinking);
  if (!next) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  PIKE_TRY(SubmitSetThinkingLevel({.level = *next}));
  return next;
}

Result<void> SessionCoordinator::Impl::SubmitSetThinkingLevel(
    const SetThinkingLevel& command) {
  pike::ai::ThinkingLevel effective = command.level;
  if (const auto info = models.Catalog().ResolveModel(config.model)) {
    effective = info->ClampThinking(command.level);
  }
  config.thinking = effective;
  const std::string level_name{pike::ai::ThinkingLevelName(effective)};
  if (!history.entries().empty()) {
    PIKE_TRY(
        CommitRecord(ThinkingLevelChangeRecord{.thinking_level = level_name}));
  } else {
    Publish(SessionSettingsChanged{.thinking_level = level_name});
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetCachePolicy(
    const SetCachePolicy& command) {
  if (command.cache_retention.has_value()) {
    config.cache_retention = command.cache_retention;
  }
  if (command.prompt_cache_scope.has_value()) {
    config.prompt_cache_scope = command.prompt_cache_scope;
  } else if (command.clear_prompt_cache_scope) {
    config.prompt_cache_scope.reset();
  }
  const std::string eff_retention{
      pike::ai::CacheRetentionName(EffectiveCacheRetention())};
  const std::string eff_scope{
      pike::ai::PromptCacheScopeName(EffectivePromptCacheScope())};
  if (eff_retention != broker.State().cache_retention ||
      eff_scope != broker.State().prompt_cache_scope) {
    Publish(SessionSettingsChanged{.cache_retention = eff_retention,
                                   .prompt_cache_scope = eff_scope});
  }
  return Ok();
}

pike::AsyncOp SessionCoordinator::Impl::StartToolApproval(
    pike::tools::ToolApprovalRequest request,
    std::move_only_function<
        void(pike::Result<pike::tools::ToolApprovalDecision>)>
        on_complete) {
  auto entry = std::make_shared<PendingInteractionEntry>();
  entry->kind = PendingInteractionEntry::Kind::kToolApproval;
  entry->seq = next_interaction_seq++;
  entry->tool_call_id = !request.parent_tool_call_id.empty()
                            ? request.parent_tool_call_id
                            : request.tool_call_id;
  entry->approval_request = std::move(request);
  entry->approval_complete = std::move(on_complete);
  interaction_queue.push_back(entry);

  const auto weak = lifetime.Weak();
  if (interaction_queue.size() == 1U) {
    AdvanceInteractionQueue();
  }
  if (!weak.Alive() || entry->settled) {
    return {};
  }
  return pike::AsyncOp{
      .op = entry->seq,
      .cancel =
          [weak, entry]() {
            if (entry->settled) {
              return;
            }
            entry->settled = true;
            entry->approval_complete = {};
            Impl* self = weak.Get();
            if (self == nullptr) {
              return;
            }
            std::erase(self->interaction_queue, entry);
            if (entry->opened) {
              self->Publish(InteractionResolved{
                  .interaction_id = entry->interaction_id,
                  .reason = InteractionCloseReason::kInterrupted,
              });
              if (!weak.Alive()) {
                return;
              }
            }
            self->AdvanceInteractionQueue();
          },
  };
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

  auto entry = std::make_shared<PendingInteractionEntry>();
  entry->kind = PendingInteractionEntry::Kind::kMcpElicitation;
  entry->seq = next_interaction_seq++;
  entry->tool_call_id = request.tool_call_id;
  entry->elicitation_request = std::move(request);
  entry->elicitation_complete = std::move(on_complete);
  interaction_queue.push_back(entry);

  const auto weak = lifetime.Weak();
  if (interaction_queue.size() == 1U) {
    AdvanceInteractionQueue();
  }
  if (!weak.Alive() || entry->settled) {
    return {};
  }
  return pike::AsyncOp{
      .op = entry->seq,
      .cancel =
          [weak, entry]() {
            if (entry->settled) {
              return;
            }
            entry->settled = true;
            entry->elicitation_complete = {};
            Impl* self = weak.Get();
            if (self == nullptr) {
              return;
            }
            std::erase(self->interaction_queue, entry);
            if (entry->opened) {
              self->Publish(InteractionResolved{
                  .interaction_id = entry->interaction_id,
                  .reason = InteractionCloseReason::kInterrupted,
              });
              if (!weak.Alive()) {
                return;
              }
            }
            self->AdvanceInteractionQueue();
          },
  };
}

pike::AsyncOp SessionCoordinator::Impl::StartStructuredQuestion(
    pike::tools::StructuredQuestionRequest request,
    std::move_only_function<
        void(pike::Result<pike::tools::StructuredQuestionResponse>)>
        on_complete) {
  if (!config.allow_interactions) {
    if (on_complete) {
      on_complete(
          pike::Fail(pike::ErrorCode::kPermissionDenied,
                     "ask_user is unavailable in non-interactive sessions"));
    }
    return {};
  }
  if (broker.State().status == SessionStatus::kClosed) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kCancelled, "session closed"));
    }
    return {};
  }

  auto entry = std::make_shared<PendingInteractionEntry>();
  entry->kind = PendingInteractionEntry::Kind::kStructuredQuestion;
  entry->seq = next_interaction_seq++;
  entry->tool_call_id = request.tool_call_id;
  entry->question_request = std::move(request);
  entry->question_complete = std::move(on_complete);
  interaction_queue.push_back(entry);

  const auto weak = lifetime.Weak();
  if (interaction_queue.size() == 1U) {
    AdvanceInteractionQueue();
  }
  if (!weak.Alive() || entry->settled) {
    return {};
  }
  return pike::AsyncOp{
      .op = entry->seq,
      .cancel =
          [weak, entry]() {
            if (entry->settled) {
              return;
            }
            entry->settled = true;
            entry->question_complete = {};
            Impl* self = weak.Get();
            if (self == nullptr) {
              return;
            }
            std::erase(self->interaction_queue, entry);
            if (entry->opened) {
              self->Publish(InteractionResolved{
                  .interaction_id = entry->interaction_id,
                  .reason = InteractionCloseReason::kInterrupted,
              });
              if (!weak.Alive()) {
                return;
              }
            }
            self->AdvanceInteractionQueue();
          },
  };
}

void SessionCoordinator::Impl::AdvanceInteractionQueue() {
  if (advancing_interaction_queue) {
    return;
  }
  advancing_interaction_queue = true;
  const auto weak = lifetime.Weak();

  while (weak.Alive() && !interaction_queue.empty()) {
    std::shared_ptr<PendingInteractionEntry> front = interaction_queue.front();
    if (front->settled) {
      interaction_queue.pop_front();
      continue;
    }
    if (front->opened) {
      break;
    }
    if (front->kind == PendingInteractionEntry::Kind::kToolApproval) {
      const pike::tools::PolicyDisposition disp =
          pipeline.EvaluateApprovalRequest(front->approval_request);
      if (disp == pike::tools::PolicyDisposition::kAllow) {
        interaction_queue.pop_front();
        front->settled = true;
        if (auto cb = std::move(front->approval_complete)) {
          cb(pike::tools::ToolApprovalDecision{
              .kind = pike::tools::ToolApprovalDecisionKind::kAccept});
        }
        continue;
      }
      if (disp == pike::tools::PolicyDisposition::kDeny) {
        interaction_queue.pop_front();
        front->settled = true;
        if (auto cb = std::move(front->approval_complete)) {
          cb(pike::Fail(pike::ErrorCode::kPermissionDenied,
                        "Tool '" + front->approval_request.tool_name +
                            "' is denied by execution policy."));
        }
        continue;
      }
      front->interaction_id = "int_" + std::to_string(next_interaction_id++);
      front->turn_id = broker.State().active_turn_id;
      front->opened = true;
      Publish(InteractionOpened{
          .interaction =
              PendingInteraction{
                  .interaction_id = front->interaction_id,
                  .turn_id = front->turn_id,
                  .tool_call_id = front->tool_call_id,
                  .payload =
                      ToolApprovalInteraction{.request =
                                                  front->approval_request},
              },
      });
    } else if (front->kind == PendingInteractionEntry::Kind::kMcpElicitation) {
      // MCP elicitation/create MUST NEVER be auto-approved by Pike.
      front->interaction_id = "int_" + std::to_string(next_interaction_id++);
      front->turn_id = broker.State().active_turn_id;
      front->opened = true;
      Publish(InteractionOpened{
          .interaction =
              PendingInteraction{
                  .interaction_id = front->interaction_id,
                  .turn_id = front->turn_id,
                  .tool_call_id = front->tool_call_id,
                  .payload =
                      McpElicitationInteraction{.request =
                                                    front->elicitation_request},
              },
      });
    } else {
      front->interaction_id = "int_" + std::to_string(next_interaction_id++);
      front->turn_id = broker.State().active_turn_id;
      front->opened = true;
      Publish(InteractionOpened{
          .interaction =
              PendingInteraction{
                  .interaction_id = front->interaction_id,
                  .turn_id = front->turn_id,
                  .tool_call_id = front->tool_call_id,
                  .payload =
                      StructuredQuestionInteraction{
                          .request = front->question_request},
              },
      });
    }
    if (!weak.Alive()) {
      return;
    }
    if (front->settled) {
      continue;
    }
    break;
  }
  if (weak.Alive()) {
    advancing_interaction_queue = false;
  }
}

void SessionCoordinator::Impl::ReevaluateOpenApproval() {
  const auto weak = lifetime.Weak();
  if (interaction_queue.empty()) {
    return;
  }
  std::shared_ptr<PendingInteractionEntry> front = interaction_queue.front();
  if (front->settled || !front->opened) {
    AdvanceInteractionQueue();
    return;
  }
  if (front->kind != PendingInteractionEntry::Kind::kToolApproval) {
    // Policy changes never auto-approve or auto-resolve MCP elicitations.
    return;
  }
  const pike::tools::PolicyDisposition disp =
      pipeline.EvaluateApprovalRequest(front->approval_request);
  if (disp == pike::tools::PolicyDisposition::kAsk) {
    return;
  }
  interaction_queue.pop_front();
  front->settled = true;
  auto cb = std::move(front->approval_complete);
  if (disp == pike::tools::PolicyDisposition::kAllow) {
    Publish(InteractionResolved{
        .interaction_id = front->interaction_id,
        .reason = InteractionCloseReason::kPolicyChanged,
        .resolution =
            ToolApprovalResolution{
                .decision =
                    {.kind = pike::tools::ToolApprovalDecisionKind::kAccept},
            },
    });
    if (!weak.Alive()) {
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled, "session destroyed"));
      }
      return;
    }
    if (cb) {
      cb(pike::tools::ToolApprovalDecision{
          .kind = pike::tools::ToolApprovalDecisionKind::kAccept});
    }
  } else {
    Publish(InteractionResolved{
        .interaction_id = front->interaction_id,
        .reason = InteractionCloseReason::kPolicyChanged,
        .resolution = std::nullopt,
    });
    if (!weak.Alive()) {
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled, "session destroyed"));
      }
      return;
    }
    if (cb) {
      cb(pike::Fail(pike::ErrorCode::kPermissionDenied,
                    "Tool '" + front->approval_request.tool_name +
                        "' denied by updated execution policy."));
    }
  }
  if (weak.Alive()) {
    AdvanceInteractionQueue();
  }
}

void SessionCoordinator::Impl::CancelAllPendingInteractions(
    InteractionCloseReason reason, bool publish) {
  const auto weak = lifetime.Weak();
  auto pending = std::move(interaction_queue);
  interaction_queue.clear();
  for (std::shared_ptr<PendingInteractionEntry>& entry : pending) {
    if (!entry || entry->settled) {
      continue;
    }
    entry->settled = true;
    auto approval_cb = std::move(entry->approval_complete);
    auto elicitation_cb = std::move(entry->elicitation_complete);
    auto question_cb = std::move(entry->question_complete);
    if (publish && entry->opened && weak.Alive()) {
      Publish(InteractionResolved{
          .interaction_id = entry->interaction_id,
          .reason = reason,
      });
    }
    if (approval_cb) {
      approval_cb(
          pike::Fail(pike::ErrorCode::kCancelled, "interaction cancelled"));
    }
    if (elicitation_cb) {
      elicitation_cb(
          pike::Fail(pike::ErrorCode::kCancelled, "interaction cancelled"));
    }
    if (question_cb) {
      question_cb(
          pike::Fail(pike::ErrorCode::kCancelled, "interaction cancelled"));
    }
  }
}

Result<void> SessionCoordinator::Impl::SubmitSetExecutionPolicy(
    const SetExecutionPolicy& command) {
  const auto weak = lifetime.Weak();
  config.execution_policy = command.policy;
  pipeline.SetExecutionPolicy(command.policy);
  Publish(ExecutionPolicyChanged{.policy = command.policy});
  if (!weak.Alive()) {
    return Ok();
  }
  ReevaluateOpenApproval();
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetPlanMode(
    const SetPlanMode& command) {
  if (command.plan_mode == config.plan_mode) {
    return Ok();
  }
  const auto weak = lifetime.Weak();
  config.plan_mode = command.plan_mode;
  pipeline.SetPlanMode(command.plan_mode);
  PIKE_TRY(CommitRecord(MakePlanModeDeltaRecord(command.plan_mode)));
  if (!weak.Alive()) {
    return Ok();
  }
  Publish(PlanModeChanged{.plan_mode = command.plan_mode});
  if (!weak.Alive()) {
    return Ok();
  }
  ReevaluateOpenApproval();
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitResolveInteraction(
    const ResolveInteraction& command) {
  if (command.interaction_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "interaction_id must not be empty");
  }
  if (interaction_queue.empty() || !interaction_queue.front()->opened ||
      interaction_queue.front()->settled ||
      interaction_queue.front()->interaction_id != command.interaction_id) {
    return Fail(ErrorCode::kNotFound, "no pending interaction with id '" +
                                          command.interaction_id + "'");
  }

  std::shared_ptr<PendingInteractionEntry> front = interaction_queue.front();
  if (front->kind == PendingInteractionEntry::Kind::kMcpElicitation) {
    const auto* elic_res =
        std::get_if<McpElicitationResolution>(&command.resolution);
    if (elic_res == nullptr) {
      return Fail(ErrorCode::kInvalidArgument,
                  "resolution payload kind does not match pending interaction");
    }
    const pike::tools::McpElicitationResponse response = elic_res->response;
    if (response.action == pike::tools::McpElicitationAction::kAccept &&
        response.content_json.has_value() && !response.content_json->empty()) {
      auto parsed =
          pike::json::ParseDoc(pike::TrimAscii(*response.content_json));
      if (!parsed.has_value() || !parsed->Root().IsObject()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "mcp_elicitation content_json must be a valid JSON object");
      }
    }

    const auto weak = lifetime.Weak();
    interaction_queue.pop_front();
    front->settled = true;
    auto cb = std::move(front->elicitation_complete);

    Publish(InteractionResolved{
        .interaction_id = front->interaction_id,
        .reason = InteractionCloseReason::kResponded,
        .resolution = command.resolution,
    });
    if (!weak.Alive()) {
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled, "session destroyed"));
      }
      return Ok();
    }
    if (cb) {
      cb(response);
    }
    if (weak.Alive()) {
      AdvanceInteractionQueue();
    }
    return Ok();
  }

  if (front->kind == PendingInteractionEntry::Kind::kStructuredQuestion) {
    const auto* sq_res =
        std::get_if<StructuredQuestionResolution>(&command.resolution);
    if (sq_res == nullptr) {
      return Fail(ErrorCode::kInvalidArgument,
                  "resolution payload kind does not match pending interaction");
    }
    const pike::tools::StructuredQuestionResponse response = sq_res->response;
    // Validate BEFORE popping/settling so invalid answers leave the pending
    // interaction open for retry.
    PIKE_TRY(pike::tools::ValidateStructuredQuestionResponse(
        front->question_request, response));

    const auto weak = lifetime.Weak();
    interaction_queue.pop_front();
    front->settled = true;
    auto cb = std::move(front->question_complete);

    const bool cancelled =
        response.outcome == pike::tools::StructuredQuestionOutcome::kCancelled;
    const InteractionCloseReason close_reason =
        cancelled ? InteractionCloseReason::kInterrupted
                  : InteractionCloseReason::kResponded;
    Publish(InteractionResolved{
        .interaction_id = front->interaction_id,
        .reason = close_reason,
        .resolution = command.resolution,
    });
    if (!weak.Alive()) {
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled, "session destroyed"));
      }
      return Ok();
    }
    if (cancelled) {
      (void)SubmitInterruptRun(InterruptRun{});
      if (cb) {
        cb(response);
      }
      return Ok();
    }
    if (cb) {
      cb(response);
    }
    if (weak.Alive()) {
      AdvanceInteractionQueue();
    }
    return Ok();
  }

  const auto* approval_res =
      std::get_if<ToolApprovalResolution>(&command.resolution);
  if (approval_res == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "resolution payload kind does not match pending interaction");
  }

  const auto weak = lifetime.Weak();
  interaction_queue.pop_front();
  front->settled = true;
  auto cb = std::move(front->approval_complete);

  const pike::tools::ToolApprovalDecision decision = approval_res->decision;
  if (decision.kind ==
      pike::tools::ToolApprovalDecisionKind::kAcceptForSession) {
    if (!decision.session_grants.empty()) {
      pipeline.AddSessionGrants(decision.session_grants);
    } else {
      pipeline.AddSessionGrants(
          front->approval_request.proposed_session_grants);
    }
  }

  const InteractionCloseReason close_reason =
      decision.kind == pike::tools::ToolApprovalDecisionKind::kCancel
          ? InteractionCloseReason::kInterrupted
          : InteractionCloseReason::kResponded;
  Publish(InteractionResolved{
      .interaction_id = front->interaction_id,
      .reason = close_reason,
      .resolution = command.resolution,
  });
  if (!weak.Alive()) {
    if (cb) {
      cb(pike::Fail(pike::ErrorCode::kCancelled, "session destroyed"));
    }
    return Ok();
  }

  if (decision.kind == pike::tools::ToolApprovalDecisionKind::kCancel) {
    (void)SubmitInterruptRun(InterruptRun{});
    if (cb) {
      cb(decision);
    }
    return Ok();
  }

  if (cb) {
    cb(decision);
  }
  if (weak.Alive()) {
    AdvanceInteractionQueue();
  }
  return Ok();
}

CompactionConfig SessionCoordinator::Impl::EffectiveCompactionConfig() const {
  std::string provider = config.provider;
  std::string model_id = config.model;
  if (const auto info = models.Catalog().ResolveModel(config.model)) {
    if (!info->provider.empty()) {
      provider = info->provider;
    }
    if (!info->id.empty()) {
      model_id = info->id;
    }
  }
  return config.compaction.ResolvedForModel(provider, model_id);
}

pike::ai::CacheRetention SessionCoordinator::Impl::EffectiveCacheRetention()
    const noexcept {
  return coord_detail::ResolveEffectiveCacheRetention(config,
                                                      current_resources);
}

pike::ai::PromptCacheScope SessionCoordinator::Impl::EffectivePromptCacheScope()
    const {
  return coord_detail::ResolveEffectivePromptCacheScope(config, models,
                                                        current_resources);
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
        return RunCompactionCommit(
            EffectiveCompactionConfig(), history, models.Inference(),
            {.reason = "manual",
             .provider = config.provider,
             .model = config.model,
             .system_prompt = config.system_prompt,
             .fallback_tools = pipeline.ToolSchemas(),
             .custom_instructions = std::move(instructions),
             .reemit_active_plan_mode = config.plan_mode},
            [weak]() { return weak.Alive(); },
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

Result<void> SessionCoordinator::Impl::SubmitStopBackgroundJob(
    const StopBackgroundJob& command) {
  const auto weak = lifetime.Weak();
  auto track_stop = [&](auto task) {
    const std::uint64_t stop_id = next_bg_stop_id++;
    auto done = std::make_shared<bool>(false);
    pike::AsyncOp op = pike::StartTask(
        loop, std::move(task), [weak, stop_id, done](const auto&) {
          *done = true;
          if (Impl* self = weak.Get()) {
            self->active_bg_stop_ops.erase(stop_id);
          }
        });
    if (!*done && weak.Alive()) {
      active_bg_stop_ops.emplace(stop_id, std::move(op));
    }
  };
  if (!command.job_id.empty()) {
    const auto active = pipeline.ActiveBackgroundJobs();
    if (std::none_of(active.begin(), active.end(), [&](const auto& s) {
          return s.job_id == command.job_id;
        })) {
      return Fail(ErrorCode::kNotFound,
                  "unknown background job '" + command.job_id + "'");
    }
    track_stop(pipeline.StopBackgroundJob(command.job_id));
    return Ok();
  }
  if (pipeline.HasActiveBackgroundJobs()) {
    track_stop(pipeline.StopAllBackgroundJobs());
  }
  return Ok();
}

void SessionCoordinator::Impl::TerminateBackgroundJobsForLeave(
    std::string_view reason, bool publish_patches) {
  const auto weak = lifetime.Weak();
  auto pending_stops = std::exchange(active_bg_stop_ops, {});
  for (auto& [_, op] : pending_stops) {
    op.Cancel();
  }
  if (publish_patches && !weak.Alive()) {
    return;
  }
  const auto terminated = pipeline.TerminateAllBackgroundJobsForTeardown(true);
  if (terminated.empty() || (publish_patches && !weak.Alive())) {
    return;
  }
  RuntimeContextDeltaRecord note{
      .kind = "background_job_cleanup",
      .content =
          coord_detail::FormatBackgroundJobCleanupNote(terminated, reason),
      .timestamp_ms = detail::NowMs(),
  };
  if (publish_patches) {
    for (const auto& job : terminated) {
      Publish(
          BackgroundJobFinished{.job = {.job_id = job.job_id,
                                        .tool_call_id = job.tool_call_id,
                                        .display_command = job.display_command,
                                        .execution_stop = "aborted",
                                        .success = false,
                                        .stopped_by_request = true,
                                        .spill_path = job.spill_path}});
      if (!weak.Alive()) {
        return;
      }
    }
    (void)CommitRecord(std::move(note));
  } else {
    (void)history.Append(std::move(note));
  }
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
        std::string output = coord_detail::UserBashOutput(outcome);
        const bool cancelled =
            outcome.reason == pike::ProcDriver::ExitReason::kCancelled;
        if (cancelled) {
          if (!output.empty() && output.back() != '\n') {
            output += '\n';
          }
          output += "Operation aborted";
        }
        const bool exited =
            outcome.reason == pike::ProcDriver::ExitReason::kExited;
        Impl::FinalizeUserBash(
            weak,
            {.command = cmd,
             .output = std::move(output),
             .exit_code = exited ? outcome.exit_code : -1,
             .success = exited && outcome.exit_code == 0,
             .cancelled = cancelled,
             .truncated = outcome.stdout_truncated || outcome.stderr_truncated,
             .exclude_from_context = exclude,
             .timestamp_ms = detail::NowMs()},
            req_id);
      });
  if (!spawned) {
    active_user_bash.Clear(gen);
    return std::unexpected(spawned.error());
  }
  if (weak.Alive() && active_user_bash.IsCurrent(gen)) {
    active_user_bash.AttachCancel(
        gen, [weak, op = *spawned, cmd = command.command, exclude,
              req_id = command.request_id]() {
          Impl* self = weak.Get();
          if (!self) {
            return;
          }
          (void)self->user_bash_procs.Cancel(op);
          Impl::FinalizeUserBash(weak,
                                 {.command = cmd,
                                  .output = "Operation aborted",
                                  .exit_code = -1,
                                  .success = false,
                                  .cancelled = true,
                                  .exclude_from_context = exclude,
                                  .timestamp_ms = detail::NowMs()},
                                 req_id);
        });
  }
  return Ok();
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
  if (command.clear_user_queue) {
    ClearUserQueuedPrompts();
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
  active_branch_summary.Cancel();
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
  CancelAllPendingInteractions(InteractionCloseReason::kInterrupted, true);
  return Ok();
}

Result<void> SessionCoordinator::Impl::CompleteSwitchBranch(
    const std::string& target_id, const std::string& previous_leaf,
    bool stop_background_jobs, std::string summary,
    std::optional<pike::ai::TokenUsage> usage) {
  const auto weak = lifetime.Weak();
  if (stop_background_jobs) {
    TerminateBackgroundJobsForLeave("switch_branch", true);
    if (!weak.Alive()) {
      return Ok();
    }
  }
  if (target_id.empty()) {
    history.ResetCursor();
  } else {
    PIKE_TRY(history.Fork(target_id));
  }
  if (!history.entries().empty()) {
    PIKE_TRY(CommitRecord(BranchHeadRecord{
        .target_id = target_id.empty() ? std::nullopt
                                       : std::optional<std::string>{target_id},
    }));
    if (!weak.Alive()) {
      return Ok();
    }
  }
  const SessionContextSettings ctx = history.ContextSettings();
  const std::string next_provider =
      !ctx.provider.empty() ? ctx.provider : baseline_provider;
  const std::string next_model =
      !ctx.model_id.empty() ? ctx.model_id : baseline_model;
  const std::string next_thinking =
      !ctx.thinking_level.empty()
          ? ctx.thinking_level
          : std::string{pike::ai::ThinkingLevelName(baseline_thinking)};
  config.provider = next_provider;
  config.model = next_model;
  if (!config.model.empty()) {
    if (const auto info = models.Catalog().ResolveModel(config.model)) {
      coord_detail::ApplyModelMetadataToConfig(config, *info);
    }
  }
  config.thinking =
      pike::ai::ParseThinkingLevel(next_thinking).value_or(baseline_thinking);
  const bool next_plan_mode = ReplayPlanModeFromLineage(history.ActiveLineage())
                                  .value_or(baseline_plan_mode);
  config.plan_mode = next_plan_mode;
  pipeline.SetPlanMode(next_plan_mode);

  auto next_lineage = coord_detail::ProjectLineage(history.LineageIds());
  ReadModelBase preview{.lineage = next_lineage,
                        .records = broker.State().records};
  auto next_todo = ReplayTodoList(preview);
  auto next_plan = ReplayProposedPlan(preview);

  Publish(BranchSwitched{
      .active_cursor = std::string{history.active_cursor()},
      .lineage = std::move(next_lineage),
      .session_name = history.SessionName(),
      .provider = next_provider,
      .model = next_model,
      .thinking_level = next_thinking,
      .plan_mode = next_plan_mode,
      .todo_list = std::move(next_todo),
      .proposed_plan = std::move(next_plan),
      .has_planning_state = true,
      .compaction_count = history.CompactionCount(),
  });
  if (!weak.Alive()) {
    return Ok();
  }
  last_assistant_cache_retention.reset();
  const auto branch_turn =
      coord_detail::LatestActiveLineageTurnId(broker.State());
  PublishTurnTelemetryIfChanged(
      branch_turn ? std::optional<std::string_view>{*branch_turn}
                  : std::optional<std::string_view>{""});
  if (!weak.Alive()) {
    return Ok();
  }
  if (!summary.empty()) {
    const bool from_model = usage.has_value();
    PIKE_TRY(CommitRecord(BranchSummaryRecord{
        .summary = std::move(summary),
        .source_branch_id = std::string{history.session_id()},
        .source_record_id = previous_leaf.empty() ? "root" : previous_leaf,
        .usage = std::move(usage),
        .provider = from_model ? config.provider : std::string{},
        .model = from_model ? config.model : std::string{},
    }));
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchBranch(
    const SwitchBranch& value) {
  const auto weak = lifetime.Weak();
  PIKE_TRY(EnsureFullHistoryLoaded());
  if (!weak.Alive()) {
    return Ok();
  }
  PIKE_ASSIGN_OR_RETURN(
      std::string resolved_target_id,
      coord_detail::ResolveSwitchBranchTarget(history, value));
  active_branch_summary.Cancel();
  const std::string previous_leaf{history.active_cursor()};

  if (!value.generate_summary || !value.summary.empty()) {
    return CompleteSwitchBranch(resolved_target_id, previous_leaf,
                                value.stop_background_jobs, value.summary,
                                std::nullopt);
  }
  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  BranchSummaryRequest req{
      .model = config.model,
      .old_leaf_id = previous_leaf,
      .target_id = resolved_target_id,
      .custom_instructions = value.summary_instructions,
      .reserve_tokens =
          broker.State().resources.settings.tui.branch_summary.reserve_tokens,
  };
  (void)active_branch_summary.Start(
      loop,
      [this, req = std::move(req)](pike::CancelToken token) mutable {
        return ContextCompaction{config.compaction}.SummarizeBranch(
            history, models.Inference(), std::move(req), std::move(token));
      },
      [weak, sync_result, target_id = std::move(resolved_target_id),
       previous_leaf, stop_bg = value.stop_background_jobs](
          Result<std::optional<BranchSummaryResult>> outcome) mutable {
        Impl* self = weak.Get();
        if (!self) {
          return;
        }
        if (!outcome) {
          if (outcome.error().code != ErrorCode::kCancelled) {
            self->last_run_error = outcome.error();
          }
          *sync_result = std::unexpected(std::move(outcome.error()));
          self->MaybeStartNextQueuedPrompt();
          return;
        }
        auto done_res =
            *outcome
                ? self->CompleteSwitchBranch(target_id, previous_leaf, stop_bg,
                                             std::move((*outcome)->summary),
                                             std::move((*outcome)->usage))
                : self->CompleteSwitchBranch(target_id, previous_leaf, stop_bg,
                                             {}, std::nullopt);
        self = weak.Get();
        if (self == nullptr) {
          return;
        }
        if (!done_res) {
          self->last_run_error = done_res.error();
        }
        *sync_result = std::move(done_res);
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
  return SubmitReloadResources({});
}

Result<void> SessionCoordinator::Impl::SubmitReloadResources(
    const ReloadResources& /*command*/) {
  CancelInFlightMcpWork();
  EnsureResourceLoader();
  if (config.offload_pool != nullptr && !config.offload_pool->IsInline()) {
    const auto weak = lifetime.Weak();
    auto opts = resource_loader->options();
    (void)active_reload.Start(
        loop,
        [this, opts = std::move(opts)](pike::CancelToken token) mutable {
          return coord_detail::RunOffloadedResourceReload(
              *config.offload_pool, std::move(opts), session_trust_override,
              std::move(token));
        },
        [weak](pike::Result<pike::config::ResourceSnapshot> loaded) {
          Impl* self = weak.Get();
          if (!self) {
            return;
          }
          if (!loaded) {
            if (loaded.error().code != ErrorCode::kCancelled) {
              self->last_run_error = loaded.error();
            }
            self->MaybeStartNextQueuedPrompt();
            return;
          }
          self->FinishReloadWithSnapshot(std::move(*loaded));
        });
    return Ok();
  }
  PIKE_ASSIGN_OR_RETURN(auto next, resource_loader->Reload());
  FinishReloadWithSnapshot(std::move(next));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitManageMcp(
    const ManageMcp& command) {
  auto snap_servers = [&]() {
    return config.mcp_runtime != nullptr ? config.mcp_runtime->SnapshotServers()
                                         : broker.State().mcp_servers;
  };
  if (command.action == McpAction::kSync) {
    RebuildSystemPromptSections();
    PublishMcpState(McpStateUpdated{.servers = snap_servers(),
                                    .status_message = command.status_message});
    return Ok();
  }
  if (command.action == McpAction::kStatus) {
    auto servers = snap_servers();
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
  if (config.mcp_runtime == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP management is not configured on this runtime");
  }
  const std::uint64_t gen = active_mcp.Begin();
  const auto weak = lifetime.Weak();
  auto cancel = config.mcp_runtime->StartManage(
      command, [weak, gen](pike::Result<std::string> res) {
        Impl* self = weak.Get();
        if (!self || !self->active_mcp.IsCurrent(gen)) {
          return;
        }
        self->active_mcp.Clear(gen);
        self->RebuildSystemPromptSections();
        self->PublishMcpState(McpStateUpdated{
            .servers = self->config.mcp_runtime
                           ? self->config.mcp_runtime->SnapshotServers()
                           : std::vector<pike::tools::McpServerSnapshot>{},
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
  if (config.mcp_runtime == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP reconciliation is not configured on this runtime");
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
      config.mcp_runtime == nullptr ||
      broker.State().status == SessionStatus::kClosed) {
    return;
  }
  ReconcileMcpServers next = std::move(pending_reconciles.front());
  pending_reconciles.pop_front();
  const std::uint64_t gen = active_reconcile.Begin();
  const auto weak = lifetime.Weak();
  auto cancel = config.mcp_runtime->StartReconcile(
      next, [weak, gen](pike::Result<pike::tools::McpReconcileResult> res) {
        Impl* self = weak.Get();
        if (!self || !self->active_reconcile.IsCurrent(gen)) {
          return;
        }
        self->active_reconcile.Clear(gen);
        self->RebuildSystemPromptSections();
        auto servers = self->config.mcp_runtime
                           ? self->config.mcp_runtime->SnapshotServers()
                           : std::vector<pike::tools::McpServerSnapshot>{};
        std::string status_msg =
            res ? coord_detail::FormatMcpStartupStatus(servers)
                : pike::FormatError(res.error());
        self->PublishMcpState(
            McpStateUpdated{.servers = std::move(servers),
                            .status_message = std::move(status_msg)});
        self = weak.Get();
        if (!self) {
          return;
        }
        if (res && res->topology_changed && self->HasCommittedGenesis()) {
          RuntimeContextDeltaRecord delta{
              .kind = "mcp_topology_changed",
              .content = std::move(res->topology_summary),
              .timestamp_ms = detail::NowMs(),
          };
          auto sections = self->config.system_prompt_sections;
          if (!self->active_run) {
            if (auto id = self->CommitRecord(delta); id && !id->empty()) {
              self->RecordPromptSections(std::move(*id), std::move(sections));
            }
          } else {
            self->pending_mcp_topology_deltas.emplace_back(std::move(delta),
                                                           std::move(sections));
          }
        }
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
  const std::string cwd = (current_resources && !current_resources->cwd.empty())
                              ? current_resources->cwd
                              : std::string{history.cwd()};
  auto reloaded = pike::config::LoadSettings(
      cwd, config_dir, current_resources && current_resources->trust.trusted);
  const auto merged = reloaded.merged;
  if (current_resources) {
    current_resources->settings = std::move(reloaded);
  }
  SessionSettingsChanged ev{.user_settings = merged};
  if (command.patch.steering_mode) {
    config.steering_mode = merged.steering_mode;
    ev.steering_mode = coord_detail::QueueModeName(config.steering_mode);
  }
  if (command.patch.follow_up_mode) {
    config.follow_up_mode = merged.follow_up_mode;
    ev.follow_up_mode = coord_detail::QueueModeName(config.follow_up_mode);
  }
  if (command.patch.auto_compaction_enabled) {
    config.compaction.enabled = merged.compaction.enabled;
    ev.auto_compaction_enabled = config.compaction.enabled;
  }
  if (command.patch.auto_retry_enabled) {
    config.auto_retry_enabled = merged.retry.enabled;
    if (!config.env_recovery_max_retries) {
      config.recovery.max_retries =
          merged.retry.enabled ? merged.retry.max_retries : 0;
    }
    ev.auto_retry_enabled = config.auto_retry_enabled;
  }
  const auto weak = lifetime.Weak();
  Publish(std::move(ev));
  if (weak.Alive() && command.patch.auto_compaction_enabled) {
    PublishTurnTelemetryIfChanged();
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::Submit(const SessionCommand& command) {
  const auto admission = coord_detail::AdmissionFor(command);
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
          [&](const StopBackgroundJob& c) {
            return SubmitStopBackgroundJob(c);
          },
          [&](const SwitchModel& c) { return SubmitSwitchModel(c); },
          [&](const SetThinkingLevel& c) { return SubmitSetThinkingLevel(c); },
          [&](const SetCachePolicy& c) { return SubmitSetCachePolicy(c); },
          [&](const SetExecutionPolicy& c) {
            return SubmitSetExecutionPolicy(c);
          },
          [&](const SetPlanMode& c) { return SubmitSetPlanMode(c); },
          [&](const ResolveInteraction& c) {
            return SubmitResolveInteraction(c);
          },
          [&](const CompactSession& c) { return SubmitCompact(c); },
          [&](const SetAutoCompaction& c) -> Result<void> {
            const auto weak = lifetime.Weak();
            config.compaction.enabled = c.enabled;
            Publish(
                SessionSettingsChanged{.auto_compaction_enabled = c.enabled});
            if (!weak.Alive()) {
              return Ok();
            }
            PublishUnknownContextDiagnosticIfChanged();
            if (weak.Alive()) {
              PublishTurnTelemetryIfChanged();
            }
            return Ok();
          },
          [&](const SetQueueMode& c) -> Result<void> {
            SessionSettingsChanged patch;
            if (c.steering_mode) {
              config.steering_mode = *c.steering_mode;
              patch.steering_mode =
                  coord_detail::QueueModeName(config.steering_mode);
            }
            if (c.follow_up_mode) {
              config.follow_up_mode = *c.follow_up_mode;
              patch.follow_up_mode =
                  coord_detail::QueueModeName(config.follow_up_mode);
            }
            Publish(std::move(patch));
            return Ok();
          },
          [&](const SetAutoRetry& c) -> Result<void> {
            config.auto_retry_enabled = c.enabled;
            Publish(SessionSettingsChanged{.auto_retry_enabled = c.enabled});
            return Ok();
          },
          [&](const AbortRetry&) -> Result<void> {
            AbortActiveRetry();
            return Ok();
          },
          [&](const ClearQueuedPrompts&) -> Result<void> {
            ClearUserQueuedPrompts();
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
            CancelAllPendingInteractions(InteractionCloseReason::kSessionClosed,
                                         true);
            if (!weak.Alive()) {
              return Ok();
            }
            pipeline.ClearSessionGrants();
            TerminateBackgroundJobsForLeave("session_closed", true);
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
  return std::make_unique<SessionCoordinator>(
      PassKey{}, std::make_unique<Impl>(loop, models, pipeline,
                                        std::move(owned), std::move(config)));
}

SessionCoordinator::SessionCoordinator(PassKey, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {
  impl_->coordinator_lifetime.Reset(this);
}

SessionCoordinator::~SessionCoordinator() {
  impl_->coordinator_lifetime.Invalidate();
  impl_->lifetime.Invalidate();
  impl_->catalog_subscription.Reset();
  impl_->pipeline.SetBackgroundJobStartedObserver({});
  impl_->pipeline.SetBackgroundJobCompletedObserver({});
  impl_->pipeline.SetApprovalHandler({});
  impl_->pipeline.SetQuestionHandler({});
  impl_->CancelAllPendingInteractions(InteractionCloseReason::kSessionClosed,
                                      false);
  impl_->TerminateBackgroundJobsForLeave("session_teardown", false);
  impl_->ShutdownActiveRun();
  impl_->active_user_bash.Cancel();
  impl_->active_compact.Cancel();
  impl_->active_branch_summary.Cancel();
  impl_->CancelInFlightMcpWork();
  (void)impl_->user_bash_procs.CancelAll();
}

Result<void> SessionCoordinator::Submit(const SessionCommand& command) {
  return impl_->Submit(command);
}
bool SessionCoordinator::HasActiveWork() const noexcept {
  return impl_->HasActiveWork();
}
bool SessionCoordinator::turn_settled() const noexcept {
  return impl_->broker.State().turn_settled();
}
bool SessionCoordinator::has_active_background_jobs() const noexcept {
  return impl_->broker.State().has_active_background_jobs() ||
         impl_->pipeline.HasActiveBackgroundJobs();
}
bool SessionCoordinator::quiescent() const noexcept {
  return turn_settled() && !has_active_background_jobs();
}
std::optional<pike::Error> SessionCoordinator::LastRunError() const {
  return impl_->last_run_error;
}
const ReadModelBase& SessionCoordinator::Snapshot() const noexcept {
  return impl_->broker.State();
}
std::optional<pike::ai::ModelInfo> SessionCoordinator::CurrentModelInfo()
    const {
  return impl_->models.Catalog().ResolveModel(impl_->config.model);
}
Result<std::optional<SessionCoordinator::ModelCycleResult>>
SessionCoordinator::CycleModel(bool backward) {
  return impl_->CycleModel(backward);
}
Result<std::optional<pike::ai::ThinkingLevel>>
SessionCoordinator::CycleThinkingLevel() {
  return impl_->CycleThinkingLevel();
}
Result<void> SessionCoordinator::EnsureFullHistoryLoaded() {
  return impl_->EnsureFullHistoryLoaded();
}

Result<bool> SessionCoordinator::HasTurnOnActiveBranch(
    std::string_view turn_id) {
  return impl_->HasTurnOnActiveBranch(turn_id);
}
Result<SessionCoordinator::InjectHistoryResult>
SessionCoordinator::InjectHistory(const session::InjectHistory& command) {
  return impl_->SubmitInjectHistory(command);
}

Result<ForkSnapshotResult> SessionCoordinator::ForkSnapshot(
    const ForkSnapshotRequest& request) const {
  return impl_->history.ForkSnapshot(request);
}
ReadModelSubscription SessionCoordinator::Subscribe(
    std::function<void(const ReadModelEvent&)> live) {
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

// ---- SessionMcpAttachment ---------------------------------------------------

struct SessionMcpAttachment::Impl {
  struct StartupWaiter {
    pike::OpId op{0};
    bool cancelled{false};
    std::move_only_function<void(Status)> callback{};
  };

  class PortImpl final : public McpRuntimePort {
   public:
    explicit PortImpl(Impl& owner) noexcept : owner_(owner) {}
    std::vector<pike::tools::McpServerSnapshot> SnapshotServers()
        const override {
      return owner_.mcp_host.ServerSnapshots();
    }
    std::string RenderServersSection() const override {
      return owner_.mcp_host.RenderMcpServersSection();
    }
    bool HasTools() const noexcept override {
      return owner_.mcp_host.HasTools();
    }
    pike::AsyncOp StartWaitReady(ReadinessCallback done) override {
      return owner_.WatchStartup(std::move(done));
    }
    std::move_only_function<void()> StartReload(bool project_trusted,
                                                ReloadCallback done) override {
      return owner_.HandleReload(project_trusted, std::move(done));
    }
    std::move_only_function<void()> StartManage(const ManageMcp& command,
                                                ManageCallback done) override {
      return owner_.HandleManage(command, std::move(done));
    }
    std::move_only_function<void()> StartReconcile(
        const ReconcileMcpServers& command, ReconcileCallback done) override {
      return owner_.HandleReconcile(command, std::move(done));
    }

   private:
    Impl& owner_;
  };

  pike::EventLoop& loop;
  SessionMcpOptions options;
  SessionCoordinator* coordinator{nullptr};
  pike::tools::McpElicitationHandler on_elicitation{};
  pike::tools::ToolPipeline* pipeline{nullptr};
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
  ReadModelSubscription lifecycle_sub{};
  pike::LifetimeOwner<Impl> lifetime{this};
  bool stopped{false};
  bool host_active{false};
  PortImpl port{*this};

  Impl(pike::EventLoop& loop_ref, SessionMcpOptions opts,
       std::vector<pike::tools::McpServerDefinition> explicit_srvs)
      : loop(loop_ref),
        options(std::move(opts)),
        explicit_servers(std::move(explicit_srvs)) {}

  ~Impl() { ShutdownHost(); }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  [[nodiscard]] bool IsMcpDisabled() const noexcept {
    return options.mode == SessionMcpMode::kDisabled;
  }

  void FinishStartup(Status status) {
    last_startup_status = status;
    auto waiters = std::exchange(startup_waiters, {});
    pike::EventLoop& loop_ref = loop;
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
    lifetime.Invalidate();
    lifecycle_sub.Reset();
    startup_slot.Cancel();
    reload_slot.Cancel();
    reconnect_slot.Cancel();
    reconcile_slot.Cancel();
    FinishStartup(Fail(ErrorCode::kCancelled,
                       "MCP host stopped before startup finished"));
    mcp_host.Stop();
    host_active = false;
    on_elicitation = {};
    pipeline = nullptr;
    coordinator = nullptr;
  }

  void EnsureLiveHost(bool fail_fast) {
    if (host_active || pipeline == nullptr) {
      return;
    }
    const auto weak = lifetime.Weak();
    mcp_host = pike::tools::McpHost::Create(
        loop, *pipeline,
        {.shared_http = options.shared_http,
         .on_oauth = options.on_oauth,
         .on_auth_refresh = options.on_auth_refresh,
         .on_state_changed =
             [weak, fail_fast]() {
               if (Impl* self = weak.Get(); self && !self->stopped) {
                 self->SyncMcpStateToCoordinator(!fail_fast);
               }
             },
         .on_elicitation = on_elicitation,
         .fail_fast = fail_fast});
    host_active = true;
  }

  Result<pike::tools::McpConfig> BuildMcpConfig(bool project_trusted) const {
    pike::tools::McpConfig cfg;
    if (options.mode == SessionMcpMode::kDiscoverConfig) {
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
    const auto weak = lifetime.Weak();
    if (auto on_diag = options.on_diagnostic) {
      on_diag(msg);
    }
    if (!weak.Alive()) {
      return;
    }
    if (coordinator != nullptr) {
      (void)coordinator->Submit(SessionCommand{ManageMcp{
          .action = McpAction::kSync,
          .status_message = "MCP startup failed: " + msg,
      }});
    }
  }

  void SyncMcpStateToCoordinator(bool with_status_message) {
    if (stopped || coordinator == nullptr ||
        coordinator->Snapshot().status == SessionStatus::kClosed) {
      return;
    }
    const auto snapshots = mcp_host.ServerSnapshots();
    (void)coordinator->Submit(SessionCommand{ManageMcp{
        .action = McpAction::kSync,
        .status_message = with_status_message
                              ? coord_detail::FormatMcpStartupStatus(snapshots)
                              : std::string{},
    }});
  }

  Status Start(bool project_trusted, bool fail_fast) {
    if (IsMcpDisabled() || pipeline == nullptr) {
      last_startup_status = Ok();
      return Ok();
    }
    const std::size_t active_before = pipeline->ActiveToolNames().size();
    pipeline->ApplyMcpAutoActivation(true, /*respect_allowlist=*/true);
    if (pipeline->ActiveToolNames().size() != active_before &&
        coordinator != nullptr) {
      SyncMcpStateToCoordinator(false);
    }
    const auto weak = lifetime.Weak();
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
      if (fail_fast) {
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
    mcp_host = pike::tools::McpHost::Create(
        loop, *pipeline,
        {.shared_http = options.shared_http,
         .on_oauth = options.on_oauth,
         .on_auth_refresh = options.on_auth_refresh,
         .on_state_changed =
             [weak, fail_fast]() {
               if (Impl* self = weak.Get(); self && !self->stopped) {
                 self->SyncMcpStateToCoordinator(!fail_fast);
               }
             },
         .on_elicitation = on_elicitation,
         .fail_fast = fail_fast});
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
          if (!self || !self->startup_slot.IsCurrent(gen) || self->stopped) {
            return;
          }
          self->startup_slot.Clear(gen);
          if (!self->coordinator ||
              self->coordinator->Snapshot().status == SessionStatus::kClosed) {
            self->mcp_host.Stop();
            self->host_active = false;
            self->FinishStartup(Fail(
                ErrorCode::kCancelled,
                self->coordinator ? "session closed" : "session detached"));
            return;
          }
          if (!res) {
            if (fail_fast) {
              if (self->sync_start_error) {
                *self->sync_start_error = res.error();
              }
              self->FinishStartup(std::unexpected(std::move(res.error())));
              return;
            }
            self->ReportNonFatalStartupFailure(res.error().message);
            if (!weak.Alive()) {
              return;
            }
            self->FinishStartup(Ok());
            return;
          }
          const auto snapshots = self->mcp_host.ServerSnapshots();
          if (fail_fast) {
            if (self->mcp_host.ToolCount() > 0 || !snapshots.empty()) {
              self->SyncMcpStateToCoordinator(false);
            }
          } else if (!snapshots.empty() || !self->sync_start_error) {
            self->SyncMcpStateToCoordinator(true);
          }
          if (!weak.Alive()) {
            return;
          }
          self->FinishStartup(Ok());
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

  pike::AsyncOp WatchStartup(
      std::move_only_function<void(Status)> on_complete) {
    if (stopped || !startup_slot.Active()) {
      if (on_complete) {
        on_complete(stopped ? Fail(ErrorCode::kCancelled, "MCP host stopped")
                            : last_startup_status.value_or(Ok()));
      }
      return {};
    }
    const pike::OpId op = loop.CreateOp();
    auto waiter = std::make_shared<StartupWaiter>();
    waiter->op = op;
    waiter->callback = std::move(on_complete);
    startup_waiters.push_back(waiter);
    const auto weak = lifetime.Weak();
    return {.op = op, .cancel = [weak, waiter]() {
              if (waiter->cancelled) {
                return;
              }
              waiter->cancelled = true;
              waiter->callback = {};
              if (Impl* self = weak.Get()) {
                std::erase(self->startup_waiters, waiter);
                if (waiter->op != 0) {
                  self->loop.Complete(waiter->op);
                }
              }
            }};
  }

  std::move_only_function<void()> HandleReload(
      bool project_trusted,
      std::move_only_function<void(Result<std::size_t>)> done) {
    if (startup_slot.Active()) {
      startup_slot.Cancel();
      FinishStartup(
          Fail(ErrorCode::kCancelled, "MCP startup superseded by reload"));
    }
    if (IsMcpDisabled() || !pipeline || stopped) {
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
    const auto weak = lifetime.Weak();
    pike::AsyncOp op = mcp_host.StartReconcileConfig(
        *cfg, [weak, gen, done = std::move(done)](
                  Result<pike::tools::McpReconcileResult> res) mutable {
          Impl* self = weak.Get();
          if (!self || !self->reload_slot.IsCurrent(gen) || self->stopped) {
            return;
          }
          self->reload_slot.Clear(gen);
          if (!res) {
            done(std::unexpected(std::move(res.error())));
            return;
          }
          done(self->mcp_host.ToolCount());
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
      if (Impl* self = weak.Get(); self && self->reload_slot.IsCurrent(gen)) {
        self->reload_slot.Cancel();
      }
    };
  }

  std::move_only_function<void()> HandleManage(
      const ManageMcp& cmd,
      std::move_only_function<void(Result<std::string>)> done) {
    if (IsMcpDisabled()) {
      done(Fail(ErrorCode::kInvalidArgument, "MCP is disabled"));
      return {};
    }
    if (startup_slot.Active() && cmd.action != McpAction::kSync &&
        cmd.action != McpAction::kStatus) {
      if (cmd.action == McpAction::kReconnect && cmd.server.empty()) {
        const bool trusted = coordinator != nullptr &&
                             coordinator->Snapshot().resources.project_trusted;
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
      case McpAction::kSync:
        done(std::string{});
        return {};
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
        const auto weak = lifetime.Weak();
        pike::AsyncOp op = mcp_host.StartReconnect(
            loop, cmd.server,
            [weak, gen, server = cmd.server, enable,
             done = std::move(done)](Status st) mutable {
              Impl* self = weak.Get();
              if (!self || !self->reconnect_slot.IsCurrent(gen) ||
                  self->stopped) {
                return;
              }
              self->reconnect_slot.Clear(gen);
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
              self && self->reconnect_slot.IsCurrent(gen)) {
            self->reconnect_slot.Cancel();
          }
        };
      }
    }
    return {};
  }

  std::move_only_function<void()> HandleReconcile(
      const ReconcileMcpServers& cmd,
      std::move_only_function<void(Result<pike::tools::McpReconcileResult>)>
          done) {
    if (IsMcpDisabled() || pipeline == nullptr || stopped) {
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
    const auto weak = lifetime.Weak();
    if (!host_active && !startup_slot.Active()) {
      EnsureLiveHost(/*fail_fast=*/false);
    }
    const std::uint64_t gen = reconcile_slot.Begin();
    pike::AsyncOp op = mcp_host.StartReconcile(
        cmd.operations,
        [weak, gen, done = std::move(done)](
            Result<pike::tools::McpReconcileResult> res) mutable {
          auto cb = std::move(done);
          Impl* self = weak.Get();
          if (!self || !self->reconcile_slot.IsCurrent(gen) || self->stopped) {
            if (cb) cb(Fail(ErrorCode::kCancelled, "Operation aborted"));
            return;
          }
          self->reconcile_slot.Clear(gen);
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
          self && self->reconcile_slot.IsCurrent(gen)) {
        self->reconcile_slot.Cancel();
      }
    };
  }
};

SessionMcpAttachment::SessionMcpAttachment(
    pike::EventLoop& loop, SessionMcpOptions options,
    std::vector<pike::tools::McpServerDefinition> explicit_servers)
    : impl_(std::make_unique<Impl>(loop, std::move(options),
                                   std::move(explicit_servers))) {}

SessionMcpAttachment::~SessionMcpAttachment() = default;

McpRuntimePort& SessionMcpAttachment::Port() noexcept { return impl_->port; }

void SessionMcpAttachment::BindSession(SessionCoordinator& coordinator,
                                       pike::tools::ToolPipeline& pipeline,
                                       std::string default_workspace_root) {
  const auto& snap = coordinator.Snapshot();
  impl_->coordinator = &coordinator;
  if (coordinator.impl_->config.allow_interactions) {
    const auto coord_weak = coordinator.impl_->lifetime.Weak();
    impl_->on_elicitation =
        [coord_weak](
            pike::tools::McpElicitationRequest req,
            pike::tools::McpElicitationCallback on_complete) -> pike::AsyncOp {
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
  } else {
    impl_->on_elicitation = {};
  }
  impl_->pipeline = &pipeline;
  if (!snap.cwd.empty()) {
    impl_->workspace_root = snap.cwd;
  } else {
    impl_->workspace_root = std::move(default_workspace_root);
  }
  impl_->config_dir = !snap.resources.config_dir.empty()
                          ? snap.resources.config_dir
                          : impl_->options.default_config_dir;
  const auto weak = impl_->lifetime.Weak();
  impl_->lifecycle_sub = coordinator.Subscribe([weak](
                                                   const ReadModelEvent& ev) {
    Impl* self = weak.Get();
    const auto* patch =
        (self && !self->stopped) ? std::get_if<ReadModelPatch>(&ev) : nullptr;
    if (!patch) {
      return;
    }
    if (std::holds_alternative<SessionClosed>(patch->payload)) {
      self->ShutdownHost();
    } else if (const auto* rep = std::get_if<SessionReplaced>(&patch->payload);
               rep && !rep->cwd.empty()) {
      self->workspace_root = rep->cwd;
    }
  });
}

Status SessionMcpAttachment::Start(bool project_trusted, bool fail_fast) {
  return impl_->Start(project_trusted, fail_fast);
}

pike::AsyncOp SessionMcpAttachment::WatchStartup(
    std::move_only_function<void(Status)> on_complete) {
  return impl_->WatchStartup(std::move(on_complete));
}

}  // namespace pike::session
