#include "ProcTestHelpers.hpp"
#include "TestDsl.hpp"
#include "pike/support/Utf8.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <csignal>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using TEP = ToolErrorPresentation;

void CheckBashFail(const ToolOutcome& out, ErrorCode code, TEP pres) {
  CHECK_FALSE(out.success);
  CHECK(out.error.code == code);
  CHECK(out.error_presentation == pres);
}

}  // namespace

TEST_CASE("Codemode nested Bash discloses an open pipe on signal termination") {
  ToolHarness h{{.bash = {.orphan_pipe_drain = std::chrono::milliseconds{50}}}};
  const auto result = h.CodeJson(R"(
    try {
      await tools.bash({command: "setsid sleep 1 & kill -TERM $$"});
    } catch (error) {
      return {message: String(error.message)};
    }
    return {message: "unexpected success"};
  )");
  const auto message = result.GetString("message").value_or("");
  CheckHas(message, "SIGTERM (15)");
  CheckHas(message, "output may be incomplete");
}

TEST_CASE("BashIntegration reports a lost exit status as unknown") {
  ToolHarness h;
  const ScopedLostChildStatus lost;
  const auto out = h.Bash(R"({"command":"echo partial; sleep 0.05; exit 0"})");
  CHECK_FALSE(out.success);
  CheckContainsAll(out.content, {"partial", "unknown"});
  const auto details = ParseBashDetails(out);
  CHECK(details.execution_stop == "unknown");
  CHECK_FALSE(details.exit_code.has_value());
  CHECK_FALSE(details.signal.has_value());
}

TEST_CASE("BashIntegration: schema, validation, env, stops, and spill read") {
  SUBCASE("Pi-aligned schema, no default timeout, and pre-spawn validation") {
    ToolHarness h;
    CHECK(BashConfig{}.default_timeout.count() == 0);
    const auto sc = ToolParameters(h.pipeline, "bash");
    REQUIRE(sc.IsObject());
    const auto& p = RequireField(sc, "properties");
    CHECK(p.Contains("command"));
    CHECK(p.Contains("timeout"));
    CHECK(RequireField(p, "timeout").GetString("description") ==
          "Timeout in seconds (optional, no default timeout)");
    for (std::string_view k : {"background", "cwd", "description", "name"}) {
      CAPTURE(k);
      CHECK_FALSE(p.Contains(k));
    }
    CheckBashFail(h.Bash(R"({"command":"echo hi","background":true})"),
                  ErrorCode::kToolValidationFailed, TEP::kFrameworkPrefix);

    for (const char* bad :
         {R"({"command":"   \t\n "})", R"({"command":"true","timeout":-5})",
          R"({"command":"true","timeout":0})"}) {
      CAPTURE(bad);
      CheckBashFail(h.Bash(bad), ErrorCode::kInvalidArgument,
                    TEP::kFrameworkPrefix);
    }

    // No default timeout and no foreground yield clamp: explicit timeouts
    // above 1800s run unclamped, and omitted timeouts carry no timeout_ms.
    const auto cl = h.Bash(R"({"command":"echo ok","timeout":3600})");
    REQUIRE(cl.success);
    CHECK(cl.content == "ok\n");
    const auto cd = ParseBashDetails(cl);
    CHECK(cd.timeout_ms == std::optional<std::uint64_t>{3'600'000U});

    const auto unbounded = h.Bash(R"({"command":"echo free"})");
    REQUIRE(unbounded.success);
    CHECK_FALSE(ParseBashDetails(unbounded).timeout_ms.has_value());
  }

  SUBCASE("verbatim cd, real bash syntax, hardened env, and stop modes") {
    ToolHarness h;
    const std::string sub = h.Path("sub");
    CreateDirectories(sub);
    const auto ws_cd = h.Bash("{\"command\":\"cd '" + h.workspace.Path() +
                              "' && printf 'OLDPWD=%s' \\\"$OLDPWD\\\"\"}");
    REQUIRE(ws_cd.success);
    CHECK(ws_cd.content == "OLDPWD=" + h.workspace.Path());

    const auto dyn = h.Bash(R"({"command":"DIR=sub; cd \"$DIR\" && pwd"})");
    REQUIRE(dyn.success);
    CHECK(dyn.content == sub + "\n");

    const auto ok =
        h.Bash(R"({"command":"[[ \"pike\" == p* ]] && echo bash-works"})");
    REQUIRE(ok.success);
    CHECK(ok.content == "bash-works\n");

    const auto pf = h.Bash(R"({"command":"set -o pipefail; false | true"})");
    CHECK_FALSE(pf.success);
    CHECK(pf.error_presentation == TEP::kToolRenderedBody);
    CHECK(pf.content == "Command exited with code 1");

    const auto env = h.Bash(
        R"({"command":"printf 'PAGER=%s\nGIT_PAGER=%s\nEDITOR=%s\nGIT_TERMINAL_PROMPT=%s\nTERM=%s\nCOLORTERM=%s\nCOLORTERM_SET=%s\nPYTHONUNBUFFERED=%s\nTQDM_DISABLE=%s\nAI_AGENT=%s\n' \"$PAGER\" \"$GIT_PAGER\" \"$EDITOR\" \"$GIT_TERMINAL_PROMPT\" \"$TERM\" \"$COLORTERM\" \"${COLORTERM+yes}\" \"$PYTHONUNBUFFERED\" \"$TQDM_DISABLE\" \"$AI_AGENT\""})");
    REQUIRE(env.success);
    CheckContainsAll(env.content,
                     {"PAGER=cat\n", "GIT_PAGER=cat\n", "EDITOR=false\n",
                      "GIT_TERMINAL_PROMPT=0\n", "TERM=dumb\n", "COLORTERM=\n",
                      "COLORTERM_SET=yes\n", "PYTHONUNBUFFERED=1\n",
                      "TQDM_DISABLE=1\n", "AI_AGENT=pike\n"});

    const auto empty = h.Bash(R"({"command":"true"})");
    REQUIRE(empty.success);
    CHECK(empty.content == "(no output)");
    const auto ed = ParseBashDetails(empty);
    CHECK(ed.execution_stop == "exited");
    CHECK(ed.exit_code == std::optional<int>{0});

    const auto nz = h.Bash(R"({"command":"echo fail-body; exit 7"})");
    CheckBashFail(nz, ErrorCode::kSubprocessFailed, TEP::kToolRenderedBody);
    CHECK(nz.content == "fail-body\nCommand exited with code 7");
    const auto nzd = ParseBashDetails(nz);
    CHECK(nzd.execution_stop == "exited");
    CHECK(nzd.exit_code == std::optional<int>{7});

    const auto sig = h.Bash(R"({"command":"echo before-kill; kill -9 $$"})");
    CheckBashFail(sig, ErrorCode::kSubprocessFailed, TEP::kToolRenderedBody);
    CheckContainsAll(sig.content, {"before-kill\n",
                                   "Command terminated by signal SIGKILL (9)"});
    const auto sd = ParseBashDetails(sig);
    CHECK_FALSE(sd.exit_code.has_value());
    CHECK(sd.execution_stop == "signaled");
    CHECK(sd.signal == std::optional<int>{SIGKILL});
    CHECK(sd.signal_name == std::optional<std::string>{"SIGKILL"});
    const auto numeric = ParseBashDetails(h.Bash(R"({"command":"exit 137"})"));
    CHECK(numeric.exit_code == std::optional<int>{137});
    CHECK_FALSE(numeric.signal.has_value());

    const auto to = h.Bash(R"({"command":"sleep 5","timeout":0.1})");
    CheckBashFail(to, ErrorCode::kTimeout, TEP::kToolRenderedBody);
    CHECK(to.content == "Command timed out after 0.1s");
    CHECK(ParseBashDetails(to).execution_stop == "timed_out");
  }

  SUBCASE("timeout spills partial output, orphans drain, dtor reaps child") {
    using namespace std::chrono_literals;
    {
      ToolHarness syn{
          {.bash = {.termination_grace = 100ms, .max_output_lines = 4U}}, true};
      const auto so = syn.Bash(
          R"({"command":"i=1; while [ $i -le 20 ]; do echo \"before-kill-$i\"; i=$((i+1)); done; sleep 30","timeout":0.15})",
          "sync_to");
      CheckBashFail(so, ErrorCode::kTimeout, TEP::kToolRenderedBody);
      CheckContainsAll(so.content, {"before-kill-1\n", "before-kill-20\n",
                                    "Command timed out after 0.15s"});
      const auto sd = ParseBashDetails(so);
      CHECK(sd.execution_stop == "timed_out");
      CHECK(sd.timeout_ms == std::optional<std::uint64_t>{150U});
      CHECK(sd.truncated);
      REQUIRE(so.spilled_output_path.has_value());
      CHECK(sd.spill_path == so.spilled_output_path);
      const auto sp = syn.ReadSpill(*so.spilled_output_path);
      REQUIRE(sp.success);
      CheckHas(sp.content, "before-kill-10\n");
    }
    {
      ToolHarness orph{{.bash = {.orphan_pipe_drain = 150ms}}};
      struct OCase {
        const char* id;
        const char* cmd;
        int code;
      };
      for (const auto& [id, cmd, code] : std::array<OCase, 2>{
               {{"orp_ok", "echo orphan-ok; sleep 60 &", 0},
                {"orp_fail", "echo orphan-fail; sleep 60 & exit 2", 2}}}) {
        CAPTURE(id);
        const auto out =
            orph.Bash(std::string{"{\"command\":\""} + cmd + "\"}", id);
        const auto d = ParseBashDetails(out);
        CHECK(d.execution_stop == "orphaned_pipe");
        CHECK(d.exit_code == std::optional<int>{code});
        CHECK(d.orphaned_processes_killed);
        CheckHas(out.content, "output may be incomplete");
        CHECK(out.success == (code == 0));
      }
    }
    {
      EventLoop loop;
      TempDir ws, art;
      const std::string pf = ws.Path() + "/fg.pid";
      {
        auto p = std::make_unique<ToolPipeline>(
            loop, ToolPipeline::Config{.workspace_root = ws.Path(),
                                       .bash = {.termination_grace = 100ms},
                                       .artifacts_dir = art.Path()});
        (void)p->StartBatch(
            std::vector<ToolCallRequest>{
                {.id = "fg_sleep",
                 .name = "bash",
                 .arguments =
                     "{\"command\":\"echo $$ > '" + pf + "'; sleep 30\"}"}},
            [](auto) {});
        REQUIRE(
            PumpUntil(loop, [&] { return ReadPidFile(pf).has_value(); }, 3s));
      }
      const auto pid = ReadPidFile(pf);
      REQUIRE(pid.has_value());
      CHECK(WaitForPidDead(loop, *pid));
    }
  }

  SUBCASE("read reopens output spills by absolute path") {
    TempDir parent;
    const std::string ws = parent.Path() + "/ws";
    CreateDirectories(ws);
    ToolHarness h{{.workspace_root = ws,
                   .bash = {.max_output_lines = 4U},
                   .artifacts_dir = "../rel-artifacts",
                   .bash_session_env = {.session_id = "sess-rel-art"}}};
    const ToolBatchContext ctx{
        .bash_session_env = BashSessionEnv{.session_id = "sess-rel-art"}};
    const auto bo = h.Bash(
        R"({"command":"i=1; while [ $i -le 20 ]; do echo \"rel-line-$i\"; i=$((i+1)); done"})",
        "spill_rel", ctx);
    REQUIRE(bo.success);
    REQUIRE(bo.spilled_output_path.has_value());
    CHECK(bo.spilled_output_path->starts_with('/'));
    const auto ro = h.Read(MakeReadArgs(*bo.spilled_output_path, 1, 20),
                           "read_rel_spill", ctx);
    CHECK(ro.success);
    CheckHas(ro.content, "rel-line-10");
  }

  SUBCASE("deferred tail compaction preserves exact line count and tail") {
    ToolHarness h;
    const auto bo = h.Bash(
        R"({"command":"awk 'BEGIN{for(i=1;i<=7000;i++) printf \"row-%05d %080d\\n\", i, 0}'"})",
        "deferred_tail_7k");
    REQUIRE(bo.success);
    REQUIRE(bo.spilled_output_path.has_value());
    CheckHas(bo.content, "row-00001");
    CheckHas(bo.content, "row-07000");
    CheckHas(bo.content, "of 7000)");
    const auto ro = h.Read(MakeReadArgs(*bo.spilled_output_path, 7000, 1));
    CHECK(ro.success);
    CheckContainsAll(ro.content,
                     {"row-07000", "[Lines 7000-7000 of 7000 (end of file).]"});
  }

  SUBCASE("spill first-error line anchor points into omitted middle") {
    ToolHarness h{{.bash = {.max_output_lines = 16U}}};
    const auto bo = h.Bash(
        R"({"command":"awk 'BEGIN{for(i=1;i<=60;i++){if(i==25) print \"src/foo.cpp:42: error: undefined reference\"; else print \"ok line \" i}}'"})",
        "err_anchor");
    REQUIRE(bo.success);
    REQUIRE(bo.spilled_output_path.has_value());
    CheckContainsAll(bo.content,
                     {"First error match at line 25", "offset=20, limit=80"});
  }

  SUBCASE("timeout inspects /proc/<pid>/wchan for pipe/interactive wait") {
    ToolHarness h{
        {.bash = {.termination_grace = std::chrono::milliseconds{50}}}};
    const auto bo = h.Bash(
        R"({"command":"mkfifo wait_fifo && cat wait_fifo","timeout":0.25})",
        "wchan_pipe");
    CHECK_FALSE(bo.success);
    CHECK(bo.error.code == ErrorCode::kTimeout);
    CheckContainsAll(
        bo.content,
        {"Command timed out", "waiting for interactive/pipe input", "wchan="});
  }

  SUBCASE("Linux Landlock sandbox restricts writes to workspace allowlist") {
    TempDir outside;
    ToolHarness h{{.bash = {.sandbox = {.enabled = true, .allow_tmp = false}}}};
    const auto ok_in = h.Bash(
        R"({"command":"echo hi > inside.txt && cat inside.txt"})", "sb_in");
    REQUIRE(ok_in.success);
    CheckHas(ok_in.content, "hi");

    const std::string escape_target = outside.Path() + "/escape.txt";
    const auto deny_out =
        h.Bash("{\"command\":\"touch '" + escape_target + "'\"}", "sb_out");
    // On Landlock-enabled Linux kernels, writing outside workspace is denied.
    if (!deny_out.success) {
      CheckHas(deny_out.content, "Permission denied");
      CHECK_FALSE(std::filesystem::exists(escape_target));
    }
  }
}

namespace {

void CheckValidUtf8WithoutReplacement(std::string_view text) {
  std::size_t idx = 0U;
  while (idx < text.size()) {
    char32_t cp = 0U;
    REQUIRE(pike::utf8::DecodeNext(text, idx, cp));
    CHECK(cp != 0xFFFDU);
  }
}

struct ParsedDiagnosticExcerpt {
  std::uint64_t first_line{0};
  std::uint64_t last_line{0};
  std::string payload{};
};

ParsedDiagnosticExcerpt ExtractAndCheckExcerpt(std::string_view content,
                                               std::string_view spill_path) {
  const std::string prefix = "[Diagnostic excerpt from omitted middle, lines ";
  const std::size_t hdr_pos = content.find(prefix);
  REQUIRE(hdr_pos != std::string_view::npos);
  const std::size_t hdr_end = content.find('\n', hdr_pos);
  REQUIRE(hdr_end != std::string_view::npos);
  const std::string_view hdr = content.substr(hdr_pos, hdr_end - hdr_pos);
  const std::string suffix = "]";  // check suffix via spill_path
  CHECK(hdr.ends_with(" of " + std::string{spill_path} + suffix));

  const std::size_t range_start = hdr_pos + prefix.size();
  const std::size_t dash = content.find('-', range_start);
  REQUIRE(dash != std::string_view::npos);
  const std::size_t of_pos = content.find(" of ", dash);
  REQUIRE(of_pos != std::string_view::npos);

  ParsedDiagnosticExcerpt out;
  const auto p1 = std::from_chars(content.data() + range_start,
                                  content.data() + dash, out.first_line);
  REQUIRE(p1.ec == std::errc{});
  const auto p2 = std::from_chars(content.data() + dash + 1U,
                                  content.data() + of_pos, out.last_line);
  REQUIRE(p2.ec == std::errc{});
  CHECK(out.first_line >= 1U);
  CHECK(out.last_line >= out.first_line);

  const std::string_view end_marker = "[... end diagnostic excerpt ...]\n";
  const std::size_t end_pos = content.find(end_marker, hdr_end + 1U);
  REQUIRE(end_pos != std::string_view::npos);
  out.payload =
      std::string{content.substr(hdr_end + 1U, end_pos - (hdr_end + 1U))};
  CHECK(out.payload.size() <= 2048U);
  return out;
}

}  // namespace

TEST_CASE("BashSpill: coding-aware middle diagnostic preservation") {
  SUBCASE("spilled output with no error markers stays unchanged") {
    ToolHarness h{{.bash = {.max_output_lines = 16U}}, true};
    const auto bo = h.Bash(
        R"({"command":"awk 'BEGIN{for(i=1;i<=60;i++) print \"ok line \" i}'"})",
        "spill_clean");
    REQUIRE(bo.success);
    REQUIRE(bo.spilled_output_path.has_value());
    CheckContainsAll(bo.content,
                     {"ok line 1\n", "ok line 60\n", "lines omitted (lines "});
    CheckContainsNone(
        bo.content, {"[Diagnostic excerpt from omitted middle",
                     "[... end diagnostic excerpt ...]", "First error match"});
  }

  SUBCASE(
      "spilled output with buried compiler/test errors includes bounded "
      "excerpt with exact line numbers") {
    ToolHarness h{{.bash = {.max_output_lines = 16U}}, true};
    const auto bo = h.Bash(
        R"({"command":"python3 -c 'print(\"\\n\".join([f\"ok line {i}\" for i in range(1, 45)] + [f\"src/mod_{i}.cpp:{i}: fatal error: undefined reference to sym_{i} \" + \"x\" * 120 for i in range(45, 95)] + [f\"tail line {i}\" for i in range(95, 131)]))'"})",
        "spill_compiler_err");
    REQUIRE(bo.success);
    REQUIRE(bo.spilled_output_path.has_value());

    const auto parsed =
        ExtractAndCheckExcerpt(bo.content, *bo.spilled_output_path);
    CHECK(parsed.first_line <= 45U);
    CHECK(parsed.last_line >= 45U);
    CheckContainsAll(parsed.payload,
                     {"src/mod_45.cpp:45: fatal error: undefined reference to "
                      "sym_45"});

    const auto read_back = h.ReadSpill(
        *bo.spilled_output_path, static_cast<std::int64_t>(parsed.first_line),
        static_cast<std::int64_t>(parsed.last_line - parsed.first_line + 1U));
    REQUIRE(read_back.success);
    CheckContainsAll(read_back.content,
                     {"src/mod_45.cpp:45: fatal error:",
                      "src/mod_" + std::to_string(parsed.last_line) + ".cpp:"});

    const auto py_bo = h.Bash(
        R"({"command":"python3 -c 'for i in range(1, 25): print(f\"step {i}\")\nprint(\"Traceback (most recent call last):\")\nprint(\"  File \\\"app.py\\\", line 7, in run\")\nprint(\"AssertionError: expected 1\")\nfor i in range(28, 65): print(f\"after {i}\")'"})",
        "spill_py_tb");
    REQUIRE(py_bo.success);
    REQUIRE(py_bo.spilled_output_path.has_value());
    const auto py_parsed =
        ExtractAndCheckExcerpt(py_bo.content, *py_bo.spilled_output_path);
    CHECK(py_parsed.first_line <= 25U);
    CHECK(py_parsed.last_line >= 27U);
    CheckContainsAll(py_parsed.payload, {"Traceback (most recent call last):",
                                         "AssertionError: expected 1"});
  }

  SUBCASE("multi-byte UTF-8 near diagnostic cut boundary stays valid UTF-8") {
    ToolHarness h{{.bash = {.max_output_lines = 10U}}, true};
    const auto bo_head_cut = h.Bash(
        R"({"command":"python3 -c 'for i in range(1, 15): print(f\"pre-{i}\")\nprint(\"src/utf8.cpp:15: error: \" + (\"漢🚀\" * 500))\nfor i in range(16, 35): print(f\"post-{i}\")'"})",
        "spill_utf8_end_cut");
    REQUIRE(bo_head_cut.success);
    REQUIRE(bo_head_cut.spilled_output_path.has_value());
    const auto p1 = ExtractAndCheckExcerpt(bo_head_cut.content,
                                           *bo_head_cut.spilled_output_path);
    CHECK(p1.first_line == 15U);
    CHECK(p1.last_line == 15U);
    CheckHas(p1.payload, "src/utf8.cpp:15: error:");
    CheckValidUtf8WithoutReplacement(p1.payload);
    CheckValidUtf8WithoutReplacement(bo_head_cut.content);

    const auto bo_mid_cut = h.Bash(
        R"({"command":"python3 -c 'for i in range(1, 15): print(f\"pre-{i}\")\nprint((\"漢\" * 750) + \" FAILED: boom \" + (\"🚀\" * 400))\nfor i in range(16, 35): print(f\"post-{i}\")'"})",
        "spill_utf8_both_cuts");
    REQUIRE(bo_mid_cut.success);
    REQUIRE(bo_mid_cut.spilled_output_path.has_value());
    const auto p2 = ExtractAndCheckExcerpt(bo_mid_cut.content,
                                           *bo_mid_cut.spilled_output_path);
    CHECK(p2.first_line == 15U);
    CHECK(p2.last_line == 15U);
    CheckHas(p2.payload, "FAILED: boom");
    CheckValidUtf8WithoutReplacement(p2.payload);
    CheckValidUtf8WithoutReplacement(bo_mid_cut.content);
  }

  SUBCASE(
      "three widely separated error anchors in >100 KiB spill are all surfaced "
      "within 2 KiB diagnostic cap") {
    ToolHarness h{{.bash = {.max_output_lines = 40U}}, true};
    const auto bo = h.Bash(
        R"({"command":"python3 -c 'pad = \"x\" * 90\nfor i in range(1, 1501):\n  if i == 300: print(f\"src/a.cpp:10: error: cluster_one_failure {pad}\")\n  elif i == 750: print(f\"tests/b_test.cpp:20: FAILED: cluster_two_failure {pad}\")\n  elif i == 1200: print(f\"src/c.cpp:30: error: cluster_three_failure {pad}\")\n  else: print(f\"log line {i:04d} {pad}\")'"})",
        "spill_3_clusters");
    REQUIRE(bo.success);
    REQUIRE(bo.spilled_output_path.has_value());
    CHECK(bo.raw_byte_size > 100U * 1024U);

    const std::size_t hdr_start =
        bo.content.find("[Diagnostic excerpt from omitted middle, lines ");
    REQUIRE(hdr_start != std::string::npos);
    const std::size_t hdr_end = bo.content.find('\n', hdr_start);
    REQUIRE(hdr_end != std::string::npos);
    const std::size_t end_marker =
        bo.content.find("[... end diagnostic excerpt ...]", hdr_end);
    REQUIRE(end_marker != std::string::npos);
    const std::string_view header =
        std::string_view{bo.content}.substr(hdr_start, hdr_end - hdr_start);
    const std::string_view body = std::string_view{bo.content}.substr(
        hdr_end + 1U, end_marker - (hdr_end + 1U));

    CheckHas(header, "(3 of 3 error lines shown)");
    CheckContainsAll(body, {"cluster_one_failure", "cluster_two_failure",
                            "cluster_three_failure", "-- lines "});
    // Combined diagnostic payload (plus 2 tiny divider lines) stays bounded
    // within the 2 KiB cap + divider overhead.
    CHECK(body.size() <= 2048U + 80U);
  }

  SUBCASE(
      "default direct bash budget spills at 300 lines / 12K chars with "
      "3-cluster error excerpt") {
    ToolHarness h;
    // >300 lines with 3 error clusters triggers default spill + excerpt.
    const auto line_spill = h.Bash(
        R"({"command":"python3 -c 'for i in range(1, 501):\n  if i == 120: print(\"src/m1.cpp:1: error: def_cluster_1\")\n  elif i == 250: print(\"src/m2.cpp:2: FAILED: def_cluster_2\")\n  elif i == 380: print(\"src/m3.cpp:3: error: def_cluster_3\")\n  else: print(f\"ok-line-{i:04d}\")'"})",
        "default_line_spill");
    REQUIRE(line_spill.success);
    REQUIRE(line_spill.spilled_output_path.has_value());
    CHECK(ParseBashDetails(line_spill).truncated);
    CheckContainsAll(line_spill.content,
                     {"[Diagnostic excerpt from omitted middle, lines ",
                      "def_cluster_1", "def_cluster_2", "def_cluster_3"});

    // <300 lines but >12,000 chars also triggers default char spill.
    const auto char_spill = h.Bash(
        R"({"command":"python3 -c 'for i in range(1, 120): print(f\"line-{i:03d}-\" + \"a\" * 150)'"})",
        "default_char_spill");
    REQUIRE(char_spill.success);
    REQUIRE(char_spill.spilled_output_path.has_value());
    CHECK(ParseBashDetails(char_spill).truncated);
    CHECK(char_spill.content.size() < 15'000U);
  }
}
