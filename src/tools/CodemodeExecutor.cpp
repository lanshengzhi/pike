#include "CodemodeExecutor.hpp"

#include "CodemodeRender.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::codemode {

namespace {

constexpr std::size_t kMaxWorkerStderrBytes = std::size_t{16} * 1024U;

std::uint64_t ElapsedMs(pike::EventLoop::Deadline started_at,
                        pike::EventLoop::Deadline finished_at) noexcept {
  if (finished_at <= started_at) {
    return 0U;
  }
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(finished_at -
                                                            started_at)
          .count());
}

struct RunSession : std::enable_shared_from_this<RunSession> {
  RunSession(pike::WeakHandle<CodemodeExecutor> exec_owner, ToolCallRequest req,
             std::uint64_t eff_timeout_ms, pike::EventLoop::Deadline start_time,
             CodemodeExecutor::CompletionCallback cb)
      : owner(std::move(exec_owner)),
        request(std::move(req)),
        timeout_ms(eff_timeout_ms),
        started_at(start_time),
        on_complete(std::move(cb)) {}

  void Finish(ScriptRunResult result) {
    if (finished) {
      return;
    }
    finished = true;
    result.wall_time_ms = ElapsedMs(started_at, pike::EventLoop::Now());
    if (result.worker_stderr.empty() && !worker_stderr.empty()) {
      result.worker_stderr = worker_stderr;
    }
    auto cb = std::move(on_complete);
    if (cb) {
      cb(RenderScriptOutcome(request, result));
    }
  }

  bool QueueFrame(std::string frame) {
    if (finished || op == 0 || stdin_closed) {
      return false;
    }
    if (frame.size() >= kMaxIpcFrameBytes ||
        outbound.size() + frame.size() + 1U > kMaxIpcFrameBytes) {
      FailTransport("codemode IPC outbound frame exceeded buffer limit");
      return false;
    }
    outbound.append(frame);
    outbound.push_back('\n');
    FlushOutbound();
    return !finished;
  }

  void FlushOutbound() {
    if (finished || op == 0 || stdin_closed || outbound.empty()) {
      return;
    }
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr) {
      return;
    }
    while (!outbound.empty()) {
      const auto written = exec->Procs().WriteStdin(op, outbound);
      if (!written.has_value()) {
        if (written.error().code == pike::ErrorCode::kCancelled) {
          stdin_closed = true;
          outbound.clear();
          return;
        }
        FailTransport("failed to write to codemode worker stdin: " +
                      written.error().message);
        return;
      }
      if (*written == 0U) {
        return;
      }
      outbound.erase(0, *written);
    }
  }

  void FailTransport(std::string message) {
    if (transport_error.empty()) {
      transport_error = std::move(message);
    }
    if (CodemodeExecutor* exec = owner.Get();
        exec != nullptr && op != 0 && !exited) {
      (void)exec->Procs().Cancel(op);
    }
  }

  void OnStdout(std::string_view chunk) {
    if (finished || chunk.empty()) {
      return;
    }
    if (stdout_buffer.size() + chunk.size() > kMaxIpcFrameBytes) {
      FailTransport("codemode worker emitted an oversized IPC frame");
      return;
    }
    stdout_buffer.append(chunk);
    std::size_t pos = 0U;
    while (pos < stdout_buffer.size()) {
      const std::size_t nl = stdout_buffer.find('\n', pos);
      if (nl == std::string::npos) {
        break;
      }
      std::size_t end = nl;
      if (end > pos && stdout_buffer[end - 1U] == '\r') {
        --end;
      }
      const std::string_view line =
          std::string_view{stdout_buffer}.substr(pos, end - pos);
      pos = nl + 1U;
      if (!line.empty()) {
        HandleWorkerFrame(line);
        if (finished) {
          return;
        }
      }
    }
    if (pos > 0U) {
      stdout_buffer.erase(0, pos);
    }
  }

  void OnStderr(std::string_view chunk) {
    if (chunk.empty() || worker_stderr.size() >= kMaxWorkerStderrBytes) {
      return;
    }
    const std::size_t avail = kMaxWorkerStderrBytes - worker_stderr.size();
    worker_stderr.append(chunk.substr(0, avail));
  }

  // Extension seam for downstream tickets (#67 tool_call, #69 discover).
  void HandleWorkerFrame(std::string_view line) {
    IpcEnvelopeHeaderWire header{};
    if (glz::read<glz::opts{.error_on_unknown_keys = false}>(header, line)) {
      FailTransport("codemode worker sent malformed IPC JSON frame");
      return;
    }
    if (header.type == "complete") {
      WorkerCompleteWire msg{};
      if (glz::read<glz::opts{.error_on_unknown_keys = false}>(msg, line)) {
        FailTransport("codemode worker sent malformed completion frame");
        return;
      }
      complete_result = ScriptRunResult{
          .stop = ParseScriptStopName(msg.script_stop),
          .wall_time_ms = 0,
          .text_items = std::move(msg.text_items),
          .console_entries = std::move(msg.console_entries),
          .return_value = std::move(msg.return_value),
          .exited_early = msg.exited_early,
          .error_message = std::move(msg.error_message),
          .error_stack = std::move(msg.error_stack),
          .output_truncated_in_worker = msg.output_truncated_in_worker,
          .worker_stderr = worker_stderr,
      };
      if (CodemodeExecutor* exec = owner.Get();
          exec != nullptr && !stdin_closed && op != 0) {
        stdin_closed = true;
        (void)exec->Procs().CloseStdin(op);
      }
      return;
    }
    FailTransport("codemode worker sent unsupported IPC frame type '" +
                  header.type + "'");
  }

  void OnExit(const pike::ProcDriver::Outcome& outcome) {
    exited = true;
    if (complete_result.has_value() && !cancelled) {
      ScriptRunResult res = std::move(*complete_result);
      complete_result.reset();
      Finish(std::move(res));
      return;
    }

    ScriptRunResult res{};
    res.worker_stderr = worker_stderr;
    if (cancelled ||
        outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
      res.stop = ScriptStop::kAborted;
      res.error_message = "Script execution was interrupted";
    } else if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
      res.stop = ScriptStop::kTimedOut;
      res.error_message = "Script execution timed out after " +
                          std::to_string(timeout_ms) + "ms";
    } else if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
      res.stop = ScriptStop::kWorkerFailed;
      res.error_message =
          outcome.SpawnError("failed to spawn codemode worker").message;
    } else {
      res.stop = ScriptStop::kWorkerFailed;
      if (!transport_error.empty()) {
        res.error_message = transport_error;
      } else if (outcome.reason == pike::ProcDriver::ExitReason::kSignaled) {
        res.error_message = "codemode worker terminated by signal " +
                            std::to_string(outcome.term_signal);
      } else {
        res.error_message = "codemode worker exited unexpectedly (code " +
                            std::to_string(outcome.exit_code) + ")";
      }
    }
    Finish(std::move(res));
  }

  void Cancel() {
    if (finished || cancelled) {
      return;
    }
    cancelled = true;
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr || op == 0 || exited) {
      ScriptRunResult aborted{};
      aborted.stop = ScriptStop::kAborted;
      aborted.error_message = "Script execution was interrupted";
      Finish(std::move(aborted));
      return;
    }
    if (!stdin_closed) {
      std::string cancel_json;
      if (!glz::write_json(HostCancelScriptWire{}, cancel_json)) {
        (void)QueueFrame(std::move(cancel_json));
      }
      stdin_closed = true;
      (void)exec->Procs().CloseStdin(op);
    }
    (void)exec->Procs().Cancel(op);
  }

  pike::WeakHandle<CodemodeExecutor> owner{};
  ToolCallRequest request{};
  std::uint64_t timeout_ms{kDefaultTimeoutMs};
  pike::EventLoop::Deadline started_at{};
  CodemodeExecutor::CompletionCallback on_complete{};
  pike::OpId op{0};
  std::string outbound{};
  std::string stdout_buffer{};
  std::string worker_stderr{};
  std::string transport_error{};
  std::optional<ScriptRunResult> complete_result{};
  bool stdin_closed{false};
  bool cancelled{false};
  bool exited{false};
  bool finished{false};
};

}  // namespace

CodemodeExecutor::CodemodeExecutor(pike::ProcDriver& procs) : procs_(procs) {}

CodemodeExecutor::~CodemodeExecutor() = default;

pike::AsyncOp CodemodeExecutor::StartScript(const ToolCallRequest& request,
                                            const detail::CodemodeArgs& args,
                                            CompletionCallback on_complete) {
  const std::uint64_t effective_timeout_ms =
      std::min(args.timeout_ms.value_or(kDefaultTimeoutMs), kMaxTimeoutMs);
  const auto started_at = pike::EventLoop::Now();

  auto session = std::make_shared<RunSession>(lifetime_.Weak(), request,
                                              effective_timeout_ms, started_at,
                                              std::move(on_complete));

  pike::ProcDriver::SpawnConfig spawn_cfg{};
  spawn_cfg.retain_output = false;
  spawn_cfg.stdin_pipe = true;
  spawn_cfg.merge_stderr = false;
  spawn_cfg.deadline =
      started_at + std::chrono::milliseconds{effective_timeout_ms};
  spawn_cfg.termination_grace = std::chrono::milliseconds{200};

  std::vector<std::string> argv{
      "/proc/self/exe",
      std::string{kInternalCodemodeWorkerFlag},
  };

  auto spawned = procs_.Spawn(
      std::move(argv), std::move(spawn_cfg),
      [session](pike::ProcDriver::Stream stream, std::string_view data) {
        if (stream == pike::ProcDriver::Stream::kStdout) {
          session->OnStdout(data);
        } else {
          session->OnStderr(data);
        }
      },
      [session](pike::OpId /*op*/, const pike::ProcDriver::Outcome& outcome) {
        session->OnExit(outcome);
      });

  if (!spawned.has_value()) {
    ScriptRunResult failed{};
    failed.stop = ScriptStop::kWorkerFailed;
    failed.error_message =
        "failed to spawn codemode worker: " + spawned.error().message;
    session->Finish(std::move(failed));
    return {};
  }

  session->op = *spawned;
  if (const pike::Status reg = procs_.SetStdinWritableCallback(
          session->op,
          [session](pike::OpId /*op*/) { session->FlushOutbound(); });
      !reg.has_value()) {
    session->FailTransport("failed to register codemode stdin callback: " +
                           reg.error().message);
  } else {
    HostStartScriptWire start_msg{
        .type = "start",
        .code = args.code,
        .timeout_ms = effective_timeout_ms,
        .memory_limit_bytes = kDefaultMemoryLimitBytes,
        .max_stack_bytes = kDefaultMaxStackBytes,
        .max_output_chars = kDefaultWorkerMaxOutputChars,
        .max_output_items = kDefaultWorkerMaxOutputItems,
    };
    std::string payload;
    if (glz::write_json(start_msg, payload)) {
      session->FailTransport("failed to serialize codemode start message");
    } else {
      (void)session->QueueFrame(std::move(payload));
    }
  }

  return pike::AsyncOp{
      .op = session->op,
      .cancel = [session]() { session->Cancel(); },
  };
}

}  // namespace pike::tools::codemode
