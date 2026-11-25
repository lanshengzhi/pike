#include "pike/frontend/FrontendRuntime.hpp"

#include "SessionMcpController.hpp"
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
#include "pike/tools/ToolPipeline.hpp"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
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

template <typename RouteCfg>
void ApplyRouteIdleTimeoutIfSupported(
    RouteCfg& route, const std::optional<std::uint64_t>& idle_ms) {
  if (!idle_ms.has_value()) {
    return;
  }
  if constexpr (requires { route.idle_timeout_ms = *idle_ms; }) {
    route.idle_timeout_ms = *idle_ms;
  } else if constexpr (requires {
                         route.idle_timeout = std::chrono::milliseconds{0};
                       }) {
    route.idle_timeout =
        std::chrono::milliseconds{static_cast<std::int64_t>(*idle_ms)};
  }
}

template <typename RouterCfg>
void ApplyRouterIdleTimeoutIfSupported(
    RouterCfg& cfg, const std::optional<std::uint64_t>& idle_ms) {
  if (!idle_ms.has_value()) {
    return;
  }
  if constexpr (requires { cfg.idle_timeout_ms = *idle_ms; }) {
    cfg.idle_timeout_ms = *idle_ms;
  } else if constexpr (requires {
                         cfg.idle_timeout = std::chrono::milliseconds{0};
                       }) {
    cfg.idle_timeout =
        std::chrono::milliseconds{static_cast<std::int64_t>(*idle_ms)};
  }
}

template <typename HttpT = pike::HttpClient>
pike::Result<pike::HttpClient> CreateConfiguredHttpClient(
    pike::EventLoop& loop, const pike::config::Settings& merged,
    bool& used_config_proxy) {
  used_config_proxy = false;
  if constexpr (requires {
                  typename HttpT::Config;
                  HttpT::Create(loop, typename HttpT::Config{});
                }) {
    typename HttpT::Config http_cfg{};
    if constexpr (requires { http_cfg.default_proxy = std::string{}; }) {
      http_cfg.default_proxy = merged.http_proxy.value_or("");
      used_config_proxy = true;
    }
    if (merged.http_idle_timeout_ms.has_value()) {
      if constexpr (requires {
                      http_cfg.default_idle_timeout =
                          std::chrono::milliseconds{0};
                    }) {
        http_cfg.default_idle_timeout = std::chrono::milliseconds{
            static_cast<std::int64_t>(*merged.http_idle_timeout_ms)};
      }
    }
    return HttpT::Create(loop, std::move(http_cfg));
  } else {
    return HttpT::Create(loop);
  }
}

// Reactor-backed wrapper around ModelRouter enforcing Settings
// `http_idle_timeout_ms` across streaming requests on the single-threaded
// EventLoop.
class ConfiguredRouterAdapter final : public pike::ai::ProviderAdapter {
 public:
  ConfiguredRouterAdapter(pike::EventLoop& loop, pike::ai::ModelRouter router,
                          std::optional<std::uint64_t> idle_timeout_ms)
      : loop_(loop),
        router_(std::move(router)),
        idle_timeout_ms_(idle_timeout_ms) {}

  ~ConfiguredRouterAdapter() override {
    *alive_ = false;
    for (const auto& [_, st] : streams_) {
      if (st->timer_id != 0) {
        (void)loop_.CancelTimer(st->timer_id);
        st->timer_id = 0;
      }
    }
    streams_.clear();
  }

  ConfiguredRouterAdapter(const ConfiguredRouterAdapter&) = delete;
  ConfiguredRouterAdapter& operator=(const ConfiguredRouterAdapter&) = delete;
  ConfiguredRouterAdapter(ConfiguredRouterAdapter&&) = delete;
  ConfiguredRouterAdapter& operator=(ConfiguredRouterAdapter&&) = delete;

  pike::Result<pike::OpId> StartStream(
      const pike::ai::InferenceRequest& req, EventCallback on_event,
      CompletionCallback on_complete) override {
    if (!idle_timeout_ms_.has_value() || *idle_timeout_ms_ == 0) {
      return router_.StartStream(req, std::move(on_event),
                                 std::move(on_complete));
    }

    auto state = std::make_shared<StreamWatch>();
    state->timeout =
        std::chrono::milliseconds{static_cast<std::int64_t>(*idle_timeout_ms_)};
    state->user_on_complete = std::move(on_complete);
    const std::shared_ptr<bool> is_alive = alive_;
    ConfiguredRouterAdapter* self = this;

    auto started = router_.StartStream(
        req,
        [self, is_alive, state,
         cb = std::move(on_event)](const pike::ai::StreamEvent& ev) {
          if (state->finished) {
            return;
          }
          state->emitted_any = true;
          if (*is_alive && state->op != 0) {
            self->RearmIdleTimer(state);
          }
          if (cb) {
            cb(ev);
          }
        },
        [self, is_alive, state](pike::Result<void> res) {
          if (state->finished) {
            return;
          }
          state->finished = true;
          if (*is_alive) {
            if (state->timer_id != 0) {
              (void)self->loop_.CancelTimer(state->timer_id);
              state->timer_id = 0;
            }
            if (state->op != 0) {
              self->streams_.erase(state->op);
            }
          }
          if (state->timed_out) {
            pike::Error err = pike::MakeError(
                pike::ErrorCode::kTimeout, "HTTP stream idle timeout exceeded");
            err.partial_output_emitted = state->emitted_any;
            if (state->user_on_complete) {
              auto done = std::move(state->user_on_complete);
              done(std::unexpected(std::move(err)));
            }
            return;
          }
          if (state->user_on_complete) {
            auto done = std::move(state->user_on_complete);
            done(std::move(res));
          }
        });
    if (!started.has_value()) {
      return started;
    }
    state->op = *started;
    if (!state->finished) {
      streams_.emplace(*started, state);
      RearmIdleTimer(state);
    }
    return *started;
  }

  bool Cancel(pike::OpId op) override {
    if (const auto it = streams_.find(op); it != streams_.end()) {
      if (it->second->timer_id != 0) {
        (void)loop_.CancelTimer(it->second->timer_id);
        it->second->timer_id = 0;
      }
    }
    return router_.Cancel(op);
  }

  pike::Result<void> ValidateModel(std::string_view model) const override {
    return router_.ValidateModel(model);
  }

  pike::Result<void> SelectModel(std::string_view model) override {
    return router_.SelectModel(model);
  }

  std::optional<pike::ai::ModelInfo> ResolveModel(
      std::string_view model) const override {
    return router_.ResolveModel(model);
  }

  std::vector<pike::ai::ModelInfo> CatalogModels() const override {
    return router_.CatalogModels();
  }

  pike::AsyncOp StartRefreshCatalog(
      CatalogRefreshCallback on_complete) override {
    return router_.StartRefreshCatalog(std::move(on_complete));
  }

 private:
  struct StreamWatch {
    pike::OpId op{0};
    pike::OpId timer_id{0};
    std::chrono::milliseconds timeout{0};
    CompletionCallback user_on_complete{};
    bool emitted_any{false};
    bool timed_out{false};
    bool finished{false};
  };

  void RearmIdleTimer(const std::shared_ptr<StreamWatch>& state) {
    if (state->timer_id != 0) {
      (void)loop_.CancelTimer(state->timer_id);
      state->timer_id = 0;
    }
    const std::shared_ptr<bool> is_alive = alive_;
    ConfiguredRouterAdapter* self = this;
    state->timer_id =
        loop_.ScheduleTimerAfter(state->timeout, [self, is_alive, state]() {
          if (!*is_alive || state->finished) {
            return;
          }
          state->timer_id = 0;
          state->timed_out = true;
          (void)self->router_.Cancel(state->op);
        });
  }

  pike::EventLoop& loop_;
  pike::ai::ModelRouter router_;
  std::optional<std::uint64_t> idle_timeout_ms_{};
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
  std::unordered_map<pike::OpId, std::shared_ptr<StreamWatch>> streams_{};
};

pike::ai::ModelRouter::Config BuildRouterConfig(
    const pike::config::Settings& merged,
    std::vector<std::string>& diagnostics) {
  pike::ai::ModelRouter::Config cfg;
  ApplyRouterIdleTimeoutIfSupported(cfg, merged.http_idle_timeout_ms);
  for (const auto& [name, ep] : merged.providers) {
    auto proto = pike::ai::ParseProviderProtocol(ep.protocol);
    if (!proto.has_value()) {
      diagnostics.push_back("invalid config.json provider protocol '" +
                            ep.protocol + "' for provider '" + name + "'");
      proto = pike::ai::ProviderProtocol::kAnthropicMessages;
    }
    pike::ai::ProviderRouteConfig route{
        .protocol = *proto,
        .base_url = ep.base_url,
        .api_key_env = ep.api_key_env,
        .extra_headers = ep.extra_headers,
    };
    ApplyRouteIdleTimeoutIfSupported(route, merged.http_idle_timeout_ms);
    cfg.providers.emplace(name, std::move(route));
  }
  if (merged.default_model.has_value() && !merged.default_model->empty()) {
    cfg.default_model = *merged.default_model;
  }
  return cfg;
}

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

struct FrontendRuntime::Impl {
  Impl() = default;
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  struct PendingAsyncTask {
    pike::AsyncOp op{};
    std::shared_ptr<bool> finished{};
    std::optional<pike::OpId> outer_op{};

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
  //   mcp_controller->ShutdownAll() -> engine.reset() ->
  //   mcp_controller->Clear()
  //   -> offload_pool -> adapter -> http_client -> loop.
  pike::EventLoop loop{};
  std::unique_ptr<pike::HttpClient> http_client{};
  std::unique_ptr<pike::ai::ProviderAdapter> adapter{};
  std::unique_ptr<pike::OffloadPool> offload_pool{};
  PendingAsyncTask model_refresh{};
  std::unique_ptr<SessionMcpController> mcp_controller{};
  std::unique_ptr<pike::session::WorkspaceEngine> engine{};
  pike::tools::ToolPipeline* pipeline{nullptr};
  pike::session::SessionCoordinator* coordinator{nullptr};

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
  bool set_all_proxy_env{false};

  std::string FormatActiveModelId(const pike::ai::ModelInfo& m) const {
    if (using_mock_adapter || m.provider.empty()) {
      return m.id;
    }
    return m.provider + "/" + m.id;
  }

  void CancelPendingModelRefresh() { model_refresh.Cancel(loop); }

  ~Impl() {
    *alive = false;
    CancelPendingModelRefresh();
    if (mcp_controller != nullptr) {
      mcp_controller->ShutdownAll();
    }
    coordinator = nullptr;
    pipeline = nullptr;
    engine.reset();
    if (mcp_controller != nullptr) {
      mcp_controller->Clear();
      mcp_controller.reset();
    }
    if (set_all_proxy_env) {
      ::unsetenv("ALL_PROXY");
      set_all_proxy_env = false;
    }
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

    pike::ai::ModelRouter::Config router_cfg =
        BuildRouterConfig(merged, startup_diagnostics);
    if (provider_env != nullptr && *provider_env != '\0') {
      const std::string_view penv{provider_env};
      if (!pike::ai::IsBuiltinProvider(penv) &&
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

    bool used_config_proxy = false;
    PIKE_ASSIGN_OR_RETURN(
        pike::HttpClient created_http,
        CreateConfiguredHttpClient(loop, merged, used_config_proxy));
    if (!used_config_proxy && merged.http_proxy.has_value() &&
        !merged.http_proxy->empty() && !HasAnyProxyEnv()) {
      ::setenv("ALL_PROXY", merged.http_proxy->c_str(), 1);
      set_all_proxy_env = true;
    }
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
    adapter = std::make_unique<ConfiguredRouterAdapter>(
        loop, std::move(router), merged.http_idle_timeout_ms);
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
    std::vector<std::string> host_writable_paths;
    if (!state_dir.empty()) {
      host_writable_paths.push_back(state_dir);
    }
    if (!data_dir.empty()) {
      host_writable_paths.push_back(data_dir);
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
    // Resource snapshots own settings-derived paths. Keep only host-added
    // paths in the coordinator's reset base so /untrust cannot revoke a host
    // path merely because project settings also mention it.
    session_config.sandbox.writable_paths = std::move(host_writable_paths);
    if (!state_dir.empty() &&
        (options.async_mcp_startup || !options.open_initial_session ||
         options.session.mode !=
             pike::session::SessionOpenSpec::Mode::kInMemory)) {
      session_config.snapshots_dir = pike::config::SnapshotsDir(state_dir);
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
      if (scope_patterns.empty() && coordinator != nullptr) {
        const auto& snap = coordinator->Snapshot();
        scope_patterns = snap.resources.settings.enabled_models;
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
          if (mcp_controller != nullptr) {
            mcp_controller->UpdateBaseModel(session_config.model,
                                            session_config.provider);
          }
          if (coordinator != nullptr && !coordinator->HasActiveWork()) {
            const auto& snap = coordinator->Snapshot();
            if (snap.status != pike::session::SessionStatus::kClosed) {
              (void)coordinator->Submit(pike::session::SessionCommand{
                  pike::session::SwitchModel{.model = fallback_active}});
            }
          }
        }
      } else if (const auto info = adapter->ResolveModel(session_config.model);
                 info.has_value() && !info->provider.empty()) {
        provider = info->provider;
        session_config.provider = info->provider;
        if (mcp_controller != nullptr) {
          mcp_controller->UpdateBaseModel(session_config.model,
                                          session_config.provider);
        }
      }
    }
  }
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
  impl->session_config.provider = impl->provider;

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

  Impl* raw_impl = impl.get();
  const std::shared_ptr<bool> alive_ref = impl->alive;
  impl->mcp_controller = std::make_unique<SessionMcpController>(
      *impl->engine,
      SessionMcpController::Options{
          .shared_http = impl->http_client.get(),
          .on_oauth = impl->on_oauth,
          .default_config_dir = impl->config_dir,
          .default_workspace_root = impl->workspace_root,
          .base_session_config = impl->session_config,
          .no_mcp = impl->no_mcp,
          .async_startup = options.async_mcp_startup,
          .on_diagnostic =
              [raw_impl, alive_ref](std::string msg) {
                if (*alive_ref) {
                  raw_impl->startup_diagnostics.push_back(std::move(msg));
                }
              },
      });

  if (options.open_initial_session) {
    PIKE_ASSIGN_OR_RETURN(impl->coordinator,
                          impl->mcp_controller->OpenSession(
                              options.session, {}, options.async_mcp_startup,
                              std::move(initial_resources)));
    impl->pipeline = impl->engine->GetSessionPipeline(impl->coordinator);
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
    if (!pike::ai::IsBuiltinProvider(penv) &&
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

SessionMcpController& FrontendRuntime::McpController() noexcept {
  return *impl_->mcp_controller;
}

pike::Result<pike::session::SessionCoordinator*> FrontendRuntime::OpenSession(
    pike::session::SessionOpenSpec spec,
    std::optional<bool> async_mcp_startup) {
  return impl_->mcp_controller->OpenSession(std::move(spec), {},
                                            async_mcp_startup);
}

pike::Result<void> FrontendRuntime::SwitchModel(std::string_view model) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to FrontendRuntime");
  }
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
  if (impl_->mcp_controller != nullptr) {
    impl_->mcp_controller->UpdateBaseModel(impl_->session_config.model,
                                           impl_->session_config.provider);
  }
  return pike::Ok();
}

std::optional<pike::ai::ModelInfo> FrontendRuntime::CurrentModelInfo() const {
  if (impl_->coordinator != nullptr) {
    if (auto info = impl_->coordinator->CurrentModelInfo(); info.has_value()) {
      return info;
    }
    const auto& snap = impl_->coordinator->Snapshot();
    for (const pike::ai::ModelInfo& m : impl_->available_models) {
      if (m.id == snap.model ||
          (!m.provider.empty() && (m.provider + "/" + m.id) == snap.model)) {
        return m;
      }
    }
    return std::nullopt;
  }
  for (const pike::ai::ModelInfo& m : impl_->available_models) {
    if (m.id == impl_->session_config.model ||
        (!m.provider.empty() &&
         (m.provider + "/" + m.id) == impl_->session_config.model)) {
      return m;
    }
  }
  return std::nullopt;
}

pike::Result<std::optional<FrontendRuntime::ModelCycleResult>>
FrontendRuntime::CycleModel(bool backward) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to FrontendRuntime");
  }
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

  std::string current_model;
  std::string current_thinking_str;
  {
    const auto& snap = impl_->coordinator->Snapshot();
    current_model = snap.model;
    current_thinking_str = snap.thinking_level;
  }
  std::string_view active_id =
      !current_model.empty() ? std::string_view{current_model} : ActiveModel();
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

  const auto current_lvl = pike::ai::ParseThinkingLevel(current_thinking_str);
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
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to FrontendRuntime");
  }
  const auto model_info = CurrentModelInfo();
  if (model_info.has_value() && !model_info->SupportsReasoning()) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  const std::vector<pike::ai::ThinkingLevel> levels =
      pike::ai::AvailableThinkingLevels(model_info);
  if (levels.size() <= 1) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  pike::ai::ThinkingLevel current = pike::ai::ThinkingLevel::kOff;
  {
    const auto& snap = impl_->coordinator->Snapshot();
    current = pike::ai::ParseThinkingLevel(snap.thinking_level)
                  .value_or(pike::ai::ThinkingLevel::kOff);
  }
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
  return impl_->mcp_controller ? impl_->mcp_controller->TotalToolCount() : 0;
}

bool FrontendRuntime::McpStartupPending() const noexcept {
  return impl_->mcp_controller && impl_->mcp_controller->AnyStartupPending();
}

std::uint32_t FrontendRuntime::RecoveryMaxRetries() const noexcept {
  return impl_->session_config.recovery.max_retries;
}

std::vector<std::string> FrontendRuntime::ActiveToolNames() const {
  return impl_->pipeline ? impl_->pipeline->ActiveToolNames()
                         : std::vector<std::string>{};
}

}  // namespace pike::frontend
