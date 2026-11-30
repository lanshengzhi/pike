#include <doctest/doctest.h>

#include "TextLayout.hpp"
#include "Theme.hpp"
#include "ToolRenderers.hpp"
#include "TranscriptView.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::session::ConversationRecord;
using pike::session::ReadModelBase;
using pike::session::ReadRecord;
using pike::session::ToolExecutionRecord;
using pike::tui::RenderToolExecutionCard;
using pike::tui::StripAnsi;
using pike::tui::Theme;
using pike::tui::ThemeToken;
using pike::tui::ToolCardInput;
using pike::tui::ToolCardOptions;
using pike::tui::ToolCardState;
using pike::tui::TranscriptRenderOptions;
using pike::tui::TranscriptView;
using pike::tui::VisibleWidth;

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      out.push_back('\n');
    }
    out += lines[i];
  }
  return out;
}

std::string MakeNumberedLines(std::string_view prefix, int count) {
  std::string out;
  for (int i = 1; i <= count; ++i) {
    out += std::string{prefix} + std::to_string(i) + "\n";
  }
  return out;
}

class ScopedHomeEnv {
 public:
  explicit ScopedHomeEnv(const char* value) {
    if (const char* old = std::getenv("HOME"); old != nullptr) {
      had_old_ = true;
      old_value_ = old;
    }
    ::setenv("HOME", value, 1);
  }
  ~ScopedHomeEnv() {
    if (had_old_) {
      ::setenv("HOME", old_value_.c_str(), 1);
    } else {
      ::unsetenv("HOME");
    }
  }
  ScopedHomeEnv(const ScopedHomeEnv&) = delete;
  ScopedHomeEnv& operator=(const ScopedHomeEnv&) = delete;

 private:
  bool had_old_{false};
  std::string old_value_{};
};

}  // namespace

TEST_CASE(
    "ToolRenderers: box geometry, pending/success/error backgrounds, and SGR "
    "preservation") {
  const Theme theme = Theme::Dark(/*true_color=*/true);
  const std::string pending_bg = theme.BgSgr(ThemeToken::kToolPendingBg);
  const std::string success_bg = theme.BgSgr(ThemeToken::kToolSuccessBg);
  const std::string error_bg = theme.BgSgr(ThemeToken::kToolErrorBg);
  REQUIRE(!pending_bg.empty());
  REQUIRE(!success_bg.empty());
  REQUIRE(!error_bg.empty());

  const auto check_box = [&](ToolCardState state,
                             const std::string& expected_bg) {
    const ToolCardInput input{
        .tool_name = "read",
        .arguments_json = R"({"path":"src/main.cpp"})",
        .content = "int main() {}",
        .error_message = state == ToolCardState::kError ? "boom" : "",
        .state = state,
    };
    const std::vector<std::string> lines = RenderToolExecutionCard(
        input, /*width=*/60, theme,
        ToolCardOptions{.expanded = false, .output_pad = 2});
    // Top padding line + header + blank separator + content + bottom padding
    // line.
    REQUIRE(lines.size() >= 4);
    for (const std::string& line : lines) {
      CHECK(VisibleWidth(line) == 60);
      CHECK(line.find(expected_bg) != std::string::npos);
    }
    CHECK(StripAnsi(lines.front()) == std::string(60, ' '));
    CHECK(StripAnsi(lines.back()) == std::string(60, ' '));
    CHECK(StripAnsi(lines[1]).starts_with("  read src/main.cpp"));

    const std::string joined = JoinLines(lines);
    CHECK(joined.find("tool> ") == std::string::npos);
    CHECK(joined.find("[ok]") == std::string::npos);
    CHECK(joined.find("[failed]") == std::string::npos);

    // Inner reset after "read" must restore the tool card background SGR.
    const std::size_t after_title = lines[1].find("src/main.cpp");
    REQUIRE(after_title != std::string::npos);
    CHECK(lines[1].find(expected_bg) < after_title);
  };

  check_box(ToolCardState::kPending, pending_bg);
  check_box(ToolCardState::kSuccess, success_bg);
  check_box(ToolCardState::kError, error_bg);
}

TEST_CASE(
    "ToolRenderers: read renders shortened path, line range, and 10-line "
    "collapse") {
  const Theme theme = Theme::Dark(/*true_color=*/true);
  const std::string accent = theme.FgSgr(ThemeToken::kAccent);
  const std::string warning = theme.FgSgr(ThemeToken::kWarning);
  const std::string err_fg = theme.FgSgr(ThemeToken::kError);

  ScopedHomeEnv home_guard("/tmp/pike-test-home");
  const std::string path = "/tmp/pike-test-home/work/src/app.cpp";

  const std::string read_args =
      "{\"path\":\"" + path + "\",\"offset\":5,\"limit\":10}";
  const std::string read_content = MakeNumberedLines("row-", 15);
  const ToolCardInput input{
      .tool_name = "read",
      .arguments_json = read_args,
      .content = read_content,
      .state = ToolCardState::kSuccess,
  };

  const std::vector<std::string> collapsed = RenderToolExecutionCard(
      input, 80, theme, ToolCardOptions{.expanded = false, .output_pad = 1});
  const std::string c_joined = JoinLines(collapsed);
  const std::string c_plain = StripAnsi(c_joined);
  CHECK(c_plain.find("~/work/src/app.cpp:5-14") != std::string::npos);
  CHECK(c_joined.find(accent) != std::string::npos);
  CHECK(c_joined.find(warning + ":5-14") != std::string::npos);
  CHECK(c_plain.find(" row-1 ") != std::string::npos);
  CHECK(c_plain.find(" row-10 ") != std::string::npos);
  CHECK(c_plain.find("row-11") == std::string::npos);
  CHECK(c_plain.find("... (5 more lines, Ctrl+O to expand)") !=
        std::string::npos);

  const std::string e_plain = StripAnsi(JoinLines(RenderToolExecutionCard(
      input, 80, theme, ToolCardOptions{.expanded = true, .output_pad = 1})));
  CHECK(e_plain.find("row-15") != std::string::npos);
  CHECK(e_plain.find("Ctrl+O to expand") == std::string::npos);

  // Offset-only range formats as :offset (historical persisted sessions).
  const ToolCardInput offset_only{
      .tool_name = "read",
      .arguments_json = R"({"file_path":"README.md","offset":25})",
      .content = "line",
      .state = ToolCardState::kSuccess,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(offset_only, 80, theme)))
            .find("read README.md:25") != std::string::npos);

  // Offset and limit range formats as :offset-end or :offset.
  const ToolCardInput offset_range{
      .tool_name = "read",
      .arguments_json = R"({"path":"src/main.cpp","offset":10,"limit":5})",
      .content = "line",
      .state = ToolCardState::kSuccess,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(offset_range, 80, theme)))
            .find("read src/main.cpp:10-14") != std::string::npos);

  const ToolCardInput offset_single{
      .tool_name = "read",
      .arguments_json = R"({"path":"src/main.cpp","offset":42})",
      .content = "line",
      .state = ToolCardState::kSuccess,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(offset_single, 80, theme)))
            .find("read src/main.cpp:42") != std::string::npos);

  // Negative offset (tail addressing) formats cleanly with and without limit.
  const ToolCardInput neg_only{
      .tool_name = "read",
      .arguments_json = R"({"path":"app.log","offset":-50})",
      .content = "line",
      .state = ToolCardState::kSuccess,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(neg_only, 80, theme)))
            .find("read app.log:-50") != std::string::npos);

  const ToolCardInput neg_range{
      .tool_name = "read",
      .arguments_json = R"({"path":"app.log","offset":-50,"limit":20})",
      .content = "line",
      .state = ToolCardState::kSuccess,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(neg_range, 80, theme)))
            .find("read app.log:-50..-31") != std::string::npos);

  const ToolCardInput neg_clamped{
      .tool_name = "read",
      .arguments_json = R"({"path":"app.log","offset":-10,"limit":50})",
      .content = "line",
      .state = ToolCardState::kSuccess,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(neg_clamped, 80, theme)))
            .find("read app.log:-10..-1") != std::string::npos);

  // Error card renders error text in kError foreground.
  const ToolCardInput err_input{
      .tool_name = "read",
      .arguments_json = R"({"path":"missing.txt"})",
      .content = "cannot open 'missing.txt': No such file",
      .state = ToolCardState::kError,
  };
  const std::string err_joined =
      JoinLines(RenderToolExecutionCard(err_input, 80, theme));
  CHECK(err_joined.find(err_fg) != std::string::npos);
  CHECK(StripAnsi(err_joined).find("cannot open 'missing.txt'") !=
        std::string::npos);
}

TEST_CASE(
    "ToolRenderers: edit renders unified & Pi diffs with word-level "
    "intra-line inverse highlighting") {
  const Theme theme = Theme::Dark(/*true_color=*/true);
  const std::string diff_added = theme.FgSgr(ThemeToken::kToolDiffAdded);
  const std::string diff_removed = theme.FgSgr(ThemeToken::kToolDiffRemoved);
  const std::string diff_ctx = theme.FgSgr(ThemeToken::kToolDiffContext);
  const std::string warning = theme.FgSgr(ThemeToken::kWarning);
  REQUIRE(!diff_added.empty());
  REQUIRE(!diff_removed.empty());
  REQUIRE(!diff_ctx.empty());

  SUBCASE(
      "single-line unified diff preserves indentation and highlights only "
      "changed word") {
    const ToolCardInput input{
        .tool_name = "edit",
        .arguments_json = R"({"path":"src/foo.cpp"})",
        .content =
            "edited src/foo.cpp\n"
            "--- a/src/foo.cpp\n"
            "+++ b/src/foo.cpp\n"
            "@@ -10,3 +10,3 @@\n"
            " int before = 1;\n"
            "-    int x = foo(old_val);\n"
            "+    int x = foo(new_val);\n"
            " return x;\n",
        .state = ToolCardState::kSuccess,
    };
    const std::string joined =
        JoinLines(RenderToolExecutionCard(input, 90, theme));
    const std::string plain = StripAnsi(joined);

    CHECK(plain.find("edit src/foo.cpp:11") != std::string::npos);
    CHECK(joined.find(warning + ":11") != std::string::npos);
    CHECK(joined.find(diff_ctx + " 10 int before = 1;") != std::string::npos);
    CHECK(joined.find(diff_removed +
                      "-11     int x = foo(\x1b[7mold_val\x1b[27m);") !=
          std::string::npos);
    CHECK(joined.find(diff_added +
                      "+11     int x = foo(\x1b[7mnew_val\x1b[27m);") !=
          std::string::npos);
    CHECK(joined.find(diff_ctx + " 12 return x;") != std::string::npos);
  }

  SUBCASE("leading space in added token stays outside inverse span") {
    const ToolCardInput input{
        .tool_name = "edit",
        .arguments_json = R"({"path":"a.txt"})",
        .content =
            "--- a/a.txt\n"
            "+++ b/a.txt\n"
            "@@ -1,1 +1,1 @@\n"
            "-foo\n"
            "+foo bar\n",
        .state = ToolCardState::kSuccess,
    };
    const std::string joined =
        JoinLines(RenderToolExecutionCard(input, 80, theme));
    CHECK(joined.find("+1 foo \x1b[7mbar\x1b[27m") != std::string::npos);
    CHECK(joined.find("\x1b[7m bar\x1b[27m") == std::string::npos);
  }

  SUBCASE(
      "equal-length multi-line block gets word-level diff; mismatched run does "
      "not") {
    const ToolCardInput equal_run{
        .tool_name = "edit",
        .arguments_json = R"({"path":"b.txt"})",
        .content =
            "--- a/b.txt\n"
            "+++ b/b.txt\n"
            "@@ -1,2 +1,2 @@\n"
            "-alpha one\n"
            "-beta two\n"
            "+alpha ONE\n"
            "+beta TWO\n",
        .state = ToolCardState::kSuccess,
    };
    const std::string eq_joined =
        JoinLines(RenderToolExecutionCard(equal_run, 80, theme));
    CHECK(eq_joined.find("-1 alpha \x1b[7mone\x1b[27m") != std::string::npos);
    CHECK(eq_joined.find("-2 beta \x1b[7mtwo\x1b[27m") != std::string::npos);
    CHECK(eq_joined.find("+1 alpha \x1b[7mONE\x1b[27m") != std::string::npos);
    CHECK(eq_joined.find("+2 beta \x1b[7mTWO\x1b[27m") != std::string::npos);

    const ToolCardInput mismatched_run{
        .tool_name = "edit",
        .arguments_json = R"({"path":"b.txt"})",
        .content =
            "--- a/b.txt\n"
            "+++ b/b.txt\n"
            "@@ -1,1 +1,2 @@\n"
            "-alpha one\n"
            "+alpha ONE\n"
            "+gamma three\n",
        .state = ToolCardState::kSuccess,
    };
    const std::string mis_joined =
        JoinLines(RenderToolExecutionCard(mismatched_run, 80, theme));
    CHECK(mis_joined.find("\x1b[7m") == std::string::npos);
    CHECK(mis_joined.find("-1 alpha one") != std::string::npos);
    CHECK(mis_joined.find("+1 alpha ONE") != std::string::npos);
  }

  SUBCASE(
      "multi-hunk right-aligns line numbers, handles UTF-8, and honors Pi "
      "details.diff") {
    const ToolCardInput multi_hunk{
        .tool_name = "edit",
        .arguments_json = R"({"path":"utf8.txt"})",
        .content =
            "--- a/utf8.txt\n"
            "+++ b/utf8.txt\n"
            "@@ -2,2 +2,2 @@\n"
            " keep\n"
            "-hello 世界\n"
            "+hello 日本\n"
            "@@ -50,2 +50,2 @@\n"
            "-tail old\n"
            "+tail new\n"
            " end\n",
        .state = ToolCardState::kSuccess,
    };
    const std::string mh_joined =
        JoinLines(RenderToolExecutionCard(multi_hunk, 90, theme));
    const std::string mh_plain = StripAnsi(mh_joined);
    CHECK(mh_plain.find("  2 keep") != std::string::npos);
    CHECK(mh_plain.find("    ...") != std::string::npos);
    CHECK(mh_plain.find("-50 tail old") != std::string::npos);
    CHECK(mh_joined.find("\x1b[7m世界\x1b[27m") != std::string::npos);
    CHECK(mh_joined.find("\x1b[7m日本\x1b[27m") != std::string::npos);

    const ToolCardInput structured_details{
        .tool_name = "edit",
        .arguments_json = R"({"path":"main.cpp"})",
        .content = "Successfully replaced text in main.cpp.",
        .details_json =
            R"({"diff":" 1 const a = 1;\n-2 const b = 2;\n+2 const b = 3;","first_changed_line":2})",
        .state = ToolCardState::kSuccess,
    };
    const std::string details_joined =
        JoinLines(RenderToolExecutionCard(structured_details, 90, theme));
    CHECK(StripAnsi(details_joined).find("edit main.cpp:2") !=
          std::string::npos);
    CHECK(details_joined.find("-2 const b = \x1b[7m2\x1b[27m;") !=
          std::string::npos);
    CHECK(details_joined.find("+2 const b = \x1b[7m3\x1b[27m;") !=
          std::string::npos);
  }

  SUBCASE("hunks keep deleted -- and added ++ lines instead of ending hunk") {
    const ToolCardInput marker_lines{
        .tool_name = "edit",
        .arguments_json = R"({"path":"query.sql"})",
        .content =
            "--- a/query.sql\n"
            "+++ b/query.sql\n"
            "@@ -1,3 +1,3 @@\n"
            " SELECT 1;\n"
            "--- old comment\n"
            "+-- new comment\n"
            " SELECT 2;\n",
        .state = ToolCardState::kSuccess,
    };
    const std::string sql_joined =
        JoinLines(RenderToolExecutionCard(marker_lines, 90, theme));
    const std::string sql_plain = StripAnsi(sql_joined);
    CHECK(sql_plain.find("-2 -- old comment") != std::string::npos);
    CHECK(sql_plain.find("+2 -- new comment") != std::string::npos);
    CHECK(sql_plain.find(" 3 SELECT 2;") != std::string::npos);
    CHECK(sql_joined.find("\x1b[7mold\x1b[27m") != std::string::npos);
    CHECK(sql_joined.find("\x1b[7mnew\x1b[27m") != std::string::npos);
  }

  SUBCASE("long diff collapses to 15 lines with expand hint") {
    std::string body = "--- a/big.txt\n+++ b/big.txt\n@@ -1,20 +1,20 @@\n";
    for (int i = 1; i <= 20; ++i) {
      body += " ctx-" + std::to_string(i) + "\n";
    }
    const ToolCardInput big{
        .tool_name = "edit",
        .arguments_json = R"({"path":"big.txt"})",
        .content = body,
        .state = ToolCardState::kSuccess,
    };
    const std::string c_plain = StripAnsi(JoinLines(RenderToolExecutionCard(
        big, 80, theme, ToolCardOptions{.expanded = false})));
    CHECK(c_plain.find("15 ctx-15") != std::string::npos);
    CHECK(c_plain.find("16 ctx-16") == std::string::npos);
    CHECK(c_plain.find("... (5 more lines, Ctrl+O to expand)") !=
          std::string::npos);

    const std::string e_plain = StripAnsi(JoinLines(RenderToolExecutionCard(
        big, 80, theme, ToolCardOptions{.expanded = true})));
    CHECK(e_plain.find("20 ctx-20") != std::string::npos);
    CHECK(e_plain.find("Ctrl+O to expand") == std::string::npos);
  }
}

TEST_CASE(
    "ToolRenderers: write previews file content and bash uses visual tail "
    "truncation") {
  const Theme theme = Theme::Dark(/*true_color=*/true);

  std::string write_body;
  for (int i = 1; i <= 14; ++i) {
    write_body += "wline-" + std::to_string(i) + "\\n";
  }
  const std::string write_args =
      "{\"path\":\"out.txt\",\"content\":\"" + write_body + "\"}";
  const ToolCardInput write_in{
      .tool_name = "write",
      .arguments_json = write_args,
      .content = "wrote 140 bytes to out.txt",
      .state = ToolCardState::kSuccess,
  };
  const std::string w_collapsed = StripAnsi(JoinLines(RenderToolExecutionCard(
      write_in, 80, theme, ToolCardOptions{.expanded = false})));
  CHECK(w_collapsed.find("write out.txt") != std::string::npos);
  CHECK(w_collapsed.find("wline-10") != std::string::npos);
  CHECK(w_collapsed.find("wline-11") == std::string::npos);
  CHECK(w_collapsed.find("... (4 more lines, Ctrl+O to expand)") !=
        std::string::npos);

  const std::string w_expanded = StripAnsi(JoinLines(RenderToolExecutionCard(
      write_in, 80, theme, ToolCardOptions{.expanded = true})));
  CHECK(w_expanded.find("wline-14") != std::string::npos);

  // Bash: 1 long line wrapping into 3 visual lines at content_w=58 + 20 short
  // lines -> 3 earlier visual lines hidden!
  std::string bash_body = std::string(130, 'x') + "\n";
  bash_body += MakeNumberedLines("short-", 20);
  const ToolCardInput bash_in{
      .tool_name = "bash",
      .arguments_json = R"({"command":"seq 1 20","timeout":30})",
      .content = bash_body,
      .details_json =
          R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":50,"truncated":false,"binary":false,"lossy":false,"total_bytes":290,"total_lines":21,"spill_elided_bytes":0,"budget_used":{"lines":21,"chars":290,"est_tokens":73}})",
      .state = ToolCardState::kSuccess,
  };
  const std::string b_collapsed = StripAnsi(JoinLines(RenderToolExecutionCard(
      bash_in, /*width=*/60, theme,
      ToolCardOptions{.expanded = false, .output_pad = 1})));
  CHECK(b_collapsed.find("$ seq 1 20 (timeout 30s)") != std::string::npos);
  CHECK(b_collapsed.find("exit_code=") == std::string::npos);
  CHECK(b_collapsed.find("... (3 earlier lines, Ctrl+O to expand)") !=
        std::string::npos);
  CHECK(b_collapsed.find(" short-1 ") != std::string::npos);
  CHECK(b_collapsed.find(" short-20 ") != std::string::npos);

  const std::string b_expanded = StripAnsi(JoinLines(RenderToolExecutionCard(
      bash_in, /*width=*/60, theme,
      ToolCardOptions{.expanded = true, .output_pad = 1})));
  CHECK(b_expanded.find("xxxxxx") != std::string::npos);
  CHECK(b_expanded.find("Ctrl+O to expand") == std::string::npos);

  // Non-zero bash exit renders kToolErrorBg and "(exit 2)" in kError from
  // details_json without duplicating the bottom-anchored status line.
  const ToolCardInput bash_fail{
      .tool_name = "bash",
      .arguments_json = R"({"command":"false"})",
      .content = "boom\nCommand exited with code 2",
      .error_message = "Command exited with code 2",
      .details_json =
          R"({"execution_stop":"exited","exit_code":2,"wall_time_ms":10,"truncated":false,"binary":false,"lossy":false,"total_bytes":5,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":5,"est_tokens":2}})",
      .state = ToolCardState::kError,
  };
  const std::string bf_joined =
      JoinLines(RenderToolExecutionCard(bash_fail, 80, theme));
  const std::string bf_plain = StripAnsi(bf_joined);
  CHECK(bf_joined.find(theme.BgSgr(ThemeToken::kToolErrorBg)) !=
        std::string::npos);
  CHECK(bf_joined.find(theme.FgSgr(ThemeToken::kError) + "(exit 2)") !=
        std::string::npos);
  CHECK(bf_plain.find("boom") != std::string::npos);
  CHECK(bf_plain.find("exit_code=2") == std::string::npos);
  CHECK(bf_plain.find("Error[SubprocessFailed]") == std::string::npos);
}

TEST_CASE(
    "ToolRenderers: grep, find, ls, tool_search, and generic/MCP fallback") {
  const Theme theme = Theme::Dark(/*true_color=*/true);

  const std::string grep_content = MakeNumberedLines("src/file.cpp:", 20);
  const ToolCardInput grep_in{
      .tool_name = "grep",
      .arguments_json =
          R"({"pattern":"TODO","path":"src","glob":"*.cpp","limit":50})",
      .content = grep_content,
      .state = ToolCardState::kSuccess,
  };
  const std::string grep_plain = StripAnsi(JoinLines(RenderToolExecutionCard(
      grep_in, 90, theme, ToolCardOptions{.expanded = false})));
  CHECK(grep_plain.find("grep /TODO/ in src (*.cpp) limit 50") !=
        std::string::npos);
  CHECK(grep_plain.find("... (5 more lines, Ctrl+O to expand)") !=
        std::string::npos);

  const std::string find_content = MakeNumberedLines("include/f", 18);
  const ToolCardInput find_in{
      .tool_name = "find",
      .arguments_json = R"({"pattern":"*.hpp","path":"include","limit":100})",
      .content = find_content,
      .state = ToolCardState::kSuccess,
  };
  const std::string find_plain = StripAnsi(JoinLines(RenderToolExecutionCard(
      find_in, 90, theme, ToolCardOptions{.expanded = false})));
  CHECK(find_plain.find("find *.hpp in include (limit 100)") !=
        std::string::npos);
  CHECK(find_plain.find("... (3 more lines, Ctrl+O to expand)") !=
        std::string::npos);

  const std::string ls_content = MakeNumberedLines("entry-", 17);
  const ToolCardInput ls_in{
      .tool_name = "ls",
      .arguments_json = R"({"limit":20})",
      .content = ls_content,
      .state = ToolCardState::kSuccess,
  };
  const std::string ls_plain = StripAnsi(JoinLines(RenderToolExecutionCard(
      ls_in, 90, theme, ToolCardOptions{.expanded = false})));
  CHECK(ls_plain.find("ls . (limit 20)") != std::string::npos);
  CHECK(ls_plain.find("... (2 more lines, Ctrl+O to expand)") !=
        std::string::npos);

  const ToolCardInput ts_in{
      .tool_name = "tool_search",
      .arguments_json = R"({"query":"github issue","limit":5})",
      .content = "Loaded 1 tool.",
      .state = ToolCardState::kSuccess,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(ts_in, 90, theme)))
            .find("tool_search github issue (limit 5)") != std::string::npos);

  const std::string mcp_args =
      R"({"owner":"acme","repo":"pike","state":"open","z_long_field":")" +
      std::string(110, 'z') + "\"}";
  const std::string mcp_content = MakeNumberedLines("issue-", 12);
  const ToolCardInput mcp_in{
      .tool_name = "mcp__github__list_issues",
      .arguments_json = mcp_args,
      .content = mcp_content,
      .state = ToolCardState::kSuccess,
  };
  const std::string mcp_collapsed = StripAnsi(JoinLines(RenderToolExecutionCard(
      mcp_in, 140, theme, ToolCardOptions{.expanded = false})));
  CHECK(mcp_collapsed.find("mcp__github__list_issues ") != std::string::npos);
  CHECK(mcp_collapsed.find("owner=\"acme\"") != std::string::npos);
  CHECK(mcp_collapsed.find("z_long_field=") != std::string::npos);
  CHECK(mcp_collapsed.find("...") != std::string::npos);
  CHECK(mcp_collapsed.find("... (2 more lines, Ctrl+O to expand)") !=
        std::string::npos);

  const std::string mcp_expanded = StripAnsi(JoinLines(RenderToolExecutionCard(
      mcp_in, 140, theme, ToolCardOptions{.expanded = true})));
  CHECK(mcp_expanded.find("  owner: acme") != std::string::npos);
  CHECK(mcp_expanded.find("issue-12") != std::string::npos);

  // Malformed/partial JSON arguments degrade gracefully without crashing.
  const ToolCardInput bad_json{
      .tool_name = "mcp__custom__tool",
      .arguments_json = "{\"partial\":",
      .content = "ok",
      .state = ToolCardState::kPending,
  };
  CHECK(StripAnsi(JoinLines(RenderToolExecutionCard(bad_json, 80, theme)))
            .find("mcp__custom__tool {\"partial\":") != std::string::npos);
}

TEST_CASE(
    "ToolRenderers: sanitizes untrusted escape sequences and BiDi across all "
    "fields and integrates with TranscriptView") {
  const Theme theme = Theme::Dark(/*true_color=*/true);

  const ToolCardInput untrusted{
      .tool_name = "mcp__\x1b]0;pwn\x07\xE2\x80\xAE",
      .arguments_json =
          R"({"query":"find \u001b[2J\u001b]52;c;ZXZpbA==\u0007\u202eitem"})",
      .content = "safe\x1b[2Jout\xE2\x80\xAEline",
      .error_message = "err\x1b]0;bad\x07msg",
      .state = ToolCardState::kError,
  };
  const std::string joined =
      JoinLines(RenderToolExecutionCard(untrusted, 100, theme));
  CHECK(joined.find("\x1b[2J") == std::string::npos);
  CHECK(joined.find("\x1b]52;") == std::string::npos);
  CHECK(joined.find("\x1b]0;") == std::string::npos);
  CHECK(joined.find("\xE2\x80\xAE") == std::string::npos);
  CHECK(StripAnsi(joined).find("safeout?line") != std::string::npos);

  // Integration through TranscriptView with inline image block below tool card.
  ReadModelBase base;
  base.records.push_back(ReadRecord{
      .id = "t1",
      .record = ConversationRecord{ToolExecutionRecord{
          .tool_call_id = "call_1",
          .tool_name = "read",
          .arguments_json = R"({"path":"dot.png"})",
          .success = true,
          .content = "[image image/png 160x80]",
          .content_blocks = {pike::ai::ImageBlock{.data = "AAAA",
                                                  .mime_type = "image/png"}},
      }},
  });
  base.lineage = {"t1"};

  TranscriptView view;
  TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.caps.images = pike::tui::ImageProtocol::kNone;
  const std::vector<std::string> tv_lines = view.Render(base, 60, theme, opts);
  REQUIRE(tv_lines.size() >= 4);
  CHECK(tv_lines.front().find(theme.BgSgr(ThemeToken::kToolSuccessBg)) !=
        std::string::npos);
  CHECK(StripAnsi(tv_lines[1]).starts_with(" read dot.png"));
  CHECK(tv_lines.back().find("[image image/png") != std::string::npos);
}

TEST_CASE(
    "ToolRenderers: structured details_json on read, bash, and MCP cards "
    "renders without regressions") {
  const Theme theme = Theme::Dark(/*true_color=*/true);

  const ToolCardInput read_base{
      .tool_name = "read",
      .arguments_json = R"({"path":"src/app.cpp","offset":1,"limit":2})",
      .content =
          "File: src/app.cpp (lines 1-2 of 2)\n1\xE2\x86\x92int main() "
          "{}\n2\xE2\x86\x92// end\n",
      .state = ToolCardState::kSuccess,
  };
  ToolCardInput read_with_details = read_base;
  read_with_details.details_json =
      R"({"canonical_path":"/ws/src/app.cpp","file_kind":"regular","file_identity":{"dev":1,"ino":2,"size":24,"mtime_ns":1795846752123456789},"page_hash":"0123456789abcdef","mutated_during_read":false,"page_stop":"end_of_file"})";
  CHECK(RenderToolExecutionCard(read_with_details, 80, theme) ==
        RenderToolExecutionCard(read_base, 80, theme));

  const ToolCardInput bash_base{
      .tool_name = "bash",
      .arguments_json = R"({"command":"echo hi"})",
      .content = "hi\n",
      .state = ToolCardState::kSuccess,
  };
  ToolCardInput bash_with_details = bash_base;
  bash_with_details.details_json =
      R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":100,"truncated":false,"binary":false,"lossy":false,"total_bytes":3,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":3,"est_tokens":1}})";
  const std::string bash_details_plain = StripAnsi(
      JoinLines(RenderToolExecutionCard(bash_with_details, 80, theme)));
  CHECK(bash_details_plain.find("$ echo hi") != std::string::npos);
  CHECK(bash_details_plain.find("(100ms)") != std::string::npos);
  CHECK(bash_details_plain.find("hi") != std::string::npos);
  CHECK(bash_details_plain.find("budget_used") == std::string::npos);
  CHECK(bash_details_plain.find("execution_stop") == std::string::npos);

  const ToolCardInput mcp_base{
      .tool_name = "mcp__demo__lookup",
      .arguments_json = R"({"id":"42"})",
      .content = R"({"status":"ok"})",
      .state = ToolCardState::kSuccess,
  };
  ToolCardInput mcp_with_details = mcp_base;
  mcp_with_details.details_json = R"({"structuredContent":{"status":"ok"}})";
  CHECK(RenderToolExecutionCard(mcp_with_details, 80, theme) ==
        RenderToolExecutionCard(mcp_base, 80, theme));

  // Image read through TranscriptView with populated body-free image_meta.
  ReadModelBase base;
  base.records.push_back(ReadRecord{
      .id = "img_1",
      .record = ConversationRecord{ToolExecutionRecord{
          .tool_call_id = "call_img",
          .tool_name = "read",
          .arguments_json = R"({"path":"dot.png"})",
          .success = true,
          .content =
              "Read image file [image/png]\n[Image dimensions: 2x2 (45 bytes)]",
          .content_blocks = {pike::ai::TextBlock{
                                 .text = "Read image file [image/png]\n[Image "
                                         "dimensions: 2x2 (45 bytes)]"},
                             pike::ai::ImageBlock{.data = "AAAA",
                                                  .mime_type = "image/png"}},
          .details_json =
              R"({"canonical_path":"/ws/dot.png","file_kind":"regular","file_identity":{"dev":1,"ino":3,"size":45,"mtime_ns":1795846752123456789},"mutated_during_read":false,"image_meta":{"mime_type":"image/png","width":2,"height":2,"byte_size":45}})",
      }},
  });
  base.lineage = {"img_1"};
  TranscriptView view;
  TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.caps.images = pike::tui::ImageProtocol::kNone;
  const std::vector<std::string> tv_lines = view.Render(base, 80, theme, opts);
  REQUIRE(tv_lines.size() >= 4);
  CHECK(StripAnsi(tv_lines[1]).starts_with(" read dot.png"));
  CHECK(JoinLines(tv_lines).find("file_identity") == std::string::npos);
  CHECK(tv_lines.back().find("[image image/png") != std::string::npos);
}

TEST_CASE(
    "ToolRenderers: RenderBashCard consumes BashDetailsWire and strips "
    "workspace cd for display") {
  const Theme theme = Theme::Dark(/*true_color=*/true);

  SUBCASE("strips provably-no-op leading workspace cd and cd . on header") {
    const ToolCardInput input{
        .tool_name = "bash",
        .arguments_json = R"({"command":"cd /ws/proj && make test"})",
        .content = "all passed\n",
        .details_json =
            R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":25,"truncated":false,"binary":false,"lossy":false,"total_bytes":11,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":11,"est_tokens":3}})",
        .state = ToolCardState::kSuccess,
    };
    const std::string plain = StripAnsi(JoinLines(RenderToolExecutionCard(
        input, 80, theme,
        ToolCardOptions{.expanded = false,
                        .output_pad = 1,
                        .workspace_root = "/ws/proj"})));
    CHECK(plain.find("$ make test") != std::string::npos);
    CHECK(plain.find("cd /ws/proj") == std::string::npos);
    CHECK(plain.find("all passed") != std::string::npos);

    // Dynamic `cd "$DIR" && make` is NOT provably no-op and stays intact.
    const ToolCardInput dyn_input{
        .tool_name = "bash",
        .arguments_json = R"({"command":"cd \"$DIR\" && make"})",
        .content = "built\n",
        .details_json =
            R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":25,"truncated":false,"binary":false,"lossy":false,"total_bytes":6,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":6,"est_tokens":2}})",
        .state = ToolCardState::kSuccess,
    };
    const std::string dyn_plain = StripAnsi(JoinLines(RenderToolExecutionCard(
        dyn_input, 80, theme,
        ToolCardOptions{.expanded = false,
                        .output_pad = 1,
                        .workspace_root = "/ws/proj"})));
    CHECK(dyn_plain.find("$ cd \"$DIR\" && make") != std::string::npos);
  }

  SUBCASE("renders non-zero exit from details_json without scraping body") {
    const ToolCardInput input{
        .tool_name = "bash",
        .arguments_json = R"({"command":"false"})",
        .content = "boom\nCommand exited with code 2",
        .error_message = "Command exited with code 2",
        .details_json =
            R"({"execution_stop":"exited","exit_code":2,"wall_time_ms":10,"truncated":false,"binary":false,"lossy":false,"total_bytes":5,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":5,"est_tokens":2}})",
        .state = ToolCardState::kError,
    };
    const std::string joined =
        JoinLines(RenderToolExecutionCard(input, 80, theme));
    const std::string plain = StripAnsi(joined);
    CHECK(joined.find(theme.FgSgr(ThemeToken::kError) + "(exit 2)") !=
          std::string::npos);
    CHECK(plain.find("boom") != std::string::npos);
    // Body lines are preserved verbatim without English status-line scraping;
    // the styled error footer comes strictly from typed `BashDetailsWire`.
    CHECK(plain.find("Command exited with code 2") != std::string::npos);
  }

  SUBCASE("renders signal, timeout, aborted, and detached from details_json") {
    const ToolCardInput sig_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"kill -9 $$"})",
        .content = "partial\nCommand terminated by signal SIGKILL (137)",
        .error_message = "Command terminated by signal SIGKILL (137)",
        .details_json =
            R"({"execution_stop":"signaled","signal":9,"signal_name":"SIGKILL","wall_time_ms":15,"truncated":false,"binary":false,"lossy":false,"total_bytes":8,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":8,"est_tokens":2}})",
        .state = ToolCardState::kError,
    };
    const std::string sig_plain =
        StripAnsi(JoinLines(RenderToolExecutionCard(sig_in, 80, theme)));
    CHECK(sig_plain.find("partial") != std::string::npos);
    CHECK(sig_plain.find("(signal SIGKILL, 137)") != std::string::npos);

    const ToolCardInput to_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"sleep 5","timeout":0.1})",
        .content = "Command timed out after 0.1s",
        .error_message = "Command timed out after 0.1s",
        .details_json =
            R"({"execution_stop":"timed_out","foreground_timeout_ms":100,"wall_time_ms":102,"truncated":false,"binary":false,"lossy":false,"total_bytes":0,"total_lines":0,"spill_elided_bytes":0,"budget_used":{"lines":0,"chars":0,"est_tokens":0}})",
        .state = ToolCardState::kError,
    };
    const std::string to_plain =
        StripAnsi(JoinLines(RenderToolExecutionCard(to_in, 80, theme)));
    CHECK(to_plain.find("(timed out after 0.1s)") != std::string::npos);

    const ToolCardInput abort_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"sleep 5"})",
        .content = "halfway\nCommand aborted",
        .error_message = "Command aborted",
        .details_json =
            R"({"execution_stop":"aborted","wall_time_ms":50,"truncated":false,"binary":false,"lossy":false,"total_bytes":8,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":8,"est_tokens":2}})",
        .state = ToolCardState::kError,
    };
    const std::string abort_plain =
        StripAnsi(JoinLines(RenderToolExecutionCard(abort_in, 80, theme)));
    CHECK(abort_plain.find("halfway") != std::string::npos);
    CHECK(abort_plain.find("(aborted)") != std::string::npos);

    const ToolCardInput det_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"cmake --build build"})",
        .content = "compiling...\n[Detached as background job bg_1]",
        .details_json =
            R"({"execution_stop":"detached","job_id":"bg_1","wall_time_ms":120000,"truncated":false,"binary":false,"lossy":false,"total_bytes":13,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":13,"est_tokens":4}})",
        .state = ToolCardState::kSuccess,
    };
    const std::string det_plain =
        StripAnsi(JoinLines(RenderToolExecutionCard(det_in, 80, theme)));
    CHECK(det_plain.find("bg_1") != std::string::npos);
  }

  SUBCASE("does not scrape literal exit_code= text emitted by user command") {
    const ToolCardInput literal_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"echo exit_code=42"})",
        .content = "exit_code=42\n",
        .details_json =
            R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":5,"truncated":false,"binary":false,"lossy":false,"total_bytes":13,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":13,"est_tokens":4}})",
        .state = ToolCardState::kSuccess,
    };
    const std::string lit_plain =
        StripAnsi(JoinLines(RenderToolExecutionCard(literal_in, 80, theme)));
    CHECK(lit_plain.find("exit_code=42") != std::string::npos);
    CHECK(lit_plain.find("(exit 42)") == std::string::npos);
  }

  SUBCASE(
      "renders wall_time_ms, truncated, and spill_path from shared "
      "BashDetailsWire") {
    const ToolCardInput subsec_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"echo fast"})",
        .content = "fast\n",
        .details_json =
            R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":250,"truncated":false,"binary":false,"lossy":false,"total_bytes":5,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":5,"est_tokens":2}})",
        .state = ToolCardState::kSuccess,
    };
    const std::string subsec_plain =
        StripAnsi(JoinLines(RenderToolExecutionCard(subsec_in, 80, theme)));
    CHECK(subsec_plain.find("(250ms)") != std::string::npos);
    CHECK(subsec_plain.find("truncated") == std::string::npos);
    CHECK(subsec_plain.find("log:") == std::string::npos);

    const ToolCardInput trunc_spill_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"ctest"})",
        .content = "line 1\n...\nline 5000\n",
        .details_json =
            R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":1500,"truncated":true,"binary":false,"lossy":false,"total_bytes":120000,"total_lines":5000,"spill_elided_bytes":0,"budget_used":{"lines":2000,"chars":50000,"est_tokens":12500},"spill_path":"/tmp/artifacts/s1/call_1.log"})",
        .state = ToolCardState::kSuccess,
    };
    const std::string trunc_joined =
        JoinLines(RenderToolExecutionCard(trunc_spill_in, 100, theme));
    const std::string trunc_plain = StripAnsi(trunc_joined);
    CHECK(trunc_plain.find("(1.5s)") != std::string::npos);
    CHECK(trunc_plain.find("(truncated; log: /tmp/artifacts/s1/call_1.log)") !=
          std::string::npos);
    CHECK(trunc_joined.find(theme.FgSgr(ThemeToken::kMuted)) !=
          std::string::npos);

    const ToolCardInput detached_spill_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"cmake --build build"})",
        .content = "building...\n",
        .details_json =
            R"({"execution_stop":"detached","job_id":"bg_1","wall_time_ms":120000,"truncated":false,"binary":false,"lossy":false,"total_bytes":12,"total_lines":1,"spill_elided_bytes":0,"budget_used":{"lines":1,"chars":12,"est_tokens":3},"spill_path":"/tmp/artifacts/s1/call_2.log"})",
        .state = ToolCardState::kSuccess,
    };
    const std::string det_plain = StripAnsi(
        JoinLines(RenderToolExecutionCard(detached_spill_in, 100, theme)));
    CHECK(det_plain.find("(bg: bg_1)") != std::string::npos);
    CHECK(det_plain.find("(120s)") != std::string::npos);
    CHECK(det_plain.find("(log: /tmp/artifacts/s1/call_2.log)") !=
          std::string::npos);

    const ToolCardInput trunc_only_in{
        .tool_name = "bash",
        .arguments_json = R"({"command":"yes | head -n 5000"})",
        .content = "y\n",
        .details_json =
            R"({"execution_stop":"exited","exit_code":0,"wall_time_ms":0,"truncated":true,"binary":false,"lossy":false,"total_bytes":10000,"total_lines":5000,"spill_elided_bytes":0,"budget_used":{"lines":2000,"chars":4000,"est_tokens":1000}})",
        .state = ToolCardState::kSuccess,
    };
    const std::string trunc_only_plain =
        StripAnsi(JoinLines(RenderToolExecutionCard(trunc_only_in, 80, theme)));
    CHECK(trunc_only_plain.find("(truncated)") != std::string::npos);
    CHECK(trunc_only_plain.find("0ms") == std::string::npos);
  }
}
