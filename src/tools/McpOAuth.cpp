#include "pike/tools/McpOAuth.hpp"

#include "pike/support/CurlDriver.hpp"

#include <glaze/glaze.hpp>

#include "pike/tools/McpCredentials.hpp"
#include "pike/tools/OAuthPkce.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tools {

namespace oauth_token_wire {
struct TokenWire {
  std::optional<std::string> access_token{};
  std::optional<std::string> refresh_token{};
  std::optional<std::string> token_type{};
  std::optional<std::string> scope{};
  std::optional<std::int64_t> expires_in{};
  std::optional<std::string> error{};
  std::optional<std::string> error_description{};
};
}  // namespace oauth_token_wire
using namespace oauth_token_wire;
namespace {

constexpr std::string_view kCallbackPage =
    "<!doctype html><html><body><h1>Authorization complete</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kFailurePage =
    "<!doctype html><html><body><h1>Authorization failed</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kNotFoundPage =
    "<!doctype html><html><body><p>Not found.</p></body></html>";

struct QueryPair {
  std::string key{};
  std::string value{};
};

// Splits `a=1&b=2` and percent-decodes both sides.
Result<std::vector<QueryPair>> ParseQuery(std::string_view query) {
  std::vector<QueryPair> pairs;
  std::size_t start = 0;
  while (start <= query.size()) {
    const std::size_t amp = query.find('&', start);
    const std::string_view entry = query.substr(
        start,
        amp == std::string_view::npos ? std::string_view::npos : amp - start);
    if (!entry.empty()) {
      const std::size_t equals = entry.find('=');
      const std::string_view raw_key = entry.substr(0, equals);
      const std::string_view raw_value = equals == std::string_view::npos
                                             ? std::string_view{}
                                             : entry.substr(equals + 1);
      auto key = PercentDecode(raw_key);
      if (!key.has_value()) {
        return std::unexpected(key.error());
      }
      auto value = PercentDecode(raw_value);
      if (!value.has_value()) {
        return std::unexpected(value.error());
      }
      pairs.push_back(
          QueryPair{.key = std::move(*key), .value = std::move(*value)});
    }
    if (amp == std::string_view::npos) {
      break;
    }
    start = amp + 1;
  }
  return pairs;
}

std::string_view QueryValue(const std::vector<QueryPair>& pairs,
                            std::string_view key) {
  for (const QueryPair& pair : pairs) {
    if (pair.key == key) {
      return pair.value;
    }
  }
  return {};
}

std::string ResponsePage(int status, std::string_view status_text,
                         std::string_view body) {
  std::string response = "HTTP/1.1 " + std::to_string(status) + " ";
  response.append(status_text);
  response += "\r\nContent-Type: text/html; charset=utf-8\r\n";
  response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  response += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
  response.append(body);
  return response;
}

}  // namespace

struct OAuthLoopbackListener::Impl {
  struct Connection {
    int fd{-1};
    std::string received{};
    std::string pending_write{};
    bool responded{false};
  };

  explicit Impl(pike::EventLoop& loop_ref) : loop(loop_ref) {}
  ~Impl() { CloseSockets(); }

  void CloseListener() noexcept {
    if (listen_fd >= 0) {
      (void)loop.RemoveFd(listen_fd);
      ::close(listen_fd);
      listen_fd = -1;
    }
  }

  void CloseConnection(int fd) noexcept {
    const auto it = connections.find(fd);
    if (it == connections.end()) {
      return;
    }
    (void)loop.RemoveFd(fd);
    ::close(fd);
    connections.erase(it);
  }

  void CloseSockets() noexcept {
    CloseListener();
    while (!connections.empty()) {
      CloseConnection(connections.begin()->first);
    }
  }

  void MaybeComplete() {
    if (!waiting || (!callback.has_value() && !failure.has_value()) ||
        op == 0) {
      return;
    }
    // Resolve only after the browser's completion page drained.
    for (const auto& [fd, conn] : connections) {
      (void)fd;
      if (conn.responded && !conn.pending_write.empty()) {
        return;
      }
    }
    CloseSockets();
    if (op != 0) {
      loop.Complete(op);
    }
  }

  void SetFailure(pike::Error error) {
    if (!failure.has_value()) {
      failure = std::move(error);
    }
    CloseListener();
  }

  void Respond(int fd, int status, std::string_view status_text,
               std::string_view body) {
    const auto it = connections.find(fd);
    if (it == connections.end()) {
      return;
    }
    Connection& conn = it->second;
    conn.responded = true;
    conn.pending_write = ResponsePage(status, status_text, body);
    Flush(fd);
  }

  void Flush(int fd) {
    const auto it = connections.find(fd);
    if (it == connections.end()) {
      return;
    }
    Connection& conn = it->second;
    while (!conn.pending_write.empty()) {
      const ssize_t n = ::send(conn.fd, conn.pending_write.data(),
                               conn.pending_write.size(), MSG_NOSIGNAL);
      if (n > 0) {
        conn.pending_write.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EAGAIN) {
        (void)loop.ModifyFd(conn.fd, EPOLLIN | EPOLLOUT);
        return;
      }
      CloseConnection(fd);
      return;
    }
    CloseConnection(fd);
    MaybeComplete();
  }

  void HandleCallback(int fd, std::string_view target) {
    const std::size_t question = target.find('?');
    const std::string_view path = target.substr(0, question);
    if (path != "/callback") {
      Respond(fd, 404, "Not Found", kNotFoundPage);
      return;
    }
    const std::string_view query = question == std::string_view::npos
                                       ? std::string_view{}
                                       : target.substr(question + 1);
    auto pairs = ParseQuery(query);
    if (!pairs.has_value()) {
      SetFailure(MakeError(
          ErrorCode::kAuthError,
          "OAuth redirect has a malformed query: " + pairs.error().message));
      Respond(fd, 400, "Bad Request", kFailurePage);
      return;
    }

    const std::string_view error = QueryValue(*pairs, "error");
    if (!error.empty()) {
      std::string message = "authorization server returned error '";
      message.append(error);
      message += "'";
      const std::string_view description =
          QueryValue(*pairs, "error_description");
      if (!description.empty()) {
        message += ": ";
        message.append(description);
      }
      SetFailure(MakeError(ErrorCode::kAuthError, std::move(message)));
      Respond(fd, 200, "OK", kFailurePage);
      return;
    }

    const std::string_view state = QueryValue(*pairs, "state");
    if (state != expected_state) {
      SetFailure(
          MakeError(ErrorCode::kAuthError,
                    "OAuth redirect state does not match the authorization "
                    "request"));
      Respond(fd, 400, "Bad Request", kFailurePage);
      return;
    }
    const std::string_view code = QueryValue(*pairs, "code");
    if (code.empty()) {
      SetFailure(MakeError(ErrorCode::kProtocolError,
                           "OAuth redirect is missing the authorization code"));
      Respond(fd, 400, "Bad Request", kFailurePage);
      return;
    }

    callback =
        OAuthCallback{.code = std::string{code}, .state = std::string{state}};
    CloseListener();
    Respond(fd, 200, "OK", kCallbackPage);
  }

  void ConnectionReady(int fd, std::uint32_t events) {
    const auto it = connections.find(fd);
    if (it == connections.end()) {
      return;
    }
    if ((events & (EPOLLERR | EPOLLHUP)) != 0 && (events & EPOLLIN) == 0) {
      CloseConnection(fd);
      return;
    }
    if ((events & EPOLLIN) != 0) {
      bool accepted = false;
      char buffer[4096];
      while (true) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n > 0) {
          it->second.received.append(buffer, static_cast<std::size_t>(n));
          continue;
        }
        if (n == 0) {
          accepted = true;
        }
        break;
      }
      if (!it->second.responded) {
        const std::size_t header_end = it->second.received.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          const std::string_view request{it->second.received.data(),
                                         header_end};
          const std::size_t line_end = request.find("\r\n");
          const std::string_view request_line = request.substr(0, line_end);
          const std::size_t first_space = request_line.find(' ');
          const std::size_t second_space =
              first_space == std::string_view::npos
                  ? std::string_view::npos
                  : request_line.find(' ', first_space + 1);
          const bool get = first_space != std::string_view::npos &&
                           request_line.substr(0, first_space) == "GET";
          if (!get || second_space == std::string_view::npos) {
            Respond(fd, 405, "Method Not Allowed", kNotFoundPage);
            return;
          }
          const std::string_view target = request_line.substr(
              first_space + 1, second_space - first_space - 1);
          HandleCallback(fd, target);
          return;
        }
      }
      if (accepted) {
        CloseConnection(fd);
        return;
      }
    }
    if ((events & EPOLLOUT) != 0) {
      Flush(fd);
    }
  }

  void AcceptReady() {
    while (listen_fd >= 0) {
      const int fd =
          ::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        return;
      }
      connections.emplace(fd, Connection{.fd = fd});
      const Status registered = loop.RegisterFd(
          fd, EPOLLIN,
          [this, fd](std::uint32_t events) { ConnectionReady(fd, events); });
      if (!registered.has_value()) {
        CloseConnection(fd);
      }
    }
  }

  [[nodiscard]] Result<OAuthCallback> WaitUntil(
      pike::EventLoop::Deadline deadline, std::string_view state) {
    if (wait_started) {
      return Fail(ErrorCode::kInvalidArgument,
                  "OAuth loopback listener already waited for a redirect");
    }
    if (listen_fd < 0) {
      return Fail(ErrorCode::kInvalidArgument,
                  "OAuth loopback listener is closed");
    }
    wait_started = true;
    expected_state = std::string{state};
    op = loop.CreateOp();
    waiting = true;

    const Status pumped = loop.RunUntil(op, deadline);
    if (!callback.has_value() && !failure.has_value()) {
      // The deadline expired (or the pump could not run): consume the
      // abandoned operation so the reactor registry never grows.
      CloseSockets();
      loop.Complete(op);
      (void)loop.RunUntil(op, pike::EventLoop::Now());
      op = 0;
      waiting = false;
      if (!pumped.has_value() && pumped.error().code != ErrorCode::kTimeout) {
        auto error = pumped.error();
        error.PushFrame(std::source_location::current());
        return std::unexpected(std::move(error));
      }
      if (cancelled) {
        return Fail(ErrorCode::kCancelled,
                    "OAuth loopback listener was closed");
      }
      return Fail(
          ErrorCode::kTimeout,
          "timed out waiting for the OAuth redirect on " + RedirectUri());
    }
    CloseSockets();
    op = 0;
    waiting = false;
    if (failure.has_value()) {
      return std::unexpected(*failure);
    }
    if (!callback.has_value()) {
      return Fail(ErrorCode::kInternal,
                  "OAuth loopback listener completed without callback");
    }
    return *callback;
  }

  [[nodiscard]] std::string RedirectUri() const {
    return "http://127.0.0.1:" + std::to_string(port) + "/callback";
  }

  pike::EventLoop& loop;
  int listen_fd{-1};
  std::uint16_t port{0};
  pike::OpId op{0};
  bool waiting{false};
  bool wait_started{false};
  bool cancelled{false};
  std::string expected_state{};
  std::optional<OAuthCallback> callback{};
  std::optional<pike::Error> failure{};
  std::map<int, Connection> connections{};
};

Result<OAuthLoopbackListener> OAuthLoopbackListener::Bind(
    pike::EventLoop& loop) {
  auto impl = std::make_unique<Impl>(loop);
  const int fd =
      ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError,
                "cannot create the OAuth loopback socket: " +
                    std::string{std::strerror(errno)});
  }
  int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      ::listen(fd, 8) != 0) {
    const int saved = errno;
    ::close(fd);
    return Fail(ErrorCode::kIoError,
                "cannot bind the OAuth loopback listener to 127.0.0.1: " +
                    std::string{std::strerror(saved)});
  }
  socklen_t length = sizeof(address);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
    const int saved = errno;
    ::close(fd);
    return Fail(ErrorCode::kIoError, "cannot read the OAuth loopback port: " +
                                         std::string{std::strerror(saved)});
  }
  impl->listen_fd = fd;
  impl->port = ntohs(address.sin_port);
  const Status registered = loop.RegisterFd(
      fd, EPOLLIN, [raw = impl.get()](std::uint32_t) { raw->AcceptReady(); });
  if (!registered.has_value()) {
    ::close(fd);
    impl->listen_fd = -1;
    return std::unexpected(registered.error());
  }
  OAuthLoopbackListener listener;
  listener.impl_ = std::move(impl);
  return listener;
}

OAuthLoopbackListener::~OAuthLoopbackListener() = default;
OAuthLoopbackListener::OAuthLoopbackListener(
    OAuthLoopbackListener&& other) noexcept = default;
OAuthLoopbackListener& OAuthLoopbackListener::operator=(
    OAuthLoopbackListener&& other) noexcept = default;

std::uint16_t OAuthLoopbackListener::port() const noexcept {
  return impl_ != nullptr ? impl_->port : 0;
}

std::string OAuthLoopbackListener::RedirectUri() const {
  return impl_ != nullptr ? impl_->RedirectUri() : std::string{};
}

bool OAuthLoopbackListener::listening() const noexcept {
  return impl_ != nullptr && impl_->listen_fd >= 0;
}

Result<OAuthCallback> OAuthLoopbackListener::WaitUntil(
    pike::EventLoop::Deadline deadline, std::string_view expected_state) {
  if (impl_ == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "OAuth loopback listener is not bound");
  }
  return impl_->WaitUntil(deadline, expected_state);
}

void OAuthLoopbackListener::Close() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  impl_->cancelled = true;
  impl_->CloseSockets();
  if (impl_->waiting && impl_->op != 0) {
    impl_->loop.Complete(impl_->op);
  }
}

// ---- Authorization-code + refresh-token client ----

namespace {

constexpr std::string_view kFormContentType =
    "application/x-www-form-urlencoded";

void AppendQuery(std::string& url, std::string_view key, std::string_view value,
                 bool first) {
  url += first ? '?' : '&';
  url += PercentEncode(key);
  url += '=';
  url += PercentEncode(value);
}

std::string FormField(std::string_view key, std::string_view value) {
  std::string field = PercentEncode(key);
  field += '=';
  field += PercentEncode(value);
  return field;
}

void AppendFormField(std::string& body, std::string_view key,
                     std::string_view value, bool first) {
  if (!first) {
    body += '&';
  }
  body += FormField(key, value);
}

}  // namespace

struct McpOAuthClient::Impl {
  Impl(pike::EventLoop& loop_ref, McpOAuthConfig oauth_config,
       AuthorizationPresenter authorization_presenter)
      : loop(loop_ref),
        config(std::move(oauth_config)),
        presenter(std::move(authorization_presenter)),
        driver(loop_ref) {}

  struct FormResponse {
    long status{0};
    std::string body{};
  };

  [[nodiscard]] Result<FormResponse> PostForm(std::string body) {
    struct Transfer {
      std::string body{};
      long status{0};
      bool done{false};
      pike::Error error{};
    } transfer;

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

    auto started = driver.Start(
        std::move(request),
        {.on_body =
             [&transfer](std::string_view chunk) {
               transfer.body.append(chunk);
             },
         .on_complete =
             [&transfer](pike::OpId, const pike::HttpTransferResult& result) {
               transfer.done = true;
               transfer.status = result.http_status;
               transfer.error = result.error;
             }});
    if (!started.has_value()) {
      return std::unexpected(started.error());
    }
    const pike::OpId op = *started;
    const pike::Status pumped =
        loop.RunUntil(op, pike::EventLoop::Now() + config.token_timeout +
                              std::chrono::seconds{1});
    if (!transfer.done) {
      if (pumped.has_value() ||
          pumped.error().code == pike::ErrorCode::kTimeout) {
        (void)driver.Cancel(op);
        return Fail(ErrorCode::kTimeout, "OAuth token endpoint '" +
                                             config.token_endpoint +
                                             "' did not respond in time");
      }
      return std::unexpected(pumped.error());
    }
    if (transfer.error.code != ErrorCode::kUnknown) {
      return std::unexpected(transfer.error);
    }
    return FormResponse{.status = transfer.status,
                        .body = std::move(transfer.body)};
  }

  [[nodiscard]] Result<McpOAuthTokens> ParseTokenResponse(
      const FormResponse& response) const {
    constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
    TokenWire wire;
    const auto parse_status = glz::read<kReadOpts>(wire, response.body);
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
    McpOAuthTokens tokens;
    tokens.access_token = *wire.access_token;
    if (wire.refresh_token.has_value()) {
      tokens.refresh_token = *wire.refresh_token;
    }
    if (wire.token_type.has_value() && !wire.token_type->empty()) {
      tokens.token_type = *wire.token_type;
    }
    if (wire.scope.has_value()) {
      tokens.scope = *wire.scope;
    }
    if (wire.expires_in.has_value() && *wire.expires_in > 0) {
      tokens.expires_at_unix_ms =
          McpCredentialStore::NowUnixMillis() + *wire.expires_in * 1000;
    }
    return tokens;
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

  [[nodiscard]] std::string BuildAuthorizationUrl(
      std::string_view redirect_uri, std::string_view challenge,
      std::string_view state, std::string_view resource) const {
    std::string url = config.authorization_endpoint;
    bool first = url.find('?') == std::string::npos;
    AppendQuery(url, "response_type", "code", first);
    AppendQuery(url, "client_id", config.client_id, false);
    AppendQuery(url, "redirect_uri", redirect_uri, false);
    AppendQuery(url, "code_challenge", challenge, false);
    AppendQuery(url, "code_challenge_method", "S256", false);
    AppendQuery(url, "state", state, false);
    if (!config.scope.empty()) {
      AppendQuery(url, "scope", config.scope, false);
    }
    if (!resource.empty()) {
      AppendQuery(url, "resource", resource, false);
    }
    return url;
  }

  [[nodiscard]] Result<McpOAuthTokens> Authorize(
      std::string_view resource_url) {
    const Status valid = Validate(true);
    if (!valid.has_value()) {
      return std::unexpected(valid.error());
    }
    auto verifier = GenerateCodeVerifier();
    if (!verifier.has_value()) {
      return std::unexpected(verifier.error());
    }
    auto state = GenerateOAuthState();
    if (!state.has_value()) {
      return std::unexpected(state.error());
    }
    auto listener = OAuthLoopbackListener::Bind(loop);
    if (!listener.has_value()) {
      return std::unexpected(listener.error());
    }
    const std::string redirect_uri = listener->RedirectUri();
    const std::string challenge = PkceCodeChallenge(*verifier);
    const std::string resource =
        config.resource.empty() ? std::string{resource_url} : config.resource;

    const std::string authorization_url =
        BuildAuthorizationUrl(redirect_uri, challenge, *state, resource);
    if (presenter) {
      presenter(authorization_url);
    }

    auto callback = listener->WaitUntil(
        pike::EventLoop::Now() + config.authorize_timeout, *state);
    if (!callback.has_value()) {
      return std::unexpected(callback.error());
    }

    std::string form;
    AppendFormField(form, "grant_type", "authorization_code", true);
    AppendFormField(form, "code", callback->code, false);
    AppendFormField(form, "redirect_uri", redirect_uri, false);
    AppendFormField(form, "client_id", config.client_id, false);
    AppendFormField(form, "code_verifier", *verifier, false);
    if (!resource.empty()) {
      AppendFormField(form, "resource", resource, false);
    }
    auto response = PostForm(std::move(form));
    if (!response.has_value()) {
      return std::unexpected(response.error());
    }
    return ParseTokenResponse(*response);
  }

  [[nodiscard]] Result<McpOAuthTokens> Refresh(std::string_view refresh_token,
                                               std::string_view resource_url) {
    const Status valid = Validate(false);
    if (!valid.has_value()) {
      return std::unexpected(valid.error());
    }
    if (refresh_token.empty()) {
      return Fail(ErrorCode::kAuthError,
                  "cannot refresh an MCP token: no refresh token is stored");
    }
    const std::string resource =
        config.resource.empty() ? std::string{resource_url} : config.resource;
    std::string form;
    AppendFormField(form, "grant_type", "refresh_token", true);
    AppendFormField(form, "refresh_token", refresh_token, false);
    AppendFormField(form, "client_id", config.client_id, false);
    if (!resource.empty()) {
      AppendFormField(form, "resource", resource, false);
    }
    auto response = PostForm(std::move(form));
    if (!response.has_value()) {
      return std::unexpected(response.error());
    }
    return ParseTokenResponse(*response);
  }

  pike::EventLoop& loop;
  McpOAuthConfig config{};
  AuthorizationPresenter presenter{};
  pike::CurlDriver driver;
};

McpOAuthClient::McpOAuthClient(pike::EventLoop& loop, McpOAuthConfig config,
                               AuthorizationPresenter presenter)
    : impl_(std::make_unique<Impl>(loop, std::move(config),
                                   std::move(presenter))) {}

McpOAuthClient::~McpOAuthClient() = default;

Result<McpOAuthTokens> McpOAuthClient::Authorize(
    std::string_view resource_url) {
  return impl_->Authorize(resource_url);
}

Result<McpOAuthTokens> McpOAuthClient::Refresh(std::string_view refresh_token,
                                               std::string_view resource_url) {
  return impl_->Refresh(refresh_token, resource_url);
}

const McpOAuthConfig& McpOAuthClient::config() const noexcept {
  return impl_->config;
}

}  // namespace pike::tools
