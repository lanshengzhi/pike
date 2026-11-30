#include "McpHttpClient.hpp"

#include "McpAsync.hpp"
#include "McpPeer.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/support/LifetimeGuard.hpp"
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
constexpr std::string_view kProtocolVersion = "2025-06-18";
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

}  // namespace

struct McpHttpClient::Impl {
  Impl(pike::EventLoop& loop_ref, pike::HttpClient& transport_ref,
       McpOAuthSession::AuthorizationPresenter authorization_presenter)
      : loop(loop_ref),
        transport(transport_ref),
        presenter(std::move(authorization_presenter)) {}
  ~Impl() { lifetime.Invalidate(); }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  McpProtocolError MapTransportError(const pike::Error& error) const {
    McpErrorKind kind = McpErrorKind::kProtocolError;
    if (error.code == pike::ErrorCode::kCancelled) {
      kind = McpErrorKind::kCancelled;
    } else if (error.code == pike::ErrorCode::kTimeout) {
      kind = McpErrorKind::kTimeout;
    } else if (error.code == pike::ErrorCode::kNetworkError ||
               error.code == pike::ErrorCode::kIoError) {
      kind = McpErrorKind::kTransportClosed;
    }
    return peer.Error(kind, error.message);
  }

  std::vector<pike::HttpHeader> BuildHeaders(
      bool is_post, bool with_session, bool with_protocol_version,
      std::string_view auth_header) const {
    std::vector<pike::HttpHeader> headers;
    headers.reserve(6 + config.headers.size());
    for (const auto& [name, value] : config.headers) {
      if (name.empty()) continue;
      if ((is_post && (pike::EqualsIgnoreCaseAscii(name, "Content-Type") ||
                       pike::EqualsIgnoreCaseAscii(name, "Accept"))) ||
          pike::EqualsIgnoreCaseAscii(name, kSessionHeader) ||
          pike::EqualsIgnoreCaseAscii(name, kProtocolVersionHeader) ||
          (!auth_header.empty() &&
           pike::EqualsIgnoreCaseAscii(name, "Authorization"))) {
        continue;
      }
      headers.push_back(pike::HttpHeader{.name = name, .value = value});
    }
    if (is_post) {
      headers.push_back({.name = "Content-Type", .value = "application/json"});
      headers.push_back(
          {.name = "Accept", .value = "application/json, text/event-stream"});
    }
    if (with_session && !session_id.empty()) {
      headers.push_back(
          {.name = std::string{kSessionHeader}, .value = session_id});
    }
    if (with_protocol_version) {
      headers.push_back({.name = std::string{kProtocolVersionHeader},
                         .value = std::string{kProtocolVersion}});
    }
    if (!auth_header.empty()) {
      headers.push_back(
          {.name = "Authorization", .value = std::string{auth_header}});
    }
    return headers;
  }

  pike::AsyncOp StartRawPost(
      std::string_view body, std::chrono::milliseconds timeout,
      bool with_session, bool with_protocol_version, std::string_view auth,
      std::move_only_function<void(Result<pike::HttpResponse>)> on_complete) {
    pike::HttpRequest req;
    req.method = "POST";
    req.url = config.url;
    req.headers = BuildHeaders(true, with_session, with_protocol_version, auth);
    req.body = std::string{body};
    req.connect_timeout = timeout;
    req.total_timeout = timeout;

    const std::size_t max_bytes = std::min<std::size_t>(
        config.max_response_bytes, kHardMaxHttpResponseBytes);
    auto holder = std::make_shared<
        std::move_only_function<void(Result<pike::HttpResponse>)>>(
        std::move(on_complete));
    auto started = transport.StartBuffered(
        std::move(req), max_bytes, [holder](Result<pike::HttpResponse> resp) {
          if (auto cb = std::move(*holder)) cb(std::move(resp));
        });
    if (!started.has_value()) {
      if (auto cb = std::move(*holder))
        cb(std::unexpected(std::move(started.error())));
      return {};
    }
    const pike::OpId op = *started;
    const auto weak = lifetime.Weak();
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [weak, op]() {
              if (Impl* s = weak.Get()) (void)s->transport.Cancel(op);
            },
    };
  }

  static pike::Task<McpResult<pike::HttpResponse>> PostWithAuthRetry(
      pike::WeakHandle<Impl> owner, std::string body,
      std::chrono::milliseconds timeout, bool with_session,
      bool with_protocol_version) {
    bool auth_retried = false;
    for (;;) {
      Impl* self = owner.Get();
      if (self == nullptr) {
        co_return std::unexpected(McpProtocolError{
            .kind = McpErrorKind::kCancelled, .message = "Operation aborted"});
      }
      std::string auth;
      if (self->oauth_session != nullptr) {
        auto header = co_await detail::AwaitOp<McpResult<std::string>>(
            [self](McpOAuthSession::BearerCallback cb) {
              return self->oauth_session->StartPrepareBearerHeader(
                  std::move(cb));
            });
        if (!owner.Alive()) {
          co_return std::unexpected(
              McpProtocolError{.kind = McpErrorKind::kCancelled,
                               .message = "Operation aborted"});
        }
        if (!header.has_value()) {
          co_return std::unexpected(std::move(header.error()));
        }
        auth = std::move(*header);
      }
      self = owner.Get();
      auto resp = co_await detail::AwaitOp<Result<pike::HttpResponse>>(
          [self, &body, timeout, with_session, with_protocol_version,
           &auth](auto cb) {
            return self->StartRawPost(body, timeout, with_session,
                                      with_protocol_version, auth,
                                      std::move(cb));
          });
      self = owner.Get();
      if (self == nullptr) {
        co_return std::unexpected(McpProtocolError{
            .kind = McpErrorKind::kCancelled, .message = "Operation aborted"});
      }
      if (!resp.has_value()) {
        co_return std::unexpected(self->MapTransportError(resp.error()));
      }
      if (resp->http_status != 401 && resp->http_status != 403) {
        co_return std::move(*resp);
      }
      if (self->oauth_session == nullptr) {
        co_return std::unexpected(self->peer.Error(
            McpErrorKind::kAuthRequired,
            "MCP server requires OAuth authorization but no OAuth endpoints "
            "are configured"));
      }
      if (auth_retried) {
        co_return std::unexpected(self->oauth_session->AuthRequiredError(
            "MCP server rejected the access token after re-authentication"));
      }
      auth_retried = true;
      auto rec = co_await detail::AwaitOp<McpResult<void>>(
          [self](McpOAuthSession::RecoverCallback cb) {
            return self->oauth_session->StartRecoverFromUnauthorized(
                std::move(cb));
          });
      if (!rec.has_value()) co_return std::unexpected(std::move(rec.error()));
    }
  }

  McpResult<McpIncoming> DecodeReply(const pike::HttpResponse& response,
                                     std::int64_t request_id,
                                     std::string_view method) {
    if (response.http_status == 202) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "server accepted '" + std::string{method} +
                         "' with HTTP 202 but returned no JSON-RPC response"));
    }
    if (response.http_status < 200 || response.http_status >= 300) {
      McpProtocolError err = peer.Error(
          McpErrorKind::kHttpError,
          "MCP request '" + std::string{method} + "' returned HTTP " +
              std::to_string(response.http_status) +
              (response.body.empty() ? "" : ": " + BodySnippet(response.body)));
      err.http_status = response.http_status;
      return std::unexpected(std::move(err));
    }
    const std::size_t max_bytes = std::min<std::size_t>(
        config.max_response_bytes, kHardMaxHttpResponseBytes);
    if (response.truncated || response.body.size() > max_bytes) {
      return std::unexpected(peer.Error(
          McpErrorKind::kProtocolError,
          "MCP response exceeded " + std::to_string(max_bytes) + " bytes"));
    }
    std::optional<McpIncoming> matched;
    if (IsEventStream(response.headers)) {
      const std::string expected_id = std::to_string(request_id);
      pike::ai::SseParser parser{
          [&](const pike::ai::SseParser::Event& ev) {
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
        return std::unexpected(peer.Error(
            McpErrorKind::kProtocolError,
            "MCP SSE event exceeded " + std::to_string(max_bytes) + " bytes"));
      }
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

  static pike::Task<McpResult<McpIncoming>> RunExchange(
      pike::WeakHandle<Impl> owner, std::int64_t id, bool is_init,
      std::string method, std::string frame,
      std::chrono::milliseconds timeout) {
    bool session_retried = false;
    for (;;) {
      Impl* self = owner.Get();
      if (self == nullptr) {
        co_return std::unexpected(McpProtocolError{
            .kind = McpErrorKind::kCancelled, .message = "Operation aborted"});
      }
      auto resp = co_await PostWithAuthRetry(owner, frame, timeout, !is_init,
                                             self->initialized);
      self = owner.Get();
      if (self == nullptr) {
        co_return std::unexpected(McpProtocolError{
            .kind = McpErrorKind::kCancelled, .message = "Operation aborted"});
      }
      if (!resp.has_value()) co_return std::unexpected(std::move(resp.error()));
      if (resp->http_status == 404 && !self->session_id.empty() && !is_init &&
          !session_retried) {
        session_retried = true;
        self->session_id.clear();
        self->initialized = false;
        auto reinit = co_await detail::AwaitOp<McpResult<void>>(
            [self](McpPeer::VoidCallback cb) {
              return self->peer.StartInitializeHandshake(
                  self->loop, self->MakeExchange(), self->MakeNotify(),
                  self->config.initialize_timeout, std::move(cb));
            });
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
        self->session_id = HeaderValue(resp->headers, kSessionHeader);
        self->initialized = true;
      }
      co_return std::move(*decoded);
    }
  }

  McpExchange MakeExchange() {
    return [this](std::int64_t id, McpRequestKind kind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout,
                  McpExchangeCallback on_complete) {
      const auto weak = lifetime.Weak();
      return detail::LaunchCancelableTask<McpResult<McpIncoming>>(
          loop,
          RunExchange(weak, id, kind == McpRequestKind::kInitialize,
                      std::string{method}, std::string{frame}, timeout),
          std::move(on_complete),
          [weak]() -> std::optional<McpResult<McpIncoming>> {
            Impl* s = weak.Get();
            if (s == nullptr) return std::nullopt;
            return McpResult<McpIncoming>{std::unexpected(
                s->peer.Error(McpErrorKind::kCancelled, "Operation aborted"))};
          });
    };
  }

  static pike::Task<McpResult<void>> RunNotify(pike::WeakHandle<Impl> owner,
                                               std::string frame) {
    Impl* self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    auto resp = co_await PostWithAuthRetry(
        owner, std::move(frame), self->config.request_timeout, true, true);
    self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    if (!resp.has_value()) co_return std::unexpected(std::move(resp.error()));
    if (resp->http_status == 200 || resp->http_status == 202 ||
        resp->http_status == 204) {
      co_return McpResult<void>{};
    }
    McpProtocolError err = self->peer.Error(
        McpErrorKind::kHttpError,
        "notifications/initialized returned HTTP " +
            std::to_string(resp->http_status) +
            (resp->body.empty() ? "" : ": " + BodySnippet(resp->body)));
    err.http_status = resp->http_status;
    co_return std::unexpected(std::move(err));
  }

  McpNotify MakeNotify() {
    return [this](std::string_view frame, McpNotifyCallback on_complete) {
      const auto weak = lifetime.Weak();
      return detail::LaunchCancelableTask<McpResult<void>>(
          loop, RunNotify(weak, std::string{frame}), std::move(on_complete),
          [weak]() -> std::optional<McpResult<void>> {
            Impl* s = weak.Get();
            if (s == nullptr) return std::nullopt;
            return McpResult<void>{std::unexpected(
                s->peer.Error(McpErrorKind::kCancelled, "Operation aborted"))};
          });
    };
  }

  void DeleteSession() {
    if (session_id.empty()) return;
    pike::HttpRequest req;
    req.method = "DELETE";
    req.url = config.url;
    const std::string auth =
        oauth_session != nullptr ? oauth_session->CurrentBearerHeader() : "";
    req.headers = BuildHeaders(false, true, true, auth);
    const auto timeout =
        std::min(config.request_timeout, std::chrono::milliseconds{5000});
    req.connect_timeout = timeout;
    req.total_timeout = timeout;
    (void)transport.Start(std::move(req), {});
  }

  void FailClient(McpProtocolError error) {
    if (!session_id.empty()) DeleteSession();
    peer.Fail(std::move(error));
    initialized = false;
    session_id.clear();
  }

  static pike::Task<McpResult<void>> RunStart(pike::WeakHandle<Impl> owner) {
    Impl* self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    if (self->config.oauth.has_value()) {
      auto opened =
          co_await detail::AwaitOp<McpResult<std::unique_ptr<McpOAuthSession>>>(
              [self](McpOAuthSession::OpenCallback cb) {
                return McpOAuthSession::StartOpen(
                    self->loop, self->config.name, self->config.url,
                    *self->config.oauth, std::move(cb),
                    self->config.credential_store_path, self->presenter);
              });
      self = owner.Get();
      if (self == nullptr) co_return McpResult<void>{};
      if (!opened.has_value()) {
        co_return std::unexpected(std::move(opened.error()));
      }
      self->oauth_session = std::move(*opened);
    }
    auto hs = co_await detail::AwaitOp<McpResult<void>>(
        [self](McpPeer::VoidCallback cb) {
          return self->peer.StartInitializeHandshake(
              self->loop, self->MakeExchange(), self->MakeNotify(),
              self->config.initialize_timeout, std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    if (!hs.has_value()) {
      McpProtocolError err = std::move(hs.error());
      self->FailClient(err);
      co_return std::unexpected(std::move(err));
    }
    self->peer.MarkRunning();
    auto disc = co_await detail::AwaitOp<McpResult<void>>(
        [self](McpPeer::VoidCallback cb) {
          return self->peer.StartDiscoverTools(self->loop, self->MakeExchange(),
                                               self->config.request_timeout,
                                               std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    if (!disc.has_value()) {
      McpProtocolError err = std::move(disc.error());
      self->FailClient(err);
      co_return std::unexpected(std::move(err));
    }
    co_return McpResult<void>{};
  }

  pike::AsyncOp Start(McpHttpServerConfig cfg, StartCallback on_complete) {
    auto fail_now = [&](McpProtocolError err) {
      return detail::CompleteNow<McpResult<void>>(
          loop, on_complete, std::unexpected(std::move(err)));
    };
    if (peer.Running()) {
      return fail_now(peer.Error(McpErrorKind::kProtocolError,
                                 "MCP client is already started"));
    }
    if (!IsPortableMcpServerName(cfg.name)) {
      return fail_now(peer.Error(
          McpErrorKind::kProtocolError,
          "MCP server name '" + cfg.name + "' must match [A-Za-z0-9_-]{1,64}"));
    }
    if (cfg.url.empty() ||
        (!cfg.url.starts_with("http://") && !cfg.url.starts_with("https://"))) {
      return fail_now(peer.Error(McpErrorKind::kProtocolError,
                                 "MCP HTTP server '" + cfg.name +
                                     "' needs an http:// or https:// url"));
    }
    if (auto v =
            ValidateMcpTimeouts(cfg.initialize_timeout, cfg.request_timeout);
        !v.has_value()) {
      return fail_now(std::move(v.error()));
    }
    if (cfg.max_response_bytes == 0) {
      return fail_now(peer.Error(McpErrorKind::kProtocolError,
                                 "max_response_bytes must be positive"));
    }
    config = std::move(cfg);
    peer = McpPeer{config.name, McpViolationPolicy::kTolerate};
    session_id.clear();
    oauth_session.reset();
    initialized = false;

    const auto weak = lifetime.Weak();
    return detail::LaunchCancelableTask<McpResult<void>>(
        loop, RunStart(weak), std::move(on_complete),
        [weak]() -> std::optional<McpResult<void>> {
          Impl* s = weak.Get();
          if (s == nullptr) return std::nullopt;
          McpProtocolError err =
              s->peer.Error(McpErrorKind::kCancelled, "Operation aborted");
          s->FailClient(err);
          return McpResult<void>{std::unexpected(std::move(err))};
        });
  }

  void Stop() {
    if (!session_id.empty()) DeleteSession();
    session_id.clear();
    peer.MarkEnded();
    initialized = false;
  }

  pike::EventLoop& loop;
  pike::HttpClient& transport;
  McpOAuthSession::AuthorizationPresenter presenter;
  McpHttpServerConfig config{};
  McpPeer peer{"", McpViolationPolicy::kTolerate};
  std::unique_ptr<McpOAuthSession> oauth_session{};
  std::string session_id{};
  bool initialized{false};
  pike::LifetimeOwner<Impl> lifetime{this};
};

McpHttpClient::McpHttpClient(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpOAuthSession::AuthorizationPresenter authorization_presenter)
    : impl_(std::make_unique<Impl>(loop, transport,
                                   std::move(authorization_presenter))) {}
McpHttpClient::~McpHttpClient() {
  if (impl_ != nullptr) impl_->Stop();
}
pike::AsyncOp McpHttpClient::Start(McpHttpServerConfig config,
                                   StartCallback on_complete) {
  return impl_->Start(std::move(config), std::move(on_complete));
}
const std::string& McpHttpClient::SessionId() const noexcept {
  return impl_->session_id;
}
void McpHttpClient::Stop() { impl_->Stop(); }
pike::EventLoop& McpHttpClient::PeerLoop() const noexcept {
  return impl_->loop;
}
McpPeer& McpHttpClient::Peer() noexcept { return impl_->peer; }
const McpPeer& McpHttpClient::Peer() const noexcept { return impl_->peer; }
std::chrono::milliseconds McpHttpClient::DefaultRequestTimeout()
    const noexcept {
  return impl_->config.request_timeout;
}
McpExchange McpHttpClient::MakePeerExchange() { return impl_->MakeExchange(); }

}  // namespace pike::tools
