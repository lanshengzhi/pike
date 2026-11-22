#pragma once

#include "pike/support/HttpClient.hpp"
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
  std::vector<std::pair<std::string, std::string>> headers{};
  std::chrono::milliseconds initialize_timeout{10000};
  std::chrono::milliseconds request_timeout{60000};
  std::size_t max_response_bytes{4u << 20};
  std::optional<McpOAuthConfig> oauth{};
  // empty uses the McpOAuthSession default store path.
  std::string credential_store_path{};
};

// MCP Streamable-HTTP JSON-RPC 2.0 client (protocol 2025-06-18), driven by the
// single-threaded reactor through pike::HttpClient.
//
// Reactor-native non-blocking design (ADR-0012): Start() and StartCallTool()
// dispatch HTTP POST transfers on the EventLoop via
// pike::HttpClient::StartBuffered and return cancellable McpOperation handles
// without pumping RunUntil. SSE notifications preceding the response are
// ignored, as are server-initiated requests: this client advertises no
// server-facing capabilities, so a server has no reason to send one.
//
// Authorization handling is delegated to McpOAuthSession (proactive refresh,
// 401/403 refresh or RFC 8252 loopback flow, mode-0600 persistence, and
// kAuthRequired guidance). HTTP 404 on an established session re-runs
// initialize without the stale session id and retries once.
class McpHttpClient final : public McpToolSource {
 public:
  using StartCallback = std::move_only_function<void(McpResult<void>)>;

  // `transport` must outlive this client; the presenter is invoked on the
  // reactor thread with the authorization URL the user must open.
  McpHttpClient(
      pike::EventLoop& loop, pike::HttpClient& transport,
      McpOAuthSession::AuthorizationPresenter authorization_presenter = {});
  ~McpHttpClient() override;
  McpHttpClient(const McpHttpClient&) = delete;
  McpHttpClient& operator=(const McpHttpClient&) = delete;
  McpHttpClient(McpHttpClient&&) = delete;
  McpHttpClient& operator=(McpHttpClient&&) = delete;

  // Performs initialize -> notifications/initialized -> tools/list (cursor
  // pagination) asynchronously. On failure the client is left stopped and
  // unusable.
  [[nodiscard]] McpOperation Start(McpHttpServerConfig config,
                                   StartCallback on_complete);

  [[nodiscard]] bool Running() const noexcept override;
  [[nodiscard]] const std::string& ServerName() const noexcept override;
  [[nodiscard]] const McpServerInfo& Info() const noexcept;
  [[nodiscard]] bool HasResources() const noexcept override;
  [[nodiscard]] const std::string& Instructions() const noexcept override;
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools()
      const noexcept override;
  // Mcp-Session-Id returned by the server; empty when it issued none.
  [[nodiscard]] const std::string& SessionId() const noexcept;

  [[nodiscard]] McpOperation StartCallTool(
      std::string_view tool_name, std::string_view arguments_json,
      CallToolCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] McpOperation StartListResources(
      std::string_view cursor, ListResourcesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] McpOperation StartListResourceTemplates(
      std::string_view cursor, ListResourceTemplatesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] McpOperation StartReadResource(
      std::string_view uri, ReadResourceCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  // Best-effort non-blocking session termination: fires HTTP DELETE with the
  // session id and clears local state. Idempotent.
  void Stop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
