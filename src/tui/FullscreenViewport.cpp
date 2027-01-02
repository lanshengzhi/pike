#include "pike/tui/internal/FullscreenViewport.hpp"

#include "DifferentialRenderer.hpp"
#include "InlineImage.hpp"
#include "Scrollbar.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "Unicode.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

enum class WordCellClass : std::uint8_t { kSpace = 0, kWord, kPunct };

bool IsUtf8SpaceCodepoint(std::int32_t cp) {
  if (cp == ' ' || (cp >= '\t' && cp <= '\r')) return true;
  const UnicodeCategory cat = Category(cp);
  return cat == UnicodeCategory::kZs || cat == UnicodeCategory::kZl ||
         cat == UnicodeCategory::kZp;
}

WordCellClass ClassifyGrapheme(std::string_view g, std::int32_t cp) {
  if (g.size() == 1) {
    const auto c = static_cast<unsigned char>(g[0]);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
      return WordCellClass::kSpace;
    return (std::isalnum(c) != 0 || c == '_') ? WordCellClass::kWord
                                              : WordCellClass::kPunct;
  }
  if (IsUtf8SpaceCodepoint(cp)) return WordCellClass::kSpace;
  switch (Category(cp)) {
    case UnicodeCategory::kLu:
    case UnicodeCategory::kLl:
    case UnicodeCategory::kLt:
    case UnicodeCategory::kLm:
    case UnicodeCategory::kLo:
    case UnicodeCategory::kNd:
    case UnicodeCategory::kNl:
    case UnicodeCategory::kNo:
    case UnicodeCategory::kPc:
      return WordCellClass::kWord;
    default:
      return WordCellClass::kPunct;
  }
}

void AppendLowercaseUtf8(std::string_view text, std::string& out) {
  for (std::size_t pos = 0; pos < text.size();) {
    const auto raw = static_cast<unsigned char>(text[pos]);
    if (raw < 0x80) {
      out.push_back(static_cast<char>(std::tolower(raw)));
      ++pos;
      continue;
    }
    const Utf8Decoded dec = DecodeUtf8(text.substr(pos));
    if (dec.bytes == 0 || dec.codepoint < 0) {
      out.push_back(text[pos++]);
      continue;
    }
    std::array<char, 4> buf{};
    if (const std::size_t n = EncodeUtf8(ToLower(dec.codepoint), buf.data());
        n > 0) {
      out.append(buf.data(), n);
    } else {
      out.append(text.substr(pos, dec.bytes));
    }
    pos += dec.bytes;
  }
}

std::string NormalizeSearchQuery(std::string_view query) {
  std::string out;
  out.reserve(query.size());
  bool pending_space = false;
  for (std::size_t pos = 0; pos < query.size();) {
    const Grapheme g = NextGrapheme(query, pos);
    if (IsUtf8SpaceCodepoint(g.first_cp)) {
      if (!out.empty()) pending_space = true;
    } else {
      if (std::exchange(pending_space, false)) out.push_back(' ');
      AppendLowercaseUtf8(query.substr(g.begin, g.end - g.begin), out);
    }
    pos = g.end;
  }
  return out;
}

bool IsPrintableAsciiLine(std::string_view line) {
  return std::all_of(line.begin(), line.end(), [](char ch) {
    const auto u = static_cast<unsigned char>(ch);
    return u >= 0x20 && u <= 0x7E;
  });
}

std::string TailFitToWidth(std::string_view text, int max_width) {
  if (max_width <= 0) return {};
  const int w = VisibleWidth(text);
  return w <= max_width ? std::string{text}
                        : SliceByColumn(text, w - max_width, w).text;
}

std::string FormatScrollbarCell(const Theme* theme, bool on_thumb) {
  const char* glyph = on_thumb ? "┃" : "│";
  return theme == nullptr ? std::string{glyph}
                          : theme->Fg(on_thumb ? ThemeToken::kScrollbarThumb
                                               : ThemeToken::kScrollbarTrack,
                                      glyph);
}

std::string StyleSearchMatch(std::string_view plain, bool current,
                             const Theme* theme) {
  const char* open = current ? "\x1b[1;7m" : "\x1b[4m";
  const char* close = current ? "\x1b[22;27m" : "\x1b[24m";
  if (theme == nullptr) return std::string{open} + std::string{plain} + close;
  return theme->BgSgr(ThemeToken::kSearchMatchBg) +
         theme->FgSgr(ThemeToken::kSearchMatchText) + open +
         std::string{plain} + close + "\x1b[0m";
}

template <typename StyleFn>
std::string SpliceSpan(std::string_view line, int start_col, int end_col,
                       int clamp_w, int right_end, bool skip_if_empty,
                       const StyleFn& style_fn) {
  const ColumnRange a =
      ExpandColumnRangeToGraphemes(line, start_col, end_col, clamp_w);
  if (a.end_col <= a.start_col) return std::string{line};
  const std::string plain_mid =
      StripAnsi(SliceByColumn(line, a.start_col, a.end_col).text);
  if (skip_if_empty && plain_mid.empty()) return std::string{line};
  return SliceByColumn(line, 0, a.start_col).text + style_fn(plain_mid) +
         SliceByColumn(line, a.end_col, right_end).text;
}

std::string ApplySelectionHighlight(
    std::string_view line, int doc_row,
    const FullscreenViewport::TextSelection& sel, int max_width,
    const Theme* theme) {
  if (!sel.HasRange()) return std::string{line};
  const auto [first, last] = std::minmax(sel.anchor, sel.focus);
  if (doc_row < first.row || doc_row > last.row) return std::string{line};
  const int start = doc_row == first.row ? std::max(0, first.col) : 0;
  const int end =
      doc_row == last.row ? std::min(last.col, max_width) : max_width;
  return SpliceSpan(
      line, start, end, max_width, max_width, true, [&](const std::string& p) {
        return theme != nullptr
                   ? theme->Bg(ThemeToken::kSelectedBg, theme->Inverse(p))
                   : ("\x1b[7m" + p + "\x1b[27m");
      });
}

std::string ApplySearchHighlightsForRow(
    std::string_view line, int doc_row,
    const std::vector<FullscreenViewport::SearchMatch>& matches,
    int selected_index, int max_width, const Theme* theme) {
  if (matches.empty() || selected_index < 0 || max_width <= 0) {
    return std::string{line};
  }
  const auto it = std::lower_bound(
      matches.begin(), matches.end(), doc_row,
      [](const auto& m, int row) { return m.segments.back().row < row; });
  struct Range {
    int start, end;
    bool current;
  };
  std::vector<Range> ranges;
  for (auto cur = it; cur != matches.end(); ++cur) {
    if (cur->segments.front().row > doc_row) break;
    const bool is_cur =
        static_cast<int>(cur - matches.begin()) == selected_index;
    for (const auto& seg : cur->segments) {
      if (seg.row != doc_row) continue;
      const int s = std::clamp(seg.start_col, 0, max_width);
      const int e = std::clamp(seg.end_col, 0, max_width);
      if (e > s) ranges.push_back({s, e, is_cur});
    }
  }
  if (ranges.empty()) return std::string{line};
  std::sort(ranges.begin(), ranges.end(),
            [](const Range& a, const Range& b) { return a.start > b.start; });
  std::string out{line};
  for (const auto& r : ranges) {
    const int full_w = VisibleWidth(out);
    const int cap_w = std::min(max_width, full_w);
    out = SpliceSpan(out, std::min(r.start, cap_w), std::min(r.end, cap_w),
                     cap_w, full_w, false, [&](const std::string& p) {
                       return StyleSearchMatch(p, r.current, theme);
                     });
  }
  return out;
}

void IndexSearchLine(std::string_view plain, int row,
                     FullscreenViewport::SearchCorpus& corpus,
                     bool& pending_sep) {
  auto flush_sep = [&]() {
    if (std::exchange(pending_sep, false)) corpus.text.push_back(' ');
  };
  if (IsPrintableAsciiLine(plain)) {
    for (std::size_t i = 0; i < plain.size();) {
      if (plain[i] == ' ') {
        if (!corpus.text.empty()) pending_sep = true;
        ++i;
        continue;
      }
      std::size_t end = i + 1;
      while (end < plain.size() && plain[end] != ' ') ++end;
      flush_sep();
      const std::size_t ts = corpus.text.size();
      for (std::size_t k = i; k < end; ++k) {
        corpus.text.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(plain[k]))));
      }
      corpus.spans.push_back({ts, corpus.text.size(), row, static_cast<int>(i),
                              static_cast<int>(end), true});
      i = end;
    }
    return;
  }
  int col = 0;
  for (std::size_t pos = 0; pos < plain.size();) {
    const Grapheme g = NextGrapheme(plain, pos);
    if (IsUtf8SpaceCodepoint(g.first_cp)) {
      if (!corpus.text.empty()) pending_sep = true;
    } else {
      flush_sep();
      const std::size_t ts = corpus.text.size();
      AppendLowercaseUtf8(plain.substr(g.begin, g.end - g.begin), corpus.text);
      corpus.spans.push_back(
          {ts, corpus.text.size(), row, col, col + g.width, false});
    }
    col += g.width;
    pos = g.end;
  }
}

std::vector<FullscreenViewport::SearchMatch> FindCorpusMatches(
    const FullscreenViewport::SearchCorpus& corpus, std::string_view query) {
  std::vector<FullscreenViewport::SearchMatch> matches;
  if (query.empty() || corpus.text.empty()) return matches;
  std::size_t span_idx = 0;
  for (std::size_t pos = 0; pos <= corpus.text.size();) {
    const std::size_t found = corpus.text.find(query, pos);
    if (found == std::string::npos) break;
    const std::size_t match_end = found + query.size();
    while (span_idx < corpus.spans.size() &&
           corpus.spans[span_idx].text_end <= found) {
      ++span_idx;
    }
    FullscreenViewport::SearchMatch m;
    for (std::size_t i = span_idx; i < corpus.spans.size(); ++i) {
      const auto& sp = corpus.spans[i];
      if (sp.text_start >= match_end) break;
      if (sp.text_end <= found) continue;
      const int sc =
          sp.linear_columns
              ? sp.start_col + static_cast<int>(std::max(found, sp.text_start) -
                                                sp.text_start)
              : sp.start_col;
      const int ec = sp.linear_columns
                         ? sp.start_col + static_cast<int>(
                                              std::min(match_end, sp.text_end) -
                                              sp.text_start)
                         : sp.end_col;
      if (!m.segments.empty() && m.segments.back().row == sp.row &&
          sc <= m.segments.back().end_col) {
        m.segments.back().end_col = std::max(m.segments.back().end_col, ec);
      } else {
        m.segments.push_back({sp.row, sc, ec});
      }
    }
    while (span_idx < corpus.spans.size() &&
           corpus.spans[span_idx].text_end <= match_end) {
      ++span_idx;
    }
    if (!m.segments.empty()) matches.push_back(std::move(m));
    pos = match_end;
  }
  return matches;
}

}  // namespace

void FullscreenViewport::SetEnabled(bool enabled) {
  enabled_ = enabled;
  if (!enabled_) ResetInteraction();
}

void FullscreenViewport::ResetInteraction() {
  CloseSearch();
  ClearFlashMessage();
  EndScrollbarDrag();
  ClearSelection();
  jump_ = {};
  wheel_scroll_.Reset();
}

void FullscreenViewport::Reset() {
  ResetInteraction();
  follow_end_ = true;
}

int FullscreenViewport::max_scroll_top() const noexcept {
  return std::max(0, layout_.rows() - std::max(1, height_));
}

void FullscreenViewport::MoveTo(int row, bool may_follow) {
  if (!enabled_) return;
  const int end = max_scroll_top();
  const int top = std::clamp(row, 0, end);
  follow_end_ = may_follow && top == end;
  hold_end_ = !may_follow && top == end;
  if (follow_end_ || top != scroll_top_) resize_anchor_.reset();
  scroll_top_ = top;
  jump_ = {};
}

void FullscreenViewport::ScrollPage(int direction) {
  ScrollBy(direction * std::max(1, height_ - 2));
}

void FullscreenViewport::ScrollHalfPage(int direction) {
  ScrollBy(direction * std::max(1, height_ / 2));
}

std::optional<FullscreenViewport::PromptPosition>
FullscreenViewport::JumpToPrompt(int direction) {
  std::vector<const TranscriptBlock*> prompts;
  for (const TranscriptBlock& block : layout_.blocks) {
    if (block.is_prompt) prompts.push_back(&block);
  }
  if (prompts.empty()) return std::nullopt;
  const auto on_screen = [&](const TranscriptBlock* prompt) {
    return prompt->first_row >= scroll_top_ &&
           prompt->first_row < scroll_top_ + height_;
  };
  const int end = max_scroll_top();
  auto found = prompts.end();
  // Prompts sent since the jump are nearer than the one jumped to.
  if (const auto last = std::find_if(
          prompts.begin(), prompts.end(),
          [&](const TranscriptBlock* p) { return p->id == jump_.to; });
      last != prompts.end() && on_screen(*last) &&
      prompts.back()->id == jump_.newest) {
    if (direction > 0) {
      found = last + 1;
    } else if (last != prompts.begin()) {
      found = last - 1;
    }
  } else if (direction > 0) {
    if (end == 0 || scroll_top_ < end) {
      found = std::find_if(prompts.begin(), prompts.end(), [&](const auto* p) {
        return p->first_row > scroll_top_;
      });
    }
  } else if (scroll_top_ >= end && prompts.back()->first_row > scroll_top_) {
    found = prompts.end() - 1;
  } else {
    const auto below = std::find_if(
        prompts.begin(), prompts.end(),
        [&](const auto* p) { return p->first_row >= scroll_top_; });
    if (below != prompts.begin()) found = below - 1;
  }
  if (found == prompts.end()) return std::nullopt;
  MoveTo((*found)->first_row);
  jump_ = {.to = (*found)->id, .newest = prompts.back()->id};
  return PromptPosition{.number = static_cast<int>(found - prompts.begin()) + 1,
                        .count = static_cast<int>(prompts.size())};
}

std::optional<int> FullscreenViewport::RowAt(int screen_y) const noexcept {
  if (!enabled_ || screen_y < 0 || screen_y >= height_ ||
      scroll_top_ + screen_y >= layout_.rows()) {
    return std::nullopt;
  }
  return scroll_top_ + screen_y;
}

const TranscriptBlock* FullscreenViewport::BlockAt(int x,
                                                   int y) const noexcept {
  const auto row = RowAt(y);
  return row && !IsOnScrollbar(x, y) && !IsPointInSearchBox(x, y)
             ? layout_.BlockAt(*row)
             : nullptr;
}

bool FullscreenViewport::IsPointOnScrollToEndIndicator(int x,
                                                       int y) const noexcept {
  const auto& rect = scroll_to_end_indicator_rect_;
  return rect.visible && x >= rect.col && x < rect.col + rect.width &&
         y == rect.row;
}

bool FullscreenViewport::IsOnScrollbar(int x, int y) const noexcept {
  return enabled_ && scrollbar_shown_ && x == width_ - 1 && y >= 0 &&
         y < height_;
}

bool FullscreenViewport::IsPointInSearchBox(int x, int y) const noexcept {
  const auto& r = search_.box_rect;
  return search_.active && r.visible && x >= r.col && x < r.col + r.width &&
         y >= r.row && y < r.row + r.height;
}

int FullscreenViewport::SearchNavDirectionAt(int x, int y) const noexcept {
  const auto& r = search_.box_rect;
  if (!search_.active || !r.visible || y != r.row + 2) return 0;
  if (r.prev_btn_start >= 0 && x >= r.prev_btn_start && x < r.prev_btn_end) {
    return -1;
  }
  if (r.next_btn_start >= 0 && x >= r.next_btn_start && x < r.next_btn_end) {
    return 1;
  }
  return 0;
}

std::optional<std::string> FullscreenViewport::FoldableCardAt(int x,
                                                              int y) const {
  const TranscriptBlock* block = BlockAt(x, y);
  if (block == nullptr || !block->card) return std::nullopt;
  const int foldable =
      block->card->expanded ? block->card->header_rows : block->rows;
  return scroll_top_ + y < block->first_row + foldable
             ? std::optional{block->id}
             : std::nullopt;
}

void FullscreenViewport::BeginSelection(int x, int y) {
  ClearSelection();
  if (!enabled_ || y < 0 || y >= height_) return;
  const TranscriptPoint at{scroll_top_ + y, std::max(0, x)};
  selection_ = {.active = true, .anchor = at, .focus = at};
}

void FullscreenViewport::UpdateSelection(int x, int y) {
  if (!selection_.active) return;
  selection_.focus = {scroll_top_ + std::clamp(y, 0, std::max(0, height_ - 1)),
                      std::max(0, x)};
}

bool FullscreenViewport::SelectWordAt(int x, int y) {
  ClearSelection();
  const auto doc_row = x >= 0 ? RowAt(y) : std::nullopt;
  if (!doc_row) return false;
  const std::string& raw = layout_.lines[static_cast<std::size_t>(*doc_row)];
  if (IsImageLine(raw)) return false;
  const std::string plain = StripAnsi(raw);
  struct CellSpan {
    int start, end;
    WordCellClass cls;
  };
  std::vector<CellSpan> cells;
  int col = 0, hit = -1;
  for (std::size_t pos = 0; pos < plain.size();) {
    const Grapheme g = NextGrapheme(plain, pos);
    if (g.width > 0) {
      if (x >= col && x < col + g.width) hit = static_cast<int>(cells.size());
      cells.push_back({col, col + g.width,
                       ClassifyGrapheme(std::string_view{plain}.substr(
                                            g.begin, g.end - g.begin),
                                        g.first_cp)});
      col += g.width;
    }
    pos = g.end;
  }
  if (hit < 0) return false;
  const WordCellClass cls = cells[static_cast<std::size_t>(hit)].cls;
  int l = hit, r = hit;
  while (l > 0 && cells[static_cast<std::size_t>(l - 1)].cls == cls) --l;
  while (static_cast<std::size_t>(r) + 1U < cells.size() &&
         cells[static_cast<std::size_t>(r) + 1U].cls == cls) {
    ++r;
  }
  selection_ = {.active = true,
                .anchor = {*doc_row, cells[static_cast<std::size_t>(l)].start},
                .focus = {*doc_row, cells[static_cast<std::size_t>(r)].end}};
  return selection_.HasRange();
}

bool FullscreenViewport::SelectLineAt(int y) {
  ClearSelection();
  const auto doc_row = RowAt(y);
  if (!doc_row) return false;
  const std::string& raw = layout_.lines[static_cast<std::size_t>(*doc_row)];
  const int w = IsImageLine(raw) ? 0 : VisibleWidth(raw);
  if (w <= 0) return false;
  selection_ = {
      .active = true, .anchor = {*doc_row, 0}, .focus = {*doc_row, w}};
  return true;
}

std::optional<std::string> FullscreenViewport::FinishSelection() {
  if (!selection_.HasRange() || layout_.lines.empty()) {
    ClearSelection();
    return std::nullopt;
  }
  selection_.finished = true;
  auto text = SelectedText();
  if (!text || UnwrappedText(*text).empty()) return text;
  // From now on it begins and ends at rows with text of it: what is written or
  // unfolded next to that is not part of it.
  const bool forward = selection_.anchor < selection_.focus;
  TranscriptPoint& first = forward ? selection_.anchor : selection_.focus;
  TranscriptPoint& last = forward ? selection_.focus : selection_.anchor;
  const auto end_of_row = [&](int row) {
    const std::string plain =
        StripAnsi(layout_.lines[static_cast<std::size_t>(row)]);
    return VisibleWidth(plain.substr(0, plain.find_last_not_of(' ') + 1));
  };
  if (last.row >= layout_.rows()) {
    last = {layout_.rows() - 1, std::numeric_limits<int>::max()};
  }
  while (first.row < last.row && first.col >= end_of_row(first.row)) {
    first = {first.row + 1, 0};
  }
  last.col = std::min(last.col, end_of_row(last.row));
  while (first.row < last.row && last.col == 0) {
    --last.row;
    last.col = end_of_row(last.row);
  }
  return text;
}

std::optional<std::string> FullscreenViewport::SelectedText() const {
  if (!selection_.HasRange() || layout_.lines.empty()) return std::nullopt;
  const auto [first, last] = std::minmax(selection_.anchor, selection_.focus);
  const int bottom = layout_.rows() - 1;
  const int r0 = std::clamp(first.row, 0, bottom);
  const int r1 = std::clamp(last.row, 0, bottom);
  std::string out;
  for (int r = r0; r <= r1; ++r) {
    if (r > r0) out.push_back('\n');
    const std::string& raw = layout_.lines[static_cast<std::size_t>(r)];
    const int sc = r == r0 ? std::max(0, first.col) : 0;
    const int ec =
        r == r1 ? std::max(sc, last.col) : std::max(width_, VisibleWidth(raw));
    const ColumnRange a = ExpandColumnRangeToGraphemes(raw, sc, ec);
    std::string piece =
        StripAnsi(SliceByColumn(raw, a.start_col, a.end_col).text);
    while (!piece.empty() && piece.back() == ' ') piece.pop_back();
    out += piece;
  }
  return out.empty() ? std::nullopt
                     : std::optional<std::string>{std::move(out)};
}

void FullscreenViewport::CarrySelection(
    const TranscriptLayout& prev, const std::optional<std::string>& text) {
  if (!selection_.active) return;
  const bool forward = selection_.anchor < selection_.focus;
  selection_.anchor = CarryPoint(prev, layout_, selection_.anchor, !forward);
  selection_.focus = CarryPoint(prev, layout_, selection_.focus, forward);
  // Its card folded, or what it covers was written anew.
  if (selection_.finished && UnwrappedText(SelectedText().value_or("")) !=
                                 UnwrappedText(text.value_or(""))) {
    ClearSelection();
  }
}

std::optional<FullscreenViewport::ScrollbarTrack>
FullscreenViewport::DraggedTrack() const noexcept {
  if (!drag_) return std::nullopt;
  if (drag_->card.empty()) {
    return ScrollbarTrack{
        .visible = height_, .total = layout_.rows(), .scroll_top = scroll_top_};
  }
  const TranscriptBlock* block = layout_.Find(drag_->card);
  if (block == nullptr || !block->card || block->card->scrollbar_col < 0) {
    return std::nullopt;
  }
  return ScrollbarTrack{
      .top = block->first_row + block->card->header_rows - scroll_top_,
      .visible = block->card->body_rows,
      .total = block->card->total_body_rows,
      .scroll_top = block->card->scroll_top};
}

bool FullscreenViewport::BeginScrollbarDrag(int x, int y) {
  ScrollbarDrag drag{};
  if (!IsOnScrollbar(x, y)) {
    const TranscriptBlock* block = BlockAt(x, y);
    if (block == nullptr || !block->card || x != block->card->scrollbar_col) {
      return false;
    }
    const int body_row =
        scroll_top_ + y - block->first_row - block->card->header_rows;
    if (body_row < 0 || body_row >= block->card->body_rows) return false;
    drag.card = block->id;
  }
  ClearSelection();
  drag_ = drag;
  if (const auto track = DraggedTrack()) {
    const auto thumb =
        ComputeScrollbarThumb(track->visible, track->total, track->scroll_top);
    const int grab = y - track->top - thumb.top;
    if (grab >= 0 && grab < thumb.height) {
      drag.pointer_y = y;
      drag.grab = grab;
      drag_ = std::move(drag);
    }
  }
  return true;
}

std::optional<FullscreenViewport::CardScroll>
FullscreenViewport::UpdateScrollbarDrag(int y) {
  const auto track = DraggedTrack();
  if (!drag_ || !track) return std::nullopt;
  ScrollbarDrag& drag = *drag_;
  if (drag.grab && y == drag.pointer_y) return std::nullopt;
  drag.pointer_y = y;
  const int grab = drag.grab.value_or(
      ComputeScrollbarThumb(track->visible, track->total, 0).height / 2);
  drag.grab = grab;
  const int target =
      ScrollTopForThumb(track->visible, track->total, y - track->top - grab);
  if (drag.card.empty()) {
    MoveTo(target);
    return std::nullopt;
  }
  if (target == track->scroll_top) return std::nullopt;
  return CardScroll{.record_id = drag.card, .offset = target};
}

void FullscreenViewport::OpenSearch(std::string prev_key,
                                    std::string next_key) {
  if (!enabled_) return;
  search_ = {.active = true,
             .prev_key_label = prev_key.empty() ? std::string{"Unbound"}
                                                : std::move(prev_key),
             .next_key_label = next_key.empty() ? std::string{"Unbound"}
                                                : std::move(next_key)};
}

void FullscreenViewport::CloseSearch() {
  if (search_.active && hold_end_) {
    hold_end_ = false;
    follow_end_ = true;
  }
  search_ = {};
}

void FullscreenViewport::SetSearchQuery(std::string query) {
  if (!search_.active || query == search_.query) return;
  search_.at = {search_.selected_index >= 0 ? search_.at.row : scroll_top_, 0};
  search_.query = std::move(query);
  RefreshSearch(SearchStep::kQuery);
}

void FullscreenViewport::RefreshSearch(SearchStep step) {
  if (!search_.active) return;
  const std::string query = NormalizeSearchQuery(search_.query);
  if (query.empty()) {
    search_.normalized_query.clear();
    search_.matches.clear();
    search_.selected_index = -1;
    return;
  }
  const bool changed = !search_.corpus || query != search_.normalized_query;
  if (!changed && step == SearchStep::kStay) return;
  if (!search_.corpus) {
    search_.corpus = SearchCorpus{};
    bool pending_sep = false;
    for (int row = 0; row < layout_.rows(); ++row) {
      const std::string& raw = layout_.lines[static_cast<std::size_t>(row)];
      if (!IsImageLine(raw)) {
        IndexSearchLine(StripAnsi(raw), row, *search_.corpus, pending_sep);
      }
      if (!search_.corpus->text.empty()) pending_sep = true;
    }
  }
  if (changed) {
    search_.normalized_query = query;
    search_.matches = FindCorpusMatches(*search_.corpus, query);
    search_.selected_index = -1;
  }
  const int count = static_cast<int>(search_.matches.size());
  if (count == 0) return;
  if (search_.selected_index < 0) {
    const auto next = std::lower_bound(
        search_.matches.begin(), search_.matches.end(), search_.at,
        [](const SearchMatch& m, TranscriptPoint at) {
          return m.start() < at;
        });
    search_.selected_index = static_cast<int>(next - search_.matches.begin());
    if (next == search_.matches.end()) {
      search_.selected_index = step == SearchStep::kQuery ? 0 : count - 1;
    }
  }
  if (step == SearchStep::kNext) {
    search_.selected_index = (search_.selected_index + 1) % count;
  } else if (step == SearchStep::kPrevious) {
    search_.selected_index = (search_.selected_index + count - 1) % count;
  }
  search_.at =
      search_.matches[static_cast<std::size_t>(search_.selected_index)].start();
  if (step != SearchStep::kStay) RevealSearchMatch();
}

void FullscreenViewport::RevealSearchMatch() {
  const auto& segments =
      search_.matches[static_cast<std::size_t>(search_.selected_index)]
          .segments;
  const int height = std::max(1, height_);
  const bool on_screen = segments.front().row >= scroll_top_ &&
                         segments.back().row < scroll_top_ + height;
  MoveTo(on_screen ? scroll_top_ : segments.front().row - height / 3,
         /*may_follow=*/false);
}

TranscriptLayout FullscreenViewport::LayOutTranscript(
    int width, int transcript_h,
    const TranscriptRenderCallback& render_transcript) const {
  if (scrollbar_mode_ == ScrollbarMode::kAlways) {
    return render_transcript(std::max(1, width - 1));
  }
  if (scrollbar_mode_ == ScrollbarMode::kNever || width <= 1) {
    return render_transcript(width);
  }
  const bool pred = scrollbar_shown_;
  auto layout = render_transcript(pred ? (width - 1) : width);
  const bool need = transcript_h > 0 && layout.rows() > transcript_h;
  return need != pred ? render_transcript(need ? (width - 1) : width)
                      : std::move(layout);
}

TranscriptLayout FullscreenViewport::TakeLayout(TranscriptLayout next,
                                                int width, int transcript_h) {
  const auto selected = SelectedText();
  const auto track = DraggedTrack();
  const bool resized = width != width_;
  const bool showed_all = max_scroll_top() == 0;
  TranscriptLayout prev = std::exchange(layout_, std::move(next));
  width_ = width;
  height_ = transcript_h;

  CarrySelection(prev, selected);
  if (search_.active) {
    search_.at = CarryPoint(prev, layout_, search_.at);
    if (prev.lines != layout_.lines) search_.corpus.reset();
    RefreshSearch(SearchStep::kStay);
  }

  const int end = max_scroll_top();
  if (hold_end_ && showed_all && end > 0 && !resized && !search_.active) {
    follow_end_ = true;
  }
  if (follow_end_) {
    hold_end_ = false;
    scroll_top_ = end;
  } else {
    const auto top_for = [&](TranscriptPoint at) {
      return std::clamp(at.row, 0, end);
    };
    const TranscriptPoint top{scroll_top_, 0};
    const auto anchor =
        resize_anchor_ ? FindTextPlace(layout_, *resize_anchor_) : std::nullopt;
    scroll_top_ = top_for(CarryPoint(prev, layout_, top));
    if (prev.width == layout_.width) {
      // Its text folded away, or more of the transcript got below it.
      if (!anchor || top_for(*anchor) != scroll_top_) resize_anchor_.reset();
    } else if (anchor) {
      scroll_top_ = top_for(*anchor);
    } else {
      resize_anchor_ = TextPlaceAt(prev, top);
    }
    hold_end_ = scroll_top_ == end && (hold_end_ || resized || search_.active);
    follow_end_ = scroll_top_ == end && !hold_end_;
  }
  if (follow_end_) resize_anchor_.reset();

  // Whatever moved under the pointer, the next step of a drag starts from what
  // is on screen now.
  if (const auto moved = DraggedTrack();
      drag_ && drag_->grab && track && moved && !track->SameSize(*moved)) {
    drag_->grab =
        drag_->pointer_y - moved->top -
        ComputeScrollbarThumb(moved->visible, moved->total, moved->scroll_top)
            .top;
  }
  return prev;
}

namespace {

void AppendScrollbarCell(std::string& line, int vis_w, int cw, bool in_thumb,
                         std::string_view sb_thumb, std::string_view sb_track) {
  if (vis_w < cw) {
    if (!line.empty() && !line.ends_with("\x1b[0m")) {
      line += "\x1b[0m";
    }
    line.append(static_cast<std::size_t>(cw - vis_w), ' ');
  }
  line += in_thumb ? sb_thumb : sb_track;
}

}  // namespace

int FullscreenViewport::ComposeTranscript(TranscriptLayout layout, int width,
                                          int transcript_h, const Theme* theme,
                                          std::vector<std::string>& screen_out,
                                          int* dirty_start_y_out) {
  const TranscriptLayout prev =
      TakeLayout(std::move(layout), width, transcript_h);
  const int total = layout_.rows();
  const int prev_total = prev.rows();

  const bool show_sb =
      transcript_h > 0 &&
      (scrollbar_mode_ == ScrollbarMode::kAlways ||
       (scrollbar_mode_ == ScrollbarMode::kAuto && total > transcript_h));
  scrollbar_shown_ = show_sb;
  const int cw = show_sb ? std::max(1, width - 1) : width;
  const auto thumb =
      show_sb ? ComputeScrollbarThumb(transcript_h, total, scroll_top_)
              : ScrollbarThumb{};
  const std::string sb_track =
      show_sb ? FormatScrollbarCell(theme, false) : std::string{};
  const std::string sb_thumb =
      show_sb ? FormatScrollbarCell(theme, true) : std::string{};

  const bool can_reuse =
      composed_cache_.valid && !search_.active && !selection_.active &&
      !composed_cache_.search_active && !composed_cache_.selection_active &&
      composed_cache_.width == width &&
      composed_cache_.transcript_h == transcript_h &&
      composed_cache_.show_sb == show_sb &&
      composed_cache_.sb_track == sb_track &&
      composed_cache_.sb_thumb == sb_thumb &&
      composed_cache_.lines.size() == static_cast<std::size_t>(transcript_h);
  const bool same_scroll =
      can_reuse && composed_cache_.scroll_top == scroll_top_;

  auto try_reuse_row = [&](int doc_row, bool in_thumb) -> const std::string* {
    if (!can_reuse) return nullptr;
    const int old_y = doc_row - composed_cache_.scroll_top;
    if (old_y < 0 || old_y >= transcript_h) return nullptr;
    const bool old_in_thumb =
        show_sb && old_y >= composed_cache_.thumb_top &&
        old_y < composed_cache_.thumb_top + composed_cache_.thumb_height;
    if (in_thumb != old_in_thumb) return nullptr;
    const bool doc_matches =
        (doc_row >= total && doc_row >= prev_total) ||
        (doc_row < total && doc_row < prev_total &&
         layout_.lines[static_cast<std::size_t>(doc_row)] ==
             prev.lines[static_cast<std::size_t>(doc_row)]);
    return doc_matches ? &composed_cache_.lines[static_cast<std::size_t>(old_y)]
                       : nullptr;
  };

  std::vector<std::string> next_composed;
  next_composed.reserve(static_cast<std::size_t>(std::max(0, transcript_h)));
  int clean_prefix_rows = 0;
  bool prefix_intact = same_scroll;

  for (int y = 0; y < transcript_h; ++y) {
    const int doc_row = scroll_top_ + y;
    const bool in_thumb =
        show_sb && y >= thumb.top && y < thumb.top + thumb.height;
    if (const std::string* cached_row = try_reuse_row(doc_row, in_thumb)) {
      next_composed.push_back(*cached_row);
      screen_out.push_back(*cached_row);
      if (prefix_intact) clean_prefix_rows = y + 1;
      continue;
    }
    prefix_intact = false;

    std::string line;
    int vis_w = 0;
    bool is_image = false;
    if (doc_row < total) {
      line = layout_.lines[static_cast<std::size_t>(doc_row)];
      is_image = IsImageLine(line);
      if (!is_image) {
        if (search_.active) {
          line = ApplySearchHighlightsForRow(line, doc_row, search_.matches,
                                             search_.selected_index, cw, theme);
        }
        if (selection_.active) {
          line = ApplySelectionHighlight(line, doc_row, selection_, cw, theme);
        }
        vis_w = VisibleWidth(line);
        if (vis_w > cw) {
          auto sliced = SliceByColumn(line, 0, cw);
          line = std::move(sliced.text);
          vis_w = sliced.width;
        }
      }
    }
    if (show_sb && !is_image) {
      AppendScrollbarCell(line, vis_w, cw, in_thumb, sb_thumb, sb_track);
    }
    next_composed.push_back(line);
    screen_out.push_back(std::move(line));
  }

  composed_cache_.width = width;
  composed_cache_.transcript_h = transcript_h;
  composed_cache_.scroll_top = scroll_top_;
  composed_cache_.show_sb = show_sb;
  composed_cache_.thumb_top = thumb.top;
  composed_cache_.thumb_height = thumb.height;
  composed_cache_.sb_track = sb_track;
  composed_cache_.sb_thumb = sb_thumb;
  composed_cache_.search_active = search_.active;
  composed_cache_.selection_active = selection_.active;
  composed_cache_.lines = std::move(next_composed);
  composed_cache_.valid = true;
  if (dirty_start_y_out != nullptr) {
    *dirty_start_y_out = clean_prefix_rows;
  }
  return cw;
}

void FullscreenViewport::CompositeScrollToEndIndicator(
    std::vector<std::string>& screen, int width, int height, int transcript_h,
    int content_width, bool overlay_active) {
  if (scroll_to_end_indicator_.empty() || follow_end_ ||
      max_scroll_top() == 0 || overlay_active || transcript_h <= 0 ||
      width <= 0 || content_width <= 0 ||
      static_cast<std::size_t>(transcript_h - 1) >= screen.size() ||
      IsImageLine(screen[static_cast<std::size_t>(transcript_h - 1)])) {
    return;
  }
  const int row = transcript_h - 1;
  const std::string centered_label =
      TruncateToWidth(scroll_to_end_indicator_, width, "");
  const int centered_width = VisibleWidth(centered_label);
  const int col = std::max(0, (width - centered_width) / 2);
  const int available_width = std::max(0, content_width - col);
  const std::string label =
      TruncateToWidth(centered_label, available_width, "");
  const int label_width = VisibleWidth(label);
  if (label_width > 0) {
    CompositeOverlay(screen, {{label}, label_width, 1, row, col}, width, height,
                     0);
    scroll_to_end_indicator_rect_ = {row, col, label_width, true};
  }
}

void FullscreenViewport::CompositeFlashOverlay(std::vector<std::string>& screen,
                                               int width, int height,
                                               int transcript_h,
                                               int content_width) {
  if (flash_message_.empty() || width <= 0 || height <= 0) return;
  const int row =
      search_.box_rect.visible
          ? std::min(search_.box_rect.row + search_.box_rect.height, height - 1)
          : 0;
  const int right =
      (row < transcript_h && content_width > 0) ? content_width : width;
  if (const std::string msg =
          TruncateToWidth(" " + flash_message_ + " ", right, "");
      !msg.empty()) {
    const std::string styled = "\x1b[7m" + msg + "\x1b[27m";
    const int fw = VisibleWidth(styled);
    CompositeOverlay(screen, {{styled}, fw, 1, row, std::max(0, right - fw)},
                     width, height, 0);
  }
}

void FullscreenViewport::CompositeOverlays(std::vector<std::string>& screen,
                                           int width, int height,
                                           int transcript_h, int content_width,
                                           bool overlay_active) {
  search_.box_rect = {};
  scroll_to_end_indicator_rect_ = {};
  CompositeScrollToEndIndicator(screen, width, height, transcript_h,
                                content_width, overlay_active);
  if (search_.active && !overlay_active && transcript_h > 0 && width > 0 &&
      content_width > 0) {
    const int box_w =
        std::clamp(std::max(32, (width * 2) / 5), 1, content_width);
    const int inner_w = std::max(0, box_w - 2);
    const int box_col = std::max(
        0, content_width - box_w - (content_width >= box_w + 2 ? 1 : 0));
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
      const std::string vis_res =
          TruncateToWidth(count_str, std::max(0, inner_w - 3), "");
      const std::string res_txt =
          vis_res.empty() ? "" : ("\x1b[2m " + vis_res + " \x1b[22m");
      const int input_w = std::max(0, inner_w - VisibleWidth(res_txt));
      std::string input_part;
      if (input_w > 0) {
        if (search_.query.empty()) {
          const std::string ph = TruncateToWidth("Find in transcript",
                                                 std::max(0, input_w - 1), "");
          input_part = " " + (ph.empty() ? "" : ("\x1b[2m" + ph + "\x1b[22m"));
        } else {
          input_part =
              " " + TailFitToWidth(SanitizeUntrustedOutput(search_.query),
                                   std::max(0, input_w - 1));
        }
      }
      input_part =
          PadToWidth(TruncateToWidth(input_part, input_w, ""), input_w);

      std::string prev_btn = "↑ " + search_.prev_key_label;
      std::string next_btn = "↓ " + search_.next_key_label;
      std::string sep = " · ";
      const int avail_ctl = std::max(0, inner_w - 3);
      int ctl_w =
          VisibleWidth(prev_btn) + VisibleWidth(sep) + VisibleWidth(next_btn);
      if (ctl_w > avail_ctl) {
        prev_btn = "↑";
        next_btn = "↓";
        sep = " ";
        ctl_w =
            VisibleWidth(prev_btn) + VisibleWidth(sep) + VisibleWidth(next_btn);
      }
      const bool show_btns = ctl_w <= avail_ctl;
      const int gaps = show_btns ? 2 : 0;
      const int rr = (show_btns && inner_w > ctl_w + gaps) ? 1 : 0;
      const int lr = std::max(0, inner_w - (show_btns ? ctl_w : 0) - gaps - rr);
      if (show_btns) {
        search_.box_rect.prev_btn_start = box_col + 1 + lr + 1;
        search_.box_rect.prev_btn_end =
            search_.box_rect.prev_btn_start + VisibleWidth(prev_btn);
        search_.box_rect.next_btn_start =
            search_.box_rect.prev_btn_end + VisibleWidth(sep);
        search_.box_rect.next_btn_end =
            search_.box_rect.next_btn_start + VisibleWidth(next_btn);
      }
      box_lines = {"┌" + RepeatRule(inner_w) + "┐",
                   "│" + input_part + res_txt + "│",
                   "└" + RepeatRule(lr) +
                       (show_btns ? (" " + prev_btn + sep + next_btn + " ")
                                  : std::string{}) +
                       RepeatRule(rr) + "┘"};
    }
    search_.box_rect.visible = true;
    search_.box_rect.row = box_row;
    search_.box_rect.col = box_col;
    search_.box_rect.width = box_w;
    search_.box_rect.height = 3;
    CompositeOverlay(screen, {std::move(box_lines), box_w, 3, box_row, box_col},
                     width, height, 0);
  }

  CompositeFlashOverlay(screen, width, height, transcript_h, content_width);
}

}  // namespace pike::tui
