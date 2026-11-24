#include "pike/cli/CliApp.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <charconv>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef PIKE_VERSION_STRING
#define PIKE_VERSION_STRING "0.1.0"
#endif

namespace pike::cli {
namespace {

constexpr std::string_view kAppName = "pike";
constexpr std::string_view kAppDescription =
    "pike — deterministic C++23 coding-agent runtime";

struct FlagDef {
  std::string_view long_name{};
  std::string_view short_name{};
  std::string_view description{};
  bool* target{nullptr};
  std::function<void()> callback{};
};

struct OptionDef {
  std::string_view long_name{};
  std::string_view short_name{};
  std::string_view value_name{};
  std::string_view description{};
  std::optional<std::string>* target{nullptr};
  std::vector<std::string>* multi_target{nullptr};
  bool* optional_present{nullptr};
  bool optional_value{false};
  bool socket_like_optional{false};
};

struct RawCliOptions {
  bool print_mode{false};
  bool json_flag{false};
  bool connect_present{false};
  std::optional<std::string> connect_socket_arg{};
  std::optional<std::string> daemon_socket_arg{};
  std::optional<std::string> daemon_idle_timeout_arg{};
  std::optional<std::string> mode_arg{};
  std::optional<std::string> model_arg{};
  std::vector<std::string> models_args{};
  bool list_models{false};
  std::optional<std::string> list_models_search{};
  std::optional<std::string> thinking_arg{};
  std::optional<std::string> export_arg{};
  std::optional<std::string> tui_mode_arg{};
  std::optional<std::string> use_theme_arg{};
  bool offline_flag{false};
  bool verbose_flag{false};
  bool continue_session{false};
  bool resume_picker{false};
  bool no_session{false};
  std::optional<std::string> session_arg{};
  std::optional<std::string> session_id{};
  std::optional<std::string> session_dir{};
  std::optional<std::string> fork_arg{};
  std::optional<std::string> session_name{};
  std::optional<std::string> system_prompt_arg{};
  pike::config::ResourceLoaderOptions resources{};
  pike::frontend::FrontendRuntime::ToolFlags tool_flags{};
  std::vector<std::string> prompt_parts{};
};

struct CliGrammar {
  std::vector<FlagDef> flags{};
  std::vector<OptionDef> options{};
  std::string_view positional_name{"prompt"};

  CliGrammar& AddFlag(std::string_view long_name, std::string_view short_name,
                      std::string_view description, bool* target) {
    flags.push_back(FlagDef{
        .long_name = long_name,
        .short_name = short_name,
        .description = description,
        .target = target,
    });
    return *this;
  }

  CliGrammar& AddFlagCallback(std::string_view long_name,
                              std::string_view short_name,
                              std::string_view description,
                              std::function<void()> callback) {
    flags.push_back(FlagDef{
        .long_name = long_name,
        .short_name = short_name,
        .description = description,
        .target = nullptr,
        .callback = std::move(callback),
    });
    return *this;
  }

  CliGrammar& AddOption(std::string_view long_name, std::string_view short_name,
                        std::string_view value_name,
                        std::string_view description,
                        std::optional<std::string>* target) {
    options.push_back(OptionDef{
        .long_name = long_name,
        .short_name = short_name,
        .value_name = value_name,
        .description = description,
        .target = target,
    });
    return *this;
  }

  CliGrammar& AddMultiOption(std::string_view long_name,
                             std::string_view short_name,
                             std::string_view value_name,
                             std::string_view description,
                             std::vector<std::string>* target) {
    options.push_back(OptionDef{
        .long_name = long_name,
        .short_name = short_name,
        .value_name = value_name,
        .description = description,
        .target = nullptr,
        .multi_target = target,
    });
    return *this;
  }

  CliGrammar& AddOptionalOption(std::string_view long_name,
                                std::string_view short_name,
                                std::string_view value_name,
                                std::string_view description,
                                bool* present_target,
                                std::optional<std::string>* value_target,
                                bool socket_like = false) {
    options.push_back(OptionDef{
        .long_name = long_name,
        .short_name = short_name,
        .value_name = value_name,
        .description = description,
        .target = value_target,
        .multi_target = nullptr,
        .optional_present = present_target,
        .optional_value = true,
        .socket_like_optional = socket_like,
    });
    return *this;
  }
};

CliGrammar BuildPikeGrammar(RawCliOptions* opts, bool include_daemon_opts) {
  CliGrammar g;
  g.positional_name = "prompt";

  g.AddOption("--model", "", "PATTERN",
              "Model pattern or ID (supports provider/id and :thinking)",
              opts != nullptr ? &opts->model_arg : nullptr)
      .AddMultiOption("--models", "", "PATTERNS",
                      "Comma-separated model patterns for cycling (supports "
                      "globs and :thinking)",
                      opts != nullptr ? &opts->models_args : nullptr)
      .AddOptionalOption("--list-models", "", "SEARCH",
                         "List available models (alias for 'pike models')",
                         opts != nullptr ? &opts->list_models : nullptr,
                         opts != nullptr ? &opts->list_models_search : nullptr)
      .AddOption("--thinking", "", "LEVEL",
                 "Set thinking level: off, minimal, low, medium, high, xhigh, "
                 "max",
                 opts != nullptr ? &opts->thinking_arg : nullptr)
      .AddFlag("--json", "",
               "Emit compact NDJSON ReadModelEvent stream in exec/print mode",
               opts != nullptr ? &opts->json_flag : nullptr)
      .AddOption("--mode", "", "MODE", "Output mode: text (default) or json",
                 opts != nullptr ? &opts->mode_arg : nullptr)
      .AddOptionalOption("--connect", "", "SOCKET",
                         "Attach to local pike daemon Unix socket",
                         opts != nullptr ? &opts->connect_present : nullptr,
                         opts != nullptr ? &opts->connect_socket_arg : nullptr,
                         /*socket_like=*/true)
      .AddOption("--tui-mode", "", "MODE",
                 "Interactive TUI mode: fullscreen (default) or regular",
                 opts != nullptr ? &opts->tui_mode_arg : nullptr)
      .AddFlag("--print", "-p",
               "Non-interactive mode: process prompt and exit (shorthand for "
               "'pike exec')",
               opts != nullptr ? &opts->print_mode : nullptr)
      .AddOption("--export", "", "SESSION",
                 "Export session to JSONL and exit (alias for 'pike session "
                 "export')",
                 opts != nullptr ? &opts->export_arg : nullptr)
      .AddFlag("--offline", "",
               "Disable startup network operations (same as PIKE_OFFLINE=1)",
               opts != nullptr ? &opts->offline_flag : nullptr)
      .AddFlag("--verbose", "",
               "Force verbose startup (overrides quietStartup setting)",
               opts != nullptr ? &opts->verbose_flag : nullptr)
      .AddFlag("--continue", "-c",
               "Continue the most recent session for the current directory",
               opts != nullptr ? &opts->continue_session : nullptr)
      .AddFlag("--resume", "-r", "Pick a session to resume",
               opts != nullptr ? &opts->resume_picker : nullptr)
      .AddFlag("--no-session", "", "Don't save session (ephemeral)",
               opts != nullptr ? &opts->no_session : nullptr)
      .AddOption("--session", "", "PATH|ID",
                 "Open a session by file path or full/partial ID",
                 opts != nullptr ? &opts->session_arg : nullptr)
      .AddOption("--session-id", "", "ID",
                 "Use current directory's existing session with ID, creating "
                 "it otherwise",
                 opts != nullptr ? &opts->session_id : nullptr)
      .AddOption("--session-dir", "", "DIR",
                 "Directory for session storage and lookup",
                 opts != nullptr ? &opts->session_dir : nullptr)
      .AddOption("--fork", "", "PATH|ID",
                 "Fork a session by file path or full/partial ID into the "
                 "current directory",
                 opts != nullptr ? &opts->fork_arg : nullptr)
      .AddOption("--name", "-n", "NAME", "Set session display name",
                 opts != nullptr ? &opts->session_name : nullptr)
      .AddMultiOption("--tools", "-t", "LIST",
                      "Select active tools (comma-separated allowlist or "
                      "+name/-name modifiers)",
                      opts != nullptr ? &opts->tool_flags.tools : nullptr)
      .AddMultiOption(
          "--exclude-tools", "-xt", "LIST",
          "Exclude tools from the active set (comma-separated)",
          opts != nullptr ? &opts->tool_flags.exclude_tools : nullptr)
      .AddFlag("--no-builtin-tools", "-nbt",
               "Disable built-in tools while keeping MCP/dynamic tools",
               opts != nullptr ? &opts->tool_flags.no_builtin_tools : nullptr)
      .AddFlag("--no-tools", "-nt", "Disable all tools",
               opts != nullptr ? &opts->tool_flags.no_tools : nullptr)
      .AddFlag("--no-mcp", "", "Disable MCP server loading and tools",
               opts != nullptr ? &opts->tool_flags.no_mcp : nullptr)
      .AddOption("--system-prompt", "", "TEXT|FILE",
                 "Override default system prompt with text or file contents",
                 opts != nullptr ? &opts->system_prompt_arg : nullptr)
      .AddMultiOption(
          "--append-system-prompt", "", "TEXT|FILE",
          "Append text or file contents to the system prompt "
          "(repeatable)",
          opts != nullptr ? &opts->resources.append_system_prompt : nullptr)
      .AddFlag("--no-context-files", "-nc",
               "Disable AGENTS.md and CLAUDE.md discovery and loading",
               opts != nullptr ? &opts->resources.no_context_files : nullptr)
      .AddMultiOption(
          "--skill", "", "PATH", "Load a skill file or directory (repeatable)",
          opts != nullptr ? &opts->resources.additional_skill_paths : nullptr)
      .AddFlag("--no-skills", "-ns", "Disable skills discovery and loading",
               opts != nullptr ? &opts->resources.no_skills : nullptr)
      .AddMultiOption("--prompt-template", "", "PATH",
                      "Load a prompt template file or directory (repeatable)",
                      opts != nullptr
                          ? &opts->resources.additional_prompt_template_paths
                          : nullptr)
      .AddFlag("--no-prompt-templates", "-np",
               "Disable prompt template discovery and loading",
               opts != nullptr ? &opts->resources.no_prompt_templates : nullptr)
      .AddMultiOption(
          "--theme", "", "PATH", "Load a theme file or directory (repeatable)",
          opts != nullptr ? &opts->resources.additional_theme_paths : nullptr)
      .AddOption("--use-theme", "", "NAME",
                 "Set the initial interactive theme for this run",
                 opts != nullptr ? &opts->use_theme_arg : nullptr)
      .AddFlag("--no-themes", "", "Disable theme discovery and loading",
               opts != nullptr ? &opts->resources.no_themes : nullptr)
      .AddFlagCallback("--approve", "-a",
                       "Trust project-local files and auto-approve policy gate",
                       [opts]() {
                         if (opts != nullptr) {
                           opts->resources.project_trust_override = true;
                         }
                       })
      .AddFlagCallback("--no-approve", "-na",
                       "Ignore project-local files for this run", [opts]() {
                         if (opts != nullptr) {
                           opts->resources.project_trust_override = false;
                         }
                       });

  if (include_daemon_opts) {
    g.AddOption("--socket", "", "PATH",
                "Explicit AF_UNIX socket path for 'pike daemon'",
                opts != nullptr ? &opts->daemon_socket_arg : nullptr)
        .AddOption("--idle-timeout-ms", "", "MS",
                   "Auto-shutdown daemon after MS idle milliseconds with 0 "
                   "clients",
                   opts != nullptr ? &opts->daemon_idle_timeout_arg : nullptr);
  }

  return g;
}

std::string FormatOptionNames(std::string_view short_name,
                              std::string_view long_name) {
  std::string names;
  if (!short_name.empty()) {
    names += short_name;
    names += ", ";
  } else {
    names += "    ";
  }
  names += long_name;
  return names;
}

bool LooksLikeSocketPathToken(std::string_view token) {
  if (token.empty() || token.starts_with('-') || token.starts_with('@') ||
      token.find(' ') != std::string_view::npos) {
    return false;
  }
  return token.find('/') != std::string_view::npos ||
         token.ends_with(".sock") || token.ends_with(".socket");
}

bool TryApplyFlag(const std::vector<FlagDef>& flags, std::string_view arg) {
  for (const FlagDef& flag : flags) {
    if ((!flag.long_name.empty() && arg == flag.long_name) ||
        (!flag.short_name.empty() && arg == flag.short_name)) {
      if (flag.target != nullptr) {
        *flag.target = true;
      }
      if (flag.callback) {
        flag.callback();
      }
      return true;
    }
  }
  return false;
}

Result<bool> TryApplyOption(const std::vector<OptionDef>& options,
                            std::span<const std::string_view> args,
                            std::size_t& index) {
  const std::string_view arg = args[index];
  for (const OptionDef& opt : options) {
    if ((!opt.long_name.empty() && arg == opt.long_name) ||
        (!opt.short_name.empty() && arg == opt.short_name)) {
      if (opt.optional_value) {
        if (opt.optional_present != nullptr) {
          *opt.optional_present = true;
        }
        if (index + 1 < args.size()) {
          const std::string_view next = args[index + 1];
          const bool consume_next =
              opt.socket_like_optional
                  ? LooksLikeSocketPathToken(next)
                  : (!next.starts_with('-') && !next.starts_with('@'));
          if (consume_next) {
            if (opt.target != nullptr) {
              *opt.target = std::string(next);
            }
            ++index;
          }
        }
        return true;
      }
      if (index + 1 >= args.size()) {
        return Fail(ErrorCode::kInvalidArgument,
                    std::format("Error: Option '{}' requires a value", arg));
      }
      if (opt.target != nullptr) {
        *opt.target = std::string(args[index + 1]);
      }
      if (opt.multi_target != nullptr) {
        opt.multi_target->emplace_back(args[index + 1]);
      }
      ++index;
      return true;
    }
    if (!opt.long_name.empty() && arg.starts_with(opt.long_name) &&
        arg.size() > opt.long_name.size() && arg[opt.long_name.size()] == '=') {
      const std::string_view val = arg.substr(opt.long_name.size() + 1);
      if (opt.optional_present != nullptr) {
        *opt.optional_present = true;
      }
      if (opt.target != nullptr) {
        *opt.target = std::string(val);
      }
      if (opt.multi_target != nullptr) {
        opt.multi_target->emplace_back(val);
      }
      return true;
    }
  }
  return false;
}

bool IsTruthyEnvFlag(std::string_view value) {
  if (value.empty()) {
    return false;
  }
  std::string lower;
  lower.reserve(value.size());
  for (const char ch : value) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return lower == "1" || lower == "true" || lower == "yes";
}

std::string TrimWhitespace(std::string_view text) {
  std::size_t start = 0;
  while (start < text.size() &&
         std::isspace(static_cast<unsigned char>(text[start])) != 0) {
    ++start;
  }
  std::size_t end = text.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string{text.substr(start, end - start)};
}

Result<std::uint64_t> ParseNonNegativeUint64(std::string_view raw,
                                             std::string_view option_name) {
  if (raw.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                std::format("Error: Option '{}' requires a non-negative "
                            "integer",
                            option_name));
  }
  std::uint64_t val = 0;
  const char* begin = raw.data();
  const char* end = raw.data() + raw.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val);
  if (ec != std::errc{} || ptr != end) {
    return Fail(ErrorCode::kInvalidArgument,
                std::format("Error: Option '{}' requires a non-negative "
                            "integer (got '{}')",
                            option_name, raw));
  }
  return val;
}

std::string FormatFlagConflicts(
    std::string_view flag, const std::vector<std::string_view>& conflicts) {
  std::string out = "Error: " + std::string{flag} + " cannot be combined with ";
  for (std::size_t i = 0; i < conflicts.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += conflicts[i];
  }
  return out;
}

std::vector<std::string_view> CollectSessionConflicts(const RawCliOptions& opts,
                                                      bool include_no_session) {
  std::vector<std::string_view> conflicts;
  if (opts.session_arg.has_value()) {
    conflicts.push_back("--session");
  }
  if (opts.continue_session) {
    conflicts.push_back("--continue");
  }
  if (opts.resume_picker) {
    conflicts.push_back("--resume");
  }
  if (include_no_session && opts.no_session) {
    conflicts.push_back("--no-session");
  }
  return conflicts;
}

std::unexpected<Error> FailResumeNonInteractive(std::string_view mode_label) {
  return Fail(ErrorCode::kInvalidArgument,
              std::format("Error: --resume requires an interactive terminal; "
                          "use --session <path|id> or --continue in {} mode",
                          mode_label));
}

Status ValidateModeAndThinking(
    const RawCliOptions& opts,
    std::optional<pike::ai::ThinkingLevel>& thinking_level) {
  if (opts.mode_arg.has_value() && *opts.mode_arg != "text" &&
      *opts.mode_arg != "json") {
    return Fail(
        ErrorCode::kInvalidArgument,
        std::format("Error: Invalid mode \"{}\". Valid values: text, json",
                    *opts.mode_arg));
  }

  if (opts.tui_mode_arg.has_value() && *opts.tui_mode_arg != "fullscreen" &&
      *opts.tui_mode_arg != "regular") {
    return Fail(ErrorCode::kInvalidArgument,
                std::format("Error: Invalid --tui-mode \"{}\". Valid values: "
                            "fullscreen, regular",
                            *opts.tui_mode_arg));
  }

  if (opts.thinking_arg.has_value()) {
    thinking_level = pike::ai::ParseThinkingLevel(*opts.thinking_arg);
    if (!thinking_level.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::format("Error: Invalid thinking level \"{}\". Valid "
                              "values: off, minimal, low, medium, high, xhigh, "
                              "max",
                              *opts.thinking_arg));
    }
  }
  return Ok();
}

Status ValidateSessionFlags(RawCliOptions& opts) {
  if (opts.fork_arg.has_value()) {
    const auto conflicts = CollectSessionConflicts(opts, true);
    if (!conflicts.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  FormatFlagConflicts("--fork", conflicts));
    }
    if (opts.fork_arg->empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: Option '--fork' requires a value");
    }
  }
  if (opts.session_id.has_value()) {
    const auto conflicts = CollectSessionConflicts(opts, false);
    if (!conflicts.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  FormatFlagConflicts("--session-id", conflicts));
    }
    if (!pike::session::IsValidSessionId(*opts.session_id)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: Session id must be non-empty, contain only "
                  "alphanumeric characters, '-', '_', and '.', and start and "
                  "end with an alphanumeric character");
    }
  }
  if (opts.session_arg.has_value() && opts.session_arg->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Option '--session' requires a value");
  }
  if (opts.session_name.has_value()) {
    std::string trimmed = TrimWhitespace(*opts.session_name);
    if (trimmed.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: --name requires a non-empty value");
    }
    opts.session_name = std::move(trimmed);
  }
  return Ok();
}

pike::session::SessionOpenSpec BuildSessionOpenSpec(const RawCliOptions& opts) {
  pike::session::SessionOpenSpec spec;
  spec.session_dir = opts.session_dir.value_or("");
  spec.name = opts.session_name.value_or("");
  spec.session_id = opts.session_id.value_or("");

  if (opts.no_session) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
    return spec;
  }
  if (opts.fork_arg.has_value()) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kFork;
    spec.session_arg = *opts.fork_arg;
    return spec;
  }
  if (opts.session_arg.has_value()) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kOpen;
    spec.session_arg = *opts.session_arg;
    return spec;
  }
  if (opts.continue_session) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kContinue;
    return spec;
  }
  if (opts.session_id.has_value()) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kSessionId;
    return spec;
  }
  spec.mode = pike::session::SessionOpenSpec::Mode::kNew;
  return spec;
}

pike::frontend::FrontendRuntime::Options MakeRuntimeOptions(
    RawCliOptions& opts, pike::session::SessionOpenSpec session_spec,
    std::optional<pike::ai::ThinkingLevel> thinking_level, bool offline,
    bool async_mcp_startup, bool interactive_approval,
    bool open_initial_session = true) {
  const bool explicit_approve =
      opts.resources.project_trust_override.value_or(false);
  const pike::session::ApprovalPolicyMode approval_mode =
      explicit_approve ? pike::session::ApprovalPolicyMode::kAutoApprove
      : interactive_approval
          ? pike::session::ApprovalPolicyMode::kInteractiveAsk
          : pike::session::ApprovalPolicyMode::kFailClosedDeny;
  if (opts.system_prompt_arg.has_value()) {
    opts.resources.system_prompt = std::move(*opts.system_prompt_arg);
  }
  return pike::frontend::FrontendRuntime::Options{
      .session = std::move(session_spec),
      .resources = std::move(opts.resources),
      .tools = std::move(opts.tool_flags),
      .model_pattern = opts.model_arg.value_or(""),
      .model_scope_patterns = std::move(opts.models_args),
      .thinking_level = thinking_level,
      .async_mcp_startup = async_mcp_startup,
      .offline = offline,
      .approval_mode = approval_mode,
      .open_initial_session = open_initial_session,
  };
}

Result<CliPlan> ParseModelsSubcommand(std::span<const std::string_view> tail,
                                      const CliEnvironment& env) {
  bool offline = IsTruthyEnvFlag(env.env_offline);
  std::vector<std::string> query_parts;
  for (std::size_t i = 0; i < tail.size(); ++i) {
    const std::string_view arg = tail[i];
    if (arg == "-h" || arg == "--help") {
      return CliPlan{
          .action = CliAction::kHelp,
          .output = "Usage:\n  pike models [SEARCH] [--offline]\n",
      };
    }
    if (arg == "--offline") {
      offline = true;
      continue;
    }
    if (arg.starts_with('-')) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::format("Error: Unknown option: '{}'", arg));
    }
    query_parts.emplace_back(arg);
  }

  CliPlan plan;
  plan.action = CliAction::kModels;
  plan.offline = offline;
  if (!query_parts.empty()) {
    std::string joined;
    for (std::size_t i = 0; i < query_parts.size(); ++i) {
      if (i > 0) {
        joined += ' ';
      }
      joined += query_parts[i];
    }
    plan.list_models_search = std::move(joined);
  }
  return plan;
}

Result<CliPlan> ParseSessionSubcommand(std::span<const std::string_view> tail,
                                       const CliEnvironment& env) {
  if (tail.empty() || tail[0] == "-h" || tail[0] == "--help") {
    return CliPlan{
        .action = CliAction::kHelp,
        .output = FormatSessionCliHelp(),
    };
  }

  const std::string_view sub = tail[0];
  SessionCliPlan splan;
  if (sub == "list" || sub == "ls") {
    splan.subcommand = SessionSubcommand::kList;
  } else if (sub == "search") {
    splan.subcommand = SessionSubcommand::kSearch;
  } else if (sub == "export") {
    splan.subcommand = SessionSubcommand::kExport;
  } else if (sub == "import") {
    splan.subcommand = SessionSubcommand::kImport;
  } else if (sub == "delete" || sub == "rm") {
    splan.subcommand = SessionSubcommand::kDelete;
  } else {
    return Fail(
        ErrorCode::kInvalidArgument,
        std::format("Error: Unknown 'pike session' subcommand '{}' (expected "
                    "list, search, export, import, or delete)",
                    sub));
  }

  std::vector<std::string> positionals;
  for (std::size_t i = 1; i < tail.size(); ++i) {
    const std::string_view arg = tail[i];
    if (arg == "-h" || arg == "--help") {
      return CliPlan{
          .action = CliAction::kHelp,
          .output = FormatSessionCliHelp(),
      };
    }
    if (arg == "--all" || arg == "-a") {
      splan.all_workspaces = true;
      continue;
    }
    if (arg == "--session-dir") {
      if (i + 1 >= tail.size()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Error: Option '--session-dir' requires a value");
      }
      splan.session_dir = std::string(tail[++i]);
      continue;
    }
    if (arg.starts_with("--session-dir=")) {
      splan.session_dir = std::string(arg.substr(14));
      continue;
    }
    if (arg == "--limit") {
      if (i + 1 >= tail.size()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Error: Option '--limit' requires a value");
      }
      PIKE_ASSIGN_OR_RETURN(const std::uint64_t lim,
                            ParseNonNegativeUint64(tail[++i], "--limit"));
      splan.limit = lim == 0 ? 1 : static_cast<std::size_t>(lim);
      continue;
    }
    if (arg.starts_with("--limit=")) {
      PIKE_ASSIGN_OR_RETURN(const std::uint64_t lim,
                            ParseNonNegativeUint64(arg.substr(8), "--limit"));
      splan.limit = lim == 0 ? 1 : static_cast<std::size_t>(lim);
      continue;
    }
    if (arg.starts_with('-')) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::format("Error: Unknown option: '{}'", arg));
    }
    positionals.emplace_back(arg);
  }

  switch (splan.subcommand) {
    case SessionSubcommand::kList:
      if (!positionals.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Error: 'pike session list' takes no positional arguments");
      }
      break;
    case SessionSubcommand::kSearch: {
      if (positionals.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Error: 'pike session search' requires a <query>");
      }
      std::string joined;
      for (std::size_t i = 0; i < positionals.size(); ++i) {
        if (i > 0) joined += ' ';
        joined += positionals[i];
      }
      splan.target = std::move(joined);
      break;
    }
    case SessionSubcommand::kExport:
      if (positionals.empty() || positionals.size() > 2) {
        return Fail(
            ErrorCode::kInvalidArgument,
            "Error: Usage: pike session export <id|path> [output.jsonl]");
      }
      splan.target = std::move(positionals[0]);
      if (positionals.size() == 2) {
        splan.output_path = std::move(positionals[1]);
      }
      break;
    case SessionSubcommand::kImport:
      if (positionals.size() != 1) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Error: Usage: pike session import <input.jsonl>");
      }
      splan.target = std::move(positionals[0]);
      break;
    case SessionSubcommand::kDelete:
      if (positionals.size() != 1) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Error: Usage: pike session delete <id|locator>");
      }
      splan.target = std::move(positionals[0]);
      break;
  }

  CliPlan plan;
  plan.action = CliAction::kSession;
  plan.session_cli = std::move(splan);
  plan.offline = IsTruthyEnvFlag(env.env_offline);
  return plan;
}

}  // namespace

std::string FormatPikeVersion() {
  return std::format("{} {}", kAppName, PIKE_VERSION_STRING);
}

std::string FormatPikeHelp() {
  const CliGrammar grammar =
      BuildPikeGrammar(nullptr, /*include_daemon_opts=*/false);
  std::string out;
  out += kAppDescription;
  out += "\n\n";

  out +=
      "Usage:\n"
      "  pike [OPTIONS] [prompt...]\n"
      "  pike exec [OPTIONS] <prompt...>\n"
      "  pike acp [OPTIONS]\n"
      "  pike daemon [--socket <PATH>] [--idle-timeout-ms <MS>] [OPTIONS]\n"
      "  pike session <list|search|export|import|delete> [OPTIONS]\n"
      "  pike models [SEARCH]\n"
      "  pike mcp <add|remove|list|login|logout>\n\n"
      "Options:\n";
  out += "  -h, --help                 Show this help message and exit\n";
  out += "  -v, --version              Print version and exit\n";

  for (const FlagDef& flag : grammar.flags) {
    out += std::format("  {:<26} {}\n",
                       FormatOptionNames(flag.short_name, flag.long_name),
                       flag.description);
  }

  for (const OptionDef& opt : grammar.options) {
    std::string names = FormatOptionNames(opt.short_name, opt.long_name);
    if (opt.optional_value) {
      names += " [";
      names += opt.value_name;
      names += "]";
    } else {
      names += " <";
      names += opt.value_name;
      names += ">";
    }
    out += std::format("  {:<26} {}\n", names, opt.description);
  }

  out += "\nSubcommands:\n";
  out += std::format("  {:<26} {}\n", "exec",
                     "Run non-interactively (final reply or --json NDJSON "
                     "ReadModelEvents)");
  out += std::format("  {:<26} {}\n", "acp",
                     "Start standard ACP JSON-RPC 2.0 server over stdio");
  out += std::format("  {:<26} {}\n", "daemon",
                     "Start local multi-session AF_UNIX workspace daemon");
  out += std::format("  {:<26} {}\n", "session",
                     "Manage SQLite sessions (list|search|export|import|"
                     "delete)");
  out += std::format("  {:<26} {}\n", "models",
                     "List available models with optional fuzzy search");
  out += std::format("  {:<26} {}\n", "mcp",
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

namespace {

Result<CliPlan> BuildLegacyExportFlagPlan(RawCliOptions& opts, bool offline) {
  const std::string export_val = opts.export_arg.value_or("");
  if (export_val.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Option '--export' requires a value");
  }
  CliPlan plan;
  plan.action = CliAction::kSession;
  plan.session_cli.subcommand = SessionSubcommand::kExport;
  plan.session_cli.session_dir = opts.session_dir.value_or("");
  const std::string explicit_session = opts.session_arg.value_or("");
  const std::string explicit_sid = opts.session_id.value_or("");
  if (!explicit_session.empty()) {
    plan.session_cli.target = explicit_session;
    plan.session_cli.output_path = export_val;
  } else if (!explicit_sid.empty()) {
    plan.session_cli.target = explicit_sid;
    plan.session_cli.output_path = export_val;
  } else {
    plan.session_cli.target = export_val;
    if (!opts.prompt_parts.empty()) {
      plan.session_cli.output_path = std::move(opts.prompt_parts.front());
    }
  }
  plan.offline = offline;
  return plan;
}

Result<CliPlan> BuildAcpCliPlan(
    RawCliOptions& opts, pike::session::SessionOpenSpec session_spec,
    const std::optional<pike::ai::ThinkingLevel>& thinking_level,
    bool offline) {
  if (!opts.prompt_parts.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Positional prompt/@file arguments are not supported in "
                "'pike acp'");
  }
  if (opts.resume_picker) {
    return FailResumeNonInteractive("ACP");
  }
  CliPlan plan;
  plan.action = CliAction::kAcp;
  plan.runtime =
      MakeRuntimeOptions(opts, std::move(session_spec), thinking_level, offline,
                         /*async_mcp_startup=*/true,
                         /*interactive_approval=*/true,
                         /*open_initial_session=*/false);
  plan.offline = offline;
  plan.verbose = opts.verbose_flag;
  return plan;
}

Result<CliPlan> BuildDaemonCliPlan(
    RawCliOptions& opts, pike::session::SessionOpenSpec session_spec,
    const std::optional<pike::ai::ThinkingLevel>& thinking_level,
    bool offline) {
  if (!opts.prompt_parts.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Positional prompt/@file arguments are not supported in "
                "'pike daemon'");
  }
  if (opts.resume_picker) {
    return FailResumeNonInteractive("daemon");
  }
  std::optional<std::uint64_t> idle_ms;
  if (opts.daemon_idle_timeout_arg.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        const std::uint64_t parsed_idle,
        ParseNonNegativeUint64(opts.daemon_idle_timeout_arg.value_or(""),
                               "--idle-timeout-ms"));
    idle_ms = parsed_idle;
  }
  const std::string sock = opts.daemon_socket_arg.value_or("");
  if (opts.daemon_socket_arg.has_value() && sock.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Option '--socket' requires a non-empty path");
  }
  CliPlan plan;
  plan.action = CliAction::kDaemon;
  plan.daemon_socket_path = sock;
  plan.daemon_idle_timeout_ms = idle_ms;
  plan.runtime =
      MakeRuntimeOptions(opts, std::move(session_spec), thinking_level, offline,
                         /*async_mcp_startup=*/true,
                         /*interactive_approval=*/true,
                         /*open_initial_session=*/false);
  plan.offline = offline;
  plan.verbose = opts.verbose_flag;
  return plan;
}

}  // namespace

Result<CliPlan> ParsePikeCli(std::span<const std::string_view> args,
                             const CliEnvironment& env) {
  enum class Submode : std::uint8_t {
    kDefault = 0,
    kExec,
    kAcp,
    kDaemon,
  };

  Submode submode = Submode::kDefault;
  std::size_t start_index = 1;

  if (args.size() >= 2) {
    const std::string_view first = args[1];
    if (first == "mcp") {
      CliPlan plan;
      plan.action = CliAction::kMcp;
      plan.mcp_args.assign(args.begin() + 2, args.end());
      return plan;
    }
    if (first == "models") {
      return ParseModelsSubcommand(args.subspan(2), env);
    }
    if (first == "session" || first == "sessions") {
      return ParseSessionSubcommand(args.subspan(2), env);
    }
    if (first == "exec") {
      submode = Submode::kExec;
      start_index = 2;
    } else if (first == "acp") {
      submode = Submode::kAcp;
      start_index = 2;
    } else if (first == "daemon") {
      submode = Submode::kDaemon;
      start_index = 2;
    }
  }

  RawCliOptions opts;
  const CliGrammar grammar = BuildPikeGrammar(
      &opts, /*include_daemon_opts=*/submode == Submode::kDaemon);

  bool end_of_flags = false;
  for (std::size_t i = start_index; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (!end_of_flags && arg == "--") {
      end_of_flags = true;
      continue;
    }
    if (!end_of_flags && (arg == "-h" || arg == "--help")) {
      return CliPlan{.action = CliAction::kHelp, .output = FormatPikeHelp()};
    }
    if (!end_of_flags && (arg == "-v" || arg == "--version")) {
      return CliPlan{.action = CliAction::kVersion,
                     .output = FormatPikeVersion()};
    }
    if (!end_of_flags && arg.starts_with('-')) {
      if (TryApplyFlag(grammar.flags, arg)) {
        continue;
      }
      PIKE_ASSIGN_OR_RETURN(const bool matched_option,
                            TryApplyOption(grammar.options, args, i));
      if (matched_option) {
        continue;
      }
      return Fail(ErrorCode::kInvalidArgument,
                  std::format("Error: Unknown option: '{}'", arg));
    }
    opts.prompt_parts.emplace_back(arg);
  }

  const bool offline = opts.offline_flag || IsTruthyEnvFlag(env.env_offline);
  std::optional<pike::ai::ThinkingLevel> thinking_level;
  PIKE_TRY(ValidateModeAndThinking(opts, thinking_level));

  if (opts.export_arg.has_value()) {
    return BuildLegacyExportFlagPlan(opts, offline);
  }

  if (opts.list_models) {
    CliPlan plan;
    plan.action = CliAction::kModels;
    const std::string search = opts.list_models_search.value_or("");
    if (!search.empty()) {
      plan.list_models_search = search;
    }
    plan.offline = offline;
    return plan;
  }

  PIKE_TRY(ValidateSessionFlags(opts));

  const bool has_session_selection_flag =
      opts.session_arg.has_value() || opts.fork_arg.has_value() ||
      opts.continue_session || opts.session_id.has_value();
  pike::session::SessionOpenSpec session_spec = BuildSessionOpenSpec(opts);

  if (submode == Submode::kAcp) {
    return BuildAcpCliPlan(opts, std::move(session_spec), thinking_level,
                           offline);
  }
  if (submode == Submode::kDaemon) {
    return BuildDaemonCliPlan(opts, std::move(session_spec), thinking_level,
                              offline);
  }

  std::optional<std::string> connect_socket;
  if (opts.connect_present) {
    connect_socket = opts.connect_socket_arg.value_or("");
  }

  const bool json_mode = opts.json_flag || (opts.mode_arg == "json");
  const bool explicit_non_interactive = (submode == Submode::kExec) ||
                                        opts.print_mode || json_mode ||
                                        (opts.mode_arg == "text");

  if (!explicit_non_interactive && env.stdin_tty && env.stdout_tty) {
    CliPlan plan;
    plan.action = CliAction::kTui;
    plan.runtime = MakeRuntimeOptions(opts, std::move(session_spec),
                                      thinking_level, offline,
                                      /*async_mcp_startup=*/true,
                                      /*interactive_approval=*/true);
    plan.prompt_parts = std::move(opts.prompt_parts);
    plan.connect_socket = std::move(connect_socket);
    plan.tui_mode = opts.tui_mode_arg.value_or("");
    plan.use_theme = opts.use_theme_arg.value_or("");
    plan.open_resume_picker = opts.resume_picker;
    plan.offline = offline;
    plan.verbose = opts.verbose_flag;
    return plan;
  }

  if (opts.resume_picker) {
    return FailResumeNonInteractive(submode == Submode::kExec ? "exec"
                                                              : "print");
  }

  CliPlan plan;
  plan.action = CliAction::kExec;
  plan.runtime =
      MakeRuntimeOptions(opts, std::move(session_spec), thinking_level, offline,
                         /*async_mcp_startup=*/false,
                         /*interactive_approval=*/false);
  plan.prompt_parts = std::move(opts.prompt_parts);
  plan.connect_socket = std::move(connect_socket);
  plan.json_mode = json_mode;
  plan.explicit_non_interactive = explicit_non_interactive;
  plan.has_session_selection_flag = has_session_selection_flag;
  plan.offline = offline;
  plan.verbose = opts.verbose_flag;
  return plan;
}

}  // namespace pike::cli
