#include "JsonContractChecks.hpp"
#include "TestDsl.hpp"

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
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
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
using pike::test::DriveTask;
using pike::test::IsolatedProviderEnv;
using pike::test::RunTaskSync;
using pike::test::StreamEventCollector;
namespace sse = pike::test::sse;

}  // namespace

TEST_CASE(
    "ProviderTypes: stateless protocol wire names, presets, validation, and "
    "model-family prefix inference") {
  SUBCASE("wire API names and default base URLs for all four protocols") {
    constexpr std::tuple<ProviderProtocol, std::string_view, std::string_view>
        kProtos[] = {
            {ProviderProtocol::kAnthropicMessages, "anthropic-messages",
             "https://api.anthropic.com"},
            {ProviderProtocol::kOpenAiResponses, "openai-responses",
             "https://api.openai.com"},
            {ProviderProtocol::kGeminiGenerateContent, "google-generative-ai",
             "https://generativelanguage.googleapis.com"},
            {ProviderProtocol::kOpenAiChatCompletions, "openai-completions",
             "https://openrouter.ai/api/v1"},
    };
    for (const auto& [proto, api_name, base_url] : kProtos) {
      CAPTURE(api_name);
      CHECK(pike::ai::ProtocolWireApiName(proto) == api_name);
      CHECK(pike::ai::DefaultBaseUrlForProtocol(proto) == base_url);
    }
  }

  SUBCASE("provider presets lookup") {
    const auto presets = pike::ai::ProviderPresets();
    REQUIRE(presets.size() == 4);
    struct PresetSpec {
      std::string_view name;
      ProviderProtocol protocol;
      std::string_view primary_env;
      std::string_view fallback_env;
    };
    constexpr PresetSpec kExpected[] = {
        {"anthropic", ProviderProtocol::kAnthropicMessages, "ANTHROPIC_API_KEY",
         ""},
        {"openai", ProviderProtocol::kOpenAiResponses, "OPENAI_API_KEY", ""},
        {"gemini", ProviderProtocol::kGeminiGenerateContent, "GEMINI_API_KEY",
         "GOOGLE_API_KEY"},
        {"openrouter", ProviderProtocol::kOpenAiChatCompletions,
         "OPENROUTER_API_KEY", ""},
    };
    for (const auto& spec : kExpected) {
      CAPTURE(spec.name);
      const auto* preset = pike::ai::FindProviderPreset(spec.name);
      REQUIRE(preset != nullptr);
      CHECK(preset->protocol == spec.protocol);
      CHECK(preset->primary_api_key_env == spec.primary_env);
      CHECK(preset->fallback_api_key_env == spec.fallback_env);
    }
    CHECK(pike::ai::FindProviderPreset("unknown_vendor") == nullptr);
  }

  SUBCASE("provider name and env var name validation") {
    constexpr std::pair<std::string_view, bool> kProviderNames[] = {
        {"my-gw_1.local", true},
        {"", false},
        {" lead", false},
        {"bad/name", false},
    };
    for (const auto& [name, valid] : kProviderNames) {
      CAPTURE(name);
      CHECK(pike::ai::ValidateProviderName(name).has_value() == valid);
    }

    constexpr std::pair<std::string_view, bool> kEnvNames[] = {
        {"MY_API_KEY_2", true},
        {"", false},
        {"1STARTS_DIGIT", false},
        {"BAD-DASH", false},
    };
    for (const auto& [name, valid] : kEnvNames) {
      CAPTURE(name);
      CHECK(pike::ai::ValidateEnvVarName(name).has_value() == valid);
    }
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

    for (std::string_view bad_url :
         {"ftp://host", "https://", "https://a b.com"}) {
      CAPTURE(bad_url);
      CHECK_FALSE(pike::ai::ValidateAndNormalizeUrl(bad_url).has_value());
    }
  }

  SUBCASE("default protocol inference and model-family preset inference") {
    constexpr std::tuple<std::string_view, std::string_view, ProviderProtocol>
        kDefaultProtos[] = {
            {"anthropic", "https://custom.local",
             ProviderProtocol::kAnthropicMessages},
            {"custom", "https://api.openai.com/v1",
             ProviderProtocol::kOpenAiResponses},
            {"custom", "https://generativelanguage.googleapis.com",
             ProviderProtocol::kGeminiGenerateContent},
            {"custom", "http://127.0.0.1:8000",
             ProviderProtocol::kOpenAiChatCompletions},
    };
    for (const auto& [provider, url, expected] : kDefaultProtos) {
      CAPTURE(provider);
      CAPTURE(url);
      CHECK(pike::ai::InferDefaultProtocol(provider, url) == expected);
    }

    constexpr std::pair<std::string_view, std::string_view> kPresets[] = {
        {"claude-sonnet-4-6", "anthropic"},
        {"GPT-5.2", "openai"},
        {"o3-mini", "openai"},
        {"codex-mini", "openai"},
        {"gemini-2.5-pro", "gemini"},
        {"llama-3.3-70b", ""},
    };
    for (const auto& [model_id, expected] : kPresets) {
      CAPTURE(model_id);
      CHECK(pike::ai::InferProviderPresetFromModelId(model_id) == expected);
    }
  }
}

TEST_CASE(
    "ModelRuntime::CreateMock: builders, SSE replay, and RecordedRequests "
    "without EventLoop or HttpClient") {
  const auto sse = pike::ReadFileToString(
      std::string{pike::test::TestFixtureDir()} + "/mock_openai_hello.sse");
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
    StreamEventCollector col;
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
    StreamEventCollector col;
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
    StreamEventCollector col;
    auto runner = DriveTask(runtime.Inference().Stream(
        InferenceRequest{.model = "mock-fast"}, col.Callback()));
    REQUIRE(runner.Done());
    REQUIRE(runner.TakeOutcome().has_value());
    CHECK(col.text == "Hello, world \xf0\x9f\x8e\x89");
    CHECK(col.finish == FinishReason::kStop);
  }

  // Turn 3: MockTurn::Fail
  {
    StreamEventCollector col;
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
    StreamEventCollector col;
    auto runner = DriveTask(runtime.Inference().Stream(
        InferenceRequest{.model = "mock"}, col.Callback()));
    REQUIRE(runner.Done());
    REQUIRE(runner.TakeOutcome().has_value());
    CHECK(col.text == "scripted-turn-0");
  }

  // Turn 1 suspends mid-flight, emits deltas, then finishes with error
  // (tagging partial_output_emitted automatically).
  {
    StreamEventCollector col;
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
    StreamEventCollector col;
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
    StreamEventCollector col;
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
using pike::ai::ImageBlock;
using pike::ai::InputModality;
using pike::ai::MessageRole;
using pike::ai::MetadataProvenance;
using pike::ai::ModelPricing;
using pike::ai::ProviderAuthSource;
using pike::ai::ProviderRefreshOutcome;
using pike::ai::ProviderRouteConfig;
using pike::ai::RuntimeConfig;
using pike::ai::ScopedModel;
using pike::ai::SelectionSpec;
using pike::ai::TextBlock;
using pike::ai::TextSignature;
using pike::ai::ThinkingBlock;
using pike::ai::ThinkingSignature;
using pike::ai::ToolCallDelta;
using pike::ai::ToolSchema;
using pike::ai::ToolUseBlock;
using pike::test::ParseJson;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;
using pike::testing::ParseRecordedRequest;
using pike::testing::RecordedHttpRequest;

}  // namespace

TEST_CASE(
    "ModelRuntime::FromConfig: all four wire protocols encode requests, stream "
    "deltas/reasoning/tools, clamp thinking, and compute pricing") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  std::vector<RecordedHttpRequest> captured;
  LoopbackHttpServer server(loop, [&](std::string_view raw) -> HttpResponseScript {
    auto parsed = ParseRecordedRequest(raw);
    captured.push_back(parsed);
    if (parsed.target == "/v1/messages") {
      constexpr std::string_view kToolParts[] = {R"({"path":)", R"("a.cpp"})"};
      return sse::StreamBuilder{}
          .AnthropicMessageStart(1000, 500)
          .AnthropicThinking(0, "plan", "sig_ant")
          .AnthropicText(1, "hello ant")
          .AnthropicToolUse(2, "tu_1", "read", kToolParts)
          .AnthropicMessageDelta("tool_use", 200)
          .AnthropicMessageStop()
          .Response();
    }
    if (parsed.target == "/v1/responses") {
      return sse::StreamBuilder{}
          .ResponsesReasoningDelta("think-oai")
          .ResponsesReasoningDone(0, "enc_sig_1")
          .ResponsesTextDelta("hello oai")
          .ResponsesFunctionCallAdded(1, "fc_1", "bash")
          .ResponsesFunctionCallArgsDelta(1, R"({"cmd":"ls"})")
          .ResponsesFunctionCallDone(1, "fc_1", "bash")
          .ResponsesCompleted(
              R"({"usage":{"input_tokens":500,"output_tokens":100,"input_tokens_details":{"cached_tokens":100},"output_tokens_details":{"reasoning_tokens":40}}})")
          .Response();
    }
    if (parsed.target ==
        "/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse") {
      return sse::StreamBuilder{}
          .GeminiCandidate(
              R"([{"thought":true,"text":"gem-plan","thoughtSignature":"gem_ts"},{"text":"hello gem","thoughtSignature":"gem_txt"},{"functionCall":{"id":"gc_1","name":"read","args":{"path":"x"}}}])",
              "STOP",
              R"({"promptTokenCount":300,"candidatesTokenCount":50,"cachedContentTokenCount":50,"thoughtsTokenCount":20})")
          .Response();
    }
    if (parsed.target == "/v1/chat/completions") {
      return sse::StreamBuilder{}
          .ChatToolCallDelta(0, "cc_1", "bash", R"({"cmd":"pwd"})",
                             "hello compat", "compat-think")
          .ChatDelta({}, {}, "tool_calls",
                     R"({"prompt_tokens":400,"completion_tokens":100})")
          .ChatDone()
          .Response();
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
    StreamEventCollector col;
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
        RunTaskSync(loop, runtime.Inference().Stream(req, col.Callback()));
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
    CHECK(body.GetString("model") == "claude-sonnet-4");
    // Clamped from kMax (32000) to kMedium (8192).
    const auto budget =
        pike::test::RequireField(body, "thinking").GetDouble("budget_tokens");
    REQUIRE(budget.has_value());
    CHECK(*budget == doctest::Approx(8192));
  }

  // 2. OpenAI Responses: explicit free pricing yields $0.00 cost (distinct
  //    from unknown nullopt).
  {
    StreamEventCollector col;
    InferenceRequest req{
        .model = "oai/gpt-5",
        .system = "sys",
        .messages = {ModelMessage{.role = MessageRole::kUser, .content = "go"}},
        .tools = {tool_schema},
        .thinking = ThinkingLevel::kHigh,
        .session_id = "sess-123",
    };
    const Status st =
        RunTaskSync(loop, runtime.Inference().Stream(req, col.Callback()));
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
    StreamEventCollector col;
    InferenceRequest req{
        .model = "gem/gemini-2.5-pro",
        .system = "sys",
        .messages = {ModelMessage{.role = MessageRole::kUser, .content = "go"}},
        .tools = {tool_schema},
        .thinking = ThinkingLevel::kHigh,
    };
    const Status st =
        RunTaskSync(loop, runtime.Inference().Stream(req, col.Callback()));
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
    const auto& params = pike::test::RequireField(
        pike::test::RequireAt(
            pike::test::RequireField(
                pike::test::RequireAt(pike::test::RequireField(body, "tools"),
                                      0U),
                "functionDeclarations"),
            0U),
        "parameters");
    CHECK_FALSE(params.Contains("$schema"));
    CHECK_FALSE(params.Contains("additionalProperties"));
  }

  // 4. OpenAI Chat Completions: thinking clamped kMax -> kMedium, unknown
  //    pricing stays std::nullopt.
  {
    StreamEventCollector col;
    InferenceRequest req{
        .model = "gw/local-chat",
        .system = "sys",
        .messages = {ModelMessage{.role = MessageRole::kUser, .content = "go"}},
        .tools = {tool_schema},
        .thinking = ThinkingLevel::kMax,
        .session_id = "sess-compat",
    };
    const Status st =
        RunTaskSync(loop, runtime.Inference().Stream(req, col.Callback()));
    REQUIRE(st.has_value());
    CHECK(col.reasoning == "compat-think");
    CHECK(col.text == "hello compat");
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].id == "cc_1");
    CHECK(col.calls[0].arguments == R"({"cmd":"pwd"})");
    REQUIRE(col.usage.has_value());
    CHECK_FALSE(col.usage->cost.has_value());

    const auto body = ParseJson(captured.back().body);
    CHECK(body.GetString("reasoning_effort") == "medium");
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
    const Status st = RunTaskSync(
        loop, rt.Inference().Stream(InferenceRequest{.model = "ant/m"}, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kRateLimited);
    CHECK(st.error().retry_after_ms == 3000);
    CHECK_FALSE(st.error().partial_output_emitted);
  }

  SUBCASE("SSE and tool-argument overflow caps trigger kProtocolError") {
    const std::string big_part(200, 'x');
    LoopbackHttpServer server(loop, [&big_part](std::string_view) {
      const std::string_view parts[] = {big_part};
      return sse::StreamBuilder{}
          .AnthropicToolUse(0, "tu_1", "bash", parts, /*emit_stop=*/false)
          .Response();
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
    StreamEventCollector col;
    const Status st = RunTaskSync(
        loop, rt.Inference().Stream(InferenceRequest{.model = "ant/m"},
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
        return sse::StreamBuilder{}.ChatDelta("hi").ChatDone().Response(
            {0, 400});
      }
      // Emit chunks faster than idle_timeout -> succeeds.
      return sse::StreamBuilder{}
          .ChatDelta("a")
          .ChatDelta("b")
          .ChatDone()
          .Response({10, 20, 20});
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
      StreamEventCollector col;
      const Status st = RunTaskSync(
          loop, rt.Inference().Stream(InferenceRequest{.model = "gw/m"},
                                      col.Callback()));
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kTimeout);
      CHECK_FALSE(st.error().partial_output_emitted);
    }

    // Mode 1: idle timeout after partial output.
    mode = 1;
    {
      StreamEventCollector col;
      const Status st = RunTaskSync(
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
      StreamEventCollector col;
      const Status st = RunTaskSync(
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

  IsolatedProviderEnv env;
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
      return sse::OpenAiChatReply("ok");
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
  const Status bad_stream = RunTaskSync(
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
    const auto rep = RunTaskSync(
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
    const auto fresh = RunTaskSync(
        loop, rt.Catalog().Refresh(CatalogRefreshOptions{.provider = "gw"}));
    REQUIRE(fresh.has_value());
    CHECK(fresh->providers[0].outcome == ProviderRefreshOutcome::kSkippedFresh);
    CHECK(models_requests == 1);

    fake_now += 700;  // Exceed 600s TTL.
    CHECK(rt.Catalog().IsProviderCacheStale("gw"));
    const auto reval = RunTaskSync(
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
    const Status st = RunTaskSync(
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
    const auto off_rep = RunTaskSync(loop, offline_rt.Catalog().Refresh());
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
        RunTaskSync(loop, moved_rt.Catalog().Refresh(CatalogRefreshOptions{
                              .provider = "gw", .force_refresh = true}));
    REQUIRE(rep.has_value());
    CHECK(moved_calls == 1);
    CHECK(static_cast<bool>(dangling_sub));
  }
  dangling_sub.Reset();
  CHECK_FALSE(static_cast<bool>(dangling_sub));
}

TEST_CASE(
    "ProviderTypes: IsLoopbackUrl boundaries and MetadataProvenance "
    "round-trips") {
  SUBCASE("IsLoopbackUrl strictly parses host and delimiter boundaries") {
    for (std::string_view ok : {
             "http://localhost",
             "http://localhost:8080/v1",
             "https://LOCALHOST:8443/v1",
             "http://localhost?foo=bar",
             "http://127.0.0.1",
             "http://127.0.0.1:11434/v1",
             "https://127.0.0.1:8443",
             "http://[::1]",
             "http://[::1]:8080/v1",
             "https://[::1]:8443/v1",
         }) {
      CAPTURE(ok);
      CHECK(pike::ai::IsLoopbackUrl(ok));
    }
    for (std::string_view bad : {
             "",
             "http://localhost.evil.com/v1",
             "https://localhost.evil.com:8080/v1",
             "http://127.0.0.1.evil.com/v1",
             "http://127.0.0.10:8080/v1",
             "http://localhost@evil.com/v1",
             "http://[::1].evil.com/v1",
             "http://[::1]evil/v1",
             "http://192.168.1.5:8080/v1",
             "https://api.openai.com/v1",
             "ftp://localhost:8080/v1",
         }) {
      CAPTURE(bad);
      CHECK_FALSE(pike::ai::IsLoopbackUrl(bad));
    }
  }

  SUBCASE("MetadataProvenance names round-trip case-insensitively") {
    for (const auto& [p, name] :
         std::vector<std::pair<MetadataProvenance, std::string_view>>{
             {MetadataProvenance::kUnknown, "unknown"},
             {MetadataProvenance::kDeclared, "declared"},
             {MetadataProvenance::kDiscovered, "discovered"},
             {MetadataProvenance::kCached, "cached"},
             {MetadataProvenance::kHeuristic, "heuristic"},
         }) {
      CAPTURE(name);
      CHECK(pike::ai::MetadataProvenanceName(p) == name);
      CHECK(pike::ai::ParseMetadataProvenance(
                p == MetadataProvenance::kDiscovered ? "DISCOVERED" : name) ==
            p);
    }
    CHECK_FALSE(pike::ai::ParseMetadataProvenance("bogus").has_value());
  }
}

TEST_CASE(
    "ModelRuntime::CreateMock: rich SSE replay, partial failure tagging, "
    "exhaustion, MockScriptFromEnv, and PIKE_MOCK_CAPTURE_DIR") {
  SUBCASE("replays reasoning, signatures, and provider cost from SSE fixture") {
    const auto rich =
        pike::ReadFileToString(std::string{pike::test::TestFixtureDir()} +
                               "/mock_openai_reasoning_usage.sse");
    REQUIRE(rich.has_value());
    ModelRuntime rt = ModelRuntime::CreateMock(MockScript{.sse_replay = *rich});
    std::vector<StreamEvent> events;
    auto runner = DriveTask(rt.Inference().Stream(
        {}, [&](const StreamEvent& e) { events.push_back(e); }));
    REQUIRE(runner.Done());
    REQUIRE(runner.TakeOutcome().has_value());
    REQUIRE(events.size() == 6);
    CHECK(std::get<ReasoningDelta>(events[0]).text ==
          "Checking the image and files. ");
    CHECK(std::get<ThinkingSignature>(events[1]).signature ==
          "sig_think_opaque_v2");
    CHECK(std::get<TextDelta>(events[2]).text == "All clear.");
    CHECK(std::get<TextSignature>(events[3]).signature == "sig_text_opaque_v2");
    const auto& u = std::get<TokenUsage>(events[5]);
    CHECK(u.input == 100);
    CHECK(u.cache_read == 900);
    CHECK(u.cache_write_1h == std::optional<std::uint64_t>{50});
    CHECK(u.reasoning == std::optional<std::uint64_t>{30});
    REQUIRE(u.cost.has_value());
    CHECK(u.cost->total == doctest::Approx(0.00252));
    CHECK(u.cost->total_from_provider);
  }

  SUBCASE("tags partial_output_emitted on scripted failure and exhaustion") {
    ModelRuntime partial = ModelRuntime::CreateMock(MockScript{
        .events = {TextDelta{"p1"}},
        .terminal_error = pike::Fail(ErrorCode::kRateLimited, "limit")
                              .WithSysOrHttpCode(429)
                              .WithRetryAfterMs(500),
    });
    auto r1 = DriveTask(partial.Inference().Stream({}, [](const auto&) {}));
    const Status st1 = r1.TakeOutcome();
    REQUIRE_FALSE(st1.has_value());
    CHECK(st1.error().partial_output_emitted);
    CHECK(st1.error().sys_or_http_code == 429);
    CHECK(st1.error().retry_after_ms == 500);

    ModelRuntime one_turn =
        ModelRuntime::CreateMock(MockScript{.turns = {MockTurn::Text("only")}});
    REQUIRE(DriveTask(one_turn.Inference().Stream({}, {}))
                .TakeOutcome()
                .has_value());
    const Status exhausted =
        DriveTask(one_turn.Inference().Stream({}, {})).TakeOutcome();
    REQUIRE_FALSE(exhausted.has_value());
    CHECK(exhausted.error().code == ErrorCode::kInternal);
  }

  SUBCASE("MockScriptFromEnv loads default, error, and multi-turn scripts") {
    ScopedEnv sse("PIKE_MOCK_SSE");
    ScopedEnv sse_dir("PIKE_MOCK_SSE_DIR");
    ScopedEnv err("PIKE_MOCK_ERROR");
    ScopedEnv cap("PIKE_MOCK_CAPTURE_DIR");

    CHECK_FALSE(pike::ai::MockScriptFromEnv()->events.empty());
    err.Set("NoSuchCode");
    CHECK(pike::ai::MockScriptFromEnv().error().code ==
          ErrorCode::kInvalidArgument);
    err.Set("RateLimited:limit hit");
    CHECK(pike::ai::MockScriptFromEnv()->terminal_error->code ==
          ErrorCode::kRateLimited);
    err.Unset();
    sse.Set("/nonexistent/fix.sse");
    CHECK(pike::ai::MockScriptFromEnv().error().code == ErrorCode::kIoError);
    sse.Unset();

    TempDir dir;
    sse_dir.Set(dir.Path());
    CHECK(pike::ai::MockScriptFromEnv().error().code ==
          ErrorCode::kInvalidArgument);
    const std::string turn_sse = sse::StreamBuilder{}
                                     .ChatDelta("ok")
                                     .ChatDone()
                                     .ChatDelta({}, {}, "stop")
                                     .Build();
    REQUIRE(pike::test::TryWriteFile(dir.Path() + "/turn-0.sse", turn_sse));
    REQUIRE(pike::test::TryWriteFile(dir.Path() + "/turn-1.sse", turn_sse));
    err.Set("RateLimited:last");
    const auto sc = pike::ai::MockScriptFromEnv();
    REQUIRE(sc.has_value());
    REQUIRE(sc->turns.size() == 2);
    CHECK_FALSE(sc->turns[0].terminal_error.has_value());
    CHECK(sc->turns[1].terminal_error->code == ErrorCode::kRateLimited);
  }

  SUBCASE(
      "PIKE_MOCK_CAPTURE_DIR records thinking, cache_retention, and blocks") {
    TempDir cap_dir;
    REQUIRE_FALSE(cap_dir.Path().empty());
    const ScopedEnv cap("PIKE_MOCK_CAPTURE_DIR", cap_dir.Path());
    ModelRuntime rt = ModelRuntime::CreateMock(
        MockScript{.events = {StreamFinished{FinishReason::kStop}}});
    InferenceRequest req;
    req.model = "anthropic/claude-opus-4-6";
    req.thinking = ThinkingLevel::kXHigh;
    req.cache.retention = CacheRetention::kLong;
    req.messages.push_back(
        {.role = MessageRole::kUser,
         .content_blocks = {
             ImageBlock{.data = "iVBORw==", .mime_type = "image/png"}}});
    req.messages.push_back(
        {.role = MessageRole::kAssistant,
         .blocks = {ThinkingBlock{.thinking = "r", .signature = "sig-t"}}});
    REQUIRE(
        DriveTask(rt.Inference().Stream(req, {})).TakeOutcome().has_value());
    const auto captured =
        ParseJson(pike::test::ReadFile(cap_dir.Path() + "/request-0.json"));
    CHECK(captured.GetString("thinking") == "xhigh");
    CHECK(captured.GetString("cache_retention") == "long");
    const auto* messages = captured.GetArray("messages");
    REQUIRE(messages != nullptr);
    REQUIRE(messages->size() == 2U);
    CHECK(pike::test::RequireAt(
              pike::test::RequireField((*messages)[0], "content_blocks"), 0U)
              .GetString("data") == "iVBORw==");
    CHECK(pike::test::RequireAt(
              pike::test::RequireField((*messages)[1], "blocks"), 0U)
              .GetString("signature") == "sig-t");
  }
}

TEST_CASE(
    "ModelRuntime::FromConfig: detailed wire encoding across all four "
    "protocols") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  std::string last_body;
  LoopbackHttpServer server(
      loop, [&](std::string_view raw) -> HttpResponseScript {
        const auto parsed = ParseRecordedRequest(raw);
        last_body = parsed.body;
        if (parsed.target == "/v1/messages") {
          return sse::StreamBuilder{}.AnthropicMessageStop().Response();
        }
        if (parsed.target == "/v1/responses") {
          return sse::StreamBuilder{}.ResponsesCompleted().Response();
        }
        if (parsed.target.find(":streamGenerateContent") != std::string::npos) {
          return sse::StreamBuilder{}.GeminiStop().Response();
        }
        return sse::StreamBuilder{}.ChatDone().Response();
      });
  REQUIRE(server.ok());

  RuntimeConfig cfg{};
  cfg.providers["ant"] = {.protocol = ProviderProtocol::kAnthropicMessages,
                          .base_url = server.BaseUrl(),
                          .api_key = "sk-ant"};
  cfg.providers["oai"] = {.protocol = ProviderProtocol::kOpenAiResponses,
                          .base_url = server.BaseUrl(),
                          .api_key = "sk-oai"};
  cfg.providers["gem"] = {.protocol = ProviderProtocol::kGeminiGenerateContent,
                          .base_url = server.BaseUrl(),
                          .api_key = "sk-gem"};
  cfg.providers["openrouter"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/v1",
      .api_key = "sk-or"};
  cfg.declared_models["openrouter"] = {
      {.id = "anthropic/claude-sonnet-4-5",
       .reasoning_levels = pike::ai::ThinkingLevelsUpTo(ThinkingLevel::kMax)},
  };
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  SUBCASE(
      "Anthropic encodes cache_control TTL, redacted_thinking, images, "
      "coalesced tool_results, and thinking max_tokens bump") {
    InferenceRequest req;
    req.model = "ant/claude-sonnet-4-5";
    req.system = "Frozen system prompt.";
    req.thinking = ThinkingLevel::kMedium;
    req.sampling.max_tokens = 2048;
    req.sampling.temperature = 0.7;
    req.cache = CachePlan{.retention = CacheRetention::kLong,
                          .cache_system = true,
                          .cache_tools = true,
                          .message_breakpoints = {0, 3}};
    req.tools = {
        ToolSchema{.name = "read",
                   .description = "Read file",
                   .parameters_json = R"({"type":"object"})"},
        ToolSchema{.name = "bash",
                   .description = "Run command",
                   .parameters_json = R"({"type":"object"})"},
    };
    req.messages = {
        ModelMessage{
            .role = MessageRole::kUser,
            .content = "Inspect",
            .content_blocks = {TextBlock{.text = "Inspect"},
                               ImageBlock{.data = "iVBORw0KGgo=",
                                          .mime_type = "image/png"}},
        },
        ModelMessage{
            .role = MessageRole::kAssistant,
            .blocks = {ThinkingBlock{.thinking = "Checking...",
                                     .signature = "sig_abc"},
                       ThinkingBlock{
                           .thinking = "",
                           .signature = "redacted_thinking:enc_redacted"},
                       TextBlock{.text = "Running tools."},
                       ToolUseBlock{.id = "tu_1",
                                    .name = "read",
                                    .input_json = R"({"path":"a.txt"})"},
                       ToolUseBlock{.id = "tu_2",
                                    .name = "bash",
                                    .input_json = R"({"command":"ls"})"}},
        },
        ModelMessage{.role = MessageRole::kTool,
                     .content = "alpha",
                     .tool_call_id = "tu_1"},
        ModelMessage{
            .role = MessageRole::kTool,
            .content = "shot",
            .tool_call_id = "tu_2",
            .content_blocks = {TextBlock{.text = "shot"},
                               ImageBlock{.data = "AAAA",
                                          .mime_type = "image/jpeg"}},
        },
    };
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
    const auto doc = ParseJson(last_body);
    CHECK(doc.GetInt64("max_tokens") == 12288);
    CHECK_FALSE(doc.Contains("temperature"));
    CHECK(
        pike::test::RequireField(
            pike::test::RequireAt(pike::test::RequireField(doc, "system"), 0U),
            "cache_control")
            .GetString("ttl") == "1h");
    const auto& tools_val = pike::test::RequireField(doc, "tools");
    CHECK_FALSE(pike::test::RequireAt(tools_val, 0U).Contains("cache_control"));
    CHECK(pike::test::RequireField(pike::test::RequireAt(tools_val, 1U),
                                   "cache_control")
              .GetString("ttl") == "1h");
    const auto* msgs = doc.GetArray("messages");
    REQUIRE(msgs != nullptr);
    REQUIRE(msgs->size() == 3U);
    CHECK(pike::test::RequireField(
              pike::test::RequireAt(
                  pike::test::RequireField((*msgs)[0], "content"), 1U),
              "cache_control")
              .GetString("type") == "ephemeral");
    const auto& msg1_blk1 = pike::test::RequireAt(
        pike::test::RequireField((*msgs)[1], "content"), 1U);
    CHECK(msg1_blk1.GetString("type") == "redacted_thinking");
    CHECK(msg1_blk1.GetString("data") == "enc_redacted");
    const auto* tr = (*msgs)[2].GetArray("content");
    REQUIRE(tr != nullptr);
    REQUIRE(tr->size() == 2U);
    CHECK((*tr)[0].GetString("tool_use_id") == "tu_1");
    CHECK((*tr)[1].GetString("tool_use_id") == "tu_2");
    CHECK(
        pike::test::RequireField((*tr)[1], "cache_control").GetString("ttl") ==
        "1h");
  }

  SUBCASE(
      "OpenAI Responses encodes stateless multi-turn items, encrypted_content, "
      "input_image, and prompt_cache_key") {
    InferenceRequest req;
    req.model = "oai/gpt-5.2-codex";
    req.system = "System instructions";
    req.session_id = "sess-openai-42";
    req.cache.routing_key = "pike-p-openai-42";
    req.thinking = ThinkingLevel::kHigh;
    req.messages = {
        ModelMessage{
            .role = MessageRole::kUser,
            .content_blocks = {TextBlock{.text = "check img"},
                               ImageBlock{.data = "BBBB",
                                          .mime_type = "image/png"}},
        },
        ModelMessage{
            .role = MessageRole::kAssistant,
            .blocks = {ThinkingBlock{.thinking = "summary",
                                     .signature = "gAAAA_encrypted"},
                       TextBlock{.text = "calling read"},
                       ToolUseBlock{.id = "call_1",
                                    .name = "read",
                                    .input_json = R"({"path":"x"})"}},
        },
        ModelMessage{.role = MessageRole::kTool,
                     .content = "file data",
                     .tool_call_id = "call_1"},
    };
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
    const auto doc = ParseJson(last_body);
    CHECK(doc.GetBool("store") == false);
    CHECK(doc.GetString("instructions") == "System instructions");
    CHECK(doc.GetString("prompt_cache_key") == "pike-p-openai-42");
    const auto* inc0 =
        pike::test::RequireAt(pike::test::RequireField(doc, "include"), 0U)
            .AsString();
    REQUIRE(inc0 != nullptr);
    CHECK(*inc0 == "reasoning.encrypted_content");
    const auto* input = doc.GetArray("input");
    REQUIRE(input != nullptr);
    REQUIRE(input->size() == 5U);
    CHECK(pike::test::RequireAt(
              pike::test::RequireField((*input)[0], "content"), 1U)
              .GetString("image_url") == "data:image/png;base64,BBBB");
    CHECK((*input)[1].GetString("encrypted_content") == "gAAAA_encrypted");
    CHECK((*input)[3].GetString("call_id") == "call_1");
    CHECK((*input)[4].GetString("output") == "file data");

    // Empty routing_key on OpenAI Responses must not fall back to session_id.
    InferenceRequest no_key_req;
    no_key_req.model = "oai/gpt-5.2-codex";
    no_key_req.session_id = "sess-openai-42";
    no_key_req.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "hi"}};
    REQUIRE(
        RunTaskSync(loop, rt.Inference().Stream(no_key_req, {})).has_value());
    CHECK_FALSE(ParseJson(last_body).Contains("prompt_cache_key"));
  }

  SUBCASE(
      "Gemini preserves thoughtSignature on thought/text parts, inlineData "
      "images, and maps functionResponse names") {
    InferenceRequest req;
    req.model = "gem/gemini-2.5-pro";
    req.system = "Be concise.";
    req.thinking = ThinkingLevel::kHigh;
    req.messages = {
        ModelMessage{
            .role = MessageRole::kUser,
            .content_blocks = {TextBlock{.text = "read file"},
                               ImageBlock{.data = "CCCC",
                                          .mime_type = "image/png"}},
        },
        ModelMessage{
            .role = MessageRole::kAssistant,
            .blocks = {ThinkingBlock{.thinking = "reasoning",
                                     .signature = "thought_sig_1"},
                       TextBlock{.text = "ok", .signature = "text_sig_1"},
                       ToolUseBlock{.id = "g_call_1",
                                    .name = "read",
                                    .input_json = R"({"path":"main.cpp"})"}},
        },
        ModelMessage{.role = MessageRole::kTool,
                     .content = "int main() {}",
                     .tool_call_id = "g_call_1"},
    };
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
    const auto doc = ParseJson(last_body);
    CHECK(pike::test::RequireAt(
              pike::test::RequireField(
                  pike::test::RequireField(doc, "systemInstruction"), "parts"),
              0U)
              .GetString("text") == "Be concise.");
    const auto* contents = doc.GetArray("contents");
    REQUIRE(contents != nullptr);
    REQUIRE(contents->size() == 3U);
    CHECK(pike::test::RequireField(
              pike::test::RequireAt(
                  pike::test::RequireField((*contents)[0], "parts"), 1U),
              "inlineData")
              .GetString("mimeType") == "image/png");
    CHECK(pike::test::RequireAt(
              pike::test::RequireField((*contents)[1], "parts"), 0U)
              .GetString("thoughtSignature") == "thought_sig_1");
    CHECK(pike::test::RequireAt(
              pike::test::RequireField((*contents)[1], "parts"), 1U)
              .GetString("thoughtSignature") == "text_sig_1");
    CHECK(pike::test::RequireField(
              pike::test::RequireAt(
                  pike::test::RequireField((*contents)[2], "parts"), 0U),
              "functionResponse")
              .GetString("name") == "read");
  }

  SUBCASE(
      "OpenAI Chat Completions strips single provider prefix and serializes "
      "all reasoning_effort levels without collapsing") {
    const std::pair<ThinkingLevel, std::optional<std::string_view>> cases[] = {
        {ThinkingLevel::kOff, std::nullopt},
        {ThinkingLevel::kMinimal, std::string_view{"minimal"}},
        {ThinkingLevel::kLow, std::string_view{"low"}},
        {ThinkingLevel::kMedium, std::string_view{"medium"}},
        {ThinkingLevel::kHigh, std::string_view{"high"}},
        {ThinkingLevel::kXHigh, std::string_view{"xhigh"}},
        {ThinkingLevel::kMax, std::string_view{"max"}},
    };
    for (const auto& [level, expected] : cases) {
      CAPTURE(level);
      InferenceRequest req{
          .model = "openrouter/anthropic/claude-sonnet-4-5",
          .messages = {ModelMessage{.role = MessageRole::kUser,
                                    .content = "solve"}},
          .thinking = level,
          .session_id = "compat-sess-1",
          .cache = CachePlan{.routing_key = "pike-p-compat-1"},
      };
      REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
      const auto doc = ParseJson(last_body);
      CHECK(doc.GetString("model") == "anthropic/claude-sonnet-4-5");
      CHECK(doc.GetString("prompt_cache_key") == "pike-p-compat-1");
      if (!expected.has_value()) {
        CHECK_FALSE(doc.Contains("reasoning_effort"));
      } else {
        CHECK(doc.GetString("reasoning_effort") == *expected);
      }
    }
  }
}

TEST_CASE(
    "ModelRuntime::FromConfig: auth precedence across all four protocols, "
    "explicit gateway headers, concurrent session isolation, and zero-ready "
    "failure") {
  IsolatedProviderEnv env;
  ScopedEnv prec_env{"PIKE_TEST_PREC_KEY", std::nullopt};

  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  SUBCASE("zero ready providers fails closed with kAuthError on stream") {
    ModelRuntime empty = ModelRuntime::FromConfig(http, RuntimeConfig{});
    CHECK(empty.Catalog().AvailableModels().empty());
    const Status st = RunTaskSync(
        loop, empty.Inference().Stream(
                  InferenceRequest{.messages = {{.role = MessageRole::kUser,
                                                 .content = "hi"}}},
                  {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kAuthError);
  }

  SUBCASE(
      "precedence env > stored > extra_headers > loopback across all four "
      "protocols with non-loopback fail-closed") {
    struct ProtoSpec {
      const char* name;
      ProviderProtocol proto;
      const char* auth_header;
      const char* value_prefix;
    };
    const ProtoSpec specs[] = {
        {"p_ant", ProviderProtocol::kAnthropicMessages, "x-api-key", ""},
        {"p_oai", ProviderProtocol::kOpenAiResponses, "authorization",
         "Bearer "},
        {"p_gem", ProviderProtocol::kGeminiGenerateContent, "x-goog-api-key",
         ""},
        {"p_compat", ProviderProtocol::kOpenAiChatCompletions, "authorization",
         "Bearer "},
    };
    for (const ProtoSpec& s : specs) {
      CAPTURE(s.name);
      RecordedHttpRequest last_req;
      const std::string reply_frame = sse::MinimalStopFrame(s.proto);
      LoopbackHttpServer srv(loop, [&](std::string_view raw) {
        last_req = ParseRecordedRequest(raw);
        return sse::SseResponse({reply_frame});
      });
      REQUIRE(srv.ok());

      // Non-loopback fail-closed (including spoofed localhost.evil.com).
      RuntimeConfig bad_cfg{};
      bad_cfg.providers[s.name] = {
          .protocol = s.proto,
          .base_url = "http://localhost.evil.com",
          .api_key_env = "PIKE_TEST_PREC_KEY",
          .extra_headers = {{"Authorization", "   "}},
      };
      ModelRuntime bad_rt = ModelRuntime::FromConfig(http, std::move(bad_cfg));
      const Status fail = RunTaskSync(
          loop, bad_rt.Inference().Stream(
                    InferenceRequest{.model = std::string{s.name} + "/m"}, {}));
      REQUIRE_FALSE(fail.has_value());
      CHECK(fail.error().code == ErrorCode::kAuthError);
      CHECK(fail.error().message.find("PIKE_TEST_PREC_KEY") !=
            std::string::npos);

      // Env beats stored.
      {
        ScopedEnv env_k{"PIKE_TEST_PREC_KEY", std::string{"env-k"}};
        RuntimeConfig c{};
        c.providers[s.name] = {.protocol = s.proto,
                               .base_url = srv.BaseUrl(),
                               .api_key_env = "PIKE_TEST_PREC_KEY",
                               .stored_api_key = "stored-k"};
        CHECK(
            pike::ai::ResolveProviderAuth(s.name, c.providers[s.name]).source ==
            ProviderAuthSource::kEnv);
        ModelRuntime r = ModelRuntime::FromConfig(http, std::move(c));
        REQUIRE(
            RunTaskSync(
                loop,
                r.Inference().Stream(
                    InferenceRequest{.model = std::string{s.name} + "/m"}, {}))
                .has_value());
        CHECK(last_req.Header(s.auth_header) ==
              std::string{s.value_prefix} + "env-k");
      }

      // Stored beats extra_headers & loopback.
      {
        RuntimeConfig c{};
        c.providers[s.name] = {.protocol = s.proto,
                               .base_url = srv.BaseUrl(),
                               .api_key_env = "PIKE_TEST_PREC_KEY",
                               .stored_api_key = "stored-k",
                               .extra_headers = {{"X-Api-Key", "hdr-k"}}};
        CHECK(
            pike::ai::ResolveProviderAuth(s.name, c.providers[s.name]).source ==
            ProviderAuthSource::kStored);
        ModelRuntime r = ModelRuntime::FromConfig(http, std::move(c));
        REQUIRE(
            RunTaskSync(
                loop,
                r.Inference().Stream(
                    InferenceRequest{.model = std::string{s.name} + "/m"}, {}))
                .has_value());
        CHECK(last_req.Header(s.auth_header) ==
              std::string{s.value_prefix} + "stored-k");
      }

      // Header-only auth omits empty default auth header and forwards custom
      // header.
      {
        const char* custom_hdr =
            std::string_view{s.auth_header} == "authorization"
                ? "api-key"
                : "authorization";
        RuntimeConfig c{};
        c.providers[s.name] = {.protocol = s.proto,
                               .base_url = srv.BaseUrl(),
                               .api_key_env = "PIKE_TEST_PREC_KEY",
                               .extra_headers = {{custom_hdr, "gw-tok"}}};
        ModelRuntime r = ModelRuntime::FromConfig(http, std::move(c));
        REQUIRE(
            RunTaskSync(
                loop,
                r.Inference().Stream(
                    InferenceRequest{.model = std::string{s.name} + "/m"}, {}))
                .has_value());
        CHECK_FALSE(last_req.HasHeader(s.auth_header));
        CHECK(last_req.Header(custom_hdr) == "gw-tok");
      }
    }

    for (const char* h :
         {"Authorization", "x-api-key", "X-Goog-Api-Key", "API-Key"}) {
      CAPTURE(h);
      ProviderRouteConfig r{.protocol = ProviderProtocol::kAnthropicMessages,
                            .base_url = "https://gw.example",
                            .extra_headers = {{h, "tok"}}};
      CHECK(pike::ai::ResolveProviderAuth("h", r).source ==
            ProviderAuthSource::kHeader);
    }
  }

  SUBCASE("concurrent streams isolate prompt_cache_key across sessions") {
    std::vector<RecordedHttpRequest> reqs;
    LoopbackHttpServer srv(loop, [&](std::string_view raw) {
      reqs.push_back(ParseRecordedRequest(raw));
      return sse::StreamBuilder{}
          .ChatDelta("p1-")
          .ChatDelta("p2", {}, "stop")
          .ChatDone()
          .Response({0, 15, 0});
    });
    REQUIRE(srv.ok());
    RuntimeConfig cfg{};
    cfg.providers["local_a"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/a/v1"};
    cfg.providers["local_b"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/b/v1"};
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    std::string oa;
    std::string ob;
    int rem = 2;
    const pike::OpId done = loop.CreateOp();
    auto op_a = pike::StartTask(
        loop,
        rt.Inference().Stream(
            InferenceRequest{
                .model = "local_a/m",
                .session_id = "sess-a",
                .cache = CachePlan{.routing_key = "pike-p-route-a"}},
            [&](const StreamEvent& e) {
              if (const auto* t = std::get_if<TextDelta>(&e)) oa += t->text;
            }),
        [&](Status st) {
          CHECK(st.has_value());
          if (--rem == 0) loop.Complete(done);
        });
    auto op_b = pike::StartTask(
        loop,
        rt.Inference().Stream(
            InferenceRequest{.model = "local_b/m", .session_id = "sess-b"},
            [&](const StreamEvent& e) {
              if (const auto* t = std::get_if<TextDelta>(&e)) ob += t->text;
            }),
        [&](Status st) {
          CHECK(st.has_value());
          if (--rem == 0) loop.Complete(done);
        });
    REQUIRE(loop.RunUntil(done, EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    CHECK(oa == "p1-p2");
    CHECK(ob == "p1-p2");
    REQUIRE(reqs.size() == 2);
    bool saw_a = false;
    bool saw_b = false;
    for (const auto& r : reqs) {
      CAPTURE(r.target);
      const auto body = ParseJson(r.body);
      if (r.target == "/a/v1/chat/completions") {
        saw_a = true;
        CHECK(body.GetString("prompt_cache_key") == "pike-p-route-a");
      } else if (r.target == "/b/v1/chat/completions") {
        saw_b = true;
        // Empty CachePlan::routing_key must not fall back to session_id.
        CHECK_FALSE(body.Contains("prompt_cache_key"));
      }
    }
    CHECK(saw_a);
    CHECK(saw_b);
  }

  SUBCASE(
      "prompt_cache_scope=off suppresses prompt_cache_key on OpenAI Chat and "
      "Responses routes") {
    std::vector<RecordedHttpRequest> reqs;
    LoopbackHttpServer srv(loop, [&](std::string_view raw) {
      auto rec = ParseRecordedRequest(raw);
      const bool is_responses =
          rec.target.find("/responses") != std::string::npos;
      reqs.push_back(std::move(rec));
      return is_responses ? sse::StreamBuilder{}
                                .ResponsesCompleted(R"({"status":"completed"})")
                                .Response()
                          : sse::OpenAiChatReply("ok");
    });
    REQUIRE(srv.ok());
    RuntimeConfig cfg{};
    cfg.providers["chat_off"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/chat/v1",
        .prompt_cache_scope = pike::ai::PromptCacheScope::kOff,
    };
    cfg.providers["resp_off"] = {
        .protocol = ProviderProtocol::kOpenAiResponses,
        .base_url = srv.BaseUrl() + "/resp/v1",
        .prompt_cache_scope = pike::ai::PromptCacheScope::kOff,
    };
    cfg.providers["chat_sess"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/sess/v1",
        .prompt_cache_scope = pike::ai::PromptCacheScope::kSession,
    };
    cfg.default_provider = "chat_sess";
    cfg.default_model = "chat_sess/m";
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    CHECK(rt.Catalog().PromptCacheScopeFor("chat_off/m") ==
          pike::ai::PromptCacheScope::kOff);
    CHECK(rt.Catalog().PromptCacheScopeFor("resp_off/m") ==
          pike::ai::PromptCacheScope::kOff);
    CHECK(rt.Catalog().PromptCacheScopeFor("chat_sess/m") ==
          pike::ai::PromptCacheScope::kSession);
    // Empty spec, bare model via default_provider, and slash-containing model
    // with explicit provider_hint all resolve identically to ResolveRoute.
    CHECK(rt.Catalog().PromptCacheScopeFor("") ==
          pike::ai::PromptCacheScope::kSession);
    CHECK(rt.Catalog().PromptCacheScopeFor("bare-model") ==
          pike::ai::PromptCacheScope::kSession);
    CHECK(rt.Catalog().PromptCacheScopeFor("org/slash-model", "chat_sess") ==
          pike::ai::PromptCacheScope::kSession);
    CHECK(rt.Catalog().PromptCacheScopeFor("unknown/m") ==
          pike::ai::PromptCacheScope::kPrefix);

    REQUIRE(RunTaskSync(
                loop, rt.Inference().Stream(
                          InferenceRequest{
                              .model = "chat_off/m",
                              .messages = {ModelMessage{
                                  .role = MessageRole::kUser, .content = "hi"}},
                              .cache = CachePlan{.routing_key = "pike-p-abc"}},
                          {}))
                .has_value());
    REQUIRE(RunTaskSync(
                loop, rt.Inference().Stream(
                          InferenceRequest{
                              .model = "resp_off/m",
                              .messages = {ModelMessage{
                                  .role = MessageRole::kUser, .content = "hi"}},
                              .cache = CachePlan{.routing_key = "pike-p-abc"}},
                          {}))
                .has_value());
    REQUIRE(reqs.size() == 2);
    CHECK_FALSE(ParseJson(reqs[0].body).Contains("prompt_cache_key"));
    CHECK_FALSE(ParseJson(reqs[1].body).Contains("prompt_cache_key"));
  }
}

TEST_CASE(
    "ModelRuntime::FromConfig: protocol-specific errors, explicit zero "
    "provider cost, malformed SSE, and per-protocol overflow caps") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  HttpResponseScript next_script;
  LoopbackHttpServer server(loop, [&](std::string_view) -> HttpResponseScript {
    return next_script;
  });
  REQUIRE(server.ok());

  RuntimeConfig cfg{};
  cfg.max_sse_buffer_bytes = 256;
  cfg.providers["ant"] = {.protocol = ProviderProtocol::kAnthropicMessages,
                          .base_url = server.BaseUrl(),
                          .api_key = "sk-ant"};
  cfg.providers["oai"] = {.protocol = ProviderProtocol::kOpenAiResponses,
                          .base_url = server.BaseUrl(),
                          .api_key = "sk-oai"};
  cfg.providers["gem"] = {.protocol = ProviderProtocol::kGeminiGenerateContent,
                          .base_url = server.BaseUrl(),
                          .api_key = "sk-gem"};
  cfg.providers["gw"] = {.protocol = ProviderProtocol::kOpenAiChatCompletions,
                         .base_url = server.BaseUrl() + "/v1"};
  cfg.declared_models["gw"] = {
      {.id = "paid-model",
       .pricing =
           ModelPricing{.input_per_million = 5.0, .output_per_million = 20.0}},
  };
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  SUBCASE("Anthropic 400 overflow and mid-stream SSE overloaded_error") {
    next_script = {
        .status = 400,
        .status_text = "Bad Request",
        .chunks =
            {R"({"type":"error","error":{"type":"invalid_request_error","message":"prompt is too long: 210000 tokens > 200000 maximum"}})"},
    };
    auto st = RunTaskSync(
        loop, rt.Inference().Stream(InferenceRequest{.model = "ant/m"}, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kContextLengthExceeded);

    next_script =
        sse::StreamBuilder{}
            .AnthropicText(0, "partial", /*include_block_start=*/false)
            .AnthropicError("overloaded_error", "Overloaded")
            .Response();
    st = RunTaskSync(loop,
                     rt.Inference().Stream(InferenceRequest{.model = "ant/m"},
                                           [](const auto&) {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kRateLimited);
    CHECK(st.error().partial_output_emitted);
  }

  SUBCASE("OpenAI Responses response.failed, Retry-After-Ms, and Gemini 429") {
    next_script = sse::StreamBuilder{}
                      .ResponsesFailed("context_length_exceeded", "too long")
                      .Response();
    auto st = RunTaskSync(
        loop, rt.Inference().Stream(InferenceRequest{.model = "oai/m"}, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kContextLengthExceeded);

    next_script = {
        .status = 429,
        .status_text = "Too Many Requests",
        .headers = {{"Retry-After-Ms", "750"}},
        .chunks = {R"({"error":{"code":"rate_limit_exceeded","message":"w"}})"},
    };
    st = RunTaskSync(
        loop, rt.Inference().Stream(InferenceRequest{.model = "oai/m"}, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kRateLimited);
    CHECK(st.error().retry_after_ms == 750);

    next_script = {
        .status = 429,
        .status_text = "Too Many Requests",
        .chunks =
            {R"([{"error":{"code":429,"message":"Quota exceeded","status":"RESOURCE_EXHAUSTED"}}])"},
    };
    st = RunTaskSync(
        loop, rt.Inference().Stream(InferenceRequest{.model = "gem/m"}, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kRateLimited);
  }

  SUBCASE(
      "Chat Completions preserves explicit $0.00 provider cost, reassembles "
      "fragmented tool calls, and rejects malformed SSE JSON") {
    next_script =
        sse::StreamBuilder{}
            .ChatToolCallDelta(0, "call_1", "read", R"({"path":)")
            .ChatToolCallDelta(0, {}, {}, R"("a.txt"})")
            .ChatDelta(
                {}, {}, "tool_calls",
                R"({"prompt_tokens":1000,"completion_tokens":500,"total_tokens":1500,"prompt_tokens_details":{"cached_tokens":40},"completion_tokens_details":{"reasoning_tokens":8},"cost":0})")
            .ChatDone()
            .Response();
    StreamEventCollector col;
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(
                                  InferenceRequest{.model = "gw/paid-model"},
                                  col.Callback()))
                .has_value());
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].arguments == R"({"path":"a.txt"})");
    REQUIRE(col.usage.has_value());
    CHECK(col.usage->cache_read == 40);
    CHECK(col.usage->reasoning == 8);
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->total == doctest::Approx(0.0));
    CHECK(col.usage->cost->total_from_provider);

    next_script = {
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"data: {not-json\n\n"},
    };
    const Status bad_json = RunTaskSync(
        loop,
        rt.Inference().Stream(InferenceRequest{.model = "gw/paid-model"}, {}));
    REQUIRE_FALSE(bad_json.has_value());
    CHECK(bad_json.error().code == ErrorCode::kParseError);
  }

  SUBCASE(
      "oversized SSE line and cumulative tool-arg overflow across OpenAI "
      "Responses, Gemini, and Chat Completions") {
    // Oversized SSE line (>256B) fails with partial_output_emitted = false.
    next_script = {
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"data: {\"p\":\"" + std::string(512, 'A') + "\"}\n\n"},
    };
    for (const char* model : {"oai/m", "gem/m", "gw/paid-model"}) {
      CAPTURE(model);
      const Status st = RunTaskSync(
          loop, rt.Inference().Stream(InferenceRequest{.model = model}, {}));
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kProtocolError);
      CHECK_FALSE(st.error().partial_output_emitted);
    }

    // Cumulative tool arguments exceeding 256B cap emit 3 deltas then fail.
    const std::string arg80(80, 'x');
    const std::string gem_parts =
        R"([{"functionCall":{"name":"write","args":{"a":")" +
        std::string(70, 'x') + R"("}}}])";
    sse::StreamBuilder oai_overflow;
    oai_overflow.ResponsesFunctionCallAdded(0, "fc_1", "write");
    sse::StreamBuilder gem_overflow;
    sse::StreamBuilder gw_overflow;
    gw_overflow.ChatToolCallDelta(0, "c1", "write", "");
    for (int i = 0; i < 4; ++i) {
      oai_overflow.ResponsesFunctionCallArgsDelta(0, arg80);
      gem_overflow.GeminiCandidate(gem_parts);
      gw_overflow.ChatToolCallDelta(0, {}, {}, arg80);
    }

    struct CapCase {
      const char* model;
      HttpResponseScript script;
    };
    const CapCase cap_cases[] = {
        {"oai/m", oai_overflow.Response()},
        {"gem/m", gem_overflow.Response()},
        {"gw/paid-model", gw_overflow.Response()},
    };
    for (const CapCase& cc : cap_cases) {
      CAPTURE(cc.model);
      next_script = cc.script;
      StreamEventCollector col;
      const Status st = RunTaskSync(
          loop, rt.Inference().Stream(InferenceRequest{.model = cc.model},
                                      col.Callback()));
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kProtocolError);
      CHECK(st.error().partial_output_emitted);
      CHECK(col.tool_call_arg_deltas == 3);
    }
  }
}

TEST_CASE(
    "ModelRuntime::Catalog: family heuristics, cache error resilience, "
    "snake_case cache round-trip, multi-provider refresh, and "
    "Gemini/OpenRouter "
    "payload parsing") {
  IsolatedProviderEnv env;

  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  SUBCASE("family heuristics infer limits without fabricating pricing") {
    RuntimeConfig cfg{};
    cfg.providers["local_gw"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "http://127.0.0.1:4000/v1"};
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    for (const auto& [id, ctx, max_out, max_lvl] :
         std::vector<std::tuple<std::string_view, std::int64_t, std::int64_t,
                                ThinkingLevel>>{
             {"claude-sonnet-4-5", 200'000, 64'000, ThinkingLevel::kMax},
             {"anthropic/claude-opus-4-6", 200'000, 64'000,
              ThinkingLevel::kMax},
             {"gpt-5.2-codex", 400'000, 128'000, ThinkingLevel::kHigh},
             {"o3-mini", 200'000, 100'000, ThinkingLevel::kHigh},
             {"google/gemini-2.5-pro", 1'048'576, 65'536, ThinkingLevel::kMax},
         }) {
      CAPTURE(id);
      const auto model =
          rt.Catalog().ResolveModel(std::string{"local_gw/"} + std::string{id});
      REQUIRE(model.has_value());
      CHECK(model->context_window == ctx);
      CHECK(model->max_output_tokens == max_out);
      REQUIRE_FALSE(model->reasoning_levels.empty());
      CHECK(model->reasoning_levels.back() == max_lvl);
      CHECK(model->provenance == MetadataProvenance::kHeuristic);
      CHECK_FALSE(model->pricing.has_value());
    }
    for (std::string_view id : {"custom-local-7b", "o100-custom"}) {
      CAPTURE(id);
      const auto model =
          rt.Catalog().ResolveModel(std::string{"local_gw/"} + std::string{id});
      REQUIRE(model.has_value());
      CHECK(model->context_window == 0);
      CHECK(model->max_output_tokens == 0);
      CHECK(model->reasoning_levels.empty());
      CHECK(model->provenance == MetadataProvenance::kUnknown);
    }
  }

  SUBCASE("handles missing, malformed, and unsupported cache files cleanly") {
    TempDir tmp;
    const auto cache_file = std::filesystem::path{tmp.Path()} / "cache.json";
    {
      RuntimeConfig cfg{};
      cfg.cache_path = cache_file.string();
      ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
      CHECK(rt.Catalog().LastCacheLoadReport().missing);
    }
    {
      pike::test::WriteFileWithParents(cache_file, "{bad json");
      RuntimeConfig cfg{};
      cfg.cache_path = cache_file.string();
      ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
      CHECK(rt.Catalog().LastCacheLoadReport().corrupted);
    }
    {
      pike::test::WriteFileWithParents(cache_file,
                                       R"({"version":999,"providers":{}})");
      RuntimeConfig cfg{};
      cfg.cache_path = cache_file.string();
      ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
      CHECK(rt.Catalog().LastCacheLoadReport().corrupted);
    }
  }

  SUBCASE(
      "multi-provider refresh parses Gemini/OpenRouter/negative-pricing "
      "payloads, handles failures/timeouts/unready skips, and round-trips "
      "snake_case disk cache atomically") {
    TempDir tmp;
    const auto cache_file = std::filesystem::path{tmp.Path()} / "state" /
                            "model-catalog-cache.json";
    std::int64_t fake_now = 1'700'000'000;

    std::deque<HttpResponseScript> gw_replies{
        {.headers = {{"Content-Type", "application/json"}, {"ETag", "\"e1\""}},
         .chunks = {R"({"data":[
             {"id":"deepseek/deepseek-r1","name":"DeepSeek R1","context_length":163840,"top_provider":{"max_completion_tokens":32768},"architecture":{"input_modalities":["text","image"]},"supported_parameters":["reasoning"],"pricing":{"prompt":"0.00000055","completion":"0.00000219","input_cache_read":"0.00000014"}},
             {"id":"free-only","reasoning":true,"reasoning_levels":[],"pricing":{"prompt":"0","completion":"0"}},
             {"id":"unknown-price","pricing":{"input_per_million":-1,"output_per_million":-1}},
             {"id":"removed"}
           ]})"}},
    };
    LoopbackHttpServer gw_srv(loop,
                              [&](std::string_view) -> HttpResponseScript {
                                REQUIRE_FALSE(gw_replies.empty());
                                auto reply = std::move(gw_replies.front());
                                gw_replies.pop_front();
                                return reply;
                              });
    LoopbackHttpServer gem_srv(loop, [](std::string_view) -> HttpResponseScript {
      return {
          .headers = {{"Content-Type", "application/json"}},
          .chunks =
              {R"({"models":[{"name":"models/gemini-2.5-pro-exp","displayName":"Gemini 2.5 Pro Exp","inputTokenLimit":2097152,"outputTokenLimit":65536,"thinking":true,"supportedGenerationMethods":["generateContent"]},{"name":"models/text-embedding-004","supportedGenerationMethods":["embedContent"]}]})"},
      };
    });
    LoopbackHttpServer broken_srv(
        loop, [](std::string_view) -> HttpResponseScript {
          return {.status = 503,
                  .headers = {{"Content-Type", "application/json"}},
                  .chunks = {R"({"error":{"message":"unavailable"}})"}};
        });
    REQUIRE(gw_srv.ok());
    REQUIRE(gem_srv.ok());
    REQUIRE(broken_srv.ok());

    RuntimeConfig cfg{};
    cfg.cache_path = cache_file.string();
    cfg.cache_ttl = std::chrono::seconds{600};
    cfg.clock = [&]() { return fake_now; };
    cfg.providers["openrouter"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = gw_srv.BaseUrl() + "/or/v1",
        .api_key = "or-k"};
    cfg.providers["gemini"] = {
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .base_url = gem_srv.BaseUrl() + "/gem",
        .api_key = "gem-k"};
    cfg.providers["broken"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = broken_srv.BaseUrl() + "/broken/v1"};
    cfg.declared_models["broken"] = {
        {.id = "fallback", .context_window = 32768}};

    ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
    const auto rep = RunTaskSync(loop, rt.Catalog().Refresh());
    REQUIRE(rep.has_value());

    const auto r1 =
        rt.Catalog().ResolveModel("openrouter/deepseek/deepseek-r1");
    REQUIRE(r1.has_value());
    CHECK(r1->context_window == 163840);
    CHECK(r1->SupportsImageInput());
    CHECK(r1->SupportsReasoning());
    REQUIRE(r1->pricing.has_value());
    CHECK(r1->pricing->input_per_million == doctest::Approx(0.55));

    const auto free_m = rt.Catalog().ResolveModel("openrouter/free-only");
    REQUIRE(free_m.has_value());
    CHECK(free_m->reasoning_levels.empty());
    REQUIRE(free_m->pricing.has_value());
    CHECK(free_m->pricing->IsFree());

    const auto unk_m = rt.Catalog().ResolveModel("openrouter/unknown-price");
    REQUIRE(unk_m.has_value());
    CHECK_FALSE(unk_m->pricing.has_value());

    CHECK(rt.Catalog()
              .ResolveModel("gemini/gemini-2.5-pro-exp")
              ->context_window == 2097152);
    for (const auto& m : rt.Catalog().AvailableModels()) {
      CAPTURE(m.id);
      CHECK(m.id != "text-embedding-004");
    }
    CHECK(rt.Catalog().ResolveModel("broken/fallback")->context_window ==
          32768);

    // Atomic cache save leaves only the published file and obeys snake_case.
    std::size_t files = 0;
    for (const auto& _ :
         std::filesystem::directory_iterator(cache_file.parent_path())) {
      (void)_;
      ++files;
    }
    CHECK(files == 1);
    const std::string saved_cache = pike::test::ReadFile(cache_file.string());
    pike::test::AssertJsonSnakeCase("model-catalog-cache.json", saved_cache);

    // HTTP 500 and timeout retain previously cached models; unready skips.
    gw_replies.push_back({.status = 500, .chunks = {"{}"}});
    const auto r500 = RunTaskSync(
        loop, rt.Catalog().Refresh(CatalogRefreshOptions{
                  .provider = "openrouter", .force_refresh = true}));
    REQUIRE(r500.has_value());
    CHECK(r500->providers[0].outcome == ProviderRefreshOutcome::kFailed);
    CHECK(rt.Catalog().ResolveModel("openrouter/removed")->provenance ==
          MetadataProvenance::kDiscovered);

    gw_replies.push_back({.hang = true});
    const auto r_to = RunTaskSync(
        loop, rt.Catalog().Refresh(CatalogRefreshOptions{
                  .provider = "openrouter",
                  .force_refresh = true,
                  .total_timeout = std::chrono::milliseconds{100}}));
    REQUIRE(r_to.has_value());
    CHECK(r_to->providers[0].outcome == ProviderRefreshOutcome::kFailed);
    CHECK(rt.Catalog().ResolveModel("openrouter/removed")->provenance ==
          MetadataProvenance::kDiscovered);

    const auto r_unready =
        RunTaskSync(loop, rt.Catalog().Refresh(CatalogRefreshOptions{
                              .provider = "anthropic", .force_refresh = true}));
    REQUIRE(r_unready.has_value());
    CHECK(r_unready->providers[0].outcome ==
          ProviderRefreshOutcome::kSkippedNotReady);

    // Forced 200 OK refresh replaces removed models for openrouter without
    // losing gemini's cached models.
    gw_replies.push_back(
        {.headers = {{"Content-Type", "application/json"}, {"ETag", "\"e2\""}},
         .chunks = {R"({"data":[{"id":"added","context_window":64000}]})"}});
    const auto r_rep = RunTaskSync(
        loop, rt.Catalog().Refresh(CatalogRefreshOptions{
                  .provider = "openrouter", .force_refresh = true}));
    REQUIRE(r_rep.has_value());
    CHECK(r_rep->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    for (const auto& m : rt.Catalog().AvailableModels()) {
      CAPTURE(m.id);
      CHECK(m.id != "removed");
    }
    CHECK(rt.Catalog().ResolveModel("openrouter/removed")->provenance ==
          MetadataProvenance::kUnknown);
    CHECK(rt.Catalog().ResolveModel("openrouter/added")->provenance ==
          MetadataProvenance::kDiscovered);

    // Endpoint change invalidates cached provider models on reopen.
    cfg.providers["openrouter"].base_url = "http://127.0.0.1:4300/v1";
    ModelRuntime changed = ModelRuntime::FromConfig(http, cfg);
    CHECK_FALSE(changed.Catalog().HasProviderCache("openrouter"));
    CHECK(changed.Catalog().HasProviderCache("gemini"));
  }
}

TEST_CASE(
    "ModelRuntime::Inference::Stream: synchronous CancelToken cancellation "
    "inside MockStreamHook or on_event completes once without double-resume") {
  EventLoop loop;

  SUBCASE("MockStreamHook cancels CancelToken synchronously without finish") {
    CancelSource cancel;
    int cancel_cb_calls = 0;
    MockScript script{};
    script.hook = [&](const InferenceRequest&,
                      MockStreamControl) -> MockCancelCallback {
      cancel.Cancel();
      return [&]() { ++cancel_cb_calls; };
    };

    ModelRuntime rt = ModelRuntime::CreateMock(std::move(script));
    int completions = 0;
    std::optional<Status> result;
    const pike::OpId done = loop.CreateOp();
    auto handle =
        pike::StartTask(loop,
                        rt.Inference().Stream(InferenceRequest{.model = "mock"},
                                              {}, cancel.Token()),
                        [&](Status st) {
                          ++completions;
                          result = std::move(st);
                          loop.Complete(done);
                        });
    if (!result.has_value()) {
      REQUIRE(loop.RunUntil(done, EventLoop::Now() + std::chrono::seconds{2})
                  .has_value());
    }
    handle.Cancel();

    REQUIRE(result.has_value());
    CHECK(completions == 1);
    CHECK(cancel_cb_calls == 1);
    REQUIRE_FALSE(result->has_value());
    CHECK(result->error().code == ErrorCode::kCancelled);
    CHECK_FALSE(result->error().partial_output_emitted);
  }

  SUBCASE(
      "on_event cancels CancelToken synchronously during MockStreamHook emit") {
    CancelSource cancel;
    int cancel_cb_calls = 0;
    int event_calls = 0;
    MockScript script{};
    script.hook = [&](const InferenceRequest&,
                      MockStreamControl ctrl) -> MockCancelCallback {
      ctrl.emit(TextDelta{.text = "partial"});
      return [&]() { ++cancel_cb_calls; };
    };

    ModelRuntime rt = ModelRuntime::CreateMock(std::move(script));
    int completions = 0;
    std::optional<Status> result;
    const pike::OpId done = loop.CreateOp();
    auto handle = pike::StartTask(loop,
                                  rt.Inference().Stream(
                                      InferenceRequest{.model = "mock"},
                                      [&](const StreamEvent&) {
                                        ++event_calls;
                                        cancel.Cancel();
                                      },
                                      cancel.Token()),
                                  [&](Status st) {
                                    ++completions;
                                    result = std::move(st);
                                    loop.Complete(done);
                                  });
    if (!result.has_value()) {
      REQUIRE(loop.RunUntil(done, EventLoop::Now() + std::chrono::seconds{2})
                  .has_value());
    }
    handle.Cancel();

    REQUIRE(result.has_value());
    CHECK(completions == 1);
    CHECK(event_calls == 1);
    CHECK(cancel_cb_calls == 1);
    REQUIRE_FALSE(result->has_value());
    CHECK(result->error().code == ErrorCode::kCancelled);
    CHECK(result->error().partial_output_emitted);
  }
}

TEST_CASE(
    "ModelRuntime::Catalog::ResolveWireInfo: never guesses fallback protocol "
    "for configured providers with invalid protocol") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  RuntimeConfig cfg{};
  cfg.providers["bad_custom"] = ProviderRouteConfig{
      .protocol = std::nullopt,
      .protocol_name = "bogus_wire",
      .base_url = "https://bad.example.com/v1",
      .api_key = "sk-bad",
  };
  cfg.providers["anthropic"] = ProviderRouteConfig{
      .protocol = std::nullopt,
      .protocol_name = "invalid_preset_proto",
      .base_url = "https://custom-anthropic.example.com/v1",
      .api_key = "sk-ant-bad",
  };

  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  const auto custom_wire = rt.Catalog().ResolveWireInfo("bad_custom");
  CHECK(custom_wire.api.empty());
  CHECK(custom_wire.base_url == "https://bad.example.com/v1");

  const auto preset_wire = rt.Catalog().ResolveWireInfo("anthropic");
  CHECK(preset_wire.api.empty());
  CHECK(preset_wire.base_url == "https://custom-anthropic.example.com/v1");

  // Unconfigured built-in preset still resolves its preset wire API & base URL.
  const auto openai_wire = rt.Catalog().ResolveWireInfo("openai");
  CHECK(openai_wire.api == "openai-responses");
  CHECK_FALSE(openai_wire.base_url.empty());
}

TEST_CASE(
    "ModelRuntime: moved-from instance safely rejects async view operations") {
  EventLoop loop;
  ModelRuntime original = ModelRuntime::CreateMock({});
  ModelRuntime moved_to = std::move(original);
  (void)moved_to;

  const Status stream_st = RunTaskSync(
      loop, original.Inference().Stream(InferenceRequest{.model = "mock"}, {}));
  REQUIRE_FALSE(stream_st.has_value());
  CHECK(stream_st.error().code == ErrorCode::kInternal);

  const auto refresh_res = RunTaskSync(loop, original.Catalog().Refresh());
  REQUIRE_FALSE(refresh_res.has_value());
  CHECK(refresh_res.error().code == ErrorCode::kInternal);

  const Status prep_st =
      RunTaskSync(loop, original.Catalog().PrepareForExecution());
  REQUIRE_FALSE(prep_st.has_value());
  CHECK(prep_st.error().code == ErrorCode::kInternal);

  const auto probe_res =
      RunTaskSync(loop, original.Providers().Probe(
                            pike::ai::SavedProviderTarget{.name = "openai"}));
  REQUIRE_FALSE(probe_res.has_value());
  CHECK(probe_res.error().code == ErrorCode::kInternal);

  const auto reload_res = RunTaskSync(loop, original.Providers().Reload());
  REQUIRE_FALSE(reload_res.has_value());
  CHECK(reload_res.error().code == ErrorCode::kInternal);
}

TEST_CASE(
    "ModelRuntime::CreateMock: destroying runtime inside synchronous on_event "
    "cancels safely without UAF") {
  EventLoop loop;
  auto verify_destroy_on_first_event = [&](MockTurn turn) {
    MockScript script{};
    script.turns.push_back(std::move(turn));
    auto rt = std::make_optional(ModelRuntime::CreateMock(std::move(script)));

    int seen = 0;
    const Status st = RunTaskSync(
        loop, rt->Inference().Stream(InferenceRequest{.model = "mock"},
                                     [&](const StreamEvent&) {
                                       ++seen;
                                       rt.reset();
                                     }));
    CHECK(seen == 1);
    CHECK_FALSE(rt.has_value());
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kCancelled);
    CHECK(st.error().partial_output_emitted);
  };

  SUBCASE("scripted multi-event turn destroys runtime on first event") {
    verify_destroy_on_first_event(MockTurn{
        .events = {StreamEvent{TextDelta{"first"}},
                   StreamEvent{TextDelta{"second"}},
                   StreamEvent{StreamFinished{FinishReason::kStop}}},
    });
  }

  SUBCASE("SSE replay turn destroys runtime on first decoded event") {
    verify_destroy_on_first_event(MockTurn::Sse(sse::StreamBuilder{}
                                                    .ChatDelta("one")
                                                    .ChatDelta("two")
                                                    .ChatDone()
                                                    .Build()));
  }
}

TEST_CASE(
    "ModelRuntime::Catalog::ResolveSelection: explicit provider_hint overrides "
    "saved default_model from another provider") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  RuntimeConfig cfg{};
  cfg.providers["first"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = "http://127.0.0.1:18081/v1",
  };
  cfg.providers["second"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = "http://127.0.0.1:18082/v1",
  };
  cfg.declared_models["first"] = {DeclaredModelEntry{.id = "alpha"}};
  cfg.declared_models["second"] = {DeclaredModelEntry{.id = "beta"}};
  cfg.default_model = "first/alpha";

  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
  CHECK(rt.Catalog().DefaultModel() == "first/alpha");

  const auto sel_second =
      rt.Catalog().ResolveSelection(SelectionSpec{.provider_hint = "second"});
  REQUIRE(sel_second.has_value());
  CHECK(sel_second->provider == "second");
  CHECK(sel_second->model_key == "second/beta");

  const auto sel_default = rt.Catalog().ResolveSelection(SelectionSpec{});
  REQUIRE(sel_default.has_value());
  CHECK(sel_default->provider == "first");
  CHECK(sel_default->model_key == "first/alpha");
}

TEST_CASE(
    "ModelRuntime views: CatalogView and InferenceView convert cleanly to "
    "ConstCatalogView and ConstInferenceView") {
  ModelRuntime rt = ModelRuntime::CreateMock(MockScript{
      .models = {ModelInfo{.id = "m1", .name = "M1", .provider = "mock"}},
  });

  auto check_const_catalog = [](ModelRuntime::ConstCatalogView view) {
    CHECK(view.HasReadyProvider());
    CHECK(view.AvailableModels().size() == 1U);
    CHECK(view.DefaultModel() == "m1");
  };
  auto check_const_catalog_ref =
      [](const ModelRuntime::ConstCatalogView& view) {
        CHECK(view.IsOffline());
        CHECK(view.ResolveModel("m1").has_value());
      };
  auto check_const_inference = [](ModelRuntime::ConstInferenceView view) {
    CHECK(view.IsMock());
    CHECK(view.RecordedRequests().empty());
  };

  auto cat_view = rt.Catalog();
  auto inf_view = rt.Inference();
  check_const_catalog(cat_view);
  check_const_catalog_ref(cat_view);
  check_const_inference(inf_view);
}

TEST_CASE(
    "ModelRuntime::Providers().Probe and Refresh: CancelToken, coroutine "
    "teardown, and owner destruction cancel cleanly") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  LoopbackHttpServer server(
      loop, [](std::string_view) { return HttpResponseScript{.hang = true}; });
  REQUIRE(server.ok());

  RuntimeConfig cfg{};
  cfg.providers["gw"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl(),
      .api_key = "sk-gw",
  };

  SUBCASE("Probe cancels via CancelToken and coroutine teardown") {
    ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
    CancelSource cancel;
    std::optional<pike::Result<pike::ai::ProviderProbeResult>> outcome;
    auto op = pike::StartTask(
        loop,
        rt.Providers().Probe(pike::ai::SavedProviderTarget{.name = "gw"}, {},
                             cancel.Token()),
        [&outcome](pike::Result<pike::ai::ProviderProbeResult> r) {
          outcome = std::move(r);
        });
    CHECK(http.InFlightCount() == 1U);
    cancel.Cancel();
    REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    REQUIRE(outcome.has_value());
    REQUIRE_FALSE(outcome->has_value());
    CHECK(outcome->error().code == ErrorCode::kCancelled);
    CHECK(http.InFlightCount() == 0U);

    auto op2 = pike::StartTask(
        loop, rt.Providers().Probe(pike::ai::SavedProviderTarget{.name = "gw"}),
        [](pike::Result<pike::ai::ProviderProbeResult>) {});
    CHECK(http.InFlightCount() == 1U);
    op2.Cancel();
    CHECK(http.InFlightCount() == 0U);
  }

  SUBCASE("Destroying ModelRuntime while Refresh or Probe is hanging cancels") {
    {
      auto rt = std::make_optional(ModelRuntime::FromConfig(http, cfg));
      std::optional<pike::Result<CatalogRefreshReport>> outcome;
      auto op = pike::StartTask(
          loop, rt->Catalog().Refresh(CatalogRefreshOptions{.provider = "gw"}),
          [&outcome](pike::Result<CatalogRefreshReport> r) {
            outcome = std::move(r);
          });
      CHECK(http.InFlightCount() == 1U);
      rt.reset();
      REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + std::chrono::seconds{2})
                  .has_value());
      REQUIRE(outcome.has_value());
      REQUIRE_FALSE(outcome->has_value());
      CHECK(http.InFlightCount() == 0U);
    }
    {
      auto rt = std::make_optional(ModelRuntime::FromConfig(http, cfg));
      std::optional<pike::Result<pike::ai::ProviderProbeResult>> outcome;
      auto op = pike::StartTask(
          loop,
          rt->Providers().Probe(pike::ai::SavedProviderTarget{.name = "gw"}),
          [&outcome](pike::Result<pike::ai::ProviderProbeResult> r) {
            outcome = std::move(r);
          });
      CHECK(http.InFlightCount() == 1U);
      rt.reset();
      REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + std::chrono::seconds{2})
                  .has_value());
      REQUIRE(outcome.has_value());
      REQUIRE_FALSE(outcome->has_value());
      CHECK(http.InFlightCount() == 0U);
    }
  }
}

TEST_CASE(
    "ModelRuntime::FromConfig: protocol encoding edge cases for direct arena "
    "serialization and OpenAI stream codec") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::string last_body;
  LoopbackHttpServer server(
      loop, [&last_body](std::string_view raw) -> HttpResponseScript {
        const auto parsed = ParseRecordedRequest(raw);
        last_body = parsed.body;
        if (parsed.target == "/v1/messages") {
          return sse::StreamBuilder{}
              .AnthropicText(0, "ok")
              .AnthropicMessageStop()
              .Response();
        }
        if (parsed.target == "/v1/responses") {
          return sse::StreamBuilder{}
              .ResponsesTextDelta("ok")
              .ResponsesCompleted()
              .Response();
        }
        if (parsed.target.find(":streamGenerateContent") != std::string::npos) {
          return sse::StreamBuilder{}
              .GeminiCandidate(R"([{"text":"ok"}])", "STOP")
              .Response();
        }
        return sse::StreamBuilder{}
            .ChatDelta("ok", {}, "stop")
            .ChatDone()
            .Response();
      });
  REQUIRE(server.ok());

  RuntimeConfig cfg{};
  cfg.providers["ant"] = {
      .protocol = ProviderProtocol::kAnthropicMessages,
      .base_url = server.BaseUrl(),
      .api_key = "sk-ant",
  };
  cfg.providers["oai"] = {
      .protocol = ProviderProtocol::kOpenAiResponses,
      .base_url = server.BaseUrl(),
      .api_key = "sk-oai",
  };
  cfg.providers["gem"] = {
      .protocol = ProviderProtocol::kGeminiGenerateContent,
      .base_url = server.BaseUrl(),
      .api_key = "sk-gem",
  };
  cfg.providers["gw"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl(),
      .api_key = "sk-gw",
  };
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  SUBCASE(
      "Anthropic skips trailing thinking block for cache_control and prepends "
      "tool fallback text for image-only tool_result") {
    InferenceRequest req;
    req.model = "ant/claude-sonnet-4";
    req.cache = CachePlan{.retention = CacheRetention::kShort,
                          .message_breakpoints = {0}};
    req.messages = {
        ModelMessage{
            .role = MessageRole::kAssistant,
            .blocks = {TextBlock{.text = "visible"},
                       ThinkingBlock{.thinking = "tail", .signature = "sig"}},
        },
        ModelMessage{
            .role = MessageRole::kTool,
            .content = "fallback text",
            .tool_call_id = "tu_img",
            .content_blocks = {ImageBlock{.data = "AAAA",
                                          .mime_type = "image/png"}},
        },
    };
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
    const auto doc = ParseJson(last_body);
    const auto* msgs = doc.GetArray("messages");
    REQUIRE(msgs != nullptr);
    REQUIRE(msgs->size() == 2U);
    const auto* m0 = (*msgs)[0].GetArray("content");
    REQUIRE(m0 != nullptr);
    REQUIRE(m0->size() == 2U);
    CHECK((*m0)[0].Contains("cache_control"));
    CHECK_FALSE((*m0)[1].Contains("cache_control"));
    const auto* tr_content =
        pike::test::RequireAt(pike::test::RequireField((*msgs)[1], "content"),
                              0U)
            .GetArray("content");
    REQUIRE(tr_content != nullptr);
    REQUIRE(tr_content->size() == 2U);
    CHECK((*tr_content)[0].GetString("text") == "fallback text");
    CHECK((*tr_content)[1].GetString("type") == "image");
  }

  SUBCASE(
      "OpenAI Responses truncates prompt_cache_key to 64 chars, sets 24h "
      "retention, maps kSystem to developer, and encodes multimodal tool "
      "output") {
    InferenceRequest req;
    req.model = "oai/gpt-5";
    req.cache = CachePlan{.retention = CacheRetention::kLong,
                          .routing_key = std::string(80, 'k')};
    req.messages = {
        ModelMessage{.role = MessageRole::kSystem, .content = "dev note"},
        ModelMessage{
            .role = MessageRole::kTool,
            .content = "tool summary",
            .tool_call_id = "call_m",
            .content_blocks = {ImageBlock{.data = "BBBB",
                                          .mime_type = "image/webp"}},
        },
    };
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
    const auto doc = ParseJson(last_body);
    CHECK(doc.GetString("prompt_cache_key") == std::string(64, 'k'));
    CHECK(doc.GetString("prompt_cache_retention") == "24h");
    const auto* input = doc.GetArray("input");
    REQUIRE(input != nullptr);
    REQUIRE(input->size() == 2U);
    CHECK((*input)[0].GetString("role") == "developer");
    const auto* out_arr = (*input)[1].GetArray("output");
    REQUIRE(out_arr != nullptr);
    REQUIRE(out_arr->size() == 2U);
    CHECK((*out_arr)[0].GetString("text") == "tool summary");
    CHECK((*out_arr)[1].GetString("image_url") ==
          "data:image/webp;base64,BBBB");
  }

  SUBCASE(
      "Gemini sanitizes nested schemas recursively and attaches pending "
      "thoughtSignature onto functionCall") {
    InferenceRequest req;
    req.model = "gem/gemini-2.5-pro";
    req.tools = {ToolSchema{
        .name = "nested_tool",
        .description = "Nested schema",
        .parameters_json =
            R"({"$schema":"x","type":"object","additionalProperties":false,"properties":{"items":{"type":"array","items":{"type":"object","additionalProperties":false,"properties":{"a":{"type":"string"}}}}}})",
    }};
    req.messages = {
        ModelMessage{
            .role = MessageRole::kAssistant,
            .blocks = {ThinkingBlock{.thinking = "",
                                     .signature = "pending_sig"},
                       ToolUseBlock{.id = "gc_9",
                                    .name = "nested_tool",
                                    .input_json = R"({"a":1})"}},
        },
        ModelMessage{
            .role = MessageRole::kTool,
            .content = "ok",
            .tool_call_id = "gc_9",
            .content_blocks = {ImageBlock{.data = "CCCC",
                                          .mime_type = "image/png"}},
        },
    };
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
    const auto doc = ParseJson(last_body);
    const auto& params = pike::test::RequireField(
        pike::test::RequireAt(
            pike::test::RequireField(
                pike::test::RequireAt(pike::test::RequireField(doc, "tools"),
                                      0U),
                "functionDeclarations"),
            0U),
        "parameters");
    CHECK_FALSE(params.Contains("$schema"));
    CHECK_FALSE(params.Contains("additionalProperties"));
    const auto& item_schema = pike::test::RequireField(
        pike::test::RequireField(pike::test::RequireField(params, "properties"),
                                 "items"),
        "items");
    CHECK_FALSE(item_schema.Contains("additionalProperties"));

    const auto* contents = doc.GetArray("contents");
    REQUIRE(contents != nullptr);
    REQUIRE(contents->size() == 2U);
    const auto& fc_part = pike::test::RequireAt(
        pike::test::RequireField((*contents)[0], "parts"), 0U);
    CHECK(fc_part.GetString("thoughtSignature") == "pending_sig");
    const auto* tool_parts = (*contents)[1].GetArray("parts");
    REQUIRE(tool_parts != nullptr);
    REQUIRE(tool_parts->size() == 2U);
    CHECK((*tool_parts)[0].Contains("functionResponse"));
    CHECK((*tool_parts)[1].Contains("inlineData"));
  }

  SUBCASE(
      "OpenAI Chat Completions emits null content for tool-only assistant and "
      "decodes cost objects, reasoning_details, and invalid field errors") {
    InferenceRequest req;
    req.model = "gw/local-model";
    req.messages = {
        ModelMessage{
            .role = MessageRole::kAssistant,
            .blocks = {ThinkingBlock{.thinking = "step1"},
                       ToolUseBlock{.id = "c1",
                                    .name = "bash",
                                    .input_json = R"({"cmd":"ls"})"}},
        },
        ModelMessage{
            .role = MessageRole::kTool,
            .content = "img output",
            .tool_call_id = "c1",
            .content_blocks = {ImageBlock{.data = "DDDD",
                                          .mime_type = "image/png"}},
        },
    };
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, {})).has_value());
    const auto doc = ParseJson(last_body);
    const auto* msgs = doc.GetArray("messages");
    REQUIRE(msgs != nullptr);
    REQUIRE(msgs->size() == 2U);
    CHECK(pike::test::RequireField((*msgs)[0], "content").IsNull());
    CHECK((*msgs)[0].GetString("reasoning_content") == "step1");
    const auto* tc = (*msgs)[0].GetArray("tool_calls");
    REQUIRE(tc != nullptr);
    REQUIRE(tc->size() == 1U);
    const auto* tool_content = (*msgs)[1].GetArray("content");
    REQUIRE(tool_content != nullptr);
    REQUIRE(tool_content->size() == 2U);
    CHECK((*tool_content)[0].GetString("text") == "img output");

    // Verify OpenAiStreamDecoder with cost object, cost_details,
    // reasoning_details merge, and invalid field rejection.
    {
      const std::string sse_ok =
          "data: {\"choices\":[{\"delta\":{\"reasoning_details\":["
          "{\"type\":\"reasoning.text\",\"id\":\"r1\",\"text\":\"a\",\"index\":"
          "0},"
          "{\"type\":\"reasoning.text\",\"text\":\"b\",\"signature\":\"sig1\"},"
          "{\"type\":\"reasoning.summary\",\"summary\":\"sum\"},"
          "{\"type\":\"reasoning.encrypted\",\"data\":\"enc\"}"
          "]}}]}\n\n"
          "data: "
          "{\"choices\":[{\"delta\":{\"content\":\"done\"},\"finish_reason\":"
          "\"stop\"}],"
          "\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":20,"
          "\"cost\":{\"input\":0.1,\"output\":0.2,\"cacheRead\":0.05,"
          "\"cacheWrite\":0.01},"
          "\"cost_details\":{\"upstream_inference_cost\":0.36}}}\n\n"
          "data: [DONE]\n\n";
      ModelRuntime mock_rt =
          ModelRuntime::CreateMock(MockScript{.sse_replay = sse_ok});
      StreamEventCollector col;
      REQUIRE(RunTaskSync(
                  loop, mock_rt.Inference().Stream(
                            InferenceRequest{.model = "mock"}, col.Callback()))
                  .has_value());
      CHECK(col.text == "done");
      CHECK_FALSE(col.thinking_signature.empty());
      const auto sig_arr = ParseJson(col.thinking_signature);
      REQUIRE(sig_arr.IsArray());
      REQUIRE(sig_arr.AsArray()->size() == 3U);
      CHECK((*sig_arr.AsArray())[0].GetString("text") == "ab");
      CHECK((*sig_arr.AsArray())[0].GetString("signature") == "sig1");
      REQUIRE(col.usage.has_value());
      REQUIRE(col.usage->cost.has_value());
      CHECK(col.usage->cost->cache_read == doctest::Approx(0.05));
      CHECK(col.usage->cost->total == doctest::Approx(0.36));
    }
    {
      const std::string sse_bad_cost_ignored =
          "data: "
          "{\"choices\":[{\"delta\":{\"content\":\"hi\"},\"finish_reason\":"
          "\"stop\"}],"
          "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5,\"cost\":{"
          "\"input\":\"not-a-number\"}}}\n\n"
          "data: [DONE]\n\n";
      ModelRuntime mock_rt = ModelRuntime::CreateMock(
          MockScript{.sse_replay = sse_bad_cost_ignored});
      StreamEventCollector col;
      REQUIRE(RunTaskSync(
                  loop, mock_rt.Inference().Stream(
                            InferenceRequest{.model = "mock"}, col.Callback()))
                  .has_value());
      REQUIRE(col.usage.has_value());
      CHECK_FALSE(col.usage->cost.has_value());
    }
    {
      const std::string sse_bad_field =
          "data: {\"choices\":[{\"delta\":{\"content\":12345}}]}\n\n";
      ModelRuntime mock_rt =
          ModelRuntime::CreateMock(MockScript{.sse_replay = sse_bad_field});
      const Status st = RunTaskSync(
          loop,
          mock_rt.Inference().Stream(InferenceRequest{.model = "mock"}, {}));
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kParseError);
    }
  }
}
