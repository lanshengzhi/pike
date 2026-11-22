#include "pike/tools/McpHttpClient.hpp"

#include "pike/ai/SseParser.hpp"
#include "pike/tools/McpPeer.hpp"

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

// Non-blocking MCP Streamable-HTTP transport adapter (ADR-0012).
struct McpHttpClient::Impl {
  using PostCallback = std::function<void(McpResult<pike::HttpResponse>)>;

  Impl(pike::EventLoop& loop_ref, pike::HttpClient& transport_ref,
       McpOAuthSession::AuthorizationPresenter authorization_presenter)
      : loop(loop_ref),
        transport(transport_ref),
        presenter(std::move(authorization_presenter)) {}

  ~Impl() { *alive = false; }

  // ---- transport seam (what the peer cannot know) ----

  [[nodiscard]] McpOperation StartPostWithAuthRetry(
      std::string body, std::chrono::milliseconds timeout, bool with_session,
      bool with_protocol_version, PostCallback on_complete) {
    struct AuthPostState : std::enable_shared_from_this<AuthPostState> {
      Impl* impl{nullptr};
      std::shared_ptr<bool> alive{};
      std::string body{};
      std::chrono::milliseconds timeout{};
      bool with_session{false};
      bool with_protocol_version{false};
      bool auth_retried{false};
      bool done{false};
      McpOperation active{};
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
      }

      void RunAttempt() {
        if (!*alive || done) {
          return;
        }
        auto self = shared_from_this();
        if (impl->oauth_session != nullptr) {
          active = impl->oauth_session->StartPrepareBearerHeader(
              [self](McpResult<std::string> header) {
                if (!*self->alive || self->done) {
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

      void SendPost(std::string_view authorization_header) {
        if (!*alive || done) {
          return;
        }
        auto self = shared_from_this();
        active = impl->StartPost(
            body, timeout, with_session, with_protocol_version,
            authorization_header, [self](Result<pike::HttpResponse> response) {
              if (!*self->alive || self->done) {
                return;
              }
              if (!response.has_value()) {
                self->Finish(std::unexpected(
                    self->impl->MapTransportError(response.error())));
                return;
              }
              if (response->http_status == 401 ||
                  response->http_status == 403) {
                if (self->impl->oauth_session == nullptr) {
                  self->Finish(std::unexpected(self->impl->peer.Error(
                      McpErrorKind::kAuthRequired,
                      "MCP server requires OAuth authorization but no OAuth "
                      "endpoints are configured")));
                  return;
                }
                if (self->auth_retried) {
                  self->Finish(std::unexpected(
                      self->impl->oauth_session->AuthRequiredError(
                          "MCP server rejected the access token after "
                          "re-authentication")));
                  return;
                }
                self->auth_retried = true;
                self->active =
                    self->impl->oauth_session->StartRecoverFromUnauthorized(
                        [self](McpResult<void> recovered) {
                          if (!*self->alive || self->done) {
                            return;
                          }
                          if (!recovered.has_value()) {
                            self->Finish(
                                std::unexpected(std::move(recovered.error())));
                            return;
                          }
                          self->RunAttempt();
                        });
                return;
              }
              self->Finish(std::move(*response));
            });
      }
    };

    auto state = std::make_shared<AuthPostState>();
    state->impl = this;
    state->alive = alive;
    state->body = std::move(body);
    state->timeout = timeout;
    state->with_session = with_session;
    state->with_protocol_version = with_protocol_version;
    state->on_complete = std::move(on_complete);
    state->RunAttempt();

    return McpOperation{
        .op = state->active.op,
        .cancel =
            [state]() {
              if (!*state->alive || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              state->Finish(std::unexpected(state->impl->peer.Error(
                  McpErrorKind::kCancelled, "Operation aborted")));
            },
    };
  }

  [[nodiscard]] McpOperation StartExchange(std::int64_t id, McpRequestKind kind,
                                           std::string_view method,
                                           std::string_view frame,
                                           std::chrono::milliseconds timeout,
                                           McpExchangeCallback on_complete) {
    struct ExchangeState : std::enable_shared_from_this<ExchangeState> {
      Impl* impl{nullptr};
      std::shared_ptr<bool> alive{};
      std::int64_t id{0};
      bool is_initialize{false};
      std::string method{};
      std::string frame{};
      std::chrono::milliseconds timeout{};
      bool session_retried{false};
      bool done{false};
      McpOperation active{};
      McpExchangeCallback on_complete{};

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
      }

      void RunAttempt() {
        if (!*alive || done) {
          return;
        }
        auto self = shared_from_this();
        active = impl->StartPostWithAuthRetry(
            frame, timeout, !is_initialize, impl->initialized,
            [self](McpResult<pike::HttpResponse> response) {
              if (!*self->alive || self->done) {
                return;
              }
              if (!response.has_value()) {
                self->Finish(std::unexpected(std::move(response.error())));
                return;
              }
              if (response->http_status == 404 &&
                  !self->impl->session_id.empty() && !self->is_initialize &&
                  !self->session_retried) {
                self->session_retried = true;
                self->impl->session_id.clear();
                self->impl->initialized = false;
                self->active = self->impl->peer.StartInitializeHandshake(
                    self->impl->MakeExchange(), self->impl->MakeNotify(),
                    self->impl->config.initialize_timeout,
                    [self](McpResult<void> reinitialized) {
                      if (!*self->alive || self->done) {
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
                  self->impl->DecodeReply(*response, self->id, self->method);
              if (!decoded.has_value()) {
                self->Finish(std::unexpected(std::move(decoded.error())));
                return;
              }
              if (self->is_initialize) {
                self->impl->session_id =
                    HeaderValue(response->headers, kSessionHeader);
                self->impl->initialized = true;
              }
              self->Finish(std::move(*decoded));
            });
      }
    };

    auto state = std::make_shared<ExchangeState>();
    state->impl = this;
    state->alive = alive;
    state->id = id;
    state->is_initialize = kind == McpRequestKind::kInitialize;
    state->method = std::string{method};
    state->frame = std::string{frame};
    state->timeout = timeout;
    state->on_complete = std::move(on_complete);
    state->RunAttempt();

    return McpOperation{
        .op = state->active.op,
        .cancel =
            [state]() {
              if (!*state->alive || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              state->Finish(std::unexpected(state->impl->peer.Error(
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

  [[nodiscard]] McpOperation StartNotify(std::string_view frame,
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

  [[nodiscard]] McpOperation StartPost(
      std::string_view body, std::chrono::milliseconds timeout,
      bool with_session, bool with_protocol_version,
      std::string_view authorization_header,
      std::function<void(Result<pike::HttpResponse>)> on_complete) {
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

    auto cb_holder =
        std::make_shared<std::function<void(Result<pike::HttpResponse>)>>(
            std::move(on_complete));
    auto started =
        transport.StartBuffered(std::move(request), config.max_response_bytes,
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
    const std::shared_ptr<bool> alive_ref = alive;
    return McpOperation{
        .op = op,
        .cancel =
            [this, alive_ref, op]() {
              if (*alive_ref) {
                (void)transport.Cancel(op);
              }
            },
    };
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

  [[nodiscard]] McpOperation Start(McpHttpServerConfig server_config,
                                   StartCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    auto finish_now = [this, op, &on_complete](McpResult<void> result) {
      StartCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop.Complete(op);
      return McpOperation{.op = op};
    };

    if (peer.Running()) {
      return finish_now(std::unexpected(peer.Error(
          McpErrorKind::kProtocolError, "MCP client is already started")));
    }
    if (!IsPortableMcpServerName(server_config.name)) {
      return finish_now(
          std::unexpected(peer.Error(McpErrorKind::kProtocolError,
                                     "MCP server name '" + server_config.name +
                                         "' must match [A-Za-z0-9_-]{1,64}")));
    }
    if (server_config.url.empty() ||
        (!server_config.url.starts_with("http://") &&
         !server_config.url.starts_with("https://"))) {
      return finish_now(std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "MCP HTTP server '" + server_config.name +
                         "' needs an http:// or https:// url")));
    }
    auto valid_timeouts = ValidateMcpTimeouts(server_config.initialize_timeout,
                                              server_config.request_timeout);
    if (!valid_timeouts.has_value()) {
      return finish_now(std::unexpected(std::move(valid_timeouts.error())));
    }
    if (server_config.max_response_bytes == 0) {
      return finish_now(
          std::unexpected(peer.Error(McpErrorKind::kProtocolError,
                                     "max_response_bytes must be positive")));
    }

    config = std::move(server_config);
    peer = McpPeer{config.name, McpViolationPolicy::kTolerate};
    session_id.clear();
    oauth_session.reset();
    initialized = false;

    struct StartState : std::enable_shared_from_this<StartState> {
      Impl* impl{nullptr};
      std::shared_ptr<bool> alive{};
      pike::OpId op{0};
      StartCallback on_complete{};
      McpOperation active{};
      bool done{false};

      void Finish(McpResult<void> result) {
        if (done) {
          return;
        }
        done = true;
        active = {};
        StartCallback cb = std::move(on_complete);
        if (cb) {
          cb(std::move(result));
        }
        if (*alive) {
          impl->loop.Complete(op);
        }
      }

      void RunHandshake() {
        auto self = shared_from_this();
        active = impl->peer.StartInitializeHandshake(
            impl->MakeExchange(), impl->MakeNotify(),
            impl->config.initialize_timeout, [self](McpResult<void> handshake) {
              if (!*self->alive || self->done) {
                return;
              }
              if (!handshake.has_value()) {
                McpProtocolError error = std::move(handshake.error());
                self->impl->FailClient(error);
                self->Finish(std::unexpected(std::move(error)));
                return;
              }
              self->impl->peer.MarkRunning();
              self->active = self->impl->peer.StartDiscoverTools(
                  self->impl->MakeExchange(),
                  self->impl->config.request_timeout,
                  [self](McpResult<void> discovered) {
                    if (!*self->alive || self->done) {
                      return;
                    }
                    if (!discovered.has_value()) {
                      McpProtocolError error = std::move(discovered.error());
                      self->impl->FailClient(error);
                      self->Finish(std::unexpected(std::move(error)));
                      return;
                    }
                    self->Finish({});
                  });
            });
      }
    };

    auto state = std::make_shared<StartState>();
    state->impl = this;
    state->alive = alive;
    state->op = op;
    state->on_complete = std::move(on_complete);

    if (config.oauth.has_value()) {
      state->active = McpOAuthSession::StartOpen(
          loop, config.name, config.url, *config.oauth,
          [state](McpResult<std::unique_ptr<McpOAuthSession>> opened) {
            if (!*state->alive || state->done) {
              return;
            }
            if (!opened.has_value()) {
              state->Finish(std::unexpected(std::move(opened.error())));
              return;
            }
            state->impl->oauth_session = std::move(*opened);
            state->RunHandshake();
          },
          config.credential_store_path, presenter);
    } else {
      state->RunHandshake();
    }

    return McpOperation{
        .op = op,
        .cancel =
            [state]() {
              if (!*state->alive || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              McpProtocolError err = state->impl->peer.Error(
                  McpErrorKind::kCancelled, "Operation aborted");
              state->impl->FailClient(err);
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
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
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

McpOperation McpHttpClient::Start(McpHttpServerConfig config,
                                  StartCallback on_complete) {
  return impl_->Start(std::move(config), std::move(on_complete));
}

bool McpHttpClient::Running() const noexcept { return impl_->peer.Running(); }

const std::string& McpHttpClient::ServerName() const noexcept {
  return impl_->peer.ServerName();
}

const McpServerInfo& McpHttpClient::Info() const noexcept {
  return impl_->peer.Info();
}

bool McpHttpClient::HasResources() const noexcept {
  return impl_->peer.HasResources();
}

const std::string& McpHttpClient::Instructions() const noexcept {
  return impl_->peer.Instructions();
}

const std::vector<McpToolDescriptor>& McpHttpClient::Tools() const noexcept {
  return impl_->peer.Tools();
}

const std::string& McpHttpClient::SessionId() const noexcept {
  return impl_->session_id;
}

McpOperation McpHttpClient::StartCallTool(
    std::string_view tool_name, std::string_view arguments_json,
    CallToolCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartCallTool(
      tool_name, arguments_json, timeout.value_or(impl.config.request_timeout),
      impl.MakeExchange(),
      [&loop = impl.loop, op,
       cb = std::move(on_complete)](McpResult<McpCallResult> result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

McpOperation McpHttpClient::StartListResources(
    std::string_view cursor, ListResourcesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartListResources(
      cursor, timeout.value_or(impl.config.request_timeout),
      impl.MakeExchange(),
      [&loop = impl.loop, op, cb = std::move(on_complete)](
          McpResult<McpResourcesPage> result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

McpOperation McpHttpClient::StartListResourceTemplates(
    std::string_view cursor, ListResourceTemplatesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartListResourceTemplates(
      cursor, timeout.value_or(impl.config.request_timeout),
      impl.MakeExchange(),
      [&loop = impl.loop, op, cb = std::move(on_complete)](
          McpResult<McpResourceTemplatesPage> result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

McpOperation McpHttpClient::StartReadResource(
    std::string_view uri, ReadResourceCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartReadResource(
      uri, timeout.value_or(impl.config.request_timeout), impl.MakeExchange(),
      [&loop = impl.loop, op, cb = std::move(on_complete)](
          McpResult<McpReadResourceResult> result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

void McpHttpClient::Stop() { impl_->Stop(); }

}  // namespace pike::tools
