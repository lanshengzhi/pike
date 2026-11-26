#include "MarkdownRenderer.hpp"

#include "TextLayout.hpp"

#include <md4c.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

bool IsIdentStart(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool IsIdentChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool IsKeyword(std::string_view word) {
  static const std::unordered_set<std::string_view> kKeywords = {
      "if",        "else",    "for",      "while",    "do",        "switch",
      "case",      "break",   "continue", "return",   "fn",        "func",
      "function",  "def",     "class",    "struct",   "enum",      "interface",
      "type",      "const",   "let",      "var",      "auto",      "void",
      "int",       "bool",    "true",     "false",    "null",      "nullptr",
      "None",      "import",  "export",   "from",     "async",     "await",
      "try",       "catch",   "throw",    "public",   "private",   "protected",
      "namespace", "using",   "template", "typename", "constexpr", "static",
      "inline",    "virtual", "override", "final",    "new",       "delete",
      "in",        "of",      "as",       "pub",      "mut",       "match",
  };
  return kKeywords.contains(word);
}

std::size_t ScanQuotedString(std::string_view line, std::size_t start) {
  const char quote = line[start];
  std::size_t end = start + 1;
  while (end < line.size()) {
    if (line[end] == '\\' && end + 1 < line.size()) {
      end += 2;
      continue;
    }
    if (line[end] == quote) {
      return end + 1;
    }
    ++end;
  }
  return end;
}

std::size_t ScanNumberToken(std::string_view line, std::size_t start) {
  std::size_t end = start + 1;
  while (end < line.size() &&
         (std::isalnum(static_cast<unsigned char>(line[end])) != 0 ||
          line[end] == '.' || line[end] == '_')) {
    ++end;
  }
  return end;
}

ThemeToken ClassifyWordToken(std::string_view word, bool followed_by_paren) {
  if (IsKeyword(word)) {
    return ThemeToken::kSyntaxKeyword;
  }
  if (followed_by_paren) {
    return ThemeToken::kSyntaxFunction;
  }
  if (!word.empty() &&
      std::isupper(static_cast<unsigned char>(word.front())) != 0) {
    return ThemeToken::kSyntaxType;
  }
  return ThemeToken::kMdCodeBlock;
}

std::string HighlightCodeLine(std::string_view line, const Theme& theme) {
  std::string out;
  out.reserve(line.size() * 2);
  std::size_t i = 0;
  while (i < line.size()) {
    const bool line_comment =
        (line[i] == '/' && i + 1 < line.size() && line[i + 1] == '/') ||
        (line[i] == '#' &&
         (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t'));
    if (line_comment) {
      out += theme.Fg(ThemeToken::kSyntaxComment, line.substr(i));
      break;
    }
    if (line[i] == '"' || line[i] == '\'' || line[i] == '`') {
      const std::size_t end = ScanQuotedString(line, i);
      out += theme.Fg(ThemeToken::kSyntaxString, line.substr(i, end - i));
      i = end;
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(line[i])) != 0 &&
        (i == 0 || !IsIdentChar(line[i - 1]))) {
      const std::size_t end = ScanNumberToken(line, i);
      out += theme.Fg(ThemeToken::kSyntaxNumber, line.substr(i, end - i));
      i = end;
      continue;
    }
    if (IsIdentStart(line[i])) {
      std::size_t end = i + 1;
      while (end < line.size() && IsIdentChar(line[end])) {
        ++end;
      }
      const std::string_view word = line.substr(i, end - i);
      const ThemeToken tok =
          ClassifyWordToken(word, end < line.size() && line[end] == '(');
      out += theme.Fg(tok, word);
      i = end;
      continue;
    }
    out += theme.Fg(ThemeToken::kMdCodeBlock, line.substr(i, 1));
    ++i;
  }
  return out;
}

std::string ExpandTabs(std::string_view text) {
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

std::string SanitizeOsc8Url(std::string_view url) {
  std::string out;
  out.reserve(url.size());
  for (const char c : url) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (uc >= 0x20 && uc != 0x7F) {
      out.push_back(c);
    }
  }
  return out;
}

void ReplaceAll(std::string& s, std::string_view from, std::string_view to) {
  if (from.empty()) {
    return;
  }
  std::size_t pos = 0;
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.size(), to);
    pos += to.size();
  }
}

std::string ApplyStyleWithResetRestore(std::string_view text,
                                       std::string_view prefix) {
  if (text.empty() || prefix.empty()) {
    return std::string{text};
  }
  std::string body{text};
  const std::string restore_reset = "\x1b[0m" + std::string{prefix};
  ReplaceAll(body, "\x1b[0m", restore_reset);
  if (prefix.find("\x1b[1m") != std::string_view::npos) {
    ReplaceAll(body, "\x1b[22m", "\x1b[22m" + std::string{prefix});
  }
  if (prefix.find("\x1b[3m") != std::string_view::npos) {
    ReplaceAll(body, "\x1b[23m", "\x1b[23m" + std::string{prefix});
  }
  if (prefix.find("\x1b[4m") != std::string_view::npos) {
    ReplaceAll(body, "\x1b[24m", "\x1b[24m" + std::string{prefix});
  }
  while (body.ends_with(prefix)) {
    body.resize(body.size() - prefix.size());
  }
  std::string out{prefix};
  out += body;
  out += "\x1b[0m";
  return out;
}

int LongestWordWidth(std::string_view text, int max_width) {
  const std::string plain = StripAnsi(text);
  int longest = 0;
  std::size_t pos = 0;
  while (pos < plain.size()) {
    while (pos < plain.size() && (plain[pos] == ' ' || plain[pos] == '\t' ||
                                  plain[pos] == '\r' || plain[pos] == '\n')) {
      ++pos;
    }
    if (pos >= plain.size()) {
      break;
    }
    std::size_t end = pos;
    while (end < plain.size() && plain[end] != ' ' && plain[end] != '\t' &&
           plain[end] != '\r' && plain[end] != '\n') {
      ++end;
    }
    longest = std::max(
        longest, VisibleWidth(std::string_view{plain}.substr(pos, end - pos)));
    pos = end;
  }
  return std::min(longest, max_width);
}

std::string AlignCellLine(std::string_view line, int col_width,
                          MD_ALIGN align) {
  std::string clamped = VisibleWidth(line) > col_width
                            ? TruncateToWidth(line, col_width, "")
                            : std::string{line};
  const int pad = std::max(0, col_width - VisibleWidth(clamped));
  if (align == MD_ALIGN_RIGHT) {
    return std::string(static_cast<std::size_t>(pad), ' ') + clamped;
  }
  if (align == MD_ALIGN_CENTER) {
    const int left = pad / 2;
    const int right = pad - left;
    return std::string(static_cast<std::size_t>(left), ' ') + clamped +
           std::string(static_cast<std::size_t>(right), ' ');
  }
  return clamped + std::string(static_cast<std::size_t>(pad), ' ');
}

struct ListState {
  bool ordered{false};
  unsigned next_index{1};
  int indent_width{0};
  int marker_width{0};
};

struct MdRenderContext {
  int width{80};
  const Theme* theme{nullptr};
  const MarkdownRenderOptions* options{nullptr};

  std::vector<std::string> lines{};
  std::string current_block{};
  int quote_depth{0};
  std::vector<bool> quote_has_lines{};
  int heading_level{0};
  bool in_code_block{false};
  std::string code_lang{};
  std::string code_buffer{};
  std::vector<ListState> list_stack{};
  bool pending_list_marker{false};
  std::string list_marker{};

  // Inline formatting stack.
  int bold_depth{0};
  int italic_depth{0};
  int strike_depth{0};
  int inline_code_depth{0};
  bool in_link{false};
  std::string link_url{};
  std::string link_label{};

  // Table state.
  bool in_table{false};
  bool in_thead{false};
  std::size_t table_header_rows{0};
  std::vector<MD_ALIGN> table_aligns{};
  std::vector<std::vector<std::string>> table_rows{};
  std::vector<std::string> current_table_row{};
  std::string current_cell{};
  bool in_table_cell{false};

  [[nodiscard]] int EffectiveQuoteDepth() const noexcept {
    return std::min(quote_depth, std::max(0, (width - 1) / 2));
  }

  [[nodiscard]] std::string QuotePrefix() const {
    std::string prefix;
    const int depth = EffectiveQuoteDepth();
    for (int i = 0; i < depth; ++i) {
      prefix += theme->Fg(ThemeToken::kMdQuoteBorder, "│ ");
    }
    return prefix;
  }

  [[nodiscard]] int ListContIndent() const noexcept {
    if (list_stack.empty()) {
      return 0;
    }
    const int raw = list_stack.back().indent_width +
                    std::max(2, list_stack.back().marker_width);
    const int qwidth = EffectiveQuoteDepth() * 2;
    return std::min(raw, std::max(0, width - qwidth - 1));
  }

  void PushLine(std::string line) {
    lines.push_back(std::move(line));
    for (std::size_t i = 0; i < quote_has_lines.size(); ++i) {
      quote_has_lines[i] = true;
    }
  }

  void EnsureBlankSeparator() {
    if (quote_depth == 0) {
      if (!lines.empty() && !lines.back().empty()) {
        lines.emplace_back();
      }
      return;
    }
    if (!quote_has_lines.empty() && quote_has_lines.back() && !lines.empty() &&
        !lines.back().empty()) {
      const std::string qprefix = QuotePrefix();
      if (!qprefix.empty()) {
        PushLine(qprefix);
      }
    }
  }

  struct BlockPrefixes {
    std::string first{};
    std::string cont{};
  };

  // Computes quote + list first-line and continuation prefixes, consuming any
  // pending list bullet on the first rendered line of the item.
  [[nodiscard]] BlockPrefixes ConsumeBlockPrefixes() {
    const std::string qprefix = QuotePrefix();
    const int qwidth = VisibleWidth(qprefix);
    if (!pending_list_marker) {
      const std::string total_prefix =
          qprefix +
          std::string(static_cast<std::size_t>(ListContIndent()), ' ');
      return BlockPrefixes{.first = total_prefix, .cont = total_prefix};
    }

    const int raw_indent =
        list_stack.empty() ? 0 : list_stack.back().indent_width;
    const int marker_w = VisibleWidth(list_marker);
    const int max_indent = std::max(0, width - qwidth - marker_w - 1);
    const int indent_w = std::min(raw_indent, max_indent);
    std::string first = qprefix +
                        std::string(static_cast<std::size_t>(indent_w), ' ') +
                        list_marker;
    if (VisibleWidth(first) >= width && width > 1) {
      first = TruncateToWidth(first, width - 1, "");
    }
    const int cont_w =
        std::min(indent_w + marker_w, std::max(0, width - qwidth - 1));
    std::string cont =
        qprefix + std::string(static_cast<std::size_t>(cont_w), ' ');
    pending_list_marker = false;
    list_marker.clear();
    return BlockPrefixes{.first = std::move(first), .cont = std::move(cont)};
  }

  void FlushPendingEmptyListBullet() {
    if (!pending_list_marker) {
      return;
    }
    std::string line = ConsumeBlockPrefixes().first;
    if (VisibleWidth(line) > width) {
      line = TruncateToWidth(line, width, "");
    }
    PushLine(std::move(line));
  }

  void FlushParagraph() {
    if (current_block.empty()) {
      return;
    }
    const BlockPrefixes prefixes = ConsumeBlockPrefixes();
    const int first_avail = std::max(1, width - VisibleWidth(prefixes.first));
    const int cont_avail = std::max(1, width - VisibleWidth(prefixes.cont));

    std::string styled = current_block;
    if (heading_level == 1) {
      const std::string hprefix =
          theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m\x1b[4m";
      styled = ApplyStyleWithResetRestore(styled, hprefix);
    } else if (heading_level == 2) {
      const std::string hprefix =
          theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m";
      styled = ApplyStyleWithResetRestore(styled, hprefix);
    } else if (heading_level >= 3) {
      std::string hashes(static_cast<std::size_t>(heading_level), '#');
      hashes += ' ';
      const std::string hprefix =
          theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m";
      styled = ApplyStyleWithResetRestore(hashes + styled, hprefix);
    } else if (quote_depth > 0) {
      const std::string qstyle = theme->FgSgr(ThemeToken::kMdQuote) + "\x1b[3m";
      styled = ApplyStyleWithResetRestore(styled, qstyle);
    }

    const std::vector<std::string> wrapped =
        WrapAnsiText(styled, std::min(first_avail, cont_avail));
    for (std::size_t i = 0; i < wrapped.size(); ++i) {
      std::string out = (i == 0 ? prefixes.first : prefixes.cont) + wrapped[i];
      if (VisibleWidth(out) > width) {
        out = TruncateToWidth(out, width, "");
      }
      PushLine(std::move(out));
    }
    current_block.clear();
  }

  void FlushCodeBlock() {
    const BlockPrefixes prefixes = ConsumeBlockPrefixes();
    const int top_avail = std::max(1, width - VisibleWidth(prefixes.first));
    const int base_avail = std::max(1, width - VisibleWidth(prefixes.cont));

    std::string fence_top =
        "```" + (code_lang.empty() ? std::string{} : code_lang);
    if (VisibleWidth(fence_top) > top_avail) {
      fence_top = TruncateToWidth(fence_top, top_avail, "");
    }
    PushLine(prefixes.first +
             theme->Fg(ThemeToken::kMdCodeBlockBorder, fence_top));

    std::string indent = options->code_block_indent;
    if (VisibleWidth(prefixes.cont) + VisibleWidth(indent) >= width) {
      indent.clear();
    }
    const std::string line_prefix = prefixes.cont + indent;
    const int avail = std::max(1, width - VisibleWidth(line_prefix));

    std::size_t start = 0;
    while (start <= code_buffer.size()) {
      const std::size_t nl = code_buffer.find('\n', start);
      const std::string_view raw_line =
          nl == std::string::npos
              ? std::string_view{code_buffer}.substr(start)
              : std::string_view{code_buffer}.substr(start, nl - start);
      if (nl == std::string::npos && raw_line.empty() && start > 0) {
        break;
      }
      const std::string expanded = ExpandTabs(raw_line);
      const std::string styled =
          code_lang.empty() ? theme->Fg(ThemeToken::kMdCodeBlock, expanded)
                            : HighlightCodeLine(expanded, *theme);
      for (const std::string& wline : WrapAnsiText(styled, avail)) {
        std::string out = line_prefix + wline;
        if (VisibleWidth(out) > width) {
          out = TruncateToWidth(out, width, "");
        }
        PushLine(std::move(out));
      }
      if (nl == std::string::npos) {
        break;
      }
      start = nl + 1;
    }

    std::string fence_bottom = "```";
    if (VisibleWidth(fence_bottom) > base_avail) {
      fence_bottom = TruncateToWidth(fence_bottom, base_avail, "");
    }
    PushLine(prefixes.cont +
             theme->Fg(ThemeToken::kMdCodeBlockBorder, fence_bottom));
    code_buffer.clear();
    code_lang.clear();
  }

  void FlushNarrowTableFallback(std::size_t cols, std::string_view row_prefix,
                                int avail_width) {
    for (std::size_t r = 0; r < table_rows.size(); ++r) {
      std::string joined;
      for (std::size_t c = 0; c < cols; ++c) {
        if (c > 0) {
          joined += " | ";
        }
        if (c < table_rows[r].size()) {
          joined += table_rows[r][c];
        }
      }
      const std::string styled =
          (table_header_rows > 0 && r < table_header_rows)
              ? ApplyStyleWithResetRestore(joined, "\x1b[1m")
              : std::move(joined);
      for (const std::string& wline : WrapAnsiText(styled, avail_width)) {
        std::string out = std::string{row_prefix} + wline;
        if (VisibleWidth(out) > width) {
          out = TruncateToWidth(out, width, "");
        }
        PushLine(std::move(out));
      }
    }
  }

  [[nodiscard]] std::vector<int> ComputeMinTableWidths(
      const std::vector<int>& min_word_widths, std::size_t cols,
      int available_for_cells) const {
    std::vector<int> min_col_widths = min_word_widths;
    int min_cells_width = 0;
    for (int mw : min_col_widths) {
      min_cells_width += mw;
    }
    if (min_cells_width <= available_for_cells) {
      return min_col_widths;
    }
    std::fill(min_col_widths.begin(), min_col_widths.end(), 1);
    const int remaining = available_for_cells - static_cast<int>(cols);
    if (remaining <= 0) {
      return min_col_widths;
    }
    int total_weight = 0;
    for (int w : min_word_widths) {
      total_weight += std::max(0, w - 1);
    }
    int allocated = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      const int weight = std::max(0, min_word_widths[c] - 1);
      const int grow =
          total_weight > 0 ? (weight * remaining) / total_weight : 0;
      min_col_widths[c] += grow;
      allocated += grow;
    }
    int leftover = remaining - allocated;
    for (std::size_t c = 0; leftover > 0 && c < cols; ++c) {
      ++min_col_widths[c];
      --leftover;
    }
    return min_col_widths;
  }

  [[nodiscard]] std::vector<int> ComputeTableColumnWidths(
      std::size_t cols, int avail_width, int available_for_cells) const {
    constexpr int kMaxUnbrokenWordWidth = 30;
    std::vector<int> natural_widths(cols, 1);
    std::vector<int> min_word_widths(cols, 1);
    for (const auto& row : table_rows) {
      for (std::size_t c = 0; c < row.size(); ++c) {
        natural_widths[c] = std::max(natural_widths[c], VisibleWidth(row[c]));
        min_word_widths[c] =
            std::max(min_word_widths[c],
                     LongestWordWidth(row[c], kMaxUnbrokenWordWidth));
      }
    }

    const std::vector<int> min_col_widths =
        ComputeMinTableWidths(min_word_widths, cols, available_for_cells);
    int min_cells_width = 0;
    for (int mw : min_col_widths) {
      min_cells_width += mw;
    }
    int sum_natural = 0;
    for (int nw : natural_widths) {
      sum_natural += nw;
    }
    const int border_overhead = static_cast<int>(cols * 3 + 1);
    std::vector<int> col_widths(cols, 1);
    if (sum_natural + border_overhead <= avail_width) {
      for (std::size_t c = 0; c < cols; ++c) {
        col_widths[c] = std::max(natural_widths[c], min_col_widths[c]);
      }
      return col_widths;
    }

    int total_grow = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      total_grow += std::max(0, natural_widths[c] - min_col_widths[c]);
    }
    const int extra_width = std::max(0, available_for_cells - min_cells_width);
    int allocated = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      const int delta = std::max(0, natural_widths[c] - min_col_widths[c]);
      const int grow = total_grow > 0 ? (delta * extra_width) / total_grow : 0;
      col_widths[c] = min_col_widths[c] + grow;
      allocated += col_widths[c];
    }
    int remaining = available_for_cells - allocated;
    while (remaining > 0) {
      bool grew = false;
      for (std::size_t c = 0; c < cols && remaining > 0; ++c) {
        if (col_widths[c] < natural_widths[c]) {
          ++col_widths[c];
          --remaining;
          grew = true;
        }
      }
      if (!grew) {
        break;
      }
    }
    return col_widths;
  }

  [[nodiscard]] std::string FormatTableHorizontalRule(
      std::string_view row_prefix, const std::vector<int>& col_widths,
      std::string_view left, std::string_view mid,
      std::string_view right) const {
    std::string raw{left};
    for (std::size_t c = 0; c < col_widths.size(); ++c) {
      for (int k = 0; k < col_widths[c] + 2; ++k) {
        raw += "─";
      }
      raw += (c + 1 < col_widths.size() ? mid : right);
    }
    return std::string{row_prefix} + theme->Fg(ThemeToken::kBorderMuted, raw);
  }

  void FlushTableRow(std::size_t row_idx, std::size_t cols, bool is_header,
                     std::string_view row_prefix, std::string_view vbar,
                     const std::vector<int>& col_widths) {
    std::vector<std::vector<std::string>> cell_lines(cols);
    std::size_t max_lines = 1;
    for (std::size_t c = 0; c < cols; ++c) {
      const std::string_view cell =
          c < table_rows[row_idx].size()
              ? std::string_view{table_rows[row_idx][c]}
              : std::string_view{};
      cell_lines[c] = WrapAnsiText(cell, col_widths[c]);
      max_lines = std::max(max_lines, cell_lines[c].size());
    }

    for (std::size_t line_idx = 0; line_idx < max_lines; ++line_idx) {
      std::string row_line = std::string{row_prefix} + std::string{vbar};
      for (std::size_t c = 0; c < cols; ++c) {
        const std::string_view seg =
            line_idx < cell_lines[c].size()
                ? std::string_view{cell_lines[c][line_idx]}
                : std::string_view{};
        const MD_ALIGN align =
            c < table_aligns.size() ? table_aligns[c] : MD_ALIGN_DEFAULT;
        const std::string aligned = AlignCellLine(seg, col_widths[c], align);
        row_line += " ";
        row_line += (is_header ? ApplyStyleWithResetRestore(aligned, "\x1b[1m")
                               : aligned);
        row_line += " ";
        row_line += vbar;
      }
      PushLine(std::move(row_line));
    }
  }

  void FlushTable() {
    if (table_rows.empty()) {
      return;
    }
    std::size_t cols = 0;
    for (const auto& row : table_rows) {
      cols = std::max(cols, row.size());
    }
    if (cols > 0) {
      const BlockPrefixes prefixes = ConsumeBlockPrefixes();
      const int avail_width =
          std::max(1, width - std::max(VisibleWidth(prefixes.first),
                                       VisibleWidth(prefixes.cont)));
      const int available_for_cells =
          avail_width - static_cast<int>(cols * 3 + 1);
      if (available_for_cells < static_cast<int>(cols)) {
        if (prefixes.first == prefixes.cont) {
          FlushNarrowTableFallback(cols, prefixes.cont, avail_width);
        } else {
          // Consume bullet on an empty lead line so narrow fallback rows stay
          // aligned.
          PushLine(prefixes.first);
          FlushNarrowTableFallback(cols, prefixes.cont, avail_width);
        }
      } else {
        const std::vector<int> col_widths =
            ComputeTableColumnWidths(cols, avail_width, available_for_cells);
        const std::string vbar = theme->Fg(ThemeToken::kBorderMuted, "│");
        const std::string mid_sep =
            FormatTableHorizontalRule(prefixes.cont, col_widths, "├", "┼", "┤");
        PushLine(FormatTableHorizontalRule(prefixes.first, col_widths, "┌", "┬",
                                           "┐"));
        const std::size_t header_count =
            table_header_rows > 0 ? table_header_rows : 1;
        for (std::size_t r = 0; r < table_rows.size(); ++r) {
          const bool is_header = r < header_count;
          FlushTableRow(r, cols, is_header, prefixes.cont, vbar, col_widths);
          if (r + 1 < table_rows.size() &&
              (!is_header || r + 1 == header_count)) {
            PushLine(mid_sep);
          }
        }
        PushLine(FormatTableHorizontalRule(prefixes.cont, col_widths, "└", "┴",
                                           "┘"));
      }
    }
    table_rows.clear();
    table_aligns.clear();
    table_header_rows = 0;
  }

  void AppendInlineText(std::string_view text) {
    if (in_code_block) {
      code_buffer.append(text);
      return;
    }
    std::string piece = ExpandTabs(text);
    if (inline_code_depth > 0) {
      piece = theme->Fg(ThemeToken::kMdCode, piece);
    } else {
      if (bold_depth > 0) piece = theme->Bold(piece);
      if (italic_depth > 0) piece = theme->Italic(piece);
      if (strike_depth > 0) piece = theme->Strikethrough(piece);
    }
    if (in_link) {
      link_label += piece;
      return;
    }
    if (in_table_cell) {
      current_cell += piece;
      return;
    }
    current_block += piece;
  }
};

int OnEnterBlock(MD_BLOCKTYPE type, void* detail, void* userdata) {
  auto* ctx = static_cast<MdRenderContext*>(userdata);
  switch (type) {
    case MD_BLOCK_DOC:
      break;
    case MD_BLOCK_QUOTE:
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      ctx->quote_has_lines.push_back(false);
      ++ctx->quote_depth;
      break;
    case MD_BLOCK_UL:
      ctx->FlushParagraph();
      if (ctx->list_stack.empty()) {
        ctx->EnsureBlankSeparator();
      } else {
        ctx->FlushPendingEmptyListBullet();
      }
      {
        const int indent =
            ctx->list_stack.empty()
                ? 0
                : ctx->list_stack.back().indent_width +
                      std::max(2, ctx->list_stack.back().marker_width);
        ctx->list_stack.push_back(ListState{.ordered = false,
                                            .next_index = 1,
                                            .indent_width = indent,
                                            .marker_width = 2});
      }
      break;
    case MD_BLOCK_OL: {
      ctx->FlushParagraph();
      if (ctx->list_stack.empty()) {
        ctx->EnsureBlankSeparator();
      } else {
        ctx->FlushPendingEmptyListBullet();
      }
      const auto* ol = static_cast<const MD_BLOCK_OL_DETAIL*>(detail);
      const int indent =
          ctx->list_stack.empty()
              ? 0
              : ctx->list_stack.back().indent_width +
                    std::max(2, ctx->list_stack.back().marker_width);
      ctx->list_stack.push_back(ListState{
          .ordered = true,
          .next_index = ol ? ol->start : 1u,
          .indent_width = indent,
          .marker_width = 3,
      });
      break;
    }
    case MD_BLOCK_LI: {
      ctx->FlushParagraph();
      const auto* li = static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
      std::string bullet = "- ";
      if (!ctx->list_stack.empty() && ctx->list_stack.back().ordered) {
        bullet = std::to_string(ctx->list_stack.back().next_index++) + ". ";
      }
      if (li != nullptr && li->is_task != 0) {
        bullet +=
            (li->task_mark == 'x' || li->task_mark == 'X') ? "[x] " : "[ ] ";
      }
      if (!ctx->list_stack.empty()) {
        ctx->list_stack.back().marker_width = VisibleWidth(bullet);
      }
      ctx->list_marker = ctx->theme->Fg(ThemeToken::kMdListBullet, bullet);
      ctx->pending_list_marker = true;
      break;
    }
    case MD_BLOCK_HR: {
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      const std::string prefix = ctx->ConsumeBlockPrefixes().first;
      const int avail = std::max(1, ctx->width - VisibleWidth(prefix));
      const int rule_w = std::clamp(avail, 1, 80);
      std::string rule;
      for (int i = 0; i < rule_w; ++i) {
        rule += "─";
      }
      ctx->PushLine(prefix + ctx->theme->Fg(ThemeToken::kMdHr, rule));
      break;
    }
    case MD_BLOCK_H: {
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      const auto* h = static_cast<const MD_BLOCK_H_DETAIL*>(detail);
      ctx->heading_level = h != nullptr ? static_cast<int>(h->level) : 1;
      break;
    }
    case MD_BLOCK_CODE: {
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      ctx->in_code_block = true;
      ctx->code_buffer.clear();
      ctx->code_lang.clear();
      const auto* code = static_cast<const MD_BLOCK_CODE_DETAIL*>(detail);
      if (code != nullptr && code->lang.text != nullptr &&
          code->lang.size > 0) {
        ctx->code_lang.assign(code->lang.text, code->lang.size);
      }
      break;
    }
    case MD_BLOCK_P:
      if (ctx->list_stack.empty() || !ctx->pending_list_marker) {
        ctx->EnsureBlankSeparator();
      }
      break;
    case MD_BLOCK_TABLE:
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      ctx->in_table = true;
      ctx->in_thead = false;
      ctx->table_header_rows = 0;
      ctx->table_aligns.clear();
      ctx->table_rows.clear();
      break;
    case MD_BLOCK_THEAD:
      ctx->in_thead = true;
      break;
    case MD_BLOCK_TBODY:
      ctx->in_thead = false;
      break;
    case MD_BLOCK_TR:
      ctx->current_table_row.clear();
      break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD: {
      ctx->in_table_cell = true;
      ctx->current_cell.clear();
      const std::size_t col_idx = ctx->current_table_row.size();
      if (ctx->table_aligns.size() <= col_idx) {
        ctx->table_aligns.resize(col_idx + 1, MD_ALIGN_DEFAULT);
      }
      const auto* td = static_cast<const MD_BLOCK_TD_DETAIL*>(detail);
      if (td != nullptr && td->align != MD_ALIGN_DEFAULT) {
        ctx->table_aligns[col_idx] = td->align;
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

int OnLeaveBlock(MD_BLOCKTYPE type, void* /*detail*/, void* userdata) {
  auto* ctx = static_cast<MdRenderContext*>(userdata);
  switch (type) {
    case MD_BLOCK_QUOTE:
      ctx->FlushParagraph();
      if (!ctx->quote_has_lines.empty()) {
        ctx->quote_has_lines.pop_back();
      }
      if (ctx->quote_depth > 0) --ctx->quote_depth;
      break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
      ctx->FlushParagraph();
      if (!ctx->list_stack.empty()) ctx->list_stack.pop_back();
      break;
    case MD_BLOCK_LI:
      ctx->FlushParagraph();
      ctx->FlushPendingEmptyListBullet();
      break;
    case MD_BLOCK_H:
      ctx->FlushParagraph();
      ctx->heading_level = 0;
      break;
    case MD_BLOCK_CODE:
      ctx->FlushCodeBlock();
      ctx->in_code_block = false;
      break;
    case MD_BLOCK_P:
      ctx->FlushParagraph();
      break;
    case MD_BLOCK_TABLE:
      ctx->FlushTable();
      ctx->in_table = false;
      ctx->in_thead = false;
      break;
    case MD_BLOCK_THEAD:
      ctx->in_thead = false;
      break;
    case MD_BLOCK_TR:
      if (ctx->in_thead) {
        ++ctx->table_header_rows;
      }
      ctx->table_rows.push_back(std::move(ctx->current_table_row));
      ctx->current_table_row.clear();
      break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
      ctx->current_table_row.push_back(std::move(ctx->current_cell));
      ctx->current_cell.clear();
      ctx->in_table_cell = false;
      break;
    default:
      break;
  }
  return 0;
}

int OnEnterSpan(MD_SPANTYPE type, void* detail, void* userdata) {
  auto* ctx = static_cast<MdRenderContext*>(userdata);
  switch (type) {
    case MD_SPAN_EM:
      ++ctx->italic_depth;
      break;
    case MD_SPAN_STRONG:
      ++ctx->bold_depth;
      break;
    case MD_SPAN_DEL:
      ++ctx->strike_depth;
      break;
    case MD_SPAN_CODE:
      ++ctx->inline_code_depth;
      break;
    case MD_SPAN_A: {
      ctx->in_link = true;
      ctx->link_label.clear();
      ctx->link_url.clear();
      const auto* a = static_cast<const MD_SPAN_A_DETAIL*>(detail);
      if (a != nullptr && a->href.text != nullptr && a->href.size > 0) {
        ctx->link_url.assign(a->href.text, a->href.size);
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

int OnLeaveSpan(MD_SPANTYPE type, void* /*detail*/, void* userdata) {
  auto* ctx = static_cast<MdRenderContext*>(userdata);
  switch (type) {
    case MD_SPAN_EM:
      if (ctx->italic_depth > 0) --ctx->italic_depth;
      break;
    case MD_SPAN_STRONG:
      if (ctx->bold_depth > 0) --ctx->bold_depth;
      break;
    case MD_SPAN_DEL:
      if (ctx->strike_depth > 0) --ctx->strike_depth;
      break;
    case MD_SPAN_CODE:
      if (ctx->inline_code_depth > 0) --ctx->inline_code_depth;
      break;
    case MD_SPAN_A: {
      ctx->in_link = false;
      const std::string safe_url = SanitizeOsc8Url(ctx->link_url);
      const std::string display =
          ctx->link_label.empty() ? safe_url : ctx->link_label;
      const std::string link_prefix =
          ctx->theme->FgSgr(ThemeToken::kMdLink) + "\x1b[4m";
      const std::string styled_link =
          ApplyStyleWithResetRestore(display, link_prefix);

      std::string formatted;
      if (ctx->options->hyperlinks && !safe_url.empty()) {
        formatted =
            "\x1b]8;;" + safe_url + "\x07" + styled_link + "\x1b]8;;\x07";
      } else {
        const std::string raw_label = StripAnsi(ctx->link_label);
        const std::string_view href_for_cmp =
            safe_url.starts_with("mailto:")
                ? std::string_view{safe_url}.substr(7)
                : std::string_view{safe_url};
        if (safe_url.empty() || raw_label.empty() || raw_label == safe_url ||
            raw_label == href_for_cmp) {
          formatted = styled_link;
        } else {
          formatted = styled_link + ctx->theme->Fg(ThemeToken::kMdLinkUrl,
                                                   " (" + safe_url + ")");
        }
      }
      if (ctx->in_table_cell) {
        ctx->current_cell += formatted;
      } else {
        ctx->current_block += formatted;
      }
      ctx->link_label.clear();
      ctx->link_url.clear();
      break;
    }
    default:
      break;
  }
  return 0;
}

int OnText(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size,
           void* userdata) {
  auto* ctx = static_cast<MdRenderContext*>(userdata);
  const std::string_view sv(text, static_cast<std::size_t>(size));
  switch (type) {
    case MD_TEXT_SOFTBR:
      if (ctx->in_code_block) {
        ctx->code_buffer.push_back('\n');
      } else {
        ctx->AppendInlineText(" ");
      }
      break;
    case MD_TEXT_BR:
      if (ctx->in_code_block) {
        ctx->code_buffer.push_back('\n');
      } else {
        ctx->AppendInlineText("\n");
      }
      break;
    default:
      ctx->AppendInlineText(sv);
      break;
  }
  return 0;
}

}  // namespace

std::vector<std::string> RenderMarkdownLines(
    std::string_view markdown, int width, const Theme& theme,
    const MarkdownRenderOptions& options) {
  if (width < 1) {
    width = 1;
  }
  if (markdown.empty()) {
    return {};
  }

  MdRenderContext ctx;
  ctx.width = width;
  ctx.theme = &theme;
  ctx.options = &options;

  MD_PARSER parser{};
  parser.abi_version = 0;
  parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS |
                 MD_FLAG_PERMISSIVEAUTOLINKS;
  parser.enter_block = OnEnterBlock;
  parser.leave_block = OnLeaveBlock;
  parser.enter_span = OnEnterSpan;
  parser.leave_span = OnLeaveSpan;
  parser.text = OnText;

  const int rc = md_parse(markdown.data(),
                          static_cast<MD_SIZE>(markdown.size()), &parser, &ctx);
  if (rc != 0) {
    return WrapAnsiText(markdown, width);
  }
  ctx.FlushParagraph();
  while (!ctx.lines.empty() && ctx.lines.front().empty()) {
    ctx.lines.erase(ctx.lines.begin());
  }
  while (!ctx.lines.empty() && ctx.lines.back().empty()) {
    ctx.lines.pop_back();
  }
  return ctx.lines;
}

}  // namespace pike::tui
