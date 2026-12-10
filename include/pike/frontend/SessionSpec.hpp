#pragma once

#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <map>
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

// Strictly snake_case Wire Struct representation of `ToolPolicyRule`.
// Decodes either a plain disposition string ("allow"|"ask"|"deny") or an object
// `{"disposition"?: "allow"|"ask"|"deny", "allow_in_plan_mode"?: bool}`.
// Encodes back as a plain string when `allow_in_plan_mode == false` and
// `disposition` is present to remain strictly M1 wire-compatible.
struct ToolPolicyRuleSpec {
  std::optional<std::string> disposition{};
  bool allow_in_plan_mode{false};

  ToolPolicyRuleSpec() = default;
  explicit ToolPolicyRuleSpec(std::string disp)
      : disposition(std::move(disp)) {}
  ToolPolicyRuleSpec(std::optional<std::string> disp, bool allow_plan_mode)
      : disposition(std::move(disp)), allow_in_plan_mode(allow_plan_mode) {}

  bool operator==(const ToolPolicyRuleSpec&) const = default;
};

// Strictly snake_case Wire Struct representation of `McpServerPolicyRule`.
struct McpServerPolicyRuleSpec {
  std::optional<std::string> read_only{};
  std::optional<std::string> mutating{};
  bool allow_in_plan_mode{false};
  std::map<std::string, ToolPolicyRuleSpec> tool_rules{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = McpServerPolicyRuleSpec;
    return std::tuple{
        Field("read_only", &T::read_only),
        Field("mutating", &T::mutating),
        Field("allow_in_plan_mode", &T::allow_in_plan_mode),
        Field("tool_rules", &T::tool_rules, {.omit_empty = true}),
    };
  }

  bool operator==(const McpServerPolicyRuleSpec&) const = default;
};

// Strictly snake_case Wire Struct representation of `ExecutionPolicy`.
// When `preset` is set ("full_access" | "auto_accept_edits" |
// "approval_required"), any omitted category disposition inherits that preset's
// default; explicit category fields always override the preset.
struct ExecutionPolicySpec {
  std::optional<std::string> preset{};
  std::optional<std::string> read_workspace{};
  std::optional<std::string> read_outside_workspace{};
  std::optional<std::string> edit_workspace{};
  std::optional<std::string> edit_outside_workspace{};
  std::optional<std::string> bash{};
  std::optional<std::string> mcp_read_only{};
  std::optional<std::string> mcp_mutating{};
  std::optional<std::string> other_dynamic{};
  std::vector<std::string> extra_roots{};
  std::map<std::string, McpServerPolicyRuleSpec> mcp_server_rules{};
  std::map<std::string, ToolPolicyRuleSpec> tool_rules{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ExecutionPolicySpec;
    return std::tuple{
        Field("preset", &T::preset, {.omit_empty = true}),
        Field("read_workspace", &T::read_workspace),
        Field("read_outside_workspace", &T::read_outside_workspace),
        Field("edit_workspace", &T::edit_workspace),
        Field("edit_outside_workspace", &T::edit_outside_workspace),
        Field("bash", &T::bash),
        Field("mcp_read_only", &T::mcp_read_only),
        Field("mcp_mutating", &T::mcp_mutating),
        Field("other_dynamic", &T::other_dynamic),
        Field("extra_roots", &T::extra_roots, {.omit_empty = true}),
        Field("mcp_server_rules", &T::mcp_server_rules, {.omit_empty = true}),
        Field("tool_rules", &T::tool_rules, {.omit_empty = true}),
    };
  }

  bool operator==(const ExecutionPolicySpec&) const = default;
};

// Strictly snake_case Wire Struct representation of `SessionGrant`.
struct SessionGrantSpec {
  std::string kind{};
  std::string directory{};
  std::string mcp_server{};
  std::string tool_name{};
  std::string label{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SessionGrantSpec;
    return std::tuple{
        Field("kind", &T::kind, {.required = true, .non_empty = true}),
        Field("directory", &T::directory, {.omit_empty = true}),
        Field("mcp_server", &T::mcp_server, {.omit_empty = true}),
        Field("tool_name", &T::tool_name, {.omit_empty = true}),
        Field("label", &T::label, {.omit_empty = true}),
    };
  }

  bool operator==(const SessionGrantSpec&) const = default;
};

// Strictly snake_case Wire Struct for one memory-only ephemeral MCP server
// definition (HTTP or stdio, ADR-0005). Secrets (`headers`, `env`) stay
// strictly in memory and are never persisted or echoed in ReadModel snapshots.
struct McpServerSpec {
  std::string name{};
  std::string transport{"http"};  // "http" | "stdio"
  // HTTP transport fields (`transport == "http"`):
  std::string url{};
  std::map<std::string, std::string> headers{};
  // Stdio transport fields (`transport == "stdio"`):
  std::vector<std::string> argv{};
  std::map<std::string, std::string> env{};
  std::string cwd{};
  // Shared policy & timeout fields:
  bool enabled{true};
  std::string exposure{"deferred"};  // "deferred" | "direct" | "hidden"
  std::map<std::string, std::string> tool_exposure{};
  std::string description{};
  std::optional<std::uint64_t> initialize_timeout_ms{};
  std::optional<std::uint64_t> request_timeout_ms{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = McpServerSpec;
    return std::tuple{
        Field("name", &T::name, {.required = true, .non_empty = true}),
        Field("transport", &T::transport),
        Field("url", &T::url, {.omit_empty = true}),
        Field("headers", &T::headers, {.omit_empty = true}),
        Field("argv", &T::argv, {.omit_empty = true}),
        Field("env", &T::env, {.omit_empty = true}),
        Field("cwd", &T::cwd, {.omit_empty = true}),
        Field("enabled", &T::enabled),
        Field("exposure", &T::exposure),
        Field("tool_exposure", &T::tool_exposure, {.omit_empty = true}),
        Field("description", &T::description, {.omit_empty = true}),
        Field("initialize_timeout_ms", &T::initialize_timeout_ms),
        Field("request_timeout_ms", &T::request_timeout_ms),
    };
  }

  bool operator==(const McpServerSpec&) const = default;
};

// Strictly snake_case Wire Struct for per-session Command Execution (`bash`)
// environment overlay (ADR-0005). Memory-only; never persisted or logged.
struct ShellEnvSpec {
  std::map<std::string, std::string> env_overrides{};
  std::vector<std::string> path_prepend{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ShellEnvSpec;
    return std::tuple{
        Field("env_overrides", &T::env_overrides, {.omit_empty = true}),
        Field("path_prepend", &T::path_prepend, {.omit_empty = true}),
    };
  }

  bool operator==(const ShellEnvSpec&) const = default;
};

// Unified snake_case Wire Struct shared across `SessionChannel::Open`, CLI
// `--daemon`, `pike --mode host`, and Resident Daemon `daemon_attach`
// (ADR-0003, ADR-0004, ADR-0005, ADR-0007, ADR-0008).
struct SessionSpec {
  // Persistence / locator:
  std::string session_mode{"new"};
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
  std::optional<std::string> thinking{};
  std::optional<std::string> cache_retention{};
  std::optional<std::string> prompt_cache_scope{};
  std::optional<std::string> codemode{};

  // Tool & execution flags:
  std::vector<std::string> tools{};
  std::vector<std::string> exclude_tools{};
  bool no_builtin_tools{false};
  bool no_tools{false};
  bool no_mcp{false};
  bool background_tasks{false};
  bool offline{false};

  // Execution Policy & interactions (ADR-0004):
  std::optional<ExecutionPolicySpec> execution_policy{};
  bool allow_interactions{true};
  // Session-scoped Plan Mode (ADR-0006):
  bool plan_mode{false};

  // Project Trust & resources:
  std::optional<bool> project_trust_override{};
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
  std::optional<std::string> mcp_mode{};
  std::vector<McpServerSpec> explicit_mcp_servers{};
  std::string host_instructions{};
  std::string host_system_suffix{};
  ShellEnvSpec shell_env{};

  // Initial ReadModel projection:
  std::string history_projection{"full"};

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
        Field("background_tasks", &T::background_tasks),
        Field("offline", &T::offline),
        Field("execution_policy", &T::execution_policy),
        Field("allow_interactions", &T::allow_interactions),
        Field("plan_mode", &T::plan_mode),
        Field("project_trust_override", &T::project_trust_override),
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

  [[nodiscard]] static SessionSpec FromChannelOptions(
      const SessionChannel::Options& options);

  [[nodiscard]] pike::Result<SessionChannel::Options> ToChannelOptions(
      const SessionChannel::Options& base = {}) const;

  bool operator==(const SessionSpec&) const = default;
};

[[nodiscard]] pike::Result<pike::tools::ExecutionPolicy>
DecodeExecutionPolicySpec(const ExecutionPolicySpec& spec);

[[nodiscard]] ExecutionPolicySpec EncodeExecutionPolicySpec(
    const pike::tools::ExecutionPolicy& policy);

[[nodiscard]] pike::Result<pike::tools::SessionGrant> DecodeSessionGrantSpec(
    const SessionGrantSpec& spec);

[[nodiscard]] SessionGrantSpec EncodeSessionGrantSpec(
    const pike::tools::SessionGrant& grant);

[[nodiscard]] pike::Result<pike::tools::McpServerDefinition>
DecodeMcpServerSpec(const McpServerSpec& spec);

[[nodiscard]] pike::Result<std::unique_ptr<SessionChannel>>
OpenSessionChannelFromSpec(
    const SessionSpec& spec, const SessionChannel::Options& base = {},
    SessionChannel::OAuthPromptCallback on_oauth = {},
    pike::tools::McpAuthRefreshCallback on_auth_refresh = {});

}  // namespace pike::frontend

namespace pike::json {

template <>
struct JsonValueCodec<pike::frontend::ToolPolicyRuleSpec> {
  static pike::Status Decode(View val,
                             pike::frontend::ToolPolicyRuleSpec& out) {
    if (const auto s = val.AsString(); s.has_value()) {
      out.disposition = std::string{*s};
      out.allow_in_plan_mode = false;
      return pike::Ok();
    }
    if (!val.IsObject()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "expected disposition string or tool policy rule "
                        "object");
    }
    pike::frontend::ToolPolicyRuleSpec parsed{};
    auto cur = val.ObjectIter();
    while (cur.Next()) {
      const std::string_view key = cur.Key();
      const View child = cur.Value();
      if (key == "disposition") {
        const auto s = child.AsString();
        if (!s.has_value()) {
          return pike::Fail(pike::ErrorCode::kInvalidArgument,
                            "tool rule 'disposition' must be a string");
        }
        parsed.disposition = std::string{*s};
      } else if (key == "allow_in_plan_mode") {
        const auto b = child.AsBool();
        if (!b.has_value()) {
          return pike::Fail(pike::ErrorCode::kInvalidArgument,
                            "tool rule 'allow_in_plan_mode' must be a boolean");
        }
        parsed.allow_in_plan_mode = *b;
      } else {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "unknown field '" + std::string{key} + "' in tool policy rule");
      }
    }
    out = std::move(parsed);
    return pike::Ok();
  }

  static void Encode(Writer& writer,
                     const pike::frontend::ToolPolicyRuleSpec& val) {
    if (!val.allow_in_plan_mode && val.disposition.has_value()) {
      writer.Elem(*val.disposition);
      return;
    }
    writer.BeginObject();
    if (val.disposition.has_value()) {
      writer.Field("disposition", *val.disposition);
    }
    if (val.allow_in_plan_mode) {
      writer.Field("allow_in_plan_mode", true);
    }
    writer.EndObject();
  }
};

}  // namespace pike::json
