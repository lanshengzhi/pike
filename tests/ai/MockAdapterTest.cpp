#include "AsyncTestHelpers.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"

#include <cstdlib>
#include <string>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::TextSignature;
using pike::ai::ThinkingSignature;
using pike::ai::TokenUsage;
using pike::test::ReadFileOrEmpty;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFile;

}  // namespace

TEST_CASE(
    "MockAdapter: SSE replay, signatures/usage/cost, multi-turn, errors, and "
    "request capture") {
  SUBCASE(
      "replays default OpenAI SSE fixture and reasoning/signatures/cache/cost "
      "fixture") {
    const auto hello = pike::ReadFileToString(
        std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse");
    REQUIRE(hello.has_value());
    MockAdapter a1{MockScript{.sse_replay = *hello}};
    std::vector<StreamEvent> e1;
    REQUIRE(pike::test::StreamSync(a1, {}, [&](const StreamEvent& e) {
              e1.push_back(e);
            }).has_value());
    CHECK(e1 == std::vector<StreamEvent>{TextDelta{"Hello"}, TextDelta{", "},
                                         TextDelta{"world \xf0\x9f\x8e\x89"},
                                         StreamFinished{FinishReason::kStop}});

    const auto rich =
        pike::ReadFileToString(std::string{PIKE_TEST_FIXTURE_DIR} +
                               "/mock_openai_reasoning_usage.sse");
    REQUIRE(rich.has_value());
    MockAdapter a2{MockScript{.sse_replay = *rich}};
    std::vector<StreamEvent> e2;
    REQUIRE(pike::test::StreamSync(a2, {}, [&](const StreamEvent& e) {
              e2.push_back(e);
            }).has_value());
    REQUIRE(e2.size() == 6);
    CHECK(std::get<ReasoningDelta>(e2[0]).text ==
          "Checking the image and files. ");
    CHECK(std::get<ThinkingSignature>(e2[1]).signature ==
          "sig_think_opaque_v2");
    CHECK(std::get<TextDelta>(e2[2]).text == "All clear.");
    CHECK(std::get<TextSignature>(e2[3]).signature == "sig_text_opaque_v2");
    const auto& u = std::get<TokenUsage>(e2[5]);
    CHECK(u.input == 100);
    CHECK(u.cache_read == 900);
    CHECK(u.cache_write_1h == std::optional<std::uint64_t>{50});
    CHECK(u.reasoning == std::optional<std::uint64_t>{30});
    CHECK(u.cost->total == doctest::Approx(0.00252));
    CHECK(u.cost->total_from_provider);
  }

  SUBCASE(
      "scripted errors mark partial_output_emitted accurately and multi-turn "
      "tracks requests") {
    MockAdapter partial{MockScript{
        .events = {TextDelta{"p1"}},
        .terminal_error = pike::Fail(pike::ErrorCode::kRateLimited, "limit")
                              .WithSysOrHttpCode(429)
                              .WithRetryAfterMs(500)}};
    std::vector<StreamEvent> ev;
    const auto st1 = pike::test::StreamSync(
        partial, {}, [&](const StreamEvent& e) { ev.push_back(e); });
    REQUIRE_FALSE(st1.has_value());
    CHECK(st1.error().partial_output_emitted);
    CHECK(st1.error().sys_or_http_code == 429);
    CHECK(st1.error().retry_after_ms == 500);

    MockAdapter imm{MockScript{.terminal_error = pike::MakeError(
                                   pike::ErrorCode::kAuthError, "auth")}};
    const auto st2 = pike::test::StreamSync(imm, {}, [](const StreamEvent&) {});
    REQUIRE_FALSE(st2.has_value());
    CHECK_FALSE(st2.error().partial_output_emitted);

    MockAdapter multi{MockScript{
        .turns = {
            MockTurn{.events = {TextDelta{"t1"},
                                StreamFinished{FinishReason::kToolCalls}}},
            MockTurn{.events = {TextDelta{"t2"},
                                StreamFinished{FinishReason::kStop}}}}}};
    REQUIRE(
        pike::test::StreamSync(multi, {.model = "m1"}, [](const StreamEvent&) {
        }).has_value());
    REQUIRE(
        pike::test::StreamSync(multi, {.model = "m2"}, [](const StreamEvent&) {
        }).has_value());
    CHECK(multi.Requests().size() == 2);
    CHECK(multi.Requests()[1].model == "m2");
    const auto ex =
        pike::test::StreamSync(multi, {}, [](const StreamEvent&) {});
    REQUIRE_FALSE(ex.has_value());
    CHECK(ex.error().message.find("exhausted") != std::string::npos);
  }

  SUBCASE("MockScriptFromEnv and PIKE_MOCK_CAPTURE_DIR") {
    ScopedEnv sse("PIKE_MOCK_SSE");
    ScopedEnv sse_dir("PIKE_MOCK_SSE_DIR");
    ScopedEnv err("PIKE_MOCK_ERROR");
    ScopedEnv cap("PIKE_MOCK_CAPTURE_DIR");

    CHECK_FALSE(pike::ai::MockScriptFromEnv()->events.empty());
    ::setenv("PIKE_MOCK_ERROR", "NoSuchCode", 1);
    CHECK(pike::ai::MockScriptFromEnv().error().code ==
          pike::ErrorCode::kInvalidArgument);
    ::setenv("PIKE_MOCK_ERROR", "RateLimited:limit hit", 1);
    CHECK(pike::ai::MockScriptFromEnv()->terminal_error->code ==
          pike::ErrorCode::kRateLimited);
    ::unsetenv("PIKE_MOCK_ERROR");
    ::setenv("PIKE_MOCK_SSE", "/nonexistent/fix.sse", 1);
    CHECK(pike::ai::MockScriptFromEnv().error().code ==
          pike::ErrorCode::kIoError);
    ::unsetenv("PIKE_MOCK_SSE");

    TempDir dir;
    ::setenv("PIKE_MOCK_SSE_DIR", dir.Path().c_str(), 1);
    CHECK(pike::ai::MockScriptFromEnv().error().code ==
          pike::ErrorCode::kInvalidArgument);
    const std::string turn_sse =
        "data: "
        "{\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"}"
        ",\"finish_reason\":null}]}\n\n"
        "data: [DONE]\n\ndata: "
        "{\"id\":\"a\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
        "reason\":\"stop\"}]}\n\n";
    REQUIRE(TryWriteFile(dir.Path() + "/turn-0.sse", turn_sse));
    REQUIRE(TryWriteFile(dir.Path() + "/turn-1.sse", turn_sse));
    ::setenv("PIKE_MOCK_ERROR", "RateLimited:last", 1);
    const auto sc = pike::ai::MockScriptFromEnv();
    REQUIRE(sc.has_value());
    REQUIRE(sc->turns.size() == 2);
    CHECK_FALSE(sc->turns[0].terminal_error.has_value());
    CHECK(sc->turns[1].terminal_error->code == pike::ErrorCode::kRateLimited);

    TempDir cap_dir;
    ::setenv("PIKE_MOCK_CAPTURE_DIR", cap_dir.Path().c_str(), 1);
    MockAdapter ca{MockScript{.events = {StreamFinished{FinishReason::kStop}}}};
    pike::ai::InferenceRequest req;
    req.model = "anthropic/claude-opus-4-6";
    req.thinking = pike::ai::ThinkingLevel::kXHigh;
    req.cache.retention = pike::ai::CacheRetention::kLong;
    req.messages.push_back(
        {.role = pike::ai::MessageRole::kUser,
         .content_blocks = {pike::ai::ImageBlock{.data = "iVBORw==",
                                                 .mime_type = "image/png"}}});
    req.messages.push_back({.role = pike::ai::MessageRole::kAssistant,
                            .blocks = {pike::ai::ThinkingBlock{
                                .thinking = "r", .signature = "sig-t"}}});
    REQUIRE(
        pike::test::StreamSync(ca, req, [](const StreamEvent&) {}).has_value());
    const std::string captured =
        ReadFileOrEmpty(cap_dir.Path() + "/request-0.json");
    CHECK(captured.find("\"thinking\":\"xhigh\"") != std::string::npos);
    CHECK(captured.find("\"cache_retention\":\"long\"") != std::string::npos);
    CHECK(captured.find("\"data\":\"iVBORw==\"") != std::string::npos);
    CHECK(captured.find("\"signature\":\"sig-t\"") != std::string::npos);
  }
}
