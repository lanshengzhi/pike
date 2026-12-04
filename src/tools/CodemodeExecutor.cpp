#include "CodemodeExecutor.hpp"

#include "CodemodeRender.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "BashSpill.hpp"

namespace pike::tools::codemode {

namespace {

constexpr std::size_t kMaxWorkerStderrBytes = std::size_t{16} * 1024U;
constexpr std::chrono::milliseconds kProgressThrottle{100};

std::size_t Utf8SafePrefixLen(std::string_view text,
                              std::size_t max_bytes) noexcept {
  if (text.size() <= max_bytes) {
    return text.size();
  }
  std::size_t len = max_bytes;
  while (len > 0U && (static_cast<unsigned char>(text[len]) & 0xC0U) == 0x80U) {
    --len;
  }
  return len;
}

std::string FormatSingleLinePreview(std::string_view raw,
                                    std::size_t max_bytes) {
  std::string out;
  out.reserve(std::min(raw.size(), max_bytes + 4U));
  bool prev_space = true;
  bool truncated = false;
  const std::size_t limit = max_bytes >= 3U ? (max_bytes - 3U) : max_bytes;

  for (const char ch : raw) {
    const auto byte = static_cast<unsigned char>(ch);
    const bool is_ws =
        ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || byte < 0x20U;
    if (is_ws) {
      if (!prev_space) {
        if (out.size() >= max_bytes) {
          truncated = true;
          break;
        }
        out.push_back(' ');
        prev_space = true;
      }
      continue;
    }
    if (out.size() >= max_bytes) {
      truncated = true;
      break;
    }
    out.push_back(ch);
    prev_space = false;
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  if (!truncated && out.size() <= max_bytes) {
    return out;
  }
  const std::size_t safe_len = Utf8SafePrefixLen(out, limit);
  out.resize(safe_len);
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  if (max_bytes >= 3U) {
    out.append("...");
  }
  return out;
}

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

bool ExecJsonReadString(pike::json::View obj, std::string_view key,
                        std::string& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out = std::string{*s};
  return true;
}

bool ExecJsonReadOptString(pike::json::View obj, std::string_view key,
                           std::optional<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  if (v.IsNull()) {
    out.reset();
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out = std::string{*s};
  return true;
}

bool ExecJsonReadBool(pike::json::View obj, std::string_view key, bool& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return false;
  }
  out = *b;
  return true;
}

bool ExecJsonReadUint64(pike::json::View obj, std::string_view key,
                        std::uint64_t& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto u = v.AsUint64();
  if (!u.has_value()) {
    return false;
  }
  out = *u;
  return true;
}

bool ExecJsonReadOptUint64(pike::json::View obj, std::string_view key,
                           std::optional<std::uint64_t>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  if (v.IsNull()) {
    out.reset();
    return true;
  }
  const auto u = v.AsUint64();
  if (!u.has_value()) {
    return false;
  }
  out = u;
  return true;
}

bool ParseWorkerToolCallWire(pike::json::View root, WorkerToolCallWire& out) {
  return ExecJsonReadString(root, "type", out.type) &&
         ExecJsonReadUint64(root, "call_id", out.call_id) &&
         ExecJsonReadString(root, "name", out.name) &&
         ExecJsonReadString(root, "arguments_json", out.arguments_json);
}

bool ParseWorkerOutputWire(pike::json::View root, WorkerOutputWire& out) {
  return ExecJsonReadString(root, "type", out.type) &&
         ExecJsonReadString(root, "channel", out.channel) &&
         ExecJsonReadString(root, "level", out.level) &&
         ExecJsonReadString(root, "text", out.text) &&
         ExecJsonReadBool(root, "truncated", out.truncated);
}

bool ParseWorkerDiscoverWire(pike::json::View root, WorkerDiscoverWire& out) {
  return ExecJsonReadString(root, "type", out.type) &&
         ExecJsonReadUint64(root, "request_id", out.request_id) &&
         ExecJsonReadString(root, "action", out.action) &&
         ExecJsonReadString(root, "query", out.query) &&
         ExecJsonReadOptUint64(root, "limit", out.limit) &&
         ExecJsonReadOptString(root, "namespace_filter",
                               out.namespace_filter) &&
         ExecJsonReadString(root, "name", out.name);
}

bool ParseWorkerCompleteWire(pike::json::View root, WorkerCompleteWire& out) {
  if (!ExecJsonReadString(root, "type", out.type) ||
      !ExecJsonReadString(root, "script_stop", out.script_stop) ||
      !ExecJsonReadOptString(root, "return_value", out.return_value) ||
      !ExecJsonReadBool(root, "exited_early", out.exited_early) ||
      !ExecJsonReadOptString(root, "error_message", out.error_message) ||
      !ExecJsonReadOptString(root, "error_stack", out.error_stack) ||
      !ExecJsonReadBool(root, "output_truncated_in_worker",
                        out.output_truncated_in_worker)) {
    return false;
  }
  if (const pike::json::View items = root.Find("text_items")) {
    if (!items.IsArray()) {
      return false;
    }
    out.text_items.clear();
    out.text_items.reserve(items.Size());
    for (auto it = items.ArrayIter(); it.Next();) {
      const auto s = it.Value().AsString();
      if (!s.has_value()) {
        return false;
      }
      out.text_items.emplace_back(*s);
    }
  }
  if (const pike::json::View entries = root.Find("console_entries")) {
    if (!entries.IsArray()) {
      return false;
    }
    out.console_entries.clear();
    out.console_entries.reserve(entries.Size());
    for (auto it = entries.ArrayIter(); it.Next();) {
      const pike::json::View elem = it.Value();
      if (!elem.IsObject()) {
        return false;
      }
      ConsoleEntryWire entry{};
      if (!ExecJsonReadString(elem, "level", entry.level) ||
          !ExecJsonReadString(elem, "text", entry.text)) {
        return false;
      }
      out.console_entries.push_back(std::move(entry));
    }
  }
  return true;
}

std::string WriteHostCancelScriptWire(const HostCancelScriptWire& msg) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", msg.type);
  w.EndObject();
  return w.Finish();
}

std::string WriteHostToolResultWire(const HostToolResultWire& msg) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", msg.type);
  w.Field("call_id", msg.call_id);
  w.Field("ok", msg.ok);
  w.Field("is_json", msg.is_json);
  w.Field("value", msg.value);
  w.EndObject();
  return w.Finish();
}

std::string WriteHostDiscoverResultWire(const HostDiscoverResultWire& msg) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", msg.type);
  w.Field("request_id", msg.request_id);
  w.Field("ok", msg.ok);
  w.Field("is_json", msg.is_json);
  w.Field("value", msg.value);
  w.EndObject();
  return w.Finish();
}

std::string WriteHostStartScriptWire(const HostStartScriptWire& msg) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", msg.type);
  w.Field("code", msg.code);
  w.Field("timeout_ms", msg.timeout_ms);
  w.Field("memory_limit_bytes", msg.memory_limit_bytes);
  w.Field("max_stack_bytes", msg.max_stack_bytes);
  w.Field("max_output_chars", msg.max_output_chars);
  w.Field("max_output_items", msg.max_output_items);
  w.Field("max_tool_calls", msg.max_tool_calls);
  w.BeginArray("callable_tools");
  for (const CallableToolEntryWire& tool : msg.callable_tools) {
    w.BeginObject();
    w.Field("raw_name", tool.raw_name);
    w.Field("js_name", tool.js_name);
    w.Field("namespace_name", tool.namespace_name);
    w.Field("description", tool.description);
    w.Field("exposure", tool.exposure);
    w.Field("read_only", tool.read_only);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return w.Finish();
}

}  // namespace

struct CodemodeExecutor::RunSession
    : std::enable_shared_from_this<CodemodeExecutor::RunSession> {
  RunSession(pike::WeakHandle<CodemodeExecutor> exec_owner, ToolCallRequest req,
             std::uint64_t eff_timeout_ms,
             std::optional<std::uint64_t> req_timeout_ms, bool clamped_timeout,
             pike::EventLoop::Deadline start_time,
             CodemodeRenderOptions render_opts, NestedCallHost call_host,
             CodemodeExecutor::CompletionCallback cb)
      : owner(std::move(exec_owner)),
        request(std::move(req)),
        timeout_ms(eff_timeout_ms),
        requested_timeout_ms(req_timeout_ms),
        timeout_clamped(clamped_timeout),
        started_at(start_time),
        render_options(std::move(render_opts)),
        host(std::move(call_host)),
        max_concurrent(host.max_concurrent_nested_calls > 0U
                           ? host.max_concurrent_nested_calls
                           : kDefaultMaxConcurrentNestedCalls),
        max_total_calls(host.max_tool_calls > 0U ? host.max_tool_calls
                                                 : kDefaultMaxToolCalls),
        on_complete(std::move(cb)) {}

  void CancelProgressTimer(pike::EventLoop* loop) {
    if (progress_timer_op != 0 && loop != nullptr) {
      const pike::OpId tid = progress_timer_op;
      progress_timer_op = 0;
      (void)loop->CancelTimer(tid);
    } else {
      progress_timer_op = 0;
    }
  }

  void CancelProgressTimerFromOwner() {
    CodemodeExecutor* exec = owner.Get();
    CancelProgressTimer(exec != nullptr ? &exec->Loop() : nullptr);
  }

  void EmitProgressNow(pike::EventLoop::Deadline now) {
    progress_dirty = false;
    progress_emitted_any = true;
    last_progress_emit = now;
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr || !exec->HasProgressObserver()) {
      return;
    }
    exec->EmitProgress(request.id, request.name,
                       BuildProgressWireJson(call_summaries));
  }

  void MarkProgressDirty() {
    if (finished) {
      return;
    }
    progress_dirty = true;
    CodemodeExecutor* exec = owner.Get();
    if (exec == nullptr || !exec->HasProgressObserver()) {
      return;
    }
    const auto now = pike::EventLoop::Now();
    if (!progress_emitted_any ||
        (now >= last_progress_emit &&
         (now - last_progress_emit) >= kProgressThrottle)) {
      CancelProgressTimer(&exec->Loop());
      EmitProgressNow(now);
      return;
    }
    if (progress_timer_op == 0) {
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              now - last_progress_emit);
      const auto remaining = elapsed >= kProgressThrottle
                                 ? std::chrono::milliseconds{0}
                                 : (kProgressThrottle - elapsed);
      auto self = shared_from_this();
      progress_timer_op = exec->Loop().ScheduleTimerAfter(
          remaining, [self]() { self->OnProgressTimer(); });
    }
  }

  void OnProgressTimer() {
    auto keep_alive = shared_from_this();
    progress_timer_op = 0;
    if (finished || !progress_dirty) {
      return;
    }
    EmitProgressNow(pike::EventLoop::Now());
  }

  void Finish(ScriptRunResult result) {
    if (finished) {
      return;
    }
    finished = true;
    script_settled = true;
    CancelProgressTimerFromOwner();
    AbortNestedCalls();
    active_nested_ops.clear();

    const auto now = pike::EventLoop::Now();
    result.wall_time_ms = ElapsedMs(started_at, now);
    result.effective_timeout_ms = timeout_ms;
    result.requested_timeout_ms = requested_timeout_ms;
    result.timeout_clamped = timeout_clamped;
    result.output_truncated_in_worker =
        result.output_truncated_in_worker || streamed_output_truncated;

    if (!streamed_text_items.empty()) {
      if (result.text_items.empty()) {
        result.text_items = std::move(streamed_text_items);
      } else {
        std::vector<std::string> merged = std::move(streamed_text_items);
        merged.reserve(merged.size() + result.text_items.size());
        for (std::string& item : result.text_items) {
          merged.push_back(std::move(item));
        }
        result.text_items = std::move(merged);
      }
    }
    if (!streamed_console_entries.empty()) {
      if (result.console_entries.empty()) {
        result.console_entries = std::move(streamed_console_entries);
      } else {
        std::vector<ConsoleEntryWire> merged =
            std::move(streamed_console_entries);
        merged.reserve(merged.size() + result.console_entries.size());
        for (ConsoleEntryWire& entry : result.console_entries) {
          merged.push_back(std::move(entry));
        }
        result.console_entries = std::move(merged);
      }
    }
    for (NestedCallSummary& call : call_summaries) {
      if (call.status == NestedCallStatus::kRunning) {
        call.status = NestedCallStatus::kCancelled;
        if (!call.duration_ms.has_value()) {
          if (const auto start_it = call_started_at.find(call.call_id);
              start_it != call_started_at.end()) {
            call.duration_ms = ElapsedMs(start_it->second, now);
            call_started_at.erase(start_it);
          } else {
            call.duration_ms = 0U;
          }
        }
        progress_dirty = true;
      }
    }
    if (progress_dirty && !call_summaries.empty()) {
      EmitProgressNow(now);
    }
    result.calls = std::move(call_summaries);

    if (result.worker_stderr.empty() && !worker_stderr.empty()) {
      result.worker_stderr = worker_stderr;
    }
    auto cb = std::move(on_complete);
    if (cb) {
      cb(RenderScriptOutcome(request, result, render_options));
    }
  }

  void AbortNestedCalls() {
    abort_nested_requested = true;
    bool changed = false;
    for (const QueuedCall& queued : pending_queue) {
      if (const auto it = call_index_by_id.find(queued.call_id);
          it != call_index_by_id.end() && it->second < call_summaries.size()) {
        NestedCallSummary& summary = call_summaries[it->second];
        if (summary.status != NestedCallStatus::kCancelled) {
          summary.status = NestedCallStatus::kCancelled;
          if (!summary.duration_ms.has_value()) {
            summary.duration_ms = 0U;
          }
          changed = true;
        }
      }
    }
    pending_queue.clear();
    if (changed && !finished) {
      MarkProgressDirty();
    }
    nested_cancel.Cancel();
  }

  void ForceTeardown(pike::EventLoop& loop, pike::ProcDriver& procs) {
    CancelProgressTimer(&loop);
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
    if (cancelled) {
      ScriptRunResult res{};
      res.worker_stderr = worker_stderr;
      res.stop = ScriptStop::kAborted;
      res.error_message = "Script execution was interrupted";
      Finish(std::move(res));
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
    if (complete_result.has_value()) {
      ScriptRunResult res = std::move(*complete_result);
      complete_result.reset();
      Finish(std::move(res));
      return;
    }

    ScriptRunResult res{};
    res.worker_stderr = worker_stderr;
    const pike::ProcDriver::Outcome outcome =
        exit_outcome.value_or(pike::ProcDriver::Outcome{});
    if (!transport_error.empty()) {
      res.stop = ScriptStop::kWorkerFailed;
      res.error_message = transport_error;
    } else if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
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
      if (outcome.reason == pike::ProcDriver::ExitReason::kSignaled) {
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

  void HandleToolCallFrame(pike::json::View root) {
    WorkerToolCallWire msg{};
    if (!ParseWorkerToolCallWire(root, msg)) {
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
          if (std::string cancel_json =
                  WriteHostCancelScriptWire(HostCancelScriptWire{});
              !cancel_json.empty()) {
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
    const std::size_t summary_idx = call_summaries.size();
    call_summaries.push_back(NestedCallSummary{
        .call_id = msg.call_id,
        .name = msg.name,
        .args_preview = FormatSingleLinePreview(msg.arguments_json,
                                                kMaxCallArgsPreviewChars),
        .read_only = read_only,
        .status = NestedCallStatus::kRunning,
        .duration_ms = std::nullopt,
        .error = std::nullopt,
    });
    call_index_by_id.emplace(msg.call_id, summary_idx);
    pending_queue.push_back(QueuedCall{
        .call_id = msg.call_id,
        .name = std::move(msg.name),
        .arguments_json = std::move(msg.arguments_json),
        .read_only = read_only,
    });
    MarkProgressDirty();
    if (finished) {
      return;
    }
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
    call_started_at.emplace(cid, pike::EventLoop::Now());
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
    std::string payload = WriteHostToolResultWire(wire);
    if (payload.empty()) {
      FailTransport("failed to serialize codemode tool_result frame");
      return;
    }
    (void)QueueFrame(std::move(payload));
  }

  void OnNestedCallFinished(std::uint64_t call_id, bool was_read_only,
                            NestedCallResult res) {
    auto keep_alive = shared_from_this();
    active_nested_ops.erase(call_id);
    if (in_flight_calls > 0U) {
      --in_flight_calls;
    }
    if (!was_read_only) {
      exclusive_in_flight = false;
    }
    if (const auto idx_it = call_index_by_id.find(call_id);
        idx_it != call_index_by_id.end() &&
        idx_it->second < call_summaries.size()) {
      NestedCallSummary& summary = call_summaries[idx_it->second];
      if (const auto start_it = call_started_at.find(call_id);
          start_it != call_started_at.end()) {
        summary.duration_ms =
            ElapsedMs(start_it->second, pike::EventLoop::Now());
        call_started_at.erase(start_it);
      }
      if (res.ok) {
        summary.status = NestedCallStatus::kOk;
      } else if (abort_nested_requested && (res.value == "Operation aborted" ||
                                            res.value == "Command aborted")) {
        summary.status = NestedCallStatus::kCancelled;
      } else {
        summary.status = NestedCallStatus::kError;
        if (!res.value.empty()) {
          summary.error =
              FormatSingleLinePreview(res.value, kMaxCallErrorPreviewChars);
        }
      }
      if (!summary.duration_ms.has_value()) {
        summary.duration_ms = 0U;
      }
    }
    if (finished) {
      return;
    }
    MarkProgressDirty();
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
    auto keep_alive = shared_from_this();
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

  void HandleDiscoverFrame(pike::json::View root) {
    WorkerDiscoverWire msg{};
    if (!ParseWorkerDiscoverWire(root, msg)) {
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
    std::string payload = WriteHostDiscoverResultWire(reply);
    if (payload.empty()) {
      FailTransport("failed to serialize codemode discover_result frame");
      return;
    }
    (void)QueueFrame(std::move(payload));
  }

  void HandleWorkerFrame(std::string_view line) {
    const auto doc = pike::json::ParseDoc(line);
    if (!doc.has_value() || !doc->Root().IsObject()) {
      FailTransport("codemode worker sent malformed IPC JSON frame");
      return;
    }
    const pike::json::View root = doc->Root();
    IpcEnvelopeHeaderWire header{};
    if (!ExecJsonReadString(root, "type", header.type)) {
      FailTransport("codemode worker sent malformed IPC JSON frame");
      return;
    }
    if (header.type == "output") {
      WorkerOutputWire msg{};
      if (!ParseWorkerOutputWire(root, msg)) {
        FailTransport("codemode worker sent malformed output frame");
        return;
      }
      if (msg.truncated) {
        streamed_output_truncated = true;
      }
      if (msg.channel == "text") {
        streamed_text_items.push_back(std::move(msg.text));
      } else if (msg.channel == "console") {
        streamed_console_entries.push_back(ConsoleEntryWire{
            .level = std::move(msg.level),
            .text = std::move(msg.text),
        });
      }
      return;
    }
    if (header.type == "tool_call") {
      HandleToolCallFrame(root);
      return;
    }
    if (header.type == "discover") {
      HandleDiscoverFrame(root);
      return;
    }
    if (header.type == "complete") {
      WorkerCompleteWire msg{};
      if (!ParseWorkerCompleteWire(root, msg)) {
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
    auto keep_alive = shared_from_this();
    exited = true;
    exit_outcome = outcome;
    script_settled = true;
    AbortNestedCalls();
    MaybeFinalize();
  }

  void Cancel() {
    auto keep_alive = shared_from_this();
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
      if (std::string cancel_json =
              WriteHostCancelScriptWire(HostCancelScriptWire{});
          !cancel_json.empty()) {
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
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  pike::EventLoop::Deadline started_at{};
  CodemodeRenderOptions render_options{};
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
  std::vector<std::string> streamed_text_items{};
  std::vector<ConsoleEntryWire> streamed_console_entries{};
  bool streamed_output_truncated{false};
  std::vector<NestedCallSummary> call_summaries{};
  std::unordered_map<std::uint64_t, std::size_t> call_index_by_id{};
  std::unordered_map<std::uint64_t, pike::EventLoop::Deadline>
      call_started_at{};
  std::deque<QueuedCall> pending_queue{};
  std::unordered_map<std::uint64_t, pike::AsyncOp> active_nested_ops{};
  std::size_t in_flight_calls{0};
  std::size_t total_calls_seen{0};
  bool exclusive_in_flight{false};
  bool draining_queue{false};
  bool abort_nested_requested{false};
  std::optional<ScriptRunResult> complete_result{};
  std::optional<pike::ProcDriver::Outcome> exit_outcome{};
  bool stdin_closed{false};
  bool script_settled{false};
  bool call_limit_exceeded{false};
  bool cancelled{false};
  bool exited{false};
  bool finished{false};
  bool progress_dirty{false};
  bool progress_emitted_any{false};
  pike::EventLoop::Deadline last_progress_emit{};
  pike::OpId progress_timer_op{0};
};

CodemodeExecutor::CodemodeExecutor(
    pike::EventLoop& loop, pike::ProcDriver& procs, CodemodeConfig config,
    std::string workspace_root, std::string artifacts_dir,
    ToolPipeline::ProgressObserver progress_observer)
    : loop_(loop),
      procs_(procs),
      config_(std::move(config)),
      workspace_root_(std::move(workspace_root)),
      artifacts_dir_(std::move(artifacts_dir)),
      progress_observer_(std::move(progress_observer)) {}

CodemodeExecutor::~CodemodeExecutor() {
  lifetime_.Invalidate();
  auto sessions = std::move(active_sessions_);
  active_sessions_.clear();
  for (const std::weak_ptr<RunSession>& weak_session : sessions) {
    if (auto session = weak_session.lock()) {
      session->ForceTeardown(loop_, procs_);
    }
  }
  if (!fallback_spill_dir_.empty()) {
    std::error_code ec;
    (void)std::filesystem::remove_all(fallback_spill_dir_, ec);
    fallback_spill_dir_.clear();
  }
}

void CodemodeExecutor::UpdateWorkspaceRoot(std::string workspace_root) {
  workspace_root_ = std::move(workspace_root);
}

void CodemodeExecutor::SetProgressObserver(
    ToolPipeline::ProgressObserver observer) {
  progress_observer_ = std::move(observer);
}

void CodemodeExecutor::EmitProgress(std::string tool_call_id,
                                    std::string tool_name,
                                    std::string progress_json) {
  auto observer = progress_observer_;
  if (!observer) {
    return;
  }
  observer(ToolProgressUpdate{
      .tool_call_id = std::move(tool_call_id),
      .tool_name = std::move(tool_name),
      .progress_json = std::move(progress_json),
  });
}

pike::AsyncOp CodemodeExecutor::StartScript(const ToolCallRequest& request,
                                            const detail::CodemodeArgs& args,
                                            std::string session_id,
                                            NestedCallHost host,
                                            CompletionCallback on_complete) {
  const std::uint64_t default_timeout_ms = config_.default_timeout_ms > 0U
                                               ? config_.default_timeout_ms
                                               : kDefaultTimeoutMs;
  const std::uint64_t max_timeout_ms =
      config_.max_timeout_ms > 0U ? config_.max_timeout_ms : kMaxTimeoutMs;
  const std::uint64_t effective_timeout_ms =
      std::min(args.timeout_ms.value_or(default_timeout_ms), max_timeout_ms);
  const bool timeout_clamped =
      args.timeout_ms.has_value() && *args.timeout_ms > max_timeout_ms;
  const std::uint64_t memory_limit_bytes = config_.memory_limit_bytes > 0U
                                               ? config_.memory_limit_bytes
                                               : kDefaultMemoryLimitBytes;
  const std::uint64_t max_stack_bytes = config_.max_stack_bytes > 0U
                                            ? config_.max_stack_bytes
                                            : kDefaultMaxStackBytes;
  const std::uint64_t worker_max_output_chars =
      config_.worker_max_output_chars > 0U ? config_.worker_max_output_chars
                                           : kDefaultWorkerMaxOutputChars;
  const std::uint64_t worker_max_output_items =
      config_.worker_max_output_items > 0U ? config_.worker_max_output_items
                                           : kDefaultWorkerMaxOutputItems;
  const std::uint64_t default_lines = config_.max_output_lines > 0U
                                          ? config_.max_output_lines
                                          : bash_kernel::kDefaultMaxLines;
  const std::uint64_t default_chars = config_.max_output_chars > 0U
                                          ? config_.max_output_chars
                                          : bash_kernel::kDefaultMaxChars;
  const std::uint64_t default_tokens = config_.max_output_est_tokens > 0U
                                           ? config_.max_output_est_tokens
                                           : kDefaultMaxOutputTokens;
  bash_kernel::BashBudget output_budget{
      .max_lines = default_lines,
      .max_chars = default_chars,
      .max_est_tokens = default_tokens,
      .per_line_cap = bash_kernel::kDefaultPerLineCap,
  };
  if (args.max_output_tokens.has_value()) {
    const std::uint64_t tok =
        std::max<std::uint64_t>(1U, *args.max_output_tokens);
    output_budget.max_est_tokens = tok;
    constexpr std::uint64_t kMaxCharsCap = kDefaultWorkerMaxOutputChars;
    output_budget.max_chars =
        tok > (kMaxCharsCap / 4U) ? kMaxCharsCap : (tok * 4U);
    if (tok > default_tokens) {
      const std::uint64_t scaled_lines =
          (default_lines * tok + default_tokens - 1U) / default_tokens;
      output_budget.max_lines = std::max(default_lines, scaled_lines);
    }
  }
  CodemodeRenderOptions render_opts{
      .output_budget = output_budget,
      .spill_config =
          bash_kernel::RollingSpillConfig{
              .spill_dir = bash_kernel::ResolveSessionSpillDir(
                  artifacts_dir_, workspace_root_, session_id,
                  "pike-codemode-spill", fallback_spill_dir_),
              .file_stem =
                  bash_kernel::SanitizeSpillSegment(request.id, "codemode"),
          },
  };
  const auto started_at = pike::EventLoop::Now();
  const std::uint64_t effective_max_calls =
      host.max_tool_calls > 0U ? host.max_tool_calls : kDefaultMaxToolCalls;
  std::vector<CallableToolEntryWire> callable_tools = host.callable_tools;

  std::erase_if(active_sessions_,
                [](const std::weak_ptr<RunSession>& w) { return w.expired(); });

  auto session = std::make_shared<RunSession>(
      lifetime_.Weak(), request, effective_timeout_ms, args.timeout_ms,
      timeout_clamped, started_at, std::move(render_opts), std::move(host),
      std::move(on_complete));
  active_sessions_.push_back(session);

  pike::ProcDriver::SpawnConfig spawn_cfg{};
  spawn_cfg.retain_output = false;
  spawn_cfg.stdin_pipe = true;
  spawn_cfg.merge_stderr = false;
  spawn_cfg.deadline =
      started_at + std::chrono::milliseconds{effective_timeout_ms};
  spawn_cfg.termination_grace = std::chrono::milliseconds{200};

  std::vector<std::string> argv{
      std::string{"/proc/self/exe"},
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
        .memory_limit_bytes = memory_limit_bytes,
        .max_stack_bytes = max_stack_bytes,
        .max_output_chars = worker_max_output_chars,
        .max_output_items = worker_max_output_items,
        .max_tool_calls = effective_max_calls,
        .callable_tools = std::move(callable_tools),
    };
    std::string payload = WriteHostStartScriptWire(start_msg);
    if (payload.empty()) {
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
