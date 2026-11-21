#include "pike/frontend/FrontendRuntime.hpp"

#include "pike/ai/MagpieGateway.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/HttpClient.hpp"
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

std::string BuildSystemPrompt(bool has_mcp_tools) {
  std::string system_prompt =
      "You are pike, a deterministic coding-agent runtime. You can use the "
      "built-in workspace tools read, write, edit, bash, and codemode "
      "(JavaScript that calls those tools asynchronously as tools.read, "
      "tools.write, tools.edit, and tools.bash, or generically as "
      "tools.call(name, args)). Use read to examine files instead of cat or "
      "sed, write only for new files or complete rewrites, and edit for "
      "targeted changes. edit takes { path, edits: [{ oldText, newText }] }: "
      "every oldText must exactly and uniquely match the original file and "
      "must not overlap another edit in the same call, so batch disjoint "
      "changes to one file into a single call.";
  if (has_mcp_tools) {
    system_prompt +=
        " MCP server tools are available under the mcp__<server>__<tool> "
        "names.";
  }
  return system_prompt;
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
  std::string provider{};
  std::vector<std::string> model_ids{};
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

  PIKE_ASSIGN_OR_RETURN(impl->workspace_root, ResolveWorkspaceRoot());

  PIKE_ASSIGN_OR_RETURN(const std::optional<std::uint32_t> max_retries,
                        ParseRecoveryMaxRetriesFromEnv());
  if (max_retries.has_value()) {
    impl->session_config.recovery.max_retries = *max_retries;
  }

  impl->pipeline = std::make_unique<pike::tools::ToolPipeline>(
      impl->loop, pike::tools::ToolPipeline::Config{.workspace_root =
                                                        impl->workspace_root});

  std::optional<pike::Result<pike::tools::McpHost>> mcp_result{};
  pike::tools::McpOperation mcp_op = pike::tools::McpHost::StartFromEnv(
      impl->loop, *impl->pipeline,
      [&mcp_result](pike::Result<pike::tools::McpHost> res) {
        mcp_result = std::move(res);
      },
      impl->http_client.get(), std::move(on_oauth));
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

  impl->session_config.system_prompt =
      BuildSystemPrompt(impl->mcp_host.HasTools());
  impl->session_config.provider = impl->provider;
  if (options.session.cwd.empty()) {
    options.session.cwd = impl->workspace_root;
  }
  impl->session_dir = options.session.session_dir;

  PIKE_ASSIGN_OR_RETURN(impl->coordinator,
                        pike::session::SessionCoordinator::Open(
                            impl->loop, *impl->adapter, *impl->pipeline,
                            impl->session_config, options.session));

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
