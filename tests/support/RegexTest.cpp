#include "pike/support/OffloadPool.hpp"
#include "pike/support/Regex.hpp"

#include <doctest/doctest.h>

#include <array>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

TEST_CASE("Regex: compiles and matches modern PCRE2 syntax and anchors") {
  const auto digits = pike::Regex::Compile(R"(^\d{3}-\d{4}$)");
  REQUIRE(digits.has_value());
  CHECK(digits->IsMatch("123-4567"));
  CHECK_FALSE(digits->IsMatch("abc-defg"));
  CHECK_FALSE(digits->IsMatch("12-345"));

  const auto ws = pike::Regex::Compile(R"(foo\s+bar)");
  REQUIRE(ws.has_value());
  CHECK(ws->IsMatch("foo bar"));
  CHECK(ws->IsMatch("foo\t\nbar"));
  CHECK_FALSE(ws->IsMatch("foobar"));

  const auto noncapture = pike::Regex::Compile(R"(^(?:edit|write)_many$)");
  REQUIRE(noncapture.has_value());
  CHECK(noncapture->IsMatch("edit_many"));
  CHECK(noncapture->IsMatch("write_many"));
  CHECK_FALSE(noncapture->IsMatch("edit"));
  CHECK_FALSE(noncapture->IsMatch("prefix edit_many"));

  const auto pos_lookahead = pike::Regex::Compile(R"(foo(?=bar))");
  REQUIRE(pos_lookahead.has_value());
  CHECK(pos_lookahead->IsMatch("foobar"));
  CHECK_FALSE(pos_lookahead->IsMatch("foobaz"));

  const auto neg_lookahead = pike::Regex::Compile(R"(edit(?!_many))");
  REQUIRE(neg_lookahead.has_value());
  CHECK(neg_lookahead->IsMatch("edit"));
  CHECK(neg_lookahead->IsMatch("edit|write"));
  CHECK_FALSE(neg_lookahead->IsMatch("edit_many"));

  const auto plain = pike::Regex::Compile("edit");
  REQUIRE(plain.has_value());
  CHECK(plain->IsMatch("edit_many"));
  CHECK_FALSE(plain->IsFullMatch("edit_many"));
  CHECK(plain->IsFullMatch("edit"));
}

TEST_CASE("Regex: honors case, multiline, literal, and JIT options") {
  const auto case_sensitive = pike::Regex::Compile("edit");
  REQUIRE(case_sensitive.has_value());
  CHECK(case_sensitive->IsMatch("edit"));
  CHECK_FALSE(case_sensitive->IsMatch("EDIT"));

  const auto caseless =
      pike::Regex::Compile("héllo", pike::RegexOptions{.ignore_case = true});
  REQUIRE(caseless.has_value());
  CHECK(caseless->IsMatch("HÉLLO world"));
  CHECK(caseless->IsMatch("héllo"));
  CHECK_FALSE(caseless->IsMatch("world"));

  const auto single_line = pike::Regex::Compile("^foo$");
  REQUIRE(single_line.has_value());
  CHECK(single_line->IsMatch("foo"));
  CHECK_FALSE(single_line->IsMatch("line1\nfoo\nline3"));

  const auto multiline =
      pike::Regex::Compile("^foo$", pike::RegexOptions{.multiline = true});
  REQUIRE(multiline.has_value());
  CHECK(multiline->IsMatch("line1\nfoo\nline3"));
  CHECK(multiline->IsMatch("line1\nfoo"));
  CHECK(multiline->IsMatch("foo\nline3"));
  CHECK_FALSE(multiline->IsMatch("line1\nfoobar\nline3"));

  const auto literal_plus =
      pike::Regex::Compile("a+b", pike::RegexOptions{.literal = true});
  REQUIRE(literal_plus.has_value());
  CHECK(literal_plus->IsMatch("a+b"));
  CHECK_FALSE(literal_plus->IsMatch("aab"));

  const auto literal_escape =
      pike::Regex::Compile(R"(\d)", pike::RegexOptions{.literal = true});
  REQUIRE(literal_escape.has_value());
  CHECK(literal_escape->IsMatch(R"(value=\d)"));
  CHECK_FALSE(literal_escape->IsMatch("value=5"));

  const auto no_jit = pike::Regex::Compile(R"(^\d+\s+(?:foo|bar)$)",
                                           pike::RegexOptions{.jit = false});
  REQUIRE(no_jit.has_value());
  CHECK(no_jit->IsMatch("42 foo"));
  CHECK(no_jit->IsFullMatch("7 bar"));
  CHECK_FALSE(no_jit->IsMatch("x foo"));

  const auto with_jit = pike::Regex::Compile(R"(^\d+\s+(?:foo|bar)$)",
                                             pike::RegexOptions{.jit = true});
  REQUIRE(with_jit.has_value());
  CHECK(with_jit->IsMatch("42 bar"));
  CHECK_FALSE(with_jit->IsMatch("42 baz"));
}

TEST_CASE("Regex: reports structured invalid-argument errors on bad patterns") {
  constexpr std::string_view kPrefix = "invalid regex pattern at offset ";
  const std::vector<std::string_view> bad_patterns = {
      "[unclosed", "(", ")", "*abc", "a{2,1}", "(?P<", "(?z)", "\\", "[z-a]",
  };
  for (const std::string_view pat : bad_patterns) {
    CAPTURE(pat);
    const auto re = pike::Regex::Compile(pat);
    REQUIRE_FALSE(re.has_value());
    CHECK(re.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(re.error().message.starts_with(kPrefix));
    CHECK(re.error().message.size() > kPrefix.size() + 2U);
  }

  const auto literal_bad =
      pike::Regex::Compile("[", pike::RegexOptions{.literal = true});
  REQUIRE(literal_bad.has_value());
  CHECK(literal_bad->IsMatch("["));
  CHECK_FALSE(literal_bad->IsMatch("a"));
}

TEST_CASE("Regex: handles empty patterns, empty subjects, and buffer slices") {
  const auto empty_pat = pike::Regex::Compile("");
  REQUIRE(empty_pat.has_value());
  CHECK(empty_pat->IsMatch(""));
  CHECK(empty_pat->IsFullMatch(""));
  CHECK(empty_pat->IsMatch("abc"));
  CHECK_FALSE(empty_pat->IsFullMatch("abc"));

  const std::string_view null_empty;
  CHECK(null_empty.data() == nullptr);
  CHECK(empty_pat->IsMatch(null_empty));
  CHECK(empty_pat->IsFullMatch(null_empty));

  const auto star = pike::Regex::Compile("a*");
  REQUIRE(star.has_value());
  CHECK(star->IsMatch(null_empty));
  CHECK(star->IsFullMatch(null_empty));
  CHECK(star->IsFullMatch("aaa"));
  CHECK_FALSE(star->IsFullMatch("aab"));

  const auto letter = pike::Regex::Compile("a");
  REQUIRE(letter.has_value());
  CHECK_FALSE(letter->IsMatch(""));
  CHECK_FALSE(letter->IsMatch(null_empty));
  CHECK_FALSE(letter->IsFullMatch(null_empty));

  const std::string backing = "xxedit_manyyy";
  const std::string_view slice{backing.data() + 2, 4};
  const auto exact = pike::Regex::Compile("edit");
  REQUIRE(exact.has_value());
  CHECK(exact->IsMatch(slice));
  CHECK(exact->IsFullMatch(slice));
  CHECK_FALSE(exact->IsFullMatch(std::string_view{backing}));

  const auto alt_exact = pike::Regex::Compile("a|ab");
  REQUIRE(alt_exact.has_value());
  CHECK(alt_exact->IsFullMatch("ab"));
  CHECK(alt_exact->IsFullMatch("a"));
  CHECK_FALSE(alt_exact->IsFullMatch("abc"));

  const auto digit = pike::Regex::Compile(R"(\d)");
  REQUIRE(digit.has_value());
  CHECK(digit->IsMatch("\xD9\xA1"));  // U+0661 ARABIC-INDIC DIGIT ONE via UCP.

  const std::string invalid_utf8{"\xff\xfe", 2};
  CHECK_FALSE(exact->IsMatch(invalid_utf8));
  const auto adjacent = pike::Regex::Compile("x");
  REQUIRE(adjacent.has_value());
  const std::string mixed_bytes{"\xffx\xfe", 3};
  CHECK(adjacent->IsMatch(mixed_bytes));

  const std::string embedded_nul{"a\0b", 3};
  const auto after_nul = pike::Regex::Compile("b$");
  REQUIRE(after_nul.has_value());
  CHECK(after_nul->IsMatch(embedded_nul));
}

TEST_CASE("Regex: move semantics and reusable match contexts scan safely") {
  SUBCASE("Regex move construction and move assignment transfer ownership") {
    auto first = pike::Regex::Compile("^foo\\d+$");
    REQUIRE(first.has_value());
    pike::Regex moved{std::move(*first)};
    CHECK(moved.IsMatch("foo42"));
    CHECK(moved.IsFullMatch("foo7"));
    CHECK_FALSE(moved.IsMatch("foo"));

    auto second = pike::Regex::Compile("^bar$");
    REQUIRE(second.has_value());
    *second = std::move(moved);
    CHECK(second->IsMatch("foo99"));
    CHECK_FALSE(second->IsMatch("bar"));
    CHECK_FALSE(moved.IsMatch("foo99"));
  }

  SUBCASE("FindNext scans successive matches and honors start bounds") {
    auto re = pike::Regex::Compile(R"([a-z]+\d+)");
    REQUIRE(re.has_value());
    pike::RegexMatchContext ctx = re->CreateMatchContext();
    const std::string text = "a1_b22_c333";

    std::size_t pos = 0;
    const std::size_t h1 = re->FindNext(text, pos, ctx);
    REQUIRE(h1 == 0U);
    pos = h1 + 1U;
    const std::size_t h2 = re->FindNext(text, pos, ctx);
    REQUIRE(h2 == 3U);
    pos = h2 + 1U;
    const std::size_t h3 = re->FindNext(text, pos, ctx);
    REQUIRE(h3 == 7U);
    CHECK(re->FindNext(text, h3 + 1U, ctx) == std::string_view::npos);
    CHECK(re->FindNext(text, text.size(), ctx) == std::string_view::npos);
    CHECK(re->FindNext(text, text.size() + 10U, ctx) == std::string_view::npos);
    CHECK(re->FindNext("", 0U, ctx) == std::string_view::npos);

    const auto empty_re = pike::Regex::Compile("");
    REQUIRE(empty_re.has_value());
    CHECK(empty_re->FindNext("abc", 3U, ctx) == 3U);
  }

  SUBCASE("Match contexts are independently movable and non-interfering") {
    auto re = pike::Regex::Compile("x");
    REQUIRE(re.has_value());

    pike::RegexMatchContext empty_ctx;
    CHECK(re->FindNext("xxx", 0U, empty_ctx) == std::string_view::npos);

    pike::RegexMatchContext ctx_a = re->CreateMatchContext();
    CHECK(re->FindNext("0x__x", 0U, ctx_a) == 1U);

    pike::RegexMatchContext moved_ctx{std::move(ctx_a)};
    CHECK(re->FindNext("0x__x", 0U, moved_ctx) == 1U);
    CHECK(re->FindNext("0x__x", 0U, ctx_a) == std::string_view::npos);

    ctx_a = re->CreateMatchContext();
    CHECK(re->FindNext("0x__x", 2U, ctx_a) == 4U);
    CHECK(re->FindNext("0x__x", 2U, moved_ctx) == 4U);
    CHECK(re->FindNext("0x__x", 0U, moved_ctx) == 1U);
  }

  SUBCASE(
      "Shared compiled Regex matches concurrently with per-thread contexts") {
    auto re = pike::Regex::Compile(R"(tok_\d+)",
                                   pike::RegexOptions{.ignore_case = true});
    REQUIRE(re.has_value());
    const std::string text = "tok_1 xx TOK_22 yy tok_333";
    std::array<std::size_t, 4> counts{};
    pike::OffloadPool::RunParallelSlices(
        4, 4, [&](std::size_t worker, std::size_t) {
          auto ctx = re->CreateMatchContext();
          std::size_t found = 0;
          std::size_t pos = 0;
          while (pos <= text.size()) {
            const std::size_t hit = re->FindNext(text, pos, ctx);
            if (hit == std::string_view::npos) break;
            ++found;
            pos = hit + 5U;
          }
          counts[worker] = found;
        });
    for (const std::size_t c : counts) {
      CHECK(c == 3U);
    }
  }
}
