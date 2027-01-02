#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace pike::frontend {

// Scoped history hydration level for Host Protocol initial snapshot and
// `daemon_attach` (ADR-0007).
enum class HistoryProjection : std::uint8_t {
  kFull = 0,
  kActiveWindow,
  kMetadataOnly,
};

[[nodiscard]] constexpr std::string_view HistoryProjectionName(
    HistoryProjection projection) noexcept {
  switch (projection) {
    case HistoryProjection::kFull:
      return "full";
    case HistoryProjection::kActiveWindow:
      return "active_window";
    case HistoryProjection::kMetadataOnly:
      return "metadata_only";
  }
  return "full";
}

[[nodiscard]] pike::Result<HistoryProjection> ParseHistoryProjection(
    std::string_view raw);

// Single authoritative strongly-typed pure-data configuration and declarative
// snake_case Wire Struct shared across `SessionChannel::Open`, CLI `--daemon`,
// `pike --mode host`, and Resident Daemon `daemon_attach` / `daemon_run` /
// `daemon_open_session` (ADR-0003, ADR-0004, ADR-0005, ADR-0007, ADR-0008).
struct SessionSpec {
  // Persistence / locator:
  pike::session::SessionOpenSpec::Mode session_mode{
      pike::session::SessionOpenSpec::Mode::kNew};
  std::string session_arg{};
  std::string session_id{};
  std::string session_dir{};
  std::string session_name{};

  // Workspace / profile:
  std::string cwd{};
  std::string config_dir{};

  // Model / thinking / cache / codemode:
  std::string provider{};
  std::string api_key{};
  std::string model{};
  std::vector<std::string> models{};
  std::optional<pike::ai::ThinkingLevel> thinking{};
  std::optional<pike::ai::CacheRetention> cache_retention{};
  std::optional<pike::ai::PromptCacheScope> prompt_cache_scope{};
  std::optional<pike::tools::CodemodePolicy> codemode{};

  // Tool & execution flags:
  std::vector<std::string> tools{};
  std::vector<std::string> exclude_tools{};
  bool no_builtin_tools{false};
  bool no_tools{false};
  bool no_mcp{false};
  bool offline{false};

  // Execution Policy & interactions (ADR-0004):
  std::optional<pike::tools::ExecutionPolicy> execution_policy{};
  bool allow_interactions{true};

  // Project Trust & resources:
  std::optional<bool> project_trust_override{};
  // Lifecycle Hooks immutable creation settings: `no_hooks` disables all
  // hooks (takes precedence over `hooks_config_path`); non-empty
  // `hooks_config_path` selects an explicit hooks.json replacing discovery
  // and fails session open fast if missing or invalid. Frontends must set an
  // absolute path: a relative one would resolve against the session's `cwd`,
  // which may be an untrusted repo.
  bool no_hooks{false};
  std::string hooks_config_path{};
  bool no_context_files{false};
  std::optional<std::string> system_prompt{};
  std::vector<std::string> append_system_prompt{};
  bool no_skills{false};
  std::vector<std::string> additional_skill_paths{};
  std::vector<std::string> disabled_skills{};
  bool no_prompt_templates{false};
  std::vector<std::string> additional_prompt_template_paths{};
  bool no_themes{false};
  std::vector<std::string> additional_theme_paths{};

  // Ephemeral MCP, three-layer host context, and shell_env (ADR-0005):
  std::optional<pike::session::SessionMcpMode> mcp_mode{};
  std::vector<pike::tools::McpServerDefinition> explicit_mcp_servers{};
  std::string host_instructions{};
  std::string host_system_suffix{};
  pike::tools::ShellEnv shell_env{};

  // Initial ReadModel projection:
  HistoryProjection history_projection{HistoryProjection::kFull};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SessionSpec;
    return std::tuple{
        Field("session_mode", &T::session_mode),
        Field("session_arg", &T::session_arg, {.omit_empty = true}),
        Field("session_id", &T::session_id, {.omit_empty = true}),
        Field("session_dir", &T::session_dir, {.omit_empty = true}),
        Field("session_name", &T::session_name, {.omit_empty = true}),
        Field("cwd", &T::cwd, {.omit_empty = true}),
        Field("config_dir", &T::config_dir, {.omit_empty = true}),
        Field("provider", &T::provider, {.omit_empty = true}),
        Field("api_key", &T::api_key, {.omit_empty = true}),
        Field("model", &T::model, {.omit_empty = true}),
        Field("models", &T::models, {.omit_empty = true}),
        Field("thinking", &T::thinking),
        Field("cache_retention", &T::cache_retention),
        Field("prompt_cache_scope", &T::prompt_cache_scope),
        Field("codemode", &T::codemode),
        Field("tools", &T::tools, {.omit_empty = true}),
        Field("exclude_tools", &T::exclude_tools, {.omit_empty = true}),
        Field("no_builtin_tools", &T::no_builtin_tools),
        Field("no_tools", &T::no_tools),
        Field("no_mcp", &T::no_mcp),
        Field("offline", &T::offline),
        Field("execution_policy", &T::execution_policy),
        Field("allow_interactions", &T::allow_interactions),
        Field("project_trust_override", &T::project_trust_override),
        Field("no_hooks", &T::no_hooks),
        Field("hooks_config_path", &T::hooks_config_path, {.omit_empty = true}),
        Field("no_context_files", &T::no_context_files),
        Field("system_prompt", &T::system_prompt),
        Field("append_system_prompt", &T::append_system_prompt,
              {.omit_empty = true}),
        Field("no_skills", &T::no_skills),
        Field("additional_skill_paths", &T::additional_skill_paths,
              {.omit_empty = true}),
        Field("disabled_skills", &T::disabled_skills, {.omit_empty = true}),
        Field("no_prompt_templates", &T::no_prompt_templates),
        Field("additional_prompt_template_paths",
              &T::additional_prompt_template_paths, {.omit_empty = true}),
        Field("no_themes", &T::no_themes),
        Field("additional_theme_paths", &T::additional_theme_paths,
              {.omit_empty = true}),
        Field("mcp_mode", &T::mcp_mode),
        Field("explicit_mcp_servers", &T::explicit_mcp_servers,
              {.omit_empty = true}),
        Field("host_instructions", &T::host_instructions, {.omit_empty = true}),
        Field("host_system_suffix", &T::host_system_suffix,
              {.omit_empty = true}),
        Field("shell_env", &T::shell_env),
        Field("history_projection", &T::history_projection),
    };
  }

  // Resolves relative client-side paths (`cwd`, `session_dir`, non-empty
  // `hooks_config_path`, `.jsonl` `session_arg`) against the caller's process
  // cwd before sending a `SessionSpec` to a Resident Daemon. Idempotent;
  // empty `hooks_config_path` stays empty.
  [[nodiscard]] SessionSpec ResolvePathsForWire() const;

  // Builds the lower-level `SessionOpenSpec` consumed by `SessionCoordinator`.
  [[nodiscard]] pike::session::SessionOpenSpec ToSessionOpenSpec() const;

  bool operator==(const SessionSpec&) const = default;
};

// Runtime identity of an active keyed Resident Session used to validate whether
// an incoming `SessionSpec` can safely reuse it.
struct SessionReuseTarget {
  std::string_view key{};
  std::string_view session_id{};
  std::string_view session_locator{};
  std::string_view cwd{};
  std::string_view session_dir{};
  bool persisted{false};
};

// Validates that `requested` is compatible with reusing a keyed Resident
// Session originally opened from `created`.
//
// Hot-swappable fields (`model`, `provider` when switching `model`, `thinking`,
// `cache_retention`, `prompt_cache_scope`, `execution_policy`, `session_name`,
// `history_projection`) may vary and are applied by the caller. Every other
// field is treated as immutable creation configuration and fails fast with
// `kInvalidArgument` on drift, backed by a structural equality catch-all so
// newly added `SessionSpec` fields cannot drift silently.
[[nodiscard]] pike::Status CheckSessionReuseCompatibility(
    const SessionSpec& created, const SessionSpec& requested,
    const SessionReuseTarget& active);

}  // namespace pike::frontend

namespace pike::json {

template <>
struct JsonValueCodec<pike::frontend::HistoryProjection> {
  static pike::Status Decode(View val, pike::frontend::HistoryProjection& out);
  static void Encode(Writer& writer,
                     const pike::frontend::HistoryProjection& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::session::SessionOpenSpec::Mode> {
  static pike::Status Decode(View val,
                             pike::session::SessionOpenSpec::Mode& out);
  static void Encode(Writer& writer,
                     const pike::session::SessionOpenSpec::Mode& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::ai::ThinkingLevel> {
  static pike::Status Decode(View val, pike::ai::ThinkingLevel& out);
  static void Encode(Writer& writer, const pike::ai::ThinkingLevel& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::ai::CacheRetention> {
  static pike::Status Decode(View val, pike::ai::CacheRetention& out);
  static void Encode(Writer& writer, const pike::ai::CacheRetention& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::ai::PromptCacheScope> {
  static pike::Status Decode(View val, pike::ai::PromptCacheScope& out);
  static void Encode(Writer& writer, const pike::ai::PromptCacheScope& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::tools::CodemodePolicy> {
  static pike::Status Decode(View val, pike::tools::CodemodePolicy& out);
  static void Encode(Writer& writer, const pike::tools::CodemodePolicy& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::session::SessionMcpMode> {
  static pike::Status Decode(View val, pike::session::SessionMcpMode& out);
  static void Encode(Writer& writer, const pike::session::SessionMcpMode& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::tools::PolicyDisposition> {
  static pike::Status Decode(View val, pike::tools::PolicyDisposition& out);
  static void Encode(Writer& writer, const pike::tools::PolicyDisposition& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::tools::ToolPolicyRule> {
  static pike::Status Decode(View val, pike::tools::ToolPolicyRule& out);
  static void Encode(Writer& writer, const pike::tools::ToolPolicyRule& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonStruct<pike::tools::McpServerPolicyRule> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::McpServerPolicyRule;
    return std::tuple{
        Field("read_only", &T::read_only),
        Field("mutating", &T::mutating),
        Field("tool_rules", &T::tool_rules, {.omit_empty = true}),
    };
  }
};

template <>
struct JsonValueCodec<pike::tools::McpServerPolicyRule> {
  static pike::Status Decode(View val, pike::tools::McpServerPolicyRule& out);
  static void Encode(Writer& writer,
                     const pike::tools::McpServerPolicyRule& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::tools::ExecutionPolicy> {
  static pike::Status Decode(View val, pike::tools::ExecutionPolicy& out);
  static void Encode(Writer& writer, const pike::tools::ExecutionPolicy& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::tools::SessionGrantKind> {
  static pike::Status Decode(View val, pike::tools::SessionGrantKind& out);
  static void Encode(Writer& writer, const pike::tools::SessionGrantKind& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonStruct<pike::tools::SessionGrant> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::SessionGrant;
    return std::tuple{
        Field("kind", &T::kind, {.required = true}),
        Field("directory", &T::directory, {.omit_empty = true}),
        Field("mcp_server", &T::mcp_server, {.omit_empty = true}),
        Field("tool_name", &T::tool_name, {.omit_empty = true}),
        Field("label", &T::label, {.omit_empty = true}),
    };
  }
};

template <>
struct JsonValueCodec<pike::tools::McpServerDefinition> {
  static pike::Status Decode(View val, pike::tools::McpServerDefinition& out);
  static void Encode(Writer& writer,
                     const pike::tools::McpServerDefinition& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

template <>
struct JsonValueCodec<pike::tools::ShellEnv> {
  static pike::Status Decode(View val, pike::tools::ShellEnv& out);
  static void Encode(Writer& writer, const pike::tools::ShellEnv& val);
  static void WriteSchema(Writer& writer, const FieldOptions& opts);
};

}  // namespace pike::json
