#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/Version.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools {

namespace detail {

template <typename T, typename Callback>
[[nodiscard]] pike::AsyncOp CompleteNow(pike::EventLoop& loop, Callback& cb,
                                        T value) {
  const pike::OpId op = loop.CreateOp();
  if (auto done = std::move(cb)) done(std::move(value));
  loop.Complete(op);
  return pike::AsyncOp{.op = op};
}

template <typename T, typename OnCancel>
[[nodiscard]] pike::AsyncOp LaunchCancelableTask(
    pike::EventLoop& loop, pike::Task<T> task,
    std::move_only_function<void(T)> on_complete, OnCancel&& on_cancel) {
  struct Bridge {
    std::move_only_function<void(T)> cb{};
    std::decay_t<OnCancel> cancel_fn;
    bool done{false};
    pike::AsyncOp inner{};
  };
  auto bridge = std::make_shared<Bridge>(Bridge{
      std::move(on_complete), std::forward<OnCancel>(on_cancel), false, {}});
  bridge->inner = pike::StartTask<T>(loop, std::move(task), [bridge](T result) {
    if (bridge->done) return;
    bridge->done = true;
    bridge->inner = {};
    if (auto cb = std::move(bridge->cb)) cb(std::move(result));
  });
  const pike::OpId op = bridge->inner.op;
  if (bridge->done) return pike::AsyncOp{.op = op};
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [bridge]() {
            if (bridge->done) return;
            bridge->done = true;
            std::exchange(bridge->inner, {}).Cancel();
            auto cb = std::move(bridge->cb);
            using Ret = std::invoke_result_t<decltype(bridge->cancel_fn)>;
            if constexpr (std::is_same_v<Ret, std::optional<T>>) {
              if (auto val = bridge->cancel_fn(); cb && val.has_value()) {
                cb(std::move(*val));
              }
            } else if (cb) {
              cb(bridge->cancel_fn());
            }
          },
  };
}

template <typename OwnerT>
[[nodiscard]] pike::AsyncOp StartBufferedHttp(
    pike::HttpClient& client, pike::WeakHandle<OwnerT> owner,
    pike::HttpRequest req, std::size_t max_bytes,
    std::move_only_function<void(Result<pike::HttpResponse>)> on_complete) {
  auto holder = std::make_shared<
      std::move_only_function<void(Result<pike::HttpResponse>)>>(
      std::move(on_complete));
  auto started = client.StartBuffered(
      std::move(req), max_bytes, [holder](Result<pike::HttpResponse> resp) {
        if (auto cb = std::move(*holder)) cb(std::move(resp));
      });
  if (!started.has_value()) {
    if (auto cb = std::move(*holder)) {
      cb(std::unexpected(std::move(started.error())));
    }
    return {};
  }
  const pike::OpId op = *started;
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [owner = std::move(owner), &client, op]() {
            if (owner.Alive()) (void)client.Cancel(op);
          },
  };
}

}  // namespace detail

// ---- MCP JSON-RPC Protocol Contracts ---------------------------------------

enum class McpErrorKind : std::uint8_t {
  kProtocolError = 0,
  kTransportClosed,
  kTimeout,
  kRemoteError,
  kAuthRequired,
  kHttpError,
  kCancelled,
};

struct McpProtocolError {
  McpErrorKind kind{McpErrorKind::kProtocolError};
  std::string message{};
  std::string server{};
  std::int64_t json_rpc_code{0};
  std::string json_rpc_data{};
  long http_status{0};
  std::string authorization_url{};

  bool unsent{false};
  [[nodiscard]] pike::Error ToError() const;
};

template <typename T>
using McpResult = std::expected<T, McpProtocolError>;

inline constexpr std::string_view kMcpProtocolVersion = "2025-06-18";
inline constexpr int kMcpMethodNotFound = -32601;
inline constexpr int kMcpInvalidParams = -32602;
inline constexpr int kMcpInternalError = -32603;

enum class McpIdKind : std::uint8_t { kNone = 0, kString, kNumber };

struct McpToolDescriptor {
  std::string name{};
  std::string description{};
  std::string input_schema_json{R"({"type":"object"})"};
  std::string output_schema_json{};
  bool read_only{false};
};

struct McpServerInfo {
  std::string name{};
  std::string version{};
  std::string protocol_version{};
  std::string instructions{};
  bool has_resources{false};
};

struct McpToolsPage {
  std::vector<McpToolDescriptor> tools{};
  std::string next_cursor{};
};

struct McpResourceContent {
  std::string uri{}, mime_type{}, text{}, blob{};
  bool is_blob{false};
};

struct McpCallResult {
  bool is_error{false};
  std::string content_text{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::vector<McpResourceContent> embedded_blobs{};
  std::string structured_json{};
  std::string result_without_meta_json{};
  std::string raw_result_json{};
};

struct McpResourceDescriptor {
  std::string uri{}, name{}, title{}, description{}, mime_type{};
  std::optional<std::int64_t> size{};
};

struct McpResourceTemplateDescriptor {
  std::string uri_template{}, name{}, title{}, description{}, mime_type{};
};

struct McpResourcesPage {
  std::vector<McpResourceDescriptor> resources{};
  std::string next_cursor{};
};

struct McpResourceTemplatesPage {
  std::vector<McpResourceTemplateDescriptor> templates{};
  std::string next_cursor{};
};

struct McpReadResourceResult {
  std::vector<McpResourceContent> contents{};
};

struct McpIncoming {
  enum class Kind : std::uint8_t { kResponse = 0, kRequest, kNotification };
  Kind kind{Kind::kResponse};
  McpIdKind id_kind{McpIdKind::kNone};
  std::string id{};
  bool id_is_null{false};
  std::string method{}, params_json{}, result_json{};
  bool has_error{false};
  std::int64_t error_code{0};
  std::string error_message{}, error_data_json{};
};

struct McpRoot {
  std::string uri{};
  std::string name{};
};

[[nodiscard]] bool IsMcpUiResource(std::string_view uri,
                                   std::string_view mime_type = {}) noexcept;
inline constexpr std::size_t kMaxMcpFormSchemaBytes = std::size_t{64} * 1024U;
[[nodiscard]] bool RequestsCredentials(std::string_view message,
                                       std::string_view schema_json);
[[nodiscard]] bool IsPortableMcpServerName(std::string_view name) noexcept;
[[nodiscard]] McpResult<void> ValidateMcpTimeouts(
    std::chrono::milliseconds initialize_timeout,
    std::chrono::milliseconds request_timeout);
[[nodiscard]] std::optional<McpRoot> MakeMcpWorkspaceRoot(
    std::string_view workspace_root);
[[nodiscard]] std::string EncodeMcpInitializeParams(bool advertise_roots,
                                                    bool advertise_elicitation);
[[nodiscard]] McpResult<std::string> EncodeMcpResultResponse(
    McpIdKind id_kind, std::string_view id, std::string_view result_json);
[[nodiscard]] McpResult<std::string> EncodeMcpErrorResponse(
    McpIdKind id_kind, std::string_view id, int code, std::string_view message);
[[nodiscard]] McpResult<McpIncoming> DecodeMcpFrame(std::string_view line);

// ---- MCP Peer (Transport-Neutral Conversation State Machine) ---------------

enum class McpViolationPolicy : std::uint8_t { kTolerate = 0, kEnd };
enum class McpRequestKind : std::uint8_t {
  kInitialize,
  kDiscover,
  kNormal,
  kToolCall
};

[[nodiscard]] std::string EncodeCancellation(std::int64_t id);

using McpExchangeCallback =
    std::move_only_function<void(McpResult<McpIncoming>)>;
using McpExchange = std::function<pike::AsyncOp(
    std::int64_t id, McpRequestKind kind, std::string_view method,
    std::string_view frame, std::chrono::milliseconds timeout,
    std::string_view tool_call_id, McpExchangeCallback on_complete)>;
using McpNotifyCallback = std::move_only_function<void(McpResult<void>)>;
using McpNotify =
    std::function<pike::AsyncOp(std::string_view frame, McpNotifyCallback)>;
using McpNotificationHandler = std::function<void(const McpIncoming&)>;

// Formats an MCP `notifications/message` logging notification into a
// single-line diagnostic string (empty when params are unusable).
[[nodiscard]] std::string FormatMcpLogNotification(
    std::string_view server_name, std::string_view params_json);

class McpPeer {
 public:
  using CallToolCallback =
      std::move_only_function<void(McpResult<McpCallResult>)>;
  using ListResourcesCallback =
      std::move_only_function<void(McpResult<McpResourcesPage>)>;
  using ListResourceTemplatesCallback =
      std::move_only_function<void(McpResult<McpResourceTemplatesPage>)>;
  using ReadResourceCallback =
      std::move_only_function<void(McpResult<McpReadResourceResult>)>;

  McpPeer(std::string server_name, McpViolationPolicy policy);
  ~McpPeer() = default;
  McpPeer(const McpPeer&) = delete;
  McpPeer& operator=(const McpPeer&) = delete;
  McpPeer(McpPeer&&) = delete;
  McpPeer& operator=(McpPeer&&) = delete;

  void Reset(std::string server_name, McpViolationPolicy policy);
  void SetRoots(std::vector<McpRoot> roots) noexcept {
    roots_ = std::move(roots);
  }
  [[nodiscard]] bool SupportsRoots() const noexcept { return !roots_.empty(); }
  void SetElicitationHandler(McpElicitationHandler handler) noexcept {
    elicitation_handler_ = std::move(handler);
  }
  [[nodiscard]] bool SupportsElicitation() const noexcept {
    return static_cast<bool>(elicitation_handler_);
  }
  void SetNotificationHandler(McpNotificationHandler handler) noexcept {
    notification_handler_ = std::move(handler);
  }
  void HandleServerNotification(const McpIncoming& frame);
  void SetTools(std::vector<McpToolDescriptor> tools) noexcept {
    tools_ = std::move(tools);
  }
  [[nodiscard]] pike::WeakHandle<McpPeer> Weak() const noexcept {
    return lifetime_.Weak();
  }
  [[nodiscard]] const std::string& ServerName() const noexcept {
    return server_name_;
  }
  [[nodiscard]] bool Running() const noexcept { return running_; }
  [[nodiscard]] bool Ended() const noexcept { return ended_; }
  [[nodiscard]] bool HasResources() const noexcept {
    return info_.has_resources;
  }
  [[nodiscard]] const std::string& Instructions() const noexcept {
    return info_.instructions;
  }
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools() const noexcept {
    return tools_;
  }
  [[nodiscard]] const std::optional<McpProtocolError>& TerminalError()
      const noexcept {
    return terminal_error_;
  }

  void Suspend() noexcept { running_ = false; }
  void MarkRunning() noexcept {
    running_ = true;
    ended_ = false;
  }
  void MarkEnded() noexcept {
    running_ = false;
    ended_ = true;
  }
  void Fail(McpProtocolError error);

  [[nodiscard]] static pike::Task<McpResult<void>> InitializeHandshake(
      pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
      std::chrono::milliseconds initialize_timeout);
  [[nodiscard]] static pike::Task<McpResult<void>> InitializeAndDiscover(
      pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
      std::chrono::milliseconds initialize_timeout,
      std::chrono::milliseconds request_timeout);
  [[nodiscard]] static pike::Task<McpResult<std::vector<McpToolDescriptor>>>
  DiscoverTools(pike::WeakHandle<McpPeer> peer, McpExchange exchange,
                std::chrono::milliseconds request_timeout);

  [[nodiscard]] pike::AsyncOp StartRequest(
      std::string_view method, std::string_view params, McpRequestKind kind,
      std::chrono::milliseconds timeout, const McpExchange& exchange,
      McpExchangeCallback on_complete, std::string_view tool_call_id = {});
  [[nodiscard]] pike::AsyncOp HandleServerRequest(
      McpIncoming frame, std::string tool_call_id,
      std::move_only_function<void(McpResult<std::string>)> send_reply);
  [[nodiscard]] McpProtocolError Attribute(McpProtocolError error) const;
  [[nodiscard]] McpResult<McpIncoming> MatchResponse(std::int64_t pending_id,
                                                     McpIncoming frame);
  [[nodiscard]] McpProtocolError RejectIncoming(McpProtocolError error);
  [[nodiscard]] McpProtocolError Error(McpErrorKind kind,
                                       std::string message) const;

 private:
  std::string server_name_{};
  McpViolationPolicy policy_{McpViolationPolicy::kTolerate};
  McpServerInfo info_{};
  std::vector<McpToolDescriptor> tools_{};
  std::int64_t next_id_{1};
  bool running_{false};
  bool ended_{false};
  std::optional<McpProtocolError> terminal_error_{};
  std::vector<McpRoot> roots_{};
  McpElicitationHandler elicitation_handler_{};
  McpNotificationHandler notification_handler_{};
  pike::LifetimeOwner<McpPeer> lifetime_{this};
};

// ---- Tool Source Base, Transports & OAuth ----------------------------------

class McpToolSource {
 public:
  using CallToolCallback = McpPeer::CallToolCallback;
  using ListResourcesCallback = McpPeer::ListResourcesCallback;
  using ListResourceTemplatesCallback = McpPeer::ListResourceTemplatesCallback;
  using ReadResourceCallback = McpPeer::ReadResourceCallback;
  using RefreshToolsCallback = std::move_only_function<void(McpResult<void>)>;

  McpToolSource(pike::EventLoop& loop, McpViolationPolicy policy)
      : loop_(loop), peer_("", policy) {}
  virtual ~McpToolSource() = default;
  McpToolSource(const McpToolSource&) = delete;
  McpToolSource& operator=(const McpToolSource&) = delete;
  McpToolSource(McpToolSource&&) = delete;
  McpToolSource& operator=(McpToolSource&&) = delete;

  virtual void Stop() = 0;
  // Tells `observer` when the server starts and stops waiting for the
  // operator's answer, until the returned handle is released.
  [[nodiscard]] virtual std::shared_ptr<void> WatchOperatorWait(
      std::function<void(bool waiting)> observer) = 0;

  [[nodiscard]] bool Running() const noexcept { return peer_.Running(); }
  [[nodiscard]] const std::string& ServerName() const noexcept {
    return peer_.ServerName();
  }
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools() const noexcept {
    return peer_.Tools();
  }
  [[nodiscard]] bool HasResources() const noexcept {
    return peer_.HasResources();
  }
  [[nodiscard]] const std::string& Instructions() const noexcept {
    return peer_.Instructions();
  }

  void SetSessionRecoveryHandler(
      std::function<void(const McpResult<void>&)> callback) {
    on_session_recovered_ = std::move(callback);
  }
  [[nodiscard]] pike::AsyncOp StartCallTool(std::string_view tool_name,
                                            std::string_view arguments_json,
                                            CallToolCallback on_complete,
                                            std::string_view tool_call_id = {});
  [[nodiscard]] pike::AsyncOp StartListResources(
      std::string_view cursor, ListResourcesCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartListResourceTemplates(
      std::string_view cursor, ListResourceTemplatesCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartReadResource(
      std::string_view uri, ReadResourceCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartRefreshTools(
      RefreshToolsCallback on_complete);

 protected:
  virtual McpExchange MakeExchange() = 0;

  pike::EventLoop& loop_;
  McpPeer peer_;
  std::chrono::milliseconds request_timeout_{60000};
  std::function<void(const McpResult<void>&)> on_session_recovered_{};

 private:
  template <typename T, typename ParseFn>
  [[nodiscard]] pike::AsyncOp StartParsedOp(
      std::string_view method, std::string_view params, ParseFn&& parse,
      std::move_only_function<void(McpResult<T>)> on_complete,
      std::string_view tool_call_id = {},
      McpRequestKind kind = McpRequestKind::kNormal);
};

struct McpOAuthChallenge {
  bool is_bearer_or_dpop{false};
  std::string resource_metadata_url{};
  std::string scope{};
  std::string error{};
  std::string error_description{};
};

[[nodiscard]] McpOAuthChallenge ParseWwwAuthenticateChallenge(
    std::string_view header);

struct McpOAuthCredential {
  std::string server_url{}, access_token{}, refresh_token{},
      token_type{"Bearer"}, scope{}, client_id{}, client_secret{},
      authorization_endpoint{}, token_endpoint{}, registration_endpoint{},
      resource{}, redirect_uri{};
  std::int64_t expires_at_unix_ms{0};

  static constexpr auto JsonFields() noexcept {
    using C = McpOAuthCredential;
    return std::tuple{
        pike::json::Field("server_url", &C::server_url),
        pike::json::Field("access_token", &C::access_token),
        pike::json::Field("refresh_token", &C::refresh_token),
        pike::json::Field("token_type", &C::token_type),
        pike::json::Field("scope", &C::scope),
        pike::json::Field("expires_at_unix_ms", &C::expires_at_unix_ms),
        pike::json::Field("client_id", &C::client_id),
        pike::json::Field("client_secret", &C::client_secret,
                          {.omit_empty = true}),
        pike::json::Field("authorization_endpoint", &C::authorization_endpoint,
                          {.omit_empty = true}),
        pike::json::Field("token_endpoint", &C::token_endpoint,
                          {.omit_empty = true}),
        pike::json::Field("registration_endpoint", &C::registration_endpoint,
                          {.omit_empty = true}),
        pike::json::Field("resource", &C::resource, {.omit_empty = true}),
        pike::json::Field("redirect_uri", &C::redirect_uri,
                          {.omit_empty = true}),
    };
  }
};

class McpOAuthSession {
 public:
  using AuthorizationPresenter = std::function<void(std::string_view)>;
  using RedirectUrlProvider = McpOAuthRedirectUrlProvider;
  using OpenCallback = std::move_only_function<void(
      McpResult<std::unique_ptr<McpOAuthSession>>)>;
  using BearerCallback = std::move_only_function<void(McpResult<std::string>)>;
  using RecoverCallback = std::move_only_function<void(McpResult<void>)>;

  McpOAuthSession(pike::EventLoop& loop, std::string server_name,
                  std::string server_url, McpOAuthConfig config,
                  std::string store_path, AuthorizationPresenter presenter,
                  RedirectUrlProvider redirect_url_provider = {});
  ~McpOAuthSession();
  McpOAuthSession(const McpOAuthSession&) = delete;
  McpOAuthSession& operator=(const McpOAuthSession&) = delete;
  McpOAuthSession(McpOAuthSession&&) = delete;
  McpOAuthSession& operator=(McpOAuthSession&&) = delete;

  [[nodiscard]] static pike::AsyncOp StartOpen(
      pike::EventLoop& loop, std::string server_name, std::string server_url,
      McpOAuthConfig config, OpenCallback on_complete,
      std::string credential_store_path = {},
      AuthorizationPresenter presenter = {},
      RedirectUrlProvider redirect_url_provider = {});
  // Opens an OAuth session only if a stored credential already exists for
  // `server_url`; otherwise completes with `nullptr`. Never fails when the
  // default credential store path cannot be resolved.
  [[nodiscard]] static pike::AsyncOp StartOpenIfStored(
      pike::EventLoop& loop, std::string server_name, std::string server_url,
      OpenCallback on_complete, std::string credential_store_path = {},
      AuthorizationPresenter presenter = {},
      RedirectUrlProvider redirect_url_provider = {});
  [[nodiscard]] pike::AsyncOp StartPrepareBearerHeader(
      BearerCallback on_complete);
  [[nodiscard]] std::string CurrentBearerHeader() const;
  [[nodiscard]] pike::AsyncOp StartRecoverFromChallenge(
      long http_status, McpOAuthChallenge challenge,
      RecoverCallback on_complete);
  [[nodiscard]] McpProtocolError AuthRequiredError(std::string message,
                                                   long status = 0) const;
  [[nodiscard]] static Result<bool> RemoveCredential(
      std::string_view server_url, std::string credential_store_path = {});

 private:
  struct FormResponse {
    long status{0};
    std::string body{};
  };
  [[nodiscard]] McpProtocolError MakeErr(McpErrorKind kind,
                                         std::string msg) const;
  [[nodiscard]] McpProtocolError AuthRequired(std::string msg,
                                              long status = 0) const;
  [[nodiscard]] McpProtocolError MapTokenError(const pike::Error& error) const;
  [[nodiscard]] Status ValidateEndpoints(bool needs_auth_endpoint) const;
  [[nodiscard]] std::string EffectiveResource() const;
  [[nodiscard]] std::string ResolveEffectiveScope(
      bool is_step_up, std::string_view challenge_scope) const;
  void SeedFromCredential(const McpOAuthCredential& cred);
  [[nodiscard]] Status PersistCurrentRecord(const McpOAuthCredential& record);
  [[nodiscard]] pike::AsyncOp StartOAuthHttp(
      std::string method, std::string url,
      std::vector<pike::HttpHeader> headers, std::string body,
      std::string_view resp_label,
      std::move_only_function<void(Result<FormResponse>)> on_complete);
  [[nodiscard]] pike::AsyncOp StartGetJson(
      std::string url,
      std::move_only_function<void(Result<FormResponse>)> on_complete);
  [[nodiscard]] pike::AsyncOp StartPostJson(
      std::string url, std::string json_body,
      std::move_only_function<void(Result<FormResponse>)> on_complete);
  [[nodiscard]] pike::AsyncOp StartPostForm(
      std::string body, std::string basic_auth_header,
      std::move_only_function<void(Result<FormResponse>)> on_complete);
  [[nodiscard]] McpResult<void> ApplyProtectedResourceMetadata(
      std::string_view body, std::string& auth_server_url_out);
  [[nodiscard]] McpResult<void> ApplyAuthorizationServerMetadata(
      std::string_view body, std::string_view expected_issuer,
      std::string resource_metadata_url);
  static pike::Task<McpResult<std::string>> DiscoverAuthServerUrl(
      pike::WeakHandle<McpOAuthSession> owner, std::string server,
      std::string resource_metadata_url);
  static pike::Task<McpResult<void>> EnsureDiscovered(
      pike::WeakHandle<McpOAuthSession> owner, std::string server,
      std::string resource_metadata_url);
  static pike::Task<McpResult<void>> EnsureRegisteredClient(
      pike::WeakHandle<McpOAuthSession> owner, std::string server,
      std::string redirect_uri, std::string requested_scope);
  static pike::Task<Result<FormResponse>> PostTokenWithSecretFallback(
      pike::WeakHandle<McpOAuthSession> owner, std::string base_form);
  [[nodiscard]] Result<McpOAuthCredential> ParseTokenResponse(
      const FormResponse& resp, std::string prev_refresh,
      std::string fallback_scope) const;
  [[nodiscard]] McpResult<void> FinishTokenExchange(
      Result<FormResponse> resp, std::string prev_refresh,
      std::string fallback_scope, std::string_view auth_fail_prefix,
      bool mark_authorized);
  static pike::Task<McpResult<void>> RunRefresh(
      pike::WeakHandle<McpOAuthSession> owner, std::string server,
      std::string resource_metadata_url = {});
  static pike::Task<McpResult<void>> RunAuthorizeInteractive(
      pike::WeakHandle<McpOAuthSession> owner, std::string server,
      McpOAuthChallenge challenge, bool is_step_up);
  static pike::Task<McpResult<void>> RunRecoverFromChallenge(
      pike::WeakHandle<McpOAuthSession> owner, std::string server,
      long http_status, McpOAuthChallenge challenge);
  static pike::Task<McpResult<std::string>> RunPrepareBearer(
      pike::WeakHandle<McpOAuthSession> owner, std::string server);

  pike::EventLoop& loop_;
  std::string server_name_{}, server_url_{};
  McpOAuthConfig config_{};
  std::string store_path_{};
  AuthorizationPresenter presenter_{};
  RedirectUrlProvider redirect_url_provider_{};
  pike::HttpClient http_;
  std::optional<McpOAuthCredential> credential_{};
  std::string auth_endpoint_{};
  std::string token_endpoint_{};
  std::string registration_endpoint_{};
  std::string client_id_{};
  std::string client_secret_{};
  std::string discovered_resource_{};
  std::string discovered_scope_{};
  std::string registered_redirect_uri_{};
  std::vector<std::string> token_auth_methods_{};
  std::string last_resource_metadata_url_{};
  bool discovered_{false};
  bool authorized_once_{false};
  pike::LifetimeOwner<McpOAuthSession> lifetime_{this};
};

struct StartedMcpClient {
  std::unique_ptr<McpToolSource> client{};
  pike::AsyncOp op{};
};

[[nodiscard]] StartedMcpClient StartMcpStdioClient(
    pike::EventLoop& loop, McpServerConfig config,
    std::move_only_function<void(McpResult<void>)> on_complete,
    McpElicitationHandler on_elicitation = {}, std::vector<McpRoot> roots = {},
    McpNotificationHandler on_notification = {});

using McpHeadersUpdatedCallback =
    std::function<void(std::vector<std::pair<std::string, std::string>>)>;

[[nodiscard]] StartedMcpClient StartMcpHttpClient(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpHttpServerConfig config,
    McpOAuthSession::AuthorizationPresenter presenter,
    std::move_only_function<void(McpResult<void>)> on_complete,
    McpElicitationHandler on_elicitation = {},
    McpAuthRefreshCallback on_auth_refresh = {},
    McpHeadersUpdatedCallback on_headers_updated = {},
    std::vector<McpRoot> roots = {},
    McpOAuthSession::RedirectUrlProvider redirect_url_provider = {},
    McpNotificationHandler on_notification = {});

[[nodiscard]] ToolExposure ResolveMcpToolExposure(
    ToolExposure server_exposure,
    const std::vector<std::pair<std::string, ToolExposure>>& tool_exposure,
    std::string_view raw_tool_name);
[[nodiscard]] std::string McpQualifiedToolName(
    std::string_view server, std::string_view tool,
    const std::unordered_set<std::string>& taken = {});
[[nodiscard]] std::string McpNamespace(std::string_view server);
[[nodiscard]] std::string McpServerSummary(std::string_view description,
                                           std::string_view instructions);

}  // namespace pike::tools
