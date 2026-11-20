#include <doctest/doctest.h>

#include <pike/tools/OAuthPkce.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::tools::Base64UrlEncode;
using pike::tools::GenerateCodeVerifier;
using pike::tools::GenerateOAuthState;
using pike::tools::PercentDecode;
using pike::tools::PercentEncode;
using pike::tools::PkceCodeChallenge;

bool IsBase64UrlChar(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_';
}

}  // namespace

TEST_CASE("OAuth PKCE: RFC 7636 Appendix B S256 challenge vector") {
  // The verifier/challenge pair published in RFC 7636 Appendix B is an
  // independent known-good literal: it pins SHA-256 and base64url together.
  const std::string_view verifier =
      "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
  CHECK(PkceCodeChallenge(verifier) ==
        "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
}

TEST_CASE(
    "OAuth PKCE: base64url encoding omits padding and uses the URL alphabet") {
  const std::array<std::uint8_t, 2> bytes{0xfb, 0xff};
  CHECK(Base64UrlEncode(bytes) == "-_8");

  const std::array<std::uint8_t, 3> man{'M', 'a', 'n'};
  CHECK(Base64UrlEncode(man) == "TWFu");

  CHECK(Base64UrlEncode(std::span<const std::uint8_t>{}) == "");
}

TEST_CASE("OAuth PKCE: generated verifiers are unique 43-character base64url") {
  auto first = GenerateCodeVerifier();
  auto second = GenerateCodeVerifier();
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->size() == 43);
  CHECK(second->size() == 43);
  CHECK(*first != *second);
  for (const char c : *first) {
    CHECK(IsBase64UrlChar(c));
  }
  // The challenge is the URL-safe digest, not the verifier itself.
  CHECK(PkceCodeChallenge(*first).size() == 43);
  CHECK(PkceCodeChallenge(*first) != *first);
}

TEST_CASE("OAuth PKCE: generated state is unique 32-character hex") {
  auto first = GenerateOAuthState();
  auto second = GenerateOAuthState();
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->size() == 32);
  CHECK(*first != *second);
  for (const char c : *first) {
    CHECK(((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')));
  }
}

TEST_CASE("OAuth PKCE: percent encoding preserves the unreserved set") {
  CHECK(PercentEncode("AZaz09-._~") == "AZaz09-._~");
  CHECK(PercentEncode("a b/c:d") == "a%20b%2Fc%3Ad");
  CHECK(PercentEncode("http://127.0.0.1:8080/callback") ==
        "http%3A%2F%2F127.0.0.1%3A8080%2Fcallback");
  CHECK(PercentEncode("state=abc&x") == "state%3Dabc%26x");
}

TEST_CASE("OAuth PKCE: percent decoding handles escapes and plus") {
  auto decoded = PercentDecode("a%20b%2Fc%3Ad");
  REQUIRE(decoded.has_value());
  CHECK(*decoded == "a b/c:d");

  auto plus = PercentDecode("access+denied");
  REQUIRE(plus.has_value());
  CHECK(*plus == "access denied");

  const auto round_trip = PercentDecode(PercentEncode("state=abc&x y/z"));
  REQUIRE(round_trip.has_value());
  CHECK(*round_trip == "state=abc&x y/z");
}

TEST_CASE("OAuth PKCE: malformed percent escapes are a parse error") {
  CHECK(!PercentDecode("%").has_value());
  CHECK(!PercentDecode("%2").has_value());
  CHECK(!PercentDecode("%zz").has_value());
  const auto bad = PercentDecode("%zz");
  REQUIRE(!bad.has_value());
  CHECK(bad.error().code == pike::ErrorCode::kParseError);
}
