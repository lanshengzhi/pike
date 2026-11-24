#pragma once

#include "pike/cli/SessionCliCommand.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/support/Result.hpp"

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
  kSession,
  kModels,
  kAcp,
  kDaemon,
  kTui,
  kExec,

  // Compatibility aliases:
  kListModels = kModels,
  kPrint = kExec,
};

// Host environment facts supplied by main() (or faked in unit tests) so CLI
// parsing and mode selection stay pure without calling getenv/isatty.
struct CliEnvironment {
  bool stdin_tty{false};
  bool stdout_tty{false};
  std::string_view env_offline{};
};

// Parsed and validated execution plan for one `pike` invocation.
struct CliPlan {
  CliAction action{CliAction::kExec};

  // kHelp / kVersion: formatted text to print on stdout.
  std::string output{};

  // kMcp: arguments following the leading `mcp` subcommand, forwarded verbatim
  // to RunMcpCommand.
  std::vector<std::string> mcp_args{};

  // kSession: parsed `pike session <list|search|export|import|delete>` plan
  // (also populated by `--export <id> [out.jsonl]`).
  SessionCliPlan session_cli{};

  // kModels: optional fuzzy search query (`pike models [query]` or
  // `--list-models [query]`).
  std::optional<std::string> list_models_search{};

  // kAcp / kDaemon / kTui / kExec: validated runtime and session configuration.
  pike::frontend::FrontendRuntime::Options runtime{};

  // kTui / kExec: positional prompt tokens (including `@path` arguments).
  std::vector<std::string> prompt_parts{};

  // kTui / kExec: optional AF_UNIX socket path (`--connect [socket_path]`;
  // empty string means resolve default XDG runtime `daemon.sock`).
  std::optional<std::string> connect_socket{};

  // kDaemon: AF_UNIX socket override and optional auto-shutdown idle timeout.
  std::string daemon_socket_path{};
  std::optional<std::uint64_t> daemon_idle_timeout_ms{};

  // kTui: interactive TUI options.
  std::string tui_mode{};
  std::string use_theme{};
  bool open_resume_picker{false};

  // kExec: headless output format (`--json` / `--mode json`) and explicitness.
  bool json_mode{false};
  bool explicit_non_interactive{false};
  bool has_session_selection_flag{false};

  // Process-wide flags.
  bool offline{false};
  bool verbose{false};
};

// Parses and validates a `pike` command line (`args[0]` is `argv[0]`).
[[nodiscard]] Result<CliPlan> ParsePikeCli(
    std::span<const std::string_view> args, const CliEnvironment& env = {});
[[nodiscard]] Result<CliPlan> ParsePikeCli(int argc, const char* const* argv,
                                           const CliEnvironment& env = {});

[[nodiscard]] std::string FormatPikeHelp();
[[nodiscard]] std::string FormatPikeVersion();

}  // namespace pike::cli
