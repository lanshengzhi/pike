#pragma once

#include "McpOAuth.hpp"
#include "McpToolSource.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"

#include <chrono>
#include <memory>
#include <string>

namespace pike::tools {

// MCP Streamable-HTTP JSON-RPC 2.0 client (protocol 2025-06-18), driven by the
// single-threaded reactor through pike::HttpClient.
//
// Reactor-native non-blocking design (ADR-0001): Start() and StartCallTool()
// dispatch HTTP POST transfers on the EventLoop via
// pike::HttpClient::StartBuffered and return cancellable pike::AsyncOp handles
// without pumping RunUntil. SSE notifications preceding the response are
// ignored, as are server-initiated requests: this client advertises no
// server-facing capabilities, so a server has no reason to send one.
//
// Authorization handling is delegated to McpOAuthSession (proactive refresh,
// 401/403 refresh or RFC 8252 loopback flow, mode-0600 persistence, and
// kAuthRequired guidance). HTTP 404 on an established session re-runs
// initialize without the stale session id and retries once.
class McpHttpClient final : public McpPeerClientBase {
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
  [[nodiscard]] pike::AsyncOp Start(McpHttpServerConfig config,
                                    StartCallback on_complete);

  // Mcp-Session-Id returned by the server; empty when it issued none.
  [[nodiscard]] const std::string& SessionId() const noexcept;

  // Best-effort non-blocking session termination: fires HTTP DELETE with the
  // session id and clears local state. Idempotent.
  void Stop();

 protected:
  [[nodiscard]] pike::EventLoop& PeerLoop() const noexcept override;
  [[nodiscard]] McpPeer& Peer() noexcept override;
  [[nodiscard]] const McpPeer& Peer() const noexcept override;
  [[nodiscard]] std::chrono::milliseconds DefaultRequestTimeout()
      const noexcept override;
  [[nodiscard]] McpExchange MakePeerExchange() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
