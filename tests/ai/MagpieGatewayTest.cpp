#include <doctest/doctest.h>

#include <pike/ai/MagpieGateway.hpp>
#include <pike/ai/MockAdapter.hpp>

#include <glaze/glaze.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <variant>
#include <vector>

#include "AsyncTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"

namespace {

using pike::ai::CacheRetention;
using pike::ai::FinishReason;
using pike::ai::GatewayDiscoveryOptions;
using pike::ai::ImageBlock;
using pike::ai::InferenceRequest;
using pike::ai::InputModality;
using pike::ai::MagpieCatalog;
using pike::ai::MagpieGateway;
using pike::ai::ModelInfo;
using pike::ai::ModelKind;
using pike::ai::ModelPricing;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextBlock;
using pike::ai::TextDelta;
using pike::ai::TextSignature;
using pike::ai::ThinkingBlock;
using pike::ai::ThinkingLevel;
using pike::ai::ThinkingSignature;
using pike::ai::TokenCost;
using pike::ai::TokenUsage;
using pike::ai::ToolCall;
using pike::ai::ToolCallDelta;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

class EnvGuard {
 public:
  EnvGuard(const char* key, const std::string& value) : key_(key) {
    if (const char* prev = std::getenv(key)) {
      saved_ = prev;
    }
    setenv(key, value.c_str(), 1);
  }
  explicit EnvGuard(const char* key) : key_(key) {
    if (const char* prev = std::getenv(key)) {
      saved_ = prev;
    }
    unsetenv(key);
  }
  ~EnvGuard() {
    if (saved_.has_value()) {
      setenv(key_, saved_->c_str(), 1);
    } else {
      unsetenv(key_);
    }
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;

 private:
  const char* key_;
  std::optional<std::string> saved_{};
};

std::string MakeTempPath(std::string_view name) {
  return std::string{"/tmp/pike-gateway-test-"} + std::to_string(::getpid()) +
         "-" + std::string{name} + ".txt";
}

InferenceRequest SimpleRequest() {
  return InferenceRequest{
      .model = "gpt-4.1",
      .system = "You are pike.",
      .messages = {{pike::ai::MessageRole::kUser, "hi"}},
  };
}

std::vector<StreamEvent> Collect(pike::EventLoop& loop, MagpieGateway& gateway,
                                 const InferenceRequest& request,
                                 pike::Error* terminal = nullptr) {
  std::vector<StreamEvent> events;
  const auto st = pike::test::StreamSync(
      loop, gateway, request,
      [&events](const StreamEvent& ev) { events.push_back(ev); });
  if (!st.has_value() && terminal != nullptr) {
    *terminal = st.error();
  }
  return events;
}

}  // namespace

TEST_CASE("MagpieGateway: discovers catalog and metadata over the reactor") {
  const std::string trace_path = MakeTempPath("discovery-trace");
  std::remove(trace_path.c_str());
  std::remove((trace_path + ".req1").c_str());
  EnvGuard trace_guard("PIKE_TRACE", trace_path);

  pike::EventLoop loop;
  std::vector<std::string> requests;
  LoopbackHttpServer server(loop, [&](std::string_view request) {
    requests.emplace_back(request);
    HttpResponseScript response;
    if (request.starts_with("GET /api/hello ")) {
      response.chunks = {R"({"name":"magpie","version":"1"})"};
    } else {
      response.chunks = {
          R"({"data":[{"id":"group/coder","context_window":128000,"max_output_tokens":8192,"reasoning_levels":["low","high"]},{"id":"vendor/model"}]})"};
    }
    return response;
  });
  REQUIRE(server.ok());

  EnvGuard gateway_url("PIKE_GATEWAY_URL");
  EnvGuard gateway_key("PIKE_GATEWAY_KEY");
  EnvGuard url("PIKE_MAGPIE_URL", server.BaseUrl());
  EnvGuard model("PIKE_MODEL", "group/coder");
  EnvGuard key("PIKE_MAGPIE_KEY", "magpie-test");

  {
    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());
    const auto catalog = MagpieGateway::DiscoverCatalog(*http);
    REQUIRE(catalog.has_value());
    REQUIRE(catalog->models.size() == 2);
    CHECK(catalog->default_model == "group/coder");
    CHECK(catalog->models[0].context_window == 128000);
    CHECK(catalog->models[0].max_output_tokens == 8192);
    CHECK(catalog->models[0].MaxThinkingLevel() == ThinkingLevel::kHigh);
    CHECK(catalog->base_url == server.BaseUrl() + "/v1");
    REQUIRE(requests.size() == 2);
    CHECK(requests[1].find("GET /v1/models ") != std::string::npos);
    CHECK(requests[1].find("Bearer magpie-test") != std::string::npos);
  }

  // Discovery now rides on HttpClient and participates in PIKE_TRACE (with the
  // gateway key redacted).
  std::ifstream hello_trace(trace_path);
  REQUIRE(hello_trace.good());
  std::ostringstream hello_buf;
  hello_buf << hello_trace.rdbuf();
  const std::string hello_content = hello_buf.str();
  CHECK(hello_content.find("/api/hello") != std::string::npos);
  CHECK(hello_content.find("magpie-test") == std::string::npos);
  CHECK(hello_content.find("<redacted>") != std::string::npos);
  std::remove(trace_path.c_str());
  std::remove((trace_path + ".req1").c_str());
}

TEST_CASE("MagpieGateway: discovery refuses a different service") {
  pike::EventLoop loop;
  LoopbackHttpServer server(loop, [](std::string_view) {
    HttpResponseScript response;
    response.chunks = {R"({"name":"something-else"})"};
    return response;
  });
  REQUIRE(server.ok());
  EnvGuard url("PIKE_MAGPIE_URL", server.BaseUrl());
  CHECK_FALSE(MagpieGateway::DiscoverCatalog(loop));
}

TEST_CASE(
    "MagpieGateway: validates model selection, clamps thinking, and rejects "
    "stale or duplicate ids") {
  pike::EventLoop loop;
  std::vector<std::string> requests;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        requests.emplace_back(request);
        return HttpResponseScript{
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {"data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},"
                       "\"finish_reason\":null}]}\n\n"
                       "data: {\"choices\":[{\"delta\":{},\"finish_reason\":"
                       "\"stop\"}]}\n\n"}};
      }};
  REQUIRE(server.ok());

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  const std::string base = server.BaseUrl() + "/v1";

  MagpieCatalog bad_catalog{
      .models = {{.id = "one"}}, .default_model = "missing", .base_url = base};
  CHECK_FALSE(MagpieGateway::FromCatalog(loop, *http, bad_catalog));
  bad_catalog.default_model = "one";
  bad_catalog.models.push_back(bad_catalog.models.front());
  CHECK_FALSE(MagpieGateway::FromCatalog(loop, *http, bad_catalog));

  MagpieCatalog catalog{
      .models = {{.id = "a", .context_window = 1000},
                 {.id = "b",
                  .reasoning_levels =
                      pike::ai::ThinkingLevelsUpTo(ThinkingLevel::kLow),
                  .context_window = 2000}},
      .default_model = "a",
      .base_url = base,
      .api_key = "magpie-pike"};
  auto gateway = MagpieGateway::FromCatalog(loop, *http, catalog);
  REQUIRE(gateway.has_value());
  gateway->SetSessionAffinity("session-1");
  REQUIRE(gateway->SelectModel("b").has_value());
  CHECK(gateway->ResolveModel("")->context_window == 2000);
  CHECK_FALSE(gateway->SelectModel("missing"));
  CHECK(gateway->ActiveModel() == "b");

  InferenceRequest req;
  req.thinking = ThinkingLevel::kMax;  // Must clamp to model b's kLow.
  REQUIRE(pike::test::StreamSync(loop, *gateway, req, [](const StreamEvent&) {
          }).has_value());
  REQUIRE(requests.size() == 1);
  CHECK(requests[0].find("\"model\":\"b\"") != std::string::npos);
  CHECK(requests[0].find("\"reasoning_effort\":\"low\"") != std::string::npos);
  CHECK(requests[0].find("Authorization: Bearer magpie-pike") !=
        std::string::npos);
  CHECK(requests[0].find("X-Magpie-Session: session-1") != std::string::npos);
}

TEST_CASE("MagpieGateway: streams normalized events over the wire") {
  pike::EventLoop loop;
  std::string captured_request;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        captured_request = std::string{request};
        return HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {
                    "data: {\"choices\":[{\"index\":0,\"delta\":{"
                    "\"reasoning_content\":\"think\"},\"finish_reason\":null}"
                    "]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                    "\"Hello\"},\"finish_reason\":null}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
                    "reason\":\"stop\"}]}\n\n",
                    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,"
                    "\"completion_tokens\":5,\"total_tokens\":15}}\n\n",
                    "data: [DONE]\n\n",
                },
        };
      }};
  REQUIRE(server.ok());

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  auto created = MagpieGateway::Create(loop, *http,
                                       {.base_url = server.BaseUrl() + "/v1",
                                        .api_key = "sk-test",
                                        .session_affinity = "sess-print-1"});
  REQUIRE(created.has_value());

  const std::vector<StreamEvent> events =
      Collect(loop, *created, SimpleRequest());
  REQUIRE(events.size() == 4);
  CHECK(std::get<ReasoningDelta>(events[0]).text == "think");
  CHECK(std::get<TextDelta>(events[1]).text == "Hello");
  CHECK(std::get<StreamFinished>(events[2]).reason == FinishReason::kStop);
  CHECK(std::get<TokenUsage>(events[3]) ==
        TokenUsage{.input = 10, .output = 5, .total_tokens = 15});

  CHECK(captured_request.find("POST /v1/chat/completions HTTP/1.1") !=
        std::string::npos);
  CHECK(captured_request.find("Authorization: Bearer sk-test") !=
        std::string::npos);
  CHECK(captured_request.find("Accept: text/event-stream") !=
        std::string::npos);

  const std::string body =
      captured_request.substr(captured_request.find("\r\n\r\n") + 4);
  glz::generic parsed{};
  REQUIRE(!static_cast<bool>(glz::read_json(parsed, body)));
  CHECK(parsed["model"].get_string() == "gpt-4.1");
  CHECK(parsed["stream"].get_boolean());
  CHECK(parsed["stream_options"]["include_usage"].get_boolean());
  const auto& messages = parsed["messages"].get_array();
  REQUIRE(messages.size() == 2);
  CHECK(messages[0]["role"].get_string() == "system");
  CHECK(messages[0]["content"].get_string() == "You are pike.");
  CHECK(messages[1]["role"].get_string() == "user");
}

TEST_CASE("MagpieGateway: maps unified thinking levels to reasoning_effort") {
  pike::EventLoop loop;
  std::string captured_request;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        captured_request = std::string{request};
        return HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{},"
                       "\"finish_reason\":\"stop\"}]}\n\n"},
        };
      }};
  REQUIRE(server.ok());

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  auto created = MagpieGateway::Create(loop, *http,
                                       {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  InferenceRequest request = SimpleRequest();
  request.thinking = ThinkingLevel::kXHigh;
  request.sampling.temperature = 0.7;
  request.sampling.max_tokens = 321;
  REQUIRE(Collect(loop, *created, request).size() == 1);

  glz::generic parsed{};
  REQUIRE(!static_cast<bool>(glz::read_json(
      parsed, captured_request.substr(captured_request.find("\r\n\r\n") + 4))));
  CHECK(parsed["reasoning_effort"].get_string() == "xhigh");
  CHECK(parsed["temperature"].get_number() == 0.7);
  CHECK(parsed["max_tokens"].get_number() == 321.0);

  request.thinking = ThinkingLevel::kMax;
  captured_request.clear();
  REQUIRE(Collect(loop, *created, request).size() == 1);
  glz::generic parsed_max{};
  REQUIRE(!static_cast<bool>(glz::read_json(
      parsed_max,
      captured_request.substr(captured_request.find("\r\n\r\n") + 4))));
  CHECK(parsed_max["reasoning_effort"].get_string() == "max");

  request.thinking = ThinkingLevel::kOff;
  captured_request.clear();
  REQUIRE(Collect(loop, *created, request).size() == 1);
  glz::generic parsed_without_thinking{};
  REQUIRE(!static_cast<bool>(glz::read_json(
      parsed_without_thinking,
      captured_request.substr(captured_request.find("\r\n\r\n") + 4))));
  CHECK(!parsed_without_thinking.contains("reasoning_effort"));
}

TEST_CASE("MagpieGateway: reassembles indexed tool-call argument fragments") {
  pike::EventLoop loop;
  LoopbackHttpServer server{
      loop, [](std::string_view) {
        return HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {
                    "data: "
                    "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":"
                    "[{\"index\":0,\"id\":\"call_abc\",\"type\":\"function\","
                    "\"function\":{\"name\":\"read\",\"arguments\":\"\"}}]}"
                    ",\"finish_reason\":null}]}\n\n",
                    "data: "
                    "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":"
                    "[{\"index\":0,\"function\":{\"arguments\":\"{\\\"path\\\":"
                    "\"}}]},\"finish_reason\":null}]}\n\n",
                    "data: "
                    "{\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":"
                    "[{\"index\":0,\"function\":{\"arguments\":\"\\\"a\\\"}\"}}"
                    "]},\"finish_reason\":null}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                    "\"finish_reason\":\"tool_calls\"}]}\n\n",
                },
        };
      }};
  REQUIRE(server.ok());

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  auto created = MagpieGateway::Create(loop, *http,
                                       {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  pike::Error terminal;
  const std::vector<StreamEvent> events =
      Collect(loop, *created, SimpleRequest(), &terminal);
  REQUIRE(terminal.code == pike::ErrorCode::kUnknown);
  REQUIRE(events.size() == 5);
  CHECK(std::get<ToolCallDelta>(events[0]).arguments_fragment.empty());
  CHECK(std::get<ToolCallDelta>(events[1]).arguments_fragment == "{\"path\":");
  CHECK(std::get<ToolCallDelta>(events[2]).arguments_fragment == "\"a\"}");
  const auto& reassembled = std::get<ToolCall>(events[3]);
  CHECK(reassembled.id == "call_abc");
  CHECK(reassembled.name == "read");
  CHECK(reassembled.arguments == "{\"path\":\"a\"}");
  CHECK(std::get<StreamFinished>(events[4]).reason == FinishReason::kToolCalls);
}

TEST_CASE(
    "MagpieGateway: serializes tool schemas, assistant calls, and omits empty "
    "tool-call content") {
  pike::EventLoop loop;
  std::string captured_request;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        captured_request = std::string{request};
        return HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{},"
                       "\"finish_reason\":\"stop\"}]}\n\n"},
        };
      }};
  REQUIRE(server.ok());

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  auto created = MagpieGateway::Create(loop, *http,
                                       {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  const InferenceRequest request{
      .model = "gpt-4.1",
      .system = "You are pike.",
      .messages =
          {
              pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                     .content = "read a.txt"},
              pike::ai::ModelMessage{
                  .role = pike::ai::MessageRole::kAssistant,
                  .blocks = {pike::ai::ThinkingBlock{.thinking =
                                                         "Need the file."},
                             pike::ai::ToolUseBlock{
                                 .id = "call_read",
                                 .name = "read",
                                 .input_json = R"({"path":"a.txt"})",
                             }}},
              pike::ai::ModelMessage{.role = pike::ai::MessageRole::kTool,
                                     .content = "alpha\n",
                                     .tool_call_id = "call_read"},
          },
      .tools = {pike::ai::ToolSchema{
          .name = "read",
          .description = "Read a workspace file.",
          .parameters_json =
              R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"],"additionalProperties":false})",
      }},
  };
  REQUIRE(Collect(loop, *created, request).size() == 1);

  const std::string body =
      captured_request.substr(captured_request.find("\r\n\r\n") + 4);
  glz::generic parsed{};
  REQUIRE(!static_cast<bool>(glz::read_json(parsed, body)));

  const auto& tools = parsed["tools"].get_array();
  REQUIRE(tools.size() == 1);
  CHECK(tools[0]["function"]["name"].get_string() == "read");

  const auto& messages = parsed["messages"].get_array();
  REQUIRE(messages.size() == 4);
  CHECK(messages[2]["role"].get_string() == "assistant");
  CHECK(messages[2].get_object().find("content") ==
        messages[2].get_object().end());
  CHECK(messages[2]["reasoning_content"].get_string() == "Need the file.");
  const bool has_tool_calls = messages[2]["tool_calls"].is_array();
  REQUIRE(has_tool_calls);
  if (has_tool_calls) {
    const auto& tool_calls = messages[2]["tool_calls"].get_array();
    REQUIRE(tool_calls.size() == 1);
    if (!tool_calls.empty()) {
      CHECK(tool_calls[0]["id"].get_string() == "call_read");
      CHECK(tool_calls[0]["function"]["name"].get_string() == "read");
    }
  }
  CHECK(messages[3]["tool_call_id"].get_string() == "call_read");
  CHECK(messages[3]["content"].get_string() == "alpha\n");
}

TEST_CASE("MagpieGateway: Session Affinity and CancelActive") {
  SUBCASE("Session Affinity attaches and updates after resume/fork") {
    pike::EventLoop loop;
    std::vector<std::string> captured_requests;
    LoopbackHttpServer server{
        loop, [&](std::string_view request) {
          captured_requests.emplace_back(request);
          return HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{},"
                         "\"finish_reason\":\"stop\"}]}\n\n"},
          };
        }};
    REQUIRE(server.ok());

    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());
    auto created = MagpieGateway::Create(loop, *http,
                                         {.base_url = server.BaseUrl() + "/v1",
                                          .session_affinity = "session-42"});
    REQUIRE(created.has_value());

    REQUIRE(Collect(loop, *created, SimpleRequest()).size() == 1);
    CHECK(captured_requests.back().find("X-Magpie-Session: session-42") !=
          std::string::npos);

    created->SetSessionAffinity("session-resumed-77");
    REQUIRE(Collect(loop, *created, SimpleRequest()).size() == 1);
    CHECK(captured_requests.back().find(
              "X-Magpie-Session: session-resumed-77") != std::string::npos);
    CHECK(captured_requests.back().find("session-42") == std::string::npos);
  }

  SUBCASE("CancelActive releases an in-flight transport") {
    pike::EventLoop loop;
    LoopbackHttpServer server{loop, [](std::string_view) {
                                return HttpResponseScript{.status = 200,
                                                          .hang = true};
                              }};
    REQUIRE(server.ok());

    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());
    auto created = MagpieGateway::Create(
        loop, *http, {.base_url = server.BaseUrl() + "/v1"});
    REQUIRE(created.has_value());

    bool cancelled = false;
    static_cast<void>(
        loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{25},
                                [&] { cancelled = created->CancelActive(); }));

    pike::Error terminal;
    const std::vector<StreamEvent> events =
        Collect(loop, *created, SimpleRequest(), &terminal);
    CHECK(events.empty());
    CHECK(cancelled);
    CHECK(terminal.code == pike::ErrorCode::kCancelled);
  }
}

TEST_CASE("MagpieGateway: HTTP error statuses and mid-stream failures") {
  struct Case {
    const char* name;
    int status;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    pike::ErrorCode code;
    std::uint64_t retry_after_ms;
  };
  const std::vector<Case> cases{
      {
          .name = "401 unauthorized",
          .status = 401,
          .headers = {{"Content-Type", "application/json"}},
          .body =
              R"({"error":{"message":"bad key","type":"invalid_request_error","code":"invalid_api_key"}})",
          .code = pike::ErrorCode::kAuthError,
          .retry_after_ms = 0,
      },
      {
          .name = "429 rate limited with Retry-After",
          .status = 429,
          .headers = {{"Content-Type", "application/json"},
                      {"Retry-After", "3"}},
          .body =
              R"({"error":{"message":"slow down","type":"requests","code":"rate_limit_exceeded"}})",
          .code = pike::ErrorCode::kRateLimited,
          .retry_after_ms = 3000,
      },
      {
          .name = "400 context overflow",
          .status = 400,
          .headers = {{"Content-Type", "application/json"}},
          .body =
              R"({"error":{"message":"prompt too long","type":"invalid_request_error","code":"context_length_exceeded"}})",
          .code = pike::ErrorCode::kContextLengthExceeded,
          .retry_after_ms = 0,
      },
      {
          .name = "500 upstream failure",
          .status = 500,
          .headers = {{"Content-Type", "application/json"}},
          .body =
              R"({"error":{"message":"boom","type":"server_error","code":"internal_error"}})",
          .code = pike::ErrorCode::kUpstreamServerError,
          .retry_after_ms = 0,
      },
      {
          .name = "503 with Retry-After",
          .status = 503,
          .headers = {{"Content-Type", "application/json"},
                      {"Retry-After", "1"}},
          .body = "",
          .code = pike::ErrorCode::kUpstreamServerError,
          .retry_after_ms = 1000,
      },
  };

  for (const auto& c : cases) {
    CAPTURE(c.name);
    pike::EventLoop loop;
    LoopbackHttpServer server{loop, [&](std::string_view) {
                                return HttpResponseScript{
                                    .status = c.status,
                                    .headers = c.headers,
                                    .chunks = {c.body},
                                };
                              }};
    REQUIRE(server.ok());

    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());
    auto created = MagpieGateway::Create(
        loop, *http, {.base_url = server.BaseUrl() + "/v1"});
    REQUIRE(created.has_value());

    pike::Error terminal;
    const std::vector<StreamEvent> events =
        Collect(loop, *created, SimpleRequest(), &terminal);
    CHECK(events.empty());
    CHECK(terminal.code == c.code);
    CHECK(terminal.sys_or_http_code == c.status);
    CHECK(terminal.retry_after_ms == c.retry_after_ms);
  }

  SUBCASE("mid-stream error keeps partial_output_emitted") {
    pike::EventLoop loop;
    LoopbackHttpServer server{
        loop, [](std::string_view) {
          return HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks =
                  {
                      "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                      "\"partial\"},\"finish_reason\":null}]}\n\n",
                      "data: {\"error\":{\"message\":\"slow down\",\"type\":"
                      "\"requests\",\"code\":\"rate_limit_exceeded\"}}\n\n",
                  },
          };
        }};
    REQUIRE(server.ok());

    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());
    auto created = MagpieGateway::Create(
        loop, *http, {.base_url = server.BaseUrl() + "/v1"});
    REQUIRE(created.has_value());

    pike::Error terminal;
    const std::vector<StreamEvent> events =
        Collect(loop, *created, SimpleRequest(), &terminal);
    REQUIRE(events.size() == 1);
    CHECK(std::get<TextDelta>(events[0]).text == "partial");
    CHECK(terminal.code == pike::ErrorCode::kRateLimited);
    CHECK(terminal.partial_output_emitted);
  }
}

TEST_CASE("MagpieGateway: PIKE_TRACE records a replayable live exchange") {
  const std::string trace_path = MakeTempPath("trace");
  std::remove(trace_path.c_str());
  EnvGuard trace_guard("PIKE_TRACE", trace_path);

  std::vector<StreamEvent> live_events;
  {
    pike::EventLoop loop;
    LoopbackHttpServer server{
        loop, [](std::string_view) {
          return HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks =
                  {
                      "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                      "\"traced\"},\"finish_reason\":null}]}\n\n",
                      "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                      "\"finish_reason\":\"stop\"}]}\n\n",
                  },
          };
        }};
    REQUIRE(server.ok());

    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());
    auto created = MagpieGateway::Create(
        loop, *http,
        {.base_url = server.BaseUrl() + "/v1", .api_key = "sk-secret"});
    REQUIRE(created.has_value());
    live_events = Collect(loop, *created, SimpleRequest());
    REQUIRE(created->Tracing());
  }

  std::ifstream trace_file(trace_path);
  REQUIRE(trace_file.good());
  std::ostringstream trace_buf;
  trace_buf << trace_file.rdbuf();
  const std::string trace_text = trace_buf.str();
  CHECK(trace_text.find("sk-secret") == std::string::npos);

  pike::ai::MockAdapter mock{pike::ai::MockScript{.sse_replay = trace_text}};
  std::vector<StreamEvent> replayed_events;
  const auto st = pike::test::StreamSync(
      mock, SimpleRequest(), [&replayed_events](const StreamEvent& ev) {
        replayed_events.push_back(ev);
      });
  REQUIRE(st.has_value());
  CHECK(replayed_events == live_events);
  std::remove(trace_path.c_str());
}

TEST_CASE(
    "MagpieGateway: generalized local gateway configuration, auto-discovery, "
    "and rich ModelInfo catalog") {
  SUBCASE("PIKE_GATEWAY_URL and PIKE_GATEWAY_KEY connect without /api/hello") {
    pike::EventLoop loop;
    std::vector<std::string> requests;
    LoopbackHttpServer server(loop, [&](std::string_view request) {
      requests.emplace_back(request);
      HttpResponseScript response;
      response.chunks = {
          R"({"data":[)"
          R"({"id":"classifier/safety","kind":"decision","display_name":"Safety Guard","owned_by":"local","context_window":4096},)"
          R"({"id":"anthropic/claude-opus-4-6","display_name":"Claude Opus 4.6","owned_by":"anthropic","context_length":200000,"max_output_tokens":32768,"modalities":{"input":["text","image"],"output":["text"]},"reasoning_levels":["low","high","xhigh","max"],"pricing":{"prompt":"0.000005","completion":"0.000025","input_cache_read":"0.0000005","input_cache_write":"0.00000625"},"prompt_cache":{"short":300,"long":3600}},)"
          R"({"id":"openai/gpt-image-1","kind":"image","display_name":"GPT Image","owned_by":"openai","modalities":{"input":["text","image"],"output":["image"]}},)"
          R"({"id":"minimal-model"})"
          R"(]})"};
      return response;
    });
    REQUIRE(server.ok());

    EnvGuard gw_url("PIKE_GATEWAY_URL", server.BaseUrl() + "/v1");
    EnvGuard gw_key("PIKE_GATEWAY_KEY", "gw-secret");
    EnvGuard legacy_url("PIKE_MAGPIE_URL", "http://127.0.0.1:1");
    EnvGuard legacy_key("PIKE_MAGPIE_KEY", "legacy-ignored");
    EnvGuard model("PIKE_MODEL");
    EnvGuard retention("PIKE_CACHE_RETENTION", "long");

    const auto catalog = MagpieGateway::DiscoverCatalog(
        loop, GatewayDiscoveryOptions{
                  .session_affinity_header = "X-Gateway-Session",
              });
    REQUIRE(catalog.has_value());
    REQUIRE(requests.size() == 1);  // Skipped /api/hello on generic gateway.
    CHECK(requests[0].find("GET /v1/models ") != std::string::npos);
    CHECK(requests[0].find("Bearer gw-secret") != std::string::npos);

    CHECK(catalog->base_url == server.BaseUrl() + "/v1");
    CHECK(catalog->api_key == "gw-secret");
    CHECK(catalog->session_affinity_header == "X-Gateway-Session");
    REQUIRE(catalog->cache_retention.has_value());
    CHECK(*catalog->cache_retention == CacheRetention::kLong);
    // Default model skips non-LLM classifier entry and picks first chat model.
    CHECK(catalog->default_model == "anthropic/claude-opus-4-6");

    REQUIRE(catalog->models.size() == 4);
    CHECK(catalog->models[0].kind == ModelKind::kClassifier);
    CHECK(catalog->models[0].name == "Safety Guard");

    const ModelInfo& opus = catalog->models[1];
    CHECK(opus.id == "anthropic/claude-opus-4-6");
    CHECK(opus.name == "Claude Opus 4.6");
    CHECK(opus.provider == "anthropic");
    CHECK(opus.kind == ModelKind::kChat);
    CHECK(opus.SupportsModality(InputModality::kText));
    CHECK(opus.SupportsImageInput());
    CHECK(opus.context_window == 200000);
    CHECK(opus.max_output_tokens == 32768);
    CHECK(opus.reasoning_levels ==
          std::vector<ThinkingLevel>{ThinkingLevel::kLow, ThinkingLevel::kHigh,
                                     ThinkingLevel::kXHigh,
                                     ThinkingLevel::kMax});
    CHECK(opus.MaxThinkingLevel() == ThinkingLevel::kMax);
    REQUIRE(opus.pricing.has_value());
    CHECK(opus.pricing->input_per_million == doctest::Approx(5.0));
    CHECK(opus.pricing->output_per_million == doctest::Approx(25.0));
    CHECK(opus.pricing->cache_read_per_million == doctest::Approx(0.5));
    CHECK(opus.pricing->cache_write_per_million == doctest::Approx(6.25));
    REQUIRE(opus.prompt_cache.has_value());
    CHECK(opus.prompt_cache->short_ttl_seconds == 300);
    CHECK(opus.prompt_cache->long_ttl_seconds == 3600);

    CHECK(catalog->models[2].kind == ModelKind::kImage);
    CHECK(catalog->models[2].SupportsImageInput());

    // Graceful degradation when optional metadata fields are omitted.
    const ModelInfo& minimal = catalog->models[3];
    CHECK(minimal.id == "minimal-model");
    CHECK(minimal.name == "minimal-model");
    CHECK(minimal.provider.empty());
    CHECK(minimal.kind == ModelKind::kChat);
    CHECK(minimal.input_modalities ==
          std::vector<InputModality>{InputModality::kText});
    CHECK_FALSE(minimal.SupportsImageInput());
    CHECK_FALSE(minimal.SupportsReasoning());
    CHECK(minimal.context_window == 0);
    CHECK(minimal.max_output_tokens == 0);
    CHECK_FALSE(minimal.pricing.has_value());
    CHECK_FALSE(minimal.prompt_cache.has_value());
  }

  SUBCASE("settings hooks configure a local gateway without env vars") {
    pike::EventLoop loop;
    std::vector<std::string> requests;
    LoopbackHttpServer server(loop, [&](std::string_view request) {
      requests.emplace_back(request);
      return HttpResponseScript{
          .chunks = {
              R"({"data":[{"id":"local/qwen","name":"Qwen","cost":{"input":1.5,"output":6.0,"cacheRead":0.15,"cacheWrite":1.875}}]})"}};
    });
    REQUIRE(server.ok());

    EnvGuard gw_url("PIKE_GATEWAY_URL");
    EnvGuard gw_key("PIKE_GATEWAY_KEY");
    EnvGuard magpie_url("PIKE_MAGPIE_URL");
    EnvGuard magpie_key("PIKE_MAGPIE_KEY");
    EnvGuard model("PIKE_MODEL");
    EnvGuard retention("PIKE_CACHE_RETENTION");

    const auto catalog = MagpieGateway::DiscoverCatalog(
        loop, GatewayDiscoveryOptions{
                  .base_url = server.BaseUrl(),
                  .api_key = "settings-key",
                  .session_affinity_header = "X-Local-Session",
                  .cache_retention = CacheRetention::kShort,
              });
    REQUIRE(catalog.has_value());
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].find("Bearer settings-key") != std::string::npos);
    REQUIRE(catalog->models.size() == 1);
    CHECK(catalog->models[0].provider == "local");
    REQUIRE(catalog->models[0].pricing.has_value());
    CHECK(catalog->models[0].pricing->input_per_million ==
          doctest::Approx(1.5));
    CHECK(catalog->models[0].pricing->cache_write_per_million ==
          doctest::Approx(1.875));
  }

  SUBCASE("auto-discovers local magpie port from XDG_CONFIG_HOME") {
    pike::EventLoop loop;
    LoopbackHttpServer server(loop, [](std::string_view request) {
      if (request.starts_with("GET /api/hello ")) {
        return HttpResponseScript{.chunks = {R"({"name":"magpie"})"}};
      }
      return HttpResponseScript{.chunks = {R"({"data":[{"id":"auto/chat"}]})"}};
    });
    REQUIRE(server.ok());

    const std::string base = server.BaseUrl();
    const auto colon = base.rfind(':');
    REQUIRE(colon != std::string::npos);
    const std::string port = base.substr(colon + 1);

    char tmpl[] = "/tmp/pike-xdg-magpie-XXXXXX";
    REQUIRE(::mkdtemp(tmpl) != nullptr);
    const std::string xdg_dir = tmpl;
    REQUIRE(std::system(("mkdir -p '" + xdg_dir + "/magpie'").c_str()) == 0);
    {
      std::ofstream out(xdg_dir + "/magpie/settings.json");
      out << "{\"port\":" << port << "}";
    }

    EnvGuard gw_url("PIKE_GATEWAY_URL");
    EnvGuard gw_key("PIKE_GATEWAY_KEY");
    EnvGuard magpie_url("PIKE_MAGPIE_URL");
    EnvGuard magpie_key("PIKE_MAGPIE_KEY");
    EnvGuard xdg("XDG_CONFIG_HOME", xdg_dir);
    EnvGuard model("PIKE_MODEL");

    const auto catalog = MagpieGateway::DiscoverCatalog(loop);
    REQUIRE(catalog.has_value());
    REQUIRE(catalog->models.size() == 1);
    CHECK(catalog->models[0].id == "auto/chat");
    CHECK(catalog->api_key == "magpie-pike");

    REQUIRE(std::system(("rm -rf '" + xdg_dir + "'").c_str()) == 0);
  }
}

TEST_CASE(
    "MagpieGateway: encodes multimodal user and tool messages, preserves "
    "signatures, clamps sparse reasoning levels, and applies cache retention "
    "+ catalog pricing") {
  pike::EventLoop loop;
  std::vector<std::string> captured_requests;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        captured_requests.emplace_back(request);
        return HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {
                    "data: {\"choices\":[{\"index\":0,\"delta\":{"
                    "\"reasoning_content\":\"think\",\"reasoning_signature\":"
                    "\"sig-r2\"},\"finish_reason\":null}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                    "\"ok\",\"text_signature\":\"sig-t2\"},\"finish_reason\":"
                    "null}]}\n\n",
                    "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
                    "reason\":\"stop\"}]}\n\n",
                    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1000,"
                    "\"completion_tokens\":200,\"total_tokens\":1200,"
                    "\"prompt_tokens_details\":{\"cached_tokens\":500,"
                    "\"cache_write_tokens\":200,\"cache_write_1h_tokens\":50},"
                    "\"completion_tokens_details\":{\"reasoning_tokens\":40}}}"
                    "\n\n",
                    "data: [DONE]\n\n",
                },
        };
      }};
  REQUIRE(server.ok());

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  MagpieCatalog catalog{
      .models =
          {
              ModelInfo{
                  .id = "anthropic/claude-opus-4-6",
                  .name = "Claude Opus 4.6",
                  .provider = "anthropic",
                  .input_modalities = {InputModality::kText,
                                       InputModality::kImage},
                  .reasoning_levels = {ThinkingLevel::kLow,
                                       ThinkingLevel::kHigh,
                                       ThinkingLevel::kMax},
                  .context_window = 200000,
                  .max_output_tokens = 32768,
                  .pricing =
                      ModelPricing{
                          .input_per_million = 5.0,
                          .output_per_million = 25.0,
                          .cache_read_per_million = 0.5,
                          .cache_write_per_million = 6.25,
                          .cache_write_1h_per_million = 10.0,
                      },
              },
          },
      .default_model = "anthropic/claude-opus-4-6",
      .base_url = server.BaseUrl() + "/v1",
      .api_key = "gw-key",
      .session_affinity_header = "X-Custom-Affinity",
      .cache_retention = CacheRetention::kLong,
  };
  auto gateway = MagpieGateway::FromCatalog(loop, *http, catalog);
  REQUIRE(gateway.has_value());
  gateway->SetSessionAffinity("sess-affinity-123");

  InferenceRequest req;
  req.thinking = ThinkingLevel::kXHigh;  // Sparse levels -> clamps to kHigh.
  req.messages = {
      pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kUser,
          .content_blocks = {TextBlock{.text = "What is in this PNG?"},
                             ImageBlock{.data = "iVBORw0KGgo=",
                                        .mime_type = "image/png"}},
      },
      pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kAssistant,
          .content = "Reading tool output.",
          .blocks = {ThinkingBlock{.thinking = "Need read.",
                                   .signature = "opaque-think-sig"},
                     TextBlock{.text = "Reading tool output.",
                               .signature = "opaque-text-sig"},
                     pike::ai::ToolUseBlock{
                         .id = "call_img",
                         .name = "read",
                         .input_json = R"({"path":"a.png"})",
                     }},
      },
      pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kTool,
          .tool_call_id = "call_img",
          .content_blocks = {TextBlock{.text = "Read image a.png"},
                             ImageBlock{.data = "/9j/4AAQ",
                                        .mime_type = "image/jpeg"}},
      },
  };

  const std::vector<StreamEvent> events = Collect(loop, *gateway, req);
  REQUIRE(events.size() == 6);
  CHECK(std::get<ReasoningDelta>(events[0]).text == "think");
  CHECK(std::get<ThinkingSignature>(events[1]).signature == "sig-r2");
  CHECK(std::get<TextDelta>(events[2]).text == "ok");
  CHECK(std::get<TextSignature>(events[3]).signature == "sig-t2");
  CHECK(std::get<StreamFinished>(events[4]).reason == FinishReason::kStop);

  // Catalog pricing derives per-component cost including 2x 1h cache writes.
  const auto& usage = std::get<TokenUsage>(events[5]);
  CHECK(usage.input == 300);
  CHECK(usage.output == 200);
  CHECK(usage.cache_read == 500);
  CHECK(usage.cache_write == 200);
  REQUIRE(usage.cache_write_1h.has_value());
  CHECK(*usage.cache_write_1h == 50);
  REQUIRE(usage.cost.has_value());
  CHECK(usage.cost->input == doctest::Approx(300 * 5.0 / 1e6));
  CHECK(usage.cost->output == doctest::Approx(200 * 25.0 / 1e6));
  CHECK(usage.cost->cache_read == doctest::Approx(500 * 0.5 / 1e6));
  // 150 short writes @ 6.25/M + 50 1h writes @ (2 * 5.0)/M.
  CHECK(usage.cost->cache_write ==
        doctest::Approx((150 * 6.25 + 50 * 10.0) / 1e6));
  CHECK_FALSE(usage.cost->total_from_provider);

  REQUIRE(captured_requests.size() == 1);
  CHECK(captured_requests[0].find("X-Custom-Affinity: sess-affinity-123") !=
        std::string::npos);

  const std::string body =
      captured_requests[0].substr(captured_requests[0].find("\r\n\r\n") + 4);
  glz::generic parsed{};
  REQUIRE(!static_cast<bool>(glz::read_json(parsed, body)));
  CHECK(parsed["reasoning_effort"].get_string() == "high");
  CHECK(parsed["prompt_cache_retention"].get_string() == "24h");
  CHECK(parsed["prompt_cache_key"].get_string() == "sess-affinity-123");

  const auto& msgs = parsed["messages"].get_array();
  REQUIRE(msgs.size() == 3);
  // Multimodal user content array.
  REQUIRE(msgs[0]["content"].is_array());
  const auto& user_parts = msgs[0]["content"].get_array();
  REQUIRE(user_parts.size() == 2);
  CHECK(user_parts[0]["type"].get_string() == "text");
  CHECK(user_parts[0]["text"].get_string() == "What is in this PNG?");
  CHECK(user_parts[1]["type"].get_string() == "image_url");
  CHECK(user_parts[1]["image_url"]["url"].get_string() ==
        "data:image/png;base64,iVBORw0KGgo=");

  // Assistant turn preserves reasoning_content + opaque thinking/text
  // signatures.
  CHECK(msgs[1]["reasoning_content"].get_string() == "Need read.");
  CHECK(msgs[1]["reasoning_signature"].get_string() == "opaque-think-sig");
  CHECK(msgs[1]["text_signature"].get_string() == "opaque-text-sig");

  // Multimodal tool result content array.
  CHECK(msgs[2]["role"].get_string() == "tool");
  CHECK(msgs[2]["tool_call_id"].get_string() == "call_img");
  REQUIRE(msgs[2]["content"].is_array());
  const auto& tool_parts = msgs[2]["content"].get_array();
  REQUIRE(tool_parts.size() == 2);
  CHECK(tool_parts[0]["type"].get_string() == "text");
  CHECK(tool_parts[0]["text"].get_string() == "Read image a.png");
  CHECK(tool_parts[1]["type"].get_string() == "image_url");
  CHECK(tool_parts[1]["image_url"]["url"].get_string() ==
        "data:image/jpeg;base64,/9j/4AAQ");

  // Request with CacheRetention::kNone omits prompt_cache_retention & key,
  // and ThinkingLevel::kMax passes through unclamped for this model.
  req.thinking = ThinkingLevel::kMax;
  req.cache_retention = CacheRetention::kNone;
  req.messages[1].blocks = {ThinkingBlock{
      .thinking = "Need read.",
      .signature = R"([{"type":"reasoning.encrypted","data":"ZW5j"}])"}};
  REQUIRE(Collect(loop, *gateway, req).size() == 6);
  const std::string body2 =
      captured_requests[1].substr(captured_requests[1].find("\r\n\r\n") + 4);
  glz::generic parsed2{};
  REQUIRE(!static_cast<bool>(glz::read_json(parsed2, body2)));
  CHECK(parsed2["reasoning_effort"].get_string() == "max");
  CHECK(!parsed2.contains("prompt_cache_retention"));
  CHECK(!parsed2.contains("prompt_cache_key"));
  REQUIRE(parsed2["messages"].get_array()[1]["reasoning_details"].is_array());

  // Malformed ImageBlock fails fast with kInvalidArgument.
  InferenceRequest bad_image = SimpleRequest();
  bad_image.model = "anthropic/claude-opus-4-6";
  bad_image.messages = {pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content_blocks = {ImageBlock{.data = "", .mime_type = "image/png"}},
  }};
  pike::Error img_err;
  (void)Collect(loop, *gateway, bad_image, &img_err);
  CHECK(img_err.code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE("MagpieGateway: rejects invalid PIKE_CACHE_RETENTION") {
  EnvGuard retention("PIKE_CACHE_RETENTION", "forever");
  pike::EventLoop loop;
  const auto res = MagpieGateway::DiscoverCatalog(loop);
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE("MagpieGateway: Connect rejects non-chat PIKE_MODEL selection") {
  pike::EventLoop loop;
  LoopbackHttpServer server(loop, [](std::string_view) {
    return HttpResponseScript{
        .chunks = {
            R"({"data":[{"id":"classifier/guard","kind":"classifier"},{"id":"chat/main"}]})"}};
  });
  REQUIRE(server.ok());

  EnvGuard gw_url("PIKE_GATEWAY_URL", server.BaseUrl());
  EnvGuard model("PIKE_MODEL", "classifier/guard");
  EnvGuard retention("PIKE_CACHE_RETENTION");

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  const auto res = MagpieGateway::Connect(loop, *http);
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE(
    "MagpieGateway: StartDiscoverCatalog and StartRefreshCatalog refresh "
    "models asynchronously and support cancellation") {
  pike::EventLoop loop;
  bool served_v2 = false;
  bool hang_models = false;
  int models_requests = 0;

  LoopbackHttpServer server(loop, [&](std::string_view request) {
    HttpResponseScript response;
    if (request.starts_with("GET /api/hello ")) {
      response.chunks = {R"({"name":"magpie","version":"1"})"};
      return response;
    }
    ++models_requests;
    if (hang_models) {
      response.hang = true;
      return response;
    }
    if (!served_v2) {
      response.chunks = {
          R"({"data":[{"id":"anthropic/claude-v1","provider":"anthropic","context_window":100000,"reasoning_levels":["low","high"]}]})"};
    } else {
      response.chunks = {
          R"({"data":[{"id":"anthropic/claude-v1","provider":"anthropic","context_window":200000,"reasoning_levels":["low","high","max"]},{"id":"openai/gpt-new","provider":"openai","context_window":128000},{"id":"classifier/guard","kind":"classifier"}]})"};
    }
    return response;
  });
  REQUIRE(server.ok());

  EnvGuard gw_url("PIKE_GATEWAY_URL");
  EnvGuard gw_key("PIKE_GATEWAY_KEY");
  EnvGuard magpie_url("PIKE_MAGPIE_URL", server.BaseUrl());
  EnvGuard magpie_key("PIKE_MAGPIE_KEY", "magpie-refresh-test");
  EnvGuard model_env("PIKE_MODEL");
  EnvGuard retention("PIKE_CACHE_RETENTION");

  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  auto gateway = MagpieGateway::Connect(loop, *http);
  REQUIRE(gateway.has_value());
  CHECK(gateway->Models().size() == 1);
  CHECK(gateway->ActiveModel() == "anthropic/claude-v1");
  CHECK_FALSE(gateway->ValidateModel("openai/gpt-new").has_value());

  // Switch gateway response to v2 and trigger non-blocking refresh.
  served_v2 = true;
  std::optional<pike::Result<std::vector<ModelInfo>>> refreshed;
  pike::AsyncOp refresh_op = gateway->StartRefreshCatalog(
      [&refreshed](pike::Result<std::vector<ModelInfo>> res) {
        refreshed = std::move(res);
      });
  REQUIRE_FALSE(refreshed.has_value());
  const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
  REQUIRE(loop.RunUntil(refresh_op.op, deadline).has_value());
  REQUIRE(refreshed.has_value());
  REQUIRE(refreshed->has_value());
  CHECK(refreshed->value().size() == 3);
  CHECK(gateway->Models().size() == 3);
  CHECK(gateway->ActiveModel() == "anthropic/claude-v1");

  const auto updated_v1 = gateway->ResolveModel("anthropic/claude-v1");
  REQUIRE(updated_v1.has_value());
  CHECK(updated_v1->context_window == 200000);
  CHECK(updated_v1->MaxThinkingLevel() == ThinkingLevel::kMax);
  CHECK(gateway->SelectModel("openai/gpt-new").has_value());
  CHECK(gateway->ActiveModel() == "openai/gpt-new");

  // Cancelling an in-flight refresh against a hanging server completes cleanly
  // without invoking the callback.
  hang_models = true;
  bool cancelled_cb_invoked = false;
  pike::AsyncOp hanging_op = gateway->StartRefreshCatalog(
      [&cancelled_cb_invoked](pike::Result<std::vector<ModelInfo>>) {
        cancelled_cb_invoked = true;
      });
  hanging_op.Cancel();
  CHECK_FALSE(cancelled_cb_invoked);
  CHECK(models_requests >= 2);
}
