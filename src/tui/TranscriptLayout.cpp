#include "pike/tui/internal/TranscriptLayout.hpp"

#include "InlineImage.hpp"
#include "TextLayout.hpp"
#include "Unicode.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::tui {
namespace {

// Calls `visit(character)` for each visible one, at the columns from its
// `begin` to its `end`, until that returns false.
// Leaves out spaces, and the rules, borders and bars whose length or number
// follows the width.
struct Character {
  std::string_view text{};
  int begin{0};
  int end{0};
};

template <typename Visit>
void VisitText(std::string_view line, const Visit& visit) {
  if (IsImageLine(line)) return;
  int col = 0;
  for (std::size_t pos = 0; pos < line.size();) {
    if (line[pos] == '\x1b') {
      pos += MatchAnsiSequence(line, pos);
      continue;
    }
    const Grapheme g = NextGrapheme(line, pos);
    const bool is_text = g.first_cp > 0x20 && g.first_cp != 0xA0 &&
                         (g.first_cp < 0x2500 || g.first_cp > 0x259F);
    if (is_text &&
        !visit(Character{.text = line.substr(g.begin, g.end - g.begin),
                         .begin = col,
                         .end = col + g.width})) {
      return;
    }
    col += g.width;
    pos = g.end;
  }
}

int CountText(std::string_view line,
              int before_col = std::numeric_limits<int>::max()) {
  int count = 0;
  VisitText(line, [&](const Character& c) {
    if (c.begin >= before_col) return false;
    ++count;
    return true;
  });
  return count;
}

std::span<const std::string> LinesOf(const TranscriptLayout& layout,
                                     const TranscriptBlock& block) {
  return std::span{layout.lines}.subspan(
      static_cast<std::size_t>(block.first_row),
      static_cast<std::size_t>(block.rows));
}

}  // namespace

const TranscriptBlock* TranscriptLayout::BlockAt(int row) const noexcept {
  const auto next = std::upper_bound(
      blocks.begin(), blocks.end(), row,
      [](int r, const TranscriptBlock& b) { return r < b.first_row; });
  return next == blocks.begin() ? nullptr : &*(next - 1);
}

const TranscriptBlock* TranscriptLayout::Find(
    std::string_view id) const noexcept {
  const auto found = std::find_if(
      blocks.rbegin(), blocks.rend(), [&](const TranscriptBlock& b) {
        return b.id == id || (!id.empty() && b.live_id == id);
      });
  return found == blocks.rend() ? nullptr : &*found;
}

std::optional<TextPlace> TextPlaceAt(const TranscriptLayout& layout,
                                     TranscriptPoint at, bool is_end) {
  const TranscriptBlock* block = layout.BlockAt(at.row);
  if (block == nullptr) return std::nullopt;
  TextPlace place{.block = block->id, .is_end = is_end};
  const int row = at.row - block->first_row;
  if (row >= block->rows) {
    place.rows_below = row - block->rows;
    return place;
  }
  const auto lines = LinesOf(layout, *block);
  int blank_rows = 0;
  for (const std::string& line : lines.first(static_cast<std::size_t>(row))) {
    const int count = CountText(line);
    place.text_above += count;
    blank_rows = count == 0 ? blank_rows + 1 : 0;
  }
  const std::string& line = lines[static_cast<std::size_t>(row)];
  const int count = CountText(line);
  if (count == 0) {
    place.blank_rows_above = blank_rows;
  } else {
    const int before = CountText(line, at.col);
    place.text_above += before;
    // Right of the last character there is no other one to tell it by.
    if (before == count) place.is_end = true;
  }
  return place;
}

std::optional<TranscriptPoint> FindTextPlace(const TranscriptLayout& layout,
                                             const TextPlace& place) {
  const TranscriptBlock* block = layout.Find(place.block);
  if (block == nullptr) return std::nullopt;
  if (place.rows_below) {
    return TranscriptPoint{block->first_row + block->rows + *place.rows_below};
  }
  const auto lines = LinesOf(layout, *block);
  std::size_t row = 0;
  // The end of text is told by its last character.
  const bool after = place.is_end && place.text_above > 0;
  int left = place.text_above - (after ? 1 : 0);
  const bool blank = place.blank_rows_above && !after;
  for (; row < lines.size(); ++row) {
    const int count = CountText(lines[row]);
    if (blank ? left <= 0 : count > left) break;
    left -= count;
  }
  if (row == lines.size()) return std::nullopt;
  int col = 0;
  if (blank) {
    for (int i = 0; i < *place.blank_rows_above && row + 1 < lines.size() &&
                    CountText(lines[row + 1]) == 0;
         ++i) {
      ++row;
    }
  } else {
    VisitText(lines[row], [&](const Character& c) {
      col = after ? c.end : c.begin;
      return left-- > 0;
    });
  }
  return TranscriptPoint{block->first_row + static_cast<int>(row), col};
}

TranscriptPoint CarryPoint(const TranscriptLayout& from,
                           const TranscriptLayout& to, TranscriptPoint at,
                           bool is_end) {
  const TranscriptBlock* block = from.BlockAt(at.row);
  if (block == nullptr) return at;
  const TranscriptBlock* same = to.Find(block->id);
  // An answer can wrap at another place once it is written.
  if (from.width != to.width || (same != nullptr && same->id != block->id)) {
    const auto place = TextPlaceAt(from, at, is_end);
    const auto found = place ? FindTextPlace(to, *place) : std::nullopt;
    if (found) return *found;
  }
  for (;; --block) {
    if (const TranscriptBlock* now = to.Find(block->id)) {
      const int below = at.row - (block->first_row + block->rows);
      const int row = below >= 0
                          ? now->rows + below
                          : std::min(at.row - block->first_row, now->rows - 1);
      return {now->first_row + row, at.col};
    }
    if (block == from.blocks.data()) return at;
  }
}

std::string UnwrappedText(std::string_view text) {
  std::string out;
  VisitText(text, [&](const Character& c) {
    out += c.text;
    return true;
  });
  return out;
}

}  // namespace pike::tui
