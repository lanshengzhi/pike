#include "pike/cli/CliApp.hpp"
#include "pike/cli/ModelsCommand.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/cli/SessionsCommand.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cstdio>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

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

}  // namespace

int main(int argc, char** argv) {
  auto app = pike::cli::MakeDefaultPikeCli();

  bool print_mode = false;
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
  std::vector<std::string> prompt_parts;
  app.AddFlag("--print", "-p", "Run prompts in text print mode and exit",
              &print_mode)
      .AddFlag("--continue", "-c",
               "Continue the most recent session for the current directory",
               &continue_session)
      .AddFlag("--resume", "-r", "Pick a session to resume", &resume_picker)
      .AddFlag("--no-session", "", "Don't save session (ephemeral)",
               &no_session)
      .AddOption("--session", "", "PATH|ID",
                 "Open a session by file path or full/partial ID", &session_arg)
      .AddOption("--session-id", "", "ID",
                 "Use current directory's existing session with ID, creating "
                 "it otherwise",
                 &session_id)
      .AddOption("--session-dir", "", "DIR",
                 "Directory for session storage and lookup", &session_dir)
      .AddOption("--fork", "", "PATH|ID",
                 "Fork a session by file path or full/partial ID into the "
                 "current directory",
                 &fork_arg)
      .AddOption("--name", "-n", "NAME", "Set session display name",
                 &session_name)
      .AddOption("--system-prompt", "", "TEXT|FILE",
                 "Override default system prompt with text or file contents",
                 &system_prompt_arg)
      .AddMultiOption("--append-system-prompt", "", "TEXT|FILE",
                      "Append text or file contents to the system prompt "
                      "(repeatable)",
                      &resources.append_system_prompt)
      .AddFlag("--no-context-files", "-nc",
               "Disable AGENTS.md and CLAUDE.md discovery and loading",
               &resources.no_context_files)
      .AddMultiOption("--skill", "", "PATH",
                      "Load a skill file or directory (repeatable)",
                      &resources.additional_skill_paths)
      .AddFlag("--no-skills", "-ns", "Disable skills discovery and loading",
               &resources.no_skills)
      .AddMultiOption("--prompt-template", "", "PATH",
                      "Load a prompt template file or directory (repeatable)",
                      &resources.additional_prompt_template_paths)
      .AddFlag("--no-prompt-templates", "-np",
               "Disable prompt template discovery and loading",
               &resources.no_prompt_templates)
      .AddFlagCallback(
          "--approve", "-a", "Trust project-local files for this run",
          [&resources]() { resources.project_trust_override = true; })
      .AddFlagCallback(
          "--no-approve", "-na", "Ignore project-local files for this run",
          [&resources]() { resources.project_trust_override = false; })
      .SetPositionalTarget("prompt",
                           "Prompt text (repeatable; @path adds a text file)",
                           &prompt_parts);
  app.AddSubcommand("models", "List magpie chat models");
  app.AddSubcommand("sessions", "List persisted sessions");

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
    case pike::cli::CliParseAction::kRun: {
      if (parsed->matched_subcommand == "models") {
        return pike::cli::RunModelsCommand();
      }
      if (parsed->matched_subcommand == "sessions") {
        return pike::cli::RunSessionsCommand(session_dir);
      }

      std::string flag_error;
      if (!ValidateSessionFlags(continue_session, resume_picker, no_session,
                                session_arg, session_id, fork_arg,
                                flag_error)) {
        std::fprintf(stderr, "%s\n", flag_error.c_str());
        return 2;
      }

      if (!system_prompt_arg.empty()) {
        resources.system_prompt = system_prompt_arg;
      }

      const pike::session::SessionOpenSpec session_spec =
          BuildSessionOpenSpec(continue_session, no_session, session_arg,
                               session_id, session_dir, fork_arg, session_name);

      const bool stdin_tty = ::isatty(STDIN_FILENO) != 0;
      const bool stdout_tty = ::isatty(STDOUT_FILENO) != 0;
      const bool interactive = stdin_tty && stdout_tty;

      if (!print_mode && interactive) {
        std::string prompt;
        for (const auto& part : prompt_parts) {
          if (!prompt.empty()) {
            prompt += ' ';
          }
          prompt += part;
        }
        return pike::tui::RunTui(pike::tui::TuiOptions{
            .session = session_spec,
            .resources = std::move(resources),
            .open_resume_picker = resume_picker,
            .initial_prompt = std::move(prompt),
        });
      }

      if (resume_picker) {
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

      auto prompts = pike::cli::BuildPrintPrompts(prompt_parts, stdin_content);
      if (!prompts.has_value()) {
        std::fprintf(stderr, "%s\n", prompts.error().Format().c_str());
        return 2;
      }

      if (prompts->empty()) {
        if (print_mode) {
          std::fprintf(stderr,
                       "Error: no prompt provided; pass prompt text, pipe "
                       "stdin, or use --help\n");
          return 2;
        }
        if (!session_arg.empty() || !fork_arg.empty() || continue_session) {
          std::fprintf(stderr,
                       "Error: session flag requires --print or a prompt in "
                       "non-interactive mode\n");
          return 2;
        }
        std::fprintf(stdout, "%s", app.FormatHelp().c_str());
        return 0;
      }

      return pike::cli::RunPrintMode(pike::cli::PrintOptions{
          .prompts = std::move(*prompts),
          .session = session_spec,
          .resources = std::move(resources),
      });
    }
  }
  return 0;
}
