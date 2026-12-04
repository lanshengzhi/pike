#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// Returns the byte length of an ANSI escape sequence starting at `text[pos]`,
// or 0 if `text[pos]` does not begin a recognized escape sequence.
[[nodiscard]] std::size_t MatchAnsiSequence(std::string_view text,
                                            std::size_t pos);

// Terminal column width of `text` ignoring ANSI CSI, OSC, APC, and DCS
// sequences, measured via UAX #29 grapheme clusters and Unicode display widths.
[[nodiscard]] int VisibleWidth(std::string_view text);

// Removes ANSI CSI, OSC, APC, and DCS escape sequences from `text`.
[[nodiscard]] std::string StripAnsi(std::string_view text);

// Wraps `text` (preserving ANSI SGR and OSC 8 hyperlinks across wrapped lines)
// into visual lines no wider than `width` terminal columns. Always returns at
// least one line.
[[nodiscard]] std::vector<std::string> WrapAnsiText(std::string_view text,
                                                    int width);

struct SlicedSegment {
  std::string text{};
  int width{0};
};

struct ColumnRange {
  int start_col{0};
  int end_col{0};
};

// Expands a half-open display-column range `[start_col, end_col)` to whole
// grapheme cluster boundaries in `line` so adjacent `SliceByColumn` calls never
// split a multi-column grapheme. When `max_width >= 0`, graphemes extending
// past `max_width` are excluded instead of expanding `end_col` past it.
[[nodiscard]] ColumnRange ExpandColumnRangeToGraphemes(std::string_view line,
                                                       int start_col,
                                                       int end_col,
                                                       int max_width = -1);

// Extracts columns `[start_col, end_col)` from an ANSI-styled line, preserving
// active SGR and OSC 8 state and closing open styling at the end of the slice.
[[nodiscard]] SlicedSegment SliceByColumn(std::string_view line, int start_col,
                                          int end_col);

// Truncates `line` to at most `max_width` display columns, appending `ellipsis`
// if truncated and resetting ANSI styling when any escape sequence was active.
[[nodiscard]] std::string TruncateToWidth(std::string_view line, int max_width,
                                          std::string_view ellipsis = "...");

// Right-pads `line` with spaces so its visible width reaches `target_width`
// (no-op if already at least `target_width`).
[[nodiscard]] std::string PadToWidth(std::string_view line, int target_width);

// Formats a link using OSC 8 when `hyperlinks_enabled` is true, or plain
// `text (url)` fallback when disabled.
[[nodiscard]] std::string FormatHyperlink(std::string_view text,
                                          std::string_view url,
                                          bool hyperlinks_enabled,
                                          std::string_view link_sgr = {},
                                          std::string_view url_sgr = {});

// Collapses newlines, carriage returns, and tabs into spaces for single-line
// UI previews.
[[nodiscard]] std::string OneLine(std::string_view text);

}  // namespace pike::tui
