#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <csignal>
#include <optional>
#include <string>
#include <string_view>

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

TEST_CASE("BashIntegration: schema, validation, env, stops, and spill read") {
  SUBCASE("background schema gating and pre-spawn validation") {
    for (const bool bg : {false, true}) {
      CAPTURE(bg);
      ToolHarness h{{.bash = {.background_tasks_enabled = bg}}};
      const auto sc = ToolParameters(h.pipeline, "bash");
      REQUIRE(sc.IsObject());
      const auto& p = RequireField(sc, "properties");
      CHECK(p.Contains("command"));
      CHECK(p.Contains("timeout"));
      CHECK(p.Contains("background") == bg);
      for (std::string_view k : {"cwd", "description", "name"}) {
        CAPTURE(k);
        CHECK_FALSE(p.Contains(k));
      }
      if (!bg) {
        CheckBashFail(h.Bash(R"({"command":"echo hi","background":true})"),
                      ErrorCode::kToolValidationFailed, TEP::kFrameworkPrefix);
      }
    }

    ToolHarness h;
    for (const char* bad :
         {R"({"command":"   \t\n "})", R"({"command":"true","timeout":-5})",
          R"({"command":"true","timeout":0})"}) {
      CAPTURE(bad);
      CheckBashFail(h.Bash(bad), ErrorCode::kInvalidArgument,
                    TEP::kFrameworkPrefix);
    }

    const auto cl = h.Bash(R"({"command":"echo ok","timeout":3600})");
    REQUIRE(cl.success);
    CHECK(cl.content == "ok\n[timeout clamped: 3600s \xE2\x86\x92 1800s]");
    const auto cd = ParseBashDetails(cl);
    CHECK(cd.foreground_timeout_ms == std::optional<std::uint64_t>{1'800'000U});
    CHECK(cd.requested_timeout_ms == std::optional<std::uint64_t>{3'600'000U});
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
    CheckContainsAll(
        sig.content,
        {"before-kill\n", "Command terminated by signal SIGKILL (137)"});
    const auto sd = ParseBashDetails(sig);
    CHECK(sd.execution_stop == "signaled");
    CHECK(sd.signal == std::optional<int>{SIGKILL});
    CHECK(sd.signal_name == std::optional<std::string>{"SIGKILL"});

    const auto to = h.Bash(R"({"command":"sleep 5","timeout":0.1})");
    CheckBashFail(to, ErrorCode::kTimeout, TEP::kToolRenderedBody);
    CHECK(to.content == "Command timed out after 0.1s");
    CHECK(ParseBashDetails(to).execution_stop == "timed_out");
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
    CheckHas(ro.content, "7000\xE2\x86\x92row-07000");
  }
}
