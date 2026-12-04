#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <csignal>
#include <optional>
#include <string>
#include <string_view>

namespace {

using pike::ErrorCode;
using pike::test::CheckContainsAll;
using pike::test::CreateDirectories;
using pike::test::MakeReadArgs;
using pike::test::ParseBashDetails;
using pike::test::RequireField;
using pike::test::ToolHarness;
using pike::test::ToolParameters;
using pike::tools::ToolErrorPresentation;

}  // namespace

TEST_CASE(
    "BashIntegration advertises supported arguments and validates requests") {
  SUBCASE("background_tasks_enabled gates the background schema field") {
    for (const bool bg_enabled : {false, true}) {
      CAPTURE(bg_enabled);
      ToolHarness h{{.bash = {.background_tasks_enabled = bg_enabled}}};
      const auto schema = ToolParameters(h.pipeline, "bash");
      REQUIRE(schema.IsObject());
      const auto& props = RequireField(schema, "properties");
      CHECK(props.Contains("command"));
      CHECK(props.Contains("timeout"));
      CHECK(props.Contains("background") == bg_enabled);
      for (std::string_view absent : {"cwd", "description", "name"}) {
        CAPTURE(absent);
        CHECK_FALSE(props.Contains(absent));
      }
      if (!bg_enabled) {
        const auto rejected =
            h.Bash(R"({"command":"echo hi","background":true})", "bg_off");
        CHECK_FALSE(rejected.success);
        CHECK(rejected.error.code == ErrorCode::kToolValidationFailed);
        CHECK(rejected.error_presentation ==
              ToolErrorPresentation::kFrameworkPrefix);
      }
    }
  }

  SUBCASE("empty/whitespace command and non-positive timeout fail pre-spawn") {
    ToolHarness h;
    for (const auto* args :
         {R"({"command":"   \t\n "})", R"({"command":"true","timeout":-5})",
          R"({"command":"true","timeout":0})"}) {
      CAPTURE(args);
      const auto out = h.Bash(args, "invalid_arg");
      CHECK_FALSE(out.success);
      CHECK(out.error.code == ErrorCode::kInvalidArgument);
      CHECK(out.error_presentation == ToolErrorPresentation::kFrameworkPrefix);
    }
  }

  SUBCASE(
      "foreground timeout above 1800s ceiling clamps silently with notice") {
    ToolHarness h;
    const auto clamped =
        h.Bash(R"({"command":"echo ok","timeout":3600})", "clamp_1800");
    REQUIRE(clamped.success);
    CHECK(clamped.content == "ok\n[timeout clamped: 3600s \xE2\x86\x92 1800s]");
    const auto det = ParseBashDetails(clamped);
    CHECK(det.foreground_timeout_ms ==
          std::optional<std::uint64_t>{1'800'000U});
    CHECK(det.requested_timeout_ms == std::optional<std::uint64_t>{3'600'000U});
  }

  SUBCASE(
      "leading workspace cd and dynamic cd $DIR both execute verbatim in "
      "bash -c") {
    ToolHarness h;
    const std::string sub = h.Path("sub");
    CreateDirectories(sub);

    const auto ws_cd = h.Bash("{\"command\":\"cd '" + h.workspace.Path() +
                                  "' && printf 'OLDPWD=%s' \\\"$OLDPWD\\\"\"}",
                              "verbatim_ws_cd");
    REQUIRE(ws_cd.success);
    CHECK(ws_cd.content == "OLDPWD=" + h.workspace.Path());

    const auto dyn_cd = h.Bash(R"({"command":"DIR=sub; cd \"$DIR\" && pwd"})",
                               "verbatim_dyn_cd");
    REQUIRE(dyn_cd.success);
    CHECK(dyn_cd.content == sub + "\n");
  }
}

TEST_CASE("BashIntegration: real bash execution and hardened env") {
  ToolHarness h;

  SUBCASE("executes real bash syntax ([[ ]] and set -o pipefail)") {
    const auto ok = h.Bash(
        R"({"command":"[[ \"pike\" == p* ]] && echo bash-works"})", "b1");
    REQUIRE(ok.success);
    CHECK(ok.content == "bash-works\n");

    const auto pf =
        h.Bash(R"({"command":"set -o pipefail; false | true"})", "b2");
    CHECK_FALSE(pf.success);
    CHECK(pf.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(pf.content == "Command exited with code 1");
  }

  SUBCASE("child observes hardened non-interactive environment variables") {
    const auto out = h.Bash(
        R"({"command":"printf 'PAGER=%s\nGIT_PAGER=%s\nEDITOR=%s\nGIT_TERMINAL_PROMPT=%s\nTERM=%s\nCOLORTERM=%s\nCOLORTERM_SET=%s\nPYTHONUNBUFFERED=%s\nTQDM_DISABLE=%s\nAI_AGENT=%s\n' \"$PAGER\" \"$GIT_PAGER\" \"$EDITOR\" \"$GIT_TERMINAL_PROMPT\" \"$TERM\" \"$COLORTERM\" \"${COLORTERM+yes}\" \"$PYTHONUNBUFFERED\" \"$TQDM_DISABLE\" \"$AI_AGENT\""})",
        "env_check");
    REQUIRE(out.success);
    CheckContainsAll(out.content,
                     {"PAGER=cat\n", "GIT_PAGER=cat\n", "EDITOR=false\n",
                      "GIT_TERMINAL_PROMPT=0\n", "TERM=dumb\n", "COLORTERM=\n",
                      "COLORTERM_SET=yes\n", "PYTHONUNBUFFERED=1\n",
                      "TQDM_DISABLE=1\n", "AI_AGENT=pike\n"});
  }
}

TEST_CASE(
    "BashIntegration: bottom-anchored failures and body-free details_json") {
  ToolHarness h;

  SUBCASE("empty exit 0 returns (no output) and body-free details") {
    const auto out = h.Bash(R"({"command":"true"})", "empty");
    REQUIRE(out.success);
    CHECK(out.content == "(no output)");
    const auto det = ParseBashDetails(out);
    CHECK(det.execution_stop == "exited");
    CHECK(det.exit_code == std::optional<int>{0});
  }

  SUBCASE(
      "non-zero exit, signal, and timeout emit bottom-anchored status and "
      "details") {
    const auto nz = h.Bash(R"({"command":"echo fail-body; exit 7"})", "nz");
    CHECK_FALSE(nz.success);
    CHECK(nz.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(nz.error.code == ErrorCode::kSubprocessFailed);
    CHECK(nz.content == "fail-body\nCommand exited with code 7");
    const auto nz_det = ParseBashDetails(nz);
    CHECK(nz_det.execution_stop == "exited");
    CHECK(nz_det.exit_code == std::optional<int>{7});

    const auto sig =
        h.Bash(R"({"command":"echo before-kill; kill -9 $$"})", "sig");
    CHECK_FALSE(sig.success);
    CHECK(sig.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(sig.error.code == ErrorCode::kSubprocessFailed);
    CheckContainsAll(
        sig.content,
        {"before-kill\n", "Command terminated by signal SIGKILL (137)"});
    const auto sig_det = ParseBashDetails(sig);
    CHECK(sig_det.execution_stop == "signaled");
    CHECK(sig_det.signal == std::optional<int>{SIGKILL});
    CHECK(sig_det.signal_name == std::optional<std::string>{"SIGKILL"});

    const auto to = h.Bash(R"({"command":"sleep 5","timeout":0.1})", "to");
    CHECK_FALSE(to.success);
    CHECK(to.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(to.error.code == ErrorCode::kTimeout);
    CHECK(to.content == "Command timed out after 0.1s");
    CHECK(ParseBashDetails(to).execution_stop == "timed_out");
  }
}

TEST_CASE("BashIntegration lets read reopen output spills by absolute path") {
  pike::test::TempDir parent;
  const std::string ws = parent.Path() + "/ws";
  CreateDirectories(ws);
  ToolHarness h{{.workspace_root = ws,
                 .bash = {.max_output_lines = 4U},
                 .artifacts_dir = "../rel-artifacts",
                 .bash_session_env = {.session_id = "sess-rel-art"}}};
  const pike::tools::ToolBatchContext ctx{
      .bash_session_env =
          pike::tools::BashSessionEnv{.session_id = "sess-rel-art"}};

  const auto bash_out = h.Bash(
      R"({"command":"i=1; while [ $i -le 20 ]; do echo \"rel-line-$i\"; i=$((i+1)); done"})",
      "spill_rel", ctx);
  REQUIRE(bash_out.success);
  REQUIRE(bash_out.spilled_output_path.has_value());
  CHECK(bash_out.spilled_output_path->starts_with('/'));

  const auto read_out =
      h.Read(MakeReadArgs(*bash_out.spilled_output_path, 1, 20),
             "read_rel_spill", ctx);
  CHECK(read_out.success);
  CHECK(read_out.content.find("rel-line-10") != std::string::npos);
}
