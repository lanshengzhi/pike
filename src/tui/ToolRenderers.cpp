#include "ToolRenderers.hpp"

#include "BuiltinToolCall.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/support/Json.hpp"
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
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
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

namespace tr_json {

std::optional<pike::json::Doc> ParseJsonObjectDoc(std::string_view json) {
  if (TrimAscii(json).empty()) {
    return std::nullopt;
  }
  auto doc = pike::json::ParseDoc(json);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return std::nullopt;
  }
  return std::move(*doc);
}

bool ReadStr(pike::json::View obj, std::string_view key, std::string& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out.assign(*s);
  return true;
}

bool ReadOptStr(pike::json::View obj, std::string_view key,
                std::optional<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out.emplace(*s);
  return true;
}

bool ReadBool(pike::json::View obj, std::string_view key, bool& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return false;
  }
  out = *b;
  return true;
}

bool ReadUint64(pike::json::View obj, std::string_view key,
                std::uint64_t& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto val = v.AsUint64();
  if (!val.has_value()) {
    return false;
  }
  out = *val;
  return true;
}

bool ReadOptUint64(pike::json::View obj, std::string_view key,
                   std::optional<std::uint64_t>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return true;
  }
  const auto val = v.AsUint64();
  if (!val.has_value()) {
    return false;
  }
  out = val;
  return true;
}

bool ReadOptInt(pike::json::View obj, std::string_view key,
                std::optional<int>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return true;
  }
  const auto val = v.AsInt64();
  if (!val.has_value() ||
      *val < static_cast<std::int64_t>(std::numeric_limits<int>::min()) ||
      *val > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
    return false;
  }
  out = static_cast<int>(*val);
  return true;
}

bool ReadBudgetUsage(pike::json::View obj, std::string_view key,
                     pike::tools::bash_kernel::BudgetUsage& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  if (!v.IsObject()) {
    return false;
  }
  return ReadUint64(v, "lines", out.lines) &&
         ReadUint64(v, "chars", out.chars) &&
         ReadUint64(v, "est_tokens", out.est_tokens);
}

bool ReadCodemodeCalls(
    pike::json::View obj, std::string_view key,
    std::vector<pike::tools::codemode::CodemodeCallWire>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  if (!v.IsArray()) {
    return false;
  }
  out.reserve(v.Size());
  for (auto it = v.ArrayIter(); it.Next();) {
    const pike::json::View elem = it.Value();
    if (!elem.IsObject()) {
      return false;
    }
    pike::tools::codemode::CodemodeCallWire call{};
    if (!ReadUint64(elem, "id", call.id) || !ReadStr(elem, "name", call.name) ||
        !ReadStr(elem, "args_preview", call.args_preview) ||
        !ReadStr(elem, "status", call.status) ||
        !ReadOptUint64(elem, "duration_ms", call.duration_ms) ||
        !ReadOptStr(elem, "error_preview", call.error_preview)) {
      return false;
    }
    out.push_back(std::move(call));
  }
  return true;
}

}  // namespace tr_json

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

std::vector<std::string> RenderReadCard(const ToolCardInput& input,
                                        const ReadToolCall& call,
                                        const CardRenderCtx& ctx) {
  const std::string range = FormatReadRange(call);
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("read")) + " " +
      FormatToolPath(call.path, ctx.theme);
  if (!range.empty()) {
    header += ctx.theme.Fg(ThemeToken::kWarning, range);
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kReadPreviewLines, ctx);
  return out;
}

struct DecodedEditDetails {
  std::string diff{};
  std::optional<std::int64_t> first_changed_line{};
};

DecodedEditDetails DecodeEditDetails(std::string_view details_json) {
  DecodedEditDetails out{};
  const auto doc = tr_json::ParseJsonObjectDoc(details_json);
  if (!doc.has_value()) {
    return out;
  }
  const pike::json::View root = doc->Root();
  if (const auto diff = root.GetString("diff"); diff.has_value()) {
    out.diff.assign(*diff);
  }
  if (const auto line_num = root.GetInt64("first_changed_line");
      line_num.has_value()) {
    out.first_changed_line = line_num;
  }
  return out;
}

std::vector<std::string> RenderEditCard(const ToolCardInput& input,
                                        const EditToolCall& call,
                                        const CardRenderCtx& ctx) {
  ParsedDiff parsed;
  if (input.state != ToolCardState::kError) {
    const DecodedEditDetails details = DecodeEditDetails(input.details_json);
    std::string diff_source = details.diff;
    if (diff_source.empty() && !input.content.empty()) {
      diff_source = std::string{input.content};
    }
    if (!diff_source.empty()) {
      parsed = ParseDiffContent(diff_source);
    }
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

  const std::vector<std::string> diff_lines =
      RenderParsedDiff(parsed, ctx.theme);
  AppendPreviewLines(out, diff_lines, kEditPreviewLines, std::nullopt, ctx);
  return out;
}

std::vector<std::string> RenderWriteCard(const ToolCardInput& input,
                                         const WriteToolCall& call,
                                         const CardRenderCtx& ctx) {
  const std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("write")) + " " +
      FormatToolPath(call.path, ctx.theme);
  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);

  std::vector<std::string> preview;
  if (call.content.has_value() && !call.content->empty()) {
    preview = PrepareOutputLines(*call.content);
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

std::optional<pike::tools::bash_kernel::BashDetailsWire> ParseBashCardDetails(
    std::string_view details_json) {
  if (details_json.empty()) {
    return std::nullopt;
  }
  auto doc = pike::json::ParseDoc(details_json);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return std::nullopt;
  }
  const pike::json::View root = doc->Root();
  pike::tools::bash_kernel::BashDetailsWire parsed{};
  if (!tr_json::ReadStr(root, "execution_stop", parsed.execution_stop) ||
      !tr_json::ReadOptStr(root, "job_id", parsed.job_id) ||
      !tr_json::ReadOptInt(root, "exit_code", parsed.exit_code) ||
      !tr_json::ReadOptInt(root, "signal", parsed.signal) ||
      !tr_json::ReadOptStr(root, "signal_name", parsed.signal_name) ||
      !tr_json::ReadUint64(root, "wall_time_ms", parsed.wall_time_ms) ||
      !tr_json::ReadOptUint64(root, "foreground_timeout_ms",
                              parsed.foreground_timeout_ms) ||
      !tr_json::ReadOptUint64(root, "requested_timeout_ms",
                              parsed.requested_timeout_ms) ||
      !tr_json::ReadBool(root, "orphaned_processes_killed",
                         parsed.orphaned_processes_killed) ||
      !tr_json::ReadBool(root, "truncated", parsed.truncated) ||
      !tr_json::ReadBool(root, "binary", parsed.binary) ||
      !tr_json::ReadBool(root, "lossy", parsed.lossy) ||
      !tr_json::ReadUint64(root, "total_bytes", parsed.total_bytes) ||
      !tr_json::ReadUint64(root, "total_lines", parsed.total_lines) ||
      !tr_json::ReadUint64(root, "spill_elided_bytes",
                           parsed.spill_elided_bytes) ||
      !tr_json::ReadBudgetUsage(root, "budget_used", parsed.budget_used) ||
      !tr_json::ReadOptStr(root, "spill_path", parsed.spill_path) ||
      !tr_json::ReadOptStr(root, "spill_error", parsed.spill_error)) {
    return std::nullopt;
  }
  return parsed;
}

bool HasSubprocessExecutionStop(
    const std::optional<pike::tools::bash_kernel::BashDetailsWire>&
        details) noexcept {
  if (!details.has_value() || details->execution_stop.empty()) {
    return false;
  }
  const std::string_view stop = details->execution_stop;
  return stop == "exited" || stop == "orphaned_pipe" || stop == "signaled" ||
         stop == "timed_out" || stop == "aborted" || stop == "detached";
}

std::string FormatBashErrorStatus(
    const ToolCardInput& input,
    const std::optional<pike::tools::bash_kernel::BashDetailsWire>& details) {
  if (details.has_value() && !details->execution_stop.empty()) {
    const std::string_view stop = details->execution_stop;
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
                     ? pike::tools::bash_kernel::SignalName(*details->signal)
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
               pike::tools::bash_kernel::FormatDurationSeconds(
                   *details->foreground_timeout_ms) +
               ")";
      }
      return "(timed out)";
    }
    if (stop == "aborted") {
      return "(aborted)";
    }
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
  const std::optional<pike::tools::bash_kernel::BashDetailsWire> details =
      ParseBashCardDetails(input.details_json);

  std::string display_cmd;
  if (call.command.has_value() && !call.command->empty()) {
    display_cmd = pike::tools::StripLeadingWorkspaceCdForDisplay(
        *call.command, ctx.workspace_root);
  }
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
    const std::string wall_str =
        details->wall_time_ms < 1000U
            ? (std::to_string(details->wall_time_ms) + "ms")
            : pike::tools::bash_kernel::FormatDurationSeconds(
                  details->wall_time_ms);
    header += ctx.theme.Fg(ThemeToken::kMuted, " (" + wall_str + ")");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);

  // Framework/pre-execution failures (`kFrameworkPrefix`: validation failure,
  // invalid argument, max-jobs cap, or `spawn_failed`) carry their structured
  // error in `error_message` / `error_code` and have no subprocess stdout to
  // display; only subprocess outcomes (or legacy records without structured
  // error fields) render `input.content` as tool output.
  const bool is_framework_error =
      input.state == ToolCardState::kError &&
      !HasSubprocessExecutionStop(details) &&
      (!input.error_message.empty() || !input.error_code.empty());
  if (!is_framework_error) {
    const std::vector<std::string> raw_lines =
        PrepareOutputLines(input.content);
    if (!raw_lines.empty()) {
      std::vector<std::string> visual_lines;
      visual_lines.reserve(raw_lines.size());
      for (const std::string& raw : raw_lines) {
        std::vector<std::string> wrapped = WrapAnsiText(
            raw.empty() ? std::string{}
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
            FormatExpandHint(hidden, "earlier lines", ctx.theme),
            ctx.content_w));
        for (std::size_t i = hidden; i < visual_lines.size(); ++i) {
          out.push_back(std::move(visual_lines[i]));
        }
      } else {
        for (std::string& vline : visual_lines) {
          out.push_back(std::move(vline));
        }
      }
    }
  }

  if (details.has_value()) {
    const bool has_spill =
        details->spill_path.has_value() && !details->spill_path->empty();
    if (details->truncated || has_spill) {
      std::string meta = "(";
      if (details->truncated) {
        meta += "truncated";
        if (has_spill) {
          meta += "; ";
        }
      }
      if (has_spill) {
        meta += "log: " +
                ShortenHomePath(SanitizeUntrustedOneLine(*details->spill_path));
      }
      meta += ")";
      out.emplace_back();
      AppendWrapped(out, ctx.theme.Fg(ThemeToken::kMuted, meta), ctx.content_w);
    }
  }

  const bool failed_from_details =
      details.has_value() && !details->execution_stop.empty() &&
      ((details->execution_stop == "exited" && details->exit_code.has_value() &&
        *details->exit_code != 0) ||
       (details->execution_stop == "orphaned_pipe" &&
        details->exit_code.has_value() && *details->exit_code != 0) ||
       details->execution_stop == "signaled" ||
       details->execution_stop == "timed_out" ||
       details->execution_stop == "aborted" ||
       details->execution_stop == "spawn_failed");
  if (input.state == ToolCardState::kError || failed_from_details) {
    const std::string status = FormatBashErrorStatus(input, details);
    out.emplace_back();
    AppendWrapped(out, ctx.theme.Fg(ThemeToken::kError, status), ctx.content_w);
  }
  return out;
}

std::vector<std::string> RenderBashStopCard(const ToolCardInput& input,
                                            const BashStopToolCall& call,
                                            const CardRenderCtx& ctx) {
  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("bash_stop"));
  if (call.id.has_value() && !call.id->empty()) {
    header += " " + ctx.theme.Fg(ThemeToken::kAccent,
                                 SanitizeUntrustedOneLine(*call.id));
  } else {
    header += " " + ctx.theme.Fg(ThemeToken::kToolOutput, "...");
  }

  std::vector<std::string> out;
  AppendWrapped(out, header, ctx.content_w);
  AppendResultBody(out, input, kFallbackPreviewLines, ctx);
  return out;
}

std::vector<std::string> RenderGrepCard(const ToolCardInput& input,
                                        const GrepToolCall& call,
                                        const CardRenderCtx& ctx) {
  const std::string safe_pattern = call.pattern.has_value()
                                       ? SanitizeUntrustedOneLine(*call.pattern)
                                       : std::string{};
  const std::string safe_path = FormatSafePath(call.path, ".");

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("grep")) + " " +
      ctx.theme.Fg(ThemeToken::kAccent, "/" + safe_pattern + "/") +
      ctx.theme.Fg(ThemeToken::kToolOutput, " in " + safe_path);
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
  const std::string safe_pattern = call.pattern.has_value()
                                       ? SanitizeUntrustedOneLine(*call.pattern)
                                       : std::string{};
  const std::string safe_path = FormatSafePath(call.path, ".");

  std::string header =
      ctx.theme.Fg(ThemeToken::kToolTitle, ctx.theme.Bold("find")) + " " +
      ctx.theme.Fg(ThemeToken::kAccent, safe_pattern) +
      ctx.theme.Fg(ThemeToken::kToolOutput, " in " + safe_path);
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

std::string FormatDurationMs(std::uint64_t ms) {
  if (ms < 1000U) {
    return std::to_string(ms) + "ms";
  }
  return pike::tools::bash_kernel::FormatDurationSeconds(ms);
}

std::optional<pike::tools::codemode::CodemodeDetailsWire>
ParseCodemodeCardDetails(std::string_view details_json) {
  const auto doc = tr_json::ParseJsonObjectDoc(details_json);
  if (!doc.has_value()) {
    return std::nullopt;
  }
  const pike::json::View root = doc->Root();
  pike::tools::codemode::CodemodeDetailsWire parsed{};
  if (!tr_json::ReadStr(root, "script_stop", parsed.script_stop) ||
      !tr_json::ReadUint64(root, "wall_time_ms", parsed.wall_time_ms) ||
      !tr_json::ReadUint64(root, "effective_timeout_ms",
                           parsed.effective_timeout_ms) ||
      !tr_json::ReadOptUint64(root, "requested_timeout_ms",
                              parsed.requested_timeout_ms) ||
      !tr_json::ReadBool(root, "timeout_clamped", parsed.timeout_clamped) ||
      !tr_json::ReadBool(root, "exited_early", parsed.exited_early) ||
      !tr_json::ReadBool(root, "worker_output_truncated",
                         parsed.worker_output_truncated) ||
      !tr_json::ReadBool(root, "truncated", parsed.truncated) ||
      !tr_json::ReadUint64(root, "total_bytes", parsed.total_bytes) ||
      !tr_json::ReadUint64(root, "total_lines", parsed.total_lines) ||
      !tr_json::ReadBudgetUsage(root, "budget_used", parsed.budget_used) ||
      !tr_json::ReadOptStr(root, "spill_path", parsed.spill_path) ||
      !tr_json::ReadOptStr(root, "spill_error", parsed.spill_error) ||
      !tr_json::ReadUint64(root, "nested_calls_total",
                           parsed.nested_calls_total) ||
      !tr_json::ReadUint64(root, "nested_calls_ok", parsed.nested_calls_ok) ||
      !tr_json::ReadUint64(root, "nested_calls_failed",
                           parsed.nested_calls_failed) ||
      !tr_json::ReadUint64(root, "nested_calls_cancelled",
                           parsed.nested_calls_cancelled) ||
      !tr_json::ReadCodemodeCalls(root, "calls", parsed.calls) ||
      !tr_json::ReadBool(root, "calls_truncated", parsed.calls_truncated)) {
    return std::nullopt;
  }
  return parsed;
}

std::optional<pike::tools::codemode::CodemodeProgressWire>
ParseCodemodeCardProgress(std::string_view progress_json) {
  const auto doc = tr_json::ParseJsonObjectDoc(progress_json);
  if (!doc.has_value()) {
    return std::nullopt;
  }
  const pike::json::View root = doc->Root();
  pike::tools::codemode::CodemodeProgressWire parsed{};
  if (!tr_json::ReadUint64(root, "nested_calls_total",
                           parsed.nested_calls_total) ||
      !tr_json::ReadUint64(root, "nested_calls_running",
                           parsed.nested_calls_running) ||
      !tr_json::ReadUint64(root, "nested_calls_ok", parsed.nested_calls_ok) ||
      !tr_json::ReadUint64(root, "nested_calls_failed",
                           parsed.nested_calls_failed) ||
      !tr_json::ReadUint64(root, "nested_calls_cancelled",
                           parsed.nested_calls_cancelled) ||
      !tr_json::ReadCodemodeCalls(root, "calls", parsed.calls) ||
      !tr_json::ReadBool(root, "calls_truncated", parsed.calls_truncated)) {
    return std::nullopt;
  }
  return parsed;
}

std::string FormatCodemodeCallSummary(std::uint64_t total,
                                      std::uint64_t running, std::uint64_t ok,
                                      std::uint64_t failed,
                                      std::uint64_t cancelled) {
  if (total == 0U) {
    return {};
  }
  std::string out = std::to_string(total) + (total == 1U ? " call" : " calls");
  std::string breakdown;
  const auto add_part = [&](std::uint64_t count, std::string_view label) {
    if (count == 0U) {
      return;
    }
    if (!breakdown.empty()) {
      breakdown += ", ";
    }
    breakdown += std::to_string(count) + " " + std::string{label};
  };
  add_part(running, "running");
  add_part(ok, "ok");
  add_part(failed, "error");
  add_part(cancelled, "cancelled");
  if (!breakdown.empty()) {
    out += " (" + breakdown + ")";
  }
  return out;
}

ThemeToken CodemodeStopToken(std::string_view stop) noexcept {
  if (stop == "completed") {
    return ThemeToken::kSuccess;
  }
  if (stop == "aborted") {
    return ThemeToken::kWarning;
  }
  return ThemeToken::kError;
}

ThemeToken CodemodeCallStatusToken(std::string_view status) noexcept {
  if (status == "ok") {
    return ThemeToken::kSuccess;
  }
  if (status == "running" || status == "cancelled") {
    return ThemeToken::kWarning;
  }
  if (status == "error") {
    return ThemeToken::kError;
  }
  return ThemeToken::kMuted;
}

void AppendCodemodeScriptPreview(std::vector<std::string>& out,
                                 const CodemodeToolCall& call,
                                 const CardRenderCtx& ctx) {
  if (!call.code.has_value() || TrimAscii(*call.code).empty()) {
    return;
  }
  const std::vector<std::string> lines = PrepareOutputLines(*call.code);
  if (lines.empty()) {
    return;
  }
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

std::string FormatCodemodeCallRow(
    const pike::tools::codemode::CodemodeCallWire& call,
    const CardRenderCtx& ctx) {
  const std::string safe_status = call.status.empty()
                                      ? std::string{"unknown"}
                                      : SanitizeUntrustedOneLine(call.status);
  const std::string safe_name = call.name.empty()
                                    ? std::string{"tool"}
                                    : SanitizeUntrustedOneLine(call.name);
  std::string line = "  " +
                     ctx.theme.Fg(CodemodeCallStatusToken(safe_status),
                                  "[" + safe_status + "]") +
                     " " + ctx.theme.Fg(ThemeToken::kAccent, safe_name);

  if (!call.args_preview.empty()) {
    std::string args = SanitizeUntrustedOneLine(call.args_preview);
    if (!ctx.expanded) {
      args = TruncateToWidth(args, kCodemodeCallArgsCollapsedChars);
    }
    line += " " + ctx.theme.Fg(ThemeToken::kMuted, args);
  }
  if (call.duration_ms.has_value()) {
    line += " " + ctx.theme.Fg(ThemeToken::kMuted,
                               "(" + FormatDurationMs(*call.duration_ms) + ")");
  }
  if (call.error_preview.has_value() && !call.error_preview->empty()) {
    std::string err = SanitizeUntrustedOneLine(*call.error_preview);
    if (!ctx.expanded) {
      err = TruncateToWidth(err, kCodemodeCallErrorCollapsedChars);
    }
    line += " " + ctx.theme.Fg(ThemeToken::kError, "— " + err);
  }
  return line;
}

void AppendCodemodeCalls(
    std::vector<std::string>& out,
    const std::vector<pike::tools::codemode::CodemodeCallWire>& calls,
    std::uint64_t total_calls, bool calls_truncated, const CardRenderCtx& ctx) {
  if (calls.empty()) {
    return;
  }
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
    AppendWrapped(out, FormatCodemodeCallRow(calls[i], ctx), ctx.content_w);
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

std::vector<std::string> StripCodemodeRenderedHeader(
    std::vector<std::string> lines) {
  if (!lines.empty() && lines.front().starts_with("[codemode ") &&
      lines.front().ends_with("ms]")) {
    lines.erase(lines.begin());
    while (!lines.empty() && lines.front().empty()) {
      lines.erase(lines.begin());
    }
  }
  return lines;
}

std::vector<std::string> RenderCodemodeCard(const ToolCardInput& input,
                                            const CodemodeToolCall& call,
                                            const CardRenderCtx& ctx) {
  const std::optional<pike::tools::codemode::CodemodeDetailsWire> details =
      ParseCodemodeCardDetails(input.details_json);
  const std::optional<pike::tools::codemode::CodemodeProgressWire> progress =
      input.state == ToolCardState::kPending
          ? ParseCodemodeCardProgress(input.progress_json)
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
      const std::string call_summary = FormatCodemodeCallSummary(
          progress->nested_calls_total, progress->nested_calls_running,
          progress->nested_calls_ok, progress->nested_calls_failed,
          progress->nested_calls_cancelled);
      if (!call_summary.empty()) {
        header += ctx.theme.Fg(ThemeToken::kMuted, " · " + call_summary);
      }
    }
  } else if (details.has_value() && has_script_stop) {
    const std::string safe_stop =
        SanitizeUntrustedOneLine(details->script_stop);
    header +=
        " " + ctx.theme.Fg(CodemodeStopToken(safe_stop), "[" + safe_stop + "]");
    header +=
        ctx.theme.Fg(ThemeToken::kMuted,
                     " (" + FormatDurationMs(details->wall_time_ms) + ")");
    if (details->exited_early) {
      header += ctx.theme.Fg(ThemeToken::kMuted, " (early exit)");
    }
    const std::string call_summary = FormatCodemodeCallSummary(
        details->nested_calls_total, /*running=*/0U, details->nested_calls_ok,
        details->nested_calls_failed, details->nested_calls_cancelled);
    if (!call_summary.empty()) {
      header += ctx.theme.Fg(ThemeToken::kMuted, " · " + call_summary);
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
    if (has_script_stop) {
      lines = StripCodemodeRenderedHeader(std::move(lines));
    }
    AppendPreviewLines(out, lines, kCodemodeOutputCollapsedLines,
                       ThemeToken::kToolOutput, ctx);
  }

  if (details.has_value()) {
    const bool has_spill =
        details->spill_path.has_value() && !details->spill_path->empty();
    const bool has_spill_err =
        details->spill_error.has_value() && !details->spill_error->empty();
    if (details->truncated || details->worker_output_truncated || has_spill ||
        has_spill_err) {
      std::string meta = "(";
      const auto add_meta = [&](std::string_view part) {
        if (meta.size() > 1U) {
          meta += "; ";
        }
        meta.append(part);
      };
      if (details->truncated || details->worker_output_truncated) {
        add_meta("truncated");
      }
      if (has_spill) {
        add_meta("spill: " + ShortenHomePath(SanitizeUntrustedOneLine(
                                 *details->spill_path)));
      }
      if (has_spill_err) {
        add_meta("spill error: " +
                 SanitizeUntrustedOneLine(*details->spill_error));
      }
      meta += ")";
      out.emplace_back();
      AppendWrapped(out, ctx.theme.Fg(ThemeToken::kMuted, meta), ctx.content_w);
    }
  }

  const bool failed_from_details = details.has_value() && has_script_stop &&
                                   details->script_stop != "completed";
  if (input.state == ToolCardState::kError || failed_from_details) {
    const std::string status = FormatCodemodeErrorStatus(input, details);
    out.emplace_back();
    AppendWrapped(out, ctx.theme.Fg(ThemeToken::kError, status), ctx.content_w);
  }
  return out;
}

std::vector<std::string> RenderGenericToolCard(const ToolCardInput& input,
                                               const CardRenderCtx& ctx) {
  const auto args_doc = tr_json::ParseJsonObjectDoc(input.arguments_json);
  std::map<std::string, pike::json::View, std::less<>> args;
  if (args_doc.has_value()) {
    for (auto it = args_doc->Root().ObjectIter(); it.Next();) {
      args.insert_or_assign(std::string{it.Key()}, it.Value());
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
        if (!pairs.empty()) {
          pairs.push_back(' ');
        }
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
        const std::string val_text = ReplaceTabs(SanitizeUntrustedOutput(
            decoded_str.has_value() ? *decoded_str
                                    : std::string_view{raw_fallback}));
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

std::vector<std::string> RenderToolExecutionCard(
    const ToolCardInput& input, int width, const Theme& theme,
    const ToolCardOptions& options) {
  if (width < 1) {
    width = 1;
  }
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const CardRenderCtx ctx{
      .content_w = layout.content_w,
      .theme = theme,
      .expanded = options.expanded,
      .workspace_root = options.workspace_root,
  };

  const DecodedToolCall decoded =
      DecodeBuiltinToolCall(input.tool_name, input.arguments_json);
  std::vector<std::string> content_lines =
      std::visit(pike::Overloaded{
                     [&](const ReadToolCall& call) {
                       return RenderReadCard(input, call, ctx);
                     },
                     [&](const EditToolCall& call) {
                       return RenderEditCard(input, call, ctx);
                     },
                     [&](const WriteToolCall& call) {
                       return RenderWriteCard(input, call, ctx);
                     },
                     [&](const BashToolCall& call) {
                       return RenderBashCard(input, call, ctx);
                     },
                     [&](const BashStopToolCall& call) {
                       return RenderBashStopCard(input, call, ctx);
                     },
                     [&](const GrepToolCall& call) {
                       return RenderGrepCard(input, call, ctx);
                     },
                     [&](const FindToolCall& call) {
                       return RenderFindCard(input, call, ctx);
                     },
                     [&](const LsToolCall& call) {
                       return RenderLsCard(input, call, ctx);
                     },
                     [&](const ToolSearchToolCall& call) {
                       return RenderToolSearchCard(input, call, ctx);
                     },
                     [&](const CodemodeToolCall& call) {
                       return RenderCodemodeCard(input, call, ctx);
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
