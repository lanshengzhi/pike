#include <doctest/doctest.h>

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "AsyncTestHelpers.hpp"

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
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::TextSignature;
using pike::ai::ThinkingSignature;
using pike::ai::TokenCost;
using pike::ai::TokenUsage;
using pike::ai::ToolCall;
using pike::ai::ToolCallDelta;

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
    "data: "
    "{\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":"
    "\"assistant\",\"content\":null},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: "
    "{\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"reasoning_"
    "content\":\"thinking\"},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: "
    "{\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":"
    "\"Hello\"},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: "
    "{\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":"
    "\", world\"},\"finish_reason\":null}]}\r\n"
    "\r\n"
    "data: [DONE]\r\n"
    "\r\n"
    "data: "
    "{\"id\":\"chatcmpl-1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
    "reason\":\"stop\"}]}\r\n"
    "\r\n"
    "data: "
    "{\"id\":\"chatcmpl-1\",\"choices\":[],\"usage\":{\"prompt_tokens\":3,"
    "\"completion_tokens\":2,\"total_tokens\":5}}\r\n"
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
  const auto st = pike::test::StreamSync(
      adapter, {}, [&events](const StreamEvent& ev) { events.push_back(ev); });

  REQUIRE(st.has_value());
  const std::vector<StreamEvent> expected{
      ReasoningDelta{.text = "thinking"},
      TextDelta{.text = "Hello"},
      TextDelta{.text = ", world"},
      StreamFinished{.reason = FinishReason::kStop},
      TokenUsage{.input = 3, .output = 2, .total_tokens = 5},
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
  const auto st = pike::test::StreamSync(
      adapter, {}, [&events](const StreamEvent& ev) { events.push_back(ev); });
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

TEST_CASE(
    "MockAdapter: scripted error after partial output is marked partial") {
  MockScript script;
  script.events = {TextDelta{.text = "partial "}, TextDelta{.text = "text"}};
  script.terminal_error =
      pike::Fail(pike::ErrorCode::kRateLimited, "mock rate limit")
          .WithSysOrHttpCode(429)
          .WithRetryAfterMs(500);
  MockAdapter adapter{std::move(script)};

  std::vector<StreamEvent> events;
  const auto st = pike::test::StreamSync(
      adapter, {}, [&events](const StreamEvent& ev) { events.push_back(ev); });

  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kRateLimited);
  CHECK(st.error().sys_or_http_code == 429);
  CHECK(st.error().retry_after_ms == 500);
  CHECK(st.error().partial_output_emitted == true);
  CHECK(events.size() == 2);
}

TEST_CASE("MockAdapter: immediate scripted error carries no partial output") {
  MockScript script;
  script.terminal_error =
      pike::MakeError(pike::ErrorCode::kAuthError, "mock auth failure");
  MockAdapter adapter{std::move(script)};

  bool emitted = false;
  const auto st = pike::test::StreamSync(
      adapter, {}, [&emitted](const StreamEvent&) { emitted = true; });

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
    CHECK(script->terminal_error->code ==
          pike::ErrorCode::kContextLengthExceeded);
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
    const std::string path =
        std::string{"/tmp/pike_mock_"} + std::to_string(getpid()) + ".sse";
    {
      std::FILE* f = std::fopen(path.c_str(), "wb");
      REQUIRE(f != nullptr);
      const std::string bytes =
          "data: "
          "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"x\"},\"finish_"
          "reason\":null}]}\r\n\r\n";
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
    const auto st = pike::test::StreamSync(
        adapter, {},
        [&events](const StreamEvent& ev) { events.push_back(ev); });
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
  REQUIRE(pike::test::StreamSync(adapter, {}, [&first](const StreamEvent& ev) {
            first.push_back(ev);
          }).has_value());
  std::vector<StreamEvent> second;
  REQUIRE(pike::test::StreamSync(adapter, {}, [&second](const StreamEvent& ev) {
            second.push_back(ev);
          }).has_value());

  REQUIRE(first.size() == 2);
  CHECK(first[0] == StreamEvent{TextDelta{.text = "first turn"}});
  REQUIRE(second.size() == 2);
  CHECK(second[0] == StreamEvent{TextDelta{.text = "second turn"}});

  const auto exhausted =
      pike::test::StreamSync(adapter, {}, [](const StreamEvent&) {});
  REQUIRE(!exhausted.has_value());
  CHECK(exhausted.error().code == pike::ErrorCode::kInternal);
  CHECK(exhausted.error().message.find("exhausted") != std::string::npos);
}

TEST_CASE("MockAdapter: Stream records every request for verification") {
  MockScript script;
  script.turns = {
      pike::ai::MockTurn{
          .events = {StreamFinished{.reason = FinishReason::kStop}}},
      pike::ai::MockTurn{
          .events = {StreamFinished{.reason = FinishReason::kStop}}}};
  MockAdapter adapter{std::move(script)};

  pike::ai::InferenceRequest first_request;
  first_request.model = "m1";
  pike::ai::InferenceRequest second_request;
  second_request.model = "m2";
  REQUIRE(
      pike::test::StreamSync(adapter, first_request, [](const StreamEvent&) {
      }).has_value());
  REQUIRE(
      pike::test::StreamSync(adapter, second_request, [](const StreamEvent&) {
      }).has_value());

  REQUIRE(adapter.Requests().size() == 2);
  CHECK(adapter.Requests()[0].model == "m1");
  CHECK(adapter.Requests()[1].model == "m2");
}

TEST_CASE(
    "MockScriptFromEnv: PIKE_MOCK_SSE_DIR scripts one SSE fixture per turn") {
  EnvGuard sse("PIKE_MOCK_SSE");
  EnvGuard sse_dir("PIKE_MOCK_SSE_DIR");
  EnvGuard err("PIKE_MOCK_ERROR");

  char tmpl[] = "/tmp/pike-mock-turns-XXXXXX";
  REQUIRE(::mkdtemp(tmpl) != nullptr);
  const std::string dir = tmpl;
  const std::string fixture =
      "data: "
      "{\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"turn "
      "zero\"},\"finish_reason\":null}]}\n\n"
      "data: [DONE]\n\n"
      "data: "
      "{\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"stop\"}]}\n\n";
  for (const std::string name : {"turn-0.sse", "turn-1.sse"}) {
    std::FILE* f = std::fopen((dir + "/" + name).c_str(), "wb");
    REQUIRE(f != nullptr);
    REQUIRE(std::fwrite(fixture.data(), 1, fixture.size(), f) ==
            fixture.size());
    REQUIRE(std::fclose(f) == 0);
  }
  ::setenv("PIKE_MOCK_SSE_DIR", dir.c_str(), 1);

  const auto script = pike::ai::MockScriptFromEnv();
  REQUIRE(script.has_value());
  REQUIRE(script->turns.size() == 2);

  MockAdapter adapter{*script};
  std::vector<StreamEvent> events;
  REQUIRE(pike::test::StreamSync(adapter, {}, [&events](const StreamEvent& ev) {
            events.push_back(ev);
          }).has_value());
  REQUIRE(events.size() == 2);
  CHECK(events[0] == StreamEvent{TextDelta{.text = "turn zero"}});

  const std::string cleanup = "rm -rf '" + dir + "'";
  REQUIRE(std::system(cleanup.c_str()) == 0);
}

TEST_CASE(
    "MockScriptFromEnv: PIKE_MOCK_ERROR with a turn directory fails the last "
    "turn") {
  EnvGuard sse("PIKE_MOCK_SSE");
  EnvGuard sse_dir("PIKE_MOCK_SSE_DIR");
  EnvGuard err("PIKE_MOCK_ERROR");

  char tmpl[] = "/tmp/pike-mock-turns-err-XXXXXX";
  REQUIRE(::mkdtemp(tmpl) != nullptr);
  const std::string dir = tmpl;
  const std::string fixture =
      "data: "
      "{\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},"
      "\"finish_reason\":null}]}\n\n"
      "data: [DONE]\n\n"
      "data: "
      "{\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"stop\"}]}\n\n";
  for (const std::string name : {"turn-0.sse", "turn-1.sse"}) {
    std::FILE* f = std::fopen((dir + "/" + name).c_str(), "wb");
    REQUIRE(f != nullptr);
    REQUIRE(std::fwrite(fixture.data(), 1, fixture.size(), f) ==
            fixture.size());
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

TEST_CASE(
    "MockScriptFromEnv: a turn directory without turn-0.sse is a config "
    "error") {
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

TEST_CASE(
    "MockAdapter: replays ADR-0011 gateway SSE fixture with signatures, "
    "cache usage, and cost") {
  const auto fixture = ReadFixture("mock_openai_gateway_v2.sse");
  REQUIRE(fixture.has_value());

  MockAdapter adapter{MockScript{.sse_replay = *fixture}};
  std::vector<StreamEvent> events;
  const auto st = pike::test::StreamSync(
      adapter, {}, [&events](const StreamEvent& ev) { events.push_back(ev); });
  REQUIRE(st.has_value());

  REQUIRE(events.size() == 6);
  CHECK(std::get<ReasoningDelta>(events[0]).text ==
        "Checking the image and files. ");
  CHECK(std::get<ThinkingSignature>(events[1]).signature ==
        "sig_think_opaque_v2");
  CHECK(std::get<TextDelta>(events[2]).text == "All clear.");
  CHECK(std::get<TextSignature>(events[3]).signature == "sig_text_opaque_v2");
  CHECK(std::get<StreamFinished>(events[4]).reason == FinishReason::kStop);
  const auto& usage = std::get<TokenUsage>(events[5]);
  CHECK(usage.input == 100);
  CHECK(usage.output == 80);
  CHECK(usage.cache_read == 900);
  CHECK(usage.cache_write == 200);
  REQUIRE(usage.cache_write_1h.has_value());
  CHECK(*usage.cache_write_1h == 50);
  REQUIRE(usage.reasoning.has_value());
  CHECK(*usage.reasoning == 30);
  CHECK(usage.total_tokens == 1280);
  REQUIRE(usage.cost.has_value());
  CHECK(usage.cost->total == doctest::Approx(0.00252));
  CHECK(usage.cost->total_from_provider);
}

TEST_CASE(
    "MockAdapter: PIKE_MOCK_CAPTURE_DIR captures thinking, cache retention, "
    "images, and signatures") {
  EnvGuard capture_guard("PIKE_MOCK_CAPTURE_DIR");

  char tmpl[] = "/tmp/pike-mock-capture-v2-XXXXXX";
  REQUIRE(::mkdtemp(tmpl) != nullptr);
  const std::string dir = tmpl;
  ::setenv("PIKE_MOCK_CAPTURE_DIR", dir.c_str(), 1);

  MockAdapter adapter{MockScript{
      .events = {StreamFinished{.reason = FinishReason::kStop}},
  }};

  pike::ai::InferenceRequest req;
  req.model = "anthropic/claude-opus-4-6";
  req.system = "sys";
  req.thinking = pike::ai::ThinkingLevel::kXHigh;
  req.cache_retention = pike::ai::CacheRetention::kLong;
  req.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content_blocks = {pike::ai::TextBlock{.text = "inspect screenshot"},
                         pike::ai::ImageBlock{.data = "iVBORw0KGgo=",
                                              .mime_type = "image/png"}},
  });
  req.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kAssistant,
      .content = "looks good",
      .blocks = {pike::ai::ThinkingBlock{.thinking = "reasoning",
                                         .signature = "sig-t"},
                 pike::ai::TextBlock{.text = "looks good",
                                     .signature = "sig-x"}},
  });

  REQUIRE(pike::test::StreamSync(adapter, req, [](const StreamEvent&) {
          }).has_value());

  const std::string path = dir + "/request-0.json";
  std::FILE* f = std::fopen(path.c_str(), "rb");
  REQUIRE(f != nullptr);
  std::string captured;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    captured.append(buf, n);
  }
  std::fclose(f);

  CHECK(captured.find("\"thinking\":\"xhigh\"") != std::string::npos);
  CHECK(captured.find("\"cache_retention\":\"long\"") != std::string::npos);
  CHECK(captured.find("\"mime_type\":\"image/png\"") != std::string::npos);
  CHECK(captured.find("\"data\":\"iVBORw0KGgo=\"") != std::string::npos);
  CHECK(captured.find("\"signature\":\"sig-t\"") != std::string::npos);
  CHECK(captured.find("\"signature\":\"sig-x\"") != std::string::npos);

  const std::string cleanup = "rm -rf '" + dir + "'";
  REQUIRE(std::system(cleanup.c_str()) == 0);
}
