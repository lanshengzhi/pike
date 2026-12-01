#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/ai/ModelCatalog.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

bool IsSnakeCaseKey(std::string_view key) noexcept {
  if (key.empty()) {
    return false;
  }
  const auto first = static_cast<unsigned char>(key.front());
  if (first < 'a' || first > 'z') {
    return false;
  }
  for (char ch : key) {
    const auto c = static_cast<unsigned char>(ch);
    const bool ok =
        (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    if (!ok) {
      return false;
    }
  }
  return true;
}

bool IsJsonSchemaKeyword(std::string_view key) noexcept {
  return key == "additionalProperties" || key == "anyOf" || key == "oneOf" ||
         key == "allOf" || key == "minItems" || key == "maxItems" ||
         key == "minLength" || key == "maxLength" || key == "uniqueItems" ||
         key == "$schema";
}

// Walks a parsed JSON value and collects every non-snake_case object key.
// When `allow_json_schema_keywords` is true, standard JSON Schema vocabulary
// keys (e.g. `additionalProperties`, `anyOf`) are permitted while all keys
// inside `"properties"` objects and `"required"` arrays must still be strict
// `snake_case`.
void CollectNonSnakeCaseKeys(const glz::generic& value, const std::string& path,
                             bool allow_json_schema_keywords,
                             bool inside_schema_properties,
                             std::vector<std::string>& violations) {
  if (value.is_object()) {
    for (const auto& [key, child] : value.get_object()) {
      const std::string child_path = path.empty() ? key : (path + "." + key);
      const bool key_allowed =
          IsSnakeCaseKey(key) ||
          (allow_json_schema_keywords && !inside_schema_properties &&
           IsJsonSchemaKeyword(key));
      if (!key_allowed) {
        violations.push_back(child_path);
      }

      if (allow_json_schema_keywords && !inside_schema_properties &&
          key == "required" && child.is_array()) {
        for (const auto& req : child.get_array()) {
          if (req.is_string() && !IsSnakeCaseKey(req.get_string())) {
            violations.push_back(child_path + "[" + req.get_string() + "]");
          }
        }
        continue;
      }

      const bool child_is_props = allow_json_schema_keywords &&
                                  !inside_schema_properties &&
                                  key == "properties";
      CollectNonSnakeCaseKeys(child, child_path, allow_json_schema_keywords,
                              child_is_props, violations);
    }
    return;
  }

  if (value.is_array()) {
    const auto& arr = value.get_array();
    for (std::size_t i = 0; i < arr.size(); ++i) {
      CollectNonSnakeCaseKeys(arr[i], path + "[" + std::to_string(i) + "]",
                              allow_json_schema_keywords, false, violations);
    }
  }
}

// Compare the full JSON documents independently of formatting and key order.
void CheckPersistedJson(std::string_view actual, std::string_view expected) {
  glz::generic_sorted actual_doc;
  glz::generic_sorted expected_doc;
  REQUIRE_FALSE(glz::read_json(actual_doc, actual));
  REQUIRE_FALSE(glz::read_json(expected_doc, expected));
  const auto actual_canonical = actual_doc.dump();
  const auto expected_canonical = expected_doc.dump();
  REQUIRE(actual_canonical.has_value());
  REQUIRE(expected_canonical.has_value());
  CHECK(*actual_canonical == *expected_canonical);
}

void AssertJsonSnakeCase(std::string_view label, std::string_view json,
                         bool allow_json_schema_keywords = false) {
  glz::generic doc{};
  const auto ec = glz::read_json(doc, json);
  INFO("label=" << label << " json=" << json);
  REQUIRE(!ec);

  std::vector<std::string> violations;
  CollectNonSnakeCaseKeys(doc, "", allow_json_schema_keywords, false,
                          violations);
  std::string joined;
  for (std::size_t i = 0; i < violations.size(); ++i) {
    if (i > 0) {
      joined += ", ";
    }
    joined += violations[i];
  }
  INFO("non-snake_case keys in " << label << ": " << joined);
  CHECK(violations.empty());
}

}  // namespace

TEST_CASE("Contract: Pike-owned JSON wire schemas strictly use snake_case") {
  SUBCASE("all built-in ToolSchema names and JSON Schema properties") {
    pike::EventLoop loop;
    pike::tools::ToolPipeline::Config cfg{};
    cfg.workspace_root = "/tmp";
    pike::tools::ToolPipeline pipeline(loop, std::move(cfg));

    // Activate every registered built-in tool (direct + deferred) so every
    // built-in ToolSchema is validated.
    const auto all_names = pipeline.AllToolNames();
    REQUIRE(!all_names.empty());
    pipeline.SetActiveTools(all_names);

    const auto schemas = pipeline.ToolSchemas();
    REQUIRE(!schemas.empty());
    for (const auto& schema : schemas) {
      INFO("tool=" << schema.name);
      CHECK(IsSnakeCaseKey(schema.name));
      AssertJsonSnakeCase("tool_schema:" + schema.name, schema.parameters_json,
                          /*allow_json_schema_keywords=*/true);
    }
  }

  SUBCASE("Settings persisted by UpdateUserSettings") {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path tmp_dir =
        fs::temp_directory_path(ec) /
        ("pike-snake-case-settings-" + std::to_string(::getpid()));
    REQUIRE(!ec);
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);
    REQUIRE(!ec);

    pike::config::UserSettingsPatch patch{};
    patch.default_provider = "anthropic";
    patch.default_model = "anthropic/claude-sonnet-4-5";
    patch.theme = "dark";
    patch.default_thinking = "medium";
    patch.http_idle_timeout_ms = 60000;
    patch.show_cache_miss_notices = true;
    patch.quiet_startup = "header";
    patch.default_project_trust = pike::config::DefaultProjectTrust::kAsk;
    patch.double_escape_action = "tree";
    patch.tree_filter_mode = "default";
    patch.enable_skill_commands = true;
    patch.tui_mode = "fullscreen";
    patch.fullscreen_exit_output = "transcript";
    patch.fullscreen_scrollbar = "auto";
    patch.fullscreen_copy_on_select = true;
    patch.fullscreen_wheel_scroll_lines = "3";
    patch.hide_thinking_block = false;
    patch.steering_mode = pike::config::QueueDeliveryMode::kOneAtATime;
    patch.follow_up_mode = pike::config::QueueDeliveryMode::kAll;
    patch.auto_compaction_enabled = true;
    patch.auto_retry_enabled = true;
    patch.show_images = true;
    patch.image_width_cells = 60;
    patch.auto_resize_images = true;
    patch.block_images = false;
    patch.editor_padding_x = 1;
    patch.output_pad = 1;
    patch.autocomplete_max_visible = 5;
    patch.show_hardware_cursor = false;
    patch.clear_on_shrink = false;
    patch.show_terminal_progress = true;
    patch.markdown_mermaid = "streaming";
    patch.enabled_models =
        std::vector<std::string>{"anthropic/claude-sonnet-4-5"};
    patch.providers["local_gateway"] = pike::config::ProviderEndpointConfig{
        .protocol = "openai_chat_completions",
        .base_url = "http://127.0.0.1:4000/v1",
        .api_key_env = "LOCAL_GATEWAY_KEY",
        .extra_headers = {{"x_custom_header", "value"}},
        .models =
            {
                pike::config::DeclaredModelConfig{
                    .id = "gw-pro",
                    .name = "Gateway Pro",
                    .context_window = 200000,
                    .max_output_tokens = 16384,
                    .input_modalities = {"text", "image"},
                    .reasoning_levels =
                        std::vector<std::string>{"low", "high", "xhigh"},
                    .pricing =
                        pike::config::DeclaredModelPricingConfig{
                            .input_per_million = 3.0,
                            .output_per_million = 15.0,
                            .cache_read_per_million = 0.3,
                            .cache_write_per_million = 3.75,
                            .cache_write_1h_per_million = 6.0,
                        },
                },
            },
    };

    const auto status =
        pike::config::UpdateUserSettings(tmp_dir.string(), patch);
    REQUIRE(status.has_value());

    std::ifstream ifs(tmp_dir / "config.json");
    REQUIRE(ifs.good());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string saved = oss.str();
    CheckPersistedJson(saved, R"({
      "default_model": "anthropic/claude-sonnet-4-5",
      "default_thinking": "medium",
      "http_idle_timeout_ms": 60000,
      "default_project_trust": "ask",
      "steering_mode": "one_at_a_time",
      "follow_up_mode": "all",
      "compaction": {"enabled": true},
      "retry": {"enabled": true},
      "enabled_models": ["anthropic/claude-sonnet-4-5"],
      "tui": {
        "default_provider": "anthropic",
        "theme": "dark",
        "show_cache_miss_notices": true,
        "quiet_startup": "header",
        "double_escape_action": "tree",
        "tree_filter_mode": "default",
        "enable_skill_commands": true,
        "mode": "fullscreen",
        "fullscreen_exit_output": "transcript",
        "fullscreen_scrollbar": "auto",
        "fullscreen_copy_on_select": true,
        "fullscreen_wheel_scroll_lines": 3,
        "hide_thinking_block": false,
        "editor_padding_x": 1,
        "output_pad": 1,
        "autocomplete_max_visible": 5,
        "show_hardware_cursor": false,
        "terminal": {
          "show_images": true,
          "image_width_cells": 60,
          "clear_on_shrink": false,
          "show_terminal_progress": true
        },
        "images": {"auto_resize": true, "block_images": false},
        "markdown": {"mermaid": "streaming"}
      },
      "providers": {
        "local_gateway": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:4000/v1",
          "api_key_env": "LOCAL_GATEWAY_KEY",
          "extra_headers": {"x_custom_header": "value"},
          "models": [{
            "id": "gw-pro",
            "name": "Gateway Pro",
            "context_window": 200000,
            "max_output_tokens": 16384,
            "input_modalities": ["text", "image"],
            "reasoning_levels": ["low", "high", "xhigh"],
            "pricing": {
              "input_per_million": 3.0,
              "output_per_million": 15.0,
              "cache_read_per_million": 0.3,
              "cache_write_per_million": 3.75,
              "cache_write_1h_per_million": 6.0
            }
          }]
        }
      }
    })");
    AssertJsonSnakeCase("config.json", saved);

    fs::remove_all(tmp_dir, ec);
  }

  SUBCASE("ProviderCredentialStore persisted provider-credentials.json") {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path tmp_dir =
        fs::temp_directory_path(ec) /
        ("pike-snake-case-creds-" + std::to_string(::getpid()));
    REQUIRE(!ec);
    fs::remove_all(tmp_dir, ec);

    const pike::config::ProviderCredentialStore store{tmp_dir.string()};
    REQUIRE(store.Set("local_gateway", "sk-test-token").has_value());

    std::ifstream ifs(store.path());
    REQUIRE(ifs.good());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    AssertJsonSnakeCase("provider-credentials.json", oss.str());

    fs::remove_all(tmp_dir, ec);
  }

  SUBCASE("ModelCatalog persisted model-catalog-cache.json") {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path tmp_dir =
        fs::temp_directory_path(ec) /
        ("pike-snake-case-catalog-cache-" + std::to_string(::getpid()));
    REQUIRE(!ec);
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);
    REQUIRE(!ec);

    const fs::path cache_path = tmp_dir / "model-catalog-cache.json";
    constexpr std::string_view kSeed = R"({
        "version": 1,
        "providers": {
          "local_gateway": {
            "endpoint_url": "http://127.0.0.1:4000/v1/models",
            "fetched_at_unix_sec": 1700000000,
            "etag": "\"v1\"",
            "models": [
              {
                "id": "gw-pro",
                "name": "Gateway Pro",
                "kind": "chat",
                "input_modalities": ["text", "image"],
                "has_explicit_modalities": true,
                "reasoning_levels": ["low", "high", "xhigh"],
                "has_explicit_reasoning": true,
                "context_window": 200000,
                "max_output_tokens": 16384,
                "pricing": {
                  "input_per_million": 3.0,
                  "output_per_million": 15.0,
                  "cache_read_per_million": 0.3,
                  "cache_write_per_million": 3.75,
                  "cache_write_1h_per_million": 6.0
                },
                "prompt_cache": {
                  "short_ttl_seconds": 300,
                  "long_ttl_seconds": 3600
                }
              }
            ]
          }
        }
      })";
    {
      std::ofstream seed(cache_path, std::ios::binary | std::ios::trunc);
      REQUIRE(seed.good());
      seed << kSeed;
      REQUIRE(seed.good());
    }

    pike::EventLoop loop;
    pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
    pike::ai::ModelCatalog::Config cfg{};
    cfg.cache_path = cache_path.string();
    cfg.providers["local_gateway"].base_url = "http://127.0.0.1:4000/v1";
    pike::ai::ModelCatalog catalog(http, std::move(cfg));
    const auto report = catalog.LoadCache();
    REQUIRE(report.loaded);
    REQUIRE(report.provider_count == 1);
    const auto model = catalog.ResolveModel("local_gateway", "gw-pro");
    REQUIRE(model.has_value());
    if (!model.has_value()) return;
    CHECK(model->id == "gw-pro");
    CHECK(model->name == "Gateway Pro");
    CHECK(model->kind == pike::ai::ModelKind::kChat);
    CHECK(model->context_window == 200000);
    CHECK(model->max_output_tokens == 16384);
    CHECK(model->provenance == pike::ai::MetadataProvenance::kCached);
    CHECK(model->input_modalities ==
          std::vector<pike::ai::InputModality>{
              pike::ai::InputModality::kText, pike::ai::InputModality::kImage});
    CHECK(model->reasoning_levels == std::vector<pike::ai::ThinkingLevel>{
                                         pike::ai::ThinkingLevel::kLow,
                                         pike::ai::ThinkingLevel::kHigh,
                                         pike::ai::ThinkingLevel::kXHigh});
    const pike::ai::ModelPricing pricing{.input_per_million = 3.0,
                                         .output_per_million = 15.0,
                                         .cache_read_per_million = 0.3,
                                         .cache_write_per_million = 3.75,
                                         .cache_write_1h_per_million = 6.0};
    CHECK(model->pricing == pricing);
    const pike::ai::PromptCacheMetadata prompt_cache{.short_ttl_seconds = 300,
                                                     .long_ttl_seconds = 3600};
    CHECK(model->prompt_cache == prompt_cache);
    REQUIRE(fs::remove(cache_path, ec));
    REQUIRE_FALSE(ec);
    REQUIRE(catalog.SaveCache().has_value());

    std::ifstream ifs(cache_path);
    REQUIRE(ifs.good());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string saved = oss.str();
    CheckPersistedJson(saved, kSeed);
    AssertJsonSnakeCase("model-catalog-cache.json", saved);

    fs::remove_all(tmp_dir, ec);
  }
}
