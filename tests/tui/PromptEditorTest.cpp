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

TEST_CASE("PromptEditor: small and large paste marker thresholds") {
  SUBCASE("empty or control-only paste is a no-op") {
    PromptEditor editor;
    std::string ctrl_only;
    ctrl_only.push_back('\x00');
    ctrl_only.push_back('\x1b');
    ctrl_only.push_back('\x7f');
    editor.InsertPaste("");
    editor.InsertPaste(ctrl_only);
    CHECK(editor.empty());
    CHECK(editor.ExpandedText().empty());

    // Subsequent large paste still receives #1.
    std::string eleven_lines;
    for (int i = 0; i < 11; ++i) {
      if (i > 0) eleven_lines.push_back('\n');
      eleven_lines += "line";
    }
    editor.InsertPaste(eleven_lines);
    CHECK(editor.text() == "[paste #1 +11 lines]");
    CHECK(editor.ExpandedText() == eleven_lines);
  }

  SUBCASE("boundary 10 lines and 1000 chars inserts directly without marker") {
    PromptEditor editor;
    std::string ten_lines;
    for (int i = 0; i < 10; ++i) {
      if (i > 0) ten_lines += "\r\n";
      ten_lines += "row\tval";
    }
    ten_lines.push_back('\x07');
    ten_lines.push_back('\x7f');
    editor.InsertPaste(ten_lines);
    CHECK(editor.text().find("[paste #") == std::string::npos);
    CHECK(editor.ExpandedText() == editor.text());
    CHECK(editor.text().find('\r') == std::string::npos);
    CHECK(editor.text().find('\t') == std::string::npos);
    CHECK(editor.text().find('\x07') == std::string::npos);
    CHECK(editor.text().find('\x7f') == std::string::npos);

    editor.Clear();
    const std::string exact_1000(1000, 'a');
    editor.InsertPaste(exact_1000);
    CHECK(editor.text() == exact_1000);
    CHECK(editor.ExpandedText() == exact_1000);
  }

  SUBCASE("UTF-8 multi-byte code point count drives char threshold") {
    PromptEditor editor;
    // 500 x 3-byte code points = 1500 bytes, but 500 code points <= 1000.
    std::string utf8_500;
    for (int i = 0; i < 500; ++i) {
      utf8_500 += "\xE4\xB8\x96";
    }
    editor.InsertPaste(utf8_500);
    CHECK(editor.text() == utf8_500);

    editor.Clear();
    // 1001 x 2-byte code points > 1000 chars -> char marker.
    std::string utf8_1001;
    for (int i = 0; i < 1001; ++i) {
      utf8_1001 += "\xC3\xA9";
    }
    editor.InsertPaste(utf8_1001);
    CHECK(editor.text() == "[paste #1 1001 chars]");
    CHECK(editor.ExpandedText() == utf8_1001);
  }

  SUBCASE("lines threshold takes precedence over chars threshold") {
    PromptEditor editor;
    std::string eleven_long_lines;
    for (int i = 0; i < 11; ++i) {
      if (i > 0) eleven_long_lines.push_back('\n');
      eleven_long_lines.append(120, 'x');
    }
    editor.InsertPaste(eleven_long_lines);
    CHECK(editor.text() == "[paste #1 +11 lines]");
    CHECK(editor.ExpandedText() == eleven_long_lines);
  }
}

TEST_CASE(
    "PromptEditor: ExpandedText is linear, non-recursive, and ignores literal "
    "markers") {
  PromptEditor editor;
  std::string payload1 = "header\n[paste #2 +12 lines]\n";
  for (int i = 0; i < 10; ++i) {
    payload1 += "p1_" + std::to_string(i) + "\n";
  }
  std::string payload2;
  for (int i = 0; i < 12; ++i) {
    if (i > 0) payload2.push_back('\n');
    payload2 += "p2_" + std::to_string(i);
  }

  editor.InsertText("start ");
  editor.InsertPaste(payload1);
  editor.InsertText(" [paste #99 +5 lines] [paste #");
  editor.InsertPaste(payload2);
  editor.InsertText(" end");

  CHECK(editor.text() ==
        "start [paste #1 +13 lines] [paste #99 +5 lines] [paste #[paste #2 "
        "+12 lines] end");
  CHECK(editor.ExpandedText() == "start " + payload1 +
                                     " [paste #99 +5 lines] [paste #" +
                                     payload2 + " end");
}

TEST_CASE("PromptEditor: atomic paste marker navigation, deletion, and reset") {
  std::string p1;
  for (int i = 0; i < 11; ++i) {
    if (i > 0) p1.push_back('\n');
    p1 += "alpha" + std::to_string(i);
  }
  const std::string p2(1005, 'z');

  SUBCASE("MoveLeft and MoveRight jump over valid markers atomically") {
    PromptEditor editor;
    editor.InsertText("A");
    editor.InsertPaste(p1);
    editor.InsertText("B");
    const std::string marker = "[paste #1 +11 lines]";
    REQUIRE(editor.text() == "A" + marker + "B");
    CHECK(editor.cursor() == editor.text().size());

    CHECK(editor.MoveLeft());
    CHECK(editor.cursor() == 1 + marker.size());
    CHECK(editor.MoveLeft());
    CHECK(editor.cursor() == 1);
    CHECK(editor.MoveLeft());
    CHECK(editor.cursor() == 0);

    CHECK(editor.MoveRight());
    CHECK(editor.cursor() == 1);
    CHECK(editor.MoveRight());
    CHECK(editor.cursor() == 1 + marker.size());
    CHECK(editor.MoveRight());
    CHECK(editor.cursor() == editor.text().size());
  }

  SUBCASE("manually typed marker-like text is not atomic") {
    PromptEditor editor;
    editor.InsertText("[paste #99 +5 lines]");
    CHECK(editor.MoveHome());
    CHECK(editor.MoveRight());
    CHECK(editor.cursor() == 1);
  }

  SUBCASE("MoveUp and MoveDown snap out of wrapped markers without trapping") {
    PromptEditor editor;
    editor.InsertText("ab");
    editor.InsertPaste(p1);
    editor.InsertText("cd\nef");
    // Caret starts at end of "ef".
    CHECK(editor.MoveUp(10));
    CHECK(editor.cursor() < editor.text().find("ef"));
    // Caret must not sit inside the marker body.
    const std::size_t m_start = editor.text().find("[paste #1 +11 lines]");
    const std::size_t m_end =
        m_start + std::string("[paste #1 +11 lines]").size();
    CHECK((editor.cursor() <= m_start || editor.cursor() >= m_end));

    // From line start, MoveDown past a wrapped marker reaches line "ef".
    PromptEditor wrapped;
    wrapped.InsertText("ab");
    wrapped.InsertPaste(p1);
    wrapped.InsertText("cd\nef");
    while (wrapped.MoveLeft()) {
    }
    CHECK(wrapped.cursor() == 0);
    CHECK(wrapped.MoveDown(10));
    CHECK(wrapped.cursor() >= wrapped.text().find("ef"));
  }

  SUBCASE(
      "Backspace, DeleteAtCursor, and ErasePreviousWord remove whole marker "
      "and prune orphan") {
    PromptEditor editor;
    editor.InsertText("A");
    editor.InsertPaste(p1);
    editor.InsertText("B");
    CHECK(editor.MoveLeft());  // before B, after marker
    CHECK(editor.Backspace());
    CHECK(editor.text() == "AB");
    CHECK(editor.cursor() == 1);
    // Re-typing the old marker text must stay literal because #1 was pruned.
    editor.InsertText("[paste #1 +11 lines]");
    CHECK(editor.ExpandedText() == editor.text());

    editor.Clear();
    editor.InsertText("A");
    editor.InsertPaste(p2);  // now #1 again after Clear()
    editor.InsertText("B");
    CHECK(editor.text() == "A[paste #1 1005 chars]B");
    CHECK(editor.MoveHome());
    CHECK(editor.MoveRight());  // before marker
    CHECK(editor.DeleteAtCursor());
    CHECK(editor.text() == "AB");
    editor.InsertText("[paste #1 1005 chars]");
    CHECK(editor.ExpandedText() == editor.text());

    // ErasePreviousWord deletes trailing word without eating marker, then
    // deletes marker atomically.
    editor.Clear();
    editor.InsertText("pre ");
    editor.InsertPaste(p1);
    editor.InsertText("tail");
    CHECK(editor.ErasePreviousWord());
    CHECK(editor.text() == "pre [paste #1 +11 lines]");
    CHECK(editor.ErasePreviousWord());
    CHECK(editor.text() == "pre ");
    editor.InsertText("[paste #1 +11 lines]");
    CHECK(editor.ExpandedText() == editor.text());
  }

  SUBCASE("EraseToLineStart, EraseToLineEnd, and SetText clean marker state") {
    PromptEditor editor;
    editor.InsertText("keep\n");
    editor.InsertPaste(p1);
    editor.InsertText(" ");
    editor.InsertPaste(p2);
    CHECK(editor.EraseToLineStart());
    CHECK(editor.text() == "keep\n");
    editor.InsertText("[paste #1 +11 lines] [paste #2 1005 chars]");
    CHECK(editor.ExpandedText() == editor.text());

    editor.Clear();
    editor.InsertPaste(p1);
    CHECK(editor.MoveHome());
    CHECK(editor.EraseToLineEnd());
    CHECK(editor.empty());
    editor.InsertText("[paste #1 +11 lines]");
    CHECK(editor.ExpandedText() == editor.text());

    editor.SetText("fresh");
    editor.InsertPaste(p2);
    CHECK(editor.text() == "fresh[paste #1 1005 chars]");
    CHECK(editor.ExpandedText() == "fresh" + p2);
  }
}
