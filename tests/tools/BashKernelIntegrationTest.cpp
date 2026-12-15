#include "TestDsl.hpp"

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
    CheckHas(ro.content, "7000\xE2\x86\x92row-07000");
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
    ToolHarness h{{.bash = {.termination_grace = 50ms}}};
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
