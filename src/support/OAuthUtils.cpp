#include "pike/support/OAuthUtils.hpp"

#include "pike/support/ImageUtils.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace pike {
namespace {

Result<LoopbackBindResult> BindLoopbackOnce(bool bind_ipv6,
                                            std::string_view host,
                                            std::uint16_t port, int backlog) {
  const int family = bind_ipv6 ? AF_INET6 : AF_INET;
  UniqueFd fd{::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  if (!fd.Valid()) {
    return Fail(ErrorCode::kIoError,
                std::string{"cannot create the OAuth loopback socket: "} +
                    std::strerror(errno));
  }
  int one = 1;
  (void)::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  if (bind_ipv6) {
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_loopback;
    addr.sin6_port = htons(port);
    if (::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
               sizeof(addr)) != 0 ||
        ::listen(fd.Get(), backlog) != 0) {
      return Fail(ErrorCode::kIoError,
                  "cannot bind the OAuth loopback listener to [::1]:" +
                      std::to_string(port) + ": " + std::strerror(errno));
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&addr), &len) !=
        0) {
      return Fail(ErrorCode::kIoError,
                  std::string{"cannot read the OAuth loopback port: "} +
                      std::strerror(errno));
    }
    return LoopbackBindResult{.fd = std::move(fd),
                              .port = ntohs(addr.sin6_port)};
  }

  const bool is_loopback_host =
      host.empty() || host == "localhost" || host == "127.0.0.1";
  if (!is_loopback_host) {
    return Fail(ErrorCode::kInvalidArgument,
                "OAuth loopback host must be 127.0.0.1 or localhost, got '" +
                    std::string{host} + "'");
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
             sizeof(addr)) != 0 ||
      ::listen(fd.Get(), backlog) != 0) {
    return Fail(ErrorCode::kIoError,
                "cannot bind the OAuth loopback listener to 127.0.0.1:" +
                    std::to_string(port) + ": " + std::strerror(errno));
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd.Get(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    return Fail(ErrorCode::kIoError,
                std::string{"cannot read the OAuth loopback port: "} +
                    std::strerror(errno));
  }
  return LoopbackBindResult{.fd = std::move(fd), .port = ntohs(addr.sin_port)};
}

}  // namespace

std::string UrlEncode(std::string_view text) {
  static constexpr std::string_view kHex = "0123456789ABCDEF";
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

void AppendQueryParam(std::string& dst, std::string_view key,
                      std::string_view val, char sep) {
  const std::string encoded_key = UrlEncode(key);
  const std::string encoded_val = UrlEncode(val);
  if (sep != '\0') dst.push_back(sep);
  dst += encoded_key;
  dst.push_back('=');
  dst += encoded_val;
}

std::string UrlDecodeLenient(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '+') {
      out.push_back(' ');
    } else if (text[i] == '%' && i + 2U < text.size()) {
      const int hi = HexDigitValue(text[i + 1U]);
      const int lo = HexDigitValue(text[i + 2U]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2U;
      } else {
        out.push_back(text[i]);
      }
    } else {
      out.push_back(text[i]);
    }
  }
  return out;
}

Result<std::string> PercentDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    if (ch == '+') {
      out.push_back(' ');
    } else if (ch != '%') {
      out.push_back(ch);
    } else if (i + 2U >= text.size()) {
      return Fail(ErrorCode::kParseError,
                  "truncated percent escape in '" + std::string{text} + "'");
    } else {
      const int hi = HexDigitValue(text[i + 1U]);
      const int lo = HexDigitValue(text[i + 2U]);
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

std::string BuildQueryString(
    std::span<const std::pair<std::string_view, std::string_view>> params) {
  std::string out;
  for (const auto& [k, v] : params) {
    if (v.empty()) continue;
    AppendQueryParam(out, k, v, out.empty() ? '\0' : '&');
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
        out.emplace(UrlDecodeLenient(pair), std::string{});
      } else {
        out.insert_or_assign(UrlDecodeLenient(pair.substr(0, eq)),
                             UrlDecodeLenient(pair.substr(eq + 1U)));
      }
    }
    if (amp == std::string_view::npos) break;
    pos = amp + 1U;
  }
  return out;
}

Result<std::vector<std::pair<std::string, std::string>>> ParseQueryPairs(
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
                                                     : entry.substr(eq + 1U)));
      pairs.emplace_back(std::move(key), std::move(val));
    }
    if (amp == std::string_view::npos) break;
    start = amp + 1U;
  }
  return pairs;
}

std::string_view QueryParamValue(
    std::span<const std::pair<std::string, std::string>> pairs,
    std::string_view key) noexcept {
  for (const auto& [k, v] : pairs) {
    if (k == key) return v;
  }
  return {};
}

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out = Base64Encode(bytes);
  for (char& ch : out) {
    if (ch == '+') {
      ch = '-';
    } else if (ch == '/') {
      ch = '_';
    }
  }
  while (!out.empty() && out.back() == '=') out.pop_back();
  return out;
}

Result<std::string> Base64UrlDecode(std::string_view encoded) {
  if (encoded.size() % 4U == 1U) {
    return Fail(ErrorCode::kInvalidArgument, "invalid base64url length");
  }
  std::string padded{encoded};
  for (char& ch : padded) {
    if (ch == '=') {
      return Fail(ErrorCode::kInvalidArgument, "invalid base64url padding");
    }
    if (ch == '-') {
      ch = '+';
    } else if (ch == '_') {
      ch = '/';
    }
  }
  while (padded.size() % 4U != 0U) padded.push_back('=');
  return Base64Decode(padded);
}

Result<void> FillRandomBytes(std::span<std::uint8_t> out) {
  std::size_t filled = 0;
  while (filled < out.size()) {
    const ssize_t n = ::getrandom(out.data() + filled, out.size() - filled, 0U);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
    } else if (n < 0 && errno != EINTR) {
      break;
    }
  }
  if (filled == out.size()) return Ok();
  UniqueFd urand{::open("/dev/urandom", O_RDONLY | O_CLOEXEC)};
  if (!urand.Valid()) {
    return Fail(ErrorCode::kIoError,
                std::string{"cannot read randomness for the OAuth flow: "} +
                    std::strerror(errno));
  }
  while (filled < out.size()) {
    const ssize_t n =
        ::read(urand.Get(), out.data() + filled, out.size() - filled);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
    } else if (!(n < 0 && errno == EINTR)) {
      return Fail(ErrorCode::kIoError,
                  std::string{"cannot read randomness for the OAuth flow: "} +
                      std::strerror(errno));
    }
  }
  return Ok();
}

Result<std::string> GenerateRandomBase64Url(std::size_t num_bytes) {
  std::vector<std::uint8_t> buf(num_bytes);
  if (const Status r = FillRandomBytes(buf); !r.has_value()) {
    return std::unexpected(r.error());
  }
  return Base64UrlEncode(buf);
}

Result<PkcePair> GeneratePkcePair() {
  PIKE_ASSIGN_OR_RETURN(std::string verifier, GenerateRandomBase64Url(32U));
  const auto digest = Sha256Digest(verifier);
  return PkcePair{.verifier = std::move(verifier),
                  .challenge = Base64UrlEncode(digest)};
}

Result<LoopbackBindResult> BindLoopbackListener(
    const LoopbackBindOptions& options) {
  auto bound = BindLoopbackOnce(options.bind_ipv6, options.host,
                                options.preferred_port, options.backlog);
  if (!bound.has_value() && options.fallback_ephemeral_port &&
      options.preferred_port != 0U) {
    bound =
        BindLoopbackOnce(options.bind_ipv6, options.host, 0U, options.backlog);
  }
  return bound;
}

std::string FormatLoopbackHtmlResponse(int status, std::string_view status_text,
                                       std::string_view html_body) {
  return StrCat(
      {"HTTP/1.1 ", std::to_string(status), " ", status_text,
       "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: ",
       std::to_string(html_body.size()),
       "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", html_body});
}

}  // namespace pike
