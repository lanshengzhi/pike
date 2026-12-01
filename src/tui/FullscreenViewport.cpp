#include "FullscreenViewport.hpp"

#include "DifferentialRenderer.hpp"
#include "InlineImage.hpp"
#include "TextLayout.hpp"

#include <utf8proc.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

struct DisplayGrapheme {
  std::size_t begin{0};
  std::size_t end{0};
  int width{0};
  utf8proc_int32_t first_cp{-1};
};

DisplayGrapheme NextDisplayGrapheme(std::string_view text, std::size_t pos) {
  DisplayGrapheme g{.begin = pos, .end = pos, .width = 0, .first_cp = -1};
  if (pos >= text.size()) {
    return g;
  }
  const utf8proc_ssize_t len = utf8proc_iterate(
      reinterpret_cast<const utf8proc_uint8_t*>(text.data() + pos),
      static_cast<utf8proc_ssize_t>(text.size() - pos), &g.first_cp);
  if (len <= 0 || g.first_cp < 0) {
    return {.begin = pos,
            .end = pos + 1,
            .width = 1,
            .first_cp = static_cast<unsigned char>(text[pos])};
  }
  std::size_t cur = pos + static_cast<std::size_t>(len);
  utf8proc_int32_t prev_cp = g.first_cp;
  utf8proc_int32_t state = 0;
  while (cur < text.size() && text[cur] != '\x1b' && text[cur] != '\n' &&
         text[cur] != '\r') {
    utf8proc_int32_t next_cp = -1;
    const utf8proc_ssize_t next_len = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(text.data() + cur),
        static_cast<utf8proc_ssize_t>(text.size() - cur), &next_cp);
    if (next_len <= 0 || next_cp < 0 ||
        utf8proc_grapheme_break_stateful(prev_cp, next_cp, &state)) {
      break;
    }
    cur += static_cast<std::size_t>(next_len);
    prev_cp = next_cp;
  }
  g.end = cur;
  g.width = VisibleWidth(text.substr(g.begin, g.end - g.begin));
  return g;
}

enum class WordCellClass : std::uint8_t {
  kSpace = 0,
  kWord,
  kPunct,
};

bool IsUtf8SpaceCodepoint(utf8proc_int32_t cp) {
  if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\v' ||
      cp == '\f') {
    return true;
  }
  const utf8proc_category_t cat = utf8proc_category(cp);
  return cat == UTF8PROC_CATEGORY_ZS || cat == UTF8PROC_CATEGORY_ZL ||
         cat == UTF8PROC_CATEGORY_ZP;
}

WordCellClass ClassifyGrapheme(std::string_view grapheme, utf8proc_int32_t cp) {
  if (grapheme.size() == 1) {
    const unsigned char c = static_cast<unsigned char>(grapheme[0]);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      return WordCellClass::kSpace;
    }
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '_') {
      return WordCellClass::kWord;
    }
    return WordCellClass::kPunct;
  }
  if (IsUtf8SpaceCodepoint(cp)) {
    return WordCellClass::kSpace;
  }
  const utf8proc_category_t cat = utf8proc_category(cp);
  if (cat == UTF8PROC_CATEGORY_LU || cat == UTF8PROC_CATEGORY_LL ||
      cat == UTF8PROC_CATEGORY_LT || cat == UTF8PROC_CATEGORY_LM ||
      cat == UTF8PROC_CATEGORY_LO || cat == UTF8PROC_CATEGORY_ND ||
      cat == UTF8PROC_CATEGORY_NL || cat == UTF8PROC_CATEGORY_NO ||
      cat == UTF8PROC_CATEGORY_PC) {
    return WordCellClass::kWord;
  }
  return WordCellClass::kPunct;
}

void AppendLowercaseUtf8(std::string_view text, std::string& out) {
  std::size_t pos = 0;
  while (pos < text.size()) {
    const unsigned char raw = static_cast<unsigned char>(text[pos]);
    if (raw < 0x80) {
      out.push_back(static_cast<char>(std::tolower(raw)));
      ++pos;
      continue;
    }
    utf8proc_int32_t cp = -1;
    const utf8proc_ssize_t len = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(text.data() + pos),
        static_cast<utf8proc_ssize_t>(text.size() - pos), &cp);
    if (len <= 0 || cp < 0) {
      out.push_back(text[pos++]);
      continue;
    }
    std::array<utf8proc_uint8_t, 4> buf{};
    const utf8proc_ssize_t enc_len =
        utf8proc_encode_char(utf8proc_tolower(cp), buf.data());
    if (enc_len > 0) {
      out.append(reinterpret_cast<const char*>(buf.data()),
                 static_cast<std::size_t>(enc_len));
    } else {
      out.append(text.substr(pos, static_cast<std::size_t>(len)));
    }
    pos += static_cast<std::size_t>(len);
  }
}

std::string NormalizeSearchQuery(std::string_view query) {
  std::string out;
  out.reserve(query.size());
  bool pending_space = false;
  std::size_t pos = 0;
  while (pos < query.size()) {
    const DisplayGrapheme g = NextDisplayGrapheme(query, pos);
    if (IsUtf8SpaceCodepoint(g.first_cp)) {
      if (!out.empty()) {
        pending_space = true;
      }
    } else {
      if (pending_space) {
        out.push_back(' ');
        pending_space = false;
      }
      AppendLowercaseUtf8(query.substr(g.begin, g.end - g.begin), out);
    }
    pos = g.end;
  }
  return out;
}

bool IsPrintableAsciiLine(std::string_view line) {
  return std::all_of(line.begin(), line.end(), [](char ch) {
    const unsigned char u = static_cast<unsigned char>(ch);
    return u >= 0x20 && u <= 0x7E;
  });
}

std::string RepeatHorizontalRule(int count) {
  std::string out;
  if (count > 0) {
    out.reserve(static_cast<std::size_t>(count) * 3);
    for (int i = 0; i < count; ++i) {
      out += "─";
    }
  }
  return out;
}

std::string TailFitToWidth(std::string_view text, int max_width) {
  if (max_width <= 0) {
    return {};
  }
  const int w = VisibleWidth(text);
  if (w <= max_width) {
    return std::string{text};
  }
  return SliceByColumn(text, w - max_width, w).text;
}

struct ScrollbarThumb {
  int top{0};
  int height{0};
};

ScrollbarThumb ComputeScrollbarThumb(int transcript_h, int total_transcript,
                                     int scroll_top, int max_top) {
  ScrollbarThumb thumb{.top = 0, .height = transcript_h};
  if (total_transcript <= transcript_h || transcript_h <= 0 || max_top <= 0) {
    return thumb;
  }
  thumb.height = std::max(
      1, static_cast<int>(
             std::lround((static_cast<double>(transcript_h) * transcript_h) /
                         static_cast<double>(total_transcript))));
  if (transcript_h > 1) {
    thumb.height = std::min(thumb.height, transcript_h - 1);
  }
  const int track_range = std::max(1, transcript_h - thumb.height);
  thumb.top = static_cast<int>(std::lround(
      (static_cast<double>(scroll_top) / static_cast<double>(max_top)) *
      static_cast<double>(track_range)));
  return thumb;
}

std::string FormatScrollbarCell(const Theme* theme, bool on_thumb) {
  const char* glyph = on_thumb ? "┃" : "│";
  if (theme == nullptr) {
    return glyph;
  }
  return theme->Fg(
      on_thumb ? ThemeToken::kScrollbarThumb : ThemeToken::kScrollbarTrack,
      glyph);
}

std::string StyleSearchMatch(std::string_view plain_text, bool current,
                             const Theme* theme) {
  if (theme == nullptr) {
    return current ? ("\x1b[1;7m" + std::string{plain_text} + "\x1b[22;27m")
                   : ("\x1b[4m" + std::string{plain_text} + "\x1b[24m");
  }
  const std::string base = theme->BgSgr(ThemeToken::kSearchMatchBg) +
                           theme->FgSgr(ThemeToken::kSearchMatchText);
  if (current) {
    return base + "\x1b[1;7m" + std::string{plain_text} + "\x1b[22;27m\x1b[0m";
  }
  return base + "\x1b[4m" + std::string{plain_text} + "\x1b[24m\x1b[0m";
}

struct RowHighlightRange {
  int start_col{0};
  int end_col{0};
  bool current{false};
};

}  // namespace

void FullscreenViewport::SetEnabled(bool enabled) {
  enabled_ = enabled;
  if (!enabled_) {
    ResetInteraction();
  }
}

void FullscreenViewport::ResetInteraction() {
  CloseSearch();
  ClearFlashMessage();
  EndScrollbarDrag();
  ClearSelection();
}

void FullscreenViewport::ScrollBy(int delta_lines) {
  if (!enabled_) {
    return;
  }
  const int max_top = max_scroll_top();
  scroll_top_ = std::clamp(scroll_top_ + delta_lines, 0, max_top);
  follow_end_ = (scroll_top_ >= max_top);
}

void FullscreenViewport::ScrollPage(int direction) {
  const int step = std::max(1, last_transcript_height_ - 2);
  ScrollBy(direction * step);
}

void FullscreenViewport::ScrollHalfPage(int direction) {
  const int step = std::max(1, last_transcript_height_ / 2);
  ScrollBy(direction * step);
}

void FullscreenViewport::ScrollTo(int target_row, bool disable_follow) {
  if (!enabled_) {
    return;
  }
  const int max_top = max_scroll_top();
  scroll_top_ = std::clamp(target_row, 0, max_top);
  follow_end_ = !disable_follow && (scroll_top_ >= max_top);
}

int FullscreenViewport::max_scroll_top() const noexcept {
  const int total = static_cast<int>(last_transcript_lines_.size());
  return std::max(0, total - std::max(1, last_transcript_height_));
}

std::optional<int> FullscreenViewport::DocumentRowAt(
    int screen_y) const noexcept {
  if (!enabled_ || screen_y < 0 || screen_y >= last_transcript_height_) {
    return std::nullopt;
  }
  const int doc_row = scroll_top_ + screen_y;
  if (doc_row < 0 ||
      doc_row >= static_cast<int>(last_transcript_lines_.size())) {
    return std::nullopt;
  }
  return doc_row;
}

void FullscreenViewport::ScrollToTop() {
  if (!enabled_) {
    return;
  }
  scroll_top_ = 0;
  follow_end_ = (static_cast<int>(last_transcript_lines_.size()) <=
                 std::max(1, last_transcript_height_));
}

void FullscreenViewport::ScrollToBottom() {
  if (!enabled_) {
    return;
  }
  scroll_top_ = max_scroll_top();
  follow_end_ = true;
}

void FullscreenViewport::SetFlashMessage(std::string message) {
  flash_message_ = std::move(message);
}

void FullscreenViewport::ClearFlashMessage() { flash_message_.clear(); }

bool FullscreenViewport::IsOnScrollbar(int screen_x,
                                       int screen_y) const noexcept {
  return enabled_ && last_scrollbar_shown_ && screen_x == width_ - 1 &&
         screen_y >= 0 && screen_y < last_transcript_height_;
}

bool FullscreenViewport::IsPointInSearchBox(int screen_x,
                                            int screen_y) const noexcept {
  const SearchBoxRect& r = search_.box_rect;
  return search_.active && r.visible && screen_x >= r.col &&
         screen_x < r.col + r.width && screen_y >= r.row &&
         screen_y < r.row + r.height;
}

int FullscreenViewport::SearchNavDirectionAt(int screen_x,
                                             int screen_y) const noexcept {
  const SearchBoxRect& r = search_.box_rect;
  if (!search_.active || !r.visible || screen_y != r.row + 2) {
    return 0;
  }
  if (r.prev_btn_start >= 0 && screen_x >= r.prev_btn_start &&
      screen_x < r.prev_btn_end) {
    return -1;
  }
  if (r.next_btn_start >= 0 && screen_x >= r.next_btn_start &&
      screen_x < r.next_btn_end) {
    return 1;
  }
  return 0;
}

void FullscreenViewport::BeginSelection(int screen_x, int screen_y) {
  if (!enabled_ || screen_y < 0 || screen_y >= last_transcript_height_) {
    selection_.active = false;
    return;
  }
  const int doc_row = scroll_top_ + screen_y;
  selection_ = TextSelection{
      .active = true,
      .anchor_row = doc_row,
      .anchor_col = std::max(0, screen_x),
      .focus_row = doc_row,
      .focus_col = std::max(0, screen_x),
  };
}

void FullscreenViewport::UpdateSelection(int screen_x, int screen_y) {
  if (!selection_.active) {
    return;
  }
  const int clamped_y =
      std::clamp(screen_y, 0, std::max(0, last_transcript_height_ - 1));
  selection_.focus_row = scroll_top_ + clamped_y;
  selection_.focus_col = std::max(0, screen_x);
}

bool FullscreenViewport::SelectWordAt(int screen_x, int screen_y) {
  selection_.active = false;
  if (!enabled_ || screen_x < 0 || screen_y < 0 ||
      screen_y >= last_transcript_height_) {
    return false;
  }
  const int doc_row = scroll_top_ + screen_y;
  if (doc_row < 0 ||
      doc_row >= static_cast<int>(last_transcript_lines_.size())) {
    return false;
  }
  const std::string& raw =
      last_transcript_lines_[static_cast<std::size_t>(doc_row)];
  if (IsImageLine(raw)) {
    return false;
  }
  const std::string plain = StripAnsi(raw);
  struct CellSpan {
    int start_col{0};
    int end_col{0};
    WordCellClass cls{WordCellClass::kSpace};
  };
  std::vector<CellSpan> cells;
  int col = 0;
  std::size_t pos = 0;
  int hit_idx = -1;
  while (pos < plain.size()) {
    const DisplayGrapheme g = NextDisplayGrapheme(plain, pos);
    const std::string_view cluster =
        std::string_view{plain}.substr(g.begin, g.end - g.begin);
    if (g.width > 0) {
      const int next_col = col + g.width;
      if (screen_x >= col && screen_x < next_col) {
        hit_idx = static_cast<int>(cells.size());
      }
      cells.push_back(CellSpan{
          .start_col = col,
          .end_col = next_col,
          .cls = ClassifyGrapheme(cluster, g.first_cp),
      });
      col = next_col;
    }
    pos = g.end;
  }
  if (hit_idx < 0) {
    return false;
  }
  const WordCellClass target_cls = cells[static_cast<std::size_t>(hit_idx)].cls;
  int left_idx = hit_idx;
  while (left_idx > 0 &&
         cells[static_cast<std::size_t>(left_idx) - 1].cls == target_cls) {
    --left_idx;
  }
  int right_idx = hit_idx;
  while (right_idx + 1 < static_cast<int>(cells.size()) &&
         cells[static_cast<std::size_t>(right_idx) + 1].cls == target_cls) {
    ++right_idx;
  }
  selection_ = TextSelection{
      .active = true,
      .anchor_row = doc_row,
      .anchor_col = cells[static_cast<std::size_t>(left_idx)].start_col,
      .focus_row = doc_row,
      .focus_col = cells[static_cast<std::size_t>(right_idx)].end_col,
  };
  return selection_.HasRange();
}

bool FullscreenViewport::SelectLineAt(int screen_y) {
  selection_.active = false;
  if (!enabled_ || screen_y < 0 || screen_y >= last_transcript_height_) {
    return false;
  }
  const int doc_row = scroll_top_ + screen_y;
  if (doc_row < 0 ||
      doc_row >= static_cast<int>(last_transcript_lines_.size())) {
    return false;
  }
  const std::string& raw =
      last_transcript_lines_[static_cast<std::size_t>(doc_row)];
  if (IsImageLine(raw)) {
    return false;
  }
  const int line_w = VisibleWidth(raw);
  if (line_w <= 0) {
    return false;
  }
  selection_ = TextSelection{
      .active = true,
      .anchor_row = doc_row,
      .anchor_col = 0,
      .focus_row = doc_row,
      .focus_col = line_w,
  };
  return true;
}

std::optional<std::string> FullscreenViewport::FinishSelection() {
  if (!selection_.HasRange()) {
    selection_.active = false;
    return std::nullopt;
  }
  return SelectedText();
}

void FullscreenViewport::ClearSelection() { selection_.active = false; }

std::optional<std::string> FullscreenViewport::SelectedText() const {
  if (!selection_.HasRange() || last_transcript_lines_.empty()) {
    return std::nullopt;
  }
  int r0 = selection_.anchor_row;
  int c0 = selection_.anchor_col;
  int r1 = selection_.focus_row;
  int c1 = selection_.focus_col;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) {
    std::swap(r0, r1);
    std::swap(c0, c1);
  }
  const int total = static_cast<int>(last_transcript_lines_.size());
  r0 = std::clamp(r0, 0, total - 1);
  r1 = std::clamp(r1, 0, total - 1);

  std::string out;
  for (int r = r0; r <= r1; ++r) {
    if (r > r0) {
      out.push_back('\n');
    }
    const std::string& raw =
        last_transcript_lines_[static_cast<std::size_t>(r)];
    const int start_col = (r == r0) ? std::max(0, c0) : 0;
    const int end_col = (r == r1) ? std::max(start_col, c1)
                                  : std::max(width_, VisibleWidth(raw));
    std::string piece = StripAnsi(SliceByColumn(raw, start_col, end_col).text);
    while (!piece.empty() && piece.back() == ' ') {
      piece.pop_back();
    }
    out += piece;
  }
  if (out.empty()) {
    return std::nullopt;
  }
  return out;
}

std::string FullscreenViewport::ApplySelectionHighlight(
    std::string_view line, int doc_row, const TextSelection& sel, int max_width,
    const Theme* theme) {
  if (!sel.HasRange()) {
    return std::string{line};
  }
  int r0 = sel.anchor_row;
  int c0 = sel.anchor_col;
  int r1 = sel.focus_row;
  int c1 = sel.focus_col;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) {
    std::swap(r0, r1);
    std::swap(c0, c1);
  }
  if (doc_row < r0 || doc_row > r1) {
    return std::string{line};
  }
  const int start_col = (doc_row == r0) ? std::max(0, c0) : 0;
  const int end_col =
      (doc_row == r1) ? std::clamp(c1, start_col, max_width) : max_width;
  if (end_col <= start_col) {
    return std::string{line};
  }
  const SlicedSegment left = SliceByColumn(line, 0, start_col);
  const SlicedSegment mid = SliceByColumn(line, start_col, end_col);
  const SlicedSegment right = SliceByColumn(line, end_col, max_width);
  const std::string plain_mid = StripAnsi(mid.text);
  const std::string highlighted =
      theme != nullptr
          ? theme->Bg(ThemeToken::kSelectedBg, theme->Inverse(plain_mid))
          : ("\x1b[7m" + plain_mid + "\x1b[27m");
  return left.text + highlighted + right.text;
}

std::string FullscreenViewport::MatchKey(const SearchMatch& match) {
  if (match.segments.empty()) {
    return {};
  }
  const SearchSegment& first = match.segments.front();
  const SearchSegment& last = match.segments.back();
  return std::to_string(first.row) + ":" + std::to_string(first.start_col) +
         ":" + std::to_string(last.row) + ":" + std::to_string(last.end_col);
}

std::string FullscreenViewport::ApplySearchHighlightsForRow(
    std::string_view line, int doc_row, const std::vector<SearchMatch>& matches,
    int selected_index, int max_width, const Theme* theme) {
  if (matches.empty() || selected_index < 0 || max_width <= 0) {
    return std::string{line};
  }
  const auto it = std::lower_bound(matches.begin(), matches.end(), doc_row,
                                   [](const SearchMatch& m, int row) {
                                     return m.segments.empty() ||
                                            m.segments.back().row < row;
                                   });
  std::vector<RowHighlightRange> ranges;
  for (auto cur = it; cur != matches.end(); ++cur) {
    if (cur->segments.empty() || cur->segments.front().row > doc_row) {
      break;
    }
    const bool is_current =
        (static_cast<int>(cur - matches.begin()) == selected_index);
    for (const SearchSegment& seg : cur->segments) {
      if (seg.row != doc_row) {
        continue;
      }
      const int s = std::clamp(seg.start_col, 0, max_width);
      const int e = std::clamp(seg.end_col, 0, max_width);
      if (e > s) {
        ranges.push_back(RowHighlightRange{
            .start_col = s, .end_col = e, .current = is_current});
      }
    }
  }
  if (ranges.empty()) {
    return std::string{line};
  }
  std::sort(ranges.begin(), ranges.end(),
            [](const RowHighlightRange& a, const RowHighlightRange& b) {
              return a.start_col > b.start_col;
            });
  std::string out{line};
  for (const RowHighlightRange& r : ranges) {
    const int full_w = VisibleWidth(out);
    const int capped_w = std::min(max_width, full_w);
    const int s = std::min(r.start_col, capped_w);
    const int e = std::min(r.end_col, capped_w);
    if (e <= s) {
      continue;
    }
    const SlicedSegment left = SliceByColumn(out, 0, s);
    const SlicedSegment mid = SliceByColumn(out, s, e);
    const SlicedSegment right = SliceByColumn(out, e, full_w);
    out = left.text + StyleSearchMatch(StripAnsi(mid.text), r.current, theme) +
          right.text;
  }
  return out;
}

void FullscreenViewport::AppendSearchSeparator(SearchCorpus& corpus,
                                               bool& pending_separator) {
  if (!pending_separator) {
    return;
  }
  corpus.text.push_back(' ');
  pending_separator = false;
}

void FullscreenViewport::IndexAsciiSearchLine(std::string_view plain, int row,
                                              SearchCorpus& corpus,
                                              bool& pending_separator) {
  std::size_t idx = 0;
  int col = 0;
  while (idx < plain.size()) {
    if (plain[idx] == ' ') {
      if (!corpus.text.empty()) {
        pending_separator = true;
      }
      ++col;
      ++idx;
      continue;
    }
    std::size_t end = idx + 1;
    while (end < plain.size() && plain[end] != ' ') {
      ++end;
    }
    AppendSearchSeparator(corpus, pending_separator);
    const std::size_t text_start = corpus.text.size();
    for (std::size_t k = idx; k < end; ++k) {
      corpus.text.push_back(static_cast<char>(
          std::tolower(static_cast<unsigned char>(plain[k]))));
    }
    const std::size_t text_end = corpus.text.size();
    const int len = static_cast<int>(end - idx);
    corpus.spans.push_back(SearchSourceSpan{
        .text_start = text_start,
        .text_end = text_end,
        .row = row,
        .start_col = col,
        .end_col = col + len,
        .linear_columns = true,
    });
    col += len;
    idx = end;
  }
}

void FullscreenViewport::IndexUtf8SearchLine(std::string_view plain, int row,
                                             SearchCorpus& corpus,
                                             bool& pending_separator) {
  std::size_t pos = 0;
  int col = 0;
  while (pos < plain.size()) {
    const DisplayGrapheme g = NextDisplayGrapheme(plain, pos);
    const std::string_view cluster = plain.substr(g.begin, g.end - g.begin);
    if (IsUtf8SpaceCodepoint(g.first_cp)) {
      if (!corpus.text.empty()) {
        pending_separator = true;
      }
      col += g.width;
      pos = g.end;
      continue;
    }
    AppendSearchSeparator(corpus, pending_separator);
    const std::size_t text_start = corpus.text.size();
    AppendLowercaseUtf8(cluster, corpus.text);
    const std::size_t text_end = corpus.text.size();
    corpus.spans.push_back(SearchSourceSpan{
        .text_start = text_start,
        .text_end = text_end,
        .row = row,
        .start_col = col,
        .end_col = col + g.width,
        .linear_columns = false,
    });
    col += g.width;
    pos = g.end;
  }
}

std::vector<FullscreenViewport::SearchMatch>
FullscreenViewport::FindCorpusMatches(const SearchCorpus& corpus,
                                      std::string_view norm_query) {
  std::vector<SearchMatch> matches;
  if (norm_query.empty() || corpus.text.empty()) {
    return matches;
  }
  std::size_t span_idx = 0;
  std::size_t pos = 0;
  while (pos <= corpus.text.size()) {
    const std::size_t found = corpus.text.find(norm_query, pos);
    if (found == std::string::npos) {
      break;
    }
    const std::size_t match_end = found + norm_query.size();
    while (span_idx < corpus.spans.size() &&
           corpus.spans[span_idx].text_end <= found) {
      ++span_idx;
    }
    SearchMatch m;
    for (std::size_t idx = span_idx; idx < corpus.spans.size(); ++idx) {
      const auto& sp = corpus.spans[idx];
      if (sp.text_start >= match_end) {
        break;
      }
      if (sp.text_end <= found) {
        continue;
      }
      const int start_col =
          sp.linear_columns
              ? sp.start_col + static_cast<int>(std::max(found, sp.text_start) -
                                                sp.text_start)
              : sp.start_col;
      const int end_col =
          sp.linear_columns
              ? sp.start_col +
                    static_cast<int>(std::min(match_end, sp.text_end) -
                                     sp.text_start)
              : sp.end_col;
      if (!m.segments.empty() && m.segments.back().row == sp.row &&
          start_col <= m.segments.back().end_col) {
        m.segments.back().end_col =
            std::max(m.segments.back().end_col, end_col);
      } else {
        m.segments.push_back(SearchSegment{
            .row = sp.row, .start_col = start_col, .end_col = end_col});
      }
    }
    while (span_idx < corpus.spans.size() &&
           corpus.spans[span_idx].text_end <= match_end) {
      ++span_idx;
    }
    if (!m.segments.empty()) {
      matches.push_back(std::move(m));
    }
    pos = match_end;
  }
  return matches;
}

void FullscreenViewport::ScrollScrollbarToPointer(int screen_y) {
  const int total = static_cast<int>(last_transcript_lines_.size());
  const int viewport_h = std::max(1, last_transcript_height_);
  const int max_top = max_scroll_top();
  if (total <= viewport_h || max_top <= 0) {
    return;
  }
  const ScrollbarThumb thumb =
      ComputeScrollbarThumb(viewport_h, total, scroll_top_, max_top);
  const int max_thumb_offset = std::max(0, viewport_h - thumb.height);
  const int thumb_offset =
      std::clamp(screen_y - scrollbar_grab_offset_, 0, max_thumb_offset);
  const int target = max_thumb_offset == 0
                         ? 0
                         : static_cast<int>(std::lround(
                               (static_cast<double>(thumb_offset) /
                                static_cast<double>(max_thumb_offset)) *
                               static_cast<double>(max_top)));
  ScrollTo(target);
}

bool FullscreenViewport::BeginScrollbarDrag(int screen_x, int screen_y) {
  if (!IsOnScrollbar(screen_x, screen_y)) {
    return false;
  }
  ClearSelection();
  scrollbar_dragging_ = true;
  const int total = static_cast<int>(last_transcript_lines_.size());
  const int viewport_h = std::max(1, last_transcript_height_);
  const int max_top = max_scroll_top();
  if (total <= viewport_h || max_top <= 0) {
    scrollbar_grab_offset_ = 0;
    return true;
  }
  const ScrollbarThumb thumb =
      ComputeScrollbarThumb(viewport_h, total, scroll_top_, max_top);
  const bool on_thumb =
      (screen_y >= thumb.top && screen_y < thumb.top + thumb.height);
  scrollbar_grab_offset_ =
      on_thumb ? (screen_y - thumb.top) : (thumb.height / 2);
  if (!on_thumb) {
    ScrollScrollbarToPointer(screen_y);
  }
  return true;
}

void FullscreenViewport::UpdateScrollbarDrag(int screen_y) {
  if (!scrollbar_dragging_) {
    return;
  }
  ScrollScrollbarToPointer(screen_y);
}

void FullscreenViewport::EndScrollbarDrag() {
  scrollbar_dragging_ = false;
  scrollbar_grab_offset_ = 0;
}

void FullscreenViewport::OpenSearch(std::string prev_key_label,
                                    std::string next_key_label) {
  if (!enabled_) {
    return;
  }
  search_ = SearchState{};
  search_.active = true;
  search_.prev_key_label = prev_key_label.empty() ? std::string{"Unbound"}
                                                  : std::move(prev_key_label);
  search_.next_key_label = next_key_label.empty() ? std::string{"Unbound"}
                                                  : std::move(next_key_label);
  search_.anchor_row = scroll_top_;
}

void FullscreenViewport::CloseSearch() { search_ = SearchState{}; }

void FullscreenViewport::SetSearchQuery(std::string query) {
  if (!search_.active) {
    return;
  }
  if (query == search_.query) {
    return;
  }
  if (search_.selected_index >= 0 &&
      search_.selected_index < static_cast<int>(search_.matches.size()) &&
      !search_.matches[static_cast<std::size_t>(search_.selected_index)]
           .segments.empty()) {
    search_.anchor_row =
        search_.matches[static_cast<std::size_t>(search_.selected_index)]
            .segments.front()
            .row;
  } else {
    search_.anchor_row = scroll_top_;
  }
  search_.query = std::move(query);
  search_.selection_mode = SearchSelectionMode::kQuery;
  RefreshSearch();
}

void FullscreenViewport::NextSearchMatch() {
  if (!search_.active || search_.query.empty()) {
    return;
  }
  search_.selection_mode = SearchSelectionMode::kNext;
  RefreshSearch();
}

void FullscreenViewport::PreviousSearchMatch() {
  if (!search_.active || search_.query.empty()) {
    return;
  }
  search_.selection_mode = SearchSelectionMode::kPrevious;
  RefreshSearch();
}

bool FullscreenViewport::RebuildSearchCorpusIfNeeded() {
  const bool lines_changed =
      !search_.has_corpus || (search_.cached_lines != last_transcript_lines_);
  if (!lines_changed) {
    return false;
  }
  search_.cached_lines = last_transcript_lines_;
  search_.corpus = SearchCorpus{};
  bool pending_separator = false;
  for (int row = 0; row < static_cast<int>(search_.cached_lines.size());
       ++row) {
    const std::string& raw =
        search_.cached_lines[static_cast<std::size_t>(row)];
    if (!IsImageLine(raw)) {
      const std::string plain = StripAnsi(raw);
      if (IsPrintableAsciiLine(plain)) {
        IndexAsciiSearchLine(plain, row, search_.corpus, pending_separator);
      } else {
        IndexUtf8SearchLine(plain, row, search_.corpus, pending_separator);
      }
    }
    if (!search_.corpus.text.empty()) {
      pending_separator = true;
    }
  }
  search_.has_corpus = true;
  return true;
}

void FullscreenViewport::RefreshSearch() {
  if (!search_.active) {
    return;
  }
  const std::string norm = NormalizeSearchQuery(search_.query);
  if (norm.empty()) {
    search_.normalized_query.clear();
    search_.matches.clear();
    search_.selected_index = -1;
    search_.selected_key.clear();
    if (!last_transcript_lines_.empty()) {
      search_.selection_mode = SearchSelectionMode::kRetain;
    }
    return;
  }
  if (last_transcript_lines_.empty()) {
    search_.matches.clear();
    search_.selected_index = -1;
    search_.selected_key.clear();
    return;
  }

  const bool lines_changed = RebuildSearchCorpusIfNeeded();

  const bool query_changed = (norm != search_.normalized_query);
  const bool recomputed = lines_changed || query_changed;
  if (recomputed) {
    search_.normalized_query = norm;
    search_.matches = FindCorpusMatches(search_.corpus, norm);
  }
  if (!recomputed && search_.selection_mode == SearchSelectionMode::kRetain) {
    return;
  }

  const bool should_reveal =
      (search_.selection_mode != SearchSelectionMode::kRetain);
  const int count = static_cast<int>(search_.matches.size());
  int exact_index = search_.selected_index;
  if (recomputed) {
    exact_index = -1;
    if (!search_.selected_key.empty()) {
      for (int i = 0; i < count; ++i) {
        if (MatchKey(search_.matches[static_cast<std::size_t>(i)]) ==
            search_.selected_key) {
          exact_index = i;
          break;
        }
      }
    }
  }

  int next_selected = -1;
  if (count > 0) {
    if (search_.selection_mode == SearchSelectionMode::kQuery) {
      const auto it = std::lower_bound(
          search_.matches.begin(), search_.matches.end(), search_.anchor_row,
          [](const SearchMatch& m, int anchor) {
            return (m.segments.empty() ? 0 : m.segments.front().row) < anchor;
          });
      next_selected = (it != search_.matches.end())
                          ? static_cast<int>(it - search_.matches.begin())
                          : 0;
    } else if (search_.selection_mode == SearchSelectionMode::kNext) {
      const int base = exact_index >= 0
                           ? exact_index
                           : std::min(search_.selected_index, count - 1);
      next_selected = base < 0 ? 0 : (base + 1) % count;
    } else if (search_.selection_mode == SearchSelectionMode::kPrevious) {
      const int base = exact_index >= 0
                           ? exact_index
                           : std::min(search_.selected_index, count - 1);
      next_selected = base < 0 ? (count - 1) : (base - 1 + count) % count;
    } else {
      next_selected = exact_index >= 0
                          ? exact_index
                          : std::clamp(search_.selected_index, 0, count - 1);
    }
  }

  search_.selected_index = next_selected;
  search_.selected_key =
      next_selected >= 0
          ? MatchKey(search_.matches[static_cast<std::size_t>(next_selected)])
          : std::string{};
  search_.selection_mode = SearchSelectionMode::kRetain;
  if (should_reveal) {
    RevealActiveSearchMatch();
  }
}

void FullscreenViewport::RevealActiveSearchMatch() {
  if (!search_.active || search_.selected_index < 0 ||
      search_.selected_index >= static_cast<int>(search_.matches.size())) {
    return;
  }
  const int viewport_h = std::max(1, last_transcript_height_);
  const SearchMatch& selected =
      search_.matches[static_cast<std::size_t>(search_.selected_index)];
  if (selected.segments.empty()) {
    return;
  }
  const int first_row = selected.segments.front().row;
  const int last_row = selected.segments.back().row;
  const int visible_bottom = scroll_top_ + viewport_h - 1;
  int target = scroll_top_;
  if (first_row < scroll_top_ || last_row > visible_bottom) {
    target = first_row - viewport_h / 3;
  }
  ScrollTo(target, /*disable_follow=*/true);
}

std::vector<std::string> FullscreenViewport::RenderTranscriptLines(
    int width, int transcript_h,
    const TranscriptRenderCallback& render_transcript) const {
  if (scrollbar_mode_ == ScrollbarMode::kAlways) {
    return render_transcript(std::max(1, width - 1));
  }
  if (scrollbar_mode_ == ScrollbarMode::kNever || width <= 1) {
    return render_transcript(width);
  }
  // Predict scrollbar presence from the previous frame so steady-state
  // rendering calls `render_transcript` once and hits its width cache.
  const bool predicted_sb = last_scrollbar_shown_;
  const int guessed_w = predicted_sb ? (width - 1) : width;
  std::vector<std::string> lines = render_transcript(guessed_w);
  const bool need_sb =
      transcript_h > 0 && static_cast<int>(lines.size()) > transcript_h;
  if (need_sb != predicted_sb) {
    return render_transcript(need_sb ? (width - 1) : width);
  }
  return lines;
}

int FullscreenViewport::ComposeTranscript(
    std::vector<std::string> transcript_lines, int width, int transcript_h,
    const Theme* theme, std::vector<std::string>& screen_out) {
  last_transcript_lines_ = std::move(transcript_lines);
  last_transcript_height_ = transcript_h;
  width_ = width;

  const int total_transcript = static_cast<int>(last_transcript_lines_.size());
  const int max_top = std::max(0, total_transcript - transcript_h);
  if (follow_end_) {
    scroll_top_ = max_top;
  } else {
    scroll_top_ = std::clamp(scroll_top_, 0, max_top);
    if (!search_.active) {
      follow_end_ = (scroll_top_ >= max_top);
    }
  }
  if (search_.active) {
    RefreshSearch();
  }

  const bool show_scrollbar =
      transcript_h > 0 && (scrollbar_mode_ == ScrollbarMode::kAlways ||
                           (scrollbar_mode_ == ScrollbarMode::kAuto &&
                            total_transcript > transcript_h));
  last_scrollbar_shown_ = show_scrollbar;
  const int content_width = show_scrollbar ? std::max(1, width - 1) : width;
  const ScrollbarThumb thumb =
      show_scrollbar ? ComputeScrollbarThumb(transcript_h, total_transcript,
                                             scroll_top_, max_top)
                     : ScrollbarThumb{};

  for (int y = 0; y < transcript_h; ++y) {
    const int doc_row = scroll_top_ + y;
    std::string line;
    if (doc_row < total_transcript) {
      line = last_transcript_lines_[static_cast<std::size_t>(doc_row)];
      if (!IsImageLine(line)) {
        if (search_.active) {
          line = ApplySearchHighlightsForRow(line, doc_row, search_.matches,
                                             search_.selected_index,
                                             content_width, theme);
        }
        line = ApplySelectionHighlight(line, doc_row, selection_, content_width,
                                       theme);
        if (VisibleWidth(line) > content_width) {
          line = SliceByColumn(line, 0, content_width).text;
        }
      }
    }
    if (show_scrollbar && !IsImageLine(line)) {
      const bool on_thumb = (y >= thumb.top && y < thumb.top + thumb.height);
      line = PadToWidth(line, content_width) +
             FormatScrollbarCell(theme, on_thumb);
    }
    screen_out.push_back(std::move(line));
  }
  return content_width;
}

void FullscreenViewport::CompositeOverlays(std::vector<std::string>& screen,
                                           int width, int height,
                                           int transcript_h, int content_width,
                                           bool overlay_active) {
  search_.box_rect = SearchBoxRect{};
  if (search_.active && !overlay_active && transcript_h > 0 && width > 0 &&
      content_width > 0) {
    const int box_w =
        std::clamp(std::max(32, (width * 2) / 5), 1, content_width);
    const int inner_w = std::max(0, box_w - 2);
    const int right_margin = (content_width >= box_w + 2) ? 1 : 0;
    const int box_col = std::max(0, content_width - box_w - right_margin);
    const int box_row =
        std::clamp(transcript_h >= 5 ? 1 : 0, 0, std::max(0, height - 3));

    std::vector<std::string> box_lines;
    if (box_w == 1) {
      box_lines = {"┌", "│", "└"};
    } else {
      std::string count_str;
      if (!search_.query.empty()) {
        count_str = search_.matches.empty()
                        ? std::string{"No matches"}
                        : (std::to_string(search_.selected_index + 1) + "/" +
                           std::to_string(search_.matches.size()));
      }
      const int result_space = std::max(0, inner_w - 3);
      const std::string visible_result =
          TruncateToWidth(count_str, result_space, "");
      const std::string result_text =
          visible_result.empty() ? std::string{}
                                 : ("\x1b[2m " + visible_result + " \x1b[22m");
      const int input_w = std::max(0, inner_w - VisibleWidth(result_text));
      std::string input_part;
      if (input_w > 0) {
        if (search_.query.empty()) {
          const std::string ph = TruncateToWidth("Find in transcript",
                                                 std::max(0, input_w - 1), "");
          input_part = " " + (ph.empty() ? std::string{}
                                         : ("\x1b[2m" + ph + "\x1b[22m"));
        } else {
          const std::string fitted_q =
              TailFitToWidth(search_.query, std::max(0, input_w - 1));
          input_part = " " + fitted_q;
        }
      }
      input_part =
          PadToWidth(TruncateToWidth(input_part, input_w, ""), input_w);

      std::string prev_btn = "↑ " + search_.prev_key_label;
      std::string next_btn = "↓ " + search_.next_key_label;
      std::string sep = " · ";
      constexpr int kOuterGap = 1;
      const int avail_controls = std::max(0, inner_w - kOuterGap * 2 - 1);
      int controls_w =
          VisibleWidth(prev_btn) + VisibleWidth(sep) + VisibleWidth(next_btn);
      if (controls_w > avail_controls) {
        prev_btn = "↑";
        next_btn = "↓";
        sep = " ";
        controls_w =
            VisibleWidth(prev_btn) + VisibleWidth(sep) + VisibleWidth(next_btn);
      }
      const bool show_btns = (controls_w <= avail_controls);
      const int outer_gaps = show_btns ? kOuterGap * 2 : 0;
      const int right_rule =
          (show_btns && inner_w > controls_w + outer_gaps) ? 1 : 0;
      const int left_rule = std::max(
          0, inner_w - (show_btns ? controls_w : 0) - outer_gaps - right_rule);
      if (show_btns) {
        const int prev_start = box_col + 1 + left_rule + kOuterGap;
        const int prev_end = prev_start + VisibleWidth(prev_btn);
        const int next_start = prev_end + VisibleWidth(sep);
        const int next_end = next_start + VisibleWidth(next_btn);
        search_.box_rect.prev_btn_start = prev_start;
        search_.box_rect.prev_btn_end = prev_end;
        search_.box_rect.next_btn_start = next_start;
        search_.box_rect.next_btn_end = next_end;
      }

      const std::string top_line = "┌" + RepeatHorizontalRule(inner_w) + "┐";
      const std::string mid_line = "│" + input_part + result_text + "│";
      const std::string bot_line =
          "└" + RepeatHorizontalRule(left_rule) +
          (show_btns ? (" " + prev_btn + sep + next_btn + " ")
                     : std::string{}) +
          RepeatHorizontalRule(right_rule) + "┘";
      box_lines = {top_line, mid_line, bot_line};
    }

    search_.box_rect.visible = true;
    search_.box_rect.row = box_row;
    search_.box_rect.col = box_col;
    search_.box_rect.width = box_w;
    search_.box_rect.height = 3;

    OverlaySpec search_ov{
        .lines = std::move(box_lines),
        .width = box_w,
        .max_height = 3,
        .row = box_row,
        .col = box_col,
    };
    CompositeOverlay(screen, search_ov, width, height, 0);
  }

  if (!flash_message_.empty() && width > 0 && height > 0) {
    const int flash_row =
        search_.box_rect.visible
            ? std::min(search_.box_rect.row + search_.box_rect.height,
                       height - 1)
            : 0;
    const int flash_right =
        (flash_row < transcript_h && content_width > 0) ? content_width : width;
    const std::string msg =
        TruncateToWidth(" " + flash_message_ + " ", flash_right, "");
    if (!msg.empty()) {
      const std::string styled = "\x1b[7m" + msg + "\x1b[27m";
      const int flash_w = VisibleWidth(styled);
      const int flash_col = std::max(0, flash_right - flash_w);
      OverlaySpec flash_ov{
          .lines = {styled},
          .width = flash_w,
          .max_height = 1,
          .row = flash_row,
          .col = flash_col,
      };
      CompositeOverlay(screen, flash_ov, width, height, 0);
    }
  }
}

}  // namespace pike::tui
