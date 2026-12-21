#pragma once

#include "pike/support/Result.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike {

// RFC 3986 percent-encoding (leaves A-Z, a-z, 0-9, '-', '_', '.', '~' intact;
// emits uppercase %XX for everything else).
[[nodiscard]] std::string UrlEncode(std::string_view text);

// Appends an encoded `key=val` pair to `dst`, preceded by `sep` when non-zero.
void AppendQueryParam(std::string& dst, std::string_view key,
                      std::string_view val, char sep = '&');

// Lenient form/query decoding: '+' becomes ' '; malformed '%' escapes stay
// verbatim.
[[nodiscard]] std::string UrlDecodeLenient(std::string_view text);

// Strict form/query decoding: '+' becomes ' '; truncated or invalid '%'
// escapes return kParseError.
[[nodiscard]] Result<std::string> PercentDecode(std::string_view text);

// Encodes non-empty (key, value) pairs joined by '&'.
[[nodiscard]] std::string BuildQueryString(
    std::span<const std::pair<std::string_view, std::string_view>> params);

// Parses an application/x-www-form-urlencoded query string leniently.
[[nodiscard]] std::map<std::string, std::string> ParseQueryParams(
    std::string_view query);

// Parses an application/x-www-form-urlencoded query string strictly,
// preserving pair order.
[[nodiscard]] Result<std::vector<std::pair<std::string, std::string>>>
ParseQueryPairs(std::string_view query);

// Returns the first value matching `key`, or empty if absent.
[[nodiscard]] std::string_view QueryParamValue(
    std::span<const std::pair<std::string, std::string>> pairs,
    std::string_view key) noexcept;

// Unpadded RFC 4648 base64url encoding / decoding.
[[nodiscard]] std::string Base64UrlEncode(std::span<const std::uint8_t> bytes);
[[nodiscard]] Result<std::string> Base64UrlDecode(std::string_view encoded);

// Cryptographically strong random bytes via getrandom(2) with /dev/urandom
// fallback.
[[nodiscard]] Result<void> FillRandomBytes(std::span<std::uint8_t> out);
[[nodiscard]] Result<std::string> GenerateRandomBase64Url(
    std::size_t num_bytes);

struct PkcePair {
  std::string verifier{};
  std::string challenge{};
};

// Generates an RFC 7636 S256 PKCE verifier/challenge pair (32 random bytes).
[[nodiscard]] Result<PkcePair> GeneratePkcePair();

struct LoopbackBindOptions {
  bool bind_ipv6{false};
  std::string_view host{};
  std::uint16_t preferred_port{0};
  bool fallback_ephemeral_port{false};
  int backlog{8};
};

struct LoopbackBindResult {
  UniqueFd fd{};
  std::uint16_t port{0};
};

// Binds a non-blocking, close-on-exec TCP loopback listener socket.
[[nodiscard]] Result<LoopbackBindResult> BindLoopbackListener(
    const LoopbackBindOptions& options);

// Formats a minimal HTTP/1.1 HTML response with Cache-Control: no-store and
// Connection: close.
[[nodiscard]] std::string FormatLoopbackHtmlResponse(
    int status, std::string_view status_text, std::string_view html_body);

}  // namespace pike
