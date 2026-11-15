#include "pike/cli/CliApp.hpp"
#include "pike/cli/ModelsCommand.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/cli/SessionsCommand.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cstdio>
#include <string>
#include <unistd.h>
#include <vector>

int main(int argc, char** argv) {
  auto app = pike::cli::MakeDefaultPikeCli();

  bool print_mode = false;
  std::string resume_session_id;
  std::string fork_record_id;
  std::vector<std::string> prompt_parts;
  app.AddFlag("--print", "-p", "Compile one prompt, stream the reply, and exit",
              &print_mode)
      .AddOption("--resume", "", "SESSION_ID",
                 "Resume a persisted session (with --print)", &resume_session_id)
      .AddOption("--fork", "", "RECORD_ID",
                 "Fork from an earlier record of the resumed session",
                 &fork_record_id)
      .SetPositionalTarget("prompt", "Prompt text for --print mode",
                           &prompt_parts);
  app.AddSubcommand("models", "List configured model endpoints");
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
    case pike::cli::CliParseAction::kRun:
      if (parsed->matched_subcommand == "models") {
        return pike::cli::RunModelsCommand();
      }
      if (parsed->matched_subcommand == "sessions") {
        return pike::cli::RunSessionsCommand();
      }
      if (!fork_record_id.empty() && resume_session_id.empty()) {
        std::fprintf(stderr, "Error: --fork requires --resume <session-id>\n");
        return 2;
      }

      std::string prompt;
      for (const auto& part : prompt_parts) {
        if (!prompt.empty()) {
          prompt += ' ';
        }
        prompt += part;
      }

      if (print_mode) {
        return pike::cli::RunPrintMode(pike::cli::PrintOptions{
            .prompt = std::move(prompt),
            .resume_session_id = std::move(resume_session_id),
            .fork_record_id = std::move(fork_record_id),
        });
      }

      const bool interactive =
          ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
      if (interactive) {
        return pike::tui::RunTui(pike::tui::TuiOptions{
            .resume_session_id = std::move(resume_session_id),
            .fork_record_id = std::move(fork_record_id),
            .initial_prompt = std::move(prompt),
        });
      }

      if (!resume_session_id.empty()) {
        std::fprintf(stderr, "Error: --resume requires --print\n");
        return 2;
      }
      // Non-interactive invocations without --print keep the historical
      // help output so shell pipelines never block on a TUI.
      std::fprintf(stdout, "%s", app.FormatHelp().c_str());
      return 0;
  }
  return 0;
}
