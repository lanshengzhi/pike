#include "McpOAuth.hpp"

#include "McpAsync.hpp"
#include "McpOAuthLoopback.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

namespace mcp_oauth_wire {

struct CredentialRecord {
  std::string server_url{};
  std::string access_token{};
  std::string refresh_token{};
  std::string token_type{"Bearer"};
  std::string scope{};
  std::int64_t expires_at_unix_ms{0};
  std::string client_id{};
};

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

using mcp_oauth_wire::CredentialRecord;

constexpr std::string_view kFormContentType =
    "application/x-www-form-urlencoded";
constexpr std::size_t kMaxOAuthResponseBytes = std::size_t{1} << 20;
constexpr std::chrono::seconds kRefreshSkew{30};

// --- PKCE & URL encoding ---

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out = pike::Base64Encode(bytes);
  while (!out.empty() && out.back() == '=') out.pop_back();
  for (char& ch : out) {
    if (ch == '+')
      ch = '-';
    else if (ch == '/')
      ch = '_';
  }
  return out;
}

Result<void> FillRandom(std::span<std::uint8_t> out) {
  std::size_t filled = 0;
  while (filled < out.size()) {
    const ssize_t n = ::getrandom(out.data() + filled, out.size() - filled, 0);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  if (filled == out.size()) return Ok();
  pike::UniqueFd fd{::open("/dev/urandom", O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    return Fail(ErrorCode::kIoError,
                "cannot read randomness for the OAuth flow: " +
                    std::string{std::strerror(errno)});
  }
  while (filled < out.size()) {
    const ssize_t n =
        ::read(fd.Get(), out.data() + filled, out.size() - filled);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    return Fail(ErrorCode::kIoError,
                "cannot read randomness for the OAuth flow: " +
                    std::string{std::strerror(errno)});
  }
  return Ok();
}

Result<std::string> GenerateCodeVerifier() {
  std::array<std::uint8_t, 32> bytes{};
  PIKE_TRY(FillRandom(bytes));
  return Base64UrlEncode(bytes);
}

Result<std::string> GenerateOAuthState() {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::array<std::uint8_t, 16> bytes{};
  PIKE_TRY(FillRandom(bytes));
  std::string out;
  out.reserve(32U);
  for (const std::uint8_t b : bytes) {
    out.push_back(kHex[(b >> 4U) & 0x0fU]);
    out.push_back(kHex[b & 0x0fU]);
  }
  return out;
}

std::string PercentEncode(std::string_view text) {
  static constexpr std::string_view kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size());
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
        c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4U) & 0x0fU]);
      out.push_back(kHex[c & 0x0fU]);
    }
  }
  return out;
}

void AppendParam(std::string& dst, std::string_view key, std::string_view val,
                 char sep) {
  if (sep != '\0') dst.push_back(sep);
  dst += PercentEncode(key);
  dst.push_back('=');
  dst += PercentEncode(val);
}

// --- Credential Store (mode 0600) ---

std::int64_t NowUnixMillis() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool IsCredentialExpired(const CredentialRecord& cred,
                         std::int64_t now_ms) noexcept {
  if (cred.expires_at_unix_ms == 0) return false;
  const std::int64_t skew =
      std::chrono::duration_cast<std::chrono::milliseconds>(kRefreshSkew)
          .count();
  return cred.expires_at_unix_ms <= now_ms + skew;
}

Result<std::string> ResolveCredentialStorePath(std::string explicit_path) {
  if (!explicit_path.empty()) return explicit_path;
  if (const char* env = std::getenv("PIKE_MCP_CREDENTIALS");
      env != nullptr && env[0] != '\0') {
    return std::string{env};
  }
  if (const auto dir = pike::config::DefaultDataDir(); dir.has_value()) {
    return pike::config::McpCredentialsPath(*dir);
  }
  return Fail(ErrorCode::kNotFound,
              "cannot resolve an MCP credential store path: set "
              "PIKE_MCP_CREDENTIALS, PIKE_DATA_DIR, XDG_DATA_HOME, or HOME");
}

bool McpOAuthReadStrField(pike::json::View obj, std::string_view key,
                          std::string& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) return true;
  const auto s = v.AsString();
  if (!s.has_value()) return false;
  out = std::string{*s};
  return true;
}

bool McpOAuthReadOptStrField(pike::json::View obj, std::string_view key,
                             std::optional<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return true;
  const auto s = v.AsString();
  if (!s.has_value()) return false;
  out = std::string{*s};
  return true;
}

bool McpOAuthParseTokenWire(std::string_view body,
                            mcp_oauth_wire::TokenResponseWire& out) {
  auto doc = pike::json::ParseDoc(body);
  if (!doc.has_value()) return false;
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) return false;
  if (!McpOAuthReadOptStrField(root, "access_token", out.access_token) ||
      !McpOAuthReadOptStrField(root, "refresh_token", out.refresh_token) ||
      !McpOAuthReadOptStrField(root, "token_type", out.token_type) ||
      !McpOAuthReadOptStrField(root, "scope", out.scope) ||
      !McpOAuthReadOptStrField(root, "error", out.error) ||
      !McpOAuthReadOptStrField(root, "error_description",
                               out.error_description)) {
    return false;
  }
  if (const pike::json::View exp = root.Find("expires_in");
      exp && !exp.IsNull()) {
    const auto n = exp.AsInt64();
    if (!n.has_value()) return false;
    out.expires_in = n;
  }
  return true;
}

Result<std::vector<CredentialRecord>> ReadCredentialStore(
    const std::string& path) {
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    if (content.error().code == ErrorCode::kNotFound) {
      return std::vector<CredentialRecord>{};
    }
    return Fail(ErrorCode::kIoError, "cannot read MCP credential store '" +
                                         path +
                                         "': " + content.error().message);
  }
  if (content->empty()) return std::vector<CredentialRecord>{};
  auto doc = pike::json::ParseDoc(*content);
  if (!doc.has_value()) {
    return Fail(ErrorCode::kParseError, "malformed MCP credential store '" +
                                            path + "': " + doc.error().message);
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return Fail(ErrorCode::kParseError, "malformed MCP credential store '" +
                                            path + "': expected JSON object");
  }
  std::vector<CredentialRecord> credentials;
  if (const pike::json::View creds_v = root.Find("credentials"); creds_v) {
    if (!creds_v.IsArray()) {
      return Fail(ErrorCode::kParseError,
                  "malformed MCP credential store '" + path +
                      "': \"credentials\" must be an array");
    }
    credentials.reserve(creds_v.Size());
    for (auto it = creds_v.ArrayIter(); it.Next();) {
      const pike::json::View item = it.Value();
      if (!item.IsObject()) {
        return Fail(ErrorCode::kParseError,
                    "malformed MCP credential store '" + path +
                        "': credential entry must be an object");
      }
      CredentialRecord rec;
      if (!McpOAuthReadStrField(item, "server_url", rec.server_url) ||
          !McpOAuthReadStrField(item, "access_token", rec.access_token) ||
          !McpOAuthReadStrField(item, "refresh_token", rec.refresh_token) ||
          !McpOAuthReadStrField(item, "token_type", rec.token_type) ||
          !McpOAuthReadStrField(item, "scope", rec.scope) ||
          !McpOAuthReadStrField(item, "client_id", rec.client_id)) {
        return Fail(ErrorCode::kParseError,
                    "malformed MCP credential store '" + path +
                        "': invalid credential string field");
      }
      if (const pike::json::View exp = item.Find("expires_at_unix_ms"); exp) {
        const auto n = exp.AsInt64();
        if (!n.has_value()) {
          return Fail(ErrorCode::kParseError,
                      "malformed MCP credential store '" + path +
                          "': \"expires_at_unix_ms\" must be an integer");
        }
        rec.expires_at_unix_ms = *n;
      }
      if (rec.server_url.empty()) {
        return Fail(ErrorCode::kParseError,
                    "malformed MCP credential store '" + path +
                        "': entry is missing \"server_url\"");
      }
      if (rec.token_type.empty()) rec.token_type = "Bearer";
      credentials.push_back(std::move(rec));
    }
  }
  return credentials;
}

Status WriteCredentialStore(const std::string& path,
                            const std::vector<CredentialRecord>& creds) {
  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("credentials");
  for (const CredentialRecord& c : creds) {
    w.BeginObject();
    w.Field("server_url", c.server_url);
    w.Field("access_token", c.access_token);
    w.Field("refresh_token", c.refresh_token);
    w.Field("token_type", c.token_type);
    w.Field("scope", c.scope);
    w.Field("expires_at_unix_ms", c.expires_at_unix_ms);
    w.Field("client_id", c.client_id);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  const std::string json = w.Finish();
  if (json.empty()) {
    return Fail(ErrorCode::kInternal, "failed to encode MCP credential store");
  }
  return pike::WriteFileAtomically(path, json,
                                   {.mode = 0600,
                                    .enforce_mode = true,
                                    .create_parent_dirs = true,
                                    .parent_dir_mode = 0700,
                                    .fsync = true,
                                    .label = "MCP credential store"});
}

Status UpsertCredentialOnDisk(const std::string& path,
                              const CredentialRecord& updated) {
  PIKE_ASSIGN_OR_RETURN(auto creds, ReadCredentialStore(path));
  bool replaced = false;
  for (CredentialRecord& e : creds) {
    if (e.server_url == updated.server_url) {
      e = updated;
      replaced = true;
      break;
    }
  }
  if (!replaced) creds.push_back(updated);
  return WriteCredentialStore(path, creds);
}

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
  ~Impl() { lifetime.Invalidate(); }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  McpProtocolError MakeError(McpErrorKind kind, std::string msg) const {
    return {.kind = kind, .message = std::move(msg), .server = server_name};
  }

  McpProtocolError AuthRequired(std::string msg, long status = 0) const {
    McpProtocolError err =
        MakeError(McpErrorKind::kAuthRequired, std::move(msg));
    err.http_status = status;
    if (!config.authorization_endpoint.empty()) {
      err.authorization_url = config.authorization_endpoint;
      err.message += " Re-authenticate at " + err.authorization_url;
    }
    return err;
  }

  McpProtocolError MapTokenError(const pike::Error& error) const {
    McpErrorKind kind = McpErrorKind::kProtocolError;
    if (error.code == ErrorCode::kCancelled)
      kind = McpErrorKind::kCancelled;
    else if (error.code == ErrorCode::kTimeout)
      kind = McpErrorKind::kTimeout;
    else if (error.code == ErrorCode::kNetworkError) {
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

  Status Validate(bool needs_auth_endpoint) const {
    if (config.client_id.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing \"client_id\"");
    }
    if (config.token_endpoint.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing \"token_endpoint\"");
    }
    if (needs_auth_endpoint && config.authorization_endpoint.empty()) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP OAuth configuration is missing \"authorization_endpoint\"");
    }
    if (config.authorize_timeout.count() <= 0 ||
        config.token_timeout.count() <= 0) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth timeouts must be positive");
    }
    return Ok();
  }

  std::string ResourceIndicator() const {
    return config.resource.empty() ? server_url : config.resource;
  }

  std::string BuildAuthorizationUrl(std::string_view redirect_uri,
                                    std::string_view challenge,
                                    std::string_view state,
                                    std::string_view resource) const {
    std::string url = config.authorization_endpoint;
    const char first = (url.find('?') == std::string::npos) ? '?' : '&';
    AppendParam(url, "response_type", "code", first);
    AppendParam(url, "client_id", config.client_id, '&');
    AppendParam(url, "redirect_uri", redirect_uri, '&');
    AppendParam(url, "code_challenge", challenge, '&');
    AppendParam(url, "code_challenge_method", "S256", '&');
    AppendParam(url, "state", state, '&');
    if (!config.scope.empty()) AppendParam(url, "scope", config.scope, '&');
    if (!resource.empty()) AppendParam(url, "resource", resource, '&');
    return url;
  }

  pike::AsyncOp StartPostForm(
      std::string body,
      std::move_only_function<void(Result<FormResponse>)> on_complete) {
    pike::HttpRequest req;
    req.method = "POST";
    req.url = config.token_endpoint;
    req.headers = {
        {.name = "Content-Type", .value = std::string{kFormContentType}},
        {.name = "Accept", .value = "application/json"},
    };
    req.body = std::move(body);
    req.connect_timeout = config.token_timeout;
    req.total_timeout = config.token_timeout;

    auto holder =
        std::make_shared<std::move_only_function<void(Result<FormResponse>)>>(
            std::move(on_complete));
    auto started = http.StartBuffered(
        std::move(req), kMaxOAuthResponseBytes,
        [holder](Result<pike::HttpResponse> resp) {
          auto cb = std::move(*holder);
          if (!cb) return;
          if (!resp.has_value()) {
            cb(std::unexpected(std::move(resp.error())));
            return;
          }
          if (resp->truncated) {
            cb(Fail(ErrorCode::kProtocolError,
                    "OAuth token endpoint response exceeded " +
                        std::to_string(kMaxOAuthResponseBytes) + " bytes"));
            return;
          }
          cb(FormResponse{.status = resp->http_status,
                          .body = std::move(resp->body)});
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
              if (Impl* s = weak.Get()) (void)s->http.Cancel(op);
            },
    };
  }

  Result<CredentialRecord> ParseTokenResponse(const FormResponse& resp,
                                              std::string prev_refresh) const {
    mcp_oauth_wire::TokenResponseWire wire;
    const bool parsed = McpOAuthParseTokenWire(resp.body, wire);
    if (resp.status < 200 || resp.status >= 300) {
      std::string msg =
          "OAuth token endpoint returned HTTP " + std::to_string(resp.status);
      if (parsed && wire.error.has_value() && !wire.error->empty()) {
        msg += " (error '" + *wire.error + "'";
        if (wire.error_description.has_value() &&
            !wire.error_description->empty()) {
          msg += ": " + *wire.error_description;
        }
        msg += ")";
      }
      ErrorCode code = ErrorCode::kUpstreamBadRequest;
      if (resp.status == 400 || resp.status == 401 || resp.status == 403) {
        code = ErrorCode::kAuthError;
      } else if (resp.status == 429) {
        code = ErrorCode::kRateLimited;
      } else if (resp.status >= 500) {
        code = ErrorCode::kUpstreamServerError;
      }
      return Fail(code, std::move(msg))
          .WithSysOrHttpCode(static_cast<std::int64_t>(resp.status));
    }
    if (!parsed) {
      return Fail(
          ErrorCode::kProtocolError,
          "OAuth token endpoint returned a non-JSON body: " + resp.body);
    }
    if (!wire.access_token.has_value() || wire.access_token->empty()) {
      return Fail(ErrorCode::kProtocolError,
                  "OAuth token response is missing \"access_token\"");
    }
    CredentialRecord updated{
        .server_url = server_url,
        .access_token = *wire.access_token,
        .refresh_token =
            (wire.refresh_token.has_value() && !wire.refresh_token->empty())
                ? *wire.refresh_token
                : std::move(prev_refresh),
        .token_type = (wire.token_type.has_value() && !wire.token_type->empty())
                          ? *wire.token_type
                          : "Bearer",
        .scope = wire.scope.value_or(std::string{}),
        .expires_at_unix_ms =
            (wire.expires_in.has_value() && *wire.expires_in > 0)
                ? (NowUnixMillis() + *wire.expires_in * 1000)
                : 0,
        .client_id = config.client_id,
    };
    return updated;
  }

  McpResult<void> PersistCredential(CredentialRecord updated) {
    if (const Status saved = UpsertCredentialOnDisk(store_path, updated);
        !saved.has_value()) {
      return std::unexpected(MakeError(
          McpErrorKind::kProtocolError,
          "cannot persist MCP credentials: " + saved.error().message));
    }
    credential = std::move(updated);
    return {};
  }

  McpResult<void> FinishTokenExchange(Result<FormResponse> resp,
                                      std::string prev_refresh,
                                      std::string_view auth_fail_prefix,
                                      bool mark_authorized) {
    if (!resp.has_value()) {
      return std::unexpected(MapTokenError(resp.error()));
    }
    auto parsed = ParseTokenResponse(*resp, std::move(prev_refresh));
    if (!parsed.has_value()) {
      const pike::Error& err = parsed.error();
      if (err.code == ErrorCode::kAuthError ||
          err.code == ErrorCode::kUpstreamBadRequest) {
        return std::unexpected(
            AuthRequired(std::string{auth_fail_prefix} + err.message,
                         static_cast<long>(err.sys_or_http_code)));
      }
      return std::unexpected(MapTokenError(err));
    }
    if (mark_authorized) authorized_once = true;
    return PersistCredential(std::move(*parsed));
  }

  static pike::Task<McpResult<void>> RunRefresh(pike::WeakHandle<Impl> owner,
                                                std::string server) {
    Impl* self = owner.Get();
    if (self == nullptr) {
      co_return std::unexpected(
          McpProtocolError{.kind = McpErrorKind::kCancelled,
                           .message = "Operation aborted",
                           .server = server});
    }
    if (!self->credential.has_value()) {
      co_return std::unexpected(
          self->AuthRequired("no refreshable MCP credential is stored"));
    }
    if (self->credential->refresh_token.empty()) {
      co_return std::unexpected(
          self->AuthRequired("the stored MCP credential has no refresh token"));
    }
    if (const Status v = self->Validate(false); !v.has_value()) {
      co_return std::unexpected(
          self->MakeError(McpErrorKind::kProtocolError, v.error().message));
    }
    const std::string prev_refresh = self->credential->refresh_token;
    const std::string resource = self->ResourceIndicator();
    std::string form;
    AppendParam(form, "grant_type", "refresh_token", '\0');
    AppendParam(form, "refresh_token", prev_refresh, '&');
    AppendParam(form, "client_id", self->config.client_id, '&');
    if (!resource.empty()) AppendParam(form, "resource", resource, '&');

    auto resp = co_await detail::AwaitOp<Result<FormResponse>>(
        [self, form = std::move(form)](auto cb) mutable {
          return self->StartPostForm(std::move(form), std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) {
      co_return std::unexpected(
          McpProtocolError{.kind = McpErrorKind::kCancelled,
                           .message = "Operation aborted",
                           .server = server});
    }
    co_return self->FinishTokenExchange(
        std::move(resp), prev_refresh,
        "automatic MCP token refresh failed: ", false);
  }

  static pike::Task<McpResult<void>> RunAuthorizeInteractive(
      pike::WeakHandle<Impl> owner, std::string server) {
    Impl* self = owner.Get();
    if (self == nullptr) {
      co_return std::unexpected(
          McpProtocolError{.kind = McpErrorKind::kCancelled,
                           .message = "Operation aborted",
                           .server = server});
    }
    if (const Status v = self->Validate(true); !v.has_value()) {
      co_return std::unexpected(
          self->MakeError(McpErrorKind::kProtocolError, v.error().message));
    }
    auto verifier = GenerateCodeVerifier();
    if (!verifier.has_value()) {
      co_return std::unexpected(self->MapTokenError(verifier.error()));
    }
    auto state_token = GenerateOAuthState();
    if (!state_token.has_value()) {
      co_return std::unexpected(self->MapTokenError(state_token.error()));
    }
    auto listener = detail::LoopbackListener::Bind(self->loop);
    if (!listener.has_value()) {
      co_return std::unexpected(self->MapTokenError(listener.error()));
    }
    const std::string redirect_uri = (*listener)->RedirectUri();
    const std::string resource = self->ResourceIndicator();
    const std::string challenge =
        Base64UrlEncode(pike::Sha256Digest(*verifier));
    if (self->presenter) {
      self->presenter(self->BuildAuthorizationUrl(redirect_uri, challenge,
                                                  *state_token, resource));
    }
    auto code = co_await detail::AwaitOp<Result<std::string>>(
        [l = listener->get(),
         deadline = pike::EventLoop::Now() + self->config.authorize_timeout,
         state = *state_token](auto cb) -> pike::AsyncOp {
          l->StartWaitForCode(deadline, state, std::move(cb));
          return pike::AsyncOp{.cancel = [l]() { l->CancelWait(); }};
        });
    (*listener).reset();
    self = owner.Get();
    if (self == nullptr) {
      co_return std::unexpected(
          McpProtocolError{.kind = McpErrorKind::kCancelled,
                           .message = "Operation aborted",
                           .server = server});
    }
    if (!code.has_value()) {
      if (code.error().code == ErrorCode::kAuthError) {
        co_return std::unexpected(self->AuthRequired(
            "MCP OAuth authorization failed: " + code.error().message));
      }
      co_return std::unexpected(self->MapTokenError(code.error()));
    }
    std::string form;
    AppendParam(form, "grant_type", "authorization_code", '\0');
    AppendParam(form, "code", *code, '&');
    AppendParam(form, "redirect_uri", redirect_uri, '&');
    AppendParam(form, "client_id", self->config.client_id, '&');
    AppendParam(form, "code_verifier", *verifier, '&');
    if (!resource.empty()) AppendParam(form, "resource", resource, '&');

    auto resp = co_await detail::AwaitOp<Result<FormResponse>>(
        [self, form = std::move(form)](auto cb) mutable {
          return self->StartPostForm(std::move(form), std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) {
      co_return std::unexpected(
          McpProtocolError{.kind = McpErrorKind::kCancelled,
                           .message = "Operation aborted",
                           .server = server});
    }
    co_return self->FinishTokenExchange(
        std::move(resp), {}, "MCP OAuth authorization failed: ", true);
  }

  std::string FormatBearerHeader() const {
    if (!credential.has_value() || credential->access_token.empty()) return {};
    return "Bearer " + credential->access_token;
  }

  static pike::Task<McpResult<std::string>> RunPrepareBearer(
      pike::WeakHandle<Impl> owner, std::string server) {
    Impl* self = owner.Get();
    if (self == nullptr) {
      co_return std::unexpected(
          McpProtocolError{.kind = McpErrorKind::kCancelled,
                           .message = "Operation aborted",
                           .server = server});
    }
    if (self->credential.has_value() &&
        !self->credential->access_token.empty() &&
        IsCredentialExpired(*self->credential, NowUnixMillis())) {
      auto refreshed = co_await RunRefresh(owner, server);
      if (!refreshed.has_value()) {
        co_return std::unexpected(std::move(refreshed.error()));
      }
      self = owner.Get();
      if (self == nullptr) {
        co_return std::unexpected(
            McpProtocolError{.kind = McpErrorKind::kCancelled,
                             .message = "Operation aborted",
                             .server = server});
      }
    }
    co_return self->FormatBearerHeader();
  }

  pike::AsyncOp StartPrepareBearerHeader(BearerCallback on_complete) {
    const auto weak = lifetime.Weak();
    const std::string server = server_name;
    return detail::LaunchCancelableTask<McpResult<std::string>>(
        loop, RunPrepareBearer(weak, server), std::move(on_complete),
        [server]() -> McpResult<std::string> {
          return std::unexpected(
              McpProtocolError{.kind = McpErrorKind::kCancelled,
                               .message = "Operation aborted",
                               .server = server});
        });
  }

  pike::AsyncOp StartRecoverFromUnauthorized(RecoverCallback on_complete) {
    const auto weak = lifetime.Weak();
    const std::string server = server_name;
    if (credential.has_value() && !credential->refresh_token.empty()) {
      return detail::LaunchCancelableTask<McpResult<void>>(
          loop, RunRefresh(weak, server), std::move(on_complete),
          [server]() -> McpResult<void> {
            return std::unexpected(
                McpProtocolError{.kind = McpErrorKind::kCancelled,
                                 .message = "Operation aborted",
                                 .server = server});
          });
    }
    if (authorized_once) {
      return detail::CompleteNow<McpResult<void>>(
          loop, on_complete,
          std::unexpected(AuthRequired(
              "stored MCP credentials were rejected and no refresh token is "
              "available")));
    }
    return detail::LaunchCancelableTask<McpResult<void>>(
        loop, RunAuthorizeInteractive(weak, server), std::move(on_complete),
        [server]() -> McpResult<void> {
          return std::unexpected(
              McpProtocolError{.kind = McpErrorKind::kCancelled,
                               .message = "Operation aborted",
                               .server = server});
        });
  }

  pike::EventLoop& loop;
  std::string server_name{};
  std::string server_url{};
  McpOAuthConfig config{};
  std::string store_path{};
  AuthorizationPresenter presenter{};
  pike::HttpClient http;
  std::optional<CredentialRecord> credential{};
  bool authorized_once{false};
  pike::LifetimeOwner<Impl> lifetime{this};
};

pike::AsyncOp McpOAuthSession::StartOpen(
    pike::EventLoop& loop, std::string server_name, std::string server_url,
    McpOAuthConfig config, OpenCallback on_complete,
    std::string credential_store_path, AuthorizationPresenter presenter) {
  auto path = ResolveCredentialStorePath(std::move(credential_store_path));
  if (!path.has_value()) {
    return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
        loop, on_complete,
        std::unexpected(McpProtocolError{.kind = McpErrorKind::kProtocolError,
                                         .message = path.error().message,
                                         .server = std::move(server_name)}));
  }
  auto stored = ReadCredentialStore(*path);
  if (!stored.has_value()) {
    return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
        loop, on_complete,
        std::unexpected(McpProtocolError{.kind = McpErrorKind::kProtocolError,
                                         .message = stored.error().message,
                                         .server = std::move(server_name)}));
  }
  auto impl = std::make_unique<Impl>(loop, std::move(server_name),
                                     std::move(server_url), std::move(config),
                                     std::move(*path), std::move(presenter));
  for (CredentialRecord& e : *stored) {
    if (e.server_url == impl->server_url) {
      impl->credential = std::move(e);
      break;
    }
  }
  if (const auto& cred = impl->credential;
      cred.has_value() && IsCredentialExpired(*cred, NowUnixMillis())) {
    if (cred->refresh_token.empty()) {
      impl->credential.reset();
    } else {
      auto session =
          std::make_unique<McpOAuthSession>(PassKey{}, std::move(impl));
      const std::string server = session->impl_->server_name;
      auto run = [](pike::EventLoop& lp, std::unique_ptr<McpOAuthSession> sess,
                    std::string srv)
          -> pike::Task<McpResult<std::unique_ptr<McpOAuthSession>>> {
        auto refreshed =
            co_await Impl::RunRefresh(sess->impl_->lifetime.Weak(), srv);
        (void)co_await pike::Sleep(lp, pike::EventLoop::Milliseconds{0});
        if (!refreshed.has_value()) {
          co_return std::unexpected(std::move(refreshed.error()));
        }
        co_return std::move(sess);
      };
      return detail::LaunchCancelableTask<
          McpResult<std::unique_ptr<McpOAuthSession>>>(
          loop, run(loop, std::move(session), server), std::move(on_complete),
          [server]() -> McpResult<std::unique_ptr<McpOAuthSession>> {
            return std::unexpected(
                McpProtocolError{.kind = McpErrorKind::kCancelled,
                                 .message = "Operation aborted",
                                 .server = server});
          });
    }
  }
  return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
      loop, on_complete,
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
  PIKE_ASSIGN_OR_RETURN(
      const std::string path,
      ResolveCredentialStorePath(std::move(credential_store_path)));
  PIKE_ASSIGN_OR_RETURN(auto creds, ReadCredentialStore(path));
  const std::size_t before = creds.size();
  creds.erase(std::remove_if(creds.begin(), creds.end(),
                             [server_url](const CredentialRecord& e) {
                               return e.server_url == server_url;
                             }),
              creds.end());
  if (creds.size() == before) return false;
  PIKE_TRY(WriteCredentialStore(path, creds));
  return true;
}

Result<bool> McpOAuthSession::HasCredential(std::string_view server_url,
                                            std::string credential_store_path) {
  PIKE_ASSIGN_OR_RETURN(
      const std::string path,
      ResolveCredentialStorePath(std::move(credential_store_path)));
  PIKE_ASSIGN_OR_RETURN(const auto creds, ReadCredentialStore(path));
  return std::any_of(
      creds.begin(), creds.end(), [server_url](const CredentialRecord& e) {
        return e.server_url == server_url && !e.access_token.empty();
      });
}

}  // namespace pike::tools
