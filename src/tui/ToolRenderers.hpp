#pragma once

#include "Theme.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// Horizontal padding and usable inner line width computed for a card.
struct OutputLayout {
  int pad{0};
  int content_w{1};
  std::string left_pad{};
};

// Clamps `requested_pad` to fit within `width` and returns the usable inner
// content width and left padding string.
[[nodiscard]] OutputLayout ComputeOutputLayout(int requested_pad, int width);

// Trims leading and trailing ASCII whitespace (` `, `\t`, `\r`, `\n`).
[[nodiscard]] std::string_view TrimAscii(std::string_view text);

// Splits `text` on `\n`, stripping any trailing `\r` from each line.
[[nodiscard]] std::vector<std::string> SplitLines(std::string_view text);

// Applies outer foreground, background, and italic SGR styling to `text`,
// restoring the outer base style after inner SGR resets.
[[nodiscard]] std::string ApplyBaseStyle(std::string_view text,
                                         std::string_view fg_sgr,
                                         std::string_view bg_sgr, bool italic);

// Wraps `content_lines` in a full-width background card with 1-line top and
// bottom padding rows and `pad` horizontal spacing.
[[nodiscard]] std::vector<std::string> RenderBoxedLines(
    const std::vector<std::string>& content_lines, int width, int pad,
    ThemeToken bg_token, std::string_view default_fg_sgr, const Theme& theme);

// Options for the shared execution-output renderer used by tool cards (`bash`,
// `codemode`, `read`, etc.) and `!` user bash records in `TranscriptView`.
struct ExecutionOutputOptions {
  std::size_t preview_lines{20};
  bool expanded{false};
  bool tail_window{false};  // true: show last N wrapped visual lines
  bool emit_expand_hint{true};
  std::optional<ThemeToken> line_token{ThemeToken::kToolOutput};
  std::string_view line_prefix{};
  std::string_view hidden_unit{"more lines"};
};

struct ExecutionOutputSummary {
  std::size_t total_visual_lines{0};
  std::size_t hidden_lines{0};
  bool exceeded_preview{false};
};

// Appends width-wrapped, preview-bounded execution output lines (either head-
// or tail-windowed) with optional `Ctrl+O` expand hints.
ExecutionOutputSummary AppendExecutionOutput(
    std::vector<std::string>& out, const std::vector<std::string>& lines,
    int content_w, const Theme& theme,
    const ExecutionOutputOptions& options = {});

// Execution lifecycle state governing the tool card background token.
enum class ToolCardState : std::uint8_t {
  kPending = 0,
  kSuccess,
  kError,
};

// Non-owning view of one tool invocation and its captured output/metadata.
struct ToolCardInput {
  std::string_view tool_name{};
  std::string_view arguments_json{};
  std::string_view content{};
  std::string_view error_code{};
  std::string_view error_message{};
  std::string_view details_json{};
  std::string_view progress_json{};
  ToolCardState state{ToolCardState::kSuccess};
};

// Display options controlling collapsed/expanded view and horizontal padding.
struct ToolCardOptions {
  bool expanded{false};
  int output_pad{1};
  std::string_view workspace_root{};
};

// Renders a Pi-aligned, full-width themed tool card for built-in and
// MCP/generic tools, including word-level intra-line diff highlighting for
// `edit`.
[[nodiscard]] std::vector<std::string> RenderToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options = {});

}  // namespace pike::tui
