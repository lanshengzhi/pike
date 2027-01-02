#include "pike/cli/CliApp.hpp"

#include "CliUtils.hpp"
#include "ProviderSubcommands.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/cli/SessionCliCommand.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Version.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::cli {
namespace cli_app_detail {

using detail::ArgErrorStyle;
using detail::ArgKind;
using detail::ArgSpec;
using detail::ParseArgs;

struct RawCliOptions {
  std::optional<std::string> agent_dir{}, mode_arg{}, provider_arg{},
      model_arg{}, api_key_arg{}, thinking_arg{}, tui_mode_arg{},
      use_theme_arg{}, list_models_search{}, session_arg{}, session_id{},
      session_dir{}, fork_arg{}, session_name{}, system_prompt_arg{},
      max_concurrency_arg{}, daemon_socket_arg{}, daemon_key_arg{},
      codemode_mode_arg{}, hooks_arg{};
  std::optional<DaemonRoutingMode> explicit_daemon_mode{};
  std::vector<std::string> models_args{}, prompt_parts{};
  bool print_flag{false}, list_models_flag{false}, list_models_refresh{false},
      list_models_all{false}, offline_flag{false}, verbose_flag{false},
      continue_session{false}, resume_picker{false}, no_session{false},
      warm_cache_flag{false};
  pike::frontend::SessionSpec spec{};
  std::size_t agent_max_concurrency{4};
};

std::optional<DaemonRoutingMode> ParseDaemonModeValue(
    std::string_view raw) noexcept {
  if (pike::EqualsIgnoreCaseAscii(raw, "auto")) {
    return DaemonRoutingMode::kAuto;
  }
  if (pike::EqualsIgnoreCaseAscii(raw, "on")) {
    return DaemonRoutingMode::kRequire;
  }
  if (pike::EqualsIgnoreCaseAscii(raw, "off")) {
    return DaemonRoutingMode::kOff;
  }
  return std::nullopt;
}

std::vector<ArgSpec> BuildPikeSpecs(RawCliOptions* o) {
  auto b = [&](std::string_view l, std::string_view s, std::string_view d,
               bool* t) { return ArgSpec::Flag(l, t, s, d); };
  auto v = [&](std::string_view l, std::string_view s, std::string_view vn,
               std::string_view d, std::optional<std::string>* t) {
    return ArgSpec::Opt(l, t, vn, d, s);
  };
  auto m = [&](std::string_view l, std::string_view s, std::string_view vn,
               std::string_view d, std::vector<std::string>* t) {
    return ArgSpec::Multi(l, t, vn, d, s);
  };
  auto trust = [o](bool ok) {
    return [o, ok](std::string_view) -> Status {
      if (o) o->spec.project_trust_override = ok;
      return Ok();
    };
  };
  auto* sp = o ? &o->spec : nullptr;
  return {
      v("--agent-dir", "", "DIR",
        "Unified profile directory for config, credentials, sessions, and "
        "cache",
        o ? &o->agent_dir : nullptr),
      ArgSpec{.long_name = "--list-models",
              .value_name = "SEARCH",
              .description = "List available models with optional fuzzy search",
              .kind = ArgKind::kOptionalValue,
              .flag_target = o ? &o->list_models_flag : nullptr,
              .opt_target = o ? &o->list_models_search : nullptr},
      v("--provider", "", "NAME", "Provider to use or search for --model",
        o ? &o->provider_arg : nullptr),
      v("--model", "", "PATTERN",
        "Model pattern or ID (supports provider/id and :thinking)",
        o ? &o->model_arg : nullptr),
      v("--api-key", "", "KEY",
        "API key override for this run (defaults to env/store)",
        o ? &o->api_key_arg : nullptr),
      m("--models", "", "PATTERNS",
        "Comma-separated model patterns for cycling (supports globs and "
        ":thinking)",
        o ? &o->models_args : nullptr),
      v("--thinking", "", "LEVEL",
        "Set thinking level: off, minimal, low, medium, high, xhigh, max",
        o ? &o->thinking_arg : nullptr),
      v("--mode", "", "MODE",
        "Output/interaction mode: text (default) and json take prompts/stdin; "
        "host and agents read requests on stdin",
        o ? &o->mode_arg : nullptr),
      v("--max-concurrency", "", "N",
        "Maximum simultaneous tasks for --mode agents (default: 4)",
        o ? &o->max_concurrency_arg : nullptr),
      b("--warm-cache", "",
        "Warm shared prefix cache with leader turn before fanning out (--mode "
        "agents)",
        o ? &o->warm_cache_flag : nullptr),
      b("--print", "-p", "Non-interactive mode: process prompt and exit",
        o ? &o->print_flag : nullptr),
      v("--tui-mode", "", "MODE",
        "Interactive TUI mode: fullscreen (default) or regular",
        o ? &o->tui_mode_arg : nullptr),
      b("--offline", "",
        "Disable startup network operations (same as PIKE_OFFLINE=1)",
        o ? &o->offline_flag : nullptr),
      b("--verbose", "",
        "Force verbose startup (overrides quiet_startup setting)",
        o ? &o->verbose_flag : nullptr),
      b("--continue", "-c",
        "Continue the most recent session for the current directory",
        o ? &o->continue_session : nullptr),
      b("--resume", "-r", "Pick a session to resume",
        o ? &o->resume_picker : nullptr),
      b("--no-session", "", "Don't save session (ephemeral)",
        o ? &o->no_session : nullptr),
      v("--session", "", "PATH|ID",
        "Open a session by file path or full/partial ID",
        o ? &o->session_arg : nullptr),
      v("--session-id", "", "ID",
        "Use current directory's existing session with ID, creating it "
        "otherwise",
        o ? &o->session_id : nullptr),
      v("--session-dir", "", "DIR", "Directory for session storage and lookup",
        o ? &o->session_dir : nullptr),
      v("--fork", "", "PATH|ID",
        "Fork a session by file path or full/partial ID into the current "
        "directory",
        o ? &o->fork_arg : nullptr),
      v("--name", "-n", "NAME", "Set session display name",
        o ? &o->session_name : nullptr),
      b("--refresh", "",
        "Force remote model catalog refresh (with --list-models)",
        o ? &o->list_models_refresh : nullptr),
      b("--all", "", "Include inactive provider presets (with --list-models)",
        o ? &o->list_models_all : nullptr),
      m("--tools", "-t", "LIST",
        "Select active tools (comma-separated allowlist or +name/-name "
        "modifiers)",
        sp ? &sp->tools : nullptr),
      m("--exclude-tools", "-xt", "LIST",
        "Exclude tools from the active set (comma-separated)",
        sp ? &sp->exclude_tools : nullptr),
      v("--codemode-mode", "", "MODE",
        "Set codemode tool exposure mode: on (default) or only "
        "(subject to --tools)",
        o ? &o->codemode_mode_arg : nullptr),
      b("--no-builtin-tools", "-nbt",
        "Start without built-ins and keep MCP/dynamic tools",
        sp ? &sp->no_builtin_tools : nullptr),
      b("--no-tools", "-nt", "Start with no tools before applying --tools",
        sp ? &sp->no_tools : nullptr),
      b("--no-mcp", "", "Disable MCP server loading and tools",
        sp ? &sp->no_mcp : nullptr),
      v("--hooks", "", "PATH",
        "Use explicit lifecycle hooks JSON config (replaces discovery)",
        o ? &o->hooks_arg : nullptr),
      b("--no-hooks", "", "Disable all lifecycle hooks for this run",
        sp ? &sp->no_hooks : nullptr),
      v("--system-prompt", "", "TEXT|FILE",
        "Override default system prompt with text or file contents",
        o ? &o->system_prompt_arg : nullptr),
      m("--append-system-prompt", "", "TEXT|FILE",
        "Append text or file contents to the system prompt (repeatable)",
        sp ? &sp->append_system_prompt : nullptr),
      b("--no-context-files", "-nc",
        "Disable AGENTS.md and CLAUDE.md discovery and loading",
        sp ? &sp->no_context_files : nullptr),
      m("--skill", "", "PATH", "Load a skill file or directory (repeatable)",
        sp ? &sp->additional_skill_paths : nullptr),
      b("--no-skills", "-ns", "Disable skills discovery and loading",
        sp ? &sp->no_skills : nullptr),
      m("--prompt-template", "", "PATH",
        "Load a prompt template file or directory (repeatable)",
        sp ? &sp->additional_prompt_template_paths : nullptr),
      b("--no-prompt-templates", "-np",
        "Disable prompt template discovery and loading",
        sp ? &sp->no_prompt_templates : nullptr),
      m("--theme", "", "PATH", "Load a theme file or directory (repeatable)",
        sp ? &sp->additional_theme_paths : nullptr),
      v("--use-theme", "", "NAME",
        "Set the initial interactive theme for this run",
        o ? &o->use_theme_arg : nullptr),
      b("--no-themes", "", "Disable theme discovery and loading",
        sp ? &sp->no_themes : nullptr),
      ArgSpec::FlagCb(
          "--approve", trust(true), "-a",
          "Trust project-local configuration and resources for this run"),
      ArgSpec::FlagCb("--no-approve", trust(false), "-na",
                      "Ignore project-local files for this run"),
      ArgSpec{
          .long_name = "--daemon",
          .value_name = "auto|on|off",
          .description =
              "Route headless runs via running daemon (default: off; bare "
              "--daemon means auto)",
          .kind = ArgKind::kOptionalEqualsValue,
          .callback = [o](std::string_view val) -> Status {
            if (!o) return Ok();
            if (val.empty()) {
              o->explicit_daemon_mode = DaemonRoutingMode::kAuto;
              return Ok();
            }
            const auto parsed = ParseDaemonModeValue(val);
            if (!parsed) {
              return Fail(ErrorCode::kInvalidArgument,
                          StrCat({"Error: Invalid --daemon \"", val,
                                  "\". Valid values: auto, on, off"}));
            }
            o->explicit_daemon_mode = parsed;
            return Ok();
          },
      },
      ArgSpec::FlagCb(
          "--no-daemon",
          [o](std::string_view) -> Status {
            if (o) o->explicit_daemon_mode = DaemonRoutingMode::kOff;
            return Ok();
          },
          "", "Force in-process execution (overrides PIKE_DAEMON)"),
      v("--daemon-socket", "", "PATH",
        "Unix socket path for resident daemon routing",
        o ? &o->daemon_socket_arg : nullptr),
      v("--daemon-key", "", "KEY",
        "Named resident daemon session key (requires a live daemon)",
        o ? &o->daemon_key_arg : nullptr),
  };
}

std::unexpected<Error> BadArg(std::string msg) {
  return Fail(ErrorCode::kInvalidArgument, std::move(msg));
}

std::vector<std::string_view> SessionConflicts(const RawCliOptions& o,
                                               bool include_no_session) {
  std::vector<std::string_view> c;
  if (o.session_arg) c.push_back("--session");
  if (o.continue_session) c.push_back("--continue");
  if (o.resume_picker) c.push_back("--resume");
  if (include_no_session && o.no_session) c.push_back("--no-session");
  return c;
}

Status ValidateOptions(RawCliOptions& o,
                       std::optional<pike::ai::ThinkingLevel>& thinking) {
  PIKE_TRY(pike::tools::ValidateToolList(o.spec.tools));
  if (o.agent_dir && o.agent_dir->empty()) {
    return BadArg("Error: Option '--agent-dir' requires a directory");
  }
  if (o.hooks_arg && o.hooks_arg->empty()) {
    return BadArg("Error: Option '--hooks' requires a value");
  }
  if (o.hooks_arg && o.spec.no_hooks) {
    return BadArg("Error: --hooks cannot be combined with --no-hooks");
  }
  for (const auto& [name, val] : std::array<
           std::pair<std::string_view, const std::optional<std::string>*>, 6>{
           {{"--provider", &o.provider_arg},
            {"--api-key", &o.api_key_arg},
            {"--fork", &o.fork_arg},
            {"--session", &o.session_arg},
            {"--daemon-socket", &o.daemon_socket_arg},
            {"--daemon-key", &o.daemon_key_arg}}}) {
    if (*val && (*val)->empty()) {
      return BadArg(StrCat({"Error: Option '", name, "' requires a value"}));
    }
  }
  if (o.mode_arg && *o.mode_arg != "text" && *o.mode_arg != "json" &&
      *o.mode_arg != "host" && *o.mode_arg != "agents") {
    return BadArg(StrCat({"Error: Invalid --mode \"", *o.mode_arg,
                          "\". Valid values: text, json, host, agents"}));
  }
  if (o.print_flag && (o.mode_arg == "host" || o.mode_arg == "agents")) {
    return BadArg("Error: --print cannot be combined with --mode " +
                  *o.mode_arg);
  }
  if (o.max_concurrency_arg) {
    if (o.mode_arg != "agents") {
      return BadArg("Error: --max-concurrency requires --mode agents");
    }
    const auto parsed =
        detail::ParseUnsignedInt<std::uint64_t>(*o.max_concurrency_arg);
    if (!parsed || *parsed == 0) {
      return BadArg("Error: --max-concurrency requires a positive integer");
    }
    o.agent_max_concurrency = static_cast<std::size_t>(*parsed);
  }
  if (o.warm_cache_flag && o.mode_arg != "agents") {
    return BadArg("Error: --warm-cache requires --mode agents");
  }
  if (o.provider_arg && !o.model_arg) {
    return BadArg(
        "Error: --provider requires --model (for example: --provider <name> "
        "--model <pattern>)");
  }
  if (o.api_key_arg && !o.model_arg && o.models_args.empty()) {
    return BadArg(
        "Error: --api-key requires a model to be specified via --model, "
        "--provider/--model, or --models");
  }
  if (o.tui_mode_arg && *o.tui_mode_arg != "fullscreen" &&
      *o.tui_mode_arg != "regular") {
    return BadArg(StrCat({"Error: Invalid --tui-mode \"", *o.tui_mode_arg,
                          "\". Valid values: fullscreen, regular"}));
  }
  if (o.codemode_mode_arg) {
    const auto parsed_cm = pike::tools::ParseCodemodeMode(*o.codemode_mode_arg);
    if (!parsed_cm) {
      return BadArg(
          StrCat({"Error: Invalid --codemode-mode \"", *o.codemode_mode_arg,
                  "\". Valid values: on, only"}));
    }
    o.spec.codemode = *parsed_cm == pike::tools::CodemodeMode::kOnly
                          ? pike::tools::CodemodePolicy::kOnly
                          : pike::tools::CodemodePolicy::kOn;
  }
  if (o.thinking_arg) {
    thinking = pike::ai::ParseThinkingLevel(*o.thinking_arg);
    if (!thinking) {
      return BadArg(StrCat({"Error: Invalid thinking level \"", *o.thinking_arg,
                            "\". Valid values: off, minimal, low, medium, "
                            "high, xhigh, max"}));
    }
  }
  if ((o.list_models_refresh || o.list_models_all) && !o.list_models_flag) {
    return BadArg("Error: --refresh and --all require --list-models");
  }
  if (o.list_models_flag && o.api_key_arg) {
    return BadArg("Error: --api-key cannot be combined with --list-models");
  }
  if (o.fork_arg) {
    if (const auto c = SessionConflicts(o, true); !c.empty()) {
      return BadArg(StrCat({"Error: --fork cannot be combined with ",
                            detail::JoinStrings(c, ", ")}));
    }
  }
  if (o.session_id) {
    if (const auto c = SessionConflicts(o, false); !c.empty()) {
      return BadArg(StrCat({"Error: --session-id cannot be combined with ",
                            detail::JoinStrings(c, ", ")}));
    }
    if (!pike::session::IsValidSessionId(*o.session_id)) {
      return BadArg(
          "Error: Session id must be non-empty, contain only alphanumeric "
          "characters, '-', '_', and '.', and start and end with an "
          "alphanumeric character");
    }
  }
  if (o.session_name) {
    std::string trimmed{pike::TrimAscii(*o.session_name)};
    if (trimmed.empty()) {
      return BadArg("Error: --name requires a non-empty value");
    }
    o.session_name = std::move(trimmed);
  }
  return Ok();
}

Result<CliPlan> ParseSessionSubcommand(std::span<const std::string_view> tail,
                                       const CliEnvironment& env,
                                       std::optional<std::string> agent_dir) {
  auto help_plan = [&]() {
    return CliPlan{.action = CliAction::kHelp,
                   .output = FormatSessionCliHelp(),
                   .agent_dir = std::move(agent_dir)};
  };
  if (tail.empty() || tail[0] == "-h" || tail[0] == "--help") {
    return help_plan();
  }
  struct SubSpec {
    std::string_view name;
    SessionSubcommand kind;
    std::size_t min_pos, max_pos;
    std::string_view err;
  };
  constexpr std::array<SubSpec, 7> kSubs = {{
      {"list", SessionSubcommand::kList, 0, 0,
       "Error: 'pike session list' takes no positional arguments"},
      {"ls", SessionSubcommand::kList, 0, 0,
       "Error: 'pike session list' takes no positional arguments"},
      {"search", SessionSubcommand::kSearch, 1, 9999,
       "Error: 'pike session search' requires a <query>"},
      {"export", SessionSubcommand::kExport, 1, 2,
       "Error: Usage: pike session export <id|path> [output.jsonl]"},
      {"import", SessionSubcommand::kImport, 1, 1,
       "Error: Usage: pike session import <input.jsonl>"},
      {"delete", SessionSubcommand::kDelete, 1, 1,
       "Error: Usage: pike session delete <id|locator>"},
      {"rm", SessionSubcommand::kDelete, 1, 1,
       "Error: Usage: pike session delete <id|locator>"},
  }};
  const SubSpec* sub = nullptr;
  for (const auto& s : kSubs) {
    if (s.name == tail[0]) {
      sub = &s;
      break;
    }
  }
  if (!sub) {
    return BadArg(
        StrCat({"Error: Unknown 'pike session' subcommand '", tail[0],
                "' (expected list, search, export, import, or delete)"}));
  }

  SessionCliPlan splan{.subcommand = sub->kind};
  const std::array<ArgSpec, 3> specs = {{
      ArgSpec::Flag("--all", &splan.all_workspaces, "-a"),
      ArgSpec::Str("--session-dir", &splan.session_dir),
      ArgSpec::ValueCb(
          "--limit",
          [&splan](std::string_view raw) -> Status {
            const auto lim = detail::ParseUnsignedInt<std::uint64_t>(raw);
            if (!lim) {
              return BadArg(StrCat(
                  {"Error: Option '--limit' requires a non-negative integer",
                   raw.empty() ? "" : StrCat({" (got '", raw, "')"})}));
            }
            splan.limit = *lim == 0 ? 1U : static_cast<std::size_t>(*lim);
            return Ok();
          }),
  }};
  PIKE_ASSIGN_OR_RETURN(auto parsed,
                        ParseArgs(tail.subspan(1), specs,
                                  {.error_style = ArgErrorStyle::kTopLevel}));
  if (parsed.help_requested) return help_plan();

  auto& pos = parsed.positionals;
  if (pos.size() < sub->min_pos || pos.size() > sub->max_pos) {
    return BadArg(std::string{sub->err});
  }
  if (sub->kind == SessionSubcommand::kSearch) {
    splan.target = detail::JoinStrings(pos, " ");
  } else if (!pos.empty()) {
    splan.target = std::move(pos[0]);
    if (pos.size() == 2) splan.output_path = std::move(pos[1]);
  }
  return CliPlan{.action = CliAction::kSession,
                 .agent_dir = std::move(agent_dir),
                 .session_cli = std::move(splan),
                 .offline = detail::IsTruthyEnvFlag(env.env_offline)};
}

std::string OneLinePreview(std::string_view text, std::size_t max_chars) {
  std::string out;
  out.reserve(std::min(text.size(), max_chars));
  bool prev_space = false;
  for (const char ch : text) {
    if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
      if (!prev_space && !out.empty()) {
        out.push_back(' ');
        prev_space = true;
      }
      continue;
    }
    prev_space = false;
    out.push_back(ch);
    if (out.size() >= max_chars) {
      out += "...";
      break;
    }
  }
  return out;
}

void PopulateSessionOpenFields(const RawCliOptions& o,
                               pike::frontend::SessionSpec& spec) {
  using Mode = pike::session::SessionOpenSpec::Mode;
  Mode mode = Mode::kNew;
  if (o.no_session) {
    mode = Mode::kInMemory;
  } else if (o.fork_arg) {
    mode = Mode::kFork;
  } else if (o.session_arg) {
    mode = Mode::kOpen;
  } else if (o.continue_session) {
    mode = Mode::kContinue;
  } else if (o.session_id) {
    mode = Mode::kSessionId;
  }
  spec.session_mode = mode;
  spec.session_arg =
      o.fork_arg ? *o.fork_arg : o.session_arg.value_or(std::string{});
  spec.session_id = o.session_id.value_or("");
  spec.session_name = o.session_name.value_or("");
  spec.session_dir = o.session_dir.value_or("");
}

Result<DaemonRoutingMode> ResolveDaemonRouting(const RawCliOptions& o,
                                               const CliEnvironment& env,
                                               bool is_tui, bool is_agents) {
  if (is_tui || is_agents) {
    if (o.explicit_daemon_mode == DaemonRoutingMode::kRequire ||
        o.daemon_key_arg.has_value()) {
      return BadArg(
          StrCat({"Error: --daemon=on and --daemon-key cannot be used in ",
                  is_tui ? "interactive TUI" : "--mode agents", " mode"}));
    }
    return DaemonRoutingMode::kOff;
  }
  DaemonRoutingMode mode = DaemonRoutingMode::kOff;
  if (o.explicit_daemon_mode.has_value()) {
    mode = *o.explicit_daemon_mode;
  } else if (!env.env_daemon.empty()) {
    const auto parsed_env = ParseDaemonModeValue(env.env_daemon);
    if (!parsed_env) {
      return BadArg(StrCat({"Error: Invalid PIKE_DAEMON \"", env.env_daemon,
                            "\". Valid values: auto, on, off"}));
    }
    mode = *parsed_env;
  }
  if (o.daemon_key_arg.has_value() &&
      o.explicit_daemon_mode != DaemonRoutingMode::kOff) {
    mode = DaemonRoutingMode::kRequire;
  }
  return mode;
}

}  // namespace cli_app_detail

std::string FormatPikeVersion() { return StrCat({"pike ", pike::kVersion}); }

std::string FormatPikeHelp() {
  using detail::ArgKind;
  struct TopCommandDecl {
    std::string_view name;
    std::string_view subcommands;
    std::string_view summary;
  };
  const auto specs = cli_app_detail::BuildPikeSpecs(nullptr);
  const std::string provider_subs = FormatProviderSubcommandList();
  // One declaration per command drives both its Usage line and its
  // Subcommands row so the two summaries cannot drift apart.
  const std::array<TopCommandDecl, 7> commands = {{
      {"session", "list|search|export|import|delete",
       "Manage persisted sessions"},
      {"daemon", "start|status|stop|sessions|exec",
       "Run or query resident Unix-socket daemon"},
      {"generate", "",
       "Run direct single-shot or read-only investigative text generation"},
      {"probe", "",
       "Emit offline-first JSON health, provider, and Model Catalog probe"},
      {"provider", provider_subs, "Manage LLM providers and credentials"},
      {"mcp", "add|remove|list|login|logout", "Manage MCP servers"},
      {"hooks", "list", "Inspect effective Lifecycle Hooks"},
  }};

  std::string out =
      "pike — deterministic C++23 coding-agent runtime\n\n"
      "Usage:\n"
      "  pike [OPTIONS] [--] [@files...] [prompt...]\n"
      "  pike -p [OPTIONS] [--] [@files...] <prompt...>\n"
      "  pike --mode <text|json> [OPTIONS] [--] [@files...] [prompt...]\n"
      "  pike --mode host [OPTIONS]\n"
      "  pike --mode agents [OPTIONS]\n"
      "  pike --list-models [SEARCH] [--offline] [--refresh] [--all]\n";
  for (const auto& cmd : commands) {
    out += "  pike ";
    out += cmd.name;
    if (!cmd.subcommands.empty()) {
      out += ' ';
      if (cmd.subcommands.find('|') != std::string_view::npos) {
        out += '<';
        out += cmd.subcommands;
        out += '>';
      } else {
        out += cmd.subcommands;
      }
    }
    out += " [OPTIONS]\n";
  }
  out += "\nInput modes:\n";
  detail::AppendHelpRow(out, "text, json",
                        "Agent input (prompts, @files or piped stdin); text "
                        "prints last answer, json emits events");
  detail::AppendHelpRow(out, "host",
                        "Reads Host Protocol frames on stdin; no positional "
                        "prompts or -p");
  detail::AppendHelpRow(out, "agents",
                        "Reads one JSON task per line on stdin; no positional "
                        "prompts or -p");
  out +=
      "\nPike removes control sequences from terminal text. Pipes and files "
      "receive the original bytes.\n";
  out +=
      "\nOptions:\n"
      "  -h, --help                 Show this help message and exit\n"
      "  -v, --version              Print version and exit\n";
  auto fmt = [](const detail::ArgSpec& s) {
    return s.short_name.empty() ? StrCat({"    ", s.long_name})
                                : StrCat({s.short_name, ", ", s.long_name});
  };
  for (const auto& s : specs) {
    if (s.kind == ArgKind::kFlag)
      detail::AppendHelpRow(out, fmt(s), s.description);
  }
  for (const auto& s : specs) {
    if (s.kind != ArgKind::kFlag) {
      const std::string left = s.kind == ArgKind::kOptionalEqualsValue
                                   ? StrCat({fmt(s), "[=", s.value_name, "]"})
                               : s.kind == ArgKind::kOptionalValue
                                   ? StrCat({fmt(s), " [", s.value_name, "]"})
                                   : StrCat({fmt(s), " <", s.value_name, ">"});
      detail::AppendHelpRow(out, left, s.description);
    }
  }
  out += "\nSubcommands:\n";
  for (const auto& cmd : commands) {
    std::string desc{cmd.summary};
    if (!cmd.subcommands.empty()) {
      desc += " (";
      desc += cmd.subcommands;
      desc += ')';
    }
    detail::AppendHelpRow(out, cmd.name, desc);
  }
  out +=
      "\nRun 'pike <command> --help' for a subcommand's arguments and "
      "options.\n";
  return out;
}

Result<CliPlan> ParsePikeCli(int argc, const char* const* argv,
                             const CliEnvironment& env) {
  std::vector<std::string_view> args;
  if (argc > 0 && argv != nullptr) {
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      args.emplace_back(argv[i] != nullptr ? argv[i] : "");
    }
  }
  return ParsePikeCli(std::span<const std::string_view>(args), env);
}

namespace cli_app_detail {

Result<std::optional<CliPlan>> TryParseLeadingSubcommand(
    std::span<const std::string_view> args, const CliEnvironment& env) {
  std::optional<std::string> leading_agent_dir;
  std::size_t i = 1;
  while (i < args.size()) {
    if (args[i] == "--agent-dir") {
      if (i + 1 >= args.size()) {
        return BadArg("Error: Option '--agent-dir' requires a value");
      }
      leading_agent_dir = std::string{args[++i]};
    } else if (args[i].starts_with("--agent-dir=")) {
      leading_agent_dir = std::string{args[i].substr(12)};
    } else {
      break;
    }
    if (leading_agent_dir->empty()) {
      return BadArg("Error: Option '--agent-dir' requires a directory");
    }
    ++i;
  }
  if (i >= args.size() ||
      (args[i] != "mcp" && args[i] != "provider" && args[i] != "probe" &&
       args[i] != "session" && args[i] != "daemon" && args[i] != "generate" &&
       args[i] != "hooks")) {
    return std::optional<CliPlan>{std::nullopt};
  }
  const std::string_view sub = args[i];
  const auto tail = args.subspan(i + 1);
  if (sub == "hooks") {
    CliPlan plan{.action = CliAction::kHooks,
                 .agent_dir = std::move(leading_agent_dir)};
    plan.hooks_args.assign(tail.begin(), tail.end());
    return std::optional<CliPlan>{std::move(plan)};
  }
  if (sub == "mcp" || sub == "provider" || sub == "probe" || sub == "daemon" ||
      sub == "generate") {
    CliPlan plan{.action = sub == "mcp"        ? CliAction::kMcp
                           : sub == "provider" ? CliAction::kProvider
                           : sub == "probe"    ? CliAction::kProbe
                           : sub == "daemon"   ? CliAction::kDaemon
                                               : CliAction::kGenerate,
                 .agent_dir = std::move(leading_agent_dir)};
    auto& target_args = sub == "mcp"        ? plan.mcp_args
                        : sub == "provider" ? plan.provider_args
                        : sub == "probe"    ? plan.probe_args
                        : sub == "daemon"   ? plan.daemon_args
                                            : plan.generate_args;
    target_args.assign(tail.begin(), tail.end());
    return std::optional<CliPlan>{std::move(plan)};
  }
  PIKE_ASSIGN_OR_RETURN(
      CliPlan sp,
      ParseSessionSubcommand(tail, env, std::move(leading_agent_dir)));
  return std::optional<CliPlan>{std::move(sp)};
}

}  // namespace cli_app_detail

Result<CliPlan> ParsePikeCli(std::span<const std::string_view> args,
                             const CliEnvironment& env) {
  PIKE_ASSIGN_OR_RETURN(auto subplan,
                        cli_app_detail::TryParseLeadingSubcommand(args, env));
  if (subplan) {
    return std::move(*subplan);
  }

  cli_app_detail::RawCliOptions o;
  const auto specs = cli_app_detail::BuildPikeSpecs(&o);
  const auto tail =
      args.size() > 1 ? args.subspan(1) : std::span<const std::string_view>{};
  PIKE_ASSIGN_OR_RETURN(
      auto parsed,
      detail::ParseArgs(tail, specs,
                        {.allow_dashdash = true,
                         .stop_on_version = true,
                         .error_style = detail::ArgErrorStyle::kTopLevel}));
  if (parsed.help_requested || parsed.version_requested) {
    return CliPlan{.action = parsed.help_requested ? CliAction::kHelp
                                                   : CliAction::kVersion,
                   .output = parsed.help_requested ? FormatPikeHelp()
                                                   : FormatPikeVersion(),
                   .agent_dir = std::move(o.agent_dir)};
  }
  o.prompt_parts = std::move(parsed.positionals);
  const bool offline =
      o.offline_flag || detail::IsTruthyEnvFlag(env.env_offline);
  std::optional<pike::ai::ThinkingLevel> thinking;
  PIKE_TRY(cli_app_detail::ValidateOptions(o, thinking));

  if (o.list_models_flag) {
    if (o.explicit_daemon_mode == DaemonRoutingMode::kRequire ||
        o.daemon_key_arg.has_value()) {
      return cli_app_detail::BadArg(
          "Error: --daemon=on and --daemon-key cannot be used with "
          "--list-models");
    }
    CliPlan plan{.action = CliAction::kModels,
                 .agent_dir = std::move(o.agent_dir),
                 .list_models_refresh = o.list_models_refresh,
                 .list_models_all = o.list_models_all,
                 .offline = offline};
    if (o.list_models_search) {
      plan.list_models_search = std::move(o.list_models_search);
    } else if (!o.prompt_parts.empty()) {
      plan.list_models_search = detail::JoinStrings(o.prompt_parts, " ");
    }
    return plan;
  }

  const bool is_host = o.mode_arg == "host";
  const bool is_agents = o.mode_arg == "agents";
  const bool explicit_non_interactive = o.print_flag || o.mode_arg.has_value();
  const bool is_tui = !is_host && !is_agents && !explicit_non_interactive &&
                      env.stdin_tty && env.stdout_tty;
  auto fail_resume = [](std::string_view label) {
    return cli_app_detail::BadArg(StrCat(
        {"Error: --resume requires an interactive terminal; use --session "
         "<path|id> or --continue in ",
         label, " mode"}));
  };
  if (is_host || is_agents) {
    if (o.resume_picker) return fail_resume(is_host ? "host" : "agents");
    if (!o.prompt_parts.empty()) {
      return cli_app_detail::BadArg(
          std::string{"Error: --mode "} + (is_host ? "host" : "agents") +
          " reads tasks from stdin and does not accept positional prompts");
    }
  } else if (!is_tui && o.resume_picker) {
    return fail_resume(explicit_non_interactive ? "print" : "non-interactive");
  }

  PIKE_ASSIGN_OR_RETURN(
      const DaemonRoutingMode daemon_mode,
      cli_app_detail::ResolveDaemonRouting(o, env, is_tui, is_agents));

  cli_app_detail::PopulateSessionOpenFields(o, o.spec);
  if (o.system_prompt_arg)
    o.spec.system_prompt = std::move(*o.system_prompt_arg);
  if (o.hooks_arg) {
    // An agent task, a resumed session or PIKE_WORKSPACE can put the session in
    // another directory, so the path is only correct here.
    o.spec.hooks_config_path = pike::config::ResolvePath(*o.hooks_arg);
  }
  o.spec.provider = o.provider_arg.value_or("");
  o.spec.api_key = o.api_key_arg.value_or("");
  o.spec.model = o.model_arg.value_or("");
  o.spec.models = std::move(o.models_args);
  o.spec.thinking = thinking;
  o.spec.offline = offline;
  o.spec.execution_policy = pike::tools::ExecutionPolicy::FullAccess();
  o.spec.allow_interactions = is_tui || is_host;

  CliPlan plan;
  plan.action = is_host     ? CliAction::kHost
                : is_agents ? CliAction::kAgents
                : is_tui    ? CliAction::kTui
                            : CliAction::kPrint;
  plan.agent_dir = std::move(o.agent_dir);
  plan.agent_max_concurrency = o.agent_max_concurrency;
  plan.agent_warm_prefix_cache = o.warm_cache_flag;
  plan.runtime = {
      .spec = std::move(o.spec),
      .async_mcp_startup = true,
      .strict_mcp_config = plan.action == CliAction::kPrint,
      .prepare_exec_catalog = !is_tui && !is_host,
  };
  plan.prompt_parts = std::move(o.prompt_parts);
  if (is_tui) {
    plan.tui_mode = o.tui_mode_arg.value_or("");
    plan.use_theme = o.use_theme_arg.value_or("");
    plan.open_resume_picker = o.resume_picker;
  } else {
    plan.json_mode = o.mode_arg == "json";
    plan.explicit_non_interactive = is_host || explicit_non_interactive;
    plan.has_session_selection_flag =
        o.session_arg || o.fork_arg || o.continue_session || o.session_id;
  }
  plan.offline = offline;
  plan.verbose = o.verbose_flag;
  plan.daemon_mode = daemon_mode;
  if (daemon_mode != DaemonRoutingMode::kOff) {
    plan.daemon_socket = o.daemon_socket_arg.value_or("");
    plan.daemon_key = o.daemon_key_arg.value_or("");
  }
  return plan;
}

// ---- `pike session` subcommand ----

std::string FormatSessionCliHelp() {
  return "Usage:\n"
         "  pike session list [--all] [--session-dir <dir>]\n"
         "  pike session search <query> [--all] [--limit <n>] [--session-dir "
         "<dir>]\n"
         "  pike session export <id|path> [out.jsonl] [--session-dir <dir>]\n"
         "  pike session import <in.jsonl> [--session-dir <dir>]\n"
         "  pike session delete <id|locator> [--session-dir <dir>]\n";
}

int RunSessionCliCommand(const SessionCliPlan& plan) {
  auto fail = [](const Error& err) {
    detail::EmitErr(pike::FormatError(err));
    return 1;
  };
  switch (plan.subcommand) {
    case SessionSubcommand::kList: {
      auto listed =
          plan.all_workspaces
              ? pike::session::ListAllPersistedSessions(plan.session_dir)
              : pike::session::ListPersistedSessions(plan.session_dir,
                                                     plan.cwd);
      if (!listed) return fail(listed.error());
      if (listed->empty()) {
        detail::EmitOut("No persisted sessions found.");
        return 0;
      }
      std::fprintf(stdout, "%-24s %-6s %-28s %s\n", "SESSION_ID", "MSGS",
                   "WORKSPACE", "TITLE");
      for (const auto& s : *listed) {
        const std::string ws = cli_app_detail::OneLinePreview(
            frontend::TextForOutput(STDOUT_FILENO, s.cwd), 28);
        const std::string title = cli_app_detail::OneLinePreview(
            frontend::TextForOutput(STDOUT_FILENO,
                                    s.title.empty() ? "(untitled)" : s.title),
            64);
        std::fprintf(
            stdout, "%-24s %-6zu %-28s %s\n",
            frontend::TextForOutput(STDOUT_FILENO, s.session_id).c_str(),
            s.message_count, frontend::TextForOutput(STDOUT_FILENO, ws).c_str(),
            frontend::TextForOutput(STDOUT_FILENO, title).c_str());
      }
      return 0;
    }
    case SessionSubcommand::kSearch: {
      auto hits = pike::session::SearchPersistedSessions(
          plan.target, plan.all_workspaces, plan.limit, plan.cwd,
          plan.session_dir);
      if (!hits) return fail(hits.error());
      if (hits->empty()) {
        detail::EmitOut("No matching session records found.");
        return 0;
      }
      for (const auto& hit : *hits) {
        const std::string snippet = cli_app_detail::OneLinePreview(
            frontend::TextForOutput(STDOUT_FILENO, hit.snippet), 96);
        const std::string title = cli_app_detail::OneLinePreview(
            frontend::TextForOutput(
                STDOUT_FILENO, hit.title.empty() ? "(untitled)" : hit.title),
            40);
        std::fprintf(
            stdout, "%s  [%s]  %s\n  %s\n",
            frontend::TextForOutput(STDOUT_FILENO, hit.session_id).c_str(),
            frontend::TextForOutput(STDOUT_FILENO, hit.kind).c_str(),
            frontend::TextForOutput(STDOUT_FILENO, title).c_str(),
            frontend::TextForOutput(STDOUT_FILENO, snippet).c_str());
      }
      return 0;
    }
    case SessionSubcommand::kExport: {
      auto exported = pike::session::ExportSessionToJsonl(
          plan.target, plan.output_path, plan.cwd, plan.session_dir);
      if (!exported) return fail(exported.error());
      detail::EmitOut("Exported to: " + *exported);
      return 0;
    }
    case SessionSubcommand::kImport: {
      auto imported = pike::session::ImportSessionFromJsonl(
          plan.target, plan.cwd, plan.session_dir);
      if (!imported) return fail(imported.error());
      detail::EmitOut("Imported session: " + *imported);
      return 0;
    }
    case SessionSubcommand::kDelete: {
      auto deleted =
          pike::session::DeletePersistedSession(plan.target, plan.session_dir);
      if (!deleted) return fail(deleted.error());
      detail::EmitOut("Deleted session: " + plan.target);
      return 0;
    }
  }
  return 0;
}

}  // namespace pike::cli
