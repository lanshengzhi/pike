#include "pike/frontend/FrontendRuntime.hpp"

#include "pike/ai/MagpieGateway.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/CodemodeSandbox.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/McpOAuth.hpp"
#include "pike/tools/ToolPipeline.hpp"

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

void ConfigureCodemodeModelBridge(pike::ai::ProviderAdapter& adapter,
                                  pike::tools::ToolPipeline& pipeline) {
  const std::vector<pike::ai::ModelInfo> catalog = adapter.CatalogModels();
  if (catalog.empty()) {
    return;
  }
  bool has_classifier = false;
  bool has_image = false;
  pike::tools::CodemodeModelBridge bridge;
  for (const pike::ai::ModelInfo& m : catalog) {
    if (m.kind == pike::ai::ModelKind::kClassifier) {
      has_classifier = true;
      bridge.models.push_back(m);
    } else if (m.kind == pike::ai::ModelKind::kImage) {
      has_image = true;
      bridge.models.push_back(m);
    }
  }
  if (!has_classifier && !has_image) {
    return;
  }
  if (has_classifier) {
    bridge.classify = [&adapter](std::string_view /*provider*/,
                                 std::string_view model_id,
                                 std::string_view context_json,
                                 pike::tools::CodemodeHostCallback on_complete)
        -> pike::tools::CodemodeHostOperation {
      auto op = adapter.StartClassify(
          model_id, context_json, std::chrono::seconds{60},
          [cb = std::move(on_complete)](pike::Result<std::string> res) mutable {
            if (!cb) return;
            if (!res.has_value()) {
              cb(pike::tools::CodemodeHostOutcome{
                  .success = false,
                  .error = std::move(res.error()),
              });
              return;
            }
            cb(pike::tools::CodemodeHostOutcome{
                .success = true,
                .content = *res,
                .structured_json = std::move(*res),
                .has_structured_json = true,
            });
          });
      return pike::tools::CodemodeHostOperation{.op = op.op,
                                                .cancel = std::move(op.cancel)};
    };
  }
  if (has_image) {
    bridge.generate_images =
        [&adapter](std::string_view /*provider*/, std::string_view model_id,
                   std::string_view context_json,
                   pike::tools::CodemodeHostCallback on_complete)
        -> pike::tools::CodemodeHostOperation {
      auto op = adapter.StartGenerateImages(
          model_id, context_json, std::chrono::seconds{120},
          [cb = std::move(on_complete)](pike::Result<std::string> res) mutable {
            if (!cb) return;
            if (!res.has_value()) {
              cb(pike::tools::CodemodeHostOutcome{
                  .success = false,
                  .error = std::move(res.error()),
              });
              return;
            }
            cb(pike::tools::CodemodeHostOutcome{
                .success = true,
                .content = *res,
                .structured_json = std::move(*res),
                .has_structured_json = true,
            });
          });
      return pike::tools::CodemodeHostOperation{.op = op.op,
                                                .cancel = std::move(op.cancel)};
    };
  }
  pipeline.SetCodemodeModelBridge(std::move(bridge));
}

}  // namespace

struct FrontendRuntime::Impl {
  // Member declaration order enforces the exact safe teardown sequence:
  //   coordinator -> mcp_host -> pipeline -> adapter -> http_client -> loop.
  pike::EventLoop loop{};
  std::unique_ptr<pike::HttpClient> http_client{};
  std::unique_ptr<pike::ai::ProviderAdapter> adapter{};
  std::unique_ptr<pike::tools::ToolPipeline> pipeline{};
  pike::tools::McpHost mcp_host{};
  std::unique_ptr<pike::session::SessionCoordinator> coordinator{};
  pike::tools::McpOperation active_mcp_reload_op{};
  pike::tools::McpOperation active_mcp_reconnect_op{};

  pike::session::SessionCoordinator::Config session_config{};
  std::string session_dir{};
  std::string workspace_root{};
  std::string agent_dir{};
  std::string provider{};
  std::vector<std::string> model_ids{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::vector<pike::ai::ScopedModel> scoped_models{};
  std::vector<std::string> startup_diagnostics{};
  OAuthPromptCallback on_oauth{};
  bool no_mcp{false};
  bool offline{false};
  bool verbose{false};

  ~Impl() {
    if (active_mcp_reload_op.cancel) {
      auto cancel = std::move(active_mcp_reload_op.cancel);
      active_mcp_reload_op = {};
      cancel();
    }
    if (active_mcp_reconnect_op.cancel) {
      auto cancel = std::move(active_mcp_reconnect_op.cancel);
      active_mcp_reconnect_op = {};
      cancel();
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
  impl->offline = options.offline;
  impl->verbose = options.verbose;

  const char* provider_env = std::getenv("PIKE_PROVIDER");
  if (provider_env != nullptr && std::string_view{provider_env} == "mock") {
    PIKE_ASSIGN_OR_RETURN(pike::ai::MockScript script,
                          pike::ai::MockScriptFromEnv());
    impl->adapter = std::make_unique<pike::ai::MockAdapter>(std::move(script));
    impl->provider = "mock";
    for (const pike::ai::ModelInfo& model : impl->adapter->CatalogModels()) {
      if (model.kind == pike::ai::ModelKind::kChat) {
        impl->available_models.push_back(model);
        impl->model_ids.push_back(model.id);
      }
    }
    if (impl->model_ids.empty()) {
      impl->model_ids.push_back("mock");
    } else {
      impl->session_config.model = impl->available_models.front().id;
      if (!impl->available_models.front().provider.empty()) {
        impl->provider = impl->available_models.front().provider;
      }
    }
  } else if (provider_env != nullptr && *provider_env != '\0' &&
             std::string_view{provider_env} != "magpie") {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "PIKE_PROVIDER must be magpie or mock");
  } else {
    PIKE_ASSIGN_OR_RETURN(pike::HttpClient created_http,
                          pike::HttpClient::Create(impl->loop));
    impl->http_client =
        std::make_unique<pike::HttpClient>(std::move(created_http));
    PIKE_ASSIGN_OR_RETURN(
        pike::ai::MagpieGateway gateway,
        pike::ai::MagpieGateway::Connect(impl->loop, *impl->http_client));
    const char* gateway_url = std::getenv("PIKE_GATEWAY_URL");
    impl->provider =
        (gateway_url != nullptr && *gateway_url != '\0') ? "gateway" : "magpie";
    impl->session_config.model = std::string{gateway.ActiveModel()};
    for (const pike::ai::ModelInfo& model : gateway.Models()) {
      if (model.kind == pike::ai::ModelKind::kChat) {
        impl->available_models.push_back(model);
        impl->model_ids.push_back(model.id);
      }
    }
    impl->adapter =
        std::make_unique<pike::ai::MagpieGateway>(std::move(gateway));
  }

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
  impl->agent_dir = initial_resources.agent_dir;

  if (!max_retries.has_value()) {
    impl->session_config.recovery.max_retries =
        initial_resources.settings.merged.retry.enabled
            ? initial_resources.settings.merged.retry.max_retries
            : 0;
  }

  auto split_csv_tokens = [](const std::vector<std::string>& inputs) {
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
        while (!token.empty() &&
               (token.back() == ' ' || token.back() == '\t')) {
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
  };

  // Resolve `--models` (or `settings.enabledModels`) scope against catalog.
  std::vector<std::string> scope_patterns =
      !options.model_scope_patterns.empty()
          ? split_csv_tokens(options.model_scope_patterns)
          : initial_resources.settings.merged.enabled_models;
  if (!scope_patterns.empty() && !impl->available_models.empty()) {
    pike::ai::ModelScopeResolution scope_res =
        pike::ai::ResolveModelScope(scope_patterns, impl->available_models);
    impl->scoped_models = std::move(scope_res.scoped_models);
    for (std::string& w : scope_res.warnings) {
      impl->startup_diagnostics.push_back(std::move(w));
    }
  }

  // Apply `--model <pattern>[:<thinking>]`, scoped model default, settings
  // defaultModel, and `--thinking <level>` in pi precedence order.
  std::optional<pike::ai::ThinkingLevel> resolved_thinking =
      options.thinking_level;
  bool model_selected_by_cli = false;
  if (!options.model_pattern.empty()) {
    if (!impl->available_models.empty()) {
      const pike::ai::CliModelResolution res = pike::ai::ResolveCliModel(
          options.model_pattern, impl->available_models,
          options.thinking_level);
      if (!res.warning.empty()) {
        impl->startup_diagnostics.push_back(res.warning);
      }
      if (!res.error.empty()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument, res.error);
      }
      if (res.model.has_value()) {
        PIKE_TRY(impl->adapter->SelectModel(res.model->id));
        impl->session_config.model = res.model->id;
        if (!res.model->provider.empty()) {
          impl->provider = res.model->provider;
        }
        model_selected_by_cli = true;
        if (!resolved_thinking.has_value() && res.thinking_level.has_value()) {
          resolved_thinking = res.thinking_level;
        }
      }
    } else {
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
        PIKE_TRY(impl->adapter->SelectModel(base_model));
        impl->session_config.model = base_model;
        model_selected_by_cli = true;
      }
    }
  }

  if (!model_selected_by_cli && !impl->scoped_models.empty()) {
    const auto& saved_default = initial_resources.settings.merged.default_model;
    const pike::ai::ScopedModel* chosen = &impl->scoped_models.front();
    if (saved_default.has_value() && !saved_default->empty()) {
      for (const pike::ai::ScopedModel& sm : impl->scoped_models) {
        if (sm.model.id == *saved_default) {
          chosen = &sm;
          break;
        }
      }
    }
    if (impl->adapter->SelectModel(chosen->model.id).has_value()) {
      impl->session_config.model = chosen->model.id;
      if (!chosen->model.provider.empty()) {
        impl->provider = chosen->model.provider;
      }
      if (!resolved_thinking.has_value() &&
          chosen->thinking_level.has_value()) {
        resolved_thinking = chosen->thinking_level;
      }
    }
  } else if (!model_selected_by_cli && !impl->available_models.empty() &&
             initial_resources.settings.merged.default_model.has_value() &&
             !initial_resources.settings.merged.default_model->empty()) {
    const std::string& desired =
        *initial_resources.settings.merged.default_model;
    if (impl->adapter->SelectModel(desired).has_value()) {
      impl->session_config.model = desired;
      if (const auto info = impl->adapter->ResolveModel(desired);
          info.has_value() && !info->provider.empty()) {
        impl->provider = info->provider;
      }
    }
  }

  if (resolved_thinking.has_value()) {
    pike::ai::ThinkingLevel effective = *resolved_thinking;
    if (const auto info =
            impl->adapter->ResolveModel(impl->session_config.model);
        info.has_value()) {
      effective = info->ClampThinking(effective);
    }
    impl->session_config.thinking = effective;
  }

  impl->pipeline = std::make_unique<pike::tools::ToolPipeline>(
      impl->loop, pike::tools::ToolPipeline::Config{.workspace_root =
                                                        impl->workspace_root});

  // Apply settings.json codemode mode/budget and CLI tool-selection flags.
  ConfigureCodemodeModelBridge(*impl->adapter, *impl->pipeline);

  {
    auto split_csv = [](const std::vector<std::string>& inputs) {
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
          while (!token.empty() &&
                 (token.back() == ' ' || token.back() == '\t')) {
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
    };

    pike::tools::ToolSelectionOptions sel;
    sel.no_tools = options.tools.no_tools;
    sel.no_builtin_tools = options.tools.no_builtin_tools;
    if (!options.tools.tools.empty()) {
      sel.cli_tools = split_csv(options.tools.tools);
    }
    sel.exclude_tools = split_csv(options.tools.exclude_tools);
    sel.settings_default_tools =
        initial_resources.settings.merged.default_tools;
    sel.codemode_mode = initial_resources.settings.merged.codemode.mode;
    sel.codemode_inline_budget =
        initial_resources.settings.merged.codemode.inline_budget;
    impl->pipeline->ConfigureToolSelection(sel);
  }

  if (!impl->no_mcp) {
    const pike::tools::LoadMcpConfigOptions mcp_cfg_opts{
        .cwd = impl->workspace_root,
        .agent_dir = impl->agent_dir,
        .project_trusted = initial_resources.trust.trusted,
    };
    std::optional<pike::Result<pike::tools::McpHost>> mcp_result{};
    pike::tools::McpOperation mcp_op = pike::tools::McpHost::StartFromEnv(
        impl->loop, *impl->pipeline,
        [&mcp_result](pike::Result<pike::tools::McpHost> res) {
          mcp_result = std::move(res);
        },
        impl->http_client.get(), impl->on_oauth, &mcp_cfg_opts);
    if (!mcp_result.has_value()) {
      const pike::Status pumped = impl->loop.RunUntil(
          mcp_op.op, pike::EventLoop::Now() + std::chrono::minutes{10});
      if (!pumped.has_value()) {
        if (mcp_op.cancel) {
          mcp_op.cancel();
        }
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
    impl->mcp_host = std::move(**mcp_result);
  }

  impl->session_config.has_mcp_tools = impl->mcp_host.HasTools();
  impl->session_config.resources = options.resources;
  impl->session_config.initial_resources = std::move(initial_resources);
  impl->session_config.provider = impl->provider;

  // Wire reactor-native MCP reload & management hooks. `raw_impl` outlives
  // `coordinator` by Impl member declaration order.
  Impl* raw_impl = impl.get();
  impl->session_config.mcp_snapshot_provider = [raw_impl]() {
    return ProjectMcpServers(raw_impl->mcp_host);
  };
  impl->session_config.mcp_servers_section_provider = [raw_impl]() {
    return raw_impl->mcp_host.RenderMcpServersSection();
  };
  impl->session_config.mcp_reload_hook =
      [raw_impl](bool project_trusted,
                 std::function<void(pike::Result<std::size_t>)> done) {
        raw_impl->mcp_host.Stop();
        if (raw_impl->no_mcp) {
          done(std::size_t{0});
          return;
        }
        const pike::tools::LoadMcpConfigOptions reload_opts{
            .cwd = raw_impl->workspace_root,
            .agent_dir = raw_impl->agent_dir,
            .project_trusted = project_trusted,
        };
        if (raw_impl->active_mcp_reload_op.cancel) {
          auto cancel = std::move(raw_impl->active_mcp_reload_op.cancel);
          raw_impl->active_mcp_reload_op = {};
          cancel();
        }
        raw_impl->active_mcp_reload_op = pike::tools::McpHost::StartFromEnv(
            raw_impl->loop, *raw_impl->pipeline,
            [raw_impl, done = std::move(done)](
                pike::Result<pike::tools::McpHost> res) mutable {
              raw_impl->active_mcp_reload_op = {};
              if (!res.has_value()) {
                done(std::unexpected(std::move(res.error())));
                return;
              }
              raw_impl->mcp_host = std::move(*res);
              done(raw_impl->mcp_host.ToolCount());
            },
            raw_impl->http_client.get(), raw_impl->on_oauth, &reload_opts);
      };
  impl->session_config.mcp_manage_hook =
      [raw_impl](const pike::session::ManageMcp& cmd,
                 std::function<void(pike::Result<std::string>)> done) {
        if (raw_impl->no_mcp) {
          done(pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "MCP is disabled (--no-mcp)"));
          return;
        }
        switch (cmd.action) {
          case pike::session::McpAction::kStatus:
            done(std::string{"MCP status refreshed"});
            return;
          case pike::session::McpAction::kDisable: {
            const pike::Status st =
                raw_impl->mcp_host.DisableServer(cmd.server);
            if (!st.has_value()) {
              done(std::unexpected(st.error()));
              return;
            }
            done("MCP server '" + cmd.server + "' disabled");
            return;
          }
          case pike::session::McpAction::kSetExposure: {
            auto parsed = pike::tools::ParseToolExposure(cmd.exposure);
            if (!parsed.has_value()) {
              done(std::unexpected(parsed.error()));
              return;
            }
            const pike::Status st =
                raw_impl->mcp_host.SetServerExposure(cmd.server, *parsed);
            if (!st.has_value()) {
              done(std::unexpected(st.error()));
              return;
            }
            done("MCP server '" + cmd.server + "' exposure set to " +
                 std::string{pike::tools::ToolExposureToString(*parsed)});
            return;
          }
          case pike::session::McpAction::kLogout: {
            const auto url = raw_impl->mcp_host.ServerHttpUrl(cmd.server);
            if (!url.has_value()) {
              done(
                  pike::Fail(pike::ErrorCode::kNotFound,
                             "MCP HTTP server '" + cmd.server + "' not found"));
              return;
            }
            auto removed = pike::tools::McpOAuthSession::RemoveCredential(
                *url, pike::config::McpCredentialsPath(raw_impl->agent_dir));
            if (!removed.has_value()) {
              done(std::unexpected(removed.error()));
              return;
            }
            done(*removed ? ("logged out of MCP server '" + cmd.server + "'")
                          : ("no stored OAuth credentials for '" + cmd.server +
                             "'"));
            return;
          }
          case pike::session::McpAction::kEnable:
          case pike::session::McpAction::kReconnect: {
            const bool enable = cmd.action == pike::session::McpAction::kEnable;
            if (raw_impl->active_mcp_reconnect_op.cancel) {
              auto cancel = std::move(raw_impl->active_mcp_reconnect_op.cancel);
              raw_impl->active_mcp_reconnect_op = {};
              cancel();
            }
            raw_impl->active_mcp_reconnect_op =
                raw_impl->mcp_host.StartReconnect(
                    raw_impl->loop, cmd.server,
                    [raw_impl, server = cmd.server, enable,
                     done = std::move(done)](pike::Status st) mutable {
                      raw_impl->active_mcp_reconnect_op = {};
                      if (!st.has_value()) {
                        done(std::unexpected(st.error()));
                        return;
                      }
                      if (server.empty()) {
                        done(
                            std::string{"reconnected all enabled MCP servers"});
                      } else if (enable) {
                        done("enabled MCP server '" + server + "'");
                      } else {
                        done("reconnected MCP server '" + server + "'");
                      }
                    },
                    enable);
            return;
          }
        }
      };

  if (options.session.cwd.empty()) {
    options.session.cwd = impl->workspace_root;
  }
  impl->session_dir = options.session.session_dir;

  PIKE_ASSIGN_OR_RETURN(impl->coordinator,
                        pike::session::SessionCoordinator::Open(
                            impl->loop, *impl->adapter, *impl->pipeline,
                            impl->session_config, options.session));
  impl->session_config.initial_resources.reset();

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
              {pike::ai::ThinkingLevel::kMinimal, pike::ai::ThinkingLevel::kLow,
               pike::ai::ThinkingLevel::kMedium, pike::ai::ThinkingLevel::kHigh,
               pike::ai::ThinkingLevel::kXHigh, pike::ai::ThinkingLevel::kMax},
          .context_window = 200000,
          .max_output_tokens = 16384,
          .thinking = {.max_level = pike::ai::ThinkingLevel::kMax},
      });
    }
    return models;
  }
  if (provider_env != nullptr && *provider_env != '\0' &&
      std::string_view{provider_env} != "magpie") {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "PIKE_PROVIDER must be magpie or mock");
  }
  pike::EventLoop loop;
  PIKE_ASSIGN_OR_RETURN(pike::ai::MagpieCatalog catalog,
                        pike::ai::MagpieGateway::DiscoverCatalog(loop));
  std::vector<pike::ai::ModelInfo> models;
  for (pike::ai::ModelInfo& m : catalog.models) {
    if (m.kind == pike::ai::ModelKind::kChat) {
      if (m.provider.empty()) {
        m.provider = "magpie";
      }
      models.push_back(std::move(m));
    }
  }
  return models;
}

pike::EventLoop& FrontendRuntime::Loop() noexcept { return impl_->loop; }

pike::session::SessionCoordinator& FrontendRuntime::Session() noexcept {
  return *impl_->coordinator;
}

pike::Result<void> FrontendRuntime::SwitchSession(
    pike::session::SessionOpenSpec spec) {
  if (spec.session_dir.empty()) {
    spec.session_dir = impl_->session_dir;
  }
  if (spec.cwd.empty()) {
    spec.cwd = impl_->workspace_root;
  }
  PIKE_ASSIGN_OR_RETURN(
      std::unique_ptr<pike::session::SessionCoordinator> opened,
      pike::session::SessionCoordinator::Open(impl_->loop, *impl_->adapter,
                                              *impl_->pipeline,
                                              impl_->session_config, spec));
  impl_->coordinator = std::move(opened);
  impl_->session_dir = spec.session_dir;
  return pike::Ok();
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
}

const std::vector<std::string>& FrontendRuntime::StartupDiagnostics()
    const noexcept {
  return impl_->startup_diagnostics;
}

bool FrontendRuntime::IsOffline() const noexcept { return impl_->offline; }

bool FrontendRuntime::IsVerbose() const noexcept { return impl_->verbose; }

std::string_view FrontendRuntime::WorkspaceRoot() const noexcept {
  return impl_->workspace_root;
}

std::string_view FrontendRuntime::SessionDir() const noexcept {
  return impl_->session_dir;
}

std::size_t FrontendRuntime::McpToolCount() const noexcept {
  return impl_->mcp_host.ToolCount();
}

std::uint32_t FrontendRuntime::RecoveryMaxRetries() const noexcept {
  return impl_->session_config.recovery.max_retries;
}

std::vector<std::string> FrontendRuntime::ActiveToolNames() const {
  return impl_->pipeline ? impl_->pipeline->ActiveToolNames()
                         : std::vector<std::string>{};
}

}  // namespace pike::frontend
