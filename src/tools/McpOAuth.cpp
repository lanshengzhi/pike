#include "McpInternal.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StringUtils.hpp"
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
#include <charconv>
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

namespace pike::tools {
namespace {

struct CredentialStoreWire {
  std::vector<McpOAuthCredential> credentials{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        pike::json::Field("credentials", &CredentialStoreWire::credentials)};
  }
};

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

McpProtocolError OAuthCancelled(std::string server) {
  return {.kind = McpErrorKind::kCancelled,
          .message = "Operation aborted",
          .server = std::move(server)};
}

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
    if (n > 0)
      filled += static_cast<std::size_t>(n);
    else if (n < 0 && errno != EINTR)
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
    } else if (!(n < 0 && errno == EINTR)) {
      return Fail(ErrorCode::kIoError,
                  "cannot read randomness for the OAuth flow: " +
                      std::string{std::strerror(errno)});
    }
  }
  return Ok();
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
      out.push_back(raw);
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4U) & 0x0fU]);
      out.push_back(kHex[c & 0x0fU]);
    }
  }
  return out;
}

void AppendParam(std::string& dst, std::string_view key, std::string_view val,
                 char sep = '&') {
  if (sep != '\0') dst.push_back(sep);
  dst += PercentEncode(key) + "=" + PercentEncode(val);
}

int HexDigit(char c) noexcept {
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
      const int hi = HexDigit(text[i + 1U]), lo = HexDigit(text[i + 2U]);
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

struct CallbackEndpoint {
  bool bind_ipv6{false};
  std::string redirect_host{"127.0.0.1"};
  std::uint16_t bind_port{0};
  std::string path{"/callback"};
  std::string explicit_redirect_uri{};
};

std::optional<std::uint16_t> ParseOAuthPort(std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  std::uint32_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  return (ec == std::errc{} && ptr == text.data() + text.size() &&
          parsed >= 1U && parsed <= 65535U)
             ? std::optional{static_cast<std::uint16_t>(parsed)}
             : std::nullopt;
}

Result<CallbackEndpoint> ResolveCallbackEndpoint(const McpOAuthConfig& cfg) {
  CallbackEndpoint ep{};
  ep.bind_port = cfg.callback_port.value_or(0);
  if (cfg.callback_url.empty()) {
    return ep;
  }
  const std::string_view url = cfg.callback_url;
  if (!url.starts_with("http://")) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth \"callback_url\" must be an http URI on localhost, "
                "127.0.0.1, or [::1] without query or fragment");
  }
  const std::string_view rest = url.substr(7U);
  if (rest.find_first_of("?#") != std::string_view::npos) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "MCP OAuth \"callback_url\" must not include query or fragment");
  }
  const std::size_t slash = rest.find('/');
  const std::string_view auth =
      slash == std::string_view::npos ? rest : rest.substr(0, slash);
  const std::string_view raw_path =
      slash == std::string_view::npos ? std::string_view{} : rest.substr(slash);
  std::string_view host = auth;
  std::optional<std::uint16_t> url_port;
  if (auth.starts_with('[')) {
    const std::size_t close = auth.find(']');
    if (close == std::string_view::npos) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth \"callback_url\" has an invalid IPv6 host");
    }
    host = auth.substr(0, close + 1U);
    const std::string_view pp = auth.substr(close + 1U);
    if (!pp.empty()) {
      if (!pp.starts_with(':')) {
        return Fail(ErrorCode::kInvalidArgument,
                    "MCP OAuth \"callback_url\" has an invalid port");
      }
      url_port = ParseOAuthPort(pp.substr(1U));
      if (!url_port.has_value()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "MCP OAuth \"callback_url\" has an invalid port");
      }
    }
  } else if (const std::size_t colon = auth.rfind(':');
             colon != std::string_view::npos) {
    host = auth.substr(0, colon);
    url_port = ParseOAuthPort(auth.substr(colon + 1U));
    if (!url_port.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth \"callback_url\" has an invalid port");
    }
  }
  if (host != "localhost" && host != "127.0.0.1" && host != "[::1]") {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth \"callback_url\" must use localhost, 127.0.0.1, or "
                "[::1]");
  }
  if (url_port.has_value() && cfg.callback_port.has_value() &&
      *url_port != *cfg.callback_port) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth \"callback_url\" and \"callback_port\" name "
                "different ports");
  }
  ep.bind_ipv6 = (host == "[::1]");
  ep.redirect_host = std::string{host};
  ep.bind_port = url_port.value_or(cfg.callback_port.value_or(0));
  ep.path = raw_path.empty() ? "/" : std::string{raw_path};
  if (url_port.has_value()) {
    ep.explicit_redirect_uri = cfg.callback_url;
  }
  return ep;
}

Result<std::string> ExtractCodeFromQuery(std::string_view query,
                                         std::string_view expected_state) {
  PIKE_ASSIGN_OR_RETURN(const auto pairs, ParseQuery(query));
  if (const std::string_view err = QueryValue(pairs, "error"); !err.empty()) {
    std::string msg =
        "authorization server returned error '" + std::string{err} + "'";
    if (const std::string_view d = QueryValue(pairs, "error_description");
        !d.empty()) {
      msg += ": " + std::string{d};
    }
    return Fail(ErrorCode::kAuthError, std::move(msg));
  }
  if (QueryValue(pairs, "state") != expected_state) {
    return Fail(
        ErrorCode::kAuthError,
        "OAuth redirect state does not match the authorization request");
  }
  const std::string_view c = QueryValue(pairs, "code");
  if (c.empty()) {
    return Fail(ErrorCode::kProtocolError,
                "OAuth redirect is missing the authorization code");
  }
  return std::string{c};
}

std::string NormalizeRedirectBase(std::string_view base) {
  std::string out{base};
  if (const std::size_t scheme = out.find("://"); scheme != std::string::npos) {
    if (out.find('/', scheme + 3U) == std::string::npos) {
      out.push_back('/');
    }
  }
  return out;
}

Result<std::string> ExtractCodeFromPastedRedirectUrl(
    std::string_view raw_url, std::string_view expected_redirect_uri,
    std::string_view expected_state) {
  std::string_view trimmed = pike::TrimAscii(raw_url);
  if (trimmed.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "pasted redirect URL is empty");
  }
  if (const std::size_t hash = trimmed.find('#');
      hash != std::string_view::npos) {
    trimmed = trimmed.substr(0, hash);
  }
  const std::size_t q = trimmed.find('?');
  const std::string_view base =
      q == std::string_view::npos ? trimmed : trimmed.substr(0, q);
  if (!base.starts_with("http://") && !base.starts_with("https://")) {
    return Fail(ErrorCode::kAuthError,
                "expected the full redirect URL from the browser address bar");
  }
  if (NormalizeRedirectBase(base) !=
      NormalizeRedirectBase(expected_redirect_uri)) {
    return Fail(ErrorCode::kAuthError,
                "pasted redirect URL does not match expected redirect URI '" +
                    std::string{expected_redirect_uri} + "'");
  }
  return ExtractCodeFromQuery(
      q == std::string_view::npos ? std::string_view{} : trimmed.substr(q + 1U),
      expected_state);
}

std::string BuildBasicAuthHeader(std::string_view client_id,
                                 std::string_view client_secret) {
  const std::string credentials =
      PercentEncode(client_id) + ":" + PercentEncode(client_secret);
  const std::span<const std::uint8_t> bytes{
      reinterpret_cast<const std::uint8_t*>(credentials.data()),
      credentials.size()};
  return "Basic " + pike::Base64Encode(bytes);
}

// RFC 8252 loopback redirect listener on loopback:<port><path>.
struct LoopbackListener {
  using CodeCallback = std::move_only_function<void(Result<std::string>)>;

  struct Conn {
    pike::UniqueFd fd{};
    std::string received{}, pending_write{};
    bool responded{false};
  };

  static Result<std::unique_ptr<LoopbackListener>> Bind(
      pike::EventLoop& loop, const CallbackEndpoint& endpoint) {
    auto l = std::make_unique<LoopbackListener>(loop, endpoint);
    const int family = endpoint.bind_ipv6 ? AF_INET6 : AF_INET;
    pike::UniqueFd fd{
        ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    if (!fd) {
      return Fail(ErrorCode::kIoError,
                  "cannot create the OAuth loopback socket: " +
                      std::string{std::strerror(errno)});
    }
    int one = 1;
    (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (endpoint.bind_ipv6) {
      sockaddr_in6 addr{};
      addr.sin6_family = AF_INET6;
      addr.sin6_addr = in6addr_loopback;
      addr.sin6_port = htons(endpoint.bind_port);
      if (::bind(fd.Get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
              0 ||
          ::listen(fd.Get(), 8) != 0) {
        return Fail(ErrorCode::kIoError,
                    "cannot bind the OAuth loopback listener to [::1]:" +
                        std::to_string(endpoint.bind_port) + ": " +
                        std::string{std::strerror(errno)});
      }
      socklen_t len = sizeof(addr);
      if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&addr), &len) !=
          0) {
        return Fail(ErrorCode::kIoError,
                    "cannot read the OAuth loopback port: " +
                        std::string{std::strerror(errno)});
      }
      l->port = ntohs(addr.sin6_port);
    } else {
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = htons(endpoint.bind_port);
      if (::bind(fd.Get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
              0 ||
          ::listen(fd.Get(), 8) != 0) {
        return Fail(ErrorCode::kIoError,
                    "cannot bind the OAuth loopback listener to 127.0.0.1:" +
                        std::to_string(endpoint.bind_port) + ": " +
                        std::string{std::strerror(errno)});
      }
      socklen_t len = sizeof(addr);
      if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&addr), &len) !=
          0) {
        return Fail(ErrorCode::kIoError,
                    "cannot read the OAuth loopback port: " +
                        std::string{std::strerror(errno)});
      }
      l->port = ntohs(addr.sin_port);
    }
    const int raw_fd = fd.Get();
    l->listen_fd = std::move(fd);
    if (const Status reg = loop.RegisterFd(
            raw_fd, EPOLLIN,
            [raw = l.get()](std::uint32_t) { raw->AcceptReady(); });
        !reg.has_value()) {
      (void)l->listen_fd.Close();
      return std::unexpected(reg.error());
    }
    return l;
  }

  LoopbackListener(pike::EventLoop& lp, CallbackEndpoint ep)
      : loop(lp), endpoint(std::move(ep)), timer(lp) {}
  ~LoopbackListener() { CloseSockets(); }
  LoopbackListener(const LoopbackListener&) = delete;
  LoopbackListener& operator=(const LoopbackListener&) = delete;
  LoopbackListener(LoopbackListener&&) = delete;
  LoopbackListener& operator=(LoopbackListener&&) = delete;

  std::string RedirectUri() const {
    if (!endpoint.explicit_redirect_uri.empty()) {
      return endpoint.explicit_redirect_uri;
    }
    return "http://" + endpoint.redirect_host + ":" + std::to_string(port) +
           endpoint.path;
  }

  void StartWaitForCode(pike::EventLoop::Deadline deadline,
                        std::string_view expected, CodeCallback cb) {
    expected_state = std::string{expected};
    on_complete = std::move(cb);
    waiting = true;
    timer.Schedule(deadline, [this]() {
      Finish(
          Fail(ErrorCode::kTimeout,
               "timed out waiting for the OAuth redirect on " + RedirectUri()));
    });
  }

  void CancelWait() {
    Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
  }

  void CloseListener() noexcept {
    if (listen_fd.Valid()) {
      (void)loop.RemoveFd(listen_fd.Get());
      (void)listen_fd.Close();
    }
  }

  void CloseConn(int fd) noexcept {
    if (const auto it = conns.find(fd); it != conns.end()) {
      (void)loop.RemoveFd(fd);
      conns.erase(it);
    }
  }

  void CloseSockets() noexcept {
    timer.Cancel();
    CloseListener();
    while (!conns.empty()) CloseConn(conns.begin()->first);
  }

  void Finish(Result<std::string> res) {
    if (!waiting) return;
    waiting = false;
    CloseSockets();
    if (auto cb = std::move(on_complete)) cb(std::move(res));
  }

  void MaybeComplete() {
    if (!waiting || (!code.has_value() && !failure.has_value())) return;
    for (const auto& [fd, c] : conns) {
      if (c.responded && !c.pending_write.empty()) return;
    }
    Finish(failure.has_value() ? Result<std::string>{std::unexpected(*failure)}
                               : Result<std::string>{*code});
  }

  void FailAndRespond(int fd, pike::Error err, int status,
                      std::string_view text) {
    if (!failure.has_value()) failure = std::move(err);
    CloseListener();
    Respond(fd, status, text, kFailurePage);
  }

  void Respond(int fd, int status, std::string_view text,
               std::string_view body) {
    const auto it = conns.find(fd);
    if (it == conns.end()) return;
    it->second.responded = true;
    it->second.pending_write =
        "HTTP/1.1 " + std::to_string(status) + " " + std::string{text} +
        "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
        std::to_string(body.size()) +
        "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n" +
        std::string{body};
    Flush(fd);
  }

  void Flush(int fd) {
    const auto it = conns.find(fd);
    if (it == conns.end()) return;
    Conn& c = it->second;
    while (!c.pending_write.empty()) {
      const ssize_t n = ::send(c.fd.Get(), c.pending_write.data(),
                               c.pending_write.size(), MSG_NOSIGNAL);
      if (n > 0) {
        c.pending_write.erase(0, static_cast<std::size_t>(n));
      } else if (n < 0 && errno == EAGAIN) {
        (void)loop.ModifyFd(c.fd.Get(), EPOLLIN | EPOLLOUT);
        return;
      } else {
        CloseConn(fd);
        return;
      }
    }
    CloseConn(fd);
    MaybeComplete();
  }

  void HandleCallback(int fd, std::string_view target) {
    const std::size_t q = target.find('?');
    if (target.substr(0, q) != endpoint.path) {
      Respond(fd, 404, "Not Found", kNotFoundPage);
      return;
    }
    auto extracted = ExtractCodeFromQuery(
        q == std::string_view::npos ? std::string_view{} : target.substr(q + 1),
        expected_state);
    if (!extracted.has_value()) {
      const bool oauth_err =
          extracted.error().message.starts_with("authorization server");
      FailAndRespond(fd, std::move(extracted.error()), oauth_err ? 200 : 400,
                     oauth_err ? "OK" : "Bad Request");
      return;
    }
    code = std::move(*extracted);
    CloseListener();
    Respond(fd, 200, "OK", kCallbackPage);
  }

  void ConnectionReady(int fd, std::uint32_t events) {
    const auto it = conns.find(fd);
    if (it == conns.end()) return;
    if ((events & (EPOLLERR | EPOLLHUP)) != 0 && (events & EPOLLIN) == 0) {
      CloseConn(fd);
      return;
    }
    if ((events & EPOLLIN) != 0) {
      bool peer_closed = false, too_large = false;
      std::array<char, 4096> buf{};
      for (;;) {
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n > 0) {
          const auto take = static_cast<std::size_t>(n);
          if (it->second.received.size() + take > kMaxLoopbackRequestBytes) {
            too_large = true;
            break;
          }
          it->second.received.append(buf.data(), take);
          continue;
        }
        if (n == 0) peer_closed = true;
        break;
      }
      if (!it->second.responded) {
        if (const std::size_t hend = it->second.received.find("\r\n\r\n");
            hend != std::string::npos) {
          const std::string_view req{it->second.received.data(), hend};
          const std::string_view line = req.substr(0, req.find("\r\n"));
          const std::size_t sp1 = line.find(' ');
          const std::size_t sp2 = sp1 == std::string_view::npos
                                      ? std::string_view::npos
                                      : line.find(' ', sp1 + 1);
          if (sp1 == std::string_view::npos || sp2 == std::string_view::npos ||
              line.substr(0, sp1) != "GET") {
            Respond(fd, 405, "Method Not Allowed", kNotFoundPage);
          } else {
            HandleCallback(fd, line.substr(sp1 + 1, sp2 - sp1 - 1));
          }
          return;
        }
        if (too_large) {
          Respond(fd, 431, "Request Header Fields Too Large", kFailurePage);
          return;
        }
      }
      if (peer_closed || too_large) {
        CloseConn(fd);
        return;
      }
    }
    if ((events & EPOLLOUT) != 0) Flush(fd);
  }

  void AcceptReady() {
    while (listen_fd.Valid()) {
      pike::UniqueFd fd{::accept4(listen_fd.Get(), nullptr, nullptr,
                                  SOCK_NONBLOCK | SOCK_CLOEXEC)};
      if (!fd) return;
      if (conns.size() >= kMaxLoopbackConnections) continue;
      const int raw = fd.Get();
      conns.emplace(raw, Conn{.fd = std::move(fd)});
      if (!loop.RegisterFd(
                   raw, EPOLLIN,
                   [this, raw](std::uint32_t ev) { ConnectionReady(raw, ev); })
               .has_value()) {
        CloseConn(raw);
      }
    }
  }

  pike::EventLoop& loop;
  CallbackEndpoint endpoint{};
  pike::UniqueFd listen_fd{};
  std::uint16_t port{0};
  pike::ScopedLoopTimer timer;
  bool waiting{false};
  CodeCallback on_complete{};
  std::string expected_state{};
  std::optional<std::string> code{};
  std::optional<pike::Error> failure{};
  std::map<int, Conn> conns{};
};

std::int64_t NowUnixMillis() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool IsCredentialExpired(const McpOAuthCredential& cred,
                         std::int64_t now_ms) noexcept {
  return cred.expires_at_unix_ms != 0 &&
         cred.expires_at_unix_ms <=
             now_ms + std::chrono::duration_cast<std::chrono::milliseconds>(
                          kRefreshSkew)
                          .count();
}

Result<std::string> ResolveCredentialStorePath(std::string explicit_path) {
  if (!explicit_path.empty()) return explicit_path;
  if (const char* env = std::getenv("PIKE_MCP_CREDENTIALS");
      env != nullptr && env[0] != '\0') {
    return std::string{env};
  }
  if (const auto dir = pike::config::DefaultDataDir()) {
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
  if (const Status st = pike::json::FromJson(
          doc->Root(), store,
          {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore});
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
  const std::string json = pike::json::ToJsonString(CredentialStoreWire{creds});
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

struct AuthCodeRace {
  bool done{false};
  LoopbackListener* listener{nullptr};
  pike::ScopedLoopTimer fallback_timer;
  pike::AsyncOp provider_op{};
  std::move_only_function<void(Result<std::string>)> complete{};

  explicit AuthCodeRace(pike::EventLoop& lp) : fallback_timer(lp) {}

  void Settle(Result<std::string> res) {
    if (done) return;
    done = true;
    fallback_timer.Cancel();
    auto cb = std::move(complete);
    pike::AsyncOp op = std::exchange(provider_op, {});
    LoopbackListener* l = std::exchange(listener, nullptr);
    op.Cancel();
    if (l != nullptr) l->CancelWait();
    if (cb) cb(std::move(res));
  }
};

pike::AsyncOp StartAuthCodeRace(
    pike::EventLoop& loop, LoopbackListener* listener,
    pike::EventLoop::Deadline deadline, const std::string& redirect_uri,
    const std::string& state_token,
    const McpOAuthSession::RedirectUrlProvider& redirect_provider,
    std::move_only_function<void(Result<std::string>)> cb) {
  auto race = std::make_shared<AuthCodeRace>(loop);
  race->listener = listener;
  race->complete = std::move(cb);
  if (listener != nullptr) {
    listener->StartWaitForCode(
        deadline, state_token,
        [race](Result<std::string> res) { race->Settle(std::move(res)); });
  } else {
    race->fallback_timer.Schedule(deadline, [race, redirect_uri]() {
      race->Settle(
          Fail(ErrorCode::kTimeout,
               "timed out waiting for the OAuth redirect on " + redirect_uri));
    });
  }
  if (redirect_provider && !race->done) {
    const bool has_listener = (listener != nullptr);
    pike::AsyncOp pop = redirect_provider(
        redirect_uri, [race, redirect_uri, state_token,
                       has_listener](Result<std::string> raw) {
          if (race->done) return;
          if (!raw.has_value()) {
            if (!has_listener) {
              race->Settle(std::unexpected(std::move(raw.error())));
            }
            return;
          }
          const std::string_view trimmed = pike::TrimAscii(*raw);
          if (trimmed.empty()) {
            if (!has_listener) {
              race->Settle(Fail(ErrorCode::kCancelled, "Operation aborted"));
            }
            return;
          }
          race->Settle(ExtractCodeFromPastedRedirectUrl(trimmed, redirect_uri,
                                                        state_token));
        });
    if (!race->done) {
      race->provider_op = std::move(pop);
    } else {
      pop.Cancel();
    }
  }
  return pike::AsyncOp{
      .cancel =
          [race]() {
            race->Settle(Fail(ErrorCode::kCancelled, "Operation aborted"));
          },
  };
}

}  // namespace

McpOAuthSession::McpOAuthSession(pike::EventLoop& lp, std::string srv_name,
                                 std::string srv_url, McpOAuthConfig cfg,
                                 std::string path, AuthorizationPresenter pres,
                                 RedirectUrlProvider redirect_provider)
    : loop_(lp),
      server_name_(std::move(srv_name)),
      server_url_(std::move(srv_url)),
      config_(std::move(cfg)),
      store_path_(std::move(path)),
      presenter_(std::move(pres)),
      redirect_url_provider_(std::move(redirect_provider)),
      http_(pike::HttpClient::CreateUntraced(lp)) {}

McpOAuthSession::~McpOAuthSession() { lifetime_.Invalidate(); }

McpProtocolError McpOAuthSession::MakeErr(McpErrorKind kind,
                                          std::string msg) const {
  return {.kind = kind, .message = std::move(msg), .server = server_name_};
}

McpProtocolError McpOAuthSession::AuthRequired(std::string msg,
                                               long status) const {
  McpProtocolError err = MakeErr(McpErrorKind::kAuthRequired, std::move(msg));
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
  if (error.code == ErrorCode::kCancelled)
    kind = McpErrorKind::kCancelled;
  else if (error.code == ErrorCode::kTimeout)
    kind = McpErrorKind::kTimeout;
  else if (error.code == ErrorCode::kNetworkError)
    kind = McpErrorKind::kTransportClosed;
  else if (error.code == ErrorCode::kRateLimited ||
           error.code == ErrorCode::kUpstreamServerError ||
           error.code == ErrorCode::kUpstreamBadRequest)
    kind = McpErrorKind::kHttpError;
  McpProtocolError mapped = MakeErr(kind, error.message);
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
  if (auto ep = ResolveCallbackEndpoint(config_); !ep.has_value()) {
    return std::unexpected(std::move(ep.error()));
  }
  return Ok();
}

pike::AsyncOp McpOAuthSession::StartPostForm(
    std::string body, std::string basic_auth_header,
    std::move_only_function<void(Result<FormResponse>)> on_complete) {
  std::vector<pike::HttpHeader> headers{
      {"Content-Type", "application/x-www-form-urlencoded"},
      {"Accept", "application/json"},
  };
  if (!basic_auth_header.empty()) {
    headers.push_back({"Authorization", std::move(basic_auth_header)});
  }
  pike::HttpRequest req{
      .method = "POST",
      .url = config_.token_endpoint,
      .headers = std::move(headers),
      .body = std::move(body),
      .connect_timeout = config_.token_timeout,
      .total_timeout = config_.token_timeout,
  };
  return detail::StartBufferedHttp(
      http_, lifetime_.Weak(), std::move(req), kMaxOAuthResponseBytes,
      [cb = std::move(on_complete)](Result<pike::HttpResponse> resp) mutable {
        if (!cb) return;
        if (!resp.has_value()) {
          cb(std::unexpected(std::move(resp.error())));
        } else if (resp->truncated) {
          cb(Fail(ErrorCode::kProtocolError,
                  "OAuth token endpoint response exceeded " +
                      std::to_string(kMaxOAuthResponseBytes) + " bytes"));
        } else {
          cb(FormResponse{resp->http_status, std::move(resp->body)});
        }
      });
}

pike::Task<Result<McpOAuthSession::FormResponse>>
McpOAuthSession::PostTokenWithSecretFallback(
    pike::WeakHandle<McpOAuthSession> owner, std::string base_form) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) {
    co_return Fail(ErrorCode::kCancelled, "Operation aborted");
  }
  std::string post_form = base_form;
  AppendParam(post_form, "client_id", self->config_.client_id);
  if (!self->config_.client_secret.empty()) {
    AppendParam(post_form, "client_secret", self->config_.client_secret);
  }
  auto resp = co_await pike::AwaitAsyncOp<Result<FormResponse>>(
      [self, body = std::move(post_form)](auto cb) mutable {
        return self->StartPostForm(std::move(body), {}, std::move(cb));
      });
  self = owner.Get();
  if (self == nullptr) {
    co_return Fail(ErrorCode::kCancelled, "Operation aborted");
  }
  // If client_secret_post was rejected with HTTP 401 and a client_secret is
  // configured, retry once using RFC 6749 section 2.3.1 client_secret_basic.
  if (resp.has_value() && resp->status == 401 &&
      !self->config_.client_secret.empty()) {
    const std::string basic = BuildBasicAuthHeader(self->config_.client_id,
                                                   self->config_.client_secret);
    resp = co_await pike::AwaitAsyncOp<Result<FormResponse>>(
        [self, body = std::move(base_form), basic](auto cb) mutable {
          return self->StartPostForm(std::move(body), std::move(basic),
                                     std::move(cb));
        });
  }
  co_return resp;
}

Result<McpOAuthCredential> McpOAuthSession::ParseTokenResponse(
    const FormResponse& resp, std::string prev_refresh) const {
  auto doc = pike::json::ParseDoc(resp.body);
  const bool parsed = doc.has_value() && doc->Root().IsObject();
  if (resp.status < 200 || resp.status >= 300) {
    std::string msg =
        "OAuth token endpoint returned HTTP " + std::to_string(resp.status);
    if (parsed) {
      if (const auto err = doc->Root().GetString("error");
          err.has_value() && !err->empty()) {
        msg += " (error '" + std::string{*err} + "'";
        if (const auto d = doc->Root().GetString("error_description");
            d.has_value() && !d->empty()) {
          msg += ": " + std::string{*d};
        }
        msg += ")";
      }
    }
    ErrorCode code = ErrorCode::kUpstreamBadRequest;
    if (resp.status == 400 || resp.status == 401 || resp.status == 403)
      code = ErrorCode::kAuthError;
    else if (resp.status == 429)
      code = ErrorCode::kRateLimited;
    else if (resp.status >= 500)
      code = ErrorCode::kUpstreamServerError;
    return Fail(code, std::move(msg))
        .WithSysOrHttpCode(static_cast<std::int64_t>(resp.status));
  }
  if (!parsed) {
    return Fail(ErrorCode::kProtocolError,
                "OAuth token endpoint returned a non-JSON body: " + resp.body);
  }
  const pike::json::View root = doc->Root();
  const auto access = root.GetString("access_token");
  if (!access.has_value() || access->empty()) {
    return Fail(ErrorCode::kProtocolError,
                "OAuth token response is missing \"access_token\"");
  }
  const auto refresh = root.GetString("refresh_token");
  const auto ttype = root.GetString("token_type");
  const auto scope = root.GetString("scope");
  const auto expires_in = root.GetInt64("expires_in");
  return McpOAuthCredential{
      .server_url = server_url_,
      .access_token = std::string{*access},
      .refresh_token = (refresh.has_value() && !refresh->empty())
                           ? std::string{*refresh}
                           : std::move(prev_refresh),
      .token_type = (ttype.has_value() && !ttype->empty()) ? std::string{*ttype}
                                                           : "Bearer",
      .scope = scope.has_value() ? std::string{*scope} : std::string{},
      .client_id = config_.client_id,
      .expires_at_unix_ms = (expires_in.has_value() && *expires_in > 0)
                                ? (NowUnixMillis() + *expires_in * 1000)
                                : 0,
  };
}

McpResult<void> McpOAuthSession::FinishTokenExchange(
    Result<FormResponse> resp, std::string prev_refresh,
    std::string_view auth_fail_prefix, bool mark_authorized) {
  if (!resp.has_value()) return std::unexpected(MapTokenError(resp.error()));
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
  auto creds = ReadCredentialStore(store_path_);
  if (!creds.has_value()) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "cannot persist MCP credentials: " + creds.error().message));
  }
  const auto it =
      std::ranges::find_if(*creds, [&](const McpOAuthCredential& e) {
        return e.server_url == parsed->server_url;
      });
  if (it != creds->end())
    *it = *parsed;
  else
    creds->push_back(*parsed);
  if (const Status saved = WriteCredentialStore(store_path_, *creds);
      !saved.has_value()) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "cannot persist MCP credentials: " + saved.error().message));
  }
  credential_ = std::move(*parsed);
  return {};
}

pike::Task<McpResult<void>> McpOAuthSession::RunRefresh(
    pike::WeakHandle<McpOAuthSession> owner, std::string server) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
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
        self->MakeErr(McpErrorKind::kProtocolError, v.error().message));
  }
  const std::string prev_refresh = self->credential_->refresh_token;
  const std::string& resource = self->config_.resource.empty()
                                    ? self->server_url_
                                    : self->config_.resource;
  std::string form;
  AppendParam(form, "grant_type", "refresh_token", '\0');
  AppendParam(form, "refresh_token", prev_refresh);
  if (!resource.empty()) AppendParam(form, "resource", resource);

  auto resp = co_await PostTokenWithSecretFallback(owner, std::move(form));
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  co_return self->FinishTokenExchange(
      std::move(resp), prev_refresh,
      "automatic MCP token refresh failed: ", false);
}

pike::Task<McpResult<void>> McpOAuthSession::RunAuthorizeInteractive(
    pike::WeakHandle<McpOAuthSession> owner, std::string server) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (const Status v = self->Validate(true); !v.has_value()) {
    co_return std::unexpected(
        self->MakeErr(McpErrorKind::kProtocolError, v.error().message));
  }
  const AuthorizationPresenter presenter = self->presenter_;
  const RedirectUrlProvider redirect_provider = self->redirect_url_provider_;
  if (!presenter && !redirect_provider) {
    co_return std::unexpected(
        self->AuthRequired("MCP server requires OAuth sign-in"));
  }

  std::array<std::uint8_t, 32> verifier_bytes{};
  std::array<std::uint8_t, 16> state_bytes{};
  if (const Status r = FillRandom(verifier_bytes); !r.has_value()) {
    co_return std::unexpected(self->MapTokenError(r.error()));
  }
  if (const Status r = FillRandom(state_bytes); !r.has_value()) {
    co_return std::unexpected(self->MapTokenError(r.error()));
  }
  const std::string verifier = Base64UrlEncode(verifier_bytes);
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string state_token;
  state_token.reserve(32);
  for (const std::uint8_t b : state_bytes) {
    state_token.push_back(kHex[(b >> 4U) & 0x0fU]);
    state_token.push_back(kHex[b & 0x0fU]);
  }

  auto endpoint = ResolveCallbackEndpoint(self->config_);
  if (!endpoint.has_value()) {
    co_return std::unexpected(
        self->MakeErr(McpErrorKind::kProtocolError, endpoint.error().message));
  }
  std::unique_ptr<LoopbackListener> listener;
  std::string redirect_uri;
  if (auto bound = LoopbackListener::Bind(self->loop_, *endpoint);
      bound.has_value()) {
    listener = std::move(*bound);
    redirect_uri = listener->RedirectUri();
  } else if (redirect_provider && !endpoint->explicit_redirect_uri.empty()) {
    redirect_uri = endpoint->explicit_redirect_uri;
  } else {
    co_return std::unexpected(self->MapTokenError(bound.error()));
  }
  const std::string resource = self->config_.resource.empty()
                                   ? self->server_url_
                                   : self->config_.resource;
  if (presenter) {
    std::string auth_url = self->config_.authorization_endpoint;
    AppendParam(auth_url, "response_type", "code",
                auth_url.find('?') == std::string::npos ? '?' : '&');
    AppendParam(auth_url, "client_id", self->config_.client_id);
    AppendParam(auth_url, "redirect_uri", redirect_uri);
    AppendParam(auth_url, "code_challenge",
                Base64UrlEncode(pike::Sha256Digest(verifier)));
    AppendParam(auth_url, "code_challenge_method", "S256");
    AppendParam(auth_url, "state", state_token);
    if (!self->config_.scope.empty()) {
      AppendParam(auth_url, "scope", self->config_.scope);
    }
    if (!resource.empty()) AppendParam(auth_url, "resource", resource);
    presenter(auth_url);
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  }

  auto code = co_await pike::AwaitAsyncOp<Result<std::string>>(
      [&loop = self->loop_, l = listener.get(),
       deadline = pike::EventLoop::Now() + self->config_.authorize_timeout,
       redirect_uri, state_token, redirect_provider](auto cb) {
        return StartAuthCodeRace(loop, l, deadline, redirect_uri, state_token,
                                 redirect_provider, std::move(cb));
      });
  listener.reset();
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (!code.has_value()) {
    if (code.error().code == ErrorCode::kAuthError) {
      co_return std::unexpected(self->AuthRequired(
          "MCP OAuth authorization failed: " + code.error().message));
    }
    co_return std::unexpected(self->MapTokenError(code.error()));
  }
  std::string form;
  AppendParam(form, "grant_type", "authorization_code", '\0');
  AppendParam(form, "code", *code);
  AppendParam(form, "redirect_uri", redirect_uri);
  AppendParam(form, "code_verifier", verifier);
  if (!resource.empty()) AppendParam(form, "resource", resource);

  auto resp = co_await PostTokenWithSecretFallback(owner, std::move(form));
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  co_return self->FinishTokenExchange(std::move(resp), {},
                                      "MCP OAuth authorization failed: ", true);
}

pike::Task<McpResult<std::string>> McpOAuthSession::RunPrepareBearer(
    pike::WeakHandle<McpOAuthSession> owner, std::string server) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (self->credential_.has_value() &&
      !self->credential_->access_token.empty() &&
      IsCredentialExpired(*self->credential_, NowUnixMillis())) {
    auto refreshed = co_await RunRefresh(owner, server);
    if (!refreshed.has_value()) {
      co_return std::unexpected(std::move(refreshed.error()));
    }
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  }
  co_return self->CurrentBearerHeader();
}

pike::AsyncOp McpOAuthSession::StartOpen(
    pike::EventLoop& loop, std::string server_name, std::string server_url,
    McpOAuthConfig config, OpenCallback on_complete,
    std::string credential_store_path, AuthorizationPresenter presenter,
    RedirectUrlProvider redirect_url_provider) {
  auto fail_open = [&](std::string msg) {
    return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
        loop, on_complete,
        std::unexpected(McpProtocolError{.kind = McpErrorKind::kProtocolError,
                                         .message = std::move(msg),
                                         .server = std::move(server_name)}));
  };
  auto path = ResolveCredentialStorePath(std::move(credential_store_path));
  if (!path.has_value()) return fail_open(path.error().message);
  auto stored = ReadCredentialStore(*path);
  if (!stored.has_value()) return fail_open(stored.error().message);

  auto session = std::make_unique<McpOAuthSession>(
      loop, std::move(server_name), std::move(server_url), std::move(config),
      std::move(*path), std::move(presenter), std::move(redirect_url_provider));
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
            return std::unexpected(OAuthCancelled(server));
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
        return std::unexpected(OAuthCancelled(server));
      });
}

std::string McpOAuthSession::CurrentBearerHeader() const {
  return (!credential_.has_value() || credential_->access_token.empty())
             ? std::string{}
             : ("Bearer " + credential_->access_token);
}

pike::AsyncOp McpOAuthSession::StartRecoverFromUnauthorized(
    RecoverCallback on_complete) {
  const std::string server = server_name_;
  if (credential_.has_value() && !credential_->refresh_token.empty()) {
    return detail::LaunchCancelableTask<McpResult<void>>(
        loop_, RunRefresh(lifetime_.Weak(), server), std::move(on_complete),
        [server]() -> McpResult<void> {
          return std::unexpected(OAuthCancelled(server));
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
        return std::unexpected(OAuthCancelled(server));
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
