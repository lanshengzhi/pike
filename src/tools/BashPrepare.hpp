#pragma once

#include "BashKernelTypes.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace pike::tools::bash_kernel {

struct BashPrepareConfig {
  std::string workspace_root{};
  bool background_tasks_enabled{false};
  std::uint64_t default_foreground_timeout_ms{kDefaultForegroundYieldMs};
};

// Validates semantic preconditions on `BashWire` (`command` non-empty /
// non-whitespace, `timeout` finite positive) returning `InvalidArgument` on
// violation.
[[nodiscard]] pike::Status ValidateBashWireSemantics(
    const tool_wire::BashWire& wire);

// Conservatively strips provably side-effect-free leading
// `cd <workspace_root> &&` or `cd . &&` prefixes strictly for UI/log display.
// Never mutates the command executed by `<shell> -c`.
[[nodiscard]] std::string StripLeadingWorkspaceCdForDisplay(
    std::string_view command, std::string_view workspace_root);

// Stage 1 (Prepare): Validates and normalizes `BashWire` into an executable
// `BashRequest`, resolving shell, building hardened `ChildEnv`, and computing
// display-only `display_command`.
[[nodiscard]] pike::Result<BashRequest> PrepareBashRequest(
    const tool_wire::BashWire& wire, const BashPrepareConfig& config,
    const BashSessionEnv& session_env = {});

}  // namespace pike::tools::bash_kernel
