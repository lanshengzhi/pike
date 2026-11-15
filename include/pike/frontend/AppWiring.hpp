#pragma once

// Composition-root wiring shared by the CLI frontends (print mode and the
// interactive TUI): env-based provider adapter selection, workspace root
// resolution, MCP server startup + tool registration, and the shared system
// prompt. Session lifecycle wiring (journal open, history create/load/fork)
// deliberately does NOT live here; frontends open sessions through
// pike_session (SessionCoordinator::Open) and otherwise interact with the
// session only via SessionCommand + the Read Model stream (ADR-0004).
//
// Header-only so both frontend targets share one source without introducing
// a link dependency between them.

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/Catalog.hpp"
#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHttpClient.hpp"
#include "pike/tools/McpStdioClient.hpp"
#include "pike/tools/McpToolSource.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <limits.h>
#include <unistd.h>

namespace pike::frontend {

[[nodiscard]] inline pike::Result<pike::ai::ThinkingCapability>
ThinkingCapabilityFromEnv(pike::ai::ModelApi api) {
  pike::ai::ThinkingCapability capability;
  const char* level_name = std::getenv("PIKE_THINKING_MAX");
  if (level_name == nullptr || level_name[0] == '\0') {
    level_name = std::getenv("PIKE_REASONING_MAX");
  }
  if (level_name != nullptr && level_name[0] != '\0') {
    const auto level = pike::ai::ParseThinkingLevel(level_name);
    if (!level.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        std::string{"Unknown PIKE_THINKING_MAX value: '"} +
                            level_name + "'");
    }
    capability.max_level = *level;
    if (*level != pike::ai::ThinkingLevel::kOff) {
      capability.wire_format =
          api == pike::ai::ModelApi::kAnthropic
              ? pike::ai::ThinkingWireFormat::kAnthropicBudget
              : pike::ai::ThinkingWireFormat::kOpenAiEffort;
    }
  }
  if (const char* downgrade = std::getenv("PIKE_THINKING_DOWNGRADE");
      downgrade != nullptr && downgrade[0] != '\0') {
    const std::string_view value{downgrade};
    if (value == "0" || value == "false" || value == "off") {
      capability.allow_downgrade = false;
    } else if (value == "1" || value == "true" || value == "on") {
      capability.allow_downgrade = true;
    } else {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        std::string{"Unknown PIKE_THINKING_DOWNGRADE value: '"} +
                            downgrade + "'");
    }
  }
  return capability;
}

[[nodiscard]] inline pike::Result<std::int64_t> EnvByteLimit(
    const char* name) {
  const char* value = std::getenv(name);
  if (value == nullptr || value[0] == '\0') {
    return std::int64_t{0};
  }
  errno = 0;
  char* end = nullptr;
  const long long parsed = std::strtoll(value, &end, 10);
  if (errno != 0 || end == value || *end != '\0' || parsed < 0) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      std::string{"Invalid "} + name +
                          " (expected a non-negative integer)");
  }
  return static_cast<std::int64_t>(parsed);
}

[[nodiscard]] inline pike::Result<std::unique_ptr<pike::ai::ModelRuntime>>
BuildRuntimeAdapter(pike::EventLoop& loop,
                    std::unique_ptr<pike::ai::HttpTransport>& transport,
                    pike::ai::ModelRuntimeConfig config) {
  auto created_transport = pike::ai::HttpTransport::Create(loop);
  if (!created_transport.has_value()) {
    return std::unexpected(created_transport.error());
  }
  transport =
      std::make_unique<pike::ai::HttpTransport>(std::move(*created_transport));
  auto runtime = pike::ai::ModelRuntime::Create(loop, *transport,
                                                std::move(config));
  if (!runtime.has_value()) {
    return std::unexpected(runtime.error());
  }
  return std::make_unique<pike::ai::ModelRuntime>(std::move(*runtime));
}

// Selected and constructed provider adapter plus the model metadata the
// frontends display. `transport` is the shared live transport (Model Runtime
// adapters and MCP-HTTP clients); it must outlive the adapter/clients.
struct ProviderBundle {
  // Heap-owned so moving the bundle cannot invalidate the Model Runtime's
  // transport reference.
  std::unique_ptr<pike::ai::HttpTransport> transport{};
  std::unique_ptr<pike::ai::ProviderAdapter> adapter{};
  std::string model{};
  std::string provider{};
  std::vector<std::string> model_ids{};
};

// Selects the adapter from PIKE_PROVIDER (mock, openai, anthropic) and any
// provider-specific env configuration.
[[nodiscard]] inline pike::Result<ProviderBundle> BuildProvider(
    pike::EventLoop& loop) {
  ProviderBundle bundle;
  const char* provider_env = std::getenv("PIKE_PROVIDER");
  const std::string_view provider =
      provider_env != nullptr ? std::string_view{provider_env}
                              : std::string_view{};
  bundle.provider = std::string{provider};

  if (provider == "mock") {
    auto script = pike::ai::MockScriptFromEnv();
    if (!script.has_value()) {
      return std::unexpected(script.error());
    }
    bundle.adapter = std::make_unique<pike::ai::MockAdapter>(std::move(*script));
    bundle.model_ids.push_back("mock");
    return bundle;
  }

  if (provider == "openai") {
    auto catalog = pike::ai::LoadCatalog();
    if (!catalog.has_value()) {
      return std::unexpected(catalog.error());
    }
    const pike::ai::ModelEndpoint* endpoint =
        pike::ai::ResolveEndpoint(*catalog, {});
    if (endpoint == nullptr) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "PIKE_PROVIDER=openai but no model endpoint is configured (set "
          "PIKE_BASE_URL or add entries to $XDG_CONFIG_HOME/pike/models.json)");
    }
    auto adapter = BuildRuntimeAdapter(
        loop, bundle.transport,
        pike::ai::RuntimeConfigFromCatalog(*catalog));
    if (!adapter.has_value()) {
      return std::unexpected(adapter.error());
    }
    bundle.model = std::string{(*adapter)->ActiveModel()};
    for (const pike::ai::ModelInfo& model : (*adapter)->Models()) {
      bundle.model_ids.push_back(model.id);
    }
    bundle.adapter = std::move(*adapter);
    return bundle;
  }

  if (provider == "anthropic") {
    const char* key = std::getenv("PIKE_API_KEY");
    if (key == nullptr || *key == '\0') {
      key = std::getenv("ANTHROPIC_API_KEY");
    }
    if (key == nullptr || *key == '\0') {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "PIKE_PROVIDER=anthropic requires PIKE_API_KEY or "
                        "ANTHROPIC_API_KEY");
    }
    const char* model_env = std::getenv("PIKE_MODEL");
    if (model_env == nullptr || *model_env == '\0') {
      model_env = std::getenv("ANTHROPIC_MODEL");
    }
    if (model_env == nullptr || *model_env == '\0') {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "PIKE_PROVIDER=anthropic requires PIKE_MODEL or "
                        "ANTHROPIC_MODEL");
    }
    bundle.model = model_env;
    bundle.model_ids.push_back(bundle.model);

    std::string base_url{"https://api.anthropic.com"};
    if (const char* base = std::getenv("PIKE_BASE_URL");
        base != nullptr && *base != '\0') {
      base_url = base;
    } else if (const char* base = std::getenv("ANTHROPIC_BASE_URL");
               base != nullptr && *base != '\0') {
      base_url = base;
    }
    auto thinking = ThinkingCapabilityFromEnv(pike::ai::ModelApi::kAnthropic);
    if (!thinking.has_value()) {
      return std::unexpected(thinking.error());
    }
    auto context_window = EnvByteLimit("PIKE_CONTEXT_WINDOW");
    if (!context_window.has_value()) {
      return std::unexpected(context_window.error());
    }
    auto max_output = EnvByteLimit("PIKE_MAX_OUTPUT");
    if (!max_output.has_value()) {
      return std::unexpected(max_output.error());
    }
    std::string auth_ref = "PIKE_API_KEY";
    const char* pike_key = std::getenv("PIKE_API_KEY");
    if ((pike_key == nullptr || pike_key[0] == '\0') &&
        std::getenv("ANTHROPIC_API_KEY") != nullptr) {
      auth_ref = "ANTHROPIC_API_KEY";
    }
    pike::ai::ModelRuntimeConfig runtime_config;
    runtime_config.default_model = bundle.model;
    runtime_config.routes.push_back(pike::ai::ModelRouteConfig{
        .model =
            pike::ai::ModelInfo{
                .id = bundle.model,
                .api = pike::ai::ModelApi::kAnthropic,
                .endpoint = std::move(base_url),
                .auth_ref = std::move(auth_ref),
                .context_window = *context_window,
                .max_output = *max_output,
                .thinking = *thinking,
            },
        .api_key = key,
    });
    auto adapter =
        BuildRuntimeAdapter(loop, bundle.transport, std::move(runtime_config));
    if (!adapter.has_value()) {
      return std::unexpected(adapter.error());
    }
    bundle.adapter = std::move(*adapter);
    return bundle;
  }

  if (provider.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "PIKE_PROVIDER is required to select an adapter (this "
                      "build supports: mock, openai, anthropic)");
  }
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "unsupported PIKE_PROVIDER '" + std::string{provider} +
                        "' (this build supports: mock, openai, anthropic)");
}

// Built-in tools execute inside the workspace: PIKE_WORKSPACE when set,
// otherwise the current working directory.
[[nodiscard]] inline pike::Result<std::string> ResolveWorkspaceRoot() {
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

// Live MCP server clients. Both vectors must outlive the Tool Pipeline that
// serves their tools.
struct McpClients {
  std::vector<std::unique_ptr<pike::tools::McpStdioClient>> stdio{};
  std::vector<std::unique_ptr<pike::tools::McpHttpClient>> http{};
};

[[nodiscard]] inline bool HasMcpTools(const McpClients& clients) {
  return !clients.stdio.empty() || !clients.http.empty();
}

// Starts every configured MCP server. Streamable-HTTP servers share
// `transport`, creating it on demand; `on_oauth` receives the authorization
// URL when a server requires OAuth (frontends render it and keep running).
template <typename OAuthPrompt>
[[nodiscard]] inline pike::Result<McpClients> StartMcpServers(
    pike::EventLoop& loop, std::unique_ptr<pike::ai::HttpTransport>& transport,
    const pike::tools::McpConfig& config, OAuthPrompt on_oauth) {
  McpClients clients;
  for (const pike::tools::McpServerDefinition& server : config.servers) {
    if (server.transport == pike::tools::McpTransport::kStdio) {
      auto client = std::make_unique<pike::tools::McpStdioClient>(loop);
      auto started = client->Start(server.stdio);
      if (!started.has_value()) {
        return std::unexpected(started.error().ToError());
      }
      clients.stdio.push_back(std::move(client));
      continue;
    }

    // Streamable-HTTP servers share the provider transport so PIKE_TRACE
    // numbers all live transfers deterministically.
    if (!transport) {
      auto created = pike::ai::HttpTransport::Create(loop);
      if (!created.has_value()) {
        return std::unexpected(created.error());
      }
      transport = std::make_unique<pike::ai::HttpTransport>(
          std::move(*created));
    }
    const std::string server_name = server.http.name;
    auto client = std::make_unique<pike::tools::McpHttpClient>(
        loop, *transport,
        [server_name, on_oauth](std::string_view url) {
          on_oauth(server_name, url);
        });
    auto started = client->Start(server.http);
    if (!started.has_value()) {
      return std::unexpected(started.error().ToError());
    }
    clients.http.push_back(std::move(client));
  }
  return clients;
}

// Registers every MCP client's tools with the pipeline under their
// mcp__<server>__<tool> names.
[[nodiscard]] inline pike::Status RegisterMcpClients(
    pike::tools::ToolPipeline& pipeline, const McpClients& clients) {
  for (const std::unique_ptr<pike::tools::McpStdioClient>& client :
       clients.stdio) {
    const pike::Status registered =
        pike::tools::RegisterMcpTools(pipeline, *client);
    if (!registered.has_value()) {
      return registered;
    }
  }
  for (const std::unique_ptr<pike::tools::McpHttpClient>& client :
       clients.http) {
    const pike::Status registered =
        pike::tools::RegisterMcpTools(pipeline, *client);
    if (!registered.has_value()) {
      return registered;
    }
  }
  return pike::Ok();
}

// The system prompt shared by print mode and the TUI.
[[nodiscard]] inline std::string BuildSystemPrompt(bool has_mcp_tools) {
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
        " MCP server tools are available under the mcp__<server>__<tool> names.";
  }
  return system_prompt;
}

}  // namespace pike::frontend
