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
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/CancelSlot.hpp"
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

bool HasAnyProxyEnv() noexcept {
  for (const char* var : {"ALL_PROXY", "HTTPS_PROXY", "HTTP_PROXY", "all_proxy",
                          "https_proxy", "http_proxy"}) {
    if (const char* v = std::getenv(var); v != nullptr && v[0] != '\0') {
      return true;
    }
  }
  return false;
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
  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  // Member declaration order enforces safe RAII teardown:
  //   coordinator -> mcp -> pipeline -> offload_pool -> model_runtime ->
  //   http_client -> loop.
  pike::EventLoop loop{};
  std::unique_ptr<pike::HttpClient> http_client{};
  std::unique_ptr<pike::ai::ModelRuntime> model_runtime{};
  std::unique_ptr<pike::OffloadPool> offload_pool{};
  std::unique_ptr<pike::tools::ToolPipeline> pipeline{};
  std::unique_ptr<pike::session::SessionMcpAttachment> mcp{};
  std::unique_ptr<pike::session::SessionCoordinator> coordinator{};

  pike::LifetimeOwner<Impl> lifetime{this};
  pike::ai::CatalogSubscription catalog_sync_sub{};
  pike::CancelSlot pending_model_op{};
  std::string workspace_root{};
  std::string session_dir{};
  std::string config_dir{};
  std::vector<std::string> startup_diagnostics{};
  OAuthPromptCallback on_oauth{};
  bool no_mcp{false};
  bool set_all_proxy_env{false};

  // Temporary reference-backed view caches retained solely for the thin
  // delegating forwarders used by `pike_cli` (#89) and `pike_tui` (#90)
  // until those targets migrate to `channel.Models()` directly.
  std::vector<pike::ai::ModelInfo> available_models_cache{};
  std::vector<std::string> model_ids_cache{};
  std::vector<pike::ai::ScopedModel> scoped_models_cache{};
  std::vector<pike::ai::ProviderStatus> provider_statuses_cache{};

  ~Impl() {
    lifetime.Invalidate();
    pending_model_op.Cancel();
    catalog_sync_sub.Reset();
    coordinator.reset();
    mcp.reset();
    pipeline.reset();
    offload_pool.reset();
    model_runtime.reset();
    http_client.reset();
    if (set_all_proxy_env) {
      ::unsetenv("ALL_PROXY");
      set_all_proxy_env = false;
    }
  }

  void SyncCatalogCache() {
    if (model_runtime == nullptr) {
      available_models_cache.clear();
      model_ids_cache.clear();
      scoped_models_cache.clear();
      provider_statuses_cache.clear();
      return;
    }
    const auto catalog = model_runtime->Catalog();
    available_models_cache.clear();
    model_ids_cache.clear();
    for (pike::ai::ModelInfo& m : catalog.AvailableModels()) {
      if (m.kind == pike::ai::ModelKind::kChat) {
        model_ids_cache.push_back(m.id);
        available_models_cache.push_back(std::move(m));
      }
    }
    if (model_ids_cache.empty() && model_runtime->Inference().IsMock()) {
      model_ids_cache.push_back("mock");
    }
    scoped_models_cache = catalog.ScopedModels();
    provider_statuses_cache = catalog.ProviderStatuses();
  }

  pike::Status RunPrepareForExecutionSync(const Options& options) {
    if (!options.prepare_exec_catalog || model_runtime == nullptr) {
      return pike::Ok();
    }
    std::optional<pike::Status> exec_res;
    auto task = model_runtime->Catalog().PrepareForExecution(
        pike::ai::ExecCatalogOptions{
            .provider = options.provider_override,
            .model_pattern = options.model_pattern,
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

  pike::Status StartInitialMcp(bool async_startup) {
    if (mcp == nullptr || coordinator == nullptr) {
      return pike::Ok();
    }
    const bool project_trusted =
        coordinator->Snapshot().resources.project_trusted;
    PIKE_TRY(mcp->Start(project_trusted, /*fail_fast=*/!async_startup));
    if (async_startup) {
      return pike::Ok();
    }

    std::optional<pike::Status> startup_outcome{};
    pike::AsyncOp wait_op =
        mcp->WatchStartup([&startup_outcome](pike::Status st) {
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
    sel.no_tools = options.tools.no_tools;
    sel.no_builtin_tools = options.tools.no_builtin_tools;
    if (!options.tools.tools.empty()) {
      sel.cli_tools = SplitCsvTokens(options.tools.tools);
    }
    sel.exclude_tools = SplitCsvTokens(options.tools.exclude_tools);
    sel.settings_default_tools =
        initial_resources.settings.merged.default_tools;

    return pike::tools::ToolPipeline::Config{
        .workspace_root = std::string{session_cwd},
        .bash = {.background_tasks_enabled = options.background_tasks_enabled},
        .artifacts_dir = artifacts_dir,
        .selection = std::move(sel),
        .offload_pool = offload_pool.get(),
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
  auto impl = std::make_unique<Impl>();
  impl->on_oauth = std::move(on_oauth);
  impl->no_mcp = options.tools.no_mcp;

  if (!options.session.cwd.empty()) {
    impl->workspace_root = options.session.cwd;
  } else {
    PIKE_ASSIGN_OR_RETURN(impl->workspace_root, ResolveWorkspaceRoot());
  }

  PIKE_ASSIGN_OR_RETURN(const std::optional<std::uint32_t> max_retries,
                        ParseRecoveryMaxRetriesFromEnv());

  if (options.resources.cwd.empty()) {
    options.resources.cwd = impl->workspace_root;
  }
  pike::config::ResourceLoader loader{options.resources};
  PIKE_ASSIGN_OR_RETURN(pike::config::ResourceSnapshot initial_resources,
                        loader.Reload());
  impl->config_dir = initial_resources.config_dir;

  if (initial_resources.settings.merged.http_proxy.has_value() &&
      !initial_resources.settings.merged.http_proxy->empty() &&
      !HasAnyProxyEnv()) {
    ::setenv("ALL_PROXY", initial_resources.settings.merged.http_proxy->c_str(),
             1);
    impl->set_all_proxy_env = true;
  }

  PIKE_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                        pike::HttpClient::Create(impl->loop));
  impl->http_client =
      std::make_unique<pike::HttpClient>(std::move(created_http));

  const std::vector<std::string> split_scopes =
      SplitCsvTokens(options.model_scope_patterns);
  pike::ai::OpenOptions model_opts{
      .cwd = options.resources.cwd,
      .config_dir = impl->config_dir,
      .project_trusted = initial_resources.trust.trusted,
      .provider_override = options.provider_override,
      .api_key_override = options.api_key_override,
      .model_pattern = options.model_pattern,
      .model_scope_patterns = split_scopes,
      .offline = options.offline,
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

  std::string effective_model_pattern = options.model_pattern;
  if (!options.provider_override.empty() && !effective_model_pattern.empty() &&
      effective_model_pattern.find('/') == std::string::npos) {
    effective_model_pattern =
        options.provider_override + "/" + effective_model_pattern;
  }
  const std::vector<std::string> effective_scopes =
      !split_scopes.empty() ? split_scopes
                            : initial_resources.settings.merged.enabled_models;

  PIKE_ASSIGN_OR_RETURN(
      pike::ai::ResolvedSelection selection,
      impl->model_runtime->Catalog().ResolveSelection(pike::ai::SelectionSpec{
          .model_pattern = effective_model_pattern,
          .explicit_thinking = options.thinking_level,
          .scope_patterns = effective_scopes,
          .provider_hint = options.provider_override,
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
  if (max_retries.has_value()) {
    session_config.recovery.max_retries = *max_retries;
  } else {
    session_config.recovery.max_retries =
        initial_resources.settings.merged.retry.enabled
            ? initial_resources.settings.merged.retry.max_retries
            : 0;
  }
  if (!selection.model_key.empty() &&
      !(catalogless_mock && options.model_pattern.empty())) {
    PIKE_TRY(impl->model_runtime->Catalog().SelectModel(selection.model_key));
    session_config.model = selection.model_key;
  }
  session_config.provider = selection.provider;
  if (selection.thinking_level.has_value()) {
    session_config.thinking = *selection.thinking_level;
  }

  const bool offline = impl->model_runtime->Catalog().IsOffline();
  PIKE_ASSIGN_OR_RETURN(impl->offload_pool,
                        (is_mock || offline)
                            ? pike::OffloadPool::CreateInline(impl->loop)
                            : pike::OffloadPool::Create(impl->loop, 2));

  if (options.session.cwd.empty()) {
    options.session.cwd = impl->workspace_root;
  }
  impl->session_dir = options.session.session_dir;

  session_config.resources = options.resources;
  session_config.resources->cwd = options.session.cwd;
  session_config.user_bash_working_directory = options.session.cwd;
  session_config.offload_pool = impl->offload_pool.get();

  impl->pipeline = std::make_unique<pike::tools::ToolPipeline>(
      impl->loop,
      impl->BuildToolConfig(options, initial_resources, options.session.cwd));

  const auto weak = impl->lifetime.Weak();
  pike::session::SessionMcpOptions mcp_opts{
      .mode = impl->no_mcp ? pike::session::SessionMcpMode::kExplicitOnly
                           : pike::session::SessionMcpMode::kDiscoverConfig,
      .shared_http = impl->http_client.get(),
      .on_oauth = impl->on_oauth,
      .default_config_dir = impl->config_dir,
      .on_diagnostic =
          [weak](std::string msg) {
            if (Impl* self = weak.Get()) {
              self->startup_diagnostics.push_back(std::move(msg));
            }
          },
  };
  impl->mcp = std::make_unique<pike::session::SessionMcpAttachment>(
      impl->loop, std::move(mcp_opts));

  if (initial_resources.cwd == options.session.cwd) {
    session_config.initial_resources = std::move(initial_resources);
  }
  session_config.mcp_runtime = &impl->mcp->Port();

  impl->SyncCatalogCache();
  impl->catalog_sync_sub =
      impl->model_runtime->Catalog().SubscribeUpdated([weak]() {
        if (Impl* self = weak.Get()) {
          self->SyncCatalogCache();
        }
      });

  PIKE_ASSIGN_OR_RETURN(impl->coordinator,
                        pike::session::SessionCoordinator::Open(
                            impl->loop, *impl->model_runtime, *impl->pipeline,
                            std::move(session_config), options.session));
  impl->mcp->BindSession(*impl->coordinator, *impl->pipeline,
                         impl->workspace_root);
  PIKE_TRY(impl->StartInitialMcp(options.async_mcp_startup));
  impl->SyncCatalogCache();

  return std::make_unique<SessionChannel>(PassKey{}, std::move(impl));
}

pike::EventLoop& SessionChannel::Loop() noexcept { return impl_->loop; }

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
  return impl_->coordinator->Submit(command);
}

pike::session::ReadModelSubscription SessionChannel::Subscribe(
    EventCallback callback) {
  return impl_->coordinator->Subscribe(std::move(callback));
}

ChannelSubscription SessionChannel::SubscribeCatalogUpdated(
    CatalogUpdatedCallback callback) {
  auto sub = std::make_shared<pike::ai::CatalogSubscription>(
      impl_->model_runtime->Catalog().SubscribeUpdated(std::move(callback)));
  return ChannelSubscription{
      [sub = std::move(sub)]() mutable { sub->Reset(); }};
}

pike::Result<void> SessionChannel::SwitchModel(std::string_view model) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->Submit(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = std::string{model}}});
}

std::optional<pike::ai::ModelInfo> SessionChannel::CurrentModelInfo() const {
  if (impl_->coordinator != nullptr) {
    return impl_->coordinator->CurrentModelInfo();
  }
  return std::nullopt;
}

pike::Result<std::optional<SessionChannel::ModelCycleResult>>
SessionChannel::CycleModel(bool backward) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->CycleModel(backward);
}

std::vector<pike::ai::ThinkingLevel> SessionChannel::AvailableThinkingLevels()
    const {
  return impl_->model_runtime->Catalog().AvailableThinkingLevels(ActiveModel());
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
SessionChannel::CycleThinkingLevel() {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  return impl_->coordinator->CycleThinkingLevel();
}

pike::AsyncOp SessionChannel::RefreshModels(ModelRefreshCallback on_complete) {
  const auto weak = impl_->lifetime.Weak();
  const std::uint64_t gen = impl_->pending_model_op.Begin();
  const pike::OpId outer_op = impl_->loop.CreateOp();
  auto done = std::make_shared<bool>(false);

  auto task = impl_->model_runtime->Catalog().Refresh(
      pike::ai::CatalogRefreshOptions{.force_refresh = true,
                                      .save_cache = true},
      impl_->pending_model_op.cancel.Token());

  pike::AsyncOp task_op = pike::StartTask(
      impl_->loop, std::move(task),
      [weak, gen, outer_op, done, cb = std::move(on_complete)](
          pike::Result<pike::ai::CatalogRefreshReport> res) mutable {
        *done = true;
        std::size_t chat_count = 0;
        if (Impl* self = weak.Get()) {
          self->pending_model_op.Clear(gen);
          self->SyncCatalogCache();
          chat_count = self->available_models_cache.size();
        }
        if (cb) {
          if (!res.has_value()) {
            cb(std::unexpected(std::move(res.error())));
          } else {
            cb(chat_count);
          }
        }
        if (Impl* alive = weak.Get()) {
          alive->loop.Complete(outer_op);
        }
      });

  if (!weak.Alive()) {
    return pike::AsyncOp{.op = outer_op};
  }
  if (*done) {
    impl_->pending_model_op.Clear(gen);
    return pike::AsyncOp{.op = outer_op};
  }
  impl_->pending_model_op.AttachOp(gen, std::move(task_op));
  return pike::AsyncOp{
      .op = outer_op,
      .cancel =
          [weak, gen, outer_op, done]() {
            if (*done) {
              return;
            }
            *done = true;
            if (Impl* self = weak.Get()) {
              if (self->pending_model_op.generation == gen) {
                self->pending_model_op.Cancel();
              }
              self->loop.Complete(outer_op);
            }
          },
  };
}

pike::AsyncOp SessionChannel::ReloadProviders(
    ProviderReloadCallback on_complete, bool refresh_catalog) {
  const auto weak = impl_->lifetime.Weak();
  if (impl_->model_runtime->Inference().IsMock()) {
    impl_->SyncCatalogCache();
    ProviderReloadResult result{
        .available_models = impl_->available_models_cache,
        .provider_statuses = impl_->provider_statuses_cache,
    };
    const pike::OpId op = impl_->loop.CreateOp();
    if (on_complete) {
      on_complete(std::move(result));
    }
    if (Impl* alive = weak.Get()) {
      alive->loop.Complete(op);
    }
    return pike::AsyncOp{.op = op};
  }

  const std::uint64_t gen = impl_->pending_model_op.Begin();
  const pike::OpId outer_op = impl_->loop.CreateOp();
  auto done = std::make_shared<bool>(false);

  auto task = impl_->model_runtime->Providers().Reload(
      pike::ai::ReloadOptions{.refresh_catalog = refresh_catalog,
                              .force_refresh = refresh_catalog},
      impl_->pending_model_op.cancel.Token());

  pike::AsyncOp task_op =
      pike::StartTask(impl_->loop, std::move(task),
                      [weak, gen, outer_op, done, cb = std::move(on_complete)](
                          pike::Result<pike::ai::ReloadReport> res) mutable {
                        *done = true;
                        ProviderReloadResult out{};
                        if (Impl* self = weak.Get()) {
                          self->pending_model_op.Clear(gen);
                          self->SyncCatalogCache();
                          out.available_models = self->available_models_cache;
                          out.provider_statuses = self->provider_statuses_cache;
                        }
                        if (cb) {
                          if (!res.has_value()) {
                            cb(std::unexpected(std::move(res.error())));
                          } else {
                            cb(std::move(out));
                          }
                        }
                        if (Impl* alive = weak.Get()) {
                          alive->loop.Complete(outer_op);
                        }
                      });

  if (!weak.Alive()) {
    return pike::AsyncOp{.op = outer_op};
  }
  if (*done) {
    impl_->pending_model_op.Clear(gen);
    return pike::AsyncOp{.op = outer_op};
  }
  impl_->pending_model_op.AttachOp(gen, std::move(task_op));
  return pike::AsyncOp{
      .op = outer_op,
      .cancel =
          [weak, gen, outer_op, done]() {
            if (*done) {
              return;
            }
            *done = true;
            if (Impl* self = weak.Get()) {
              if (self->pending_model_op.generation == gen) {
                self->pending_model_op.Cancel();
              }
              self->loop.Complete(outer_op);
            }
          },
  };
}

const std::vector<pike::ai::ModelInfo>& SessionChannel::AvailableModels()
    const noexcept {
  return impl_->available_models_cache;
}

const std::vector<std::string>& SessionChannel::ModelIds() const noexcept {
  return impl_->model_ids_cache;
}

const std::vector<pike::ai::ScopedModel>& SessionChannel::ScopedModels()
    const noexcept {
  return impl_->scoped_models_cache;
}

const std::vector<pike::ai::ProviderStatus>& SessionChannel::ProviderStatuses()
    const noexcept {
  return impl_->provider_statuses_cache;
}

void SessionChannel::SetScopedModels(
    std::vector<pike::ai::ScopedModel> scoped) {
  impl_->model_runtime->Catalog().SetScopedModels(std::move(scoped));
  impl_->SyncCatalogCache();
}

std::string_view SessionChannel::ActiveModel() const noexcept {
  const auto& snap = impl_->coordinator->Snapshot();
  if (snap.model == "mock" && impl_->available_models_cache.empty()) {
    return {};
  }
  return snap.model;
}

std::string_view SessionChannel::ProviderName() const noexcept {
  const auto& snap = impl_->coordinator->Snapshot();
  if (!snap.provider.empty()) {
    return snap.provider;
  }
  if (impl_->model_runtime != nullptr &&
      impl_->model_runtime->Inference().IsMock()) {
    return "mock";
  }
  return {};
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
