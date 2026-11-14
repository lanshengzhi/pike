#pragma once

#include "pike/ai/HttpTransport.hpp"
#include "pike/tools/McpCredentials.hpp"
#include "pike/tools/McpOAuth.hpp"
#include "pike/tools/McpToolSource.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools {

// One MCP server reached over the Streamable-HTTP transport. `name` scopes
// its discovered tools as mcp__<name>__<tool>; `url` is the single MCP
// endpoint. OAuth is optional; when configured, the client stores credentials
// by server URL and runs the RFC 8252 loopback flow on demand.
struct McpHttpServerConfig {
  std::string name{};  // [A-Za-z0-9_-]{1,64}
  std::string url{};   // http(s)://...
  std::chrono::milliseconds initialize_timeout{10000};
  std::chrono::milliseconds request_timeout{30000};
  std::size_t max_response_bytes{4u << 20};
  std::optional<McpOAuthConfig> oauth{};
  // Empty resolves DefaultMcpCredentialPath().
  std::string credential_store_path{};
};

// MCP Streamable-HTTP JSON-RPC 2.0 client (protocol 2025-06-18), driven by the
// single-threaded reactor through pike::ai::HttpTransport.
//
// Every JSON-RPC message is an HTTP POST with Accept: application/json,
// text/event-stream. The initialize response's Mcp-Session-Id is echoed on
// every later request together with MCP-Protocol-Version; a response may be a
// single application/json body or an SSE stream whose final data frame is the
// matching JSON-RPC response. Requests are synchronous on the reactor thread:
// one POST is pumped to completion with EventLoop::RunUntil, exactly like the
// stdio client, so both transports feed the same RegisterMcpTools pipeline.
// SSE notifications preceding the response are ignored, as are
// server-initiated requests: this client advertises no server-facing
// capabilities, so a server has no reason to send one.
//
// Authorization handling:
//   - A stored access token inside its refresh window is refreshed before the
//     request is sent.
//   - HTTP 401/403 triggers one refresh-token grant and retry; when no
//     refresh token exists yet, it runs the loopback authorization-code flow
//     through McpOAuthClient, persists the tokens, and retries.
//   - A failed refresh returns McpErrorKind::kAuthRequired carrying the
//     authorization endpoint as structured re-authentication guidance.
//   - HTTP 404 on an established session re-runs initialize without the stale
//     session id and retries once.
class McpHttpClient final : public McpToolSource {
 public:
  // `transport` must outlive this client; the presenter is invoked on the
  // reactor thread with the authorization URL the user must open.
  McpHttpClient(pike::EventLoop& loop, pike::ai::HttpTransport& transport,
                McpOAuthClient::AuthorizationPresenter
                    authorization_presenter = {});
  ~McpHttpClient() override;
  McpHttpClient(const McpHttpClient&) = delete;
  McpHttpClient& operator=(const McpHttpClient&) = delete;
  McpHttpClient(McpHttpClient&&) = delete;
  McpHttpClient& operator=(McpHttpClient&&) = delete;

  // Performs initialize -> notifications/initialized -> tools/list (cursor
  // pagination). On failure the client is left stopped and unusable.
  [[nodiscard]] McpResult<void> Start(McpHttpServerConfig config);

  [[nodiscard]] bool Running() const noexcept override;
  [[nodiscard]] const std::string& ServerName() const noexcept override;
  [[nodiscard]] const McpServerInfo& Info() const noexcept;
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools() const noexcept
      override;
  // Mcp-Session-Id returned by the server; empty when it issued none.
  [[nodiscard]] const std::string& SessionId() const noexcept;

  [[nodiscard]] McpResult<McpCallResult> CallTool(
      std::string_view tool_name, std::string_view arguments_json,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  // Best-effort session termination: sends HTTP DELETE with the session id
  // (a 405 from a server that forbids explicit deletion is ignored), then
  // clears local state. Idempotent.
  void Stop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
