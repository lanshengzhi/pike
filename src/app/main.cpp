#include "pike/cli/AgentsMode.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/cli/GenerateCommand.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/cli/HooksCommand.hpp"
#include "pike/cli/ListModelsCommand.hpp"
#include "pike/cli/McpCommand.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/cli/ProbeCommand.hpp"
#include "pike/cli/ProviderCommand.hpp"
#include "pike/cli/SessionCliCommand.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/frontend/TerminalText.hpp"
#include "pike/tools/CodemodeWorker.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

int DispatchPrint(pike::cli::CliPlan& plan, bool stdin_tty) {
  std::string stdin_content;
  if (!stdin_tty) {
    auto piped = pike::cli::ReadPipedStdin();
    if (!piped.has_value()) {
      std::fprintf(
          stderr, "%s\n",
          pike::frontend::TextForOutput(STDERR_FILENO, piped.error().Format())
              .c_str());
      return 2;
    }
    stdin_content = std::move(*piped);
  }

  auto built = pike::cli::BuildPrintInput(plan.prompt_parts, stdin_content);
  if (!built.has_value()) {
    std::fprintf(
        stderr, "%s\n",
        pike::frontend::TextForOutput(STDERR_FILENO, built.error().Format())
            .c_str());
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
                   "Error: session flag requires '-p' or a prompt in "
                   "non-interactive mode\n");
      return 2;
    }
    std::fprintf(stdout, "%s", pike::cli::FormatPikeHelp().c_str());
    return 0;
  }

  pike::cli::PrintOptions print_opts{
      .output_mode = plan.json_mode ? pike::cli::PrintOutputMode::kJson
                                    : pike::cli::PrintOutputMode::kText,
      .prompts = std::move(built->prompts),
      .initial_attachments = std::move(built->initial_attachments),
      .runtime = std::move(plan.runtime),
  };
  if (plan.daemon_mode != pike::cli::DaemonRoutingMode::kOff) {
    if (const auto rc = pike::cli::TryRunPrintViaDaemon(
            print_opts,
            pike::cli::DaemonRouteOptions{
                .mode = plan.daemon_mode,
                .socket_path = std::move(plan.daemon_socket),
                .session_key = std::move(plan.daemon_key),
            });
        rc.has_value()) {
      return *rc;
    }
  }
  return pike::cli::RunPrintMode(print_opts);
}

int DispatchTui(pike::cli::CliPlan& plan) {
  auto built = pike::cli::BuildPrintInput(plan.prompt_parts, {});
  if (!built.has_value()) {
    std::fprintf(
        stderr, "%s\n",
        pike::frontend::TextForOutput(STDERR_FILENO, built.error().Format())
            .c_str());
    return 2;
  }
  return pike::tui::RunTui(pike::tui::TuiOptions{
      .runtime = std::move(plan.runtime),
      .tui_mode = std::move(plan.tui_mode),
      .use_theme = std::move(plan.use_theme),
      .open_resume_picker = plan.open_resume_picker,
      .initial_messages = std::move(built->prompts),
      .initial_attachments = std::move(built->initial_attachments),
      .verbose = plan.verbose,
  });
}

bool HasAnyProxyEnv() noexcept {
  for (const char* var : {"ALL_PROXY", "HTTPS_PROXY", "HTTP_PROXY", "all_proxy",
                          "https_proxy", "http_proxy"}) {
    if (const char* v = std::getenv(var); v != nullptr && v[0] != '\0') {
      return true;
    }
  }
  return false;
}

// The proxy belongs to the process: every session and every command uses it, so
// it comes from the user's config.json and is set before anything connects.
void ApplyUserHttpProxy() {
  if (HasAnyProxyEnv()) return;
  const auto config_dir = pike::config::ResolveConfigDir({});
  if (!config_dir.has_value()) return;
  const auto user =
      pike::config::LoadSettings({}, *config_dir, /*project_trusted=*/false)
          .user;
  if (user.http_proxy) ::setenv("ALL_PROXY", user.http_proxy->c_str(), 1);
}

// Marks Pike's own process as not dumpable before any file, thread or model
// work so same-user processes (including model commands) cannot read its
// environment or memory (L5 Q322, #259). Only an explicit CMake build option
// leaves it dumpable for local debugging, never an environment variable.
int ProtectOwnProcessAtStartup() {
#if defined(PIKE_PROCESS_DUMPABLE) && PIKE_PROCESS_DUMPABLE
  return 0;
#else
  if (::prctl(PR_SET_DUMPABLE, 0UL, 0UL, 0UL, 0UL) == 0) {
    return 0;
  }
  const int err = errno;
  std::fprintf(
      stderr,
      "Error: cannot disable process dumping to protect Pike's memory and "
      "environment (prctl(PR_SET_DUMPABLE, 0) failed: %s); refusing to start. "
      "Build with -DPIKE_PROCESS_DUMPABLE=ON only for local debugging.\n",
      std::strerror(err));
  return 2;
#endif
}

}  // namespace

int main(int argc, char** argv) {
  if (pike::tools::IsCodemodeWorkerInvocation(argc, argv)) {
    return pike::tools::RunCodemodeWorkerProcess();
  }

  if (const int protect_rc = ProtectOwnProcessAtStartup(); protect_rc != 0) {
    return protect_rc;
  }

  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);

  const char* env_offline = std::getenv("PIKE_OFFLINE");
  const char* env_daemon = std::getenv("PIKE_DAEMON");
  const pike::cli::CliEnvironment env{
      .stdin_tty = ::isatty(STDIN_FILENO) != 0,
      .stdout_tty = ::isatty(STDOUT_FILENO) != 0,
      .env_offline =
          env_offline != nullptr ? std::string_view{env_offline} : "",
      .env_daemon = env_daemon != nullptr ? std::string_view{env_daemon} : "",
  };

  auto parsed = pike::cli::ParsePikeCli(argc, argv, env);
  if (!parsed.has_value()) {
    std::fprintf(
        stderr, "%s\n",
        pike::frontend::TextForOutput(STDERR_FILENO, parsed.error().message)
            .c_str());
    return 2;
  }

  pike::cli::CliPlan& plan = *parsed;
  if (plan.agent_dir.has_value()) {
    const std::string resolved = pike::config::ResolvePath(*plan.agent_dir);
    ::setenv("PIKE_AGENT_DIR", resolved.c_str(), 1);
    ::setenv("PIKE_CONFIG_DIR", resolved.c_str(), 1);
    ::setenv("PIKE_DATA_DIR", resolved.c_str(), 1);
    ::setenv("PIKE_STATE_DIR", resolved.c_str(), 1);
  }
  if (plan.offline) {
    ::setenv("PIKE_OFFLINE", "1", 1);
  }
  ApplyUserHttpProxy();

  switch (plan.action) {
    case pike::cli::CliAction::kHelp:
      std::fprintf(
          stdout, "%s",
          pike::frontend::TextForOutput(STDOUT_FILENO, plan.output).c_str());
      return 0;
    case pike::cli::CliAction::kVersion:
      std::fprintf(
          stdout, "%s\n",
          pike::frontend::TextForOutput(STDOUT_FILENO, plan.output).c_str());
      return 0;
    case pike::cli::CliAction::kMcp: {
      std::vector<std::string_view> mcp_views;
      mcp_views.reserve(plan.mcp_args.size());
      for (const std::string& arg : plan.mcp_args) {
        mcp_views.emplace_back(arg);
      }
      return pike::cli::RunMcpCommand(mcp_views);
    }
    case pike::cli::CliAction::kHooks: {
      std::vector<std::string_view> hooks_views;
      hooks_views.reserve(plan.hooks_args.size());
      for (const std::string& arg : plan.hooks_args) {
        hooks_views.emplace_back(arg);
      }
      return pike::cli::RunHooksCommand(hooks_views);
    }
    case pike::cli::CliAction::kProvider: {
      std::vector<std::string_view> provider_views;
      provider_views.reserve(plan.provider_args.size());
      for (const std::string& arg : plan.provider_args) {
        provider_views.emplace_back(arg);
      }
      return pike::cli::RunProviderCommand(provider_views);
    }
    case pike::cli::CliAction::kProbe: {
      std::vector<std::string_view> probe_views;
      probe_views.reserve(plan.probe_args.size());
      for (const std::string& arg : plan.probe_args) {
        probe_views.emplace_back(arg);
      }
      return pike::cli::RunProbeCommand(probe_views);
    }
    case pike::cli::CliAction::kSession:
      return pike::cli::RunSessionCliCommand(plan.session_cli);
    case pike::cli::CliAction::kDaemon: {
      std::vector<std::string_view> daemon_views;
      daemon_views.reserve(plan.daemon_args.size());
      for (const std::string& arg : plan.daemon_args) {
        daemon_views.emplace_back(arg);
      }
      return pike::cli::RunDaemonCommand(daemon_views);
    }
    case pike::cli::CliAction::kGenerate: {
      std::vector<std::string_view> generate_views;
      generate_views.reserve(plan.generate_args.size());
      for (const std::string& arg : plan.generate_args) {
        generate_views.emplace_back(arg);
      }
      return pike::cli::RunGenerateCommand(generate_views);
    }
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
    case pike::cli::CliAction::kTui:
      return DispatchTui(plan);
    case pike::cli::CliAction::kPrint:
      return DispatchPrint(plan, env.stdin_tty);
    case pike::cli::CliAction::kHost: {
      pike::cli::HostOptions host_opts{
          .spec = plan.runtime.spec.ResolvePathsForWire(),
      };
      if (plan.daemon_mode != pike::cli::DaemonRoutingMode::kOff) {
        if (const auto rc = pike::cli::TryRunHostViaDaemon(
                host_opts,
                pike::cli::DaemonRouteOptions{
                    .mode = plan.daemon_mode,
                    .socket_path = std::move(plan.daemon_socket),
                    .session_key = std::move(plan.daemon_key),
                });
            rc.has_value()) {
          return *rc;
        }
      }
      return pike::cli::RunHostMode(host_opts);
    }
    case pike::cli::CliAction::kAgents:
      return pike::cli::RunAgentsMode(pike::cli::AgentsOptions{
          .runtime = std::move(plan.runtime),
          .max_concurrency = plan.agent_max_concurrency,
          .warm_prefix_cache = plan.agent_warm_prefix_cache,
      });
  }
  return 0;
}
