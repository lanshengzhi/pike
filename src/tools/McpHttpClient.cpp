#include "pike/tools/McpHttpClient.hpp"

#include "pike/ai/SseParser.hpp"
#include "pike/tools/McpPeer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::string_view kProtocolVersionHeader = "MCP-Protocol-Version";
constexpr std::string_view kSessionHeader = "Mcp-Session-Id";
constexpr std::string_view kProtocolVersion = "2025-06-18";

char LowerAscii(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool EqualsIgnoreCase(std::string_view left, std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0; i < left.size(); ++i) {
    if (LowerAscii(left[i]) != LowerAscii(right[i])) {
      return false;
    }
  }
  return true;
}

std::string HeaderValue(const std::vector<pike::HttpHeader>& headers,
                        std::string_view name) {
  for (const pike::HttpHeader& header : headers) {
    if (EqualsIgnoreCase(header.name, name)) {
      return header.value;
    }
  }
  return {};
}

bool IsEventStream(const std::vector<pike::HttpHeader>& headers) {
  const std::string content_type = HeaderValue(headers, "content-type");
  return content_type.find("text/event-stream") != std::string::npos;
}

std::string BodySnippet(std::string_view body) {
  constexpr std::size_t kSnippetLimit = 512;
  if (body.size() <= kSnippetLimit) {
    return std::string{body};
  }
  std::string snippet{body.substr(0, kSnippetLimit)};
  snippet += "...";
  return snippet;
}

}  // namespace

// Pure MCP Streamable-HTTP transport adapter: McpPeer owns the JSON-RPC
// conversation and McpOAuthSession owns the OAuth lifecycle. This Impl handles
// HTTP posting, Mcp-Session-Id / MCP-Protocol-Version headers, JSON/SSE reply
// decoding, 404 session re-initialization, and session DELETE.
struct McpHttpClient::Impl {
  struct HttpResponse {
    long status{0};
    std::vector<pike::HttpHeader> headers{};
    std::string body{};
    bool truncated{false};
    bool done{false};
    pike::Error error{};
  };

  Impl(pike::EventLoop& loop_ref, pike::ai::HttpTransport& transport_ref,
       McpOAuthSession::AuthorizationPresenter authorization_presenter)
      : loop(loop_ref),
        transport(transport_ref),
        presenter(std::move(authorization_presenter)) {}

  // ---- transport seam (what the peer cannot know) ----

  [[nodiscard]] McpResult<HttpResponse> PostWithAuthRetry(
      std::string_view body, std::chrono::milliseconds timeout,
      bool with_session, bool with_protocol_version) {
    bool auth_retried = false;
    while (true) {
      std::string authorization_header;
      if (oauth_session != nullptr) {
        auto header = oauth_session->PrepareBearerHeader();
        if (!header.has_value()) {
          return std::unexpected(std::move(header.error()));
        }
        authorization_header = std::move(*header);
      }
      auto response = Post(body, timeout, with_session, with_protocol_version,
                           authorization_header);
      if (!response.has_value()) {
        return std::unexpected(MapTransportError(response.error()));
      }
      if (response->status == 401 || response->status == 403) {
        if (oauth_session == nullptr) {
          return std::unexpected(peer.Error(
              McpErrorKind::kAuthRequired,
              "MCP server requires OAuth authorization but no OAuth endpoints "
              "are configured"));
        }
        if (auth_retried) {
          return std::unexpected(oauth_session->AuthRequiredError(
              "MCP server rejected the access token after re-authentication"));
        }
        auto recovered = oauth_session->RecoverFromUnauthorized();
        if (!recovered.has_value()) {
          return std::unexpected(std::move(recovered.error()));
        }
        auth_retried = true;
        continue;
      }
      return std::move(*response);
    }
  }

  // One complete request/response exchange as one POST (with 401/403 auth
  // recovery delegated to McpOAuthSession and 404 session re-initialization).
  [[nodiscard]] McpResult<McpIncoming> Exchange(
      std::int64_t id, McpRequestKind kind, std::string_view method,
      std::string_view frame, std::chrono::milliseconds timeout) {
    const bool is_initialize = kind == McpRequestKind::kInitialize;

    bool session_retried = false;
    while (true) {
      auto response =
          PostWithAuthRetry(frame, timeout, !is_initialize, initialized);
      if (!response.has_value()) {
        return std::unexpected(std::move(response.error()));
      }
      if (response->status == 404 && !session_id.empty() && !is_initialize &&
          !session_retried) {
        // The server expired the session: drop the stale binding, run a fresh
        // initialize handshake, and retry this exchange once.
        session_id.clear();
        initialized = false;
        auto reinitialized = peer.InitializeHandshake(
            MakeExchange(), MakeNotify(), config.initialize_timeout);
        if (!reinitialized.has_value()) {
          return std::unexpected(std::move(reinitialized.error()));
        }
        session_retried = true;
        continue;
      }
      auto decoded = DecodeReply(*response, id, method);
      if (!decoded.has_value()) {
        return std::unexpected(std::move(decoded.error()));
      }
      if (is_initialize) {
        session_id = HeaderValue(response->headers, kSessionHeader);
        initialized = true;
      }
      return decoded;
    }
  }

  [[nodiscard]] McpExchange MakeExchange() {
    return [this](std::int64_t id, McpRequestKind kind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout) {
      return Exchange(id, kind, method, frame, timeout);
    };
  }

  // One notification as its own POST, with the same authorization recovery as
  // a request (a notification has no reply to match).
  [[nodiscard]] McpResult<void> Notify(std::string_view frame) {
    auto response =
        PostWithAuthRetry(frame, config.request_timeout, true, true);
    if (!response.has_value()) {
      return std::unexpected(std::move(response.error()));
    }
    if (response->status == 200 || response->status == 202 ||
        response->status == 204) {
      return {};
    }
    McpProtocolError error = peer.Error(
        McpErrorKind::kHttpError,
        "notifications/initialized returned HTTP " +
            std::to_string(response->status) +
            (response->body.empty() ? "" : ": " + BodySnippet(response->body)));
    error.http_status = response->status;
    return std::unexpected(std::move(error));
  }

  [[nodiscard]] McpNotify MakeNotify() {
    return [this](std::string_view frame) { return Notify(frame); };
  }

  // ---- HTTP posting ----

  [[nodiscard]] McpProtocolError MapTransportError(
      const pike::Error& error) const {
    McpErrorKind kind = McpErrorKind::kProtocolError;
    switch (error.code) {
      case pike::ErrorCode::kTimeout:
      case pike::ErrorCode::kCancelled:
        kind = McpErrorKind::kTimeout;
        break;
      case pike::ErrorCode::kNetworkError:
      case pike::ErrorCode::kIoError:
        kind = McpErrorKind::kTransportClosed;
        break;
      default:
        kind = McpErrorKind::kProtocolError;
        break;
    }
    return peer.Error(kind, error.message);
  }

  [[nodiscard]] Result<HttpResponse> Post(
      std::string_view body, std::chrono::milliseconds timeout,
      bool with_session, bool with_protocol_version,
      std::string_view authorization_header) {
    HttpResponse exchange;
    pike::HttpRequest request;
    request.method = "POST";
    request.url = config.url;
    request.headers.reserve(6);
    request.headers.push_back(
        pike::HttpHeader{.name = "Content-Type", .value = "application/json"});
    request.headers.push_back(pike::HttpHeader{
        .name = "Accept", .value = "application/json, text/event-stream"});
    if (with_session && !session_id.empty()) {
      request.headers.push_back(pike::HttpHeader{
          .name = std::string{kSessionHeader}, .value = session_id});
    }
    if (with_protocol_version) {
      request.headers.push_back(
          pike::HttpHeader{.name = std::string{kProtocolVersionHeader},
                           .value = std::string{kProtocolVersion}});
    }
    if (!authorization_header.empty()) {
      request.headers.push_back(pike::HttpHeader{
          .name = "Authorization", .value = std::string{authorization_header}});
    }
    request.body = std::string{body};
    request.connect_timeout = timeout;
    request.total_timeout = timeout;

    auto started = transport.Start(
        std::move(request),
        {.on_headers =
             [&exchange](long, std::span<const pike::HttpHeader> headers) {
               exchange.headers.assign(headers.begin(), headers.end());
             },
         .on_body =
             [&exchange,
              max_bytes = config.max_response_bytes](std::string_view chunk) {
               if (exchange.truncated) {
                 return;
               }
               const std::size_t remaining =
                   exchange.body.size() < max_bytes
                       ? max_bytes - exchange.body.size()
                       : 0;
               if (chunk.size() > remaining) {
                 exchange.truncated = true;
                 exchange.body.append(chunk.substr(0, remaining));
                 return;
               }
               exchange.body.append(chunk);
             },
         .on_complete =
             [&exchange](pike::OpId, const pike::HttpTransferResult& result) {
               exchange.status = result.http_status;
               if (result.error.code != pike::ErrorCode::kUnknown) {
                 exchange.error = result.error;
               }
               exchange.done = true;
             }});
    if (!started.has_value()) {
      return std::unexpected(started.error());
    }
    const pike::OpId op = *started;
    const pike::Status pumped = loop.RunUntil(
        op, pike::EventLoop::Now() + timeout + std::chrono::seconds{1});
    if (!exchange.done) {
      (void)transport.Cancel(op);
      if (!pumped.has_value() &&
          pumped.error().code != pike::ErrorCode::kTimeout) {
        return std::unexpected(pumped.error());
      }
      return Fail(pike::ErrorCode::kTimeout,
                  "MCP server '" + config.name + "' did not respond in time");
    }
    if (exchange.error.code != pike::ErrorCode::kUnknown) {
      return std::unexpected(exchange.error);
    }
    return exchange;
  }

  // Decodes one HTTP response body into the JSON-RPC frame that answers
  // request `id`: the terminal frame of an SSE stream or the whole body of an
  // application/json reply.
  [[nodiscard]] McpResult<McpIncoming> DecodeReply(const HttpResponse& response,
                                                   std::int64_t request_id,
                                                   std::string_view method) {
    if (response.status == 202) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "server accepted '" + std::string{method} +
                         "' with HTTP 202 but returned no JSON-RPC response"));
    }
    if (response.status < 200 || response.status >= 300) {
      McpProtocolError error = peer.Error(
          McpErrorKind::kHttpError,
          "MCP request '" + std::string{method} + "' returned HTTP " +
              std::to_string(response.status) +
              (response.body.empty() ? "" : ": " + BodySnippet(response.body)));
      error.http_status = response.status;
      return std::unexpected(std::move(error));
    }
    if (response.truncated) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "MCP response exceeded " +
                         std::to_string(config.max_response_bytes) + " bytes"));
    }

    std::optional<McpIncoming> matched{};
    if (IsEventStream(response.headers)) {
      const std::string expected_id = std::to_string(request_id);
      pike::ai::SseParser parser([&matched, &expected_id](
                                     const pike::ai::SseParser::Event& event) {
        if (matched.has_value() || event.data.empty()) {
          return;
        }
        auto frame = DecodeMcpFrame(event.data);
        if (!frame.has_value()) {
          return;
        }
        if (frame->kind != McpIncoming::Kind::kResponse ||
            frame->id_kind == McpIdKind::kNone || frame->id != expected_id) {
          return;
        }
        matched = std::move(*frame);
      });
      parser.Feed(response.body);
      parser.Complete();
    } else {
      auto frame = DecodeMcpFrame(response.body);
      if (!frame.has_value()) {
        return std::unexpected(peer.RejectIncoming(std::move(frame.error())));
      }
      matched = std::move(*frame);
    }

    if (!matched.has_value()) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "MCP response to '" + std::string{method} +
                         "' contained no matching JSON-RPC response"));
    }
    if (matched->kind != McpIncoming::Kind::kResponse) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "MCP '" + std::string{method} +
                         "' reply is not a JSON-RPC response"));
    }
    return peer.MatchResponse(request_id, std::move(*matched));
  }

  // ---- lifecycle ----

  void DeleteSession() {
    if (session_id.empty()) {
      return;
    }
    pike::HttpRequest request;
    request.method = "DELETE";
    request.url = config.url;
    request.headers.push_back(pike::HttpHeader{
        .name = std::string{kSessionHeader}, .value = session_id});
    request.headers.push_back(
        pike::HttpHeader{.name = std::string{kProtocolVersionHeader},
                         .value = std::string{kProtocolVersion}});
    if (oauth_session != nullptr) {
      if (std::string auth = oauth_session->CurrentBearerHeader();
          !auth.empty()) {
        request.headers.push_back(pike::HttpHeader{.name = "Authorization",
                                                   .value = std::move(auth)});
      }
    }
    const std::chrono::milliseconds timeout =
        std::min(config.request_timeout, std::chrono::milliseconds{5000});
    request.connect_timeout = timeout;
    request.total_timeout = timeout;
    bool done = false;
    auto started = transport.Start(
        std::move(request),
        {.on_complete = [&done](pike::OpId, const pike::HttpTransferResult&) {
          done = true;
        }});
    if (!started.has_value()) {
      return;
    }
    const pike::OpId op = *started;
    if (!loop.RunUntil(
                 op, pike::EventLoop::Now() + timeout + std::chrono::seconds{1})
             .has_value() &&
        !done) {
      (void)transport.Cancel(op);
    }
  }

  // A failed Start leaves the client unusable: the session is deleted best
  // effort and every later call replays the recorded failure.
  void FailClient(McpProtocolError error) {
    if (!session_id.empty()) {
      DeleteSession();  // Best-effort: never leave a server session dangling.
    }
    peer.Fail(std::move(error));
    initialized = false;
    session_id.clear();
  }

  [[nodiscard]] McpResult<void> Start(McpHttpServerConfig server_config) {
    if (peer.Running()) {
      return std::unexpected(peer.Error(McpErrorKind::kProtocolError,
                                        "MCP client is already started"));
    }
    if (!IsPortableMcpServerName(server_config.name)) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "MCP server name '" + server_config.name +
                         "' must match [A-Za-z0-9_-]{1,64}"));
    }
    if (server_config.url.empty() ||
        (!server_config.url.starts_with("http://") &&
         !server_config.url.starts_with("https://"))) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "MCP HTTP server '" + server_config.name +
                         "' needs an http:// or https:// url"));
    }
    auto valid_timeouts = ValidateMcpTimeouts(server_config.initialize_timeout,
                                              server_config.request_timeout);
    if (!valid_timeouts.has_value()) {
      return std::unexpected(std::move(valid_timeouts.error()));
    }
    if (server_config.max_response_bytes == 0) {
      return std::unexpected(peer.Error(McpErrorKind::kProtocolError,
                                        "max_response_bytes must be positive"));
    }

    config = std::move(server_config);
    // Fresh conversation state for this server; the HTTP transport's kTolerate
    // policy: a broken reply fails only its exchange (see McpViolationPolicy).
    peer = McpPeer{config.name, McpViolationPolicy::kTolerate};
    session_id.clear();
    oauth_session.reset();
    initialized = false;

    if (config.oauth.has_value()) {
      auto opened =
          McpOAuthSession::Open(loop, config.name, config.url, *config.oauth,
                                config.credential_store_path, presenter);
      if (!opened.has_value()) {
        return std::unexpected(std::move(opened.error()));
      }
      oauth_session = std::move(*opened);
    }

    const McpExchange exchange = MakeExchange();
    const McpNotify notify = MakeNotify();
    auto handshake =
        peer.InitializeHandshake(exchange, notify, config.initialize_timeout);
    if (!handshake.has_value()) {
      McpProtocolError error = std::move(handshake.error());
      FailClient(error);
      return std::unexpected(std::move(error));
    }
    peer.MarkRunning();

    auto discovered = peer.DiscoverTools(exchange, config.request_timeout);
    if (!discovered.has_value()) {
      McpProtocolError error = std::move(discovered.error());
      FailClient(error);
      return std::unexpected(std::move(error));
    }
    return {};
  }

  void Stop() {
    if (!session_id.empty()) {
      DeleteSession();
    }
    session_id.clear();
    peer.MarkEnded();
    initialized = false;
  }

  pike::EventLoop& loop;
  pike::ai::HttpTransport& transport;
  McpOAuthSession::AuthorizationPresenter presenter;
  McpHttpServerConfig config{};
  McpPeer peer{"", McpViolationPolicy::kTolerate};
  std::unique_ptr<McpOAuthSession> oauth_session{};
  // Mcp-Session-Id the server issued at initialize; empty while unset.
  std::string session_id{};
  // Set once the initialize exchange established the session: the
  // MCP-Protocol-Version header rides on every later request.
  bool initialized{false};
};

McpHttpClient::McpHttpClient(
    pike::EventLoop& loop, pike::ai::HttpTransport& transport,
    McpOAuthSession::AuthorizationPresenter authorization_presenter)
    : impl_(std::make_unique<Impl>(loop, transport,
                                   std::move(authorization_presenter))) {}

McpHttpClient::~McpHttpClient() {
  if (impl_ != nullptr) {
    impl_->Stop();
  }
}

McpResult<void> McpHttpClient::Start(McpHttpServerConfig config) {
  return impl_->Start(std::move(config));
}

bool McpHttpClient::Running() const noexcept { return impl_->peer.Running(); }

const std::string& McpHttpClient::ServerName() const noexcept {
  return impl_->peer.ServerName();
}

const McpServerInfo& McpHttpClient::Info() const noexcept {
  return impl_->peer.Info();
}

const std::vector<McpToolDescriptor>& McpHttpClient::Tools() const noexcept {
  return impl_->peer.Tools();
}

const std::string& McpHttpClient::SessionId() const noexcept {
  return impl_->session_id;
}

McpResult<McpCallResult> McpHttpClient::CallTool(
    std::string_view tool_name, std::string_view arguments_json,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const McpExchange exchange = impl.MakeExchange();
  return impl.peer.CallTool(tool_name, arguments_json,
                            timeout.value_or(impl.config.request_timeout),
                            exchange);
}

void McpHttpClient::Stop() { impl_->Stop(); }

}  // namespace pike::tools
