#include "McpTransports.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::tools::McpOAuthCredential> {
  static constexpr auto Fields() noexcept {
    using C = pike::tools::McpOAuthCredential;
    return std::tuple{
        Field("server_url", &C::server_url),
        Field("access_token", &C::access_token),
        Field("refresh_token", &C::refresh_token),
        Field("token_type", &C::token_type),
        Field("scope", &C::scope),
        Field("expires_at_unix_ms", &C::expires_at_unix_ms),
        Field("client_id", &C::client_id),
    };
  }
};

}  // namespace pike::json

namespace pike::tools {
namespace {

using pike::json::DecodePolicy;
using pike::json::Field;
using pike::json::FromJson;
using pike::json::ToJsonString;
using pike::json::UnknownKeyPolicy;

constexpr DecodePolicy kIgnoreUnknown{.unknown_keys =
                                          UnknownKeyPolicy::kIgnore};
constexpr std::string_view kFormContentType =
    "application/x-www-form-urlencoded";
constexpr std::size_t kMaxOAuthResponseBytes = std::size_t{1} << 20;
constexpr std::chrono::seconds kRefreshSkew{30};

constexpr std::string_view kCallbackPage =
    "<!doctype html><html><body><h1>Authorization complete</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kFailurePage =
    "<!doctype html><html><body><h1>Authorization failed</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kNotFoundPage =
    "<!doctype html><html><body><p>Not found.</p></body></html>";
constexpr std::size_t kMaxLoopbackRequestBytes = std::size_t{32} * 1024;
constexpr std::size_t kMaxLoopbackConnections = 16;

struct CredentialStoreWire {
  std::vector<McpOAuthCredential> credentials{};

  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("credentials", &CredentialStoreWire::credentials),
    };
  }
};

struct TokenResponseWire {
  std::optional<std::string> access_token{};
  std::optional<std::string> refresh_token{};
  std::optional<std::string> token_type{};
  std::optional<std::string> scope{};
  std::optional<std::int64_t> expires_in{};
  std::optional<std::string> error{};
  std::optional<std::string> error_description{};

  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("access_token", &TokenResponseWire::access_token),
        Field("refresh_token", &TokenResponseWire::refresh_token),
        Field("token_type", &TokenResponseWire::token_type),
        Field("scope", &TokenResponseWire::scope),
        Field("expires_in", &TokenResponseWire::expires_in),
        Field("error", &TokenResponseWire::error),
        Field("error_description", &TokenResponseWire::error_description),
    };
  }
};

McpProtocolError CancelledError(std::string server) {
  return {.kind = McpErrorKind::kCancelled,
          .message = "Operation aborted",
          .server = std::move(server)};
}

// --- PKCE & URL encoding ---

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out = pike::Base64Encode(bytes);
  while (!out.empty() && out.back() == '=') out.pop_back();
  for (char& ch : out) {
    if (ch == '+') {
      ch = '-';
    } else if (ch == '/') {
      ch = '_';
    }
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

int HexValue(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

Result<std::string> PercentDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
    } else if (c != '%') {
      out.push_back(c);
    } else if (i + 2U >= text.size()) {
      return Fail(ErrorCode::kParseError,
                  "truncated percent escape in '" + std::string{text} + "'");
    } else {
      const int hi = HexValue(text[i + 1U]);
      const int lo = HexValue(text[i + 2U]);
      if (hi < 0 || lo < 0) {
        return Fail(ErrorCode::kParseError,
                    "invalid percent escape in '" + std::string{text} + "'");
      }
      out.push_back(static_cast<char>((hi << 4) | lo));
      i += 2U;
    }
  }
  return out;
}

Result<std::vector<std::pair<std::string, std::string>>> ParseQuery(
    std::string_view query) {
  std::vector<std::pair<std::string, std::string>> pairs;
  for (std::size_t start = 0; start <= query.size();) {
    const std::size_t amp = query.find('&', start);
    const std::string_view entry = query.substr(
        start,
        amp == std::string_view::npos ? std::string_view::npos : amp - start);
    if (!entry.empty()) {
      const std::size_t eq = entry.find('=');
      PIKE_ASSIGN_OR_RETURN(std::string key,
                            PercentDecode(entry.substr(0, eq)));
      PIKE_ASSIGN_OR_RETURN(
          std::string val,
          PercentDecode(eq == std::string_view::npos ? std::string_view{}
                                                     : entry.substr(eq + 1)));
      pairs.emplace_back(std::move(key), std::move(val));
    }
    if (amp == std::string_view::npos) break;
    start = amp + 1;
  }
  return pairs;
}

std::string_view QueryValue(
    const std::vector<std::pair<std::string, std::string>>& pairs,
    std::string_view key) {
  for (const auto& [k, v] : pairs) {
    if (k == key) return v;
  }
  return {};
}

// --- RFC 8252 Loopback Redirect Listener (single-attempt, non-blocking) ---

class LoopbackListener {
 public:
  using CodeCallback = std::move_only_function<void(Result<std::string>)>;

  static Result<std::unique_ptr<LoopbackListener>> Bind(pike::EventLoop& loop) {
    auto listener = std::unique_ptr<LoopbackListener>(
        std::make_unique<LoopbackListener>(loop));
    pike::UniqueFd fd{
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!fd) {
      return Fail(ErrorCode::kIoError,
                  "cannot create the OAuth loopback socket: " +
                      std::string{std::strerror(errno)});
    }
    int one = 1;
    (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd.Get(), reinterpret_cast<sockaddr*>(&address),
               sizeof(address)) != 0 ||
        ::listen(fd.Get(), 8) != 0) {
      const int saved = errno;
      return Fail(ErrorCode::kIoError,
                  "cannot bind the OAuth loopback listener to 127.0.0.1: " +
                      std::string{std::strerror(saved)});
    }
    socklen_t length = sizeof(address);
    if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&address),
                      &length) != 0) {
      const int saved = errno;
      return Fail(ErrorCode::kIoError, "cannot read the OAuth loopback port: " +
                                           std::string{std::strerror(saved)});
    }
    const int raw_fd = fd.Get();
    listener->listen_fd_ = std::move(fd);
    listener->port_ = ntohs(address.sin_port);
    const Status reg = loop.RegisterFd(
        raw_fd, EPOLLIN,
        [raw = listener.get()](std::uint32_t) { raw->AcceptReady(); });
    if (!reg.has_value()) {
      (void)listener->listen_fd_.Close();
      return std::unexpected(reg.error());
    }
    return listener;
  }

  explicit LoopbackListener(pike::EventLoop& loop)
      : loop_(loop), deadline_timer_(loop) {}
  ~LoopbackListener() { CloseSockets(); }
  LoopbackListener(const LoopbackListener&) = delete;
  LoopbackListener& operator=(const LoopbackListener&) = delete;
  LoopbackListener(LoopbackListener&&) = delete;
  LoopbackListener& operator=(LoopbackListener&&) = delete;

  [[nodiscard]] std::string RedirectUri() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/callback";
  }

  void StartWaitForCode(pike::EventLoop::Deadline deadline,
                        std::string_view expected_state,
                        CodeCallback on_complete) {
    expected_state_ = std::string{expected_state};
    on_complete_ = std::move(on_complete);
    waiting_ = true;
    deadline_timer_.Schedule(deadline, [this]() {
      if (!waiting_) return;
      Finish(
          Fail(ErrorCode::kTimeout,
               "timed out waiting for the OAuth redirect on " + RedirectUri()));
    });
  }

  void CancelWait() {
    if (waiting_) Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
  }

 private:
  struct Connection {
    pike::UniqueFd fd{};
    std::string received{};
    std::string pending_write{};
    bool responded{false};
  };

  static std::string ResponsePage(int status, std::string_view status_text,
                                  std::string_view body) {
    std::string response = "HTTP/1.1 " + std::to_string(status) + " ";
    response.append(status_text);
    response += "\r\nContent-Type: text/html; charset=utf-8\r\n";
    response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    response += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    response.append(body);
    return response;
  }

  void CloseListener() noexcept {
    if (listen_fd_.Valid()) {
      (void)loop_.RemoveFd(listen_fd_.Get());
      (void)listen_fd_.Close();
    }
  }

  void CloseConnection(int fd) noexcept {
    if (const auto it = connections_.find(fd); it != connections_.end()) {
      (void)loop_.RemoveFd(fd);
      connections_.erase(it);
    }
  }

  void CloseSockets() noexcept {
    deadline_timer_.Cancel();
    CloseListener();
    while (!connections_.empty()) CloseConnection(connections_.begin()->first);
  }

  void Finish(Result<std::string> result) {
    if (!waiting_) return;
    waiting_ = false;
    CloseSockets();
    if (CodeCallback cb = std::move(on_complete_)) cb(std::move(result));
  }

  void MaybeComplete() {
    if (!waiting_ || (!code_.has_value() && !failure_.has_value())) return;
    for (const auto& [fd, conn] : connections_) {
      (void)fd;
      if (conn.responded && !conn.pending_write.empty()) return;
    }
    if (failure_.has_value()) {
      Finish(std::unexpected(*failure_));
    } else if (code_.has_value()) {
      Finish(*code_);
    } else {
      Finish(Fail(ErrorCode::kInternal,
                  "OAuth loopback listener completed without authorization "
                  "code"));
    }
  }

  void SetFailure(pike::Error error) {
    if (!failure_.has_value()) failure_ = std::move(error);
    CloseListener();
  }

  void Respond(int fd, int status, std::string_view status_text,
               std::string_view body) {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) return;
    it->second.responded = true;
    it->second.pending_write = ResponsePage(status, status_text, body);
    Flush(fd);
  }

  void Flush(int fd) {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) return;
    Connection& conn = it->second;
    while (!conn.pending_write.empty()) {
      const ssize_t n = ::send(conn.fd.Get(), conn.pending_write.data(),
                               conn.pending_write.size(), MSG_NOSIGNAL);
      if (n > 0) {
        conn.pending_write.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EAGAIN) {
        (void)loop_.ModifyFd(conn.fd.Get(), EPOLLIN | EPOLLOUT);
        return;
      }
      CloseConnection(fd);
      return;
    }
    CloseConnection(fd);
    MaybeComplete();
  }

  void HandleCallback(int fd, std::string_view target) {
    const std::size_t q = target.find('?');
    if (target.substr(0, q) != "/callback") {
      Respond(fd, 404, "Not Found", kNotFoundPage);
      return;
    }
    auto pairs = ParseQuery(q == std::string_view::npos ? std::string_view{}
                                                        : target.substr(q + 1));
    if (!pairs.has_value()) {
      SetFailure(MakeError(
          ErrorCode::kAuthError,
          "OAuth redirect has a malformed query: " + pairs.error().message));
      Respond(fd, 400, "Bad Request", kFailurePage);
      return;
    }
    if (const std::string_view error = QueryValue(*pairs, "error");
        !error.empty()) {
      std::string message =
          "authorization server returned error '" + std::string{error} + "'";
      if (const std::string_view desc = QueryValue(*pairs, "error_description");
          !desc.empty()) {
        message += ": " + std::string{desc};
      }
      SetFailure(MakeError(ErrorCode::kAuthError, std::move(message)));
      Respond(fd, 200, "OK", kFailurePage);
      return;
    }
    if (QueryValue(*pairs, "state") != expected_state_) {
      SetFailure(MakeError(
          ErrorCode::kAuthError,
          "OAuth redirect state does not match the authorization request"));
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
    code_ = std::string{code};
    CloseListener();
    Respond(fd, 200, "OK", kCallbackPage);
  }

  void ConnectionReady(int fd, std::uint32_t events) {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) return;
    if ((events & (EPOLLERR | EPOLLHUP)) != 0 && (events & EPOLLIN) == 0) {
      CloseConnection(fd);
      return;
    }
    if ((events & EPOLLIN) != 0) {
      bool peer_closed = false;
      bool too_large = false;
      std::array<char, 4096> buffer{};
      while (true) {
        const ssize_t n = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (n > 0) {
          const auto take = static_cast<std::size_t>(n);
          if (it->second.received.size() + take > kMaxLoopbackRequestBytes) {
            const std::size_t room =
                kMaxLoopbackRequestBytes > it->second.received.size()
                    ? (kMaxLoopbackRequestBytes - it->second.received.size())
                    : std::size_t{0};
            it->second.received.append(buffer.data(), room);
            too_large = true;
            break;
          }
          it->second.received.append(buffer.data(), take);
          continue;
        }
        if (n == 0) peer_closed = true;
        break;
      }
      if (!it->second.responded) {
        if (const std::size_t header_end = it->second.received.find("\r\n\r\n");
            header_end != std::string::npos) {
          const std::string_view req{it->second.received.data(), header_end};
          const std::string_view line = req.substr(0, req.find("\r\n"));
          const std::size_t sp1 = line.find(' ');
          const std::size_t sp2 = sp1 == std::string_view::npos
                                      ? std::string_view::npos
                                      : line.find(' ', sp1 + 1);
          if (sp1 == std::string_view::npos || sp2 == std::string_view::npos ||
              line.substr(0, sp1) != "GET") {
            Respond(fd, 405, "Method Not Allowed", kNotFoundPage);
            return;
          }
          HandleCallback(fd, line.substr(sp1 + 1, sp2 - sp1 - 1));
          return;
        }
        if (too_large) {
          Respond(fd, 431, "Request Header Fields Too Large", kFailurePage);
          return;
        }
      }
      if (peer_closed || too_large) {
        CloseConnection(fd);
        return;
      }
    }
    if ((events & EPOLLOUT) != 0) Flush(fd);
  }

  void AcceptReady() {
    while (listen_fd_.Valid()) {
      pike::UniqueFd fd{::accept4(listen_fd_.Get(), nullptr, nullptr,
                                  SOCK_NONBLOCK | SOCK_CLOEXEC)};
      if (!fd) return;
      if (connections_.size() >= kMaxLoopbackConnections) continue;
      const int raw_fd = fd.Get();
      connections_.emplace(raw_fd, Connection{.fd = std::move(fd)});
      if (!loop_
               .RegisterFd(raw_fd, EPOLLIN,
                           [this, raw_fd](std::uint32_t ev) {
                             ConnectionReady(raw_fd, ev);
                           })
               .has_value()) {
        CloseConnection(raw_fd);
      }
    }
  }

  pike::EventLoop& loop_;
  pike::UniqueFd listen_fd_{};
  std::uint16_t port_{0};
  pike::ScopedLoopTimer deadline_timer_;
  bool waiting_{false};
  CodeCallback on_complete_{};
  std::string expected_state_{};
  std::optional<std::string> code_{};
  std::optional<pike::Error> failure_{};
  std::map<int, Connection> connections_{};
};

// --- Credential Store (mode 0600) ---

std::int64_t NowUnixMillis() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool IsCredentialExpired(const McpOAuthCredential& cred,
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

Result<std::vector<McpOAuthCredential>> ReadCredentialStore(
    const std::string& path) {
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    if (content.error().code == ErrorCode::kNotFound) {
      return std::vector<McpOAuthCredential>{};
    }
    return Fail(ErrorCode::kIoError, "cannot read MCP credential store '" +
                                         path +
                                         "': " + content.error().message);
  }
  if (content->empty()) return std::vector<McpOAuthCredential>{};
  auto doc = pike::json::ParseDoc(*content);
  if (!doc.has_value()) {
    return Fail(ErrorCode::kParseError, "malformed MCP credential store '" +
                                            path + "': " + doc.error().message);
  }
  CredentialStoreWire store{};
  if (const Status st = FromJson(doc->Root(), store, kIgnoreUnknown);
      !st.has_value()) {
    return Fail(ErrorCode::kParseError, "malformed MCP credential store '" +
                                            path + "': " + st.error().message);
  }
  for (McpOAuthCredential& rec : store.credentials) {
    if (rec.server_url.empty()) {
      return Fail(ErrorCode::kParseError,
                  "malformed MCP credential store '" + path +
                      "': entry is missing \"server_url\"");
    }
    if (rec.token_type.empty()) rec.token_type = "Bearer";
  }
  return std::move(store.credentials);
}

Status WriteCredentialStore(const std::string& path,
                            const std::vector<McpOAuthCredential>& creds) {
  const std::string json = ToJsonString(CredentialStoreWire{creds});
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
                              const McpOAuthCredential& updated) {
  PIKE_ASSIGN_OR_RETURN(auto creds, ReadCredentialStore(path));
  bool replaced = false;
  for (McpOAuthCredential& e : creds) {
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

McpOAuthSession::McpOAuthSession(PassKey, pike::EventLoop& loop,
                                 std::string server_name,
                                 std::string server_url, McpOAuthConfig config,
                                 std::string store_path,
                                 AuthorizationPresenter presenter)
    : loop_(loop),
      server_name_(std::move(server_name)),
      server_url_(std::move(server_url)),
      config_(std::move(config)),
      store_path_(std::move(store_path)),
      presenter_(std::move(presenter)),
      http_(pike::HttpClient::CreateUntraced(loop)) {}

McpOAuthSession::~McpOAuthSession() { lifetime_.Invalidate(); }

McpProtocolError McpOAuthSession::MakeError(McpErrorKind kind,
                                            std::string msg) const {
  return {.kind = kind, .message = std::move(msg), .server = server_name_};
}

McpProtocolError McpOAuthSession::AuthRequired(std::string msg,
                                               long status) const {
  McpProtocolError err = MakeError(McpErrorKind::kAuthRequired, std::move(msg));
  err.http_status = status;
  if (!config_.authorization_endpoint.empty()) {
    err.authorization_url = config_.authorization_endpoint;
    err.message += " Re-authenticate at " + err.authorization_url;
  }
  return err;
}

McpProtocolError McpOAuthSession::MapTokenError(
    const pike::Error& error) const {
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

Status McpOAuthSession::Validate(bool needs_auth_endpoint) const {
  if (config_.client_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth configuration is missing \"client_id\"");
  }
  if (config_.token_endpoint.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth configuration is missing \"token_endpoint\"");
  }
  if (needs_auth_endpoint && config_.authorization_endpoint.empty()) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "MCP OAuth configuration is missing \"authorization_endpoint\"");
  }
  if (config_.authorize_timeout.count() <= 0 ||
      config_.token_timeout.count() <= 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth timeouts must be positive");
  }
  return Ok();
}

std::string McpOAuthSession::ResourceIndicator() const {
  return config_.resource.empty() ? server_url_ : config_.resource;
}

std::string McpOAuthSession::BuildAuthorizationUrl(
    std::string_view redirect_uri, std::string_view challenge,
    std::string_view state, std::string_view resource) const {
  std::string url = config_.authorization_endpoint;
  const char first = (url.find('?') == std::string::npos) ? '?' : '&';
  AppendParam(url, "response_type", "code", first);
  AppendParam(url, "client_id", config_.client_id, '&');
  AppendParam(url, "redirect_uri", redirect_uri, '&');
  AppendParam(url, "code_challenge", challenge, '&');
  AppendParam(url, "code_challenge_method", "S256", '&');
  AppendParam(url, "state", state, '&');
  if (!config_.scope.empty()) AppendParam(url, "scope", config_.scope, '&');
  if (!resource.empty()) AppendParam(url, "resource", resource, '&');
  return url;
}

pike::AsyncOp McpOAuthSession::StartPostForm(
    std::string body,
    std::move_only_function<void(Result<FormResponse>)> on_complete) {
  pike::HttpRequest req{
      .method = "POST",
      .url = config_.token_endpoint,
      .headers =
          {
              {.name = "Content-Type", .value = std::string{kFormContentType}},
              {.name = "Accept", .value = "application/json"},
          },
      .body = std::move(body),
      .connect_timeout = config_.token_timeout,
      .total_timeout = config_.token_timeout,
  };
  auto holder =
      std::make_shared<std::move_only_function<void(Result<FormResponse>)>>(
          std::move(on_complete));
  auto started = http_.StartBuffered(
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
            if (McpOAuthSession* s = weak.Get()) (void)s->http_.Cancel(op);
          },
  };
}

Result<McpOAuthCredential> McpOAuthSession::ParseTokenResponse(
    const FormResponse& resp, std::string prev_refresh) const {
  TokenResponseWire wire{};
  const bool parsed =
      pike::json::FromJsonString(resp.body, wire, kIgnoreUnknown).has_value();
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
    return Fail(ErrorCode::kProtocolError,
                "OAuth token endpoint returned a non-JSON body: " + resp.body);
  }
  if (!wire.access_token.has_value() || wire.access_token->empty()) {
    return Fail(ErrorCode::kProtocolError,
                "OAuth token response is missing \"access_token\"");
  }
  return McpOAuthCredential{
      .server_url = server_url_,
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
      .client_id = config_.client_id,
  };
}

McpResult<void> McpOAuthSession::PersistCredential(McpOAuthCredential updated) {
  if (const Status saved = UpsertCredentialOnDisk(store_path_, updated);
      !saved.has_value()) {
    return std::unexpected(
        MakeError(McpErrorKind::kProtocolError,
                  "cannot persist MCP credentials: " + saved.error().message));
  }
  credential_ = std::move(updated);
  return {};
}

McpResult<void> McpOAuthSession::FinishTokenExchange(
    Result<FormResponse> resp, std::string prev_refresh,
    std::string_view auth_fail_prefix, bool mark_authorized) {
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
  if (mark_authorized) authorized_once_ = true;
  return PersistCredential(std::move(*parsed));
}

pike::Task<McpResult<void>> McpOAuthSession::RunRefresh(
    pike::WeakHandle<McpOAuthSession> owner, std::string server) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(CancelledError(server));
  if (!self->credential_.has_value()) {
    co_return std::unexpected(
        self->AuthRequired("no refreshable MCP credential is stored"));
  }
  if (self->credential_->refresh_token.empty()) {
    co_return std::unexpected(
        self->AuthRequired("the stored MCP credential has no refresh token"));
  }
  if (const Status v = self->Validate(false); !v.has_value()) {
    co_return std::unexpected(
        self->MakeError(McpErrorKind::kProtocolError, v.error().message));
  }
  const std::string prev_refresh = self->credential_->refresh_token;
  const std::string resource = self->ResourceIndicator();
  std::string form;
  AppendParam(form, "grant_type", "refresh_token", '\0');
  AppendParam(form, "refresh_token", prev_refresh, '&');
  AppendParam(form, "client_id", self->config_.client_id, '&');
  if (!resource.empty()) AppendParam(form, "resource", resource, '&');

  auto resp = co_await pike::AwaitAsyncOp<Result<FormResponse>>(
      [self, form = std::move(form)](auto cb) mutable {
        return self->StartPostForm(std::move(form), std::move(cb));
      });
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(CancelledError(server));
  co_return self->FinishTokenExchange(
      std::move(resp), prev_refresh,
      "automatic MCP token refresh failed: ", false);
}

pike::Task<McpResult<void>> McpOAuthSession::RunAuthorizeInteractive(
    pike::WeakHandle<McpOAuthSession> owner, std::string server) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(CancelledError(server));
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
  auto listener = LoopbackListener::Bind(self->loop_);
  if (!listener.has_value()) {
    co_return std::unexpected(self->MapTokenError(listener.error()));
  }
  const std::string redirect_uri = (*listener)->RedirectUri();
  const std::string resource = self->ResourceIndicator();
  const std::string challenge = Base64UrlEncode(pike::Sha256Digest(*verifier));
  if (self->presenter_) {
    self->presenter_(self->BuildAuthorizationUrl(redirect_uri, challenge,
                                                 *state_token, resource));
  }
  auto code = co_await pike::AwaitAsyncOp<Result<std::string>>(
      [l = listener->get(),
       deadline = pike::EventLoop::Now() + self->config_.authorize_timeout,
       state = *state_token](auto cb) -> pike::AsyncOp {
        l->StartWaitForCode(deadline, state, std::move(cb));
        return pike::AsyncOp{.cancel = [l]() { l->CancelWait(); }};
      });
  (*listener).reset();
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(CancelledError(server));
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
  AppendParam(form, "client_id", self->config_.client_id, '&');
  AppendParam(form, "code_verifier", *verifier, '&');
  if (!resource.empty()) AppendParam(form, "resource", resource, '&');

  auto resp = co_await pike::AwaitAsyncOp<Result<FormResponse>>(
      [self, form = std::move(form)](auto cb) mutable {
        return self->StartPostForm(std::move(form), std::move(cb));
      });
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(CancelledError(server));
  co_return self->FinishTokenExchange(std::move(resp), {},
                                      "MCP OAuth authorization failed: ", true);
}

pike::Task<McpResult<std::string>> McpOAuthSession::RunPrepareBearer(
    pike::WeakHandle<McpOAuthSession> owner, std::string server) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(CancelledError(server));
  if (self->credential_.has_value() &&
      !self->credential_->access_token.empty() &&
      IsCredentialExpired(*self->credential_, NowUnixMillis())) {
    auto refreshed = co_await RunRefresh(owner, server);
    if (!refreshed.has_value()) {
      co_return std::unexpected(std::move(refreshed.error()));
    }
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(CancelledError(server));
  }
  co_return self->CurrentBearerHeader();
}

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
  auto session = std::make_unique<McpOAuthSession>(
      PassKey{}, loop, std::move(server_name), std::move(server_url),
      std::move(config), std::move(*path), std::move(presenter));
  for (McpOAuthCredential& e : *stored) {
    if (e.server_url == session->server_url_) {
      session->credential_ = std::move(e);
      break;
    }
  }
  if (const auto& cred = session->credential_;
      cred.has_value() && IsCredentialExpired(*cred, NowUnixMillis())) {
    if (cred->refresh_token.empty()) {
      session->credential_.reset();
    } else {
      const std::string server = session->server_name_;
      auto run = [](pike::EventLoop& lp, std::unique_ptr<McpOAuthSession> sess,
                    std::string srv)
          -> pike::Task<McpResult<std::unique_ptr<McpOAuthSession>>> {
        auto refreshed = co_await RunRefresh(sess->lifetime_.Weak(), srv);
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
            return std::unexpected(CancelledError(server));
          });
    }
  }
  return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
      loop, on_complete, std::move(session));
}

pike::AsyncOp McpOAuthSession::StartPrepareBearerHeader(
    BearerCallback on_complete) {
  const std::string server = server_name_;
  return detail::LaunchCancelableTask<McpResult<std::string>>(
      loop_, RunPrepareBearer(lifetime_.Weak(), server), std::move(on_complete),
      [server]() -> McpResult<std::string> {
        return std::unexpected(CancelledError(server));
      });
}

std::string McpOAuthSession::CurrentBearerHeader() const {
  if (!credential_.has_value() || credential_->access_token.empty()) return {};
  return "Bearer " + credential_->access_token;
}

pike::AsyncOp McpOAuthSession::StartRecoverFromUnauthorized(
    RecoverCallback on_complete) {
  const std::string server = server_name_;
  if (credential_.has_value() && !credential_->refresh_token.empty()) {
    return detail::LaunchCancelableTask<McpResult<void>>(
        loop_, RunRefresh(lifetime_.Weak(), server), std::move(on_complete),
        [server]() -> McpResult<void> {
          return std::unexpected(CancelledError(server));
        });
  }
  if (authorized_once_) {
    return detail::CompleteNow<McpResult<void>>(
        loop_, on_complete,
        std::unexpected(AuthRequired(
            "stored MCP credentials were rejected and no refresh token is "
            "available")));
  }
  return detail::LaunchCancelableTask<McpResult<void>>(
      loop_, RunAuthorizeInteractive(lifetime_.Weak(), server),
      std::move(on_complete), [server]() -> McpResult<void> {
        return std::unexpected(CancelledError(server));
      });
}

McpProtocolError McpOAuthSession::AuthRequiredError(std::string message) const {
  return AuthRequired(std::move(message));
}

Result<bool> McpOAuthSession::RemoveCredential(
    std::string_view server_url, std::string credential_store_path) {
  PIKE_ASSIGN_OR_RETURN(
      const std::string path,
      ResolveCredentialStorePath(std::move(credential_store_path)));
  PIKE_ASSIGN_OR_RETURN(auto creds, ReadCredentialStore(path));
  const std::size_t before = creds.size();
  std::erase_if(creds, [server_url](const McpOAuthCredential& e) {
    return e.server_url == server_url;
  });
  if (creds.size() == before) return false;
  PIKE_TRY(WriteCredentialStore(path, creds));
  return true;
}

}  // namespace pike::tools
