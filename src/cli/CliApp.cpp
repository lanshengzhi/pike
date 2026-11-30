#include "pike/cli/CliApp.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Version.hpp"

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
  bool optional_value{false};
  bool* seen_flag{nullptr};
};

struct RawCliOptions {
  std::optional<std::string> agent_dir{};
  bool print_flag{false};
  std::optional<std::string> mode_arg{};
  std::optional<std::string> provider_arg{};
  std::optional<std::string> model_arg{};
  std::optional<std::string> api_key_arg{};
  std::vector<std::string> models_args{};
  std::optional<std::string> thinking_arg{};
  std::optional<std::string> tui_mode_arg{};
  std::optional<std::string> use_theme_arg{};
  bool list_models_flag{false};
  std::optional<std::string> list_models_search{};
  bool list_models_refresh{false};
  bool list_models_all{false};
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

  CliGrammar& AddOptionalOption(std::string_view long_name,
                                std::string_view short_name,
                                std::string_view value_name,
                                std::string_view description, bool* seen_flag,
                                std::optional<std::string>* target) {
    options.push_back(OptionDef{
        .long_name = long_name,
        .short_name = short_name,
        .value_name = value_name,
        .description = description,
        .target = target,
        .optional_value = true,
        .seen_flag = seen_flag,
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
};

OptionDef MakeAgentDirOptionDef(std::optional<std::string>* target) {
  return OptionDef{
      .long_name = "--agent-dir",
      .short_name = "",
      .value_name = "DIR",
      .description =
          "Unified profile directory for config, credentials, sessions, and "
          "cache",
      .target = target,
  };
}

CliGrammar BuildPikeGrammar(RawCliOptions* opts) {
  CliGrammar g;
  g.positional_name = "prompt";

  g.options.push_back(
      MakeAgentDirOptionDef(opts != nullptr ? &opts->agent_dir : nullptr));
  g.AddOptionalOption("--list-models", "", "SEARCH",
                      "List available models with optional fuzzy search",
                      opts != nullptr ? &opts->list_models_flag : nullptr,
                      opts != nullptr ? &opts->list_models_search : nullptr)
      .AddOption("--provider", "", "NAME",
                 "Provider to use or search for --model",
                 opts != nullptr ? &opts->provider_arg : nullptr)
      .AddOption("--model", "", "PATTERN",
                 "Model pattern or ID (supports provider/id and :thinking)",
                 opts != nullptr ? &opts->model_arg : nullptr)
      .AddOption("--api-key", "", "KEY",
                 "API key override for this run (defaults to env/store)",
                 opts != nullptr ? &opts->api_key_arg : nullptr)
      .AddMultiOption("--models", "", "PATTERNS",
                      "Comma-separated model patterns for cycling (supports "
                      "globs and :thinking)",
                      opts != nullptr ? &opts->models_args : nullptr)
      .AddOption("--thinking", "", "LEVEL",
                 "Set thinking level: off, minimal, low, medium, high, xhigh, "
                 "max",
                 opts != nullptr ? &opts->thinking_arg : nullptr)
      .AddOption("--mode", "", "MODE",
                 "Output/interaction mode: text (default), json, or rpc",
                 opts != nullptr ? &opts->mode_arg : nullptr)
      .AddFlag("--print", "-p", "Non-interactive mode: process prompt and exit",
               opts != nullptr ? &opts->print_flag : nullptr)
      .AddOption("--tui-mode", "", "MODE",
                 "Interactive TUI mode: fullscreen (default) or regular",
                 opts != nullptr ? &opts->tui_mode_arg : nullptr)
      .AddFlag("--offline", "",
               "Disable startup network operations (same as PIKE_OFFLINE=1)",
               opts != nullptr ? &opts->offline_flag : nullptr)
      .AddFlag("--verbose", "",
               "Force verbose startup (overrides quiet_startup setting)",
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
      .AddFlag("--refresh", "",
               "Force remote model catalog refresh (with --list-models)",
               opts != nullptr ? &opts->list_models_refresh : nullptr)
      .AddFlag("--all", "",
               "Include inactive provider presets (with --list-models)",
               opts != nullptr ? &opts->list_models_all : nullptr)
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
                       "Trust project-local configuration and resources for "
                       "this run",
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
      if (opt.seen_flag != nullptr) {
        *opt.seen_flag = true;
      }
      if (opt.optional_value) {
        if (index + 1 < args.size() && !args[index + 1].starts_with('-') &&
            !args[index + 1].starts_with('@')) {
          if (opt.target != nullptr) {
            *opt.target = std::string(args[index + 1]);
          }
          ++index;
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
      if (opt.seen_flag != nullptr) {
        *opt.seen_flag = true;
      }
      if (opt.optional_value) {
        if (!val.empty() && opt.target != nullptr) {
          *opt.target = std::string(val);
        }
        return true;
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

struct LeadingSubcommand {
  std::size_t subcommand_index{0};
  std::optional<std::string> agent_dir{};
};

Result<std::optional<LeadingSubcommand>> ExtractLeadingSubcommand(
    std::span<const std::string_view> args) {
  std::optional<std::string> agent_dir;
  const std::vector<OptionDef> agent_dir_only{
      MakeAgentDirOptionDef(&agent_dir)};
  std::size_t i = 1;
  while (i < args.size()) {
    PIKE_ASSIGN_OR_RETURN(const bool matched,
                          TryApplyOption(agent_dir_only, args, i));
    if (!matched) {
      break;
    }
    if (!agent_dir.has_value() || agent_dir->empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: Option '--agent-dir' requires a directory");
    }
    ++i;
  }
  if (i < args.size() &&
      (args[i] == "mcp" || args[i] == "provider" || args[i] == "session")) {
    return std::optional<LeadingSubcommand>{LeadingSubcommand{
        .subcommand_index = i,
        .agent_dir = std::move(agent_dir),
    }};
  }
  return std::optional<LeadingSubcommand>{};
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

Status ValidateModeAndOptions(
    const RawCliOptions& opts,
    std::optional<pike::ai::ThinkingLevel>& thinking_level) {
  if (opts.agent_dir.has_value() && opts.agent_dir->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Option '--agent-dir' requires a directory");
  }
  if (opts.mode_arg.has_value() && *opts.mode_arg != "text" &&
      *opts.mode_arg != "json" && *opts.mode_arg != "rpc") {
    return Fail(ErrorCode::kInvalidArgument,
                std::format("Error: Invalid --mode \"{}\". Valid values: "
                            "text, json, rpc",
                            *opts.mode_arg));
  }
  if (opts.print_flag && opts.mode_arg.has_value() && *opts.mode_arg == "rpc") {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: --print cannot be combined with --mode rpc");
  }
  if (opts.provider_arg.has_value() && opts.provider_arg->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Option '--provider' requires a value");
  }
  if (opts.provider_arg.has_value() && !opts.model_arg.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: --provider requires --model (for example: --provider "
                "<name> --model <pattern>)");
  }
  if (opts.api_key_arg.has_value() && opts.api_key_arg->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: Option '--api-key' requires a value");
  }
  if (opts.api_key_arg.has_value() && !opts.model_arg.has_value() &&
      opts.models_args.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: --api-key requires a model to be specified via "
                "--model, --provider/--model, or --models");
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
  if ((opts.list_models_refresh || opts.list_models_all) &&
      !opts.list_models_flag) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: --refresh and --all require --list-models");
  }
  if (opts.list_models_flag && opts.api_key_arg.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Error: --api-key cannot be combined with --list-models");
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
    bool async_mcp_startup) {
  if (opts.system_prompt_arg.has_value()) {
    opts.resources.system_prompt = std::move(*opts.system_prompt_arg);
  }
  return pike::frontend::FrontendRuntime::Options{
      .session = std::move(session_spec),
      .resources = std::move(opts.resources),
      .tools = std::move(opts.tool_flags),
      .provider_override = opts.provider_arg.value_or(""),
      .api_key_override = opts.api_key_arg.value_or(""),
      .model_pattern = opts.model_arg.value_or(""),
      .model_scope_patterns = std::move(opts.models_args),
      .thinking_level = thinking_level,
      .async_mcp_startup = async_mcp_startup,
      .offline = offline,
  };
}

Result<CliPlan> ParseSessionSubcommand(std::span<const std::string_view> tail,
                                       const CliEnvironment& env,
                                       std::optional<std::string> agent_dir) {
  if (tail.empty() || tail[0] == "-h" || tail[0] == "--help") {
    return CliPlan{
        .action = CliAction::kHelp,
        .output = FormatSessionCliHelp(),
        .agent_dir = std::move(agent_dir),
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
          .agent_dir = std::move(agent_dir),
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
  plan.agent_dir = std::move(agent_dir);
  plan.session_cli = std::move(splan);
  plan.offline = IsTruthyEnvFlag(env.env_offline);
  return plan;
}

}  // namespace

std::string FormatPikeVersion() {
  return std::format("{} {}", kAppName, pike::kVersion);
}

std::string FormatPikeHelp() {
  const CliGrammar grammar = BuildPikeGrammar(nullptr);
  std::string out;
  out += kAppDescription;
  out += "\n\n";

  out +=
      "Usage:\n"
      "  pike [OPTIONS] [--] [@files...] [prompt...]\n"
      "  pike -p [OPTIONS] [--] [@files...] <prompt...>\n"
      "  pike --mode <text|json|rpc> [OPTIONS] [prompt...]\n"
      "  pike --list-models [SEARCH] [--offline] [--refresh] [--all]\n"
      "  pike session <list|search|export|import|delete> [OPTIONS]\n"
      "  pike provider <list|add|remove|login|logout|test>\n"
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
    names += opt.optional_value ? " [" : " <";
    names += opt.value_name;
    names += opt.optional_value ? "]" : ">";
    out += std::format("  {:<26} {}\n", names, opt.description);
  }

  out += "\nSubcommands:\n";
  out += std::format("  {:<26} {}\n", "session",
                     "Manage persisted sessions (list|search|export|import|"
                     "delete)");
  out += std::format("  {:<26} {}\n", "provider",
                     "Manage LLM providers and credentials "
                     "(list|add|remove|login|logout|test)");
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

Result<std::optional<CliPlan>> ParseTopLevelOptions(
    std::span<const std::string_view> args, RawCliOptions& opts) {
  const CliGrammar grammar = BuildPikeGrammar(&opts);
  bool end_of_flags = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (end_of_flags) {
      opts.prompt_parts.emplace_back(arg);
      continue;
    }
    if (arg == "--") {
      end_of_flags = true;
      continue;
    }
    if (arg == "-h" || arg == "--help") {
      return std::optional<CliPlan>{CliPlan{
          .action = CliAction::kHelp,
          .output = FormatPikeHelp(),
          .agent_dir = std::move(opts.agent_dir),
      }};
    }
    if (arg == "-v" || arg == "--version") {
      return std::optional<CliPlan>{CliPlan{
          .action = CliAction::kVersion,
          .output = FormatPikeVersion(),
          .agent_dir = std::move(opts.agent_dir),
      }};
    }
    if (arg.starts_with('-')) {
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
  return std::optional<CliPlan>{};
}

CliPlan BuildListModelsPlan(RawCliOptions& opts, bool offline) {
  CliPlan plan;
  plan.action = CliAction::kModels;
  plan.agent_dir = std::move(opts.agent_dir);
  plan.offline = offline;
  plan.list_models_refresh = opts.list_models_refresh;
  plan.list_models_all = opts.list_models_all;
  if (opts.list_models_search.has_value()) {
    plan.list_models_search = std::move(opts.list_models_search);
  } else if (!opts.prompt_parts.empty()) {
    std::string joined;
    for (std::size_t i = 0; i < opts.prompt_parts.size(); ++i) {
      if (i > 0) {
        joined += ' ';
      }
      joined += opts.prompt_parts[i];
    }
    plan.list_models_search = std::move(joined);
  }
  return plan;
}

}  // namespace

Result<CliPlan> ParsePikeCli(std::span<const std::string_view> args,
                             const CliEnvironment& env) {
  PIKE_ASSIGN_OR_RETURN(std::optional<LeadingSubcommand> leading,
                        ExtractLeadingSubcommand(args));
  if (leading.has_value()) {
    const std::string_view sub = args[leading->subcommand_index];
    const auto tail = args.subspan(leading->subcommand_index + 1);
    if (sub == "mcp") {
      CliPlan plan;
      plan.action = CliAction::kMcp;
      plan.agent_dir = std::move(leading->agent_dir);
      plan.mcp_args.assign(tail.begin(), tail.end());
      return plan;
    }
    if (sub == "provider") {
      CliPlan plan;
      plan.action = CliAction::kProvider;
      plan.agent_dir = std::move(leading->agent_dir);
      plan.provider_args.assign(tail.begin(), tail.end());
      return plan;
    }
    return ParseSessionSubcommand(tail, env, std::move(leading->agent_dir));
  }

  RawCliOptions opts;
  PIKE_ASSIGN_OR_RETURN(std::optional<CliPlan> immediate,
                        ParseTopLevelOptions(args, opts));
  if (immediate.has_value()) {
    return std::move(*immediate);
  }

  const bool offline = opts.offline_flag || IsTruthyEnvFlag(env.env_offline);
  std::optional<pike::ai::ThinkingLevel> thinking_level;
  PIKE_TRY(ValidateModeAndOptions(opts, thinking_level));
  PIKE_TRY(ValidateSessionFlags(opts));

  if (opts.list_models_flag) {
    return BuildListModelsPlan(opts, offline);
  }

  const bool has_session_selection_flag =
      opts.session_arg.has_value() || opts.fork_arg.has_value() ||
      opts.continue_session || opts.session_id.has_value();
  pike::session::SessionOpenSpec session_spec = BuildSessionOpenSpec(opts);

  if (opts.mode_arg.has_value() && *opts.mode_arg == "rpc") {
    if (opts.resume_picker) {
      return FailResumeNonInteractive("rpc");
    }
    if (!opts.prompt_parts.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: --mode rpc reads commands from stdin and does not "
                  "accept positional prompts");
    }
    CliPlan plan;
    plan.action = CliAction::kRpc;
    plan.agent_dir = std::move(opts.agent_dir);
    plan.runtime = MakeRuntimeOptions(opts, std::move(session_spec),
                                      thinking_level, offline,
                                      /*async_mcp_startup=*/false);
    plan.runtime.background_tasks_enabled = true;
    plan.runtime.prepare_exec_catalog = true;
    plan.explicit_non_interactive = true;
    plan.has_session_selection_flag = has_session_selection_flag;
    plan.offline = offline;
    plan.verbose = opts.verbose_flag;
    return plan;
  }

  const bool json_mode = opts.mode_arg.has_value() && *opts.mode_arg == "json";
  const bool explicit_non_interactive =
      opts.print_flag || opts.mode_arg.has_value();

  if (!explicit_non_interactive && env.stdin_tty && env.stdout_tty) {
    CliPlan plan;
    plan.action = CliAction::kTui;
    plan.agent_dir = std::move(opts.agent_dir);
    plan.runtime = MakeRuntimeOptions(opts, std::move(session_spec),
                                      thinking_level, offline,
                                      /*async_mcp_startup=*/true);
    plan.runtime.background_tasks_enabled = true;
    plan.prompt_parts = std::move(opts.prompt_parts);
    plan.tui_mode = opts.tui_mode_arg.value_or("");
    plan.use_theme = opts.use_theme_arg.value_or("");
    plan.open_resume_picker = opts.resume_picker;
    plan.offline = offline;
    plan.verbose = opts.verbose_flag;
    return plan;
  }

  if (opts.resume_picker) {
    return FailResumeNonInteractive(
        explicit_non_interactive ? "print" : "non-interactive");
  }

  CliPlan plan;
  plan.action = CliAction::kPrint;
  plan.agent_dir = std::move(opts.agent_dir);
  plan.runtime =
      MakeRuntimeOptions(opts, std::move(session_spec), thinking_level, offline,
                         /*async_mcp_startup=*/false);
  plan.runtime.background_tasks_enabled = false;
  plan.runtime.prepare_exec_catalog = true;
  plan.prompt_parts = std::move(opts.prompt_parts);
  plan.json_mode = json_mode;
  plan.explicit_non_interactive = explicit_non_interactive;
  plan.has_session_selection_flag = has_session_selection_flag;
  plan.offline = offline;
  plan.verbose = opts.verbose_flag;
  return plan;
}

}  // namespace pike::cli
