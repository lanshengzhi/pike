#include "TestDsl.hpp"
#include "pike/tui/TuiApp.hpp"

#include <string>

namespace {

using namespace pike;
using namespace pike::test;
using pike::tui::TuiOptions;

TuiOptions EditorCursorModeOpts(const char* mode) {
  TuiOptions o;
  o.tui_mode = mode;
  return o;
}

std::optional<std::pair<int, int>> FindRowOf(const VirtualTerminal& vt,
                                             std::string_view needle) {
  for (int r = 0; r < vt.Rows(); ++r) {
    if (vt.Row(r).contains(needle)) return std::pair{r, 0};
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("TuiSession: editor cursor positioning and grapheme editing") {
  SUBCASE("fullscreen keeps hidden hardware cursor at editor cursor for IME") {
    for (int pad_x : {0, 2}) {
      CAPTURE(pad_x);
      TempDir cfg;
      WriteFile(cfg.Path() + "/config.json", "{\"tui\":{\"editor_padding_x\":" +
                                                 std::to_string(pad_x) + "}}");
      TuiOptions opts = EditorCursorModeOpts("fullscreen");
      opts.runtime.spec.config_dir = cfg.Path();
      TuiHarness h{{}, std::move(opts), 90, 24};

      h.Type("hello\xe6\x88\x91");  // hello我
      const auto editor_row = FindRowOf(h.vt, "hello\xe6\x88\x91");
      REQUIRE(editor_row.has_value());
      CHECK_FALSE(h.vt.CursorVisible());
      CHECK(h.vt.CursorRow() == editor_row->first);
      CHECK(h.vt.CursorCol() == pad_x + 7);

      h.Type("\x1b[D");  // Left: before 我
      CHECK(h.vt.CursorCol() == pad_x + 5);
    }
  }

  SUBCASE("hardware cursor lands on cell boundary after wide CJK character") {
    ScopedEnv hc{"PIKE_HARDWARE_CURSOR", "1"};
    for (const char* mode : {"fullscreen", "regular"}) {
      CAPTURE(mode);
      TuiHarness h{{}, EditorCursorModeOpts(mode), 90, 24};
      h.Type(
          "\xe6\x88\x91"
          "j f d sa f");  // 我j f d sa f
      for (int i = 0; i < 10; ++i) h.Type("\x1b[D");
      CHECK(h.vt.CursorVisible());
      CHECK(h.vt.CursorCol() == 2);
      h.Type("\x1b[D");
      CHECK(h.vt.CursorCol() == 0);
    }
  }

  SUBCASE("backspace and cursor movement respect grapheme clusters") {
    ScopedEnv hc{"PIKE_HARDWARE_CURSOR", "1"};
    TuiHarness h{{}, EditorCursorModeOpts("regular"), 80, 24};

    // ZWJ emoji (U+1F468 U+200D U+1F4BB) is one grapheme of width 2.
    h.Type("q\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x92\xbb");
    h.Type("\x7f");  // Backspace removes the whole emoji, not just the laptop.
    CHECK(h.vt.CursorCol() == 1);
    const auto row = FindRowOf(h.vt, "q");
    REQUIRE(row.has_value());
    CHECK(h.vt.Row(row->first).find("\xf0\x9f\x91\xa8") == std::string::npos);

    // Combining sequence e + U+0301 is one grapheme of width 1.
    h.Type("e\xcc\x81");
    h.Type("\x7f");
    CHECK(h.vt.CursorCol() == 1);
    CHECK(h.vt.Row(row->first) == "q");

    // Left/Right skip the whole grapheme.
    h.Type("\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x92\xbb");
    h.Type("\x01");  // Ctrl+A
    CHECK(h.vt.CursorCol() == 0);
    h.Type("\x1b[C");  // Right
    CHECK(h.vt.CursorCol() == 1);
    h.Type("\x1b[C");  // Right over the whole emoji
    CHECK(h.vt.CursorCol() == 3);
    h.Type("\x1b[D");  // Left back over the whole emoji
    CHECK(h.vt.CursorCol() == 1);
  }

  SUBCASE("ZWJ emoji wraps by display width rather than codepoint sum") {
    TuiHarness h{{}, EditorCursorModeOpts("regular"), 12, 24};
    const std::string emoji = "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x92\xbb";
    h.Type(emoji + emoji + emoji);  // 6 columns total
    int rows_with_emoji = 0;
    for (int r = 0; r < h.vt.Rows(); ++r) {
      if (h.vt.Row(r).contains(emoji)) ++rows_with_emoji;
    }
    CHECK(rows_with_emoji == 1);
  }
}
