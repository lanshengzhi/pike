#include <doctest/doctest.h>

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"

#include <glaze/glaze.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "LoopbackHttpServer.hpp"

namespace {

using pike::ai::AnthropicAdapter;
using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockStreamFormat;
using pike::ai::ModelMessage;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextBlock;
using pike::ai::TextDelta;
using pike::ai::ThinkingSignature;
using pike::ai::ThinkingBlock;
using pike::ai::ToolCallDelta;
using pike::ai::ToolCall;
using pike::ai::ToolUseBlock;
using pike::ai::Usage;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

struct EnvGuard {
  explicit EnvGuard(const char* key) : key_(key) {
    const char* v = std::getenv(key_);
    if (v != nullptr) {
      saved_ = v;
      had_ = true;
    }
    unsetenv(key_);
  }
  ~EnvGuard() {
    if (had_) {
      setenv(key_, saved_.c_str(), 1);
    } else {
      unsetenv(key_);
    }
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;
  const char* key_;
  bool had_{false};
  std::string saved_{};
};

pike::Result<std::string> ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError, "open failed: " + path);
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  const bool read_error = std::ferror(f) != 0;
  std::fclose(f);
  if (read_error) {
    return pike::Fail(pike::ErrorCode::kIoError, "read failed: " + path);
  }
  return content;
}

pike::Result<std::string> ReadFixture(const std::string& name) {
  return ReadFile(std::string{PIKE_TEST_FIXTURE_DIR} + "/" + name);
}

std::vector<StreamEvent> ExpectedFixtureEvents() {
  return {
      Usage{.prompt_tokens = 25, .completion_tokens = 1, .total_tokens = 26},
      ReasoningDelta{.text = "Let me "},
      ReasoningDelta{.text = "check the weather."},
      ThinkingSignature{.signature = "SigMock123"},
      TextDelta{.text = "I'll check "},
      TextDelta{.text = "the weather."},
      ToolCallDelta{.index = 2, .id = "toolu_01Mock", .name = "get_weather"},
      ToolCallDelta{.index = 2, .arguments_fragment = "{\"city\":"},
      ToolCallDelta{.index = 2, .arguments_fragment = "\"Paris\"}"},
      ToolCallDelta{.index = 3, .id = "toolu_02Mock", .name = "get_time"},
      ToolCallDelta{.index = 3, .arguments_fragment = "{\"tz\":"},
      ToolCallDelta{.index = 3, .arguments_fragment = "\"UTC\"}"},
      ToolCall{.index = 2, .id = "toolu_01Mock", .name = "get_weather", .arguments = "{\"city\":\"Paris\"}"},
      ToolCall{.index = 3, .id = "toolu_02Mock", .name = "get_time", .arguments = "{\"tz\":\"UTC\"}"},
      StreamFinished{.reason = FinishReason::kToolCalls},
      Usage{.prompt_tokens = 25, .completion_tokens = 89, .total_tokens = 114},
  };
}

InferenceRequest MakeRequest() {
  InferenceRequest request;
  request.model = "claude-mock-1";
  request.system = "You are pike.";
  request.messages = {
      ModelMessage{.role = MessageRole::kUser, .content = "Weather in Paris?"},
  };
  return request;
}

// Independent read-back shapes mirroring the Anthropic Messages API request
// structure (per API docs, not the serializer's internals).
struct ReadBlock {
  std::optional<std::string> type{};
  std::optional<std::string> text{};
  std::optional<std::string> thinking{};
  std::optional<std::string> signature{};
  std::optional<std::string> id{};
  std::optional<std::string> name{};
  std::optional<std::string> tool_use_id{};
  std::optional<std::string> content{};
  std::optional<glz::generic> input{};
};

struct ReadMessage {
  std::string role{};
  // Exactly one of these is engaged: string content or block array.
  std::optional<std::string> text_content{};
  std::optional<std::vector<ReadBlock>> blocks{};
};

struct ReadThinking {
  std::optional<std::string> type{};
  std::optional<std::int64_t> budget_tokens{};
};

struct ReadRequest {
  std::string model{};
  std::int64_t max_tokens{0};
  std::optional<std::string> system{};
  std::optional<double> temperature{};
  std::optional<ReadThinking> thinking{};
  bool stream{false};
  std::vector<ReadMessage> messages{};
};

// glaze reads a string-or-array content field into this helper shape via a
// custom two-field parse: content is inspected as raw JSON first.
pike::Result<ReadRequest> ParsePayload(const std::string& payload) {
  // Parse once into generic, then map manually: glaze's variant read would
  // let a serializer bug (string vs array) hide.
  glz::generic doc;
  constexpr auto kOpts = glz::opts{.error_on_unknown_keys = false};
  if (const auto ec = glz::read<kOpts>(doc, payload); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "payload is not valid JSON: " +
                          glz::format_error(ec, payload));
  }
  if (!doc.is_object()) {
    return pike::Fail(pike::ErrorCode::kParseError, "payload is not a JSON object");
  }

  ReadRequest out;
  const auto& obj = doc.get_object();
  const auto str = [&obj](const char* key) -> std::optional<std::string> {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->second.is_string()) {
      return std::nullopt;
    }
    return it->second.template as<std::string>();
  };

  out.model = str("model").value_or("");
  if (const auto it = obj.find("max_tokens"); it != obj.end() && it->second.is_number()) {
    out.max_tokens = static_cast<std::int64_t>(it->second.template as<double>());
  }
  out.system = str("system");
  if (const auto it = obj.find("temperature"); it != obj.end() && it->second.is_number()) {
    out.temperature = it->second.template as<double>();
  }
  if (const auto it = obj.find("stream"); it != obj.end() && it->second.is_boolean()) {
    out.stream = it->second.template get<bool>();
  }
  if (const auto it = obj.find("thinking");
      it != obj.end() && it->second.is_object()) {
    ReadThinking thinking;
    const auto& thinking_obj = it->second.get_object();
    if (const auto type_it = thinking_obj.find("type");
        type_it != thinking_obj.end() && type_it->second.is_string()) {
      thinking.type = type_it->second.template as<std::string>();
    }
    if (const auto budget_it = thinking_obj.find("budget_tokens");
        budget_it != thinking_obj.end() && budget_it->second.is_number()) {
      thinking.budget_tokens = static_cast<std::int64_t>(
          budget_it->second.template as<double>());
    }
    out.thinking = std::move(thinking);
  }

  const auto messages_it = obj.find("messages");
  if (messages_it == obj.end() || !messages_it->second.is_array()) {
    return pike::Fail(pike::ErrorCode::kParseError, "payload has no messages array");
  }
  for (const auto& message : messages_it->second.get_array()) {
    if (!message.is_object()) {
      return pike::Fail(pike::ErrorCode::kParseError, "message is not an object");
    }
    ReadMessage read;
    const auto& msg_obj = message.get_object();
    if (const auto it = msg_obj.find("role"); it != msg_obj.end() && it->second.is_string()) {
      read.role = it->second.template as<std::string>();
    }
    const auto content_it = msg_obj.find("content");
    if (content_it == msg_obj.end()) {
      return pike::Fail(pike::ErrorCode::kParseError, "message has no content");
    }
    if (content_it->second.is_string()) {
      read.text_content = content_it->second.template as<std::string>();
    } else if (content_it->second.is_array()) {
      read.blocks.emplace();
      for (const auto& block : content_it->second.get_array()) {
        if (!block.is_object()) {
          return pike::Fail(pike::ErrorCode::kParseError,
                            "content block is not an object");
        }
        ReadBlock read_block;
        const auto& block_obj = block.get_object();
        const auto field = [&block_obj](const char* key) -> std::optional<std::string> {
          const auto it = block_obj.find(key);
          if (it == block_obj.end() || !it->second.is_string()) {
            return std::nullopt;
          }
          return it->second.template as<std::string>();
        };
        read_block.type = field("type");
        read_block.text = field("text");
        read_block.thinking = field("thinking");
        read_block.signature = field("signature");
        read_block.id = field("id");
        read_block.name = field("name");
        read_block.tool_use_id = field("tool_use_id");
        read_block.content = field("content");
        if (const auto it = block_obj.find("input"); it != block_obj.end()) {
          read_block.input = it->second;  // Must be a real embedded value.
        }
        read.blocks->push_back(std::move(read_block));
      }
    } else {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "message content is neither string nor array");
    }
    out.messages.push_back(std::move(read));
  }
  return out;
}

}  // namespace

TEST_CASE("SerializeAnthropicRequest: tool results and multi-block assistant "
          "histories serialize into a valid Messages API payload") {
  InferenceRequest request;
  request.model = "claude-mock-1";
  request.system = "You are pike.";
  request.sampling.temperature = 0.5;
  request.sampling.max_tokens = 1024;
  request.messages = {
      ModelMessage{.role = MessageRole::kAssistant,
                   .blocks = {TextBlock{.text = "Let me check."},
                              ToolUseBlock{.id = "toolu_01Mock",
                                           .name = "get_weather",
                                           .input_json = R"({"city":"Paris"})"}}},
      ModelMessage{.role = MessageRole::kTool,
                   .content = "Sunny, 21C",
                   .tool_use_id = "toolu_01Mock"},
      ModelMessage{.role = MessageRole::kUser, .content = "Thanks!"},
  };

  const auto payload = pike::ai::SerializeAnthropicRequest(request);
  REQUIRE(payload.has_value());

  const auto parsed = ParsePayload(*payload);
  REQUIRE(parsed.has_value());
  CHECK(parsed->model == "claude-mock-1");
  CHECK(parsed->max_tokens == 1024);
  REQUIRE(parsed->system.has_value());
  CHECK(*parsed->system == "You are pike.");
  REQUIRE(parsed->temperature.has_value());
  CHECK(*parsed->temperature == 0.5);
  CHECK(parsed->stream);
  REQUIRE(parsed->messages.size() == 3);

  const ReadMessage& assistant = parsed->messages[0];
  CHECK(assistant.role == "assistant");
  REQUIRE(assistant.blocks.has_value());
  REQUIRE(assistant.blocks->size() == 2);
  CHECK((*assistant.blocks)[0].type == std::optional<std::string>{"text"});
  CHECK((*assistant.blocks)[0].text == std::optional<std::string>{"Let me check."});
  CHECK((*assistant.blocks)[1].type == std::optional<std::string>{"tool_use"});
  CHECK((*assistant.blocks)[1].id == std::optional<std::string>{"toolu_01Mock"});
  CHECK((*assistant.blocks)[1].name == std::optional<std::string>{"get_weather"});
  REQUIRE((*assistant.blocks)[1].input.has_value());
  CHECK((*assistant.blocks)[1].input->is_object());
  const auto input_text = (*assistant.blocks)[1].input->dump();
  REQUIRE(input_text.has_value());
  CHECK(*input_text == R"({"city":"Paris"})");

  const ReadMessage& tool_result = parsed->messages[1];
  CHECK(tool_result.role == "user");
  REQUIRE(tool_result.blocks.has_value());
  REQUIRE(tool_result.blocks->size() == 1);
  CHECK((*tool_result.blocks)[0].type == std::optional<std::string>{"tool_result"});
  CHECK((*tool_result.blocks)[0].tool_use_id ==
        std::optional<std::string>{"toolu_01Mock"});
  CHECK((*tool_result.blocks)[0].content == std::optional<std::string>{"Sunny, 21C"});

  const ReadMessage& user = parsed->messages[2];
  CHECK(user.role == "user");
  REQUIRE(user.text_content.has_value());
  CHECK(*user.text_content == "Thanks!");
}

TEST_CASE("SerializeAnthropicRequest: plain-text histories and defaults") {
  InferenceRequest request;
  request.model = "claude-mock-1";
  request.messages = {
      ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
      ModelMessage{.role = MessageRole::kAssistant, .content = "Hello!"},
  };

  const auto payload = pike::ai::SerializeAnthropicRequest(request);
  REQUIRE(payload.has_value());

  const auto parsed = ParsePayload(*payload);
  REQUIRE(parsed.has_value());
  CHECK(parsed->max_tokens == pike::ai::kDefaultMaxTokens);
  CHECK(!parsed->system.has_value());
  CHECK(!parsed->temperature.has_value());
  CHECK(parsed->stream);
  REQUIRE(parsed->messages.size() == 2);
  CHECK(parsed->messages[0].role == "user");
  REQUIRE(parsed->messages[0].text_content.has_value());
  CHECK(*parsed->messages[0].text_content == "Hi");
  CHECK(parsed->messages[1].role == "assistant");
  REQUIRE(parsed->messages[1].text_content.has_value());
  CHECK(*parsed->messages[1].text_content == "Hello!");
}

TEST_CASE("SerializeAnthropicRequest: thinking levels map to valid budgets") {
  SUBCASE("a medium request raises the default max_tokens above its budget") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
    };
    request.sampling.temperature = 0.2;
    request.thinking = pike::ai::ThinkingLevel::kMedium;

    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(payload.has_value());
    const auto parsed = ParsePayload(*payload);
    REQUIRE(parsed.has_value());
    CHECK(parsed->thinking.has_value());
    CHECK(parsed->thinking->type == std::optional<std::string>{"enabled"});
    CHECK(parsed->thinking->budget_tokens == std::optional<std::int64_t>{4096});
    CHECK(parsed->max_tokens > 4096);
    // Anthropic requires temperature=1 with thinking; the field is omitted
    // rather than sending an invalid combination.
    CHECK(!parsed->temperature.has_value());
  }

  SUBCASE("an explicit max_tokens is preserved and the budget shrinks") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
    };
    request.sampling.max_tokens = 4096;
    request.thinking = pike::ai::ThinkingLevel::kHigh;

    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(payload.has_value());
    const auto parsed = ParsePayload(*payload);
    REQUIRE(parsed.has_value());
    CHECK(parsed->max_tokens == 4096);
    CHECK(parsed->thinking.has_value());
    CHECK(parsed->thinking->budget_tokens ==
          std::optional<std::int64_t>{4095});
  }

  SUBCASE("thinking is dropped when max_tokens cannot exceed a valid budget") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
    };
    request.sampling.max_tokens = 1024;
    request.sampling.temperature = 0.3;
    request.thinking = pike::ai::ThinkingLevel::kHigh;

    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(payload.has_value());
    const auto parsed = ParsePayload(*payload);
    REQUIRE(parsed.has_value());
    CHECK(parsed->max_tokens == 1024);
    CHECK(!parsed->thinking.has_value());
    CHECK(parsed->temperature == std::optional<double>{0.3});
  }
}

TEST_CASE("SerializeAnthropicRequest: thinking blocks carry their signature") {
  InferenceRequest request;
  request.model = "claude-mock-1";
  request.messages = {
      ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
      ModelMessage{.role = MessageRole::kAssistant,
                   .blocks = {ThinkingBlock{.thinking = "hmm",
                                            .signature = "sig123"},
                              TextBlock{.text = "Answer: 42"}}},
  };

  const auto payload = pike::ai::SerializeAnthropicRequest(request);
  REQUIRE(payload.has_value());
  const auto parsed = ParsePayload(*payload);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->messages.size() == 2);
  const ReadMessage& assistant = parsed->messages[1];
  REQUIRE(assistant.blocks.has_value());
  REQUIRE(assistant.blocks->size() == 2);
  CHECK((*assistant.blocks)[0].type == std::optional<std::string>{"thinking"});
  CHECK((*assistant.blocks)[0].thinking == std::optional<std::string>{"hmm"});
  CHECK((*assistant.blocks)[0].signature == std::optional<std::string>{"sig123"});
  CHECK((*assistant.blocks)[1].type == std::optional<std::string>{"text"});
}

TEST_CASE("SerializeAnthropicRequest: replay drops thinking blocks without a signature") {
  SUBCASE("signature-less thinking is omitted while other blocks survive") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
        ModelMessage{.role = MessageRole::kAssistant,
                     .blocks = {ThinkingBlock{.thinking = "unsigned reasoning"},
                                TextBlock{.text = "Answer: 42"}}},
    };

    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(payload.has_value());
    const auto parsed = ParsePayload(*payload);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->messages.size() == 2);
    const ReadMessage& assistant = parsed->messages[1];
    REQUIRE(assistant.blocks.has_value());
    REQUIRE(assistant.blocks->size() == 1);
    CHECK((*assistant.blocks)[0].type == std::optional<std::string>{"text"});
    CHECK((*assistant.blocks)[0].text ==
          std::optional<std::string>{"Answer: 42"});
    CHECK((*assistant.blocks)[0].signature == std::nullopt);
  }

  SUBCASE("signed thinking still round-trips verbatim") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
        ModelMessage{.role = MessageRole::kAssistant,
                     .blocks = {ThinkingBlock{.thinking = "signed reasoning",
                                              .signature = "sig-abc"},
                                TextBlock{.text = "Answer: 42"}}},
    };

    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(payload.has_value());
    const auto parsed = ParsePayload(*payload);
    REQUIRE(parsed.has_value());
    const ReadMessage& assistant = parsed->messages[1];
    REQUIRE(assistant.blocks.has_value());
    REQUIRE(assistant.blocks->size() == 2);
    CHECK((*assistant.blocks)[0].type ==
          std::optional<std::string>{"thinking"});
    CHECK((*assistant.blocks)[0].thinking ==
          std::optional<std::string>{"signed reasoning"});
    CHECK((*assistant.blocks)[0].signature ==
          std::optional<std::string>{"sig-abc"});
  }

  SUBCASE("an assistant message left with only unsigned thinking fails typed") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {
        ModelMessage{.role = MessageRole::kAssistant,
                     .blocks = {ThinkingBlock{.thinking = "unsigned"}}},
    };

    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(!payload.has_value());
    CHECK(payload.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(payload.error().message.find("without signatures") !=
          std::string::npos);
  }
}

TEST_CASE("SerializeAnthropicRequest: kSystem messages fold into the system string") {
  InferenceRequest request;
  request.model = "claude-mock-1";
  request.system = "You are pike.";
  request.messages = {
      ModelMessage{.role = MessageRole::kSystem, .content = "Extra rules."},
      ModelMessage{.role = MessageRole::kUser, .content = "Hi"},
  };

  const auto payload = pike::ai::SerializeAnthropicRequest(request);
  REQUIRE(payload.has_value());
  const auto parsed = ParsePayload(*payload);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->system.has_value());
  CHECK(*parsed->system == "You are pike.\n\nExtra rules.");
  REQUIRE(parsed->messages.size() == 1);
}

TEST_CASE("SerializeAnthropicRequest: invalid requests fail with kInvalidArgument") {
  SUBCASE("empty model") {
    InferenceRequest request;
    request.messages = {ModelMessage{.role = MessageRole::kUser, .content = "Hi"}};
    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(!payload.has_value());
    CHECK(payload.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("tool message without tool_use_id") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {ModelMessage{.role = MessageRole::kTool, .content = "result"}};
    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(!payload.has_value());
    CHECK(payload.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("blocks on a non-assistant role") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {ModelMessage{.role = MessageRole::kUser,
                                     .blocks = {TextBlock{.text = "nope"}}}};
    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(!payload.has_value());
    CHECK(payload.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("tool_use input is not a JSON object") {
    InferenceRequest request;
    request.model = "claude-mock-1";
    request.messages = {ModelMessage{.role = MessageRole::kAssistant,
                                     .blocks = {ToolUseBlock{.id = "toolu_1",
                                                             .name = "get_weather",
                                                             .input_json = "not json"}}}};
    const auto payload = pike::ai::SerializeAnthropicRequest(request);
    REQUIRE(!payload.has_value());
    CHECK(payload.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE("AnthropicAdapter: live SSE stream normalizes through HttpTransport") {
  const auto fixture = ReadFixture("mock_anthropic_tools.sse");
  REQUIRE(fixture.has_value());

  pike::EventLoop loop;
  std::string request_seen;
  // Split the response into irregular chunks so the live parse is genuinely
  // incremental (chunk boundaries never align with SSE events).
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        request_seen.assign(request.data(), request.size());
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {fixture->substr(0, 37), fixture->substr(37, 112),
                         fixture->substr(149, 61), fixture->substr(210)};
        script.chunk_delays_ms = {0, 10, 10, 10};
        return script;
      }};
  REQUIRE(server.ok());

  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  AnthropicAdapter::Config config;
  config.api_key = "test-key";
  config.base_url = server.BaseUrl();
  AnthropicAdapter adapter{loop, *transport, std::move(config)};

  std::vector<StreamEvent> events;
  const auto st = adapter.Stream(MakeRequest(), [&events](const StreamEvent& ev) {
    events.push_back(ev);
  });

  REQUIRE(st.has_value());
  const std::vector<StreamEvent> expected = ExpectedFixtureEvents();
  REQUIRE(events.size() == expected.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == expected[i]);
  }

  // The wire carried a well-formed Anthropic request.
  CHECK(request_seen.starts_with("POST /v1/messages HTTP/1.1\r\n"));
  CHECK(request_seen.find("x-api-key: test-key\r\n") != std::string::npos);
  CHECK(request_seen.find("anthropic-version: 2023-06-01\r\n") != std::string::npos);
  CHECK(request_seen.find("content-type: application/json\r\n") != std::string::npos);
  const auto body_at = request_seen.find("\r\n\r\n");
  REQUIRE(body_at != std::string::npos);
  const std::string body = request_seen.substr(body_at + 4);
  const auto parsed = ParsePayload(body);
  REQUIRE(parsed.has_value());
  CHECK(parsed->model == "claude-mock-1");
  CHECK(parsed->stream);
  REQUIRE(parsed->messages.size() == 1);
  CHECK(parsed->messages[0].role == "user");
}

TEST_CASE("AnthropicAdapter: CancelActive releases an in-flight transport") {
  pike::EventLoop loop;
  LoopbackHttpServer server{
      loop, [](std::string_view) {
        return HttpResponseScript{.status = 200, .hang = true};
      }};
  REQUIRE(server.ok());

  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  AnthropicAdapter::Config config;
  config.api_key = "test-key";
  config.base_url = server.BaseUrl();
  AnthropicAdapter adapter{loop, *transport, std::move(config)};

  bool cancelled = false;
  static_cast<void>(
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{25}, [&] {
        cancelled = adapter.CancelActive();
      }));

  std::vector<StreamEvent> events;
  const auto st = adapter.Stream(MakeRequest(), [&events](const StreamEvent& ev) {
    events.push_back(ev);
  });
  CHECK(events.empty());
  CHECK(cancelled);
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kCancelled);
}

TEST_CASE("AnthropicAdapter: PIKE_TRACE live recording replays through MockAdapter identically") {
  EnvGuard trace_guard("PIKE_TRACE");
  const std::string path =
      "/tmp/pike_trace_" + std::to_string(getpid()) + "_anthropic.sse";
  setenv("PIKE_TRACE", path.c_str(), 1);

  const auto fixture = ReadFixture("mock_anthropic_tools.sse");
  REQUIRE(fixture.has_value());

  pike::EventLoop loop;
  LoopbackHttpServer server{
      loop, [&](std::string_view) {
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {fixture->substr(0, 80), fixture->substr(80)};
        script.chunk_delays_ms = {0, 10};
        return script;
      }};
  REQUIRE(server.ok());

  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  REQUIRE(transport->Tracing());
  AnthropicAdapter::Config config;
  config.api_key = "test-key";
  config.base_url = server.BaseUrl();
  AnthropicAdapter adapter{loop, *transport, std::move(config)};

  std::vector<StreamEvent> live_events;
  const auto st = adapter.Stream(MakeRequest(), [&live_events](const StreamEvent& ev) {
    live_events.push_back(ev);
  });
  REQUIRE(st.has_value());
  REQUIRE(!live_events.empty());

  const auto trace = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(trace.has_value());
  CHECK(trace->find("test-key") == std::string::npos);
  CHECK(trace->find("<redacted>") != std::string::npos);

  MockScript script;
  script.sse_replay = *trace;
  script.format = MockStreamFormat::kAnthropic;
  MockAdapter mock{std::move(script)};
  std::vector<StreamEvent> replayed;
  const auto replay_st = mock.Stream({}, [&replayed](const StreamEvent& ev) {
    replayed.push_back(ev);
  });
  REQUIRE(replay_st.has_value());
  REQUIRE(replayed.size() == live_events.size());
  for (std::size_t i = 0; i < replayed.size(); ++i) {
    CAPTURE(i);
    CHECK(replayed[i] == live_events[i]);
  }
}

TEST_CASE("AnthropicAdapter: HTTP error statuses map to canonical failure kinds") {
  struct Case {
    int status;
    const char* status_text;
    const char* body;
    pike::ErrorCode code;
  };
  const std::vector<Case> cases{
      {401, "Unauthorized",
       R"({"type":"error","error":{"type":"authentication_error","message":"invalid x-api-key"}})",
       pike::ErrorCode::kAuthError},
      {400, "Bad Request",
       R"({"type":"error","error":{"type":"invalid_request_error","message":"prompt is too long: 213717 tokens > 200000 maximum"}})",
       pike::ErrorCode::kContextLengthExceeded},
      {529, "overloaded",
       R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})",
       pike::ErrorCode::kUpstreamServerError},
  };

  for (const auto& c : cases) {
    CAPTURE(c.status);
    pike::EventLoop loop;
    LoopbackHttpServer server{
        loop, [&](std::string_view) {
          HttpResponseScript script;
          script.status = c.status;
          script.status_text = c.status_text;
          script.headers = {{"Content-Type", "application/json"}};
          script.chunks = {c.body};
          return script;
        }};
    REQUIRE(server.ok());

    auto transport = pike::ai::HttpTransport::Create(loop);
    REQUIRE(transport.has_value());
    AnthropicAdapter::Config config;
    config.api_key = "test-key";
    config.base_url = server.BaseUrl();
    AnthropicAdapter adapter{loop, *transport, std::move(config)};

    bool emitted = false;
    const auto st = adapter.Stream(MakeRequest(), [&emitted](const StreamEvent&) {
      emitted = true;
    });
    REQUIRE(!st.has_value());
    CHECK(st.error().code == c.code);
    CHECK(st.error().sys_or_http_code == c.status);
    CHECK(!st.error().partial_output_emitted);
    CHECK(!emitted);
  }
}

TEST_CASE("AnthropicAdapter: rate limit honors Retry-After") {
  pike::EventLoop loop;
  LoopbackHttpServer server{
      loop, [&](std::string_view) {
        HttpResponseScript script;
        script.status = 429;
        script.status_text = "Too Many Requests";
        script.headers = {{"Content-Type", "application/json"},
                          {"Retry-After", "2"}};
        script.chunks = {
            R"({"type":"error","error":{"type":"rate_limit_error","message":"rate limited"}})"};
        return script;
      }};
  REQUIRE(server.ok());

  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  AnthropicAdapter::Config config;
  config.api_key = "test-key";
  config.base_url = server.BaseUrl();
  AnthropicAdapter adapter{loop, *transport, std::move(config)};

  const auto st = adapter.Stream(MakeRequest(), [](const StreamEvent&) {});
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kRateLimited);
  CHECK(st.error().sys_or_http_code == 429);
  CHECK(st.error().retry_after_ms == 2000);
}

TEST_CASE("AnthropicAdapter: mid-stream error after output sets partial_output_emitted") {
  pike::EventLoop loop;
  LoopbackHttpServer server{
      loop, [&](std::string_view) {
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {
            "event: content_block_start\r\ndata: "
            "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":"
            "{\"type\":\"text\",\"text\":\"\"}}\r\n\r\n"
            "event: content_block_delta\r\ndata: "
            "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
            "{\"type\":\"text_delta\",\"text\":\"partial\"}}\r\n\r\n",
            "event: error\r\ndata: {\"type\":\"error\",\"error\":"
            "{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}\r\n\r\n"};
        script.chunk_delays_ms = {0, 10};
        return script;
      }};
  REQUIRE(server.ok());

  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  AnthropicAdapter::Config config;
  config.api_key = "test-key";
  config.base_url = server.BaseUrl();
  AnthropicAdapter adapter{loop, *transport, std::move(config)};

  std::vector<StreamEvent> events;
  const auto st = adapter.Stream(MakeRequest(), [&events](const StreamEvent& ev) {
    events.push_back(ev);
  });
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kUpstreamServerError);
  CHECK(st.error().partial_output_emitted);
  REQUIRE(events.size() == 1);
  CHECK(std::get<TextDelta>(events[0]).text == "partial");
}
