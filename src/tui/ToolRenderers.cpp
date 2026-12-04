#include "ToolRenderers.hpp"

#include "BuiltinToolCall.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/BashDetailsWire.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::tools::bash_kernel::BudgetUsage> {
  static constexpr auto Fields() {
    using T = pike::tools::bash_kernel::BudgetUsage;
    return std::tuple{
        Field("lines", &T::lines),
        Field("chars", &T::chars),
        Field("est_tokens", &T::est_tokens),
    };
  }
};

template <>
struct JsonStruct<pike::tools::bash_kernel::BashDetailsWire> {
  static constexpr auto Fields() {
    using T = pike::tools::bash_kernel::BashDetailsWire;
    return std::tuple{
        Field("execution_stop", &T::execution_stop),
        Field("job_id", &T::job_id),
        Field("exit_code", &T::exit_code),
        Field("signal", &T::signal),
        Field("signal_name", &T::signal_name),
        Field("wall_time_ms", &T::wall_time_ms),
        Field("foreground_timeout_ms", &T::foreground_timeout_ms),
        Field("requested_timeout_ms", &T::requested_timeout_ms),
        Field("orphaned_processes_killed", &T::orphaned_processes_killed),
        Field("truncated", &T::truncated),
        Field("binary", &T::binary),
        Field("lossy", &T::lossy),
        Field("total_bytes", &T::total_bytes),
        Field("total_lines", &T::total_lines),
        Field("spill_elided_bytes", &T::spill_elided_bytes),
        Field("budget_used", &T::budget_used),
        Field("spill_path", &T::spill_path),
        Field("spill_error", &T::spill_error),
    };
  }
};

template <>
struct JsonStruct<pike::tools::codemode::CodemodeCallWire> {
  static constexpr auto Fields() {
    using T = pike::tools::codemode::CodemodeCallWire;
    return std::tuple{
        Field("id", &T::id),
        Field("name", &T::name),
        Field("args_preview", &T::args_preview),
        Field("status", &T::status),
        Field("duration_ms", &T::duration_ms),
        Field("error_preview", &T::error_preview),
    };
  }
};

template <>
struct JsonStruct<pike::tools::codemode::CodemodeProgressWire> {
  static constexpr auto Fields() {
    using T = pike::tools::codemode::CodemodeProgressWire;
    return std::tuple{
        Field("nested_calls_total", &T::nested_calls_total),
        Field("nested_calls_running", &T::nested_calls_running),
        Field("nested_calls_ok", &T::nested_calls_ok),
        Field("nested_calls_failed", &T::nested_calls_failed),
        Field("nested_calls_cancelled", &T::nested_calls_cancelled),
        Field("calls", &T::calls),
        Field("calls_truncated", &T::calls_truncated),
    };
  }
};

template <>
struct JsonStruct<pike::tools::codemode::CodemodeDetailsWire> {
  static constexpr auto Fields() {
    using T = pike::tools::codemode::CodemodeDetailsWire;
    return std::tuple{
        Field("script_stop", &T::script_stop),
        Field("wall_time_ms", &T::wall_time_ms),
        Field("effective_timeout_ms", &T::effective_timeout_ms),
        Field("requested_timeout_ms", &T::requested_timeout_ms),
        Field("timeout_clamped", &T::timeout_clamped),
        Field("exited_early", &T::exited_early),
        Field("worker_output_truncated", &T::worker_output_truncated),
        Field("truncated", &T::truncated),
        Field("total_bytes", &T::total_bytes),
        Field("total_lines", &T::total_lines),
        Field("budget_used", &T::budget_used),
        Field("spill_path", &T::spill_path),
        Field("spill_error", &T::spill_error),
        Field("nested_calls_total", &T::nested_calls_total),
        Field("nested_calls_ok", &T::nested_calls_ok),
        Field("nested_calls_failed", &T::nested_calls_failed),
        Field("nested_calls_cancelled", &T::nested_calls_cancelled),
        Field("calls", &T::calls),
        Field("calls_truncated", &T::calls_truncated),
    };
  }
};

}  // namespace pike::json

namespace pike::tui {

OutputLayout ComputeOutputLayout(int requested_pad, int width) {
  const int pad = std::clamp(requested_pad, 0, std::max(0, (width - 1) / 2));
  return OutputLayout{
      .pad = pad,
      .content_w = std::max(1, width - pad * 2),
      .left_pad = std::string(static_cast<std::size_t>(pad), ' '),
  };
}

std::string_view TrimAscii(std::string_view text) {
  return pike::TrimAscii(text);
}

std::vector<std::string> SplitLines(std::string_view text) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t nl = text.find('\n', start);
    if (nl == std::string_view::npos) {
      out.emplace_back(text.substr(start));
      break;
    }
    std::string_view seg = text.substr(start, nl - start);
    if (!seg.empty() && seg.back() == '\r') seg.remove_suffix(1);
    out.emplace_back(seg);
    start = nl + 1;
  }
  return out;
}

std::string ApplyBaseStyle(std::string_view text, std::string_view fg_sgr,
                           std::string_view bg_sgr, bool italic) {
  const std::string base_sgr =
      std::string{bg_sgr} + std::string{fg_sgr} + (italic ? "\x1b[3m" : "");
  if (base_sgr.empty()) return std::string{text};

  std::string out;
  out.reserve(text.size() + base_sgr.size() * 2 + 8);
  out += base_sgr;
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '\x1b') {
      const std::size_t seq_len = MatchAnsiSequence(text, i);
      const std::string_view seq = text.substr(i, seq_len);
      if (seq_len >= 3 && seq[1] == '[' && seq.back() == 'm') {
        const std::string_view params = seq.substr(2, seq_len - 3);
        if (params.empty() || params == "0") {
          out.append(seq);
          if (i + seq_len < text.size()) out += base_sgr;
        } else if (params == "23" && italic) {
          // Keep outer italic active across nested emphasis spans.
        } else if (params == "39" && !fg_sgr.empty()) {
          out += fg_sgr;
        } else if (params == "49" && !bg_sgr.empty()) {
          out += bg_sgr;
        } else {
          out.append(seq);
        }
      } else {
        out.append(seq);
      }
      i += seq_len;
      continue;
    }
    out.push_back(text[i++]);
  }
  if (!out.ends_with("\x1b[0m")) out += "\x1b[0m";
  return out;
}

std::vector<std::string> RenderBoxedLines(
    const std::vector<std::string>& content_lines, int width, int pad,
    ThemeToken bg_token, std::string_view default_fg_sgr, const Theme& theme) {
  if (content_lines.empty()) return {};
  const std::string bg_sgr = theme.BgSgr(bg_token);
  const std::string left_pad(static_cast<std::size_t>(pad), ' ');
  const std::string blank_pad_line = ApplyBaseStyle(
      std::string(static_cast<std::size_t>(width), ' '), "", bg_sgr, false);

  std::vector<std::string> out;
  out.reserve(content_lines.size() + 2);
  out.push_back(blank_pad_line);
  for (const std::string& line : content_lines) {
    std::string padded = left_pad + line;
    int vis = VisibleWidth(padded);
    if (vis > width) {
      SlicedSegment sliced = SliceByColumn(padded, 0, width);
      padded = std::move(sliced.text);
      vis = sliced.width;
    }
    if (vis < width) {
      padded.append(static_cast<std::size_t>(width - vis), ' ');
    }
    out.push_back(ApplyBaseStyle(padded, default_fg_sgr, bg_sgr, false));
  }
  out.push_back(blank_pad_line);
  return out;
}

namespace {

constexpr std::size_t kReadPreviewLines = 10;
constexpr std::size_t kWritePreviewLines = 10;
constexpr std::size_t kEditPreviewLines = 15;
constexpr std::size_t kBashPreviewLines = 20;
constexpr std::size_t kGrepPreviewLines = 15;
constexpr std::size_t kFindPreviewLines = 15;
constexpr std::size_t kLsPreviewLines = 15;
constexpr std::size_t kToolSearchPreviewLines = 10;
constexpr std::size_t kCodemodeScriptCollapsedLines = 4;
constexpr std::size_t kCodemodeCallsCollapsedLimit = 5;
constexpr std::size_t kCodemodeOutputCollapsedLines = 15;
constexpr int kCodemodeCallArgsCollapsedChars = 60;
constexpr int kCodemodeCallErrorCollapsedChars = 80;
constexpr std::size_t kFallbackPreviewLines = 10;
constexpr int kCollapsedArgsMaxChars = 100;
constexpr std::size_t kMaxPairedIntraLineDiffRun = 16;
constexpr std::size_t kMaxLcsDpCells = 4096;

struct CardRenderCtx {
  int content_w{1};
  const Theme& theme;
  bool expanded{false};
  std::string_view workspace_root{};
};

std::string ReplaceTabs(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    if (c == '\t') {
      out += "   ";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string ShortenHomePath(std::string_view path) {
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    const std::string_view h{home};
    if (path == h) return "~";
    if (path.size() > h.size() && path.starts_with(h) &&
        path[h.size()] == '/') {
      return "~" + std::string{path.substr(h.size())};
    }
  }
  return std::string{path};
}

void TrimTrailingEmptyLines(std::vector<std::string>& lines) {
  while (!lines.empty() && lines.back().empty()) lines.pop_back();
}

template <typename Int>
std::optional<Int> ParseInteger(std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  Int value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  return (ec == std::errc{} && ptr == text.data() + text.size())
             ? std::optional<Int>{value}
             : std::nullopt;
}

template <typename T>
std::optional<T> DecodeWireObject(
    std::string_view json_text, pike::json::InvalidFieldPolicy invalid_fields =
                                    pike::json::InvalidFieldPolicy::kFail) {
  if (TrimAscii(json_text).empty()) return std::nullopt;
  const pike::json::DecodePolicy policy{
      .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
      .invalid_fields = invalid_fields,
  };
  auto res = pike::json::FromJsonString<T>(json_text, policy);
  return res.has_value() ? std::optional<T>{std::move(*res)} : std::nullopt;
}

std::string FormatSafePath(const std::optional<std::string>& raw_path,
                           std::string_view empty_fallback = ".") {
  if (raw_path.has_value() && !raw_path->empty()) {
    return ShortenHomePath(SanitizeUntrustedOneLine(*raw_path));
  }
  return std::string{empty_fallback};
}

std::string FormatToolPath(const std::optional<std::string>& raw_path,
                           const Theme& theme,
                           std::string_view empty_fallback = {}) {
  if ((raw_path.has_value() && !raw_path->empty()) || !empty_fallback.empty()) {
    return theme.Fg(ThemeToken::kAccent,
                    FormatSafePath(raw_path, empty_fallback));
  }
  return theme.Fg(ThemeToken::kToolOutput, "...");
}

std::string FormatExpandHint(std::size_t hidden, std::string_view unit,
                             const Theme& theme) {
  return theme.Fg(ThemeToken::kMuted, "... (" + std::to_string(hidden) + " " +
                                          std::string{unit} + ", ") +
         theme.Fg(ThemeToken::kDim, "Ctrl+O") +
         theme.Fg(ThemeToken::kMuted, " to expand)");
}

void AppendWrapped(std::vector<std::string>& out, std::string_view styled_line,
                   int content_w) {
  if (styled_line.empty()) {
    out.emplace_back();
    return;
  }
  std::vector<std::string> wrapped = WrapAnsiText(styled_line, content_w);
  out.insert(out.end(), std::make_move_iterator(wrapped.begin()),
             std::make_move_iterator(wrapped.end()));
}

void AppendWrappedLines(std::vector<std::string>& out,
                        const std::vector<std::string>& lines, ThemeToken token,
                        const CardRenderCtx& ctx) {
  for (const std::string& line : lines) {
    AppendWrapped(out, line.empty() ? std::string{} : ctx.theme.Fg(token, line),
                  ctx.content_w);
  }
}

std::vector<std::string> PrepareOutputLines(std::string_view raw) {
  if (raw.empty()) return {};
  std::vector<std::string> lines =
      SplitLines(ReplaceTabs(SanitizeUntrustedOutput(raw)));
  TrimTrailingEmptyLines(lines);
  return lines;
}

void AppendErrorBody(std::vector<std::string>& out, const ToolCardInput& input,
                     const CardRenderCtx& ctx) {
  const std::vector<std::string> lines = PrepareOutputLines(
      !input.content.empty() ? input.content : input.error_message);
  if (lines.empty()) return;
  out.emplace_back();
  AppendWrappedLines(out, lines, ThemeToken::kError, ctx);
}

void AppendResultBody(std::vector<std::string>& out, const ToolCardInput& input,
                      std::size_t preview_limit, const CardRenderCtx& ctx) {
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, ctx);
    return;
  }
  (void)AppendExecutionOutput(out, PrepareOutputLines(input.content),
                              ctx.content_w, ctx.theme,
                              ExecutionOutputOptions{
                                  .preview_lines = preview_limit,
                                  .expanded = ctx.expanded,
                                  .tail_window = false,
                                  .line_token = ThemeToken::kToolOutput,
                              });
}

void AppendSpillMetadata(std::vector<std::string>& out, bool truncated,
                         const std::optional<std::string>& spill_path,
                         std::string_view spill_label,
                         const std::optional<std::string>& spill_error,
                         const CardRenderCtx& ctx) {
  const bool has_spill = spill_path.has_value() && !spill_path->empty();
  const bool has_err = spill_error.has_value() && !spill_error->empty();
  if (!truncated && !has_spill && !has_err) return;

  std::string meta = "(";
  const auto add_part = [&](std::string_view part) {
    if (meta.size() > 1U) meta += "; ";
    meta.append(part);
  };
  if (truncated) add_part("truncated");
  if (has_spill) {
    add_part(std::string{spill_label} +
             ShortenHomePath(SanitizeUntrustedOneLine(*spill_path)));
  }
  if (has_err) {
    add_part("spill error: " + SanitizeUntrustedOneLine(*spill_error));
  }
  meta.push_back(')');
  out.emplace_back();
  AppendWrapped(out, ctx.theme.Fg(ThemeToken::kMuted, meta), ctx.content_w);
}

std::string FormatDurationMs(std::uint64_t ms) {
  return ms < 1000U ? (std::to_string(ms) + "ms")
                    : pike::tools::bash_kernel::FormatDurationSeconds(ms);
}

// ---- Word-level intra-line diff & structured edit rendering ----------------

bool IsWordByte(unsigned char c) noexcept {
  return std::isalnum(c) != 0 || c == '_' || c >= 0x80u;
}
bool IsHorizontalSpace(char c) noexcept { return c == ' ' || c == '\t'; }

std::vector<std::string_view> TokenizeForWordDiff(std::string_view text) {
  std::vector<std::string_view> tokens;
  for (std::size_t i = 0; i < text.size();) {
    const std::size_t start = i;
    if (IsHorizontalSpace(text[i])) {
      while (i < text.size() && IsHorizontalSpace(text[i])) ++i;
    } else if (IsWordByte(static_cast<unsigned char>(text[i]))) {
      while (i < text.size() &&
             IsWordByte(static_cast<unsigned char>(text[i]))) {
        ++i;
      }
    } else {
      ++i;
    }
    tokens.push_back(text.substr(start, i - start));
  }
  return tokens;
}

struct IntraLineResult {
  std::string removed{};
  std::string added{};
};

struct DiffOp {
  enum class Kind : std::uint8_t { kEqual = 0, kRemoved, kAdded };
  Kind kind{Kind::kEqual};
  std::string_view token{};
};

std::vector<DiffOp> ComputeMiddleDiffOps(
    const std::vector<std::string_view>& old_tokens,
    const std::vector<std::string_view>& new_tokens, std::size_t prefix_count,
    std::size_t suffix_count) {
  const std::size_t old_len = old_tokens.size() - prefix_count - suffix_count;
  const std::size_t new_len = new_tokens.size() - prefix_count - suffix_count;
  std::vector<DiffOp> ops;

  if (old_len == 0 || new_len == 0 || old_len > kMaxLcsDpCells / new_len) {
    ops.reserve(old_len + new_len);
    for (std::size_t i = 0; i < old_len; ++i) {
      ops.push_back({DiffOp::Kind::kRemoved, old_tokens[prefix_count + i]});
    }
    for (std::size_t j = 0; j < new_len; ++j) {
      ops.push_back({DiffOp::Kind::kAdded, new_tokens[prefix_count + j]});
    }
    return ops;
  }

  const std::size_t cols = new_len + 1;
  std::vector<std::uint16_t> dp((old_len + 1) * cols, 0);
  for (std::size_t i = old_len; i > 0; --i) {
    for (std::size_t j = new_len; j > 0; --j) {
      dp[(i - 1) * cols + (j - 1)] =
          (old_tokens[prefix_count + i - 1] == new_tokens[prefix_count + j - 1])
              ? static_cast<std::uint16_t>(dp[i * cols + j] + 1)
              : std::max(dp[i * cols + (j - 1)], dp[(i - 1) * cols + j]);
    }
  }

  std::size_t i = 0;
  std::size_t j = 0;
  while (i < old_len && j < new_len) {
    if (old_tokens[prefix_count + i] == new_tokens[prefix_count + j]) {
      ops.push_back({DiffOp::Kind::kEqual, old_tokens[prefix_count + i]});
      ++i;
      ++j;
    } else if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
      ops.push_back({DiffOp::Kind::kRemoved, old_tokens[prefix_count + i++]});
    } else {
      ops.push_back({DiffOp::Kind::kAdded, new_tokens[prefix_count + j++]});
    }
  }
  while (i < old_len) {
    ops.push_back({DiffOp::Kind::kRemoved, old_tokens[prefix_count + i++]});
  }
  while (j < new_len) {
    ops.push_back({DiffOp::Kind::kAdded, new_tokens[prefix_count + j++]});
  }
  return ops;
}

void AppendInverseSpan(std::string& out, std::string_view span,
                       bool& is_first_changed, const Theme& theme) {
  if (span.empty()) return;
  if (is_first_changed) {
    std::size_t ws = 0;
    while (ws < span.size() && IsHorizontalSpace(span[ws])) ++ws;
    out.append(span.substr(0, ws));
    span.remove_prefix(ws);
    is_first_changed = false;
  }
  if (!span.empty()) out += theme.Inverse(span);
}

IntraLineResult RenderIntraLineDiff(std::string_view old_content,
                                    std::string_view new_content,
                                    const Theme& theme) {
  std::size_t common_indent_len = 0;
  while (common_indent_len < old_content.size() &&
         common_indent_len < new_content.size() &&
         old_content[common_indent_len] == new_content[common_indent_len] &&
         IsHorizontalSpace(old_content[common_indent_len])) {
    ++common_indent_len;
  }
  const std::string_view common_indent =
      old_content.substr(0, common_indent_len);
  const auto old_tokens =
      TokenizeForWordDiff(old_content.substr(common_indent_len));
  const auto new_tokens =
      TokenizeForWordDiff(new_content.substr(common_indent_len));

  std::size_t prefix_count = 0;
  while (prefix_count < old_tokens.size() && prefix_count < new_tokens.size() &&
         old_tokens[prefix_count] == new_tokens[prefix_count]) {
    ++prefix_count;
  }
  std::size_t suffix_count = 0;
  while (suffix_count < old_tokens.size() - prefix_count &&
         suffix_count < new_tokens.size() - prefix_count &&
         old_tokens[old_tokens.size() - 1 - suffix_count] ==
             new_tokens[new_tokens.size() - 1 - suffix_count]) {
    ++suffix_count;
  }

  std::string removed_line{common_indent};
  std::string added_line{common_indent};
  for (std::size_t i = 0; i < prefix_count; ++i) {
    removed_line.append(old_tokens[i]);
    added_line.append(old_tokens[i]);
  }

  bool first_rem = true;
  bool first_add = true;
  std::string pending_rem;
  std::string pending_add;
  const auto flush_changed = [&]() {
    AppendInverseSpan(removed_line, pending_rem, first_rem, theme);
    pending_rem.clear();
    AppendInverseSpan(added_line, pending_add, first_add, theme);
    pending_add.clear();
  };
  for (const DiffOp& op : ComputeMiddleDiffOps(old_tokens, new_tokens,
                                               prefix_count, suffix_count)) {
    if (op.kind == DiffOp::Kind::kEqual) {
      flush_changed();
      removed_line.append(op.token);
      added_line.append(op.token);
    } else if (op.kind == DiffOp::Kind::kRemoved) {
      pending_rem.append(op.token);
    } else {
      pending_add.append(op.token);
    }
  }
  flush_changed();

  for (std::size_t i = old_tokens.size() - suffix_count; i < old_tokens.size();
       ++i) {
    removed_line.append(old_tokens[i]);
    added_line.append(old_tokens[i]);
  }
  return {.removed = std::move(removed_line), .added = std::move(added_line)};
}

struct ParsedDiffLine {
  enum class Kind : std::uint8_t { kContext = 0, kRemoved, kAdded, kMeta };
  Kind kind{Kind::kContext};
  std::size_t line_num{0};
  std::string content{};
};

struct UnifiedHunkHeader {
  std::size_t old_start{0};
  std::size_t old_count{1};
  std::size_t new_start{0};
  std::size_t new_count{1};
};

std::optional<std::pair<std::size_t, std::size_t>> ParseHunkRange(
    std::string_view part) noexcept {
  const std::size_t comma = part.find(',');
  if (comma == std::string_view::npos) {
    const auto start = ParseInteger<std::size_t>(part);
    return start.has_value()
               ? std::optional<
                     std::pair<std::size_t, std::size_t>>{std::in_place, *start,
                                                          std::size_t{1}}
               : std::nullopt;
  }
  const auto start = ParseInteger<std::size_t>(part.substr(0, comma));
  const auto count = ParseInteger<std::size_t>(part.substr(comma + 1));
  return (start && count)
             ? std::optional<std::pair<std::size_t, std::size_t>>{std::in_place,
                                                                  *start,
                                                                  *count}
             : std::nullopt;
}

std::optional<UnifiedHunkHeader> ParseUnifiedHunkHeader(
    std::string_view line) noexcept {
  if (!line.starts_with("@@ -")) return std::nullopt;
  const std::size_t close = line.find(" @@", 4);
  if (close == std::string_view::npos) return std::nullopt;
  const std::string_view header = line.substr(4, close - 4);
  const std::size_t plus = header.find(" +");
  if (plus == std::string_view::npos) return std::nullopt;
  const auto old_range = ParseHunkRange(header.substr(0, plus));
  const auto new_range = ParseHunkRange(header.substr(plus + 2));
  if (!old_range || !new_range) return std::nullopt;
  return UnifiedHunkHeader{old_range->first, old_range->second,
                           new_range->first, new_range->second};
}

std::optional<ParsedDiffLine> ParseNumberedDiffLine(std::string_view line) {
  if (line.size() < 3) return std::nullopt;
  ParsedDiffLine::Kind kind{};
  if (line[0] == '+') {
    kind = ParsedDiffLine::Kind::kAdded;
  } else if (line[0] == '-') {
    kind = ParsedDiffLine::Kind::kRemoved;
  } else if (line[0] == ' ') {
    kind = ParsedDiffLine::Kind::kContext;
  } else {
    return std::nullopt;
  }

  std::size_t pos = 1;
  while (pos < line.size() && line[pos] == ' ') ++pos;
  const std::size_t num_start = pos;
  while (pos < line.size() &&
         std::isdigit(static_cast<unsigned char>(line[pos])) != 0) {
    ++pos;
  }
  if (pos == num_start || pos >= line.size() || line[pos] != ' ') {
    return std::nullopt;
  }
  const auto num =
      ParseInteger<std::size_t>(line.substr(num_start, pos - num_start));
  if (!num.has_value()) return std::nullopt;
  return ParsedDiffLine{kind, *num, ReplaceTabs(line.substr(pos + 1))};
}

struct ParsedDiff {
  bool structured{false};
  std::optional<std::size_t> first_changed_line{};
  std::vector<ParsedDiffLine> lines{};
};

void AppendUnifiedDiffLine(const std::string& line, std::size_t& old_line,
                           std::size_t& new_line, std::size_t& old_rem,
                           std::size_t& new_rem, ParsedDiff& parsed) {
  const char prefix = line[0];
  const std::string body = ReplaceTabs(std::string_view{line}.substr(1));
  if (prefix == ' ') {
    parsed.lines.push_back(
        {ParsedDiffLine::Kind::kContext, new_line ? new_line : old_line, body});
    if (old_line) ++old_line;
    if (new_line) ++new_line;
    if (old_rem) --old_rem;
    if (new_rem) --new_rem;
    return;
  }
  if (prefix == '-') {
    const std::size_t change_ln = new_line ? new_line : old_line;
    if (!parsed.first_changed_line && change_ln > 0) {
      parsed.first_changed_line = change_ln;
    }
    parsed.lines.push_back(
        {ParsedDiffLine::Kind::kRemoved, old_line ? old_line : new_line, body});
    if (old_line) ++old_line;
    if (old_rem) --old_rem;
    return;
  }
  if (prefix == '+') {
    const std::size_t ln = new_line ? new_line : old_line;
    if (!parsed.first_changed_line && ln > 0) parsed.first_changed_line = ln;
    parsed.lines.push_back({ParsedDiffLine::Kind::kAdded, ln, body});
    if (new_line) ++new_line;
    if (new_rem) --new_rem;
    return;
  }
  parsed.lines.push_back({ParsedDiffLine::Kind::kMeta, 0, ReplaceTabs(line)});
}

ParsedDiff ParseUnifiedDiff(const std::vector<std::string>& raw_lines) {
  ParsedDiff parsed{.structured = true};
  bool in_hunk = false;
  bool saw_hunk = false;
  std::size_t old_line = 0, new_line = 0, old_rem = 0, new_rem = 0;

  for (const std::string& line : raw_lines) {
    if (const auto hunk = ParseUnifiedHunkHeader(line); hunk.has_value()) {
      if (saw_hunk) {
        parsed.lines.push_back({ParsedDiffLine::Kind::kMeta, 0, "..."});
      }
      saw_hunk = in_hunk = true;
      old_line = hunk->old_start;
      new_line = hunk->new_start;
      old_rem = hunk->old_count;
      new_rem = hunk->new_count;
      continue;
    }
    if (!in_hunk) continue;
    if (old_rem == 0 && new_rem == 0 &&
        (line.starts_with("--- ") || line.starts_with("+++ "))) {
      in_hunk = false;
      continue;
    }
    if (line.starts_with("\\ No newline") ||
        line.starts_with("... [diff truncated")) {
      parsed.lines.push_back({ParsedDiffLine::Kind::kMeta, 0, line});
      continue;
    }
    if (!line.empty()) {
      AppendUnifiedDiffLine(line, old_line, new_line, old_rem, new_rem, parsed);
    }
  }
  return parsed;
}

ParsedDiff ParseDiffContent(std::string_view diff_text) {
  std::vector<std::string> raw_lines =
      SplitLines(SanitizeUntrustedOutput(diff_text));
  TrimTrailingEmptyLines(raw_lines);

  if (std::any_of(raw_lines.begin(), raw_lines.end(), [](const auto& l) {
        return ParseUnifiedHunkHeader(l).has_value();
      })) {
    return ParseUnifiedDiff(raw_lines);
  }
  if (std::any_of(raw_lines.begin(), raw_lines.end(), [](const auto& l) {
        return ParseNumberedDiffLine(l).has_value();
      })) {
    ParsedDiff parsed{.structured = true};
    for (const std::string& line : raw_lines) {
      if (auto nl = ParseNumberedDiffLine(line); nl.has_value()) {
        if (!parsed.first_changed_line &&
            (nl->kind == ParsedDiffLine::Kind::kRemoved ||
             nl->kind == ParsedDiffLine::Kind::kAdded) &&
            nl->line_num > 0) {
          parsed.first_changed_line = nl->line_num;
        }
        parsed.lines.push_back(std::move(*nl));
      } else {
        const std::string_view trimmed = TrimAscii(line);
        parsed.lines.push_back(
            {ParsedDiffLine::Kind::kMeta, 0,
             trimmed == "..." ? std::string{"..."} : ReplaceTabs(line)});
      }
    }
    return parsed;
  }

  ParsedDiff fallback{.structured = false};
  for (const std::string& line : raw_lines) {
    const auto kind =
        line.starts_with('+')
            ? ParsedDiffLine::Kind::kAdded
            : (line.starts_with('-') ? ParsedDiffLine::Kind::kRemoved
                                     : ParsedDiffLine::Kind::kContext);
    fallback.lines.push_back({kind, 0, ReplaceTabs(line)});
  }
  return fallback;
}

std::string FormatLineNum(std::size_t line_num, std::size_t num_width) {
  if (line_num == 0) return std::string(num_width, ' ');
  std::string s = std::to_string(line_num);
  if (s.size() < num_width) s.insert(0, num_width - s.size(), ' ');
  return s;
}

std::vector<std::string> RenderParsedDiff(const ParsedDiff& parsed,
                                          const Theme& theme) {
  std::vector<std::string> rendered;
  if (parsed.lines.empty()) return rendered;

  if (!parsed.structured) {
    rendered.reserve(parsed.lines.size());
    for (const ParsedDiffLine& line : parsed.lines) {
      const ThemeToken tok = line.kind == ParsedDiffLine::Kind::kAdded
                                 ? ThemeToken::kToolDiffAdded
                                 : (line.kind == ParsedDiffLine::Kind::kRemoved
                                        ? ThemeToken::kToolDiffRemoved
                                        : ThemeToken::kToolDiffContext);
      rendered.push_back(theme.Fg(tok, line.content));
    }
    return rendered;
  }

  std::size_t max_num = 0;
  for (const ParsedDiffLine& l : parsed.lines)
    max_num = std::max(max_num, l.line_num);
  std::size_t num_width = 1;
  for (std::size_t v = max_num; v >= 10; v /= 10) ++num_width;

  auto fmt = [&](ThemeToken tok, char sign, std::size_t ln,
                 std::string_view body) {
    return theme.Fg(tok, std::string(1, sign) + FormatLineNum(ln, num_width) +
                             " " + std::string{body});
  };

  for (std::size_t i = 0; i < parsed.lines.size();) {
    const ParsedDiffLine& cur = parsed.lines[i];
    if (cur.kind == ParsedDiffLine::Kind::kRemoved) {
      const std::size_t rem_start = i;
      while (i < parsed.lines.size() &&
             parsed.lines[i].kind == ParsedDiffLine::Kind::kRemoved) {
        ++i;
      }
      const std::size_t rem_end = i;
      const std::size_t add_start = i;
      while (i < parsed.lines.size() &&
             parsed.lines[i].kind == ParsedDiffLine::Kind::kAdded) {
        ++i;
      }
      const std::size_t rem_count = rem_end - rem_start;
      const std::size_t add_count = i - add_start;
      if (rem_count > 0 && rem_count == add_count &&
          rem_count <= kMaxPairedIntraLineDiffRun) {
        std::vector<std::string> added_out;
        added_out.reserve(add_count);
        for (std::size_t k = 0; k < rem_count; ++k) {
          const auto& rem = parsed.lines[rem_start + k];
          const auto& add = parsed.lines[add_start + k];
          const IntraLineResult intra =
              RenderIntraLineDiff(rem.content, add.content, theme);
          rendered.push_back(fmt(ThemeToken::kToolDiffRemoved, '-',
                                 rem.line_num, intra.removed));
          added_out.push_back(
              fmt(ThemeToken::kToolDiffAdded, '+', add.line_num, intra.added));
        }
        rendered.insert(rendered.end(),
                        std::make_move_iterator(added_out.begin()),
                        std::make_move_iterator(added_out.end()));
      } else {
        for (std::size_t k = rem_start; k < rem_end; ++k) {
          rendered.push_back(fmt(ThemeToken::kToolDiffRemoved, '-',
                                 parsed.lines[k].line_num,
                                 parsed.lines[k].content));
        }
        for (std::size_t k = add_start; k < i; ++k) {
          rendered.push_back(fmt(ThemeToken::kToolDiffAdded, '+',
                                 parsed.lines[k].line_num,
                                 parsed.lines[k].content));
        }
      }
      continue;
    }
    if (cur.kind == ParsedDiffLine::Kind::kAdded) {
      rendered.push_back(
          fmt(ThemeToken::kToolDiffAdded, '+', cur.line_num, cur.content));
    } else if (cur.kind == ParsedDiffLine::Kind::kContext) {
      rendered.push_back(
          fmt(ThemeToken::kToolDiffContext, ' ', cur.line_num, cur.content));
    } else {
      rendered.push_back(theme.Fg(
          ThemeToken::kToolDiffContext,
          cur.content == "..." ? (" " + std::string(num_width, ' ') + " ...")
                               : cur.content));
    }
    ++i;
  }
  return rendered;
}

// ---- Per-tool renderers ----------------------------------------------------

std::vector<std::string> RenderReadCard(const ToolCardInput& input,
                                        const ReadToolCall& call,
                                        const CardRenderCtx& ctx) {
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("read")) + " " +
      FormatToolPath(call.path, ctx.theme);
  if (const std::string range = FormatReadRange(call); !range.empty()) {
    header += ctx.theme.Fg(ThemeToken::kWarning, range);
  }
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kReadPreviewLines, ctx);
  return out;
}

struct EditDetailsWire {
  std::string diff{};
  std::optional<std::int64_t> first_changed_line{};

  static constexpr auto JsonFields() {
    return std::tuple{
        pike::json::Field("diff", &EditDetailsWire::diff),
        pike::json::Field("first_changed_line",
                          &EditDetailsWire::first_changed_line),
    };
  }
};

std::vector<std::string> RenderEditCard(const ToolCardInput& input,
                                        const EditToolCall& call,
                                        const CardRenderCtx& ctx) {
  ParsedDiff parsed;
  if (input.state != ToolCardState::kError) {
    const EditDetailsWire details =
        DecodeWireObject<EditDetailsWire>(
            input.details_json,
            pike::json::InvalidFieldPolicy::kWarnAndKeepDefault)
            .value_or(EditDetailsWire{});
    const std::string_view diff_source =
        !details.diff.empty() ? std::string_view{details.diff} : input.content;
    if (!diff_source.empty()) parsed = ParseDiffContent(diff_source);
    if (!parsed.first_changed_line.has_value() &&
        details.first_changed_line.has_value() &&
        *details.first_changed_line > 0) {
      parsed.first_changed_line =
          static_cast<std::size_t>(*details.first_changed_line);
    }
  }

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("edit")) + " " +
      FormatToolPath(call.path, ctx.theme);
  if (parsed.first_changed_line.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kWarning,
                           ":" + std::to_string(*parsed.first_changed_line));
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, ctx);
    return out;
  }
  (void)AppendExecutionOutput(out, RenderParsedDiff(parsed, ctx.theme),
                              ctx.content_w, ctx.theme,
                              ExecutionOutputOptions{
                                  .preview_lines = kEditPreviewLines,
                                  .expanded = ctx.expanded,
                                  .tail_window = false,
                                  .line_token = std::nullopt,
                              });
  return out;
}

std::vector<std::string> RenderWriteCard(const ToolCardInput& input,
                                         const WriteToolCall& call,
                                         const CardRenderCtx& ctx) {
  std::vector<std::string> out;
  AppendWrapped(out,
                ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("write")) +
                    " " + FormatToolPath(call.path, ctx.theme),
                ctx.content_w);

  std::vector<std::string> preview;
  if (call.content.has_value() && !call.content->empty()) {
    preview = PrepareOutputLines(*call.content);
  } else if (input.state != ToolCardState::kError && !input.content.empty()) {
    preview = PrepareOutputLines(input.content);
  }
  (void)AppendExecutionOutput(out, preview, ctx.content_w, ctx.theme,
                              ExecutionOutputOptions{
                                  .preview_lines = kWritePreviewLines,
                                  .expanded = ctx.expanded,
                                  .tail_window = false,
                                  .line_token = ThemeToken::kToolOutput,
                              });
  if (input.state == ToolCardState::kError) AppendErrorBody(out, input, ctx);
  return out;
}

bool HasSubprocessExecutionStop(
    const std::optional<pike::tools::bash_kernel::BashDetailsWire>&
        details) noexcept {
  if (!details.has_value() || details->execution_stop.empty()) return false;
  const std::string_view stop = details->execution_stop;
  return stop == "exited" || stop == "orphaned_pipe" || stop == "signaled" ||
         stop == "timed_out" || stop == "aborted" || stop == "detached";
}

std::string FormatBashErrorStatus(
    const ToolCardInput& input,
    const std::optional<pike::tools::bash_kernel::BashDetailsWire>& details) {
  if (details.has_value() && !details->execution_stop.empty()) {
    const std::string_view stop = details->execution_stop;
    if ((stop == "exited" || stop == "orphaned_pipe") &&
        details->exit_code.has_value() && *details->exit_code != 0) {
      return "(exit " + std::to_string(*details->exit_code) +
             (stop == "orphaned_pipe" ? ", orphaned processes killed)" : ")");
    }
    if (stop == "signaled") {
      const std::string sig_name =
          details->signal_name.has_value() && !details->signal_name->empty()
              ? SanitizeUntrustedOneLine(*details->signal_name)
              : (details->signal.has_value()
                     ? pike::tools::bash_kernel::SignalName(*details->signal)
                     : std::string{"signal"});
      return details->signal.has_value()
                 ? ("(signal " + sig_name + ", " +
                    std::to_string(128 + *details->signal) + ")")
                 : ("(signal " + sig_name + ")");
    }
    if (stop == "timed_out") {
      if (details->foreground_timeout_ms.has_value() &&
          *details->foreground_timeout_ms > 0U) {
        return "(timed out after " +
               pike::tools::bash_kernel::FormatDurationSeconds(
                   *details->foreground_timeout_ms) +
               ")";
      }
      return "(timed out)";
    }
    if (stop == "aborted") return "(aborted)";
  }
  if (!input.error_message.empty()) {
    return SanitizeUntrustedOutput(input.error_message);
  }
  if (!input.error_code.empty()) {
    return "(" + SanitizeUntrustedOneLine(input.error_code) + ")";
  }
  return "(failed)";
}

std::vector<std::string> RenderBashCard(const ToolCardInput& input,
                                        const BashToolCall& call,
                                        const CardRenderCtx& ctx) {
  const auto details =
      DecodeWireObject<pike::tools::bash_kernel::BashDetailsWire>(
          input.details_json);

  const std::string display_cmd =
      (call.command.has_value() && !call.command->empty())
          ? pike::tools::StripLeadingWorkspaceCdForDisplay(*call.command,
                                                           ctx.workspace_root)
          : std::string{};
  std::string header =
      !display_cmd.empty()
          ? ctx.theme.Fg(
                ThemeToken::kToolTitle,
                ctx.theme.Bold("$ " + SanitizeUntrustedOneLine(display_cmd)))
          : ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("$ ")) +
                ctx.theme.Fg(ThemeToken::kToolOutput, "...");
  if (call.timeout.has_value() && *call.timeout > 0.0) {
    header += ctx.theme.Fg(
        ThemeToken::kMuted,
        pike::StrCat({" (timeout ", pike::FormatGeneral(*call.timeout), "s)"}));
  }
  if (details.has_value() && details->execution_stop == "detached" &&
      details->job_id.has_value() && !details->job_id->empty()) {
    header += ctx.theme.Fg(
        ThemeToken::kMuted,
        " (bg: " + SanitizeUntrustedOneLine(*details->job_id) + ")");
  }
  if (details.has_value() && details->wall_time_ms > 0U) {
    header +=
        ctx.theme.Fg(ThemeToken::kMuted,
                     " (" + FormatDurationMs(details->wall_time_ms) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);

  const bool is_framework_error =
      input.state == ToolCardState::kError &&
      !HasSubprocessExecutionStop(details) &&
      (!input.error_message.empty() || !input.error_code.empty());
  if (!is_framework_error) {
    (void)AppendExecutionOutput(out, PrepareOutputLines(input.content),
                                ctx.content_w, ctx.theme,
                                ExecutionOutputOptions{
                                    .preview_lines = kBashPreviewLines,
                                    .expanded = ctx.expanded,
                                    .tail_window = true,
                                    .line_token = ThemeToken::kToolOutput,
                                    .hidden_unit = "earlier lines",
                                });
  }
  if (details.has_value()) {
    AppendSpillMetadata(out, details->truncated, details->spill_path,
                        "log: ", std::nullopt, ctx);
  }

  const bool failed_from_details =
      details.has_value() && !details->execution_stop.empty() &&
      (((details->execution_stop == "exited" ||
         details->execution_stop == "orphaned_pipe") &&
        details->exit_code.has_value() && *details->exit_code != 0) ||
       details->execution_stop == "signaled" ||
       details->execution_stop == "timed_out" ||
       details->execution_stop == "aborted" ||
       details->execution_stop == "spawn_failed");
  if (input.state == ToolCardState::kError || failed_from_details) {
    out.emplace_back();
    AppendWrapped(
        out,
        ctx.theme.Fg(ThemeToken::kError, FormatBashErrorStatus(input, details)),
        ctx.content_w);
  }
  return out;
}

std::vector<std::string> RenderBashStopCard(const ToolCardInput& input,
                                            const BashStopToolCall& call,
                                            const CardRenderCtx& ctx) {
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("bash_stop")) + " " +
      ((call.id.has_value() && !call.id->empty())
           ? ctx.theme.Fg(ThemeToken::kAccent,
                          SanitizeUntrustedOneLine(*call.id))
           : ctx.theme.Fg(ThemeToken::kToolOutput, "..."));
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kFallbackPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderGrepCard(const ToolCardInput& input,
                                        const GrepToolCall& call,
                                        const CardRenderCtx& ctx) {
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("grep")) + " " +
      ctx.theme.Fg(ThemeToken::kAccent,
                   "/" +
                       (call.pattern ? SanitizeUntrustedOneLine(*call.pattern)
                                     : std::string{}) +
                       "/") +
      ctx.theme.Fg(ThemeToken::kToolOutput,
                   " in " + FormatSafePath(call.path, "."));
  if (call.glob.has_value() && !call.glob->empty()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (" + SanitizeUntrustedOneLine(*call.glob) + ")");
  }
  if (call.limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " limit " + std::to_string(*call.limit));
  }
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kGrepPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderFindCard(const ToolCardInput& input,
                                        const FindToolCall& call,
                                        const CardRenderCtx& ctx) {
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("find")) + " " +
      ctx.theme.Fg(ThemeToken::kAccent,
                   call.pattern ? SanitizeUntrustedOneLine(*call.pattern)
                                : std::string{}) +
      ctx.theme.Fg(ThemeToken::kToolOutput,
                   " in " + FormatSafePath(call.path, "."));
  if (call.limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (limit " + std::to_string(*call.limit) + ")");
  }
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kFindPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderLsCard(const ToolCardInput& input,
                                      const LsToolCall& call,
                                      const CardRenderCtx& ctx) {
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("ls")) + " " +
      FormatToolPath(call.path, ctx.theme, ".");
  if (call.limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (limit " + std::to_string(*call.limit) + ")");
  }
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kLsPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderToolSearchCard(const ToolCardInput& input,
                                              const ToolSearchToolCall& call,
                                              const CardRenderCtx& ctx) {
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("tool_search"));
  if (call.query.has_value() && !call.query->empty()) {
    header += " " + ctx.theme.Fg(ThemeToken::kAccent,
                                 SanitizeUntrustedOneLine(*call.query));
  }
  if (call.limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (limit " + std::to_string(*call.limit) + ")");
  }
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kToolSearchPreviewLines, ctx);
  return out;
}

std::string FormatCodemodeCallSummary(std::uint64_t total,
                                      std::uint64_t running, std::uint64_t ok,
                                      std::uint64_t failed,
                                      std::uint64_t cancelled) {
  if (total == 0U) return {};
  std::string out = std::to_string(total) + (total == 1U ? " call" : " calls");
  std::string breakdown;
  const auto add_part = [&](std::uint64_t count, std::string_view label) {
    if (count == 0U) return;
    if (!breakdown.empty()) breakdown += ", ";
    breakdown += std::to_string(count) + " " + std::string{label};
  };
  add_part(running, "running");
  add_part(ok, "ok");
  add_part(failed, "error");
  add_part(cancelled, "cancelled");
  if (!breakdown.empty()) out += " (" + breakdown + ")";
  return out;
}

ThemeToken CodemodeStatusToken(std::string_view status, bool is_stop) noexcept {
  if (status == (is_stop ? "completed" : "ok")) return ThemeToken::kSuccess;
  if (status == (is_stop ? "aborted" : "running") ||
      (!is_stop && status == "cancelled")) {
    return ThemeToken::kWarning;
  }
  if (is_stop || status == "error") return ThemeToken::kError;
  return ThemeToken::kMuted;
}

void AppendCodemodeScriptPreview(std::vector<std::string>& out,
                                 const CodemodeToolCall& call,
                                 const CardRenderCtx& ctx) {
  if (!call.code.has_value() || TrimAscii(*call.code).empty()) return;
  const std::vector<std::string> lines = PrepareOutputLines(*call.code);
  if (lines.empty()) return;
  out.emplace_back();
  const std::size_t shown =
      ctx.expanded ? lines.size()
                   : std::min(lines.size(), kCodemodeScriptCollapsedLines);
  for (std::size_t i = 0; i < shown; ++i) {
    const std::string styled =
        ctx.theme.Fg(ThemeToken::kBorderMuted, "│ ") +
        (lines[i].empty() ? std::string{}
                          : ctx.theme.Fg(ThemeToken::kMuted, lines[i]));
    AppendWrapped(out, styled, ctx.content_w);
  }
  if (!ctx.expanded && lines.size() > kCodemodeScriptCollapsedLines) {
    const std::size_t hidden = lines.size() - kCodemodeScriptCollapsedLines;
    AppendWrapped(
        out,
        FormatExpandHint(
            hidden, hidden == 1U ? "more script line" : "more script lines",
            ctx.theme),
        ctx.content_w);
  }
}

void AppendCodemodeCalls(
    std::vector<std::string>& out,
    const std::vector<pike::tools::codemode::CodemodeCallWire>& calls,
    std::uint64_t total_calls, bool calls_truncated, const CardRenderCtx& ctx) {
  if (calls.empty()) return;
  out.emplace_back();
  std::size_t start = 0;
  if (!ctx.expanded && calls.size() > kCodemodeCallsCollapsedLimit) {
    start = calls.size() - kCodemodeCallsCollapsedLimit;
    const std::size_t hidden =
        total_calls > kCodemodeCallsCollapsedLimit
            ? static_cast<std::size_t>(total_calls -
                                       kCodemodeCallsCollapsedLimit)
            : start;
    AppendWrapped(
        out,
        FormatExpandHint(
            hidden, hidden == 1U ? "earlier call" : "earlier calls", ctx.theme),
        ctx.content_w);
  } else if (calls_truncated && total_calls > calls.size()) {
    const std::uint64_t omitted = total_calls - calls.size();
    AppendWrapped(out,
                  ctx.theme.Fg(ThemeToken::kMuted,
                               "... (" + std::to_string(omitted) +
                                   (omitted == 1U ? " earlier call omitted)"
                                                  : " earlier calls omitted)")),
                  ctx.content_w);
  }
  for (std::size_t i = start; i < calls.size(); ++i) {
    const auto& c = calls[i];
    const std::string safe_status = c.status.empty()
                                        ? std::string{"unknown"}
                                        : SanitizeUntrustedOneLine(c.status);
    const std::string safe_name =
        c.name.empty() ? std::string{"tool"} : SanitizeUntrustedOneLine(c.name);
    std::string line =
        "  " +
        ctx.theme.Fg(CodemodeStatusToken(safe_status, /*is_stop=*/false),
                     "[" + safe_status + "]") +
        " " + ctx.theme.Fg(ThemeToken::kAccent, safe_name);
    if (!c.args_preview.empty()) {
      std::string args = SanitizeUntrustedOneLine(c.args_preview);
      if (!ctx.expanded) {
        args = TruncateToWidth(args, kCodemodeCallArgsCollapsedChars);
      }
      line += " " + ctx.theme.Fg(ThemeToken::kMuted, args);
    }
    if (c.duration_ms.has_value()) {
      line += " " + ctx.theme.Fg(ThemeToken::kMuted,
                                 "(" + FormatDurationMs(*c.duration_ms) + ")");
    }
    if (c.error_preview.has_value() && !c.error_preview->empty()) {
      std::string err = SanitizeUntrustedOneLine(*c.error_preview);
      if (!ctx.expanded) {
        err = TruncateToWidth(err, kCodemodeCallErrorCollapsedChars);
      }
      line += " " + ctx.theme.Fg(ThemeToken::kError, "— " + err);
    }
    AppendWrapped(out, line, ctx.content_w);
  }
}

std::string FormatCodemodeErrorStatus(
    const ToolCardInput& input,
    const std::optional<pike::tools::codemode::CodemodeDetailsWire>& details) {
  if (details.has_value() &&
      pike::tools::codemode::IsKnownCodemodeScriptStop(details->script_stop) &&
      details->script_stop != "completed") {
    const std::string safe_stop =
        SanitizeUntrustedOneLine(details->script_stop);
    if (safe_stop == "timed_out" && details->effective_timeout_ms > 0U) {
      return "(timed_out after " +
             FormatDurationMs(details->effective_timeout_ms) + ")";
    }
    return "(" + safe_stop + ")";
  }
  if (!input.error_message.empty()) {
    return SanitizeUntrustedOutput(input.error_message);
  }
  if (!input.error_code.empty()) {
    return "(" + SanitizeUntrustedOneLine(input.error_code) + ")";
  }
  return "(failed)";
}

std::vector<std::string> RenderCodemodeCard(const ToolCardInput& input,
                                            const CodemodeToolCall& call,
                                            const CardRenderCtx& ctx) {
  const auto details =
      DecodeWireObject<pike::tools::codemode::CodemodeDetailsWire>(
          input.details_json);
  const auto progress =
      input.state == ToolCardState::kPending
          ? DecodeWireObject<pike::tools::codemode::CodemodeProgressWire>(
                input.progress_json)
          : std::nullopt;
  const bool has_script_stop =
      details.has_value() &&
      pike::tools::codemode::IsKnownCodemodeScriptStop(details->script_stop);

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("codemode"));
  if (call.timeout_ms.has_value() && *call.timeout_ms > 0U) {
    header +=
        ctx.theme.Fg(ThemeToken::kMuted,
                     " (timeout " + FormatDurationMs(*call.timeout_ms) + ")");
  }
  if (input.state == ToolCardState::kPending) {
    header += " " + ctx.theme.Fg(ThemeToken::kWarning, "[running]");
    if (progress.has_value()) {
      if (const std::string summary = FormatCodemodeCallSummary(
              progress->nested_calls_total, progress->nested_calls_running,
              progress->nested_calls_ok, progress->nested_calls_failed,
              progress->nested_calls_cancelled);
          !summary.empty()) {
        header += ctx.theme.Fg(ThemeToken::kMuted, " · " + summary);
      }
    }
  } else if (details.has_value() && has_script_stop) {
    const std::string safe_stop =
        SanitizeUntrustedOneLine(details->script_stop);
    header +=
        " " +
        ctx.theme.Fg(CodemodeStatusToken(safe_stop, /*is_stop=*/true),
                     "[" + safe_stop + "]") +
        ctx.theme.Fg(ThemeToken::kMuted,
                     " (" + FormatDurationMs(details->wall_time_ms) + ")");
    if (details->exited_early) {
      header += ctx.theme.Fg(ThemeToken::kMuted, " (early exit)");
    }
    if (const std::string summary = FormatCodemodeCallSummary(
            details->nested_calls_total, 0U, details->nested_calls_ok,
            details->nested_calls_failed, details->nested_calls_cancelled);
        !summary.empty()) {
      header += ctx.theme.Fg(ThemeToken::kMuted, " · " + summary);
    }
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendCodemodeScriptPreview(out, call, ctx);

  if (input.state == ToolCardState::kPending && progress.has_value()) {
    AppendCodemodeCalls(out, progress->calls, progress->nested_calls_total,
                        progress->calls_truncated, ctx);
  } else if (details.has_value()) {
    AppendCodemodeCalls(out, details->calls, details->nested_calls_total,
                        details->calls_truncated, ctx);
  }

  const bool is_framework_error =
      input.state == ToolCardState::kError && !has_script_stop &&
      (!input.error_message.empty() || !input.error_code.empty());
  if (!is_framework_error) {
    std::vector<std::string> lines = PrepareOutputLines(input.content);
    if (has_script_stop && !lines.empty() &&
        lines.front().starts_with("[codemode ") &&
        lines.front().ends_with("ms]")) {
      lines.erase(lines.begin());
      while (!lines.empty() && lines.front().empty())
        lines.erase(lines.begin());
    }
    (void)AppendExecutionOutput(
        out, lines, ctx.content_w, ctx.theme,
        ExecutionOutputOptions{
            .preview_lines = kCodemodeOutputCollapsedLines,
            .expanded = ctx.expanded,
            .tail_window = false,
            .line_token = ThemeToken::kToolOutput,
        });
  }

  if (details.has_value()) {
    AppendSpillMetadata(
        out, details->truncated || details->worker_output_truncated,
        details->spill_path, "spill: ", details->spill_error, ctx);
  }
  const bool failed_from_details = details.has_value() && has_script_stop &&
                                   details->script_stop != "completed";
  if (input.state == ToolCardState::kError || failed_from_details) {
    out.emplace_back();
    AppendWrapped(out,
                  ctx.theme.Fg(ThemeToken::kError,
                               FormatCodemodeErrorStatus(input, details)),
                  ctx.content_w);
  }
  return out;
}

std::vector<std::string> RenderGenericToolCard(const ToolCardInput& input,
                                               const CardRenderCtx& ctx) {
  std::optional<pike::json::Doc> args_doc;
  std::vector<std::pair<std::string_view, pike::json::View>> args;
  if (!TrimAscii(input.arguments_json).empty()) {
    if (auto parsed = pike::json::ParseDoc(input.arguments_json);
        parsed.has_value() && parsed->Root().IsObject()) {
      args_doc.emplace(std::move(*parsed));
      for (auto it = args_doc->Root().ObjectIter(); it.Next();) {
        args.emplace_back(it.Key(), it.Value());
      }
      std::sort(args.begin(), args.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
    }
  }
  const std::string safe_name = SanitizeUntrustedOneLine(input.tool_name);
  std::string header = ctx.theme.Fg(
      ThemeToken::kToolTitle,
      ctx.theme.Bold(safe_name.empty() ? std::string{"tool"} : safe_name));

  std::vector<std::string> out;
  if (!args.empty()) {
    if (!ctx.expanded) {
      std::string pairs;
      for (const auto& [k, v] : args) {
        if (!pairs.empty()) pairs.push_back(' ');
        pairs += SanitizeUntrustedOneLine(k) + "=" +
                 SanitizeUntrustedOneLine(v.AsRawJson());
      }
      header +=
          " " + ctx.theme.Fg(ThemeToken::kMuted,
                             TruncateToWidth(pairs, kCollapsedArgsMaxChars));
      AppendWrapped(out, header, ctx.content_w);
    } else {
      AppendWrapped(out, header, ctx.content_w);
      for (const auto& [k, v] : args) {
        const std::string safe_key = SanitizeUntrustedOneLine(k);
        const auto decoded_str = v.AsString();
        const std::string raw_fallback =
            decoded_str.has_value() ? std::string{} : v.AsRawJson();
        std::vector<std::string> val_lines = PrepareOutputLines(
            decoded_str.has_value() ? *decoded_str
                                    : std::string_view{raw_fallback});
        if (val_lines.empty()) {
          AppendWrapped(out,
                        ctx.theme.Fg(ThemeToken::kMuted, "  " + safe_key + ":"),
                        ctx.content_w);
          continue;
        }
        AppendWrapped(out,
                      ctx.theme.Fg(ThemeToken::kMuted,
                                   "  " + safe_key + ": " + val_lines[0]),
                      ctx.content_w);
        for (std::size_t li = 1; li < val_lines.size(); ++li) {
          AppendWrapped(
              out, ctx.theme.Fg(ThemeToken::kMuted, "    " + val_lines[li]),
              ctx.content_w);
        }
      }
    }
  } else {
    const std::string_view trimmed_args = TrimAscii(input.arguments_json);
    if (!trimmed_args.empty() && trimmed_args != "{}") {
      if (!ctx.expanded) {
        header += " " + ctx.theme.Fg(ThemeToken::kMuted,
                                     TruncateToWidth(
                                         SanitizeUntrustedOneLine(trimmed_args),
                                         kCollapsedArgsMaxChars));
        AppendWrapped(out, header, ctx.content_w);
      } else {
        AppendWrapped(out, header, ctx.content_w);
        AppendWrappedLines(out, PrepareOutputLines(trimmed_args),
                           ThemeToken::kMuted, ctx);
      }
    } else {
      AppendWrapped(out, header, ctx.content_w);
    }
  }

  AppendResultBody(out, input, kFallbackPreviewLines, ctx);
  return out;
}

ThemeToken BackgroundTokenForState(ToolCardState state) noexcept {
  switch (state) {
    case ToolCardState::kPending:
      return ThemeToken::kToolPendingBg;
    case ToolCardState::kSuccess:
      return ThemeToken::kToolSuccessBg;
    case ToolCardState::kError:
      return ThemeToken::kToolErrorBg;
  }
  return ThemeToken::kToolSuccessBg;
}

}  // namespace

ExecutionOutputSummary AppendExecutionOutput(
    std::vector<std::string>& out, const std::vector<std::string>& lines,
    int content_w, const Theme& theme, const ExecutionOutputOptions& options) {
  ExecutionOutputSummary summary;
  if (lines.empty()) return summary;

  auto style_line = [&](const std::string& raw) -> std::string {
    if (raw.empty()) return {};
    return options.line_token.has_value() ? theme.Fg(*options.line_token, raw)
                                          : raw;
  };

  if (options.tail_window) {
    std::vector<std::string> visual_lines;
    visual_lines.reserve(lines.size());
    for (const std::string& raw : lines) {
      std::vector<std::string> wrapped =
          WrapAnsiText(style_line(raw), content_w);
      visual_lines.insert(visual_lines.end(),
                          std::make_move_iterator(wrapped.begin()),
                          std::make_move_iterator(wrapped.end()));
    }
    summary.total_visual_lines = visual_lines.size();
    summary.exceeded_preview = visual_lines.size() > options.preview_lines;
    const std::size_t start =
        (!options.expanded && summary.exceeded_preview)
            ? (visual_lines.size() - options.preview_lines)
            : 0;
    summary.hidden_lines = start;

    out.emplace_back();
    if (start > 0 && options.emit_expand_hint) {
      out.push_back(
          std::string{options.line_prefix} +
          TruncateToWidth(FormatExpandHint(start, options.hidden_unit, theme),
                          content_w));
    }
    for (std::size_t i = start; i < visual_lines.size(); ++i) {
      if (visual_lines[i].empty()) {
        out.emplace_back();
      } else if (options.line_prefix.empty()) {
        out.push_back(std::move(visual_lines[i]));
      } else {
        out.push_back(std::string{options.line_prefix} + visual_lines[i]);
      }
    }
    return summary;
  }

  summary.total_visual_lines = lines.size();
  summary.exceeded_preview = lines.size() > options.preview_lines;
  const std::size_t shown = options.expanded
                                ? lines.size()
                                : std::min(lines.size(), options.preview_lines);
  summary.hidden_lines = lines.size() - shown;

  out.emplace_back();
  for (std::size_t i = 0; i < shown; ++i) {
    if (options.line_prefix.empty()) {
      AppendWrapped(out, style_line(lines[i]), content_w);
    } else {
      for (const std::string& wline :
           WrapAnsiText(style_line(lines[i]), content_w)) {
        out.push_back(wline.empty()
                          ? std::string{}
                          : (std::string{options.line_prefix} + wline));
      }
    }
  }
  if (summary.hidden_lines > 0 && options.emit_expand_hint) {
    AppendWrapped(
        out, FormatExpandHint(summary.hidden_lines, options.hidden_unit, theme),
        content_w);
  }
  return summary;
}

std::vector<std::string> RenderToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options) {
  width = std::max(1, width);
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const CardRenderCtx ctx{
      .content_w = layout.content_w,
      .theme = theme,
      .expanded = options.expanded,
      .workspace_root = options.workspace_root,
  };

  const DecodedToolCall decoded =
      DecodeBuiltinToolCall(input.tool_name, input.arguments_json);
  std::vector<std::string> content_lines = std::visit(
      pike::Overloaded{
          [&](const ReadToolCall& c) { return RenderReadCard(input, c, ctx); },
          [&](const EditToolCall& c) { return RenderEditCard(input, c, ctx); },
          [&](const WriteToolCall& c) {
            return RenderWriteCard(input, c, ctx);
          },
          [&](const BashToolCall& c) { return RenderBashCard(input, c, ctx); },
          [&](const BashStopToolCall& c) {
            return RenderBashStopCard(input, c, ctx);
          },
          [&](const GrepToolCall& c) { return RenderGrepCard(input, c, ctx); },
          [&](const FindToolCall& c) { return RenderFindCard(input, c, ctx); },
          [&](const LsToolCall& c) { return RenderLsCard(input, c, ctx); },
          [&](const ToolSearchToolCall& c) {
            return RenderToolSearchCard(input, c, ctx);
          },
          [&](const CodemodeToolCall& c) {
            return RenderCodemodeCard(input, c, ctx);
          },
          [&](const GenericToolCall&) {
            return RenderGenericToolCard(input, ctx);
          },
      },
      decoded);

  return RenderBoxedLines(content_lines, width, layout.pad,
                          BackgroundTokenForState(input.state),
                          theme.FgSgr(ThemeToken::kToolOutput), theme);
}

}  // namespace pike::tui
