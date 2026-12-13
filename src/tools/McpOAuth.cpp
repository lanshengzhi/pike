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
#include <initializer_list>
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

struct ParsedSimpleUrl {
  std::string scheme{};
  std::string origin{};
  std::string host{};
  std::string path{"/"};
  std::string without_fragment{};
};

std::optional<ParsedSimpleUrl> ParseSimpleHttpUrl(std::string_view raw) {
  const std::size_t hash = raw.find('#');
  const std::string_view no_frag =
      hash == std::string_view::npos ? raw : raw.substr(0, hash);
  std::string scheme;
  std::string_view rest;
  if (no_frag.size() > 7U &&
      pike::EqualsIgnoreCaseAscii(no_frag.substr(0, 7U), "http://")) {
    scheme = "http";
    rest = no_frag.substr(7U);
  } else if (no_frag.size() > 8U &&
             pike::EqualsIgnoreCaseAscii(no_frag.substr(0, 8U), "https://")) {
    scheme = "https";
    rest = no_frag.substr(8U);
  } else {
    return std::nullopt;
  }
  const std::size_t auth_end = rest.find_first_of("/?");
  const std::string_view authority =
      auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
  if (authority.empty() || authority.find('@') != std::string_view::npos) {
    return std::nullopt;
  }
  std::string_view host = authority;
  if (authority.starts_with('[')) {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos) return std::nullopt;
    host = authority.substr(0, close + 1U);
  } else if (const std::size_t colon = authority.rfind(':');
             colon != std::string_view::npos) {
    host = authority.substr(0, colon);
  }
  if (host.empty()) return std::nullopt;
  std::string path = "/";
  if (auth_end != std::string_view::npos && rest[auth_end] == '/') {
    const std::size_t q = rest.find('?', auth_end);
    path.assign(rest.substr(auth_end, q == std::string_view::npos
                                          ? std::string_view::npos
                                          : q - auth_end));
  }
  ParsedSimpleUrl out;
  out.scheme = std::move(scheme);
  out.origin = out.scheme + "://" + std::string{authority};
  out.host = std::string{host};
  out.path = std::move(path);
  out.without_fragment = std::string{no_frag};
  return out;
}

std::string PathSuffix(std::string_view path) {
  while (!path.empty() && path.back() == '/') path.remove_suffix(1U);
  return std::string{path};
}

std::string_view TrimTrailingSlashes(std::string_view s) noexcept {
  while (!s.empty() && s.back() == '/') s.remove_suffix(1U);
  return s;
}

bool IsDiscoveryMiss(long status) noexcept {
  return (status >= 400 && status < 500) || status == 502;
}

bool ValidateProtectedResourceMatch(std::string_view server_url,
                                    std::string_view configured_resource) {
  const auto req = ParseSimpleHttpUrl(server_url);
  const auto cfg = ParseSimpleHttpUrl(configured_resource);
  if (!req.has_value() || !cfg.has_value()) return false;
  if (!pike::EqualsIgnoreCaseAscii(req->origin, cfg->origin)) return false;
  std::string req_path = req->path;
  if (req_path.empty() || req_path.back() != '/') req_path.push_back('/');
  std::string cfg_path = cfg->path;
  if (cfg_path.empty() || cfg_path.back() != '/') cfg_path.push_back('/');
  return req_path.starts_with(cfg_path);
}

std::string MergeScopes(std::initializer_list<std::string_view> lists) {
  std::vector<std::string> tokens;
  for (std::string_view list : lists) {
    std::size_t pos = 0;
    while (pos < list.size()) {
      while (pos < list.size() && (list[pos] == ' ' || list[pos] == '\t' ||
                                   list[pos] == '\r' || list[pos] == '\n')) {
        ++pos;
      }
      const std::size_t start = pos;
      while (pos < list.size() && list[pos] != ' ' && list[pos] != '\t' &&
             list[pos] != '\r' && list[pos] != '\n') {
        ++pos;
      }
      if (pos > start) {
        const std::string_view tok = list.substr(start, pos - start);
        if (std::ranges::none_of(
                tokens, [tok](const std::string& e) { return e == tok; })) {
          tokens.emplace_back(tok);
        }
      }
    }
  }
  std::string out;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (i > 0) out.push_back(' ');
    out += tokens[i];
  }
  return out;
}

std::string StepUpScope(std::string_view granted, std::string_view challenged) {
  if (pike::TrimAscii(challenged).empty()) return {};
  return MergeScopes({granted, challenged});
}

std::string ExtractAuthParam(std::string_view params,
                             std::string_view target_key) {
  std::size_t i = 0;
  while (i < params.size()) {
    while (i < params.size() &&
           (params[i] == ' ' || params[i] == '\t' || params[i] == ',')) {
      ++i;
    }
    if (i >= params.size()) break;
    const std::size_t key_start = i;
    while (i < params.size() && params[i] != '=' && params[i] != ',' &&
           params[i] != ' ' && params[i] != '\t') {
      ++i;
    }
    const std::string_view key = params.substr(key_start, i - key_start);
    while (i < params.size() && (params[i] == ' ' || params[i] == '\t')) ++i;
    if (i >= params.size() || params[i] != '=') {
      while (i < params.size() && params[i] != ',') ++i;
      continue;
    }
    ++i;  // skip '='
    while (i < params.size() && (params[i] == ' ' || params[i] == '\t')) ++i;
    std::string value;
    if (i < params.size() && params[i] == '"') {
      ++i;
      while (i < params.size() && params[i] != '"') {
        if (params[i] == '\\' && i + 1U < params.size()) {
          value.push_back(params[i + 1U]);
          i += 2U;
        } else {
          value.push_back(params[i++]);
        }
      }
      if (i < params.size() && params[i] == '"') ++i;
    } else {
      const std::size_t val_start = i;
      while (i < params.size() && params[i] != ',' && params[i] != ' ' &&
             params[i] != '\t') {
        ++i;
      }
      value.assign(params.substr(val_start, i - val_start));
    }
    if (pike::EqualsIgnoreCaseAscii(key, target_key)) {
      return value;
    }
  }
  return {};
}

std::vector<std::string> ReadJsonStringArray(pike::json::View obj,
                                             std::string_view key) {
  std::vector<std::string> out;
  const pike::json::View v = obj.Find(key);
  if (!v || !v.IsArray()) return out;
  for (auto it = v.ArrayIter(); it.Next();) {
    if (const auto s = it.Value().AsString(); s.has_value() && !s->empty()) {
      out.emplace_back(*s);
    }
  }
  return out;
}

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

McpOAuthChallenge ParseWwwAuthenticateChallenge(std::string_view header) {
  McpOAuthChallenge out{};
  const std::string_view trimmed = pike::TrimAscii(header);
  if (trimmed.empty()) return out;
  std::size_t pos = 0;
  std::string_view params{};
  while (pos < trimmed.size()) {
    while (
        pos < trimmed.size() &&
        (trimmed[pos] == ' ' || trimmed[pos] == '\t' || trimmed[pos] == ',')) {
      ++pos;
    }
    if (pos >= trimmed.size()) break;
    const std::size_t tok_start = pos;
    while (pos < trimmed.size() && trimmed[pos] != ' ' &&
           trimmed[pos] != '\t' && trimmed[pos] != ',') {
      ++pos;
    }
    const std::string_view tok = trimmed.substr(tok_start, pos - tok_start);
    if (pike::EqualsIgnoreCaseAscii(tok, "Bearer") ||
        pike::EqualsIgnoreCaseAscii(tok, "DPoP")) {
      out.is_bearer_or_dpop = true;
      params = trimmed.substr(pos);
      break;
    }
    // Skip ahead past any parameters of an unrelated challenge (e.g. Basic).
    bool in_quotes = false;
    while (pos < trimmed.size()) {
      if (trimmed[pos] == '"' && (pos == 0 || trimmed[pos - 1U] != '\\')) {
        in_quotes = !in_quotes;
      } else if (!in_quotes && trimmed[pos] == ',') {
        ++pos;
        break;
      }
      ++pos;
    }
  }
  if (!out.is_bearer_or_dpop) return out;
  const std::string rm = ExtractAuthParam(params, "resource_metadata");
  if (!rm.empty() && ParseSimpleHttpUrl(rm).has_value()) {
    out.resource_metadata_url = rm;
  }
  out.scope = ExtractAuthParam(params, "scope");
  out.error = ExtractAuthParam(params, "error");
  out.error_description = ExtractAuthParam(params, "error_description");
  return out;
}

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
      http_(pike::HttpClient::CreateUntraced(lp)),
      auth_endpoint_(config_.authorization_endpoint),
      token_endpoint_(config_.token_endpoint),
      client_id_(config_.client_id),
      client_secret_(config_.client_secret) {}

McpOAuthSession::~McpOAuthSession() { lifetime_.Invalidate(); }

void McpOAuthSession::SeedFromCredential(const McpOAuthCredential& cred) {
  if (auth_endpoint_.empty() && !cred.authorization_endpoint.empty()) {
    auth_endpoint_ = cred.authorization_endpoint;
  }
  if (token_endpoint_.empty() && !cred.token_endpoint.empty()) {
    token_endpoint_ = cred.token_endpoint;
  }
  if (registration_endpoint_.empty() && !cred.registration_endpoint.empty()) {
    registration_endpoint_ = cred.registration_endpoint;
  }
  if (client_id_.empty() && !cred.client_id.empty()) {
    client_id_ = cred.client_id;
  }
  if (client_secret_.empty() && config_.client_id.empty() &&
      !cred.client_secret.empty()) {
    client_secret_ = cred.client_secret;
  }
  if (discovered_resource_.empty() && !cred.resource.empty()) {
    discovered_resource_ = cred.resource;
  }
  if (registered_redirect_uri_.empty() && !cred.redirect_uri.empty()) {
    registered_redirect_uri_ = cred.redirect_uri;
  }
}

std::string McpOAuthSession::EffectiveResource() const {
  if (!config_.resource.empty()) return config_.resource;
  if (!discovered_resource_.empty()) return discovered_resource_;
  return server_url_;
}

std::string McpOAuthSession::ResolveEffectiveScope(
    bool is_step_up, std::string_view challenge_scope) const {
  if (is_step_up) {
    const std::string_view granted = credential_.has_value()
                                         ? std::string_view{credential_->scope}
                                         : std::string_view{};
    const std::string stepped = StepUpScope(granted, challenge_scope);
    std::string merged = MergeScopes({config_.scope, stepped});
    if (!merged.empty()) return merged;
    return MergeScopes({granted, discovered_scope_});
  }
  if (!config_.scope.empty() && !challenge_scope.empty()) {
    return MergeScopes({config_.scope, challenge_scope});
  }
  if (!challenge_scope.empty()) return std::string{challenge_scope};
  if (!config_.scope.empty()) return config_.scope;
  return discovered_scope_;
}

Status McpOAuthSession::PersistCurrentRecord(const McpOAuthCredential& record) {
  PIKE_ASSIGN_OR_RETURN(auto creds, ReadCredentialStore(store_path_));
  const auto it = std::ranges::find_if(creds, [&](const McpOAuthCredential& e) {
    return e.server_url == record.server_url;
  });
  if (it != creds.end()) {
    *it = record;
  } else {
    creds.push_back(record);
  }
  return WriteCredentialStore(store_path_, creds);
}

McpProtocolError McpOAuthSession::MakeErr(McpErrorKind kind,
                                          std::string msg) const {
  return {.kind = kind, .message = std::move(msg), .server = server_name_};
}

McpProtocolError McpOAuthSession::AuthRequired(std::string msg,
                                               long status) const {
  McpProtocolError err = MakeErr(McpErrorKind::kAuthRequired, std::move(msg));
  err.http_status = status;
  if (!auth_endpoint_.empty()) {
    err.authorization_url = auth_endpoint_;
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

Status McpOAuthSession::ValidateEndpoints(bool needs_auth_endpoint) const {
  if (client_id_.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth configuration is missing \"client_id\"");
  }
  if (token_endpoint_.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP OAuth configuration is missing \"token_endpoint\"");
  }
  if (needs_auth_endpoint && auth_endpoint_.empty()) {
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

pike::AsyncOp McpOAuthSession::StartGetJson(
    std::string url,
    std::move_only_function<void(Result<FormResponse>)> on_complete) {
  pike::HttpRequest req{
      .method = "GET",
      .url = std::move(url),
      .headers =
          {
              {"Accept", "application/json"},
              {"MCP-Protocol-Version", std::string{kMcpProtocolVersion}},
          },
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
                  "OAuth metadata response exceeded " +
                      std::to_string(kMaxOAuthResponseBytes) + " bytes"));
        } else {
          cb(FormResponse{resp->http_status, std::move(resp->body)});
        }
      });
}

pike::AsyncOp McpOAuthSession::StartPostJson(
    std::string url, std::string json_body,
    std::move_only_function<void(Result<FormResponse>)> on_complete) {
  pike::HttpRequest req{
      .method = "POST",
      .url = std::move(url),
      .headers =
          {
              {"Content-Type", "application/json"},
              {"Accept", "application/json"},
          },
      .body = std::move(json_body),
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
                  "OAuth registration response exceeded " +
                      std::to_string(kMaxOAuthResponseBytes) + " bytes"));
        } else {
          cb(FormResponse{resp->http_status, std::move(resp->body)});
        }
      });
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
      .url = token_endpoint_,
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

McpResult<void> McpOAuthSession::ApplyProtectedResourceMetadata(
    std::string_view body, std::string& auth_server_url_out) {
  auto doc = pike::json::ParseDoc(body);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return std::unexpected(MakeErr(
        McpErrorKind::kProtocolError,
        "OAuth protected resource metadata is not a valid JSON object"));
  }
  const pike::json::View root = doc->Root();
  if (const auto res = root.GetString("resource");
      res.has_value() && !res->empty()) {
    if (!ValidateProtectedResourceMatch(server_url_, *res)) {
      return std::unexpected(
          MakeErr(McpErrorKind::kProtocolError,
                  "OAuth protected resource '" + std::string{*res} +
                      "' does not match MCP server '" + server_url_ + "'"));
    }
    discovered_resource_.assign(*res);
  }
  const auto auth_servers = ReadJsonStringArray(root, "authorization_servers");
  if (!auth_servers.empty() &&
      ParseSimpleHttpUrl(auth_servers[0]).has_value()) {
    auth_server_url_out = auth_servers[0];
  }
  const auto scopes = ReadJsonStringArray(root, "scopes_supported");
  if (!scopes.empty()) {
    std::string joined;
    for (std::size_t i = 0; i < scopes.size(); ++i) {
      if (i > 0) joined.push_back(' ');
      joined += scopes[i];
    }
    discovered_scope_ = std::move(joined);
  }
  return {};
}

McpResult<void> McpOAuthSession::ApplyAuthorizationServerMetadata(
    std::string_view body, std::string_view expected_issuer,
    std::string resource_metadata_url) {
  auto doc = pike::json::ParseDoc(body);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return std::unexpected(MakeErr(
        McpErrorKind::kProtocolError,
        "OAuth authorization server metadata is not a valid JSON object"));
  }
  const pike::json::View root = doc->Root();
  const auto issuer = root.GetString("issuer");
  if (!issuer.has_value() || issuer->empty()) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "OAuth authorization server metadata is missing \"issuer\""));
  }
  if (TrimTrailingSlashes(*issuer) != TrimTrailingSlashes(expected_issuer)) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "OAuth authorization server issuer mismatch: expected '" +
                    std::string{expected_issuer} + "', got '" +
                    std::string{*issuer} + "'"));
  }
  const auto auth_ep = root.GetString("authorization_endpoint");
  const auto tok_ep = root.GetString("token_endpoint");
  if (!auth_ep.has_value() || !ParseSimpleHttpUrl(*auth_ep).has_value() ||
      !tok_ep.has_value() || !ParseSimpleHttpUrl(*tok_ep).has_value()) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "OAuth authorization server metadata has missing or invalid "
                "endpoints"));
  }
  const auto resp_types = ReadJsonStringArray(root, "response_types_supported");
  if (!resp_types.empty() &&
      std::ranges::find(resp_types, "code") == resp_types.end()) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "OAuth authorization server does not support response_type "
                "'code'"));
  }
  const auto pkce_methods =
      ReadJsonStringArray(root, "code_challenge_methods_supported");
  if (!pkce_methods.empty() &&
      std::ranges::find(pkce_methods, "S256") == pkce_methods.end()) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "OAuth authorization server does not support PKCE S256"));
  }
  if (const auto reg_ep = root.GetString("registration_endpoint");
      reg_ep.has_value() && !reg_ep->empty()) {
    if (!ParseSimpleHttpUrl(*reg_ep).has_value()) {
      return std::unexpected(
          MakeErr(McpErrorKind::kProtocolError,
                  "OAuth registration_endpoint is not a valid http(s) URL"));
    }
    registration_endpoint_.assign(*reg_ep);
  }
  if (config_.authorization_endpoint.empty()) {
    auth_endpoint_.assign(*auth_ep);
  }
  if (config_.token_endpoint.empty()) {
    token_endpoint_.assign(*tok_ep);
  }
  token_auth_methods_ =
      ReadJsonStringArray(root, "token_endpoint_auth_methods_supported");
  discovered_ = true;
  last_resource_metadata_url_ = std::move(resource_metadata_url);
  return {};
}

pike::Task<McpResult<std::string>> McpOAuthSession::DiscoverAuthServerUrl(
    pike::WeakHandle<McpOAuthSession> owner, std::string server,
    std::string resource_metadata_url) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  const auto server_parsed = ParseSimpleHttpUrl(self->server_url_);
  if (!server_parsed.has_value()) {
    co_return std::unexpected(self->MakeErr(
        McpErrorKind::kProtocolError,
        "invalid MCP server URL for OAuth discovery: " + self->server_url_));
  }

  std::vector<std::string> prm_urls;
  if (!resource_metadata_url.empty() &&
      ParseSimpleHttpUrl(resource_metadata_url).has_value()) {
    prm_urls.push_back(std::move(resource_metadata_url));
  } else {
    const std::string suffix = PathSuffix(server_parsed->path);
    prm_urls.push_back(server_parsed->origin +
                       "/.well-known/oauth-protected-resource" + suffix);
    if (!suffix.empty()) {
      prm_urls.push_back(server_parsed->origin +
                         "/.well-known/oauth-protected-resource");
    }
  }

  std::string auth_server_url;
  for (const std::string& url : prm_urls) {
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
    auto resp =
        co_await pike::AwaitAsyncOp<Result<FormResponse>>([self, url](auto cb) {
          return self->StartGetJson(url, std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
    if (!resp.has_value()) {
      if (resp.error().code == ErrorCode::kCancelled) {
        co_return std::unexpected(OAuthCancelled(server));
      }
      break;
    }
    if (IsDiscoveryMiss(resp->status)) continue;
    if (resp->status < 200 || resp->status >= 300) break;
    auto applied =
        self->ApplyProtectedResourceMetadata(resp->body, auth_server_url);
    if (!applied.has_value()) {
      co_return std::unexpected(std::move(applied.error()));
    }
    break;
  }
  if (auth_server_url.empty()) co_return server_parsed->origin;
  co_return std::move(auth_server_url);
}

pike::Task<McpResult<void>> McpOAuthSession::EnsureDiscovered(
    pike::WeakHandle<McpOAuthSession> owner, std::string server,
    std::string resource_metadata_url) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));

  const bool has_static_endpoints =
      !self->config_.authorization_endpoint.empty() &&
      !self->config_.token_endpoint.empty();
  if (has_static_endpoints && !self->client_id_.empty()) {
    co_return McpResult<void>{};
  }
  if (self->discovered_ && !self->auth_endpoint_.empty() &&
      !self->token_endpoint_.empty() &&
      (resource_metadata_url.empty() ||
       resource_metadata_url == self->last_resource_metadata_url_)) {
    co_return McpResult<void>{};
  }

  // Step 1: Protected Resource Metadata (RFC 9728).
  auto auth_server =
      co_await DiscoverAuthServerUrl(owner, server, resource_metadata_url);
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (!auth_server.has_value()) {
    co_return std::unexpected(std::move(auth_server.error()));
  }

  const auto as_parsed = ParseSimpleHttpUrl(*auth_server);
  if (!as_parsed.has_value()) {
    co_return std::unexpected(self->MakeErr(
        McpErrorKind::kProtocolError,
        "invalid OAuth authorization server URL: " + *auth_server));
  }

  // Step 2: Authorization Server Metadata (RFC 8414 + OIDC fallback).
  const std::string as_path = PathSuffix(as_parsed->path);
  std::vector<std::string> as_urls{
      as_parsed->origin + "/.well-known/oauth-authorization-server" + as_path,
      as_parsed->origin + "/.well-known/openid-configuration" + as_path,
  };
  if (!as_path.empty()) {
    as_urls.push_back(as_parsed->origin + as_path +
                      "/.well-known/openid-configuration");
  }

  for (const std::string& url : as_urls) {
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
    auto resp =
        co_await pike::AwaitAsyncOp<Result<FormResponse>>([self, url](auto cb) {
          return self->StartGetJson(url, std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
    if (!resp.has_value()) {
      if (resp.error().code == ErrorCode::kCancelled) {
        co_return std::unexpected(OAuthCancelled(server));
      }
      co_return std::unexpected(self->MapTokenError(resp.error()));
    }
    if (IsDiscoveryMiss(resp->status)) continue;
    if (resp->status < 200 || resp->status >= 300) {
      McpProtocolError err = self->MakeErr(
          McpErrorKind::kHttpError,
          "HTTP " + std::to_string(resp->status) +
              " loading OAuth authorization server metadata from " + url);
      err.http_status = resp->status;
      co_return std::unexpected(std::move(err));
    }
    co_return self->ApplyAuthorizationServerMetadata(
        resp->body, *auth_server, std::move(resource_metadata_url));
  }

  if (!self->auth_endpoint_.empty() && !self->token_endpoint_.empty()) {
    co_return McpResult<void>{};
  }
  co_return std::unexpected(self->MakeErr(
      McpErrorKind::kProtocolError,
      "failed to discover OAuth authorization server metadata for " +
          self->server_url_));
}

pike::Task<McpResult<void>> McpOAuthSession::EnsureRegisteredClient(
    pike::WeakHandle<McpOAuthSession> owner, std::string server,
    std::string redirect_uri, std::string requested_scope) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (!self->client_id_.empty()) co_return McpResult<void>{};
  if (self->registration_endpoint_.empty()) {
    co_return std::unexpected(self->MakeErr(
        McpErrorKind::kProtocolError,
        "OAuth server does not advertise a registration_endpoint and no "
        "client_id is configured"));
  }

  pike::json::Writer w;
  w.BeginObject();
  w.Field("client_name", "pike");
  w.BeginArray("redirect_uris");
  w.Elem(redirect_uri);
  w.EndArray();
  w.BeginArray("grant_types");
  w.Elem("authorization_code");
  w.Elem("refresh_token");
  w.EndArray();
  w.BeginArray("response_types");
  w.Elem("code");
  w.EndArray();
  w.Field("token_endpoint_auth_method", "none");
  w.Field("application_type", "native");
  if (!requested_scope.empty()) w.Field("scope", requested_scope);
  w.EndObject();

  auto resp = co_await pike::AwaitAsyncOp<Result<FormResponse>>(
      [self, url = self->registration_endpoint_,
       body = w.Finish()](auto cb) mutable {
        return self->StartPostJson(std::move(url), std::move(body),
                                   std::move(cb));
      });
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (!resp.has_value()) {
    co_return std::unexpected(self->MapTokenError(resp.error()));
  }
  if (resp->status < 200 || resp->status >= 300) {
    McpProtocolError err = self->MakeErr(
        McpErrorKind::kHttpError,
        "OAuth dynamic client registration failed with HTTP " +
            std::to_string(resp->status) +
            (resp->body.empty() ? "" : ": " + resp->body.substr(0, 256)));
    err.http_status = resp->status;
    co_return std::unexpected(std::move(err));
  }
  auto doc = pike::json::ParseDoc(resp->body);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    co_return std::unexpected(self->MakeErr(
        McpErrorKind::kProtocolError,
        "OAuth dynamic client registration returned a non-JSON body"));
  }
  const auto cid = doc->Root().GetString("client_id");
  if (!cid.has_value() || cid->empty()) {
    co_return std::unexpected(self->MakeErr(
        McpErrorKind::kProtocolError,
        "OAuth dynamic client registration response is missing \"client_id\""));
  }
  self->client_id_.assign(*cid);
  if (const auto csec = doc->Root().GetString("client_secret");
      csec.has_value() && !csec->empty()) {
    self->client_secret_.assign(*csec);
  }
  self->registered_redirect_uri_ = redirect_uri;

  // Persist registered client metadata alongside any stored credential so
  // subsequent logins and refreshes reuse the issued client_id/client_secret.
  McpOAuthCredential record = self->credential_.value_or(
      McpOAuthCredential{.server_url = self->server_url_});
  record.client_id = self->client_id_;
  record.client_secret = self->client_secret_;
  record.authorization_endpoint = self->auth_endpoint_;
  record.token_endpoint = self->token_endpoint_;
  record.registration_endpoint = self->registration_endpoint_;
  record.resource = self->discovered_resource_;
  record.redirect_uri = self->registered_redirect_uri_;
  if (const Status saved = self->PersistCurrentRecord(record);
      !saved.has_value()) {
    co_return std::unexpected(self->MakeErr(
        McpErrorKind::kProtocolError,
        "cannot persist registered OAuth client: " + saved.error().message));
  }
  self->credential_ = std::move(record);
  co_return McpResult<void>{};
}

pike::Task<Result<McpOAuthSession::FormResponse>>
McpOAuthSession::PostTokenWithSecretFallback(
    pike::WeakHandle<McpOAuthSession> owner, std::string base_form) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) {
    co_return Fail(ErrorCode::kCancelled, "Operation aborted");
  }
  const bool prefer_basic_only =
      !self->client_secret_.empty() && !self->token_auth_methods_.empty() &&
      std::ranges::find(self->token_auth_methods_, "client_secret_basic") !=
          self->token_auth_methods_.end() &&
      std::ranges::find(self->token_auth_methods_, "client_secret_post") ==
          self->token_auth_methods_.end();
  if (prefer_basic_only) {
    const std::string basic =
        BuildBasicAuthHeader(self->client_id_, self->client_secret_);
    co_return co_await pike::AwaitAsyncOp<Result<FormResponse>>(
        [self, body = std::move(base_form), basic](auto cb) mutable {
          return self->StartPostForm(std::move(body), std::move(basic),
                                     std::move(cb));
        });
  }
  std::string post_form = base_form;
  AppendParam(post_form, "client_id", self->client_id_);
  if (!self->client_secret_.empty()) {
    AppendParam(post_form, "client_secret", self->client_secret_);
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
      !self->client_secret_.empty()) {
    const std::string basic =
        BuildBasicAuthHeader(self->client_id_, self->client_secret_);
    resp = co_await pike::AwaitAsyncOp<Result<FormResponse>>(
        [self, body = std::move(base_form), basic](auto cb) mutable {
          return self->StartPostForm(std::move(body), std::move(basic),
                                     std::move(cb));
        });
  }
  co_return resp;
}

Result<McpOAuthCredential> McpOAuthSession::ParseTokenResponse(
    const FormResponse& resp, std::string prev_refresh,
    std::string fallback_scope) const {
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
      .scope = (scope.has_value() && !scope->empty())
                   ? std::string{*scope}
                   : std::move(fallback_scope),
      .client_id = client_id_,
      .client_secret =
          config_.client_id.empty() ? client_secret_ : std::string{},
      .authorization_endpoint = auth_endpoint_,
      .token_endpoint = token_endpoint_,
      .registration_endpoint = registration_endpoint_,
      .resource = discovered_resource_,
      .redirect_uri = registered_redirect_uri_,
      .expires_at_unix_ms = (expires_in.has_value() && *expires_in > 0)
                                ? (NowUnixMillis() + *expires_in * 1000)
                                : 0,
  };
}

McpResult<void> McpOAuthSession::FinishTokenExchange(
    Result<FormResponse> resp, std::string prev_refresh,
    std::string fallback_scope, std::string_view auth_fail_prefix,
    bool mark_authorized) {
  if (!resp.has_value()) return std::unexpected(MapTokenError(resp.error()));
  auto parsed = ParseTokenResponse(*resp, std::move(prev_refresh),
                                   std::move(fallback_scope));
  if (!parsed.has_value()) {
    const pike::Error& err = parsed.error();
    // If a dynamically registered client was rejected, clear it so a fresh
    // registration can run on the next login.
    if (config_.client_id.empty() &&
        (err.message.find("'invalid_client'") != std::string::npos ||
         err.message.find("'unauthorized_client'") != std::string::npos)) {
      client_id_.clear();
      client_secret_.clear();
      registered_redirect_uri_.clear();
    }
    if (err.code == ErrorCode::kAuthError ||
        err.code == ErrorCode::kUpstreamBadRequest) {
      return std::unexpected(
          AuthRequired(std::string{auth_fail_prefix} + err.message,
                       static_cast<long>(err.sys_or_http_code)));
    }
    return std::unexpected(MapTokenError(err));
  }
  if (mark_authorized) authorized_once_ = true;
  if (const Status saved = PersistCurrentRecord(*parsed); !saved.has_value()) {
    return std::unexpected(
        MakeErr(McpErrorKind::kProtocolError,
                "cannot persist MCP credentials: " + saved.error().message));
  }
  credential_ = std::move(*parsed);
  return {};
}

pike::Task<McpResult<void>> McpOAuthSession::RunRefresh(
    pike::WeakHandle<McpOAuthSession> owner, std::string server,
    std::string resource_metadata_url) {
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
  if (self->token_endpoint_.empty()) {
    auto disc = co_await EnsureDiscovered(owner, server,
                                          std::move(resource_metadata_url));
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
    if (!disc.has_value()) co_return std::unexpected(std::move(disc.error()));
  }
  if (const Status v = self->ValidateEndpoints(false); !v.has_value()) {
    co_return std::unexpected(
        self->MakeErr(McpErrorKind::kProtocolError, v.error().message));
  }
  const std::string prev_refresh = self->credential_->refresh_token;
  const std::string prev_scope = self->credential_->scope;
  const std::string resource = self->EffectiveResource();
  std::string form;
  AppendParam(form, "grant_type", "refresh_token", '\0');
  AppendParam(form, "refresh_token", prev_refresh);
  if (!resource.empty()) AppendParam(form, "resource", resource);

  auto resp = co_await PostTokenWithSecretFallback(owner, std::move(form));
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  co_return self->FinishTokenExchange(
      std::move(resp), prev_refresh, prev_scope,
      "automatic MCP token refresh failed: ", false);
}

pike::Task<McpResult<void>> McpOAuthSession::RunAuthorizeInteractive(
    pike::WeakHandle<McpOAuthSession> owner, std::string server,
    McpOAuthChallenge challenge, bool is_step_up) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));

  auto disc =
      co_await EnsureDiscovered(owner, server, challenge.resource_metadata_url);
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (!disc.has_value()) co_return std::unexpected(std::move(disc.error()));

  const std::string requested_scope =
      self->ResolveEffectiveScope(is_step_up, challenge.scope);
  const AuthorizationPresenter presenter = self->presenter_;
  const RedirectUrlProvider redirect_provider = self->redirect_url_provider_;
  if (!presenter && !redirect_provider) {
    if (is_step_up && !requested_scope.empty()) {
      co_return std::unexpected(
          self->AuthRequired("MCP server requires additional OAuth scope '" +
                                 requested_scope + "' (insufficient_scope)",
                             403));
    }
    co_return std::unexpected(
        self->AuthRequired("MCP server requires OAuth sign-in", 401));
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

  // Run RFC 7591 Dynamic Client Registration when client_id is omitted.
  auto reg = co_await EnsureRegisteredClient(owner, server, redirect_uri,
                                             requested_scope);
  self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
  if (!reg.has_value()) co_return std::unexpected(std::move(reg.error()));

  if (const Status v = self->ValidateEndpoints(true); !v.has_value()) {
    co_return std::unexpected(
        self->MakeErr(McpErrorKind::kProtocolError, v.error().message));
  }

  const std::string resource = self->EffectiveResource();
  if (presenter) {
    std::string auth_url = self->auth_endpoint_;
    AppendParam(auth_url, "response_type", "code",
                auth_url.find('?') == std::string::npos ? '?' : '&');
    AppendParam(auth_url, "client_id", self->client_id_);
    AppendParam(auth_url, "redirect_uri", redirect_uri);
    AppendParam(auth_url, "code_challenge",
                Base64UrlEncode(pike::Sha256Digest(verifier)));
    AppendParam(auth_url, "code_challenge_method", "S256");
    AppendParam(auth_url, "state", state_token);
    if (!requested_scope.empty()) {
      AppendParam(auth_url, "scope", requested_scope);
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
  co_return self->FinishTokenExchange(std::move(resp), {}, requested_scope,
                                      "MCP OAuth authorization failed: ", true);
}

pike::Task<McpResult<void>> McpOAuthSession::RunRecoverFromChallenge(
    pike::WeakHandle<McpOAuthSession> owner, std::string server,
    long http_status, McpOAuthChallenge challenge) {
  McpOAuthSession* self = owner.Get();
  if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));

  const bool is_step_up =
      http_status == 403 && challenge.is_bearer_or_dpop &&
      pike::EqualsIgnoreCaseAscii(challenge.error, "insufficient_scope");
  const bool interactive = static_cast<bool>(self->presenter_) ||
                           static_cast<bool>(self->redirect_url_provider_);

  if (is_step_up) {
    if (!interactive) {
      if (self->auth_endpoint_.empty()) {
        auto disc = co_await EnsureDiscovered(owner, server,
                                              challenge.resource_metadata_url);
        if (!disc.has_value() &&
            disc.error().kind == McpErrorKind::kCancelled) {
          co_return std::unexpected(std::move(disc.error()));
        }
        self = owner.Get();
        if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
      }
      const std::string target_scope =
          self->ResolveEffectiveScope(true, challenge.scope);
      if (self->credential_.has_value()) {
        self->credential_->access_token.clear();
      }
      std::string msg = target_scope.empty()
                            ? "MCP server requires additional OAuth scope "
                              "(insufficient_scope)"
                            : ("MCP server requires additional OAuth scope '" +
                               target_scope + "' (insufficient_scope)");
      co_return std::unexpected(self->AuthRequired(std::move(msg), 403));
    }
    co_return co_await RunAuthorizeInteractive(owner, server,
                                               std::move(challenge), true);
  }

  // HTTP 401: try refresh first if a refresh token is stored.
  if (self->credential_.has_value() &&
      !self->credential_->refresh_token.empty()) {
    auto refreshed =
        co_await RunRefresh(owner, server, challenge.resource_metadata_url);
    if (refreshed.has_value()) co_return McpResult<void>{};
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
    if (refreshed.error().kind != McpErrorKind::kAuthRequired || !interactive) {
      co_return std::unexpected(std::move(refreshed.error()));
    }
  }

  if (!interactive) {
    if (self->auth_endpoint_.empty()) {
      auto disc = co_await EnsureDiscovered(owner, server,
                                            challenge.resource_metadata_url);
      if (!disc.has_value() && disc.error().kind == McpErrorKind::kCancelled) {
        co_return std::unexpected(std::move(disc.error()));
      }
      self = owner.Get();
      if (self == nullptr) co_return std::unexpected(OAuthCancelled(server));
    }
    co_return std::unexpected(
        self->AuthRequired("MCP server requires OAuth sign-in", 401));
  }

  if (self->authorized_once_) {
    co_return std::unexpected(self->AuthRequired(
        "stored MCP credentials were rejected and no refresh token is "
        "available",
        401));
  }
  co_return co_await RunAuthorizeInteractive(owner, server,
                                             std::move(challenge), false);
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
      session->SeedFromCredential(e);
      session->credential_ = std::move(e);
      break;
    }
  }
  if (const auto& cred = session->credential_;
      cred.has_value() && !cred->access_token.empty() &&
      IsCredentialExpired(*cred, NowUnixMillis())) {
    if (cred->refresh_token.empty()) {
      session->credential_->access_token.clear();
    } else {
      const std::string server = session->server_name_;
      auto run = [](pike::EventLoop& lp, std::unique_ptr<McpOAuthSession> sess,
                    std::string srv)
          -> pike::Task<McpResult<std::unique_ptr<McpOAuthSession>>> {
        auto refreshed = co_await RunRefresh(sess->lifetime_.Weak(), srv);
        (void)co_await pike::Sleep(lp, pike::EventLoop::Milliseconds{0});
        if (!refreshed.has_value()) {
          if (refreshed.error().kind == McpErrorKind::kAuthRequired &&
              (sess->presenter_ || sess->redirect_url_provider_)) {
            if (sess->credential_.has_value()) {
              sess->credential_->access_token.clear();
              sess->credential_->refresh_token.clear();
            }
            co_return std::move(sess);
          }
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

pike::AsyncOp McpOAuthSession::StartOpenIfStored(
    pike::EventLoop& loop, std::string server_name, std::string server_url,
    OpenCallback on_complete, std::string credential_store_path,
    AuthorizationPresenter presenter,
    RedirectUrlProvider redirect_url_provider) {
  auto path = ResolveCredentialStorePath(std::move(credential_store_path));
  if (!path.has_value()) {
    return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
        loop, on_complete, std::unique_ptr<McpOAuthSession>{});
  }
  auto stored = ReadCredentialStore(*path);
  if (!stored.has_value()) {
    return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
        loop, on_complete, std::unique_ptr<McpOAuthSession>{});
  }
  const auto it =
      std::ranges::find_if(*stored, [&](const McpOAuthCredential& e) {
        return e.server_url == server_url &&
               (!e.access_token.empty() || !e.refresh_token.empty());
      });
  if (it == stored->end()) {
    return detail::CompleteNow<McpResult<std::unique_ptr<McpOAuthSession>>>(
        loop, on_complete, std::unique_ptr<McpOAuthSession>{});
  }
  return StartOpen(loop, std::move(server_name), std::move(server_url),
                   McpOAuthConfig{}, std::move(on_complete), std::move(*path),
                   std::move(presenter), std::move(redirect_url_provider));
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

pike::AsyncOp McpOAuthSession::StartRecoverFromChallenge(
    long http_status, McpOAuthChallenge challenge,
    RecoverCallback on_complete) {
  const std::string server = server_name_;
  return detail::LaunchCancelableTask<McpResult<void>>(
      loop_,
      RunRecoverFromChallenge(lifetime_.Weak(), server, http_status,
                              std::move(challenge)),
      std::move(on_complete), [server]() -> McpResult<void> {
        return std::unexpected(OAuthCancelled(server));
      });
}

McpProtocolError McpOAuthSession::AuthRequiredError(std::string message,
                                                    long status) const {
  return AuthRequired(std::move(message), status);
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
