#include "pike/cli/CliApp.hpp"

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
  auto app = pike::cli::MakeDefaultPikeCli();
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
      // Interactive TUI and --print execution are wired in T04/T15.
      std::fprintf(stdout, "%s", app.FormatHelp().c_str());
      return 0;
  }
  return 0;
}
