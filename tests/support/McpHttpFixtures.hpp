#pragma once

#include "pike/support/CurlDriver.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/OAuthPkce.hpp"

#include "LoopbackHttpServer.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::testing {

// One fully received HTTP request captured by a fake peer.
struct RecordedHttpRequest {
  std::string method{};
  std::string target{};
  std::string body{};
  std::vector<std::pair<std::string, std::string>> headers{};

  [[nodiscard]] std::string Header(std::string_view name) const {
    for (const auto& [header_name, value] : headers) {
      if (header_name.size() != name.size()) {
        continue;
      }
      bool equal = true;
      for (std::size_t i = 0; i < name.size(); ++i) {
        const char a = header_name[i];
        const char b = name[i];
        const char lower_a =
            (a >= 'A' && a <= 'Z') ? static_cast<char>(a + 32) : a;
        const char lower_b =
            (b >= 'A' && b <= 'Z') ? static_cast<char>(b + 32) : b;
        if (lower_a != lower_b) {
          equal = false;
          break;
        }
      }
      if (equal) {
        return value;
      }
    }
    return {};
  }

  [[nodiscard]] bool HasHeader(std::string_view name) const {
    for (const auto& [header_name, value] : headers) {
      (void)value;
      if (header_name.size() != name.size()) {
        continue;
      }
      bool equal = true;
      for (std::size_t i = 0; i < name.size(); ++i) {
        const char a = header_name[i];
        const char b = name[i];
        const char lower_a =
            (a >= 'A' && a <= 'Z') ? static_cast<char>(a + 32) : a;
        const char lower_b =
            (b >= 'A' && b <= 'Z') ? static_cast<char>(b + 32) : b;
        if (lower_a != lower_b) {
          equal = false;
          break;
        }
      }
      if (equal) {
        return true;
      }
    }
    return false;
  }
};

inline RecordedHttpRequest ParseRecordedRequest(std::string_view raw) {
  RecordedHttpRequest request;
  const std::size_t header_end = raw.find("\r\n\r\n");
  const std::string_view head =
      header_end == std::string_view::npos ? raw : raw.substr(0, header_end);
  if (header_end != std::string_view::npos) {
    request.body = std::string{raw.substr(header_end + 4)};
  }

  std::size_t line_start = 0;
  bool first_line = true;
  while (line_start <= head.size()) {
    const std::size_t line_end = head.find("\r\n", line_start);
    const std::string_view line = head.substr(
        line_start, line_end == std::string_view::npos ? std::string_view::npos
                                                       : line_end - line_start);
    if (first_line) {
      const std::size_t first = line.find(' ');
      const std::size_t second = first == std::string_view::npos
                                     ? std::string_view::npos
                                     : line.find(' ', first + 1);
      if (first != std::string_view::npos && second != std::string_view::npos) {
        request.method = std::string{line.substr(0, first)};
        request.target =
            std::string{line.substr(first + 1, second - first - 1)};
      }
      first_line = false;
    } else if (!line.empty()) {
      const std::size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        std::string_view value = line.substr(colon + 1);
        if (!value.empty() && value.front() == ' ') {
          value.remove_prefix(1);
        }
        request.headers.emplace_back(std::string{line.substr(0, colon)},
                                     std::string{value});
      }
    }
    if (line_end == std::string_view::npos) {
      break;
    }
    line_start = line_end + 2;
  }
  return request;
}

inline std::string DecodeFormComponent(std::string_view text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '+') {
      out.push_back(' ');
    } else if (text[i] == '%' && i + 2 < text.size()) {
      const int high = static_cast<int>(
          std::strtol(std::string{text.substr(i + 1, 1)}.c_str(), nullptr, 16));
      const int low = static_cast<int>(
          std::strtol(std::string{text.substr(i + 2, 1)}.c_str(), nullptr, 16));
      out.push_back(static_cast<char>((high << 4) | low));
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
  std::size_t start = 0;
  while (start <= body.size()) {
    const std::size_t amp = body.find('&', start);
    const std::string_view entry = body.substr(
        start,
        amp == std::string_view::npos ? std::string_view::npos : amp - start);
    if (!entry.empty()) {
      const std::size_t equals = entry.find('=');
      const std::string_view key = entry.substr(0, equals);
      const std::string_view value = equals == std::string_view::npos
                                         ? std::string_view{}
                                         : entry.substr(equals + 1);
      fields.emplace_back(DecodeFormComponent(key), DecodeFormComponent(value));
    }
    if (amp == std::string_view::npos) {
      break;
    }
    start = amp + 1;
  }
  return fields;
}

inline std::string FormValue(
    const std::vector<std::pair<std::string, std::string>>& fields,
    std::string_view key) {
  for (const auto& [field_key, value] : fields) {
    if (field_key == key) {
      return value;
    }
  }
  return {};
}

inline std::string JsonEscape(std::string_view text) {
  std::string out;
  for (const char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

// Extracts `"key":"value"` from a compact JSON object produced by the client
// under test. Fixture-only helper; deliberately not the production decoder.
inline std::string ExtractJsonString(std::string_view json,
                                     std::string_view key) {
  const std::string needle = "\"" + std::string{key} + "\":\"";
  const std::size_t pos = json.find(needle);
  if (pos == std::string_view::npos) {
    return {};
  }
  std::size_t start = pos + needle.size();
  std::string out;
  while (start < json.size()) {
    const char c = json[start];
    if (c == '"') {
      break;
    }
    if (c == '\\' && start + 1 < json.size()) {
      out.push_back(json[start + 1]);
      start += 2;
      continue;
    }
    out.push_back(c);
    ++start;
  }
  return out;
}

// Extracts `"key":<digits>` from a compact JSON object.
inline std::string ExtractJsonNumber(std::string_view json,
                                     std::string_view key) {
  const std::string needle = "\"" + std::string{key} + "\":";
  const std::size_t pos = json.find(needle);
  if (pos == std::string_view::npos) {
    return {};
  }
  std::size_t start = pos + needle.size();
  while (start < json.size() && json[start] == ' ') {
    ++start;
  }
  const std::size_t digits_start = start;
  while (start < json.size() && json[start] >= '0' && json[start] <= '9') {
    ++start;
  }
  return std::string{json.substr(digits_start, start - digits_start)};
}

// One fake browser: an independent HTTP client on the test reactor that
// performs the GET a real browser would issue after the authorization-server
// redirect.
class LoopbackBrowser {
 public:
  struct Response {
    bool done{false};
    long status{0};
    std::string body{};
    pike::Error error{};
  };

  explicit LoopbackBrowser(pike::EventLoop& loop)
      : loop_(loop), driver_(loop) {}

  void Visit(std::string url) {
    const std::size_t index = responses_.size();
    responses_.emplace_back();
    pike::HttpRequest request;
    request.method = "GET";
    request.url = std::move(url);
    request.connect_timeout = std::chrono::milliseconds{3000};
    request.total_timeout = std::chrono::milliseconds{5000};
    auto started = driver_.Start(
        std::move(request),
        {.on_body =
             [this, index](std::string_view chunk) {
               responses_[index].body.append(chunk);
             },
         .on_complete =
             [this, index](pike::OpId, const pike::HttpTransferResult& result) {
               responses_[index].done = true;
               responses_[index].status = result.http_status;
               responses_[index].error = result.error;
             }});
    if (!started.has_value()) {
      responses_[index].done = true;
      responses_[index].error = started.error();
    }
  }

  [[nodiscard]] const std::vector<Response>& responses() const {
    return responses_;
  }

  // Pumps the reactor until every visit finished or the window elapses.
  [[nodiscard]] bool WaitAll(std::chrono::milliseconds window) {
    const auto deadline = pike::EventLoop::Now() + window;
    while (pike::EventLoop::Now() < deadline) {
      bool all_done = true;
      for (const Response& response : responses_) {
        if (!response.done) {
          all_done = false;
          break;
        }
      }
      if (all_done) {
        return true;
      }
      const pike::OpId probe = loop_.CreateOp();
      (void)loop_.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                     [this, probe] { loop_.Complete(probe); });
      if (!loop_.RunUntil(probe, deadline).has_value()) {
        break;
      }
    }
    for (const Response& response : responses_) {
      if (!response.done) {
        return false;
      }
    }
    return true;
  }

 private:
  pike::EventLoop& loop_;
  pike::CurlDriver driver_;
  std::vector<Response> responses_{};
};

// Deterministic OAuth 2.0 token endpoint. Verifies the grant, the PKCE
// verifier (against the challenge the test extracted from the authorization
// URL), and the authorization code; responds with hand-written JSON literals
// so the client's parser is checked against an independent source of truth.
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
  void SetCodeChallenge(std::string challenge) {
    expected_challenge_ = std::move(challenge);
  }
  void SetRefreshToken(std::string refresh_token) {
    config_.refresh_token = std::move(refresh_token);
  }
  void SetExpectedRefreshToken(std::string refresh_token) {
    expected_refresh_token_ = std::move(refresh_token);
  }
  void SetAccessToken(std::string access_token) {
    config_.access_token = std::move(access_token);
  }
  void SetExpiresIn(int seconds) { config_.expires_in_seconds = seconds; }
  // Forces an OAuth error envelope instead of a token response.
  void FailWith(int status, std::string error, std::string description = {}) {
    failure_status_ = status;
    failure_error_ = std::move(error);
    failure_description_ = std::move(description);
  }

  [[nodiscard]] const std::vector<RecordedHttpRequest>& requests() const {
    return requests_;
  }

 private:
  HttpResponseScript Handle(std::string_view raw) {
    requests_.emplace_back(ParseRecordedRequest(raw));
    const RecordedHttpRequest& request = requests_.back();
    const auto fields = ParseFormBody(request.body);
    const std::string grant_type = FormValue(fields, "grant_type");

    const bool grant_ok =
        (grant_type == "authorization_code" &&
         (expected_code_.empty() ||
          FormValue(fields, "code") == expected_code_) &&
         (expected_challenge_.empty() ||
          pike::tools::PkceCodeChallenge(FormValue(fields, "code_verifier")) ==
              expected_challenge_)) ||
        (grant_type == "refresh_token" &&
         (expected_refresh_token_.empty() ||
          FormValue(fields, "refresh_token") == expected_refresh_token_));

    if (!failure_error_.empty() || !grant_ok) {
      const std::string error =
          failure_error_.empty() ? "invalid_grant" : failure_error_;
      std::string body = R"({"error":")" + JsonEscape(error) + R"(")";
      if (!failure_description_.empty()) {
        body += R"(,"error_description":")" + JsonEscape(failure_description_) +
                R"(")";
      }
      body += "}";
      return JsonResponse(failure_status_ == 0 ? 400 : failure_status_, body);
    }

    std::string body = R"({"access_token":")" +
                       JsonEscape(config_.access_token) +
                       R"(","token_type":"Bearer")";
    if (!config_.refresh_token.empty()) {
      body +=
          R"(,"refresh_token":")" + JsonEscape(config_.refresh_token) + R"(")";
    }
    body += R"(,"expires_in":)" + std::to_string(config_.expires_in_seconds);
    if (!config_.scope.empty()) {
      body += R"(,"scope":")" + JsonEscape(config_.scope) + R"(")";
    }
    body += "}";
    return JsonResponse(200, body, "OK");
  }

  static HttpResponseScript JsonResponse(int status, std::string body,
                                         std::string_view status_text = {}) {
    HttpResponseScript script;
    script.status = status;
    script.status_text =
        status_text.empty() ? "Bad Request" : std::string{status_text};
    script.headers.emplace_back("Content-Type", "application/json");
    script.chunks.push_back(std::move(body));
    return script;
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

// Extracts a query parameter value from an absolute URL.
inline std::string UrlQueryParam(std::string_view url, std::string_view key) {
  const std::size_t question = url.find('?');
  if (question == std::string_view::npos) {
    return {};
  }
  const auto fields = ParseFormBody(url.substr(question + 1));
  return FormValue(fields, key);
}

// Deterministic MCP Streamable-HTTP server (2025-06-18): one endpoint,
// `Mcp-Session-Id` session enforcement, JSON or SSE JSON-RPC responses, and
// optional bearer enforcement standing in for an authorization server.
// Requests are captured verbatim so tests can assert the client's headers.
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
    // 0 delivers each SSE response as one chunk; N splits it into N-byte
    // chunks so framing is exercised across arbitrary boundaries.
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
  void SetMode(Mode mode) { config_.mode = mode; }
  void SetSseChunkSize(std::size_t size) { config_.sse_chunk_size = size; }
  void SetSessionId(std::string session_id) {
    config_.session_id = std::move(session_id);
  }
  void RequireBearer(std::string token) {
    config_.require_bearer = true;
    config_.bearer_token = std::move(token);
  }
  void SetRequireProtocolVersion(bool required) {
    config_.require_protocol_version = required;
  }
  // Rotates the session so every request carrying the old id gets HTTP 404.
  void ExpireSession() { config_.session_id = "session-2"; }

  [[nodiscard]] const std::vector<RecordedHttpRequest>& requests() const {
    return requests_;
  }

  [[nodiscard]] std::size_t CountMethod(std::string_view method) const {
    std::size_t count = 0;
    for (const RecordedHttpRequest& request : requests_) {
      if (request.method == method) {
        ++count;
      }
    }
    return count;
  }

  [[nodiscard]] std::size_t CountRpcMethod(std::string_view method) const {
    std::size_t count = 0;
    for (const RecordedHttpRequest& request : requests_) {
      if (ExtractJsonString(request.body, "method") == method) {
        ++count;
      }
    }
    return count;
  }

 private:
  HttpResponseScript Handle(std::string_view raw) {
    requests_.emplace_back(ParseRecordedRequest(raw));
    const RecordedHttpRequest& request = requests_.back();

    if (config_.require_bearer &&
        request.Header("authorization") != "Bearer " + config_.bearer_token) {
      HttpResponseScript unauthorized;
      unauthorized.status = 401;
      unauthorized.status_text = "Unauthorized";
      unauthorized.headers.emplace_back("WWW-Authenticate", "Bearer");
      unauthorized.headers.emplace_back("Content-Type", "application/json");
      unauthorized.chunks.push_back(
          R"({"error":"invalid_token","error_description":"missing or invalid bearer token"})");
      return unauthorized;
    }

    if (request.method == "GET") {
      return Empty(405, "Method Not Allowed");
    }
    if (request.method == "DELETE") {
      if (!config_.session_id.empty() &&
          request.Header("mcp-session-id") != config_.session_id) {
        return Empty(404, "Not Found");
      }
      return Empty(200, "OK");
    }
    if (request.method != "POST") {
      return Empty(405, "Method Not Allowed");
    }

    const std::string rpc_method = ExtractJsonString(request.body, "method");
    const std::string id = ExtractJsonNumber(request.body, "id");
    const std::string session = request.Header("mcp-session-id");
    const bool is_initialize = rpc_method == "initialize";

    if (!is_initialize && !config_.session_id.empty() &&
        session != config_.session_id) {
      return Empty(404, "Not Found");
    }
    if (!is_initialize && config_.require_protocol_version &&
        request.Header("mcp-protocol-version") != "2025-06-18") {
      return Empty(400, "Bad Request");
    }

    if (is_initialize) {
      const std::string body =
          R"({"jsonrpc":"2.0","id":)" + id +
          R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":")" +
          JsonEscape(config_.server_name) + R"(","version":")" +
          JsonEscape(config_.server_version) + R"("}}})";
      HttpResponseScript script = Json(200, body, "OK");
      if (!config_.session_id.empty()) {
        script.headers.emplace_back("Mcp-Session-Id", config_.session_id);
      }
      return script;
    }

    if (rpc_method == "notifications/initialized" ||
        rpc_method.starts_with("notifications/")) {
      return Empty(202, "Accepted");
    }

    if (rpc_method == "tools/list") {
      const std::string cursor = ExtractJsonString(request.body, "cursor");
      std::string tools;
      if (config_.paged_tools && cursor.empty()) {
        tools =
            R"([{"name":"echo","description":"Echo the arguments JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}}])";
        return Json(200,
                    R"({"jsonrpc":"2.0","id":)" + id +
                        R"(,"result":{"tools":)" + tools +
                        R"(,"nextCursor":"page-2"}})",
                    "OK");
      }
      tools =
          R"([{"name":"echo","description":"Echo the arguments JSON back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}}}})";
      if (!config_.paged_tools) {
        tools +=
            R"(,{"name":"fail_tool","description":"Always reports a tool error.","inputSchema":{"type":"object"}})";
      }
      tools += "]";
      return Json(200,
                  R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":{"tools":)" +
                      tools + "}}",
                  "OK");
    }

    if (rpc_method == "tools/call") {
      const std::string tool = ExtractJsonString(request.body, "name");
      std::string result;
      if (tool == "fail_tool") {
        result =
            R"({"content":[{"type":"text","text":"boom"}],"isError":true})";
      } else {
        const std::size_t arguments_pos = request.body.find("\"arguments\":");
        std::string arguments = "{}";
        if (arguments_pos != std::string::npos) {
          const std::size_t start = request.body.find('{', arguments_pos);
          const std::size_t end = request.body.rfind('}');
          if (start != std::string::npos && end != std::string::npos &&
              end > start) {
            arguments = request.body.substr(start, end - start - 1);
          }
        }
        result = R"({"content":[{"type":"text","text":")" +
                 JsonEscape("echo:" + arguments) + R"("}],"isError":false})";
      }
      const std::string response =
          R"({"jsonrpc":"2.0","id":)" + id + R"(,"result":)" + result + "}";
      if (config_.mode == Mode::kJson) {
        return Json(200, response, "OK");
      }
      const std::string sse =
          "event: message\ndata: "
          "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
          "progress\",\"params\":{\"progress\":1}}\n\n"
          "event: message\ndata: " +
          response + "\n\n";
      HttpResponseScript script;
      script.status = 200;
      script.status_text = "OK";
      script.headers.emplace_back("Content-Type", "text/event-stream");
      if (config_.sse_chunk_size == 0) {
        script.chunks.push_back(sse);
      } else {
        for (std::size_t offset = 0; offset < sse.size();
             offset += config_.sse_chunk_size) {
          script.chunks.push_back(sse.substr(offset, config_.sse_chunk_size));
        }
      }
      return script;
    }

    return Json(200,
                R"({"jsonrpc":"2.0","id":)" + id +
                    R"(,"error":{"code":-32601,"message":"method not found"}})",
                "OK");
  }

  static HttpResponseScript Json(int status, std::string body,
                                 std::string_view status_text) {
    HttpResponseScript script;
    script.status = status;
    script.status_text = std::string{status_text};
    script.headers.emplace_back("Content-Type", "application/json");
    script.chunks.push_back(std::move(body));
    return script;
  }

  static HttpResponseScript Empty(int status, std::string_view status_text) {
    HttpResponseScript script;
    script.status = status;
    script.status_text = std::string{status_text};
    return script;
  }

  Config config_{};
  LoopbackHttpServer server_;
  std::vector<RecordedHttpRequest> requests_{};
};

}  // namespace pike::testing
