#include "pike/cli/CliApp.hpp"

#include "CliUtils.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Version.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::cli {
namespace {

using detail::ArgErrorStyle;
using detail::ArgKind;
using detail::ArgSpec;
using detail::ParseArgs;

struct RawCliOptions {
  std::optional<std::string> agent_dir{}, mode_arg{}, provider_arg{},
      model_arg{}, api_key_arg{}, thinking_arg{}, tui_mode_arg{},
      use_theme_arg{}, list_models_search{}, session_arg{}, session_id{},
      session_dir{}, fork_arg{}, session_name{}, system_prompt_arg{};
  std::vector<std::string> models_args{}, prompt_parts{};
  bool print_flag{false}, list_models_flag{false}, list_models_refresh{false},
      list_models_all{false}, offline_flag{false}, verbose_flag{false},
      continue_session{false}, resume_picker{false}, no_session{false};
  pike::config::ResourceLoaderOptions resources{};
  pike::frontend::SessionChannel::ToolFlags tool_flags{};
};

std::vector<ArgSpec> BuildPikeSpecs(RawCliOptions* o) {
  auto b = [&](std::string_view l, std::string_view s, std::string_view d,
               bool* target) { return ArgSpec::Flag(l, target, s, d); };
  auto v = [&](std::string_view l, std::string_view s, std::string_view vn,
               std::string_view d, std::optional<std::string>* target) {
    return ArgSpec::Opt(l, target, vn, d, s);
  };
  auto m = [&](std::string_view l, std::string_view s, std::string_view vn,
               std::string_view d, std::vector<std::string>* target) {
    return ArgSpec::Multi(l, target, vn, d, s);
  };
  auto trust = [o](bool ok) {
    return [o, ok](std::string_view) -> Status {
      if (o) o->resources.project_trust_override = ok;
      return Ok();
    };
  };
  auto* r = o ? &o->resources : nullptr;
  auto* t = o ? &o->tool_flags : nullptr;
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
        "Output/interaction mode: text (default), json, or rpc",
        o ? &o->mode_arg : nullptr),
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
        t ? &t->tools : nullptr),
      m("--exclude-tools", "-xt", "LIST",
        "Exclude tools from the active set (comma-separated)",
        t ? &t->exclude_tools : nullptr),
      b("--no-builtin-tools", "-nbt",
        "Disable built-in tools while keeping MCP/dynamic tools",
        t ? &t->no_builtin_tools : nullptr),
      b("--no-tools", "-nt", "Disable all tools", t ? &t->no_tools : nullptr),
      b("--no-mcp", "", "Disable MCP server loading and tools",
        t ? &t->no_mcp : nullptr),
      v("--system-prompt", "", "TEXT|FILE",
        "Override default system prompt with text or file contents",
        o ? &o->system_prompt_arg : nullptr),
      m("--append-system-prompt", "", "TEXT|FILE",
        "Append text or file contents to the system prompt (repeatable)",
        r ? &r->append_system_prompt : nullptr),
      b("--no-context-files", "-nc",
        "Disable AGENTS.md and CLAUDE.md discovery and loading",
        r ? &r->no_context_files : nullptr),
      m("--skill", "", "PATH", "Load a skill file or directory (repeatable)",
        r ? &r->additional_skill_paths : nullptr),
      b("--no-skills", "-ns", "Disable skills discovery and loading",
        r ? &r->no_skills : nullptr),
      m("--prompt-template", "", "PATH",
        "Load a prompt template file or directory (repeatable)",
        r ? &r->additional_prompt_template_paths : nullptr),
      b("--no-prompt-templates", "-np",
        "Disable prompt template discovery and loading",
        r ? &r->no_prompt_templates : nullptr),
      m("--theme", "", "PATH", "Load a theme file or directory (repeatable)",
        r ? &r->additional_theme_paths : nullptr),
      v("--use-theme", "", "NAME",
        "Set the initial interactive theme for this run",
        o ? &o->use_theme_arg : nullptr),
      b("--no-themes", "", "Disable theme discovery and loading",
        r ? &r->no_themes : nullptr),
      ArgSpec::FlagCb(
          "--approve", trust(true), "-a",
          "Trust project-local configuration and resources for this run"),
      ArgSpec::FlagCb("--no-approve", trust(false), "-na",
                      "Ignore project-local files for this run"),
  };
}

std::unexpected<Error> BadArg(std::string msg) {
  return Fail(ErrorCode::kInvalidArgument, std::move(msg));
}

struct LeadingSubcommand {
  std::size_t index{0};
  std::optional<std::string> agent_dir{};
};

Result<std::optional<LeadingSubcommand>> ExtractLeadingSubcommand(
    std::span<const std::string_view> args) {
  std::optional<std::string> agent_dir;
  std::size_t i = 1;
  while (i < args.size()) {
    if (args[i] == "--agent-dir") {
      if (i + 1 >= args.size()) {
        return BadArg("Error: Option '--agent-dir' requires a value");
      }
      agent_dir = std::string{args[++i]};
    } else if (args[i].starts_with("--agent-dir=")) {
      agent_dir = std::string{args[i].substr(12)};
    } else {
      break;
    }
    if (agent_dir->empty()) {
      return BadArg("Error: Option '--agent-dir' requires a directory");
    }
    ++i;
  }
  if (i < args.size() &&
      (args[i] == "mcp" || args[i] == "provider" || args[i] == "session")) {
    return LeadingSubcommand{.index = i, .agent_dir = std::move(agent_dir)};
  }
  return std::nullopt;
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
  if (o.agent_dir && o.agent_dir->empty()) {
    return BadArg("Error: Option '--agent-dir' requires a directory");
  }
  for (const auto& [name, val] : std::array<
           std::pair<std::string_view, const std::optional<std::string>*>, 4>{
           {{"--provider", &o.provider_arg},
            {"--api-key", &o.api_key_arg},
            {"--fork", &o.fork_arg},
            {"--session", &o.session_arg}}}) {
    if (*val && (*val)->empty()) {
      return BadArg(StrCat({"Error: Option '", name, "' requires a value"}));
    }
  }
  if (o.mode_arg && *o.mode_arg != "text" && *o.mode_arg != "json" &&
      *o.mode_arg != "rpc") {
    return BadArg(StrCat({"Error: Invalid --mode \"", *o.mode_arg,
                          "\". Valid values: text, json, rpc"}));
  }
  if (o.print_flag && o.mode_arg == "rpc") {
    return BadArg("Error: --print cannot be combined with --mode rpc");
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
    if (trimmed.empty())
      return BadArg("Error: --name requires a non-empty value");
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
  if (tail.empty() || tail[0] == "-h" || tail[0] == "--help")
    return help_plan();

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
  for (const SubSpec& s : kSubs) {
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
  auto parse_limit = [&splan](std::string_view raw) -> Status {
    const auto lim = detail::ParseUnsignedInt<std::uint64_t>(raw);
    if (!lim) {
      return BadArg(
          StrCat({"Error: Option '--limit' requires a non-negative integer",
                  raw.empty() ? "" : StrCat({" (got '", raw, "')"})}));
    }
    splan.limit = *lim == 0 ? 1U : static_cast<std::size_t>(*lim);
    return Ok();
  };
  const std::array<ArgSpec, 3> specs = {{
      ArgSpec::Flag("--all", &splan.all_workspaces, "-a"),
      ArgSpec::Str("--session-dir", &splan.session_dir),
      ArgSpec::ValueCb("--limit", parse_limit),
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

}  // namespace

std::string FormatPikeVersion() { return StrCat({"pike ", pike::kVersion}); }

std::string FormatPikeHelp() {
  const std::vector<ArgSpec> specs = BuildPikeSpecs(nullptr);
  std::string out =
      "pike — deterministic C++23 coding-agent runtime\n\n"
      "Usage:\n"
      "  pike [OPTIONS] [--] [@files...] [prompt...]\n"
      "  pike -p [OPTIONS] [--] [@files...] <prompt...>\n"
      "  pike --mode <text|json|rpc> [OPTIONS] [prompt...]\n"
      "  pike --list-models [SEARCH] [--offline] [--refresh] [--all]\n"
      "  pike session <list|search|export|import|delete> [OPTIONS]\n"
      "  pike provider <list|add|remove|login|logout|test>\n"
      "  pike mcp <add|remove|list|login|logout>\n\n"
      "Options:\n"
      "  -h, --help                 Show this help message and exit\n"
      "  -v, --version              Print version and exit\n";
  auto fmt = [](const ArgSpec& s) {
    return s.short_name.empty() ? StrCat({"    ", s.long_name})
                                : StrCat({s.short_name, ", ", s.long_name});
  };
  for (const ArgSpec& s : specs) {
    if (s.kind == ArgKind::kFlag)
      detail::AppendHelpRow(out, fmt(s), s.description);
  }
  for (const ArgSpec& s : specs) {
    if (s.kind != ArgKind::kFlag) {
      const bool opt = s.kind == ArgKind::kOptionalValue;
      detail::AppendHelpRow(
          out,
          StrCat({fmt(s), opt ? " [" : " <", s.value_name, opt ? "]" : ">"}),
          s.description);
    }
  }
  out += "\nSubcommands:\n";
  detail::AppendHelpRow(
      out, "session",
      "Manage persisted sessions (list|search|export|import|delete)");
  detail::AppendHelpRow(
      out, "provider",
      "Manage LLM providers and credentials (list|add|remove|login|logout|"
      "test)");
  detail::AppendHelpRow(out, "mcp",
                        "Manage MCP servers (add|remove|list|login|logout)");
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

Result<CliPlan> ParsePikeCli(std::span<const std::string_view> args,
                             const CliEnvironment& env) {
  PIKE_ASSIGN_OR_RETURN(auto leading, ExtractLeadingSubcommand(args));
  if (leading) {
    const std::string_view sub = args[leading->index];
    const auto tail = args.subspan(leading->index + 1);
    if (sub == "mcp" || sub == "provider") {
      CliPlan plan{
          .action = sub == "mcp" ? CliAction::kMcp : CliAction::kProvider,
          .agent_dir = std::move(leading->agent_dir)};
      (sub == "mcp" ? plan.mcp_args : plan.provider_args)
          .assign(tail.begin(), tail.end());
      return plan;
    }
    return ParseSessionSubcommand(tail, env, std::move(leading->agent_dir));
  }

  RawCliOptions o;
  const std::vector<ArgSpec> specs = BuildPikeSpecs(&o);
  const auto tail =
      args.size() > 1 ? args.subspan(1) : std::span<const std::string_view>{};
  PIKE_ASSIGN_OR_RETURN(auto parsed,
                        ParseArgs(tail, specs,
                                  {.allow_dashdash = true,
                                   .stop_on_version = true,
                                   .error_style = ArgErrorStyle::kTopLevel}));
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
  PIKE_TRY(ValidateOptions(o, thinking));

  if (o.list_models_flag) {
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

  const bool is_rpc = o.mode_arg == "rpc";
  const bool explicit_non_interactive = o.print_flag || o.mode_arg.has_value();
  const bool is_tui =
      !is_rpc && !explicit_non_interactive && env.stdin_tty && env.stdout_tty;
  auto fail_resume = [](std::string_view label) {
    return BadArg(StrCat(
        {"Error: --resume requires an interactive terminal; use --session "
         "<path|id> or --continue in ",
         label, " mode"}));
  };
  if (is_rpc) {
    if (o.resume_picker) return fail_resume("rpc");
    if (!o.prompt_parts.empty()) {
      return BadArg(
          "Error: --mode rpc reads commands from stdin and does not accept "
          "positional prompts");
    }
  } else if (!is_tui && o.resume_picker) {
    return fail_resume(explicit_non_interactive ? "print" : "non-interactive");
  }

  using Mode = pike::session::SessionOpenSpec::Mode;
  pike::session::SessionOpenSpec spec;
  spec.session_dir = o.session_dir.value_or("");
  spec.name = o.session_name.value_or("");
  spec.session_id = o.session_id.value_or("");
  spec.mode = o.no_session         ? Mode::kInMemory
              : o.fork_arg         ? Mode::kFork
              : o.session_arg      ? Mode::kOpen
              : o.continue_session ? Mode::kContinue
              : o.session_id       ? Mode::kSessionId
                                   : Mode::kNew;
  if (o.fork_arg)
    spec.session_arg = *o.fork_arg;
  else if (o.session_arg)
    spec.session_arg = *o.session_arg;
  if (o.system_prompt_arg) {
    o.resources.system_prompt = std::move(*o.system_prompt_arg);
  }

  CliPlan plan;
  plan.action = is_rpc   ? CliAction::kRpc
                : is_tui ? CliAction::kTui
                         : CliAction::kPrint;
  plan.agent_dir = std::move(o.agent_dir);
  plan.runtime = {
      .session = std::move(spec),
      .resources = std::move(o.resources),
      .tools = std::move(o.tool_flags),
      .provider_override = o.provider_arg.value_or(""),
      .api_key_override = o.api_key_arg.value_or(""),
      .model_pattern = o.model_arg.value_or(""),
      .model_scope_patterns = std::move(o.models_args),
      .thinking_level = thinking,
      .async_mcp_startup = is_tui,
      .background_tasks_enabled = is_tui || is_rpc,
      .offline = offline,
      .prepare_exec_catalog = !is_tui,
  };
  plan.prompt_parts = std::move(o.prompt_parts);
  if (is_tui) {
    plan.tui_mode = o.tui_mode_arg.value_or("");
    plan.use_theme = o.use_theme_arg.value_or("");
    plan.open_resume_picker = o.resume_picker;
  } else {
    plan.json_mode = o.mode_arg == "json";
    plan.explicit_non_interactive = is_rpc || explicit_non_interactive;
    plan.has_session_selection_flag =
        o.session_arg || o.fork_arg || o.continue_session || o.session_id;
  }
  plan.offline = offline;
  plan.verbose = o.verbose_flag;
  return plan;
}

}  // namespace pike::cli
