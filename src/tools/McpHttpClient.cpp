#include "pike/tools/McpHttpClient.hpp"

#include "pike/ai/SseParser.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::string_view kInitializeParams =
    R"({"protocolVersion":"2025-06-18","capabilities":{"roots":{"listChanged":true}},"clientInfo":{"name":"pike","version":"0.1.0"}})";
constexpr std::string_view kProtocolVersionHeader = "MCP-Protocol-Version";
constexpr std::string_view kSessionHeader = "Mcp-Session-Id";
constexpr std::string_view kProtocolVersion = "2025-06-18";

bool IsPortableServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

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

void AppendEscapedJsonString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

}  // namespace

struct McpHttpClient::Impl {
  struct HttpResponse {
    long status{0};
    std::vector<pike::HttpHeader> headers{};
    std::string body{};
    bool truncated{false};
    bool done{false};
    pike::Error error{};
  };

  struct RpcReply {
    McpIncoming frame{};
    std::vector<pike::HttpHeader> headers{};
  };

  Impl(pike::EventLoop& loop_ref, pike::ai::HttpTransport& transport_ref,
       McpOAuthClient::AuthorizationPresenter authorization_presenter)
      : loop(loop_ref),
        transport(transport_ref),
        presenter(std::move(authorization_presenter)) {}

  [[nodiscard]] McpProtocolError Error(McpErrorKind kind,
                                       std::string message) const {
    McpProtocolError error{.kind = kind, .server = config.name};
    error.message = std::move(message);
    return error;
  }

  [[nodiscard]] McpProtocolError AuthRequired(std::string message) const {
    McpProtocolError error{.kind = McpErrorKind::kAuthRequired,
                           .server = config.name};
    error.message = std::move(message);
    if (config.oauth.has_value() &&
        !config.oauth->authorization_endpoint.empty()) {
      error.authorization_url = config.oauth->authorization_endpoint;
      error.message += " Re-authenticate at " + error.authorization_url;
    }
    return error;
  }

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
    return Error(kind, error.message);
  }

  [[nodiscard]] McpProtocolError MapTokenError(
      const pike::Error& error) const {
    McpErrorKind kind = McpErrorKind::kProtocolError;
    if (error.code == pike::ErrorCode::kTimeout) {
      kind = McpErrorKind::kTimeout;
    } else if (error.code == pike::ErrorCode::kNetworkError) {
      kind = McpErrorKind::kTransportClosed;
    } else if (error.code == pike::ErrorCode::kRateLimited ||
               error.code == pike::ErrorCode::kUpstreamServerError ||
               error.code == pike::ErrorCode::kUpstreamBadRequest) {
      kind = McpErrorKind::kHttpError;
    }
    McpProtocolError mapped = Error(kind, error.message);
    mapped.http_status = static_cast<long>(error.sys_or_http_code);
    return mapped;
  }

  [[nodiscard]] Result<HttpResponse> Post(
      std::string_view body, std::chrono::milliseconds timeout,
      bool with_session, bool with_protocol_version, bool with_auth) {
    HttpResponse exchange;
    pike::HttpRequest request;
    request.method = "POST";
    request.url = config.url;
    request.headers.reserve(6);
    request.headers.push_back(pike::HttpHeader{.name = "Content-Type",
                                               .value = "application/json"});
    request.headers.push_back(
        pike::HttpHeader{.name = "Accept",
                         .value = "application/json, text/event-stream"});
    if (with_session && !session_id.empty()) {
      request.headers.push_back(
          pike::HttpHeader{.name = std::string{kSessionHeader},
                           .value = session_id});
    }
    if (with_protocol_version) {
      request.headers.push_back(
          pike::HttpHeader{.name = std::string{kProtocolVersionHeader},
                           .value = std::string{kProtocolVersion}});
    }
    if (with_auth && credential.has_value() &&
        !credential->access_token.empty()) {
      request.headers.push_back(
          pike::HttpHeader{.name = "Authorization",
                           .value = "Bearer " + credential->access_token});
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
             [&exchange, max_bytes = config.max_response_bytes](
                 std::string_view chunk) {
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

  [[nodiscard]] McpResult<void> SaveTokens(const McpOAuthTokens& tokens,
                                           std::string previous_refresh) {
    McpCredential updated;
    updated.server_url = config.url;
    updated.access_token = tokens.access_token;
    updated.refresh_token = tokens.refresh_token.empty()
                                ? std::move(previous_refresh)
                                : tokens.refresh_token;
    updated.token_type =
        tokens.token_type.empty() ? "Bearer" : tokens.token_type;
    updated.scope = tokens.scope;
    updated.expires_at_unix_ms = tokens.expires_at_unix_ms;
    if (config.oauth.has_value()) {
      updated.client_id = config.oauth->client_id;
    }
    if (credentials.has_value()) {
      const pike::Status saved = credentials->Save(updated);
      if (!saved.has_value()) {
        return std::unexpected(
            Error(McpErrorKind::kProtocolError,
                  "cannot persist MCP credentials: " +
                      saved.error().message));
      }
    }
    credential = std::move(updated);
    return {};
  }

  [[nodiscard]] McpResult<void> RefreshCredential() {
    if (oauth == nullptr || !credential.has_value()) {
      return std::unexpected(
          AuthRequired("no refreshable MCP credential is stored"));
    }
    if (credential->refresh_token.empty()) {
      return std::unexpected(AuthRequired(
          "the stored MCP credential has no refresh token"));
    }
    const std::string previous_refresh = credential->refresh_token;
    auto tokens = oauth->Refresh(previous_refresh, config.url);
    if (!tokens.has_value()) {
      const pike::Error& error = tokens.error();
      if (error.code == pike::ErrorCode::kAuthError ||
          error.code == pike::ErrorCode::kUpstreamBadRequest) {
        return std::unexpected(AuthRequired(
            "automatic MCP token refresh failed: " + error.message));
      }
      return std::unexpected(MapTokenError(error));
    }
    return SaveTokens(*tokens, previous_refresh);
  }

  [[nodiscard]] McpResult<void> RecoverAuthorization() {
    if (oauth == nullptr) {
      return std::unexpected(AuthRequired(
          "MCP server requires OAuth authorization but no OAuth endpoints "
          "are configured"));
    }
    if (credential.has_value() && !credential->refresh_token.empty()) {
      return RefreshCredential();
    }
    if (authorized_once) {
      return std::unexpected(AuthRequired(
          "stored MCP credentials were rejected and no refresh token is "
          "available"));
    }
    auto tokens = oauth->Authorize(config.url);
    if (!tokens.has_value()) {
      const pike::Error& error = tokens.error();
      if (error.code == pike::ErrorCode::kAuthError ||
          error.code == pike::ErrorCode::kUpstreamBadRequest) {
        return std::unexpected(AuthRequired(
            "MCP OAuth authorization failed: " + error.message));
      }
      return std::unexpected(MapTokenError(error));
    }
    authorized_once = true;
    return SaveTokens(*tokens, "");
  }

  [[nodiscard]] McpResult<McpIncoming> DecodeReply(
      const HttpResponse& response, std::string_view request_id,
      std::string_view method) const {
    if (response.status == 202) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          "server accepted '" + std::string{method} +
              "' with HTTP 202 but returned no JSON-RPC response"));
    }
    if (response.status < 200 || response.status >= 300) {
      McpProtocolError error = Error(
          McpErrorKind::kHttpError,
          "MCP request '" + std::string{method} + "' returned HTTP " +
              std::to_string(response.status) +
              (response.body.empty() ? ""
                                     : ": " + BodySnippet(response.body)));
      error.http_status = response.status;
      return std::unexpected(std::move(error));
    }
    if (response.truncated) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          std::format("MCP response exceeded {} bytes",
                      config.max_response_bytes)));
    }

    std::optional<McpIncoming> matched{};
    std::string parse_error{};
    if (IsEventStream(response.headers)) {
      pike::ai::SseParser parser(
          [&matched, &parse_error, &request_id](
              const pike::ai::SseParser::Event& event) {
            if (matched.has_value() || !parse_error.empty() ||
                event.data.empty()) {
              return;
            }
            auto frame = DecodeMcpFrame(event.data);
            if (!frame.has_value()) {
              parse_error = frame.error().message;
              return;
            }
            if (frame->kind != McpIncoming::Kind::kResponse) {
              // Notifications and server-initiated requests are advisory for
              // the synchronous request/response flow; the matching response
              // is the terminal frame of the stream.
              return;
            }
            const bool null_id = frame->id_kind == McpIdKind::kNone;
            if ((null_id && !frame->has_error) || frame->id != request_id) {
              parse_error =
                  "SSE stream carried a JSON-RPC response for a different id";
              return;
            }
            matched = std::move(*frame);
          });
      parser.Feed(response.body);
      parser.Complete();
      if (!parse_error.empty()) {
        return std::unexpected(
            Error(McpErrorKind::kProtocolError, std::move(parse_error)));
      }
    } else {
      auto frame = DecodeMcpFrame(response.body);
      if (!frame.has_value()) {
        return std::unexpected(frame.error());
      }
      matched = std::move(*frame);
    }

    if (!matched.has_value()) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          "MCP response to '" + std::string{method} +
              "' contained no matching JSON-RPC response"));
    }
    if (matched->kind != McpIncoming::Kind::kResponse) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          "MCP '" + std::string{method} +
              "' reply is not a JSON-RPC response"));
    }
    if (matched->id_kind == McpIdKind::kNone && !matched->has_error) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          "MCP '" + std::string{method} +
              "' reply has a null id and no error object"));
    }
    if (matched->id_kind != McpIdKind::kNone && matched->id != request_id) {
      return std::unexpected(
          Error(McpErrorKind::kProtocolError,
                "MCP response id '" + matched->id +
                    "' does not match the request id '" +
                    std::string{request_id} + "'"));
    }
    if (matched->has_error) {
      McpProtocolError error = Error(McpErrorKind::kRemoteError,
                                     matched->error_message);
      error.json_rpc_code = matched->error_code;
      error.json_rpc_data = std::move(matched->error_data_json);
      return std::unexpected(std::move(error));
    }
    return std::move(*matched);
  }

  [[nodiscard]] McpResult<void> SendInitializedNotification() {
    auto frame = EncodeMcpNotification("notifications/initialized");
    if (!frame.has_value()) {
      auto error = frame.error();
      error.server = config.name;
      return std::unexpected(std::move(error));
    }
    bool auth_retried = false;
    while (true) {
      auto response =
          Post(*frame, config.request_timeout, true, true, true);
      if (!response.has_value()) {
        return std::unexpected(MapTransportError(response.error()));
      }
      if (response->status == 401 || response->status == 403) {
        if (auth_retried) {
          return std::unexpected(AuthRequired(
              "MCP server rejected the access token after re-authentication"));
        }
        auto recovered = RecoverAuthorization();
        if (!recovered.has_value()) {
          return std::unexpected(recovered.error());
        }
        auth_retried = true;
        continue;
      }
      if (response->status == 200 || response->status == 202 ||
          response->status == 204) {
        return {};
      }
      McpProtocolError error =
          Error(McpErrorKind::kHttpError,
                "notifications/initialized returned HTTP " +
                    std::to_string(response->status) +
                    (response->body.empty() ? ""
                                            : ": " + BodySnippet(response->body)));
      error.http_status = response->status;
      return std::unexpected(std::move(error));
    }
  }

  [[nodiscard]] McpResult<void> InitializeHandshake() {
    auto reply = SendRequest("initialize", kInitializeParams,
                             config.initialize_timeout, true);
    if (!reply.has_value()) {
      return std::unexpected(reply.error());
    }
    auto parsed = ParseInitializeResult(reply->frame.result_json);
    if (!parsed.has_value()) {
      auto error = parsed.error();
      error.server = config.name;
      return std::unexpected(std::move(error));
    }
    info = std::move(*parsed);
    session_id = HeaderValue(reply->headers, kSessionHeader);
    initialized = true;
    return SendInitializedNotification();
  }

  [[nodiscard]] McpResult<RpcReply> SendRequest(
      std::string_view method, std::string_view params,
      std::chrono::milliseconds timeout, bool is_initialize) {
    if (failed) {
      return std::unexpected(
          Error(McpErrorKind::kTransportClosed, "client already failed"));
    }
    if (!running && !is_initialize) {
      return std::unexpected(
          Error(McpErrorKind::kTransportClosed, "server is not running"));
    }
    auto frame = EncodeMcpRequest(next_id, method, params);
    if (!frame.has_value()) {
      auto error = frame.error();
      error.server = config.name;
      return std::unexpected(std::move(error));
    }
    const std::string request_id = std::to_string(next_id);
    ++next_id;

    bool auth_retried = false;
    bool session_retried = false;
    while (true) {
      if (oauth != nullptr && credential.has_value() &&
          !credential->access_token.empty() &&
          McpCredentialStore::IsExpired(*credential,
                                        McpCredentialStore::NowUnixMillis())) {
        auto refreshed = RefreshCredential();
        if (!refreshed.has_value()) {
          return std::unexpected(refreshed.error());
        }
      }
      auto response = Post(*frame, timeout, !is_initialize, initialized, true);
      if (!response.has_value()) {
        return std::unexpected(MapTransportError(response.error()));
      }
      if (response->status == 401 || response->status == 403) {
        if (auth_retried) {
          return std::unexpected(AuthRequired(
              "MCP server rejected the access token after re-authentication"));
        }
        auto recovered = RecoverAuthorization();
        if (!recovered.has_value()) {
          return std::unexpected(recovered.error());
        }
        auth_retried = true;
        continue;
      }
      if (response->status == 404 && !session_id.empty() && !is_initialize &&
          !session_retried) {
        session_id.clear();
        initialized = false;
        auto reinitialized = InitializeHandshake();
        if (!reinitialized.has_value()) {
          return std::unexpected(reinitialized.error());
        }
        session_retried = true;
        continue;
      }
      auto decoded = DecodeReply(*response, request_id, method);
      if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
      }
      return RpcReply{.frame = std::move(*decoded),
                      .headers = std::move(response->headers)};
    }
  }

  void DeleteSession() {
    if (session_id.empty()) {
      return;
    }
    pike::HttpRequest request;
    request.method = "DELETE";
    request.url = config.url;
    request.headers.push_back(
        pike::HttpHeader{.name = std::string{kSessionHeader},
                         .value = session_id});
    request.headers.push_back(
        pike::HttpHeader{.name = std::string{kProtocolVersionHeader},
                         .value = std::string{kProtocolVersion}});
    if (credential.has_value() && !credential->access_token.empty()) {
      request.headers.push_back(
          pike::HttpHeader{.name = "Authorization",
                           .value = "Bearer " + credential->access_token});
    }
    const std::chrono::milliseconds timeout =
        std::min(config.request_timeout, std::chrono::milliseconds{5000});
    request.connect_timeout = timeout;
    request.total_timeout = timeout;
    bool done = false;
    auto started = transport.Start(
        std::move(request),
        {.on_complete =
             [&done](pike::OpId, const pike::HttpTransferResult&) {
               done = true;
             }});
    if (!started.has_value()) {
      return;
    }
    const pike::OpId op = *started;
    if (!loop.RunUntil(op, pike::EventLoop::Now() + timeout +
                                   std::chrono::seconds{1})
             .has_value() &&
        !done) {
      (void)transport.Cancel(op);
    }
  }

  void FailClient() {
    if (!session_id.empty()) {
      DeleteSession();  // Best-effort: never leave a server session dangling.
    }
    running = false;
    failed = true;
    initialized = false;
    session_id.clear();
  }

  [[nodiscard]] McpResult<void> Start(McpHttpServerConfig server_config) {
    if (running) {
      return std::unexpected(
          Error(McpErrorKind::kProtocolError, "MCP client is already started"));
    }
    if (!IsPortableServerName(server_config.name)) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          "MCP server name '" + server_config.name +
              "' must match [A-Za-z0-9_-]{1,64}"));
    }
    if (server_config.url.empty() ||
        (!server_config.url.starts_with("http://") &&
         !server_config.url.starts_with("https://"))) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          "MCP HTTP server '" + server_config.name +
              "' needs an http:// or https:// url"));
    }
    if (server_config.initialize_timeout.count() <= 0 ||
        server_config.request_timeout.count() <= 0) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError, "MCP server timeouts must be positive"));
    }
    if (server_config.max_response_bytes == 0) {
      return std::unexpected(
          Error(McpErrorKind::kProtocolError,
                "max_response_bytes must be positive"));
    }

    config = std::move(server_config);
    info = McpServerInfo{};
    tools.clear();
    session_id.clear();
    credential.reset();
    credentials.reset();
    oauth.reset();
    initialized = false;
    failed = false;
    authorized_once = false;
    next_id = 1;

    if (config.oauth.has_value()) {
      std::string path = config.credential_store_path;
      if (path.empty()) {
        auto default_path = DefaultMcpCredentialPath();
        if (!default_path.has_value()) {
          return std::unexpected(Error(McpErrorKind::kProtocolError,
                                       default_path.error().message));
        }
        path = std::move(*default_path);
      }
      auto opened = McpCredentialStore::Open(std::move(path));
      if (!opened.has_value()) {
        return std::unexpected(Error(McpErrorKind::kProtocolError,
                                     opened.error().message));
      }
      credentials.emplace(std::move(*opened));
      oauth = std::make_unique<McpOAuthClient>(loop, *config.oauth, presenter);
      auto stored = credentials->Load(config.url);
      if (!stored.has_value()) {
        return std::unexpected(
            Error(McpErrorKind::kProtocolError, stored.error().message));
      }
      credential = std::move(*stored);
      if (credential.has_value() &&
          McpCredentialStore::IsExpired(*credential,
                                        McpCredentialStore::NowUnixMillis())) {
        if (credential->refresh_token.empty()) {
          // No refresh material: start unauthenticated so the server's 401
          // drives a fresh authorization-code flow.
          credential.reset();
        } else {
          auto refreshed = RefreshCredential();
          if (!refreshed.has_value()) {
            return std::unexpected(refreshed.error());
          }
        }
      }
    }

    auto handshake = InitializeHandshake();
    if (!handshake.has_value()) {
      FailClient();
      return std::unexpected(handshake.error());
    }
    running = true;

    std::string cursor;
    for (std::size_t page = 0;; ++page) {
      if (page >= 64) {
        FailClient();
        return std::unexpected(
            Error(McpErrorKind::kProtocolError,
                  "tools/list pagination exceeded 64 pages"));
      }
      std::string params;
      if (!cursor.empty()) {
        params = R"({"cursor":)";
        AppendEscapedJsonString(params, cursor);
        params.push_back('}');
      }
      auto reply = SendRequest("tools/list", params, config.request_timeout,
                               false);
      if (!reply.has_value()) {
        FailClient();
        return std::unexpected(reply.error());
      }
      auto parsed = ParseToolsListResult(reply->frame.result_json);
      if (!parsed.has_value()) {
        auto error = parsed.error();
        error.server = config.name;
        FailClient();
        return std::unexpected(std::move(error));
      }
      for (McpToolDescriptor& tool : parsed->tools) {
        const bool duplicate =
            std::any_of(tools.begin(), tools.end(),
                        [&tool](const McpToolDescriptor& existing) {
                          return existing.name == tool.name;
                        });
        if (!duplicate) {
          tools.push_back(std::move(tool));
        }
      }
      if (parsed->next_cursor.empty()) {
        break;
      }
      cursor = std::move(parsed->next_cursor);
    }
    return {};
  }

  void Stop() {
    if (!session_id.empty()) {
      DeleteSession();
    }
    session_id.clear();
    running = false;
    failed = false;
    initialized = false;
  }

  pike::EventLoop& loop;
  pike::ai::HttpTransport& transport;
  McpOAuthClient::AuthorizationPresenter presenter;
  McpHttpServerConfig config{};
  std::optional<McpCredentialStore> credentials{};
  std::unique_ptr<McpOAuthClient> oauth{};
  std::optional<McpCredential> credential{};
  McpServerInfo info{};
  std::vector<McpToolDescriptor> tools{};
  std::string session_id{};
  std::int64_t next_id{1};
  bool running{false};
  bool failed{false};
  bool initialized{false};
  bool authorized_once{false};
};

McpHttpClient::McpHttpClient(
    pike::EventLoop& loop, pike::ai::HttpTransport& transport,
    McpOAuthClient::AuthorizationPresenter authorization_presenter)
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

bool McpHttpClient::Running() const noexcept { return impl_->running; }

const std::string& McpHttpClient::ServerName() const noexcept {
  return impl_->config.name;
}

const McpServerInfo& McpHttpClient::Info() const noexcept {
  return impl_->info;
}

const std::vector<McpToolDescriptor>& McpHttpClient::Tools() const noexcept {
  return impl_->tools;
}

const std::string& McpHttpClient::SessionId() const noexcept {
  return impl_->session_id;
}

McpResult<McpCallResult> McpHttpClient::CallTool(
    std::string_view tool_name, std::string_view arguments_json,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  if (!impl.running) {
    return std::unexpected(
        impl.Error(McpErrorKind::kTransportClosed, "server is not running"));
  }
  if (tool_name.empty()) {
    return std::unexpected(impl.Error(McpErrorKind::kProtocolError,
                                      "tool name must be non-empty"));
  }
  auto valid_arguments = ValidateMcpArguments(arguments_json);
  if (!valid_arguments.has_value()) {
    auto error = valid_arguments.error();
    error.server = impl.config.name;
    return std::unexpected(std::move(error));
  }
  std::string params = R"({"name":)";
  AppendEscapedJsonString(params, tool_name);
  params += R"(,"arguments":)";
  params += arguments_json.empty() ? "{}" : arguments_json;
  params.push_back('}');

  auto reply = impl.SendRequest(
      "tools/call", params,
      timeout.value_or(impl.config.request_timeout), false);
  if (!reply.has_value()) {
    return std::unexpected(std::move(reply.error()));
  }
  auto parsed = ParseCallToolResult(reply->frame.result_json);
  if (!parsed.has_value()) {
    auto error = parsed.error();
    error.server = impl.config.name;
    return std::unexpected(std::move(error));
  }
  return parsed;
}

void McpHttpClient::Stop() { impl_->Stop(); }

}  // namespace pike::tools
