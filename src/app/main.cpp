#include "pike/ai/Thinking.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/ListModelsCommand.hpp"
#include "pike/cli/McpCommand.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/cli/RpcMode.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

bool IsTruthyEnvFlag(const char* value) {
  if (value == nullptr || value[0] == '\0') {
    return false;
  }
  std::string lower;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(value);
       *p != '\0'; ++p) {
    lower.push_back(static_cast<char>(std::tolower(*p)));
  }
  return lower == "1" || lower == "true" || lower == "yes";
}

std::string FormatFlagConflicts(std::string_view flag,
                                const std::vector<std::string>& conflicts) {
  std::string out = "Error: " + std::string{flag} + " cannot be combined with ";
  for (std::size_t i = 0; i < conflicts.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += conflicts[i];
  }
  return out;
}

bool ValidateSessionFlags(bool continue_flag, bool resume_flag, bool no_session,
                          const std::string& session_arg,
                          const std::string& session_id,
                          const std::string& fork_arg, std::string& error_out) {
  if (!fork_arg.empty()) {
    std::vector<std::string> conflicts;
    if (!session_arg.empty()) conflicts.push_back("--session");
    if (continue_flag) conflicts.push_back("--continue");
    if (resume_flag) conflicts.push_back("--resume");
    if (no_session) conflicts.push_back("--no-session");
    if (!conflicts.empty()) {
      error_out = FormatFlagConflicts("--fork", conflicts);
      return false;
    }
  }
  if (!session_id.empty()) {
    std::vector<std::string> conflicts;
    if (!session_arg.empty()) conflicts.push_back("--session");
    if (continue_flag) conflicts.push_back("--continue");
    if (resume_flag) conflicts.push_back("--resume");
    if (!conflicts.empty()) {
      error_out = FormatFlagConflicts("--session-id", conflicts);
      return false;
    }
    if (!pike::session::IsValidSessionId(session_id)) {
      error_out =
          "Error: Session id must be non-empty, contain only alphanumeric "
          "characters, '-', '_', and '.', and start and end with an "
          "alphanumeric character";
      return false;
    }
  }
  return true;
}

pike::session::SessionOpenSpec BuildSessionOpenSpec(
    bool continue_flag, bool no_session, const std::string& session_arg,
    const std::string& session_id, const std::string& session_dir,
    const std::string& fork_arg, const std::string& session_name) {
  pike::session::SessionOpenSpec spec;
  spec.session_dir = session_dir;
  spec.name = session_name;
  spec.session_id = session_id;

  if (no_session) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
    return spec;
  }
  if (!fork_arg.empty()) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kFork;
    spec.session_arg = fork_arg;
    return spec;
  }
  if (!session_arg.empty()) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kOpen;
    spec.session_arg = session_arg;
    return spec;
  }
  if (continue_flag) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kContinue;
    return spec;
  }
  if (!session_id.empty()) {
    spec.mode = pike::session::SessionOpenSpec::Mode::kSessionId;
    return spec;
  }
  spec.mode = pike::session::SessionOpenSpec::Mode::kNew;
  return spec;
}

struct CliOptions {
  bool print_mode = false;
  std::string mode_arg;
  std::string model_arg;
  std::vector<std::string> models_args;
  bool list_models = false;
  std::string list_models_search;
  std::string thinking_arg;
  std::string export_arg;
  std::string tui_mode_arg;
  std::string use_theme_arg;
  bool offline_flag = false;
  bool verbose_flag = false;
  bool continue_session = false;
  bool resume_picker = false;
  bool no_session = false;
  std::string session_arg;
  std::string session_id;
  std::string session_dir;
  std::string fork_arg;
  std::string session_name;
  std::string system_prompt_arg;
  pike::config::ResourceLoaderOptions resources;
  pike::frontend::FrontendRuntime::ToolFlags tool_flags;
  std::vector<std::string> prompt_parts;
};

void RegisterCliOptions(pike::cli::CliApp& app, CliOptions& opts) {
  app.AddOption("--model", "", "PATTERN",
                "Model pattern or ID (supports provider/id and :thinking)",
                &opts.model_arg)
      .AddMultiOption("--models", "", "PATTERNS",
                      "Comma-separated model patterns for cycling (supports "
                      "globs and :thinking)",
                      &opts.models_args)
      .AddOptionalOption("--list-models", "", "SEARCH",
                         "List available models (with optional fuzzy search)",
                         &opts.list_models, &opts.list_models_search)
      .AddOption("--thinking", "", "LEVEL",
                 "Set thinking level: off, minimal, low, medium, high, xhigh, "
                 "max",
                 &opts.thinking_arg)
      .AddOption("--mode", "", "MODE",
                 "Output mode: text (default), json, or rpc", &opts.mode_arg)
      .AddOption("--tui-mode", "", "MODE",
                 "Interactive TUI mode: fullscreen (default) or regular",
                 &opts.tui_mode_arg)
      .AddFlag("--print", "-p", "Non-interactive mode: process prompt and exit",
               &opts.print_mode)
      .AddOption("--export", "", "FILE",
                 "Export session JSONL file to HTML and exit (optional "
                 "[output] positional)",
                 &opts.export_arg)
      .AddFlag("--offline", "",
               "Disable startup network operations (same as PIKE_OFFLINE=1)",
               &opts.offline_flag)
      .AddFlag("--verbose", "",
               "Force verbose startup (overrides quietStartup setting)",
               &opts.verbose_flag)
      .AddFlag("--continue", "-c",
               "Continue the most recent session for the current directory",
               &opts.continue_session)
      .AddFlag("--resume", "-r", "Pick a session to resume",
               &opts.resume_picker)
      .AddFlag("--no-session", "", "Don't save session (ephemeral)",
               &opts.no_session)
      .AddOption("--session", "", "PATH|ID",
                 "Open a session by file path or full/partial ID",
                 &opts.session_arg)
      .AddOption("--session-id", "", "ID",
                 "Use current directory's existing session with ID, creating "
                 "it otherwise",
                 &opts.session_id)
      .AddOption("--session-dir", "", "DIR",
                 "Directory for session storage and lookup", &opts.session_dir)
      .AddOption("--fork", "", "PATH|ID",
                 "Fork a session by file path or full/partial ID into the "
                 "current directory",
                 &opts.fork_arg)
      .AddOption("--name", "-n", "NAME", "Set session display name",
                 &opts.session_name)
      .AddMultiOption("--tools", "-t", "LIST",
                      "Select active tools (comma-separated allowlist or "
                      "+name/-name modifiers)",
                      &opts.tool_flags.tools)
      .AddMultiOption("--exclude-tools", "-xt", "LIST",
                      "Exclude tools from the active set (comma-separated)",
                      &opts.tool_flags.exclude_tools)
      .AddFlag("--no-builtin-tools", "-nbt",
               "Disable built-in tools while keeping MCP/dynamic tools",
               &opts.tool_flags.no_builtin_tools)
      .AddFlag("--no-tools", "-nt", "Disable all tools",
               &opts.tool_flags.no_tools)
      .AddFlag("--no-mcp", "", "Disable MCP server loading and tools",
               &opts.tool_flags.no_mcp)
      .AddOption("--system-prompt", "", "TEXT|FILE",
                 "Override default system prompt with text or file contents",
                 &opts.system_prompt_arg)
      .AddMultiOption("--append-system-prompt", "", "TEXT|FILE",
                      "Append text or file contents to the system prompt "
                      "(repeatable)",
                      &opts.resources.append_system_prompt)
      .AddFlag("--no-context-files", "-nc",
               "Disable AGENTS.md and CLAUDE.md discovery and loading",
               &opts.resources.no_context_files)
      .AddMultiOption("--skill", "", "PATH",
                      "Load a skill file or directory (repeatable)",
                      &opts.resources.additional_skill_paths)
      .AddFlag("--no-skills", "-ns", "Disable skills discovery and loading",
               &opts.resources.no_skills)
      .AddMultiOption("--prompt-template", "", "PATH",
                      "Load a prompt template file or directory (repeatable)",
                      &opts.resources.additional_prompt_template_paths)
      .AddFlag("--no-prompt-templates", "-np",
               "Disable prompt template discovery and loading",
               &opts.resources.no_prompt_templates)
      .AddMultiOption("--theme", "", "PATH",
                      "Load a theme file or directory (repeatable)",
                      &opts.resources.additional_theme_paths)
      .AddOption("--use-theme", "", "NAME",
                 "Set the initial interactive theme for this run",
                 &opts.use_theme_arg)
      .AddFlag("--no-themes", "", "Disable theme discovery and loading",
               &opts.resources.no_themes)
      .AddFlagCallback(
          "--approve", "-a", "Trust project-local files for this run",
          [&opts]() { opts.resources.project_trust_override = true; })
      .AddFlagCallback(
          "--no-approve", "-na", "Ignore project-local files for this run",
          [&opts]() { opts.resources.project_trust_override = false; })
      .SetPositionalTarget(
          "prompt",
          "Prompt text (repeatable; @path adds a text or image file; -- ends "
          "options)",
          &opts.prompt_parts);
  app.AddSubcommand("mcp", "Manage MCP servers (add|remove|list|login|logout)");
}

bool ValidateModeAndThinking(
    const CliOptions& opts,
    std::optional<pike::ai::ThinkingLevel>& thinking_level) {
  if (!opts.mode_arg.empty() && opts.mode_arg != "text" &&
      opts.mode_arg != "json" && opts.mode_arg != "rpc") {
    std::fprintf(stderr,
                 "Error: Invalid mode \"%s\". Valid values: text, json, "
                 "rpc\n",
                 opts.mode_arg.c_str());
    return false;
  }

  if (!opts.tui_mode_arg.empty() && opts.tui_mode_arg != "fullscreen" &&
      opts.tui_mode_arg != "regular") {
    std::fprintf(stderr,
                 "Error: Invalid --tui-mode \"%s\". Valid values: "
                 "fullscreen, regular\n",
                 opts.tui_mode_arg.c_str());
    return false;
  }

  if (!opts.thinking_arg.empty()) {
    thinking_level = pike::ai::ParseThinkingLevel(opts.thinking_arg);
    if (!thinking_level.has_value()) {
      std::fprintf(stderr,
                   "Error: Invalid thinking level \"%s\". Valid values: off, "
                   "minimal, low, medium, high, xhigh, max\n",
                   opts.thinking_arg.c_str());
      return false;
    }
  }
  return true;
}

int DispatchRpc(CliOptions& opts,
                const pike::session::SessionOpenSpec& session_spec,
                std::optional<pike::ai::ThinkingLevel> thinking_level,
                bool offline) {
  for (const std::string& part : opts.prompt_parts) {
    if (!part.empty() && part.front() == '@') {
      std::fprintf(stderr,
                   "Error: @file arguments are not supported in RPC "
                   "mode\n");
      return 2;
    }
  }
  if (opts.resume_picker) {
    std::fprintf(stderr,
                 "Error: --resume requires an interactive terminal; use "
                 "--session <path|id> or --continue in RPC mode\n");
    return 2;
  }
  return pike::cli::RunRpcMode(pike::cli::RpcOptions{
      .session = session_spec,
      .resources = std::move(opts.resources),
      .tools = std::move(opts.tool_flags),
      .model_pattern = std::move(opts.model_arg),
      .model_scope_patterns = std::move(opts.models_args),
      .thinking_level = thinking_level,
      .offline = offline,
      .verbose = opts.verbose_flag,
  });
}

int DispatchTui(CliOptions& opts,
                const pike::session::SessionOpenSpec& session_spec,
                std::optional<pike::ai::ThinkingLevel> thinking_level,
                bool offline) {
  std::string prompt;
  for (const auto& part : opts.prompt_parts) {
    if (!prompt.empty()) {
      prompt += ' ';
    }
    prompt += part;
  }
  return pike::tui::RunTui(pike::tui::TuiOptions{
      .session = session_spec,
      .resources = std::move(opts.resources),
      .tools = std::move(opts.tool_flags),
      .model_pattern = std::move(opts.model_arg),
      .model_scope_patterns = std::move(opts.models_args),
      .thinking_level = thinking_level,
      .tui_mode = std::move(opts.tui_mode_arg),
      .use_theme = std::move(opts.use_theme_arg),
      .offline = offline,
      .verbose = opts.verbose_flag,
      .open_resume_picker = opts.resume_picker,
      .initial_prompt = std::move(prompt),
  });
}

int DispatchPrint(CliOptions& opts, const pike::cli::CliApp& app,
                  const pike::session::SessionOpenSpec& session_spec,
                  std::optional<pike::ai::ThinkingLevel> thinking_level,
                  bool offline, bool json_mode, bool explicit_non_interactive,
                  bool stdin_tty) {
  if (opts.resume_picker) {
    std::fprintf(stderr,
                 "Error: --resume requires an interactive terminal; use "
                 "--session <path|id> or --continue in print mode\n");
    return 2;
  }

  std::string stdin_content;
  if (!stdin_tty) {
    auto piped = pike::cli::ReadPipedStdin();
    if (!piped.has_value()) {
      std::fprintf(stderr, "%s\n", piped.error().Format().c_str());
      return 2;
    }
    stdin_content = std::move(*piped);
  }

  auto built = pike::cli::BuildPrintInput(opts.prompt_parts, stdin_content);
  if (!built.has_value()) {
    std::fprintf(stderr, "%s\n", built.error().Format().c_str());
    return 2;
  }

  if (built->prompts.empty()) {
    if (explicit_non_interactive) {
      std::fprintf(stderr,
                   "Error: no prompt provided; pass prompt text, pipe "
                   "stdin, or use --help\n");
      return 2;
    }
    if (!opts.session_arg.empty() || !opts.fork_arg.empty() ||
        opts.continue_session) {
      std::fprintf(stderr,
                   "Error: session flag requires --print or a prompt in "
                   "non-interactive mode\n");
      return 2;
    }
    std::fprintf(stdout, "%s", app.FormatHelp().c_str());
    return 0;
  }

  return pike::cli::RunPrintMode(pike::cli::PrintOptions{
      .output_mode = json_mode ? pike::cli::PrintOutputMode::kJson
                               : pike::cli::PrintOutputMode::kText,
      .prompts = std::move(built->prompts),
      .initial_images = std::move(built->initial_images),
      .session = session_spec,
      .resources = std::move(opts.resources),
      .tools = std::move(opts.tool_flags),
      .model_pattern = std::move(opts.model_arg),
      .model_scope_patterns = std::move(opts.models_args),
      .thinking_level = thinking_level,
      .offline = offline,
      .verbose = opts.verbose_flag,
  });
}

int RunCliAction(CliOptions& opts, const pike::cli::CliApp& app,
                 std::string_view matched_subcommand) {
  if (matched_subcommand == "mcp") {
    return pike::cli::RunMcpCommand({});
  }

  const bool offline =
      opts.offline_flag || IsTruthyEnvFlag(std::getenv("PIKE_OFFLINE"));
  if (offline) {
    ::setenv("PIKE_OFFLINE", "1", 1);
  }

  std::optional<pike::ai::ThinkingLevel> thinking_level;
  if (!ValidateModeAndThinking(opts, thinking_level)) {
    return 2;
  }

  if (!opts.export_arg.empty()) {
    const std::string_view output_path =
        !opts.prompt_parts.empty() ? std::string_view{opts.prompt_parts.front()}
                                   : std::string_view{};
    auto exported =
        pike::session::ExportSessionFileToHtml(opts.export_arg, output_path);
    if (!exported.has_value()) {
      std::fprintf(stderr, "%s\n", pike::FormatError(exported.error()).c_str());
      return 1;
    }
    std::fprintf(stdout, "Exported to: %s\n", exported->c_str());
    return 0;
  }

  if (opts.list_models) {
    const std::optional<std::string_view> search =
        opts.list_models_search.empty()
            ? std::nullopt
            : std::optional<std::string_view>{opts.list_models_search};
    return pike::cli::RunListModels(search, offline);
  }

  std::string flag_error;
  if (!ValidateSessionFlags(opts.continue_session, opts.resume_picker,
                            opts.no_session, opts.session_arg, opts.session_id,
                            opts.fork_arg, flag_error)) {
    std::fprintf(stderr, "%s\n", flag_error.c_str());
    return 2;
  }

  if (!opts.system_prompt_arg.empty()) {
    opts.resources.system_prompt = opts.system_prompt_arg;
  }

  const pike::session::SessionOpenSpec session_spec = BuildSessionOpenSpec(
      opts.continue_session, opts.no_session, opts.session_arg, opts.session_id,
      opts.session_dir, opts.fork_arg, opts.session_name);

  if (opts.mode_arg == "rpc") {
    return DispatchRpc(opts, session_spec, thinking_level, offline);
  }

  const bool json_mode = (opts.mode_arg == "json");
  const bool explicit_non_interactive =
      opts.print_mode || json_mode || (opts.mode_arg == "text");

  const bool stdin_tty = ::isatty(STDIN_FILENO) != 0;
  const bool stdout_tty = ::isatty(STDOUT_FILENO) != 0;
  if (!explicit_non_interactive && stdin_tty && stdout_tty) {
    return DispatchTui(opts, session_spec, thinking_level, offline);
  }

  return DispatchPrint(opts, app, session_spec, thinking_level, offline,
                       json_mode, explicit_non_interactive, stdin_tty);
}

}  // namespace

int main(int argc, char** argv) {
  // Advertise Pike coding-agent process identity (matching pi's AI_AGENT /
  // PI_CODING_AGENT conventions, ADR-0008).
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);

  if (argc >= 2 && std::string_view{argv[1]} == "mcp") {
    std::vector<std::string_view> mcp_args;
    mcp_args.reserve(static_cast<std::size_t>(argc - 2));
    for (int i = 2; i < argc; ++i) {
      mcp_args.emplace_back(argv[i]);
    }
    return pike::cli::RunMcpCommand(mcp_args);
  }

  auto app = pike::cli::MakeDefaultPikeCli();
  CliOptions opts;
  RegisterCliOptions(app, opts);

  auto parsed = app.Parse(argc, argv);
  if (!parsed.has_value()) {
    const std::string err_text = parsed.error().Format();
    std::fprintf(stderr, "%s\n", err_text.c_str());
    return 2;
  }

  switch (parsed->action) {
    case pike::cli::CliParseAction::kHelp:
    case pike::cli::CliParseAction::kVersion:
      std::fprintf(stdout, "%s\n", parsed->output.c_str());
      return 0;
    case pike::cli::CliParseAction::kRun:
      return RunCliAction(opts, app, parsed->matched_subcommand);
  }
  return 0;
}
