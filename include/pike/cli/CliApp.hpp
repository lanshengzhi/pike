#pragma once

#include "pike/cli/DaemonCommand.hpp"
#include "pike/cli/SessionCliCommand.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli {

enum class CliAction : std::uint8_t {
  kHelp = 0,
  kVersion,
  kMcp,
  kProvider,
  kProbe,
  kSession,
  kDaemon,
  kGenerate,
  kModels,
  kTui,
  kPrint,
  kHost,
  kAgents,
  kHooks,
};

// Host environment facts supplied by main() (or faked in unit tests) so CLI
// parsing and mode selection stay pure without calling getenv/isatty.
struct CliEnvironment {
  bool stdin_tty{false};
  bool stdout_tty{false};
  std::string_view env_offline{};
  std::string_view env_daemon{};
};

// Parsed and validated execution plan for one `pike` invocation.
struct CliPlan {
  CliAction action{CliAction::kPrint};

  // kHelp / kVersion: formatted text to print on stdout.
  std::string output{};

  // Optional `--agent-dir <dir>` unified profile directory override.
  std::optional<std::string> agent_dir{};

  // kMcp: arguments following the leading `mcp` subcommand, forwarded verbatim
  // to RunMcpCommand.
  std::vector<std::string> mcp_args{};

  // kHooks: arguments following the leading `hooks` subcommand, forwarded
  // verbatim to RunHooksCommand.
  std::vector<std::string> hooks_args{};

  // kProvider: arguments following the leading `provider` subcommand, forwarded
  // verbatim to RunProviderCommand.
  std::vector<std::string> provider_args{};

  // kProbe: arguments following the leading `probe` subcommand, forwarded
  // verbatim to RunProbeCommand.
  std::vector<std::string> probe_args{};

  // kSession: parsed `pike session <list|search|export|import|delete>` plan.
  SessionCliPlan session_cli{};

  // kDaemon: arguments following the leading `daemon` subcommand, forwarded
  // verbatim to RunDaemonCommand.
  std::vector<std::string> daemon_args{};

  // kGenerate: arguments following the leading `generate` subcommand,
  // forwarded verbatim to RunGenerateCommand.
  std::vector<std::string> generate_args{};

  // kModels: optional fuzzy search query and flags (`pike --list-models
  // [SEARCH] [--offline] [--refresh] [--all]`).
  std::optional<std::string> list_models_search{};
  bool list_models_refresh{false};
  bool list_models_all{false};

  // kTui / kPrint / kHost: validated runtime and session configuration.
  pike::frontend::SessionChannel::Options runtime{};

  // kAgents: maximum number of independent Prompt Runs in flight.
  std::size_t agent_max_concurrency{4};
  // kAgents: warm shared model prefix cache with a leader turn before fanning
  // out sibling tasks in the same model group.
  bool agent_warm_prefix_cache{false};

  // kTui / kPrint: positional prompt tokens (including `@path` arguments).
  std::vector<std::string> prompt_parts{};

  // kTui: interactive TUI options.
  std::string tui_mode{};
  std::string use_theme{};
  bool open_resume_picker{false};

  // kPrint: headless output format (`--mode json`) and explicitness (`-p` /
  // `--mode`).
  bool json_mode{false};
  bool explicit_non_interactive{false};
  bool has_session_selection_flag{false};

  // Process-wide flags.
  bool offline{false};
  bool verbose{false};

  // Opt-in headless daemon routing policy (`--daemon[=auto|on|off]`,
  // `--no-daemon`, `--daemon-socket`, `--daemon-key`, `PIKE_DAEMON`).
  DaemonRoutingMode daemon_mode{DaemonRoutingMode::kOff};
  std::string daemon_socket{};
  std::string daemon_key{};
};

// Parses and validates a `pike` command line (`args[0]` is `argv[0]`).
[[nodiscard]] Result<CliPlan> ParsePikeCli(
    std::span<const std::string_view> args, const CliEnvironment& env = {});
[[nodiscard]] Result<CliPlan> ParsePikeCli(int argc, const char* const* argv,
                                           const CliEnvironment& env = {});

[[nodiscard]] std::string FormatPikeHelp();
[[nodiscard]] std::string FormatPikeVersion();

}  // namespace pike::cli
