#include "McpOAuth.hpp"

#include "McpCredentialStore.hpp"
#include "McpOAuthLoopback.hpp"
#include "McpOAuthPkce.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <glaze/glaze.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

// Wire shape for the OAuth token endpoint. Named (not anonymous): glaze's
// reflection instantiates cross-TU templates over this type, which requires
// linkage.
namespace mcp_oauth_wire {

constexpr glz::opts kTokenReadOpts{.error_on_unknown_keys = false};

struct TokenResponseWire {
  std::optional<std::string> access_token{};
  std::optional<std::string> refresh_token{};
  std::optional<std::string> token_type{};
  std::optional<std::string> scope{};
  std::optional<std::int64_t> expires_in{};
  std::optional<std::string> error{};
  std::optional<std::string> error_description{};
};

}  // namespace mcp_oauth_wire

namespace {

constexpr std::string_view kFormContentType =
    "application/x-www-form-urlencoded";
constexpr std::size_t kMaxOAuthResponseBytes = std::size_t{1} << 20;

}  // namespace

struct McpOAuthSession::Impl {
  struct FormResponse {
    long status{0};
    std::string body{};
  };

  Impl(pike::EventLoop& loop_ref, std::string name, std::string url,
       McpOAuthConfig oauth_config, std::string store_path_in,
       AuthorizationPresenter authorization_presenter)
      : loop(loop_ref),
        server_name(std::move(name)),
        server_url(std::move(url)),
        config(std::move(oauth_config)),
        store_path(std::move(store_path_in)),
        presenter(std::move(authorization_presenter)),
        http(pike::HttpClient::CreateUntraced(loop_ref)) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  [[nodiscard]] McpProtocolError MakeError(McpErrorKind kind,
                                           std::string message) const {
    return McpProtocolError{
        .kind = kind,
        .message = std::move(message),
        .server = server_name,
    };
  }

  [[nodiscard]] McpProtocolError AuthRequired(std::string message,
                                              long http_status = 0) const {
    McpProtocolError error =
        MakeError(McpErrorKind::kAuthRequired, std::move(message));
    error.http_status = http_status;
    if (!config.authorization_endpoint.empty()) {
      error.authorization_url = config.authorization_endpoint;
      error.message += " Re-authenticate at " + error.authorization_url;
    }
    return error;
  }

  [[nodiscard]] McpProtocolError MapTokenError(const pike::Error& error) const {
    McpErrorKind kind = McpErrorKind::kProtocolError;
    if (error.code == ErrorCode::kCancelled) {
      kind = McpErrorKind::kCancelled;
    } else if (error.code == ErrorCode::kTimeout) {
      kind = McpErrorKind::kTimeout;
    } else if (error.code == ErrorCode::kNetworkError) {
      kind = McpErrorKind::kTransportClosed;
    } else if (error.code == ErrorCode::kRateLimited ||
               error.code == ErrorCode::kUpstreamServerError ||
               error.code == ErrorCode::kUpstreamBadRequest) {
      kind = McpErrorKind::kHttpError;
    }
    McpProtocolError mapped = MakeError(kind, error.message);
    mapped.http_status = static_cast<long>(error.sys_or_http_code);
    return mapped;
  }

  [[nodiscard]] Status Validate(bool needs_authorization_endpoint) const {
    if (config.client_id.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing \"client_id\"");
    }
    if (config.token_endpoint.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing \"token_endpoint\"");
    }
    if (needs_authorization_endpoint && config.authorization_endpoint.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing "
                  "\"authorization_endpoint\"");
    }
    if (config.authorize_timeout.count() <= 0 ||
        config.token_timeout.count() <= 0) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth timeouts must be positive");
    }
    return Ok();
  }

  [[nodiscard]] std::string ResourceIndicator() const {
    return config.resource.empty() ? server_url : config.resource;
  }

  [[nodiscard]] std::string BuildAuthorizationUrl(
      std::string_view redirect_uri, std::string_view challenge,
      std::string_view state, std::string_view resource) const {
    std::string url = config.authorization_endpoint;
    const bool first = url.find('?') == std::string::npos;
    detail::AppendQuery(url, "response_type", "code", first);
    detail::AppendQuery(url, "client_id", config.client_id, false);
    detail::AppendQuery(url, "redirect_uri", redirect_uri, false);
    detail::AppendQuery(url, "code_challenge", challenge, false);
    detail::AppendQuery(url, "code_challenge_method", "S256", false);
    detail::AppendQuery(url, "state", state, false);
    if (!config.scope.empty()) {
      detail::AppendQuery(url, "scope", config.scope, false);
    }
    if (!resource.empty()) {
      detail::AppendQuery(url, "resource", resource, false);
    }
    return url;
  }

  using FormCallback = std::move_only_function<void(Result<FormResponse>)>;

  [[nodiscard]] pike::AsyncOp StartPostForm(std::string body,
                                            FormCallback on_complete) {
    pike::HttpRequest request;
    request.method = "POST";
    request.url = config.token_endpoint;
    request.headers.push_back(pike::HttpHeader{
        .name = "Content-Type", .value = std::string{kFormContentType}});
    request.headers.push_back(
        pike::HttpHeader{.name = "Accept", .value = "application/json"});
    request.body = std::move(body);
    request.connect_timeout = config.token_timeout;
    request.total_timeout = config.token_timeout;

    auto cb_holder = std::make_shared<FormCallback>(std::move(on_complete));
    auto started = http.StartBuffered(
        std::move(request), kMaxOAuthResponseBytes,
        [cb_holder](Result<pike::HttpResponse> response) {
          FormCallback cb = std::move(*cb_holder);
          if (!cb) {
            return;
          }
          if (!response.has_value()) {
            cb(std::unexpected(std::move(response.error())));
            return;
          }
          if (response->truncated) {
            cb(Fail(ErrorCode::kProtocolError,
                    "OAuth token endpoint response exceeded " +
                        std::to_string(kMaxOAuthResponseBytes) + " bytes"));
            return;
          }
          cb(FormResponse{.status = response->http_status,
                          .body = std::move(response->body)});
        });
    if (!started.has_value()) {
      FormCallback cb = std::move(*cb_holder);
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
                (void)self->http.Cancel(op);
              }
            },
    };
  }

  [[nodiscard]] Result<detail::CredentialRecord> ParseTokenResponse(
      const FormResponse& response, std::string previous_refresh) const {
    mcp_oauth_wire::TokenResponseWire wire;
    const auto parse_status =
        glz::read<mcp_oauth_wire::kTokenReadOpts>(wire, response.body);
    const bool parsed = !parse_status;
    if (response.status < 200 || response.status >= 300) {
      std::string message = "OAuth token endpoint returned HTTP " +
                            std::to_string(response.status);
      if (parsed && wire.error.has_value() && !wire.error->empty()) {
        message += " (error '";
        message += *wire.error;
        message += "'";
        if (wire.error_description.has_value() &&
            !wire.error_description->empty()) {
          message += ": ";
          message += *wire.error_description;
        }
        message += ")";
      }
      ErrorCode code = ErrorCode::kUpstreamBadRequest;
      if (response.status == 400 || response.status == 401 ||
          response.status == 403) {
        code = ErrorCode::kAuthError;
      } else if (response.status == 429) {
        code = ErrorCode::kRateLimited;
      } else if (response.status >= 500) {
        code = ErrorCode::kUpstreamServerError;
      }
      return Fail(code, std::move(message))
          .WithSysOrHttpCode(static_cast<std::int64_t>(response.status));
    }
    if (!parsed) {
      return Fail(
          ErrorCode::kProtocolError,
          "OAuth token endpoint returned a non-JSON body: " + response.body);
    }
    if (!wire.access_token.has_value() || wire.access_token->empty()) {
      return Fail(ErrorCode::kProtocolError,
                  "OAuth token response is missing \"access_token\"");
    }

    detail::CredentialRecord updated;
    updated.server_url = server_url;
    updated.access_token = *wire.access_token;
    updated.refresh_token =
        (wire.refresh_token.has_value() && !wire.refresh_token->empty())
            ? *wire.refresh_token
            : std::move(previous_refresh);
    updated.token_type =
        (wire.token_type.has_value() && !wire.token_type->empty())
            ? *wire.token_type
            : "Bearer";
    if (wire.scope.has_value()) {
      updated.scope = *wire.scope;
    }
    if (wire.expires_in.has_value() && *wire.expires_in > 0) {
      updated.expires_at_unix_ms =
          detail::NowUnixMillis() + *wire.expires_in * 1000;
    }
    updated.client_id = config.client_id;
    return updated;
  }

  [[nodiscard]] McpResult<void> PersistCredential(
      detail::CredentialRecord updated) {
    const Status saved = detail::UpsertCredentialOnDisk(store_path, updated);
    if (!saved.has_value()) {
      return std::unexpected(MakeError(
          McpErrorKind::kProtocolError,
          "cannot persist MCP credentials: " + saved.error().message));
    }
    credential = std::move(updated);
    return {};
  }

  [[nodiscard]] pike::AsyncOp StartRefreshCredential(
      RecoverCallback on_complete) {
    if (!credential.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(
            AuthRequired("no refreshable MCP credential is stored")));
      }
      return {};
    }
    if (credential->refresh_token.empty()) {
      if (on_complete) {
        on_complete(std::unexpected(
            AuthRequired("the stored MCP credential has no refresh token")));
      }
      return {};
    }
    const Status valid = Validate(false);
    if (!valid.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(
            MakeError(McpErrorKind::kProtocolError, valid.error().message)));
      }
      return {};
    }

    const std::string previous_refresh = credential->refresh_token;
    const std::string resource = ResourceIndicator();
    std::string form;
    detail::AppendFormField(form, "grant_type", "refresh_token", true);
    detail::AppendFormField(form, "refresh_token", previous_refresh, false);
    detail::AppendFormField(form, "client_id", config.client_id, false);
    if (!resource.empty()) {
      detail::AppendFormField(form, "resource", resource, false);
    }

    const auto weak = lifetime.Weak();
    return StartPostForm(
        std::move(form),
        [weak, server = server_name, previous_refresh,
         cb = std::move(on_complete)](Result<FormResponse> response) mutable {
          if (!cb) {
            return;
          }
          Impl* self = weak.Get();
          if (self == nullptr) {
            cb(std::unexpected(McpProtocolError{
                .kind = McpErrorKind::kCancelled,
                .message = "Operation aborted",
                .server = server,
            }));
            return;
          }
          if (!response.has_value()) {
            cb(std::unexpected(self->MapTokenError(response.error())));
            return;
          }
          auto parsed = self->ParseTokenResponse(*response, previous_refresh);
          if (!parsed.has_value()) {
            const pike::Error& error = parsed.error();
            if (error.code == ErrorCode::kAuthError ||
                error.code == ErrorCode::kUpstreamBadRequest) {
              cb(std::unexpected(self->AuthRequired(
                  "automatic MCP token refresh failed: " + error.message,
                  static_cast<long>(error.sys_or_http_code))));
              return;
            }
            cb(std::unexpected(self->MapTokenError(error)));
            return;
          }
          cb(self->PersistCredential(std::move(*parsed)));
        });
  }

  struct AuthState : std::enable_shared_from_this<AuthState> {
    pike::WeakHandle<Impl> owner{};
    pike::OpId outer_op{0};
    std::unique_ptr<detail::LoopbackListener> listener{};
    std::string redirect_uri{};
    std::string verifier{};
    std::string resource{};
    RecoverCallback on_complete{};
    pike::AsyncOp token_op{};
    bool done{false};

    void Finish(McpResult<void> result) {
      if (done) {
        return;
      }
      done = true;
      listener.reset();
      token_op = {};
      pike::EventLoop* loop_ptr = nullptr;
      if (Impl* self = owner.Get()) {
        loop_ptr = &self->loop;
      }
      const pike::OpId op_id = outer_op;
      RecoverCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      if (loop_ptr != nullptr && op_id != 0) {
        loop_ptr->Complete(op_id);
      }
    }

    void HandleTokenResponse(Result<FormResponse> response) {
      Impl* impl = owner.Get();
      if (impl == nullptr || done) {
        return;
      }
      if (!response.has_value()) {
        Finish(std::unexpected(impl->MapTokenError(response.error())));
        return;
      }
      auto parsed = impl->ParseTokenResponse(*response, {});
      if (!parsed.has_value()) {
        const pike::Error& error = parsed.error();
        if (error.code == ErrorCode::kAuthError ||
            error.code == ErrorCode::kUpstreamBadRequest) {
          Finish(std::unexpected(impl->AuthRequired(
              "MCP OAuth authorization failed: " + error.message,
              static_cast<long>(error.sys_or_http_code))));
          return;
        }
        Finish(std::unexpected(impl->MapTokenError(error)));
        return;
      }
      impl->authorized_once = true;
      Finish(impl->PersistCredential(std::move(*parsed)));
    }

    void HandleAuthCode(Result<std::string> code) {
      Impl* impl = owner.Get();
      if (impl == nullptr || done) {
        return;
      }
      listener.reset();
      if (!code.has_value()) {
        const pike::Error& error = code.error();
        if (error.code == ErrorCode::kAuthError) {
          Finish(std::unexpected(impl->AuthRequired(
              "MCP OAuth authorization failed: " + error.message)));
          return;
        }
        Finish(std::unexpected(impl->MapTokenError(error)));
        return;
      }

      std::string form;
      detail::AppendFormField(form, "grant_type", "authorization_code", true);
      detail::AppendFormField(form, "code", *code, false);
      detail::AppendFormField(form, "redirect_uri", redirect_uri, false);
      detail::AppendFormField(form, "client_id", impl->config.client_id, false);
      detail::AppendFormField(form, "code_verifier", verifier, false);
      if (!resource.empty()) {
        detail::AppendFormField(form, "resource", resource, false);
      }

      auto self = shared_from_this();
      token_op = impl->StartPostForm(
          std::move(form), [self](Result<FormResponse> response) {
            self->HandleTokenResponse(std::move(response));
          });
    }
  };

  [[nodiscard]] pike::AsyncOp StartAuthorizeInteractive(
      RecoverCallback on_complete) {
    const pike::OpId outer_op = loop.CreateOp();
    auto fail_early = [&](McpProtocolError err) -> pike::AsyncOp {
      if (on_complete) {
        on_complete(std::unexpected(std::move(err)));
      }
      loop.Complete(outer_op);
      return pike::AsyncOp{.op = outer_op};
    };

    const Status valid = Validate(true);
    if (!valid.has_value()) {
      return fail_early(
          MakeError(McpErrorKind::kProtocolError, valid.error().message));
    }
    auto verifier = detail::GenerateCodeVerifier();
    if (!verifier.has_value()) {
      return fail_early(MapTokenError(verifier.error()));
    }
    auto state_token = detail::GenerateOAuthState();
    if (!state_token.has_value()) {
      return fail_early(MapTokenError(state_token.error()));
    }
    auto listener = detail::LoopbackListener::Bind(loop);
    if (!listener.has_value()) {
      return fail_early(MapTokenError(listener.error()));
    }

    auto auth = std::make_shared<AuthState>();
    auth->owner = lifetime.Weak();
    auth->outer_op = outer_op;
    auth->listener = std::move(*listener);
    auth->redirect_uri = auth->listener->RedirectUri();
    auth->verifier = std::move(*verifier);
    auth->resource = ResourceIndicator();
    auth->on_complete = std::move(on_complete);

    const std::string challenge = detail::PkceCodeChallenge(auth->verifier);
    const std::string authorization_url = BuildAuthorizationUrl(
        auth->redirect_uri, challenge, *state_token, auth->resource);
    if (presenter) {
      presenter(authorization_url);
    }

    auth->listener->StartWaitForCode(
        pike::EventLoop::Now() + config.authorize_timeout, *state_token,
        [auth](Result<std::string> code) {
          auth->HandleAuthCode(std::move(code));
        });

    return pike::AsyncOp{
        .op = outer_op,
        .cancel =
            [auth]() {
              Impl* impl = auth->owner.Get();
              if (impl == nullptr || auth->done) {
                return;
              }
              if (auth->listener != nullptr) {
                auth->listener->CancelWait();
                return;
              }
              auto cancel = std::move(auth->token_op.cancel);
              auth->token_op = {};
              if (cancel) {
                cancel();
              }
              auth->Finish(std::unexpected(impl->MakeError(
                  McpErrorKind::kCancelled, "Operation aborted")));
            },
    };
  }

  [[nodiscard]] std::string FormatBearerHeader() const {
    if (!credential.has_value() || credential->access_token.empty()) {
      return {};
    }
    return "Bearer " + credential->access_token;
  }

  [[nodiscard]] pike::AsyncOp StartPrepareBearerHeader(
      BearerCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    if (credential.has_value() && !credential->access_token.empty() &&
        detail::IsCredentialExpired(*credential, detail::NowUnixMillis())) {
      const auto weak = lifetime.Weak();
      pike::AsyncOp refresh_op = StartRefreshCredential(
          [weak, op, server = server_name,
           cb = std::move(on_complete)](McpResult<void> refreshed) mutable {
            if (cb) {
              if (!refreshed.has_value()) {
                cb(std::unexpected(std::move(refreshed.error())));
              } else if (Impl* self = weak.Get()) {
                cb(self->FormatBearerHeader());
              } else {
                cb(std::unexpected(McpProtocolError{
                    .kind = McpErrorKind::kCancelled,
                    .message = "Operation aborted",
                    .server = server,
                }));
              }
            }
            if (Impl* self = weak.Get()) {
              self->loop.Complete(op);
            }
          });
      return pike::AsyncOp{.op = op, .cancel = std::move(refresh_op.cancel)};
    }
    if (on_complete) {
      on_complete(FormatBearerHeader());
    }
    loop.Complete(op);
    return pike::AsyncOp{.op = op};
  }

  [[nodiscard]] pike::AsyncOp StartRecoverFromUnauthorized(
      RecoverCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    const auto weak = lifetime.Weak();
    auto wrapped = [weak, op,
                    cb = std::move(on_complete)](McpResult<void> res) mutable {
      if (cb) {
        cb(std::move(res));
      }
      if (Impl* self = weak.Get()) {
        self->loop.Complete(op);
      }
    };
    if (credential.has_value() && !credential->refresh_token.empty()) {
      pike::AsyncOp inner = StartRefreshCredential(std::move(wrapped));
      return pike::AsyncOp{.op = op, .cancel = std::move(inner.cancel)};
    }
    if (authorized_once) {
      wrapped(std::unexpected(AuthRequired(
          "stored MCP credentials were rejected and no refresh token is "
          "available")));
      return pike::AsyncOp{.op = op};
    }
    pike::AsyncOp inner = StartAuthorizeInteractive(std::move(wrapped));
    return pike::AsyncOp{.op = op, .cancel = std::move(inner.cancel)};
  }

  ~Impl() { lifetime.Invalidate(); }

  pike::EventLoop& loop;
  std::string server_name{};
  std::string server_url{};
  McpOAuthConfig config{};
  std::string store_path{};
  AuthorizationPresenter presenter{};
  pike::HttpClient http;
  std::optional<detail::CredentialRecord> credential{};
  bool authorized_once{false};
  pike::LifetimeOwner<Impl> lifetime{this};
};

pike::AsyncOp McpOAuthSession::StartOpen(
    pike::EventLoop& loop, std::string server_name, std::string server_url,
    McpOAuthConfig config, OpenCallback on_complete,
    std::string credential_store_path, AuthorizationPresenter presenter) {
  const pike::OpId op = loop.CreateOp();
  auto finish_now = [&loop, op, &on_complete](
                        McpResult<std::unique_ptr<McpOAuthSession>> result) {
    OpenCallback cb = std::move(on_complete);
    if (cb) {
      cb(std::move(result));
    }
    loop.Complete(op);
    return pike::AsyncOp{.op = op};
  };

  auto path =
      detail::ResolveCredentialStorePath(std::move(credential_store_path));
  if (!path.has_value()) {
    return finish_now(std::unexpected(McpProtocolError{
        .kind = McpErrorKind::kProtocolError,
        .message = path.error().message,
        .server = std::move(server_name),
    }));
  }
  auto stored_entries = detail::ReadCredentialStore(*path);
  if (!stored_entries.has_value()) {
    return finish_now(std::unexpected(McpProtocolError{
        .kind = McpErrorKind::kProtocolError,
        .message = stored_entries.error().message,
        .server = std::move(server_name),
    }));
  }

  auto impl = std::make_unique<Impl>(loop, std::move(server_name),
                                     std::move(server_url), std::move(config),
                                     std::move(*path), std::move(presenter));
  for (detail::CredentialRecord& entry : *stored_entries) {
    if (entry.server_url == impl->server_url) {
      impl->credential = std::move(entry);
      break;
    }
  }

  if (const auto& cred = impl->credential;
      cred.has_value() &&
      detail::IsCredentialExpired(*cred, detail::NowUnixMillis())) {
    if (cred->refresh_token.empty()) {
      impl->credential.reset();
    } else {
      // Keep the session alive while the proactive refresh is in flight;
      // defer completion onto a 0 ms timer so HttpClient unwinds before
      // destroying or transferring the session.
      auto session =
          std::make_unique<McpOAuthSession>(PassKey{}, std::move(impl));
      Impl* raw_impl = session->impl_.get();
      pike::AsyncOp refresh = raw_impl->StartRefreshCredential(
          [&loop, op, session = std::move(session),
           cb = std::move(on_complete)](McpResult<void> refreshed) mutable {
            (void)loop.ScheduleTimerAfter(
                pike::EventLoop::Milliseconds{0},
                [&loop, op, session = std::move(session), cb = std::move(cb),
                 refreshed = std::move(refreshed)]() mutable {
                  if (cb) {
                    if (!refreshed.has_value()) {
                      cb(std::unexpected(std::move(refreshed.error())));
                    } else {
                      cb(std::move(session));
                    }
                  }
                  session.reset();
                  loop.Complete(op);
                });
          });
      return pike::AsyncOp{.op = op, .cancel = std::move(refresh.cancel)};
    }
  }

  return finish_now(
      std::make_unique<McpOAuthSession>(PassKey{}, std::move(impl)));
}

McpOAuthSession::McpOAuthSession(PassKey, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

McpOAuthSession::~McpOAuthSession() = default;

pike::AsyncOp McpOAuthSession::StartPrepareBearerHeader(
    BearerCallback on_complete) {
  return impl_->StartPrepareBearerHeader(std::move(on_complete));
}

std::string McpOAuthSession::CurrentBearerHeader() const {
  return impl_->FormatBearerHeader();
}

pike::AsyncOp McpOAuthSession::StartRecoverFromUnauthorized(
    RecoverCallback on_complete) {
  return impl_->StartRecoverFromUnauthorized(std::move(on_complete));
}

McpProtocolError McpOAuthSession::AuthRequiredError(std::string message) const {
  return impl_->AuthRequired(std::move(message));
}

const McpOAuthConfig& McpOAuthSession::config() const noexcept {
  return impl_->config;
}

Result<bool> McpOAuthSession::RemoveCredential(
    std::string_view server_url, std::string credential_store_path) {
  return detail::RemoveCredentialFromStore(server_url,
                                           std::move(credential_store_path));
}

Result<bool> McpOAuthSession::HasCredential(std::string_view server_url,
                                            std::string credential_store_path) {
  return detail::HasCredentialInStore(server_url,
                                      std::move(credential_store_path));
}

}  // namespace pike::tools
