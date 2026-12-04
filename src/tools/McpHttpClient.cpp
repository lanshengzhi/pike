#include "McpTransports.hpp"

#include "pike/support/SseParser.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::string_view kProtocolVersionHeader = "MCP-Protocol-Version";
constexpr std::string_view kSessionHeader = "Mcp-Session-Id";
constexpr std::size_t kHardMaxHttpResponseBytes = std::size_t{32} << 20;

std::string HeaderValue(std::span<const pike::HttpHeader> headers,
                        std::string_view name) {
  const auto found = pike::FindHttpHeader(headers, name);
  return found.has_value() ? std::string{*found} : std::string{};
}

bool IsEventStream(std::span<const pike::HttpHeader> headers) {
  const auto ct = pike::FindHttpHeader(headers, "content-type");
  return ct.has_value() &&
         ct->find("text/event-stream") != std::string_view::npos;
}

std::string BodySnippet(std::string_view body) {
  constexpr std::size_t kLimit = 512;
  return body.size() <= kLimit ? std::string{body}
                               : (std::string{body.substr(0, kLimit)} + "...");
}

McpProtocolError CancelledError() {
  return {.kind = McpErrorKind::kCancelled, .message = "Operation aborted"};
}

}  // namespace

McpHttpClient::McpHttpClient(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpOAuthSession::AuthorizationPresenter authorization_presenter)
    : loop_(loop),
      transport_(transport),
      presenter_(std::move(authorization_presenter)) {}

McpHttpClient::~McpHttpClient() {
  Stop();
  lifetime_.Invalidate();
}

McpProtocolError McpHttpClient::MapTransportError(
    const pike::Error& error) const {
  McpErrorKind kind = McpErrorKind::kProtocolError;
  if (error.code == pike::ErrorCode::kCancelled) {
    kind = McpErrorKind::kCancelled;
  } else if (error.code == pike::ErrorCode::kTimeout) {
    kind = McpErrorKind::kTimeout;
  } else if (error.code == pike::ErrorCode::kNetworkError ||
             error.code == pike::ErrorCode::kIoError) {
    kind = McpErrorKind::kTransportClosed;
  }
  return peer_.Error(kind, error.message);
}

std::vector<pike::HttpHeader> McpHttpClient::BuildHeaders(
    bool is_post, bool with_session, bool with_protocol_version,
    std::string_view auth_header) const {
  std::vector<pike::HttpHeader> headers;
  headers.reserve(6 + config_.headers.size());
  for (const auto& [name, value] : config_.headers) {
    if (name.empty()) continue;
    if ((is_post && (pike::EqualsIgnoreCaseAscii(name, "Content-Type") ||
                     pike::EqualsIgnoreCaseAscii(name, "Accept"))) ||
        pike::EqualsIgnoreCaseAscii(name, kSessionHeader) ||
        pike::EqualsIgnoreCaseAscii(name, kProtocolVersionHeader) ||
        (!auth_header.empty() &&
         pike::EqualsIgnoreCaseAscii(name, "Authorization"))) {
      continue;
    }
    headers.push_back({.name = name, .value = value});
  }
  if (is_post) {
    headers.push_back({.name = "Content-Type", .value = "application/json"});
    headers.push_back(
        {.name = "Accept", .value = "application/json, text/event-stream"});
  }
  if (with_session && !session_id_.empty()) {
    headers.push_back(
        {.name = std::string{kSessionHeader}, .value = session_id_});
  }
  if (with_protocol_version) {
    headers.push_back({.name = std::string{kProtocolVersionHeader},
                       .value = std::string{kMcpProtocolVersion}});
  }
  if (!auth_header.empty()) {
    headers.push_back(
        {.name = "Authorization", .value = std::string{auth_header}});
  }
  return headers;
}

pike::AsyncOp McpHttpClient::StartRawPost(
    std::string_view body, std::chrono::milliseconds timeout, bool with_session,
    bool with_protocol_version, std::string_view auth,
    std::move_only_function<void(Result<pike::HttpResponse>)> on_complete) {
  pike::HttpRequest req{
      .method = "POST",
      .url = config_.url,
      .headers = BuildHeaders(true, with_session, with_protocol_version, auth),
      .body = std::string{body},
      .connect_timeout = timeout,
      .total_timeout = timeout,
  };
  const std::size_t max_bytes = std::min<std::size_t>(
      config_.max_response_bytes, kHardMaxHttpResponseBytes);
  auto holder = std::make_shared<
      std::move_only_function<void(Result<pike::HttpResponse>)>>(
      std::move(on_complete));
  auto started = transport_.StartBuffered(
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
  const auto weak = lifetime_.Weak();
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [weak, op]() {
            if (McpHttpClient* s = weak.Get()) (void)s->transport_.Cancel(op);
          },
  };
}

pike::Task<McpResult<pike::HttpResponse>> McpHttpClient::PostWithAuthRetry(
    pike::WeakHandle<McpHttpClient> owner, std::string body,
    std::chrono::milliseconds timeout, bool with_session,
    bool with_protocol_version) {
  bool auth_retried = false;
  for (;;) {
    McpHttpClient* self = owner.Get();
    if (self == nullptr) co_return std::unexpected(CancelledError());
    std::string auth;
    if (self->oauth_session_ != nullptr) {
      auto header = co_await pike::AwaitAsyncOp<McpResult<std::string>>(
          [self](McpOAuthSession::BearerCallback cb) {
            return self->oauth_session_->StartPrepareBearerHeader(
                std::move(cb));
          });
      self = owner.Get();
      if (self == nullptr) co_return std::unexpected(CancelledError());
      if (!header.has_value()) {
        co_return std::unexpected(std::move(header.error()));
      }
      auth = std::move(*header);
    }
    auto resp = co_await pike::AwaitAsyncOp<Result<pike::HttpResponse>>(
        [self, &body, timeout, with_session, with_protocol_version,
         &auth](auto cb) {
          return self->StartRawPost(body, timeout, with_session,
                                    with_protocol_version, auth, std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(CancelledError());
    if (!resp.has_value()) {
      co_return std::unexpected(self->MapTransportError(resp.error()));
    }
    if (resp->http_status != 401 && resp->http_status != 403) {
      co_return std::move(*resp);
    }
    if (self->oauth_session_ == nullptr) {
      co_return std::unexpected(self->peer_.Error(
          McpErrorKind::kAuthRequired,
          "MCP server requires OAuth authorization but no OAuth endpoints "
          "are configured"));
    }
    if (auth_retried) {
      co_return std::unexpected(self->oauth_session_->AuthRequiredError(
          "MCP server rejected the access token after re-authentication"));
    }
    auth_retried = true;
    auto rec = co_await pike::AwaitAsyncOp<McpResult<void>>(
        [self](McpOAuthSession::RecoverCallback cb) {
          return self->oauth_session_->StartRecoverFromUnauthorized(
              std::move(cb));
        });
    if (!rec.has_value()) co_return std::unexpected(std::move(rec.error()));
  }
}

McpResult<McpIncoming> McpHttpClient::DecodeReply(
    const pike::HttpResponse& response, std::int64_t request_id,
    std::string_view method) {
  if (response.http_status == 202) {
    return std::unexpected(
        peer_.Error(McpErrorKind::kProtocolError,
                    "server accepted '" + std::string{method} +
                        "' with HTTP 202 but returned no JSON-RPC response"));
  }
  if (response.http_status < 200 || response.http_status >= 300) {
    McpProtocolError err = peer_.Error(
        McpErrorKind::kHttpError,
        "MCP request '" + std::string{method} + "' returned HTTP " +
            std::to_string(response.http_status) +
            (response.body.empty() ? "" : ": " + BodySnippet(response.body)));
    err.http_status = response.http_status;
    return std::unexpected(std::move(err));
  }
  const std::size_t max_bytes = std::min<std::size_t>(
      config_.max_response_bytes, kHardMaxHttpResponseBytes);
  if (response.truncated || response.body.size() > max_bytes) {
    return std::unexpected(peer_.Error(
        McpErrorKind::kProtocolError,
        "MCP response exceeded " + std::to_string(max_bytes) + " bytes"));
  }
  std::optional<McpIncoming> matched;
  if (IsEventStream(response.headers)) {
    const std::string expected_id = std::to_string(request_id);
    pike::SseParser parser{
        [&](const pike::SseParser::Event& ev) {
          if (matched.has_value() || ev.data.empty()) return;
          auto f = DecodeMcpFrame(ev.data);
          if (f.has_value() && f->kind == McpIncoming::Kind::kResponse &&
              f->id_kind != McpIdKind::kNone && f->id == expected_id) {
            matched = std::move(*f);
          }
        },
        max_bytes};
    if ((!parser.Feed(response.body) || !parser.Complete()) &&
        !matched.has_value()) {
      return std::unexpected(peer_.Error(
          McpErrorKind::kProtocolError,
          "MCP SSE event exceeded " + std::to_string(max_bytes) + " bytes"));
    }
  } else {
    auto frame = DecodeMcpFrame(response.body);
    if (!frame.has_value()) {
      return std::unexpected(peer_.RejectIncoming(std::move(frame.error())));
    }
    matched = std::move(*frame);
  }
  if (!matched.has_value()) {
    return std::unexpected(
        peer_.Error(McpErrorKind::kProtocolError,
                    "MCP response to '" + std::string{method} +
                        "' contained no matching JSON-RPC response"));
  }
  if (matched->kind != McpIncoming::Kind::kResponse) {
    return std::unexpected(peer_.Error(
        McpErrorKind::kProtocolError,
        "MCP '" + std::string{method} + "' reply is not a JSON-RPC response"));
  }
  return peer_.MatchResponse(request_id, std::move(*matched));
}

pike::Task<McpResult<McpIncoming>> McpHttpClient::RunExchange(
    pike::WeakHandle<McpHttpClient> owner, std::int64_t id, bool is_init,
    std::string method, std::string frame, std::chrono::milliseconds timeout) {
  bool session_retried = false;
  for (;;) {
    McpHttpClient* self = owner.Get();
    if (self == nullptr) co_return std::unexpected(CancelledError());
    auto resp = co_await PostWithAuthRetry(owner, frame, timeout, !is_init,
                                           self->initialized_);
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(CancelledError());
    if (!resp.has_value()) co_return std::unexpected(std::move(resp.error()));
    if (resp->http_status == 404 && !self->session_id_.empty() && !is_init &&
        !session_retried) {
      session_retried = true;
      self->session_id_.clear();
      self->initialized_ = false;
      auto reinit = co_await McpPeer::InitializeHandshake(
          self->peer_.Weak(), self->MakeExchange(), self->MakeNotify(),
          self->config_.initialize_timeout);
      if (!reinit.has_value()) {
        co_return std::unexpected(std::move(reinit.error()));
      }
      continue;
    }
    auto decoded = self->DecodeReply(*resp, id, method);
    if (!decoded.has_value()) {
      co_return std::unexpected(std::move(decoded.error()));
    }
    if (is_init) {
      self->session_id_ = HeaderValue(resp->headers, kSessionHeader);
      self->initialized_ = true;
    }
    co_return std::move(*decoded);
  }
}

McpExchange McpHttpClient::MakeExchange() {
  return [this](std::int64_t id, McpRequestKind kind, std::string_view method,
                std::string_view frame, std::chrono::milliseconds timeout,
                McpExchangeCallback on_complete) {
    const auto weak = lifetime_.Weak();
    return detail::LaunchCancelableTask<McpResult<McpIncoming>>(
        loop_,
        RunExchange(weak, id, kind == McpRequestKind::kInitialize,
                    std::string{method}, std::string{frame}, timeout),
        std::move(on_complete),
        [weak]() -> std::optional<McpResult<McpIncoming>> {
          McpHttpClient* s = weak.Get();
          if (s == nullptr) return std::nullopt;
          return McpResult<McpIncoming>{std::unexpected(
              s->peer_.Error(McpErrorKind::kCancelled, "Operation aborted"))};
        });
  };
}

pike::Task<McpResult<void>> McpHttpClient::RunNotify(
    pike::WeakHandle<McpHttpClient> owner, std::string frame) {
  McpHttpClient* self = owner.Get();
  if (self == nullptr) co_return McpResult<void>{};
  auto resp = co_await PostWithAuthRetry(
      owner, std::move(frame), self->config_.request_timeout, true, true);
  self = owner.Get();
  if (self == nullptr) co_return McpResult<void>{};
  if (!resp.has_value()) co_return std::unexpected(std::move(resp.error()));
  if (resp->http_status == 200 || resp->http_status == 202 ||
      resp->http_status == 204) {
    co_return McpResult<void>{};
  }
  McpProtocolError err = self->peer_.Error(
      McpErrorKind::kHttpError,
      "notifications/initialized returned HTTP " +
          std::to_string(resp->http_status) +
          (resp->body.empty() ? "" : ": " + BodySnippet(resp->body)));
  err.http_status = resp->http_status;
  co_return std::unexpected(std::move(err));
}

McpNotify McpHttpClient::MakeNotify() {
  return [this](std::string_view frame, McpNotifyCallback on_complete) {
    const auto weak = lifetime_.Weak();
    return detail::LaunchCancelableTask<McpResult<void>>(
        loop_, RunNotify(weak, std::string{frame}), std::move(on_complete),
        [weak]() -> std::optional<McpResult<void>> {
          McpHttpClient* s = weak.Get();
          if (s == nullptr) return std::nullopt;
          return McpResult<void>{std::unexpected(
              s->peer_.Error(McpErrorKind::kCancelled, "Operation aborted"))};
        });
  };
}

void McpHttpClient::DeleteSession() {
  if (session_id_.empty()) return;
  const std::string auth =
      oauth_session_ != nullptr ? oauth_session_->CurrentBearerHeader() : "";
  const auto timeout =
      std::min(config_.request_timeout, std::chrono::milliseconds{5000});
  pike::HttpRequest req{
      .method = "DELETE",
      .url = config_.url,
      .headers = BuildHeaders(false, true, true, auth),
      .connect_timeout = timeout,
      .total_timeout = timeout,
  };
  (void)transport_.Start(std::move(req), {});
}

void McpHttpClient::FailClient(McpProtocolError error) {
  if (!session_id_.empty()) DeleteSession();
  peer_.Fail(std::move(error));
  initialized_ = false;
  session_id_.clear();
}

pike::Task<McpResult<void>> McpHttpClient::RunStart(
    pike::WeakHandle<McpHttpClient> owner) {
  McpHttpClient* self = owner.Get();
  if (self == nullptr) co_return McpResult<void>{};
  if (self->config_.oauth.has_value()) {
    auto opened = co_await pike::AwaitAsyncOp<
        McpResult<std::unique_ptr<McpOAuthSession>>>(
        [self](McpOAuthSession::OpenCallback cb) {
          return McpOAuthSession::StartOpen(
              self->loop_, self->config_.name, self->config_.url,
              *self->config_.oauth, std::move(cb),
              self->config_.credential_store_path, self->presenter_);
        });
    self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    if (!opened.has_value()) {
      co_return std::unexpected(std::move(opened.error()));
    }
    self->oauth_session_ = std::move(*opened);
  }
  auto res = co_await McpPeer::InitializeAndDiscover(
      self->peer_.Weak(), self->MakeExchange(), self->MakeNotify(),
      self->config_.initialize_timeout, self->config_.request_timeout);
  self = owner.Get();
  if (self == nullptr) co_return McpResult<void>{};
  if (!res.has_value()) {
    McpProtocolError err = std::move(res.error());
    self->FailClient(err);
    co_return std::unexpected(std::move(err));
  }
  co_return McpResult<void>{};
}

pike::AsyncOp McpHttpClient::Start(McpHttpServerConfig cfg,
                                   StartCallback on_complete) {
  auto fail_now = [&](McpProtocolError err) {
    return detail::CompleteNow<McpResult<void>>(
        loop_, on_complete, std::unexpected(std::move(err)));
  };
  if (peer_.Running()) {
    return fail_now(peer_.Error(McpErrorKind::kProtocolError,
                                "MCP client is already started"));
  }
  if (!IsPortableMcpServerName(cfg.name)) {
    return fail_now(peer_.Error(
        McpErrorKind::kProtocolError,
        "MCP server name '" + cfg.name + "' must match [A-Za-z0-9_-]{1,64}"));
  }
  if (cfg.url.empty() ||
      (!cfg.url.starts_with("http://") && !cfg.url.starts_with("https://"))) {
    return fail_now(peer_.Error(
        McpErrorKind::kProtocolError,
        "MCP HTTP server '" + cfg.name + "' needs an http:// or https:// url"));
  }
  if (auto v = ValidateMcpTimeouts(cfg.initialize_timeout, cfg.request_timeout);
      !v.has_value()) {
    return fail_now(std::move(v.error()));
  }
  if (cfg.max_response_bytes == 0) {
    return fail_now(peer_.Error(McpErrorKind::kProtocolError,
                                "max_response_bytes must be positive"));
  }
  config_ = std::move(cfg);
  peer_.Reset(config_.name, McpViolationPolicy::kTolerate);
  session_id_.clear();
  oauth_session_.reset();
  initialized_ = false;

  const auto weak = lifetime_.Weak();
  return detail::LaunchCancelableTask<McpResult<void>>(
      loop_, RunStart(weak), std::move(on_complete),
      [weak]() -> std::optional<McpResult<void>> {
        McpHttpClient* s = weak.Get();
        if (s == nullptr) return std::nullopt;
        McpProtocolError err =
            s->peer_.Error(McpErrorKind::kCancelled, "Operation aborted");
        s->FailClient(err);
        return McpResult<void>{std::unexpected(std::move(err))};
      });
}

void McpHttpClient::Stop() {
  if (!session_id_.empty()) DeleteSession();
  session_id_.clear();
  peer_.MarkEnded();
  initialized_ = false;
}

}  // namespace pike::tools
