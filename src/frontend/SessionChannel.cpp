#include "pike/frontend/SessionChannel.hpp"

#include "ModelControls.hpp"
#include "ProviderConfigBridge.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ModelCatalog.hpp"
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
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <array>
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
    lifetime_.Invalidate();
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
    const auto weak = lifetime_.Weak();

    auto started = router_.StartStream(
        req,
        [weak, state,
         cb = std::move(on_event)](const pike::ai::StreamEvent& ev) {
          if (state->finished) {
            return;
          }
          state->emitted_any = true;
          if (ConfiguredRouterAdapter* self = weak.Get();
              self != nullptr && state->op != 0) {
            self->RearmIdleTimer(state);
          }
          if (cb) {
            cb(ev);
          }
        },
        [weak, state](pike::Result<void> res) {
          if (state->finished) {
            return;
          }
          state->finished = true;
          if (ConfiguredRouterAdapter* self = weak.Get()) {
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

  [[nodiscard]] pike::ai::ModelRouter& Router() noexcept { return router_; }
  [[nodiscard]] const pike::ai::ModelRouter& Router() const noexcept {
    return router_;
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
    const auto weak = lifetime_.Weak();
    state->timer_id = loop_.ScheduleTimerAfter(state->timeout, [weak, state]() {
      ConfiguredRouterAdapter* self = weak.Get();
      if (self == nullptr || state->finished) {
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
  pike::LifetimeOwner<ConfiguredRouterAdapter> lifetime_{this};
  std::unordered_map<pike::OpId, std::shared_ptr<StreamWatch>> streams_{};
};

pike::ai::ModelRouter::Config BuildRouterConfig(
    const pike::config::Settings& merged,
    std::map<std::string, std::string> stored_api_keys, std::string cache_path,
    std::chrono::seconds cache_ttl, std::vector<std::string>& diagnostics) {
  pike::ai::ModelRouter::Config cfg;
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
    cfg.providers.emplace(name, std::move(route));

    if (!ep.models.empty()) {
      std::vector<pike::ai::DeclaredModelEntry> declared;
      declared.reserve(ep.models.size());
      for (const pike::config::DeclaredModelConfig& dm : ep.models) {
        if (!dm.id.empty()) {
          declared.push_back(detail::ConvertDeclaredModel(dm));
        }
      }
      if (!declared.empty()) {
        cfg.declared_models.emplace(name, std::move(declared));
      }
    }
  }
  cfg.stored_api_keys = std::move(stored_api_keys);
  cfg.cache_path = std::move(cache_path);
  cfg.cache_ttl = cache_ttl;
  cfg.auto_load_cache = true;
  if (merged.default_model.has_value() && !merged.default_model->empty()) {
    cfg.default_model = *merged.default_model;
  }
  return cfg;
}

}  // namespace

struct SessionChannel::Impl {
  struct CatalogSubscriber {
    std::uint64_t id{0};
    CatalogUpdatedCallback cb{};
  };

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

  // Member declaration order enforces safe RAII teardown:
  //   coordinator -> mcp -> pipeline -> offload_pool -> adapter ->
  //   http_client -> loop.
  pike::EventLoop loop{};
  std::unique_ptr<pike::HttpClient> http_client{};
  std::unique_ptr<pike::ai::ProviderAdapter> adapter{};
  ConfiguredRouterAdapter* router_adapter{nullptr};
  std::unique_ptr<pike::OffloadPool> offload_pool{};
  PendingAsyncTask model_refresh{};
  std::unique_ptr<pike::tools::ToolPipeline> pipeline{};
  std::unique_ptr<pike::session::SessionMcpAttachment> mcp{};
  std::unique_ptr<pike::session::SessionCoordinator> coordinator{};

  pike::LifetimeOwner<Impl> lifetime{this};
  pike::session::SessionCoordinator::Config session_config{};
  pike::tools::ToolPipeline::Config tool_config{};
  pike::config::ResourceLoaderOptions resource_options{};
  std::chrono::seconds catalog_cache_ttl{
      pike::ai::ModelCatalog::kDefaultCacheTtl};
  std::string state_dir{};
  std::string data_dir{};
  std::string session_dir{};
  std::string workspace_root{};
  std::string config_dir{};
  std::string provider{};
  std::string provider_override{};
  std::string api_key_override{};
  std::string api_key_override_target{};
  detail::ModelControls models{};
  std::vector<pike::ai::ProviderStatus> provider_statuses{};
  std::uint64_t next_catalog_sub_id{1};
  std::vector<CatalogSubscriber> catalog_subscribers{};
  std::vector<std::string> cli_model_scope_patterns{};
  std::vector<std::string> startup_diagnostics{};
  OAuthPromptCallback on_oauth{};
  bool no_mcp{false};
  bool offline{false};
  bool using_mock_adapter{false};
  bool set_all_proxy_env{false};

  void RefreshProviderStatuses() {
    if (router_adapter == nullptr) {
      provider_statuses.clear();
      return;
    }
    provider_statuses = router_adapter->Router().ProviderStatuses();
  }

  void BroadcastCatalogUpdated() {
    const auto weak = lifetime.Weak();
    if (!weak.Alive()) {
      return;
    }
    const std::vector<CatalogSubscriber> copy = catalog_subscribers;
    for (const CatalogSubscriber& sub : copy) {
      if (!weak.Alive()) {
        break;
      }
      if (sub.cb) {
        sub.cb();
      }
    }
  }

  std::string FormatActiveModelId(const pike::ai::ModelInfo& m) const {
    return models.FormatModelKey(m);
  }

  void CancelPendingModelRefresh() { model_refresh.Cancel(loop); }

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

  ~Impl() {
    lifetime.Invalidate();
    CancelPendingModelRefresh();
    catalog_subscribers.clear();
    coordinator.reset();
    mcp.reset();
    pipeline.reset();
    if (set_all_proxy_env) {
      ::unsetenv("ALL_PROXY");
      set_all_proxy_env = false;
    }
  }

  static void ApplyApiKeyToRouterConfig(
      pike::ai::ModelRouter::Config& router_cfg, const std::string& target,
      const std::string& api_key) {
    if (target.empty() || api_key.empty()) {
      return;
    }
    auto it = router_cfg.providers.find(target);
    if (it == router_cfg.providers.end()) {
      if (const auto* preset = pike::ai::FindProviderPreset(target);
          preset != nullptr) {
        pike::ai::ProviderRouteConfig route{};
        route.protocol = preset->protocol;
        route.base_url = std::string{preset->default_base_url};
        route.api_key = api_key;
        router_cfg.providers.emplace(target, std::move(route));
      }
      return;
    }
    it->second.api_key = api_key;
  }

  static std::string ExtractKnownProviderPrefix(
      const pike::ai::ModelRouter::Config& router_cfg,
      std::string_view pattern) {
    while (!pattern.empty() &&
           std::isspace(static_cast<unsigned char>(pattern.front())) != 0) {
      pattern.remove_prefix(1);
    }
    if (const std::size_t slash = pattern.find('/');
        slash != std::string_view::npos && slash > 0) {
      const std::string candidate{pattern.substr(0, slash)};
      if (pike::ai::FindProviderPreset(candidate) != nullptr ||
          router_cfg.providers.contains(candidate)) {
        return candidate;
      }
    }
    return {};
  }

  static pike::Result<std::string> ResolveApiKeyOverrideTarget(
      const pike::ai::ModelRouter::Config& router_cfg,
      const std::string& effective_provider, std::string_view model_pattern,
      const std::vector<std::string>& model_scope_patterns) {
    if (!effective_provider.empty()) {
      return effective_provider;
    }
    if (std::string from_model =
            ExtractKnownProviderPrefix(router_cfg, model_pattern);
        !from_model.empty()) {
      return from_model;
    }
    for (const std::string& raw : model_scope_patterns) {
      std::size_t start = 0;
      while (start <= raw.size()) {
        const std::size_t comma = raw.find(',', start);
        const std::string_view item =
            comma == std::string::npos
                ? std::string_view{raw}.substr(start)
                : std::string_view{raw}.substr(start, comma - start);
        if (std::string from_scope =
                ExtractKnownProviderPrefix(router_cfg, item);
            !from_scope.empty()) {
          return from_scope;
        }
        if (comma == std::string::npos) {
          break;
        }
        start = comma + 1;
      }
    }
    if (!router_cfg.default_provider.empty()) {
      return router_cfg.default_provider;
    }
    if (router_cfg.providers.size() == 1) {
      return router_cfg.providers.begin()->first;
    }
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "--api-key could not determine target provider; specify --provider "
        "<name> or qualify --model/--models as <provider>/<model>");
  }

  pike::Status InitProviderAdapter(const pike::config::Settings& merged,
                                   const Options& options) {
    const char* provider_env = std::getenv("PIKE_PROVIDER");
    const std::string effective_provider =
        !options.provider_override.empty()
            ? options.provider_override
            : (provider_env != nullptr ? std::string{provider_env}
                                       : std::string{});
    if (effective_provider == "mock") {
      PIKE_ASSIGN_OR_RETURN(pike::ai::MockScript script,
                            pike::ai::MockScriptFromEnv());
      adapter = std::make_unique<pike::ai::MockAdapter>(std::move(script));
      using_mock_adapter = true;
      provider = "mock";
      std::vector<pike::ai::ModelInfo> avail;
      std::vector<std::string> ids;
      for (const pike::ai::ModelInfo& model : adapter->CatalogModels()) {
        if (model.kind == pike::ai::ModelKind::kChat) {
          avail.push_back(model);
          ids.push_back(model.id);
        }
      }
      if (ids.empty()) {
        ids.push_back("mock");
      } else {
        session_config.model = avail.front().id;
        if (!avail.front().provider.empty()) {
          provider = avail.front().provider;
        }
      }
      models.SetInitialState(std::move(avail), std::move(ids), {},
                             /*user_overrode=*/false,
                             /*prefer_unqualified_id=*/true);
      return pike::Ok();
    }

    PIKE_ASSIGN_OR_RETURN(auto stored_keys,
                          detail::LoadStoredApiKeys(data_dir));
    const std::string cache_path =
        state_dir.empty() ? std::string{}
                          : pike::config::ModelCatalogCachePath(state_dir);

    pike::ai::ModelRouter::Config router_cfg =
        BuildRouterConfig(merged, std::move(stored_keys), cache_path,
                          catalog_cache_ttl, startup_diagnostics);
    if (!effective_provider.empty()) {
      const std::string_view penv{effective_provider};
      if (pike::ai::FindProviderPreset(penv) == nullptr &&
          !router_cfg.providers.contains(effective_provider)) {
        const std::string_view source =
            !options.provider_override.empty() ? "--provider" : "PIKE_PROVIDER";
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "Unknown " + std::string{source} + " '" + effective_provider +
                "': expected mock, anthropic, openai, gemini, openrouter, or "
                "a provider configured in config.json");
      }
      router_cfg.default_provider = effective_provider;
      if (!merged.default_model.has_value() || merged.default_model->empty()) {
        router_cfg.default_model.clear();
      }
    }

    if (!options.api_key_override.empty()) {
      PIKE_ASSIGN_OR_RETURN(
          api_key_override_target,
          ResolveApiKeyOverrideTarget(router_cfg, effective_provider,
                                      options.model_pattern,
                                      options.model_scope_patterns));
      ApplyApiKeyToRouterConfig(router_cfg, api_key_override_target,
                                options.api_key_override);
    }

    PIKE_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                          pike::HttpClient::Create(loop));
    if (merged.http_proxy.has_value() && !merged.http_proxy->empty() &&
        !HasAnyProxyEnv()) {
      ::setenv("ALL_PROXY", merged.http_proxy->c_str(), 1);
      set_all_proxy_env = true;
    }
    http_client = std::make_unique<pike::HttpClient>(std::move(created_http));
    pike::ai::ModelRouter router{*http_client, std::move(router_cfg)};
    if (const auto& cache_report = router.LastCacheLoadReport();
        cache_report.corrupted && !cache_report.warning.empty()) {
      startup_diagnostics.push_back(cache_report.warning);
    }
    provider = std::string{router.ActiveProvider()};
    const std::string_view active_m = router.ActiveModel();
    session_config.model =
        active_m.empty()
            ? std::string{}
            : (provider.empty() ? std::string{active_m}
                                : (provider + "/" + std::string{active_m}));
    std::vector<pike::ai::ModelInfo> avail;
    std::vector<std::string> ids;
    for (const pike::ai::ModelInfo& model : router.AvailableModels()) {
      if (model.kind == pike::ai::ModelKind::kChat) {
        avail.push_back(model);
        ids.push_back(model.id);
      }
    }
    models.SetInitialState(std::move(avail), std::move(ids), {},
                           /*user_overrode=*/false,
                           /*prefer_unqualified_id=*/false);
    auto configured_adapter = std::make_unique<ConfiguredRouterAdapter>(
        loop, std::move(router), merged.http_idle_timeout_ms);
    router_adapter = configured_adapter.get();
    adapter = std::move(configured_adapter);
    return pike::Ok();
  }

  pike::Status SelectCliModelPattern(
      const Options& options,
      std::optional<pike::ai::ThinkingLevel>& resolved_thinking,
      bool& model_selected_by_cli) {
    if (options.model_pattern.empty()) {
      return pike::Ok();
    }
    const std::string effective_pattern =
        (!options.provider_override.empty() &&
         options.model_pattern.find('/') == std::string::npos)
            ? (options.provider_override + "/" + options.model_pattern)
            : options.model_pattern;
    const auto& available = models.AvailableModels();
    if (!available.empty()) {
      const pike::ai::CliModelResolution res = pike::ai::ResolveCliModel(
          effective_pattern, available, options.thinking_level);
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
          effective_pattern.find('/') != std::string::npos) {
        std::string base_model = effective_pattern;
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
      if (!using_mock_adapter) {
        if (const auto info = adapter->ResolveModel(base_model);
            info.has_value() && !info->provider.empty()) {
          provider = info->provider;
        }
      }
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
    if (!scope_patterns.empty() && !models.AvailableModels().empty()) {
      pike::ai::ModelScopeResolution scope_res =
          pike::ai::ResolveModelScope(scope_patterns, models.AvailableModels());
      models.ReplaceScopedModels(std::move(scope_res.scoped_models));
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
    const auto& scoped = models.ScopedModels();
    if (!model_selected_by_cli && !scoped.empty()) {
      const pike::ai::ScopedModel* chosen = &scoped.front();
      if (saved_default.has_value() && !saved_default->empty()) {
        for (const pike::ai::ScopedModel& sm : scoped) {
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
    } else if (!model_selected_by_cli && !models.AvailableModels().empty() &&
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

  void ResolveDataAndStateDirs() {
    state_dir.clear();
    if (auto resolved_state = pike::config::ResolveStateDir();
        resolved_state.has_value()) {
      state_dir = std::move(*resolved_state);
    }
    data_dir.clear();
    if (auto resolved_data = pike::config::ResolveDataDir();
        resolved_data.has_value()) {
      data_dir = std::move(*resolved_data);
    }
  }

  void ConfigureToolPipeline(
      const Options& options,
      const pike::config::ResourceSnapshot& initial_resources) {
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
        .bash = {.background_tasks_enabled = options.background_tasks_enabled},
        .artifacts_dir = artifacts_dir,
        .selection = std::move(sel),
    };
  }

  void SelectFallbackModelAfterRefresh(
      const std::optional<std::string>& preferred_default) {
    const auto& available = models.AvailableModels();
    const auto& scoped = models.ScopedModels();
    std::string select_key;
    std::string fallback_active;
    std::string fallback_provider;
    if (preferred_default.has_value() && !preferred_default->empty()) {
      if (const auto info = adapter->ResolveModel(*preferred_default);
          info.has_value()) {
        select_key = info->provider.empty() ? info->id
                                            : (info->provider + "/" + info->id);
        fallback_active = FormatActiveModelId(*info);
        fallback_provider = info->provider;
      }
    }
    if (select_key.empty()) {
      const pike::ai::ModelInfo& fallback =
          !scoped.empty() ? scoped.front().model : available.front();
      select_key = fallback.provider.empty()
                       ? fallback.id
                       : (fallback.provider + "/" + fallback.id);
      fallback_active = FormatActiveModelId(fallback);
      fallback_provider = fallback.provider;
    }
    if (!adapter->SelectModel(select_key).has_value()) {
      return;
    }
    session_config.model = fallback_active;
    if (!fallback_provider.empty()) {
      provider = fallback_provider;
      session_config.provider = fallback_provider;
    }
    if (coordinator != nullptr && !coordinator->HasActiveWork() &&
        coordinator->Snapshot().status !=
            pike::session::SessionStatus::kClosed) {
      (void)coordinator->Submit(pike::session::SessionCommand{
          pike::session::SwitchModel{.model = fallback_active}});
    }
  }

  std::size_t ApplyRefreshedCatalog(
      const std::vector<pike::ai::ModelInfo>& catalog,
      const std::optional<std::string>& preferred_default = std::nullopt,
      bool broadcast = true) {
    std::vector<std::string> scope_patterns = cli_model_scope_patterns;
    if (scope_patterns.empty() && coordinator != nullptr) {
      scope_patterns =
          coordinator->Snapshot().resources.settings.enabled_models;
    }
    models.ApplyCatalog(catalog, scope_patterns, /*filter_chat_only=*/true);

    const auto& available = models.AvailableModels();
    if (adapter && !available.empty()) {
      const auto resolved_active =
          !session_config.model.empty()
              ? adapter->ResolveModel(session_config.model)
              : std::nullopt;
      bool active_still_exists = resolved_active.has_value();
      if (active_still_exists && router_adapter != nullptr &&
          !resolved_active->provider.empty()) {
        if (const auto st =
                router_adapter->Router().Catalog().FindProviderStatus(
                    resolved_active->provider);
            st.has_value() && !st->ready) {
          active_still_exists = false;
        }
      }
      if (!active_still_exists) {
        SelectFallbackModelAfterRefresh(preferred_default);
        if (coordinator != nullptr) {
          coordinator->RefreshModelMetadata();
        }
      } else {
        if (!resolved_active->provider.empty()) {
          provider = resolved_active->provider;
          session_config.provider = resolved_active->provider;
        }
        if (coordinator != nullptr) {
          coordinator->RefreshModelMetadata();
        }
      }
    } else if (!using_mock_adapter && available.empty() &&
               router_adapter != nullptr) {
      const std::string_view active_prov =
          router_adapter->Router().ActiveProvider();
      const std::string_view active_mod =
          router_adapter->Router().ActiveModel();
      provider = std::string{active_prov};
      session_config.provider = provider;
      session_config.model =
          active_mod.empty()
              ? std::string{}
              : (provider.empty() ? std::string{active_mod}
                                  : (provider + "/" + std::string{active_mod}));
      if (coordinator != nullptr) {
        if (session_config.model.empty()) {
          if (!coordinator->HasActiveWork() &&
              coordinator->Snapshot().status !=
                  pike::session::SessionStatus::kClosed) {
            coordinator->ClearActiveModel();
          }
        } else {
          coordinator->RefreshModelMetadata();
        }
      }
    }
    RefreshProviderStatuses();
    const std::size_t count = models.AvailableModels().size();
    if (broadcast) {
      BroadcastCatalogUpdated();
    }
    return count;
  }

  std::string ExtractKnownProviderPrefix(std::string_view spec) const {
    if (router_adapter == nullptr || spec.empty()) {
      return {};
    }
    std::string_view base = spec;
    if (const std::size_t colon = base.rfind(':');
        colon != std::string_view::npos &&
        pike::ai::ParseThinkingLevel(base.substr(colon + 1)).has_value()) {
      base = base.substr(0, colon);
    }
    auto to_lower = [](std::string_view s) {
      std::string out;
      out.reserve(s.size());
      for (const char c : s) {
        out.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      }
      return out;
    };
    const std::string lower_base = to_lower(base);
    std::string matched;
    for (const pike::ai::ProviderStatus& st :
         router_adapter->Router().ProviderStatuses()) {
      const std::string prefix = to_lower(st.name) + "/";
      if (lower_base.starts_with(prefix) && st.name.size() >= matched.size() &&
          base.size() > prefix.size()) {
        matched = st.name;
      }
    }
    if (!matched.empty()) {
      return matched;
    }
    for (const pike::ai::ModelInfo& m : models.AvailableModels()) {
      if (to_lower(m.id) == lower_base && !m.provider.empty()) {
        return m.provider;
      }
    }
    auto ready_preset = [&](std::string_view preset_name) -> std::string {
      if (const auto st = router_adapter->Router().Catalog().FindProviderStatus(
              preset_name);
          st.has_value() && st->ready) {
        return std::string{preset_name};
      }
      return {};
    };
    if (lower_base.starts_with("claude-")) {
      return ready_preset("anthropic");
    }
    if (lower_base.starts_with("gpt-") || lower_base.starts_with("o1") ||
        lower_base.starts_with("o3") || lower_base.starts_with("o4") ||
        lower_base.starts_with("codex-")) {
      return ready_preset("openai");
    }
    if (lower_base.starts_with("gemini-")) {
      return ready_preset("gemini");
    }
    return {};
  }

  std::string ResolveCandidateExecProvider(
      const Options& options, const pike::config::Settings& merged) const {
    if (router_adapter == nullptr) {
      return {};
    }
    pike::ai::ModelRouter& router = router_adapter->Router();
    if (!options.model_pattern.empty()) {
      if (std::string from_cli =
              ExtractKnownProviderPrefix(options.model_pattern);
          !from_cli.empty()) {
        return from_cli;
      }
    }
    if (!options.provider_override.empty() &&
        options.provider_override != "mock") {
      return options.provider_override;
    }
    if (const char* penv = std::getenv("PIKE_PROVIDER");
        penv != nullptr && *penv != '\0' && std::string_view{penv} != "mock") {
      return std::string{penv};
    }
    if (options.model_pattern.empty() && merged.default_model.has_value() &&
        !merged.default_model->empty()) {
      if (std::string from_default =
              ExtractKnownProviderPrefix(*merged.default_model);
          !from_default.empty()) {
        return from_default;
      }
    }
    std::string sole_uncached;
    std::size_t uncached_count = 0;
    for (const pike::ai::ProviderStatus& st : router.ProviderStatuses()) {
      if (st.ready && !router.HasProviderCache(st.name)) {
        sole_uncached = st.name;
        ++uncached_count;
      }
    }
    if (uncached_count == 1) {
      return sole_uncached;
    }
    return ResolveActiveExecProvider();
  }

  std::string ResolveActiveExecProvider() const {
    if (router_adapter == nullptr) {
      return {};
    }
    if (!provider.empty()) {
      return provider;
    }
    if (const std::size_t slash = session_config.model.find('/');
        slash != std::string::npos && slash > 0) {
      return session_config.model.substr(0, slash);
    }
    for (const pike::ai::ProviderStatus& st :
         router_adapter->Router().ProviderStatuses()) {
      if (st.ready) {
        return st.name;
      }
    }
    return {};
  }

  pike::Status EnsureExecCatalogReadyImpl(
      std::chrono::milliseconds cold_probe_timeout,
      std::string explicit_provider = {}) {
    if (using_mock_adapter || router_adapter == nullptr) {
      return pike::Ok();
    }
    pike::ai::ModelRouter& router = router_adapter->Router();
    const std::string active_prov = !explicit_provider.empty()
                                        ? std::move(explicit_provider)
                                        : ResolveActiveExecProvider();
    if (active_prov.empty()) {
      return pike::Fail(
          pike::ErrorCode::kAuthError,
          "No configured LLM providers are ready. Run 'pike provider add' or "
          "'pike provider login <provider>' to configure a provider.");
    }
    if (const auto st = router.Catalog().FindProviderStatus(active_prov);
        st.has_value() && !st->ready) {
      return pike::Fail(pike::ErrorCode::kAuthError, st->missing_reason);
    }
    if (offline) {
      return pike::Ok();
    }

    // Warm cache: start immediately (0ms). If stale, kick off a non-blocking
    // background If-None-Match refresh on the EventLoop without waiting.
    if (router.HasProviderCache(active_prov)) {
      if (router.IsProviderCacheStale(active_prov)) {
        CancelPendingModelRefresh();
        const pike::OpId op = loop.CreateOp();
        auto finished = std::make_shared<bool>(false);
        model_refresh.finished = finished;
        model_refresh.outer_op = op;
        const auto weak = lifetime.Weak();
        pike::AsyncOp bg_op = router.StartRefreshProvider(
            active_prov,
            [weak, finished,
             op](pike::Result<pike::ai::CatalogRefreshReport> report) {
              Impl* self = weak.Get();
              if (self == nullptr || *finished) {
                return;
              }
              *finished = true;
              self->model_refresh.Clear();
              if (report.has_value()) {
                (void)self->ApplyRefreshedCatalog(report->models);
              }
              if (Impl* alive = weak.Get()) {
                alive->loop.Complete(op);
              }
            },
            pike::ai::CatalogRefreshOptions{
                .force_refresh = false,
                .save_cache = true,
            });
        if (*finished) {
          model_refresh.Clear();
        } else {
          model_refresh.op = std::move(bg_op);
        }
      }
      return pike::Ok();
    }

    // Cold start (no cache yet for active provider): perform one bounded
    // short-timeout `/models` probe and degrade gracefully on timeout/failure.
    const std::chrono::milliseconds bounded =
        cold_probe_timeout.count() > 0 ? cold_probe_timeout
                                       : std::chrono::milliseconds{1500};
    std::optional<pike::Result<pike::ai::CatalogRefreshReport>> probe_result;
    pike::AsyncOp probe_op = router.StartRefreshProvider(
        active_prov,
        [&probe_result](pike::Result<pike::ai::CatalogRefreshReport> report) {
          probe_result = std::move(report);
        },
        pike::ai::CatalogRefreshOptions{
            .force_refresh = true,
            .connect_timeout = bounded,
            .total_timeout = bounded,
            .save_cache = true,
        });
    if (!probe_result.has_value() && probe_op.op != 0) {
      const pike::Status pumped =
          loop.RunUntil(probe_op.op, pike::EventLoop::Now() + bounded);
      if (!pumped.has_value()) {
        probe_op.Cancel();
        startup_diagnostics.push_back(
            "Timed out probing /models for provider '" + active_prov + "' (" +
            std::to_string(bounded.count()) +
            "ms); continuing with declared/heuristic metadata");
        return pike::Ok();
      }
    }
    if (!probe_result.has_value()) {
      return pike::Ok();
    }
    if (!probe_result->has_value()) {
      startup_diagnostics.push_back(
          "Failed probing /models for provider '" + active_prov +
          "': " + probe_result->error().message +
          "; continuing with declared/heuristic metadata");
      return pike::Ok();
    }
    for (const pike::ai::ProviderRefreshResult& pr :
         (*probe_result)->providers) {
      if (pr.outcome == pike::ai::ProviderRefreshOutcome::kFailed &&
          !pr.error_message.empty()) {
        startup_diagnostics.push_back(
            "Failed probing /models for provider '" + pr.provider + "': " +
            pr.error_message + "; continuing with declared/heuristic metadata");
      }
    }
    ApplyRefreshedCatalog((*probe_result)->models);
    return pike::Ok();
  }
  pike::Status ReloadProvidersConfig() {
    if (using_mock_adapter || router_adapter == nullptr) {
      RefreshProviderStatuses();
      return pike::Ok();
    }
    CancelPendingModelRefresh();
    ResolveDataAndStateDirs();

    pike::config::ResourceLoader loader{resource_options};
    PIKE_ASSIGN_OR_RETURN(pike::config::ResourceSnapshot reloaded,
                          loader.Reload());
    config_dir = reloaded.config_dir;

    PIKE_ASSIGN_OR_RETURN(auto stored_keys,
                          detail::LoadStoredApiKeys(data_dir));
    const std::string cache_path =
        state_dir.empty() ? std::string{}
                          : pike::config::ModelCatalogCachePath(state_dir);

    pike::ai::ModelRouter::Config router_cfg =
        BuildRouterConfig(reloaded.settings.merged, std::move(stored_keys),
                          cache_path, catalog_cache_ttl, startup_diagnostics);
    if (!provider_override.empty() && provider_override != "mock") {
      router_cfg.default_provider = provider_override;
      if (!reloaded.settings.merged.default_model.has_value() ||
          reloaded.settings.merged.default_model->empty()) {
        router_cfg.default_model.clear();
      }
    } else if (const char* provider_env = std::getenv("PIKE_PROVIDER");
               provider_env != nullptr && *provider_env != '\0' &&
               std::string_view{provider_env} != "mock") {
      router_cfg.default_provider = std::string{provider_env};
      if (!reloaded.settings.merged.default_model.has_value() ||
          reloaded.settings.merged.default_model->empty()) {
        router_cfg.default_model.clear();
      }
    }
    if (!api_key_override.empty()) {
      const std::string& target = !api_key_override_target.empty()
                                      ? api_key_override_target
                                      : router_cfg.default_provider;
      ApplyApiKeyToRouterConfig(router_cfg, target, api_key_override);
    }

    pike::ai::ModelRouter& router = router_adapter->Router();
    router.ReloadConfig(std::move(router_cfg));
    if (const auto& cache_rep = router.LastCacheLoadReport();
        cache_rep.corrupted && !cache_rep.warning.empty()) {
      startup_diagnostics.push_back(cache_rep.warning);
    }
    (void)ApplyRefreshedCatalog(router.AvailableModels(),
                                reloaded.settings.merged.default_model,
                                /*broadcast=*/false);
    return pike::Ok();
  }

  pike::AsyncOp StartRefreshCatalog(ProviderReloadCallback on_complete) {
    CancelPendingModelRefresh();
    const auto weak = lifetime.Weak();

    if (offline || using_mock_adapter || !adapter) {
      RefreshProviderStatuses();
      ProviderReloadResult result{
          .available_models = models.AvailableModels(),
          .provider_statuses = provider_statuses,
      };
      const pike::OpId op = loop.CreateOp();
      BroadcastCatalogUpdated();
      if (on_complete) {
        on_complete(std::move(result));
      }
      if (Impl* alive = weak.Get()) {
        alive->loop.Complete(op);
      }
      return pike::AsyncOp{.op = op};
    }

    const pike::OpId op = loop.CreateOp();
    auto finished = std::make_shared<bool>(false);
    model_refresh.finished = finished;
    model_refresh.outer_op = op;

    pike::AsyncOp adapter_op = adapter->StartRefreshCatalog(
        [weak, finished, op, cb = std::move(on_complete)](
            pike::Result<std::vector<pike::ai::ModelInfo>> res) mutable {
          Impl* self = weak.Get();
          if (self == nullptr || *finished) {
            return;
          }
          *finished = true;
          self->model_refresh.Clear();

          if (!res.has_value()) {
            if (cb) {
              cb(std::unexpected(std::move(res.error())));
            }
            if (Impl* alive = weak.Get()) {
              alive->loop.Complete(op);
            }
            return;
          }
          (void)self->ApplyRefreshedCatalog(*res, std::nullopt,
                                            /*broadcast=*/false);
          ProviderReloadResult result{
              .available_models = self->models.AvailableModels(),
              .provider_statuses = self->provider_statuses,
          };
          self->BroadcastCatalogUpdated();
          if (cb) {
            cb(std::move(result));
          }
          if (Impl* alive = weak.Get()) {
            alive->loop.Complete(op);
          }
        });

    if (!weak.Alive()) {
      return pike::AsyncOp{.op = op};
    }
    if (*finished) {
      model_refresh.Clear();
      return pike::AsyncOp{.op = op};
    }

    model_refresh.op = std::move(adapter_op);
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [weak, finished]() {
              Impl* self = weak.Get();
              if (self == nullptr || *finished) {
                return;
              }
              self->CancelPendingModelRefresh();
            },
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
  impl->offline = options.offline || detail::IsOfflineEnv();
  impl->cli_model_scope_patterns = SplitCsvTokens(options.model_scope_patterns);
  impl->catalog_cache_ttl = options.catalog_cache_ttl;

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
  impl->resource_options = options.resources;
  pike::config::ResourceLoader loader{options.resources};
  PIKE_ASSIGN_OR_RETURN(pike::config::ResourceSnapshot initial_resources,
                        loader.Reload());
  impl->config_dir = initial_resources.config_dir;

  // Resolve data_dir and state_dir BEFORE InitProviderAdapter so
  // ProviderCredentialStore and ModelCatalog disk cache load synchronously in
  // 0ms during startup (ADR-0008).
  impl->provider_override = options.provider_override;
  impl->api_key_override = options.api_key_override;
  impl->ResolveDataAndStateDirs();
  PIKE_TRY(
      impl->InitProviderAdapter(initial_resources.settings.merged, options));

  if (!max_retries.has_value()) {
    impl->session_config.recovery.max_retries =
        initial_resources.settings.merged.retry.enabled
            ? initial_resources.settings.merged.retry.max_retries
            : 0;
  }

  if (options.prepare_exec_catalog) {
    PIKE_TRY(impl->EnsureExecCatalogReadyImpl(
        options.exec_cold_probe_timeout,
        impl->ResolveCandidateExecProvider(options,
                                           initial_resources.settings.merged)));
  }
  PIKE_TRY(impl->ApplyModelAndThinkingSelection(options, initial_resources));
  impl->ConfigureToolPipeline(options, initial_resources);

  PIKE_ASSIGN_OR_RETURN(impl->offload_pool,
                        (impl->using_mock_adapter || impl->offline)
                            ? pike::OffloadPool::CreateInline(impl->loop)
                            : pike::OffloadPool::Create(impl->loop, 2));

  impl->session_config.resources = options.resources;
  impl->session_config.provider = impl->provider;
  impl->session_config.offload_pool = impl->offload_pool.get();

  if (options.session.cwd.empty()) {
    options.session.cwd = impl->workspace_root;
  }
  impl->session_config.user_bash_working_directory = options.session.cwd;
  impl->session_dir = options.session.session_dir;

  impl->tool_config.workspace_root = options.session.cwd;
  impl->tool_config.offload_pool = impl->offload_pool.get();
  impl->pipeline = std::make_unique<pike::tools::ToolPipeline>(
      impl->loop, impl->tool_config);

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

  pike::session::SessionCoordinator::Config init_cfg = impl->session_config;
  if (init_cfg.resources.has_value()) {
    init_cfg.resources->cwd = options.session.cwd;
  }
  if (initial_resources.cwd == options.session.cwd) {
    init_cfg.initial_resources = std::move(initial_resources);
  }
  init_cfg.mcp_runtime = &impl->mcp->Port();
  PIKE_ASSIGN_OR_RETURN(impl->coordinator,
                        pike::session::SessionCoordinator::Open(
                            impl->loop, *impl->adapter, *impl->pipeline,
                            std::move(init_cfg), options.session));
  impl->mcp->BindSession(*impl->coordinator, *impl->pipeline,
                         impl->workspace_root);
  PIKE_TRY(impl->StartInitialMcp(options.async_mcp_startup));
  impl->RefreshProviderStatuses();

  return std::make_unique<SessionChannel>(PassKey{}, std::move(impl));
}

pike::EventLoop& SessionChannel::Loop() noexcept { return impl_->loop; }

const pike::session::ReadModelBase& SessionChannel::Snapshot() const noexcept {
  return impl_->coordinator->Snapshot();
}

std::optional<pike::Error> SessionChannel::LastRunError() const {
  return impl_->coordinator->LastRunError();
}

pike::Result<void> SessionChannel::Submit(
    const pike::session::SessionCommand& command) {
  if (const auto* sw = std::get_if<pike::session::SwitchModel>(&command)) {
    return SwitchModel(sw->model);
  }
  return impl_->coordinator->Submit(command);
}

pike::session::ReadModelSubscription SessionChannel::Subscribe(
    EventCallback callback) {
  return impl_->coordinator->Subscribe(std::move(callback));
}

ChannelSubscription SessionChannel::SubscribeCatalogUpdated(
    CatalogUpdatedCallback callback) {
  const std::uint64_t id = impl_->next_catalog_sub_id++;
  impl_->catalog_subscribers.push_back(
      Impl::CatalogSubscriber{.id = id, .cb = std::move(callback)});
  const auto weak = impl_->lifetime.Weak();
  return ChannelSubscription{[weak, id]() {
    if (Impl* self = weak.Get()) {
      std::erase_if(
          self->catalog_subscribers,
          [id](const Impl::CatalogSubscriber& s) { return s.id == id; });
    }
  }};
}

pike::Result<void> SessionChannel::SwitchModel(std::string_view model) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  PIKE_TRY(impl_->coordinator->Submit(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = std::string{model}}}));
  impl_->session_config.model =
      (model == "mock" && impl_->models.AvailableModels().empty())
          ? std::string{}
          : std::string{model};
  if (const auto info = impl_->adapter->ResolveModel(model);
      info.has_value() && !info->provider.empty()) {
    impl_->provider = info->provider;
    impl_->session_config.provider = info->provider;
  }
  return pike::Ok();
}

std::optional<pike::ai::ModelInfo> SessionChannel::CurrentModelInfo() const {
  if (impl_->coordinator != nullptr) {
    if (auto info = impl_->coordinator->CurrentModelInfo(); info.has_value()) {
      return info;
    }
    return impl_->models.FindModelInfo(impl_->coordinator->Snapshot().model);
  }
  return impl_->models.FindModelInfo(impl_->session_config.model);
}

pike::Result<std::optional<SessionChannel::ModelCycleResult>>
SessionChannel::CycleModel(bool backward) {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  const auto& snap = impl_->coordinator->Snapshot();
  const std::string_view active_id =
      !snap.model.empty() ? std::string_view{snap.model} : ActiveModel();
  const auto plan = impl_->models.PlanModelCycle(active_id, snap.thinking_level,
                                                 ProviderName(), backward);
  if (!plan.has_value()) {
    return std::optional<ModelCycleResult>{std::nullopt};
  }
  PIKE_TRY(SwitchModel(plan->model_key));
  if (plan->set_thinking.has_value()) {
    PIKE_TRY(impl_->coordinator->Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = *plan->set_thinking}}));
  }
  return std::optional<ModelCycleResult>{ModelCycleResult{
      .model = plan->model,
      .thinking_level = plan->effective_thinking,
      .is_scoped = plan->is_scoped,
  }};
}

std::vector<pike::ai::ThinkingLevel> SessionChannel::AvailableThinkingLevels()
    const {
  return impl_->models.AvailableThinkingLevels(ActiveModel(),
                                               CurrentModelInfo());
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
SessionChannel::CycleThinkingLevel() {
  if (impl_->coordinator == nullptr) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "no active session attached to SessionChannel");
  }
  const std::string current_thinking =
      impl_->coordinator->Snapshot().thinking_level;
  const auto next = impl_->models.PlanThinkingCycle(
      ActiveModel(), current_thinking, CurrentModelInfo());
  if (!next.has_value()) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  PIKE_TRY(impl_->coordinator->Submit(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = *next}}));
  return next;
}

pike::AsyncOp SessionChannel::RefreshModels(ModelRefreshCallback on_complete) {
  return impl_->StartRefreshCatalog(
      [cb = std::move(on_complete)](
          pike::Result<ProviderReloadResult> res) mutable {
        if (!cb) {
          return;
        }
        if (!res.has_value()) {
          cb(std::unexpected(std::move(res.error())));
          return;
        }
        cb(res->available_models.size());
      });
}

pike::AsyncOp SessionChannel::ReloadProviders(
    ProviderReloadCallback on_complete, bool refresh_catalog) {
  const auto weak = impl_->lifetime.Weak();
  const pike::Status st = impl_->ReloadProvidersConfig();
  if (!st.has_value()) {
    const pike::OpId op = impl_->loop.CreateOp();
    if (on_complete) {
      on_complete(std::unexpected(st.error()));
    }
    if (Impl* alive = weak.Get()) {
      alive->loop.Complete(op);
    }
    return pike::AsyncOp{.op = op};
  }
  if (!refresh_catalog) {
    ProviderReloadResult result{
        .available_models = impl_->models.AvailableModels(),
        .provider_statuses = impl_->provider_statuses,
    };
    const pike::OpId op = impl_->loop.CreateOp();
    impl_->BroadcastCatalogUpdated();
    if (on_complete) {
      on_complete(std::move(result));
    }
    if (Impl* alive = weak.Get()) {
      alive->loop.Complete(op);
    }
    return pike::AsyncOp{.op = op};
  }
  return impl_->StartRefreshCatalog(std::move(on_complete));
}

const std::vector<pike::ai::ModelInfo>& SessionChannel::AvailableModels()
    const noexcept {
  return impl_->models.AvailableModels();
}

const std::vector<std::string>& SessionChannel::ModelIds() const noexcept {
  return impl_->models.ModelIds();
}

const std::vector<pike::ai::ScopedModel>& SessionChannel::ScopedModels()
    const noexcept {
  return impl_->models.ScopedModels();
}

const std::vector<pike::ai::ProviderStatus>& SessionChannel::ProviderStatuses()
    const noexcept {
  return impl_->provider_statuses;
}

void SessionChannel::SetScopedModels(
    std::vector<pike::ai::ScopedModel> scoped) {
  impl_->models.SetScopedModels(std::move(scoped));
}

std::string_view SessionChannel::ActiveModel() const noexcept {
  const auto& snap = impl_->coordinator->Snapshot();
  if (snap.model == "mock" && impl_->models.AvailableModels().empty()) {
    return {};
  }
  if (!snap.model.empty()) {
    return snap.model;
  }
  return impl_->session_config.model;
}

std::string_view SessionChannel::ProviderName() const noexcept {
  const auto& snap = impl_->coordinator->Snapshot();
  if (!snap.provider.empty()) {
    return snap.provider;
  }
  return impl_->provider;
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

bool SessionChannel::McpStartupPending() const noexcept {
  return impl_->mcp && impl_->mcp->IsStartupPending();
}

}  // namespace pike::frontend
