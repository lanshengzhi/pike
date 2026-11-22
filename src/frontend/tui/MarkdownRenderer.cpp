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

struct ListState {
  bool ordered{false};
  unsigned next_index{1};
};

struct MdRenderContext {
  int width{80};
  const Theme* theme{nullptr};
  const MarkdownRenderOptions* options{nullptr};

  std::vector<std::string> lines{};
  std::string current_block{};
  int quote_depth{0};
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
  std::vector<std::vector<std::string>> table_rows{};
  std::vector<std::string> current_table_row{};
  std::string current_cell{};
  bool in_table_cell{false};

  void EnsureBlankSeparator() {
    if (!lines.empty() && !lines.back().empty()) {
      lines.emplace_back();
    }
  }

  [[nodiscard]] std::string QuotePrefix() const {
    std::string prefix;
    for (int i = 0; i < quote_depth; ++i) {
      prefix += theme->Fg(ThemeToken::kMdQuoteBorder, "│ ");
    }
    return prefix;
  }

  void FlushParagraph() {
    if (current_block.empty()) {
      return;
    }
    const std::string qprefix = QuotePrefix();
    const int qwidth = quote_depth * 2;
    const int list_indent =
        list_stack.empty() ? 0 : static_cast<int>((list_stack.size() - 1) * 2);

    std::string first_prefix = qprefix;
    std::string cont_prefix = qprefix;
    if (pending_list_marker) {
      first_prefix += std::string(static_cast<std::size_t>(list_indent), ' ');
      first_prefix += list_marker;
      cont_prefix += std::string(
          static_cast<std::size_t>(list_indent + VisibleWidth(list_marker)),
          ' ');
      pending_list_marker = false;
      list_marker.clear();
    } else if (!list_stack.empty()) {
      const int total = list_indent + 2;
      first_prefix += std::string(static_cast<std::size_t>(total), ' ');
      cont_prefix += std::string(static_cast<std::size_t>(total), ' ');
    }

    const int first_avail = std::max(1, width - VisibleWidth(first_prefix));
    const int cont_avail = std::max(1, width - VisibleWidth(cont_prefix));
    (void)qwidth;

    std::string styled = current_block;
    if (heading_level > 0) {
      std::string prefix(static_cast<std::size_t>(heading_level), '#');
      prefix += ' ';
      styled = theme->Bold(theme->Fg(ThemeToken::kMdHeading, prefix + styled));
    } else if (quote_depth > 0) {
      styled = theme->Fg(ThemeToken::kMdQuote, styled);
    }

    const std::vector<std::string> wrapped =
        WrapAnsiText(styled, std::min(first_avail, cont_avail));
    for (std::size_t i = 0; i < wrapped.size(); ++i) {
      lines.push_back((i == 0 ? first_prefix : cont_prefix) + wrapped[i]);
    }
    current_block.clear();
  }

  void FlushCodeBlock() {
    const std::string qprefix = QuotePrefix();
    const std::string indent = options->code_block_indent;
    const std::string fence_top =
        "```" + (code_lang.empty() ? std::string{} : code_lang);
    lines.push_back(qprefix + indent +
                    theme->Fg(ThemeToken::kMdCodeBlockBorder, fence_top));

    const int avail =
        std::max(1, width - VisibleWidth(qprefix) - VisibleWidth(indent));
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
      const std::string highlighted = HighlightCodeLine(raw_line, *theme);
      for (const std::string& wline : WrapAnsiText(highlighted, avail)) {
        lines.push_back(qprefix + indent + wline);
      }
      if (nl == std::string::npos) {
        break;
      }
      start = nl + 1;
    }

    lines.push_back(qprefix + indent +
                    theme->Fg(ThemeToken::kMdCodeBlockBorder, "```"));
    code_buffer.clear();
    code_lang.clear();
  }

  void FlushTable() {
    if (table_rows.empty()) {
      return;
    }
    std::size_t cols = 0;
    for (const auto& row : table_rows) {
      cols = std::max(cols, row.size());
    }
    if (cols == 0) {
      table_rows.clear();
      return;
    }
    std::vector<int> col_widths(cols, 1);
    for (const auto& row : table_rows) {
      for (std::size_t c = 0; c < row.size(); ++c) {
        col_widths[c] = std::max(col_widths[c], VisibleWidth(row[c]));
      }
    }
    // Cap total table width to terminal width.
    const int overhead = static_cast<int>(cols * 3 + 1);
    int sum_w = 0;
    for (int cw : col_widths) sum_w += cw;
    const int budget = std::max(static_cast<int>(cols), width - overhead);
    if (sum_w > budget && sum_w > 0) {
      for (int& cw : col_widths) {
        cw = std::max(3, (cw * budget) / sum_w);
      }
    }

    auto make_sep = [&]() {
      std::string sep = theme->Fg(ThemeToken::kBorderMuted, "├");
      for (std::size_t c = 0; c < cols; ++c) {
        for (int k = 0; k < col_widths[c] + 2; ++k) {
          sep += theme->Fg(ThemeToken::kBorderMuted, "─");
        }
        sep += theme->Fg(ThemeToken::kBorderMuted, c + 1 < cols ? "┼" : "┤");
      }
      return sep;
    };

    for (std::size_t r = 0; r < table_rows.size(); ++r) {
      std::string row_line = theme->Fg(ThemeToken::kBorderMuted, "│");
      for (std::size_t c = 0; c < cols; ++c) {
        const std::string cell =
            c < table_rows[r].size() ? table_rows[r][c] : std::string{};
        const std::string fitted =
            PadToWidth(TruncateToWidth(cell, col_widths[c]), col_widths[c]);
        row_line += " ";
        row_line += (r == 0 ? theme->Bold(fitted) : fitted);
        row_line += " ";
        row_line += theme->Fg(ThemeToken::kBorderMuted, "│");
      }
      lines.push_back(std::move(row_line));
      if (r == 0 && table_rows.size() > 1) {
        lines.push_back(make_sep());
      }
    }
    table_rows.clear();
  }

  void AppendInlineText(std::string_view text) {
    if (in_code_block) {
      code_buffer.append(text);
      return;
    }
    std::string piece{text};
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
      ++ctx->quote_depth;
      break;
    case MD_BLOCK_UL:
      ctx->FlushParagraph();
      if (ctx->list_stack.empty()) {
        ctx->EnsureBlankSeparator();
      }
      ctx->list_stack.push_back(ListState{.ordered = false, .next_index = 1});
      break;
    case MD_BLOCK_OL: {
      ctx->FlushParagraph();
      if (ctx->list_stack.empty()) {
        ctx->EnsureBlankSeparator();
      }
      const auto* ol = static_cast<const MD_BLOCK_OL_DETAIL*>(detail);
      ctx->list_stack.push_back(
          ListState{.ordered = true, .next_index = ol ? ol->start : 1u});
      break;
    }
    case MD_BLOCK_LI: {
      ctx->FlushParagraph();
      const auto* li = static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
      std::string marker = "• ";
      if (!ctx->list_stack.empty() && ctx->list_stack.back().ordered) {
        marker = std::to_string(ctx->list_stack.back().next_index++) + ". ";
      }
      if (li != nullptr && li->is_task != 0) {
        marker =
            (li->task_mark == 'x' || li->task_mark == 'X') ? "[x] " : "[ ] ";
      }
      ctx->list_marker = ctx->theme->Fg(ThemeToken::kMdListBullet, marker);
      ctx->pending_list_marker = true;
      break;
    }
    case MD_BLOCK_HR: {
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      const int rule_w = std::max(3, ctx->width - ctx->quote_depth * 2);
      std::string rule;
      for (int i = 0; i < rule_w; ++i) {
        rule += "─";
      }
      ctx->lines.push_back(ctx->QuotePrefix() +
                           ctx->theme->Fg(ThemeToken::kMdHr, rule));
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
      if (ctx->list_stack.empty()) {
        ctx->EnsureBlankSeparator();
      }
      break;
    case MD_BLOCK_TABLE:
      ctx->FlushParagraph();
      ctx->EnsureBlankSeparator();
      ctx->in_table = true;
      ctx->table_rows.clear();
      break;
    case MD_BLOCK_TR:
      ctx->current_table_row.clear();
      break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
      ctx->in_table_cell = true;
      ctx->current_cell.clear();
      break;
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
      if (ctx->quote_depth > 0) --ctx->quote_depth;
      break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
      ctx->FlushParagraph();
      if (!ctx->list_stack.empty()) ctx->list_stack.pop_back();
      break;
    case MD_BLOCK_LI:
      ctx->FlushParagraph();
      ctx->pending_list_marker = false;
      ctx->list_marker.clear();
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
      break;
    case MD_BLOCK_TR:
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
      const std::string formatted = FormatHyperlink(
          ctx->link_label, ctx->link_url, ctx->options->hyperlinks,
          ctx->theme->FgSgr(ThemeToken::kMdLink),
          ctx->theme->FgSgr(ThemeToken::kMdLinkUrl));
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
