#include <doctest/doctest.h>

#include <pike/ai/MagpieGateway.hpp>
#include <pike/ai/MockAdapter.hpp>

#include <glaze/glaze.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <variant>
#include <vector>

#include "AsyncTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"

namespace {

using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::MagpieCatalog;
using pike::ai::MagpieGateway;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingLevel;
using pike::ai::ToolCall;
using pike::ai::ToolCallDelta;
using pike::ai::Usage;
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
    CHECK(catalog->models[0].max_output == 8192);
    CHECK(catalog->models[0].thinking.max_level == ThinkingLevel::kHigh);
    CHECK(catalog->base_url == server.BaseUrl() + "/v1");
    REQUIRE(requests.size() == 2);
    CHECK(requests[1].find("GET /v1/models ") != std::string::npos);
    CHECK(requests[1].find("Bearer magpie-test") != std::string::npos);
  }

  // Discovery now rides on HttpClient and participates in PIKE_TRACE (with the
  // gateway key redacted).
  std::ifstream hello_trace(trace_path);
  REQUIRE(hello_trace.good());
  const std::string hello_content{std::istreambuf_iterator<char>(hello_trace),
                                  {}};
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
                  .context_window = 2000,
                  .thinking = {.max_level = ThinkingLevel::kLow}}},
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
  CHECK(std::get<Usage>(events[3]) ==
        Usage{.prompt_tokens = 10, .completion_tokens = 5, .total_tokens = 15});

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
  CHECK(parsed["reasoning_effort"].get_string() == "high");
  CHECK(parsed["temperature"].get_number() == 0.7);
  CHECK(parsed["max_tokens"].get_number() == 321.0);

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
              pike::ai::ModelMessage{.role = pike::ai::MessageRole::kAssistant,
                                     .blocks = {pike::ai::ThinkingBlock{
                                         .thinking = "Need the file."}},
                                     .tool_calls = {pike::ai::ToolCallRef{
                                         .id = "call_read",
                                         .name = "read",
                                         .arguments = R"({"path":"a.txt"})",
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
  const std::string trace_text{std::istreambuf_iterator<char>(trace_file), {}};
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
