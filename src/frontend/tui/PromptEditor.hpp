#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// Sentinel meaning "place the caret at the end of the buffer".
inline constexpr std::size_t kEditorEnd = std::string::npos;

// UTF-8 byte helpers. Invalid bytes count as one code point so editing always
// makes forward progress.
[[nodiscard]] std::size_t PreviousCodepoint(std::string_view text,
                                            std::size_t index);
[[nodiscard]] std::size_t NextCodepoint(std::string_view text,
                                        std::size_t index);

// Terminal column width of a UTF-8 fragment (0 for combining glyphs).
[[nodiscard]] int DisplayWidth(std::string_view text);

// One visual line produced by soft-wrapping the buffer at a column width.
// `begin == end` is an empty line; `end` is one byte past the content and the
// byte at `end` is either '\n', the start of the next soft-wrapped line, or
// the end of the buffer.
struct EditorLine {
  std::size_t begin{0};
  std::size_t end{0};
  int width{0};
};

struct EditorLayout {
  std::vector<EditorLine> lines{};
  std::size_t cursor_line{0};
  int cursor_column{0};
};

// Wraps `text` into visual lines no wider than `wrap_width` display columns
// (a single wide glyph is allowed to overhang an empty line) and resolves the
// caret to a visual line/column. Always produces at least one line.
[[nodiscard]] EditorLayout LayoutEditor(std::string_view text,
                                        std::size_t cursor, int wrap_width);

// Scrolls a `visible_lines` window the minimum amount needed to keep
// `cursor_line` visible inside `total_lines`, clamped to a valid range.
[[nodiscard]] int AdjustEditorScroll(int scroll, int cursor_line,
                                     int visible_lines, int total_lines);

// Multi-line UTF-8 prompt buffer with a byte-offset caret. Every mutation
// keeps the caret on a code point boundary; all motion is code-point and
// visual-line aware so the renderer never splits a glyph.
class PromptEditor {
 public:
  [[nodiscard]] const std::string& text() const { return text_; }
  [[nodiscard]] std::string ExpandedText() const;
  [[nodiscard]] std::size_t cursor() const { return cursor_; }
  [[nodiscard]] bool empty() const { return text_.empty(); }

  // Replaces the buffer; `cursor` is clamped and snapped to a code point
  // boundary (kEditorEnd = caret at the end).
  void SetText(std::string text, std::size_t cursor = kEditorEnd);
  void Clear();

  // Inserts text at the caret. CRLF and lone CR become '\n', tabs become a
  // space, and other control bytes (< 0x20 except '\n', plus 0x7F) are dropped
  // so the layout stays 1:1 with displayable columns.
  void InsertText(std::string_view text);
  // Inserts a bracketed paste at the caret. Normalizes CRLF/CR to '\n', tabs
  // to a single space (matching InsertText; pi editor.ts expands tabs to 4
  // spaces), and strips non-printable control bytes (< 0x20 except '\n', plus
  // 0x7F). Small pastes (<= 10 lines AND <= 1000 UTF-8 code points) insert
  // directly; larger pastes store the payload under a monotonically increasing
  // ID (#1, #2, ...) and insert an atomic `[paste #<id> +<N> lines]` or
  // `[paste #<id> <M> chars]` marker expanded by ExpandedText().
  void InsertPaste(std::string_view text);
  void InsertNewline();

  // Editing. Each returns true when the buffer changed.
  bool Backspace();
  bool DeleteAtCursor();
  bool EraseToLineStart();   // Ctrl+U: erase [line start, caret)
  bool EraseToLineEnd();     // Ctrl+K: erase [caret, line end)
  bool ErasePreviousWord();  // Ctrl+W: erase the previous word

  // Caret motion. Each returns true when the caret moved.
  bool MoveLeft();
  bool MoveRight();
  bool MoveUp(int wrap_width);    // previous visual line, same column
  bool MoveDown(int wrap_width);  // next visual line, same column
  bool MoveHome();                // start of the logical line
  bool MoveEnd();                 // end of the logical line

  [[nodiscard]] bool AtFirstVisualLine(int wrap_width) const;
  [[nodiscard]] bool AtLastVisualLine(int wrap_width) const;

 private:
  void SnapCursor();
  void PruneOrphanedPastes();

  std::string text_{};
  std::size_t cursor_{0};
  std::map<std::size_t, std::string> pastes_{};
  std::size_t paste_counter_{0};
};

}  // namespace pike::tui
