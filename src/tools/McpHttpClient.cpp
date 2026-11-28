#include "McpHttpClient.hpp"

#include "McpPeer.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <algorithm>
#include <cctype>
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
  const auto content_type = pike::FindHttpHeader(headers, "content-type");
  return content_type.has_value() &&
         content_type->find("text/event-stream") != std::string_view::npos;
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

// Non-blocking MCP Streamable-HTTP transport adapter (ADR-0001).
struct McpHttpClient::Impl {
  using PostCallback =
      std::move_only_function<void(McpResult<pike::HttpResponse>)>;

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

  // ---- transport seam (what the peer cannot know) ----

  struct AuthPostState : std::enable_shared_from_this<AuthPostState> {
    pike::WeakHandle<Impl> owner{};
    // Spans every auth/post attempt; completed after on_complete runs.
    pike::EventLoop* loop{nullptr};
    pike::OpId outer_op{0};
    std::string body{};
    std::chrono::milliseconds timeout{};
    bool with_session{false};
    bool with_protocol_version{false};
    bool auth_retried{false};
    bool done{false};
    pike::AsyncOp active{};
    PostCallback on_complete{};

    void Finish(McpResult<pike::HttpResponse> result) {
      if (done) {
        return;
      }
      done = true;
      active = {};
      PostCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop->Complete(outer_op);
    }

    void RunAttempt() {
      Impl* impl = owner.Get();
      if (impl == nullptr || done) {
        return;
      }
      auto self = shared_from_this();
      if (impl->oauth_session != nullptr) {
        active = impl->oauth_session->StartPrepareBearerHeader(
            [self](McpResult<std::string> header) {
              if (!self->owner.Alive() || self->done) {
                return;
              }
              if (!header.has_value()) {
                self->Finish(std::unexpected(std::move(header.error())));
                return;
              }
              self->SendPost(*header);
            });
      } else {
        SendPost({});
      }
    }

    void HandleUnauthorized() {
      Impl* impl = owner.Get();
      if (impl == nullptr || done) {
        return;
      }
      if (impl->oauth_session == nullptr) {
        Finish(std::unexpected(
            impl->peer.Error(McpErrorKind::kAuthRequired,
                             "MCP server requires OAuth authorization but no "
                             "OAuth endpoints are configured")));
        return;
      }
      if (auth_retried) {
        Finish(std::unexpected(impl->oauth_session->AuthRequiredError(
            "MCP server rejected the access token after re-authentication")));
        return;
      }
      auth_retried = true;
      auto self = shared_from_this();
      active = impl->oauth_session->StartRecoverFromUnauthorized(
          [self](McpResult<void> recovered) {
            if (!self->owner.Alive() || self->done) {
              return;
            }
            if (!recovered.has_value()) {
              self->Finish(std::unexpected(std::move(recovered.error())));
              return;
            }
            self->RunAttempt();
          });
    }

    void SendPost(std::string_view authorization_header) {
      Impl* impl = owner.Get();
      if (impl == nullptr || done) {
        return;
      }
      auto self = shared_from_this();
      active = impl->StartPost(
          body, timeout, with_session, with_protocol_version,
          authorization_header, [self](Result<pike::HttpResponse> response) {
            Impl* cur = self->owner.Get();
            if (cur == nullptr || self->done) {
              return;
            }
            if (!response.has_value()) {
              self->Finish(
                  std::unexpected(cur->MapTransportError(response.error())));
              return;
            }
            if (response->http_status == 401 || response->http_status == 403) {
              self->HandleUnauthorized();
              return;
            }
            self->Finish(std::move(*response));
          });
    }
  };

  [[nodiscard]] pike::AsyncOp StartPostWithAuthRetry(
      std::string body, std::chrono::milliseconds timeout, bool with_session,
      bool with_protocol_version, PostCallback on_complete) {
    auto state = std::make_shared<AuthPostState>();
    state->owner = lifetime.Weak();
    state->body = std::move(body);
    state->timeout = timeout;
    state->with_session = with_session;
    state->with_protocol_version = with_protocol_version;
    state->on_complete = std::move(on_complete);
    state->loop = &loop;
    state->outer_op = loop.CreateOp();
    state->RunAttempt();

    return pike::AsyncOp{
        .op = state->outer_op,
        .cancel =
            [state]() {
              Impl* impl = state->owner.Get();
              if (impl == nullptr || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              state->Finish(std::unexpected(impl->peer.Error(
                  McpErrorKind::kCancelled, "Operation aborted")));
            },
    };
  }

  [[nodiscard]] pike::AsyncOp StartExchange(std::int64_t id,
                                            McpRequestKind kind,
                                            std::string_view method,
                                            std::string_view frame,
                                            std::chrono::milliseconds timeout,
                                            McpExchangeCallback on_complete) {
    struct ExchangeState : std::enable_shared_from_this<ExchangeState> {
      pike::WeakHandle<Impl> owner{};
      std::int64_t id{0};
      bool is_initialize{false};
      std::string method{};
      std::string frame{};
      std::chrono::milliseconds timeout{};
      bool session_retried{false};
      bool done{false};
      pike::AsyncOp active{};
      McpExchangeCallback on_complete{};
      // Spans post, session re-initialize, and retry; completed after
      // on_complete runs.
      pike::EventLoop* loop{nullptr};
      pike::OpId outer_op{0};

      void Finish(McpResult<McpIncoming> result) {
        if (done) {
          return;
        }
        done = true;
        active = {};
        McpExchangeCallback cb = std::move(on_complete);
        if (cb) {
          cb(std::move(result));
        }
        loop->Complete(outer_op);
      }

      void RunAttempt() {
        Impl* impl = owner.Get();
        if (impl == nullptr || done) {
          return;
        }
        auto self = shared_from_this();
        active = impl->StartPostWithAuthRetry(
            frame, timeout, !is_initialize, impl->initialized,
            [self](McpResult<pike::HttpResponse> response) {
              Impl* cur = self->owner.Get();
              if (cur == nullptr || self->done) {
                return;
              }
              if (!response.has_value()) {
                self->Finish(std::unexpected(std::move(response.error())));
                return;
              }
              if (response->http_status == 404 && !cur->session_id.empty() &&
                  !self->is_initialize && !self->session_retried) {
                self->session_retried = true;
                cur->session_id.clear();
                cur->initialized = false;
                self->active = cur->peer.StartInitializeHandshake(
                    cur->loop, cur->MakeExchange(), cur->MakeNotify(),
                    cur->config.initialize_timeout,
                    [self](McpResult<void> reinitialized) {
                      if (!self->owner.Alive() || self->done) {
                        return;
                      }
                      if (!reinitialized.has_value()) {
                        self->Finish(
                            std::unexpected(std::move(reinitialized.error())));
                        return;
                      }
                      self->RunAttempt();
                    });
                return;
              }
              auto decoded =
                  cur->DecodeReply(*response, self->id, self->method);
              if (!decoded.has_value()) {
                self->Finish(std::unexpected(std::move(decoded.error())));
                return;
              }
              if (self->is_initialize) {
                cur->session_id =
                    HeaderValue(response->headers, kSessionHeader);
                cur->initialized = true;
              }
              self->Finish(std::move(*decoded));
            });
      }
    };

    auto state = std::make_shared<ExchangeState>();
    state->owner = lifetime.Weak();
    state->id = id;
    state->is_initialize = kind == McpRequestKind::kInitialize;
    state->method = std::string{method};
    state->frame = std::string{frame};
    state->timeout = timeout;
    state->on_complete = std::move(on_complete);
    state->loop = &loop;
    state->outer_op = loop.CreateOp();
    state->RunAttempt();

    return pike::AsyncOp{
        .op = state->outer_op,
        .cancel =
            [state]() {
              Impl* impl = state->owner.Get();
              if (impl == nullptr || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              state->Finish(std::unexpected(impl->peer.Error(
                  McpErrorKind::kCancelled, "Operation aborted")));
            },
    };
  }

  [[nodiscard]] McpExchange MakeExchange() {
    return [this](std::int64_t id, McpRequestKind kind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout,
                  McpExchangeCallback on_complete) {
      return StartExchange(id, kind, method, frame, timeout,
                           std::move(on_complete));
    };
  }

  [[nodiscard]] pike::AsyncOp StartNotify(std::string_view frame,
                                          McpNotifyCallback on_complete) {
    return StartPostWithAuthRetry(
        std::string{frame}, config.request_timeout, true, true,
        [this, cb = std::move(on_complete)](
            McpResult<pike::HttpResponse> response) mutable {
          if (!cb) {
            return;
          }
          if (!response.has_value()) {
            cb(std::unexpected(std::move(response.error())));
            return;
          }
          if (response->http_status == 200 || response->http_status == 202 ||
              response->http_status == 204) {
            cb({});
            return;
          }
          McpProtocolError error =
              peer.Error(McpErrorKind::kHttpError,
                         "notifications/initialized returned HTTP " +
                             std::to_string(response->http_status) +
                             (response->body.empty()
                                  ? ""
                                  : ": " + BodySnippet(response->body)));
          error.http_status = response->http_status;
          cb(std::unexpected(std::move(error)));
        });
  }

  [[nodiscard]] McpNotify MakeNotify() {
    return [this](std::string_view frame, McpNotifyCallback on_complete) {
      return StartNotify(frame, std::move(on_complete));
    };
  }

  // ---- HTTP posting ----

  [[nodiscard]] McpProtocolError MapTransportError(
      const pike::Error& error) const {
    McpErrorKind kind = McpErrorKind::kProtocolError;
    switch (error.code) {
      case pike::ErrorCode::kCancelled:
        kind = McpErrorKind::kCancelled;
        break;
      case pike::ErrorCode::kTimeout:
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

  [[nodiscard]] pike::AsyncOp StartPost(
      std::string_view body, std::chrono::milliseconds timeout,
      bool with_session, bool with_protocol_version,
      std::string_view authorization_header,
      std::move_only_function<void(Result<pike::HttpResponse>)> on_complete) {
    pike::HttpRequest request;
    request.method = "POST";
    request.url = config.url;
    request.headers.reserve(6 + config.headers.size());
    for (const auto& [name, value] : config.headers) {
      if (name.empty()) {
        continue;
      }
      auto equals_ci = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
          if (std::tolower(static_cast<unsigned char>(a[i])) !=
              std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
          }
        }
        return true;
      };
      if (equals_ci(name, "Content-Type") || equals_ci(name, "Accept") ||
          equals_ci(name, kSessionHeader) ||
          equals_ci(name, kProtocolVersionHeader)) {
        continue;
      }
      if (!authorization_header.empty() && equals_ci(name, "Authorization")) {
        continue;
      }
      request.headers.push_back(pike::HttpHeader{.name = name, .value = value});
    }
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

    const std::size_t effective_max_bytes = std::min<std::size_t>(
        config.max_response_bytes, kHardMaxHttpResponseBytes);
    auto cb_holder = std::make_shared<
        std::move_only_function<void(Result<pike::HttpResponse>)>>(
        std::move(on_complete));
    auto started =
        transport.StartBuffered(std::move(request), effective_max_bytes,
                                [cb_holder](Result<pike::HttpResponse> resp) {
                                  auto cb = std::move(*cb_holder);
                                  if (cb) {
                                    cb(std::move(resp));
                                  }
                                });
    if (!started.has_value()) {
      auto cb = std::move(*cb_holder);
      if (cb) {
        cb(std::unexpected(std::move(started.error())));
      }
      return {};
    }
    const pike::OpId op = *started;
    const auto weak = lifetime.Weak();
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [weak, op]() {
              if (Impl* self = weak.Get()) {
                (void)self->transport.Cancel(op);
              }
            },
    };
  }

  [[nodiscard]] McpResult<std::optional<McpIncoming>> DecodeSseReplyBody(
      std::string_view raw_body, std::size_t max_bytes,
      std::string_view expected_id) const {
    std::optional<McpIncoming> matched{};
    std::string sse_line_buffer;
    std::string sse_event_data;
    bool sse_has_data = false;

    auto flush_event = [&]() {
      if (sse_has_data && !matched.has_value() && !sse_event_data.empty()) {
        auto frame = DecodeMcpFrame(sse_event_data);
        if (frame.has_value() && frame->kind == McpIncoming::Kind::kResponse &&
            frame->id_kind != McpIdKind::kNone && frame->id == expected_id) {
          matched = std::move(*frame);
        }
      }
      sse_event_data.clear();
      sse_has_data = false;
    };

    auto append_data_line = [&](std::string_view line) -> McpResult<void> {
      const std::size_t colon = line.find(':');
      const std::string_view field =
          colon == std::string_view::npos ? line : line.substr(0, colon);
      if (field != "data") {
        return {};
      }
      std::string_view value = colon == std::string_view::npos
                                   ? std::string_view{}
                                   : line.substr(colon + 1);
      if (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1);
      }
      const std::size_t sep_cost = sse_has_data ? 1U : 0U;
      if (sse_event_data.size() + sep_cost + value.size() > max_bytes) {
        return std::unexpected(peer.Error(
            McpErrorKind::kProtocolError,
            "MCP SSE event exceeded " + std::to_string(max_bytes) + " bytes"));
      }
      if (sse_has_data) {
        sse_event_data.push_back('\n');
      }
      sse_event_data.append(value);
      sse_has_data = true;
      return {};
    };

    const std::string_view raw_view{raw_body};
    std::size_t pos = 0;
    while (pos <= raw_view.size() && !matched.has_value()) {
      const std::size_t nl = raw_view.find('\n', pos);
      const std::string_view chunk = nl == std::string_view::npos
                                         ? raw_view.substr(pos)
                                         : raw_view.substr(pos, nl - pos);
      if (sse_line_buffer.size() + chunk.size() > max_bytes) {
        return std::unexpected(peer.Error(
            McpErrorKind::kProtocolError,
            "MCP SSE line exceeded " + std::to_string(max_bytes) + " bytes"));
      }
      sse_line_buffer.append(chunk);
      if (!sse_line_buffer.empty() && sse_line_buffer.back() == '\r') {
        sse_line_buffer.pop_back();
      }
      if (sse_line_buffer.empty()) {
        flush_event();
      } else if (sse_line_buffer.front() != ':') {
        if (auto ok = append_data_line(sse_line_buffer); !ok.has_value()) {
          return std::unexpected(std::move(ok.error()));
        }
      }
      sse_line_buffer.clear();
      if (nl == std::string_view::npos || nl + 1 == raw_body.size()) {
        break;
      }
      pos = nl + 1;
    }
    if (!matched.has_value()) {
      flush_event();
    }
    return matched;
  }

  [[nodiscard]] McpResult<McpIncoming> DecodeReply(
      const pike::HttpResponse& response, std::int64_t request_id,
      std::string_view method) {
    if (response.http_status == 202) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "server accepted '" + std::string{method} +
                         "' with HTTP 202 but returned no JSON-RPC response"));
    }
    if (response.http_status < 200 || response.http_status >= 300) {
      McpProtocolError error = peer.Error(
          McpErrorKind::kHttpError,
          "MCP request '" + std::string{method} + "' returned HTTP " +
              std::to_string(response.http_status) +
              (response.body.empty() ? "" : ": " + BodySnippet(response.body)));
      error.http_status = response.http_status;
      return std::unexpected(std::move(error));
    }
    const std::size_t max_bytes = std::min<std::size_t>(
        config.max_response_bytes, kHardMaxHttpResponseBytes);
    const std::string_view raw_body = response.body;
    if (response.truncated || raw_body.size() > max_bytes) {
      return std::unexpected(peer.Error(
          McpErrorKind::kProtocolError,
          "MCP response exceeded " + std::to_string(max_bytes) + " bytes"));
    }

    std::optional<McpIncoming> matched{};
    if (IsEventStream(response.headers)) {
      auto sse_res =
          DecodeSseReplyBody(raw_body, max_bytes, std::to_string(request_id));
      if (!sse_res.has_value()) {
        return std::unexpected(std::move(sse_res.error()));
      }
      matched = std::move(*sse_res);
    } else {
      auto frame = DecodeMcpFrame(raw_body);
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
    std::string oauth_auth;
    if (oauth_session != nullptr) {
      oauth_auth = oauth_session->CurrentBearerHeader();
    }
    for (const auto& [name, value] : config.headers) {
      if (name.empty()) continue;
      auto equals_ci = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
          if (std::tolower(static_cast<unsigned char>(a[i])) !=
              std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
          }
        }
        return true;
      };
      if (equals_ci(name, kSessionHeader) ||
          equals_ci(name, kProtocolVersionHeader)) {
        continue;
      }
      if (!oauth_auth.empty() && equals_ci(name, "Authorization")) {
        continue;
      }
      request.headers.push_back(pike::HttpHeader{.name = name, .value = value});
    }
    request.headers.push_back(pike::HttpHeader{
        .name = std::string{kSessionHeader}, .value = session_id});
    request.headers.push_back(
        pike::HttpHeader{.name = std::string{kProtocolVersionHeader},
                         .value = std::string{kProtocolVersion}});
    if (!oauth_auth.empty()) {
      request.headers.push_back(pike::HttpHeader{
          .name = "Authorization", .value = std::move(oauth_auth)});
    }
    const std::chrono::milliseconds timeout =
        std::min(config.request_timeout, std::chrono::milliseconds{5000});
    request.connect_timeout = timeout;
    request.total_timeout = timeout;
    // Fire-and-forget best-effort DELETE on the reactor (no RunUntil).
    (void)transport.Start(std::move(request), {});
  }

  void FailClient(McpProtocolError error) {
    if (!session_id.empty()) {
      DeleteSession();
    }
    peer.Fail(std::move(error));
    initialized = false;
    session_id.clear();
  }

  struct StartState : std::enable_shared_from_this<StartState> {
    pike::WeakHandle<Impl> owner{};
    pike::OpId op{0};
    StartCallback on_complete{};
    pike::AsyncOp active{};
    bool done{false};

    void Finish(McpResult<void> result) {
      if (done) {
        return;
      }
      done = true;
      active = {};
      pike::EventLoop* loop_ptr = nullptr;
      if (Impl* impl = owner.Get()) {
        loop_ptr = &impl->loop;
      }
      StartCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      if (loop_ptr != nullptr) {
        loop_ptr->Complete(op);
      }
    }

    void RunHandshake() {
      Impl* impl = owner.Get();
      if (impl == nullptr || done) {
        return;
      }
      auto self = shared_from_this();
      active = impl->peer.StartInitializeHandshake(
          impl->loop, impl->MakeExchange(), impl->MakeNotify(),
          impl->config.initialize_timeout, [self](McpResult<void> handshake) {
            Impl* cur = self->owner.Get();
            if (cur == nullptr || self->done) {
              return;
            }
            if (!handshake.has_value()) {
              McpProtocolError error = std::move(handshake.error());
              cur->FailClient(error);
              self->Finish(std::unexpected(std::move(error)));
              return;
            }
            cur->peer.MarkRunning();
            self->active = cur->peer.StartDiscoverTools(
                cur->loop, cur->MakeExchange(), cur->config.request_timeout,
                [self](McpResult<void> discovered) {
                  Impl* now = self->owner.Get();
                  if (now == nullptr || self->done) {
                    return;
                  }
                  if (!discovered.has_value()) {
                    McpProtocolError error = std::move(discovered.error());
                    now->FailClient(error);
                    self->Finish(std::unexpected(std::move(error)));
                    return;
                  }
                  self->Finish({});
                });
          });
    }
  };

  McpResult<void> ValidateStartConfig(
      const McpHttpServerConfig& server_config) {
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
    return {};
  }

  [[nodiscard]] pike::AsyncOp Start(McpHttpServerConfig server_config,
                                    StartCallback on_complete) {
    pike::EventLoop& loop_ref = loop;
    const pike::OpId op = loop_ref.CreateOp();
    auto finish_now = [&loop_ref, op, &on_complete](McpResult<void> result) {
      StartCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop_ref.Complete(op);
      return pike::AsyncOp{.op = op};
    };

    if (auto valid = ValidateStartConfig(server_config); !valid.has_value()) {
      return finish_now(std::unexpected(std::move(valid.error())));
    }

    config = std::move(server_config);
    peer = McpPeer{config.name, McpViolationPolicy::kTolerate};
    session_id.clear();
    oauth_session.reset();
    initialized = false;

    auto state = std::make_shared<StartState>();
    state->owner = lifetime.Weak();
    state->op = op;
    state->on_complete = std::move(on_complete);

    if (config.oauth.has_value()) {
      state->active = McpOAuthSession::StartOpen(
          loop, config.name, config.url, *config.oauth,
          [state](McpResult<std::unique_ptr<McpOAuthSession>> opened) {
            Impl* impl = state->owner.Get();
            if (impl == nullptr || state->done) {
              return;
            }
            if (!opened.has_value()) {
              state->Finish(std::unexpected(std::move(opened.error())));
              return;
            }
            impl->oauth_session = std::move(*opened);
            state->RunHandshake();
          },
          config.credential_store_path, presenter);
    } else {
      state->RunHandshake();
    }

    return pike::AsyncOp{
        .op = op,
        .cancel =
            [state]() {
              Impl* impl = state->owner.Get();
              if (impl == nullptr || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              McpProtocolError err = impl->peer.Error(McpErrorKind::kCancelled,
                                                      "Operation aborted");
              impl->FailClient(err);
              state->Finish(std::unexpected(std::move(err)));
            },
    };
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
  if (impl_ != nullptr) {
    impl_->Stop();
  }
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
