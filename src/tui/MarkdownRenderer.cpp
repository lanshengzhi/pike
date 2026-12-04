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

std::string HighlightCodeLine(std::string_view line, const Theme& t) {
  std::string out;
  out.reserve(line.size() * 2);
  for (std::size_t i = 0; i < line.size();) {
    if ((line[i] == '/' && i + 1 < line.size() && line[i + 1] == '/') ||
        (line[i] == '#' &&
         (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t'))) {
      out += t.Fg(ThemeToken::kSyntaxComment, line.substr(i));
      break;
    }
    if (line[i] == '"' || line[i] == '\'' || line[i] == '`') {
      const char q = line[i];
      std::size_t e = i + 1;
      while (e < line.size()) {
        if (line[e] == '\\' && e + 1 < line.size()) {
          e += 2;
        } else if (line[e++] == q) {
          break;
        }
      }
      out += t.Fg(ThemeToken::kSyntaxString, line.substr(i, e - i));
      i = e;
    } else if (std::isdigit(static_cast<unsigned char>(line[i])) != 0 &&
               (i == 0 || !IsIdentChar(line[i - 1]))) {
      std::size_t e = i + 1;
      while (e < line.size() &&
             (std::isalnum(static_cast<unsigned char>(line[e])) != 0 ||
              line[e] == '.' || line[e] == '_')) {
        ++e;
      }
      out += t.Fg(ThemeToken::kSyntaxNumber, line.substr(i, e - i));
      i = e;
    } else if (IsIdentStart(line[i])) {
      std::size_t e = i + 1;
      while (e < line.size() && IsIdentChar(line[e])) ++e;
      const auto w = line.substr(i, e - i);
      const ThemeToken tok =
          std::binary_search(kCodeKeywords.begin(), kCodeKeywords.end(), w)
              ? ThemeToken::kSyntaxKeyword
          : (e < line.size() && line[e] == '(') ? ThemeToken::kSyntaxFunction
          : std::isupper(static_cast<unsigned char>(w.front())) != 0
              ? ThemeToken::kSyntaxType
              : ThemeToken::kMdCodeBlock;
      out += t.Fg(tok, w);
      i = e;
    } else {
      out += t.Fg(ThemeToken::kMdCodeBlock, line.substr(i++, 1));
    }
  }
  return out;
}

std::string SanitizeOsc8Url(std::string_view url) {
  std::string out;
  out.reserve(url.size());
  for (const char c : url) {
    const auto u = static_cast<unsigned char>(c);
    if (u >= 0x20 && u != 0x7F) out.push_back(c);
  }
  return out;
}

std::string ApplyStyleWithRestore(std::string_view text,
                                  std::string_view prefix) {
  if (text.empty() || prefix.empty()) return std::string{text};
  const bool bold = prefix.find("\x1b[1m") != std::string_view::npos;
  const bool italic = prefix.find("\x1b[3m") != std::string_view::npos;
  const bool under = prefix.find("\x1b[4m") != std::string_view::npos;
  std::string out;
  out.reserve(text.size() + prefix.size() * 2 + 8);
  out.append(prefix);
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(text, i);
      const auto seq = text.substr(i, len);
      out.append(seq);
      if ((seq == "\x1b[0m" || (bold && seq == "\x1b[22m") ||
           (italic && seq == "\x1b[23m") || (under && seq == "\x1b[24m")) &&
          i + len < text.size()) {
        out.append(prefix);
      }
      i += len;
    } else {
      out.push_back(text[i++]);
    }
  }
  while (out.size() > prefix.size() && out.ends_with(prefix)) {
    out.resize(out.size() - prefix.size());
  }
  return out + "\x1b[0m";
}

int LongestWordWidth(std::string_view text, int max_w) {
  const std::string plain = StripAnsi(text);
  int best = 0;
  for (std::size_t pos = 0; pos < plain.size();) {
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
    best = std::max(
        best, VisibleWidth(std::string_view{plain}.substr(pos, end - pos)));
    pos = end;
  }
  return std::min(best, max_w);
}

std::string AlignCell(std::string_view line, int col_w, MD_ALIGN align) {
  std::string s = TruncateToWidth(line, col_w, "");
  const int pad = std::max(0, col_w - VisibleWidth(s));
  if (align == MD_ALIGN_RIGHT)
    return std::string(static_cast<std::size_t>(pad), ' ') + s;
  if (align == MD_ALIGN_CENTER) {
    const int l = pad / 2;
    return std::string(static_cast<std::size_t>(l), ' ') + s +
           std::string(static_cast<std::size_t>(pad - l), ' ');
  }
  return s + std::string(static_cast<std::size_t>(pad), ' ');
}

struct ListState {
  bool ordered{false};
  unsigned next_index{1};
  int indent_w{0};
  int marker_w{0};
};

struct MdCtx {
  int width{80};
  const Theme* theme{nullptr};
  const MarkdownRenderOptions* opts{nullptr};
  std::vector<std::string> lines{};
  std::string cur_block{};
  int quote_depth{0};
  std::vector<bool> quote_has_lines{};
  int heading_level{0};
  bool in_code{false};
  std::string code_lang{}, code_buf{};
  std::vector<ListState> lists{};
  bool pending_marker{false};
  std::string list_marker{};
  int bold{0}, italic{0}, strike{0}, inline_code{0};
  bool in_link{false};
  std::string link_url{}, link_label{};
  bool in_table{false}, in_thead{false}, in_cell{false};
  std::size_t header_rows{0};
  std::vector<MD_ALIGN> aligns{};
  std::vector<std::vector<std::string>> rows{};
  std::vector<std::string> cur_row{};
  std::string cur_cell{};

  int EffQuoteDepth() const noexcept {
    return std::min(quote_depth, std::max(0, (width - 1) / 2));
  }
  std::string QuotePrefix() const {
    std::string p;
    for (int i = 0; i < EffQuoteDepth(); ++i) {
      p += theme->Fg(ThemeToken::kMdQuoteBorder, "│ ");
    }
    return p;
  }
  int ListIndent() const noexcept {
    if (lists.empty()) return 0;
    const int raw = lists.back().indent_w + std::max(2, lists.back().marker_w);
    return std::min(raw, std::max(0, width - EffQuoteDepth() * 2 - 1));
  }
  void Push(std::string l) {
    lines.push_back(std::move(l));
    std::fill(quote_has_lines.begin(), quote_has_lines.end(), true);
  }
  void PushClamp(std::string l) {
    if (VisibleWidth(l) > width) l = TruncateToWidth(l, width, "");
    Push(std::move(l));
  }
  void EnsureBlank() {
    if (quote_depth == 0) {
      if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
    } else if (!quote_has_lines.empty() && quote_has_lines.back() &&
               !lines.empty() && !lines.back().empty()) {
      if (auto qp = QuotePrefix(); !qp.empty()) Push(std::move(qp));
    }
  }
  std::pair<std::string, std::string> ConsumePrefixes() {
    const std::string qp = QuotePrefix();
    const int qw = VisibleWidth(qp);
    if (!pending_marker) {
      const std::string tot =
          qp + std::string(static_cast<std::size_t>(ListIndent()), ' ');
      return {tot, tot};
    }
    const int mw = VisibleWidth(list_marker);
    const int iw = std::min(lists.empty() ? 0 : lists.back().indent_w,
                            std::max(0, width - qw - mw - 1));
    std::string first =
        qp + std::string(static_cast<std::size_t>(iw), ' ') + list_marker;
    if (VisibleWidth(first) >= width && width > 1) {
      first = TruncateToWidth(first, width - 1, "");
    }
    const int cw = std::min(iw + mw, std::max(0, width - qw - 1));
    pending_marker = false;
    list_marker.clear();
    return {std::move(first),
            qp + std::string(static_cast<std::size_t>(cw), ' ')};
  }
  void FlushEmptyBullet() {
    if (pending_marker) PushClamp(ConsumePrefixes().first);
  }
  void EnterList(bool ordered, unsigned start) {
    FlushParagraph();
    if (lists.empty())
      EnsureBlank();
    else
      FlushEmptyBullet();
    const int ind =
        lists.empty()
            ? 0
            : (lists.back().indent_w + std::max(2, lists.back().marker_w));
    lists.push_back({ordered, start, ind, ordered ? 3 : 2});
  }
  void FlushParagraph() {
    if (cur_block.empty()) return;
    const auto [first, cont] = ConsumePrefixes();
    const int avail =
        std::max(1, width - std::max(VisibleWidth(first), VisibleWidth(cont)));
    std::string styled = cur_block;
    if (heading_level == 1) {
      styled = ApplyStyleWithRestore(
          styled, theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m\x1b[4m");
    } else if (heading_level == 2) {
      styled = ApplyStyleWithRestore(
          styled, theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m");
    } else if (heading_level >= 3) {
      styled = ApplyStyleWithRestore(
          std::string(static_cast<std::size_t>(heading_level), '#') + " " +
              styled,
          theme->FgSgr(ThemeToken::kMdHeading) + "\x1b[1m");
    } else if (quote_depth > 0) {
      styled = ApplyStyleWithRestore(
          styled, theme->FgSgr(ThemeToken::kMdQuote) + "\x1b[3m");
    }
    const auto wr = WrapAnsiText(styled, avail);
    for (std::size_t i = 0; i < wr.size(); ++i) {
      PushClamp((i == 0 ? first : cont) + wr[i]);
    }
    cur_block.clear();
  }
  void FlushCode() {
    const auto [first, cont] = ConsumePrefixes();
    Push(first + theme->Fg(ThemeToken::kMdCodeBlockBorder,
                           TruncateToWidth(
                               "```" + code_lang,
                               std::max(1, width - VisibleWidth(first)), "")));
    std::string ind = opts->code_block_indent;
    if (VisibleWidth(cont) + VisibleWidth(ind) >= width) ind.clear();
    const std::string lp = cont + ind;
    const int avail = std::max(1, width - VisibleWidth(lp));
    for (std::size_t s = 0; s <= code_buf.size();) {
      const auto nl = code_buf.find('\n', s);
      const auto raw = nl == std::string::npos
                           ? std::string_view{code_buf}.substr(s)
                           : std::string_view{code_buf}.substr(s, nl - s);
      if (nl == std::string::npos && raw.empty() && s > 0) break;
      const std::string exp = ExpandTabs(raw);
      const std::string st = code_lang.empty()
                                 ? theme->Fg(ThemeToken::kMdCodeBlock, exp)
                                 : HighlightCodeLine(exp, *theme);
      for (const auto& wl : WrapAnsiText(st, avail)) PushClamp(lp + wl);
      if (nl == std::string::npos) break;
      s = nl + 1;
    }
    Push(cont +
         theme->Fg(ThemeToken::kMdCodeBlockBorder,
                   TruncateToWidth(
                       "```", std::max(1, width - VisibleWidth(cont)), "")));
    code_buf.clear();
    code_lang.clear();
  }
  std::vector<int> SolveTableWidths(std::size_t cols, int avail_w,
                                    int avail_cells) const {
    std::vector<int> nat(cols, 1), mw(cols, 1);
    for (const auto& r : rows) {
      for (std::size_t c = 0; c < r.size(); ++c) {
        nat[c] = std::max(nat[c], VisibleWidth(r[c]));
        mw[c] = std::max(mw[c], LongestWordWidth(r[c], 30));
      }
    }
    auto distribute = [&](std::vector<int> base, const std::vector<int>& want,
                          int budget, bool fill_leftover) {
      int sum = 0, tw = 0;
      for (std::size_t c = 0; c < cols; ++c) {
        sum += base[c];
        tw += std::max(0, want[c] - base[c]);
      }
      const int extra = std::max(0, budget - sum);
      int alloc = 0;
      for (std::size_t c = 0; c < cols; ++c) {
        const int g =
            tw > 0 ? (std::max(0, want[c] - base[c]) * extra) / tw : 0;
        base[c] += g;
        alloc += g;
      }
      int rem = extra - alloc;
      if (fill_leftover) {
        for (std::size_t c = 0; rem > 0 && c < cols; ++c, --rem) ++base[c];
      } else {
        while (rem > 0) {
          bool grew = false;
          for (std::size_t c = 0; c < cols && rem > 0; ++c) {
            if (base[c] < want[c]) {
              ++base[c];
              --rem;
              grew = true;
            }
          }
          if (!grew) break;
        }
      }
      return base;
    };
    int mw_sum = 0, nat_sum = 0;
    for (std::size_t c = 0; c < cols; ++c) {
      mw_sum += mw[c];
      nat_sum += nat[c];
    }
    const auto min_c =
        mw_sum <= avail_cells
            ? mw
            : distribute(std::vector<int>(cols, 1), mw, avail_cells, true);
    if (nat_sum + static_cast<int>(cols * 3 + 1) <= avail_w) {
      std::vector<int> out(cols);
      for (std::size_t c = 0; c < cols; ++c)
        out[c] = std::max(nat[c], min_c[c]);
      return out;
    }
    return distribute(min_c, nat, avail_cells, false);
  }
  void EmitCompactTable(std::size_t cols, std::string_view first,
                        std::string_view cont, int avail_w) {
    if (first != cont) Push(std::string{first});
    for (std::size_t r = 0; r < rows.size(); ++r) {
      std::string joined;
      for (std::size_t c = 0; c < cols; ++c) {
        if (c > 0) joined += " | ";
        if (c < rows[r].size()) joined += rows[r][c];
      }
      const std::string st = (header_rows > 0 && r < header_rows)
                                 ? ApplyStyleWithRestore(joined, "\x1b[1m")
                                 : std::move(joined);
      for (const auto& wl : WrapAnsiText(st, avail_w)) {
        PushClamp(std::string{cont} + wl);
      }
    }
  }
  void EmitBoxedTable(std::size_t cols, std::string_view first,
                      std::string_view cont, const std::vector<int>& cw) {
    auto rule = [&](std::string_view p, std::string_view l, std::string_view m,
                    std::string_view r) {
      std::string s{l};
      for (std::size_t c = 0; c < cw.size(); ++c) {
        s += RepeatRule(cw[c] + 2);
        s += (c + 1 < cw.size() ? m : r);
      }
      return std::string{p} + theme->Fg(ThemeToken::kBorderMuted, s);
    };
    const std::string vbar = theme->Fg(ThemeToken::kBorderMuted, "│");
    const std::string mid = rule(cont, "├", "┼", "┤");
    Push(rule(first, "┌", "┬", "┐"));
    const std::size_t hc = header_rows > 0 ? header_rows : 1;
    for (std::size_t r = 0; r < rows.size(); ++r) {
      const bool hdr = r < hc;
      std::vector<std::vector<std::string>> cells(cols);
      std::size_t max_l = 1;
      for (std::size_t c = 0; c < cols; ++c) {
        cells[c] = WrapAnsiText(
            c < rows[r].size() ? std::string_view{rows[r][c]} : "", cw[c]);
        max_l = std::max(max_l, cells[c].size());
      }
      for (std::size_t li = 0; li < max_l; ++li) {
        std::string line = std::string{cont} + vbar;
        for (std::size_t c = 0; c < cols; ++c) {
          const auto al = AlignCell(
              li < cells[c].size() ? std::string_view{cells[c][li]} : "", cw[c],
              c < aligns.size() ? aligns[c] : MD_ALIGN_DEFAULT);
          line += " " + (hdr ? ApplyStyleWithRestore(al, "\x1b[1m") : al) +
                  " " + vbar;
        }
        Push(std::move(line));
      }
      if (r + 1 < rows.size() && (!hdr || r + 1 == hc)) Push(mid);
    }
    Push(rule(cont, "└", "┴", "┘"));
  }
  void FlushTable() {
    if (rows.empty()) return;
    std::size_t cols = 0;
    for (const auto& r : rows) cols = std::max(cols, r.size());
    if (cols > 0) {
      const auto [first, cont] = ConsumePrefixes();
      const int avail_w = std::max(
          1, width - std::max(VisibleWidth(first), VisibleWidth(cont)));
      const int avail_cells = avail_w - static_cast<int>(cols * 3 + 1);
      if (avail_cells < static_cast<int>(cols)) {
        EmitCompactTable(cols, first, cont, avail_w);
      } else {
        EmitBoxedTable(cols, first, cont,
                       SolveTableWidths(cols, avail_w, avail_cells));
      }
    }
    rows.clear();
    aligns.clear();
    header_rows = 0;
  }
  void AppendInline(std::string_view text) {
    if (in_code) {
      code_buf.append(text);
      return;
    }
    std::string p = ExpandTabs(text);
    if (inline_code > 0) {
      p = theme->Fg(ThemeToken::kMdCode, p);
    } else {
      if (bold > 0) p = theme->Bold(p);
      if (italic > 0) p = theme->Italic(p);
      if (strike > 0) p = theme->Strikethrough(p);
    }
    (in_link ? link_label : (in_cell ? cur_cell : cur_block)) += p;
  }
};

int OnEnterBlock(MD_BLOCKTYPE type, void* detail, void* ud) {
  auto* c = static_cast<MdCtx*>(ud);
  switch (type) {
    case MD_BLOCK_QUOTE:
      c->FlushParagraph();
      c->EnsureBlank();
      c->quote_has_lines.push_back(false);
      ++c->quote_depth;
      break;
    case MD_BLOCK_UL:
      c->EnterList(false, 1U);
      break;
    case MD_BLOCK_OL: {
      const auto* ol = static_cast<const MD_BLOCK_OL_DETAIL*>(detail);
      c->EnterList(true, ol ? ol->start : 1U);
      break;
    }
    case MD_BLOCK_LI: {
      c->FlushParagraph();
      const auto* li = static_cast<const MD_BLOCK_LI_DETAIL*>(detail);
      std::string b =
          (!c->lists.empty() && c->lists.back().ordered)
              ? (std::to_string(c->lists.back().next_index++) + ". ")
              : std::string{"- "};
      if (li && li->is_task != 0) {
        b += (li->task_mark == 'x' || li->task_mark == 'X') ? "[x] " : "[ ] ";
      }
      if (!c->lists.empty()) c->lists.back().marker_w = VisibleWidth(b);
      c->list_marker = c->theme->Fg(ThemeToken::kMdListBullet, b);
      c->pending_marker = true;
      break;
    }
    case MD_BLOCK_HR: {
      c->FlushParagraph();
      c->EnsureBlank();
      const auto pre = c->ConsumePrefixes().first;
      c->Push(pre + c->theme->Fg(ThemeToken::kMdHr,
                                 RepeatRule(std::clamp(
                                     c->width - VisibleWidth(pre), 1, 80))));
      break;
    }
    case MD_BLOCK_H: {
      c->FlushParagraph();
      c->EnsureBlank();
      const auto* h = static_cast<const MD_BLOCK_H_DETAIL*>(detail);
      c->heading_level = h ? static_cast<int>(h->level) : 1;
      break;
    }
    case MD_BLOCK_CODE: {
      c->FlushParagraph();
      c->EnsureBlank();
      c->in_code = true;
      c->code_buf.clear();
      c->code_lang.clear();
      if (const auto* cd = static_cast<const MD_BLOCK_CODE_DETAIL*>(detail);
          cd && cd->lang.text && cd->lang.size > 0) {
        c->code_lang.assign(cd->lang.text, cd->lang.size);
      }
      break;
    }
    case MD_BLOCK_P:
      if (c->lists.empty() || !c->pending_marker) c->EnsureBlank();
      break;
    case MD_BLOCK_TABLE:
      c->FlushParagraph();
      c->EnsureBlank();
      c->in_table = true;
      c->in_thead = false;
      c->header_rows = 0;
      c->aligns.clear();
      c->rows.clear();
      break;
    case MD_BLOCK_THEAD:
    case MD_BLOCK_TBODY:
      c->in_thead = type == MD_BLOCK_THEAD;
      break;
    case MD_BLOCK_TR:
      c->cur_row.clear();
      break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD: {
      c->in_cell = true;
      c->cur_cell.clear();
      const std::size_t col = c->cur_row.size();
      if (c->aligns.size() <= col) c->aligns.resize(col + 1, MD_ALIGN_DEFAULT);
      if (const auto* td = static_cast<const MD_BLOCK_TD_DETAIL*>(detail);
          td && td->align != MD_ALIGN_DEFAULT) {
        c->aligns[col] = td->align;
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

int OnLeaveBlock(MD_BLOCKTYPE type, void*, void* ud) {
  auto* c = static_cast<MdCtx*>(ud);
  switch (type) {
    case MD_BLOCK_QUOTE:
      c->FlushParagraph();
      if (!c->quote_has_lines.empty()) c->quote_has_lines.pop_back();
      if (c->quote_depth > 0) --c->quote_depth;
      break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
      c->FlushParagraph();
      if (!c->lists.empty()) c->lists.pop_back();
      break;
    case MD_BLOCK_LI:
      c->FlushParagraph();
      c->FlushEmptyBullet();
      break;
    case MD_BLOCK_H:
      c->FlushParagraph();
      c->heading_level = 0;
      break;
    case MD_BLOCK_CODE:
      c->FlushCode();
      c->in_code = false;
      break;
    case MD_BLOCK_P:
      c->FlushParagraph();
      break;
    case MD_BLOCK_TABLE:
      c->FlushTable();
      c->in_table = c->in_thead = false;
      break;
    case MD_BLOCK_THEAD:
      c->in_thead = false;
      break;
    case MD_BLOCK_TR:
      if (c->in_thead) ++c->header_rows;
      c->rows.push_back(std::move(c->cur_row));
      c->cur_row.clear();
      break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
      c->cur_row.push_back(std::move(c->cur_cell));
      c->cur_cell.clear();
      c->in_cell = false;
      break;
    default:
      break;
  }
  return 0;
}

int OnSpan(MD_SPANTYPE type, void* detail, void* ud, bool enter) {
  auto* c = static_cast<MdCtx*>(ud);
  auto adj = [&](int& d) { d = enter ? d + 1 : std::max(0, d - 1); };
  switch (type) {
    case MD_SPAN_EM:
      adj(c->italic);
      break;
    case MD_SPAN_STRONG:
      adj(c->bold);
      break;
    case MD_SPAN_DEL:
      adj(c->strike);
      break;
    case MD_SPAN_CODE:
      adj(c->inline_code);
      break;
    case MD_SPAN_A:
      if (enter) {
        c->in_link = true;
        c->link_label.clear();
        c->link_url.clear();
        if (const auto* a = static_cast<const MD_SPAN_A_DETAIL*>(detail);
            a && a->href.text && a->href.size > 0) {
          c->link_url.assign(a->href.text, a->href.size);
        }
      } else {
        c->in_link = false;
        const std::string url = SanitizeOsc8Url(c->link_url);
        const std::string st = ApplyStyleWithRestore(
            c->link_label.empty() ? url : c->link_label,
            c->theme->FgSgr(ThemeToken::kMdLink) + "\x1b[4m");
        std::string fmt;
        if (c->opts->hyperlinks && !url.empty()) {
          fmt = "\x1b]8;;" + url + "\x07" + st + "\x1b]8;;\x07";
        } else {
          const std::string rl = StripAnsi(c->link_label);
          const std::string_view cmp = url.starts_with("mailto:")
                                           ? std::string_view{url}.substr(7)
                                           : url;
          fmt = (url.empty() || rl.empty() || rl == url || rl == cmp)
                    ? st
                    : (st +
                       c->theme->Fg(ThemeToken::kMdLinkUrl, " (" + url + ")"));
        }
        (c->in_cell ? c->cur_cell : c->cur_block) += fmt;
        c->link_label.clear();
        c->link_url.clear();
      }
      break;
    default:
      break;
  }
  return 0;
}

}  // namespace

std::vector<std::string> RenderMarkdownLines(
    std::string_view markdown, int width, const Theme& theme,
    const MarkdownRenderOptions& options) {
  width = std::max(1, width);
  if (markdown.empty()) return {};
  MdCtx ctx{.width = width, .theme = &theme, .opts = &options};
  MD_PARSER parser{};
  parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS |
                 MD_FLAG_PERMISSIVEAUTOLINKS;
  parser.enter_block = OnEnterBlock;
  parser.leave_block = OnLeaveBlock;
  parser.enter_span = [](MD_SPANTYPE t, void* d, void* u) {
    return OnSpan(t, d, u, true);
  };
  parser.leave_span = [](MD_SPANTYPE t, void* d, void* u) {
    return OnSpan(t, d, u, false);
  };
  parser.text = [](MD_TEXTTYPE t, const MD_CHAR* s, MD_SIZE sz, void* u) {
    auto* c = static_cast<MdCtx*>(u);
    if (t == MD_TEXT_SOFTBR) {
      c->in_code ? c->code_buf.push_back('\n') : c->AppendInline(" ");
    } else if (t == MD_TEXT_BR) {
      c->in_code ? c->code_buf.push_back('\n') : c->AppendInline("\n");
    } else {
      c->AppendInline({s, static_cast<std::size_t>(sz)});
    }
    return 0;
  };
  if (md_parse(markdown.data(), static_cast<MD_SIZE>(markdown.size()), &parser,
               &ctx) != 0) {
    return WrapAnsiText(markdown, width);
  }
  ctx.FlushParagraph();
  while (!ctx.lines.empty() && ctx.lines.front().empty()) {
    ctx.lines.erase(ctx.lines.begin());
  }
  while (!ctx.lines.empty() && ctx.lines.back().empty()) ctx.lines.pop_back();
  return ctx.lines;
}

}  // namespace pike::tui
