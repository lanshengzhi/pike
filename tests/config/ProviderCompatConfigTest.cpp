#include "JsonContractChecks.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/config/Settings.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace provider_compat_test {

using pike::config::DeclaredModelConfig;
using pike::config::DiagnosticSeverity;
using pike::config::LoadSettings;
using pike::config::ProviderCompatConfig;
using pike::config::ProviderEndpointConfig;
using pike::config::ResourceDiagnostic;
using pike::config::ThinkingBudgetsConfig;
using pike::config::UpdateUserSettings;
using pike::config::UserSettingsPatch;
using pike::test::AssertJsonSnakeCase;
using pike::test::ReadFile;
using pike::test::TempDir;
using pike::test::WriteFileWithParents;

bool HasCompatDiag(const std::vector<ResourceDiagnostic>& ds,
                   DiagnosticSeverity sev, std::string_view needle) {
  return std::ranges::any_of(ds, [&](const ResourceDiagnostic& d) {
    return d.severity == sev && d.message.find(needle) != std::string::npos;
  });
}

}  // namespace provider_compat_test

TEST_CASE("Settings: ProviderCompat and thinking_budgets config") {
  using namespace provider_compat_test;
  TempDir tmp;
  const std::string cdir = tmp.Path() + "/cfg";
  const std::string pdir = tmp.Path() + "/proj";
  const std::string ucfg = cdir + "/config.json";
  const std::string pcfg = pdir + "/.pike/config.json";
  auto wu = [&](std::string_view s) { WriteFileWithParents(ucfg, s); };
  auto wp = [&](std::string_view s) { WriteFileWithParents(pcfg, s); };
  auto ld = [&](bool trusted) { return LoadSettings(pdir, cdir, trusted); };

  SUBCASE("parses provider compat, per-model compat, and thinking_budgets") {
    wu(R"({
      "thinking_budgets": {
        "minimal": 512,
        "low": 1536,
        "medium": 6144,
        "high": 20480
      },
      "providers": {
        "proxy": {
          "protocol": "openai_chat_completions",
          "base_url": "https://proxy.example/v1",
          "api_key_env": "PROXY_API_KEY",
          "compat": {
            "max_tokens_field": "MAX_COMPLETION_TOKENS",
            "thinking_format": "OpenRouter",
            "supports_developer_role": true,
            "supports_store": false,
            "supports_usage_in_streaming": false,
            "cache_control_format": "ANTHROPIC",
            "force_adaptive_thinking": true
          },
          "models": [
            {
              "id": "custom/deepseek",
              "compat": {
                "thinking_format": "deepseek",
                "supports_usage_in_streaming": true,
                "cache_control_format": "none"
              }
            }
          ]
        }
      }
    })");

    const auto loaded = ld(false);
    CHECK(loaded.diagnostics.empty());
    REQUIRE(loaded.merged.thinking_budgets.has_value());
    CHECK(loaded.merged.thinking_budgets->minimal == 512);
    CHECK(loaded.merged.thinking_budgets->low == 1536);
    CHECK(loaded.merged.thinking_budgets->medium == 6144);
    CHECK(loaded.merged.thinking_budgets->high == 20480);

    REQUIRE(loaded.merged.providers.contains("proxy"));
    const auto& ep = loaded.merged.providers.at("proxy");
    REQUIRE(ep.compat.has_value());
    CHECK(ep.compat->max_tokens_field == "max_completion_tokens");
    CHECK(ep.compat->thinking_format == "openrouter");
    CHECK(ep.compat->supports_developer_role == std::optional<bool>{true});
    CHECK(ep.compat->supports_store == std::optional<bool>{false});
    CHECK(ep.compat->supports_usage_in_streaming == std::optional<bool>{false});
    CHECK(ep.compat->cache_control_format == "anthropic");
    CHECK(ep.compat->force_adaptive_thinking == std::optional<bool>{true});

    REQUIRE(ep.models.size() == 1U);
    REQUIRE(ep.models[0].compat.has_value());
    CHECK(ep.models[0].compat->thinking_format == "deepseek");
    CHECK(ep.models[0].compat->supports_usage_in_streaming ==
          std::optional<bool>{true});
    CHECK(ep.models[0].compat->cache_control_format == "none");
    CHECK(ep.models[0].compat->max_tokens_field.empty());
    CHECK_FALSE(ep.models[0].compat->supports_developer_role.has_value());
  }

  SUBCASE("deep-merges project compat and thinking_budgets over user config") {
    wu(R"({
      "thinking_budgets": {"minimal": 512, "low": 2048, "medium": 8192},
      "providers": {
        "gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:4000/v1",
          "compat": {
            "max_tokens_field": "max_completion_tokens",
            "thinking_format": "openrouter",
            "supports_developer_role": true,
            "supports_usage_in_streaming": false
          }
        }
      }
    })");
    wp(R"({
      "thinking_budgets": {"medium": 12000, "high": 24000},
      "providers": {
        "gw": {
          "compat": {
            "thinking_format": "qwen",
            "cache_control_format": "anthropic"
          }
        }
      }
    })");

    const auto untrusted = ld(false);
    CHECK(untrusted.merged.thinking_budgets->medium == 8192);
    CHECK_FALSE(untrusted.merged.thinking_budgets->high.has_value());
    CHECK(untrusted.merged.providers.at("gw").compat->thinking_format ==
          "openrouter");

    const auto merged = ld(true);
    CHECK(merged.diagnostics.empty());
    REQUIRE(merged.merged.thinking_budgets.has_value());
    CHECK(merged.merged.thinking_budgets->minimal == 512);
    CHECK(merged.merged.thinking_budgets->low == 2048);
    CHECK(merged.merged.thinking_budgets->medium == 12000);
    CHECK(merged.merged.thinking_budgets->high == 24000);

    const auto& compat = merged.merged.providers.at("gw").compat;
    REQUIRE(compat.has_value());
    CHECK(compat->max_tokens_field == "max_completion_tokens");
    CHECK(compat->thinking_format == "qwen");
    CHECK(compat->supports_developer_role == std::optional<bool>{true});
    CHECK(compat->supports_usage_in_streaming == std::optional<bool>{false});
    CHECK(compat->cache_control_format == "anthropic");
  }

  SUBCASE("warns on invalid compat enums and non-positive thinking budgets") {
    wu(R"({
      "thinking_budgets": {"minimal": 0, "low": -100, "medium": 4096},
      "providers": {
        "gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:4000/v1",
          "compat": {
            "max_tokens_field": "bad_field",
            "thinking_format": "bogus",
            "cache_control_format": "unknown"
          },
          "models": [
            {
              "id": "m1",
              "compat": {"thinking_format": "invalid_model_fmt"}
            }
          ]
        }
      }
    })");
    const auto res = ld(false);
    for (std::string_view key :
         {"thinking_budgets.minimal", "thinking_budgets.low",
          "providers.gw.compat.max_tokens_field",
          "providers.gw.compat.thinking_format",
          "providers.gw.compat.cache_control_format",
          "providers.gw.models[0].compat.thinking_format"}) {
      CAPTURE(key);
      CHECK(HasCompatDiag(res.diagnostics, DiagnosticSeverity::kWarning, key));
    }
    REQUIRE(res.merged.thinking_budgets.has_value());
    CHECK_FALSE(res.merged.thinking_budgets->minimal.has_value());
    CHECK_FALSE(res.merged.thinking_budgets->low.has_value());
    CHECK(res.merged.thinking_budgets->medium == 4096);
    const auto& gw = res.merged.providers.at("gw");
    REQUIRE(gw.compat.has_value());
    CHECK(gw.compat->max_tokens_field.empty());
    CHECK(gw.compat->thinking_format.empty());
    CHECK(gw.compat->cache_control_format.empty());
    REQUIRE(gw.models[0].compat.has_value());
    CHECK(gw.models[0].compat->thinking_format.empty());
  }

  SUBCASE("invalid project overrides do not clobber valid user settings") {
    wu(R"({
      "thinking_budgets": {"low": 2048},
      "providers": {
        "gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:4000/v1",
          "compat": {"thinking_format": "zai"}
        }
      }
    })");
    wp(R"({
      "thinking_budgets": {"low": -1},
      "providers": {
        "gw": {"compat": {"thinking_format": "nope"}}
      }
    })");
    const auto res = ld(true);
    CHECK(HasCompatDiag(res.diagnostics, DiagnosticSeverity::kWarning,
                        "thinking_budgets.low"));
    CHECK(HasCompatDiag(res.diagnostics, DiagnosticSeverity::kWarning,
                        "providers.gw.compat.thinking_format"));
    REQUIRE(res.merged.thinking_budgets.has_value());
    CHECK(res.merged.thinking_budgets->low == 2048);
    CHECK(res.merged.providers.at("gw").compat->thinking_format == "zai");
  }

  SUBCASE("UpdateUserSettings round-trips provider and model compat") {
    UserSettingsPatch patch;
    patch.providers["gw"] = ProviderEndpointConfig{
        .protocol = "openai_chat_completions",
        .base_url = "http://127.0.0.1:4000/v1",
        .compat =
            ProviderCompatConfig{
                .max_tokens_field = "max_completion_tokens",
                .thinking_format = "openrouter",
                .supports_developer_role = true,
                .supports_store = false,
                .supports_usage_in_streaming = false,
                .cache_control_format = "anthropic",
                .force_adaptive_thinking = false,
            },
        .models = {DeclaredModelConfig{
            .id = "gw-qwen",
            .compat = ProviderCompatConfig{.thinking_format = "qwen"},
        }},
    };
    REQUIRE(UpdateUserSettings(cdir, patch).has_value());
    const std::string saved = ReadFile(ucfg);
    AssertJsonSnakeCase("config.json", saved);
    const auto reloaded = ld(false);
    CHECK(reloaded.diagnostics.empty());
    CHECK(reloaded.merged.providers.at("gw").compat ==
          patch.providers.at("gw")->compat);
    CHECK(reloaded.merged.providers.at("gw").models[0].compat ==
          patch.providers.at("gw")->models[0].compat);
  }
}
