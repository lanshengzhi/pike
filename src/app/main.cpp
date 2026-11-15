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
  app.AddFlag("--print", "-p",
              "Run prompts in text print mode and exit", &print_mode)
      .AddOption("--resume", "", "SESSION_ID",
                 "Resume a persisted session", &resume_session_id)
      .AddOption("--fork", "", "RECORD_ID",
                 "Fork from an earlier record of the resumed session",
                 &fork_record_id)
      .SetPositionalTarget("prompt",
                           "Prompt text (repeatable; @path adds a text file)",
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

      const bool stdin_tty = ::isatty(STDIN_FILENO) != 0;
      const bool stdout_tty = ::isatty(STDOUT_FILENO) != 0;
      const bool interactive = stdin_tty && stdout_tty;
      // Redirected input/output selects print mode unless --print already did.
      // Both streams must be terminals for the TUI, so shell pipelines never
      // block waiting for a renderer they cannot display.
      if (!print_mode && interactive) {
        std::string prompt;
        for (const auto& part : prompt_parts) {
          if (!prompt.empty()) {
            prompt += ' ';
          }
          prompt += part;
        }
        return pike::tui::RunTui(pike::tui::TuiOptions{
            .resume_session_id = std::move(resume_session_id),
            .fork_record_id = std::move(fork_record_id),
            .initial_prompt = std::move(prompt),
        });
      }

      // Explicit --print and automatic non-TTY print share one input path:
      // piped stdin becomes the first prompt's prefix, @path arguments add
      // text files to that first prompt, and every other positional is an
      // ordered follow-up prompt in the same session.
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
        if (!resume_session_id.empty()) {
          std::fprintf(stderr, "Error: --resume requires --print\n");
          return 2;
        }
        if (print_mode) {
          std::fprintf(stderr,
                       "Error: no prompt provided; pass prompt text, pipe "
                       "stdin, or use --help\n");
          return 2;
        }
        // Implicit non-TTY invocation with no prompt keeps the historical
        // help output so shell pipelines never block on a TUI.
        std::fprintf(stdout, "%s", app.FormatHelp().c_str());
        return 0;
      }

      return pike::cli::RunPrintMode(pike::cli::PrintOptions{
          .prompts = std::move(*prompts),
          .resume_session_id = std::move(resume_session_id),
          .fork_record_id = std::move(fork_record_id),
      });
  }
  return 0;
}
