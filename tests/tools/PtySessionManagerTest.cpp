#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"
#include "PtySessionManager.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

std::vector<pike::tools::ToolOutcome> ExecuteBatchSync(
    pike::EventLoop& loop, pike::tools::ToolPipeline& pipeline,
    std::vector<pike::tools::ToolCallRequest> calls) {
  std::vector<pike::tools::ToolOutcome> result;
  const pike::OpId op = pipeline.StartBatch(
      calls, [&](std::vector<pike::tools::ToolOutcome> out) {
        result = std::move(out);
      });
  REQUIRE(loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  return result;
}

struct PtyToolTempDir {
  fs::path path{};
  PtyToolTempDir() {
    std::error_code ec;
    path = fs::temp_directory_path(ec) /
           ("pike_pty_mgr_test_" +
            std::to_string(pike::EventLoop::Now().time_since_epoch().count()));
    (void)fs::create_directories(path, ec);
  }
  ~PtyToolTempDir() {
    std::error_code ec;
    (void)fs::remove_all(path, ec);
  }
  PtyToolTempDir(const PtyToolTempDir&) = delete;
  PtyToolTempDir& operator=(const PtyToolTempDir&) = delete;
  PtyToolTempDir(PtyToolTempDir&&) = delete;
  PtyToolTempDir& operator=(PtyToolTempDir&&) = delete;
};

std::string ReadLogFile(const std::string& p) {
  std::ifstream in{p, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in},
                     std::istreambuf_iterator<char>{}};
}

}  // namespace

TEST_CASE(
    "PtySessionManager: exec_command yield -> write_stdin -> manage_process "
    "and background completion wakeup") {
  pike::EventLoop loop;
  PtyToolTempDir tmp;
  const fs::path ws = tmp.path / "workspace";
  const fs::path artifacts = tmp.path / "artifacts";
  std::error_code ec;
  (void)fs::create_directories(ws, ec);

  std::size_t active_bg_seen = 0;
  std::optional<pike::tools::BackgroundProcessCompletion> bg_completed{};

  pike::tools::ToolPipeline::Config cfg{};
  cfg.workspace_root = ws.string();
  cfg.artifacts_dir = artifacts.string();
  cfg.bash_session_env.session_id = "sess-42";
  cfg.background_process_observer =
      [&](const std::vector<pike::tools::BackgroundProcessInfo>& active,
          const std::optional<pike::tools::BackgroundProcessCompletion>& comp) {
        active_bg_seen = active.size();
        if (comp.has_value()) {
          bg_completed = *comp;
        }
      };

  pike::tools::ToolPipeline pipeline{loop, std::move(cfg)};

  // 1. Spawn interactive shell that yields into background after 60ms.
  const auto exec_outcomes = ExecuteBatchSync(
      loop, pipeline,
      {pike::tools::ToolCallRequest{
          .id = "call_exec_1",
          .name = "exec_command",
          .arguments =
              R"({"cmd":"printf 'READY\\n'; read word; printf 'GOT:%s\\n' \"$word\"; read hold","yield_time_ms":60,"tty":true})",
      }});
  REQUIRE(exec_outcomes.size() == 1);
  CHECK(exec_outcomes[0].success);
  CHECK(exec_outcomes[0].content.find("proc-1") != std::string::npos);
  CHECK(exec_outcomes[0].content.find("running") != std::string::npos);
  CHECK(active_bg_seen == 1);

  // 2. Send interactive stdin via `write_stdin` and receive echoed response.
  const auto stdin_outcomes = ExecuteBatchSync(
      loop, pipeline,
      {pike::tools::ToolCallRequest{
          .id = "call_stdin_1",
          .name = "write_stdin",
          .arguments =
              R"({"session_id":"proc-1","chars":"magic_token\n","yield_time_ms":1000})",
      }});
  REQUIRE(stdin_outcomes.size() == 1);
  CHECK(stdin_outcomes[0].success);
  CHECK(stdin_outcomes[0].content.find("GOT:magic_token") != std::string::npos);

  // 3. Resize and list via `manage_process`, then kill.
  const auto mgmt_outcomes = ExecuteBatchSync(
      loop, pipeline,
      {
          pike::tools::ToolCallRequest{
              .id = "call_list",
              .name = "manage_process",
              .arguments = R"({"action":"list"})",
          },
          pike::tools::ToolCallRequest{
              .id = "call_resize",
              .name = "manage_process",
              .arguments =
                  R"({"action":"resize","session_id":"proc-1","cols":140,"rows":50})",
          },
          pike::tools::ToolCallRequest{
              .id = "call_kill",
              .name = "manage_process",
              .arguments = R"({"action":"kill","session_id":"proc-1"})",
          },
      });
  REQUIRE(mgmt_outcomes.size() == 3);
  CHECK(mgmt_outcomes[0].success);
  CHECK(mgmt_outcomes[0].content.find("proc-1") != std::string::npos);
  CHECK(mgmt_outcomes[1].success);
  CHECK(mgmt_outcomes[2].success);
  CHECK(active_bg_seen == 0);

  // 4. Verify asynchronous background process natural completion triggers
  // observer!
  const auto bg_exec = ExecuteBatchSync(
      loop, pipeline,
      {pike::tools::ToolCallRequest{
          .id = "call_bg_2",
          .name = "exec_command",
          .arguments =
              R"({"cmd":"sleep 0.08; printf 'BG_DONE_OK\\n'","yield_time_ms":10,"tty":false})",
      }});
  REQUIRE(bg_exec.size() == 1);
  CHECK(bg_exec[0].success);
  CHECK(active_bg_seen == 1);

  const pike::OpId wait_op = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{180},
                                [&] { loop.Complete(wait_op); });
  REQUIRE(
      loop.RunUntil(wait_op, loop.Now() + pike::EventLoop::Milliseconds{2000})
          .has_value());
  REQUIRE(bg_completed.has_value());
  CHECK(bg_completed->exit_code == 0);
  CHECK(bg_completed->output_tail.find("BG_DONE_OK") != std::string::npos);
  CHECK(active_bg_seen == 0);
}

TEST_CASE(
    "PtySessionManager: write_stdin AsyncOp completes after its output "
    "callback") {
  pike::EventLoop loop;
  PtyToolTempDir tmp;
  const fs::path ws = tmp.path / "workspace";
  std::error_code ec;
  (void)fs::create_directories(ws, ec);
  REQUIRE(!ec);

  pike::tools::ToolPipeline::Config cfg{};
  cfg.workspace_root = ws.string();
  cfg.artifacts_dir = (tmp.path / "artifacts").string();
  const pike::tools::BashSessionEnv bash_env{.session_id = "op-test"};
  pike::tools::PtySessionManager manager{loop};

  std::optional<pike::tools::ToolOutcome> exec_outcome;
  const pike::AsyncOp exec_op = manager.StartExecCommand(
      {.id = "exec-op", .name = "exec_command"},
      {.cmd = "read word; printf 'GOT:%s\\n' \"$word\"; read hold",
       .yield_time_ms = 0,
       .tty = true},
      ws.string(), cfg, bash_env,
      [&exec_outcome](pike::tools::ToolOutcome outcome) {
        exec_outcome = std::move(outcome);
      });
  CHECK(exec_op.op == 0);
  REQUIRE(exec_outcome.has_value());
  REQUIRE(exec_outcome->success);
  REQUIRE(exec_outcome->content.find("proc-1") != std::string::npos);

  std::optional<pike::tools::ToolOutcome> write_outcome;
  pike::OpId write_op_id = 0;
  bool callback_saw_incomplete = false;
  const pike::AsyncOp write_op = manager.StartWriteStdin(
      {.id = "write-op", .name = "write_stdin"},
      {.session_id = "proc-1", .chars = "magic\n", .yield_time_ms = 5000}, cfg,
      bash_env, [&](pike::tools::ToolOutcome outcome) {
        callback_saw_incomplete =
            write_op_id != 0 && !loop.IsComplete(write_op_id);
        write_outcome = std::move(outcome);
      });
  write_op_id = write_op.op;
  REQUIRE(write_op_id != 0);
  REQUIRE(loop.RunUntil(write_op_id,
                        pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(write_outcome.has_value());
  CHECK(callback_saw_incomplete);
  CHECK(write_outcome->success);
  CHECK(write_outcome->content.find("GOT:magic") != std::string::npos);

  manager.CancelAllBackground();
}

TEST_CASE("ToolPipeline: >16 KiB bash output spillover to artifacts log") {
  pike::EventLoop loop;
  PtyToolTempDir tmp;
  const fs::path ws = tmp.path / "workspace";
  const fs::path artifacts = tmp.path / "artifacts";
  std::error_code ec;
  (void)fs::create_directories(ws, ec);

  pike::tools::ToolPipeline::Config cfg{};
  cfg.workspace_root = ws.string();
  cfg.artifacts_dir = artifacts.string();
  cfg.spillover_threshold_bytes = 16 * 1024;
  cfg.bash_session_env.session_id = "sess-spill";

  pike::tools::ToolPipeline pipeline{loop, std::move(cfg)};

  // >16 KiB bash output spills to <artifacts_dir>/<session_id>/<call_id>.log
  const auto spill_outcomes = ExecuteBatchSync(
      loop, pipeline,
      {pike::tools::ToolCallRequest{
          .id = "call_big_out",
          .name = "bash",
          .arguments =
              R"({"command":"python3 -c 'for i in range(600): print(f\"LINE_{i:04d}_\" + \"x\" * 40)'"})",
      }});
  REQUIRE(spill_outcomes.size() == 1);
  CHECK(spill_outcomes[0].success);
  REQUIRE(spill_outcomes[0].spilled_output_path.has_value());
  CHECK(spill_outcomes[0].raw_byte_size > 16 * 1024);
  CHECK(spill_outcomes[0].content.find("bytes / ") != std::string::npos);
  CHECK(spill_outcomes[0].content.find(
            "lines omitted — full output saved at ") != std::string::npos);
  CHECK(spill_outcomes[0].content.find("LINE_0000_") != std::string::npos);
  CHECK(spill_outcomes[0].content.find("LINE_0599_") != std::string::npos);
  const std::string disk_log =
      ReadLogFile(*spill_outcomes[0].spilled_output_path);
  CHECK(disk_log.size() == spill_outcomes[0].raw_byte_size);
  CHECK(disk_log.find("LINE_0300_") != std::string::npos);
}

TEST_CASE(
    "PtySessionManager: >1.5 MiB cumulative output across write_stdin turns "
    "stays responsive and pending_stdin is bounded") {
  pike::EventLoop loop;
  PtyToolTempDir tmp;
  const fs::path ws = tmp.path / "workspace";
  std::error_code ec;
  (void)fs::create_directories(ws, ec);

  pike::tools::ToolPipeline::Config cfg{};
  cfg.workspace_root = ws.string();
  cfg.max_output_bytes = std::size_t{1} << 20;  // 1 MiB per-turn buffer cap
  cfg.spillover_threshold_bytes = std::size_t{8} << 20;  // keep inline in test

  pike::tools::ToolPipeline pipeline{loop, std::move(cfg)};

  // Spawn a pipe session that reads line commands and emits 450 KiB per turn.
  const auto start_out = ExecuteBatchSync(
      loop, pipeline,
      {pike::tools::ToolCallRequest{
          .id = "start_stream",
          .name = "exec_command",
          .arguments =
              R"({"cmd":"python3 -u -c 'import sys\nprint(\"BOOT_OK\", flush=True)\nfor line in sys.stdin:\n    tag = line.strip()\n    if tag == \"QUIT\":\n        print(\"BYE_OK\", flush=True)\n        break\n    sys.stdout.write(tag + \":\" + (\"A\" * 460800) + \":END_\" + tag + \"\\n\")\n    sys.stdout.flush()\n'","yield_time_ms":80,"tty":false})",
      }});
  REQUIRE(start_out.size() == 1);
  REQUIRE(start_out[0].success);
  CHECK(start_out[0].content.find("proc-1") != std::string::npos);

  // 4 turns * 450 KiB = 1.8 MiB (> 1.5 MiB and > 1 MiB max_output_bytes).
  std::size_t total_received = 0;
  for (int turn = 1; turn <= 4; ++turn) {
    const std::string tag = "TURN_" + std::to_string(turn);
    std::string combined_turn;
    const auto send_out = ExecuteBatchSync(
        loop, pipeline,
        {pike::tools::ToolCallRequest{
            .id = "stdin_" + std::to_string(turn),
            .name = "write_stdin",
            .arguments = R"({"session_id":"proc-1","chars":")" + tag +
                         R"(\n","yield_time_ms":1500})",
        }});
    REQUIRE(send_out.size() == 1);
    REQUIRE(send_out[0].success);
    combined_turn += send_out[0].content;

    // Poll until the end marker arrives in case settle timer fired mid-burst.
    const std::string end_marker = ":END_" + tag;
    for (int poll = 0;
         poll < 10 && combined_turn.find(end_marker) == std::string::npos;
         ++poll) {
      const auto poll_out = ExecuteBatchSync(
          loop, pipeline,
          {pike::tools::ToolCallRequest{
              .id = "poll_" + std::to_string(turn) + "_" + std::to_string(poll),
              .name = "write_stdin",
              .arguments =
                  R"({"session_id":"proc-1","chars":"","yield_time_ms":500})",
          }});
      REQUIRE(poll_out.size() == 1);
      REQUIRE(poll_out[0].success);
      combined_turn += poll_out[0].content;
    }
    CHECK(combined_turn.find(tag + ":") != std::string::npos);
    CHECK(combined_turn.find(end_marker) != std::string::npos);
    total_received += combined_turn.size();
  }
  CHECK(total_received > (std::size_t{1536} * 1024));

  // Oversized >256 KiB write_stdin payload is rejected cleanly without killing
  // or wedging the session.
  const std::string huge_stdin(270 * 1024, 'Z');
  const auto over_cap =
      ExecuteBatchSync(loop, pipeline,
                       {pike::tools::ToolCallRequest{
                           .id = "stdin_over_cap",
                           .name = "write_stdin",
                           .arguments = R"({"session_id":"proc-1","chars":")" +
                                        huge_stdin + R"(","yield_time_ms":50})",
                       }});
  REQUIRE(over_cap.size() == 1);
  CHECK_FALSE(over_cap[0].success);
  CHECK(over_cap[0].error.code == pike::ErrorCode::kToolExecutionFailed);

  // Session remains responsive after >1.8 MiB output and rejected stdin burst.
  const auto quit_out = ExecuteBatchSync(
      loop, pipeline,
      {pike::tools::ToolCallRequest{
          .id = "stdin_quit",
          .name = "write_stdin",
          .arguments =
              R"({"session_id":"proc-1","chars":"QUIT\n","yield_time_ms":1500})",
      }});
  REQUIRE(quit_out.size() == 1);
  CHECK(quit_out[0].success);
  CHECK(quit_out[0].content.find("BYE_OK") != std::string::npos);
}
