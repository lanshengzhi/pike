#pragma once

#include <charconv>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct SlicedSegment {
  std::string text{};
  int width{0};
};

struct ColumnRange {
  int start_col{0};
  int end_col{0};
};

[[nodiscard]] std::size_t MatchAnsiSequence(std::string_view text,
                                            std::size_t pos);
[[nodiscard]] int VisibleWidth(std::string_view text);
[[nodiscard]] std::string StripAnsi(std::string_view text);
[[nodiscard]] std::vector<std::string> WrapAnsiText(std::string_view text,
                                                    int width);
[[nodiscard]] ColumnRange ExpandColumnRangeToGraphemes(std::string_view line,
                                                       int start_col,
                                                       int end_col,
                                                       int max_width = -1);
[[nodiscard]] SlicedSegment SliceByColumn(std::string_view line, int start_col,
                                          int end_col);
[[nodiscard]] std::string TruncateToWidth(std::string_view line, int max_width,
                                          std::string_view ellipsis = "...");
[[nodiscard]] std::string PadToWidth(std::string_view line, int target_width);
[[nodiscard]] std::string FormatHyperlink(std::string_view text,
                                          std::string_view url,
                                          bool hyperlinks_enabled,
                                          std::string_view link_sgr = {},
                                          std::string_view url_sgr = {});
[[nodiscard]] std::string OneLine(std::string_view text);

// Shared TUI string/path/rule formatting helpers.
[[nodiscard]] std::string RepeatRule(int count);
[[nodiscard]] std::string JoinStrings(std::span<const std::string> items,
                                      std::string_view sep);
[[nodiscard]] std::string ExpandTabs(std::string_view text);
[[nodiscard]] std::string FirstLineTrimmed(std::string_view text);
[[nodiscard]] std::string CanonicalPathKey(std::string_view path);
[[nodiscard]] std::string ShortenHomePath(std::string_view path);
[[nodiscard]] std::string_view PathBasename(std::string_view path) noexcept;

template <typename Int>
[[nodiscard]] std::optional<Int> ParseIntExact(std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  Int value{};
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  return (ec == std::errc{} && ptr == text.data() + text.size())
             ? std::optional<Int>{value}
             : std::nullopt;
}

}  // namespace pike::tui
