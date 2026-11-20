#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace pike::tools {

// OAuth 2.0 authorization parameters for one MCP server's resource
// authorization flow (RFC 8252 loopback redirect + RFC 7636 PKCE S256).
// Discovery and dynamic client registration are intentionally out of scope:
// deployments supply the authorization server endpoints and a static client
// id in mcp.json.
struct McpOAuthConfig {
  std::string client_id{};
  std::string authorization_endpoint{};
  std::string token_endpoint{};
  std::string scope{};
  // RFC 8707 resource indicator; empty borrows the MCP server URL.
  std::string resource{};
  // How long the loopback listener waits for the browser redirect.
  std::chrono::milliseconds authorize_timeout{300000};
  std::chrono::milliseconds token_timeout{30000};
};

// One successful authorization-code or refresh-token exchange.
struct McpOAuthTokens {
  std::string access_token{};
  std::string refresh_token{};
  std::string token_type{"Bearer"};
  std::string scope{};
  // Wall-clock seconds since the Unix epoch; 0 when no expiry was advertised.
  std::int64_t expires_at_unix_ms{0};
};

struct OAuthCallback {
  std::string code{};
  std::string state{};
};

// Lightweight POSIX loopback redirect listener (RFC 8252 section 7.3).
//
// Bind() creates a non-blocking TCP socket bound to 127.0.0.1 on an ephemeral
// port and registers it on the EventLoop reactor. WaitUntil() pumps the
// reactor until the browser hits /callback (verifying the OAuth state), then
// writes the completion page and closes the listening socket immediately --
// any further connection attempt is refused. Requests for other paths (for
// example a favicon probe) receive 404 and the listener keeps waiting. A
// redirect carrying `error` or a mismatched `state` is a structured
// authorization failure.
//
// One instance serves exactly one authorization attempt; construct a new one
// per attempt. No threads: all sockets are driven by the reactor.
class OAuthLoopbackListener {
 public:
  [[nodiscard]] static Result<OAuthLoopbackListener> Bind(
      pike::EventLoop& loop);
  ~OAuthLoopbackListener();
  OAuthLoopbackListener(const OAuthLoopbackListener&) = delete;
  OAuthLoopbackListener& operator=(const OAuthLoopbackListener&) = delete;
  OAuthLoopbackListener(OAuthLoopbackListener&& other) noexcept;
  OAuthLoopbackListener& operator=(OAuthLoopbackListener&& other) noexcept;

  [[nodiscard]] std::uint16_t port() const noexcept;
  // http://127.0.0.1:<port>/callback
  [[nodiscard]] std::string RedirectUri() const;
  [[nodiscard]] bool listening() const noexcept;

  // Pumps until the redirect arrives or `deadline` expires. `expected_state`
  // must equal the redirect's state parameter.
  [[nodiscard]] Result<OAuthCallback> WaitUntil(
      pike::EventLoop::Deadline deadline, std::string_view expected_state);

  // Closes every socket and resolves a pending WaitUntil() with kCancelled.
  void Close() noexcept;

 private:
  OAuthLoopbackListener() = default;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Authorization-code + refresh-token client for one MCP server. Authorize()
// runs the complete loopback flow: bind, PKCE verifier/state, hand the
// authorization URL to the presenter, capture the redirect, and exchange the
// code at the token endpoint. Refresh() performs a refresh_token grant.
//
// Token endpoint requests use pike::CurlDriver directly (not the traced MCP
// HttpTransport) so refresh tokens and authorization codes never land in a
// PIKE_TRACE fixture; the trace seam stays reserved for protocol streams.
class McpOAuthClient {
 public:
  // Receives the authorization URL the user must open. The default presenter
  // does nothing (library callers surface it themselves).
  using AuthorizationPresenter = std::function<void(std::string_view)>;

  McpOAuthClient(pike::EventLoop& loop, McpOAuthConfig config,
                 AuthorizationPresenter presenter = {});
  ~McpOAuthClient();
  McpOAuthClient(const McpOAuthClient&) = delete;
  McpOAuthClient& operator=(const McpOAuthClient&) = delete;
  McpOAuthClient(McpOAuthClient&&) = delete;
  McpOAuthClient& operator=(McpOAuthClient&&) = delete;

  [[nodiscard]] Result<McpOAuthTokens> Authorize(std::string_view resource_url);
  [[nodiscard]] Result<McpOAuthTokens> Refresh(std::string_view refresh_token,
                                               std::string_view resource_url);

  [[nodiscard]] const McpOAuthConfig& config() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
