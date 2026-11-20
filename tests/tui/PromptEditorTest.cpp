#include <doctest/doctest.h>

#include "PromptEditor.hpp"

#include <string>

namespace {

using pike::tui::AdjustEditorScroll;
using pike::tui::DisplayWidth;
using pike::tui::EditorLayout;
using pike::tui::kEditorEnd;
using pike::tui::LayoutEditor;
using pike::tui::NextCodepoint;
using pike::tui::PreviousCodepoint;
using pike::tui::PromptEditor;

}  // namespace

TEST_CASE("PromptEditor: typing inserts at the caret") {
  PromptEditor editor;
  editor.InsertText("hello");
  CHECK(editor.text() == "hello");
  CHECK(editor.cursor() == 5);
  editor.MoveLeft();
  editor.MoveLeft();
  editor.InsertText("XY");
  CHECK(editor.text() == "helXYlo");
  CHECK(editor.cursor() == 5);
}

TEST_CASE("PromptEditor: Enter-style newline insertion keeps line structure") {
  PromptEditor editor;
  editor.InsertText("one");
  editor.InsertNewline();
  editor.InsertText("two");
  CHECK(editor.text() == "one\ntwo");

  const EditorLayout layout = LayoutEditor(editor.text(), editor.cursor(), 20);
  REQUIRE(layout.lines.size() == 2);
  CHECK(layout.cursor_line == 1);
  CHECK(layout.cursor_column == 3);
  CHECK(layout.lines[0].begin == 0);
  CHECK(layout.lines[0].end == 3);
  CHECK(layout.lines[1].begin == 4);
  CHECK(layout.lines[1].end == 7);
}

TEST_CASE("PromptEditor: pasted CRLF and tabs are normalised") {
  PromptEditor editor;
  editor.InsertText("a\r\nb\rc\td");
  CHECK(editor.text() == "a\nb\nc d");
}

TEST_CASE("PromptEditor: caret motion is UTF-8 aware") {
  const std::string text = "h\xC3\xA9llo \xE4\xB8\x96";  // héllo 世
  PromptEditor editor;
  editor.SetText(text);
  CHECK(editor.cursor() == text.size());

  editor.MoveLeft();  // before 世
  CHECK(editor.cursor() == text.size() - 3);
  editor.MoveLeft();  // before the space
  CHECK(editor.cursor() == text.size() - 4);
  editor.MoveRight();
  CHECK(editor.cursor() == text.size() - 3);

  // Backspace removes the whole code point, never a partial sequence.
  editor.MoveRight();
  editor.Backspace();
  CHECK(editor.text() == "h\xC3\xA9llo ");

  editor.MoveHome();
  CHECK(editor.cursor() == 0);
  editor.MoveRight();
  CHECK(editor.cursor() == 1);  // 'h'
  editor.MoveRight();
  CHECK(editor.cursor() == 3);  // past 'é'
  editor.DeleteAtCursor();
  CHECK(editor.text() == "h\xC3\xA9lo ");
}

TEST_CASE("PromptEditor: Delete joins and Backspace re-joins lines") {
  PromptEditor editor;
  editor.SetText("ab\ncd", 2);  // caret between 'b' and '\n'
  CHECK(editor.DeleteAtCursor());
  CHECK(editor.text() == "abcd");
  CHECK(editor.cursor() == 2);

  editor.SetText("ab\ncd", 3);  // caret after the newline
  CHECK(editor.Backspace());
  CHECK(editor.text() == "abcd");
  CHECK(editor.cursor() == 2);

  // Backspace at the very start is a no-op.
  editor.SetText("abc", 0);
  CHECK_FALSE(editor.Backspace());
  CHECK(editor.text() == "abc");
}

TEST_CASE("PromptEditor: Home and End operate on the logical line") {
  PromptEditor editor;
  editor.SetText("first\nsecond", kEditorEnd);
  editor.MoveHome();
  CHECK(editor.cursor() == 6);
  editor.MoveEnd();
  CHECK(editor.cursor() == 12);
  editor.SetText("first\nsecond", 2);
  editor.MoveHome();
  CHECK(editor.cursor() == 0);
  editor.MoveEnd();
  CHECK(editor.cursor() == 5);
}

TEST_CASE("PromptEditor: Ctrl+U erases to the line start only") {
  PromptEditor editor;
  editor.SetText("keep\nremove this", kEditorEnd);
  CHECK(editor.EraseToLineStart());
  CHECK(editor.text() == "keep\n");
  CHECK(editor.cursor() == 5);
  CHECK_FALSE(editor.EraseToLineStart());
  // On a single-line prompt Ctrl+U still clears everything before the caret.
  editor.SetText("hello", kEditorEnd);
  CHECK(editor.EraseToLineStart());
  CHECK(editor.text().empty());
}

TEST_CASE("PromptEditor: Ctrl+W erases the previous word") {
  PromptEditor editor;
  editor.SetText("alpha beta gamma", kEditorEnd);
  CHECK(editor.ErasePreviousWord());
  CHECK(editor.text() == "alpha beta ");
  CHECK(editor.ErasePreviousWord());
  CHECK(editor.text() == "alpha ");
  CHECK(editor.ErasePreviousWord());
  CHECK(editor.text().empty());

  // Newlines separate words too.
  editor.SetText("line one\nline two", kEditorEnd);
  CHECK(editor.ErasePreviousWord());
  CHECK(editor.text() == "line one\nline ");
}

TEST_CASE("PromptEditor: Up and Down move between visual lines") {
  PromptEditor editor;
  editor.SetText("abc\ndefgh\nij", kEditorEnd);  // caret at line 2, column 2
  CHECK(editor.MoveUp(20));
  CHECK(editor.cursor() == 6);  // line 1, column 2
  CHECK(editor.MoveUp(20));
  CHECK(editor.cursor() == 2);  // line 0, column 2
  CHECK_FALSE(editor.MoveUp(20));
  CHECK(editor.MoveDown(20));
  CHECK(editor.cursor() == 6);
  CHECK(editor.MoveDown(20));
  CHECK(editor.cursor() == 12);
  CHECK_FALSE(editor.MoveDown(20));

  // A short target line clamps the column to its end.
  editor.SetText("longer line\nab\nlonger again", 15 + 5);
  CHECK(editor.MoveUp(40));
  CHECK(editor.cursor() == 14);  // clamped to the end of "ab"
  // The clamped column is re-derived from the caret after each jump.
  CHECK(editor.MoveUp(40));
  CHECK(editor.cursor() == 2);
}

TEST_CASE("PromptEditor: soft wrapping produces visual lines") {
  const std::string text = "abcdefghij";  // 10 columns
  const EditorLayout layout = LayoutEditor(text, text.size(), 4);
  REQUIRE(layout.lines.size() == 3);
  CHECK(layout.lines[0].begin == 0);
  CHECK(layout.lines[0].end == 4);
  CHECK(layout.lines[1].end == 8);
  CHECK(layout.lines[2].end == 10);
  CHECK(layout.cursor_line == 2);
  CHECK(layout.cursor_column == 2);

  // The caret at a soft wrap boundary belongs to the next visual line.
  const EditorLayout boundary = LayoutEditor(text, 4, 4);
  CHECK(boundary.cursor_line == 1);
  CHECK(boundary.cursor_column == 0);
}

TEST_CASE("PromptEditor: layout keeps empty lines addressable") {
  const std::string text = "a\n\nb";
  const EditorLayout layout = LayoutEditor(text, 2, 40);  // caret on empty line
  REQUIRE(layout.lines.size() == 3);
  CHECK(layout.lines[1].begin == 2);
  CHECK(layout.lines[1].end == 2);
  CHECK(layout.cursor_line == 1);
  CHECK(layout.cursor_column == 0);

  const EditorLayout trailing = LayoutEditor("a\n", 2, 40);
  REQUIRE(trailing.lines.size() == 2);
  CHECK(trailing.cursor_line == 1);
}

TEST_CASE(
    "PromptEditor: wide glyphs advance the layout by their display width") {
  const std::string text = "\xE4\xB8\x96\xE7\x95\x8C";  // 世界
  const EditorLayout layout = LayoutEditor(text, text.size(), 40);
  REQUIRE(layout.lines.size() == 1);
  CHECK(layout.lines[0].width == 4);
  CHECK(layout.cursor_column == 4);
}

TEST_CASE("PromptEditor: visual line edges drive history vs cursor motion") {
  PromptEditor editor;
  editor.SetText("one\ntwo", kEditorEnd);
  CHECK_FALSE(editor.AtFirstVisualLine(40));
  CHECK(editor.AtLastVisualLine(40));
  editor.MoveHome();
  CHECK(editor.cursor() == 4);
  CHECK_FALSE(editor.AtFirstVisualLine(40));
  CHECK(editor.AtLastVisualLine(40));
  CHECK(editor.MoveUp(40));
  CHECK(editor.cursor() == 0);
  CHECK(editor.AtFirstVisualLine(40));
  CHECK_FALSE(editor.AtLastVisualLine(40));

  PromptEditor single;
  single.SetText("only", kEditorEnd);
  CHECK(single.AtFirstVisualLine(40));
  CHECK(single.AtLastVisualLine(40));
}

TEST_CASE("PromptEditor: scroll window follows the caret and clamps") {
  CHECK(AdjustEditorScroll(0, 0, 3, 10) == 0);
  CHECK(AdjustEditorScroll(0, 2, 3, 10) == 0);
  CHECK(AdjustEditorScroll(0, 3, 3, 10) == 1);
  CHECK(AdjustEditorScroll(5, 2, 3, 10) == 2);
  CHECK(AdjustEditorScroll(9, 9, 3, 10) == 7);
  // Shrinking the window (terminal resize) pulls the window back.
  CHECK(AdjustEditorScroll(4, 1, 8, 10) == 1);
  // A single-line buffer never scrolls.
  CHECK(AdjustEditorScroll(3, 0, 1, 1) == 0);
}

TEST_CASE("PromptEditor: codepoint helpers scan UTF-8 boundaries") {
  const std::string text = "a\xC3\xA9\xE4\xB8\x96";
  CHECK(NextCodepoint(text, 0) == 1);
  CHECK(NextCodepoint(text, 1) == 3);
  CHECK(NextCodepoint(text, 3) == 6);
  CHECK(NextCodepoint(text, 6) == 6);
  CHECK(PreviousCodepoint(text, 6) == 3);
  CHECK(PreviousCodepoint(text, 3) == 1);
  CHECK(PreviousCodepoint(text, 0) == 0);

  CHECK(DisplayWidth("abc") == 3);
  CHECK(DisplayWidth("\xE4\xB8\x96") == 2);
}

TEST_CASE("PromptEditor: SetText snaps an interior caret to a boundary") {
  PromptEditor editor;
  editor.SetText("a\xC3\xA9", 2);  // inside the 2-byte 'é'
  CHECK(editor.cursor() == 1);
  editor.SetText("abc", 99);
  CHECK(editor.cursor() == 3);
}
