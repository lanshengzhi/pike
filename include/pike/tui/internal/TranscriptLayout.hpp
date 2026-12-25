#pragma once

#include <compare>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// The rows of a card that can be folded: its header, then its body.
struct TranscriptCard {
  bool expanded{false};
  int header_rows{0};
  int body_rows{0};  // Shown, of `total_body_rows`.
  int total_body_rows{0};
  int scroll_top{0};      // The first body row shown.
  int scrollbar_col{-1};  // -1 without a scrollbar.
};

// A message, a card or a notice, of at least one row.
struct TranscriptBlock {
  std::string id{};  // The same in every layout.
  // Of an answer: the id it had while it was being written.
  std::string live_id{};
  int first_row{0};
  int rows{0};
  bool is_prompt{false};
  std::optional<TranscriptCard> card{};
};

// The whole transcript wrapped at one width. Row numbers mean nothing in
// another layout: CarryPoint() and TextPlace translate them.
struct TranscriptLayout {
  int width{0};
  std::vector<std::string> lines{};
  std::vector<TranscriptBlock> blocks{};  // From top to bottom.

  [[nodiscard]] int rows() const noexcept {
    return static_cast<int>(lines.size());
  }
  // The block `row` belongs to. Blank rows belong to the block above them.
  [[nodiscard]] const TranscriptBlock* BlockAt(int row) const noexcept;
  // The block with this id, or that had it while it was being written.
  [[nodiscard]] const TranscriptBlock* Find(std::string_view id) const noexcept;
};

struct TranscriptPoint {
  int row{0};
  int col{0};
  auto operator<=>(const TranscriptPoint&) const = default;
};

// A point told by its block and the text above it there, which wrapping at
// another width does not change.
struct TextPlace {
  std::string block{};
  int text_above{0};  // Visible characters.
  // On a blank row: the blank rows between that text and this one.
  std::optional<int> blank_rows_above{};
  // Below the block: the rows between them.
  std::optional<int> rows_below{};
  bool is_end{false};  // Right after that text, not before what follows it.
};

[[nodiscard]] std::optional<TextPlace> TextPlaceAt(
    const TranscriptLayout& layout, TranscriptPoint at, bool is_end = false);
// Empty when that text is gone, folded away or cut off.
[[nodiscard]] std::optional<TranscriptPoint> FindTextPlace(
    const TranscriptLayout& layout, const TextPlace& place);

// Where `to` shows what `from` shows at `at`, or else the nearest row left of
// its block. When the block is gone too, a point as far below the nearest one
// above it that `to` still has: a live card takes the same rows once it is a
// record. Not clamped to the rows of `to`. `is_end` is for the end of a range,
// which belongs to the text before it.
[[nodiscard]] TranscriptPoint CarryPoint(const TranscriptLayout& from,
                                         const TranscriptLayout& to,
                                         TranscriptPoint at,
                                         bool is_end = false);

// `text` without what wrapping changes: blanks, line ends, rules and borders.
[[nodiscard]] std::string UnwrappedText(std::string_view text);

}  // namespace pike::tui
