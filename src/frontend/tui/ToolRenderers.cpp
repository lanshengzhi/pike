#include "ToolRenderers.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"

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

namespace {

constexpr std::size_t kReadPreviewLines = 10;
constexpr std::size_t kWritePreviewLines = 10;
constexpr std::size_t kEditPreviewLines = 15;
constexpr std::size_t kBashPreviewLines = 20;
constexpr std::size_t kGrepPreviewLines = 15;
constexpr std::size_t kFindPreviewLines = 15;
constexpr std::size_t kLsPreviewLines = 15;
constexpr std::size_t kCodemodePreviewLines = 10;
constexpr std::size_t kToolSearchPreviewLines = 10;
constexpr std::size_t kFallbackPreviewLines = 10;
constexpr int kCollapsedArgsMaxChars = 100;
constexpr std::size_t kMaxPairedIntraLineDiffRun = 16;
constexpr std::size_t kMaxLcsDpCells = 4096;

using JsonObject = std::map<std::string, glz::raw_json, std::less<>>;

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

void TrimTrailingEmptyLines(std::vector<std::string>& lines) {
  while (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }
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

std::optional<std::int64_t> ParseInt64(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  std::int64_t value = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::size_t> ParseSize(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  std::size_t value = 0;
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
    return ParseInt64(TrimAscii(str_val));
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

std::string FormatToolPath(const std::optional<std::string>& raw_path,
                           const Theme& theme,
                           std::string_view empty_fallback = {}) {
  if (raw_path.has_value() && !raw_path->empty()) {
    const std::string safe =
        ShortenHomePath(SanitizeUntrustedOneLine(*raw_path));
    return theme.Fg(ThemeToken::kAccent, safe);
  }
  if (!empty_fallback.empty()) {
    return theme.Fg(ThemeToken::kAccent, empty_fallback);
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
                        int content_w, const Theme& theme) {
  for (const std::string& line : lines) {
    AppendWrapped(out, line.empty() ? std::string{} : theme.Fg(token, line),
                  content_w);
  }
}

void AppendPreviewLines(std::vector<std::string>& out,
                        const std::vector<std::string>& lines,
                        std::size_t preview_limit, bool expanded,
                        ThemeToken token, int content_w, const Theme& theme) {
  if (lines.empty()) {
    return;
  }
  out.emplace_back();
  const std::size_t shown =
      expanded ? lines.size() : std::min(lines.size(), preview_limit);
  for (std::size_t i = 0; i < shown; ++i) {
    AppendWrapped(out,
                  lines[i].empty() ? std::string{} : theme.Fg(token, lines[i]),
                  content_w);
  }
  if (!expanded && lines.size() > preview_limit) {
    AppendWrapped(
        out,
        FormatExpandHint(lines.size() - preview_limit, "more lines", theme),
        content_w);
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
                     int content_w, const Theme& theme) {
  const std::string_view raw =
      !input.content.empty() ? input.content : input.error_message;
  const std::vector<std::string> lines = PrepareOutputLines(raw);
  if (lines.empty()) {
    return;
  }
  out.emplace_back();
  AppendWrappedLines(out, lines, ThemeToken::kError, content_w, theme);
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

  const std::size_t mid_old_begin = prefix_count;
  const std::size_t mid_old_len =
      old_tokens.size() - prefix_count - suffix_count;
  const std::size_t mid_new_begin = prefix_count;
  const std::size_t mid_new_len =
      new_tokens.size() - prefix_count - suffix_count;

  struct DiffOp {
    enum class Kind : std::uint8_t { kEqual = 0, kRemoved, kAdded };
    Kind kind{Kind::kEqual};
    std::string_view token{};
  };
  std::vector<DiffOp> ops;

  if (mid_old_len > 0 && mid_new_len > 0 &&
      mid_old_len <= kMaxLcsDpCells / mid_new_len) {
    const std::size_t cols = mid_new_len + 1;
    std::vector<std::uint16_t> dp((mid_old_len + 1) * cols, 0);
    for (std::size_t i = mid_old_len; i > 0; --i) {
      for (std::size_t j = mid_new_len; j > 0; --j) {
        if (old_tokens[mid_old_begin + i - 1] ==
            new_tokens[mid_new_begin + j - 1]) {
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
    while (i < mid_old_len && j < mid_new_len) {
      if (old_tokens[mid_old_begin + i] == new_tokens[mid_new_begin + j]) {
        ops.push_back(
            DiffOp{DiffOp::Kind::kEqual, old_tokens[mid_old_begin + i]});
        ++i;
        ++j;
      } else if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
        ops.push_back(
            DiffOp{DiffOp::Kind::kRemoved, old_tokens[mid_old_begin + i]});
        ++i;
      } else {
        ops.push_back(
            DiffOp{DiffOp::Kind::kAdded, new_tokens[mid_new_begin + j]});
        ++j;
      }
    }
    while (i < mid_old_len) {
      ops.push_back(
          DiffOp{DiffOp::Kind::kRemoved, old_tokens[mid_old_begin + i++]});
    }
    while (j < mid_new_len) {
      ops.push_back(
          DiffOp{DiffOp::Kind::kAdded, new_tokens[mid_new_begin + j++]});
    }
  } else {
    for (std::size_t i = 0; i < mid_old_len; ++i) {
      ops.push_back(
          DiffOp{DiffOp::Kind::kRemoved, old_tokens[mid_old_begin + i]});
    }
    for (std::size_t j = 0; j < mid_new_len; ++j) {
      ops.push_back(
          DiffOp{DiffOp::Kind::kAdded, new_tokens[mid_new_begin + j]});
    }
  }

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

struct ParsedDiffLine {
  enum class Kind : std::uint8_t { kContext = 0, kRemoved, kAdded, kMeta };
  Kind kind{Kind::kContext};
  std::size_t line_num{0};
  std::string content{};
};

struct UnifiedHunkHeader {
  std::size_t old_start{0};
  std::size_t new_start{0};
};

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
  const std::string_view old_part = header.substr(0, plus);
  const std::string_view new_part = header.substr(plus + 2);
  const std::size_t old_comma = old_part.find(',');
  const std::size_t new_comma = new_part.find(',');
  const auto old_s = ParseSize(old_part.substr(0, old_comma));
  const auto new_s = ParseSize(new_part.substr(0, new_comma));
  if (!old_s.has_value() || !new_s.has_value()) {
    return std::nullopt;
  }
  return UnifiedHunkHeader{.old_start = *old_s, .new_start = *new_s};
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
  const auto num = ParseSize(line.substr(num_start, pos - num_start));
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

ParsedDiff ParseUnifiedDiff(const std::vector<std::string>& raw_lines) {
  ParsedDiff parsed;
  parsed.structured = true;
  bool in_hunk = false;
  bool saw_hunk = false;
  std::size_t old_line = 0;
  std::size_t new_line = 0;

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
      continue;
    }
    if (!in_hunk) {
      continue;
    }
    if (line.starts_with("--- ") || line.starts_with("+++ ")) {
      in_hunk = false;
      continue;
    }
    if (line.starts_with("\\ No newline")) {
      parsed.lines.push_back(ParsedDiffLine{
          .kind = ParsedDiffLine::Kind::kMeta,
          .line_num = 0,
          .content = line,
      });
      continue;
    }
    if (line.starts_with("... [diff truncated")) {
      parsed.lines.push_back(ParsedDiffLine{
          .kind = ParsedDiffLine::Kind::kMeta,
          .line_num = 0,
          .content = line,
      });
      continue;
    }
    if (line.empty()) {
      continue;
    }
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
    } else if (prefix == '-') {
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
    } else if (prefix == '+') {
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
    } else {
      parsed.lines.push_back(ParsedDiffLine{
          .kind = ParsedDiffLine::Kind::kMeta,
          .line_num = 0,
          .content = ReplaceTabs(line),
      });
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
      const std::size_t add_end = i;

      const std::size_t rem_count = rem_end - rem_start;
      const std::size_t add_count = add_end - add_start;
      if (rem_count > 0 && rem_count == add_count &&
          rem_count <= kMaxPairedIntraLineDiffRun) {
        std::vector<std::string> added_out;
        added_out.reserve(add_count);
        for (std::size_t k = 0; k < rem_count; ++k) {
          const ParsedDiffLine& rem = parsed.lines[rem_start + k];
          const ParsedDiffLine& add = parsed.lines[add_start + k];
          const IntraLineResult intra =
              RenderIntraLineDiff(rem.content, add.content, theme);
          rendered.push_back(
              theme.Fg(ThemeToken::kToolDiffRemoved,
                       "-" + FormatLineNum(rem.line_num, num_width) + " " +
                           intra.removed));
          added_out.push_back(
              theme.Fg(ThemeToken::kToolDiffAdded,
                       "+" + FormatLineNum(add.line_num, num_width) + " " +
                           intra.added));
        }
        for (std::string& a : added_out) {
          rendered.push_back(std::move(a));
        }
      } else {
        for (std::size_t k = rem_start; k < rem_end; ++k) {
          const ParsedDiffLine& rem = parsed.lines[k];
          rendered.push_back(
              theme.Fg(ThemeToken::kToolDiffRemoved,
                       "-" + FormatLineNum(rem.line_num, num_width) + " " +
                           rem.content));
        }
        for (std::size_t k = add_start; k < add_end; ++k) {
          const ParsedDiffLine& add = parsed.lines[k];
          rendered.push_back(
              theme.Fg(ThemeToken::kToolDiffAdded,
                       "+" + FormatLineNum(add.line_num, num_width) + " " +
                           add.content));
        }
      }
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

std::string FormatReadLineRange(const JsonObject& args) {
  const std::optional<std::int64_t> offset = GetIntArg(args, "offset");
  const std::optional<std::int64_t> limit = GetIntArg(args, "limit");
  if (!offset.has_value() && !limit.has_value()) {
    return {};
  }
  const std::int64_t start = offset.value_or(1);
  if (start < 1) {
    return {};
  }
  if (!limit.has_value()) {
    return ":" + std::to_string(start);
  }
  if (*limit < 1) {
    return {};
  }
  if (*limit - 1 > std::numeric_limits<std::int64_t>::max() - start) {
    return ":" + std::to_string(start);
  }
  const std::int64_t end = start + (*limit - 1);
  return ":" + std::to_string(start) + "-" + std::to_string(end);
}

std::vector<std::string> RenderReadCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        int content_w, const Theme& theme,
                                        bool expanded) {
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::string range =
      args.has_value() ? FormatReadLineRange(*args) : std::string{};
  std::string header = theme.Fg(ThemeToken::kToolTitle, theme.Bold("read")) +
                       " " + FormatToolPath(path, theme);
  if (!range.empty()) {
    header += theme.Fg(ThemeToken::kWarning, range);
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  } else {
    const std::vector<std::string> lines = PrepareOutputLines(input.content);
    AppendPreviewLines(out, lines, kReadPreviewLines, expanded,
                       ThemeToken::kToolOutput, content_w, theme);
  }
  return out;
}

std::vector<std::string> RenderEditCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        int content_w, const Theme& theme,
                                        bool expanded) {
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
      details_first_line = GetIntArg(*details, "firstChangedLine");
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

  std::string header = theme.Fg(ThemeToken::kToolTitle, theme.Bold("edit")) +
                       " " + FormatToolPath(path, theme);
  if (parsed.first_changed_line.has_value()) {
    header += theme.Fg(ThemeToken::kWarning,
                       ":" + std::to_string(*parsed.first_changed_line));
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
    return out;
  }

  const std::vector<std::string> diff_lines = RenderParsedDiff(parsed, theme);
  if (!diff_lines.empty()) {
    out.emplace_back();
    const std::size_t shown =
        expanded ? diff_lines.size()
                 : std::min(diff_lines.size(), kEditPreviewLines);
    for (std::size_t i = 0; i < shown; ++i) {
      AppendWrapped(out, diff_lines[i], content_w);
    }
    if (!expanded && diff_lines.size() > kEditPreviewLines) {
      AppendWrapped(out,
                    FormatExpandHint(diff_lines.size() - kEditPreviewLines,
                                     "more lines", theme),
                    content_w);
    }
  }
  return out;
}

std::vector<std::string> RenderWriteCard(const ToolCardInput& input,
                                         const std::optional<JsonObject>& args,
                                         int content_w, const Theme& theme,
                                         bool expanded) {
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::optional<std::string> arg_content =
      args.has_value() ? GetStringArg(*args, "content") : std::nullopt;

  const std::string header =
      theme.Fg(ThemeToken::kToolTitle, theme.Bold("write")) + " " +
      FormatToolPath(path, theme);
  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);

  std::vector<std::string> preview;
  if (arg_content.has_value() && !arg_content->empty()) {
    preview = PrepareOutputLines(*arg_content);
  } else if (input.state != ToolCardState::kError && !input.content.empty()) {
    preview = PrepareOutputLines(input.content);
  }
  AppendPreviewLines(out, preview, kWritePreviewLines, expanded,
                     ThemeToken::kToolOutput, content_w, theme);

  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  }
  return out;
}

std::optional<int> StripBashExitCodePrefix(std::string& sanitized_text) {
  constexpr std::string_view kPrefix = "exit_code=";
  if (!sanitized_text.starts_with(kPrefix)) {
    return std::nullopt;
  }
  const std::size_t nl = sanitized_text.find('\n');
  const std::string_view first_line =
      nl == std::string_view::npos
          ? std::string_view{sanitized_text}
          : std::string_view{sanitized_text}.substr(0, nl);
  const std::optional<std::int64_t> parsed =
      ParseInt64(first_line.substr(kPrefix.size()));
  if (!parsed.has_value() || *parsed < std::numeric_limits<int>::min() ||
      *parsed > std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  if (nl == std::string_view::npos) {
    sanitized_text.clear();
  } else {
    sanitized_text.erase(0, nl + 1);
  }
  return static_cast<int>(*parsed);
}

std::vector<std::string> RenderBashCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        int content_w, const Theme& theme,
                                        bool expanded) {
  const std::optional<std::string> command =
      args.has_value() ? GetStringArg(*args, "command") : std::nullopt;
  const std::optional<double> timeout =
      args.has_value() ? GetDoubleArg(*args, "timeout") : std::nullopt;

  const std::string cmd_display =
      (command.has_value() && !command->empty())
          ? theme.Fg(ThemeToken::kToolTitle,
                     theme.Bold("$ " + SanitizeUntrustedOneLine(*command)))
          : theme.Fg(ThemeToken::kToolTitle, theme.Bold("$ ")) +
                theme.Fg(ThemeToken::kToolOutput, "...");
  std::string header = cmd_display;
  if (timeout.has_value() && *timeout > 0.0) {
    header +=
        theme.Fg(ThemeToken::kMuted, std::format(" (timeout {:g}s)", *timeout));
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);

  std::string body_text = ReplaceTabs(SanitizeUntrustedOutput(input.content));
  const std::optional<int> parsed_exit = StripBashExitCodePrefix(body_text);
  std::vector<std::string> raw_lines = SplitLines(body_text);
  TrimTrailingEmptyLines(raw_lines);

  if (!raw_lines.empty()) {
    std::vector<std::string> visual_lines;
    visual_lines.reserve(raw_lines.size());
    for (const std::string& raw : raw_lines) {
      std::vector<std::string> wrapped = WrapAnsiText(
          raw.empty() ? std::string{} : theme.Fg(ThemeToken::kToolOutput, raw),
          content_w);
      visual_lines.insert(visual_lines.end(),
                          std::make_move_iterator(wrapped.begin()),
                          std::make_move_iterator(wrapped.end()));
    }

    out.emplace_back();
    if (!expanded && visual_lines.size() > kBashPreviewLines) {
      const std::size_t hidden = visual_lines.size() - kBashPreviewLines;
      out.push_back(TruncateToWidth(
          FormatExpandHint(hidden, "earlier lines", theme), content_w));
      for (std::size_t i = hidden; i < visual_lines.size(); ++i) {
        out.push_back(std::move(visual_lines[i]));
      }
    } else {
      for (std::string& vline : visual_lines) {
        out.push_back(std::move(vline));
      }
    }
  }

  const bool failed = input.state == ToolCardState::kError ||
                      (parsed_exit.has_value() && *parsed_exit != 0);
  if (failed) {
    std::string status;
    if (parsed_exit.has_value() && *parsed_exit != 0 &&
        (input.error_message.empty() ||
         input.error_message.starts_with(
             "bash: command exited with exit_code="))) {
      status = "(exit " + std::to_string(*parsed_exit) + ")";
    } else if (!input.error_message.empty()) {
      status = SanitizeUntrustedOutput(input.error_message);
    } else {
      status = "(failed)";
    }
    out.emplace_back();
    AppendWrapped(out, theme.Fg(ThemeToken::kError, status), content_w);
  }
  return out;
}

std::vector<std::string> RenderGrepCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        int content_w, const Theme& theme,
                                        bool expanded) {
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
  const std::string safe_path =
      (path.has_value() && !path->empty())
          ? ShortenHomePath(SanitizeUntrustedOneLine(*path))
          : std::string{"."};

  std::string header = theme.Fg(ThemeToken::kToolTitle, theme.Bold("grep")) +
                       " " +
                       theme.Fg(ThemeToken::kAccent, "/" + safe_pattern + "/") +
                       theme.Fg(ThemeToken::kToolOutput, " in " + safe_path);
  if (glob.has_value() && !glob->empty()) {
    header += theme.Fg(ThemeToken::kToolOutput,
                       " (" + SanitizeUntrustedOneLine(*glob) + ")");
  }
  if (limit.has_value()) {
    header +=
        theme.Fg(ThemeToken::kToolOutput, " limit " + std::to_string(*limit));
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  } else {
    const std::vector<std::string> lines = PrepareOutputLines(input.content);
    AppendPreviewLines(out, lines, kGrepPreviewLines, expanded,
                       ThemeToken::kToolOutput, content_w, theme);
  }
  return out;
}

std::vector<std::string> RenderFindCard(const ToolCardInput& input,
                                        const std::optional<JsonObject>& args,
                                        int content_w, const Theme& theme,
                                        bool expanded) {
  const std::optional<std::string> pattern =
      args.has_value() ? GetStringArg(*args, "pattern") : std::nullopt;
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::optional<std::int64_t> limit =
      args.has_value() ? GetIntArg(*args, "limit") : std::nullopt;

  const std::string safe_pattern =
      pattern.has_value() ? SanitizeUntrustedOneLine(*pattern) : std::string{};
  const std::string safe_path =
      (path.has_value() && !path->empty())
          ? ShortenHomePath(SanitizeUntrustedOneLine(*path))
          : std::string{"."};

  std::string header = theme.Fg(ThemeToken::kToolTitle, theme.Bold("find")) +
                       " " + theme.Fg(ThemeToken::kAccent, safe_pattern) +
                       theme.Fg(ThemeToken::kToolOutput, " in " + safe_path);
  if (limit.has_value()) {
    header += theme.Fg(ThemeToken::kToolOutput,
                       " (limit " + std::to_string(*limit) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  } else {
    const std::vector<std::string> lines = PrepareOutputLines(input.content);
    AppendPreviewLines(out, lines, kFindPreviewLines, expanded,
                       ThemeToken::kToolOutput, content_w, theme);
  }
  return out;
}

std::vector<std::string> RenderLsCard(const ToolCardInput& input,
                                      const std::optional<JsonObject>& args,
                                      int content_w, const Theme& theme,
                                      bool expanded) {
  const std::optional<std::string> path =
      args.has_value() ? GetPathArg(*args) : std::nullopt;
  const std::optional<std::int64_t> limit =
      args.has_value() ? GetIntArg(*args, "limit") : std::nullopt;

  std::string header = theme.Fg(ThemeToken::kToolTitle, theme.Bold("ls")) +
                       " " + FormatToolPath(path, theme, ".");
  if (limit.has_value()) {
    header += theme.Fg(ThemeToken::kToolOutput,
                       " (limit " + std::to_string(*limit) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  } else {
    const std::vector<std::string> lines = PrepareOutputLines(input.content);
    AppendPreviewLines(out, lines, kLsPreviewLines, expanded,
                       ThemeToken::kToolOutput, content_w, theme);
  }
  return out;
}

std::vector<std::string> RenderCodemodeCard(
    const ToolCardInput& input, const std::optional<JsonObject>& args,
    int content_w, const Theme& theme, bool expanded) {
  const std::optional<std::string> code =
      args.has_value() ? GetStringArg(*args, "code") : std::nullopt;

  std::string header = theme.Fg(ThemeToken::kToolTitle, theme.Bold("codemode"));
  std::vector<std::string> code_lines;
  if (code.has_value() && !code->empty()) {
    code_lines = PrepareOutputLines(*code);
    if (!expanded && !code_lines.empty()) {
      std::string first_non_empty;
      for (const std::string& l : code_lines) {
        const std::string_view trimmed = TrimAscii(l);
        if (!trimmed.empty()) {
          first_non_empty = std::string{trimmed};
          break;
        }
      }
      if (!first_non_empty.empty()) {
        std::string preview = TruncateToWidth(first_non_empty, 80);
        if (code_lines.size() > 1) {
          preview += " (+" + std::to_string(code_lines.size() - 1) + " lines)";
        }
        header += " " + theme.Fg(ThemeToken::kMuted, preview);
      }
    }
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);
  if (expanded && !code_lines.empty()) {
    out.emplace_back();
    AppendWrappedLines(out, code_lines, ThemeToken::kMuted, content_w, theme);
  }
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  } else {
    const std::vector<std::string> lines = PrepareOutputLines(input.content);
    AppendPreviewLines(out, lines, kCodemodePreviewLines, expanded,
                       ThemeToken::kToolOutput, content_w, theme);
  }
  return out;
}

std::vector<std::string> RenderToolSearchCard(
    const ToolCardInput& input, const std::optional<JsonObject>& args,
    int content_w, const Theme& theme, bool expanded) {
  const std::optional<std::string> query =
      args.has_value() ? GetStringArg(*args, "query") : std::nullopt;
  const std::optional<std::int64_t> limit =
      args.has_value() ? GetIntArg(*args, "limit") : std::nullopt;

  std::string header =
      theme.Fg(ThemeToken::kToolTitle, theme.Bold("tool_search"));
  if (query.has_value() && !query->empty()) {
    header +=
        " " + theme.Fg(ThemeToken::kAccent, SanitizeUntrustedOneLine(*query));
  }
  if (limit.has_value()) {
    header += theme.Fg(ThemeToken::kToolOutput,
                       " (limit " + std::to_string(*limit) + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, content_w);
  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  } else {
    const std::vector<std::string> lines = PrepareOutputLines(input.content);
    AppendPreviewLines(out, lines, kToolSearchPreviewLines, expanded,
                       ThemeToken::kToolOutput, content_w, theme);
  }
  return out;
}

std::vector<std::string> RenderGenericToolCard(
    const ToolCardInput& input, const std::optional<JsonObject>& args,
    int content_w, const Theme& theme, bool expanded) {
  const std::string safe_name = SanitizeUntrustedOneLine(input.tool_name);
  std::string header =
      theme.Fg(ThemeToken::kToolTitle,
               theme.Bold(safe_name.empty() ? std::string{"tool"} : safe_name));

  std::vector<std::string> out;
  if (args.has_value() && !args->empty()) {
    if (!expanded) {
      std::string pairs;
      for (const auto& [k, v] : *args) {
        if (!pairs.empty()) {
          pairs.push_back(' ');
        }
        pairs +=
            SanitizeUntrustedOneLine(k) + "=" + SanitizeUntrustedOneLine(v.str);
      }
      header += " " + theme.Fg(ThemeToken::kMuted,
                               TruncateToWidth(pairs, kCollapsedArgsMaxChars));
      AppendWrapped(out, header, content_w);
    } else {
      AppendWrapped(out, header, content_w);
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
                        theme.Fg(ThemeToken::kMuted, "  " + safe_key + ":"),
                        content_w);
          continue;
        }
        AppendWrapped(
            out,
            theme.Fg(ThemeToken::kMuted, "  " + safe_key + ": " + val_lines[0]),
            content_w);
        for (std::size_t li = 1; li < val_lines.size(); ++li) {
          AppendWrapped(out,
                        theme.Fg(ThemeToken::kMuted, "    " + val_lines[li]),
                        content_w);
        }
      }
    }
  } else {
    const std::string_view trimmed_args = TrimAscii(input.arguments_json);
    if (!trimmed_args.empty() && trimmed_args != "{}") {
      if (!expanded) {
        header += " " + theme.Fg(ThemeToken::kMuted,
                                 TruncateToWidth(
                                     SanitizeUntrustedOneLine(trimmed_args),
                                     kCollapsedArgsMaxChars));
        AppendWrapped(out, header, content_w);
      } else {
        AppendWrapped(out, header, content_w);
        const std::vector<std::string> arg_lines =
            PrepareOutputLines(trimmed_args);
        AppendWrappedLines(out, arg_lines, ThemeToken::kMuted, content_w,
                           theme);
      }
    } else {
      AppendWrapped(out, header, content_w);
    }
  }

  if (input.state == ToolCardState::kError) {
    AppendErrorBody(out, input, content_w, theme);
  } else {
    const std::vector<std::string> lines = PrepareOutputLines(input.content);
    AppendPreviewLines(out, lines, kFallbackPreviewLines, expanded,
                       ThemeToken::kToolOutput, content_w, theme);
  }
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

std::vector<std::string> RenderToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options) {
  if (width < 1) {
    width = 1;
  }
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const std::optional<JsonObject> args = ParseJsonObject(input.arguments_json);

  std::vector<std::string> content_lines;
  if (input.tool_name == "read") {
    content_lines =
        RenderReadCard(input, args, layout.content_w, theme, options.expanded);
  } else if (input.tool_name == "edit") {
    content_lines =
        RenderEditCard(input, args, layout.content_w, theme, options.expanded);
  } else if (input.tool_name == "write") {
    content_lines =
        RenderWriteCard(input, args, layout.content_w, theme, options.expanded);
  } else if (input.tool_name == "bash") {
    content_lines =
        RenderBashCard(input, args, layout.content_w, theme, options.expanded);
  } else if (input.tool_name == "grep") {
    content_lines =
        RenderGrepCard(input, args, layout.content_w, theme, options.expanded);
  } else if (input.tool_name == "find") {
    content_lines =
        RenderFindCard(input, args, layout.content_w, theme, options.expanded);
  } else if (input.tool_name == "ls") {
    content_lines =
        RenderLsCard(input, args, layout.content_w, theme, options.expanded);
  } else if (input.tool_name == "codemode") {
    content_lines = RenderCodemodeCard(input, args, layout.content_w, theme,
                                       options.expanded);
  } else if (input.tool_name == "tool_search") {
    content_lines = RenderToolSearchCard(input, args, layout.content_w, theme,
                                         options.expanded);
  } else {
    content_lines = RenderGenericToolCard(input, args, layout.content_w, theme,
                                          options.expanded);
  }

  return RenderBoxedLines(content_lines, width, layout.pad,
                          BackgroundTokenForState(input.state),
                          theme.FgSgr(ThemeToken::kToolOutput), theme);
}

}  // namespace pike::tui
