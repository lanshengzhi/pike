#include "CodemodeExecutor.hpp"

#include "CodemodeRender.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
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

struct QueuedCall {
  std::uint64_t call_id{0};
  std::string name{};
  std::string arguments_json{};
  bool read_only{false};
};

}  // namespace

struct CodemodeExecutor::RunSession
    : std::enable_shared_from_this<CodemodeExecutor::RunSession> {
  RunSession(pike::WeakHandle<CodemodeExecutor> exec_owner, ToolCallRequest req,
             std::uint64_t eff_timeout_ms, pike::EventLoop::Deadline start_time,
             NestedCallHost call_host, CodemodeExecutor::CompletionCallback cb)
      : owner(std::move(exec_owner)),
        request(std::move(req)),
        timeout_ms(eff_timeout_ms),
        started_at(start_time),
        host(std::move(call_host)),
        max_concurrent(host.max_concurrent_nested_calls > 0U
                           ? host.max_concurrent_nested_calls
                           : kDefaultMaxConcurrentNestedCalls),
        max_total_calls(host.max_tool_calls > 0U ? host.max_tool_calls
                                                 : kDefaultMaxToolCalls),
        on_complete(std::move(cb)) {}

  void Finish(ScriptRunResult result) {
    if (finished) {
      return;
    }
    finished = true;
    script_settled = true;
    pending_queue.clear();
    nested_cancel.Cancel();
    active_nested_ops.clear();
    result.wall_time_ms = ElapsedMs(started_at, pike::EventLoop::Now());
    if (result.worker_stderr.empty() && !worker_stderr.empty()) {
      result.worker_stderr = worker_stderr;
    }
    auto cb = std::move(on_complete);
    if (cb) {
      cb(RenderScriptOutcome(request, result));
    }
  }

  void AbortNestedCalls() {
    pending_queue.clear();
    nested_cancel.Cancel();
  }

  void ForceTeardown(pike::ProcDriver& procs) {
    if (finished) {
      return;
    }
    cancelled = true;
    script_settled = true;
    pending_queue.clear();
    nested_cancel.Cancel();
    auto ops = std::move(active_nested_ops);
    active_nested_ops.clear();
    for (auto& [cid, nested_op] : ops) {
      (void)cid;
      nested_op.Cancel();
    }
    if (op != 0 && !exited) {
      stdin_closed = true;
      (void)procs.CloseStdin(op);
      (void)procs.Cancel(op);
    }
    ScriptRunResult aborted{};
    aborted.stop = ScriptStop::kAborted;
    aborted.error_message = "Script execution was interrupted";
    Finish(std::move(aborted));
  }

  void MaybeFinalize() {
    if (finished || !exited || in_flight_calls > 0U) {
      return;
    }
    if (call_limit_exceeded && !complete_result.has_value()) {
      ScriptRunResult res{};
      res.stop = ScriptStop::kCallLimitExceeded;
      res.error_message = "Script exceeded maximum nested tool call limit (" +
                          std::to_string(max_total_calls) + ")";
      Finish(std::move(res));
      return;
    }
    if (complete_result.has_value() && !cancelled) {
      ScriptRunResult res = std::move(*complete_result);
      complete_result.reset();
      Finish(std::move(res));
      return;
    }

    ScriptRunResult res{};
    res.worker_stderr = worker_stderr;
    const pike::ProcDriver::Outcome outcome =
        exit_outcome.value_or(pike::ProcDriver::Outcome{});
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
    script_settled = true;
    AbortNestedCalls();
    if (CodemodeExecutor* exec = owner.Get();
        exec != nullptr && op != 0 && !exited) {
      (void)exec->Procs().Cancel(op);
    }
  }

  void HandleToolCallFrame(std::string_view line) {
    WorkerToolCallWire msg{};
    if (glz::read<glz::opts{.error_on_unknown_keys = false}>(msg, line)) {
      FailTransport("codemode worker sent malformed tool_call frame");
      return;
    }
    if (finished || script_settled || cancelled || call_limit_exceeded) {
      return;
    }
    if (total_calls_seen >= max_total_calls) {
      call_limit_exceeded = true;
      script_settled = true;
      AbortNestedCalls();
      if (CodemodeExecutor* exec = owner.Get();
          exec != nullptr && op != 0 && !exited) {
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
      return;
    }
    ++total_calls_seen;
    const bool read_only = host.is_read_only && host.is_read_only(msg.name);
    pending_queue.push_back(QueuedCall{
        .call_id = msg.call_id,
        .name = std::move(msg.name),
        .arguments_json = std::move(msg.arguments_json),
        .read_only = read_only,
    });
    DrainQueue();
  }

  void DrainQueue() {
    if (draining_queue) {
      return;
    }
    draining_queue = true;
    while (!pending_queue.empty() && !finished && !script_settled &&
           !cancelled && !call_limit_exceeded) {
      const QueuedCall& next = pending_queue.front();
      if (next.read_only) {
        if (exclusive_in_flight || in_flight_calls >= max_concurrent) {
          break;
        }
      } else {
        if (in_flight_calls > 0U) {
          break;
        }
      }
      QueuedCall call = std::move(pending_queue.front());
      pending_queue.pop_front();
      StartQueuedCall(std::move(call));
    }
    draining_queue = false;
  }

  void StartQueuedCall(QueuedCall call) {
    if (!host.start_call) {
      SendToolResult(call.call_id,
                     NestedCallResult{
                         .ok = false,
                         .is_json = false,
                         .value = "nested tool dispatch is unavailable",
                     });
      return;
    }
    ++in_flight_calls;
    if (!call.read_only) {
      exclusive_in_flight = true;
    }
    const std::uint64_t cid = call.call_id;
    const bool was_read_only = call.read_only;
    auto completed_sync = std::make_shared<bool>(false);
    auto self = shared_from_this();
    pike::AsyncOp nested_op = host.start_call(
        cid, std::move(call.name), std::move(call.arguments_json),
        nested_cancel.Token(),
        [self, cid, was_read_only, completed_sync](NestedCallResult res) {
          *completed_sync = true;
          self->OnNestedCallFinished(cid, was_read_only, std::move(res));
        });
    if (!*completed_sync && nested_op.cancel) {
      active_nested_ops.emplace(cid, std::move(nested_op));
    }
  }

  void SendToolResult(std::uint64_t call_id, NestedCallResult res) {
    if (finished || script_settled || cancelled || call_limit_exceeded ||
        stdin_closed) {
      return;
    }
    HostToolResultWire wire{
        .type = "tool_result",
        .call_id = call_id,
        .ok = res.ok,
        .is_json = res.is_json,
        .value = std::move(res.value),
    };
    std::string payload;
    if (glz::write_json(wire, payload)) {
      FailTransport("failed to serialize codemode tool_result frame");
      return;
    }
    (void)QueueFrame(std::move(payload));
  }

  void OnNestedCallFinished(std::uint64_t call_id, bool was_read_only,
                            NestedCallResult res) {
    active_nested_ops.erase(call_id);
    if (in_flight_calls > 0U) {
      --in_flight_calls;
    }
    if (!was_read_only) {
      exclusive_in_flight = false;
    }
    if (finished) {
      return;
    }
    if (!script_settled && !cancelled && !call_limit_exceeded) {
      SendToolResult(call_id, std::move(res));
      DrainQueue();
    }
    MaybeFinalize();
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

  void HandleDiscoverFrame(std::string_view line) {
    WorkerDiscoverWire msg{};
    if (glz::read<glz::opts{.error_on_unknown_keys = false}>(msg, line)) {
      FailTransport("codemode worker sent malformed discover frame");
      return;
    }
    if (finished || script_settled || cancelled || call_limit_exceeded ||
        stdin_closed) {
      return;
    }
    DiscoverResult res{
        .ok = false,
        .is_json = false,
        .value = "tool discovery is unavailable",
    };
    if (host.handle_discover) {
      const DiscoverRequest req{
          .action = std::move(msg.action),
          .query = std::move(msg.query),
          .limit = msg.limit,
          .namespace_filter = std::move(msg.namespace_filter),
          .name = std::move(msg.name),
      };
      res = host.handle_discover(req);
    }
    HostDiscoverResultWire reply{
        .type = "discover_result",
        .request_id = msg.request_id,
        .ok = res.ok,
        .is_json = res.is_json,
        .value = std::move(res.value),
    };
    std::string payload;
    if (glz::write_json(reply, payload)) {
      FailTransport("failed to serialize codemode discover_result frame");
      return;
    }
    (void)QueueFrame(std::move(payload));
  }

  void HandleWorkerFrame(std::string_view line) {
    IpcEnvelopeHeaderWire header{};
    if (glz::read<glz::opts{.error_on_unknown_keys = false}>(header, line)) {
      FailTransport("codemode worker sent malformed IPC JSON frame");
      return;
    }
    if (header.type == "tool_call") {
      HandleToolCallFrame(line);
      return;
    }
    if (header.type == "discover") {
      HandleDiscoverFrame(line);
      return;
    }
    if (header.type == "complete") {
      WorkerCompleteWire msg{};
      if (glz::read<glz::opts{.error_on_unknown_keys = false}>(msg, line)) {
        FailTransport("codemode worker sent malformed completion frame");
        return;
      }
      script_settled = true;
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
      // Cancel all remaining in-flight/queued nested calls immediately when
      // the script finishes (return, exit(), error, call limit, stalled).
      AbortNestedCalls();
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
    exit_outcome = outcome;
    script_settled = true;
    AbortNestedCalls();
    MaybeFinalize();
  }

  void Cancel() {
    if (finished || cancelled) {
      return;
    }
    cancelled = true;
    script_settled = true;
    AbortNestedCalls();
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr || op == 0 || exited) {
      exited = true;
      MaybeFinalize();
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
  NestedCallHost host{};
  std::size_t max_concurrent{kDefaultMaxConcurrentNestedCalls};
  std::size_t max_total_calls{kDefaultMaxToolCalls};
  CodemodeExecutor::CompletionCallback on_complete{};
  pike::CancelSource nested_cancel{};
  pike::OpId op{0};
  std::string outbound{};
  std::string stdout_buffer{};
  std::string worker_stderr{};
  std::string transport_error{};
  std::deque<QueuedCall> pending_queue{};
  std::unordered_map<std::uint64_t, pike::AsyncOp> active_nested_ops{};
  std::size_t in_flight_calls{0};
  std::size_t total_calls_seen{0};
  bool exclusive_in_flight{false};
  bool draining_queue{false};
  std::optional<ScriptRunResult> complete_result{};
  std::optional<pike::ProcDriver::Outcome> exit_outcome{};
  bool stdin_closed{false};
  bool script_settled{false};
  bool call_limit_exceeded{false};
  bool cancelled{false};
  bool exited{false};
  bool finished{false};
};

CodemodeExecutor::CodemodeExecutor(pike::ProcDriver& procs) : procs_(procs) {}

CodemodeExecutor::~CodemodeExecutor() {
  lifetime_.Invalidate();
  auto sessions = std::move(active_sessions_);
  active_sessions_.clear();
  for (const std::weak_ptr<RunSession>& weak_session : sessions) {
    if (auto session = weak_session.lock()) {
      session->ForceTeardown(procs_);
    }
  }
}

pike::AsyncOp CodemodeExecutor::StartScript(const ToolCallRequest& request,
                                            const detail::CodemodeArgs& args,
                                            NestedCallHost host,
                                            CompletionCallback on_complete) {
  const std::uint64_t effective_timeout_ms =
      std::min(args.timeout_ms.value_or(kDefaultTimeoutMs), kMaxTimeoutMs);
  const auto started_at = pike::EventLoop::Now();
  const std::uint64_t effective_max_calls =
      host.max_tool_calls > 0U ? host.max_tool_calls : kDefaultMaxToolCalls;
  std::vector<CallableToolEntryWire> callable_tools = host.callable_tools;

  std::erase_if(active_sessions_,
                [](const std::weak_ptr<RunSession>& w) { return w.expired(); });

  auto session = std::make_shared<RunSession>(
      lifetime_.Weak(), request, effective_timeout_ms, started_at,
      std::move(host), std::move(on_complete));
  active_sessions_.push_back(session);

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
        .max_tool_calls = effective_max_calls,
        .callable_tools = std::move(callable_tools),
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
