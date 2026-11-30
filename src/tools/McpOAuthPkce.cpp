#include "McpOAuthPkce.hpp"

#include "pike/support/ImageUtils.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/random.h>
#include <unistd.h>

namespace pike::tools::detail {
namespace {

constexpr std::string_view kHexDigits = "0123456789abcdef";

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out = pike::Base64Encode(bytes);
  while (!out.empty() && out.back() == '=') {
    out.pop_back();
  }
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
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (filled == out.size()) {
    return Ok();
  }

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
    if (n < 0 && errno == EINTR) {
      continue;
    }
    const int saved = errno;
    return Fail(ErrorCode::kIoError,
                "cannot read randomness for the OAuth flow: " +
                    std::string{std::strerror(saved)});
  }
  return Ok();
}

int HexValue(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

}  // namespace

std::string PkceCodeChallenge(std::string_view code_verifier) {
  return Base64UrlEncode(pike::Sha256Digest(code_verifier));
}

Result<std::string> GenerateCodeVerifier() {
  std::array<std::uint8_t, 32> bytes{};
  PIKE_TRY(FillRandom(bytes));
  return Base64UrlEncode(bytes);
}

Result<std::string> GenerateOAuthState() {
  std::array<std::uint8_t, 16> bytes{};
  PIKE_TRY(FillRandom(bytes));
  std::string out;
  out.reserve(bytes.size() * 2U);
  for (const std::uint8_t byte : bytes) {
    out.push_back(kHexDigits[(byte >> 4U) & 0x0fU]);
    out.push_back(kHexDigits[byte & 0x0fU]);
  }
  return out;
}

std::string PercentEncode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                            c == '_' || c == '~';
    if (unreserved) {
      out.push_back(static_cast<char>(c));
      continue;
    }
    static constexpr std::string_view kUpperHex = "0123456789ABCDEF";
    out.push_back('%');
    out.push_back(kUpperHex[(c >> 4U) & 0x0fU]);
    out.push_back(kUpperHex[c & 0x0fU]);
  }
  return out;
}

Result<std::string> PercentDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
      continue;
    }
    if (c != '%') {
      out.push_back(c);
      continue;
    }
    if (i + 2U >= text.size()) {
      return Fail(ErrorCode::kParseError,
                  "truncated percent escape in '" + std::string{text} + "'");
    }
    const int high = HexValue(text[i + 1U]);
    const int low = HexValue(text[i + 2U]);
    if (high < 0 || low < 0) {
      return Fail(ErrorCode::kParseError,
                  "invalid percent escape in '" + std::string{text} + "'");
    }
    out.push_back(static_cast<char>((high << 4) | low));
    i += 2U;
  }
  return out;
}

void AppendQuery(std::string& url, std::string_view key, std::string_view value,
                 bool first) {
  url += first ? '?' : '&';
  url += PercentEncode(key);
  url += '=';
  url += PercentEncode(value);
}

void AppendFormField(std::string& body, std::string_view key,
                     std::string_view value, bool first) {
  if (!first) {
    body += '&';
  }
  body += PercentEncode(key);
  body += '=';
  body += PercentEncode(value);
}

}  // namespace pike::tools::detail
