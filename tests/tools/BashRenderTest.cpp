#include "BashKernelTypes.hpp"
#include "BashRender.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <csignal>
#include <string>

namespace {

using pike::tools::ToolCallRequest;
using pike::tools::ToolErrorPresentation;
using pike::tools::ToolOutcome;
using pike::tools::bash_kernel::Aborted;
using pike::tools::bash_kernel::BashOutcome;
using pike::tools::bash_kernel::BashOutputSummary;
using pike::tools::bash_kernel::BudgetUsage;
using pike::tools::bash_kernel::Detached;
using pike::tools::bash_kernel::Exited;
using pike::tools::bash_kernel::OrphanedPipe;
using pike::tools::bash_kernel::RenderBashToolOutcome;
using pike::tools::bash_kernel::Signaled;
using pike::tools::bash_kernel::SignalName;
using pike::tools::bash_kernel::SpawnFailed;
using pike::tools::bash_kernel::TimedOut;

glz::generic_u64 ParseDetailsObject(const ToolOutcome& outcome) {
  REQUIRE(outcome.structured_json.has_value());
  glz::generic_u64 doc{};
  REQUIRE(!glz::read_json(doc, *outcome.structured_json));
  REQUIRE(doc.is_object());
  CHECK_FALSE(doc.contains("output"));
  return doc;
}

}  // namespace

TEST_CASE(
    "BashRender: exit 0 renders zero-noise output and body-free details") {
  const ToolCallRequest req{
      .id = "c1", .name = "bash", .arguments = R"({"command":"echo hello"})"};

  SUBCASE("non-empty output omits legacy exit_code=0 prefix") {
    const BashOutcome outcome{
        .stop = Exited{.exit_code = 0},
        .wall_time_ms = 42U,
        .foreground_timeout_ms = 120'000U,
        .output =
            BashOutputSummary{
                .body = "hello\n",
                .total_bytes = 6U,
                .total_lines = 1U,
                .budget_used =
                    BudgetUsage{.lines = 1U, .chars = 6U, .est_tokens = 2U},
            },
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == true);
    CHECK(tool.content == "hello\n");
    CHECK(tool.content.find("exit_code=") == std::string::npos);

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 0);
    CHECK(det["wall_time_ms"].as<std::uint64_t>() == 42U);
    CHECK(det["total_bytes"].as<std::uint64_t>() == 6U);
    CHECK(det["total_lines"].as<std::uint64_t>() == 1U);
    CHECK(det["truncated"].get_boolean() == false);
  }

  SUBCASE("empty output renders (no output)") {
    const BashOutcome outcome{
        .stop = Exited{.exit_code = 0},
        .wall_time_ms = 5U,
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == true);
    CHECK(tool.content == "(no output)");

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 0);
  }

  SUBCASE("timeout clamp appends notice and records requested_timeout_ms") {
    const BashOutcome outcome{
        .stop = Exited{.exit_code = 0},
        .wall_time_ms = 10U,
        .foreground_timeout_ms = 1'800'000U,
        .requested_timeout_ms = 3'600'000U,
        .timeout_clamped = true,
        .output = BashOutputSummary{.body = "done\n", .total_bytes = 5U},
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == true);
    CHECK(tool.content == "done\n[timeout clamped: 3600s \xE2\x86\x92 1800s]");

    const auto det = ParseDetailsObject(tool);
    CHECK(det["foreground_timeout_ms"].as<std::uint64_t>() == 1'800'000U);
    CHECK(det["requested_timeout_ms"].as<std::uint64_t>() == 3'600'000U);
  }

  SUBCASE("spill_error preserves success, inline body, notice, and details") {
    const BashOutcome outcome{
        .stop = Exited{.exit_code = 0},
        .wall_time_ms = 25U,
        .output =
            BashOutputSummary{
                .body = "head\n[... omitted ...]\ntail\n",
                .truncated = true,
                .total_bytes = 1200U,
                .total_lines = 20U,
                .spill_error =
                    std::string{"failed to open spill file: No space left"},
                .truncation_note =
                    "[Output truncated: showing 2 of 20 lines (1.2K).]",
            },
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == true);
    CHECK_FALSE(tool.spilled_output_path.has_value());
    CHECK(tool.content.find("head\n") == 0U);
    CHECK(tool.content.find("tail\n") != std::string::npos);
    CHECK(tool.content.find(
              "[Note: full output could not be saved: failed to open spill "
              "file: No space left]") != std::string::npos);

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 0);
    CHECK(det["truncated"].get_boolean() == true);
    CHECK(det["spill_error"].get_string() ==
          "failed to open spill file: No space left");
  }
}

TEST_CASE(
    "BashRender: failures use kToolRenderedBody with bottom-anchored status") {
  const ToolCallRequest req{
      .id = "c2", .name = "bash", .arguments = R"({"command":"false"})"};

  SUBCASE("non-zero exit") {
    const BashOutcome outcome{
        .stop = Exited{.exit_code = 2},
        .wall_time_ms = 12U,
        .output = BashOutputSummary{.body = "boom\n", .total_bytes = 5U},
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == false);
    CHECK(tool.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(tool.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(tool.content == "boom\nCommand exited with code 2");

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 2);
  }

  SUBCASE("signaled termination") {
    const BashOutcome outcome{
        .stop = Signaled{.signal = SIGKILL, .signal_name = "SIGKILL"},
        .wall_time_ms = 50U,
        .output = BashOutputSummary{.body = "partial\n", .total_bytes = 8U},
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == false);
    CHECK(tool.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(tool.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(tool.content ==
          "partial\nCommand terminated by signal SIGKILL (137)");

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "signaled");
    CHECK(det["signal"].as<std::int64_t>() == SIGKILL);
    CHECK(det["signal_name"].get_string() == "SIGKILL");
  }

  SUBCASE("timed out") {
    const BashOutcome outcome{
        .stop = TimedOut{.timeout_ms = 120'000U},
        .wall_time_ms = 120'005U,
        .foreground_timeout_ms = 120'000U,
        .output =
            BashOutputSummary{.body = "still working\n", .total_bytes = 14U},
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == false);
    CHECK(tool.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(tool.error.code == pike::ErrorCode::kTimeout);
    CHECK(tool.content == "still working\nCommand timed out after 120s");

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "timed_out");
    CHECK(det["foreground_timeout_ms"].as<std::uint64_t>() == 120'000U);
  }

  SUBCASE("aborted") {
    const BashOutcome outcome{
        .stop = Aborted{.still_stopping = true},
        .wall_time_ms = 500U,
        .output = BashOutputSummary{.body = "halfway\n", .total_bytes = 8U},
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, outcome);
    CHECK(tool.success == false);
    CHECK(tool.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(tool.error.code == pike::ErrorCode::kCancelled);
    CHECK(tool.content == "halfway\nCommand aborted");

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "aborted");
  }

  SUBCASE("orphaned pipe exit 0 vs non-zero") {
    const BashOutcome ok_orphan{
        .stop = OrphanedPipe{.shell_exit_code = 0},
        .output = BashOutputSummary{.body = "ok\n", .total_bytes = 3U},
    };
    const ToolOutcome t_ok = RenderBashToolOutcome(req, ok_orphan);
    CHECK(t_ok.success == true);
    CHECK(t_ok.content ==
          "ok\n[Note: shell exited with code 0, but background child processes "
          "kept stdout/stderr open and were terminated]");
    const auto det_ok = ParseDetailsObject(t_ok);
    CHECK(det_ok["execution_stop"].get_string() == "orphaned_pipe");
    CHECK(det_ok["exit_code"].as<std::int64_t>() == 0);
    CHECK(det_ok["orphaned_processes_killed"].get_boolean() == true);

    const BashOutcome fail_orphan{
        .stop = OrphanedPipe{.shell_exit_code = 1},
        .output = BashOutputSummary{.body = "fail\n", .total_bytes = 5U},
    };
    const ToolOutcome t_fail = RenderBashToolOutcome(req, fail_orphan);
    CHECK(t_fail.success == false);
    CHECK(t_fail.error_presentation ==
          ToolErrorPresentation::kToolRenderedBody);
    CHECK(t_fail.content ==
          "fail\n[Note: shell exited with code 1, but background child "
          "processes kept stdout/stderr open and were terminated]\n"
          "Command exited with code 1");
  }

  SUBCASE("detached background job") {
    const BashOutcome detached{
        .stop = Detached{.job_id = "bg_1", .auto_backgrounded = true},
        .wall_time_ms = 120'000U,
        .foreground_timeout_ms = 120'000U,
        .output =
            BashOutputSummary{
                .body = "building...\n",
                .total_bytes = 12U,
                .spill_path = "/artifacts/sess/c2.log",
            },
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, detached);
    CHECK(tool.success == true);
    CHECK(tool.content.find("building...\n") == 0U);
    CHECK(tool.content.find("Detached as background job bg_1 after 120s") !=
          std::string::npos);
    CHECK(tool.content.find("/artifacts/sess/c2.log") != std::string::npos);
    CHECK(tool.content.find("do not poll") != std::string::npos);

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "detached");
    CHECK(det["job_id"].get_string() == "bg_1");
    CHECK(det["spill_path"].get_string() == "/artifacts/sess/c2.log");
  }

  SUBCASE("spawn failed uses kFrameworkPrefix with body-free details") {
    const BashOutcome failed{
        .stop = SpawnFailed{.err_no = 2, .detail = "exec failed: ENOENT"},
        .wall_time_ms = 1U,
    };
    const ToolOutcome tool = RenderBashToolOutcome(req, failed);
    CHECK(tool.success == false);
    CHECK(tool.error_presentation == ToolErrorPresentation::kFrameworkPrefix);
    CHECK(tool.error.code == pike::ErrorCode::kIoError);
    CHECK(tool.error.sys_or_http_code == 2);

    const auto det = ParseDetailsObject(tool);
    CHECK(det["execution_stop"].get_string() == "spawn_failed");
  }

  SUBCASE("SignalName maps common POSIX signals") {
    CHECK(SignalName(SIGKILL) == "SIGKILL");
    CHECK(SignalName(SIGTERM) == "SIGTERM");
    CHECK(SignalName(SIGINT) == "SIGINT");
    CHECK(SignalName(99) == "SIG99");
  }
}
