#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/OpenAiCompatAdapter.hpp>

#include <glaze/glaze.hpp>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include <unistd.h>

#include "LoopbackHttpServer.hpp"

namespace {

using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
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
  return std::string{"/tmp/pike-adapter-test-"} +
         std::to_string(::getpid()) + "-" + std::string{name} + ".txt";
}

pike::ai::InferenceRequest SimpleRequest() {
  return pike::ai::InferenceRequest{
      .model = "gpt-4.1",
      .system = "You are pike.",
      .messages = {{pike::ai::MessageRole::kUser, "hi"}},
  };
}

std::vector<StreamEvent> Collect(pike::ai::OpenAiCompatAdapter& adapter,
                                 const pike::ai::InferenceRequest& request,
                                 pike::Error* terminal = nullptr) {
  std::vector<StreamEvent> events;
  const auto st = adapter.Stream(
      request, [&events](const StreamEvent& ev) { events.push_back(ev); });
  if (!st.has_value()) {
    if (terminal != nullptr) {
      *terminal = st.error();
    }
  }
  return events;
}

}  // namespace

TEST_CASE("OpenAiCompatAdapter: streams normalized events over the wire") {
  pike::EventLoop loop;
  std::string captured_request;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              captured_request = std::string{request};
                              return HttpResponseScript{
                                  .status = 200,
                                  .headers = {{"Content-Type", "text/event-stream"}},
                                  .chunks =
                                      {
                                          "data: "
                                          "{\"choices\":[{\"index\":0,\"delta\":{"
                                          "\"reasoning_content\":\"think\"},\"finish_reason\":null}"
                                          "]}\n"
                                          "\n",
                                          "data: "
                                          "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello\""
                                          "},\"finish_reason\":null}]}\n"
                                          "\n",
                                          "data: "
                                          "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
                                          "\"stop\"}]}\n"
                                          "\n",
                                          "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,"
                                          "\"completion_tokens\":5,\"total_tokens\":15}}\n"
                                          "\n",
                                          "data: [DONE]\n\n",
                                      },
                              };
                            }};
  REQUIRE(server.ok());

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1",
             .api_key = "sk-test",
             .session_affinity = "sess-print-1"});
  REQUIRE(created.has_value());

  const std::vector<StreamEvent> events = Collect(*created, SimpleRequest());
  REQUIRE(events.size() == 4);
  CHECK(std::get<ReasoningDelta>(events[0]).text == "think");
  CHECK(std::get<TextDelta>(events[1]).text == "Hello");
  CHECK(std::get<StreamFinished>(events[2]).reason == FinishReason::kStop);
  CHECK(std::get<Usage>(events[3]) ==
        Usage{.prompt_tokens = 10, .completion_tokens = 5, .total_tokens = 15});

  // The request is a well-formed OpenAI Chat Completions POST.
  CHECK(captured_request.find("POST /v1/chat/completions HTTP/1.1") !=
        std::string::npos);
  CHECK(captured_request.find("Authorization: Bearer sk-test") != std::string::npos);
  CHECK(captured_request.find("Accept: text/event-stream") != std::string::npos);

  const std::string body = captured_request.substr(captured_request.find("\r\n\r\n") + 4);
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

TEST_CASE("OpenAiCompatAdapter: maps unified thinking levels to reasoning_effort") {
  CHECK(pike::ai::OpenAiReasoningEffort(pike::ai::ThinkingLevel::kOff).empty());
  CHECK(pike::ai::OpenAiReasoningEffort(pike::ai::ThinkingLevel::kMinimal) ==
        "minimal");
  CHECK(pike::ai::OpenAiReasoningEffort(pike::ai::ThinkingLevel::kLow) == "low");
  CHECK(pike::ai::OpenAiReasoningEffort(pike::ai::ThinkingLevel::kMedium) ==
        "medium");
  CHECK(pike::ai::OpenAiReasoningEffort(pike::ai::ThinkingLevel::kHigh) ==
        "high");
  CHECK(pike::ai::OpenAiReasoningEffort(pike::ai::ThinkingLevel::kXHigh) ==
        "high");
  CHECK(pike::ai::OpenAiReasoningEffort(pike::ai::ThinkingLevel::kMax) ==
        "high");

  pike::EventLoop loop;
  std::string captured_request;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              captured_request = std::string{request};
                              return HttpResponseScript{
                                  .status = 200,
                                  .headers = {{"Content-Type", "text/event-stream"}},
                                  .chunks = {"data: {\"choices\":[{\"index\":0,"
                                             "\"delta\":{},\"finish_reason\":"
                                             "\"stop\"}]}\n\n"},
                              };
                            }};
  REQUIRE(server.ok());
  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  InferenceRequest request = SimpleRequest();
  request.thinking = pike::ai::ThinkingLevel::kXHigh;
  request.sampling.temperature = 0.7;
  request.sampling.max_tokens = 321;
  REQUIRE(Collect(*created, request).size() == 1);

  glz::generic parsed{};
  REQUIRE(!static_cast<bool>(
      glz::read_json(parsed,
                     captured_request.substr(captured_request.find("\r\n\r\n") + 4))));
  CHECK(parsed["reasoning_effort"].get_string() == "high");
  CHECK(parsed["temperature"].get_number() == 0.7);
  CHECK(parsed["max_tokens"].get_number() == 321.0);

  request.thinking = pike::ai::ThinkingLevel::kOff;
  captured_request.clear();
  REQUIRE(Collect(*created, request).size() == 1);
  glz::generic parsed_without_thinking{};
  REQUIRE(!static_cast<bool>(
      glz::read_json(parsed_without_thinking,
                     captured_request.substr(captured_request.find("\r\n\r\n") + 4))));
  CHECK(!parsed_without_thinking.contains("reasoning_effort"));
  CHECK(parsed_without_thinking["temperature"].get_number() == 0.7);
  CHECK(parsed_without_thinking["max_tokens"].get_number() == 321.0);
}

TEST_CASE("OpenAiCompatAdapter: reassembles indexed tool-call argument fragments") {
  pike::EventLoop loop;
  LoopbackHttpServer server{loop, [](std::string_view) {
                              return HttpResponseScript{
                                  .status = 200,
                                  .headers = {{"Content-Type", "text/event-stream"}},
                                  .chunks =
                                      {
                                          "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":"
                                          "[{\"index\":0,\"id\":\"call_abc\",\"type\":\"function\","
                                          "\"function\":{\"name\":\"read\",\"arguments\":\"\"}}]}"
                                          ",\"finish_reason\":null}]}\n\n",
                                          "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":"
                                          "[{\"index\":0,\"function\":{\"arguments\":\"{\\\"path\\\":\"}}"
                                          "]},\"finish_reason\":null}]}\n\n",
                                          "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":"
                                          "[{\"index\":0,\"function\":{\"arguments\":\"\\\"a\\\"}\"}}]}"
                                          ",\"finish_reason\":null}]}\n\n",
                                          "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                                          "\"finish_reason\":\"tool_calls\"}]}\n\n",
                                      },
                              };
                            }};
  REQUIRE(server.ok());

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  pike::Error terminal;
  const std::vector<StreamEvent> events = Collect(*created, SimpleRequest(), &terminal);
  if (terminal.code != pike::ErrorCode::kUnknown) {
    MESSAGE("terminal: ", pike::FormatError(terminal));
  }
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

TEST_CASE("OpenAiCompatAdapter: serializes tool schemas, assistant calls, ids, and tool results") {
  pike::EventLoop loop;
  std::string captured_request;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              captured_request = std::string{request};
                              return HttpResponseScript{
                                  .status = 200,
                                  .headers = {{"Content-Type", "text/event-stream"}},
                                  .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{},"
                                             "\"finish_reason\":\"stop\"}]}\n\n"},
                              };
                            }};
  REQUIRE(server.ok());

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  const pike::ai::InferenceRequest request{
      .model = "gpt-4.1",
      .system = "You are pike.",
      .messages =
          {
              pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                     .content = "read a.txt"},
              pike::ai::ModelMessage{
                  .role = pike::ai::MessageRole::kAssistant,
                  .content = "Reading.",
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
  REQUIRE(Collect(*created, request).size() == 1);

  const std::string body = captured_request.substr(captured_request.find("\r\n\r\n") + 4);
  glz::generic parsed{};
  REQUIRE(!static_cast<bool>(glz::read_json(parsed, body)));

  const auto& tools = parsed["tools"].get_array();
  REQUIRE(tools.size() == 1);
  CHECK(tools[0]["type"].get_string() == "function");
  CHECK(tools[0]["function"]["name"].get_string() == "read");
  CHECK(tools[0]["function"]["description"].get_string() ==
        "Read a workspace file.");
  const auto& parameters = tools[0]["function"]["parameters"];
  CHECK(parameters["type"].get_string() == "object");
  CHECK(parameters["required"].get_array()[0].get_string() == "path");
  CHECK(parameters["additionalProperties"].get_boolean() == false);

  const auto& messages = parsed["messages"].get_array();
  REQUIRE(messages.size() == 4);
  CHECK(messages[0]["role"].get_string() == "system");
  CHECK(messages[1]["role"].get_string() == "user");

  CHECK(messages[2]["role"].get_string() == "assistant");
  CHECK(messages[2]["content"].get_string() == "Reading.");
  const auto& calls = messages[2]["tool_calls"].get_array();
  REQUIRE(calls.size() == 1);
  CHECK(calls[0]["id"].get_string() == "call_read");
  CHECK(calls[0]["type"].get_string() == "function");
  CHECK(calls[0]["function"]["name"].get_string() == "read");
  CHECK(calls[0]["function"]["arguments"].get_string() ==
        R"({"path":"a.txt"})");

  CHECK(messages[3]["role"].get_string() == "tool");
  CHECK(messages[3]["tool_call_id"].get_string() == "call_read");
  CHECK(messages[3]["content"].get_string() == "alpha\n");
}

TEST_CASE("OpenAiCompatAdapter: assistant tool calls without text omit content") {
  pike::EventLoop loop;
  std::string captured_request;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              captured_request = std::string{request};
                              return HttpResponseScript{
                                  .status = 200,
                                  .headers = {{"Content-Type", "text/event-stream"}},
                                  .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{},"
                                             "\"finish_reason\":\"stop\"}]}\n\n"},
                              };
                            }};
  REQUIRE(server.ok());

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  const pike::ai::InferenceRequest request{
      .model = "gpt-4.1",
      .messages =
          {
              pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                     .content = "read a.txt"},
              pike::ai::ModelMessage{
                  .role = pike::ai::MessageRole::kAssistant,
                  .tool_calls = {pike::ai::ToolCallRef{
                      .id = "call_read",
                      .name = "read",
                      .arguments = R"({"path":"a.txt"})",
                  }}},
              pike::ai::ModelMessage{.role = pike::ai::MessageRole::kTool,
                                     .content = "alpha\n",
                                     .tool_call_id = "call_read"},
          },
  };
  REQUIRE(Collect(*created, request).size() == 1);

  const std::string body = captured_request.substr(captured_request.find("\r\n\r\n") + 4);
  glz::generic parsed{};
  REQUIRE(!static_cast<bool>(glz::read_json(parsed, body)));

  const auto& messages = parsed["messages"].get_array();
  REQUIRE(messages.size() == 3);

  CHECK(messages[1]["role"].get_string() == "assistant");
  const auto& assistant = messages[1].get_object();
  CHECK(assistant.find("content") == assistant.end());
  const auto& calls = messages[1]["tool_calls"].get_array();
  REQUIRE(calls.size() == 1);
  CHECK(calls[0]["function"]["name"].get_string() == "read");

  // Tool results still carry their content verbatim.
  CHECK(messages[2]["content"].get_string() == "alpha\n");
}

TEST_CASE("OpenAiCompatAdapter: router endpoints attach the stable Session Affinity header") {
  pike::EventLoop loop;
  std::vector<std::string> captured_requests;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              captured_requests.emplace_back(request);
                              return HttpResponseScript{
                                  .status = 200,
                                  .headers = {{"Content-Type", "text/event-stream"}},
                                  .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{},"
                                             "\"finish_reason\":\"stop\"}]}\n\n"},
                              };
                            }};
  REQUIRE(server.ok());

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1",
             .router = true,
             .session_affinity = "session-42"});
  REQUIRE(created.has_value());

  REQUIRE(Collect(*created, SimpleRequest()).size() == 1);
  REQUIRE(Collect(*created, SimpleRequest()).size() == 1);
  REQUIRE(captured_requests.size() == 2);
  for (const auto& request : captured_requests) {
    CHECK(request.find("X-Magpie-Session: session-42") != std::string::npos);
  }

  SUBCASE("direct endpoints never attach the affinity header") {
    auto direct = pike::ai::OpenAiCompatAdapter::Create(
        loop, {.base_url = server.BaseUrl() + "/v1",
               .router = false,
               .session_affinity = "session-42"});
    REQUIRE(direct.has_value());
    const std::size_t before = captured_requests.size();
    REQUIRE(Collect(*direct, SimpleRequest()).size() == 1);
    REQUIRE(captured_requests.size() == before + 1);
    CHECK(captured_requests.back().find("X-Magpie-Session") == std::string::npos);
  }

  SUBCASE("the active session identity can replace affinity after resume/fork") {
    created->SetSessionAffinity("session-resumed-77");
    REQUIRE(Collect(*created, SimpleRequest()).size() == 1);
    CHECK(captured_requests.back().find(
              "X-Magpie-Session: session-resumed-77") != std::string::npos);
    CHECK(captured_requests.back().find("session-42") == std::string::npos);
  }
}

TEST_CASE("OpenAiCompatAdapter: CancelActive releases an in-flight transport") {
  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view) {
        return HttpResponseScript{.status = 200, .hang = true};
      }};
  REQUIRE(server.ok());

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  bool cancelled = false;
  static_cast<void>(
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{25}, [&] {
        cancelled = created->CancelActive();
      }));

  pike::Error terminal;
  const std::vector<StreamEvent> events =
      Collect(*created, SimpleRequest(), &terminal);
  CHECK(events.empty());
  CHECK(cancelled);
  CHECK(terminal.code == pike::ErrorCode::kCancelled);
}

TEST_CASE("OpenAiCompatAdapter: HTTP error statuses map to typed failure kinds") {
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
          .body = R"({"error":{"message":"bad key","type":"invalid_request_error","code":"invalid_api_key"}})",
          .code = pike::ErrorCode::kAuthError,
          .retry_after_ms = 0,
      },
      {
          .name = "429 rate limited with Retry-After",
          .status = 429,
          .headers = {{"Content-Type", "application/json"}, {"Retry-After", "3"}},
          .body = R"({"error":{"message":"slow down","type":"requests","code":"rate_limit_exceeded"}})",
          .code = pike::ErrorCode::kRateLimited,
          .retry_after_ms = 3000,
      },
      {
          .name = "400 context overflow",
          .status = 400,
          .headers = {{"Content-Type", "application/json"}},
          .body = R"({"error":{"message":"prompt too long","type":"invalid_request_error","code":"context_length_exceeded"}})",
          .code = pike::ErrorCode::kContextLengthExceeded,
          .retry_after_ms = 0,
      },
      {
          .name = "500 upstream failure",
          .status = 500,
          .headers = {{"Content-Type", "application/json"}},
          .body = R"({"error":{"message":"boom","type":"server_error","code":"internal_error"}})",
          .code = pike::ErrorCode::kUpstreamServerError,
          .retry_after_ms = 0,
      },
      {
          .name = "503 with Retry-After",
          .status = 503,
          .headers = {{"Content-Type", "application/json"}, {"Retry-After", "1"}},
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

    auto created = pike::ai::OpenAiCompatAdapter::Create(
        loop, {.base_url = server.BaseUrl() + "/v1"});
    REQUIRE(created.has_value());

    pike::Error terminal;
    const std::vector<StreamEvent> events = Collect(*created, SimpleRequest(), &terminal);
    CHECK(events.empty());
    CHECK(terminal.code == c.code);
    CHECK(terminal.sys_or_http_code == c.status);
    CHECK(terminal.retry_after_ms == c.retry_after_ms);
  }
}

TEST_CASE("OpenAiCompatAdapter: mid-stream error keeps partial output") {
  pike::EventLoop loop;
  LoopbackHttpServer server{loop, [](std::string_view) {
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

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());

  pike::Error terminal;
  const std::vector<StreamEvent> events = Collect(*created, SimpleRequest(), &terminal);
  REQUIRE(events.size() == 1);
  CHECK(std::get<TextDelta>(events[0]).text == "partial");
  CHECK(terminal.code == pike::ErrorCode::kRateLimited);
  CHECK(terminal.partial_output_emitted);
}

TEST_CASE("OpenAiCompatAdapter: PIKE_TRACE records a replayable live exchange") {
  const std::string trace_path = MakeTempPath("trace");
  std::remove(trace_path.c_str());
  EnvGuard trace_guard("PIKE_TRACE", trace_path);

  std::vector<StreamEvent> live_events;
  {
    pike::EventLoop loop;
    LoopbackHttpServer server{loop, [](std::string_view) {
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

    auto created = pike::ai::OpenAiCompatAdapter::Create(
        loop, {.base_url = server.BaseUrl() + "/v1", .api_key = "sk-secret"});
    REQUIRE(created.has_value());
    live_events = Collect(*created, SimpleRequest());
    REQUIRE(created->Tracing());
  }

  // The recorded trace replays byte-identical events through the Mock
  // Adapter, and credentials never land in the trace file.
  std::ifstream trace_file(trace_path);
  REQUIRE(trace_file.good());
  const std::string trace_text{std::istreambuf_iterator<char>(trace_file),
                               std::istreambuf_iterator<char>()};
  CHECK(trace_text.find("sk-secret") == std::string::npos);

  pike::ai::MockAdapter mock{pike::ai::MockScript{.sse_replay = trace_text}};
  std::vector<StreamEvent> replayed_events;
  const auto st = mock.Stream(SimpleRequest(),
                              [&replayed_events](const StreamEvent& ev) {
                                replayed_events.push_back(ev);
                              });
  REQUIRE(st.has_value());
  CHECK(replayed_events == live_events);
  std::remove(trace_path.c_str());
}
