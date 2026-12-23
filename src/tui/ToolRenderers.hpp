#pragma once

#include "Theme.hpp"
#include "pike/tui/internal/SyntaxHighlight.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct BuiltinEditPatch {
  std::string old_text{};
  std::string new_text{};
};

struct BuiltinToolCall {
  enum class Kind : std::uint8_t {
    kGeneric = 0,
    kRead,
    kWrite,
    kEdit,
    kBash,
    kGrep,
    kFind,
    kLs,
    kToolSearch,
    kCodemode,
  };
  Kind kind{Kind::kGeneric};
  std::optional<std::string> path{};
  std::optional<std::string> content{};
  std::optional<std::string> command{};
  std::optional<std::string> pattern{};
  std::optional<std::string> glob{};
  std::optional<std::string> query{};
  std::optional<std::string> code{};
  std::vector<BuiltinEditPatch> edits{};
  std::optional<std::int64_t> offset{};
  std::optional<std::int64_t> limit{};
  std::optional<double> timeout{};
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<std::uint64_t> max_output_tokens{};
};

[[nodiscard]] std::string HighlightSyntaxLine(
    std::string_view line, SyntaxLanguage lang, SyntaxLineState& state,
    const Theme& theme, ThemeToken plain_token = ThemeToken::kMdCodeBlock);

[[nodiscard]] BuiltinToolCall DecodeBuiltinToolCall(
    std::string_view tool_name, std::string_view arguments_json);
[[nodiscard]] std::string FormatReadRange(const BuiltinToolCall& call);

struct OutputLayout {
  int pad{0};
  int content_w{1};
  std::string left_pad{};
};

[[nodiscard]] OutputLayout ComputeOutputLayout(int requested_pad, int width);
[[nodiscard]] std::string_view TrimAscii(std::string_view text);
[[nodiscard]] std::vector<std::string> SplitLines(std::string_view text);
[[nodiscard]] std::string ApplyBaseStyle(std::string_view text,
                                         std::string_view fg_sgr,
                                         std::string_view bg_sgr, bool italic);
[[nodiscard]] std::vector<std::string> RenderBoxedLines(
    const std::vector<std::string>& content_lines, int width, int pad,
    ThemeToken bg_token, std::string_view default_fg_sgr, const Theme& theme);

struct ExecutionOutputOptions {
  std::size_t preview_lines{20};
  bool expanded{false};
  bool tail_window{false};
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

ExecutionOutputSummary AppendExecutionOutput(
    std::vector<std::string>& out, const std::vector<std::string>& lines,
    int content_w, const Theme& theme,
    const ExecutionOutputOptions& options = {});

inline constexpr int kExpandedCardVisibleLines = 12;

struct CardScrollbarThumb {
  int top{0};
  int height{0};
};

[[nodiscard]] CardScrollbarThumb ComputeCardScrollbarThumb(
    int visible_rows, int total_rows, int scroll_offset) noexcept;

struct PreparedCard {
  std::string header{};
  std::vector<std::string> collapsed_sublines{};
  std::vector<std::string> body_lines{};
  int max_visible_lines{kExpandedCardVisibleLines};
  int layout_pad{1};
  int content_w{1};
  int body_content_w{1};
  bool expanded{false};
  bool scrollable{true};
  bool has_scrollbar{false};
  ThemeToken rail_token{ThemeToken::kBorderMuted};
};

struct MaterializedCard {
  std::vector<std::string> lines{};
  int header_line_count{0};
  int body_start_offset{0};
  int body_line_count{0};
  int total_body_lines{0};
  int scroll_offset{0};
  int scrollbar_col{-1};
};

enum class ToolCardState : std::uint8_t { kPending = 0, kSuccess, kError };

struct ToolCardInput {
  std::string_view tool_name{};
  std::string_view arguments_json{};
  std::string_view content{};
  std::string_view error_code{};
  std::string_view error_message{};
  std::string_view details_json{};
  std::string_view progress_json{};
  ToolCardState state{ToolCardState::kSuccess};
  std::optional<std::uint64_t> elapsed_ms{};
};

struct ToolCardOptions {
  bool expanded{false};
  bool scrollable{true};
  int max_visible_lines{kExpandedCardVisibleLines};
  int output_pad{1};
  std::string_view workspace_root{};
};

struct ThinkingCardOptions {
  bool expanded{false};
  bool streaming{false};
  bool scrollable{true};
  int max_visible_lines{kExpandedCardVisibleLines};
  int output_pad{1};
  std::string code_block_indent{"  "};
  bool hyperlinks{false};
};

[[nodiscard]] PreparedCard PrepareToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options = {});

[[nodiscard]] PreparedCard PrepareThinkingCard(
    std::string_view reasoning, int width, const Theme& theme,
    const ThinkingCardOptions& options = {});

[[nodiscard]] MaterializedCard MaterializeCard(const PreparedCard& card,
                                               int scroll_offset, int width,
                                               const Theme& theme);

[[nodiscard]] std::vector<std::string> RenderToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options = {});

}  // namespace pike::tui
