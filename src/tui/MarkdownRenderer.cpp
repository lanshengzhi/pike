#include "MarkdownRenderer.hpp"

#include "TextLayout.hpp"

#include <md4c.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

bool IsIdentStart(char c) noexcept {
  return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool IsIdentChar(char c) noexcept {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

// Sorted compile-time keyword list (zero runtime hash-table init).
constexpr std::array<std::string_view, 60> kCodeKeywords = {{
    "None",      "as",        "async",   "auto",    "await",    "bool",
    "break",     "case",      "catch",   "class",   "const",    "constexpr",
    "continue",  "def",       "delete",  "do",      "else",     "enum",
    "export",    "false",     "final",   "fn",      "for",      "from",
    "func",      "function",  "if",      "import",  "in",       "inline",
    "int",       "interface", "let",     "match",   "mut",      "namespace",
    "new",       "null",      "nullptr", "of",      "override", "private",
    "protected", "pub",       "public",  "return",  "static",   "struct",
    "switch",    "template",  "throw",   "true",    "try",      "type",
    "typename",  "using",     "var",     "virtual", "void",     "while",
}};

consteval bool KeywordsSorted() {
  for (std::size_t i = 1; i < kCodeKeywords.size(); ++i) {
    if (!(kCodeKeywords[i - 1] < kCodeKeywords[i])) return false;
  }
  return true;
}
static_assert(KeywordsSorted(), "kCodeKeywords must be strictly sorted");

bool IsKeyword(std::string_view word) noexcept {
  return std::binary_search(kCodeKeywords.begin(), kCodeKeywords.end(), word);
}

std::size_t ScanQuotedString(std::string_view line,
                             std::size_t start) noexcept {
  const char quote = line[start];
  std::size_t end = start + 1;
  while (end < line.size()) {
    if (line[end] == '\\' && end + 1 < line.size()) {
      end += 2;
      continue;
    }
    if (line[end] == quote) return end + 1;
    ++end;
  }
  return end;
}

std::size_t ScanNumberToken(std::string_view line, std::size_t start) noexcept {
  std::size_t end = start + 1;
  while (end < line.size() &&
         (std::isalnum(static_cast<unsigned char>(line[end])) != 0 ||
          line[end] == '.' || line[end] == '_')) {
    ++end;
  }
  return end;
}

ThemeToken ClassifyWordToken(std::string_view word,
                             bool followed_by_paren) noexcept {
  if (IsKeyword(word)) return ThemeToken::kSyntaxKeyword;
  if (followed_by_paren) return ThemeToken::kSyntaxFunction;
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
      while (end < line.size() && IsIdentChar(line[end])) ++end;
      const std::string_view word = line.substr(i, end - i);
      out += theme.Fg(
          ClassifyWordToken(word, end < line.size() && line[end] == '('), word);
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
    if (uc >= 0x20 && uc != 0x7F) out.push_back(c);
  }
  return out;
}

// Single-pass outer style wrapper that re-applies `prefix` after inner resets.
std::string ApplyStyleWithResetRestore(std::string_view text,
                                       std::string_view prefix) {
  if (text.empty() || prefix.empty()) {
    return std::string{text};
  }
  const bool has_bold = prefix.find("\x1b[1m") != std::string_view::npos;
  const bool has_italic = prefix.find("\x1b[3m") != std::string_view::npos;
  const bool has_underline = prefix.find("\x1b[4m") != std::string_view::npos;

  std::string out;
  out.reserve(text.size() + prefix.size() * 2 + 8);
  out.append(prefix);
  std::size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '\x1b') {
      const std::size_t seq_len = MatchAnsiSequence(text, i);
      const std::string_view seq = text.substr(i, seq_len);
      out.append(seq);
      const bool restore = seq == "\x1b[0m" ||
                           (has_bold && seq == "\x1b[22m") ||
                           (has_italic && seq == "\x1b[23m") ||
                           (has_underline && seq == "\x1b[24m");
      if (restore && i + seq_len < text.size()) {
        out.append(prefix);
      }
      i += seq_len;
      continue;
    }
    out.push_back(text[i++]);
  }
  while (out.size() > prefix.size() && out.ends_with(prefix)) {
    out.resize(out.size() - prefix.size());
  }
  out.append("\x1b[0m");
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
    if (pos >= plain.size()) break;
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
  std::string clamped = TruncateToWidth(line, col_width, "");
  const int pad = std::max(0, col_width - VisibleWidth(clamped));
  if (align == MD_ALIGN_RIGHT) {
    return std::string(static_cast<std::size_t>(pad), ' ') + clamped;
  }
  if (align == MD_ALIGN_CENTER) {
    const int left = pad / 2;
    return std::string(static_cast<std::size_t>(left), ' ') + clamped +
           std::string(static_cast<std::size_t>(pad - left), ' ');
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

  int bold_depth{0};
  int italic_depth{0};
  int strike_depth{0};
  int inline_code_depth{0};
  bool in_link{false};
  std::string link_url{};
  std::string link_label{};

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
    if (list_stack.empty()) return 0;
    const int raw = list_stack.back().indent_width +
                    std::max(2, list_stack.back().marker_width);
    return std::min(raw, std::max(0, width - EffectiveQuoteDepth() * 2 - 1));
  }

  void PushLine(std::string line) {
    lines.push_back(std::move(line));
    std::fill(quote_has_lines.begin(), quote_has_lines.end(), true);
  }

  void PushClampedLine(std::string line) {
    if (VisibleWidth(line) > width) {
      line = TruncateToWidth(line, width, "");
    }
    PushLine(std::move(line));
  }

  void EnsureBlankSeparator() {
    if (quote_depth == 0) {
      if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
      return;
    }
    if (!quote_has_lines.empty() && quote_has_lines.back() && !lines.empty() &&
        !lines.back().empty()) {
      if (std::string qprefix = QuotePrefix(); !qprefix.empty()) {
        PushLine(std::move(qprefix));
      }
    }
  }

  struct BlockPrefixes {
    std::string first{};
    std::string cont{};
  };

  [[nodiscard]] BlockPrefixes ConsumeBlockPrefixes() {
    const std::string qprefix = QuotePrefix();
    const int qwidth = VisibleWidth(qprefix);
    if (!pending_list_marker) {
      const std::string total =
          qprefix +
          std::string(static_cast<std::size_t>(ListContIndent()), ' ');
      return BlockPrefixes{.first = total, .cont = total};
    }

    const int raw_indent =
        list_stack.empty() ? 0 : list_stack.back().indent_width;
    const int marker_w = VisibleWidth(list_marker);
    const int indent_w =
        std::min(raw_indent, std::max(0, width - qwidth - marker_w - 1));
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
    if (pending_list_marker) {
      PushClampedLine(ConsumeBlockPrefixes().first);
    }
  }

  void EnterList(bool ordered, unsigned start_index) {
    FlushParagraph();
    if (list_stack.empty()) {
      EnsureBlankSeparator();
    } else {
      FlushPendingEmptyListBullet();
    }
    const int indent = list_stack.empty()
                           ? 0
                           : list_stack.back().indent_width +
                                 std::max(2, list_stack.back().marker_width);
    list_stack.push_back(ListState{
        .ordered = ordered,
        .next_index = start_index,
        .indent_width = indent,
        .marker_width = ordered ? 3 : 2,
    });
  }

  void FlushParagraph() {
    if (current_block.empty()) return;
    const BlockPrefixes prefixes = ConsumeBlockPrefixes();
    const int avail =
        std::max(1, width - std::max(VisibleWidth(prefixes.first),
                                     VisibleWidth(prefixes.cont)));

    std::string styled = current_block;
    if (heading_level == 1) {
      styled = ApplyStyleWithResetRestore(
          styled, theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m\x1b[4m");
    } else if (heading_level == 2) {
      styled = ApplyStyleWithResetRestore(
          styled, theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m");
    } else if (heading_level >= 3) {
      std::string hashes(static_cast<std::size_t>(heading_level), '#');
      hashes.push_back(' ');
      styled = ApplyStyleWithResetRestore(
          hashes + styled, theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m");
    } else if (quote_depth > 0) {
      styled = ApplyStyleWithResetRestore(
          styled, theme->FgSgr(ThemeToken::kMdQuote) + "\x1b[3m");
    }

    const std::vector<std::string> wrapped = WrapAnsiText(styled, avail);
    for (std::size_t i = 0; i < wrapped.size(); ++i) {
      PushClampedLine((i == 0 ? prefixes.first : prefixes.cont) + wrapped[i]);
    }
    current_block.clear();
  }

  void FlushCodeBlock() {
    const BlockPrefixes prefixes = ConsumeBlockPrefixes();
    const int top_avail = std::max(1, width - VisibleWidth(prefixes.first));
    const int base_avail = std::max(1, width - VisibleWidth(prefixes.cont));

    PushLine(prefixes.first +
             theme->Fg(ThemeToken::kMdCodeBlockBorder,
                       TruncateToWidth("```" + code_lang, top_avail, "")));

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
      if (nl == std::string::npos && raw_line.empty() && start > 0) break;
      const std::string expanded = ExpandTabs(raw_line);
      const std::string styled =
          code_lang.empty() ? theme->Fg(ThemeToken::kMdCodeBlock, expanded)
                            : HighlightCodeLine(expanded, *theme);
      for (const std::string& wline : WrapAnsiText(styled, avail)) {
        PushClampedLine(line_prefix + wline);
      }
      if (nl == std::string::npos) break;
      start = nl + 1;
    }

    PushLine(prefixes.cont + theme->Fg(ThemeToken::kMdCodeBlockBorder,
                                       TruncateToWidth("```", base_avail, "")));
    code_buffer.clear();
    code_lang.clear();
  }

  void FlushNarrowTableFallback(std::size_t cols, std::string_view row_prefix,
                                int avail_width) {
    for (std::size_t r = 0; r < table_rows.size(); ++r) {
      std::string joined;
      for (std::size_t c = 0; c < cols; ++c) {
        if (c > 0) joined += " | ";
        if (c < table_rows[r].size()) joined += table_rows[r][c];
      }
      const std::string styled =
          (table_header_rows > 0 && r < table_header_rows)
              ? ApplyStyleWithResetRestore(joined, "\x1b[1m")
              : std::move(joined);
      for (const std::string& wline : WrapAnsiText(styled, avail_width)) {
        PushClampedLine(std::string{row_prefix} + wline);
      }
    }
  }

  [[nodiscard]] std::vector<int> ComputeMinTableWidths(
      const std::vector<int>& min_word_widths, std::size_t cols,
      int available_for_cells) const {
    std::vector<int> min_col_widths = min_word_widths;
    int sum = 0;
    for (int mw : min_col_widths) sum += mw;
    if (sum <= available_for_cells) return min_col_widths;

    std::fill(min_col_widths.begin(), min_col_widths.end(), 1);
    const int remaining = available_for_cells - static_cast<int>(cols);
    if (remaining <= 0) return min_col_widths;

    int total_weight = 0;
    for (int w : min_word_widths) total_weight += std::max(0, w - 1);
    int allocated = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      const int weight = std::max(0, min_word_widths[c] - 1);
      const int grow =
          total_weight > 0 ? (weight * remaining) / total_weight : 0;
      min_col_widths[c] += grow;
      allocated += grow;
    }
    for (std::size_t c = 0; allocated < remaining && c < cols; ++c) {
      ++min_col_widths[c];
      ++allocated;
    }
    return min_col_widths;
  }

  [[nodiscard]] std::vector<int> ComputeTableColumnWidths(
      std::size_t cols, int avail_width, int available_for_cells) const {
    constexpr int kMaxUnbrokenWordWidth = 30;
    std::vector<int> natural(cols, 1);
    std::vector<int> min_word(cols, 1);
    for (const auto& row : table_rows) {
      for (std::size_t c = 0; c < row.size(); ++c) {
        natural[c] = std::max(natural[c], VisibleWidth(row[c]));
        min_word[c] = std::max(min_word[c],
                               LongestWordWidth(row[c], kMaxUnbrokenWordWidth));
      }
    }

    const std::vector<int> min_cols =
        ComputeMinTableWidths(min_word, cols, available_for_cells);
    int min_sum = 0;
    int nat_sum = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      min_sum += min_cols[c];
      nat_sum += natural[c];
    }
    std::vector<int> widths(cols, 1);
    if (nat_sum + static_cast<int>(cols * 3 + 1) <= avail_width) {
      for (std::size_t c = 0; c < cols; ++c) {
        widths[c] = std::max(natural[c], min_cols[c]);
      }
      return widths;
    }

    int total_grow = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      total_grow += std::max(0, natural[c] - min_cols[c]);
    }
    const int extra = std::max(0, available_for_cells - min_sum);
    int allocated = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      const int delta = std::max(0, natural[c] - min_cols[c]);
      widths[c] =
          min_cols[c] + (total_grow > 0 ? (delta * extra) / total_grow : 0);
      allocated += widths[c];
    }
    int remaining = available_for_cells - allocated;
    while (remaining > 0) {
      bool grew = false;
      for (std::size_t c = 0; c < cols && remaining > 0; ++c) {
        if (widths[c] < natural[c]) {
          ++widths[c];
          --remaining;
          grew = true;
        }
      }
      if (!grew) break;
    }
    return widths;
  }

  [[nodiscard]] std::string FormatTableRule(std::string_view row_prefix,
                                            const std::vector<int>& col_widths,
                                            std::string_view left,
                                            std::string_view mid,
                                            std::string_view right) const {
    std::string raw{left};
    for (std::size_t c = 0; c < col_widths.size(); ++c) {
      for (int k = 0; k < col_widths[c] + 2; ++k) raw += "─";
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

    for (std::size_t li = 0; li < max_lines; ++li) {
      std::string row_line = std::string{row_prefix} + std::string{vbar};
      for (std::size_t c = 0; c < cols; ++c) {
        const std::string_view seg = li < cell_lines[c].size()
                                         ? std::string_view{cell_lines[c][li]}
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
    if (table_rows.empty()) return;
    std::size_t cols = 0;
    for (const auto& row : table_rows) cols = std::max(cols, row.size());
    if (cols > 0) {
      const BlockPrefixes prefixes = ConsumeBlockPrefixes();
      const int avail_width =
          std::max(1, width - std::max(VisibleWidth(prefixes.first),
                                       VisibleWidth(prefixes.cont)));
      const int avail_cells = avail_width - static_cast<int>(cols * 3 + 1);
      if (avail_cells < static_cast<int>(cols)) {
        if (prefixes.first != prefixes.cont) PushLine(prefixes.first);
        FlushNarrowTableFallback(cols, prefixes.cont, avail_width);
      } else {
        const std::vector<int> col_widths =
            ComputeTableColumnWidths(cols, avail_width, avail_cells);
        const std::string vbar = theme->Fg(ThemeToken::kBorderMuted, "│");
        const std::string mid_sep =
            FormatTableRule(prefixes.cont, col_widths, "├", "┼", "┤");
        PushLine(FormatTableRule(prefixes.first, col_widths, "┌", "┬", "┐"));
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
        PushLine(FormatTableRule(prefixes.cont, col_widths, "└", "┴", "┘"));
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
    } else if (in_table_cell) {
      current_cell += piece;
    } else {
      current_block += piece;
    }
  }
};

int OnEnterBlock(MD_BLOCKTYPE type, void* detail, void* userdata) {
  auto* ctx = static_cast<MdRenderContext*>(userdata);
  switch (type) {
    case MD_BLOCK_QUOTE:
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      ctx->quote_has_lines.push_back(false);
      ++ctx->quote_depth;
      break;
    case MD_BLOCK_UL:
      ctx->EnterList(/*ordered=*/false, 1u);
      break;
    case MD_BLOCK_OL: {
      const auto* ol = static_cast<const MD_BLOCK_OL_DETAIL*>(detail);
      ctx->EnterList(/*ordered=*/true, ol != nullptr ? ol->start : 1u);
      break;
    }
    case MD_BLOCK_LI: {
      ctx->FlushParagraph();
      const auto* li = static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
      std::string bullet =
          (!ctx->list_stack.empty() && ctx->list_stack.back().ordered)
              ? (std::to_string(ctx->list_stack.back().next_index++) + ". ")
              : std::string{"- "};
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
      const int rule_w =
          std::clamp(std::max(1, ctx->width - VisibleWidth(prefix)), 1, 80);
      std::string rule;
      rule.reserve(static_cast<std::size_t>(rule_w) * 3);
      for (int i = 0; i < rule_w; ++i) rule += "─";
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
      if (!ctx->quote_has_lines.empty()) ctx->quote_has_lines.pop_back();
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
      if (ctx->in_thead) ++ctx->table_header_rows;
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
      const std::string styled_link = ApplyStyleWithResetRestore(
          display, ctx->theme->FgSgr(ThemeToken::kMdLink) + "\x1b[4m");

      std::string formatted;
      if (ctx->options->hyperlinks && !safe_url.empty()) {
        formatted =
            "\x1b]8;;" + safe_url + "\x07" + styled_link + "\x1b]8;;\x07";
      } else {
        const std::string raw_label = StripAnsi(ctx->link_label);
        const std::string_view href_cmp =
            safe_url.starts_with("mailto:")
                ? std::string_view{safe_url}.substr(7)
                : std::string_view{safe_url};
        formatted = (safe_url.empty() || raw_label.empty() ||
                     raw_label == safe_url || raw_label == href_cmp)
                        ? styled_link
                        : (styled_link + ctx->theme->Fg(ThemeToken::kMdLinkUrl,
                                                        " (" + safe_url + ")"));
      }
      (ctx->in_table_cell ? ctx->current_cell : ctx->current_block) +=
          formatted;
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
  if (type == MD_TEXT_SOFTBR) {
    if (ctx->in_code_block) {
      ctx->code_buffer.push_back('\n');
    } else {
      ctx->AppendInlineText(" ");
    }
  } else if (type == MD_TEXT_BR) {
    if (ctx->in_code_block) {
      ctx->code_buffer.push_back('\n');
    } else {
      ctx->AppendInlineText("\n");
    }
  } else {
    ctx->AppendInlineText(
        std::string_view(text, static_cast<std::size_t>(size)));
  }
  return 0;
}

}  // namespace

std::vector<std::string> RenderMarkdownLines(
    std::string_view markdown, int width, const Theme& theme,
    const MarkdownRenderOptions& options) {
  width = std::max(1, width);
  if (markdown.empty()) return {};

  MdRenderContext ctx;
  ctx.width = width;
  ctx.theme = &theme;
  ctx.options = &options;

  MD_PARSER parser{};
  parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS |
                 MD_FLAG_PERMISSIVEAUTOLINKS;
  parser.enter_block = OnEnterBlock;
  parser.leave_block = OnLeaveBlock;
  parser.enter_span = OnEnterSpan;
  parser.leave_span = OnLeaveSpan;
  parser.text = OnText;

  if (md_parse(markdown.data(), static_cast<MD_SIZE>(markdown.size()), &parser,
               &ctx) != 0) {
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
