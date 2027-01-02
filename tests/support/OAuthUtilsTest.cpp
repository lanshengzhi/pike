#include "pike/support/OAuthUtils.hpp"
#include "pike/support/Random.hpp"
#include "pike/support/Sha256.hpp"

#include <doctest/doctest.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::AppendQueryParam;
using pike::Base64UrlDecode;
using pike::Base64UrlEncode;
using pike::BindLoopbackListener;
using pike::BuildQueryString;
using pike::ErrorCode;
using pike::FillRandomBytes;
using pike::FormatLoopbackHtmlResponse;
using pike::GeneratePkcePair;
using pike::GenerateRandomBase64Url;
using pike::ParseQueryPairs;
using pike::ParseQueryParams;
using pike::PercentDecode;
using pike::QueryParamValue;
using pike::UrlDecodeLenient;
using pike::UrlEncode;

bool CanBindIpv6Loopback() {
  pike::UniqueFd fd{::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  if (!fd.Valid()) return false;
  sockaddr_in6 addr{};
  addr.sin6_family = AF_INET6;
  addr.sin6_addr = in6addr_loopback;
  addr.sin6_port = 0;
  return ::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                sizeof(addr)) == 0;
}

}  // namespace

TEST_CASE("OAuthUtils: URL encoding, decoding, and query helpers") {
  CHECK(UrlEncode("AZaz09-_.~") == "AZaz09-_.~");
  CHECK(UrlEncode("hello world/+?&=:") == "hello%20world%2F%2B%3F%26%3D%3A");

  std::string dst;
  AppendQueryParam(dst, "a b", "1/2", '\0');
  AppendQueryParam(dst, "empty", "");
  CHECK(dst == "a%20b=1%2F2&empty=");

  // Aliasing `val` inside `dst` must remain valid even if `dst` reallocates.
  std::string alias = "hello/world";
  alias.reserve(alias.size());
  const std::string_view alias_val{alias};
  AppendQueryParam(alias, "longer_key_forcing_growth", alias_val);
  CHECK(alias == "hello/world&longer_key_forcing_growth=hello%2Fworld");

  CHECK(UrlDecodeLenient("a+b%20c%2Fd") == "a b c/d");
  CHECK(UrlDecodeLenient("bad%ZZ%2") == "bad%ZZ%2");

  const auto ok = PercentDecode("a+b%20c%2Fd");
  REQUIRE(ok.has_value());
  CHECK(*ok == "a b c/d");

  for (std::string_view bad : {"abc%", "abc%2", "abc%ZZ", "abc%2G"}) {
    CAPTURE(bad);
    const auto err = PercentDecode(bad);
    REQUIRE(!err.has_value());
    CHECK(err.error().code == ErrorCode::kParseError);
  }

  const std::array<std::pair<std::string_view, std::string_view>, 3> params{{
      {"code", "ab+cd"},
      {"empty", ""},
      {"state", "x y"},
  }};
  CHECK(BuildQueryString(params) == "code=ab%2Bcd&state=x%20y");

  const auto map_params =
      ParseQueryParams("flag&a=1&b=hello+world&a=2&bad=%ZZ&empty=");
  CHECK(map_params.at("flag").empty());
  CHECK(map_params.at("empty").empty());
  CHECK(map_params.at("a") == "2");
  CHECK(map_params.at("b") == "hello world");
  CHECK(map_params.at("bad") == "%ZZ");

  const auto pairs = ParseQueryPairs("a=first&flag&b=two%20words&a=second&");
  REQUIRE(pairs.has_value());
  REQUIRE(pairs->size() == 4U);
  CHECK((*pairs)[0] == std::pair<std::string, std::string>{"a", "first"});
  CHECK((*pairs)[1] == std::pair<std::string, std::string>{"flag", ""});
  CHECK((*pairs)[2] == std::pair<std::string, std::string>{"b", "two words"});
  CHECK((*pairs)[3] == std::pair<std::string, std::string>{"a", "second"});
  CHECK(QueryParamValue(*pairs, "a") == "first");
  CHECK(QueryParamValue(*pairs, "missing").empty());

  const auto bad_pairs = ParseQueryPairs("ok=1&bad=%2");
  REQUIRE(!bad_pairs.has_value());
  CHECK(bad_pairs.error().code == ErrorCode::kParseError);
}

TEST_CASE("OAuthUtils: base64url, randomness, and PKCE") {
  const std::array<std::uint8_t, 3> bytes{0xFBU, 0xEFU, 0xFFU};
  CHECK(Base64UrlEncode(bytes) == "--__");
  const std::array<std::uint8_t, 1> single{0x61U};
  CHECK(Base64UrlEncode(single) == "YQ");

  const auto decoded = Base64UrlDecode("--__");
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->size() == 3U);
  CHECK(static_cast<std::uint8_t>((*decoded)[0]) == 0xFBU);
  CHECK(static_cast<std::uint8_t>((*decoded)[1]) == 0xEFU);
  CHECK(static_cast<std::uint8_t>((*decoded)[2]) == 0xFFU);

  const auto decoded_single = Base64UrlDecode("YQ");
  REQUIRE(decoded_single.has_value());
  CHECK(*decoded_single == "a");

  for (std::string_view bad : {"a", "ab=", "YQ=="}) {
    CAPTURE(bad);
    CHECK(!Base64UrlDecode(bad).has_value());
  }

  std::array<std::uint8_t, 32> r1{};
  REQUIRE(FillRandomBytes(r1).has_value());

  const auto tok = GenerateRandomBase64Url(32U);
  REQUIRE(tok.has_value());
  CHECK(tok->size() == 43U);
  for (const char ch : *tok) {
    const bool valid = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                       (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
    CHECK(valid);
  }

  const auto pkce = GeneratePkcePair();
  REQUIRE(pkce.has_value());
  CHECK(pkce->verifier.size() == 43U);
  CHECK(pkce->challenge == Base64UrlEncode(pike::Sha256Digest(pkce->verifier)));
}

TEST_CASE("OAuthUtils: loopback listener binding and HTML response") {
  for (std::string_view bad_host : {"0.0.0.0", "192.0.2.1", "example.com"}) {
    CAPTURE(bad_host);
    const auto rejected = BindLoopbackListener({.host = bad_host});
    REQUIRE(!rejected.has_value());
    CHECK(rejected.error().code == ErrorCode::kInvalidArgument);
  }

  const auto first = BindLoopbackListener({.host = "localhost"});
  REQUIRE(first.has_value());
  REQUIRE(first->fd.Valid());
  CHECK(first->port > 0U);

  const auto occupied = BindLoopbackListener({
      .host = "127.0.0.1",
      .preferred_port = first->port,
      .fallback_ephemeral_port = false,
  });
  REQUIRE(!occupied.has_value());
  CHECK(occupied.error().code == ErrorCode::kIoError);

  const auto fallback = BindLoopbackListener({
      .host = "127.0.0.1",
      .preferred_port = first->port,
      .fallback_ephemeral_port = true,
  });
  REQUIRE(fallback.has_value());
  REQUIRE(fallback->fd.Valid());
  CHECK(fallback->port > 0U);
  CHECK(fallback->port != first->port);

  if (CanBindIpv6Loopback()) {
    const auto v6 = BindLoopbackListener({.bind_ipv6 = true});
    REQUIRE(v6.has_value());
    REQUIRE(v6->fd.Valid());
    CHECK(v6->port > 0U);
  }

  const std::string body = "<h1>ok</h1>";
  const std::string resp = FormatLoopbackHtmlResponse(200, "OK", body);
  CHECK(resp ==
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: 11\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n"
        "<h1>ok</h1>");
}
