#include "pike/frontend/FrontendRuntime.hpp"

#include "pike/ai/MagpieGateway.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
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

  pike::session::SessionCoordinator::Config session_config{};
  std::string session_dir{};
  std::string workspace_root{};
  std::string agent_dir{};
  std::string provider{};
  std::vector<std::string> model_ids{};
  OAuthPromptCallback on_oauth{};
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

  const char* provider_env = std::getenv("PIKE_PROVIDER");
  if (provider_env != nullptr && std::string_view{provider_env} == "mock") {
    PIKE_ASSIGN_OR_RETURN(pike::ai::MockScript script,
                          pike::ai::MockScriptFromEnv());
    impl->adapter = std::make_unique<pike::ai::MockAdapter>(std::move(script));
    impl->provider = "mock";
    impl->model_ids.push_back("mock");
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

  if (impl->provider != "mock" &&
      initial_resources.settings.merged.default_model.has_value() &&
      !initial_resources.settings.merged.default_model->empty()) {
    const std::string& desired =
        *initial_resources.settings.merged.default_model;
    if (impl->adapter->SelectModel(desired).has_value()) {
      impl->session_config.model = desired;
    }
  }

  impl->pipeline = std::make_unique<pike::tools::ToolPipeline>(
      impl->loop, pike::tools::ToolPipeline::Config{.workspace_root =
                                                        impl->workspace_root});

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

  impl->session_config.has_mcp_tools = impl->mcp_host.HasTools();
  impl->session_config.resources = options.resources;
  impl->session_config.initial_resources = std::move(initial_resources);
  impl->session_config.provider = impl->provider;

  // Wire reactor-native MCP reload hook for `/reload` and `/trust`. `raw_impl`
  // outlives `coordinator` by Impl member declaration order.
  Impl* raw_impl = impl.get();
  impl->session_config.mcp_reload_hook =
      [raw_impl](bool project_trusted,
                 std::function<void(pike::Result<std::size_t>)> done) {
        raw_impl->mcp_host.Stop();
        const pike::tools::LoadMcpConfigOptions reload_opts{
            .cwd = raw_impl->workspace_root,
            .agent_dir = raw_impl->agent_dir,
            .project_trusted = project_trusted,
        };
        (void)pike::tools::McpHost::StartFromEnv(
            raw_impl->loop, *raw_impl->pipeline,
            [raw_impl, done = std::move(done)](
                pike::Result<pike::tools::McpHost> res) mutable {
              if (!res.has_value()) {
                done(std::unexpected(std::move(res.error())));
                return;
              }
              raw_impl->mcp_host = std::move(*res);
              done(raw_impl->mcp_host.ToolCount());
            },
            raw_impl->http_client.get(), raw_impl->on_oauth, &reload_opts);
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
      model == "mock" ? std::string{} : std::string{model};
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

}  // namespace pike::frontend
