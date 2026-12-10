#include "pike/frontend/SessionSpec.hpp"

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::frontend {
namespace spec_detail {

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

[[nodiscard]] pike::Result<pike::tools::PolicyDisposition>
ParseRequiredDisposition(std::string_view field, std::string_view raw) {
  const auto parsed = pike::tools::ParsePolicyDisposition(raw);
  if (!parsed.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid execution policy disposition for '" +
                          std::string{field} + "': '" + std::string{raw} +
                          "' (expected allow, ask, or deny)");
  }
  return *parsed;
}

[[nodiscard]] McpServerSpec EncodeMcpServerSpec(
    const pike::tools::McpServerDefinition& def) {
  McpServerSpec out{};
  out.name = def.Name();
  out.enabled = def.enabled;
  out.exposure = std::string{pike::tools::ToolExposureToString(def.exposure)};
  for (const auto& [tool, exp] : def.tool_exposure) {
    out.tool_exposure.emplace(
        tool, std::string{pike::tools::ToolExposureToString(exp)});
  }
  out.description = def.description;
  if (def.transport == pike::tools::McpTransport::kStdio) {
    out.transport = "stdio";
    out.argv = def.stdio.argv;
    for (const auto& [k, v] : def.stdio.env) {
      out.env.emplace(k, v);
    }
    out.cwd = def.stdio.cwd;
    out.initialize_timeout_ms =
        static_cast<std::uint64_t>(def.stdio.initialize_timeout.count());
    out.request_timeout_ms =
        static_cast<std::uint64_t>(def.stdio.request_timeout.count());
  } else {
    out.transport = "http";
    out.url = def.http.url;
    for (const auto& [k, v] : def.http.headers) {
      out.headers.emplace(k, v);
    }
    out.initialize_timeout_ms =
        static_cast<std::uint64_t>(def.http.initialize_timeout.count());
    out.request_timeout_ms =
        static_cast<std::uint64_t>(def.http.request_timeout.count());
  }
  return out;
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

pike::Result<pike::tools::ExecutionPolicy> DecodeExecutionPolicySpec(
    const ExecutionPolicySpec& spec) {
  pike::tools::ExecutionPolicy policy =
      pike::tools::ExecutionPolicy::FullAccess();
  if (spec.preset.has_value() && !spec.preset->empty()) {
    if (*spec.preset == "full_access") {
      policy = pike::tools::ExecutionPolicy::FullAccess();
    } else if (*spec.preset == "auto_accept_edits") {
      policy = pike::tools::ExecutionPolicy::AutoAcceptEdits();
    } else if (*spec.preset == "approval_required") {
      policy = pike::tools::ExecutionPolicy::ApprovalRequired();
    } else {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid execution_policy preset '" + *spec.preset +
                            "' (expected full_access, auto_accept_edits, or "
                            "approval_required)");
    }
  }
  auto apply_disp = [](const std::optional<std::string>& raw,
                       std::string_view name,
                       pike::tools::PolicyDisposition& dst) -> pike::Status {
    if (!raw.has_value()) return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(dst,
                          spec_detail::ParseRequiredDisposition(name, *raw));
    return pike::Ok();
  };
  PIKE_TRY(
      apply_disp(spec.read_workspace, "read_workspace", policy.read_workspace));
  PIKE_TRY(apply_disp(spec.read_outside_workspace, "read_outside_workspace",
                      policy.read_outside_workspace));
  PIKE_TRY(
      apply_disp(spec.edit_workspace, "edit_workspace", policy.edit_workspace));
  PIKE_TRY(apply_disp(spec.edit_outside_workspace, "edit_outside_workspace",
                      policy.edit_outside_workspace));
  PIKE_TRY(apply_disp(spec.bash, "bash", policy.bash));
  PIKE_TRY(
      apply_disp(spec.mcp_read_only, "mcp_read_only", policy.mcp_read_only));
  PIKE_TRY(apply_disp(spec.mcp_mutating, "mcp_mutating", policy.mcp_mutating));
  PIKE_TRY(
      apply_disp(spec.other_dynamic, "other_dynamic", policy.other_dynamic));

  policy.extra_roots = spec.extra_roots;
  for (const auto& [server, rule_spec] : spec.mcp_server_rules) {
    pike::tools::McpServerPolicyRule rule{};
    rule.allow_in_plan_mode = rule_spec.allow_in_plan_mode;
    if (rule_spec.read_only.has_value()) {
      PIKE_ASSIGN_OR_RETURN(rule.read_only,
                            spec_detail::ParseRequiredDisposition(
                                "mcp_server_rules." + server + ".read_only",
                                *rule_spec.read_only));
    }
    if (rule_spec.mutating.has_value()) {
      PIKE_ASSIGN_OR_RETURN(
          rule.mutating,
          spec_detail::ParseRequiredDisposition(
              "mcp_server_rules." + server + ".mutating", *rule_spec.mutating));
    }
    for (const auto& [tool, tr_spec] : rule_spec.tool_rules) {
      pike::tools::ToolPolicyRule tr{};
      tr.allow_in_plan_mode = tr_spec.allow_in_plan_mode;
      if (tr_spec.disposition.has_value()) {
        PIKE_ASSIGN_OR_RETURN(
            tr.disposition,
            spec_detail::ParseRequiredDisposition(
                "mcp_server_rules." + server + ".tool_rules." + tool,
                *tr_spec.disposition));
      }
      rule.tool_rules.emplace(tool, tr);
    }
    policy.mcp_server_rules.emplace(server, std::move(rule));
  }
  for (const auto& [tool, tr_spec] : spec.tool_rules) {
    pike::tools::ToolPolicyRule tr{};
    tr.allow_in_plan_mode = tr_spec.allow_in_plan_mode;
    if (tr_spec.disposition.has_value()) {
      PIKE_ASSIGN_OR_RETURN(tr.disposition,
                            spec_detail::ParseRequiredDisposition(
                                "tool_rules." + tool, *tr_spec.disposition));
    }
    policy.tool_rules.emplace(tool, tr);
  }
  return policy;
}

ExecutionPolicySpec EncodeExecutionPolicySpec(
    const pike::tools::ExecutionPolicy& policy) {
  ExecutionPolicySpec spec{};
  if (!policy.preset.empty()) {
    spec.preset = policy.preset;
  }
  spec.read_workspace =
      std::string{pike::tools::PolicyDispositionName(policy.read_workspace)};
  spec.read_outside_workspace = std::string{
      pike::tools::PolicyDispositionName(policy.read_outside_workspace)};
  spec.edit_workspace =
      std::string{pike::tools::PolicyDispositionName(policy.edit_workspace)};
  spec.edit_outside_workspace = std::string{
      pike::tools::PolicyDispositionName(policy.edit_outside_workspace)};
  spec.bash = std::string{pike::tools::PolicyDispositionName(policy.bash)};
  spec.mcp_read_only =
      std::string{pike::tools::PolicyDispositionName(policy.mcp_read_only)};
  spec.mcp_mutating =
      std::string{pike::tools::PolicyDispositionName(policy.mcp_mutating)};
  spec.other_dynamic =
      std::string{pike::tools::PolicyDispositionName(policy.other_dynamic)};
  spec.extra_roots = policy.extra_roots;
  for (const auto& [server, rule] : policy.mcp_server_rules) {
    McpServerPolicyRuleSpec rule_spec{};
    rule_spec.allow_in_plan_mode = rule.allow_in_plan_mode;
    if (rule.read_only.has_value()) {
      rule_spec.read_only =
          std::string{pike::tools::PolicyDispositionName(*rule.read_only)};
    }
    if (rule.mutating.has_value()) {
      rule_spec.mutating =
          std::string{pike::tools::PolicyDispositionName(*rule.mutating)};
    }
    for (const auto& [tool, tr] : rule.tool_rules) {
      ToolPolicyRuleSpec tr_spec{};
      tr_spec.allow_in_plan_mode = tr.allow_in_plan_mode;
      if (tr.disposition.has_value()) {
        tr_spec.disposition =
            std::string{pike::tools::PolicyDispositionName(*tr.disposition)};
      }
      rule_spec.tool_rules.emplace(tool, std::move(tr_spec));
    }
    spec.mcp_server_rules.emplace(server, std::move(rule_spec));
  }
  for (const auto& [tool, tr] : policy.tool_rules) {
    ToolPolicyRuleSpec tr_spec{};
    tr_spec.allow_in_plan_mode = tr.allow_in_plan_mode;
    if (tr.disposition.has_value()) {
      tr_spec.disposition =
          std::string{pike::tools::PolicyDispositionName(*tr.disposition)};
    }
    spec.tool_rules.emplace(tool, std::move(tr_spec));
  }
  return spec;
}

pike::Result<pike::tools::SessionGrant> DecodeSessionGrantSpec(
    const SessionGrantSpec& spec) {
  PIKE_ASSIGN_OR_RETURN(const auto kind,
                        spec_detail::ParseSessionGrantKind(spec.kind));
  return pike::tools::SessionGrant{
      .kind = kind,
      .directory = spec.directory,
      .mcp_server = spec.mcp_server,
      .tool_name = spec.tool_name,
      .label = spec.label,
  };
}

SessionGrantSpec EncodeSessionGrantSpec(
    const pike::tools::SessionGrant& grant) {
  return SessionGrantSpec{
      .kind = std::string{spec_detail::SessionGrantKindName(grant.kind)},
      .directory = grant.directory,
      .mcp_server = grant.mcp_server,
      .tool_name = grant.tool_name,
      .label = grant.label,
  };
}

pike::Result<pike::tools::McpServerDefinition> DecodeMcpServerSpec(
    const McpServerSpec& spec) {
  if (spec.name.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "MCP server spec requires non-empty 'name'");
  }
  PIKE_ASSIGN_OR_RETURN(const auto exposure,
                        pike::tools::ParseToolExposure(spec.exposure));
  pike::tools::McpServerDefinition def{};
  def.enabled = spec.enabled;
  def.exposure = exposure;
  def.description = spec.description;
  def.scope = pike::tools::McpConfigScope::kExplicit;
  for (const auto& [tool, exp_str] : spec.tool_exposure) {
    PIKE_ASSIGN_OR_RETURN(const auto te,
                          pike::tools::ParseToolExposure(exp_str));
    def.tool_exposure.emplace_back(tool, te);
  }
  if (spec.transport == "stdio") {
    if (spec.argv.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "stdio MCP server '" + spec.name + "' requires non-empty 'argv'");
    }
    def.transport = pike::tools::McpTransport::kStdio;
    def.stdio.name = spec.name;
    def.stdio.argv = spec.argv;
    for (const auto& [k, v] : spec.env) {
      def.stdio.env.emplace_back(k, v);
    }
    def.stdio.cwd = spec.cwd;
    if (spec.initialize_timeout_ms.has_value()) {
      def.stdio.initialize_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*spec.initialize_timeout_ms)};
    }
    if (spec.request_timeout_ms.has_value()) {
      def.stdio.request_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*spec.request_timeout_ms)};
    }
  } else if (spec.transport.empty() || spec.transport == "http") {
    if (spec.url.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "http MCP server '" + spec.name + "' requires non-empty 'url'");
    }
    def.transport = pike::tools::McpTransport::kHttp;
    def.http.name = spec.name;
    def.http.url = spec.url;
    for (const auto& [k, v] : spec.headers) {
      def.http.headers.emplace_back(k, v);
    }
    if (spec.initialize_timeout_ms.has_value()) {
      def.http.initialize_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*spec.initialize_timeout_ms)};
    }
    if (spec.request_timeout_ms.has_value()) {
      def.http.request_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*spec.request_timeout_ms)};
    }
  } else {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid MCP server transport '" + spec.transport +
                          "' for '" + spec.name +
                          "' (expected 'http' or 'stdio')");
  }
  return def;
}

SessionSpec SessionSpec::FromChannelOptions(
    const SessionChannel::Options& options) {
  SessionSpec spec{};
  spec.session_mode =
      std::string{spec_detail::SessionOpenModeName(options.session.mode)};
  if (!options.session.session_arg.empty()) {
    spec.session_arg =
        options.session.session_arg.ends_with(".jsonl")
            ? pike::config::ResolvePath(options.session.session_arg)
            : options.session.session_arg;
  }
  spec.session_id = options.session.session_id;
  if (!options.session.session_dir.empty()) {
    spec.session_dir = pike::config::ResolvePath(options.session.session_dir);
  }
  spec.session_name = options.session.name;
  if (!options.session.cwd.empty()) {
    spec.cwd = pike::config::ResolvePath(options.session.cwd);
  } else if (!options.resources.cwd.empty()) {
    spec.cwd = pike::config::ResolvePath(options.resources.cwd);
  } else {
    std::error_code ec;
    const auto cur = std::filesystem::current_path(ec);
    if (!ec && !cur.empty()) {
      spec.cwd = pike::config::ResolvePath(cur.string());
    }
  }
  spec.config_dir = options.resources.config_dir;

  spec.provider = options.provider_override;
  spec.api_key = options.api_key_override;
  spec.model = options.model_pattern;
  spec.models = options.model_scope_patterns;
  if (options.thinking_level.has_value()) {
    spec.thinking =
        std::string{pike::ai::ThinkingLevelName(*options.thinking_level)};
  }
  if (options.cache_retention.has_value()) {
    spec.cache_retention =
        std::string{pike::ai::CacheRetentionName(*options.cache_retention)};
  }
  if (options.prompt_cache_scope.has_value()) {
    spec.prompt_cache_scope = std::string{
        pike::ai::PromptCacheScopeName(*options.prompt_cache_scope)};
  }
  if (options.codemode.has_value()) {
    spec.codemode =
        std::string{pike::tools::CodemodePolicyName(*options.codemode)};
  } else if (options.tools.codemode_mode.has_value()) {
    spec.codemode = std::string{
        pike::tools::CodemodeModeName(*options.tools.codemode_mode)};
  }

  spec.tools = options.tools.tools;
  spec.exclude_tools = options.tools.exclude_tools;
  spec.no_builtin_tools = options.tools.no_builtin_tools;
  spec.no_tools = options.tools.no_tools;
  spec.no_mcp = options.tools.no_mcp;
  spec.background_tasks = options.background_tasks_enabled;
  spec.offline = options.offline;

  spec.execution_policy = EncodeExecutionPolicySpec(options.execution_policy);
  spec.allow_interactions = options.allow_interactions;
  spec.plan_mode = options.plan_mode;

  spec.project_trust_override = options.resources.project_trust_override;
  spec.no_context_files = options.resources.no_context_files;
  spec.system_prompt = options.resources.system_prompt;
  spec.append_system_prompt = options.resources.append_system_prompt;
  spec.no_skills = options.resources.no_skills;
  spec.additional_skill_paths = options.resources.additional_skill_paths;
  spec.disabled_skills = options.resources.disabled_skills;
  spec.no_prompt_templates = options.resources.no_prompt_templates;
  spec.additional_prompt_template_paths =
      options.resources.additional_prompt_template_paths;
  spec.no_themes = options.resources.no_themes;
  spec.additional_theme_paths = options.resources.additional_theme_paths;

  if (options.mcp_mode.has_value()) {
    spec.mcp_mode =
        std::string{spec_detail::SessionMcpModeName(*options.mcp_mode)};
  }
  spec.explicit_mcp_servers.reserve(options.explicit_mcp_servers.size());
  for (const auto& srv : options.explicit_mcp_servers) {
    spec.explicit_mcp_servers.push_back(spec_detail::EncodeMcpServerSpec(srv));
  }
  spec.host_instructions = options.host_instructions;
  spec.host_system_suffix = options.host_system_suffix;
  for (const auto& [k, v] : options.shell_env.env_overrides) {
    spec.shell_env.env_overrides.emplace(k, v);
  }
  spec.shell_env.path_prepend = options.shell_env.path_prepend;
  return spec;
}

pike::Result<SessionChannel::Options> SessionSpec::ToChannelOptions(
    const SessionChannel::Options& base) const {
  PIKE_TRY(ParseHistoryProjection(history_projection));
  SessionChannel::Options opts = base;

  PIKE_ASSIGN_OR_RETURN(opts.session.mode,
                        spec_detail::ParseSessionOpenMode(session_mode));
  opts.session.session_arg = session_arg;
  opts.session.session_id = session_id;
  opts.session.session_dir = session_dir;
  opts.session.name = session_name;
  if (!cwd.empty()) {
    opts.session.cwd = cwd;
    opts.resources.cwd = cwd;
  }
  if (!config_dir.empty()) {
    opts.resources.config_dir = config_dir;
  }

  if (!provider.empty()) {
    opts.provider_override = provider;
  }
  if (!api_key.empty()) {
    opts.api_key_override = api_key;
  }
  if (!model.empty()) {
    opts.model_pattern = model;
  }
  if (!models.empty()) {
    opts.model_scope_patterns = models;
  }
  if (thinking.has_value()) {
    const auto parsed = pike::ai::ParseThinkingLevel(*thinking);
    if (!parsed.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid thinking level '" + *thinking + "'");
    }
    opts.thinking_level = parsed;
  }
  if (cache_retention.has_value()) {
    const auto parsed = pike::ai::ParseCacheRetention(*cache_retention);
    if (!parsed.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid cache_retention '" + *cache_retention + "'");
    }
    opts.cache_retention = parsed;
  }
  if (prompt_cache_scope.has_value()) {
    const auto parsed = pike::ai::ParsePromptCacheScope(*prompt_cache_scope);
    if (!parsed.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "invalid prompt_cache_scope '" + *prompt_cache_scope + "'");
    }
    opts.prompt_cache_scope = parsed;
  }
  if (codemode.has_value()) {
    const auto parsed = pike::tools::ParseCodemodePolicy(*codemode);
    if (!parsed.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "invalid codemode '" + *codemode + "' (expected off, on, or only)");
    }
    opts.codemode = parsed;
  }

  opts.tools.tools = tools;
  opts.tools.exclude_tools = exclude_tools;
  opts.tools.codemode_mode.reset();
  opts.tools.no_builtin_tools = no_builtin_tools;
  opts.tools.no_tools = no_tools;
  opts.tools.no_mcp = no_mcp;
  opts.background_tasks_enabled = background_tasks;
  opts.offline = offline;

  if (execution_policy.has_value()) {
    PIKE_ASSIGN_OR_RETURN(opts.execution_policy,
                          DecodeExecutionPolicySpec(*execution_policy));
  }
  opts.allow_interactions = allow_interactions;
  opts.plan_mode = plan_mode;

  opts.resources.project_trust_override = project_trust_override;
  opts.resources.no_context_files = no_context_files;
  opts.resources.system_prompt = system_prompt;
  opts.resources.append_system_prompt = append_system_prompt;
  opts.resources.no_skills = no_skills;
  opts.resources.additional_skill_paths = additional_skill_paths;
  opts.resources.disabled_skills = disabled_skills;
  opts.resources.no_prompt_templates = no_prompt_templates;
  opts.resources.additional_prompt_template_paths =
      additional_prompt_template_paths;
  opts.resources.no_themes = no_themes;
  opts.resources.additional_theme_paths = additional_theme_paths;

  if (mcp_mode.has_value()) {
    PIKE_ASSIGN_OR_RETURN(opts.mcp_mode,
                          spec_detail::ParseSessionMcpMode(*mcp_mode));
  }
  opts.explicit_mcp_servers.clear();
  opts.explicit_mcp_servers.reserve(explicit_mcp_servers.size());
  for (const auto& srv : explicit_mcp_servers) {
    PIKE_ASSIGN_OR_RETURN(auto decoded, DecodeMcpServerSpec(srv));
    opts.explicit_mcp_servers.push_back(std::move(decoded));
  }
  opts.host_instructions = host_instructions;
  opts.host_system_suffix = host_system_suffix;
  opts.shell_env.env_overrides.clear();
  for (const auto& [k, v] : shell_env.env_overrides) {
    opts.shell_env.env_overrides.emplace_back(k, v);
  }
  opts.shell_env.path_prepend = shell_env.path_prepend;
  return opts;
}

pike::Result<std::unique_ptr<SessionChannel>> OpenSessionChannelFromSpec(
    const SessionSpec& spec, const SessionChannel::Options& base,
    SessionChannel::OAuthPromptCallback on_oauth,
    pike::tools::McpAuthRefreshCallback on_auth_refresh) {
  PIKE_ASSIGN_OR_RETURN(auto opts, spec.ToChannelOptions(base));
  if (on_auth_refresh) {
    opts.on_mcp_auth_refresh = std::move(on_auth_refresh);
  }
  return SessionChannel::Open(std::move(opts), std::move(on_oauth));
}

}  // namespace pike::frontend
