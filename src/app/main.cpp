#include "pike/cli/CliApp.hpp"
#include "pike/cli/ModelsCommand.hpp"
#include "pike/cli/PrintMode.hpp"

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
  auto app = pike::cli::MakeDefaultPikeCli();

  bool print_mode = false;
  std::vector<std::string> prompt_parts;
  app.AddFlag("--print", "-p", "Compile one prompt, stream the reply, and exit",
              &print_mode)
      .SetPositionalTarget("prompt", "Prompt text for --print mode",
                           &prompt_parts);
  app.AddSubcommand("models", "List configured model endpoints");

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
      if (print_mode) {
        std::string prompt;
        for (const auto& part : prompt_parts) {
          if (!prompt.empty()) {
            prompt += ' ';
          }
          prompt += part;
        }
        return pike::cli::RunPrintMode(pike::cli::PrintOptions{.prompt = std::move(prompt)});
      }
      // Interactive TUI is wired in T15.
      std::fprintf(stdout, "%s", app.FormatHelp().c_str());
      return 0;
  }
  return 0;
}
