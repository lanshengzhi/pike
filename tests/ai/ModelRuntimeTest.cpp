#include "JsonTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/UniqueFd.hpp"

#include <chrono>
#include <coroutine>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::CancelSource;
using pike::ErrorCode;
using pike::EventLoop;
using pike::HttpClient;
using pike::Status;
using pike::Task;
using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::MockCancelCallback;
using pike::ai::MockScript;
using pike::ai::MockStreamControl;
using pike::ai::MockTurn;
using pike::ai::ModelInfo;
using pike::ai::ModelMessage;
using pike::ai::ModelRuntime;
using pike::ai::ProviderProtocol;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingLevel;
using pike::ai::TokenUsage;
using pike::ai::ToolCall;

// Minimal eager coroutine driver that requires neither EventLoop nor
// HttpClient, proving ModelRuntime::CreateMock works completely standalone.
struct ManualTaskRunner {
  struct promise_type {  // NOLINT(readability-identifier-naming)
    std::optional<Status> outcome{};

    ManualTaskRunner get_return_object() noexcept {
      return ManualTaskRunner{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    [[nodiscard]] std::suspend_never initial_suspend() const noexcept {
      return {};
    }
    [[nodiscard]] std::suspend_always final_suspend() const noexcept {
      return {};
    }
    void return_value(Status st) { outcome = std::move(st); }
    void unhandled_exception() noexcept { __builtin_trap(); }
  };

  std::coroutine_handle<promise_type> handle{};

  ManualTaskRunner() noexcept = default;
  explicit ManualTaskRunner(std::coroutine_handle<promise_type> h) noexcept
      : handle(h) {}
  ~ManualTaskRunner() {
    if (handle) {
      handle.destroy();
    }
  }
  ManualTaskRunner(const ManualTaskRunner&) = delete;
  ManualTaskRunner& operator=(const ManualTaskRunner&) = delete;
  ManualTaskRunner(ManualTaskRunner&& other) noexcept
      : handle(std::exchange(other.handle, {})) {}
  ManualTaskRunner& operator=(ManualTaskRunner&& other) noexcept {
    if (this != &other) {
      if (handle) handle.destroy();
      handle = std::exchange(other.handle, {});
    }
    return *this;
  }

  [[nodiscard]] bool Done() const noexcept { return handle && handle.done(); }
  [[nodiscard]] Status TakeOutcome() {
    REQUIRE(Done());
    REQUIRE(handle.promise().outcome.has_value());
    return std::move(*handle.promise().outcome);
  }
};

ManualTaskRunner DriveTask(Task<Status> task) {
  co_return co_await std::move(task);
}

struct EventCollector {
  std::string text{};
  std::string reasoning{};
  std::vector<ToolCall> calls{};
  std::optional<TokenUsage> usage{};
  std::optional<FinishReason> finish{};
  std::vector<StreamEvent> raw{};

  ModelRuntime::EventCallback Callback() {
    return [this](const StreamEvent& ev) {
      raw.push_back(ev);
      std::visit(pike::Overloaded{
                     [this](const TextDelta& d) { text += d.text; },
                     [this](const ReasoningDelta& d) { reasoning += d.text; },
                     [this](const ToolCall& tc) { calls.push_back(tc); },
                     [this](const TokenUsage& u) { usage = u; },
                     [this](const StreamFinished& f) { finish = f.reason; },
                     [](const auto&) {},
                 },
                 ev);
    };
  }
};

}  // namespace

TEST_CASE(
    "ProviderTypes: stateless protocol wire names, presets, validation, and "
    "model-family prefix inference") {
  SUBCASE("wire API names and default base URLs for all four protocols") {
    CHECK(pike::ai::ProtocolWireApiName(ProviderProtocol::kAnthropicMessages) ==
          "anthropic-messages");
    CHECK(pike::ai::ProtocolWireApiName(ProviderProtocol::kOpenAiResponses) ==
          "openai-responses");
    CHECK(pike::ai::ProtocolWireApiName(
              ProviderProtocol::kGeminiGenerateContent) ==
          "google-generative-ai");
    CHECK(pike::ai::ProtocolWireApiName(
              ProviderProtocol::kOpenAiChatCompletions) ==
          "openai-completions");

    CHECK(pike::ai::DefaultBaseUrlForProtocol(
              ProviderProtocol::kAnthropicMessages) ==
          "https://api.anthropic.com");
    CHECK(pike::ai::DefaultBaseUrlForProtocol(
              ProviderProtocol::kOpenAiResponses) == "https://api.openai.com");
    CHECK(pike::ai::DefaultBaseUrlForProtocol(
              ProviderProtocol::kGeminiGenerateContent) ==
          "https://generativelanguage.googleapis.com");
    CHECK(pike::ai::DefaultBaseUrlForProtocol(
              ProviderProtocol::kOpenAiChatCompletions) ==
          "https://openrouter.ai/api/v1");
  }

  SUBCASE("provider presets lookup") {
    const auto presets = pike::ai::ProviderPresets();
    REQUIRE(presets.size() == 4);
    const auto* gemini = pike::ai::FindProviderPreset("gemini");
    REQUIRE(gemini != nullptr);
    CHECK(gemini->protocol == ProviderProtocol::kGeminiGenerateContent);
    CHECK(gemini->primary_api_key_env == "GEMINI_API_KEY");
    CHECK(gemini->fallback_api_key_env == "GOOGLE_API_KEY");
    CHECK(pike::ai::FindProviderPreset("unknown_vendor") == nullptr);
  }

  SUBCASE("provider name and env var name validation") {
    CHECK(pike::ai::ValidateProviderName("my-gw_1.local").has_value());
    CHECK_FALSE(pike::ai::ValidateProviderName("").has_value());
    CHECK_FALSE(pike::ai::ValidateProviderName(" lead").has_value());
    CHECK_FALSE(pike::ai::ValidateProviderName("bad/name").has_value());

    CHECK(pike::ai::ValidateEnvVarName("MY_API_KEY_2").has_value());
    CHECK_FALSE(pike::ai::ValidateEnvVarName("").has_value());
    CHECK_FALSE(pike::ai::ValidateEnvVarName("1STARTS_DIGIT").has_value());
    CHECK_FALSE(pike::ai::ValidateEnvVarName("BAD-DASH").has_value());
  }

  SUBCASE("URL validation, normalization, and loopback/HTTPS rules") {
    const auto ok_https =
        pike::ai::ValidateAndNormalizeUrl("  HTTPS://api.example.com/v1///  ");
    REQUIRE(ok_https.has_value());
    CHECK(ok_https->normalized_url == "https://api.example.com/v1");
    CHECK_FALSE(ok_https->is_loopback);
    CHECK_FALSE(ok_https->is_insecure_http);

    const auto ok_loopback =
        pike::ai::ValidateAndNormalizeUrl("http://127.0.0.1:8080/v1/");
    REQUIRE(ok_loopback.has_value());
    CHECK(ok_loopback->normalized_url == "http://127.0.0.1:8080/v1");
    CHECK(ok_loopback->is_loopback);
    CHECK_FALSE(ok_loopback->is_insecure_http);

    const auto refused_http =
        pike::ai::ValidateAndNormalizeUrl("http://gw.internal:8080/v1");
    REQUIRE_FALSE(refused_http.has_value());
    CHECK(refused_http.error().code == ErrorCode::kInvalidArgument);

    const auto opted_in_http = pike::ai::ValidateAndNormalizeUrl(
        "http://gw.internal:8080/v1", /*allow_insecure_http=*/true);
    REQUIRE(opted_in_http.has_value());
    CHECK(opted_in_http->is_insecure_http);

    CHECK_FALSE(pike::ai::ValidateAndNormalizeUrl("ftp://host").has_value());
    CHECK_FALSE(pike::ai::ValidateAndNormalizeUrl("https://").has_value());
    CHECK_FALSE(
        pike::ai::ValidateAndNormalizeUrl("https://a b.com").has_value());
  }

  SUBCASE("default protocol inference and model-family preset inference") {
    CHECK(pike::ai::InferDefaultProtocol("anthropic", "https://custom.local") ==
          ProviderProtocol::kAnthropicMessages);
    CHECK(
        pike::ai::InferDefaultProtocol("custom", "https://api.openai.com/v1") ==
        ProviderProtocol::kOpenAiResponses);
    CHECK(pike::ai::InferDefaultProtocol(
              "custom", "https://generativelanguage.googleapis.com") ==
          ProviderProtocol::kGeminiGenerateContent);
    CHECK(pike::ai::InferDefaultProtocol("custom", "http://127.0.0.1:8000") ==
          ProviderProtocol::kOpenAiChatCompletions);

    CHECK(pike::ai::InferProviderPresetFromModelId("claude-sonnet-4-6") ==
          "anthropic");
    CHECK(pike::ai::InferProviderPresetFromModelId("GPT-5.2") == "openai");
    CHECK(pike::ai::InferProviderPresetFromModelId("o3-mini") == "openai");
    CHECK(pike::ai::InferProviderPresetFromModelId("codex-mini") == "openai");
    CHECK(pike::ai::InferProviderPresetFromModelId("gemini-2.5-pro") ==
          "gemini");
    CHECK(pike::ai::InferProviderPresetFromModelId("llama-3.3-70b").empty());
  }
}

TEST_CASE(
    "ModelRuntime::CreateMock: builders, SSE replay, and RecordedRequests "
    "without EventLoop or HttpClient") {
  const auto sse = pike::ReadFileToString(std::string{PIKE_TEST_FIXTURE_DIR} +
                                          "/mock_openai_hello.sse");
  REQUIRE(sse.has_value());

  ModelRuntime runtime = ModelRuntime::CreateMock(MockScript{
      .turns =
          {
              MockTurn::Text("first reply"),
              MockTurn::ToolCall("call_1", "read", R"({"path":"a.txt"})",
                                 "checking "),
              MockTurn::Sse(*sse),
              MockTurn::Fail(ErrorCode::kRateLimited, "slow down"),
          },
      .models =
          {
              ModelInfo{
                  .id = "mock-fast",
                  .name = "Mock Fast",
                  .provider = "mock",
                  .reasoning_levels = {ThinkingLevel::kLow,
                                       ThinkingLevel::kHigh},
              },
          },
  });

  CHECK(runtime.Inference().IsMock());
  const ModelRuntime& const_rt = runtime;
  CHECK(const_rt.Inference().IsMock());
  CHECK(const_rt.Catalog().HasReadyProvider());

  // Turn 0: MockTurn::Text
  {
    EventCollector col;
    InferenceRequest req{
        .model = "mock-fast",
        .messages = {ModelMessage{.role = pike::ai::MessageRole::kUser,
                                  .content = "hi"}}};
    auto runner = DriveTask(runtime.Inference().Stream(req, col.Callback()));
    REQUIRE(runner.Done());
    REQUIRE(runner.TakeOutcome().has_value());
    CHECK(col.text == "first reply");
    CHECK(col.finish == FinishReason::kStop);
  }

  // Turn 1: MockTurn::ToolCall
  {
    EventCollector col;
    InferenceRequest req{
        .model = "mock-fast",
        .messages = {ModelMessage{.role = pike::ai::MessageRole::kUser,
                                  .content = "read a"}}};
    auto runner = DriveTask(runtime.Inference().Stream(req, col.Callback()));
    REQUIRE(runner.Done());
    REQUIRE(runner.TakeOutcome().has_value());
    CHECK(col.text == "checking ");
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].id == "call_1");
    CHECK(col.calls[0].name == "read");
    CHECK(col.calls[0].arguments == R"({"path":"a.txt"})");
    CHECK(col.finish == FinishReason::kToolCalls);
  }

  // Turn 2: MockTurn::Sse
  {
    EventCollector col;
    auto runner = DriveTask(runtime.Inference().Stream(
        InferenceRequest{.model = "mock-fast"}, col.Callback()));
    REQUIRE(runner.Done());
    REQUIRE(runner.TakeOutcome().has_value());
    CHECK(col.text == "Hello, world \xf0\x9f\x8e\x89");
    CHECK(col.finish == FinishReason::kStop);
  }

  // Turn 3: MockTurn::Fail
  {
    EventCollector col;
    auto runner = DriveTask(runtime.Inference().Stream(
        InferenceRequest{.model = "mock-fast"}, col.Callback()));
    REQUIRE(runner.Done());
    const Status st = runner.TakeOutcome();
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kRateLimited);
    CHECK_FALSE(st.error().partial_output_emitted);
  }

  // RecordedRequests captures all 4 turns in order.
  const auto recorded = const_rt.Inference().RecordedRequests();
  REQUIRE(recorded.size() == 4);
  CHECK(recorded[0].messages[0].content == "hi");
  CHECK(recorded[1].messages[0].content == "read a");
}

TEST_CASE(
    "ModelRuntime::CreateMock: MockStreamHook mid-flight emission, suspension, "
    "CancelToken, coroutine teardown, and selective replay") {
  std::optional<MockStreamControl> suspended;
  int cancel_invocations = 0;

  ModelRuntime runtime = ModelRuntime::CreateMock(MockScript{
      .turns = {MockTurn::Text("scripted-turn-0")},
      .hook = [&](const InferenceRequest&,
                  MockStreamControl ctl) -> MockCancelCallback {
        if (ctl.turn_index == 0) {
          ctl.replay_scripted();
          return {};
        }
        suspended = ctl;
        return [&cancel_invocations]() { ++cancel_invocations; };
      },
  });

  // Turn 0 delegates to scripted replay synchronously.
  {
    EventCollector col;
    auto runner = DriveTask(runtime.Inference().Stream(
        InferenceRequest{.model = "mock"}, col.Callback()));
    REQUIRE(runner.Done());
    REQUIRE(runner.TakeOutcome().has_value());
    CHECK(col.text == "scripted-turn-0");
  }

  // Turn 1 suspends mid-flight, emits deltas, then finishes with error
  // (tagging partial_output_emitted automatically).
  {
    EventCollector col;
    auto runner = DriveTask(runtime.Inference().Stream(
        InferenceRequest{.model = "mock"}, col.Callback()));
    CHECK_FALSE(runner.Done());
    REQUIRE(suspended.has_value());
    suspended->emit(TextDelta{.text = "half-"});
    CHECK(col.text == "half-");
    CHECK_FALSE(runner.Done());
    suspended->finish(pike::Fail(ErrorCode::kUpstreamServerError, "drop"));
    REQUIRE(runner.Done());
    const Status st = runner.TakeOutcome();
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kUpstreamServerError);
    CHECK(st.error().partial_output_emitted);
    suspended.reset();
  }

  // Turn 2 suspends and is cancelled via CancelToken.
  {
    CancelSource cancel;
    EventCollector col;
    auto runner = DriveTask(runtime.Inference().Stream(
        InferenceRequest{.model = "mock"}, col.Callback(), cancel.Token()));
    CHECK_FALSE(runner.Done());
    REQUIRE(suspended.has_value());
    suspended->emit(TextDelta{.text = "before-cancel"});
    cancel.Cancel();
    REQUIRE(runner.Done());
    CHECK(cancel_invocations == 1);
    const Status st = runner.TakeOutcome();
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kCancelled);
    // Late emit/finish calls after cancellation are safe no-ops.
    suspended->emit(TextDelta{.text = "ignored"});
    suspended->finish(pike::Ok());
    CHECK(col.text == "before-cancel");
    suspended.reset();
  }

  // Turn 3 suspends and is cancelled via coroutine frame destruction (RAII).
  {
    EventCollector col;
    {
      auto runner = DriveTask(runtime.Inference().Stream(
          InferenceRequest{.model = "mock"}, col.Callback()));
      CHECK_FALSE(runner.Done());
      REQUIRE(suspended.has_value());
    }
    CHECK(cancel_invocations == 2);
    // Late finish after coroutine frame destruction must not UAF/resume.
    suspended->emit(TextDelta{.text = "late"});
    suspended->finish(pike::Ok());
    CHECK(col.text.empty());
  }
}

namespace {

using pike::ai::AssistantBlock;
using pike::ai::CachePlan;
using pike::ai::CacheRetention;
using pike::ai::CatalogRefreshOptions;
using pike::ai::CatalogRefreshReport;
using pike::ai::CatalogSubscription;
using pike::ai::DeclaredModelEntry;
using pike::ai::InputModality;
using pike::ai::MessageRole;
using pike::ai::MetadataProvenance;
using pike::ai::ModelPricing;
using pike::ai::ProviderRefreshOutcome;
using pike::ai::ProviderRouteConfig;
using pike::ai::RuntimeConfig;
using pike::ai::ScopedModel;
using pike::ai::SelectionSpec;
using pike::ai::TextBlock;
using pike::ai::TextSignature;
using pike::ai::ThinkingBlock;
using pike::ai::ThinkingSignature;
using pike::ai::ToolSchema;
using pike::ai::ToolUseBlock;
using pike::test::ParseJson;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;
using pike::testing::ParseRecordedRequest;
using pike::testing::RecordedHttpRequest;

template <typename T>
T PumpTask(EventLoop& loop, Task<T> task,
           std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  std::optional<T> outcome;
  auto op = pike::StartTask(loop, std::move(task), [&outcome](T value) {
    outcome = std::move(value);
  });
  auto pumped = loop.RunUntil(op.op, EventLoop::Now() + timeout);
  if (!pumped.has_value()) {
    op.Cancel();
  }
  REQUIRE(pumped.has_value());
  REQUIRE(outcome.has_value());
  return std::move(*outcome);
}

struct RichEventCollector {
  std::string text{};
  std::string reasoning{};
  std::string thinking_signature{};
  std::string text_signature{};
  std::vector<ToolCall> calls{};
  std::optional<TokenUsage> usage{};
  std::optional<FinishReason> finish{};

  ModelRuntime::EventCallback Callback() {
    return [this](const StreamEvent& ev) {
      std::visit(
          pike::Overloaded{
              [this](const TextDelta& d) { text += d.text; },
              [this](const ReasoningDelta& d) { reasoning += d.text; },
              [this](const ThinkingSignature& s) {
                thinking_signature += s.signature;
              },
              [this](const TextSignature& s) { text_signature += s.signature; },
              [this](const ToolCall& tc) { calls.push_back(tc); },
              [this](const TokenUsage& u) { usage = u; },
              [this](const StreamFinished& f) { finish = f.reason; },
              [](const auto&) {},
          },
          ev);
    };
  }
};

}  // namespace

TEST_CASE(
    "ModelRuntime::FromConfig: all four wire protocols encode requests, stream "
    "deltas/reasoning/tools, clamp thinking, and compute pricing") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  std::vector<RecordedHttpRequest> captured;
  LoopbackHttpServer server(
      loop, [&](std::string_view raw) -> HttpResponseScript {
        auto parsed = ParseRecordedRequest(raw);
        captured.push_back(parsed);
        if (parsed.target == "/v1/messages") {
          return HttpResponseScript{
              .headers = {{"content-type", "text/event-stream"}},
              .chunks =
                  {
                      "event: message_start\n"
                      "data: {\"type\":\"message_start\",\"message\":"
                      "{\"usage\":{\"input_tokens\":1000,"
                      "\"cache_read_input_tokens\":500}}}\n\n",
                      "event: content_block_start\n"
                      "data: {\"type\":\"content_block_start\",\"index\":0,"
                      "\"content_block\":{\"type\":\"thinking\","
                      "\"thinking\":\"\"}}\n\n",
                      "event: content_block_delta\n"
                      "data: {\"type\":\"content_block_delta\",\"index\":0,"
                      "\"delta\":{\"type\":\"thinking_delta\","
                      "\"thinking\":\"plan\"}}\n\n",
                      "event: content_block_delta\n"
                      "data: {\"type\":\"content_block_delta\",\"index\":0,"
                      "\"delta\":{\"type\":\"signature_delta\","
                      "\"signature\":\"sig_ant\"}}\n\n",
                      "event: content_block_start\n"
                      "data: {\"type\":\"content_block_start\",\"index\":1,"
                      "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}"
                      "\n\n",
                      "event: content_block_delta\n"
                      "data: {\"type\":\"content_block_delta\",\"index\":1,"
                      "\"delta\":{\"type\":\"text_delta\","
                      "\"text\":\"hello ant\"}}\n\n",
                      "event: content_block_start\n"
                      "data: {\"type\":\"content_block_start\",\"index\":2,"
                      "\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_"
                      "1\","
                      "\"name\":\"read\"}}\n\n",
                      "event: content_block_delta\n"
                      "data: {\"type\":\"content_block_delta\",\"index\":2,"
                      "\"delta\":{\"type\":\"input_json_delta\","
                      "\"partial_json\":\"{\\\"path\\\":\"}}\n\n",
                      "event: content_block_delta\n"
                      "data: {\"type\":\"content_block_delta\",\"index\":2,"
                      "\"delta\":{\"type\":\"input_json_delta\","
                      "\"partial_json\":\"\\\"a.cpp\\\"}\"}}\n\n",
                      "event: content_block_stop\n"
                      "data: {\"type\":\"content_block_stop\",\"index\":2}\n\n",
                      "event: message_delta\n"
                      "data: {\"type\":\"message_delta\","
                      "\"delta\":{\"stop_reason\":\"tool_use\"},"
                      "\"usage\":{\"output_tokens\":200}}\n\n",
                      "event: message_stop\n"
                      "data: {\"type\":\"message_stop\"}\n\n",
                  },
          };
        }
        if (parsed.target == "/v1/responses") {
          return HttpResponseScript{
              .headers = {{"content-type", "text/event-stream"}},
              .chunks =
                  {
                      "data: "
                      "{\"type\":\"response.reasoning_summary_text.delta\","
                      "\"delta\":\"think-oai\"}\n\n",
                      "data: {\"type\":\"response.output_item.done\","
                      "\"output_index\":0,\"item\":{\"type\":\"reasoning\","
                      "\"encrypted_content\":\"enc_sig_1\"}}\n\n",
                      "data: {\"type\":\"response.output_text.delta\","
                      "\"delta\":\"hello oai\"}\n\n",
                      "data: {\"type\":\"response.output_item.added\","
                      "\"output_index\":1,\"item\":{\"type\":\"function_call\","
                      "\"call_id\":\"fc_1\",\"name\":\"bash\"}}\n\n",
                      "data: "
                      "{\"type\":\"response.function_call_arguments.delta\","
                      "\"output_index\":1,\"delta\":\"{\\\"cmd\\\":\\\"ls\\\"}"
                      "\"}\n\n",
                      "data: {\"type\":\"response.output_item.done\","
                      "\"output_index\":1,\"item\":{\"type\":\"function_call\","
                      "\"call_id\":\"fc_1\",\"name\":\"bash\"}}\n\n",
                      "data: {\"type\":\"response.completed\",\"response\":{"
                      "\"usage\":{\"input_tokens\":500,\"output_tokens\":100,"
                      "\"input_tokens_details\":{\"cached_tokens\":100},"
                      "\"output_tokens_details\":{\"reasoning_tokens\":40}}}}"
                      "\n\n",
                  },
          };
        }
        if (parsed.target ==
            "/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse") {
          return HttpResponseScript{
              .headers = {{"content-type", "text/event-stream"}},
              .chunks =
                  {
                      "data: {\"candidates\":[{\"content\":{\"parts\":["
                      "{\"thought\":true,\"text\":\"gem-plan\","
                      "\"thoughtSignature\":\"gem_ts\"},"
                      "{\"text\":\"hello "
                      "gem\",\"thoughtSignature\":\"gem_txt\"},"
                      "{\"functionCall\":{\"id\":\"gc_1\",\"name\":\"read\","
                      "\"args\":{\"path\":\"x\"}}}]},"
                      "\"finishReason\":\"STOP\"}],"
                      "\"usageMetadata\":{\"promptTokenCount\":300,"
                      "\"candidatesTokenCount\":50,"
                      "\"cachedContentTokenCount\":50,"
                      "\"thoughtsTokenCount\":20}}\n\n",
                  },
          };
        }
        if (parsed.target == "/v1/chat/completions") {
          return HttpResponseScript{
              .headers = {{"content-type", "text/event-stream"}},
              .chunks =
                  {
                      "data: {\"choices\":[{\"delta\":{\"reasoning_content\":"
                      "\"compat-think\",\"content\":\"hello compat\","
                      "\"tool_calls\":[{\"index\":0,\"id\":\"cc_1\","
                      "\"function\":{\"name\":\"bash\","
                      "\"arguments\":\"{\\\"cmd\\\":\\\"pwd\\\"}\"}}]}}]}\n\n",
                      "data: {\"choices\":[{\"delta\":{},"
                      "\"finish_reason\":\"tool_calls\"}],"
                      "\"usage\":{\"prompt_tokens\":400,"
                      "\"completion_tokens\":100}}\n\n",
                      "data: [DONE]\n\n",
                  },
          };
        }
        return HttpResponseScript{.status = 404, .chunks = {"not found"}};
      });
  REQUIRE(server.ok());

  RuntimeConfig cfg{};
  cfg.providers["ant"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kAnthropicMessages,
      .base_url = server.BaseUrl(),
      .api_key = "sk-ant",
  };
  cfg.declared_models["ant"] = {
      DeclaredModelEntry{
          .id = "claude-sonnet-4",
          .reasoning_levels =
              std::vector<ThinkingLevel>{ThinkingLevel::kLow,
                                         ThinkingLevel::kMedium},
          .pricing =
              ModelPricing{
                  .input_per_million = 3.0,
                  .output_per_million = 15.0,
                  .cache_read_per_million = 0.3,
              },
      },
  };
  cfg.providers["oai"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiResponses,
      .base_url = server.BaseUrl(),
      .api_key = "sk-oai",
  };
  cfg.declared_models["oai"] = {
      DeclaredModelEntry{
          .id = "gpt-5",
          .reasoning_levels = std::vector<ThinkingLevel>{ThinkingLevel::kLow,
                                                         ThinkingLevel::kHigh},
          .pricing = ModelPricing{},  // Explicit free ($0.00) pricing.
      },
  };
  cfg.providers["gem"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kGeminiGenerateContent,
      .base_url = server.BaseUrl(),
      .api_key = "sk-gem",
  };
  cfg.declared_models["gem"] = {
      DeclaredModelEntry{
          .id = "gemini-2.5-pro",
          .reasoning_levels = std::vector<ThinkingLevel>{ThinkingLevel::kHigh},
      },
  };
  cfg.providers["gw"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl(),
      .api_key = "sk-gw",
  };
  cfg.declared_models["gw"] = {
      DeclaredModelEntry{
          .id = "local-chat",
          .reasoning_levels =
              std::vector<ThinkingLevel>{ThinkingLevel::kMedium},
      },
  };

  ModelRuntime runtime = ModelRuntime::FromConfig(http, std::move(cfg));
  CHECK_FALSE(runtime.Inference().IsMock());
  CHECK(runtime.Inference().RecordedRequests().empty());

  const ToolSchema tool_schema{
      .name = "read",
      .description = "read file",
      .parameters_json =
          R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","additionalProperties":false})",
  };

  // 1. Anthropic Messages: thinking clamped kMax -> kMedium (budget 8192),
  //    priced cost calculated, cache_control + anthropic-beta emitted.
  {
    RichEventCollector col;
    InferenceRequest req{
        .model = "ant/claude-sonnet-4",
        .system = "sys",
        .messages =
            {
                ModelMessage{.role = MessageRole::kUser, .content = "hi"},
                ModelMessage{
                    .role = MessageRole::kAssistant,
                    .blocks = {ThinkingBlock{.thinking = "old",
                                             .signature = "old_sig"},
                               TextBlock{.text = "prev"}},
                },
                ModelMessage{.role = MessageRole::kUser, .content = "next"},
            },
        .tools = {tool_schema},
        .thinking = ThinkingLevel::kMax,
        .cache = CachePlan{.retention = CacheRetention::kLong,
                           .message_breakpoints = {2}},
    };
    const Status st =
        PumpTask(loop, runtime.Inference().Stream(req, col.Callback()));
    REQUIRE(st.has_value());
    CHECK(col.reasoning == "plan");
    CHECK(col.thinking_signature == "sig_ant");
    CHECK(col.text == "hello ant");
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].id == "tu_1");
    CHECK(col.calls[0].arguments == R"({"path":"a.cpp"})");
    CHECK(col.finish == FinishReason::kToolCalls);
    REQUIRE(col.usage.has_value());
    REQUIRE(col.usage->cost.has_value());
    CHECK(
        col.usage->cost->total ==
        doctest::Approx(1000 * 3.0 / 1e6 + 200 * 15.0 / 1e6 + 500 * 0.3 / 1e6));

    const auto body = ParseJson(captured.back().body);
    CHECK(body.get_object().at("model").get<std::string>() ==
          "claude-sonnet-4");
    // Clamped from kMax (32000) to kMedium (8192).
    CHECK(body.get_object()
              .at("thinking")
              .get_object()
              .at("budget_tokens")
              .get<double>() == doctest::Approx(8192));
  }

  // 2. OpenAI Responses: explicit free pricing yields $0.00 cost (distinct
  //    from unknown nullopt).
  {
    RichEventCollector col;
    InferenceRequest req{
        .model = "oai/gpt-5",
        .system = "sys",
        .messages = {ModelMessage{.role = MessageRole::kUser, .content = "go"}},
        .tools = {tool_schema},
        .thinking = ThinkingLevel::kHigh,
        .session_id = "sess-123",
    };
    const Status st =
        PumpTask(loop, runtime.Inference().Stream(req, col.Callback()));
    REQUIRE(st.has_value());
    CHECK(col.reasoning == "think-oai");
    CHECK(col.thinking_signature == "enc_sig_1");
    CHECK(col.text == "hello oai");
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].id == "fc_1");
    CHECK(col.calls[0].arguments == R"({"cmd":"ls"})");
    REQUIRE(col.usage.has_value());
    CHECK(col.usage->input == 400);
    CHECK(col.usage->cache_read == 100);
    CHECK(col.usage->reasoning == std::optional<std::int64_t>{40});
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->total == doctest::Approx(0.0));
  }

  // 3. Gemini Generate Content: schema sanitized, unknown pricing stays
  //    std::nullopt.
  {
    RichEventCollector col;
    InferenceRequest req{
        .model = "gem/gemini-2.5-pro",
        .system = "sys",
        .messages = {ModelMessage{.role = MessageRole::kUser, .content = "go"}},
        .tools = {tool_schema},
        .thinking = ThinkingLevel::kHigh,
    };
    const Status st =
        PumpTask(loop, runtime.Inference().Stream(req, col.Callback()));
    REQUIRE(st.has_value());
    CHECK(col.reasoning == "gem-plan");
    CHECK(col.thinking_signature == "gem_ts");
    CHECK(col.text == "hello gem");
    CHECK(col.text_signature == "gem_txt");
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].id == "gc_1");
    REQUIRE(col.usage.has_value());
    CHECK_FALSE(col.usage->cost.has_value());

    const auto body = ParseJson(captured.back().body);
    const auto& params = body.get_object()
                             .at("tools")
                             .get_array()[0]
                             .get_object()
                             .at("functionDeclarations")
                             .get_array()[0]
                             .get_object()
                             .at("parameters")
                             .get_object();
    CHECK_FALSE(params.contains("$schema"));
    CHECK_FALSE(params.contains("additionalProperties"));
  }

  // 4. OpenAI Chat Completions: thinking clamped kMax -> kMedium, unknown
  //    pricing stays std::nullopt.
  {
    RichEventCollector col;
    InferenceRequest req{
        .model = "gw/local-chat",
        .system = "sys",
        .messages = {ModelMessage{.role = MessageRole::kUser, .content = "go"}},
        .tools = {tool_schema},
        .thinking = ThinkingLevel::kMax,
        .session_id = "sess-compat",
    };
    const Status st =
        PumpTask(loop, runtime.Inference().Stream(req, col.Callback()));
    REQUIRE(st.has_value());
    CHECK(col.reasoning == "compat-think");
    CHECK(col.text == "hello compat");
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].id == "cc_1");
    CHECK(col.calls[0].arguments == R"({"cmd":"pwd"})");
    REQUIRE(col.usage.has_value());
    CHECK_FALSE(col.usage->cost.has_value());

    const auto body = ParseJson(captured.back().body);
    CHECK(body.get_object().at("reasoning_effort").get<std::string>() ==
          "medium");
  }
}

TEST_CASE(
    "ModelRuntime::FromConfig: structured errors, SSE/tool-arg overflow caps, "
    "millisecond idle_timeout with partial_output_emitted, and coroutine "
    "teardown cancellation") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  SUBCASE("structured HTTP error with Retry-After") {
    LoopbackHttpServer server(loop, [](std::string_view) {
      return HttpResponseScript{
          .status = 429,
          .status_text = "Too Many Requests",
          .headers = {{"content-type", "application/json"},
                      {"retry-after", "3"}},
          .chunks =
              {R"({"error":{"type":"rate_limit_error","message":"slow"}})"},
      };
    });
    REQUIRE(server.ok());
    RuntimeConfig cfg{};
    cfg.providers["ant"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kAnthropicMessages,
        .base_url = server.BaseUrl(),
        .api_key = "sk-ant",
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
    const Status st = PumpTask(
        loop, rt.Inference().Stream(InferenceRequest{.model = "ant/m"}, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kRateLimited);
    CHECK(st.error().retry_after_ms == 3000);
    CHECK_FALSE(st.error().partial_output_emitted);
  }

  SUBCASE("SSE and tool-argument overflow caps trigger kProtocolError") {
    LoopbackHttpServer server(loop, [](std::string_view) {
      return HttpResponseScript{
          .headers = {{"content-type", "text/event-stream"}},
          .chunks =
              {
                  "event: content_block_start\n"
                  "data: {\"type\":\"content_block_start\",\"index\":0,"
                  "\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_1\","
                  "\"name\":\"bash\"}}\n\n",
                  "event: content_block_delta\n"
                  "data: {\"type\":\"content_block_delta\",\"index\":0,"
                  "\"delta\":{\"type\":\"input_json_delta\","
                  "\"partial_json\":\"" +
                      std::string(200, 'x') + "\"}}\n\n",
              },
      };
    });
    REQUIRE(server.ok());
    RuntimeConfig cfg{};
    cfg.max_sse_buffer_bytes = 256;
    cfg.providers["ant"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kAnthropicMessages,
        .base_url = server.BaseUrl(),
        .api_key = "sk-ant",
    };
    // Make tool argument delta exceed 100 bytes cap while staying under line
    // length, or exceed max_sse_buffer_bytes directly.
    cfg.max_sse_buffer_bytes = 128;
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
    EventCollector col;
    const Status st =
        PumpTask(loop, rt.Inference().Stream(InferenceRequest{.model = "ant/m"},
                                             col.Callback()));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kProtocolError);
    CHECK(st.error().partial_output_emitted);
  }

  SUBCASE("millisecond idle_timeout tags partial_output_emitted accurately") {
    int mode = 0;
    LoopbackHttpServer server(loop, [&mode](std::string_view) {
      if (mode == 0) {
        // Stall before emitting any event.
        return HttpResponseScript{.hang = true};
      }
      if (mode == 1) {
        // Emit one event, then stall past idle_timeout.
        return HttpResponseScript{
            .headers = {{"content-type", "text/event-stream"}},
            .chunks =
                {
                    "data: "
                    "{\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n",
                    "data: [DONE]\n\n",
                },
            .chunk_delays_ms = {0, 400},
        };
      }
      // Emit chunks faster than idle_timeout -> succeeds.
      return HttpResponseScript{
          .headers = {{"content-type", "text/event-stream"}},
          .chunks =
              {
                  "data: {\"choices\":[{\"delta\":{\"content\":\"a\"}}]}\n\n",
                  "data: {\"choices\":[{\"delta\":{\"content\":\"b\"}}]}\n\n",
                  "data: [DONE]\n\n",
              },
          .chunk_delays_ms = {10, 20, 20},
      };
    });
    REQUIRE(server.ok());
    RuntimeConfig cfg{};
    cfg.idle_timeout = std::chrono::milliseconds{80};
    cfg.providers["gw"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = server.BaseUrl(),
        .api_key = "sk-gw",
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    // Mode 0: idle timeout with zero emitted output.
    mode = 0;
    {
      EventCollector col;
      const Status st = PumpTask(
          loop, rt.Inference().Stream(InferenceRequest{.model = "gw/m"},
                                      col.Callback()));
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kTimeout);
      CHECK_FALSE(st.error().partial_output_emitted);
    }

    // Mode 1: idle timeout after partial output.
    mode = 1;
    {
      EventCollector col;
      const Status st = PumpTask(
          loop, rt.Inference().Stream(InferenceRequest{.model = "gw/m"},
                                      col.Callback()));
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kTimeout);
      CHECK(st.error().partial_output_emitted);
      CHECK(col.text == "hi");
    }

    // Mode 2: steady stream rearms idle timer and succeeds.
    mode = 2;
    {
      EventCollector col;
      const Status st = PumpTask(
          loop, rt.Inference().Stream(InferenceRequest{.model = "gw/m"},
                                      col.Callback()));
      REQUIRE(st.has_value());
      CHECK(col.text == "ab");
    }
  }

  SUBCASE(
      "coroutine teardown, CancelToken, and owner destruction abort hanging "
      "HTTP transfer") {
    LoopbackHttpServer server(loop, [](std::string_view) {
      return HttpResponseScript{.hang = true};
    });
    REQUIRE(server.ok());
    RuntimeConfig cfg{};
    cfg.providers["gw"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = server.BaseUrl(),
        .api_key = "sk-gw",
    };

    // 1. Coroutine teardown cancellation.
    {
      ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
      auto op = pike::StartTask(
          loop, rt.Inference().Stream(InferenceRequest{.model = "gw/m"}, {}),
          [](Status) {});
      CHECK(http.InFlightCount() == 1);
      op.Cancel();
      CHECK(http.InFlightCount() == 0);
    }

    // 2. Cooperative CancelToken cancellation (storing Task across temporary
    //    InferenceView destruction to exercise view-lifetime safety).
    {
      ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
      CancelSource cancel;
      Task<Status> stored_task = rt.Inference().Stream(
          InferenceRequest{.model = "gw/m"}, {}, cancel.Token());
      std::optional<Status> outcome;
      auto op =
          pike::StartTask(loop, std::move(stored_task),
                          [&outcome](Status st) { outcome = std::move(st); });
      CHECK(http.InFlightCount() == 1);
      cancel.Cancel();
      auto pumped =
          loop.RunUntil(op.op, EventLoop::Now() + std::chrono::seconds{2});
      REQUIRE(pumped.has_value());
      REQUIRE(outcome.has_value());
      REQUIRE_FALSE(outcome->has_value());
      CHECK(outcome->error().code == ErrorCode::kCancelled);
      CHECK(http.InFlightCount() == 0);
    }

    // 3. Refresh cancellation via CancelToken and coroutine teardown.
    {
      ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
      CancelSource cancel;
      std::optional<pike::Result<CatalogRefreshReport>> outcome;
      auto op = pike::StartTask(
          loop,
          rt.Catalog().Refresh(CatalogRefreshOptions{.provider = "gw"},
                               cancel.Token()),
          [&outcome](pike::Result<CatalogRefreshReport> r) {
            outcome = std::move(r);
          });
      CHECK(http.InFlightCount() == 1);
      cancel.Cancel();
      auto pumped =
          loop.RunUntil(op.op, EventLoop::Now() + std::chrono::seconds{2});
      REQUIRE(pumped.has_value());
      REQUIRE(outcome.has_value());
      REQUIRE_FALSE(outcome->has_value());
      CHECK(outcome->error().code == ErrorCode::kCancelled);
      CHECK(http.InFlightCount() == 0);

      // Teardown cancellation of hanging Refresh task.
      auto op2 = pike::StartTask(
          loop, rt.Catalog().Refresh(CatalogRefreshOptions{.provider = "gw"}),
          [](pike::Result<CatalogRefreshReport>) {});
      CHECK(http.InFlightCount() == 1);
      op2.Cancel();
      CHECK(http.InFlightCount() == 0);
    }
  }
}

TEST_CASE(
    "ModelRuntime::Catalog: four-tier provenance merge, ETag 304/TTL cache, "
    "record_trace = false on refresh, invalid protocol, selection/cycling, and "
    "WeakHandle SubscribeUpdated") {
  TempDir tmp;
  const std::string cache_path = tmp.Path() + "/model-catalog-cache.json";
  const std::string trace_path = tmp.Path() + "/pike-trace.sse";

  ScopedEnv anthropic_key{"ANTHROPIC_API_KEY"};
  ScopedEnv openai_key{"OPENAI_API_KEY"};
  ScopedEnv gemini_key{"GEMINI_API_KEY"};
  ScopedEnv google_key{"GOOGLE_API_KEY"};
  ScopedEnv openrouter_key{"OPENROUTER_API_KEY"};
  ScopedEnv trace_env("PIKE_TRACE", trace_path.c_str());

  EventLoop loop;
  auto http_res = HttpClient::Create(loop);
  REQUIRE(http_res.has_value());
  HttpClient& http = *http_res;
  REQUIRE(http.Tracing());

  int models_requests = 0;
  std::string last_if_none_match;
  LoopbackHttpServer server(loop, [&](std::string_view raw) -> HttpResponseScript {
    auto req = ParseRecordedRequest(raw);
    if (req.target == "/v1/models") {
      ++models_requests;
      last_if_none_match = req.Header("if-none-match");
      if (last_if_none_match == "\"etag-v1\"") {
        return HttpResponseScript{
            .status = 304,
            .status_text = "Not Modified",
            .headers = {{"etag", "\"etag-v1\""}},
        };
      }
      return HttpResponseScript{
          .headers = {{"content-type", "application/json"},
                      {"etag", "\"etag-v1\""}},
          .chunks =
              {
                  R"({"data":[)"
                  R"({"id":"claude-sonnet-4","name":"Sonnet 4","context_length":200000,)"
                  R"("pricing":{"prompt":"0.000003","completion":"0.000015"}},)"
                  R"({"id":"custom-mystery","name":"Mystery Model"})"
                  R"(]})",
              },
      };
    }
    if (req.target == "/v1/chat/completions") {
      return HttpResponseScript{
          .headers = {{"content-type", "text/event-stream"}},
          .chunks =
              {
                  "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},"
                  "\"finish_reason\":\"stop\"}]}\n\n",
                  "data: [DONE]\n\n",
              },
      };
    }
    return HttpResponseScript{.status = 404};
  });
  REQUIRE(server.ok());

  std::int64_t fake_now = 1'700'000'000;
  auto make_config = [&]() {
    RuntimeConfig cfg{};
    cfg.cache_path = cache_path;
    cfg.cache_ttl = std::chrono::seconds{600};
    cfg.clock = [&fake_now]() { return fake_now; };
    cfg.providers["gw"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = server.BaseUrl(),
        .api_key = "sk-gw",
    };
    // Invalid protocol route alongside valid `gw`: never guessed, marked
    // unready with diagnostic, while `gw` stays operational.
    cfg.providers["bad"] = ProviderRouteConfig{
        .protocol = std::nullopt,
        .protocol_name = "bogus_wire",
        .base_url = "https://bad.example.com",
        .api_key = "sk-bad",
    };
    cfg.declared_models["gw"] = {
        DeclaredModelEntry{
            .id = "claude-sonnet-4",
            .context_window = 250'000,  // Declared overrides discovered 200K.
        },
        DeclaredModelEntry{
            .id = "free-local",
            .pricing = ModelPricing{},  // Explicit free ($0.00).
        },
    };
    return cfg;
  };

  ModelRuntime rt = ModelRuntime::FromConfig(http, make_config());

  // Invalid protocol status & diagnostics without disrupting valid route `gw`.
  const auto bad_status = rt.Catalog().FindProvider("bad");
  REQUIRE(bad_status.has_value());
  CHECK_FALSE(bad_status->protocol.has_value());
  CHECK(bad_status->protocol_name == "bogus_wire");
  CHECK_FALSE(bad_status->ready);
  CHECK_FALSE(bad_status->missing_reason.empty());
  CHECK_FALSE(rt.Catalog().Diagnostics().empty());

  CHECK_FALSE(rt.Catalog().ValidateModel("bad/m").has_value());
  CHECK(rt.Catalog().ValidateModel("bad/m").error().code ==
        ErrorCode::kInvalidArgument);
  const Status bad_stream = PumpTask(
      loop, rt.Inference().Stream(InferenceRequest{.model = "bad/m"}, {}));
  REQUIRE_FALSE(bad_stream.has_value());
  CHECK(bad_stream.error().code == ErrorCode::kInvalidArgument);

  // Wire info, prefix extraction, ready check.
  CHECK(rt.Catalog().HasReadyProvider());
  CHECK_FALSE(rt.Catalog().IsOffline());
  const auto gw_wire = rt.Catalog().ResolveWireInfo("gw");
  CHECK(gw_wire.api == "openai-completions");
  CHECK(gw_wire.base_url == server.BaseUrl());
  CHECK(rt.Catalog().ExtractProviderPrefix("gw/claude-sonnet-4:high") == "gw");

  // SubscribeUpdated fires on refresh and supports re-entrant unsubscription.
  int sub1_calls = 0;
  int sub2_calls = 0;
  CatalogSubscription sub1;
  CatalogSubscription sub2;
  sub1 = rt.Catalog().SubscribeUpdated([&]() {
    ++sub1_calls;
    sub2.Reset();  // Re-entrant removal of sibling subscriber mid-broadcast.
  });
  sub2 = rt.Catalog().SubscribeUpdated([&]() { ++sub2_calls; });

  // First Refresh: live 200 OK discovery, saves cache, broadcasts update,
  // and does NOT record into PIKE_TRACE (`record_trace = false`).
  {
    const auto rep = PumpTask(
        loop, rt.Catalog().Refresh(CatalogRefreshOptions{.provider = "gw"}));
    REQUIRE(rep.has_value());
    REQUIRE(rep->providers.size() == 1);
    CHECK(rep->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    CHECK(models_requests == 1);
    CHECK(sub1_calls == 1);
    CHECK(sub2_calls == 0);

    // PIKE_TRACE file must remain completely empty after `/v1/models` refresh!
    const auto trace_after_refresh = pike::ReadFileToString(trace_path);
    REQUIRE(trace_after_refresh.has_value());
    CHECK(trace_after_refresh->empty());
  }

  // DefaultModel reflects active/selected default route.
  CHECK(rt.Catalog().DefaultModel() == "gw/claude-sonnet-4");

  // Four-tier provenance merge verification:
  // - `claude-sonnet-4`: declared context_window (250K) overrides discovered
  //   (200K); discovered pricing stays `kDiscovered`; heuristic reasoning fills
  //   absent reasoning (`kHeuristic`).
  const auto sonnet = rt.Catalog().ResolveModel("gw/claude-sonnet-4");
  REQUIRE(sonnet.has_value());
  CHECK(sonnet->context_window == 250'000);
  CHECK(sonnet->context_window_provenance == MetadataProvenance::kDeclared);
  REQUIRE(sonnet->pricing.has_value());
  CHECK(sonnet->pricing_provenance == MetadataProvenance::kDiscovered);
  CHECK(sonnet->SupportsReasoning());
  CHECK(sonnet->reasoning_provenance == MetadataProvenance::kHeuristic);

  // - `custom-mystery`: unknown pricing stays std::nullopt (`kUnknown`).
  const auto mystery = rt.Catalog().ResolveModel("gw/custom-mystery");
  REQUIRE(mystery.has_value());
  CHECK_FALSE(mystery->pricing.has_value());
  CHECK(mystery->pricing_provenance == MetadataProvenance::kUnknown);

  // - `free-local`: explicit free pricing is engaged with IsFree() == true.
  const auto free_model = rt.Catalog().ResolveModel("gw/free-local");
  REQUIRE(free_model.has_value());
  REQUIRE(free_model->pricing.has_value());
  CHECK(free_model->pricing->IsFree());
  CHECK(free_model->pricing_provenance == MetadataProvenance::kDeclared);

  // Fresh cache skips HTTP; advancing past TTL sends If-None-Match -> 304.
  {
    const auto fresh = PumpTask(
        loop, rt.Catalog().Refresh(CatalogRefreshOptions{.provider = "gw"}));
    REQUIRE(fresh.has_value());
    CHECK(fresh->providers[0].outcome == ProviderRefreshOutcome::kSkippedFresh);
    CHECK(models_requests == 1);

    fake_now += 700;  // Exceed 600s TTL.
    CHECK(rt.Catalog().IsProviderCacheStale("gw"));
    const auto reval = PumpTask(
        loop, rt.Catalog().Refresh(CatalogRefreshOptions{.provider = "gw"}));
    REQUIRE(reval.has_value());
    CHECK(reval->providers[0].outcome == ProviderRefreshOutcome::kNotModified);
    CHECK(last_if_none_match == "\"etag-v1\"");
    CHECK(models_requests == 2);
    CHECK_FALSE(rt.Catalog().IsProviderCacheStale("gw"));
  }

  // Subsequent inference stream DOES record to PIKE_TRACE (`record_trace =
  // true`).
  {
    const Status st = PumpTask(
        loop, rt.Inference().Stream(
                  InferenceRequest{.model = "gw/claude-sonnet-4"}, {}));
    REQUIRE(st.has_value());
    const auto trace_bytes = pike::ReadFileToString(trace_path);
    REQUIRE(trace_bytes.has_value());
    CHECK(trace_bytes->find("/v1/chat/completions") != std::string::npos);
    CHECK(trace_bytes->find("/v1/models") == std::string::npos);
  }

  // Selection, filtering, scoped models, model cycling, thinking cycling.
  {
    const auto filtered = rt.Catalog().FilterModels("sonnet");
    REQUIRE(filtered.size() == 1);
    CHECK(filtered[0].id == "claude-sonnet-4");

    const auto selected = rt.Catalog().SelectModel("gw/claude-sonnet-4");
    REQUIRE(selected.has_value());
    REQUIRE(selected->has_value());
    CHECK((*selected)->id == "claude-sonnet-4");

    const auto sel = rt.Catalog().ResolveSelection(SelectionSpec{
        .model_pattern = "sonnet:high",
        .scope_patterns = {"gw/claude-sonnet-4:medium", "gw/free-local"},
    });
    REQUIRE(sel.has_value());
    REQUIRE(sel->model.has_value());
    CHECK(sel->model->id == "claude-sonnet-4");
    CHECK(sel->thinking_level == ThinkingLevel::kHigh);
    REQUIRE(sel->scoped_models.size() == 2);

    rt.Catalog().SetScopedModels(sel->scoped_models);
    CHECK(rt.Catalog().ScopedModels().size() == 2);

    // Cycle forward from sonnet -> free-local (clamps thinking to kOff).
    const auto next = rt.Catalog().PlanModelCycle("gw/claude-sonnet-4",
                                                  ThinkingLevel::kHigh, false);
    REQUIRE(next.has_value());
    CHECK(next->model.id == "free-local");
    CHECK(next->is_scoped);
    CHECK(next->effective_thinking == ThinkingLevel::kOff);
    CHECK(next->set_thinking == ThinkingLevel::kOff);

    // Cycle backward from free-local -> sonnet (applies pinned :medium).
    const auto prev =
        rt.Catalog().PlanModelCycle("gw/free-local", ThinkingLevel::kOff, true);
    REQUIRE(prev.has_value());
    CHECK(prev->model.id == "claude-sonnet-4");
    CHECK(prev->set_thinking == ThinkingLevel::kMedium);

    // Thinking cycling on reasoning vs non-reasoning model.
    const auto next_think = rt.Catalog().PlanThinkingCycle("gw/claude-sonnet-4",
                                                           ThinkingLevel::kOff);
    REQUIRE(next_think.has_value());
    CHECK(*next_think == ThinkingLevel::kMinimal);
    CHECK_FALSE(rt.Catalog()
                    .PlanThinkingCycle("gw/free-local", ThinkingLevel::kOff)
                    .has_value());
    CHECK(rt.Catalog().AvailableThinkingLevels("gw/free-local").size() == 1);
  }

  // Reopening a second runtime from disk cache loads `kCached` provenance with
  // zero network I/O when offline.
  {
    RuntimeConfig offline_cfg = make_config();
    offline_cfg.offline = true;
    ModelRuntime offline_rt =
        ModelRuntime::FromConfig(http, std::move(offline_cfg));
    CHECK(offline_rt.Catalog().IsOffline());
    CHECK(offline_rt.Catalog().LastCacheLoadReport().loaded);
    const auto cached_mystery =
        offline_rt.Catalog().ResolveModel("gw/custom-mystery");
    REQUIRE(cached_mystery.has_value());
    CHECK(cached_mystery->provenance == MetadataProvenance::kCached);

    const int before = models_requests;
    const auto off_rep = PumpTask(loop, offline_rt.Catalog().Refresh());
    REQUIRE(off_rep.has_value());
    CHECK(models_requests == before);
  }

  // CatalogSubscription survives moving ModelRuntime and is a safe no-op if
  // destroyed AFTER ModelRuntime.
  CatalogSubscription dangling_sub;
  {
    ModelRuntime orig_rt = ModelRuntime::FromConfig(http, make_config());
    int moved_calls = 0;
    dangling_sub =
        orig_rt.Catalog().SubscribeUpdated([&moved_calls]() { ++moved_calls; });
    ModelRuntime moved_rt = std::move(orig_rt);
    const auto rep =
        PumpTask(loop, moved_rt.Catalog().Refresh(CatalogRefreshOptions{
                           .provider = "gw", .force_refresh = true}));
    REQUIRE(rep.has_value());
    CHECK(moved_calls == 1);
    CHECK(static_cast<bool>(dangling_sub));
  }
  dangling_sub.Reset();
  CHECK_FALSE(static_cast<bool>(dangling_sub));
}
