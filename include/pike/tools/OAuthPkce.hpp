#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools {

// Binary-to-text helpers for the MCP OAuth loopback flow (RFC 8252 +
// RFC 7636). Everything here is pure: no reactor, no global state.
//
// Base64url is RFC 4648 section 5 without padding (the PKCE wire form).
// Percent encoding leaves the RFC 3986 unreserved set (ALPHA / DIGIT /
// "-" / "." / "_" / "~") untouched and encodes every other byte.
[[nodiscard]] std::string Base64UrlEncode(std::span<const std::uint8_t> bytes);

// RFC 7636 S256 code challenge: BASE64URL(SHA256(ASCII(code_verifier))).
[[nodiscard]] std::string PkceCodeChallenge(std::string_view code_verifier);

// A fresh S256 verifier: 32 random bytes from the kernel CSPRNG encoded as
// 43 base64url characters (the RFC 7636 minimum entropy requirement).
[[nodiscard]] Result<std::string> GenerateCodeVerifier();

// A fresh opaque OAuth `state` anti-CSRF token: 16 random bytes as hex.
[[nodiscard]] Result<std::string> GenerateOAuthState();

[[nodiscard]] std::string PercentEncode(std::string_view text);

// Decodes `%HH` escapes and (form-query convention) '+' as a space.
[[nodiscard]] Result<std::string> PercentDecode(std::string_view text);

}  // namespace pike::tools
