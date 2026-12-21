#include "pike/support/Glob.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {

using pike::GitIgnoreRule;
using pike::MatchGitIgnoreRule;
using pike::MatchGlob;
using pike::ParseGitIgnoreContent;

}  // namespace

TEST_CASE("Glob: MatchGlob wildcards, classes, escapes, case, long text") {
  // Literal and single-star fast paths.
  CHECK(MatchGlob("foo.cpp", "foo.cpp"));
  CHECK(!MatchGlob("foo.cpp", "FOO.CPP"));
  CHECK(MatchGlob("foo.cpp", "FOO.CPP", true));
  CHECK(MatchGlob("*.cpp", "main.cpp"));
  CHECK(MatchGlob("*.cpp", "MAIN.CPP", true));
  CHECK(!MatchGlob("*.cpp", "src/main.cpp"));

  // Double-star and "**/".
  CHECK(MatchGlob("**/*.cpp", "main.cpp"));
  CHECK(MatchGlob("**/*.cpp", "src/a/main.cpp"));
  CHECK(!MatchGlob("**/*.cpp", "src/a/main.hpp"));
  CHECK(MatchGlob("src/**", "src/a/b/c.txt"));
  CHECK(!MatchGlob("src/**", "lib/a.txt"));

  // "?", character classes, negation, and ranges.
  CHECK(MatchGlob("a?c", "abc"));
  CHECK(!MatchGlob("a?c", "a/c"));
  CHECK(MatchGlob("[a-c]1", "b1"));
  CHECK(!MatchGlob("[a-c]1", "d1"));
  CHECK(MatchGlob("[!a-c]1", "d1"));
  CHECK(!MatchGlob("[!a-c]1", "b1"));
  CHECK(MatchGlob("[^0-9]", "x"));
  CHECK(!MatchGlob("[^0-9]", "5"));
  CHECK(MatchGlob("[A-Z]", "m", true));

  // Leading ']' is a literal class member; unclosed classes match literally.
  CHECK(MatchGlob("[]a]", "]"));
  CHECK(MatchGlob("[]a]", "a"));
  CHECK(!MatchGlob("[]a]", "b"));
  CHECK(MatchGlob("[!]a]", "b"));
  CHECK(!MatchGlob("[!]a]", "]"));
  CHECK(!MatchGlob("[!]a]", "a"));
  CHECK(MatchGlob("[^]a]", "b"));
  CHECK(!MatchGlob("[^]a]", "]"));
  CHECK(MatchGlob("[]", "[]"));
  CHECK(!MatchGlob("[]", "]"));
  CHECK(MatchGlob("[abc", "[abc"));
  CHECK(!MatchGlob("[abc", "a"));

  // Backslash escapes treat metacharacters literally; trailing '\' is literal.
  CHECK(MatchGlob(R"(a\*b\?c)", "a*b?c"));
  CHECK(!MatchGlob(R"(a\*b\?c)", "aXXXbYc"));
  CHECK(MatchGlob(R"(trail\)", R"(trail\)"));

  // Text longer than the 256-byte stack DP buffer uses the heap path.
  const std::string long_dir(300U, 'a');
  const std::string long_path = long_dir + "/target.cpp";
  CHECK(MatchGlob("**/target.cpp", long_path));
  CHECK(!MatchGlob("**/other.cpp", long_path));
}

TEST_CASE("Glob: ParseGitIgnoreContent and MatchGitIgnoreRule") {
  std::vector<GitIgnoreRule> rules;
  ParseGitIgnoreContent(
      "# comment\r\n"
      "\r\n"
      "*.log   \r\n"
      "keep\\ \n"
      "build/\n"
      "/root.txt\n"
      "sub/item.txt\n"
      "!important.log\n"
      "\\#hash\n"
      "\\!bang\n",
      rules);

  REQUIRE(rules.size() == 8U);

  CHECK(rules[0].pattern == "*.log");
  CHECK(!rules[0].negated);
  CHECK(!rules[0].dir_only);
  CHECK(!rules[0].anchored);
  CHECK(MatchGitIgnoreRule(rules[0], "a/b/app.log", "app.log", false));

  CHECK(rules[1].pattern == "keep\\ ");
  CHECK(MatchGitIgnoreRule(rules[1], "keep ", "keep ", false));

  CHECK(rules[2].pattern == "build");
  CHECK(rules[2].dir_only);
  CHECK(!MatchGitIgnoreRule(rules[2], "build", "build", false));
  CHECK(MatchGitIgnoreRule(rules[2], "a/build", "build", true));

  CHECK(rules[3].pattern == "root.txt");
  CHECK(rules[3].anchored);
  CHECK(MatchGitIgnoreRule(rules[3], "root.txt", "root.txt", false));
  CHECK(!MatchGitIgnoreRule(rules[3], "sub/root.txt", "root.txt", false));

  CHECK(rules[4].pattern == "sub/item.txt");
  CHECK(rules[4].anchored);
  CHECK(MatchGitIgnoreRule(rules[4], "sub/item.txt", "item.txt", false));
  CHECK(!MatchGitIgnoreRule(rules[4], "other/sub/item.txt", "item.txt", false));

  CHECK(rules[5].pattern == "important.log");
  CHECK(rules[5].negated);
  CHECK(MatchGitIgnoreRule(rules[5], "x/important.log", "important.log",
                           false));

  CHECK(rules[6].pattern == "#hash");
  CHECK(MatchGitIgnoreRule(rules[6], "#hash", "#hash", false));

  CHECK(rules[7].pattern == "!bang");
  CHECK(!rules[7].negated);
  CHECK(MatchGitIgnoreRule(rules[7], "!bang", "!bang", false));
}
