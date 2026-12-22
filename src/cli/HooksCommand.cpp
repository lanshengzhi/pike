#include "pike/cli/HooksCommand.hpp"

#include "CliUtils.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Diagnostics.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StrFormat.hpp"

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::cli {
namespace hooks_cli_detail {

using detail::ArgSpec;
using detail::EmitErr;
using detail::EmitOut;
using detail::ParseArgs;

constexpr std::string_view kHelpText =
    "Usage:\n"
    "  pike hooks list [--json] [--approve | --no-approve] [--hooks <path> | "
    "--no-hooks]\n\n"
    "Options:\n"
    "  --json                              Emit JSON output\n"
    "  -a, --approve                       Trust project .pike/hooks.json for "
    "this command\n"
    "  -na, --no-approve                   Ignore project .pike/hooks.json for "
    "this command\n"
    "  --hooks <path>                      Inspect explicit hooks.json "
    "instead of discovery\n"
    "  --no-hooks                          Show empty hook configuration\n";

constexpr std::array<std::string_view, 5> kEventNames{{
    "pre_tool_use",
    "post_tool_use",
    "user_prompt_submit",
    "pre_compact",
    "stop",
}};

std::string_view SeverityName(
    pike::config::DiagnosticSeverity severity) noexcept {
  switch (severity) {
    case pike::config::DiagnosticSeverity::kWarning:
      return "warning";
    case pike::config::DiagnosticSeverity::kError:
      return "error";
    case pike::config::DiagnosticSeverity::kCollision:
      return "collision";
  }
  return "warning";
}

const std::vector<pike::config::HookDefinition>& EventHooks(
    const pike::config::HooksConfig& cfg, std::string_view event) noexcept {
  if (event == "pre_tool_use") return cfg.pre_tool_use;
  if (event == "post_tool_use") return cfg.post_tool_use;
  if (event == "user_prompt_submit") return cfg.user_prompt_submit;
  if (event == "pre_compact") return cfg.pre_compact;
  return cfg.stop;
}

void WriteSandboxJson(pike::json::Writer& w,
                      const pike::config::HookSandboxConfig& sb) {
  w.BeginObject("sandbox");
  w.Field("enabled", sb.enabled);
  w.Field("allow_tmp", sb.allow_tmp);
  w.StrArrayField("writable_paths", sb.writable_paths);
  w.Field("max_memory_bytes", sb.max_memory_bytes);
  w.Field("max_processes", sb.max_processes);
  w.EndObject();
}

std::string FormatSandboxSummary(const pike::config::HookSandboxConfig& sb) {
  return pike::StrCat(
      {"enabled=", sb.enabled ? "true" : "false",
       " allow_tmp=", sb.allow_tmp ? "true" : "false", " writable_paths=[",
       detail::JoinStrings(sb.writable_paths, ","),
       "] max_memory_bytes=", std::to_string(sb.max_memory_bytes),
       " max_processes=", std::to_string(sb.max_processes)});
}

void WriteHookJson(
    pike::json::Writer& w, const pike::config::HookDefinition& h,
    const std::optional<pike::config::HookSandboxConfig>& default_sandbox) {
  w.BeginObject();
  w.Field("name", h.name);
  w.Field("source", pike::config::HookSourceName(h.source));
  w.Field("source_path", h.source_path);
  w.Field("matcher", h.matcher);
  w.StrArrayField("command", h.command);
  w.Field("timeout_ms", h.timeout_ms);
  w.Field("additional_context_limit", h.additional_context_limit);
  w.Field("on_error", pike::config::HookErrorPolicyName(h.on_error));
  w.Field("async", h.is_async);
  w.Field("status_message", h.status_message);
  w.StrMapField("env", h.env);
  WriteSandboxJson(w, pike::config::EffectiveHookSandbox(h, default_sandbox));
  w.EndObject();
}

int EmitHooksJson(const pike::config::HooksConfig& cfg,
                  const pike::config::ResolvedProjectTrust& trust,
                  std::string_view cwd, std::string_view config_dir,
                  const std::vector<pike::config::ResourceDiagnostic>& diags,
                  std::string* out, std::string* err) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("project_trust_state", trust.state);
  w.Field("project_trusted", trust.trusted);
  w.Field("cwd", cwd);
  w.Field("config_dir", config_dir);
  w.Field("max_stop_continuations", cfg.max_stop_continuations);
  WriteSandboxJson(w, cfg.sandbox.value_or(pike::config::HookSandboxConfig{}));
  w.BeginObject("hooks");
  for (std::string_view ev : kEventNames) {
    w.BeginArray(ev);
    for (const auto& h : EventHooks(cfg, ev)) {
      WriteHookJson(w, h, cfg.sandbox);
    }
    w.EndArray();
  }
  w.EndObject();
  w.BeginArray("diagnostics");
  for (const auto& d : diags) {
    w.BeginObject();
    w.Field("severity", SeverityName(d.severity));
    w.Field("scope", d.scope);
    if (!d.path.empty()) w.Field("path", d.path);
    w.Field("message", d.message);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();

  const std::string encoded = w.Finish();
  if (encoded.empty()) {
    EmitErr("Error: failed to serialize hooks list as JSON", err);
    return 1;
  }
  EmitOut(encoded, out);
  return 0;
}

void EmitHookText(
    const pike::config::HookDefinition& h,
    const std::optional<pike::config::HookSandboxConfig>& default_sandbox,
    std::string* out) {
  const pike::config::HookSandboxConfig sb =
      pike::config::EffectiveHookSandbox(h, default_sandbox);
  EmitOut(
      pike::StrCat({"  - name=", h.name,
                    " source=", pike::config::HookSourceName(h.source),
                    " matcher=", h.matcher, " timeout_ms=",
                    std::to_string(h.timeout_ms), " additional_context_limit=",
                    std::to_string(h.additional_context_limit),
                    " on_error=", pike::config::HookErrorPolicyName(h.on_error),
                    " async=", (h.is_async ? "true" : "false"),
                    " sandbox=", sb.enabled ? "enabled" : "disabled"}),
      out);
  EmitOut("    command: " + detail::JoinStrings(h.command, " "), out);
  EmitOut("    source_path: " + h.source_path, out);
  EmitOut("    sandbox: " + FormatSandboxSummary(sb), out);
  if (!h.status_message.empty()) {
    EmitOut("    status_message: " + h.status_message, out);
  }
}

void EmitHooksText(const pike::config::HooksConfig& cfg,
                   const pike::config::ResolvedProjectTrust& trust,
                   const std::vector<pike::config::ResourceDiagnostic>& diags,
                   std::string* out) {
  EmitOut("project_trust_state: " + trust.state +
              (trust.trusted ? " (project_trusted: true)"
                             : " (project_trusted: false)"),
          out);
  EmitOut(
      "max_stop_continuations: " + std::to_string(cfg.max_stop_continuations),
      out);
  EmitOut("sandbox: " + FormatSandboxSummary(cfg.sandbox.value_or(
                            pike::config::HookSandboxConfig{})),
          out);
  for (std::string_view ev : kEventNames) {
    const auto& hooks = EventHooks(cfg, ev);
    EmitOut("", out);
    EmitOut(std::string{ev} + " (" + std::to_string(hooks.size()) + "):", out);
    if (hooks.empty()) {
      EmitOut("  (none)", out);
      continue;
    }
    for (const auto& h : hooks) {
      EmitHookText(h, cfg.sandbox, out);
    }
  }
  EmitOut("", out);
  EmitOut("diagnostics (" + std::to_string(diags.size()) + "):", out);
  if (diags.empty()) {
    EmitOut("  (none)", out);
    return;
  }
  for (const auto& d : diags) {
    EmitOut("  - [" + std::string{SeverityName(d.severity)} + "] [" + d.scope +
                "] " + (d.path.empty() ? "" : d.path + ": ") + d.message,
            out);
  }
}

int CmdList(std::span<const std::string_view> args, std::string_view cwd,
            std::string_view config_dir, std::string* out, std::string* err) {
  bool json_mode = false;
  bool no_hooks = false;
  std::optional<bool> trust_override{};
  std::optional<std::string> explicit_hooks{};
  std::vector<ArgSpec> arg_specs;
  arg_specs.reserve(5);
  arg_specs.push_back(
      ArgSpec::Flag("--json", &json_mode, {}, "Emit JSON output"));
  arg_specs.push_back(
      ArgSpec::Flag("--no-hooks", &no_hooks, {}, "Disable Lifecycle Hooks"));
  arg_specs.push_back(ArgSpec::FlagCb(
      "--approve",
      [&trust_override](std::string_view) -> pike::Status {
        trust_override = true;
        return pike::Ok();
      },
      "-a", "Trust project hooks for this command"));
  arg_specs.push_back(ArgSpec::FlagCb(
      "--no-approve",
      [&trust_override](std::string_view) -> pike::Status {
        trust_override = false;
        return pike::Ok();
      },
      "-na", "Ignore project hooks for this command"));
  arg_specs.push_back(
      ArgSpec::Opt("--hooks", &explicit_hooks, "PATH", "Explicit hooks.json"));

  auto parsed = ParseArgs(args, arg_specs,
                          {.allow_equals = true, .allow_positionals = false});
  if (!parsed.has_value()) {
    EmitErr(parsed.error().message, err);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }
  if (explicit_hooks.has_value() && explicit_hooks->empty()) {
    EmitErr("Error: --hooks requires a non-empty path", err);
    return 2;
  }

  const std::string resolved_cwd = cwd.empty() ? pike::config::ResolvePath(".")
                                               : pike::config::ResolvePath(cwd);
  auto cfg_dir_res = pike::config::ResolveConfigDir(config_dir);
  if (!cfg_dir_res.has_value()) {
    EmitErr(pike::FormatError(cfg_dir_res.error()), err);
    return 1;
  }
  const std::string effective_config_dir = std::move(*cfg_dir_res);

  const auto user_settings =
      pike::config::LoadSettings(resolved_cwd, effective_config_dir, false);
  const pike::config::ResolvedProjectTrust trust =
      pike::config::ResolveProjectTrust({
          .cwd = resolved_cwd,
          .config_dir = effective_config_dir,
          .trust_override = trust_override,
          .default_project_trust = user_settings.user.default_project_trust,
          .has_ui = false,
      });

  auto loaded = pike::config::LoadHooksConfig({
      .cwd = resolved_cwd,
      .config_dir = effective_config_dir,
      .project_trusted = trust.trusted,
      .no_hooks = no_hooks,
      .explicit_path = explicit_hooks.value_or(""),
  });
  if (!loaded.has_value()) {
    EmitErr(pike::FormatError(loaded.error()), err);
    return 1;
  }

  std::vector<pike::config::ResourceDiagnostic> diags = trust.diagnostics;
  diags.insert(diags.end(), loaded->diagnostics.begin(),
               loaded->diagnostics.end());

  if (json_mode) {
    return EmitHooksJson(loaded->config, trust, resolved_cwd,
                         effective_config_dir, diags, out, err);
  }
  EmitHooksText(loaded->config, trust, diags, out);
  return 0;
}

}  // namespace hooks_cli_detail

int RunHooksCommand(std::span<const std::string_view> args,
                    std::string_view cwd, std::string_view config_dir,
                    std::string* output_capture, std::string* error_capture) {
  if (args.empty() || args[0] == "--help" || args[0] == "-h" ||
      args[0] == "help") {
    detail::EmitOut(hooks_cli_detail::kHelpText, output_capture);
    return 0;
  }
  if (args[0] == "list") {
    return hooks_cli_detail::CmdList(args.subspan(1), cwd, config_dir,
                                     output_capture, error_capture);
  }
  detail::EmitErr(pike::StrCat({"Error: unknown hooks subcommand '", args[0],
                                "'\n", hooks_cli_detail::kHelpText}),
                  error_capture);
  return 2;
}

}  // namespace pike::cli
