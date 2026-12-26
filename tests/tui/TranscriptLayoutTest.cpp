#include "pike/tui/internal/TranscriptLayout.hpp"

#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

namespace {

using pike::tui::CarryPoint;
using pike::tui::FindTextPlace;
using pike::tui::TextPlaceAt;
using pike::tui::TranscriptLayout;
using pike::tui::TranscriptPoint;

struct Block {
  std::string id;
  std::vector<std::string> lines;
};

// Blocks below each other, with a blank row between them.
TranscriptLayout Stack(int width, const std::vector<Block>& blocks) {
  TranscriptLayout out{.width = width};
  for (const Block& block : blocks) {
    if (!out.lines.empty()) out.lines.emplace_back();
    out.blocks.push_back({.id = block.id,
                          .first_row = out.rows(),
                          .rows = static_cast<int>(block.lines.size())});
    out.lines.insert(out.lines.end(), block.lines.begin(), block.lines.end());
  }
  return out;
}

std::optional<TranscriptPoint> FindIn(const TranscriptLayout& to,
                                      const TranscriptLayout& from,
                                      TranscriptPoint at) {
  const auto place = TextPlaceAt(from, at);
  return place ? FindTextPlace(to, *place) : std::nullopt;
}

}  // namespace

TEST_CASE("Transcript layout: a row belongs to the block above it") {
  const auto layout = Stack(20, {{"a", {"one", "two"}}, {"b", {"three"}}});
  REQUIRE(layout.BlockAt(1) != nullptr);
  CHECK(layout.BlockAt(1)->id == "a");
  CHECK(layout.BlockAt(2)->id == "a");  // The blank row below it.
  CHECK(layout.BlockAt(3)->id == "b");
  CHECK(layout.BlockAt(-1) == nullptr);
  REQUIRE(layout.Find("b") != nullptr);
  CHECK(layout.Find("b")->first_row == 3);
  CHECK(layout.Find("c") == nullptr);
}

TEST_CASE("Transcript layout: text is found again at another width") {
  SUBCASE("in a box whose borders and padding follow the width") {
    const auto wide = Stack(
        16, {{"box",
              {"┌──────────────┐", "│ 你好 abc def │", "└──────────────┘"}}});
    const auto narrow = Stack(
        9,
        {{"box",
          {"┌───────┐", "│ 你好  │", "│ abc   │", "│ def   │", "└───────┘"}}});
    // The second wide character, and a letter within a word.
    CHECK(FindIn(narrow, wide, {1, 4}) == TranscriptPoint{1, 4});
    CHECK(FindIn(narrow, wide, {1, 8}) == TranscriptPoint{2, 3});
    CHECK(FindIn(narrow, wide, {1, 11}) == TranscriptPoint{3, 2});
    CHECK(FindIn(wide, narrow, {3, 0}) == TranscriptPoint{1, 11});
  }
  SUBCASE("whatever its colors") {
    const auto plain = Stack(9, {{"a", {"one two", "three"}}});
    const auto colored = Stack(
        5, {{"a", {"\x1b[1mone\x1b[0m", "\x1b[31;1mtwo", "three\x1b[m"}}});
    CHECK(FindIn(colored, plain, {0, 4}) == TranscriptPoint{1, 0});
    CHECK(FindIn(plain, colored, {2, 2}) == TranscriptPoint{1, 2});
  }
  SUBCASE("on the blank rows between paragraphs and between blocks") {
    const auto wide =
        Stack(9, {{"a", {"one two", "", "", "three"}}, {"b", {"four"}}});
    const auto narrow =
        Stack(5, {{"a", {"one", "two", "", "", "three"}}, {"b", {"four"}}});
    CHECK(FindIn(narrow, wide, {1, 0}) == TranscriptPoint{2, 0});
    CHECK(FindIn(narrow, wide, {2, 0}) == TranscriptPoint{3, 0});
    CHECK(FindIn(narrow, wide, {4, 0}) == TranscriptPoint{5, 0});
    CHECK(FindIn(wide, narrow, {5, 0}) == TranscriptPoint{4, 0});
  }
  SUBCASE("unless a narrower row cuts it off") {
    const auto wide = Stack(9, {{"a", {"head", "one two"}}, {"b", {"three"}}});
    const auto narrow = Stack(5, {{"a", {"head", "one…"}}, {"b", {"three"}}});
    CHECK(FindIn(narrow, wide, {1, 5}) == std::nullopt);
    CHECK(CarryPoint(wide, narrow, {1, 5}).row == 1);
  }
  SUBCASE("unless its block is gone") {
    const auto with = Stack(9, {{"a", {"one"}}, {"b", {"two"}}});
    const auto without = Stack(5, {{"a", {"one"}}});
    CHECK(FindIn(without, with, {2, 0}) == std::nullopt);
  }
}

TEST_CASE("Transcript layout: a point is carried to where its text went") {
  const auto before = Stack(20, {{"a", {"one", "two", "three"}},
                                 {"b", {"four"}},
                                 {"live", {"five", "six"}}});
  SUBCASE("below older blocks") {
    const auto after = Stack(20, {{"old", {"zero"}},
                                  {"a", {"one", "two", "three"}},
                                  {"b", {"four"}},
                                  {"live", {"five", "six"}}});
    CHECK(CarryPoint(before, after, {1, 2}) == TranscriptPoint{3, 2});
    CHECK(CarryPoint(before, after, {3, 0}) == TranscriptPoint{5, 0});
    CHECK(CarryPoint(before, after, {7, 1}) == TranscriptPoint{9, 1});
  }
  SUBCASE("into the record of a live answer") {
    const auto after = Stack(20, {{"a", {"one", "two", "three"}},
                                  {"b", {"four"}},
                                  {"r5", {"five", "six"}},
                                  {"r6", {"seven"}}});
    CHECK(CarryPoint(before, after, {7, 1}) == TranscriptPoint{7, 1});
  }
  SUBCASE("to the last row left of a folded card") {
    const auto after =
        Stack(20, {{"a", {"one"}}, {"b", {"four"}}, {"live", {"five", "six"}}});
    CHECK(CarryPoint(before, after, {2, 1}) == TranscriptPoint{0, 1});
    CHECK(CarryPoint(before, after, {3, 0}) == TranscriptPoint{1, 0});
    CHECK(CarryPoint(before, after, {4, 0}) == TranscriptPoint{2, 0});
  }
  SUBCASE("nowhere, when no block is left above it") {
    const auto after = Stack(20, {{"other", {"nine"}}});
    CHECK(CarryPoint(before, after, {4, 3}) == TranscriptPoint{4, 3});
  }
}
