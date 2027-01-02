#include "pike/frontend/SessionChannel.hpp"

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::frontend {
namespace {

pike::Result<std::string> ResolveWorkspaceRoot() {
  if (const char* env = std::getenv("PIKE_WORKSPACE");
      env != nullptr && env[0] != '\0') {
    return std::string{env};
  }
  std::array<char, PATH_MAX> cwd{};
  if (::getcwd(cwd.data(), cwd.size()) == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot resolve the working directory: "} +
                          std::strerror(errno));
  }
  return std::string{cwd.data()};
}

pike::Result<std::optional<std::uint32_t>> ParseRecoveryMaxRetriesFromEnv() {
  const char* retries = std::getenv("PIKE_RECOVERY_MAX_RETRIES");
  if (retries == nullptr || retries[0] == '\0') {
    return std::optional<std::uint32_t>{std::nullopt};
  }
  if (retries[0] == '-') {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "PIKE_RECOVERY_MAX_RETRIES must be a non-negative integer");
  }
  errno = 0;
  char* end = nullptr;
  const unsigned long parsed = std::strtoul(retries, &end, 10);
  if (errno != 0 || end == retries || *end != '\0' || parsed > UINT32_MAX) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "PIKE_RECOVERY_MAX_RETRIES must be a non-negative integer");
  }
  return std::optional<std::uint32_t>{static_cast<std::uint32_t>(parsed)};
}

std::vector<std::string> SplitCsvTokens(
    const std::vector<std::string>& inputs) {
  std::vector<std::string> out;
  for (const std::string& item : inputs) {
    std::size_t start = 0;
    while (start <= item.size()) {
      const std::size_t comma = item.find(',', start);
      std::string token = comma == std::string::npos
                              ? item.substr(start)
                              : item.substr(start, comma - start);
      while (!token.empty() &&
             (token.front() == ' ' || token.front() == '\t')) {
        token.erase(token.begin());
      }
      while (!token.empty() && (token.back() == ' ' || token.back() == '\t')) {
        token.pop_back();
      }
      if (!token.empty()) {
        out.push_back(std::move(token));
      }
      if (comma == std::string::npos) {
        break;
      }
      start = comma + 1;
    }
  }
  return out;
}

}  // namespace

struct SessionChannel::Impl {
  Impl(std::unique_ptr<pike::EventLoop> owned, pike::EventLoop& shared_loop)
      : owned_loop(std::move(owned)), loop(shared_loop) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  // Member declaration order enforces safe RAII teardown:
  //   coordinator -> pipeline -> owned_pool -> model_runtime ->
  //   http_client -> loop.
  std::unique_ptr<pike::EventLoop> owned_loop{};
  pike::EventLoop& loop;
  std::unique_ptr<pike::HttpClient> owned_http_client{};
  pike::HttpClient* http_client{nullptr};
  std::unique_ptr<pike::ai::ModelRuntime> model_runtime{};
  std::unique_ptr<pike::OffloadPool> owned_pool{};
  pike::OffloadPool* offload_pool{nullptr};
  std::unique_ptr<pike::tools::ToolPipeline> pipeline{};
  std::unique_ptr<pike::session::SessionCoordinator> coordinator{};

  pike::LifetimeOwner<Impl> lifetime{this};
  pike::tools::ExecutionPolicy launch_policy{};
  std::string workspace_root{};
  std::string session_dir{};
  std::string config_dir{};
  std::vector<std::string> startup_diagnostics{};
  OAuthPromptCallback on_oauth{};
  bool no_mcp{false};

  ~Impl() {
    if (owned_loop) loop.BeginCleanup();
    lifetime.Invalidate();
    coordinator.reset();
    pipeline.reset();
    offload_pool = nullptr;
    if (owned_pool && owned_loop && !loop.IsPumping()) {
      const auto stopped = owned_pool->BeginShutdown();
      if (stopped != 0) (void)loop.RunUntil(stopped, loop.CleanupDeadline());
    }
    owned_pool.reset();
    model_runtime.reset();
    http_client = nullptr;
    owned_http_client.reset();
    if (owned_loop && !loop.IsPumping() && loop.PendingCleanup() != 0) {
      (void)loop.RunUntil(loop.PendingCleanup(), loop.CleanupDeadline());
    }
  }

  pike::Status RunPrepareForExecutionSync(const Options& options) {
    if (!options.prepare_exec_catalog || model_runtime == nullptr ||
        loop.IsPumping()) {
      return pike::Ok();
    }
    std::optional<pike::Status> exec_res;
    auto task = model_runtime->Catalog().PrepareForExecution(
        pike::ai::ExecCatalogOptions{
            .provider = options.spec.provider,
            .model_pattern = options.spec.model,
            .cold_probe_timeout = options.exec_cold_probe_timeout,
        });
    pike::AsyncOp wait_op = pike::StartTask(
        loop, std::move(task),
        [&exec_res](pike::Status st) { exec_res = std::move(st); });
    if (!exec_res.has_value() && wait_op.op != 0) {
      const auto safety_timeout =
          options.exec_cold_probe_timeout.count() > 0
              ? options.exec_cold_probe_timeout + std::chrono::seconds{5}
              : std::chrono::seconds{10};
      const pike::Status pumped =
          loop.RunUntil(wait_op.op, pike::EventLoop::Now() + safety_timeout);
      if (!pumped.has_value()) {
        wait_op.Cancel();
        return std::unexpected(pumped.error());
      }
    }
    if (!exec_res.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "catalog preparation completed without a result");
    }
    return std::move(*exec_res);
  }

  pike::Status AwaitInitialMcpIfSync(bool effective_async) {
    if (coordinator == nullptr || effective_async) {
      return pike::Ok();
    }

    std::optional<pike::Status> startup_outcome{};
    pike::AsyncOp wait_op =
        coordinator->WatchMcpStartup([&startup_outcome](pike::Status st) {
          startup_outcome = std::move(st);
        });
    if (!startup_outcome.has_value() && wait_op.op != 0) {
      const pike::Status pumped = loop.RunUntil(
          wait_op.op, pike::EventLoop::Now() + std::chrono::minutes{10});
      if (!pumped.has_value()) {
        wait_op.Cancel();
        return std::unexpected(pumped.error());
      }
    }
    if (!startup_outcome.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "MCP host startup completed without a result");
    }
    if (!startup_outcome->has_value()) {
      return std::unexpected(std::move(startup_outcome->error()));
    }
    return pike::Ok();
  }

  pike::tools::ToolPipeline::Config BuildToolConfig(
      const Options& options,
      const pike::config::ResourceSnapshot& initial_resources,
      std::string_view session_cwd) const {
    std::string state_dir;
    if (auto resolved_state = pike::config::ResolveStateDir();
        resolved_state.has_value()) {
      state_dir = std::move(*resolved_state);
    }
    const std::string artifacts_dir =
        state_dir.empty() ? std::string{}
                          : pike::config::ArtifactsDir(state_dir);

    pike::tools::ToolSelectionOptions sel;
    sel.no_tools = options.spec.no_tools;
    sel.no_builtin_tools = options.spec.no_builtin_tools;
    if (!options.spec.tools.empty()) {
      sel.cli_tools = SplitCsvTokens(options.spec.tools);
    }
    sel.exclude_tools = SplitCsvTokens(options.spec.exclude_tools);
    sel.settings_default_tools =
        initial_resources.settings.merged.default_tools;
    pike::tools::CodemodeMode resolved_codemode_mode =
        pike::tools::ParseCodemodeMode(
            initial_resources.settings.merged.codemode.mode)
            .value_or(pike::tools::CodemodeMode::kOn);
    if (options.spec.codemode.has_value()) {
      switch (*options.spec.codemode) {
        case pike::tools::CodemodePolicy::kOff:
          sel.implicit_activate_codemode = false;
          sel.exclude_tools.emplace_back("codemode");
          break;
        case pike::tools::CodemodePolicy::kOn:
          resolved_codemode_mode = pike::tools::CodemodeMode::kOn;
          sel.implicit_activate_codemode = true;
          break;
        case pike::tools::CodemodePolicy::kOnly:
          resolved_codemode_mode = pike::tools::CodemodeMode::kOnly;
          sel.implicit_activate_codemode = true;
          break;
      }
    }

    return pike::tools::ToolPipeline::Config{
        .workspace_root = std::string{session_cwd},
        .bash =
            {
                .shell_env = options.spec.shell_env,
                .shell_path = initial_resources.settings.merged.shell_path,
                .shell_command_prefix =
                    initial_resources.settings.merged.shell_command_prefix,
            },
        .codemode =
            {
                .mode = resolved_codemode_mode,
                .inline_budget =
                    initial_resources.settings.merged.codemode.inline_budget,
            },
        .auto_resize_images =
            initial_resources.settings.merged.tui.images.auto_resize,
        .artifacts_dir = artifacts_dir,
        .selection = std::move(sel),
        .offload_pool = offload_pool,
    };
  }
};

SessionChannel::SessionChannel(PassKey, std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

SessionChannel::~SessionChannel() = default;
SessionChannel::SessionChannel(SessionChannel&&) noexcept = default;
SessionChannel& SessionChannel::operator=(SessionChannel&&) noexcept = default;

pike::Result<std::unique_ptr<SessionChannel>> SessionChannel::Open(
    Options options, OAuthPromptCallback on_oauth) {
  auto owned_loop = std::make_unique<pike::EventLoop>();
  pike::EventLoop* const loop = owned_loop.get();
  return OpenInternal(std::move(owned_loop), loop, std::move(options),
                      std::move(on_oauth));
}

pike::Result<std::unique_ptr<SessionChannel>> SessionChannel::OpenOnLoop(
    pike::EventLoop& loop, Options options, OAuthPromptCallback on_oauth) {
  return OpenInternal(nullptr, &loop, std::move(options), std::move(on_oauth));
}

pike::Result<std::unique_ptr<SessionChannel>> SessionChannel::OpenInternal(
    std::unique_ptr<pike::EventLoop> owned_loop, pike::EventLoop* external_loop,
    Options options, OAuthPromptCallback on_oauth) {
  PIKE_TRY(pike::tools::ValidateToolList(options.spec.tools));
  auto impl = std::make_unique<Impl>(std::move(owned_loop), *external_loop);
  impl->on_oauth = std::move(on_oauth);
  impl->no_mcp = options.spec.no_mcp;

  if (!options.spec.cwd.empty()) {
    impl->workspace_root = options.spec.cwd;
  } else {
    PIKE_ASSIGN_OR_RETURN(impl->workspace_root, ResolveWorkspaceRoot());
  }

  PIKE_ASSIGN_OR_RETURN(const std::optional<std::uint32_t> max_retries,
                        ParseRecoveryMaxRetriesFromEnv());

  pike::config::ResourceLoaderOptions resource_opts{
      .cwd = impl->workspace_root,
      .config_dir = options.spec.config_dir,
      .project_trust_override = options.spec.project_trust_override,
      .has_ui = options.has_ui,
      .trust_prompt = std::move(options.trust_prompt),
      .no_context_files = options.spec.no_context_files,
      .system_prompt = options.spec.system_prompt,
      .append_system_prompt = options.spec.append_system_prompt,
      .no_skills = options.spec.no_skills,
      .additional_skill_paths = options.spec.additional_skill_paths,
      .disabled_skills = options.spec.disabled_skills,
      .no_prompt_templates = options.spec.no_prompt_templates,
      .additional_prompt_template_paths =
          options.spec.additional_prompt_template_paths,
      .no_themes = options.spec.no_themes,
      .additional_theme_paths = options.spec.additional_theme_paths,
      .no_hooks = options.spec.no_hooks,
      .hooks_config_path = options.spec.hooks_config_path,
  };
  pike::config::ResourceLoader loader{resource_opts};
  PIKE_ASSIGN_OR_RETURN(pike::config::ResourceSnapshot initial_resources,
                        loader.Reload());
  impl->config_dir = initial_resources.config_dir;

  if (options.shared_http_client != nullptr) {
    if (&options.shared_http_client->Loop() != &impl->loop) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "shared_http_client must belong to the same EventLoop");
    }
    impl->http_client = options.shared_http_client;
  } else {
    PIKE_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                          pike::HttpClient::Create(impl->loop));
    impl->owned_http_client =
        std::make_unique<pike::HttpClient>(std::move(created_http));
    impl->http_client = impl->owned_http_client.get();
  }

  const std::vector<std::string> split_scopes =
      SplitCsvTokens(options.spec.models);
  pike::ai::OpenOptions model_opts{
      .cwd = resource_opts.cwd,
      .config_dir = impl->config_dir,
      .project_trusted = initial_resources.trust.trusted,
      .provider_override = options.spec.provider,
      .api_key_override = options.spec.api_key,
      .model_pattern = options.spec.model,
      .model_scope_patterns = split_scopes,
      .offline = options.spec.offline,
      .allow_env_mock = true,
      .cache_ttl = options.catalog_cache_ttl,
  };
  PIKE_ASSIGN_OR_RETURN(
      pike::ai::ModelRuntime opened_runtime,
      pike::ai::ModelRuntime::Open(*impl->http_client, std::move(model_opts)));
  impl->model_runtime =
      std::make_unique<pike::ai::ModelRuntime>(std::move(opened_runtime));

  PIKE_TRY(impl->RunPrepareForExecutionSync(options));

  for (std::string& diag : impl->model_runtime->Catalog().Diagnostics()) {
    impl->startup_diagnostics.push_back(std::move(diag));
  }

  std::string effective_model_pattern = options.spec.model;
  if (!options.spec.provider.empty() && !effective_model_pattern.empty() &&
      effective_model_pattern.find('/') == std::string::npos) {
    effective_model_pattern =
        options.spec.provider + "/" + effective_model_pattern;
  }
  const std::vector<std::string> effective_scopes =
      !split_scopes.empty() ? split_scopes
                            : initial_resources.settings.merged.enabled_models;

  PIKE_ASSIGN_OR_RETURN(
      pike::ai::ResolvedSelection selection,
      impl->model_runtime->Catalog().ResolveSelection(pike::ai::SelectionSpec{
          .model_pattern = effective_model_pattern,
          .explicit_thinking = options.spec.thinking,
          .scope_patterns = effective_scopes,
          .provider_hint = options.spec.provider,
      }));
  for (std::string& warn : selection.warnings) {
    impl->startup_diagnostics.push_back(std::move(warn));
  }

  const bool is_mock = impl->model_runtime->Inference().IsMock();
  const bool catalogless_mock =
      is_mock && impl->model_runtime->Catalog().AvailableModels().empty();
  if (is_mock && split_scopes.empty() && !selection.scoped_models.empty()) {
    impl->model_runtime->Catalog().SetScopedModels(selection.scoped_models);
  }

  pike::session::SessionCoordinator::Config session_config{};
  session_config.env_recovery_max_retries = max_retries;
  session_config.recovery.max_retries =
      max_retries.value_or(initial_resources.settings.merged.retry.max_retries);
  if (!selection.model_key.empty() &&
      !(catalogless_mock && options.spec.model.empty())) {
    PIKE_TRY(impl->model_runtime->Catalog().SelectModel(selection.model_key));
    session_config.model = selection.model_key;
  }
  session_config.provider = selection.provider;
  session_config.explicit_model = !options.spec.model.empty();
  session_config.thinking = options.spec.thinking.has_value()
                                ? options.spec.thinking
                                : selection.thinking_level;
  // `--model name:level` names the level as plainly as `--thinking level`.
  session_config.explicit_thinking =
      options.spec.thinking.has_value() ||
      (session_config.explicit_model && selection.thinking_level.has_value());
  session_config.cache_retention = options.spec.cache_retention;
  session_config.prompt_cache_scope = options.spec.prompt_cache_scope;
  session_config.execution_policy = options.spec.execution_policy.value_or(
      pike::tools::ExecutionPolicy::FullAccess());
  session_config.allow_interactions = options.spec.allow_interactions;
  session_config.no_hooks = options.spec.no_hooks;
  session_config.hooks_config_path = options.spec.hooks_config_path;

  impl->offload_pool = options.shared_offload_pool;
  if (impl->offload_pool == nullptr) {
    PIKE_ASSIGN_OR_RETURN(impl->owned_pool,
                          pike::OffloadPool::Create(impl->loop));
    impl->offload_pool = impl->owned_pool.get();
  }

  pike::session::SessionOpenSpec open_spec = options.spec.ToSessionOpenSpec();
  if (open_spec.cwd.empty()) {
    open_spec.cwd = impl->workspace_root;
  }
  impl->session_dir = open_spec.session_dir;

  PIKE_TRY(pike::tools::ResolvePolicyRoots(session_config.execution_policy,
                                           open_spec.cwd));
  impl->launch_policy = session_config.execution_policy;
  session_config.resources = std::move(resource_opts);
  session_config.resources->cwd = open_spec.cwd;
  session_config.host_instructions = options.spec.host_instructions;
  session_config.host_system_suffix = options.spec.host_system_suffix;
  session_config.user_bash_working_directory = open_spec.cwd;
  session_config.offload_pool = impl->offload_pool;

  auto tool_config =
      impl->BuildToolConfig(options, initial_resources, open_spec.cwd);
  impl->pipeline = std::make_unique<pike::tools::ToolPipeline>(
      impl->loop, std::move(tool_config));

  const pike::session::SessionMcpMode resolved_mcp_mode =
      options.spec.mcp_mode.value_or(
          impl->no_mcp ? (options.spec.explicit_mcp_servers.empty()
                              ? pike::session::SessionMcpMode::kDisabled
                              : pike::session::SessionMcpMode::kExplicitOnly)
                       : pike::session::SessionMcpMode::kDiscoverConfig);
  const bool effective_async_mcp =
      options.async_mcp_startup || impl->loop.IsPumping();
  const auto weak = impl->lifetime.Weak();
  session_config.mcp = pike::session::SessionMcpConfig{
      .mode = resolved_mcp_mode,
      .explicit_servers = std::move(options.spec.explicit_mcp_servers),
      .shared_http = impl->http_client,
      .on_oauth = impl->on_oauth,
      .on_auth_refresh = std::move(options.on_mcp_auth_refresh),
      .default_config_dir = impl->config_dir,
      .on_diagnostic =
          [weak](std::string msg) {
            if (Impl* self = weak.Get()) {
              self->startup_diagnostics.push_back(std::move(msg));
            }
          },
      .fail_fast = !effective_async_mcp,
      .strict_config = options.strict_mcp_config,
  };

  if (initial_resources.cwd == open_spec.cwd) {
    session_config.initial_resources = std::move(initial_resources);
  }

  PIKE_ASSIGN_OR_RETURN(impl->coordinator,
                        pike::session::SessionCoordinator::Open(
                            impl->loop, *impl->model_runtime, *impl->pipeline,
                            std::move(session_config), open_spec));
  PIKE_TRY(impl->AwaitInitialMcpIfSync(effective_async_mcp));

  return std::make_unique<SessionChannel>(PassKey{}, std::move(impl));
}

pike::EventLoop& SessionChannel::Loop() noexcept { return impl_->loop; }

pike::HttpClient& SessionChannel::Http() noexcept {
  return *impl_->http_client;
}

pike::OffloadPool& SessionChannel::Offload() noexcept {
  return *impl_->offload_pool;
}

pike::ai::ModelRuntime& SessionChannel::Models() noexcept {
  return *impl_->model_runtime;
}

const pike::ai::ModelRuntime& SessionChannel::Models() const noexcept {
  return *impl_->model_runtime;
}

const pike::session::ReadModelBase& SessionChannel::Snapshot() const noexcept {
  return impl_->coordinator->Snapshot();
}

std::optional<pike::Error> SessionChannel::LastRunError() const {
  return impl_->coordinator->LastRunError();
}

pike::Result<void> SessionChannel::Submit(
    const pike::session::SessionCommand& command) {
  if (const auto* update =
          std::get_if<pike::session::SetExecutionPolicy>(&command)) {
    auto policy = update->policy;
    PIKE_TRY(pike::tools::ResolvePolicyRoots(policy, Snapshot().cwd));
    PIKE_TRY(
        pike::tools::ValidatePolicyReplacement(impl_->launch_policy, policy));
    return impl_->coordinator->Submit(
        pike::session::SetExecutionPolicy{.policy = std::move(policy)});
  }
  return impl_->coordinator->Submit(command);
}

void SessionChannel::SubmitPromptAsync(
    pike::session::SubmitPrompt command,
    std::move_only_function<void(pike::Status)> on_complete,
    std::move_only_function<void()> before_admission) {
  impl_->coordinator->SubmitPromptAsync(
      std::move(command), std::move(on_complete), std::move(before_admission));
}

bool SessionChannel::HasPendingSubmission() const noexcept {
  return impl_->coordinator->HasPendingSubmission();
}

pike::Result<void> SessionChannel::EnsureFullHistoryLoaded() {
  if (impl_->coordinator == nullptr) {
    return pike::Ok();
  }
  return impl_->coordinator->EnsureFullHistoryLoaded();
}

pike::Result<bool> SessionChannel::HasTurnOnActiveBranch(
    std::string_view turn_id) {
  if (impl_->coordinator == nullptr) {
    return false;
  }
  return impl_->coordinator->HasTurnOnActiveBranch(turn_id);
}

pike::Result<SessionChannel::InjectHistoryResult> SessionChannel::InjectHistory(
    const pike::session::InjectHistory& command) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->InjectHistory(command);
}

pike::Result<pike::session::ForkSnapshotResult> SessionChannel::ForkSnapshot(
    const pike::session::ForkSnapshotRequest& request) const {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->ForkSnapshot(request);
}
pike::session::ReadModelSubscription SessionChannel::Subscribe(
    EventCallback callback) {
  return impl_->coordinator->Subscribe(std::move(callback));
}

pike::Result<void> SessionChannel::SwitchModel(
    std::string_view model, std::optional<pike::ai::ThinkingLevel> thinking) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->Submit(
      pike::session::SessionCommand{pike::session::SwitchModel{
          .model = std::string{model}, .thinking = thinking}});
}

pike::Result<std::optional<SessionChannel::ModelCycleResult>>
SessionChannel::CycleModel(bool backward) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->CycleModel(backward);
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
SessionChannel::CycleThinkingLevel() {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->CycleThinkingLevel();
}

std::string_view SessionChannel::WorkspaceRoot() const noexcept {
  const auto& snap = impl_->coordinator->Snapshot();
  if (!snap.cwd.empty()) {
    return snap.cwd;
  }
  return impl_->workspace_root;
}

std::string_view SessionChannel::SessionDir() const noexcept {
  const auto& snap = impl_->coordinator->Snapshot();
  if (!snap.session_dir.empty()) {
    return snap.session_dir;
  }
  return impl_->session_dir;
}

std::vector<std::string> SessionChannel::ActiveToolNames() const {
  return impl_->pipeline ? impl_->pipeline->ActiveToolNames()
                         : std::vector<std::string>{};
}

const std::vector<std::string>& SessionChannel::StartupDiagnostics()
    const noexcept {
  return impl_->startup_diagnostics;
}

}  // namespace pike::frontend
