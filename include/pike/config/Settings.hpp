#pragma once

#include "pike/config/Diagnostics.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::config {

enum class DefaultProjectTrust : std::uint8_t {
  kAsk = 0,
  kAlways,
  kNever,
};

[[nodiscard]] std::string_view DefaultProjectTrustName(
    DefaultProjectTrust trust) noexcept;
[[nodiscard]] std::optional<DefaultProjectTrust> ParseDefaultProjectTrust(
    std::string_view value) noexcept;

enum class QueueDeliveryMode : std::uint8_t {
  kOneAtATime = 0,
  kAll,
};

[[nodiscard]] std::string_view QueueDeliveryModeName(
    QueueDeliveryMode mode) noexcept;
[[nodiscard]] std::optional<QueueDeliveryMode> ParseQueueDeliveryMode(
    std::string_view value) noexcept;

// Declarative per-million-token USD pricing for an operator-declared model
// entry in `config.json`. Distinct from omitted pricing
// (`std::nullopt` = unknown); explicit zero rates denote a free model.
struct DeclaredModelPricingConfig {
  double input_per_million{0.0};
  double output_per_million{0.0};
  double cache_read_per_million{0.0};
  double cache_write_per_million{0.0};
  std::optional<double> cache_write_1h_per_million{};

  bool operator==(const DeclaredModelPricingConfig&) const = default;
};

// Declarative prompt-cache retention TTL metadata in seconds for an
// operator-declared model entry in `config.json`.
struct DeclaredPromptCacheConfig {
  std::optional<std::int64_t> short_ttl_seconds{};
  std::optional<std::int64_t> long_ttl_seconds{};

  bool operator==(const DeclaredPromptCacheConfig&) const = default;
};

// Declarative wire-compatibility overrides configurable at
// `providers.<name>.compat` and overridable per model entry at
// `providers.<name>.models[].compat`.
struct ProviderCompatConfig {
  // "" (default) | "max_tokens" | "max_completion_tokens"
  std::string max_tokens_field{};
  // "" (default "openai") | "openai" | "openrouter" | "deepseek" | "qwen" |
  // "zai" | "none"
  std::string thinking_format{};
  std::optional<bool> supports_developer_role{};
  std::optional<bool> supports_store{};
  std::optional<bool> supports_usage_in_streaming{};
  // "" (default "none") | "none" | "anthropic"
  std::string cache_control_format{};
  std::optional<bool> force_adaptive_thinking{};
  // Responses gateways opt in to "additions" or "changes". Unknown values use
  // snapshots.
  std::string tool_updates{};

  bool operator==(const ProviderCompatConfig&) const = default;
};

// Optional token-budget overrides for budget-based thinking levels.
struct ThinkingBudgetsConfig {
  std::optional<std::int32_t> minimal{};
  std::optional<std::int32_t> low{};
  std::optional<std::int32_t> medium{};
  std::optional<std::int32_t> high{};

  bool operator==(const ThinkingBudgetsConfig&) const = default;
};

// Single snake_case Wire Struct for `providers.<name>.models[]` entries in
// `config.json`.
struct DeclaredModelConfig {
  std::string id{};
  std::string name{};
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  std::vector<std::string> input_modalities{};
  // Absent (`std::nullopt`) falls through to discovered/cached/heuristic;
  // engaged empty (`[]`) explicitly disables reasoning for this model.
  std::optional<std::vector<std::string>> reasoning_levels{};
  std::optional<DeclaredModelPricingConfig> pricing{};
  std::optional<DeclaredPromptCacheConfig> prompt_cache{};
  std::optional<ProviderCompatConfig> compat{};

  bool operator==(const DeclaredModelConfig&) const = default;
};

struct ProviderEndpointConfig {
  std::string protocol{"anthropic_messages"};
  std::string base_url{};
  std::string api_key_env{};
  std::map<std::string, std::string> extra_headers{};
  // Optional per-provider OpenAI `prompt_cache_key` routing scope:
  // "prefix" (default), "session", or "off".
  std::optional<std::string> prompt_cache_scope{};
  std::optional<ProviderCompatConfig> compat{};
  std::vector<DeclaredModelConfig> models{};

  bool operator==(const ProviderEndpointConfig&) const = default;
};

// Per-model token budget override under `compaction.model_overrides`.
// Keyed by exact case-sensitive `provider/modelId`; omitted fields fall back
// independently to ordinary `CompactionSettings`.
struct CompactionModelOverride {
  std::optional<std::size_t> reserve_tokens{};
  std::optional<std::size_t> keep_recent_tokens{};

  bool operator==(const CompactionModelOverride&) const = default;
};

struct CompactionSettings {
  bool enabled{true};
  std::size_t reserve_tokens{16384};
  std::size_t keep_recent_tokens{20000};
  std::map<std::string, CompactionModelOverride> model_overrides{};

  bool operator==(const CompactionSettings&) const = default;
};

struct BranchSummarySettings {
  std::size_t reserve_tokens{16384};
  bool skip_prompt{false};

  bool operator==(const BranchSummarySettings&) const = default;
};

struct RetrySettings {
  bool enabled{true};
  std::uint32_t max_retries{3};
  std::uint64_t base_delay_ms{2000};
  std::uint64_t max_agent_delay_ms{60000};

  bool operator==(const RetrySettings&) const = default;
};

// Inference stream clocks exposed in `config.json` under `"gateway"` (L4 Q198).
// Both must be positive, safely representable integer milliseconds; zero,
// negatives, fractions, overflow and disabled markers are rejected.
struct GatewaySettings {
  std::optional<std::uint64_t> idle_timeout_ms{};
  std::optional<std::uint64_t> request_timeout_ms{};

  bool operator==(const GatewaySettings&) const = default;
};

struct CodemodeSettings {
  std::string mode{"on"};  // "on" | "only"
  std::size_t inline_budget{
      0};  // estimated tokens (~4 chars/token) for extra codemode tools; 0 =
           // omit (only-mode direct tools stay inlined)

  bool operator==(const CodemodeSettings&) const = default;
};

struct TerminalSettings {
  bool show_images{true};
  std::uint32_t image_width_cells{60};
  bool clear_on_shrink{false};
  bool show_terminal_progress{false};
  std::optional<std::string> hyperlinks{};  // "auto" | "true" | "false"
  std::optional<std::string> images{};  // "kitty" | "iterm2" | "auto" | "false"
  std::optional<std::string> true_color{};  // "auto" | "true" | "false"

  bool operator==(const TerminalSettings&) const = default;
};

struct ImageSettings {
  bool auto_resize{true};
  bool block_images{false};

  bool operator==(const ImageSettings&) const = default;
};

struct MarkdownSettings {
  std::string code_block_indent{"  "};

  bool operator==(const MarkdownSettings&) const = default;
};

// Client TUI preferences grouped under `"tui"` in `config.json` so engine
// configuration stays decoupled from terminal rendering details.
struct TuiSettings {
  std::optional<std::string> default_provider{};
  std::map<std::string, std::string> model_thinking_levels{};
  std::optional<std::string> theme{};
  std::string mode{"fullscreen"};      // "fullscreen" | "regular"
  std::string quiet_startup{"false"};  // "false" | "true" | "header"
  bool hide_thinking_block{true};
  std::optional<std::string> external_editor{};
  std::string double_escape_action{"tree"};
  std::string tree_filter_mode{"default"};
  std::uint32_t editor_padding_x{0};
  std::uint32_t output_pad{1};
  std::uint32_t autocomplete_max_visible{5};
  std::optional<bool> show_hardware_cursor{};
  std::string fullscreen_exit_output{"transcript"};
  std::string fullscreen_scrollbar{"auto"};
  bool fullscreen_copy_on_select{true};
  std::string fullscreen_wheel_scroll_lines{"auto"};
  BranchSummarySettings branch_summary{};
  TerminalSettings terminal{};
  ImageSettings images{};
  MarkdownSettings markdown{};

  bool operator==(const TuiSettings&) const = default;
};

// Declarative snake_case `config.json` model. Unknown keys emit a
// `ResourceDiagnostic` warning without aborting load.
struct Settings {
  std::optional<std::string> default_model{};
  std::optional<std::string> default_thinking{};
  std::optional<ThinkingBudgetsConfig> thinking_budgets{};
  // Optional default prompt-cache retention policy: "short" (default),
  // "long", or "none".
  std::optional<std::string> cache_retention{};
  // Optional default prompt-cache routing scope: "prefix", "session", or
  // "off". Per-provider `providers.<name>.prompt_cache_scope` and explicit
  // session overrides take precedence over this fallback.
  std::optional<std::string> prompt_cache_scope{};
  std::optional<std::vector<std::string>> default_tools{};
  std::vector<std::string> enabled_models{};
  std::map<std::string, ProviderEndpointConfig> providers{};
  CompactionSettings compaction{};
  RetrySettings retry{};
  GatewaySettings gateway{};
  CodemodeSettings codemode{};
  TuiSettings tui{};
  std::vector<std::string> skill_dirs{};
  std::vector<std::string> prompt_dirs{};
  std::vector<std::string> theme_dirs{};
  // Global setting only: ignored in project `.pike/config.json`.
  DefaultProjectTrust default_project_trust{DefaultProjectTrust::kAsk};
  QueueDeliveryMode steering_mode{QueueDeliveryMode::kOneAtATime};
  QueueDeliveryMode follow_up_mode{QueueDeliveryMode::kOneAtATime};
  std::optional<std::string> http_proxy{};
  // Optional custom shell executable path for the `bash` tool.
  std::optional<std::string> shell_path{};
  // Optional command prefix prepended (followed by a newline) to every `bash`
  // tool command before execution.
  std::optional<std::string> shell_command_prefix{};

  bool operator==(const Settings&) const = default;
};

struct LoadedSettings {
  Settings merged{};
  Settings user{};
  Settings project{};
  std::string user_path{};
  std::string project_path{};
  bool project_loaded{false};
  std::vector<ResourceDiagnostic> diagnostics{};
  // Documents the values above were decoded from (unset when there is no file),
  // kept so `ApplyUserSettingsPatch` can change a patch's keys and nothing
  // else.
  std::optional<std::string> user_json{};
  std::optional<std::string> project_json{};
};

// Reads user `<config_dir>/config.json` and (when `project_trusted == true`)
// `<cwd>/.pike/config.json`, deep-merging project overrides over user settings:
//   - global-only `default_project_trust` is never overridden by project config
//   - `default_tools` modifier lists (`+name`/`-name`) append to inherited list
//   - unknown keys emit a warning diagnostic without failing load
//   - malformed files produce a `ResourceDiagnostic` error rather than aborting
[[nodiscard]] LoadedSettings LoadSettings(std::string_view cwd,
                                          std::string_view config_dir,
                                          bool project_trusted);

// Tool modifier helpers (`+name` / `-name`).
struct ToolModifier {
  std::string_view name;
  bool enable;
};
[[nodiscard]] std::optional<ToolModifier> ParseToolModifier(
    std::string_view entry) noexcept;
[[nodiscard]] bool IsToolModifier(std::string_view entry) noexcept;
[[nodiscard]] std::vector<std::string> ApplyToolModifiers(
    const std::vector<std::string>& base,
    const std::vector<std::string>& entries);

// Partial update written to `<config_dir>/config.json` while preserving any
// existing user settings and unknown keys.
struct UserSettingsPatch {
  std::optional<std::string> default_provider{};
  std::optional<std::string> default_model{};
  std::optional<std::string> theme{};
  std::optional<std::string> default_thinking{};
  // Maps `"provider/modelId"` -> level string to set, or std::nullopt to
  // erase that model's override from `tui.model_thinking_levels`.
  std::map<std::string, std::optional<std::string>> model_thinking_levels{};
  std::optional<std::string> quiet_startup{};
  std::optional<DefaultProjectTrust> default_project_trust{};
  std::optional<std::string> double_escape_action{};
  std::optional<std::string> tree_filter_mode{};
  std::optional<std::string> tui_mode{};
  std::optional<std::string> fullscreen_exit_output{};
  std::optional<std::string> fullscreen_scrollbar{};
  std::optional<bool> fullscreen_copy_on_select{};
  std::optional<std::string> fullscreen_wheel_scroll_lines{};
  std::optional<bool> hide_thinking_block{};
  std::optional<QueueDeliveryMode> steering_mode{};
  std::optional<QueueDeliveryMode> follow_up_mode{};
  std::optional<bool> auto_compaction_enabled{};
  std::optional<bool> auto_retry_enabled{};
  std::optional<bool> show_images{};
  std::optional<std::uint32_t> image_width_cells{};
  std::optional<bool> auto_resize_images{};
  std::optional<bool> block_images{};
  std::optional<std::uint32_t> editor_padding_x{};
  std::optional<std::uint32_t> output_pad{};
  std::optional<std::uint32_t> autocomplete_max_visible{};
  std::optional<bool> show_hardware_cursor{};
  std::optional<bool> clear_on_shrink{};
  std::optional<bool> show_terminal_progress{};
  std::optional<std::vector<std::string>> enabled_models{};
  bool clear_enabled_models{false};
  bool clear_default_model{false};
  // Maps provider name -> route definition to upsert under `providers.<name>`,
  // or std::nullopt to erase that provider entry from `providers`.
  std::map<std::string, std::optional<ProviderEndpointConfig>> providers{};
};

[[nodiscard]] pike::Status UpdateUserSettings(std::string_view config_dir,
                                              const UserSettingsPatch& patch);

// `loaded` as it would read had its user file contained `patch`. Never touches
// disk, so edits made to either file since `loaded` was read stay invisible.
[[nodiscard]] LoadedSettings ApplyUserSettingsPatch(
    const LoadedSettings& loaded, const UserSettingsPatch& patch);

}  // namespace pike::config
