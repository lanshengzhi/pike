#pragma once

#include <ftxui/dom/elements.hpp>

#include <span>
#include <string>
#include <vector>

namespace pike::tui {

// Renders the active bottom region in place with line-granular ANSI diffs and
// commits finalized blocks permanently to the terminal's main-screen
// scrollback buffer. Never enters the alternate screen (ADR-0003).
class TerminalRenderer {
 public:
  explicit TerminalRenderer(int out_fd = 1);

  // Terminal width is rendered one column narrower so a full-width line can
  // never trigger the terminal's pending-wrap state.
  void SetWidth(int terminal_columns);
  [[nodiscard]] int width() const { return width_; }

  // Fits the document, then repaints only changed lines of the active region.
  void Render(ftxui::Element document);

  // Erases the active region, then writes each finalized block once followed
  // by a hard newline into native scrollback. Call Render() afterwards to
  // place the active region below the committed blocks.
  void CommitBlocks(std::span<const ftxui::Element> blocks);

  // Erases the active region and leaves the cursor at its top-left cell.
  void ClearActive();

  // Erases the active region and clears the visible terminal screen.
  void ClearScreen();

  // Final terminal restoration: erase the active region, show the cursor,
  // reset SGR, and leave the shell on a fresh line.
  void Finish();

 private:
  void Write(std::string_view text);
  void MoveToTop(std::string& out) const;

  int out_fd_{-1};
  int width_{79};
  std::vector<std::string> previous_lines_{};
  int previous_rows_{0};
  int previous_cursor_y_{0};
  int previous_cursor_x_{0};
};

// Current terminal column count from TIOCGWINSZ, with an environment/80
// fallback. Returns a usable value even when stdout is not a terminal.
[[nodiscard]] int TerminalColumns(int fd = 1);

// Current terminal row count (24 fallback).
[[nodiscard]] int TerminalRows(int fd = 1);

}  // namespace pike::tui
