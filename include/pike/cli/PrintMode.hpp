#pragma once

#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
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
  // Image and PDF attachments from `@path` arguments, attached to `prompts[0]`.
  std::vector<pike::AttachmentInput> initial_attachments{};
};

struct PrintOptions {
  // Output format: `kText` (default, final assistant text only) or `kJson`
  // (`--mode json`, JSONL session header and agent event stream).
  PrintOutputMode output_mode{PrintOutputMode::kText};
  // Ordered prompts for one print invocation.
  std::vector<std::string> prompts{};
  // Treat built-in Session Commands in the first prompt as text.
  bool literal_first_prompt{false};
  // Image and PDF attachments from `@file` arguments attached to `prompts[0]`.
  std::vector<pike::AttachmentInput> initial_attachments{};
  // Shared runtime/session/resource/model CLI options.
  pike::frontend::SessionChannel::Options runtime{};
};

// Reads piped stdin to EOF. main calls this only when stdin is not a TTY so
// the interactive TUI never competes with a script for input.
[[nodiscard]] Result<std::string> ReadPipedStdin();

// Builds ordered prompts and image attachments from raw positional arguments.
[[nodiscard]] Result<BuiltPrompts> BuildPrintInput(
    std::span<const std::string> positionals, std::string_view stdin_content);

// Headless `-p` / `--mode text|json` runner: runs prompts in order over an
// in-process `SessionChannel` and projects output strictly from the ReadModel
// stream. Returns 0 on completion; non-zero on failure, abort, or
// length-truncated answer.
int RunPrintMode(const PrintOptions& options);

}  // namespace pike::cli
