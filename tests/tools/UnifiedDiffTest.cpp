#include <doctest/doctest.h>

#include "UnifiedDiff.hpp"

#include <string>

namespace {

using pike::tools::detail::MakeUnifiedDiff;
using pike::tools::detail::UnifiedDiffOptions;

}  // namespace

TEST_CASE("UnifiedDiff returns empty string for identical inputs") {
  CHECK(MakeUnifiedDiff("", "", "a/f.txt", "b/f.txt").empty());
  CHECK(MakeUnifiedDiff("alpha\nbeta\n", "alpha\nbeta\n", "a/f.txt", "b/f.txt")
            .empty());
}

TEST_CASE(
    "UnifiedDiff formats single-hunk replacement with 3 lines of context") {
  const std::string old_text =
      "line1\nline2\nline3\nline4\nold5\nline6\nline7\nline8\nline9\n";
  const std::string new_text =
      "line1\nline2\nline3\nline4\nnew5\nline6\nline7\nline8\nline9\n";

  const std::string diff =
      MakeUnifiedDiff(old_text, new_text, "a/sample.txt", "b/sample.txt");

  const std::string expected =
      "--- a/sample.txt\n"
      "+++ b/sample.txt\n"
      "@@ -2,7 +2,7 @@\n"
      " line2\n"
      " line3\n"
      " line4\n"
      "-old5\n"
      "+new5\n"
      " line6\n"
      " line7\n"
      " line8\n";
  CHECK(diff == expected);
}

TEST_CASE(
    "UnifiedDiff emits separate hunks for distant changes and merges nearby "
    "ones") {
  std::string old_text;
  std::string new_text;
  for (int i = 1; i <= 20; ++i) {
    const std::string line = "row" + std::to_string(i) + "\n";
    old_text += line;
    if (i == 2) {
      new_text += "ROW2\n";
    } else if (i == 18) {
      new_text += "ROW18\n";
    } else {
      new_text += line;
    }
  }

  const std::string diff =
      MakeUnifiedDiff(old_text, new_text, "a/multi.txt", "b/multi.txt");
  CHECK(diff.find("@@ -1,5 +1,5 @@\n") != std::string::npos);
  CHECK(diff.find("@@ -15,6 +15,6 @@\n") != std::string::npos);
  CHECK(diff.find("-row2\n+ROW2\n") != std::string::npos);
  CHECK(diff.find("-row18\n+ROW18\n") != std::string::npos);
  // Distant middle line should not appear in either hunk.
  CHECK(diff.find("row10") == std::string::npos);
}

TEST_CASE(
    "UnifiedDiff handles pure insertion, pure deletion, and no-newline EOF") {
  SUBCASE("insertion into empty file uses zero-count old range") {
    const std::string diff =
        MakeUnifiedDiff("", "one\ntwo\n", "a/new.txt", "b/new.txt");
    CHECK(diff ==
          "--- a/new.txt\n"
          "+++ b/new.txt\n"
          "@@ -0,0 +1,2 @@\n"
          "+one\n"
          "+two\n");
  }

  SUBCASE("deletion to empty file uses zero-count new range") {
    const std::string diff =
        MakeUnifiedDiff("one\n", "", "a/gone.txt", "b/gone.txt");
    CHECK(diff ==
          "--- a/gone.txt\n"
          "+++ b/gone.txt\n"
          "@@ -1 +0,0 @@\n"
          "-one\n");
  }

  SUBCASE(
      "emits No newline at end of file marker when trailing newline differs") {
    const std::string diff =
        MakeUnifiedDiff("hello", "hello\n", "a/nl.txt", "b/nl.txt");
    CHECK(diff ==
          "--- a/nl.txt\n"
          "+++ b/nl.txt\n"
          "@@ -1 +1 @@\n"
          "-hello\n"
          "\\ No newline at end of file\n"
          "+hello\n");
  }
}

TEST_CASE(
    "UnifiedDiff bounded fallbacks handle large windows and tight work "
    "budgets") {
  std::string old_text;
  std::string new_text;
  for (int i = 0; i < 200; ++i) {
    old_text += "old-line-" + std::to_string(i) + "\n";
    new_text += "new-line-" + std::to_string(i) + "\n";
  }

  SUBCASE(
      "max_window_bytes fallback produces a valid single replacement hunk") {
    const std::string diff = MakeUnifiedDiff(
        old_text, new_text, "a/big.txt", "b/big.txt",
        UnifiedDiffOptions{.context_lines = 3, .max_window_bytes = 128});
    CHECK(diff.starts_with(
        "--- a/big.txt\n+++ b/big.txt\n@@ -1,200 +1,200 @@\n"));
    CHECK(diff.find("-old-line-0\n") != std::string::npos);
    CHECK(diff.find("+new-line-199\n") != std::string::npos);
  }

  SUBCASE("max_output_bytes bounds large-window fallback emission") {
    const std::string diff =
        MakeUnifiedDiff(old_text, new_text, "a/huge.txt", "b/huge.txt",
                        UnifiedDiffOptions{
                            .context_lines = 3,
                            .max_window_bytes = 128,
                            .max_output_bytes = 200,
                        });
    CHECK(diff.starts_with(
        "--- a/huge.txt\n+++ b/huge.txt\n@@ -1,200 +1,200 @@\n"));
    CHECK(diff.find("-old-line-0\n") != std::string::npos);
    CHECK(diff.find("+new-line-0\n") != std::string::npos);
    CHECK(diff.find("[diff truncated: omitted ") != std::string::npos);
    CHECK(diff.size() < 600);
  }

  SUBCASE("small work_limit degrades gracefully without losing lines") {
    const std::string diff = MakeUnifiedDiff(
        old_text, new_text, "a/work.txt", "b/work.txt",
        UnifiedDiffOptions{.context_lines = 3, .work_limit = 16});
    CHECK(diff.starts_with(
        "--- a/work.txt\n+++ b/work.txt\n@@ -1,200 +1,200 @@\n"));
    CHECK(diff.find("-old-line-0\n") != std::string::npos);
    CHECK(diff.find("+new-line-199\n") != std::string::npos);
  }

  SUBCASE("sanitizes invalid UTF-8 and NUL bytes from disk content") {
    const std::string bad_old{"prefix\0\xFF\n", 9};
    const std::string good_new = "fixed\n";
    const std::string diff =
        MakeUnifiedDiff(bad_old, good_new, "a/bin.txt", "b/bin.txt");
    CHECK(diff.find('\0') == std::string::npos);
    CHECK(diff.find("-prefix\xEF\xBF\xBD\xEF\xBF\xBD\n") != std::string::npos);
    CHECK(diff.find("+fixed\n") != std::string::npos);
  }
}
