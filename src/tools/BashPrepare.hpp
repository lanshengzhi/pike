#pragma once

#include "BashKernelTypes.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace pike::tools::bash_kernel {

// Injectable executable-probe predicate for pure unit tests (defaults to POSIX
// stat regular-file + `access(X_OK)` check).
using ExecutableCheck = std::function<bool(std::string_view)>;

struct BashPrepareConfig {
  std::string workspace_root{};
  bool background_tasks_enabled{false};
  std::uint64_t default_foreground_timeout_ms{kDefaultForegroundYieldMs};
  std::uint64_t max_foreground_timeout_ms{kMaxForegroundYieldMs};
  std::uint64_t background_max_timeout_ms{0};
  std::string shell_override{};
  std::optional<std::string> path_env_override{};
  ChildEnvPolicy env_policy{};
  ExecutionPolicy execution_policy{};
  ExecutableCheck executable_check{};
};

// Validates semantic preconditions on `BashWire` (`command` non-empty /
// non-whitespace, `timeout` finite positive) returning `InvalidArgument` on
// violation.
[[nodiscard]] pike::Status ValidateBashWireSemantics(
    const tool_wire::BashWire& wire);

// Resolves the shell executable: configured override -> `/bin/bash` -> `PATH`
// lookup for `bash` -> `/bin/sh` fallback.
[[nodiscard]] pike::Result<ShellSpec> ResolveBashShell(
    std::string_view configured_override, std::string_view path_env,
    const ExecutableCheck& is_executable = {});

[[nodiscard]] pike::Result<ShellSpec> ResolveBashShell(
    std::string_view configured_override);

// Builds the deterministic child environment overlay applying curated
// non-interactive hardening (`PAGER=cat`, `EDITOR=false`, `TERM=dumb`,
// `COLORTERM=`, `GIT_TERMINAL_PROMPT=0`, `PYTHONUNBUFFERED=1`,
// `TQDM_DISABLE=1`, `AI_AGENT=pike`, and `PIKE_*` session vars; never forces
// `NO_COLOR=1`).
[[nodiscard]] ChildEnv BuildChildEnv(const BashSessionEnv& session_env,
                                     const ChildEnvPolicy& policy = {});

// Conservatively strips provably side-effect-free leading
// `cd <workspace_root> &&` or `cd . &&` prefixes strictly for UI/log display.
// Never mutates the command executed by `<shell> -c`.
[[nodiscard]] std::string StripLeadingWorkspaceCdForDisplay(
    std::string_view command, std::string_view workspace_root);

// Stage 1 (Prepare): Validates and normalizes `BashWire` into an executable
// `BashRequest`, resolving shell, building hardened `ChildEnv`, computing
// display-only `display_command`, and evaluating `ExecutionPolicy`.
[[nodiscard]] pike::Result<BashRequest> PrepareBashRequest(
    const tool_wire::BashWire& wire, const BashPrepareConfig& config,
    const BashSessionEnv& session_env = {});

}  // namespace pike::tools::bash_kernel
