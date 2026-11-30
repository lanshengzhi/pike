#pragma once

#include "Theme.hpp"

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
  std::string_view error_message{};
  std::string_view details_json{};
  ToolCardState state{ToolCardState::kSuccess};
};

// Display options controlling collapsed/expanded view and horizontal padding.
struct ToolCardOptions {
  bool expanded{false};
  int output_pad{1};
  std::string_view workspace_root{};
};

// Formats the compact `:line[:col][-end|..end]` range suffix for `read`
// arguments JSON (used by both `read` tool cards and the session tree overlay),
// isolating read-only historical JSONL `offset` display compatibility in one
// place.
[[nodiscard]] std::string FormatReadRangeFromArgsJson(
    std::string_view arguments_json);

// Renders a Pi-aligned, full-width themed tool card for built-in and
// MCP/generic tools, including word-level intra-line diff highlighting for
// `edit`.
[[nodiscard]] std::vector<std::string> RenderToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options = {});

}  // namespace pike::tui
