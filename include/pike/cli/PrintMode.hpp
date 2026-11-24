#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli {

enum class PrintOutputMode : std::uint8_t {
  kText = 0,
  kJson,
};

struct BuiltPrompts {
  std::vector<std::string> prompts{};
  // Image attachments decoded from `@path` arguments, attached to `prompts[0]`.
  std::vector<pike::ai::ImageBlock> initial_images{};
};

struct PrintOptions {
  // Output format: `kText` (default, final assistant text only) or `kJson`
  // (`--json` / `--mode json`, compact NDJSON ReadModelEvent stream).
  PrintOutputMode output_mode{PrintOutputMode::kText};
  // Ordered prompts for one exec/print invocation.
  std::vector<std::string> prompts{};
  // Image attachments from `@image` arguments attached to `prompts[0]`.
  std::vector<pike::ai::ImageBlock> initial_images{};
  // Optional AF_UNIX daemon socket (`--connect [socket]`; empty string uses
  // default XDG runtime `daemon.sock`).
  std::optional<std::string> connect_socket{};
  // Shared runtime/session/resource/model CLI options.
  pike::frontend::FrontendRuntime::Options runtime{};
};

// Reads piped stdin to EOF. main calls this only when stdin is not a TTY so
// the interactive TUI never competes with a script for input.
[[nodiscard]] Result<std::string> ReadPipedStdin();

// Builds ordered prompts and image attachments from raw positional arguments.
[[nodiscard]] Result<BuiltPrompts> BuildPrintInput(
    std::span<const std::string> positionals, std::string_view stdin_content);

// Text-only convenience wrapper preserving existing test call sites.
[[nodiscard]] Result<std::vector<std::string>> BuildPrintPrompts(
    std::span<const std::string> positionals, std::string_view stdin_content);

// Headless `pike exec` / `--print` runner (`--mode text` and `--json`): runs
// prompts in order over `SessionChannel` (in-process or `--connect` daemon) and
// projects output strictly from the ReadModel stream. Returns 0 on completion;
// non-zero on failure, abort, or length-truncated answer.
int RunPrintMode(const PrintOptions& options);

}  // namespace pike::cli
