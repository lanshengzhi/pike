#include "pike/ai/OAuthLogin.hpp"

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <netinet/in.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::ai {
namespace {

using pike::ErrorCode;
using pike::Fail;
using pike::Ok;
using pike::TrimAscii;

constexpr std::size_t kMaxOAuthHttpResponseBytes = std::size_t{1} << 20;
constexpr std::chrono::milliseconds kOAuthHttpTimeout{std::chrono::seconds{35}};

constexpr std::array<BuiltinOAuthProviderInfo, 4> kBuiltinOAuthProviders = {{
    {.name = "anthropic",
     .display_name = "Claude Pro/Max",
     .default_flow = OAuthFlowKind::kPkceBrowser,
     .supports_api_key = true,
     .supports_device_code = false},
    {.name = "openai",
     .display_name = "ChatGPT Plus/Pro",
     .default_flow = OAuthFlowKind::kPkceBrowser,
     .supports_api_key = true,
     .supports_device_code = true},
    {.name = "openrouter",
     .display_name = "OpenRouter",
     .default_flow = OAuthFlowKind::kOpenRouterPkce,
     .supports_api_key = true,
     .supports_device_code = false},
    {.name = "github-copilot",
     .display_name = "GitHub Copilot",
     .default_flow = OAuthFlowKind::kDeviceCode,
     .supports_api_key = false,
     .supports_device_code = true},
}};

std::string ReadEnvOrEmpty(const char* name) {
  if (name == nullptr || *name == '\0') return {};
  const char* val = std::getenv(name);
  return (val != nullptr && *val != '\0') ? std::string{val} : std::string{};
}

bool EnvTruthy(const char* name) {
  const std::string v = pike::ToLowerAscii(TrimAscii(ReadEnvOrEmpty(name)));
  return v == "1" || v == "true" || v == "yes" || v == "on";
}

std::string PickOverride(const std::optional<std::string>& flag,
                         const char* env_name, std::string_view def_val) {
  if (flag.has_value() && !flag->empty()) return *flag;
  if (auto e = ReadEnvOrEmpty(env_name); !e.empty()) return e;
  return std::string{def_val};
}

std::uint16_t PickPortOverride(const std::optional<std::uint16_t>& flag,
                               const char* env_name, std::uint16_t def_port) {
  if (flag.has_value()) return *flag;
  if (auto e = ReadEnvOrEmpty(env_name); !e.empty()) {
    const std::string_view t = TrimAscii(e);
    std::uint16_t parsed = 0;
    const auto [ptr, ec] =
        std::from_chars(t.data(), t.data() + t.size(), parsed);
    if (!t.empty() && ec == std::errc{} && ptr == t.data() + t.size()) {
      return parsed;
    }
  }
  return def_port;
}

std::int64_t CurrentUnixSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out = pike::Base64Encode(bytes);
  for (char& c : out) {
    if (c == '+')
      c = '-';
    else if (c == '/')
      c = '_';
  }
  while (!out.empty() && out.back() == '=') out.pop_back();
  return out;
}

pike::Result<std::string> GenerateRandomBase64Url(std::size_t num_bytes) {
  std::vector<std::uint8_t> buf(num_bytes);
  std::size_t filled = 0;
  while (filled < buf.size()) {
    const ssize_t n = ::getrandom(buf.data() + filled, buf.size() - filled, 0U);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    pike::UniqueFd urand{::open("/dev/urandom", O_RDONLY | O_CLOEXEC)};
    if (!urand.Valid()) {
      return Fail(ErrorCode::kIoError,
                  "failed to read random bytes for OAuth PKCE");
    }
    while (filled < buf.size()) {
      const ssize_t r =
          ::read(urand.Get(), buf.data() + filled, buf.size() - filled);
      if (r > 0) {
        filled += static_cast<std::size_t>(r);
      } else if (r < 0 && errno == EINTR) {
        continue;
      } else {
        return Fail(ErrorCode::kIoError,
                    "failed to read /dev/urandom for OAuth PKCE");
      }
    }
  }
  return Base64UrlEncode(buf);
}

struct PkcePair {
  std::string verifier{};
  std::string challenge{};
};

pike::Result<PkcePair> GeneratePkcePair() {
  PIKE_ASSIGN_OR_RETURN(std::string verifier, GenerateRandomBase64Url(32));
  const auto digest = pike::Sha256Digest(verifier);
  return PkcePair{.verifier = std::move(verifier),
                  .challenge = Base64UrlEncode(digest)};
}

std::string UrlEncode(std::string_view text) {
  constexpr std::string_view kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size() * 3U / 2U);
  for (const char ch : text) {
    const auto c = static_cast<unsigned char>(ch);
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                            c == '.' || c == '~';
    if (unreserved) {
      out.push_back(ch);
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4U) & 0x0FU]);
      out.push_back(kHex[c & 0x0FU]);
    }
  }
  return out;
}

int HexVal(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::string UrlDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '+') {
      out.push_back(' ');
    } else if (text[i] == '%' && i + 2 < text.size()) {
      const int hi = HexVal(text[i + 1]);
      const int lo = HexVal(text[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
      } else {
        out.push_back(text[i]);
      }
    } else {
      out.push_back(text[i]);
    }
  }
  return out;
}

std::string BuildQueryString(
    std::span<const std::pair<std::string_view, std::string_view>> params) {
  std::string out;
  for (const auto& [k, v] : params) {
    if (v.empty()) continue;
    if (!out.empty()) out.push_back('&');
    out += UrlEncode(k);
    out.push_back('=');
    out += UrlEncode(v);
  }
  return out;
}

std::map<std::string, std::string> ParseQueryParams(std::string_view query) {
  std::map<std::string, std::string> out;
  for (std::size_t pos = 0; pos <= query.size();) {
    const std::size_t amp = query.find('&', pos);
    const std::string_view pair = amp == std::string_view::npos
                                      ? query.substr(pos)
                                      : query.substr(pos, amp - pos);
    if (!pair.empty()) {
      const std::size_t eq = pair.find('=');
      if (eq == std::string_view::npos) {
        out.emplace(UrlDecode(pair), std::string{});
      } else {
        out.insert_or_assign(UrlDecode(pair.substr(0, eq)),
                             UrlDecode(pair.substr(eq + 1)));
      }
    }
    if (amp == std::string_view::npos) break;
    pos = amp + 1;
  }
  return out;
}

struct ParsedAuthInput {
  std::string code{};
  std::string state{};
  std::string error{};
  std::string error_description{};
};

ParsedAuthInput ParseAuthorizationInput(std::string_view raw) {
  const std::string_view val = TrimAscii(raw);
  if (val.empty()) return {};
  if (val.starts_with("http://") || val.starts_with("https://")) {
    const std::size_t q = val.find('?');
    if (q != std::string_view::npos) {
      const std::size_t frag = val.find('#', q + 1);
      const std::string_view query = frag == std::string_view::npos
                                         ? val.substr(q + 1)
                                         : val.substr(q + 1, frag - (q + 1));
      auto params = ParseQueryParams(query);
      return {.code = params["code"],
              .state = params["state"],
              .error = params["error"],
              .error_description = params["error_description"]};
    }
    return {};
  }
  if (const std::size_t hash = val.find('#'); hash != std::string_view::npos) {
    return {.code = std::string{val.substr(0, hash)},
            .state = std::string{val.substr(hash + 1)}};
  }
  if (val.find("code=") != std::string_view::npos) {
    auto params = ParseQueryParams(val);
    return {.code = params["code"],
            .state = params["state"],
            .error = params["error"],
            .error_description = params["error_description"]};
  }
  return {.code = std::string{val}};
}

std::string ExtractOpenAiAccountIdFromJwt(std::string_view jwt) {
  const std::size_t p1 = jwt.find('.');
  if (p1 == std::string_view::npos) return {};
  const std::size_t p2 = jwt.find('.', p1 + 1);
  if (p2 == std::string_view::npos) return {};
  std::string payload{jwt.substr(p1 + 1, p2 - p1 - 1)};
  for (char& c : payload) {
    if (c == '-')
      c = '+';
    else if (c == '_')
      c = '/';
  }
  while (payload.size() % 4U != 0U) payload.push_back('=');
  auto decoded = pike::Base64Decode(payload);
  if (!decoded.has_value()) return {};
  auto doc = pike::json::ParseDoc(*decoded);
  if (!doc || !doc->Root().IsObject()) return {};
  const auto auth = doc->Root().Find("https://api.openai.com/auth");
  if (!auth.IsObject()) return {};
  if (const auto id = auth.GetString("chatgpt_account_id");
      id && !id->empty()) {
    return std::string{*id};
  }
  return {};
}

struct LoopbackBindResult {
  pike::UniqueFd fd{};
  std::uint16_t port{0};
};

pike::Result<LoopbackBindResult> BindLoopbackListener(
    std::string_view host, std::uint16_t preferred_port) {
  auto try_bind = [&](std::uint16_t port) -> pike::Result<LoopbackBindResult> {
    pike::UniqueFd fd{
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!fd.Valid()) {
      return Fail(ErrorCode::kIoError,
                  std::string{"failed to create OAuth loopback socket: "} +
                      std::strerror(errno));
    }
    int one = 1;
    (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    const std::string bind_host = (host.empty() || host == "localhost")
                                      ? std::string{"127.0.0.1"}
                                      : std::string{host};
    if (::inet_pton(AF_INET, bind_host.c_str(), &addr.sin_addr) != 1) {
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    if (::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
               sizeof(addr)) != 0) {
      return Fail(ErrorCode::kIoError,
                  std::string{"failed to bind OAuth loopback listener: "} +
                      std::strerror(errno));
    }
    if (::listen(fd.Get(), 8) != 0) {
      return Fail(ErrorCode::kIoError,
                  std::string{"failed to listen on OAuth loopback socket: "} +
                      std::strerror(errno));
    }
    sockaddr_in actual{};
    socklen_t len = sizeof(actual);
    if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&actual), &len) !=
        0) {
      return Fail(ErrorCode::kIoError, "failed to inspect OAuth loopback port");
    }
    return LoopbackBindResult{.fd = std::move(fd),
                              .port = ntohs(actual.sin_port)};
  };

  auto bound = try_bind(preferred_port);
  if (!bound.has_value() && preferred_port != 0) {
    bound = try_bind(0);
  }
  return bound;
}

void SendHttpResponse(int client_fd, int status, std::string_view status_text,
                      std::string_view html_body) {
  const std::string resp = pike::StrCat(
      {"HTTP/1.1 ", std::to_string(status), " ", status_text,
       "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: ",
       std::to_string(html_body.size()), "\r\nConnection: close\r\n\r\n",
       html_body});
  std::size_t off = 0;
  while (off < resp.size()) {
    const ssize_t n =
        ::send(client_fd, resp.data() + off, resp.size() - off, MSG_NOSIGNAL);
    if (n > 0) {
      off += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
}

bool DrainNonBlockingSocket(int fd, std::string& out, std::size_t max_bytes) {
  std::array<char, 4096> buf{};
  while (true) {
    const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
    if (n > 0) {
      out.append(buf.data(), static_cast<std::size_t>(n));
      if (max_bytes > 0 && out.size() > max_bytes) return false;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
    return true;
  }
}

struct LoopbackCodeResult {
  std::string code{};
  std::string state{};
};

std::optional<pike::Result<LoopbackCodeResult>> HandleCallbackHttpRequest(
    int cfd, std::string_view raw_req, std::string_view callback_path,
    std::string_view expected_state) {
  constexpr std::string_view kOkHtml =
      "<!doctype html><html><body><h1>Authorization complete</h1>"
      "<p>You can close this window and return to pike.</p></body></html>";
  constexpr std::string_view kErrHtml =
      "<!doctype html><html><body><h1>Authorization failed</h1>"
      "<p>You can close this window and return to pike.</p></body></html>";
  constexpr std::string_view kNotFoundHtml =
      "<!doctype html><html><body><p>Not found.</p></body></html>";

  const std::size_t line_end = raw_req.find("\r\n");
  const std::string_view line = line_end == std::string_view::npos
                                    ? raw_req
                                    : raw_req.substr(0, line_end);
  const std::size_t sp1 = line.find(' ');
  const std::size_t sp2 = sp1 == std::string_view::npos
                              ? std::string_view::npos
                              : line.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    return std::nullopt;
  }
  const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::size_t q = target.find('?');
  const std::string_view path =
      q == std::string_view::npos ? target : target.substr(0, q);
  if (path != callback_path) {
    SendHttpResponse(cfd, 404, "Not Found", kNotFoundHtml);
    return std::nullopt;
  }
  const std::string_view query =
      q == std::string_view::npos ? std::string_view{} : target.substr(q + 1);
  auto qparams = ParseQueryParams(query);
  if (!qparams["error"].empty()) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    const std::string detail =
        qparams["error_description"].empty()
            ? qparams["error"]
            : (qparams["error"] + ": " + qparams["error_description"]);
    return Fail(ErrorCode::kAuthError, "OAuth authorization failed: " + detail);
  }
  if (!expected_state.empty() && qparams["state"] != expected_state) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    return Fail(ErrorCode::kAuthError, "OAuth state mismatch on callback");
  }
  if (qparams["code"].empty()) {
    SendHttpResponse(cfd, 400, "Bad Request", kErrHtml);
    return Fail(ErrorCode::kAuthError,
                "OAuth callback missing authorization code");
  }
  SendHttpResponse(cfd, 200, "OK", kOkHtml);
  return LoopbackCodeResult{.code = qparams["code"],
                            .state = qparams["state"].empty()
                                         ? std::string{expected_state}
                                         : qparams["state"]};
}

pike::Result<OAuthCredentialData> ParseTokenEndpointJson(
    std::string_view provider_name, const pike::HttpResponse& resp,
    std::string_view token_endpoint, std::string_view client_id,
    std::string_view default_scope, bool is_subscription) {
  if (resp.http_status < 200 || resp.http_status >= 300) {
    const std::string_view excerpt = TrimAscii(resp.body).substr(0, 256);
    return Fail(ErrorCode::kAuthError,
                "OAuth token exchange failed for '" +
                    std::string{provider_name} + "' (HTTP " +
                    std::to_string(resp.http_status) + ")" +
                    (excerpt.empty() ? std::string{}
                                     : (": " + std::string{excerpt})))
        .WithSysOrHttpCode(resp.http_status);
  }
  const auto doc = pike::json::ParseDoc(resp.body);
  if (!doc || !doc->Root().IsObject()) {
    return Fail(ErrorCode::kParseError,
                "OAuth token exchange returned invalid JSON");
  }
  const auto root = doc->Root();
  const auto access = root.GetString("access_token");
  if (!access || access->empty()) {
    return Fail(ErrorCode::kAuthError,
                "OAuth token response is missing access_token");
  }
  const std::int64_t now = CurrentUnixSeconds();
  std::int64_t expires_at = 0;
  if (const auto exp_in = root.GetInt64("expires_in"); exp_in && *exp_in > 0) {
    expires_at = now + *exp_in;
  } else if (const auto exp_at = root.GetInt64("expires_at");
             exp_at && *exp_at > 0) {
    expires_at = *exp_at;
  }
  return OAuthCredentialData{
      .access_token = std::string{*access},
      .refresh_token =
          std::string{root.GetString("refresh_token").value_or("")},
      .expires_at_unix_sec = expires_at,
      .token_endpoint = std::string{token_endpoint},
      .client_id = std::string{client_id},
      .scope = std::string{root.GetString("scope").value_or(default_scope)},
      .account_id = ExtractOpenAiAccountIdFromJwt(*access),
      .is_subscription = is_subscription,
  };
}

struct PkceProviderDefaults {
  std::string_view auth_url{};
  std::string_view tok_url{};
  std::string_view client_id{};
  std::string_view scope{};
  std::uint16_t port{0};
  std::string_view cb_path{"/callback"};
};

PkceProviderDefaults GetPkceProviderDefaults(bool is_anthropic,
                                             bool is_openai) {
  if (is_anthropic) {
    return {.auth_url = "https://claude.ai/oauth/authorize",
            .tok_url = "https://platform.claude.com/v1/oauth/token",
            .client_id = "9d1c250a-e61b-44d9-88ed-5944d1962f5e",
            .scope = "org:create_api_key user:profile user:inference "
                     "user:sessions:claude_code user:mcp_servers "
                     "user:file_upload",
            .port = 53692,
            .cb_path = "/callback"};
  }
  if (is_openai) {
    return {.auth_url = "https://auth.openai.com/oauth/authorize",
            .tok_url = "https://auth.openai.com/oauth/token",
            .client_id = "app_EMoamEEZ73f0CkXaXp7hrann",
            .scope = "openid profile email offline_access",
            .port = 1455,
            .cb_path = "/auth/callback"};
  }
  return {.client_id = "pike", .cb_path = "/callback"};
}

pike::HttpRequest BuildPkceTokenExchangeRequest(
    bool is_anthropic, std::string_view tok_url, std::string_view client_id,
    std::string_view code, std::string_view state,
    std::string_view redirect_uri, std::string_view verifier) {
  pike::HttpRequest tok_req;
  tok_req.method = "POST";
  tok_req.url = std::string(tok_url);
  tok_req.total_timeout = kOAuthHttpTimeout;
  tok_req.record_trace = false;
  tok_req.headers.push_back({"accept", "application/json"});
  if (is_anthropic) {
    tok_req.headers.push_back({"content-type", "application/json"});
    pike::json::Writer w;
    w.BeginObject();
    w.Field("grant_type", "authorization_code");
    w.Field("client_id", client_id);
    w.Field("code", code);
    if (!state.empty()) w.Field("state", state);
    w.Field("redirect_uri", redirect_uri);
    w.Field("code_verifier", verifier);
    w.EndObject();
    tok_req.body = w.Finish();
  } else {
    tok_req.headers.push_back(
        {"content-type", "application/x-www-form-urlencoded"});
    const std::array<std::pair<std::string_view, std::string_view>, 5> form = {{
        {"grant_type", "authorization_code"},
        {"client_id", client_id},
        {"code", code},
        {"code_verifier", verifier},
        {"redirect_uri", redirect_uri},
    }};
    tok_req.body = BuildQueryString(form);
  }
  return tok_req;
}

}  // namespace

std::span<const BuiltinOAuthProviderInfo> BuiltinOAuthProviders() noexcept {
  return kBuiltinOAuthProviders;
}

const BuiltinOAuthProviderInfo* FindBuiltinOAuthProvider(
    std::string_view name) noexcept {
  for (const auto& info : kBuiltinOAuthProviders) {
    if (info.name == name) return &info;
  }
  return nullptr;
}

bool SupportsBuiltinOAuth(std::string_view name) noexcept {
  return FindBuiltinOAuthProvider(name) != nullptr;
}

struct OAuthLoginSession::Impl {
  pike::EventLoop& loop;
  pike::HttpClient& http;
  pike::LifetimeOwner<Impl> lifetime{this};

  bool active{false};
  bool waiting_for_code{false};
  std::string provider_name{};
  OAuthLoginOptions options{};
  OAuthLoginCallbacks callbacks{};
  OAuthFlowKind flow_kind{OAuthFlowKind::kNone};

  bool is_anthropic{false};
  bool is_openai{false};
  bool is_subscription{false};
  std::string pkce_verifier{};
  std::string expected_state{};
  std::string callback_path{"/callback"};
  std::string redirect_uri{};
  std::string token_url{};
  std::string client_id{};
  std::string scope{};

  // Device code state.
  std::string device_code{};
  std::int64_t poll_interval_sec{5};
  pike::EventLoop::Deadline deadline{};

  // Active I/O & timers (cleaned up explicitly before member teardown).
  pike::OpId active_http_op{0};
  pike::UniqueFd listen_fd{};
  std::vector<pike::UniqueFd> client_fds{};
  std::map<int, std::string> client_bufs{};
  pike::ProcDriver browser_procs;
  pike::ScopedLoopTimer timeout_timer{};
  pike::ScopedLoopTimer poll_timer{};

  Impl(pike::EventLoop& l, pike::HttpClient& h)
      : loop(l), http(h), browser_procs(l) {}

  ~Impl() {
    lifetime.Invalidate();
    Cleanup();
  }

  void CloseLoopbackSockets() noexcept {
    if (listen_fd.Valid()) {
      (void)loop.RemoveFd(listen_fd.Get());
      (void)listen_fd.Close();
    }
    for (auto& cfd : client_fds) {
      if (cfd.Valid()) {
        (void)loop.RemoveFd(cfd.Get());
        (void)cfd.Close();
      }
    }
    client_fds.clear();
    client_bufs.clear();
  }

  void Cleanup() noexcept {
    active = false;
    waiting_for_code = false;
    timeout_timer.Cancel();
    poll_timer.Cancel();
    if (active_http_op != 0) {
      const pike::OpId op = std::exchange(active_http_op, 0);
      (void)http.Cancel(op);
    }
    CloseLoopbackSockets();
    callbacks = {};
    if (!pkce_verifier.empty()) {
      ::explicit_bzero(pkce_verifier.data(), pkce_verifier.size());
      pkce_verifier.clear();
    }
    if (!device_code.empty()) {
      ::explicit_bzero(device_code.data(), device_code.size());
      device_code.clear();
    }
  }

  void Finish(pike::Result<OAuthLoginOutcome> res) {
    if (!active) return;
    auto cb = std::move(callbacks.on_complete);
    Cleanup();
    if (cb) cb(std::move(res));
  }

  void EmitStatus(std::string_view msg) {
    if (!active || !callbacks.on_status) return;
    auto cb = callbacks.on_status;
    cb(msg);
  }

  void TryOpenBrowserAsync(std::string_view url) {
    if (options.no_browser || EnvTruthy("PIKE_OAUTH_NO_BROWSER")) return;
    if (ReadEnvOrEmpty("DISPLAY").empty() &&
        ReadEnvOrEmpty("WAYLAND_DISPLAY").empty()) {
      return;
    }
    const std::vector<std::string> argv = {"xdg-open", std::string{url}};
    (void)browser_procs.Spawn(
        argv,
        {.max_output_bytes = 4096U,
         .retain_output = false,
         .deadline = pike::EventLoop::Now() + std::chrono::seconds{5}},
        {}, {});
  }

  void PostHttp(pike::HttpRequest req,
                std::function<void(Impl&, pike::Result<pike::HttpResponse>)>
                    on_resp) {
    req.record_trace = false;
    if (req.total_timeout.count() <= 0) req.total_timeout = kOAuthHttpTimeout;
    const auto weak = lifetime.Weak();
    auto started = http.StartBuffered(
        std::move(req), kMaxOAuthHttpResponseBytes,
        [weak, cb = std::move(on_resp)](pike::Result<pike::HttpResponse> resp) {
          auto* self = weak.Get();
          if (!self || !self->active) return;
          self->active_http_op = 0;
          cb(*self, std::move(resp));
        });
    if (!started.has_value()) {
      Finish(std::unexpected(std::move(started.error())));
      return;
    }
    if (active) active_http_op = *started;
  }

  void StartTimeoutTimer(std::chrono::milliseconds budget,
                         std::string message) {
    if (budget.count() <= 0) return;
    const auto weak = lifetime.Weak();
    timeout_timer.ScheduleAfter(
        loop, budget, [weak, msg = std::move(message)]() {
          auto* self = weak.Get();
          if (!self || !self->active) return;
          self->Finish(Fail(ErrorCode::kTimeout, msg));
        });
  }

  // ---- PKCE / OpenRouter Loopback + Token Exchange -------------------------

  void StartLoopbackWait(
      std::string_view callback_host, std::string_view redirect_host,
      std::uint16_t preferred_port, std::string cb_path,
      const std::function<std::string(std::string_view)>& build_auth_url) {
    callback_path = std::move(cb_path);
    auto bound = BindLoopbackListener(callback_host, preferred_port);
    std::uint16_t port = preferred_port;
    if (bound.has_value()) {
      listen_fd = std::move(bound->fd);
      port = bound->port;
    }
    redirect_uri = pike::StrCat({"http://", redirect_host, ":",
                                 std::to_string(port), callback_path});
    const std::string auth_url = build_auth_url(redirect_uri);

    if (listen_fd.Valid()) {
      const int lfd = listen_fd.Get();
      const auto weak = lifetime.Weak();
      if (!loop.RegisterFd(lfd, EPOLLIN, [weak, lfd](std::uint32_t) {
            if (auto* self = weak.Get(); self && self->active) {
              self->AcceptClients(lfd);
            }
          })) {
        (void)listen_fd.Close();
      }
    }

    waiting_for_code = true;
    StartTimeoutTimer(options.timeout,
                      "Timed out waiting for OAuth authorization callback");
    TryOpenBrowserAsync(auth_url);

    const auto weak = lifetime.Weak();
    if (callbacks.on_authorize_url) {
      auto cb = callbacks.on_authorize_url;
      cb(auth_url, redirect_uri);
    }
    if (!weak.Alive() || !active) return;
    EmitStatus(listen_fd.Valid()
                   ? ("Waiting for browser callback on " + redirect_uri + "...")
                   : "Waiting for authorization code...");
  }

  void AcceptClients(int lfd) {
    const auto weak = lifetime.Weak();
    while (active && waiting_for_code) {
      pike::UniqueFd cfd{
          ::accept4(lfd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC)};
      if (!cfd.Valid()) break;
      const int raw_cfd = cfd.Get();
      client_fds.push_back(std::move(cfd));
      if (!loop.RegisterFd(raw_cfd, EPOLLIN | EPOLLRDHUP | EPOLLHUP,
                           [weak, raw_cfd](std::uint32_t) {
                             if (auto* self = weak.Get();
                                 self && self->active) {
                               self->OnClientReadable(raw_cfd);
                             }
                           })) {
        client_fds.pop_back();
      }
    }
  }

  void OnClientReadable(int raw_cfd) {
    if (!active || !waiting_for_code) return;
    const bool eof = DrainNonBlockingSocket(raw_cfd, client_bufs[raw_cfd], 32768U);
    const std::string& req = client_bufs[raw_cfd];
    if (req.find("\r\n\r\n") == std::string::npos &&
        req.find("\n\n") == std::string::npos && !eof) {
      return;
    }
    auto res =
        HandleCallbackHttpRequest(raw_cfd, req, callback_path, expected_state);
    (void)loop.RemoveFd(raw_cfd);
    client_bufs.erase(raw_cfd);
    for (auto& slot : client_fds) {
      if (slot.Get() == raw_cfd) (void)slot.Close();
    }
    if (!res.has_value()) return;
    if (!res->has_value()) {
      Finish(std::unexpected(std::move(res->error())));
      return;
    }
    OnAuthorizationCodeReceived(std::move((*res)->code),
                                std::move((*res)->state));
  }

  void OnAuthorizationCodeReceived(std::string code, std::string state) {
    waiting_for_code = false;
    timeout_timer.Cancel();
    CloseLoopbackSockets();
    const auto weak = lifetime.Weak();
    EmitStatus("Exchanging authorization code...");
    if (!weak.Alive() || !active) return;

    if (flow_kind == OAuthFlowKind::kOpenRouterPkce) {
      pike::HttpRequest req;
      req.method = "POST";
      req.url = token_url;
      req.headers.push_back({"accept", "application/json"});
      req.headers.push_back({"content-type", "application/json"});
      pike::json::Writer w;
      w.BeginObject();
      w.Field("code", code);
      w.Field("code_verifier", pkce_verifier);
      w.Field("code_challenge_method", "S256");
      w.EndObject();
      req.body = w.Finish();
      PostHttp(std::move(req),
               [](Impl& self, pike::Result<pike::HttpResponse> resp) {
                 if (!resp.has_value()) {
                   self.Finish(std::unexpected(std::move(resp.error())));
                   return;
                 }
                 if (resp->http_status < 200 || resp->http_status >= 300) {
                   self.Finish(Fail(
                       ErrorCode::kAuthError,
                       "OpenRouter OAuth key exchange failed (HTTP " +
                           std::to_string(resp->http_status) + ")"));
                   return;
                 }
                 const auto doc = pike::json::ParseDoc(resp->body);
                 const auto key =
                     (doc && doc->Root().IsObject())
                         ? (doc->Root().GetString("key")
                                ? doc->Root().GetString("key")
                                : doc->Root().GetString("access_token"))
                         : std::nullopt;
                 if (!key || key->empty()) {
                   self.Finish(Fail(ErrorCode::kAuthError,
                                    "OpenRouter OAuth response missing key"));
                   return;
                 }
                 self.Finish(OAuthLoginOutcome{.api_key = std::string{*key}});
               });
      return;
    }

    auto tok_req = BuildPkceTokenExchangeRequest(
        is_anthropic, token_url, client_id, code, state, redirect_uri,
        pkce_verifier);
    PostHttp(std::move(tok_req),
             [](Impl& self, pike::Result<pike::HttpResponse> resp) {
               if (!resp.has_value()) {
                 self.Finish(std::unexpected(std::move(resp.error())));
                 return;
               }
               auto cred = ParseTokenEndpointJson(
                   self.provider_name, *resp, self.token_url, self.client_id,
                   self.scope, self.is_subscription);
               if (!cred.has_value()) {
                 self.Finish(std::unexpected(std::move(cred.error())));
                 return;
               }
               self.Finish(OAuthLoginOutcome{.oauth = std::move(*cred)});
             });
  }

  // ---- RFC 8628 Device Code Flow -------------------------------------------

  void StartDeviceCodeFlow(std::string_view def_client,
                           std::string_view def_scope,
                           std::string_view def_dc_url,
                           std::string_view def_tok_url) {
    flow_kind = OAuthFlowKind::kDeviceCode;
    is_subscription = true;
    client_id = PickOverride(options.client_id, "PIKE_OAUTH_CLIENT_ID",
                             def_client);
    scope = PickOverride(options.scope, "PIKE_OAUTH_SCOPE", def_scope);
    const std::string dc_url = PickOverride(
        options.device_code_url, "PIKE_OAUTH_DEVICE_CODE_URL", def_dc_url);
    token_url =
        PickOverride(options.token_url, "PIKE_OAUTH_TOKEN_URL", def_tok_url);

    const auto weak = lifetime.Weak();
    EmitStatus("Requesting device code...");
    if (!weak.Alive() || !active) return;

    pike::HttpRequest dc_req;
    dc_req.method = "POST";
    dc_req.url = dc_url;
    dc_req.headers.push_back({"accept", "application/json"});
    dc_req.headers.push_back(
        {"content-type", "application/x-www-form-urlencoded"});
    const std::array<std::pair<std::string_view, std::string_view>, 2> params =
        {{{"client_id", client_id}, {"scope", scope}}};
    dc_req.body = BuildQueryString(params);

    PostHttp(std::move(dc_req),
             [](Impl& self, pike::Result<pike::HttpResponse> resp) {
               if (!resp.has_value()) {
                 self.Finish(std::unexpected(std::move(resp.error())));
                 return;
               }
               if (resp->http_status < 200 || resp->http_status >= 300) {
                 self.Finish(Fail(
                     ErrorCode::kAuthError,
                     "OAuth device code request failed (HTTP " +
                         std::to_string(resp->http_status) + "): " +
                         std::string{TrimAscii(resp->body).substr(0, 256)}));
                 return;
               }
               const auto doc = pike::json::ParseDoc(resp->body);
               if (!doc || !doc->Root().IsObject()) {
                 self.Finish(
                     Fail(ErrorCode::kParseError,
                          "OAuth device code response is not valid JSON"));
                 return;
               }
               const auto root = doc->Root();
               const auto dc = root.GetString("device_code");
               const auto uc = root.GetString("user_code");
               const auto uri = root.GetString("verification_uri");
               if (!dc || dc->empty() || !uc || uc->empty() || !uri ||
                   uri->empty()) {
                 self.Finish(Fail(
                     ErrorCode::kParseError,
                     "OAuth device code response missing required fields"));
                 return;
               }
               self.device_code = std::string{*dc};
               self.poll_interval_sec =
                   std::max<std::int64_t>(0, root.GetInt64("interval").value_or(5));
               const std::int64_t expires_in =
                   std::max<std::int64_t>(1, root.GetInt64("expires_in").value_or(900));
               const auto budget = std::min(
                   self.options.timeout,
                   std::chrono::milliseconds{expires_in * 1000});
               self.deadline = pike::EventLoop::Now() + budget;
               self.StartTimeoutTimer(
                   budget, "OAuth device code authorization timed out");
               self.TryOpenBrowserAsync(*uri);

               const auto w = self.lifetime.Weak();
               if (self.callbacks.on_device_code) {
                 auto cb = self.callbacks.on_device_code;
                 cb(*uri, *uc);
               }
               if (!w.Alive() || !self.active) return;
               self.EmitStatus("Waiting for authorization...");
               if (!w.Alive() || !self.active) return;

               const auto first_delay =
                   self.poll_interval_sec > 0
                       ? std::chrono::milliseconds{self.poll_interval_sec * 1000}
                       : std::chrono::milliseconds{0};
               self.ScheduleDevicePoll(first_delay);
             });
  }

  void ScheduleDevicePoll(std::chrono::milliseconds delay) {
    if (!active) return;
    if (pike::EventLoop::Now() >= deadline) {
      Finish(Fail(ErrorCode::kTimeout,
                  "OAuth device code authorization timed out"));
      return;
    }
    const auto weak = lifetime.Weak();
    poll_timer.ScheduleAfter(loop, delay, [weak]() {
      auto* self = weak.Get();
      if (!self || !self->active) return;
      self->PollDeviceToken();
    });
  }

  void PollDeviceToken() {
    if (!active) return;
    if (pike::EventLoop::Now() >= deadline) {
      Finish(Fail(ErrorCode::kTimeout,
                  "OAuth device code authorization timed out"));
      return;
    }
    pike::HttpRequest poll_req;
    poll_req.method = "POST";
    poll_req.url = token_url;
    poll_req.headers.push_back({"accept", "application/json"});
    poll_req.headers.push_back(
        {"content-type", "application/x-www-form-urlencoded"});
    const std::array<std::pair<std::string_view, std::string_view>, 3> params =
        {{
            {"client_id", client_id},
            {"device_code", device_code},
            {"grant_type", "urn:ietf:params:oauth:grant-type:device_code"},
        }};
    poll_req.body = BuildQueryString(params);

    PostHttp(std::move(poll_req),
             [](Impl& self, pike::Result<pike::HttpResponse> resp) {
               if (!resp.has_value()) {
                 self.Finish(std::unexpected(std::move(resp.error())));
                 return;
               }
               const auto pdoc = pike::json::ParseDoc(resp->body);
               if (pdoc && pdoc->Root().IsObject()) {
                 const auto proot = pdoc->Root();
                 if (const auto tok = proot.GetString("access_token");
                     tok && !tok->empty()) {
                   auto cred = ParseTokenEndpointJson(
                       self.provider_name, *resp, self.token_url,
                       self.client_id, self.scope, self.is_subscription);
                   if (!cred.has_value()) {
                     self.Finish(std::unexpected(std::move(cred.error())));
                     return;
                   }
                   self.Finish(OAuthLoginOutcome{.oauth = std::move(*cred)});
                   return;
                 }
                 if (const auto err = proot.GetString("error")) {
                   if (*err == "authorization_pending") {
                     const auto next_delay =
                         self.poll_interval_sec > 0
                             ? std::chrono::milliseconds{
                                   self.poll_interval_sec * 1000}
                             : std::chrono::milliseconds{25};
                     self.ScheduleDevicePoll(next_delay);
                     return;
                   }
                   if (*err == "slow_down") {
                     self.poll_interval_sec += 5;
                     self.ScheduleDevicePoll(std::chrono::milliseconds{
                         self.poll_interval_sec * 1000});
                     return;
                   }
                   const auto desc =
                       proot.GetString("error_description").value_or("");
                   self.Finish(Fail(
                       ErrorCode::kAuthError,
                       "OAuth device flow failed (" + std::string{*err} + ")" +
                           (desc.empty() ? std::string{}
                                         : (": " + std::string{desc}))));
                   return;
                 }
               }
               if (resp->http_status >= 400) {
                 self.Finish(Fail(ErrorCode::kAuthError,
                                  "OAuth device token poll failed (HTTP " +
                                      std::to_string(resp->http_status) + ")"));
                 return;
               }
               const auto next_delay =
                   self.poll_interval_sec > 0
                       ? std::chrono::milliseconds{self.poll_interval_sec * 1000}
                       : std::chrono::milliseconds{25};
               self.ScheduleDevicePoll(next_delay);
             });
  }

  // ---- Flow Dispatch -------------------------------------------------------

  void StartFlow(std::string name, OAuthLoginOptions opts,
                 OAuthLoginCallbacks cbs) {
    Cleanup();
    active = true;
    provider_name = std::move(name);
    options = std::move(opts);
    callbacks = std::move(cbs);
    is_anthropic = (provider_name == "anthropic");
    is_openai = (provider_name == "openai");
    is_subscription = false;

    const std::string cb_host =
        PickOverride(std::nullopt, "PIKE_OAUTH_CALLBACK_HOST", "127.0.0.1");

    if (provider_name == "github-copilot") {
      StartDeviceCodeFlow("Iv1.b507a08c87ecfe98", "read:user",
                          "https://github.com/login/device/code",
                          "https://github.com/login/oauth/access_token");
      return;
    }
    if (is_openai && options.device_code) {
      StartDeviceCodeFlow(
          "app_EMoamEEZ73f0CkXaXp7hrann",
          "openid profile email offline_access",
          "https://auth.openai.com/api/accounts/deviceauth/usercode",
          "https://auth.openai.com/oauth/token");
      return;
    }

    if (provider_name == "openrouter") {
      flow_kind = OAuthFlowKind::kOpenRouterPkce;
      auto pkce = GeneratePkcePair();
      if (!pkce.has_value()) {
        Finish(std::unexpected(std::move(pkce.error())));
        return;
      }
      pkce_verifier = std::move(pkce->verifier);
      const std::string challenge = std::move(pkce->challenge);
      const std::string auth_url =
          PickOverride(options.authorize_url, "PIKE_OAUTH_AUTHORIZE_URL",
                       "https://openrouter.ai/auth");
      token_url = PickOverride(options.token_url, "PIKE_OAUTH_TOKEN_URL",
                               "https://openrouter.ai/api/v1/auth/keys");
      expected_state.clear();

      if (options.redirect_url.has_value()) {
        const auto parsed = ParseAuthorizationInput(*options.redirect_url);
        if (!parsed.error.empty() || parsed.code.empty()) {
          Finish(Fail(ErrorCode::kInvalidArgument,
                      "--redirect-url does not contain an authorization code"));
          return;
        }
        OnAuthorizationCodeReceived(parsed.code, parsed.state);
        return;
      }
      auto suffix = GenerateRandomBase64Url(12);
      const std::string path =
          "/oauth/callback/" + (suffix ? *suffix : std::string{"cb"});
      const std::uint16_t pref_port = PickPortOverride(
          options.callback_port, "PIKE_OAUTH_CALLBACK_PORT", 0);
      StartLoopbackWait(
          cb_host, "127.0.0.1", pref_port, path,
          [auth_url, challenge](std::string_view redir) {
            const std::array<std::pair<std::string_view, std::string_view>, 3>
                q = {{{"callback_url", redir},
                      {"code_challenge", challenge},
                      {"code_challenge_method", "S256"}}};
            return auth_url + "?" + BuildQueryString(q);
          });
      return;
    }

    // PKCE authorization-code flow (`anthropic`, `openai`, or custom OAuth).
    flow_kind = OAuthFlowKind::kPkceBrowser;
    is_subscription = is_anthropic || is_openai;
    if (!is_anthropic && !is_openai &&
        PickOverride(options.token_url, "PIKE_OAUTH_TOKEN_URL", "").empty()) {
      Finish(Fail(
          ErrorCode::kInvalidArgument,
          "OAuth login is built-in for anthropic, openai, openrouter, and "
          "github-copilot; pass --oauth-authorize-url and --oauth-token-url "
          "for custom provider '" +
              provider_name + "'"));
      return;
    }
    auto pkce = GeneratePkcePair();
    if (!pkce.has_value()) {
      Finish(std::unexpected(std::move(pkce.error())));
      return;
    }
    pkce_verifier = std::move(pkce->verifier);
    const std::string challenge = std::move(pkce->challenge);
    auto rand_state = GenerateRandomBase64Url(16);
    expected_state = is_anthropic ? pkce_verifier
                                  : (rand_state ? *rand_state : pkce_verifier);

    const auto defs = GetPkceProviderDefaults(is_anthropic, is_openai);
    const std::string auth_url = PickOverride(
        options.authorize_url, "PIKE_OAUTH_AUTHORIZE_URL", defs.auth_url);
    token_url =
        PickOverride(options.token_url, "PIKE_OAUTH_TOKEN_URL", defs.tok_url);
    client_id = PickOverride(options.client_id, "PIKE_OAUTH_CLIENT_ID",
                             defs.client_id);
    scope = PickOverride(options.scope, "PIKE_OAUTH_SCOPE", defs.scope);
    const std::uint16_t pref_port = PickPortOverride(
        options.callback_port, "PIKE_OAUTH_CALLBACK_PORT", defs.port);

    if (options.redirect_url.has_value()) {
      const auto parsed = ParseAuthorizationInput(*options.redirect_url);
      if (!parsed.error.empty()) {
        Finish(Fail(ErrorCode::kAuthError,
                    "OAuth redirect contains error: " + parsed.error));
        return;
      }
      if (parsed.code.empty()) {
        Finish(Fail(ErrorCode::kInvalidArgument,
                    "--redirect-url does not contain an authorization code"));
        return;
      }
      const std::size_t q = options.redirect_url->find('?');
      redirect_uri =
          q == std::string::npos
              ? pike::StrCat({"http://localhost:", std::to_string(pref_port),
                              defs.cb_path})
              : options.redirect_url->substr(0, q);
      OnAuthorizationCodeReceived(
          parsed.code, parsed.state.empty() ? expected_state : parsed.state);
      return;
    }

    const bool anth = is_anthropic;
    const bool oai = is_openai;
    const std::string cid = client_id;
    const std::string sc = scope;
    const std::string st = expected_state;
    StartLoopbackWait(
        cb_host, "localhost", pref_port, std::string{defs.cb_path},
        [auth_url, cid, sc, challenge, st, anth, oai](std::string_view redir) {
          std::vector<std::pair<std::string_view, std::string_view>> q = {
              {"response_type", "code"},
              {"client_id", cid},
              {"redirect_uri", redir},
              {"scope", sc},
              {"code_challenge", challenge},
              {"code_challenge_method", "S256"},
              {"state", st},
          };
          if (anth) q.emplace_back("code", "true");
          if (oai) {
            q.emplace_back("id_token_add_organizations", "true");
            q.emplace_back("codex_cli_simplified_flow", "true");
            q.emplace_back("originator", "pike");
          }
          return auth_url + "?" + BuildQueryString(q);
        });
  }

  pike::Status SubmitManualInput(std::string_view raw_input) {
    if (!active || !waiting_for_code) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Not currently waiting for an OAuth authorization code");
    }
    const auto parsed = ParseAuthorizationInput(raw_input);
    if (!parsed.error.empty()) {
      return Fail(ErrorCode::kAuthError,
                  "OAuth authorization failed: " + parsed.error);
    }
    if (!expected_state.empty() && !parsed.state.empty() &&
        parsed.state != expected_state) {
      return Fail(ErrorCode::kAuthError, "OAuth state mismatch");
    }
    if (parsed.code.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Missing authorization code in pasted input");
    }
    OnAuthorizationCodeReceived(
        parsed.code, parsed.state.empty() ? expected_state : parsed.state);
    return Ok();
  }
};

OAuthLoginSession::OAuthLoginSession(pike::EventLoop& loop,
                                     pike::HttpClient& http)
    : impl_(std::make_unique<Impl>(loop, http)) {}

OAuthLoginSession::~OAuthLoginSession() = default;
OAuthLoginSession::OAuthLoginSession(OAuthLoginSession&&) noexcept = default;
OAuthLoginSession& OAuthLoginSession::operator=(OAuthLoginSession&&) noexcept =
    default;

void OAuthLoginSession::Start(std::string provider_name,
                              OAuthLoginOptions options,
                              OAuthLoginCallbacks callbacks) {
  if (impl_) {
    impl_->StartFlow(std::move(provider_name), std::move(options),
                     std::move(callbacks));
  }
}

pike::Status OAuthLoginSession::SubmitManualInput(std::string_view raw_input) {
  if (!impl_) {
    return Fail(ErrorCode::kInvalidArgument, "OAuth session is not active");
  }
  return impl_->SubmitManualInput(raw_input);
}

void OAuthLoginSession::Cancel() noexcept {
  if (impl_) impl_->Cleanup();
}

bool OAuthLoginSession::Active() const noexcept {
  return impl_ != nullptr && impl_->active;
}

bool OAuthLoginSession::IsLoopbackListening() const noexcept {
  return impl_ != nullptr && impl_->listen_fd.Valid();
}

}  // namespace pike::ai
