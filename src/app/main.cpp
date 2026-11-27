#include "pike/cli/CliApp.hpp"
#include "pike/cli/ListModelsCommand.hpp"
#include "pike/cli/McpCommand.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/cli/ProviderCommand.hpp"
#include "pike/cli/SessionCliCommand.hpp"
#include "pike/frontend/AcpServer.hpp"
#include "pike/frontend/DaemonServer.hpp"
#include "pike/tui/TuiApp.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

int DispatchExec(pike::cli::CliPlan& plan, bool stdin_tty) {
  std::string stdin_content;
  if (!stdin_tty) {
    auto piped = pike::cli::ReadPipedStdin();
    if (!piped.has_value()) {
      std::fprintf(stderr, "%s\n", piped.error().Format().c_str());
      return 2;
    }
    stdin_content = std::move(*piped);
  }

  auto built = pike::cli::BuildPrintInput(plan.prompt_parts, stdin_content);
  if (!built.has_value()) {
    std::fprintf(stderr, "%s\n", built.error().Format().c_str());
    return 2;
  }

  if (built->prompts.empty()) {
    if (plan.explicit_non_interactive) {
      std::fprintf(stderr,
                   "Error: no prompt provided; pass prompt text, pipe "
                   "stdin, or use --help\n");
      return 2;
    }
    if (plan.has_session_selection_flag) {
      std::fprintf(stderr,
                   "Error: session flag requires 'pike exec' or a prompt in "
                   "non-interactive mode\n");
      return 2;
    }
    std::fprintf(stdout, "%s", pike::cli::FormatPikeHelp().c_str());
    return 0;
  }

  return pike::cli::RunPrintMode(pike::cli::PrintOptions{
      .output_mode = plan.json_mode ? pike::cli::PrintOutputMode::kJson
                                    : pike::cli::PrintOutputMode::kText,
      .prompts = std::move(built->prompts),
      .initial_images = std::move(built->initial_images),
      .connect_socket = std::move(plan.connect_socket),
      .runtime = std::move(plan.runtime),
  });
}

int DispatchTui(pike::cli::CliPlan& plan) {
  std::string prompt;
  for (const std::string& part : plan.prompt_parts) {
    if (!prompt.empty()) {
      prompt += ' ';
    }
    prompt += part;
  }
  return pike::tui::RunTui(pike::tui::TuiOptions{
      .runtime = std::move(plan.runtime),
      .connect_socket = std::move(plan.connect_socket),
      .tui_mode = std::move(plan.tui_mode),
      .use_theme = std::move(plan.use_theme),
      .open_resume_picker = plan.open_resume_picker,
      .initial_prompt = std::move(prompt),
      .verbose = plan.verbose,
  });
}

int DispatchAcp(pike::cli::CliPlan& plan) {
  auto runtime = pike::frontend::FrontendRuntime::Open(std::move(plan.runtime));
  if (!runtime.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(runtime.error()).c_str());
    return 2;
  }
  return pike::frontend::RunAcpStdio(**runtime);
}

int DispatchDaemon(pike::cli::CliPlan& plan) {
  auto runtime = pike::frontend::FrontendRuntime::Open(std::move(plan.runtime));
  if (!runtime.has_value()) {
    std::fprintf(stderr, "%s\n", pike::FormatError(runtime.error()).c_str());
    return 2;
  }
  pike::frontend::DaemonServer::Config cfg;
  cfg.socket_path = std::move(plan.daemon_socket_path);
  if (plan.daemon_idle_timeout_ms.has_value()) {
    cfg.idle_timeout = std::chrono::milliseconds{
        static_cast<std::int64_t>(*plan.daemon_idle_timeout_ms)};
  }
  return pike::frontend::RunDaemonForeground(**runtime, std::move(cfg));
}

}  // namespace

int main(int argc, char** argv) {
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);

  const char* env_offline = std::getenv("PIKE_OFFLINE");
  const pike::cli::CliEnvironment env{
      .stdin_tty = ::isatty(STDIN_FILENO) != 0,
      .stdout_tty = ::isatty(STDOUT_FILENO) != 0,
      .env_offline =
          env_offline != nullptr ? std::string_view{env_offline} : "",
  };

  auto parsed = pike::cli::ParsePikeCli(argc, argv, env);
  if (!parsed.has_value()) {
    std::fprintf(stderr, "%s\n", parsed.error().message.c_str());
    return 2;
  }

  pike::cli::CliPlan& plan = *parsed;
  if (plan.offline) {
    ::setenv("PIKE_OFFLINE", "1", 1);
  }

  switch (plan.action) {
    case pike::cli::CliAction::kHelp:
      std::fprintf(stdout, "%s", plan.output.c_str());
      return 0;
    case pike::cli::CliAction::kVersion:
      std::fprintf(stdout, "%s\n", plan.output.c_str());
      return 0;
    case pike::cli::CliAction::kMcp: {
      std::vector<std::string_view> mcp_views;
      mcp_views.reserve(plan.mcp_args.size());
      for (const std::string& arg : plan.mcp_args) {
        mcp_views.emplace_back(arg);
      }
      return pike::cli::RunMcpCommand(mcp_views);
    }
    case pike::cli::CliAction::kProvider: {
      std::vector<std::string_view> provider_views;
      provider_views.reserve(plan.provider_args.size());
      for (const std::string& arg : plan.provider_args) {
        provider_views.emplace_back(arg);
      }
      return pike::cli::RunProviderCommand(provider_views);
    }
    case pike::cli::CliAction::kSession:
      return pike::cli::RunSessionCliCommand(plan.session_cli);
    case pike::cli::CliAction::kModels: {
      const std::optional<std::string_view> search =
          plan.list_models_search.has_value()
              ? std::optional<std::string_view>{*plan.list_models_search}
              : std::nullopt;
      return pike::cli::RunListModels(pike::cli::ListModelsOptions{
          .search_pattern = search,
          .offline = plan.offline,
          .refresh = plan.list_models_refresh,
          .all = plan.list_models_all,
      });
    }
    case pike::cli::CliAction::kAcp:
      return DispatchAcp(plan);
    case pike::cli::CliAction::kDaemon:
      return DispatchDaemon(plan);
    case pike::cli::CliAction::kTui:
      return DispatchTui(plan);
    case pike::cli::CliAction::kExec:
      return DispatchExec(plan, env.stdin_tty);
  }
  return 0;
}
