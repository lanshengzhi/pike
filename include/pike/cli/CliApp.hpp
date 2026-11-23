#pragma once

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
  kExport,
  kListModels,
  kRpc,
  kTui,
  kPrint,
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
  CliAction action{CliAction::kPrint};

  // kHelp / kVersion: formatted text to print on stdout.
  std::string output{};

  // kMcp: arguments following the leading `mcp` subcommand, forwarded verbatim
  // to RunMcpCommand (matching pi's `args[0] === "mcp"` routing).
  std::vector<std::string> mcp_args{};

  // kExport: source JSONL path and optional HTML output path.
  std::string export_input_path{};
  std::string export_output_path{};

  // kListModels: optional fuzzy search query.
  std::optional<std::string> list_models_search{};

  // kRpc / kTui / kPrint: validated runtime and session configuration.
  pike::frontend::FrontendRuntime::Options runtime{};

  // kTui / kPrint: positional prompt tokens (including `@path` arguments).
  std::vector<std::string> prompt_parts{};

  // kTui: interactive TUI options.
  std::string tui_mode{};
  std::string use_theme{};
  bool open_resume_picker{false};

  // kPrint: print-mode output format and explicitness flags.
  bool json_mode{false};
  bool explicit_non_interactive{false};
  bool has_session_selection_flag{false};

  // Process-wide flags.
  bool offline{false};
  bool verbose{false};
};

// Parses and validates a `pike` command line (`args[0]` is `argv[0]`).
//
// Returns `kInvalidArgument` with user-facing `Error: ...` text on unknown
// flags, missing option values, invalid enum values (`--mode`, `--tui-mode`,
// `--thinking`), conflicting session flags (`--fork`, `--session-id`), invalid
// session IDs, or mode-incompatible flags (`--resume` in non-interactive
// modes, `@file` arguments in RPC mode).
[[nodiscard]] Result<CliPlan> ParsePikeCli(
    std::span<const std::string_view> args, const CliEnvironment& env = {});
[[nodiscard]] Result<CliPlan> ParsePikeCli(int argc, const char* const* argv,
                                           const CliEnvironment& env = {});

[[nodiscard]] std::string FormatPikeHelp();
[[nodiscard]] std::string FormatPikeVersion();

}  // namespace pike::cli
