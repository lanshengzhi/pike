#include "TestDsl.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace output_limit_test {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::testing;

// An Anthropic model whose answer to every prompt is `kAnswerTokens` long and
// is cut off at the `max_tokens` of the request, as the API does.
struct LongAnswer {
  static constexpr std::int64_t kAnswerTokens = 20'000;

  EventLoop loop{};
  HttpClient http{HttpClient::CreateUntraced(loop)};
  std::vector<std::int64_t> max_tokens{};
  std::vector<std::int64_t> thinking_budgets{};
  std::int64_t input_tokens{10};
  LoopbackHttpServer srv{
      loop, [this](std::string_view raw) {
        const auto body = json::ParseDoc(ParseRecordedRequest(raw).body);
        const std::int64_t limit = body->Root().GetInt64("max_tokens").value();
        max_tokens.push_back(limit);
        thinking_budgets.push_back(body->Root()
                                       .Find("thinking")
                                       .GetInt64("budget_tokens")
                                       .value_or(0));
        const bool cut = limit < kAnswerTokens;
        return sse::SseResponse(
            {sse::StreamBuilder{}
                 .AnthropicMessageStart(input_tokens)
                 .AnthropicText(0, cut ? "half an" : "a whole answer")
                 .AnthropicMessageDelta(cut ? "max_tokens" : "end_turn",
                                        cut ? limit : kAnswerTokens)
                 .AnthropicMessageStop()
                 .Build()});
      }};
  TempDir ws{};
  tools::ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  ModelRuntime Models(DeclaredModelEntry model) {
    REQUIRE(srv.ok());
    RuntimeConfig cfg{};
    cfg.providers["ant"] = {.protocol = ProviderProtocol::kAnthropicMessages,
                            .base_url = srv.BaseUrl(),
                            .api_key = "k"};
    model.id = "m";
    cfg.declared_models["ant"] = {std::move(model)};
    return ModelRuntime::FromConfig(http, std::move(cfg));
  }
};

TEST_CASE("Output limit: a Prompt Run may use all the output the model has") {
  LongAnswer f;
  auto models =
      f.Models({.context_window = 200'000, .max_output_tokens = 64'000});
  auto c = OpenInMemorySession(f.loop, models, f.pipe, "s-output",
                               {.model = "ant/m"});
  REQUIRE(PromptSync(f.loop, *c, "write a long answer").has_value());
  CHECK(f.max_tokens == std::vector<std::int64_t>{64'000});
  CHECK(LastAssistantText(c->Snapshot()) == "a whole answer");
}

TEST_CASE("Output limit: it leaves room for the input in the context window") {
  LongAnswer f;
  auto models =
      f.Models({.context_window = 200'000, .max_output_tokens = 64'000});
  auto c = OpenInMemorySession(f.loop, models, f.pipe, "s-window",
                               {.model = "ant/m"});
  f.input_tokens = 130'000;
  REQUIRE(PromptSync(f.loop, *c, "read all of this").has_value());
  REQUIRE(PromptSync(f.loop, *c, "go on").has_value());
  REQUIRE(f.max_tokens.size() == 2U);
  // The API refuses a request whose input and limit exceed the window together.
  CHECK(f.max_tokens[1] >= LongAnswer::kAnswerTokens);
  CHECK(f.max_tokens[1] + 130'000 + LongAnswer::kAnswerTokens <= 200'000);
}

TEST_CASE("Output limit: summarizing a long session leaves room for it") {
  LongAnswer f;
  auto models =
      f.Models({.context_window = 100'000, .max_output_tokens = 64'000});
  SessionCoordinator::Config cfg{.model = "ant/m"};
  cfg.compaction.keep_recent_tokens = 1;
  auto c =
      OpenInMemorySession(f.loop, models, f.pipe, "s-summary", std::move(cfg));
  constexpr std::int64_t kPromptTokens = 60'000;  // At 4 characters each.
  REQUIRE(
      PromptSync(f.loop, *c, std::string(kPromptTokens * 4, 'x')).has_value());
  REQUIRE(PromptSync(f.loop, *c, "go on").has_value());
  const std::size_t before = f.max_tokens.size();
  REQUIRE(c->Submit(CompactSession{}).has_value());
  REQUIRE(PumpUntil(f.loop, [&] { return f.max_tokens.size() > before; }));
  CHECK(f.max_tokens[before] + kPromptTokens <= 100'000);
}

TEST_CASE("Output limit: a thinking budget stays inside a small model's") {
  LongAnswer f;
  auto models =
      f.Models({.context_window = 200'000,
                .max_output_tokens = 6'000,
                .reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kHigh)});
  auto c =
      OpenInMemorySession(f.loop, models, f.pipe, "s-small",
                          {.model = "ant/m", .thinking = ThinkingLevel::kHigh});
  REQUIRE_FALSE(PromptSync(f.loop, *c, "think").has_value());
  CHECK(c->Snapshot().last_outcome == RunOutcome::kTruncated);
  CHECK(LastAssistantText(c->Snapshot()) == "half an");
  CHECK(f.max_tokens == std::vector<std::int64_t>{6'000});
  // The API wants a budget below the limit; the rest is for the answer.
  CHECK(f.thinking_budgets == std::vector<std::int64_t>{6'000 - 1'024});
}

TEST_CASE("Output limit: Claude models without metadata") {
  LongAnswer f;
  RuntimeConfig cfg{};
  cfg.providers["ant"] = {.protocol = ProviderProtocol::kAnthropicMessages,
                          .base_url = f.srv.BaseUrl(),
                          .api_key = "k"};
  const auto models = ModelRuntime::FromConfig(f.http, std::move(cfg));
  const auto limit = [&](std::string_view id) {
    const auto info = models.Catalog().ResolveModel("ant/" + std::string{id});
    return info ? info->max_output_tokens : -1;
  };
  CHECK(limit("claude-opus-4-20250514") == 32'000);
  CHECK(limit("claude-opus-4-0") == 32'000);
  CHECK(limit("claude-opus-4-1-20250805") == 32'000);
  CHECK(limit("claude-opus-4-5") == 64'000);
  CHECK(limit("claude-sonnet-4-20250514") == 64'000);
}

}  // namespace output_limit_test
