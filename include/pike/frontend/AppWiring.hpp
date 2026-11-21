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

#include "pike/ai/MagpieGateway.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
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

// Selected and constructed provider adapter plus the model metadata the
// frontends display. `transport` is the shared live HttpClient (MagpieGateway
// and MCP-HTTP clients); it must outlive the adapter/clients.
struct ProviderBundle {
  // Heap-owned so moving the bundle cannot invalidate the gateway's transport
  // reference.
  std::unique_ptr<pike::HttpClient> transport{};
  std::unique_ptr<pike::ai::ProviderAdapter> adapter{};
  std::string model{};
  std::string provider{};
  std::vector<std::string> model_ids{};
};

// Production inference uses the magpie gateway; mock remains available for
// tests.
[[nodiscard]] inline pike::Result<ProviderBundle> BuildProvider(
    pike::EventLoop& loop) {
  ProviderBundle bundle;
  const char* provider = std::getenv("PIKE_PROVIDER");
  if (provider != nullptr && std::string_view{provider} == "mock") {
    auto script = pike::ai::MockScriptFromEnv();
    if (!script) return std::unexpected(script.error());
    bundle.adapter =
        std::make_unique<pike::ai::MockAdapter>(std::move(*script));
    bundle.provider = "mock";
    bundle.model_ids.push_back("mock");
    return bundle;
  }
  if (provider != nullptr && *provider != '\0' &&
      std::string_view{provider} != "magpie")
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "PIKE_PROVIDER must be magpie or mock");
  auto created_transport = pike::HttpClient::Create(loop);
  if (!created_transport) return std::unexpected(created_transport.error());
  bundle.transport =
      std::make_unique<pike::HttpClient>(std::move(*created_transport));
  auto gateway = pike::ai::MagpieGateway::Connect(loop, *bundle.transport);
  if (!gateway) return std::unexpected(gateway.error());
  bundle.provider = "magpie";
  bundle.model = std::string{gateway->ActiveModel()};
  for (const auto& model : gateway->Models())
    bundle.model_ids.push_back(model.id);
  bundle.adapter =
      std::make_unique<pike::ai::MagpieGateway>(std::move(*gateway));
  return bundle;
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
    pike::EventLoop& loop, std::unique_ptr<pike::HttpClient>& transport,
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
      auto created = pike::HttpClient::Create(loop);
      if (!created.has_value()) {
        return std::unexpected(created.error());
      }
      transport = std::make_unique<pike::HttpClient>(std::move(*created));
    }
    const std::string server_name = server.http.name;
    auto client = std::make_unique<pike::tools::McpHttpClient>(
        loop, *transport, [server_name, on_oauth](std::string_view url) {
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
        " MCP server tools are available under the mcp__<server>__<tool> "
        "names.";
  }
  return system_prompt;
}

}  // namespace pike::frontend
