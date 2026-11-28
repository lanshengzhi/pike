#include "SessionCoordinatorImpl.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

std::string SeverityName(pike::config::DiagnosticSeverity sev) {
  switch (sev) {
    case pike::config::DiagnosticSeverity::kWarning:
      return "warning";
    case pike::config::DiagnosticSeverity::kError:
      return "error";
    case pike::config::DiagnosticSeverity::kCollision:
      return "collision";
  }
  return "warning";
}

std::string JoinAppendSystemPrompts(const std::vector<std::string>& parts) {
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

void ApplySettingsToConfig(
    SessionCoordinator::Config& config, const pike::config::Settings& merged,
    const std::vector<std::string>& base_sandbox_writable_paths) {
  config.compaction.enabled = merged.compaction.enabled;
  config.compaction.reserve_tokens = merged.compaction.reserve_tokens;
  config.compaction.keep_recent_tokens = merged.compaction.keep_recent_tokens;
  config.steering_mode = merged.steering_mode;
  config.follow_up_mode = merged.follow_up_mode;
  if (config.env_recovery_max_retries.has_value()) {
    config.recovery.max_retries = *config.env_recovery_max_retries;
  } else {
    config.recovery.max_retries =
        merged.retry.enabled ? merged.retry.max_retries : 0;
  }
  config.auto_retry_enabled = merged.retry.enabled;
  config.recovery.base_retry_delay =
      std::chrono::milliseconds{merged.retry.base_delay_ms};
  config.recovery.max_retry_delay =
      std::chrono::milliseconds{merged.retry.max_agent_delay_ms};
  config.sandbox.enabled = merged.sandbox.enabled;
  config.sandbox.allow_network = merged.sandbox.allow_network;
  config.sandbox.max_memory_mb = merged.sandbox.max_memory_mb;
  config.sandbox.max_pids = merged.sandbox.max_pids;
  config.sandbox.writable_paths = base_sandbox_writable_paths;
  for (const std::string& wp : merged.sandbox.writable_paths) {
    if (!wp.empty() && std::find(config.sandbox.writable_paths.begin(),
                                 config.sandbox.writable_paths.end(),
                                 wp) == config.sandbox.writable_paths.end()) {
      config.sandbox.writable_paths.push_back(wp);
    }
  }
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
  const bool has_mcp_tools =
      config.mcp_runtime != nullptr && config.mcp_runtime->HasTools();
  const std::string mcp_section =
      config.mcp_runtime != nullptr ? config.mcp_runtime->RenderServersSection()
                                    : std::string{};
  config.system_prompt_sections = pike::config::BuildSystemPromptSections({
      .custom_prompt = snapshot.system_prompt,
      .append_system_prompt =
          JoinAppendSystemPrompts(snapshot.append_system_prompt),
      .selected_tools = std::move(selected_tools),
      .tool_snippets = std::move(tool_snippets),
      .has_mcp_tools = has_mcp_tools,
      .mcp_servers_section = mcp_section,
      .cwd = snapshot.cwd,
      .context_files = snapshot.context_files,
      .skills = snapshot.skills,
  });
  config.system_prompt =
      pike::config::RenderSystemPromptSections(config.system_prompt_sections);
}

pike::Task<pike::Result<pike::config::ResourceSnapshot>>
RunOffloadedResourceReload(pike::OffloadPool& pool,
                           pike::config::ResourceLoaderOptions opts,
                           std::optional<bool> session_trust_override,
                           pike::CancelToken token) {
  opts.has_ui = false;
  opts.trust_prompt = {};
  co_return co_await pool.Run(
      [opts = std::move(opts), session_trust_override]() mutable
          -> pike::Result<pike::config::ResourceSnapshot> {
        pike::config::ResourceLoader loader{std::move(opts)};
        loader.SetSessionTrustOverride(session_trust_override);
        return loader.Reload();
      },
      std::move(token));
}

}  // namespace

namespace detail {

ReadResources ProjectResources(const pike::config::ResourceSnapshot& snap,
                               std::uint64_t reload_generation) {
  ReadResources out;
  out.config_dir = snap.config_dir;
  out.project_trusted = snap.trust.trusted;
  out.has_trust_requiring_resources = snap.trust.has_trust_requiring_resources;
  out.enable_skill_commands = snap.settings.merged.tui.enable_skill_commands;
  out.reload_generation = reload_generation;
  out.context_files.reserve(snap.context_files.size());
  for (const pike::config::ContextFile& cf : snap.context_files) {
    out.context_files.push_back(ReadContextFile{.path = cf.path});
  }
  out.skills.reserve(snap.skills.size());
  for (const pike::config::Skill& s : snap.skills) {
    out.skills.push_back(ReadSkill{
        .name = s.name,
        .description = s.description,
        .file_path = s.file_path,
        .base_dir = s.base_dir,
        .disable_model_invocation = s.disable_model_invocation,
    });
  }
  out.prompt_templates.reserve(snap.prompt_templates.size());
  for (const pike::config::PromptTemplate& pt : snap.prompt_templates) {
    out.prompt_templates.push_back(ReadPromptTemplate{
        .name = pt.name,
        .description = pt.description,
        .argument_hint = pt.argument_hint.value_or(std::string{}),
        .file_path = pt.file_path,
    });
  }
  out.themes.reserve(snap.themes.size());
  for (const pike::config::ThemeResource& t : snap.themes) {
    out.themes.push_back(ReadTheme{
        .name = t.name,
        .file_path = t.file_path,
    });
  }
  out.keybindings = ReadKeybindings{
      .file_path = snap.keybindings.file_path,
      .exists = snap.keybindings.exists,
      .raw_json = snap.keybindings.raw_json,
  };
  out.settings = snap.settings.merged;
  out.diagnostics.reserve(snap.diagnostics.size());
  for (const pike::config::ResourceDiagnostic& d : snap.diagnostics) {
    out.diagnostics.push_back(ReadResourceDiagnostic{
        .severity = SeverityName(d.severity),
        .scope = d.scope,
        .path = d.path,
        .message = d.message,
    });
  }
  return out;
}

std::optional<std::string> InitializeResourcesForReadModel(
    const ConversationHistory& history, pike::tools::ToolPipeline& pipeline,
    SessionCoordinator::Config& config,
    std::unique_ptr<pike::config::ResourceLoader>& resource_loader,
    std::optional<pike::config::ResourceSnapshot>& current_resources,
    std::vector<std::string>& base_sandbox_writable_paths) {
  std::optional<std::string> initial_thinking_override;
  if (!config.resources.has_value()) {
    return initial_thinking_override;
  }

  pike::config::ResourceLoaderOptions opts = *config.resources;
  if (opts.cwd.empty() && !history.cwd().empty()) {
    opts.cwd = std::string{history.cwd()};
  }
  resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
  std::optional<pike::config::ResourceSnapshot> snapshot;
  if (config.initial_resources.has_value()) {
    snapshot = std::move(*config.initial_resources);
    config.initial_resources.reset();
  } else if (auto loaded = resource_loader->Reload(); loaded.has_value()) {
    snapshot = std::move(*loaded);
  }
  if (snapshot.has_value()) {
    const pike::config::Settings& merged = snapshot->settings.merged;
    ApplySettingsToConfig(config, merged, base_sandbox_writable_paths);
    if (config.thinking == pike::ai::ThinkingLevel::kOff &&
        merged.default_thinking.has_value()) {
      if (const auto parsed =
              pike::ai::ParseThinkingLevel(*merged.default_thinking);
          parsed.has_value()) {
        config.thinking = *parsed;
        if (history.entries().empty()) {
          initial_thinking_override =
              std::string{pike::ai::ThinkingLevelName(*parsed)};
        }
      }
    }
    RebuildSystemPromptForSnapshot(config, pipeline, *snapshot);
    current_resources = std::move(*snapshot);
  }
  return initial_thinking_override;
}

void SyncUnknownContextWindowDiagnostic(
    ReadResources& resources, const SessionCoordinator::Config& config) {
  std::erase_if(resources.diagnostics, [](const ReadResourceDiagnostic& d) {
    return d.scope == "compaction";
  });
  if (!config.compaction.enabled || config.model.empty() ||
      config.compaction.context_window_tokens > 0) {
    return;
  }
  std::string provider_label = config.provider;
  if (provider_label.empty()) {
    if (const std::size_t slash = config.model.find('/');
        slash != std::string::npos && slash > 0) {
      provider_label = config.model.substr(0, slash);
    } else {
      provider_label = "<name>";
    }
  }
  const std::string source_path = !resources.config_dir.empty()
                                      ? (resources.config_dir + "/config.json")
                                      : std::string{"config.json"};
  resources.diagnostics.push_back(ReadResourceDiagnostic{
      .severity = "warning",
      .scope = "compaction",
      .path = source_path,
      .message =
          "Proactive compaction disabled for model '" + config.model +
          "': context_window is unknown (reactive overflow compaction remains "
          "active). Declare providers." +
          provider_label +
          ".models[].context_window in config.json to enable proactive "
          "compaction.",
  });
}

}  // namespace detail

void SessionCoordinator::Impl::EnsureResourceLoader() {
  if (resource_loader) {
    return;
  }
  pike::config::ResourceLoaderOptions opts =
      config.resources.value_or(pike::config::ResourceLoaderOptions{});
  if (opts.cwd.empty() && !broker.State().cwd.empty()) {
    opts.cwd = broker.State().cwd;
  }
  resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
}

void SessionCoordinator::Impl::ApplySettingsToRuntime(
    const pike::config::Settings& merged) {
  ApplySettingsToConfig(config, merged, base_sandbox_writable_paths);
  policy_gate.SetSandboxSpec(config.sandbox);
  SyncPipelineSandbox();
}

void SessionCoordinator::Impl::RebuildSystemPromptSections() {
  if (!current_resources.has_value()) {
    return;
  }
  RebuildSystemPromptForSnapshot(config, pipeline, *current_resources);
}

void SessionCoordinator::Impl::ApplyResourceSnapshot(
    pike::config::ResourceSnapshot snapshot) {
  const pike::config::Settings& merged = snapshot.settings.merged;
  ApplySettingsToRuntime(merged);

  std::optional<std::string> updated_thinking;
  if (config.thinking == pike::ai::ThinkingLevel::kOff &&
      merged.default_thinking.has_value()) {
    if (const auto parsed =
            pike::ai::ParseThinkingLevel(*merged.default_thinking);
        parsed.has_value()) {
      config.thinking = *parsed;
      if (history.entries().empty()) {
        updated_thinking = std::string{pike::ai::ThinkingLevelName(*parsed)};
      }
    }
  }

  RebuildSystemPromptForSnapshot(config, pipeline, snapshot);

  ++reload_generation;
  ReadResources projected =
      detail::ProjectResources(snapshot, reload_generation);
  detail::SyncUnknownContextWindowDiagnostic(projected, config);
  current_resources = std::move(snapshot);

  Publish(ResourcesReloaded{
      .resources = std::move(projected),
      .thinking_level = std::move(updated_thinking),
  });
}

std::string SessionCoordinator::Impl::ExpandUserPrompt(std::string_view text) {
  if (!current_resources.has_value()) {
    return std::string{text};
  }
  std::string expanded{text};
  if (current_resources->settings.merged.tui.enable_skill_commands) {
    expanded =
        pike::config::ExpandSkillCommand(expanded, current_resources->skills);
  }
  expanded = pike::config::ExpandPromptTemplate(
      expanded, current_resources->prompt_templates);
  return expanded;
}

void SessionCoordinator::Impl::CancelInFlightMcpWork() {
  if (active_reload_cancelled != nullptr) {
    *active_reload_cancelled = true;
    active_reload_cancelled.reset();
  }
  active_reload_in_flight = false;
  active_reload_cancel_src.Cancel();
  if (active_reload_task_op.op != 0 || active_reload_task_op.cancel) {
    pike::AsyncOp op = std::move(active_reload_task_op);
    active_reload_task_op = {};
    op.Cancel();
  }
  if (active_reload_cancel) {
    auto cancel_fn = std::move(active_reload_cancel);
    active_reload_cancel = {};
    cancel_fn();
  }
  if (active_mcp_cancelled != nullptr) {
    *active_mcp_cancelled = true;
    active_mcp_cancelled.reset();
  }
  active_mcp_in_flight = false;
  if (active_mcp_cancel) {
    auto cancel_fn = std::move(active_mcp_cancel);
    active_mcp_cancel = {};
    cancel_fn();
  }
}

void SessionCoordinator::Impl::PublishUnknownContextDiagnosticIfChanged() {
  ReadResources updated = broker.State().resources;
  detail::SyncUnknownContextWindowDiagnostic(updated, config);
  if (updated.diagnostics == broker.State().resources.diagnostics) {
    return;
  }
  Publish(ResourcesReloaded{
      .resources = std::move(updated),
      .thinking_level = std::nullopt,
  });
}

void SessionCoordinator::Impl::FinishReloadWithSnapshot(
    pike::config::ResourceSnapshot next, std::shared_ptr<bool> cancelled) {
  if (!lifetime.Alive() || (cancelled != nullptr && *cancelled)) {
    return;
  }
  if (config.mcp_runtime == nullptr) {
    active_reload_in_flight = false;
    active_reload_cancel = {};
    active_reload_cancelled.reset();
    ApplyResourceSnapshot(std::move(next));
    return;
  }

  active_reload_in_flight = true;
  if (cancelled == nullptr) {
    cancelled = std::make_shared<bool>(false);
  }
  active_reload_cancelled = cancelled;
  const auto weak = lifetime.Weak();
  auto next_ptr =
      std::make_shared<pike::config::ResourceSnapshot>(std::move(next));
  const bool trusted = next_ptr->trust.trusted;
  auto cancel = config.mcp_runtime->StartReload(
      trusted, [weak, cancelled, next_ptr](pike::Result<std::size_t> mcp_res) {
        Impl* self = weak.Get();
        if (self == nullptr || *cancelled) {
          return;
        }
        self->active_reload_in_flight = false;
        self->active_reload_cancel = {};
        self->active_reload_cancelled.reset();
        if (!mcp_res.has_value()) {
          next_ptr->diagnostics.push_back(pike::config::ResourceDiagnostic{
              .severity = pike::config::DiagnosticSeverity::kError,
              .scope = "mcp",
              .path = {},
              .message = mcp_res.error().message,
          });
        }
        self->ApplyResourceSnapshot(std::move(*next_ptr));
        if (self->config.mcp_runtime != nullptr) {
          self->Publish(McpStateUpdated{
              .servers = self->config.mcp_runtime->SnapshotServers(),
              .status_message = {},
          });
        }
      });
  if (active_reload_in_flight && !*cancelled && cancel) {
    active_reload_cancel = std::move(cancel);
  }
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

  switch (command.action) {
    case ProjectTrustAction::kTrust:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kTrusted));
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      session_trust_override.reset();
      break;
    case ProjectTrustAction::kTrustParent: {
      const auto parent = pike::config::GetProjectTrustParentPath(cwd);
      if (!parent.has_value()) {
        PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kTrusted));
      } else {
        PIKE_TRY(store.SetMany({
            pike::config::ProjectTrustUpdate{
                .path = *parent,
                .decision = pike::config::TrustDecision::kTrusted},
            pike::config::ProjectTrustUpdate{
                .path = cwd,
                .decision = pike::config::TrustDecision::kUndecided},
        }));
      }
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      session_trust_override.reset();
      break;
    }
    case ProjectTrustAction::kTrustSessionOnly:
      resource_loader->SetSessionTrustOverride(true);
      session_trust_override = true;
      break;
    case ProjectTrustAction::kUntrust:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kUntrusted));
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      session_trust_override.reset();
      break;
    case ProjectTrustAction::kUntrustSessionOnly:
      resource_loader->SetSessionTrustOverride(false);
      session_trust_override = false;
      break;
    case ProjectTrustAction::kClear:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kUndecided));
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      session_trust_override.reset();
      break;
  }

  return SubmitReloadResources(ReloadResources{});
}

Result<void> SessionCoordinator::Impl::SubmitReloadResources(
    const ReloadResources& /*command*/) {
  CancelInFlightMcpWork();
  EnsureResourceLoader();

  if (config.offload_pool != nullptr && !config.offload_pool->IsInline()) {
    active_reload_in_flight = true;
    auto cancelled = std::make_shared<bool>(false);
    active_reload_cancelled = cancelled;
    active_reload_cancel_src = pike::CancelSource{};
    const auto weak = lifetime.Weak();
    pike::config::ResourceLoaderOptions opts = resource_loader->options();
    pike::AsyncOp op = pike::StartTask(
        loop,
        RunOffloadedResourceReload(*config.offload_pool, std::move(opts),
                                   session_trust_override,
                                   active_reload_cancel_src.Token()),
        [weak, cancelled](pike::Result<pike::config::ResourceSnapshot> loaded) {
          Impl* self = weak.Get();
          if (self == nullptr || *cancelled) {
            return;
          }
          self->active_reload_task_op = {};
          if (!loaded.has_value()) {
            self->active_reload_in_flight = false;
            self->active_reload_cancelled.reset();
            if (loaded.error().code != ErrorCode::kCancelled) {
              self->last_run_error = loaded.error();
            }
            return;
          }
          self->FinishReloadWithSnapshot(std::move(*loaded), cancelled);
        });
    if (weak.Alive() && active_reload_in_flight && !*cancelled &&
        (op.op != 0 || op.cancel)) {
      active_reload_task_op = std::move(op);
    }
    return Ok();
  }

  PIKE_ASSIGN_OR_RETURN(pike::config::ResourceSnapshot next,
                        resource_loader->Reload());
  FinishReloadWithSnapshot(std::move(next), std::make_shared<bool>(false));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitManageMcp(
    const ManageMcp& command) {
  if (command.action == McpAction::kSync) {
    RebuildSystemPromptSections();
    std::vector<ReadMcpServer> servers =
        config.mcp_runtime != nullptr ? config.mcp_runtime->SnapshotServers()
                                      : broker.State().mcp_servers;
    Publish(McpStateUpdated{
        .servers = std::move(servers),
        .status_message = command.status_message,
    });
    return Ok();
  }
  if (command.action == McpAction::kStatus) {
    std::vector<ReadMcpServer> servers =
        config.mcp_runtime != nullptr ? config.mcp_runtime->SnapshotServers()
                                      : broker.State().mcp_servers;
    std::string msg;
    if (servers.empty()) {
      msg = "no MCP servers configured";
    } else {
      std::size_t connected = 0;
      for (const ReadMcpServer& s : servers) {
        if (s.state == "connected") {
          ++connected;
        }
      }
      msg = "MCP: " + std::to_string(connected) + "/" +
            std::to_string(servers.size()) + " connected";
    }
    Publish(McpStateUpdated{
        .servers = std::move(servers),
        .status_message = std::move(msg),
    });
    return Ok();
  }
  if (config.mcp_runtime == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP management is not configured on this runtime");
  }
  active_mcp_in_flight = true;
  auto cancelled = std::make_shared<bool>(false);
  active_mcp_cancelled = cancelled;
  const auto weak = lifetime.Weak();
  auto cancel = config.mcp_runtime->StartManage(
      command, [weak, cancelled](pike::Result<std::string> res) {
        Impl* self = weak.Get();
        if (self == nullptr || *cancelled) {
          return;
        }
        self->active_mcp_in_flight = false;
        self->active_mcp_cancel = {};
        self->active_mcp_cancelled.reset();
        self->RebuildSystemPromptSections();
        std::vector<ReadMcpServer> servers =
            self->config.mcp_runtime != nullptr
                ? self->config.mcp_runtime->SnapshotServers()
                : std::vector<ReadMcpServer>{};
        std::string msg =
            res.has_value() ? *res : pike::FormatError(res.error());
        self->Publish(McpStateUpdated{
            .servers = std::move(servers),
            .status_message = std::move(msg),
        });
      });
  if (active_mcp_in_flight && !*cancelled && cancel) {
    active_mcp_cancel = std::move(cancel);
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitUpdateUserSettings(
    const UpdateUserSettings& command) {
  std::string config_dir;
  if (current_resources.has_value() && !current_resources->config_dir.empty()) {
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

  const std::string cwd =
      current_resources.has_value() && !current_resources->cwd.empty()
          ? current_resources->cwd
          : std::string{history.cwd()};
  const bool trusted =
      current_resources.has_value() ? current_resources->trust.trusted : false;
  pike::config::LoadedSettings reloaded =
      pike::config::LoadSettings(cwd, config_dir, trusted);
  const pike::config::Settings merged = reloaded.merged;
  if (current_resources.has_value()) {
    current_resources->settings = std::move(reloaded);
  }

  SessionSettingsChanged patch_event;
  if (command.patch.steering_mode.has_value()) {
    config.steering_mode = merged.steering_mode;
    patch_event.steering_mode =
        detail::QueueDeliveryModeName(config.steering_mode);
  }
  if (command.patch.follow_up_mode.has_value()) {
    config.follow_up_mode = merged.follow_up_mode;
    patch_event.follow_up_mode =
        detail::QueueDeliveryModeName(config.follow_up_mode);
  }
  if (command.patch.auto_compaction_enabled.has_value()) {
    config.compaction.enabled = merged.compaction.enabled;
    patch_event.auto_compaction_enabled = config.compaction.enabled;
  }
  if (command.patch.auto_retry_enabled.has_value()) {
    config.auto_retry_enabled = merged.retry.enabled;
    if (!config.env_recovery_max_retries.has_value()) {
      config.recovery.max_retries =
          merged.retry.enabled ? merged.retry.max_retries : 0;
    }
    patch_event.auto_retry_enabled = config.auto_retry_enabled;
  }
  patch_event.user_settings = merged;
  Publish(std::move(patch_event));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetAutoCompaction(
    const SetAutoCompaction& value) {
  config.compaction.enabled = value.enabled;
  Publish(SessionSettingsChanged{
      .auto_compaction_enabled = value.enabled,
  });
  PublishUnknownContextDiagnosticIfChanged();
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetQueueMode(
    const SetQueueMode& value) {
  SessionSettingsChanged patch;
  if (value.steering_mode.has_value()) {
    config.steering_mode = *value.steering_mode;
    patch.steering_mode = detail::QueueDeliveryModeName(config.steering_mode);
  }
  if (value.follow_up_mode.has_value()) {
    config.follow_up_mode = *value.follow_up_mode;
    patch.follow_up_mode = detail::QueueDeliveryModeName(config.follow_up_mode);
  }
  Publish(std::move(patch));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetAutoRetry(
    const SetAutoRetry& value) {
  config.auto_retry_enabled = value.enabled;
  Publish(SessionSettingsChanged{
      .auto_retry_enabled = value.enabled,
  });
  return Ok();
}

}  // namespace pike::session
