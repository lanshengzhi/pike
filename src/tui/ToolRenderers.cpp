#include "ToolRenderers.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return text;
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
    if (!seg.empty() && seg.back() == '\r') {
      seg.remove_suffix(1);
    }
    out.emplace_back(seg);
    start = nl + 1;
  }
  return out;
}

std::string ApplyBaseStyle(std::string_view text, std::string_view fg_sgr,
                           std::string_view bg_sgr, bool italic) {
  const std::string base_sgr =
      std::string{bg_sgr} + std::string{fg_sgr} + (italic ? "\x1b[3m" : "");
  if (base_sgr.empty()) {
    return std::string{text};
  }

  std::string out;
  out.reserve(text.size() + base_sgr.size() * 2 + 8);
  out += base_sgr;

  std::size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '\x1b') {
      const std::size_t seq_len = MatchAnsiSequence(text, i);
      const std::string_view seq = text.substr(i, seq_len);
      if (seq_len >= 3 && seq[1] == '[' && seq.back() == 'm') {
        const std::string_view params = seq.substr(2, seq_len - 3);
        if (params.empty() || params == "0") {
          out.append(seq);
          if (i + seq_len < text.size()) {
            out += base_sgr;
          }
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
    out.push_back(text[i]);
    ++i;
  }

  if (!out.ends_with("\x1b[0m")) {
    out += "\x1b[0m";
  }
  return out;
}

std::vector<std::string> RenderBoxedLines(
    const std::vector<std::string>& content_lines, int width, int pad,
    ThemeToken bg_token, std::string_view default_fg_sgr, const Theme& theme) {
  if (content_lines.empty()) {
    return {};
  }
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
      padded = SliceByColumn(padded, 0, width).text;
      vis = VisibleWidth(padded);
    }
    if (vis < width) {
      padded.append(static_cast<std::size_t>(width - vis), ' ');
    }
    out.push_back(ApplyBaseStyle(padded, default_fg_sgr, bg_sgr, false));
  }
  out.push_back(blank_pad_line);
  return out;
}

namespace detail {

// Subset of `BashDetailsWire` consumed by `RenderBashCard` (tolerates unknown
// keys so historical or extended details objects parse cleanly).
struct BashCardDetails {
  std::optional<std::string> execution_stop{};
  std::optional<std::string> job_id{};
  std::optional<int> exit_code{};
  std::optional<int> signal{};
  std::optional<std::string> signal_name{};
  std::optional<std::uint64_t> wall_time_ms{};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> requested_timeout_ms{};
  std::optional<bool> orphaned_processes_killed{};
  std::optional<bool> truncated{};
  std::optional<bool> binary{};
  std::optional<std::string> spill_path{};
};

}  // namespace detail

namespace {

constexpr std::size_t kReadPreviewLines = 10;
constexpr std::size_t kWritePreviewLines = 10;
constexpr std::size_t kEditPreviewLines = 15;
constexpr std::size_t kBashPreviewLines = 20;
constexpr std::size_t kGrepPreviewLines = 15;
constexpr std::size_t kFindPreviewLines = 15;
constexpr std::size_t kLsPreviewLines = 15;
constexpr std::size_t kToolSearchPreviewLines = 10;
constexpr std::size_t kFallbackPreviewLines = 10;
constexpr int kCollapsedArgsMaxChars = 100;
constexpr std::size_t kMaxPairedIntraLineDiffRun = 16;
constexpr std::size_t kMaxLcsDpCells = 4096;

using JsonObject = std::map<std::string, glz::raw_json, std::less<>>;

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
  const char* home = std::getenv("HOME");
  if (home != nullptr && home[0] != '\0') {
    const std::string_view h{home};
    if (path == h) {
      return "~";
    }
    if (path.size() > h.size() && path.starts_with(h) &&
        path[h.size()] == '/') {
      return "~" + std::string{path.substr(h.size())};
    }
  }
  return std::string{path};
}

void TrimTrailingEmptyLines(std::vector<std::string>& lines) {
  while (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }
}

template <typename Int>
std::optional<Int> ParseInteger(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  Int value = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

std::optional<JsonObject> ParseJsonObject(std::string_view json) {
  if (TrimAscii(json).empty()) {
    return std::nullopt;
  }
  JsonObject obj;
  if (glz::read_json(obj, json)) {
    return std::nullopt;
  }
  return obj;
}

std::optional<std::string> GetStringArg(const JsonObject& obj,
                                        std::string_view key) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    return std::nullopt;
  }
  std::string value;
  if (glz::read_json(value, it->second.str)) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::string> GetPathArg(const JsonObject& obj) {
  if (auto p = GetStringArg(obj, "path"); p.has_value()) {
    return p;
  }
  return GetStringArg(obj, "file_path");
}

std::optional<std::int64_t> GetIntArg(const JsonObject& obj,
                                      std::string_view key) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    return std::nullopt;
  }
  std::int64_t int_val = 0;
  if (!glz::read_json(int_val, it->second.str)) {
    return int_val;
  }
  double dbl_val = 0.0;
  if (!glz::read_json(dbl_val, it->second.str) && std::isfinite(dbl_val) &&
      dbl_val >= -0x1p63 && dbl_val < 0x1p63 &&
      std::trunc(dbl_val) == dbl_val) {
    return static_cast<std::int64_t>(dbl_val);
  }
  std::string str_val;
  if (!glz::read_json(str_val, it->second.str)) {
    return ParseInteger<std::int64_t>(TrimAscii(str_val));
  }
  return std::nullopt;
}

std::optional<double> GetDoubleArg(const JsonObject& obj,
                                   std::string_view key) {
  const auto it = obj.find(key);
  if (it == obj.end()) {
    return std::nullopt;
  }
  double value = 0.0;
  if (glz::read_json(value, it->second.str) || !std::isfinite(value)) {
    return std::nullopt;
  }
  return value;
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

void AppendPreviewLines(std::vector<std::string>& out,
                        const std::vector<std::string>& lines,
                        std::size_t preview_limit,
                        std::optional<ThemeToken> token,
                        const CardRenderCtx& ctx) {
  if (lines.empty()) {
    return;
  }
  out.emplace_back();
  const std::size_t shown =
      ctx.expanded ? lines.size() : std::min(lines.size(), preview_limit);
  for (std::size_t i = 0; i < shown; ++i) {
    const std::string styled =
        lines[i].empty()
            ? std::string{}
            : (token.has_value() ? ctx.theme.Fg(*token, lines[i]) : lines[i]);
    AppendWrapped(out, styled, ctx.content_w);
  }
  if (!ctx.expanded && lines.size() > preview_limit) {
    AppendWrapped(
        out,
        FormatExpandHint(lines.size() - preview_limit, "more lines", ctx.theme),
        ctx.content_w);
  }
}

std::vector<std::string> PrepareOutputLines(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  std::vector<std::string> lines =
      SplitLines(ReplaceTabs(SanitizeUntrustedOutput(raw)));
  TrimTrailingEmptyLines(lines);
  return lines;
}

void AppendErrorBody(std::vector<std::string>& out, const ToolCardInput& input,
                     const CardRenderCtx& ctx) {
  const std::string_view raw =
      !input.content.empty() ? input.content : input.error_message;
  const std::vector<std::string> lines = PrepareOutputLines(raw);
  if (lines.empty()) {
    return;
  }
  out.emplace_back();
  AppendWrappedLines(out, lines, ThemeToken::kError, ctx);
}

void AppendResultBody(std::vector<std::string>& out, const ToolCardInput& input,
                      std::size_t preview_limit, const CardRenderCtx& ctx) {
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, ctx);
    return;
  }
  const std::vector<std::string> lines = PrepareOutputLines(input.content);
  AppendPreviewLines(out, lines, preview_limit, ThemeToken::kToolOutput, ctx);
}

// ---- Word-level intra-line diff & structured edit rendering ----------------

bool IsWordByte(unsigned char c) noexcept {
  return std::isalnum(c) != 0 || c == '_' || c >= 0x80u;
}

bool IsHorizontalSpace(char c) noexcept { return c == ' ' || c == '\t'; }

std::vector<std::string_view> TokenizeForWordDiff(std::string_view text) {
  std::vector<std::string_view> tokens;
  std::size_t i = 0;
  while (i < text.size()) {
    const std::size_t start = i;
    const auto c = static_cast<unsigned char>(text[i]);
    if (IsHorizontalSpace(text[i])) {
      while (i < text.size() && IsHorizontalSpace(text[i])) {
        ++i;
      }
    } else if (IsWordByte(c)) {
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
      ops.push_back(
          DiffOp{DiffOp::Kind::kRemoved, old_tokens[prefix_count + i]});
    }
    for (std::size_t j = 0; j < new_len; ++j) {
      ops.push_back(DiffOp{DiffOp::Kind::kAdded, new_tokens[prefix_count + j]});
    }
    return ops;
  }

  const std::size_t cols = new_len + 1;
  std::vector<std::uint16_t> dp((old_len + 1) * cols, 0);
  for (std::size_t i = old_len; i > 0; --i) {
    for (std::size_t j = new_len; j > 0; --j) {
      if (old_tokens[prefix_count + i - 1] ==
          new_tokens[prefix_count + j - 1]) {
        dp[(i - 1) * cols + (j - 1)] =
            static_cast<std::uint16_t>(dp[i * cols + j] + 1);
      } else {
        dp[(i - 1) * cols + (j - 1)] =
            std::max(dp[i * cols + (j - 1)], dp[(i - 1) * cols + j]);
      }
    }
  }

  std::size_t i = 0;
  std::size_t j = 0;
  while (i < old_len && j < new_len) {
    if (old_tokens[prefix_count + i] == new_tokens[prefix_count + j]) {
      ops.push_back(DiffOp{DiffOp::Kind::kEqual, old_tokens[prefix_count + i]});
      ++i;
      ++j;
    } else if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
      ops.push_back(
          DiffOp{DiffOp::Kind::kRemoved, old_tokens[prefix_count + i]});
      ++i;
    } else {
      ops.push_back(DiffOp{DiffOp::Kind::kAdded, new_tokens[prefix_count + j]});
      ++j;
    }
  }
  while (i < old_len) {
    ops.push_back(
        DiffOp{DiffOp::Kind::kRemoved, old_tokens[prefix_count + i++]});
  }
  while (j < new_len) {
    ops.push_back(DiffOp{DiffOp::Kind::kAdded, new_tokens[prefix_count + j++]});
  }
  return ops;
}

void AppendInverseSpan(std::string& out, std::string_view span,
                       bool& is_first_changed, const Theme& theme) {
  if (span.empty()) {
    return;
  }
  if (is_first_changed) {
    std::size_t ws = 0;
    while (ws < span.size() && IsHorizontalSpace(span[ws])) {
      ++ws;
    }
    out.append(span.substr(0, ws));
    span.remove_prefix(ws);
    is_first_changed = false;
  }
  if (!span.empty()) {
    out += theme.Inverse(span);
  }
}

IntraLineResult AssembleIntraLine(std::string_view common_indent,
                                  std::string_view prefix_str,
                                  std::string_view suffix_str,
                                  const std::vector<DiffOp>& ops,
                                  const Theme& theme) {
  std::string removed_line{common_indent};
  removed_line += prefix_str;
  std::string added_line{common_indent};
  added_line += prefix_str;

  bool is_first_removed = true;
  bool is_first_added = true;
  std::string pending_removed;
  std::string pending_added;

  const auto flush_changed = [&]() {
    if (!pending_removed.empty()) {
      AppendInverseSpan(removed_line, pending_removed, is_first_removed, theme);
      pending_removed.clear();
    }
    if (!pending_added.empty()) {
      AppendInverseSpan(added_line, pending_added, is_first_added, theme);
      pending_added.clear();
    }
  };

  for (const DiffOp& op : ops) {
    switch (op.kind) {
      case DiffOp::Kind::kEqual:
        flush_changed();
        removed_line.append(op.token);
        added_line.append(op.token);
        break;
      case DiffOp::Kind::kRemoved:
        pending_removed.append(op.token);
        break;
      case DiffOp::Kind::kAdded:
        pending_added.append(op.token);
        break;
    }
  }
  flush_changed();

  removed_line += suffix_str;
  added_line += suffix_str;
  return IntraLineResult{.removed = std::move(removed_line),
                         .added = std::move(added_line)};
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
  const std::vector<std::string_view> old_tokens =
      TokenizeForWordDiff(old_content.substr(common_indent_len));
  const std::vector<std::string_view> new_tokens =
      TokenizeForWordDiff(new_content.substr(common_indent_len));

  std::size_t prefix_count = 0;
  while (prefix_count < old_tokens.size() && prefix_count < new_tokens.size() &&
         old_tokens[prefix_count] == new_tokens[prefix_count]) {
    ++prefix_count;
  }

  std::size_t suffix_count = 0;
  const std::size_t old_rem = old_tokens.size() - prefix_count;
  const std::size_t new_rem = new_tokens.size() - prefix_count;
  while (suffix_count < old_rem && suffix_count < new_rem &&
         old_tokens[old_tokens.size() - 1 - suffix_count] ==
             new_tokens[new_tokens.size() - 1 - suffix_count]) {
    ++suffix_count;
  }

  std::string prefix_str;
  for (std::size_t i = 0; i < prefix_count; ++i) {
    prefix_str.append(old_tokens[i]);
  }
  std::string suffix_str;
  for (std::size_t i = old_tokens.size() - suffix_count; i < old_tokens.size();
       ++i) {
    suffix_str.append(old_tokens[i]);
  }

  const std::vector<DiffOp> ops =
      ComputeMiddleDiffOps(old_tokens, new_tokens, prefix_count, suffix_count);
  return AssembleIntraLine(common_indent, prefix_str, suffix_str, ops, theme);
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
    std::string_view part) {
  const std::size_t comma = part.find(',');
  if (comma == std::string_view::npos) {
    const auto start = ParseInteger<std::size_t>(part);
    if (!start.has_value()) {
      return std::nullopt;
    }
    return std::pair<std::size_t, std::size_t>{*start, 1};
  }
  const auto start = ParseInteger<std::size_t>(part.substr(0, comma));
  const auto count = ParseInteger<std::size_t>(part.substr(comma + 1));
  if (!start.has_value() || !count.has_value()) {
    return std::nullopt;
  }
  return std::pair<std::size_t, std::size_t>{*start, *count};
}

std::optional<UnifiedHunkHeader> ParseUnifiedHunkHeader(std::string_view line) {
  if (!line.starts_with("@@ -")) {
    return std::nullopt;
  }
  const std::size_t close = line.find(" @@", 4);
  if (close == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view header = line.substr(4, close - 4);
  const std::size_t plus = header.find(" +");
  if (plus == std::string_view::npos) {
    return std::nullopt;
  }
  const auto old_range = ParseHunkRange(header.substr(0, plus));
  const auto new_range = ParseHunkRange(header.substr(plus + 2));
  if (!old_range.has_value() || !new_range.has_value()) {
    return std::nullopt;
  }
  return UnifiedHunkHeader{
      .old_start = old_range->first,
      .old_count = old_range->second,
      .new_start = new_range->first,
      .new_count = new_range->second,
  };
}

std::optional<ParsedDiffLine> ParseNumberedDiffLine(std::string_view line) {
  if (line.size() < 3) {
    return std::nullopt;
  }
  const char prefix = line[0];
  ParsedDiffLine::Kind kind{};
  if (prefix == '+') {
    kind = ParsedDiffLine::Kind::kAdded;
  } else if (prefix == '-') {
    kind = ParsedDiffLine::Kind::kRemoved;
  } else if (prefix == ' ') {
    kind = ParsedDiffLine::Kind::kContext;
  } else {
    return std::nullopt;
  }

  std::size_t pos = 1;
  while (pos < line.size() && line[pos] == ' ') {
    ++pos;
  }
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
  if (!num.has_value()) {
    return std::nullopt;
  }
  return ParsedDiffLine{
      .kind = kind,
      .line_num = *num,
      .content = ReplaceTabs(line.substr(pos + 1)),
  };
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
    const std::size_t ln = new_line > 0 ? new_line : old_line;
    parsed.lines.push_back(ParsedDiffLine{
        .kind = ParsedDiffLine::Kind::kContext,
        .line_num = ln,
        .content = body,
    });
    if (old_line > 0) ++old_line;
    if (new_line > 0) ++new_line;
    if (old_rem > 0) --old_rem;
    if (new_rem > 0) --new_rem;
    return;
  }
  if (prefix == '-') {
    const std::size_t ln = old_line > 0 ? old_line : new_line;
    if (!parsed.first_changed_line.has_value()) {
      const std::size_t change_ln = new_line > 0 ? new_line : old_line;
      if (change_ln > 0) {
        parsed.first_changed_line = change_ln;
      }
    }
    parsed.lines.push_back(ParsedDiffLine{
        .kind = ParsedDiffLine::Kind::kRemoved,
        .line_num = ln,
        .content = body,
    });
    if (old_line > 0) ++old_line;
    if (old_rem > 0) --old_rem;
    return;
  }
  if (prefix == '+') {
    const std::size_t ln = new_line > 0 ? new_line : old_line;
    if (!parsed.first_changed_line.has_value() && ln > 0) {
      parsed.first_changed_line = ln;
    }
    parsed.lines.push_back(ParsedDiffLine{
        .kind = ParsedDiffLine::Kind::kAdded,
        .line_num = ln,
        .content = body,
    });
    if (new_line > 0) ++new_line;
    if (new_rem > 0) --new_rem;
    return;
  }
  parsed.lines.push_back(ParsedDiffLine{
      .kind = ParsedDiffLine::Kind::kMeta,
      .line_num = 0,
      .content = ReplaceTabs(line),
  });
}

ParsedDiff ParseUnifiedDiff(const std::vector<std::string>& raw_lines) {
  ParsedDiff parsed;
  parsed.structured = true;
  bool in_hunk = false;
  bool saw_hunk = false;
  std::size_t old_line = 0;
  std::size_t new_line = 0;
  std::size_t old_rem = 0;
  std::size_t new_rem = 0;

  for (const std::string& line : raw_lines) {
    if (const auto hunk = ParseUnifiedHunkHeader(line); hunk.has_value()) {
      if (saw_hunk) {
        parsed.lines.push_back(ParsedDiffLine{
            .kind = ParsedDiffLine::Kind::kMeta,
            .line_num = 0,
            .content = "...",
        });
      }
      saw_hunk = true;
      in_hunk = true;
      old_line = hunk->old_start;
      new_line = hunk->new_start;
      old_rem = hunk->old_count;
      new_rem = hunk->new_count;
      continue;
    }
    if (!in_hunk) {
      continue;
    }
    if (old_rem == 0 && new_rem == 0 &&
        (line.starts_with("--- ") || line.starts_with("+++ "))) {
      in_hunk = false;
      continue;
    }
    if (line.starts_with("\\ No newline") ||
        line.starts_with("... [diff truncated")) {
      parsed.lines.push_back(ParsedDiffLine{
          .kind = ParsedDiffLine::Kind::kMeta,
          .line_num = 0,
          .content = line,
      });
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

  const bool has_unified_hunk = std::any_of(
      raw_lines.begin(), raw_lines.end(), [](const std::string& line) {
        return ParseUnifiedHunkHeader(line).has_value();
      });
  if (has_unified_hunk) {
    return ParseUnifiedDiff(raw_lines);
  }

  const bool has_numbered_lines = std::any_of(
      raw_lines.begin(), raw_lines.end(), [](const std::string& line) {
        return ParseNumberedDiffLine(line).has_value();
      });
  if (has_numbered_lines) {
    ParsedDiff parsed;
    parsed.structured = true;
    for (const std::string& line : raw_lines) {
      if (auto nl = ParseNumberedDiffLine(line); nl.has_value()) {
        if (!parsed.first_changed_line.has_value() &&
            (nl->kind == ParsedDiffLine::Kind::kRemoved ||
             nl->kind == ParsedDiffLine::Kind::kAdded) &&
            nl->line_num > 0) {
          parsed.first_changed_line = nl->line_num;
        }
        parsed.lines.push_back(std::move(*nl));
      } else {
        const std::string_view trimmed = TrimAscii(line);
        parsed.lines.push_back(ParsedDiffLine{
            .kind = ParsedDiffLine::Kind::kMeta,
            .line_num = 0,
            .content =
                trimmed == "..." ? std::string{"..."} : ReplaceTabs(line),
        });
      }
    }
    return parsed;
  }

  ParsedDiff fallback;
  fallback.structured = false;
  for (std::string& line : raw_lines) {
    ParsedDiffLine::Kind kind = ParsedDiffLine::Kind::kContext;
    if (line.starts_with('+')) {
      kind = ParsedDiffLine::Kind::kAdded;
    } else if (line.starts_with('-')) {
      kind = ParsedDiffLine::Kind::kRemoved;
    }
    fallback.lines.push_back(ParsedDiffLine{
        .kind = kind,
        .line_num = 0,
        .content = ReplaceTabs(line),
    });
  }
  return fallback;
}

std::size_t DecimalDigits(std::size_t value) noexcept {
  std::size_t digits = 1;
  while (value >= 10) {
    value /= 10;
    ++digits;
  }
  return digits;
}

std::string FormatLineNum(std::size_t line_num, std::size_t num_width) {
  if (line_num == 0) {
    return std::string(num_width, ' ');
  }
  std::string s = std::to_string(line_num);
  if (s.size() < num_width) {
    s.insert(0, num_width - s.size(), ' ');
  }
  return s;
}

void AppendDiffRun(std::vector<std::string>& rendered,
                   const std::vector<ParsedDiffLine>& lines,
                   std::size_t rem_start, std::size_t rem_end,
                   std::size_t add_start, std::size_t add_end,
                   std::size_t num_width, const Theme& theme) {
  const std::size_t rem_count = rem_end - rem_start;
  const std::size_t add_count = add_end - add_start;
  if (rem_count > 0 && rem_count == add_count &&
      rem_count <= kMaxPairedIntraLineDiffRun) {
    std::vector<std::string> added_out;
    added_out.reserve(add_count);
    for (std::size_t k = 0; k < rem_count; ++k) {
      const ParsedDiffLine& rem = lines[rem_start + k];
      const ParsedDiffLine& add = lines[add_start + k];
      const IntraLineResult intra =
          RenderIntraLineDiff(rem.content, add.content, theme);
      rendered.push_back(theme.Fg(
          ThemeToken::kToolDiffRemoved,
          "-" + FormatLineNum(rem.line_num, num_width) + " " + intra.removed));
      added_out.push_back(theme.Fg(
          ThemeToken::kToolDiffAdded,
          "+" + FormatLineNum(add.line_num, num_width) + " " + intra.added));
    }
    rendered.insert(rendered.end(), std::make_move_iterator(added_out.begin()),
                    std::make_move_iterator(added_out.end()));
    return;
  }
  for (std::size_t k = rem_start; k < rem_end; ++k) {
    const ParsedDiffLine& rem = lines[k];
    rendered.push_back(theme.Fg(
        ThemeToken::kToolDiffRemoved,
        "-" + FormatLineNum(rem.line_num, num_width) + " " + rem.content));
  }
  for (std::size_t k = add_start; k < add_end; ++k) {
    const ParsedDiffLine& add = lines[k];
    rendered.push_back(theme.Fg(
        ThemeToken::kToolDiffAdded,
        "+" + FormatLineNum(add.line_num, num_width) + " " + add.content));
  }
}

std::vector<std::string> RenderParsedDiff(const ParsedDiff& parsed,
                                          const Theme& theme) {
  std::vector<std::string> rendered;
  if (parsed.lines.empty()) {
    return rendered;
  }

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
  for (const ParsedDiffLine& line : parsed.lines) {
    max_num = std::max(max_num, line.line_num);
  }
  const std::size_t num_width = DecimalDigits(max_num);

  std::size_t i = 0;
  while (i < parsed.lines.size()) {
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
      AppendDiffRun(rendered, parsed.lines, rem_start, rem_end, add_start, i,
                    num_width, theme);
      continue;
    }
    if (cur.kind == ParsedDiffLine::Kind::kAdded) {
      rendered.push_back(theme.Fg(
          ThemeToken::kToolDiffAdded,
          "+" + FormatLineNum(cur.line_num, num_width) + " " + cur.content));
    } else if (cur.kind == ParsedDiffLine::Kind::kContext) {
      rendered.push_back(theme.Fg(
          ThemeToken::kToolDiffContext,
          " " + FormatLineNum(cur.line_num, num_width) + " " + cur.content));
    } else {
      const std::string text =
          cur.content == "..." ? (" " + std::string(num_width, ' ') + " ...")
                               : cur.content;
      rendered.push_back(theme.Fg(ThemeToken::kToolDiffContext, text));
    }
    ++i;
  }
  return rendered;
}

// ---- Per-tool renderers ----------------------------------------------------

std::string FormatReadRangeSuffix(const std::optional<std::int64_t>& offset,
                                  const std::optional<std::int64_t>& limit) {
  const bool has_offset = offset.has_value() && *offset != 0;
  const bool has_limit = limit.has_value() && *limit > 0;
  if (!has_offset && !has_limit) {
    return {};
  }
  if (limit.has_value() && *limit < 0) {
    return {};
  }
  const std::int64_t start = has_offset ? *offset : 1;
  if (start < 0) {
    if (!has_limit || *limit == 1) {
      return ":" + std::to_string(start);
    }
    const std::uint64_t mag =
        std::uint64_t{0} - static_cast<std::uint64_t>(start);
    const auto lim = static_cast<std::uint64_t>(*limit);
    const std::int64_t end =
        (lim >= mag) ? -1 : (start + static_cast<std::int64_t>(lim - 1U));
    if (end == start) {
      return ":" + std::to_string(start);
    }
    return ":" + std::to_string(start) + ".." + std::to_string(end);
  }
  std::string out = ":" + std::to_string(start);
  if (!has_limit) {
    return out;
  }
  if (*limit - 1 > std::numeric_limits<std::int64_t>::max() - start) {
    return out;
  }
  const std::int64_t end = start + (*limit - 1);
  return out + "-" + std::to_string(end);
}

std::string FormatReadLineRange(const JsonObject& args) {
  return FormatReadRangeSuffix(GetIntArg(args, "offset"),
                               GetIntArg(args, "limit"));
}

std::vector<std::string> RenderReadCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        const CardRenderCtx& ctx) {
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::string range =
      args.has_value() ? FormatReadLineRange(*args) : std::string{};
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("read")) + " " +
      FormatToolPath(path, ctx.theme);
  if (!range.empty()) {
    header += ctx.theme.Fg(ThemeToken::kWarning, range);
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kReadPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderEditCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        const CardRenderCtx& ctx) {
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;

  ParsedDiff parsed;
  if (input.state != ToolCardState::kError) {
    std::string diff_source;
    std::optional<std::int64_t> details_first_line;
    if (const auto details = ParseJsonObject(input.details_json);
        details.has_value()) {
      if (auto d = GetStringArg(*details, "diff");
          d.has_value() && !d->empty()) {
        diff_source = std::move(*d);
      }
      details_first_line = GetIntArg(*details, "first_changed_line");
    }
    if (diff_source.empty() && !input.content.empty()) {
      diff_source = std::string{input.content};
    }
    if (!diff_source.empty()) {
      parsed = ParseDiffContent(diff_source);
    }
    if (!parsed.first_changed_line.has_value() &&
        details_first_line.has_value() && *details_first_line > 0) {
      parsed.first_changed_line = static_cast<std::size_t>(*details_first_line);
    }
  }

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("edit")) + " " +
      FormatToolPath(path, ctx.theme);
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

  const std::vector<std::string> diff_lines =
      RenderParsedDiff(parsed, ctx.theme);
  AppendPreviewLines(out, diff_lines, kEditPreviewLines, std::nullopt, ctx);
  return out;
}

std::vector<std::string> RenderWriteCard(const ToolCardInput& input,
                                         const std::optional<JsonObject>& args,
                                         const CardRenderCtx& ctx) {
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::optional<std::string> arg_content =
      args.has_value() ? GetStringArg(*args, "content") : std::nullopt;

  const std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("write")) + " " +
      FormatToolPath(path, ctx.theme);
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);

  std::vector<std::string> preview;
  if (arg_content.has_value() && !arg_content->empty()) {
    preview = PrepareOutputLines(*arg_content);
  } else if (input.state != ToolCardState::kError && !input.content.empty()) {
    preview = PrepareOutputLines(input.content);
  }
  AppendPreviewLines(out, preview, kWritePreviewLines, ThemeToken::kToolOutput,
                     ctx);

  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, ctx);
  }
  return out;
}

std::string_view PeekFirstLine(std::string_view text) noexcept {
  const std::size_t nl = text.find('\n');
  return nl == std::string_view::npos ? text : text.substr(0, nl);
}

void EraseFirstLine(std::string& text) {
  const std::size_t nl = text.find('\n');
  if (nl == std::string_view::npos) {
    text.clear();
  } else {
    text.erase(0, nl + 1);
  }
}

// Strips PromptRun's leading `"Error[...]: <msg>\n"` line (when present) and
// returns the embedded error message if any.
std::optional<std::string> StripPromptRunErrorPrefix(
    std::string& sanitized_text) {
  if (!sanitized_text.starts_with("Error[")) {
    return std::nullopt;
  }
  const std::string_view first_line = PeekFirstLine(sanitized_text);
  const std::size_t marker = first_line.find("]: ");
  if (marker == std::string_view::npos) {
    return std::nullopt;
  }
  std::string msg{first_line.substr(marker + 3)};
  EraseFirstLine(sanitized_text);
  return msg;
}

std::optional<detail::BashCardDetails> ParseBashCardDetails(
    std::string_view details_json) {
  if (details_json.empty()) {
    return std::nullopt;
  }
  detail::BashCardDetails parsed{};
  const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
      parsed, details_json);
  if (ec) {
    return std::nullopt;
  }
  return parsed;
}

std::string FormatBashTimeoutSec(std::uint64_t ms) {
  if (ms % 1000U == 0U) {
    return std::to_string(ms / 1000U) + "s";
  }
  return std::format("{:.3g}s", static_cast<double>(ms) / 1000.0);
}

void StripMatchingTrailingBashStatus(
    std::vector<std::string>& raw_lines,
    const std::optional<detail::BashCardDetails>& details) {
  if (raw_lines.empty() || !details.has_value() ||
      !details->execution_stop.has_value()) {
    return;
  }
  const std::string_view stop = *details->execution_stop;
  const std::string_view last = raw_lines.back();
  if ((stop == "exited" || stop == "orphaned_pipe") &&
      details->exit_code.has_value() && *details->exit_code != 0) {
    if (last ==
        "Command exited with code " + std::to_string(*details->exit_code)) {
      raw_lines.pop_back();
    }
  } else if (stop == "signaled") {
    if (last.starts_with("Command terminated by signal ")) {
      raw_lines.pop_back();
    }
  } else if (stop == "timed_out") {
    if (last.starts_with("Command timed out after ")) {
      raw_lines.pop_back();
    }
  } else if (stop == "aborted") {
    if (last == "Command aborted") {
      raw_lines.pop_back();
    }
  }
}

std::string FormatBashErrorStatus(
    const ToolCardInput& input,
    const std::optional<detail::BashCardDetails>& details,
    const std::optional<std::string>& normalized_error) {
  if (details.has_value() && details->execution_stop.has_value()) {
    const std::string_view stop = *details->execution_stop;
    if (stop == "exited" && details->exit_code.has_value() &&
        *details->exit_code != 0) {
      return "(exit " + std::to_string(*details->exit_code) + ")";
    }
    if (stop == "orphaned_pipe" && details->exit_code.has_value() &&
        *details->exit_code != 0) {
      return "(exit " + std::to_string(*details->exit_code) +
             ", orphaned processes killed)";
    }
    if (stop == "signaled") {
      const std::string sig_name =
          details->signal_name.has_value() && !details->signal_name->empty()
              ? SanitizeUntrustedOneLine(*details->signal_name)
              : (details->signal.has_value()
                     ? "SIG" + std::to_string(*details->signal)
                     : std::string{"signal"});
      if (details->signal.has_value()) {
        return "(signal " + sig_name + ", " +
               std::to_string(128 + *details->signal) + ")";
      }
      return "(signal " + sig_name + ")";
    }
    if (stop == "timed_out") {
      if (details->foreground_timeout_ms.has_value() &&
          *details->foreground_timeout_ms > 0U) {
        return "(timed out after " +
               FormatBashTimeoutSec(*details->foreground_timeout_ms) + ")";
      }
      return "(timed out)";
    }
    if (stop == "aborted") {
      return "(aborted)";
    }
  }
  const std::string effective_err =
      !input.error_message.empty()
          ? SanitizeUntrustedOutput(input.error_message)
          : normalized_error.value_or(std::string{});
  if (!effective_err.empty()) {
    return effective_err;
  }
  return "(failed)";
}

std::vector<std::string> RenderBashCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        const CardRenderCtx& ctx) {
  const std::optional<std::string> command =
      args.has_value() ? GetStringArg(*args, "command") : std::nullopt;
  const std::optional<double> timeout =
      args.has_value() ? GetDoubleArg(*args, "timeout") : std::nullopt;
  const std::optional<detail::BashCardDetails> details =
      ParseBashCardDetails(input.details_json);

  std::string display_cmd;
  if (command.has_value() && !command->empty()) {
    display_cmd = pike::tools::StripLeadingWorkspaceCdForDisplay(
        *command, ctx.workspace_root);
  }
  std::string header =
      !display_cmd.empty()
          ? ctx.theme.Fg(
                ThemeToken::kToolTitle,
                ctx.theme.Bold("$ " + SanitizeUntrustedOneLine(display_cmd)))
          : ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("$ ")) +
                ctx.theme.Fg(ThemeToken::kToolOutput, "...");
  if (timeout.has_value() && *timeout > 0.0) {
    header += ctx.theme.Fg(ThemeToken::kMuted,
                           std::format(" (timeout {:g}s)", *timeout));
  }
  if (details.has_value() && details->execution_stop.has_value() &&
      *details->execution_stop == "detached" && details->job_id.has_value() &&
      !details->job_id->empty()) {
    header += ctx.theme.Fg(
        ThemeToken::kMuted,
        " (bg: " + SanitizeUntrustedOneLine(*details->job_id) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);

  std::string body_text = ReplaceTabs(SanitizeUntrustedOutput(input.content));
  std::optional<std::string> normalized_error;
  if (input.state == ToolCardState::kError) {
    normalized_error = StripPromptRunErrorPrefix(body_text);
  }
  std::vector<std::string> raw_lines = SplitLines(body_text);
  TrimTrailingEmptyLines(raw_lines);
  if (input.state == ToolCardState::kError) {
    StripMatchingTrailingBashStatus(raw_lines, details);
    TrimTrailingEmptyLines(raw_lines);
  }

  if (!raw_lines.empty()) {
    std::vector<std::string> visual_lines;
    visual_lines.reserve(raw_lines.size());
    for (const std::string& raw : raw_lines) {
      std::vector<std::string> wrapped =
          WrapAnsiText(raw.empty() ? std::string{}
                                   : ctx.theme.Fg(ThemeToken::kToolOutput, raw),
                       ctx.content_w);
      visual_lines.insert(visual_lines.end(),
                          std::make_move_iterator(wrapped.begin()),
                          std::make_move_iterator(wrapped.end()));
    }

    out.emplace_back();
    if (!ctx.expanded && visual_lines.size() > kBashPreviewLines) {
      const std::size_t hidden = visual_lines.size() - kBashPreviewLines;
      out.push_back(TruncateToWidth(
          FormatExpandHint(hidden, "earlier lines", ctx.theme), ctx.content_w));
      for (std::size_t i = hidden; i < visual_lines.size(); ++i) {
        out.push_back(std::move(visual_lines[i]));
      }
    } else {
      for (std::string& vline : visual_lines) {
        out.push_back(std::move(vline));
      }
    }
  }

  const bool failed_from_details =
      details.has_value() && details->execution_stop.has_value() &&
      ((*details->execution_stop == "exited" &&
        details->exit_code.has_value() && *details->exit_code != 0) ||
       (*details->execution_stop == "orphaned_pipe" &&
        details->exit_code.has_value() && *details->exit_code != 0) ||
       *details->execution_stop == "signaled" ||
       *details->execution_stop == "timed_out" ||
       *details->execution_stop == "aborted" ||
       *details->execution_stop == "spawn_failed");
  if (input.state == ToolCardState::kError || failed_from_details) {
    const std::string status =
        FormatBashErrorStatus(input, details, normalized_error);
    out.emplace_back();
    AppendWrapped(out, ctx.theme.Fg(ThemeToken::kError, status), ctx.content_w);
  }
  return out;
}

std::vector<std::string> RenderGrepCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        const CardRenderCtx& ctx) {
  const std::optional<std::string> pattern =
      args.has_value() ? GetStringArg(*args, "pattern") : std::nullopt;
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::optional<std::string> glob =
      args.has_value() ? GetStringArg(*args, "glob") : std::nullopt;
  const std::optional<std::int64_t> limit =
      args.has_value() ? GetIntArg(*args, "limit") : std::nullopt;

  const std::string safe_pattern =
      pattern.has_value() ? SanitizeUntrustedOneLine(*pattern) : std::string{};
  const std::string safe_path = FormatSafePath(path, ".");

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("grep")) + " " +
      ctx.theme.Fg(ThemeToken::kAccent, "/" + safe_pattern + "/") +
      ctx.theme.Fg(ThemeToken::kToolOutput, " in " + safe_path);
  if (glob.has_value() && !glob->empty()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (" + SanitizeUntrustedOneLine(*glob) + ")");
  }
  if (limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " limit " + std::to_string(*limit));
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kGrepPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderFindCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        const CardRenderCtx& ctx) {
  const std::optional<std::string> pattern =
      args.has_value() ? GetStringArg(*args, "pattern") : std::nullopt;
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::optional<std::int64_t> limit =
      args.has_value() ? GetIntArg(*args, "limit") : std::nullopt;

  const std::string safe_pattern =
      pattern.has_value() ? SanitizeUntrustedOneLine(*pattern) : std::string{};
  const std::string safe_path = FormatSafePath(path, ".");

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("find")) + " " +
      ctx.theme.Fg(ThemeToken::kAccent, safe_pattern) +
      ctx.theme.Fg(ThemeToken::kToolOutput, " in " + safe_path);
  if (limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (limit " + std::to_string(*limit) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kFindPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderLsCard(const ToolCardInput& input,
                                      const std::optional<JsonObject>& args,
                                      const CardRenderCtx& ctx) {
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::optional<std::int64_t> limit =
      args.has_value() ? GetIntArg(*args, "limit") : std::nullopt;

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("ls")) + " " +
      FormatToolPath(path, ctx.theme, ".");
  if (limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (limit " + std::to_string(*limit) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kLsPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderToolSearchCard(
    const ToolCardInput& input, const std::optional<JsonObject>& args,
    const CardRenderCtx& ctx) {
  const std::optional<std::string> query =
      args.has_value() ? GetStringArg(*args, "query") : std::nullopt;
  const std::optional<std::int64_t> limit =
      args.has_value() ? GetIntArg(*args, "limit") : std::nullopt;

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("tool_search"));
  if (query.has_value() && !query->empty()) {
    header += " " + ctx.theme.Fg(ThemeToken::kAccent,
                                 SanitizeUntrustedOneLine(*query));
  }
  if (limit.has_value()) {
    header += ctx.theme.Fg(ThemeToken::kToolOutput,
                           " (limit " + std::to_string(*limit) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kToolSearchPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderGenericToolCard(
    const ToolCardInput& input, const std::optional<JsonObject>& args,
    const CardRenderCtx& ctx) {
  const std::string safe_name = SanitizeUntrustedOneLine(input.tool_name);
  std::string header = ctx.theme.Fg(
      ThemeToken::kToolTitle,
      ctx.theme.Bold(safe_name.empty() ? std::string{"tool"} : safe_name));

  std::vector<std::string> out;
  if (args.has_value() && !args->empty()) {
    if (!ctx.expanded) {
      std::string pairs;
      for (const auto& [k, v] : *args) {
        if (!pairs.empty()) {
          pairs.push_back(' ');
        }
        pairs +=
            SanitizeUntrustedOneLine(k) + "=" + SanitizeUntrustedOneLine(v.str);
      }
      header +=
          " " + ctx.theme.Fg(ThemeToken::kMuted,
                             TruncateToWidth(pairs, kCollapsedArgsMaxChars));
      AppendWrapped(out, header, ctx.content_w);
    } else {
      AppendWrapped(out, header, ctx.content_w);
      for (const auto& [k, v] : *args) {
        const std::string safe_key = SanitizeUntrustedOneLine(k);
        std::string decoded_str;
        std::string val_text =
            !glz::read_json(decoded_str, v.str)
                ? ReplaceTabs(SanitizeUntrustedOutput(decoded_str))
                : ReplaceTabs(SanitizeUntrustedOutput(v.str));
        std::vector<std::string> val_lines = SplitLines(val_text);
        TrimTrailingEmptyLines(val_lines);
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
        const std::vector<std::string> arg_lines =
            PrepareOutputLines(trimmed_args);
        AppendWrappedLines(out, arg_lines, ThemeToken::kMuted, ctx);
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

std::string FormatReadRangeFromArgsJson(std::string_view arguments_json) {
  const std::optional<JsonObject> parsed = ParseJsonObject(arguments_json);
  if (!parsed.has_value()) {
    return {};
  }
  return FormatReadLineRange(*parsed);
}

std::vector<std::string> RenderToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options) {
  if (width < 1) {
    width = 1;
  }
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const std::optional<JsonObject> args = ParseJsonObject(input.arguments_json);
  const CardRenderCtx ctx{
      .content_w = layout.content_w,
      .theme = theme,
      .expanded = options.expanded,
      .workspace_root = options.workspace_root,
  };

  std::vector<std::string> content_lines;
  if (input.tool_name == "read") {
    content_lines = RenderReadCard(input, args, ctx);
  } else if (input.tool_name == "edit") {
    content_lines = RenderEditCard(input, args, ctx);
  } else if (input.tool_name == "write") {
    content_lines = RenderWriteCard(input, args, ctx);
  } else if (input.tool_name == "bash") {
    content_lines = RenderBashCard(input, args, ctx);
  } else if (input.tool_name == "grep") {
    content_lines = RenderGrepCard(input, args, ctx);
  } else if (input.tool_name == "find") {
    content_lines = RenderFindCard(input, args, ctx);
  } else if (input.tool_name == "ls") {
    content_lines = RenderLsCard(input, args, ctx);
  } else if (input.tool_name == "tool_search") {
    content_lines = RenderToolSearchCard(input, args, ctx);
  } else {
    content_lines = RenderGenericToolCard(input, args, ctx);
  }

  return RenderBoxedLines(content_lines, width, layout.pad,
                          BackgroundTokenForState(input.state),
                          theme.FgSgr(ThemeToken::kToolOutput), theme);
}

}  // namespace pike::tui
