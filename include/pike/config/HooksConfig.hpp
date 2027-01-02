#pragma once

#include "pike/config/Diagnostics.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace pike::config {

// Provenance scope of a loaded Lifecycle Hook definition. Project-scoped hooks
// come from Project Trust-gated `<cwd>/.pike/hooks.json`; explicit hooks come
// from an explicit config file override (`--hooks <path>`).
enum class HookSource : std::uint8_t {
  kUser = 0,
  kProject,
  kExplicit,
};

[[nodiscard]] std::string_view HookSourceName(HookSource source) noexcept;

// Required checks deny on failure. Advisory checks warn.
enum class HookErrorPolicy : std::uint8_t {
  kWarn = 0,
  kDeny,
  kDefault,
};

[[nodiscard]] std::string_view HookErrorPolicyName(
    HookErrorPolicy policy) noexcept;
[[nodiscard]] std::optional<HookErrorPolicy> ParseHookErrorPolicy(
    std::string_view value) noexcept;

// Exact tool names, MCP service groups, or a catch-all.
class HookMatcher {
 public:
  // Default-constructed matcher matches everything (tier 1).
  HookMatcher() noexcept = default;

  [[nodiscard]] static pike::Result<HookMatcher> Compile(
      std::string_view pattern);

  [[nodiscard]] bool Matches(std::string_view value) const noexcept;

  bool operator==(const HookMatcher& other) const noexcept;

 private:
  struct Impl;
  explicit HookMatcher(std::shared_ptr<const Impl> impl) noexcept;

  std::shared_ptr<const Impl> impl_{};
};

// An explicitly enabled Landlock write allowlist. Empty paths allow no writes.
struct HookSandboxConfig {
  bool enabled{false};
  bool allow_tmp{false};
  std::vector<std::string> writable_paths{};
  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = HookSandboxConfig;
    return std::tuple{
        Field("enabled", &T::enabled),
        Field("allow_tmp", &T::allow_tmp),
        Field("writable_paths", &T::writable_paths),
    };
  }

  bool operator==(const HookSandboxConfig&) const = default;
};

// Snake_case Wire Struct for a single Lifecycle Hook entry in `hooks.json`.
// On `hooks.json` wire input `name`, `matcher`, `env`, `timeout_ms`,
// `on_error`, `status_message`, `async` (`is_async` in C++),
// and `sandbox` are optional (`command` is required). `is_async` marks
// fire-and-forget background hooks with no control effects and no context
// injection.
// `LoadHooksConfig` returns resolved entries where defaults and normalization
// have been applied and provenance + compiled matcher populated:
//   - `name`: non-empty (defaults to basename of `command[0]`)
//   - `command[0]`: relative paths containing `/` resolved against the owning
//     `hooks.json` directory; bare names kept for `PATH`; absolute unchanged
//   - `timeout_ms`: per-event default when omitted (positive when explicit)
//   - `on_error`: resolved from the event and whether the hook is async
//   - `source` and `source_path`: owning file scope and path
//   - `compiled_matcher`: precompiled matcher (`Matches(target)`)
struct HookDefinition {
  std::string name{};
  std::string matcher{};
  std::vector<std::string> command{};
  std::map<std::string, std::string> env{};
  std::uint64_t timeout_ms{2000};
  HookErrorPolicy on_error{HookErrorPolicy::kDefault};
  std::string status_message{};
  bool is_async{false};
  std::optional<HookSandboxConfig> sandbox{};

  // Provenance and compiled state populated by `LoadHooksConfig` (excluded
  // from wire JSON so entries cannot spoof their own trust scope).
  HookSource source{HookSource::kUser};
  std::string source_path{};
  HookMatcher compiled_matcher{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = HookDefinition;
    return std::tuple{
        Field("name", &T::name, {.omit_empty = true}),
        Field("matcher", &T::matcher, {.omit_empty = true}),
        Field("command", &T::command, {.required = true, .min_items = 1}),
        Field("env", &T::env, {.omit_empty = true}),
        Field("timeout_ms", &T::timeout_ms, {.minimum = 1}),
        Field("on_error", &T::on_error),
        Field("status_message", &T::status_message, {.omit_empty = true}),
        Field("async", &T::is_async),
        Field("sandbox", &T::sandbox),
    };
  }

  [[nodiscard]] bool Matches(std::string_view target) const noexcept {
    return compiled_matcher.Matches(target);
  }

  bool operator==(const HookDefinition&) const = default;
};

// Resolved Lifecycle Hook configuration across the five v1 events in canonical
// execution order. `LoadHooksConfig` fills each event vector in `user`-then-
// `project` order (or solely `explicit` entries in explicit override mode).
// On disk, event arrays are nested under the top-level "hooks" object.
struct HooksConfig {
  std::vector<HookDefinition> pre_tool_use{};
  std::vector<HookDefinition> post_tool_use{};
  std::vector<HookDefinition> user_prompt_submit{};
  std::vector<HookDefinition> pre_compact{};
  std::vector<HookDefinition> stop{};
  std::uint64_t max_stop_continuations{3};
  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = HooksConfig;
    return std::tuple{
        Field("pre_tool_use", &T::pre_tool_use, {.omit_empty = true}),
        Field("post_tool_use", &T::post_tool_use, {.omit_empty = true}),
        Field("user_prompt_submit", &T::user_prompt_submit,
              {.omit_empty = true}),
        Field("pre_compact", &T::pre_compact, {.omit_empty = true}),
        Field("stop", &T::stop, {.omit_empty = true}),
        Field("max_stop_continuations", &T::max_stop_continuations),
    };
  }

  bool operator==(const HooksConfig&) const = default;
};

// Single-source descriptor metadata for one of the five v1 Lifecycle Hook
// events: wire key name, `HooksConfig` vector member pointer, default
// `timeout_ms` when omitted, and whether `on_error: "deny"` is supported
// (`false` downgrades to `"warn"`).
struct HookEventSlot {
  std::string_view name{};
  std::vector<HookDefinition> HooksConfig::* member{};
  std::uint64_t default_timeout_ms{2000};
  bool allow_deny_on_error{true};
};

// Canonical v1 event slot descriptors in merge and inspection order.
[[nodiscard]] const std::array<HookEventSlot, 5>& HookEventSlots() noexcept;
[[nodiscard]] const HookEventSlot* FindHookEventSlot(
    std::string_view name) noexcept;

struct LoadedHooksConfig {
  HooksConfig config{};
  std::vector<ResourceDiagnostic> diagnostics{};

  bool operator==(const LoadedHooksConfig&) const = default;
};

struct LoadHooksConfigOptions {
  // Workspace working directory (empty resolves to process cwd).
  std::string cwd{};
  // User config directory (empty resolves `$PIKE_CONFIG_DIR` / XDG default).
  std::string config_dir{};
  // Resolved Project Trust decision from the caller (`ResolveProjectTrust`).
  bool project_trusted{false};
  // Disables all Lifecycle Hooks: empty config and zero diagnostics.
  bool no_hooks{false};
  // Optional explicit hooks.json path: replaces user/project discovery and
  // fails fast (`Result` error) on missing/unreadable or invalid content.
  std::string explicit_path{};
  // Dynamic tools registered by the embedding application.
  std::span<const std::string> registered_tool_names{};
};

// Loads, merges, and normalizes Lifecycle Hook configuration.
// Default discovery loads `<config_dir>/hooks.json` (`user`), then (only when
// `project_trusted` is true) `<cwd>/.pike/hooks.json` (`project`). Untrusted
// existing `.pike/hooks.json` is skipped with a `ResourceDiagnostic`.
// Any invalid applicable file fails the entire load. Absent files are optional.
[[nodiscard]] pike::Result<LoadedHooksConfig> LoadHooksConfig(
    const LoadHooksConfigOptions& options = {});

}  // namespace pike::config

namespace pike::json {

template <>
struct JsonValueCodec<pike::config::HookErrorPolicy> {
  static pike::Status Decode(View val, pike::config::HookErrorPolicy& out);
  static void Encode(Writer& writer, const pike::config::HookErrorPolicy& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

}  // namespace pike::json
