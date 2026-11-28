#pragma once

#include "McpPeer.hpp"
#include "McpProtocol.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/McpConfig.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace pike::tools {

// Deep OAuth 2.0 session for one MCP Streamable-HTTP server.
//
// Owns the entire authorization lifecycle: resolving and atomically persisting
// mode-0600 credentials keyed by server URL, proactive refresh inside the
// expiry skew window, RFC 8252 loopback redirect + RFC 7636 PKCE S256
// authorization-code exchange on HTTP 401/403, refresh-token preservation, and
// structured McpErrorKind::kAuthRequired guidance.
//
// Token-endpoint exchanges use pike::HttpClient::CreateUntraced() so
// authorization codes and refresh tokens never land in a PIKE_TRACE fixture.
class McpOAuthSession {
 public:
  // Receives the authorization URL the user must open. The default presenter
  // does nothing (library callers surface it themselves).
  using AuthorizationPresenter = std::function<void(std::string_view)>;

  // Opens the durable 0600 credential store asynchronously on the EventLoop
  // (using $PIKE_MCP_CREDENTIALS or `<agent-dir>/mcp-credentials.json` when
  // `credential_store_path` is empty), loads any stored credential for
  // `server_url`, and refreshes it proactively if inside the refresh skew
  // window. An expired credential without a refresh token is discarded so the
  // server's 401 drives a fresh authorization-code flow.
  using OpenCallback = std::move_only_function<void(
      McpResult<std::unique_ptr<McpOAuthSession>>)>;
  using BearerCallback = std::move_only_function<void(McpResult<std::string>)>;
  using RecoverCallback = std::move_only_function<void(McpResult<void>)>;

  [[nodiscard]] static pike::AsyncOp StartOpen(
      pike::EventLoop& loop, std::string server_name, std::string server_url,
      McpOAuthConfig config, OpenCallback on_complete,
      std::string credential_store_path = {},
      AuthorizationPresenter presenter = {});

  ~McpOAuthSession();
  McpOAuthSession(const McpOAuthSession&) = delete;
  McpOAuthSession& operator=(const McpOAuthSession&) = delete;
  McpOAuthSession(McpOAuthSession&&) = delete;
  McpOAuthSession& operator=(McpOAuthSession&&) = delete;

  // Refreshes the active credential if it is inside the refresh skew window,
  // then delivers the formatted `Authorization` header value (`Bearer ...`), or
  // an empty string when no token is held yet.
  [[nodiscard]] pike::AsyncOp StartPrepareBearerHeader(
      BearerCallback on_complete);

  // Returns the currently held `Authorization` header value without performing
  // network I/O (used for best-effort session DELETE on shutdown).
  [[nodiscard]] std::string CurrentBearerHeader() const;

  // Recovers from HTTP 401/403 asynchronously: uses the stored refresh token
  // when present, or runs one RFC 8252 loopback + PKCE S256 authorization-code
  // flow otherwise, persists the updated credential, and invokes `on_complete`
  // so the caller may retry once.
  [[nodiscard]] pike::AsyncOp StartRecoverFromUnauthorized(
      RecoverCallback on_complete);

  // Builds a structured kAuthRequired error carrying the configured
  // authorization endpoint as re-authentication guidance.
  [[nodiscard]] McpProtocolError AuthRequiredError(std::string message) const;

  [[nodiscard]] const McpOAuthConfig& config() const noexcept;

  // Removes any stored credential for `server_url` from the credential store.
  // Returns true if a credential was removed, false if none was stored.
  [[nodiscard]] static Result<bool> RemoveCredential(
      std::string_view server_url, std::string credential_store_path = {});

  // Returns true if a credential for `server_url` exists in the store.
  [[nodiscard]] static Result<bool> HasCredential(
      std::string_view server_url, std::string credential_store_path = {});

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  McpOAuthSession(PassKey, std::unique_ptr<Impl> impl);

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
