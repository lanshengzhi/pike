#include <doctest/doctest.h>

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockStreamFormat;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingSignature;
using pike::ai::ToolCallDelta;
using pike::ai::ToolCall;
using pike::ai::Usage;

pike::Result<std::string> ReadFixture(const std::string& name) {
  const std::string path = std::string{PIKE_TEST_FIXTURE_DIR} + "/" + name;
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

const char* kRecordedStream =
    "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":null},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"thinking\"},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hello\"},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\", world\"},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: [DONE]\r\n"
    "\r\n"
    "data: {\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\r\n"
    "\r\n"
    "data: {\"id\":\"chatcmpl-1\",\"choices\":[],\"usage\":{\"prompt_tokens\":3,\"completion_tokens\":2,\"total_tokens\":5}}\r\n"
    "\r\n";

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
  const char* key_;
  bool had_{false};
  std::string saved_{};
};

}  // namespace

TEST_CASE("MockAdapter: replayed recorded SSE normalizes to StreamEvents") {
  MockScript script;
  script.sse_replay = kRecordedStream;
  MockAdapter adapter{std::move(script)};

  std::vector<StreamEvent> events;
  const auto st = adapter.Stream({}, [&events](const StreamEvent& ev) {
    events.push_back(ev);
  });

  REQUIRE(st.has_value());
  const std::vector<StreamEvent> expected{
      ReasoningDelta{.text = "thinking"},
      TextDelta{.text = "Hello"},
      TextDelta{.text = ", world"},
      StreamFinished{.reason = FinishReason::kStop},
      Usage{.prompt_tokens = 3, .completion_tokens = 2, .total_tokens = 5},
  };
  REQUIRE(events.size() == expected.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == expected[i]);
  }
}

TEST_CASE("MockAdapter: recorded Anthropic SSE replays through the Anthropic decoder") {
  const auto fixture = ReadFixture("mock_anthropic_tools.sse");
  REQUIRE(fixture.has_value());

  MockScript script;
  script.sse_replay = *fixture;
  script.format = MockStreamFormat::kAnthropic;
  MockAdapter adapter{std::move(script)};

  std::vector<StreamEvent> events;
  const auto st = adapter.Stream({}, [&events](const StreamEvent& ev) {
    events.push_back(ev);
  });

  REQUIRE(st.has_value());
  const std::vector<StreamEvent> expected{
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
  REQUIRE(events.size() == expected.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == expected[i]);
  }
}

TEST_CASE("MockAdapter: OpenAI remains the default replay format") {
  const auto fixture = ReadFixture("mock_openai_hello.sse");
  REQUIRE(fixture.has_value());

  MockScript script;
  script.sse_replay = *fixture;  // No format: must select the OpenAI decoder.
  MockAdapter adapter{std::move(script)};

  std::vector<StreamEvent> events;
  const auto st = adapter.Stream({}, [&events](const StreamEvent& ev) {
    events.push_back(ev);
  });
  REQUIRE(st.has_value());
  const std::vector<StreamEvent> expected{
      TextDelta{.text = "Hello"},
      TextDelta{.text = ", "},
      TextDelta{.text = "world \xf0\x9f\x8e\x89"},
      StreamFinished{.reason = FinishReason::kStop},
  };
  REQUIRE(events.size() == expected.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == expected[i]);
  }
}

TEST_CASE("MockScriptFromEnv: PIKE_MOCK_FORMAT selects the replay decoder") {
  EnvGuard fmt("PIKE_MOCK_FORMAT");
  EnvGuard sse("PIKE_MOCK_SSE");
  EnvGuard err("PIKE_MOCK_ERROR");

  SUBCASE("unset defaults to OpenAI") {
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(script.has_value());
    CHECK(script->format == MockStreamFormat::kOpenAi);
  }

  SUBCASE("explicit openai") {
    setenv("PIKE_MOCK_FORMAT", "openai", 1);
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(script.has_value());
    CHECK(script->format == MockStreamFormat::kOpenAi);
  }

  SUBCASE("anthropic") {
    setenv("PIKE_MOCK_FORMAT", "anthropic", 1);
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(script.has_value());
    CHECK(script->format == MockStreamFormat::kAnthropic);
  }

  SUBCASE("unknown format is a configuration error") {
    setenv("PIKE_MOCK_FORMAT", "bogopic", 1);
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(!script.has_value());
    CHECK(script.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE("MockAdapter: scripted error after partial output is marked partial") {
  MockScript script;
  script.events = {TextDelta{.text = "partial "}, TextDelta{.text = "text"}};
  script.terminal_error = pike::Fail(pike::ErrorCode::kRateLimited, "mock rate limit")
                              .WithSysOrHttpCode(429)
                              .WithRetryAfterMs(500);
  MockAdapter adapter{std::move(script)};

  std::vector<StreamEvent> events;
  const auto st = adapter.Stream({}, [&events](const StreamEvent& ev) {
    events.push_back(ev);
  });

  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kRateLimited);
  CHECK(st.error().sys_or_http_code == 429);
  CHECK(st.error().retry_after_ms == 500);
  CHECK(st.error().partial_output_emitted == true);
  CHECK(events.size() == 2);
}

TEST_CASE("MockAdapter: immediate scripted error carries no partial output") {
  MockScript script;
  script.terminal_error = pike::MakeError(pike::ErrorCode::kAuthError, "mock auth failure");
  MockAdapter adapter{std::move(script)};

  bool emitted = false;
  const auto st = adapter.Stream({}, [&emitted](const StreamEvent&) { emitted = true; });

  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kAuthError);
  CHECK(st.error().partial_output_emitted == false);
  CHECK(!emitted);
}

TEST_CASE("MockScriptFromEnv: environment knobs build deterministic scripts") {
  EnvGuard sse("PIKE_MOCK_SSE");
  EnvGuard err("PIKE_MOCK_ERROR");

  SUBCASE("canned greeting when neither knob is set") {
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(script.has_value());
    CHECK(!script->events.empty());
    CHECK(script->sse_replay.empty());
    CHECK(!script->terminal_error.has_value());
  }

  SUBCASE("PIKE_MOCK_ERROR parses Code:message into a structured error") {
    setenv("PIKE_MOCK_ERROR", "RateLimited:mock rate limit hit", 1);
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(script.has_value());
    REQUIRE(script->terminal_error.has_value());
    CHECK(script->terminal_error->code == pike::ErrorCode::kRateLimited);
    CHECK(script->terminal_error->message == "mock rate limit hit");
  }

  SUBCASE("PIKE_MOCK_ERROR with bare code uses a default message") {
    setenv("PIKE_MOCK_ERROR", "ContextLengthExceeded", 1);
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(script.has_value());
    REQUIRE(script->terminal_error.has_value());
    CHECK(script->terminal_error->code == pike::ErrorCode::kContextLengthExceeded);
    CHECK(!script->terminal_error->message.empty());
  }

  SUBCASE("unknown error code name is a configuration error") {
    setenv("PIKE_MOCK_ERROR", "NoSuchCode", 1);
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(!script.has_value());
    CHECK(script.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("missing SSE fixture path is an IO error") {
    setenv("PIKE_MOCK_SSE", "/nonexistent/pike-fixture.sse", 1);
    const auto script = pike::ai::MockScriptFromEnv();
    REQUIRE(!script.has_value());
    CHECK(script.error().code == pike::ErrorCode::kIoError);
  }

  SUBCASE("SSE replay and error combine: replay first, then fail") {
    setenv("PIKE_MOCK_ERROR", "UpstreamServerError:mock upstream 500", 1);
    // Write a tiny fixture to a temp file.
    const std::string path = std::string{"/tmp/pike_mock_"} + std::to_string(getpid()) + ".sse";
    {
      std::FILE* f = std::fopen(path.c_str(), "wb");
      REQUIRE(f != nullptr);
      const std::string bytes =
          "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"x\"},\"finish_reason\":null}]}\r\n\r\n";
      std::fwrite(bytes.data(), 1, bytes.size(), f);
      std::fclose(f);
    }
    setenv("PIKE_MOCK_SSE", path.c_str(), 1);

    const auto script = pike::ai::MockScriptFromEnv();
    std::remove(path.c_str());
    REQUIRE(script.has_value());
    CHECK(script->terminal_error.has_value());
    MockAdapter adapter{*script};
    std::vector<StreamEvent> events;
    const auto st = adapter.Stream({}, [&events](const StreamEvent& ev) {
      events.push_back(ev);
    });
    REQUIRE(!st.has_value());
    CHECK(st.error().partial_output_emitted == true);
    CHECK(!events.empty());
  }
}

TEST_CASE("MockAdapter: multi-turn scripts consume one turn per Stream call") {
  using pike::ai::MockTurn;

  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "first turn"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "second turn"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  std::vector<StreamEvent> first;
  REQUIRE(adapter.Stream({}, [&first](const StreamEvent& ev) { first.push_back(ev); })
              .has_value());
  std::vector<StreamEvent> second;
  REQUIRE(adapter.Stream({}, [&second](const StreamEvent& ev) { second.push_back(ev); })
              .has_value());

  REQUIRE(first.size() == 2);
  CHECK(first[0] == StreamEvent{TextDelta{.text = "first turn"}});
  REQUIRE(second.size() == 2);
  CHECK(second[0] == StreamEvent{TextDelta{.text = "second turn"}});

  const auto exhausted = adapter.Stream({}, [](const StreamEvent&) {});
  REQUIRE(!exhausted.has_value());
  CHECK(exhausted.error().code == pike::ErrorCode::kInternal);
  CHECK(exhausted.error().message.find("exhausted") != std::string::npos);
}

TEST_CASE("MockAdapter: Stream records every request for verification") {
  MockScript script;
  script.turns = {pike::ai::MockTurn{.events = {StreamFinished{.reason = FinishReason::kStop}}},
                  pike::ai::MockTurn{.events = {StreamFinished{.reason = FinishReason::kStop}}}};
  MockAdapter adapter{std::move(script)};

  pike::ai::InferenceRequest first_request;
  first_request.model = "m1";
  pike::ai::InferenceRequest second_request;
  second_request.model = "m2";
  REQUIRE(adapter.Stream(first_request, [](const StreamEvent&) {}).has_value());
  REQUIRE(adapter.Stream(second_request, [](const StreamEvent&) {}).has_value());

  REQUIRE(adapter.Requests().size() == 2);
  CHECK(adapter.Requests()[0].model == "m1");
  CHECK(adapter.Requests()[1].model == "m2");
}

TEST_CASE("MockScriptFromEnv: PIKE_MOCK_SSE_DIR scripts one SSE fixture per turn") {
  EnvGuard sse("PIKE_MOCK_SSE");
  EnvGuard sse_dir("PIKE_MOCK_SSE_DIR");
  EnvGuard err("PIKE_MOCK_ERROR");

  char tmpl[] = "/tmp/pike-mock-turns-XXXXXX";
  REQUIRE(::mkdtemp(tmpl) != nullptr);
  const std::string dir = tmpl;
  const std::string fixture =
      "data: {\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"turn zero\"},\"finish_reason\":null}]}\n\n"
      "data: [DONE]\n\n"
      "data: {\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n";
  for (const std::string name : {"turn-0.sse", "turn-1.sse"}) {
    std::FILE* f = std::fopen((dir + "/" + name).c_str(), "wb");
    REQUIRE(f != nullptr);
    REQUIRE(std::fwrite(fixture.data(), 1, fixture.size(), f) == fixture.size());
    REQUIRE(std::fclose(f) == 0);
  }
  ::setenv("PIKE_MOCK_SSE_DIR", dir.c_str(), 1);

  const auto script = pike::ai::MockScriptFromEnv();
  REQUIRE(script.has_value());
  REQUIRE(script->turns.size() == 2);

  MockAdapter adapter{*script};
  std::vector<StreamEvent> events;
  REQUIRE(adapter.Stream({}, [&events](const StreamEvent& ev) { events.push_back(ev); })
              .has_value());
  REQUIRE(events.size() == 2);
  CHECK(events[0] == StreamEvent{TextDelta{.text = "turn zero"}});

  const std::string cleanup = "rm -rf '" + dir + "'";
  REQUIRE(std::system(cleanup.c_str()) == 0);
}

TEST_CASE("MockScriptFromEnv: PIKE_MOCK_ERROR with a turn directory fails the last turn") {
  EnvGuard sse("PIKE_MOCK_SSE");
  EnvGuard sse_dir("PIKE_MOCK_SSE_DIR");
  EnvGuard err("PIKE_MOCK_ERROR");

  char tmpl[] = "/tmp/pike-mock-turns-err-XXXXXX";
  REQUIRE(::mkdtemp(tmpl) != nullptr);
  const std::string dir = tmpl;
  const std::string fixture =
      "data: {\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_reason\":null}]}\n\n"
      "data: [DONE]\n\n"
      "data: {\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n";
  for (const std::string name : {"turn-0.sse", "turn-1.sse"}) {
    std::FILE* f = std::fopen((dir + "/" + name).c_str(), "wb");
    REQUIRE(f != nullptr);
    REQUIRE(std::fwrite(fixture.data(), 1, fixture.size(), f) == fixture.size());
    REQUIRE(std::fclose(f) == 0);
  }
  ::setenv("PIKE_MOCK_SSE_DIR", dir.c_str(), 1);
  ::setenv("PIKE_MOCK_ERROR", "RateLimited:last turn fails", 1);

  const auto script = pike::ai::MockScriptFromEnv();
  REQUIRE(script.has_value());
  REQUIRE(script->turns.size() == 2);
  CHECK(!script->turns[0].terminal_error.has_value());
  REQUIRE(script->turns[1].terminal_error.has_value());
  CHECK(script->turns[1].terminal_error->code == pike::ErrorCode::kRateLimited);

  const std::string cleanup = "rm -rf '" + dir + "'";
  REQUIRE(std::system(cleanup.c_str()) == 0);
}

TEST_CASE("MockScriptFromEnv: a turn directory without turn-0.sse is a config error") {
  EnvGuard sse("PIKE_MOCK_SSE");
  EnvGuard sse_dir("PIKE_MOCK_SSE_DIR");
  EnvGuard err("PIKE_MOCK_ERROR");

  char tmpl[] = "/tmp/pike-mock-turns-empty-XXXXXX";
  REQUIRE(::mkdtemp(tmpl) != nullptr);
  const std::string dir = tmpl;
  ::setenv("PIKE_MOCK_SSE_DIR", dir.c_str(), 1);

  const auto script = pike::ai::MockScriptFromEnv();
  REQUIRE(!script.has_value());
  CHECK(script.error().code == pike::ErrorCode::kInvalidArgument);

  const std::string cleanup = "rm -rf '" + dir + "'";
  REQUIRE(std::system(cleanup.c_str()) == 0);
}
