#include <doctest/doctest.h>

#include "pike/code_intel/LspDiagnosticsBridge.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"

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
    "ToolPipeline: >16 KiB output spillover and DiagnosticProvider post-edit "
    "hook") {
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
  cfg.diagnostic_provider = [](const std::string&, std::string_view content)
      -> pike::Task<
          pike::Result<std::vector<pike::code_intel::LspDiagnostic>>> {
    std::vector<pike::code_intel::LspDiagnostic> out;
    if (content.find("SYNTAX_ERR") != std::string_view::npos) {
      out.push_back(pike::code_intel::LspDiagnostic{
          .line = 1,
          .character = 1,
          .severity = pike::code_intel::LspDiagnosticSeverity::kError,
          .source = "clangd",
          .code = "err_type",
          .message = "unknown type name SYNTAX_ERR",
      });
    }
    co_return out;
  };

  pike::tools::ToolPipeline pipeline{loop, std::move(cfg)};

  // 1. >16 KiB bash output spills to <artifacts_dir>/<session_id>/<call_id>.log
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

  // 2. Post-write DiagnosticProvider appends LSP error summary to
  // ToolOutcome::content
  const auto write_outcomes = ExecuteBatchSync(
      loop, pipeline,
      {pike::tools::ToolCallRequest{
          .id = "call_write_diag",
          .name = "write",
          .arguments = R"({"path":"broken.cpp","content":"SYNTAX_ERR x;\n"})",
      }});
  REQUIRE(write_outcomes.size() == 1);
  CHECK(write_outcomes[0].success);
  CHECK(write_outcomes[0].content.find("[LSP diagnostics for broken.cpp]") !=
        std::string::npos);
  CHECK(write_outcomes[0].content.find("unknown type name SYNTAX_ERR") !=
        std::string::npos);
}
