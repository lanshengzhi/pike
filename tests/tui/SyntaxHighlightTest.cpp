#include "pike/tui/internal/SyntaxHighlight.hpp"

#include <doctest/doctest.h>

#include <string_view>
#include <vector>

namespace {

using pike::tui::DetectSyntaxLanguageFromFence;
using pike::tui::DetectSyntaxLanguageFromPath;
using pike::tui::SyntaxLanguage;
using pike::tui::SyntaxLineState;
using pike::tui::SyntaxSpan;
using pike::tui::SyntaxTokenKind;
using pike::tui::TokenizeSyntaxLine;

void VerifyPartition(std::string_view line,
                     const std::vector<SyntaxSpan>& spans) {
  std::size_t cursor = 0;
  for (std::size_t i = 0; i < spans.size(); ++i) {
    CHECK(spans[i].length > 0U);
    CHECK(spans[i].begin == cursor);
    if (i > 0U) {
      CHECK(spans[i].kind != spans[i - 1U].kind);
    }
    cursor += spans[i].length;
  }
  CHECK(cursor == line.size());
}

bool HasToken(std::string_view line, const std::vector<SyntaxSpan>& spans,
              std::string_view needle, SyntaxTokenKind kind) {
  for (const auto& sp : spans) {
    if (sp.kind == kind && line.substr(sp.begin, sp.length).find(needle) !=
                               std::string_view::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST_CASE("SyntaxHighlight: fence and path language detection") {
  SUBCASE("markdown fence tags") {
    CHECK(DetectSyntaxLanguageFromFence("cpp") == SyntaxLanguage::kCpp);
    CHECK(DetectSyntaxLanguageFromFence("c++ title=demo") ==
          SyntaxLanguage::kCpp);
    CHECK(DetectSyntaxLanguageFromFence("C") == SyntaxLanguage::kCpp);
    CHECK(DetectSyntaxLanguageFromFence("rust") == SyntaxLanguage::kRust);
    CHECK(DetectSyntaxLanguageFromFence("rs") == SyntaxLanguage::kRust);
    CHECK(DetectSyntaxLanguageFromFence("python") == SyntaxLanguage::kPython);
    CHECK(DetectSyntaxLanguageFromFence("py") == SyntaxLanguage::kPython);
    CHECK(DetectSyntaxLanguageFromFence("ts") == SyntaxLanguage::kTypeScript);
    CHECK(DetectSyntaxLanguageFromFence("tsx") == SyntaxLanguage::kTypeScript);
    CHECK(DetectSyntaxLanguageFromFence("javascript") ==
          SyntaxLanguage::kTypeScript);
    CHECK(DetectSyntaxLanguageFromFence("jsx") == SyntaxLanguage::kTypeScript);
    CHECK(DetectSyntaxLanguageFromFence("go") == SyntaxLanguage::kGo);
    CHECK(DetectSyntaxLanguageFromFence("bash") == SyntaxLanguage::kShell);
    CHECK(DetectSyntaxLanguageFromFence("sh") == SyntaxLanguage::kShell);
    CHECK(DetectSyntaxLanguageFromFence("jsonc") == SyntaxLanguage::kJson);
    CHECK(DetectSyntaxLanguageFromFence("yml") == SyntaxLanguage::kYaml);
    CHECK(DetectSyntaxLanguageFromFence("toml") == SyntaxLanguage::kToml);
    CHECK(DetectSyntaxLanguageFromFence("postgresql") == SyntaxLanguage::kSql);
    CHECK(DetectSyntaxLanguageFromFence("html") == SyntaxLanguage::kHtml);
    CHECK(DetectSyntaxLanguageFromFence("xml") == SyntaxLanguage::kHtml);
    CHECK(DetectSyntaxLanguageFromFence("scss") == SyntaxLanguage::kCss);
    CHECK(DetectSyntaxLanguageFromFence("cmake") == SyntaxLanguage::kCMake);
    CHECK(DetectSyntaxLanguageFromFence("makefile") ==
          SyntaxLanguage::kMakefile);
    CHECK(DetectSyntaxLanguageFromFence("diff") == SyntaxLanguage::kDiff);
    CHECK(DetectSyntaxLanguageFromFence("patch") == SyntaxLanguage::kDiff);
    CHECK(DetectSyntaxLanguageFromFence("") == SyntaxLanguage::kPlain);
    CHECK(DetectSyntaxLanguageFromFence("text") == SyntaxLanguage::kPlain);
  }

  SUBCASE("file paths and special basenames") {
    CHECK(DetectSyntaxLanguageFromPath("src/tui/MarkdownRenderer.cpp") ==
          SyntaxLanguage::kCpp);
    CHECK(DetectSyntaxLanguageFromPath(
              "include/pike/tui/SyntaxHighlight.hpp") == SyntaxLanguage::kCpp);
    CHECK(DetectSyntaxLanguageFromPath("src/main.rs") == SyntaxLanguage::kRust);
    CHECK(DetectSyntaxLanguageFromPath("scripts/check.py") ==
          SyntaxLanguage::kPython);
    CHECK(DetectSyntaxLanguageFromPath("web/App.tsx") ==
          SyntaxLanguage::kTypeScript);
    CHECK(DetectSyntaxLanguageFromPath("cmd/server.go") == SyntaxLanguage::kGo);
    CHECK(DetectSyntaxLanguageFromPath("scripts/check.sh") ==
          SyntaxLanguage::kShell);
    CHECK(DetectSyntaxLanguageFromPath("/home/user/.bashrc") ==
          SyntaxLanguage::kShell);
    CHECK(DetectSyntaxLanguageFromPath("package.json") ==
          SyntaxLanguage::kJson);
    CHECK(DetectSyntaxLanguageFromPath(".github/workflows/ci.yml") ==
          SyntaxLanguage::kYaml);
    CHECK(DetectSyntaxLanguageFromPath("Cargo.toml") == SyntaxLanguage::kToml);
    CHECK(DetectSyntaxLanguageFromPath("migrations/001.sql") ==
          SyntaxLanguage::kSql);
    CHECK(DetectSyntaxLanguageFromPath("public/index.html") ==
          SyntaxLanguage::kHtml);
    CHECK(DetectSyntaxLanguageFromPath("assets/icon.svg") ==
          SyntaxLanguage::kHtml);
    CHECK(DetectSyntaxLanguageFromPath("styles/main.css") ==
          SyntaxLanguage::kCss);
    CHECK(DetectSyntaxLanguageFromPath("CMakeLists.txt") ==
          SyntaxLanguage::kCMake);
    CHECK(DetectSyntaxLanguageFromPath("cmake/CompilerOptions.cmake") ==
          SyntaxLanguage::kCMake);
    CHECK(DetectSyntaxLanguageFromPath("Makefile") ==
          SyntaxLanguage::kMakefile);
    CHECK(DetectSyntaxLanguageFromPath("rules.mk") ==
          SyntaxLanguage::kMakefile);
    CHECK(DetectSyntaxLanguageFromPath("changes.patch") ==
          SyntaxLanguage::kDiff);
    CHECK(DetectSyntaxLanguageFromPath("README.txt") == SyntaxLanguage::kPlain);
  }
}

TEST_CASE("SyntaxHighlight: per-language tokens and multi-line state") {
  SUBCASE("C++ preprocessor, keywords, types, numbers, operators, comments") {
    SyntaxLineState st{};
    const std::string_view l1 = "#include <vector>";
    const auto s1 = TokenizeSyntaxLine(l1, SyntaxLanguage::kCpp, st);
    VerifyPartition(l1, s1);
    CHECK(HasToken(l1, s1, "#include", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(l1, s1, "<vector>", SyntaxTokenKind::kString));

    const std::string_view l2 =
        "constexpr uint64_t mask = 0xFF'00u + compute(val); // ok";
    const auto s2 = TokenizeSyntaxLine(l2, SyntaxLanguage::kCpp, st);
    VerifyPartition(l2, s2);
    CHECK(HasToken(l2, s2, "constexpr", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(l2, s2, "uint64_t", SyntaxTokenKind::kType));
    CHECK(HasToken(l2, s2, "mask", SyntaxTokenKind::kVariable));
    CHECK(HasToken(l2, s2, "=", SyntaxTokenKind::kOperator));
    CHECK(HasToken(l2, s2, "0xFF'00u", SyntaxTokenKind::kNumber));
    CHECK(HasToken(l2, s2, "compute", SyntaxTokenKind::kFunction));
    CHECK(HasToken(l2, s2, ";", SyntaxTokenKind::kPunctuation));
    CHECK(HasToken(l2, s2, "// ok", SyntaxTokenKind::kComment));

    // Multi-line block comment across 3 lines.
    const std::string_view b1 = "int a = 1; /* start";
    const std::string_view b2 = "   still comment int x = 2;";
    const std::string_view b3 = "end */ return a;";
    const auto sb1 = TokenizeSyntaxLine(b1, SyntaxLanguage::kCpp, st);
    CHECK(st.mode == SyntaxLineState::Mode::kBlockComment);
    CHECK(HasToken(b1, sb1, "/* start", SyntaxTokenKind::kComment));
    const auto sb2 = TokenizeSyntaxLine(b2, SyntaxLanguage::kCpp, st);
    CHECK(st.mode == SyntaxLineState::Mode::kBlockComment);
    REQUIRE(sb2.size() == 1U);
    CHECK(sb2[0].kind == SyntaxTokenKind::kComment);
    const auto sb3 = TokenizeSyntaxLine(b3, SyntaxLanguage::kCpp, st);
    CHECK(st.mode == SyntaxLineState::Mode::kNormal);
    CHECK(HasToken(b3, sb3, "end */", SyntaxTokenKind::kComment));
    CHECK(HasToken(b3, sb3, "return", SyntaxTokenKind::kKeyword));
  }

  SUBCASE("Rust attributes, macros, lifetimes, nested comments, raw strings") {
    SyntaxLineState st{};
    const std::string_view l1 = "#[derive(Debug)]";
    const auto s1 = TokenizeSyntaxLine(l1, SyntaxLanguage::kRust, st);
    VerifyPartition(l1, s1);
    CHECK(HasToken(l1, s1, "#", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(l1, s1, "Debug", SyntaxTokenKind::kType));

    const std::string_view l2 = "fn f<'a>(x: &'a str) { println!(\"hi\"); }";
    const auto s2 = TokenizeSyntaxLine(l2, SyntaxLanguage::kRust, st);
    VerifyPartition(l2, s2);
    CHECK(HasToken(l2, s2, "fn", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(l2, s2, "'a", SyntaxTokenKind::kType));
    CHECK(HasToken(l2, s2, "str", SyntaxTokenKind::kType));
    CHECK(HasToken(l2, s2, "println!", SyntaxTokenKind::kFunction));

    // Nested block comments.
    (void)TokenizeSyntaxLine("/* outer /* inner", SyntaxLanguage::kRust, st);
    CHECK(st.mode == SyntaxLineState::Mode::kBlockComment);
    CHECK(st.depth == 2U);
    (void)TokenizeSyntaxLine("*/ still outer", SyntaxLanguage::kRust, st);
    CHECK(st.mode == SyntaxLineState::Mode::kBlockComment);
    CHECK(st.depth == 1U);
    (void)TokenizeSyntaxLine("done */ let ok = true;", SyntaxLanguage::kRust,
                             st);
    CHECK(st.mode == SyntaxLineState::Mode::kNormal);

    // Raw string across lines.
    (void)TokenizeSyntaxLine("let s = r#\"line1", SyntaxLanguage::kRust, st);
    CHECK(st.mode == SyntaxLineState::Mode::kRustRawString);
    const std::string_view r2 = "line2\"#; let n = 0b1010;";
    const auto sr2 = TokenizeSyntaxLine(r2, SyntaxLanguage::kRust, st);
    CHECK(st.mode == SyntaxLineState::Mode::kNormal);
    CHECK(HasToken(r2, sr2, "line2\"#", SyntaxTokenKind::kString));
    CHECK(HasToken(r2, sr2, "0b1010", SyntaxTokenKind::kNumber));
  }

  SUBCASE("Python decorators, triple-quoted strings, comments") {
    SyntaxLineState st{};
    const std::string_view l1 = "@dataclass";
    const auto s1 = TokenizeSyntaxLine(l1, SyntaxLanguage::kPython, st);
    VerifyPartition(l1, s1);
    CHECK(HasToken(l1, s1, "@dataclass", SyntaxTokenKind::kFunction));

    const std::string_view l2 = "def greet(name: str) -> None: # comment";
    const auto s2 = TokenizeSyntaxLine(l2, SyntaxLanguage::kPython, st);
    VerifyPartition(l2, s2);
    CHECK(HasToken(l2, s2, "def", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(l2, s2, "greet", SyntaxTokenKind::kFunction));
    CHECK(HasToken(l2, s2, "str", SyntaxTokenKind::kType));
    CHECK(HasToken(l2, s2, "None", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(l2, s2, "# comment", SyntaxTokenKind::kComment));

    const std::string_view d1 = "doc = \"\"\"first line";
    const std::string_view d2 = "def not_a_keyword():";
    const std::string_view d3 = "end\"\"\"";
    (void)TokenizeSyntaxLine(d1, SyntaxLanguage::kPython, st);
    CHECK(st.mode == SyntaxLineState::Mode::kTripleDoubleString);
    const auto sd2 = TokenizeSyntaxLine(d2, SyntaxLanguage::kPython, st);
    REQUIRE(sd2.size() == 1U);
    CHECK(sd2[0].kind == SyntaxTokenKind::kString);
    (void)TokenizeSyntaxLine(d3, SyntaxLanguage::kPython, st);
    CHECK(st.mode == SyntaxLineState::Mode::kNormal);
  }

  SUBCASE("TypeScript template strings, Go raw strings, Shell, SQL") {
    SyntaxLineState ts_st{};
    const std::string_view t1 = "const msg: string = `hello";
    const auto st1 = TokenizeSyntaxLine(t1, SyntaxLanguage::kTypeScript, ts_st);
    VerifyPartition(t1, st1);
    CHECK(ts_st.mode == SyntaxLineState::Mode::kTemplateString);
    CHECK(HasToken(t1, st1, "const", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(t1, st1, "string", SyntaxTokenKind::kType));
    const std::string_view t2 = "world`; return msg;";
    const auto st2 = TokenizeSyntaxLine(t2, SyntaxLanguage::kTypeScript, ts_st);
    CHECK(ts_st.mode == SyntaxLineState::Mode::kNormal);
    CHECK(HasToken(t2, st2, "world`", SyntaxTokenKind::kString));
    CHECK(HasToken(t2, st2, "return", SyntaxTokenKind::kKeyword));

    SyntaxLineState go_st{};
    const std::string_view g1 = "func main() { s := `raw";
    (void)TokenizeSyntaxLine(g1, SyntaxLanguage::kGo, go_st);
    CHECK(go_st.mode == SyntaxLineState::Mode::kRawBacktickString);
    (void)TokenizeSyntaxLine("line` }", SyntaxLanguage::kGo, go_st);
    CHECK(go_st.mode == SyntaxLineState::Mode::kNormal);

    SyntaxLineState sh_st{};
    const std::string_view sh =
        "export PATH=\"$HOME/bin\" && echo ${PATH} # ok";
    const auto ssh = TokenizeSyntaxLine(sh, SyntaxLanguage::kShell, sh_st);
    VerifyPartition(sh, ssh);
    CHECK(HasToken(sh, ssh, "export", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(sh, ssh, "$HOME", SyntaxTokenKind::kVariable));
    CHECK(HasToken(sh, ssh, "&&", SyntaxTokenKind::kOperator));
    CHECK(HasToken(sh, ssh, "echo", SyntaxTokenKind::kFunction));
    CHECK(HasToken(sh, ssh, "${PATH}", SyntaxTokenKind::kVariable));
    CHECK(HasToken(sh, ssh, "# ok", SyntaxTokenKind::kComment));

    SyntaxLineState sql_st{};
    const std::string_view sql =
        "SELECT count(id) FROM users WHERE age >= 21 -- filter";
    const auto ssql = TokenizeSyntaxLine(sql, SyntaxLanguage::kSql, sql_st);
    VerifyPartition(sql, ssql);
    CHECK(HasToken(sql, ssql, "SELECT", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(sql, ssql, "count", SyntaxTokenKind::kFunction));
    CHECK(HasToken(sql, ssql, "21", SyntaxTokenKind::kNumber));
    CHECK(HasToken(sql, ssql, "-- filter", SyntaxTokenKind::kComment));
  }

  SUBCASE("JSON, YAML, TOML, HTML, CSS, CMake, Makefile, Diff") {
    SyntaxLineState st{};
    const std::string_view j = R"(  "enabled": true, "count": 42)";
    const auto sj = TokenizeSyntaxLine(j, SyntaxLanguage::kJson, st);
    VerifyPartition(j, sj);
    CHECK(HasToken(j, sj, "\"enabled\"", SyntaxTokenKind::kVariable));
    CHECK(HasToken(j, sj, "true", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(j, sj, "42", SyntaxTokenKind::kNumber));

    const std::string_view y = "  timeout: 30 # seconds";
    const auto sy = TokenizeSyntaxLine(y, SyntaxLanguage::kYaml, st);
    VerifyPartition(y, sy);
    CHECK(HasToken(y, sy, "timeout", SyntaxTokenKind::kVariable));
    CHECK(HasToken(y, sy, "30", SyntaxTokenKind::kNumber));
    CHECK(HasToken(y, sy, "# seconds", SyntaxTokenKind::kComment));

    const std::string_view tm1 = "[package]";
    const auto stm1 = TokenizeSyntaxLine(tm1, SyntaxLanguage::kToml, st);
    CHECK(HasToken(tm1, stm1, "package", SyntaxTokenKind::kType));
    const std::string_view tm2 = "name = \"pike\"";
    const auto stm2 = TokenizeSyntaxLine(tm2, SyntaxLanguage::kToml, st);
    CHECK(HasToken(tm2, stm2, "name", SyntaxTokenKind::kVariable));
    CHECK(HasToken(tm2, stm2, "\"pike\"", SyntaxTokenKind::kString));

    // HTML multi-line comment + tag attributes.
    SyntaxLineState hst{};
    const std::string_view h1 = "<div class=\"card\"><!-- multi";
    const auto sh1 = TokenizeSyntaxLine(h1, SyntaxLanguage::kHtml, hst);
    VerifyPartition(h1, sh1);
    CHECK(hst.mode == SyntaxLineState::Mode::kHtmlComment);
    CHECK(HasToken(h1, sh1, "div", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(h1, sh1, "class", SyntaxTokenKind::kVariable));
    CHECK(HasToken(h1, sh1, "\"card\"", SyntaxTokenKind::kString));
    const std::string_view h2 = "end --></div>";
    const auto sh2 = TokenizeSyntaxLine(h2, SyntaxLanguage::kHtml, hst);
    CHECK(hst.mode == SyntaxLineState::Mode::kNormal);
    CHECK(HasToken(h2, sh2, "end -->", SyntaxTokenKind::kComment));

    SyntaxLineState cst{};
    const std::string_view css = "color: #ff8800; width: 100%;";
    const auto scss = TokenizeSyntaxLine(css, SyntaxLanguage::kCss, cst);
    VerifyPartition(css, scss);
    CHECK(HasToken(css, scss, "color", SyntaxTokenKind::kVariable));
    CHECK(HasToken(css, scss, "#ff8800", SyntaxTokenKind::kNumber));
    CHECK(HasToken(css, scss, "100%", SyntaxTokenKind::kNumber));

    SyntaxLineState cmst{};
    const std::string_view cm =
        "target_link_libraries(pike PRIVATE ${DEPS}) # link";
    const auto scm = TokenizeSyntaxLine(cm, SyntaxLanguage::kCMake, cmst);
    VerifyPartition(cm, scm);
    CHECK(
        HasToken(cm, scm, "target_link_libraries", SyntaxTokenKind::kFunction));
    CHECK(HasToken(cm, scm, "PRIVATE", SyntaxTokenKind::kKeyword));
    CHECK(HasToken(cm, scm, "${DEPS}", SyntaxTokenKind::kVariable));
    CHECK(HasToken(cm, scm, "# link", SyntaxTokenKind::kComment));

    SyntaxLineState mkst{};
    const std::string_view mk = "all: $(TARGETS)";
    const auto smk = TokenizeSyntaxLine(mk, SyntaxLanguage::kMakefile, mkst);
    VerifyPartition(mk, smk);
    CHECK(HasToken(mk, smk, "all", SyntaxTokenKind::kFunction));
    CHECK(HasToken(mk, smk, "$(TARGETS)", SyntaxTokenKind::kVariable));

    SyntaxLineState dfst{};
    const auto d_hdr =
        TokenizeSyntaxLine("@@ -1,2 +1,2 @@", SyntaxLanguage::kDiff, dfst);
    const auto d_rem =
        TokenizeSyntaxLine("-old line", SyntaxLanguage::kDiff, dfst);
    const auto d_add =
        TokenizeSyntaxLine("+new line", SyntaxLanguage::kDiff, dfst);
    REQUIRE(d_hdr.size() == 1U);
    CHECK(d_hdr[0].kind == SyntaxTokenKind::kDiffHeader);
    REQUIRE(d_rem.size() == 1U);
    CHECK(d_rem[0].kind == SyntaxTokenKind::kDiffRemoved);
    REQUIRE(d_add.size() == 1U);
    CHECK(d_add[0].kind == SyntaxTokenKind::kDiffAdded);
  }
}
