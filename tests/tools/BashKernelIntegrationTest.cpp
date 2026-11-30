#include "ToolsTestHelpers.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace {

using pike::test::ExecuteBatchSync;
using pike::tools::ToolCallRequest;
using pike::tools::ToolErrorPresentation;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

class TempDir {
 public:
  TempDir() {
    std::string tmpl = "/tmp/pike-bash-int-XXXXXX";
    char* created = ::mkdtemp(tmpl.data());
    REQUIRE(created != nullptr);
    path_ = created;
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_{};
};

ToolOutcome RunBash(pike::EventLoop& loop, ToolPipeline& pipeline,
                    std::string id, std::string args_json) {
  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = std::move(id), .name = "bash", .arguments = std::move(args_json)}};
  const std::vector<ToolOutcome> outcomes =
      ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1U);
  return outcomes[0];
}

glz::generic_u64 ParseJson(std::string_view text) {
  glz::generic_u64 doc{};
  REQUIRE(!glz::read_json(doc, text));
  REQUIRE(doc.is_object());
  return doc;
}

}  // namespace

TEST_CASE("BashIntegration: 3-field BashWire schema gating and validation") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("background_tasks_enabled=false omits background and rejects it") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    std::string bash_schema;
    for (const auto& s : pipeline.ToolSchemas()) {
      if (s.name == "bash") {
        bash_schema = s.parameters_json;
      }
    }
    REQUIRE(!bash_schema.empty());
    const auto schema = ParseJson(bash_schema);
    const auto& props = schema["properties"];
    CHECK(props.contains("command"));
    CHECK(props.contains("timeout"));
    CHECK_FALSE(props.contains("background"));
    CHECK_FALSE(props.contains("cwd"));
    CHECK_FALSE(props.contains("description"));
    CHECK_FALSE(props.contains("name"));

    const ToolOutcome rejected = RunBash(
        loop, pipeline, "bg_off", R"({"command":"echo hi","background":true})");
    CHECK(rejected.success == false);
    CHECK(rejected.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(rejected.error_presentation ==
          ToolErrorPresentation::kFrameworkPrefix);
    CHECK(rejected.error.message.find("background") != std::string::npos);
  }

  SUBCASE("background_tasks_enabled=true advertises background field") {
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(), .background_tasks_enabled = true}};
    std::string bash_schema;
    for (const auto& s : pipeline.ToolSchemas()) {
      if (s.name == "bash") {
        bash_schema = s.parameters_json;
      }
    }
    REQUIRE(!bash_schema.empty());
    const auto schema = ParseJson(bash_schema);
    const auto& props = schema["properties"];
    CHECK(props.contains("command"));
    CHECK(props.contains("timeout"));
    CHECK(props.contains("background"));
    CHECK_FALSE(props.contains("cwd"));
    CHECK_FALSE(props.contains("description"));
    CHECK_FALSE(props.contains("name"));
  }

  SUBCASE("empty/whitespace command and non-positive timeout fail pre-spawn") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    const ToolOutcome ws_cmd =
        RunBash(loop, pipeline, "ws", R"({"command":"   \t\n "})");
    CHECK(ws_cmd.success == false);
    CHECK(ws_cmd.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(ws_cmd.error_presentation == ToolErrorPresentation::kFrameworkPrefix);

    const ToolOutcome bad_to =
        RunBash(loop, pipeline, "neg_to", R"({"command":"true","timeout":-5})");
    CHECK(bad_to.success == false);
    CHECK(bad_to.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(bad_to.error_presentation == ToolErrorPresentation::kFrameworkPrefix);
  }

  SUBCASE("foreground timeout above ceiling clamps silently with notice") {
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_max_foreground_timeout = std::chrono::seconds{60}}};
    const ToolOutcome clamped = RunBash(
        loop, pipeline, "clamp", R"({"command":"echo ok","timeout":120})");
    REQUIRE(clamped.success == true);
    CHECK(clamped.content == "ok\n[timeout clamped: 120s \xE2\x86\x92 60s]");
    REQUIRE(clamped.structured_json.has_value());
    const auto det = ParseJson(*clamped.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["foreground_timeout_ms"].as<std::uint64_t>() == 60'000U);
    CHECK(det["requested_timeout_ms"].as<std::uint64_t>() == 120'000U);

    // Default 1800s ceiling clamps >1800s silently with [timeout clamped].
    ToolPipeline default_pipeline{loop, {.workspace_root = workspace.Path()}};
    const ToolOutcome default_clamped =
        RunBash(loop, default_pipeline, "clamp_1800",
                R"({"command":"echo ok","timeout":3600})");
    REQUIRE(default_clamped.success == true);
    CHECK(default_clamped.content ==
          "ok\n[timeout clamped: 3600s \xE2\x86\x92 1800s]");
    REQUIRE(default_clamped.structured_json.has_value());
    const auto default_det = ParseJson(*default_clamped.structured_json);
    CHECK(default_det["foreground_timeout_ms"].as<std::uint64_t>() ==
          1'800'000U);
    CHECK(default_det["requested_timeout_ms"].as<std::uint64_t>() ==
          3'600'000U);
  }

  SUBCASE(
      "leading workspace cd and dynamic cd $DIR both execute verbatim in "
      "bash -c") {
    std::error_code ec;
    const std::string sub = workspace.Path() + "/sub";
    REQUIRE(std::filesystem::create_directories(sub, ec));
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    // If `cd <workspace_root>` were stripped before exec, OLDPWD would be
    // empty; seeing non-empty OLDPWD proves raw_command ran verbatim.
    const ToolOutcome ws_cd =
        RunBash(loop, pipeline, "verbatim_ws_cd",
                "{\"command\":\"cd '" + workspace.Path() +
                    "' && printf 'OLDPWD=%s' \\\"$OLDPWD\\\"\"}");
    REQUIRE(ws_cd.success == true);
    CHECK(ws_cd.content == "OLDPWD=" + workspace.Path());

    const ToolOutcome dyn_cd =
        RunBash(loop, pipeline, "verbatim_dyn_cd",
                R"({"command":"DIR=sub; cd \"$DIR\" && pwd"})");
    REQUIRE(dyn_cd.success == true);
    CHECK(dyn_cd.content == sub + "\n");
  }
}

TEST_CASE(
    "BashIntegration: real bash execution, hardened env, and sh fallback") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("executes real bash syntax ([[ ]] and set -o pipefail)") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    const ToolOutcome ok =
        RunBash(loop, pipeline, "b1",
                R"({"command":"[[ \"pike\" == p* ]] && echo bash-works"})");
    REQUIRE(ok.success == true);
    CHECK(ok.content == "bash-works\n");

    const ToolOutcome pipefail = RunBash(
        loop, pipeline, "b2", R"({"command":"set -o pipefail; false | true"})");
    CHECK(pipefail.success == false);
    CHECK(pipefail.error_presentation ==
          ToolErrorPresentation::kToolRenderedBody);
    CHECK(pipefail.content == "Command exited with code 1");
  }

  SUBCASE("child observes hardened non-interactive environment variables") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    const ToolOutcome out = RunBash(
        loop, pipeline, "env_check",
        R"({"command":"printf 'PAGER=%s\nGIT_PAGER=%s\nEDITOR=%s\nGIT_TERMINAL_PROMPT=%s\nTERM=%s\nCOLORTERM=%s\nCOLORTERM_SET=%s\nPYTHONUNBUFFERED=%s\nTQDM_DISABLE=%s\nAI_AGENT=%s\n' \"$PAGER\" \"$GIT_PAGER\" \"$EDITOR\" \"$GIT_TERMINAL_PROMPT\" \"$TERM\" \"$COLORTERM\" \"${COLORTERM+yes}\" \"$PYTHONUNBUFFERED\" \"$TQDM_DISABLE\" \"$AI_AGENT\""})");
    REQUIRE(out.success == true);
    CHECK(out.content.find("PAGER=cat\n") != std::string::npos);
    CHECK(out.content.find("GIT_PAGER=cat\n") != std::string::npos);
    CHECK(out.content.find("EDITOR=false\n") != std::string::npos);
    CHECK(out.content.find("GIT_TERMINAL_PROMPT=0\n") != std::string::npos);
    CHECK(out.content.find("TERM=dumb\n") != std::string::npos);
    CHECK(out.content.find("COLORTERM=\n") != std::string::npos);
    CHECK(out.content.find("COLORTERM_SET=yes\n") != std::string::npos);
    CHECK(out.content.find("PYTHONUNBUFFERED=1\n") != std::string::npos);
    CHECK(out.content.find("TQDM_DISABLE=1\n") != std::string::npos);
    CHECK(out.content.find("AI_AGENT=pike\n") != std::string::npos);
  }

  SUBCASE("explicit /bin/sh shell override executes cleanly") {
    ToolPipeline pipeline{
        loop, {.workspace_root = workspace.Path(), .bash_shell = "/bin/sh"}};
    const ToolOutcome out =
        RunBash(loop, pipeline, "sh1", R"({"command":"echo via-sh"})");
    REQUIRE(out.success == true);
    CHECK(out.content == "via-sh\n");
  }
}

TEST_CASE(
    "BashIntegration: bottom-anchored failures and body-free details_json") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  SUBCASE("empty exit 0 returns (no output) and body-free details") {
    const ToolOutcome out =
        RunBash(loop, pipeline, "empty", R"({"command":"true"})");
    REQUIRE(out.success == true);
    CHECK(out.content == "(no output)");
    REQUIRE(out.structured_json.has_value());
    const auto det = ParseJson(*out.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 0);
  }

  SUBCASE("non-zero exit uses kToolRenderedBody and body-free details") {
    const ToolOutcome out = RunBash(loop, pipeline, "nz",
                                    R"({"command":"echo fail-body; exit 7"})");
    CHECK(out.success == false);
    CHECK(out.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(out.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(out.content == "fail-body\nCommand exited with code 7");
    REQUIRE(out.structured_json.has_value());
    const auto det = ParseJson(*out.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 7);
  }

  SUBCASE("signal termination emits signal name, 128+sig, and details") {
    const ToolOutcome out = RunBash(
        loop, pipeline, "sig", R"({"command":"echo before-kill; kill -9 $$"})");
    CHECK(out.success == false);
    CHECK(out.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(out.content.find("before-kill\n") != std::string::npos);
    CHECK(out.content.find("Command terminated by signal SIGKILL (137)") !=
          std::string::npos);
    REQUIRE(out.structured_json.has_value());
    const auto det = ParseJson(*out.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["execution_stop"].get_string() == "signaled");
    CHECK(det["signal"].as<std::int64_t>() == SIGKILL);
    CHECK(det["signal_name"].get_string() == "SIGKILL");
  }

  SUBCASE("timeout emits bottom-anchored timeout status and details") {
    const ToolOutcome out =
        RunBash(loop, pipeline, "to", R"({"command":"sleep 5","timeout":0.1})");
    CHECK(out.success == false);
    CHECK(out.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(out.error.code == pike::ErrorCode::kTimeout);
    CHECK(out.content == "Command timed out after 0.1s");
    REQUIRE(out.structured_json.has_value());
    const auto det = ParseJson(*out.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["execution_stop"].get_string() == "timed_out");
  }
}

TEST_CASE(
    "BashIntegration: relative artifacts_dir resolves cleanly for confined "
    "read of spill files") {
  pike::EventLoop loop;
  TempDir parent;
  const std::string workspace = parent.Path() + "/ws";
  std::error_code ec;
  REQUIRE(std::filesystem::create_directories(workspace, ec));

  ToolPipeline pipeline{loop,
                        {
                            .workspace_root = workspace,
                            .bash_max_output_lines = 4U,
                            .artifacts_dir = "../rel-artifacts",
                            .bash_session_env = {.session_id = "sess-rel-art"},
                        }};

  const pike::tools::ToolBatchContext ctx{
      .bash_session_env =
          pike::tools::BashSessionEnv{.session_id = "sess-rel-art"},
      .confined_read_root = workspace,
  };

  const std::vector<ToolCallRequest> bash_calls{ToolCallRequest{
      .id = "spill_rel",
      .name = "bash",
      .arguments =
          R"({"command":"i=1; while [ $i -le 20 ]; do echo \"rel-line-$i\"; i=$((i+1)); done"})",
  }};
  const std::vector<ToolOutcome> bash_out =
      ExecuteBatchSync(loop, pipeline, bash_calls, ctx);
  REQUIRE(bash_out.size() == 1U);
  REQUIRE(bash_out[0].success);
  REQUIRE(bash_out[0].spilled_output_path.has_value());
  const std::string spill_path = *bash_out[0].spilled_output_path;
  CHECK(spill_path.starts_with('/'));

  // Confined read of the spilled file must succeed even though artifacts_dir
  // was configured as a relative path outside workspace_root.
  const std::vector<ToolCallRequest> read_calls{ToolCallRequest{
      .id = "read_rel_spill",
      .name = "read",
      .arguments =
          "{\"path\":\"" + spill_path + "\",\"offset\":1,\"limit\":20}",
  }};
  const std::vector<ToolOutcome> read_out =
      ExecuteBatchSync(loop, pipeline, read_calls, ctx);
  REQUIRE(read_out.size() == 1U);
  CHECK(read_out[0].success);
  CHECK(read_out[0].content.find("rel-line-10") != std::string::npos);
}

TEST_CASE(
    "BashIntegration: injectable ExecutionPolicy seam on ToolPipeline::Config "
    "allows and denies before spawn") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string side_effect_file = workspace.Path() + "/should-not-exist";

  std::vector<pike::tools::BashExecutionPolicyRequest> observed;
  ToolPipeline pipeline{
      loop,
      {
          .workspace_root = workspace.Path(),
          .bash_execution_policy =
              [&observed](const pike::tools::BashExecutionPolicyRequest& req) {
                observed.push_back(req);
                if (req.raw_command.find("blocked_cmd") != std::string::npos) {
                  return pike::tools::BashExecutionPolicyDecision{
                      .allowed = false,
                      .deny_reason = "denied by host execution policy",
                  };
                }
                return pike::tools::BashExecutionPolicyDecision{.allowed =
                                                                    true};
              },
      }};

  const ToolOutcome ok =
      RunBash(loop, pipeline, "pol_ok", R"({"command":"echo policy-allowed"})");
  REQUIRE(ok.success);
  CHECK(ok.content == "policy-allowed\n");
  REQUIRE(observed.size() == 1U);
  CHECK(observed[0].raw_command == "echo policy-allowed");
  CHECK(observed[0].workspace_root == pipeline.WorkspaceRoot());
  CHECK(!observed[0].shell_executable.empty());

  const ToolOutcome denied = RunBash(
      loop, pipeline, "pol_deny",
      "{\"command\":\"touch '" + side_effect_file + "' && blocked_cmd\"}");
  CHECK_FALSE(denied.success);
  CHECK(denied.error.code == pike::ErrorCode::kPermissionDenied);
  CHECK(denied.error_presentation == ToolErrorPresentation::kFrameworkPrefix);
  CHECK(denied.error.message.find("denied by host execution policy") !=
        std::string::npos);
  REQUIRE(observed.size() == 2U);
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(side_effect_file, ec));
}
