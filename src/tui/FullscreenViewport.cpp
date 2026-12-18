#include "FullscreenViewport.hpp"

#include "DifferentialRenderer.hpp"
#include "InlineImage.hpp"
#include "TextLayout.hpp"
#include "Unicode.hpp"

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

// Preserves the viewport's visible content when rows are inserted above it
// (e.g. tail-only placeholders expanding to full history, or hydrated
// pre-compaction history prepended). Without this, scroll_top_ stays in the
// old coordinate space and teleports hundreds of lines toward the top.
int ReanchorScrollTop(const std::vector<std::string>& prev,
                      const std::vector<std::string>& next, int old_top,
                      int viewport_h) {
  if (old_top <= 0 || prev.empty() || next.empty() || viewport_h <= 0 ||
      prev.size() == next.size()) {
    return old_top;
  }
  const int prev_n = static_cast<int>(prev.size());
  const int next_n = static_cast<int>(next.size());

  auto has_text = [](const std::string& line) {
    return StripAnsi(line).find_first_not_of(" \t") != std::string::npos;
  };
  struct AnchorRow {
    int row;
    const std::string* line;
  };
  std::array<AnchorRow, 3> anchors{};
  int anchor_count = 0;
  for (int y = 0; y < viewport_h && anchor_count < 3; ++y) {
    const int r = old_top + y;
    if (r < 0 || r >= prev_n) break;
    if (has_text(prev[static_cast<std::size_t>(r)])) {
      anchors[static_cast<std::size_t>(anchor_count++)] = {
          r, &prev[static_cast<std::size_t>(r)]};
    }
  }
  if (anchor_count == 0) return old_top;

  auto matches_at = [&](int start) {
    if (start < 0 || start >= next_n) return false;
    for (int i = 0; i < anchor_count; ++i) {
      const auto& a = anchors[static_cast<std::size_t>(i)];
      const int idx = start + (a.row - anchors[0].row);
      if (idx >= next_n || next[static_cast<std::size_t>(idx)] != *a.line) {
        return false;
      }
    }
    return true;
  };

  if (matches_at(anchors[0].row)) return old_top;

  // The preserved tail block stays near the end of the transcript (modulo a
  // small live-tail append), so a bounded backward search is sufficient.
  const int slack = 4 * viewport_h + 256;
  const int lower = std::max(0, next_n - prev_n - slack);
  for (int pos = next_n - 1; pos >= lower; --pos) {
    if (matches_at(pos)) return pos;
  }
  return old_top;
}

struct ScrollbarThumb {
  int top{0};
  int height{0};
};

ScrollbarThumb ComputeScrollbarThumb(int viewport_h, int total, int scroll_top,
                                     int max_top) {
  if (total <= viewport_h || viewport_h <= 0 || max_top <= 0) {
    return {0, viewport_h};
  }
  int h =
      std::max(1, static_cast<int>(std::lround(
                      (static_cast<double>(viewport_h) * viewport_h) / total)));
  if (viewport_h > 1) h = std::min(h, viewport_h - 1);
  const int range = std::max(1, viewport_h - h);
  const int top = static_cast<int>(
      std::lround((static_cast<double>(scroll_top) / max_top) * range));
  return {top, h};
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

struct NormSelection {
  int r0, c0, r1, c1;
};

NormSelection NormalizeSelection(const FullscreenViewport::TextSelection& s) {
  NormSelection n{s.anchor_row, s.anchor_col, s.focus_row, s.focus_col};
  if (n.r0 > n.r1 || (n.r0 == n.r1 && n.c0 > n.c1)) {
    std::swap(n.r0, n.r1);
    std::swap(n.c0, n.c1);
  }
  return n;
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
  const auto n = NormalizeSelection(sel);
  if (doc_row < n.r0 || doc_row > n.r1) return std::string{line};
  const int start = doc_row == n.r0 ? std::max(0, n.c0) : 0;
  const int end =
      doc_row == n.r1 ? std::clamp(n.c1, start, max_width) : max_width;
  return SpliceSpan(
      line, start, end, max_width, max_width, true, [&](const std::string& p) {
        return theme != nullptr
                   ? theme->Bg(ThemeToken::kSelectedBg, theme->Inverse(p))
                   : ("\x1b[7m" + p + "\x1b[27m");
      });
}

std::string MatchKey(const FullscreenViewport::SearchMatch& m) {
  if (m.segments.empty()) return {};
  const auto& f = m.segments.front();
  const auto& l = m.segments.back();
  return std::to_string(f.row) + ":" + std::to_string(f.start_col) + ":" +
         std::to_string(l.row) + ":" + std::to_string(l.end_col);
}

std::string ApplySearchHighlightsForRow(
    std::string_view line, int doc_row,
    const std::vector<FullscreenViewport::SearchMatch>& matches,
    int selected_index, int max_width, const Theme* theme) {
  if (matches.empty() || selected_index < 0 || max_width <= 0) {
    return std::string{line};
  }
  const auto it = std::lower_bound(
      matches.begin(), matches.end(), doc_row, [](const auto& m, int row) {
        return m.segments.empty() || m.segments.back().row < row;
      });
  struct Range {
    int start, end;
    bool current;
  };
  std::vector<Range> ranges;
  for (auto cur = it; cur != matches.end(); ++cur) {
    if (cur->segments.empty() || cur->segments.front().row > doc_row) break;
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
  wheel_scroll_.Reset();
}

void FullscreenViewport::ScrollBy(int delta_lines) {
  if (!enabled_) return;
  const int max_top = max_scroll_top();
  scroll_top_ = std::clamp(scroll_top_ + delta_lines, 0, max_top);
  follow_end_ = scroll_top_ >= max_top;
}

void FullscreenViewport::ScrollPage(int direction) {
  ScrollBy(direction * std::max(1, last_transcript_height_ - 2));
}

void FullscreenViewport::ScrollHalfPage(int direction) {
  ScrollBy(direction * std::max(1, last_transcript_height_ / 2));
}

void FullscreenViewport::ScrollTo(int target_row, bool disable_follow) {
  if (!enabled_) return;
  const int max_top = max_scroll_top();
  scroll_top_ = std::clamp(target_row, 0, max_top);
  follow_end_ = !disable_follow && scroll_top_ >= max_top;
}

int FullscreenViewport::max_scroll_top() const noexcept {
  return std::max(0, static_cast<int>(last_transcript_lines_.size()) -
                         std::max(1, last_transcript_height_));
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
  if (!enabled_) return;
  scroll_top_ = 0;
  follow_end_ = max_scroll_top() == 0;
}

void FullscreenViewport::ScrollToBottom() {
  if (!enabled_) return;
  scroll_top_ = max_scroll_top();
  follow_end_ = true;
}

bool FullscreenViewport::IsPointOnScrollToEndIndicator(int x,
                                                       int y) const noexcept {
  const auto& rect = scroll_to_end_indicator_rect_;
  return rect.visible && x >= rect.col && x < rect.col + rect.width &&
         y == rect.row;
}

bool FullscreenViewport::IsOnScrollbar(int x, int y) const noexcept {
  return enabled_ && last_scrollbar_shown_ && x == width_ - 1 && y >= 0 &&
         y < last_transcript_height_;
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

void FullscreenViewport::BeginSelection(int x, int y) {
  if (!enabled_ || y < 0 || y >= last_transcript_height_) {
    selection_.active = false;
    return;
  }
  const int row = scroll_top_ + y;
  const int col = std::max(0, x);
  selection_ = {true, row, col, row, col};
}

void FullscreenViewport::UpdateSelection(int x, int y) {
  if (!selection_.active) return;
  selection_.focus_row =
      scroll_top_ + std::clamp(y, 0, std::max(0, last_transcript_height_ - 1));
  selection_.focus_col = std::max(0, x);
}

bool FullscreenViewport::SelectWordAt(int x, int y) {
  selection_.active = false;
  const auto doc_row = x >= 0 ? DocumentRowAt(y) : std::nullopt;
  if (!doc_row) return false;
  const std::string& raw =
      last_transcript_lines_[static_cast<std::size_t>(*doc_row)];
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
  selection_ = {true, *doc_row, cells[static_cast<std::size_t>(l)].start,
                *doc_row, cells[static_cast<std::size_t>(r)].end};
  return selection_.HasRange();
}

bool FullscreenViewport::SelectLineAt(int y) {
  selection_.active = false;
  const auto doc_row = DocumentRowAt(y);
  if (!doc_row) return false;
  const std::string& raw =
      last_transcript_lines_[static_cast<std::size_t>(*doc_row)];
  const int w = IsImageLine(raw) ? 0 : VisibleWidth(raw);
  if (w <= 0) return false;
  selection_ = {true, *doc_row, 0, *doc_row, w};
  return true;
}

std::optional<std::string> FullscreenViewport::FinishSelection() {
  if (!selection_.HasRange()) {
    selection_.active = false;
    return std::nullopt;
  }
  return SelectedText();
}

std::optional<std::string> FullscreenViewport::SelectedText() const {
  if (!selection_.HasRange() || last_transcript_lines_.empty()) {
    return std::nullopt;
  }
  auto n = NormalizeSelection(selection_);
  const int last = static_cast<int>(last_transcript_lines_.size()) - 1;
  n.r0 = std::clamp(n.r0, 0, last);
  n.r1 = std::clamp(n.r1, 0, last);
  std::string out;
  for (int r = n.r0; r <= n.r1; ++r) {
    if (r > n.r0) out.push_back('\n');
    const std::string& raw =
        last_transcript_lines_[static_cast<std::size_t>(r)];
    const int sc = r == n.r0 ? std::max(0, n.c0) : 0;
    const int ec =
        r == n.r1 ? std::max(sc, n.c1) : std::max(width_, VisibleWidth(raw));
    const ColumnRange a = ExpandColumnRangeToGraphemes(raw, sc, ec);
    std::string piece =
        StripAnsi(SliceByColumn(raw, a.start_col, a.end_col).text);
    while (!piece.empty() && piece.back() == ' ') piece.pop_back();
    out += piece;
  }
  return out.empty() ? std::nullopt
                     : std::optional<std::string>{std::move(out)};
}

void FullscreenViewport::ScrollScrollbarToPointer(int screen_y) {
  const int total = static_cast<int>(last_transcript_lines_.size());
  const int vh = std::max(1, last_transcript_height_);
  const int max_top = max_scroll_top();
  if (total <= vh || max_top <= 0) return;
  const auto thumb = ComputeScrollbarThumb(vh, total, scroll_top_, max_top);
  const int max_off = std::max(0, vh - thumb.height);
  const int off = std::clamp(screen_y - scrollbar_grab_offset_, 0, max_off);
  ScrollTo(max_off == 0 ? 0
                        : static_cast<int>(std::lround(
                              (static_cast<double>(off) / max_off) * max_top)));
}

bool FullscreenViewport::BeginScrollbarDrag(int x, int y) {
  if (!IsOnScrollbar(x, y)) return false;
  ClearSelection();
  scrollbar_dragging_ = true;
  const int total = static_cast<int>(last_transcript_lines_.size());
  const int vh = std::max(1, last_transcript_height_);
  const int max_top = max_scroll_top();
  if (total <= vh || max_top <= 0) {
    scrollbar_grab_offset_ = 0;
    return true;
  }
  const auto thumb = ComputeScrollbarThumb(vh, total, scroll_top_, max_top);
  const bool on_thumb = y >= thumb.top && y < thumb.top + thumb.height;
  scrollbar_grab_offset_ = on_thumb ? (y - thumb.top) : (thumb.height / 2);
  if (!on_thumb) ScrollScrollbarToPointer(y);
  return true;
}

void FullscreenViewport::UpdateScrollbarDrag(int y) {
  if (scrollbar_dragging_) ScrollScrollbarToPointer(y);
}

void FullscreenViewport::EndScrollbarDrag() {
  scrollbar_dragging_ = false;
  scrollbar_grab_offset_ = 0;
}

void FullscreenViewport::OpenSearch(std::string prev_key,
                                    std::string next_key) {
  if (!enabled_) return;
  search_ = {.active = true,
             .prev_key_label = prev_key.empty() ? std::string{"Unbound"}
                                                : std::move(prev_key),
             .next_key_label = next_key.empty() ? std::string{"Unbound"}
                                                : std::move(next_key),
             .anchor_row = scroll_top_};
}

void FullscreenViewport::SetSearchQuery(std::string query) {
  if (!search_.active || query == search_.query) return;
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

void FullscreenViewport::StepSearch(SearchSelectionMode mode) {
  if (!search_.active || search_.query.empty()) return;
  search_.selection_mode = mode;
  RefreshSearch();
}

bool FullscreenViewport::RebuildSearchCorpusIfNeeded() {
  if (search_.has_corpus && search_.cached_lines == last_transcript_lines_) {
    return false;
  }
  search_.cached_lines = last_transcript_lines_;
  search_.corpus = {};
  bool pending_sep = false;
  for (int row = 0; row < static_cast<int>(search_.cached_lines.size());
       ++row) {
    const std::string& raw =
        search_.cached_lines[static_cast<std::size_t>(row)];
    if (!IsImageLine(raw)) {
      IndexSearchLine(StripAnsi(raw), row, search_.corpus, pending_sep);
    }
    if (!search_.corpus.text.empty()) pending_sep = true;
  }
  search_.has_corpus = true;
  return true;
}

void FullscreenViewport::RefreshSearch() {
  if (!search_.active) return;
  const std::string norm = NormalizeSearchQuery(search_.query);
  if (norm.empty() || last_transcript_lines_.empty()) {
    if (norm.empty()) search_.normalized_query.clear();
    search_.matches.clear();
    search_.selected_index = -1;
    search_.selected_key.clear();
    if (norm.empty() && !last_transcript_lines_.empty()) {
      search_.selection_mode = SearchSelectionMode::kRetain;
    }
    return;
  }
  const bool lines_changed = RebuildSearchCorpusIfNeeded();
  const bool recomputed = lines_changed || norm != search_.normalized_query;
  if (recomputed) {
    search_.normalized_query = norm;
    search_.matches = FindCorpusMatches(search_.corpus, norm);
  }
  if (!recomputed && search_.selection_mode == SearchSelectionMode::kRetain) {
    return;
  }
  const bool should_reveal =
      search_.selection_mode != SearchSelectionMode::kRetain;
  const int count = static_cast<int>(search_.matches.size());
  int exact = search_.selected_index;
  if (recomputed) {
    exact = -1;
    if (!search_.selected_key.empty()) {
      for (int i = 0; i < count; ++i) {
        if (MatchKey(search_.matches[static_cast<std::size_t>(i)]) ==
            search_.selected_key) {
          exact = i;
          break;
        }
      }
    }
  }
  int next = -1;
  if (count > 0) {
    const int base =
        exact >= 0 ? exact : std::min(search_.selected_index, count - 1);
    switch (search_.selection_mode) {
      case SearchSelectionMode::kQuery: {
        const auto it = std::lower_bound(
            search_.matches.begin(), search_.matches.end(), search_.anchor_row,
            [](const SearchMatch& m, int anchor) {
              return (m.segments.empty() ? 0 : m.segments.front().row) < anchor;
            });
        next = it != search_.matches.end()
                   ? static_cast<int>(it - search_.matches.begin())
                   : 0;
        break;
      }
      case SearchSelectionMode::kNext:
        next = base < 0 ? 0 : (base + 1) % count;
        break;
      case SearchSelectionMode::kPrevious:
        next = base < 0 ? (count - 1) : (base - 1 + count) % count;
        break;
      case SearchSelectionMode::kRetain:
        next = exact >= 0 ? exact
                          : std::clamp(search_.selected_index, 0, count - 1);
        break;
    }
  }
  search_.selected_index = next;
  search_.selected_key =
      next >= 0 ? MatchKey(search_.matches[static_cast<std::size_t>(next)])
                : std::string{};
  search_.selection_mode = SearchSelectionMode::kRetain;
  if (should_reveal) RevealActiveSearchMatch();
}

void FullscreenViewport::RevealActiveSearchMatch() {
  if (!search_.active || search_.selected_index < 0 ||
      search_.selected_index >= static_cast<int>(search_.matches.size())) {
    return;
  }
  const auto& sel =
      search_.matches[static_cast<std::size_t>(search_.selected_index)];
  if (sel.segments.empty()) return;
  const int vh = std::max(1, last_transcript_height_);
  const int first = sel.segments.front().row;
  const int last = sel.segments.back().row;
  const int target = (first < scroll_top_ || last > scroll_top_ + vh - 1)
                         ? (first - vh / 3)
                         : scroll_top_;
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
  const bool pred = last_scrollbar_shown_;
  auto lines = render_transcript(pred ? (width - 1) : width);
  const bool need =
      transcript_h > 0 && static_cast<int>(lines.size()) > transcript_h;
  return need != pred ? render_transcript(need ? (width - 1) : width)
                      : std::move(lines);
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

int FullscreenViewport::ComposeTranscript(
    std::vector<std::string> transcript_lines, int width, int transcript_h,
    const Theme* theme, std::vector<std::string>& screen_out,
    int* dirty_start_y_out) {
  std::vector<std::string> prev_transcript = std::move(last_transcript_lines_);
  last_transcript_lines_ = std::move(transcript_lines);
  last_transcript_height_ = transcript_h;
  width_ = width;
  const int total = static_cast<int>(last_transcript_lines_.size());
  const int prev_total = static_cast<int>(prev_transcript.size());
  const int max_top = std::max(0, total - transcript_h);
  if (follow_end_) {
    scroll_top_ = max_top;
  } else {
    scroll_top_ = ReanchorScrollTop(prev_transcript, last_transcript_lines_,
                                    scroll_top_, transcript_h);
    scroll_top_ = std::clamp(scroll_top_, 0, max_top);
    if (!search_.active) follow_end_ = scroll_top_ >= max_top;
  }
  if (search_.active) RefreshSearch();

  const bool show_sb =
      transcript_h > 0 &&
      (scrollbar_mode_ == ScrollbarMode::kAlways ||
       (scrollbar_mode_ == ScrollbarMode::kAuto && total > transcript_h));
  last_scrollbar_shown_ = show_sb;
  const int cw = show_sb ? std::max(1, width - 1) : width;
  const auto thumb =
      show_sb ? ComputeScrollbarThumb(transcript_h, total, scroll_top_, max_top)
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
         last_transcript_lines_[static_cast<std::size_t>(doc_row)] ==
             prev_transcript[static_cast<std::size_t>(doc_row)]);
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
      line = last_transcript_lines_[static_cast<std::size_t>(doc_row)];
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
  if (scroll_to_end_indicator_.empty() || follow_end_ || overlay_active ||
      transcript_h <= 0 || width <= 0 || content_width <= 0 ||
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
              " " + TailFitToWidth(search_.query, std::max(0, input_w - 1));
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
