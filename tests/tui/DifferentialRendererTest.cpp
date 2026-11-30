#include <doctest/doctest.h>

#include "DifferentialRenderer.hpp"
#include "InlineImage.hpp"
#include "MarkdownRenderer.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"

#include <utility>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::tui::CompositeOverlay;
using pike::tui::DeleteKittyImage;
using pike::tui::DifferentialRenderer;
using pike::tui::EncodeITerm2Image;
using pike::tui::EncodeKittyImage;
using pike::tui::FormatHyperlink;
using pike::tui::FrameInput;
using pike::tui::FullscreenExitOutput;
using pike::tui::GetImageLineExtent;
using pike::tui::HideImagesUnderOverlay;
using pike::tui::ImageProtocol;
using pike::tui::IsImageLine;
using pike::tui::MarkdownRenderOptions;
using pike::tui::OverlaySpec;
using pike::tui::PadToWidth;
using pike::tui::RenderInlineImageLines;
using pike::tui::RenderMarkdownLines;
using pike::tui::ScrollbarMode;
using pike::tui::SliceByColumn;
using pike::tui::StripAnsi;
using pike::tui::StripImageSequences;
using pike::tui::TerminalCapabilities;
using pike::tui::Theme;
using pike::tui::TranscriptRenderOptions;
using pike::tui::TranscriptView;
using pike::tui::TruncateToWidth;
using pike::tui::TuiMode;
using pike::tui::VisibleWidth;
using pike::tui::WrapAnsiText;

}  // namespace

TEST_CASE("TextLayout: utf8proc width, ANSI stripping, slicing, and wrapping") {
  const std::pair<std::string_view, int> widths[] = {
      {"hello", 5},
      {"\x1b[1;32mhello\x1b[0m", 5},
      {"\xE4\xB8\x96\xE7\x95\x8C", 4},  // Two double-width CJK glyphs.
      {"e\xCC\x81", 1},                 // Combining accent adds no width.
  };
  for (const auto& [text, width] : widths) {
    CAPTURE(text);
    CHECK(VisibleWidth(text) == width);
  }
  // OSC 8 hyperlink does not add visible width.
  const std::string link = FormatHyperlink("docs", "https://example.com",
                                           /*hyperlinks_enabled=*/true);
  CHECK(link.find("\x1b]8;;https://example.com\x07") != std::string::npos);
  CHECK(VisibleWidth(link) == 4);
  CHECK(StripAnsi(link) == "docs");

  const std::string fallback = FormatHyperlink("docs", "https://example.com",
                                               /*hyperlinks_enabled=*/false);
  CHECK(fallback.find("\x1b]8;") == std::string::npos);
  CHECK(StripAnsi(fallback) == "docs (https://example.com)");

  // ANSI-preserving wrap carries SGR color onto continuation lines.
  const std::vector<std::string> wrapped =
      WrapAnsiText("\x1b[31malpha beta gamma\x1b[0m", 10);
  REQUIRE(wrapped.size() >= 2);
  CHECK(VisibleWidth(wrapped[0]) <= 10);
  CHECK(wrapped[0].find("\x1b[0m") != std::string::npos);
  CHECK(wrapped[1].find("\x1b[31m") != std::string::npos);

  // Column slicing preserves style and never exceeds bounds.
  const auto slice = SliceByColumn("\x1b[32mabcdef\x1b[0m", 2, 5);
  CHECK(slice.width == 3);
  CHECK(StripAnsi(slice.text) == "cde");
  CHECK(slice.text.find("\x1b[32m") != std::string::npos);

  CHECK(VisibleWidth(PadToWidth("hi", 6)) == 6);
  CHECK(StripAnsi(TruncateToWidth("abcdefghij", 6)) == "abc...");
}

TEST_CASE(
    "MarkdownRenderer: renders headings, code blocks, lists, links, and "
    "tables") {
  const Theme theme = Theme::Dark(true);
  const std::string md =
      "# Title\n\n"
      "Paragraph with **bold**, `code`, and [link](https://pike.dev).\n\n"
      "- item one\n"
      "- [x] done task\n\n"
      "```cpp\n"
      "int main() { return 0; }\n"
      "```\n\n"
      "| ColA | ColB |\n"
      "| --- | --- |\n"
      "| 1 | 2 |\n";

  const std::vector<std::string> lines = RenderMarkdownLines(
      md, 60, theme, MarkdownRenderOptions{.hyperlinks = true});
  REQUIRE(!lines.empty());

  std::string joined;
  for (const std::string& l : lines) {
    CHECK(VisibleWidth(l) <= 60);
    joined += StripAnsi(l) + "\n";
  }
  CHECK(joined.find("Title") != std::string::npos);
  CHECK(joined.find("# Title") == std::string::npos);
  CHECK(lines.front().find("\x1b[1m") != std::string::npos);
  CHECK(lines.front().find("\x1b[4m") != std::string::npos);
  CHECK(joined.find("Paragraph with bold, code, and link.") !=
        std::string::npos);
  CHECK(joined.find("- item one") != std::string::npos);
  CHECK(joined.find("- [x] done task") != std::string::npos);
  CHECK(joined.find("```cpp") != std::string::npos);
  CHECK(joined.find("int main()") != std::string::npos);
  CHECK(joined.find("ColA") != std::string::npos);

  // Verify OSC 8 sequence was emitted for the markdown link.
  bool saw_osc8 = false;
  for (const std::string& l : lines) {
    if (l.find("\x1b]8;;https://pike.dev\x07") != std::string::npos) {
      saw_osc8 = true;
    }
  }
  CHECK(saw_osc8);
}

TEST_CASE(
    "MarkdownRenderer: Pi visual polish for headings, quotes, lists, hr, "
    "code, tables, and links") {
  const Theme theme = Theme::Dark(true);
  const std::string heading_sgr =
      theme.FgSgr(pike::tui::ThemeToken::kMdHeading);
  const std::string quote_border_sgr =
      theme.FgSgr(pike::tui::ThemeToken::kMdQuoteBorder);
  const std::string quote_sgr = theme.FgSgr(pike::tui::ThemeToken::kMdQuote);
  const std::string code_border_sgr =
      theme.FgSgr(pike::tui::ThemeToken::kMdCodeBlockBorder);
  const std::string code_block_sgr =
      theme.FgSgr(pike::tui::ThemeToken::kMdCodeBlock);
  const std::string list_sgr =
      theme.FgSgr(pike::tui::ThemeToken::kMdListBullet);
  const std::string hr_sgr = theme.FgSgr(pike::tui::ThemeToken::kMdHr);

  SUBCASE("headings H1/H2/H3 and inline reset restoration") {
    const auto lines = RenderMarkdownLines(
        "# Main `code` End\n\n## Sub\n\n### Third", 80, theme);
    REQUIRE(lines.size() >= 5);
    CHECK(StripAnsi(lines[0]) == "Main code End");
    CHECK(lines[0].find(heading_sgr) != std::string::npos);
    CHECK(lines[0].find("\x1b[1m") != std::string::npos);
    CHECK(lines[0].find("\x1b[4m") != std::string::npos);
    // Heading style restored after inline code's \x1b[0m reset.
    const std::size_t code_reset = lines[0].find("\x1b[0m");
    REQUIRE(code_reset != std::string::npos);
    CHECK(lines[0].find(heading_sgr, code_reset + 1) != std::string::npos);

    CHECK(StripAnsi(lines[2]) == "Sub");
    CHECK(lines[2].find("\x1b[1m") != std::string::npos);
    CHECK(lines[2].find("\x1b[4m") == std::string::npos);

    CHECK(StripAnsi(lines[4]) == "### Third");
    CHECK(lines[4].find(heading_sgr) != std::string::npos);
    CHECK(lines[4].find("\x1b[1m") != std::string::npos);
  }

  SUBCASE("blockquotes border, italic styling, separators, and narrow width") {
    const auto lines = RenderMarkdownLines(
        "> First **bold** quote\n>\n> Second quote", 60, theme);
    REQUIRE(lines.size() == 3);
    CHECK(StripAnsi(lines[0]) == "│ First bold quote");
    CHECK(StripAnsi(lines[1]) == "│ ");
    CHECK(StripAnsi(lines[2]) == "│ Second quote");
    CHECK(lines[0].find(quote_border_sgr) != std::string::npos);
    CHECK(lines[0].find(quote_sgr) != std::string::npos);
    CHECK(lines[0].find("\x1b[3m") != std::string::npos);

    // Extremely narrow width never overflows or explodes on nested quotes.
    const auto narrow = RenderMarkdownLines("> > nested text", 2, theme);
    REQUIRE(!narrow.empty());
    for (const std::string& l : narrow) {
      CHECK(VisibleWidth(l) <= 2);
    }

    // Nested quote followed by outer quote paragraph preserves outer separator.
    const auto nested_sep =
        RenderMarkdownLines("> > inner\n>\n> outer", 60, theme);
    REQUIRE(nested_sep.size() == 3);
    CHECK(StripAnsi(nested_sep[0]) == "│ │ inner");
    CHECK(StripAnsi(nested_sep[1]) == "│ ");
    CHECK(StripAnsi(nested_sep[2]) == "│ outer");
  }

  SUBCASE("lists indentation, bullets, task markers, and ordered alignment") {
    const auto lines = RenderMarkdownLines(
        "- parent item\n  - nested\n- [x] done\n- [ ] todo\n\n10. tenth item "
        "wraps neatly",
        20, theme);
    REQUIRE(!lines.empty());
    bool saw_nested = false;
    bool saw_todo = false;
    bool saw_wrapped_tenth = false;
    for (const std::string& l : lines) {
      CHECK(VisibleWidth(l) <= 20);
      const std::string plain = StripAnsi(l);
      if (plain == "  - nested") saw_nested = true;
      if (plain == "- [ ] todo") saw_todo = true;
      if (plain.starts_with("    neatly") || plain.starts_with("    wraps")) {
        saw_wrapped_tenth = true;
      }
    }
    CHECK(saw_nested);
    CHECK(saw_todo);
    CHECK(saw_wrapped_tenth);
    CHECK(lines[0].find(list_sgr) != std::string::npos);
  }

  SUBCASE("horizontal rule capped at 80 and safe at tiny width") {
    const auto wide = RenderMarkdownLines("---", 120, theme);
    REQUIRE(wide.size() == 1);
    CHECK(VisibleWidth(wide[0]) == 80);
    CHECK(wide[0].find(hr_sgr) != std::string::npos);

    const auto tiny = RenderMarkdownLines("---", 2, theme);
    REQUIRE(tiny.size() == 1);
    CHECK(VisibleWidth(tiny[0]) == 2);
  }

  SUBCASE("fenced code blocks flush fences, indent, and plain vs highlighted") {
    const auto plain_code =
        RenderMarkdownLines("```\nif return\n```", 40, theme);
    REQUIRE(plain_code.size() == 3);
    CHECK(StripAnsi(plain_code[0]) == "```");
    CHECK(plain_code[0].find(code_border_sgr) != std::string::npos);
    CHECK(StripAnsi(plain_code[1]) == "  if return");
    CHECK(plain_code[1].find(code_block_sgr) != std::string::npos);
    // Unlanguaged blocks do not apply syntaxKeyword highlighting.
    CHECK(plain_code[1].find(theme.FgSgr(
              pike::tui::ThemeToken::kSyntaxKeyword)) == std::string::npos);
    CHECK(StripAnsi(plain_code[2]) == "```");

    const auto lang_code =
        RenderMarkdownLines("```cpp\nreturn 0;\n```", 40, theme);
    REQUIRE(lang_code.size() == 3);
    CHECK(StripAnsi(lang_code[0]) == "```cpp");
    CHECK(lang_code[1].find(theme.FgSgr(
              pike::tui::ThemeToken::kSyntaxKeyword)) != std::string::npos);

    // List item starting directly with a fenced code block places bullet on
    // top.
    const auto list_code =
        RenderMarkdownLines("- ```cpp\n  int x = 1;\n  ```", 40, theme);
    REQUIRE(list_code.size() == 3);
    CHECK(StripAnsi(list_code[0]) == "- ```cpp");
    CHECK(StripAnsi(list_code[1]) == "    int x = 1;");
    CHECK(StripAnsi(list_code[2]) == "  ```");
  }

  SUBCASE("tables alignment, borders, wrapping, and narrow fallback") {
    const std::string table_md =
        "| Left | Center | Right |\n"
        "| :--- | :---: | ---: |\n"
        "| a | mid | 42 |\n"
        "| long cell text | x | 7 |\n";
    const auto table_lines = RenderMarkdownLines(table_md, 40, theme);
    REQUIRE(table_lines.size() >= 7);
    for (const std::string& l : table_lines) {
      CHECK(VisibleWidth(l) <= 40);
    }
    CHECK(StripAnsi(table_lines.front()).starts_with("┌"));
    CHECK(StripAnsi(table_lines.back()).starts_with("└"));
    // Header row is bold.
    CHECK(table_lines[1].find("\x1b[1m") != std::string::npos);
    // Right-aligned column has leading spaces before 42.
    bool saw_right_aligned = false;
    for (const std::string& l : table_lines) {
      if (StripAnsi(l).find("   42 │") != std::string::npos) {
        saw_right_aligned = true;
      }
    }
    CHECK(saw_right_aligned);

    // Narrow fallback never overflows width.
    const auto narrow_table = RenderMarkdownLines(table_md, 10, theme);
    REQUIRE(!narrow_table.empty());
    for (const std::string& l : narrow_table) {
      CHECK(VisibleWidth(l) <= 10);
    }
  }

  SUBCASE("links avoid duplicate URL when label matches href or mailto") {
    const auto plain_links = RenderMarkdownLines(
        "[https://pike.dev](https://pike.dev) "
        "[**https://bold.dev**](https://bold.dev) "
        "user@example.com "
        "[docs](https://docs.pike.dev)",
        120, theme, MarkdownRenderOptions{.hyperlinks = false});
    REQUIRE(plain_links.size() == 1);
    const std::string stripped = StripAnsi(plain_links[0]);
    CHECK(stripped.find("(https://pike.dev)") == std::string::npos);
    CHECK(stripped.find("(https://bold.dev)") == std::string::npos);
    CHECK(stripped.find("(mailto:user@example.com)") == std::string::npos);
    CHECK(stripped.find("docs (https://docs.pike.dev)") != std::string::npos);
  }
}

TEST_CASE("InlineImage: Kitty and iTerm2 encoding and overlay clipping") {
  const std::string kitty = EncodeKittyImage("AAAA", 10, 4, 42, false);
  CHECK(kitty.find("\x1b_Ga=T,f=100,q=2,C=1,c=10,r=4,i=42;AAAA\x1b\\") !=
        std::string::npos);
  CHECK(IsImageLine(kitty));
  const auto k_ext = GetImageLineExtent(kitty);
  REQUIRE(k_ext.has_value());
  CHECK(k_ext->first_row == 0);
  CHECK(k_ext->last_row == 3);
  CHECK(k_ext->start_col == 0);
  CHECK(k_ext->end_col == 10);

  const std::string iterm = EncodeITerm2Image("AAAA", 12, 3, 3);
  CHECK(
      iterm.find("\x1b]1337;File=inline=1;size=3;width=12;height=3:AAAA\x07") !=
      std::string::npos);
  CHECK(IsImageLine(iterm));

  // Overlay intersecting the Kitty image strips it cleanly; non-intersecting
  // image stays intact.
  std::vector<std::string> lines = RenderInlineImageLines(
      "AAAA", "image/png", 180, 72, 40, ImageProtocol::kKitty, {}, 77);
  REQUIRE(lines.size() >= 2);
  REQUIRE(IsImageLine(lines[0]));

  std::vector<std::string> untouched = lines;
  HideImagesUnderOverlay(untouched, /*overlay_row=*/0, /*overlay_col=*/30,
                         /*overlay_width=*/10, /*overlay_height=*/2, 0);
  CHECK(IsImageLine(untouched[0]));

  std::vector<std::string> clipped = lines;
  HideImagesUnderOverlay(clipped, /*overlay_row=*/1, /*overlay_col=*/2,
                         /*overlay_width=*/20, /*overlay_height=*/3, 0);
  CHECK_FALSE(IsImageLine(clipped[0]));
  CHECK(StripImageSequences(lines[0]).empty());

  // Fallback text when image protocol is disabled.
  const auto fallback = RenderInlineImageLines("AAAA", "image/png", 640, 480,
                                               40, ImageProtocol::kNone);
  REQUIRE(fallback.size() == 1);
  CHECK(fallback[0] == "[image image/png 640x480]");
}

TEST_CASE(
    "TranscriptView caches rendered records by width until invalidated and "
    "DifferentialRenderer avoids steady-state double render in kAuto mode") {
  pike::session::ReadModelBase base;
  base.records = {
      pike::session::ReadRecord{
          .id = "u1",
          .parent_id = "",
          .record = pike::session::UserPromptRecord{.text = "hello world"},
      },
      pike::session::ReadRecord{
          .id = "a1",
          .parent_id = "u1",
          .record =
              pike::session::AssistantTurnRecord{
                  .text = "line1\n\nline2\n\nline3\n\nline4\n\nline5\n\nline6",
                  .stop_reason = "stop",
              },
      },
  };
  base.lineage = {"u1", "a1"};

  const Theme theme = Theme::Dark(true);
  const TranscriptRenderOptions opts;
  TranscriptView view;

  const auto lines1 = view.Render(base, 40, theme, opts);
  CHECK(!lines1.empty());
  CHECK(view.cache_misses() == 2);

  // Same width and options hits the per-record cache.
  const auto lines2 = view.Render(base, 40, theme, opts);
  CHECK(lines2 == lines1);
  CHECK(view.cache_misses() == 2);

  // Width change invalidates cached entries.
  (void)view.Render(base, 20, theme, opts);
  CHECK(view.cache_misses() == 4);

  // Explicit invalidation forces re-render even at the same width.
  view.InvalidateAll();
  (void)view.Render(base, 20, theme, opts);
  CHECK(view.cache_misses() == 6);

  // DifferentialRenderer kAuto callback predicts scrollbar presence so steady-
  // state frames invoke the transcript callback exactly once.
  std::vector<std::string> writes;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
  renderer.SetSize(30, 8);
  renderer.SetScrollbarMode(ScrollbarMode::kAuto);

  int callback_calls = 0;
  std::vector<int> widths_seen;
  auto make_frame = [&theme]() {
    FrameInput frame;
    frame.dock_lines = {"────────", "> ", "footer"};
    frame.theme = &theme;
    return frame;
  };
  auto render_cb = [&](int w) {
    ++callback_calls;
    widths_seen.push_back(w);
    return view.Render(base, w, theme, opts);
  };

  // First frame transitions from no scrollbar -> scrollbar (at most 2 calls).
  renderer.RenderFrame(make_frame(), render_cb);
  CHECK(callback_calls <= 2);
  CHECK(widths_seen.back() == 29);

  // Steady-state second frame predicts scrollbar and calls callback ONCE with
  // zero TranscriptView cache misses.
  callback_calls = 0;
  const std::uint64_t misses_before = view.cache_misses();
  renderer.RenderFrame(make_frame(), render_cb);
  CHECK(callback_calls == 1);
  CHECK(widths_seen.back() == 29);
  CHECK(view.cache_misses() == misses_before);
}

TEST_CASE(
    "DifferentialRenderer: fullscreen mode uses synchronized diffs, scrollbar, "
    "overlay image clipping, selection, and exit output") {
  std::vector<std::string> writes;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
  renderer.SetSize(40, 8);
  renderer.SetScrollbarMode(ScrollbarMode::kAlways);
  const Theme theme = Theme::Dark(true);

  std::vector<std::string> transcript;
  for (int i = 0; i < 10; ++i) {
    transcript.push_back("line " + std::to_string(i));
  }
  transcript[8] = EncodeKittyImage("AAAA", 10, 2, 99, false);

  FrameInput frame;
  frame.transcript_lines = transcript;
  frame.dock_lines = {"────────", "> prompt", "footer"};
  frame.dock_cursor = {.visible = true, .row = 1, .col = 8};
  frame.theme = &theme;

  renderer.RenderFrame(frame);
  // First write enters alt-screen; second write is the synchronized frame.
  REQUIRE(writes.size() >= 2);
  CHECK(writes[0].find("\x1b[?1049h") != std::string::npos);
  CHECK(writes.back().find("\x1b[?2026h") != std::string::npos);
  CHECK(writes.back().find("\x1b[?2026l") != std::string::npos);
  CHECK(writes.back().find("┃") != std::string::npos);

  // Identical second frame emits zero line repaints.
  writes.clear();
  renderer.RenderFrame(frame);
  REQUIRE(writes.size() == 1);
  CHECK(writes[0].find("\x1b[2K") == std::string::npos);

  // Opening a centered overlay clips the Kitty image and deletes its placement.
  writes.clear();
  frame.overlay = OverlaySpec{
      .lines = {"+----------+", "|  modal   |", "+----------+"},
      .width = 12,
      .max_height = 5,
      .row = 1,
      .col = 2,
  };
  renderer.RenderFrame(frame);
  REQUIRE(writes.size() == 1);
  CHECK(writes[0].find(DeleteKittyImage(99)) != std::string::npos);
  CHECK(writes[0].find("modal") != std::string::npos);

  // Scrolling & text selection work cleanly.
  frame.overlay.reset();
  renderer.ScrollToTop();
  CHECK(renderer.scroll_top() == 0);
  CHECK_FALSE(renderer.following_end());
  renderer.RenderFrame(frame);
  renderer.BeginSelection(0, 0);
  renderer.UpdateSelection(6, 1);
  const auto selected = renderer.FinishSelection();
  REQUIRE(selected.has_value());
  CHECK(*selected == "line 0\nline 1");

  // Exit output: resume-hint mode.
  writes.clear();
  renderer.SetExitOutput(FullscreenExitOutput::kResumeHint);
  renderer.Finish("abc12345");
  REQUIRE(writes.size() == 1);
  CHECK(writes[0].find("\x1b[?1049l") != std::string::npos);
  CHECK(writes[0].find("pike --session abc12345") != std::string::npos);
}

TEST_CASE(
    "DifferentialRenderer: regular main-screen mode avoids alt-screen and "
    "clear-and-replays on resize or forced redraw") {
  std::vector<std::string> writes;
  DifferentialRenderer renderer(
      -1, TuiMode::kRegular,
      [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
  renderer.SetSize(60, 12);

  FrameInput frame;
  frame.transcript_lines = {"you> hello", "assistant> world"};
  frame.dock_lines = {"> ", "pike idle"};
  frame.dock_cursor = {.visible = true, .row = 0, .col = 2};

  renderer.RenderFrame(frame);
  std::string all;
  for (const auto& w : writes) all += w;
  CHECK(all.find("\x1b[?1049h") == std::string::npos);
  CHECK(all.find("\x1b[?2026h") != std::string::npos);

  // Differential update on a dock-only edit must NOT clear scrollback.
  writes.clear();
  frame.dock_lines[0] = "> hi";
  frame.dock_cursor.col = 4;
  renderer.RenderFrame(frame);
  REQUIRE(writes.size() == 1);
  CHECK(writes[0].find("\x1b[2J\x1b[H\x1b[3J") == std::string::npos);
  CHECK(writes[0].find("> hi") != std::string::npos);

  // Explicit full redraw (e.g. Ctrl+O / Ctrl+T / /new) emits clear-and-replay.
  writes.clear();
  renderer.RequestFullRedraw();
  renderer.RenderFrame(frame);
  REQUIRE(writes.size() == 1);
  CHECK(writes[0].find("\x1b[2J\x1b[H\x1b[3J") != std::string::npos);

  // Width change also triggers clear-and-replay.
  writes.clear();
  renderer.SetSize(45, 12);
  renderer.RenderFrame(frame);
  REQUIRE(writes.size() == 1);
  CHECK(writes[0].find("\x1b[2J\x1b[H\x1b[3J") != std::string::npos);
}

TEST_CASE(
    "DifferentialRenderer: hardware_cursor capability gates DECTCEM and "
    "non-overlapping image+overlay rows preserve both") {
  std::vector<std::string> writes;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
  renderer.SetSize(60, 12);

  FrameInput frame;
  frame.transcript_lines = {"hello"};
  frame.dock_lines = {"> ", "status"};
  frame.dock_cursor = {.visible = true, .row = 0, .col = 2};

  // Default hardware_cursor=false hides hardware cursor (\x1b[?25l).
  TerminalCapabilities caps;
  caps.hardware_cursor = false;
  renderer.SetCapabilities(caps);
  renderer.RenderFrame(frame);
  REQUIRE(!writes.empty());
  CHECK(writes.back().find("\x1b[?25l") != std::string::npos);
  CHECK(writes.back().find("\x1b[?25h") == std::string::npos);

  // Enabling hardware_cursor=true shows hardware cursor (\x1b[?25h).
  writes.clear();
  caps.hardware_cursor = true;
  renderer.SetCapabilities(caps);
  renderer.RenderFrame(frame);
  REQUIRE(!writes.empty());
  CHECK(writes.back().find("\x1b[?25h") != std::string::npos);

  // A left-aligned 4-column Kitty image sharing a row with a right-side overlay
  // at col 20 preserves both the Kitty image and the overlay text.
  std::vector<std::string> screen(5);
  screen[1] = EncodeKittyImage("AAAA", 4, 2, 7);
  OverlaySpec ov{
      .lines = {"[right-overlay]"},
      .width = 15,
      .max_height = 1,
      .row = 1,
      .col = 20,
  };
  CompositeOverlay(screen, ov, 60, 5, 0);
  CHECK(screen[1].find("\x1b_G") != std::string::npos);
  CHECK(screen[1].find("[right-overlay]") != std::string::npos);
}

TEST_CASE(
    "DifferentialRenderer: Kitty keyboard protocol negotiation and teardown") {
  SUBCASE("fullscreen Start/Suspend/Resume/Finish with Kitty protocol reply") {
    std::vector<std::string> writes;
    DifferentialRenderer renderer(
        -1, TuiMode::kFullscreen,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });

    renderer.Start();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b[>7u\x1b[?u") != std::string::npos);
    CHECK(writes[0].find("\x1b[c") != std::string::npos);
    CHECK_FALSE(renderer.kitty_keyboard_active());
    CHECK_FALSE(renderer.modify_other_keys_active());

    writes.clear();
    renderer.OnKittyKeyboardProtocolReply(7);
    CHECK(renderer.kitty_keyboard_active());
    CHECK_FALSE(renderer.modify_other_keys_active());
    CHECK(writes.empty());

    // Subsequent DA1 sentinel must not enable modifyOtherKeys once Kitty won.
    renderer.OnDeviceAttributesReply();
    CHECK(renderer.kitty_keyboard_active());
    CHECK_FALSE(renderer.modify_other_keys_active());
    CHECK(writes.empty());

    renderer.Suspend();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b[<u") != std::string::npos);
    CHECK(writes[0].find("\x1b[>4;0m") == std::string::npos);
    CHECK_FALSE(renderer.kitty_keyboard_active());

    writes.clear();
    renderer.Resume();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b[>7u\x1b[?u") != std::string::npos);
    CHECK(writes[0].find("\x1b[c") != std::string::npos);

    writes.clear();
    renderer.Finish();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b[<u") != std::string::npos);
  }

  SUBCASE("regular mode DA1 fallback enables and tears down modifyOtherKeys") {
    std::vector<std::string> writes;
    DifferentialRenderer renderer(
        -1, TuiMode::kRegular,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });

    renderer.Start();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b[>7u\x1b[?u") != std::string::npos);
    CHECK(writes[0].find("\x1b[c") != std::string::npos);

    // DA1 arrives without Kitty reply -> enables modifyOtherKeys fallback.
    writes.clear();
    renderer.OnDeviceAttributesReply();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0] == "\x1b[>4;2m");
    CHECK(renderer.modify_other_keys_active());
    CHECK_FALSE(renderer.kitty_keyboard_active());

    // Late non-zero Kitty reply disables modifyOtherKeys and activates Kitty.
    writes.clear();
    renderer.OnKittyKeyboardProtocolReply(7);
    REQUIRE(writes.size() == 1);
    CHECK(writes[0] == "\x1b[>4;0m");
    CHECK_FALSE(renderer.modify_other_keys_active());
    CHECK(renderer.kitty_keyboard_active());

    // Suspend pops Kitty protocol and resets pending DA1 count cleanly.
    writes.clear();
    renderer.Suspend();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b[<u") != std::string::npos);

    writes.clear();
    renderer.OnDeviceAttributesReply();
    CHECK(writes.empty());
    CHECK_FALSE(renderer.modify_other_keys_active());

    // Zero Kitty flags also enables modifyOtherKeys fallback and Finish cleans
    // both up.
    writes.clear();
    renderer.Resume();
    writes.clear();
    renderer.OnKittyKeyboardProtocolReply(0);
    REQUIRE(writes.size() == 1);
    CHECK(writes[0] == "\x1b[>4;2m");
    CHECK(renderer.modify_other_keys_active());

    writes.clear();
    renderer.Finish();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b[<u") != std::string::npos);
    CHECK(writes[0].find("\x1b[>4;0m") != std::string::npos);
    CHECK_FALSE(renderer.modify_other_keys_active());
  }
}

TEST_CASE(
    "DifferentialRenderer: OSC 0 title, OSC 9;4 progress, and OSC 7501 "
    "negotiation + teardown") {
  using pike::tui::ProgramStatus;
  using pike::tui::ProgramStatusBlockedKind;
  using pike::tui::ProgramStatusOverride;
  using pike::tui::ProgramStatusState;

  SUBCASE("auto negotiation sends OSC 7501 between Kitty and DA1 and flushes") {
    std::vector<std::string> writes;
    DifferentialRenderer renderer(
        -1, TuiMode::kFullscreen,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });

    renderer.Start();
    REQUIRE(writes.size() == 1);
    const std::size_t kitty_pos = writes[0].find("\x1b[>7u\x1b[?u");
    const std::size_t ps_pos = writes[0].find(pike::tui::kProgramStatusQuery);
    const std::size_t da_pos = writes[0].find("\x1b[c");
    REQUIRE(kitty_pos != std::string::npos);
    REQUIRE(ps_pos != std::string::npos);
    REQUIRE(da_pos != std::string::npos);
    CHECK(kitty_pos < ps_pos);
    CHECK(ps_pos < da_pos);
    CHECK_FALSE(renderer.program_status_supported());

    // Stored before confirmation: buffered, not written yet.
    writes.clear();
    renderer.SetProgramStatus(
        {.state = ProgramStatusState::kWorking, .app = "pike"});
    CHECK(writes.empty());

    // Reply arrives before DA1 -> marks supported and flushes stored status.
    renderer.OnProgramStatusReply();
    CHECK(renderer.program_status_supported());
    REQUIRE(writes.size() == 1);
    CHECK(writes[0] == "\x1b]7501;state=working:app=pike\x1b\\");

    // DA1 arrives -> does not unset support; late duplicate reply is ignored.
    renderer.OnKittyKeyboardProtocolReply(7);
    writes.clear();
    renderer.OnDeviceAttributesReply();
    renderer.OnProgramStatusReply();
    CHECK(writes.empty());

    // OSC 0 and OSC 9;4 emit cleanly.
    renderer.SetWindowTitle("pike - test\x07");
    renderer.SetTerminalProgress(true);
    CHECK(renderer.terminal_progress_active());
    REQUIRE(writes.size() == 2);
    CHECK(writes[0] == "\x1b]0;pike - test \x07");
    CHECK(writes[1] == "\x1b]9;4;3\x07");

    // Suspend clears both OSC 9;4 and OSC 7501, keeping last_program_status_ so
    // Resume() re-reports after re-confirmation.
    writes.clear();
    renderer.Suspend();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b]9;4;0\x07") != std::string::npos);
    CHECK(writes[0].find("\x1b]7501;state=clear\x1b\\") != std::string::npos);
    CHECK_FALSE(renderer.terminal_progress_active());
    CHECK_FALSE(renderer.program_status_supported());

    writes.clear();
    renderer.Resume();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find(pike::tui::kProgramStatusQuery) != std::string::npos);
    CHECK(writes[0].find("state=working") == std::string::npos);

    writes.clear();
    renderer.OnProgramStatusReply();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0] == "\x1b]7501;state=working:app=pike\x1b\\");

    writes.clear();
    renderer.Finish();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find("\x1b]7501;state=clear\x1b\\") != std::string::npos);
    CHECK_FALSE(renderer.program_status_supported());
  }

  SUBCASE("DA1 before reply cancels pending OSC 7501 query") {
    std::vector<std::string> writes;
    DifferentialRenderer renderer(
        -1, TuiMode::kRegular,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
    renderer.Start();
    renderer.SetProgramStatus({.state = ProgramStatusState::kBlocked,
                               .app = "pike",
                               .kind = ProgramStatusBlockedKind::kAuth,
                               .message = "Auth"});
    writes.clear();
    renderer.OnDeviceAttributesReply();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0] == "\x1b[>4;2m");
    writes.clear();
    renderer.OnProgramStatusReply();
    CHECK_FALSE(renderer.program_status_supported());
    CHECK(writes.empty());
  }

  SUBCASE("PIKE_PROGRAM_STATUS force-enable and force-disable overrides") {
    std::vector<std::string> writes;
    DifferentialRenderer forced_on(
        -1, TuiMode::kRegular,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
    forced_on.SetProgramStatusOverride(ProgramStatusOverride::kForceEnable);
    forced_on.SetProgramStatus(
        {.state = ProgramStatusState::kIdle, .app = "pike"});
    forced_on.Start();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find(pike::tui::kProgramStatusQuery) == std::string::npos);
    CHECK(writes[0].find("\x1b]7501;state=idle:app=pike\x1b\\") !=
          std::string::npos);
    CHECK(forced_on.program_status_supported());

    writes.clear();
    forced_on.Suspend();
    CHECK(writes[0].find("\x1b]7501;state=clear\x1b\\") != std::string::npos);
    writes.clear();
    forced_on.Resume();
    CHECK(writes[0].find("\x1b]7501;state=idle:app=pike\x1b\\") !=
          std::string::npos);

    writes.clear();
    DifferentialRenderer forced_off(
        -1, TuiMode::kRegular,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
    forced_off.SetProgramStatusOverride(ProgramStatusOverride::kForceDisable);
    forced_off.Start();
    REQUIRE(writes.size() == 1);
    CHECK(writes[0].find(pike::tui::kProgramStatusQuery) == std::string::npos);
    writes.clear();
    forced_off.OnProgramStatusReply();
    forced_off.SetProgramStatus(
        {.state = ProgramStatusState::kWorking, .app = "pike"});
    CHECK_FALSE(forced_off.program_status_supported());
    CHECK(writes.empty());
  }
}

TEST_CASE(
    "DifferentialRenderer: half-page/line scroll, search corpus & "
    "highlighting, "
    "search box, flash, scrollbar drag, and word/line selection") {
  const Theme theme = Theme::Dark(true);
  const std::string match_bg =
      theme.BgSgr(pike::tui::ThemeToken::kSearchMatchBg);
  const std::string match_fg =
      theme.FgSgr(pike::tui::ThemeToken::kSearchMatchText);

  SUBCASE(
      "scroll half-page, line, ScrollTo, DocumentRowAt, and scrollbar drag") {
    std::vector<std::string> writes;
    DifferentialRenderer renderer(
        -1, TuiMode::kFullscreen,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
    renderer.SetSize(40, 10);
    renderer.SetScrollbarMode(ScrollbarMode::kAlways);

    FrameInput frame;
    for (int i = 0; i < 30; ++i) {
      frame.transcript_lines.push_back("row " + std::to_string(i) +
                                       " alpha_word beta");
    }
    frame.dock_lines = {"> ", "footer"};
    frame.theme = &theme;

    renderer.RenderFrame(frame);
    REQUIRE(renderer.transcript_viewport_height() == 8);
    CHECK(renderer.scrollbar_shown());
    CHECK(renderer.scroll_top() == 22);
    CHECK(renderer.max_scroll_top() == 22);

    renderer.ScrollToTop();
    CHECK(renderer.scroll_top() == 0);
    renderer.ScrollHalfPage(1);
    CHECK(renderer.scroll_top() == 4);
    renderer.ScrollBy(1);
    CHECK(renderer.scroll_top() == 5);
    renderer.ScrollHalfPage(-1);
    CHECK(renderer.scroll_top() == 1);
    renderer.ScrollTo(10, /*disable_follow=*/true);
    CHECK(renderer.scroll_top() == 10);
    CHECK_FALSE(renderer.following_end());

    const auto doc_row = renderer.DocumentRowAt(2);
    REQUIRE(doc_row.has_value());
    CHECK(*doc_row == 12);
    CHECK_FALSE(renderer.DocumentRowAt(8).has_value());

    // Scrollbar click/drag maps y proportionally without starting selection.
    CHECK(renderer.IsOnScrollbar(39, 0));
    CHECK_FALSE(renderer.IsOnScrollbar(38, 0));
    CHECK(renderer.BeginScrollbarDrag(39, 0));
    CHECK(renderer.scrollbar_dragging());
    CHECK_FALSE(renderer.SelectedText().has_value());
    renderer.UpdateScrollbarDrag(7);
    CHECK(renderer.scroll_top() > 10);
    renderer.EndScrollbarDrag();
    CHECK_FALSE(renderer.scrollbar_dragging());

    // Double-click word selection & triple-click line selection.
    renderer.ScrollTo(0, /*disable_follow=*/true);
    renderer.RenderFrame(frame);
    CHECK(renderer.SelectWordAt(7, 0));
    const auto word = renderer.SelectedText();
    REQUIRE(word.has_value());
    CHECK(*word == "alpha_word");

    CHECK(renderer.SelectLineAt(3));
    const auto full_line = renderer.SelectedText();
    REQUIRE(full_line.has_value());
    CHECK(*full_line == "row 3 alpha_word beta");

    // Top-right flash stops before the rightmost scrollbar column when shown.
    renderer.SetFlashMessage("Prompt 1/2");
    renderer.RenderFrame(frame);
    const std::string& row0 = renderer.last_screen()[0];
    CHECK(StripAnsi(row0).find("Prompt 1/2") != std::string::npos);
    CHECK(VisibleWidth(row0) == 40);
    const pike::tui::SlicedSegment last_col =
        pike::tui::SliceByColumn(row0, 39, 40);
    CHECK(last_col.text.find("\x1b[7m") == std::string::npos);
    CHECK(last_col.text.find("Prompt") == std::string::npos);
    renderer.ClearFlashMessage();
  }

  SUBCASE(
      "fullscreen search corpus, wrapped match, theme highlights, box, and "
      "flash") {
    std::vector<std::string> writes;
    DifferentialRenderer renderer(
        -1, TuiMode::kFullscreen,
        [&writes](std::string_view chunk) { writes.emplace_back(chunk); });
    renderer.SetSize(80, 14);
    renderer.SetScrollbarMode(ScrollbarMode::kAuto);

    FrameInput frame;
    frame.transcript_lines = {
        "\x1b[32mFirst wrapped needle\x1b[0m",
        "   ACROSS   lines here",
        "line two",
        "line three",
        "line four",
        "line five",
        "line six",
        "line seven",
        "line eight",
        "line nine",
        "line ten",
        "Second NEEDLE across\x1b[1m lines\x1b[0m",
        "line twelve",
        "line thirteen",
    };
    frame.dock_lines = {"> ", "footer"};
    frame.theme = &theme;

    renderer.RenderFrame(frame);
    renderer.ScrollToTop();
    renderer.OpenSearch("Shift+Enter", "Enter");
    renderer.RenderFrame(frame);
    {
      std::string empty_box;
      for (const auto& s : renderer.last_screen()) {
        empty_box += StripAnsi(s) + "\n";
      }
      CHECK(empty_box.find("Find in transcript") != std::string::npos);
      CHECK(empty_box.find("Shift+Enter") != std::string::npos);
      CHECK(empty_box.find("Enter") != std::string::npos);
    }

    // Search spans wrapped lines case-insensitively with whitespace folding.
    renderer.SetSearchQuery("needle   across lines");
    CHECK(renderer.search_match_count() == 2);
    CHECK(renderer.search_selected_index() == 0);
    REQUIRE(renderer.search_matches()[0].segments.size() == 3);
    CHECK(renderer.search_matches()[0].segments[0].row == 0);
    CHECK(renderer.search_matches()[0].segments[1].row == 1);
    CHECK(renderer.search_matches()[0].segments[2].row == 1);

    // NextSearchMatch cycles to match 2/2 and scrolls down; Previous wraps.
    renderer.NextSearchMatch();
    CHECK(renderer.search_selected_index() == 1);
    renderer.NextSearchMatch();
    CHECK(renderer.search_selected_index() == 0);
    renderer.PreviousSearchMatch();
    CHECK(renderer.search_selected_index() == 1);
    renderer.PreviousSearchMatch();
    CHECK(renderer.search_selected_index() == 0);

    renderer.RenderFrame(frame);
    const auto& screen = renderer.last_screen();
    // Active match highlights with kSearchMatchBg + kSearchMatchText +
    // bold/inv.
    CHECK(screen[0].find(match_bg) != std::string::npos);
    CHECK(screen[0].find(match_fg) != std::string::npos);
    CHECK(screen[0].find("\x1b[1;7m") != std::string::npos);

    std::string screen_plain;
    for (const auto& s : screen) {
      screen_plain += StripAnsi(s) + "\n";
    }
    CHECK(screen_plain.find("1/2") != std::string::npos);

    // Hit-test navigation arrows on bottom border of search box.
    int prev_x = -1;
    int prev_y = -1;
    int next_x = -1;
    int next_y = -1;
    for (int y = 0; y < static_cast<int>(screen.size()); ++y) {
      const std::string p = StripAnsi(screen[static_cast<std::size_t>(y)]);
      for (int x = 0; x < static_cast<int>(p.size()); ++x) {
        const int dir = renderer.SearchNavDirectionAt(x, y);
        if (dir < 0 && prev_x < 0) {
          prev_x = x;
          prev_y = y;
        } else if (dir > 0 && next_x < 0) {
          next_x = x;
          next_y = y;
        }
      }
    }
    CHECK(prev_x >= 0);
    CHECK(next_x >= 0);
    CHECK(renderer.IsPointInSearchBox(prev_x, prev_y));
    CHECK(renderer.IsPointInSearchBox(next_x, next_y));

    // Flash renders below search box when search is open, and at row 0 when
    // search is closed.
    renderer.SetFlashMessage("Prompt 1/2");
    renderer.RenderFrame(frame);
    CHECK(StripAnsi(renderer.last_screen()[4]).find("Prompt 1/2") !=
          std::string::npos);
    CHECK(renderer.last_screen()[4].find("\x1b[7m") != std::string::npos);

    // Unmatched query displays "No matches".
    renderer.SetSearchQuery("doesnotexist");
    renderer.RenderFrame(frame);
    CHECK(renderer.search_match_count() == 0);
    std::string nomatch_plain;
    for (const auto& s : renderer.last_screen()) {
      nomatch_plain += StripAnsi(s) + "\n";
    }
    CHECK(nomatch_plain.find("No matches") != std::string::npos);

    renderer.CloseSearch();
    renderer.RenderFrame(frame);
    CHECK(StripAnsi(renderer.last_screen()[0]).find("Prompt 1/2") !=
          std::string::npos);
    renderer.ClearFlashMessage();
    renderer.RenderFrame(frame);
    CHECK(StripAnsi(renderer.last_screen()[0]).find("Prompt 1/2") ==
          std::string::npos);
  }
}

TEST_CASE(
    "TranscriptView: tracks prompt_rows/card_spans and toggles single cards "
    "without invalidating siblings") {
  const Theme theme = Theme::Dark(true);
  pike::session::ReadModelBase base;
  base.records = {
      pike::session::ReadRecord{
          .id = "u1",
          .record = pike::session::UserPromptRecord{.text = "first prompt"},
      },
      pike::session::ReadRecord{
          .id = "a1",
          .record =
              pike::session::AssistantTurnRecord{
                  .text = "reply body",
                  .reasoning = "thought line 1\nthought line 2",
              },
      },
      pike::session::ReadRecord{
          .id = "t1",
          .record =
              pike::session::ToolExecutionRecord{
                  .tool_call_id = "c1",
                  .tool_name = "read",
                  .arguments_json = R"({"path":"a.txt"})",
                  .success = true,
                  .content = "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12",
              },
      },
      pike::session::ReadRecord{
          .id = "t2",
          .record =
              pike::session::ToolExecutionRecord{
                  .tool_call_id = "c2",
                  .tool_name = "read",
                  .arguments_json = R"({"path":"b.txt"})",
                  .success = true,
                  .content = "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12",
              },
      },
      pike::session::ReadRecord{
          .id = "u2",
          .record = pike::session::UserPromptRecord{.text = "second prompt"},
      },
  };
  base.lineage = {"u1", "a1", "t1", "t2", "u2"};

  TranscriptView view;
  TranscriptRenderOptions opts;
  opts.expand_tools = false;
  opts.hide_thinking = true;

  const auto initial_lines = view.Render(base, 60, theme, opts);
  CHECK(view.cache_misses() == 5);
  const auto& meta = view.LastLayoutMeta();
  REQUIRE(meta.prompt_rows.size() == 2);
  CHECK(meta.prompt_rows[0] == 0);
  CHECK(meta.prompt_rows[1] > meta.prompt_rows[0]);
  REQUIRE(meta.card_spans.size() == 3);
  CHECK(meta.card_spans[0].record_id == "a1");
  CHECK(meta.card_spans[0].is_thinking);
  CHECK_FALSE(meta.card_spans[0].is_tool);
  CHECK(meta.card_spans[1].record_id == "t1");
  CHECK(meta.card_spans[1].is_tool);
  CHECK(meta.card_spans[2].record_id == "t2");
  CHECK(meta.card_spans[2].is_tool);

  // Toggling t1 misses cache ONLY for t1 (+1), leaving u1, a1, t2, u2 cached.
  view.ToggleRecordExpanded("t1");
  const auto expanded_t1 = view.Render(base, 60, theme, opts);
  CHECK(view.cache_misses() == 6);
  CHECK(expanded_t1.size() > initial_lines.size());

  // Toggling thinking card a1 misses cache ONLY for a1 (+1).
  view.ToggleRecordExpanded("a1");
  const auto expanded_a1 = view.Render(base, 60, theme, opts);
  CHECK(view.cache_misses() == 7);
  CHECK(StripAnsi(
            expanded_a1[static_cast<std::size_t>(meta.card_spans[0].start_row)])
            .find("thought line 1") != std::string::npos);

  // ClearToolOverrides resets t1 without disturbing a1's thinking override.
  view.ClearToolOverrides();
  const auto after_clear_tools = view.Render(base, 60, theme, opts);
  CHECK(after_clear_tools.size() < expanded_a1.size());
  CHECK(StripAnsi(after_clear_tools[static_cast<std::size_t>(
                      meta.card_spans[0].start_row)])
            .find("thought line 1") != std::string::npos);

  view.ClearThinkingOverrides();
  const auto after_clear_all = view.Render(base, 60, theme, opts);
  CHECK(after_clear_all == initial_lines);
}
