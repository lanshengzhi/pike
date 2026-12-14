#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace pike::cli {

struct ProbePromptCacheWire {
  std::optional<std::int64_t> short_ttl_seconds{};
  std::optional<std::int64_t> long_ttl_seconds{};

  bool operator==(const ProbePromptCacheWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbePromptCacheWire;
    return std::tuple{
        Field("short_ttl_seconds", &T::short_ttl_seconds),
        Field("long_ttl_seconds", &T::long_ttl_seconds),
    };
  }
};

struct ProbePricingWire {
  double input_per_million{0.0};
  double output_per_million{0.0};
  double cache_read_per_million{0.0};
  double cache_write_per_million{0.0};
  std::optional<double> cache_write_1h_per_million{};

  bool operator==(const ProbePricingWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbePricingWire;
    return std::tuple{
        Field("input_per_million", &T::input_per_million),
        Field("output_per_million", &T::output_per_million),
        Field("cache_read_per_million", &T::cache_read_per_million),
        Field("cache_write_per_million", &T::cache_write_per_million),
        Field("cache_write_1h_per_million", &T::cache_write_1h_per_million),
    };
  }
};

struct ProbeModelWire {
  std::string key{};
  std::string id{};
  std::string name{};
  std::string provider{};
  std::string protocol{};
  std::string kind{};
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  bool supports_reasoning{false};
  std::vector<std::string> reasoning_levels{};
  std::vector<std::string> input_modalities{};
  std::optional<ProbePromptCacheWire> prompt_cache{};
  std::optional<ProbePricingWire> pricing{};
  std::string provenance{};
  std::string context_window_provenance{};
  std::string pricing_provenance{};
  std::string reasoning_provenance{};

  bool operator==(const ProbeModelWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeModelWire;
    return std::tuple{
        Field("key", &T::key),
        Field("id", &T::id),
        Field("name", &T::name),
        Field("provider", &T::provider),
        Field("protocol", &T::protocol),
        Field("kind", &T::kind),
        Field("context_window", &T::context_window),
        Field("max_output_tokens", &T::max_output_tokens),
        Field("supports_reasoning", &T::supports_reasoning),
        Field("reasoning_levels", &T::reasoning_levels),
        Field("input_modalities", &T::input_modalities),
        Field("prompt_cache", &T::prompt_cache),
        Field("pricing", &T::pricing),
        Field("provenance", &T::provenance),
        Field("context_window_provenance", &T::context_window_provenance),
        Field("pricing_provenance", &T::pricing_provenance),
        Field("reasoning_provenance", &T::reasoning_provenance),
    };
  }
};

struct ProbeProviderWire {
  std::string name{};
  std::string protocol{};
  std::string base_url{};
  std::string endpoint_url{};
  bool is_preset{false};
  bool configured{false};
  bool ready{false};
  bool has_stored_key{false};
  std::string auth_source{};
  std::string missing_reason{};
  std::size_t model_count{0};
  bool has_cache{false};
  bool cache_stale{false};
  std::int64_t cache_fetched_at_unix_sec{0};

  bool operator==(const ProbeProviderWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeProviderWire;
    return std::tuple{
        Field("name", &T::name),
        Field("protocol", &T::protocol),
        Field("base_url", &T::base_url),
        Field("endpoint_url", &T::endpoint_url),
        Field("is_preset", &T::is_preset),
        Field("configured", &T::configured),
        Field("ready", &T::ready),
        Field("has_stored_key", &T::has_stored_key),
        Field("auth_source", &T::auth_source),
        Field("missing_reason", &T::missing_reason, {.omit_empty = true}),
        Field("model_count", &T::model_count),
        Field("has_cache", &T::has_cache),
        Field("cache_stale", &T::cache_stale),
        Field("cache_fetched_at_unix_sec", &T::cache_fetched_at_unix_sec),
    };
  }
};

struct ProbeDiagnosticWire {
  std::string severity{};
  std::string code{};
  std::string scope{};
  std::string path{};
  std::string message{};

  bool operator==(const ProbeDiagnosticWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeDiagnosticWire;
    return std::tuple{
        Field("severity", &T::severity),
        Field("code", &T::code),
        Field("scope", &T::scope),
        Field("path", &T::path, {.omit_empty = true}),
        Field("message", &T::message),
    };
  }
};

struct ProbeProjectTrustWire {
  std::string state{};
  bool trusted{false};
  std::string saved_decision{};
  bool has_trust_requiring_resources{false};
  std::vector<std::string> detected_local_resources{};
  std::string matched_trust_path{};

  bool operator==(const ProbeProjectTrustWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeProjectTrustWire;
    return std::tuple{
        Field("state", &T::state),
        Field("trusted", &T::trusted),
        Field("saved_decision", &T::saved_decision),
        Field("has_trust_requiring_resources",
              &T::has_trust_requiring_resources),
        Field("detected_local_resources", &T::detected_local_resources),
        Field("matched_trust_path", &T::matched_trust_path,
              {.omit_empty = true}),
    };
  }
};

struct ProbeSkillWire {
  std::string name{};
  std::string description{};
  std::string display_name{};
  std::string short_description{};
  std::string file_path{};
  std::string scope{};
  bool disable_model_invocation{false};
  bool user_invocable{true};

  bool operator==(const ProbeSkillWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeSkillWire;
    return std::tuple{
        Field("name", &T::name),
        Field("description", &T::description),
        Field("display_name", &T::display_name, {.omit_empty = true}),
        Field("short_description", &T::short_description, {.omit_empty = true}),
        Field("file_path", &T::file_path),
        Field("scope", &T::scope),
        Field("disable_model_invocation", &T::disable_model_invocation),
        Field("user_invocable", &T::user_invocable),
    };
  }
};

struct ProbeSlashCommandWire {
  std::string name{};
  std::string description{};
  std::optional<std::string> input_hint{};
  std::string source{};
  std::string scope{};
  std::string file_path{};

  bool operator==(const ProbeSlashCommandWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeSlashCommandWire;
    return std::tuple{
        Field("name", &T::name),
        Field("description", &T::description),
        Field("input_hint", &T::input_hint),
        Field("source", &T::source),
        Field("scope", &T::scope, {.omit_empty = true}),
        Field("file_path", &T::file_path, {.omit_empty = true}),
    };
  }
};

struct ProbeWorkspaceWire {
  std::string cwd{};
  ProbeProjectTrustWire project_trust{};
  bool project_config_loaded{false};
  std::optional<std::string> default_model{};
  std::vector<std::string> enabled_models{};
  std::string default_codemode{"off"};
  std::vector<ProbeSkillWire> skills{};
  std::vector<ProbeSlashCommandWire> slash_commands{};
  std::optional<std::vector<ProbeModelWire>> workspace_models{};
  std::vector<ProbeDiagnosticWire> diagnostics{};

  bool operator==(const ProbeWorkspaceWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeWorkspaceWire;
    return std::tuple{
        Field("cwd", &T::cwd),
        Field("project_trust", &T::project_trust),
        Field("project_config_loaded", &T::project_config_loaded),
        Field("default_model", &T::default_model),
        Field("enabled_models", &T::enabled_models),
        Field("default_codemode", &T::default_codemode),
        Field("skills", &T::skills),
        Field("slash_commands", &T::slash_commands),
        Field("workspace_models", &T::workspace_models),
        Field("diagnostics", &T::diagnostics),
    };
  }
};

struct ProbeResultWire {
  std::string pike_version{};
  std::uint32_t protocol_version{1U};
  std::vector<std::string> capabilities{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
  bool offline{false};
  bool refreshed{false};
  std::optional<std::string> default_model{};
  std::vector<std::string> enabled_models{};
  std::string default_codemode{"off"};
  std::optional<std::string> default_thinking{};
  std::string cache_retention{"short"};
  std::string prompt_cache_scope{"prefix"};
  std::string default_project_trust{"ask"};
  std::vector<ProbeProviderWire> providers{};
  std::vector<ProbeModelWire> models{};
  std::vector<ProbeDiagnosticWire> diagnostics{};
  std::optional<ProbeWorkspaceWire> workspace{};

  bool operator==(const ProbeResultWire&) const = default;

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ProbeResultWire;
    return std::tuple{
        Field("pike_version", &T::pike_version),
        Field("protocol_version", &T::protocol_version),
        Field("capabilities", &T::capabilities),
        Field("config_dir", &T::config_dir),
        Field("data_dir", &T::data_dir),
        Field("state_dir", &T::state_dir),
        Field("offline", &T::offline),
        Field("refreshed", &T::refreshed),
        Field("default_model", &T::default_model),
        Field("enabled_models", &T::enabled_models),
        Field("default_codemode", &T::default_codemode),
        Field("default_thinking", &T::default_thinking),
        Field("cache_retention", &T::cache_retention),
        Field("prompt_cache_scope", &T::prompt_cache_scope),
        Field("default_project_trust", &T::default_project_trust),
        Field("providers", &T::providers),
        Field("models", &T::models),
        Field("diagnostics", &T::diagnostics),
        Field("workspace", &T::workspace),
    };
  }
};

// Options for `RunProbeAsync` (shared by `pike probe --json` and
// `daemon_probe`).
struct ProbeOptions {
  static constexpr std::chrono::milliseconds kDefaultColdProbeTimeout{1500};

  // Optional workspace directory. When empty, the probe runs strictly
  // workspace-free without inspecting any project directory or trust.json.
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
  bool refresh{false};
  bool offline{false};
  std::optional<bool> project_trust_override{};
  std::chrono::milliseconds cold_probe_timeout{kDefaultColdProbeTimeout};
};

// Options for `RunWorkspaceSnapshotAsync` (backing
// `daemon_workspace_snapshot`).
struct WorkspaceSnapshotOptions {
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
  bool refresh{false};
  bool offline{false};
  std::optional<bool> project_trust_override{};
  std::chrono::milliseconds cold_probe_timeout{
      ProbeOptions::kDefaultColdProbeTimeout};
};

// Executes the unified offline-first JSON probe non-blockingly on `http`'s
// EventLoop. Reloads `config.json`, Provider Credential Store, local catalog
// cache, and (when `cwd` is non-empty) `trust.json` fresh from disk.
[[nodiscard]] pike::Task<pike::Result<ProbeResultWire>> RunProbeAsync(
    pike::HttpClient& http, ProbeOptions options = {},
    pike::CancelToken token = {});

// Evaluates Project Trust non-interactively for `options.cwd`, loads workspace
// skills and slash commands, and populates `workspace_models` only when a
// trusted `<cwd>/.pike/config.json` alters the effective catalog.
[[nodiscard]] pike::Task<pike::Result<ProbeWorkspaceWire>>
RunWorkspaceSnapshotAsync(pike::HttpClient& http,
                          WorkspaceSnapshotOptions options,
                          pike::CancelToken token = {});

// CLI entry point for `pike probe --json [--refresh] [--offline] [--cwd
// <dir>]`.
int RunProbeCommand(std::span<const std::string_view> args);

}  // namespace pike::cli
