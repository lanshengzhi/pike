#include <doctest/doctest.h>

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"

#include <string>
#include <vector>

namespace {

using pike::ai::AvailableThinkingLevels;
using pike::ai::FormatTokenCount;
using pike::ai::FuzzyFilterModels;
using pike::ai::InputModality;
using pike::ai::ModelInfo;
using pike::ai::ResolveCliModel;
using pike::ai::ResolveModelScope;
using pike::ai::ThinkingLevel;

std::vector<ModelInfo> SampleCatalog() {
  return {
      ModelInfo{
          .id = "claude-sonnet-4-5-20250929",
          .name = "Claude Sonnet 4.5 (2025-09-29)",
          .provider = "anthropic",
          .input_modalities = {InputModality::kText, InputModality::kImage},
          .reasoning_levels = {ThinkingLevel::kLow, ThinkingLevel::kMedium,
                               ThinkingLevel::kHigh},
          .context_window = 200000,
          .max_output_tokens = 16384,
      },
      ModelInfo{
          .id = "claude-sonnet-4-5",
          .name = "Claude Sonnet 4.5",
          .provider = "anthropic",
          .input_modalities = {InputModality::kText, InputModality::kImage},
          .reasoning_levels = {ThinkingLevel::kLow, ThinkingLevel::kMedium,
                               ThinkingLevel::kHigh, ThinkingLevel::kXHigh},
          .context_window = 200000,
          .max_output_tokens = 16384,
      },
      ModelInfo{
          .id = "gpt-4o-mini",
          .name = "GPT-4o mini",
          .provider = "openai",
          .input_modalities = {InputModality::kText},
          .context_window = 128000,
          .max_output_tokens = 16384,
      },
      ModelInfo{
          .id = "shared-model",
          .name = "Shared Model",
          .provider = "anthropic",
          .context_window = 100000,
          .max_output_tokens = 8192,
      },
      ModelInfo{
          .id = "shared-model",
          .name = "Shared Model",
          .provider = "openai",
          .context_window = 100000,
          .max_output_tokens = 8192,
      },
      ModelInfo{
          .id = "qwen/qwen3-coder:exacto",
          .name = "Qwen3 Coder Exacto",
          .provider = "openrouter",
          .context_window = 262144,
          .max_output_tokens = 32768,
      },
  };
}

}  // namespace

TEST_CASE(
    "ModelResolver: ResolveCliModel matches exact, fuzzy, provider/id, and "
    ":thinking") {
  const auto catalog = SampleCatalog();

  SUBCASE("exact provider/id and thinking suffix") {
    const auto res =
        ResolveCliModel("anthropic/claude-sonnet-4-5:high", catalog);
    REQUIRE(res.error.empty());
    REQUIRE(res.model.has_value());
    CHECK(res.model->id == "claude-sonnet-4-5");
    CHECK(res.model->provider == "anthropic");
    CHECK(res.thinking_level == ThinkingLevel::kHigh);
  }

  SUBCASE("explicit --thinking takes precedence over :thinking suffix") {
    const auto res =
        ResolveCliModel("sonnet:low", catalog, ThinkingLevel::kXHigh);
    REQUIRE(res.error.empty());
    REQUIRE(res.model.has_value());
    CHECK(res.model->id == "claude-sonnet-4-5");
    CHECK(res.thinking_level == ThinkingLevel::kXHigh);
  }

  SUBCASE("fuzzy match prefers alias over dated version") {
    const auto res = ResolveCliModel("sonnet", catalog);
    REQUIRE(res.error.empty());
    REQUIRE(res.model.has_value());
    CHECK(res.model->id == "claude-sonnet-4-5");
  }

  SUBCASE("literal colon model id is preserved before thinking split") {
    const auto res = ResolveCliModel("qwen/qwen3-coder:exacto", catalog);
    REQUIRE(res.error.empty());
    REQUIRE(res.model.has_value());
    CHECK(res.model->id == "qwen/qwen3-coder:exacto");
    CHECK(!res.thinking_level.has_value());
  }

  SUBCASE("ambiguous bare model id across providers reports error") {
    const auto res = ResolveCliModel("shared-model", catalog);
    CHECK(!res.model.has_value());
    CHECK(!res.error.empty());

    const auto qualified = ResolveCliModel("openai/shared-model", catalog);
    REQUIRE(qualified.error.empty());
    REQUIRE(qualified.model.has_value());
    CHECK(qualified.model->provider == "openai");
  }

  SUBCASE("unknown model reports error") {
    const auto res = ResolveCliModel("does-not-exist", catalog);
    CHECK(!res.model.has_value());
    CHECK(!res.error.empty());
  }
}

TEST_CASE(
    "ModelResolver: ResolveModelScope expands globs, thinking levels, and "
    "deduplicates") {
  const auto catalog = SampleCatalog();
  const std::vector<std::string> patterns{"anthropic/*:high", "gpt-4o-mini",
                                          "anthropic/claude-sonnet-4-5",
                                          "no-such-model"};
  const auto scope = ResolveModelScope(patterns, catalog);
  REQUIRE(scope.scoped_models.size() == 4);
  CHECK(scope.scoped_models[0].model.id == "claude-sonnet-4-5-20250929");
  CHECK(scope.scoped_models[0].thinking_level == ThinkingLevel::kHigh);
  CHECK(scope.scoped_models[1].model.id == "claude-sonnet-4-5");
  CHECK(scope.scoped_models[1].thinking_level == ThinkingLevel::kHigh);
  CHECK(scope.scoped_models[2].model.id == "shared-model");
  CHECK(scope.scoped_models[3].model.id == "gpt-4o-mini");
  CHECK(!scope.scoped_models[3].thinking_level.has_value());
  REQUIRE(scope.warnings.size() == 1);
  CHECK(scope.warnings[0].find("no-such-model") != std::string::npos);
}

TEST_CASE("ModelResolver filters models using multiple search terms") {
  const auto catalog = SampleCatalog();

  const auto anthropic_sonnet = FuzzyFilterModels(catalog, "anth son");
  REQUIRE(anthropic_sonnet.size() == 2);
  CHECK(anthropic_sonnet[0].provider == "anthropic");
  CHECK(anthropic_sonnet[0].id == "claude-sonnet-4-5-20250929");
  CHECK(anthropic_sonnet[1].provider == "anthropic");
  CHECK(anthropic_sonnet[1].id == "claude-sonnet-4-5");

  const auto openai_shared = FuzzyFilterModels(catalog, "openai shared");
  REQUIRE(openai_shared.size() == 1);
  CHECK(openai_shared[0].provider == "openai");
  CHECK(openai_shared[0].id == "shared-model");
}

TEST_CASE(
    "ModelResolver offers thinking levels according to model capability") {
  const auto catalog = SampleCatalog();
  const auto reasoning_levels = AvailableThinkingLevels(catalog[1]);
  CHECK(reasoning_levels ==
        std::vector<ThinkingLevel>{ThinkingLevel::kOff, ThinkingLevel::kLow,
                                   ThinkingLevel::kMedium, ThinkingLevel::kHigh,
                                   ThinkingLevel::kXHigh});

  const auto non_reasoning_levels = AvailableThinkingLevels(catalog[2]);
  CHECK(non_reasoning_levels ==
        std::vector<ThinkingLevel>{ThinkingLevel::kOff});
}

TEST_CASE("ModelResolver formats token counts for display") {
  constexpr std::pair<std::int64_t, std::string_view> kCases[] = {
      {200000, "200K"}, {128000, "128K"}, {1000000, "1M"}, {1500000, "1.5M"},
      {512, "512"},     {0, "—"},         {-1, "—"},
  };
  for (const auto& [tokens, expected] : kCases) {
    CAPTURE(tokens);
    CHECK(FormatTokenCount(tokens) == expected);
  }
}
