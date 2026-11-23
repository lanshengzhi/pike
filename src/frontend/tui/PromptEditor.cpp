#include "PromptEditor.hpp"

#include "TextLayout.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::size_t kLargePasteLineThreshold = 10;
constexpr std::size_t kLargePasteCharThreshold = 1000;

bool IsContinuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

bool IsBlank(char c) { return c == ' ' || c == '\t' || c == '\n'; }

std::string NormalizeEditorText(std::string_view text) {
  std::string normalized;
  normalized.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '\r') {
      // Pasted CRLF collapses to one newline; a lone CR is a newline too.
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        continue;
      }
      normalized += '\n';
      continue;
    }
    if (c == '\t') {
      normalized += ' ';
      continue;
    }
    const unsigned char uc = static_cast<unsigned char>(c);
    if ((uc < 0x20 && c != '\n') || uc == 0x7F) {
      continue;
    }
    normalized += c;
  }
  return normalized;
}

std::size_t CountLines(std::string_view text) {
  if (text.empty()) {
    return 0;
  }
  return 1 +
         static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

std::size_t CountCodepoints(std::string_view text) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < text.size(); i = NextCodepoint(text, i)) {
    ++count;
  }
  return count;
}

struct PasteMarkerSpan {
  std::size_t begin{0};
  std::size_t end{0};  // one byte past ']'
  std::size_t id{0};
};

std::optional<std::size_t> ParseUnsignedSize(std::string_view digits) {
  if (digits.empty()) {
    return std::nullopt;
  }
  std::size_t value = 0;
  constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
  for (const char c : digits) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    const std::size_t digit = static_cast<std::size_t>(c - '0');
    if (value > (kMax - digit) / 10) {
      return std::nullopt;
    }
    value = value * 10 + digit;
  }
  return value;
}

std::optional<PasteMarkerSpan> ParsePasteMarkerAt(std::string_view text,
                                                  std::size_t pos) {
  constexpr std::string_view kPrefix = "[paste #";
  if (!text.substr(pos).starts_with(kPrefix)) {
    return std::nullopt;
  }
  std::size_t p = pos + kPrefix.size();
  const std::size_t id_start = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
    ++p;
  }
  const auto id = ParseUnsignedSize(text.substr(id_start, p - id_start));
  if (!id.has_value() || *id == 0 || p >= text.size() || text[p] != ' ') {
    return std::nullopt;
  }
  ++p;
  constexpr std::string_view kLinesSuffix = " lines]";
  constexpr std::string_view kCharsSuffix = " chars]";
  std::string_view expected_suffix = kCharsSuffix;
  if (p < text.size() && text[p] == '+') {
    expected_suffix = kLinesSuffix;
    ++p;
  }
  const std::size_t count_start = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
    ++p;
  }
  if (p == count_start || !text.substr(p).starts_with(expected_suffix)) {
    return std::nullopt;
  }
  return PasteMarkerSpan{
      .begin = pos, .end = p + expected_suffix.size(), .id = *id};
}

std::vector<PasteMarkerSpan> FindValidPasteMarkers(
    std::string_view text, const std::map<std::size_t, std::string>& pastes) {
  std::vector<PasteMarkerSpan> markers;
  if (pastes.empty()) {
    return markers;
  }
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t bracket = text.find("[paste #", pos);
    if (bracket == std::string_view::npos) {
      break;
    }
    if (const auto span = ParsePasteMarkerAt(text, bracket);
        span.has_value() && pastes.contains(span->id)) {
      markers.push_back(*span);
      pos = span->end;
    } else {
      pos = bracket + 1;
    }
  }
  return markers;
}

enum class MarkerBoundary { kStartingAt, kEndingAt, kContaining };

std::optional<PasteMarkerSpan> FindMarkerInSpans(
    const std::vector<PasteMarkerSpan>& markers, std::size_t cursor,
    MarkerBoundary boundary) {
  for (const PasteMarkerSpan& m : markers) {
    const bool matches = [&]() {
      switch (boundary) {
        case MarkerBoundary::kStartingAt:
          return m.begin == cursor;
        case MarkerBoundary::kEndingAt:
          return m.end == cursor;
        case MarkerBoundary::kContaining:
          return m.begin < cursor && cursor < m.end;
      }
      return false;
    }();
    if (matches) {
      return m;
    }
  }
  return std::nullopt;
}

std::optional<PasteMarkerSpan> FindValidPasteMarker(
    std::string_view text, std::size_t cursor, MarkerBoundary boundary,
    const std::map<std::size_t, std::string>& pastes) {
  return FindMarkerInSpans(FindValidPasteMarkers(text, pastes), cursor,
                           boundary);
}

std::size_t LineStartFor(std::string_view text, std::size_t cursor) {
  if (cursor > text.size()) {
    cursor = text.size();
  }
  if (cursor == 0) {
    return 0;
  }
  const std::size_t newline = text.rfind('\n', cursor - 1);
  return newline == std::string_view::npos ? 0 : newline + 1;
}

std::size_t LineEndFor(std::string_view text, std::size_t cursor) {
  const std::size_t from = std::min(cursor, text.size());
  const std::size_t newline = text.find('\n', from);
  return newline == std::string_view::npos ? text.size() : newline;
}

// Byte offset inside [line.begin, line.end] that renders at `column`, clamped
// to the line end when the column falls inside a wide glyph.
std::size_t OffsetForColumn(std::string_view text, const EditorLine& line,
                            int column) {
  if (column <= 0) {
    return line.begin;
  }
  std::size_t index = line.begin;
  int width = 0;
  while (index < line.end) {
    const std::size_t next = NextCodepoint(text, index);
    const int glyph = DisplayWidth(text.substr(index, next - index));
    if (width + glyph > column) {
      break;
    }
    width += glyph;
    index = next;
  }
  return index;
}

}  // namespace

std::size_t PreviousCodepoint(std::string_view text, std::size_t index) {
  if (index == 0) {
    return 0;
  }
  index = std::min(index, text.size());
  --index;
  while (index > 0 && IsContinuation(static_cast<unsigned char>(text[index]))) {
    --index;
  }
  return index;
}

std::size_t NextCodepoint(std::string_view text, std::size_t index) {
  if (index >= text.size()) {
    return text.size();
  }
  ++index;
  while (index < text.size() &&
         IsContinuation(static_cast<unsigned char>(text[index]))) {
    ++index;
  }
  return index;
}

int DisplayWidth(std::string_view text) { return VisibleWidth(text); }

EditorLayout LayoutEditor(std::string_view text, std::size_t cursor,
                          int wrap_width) {
  if (wrap_width < 1) {
    wrap_width = 1;
  }
  cursor = std::min(cursor, text.size());

  EditorLayout layout;
  std::size_t line_begin = 0;
  int line_width = 0;
  std::size_t index = 0;
  while (true) {
    if (index >= text.size() || text[index] == '\n') {
      layout.lines.push_back(
          EditorLine{.begin = line_begin, .end = index, .width = line_width});
      if (index >= text.size()) {
        break;
      }
      ++index;
      line_begin = index;
      line_width = 0;
      continue;
    }
    const std::size_t next = NextCodepoint(text, index);
    const int glyph = DisplayWidth(text.substr(index, next - index));
    if (line_width > 0 && line_width + glyph > wrap_width) {
      layout.lines.push_back(
          EditorLine{.begin = line_begin, .end = index, .width = line_width});
      line_begin = index;
      line_width = 0;
      continue;
    }
    line_width += glyph;
    index = next;
  }

  // The caret belongs to the last line whose byte range contains it, so a
  // soft wrap boundary puts the caret at the start of the next visual line.
  std::size_t cursor_line = 0;
  for (std::size_t i = 0; i < layout.lines.size(); ++i) {
    const EditorLine& line = layout.lines[i];
    if (cursor >= line.begin && cursor <= line.end) {
      cursor_line = i;
    }
  }
  layout.cursor_line = cursor_line;
  layout.cursor_column =
      DisplayWidth(text.substr(layout.lines[cursor_line].begin,
                               cursor - layout.lines[cursor_line].begin));
  return layout;
}

int AdjustEditorScroll(int scroll, int cursor_line, int visible_lines,
                       int total_lines) {
  if (visible_lines < 1) {
    visible_lines = 1;
  }
  if (total_lines < 1) {
    total_lines = 1;
  }
  const int max_scroll = std::max(0, total_lines - visible_lines);
  scroll = std::clamp(scroll, 0, max_scroll);
  if (cursor_line < scroll) {
    scroll = cursor_line;
  }
  if (cursor_line >= scroll + visible_lines) {
    scroll = cursor_line - visible_lines + 1;
  }
  return std::clamp(scroll, 0, max_scroll);
}

void PromptEditor::SnapCursor() {
  cursor_ = std::min(cursor_, text_.size());
  while (cursor_ > 0 && cursor_ < text_.size() &&
         IsContinuation(static_cast<unsigned char>(text_[cursor_]))) {
    --cursor_;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kContaining, pastes_);
      marker.has_value()) {
    cursor_ = marker->begin;
  }
}

void PromptEditor::PruneOrphanedPastes() {
  if (pastes_.empty()) {
    return;
  }
  std::set<std::size_t> active_ids;
  for (const PasteMarkerSpan& m : FindValidPasteMarkers(text_, pastes_)) {
    active_ids.insert(m.id);
  }
  std::erase_if(pastes_, [&active_ids](const auto& entry) {
    return !active_ids.contains(entry.first);
  });
}

std::string PromptEditor::ExpandedText() const {
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  if (markers.empty()) {
    return text_;
  }
  std::string expanded;
  expanded.reserve(text_.size());
  std::size_t pos = 0;
  for (const PasteMarkerSpan& m : markers) {
    expanded.append(text_, pos, m.begin - pos);
    expanded.append(pastes_.at(m.id));
    pos = m.end;
  }
  expanded.append(text_, pos, text_.size() - pos);
  return expanded;
}

void PromptEditor::SetText(std::string text, std::size_t cursor) {
  pastes_.clear();
  paste_counter_ = 0;
  text_ = std::move(text);
  cursor_ = cursor == kEditorEnd ? text_.size() : cursor;
  SnapCursor();
}

void PromptEditor::Clear() {
  text_.clear();
  cursor_ = 0;
  pastes_.clear();
  paste_counter_ = 0;
}

void PromptEditor::InsertText(std::string_view text) {
  const std::string normalized = NormalizeEditorText(text);
  if (normalized.empty()) {
    return;
  }
  text_.insert(cursor_, normalized);
  cursor_ += normalized.size();
}

void PromptEditor::InsertPaste(std::string_view text) {
  std::string normalized = NormalizeEditorText(text);
  if (normalized.empty()) {
    return;
  }
  const std::size_t lines = CountLines(normalized);
  const std::size_t chars = CountCodepoints(normalized);
  if (lines <= kLargePasteLineThreshold && chars <= kLargePasteCharThreshold) {
    text_.insert(cursor_, normalized);
    cursor_ += normalized.size();
    return;
  }
  const std::size_t id = ++paste_counter_;
  const std::string marker = lines > kLargePasteLineThreshold
                                 ? ("[paste #" + std::to_string(id) + " +" +
                                    std::to_string(lines) + " lines]")
                                 : ("[paste #" + std::to_string(id) + " " +
                                    std::to_string(chars) + " chars]");
  pastes_.emplace(id, std::move(normalized));
  text_.insert(cursor_, marker);
  cursor_ += marker.size();
}

void PromptEditor::InsertNewline() { InsertText("\n"); }

bool PromptEditor::Backspace() {
  if (cursor_ == 0) {
    return false;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kEndingAt, pastes_);
      marker.has_value()) {
    text_.erase(marker->begin, marker->end - marker->begin);
    cursor_ = marker->begin;
    PruneOrphanedPastes();
    return true;
  }
  const std::size_t previous = PreviousCodepoint(text_, cursor_);
  text_.erase(previous, cursor_ - previous);
  cursor_ = previous;
  return true;
}

bool PromptEditor::DeleteAtCursor() {
  if (cursor_ >= text_.size()) {
    return false;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kStartingAt, pastes_);
      marker.has_value()) {
    text_.erase(marker->begin, marker->end - marker->begin);
    PruneOrphanedPastes();
    return true;
  }
  const std::size_t next = NextCodepoint(text_, cursor_);
  text_.erase(cursor_, next - cursor_);
  return true;
}

bool PromptEditor::EraseToLineStart() {
  const std::size_t start = LineStartFor(text_, cursor_);
  if (start == cursor_) {
    return false;
  }
  text_.erase(start, cursor_ - start);
  cursor_ = start;
  PruneOrphanedPastes();
  return true;
}

bool PromptEditor::EraseToLineEnd() {
  const std::size_t end = LineEndFor(text_, cursor_);
  if (end == cursor_) {
    return false;
  }
  text_.erase(cursor_, end - cursor_);
  PruneOrphanedPastes();
  return true;
}

bool PromptEditor::ErasePreviousWord() {
  if (cursor_ == 0) {
    return false;
  }
  std::size_t begin = cursor_;
  while (begin > 0 && IsBlank(text_[begin - 1])) {
    --begin;
  }
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  if (const auto marker =
          FindMarkerInSpans(markers, begin, MarkerBoundary::kEndingAt);
      marker.has_value()) {
    begin = marker->begin;
  } else {
    while (begin > 0 && !IsBlank(text_[begin - 1])) {
      if (FindMarkerInSpans(markers, begin, MarkerBoundary::kEndingAt)
              .has_value()) {
        break;
      }
      begin = PreviousCodepoint(text_, begin);
    }
  }
  if (begin == cursor_) {
    return false;
  }
  text_.erase(begin, cursor_ - begin);
  cursor_ = begin;
  PruneOrphanedPastes();
  return true;
}

bool PromptEditor::MoveLeft() {
  if (cursor_ == 0) {
    return false;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kEndingAt, pastes_);
      marker.has_value()) {
    cursor_ = marker->begin;
    return true;
  }
  cursor_ = PreviousCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveRight() {
  if (cursor_ >= text_.size()) {
    return false;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kStartingAt, pastes_);
      marker.has_value()) {
    cursor_ = marker->end;
    return true;
  }
  cursor_ = NextCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveUp(int wrap_width) {
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  if (layout.cursor_line == 0) {
    return false;
  }
  const std::size_t prev_cursor = cursor_;
  const EditorLine& target = layout.lines[layout.cursor_line - 1];
  cursor_ = OffsetForColumn(text_, target, layout.cursor_column);
  SnapCursor();
  return cursor_ != prev_cursor;
}

bool PromptEditor::MoveDown(int wrap_width) {
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  if (layout.cursor_line + 1 >= layout.lines.size()) {
    return false;
  }
  const std::size_t prev_cursor = cursor_;
  std::size_t target_line_idx = layout.cursor_line + 1;
  const EditorLine& target = layout.lines[target_line_idx];
  std::size_t candidate = OffsetForColumn(text_, target, layout.cursor_column);
  if (const auto marker = FindValidPasteMarker(
          text_, candidate, MarkerBoundary::kContaining, pastes_);
      marker.has_value()) {
    if (marker->begin < target.begin) {
      std::size_t next_line = target_line_idx + 1;
      while (next_line < layout.lines.size() &&
             layout.lines[next_line].begin < marker->end) {
        ++next_line;
      }
      if (next_line < layout.lines.size()) {
        candidate = OffsetForColumn(text_, layout.lines[next_line],
                                    layout.cursor_column);
      } else {
        candidate = marker->end;
      }
    } else {
      candidate = marker->begin;
    }
  }
  cursor_ = candidate;
  SnapCursor();
  return cursor_ != prev_cursor;
}

bool PromptEditor::MoveHome() {
  const std::size_t start = LineStartFor(text_, cursor_);
  if (start == cursor_) {
    return false;
  }
  cursor_ = start;
  return true;
}

bool PromptEditor::MoveEnd() {
  const std::size_t end = LineEndFor(text_, cursor_);
  if (end == cursor_) {
    return false;
  }
  cursor_ = end;
  return true;
}

bool PromptEditor::AtFirstVisualLine(int wrap_width) const {
  return LayoutEditor(text_, cursor_, wrap_width).cursor_line == 0;
}

bool PromptEditor::AtLastVisualLine(int wrap_width) const {
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  return layout.cursor_line + 1 >= layout.lines.size();
}

}  // namespace pike::tui
