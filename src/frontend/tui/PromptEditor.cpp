#include "PromptEditor.hpp"

#include "TextLayout.hpp"

#include <algorithm>
#include <utility>

namespace pike::tui {
namespace {

bool IsContinuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

bool IsBlank(char c) { return c == ' ' || c == '\t' || c == '\n'; }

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
}

void PromptEditor::SetText(std::string text, std::size_t cursor) {
  text_ = std::move(text);
  cursor_ = cursor == kEditorEnd ? text_.size() : cursor;
  SnapCursor();
}

void PromptEditor::Clear() {
  text_.clear();
  cursor_ = 0;
}

void PromptEditor::InsertText(std::string_view text) {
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
    if (static_cast<unsigned char>(c) < 0x20 && c != '\n') {
      continue;
    }
    normalized += c;
  }
  if (normalized.empty()) {
    return;
  }
  text_.insert(cursor_, normalized);
  cursor_ += normalized.size();
}

void PromptEditor::InsertNewline() { InsertText("\n"); }

bool PromptEditor::Backspace() {
  if (cursor_ == 0) {
    return false;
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
  return true;
}

bool PromptEditor::EraseToLineEnd() {
  const std::size_t end = LineEndFor(text_, cursor_);
  if (end == cursor_) {
    return false;
  }
  text_.erase(cursor_, end - cursor_);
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
  while (begin > 0 && !IsBlank(text_[begin - 1])) {
    begin = PreviousCodepoint(text_, begin);
  }
  if (begin == cursor_) {
    return false;
  }
  text_.erase(begin, cursor_ - begin);
  cursor_ = begin;
  return true;
}

bool PromptEditor::MoveLeft() {
  if (cursor_ == 0) {
    return false;
  }
  cursor_ = PreviousCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveRight() {
  if (cursor_ >= text_.size()) {
    return false;
  }
  cursor_ = NextCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveUp(int wrap_width) {
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  if (layout.cursor_line == 0) {
    return false;
  }
  const EditorLine& target = layout.lines[layout.cursor_line - 1];
  cursor_ = OffsetForColumn(text_, target, layout.cursor_column);
  return true;
}

bool PromptEditor::MoveDown(int wrap_width) {
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  if (layout.cursor_line + 1 >= layout.lines.size()) {
    return false;
  }
  const EditorLine& target = layout.lines[layout.cursor_line + 1];
  cursor_ = OffsetForColumn(text_, target, layout.cursor_column);
  return true;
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
