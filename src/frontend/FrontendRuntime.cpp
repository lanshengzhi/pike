#include "pike/frontend/FrontendRuntime.hpp"

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRouter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LinuxSandbox.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cctype>
#include <cerrno>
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
  char cwd[PATH_MAX];
  if (::getcwd(cwd, sizeof(cwd)) == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot resolve the working directory: "} +
                          std::strerror(errno));
  }
  return std::string{cwd};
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

std::string ScopeToString(pike::tools::McpConfigScope scope) {
  switch (scope) {
    case pike::tools::McpConfigScope::kUser:
      return "user";
    case pike::tools::McpConfigScope::kProject:
      return "project";
    case pike::tools::McpConfigScope::kExplicit:
      return "explicit";
  }
  return "user";
}

std::string StateToString(pike::tools::McpServerState state) {
  switch (state) {
    case pike::tools::McpServerState::kConnected:
      return "connected";
    case pike::tools::McpServerState::kDisabled:
      return "disabled";
    case pike::tools::McpServerState::kFailed:
      return "failed";
    case pike::tools::McpServerState::kNeedsAuth:
      return "needs-auth";
  }
  return "failed";
}

std::vector<pike::session::ReadMcpServer> ProjectMcpServers(
    const pike::tools::McpHost& host) {
  const auto snapshots = host.ServerSnapshots();
  std::vector<pike::session::ReadMcpServer> out;
  out.reserve(snapshots.size());
  for (const pike::tools::McpServerSnapshot& s : snapshots) {
    out.push_back(pike::session::ReadMcpServer{
        .name = s.name,
        .scope = ScopeToString(s.scope),
        .source_path = s.source_path,
        .override_path = s.override_path,
        .transport =
            s.transport == pike::tools::McpTransport::kStdio ? "stdio" : "http",
        .enabled = s.enabled,
        .exposure = std::string{pike::tools::ToolExposureToString(s.exposure)},
        .state = StateToString(s.state),
        .tool_count = s.tool_count,
        .has_resources = s.has_resources,
        .summary = s.summary,
        .error_message = s.error_message,
        .authorization_url = s.authorization_url,
    });
  }
  return out;
}

bool IsTruthyEnvFlag(std::string_view value) {
  std::string lower;
  lower.reserve(value.size());
  for (const char c : value) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return lower == "1" || lower == "true" || lower == "yes";
}

bool IsOfflineEnv() {
  const char* raw = std::getenv("PIKE_OFFLINE");
  return raw != nullptr && *raw != '\0' && IsTruthyEnvFlag(raw);
}

std::string FormatMcpStartupStatus(
    const std::vector<pike::tools::McpServerSnapshot>& snapshots) {
  if (snapshots.empty()) {
    return {};
  }
  std::size_t connected = 0;
  std::size_t failed = 0;
  std::size_t needs_auth = 0;
  for (const pike::tools::McpServerSnapshot& s : snapshots) {
    switch (s.state) {
      case pike::tools::McpServerState::kConnected:
        ++connected;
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
  if (connected == 0 && failed == 0 && needs_auth == 0) {
    return {};
  }
  std::string msg = "MCP: " + std::to_string(connected) + "/" +
                    std::to_string(snapshots.size()) + " connected";
  if (needs_auth > 0) {
    msg += ", " + std::to_string(needs_auth) + " needs auth";
  }
  if (failed > 0) {
    msg += ", " + std::to_string(failed) + " failed";
  }
  return msg;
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

pike::ai::WireProtocol ToWireProtocol(
    pike::config::ProviderProtocol proto) noexcept {
  switch (proto) {
    case pike::config::ProviderProtocol::kAnthropicMessages:
      return pike::ai::WireProtocol::kAnthropicMessages;
    case pike::config::ProviderProtocol::kOpenAiResponses:
      return pike::ai::WireProtocol::kOpenAiResponses;
    case pike::config::ProviderProtocol::kGeminiGenerateContent:
      return pike::ai::WireProtocol::kGeminiGenerateContent;
    case pike::config::ProviderProtocol::kOpenAiChatCompletions:
      return pike::ai::WireProtocol::kOpenAiChatCompletions;
  }
  return pike::ai::WireProtocol::kOpenAiChatCompletions;
}

pike::ai::ModelRouter::Config BuildRouterConfig(
    const pike::config::Settings& merged) {
  pike::ai::ModelRouter::Config cfg;
  for (const auto& [name, ep] : merged.providers) {
    cfg.providers.emplace(name, pike::ai::ProviderRouteConfig{
                                    .protocol = ToWireProtocol(ep.protocol),
                                    .base_url = ep.base_url,
                                    .api_key_env = ep.api_key_env,
                                    .extra_headers = ep.extra_headers,
                                });
  }
  if (merged.default_model.has_value() && !merged.default_model->empty()) {
    cfg.default_model = *merged.default_model;
  }
  return cfg;
}

bool IsBuiltinProviderName(std::string_view p) noexcept {
  return p == "anthropic" || p == "openai" || p == "gemini" ||
         p == "openrouter";
}

}  // namespace

struct FrontendRuntime::Impl {
  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  // Adapter bridging McpHost into SessionCoordinator::Config::mcp_runtime.
  // Declared before `coordinator` so `coordinator` always destroys first.
  class FrontendMcpPort final : public pike::session::McpRuntimePort {
   public:
    explicit FrontendMcpPort(Impl& owner) noexcept : owner_(owner) {}

    std::vector<pike::session::ReadMcpServer> SnapshotServers() const override {
      return ProjectMcpServers(owner_.mcp_host);
    }

    std::string RenderServersSection() const override {
      return owner_.mcp_host.RenderMcpServersSection();
    }

    bool HasTools() const noexcept override {
      return owner_.mcp_host.HasTools();
    }

    std::move_only_function<void()> StartReload(bool project_trusted,
                                                ReloadCallback done) override {
      return owner_.HandleMcpReload(project_trusted, std::move(done));
    }

    std::move_only_function<void()> StartManage(
        const pike::session::ManageMcp& command, ManageCallback done) override {
      return owner_.HandleMcpManage(command, std::move(done));
    }

   private:
    Impl& owner_;
  };

  struct PendingAsyncTask {
    pike::AsyncOp op{};
    std::shared_ptr<bool> finished{};
    std::optional<pike::OpId> outer_op{};

    [[nodiscard]] bool IsPending() const noexcept {
      return finished != nullptr && !*finished;
    }

    void Clear() {
      op = {};
      finished.reset();
      outer_op.reset();
    }

    void Cancel(pike::EventLoop& loop_ref) {
      if (finished != nullptr) {
        *finished = true;
        finished.reset();
      }
      pike::AsyncOp pending_op = std::move(op);
      const std::optional<pike::OpId> pending_outer = outer_op;
      op = {};
      outer_op.reset();
      pending_op.Cancel();
      if (pending_outer.has_value()) {
        loop_ref.Complete(*pending_outer);
      }
    }
  };

  // Member declaration order and ~Impl() enforce the exact safe teardown
  // sequence:
  //   mcp_host.Stop() -> engine (sessions + pipelines) -> offload_pool
  //   -> adapter -> http_client -> loop.
  pike::EventLoop loop{};
  std::unique_ptr<pike::HttpClient> http_client{};
  std::unique_ptr<pike::ai::ProviderAdapter> adapter{};
  std::unique_ptr<pike::OffloadPool> offload_pool{};
  PendingAsyncTask mcp_startup{};
  pike::AsyncOp active_mcp_reload_op{};
  pike::AsyncOp active_mcp_reconnect_op{};
  PendingAsyncTask model_refresh{};
  FrontendMcpPort mcp_port{*this};
  std::unique_ptr<pike::session::WorkspaceEngine> engine{};
  pike::tools::ToolPipeline* pipeline{nullptr};
  pike::session::SessionCoordinator* coordinator{nullptr};
  pike::tools::McpHost mcp_host{};

  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  pike::session::SessionCoordinator::Config session_config{};
  pike::tools::ToolPipeline::Config tool_config{};
  std::string state_dir{};
  std::string session_dir{};
  std::string workspace_root{};
  std::string config_dir{};
  std::string provider{};
  std::vector<std::string> model_ids{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::vector<pike::ai::ScopedModel> scoped_models{};
  std::vector<std::string> cli_model_scope_patterns{};
  std::vector<std::string> startup_diagnostics{};
  OAuthPromptCallback on_oauth{};
  bool no_mcp{false};
  bool offline{false};
  bool using_mock_adapter{false};
  bool user_overrode_scoped_models{false};

  std::string FormatActiveModelId(const pike::ai::ModelInfo& m) const {
    if (using_mock_adapter || m.provider.empty()) {
      return m.id;
    }
    return m.provider + "/" + m.id;
  }

  void CancelPendingMcpStartup() { mcp_startup.Cancel(loop); }

  void CancelPendingModelRefresh() { model_refresh.Cancel(loop); }

  ~Impl() {
    *alive = false;
    CancelPendingMcpStartup();
    CancelPendingModelRefresh();
    active_mcp_reload_op.Cancel();
    active_mcp_reconnect_op.Cancel();
    mcp_host.Stop();
    coordinator = nullptr;
    pipeline = nullptr;
    engine.reset();
  }

  pike::Status InitProviderAdapter(const pike::config::Settings& merged) {
    const char* provider_env = std::getenv("PIKE_PROVIDER");
    if (provider_env != nullptr && std::string_view{provider_env} == "mock") {
      PIKE_ASSIGN_OR_RETURN(pike::ai::MockScript script,
                            pike::ai::MockScriptFromEnv());
      adapter = std::make_unique<pike::ai::MockAdapter>(std::move(script));
      using_mock_adapter = true;
      provider = "mock";
      for (const pike::ai::ModelInfo& model : adapter->CatalogModels()) {
        if (model.kind == pike::ai::ModelKind::kChat) {
          available_models.push_back(model);
          model_ids.push_back(model.id);
        }
      }
      if (model_ids.empty()) {
        model_ids.push_back("mock");
      } else {
        session_config.model = available_models.front().id;
        if (!available_models.front().provider.empty()) {
          provider = available_models.front().provider;
        }
      }
      return pike::Ok();
    }

    pike::ai::ModelRouter::Config router_cfg = BuildRouterConfig(merged);
    if (provider_env != nullptr && *provider_env != '\0') {
      const std::string_view penv{provider_env};
      if (!IsBuiltinProviderName(penv) &&
          !router_cfg.providers.contains(std::string{penv})) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "Unknown PIKE_PROVIDER '" + std::string{penv} +
                "': expected mock, anthropic, openai, gemini, openrouter, or "
                "a provider configured in config.json");
      }
      router_cfg.default_provider = std::string{penv};
      if (!merged.default_model.has_value() || merged.default_model->empty()) {
        router_cfg.default_model.clear();
        for (const pike::ai::ModelInfo& m : pike::ai::BuiltinCatalog()) {
          if (m.provider == penv) {
            router_cfg.default_model = m.provider + "/" + m.id;
            break;
          }
        }
      }
    }

    PIKE_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                          pike::HttpClient::Create(loop));
    http_client = std::make_unique<pike::HttpClient>(std::move(created_http));
    pike::ai::ModelRouter router{*http_client, std::move(router_cfg)};
    provider = std::string{router.ActiveProvider()};
    session_config.model =
        provider.empty() ? std::string{router.ActiveModel()}
                         : (provider + "/" + std::string{router.ActiveModel()});
    for (const pike::ai::ModelInfo& model : router.CatalogModels()) {
      if (model.kind == pike::ai::ModelKind::kChat) {
        available_models.push_back(model);
        model_ids.push_back(model.id);
      }
    }
    adapter = std::make_unique<pike::ai::ModelRouter>(std::move(router));
    return pike::Ok();
  }

  pike::Status SelectCliModelPattern(
      const Options& options,
      std::optional<pike::ai::ThinkingLevel>& resolved_thinking,
      bool& model_selected_by_cli) {
    if (options.model_pattern.empty()) {
      return pike::Ok();
    }
    if (!available_models.empty()) {
      const pike::ai::CliModelResolution res = pike::ai::ResolveCliModel(
          options.model_pattern, available_models, options.thinking_level);
      if (!res.warning.empty()) {
        startup_diagnostics.push_back(res.warning);
      }
      if (res.model.has_value()) {
        const std::string select_key =
            res.model->provider.empty()
                ? res.model->id
                : (res.model->provider + "/" + res.model->id);
        PIKE_TRY(adapter->SelectModel(select_key));
        session_config.model = FormatActiveModelId(*res.model);
        if (!res.model->provider.empty()) {
          provider = res.model->provider;
        }
        model_selected_by_cli = true;
        if (!resolved_thinking.has_value() && res.thinking_level.has_value()) {
          resolved_thinking = res.thinking_level;
        }
        return pike::Ok();
      }
      if (!using_mock_adapter &&
          options.model_pattern.find('/') != std::string::npos) {
        std::string base_model = options.model_pattern;
        std::optional<pike::ai::ThinkingLevel> suffix_lvl;
        if (const std::size_t colon = base_model.rfind(':');
            colon != std::string::npos) {
          suffix_lvl = pike::ai::ParseThinkingLevel(
              std::string_view{base_model}.substr(colon + 1));
          if (suffix_lvl.has_value()) {
            base_model.erase(colon);
          }
        }
        if (!base_model.empty() &&
            adapter->SelectModel(base_model).has_value()) {
          session_config.model = base_model;
          if (const auto info = adapter->ResolveModel(base_model);
              info.has_value() && !info->provider.empty()) {
            provider = info->provider;
          }
          model_selected_by_cli = true;
          if (!resolved_thinking.has_value() && suffix_lvl.has_value()) {
            resolved_thinking = suffix_lvl;
          }
          return pike::Ok();
        }
      }
      if (!res.error.empty()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument, res.error);
      }
      return pike::Ok();
    }
    // Unmanaged mock adapter (no PIKE_MOCK_MODELS): parse optional
    // `:<thinking>` suffix and pass the base model id through.
    std::string base_model = options.model_pattern;
    const std::size_t colon = base_model.rfind(':');
    if (colon != std::string::npos) {
      const auto suffix_lvl = pike::ai::ParseThinkingLevel(
          std::string_view{base_model}.substr(colon + 1));
      if (suffix_lvl.has_value()) {
        if (!resolved_thinking.has_value()) {
          resolved_thinking = suffix_lvl;
        }
        base_model.erase(colon);
      }
    }
    if (!base_model.empty()) {
      PIKE_TRY(adapter->SelectModel(base_model));
      session_config.model = base_model;
      model_selected_by_cli = true;
    }
    return pike::Ok();
  }

  pike::Status ApplyModelAndThinkingSelection(
      const Options& options,
      const pike::config::ResourceSnapshot& initial_resources) {
    std::vector<std::string> scope_patterns =
        !options.model_scope_patterns.empty()
            ? SplitCsvTokens(options.model_scope_patterns)
            : initial_resources.settings.merged.enabled_models;
    if (!scope_patterns.empty() && !available_models.empty()) {
      pike::ai::ModelScopeResolution scope_res =
          pike::ai::ResolveModelScope(scope_patterns, available_models);
      scoped_models = std::move(scope_res.scoped_models);
      for (std::string& w : scope_res.warnings) {
        startup_diagnostics.push_back(std::move(w));
      }
    }

    std::optional<pike::ai::ThinkingLevel> resolved_thinking =
        options.thinking_level;
    bool model_selected_by_cli = false;
    PIKE_TRY(SelectCliModelPattern(options, resolved_thinking,
                                   model_selected_by_cli));

    const auto& saved_default = initial_resources.settings.merged.default_model;
    if (!model_selected_by_cli && !scoped_models.empty()) {
      const pike::ai::ScopedModel* chosen = &scoped_models.front();
      if (saved_default.has_value() && !saved_default->empty()) {
        for (const pike::ai::ScopedModel& sm : scoped_models) {
          if (sm.model.id == *saved_default ||
              (sm.model.provider + "/" + sm.model.id) == *saved_default) {
            chosen = &sm;
            break;
          }
        }
      }
      const std::string select_key =
          chosen->model.provider.empty()
              ? chosen->model.id
              : (chosen->model.provider + "/" + chosen->model.id);
      if (adapter->SelectModel(select_key).has_value()) {
        session_config.model = FormatActiveModelId(chosen->model);
        if (!chosen->model.provider.empty()) {
          provider = chosen->model.provider;
        }
        if (!resolved_thinking.has_value() &&
            chosen->thinking_level.has_value()) {
          resolved_thinking = chosen->thinking_level;
        }
      }
    } else if (!model_selected_by_cli && !available_models.empty() &&
               saved_default.has_value() && !saved_default->empty()) {
      if (adapter->SelectModel(*saved_default).has_value()) {
        if (const auto info = adapter->ResolveModel(*saved_default);
            info.has_value()) {
          session_config.model = FormatActiveModelId(*info);
          if (!info->provider.empty()) {
            provider = info->provider;
          }
        } else {
          session_config.model = *saved_default;
        }
      }
    }

    if (resolved_thinking.has_value()) {
      pike::ai::ThinkingLevel effective = *resolved_thinking;
      if (const auto info = adapter->ResolveModel(session_config.model);
          info.has_value()) {
        effective = info->ClampThinking(effective);
      }
      session_config.thinking = effective;
    }
    return pike::Ok();
  }

  void ConfigureToolPipeline(
      const Options& options,
      const pike::config::ResourceSnapshot& initial_resources) {
    state_dir.clear();
    if (auto resolved_state = pike::config::ResolveStateDir();
        resolved_state.has_value()) {
      state_dir = std::move(*resolved_state);
    }
    std::string data_dir;
    if (auto resolved_data = pike::config::ResolveDataDir();
        resolved_data.has_value()) {
      data_dir = std::move(*resolved_data);
    }

    const auto& sb_cfg = initial_resources.settings.merged.sandbox;
    pike::LinuxSandboxSpec sandbox_spec{
        .enabled = sb_cfg.enabled,
        .allow_network = sb_cfg.allow_network,
        .workspace_root = workspace_root,
        .writable_paths = sb_cfg.writable_paths,
        .max_memory_mb = sb_cfg.max_memory_mb,
        .max_pids = sb_cfg.max_pids,
    };
    if (!state_dir.empty()) {
      sandbox_spec.writable_paths.push_back(state_dir);
    }
    if (!data_dir.empty()) {
      sandbox_spec.writable_paths.push_back(data_dir);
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

    tool_config = pike::tools::ToolPipeline::Config{
        .workspace_root = workspace_root,
        .artifacts_dir = artifacts_dir,
        .sandbox = sandbox_spec,
        .selection = std::move(sel),
    };

    session_config.approval_mode = options.approval_mode;
    session_config.sandbox = std::move(sandbox_spec);
    if (!state_dir.empty() &&
        (options.async_mcp_startup || !options.open_initial_session ||
         options.session.mode !=
             pike::session::SessionOpenSpec::Mode::kInMemory)) {
      session_config.snapshots_dir = pike::config::SnapshotsDir(state_dir);
    }
  }

  pike::Status StartInitialMcpHost(bool project_trusted) {
    if (no_mcp || pipeline == nullptr) {
      return pike::Ok();
    }
    const pike::tools::LoadMcpConfigOptions mcp_cfg_opts{
        .cwd = workspace_root,
        .config_dir = config_dir,
        .project_trusted = project_trusted,
    };
    std::optional<pike::Result<pike::tools::McpHost>> mcp_result{};
    pike::AsyncOp mcp_op = pike::tools::McpHost::StartFromEnv(
        loop, *pipeline,
        [&mcp_result](pike::Result<pike::tools::McpHost> res) {
          mcp_result = std::move(res);
        },
        pike::tools::McpHost::StartOptions{
            .shared_http = http_client.get(),
            .on_oauth = on_oauth,
            .config_options = &mcp_cfg_opts,
        });
    if (!mcp_result.has_value()) {
      const pike::Status pumped = loop.RunUntil(
          mcp_op.op, pike::EventLoop::Now() + std::chrono::minutes{10});
      if (!pumped.has_value()) {
        mcp_op.Cancel();
        return std::unexpected(pumped.error());
      }
    }
    if (!mcp_result.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "MCP host startup completed without a result");
    }
    if (!mcp_result->has_value()) {
      return std::unexpected(std::move(mcp_result->error()));
    }
    mcp_host = std::move(**mcp_result);
    return pike::Ok();
  }

  void StartInitialMcpHostAsync(bool project_trusted) {
    if (no_mcp || pipeline == nullptr) {
      return;
    }
    CancelPendingMcpStartup();
    const pike::tools::LoadMcpConfigOptions mcp_cfg_opts{
        .cwd = workspace_root,
        .config_dir = config_dir,
        .project_trusted = project_trusted,
    };
    auto finished = std::make_shared<bool>(false);
    auto in_sync_call = std::make_shared<bool>(true);
    mcp_startup.finished = finished;
    const std::shared_ptr<bool> alive_ref = alive;
    mcp_startup.op = pike::tools::McpHost::StartFromEnv(
        loop, *pipeline,
        [this, alive_ref, finished,
         in_sync_call](pike::Result<pike::tools::McpHost> res) mutable {
          if (!*alive_ref || *finished) {
            if (res.has_value()) {
              res->Stop();
            }
            return;
          }
          *finished = true;
          mcp_startup.Clear();

          if (!coordinator || coordinator->Snapshot().status ==
                                  pike::session::SessionStatus::kClosed) {
            if (res.has_value()) {
              res->Stop();
            }
            return;
          }

          if (!res.has_value()) {
            startup_diagnostics.push_back(res.error().message);
            (void)coordinator->Submit(
                pike::session::SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kSync,
                    .status_message =
                        "MCP startup failed: " + res.error().message,
                }});
            return;
          }

          mcp_host = std::move(*res);
          const auto snapshots = mcp_host.ServerSnapshots();
          if (snapshots.empty() && *in_sync_call) {
            return;
          }
          (void)coordinator->Submit(
              pike::session::SessionCommand{pike::session::ManageMcp{
                  .action = pike::session::McpAction::kSync,
                  .status_message = FormatMcpStartupStatus(snapshots),
              }});
        },
        pike::tools::McpHost::StartOptions{
            .shared_http = http_client.get(),
            .on_oauth = on_oauth,
            .config_options = &mcp_cfg_opts,
            .fail_fast = false,
        });
    *in_sync_call = false;
    if (*finished) {
      mcp_startup.Clear();
    }
  }

  void ApplyRefreshedCatalog(const std::vector<pike::ai::ModelInfo>& models) {
    std::vector<pike::ai::ModelInfo> next_available;
    std::vector<std::string> next_ids;
    for (const pike::ai::ModelInfo& model : models) {
      if (model.kind == pike::ai::ModelKind::kChat) {
        next_available.push_back(model);
        next_ids.push_back(model.id);
      }
    }
    available_models = std::move(next_available);
    model_ids = std::move(next_ids);

    if (!user_overrode_scoped_models) {
      std::vector<std::string> scope_patterns = cli_model_scope_patterns;
      if (scope_patterns.empty() && coordinator) {
        scope_patterns =
            coordinator->Snapshot().resources.settings.enabled_models;
      }
      if (!scope_patterns.empty() && !available_models.empty()) {
        pike::ai::ModelScopeResolution scope_res =
            pike::ai::ResolveModelScope(scope_patterns, available_models);
        scoped_models = std::move(scope_res.scoped_models);
      } else if (scope_patterns.empty()) {
        scoped_models.clear();
      }
    } else if (!available_models.empty()) {
      for (pike::ai::ScopedModel& sm : scoped_models) {
        for (const pike::ai::ModelInfo& avail : available_models) {
          if (avail.id == sm.model.id &&
              (sm.model.provider.empty() || avail.provider.empty() ||
               avail.provider == sm.model.provider)) {
            sm.model = avail;
            break;
          }
        }
      }
    }

    if (adapter && !available_models.empty()) {
      const bool active_still_exists =
          !session_config.model.empty() &&
          adapter->ResolveModel(session_config.model).has_value();
      if (!active_still_exists) {
        const pike::ai::ModelInfo& fallback = !scoped_models.empty()
                                                  ? scoped_models.front().model
                                                  : available_models.front();
        const std::string select_key =
            fallback.provider.empty() ? fallback.id
                                      : (fallback.provider + "/" + fallback.id);
        const std::string fallback_active = FormatActiveModelId(fallback);
        if (adapter->SelectModel(select_key).has_value()) {
          session_config.model = fallback_active;
          if (!fallback.provider.empty()) {
            provider = fallback.provider;
            session_config.provider = fallback.provider;
          }
          if (coordinator && !coordinator->HasActiveWork() &&
              coordinator->Snapshot().status !=
                  pike::session::SessionStatus::kClosed) {
            (void)coordinator->Submit(pike::session::SessionCommand{
                pike::session::SwitchModel{.model = fallback_active}});
          }
        }
      } else if (const auto info = adapter->ResolveModel(session_config.model);
                 info.has_value() && !info->provider.empty()) {
        provider = info->provider;
        session_config.provider = info->provider;
      }
    }
  }

  std::move_only_function<void()> HandleMcpReload(
      bool project_trusted,
      std::move_only_function<void(pike::Result<std::size_t>)> done) {
    CancelPendingMcpStartup();
    mcp_host.Stop();
    if (no_mcp || pipeline == nullptr) {
      done(std::size_t{0});
      return {};
    }
    const pike::tools::LoadMcpConfigOptions reload_opts{
        .cwd = workspace_root,
        .config_dir = config_dir,
        .project_trusted = project_trusted,
    };
    active_mcp_reload_op.Cancel();
    auto finished = std::make_shared<bool>(false);
    active_mcp_reload_op = pike::tools::McpHost::StartFromEnv(
        loop, *pipeline,
        [this, finished, done = std::move(done)](
            pike::Result<pike::tools::McpHost> res) mutable {
          if (*finished) {
            return;
          }
          *finished = true;
          active_mcp_reload_op = {};
          if (!res.has_value()) {
            done(std::unexpected(std::move(res.error())));
            return;
          }
          mcp_host = std::move(*res);
          done(mcp_host.ToolCount());
        },
        pike::tools::McpHost::StartOptions{
            .shared_http = http_client.get(),
            .on_oauth = on_oauth,
            .config_options = &reload_opts,
        });
    if (*finished || !active_mcp_reload_op.cancel) {
      return {};
    }
    return [this, finished]() {
      if (*finished) {
        return;
      }
      *finished = true;
      active_mcp_reload_op.Cancel();
    };
  }

  std::move_only_function<void()> HandleMcpManage(
      const pike::session::ManageMcp& cmd,
      std::move_only_function<void(pike::Result<std::string>)> done) {
    if (no_mcp) {
      done(pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "MCP is disabled (--no-mcp)"));
      return {};
    }
    if (mcp_startup.IsPending() &&
        cmd.action != pike::session::McpAction::kSync &&
        cmd.action != pike::session::McpAction::kStatus) {
      if (cmd.action == pike::session::McpAction::kReconnect &&
          cmd.server.empty()) {
        const bool trusted =
            coordinator ? coordinator->Snapshot().resources.project_trusted
                        : false;
        return HandleMcpReload(
            trusted, [done = std::move(done)](
                         pike::Result<std::size_t> reloaded) mutable {
              if (!reloaded.has_value()) {
                done(std::unexpected(std::move(reloaded.error())));
                return;
              }
              done(std::string{"reconnected all enabled MCP servers"});
            });
      }
      done(pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "MCP servers are still starting up; retry once startup finishes or "
          "run /reload"));
      return {};
    }
    switch (cmd.action) {
      case pike::session::McpAction::kSync:
        done(std::string{});
        return {};
      case pike::session::McpAction::kStatus:
        done(std::string{"MCP status refreshed"});
        return {};
      case pike::session::McpAction::kDisable: {
        const pike::Status st = mcp_host.DisableServer(cmd.server);
        if (!st.has_value()) {
          done(std::unexpected(st.error()));
          return {};
        }
        done("MCP server '" + cmd.server + "' disabled");
        return {};
      }
      case pike::session::McpAction::kSetExposure: {
        auto parsed = pike::tools::ParseToolExposure(cmd.exposure);
        if (!parsed.has_value()) {
          done(std::unexpected(parsed.error()));
          return {};
        }
        const pike::Status st = mcp_host.SetServerExposure(cmd.server, *parsed);
        if (!st.has_value()) {
          done(std::unexpected(st.error()));
          return {};
        }
        done("MCP server '" + cmd.server + "' exposure set to " +
             std::string{pike::tools::ToolExposureToString(*parsed)});
        return {};
      }
      case pike::session::McpAction::kLogout: {
        const auto url = mcp_host.ServerHttpUrl(cmd.server);
        if (!url.has_value()) {
          done(pike::Fail(pike::ErrorCode::kNotFound,
                          "MCP HTTP server '" + cmd.server + "' not found"));
          return {};
        }
        auto removed = pike::tools::McpHost::RemoveOAuthCredential(*url);
        if (!removed.has_value()) {
          done(std::unexpected(removed.error()));
          return {};
        }
        done(*removed
                 ? ("logged out of MCP server '" + cmd.server + "'")
                 : ("no stored OAuth credentials for '" + cmd.server + "'"));
        return {};
      }
      case pike::session::McpAction::kEnable:
      case pike::session::McpAction::kReconnect: {
        const bool enable = cmd.action == pike::session::McpAction::kEnable;
        active_mcp_reconnect_op.Cancel();
        auto finished = std::make_shared<bool>(false);
        active_mcp_reconnect_op = mcp_host.StartReconnect(
            loop, cmd.server,
            [this, finished, server = cmd.server, enable,
             done = std::move(done)](pike::Status st) mutable {
              if (*finished) {
                return;
              }
              *finished = true;
              active_mcp_reconnect_op = {};
              if (!st.has_value()) {
                done(std::unexpected(st.error()));
                return;
              }
              if (server.empty()) {
                done(std::string{"reconnected all enabled MCP servers"});
              } else if (enable) {
                done("enabled MCP server '" + server + "'");
              } else {
                done("reconnected MCP server '" + server + "'");
              }
            },
            enable);
        if (*finished || !active_mcp_reconnect_op.cancel) {
          return {};
        }
        return [this, finished]() {
          if (*finished) {
            return;
          }
          *finished = true;
          active_mcp_reconnect_op.Cancel();
        };
      }
    }
    return {};
  }

  void WireMcpSessionHooks() { session_config.mcp_runtime = &mcp_port; }
};

FrontendRuntime::FrontendRuntime(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

FrontendRuntime::~FrontendRuntime() = default;
FrontendRuntime::FrontendRuntime(FrontendRuntime&&) noexcept = default;
FrontendRuntime& FrontendRuntime::operator=(FrontendRuntime&&) noexcept =
    default;

pike::Result<std::unique_ptr<FrontendRuntime>> FrontendRuntime::Open(
    Options options, OAuthPromptCallback on_oauth) {
  auto impl = std::make_unique<Impl>();
  impl->on_oauth = std::move(on_oauth);
  impl->no_mcp = options.tools.no_mcp;
  impl->offline = options.offline || IsOfflineEnv();
  impl->cli_model_scope_patterns = SplitCsvTokens(options.model_scope_patterns);

  if (!options.session.cwd.empty()) {
    impl->workspace_root = options.session.cwd;
  } else {
    PIKE_ASSIGN_OR_RETURN(impl->workspace_root, ResolveWorkspaceRoot());
  }

  PIKE_ASSIGN_OR_RETURN(const std::optional<std::uint32_t> max_retries,
                        ParseRecoveryMaxRetriesFromEnv());
  impl->session_config.env_recovery_max_retries = max_retries;
  if (max_retries.has_value()) {
    impl->session_config.recovery.max_retries = *max_retries;
  }

  if (options.resources.cwd.empty()) {
    options.resources.cwd = impl->workspace_root;
  }
  pike::config::ResourceLoader loader{options.resources};
  PIKE_ASSIGN_OR_RETURN(pike::config::ResourceSnapshot initial_resources,
                        loader.Reload());
  impl->config_dir = initial_resources.config_dir;
  const bool project_trusted = initial_resources.trust.trusted;

  PIKE_TRY(impl->InitProviderAdapter(initial_resources.settings.merged));

  if (!max_retries.has_value()) {
    impl->session_config.recovery.max_retries =
        initial_resources.settings.merged.retry.enabled
            ? initial_resources.settings.merged.retry.max_retries
            : 0;
  }

  PIKE_TRY(impl->ApplyModelAndThinkingSelection(options, initial_resources));
  impl->ConfigureToolPipeline(options, initial_resources);

  PIKE_ASSIGN_OR_RETURN(impl->offload_pool,
                        (impl->using_mock_adapter || impl->offline)
                            ? pike::OffloadPool::CreateInline(impl->loop)
                            : pike::OffloadPool::Create(impl->loop, 2));

  impl->session_config.resources = options.resources;
  impl->session_config.initial_resources = std::move(initial_resources);
  impl->session_config.provider = impl->provider;
  if (options.open_initial_session) {
    impl->WireMcpSessionHooks();
  }

  if (options.session.cwd.empty()) {
    options.session.cwd = impl->workspace_root;
  }
  impl->session_dir = options.session.session_dir;

  pike::session::WorkspaceEngine::Config engine_cfg{
      .default_workspace_root = impl->workspace_root,
      .session_dir = impl->session_dir,
      .in_memory_store = (options.open_initial_session &&
                          options.session.mode ==
                              pike::session::SessionOpenSpec::Mode::kInMemory),
      .state_dir = impl->state_dir,
      .base_session_config = impl->session_config,
      .base_tool_config = impl->tool_config,
  };
  PIKE_ASSIGN_OR_RETURN(impl->engine,
                        pike::session::WorkspaceEngine::Create(
                            impl->loop, *impl->adapter, *impl->offload_pool,
                            std::move(engine_cfg)));

  if (options.open_initial_session) {
    PIKE_ASSIGN_OR_RETURN(impl->coordinator,
                          impl->engine->OpenSession(options.session));
    impl->pipeline = impl->engine->GetSessionPipeline(
        impl->coordinator->Snapshot().session_id);
    impl->session_config.initial_resources.reset();

    if (!options.async_mcp_startup) {
      PIKE_TRY(impl->StartInitialMcpHost(project_trusted));
      if (impl->mcp_host.ToolCount() > 0 ||
          !impl->mcp_host.ServerSnapshots().empty()) {
        (void)impl->coordinator->Submit(
            pike::session::SessionCommand{pike::session::ManageMcp{
                .action = pike::session::McpAction::kSync,
            }});
      }
    } else {
      impl->StartInitialMcpHostAsync(project_trusted);
    }
  } else {
    impl->session_config.initial_resources.reset();
  }

  return std::unique_ptr<FrontendRuntime>{new FrontendRuntime{std::move(impl)}};
}

pike::Result<std::vector<pike::ai::ModelInfo>> FrontendRuntime::DiscoverModels(
    bool /*offline*/) {
  const char* provider_env = std::getenv("PIKE_PROVIDER");
  if (provider_env != nullptr && std::string_view{provider_env} == "mock") {
    PIKE_ASSIGN_OR_RETURN(pike::ai::MockScript script,
                          pike::ai::MockScriptFromEnv());
    std::vector<pike::ai::ModelInfo> models;
    for (const pike::ai::ModelInfo& m : script.models) {
      if (m.kind == pike::ai::ModelKind::kChat) {
        models.push_back(m);
      }
    }
    if (models.empty()) {
      models.push_back(pike::ai::ModelInfo{
          .id = "mock",
          .name = "Mock Model",
          .provider = "mock",
          .kind = pike::ai::ModelKind::kChat,
          .input_modalities = {pike::ai::InputModality::kText,
                               pike::ai::InputModality::kImage},
          .reasoning_levels =
              pike::ai::ThinkingLevelsUpTo(pike::ai::ThinkingLevel::kMax),
          .context_window = 200000,
          .max_output_tokens = 16384,
      });
    }
    return models;
  }
  pike::config::Settings merged{};
  if (const auto cwd = ResolveWorkspaceRoot(); cwd.has_value()) {
    pike::config::ResourceLoader loader{
        pike::config::ResourceLoaderOptions{.cwd = *cwd}};
    if (auto snap = loader.Reload(); snap.has_value()) {
      merged = std::move(snap->settings.merged);
    }
  }
  if (provider_env != nullptr && *provider_env != '\0') {
    const std::string_view penv{provider_env};
    if (!IsBuiltinProviderName(penv) &&
        !merged.providers.contains(std::string{penv})) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Unknown PIKE_PROVIDER '" + std::string{penv} +
              "': expected mock, anthropic, openai, gemini, openrouter, or "
              "a provider configured in config.json");
    }
  }
  std::vector<pike::ai::ModelInfo> models;
  for (const pike::ai::ModelInfo& m : pike::ai::BuiltinCatalog()) {
    if (m.kind == pike::ai::ModelKind::kChat) {
      if (provider_env != nullptr && *provider_env != '\0' &&
          m.provider != std::string_view{provider_env}) {
        continue;
      }
      models.push_back(m);
    }
  }
  return models;
}

pike::EventLoop& FrontendRuntime::Loop() noexcept { return impl_->loop; }

pike::session::WorkspaceEngine& FrontendRuntime::Engine() noexcept {
  return *impl_->engine;
}

pike::session::SessionCoordinator& FrontendRuntime::Session() noexcept {
  return *impl_->coordinator;
}

pike::Result<void> FrontendRuntime::SwitchModel(std::string_view model) {
  PIKE_TRY(impl_->coordinator->Submit(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = std::string{model}}}));
  impl_->session_config.model =
      (model == "mock" && impl_->available_models.empty()) ? std::string{}
                                                           : std::string{model};
  if (const auto info = impl_->adapter->ResolveModel(model);
      info.has_value() && !info->provider.empty()) {
    impl_->provider = info->provider;
    impl_->session_config.provider = info->provider;
  }
  return pike::Ok();
}

namespace {

bool MatchesAvailableModel(
    const pike::ai::ModelInfo& scoped,
    const std::vector<pike::ai::ModelInfo>& available_models) {
  for (const pike::ai::ModelInfo& avail : available_models) {
    if (avail.id == scoped.id &&
        (scoped.provider.empty() || avail.provider.empty() ||
         avail.provider == scoped.provider)) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::optional<pike::ai::ModelInfo> FrontendRuntime::CurrentModelInfo() const {
  if (auto info = impl_->coordinator->CurrentModelInfo(); info.has_value()) {
    return info;
  }
  const pike::session::ReadModelBase snap = impl_->coordinator->Snapshot();
  for (const pike::ai::ModelInfo& m : impl_->available_models) {
    if (m.id == snap.model ||
        (!m.provider.empty() && (m.provider + "/" + m.id) == snap.model)) {
      return m;
    }
  }
  return std::nullopt;
}

pike::Result<std::optional<FrontendRuntime::ModelCycleResult>>
FrontendRuntime::CycleModel(bool backward) {
  const bool is_scoped = !impl_->scoped_models.empty();
  struct Candidate {
    pike::ai::ModelInfo model;
    std::optional<pike::ai::ThinkingLevel> thinking;
    bool has_capabilities{true};
  };
  std::vector<Candidate> list;
  if (is_scoped) {
    for (const pike::ai::ScopedModel& sm : impl_->scoped_models) {
      if (impl_->available_models.empty() ||
          MatchesAvailableModel(sm.model, impl_->available_models)) {
        list.push_back(
            Candidate{.model = sm.model,
                      .thinking = sm.thinking_level,
                      .has_capabilities = !impl_->available_models.empty() ||
                                          sm.model.SupportsReasoning()});
      }
    }
  } else if (!impl_->available_models.empty()) {
    for (const pike::ai::ModelInfo& m : impl_->available_models) {
      list.push_back(Candidate{
          .model = m, .thinking = std::nullopt, .has_capabilities = true});
    }
  } else {
    for (const std::string& id : impl_->model_ids) {
      list.push_back(Candidate{
          .model =
              pike::ai::ModelInfo{
                  .id = id, .name = id, .provider = impl_->provider},
          .thinking = std::nullopt,
          .has_capabilities = false,
      });
    }
  }

  if (list.empty()) {
    return std::optional<ModelCycleResult>{std::nullopt};
  }

  const pike::session::ReadModelBase snap = impl_->coordinator->Snapshot();
  std::string_view active_id =
      !snap.model.empty() ? std::string_view{snap.model} : ActiveModel();
  if (active_id.empty() && impl_->available_models.empty() &&
      impl_->provider == "mock") {
    active_id = "mock";
  }
  int current_index = -1;
  for (std::size_t i = 0; i < list.size(); ++i) {
    const pike::ai::ModelInfo& cm = list[i].model;
    if (cm.id == active_id ||
        (!cm.provider.empty() && (cm.provider + "/" + cm.id) == active_id)) {
      current_index = static_cast<int>(i);
      break;
    }
  }

  std::size_t next_index = 0;
  if (current_index == -1) {
    next_index = backward ? (list.size() - 1) : 0;
  } else if (list.size() == 1) {
    return std::optional<ModelCycleResult>{std::nullopt};
  } else if (backward) {
    next_index = (static_cast<std::size_t>(current_index) + list.size() - 1) %
                 list.size();
  } else {
    next_index = (static_cast<std::size_t>(current_index) + 1) % list.size();
  }

  const Candidate& chosen = list[next_index];
  PIKE_TRY(SwitchModel(impl_->FormatActiveModelId(chosen.model)));

  const auto current_lvl = pike::ai::ParseThinkingLevel(snap.thinking_level);
  pike::ai::ThinkingLevel effective_thinking =
      current_lvl.value_or(pike::ai::ThinkingLevel::kOff);

  if (chosen.thinking.has_value()) {
    const pike::ai::ThinkingLevel target =
        chosen.has_capabilities ? chosen.model.ClampThinking(*chosen.thinking)
                                : *chosen.thinking;
    PIKE_TRY(impl_->coordinator->Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = target}}));
    effective_thinking = target;
  } else if (chosen.has_capabilities && current_lvl.has_value()) {
    const pike::ai::ThinkingLevel clamped =
        chosen.model.ClampThinking(*current_lvl);
    if (clamped != *current_lvl) {
      PIKE_TRY(impl_->coordinator->Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = clamped}}));
    }
    effective_thinking = clamped;
  }

  return std::optional<ModelCycleResult>{ModelCycleResult{
      .model = chosen.model,
      .thinking_level = effective_thinking,
      .is_scoped = is_scoped,
  }};
}

std::vector<pike::ai::ThinkingLevel> FrontendRuntime::AvailableThinkingLevels()
    const {
  return pike::ai::AvailableThinkingLevels(CurrentModelInfo());
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
FrontendRuntime::CycleThinkingLevel() {
  const auto model_info = CurrentModelInfo();
  if (model_info.has_value() && !model_info->SupportsReasoning()) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  const std::vector<pike::ai::ThinkingLevel> levels =
      pike::ai::AvailableThinkingLevels(model_info);
  if (levels.size() <= 1) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  const pike::session::ReadModelBase snap = impl_->coordinator->Snapshot();
  const pike::ai::ThinkingLevel current =
      pike::ai::ParseThinkingLevel(snap.thinking_level)
          .value_or(pike::ai::ThinkingLevel::kOff);
  std::size_t next_idx = 0;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    if (levels[i] == current) {
      next_idx = (i + 1) % levels.size();
      break;
    }
  }
  const pike::ai::ThinkingLevel next = levels[next_idx];
  PIKE_TRY(impl_->coordinator->Submit(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = next}}));
  return std::optional<pike::ai::ThinkingLevel>{next};
}

pike::AsyncOp FrontendRuntime::RefreshModels(ModelRefreshCallback on_complete) {
  impl_->CancelPendingModelRefresh();

  if (impl_->offline || impl_->using_mock_adapter || !impl_->adapter) {
    const pike::OpId op = impl_->loop.CreateOp();
    if (on_complete) {
      on_complete(impl_->available_models.size());
    }
    impl_->loop.Complete(op);
    return pike::AsyncOp{.op = op};
  }

  const pike::OpId op = impl_->loop.CreateOp();
  auto finished = std::make_shared<bool>(false);
  impl_->model_refresh.finished = finished;
  impl_->model_refresh.outer_op = op;
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  Impl* raw_impl = impl_.get();

  pike::AsyncOp adapter_op = impl_->adapter->StartRefreshCatalog(
      [raw_impl, alive_ref, finished, op, cb = std::move(on_complete)](
          pike::Result<std::vector<pike::ai::ModelInfo>> res) mutable {
        if (!*alive_ref || *finished) {
          return;
        }
        *finished = true;
        raw_impl->model_refresh.Clear();

        if (!res.has_value()) {
          if (cb) {
            cb(std::unexpected(std::move(res.error())));
          }
          raw_impl->loop.Complete(op);
          return;
        }
        raw_impl->ApplyRefreshedCatalog(*res);
        if (cb) {
          cb(raw_impl->available_models.size());
        }
        raw_impl->loop.Complete(op);
      });

  if (*finished) {
    impl_->model_refresh.Clear();
    return pike::AsyncOp{.op = op};
  }

  impl_->model_refresh.op = std::move(adapter_op);
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [raw_impl, alive_ref, finished]() {
            if (!*alive_ref || *finished) {
              return;
            }
            raw_impl->CancelPendingModelRefresh();
          },
  };
}

std::string_view FrontendRuntime::ActiveModel() const noexcept {
  return impl_->session_config.model;
}

std::string_view FrontendRuntime::ProviderName() const noexcept {
  return impl_->provider;
}

const std::vector<std::string>& FrontendRuntime::ModelIds() const noexcept {
  return impl_->model_ids;
}

const std::vector<pike::ai::ModelInfo>& FrontendRuntime::AvailableModels()
    const noexcept {
  return impl_->available_models;
}

const std::vector<pike::ai::ScopedModel>& FrontendRuntime::ScopedModels()
    const noexcept {
  return impl_->scoped_models;
}

void FrontendRuntime::SetScopedModels(
    std::vector<pike::ai::ScopedModel> scoped) {
  impl_->scoped_models = std::move(scoped);
  impl_->user_overrode_scoped_models = true;
}

const std::vector<std::string>& FrontendRuntime::StartupDiagnostics()
    const noexcept {
  return impl_->startup_diagnostics;
}

std::string_view FrontendRuntime::WorkspaceRoot() const noexcept {
  return impl_->workspace_root;
}

std::string_view FrontendRuntime::SessionDir() const noexcept {
  return impl_->session_dir;
}

std::size_t FrontendRuntime::McpToolCount() const noexcept {
  return impl_->mcp_host.ToolCount();
}

bool FrontendRuntime::McpStartupPending() const noexcept {
  return impl_->mcp_startup.IsPending();
}

std::uint32_t FrontendRuntime::RecoveryMaxRetries() const noexcept {
  return impl_->session_config.recovery.max_retries;
}

std::vector<std::string> FrontendRuntime::ActiveToolNames() const {
  return impl_->pipeline ? impl_->pipeline->ActiveToolNames()
                         : std::vector<std::string>{};
}

}  // namespace pike::frontend
