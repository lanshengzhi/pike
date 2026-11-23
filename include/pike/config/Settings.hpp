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

struct ProviderRetrySettings {
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<std::uint32_t> max_retries{};
  std::uint64_t max_retry_delay_ms{60000};

  bool operator==(const ProviderRetrySettings&) const = default;
};

struct RetrySettings {
  bool enabled{true};
  std::uint32_t max_retries{3};
  std::uint64_t base_delay_ms{2000};
  std::uint64_t max_agent_delay_ms{60000};
  ProviderRetrySettings provider{};

  bool operator==(const RetrySettings&) const = default;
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

struct ThinkingBudgetsSettings {
  std::optional<std::size_t> minimal{};
  std::optional<std::size_t> low{};
  std::optional<std::size_t> medium{};
  std::optional<std::size_t> high{};

  bool operator==(const ThinkingBudgetsSettings&) const = default;
};

struct MarkdownSettings {
  std::string code_block_indent{"  "};
  std::string mermaid{"streaming"};  // "off" | "final" | "streaming"

  bool operator==(const MarkdownSettings&) const = default;
};

struct CodemodeSettings {
  std::string mode{"on"};  // "on" | "only"
  std::size_t inline_budget{3000};

  bool operator==(const CodemodeSettings&) const = default;
};

// pi-compatible camelCase settings.json model (ADR-0008, ADR-0013). Valid
// pi-only excluded keys are ignored without warning; unknown keys outside the
// pinned pi schema emit a ResourceDiagnostic warning without failing load.
struct Settings {
  std::optional<std::string> default_provider{};
  std::optional<std::string> default_model{};
  std::optional<std::string> default_thinking_level{};
  std::map<std::string, std::string> model_thinking_levels{};
  std::string transport{"auto"};
  QueueDeliveryMode steering_mode{QueueDeliveryMode::kOneAtATime};
  QueueDeliveryMode follow_up_mode{QueueDeliveryMode::kOneAtATime};
  std::optional<std::string> theme{};
  CompactionSettings compaction{};
  BranchSummarySettings branch_summary{};
  RetrySettings retry{};
  bool hide_thinking_block{false};
  bool show_cache_miss_notices{false};
  std::optional<std::string> external_editor{};
  std::optional<std::string> shell_path{};
  std::optional<std::string> shell_command_prefix{};
  std::string quiet_startup{"false"};  // "false" | "true" | "header"
  // Global setting only: ignored in project `.pike/settings.json`.
  DefaultProjectTrust default_project_trust{DefaultProjectTrust::kAsk};
  std::vector<std::string> skills{};
  std::vector<std::string> prompts{};
  std::vector<std::string> themes{};
  bool enable_skill_commands{true};
  TerminalSettings terminal{};
  ImageSettings images{};
  std::vector<std::string> enabled_models{};
  std::optional<std::vector<std::string>> default_tools{};
  std::string double_escape_action{"tree"};
  std::string tree_filter_mode{"default"};
  ThinkingBudgetsSettings thinking_budgets{};
  std::uint32_t editor_padding_x{0};
  std::uint32_t output_pad{1};
  std::uint32_t autocomplete_max_visible{5};
  std::optional<bool> show_hardware_cursor{};
  MarkdownSettings markdown{};
  CodemodeSettings codemode{};
  // Normalized custom session storage directory (read before trust gating for
  // startup session selection, matching pi).
  std::optional<std::string> session_dir{};
  std::optional<std::string> http_proxy{};
  std::optional<std::uint64_t> http_idle_timeout_ms{};
  // Global setting only.
  std::string cache_warming{"idle"};
  std::string tui_mode{"fullscreen"};
  std::string fullscreen_exit_output{"transcript"};
  std::string fullscreen_scrollbar{"auto"};
  bool fullscreen_copy_on_select{true};
  std::string fullscreen_wheel_scroll_lines{"auto"};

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
};

// Reads user `<agent-dir>/settings.json` (and optionally trusted
// `<cwd>/.pike/settings.json`) and merges them according to pi's rules:
//   - deep object merge with project taking precedence over user
//   - global-only keys (`defaultProjectTrust`, `cacheWarming`, `deviceId`) are
//     never overridden by project settings
//   - `defaultTools` modifier lists (`+name`/`-name`) append to inherited lists
//   - valid pi-only excluded keys are ignored cleanly without diagnostics
//   - unknown keys outside the pinned pi schema emit a warning diagnostic
//   - malformed files produce a ResourceDiagnostic error rather than aborting
[[nodiscard]] LoadedSettings LoadSettings(std::string_view cwd,
                                          std::string_view agent_dir,
                                          bool project_trusted);

// Reads `sessionDir` prior to Project Trust resolution (matching pi's startup
// session-directory lookup before session selection and trust gating). Returns
// std::nullopt when neither user nor project settings.json sets `sessionDir`.
[[nodiscard]] std::optional<std::string> ReadPreTrustSessionDir(
    std::string_view cwd, std::string_view agent_dir);

// Tool modifier helpers matching pi's settings-manager.ts semantics.
[[nodiscard]] bool IsToolModifier(std::string_view entry) noexcept;
[[nodiscard]] std::vector<std::string> ApplyToolModifiers(
    const std::vector<std::string>& base,
    const std::vector<std::string>& entries);
[[nodiscard]] std::vector<std::string> ResolveDefaultTools(
    const std::vector<std::string>& entries);

// Partial update written to `<agent-dir>/settings.json` while preserving any
// existing user settings and unknown keys (used by `/settings`,
// `/scoped-models`, `/model`, `/thinking`, etc.).
struct UserSettingsPatch {
  std::optional<std::string> default_provider{};
  std::optional<std::string> default_model{};
  std::optional<std::string> theme{};
  std::optional<std::string> default_thinking_level{};
  // Maps `"provider/modelId"` -> level string to set, or std::nullopt to
  // erase that model's override from `modelThinkingLevels`.
  std::map<std::string, std::optional<std::string>> model_thinking_levels{};
  std::optional<std::string> transport{};
  std::optional<std::uint64_t> http_idle_timeout_ms{};
  std::optional<std::string> cache_warming{};
  std::optional<bool> show_cache_miss_notices{};
  std::optional<std::string> quiet_startup{};
  std::optional<DefaultProjectTrust> default_project_trust{};
  std::optional<std::string> double_escape_action{};
  std::optional<std::string> tree_filter_mode{};
  std::optional<bool> enable_skill_commands{};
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
  std::optional<std::string> markdown_mermaid{};
  std::optional<std::vector<std::string>> enabled_models{};
  bool clear_enabled_models{false};
};

[[nodiscard]] pike::Status UpdateUserSettings(std::string_view agent_dir,
                                              const UserSettingsPatch& patch);

}  // namespace pike::config
