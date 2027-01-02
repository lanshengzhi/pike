#include "pike/frontend/SessionSpec.hpp"

#include "pike/config/AgentPaths.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::frontend {
namespace spec_detail {

constexpr std::array<std::string_view, 3> kHistoryProjectionValues = {
    "full", "active_window", "metadata_only"};
constexpr std::array<std::string_view, 6> kSessionOpenModeValues = {
    "new", "continue", "open", "fork", "session_id", "in_memory"};
constexpr std::array<std::string_view, 7> kThinkingLevelValues = {
    "off", "minimal", "low", "medium", "high", "xhigh", "max"};
constexpr std::array<std::string_view, 3> kCacheRetentionValues = {
    "short", "long", "none"};
constexpr std::array<std::string_view, 3> kPromptCacheScopeValues = {
    "prefix", "session", "off"};
constexpr std::array<std::string_view, 3> kCodemodePolicyValues = {"off", "on",
                                                                   "only"};
constexpr std::array<std::string_view, 3> kSessionMcpModeValues = {
    "disabled", "discover_config", "explicit_only"};
constexpr std::array<std::string_view, 3> kPolicyPresets = {
    "full_access", "auto_accept_edits", "approval_required"};
constexpr std::array<std::string_view, 3> kPolicyDispositionValues = {
    "allow", "ask", "deny"};
constexpr std::array<std::string_view, 7> kSessionGrantKindValues = {
    "workspace_edits", "outside_read_dir",     "outside_edit_dir", "bash",
    "mcp_tool",        "mcp_server_read_only", "dynamic_tool"};

[[nodiscard]] std::string_view SessionOpenModeName(
    pike::session::SessionOpenSpec::Mode mode) noexcept {
  using Mode = pike::session::SessionOpenSpec::Mode;
  switch (mode) {
    case Mode::kNew:
      return "new";
    case Mode::kContinue:
      return "continue";
    case Mode::kOpen:
      return "open";
    case Mode::kFork:
      return "fork";
    case Mode::kSessionId:
      return "session_id";
    case Mode::kInMemory:
      return "in_memory";
  }
  return "new";
}

[[nodiscard]] pike::Result<pike::session::SessionOpenSpec::Mode>
ParseSessionOpenMode(std::string_view raw) {
  using Mode = pike::session::SessionOpenSpec::Mode;
  if (raw.empty() || raw == "new") return Mode::kNew;
  if (raw == "continue") return Mode::kContinue;
  if (raw == "open") return Mode::kOpen;
  if (raw == "fork") return Mode::kFork;
  if (raw == "session_id") return Mode::kSessionId;
  if (raw == "in_memory") return Mode::kInMemory;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid session_mode '" + std::string{raw} + "'");
}

[[nodiscard]] std::string_view SessionMcpModeName(
    pike::session::SessionMcpMode mode) noexcept {
  using Mode = pike::session::SessionMcpMode;
  switch (mode) {
    case Mode::kDisabled:
      return "disabled";
    case Mode::kDiscoverConfig:
      return "discover_config";
    case Mode::kExplicitOnly:
      return "explicit_only";
  }
  return "discover_config";
}

[[nodiscard]] pike::Result<pike::session::SessionMcpMode> ParseSessionMcpMode(
    std::string_view raw) {
  using Mode = pike::session::SessionMcpMode;
  if (raw == "disabled") return Mode::kDisabled;
  if (raw == "discover_config") return Mode::kDiscoverConfig;
  if (raw == "explicit_only") return Mode::kExplicitOnly;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid mcp_mode '" + std::string{raw} +
                        "' (expected discover_config, explicit_only, or "
                        "disabled)");
}

[[nodiscard]] std::string_view SessionGrantKindName(
    pike::tools::SessionGrantKind kind) noexcept {
  using K = pike::tools::SessionGrantKind;
  switch (kind) {
    case K::kWorkspaceEdits:
      return "workspace_edits";
    case K::kOutsideReadDir:
      return "outside_read_dir";
    case K::kOutsideEditDir:
      return "outside_edit_dir";
    case K::kBash:
      return "bash";
    case K::kMcpTool:
      return "mcp_tool";
    case K::kMcpServerReadOnly:
      return "mcp_server_read_only";
    case K::kDynamicTool:
      return "dynamic_tool";
  }
  return "workspace_edits";
}

[[nodiscard]] pike::Result<pike::tools::SessionGrantKind> ParseSessionGrantKind(
    std::string_view raw) {
  using K = pike::tools::SessionGrantKind;
  if (raw == "workspace_edits") return K::kWorkspaceEdits;
  if (raw == "outside_read_dir") return K::kOutsideReadDir;
  if (raw == "outside_edit_dir") return K::kOutsideEditDir;
  if (raw == "bash") return K::kBash;
  if (raw == "mcp_tool") return K::kMcpTool;
  if (raw == "mcp_server_read_only") return K::kMcpServerReadOnly;
  if (raw == "dynamic_tool") return K::kDynamicTool;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid session grant kind '" + std::string{raw} + "'");
}

template <typename EnumT, typename ParseFn>
pike::Status DecodeEnumResult(pike::json::View val, EnumT& out,
                              std::string_view label, const ParseFn& parse) {
  const auto s = val.AsString();
  if (!s.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      std::string{label} + " must be a string");
  }
  PIKE_ASSIGN_OR_RETURN(out, parse(*s));
  return pike::Ok();
}

template <typename EnumT, typename ParseFn>
pike::Status DecodeEnumOpt(pike::json::View val, EnumT& out,
                           std::string_view label, std::string_view invalid_msg,
                           const ParseFn& parse,
                           std::string_view expected = {}) {
  const auto s = val.AsString();
  if (!s.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      std::string{label} + " must be a string");
  }
  const auto parsed = parse(*s);
  if (!parsed.has_value()) {
    std::string msg = std::string{invalid_msg} + " '" + std::string{*s} + "'";
    if (!expected.empty()) {
      msg += " (expected ";
      msg += expected;
      msg += ")";
    }
    return pike::Fail(pike::ErrorCode::kInvalidArgument, std::move(msg));
  }
  out = *parsed;
  return pike::Ok();
}

void WriteEnumSchema(pike::json::Writer& writer,
                     const pike::json::FieldOptions& opts,
                     std::span<const std::string_view> allowed) {
  pike::json::FieldOptions effective = opts;
  effective.allowed_values = allowed;
  pike::json::detail::WriteStringSchema(writer, effective);
}

// Private declarative Wire Structs driving Decode, Encode, and WriteSchema from
// a single field table without leaking mirror DTOs into public headers.
struct ExecutionPolicyWire {
  std::optional<std::string> preset{};
  std::optional<pike::tools::PolicyDisposition> read_workspace{};
  std::optional<pike::tools::PolicyDisposition> read_outside_workspace{};
  std::optional<pike::tools::PolicyDisposition> edit_workspace{};
  std::optional<pike::tools::PolicyDisposition> edit_outside_workspace{};
  std::optional<pike::tools::PolicyDisposition> bash{};
  std::optional<pike::tools::PolicyDisposition> mcp_read_only{};
  std::optional<pike::tools::PolicyDisposition> mcp_mutating{};
  std::optional<pike::tools::PolicyDisposition> other_dynamic{};
  std::vector<std::string> extra_roots{};
  std::vector<std::string> extra_read_roots{};
  std::map<std::string, pike::tools::McpServerPolicyRule> mcp_server_rules{};
  std::map<std::string, pike::tools::ToolPolicyRule> tool_rules{};

  static constexpr auto JsonFields() noexcept;
};

struct PolicyDispositionSlot {
  pike::tools::ToolCategory category;
  pike::tools::PolicyDisposition pike::tools::ExecutionPolicy::* domain;
  std::optional<pike::tools::PolicyDisposition> ExecutionPolicyWire::* wire;
};

constexpr std::array<PolicyDispositionSlot, 8> kPolicyDispositionSlots = {{
    {pike::tools::ToolCategory::kReadWorkspace,
     &pike::tools::ExecutionPolicy::read_workspace,
     &ExecutionPolicyWire::read_workspace},
    {pike::tools::ToolCategory::kReadOutsideWorkspace,
     &pike::tools::ExecutionPolicy::read_outside_workspace,
     &ExecutionPolicyWire::read_outside_workspace},
    {pike::tools::ToolCategory::kEditWorkspace,
     &pike::tools::ExecutionPolicy::edit_workspace,
     &ExecutionPolicyWire::edit_workspace},
    {pike::tools::ToolCategory::kEditOutsideWorkspace,
     &pike::tools::ExecutionPolicy::edit_outside_workspace,
     &ExecutionPolicyWire::edit_outside_workspace},
    {pike::tools::ToolCategory::kBash, &pike::tools::ExecutionPolicy::bash,
     &ExecutionPolicyWire::bash},
    {pike::tools::ToolCategory::kMcpReadOnly,
     &pike::tools::ExecutionPolicy::mcp_read_only,
     &ExecutionPolicyWire::mcp_read_only},
    {pike::tools::ToolCategory::kMcpMutating,
     &pike::tools::ExecutionPolicy::mcp_mutating,
     &ExecutionPolicyWire::mcp_mutating},
    {pike::tools::ToolCategory::kOtherDynamic,
     &pike::tools::ExecutionPolicy::other_dynamic,
     &ExecutionPolicyWire::other_dynamic},
}};

constexpr auto ExecutionPolicyWire::JsonFields() noexcept {
  using pike::json::Field;
  using T = ExecutionPolicyWire;
  return std::apply(
      [](const auto&... slots) {
        return std::tuple{
            Field("preset", &T::preset,
                  {.omit_empty = true, .allowed_values = kPolicyPresets}),
            Field(pike::tools::ToolCategoryName(slots.category), slots.wire)...,
            Field("extra_roots", &T::extra_roots, {.omit_empty = true}),
            Field("extra_read_roots", &T::extra_read_roots,
                  {.omit_empty = true}),
            Field("mcp_server_rules", &T::mcp_server_rules,
                  {.omit_empty = true}),
            Field("tool_rules", &T::tool_rules, {.omit_empty = true}),
        };
      },
      kPolicyDispositionSlots);
}

// Optional fields and maps normally accept null and duplicate keys. A policy
// replacement must have a single, explicit meaning at every level.
pike::Status ValidatePolicyFields(pike::json::View object) {
  std::set<std::string_view> keys;
  for (auto field = object.ObjectIter(); field.Next();) {
    const auto key = field.Key();
    const auto value = field.Value();
    if (key.empty() || !keys.insert(key).second || value.IsNull()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "empty, duplicate or null execution_policy field '" +
                            std::string{key} + "'");
    }
    if (value.IsObject()) {
      PIKE_TRY(ValidatePolicyFields(value));
    }
  }
  return pike::Ok();
}

struct McpServerWire {
  std::string name{};
  std::string transport{"http"};
  std::string url{};
  std::map<std::string, std::string> headers{};
  std::vector<std::string> argv{};
  std::map<std::string, std::string> env{};
  std::string cwd{};
  bool enabled{true};
  std::string exposure{
      pike::tools::ToolExposureToString(pike::tools::kDefaultMcpExposure)};
  std::map<std::string, std::string> tool_exposure{};
  std::string description{};
  std::optional<std::uint64_t> initialize_timeout_ms{};
  std::optional<std::uint64_t> request_timeout_ms{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = McpServerWire;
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
};

struct ShellEnvWire {
  std::map<std::string, std::string> env_overrides{};
  std::vector<std::string> path_prepend{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ShellEnvWire;
    return std::tuple{
        Field("env_overrides", &T::env_overrides, {.omit_empty = true}),
        Field("path_prepend", &T::path_prepend, {.omit_empty = true}),
    };
  }
};

template <typename PairVec>
void SortKeyValuePairs(PairVec& pairs) {
  std::stable_sort(
      pairs.begin(), pairs.end(),
      [](const auto& a, const auto& b) { return a.first < b.first; });
}

pike::tools::ShellEnv NormalizeShellEnv(pike::tools::ShellEnv env) {
  SortKeyValuePairs(env.env_overrides);
  return env;
}

pike::tools::McpServerDefinition NormalizeMcpServer(
    pike::tools::McpServerDefinition srv) {
  SortKeyValuePairs(srv.tool_exposure);
  if (srv.transport == pike::tools::McpTransport::kStdio) {
    SortKeyValuePairs(srv.stdio.env);
    srv.http = {};
  } else {
    SortKeyValuePairs(srv.http.headers);
    srv.stdio = {};
  }
  srv.scope = pike::tools::McpConfigScope::kExplicit;
  srv.source_path.clear();
  srv.override_path.clear();
  return srv;
}

std::vector<pike::tools::McpServerDefinition> NormalizeMcpServers(
    std::vector<pike::tools::McpServerDefinition> servers) {
  for (auto& srv : servers) {
    srv = NormalizeMcpServer(std::move(srv));
  }
  return servers;
}

bool MatchesSessionOpenTarget(const SessionSpec& created,
                              const SessionReuseTarget& active,
                              std::string_view req_arg) {
  if (!active.session_id.empty() && req_arg == active.session_id) return true;
  if (created.session_mode == pike::session::SessionOpenSpec::Mode::kOpen &&
      !created.session_arg.empty() && req_arg == created.session_arg) {
    return true;
  }
  if (active.session_locator.empty()) return false;
  if (req_arg == active.session_locator) return true;
  return req_arg.ends_with(".jsonl") &&
         pike::config::CanonicalizePath(req_arg) ==
             pike::config::CanonicalizePath(active.session_locator);
}

std::string CanonicalizeIfNonEmpty(std::string_view path) {
  return path.empty() ? std::string{} : pike::config::CanonicalizePath(path);
}

SessionSpec MaskForStructuralDriftCheck(SessionSpec spec) {
  // Normalize order-insensitive nested maps/servers and paths.
  spec.shell_env = NormalizeShellEnv(std::move(spec.shell_env));
  spec.explicit_mcp_servers =
      NormalizeMcpServers(std::move(spec.explicit_mcp_servers));
  // Clear locator & path fields already validated explicitly.
  spec.session_mode = pike::session::SessionOpenSpec::Mode::kNew;
  spec.session_arg.clear();
  spec.session_id.clear();
  spec.session_dir.clear();
  spec.cwd.clear();
  spec.config_dir.clear();
  spec.hooks_config_path.clear();
  // Clear explicitly hot-swappable runtime override fields.
  spec.provider.clear();
  spec.model.clear();
  spec.thinking.reset();
  spec.cache_retention.reset();
  spec.prompt_cache_scope.reset();
  spec.execution_policy.reset();
  spec.session_name.clear();
  spec.history_projection = HistoryProjection::kFull;
  return spec;
}

}  // namespace spec_detail

pike::Result<HistoryProjection> ParseHistoryProjection(std::string_view raw) {
  if (raw.empty() || raw == "full") return HistoryProjection::kFull;
  if (raw == "active_window") return HistoryProjection::kActiveWindow;
  if (raw == "metadata_only") return HistoryProjection::kMetadataOnly;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid history_projection '" + std::string{raw} +
                        "' (expected full, active_window, or metadata_only)");
}

SessionSpec SessionSpec::ResolvePathsForWire() const {
  SessionSpec out = *this;
  if (!out.session_arg.empty() && out.session_arg.ends_with(".jsonl")) {
    out.session_arg = pike::config::ResolvePath(out.session_arg);
  }
  if (!out.session_dir.empty()) {
    out.session_dir = pike::config::ResolvePath(out.session_dir);
  }
  if (!out.hooks_config_path.empty()) {
    out.hooks_config_path = pike::config::ResolvePath(out.hooks_config_path);
  }
  if (!out.cwd.empty()) {
    out.cwd = pike::config::ResolvePath(out.cwd);
  } else {
    std::error_code ec;
    const auto cur = std::filesystem::current_path(ec);
    if (!ec && !cur.empty()) {
      out.cwd = pike::config::ResolvePath(cur.string());
    }
  }
  return out;
}

pike::session::SessionOpenSpec SessionSpec::ToSessionOpenSpec() const {
  return pike::session::SessionOpenSpec{
      .mode = session_mode,
      .session_arg = session_arg,
      .session_id = session_id,
      .name = session_name,
      .cwd = cwd,
      .session_dir = session_dir,
  };
}

pike::Status CheckSessionReuseCompatibility(const SessionSpec& created,
                                            const SessionSpec& requested,
                                            const SessionReuseTarget& active) {
  const std::string key_prefix =
      "keyed session '" + std::string{active.key} + "' ";

  const std::string active_cwd = spec_detail::CanonicalizeIfNonEmpty(
      !active.cwd.empty() ? active.cwd : std::string_view{created.cwd});
  if (!requested.cwd.empty()) {
    const std::string req_cwd = pike::config::CanonicalizePath(requested.cwd);
    if (req_cwd != active_cwd) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        key_prefix + "cwd mismatch (session='" + active_cwd +
                            "', request='" + req_cwd + "')");
    }
  }

  const std::string created_cfg =
      spec_detail::CanonicalizeIfNonEmpty(created.config_dir);
  const std::string req_cfg =
      spec_detail::CanonicalizeIfNonEmpty(requested.config_dir);
  if (req_cfg != created_cfg) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "config_dir mismatch");
  }

  using Mode = pike::session::SessionOpenSpec::Mode;
  if (requested.session_mode == Mode::kFork) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "cannot be reused with explicit --fork target");
  }
  if (requested.session_mode == Mode::kOpen &&
      !spec_detail::MatchesSessionOpenTarget(created, active,
                                             requested.session_arg)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "--session target mismatch");
  }
  if (requested.session_mode == Mode::kSessionId &&
      requested.session_id != active.session_id) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "--session-id mismatch");
  }
  if (requested.session_mode == Mode::kInMemory && active.persisted) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix +
                          "is persisted and cannot be reused with "
                          "--no-session");
  }

  if (!requested.session_dir.empty()) {
    const std::string req_sdir =
        pike::config::CanonicalizePath(requested.session_dir);
    const std::string sess_sdir =
        !created.session_dir.empty()
            ? pike::config::CanonicalizePath(created.session_dir)
            : spec_detail::CanonicalizeIfNonEmpty(active.session_dir);
    if (req_sdir != sess_sdir) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        key_prefix + "--session-dir mismatch");
    }
  }

  if (!requested.provider.empty() && requested.provider != created.provider &&
      requested.model.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "provider mismatch without model switch");
  }
  if (requested.api_key != created.api_key) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "api_key mismatch");
  }
  if (requested.models != created.models) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "model scope mismatch (--models)");
  }
  if (requested.tools != created.tools) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "tool configuration mismatch (--tools)");
  }
  if (requested.exclude_tools != created.exclude_tools) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "tool configuration mismatch (--exclude-tools)");
  }
  if (requested.codemode != created.codemode) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "codemode policy mismatch");
  }
  if (requested.no_builtin_tools != created.no_builtin_tools) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "tool configuration mismatch (--no-builtin-tools)");
  }
  if (requested.no_tools != created.no_tools) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "tool configuration mismatch (--no-tools)");
  }
  if (requested.no_mcp != created.no_mcp) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "MCP configuration mismatch (--no-mcp)");
  }
  if (requested.offline != created.offline) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "offline mode mismatch");
  }
  if (requested.no_hooks != created.no_hooks) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "no_hooks mismatch (--no-hooks)");
  }
  const std::string created_hooks_path =
      created.hooks_config_path.empty()
          ? std::string{}
          : pike::config::ResolvePath(created.hooks_config_path);
  const std::string requested_hooks_path =
      requested.hooks_config_path.empty()
          ? std::string{}
          : pike::config::ResolvePath(requested.hooks_config_path);
  if (requested_hooks_path != created_hooks_path) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "hooks_config_path mismatch (--hooks): created='" +
            created_hooks_path + "', requested='" + requested_hooks_path + "'");
  }
  if (requested.allow_interactions != created.allow_interactions) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "allow_interactions mismatch");
  }
  if (requested.project_trust_override != created.project_trust_override) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "Project Trust mismatch (--approve/--no-approve)");
  }
  if (requested.no_context_files != created.no_context_files) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix +
                          "resource configuration mismatch "
                          "(--no-context-files)");
  }
  if (requested.system_prompt != created.system_prompt ||
      requested.append_system_prompt != created.append_system_prompt ||
      requested.host_instructions != created.host_instructions ||
      requested.host_system_suffix != created.host_system_suffix) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "system prompt / host instructions mismatch");
  }
  if (requested.no_skills != created.no_skills ||
      requested.additional_skill_paths != created.additional_skill_paths ||
      requested.disabled_skills != created.disabled_skills) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "resource configuration mismatch (--no-skills)");
  }
  if (requested.no_prompt_templates != created.no_prompt_templates ||
      requested.additional_prompt_template_paths !=
          created.additional_prompt_template_paths) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix +
                          "resource configuration mismatch "
                          "(--no-prompt-templates)");
  }
  if (requested.no_themes != created.no_themes ||
      requested.additional_theme_paths != created.additional_theme_paths) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        key_prefix + "resource configuration mismatch (--no-themes)");
  }
  if (requested.mcp_mode != created.mcp_mode) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "mcp_mode mismatch");
  }
  if (spec_detail::NormalizeMcpServers(requested.explicit_mcp_servers) !=
      spec_detail::NormalizeMcpServers(created.explicit_mcp_servers)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "explicit_mcp_servers mismatch");
  }
  if (spec_detail::NormalizeShellEnv(requested.shell_env) !=
      spec_detail::NormalizeShellEnv(created.shell_env)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "shell_env mismatch");
  }

  // Structural catch-all: any newly added SessionSpec field not explicitly
  // cleared as hot-swappable or locator-checked automatically fails fast here.
  if (spec_detail::MaskForStructuralDriftCheck(requested) !=
      spec_detail::MaskForStructuralDriftCheck(created)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      key_prefix + "immutable SessionSpec mismatch");
  }
  return pike::Ok();
}

}  // namespace pike::frontend

namespace pike::json {

namespace sd = pike::frontend::spec_detail;

pike::Status JsonValueCodec<pike::frontend::HistoryProjection>::Decode(
    View val, pike::frontend::HistoryProjection& out) {
  return sd::DecodeEnumResult(val, out, "history_projection",
                              pike::frontend::ParseHistoryProjection);
}

void JsonValueCodec<pike::frontend::HistoryProjection>::Encode(
    Writer& writer, const pike::frontend::HistoryProjection& val) {
  writer.Elem(pike::frontend::HistoryProjectionName(val));
}

void JsonValueCodec<pike::frontend::HistoryProjection>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kHistoryProjectionValues);
}

pike::Status JsonValueCodec<pike::session::SessionOpenSpec::Mode>::Decode(
    View val, pike::session::SessionOpenSpec::Mode& out) {
  return sd::DecodeEnumResult(val, out, "session_mode",
                              sd::ParseSessionOpenMode);
}

void JsonValueCodec<pike::session::SessionOpenSpec::Mode>::Encode(
    Writer& writer, const pike::session::SessionOpenSpec::Mode& val) {
  writer.Elem(sd::SessionOpenModeName(val));
}

void JsonValueCodec<pike::session::SessionOpenSpec::Mode>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kSessionOpenModeValues);
}

pike::Status JsonValueCodec<pike::ai::ThinkingLevel>::Decode(
    View val, pike::ai::ThinkingLevel& out) {
  return sd::DecodeEnumOpt(val, out, "thinking", "invalid thinking level",
                           pike::ai::ParseThinkingLevel);
}

void JsonValueCodec<pike::ai::ThinkingLevel>::Encode(
    Writer& writer, const pike::ai::ThinkingLevel& val) {
  writer.Elem(pike::ai::ThinkingLevelName(val));
}

void JsonValueCodec<pike::ai::ThinkingLevel>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kThinkingLevelValues);
}

pike::Status JsonValueCodec<pike::ai::CacheRetention>::Decode(
    View val, pike::ai::CacheRetention& out) {
  return sd::DecodeEnumOpt(val, out, "cache_retention",
                           "invalid cache_retention",
                           pike::ai::ParseCacheRetention);
}

void JsonValueCodec<pike::ai::CacheRetention>::Encode(
    Writer& writer, const pike::ai::CacheRetention& val) {
  writer.Elem(pike::ai::CacheRetentionName(val));
}

void JsonValueCodec<pike::ai::CacheRetention>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kCacheRetentionValues);
}

pike::Status JsonValueCodec<pike::ai::PromptCacheScope>::Decode(
    View val, pike::ai::PromptCacheScope& out) {
  return sd::DecodeEnumOpt(val, out, "prompt_cache_scope",
                           "invalid prompt_cache_scope",
                           pike::ai::ParsePromptCacheScope);
}

void JsonValueCodec<pike::ai::PromptCacheScope>::Encode(
    Writer& writer, const pike::ai::PromptCacheScope& val) {
  writer.Elem(pike::ai::PromptCacheScopeName(val));
}

void JsonValueCodec<pike::ai::PromptCacheScope>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kPromptCacheScopeValues);
}

pike::Status JsonValueCodec<pike::tools::CodemodePolicy>::Decode(
    View val, pike::tools::CodemodePolicy& out) {
  return sd::DecodeEnumOpt(val, out, "codemode", "invalid codemode",
                           pike::tools::ParseCodemodePolicy,
                           "off, on, or only");
}

void JsonValueCodec<pike::tools::CodemodePolicy>::Encode(
    Writer& writer, const pike::tools::CodemodePolicy& val) {
  writer.Elem(pike::tools::CodemodePolicyName(val));
}

void JsonValueCodec<pike::tools::CodemodePolicy>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kCodemodePolicyValues);
}

pike::Status JsonValueCodec<pike::session::SessionMcpMode>::Decode(
    View val, pike::session::SessionMcpMode& out) {
  return sd::DecodeEnumResult(val, out, "mcp_mode", sd::ParseSessionMcpMode);
}

void JsonValueCodec<pike::session::SessionMcpMode>::Encode(
    Writer& writer, const pike::session::SessionMcpMode& val) {
  writer.Elem(sd::SessionMcpModeName(val));
}

void JsonValueCodec<pike::session::SessionMcpMode>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kSessionMcpModeValues);
}

pike::Status JsonValueCodec<pike::tools::PolicyDisposition>::Decode(
    View val, pike::tools::PolicyDisposition& out) {
  return sd::DecodeEnumOpt(val, out, "execution policy disposition",
                           "invalid execution policy disposition",
                           pike::tools::ParsePolicyDisposition,
                           "allow, ask, or deny");
}

void JsonValueCodec<pike::tools::PolicyDisposition>::Encode(
    Writer& writer, const pike::tools::PolicyDisposition& val) {
  writer.Elem(pike::tools::PolicyDispositionName(val));
}

void JsonValueCodec<pike::tools::PolicyDisposition>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kPolicyDispositionValues);
}

pike::Status JsonValueCodec<pike::tools::ToolPolicyRule>::Decode(
    View val, pike::tools::ToolPolicyRule& out) {
  if (val.IsString()) {
    pike::tools::PolicyDisposition disp{};
    PIKE_TRY(JsonValueCodec<pike::tools::PolicyDisposition>::Decode(val, disp));
    out.disposition = disp;
    return pike::Ok();
  }
  if (!val.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected disposition string or tool policy rule object");
  }
  pike::tools::ToolPolicyRule parsed{};
  for (auto cur = val.ObjectIter(); cur.Next();) {
    const std::string_view key = cur.Key();
    const View child = cur.Value();
    if (key == "disposition") {
      if (!child.IsNull()) {
        pike::tools::PolicyDisposition disp{};
        PIKE_TRY(JsonValueCodec<pike::tools::PolicyDisposition>::Decode(child,
                                                                        disp));
        parsed.disposition = disp;
      }
    } else {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "unknown field '" + std::string{key} + "' in tool policy rule");
    }
  }
  if (!parsed.disposition.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "tool policy rule requires a disposition");
  }
  out = std::move(parsed);
  return pike::Ok();
}

void JsonValueCodec<pike::tools::ToolPolicyRule>::Encode(
    Writer& writer, const pike::tools::ToolPolicyRule& val) {
  if (val.disposition.has_value()) {
    writer.Elem(pike::tools::PolicyDispositionName(*val.disposition));
  } else {
    writer.BeginObject();
    writer.EndObject();
  }
}

void JsonValueCodec<pike::tools::ToolPolicyRule>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  if (!opts.description.empty()) {
    writer.Field("description", opts.description);
  }
  writer.BeginArray("oneOf");
  writer.BeginObject();
  sd::WriteEnumSchema(writer, FieldOptions{}, sd::kPolicyDispositionValues);
  writer.EndObject();
  writer.BeginObject();
  writer.Field("type", "object");
  writer.BeginObject("properties");
  writer.BeginObject("disposition");
  sd::WriteEnumSchema(writer, FieldOptions{}, sd::kPolicyDispositionValues);
  writer.EndObject();
  writer.EndObject();
  writer.BeginArray("required");
  writer.Elem("disposition");
  writer.EndArray();
  writer.Field("additionalProperties", false);
  writer.EndObject();
  writer.EndArray();
}

pike::Status JsonValueCodec<pike::tools::McpServerPolicyRule>::Decode(
    View val, pike::tools::McpServerPolicyRule& out) {
  pike::tools::McpServerPolicyRule rule{};
  PIKE_TRY(detail::DecodeStruct(val, rule, DecodePolicy{}, nullptr, true));
  if (!rule.read_only && !rule.mutating && rule.tool_rules.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "empty MCP server policy rule");
  }
  out = std::move(rule);
  return pike::Ok();
}

void JsonValueCodec<pike::tools::McpServerPolicyRule>::Encode(
    Writer& writer, const pike::tools::McpServerPolicyRule& val) {
  writer.BeginObject();
  detail::EncodeStructFields(writer, val);
  writer.EndObject();
}

void JsonValueCodec<pike::tools::McpServerPolicyRule>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  detail::WriteStructSchemaBody<pike::tools::McpServerPolicyRule>(
      writer, SchemaOptions{}, false, opts);
  writer.Field("minProperties", 1);
}

pike::Status JsonValueCodec<pike::tools::ExecutionPolicy>::Decode(
    View val, pike::tools::ExecutionPolicy& out) {
  sd::ExecutionPolicyWire wire{};
  PIKE_TRY(FromJson(val, wire));
  PIKE_TRY(sd::ValidatePolicyFields(val));

  pike::tools::ExecutionPolicy baseline{};
  if (wire.preset.has_value()) {
    if (*wire.preset == "full_access") {
      baseline = pike::tools::ExecutionPolicy::FullAccess();
    } else if (*wire.preset == "auto_accept_edits") {
      baseline = pike::tools::ExecutionPolicy::AutoAcceptEdits();
    } else {
      baseline = pike::tools::ExecutionPolicy::ApprovalRequired();
    }
  }
  auto policy = baseline;
  for (const auto& slot : sd::kPolicyDispositionSlots) {
    const auto& disp = wire.*(slot.wire);
    if (disp.has_value()) {
      policy.*(slot.domain) = *disp;
    } else if (!wire.preset.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "execution_policy requires a preset or all eight "
                        "category dispositions");
    }
  }
  policy.mcp_server_rules = std::move(wire.mcp_server_rules);
  policy.tool_rules = std::move(wire.tool_rules);
  // Presets constrain dispositions. The Session Channel resolves and checks
  // roots against launch authority once the working directory is known.
  PIKE_TRY(pike::tools::ValidatePolicyReplacement(baseline, policy));
  policy.extra_roots = std::move(wire.extra_roots);
  policy.extra_read_roots = std::move(wire.extra_read_roots);
  out = std::move(policy);
  return pike::Ok();
}

void JsonValueCodec<pike::tools::ExecutionPolicy>::Encode(
    Writer& writer, const pike::tools::ExecutionPolicy& val) {
  sd::ExecutionPolicyWire wire{};
  if (!val.preset.empty()) {
    wire.preset = val.preset;
  }
  for (const auto& slot : sd::kPolicyDispositionSlots) {
    wire.*(slot.wire) = val.*(slot.domain);
  }
  wire.extra_roots = val.extra_roots;
  wire.extra_read_roots = val.extra_read_roots;
  wire.mcp_server_rules = val.mcp_server_rules;
  wire.tool_rules = val.tool_rules;
  ToJson(writer, wire);
}

void JsonValueCodec<pike::tools::ExecutionPolicy>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  detail::WriteStructSchemaBody<sd::ExecutionPolicyWire>(
      writer, SchemaOptions{}, false, opts);
  writer.BeginArray("anyOf");
  writer.BeginObject();
  writer.BeginArray("required");
  writer.Elem("preset");
  writer.EndArray();
  writer.EndObject();
  writer.BeginObject();
  writer.BeginArray("required");
  for (const auto& slot : sd::kPolicyDispositionSlots) {
    writer.Elem(pike::tools::ToolCategoryName(slot.category));
  }
  writer.EndArray();
  writer.EndObject();
  writer.EndArray();
}

pike::Status JsonValueCodec<pike::tools::SessionGrantKind>::Decode(
    View val, pike::tools::SessionGrantKind& out) {
  return sd::DecodeEnumResult(val, out, "session grant kind",
                              sd::ParseSessionGrantKind);
}

void JsonValueCodec<pike::tools::SessionGrantKind>::Encode(
    Writer& writer, const pike::tools::SessionGrantKind& val) {
  writer.Elem(sd::SessionGrantKindName(val));
}

void JsonValueCodec<pike::tools::SessionGrantKind>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  sd::WriteEnumSchema(writer, opts, sd::kSessionGrantKindValues);
}

pike::Status JsonValueCodec<pike::tools::McpServerDefinition>::Decode(
    View val, pike::tools::McpServerDefinition& out) {
  sd::McpServerWire wire{};
  PIKE_TRY(FromJson(val, wire));

  PIKE_ASSIGN_OR_RETURN(const auto exposure,
                        pike::tools::ParseToolExposure(wire.exposure));
  pike::tools::McpServerDefinition def{};
  def.enabled = wire.enabled;
  def.exposure = exposure;
  def.description = std::move(wire.description);
  def.scope = pike::tools::McpConfigScope::kExplicit;
  for (const auto& [tool, exp_str] : wire.tool_exposure) {
    PIKE_ASSIGN_OR_RETURN(const auto te,
                          pike::tools::ParseToolExposure(exp_str));
    def.tool_exposure.emplace_back(tool, te);
  }

  if (wire.transport == "stdio") {
    if (wire.argv.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "stdio MCP server '" + wire.name + "' requires non-empty 'argv'");
    }
    def.transport = pike::tools::McpTransport::kStdio;
    def.stdio.name = std::move(wire.name);
    def.stdio.argv = std::move(wire.argv);
    for (auto& [k, v] : wire.env) {
      def.stdio.env.emplace_back(k, std::move(v));
    }
    def.stdio.cwd = std::move(wire.cwd);
    if (wire.initialize_timeout_ms.has_value()) {
      def.stdio.initialize_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*wire.initialize_timeout_ms)};
    }
    if (wire.request_timeout_ms.has_value()) {
      def.stdio.request_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*wire.request_timeout_ms)};
    }
  } else if (wire.transport.empty() || wire.transport == "http") {
    if (wire.url.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "http MCP server '" + wire.name + "' requires non-empty 'url'");
    }
    def.transport = pike::tools::McpTransport::kHttp;
    def.http.name = std::move(wire.name);
    def.http.url = std::move(wire.url);
    for (auto& [k, v] : wire.headers) {
      def.http.headers.emplace_back(k, std::move(v));
    }
    if (wire.initialize_timeout_ms.has_value()) {
      def.http.initialize_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*wire.initialize_timeout_ms)};
    }
    if (wire.request_timeout_ms.has_value()) {
      def.http.request_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*wire.request_timeout_ms)};
    }
  } else {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid MCP server transport '" + wire.transport +
                          "' for '" + wire.name +
                          "' (expected 'http' or 'stdio')");
  }

  out = std::move(def);
  return pike::Ok();
}

void JsonValueCodec<pike::tools::McpServerDefinition>::Encode(
    Writer& writer, const pike::tools::McpServerDefinition& val) {
  sd::McpServerWire wire{};
  wire.name = val.Name();
  wire.enabled = val.enabled;
  wire.exposure = std::string{pike::tools::ToolExposureToString(val.exposure)};
  for (const auto& [tool, exp] : val.tool_exposure) {
    wire.tool_exposure.emplace(
        tool, std::string{pike::tools::ToolExposureToString(exp)});
  }
  wire.description = val.description;
  if (val.transport == pike::tools::McpTransport::kStdio) {
    wire.transport = "stdio";
    wire.argv = val.stdio.argv;
    for (const auto& [k, v] : val.stdio.env) {
      wire.env.emplace(k, v);
    }
    wire.cwd = val.stdio.cwd;
    wire.initialize_timeout_ms =
        static_cast<std::uint64_t>(val.stdio.initialize_timeout.count());
    wire.request_timeout_ms =
        static_cast<std::uint64_t>(val.stdio.request_timeout.count());
  } else {
    wire.transport = "http";
    wire.url = val.http.url;
    for (const auto& [k, v] : val.http.headers) {
      wire.headers.emplace(k, v);
    }
    wire.initialize_timeout_ms =
        static_cast<std::uint64_t>(val.http.initialize_timeout.count());
    wire.request_timeout_ms =
        static_cast<std::uint64_t>(val.http.request_timeout.count());
  }
  ToJson(writer, wire);
}

void JsonValueCodec<pike::tools::McpServerDefinition>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  detail::WriteStructSchemaBody<sd::McpServerWire>(writer, SchemaOptions{},
                                                   false, opts);
}

pike::Status JsonValueCodec<pike::tools::ShellEnv>::Decode(
    View val, pike::tools::ShellEnv& out) {
  sd::ShellEnvWire wire{};
  PIKE_TRY(FromJson(val, wire));
  pike::tools::ShellEnv parsed{};
  parsed.env_overrides.reserve(wire.env_overrides.size());
  for (auto& [k, v] : wire.env_overrides) {
    parsed.env_overrides.emplace_back(k, std::move(v));
  }
  parsed.path_prepend = std::move(wire.path_prepend);
  out = std::move(parsed);
  return pike::Ok();
}

void JsonValueCodec<pike::tools::ShellEnv>::Encode(
    Writer& writer, const pike::tools::ShellEnv& val) {
  sd::ShellEnvWire wire{};
  for (const auto& [k, v] : val.env_overrides) {
    wire.env_overrides.emplace(k, v);
  }
  wire.path_prepend = val.path_prepend;
  ToJson(writer, wire);
}

void JsonValueCodec<pike::tools::ShellEnv>::WriteSchema(
    Writer& writer, const FieldOptions& opts) {
  detail::WriteStructSchemaBody<sd::ShellEnvWire>(writer, SchemaOptions{},
                                                  false, opts);
}

}  // namespace pike::json
