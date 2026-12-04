#pragma once

#include "LoopbackHttpServer.hpp"
#include "TestDsl.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::testing {

inline std::string DecodeFormComponent(std::string_view text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '+') {
      out.push_back(' ');
    } else if (text[i] == '%' && i + 2 < text.size()) {
      auto hex = [](char c) -> int {
        return (c >= '0' && c <= '9')   ? (c - '0')
               : (c >= 'a' && c <= 'f') ? (c - 'a' + 10)
               : (c >= 'A' && c <= 'F') ? (c - 'A' + 10)
                                        : 0;
      };
      out.push_back(
          static_cast<char>((hex(text[i + 1]) << 4) | hex(text[i + 2])));
      i += 2;
    } else {
      out.push_back(text[i]);
    }
  }
  return out;
}

inline std::vector<std::pair<std::string, std::string>> ParseFormBody(
    std::string_view body) {
  std::vector<std::pair<std::string, std::string>> fields;
  for (std::size_t start = 0; start <= body.size();) {
    const auto amp = body.find('&', start);
    const auto entry = body.substr(start, amp == std::string_view::npos
                                              ? std::string_view::npos
                                              : amp - start);
    if (!entry.empty()) {
      const auto eq = entry.find('=');
      fields.emplace_back(DecodeFormComponent(entry.substr(0, eq)),
                          eq == std::string_view::npos
                              ? std::string{}
                              : DecodeFormComponent(entry.substr(eq + 1)));
    }
    if (amp == std::string_view::npos) break;
    start = amp + 1;
  }
  return fields;
}

inline std::string FormValue(
    const std::vector<std::pair<std::string, std::string>>& fields,
    std::string_view key) {
  for (const auto& [k, v] : fields) {
    if (k == key) return v;
  }
  return {};
}

inline std::string UrlQueryParam(std::string_view url, std::string_view key) {
  const auto q = url.find('?');
  return q == std::string_view::npos
             ? std::string{}
             : FormValue(ParseFormBody(url.substr(q + 1)), key);
}

inline std::string JsonEscape(std::string_view text) {
  const std::string q = pike::json::QuoteString(text);
  return q.size() >= 2 ? q.substr(1, q.size() - 2) : q;
}

inline std::string ExtractJsonString(std::string_view json,
                                     std::string_view key) {
  const std::string needle = "\"" + std::string{key} + "\":\"";
  const auto pos = json.find(needle);
  if (pos == std::string_view::npos) return {};
  std::string out;
  for (std::size_t i = pos + needle.size(); i < json.size(); ++i) {
    if (json[i] == '"') break;
    if (json[i] == '\\' && i + 1 < json.size()) {
      out.push_back(json[++i]);
    } else {
      out.push_back(json[i]);
    }
  }
  return out;
}

inline std::string ExtractJsonNumber(std::string_view json,
                                     std::string_view key) {
  const std::string needle = "\"" + std::string{key} + "\":";
  const auto pos = json.find(needle);
  if (pos == std::string_view::npos) return {};
  std::size_t i = pos + needle.size();
  while (i < json.size() && json[i] == ' ') ++i;
  const std::size_t start = i;
  while (i < json.size() && json[i] >= '0' && json[i] <= '9') ++i;
  return std::string{json.substr(start, i - start)};
}

class LoopbackBrowser {
 public:
  struct Response {
    bool done{false};
    long status{0};
    std::string body{};
    pike::Error error{};
  };

  explicit LoopbackBrowser(pike::EventLoop& loop)
      : loop_(loop), client_(pike::HttpClient::CreateUntraced(loop)) {}

  void Visit(std::string url) {
    const std::size_t idx = responses_.size();
    responses_.emplace_back();
    pike::HttpRequest req{
        .method = "GET",
        .url = std::move(url),
        .connect_timeout = std::chrono::milliseconds{3000},
        .total_timeout = std::chrono::milliseconds{5000},
    };
    auto started = client_.Start(
        std::move(req),
        {.on_body =
             [this, idx](std::string_view chunk) {
               responses_[idx].body.append(chunk);
             },
         .on_complete =
             [this, idx](pike::OpId, const pike::HttpTransferResult& res) {
               responses_[idx].done = true;
               responses_[idx].status = res.http_status;
               responses_[idx].error = res.error;
             }});
    if (!started.has_value()) {
      responses_[idx].done = true;
      responses_[idx].error = started.error();
    }
  }

  [[nodiscard]] const std::vector<Response>& responses() const {
    return responses_;
  }
  [[nodiscard]] bool WaitAll(std::chrono::milliseconds window) {
    return pike::test::PumpUntil(
        loop_,
        [this] { return std::ranges::all_of(responses_, &Response::done); },
        window);
  }

 private:
  pike::EventLoop& loop_;
  pike::HttpClient client_;
  std::vector<Response> responses_{};
};

// Independent SHA-256 + base64url helper so FakeOAuthTokenServer verifies PKCE
// S256 challenges without reusing production code.
inline std::string FixturePkceS256Challenge(std::string_view verifier) {
  static constexpr std::array<std::uint32_t, 64> kK{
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
  auto rotr = [](std::uint32_t v, std::uint32_t b) {
    return (v >> b) | (v << (32U - b));
  };
  std::array<std::uint32_t, 8> st{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U,
                                  0xa54ff53aU, 0x510e527fU, 0x9b05688cU,
                                  0x1f83d9abU, 0x5be0cd19U};
  std::vector<std::uint8_t> msg(verifier.begin(), verifier.end());
  const std::uint64_t bits = static_cast<std::uint64_t>(msg.size()) * 8U;
  msg.push_back(0x80U);
  while ((msg.size() % 64U) != 56U) msg.push_back(0U);
  for (int sh = 56; sh >= 0; sh -= 8) {
    msg.push_back(static_cast<std::uint8_t>((bits >> sh) & 0xffU));
  }
  for (std::size_t off = 0; off < msg.size(); off += 64U) {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16U; ++i) {
      const std::size_t b = off + i * 4U;
      w[i] = (std::uint32_t{msg[b]} << 24U) |
             (std::uint32_t{msg[b + 1]} << 16U) |
             (std::uint32_t{msg[b + 2]} << 8U) | std::uint32_t{msg[b + 3]};
    }
    for (std::size_t i = 16U; i < 64U; ++i) {
      const auto s0 =
          rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const auto s1 =
          rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = st;
    for (std::size_t i = 0; i < 64U; ++i) {
      const auto t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) +
                      ((e & f) ^ (~e & g)) + kK[i] + w[i];
      const auto t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) +
                      ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    const std::array<std::uint32_t, 8> delta{a, b, c, d, e, f, g, h};
    for (std::size_t i = 0; i < 8U; ++i) st[i] += delta[i];
  }
  std::array<std::uint8_t, 32> digest{};
  for (std::size_t i = 0; i < 8U; ++i) {
    for (std::size_t j = 0; j < 4U; ++j) {
      digest[i * 4U + j] =
          static_cast<std::uint8_t>((st[i] >> (24U - j * 8U)) & 0xffU);
    }
  }
  static constexpr std::string_view kB64 =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(43);
  for (std::size_t i = 0; i < 30U; i += 3U) {
    const std::uint32_t blk = (std::uint32_t{digest[i]} << 16U) |
                              (std::uint32_t{digest[i + 1]} << 8U) |
                              std::uint32_t{digest[i + 2]};
    out.push_back(kB64[(blk >> 18U) & 0x3fU]);
    out.push_back(kB64[(blk >> 12U) & 0x3fU]);
    out.push_back(kB64[(blk >> 6U) & 0x3fU]);
    out.push_back(kB64[blk & 0x3fU]);
  }
  const std::uint32_t tail =
      (std::uint32_t{digest[30]} << 16U) | (std::uint32_t{digest[31]} << 8U);
  out.push_back(kB64[(tail >> 18U) & 0x3fU]);
  out.push_back(kB64[(tail >> 12U) & 0x3fU]);
  out.push_back(kB64[(tail >> 6U) & 0x3fU]);
  return out;
}

inline bool WriteSeededCredentialStore(
    const std::string& path, std::string_view server_url,
    std::string_view access_token, std::string_view refresh_token,
    std::int64_t expires_at_unix_ms,
    std::string_view client_id = "pike-http-test") {
  pike::json::Writer w;
  w.BeginObject();
  w.Key("credentials");
  w.BeginArray();
  w.BeginObject();
  w.Field("server_url", server_url);
  w.Field("access_token", access_token);
  w.Field("refresh_token", refresh_token);
  w.Field("token_type", "Bearer");
  w.Field("scope", "");
  w.Field("expires_at_unix_ms", expires_at_unix_ms);
  w.Field("client_id", client_id);
  w.EndObject();
  w.EndArray();
  w.EndObject();
  return pike::test::TryWriteFile(path, w.Finish());
}

class FakeOAuthTokenServer {
 public:
  struct Config {
    std::string access_token{"fixture-access-token"};
    std::string refresh_token{"fixture-refresh-token"};
    int expires_in_seconds{3600};
    std::string scope{"tools.read"};
  };

  explicit FakeOAuthTokenServer(pike::EventLoop& loop)
      : FakeOAuthTokenServer(loop, Config{}) {}
  FakeOAuthTokenServer(pike::EventLoop& loop, Config config)
      : config_(std::move(config)),
        server_(loop, [this](std::string_view raw) { return Handle(raw); }) {}

  [[nodiscard]] bool ok() const { return server_.ok(); }
  [[nodiscard]] std::string BaseUrl() const { return server_.BaseUrl(); }
  [[nodiscard]] std::string TokenEndpoint() const {
    return server_.BaseUrl() + "/token";
  }
  [[nodiscard]] std::string AuthorizationEndpoint() const {
    return server_.BaseUrl() + "/authorize";
  }
  void SetAuthorizationCode(std::string code) {
    expected_code_ = std::move(code);
  }
  void SetCodeChallenge(std::string ch) { expected_challenge_ = std::move(ch); }
  void SetExpectedRefreshToken(std::string tok) {
    expected_refresh_token_ = std::move(tok);
  }
  void FailWith(int status, std::string error, std::string desc = {}) {
    failure_status_ = status;
    failure_error_ = std::move(error);
    failure_description_ = std::move(desc);
  }
  [[nodiscard]] const std::vector<RecordedHttpRequest>& requests() const {
    return requests_;
  }

 private:
  HttpResponseScript Handle(std::string_view raw) {
    requests_.emplace_back(ParseRecordedRequest(raw));
    const auto fields = ParseFormBody(requests_.back().body);
    const std::string grant = FormValue(fields, "grant_type");
    const bool grant_ok =
        (grant == "authorization_code" &&
         (expected_code_.empty() ||
          FormValue(fields, "code") == expected_code_) &&
         (expected_challenge_.empty() ||
          FixturePkceS256Challenge(FormValue(fields, "code_verifier")) ==
              expected_challenge_)) ||
        (grant == "refresh_token" &&
         (expected_refresh_token_.empty() ||
          FormValue(fields, "refresh_token") == expected_refresh_token_));

    pike::json::Writer w;
    w.BeginObject();
    if (!failure_error_.empty() || !grant_ok) {
      w.Field("error", failure_error_.empty()
                           ? std::string_view{"invalid_grant"}
                           : std::string_view{failure_error_});
      if (!failure_description_.empty()) {
        w.Field("error_description", failure_description_);
      }
      w.EndObject();
      return pike::test::sse::JsonResponse(
          w.Finish(), failure_status_ == 0 ? 400 : failure_status_, {},
          "Bad Request");
    }
    w.Field("access_token", config_.access_token);
    w.Field("token_type", "Bearer");
    if (!config_.refresh_token.empty()) {
      w.Field("refresh_token", config_.refresh_token);
    }
    w.Field("expires_in", config_.expires_in_seconds);
    if (!config_.scope.empty()) w.Field("scope", config_.scope);
    w.EndObject();
    return pike::test::sse::JsonResponse(w.Finish());
  }

  Config config_{};
  LoopbackHttpServer server_;
  std::vector<RecordedHttpRequest> requests_{};
  std::string expected_code_{};
  std::string expected_challenge_{};
  std::string expected_refresh_token_{};
  int failure_status_{0};
  std::string failure_error_{};
  std::string failure_description_{};
};

class FakeMcpHttpServer {
 public:
  enum class Mode { kJson, kSse };

  struct Config {
    Mode mode{Mode::kJson};
    std::string server_name{"fake-http-mcp"};
    std::string server_version{"9.9.9"};
    std::string session_id{"session-1"};
    std::string bearer_token{};
    bool require_bearer{false};
    bool require_protocol_version{true};
    std::size_t sse_chunk_size{0};
    bool paged_tools{false};
  };

  explicit FakeMcpHttpServer(pike::EventLoop& loop)
      : FakeMcpHttpServer(loop, Config{}) {}
  FakeMcpHttpServer(pike::EventLoop& loop, Config config)
      : config_(std::move(config)),
        server_(loop, [this](std::string_view raw) { return Handle(raw); }) {}

  [[nodiscard]] bool ok() const { return server_.ok(); }
  [[nodiscard]] std::string BaseUrl() const { return server_.BaseUrl(); }
  [[nodiscard]] std::string McpUrl() const {
    return server_.BaseUrl() + "/mcp";
  }
  void RequireBearer(std::string token) {
    config_.require_bearer = true;
    config_.bearer_token = std::move(token);
  }
  void ExpireSession() { config_.session_id = "session-2"; }
  [[nodiscard]] const std::vector<RecordedHttpRequest>& requests() const {
    return requests_;
  }
  [[nodiscard]] std::size_t CountRpcMethod(std::string_view method) const {
    return static_cast<std::size_t>(
        std::ranges::count_if(requests_, [&](const RecordedHttpRequest& r) {
          return ExtractJsonString(r.body, "method") == method;
        }));
  }

 private:
  static HttpResponseScript Empty(int status, std::string_view text) {
    return {.status = status, .status_text = std::string{text}};
  }

  HttpResponseScript Handle(std::string_view raw) {
    requests_.emplace_back(ParseRecordedRequest(raw));
    const auto& req = requests_.back();

    if (config_.require_bearer &&
        req.Header("authorization") != "Bearer " + config_.bearer_token) {
      return pike::test::sse::JsonResponse(
          R"({"error":"invalid_token","error_description":"missing or invalid bearer token"})",
          401, {{"WWW-Authenticate", "Bearer"}}, "Unauthorized");
    }
    if (req.method == "DELETE") {
      return (!config_.session_id.empty() &&
              req.Header("mcp-session-id") != config_.session_id)
                 ? Empty(404, "Not Found")
                 : Empty(200, "OK");
    }
    if (req.method != "POST") return Empty(405, "Method Not Allowed");

    const std::string rpc_method = ExtractJsonString(req.body, "method");
    const std::string id = ExtractJsonNumber(req.body, "id");
    const bool is_init = rpc_method == "initialize";
    if (!is_init && !config_.session_id.empty() &&
        req.Header("mcp-session-id") != config_.session_id) {
      return Empty(404, "Not Found");
    }
    if (!is_init && config_.require_protocol_version &&
        req.Header("mcp-protocol-version") != "2025-06-18") {
      return Empty(400, "Bad Request");
    }

    if (is_init) {
      const std::string body =
          R"({"jsonrpc":"2.0","id":)" + id +
          R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":")" +
          JsonEscape(config_.server_name) + R"(","version":")" +
          JsonEscape(config_.server_version) + R"("}}})";
      std::vector<std::pair<std::string, std::string>> hdrs;
      if (!config_.session_id.empty()) {
        hdrs.emplace_back("Mcp-Session-Id", config_.session_id);
      }
      return pike::test::sse::JsonResponse(body, 200, std::move(hdrs));
    }
    if (rpc_method.starts_with("notifications/")) {
      return Empty(202, "Accepted");
    }
    if (rpc_method == "tools/list") {
      const std::string cursor = ExtractJsonString(req.body, "cursor");
      if (config_.paged_tools && cursor.empty()) {
        return pike::test::sse::JsonResponse(
            R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"result":{"tools":[{"name":"echo","description":"Echo the arguments JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}],"nextCursor":"page-2"}})");
      }
      if (config_.paged_tools && cursor != "page-2") {
        return Empty(400, "Bad Request");
      }
      const std::string tools =
          config_.paged_tools
              ? R"([{"name":"echo_page2","description":"Echo from the second page.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}])"
              : R"([{"name":"echo","description":"Echo the arguments JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}},{"name":"fail_tool","description":"Always reports a tool error.","inputSchema":{"type":"object"}}])";
      return pike::test::sse::JsonResponse(R"({"jsonrpc":"2.0","id":)" + id +
                                           R"(,"result":{"tools":)" + tools +
                                           "}}");
    }
    if (rpc_method == "tools/call") {
      const std::string tool = ExtractJsonString(req.body, "name");
      std::string result;
      if (tool == "fail_tool") {
        result =
            R"({"content":[{"type":"text","text":"boom"}],"isError":true})";
      } else {
        std::string args = "{}";
        if (const auto pos = req.body.find("\"arguments\":");
            pos != std::string::npos) {
          const auto s = req.body.find('{', pos);
          const auto e = req.body.rfind('}');
          if (s != std::string::npos && e != std::string::npos && e > s) {
            args = req.body.substr(s, e - s - 1);
          }
        }
        result = R"({"content":[{"type":"text","text":")" +
                 JsonEscape(tool + ":" + args) + R"("}],"isError":false})";
      }
      const std::string resp =
          R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":)" + result + "}";
      if (config_.mode == Mode::kJson) {
        return pike::test::sse::JsonResponse(resp);
      }
      const std::string sse =
          "event: message\ndata: "
          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
          "progress\",\"params\":{\"progress\":1}}\n\n"
          "event: message\ndata: " +
          resp + "\n\n";
      std::vector<std::string> chunks;
      if (config_.sse_chunk_size == 0) {
        chunks.push_back(sse);
      } else {
        for (std::size_t off = 0; off < sse.size();
             off += config_.sse_chunk_size) {
          chunks.push_back(sse.substr(off, config_.sse_chunk_size));
        }
      }
      return pike::test::sse::SseResponse(std::move(chunks));
    }
    return pike::test::sse::JsonResponse(
        R"({"jsonrpc":"2.0","id":)" + id +
        R"(,"error":{"code":-32601,"message":"method not found"}})");
  }

  Config config_{};
  LoopbackHttpServer server_;
  std::vector<RecordedHttpRequest> requests_{};
};

}  // namespace pike::testing
