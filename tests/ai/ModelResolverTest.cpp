#include <doctest/doctest.h>

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike::ai;
using TL = ThinkingLevel;

ModelInfo MkModel(std::string id, std::string name, std::string prov,
                  std::int64_t ctx, std::int64_t out, bool img = false,
                  std::vector<TL> lvls = {}) {
  ModelInfo m{.id = std::move(id),
              .name = std::move(name),
              .provider = std::move(prov),
              .input_modalities = {InputModality::kText},
              .reasoning_levels = std::move(lvls),
              .context_window = ctx,
              .max_output_tokens = out};
  if (img) m.input_modalities.push_back(InputModality::kImage);
  return m;
}

std::vector<ModelInfo> SampleCatalog() {
  return {
      MkModel("claude-sonnet-4-5-20250929", "Claude Sonnet 4.5 (2025-09-29)",
              "anthropic", 200000, 16384, true,
              {TL::kLow, TL::kMedium, TL::kHigh}),
      MkModel("claude-sonnet-4-5", "Claude Sonnet 4.5", "anthropic", 200000,
              16384, true, {TL::kLow, TL::kMedium, TL::kHigh, TL::kXHigh}),
      MkModel("gpt-4o-mini", "GPT-4o mini", "openai", 128000, 16384),
      MkModel("shared-model", "Shared Model", "anthropic", 100000, 8192),
      MkModel("shared-model", "Shared Model", "openai", 100000, 8192),
      MkModel("qwen/qwen3-coder:exacto", "Qwen3 Coder Exacto", "openrouter",
              262144, 32768),
  };
}

}  // namespace

TEST_CASE("ModelResolver: ResolveCliModel, scope, fuzzy, thinking, format") {
  const auto cat = SampleCatalog();

  SUBCASE("ResolveCliModel") {
    struct Case {
      std::string_view spec, id, prov;
      std::optional<TL> in_t, out_t;
    };
    constexpr Case kCases[] = {
        {"anthropic/claude-sonnet-4-5:high", "claude-sonnet-4-5", "anthropic",
         std::nullopt, TL::kHigh},
        {"sonnet:low", "claude-sonnet-4-5", "anthropic", TL::kXHigh,
         TL::kXHigh},
        {"sonnet", "claude-sonnet-4-5", "anthropic", std::nullopt,
         std::nullopt},
        {"qwen/qwen3-coder:exacto", "qwen/qwen3-coder:exacto", "openrouter",
         std::nullopt, std::nullopt},
        {"openai/shared-model", "shared-model", "openai", std::nullopt,
         std::nullopt},
        {"shared-model", "", "", std::nullopt, std::nullopt},
        {"does-not-exist", "", "", std::nullopt, std::nullopt},
    };
    for (const auto& tc : kCases) {
      CAPTURE(tc.spec);
      const auto r = ResolveCliModel(tc.spec, cat, tc.in_t);
      if (tc.id.empty()) {
        CHECK_FALSE(r.model.has_value());
        CHECK_FALSE(r.error.empty());
      } else {
        REQUIRE(r.error.empty());
        REQUIRE(r.model.has_value());
        CHECK(r.model->id == tc.id);
        CHECK(r.model->provider == tc.prov);
        CHECK(r.thinking_level == tc.out_t);
      }
    }
  }

  SUBCASE("ResolveModelScope, FuzzyFilterModels, thinking, FormatTokenCount") {
    const std::vector<std::string> pats{"anthropic/*:high", "gpt-4o-mini",
                                        "anthropic/claude-sonnet-4-5",
                                        "no-such-model"};
    const auto sc = ResolveModelScope(pats, cat);
    REQUIRE(sc.scoped_models.size() == 4);
    constexpr std::pair<std::string_view, std::optional<TL>> kSc[] = {
        {"claude-sonnet-4-5-20250929", TL::kHigh},
        {"claude-sonnet-4-5", TL::kHigh},
        {"shared-model", TL::kHigh},
        {"gpt-4o-mini", std::nullopt},
    };
    for (std::size_t i = 0; i < 4; ++i) {
      CAPTURE(i);
      CHECK(sc.scoped_models[i].model.id == kSc[i].first);
      CHECK(sc.scoped_models[i].thinking_level == kSc[i].second);
    }
    REQUIRE(sc.warnings.size() == 1);
    CHECK(sc.warnings[0].find("no-such-model") != std::string::npos);

    const auto ant = FuzzyFilterModels(cat, "anth son");
    REQUIRE(ant.size() == 2);
    CHECK(ant[0].provider == "anthropic");
    CHECK(ant[0].id == "claude-sonnet-4-5-20250929");
    CHECK(ant[1].provider == "anthropic");
    CHECK(ant[1].id == "claude-sonnet-4-5");
    const auto oai = FuzzyFilterModels(cat, "openai shared");
    REQUIRE(oai.size() == 1);
    CHECK(oai[0].provider == "openai");
    CHECK(oai[0].id == "shared-model");

    CHECK(AvailableThinkingLevels(cat[1]) ==
          std::vector<TL>{TL::kOff, TL::kLow, TL::kMedium, TL::kHigh,
                          TL::kXHigh});
    CHECK(AvailableThinkingLevels(cat[2]) == std::vector<TL>{TL::kOff});
    for (const auto& [tok, exp] :
         std::initializer_list<std::pair<std::int64_t, std::string_view>>{
             {200000, "200K"},
             {128000, "128K"},
             {1000000, "1M"},
             {1500000, "1.5M"},
             {512, "512"},
             {0, "—"},
             {-1, "—"}}) {
      CAPTURE(tok);
      CHECK(FormatTokenCount(tok) == exp);
    }
  }
}
