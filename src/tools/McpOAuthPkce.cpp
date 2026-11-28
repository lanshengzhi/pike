#include "McpOAuthPkce.hpp"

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
#include <vector>

namespace pike::tools::detail {
namespace {

constexpr std::string_view kBase64UrlAlphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::string_view kHexDigits = "0123456789abcdef";

// FIPS 180-4 SHA-256 round constants.
constexpr std::array<std::uint32_t, 64> kSha256K{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
    0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
    0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
    0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
    0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
    0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
    0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
    0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
    0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

constexpr std::uint32_t RotateRight(std::uint32_t value,
                                    std::uint32_t bits) noexcept {
  return (value >> bits) | (value << (32U - bits));
}

std::array<std::uint8_t, 32> Sha256(std::span<const std::uint8_t> data) {
  std::array<std::uint32_t, 8> state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U,
                                     0xa54ff53aU, 0x510e527fU, 0x9b05688cU,
                                     0x1f83d9abU, 0x5be0cd19U};

  std::vector<std::uint8_t> message(data.begin(), data.end());
  const std::uint64_t bit_length =
      static_cast<std::uint64_t>(message.size()) * 8U;
  message.push_back(0x80U);
  while ((message.size() % 64U) != 56U) {
    message.push_back(0U);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<std::uint8_t>((bit_length >> shift) & 0xffU));
  }

  for (std::size_t offset = 0; offset < message.size(); offset += 64U) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t i = 0; i < 16U; ++i) {
      const std::size_t base = offset + i * 4U;
      words[i] = (static_cast<std::uint32_t>(message[base]) << 24U) |
                 (static_cast<std::uint32_t>(message[base + 1]) << 16U) |
                 (static_cast<std::uint32_t>(message[base + 2]) << 8U) |
                 static_cast<std::uint32_t>(message[base + 3]);
    }
    for (std::size_t i = 16U; i < 64U; ++i) {
      const std::uint32_t s0 = RotateRight(words[i - 15U], 7U) ^
                               RotateRight(words[i - 15U], 18U) ^
                               (words[i - 15U] >> 3U);
      const std::uint32_t s1 = RotateRight(words[i - 2U], 17U) ^
                               RotateRight(words[i - 2U], 19U) ^
                               (words[i - 2U] >> 10U);
      words[i] = words[i - 16U] + s0 + words[i - 7U] + s1;
    }

    std::uint32_t a = state[0];
    std::uint32_t b = state[1];
    std::uint32_t c = state[2];
    std::uint32_t d = state[3];
    std::uint32_t e = state[4];
    std::uint32_t f = state[5];
    std::uint32_t g = state[6];
    std::uint32_t h = state[7];

    for (std::size_t i = 0; i < 64U; ++i) {
      const std::uint32_t s1 =
          RotateRight(e, 6U) ^ RotateRight(e, 11U) ^ RotateRight(e, 25U);
      const std::uint32_t choice = (e & f) ^ (~e & g);
      const std::uint32_t temp1 = h + s1 + choice + kSha256K[i] + words[i];
      const std::uint32_t s0 =
          RotateRight(a, 2U) ^ RotateRight(a, 13U) ^ RotateRight(a, 22U);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  std::array<std::uint8_t, 32> digest{};
  for (std::size_t i = 0; i < state.size(); ++i) {
    digest[i * 4U] = static_cast<std::uint8_t>((state[i] >> 24U) & 0xffU);
    digest[i * 4U + 1U] = static_cast<std::uint8_t>((state[i] >> 16U) & 0xffU);
    digest[i * 4U + 2U] = static_cast<std::uint8_t>((state[i] >> 8U) & 0xffU);
    digest[i * 4U + 3U] = static_cast<std::uint8_t>(state[i] & 0xffU);
  }
  return digest;
}

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out;
  out.reserve((bytes.size() * 4U + 2U) / 3U);
  std::size_t i = 0;
  while (i + 3U <= bytes.size()) {
    const std::uint32_t block =
        (static_cast<std::uint32_t>(bytes[i]) << 16U) |
        (static_cast<std::uint32_t>(bytes[i + 1U]) << 8U) |
        static_cast<std::uint32_t>(bytes[i + 2U]);
    out.push_back(kBase64UrlAlphabet[(block >> 18U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 12U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 6U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[block & 0x3fU]);
    i += 3U;
  }
  const std::size_t remaining = bytes.size() - i;
  if (remaining == 1U) {
    const std::uint32_t block = static_cast<std::uint32_t>(bytes[i]) << 16U;
    out.push_back(kBase64UrlAlphabet[(block >> 18U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 12U) & 0x3fU]);
  } else if (remaining == 2U) {
    const std::uint32_t block =
        (static_cast<std::uint32_t>(bytes[i]) << 16U) |
        (static_cast<std::uint32_t>(bytes[i + 1U]) << 8U);
    out.push_back(kBase64UrlAlphabet[(block >> 18U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 12U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 6U) & 0x3fU]);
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
  const auto digest = Sha256(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(code_verifier.data()),
      code_verifier.size()});
  return Base64UrlEncode(digest);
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
