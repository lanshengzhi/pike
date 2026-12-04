#pragma once

#include "McpPeer.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/tools/McpConfig.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pike::tools {

// Persisted OAuth 2.0 credential record for one MCP Streamable-HTTP server.
struct McpOAuthCredential {
  std::string server_url{};
  std::string access_token{};
  std::string refresh_token{};
  std::string token_type{"Bearer"};
  std::string scope{};
  std::int64_t expires_at_unix_ms{0};
  std::string client_id{};
};

// Deep OAuth 2.0 session for one MCP Streamable-HTTP server (mode-0600 store,
// proactive refresh, RFC 8252 loopback redirect + RFC 7636 PKCE S256).
class McpOAuthSession {
 public:
  using AuthorizationPresenter = std::function<void(std::string_view)>;
  using OpenCallback = std::move_only_function<void(
      McpResult<std::unique_ptr<McpOAuthSession>>)>;
  using BearerCallback = std::move_only_function<void(McpResult<std::string>)>;
  using RecoverCallback = std::move_only_function<void(McpResult<void>)>;

  struct PassKey {
    explicit PassKey() = default;
  };

  McpOAuthSession(PassKey, pike::EventLoop& loop, std::string server_name,
                  std::string server_url, McpOAuthConfig config,
                  std::string store_path, AuthorizationPresenter presenter);
  ~McpOAuthSession();
  McpOAuthSession(const McpOAuthSession&) = delete;
  McpOAuthSession& operator=(const McpOAuthSession&) = delete;
  McpOAuthSession(McpOAuthSession&&) = delete;
  McpOAuthSession& operator=(McpOAuthSession&&) = delete;

  [[nodiscard]] static pike::AsyncOp StartOpen(
      pike::EventLoop& loop, std::string server_name, std::string server_url,
      McpOAuthConfig config, OpenCallback on_complete,
      std::string credential_store_path = {},
      AuthorizationPresenter presenter = {});

  [[nodiscard]] pike::AsyncOp StartPrepareBearerHeader(
      BearerCallback on_complete);
  [[nodiscard]] std::string CurrentBearerHeader() const;
  [[nodiscard]] pike::AsyncOp StartRecoverFromUnauthorized(
      RecoverCallback on_complete);
  [[nodiscard]] McpProtocolError AuthRequiredError(std::string message) const;

  [[nodiscard]] static Result<bool> RemoveCredential(
      std::string_view server_url, std::string credential_store_path = {});

 private:
  struct FormResponse {
    long status{0};
    std::string body{};
  };

  [[nodiscard]] McpProtocolError MakeError(McpErrorKind kind,
                                           std::string msg) const;
  [[nodiscard]] McpProtocolError AuthRequired(std::string msg,
                                              long status = 0) const;
  [[nodiscard]] McpProtocolError MapTokenError(const pike::Error& error) const;
  [[nodiscard]] Status Validate(bool needs_auth_endpoint) const;
  [[nodiscard]] std::string ResourceIndicator() const;
  [[nodiscard]] std::string BuildAuthorizationUrl(
      std::string_view redirect_uri, std::string_view challenge,
      std::string_view state, std::string_view resource) const;
  [[nodiscard]] pike::AsyncOp StartPostForm(
      std::string body,
      std::move_only_function<void(Result<FormResponse>)> on_complete);
  [[nodiscard]] Result<McpOAuthCredential> ParseTokenResponse(
      const FormResponse& resp, std::string prev_refresh) const;
  [[nodiscard]] McpResult<void> PersistCredential(McpOAuthCredential updated);
  [[nodiscard]] McpResult<void> FinishTokenExchange(
      Result<FormResponse> resp, std::string prev_refresh,
      std::string_view auth_fail_prefix, bool mark_authorized);

  static pike::Task<McpResult<void>> RunRefresh(
      pike::WeakHandle<McpOAuthSession> owner, std::string server);
  static pike::Task<McpResult<void>> RunAuthorizeInteractive(
      pike::WeakHandle<McpOAuthSession> owner, std::string server);
  static pike::Task<McpResult<std::string>> RunPrepareBearer(
      pike::WeakHandle<McpOAuthSession> owner, std::string server);

  pike::EventLoop& loop_;
  std::string server_name_{};
  std::string server_url_{};
  McpOAuthConfig config_{};
  std::string store_path_{};
  AuthorizationPresenter presenter_{};
  pike::HttpClient http_;
  std::optional<McpOAuthCredential> credential_{};
  bool authorized_once_{false};
  pike::LifetimeOwner<McpOAuthSession> lifetime_{this};
};

// MCP stdio JSON-RPC 2.0 client driven on the single-threaded reactor via
// ProcDriver + PipeFramer + ScopedLoopTimer.
class McpStdioClient final : public McpPeerClientBase {
 public:
  using StartCallback = std::move_only_function<void(McpResult<void>)>;

  explicit McpStdioClient(pike::EventLoop& loop);
  ~McpStdioClient() override;
  McpStdioClient(const McpStdioClient&) = delete;
  McpStdioClient& operator=(const McpStdioClient&) = delete;
  McpStdioClient(McpStdioClient&&) = delete;
  McpStdioClient& operator=(McpStdioClient&&) = delete;

  [[nodiscard]] pike::AsyncOp Start(McpServerConfig config,
                                    StartCallback on_complete);
  void Stop(std::chrono::milliseconds grace = std::chrono::milliseconds{200});

 protected:
  [[nodiscard]] pike::EventLoop& PeerLoop() const noexcept override {
    return loop_;
  }
  [[nodiscard]] McpPeer& Peer() noexcept override { return peer_; }
  [[nodiscard]] const McpPeer& Peer() const noexcept override { return peer_; }
  [[nodiscard]] std::chrono::milliseconds DefaultRequestTimeout()
      const noexcept override {
    return config_.request_timeout;
  }
  [[nodiscard]] McpExchange MakePeerExchange() override {
    return MakeExchange();
  }

 private:
  struct PendingRequest {
    std::int64_t id{0};
    std::string method{};
    pike::OpId op{0};
    pike::ScopedLoopTimer timer{};
    McpExchangeCallback on_complete{};
    bool done{false};
  };

  void ResolvePending(const std::shared_ptr<PendingRequest>& req,
                      McpResult<McpIncoming> result);
  [[nodiscard]] pike::AsyncOp StartExchange(std::int64_t id,
                                            std::string_view method,
                                            std::string_view frame,
                                            std::chrono::milliseconds timeout,
                                            McpExchangeCallback on_complete);
  [[nodiscard]] McpExchange MakeExchange();
  [[nodiscard]] McpNotify MakeNotify();
  bool QueueOutbound(std::string_view frame);
  void FlushOutbound();
  void FailAllPending(const McpProtocolError& error);
  [[nodiscard]] McpProtocolError TerminalErrorOrFallback() const;
  void FailClient(McpProtocolError error);
  void OnStderr(std::string_view data);
  void OnServerExit(pike::OpId op_id, const ProcDriver::Outcome& outcome);
  void OnFrame(McpIncoming frame);
  void OnStdout(std::string_view data);
  static pike::Task<McpResult<void>> RunStart(
      pike::WeakHandle<McpStdioClient> owner);

  pike::EventLoop& loop_;
  ProcDriver procs_;
  McpServerConfig config_{};
  McpPeer peer_{"", McpViolationPolicy::kEnd};
  std::vector<std::string> stderr_lines_{};
  std::string stderr_buffer_{};
  pike::PipeFramer framer_{};
  pike::OpId server_op_{0};
  pike::ScopedLoopTimer stop_timer_;
  bool stop_started_{false};
  bool server_exited_{false};
  std::unordered_map<std::int64_t, std::shared_ptr<PendingRequest>>
      pending_requests_{};
  std::unordered_set<std::int64_t> abandoned_ids_{};
  pike::LifetimeOwner<McpStdioClient> lifetime_{this};
};

// MCP Streamable-HTTP JSON-RPC 2.0 client (protocol 2025-06-18), driven on
// the single-threaded reactor via pike::HttpClient and McpOAuthSession.
class McpHttpClient final : public McpPeerClientBase {
 public:
  using StartCallback = std::move_only_function<void(McpResult<void>)>;

  McpHttpClient(
      pike::EventLoop& loop, pike::HttpClient& transport,
      McpOAuthSession::AuthorizationPresenter authorization_presenter = {});
  ~McpHttpClient() override;
  McpHttpClient(const McpHttpClient&) = delete;
  McpHttpClient& operator=(const McpHttpClient&) = delete;
  McpHttpClient(McpHttpClient&&) = delete;
  McpHttpClient& operator=(McpHttpClient&&) = delete;

  [[nodiscard]] pike::AsyncOp Start(McpHttpServerConfig config,
                                    StartCallback on_complete);
  void Stop();

 protected:
  [[nodiscard]] pike::EventLoop& PeerLoop() const noexcept override {
    return loop_;
  }
  [[nodiscard]] McpPeer& Peer() noexcept override { return peer_; }
  [[nodiscard]] const McpPeer& Peer() const noexcept override { return peer_; }
  [[nodiscard]] std::chrono::milliseconds DefaultRequestTimeout()
      const noexcept override {
    return config_.request_timeout;
  }
  [[nodiscard]] McpExchange MakePeerExchange() override {
    return MakeExchange();
  }

 private:
  [[nodiscard]] McpProtocolError MapTransportError(
      const pike::Error& error) const;
  [[nodiscard]] std::vector<pike::HttpHeader> BuildHeaders(
      bool is_post, bool with_session, bool with_protocol_version,
      std::string_view auth_header) const;
  [[nodiscard]] pike::AsyncOp StartRawPost(
      std::string_view body, std::chrono::milliseconds timeout,
      bool with_session, bool with_protocol_version, std::string_view auth,
      std::move_only_function<void(Result<pike::HttpResponse>)> on_complete);
  [[nodiscard]] McpResult<McpIncoming> DecodeReply(
      const pike::HttpResponse& response, std::int64_t request_id,
      std::string_view method);
  [[nodiscard]] McpExchange MakeExchange();
  [[nodiscard]] McpNotify MakeNotify();
  void DeleteSession();
  void FailClient(McpProtocolError error);

  static pike::Task<McpResult<pike::HttpResponse>> PostWithAuthRetry(
      pike::WeakHandle<McpHttpClient> owner, std::string body,
      std::chrono::milliseconds timeout, bool with_session,
      bool with_protocol_version);
  static pike::Task<McpResult<McpIncoming>> RunExchange(
      pike::WeakHandle<McpHttpClient> owner, std::int64_t id, bool is_init,
      std::string method, std::string frame, std::chrono::milliseconds timeout);
  static pike::Task<McpResult<void>> RunNotify(
      pike::WeakHandle<McpHttpClient> owner, std::string frame);
  static pike::Task<McpResult<void>> RunStart(
      pike::WeakHandle<McpHttpClient> owner);

  pike::EventLoop& loop_;
  pike::HttpClient& transport_;
  McpOAuthSession::AuthorizationPresenter presenter_{};
  McpHttpServerConfig config_{};
  McpPeer peer_{"", McpViolationPolicy::kTolerate};
  std::unique_ptr<McpOAuthSession> oauth_session_{};
  std::string session_id_{};
  bool initialized_{false};
  pike::LifetimeOwner<McpHttpClient> lifetime_{this};
};

}  // namespace pike::tools
