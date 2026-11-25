#include "PtySessionManager.hpp"

#include "BashOutput.hpp"
#include "BuiltinFileTools.hpp"
#include "OutputSpillover.hpp"
#include "ToolWireSchemas.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

namespace pty_wire {

struct ExecSummaryWire {
  std::string session_id{};
  std::string status{};
  std::optional<int> exit_code{};
  std::string output{};
};

struct ProcessListEntryWire {
  std::string session_id{};
  std::string status{};
  bool tty{true};
  std::optional<int> exit_code{};
  std::string command{};
  std::string workdir{};
};

struct ProcessListWire {
  std::vector<ProcessListEntryWire> sessions{};
};

}  // namespace pty_wire

namespace {

constexpr pike::EventLoop::Milliseconds kInteractiveOutputSettle{40};
constexpr std::size_t kTailRingBytes = 4096;
constexpr std::size_t kMaxPendingStdinBytes = std::size_t{256} * 1024;

pike::LinuxSandboxSpec BuildEffectiveSandboxSpec(
    const ToolPipeline::Config& config,
    std::optional<bool> allow_network_override) {
  pike::LinuxSandboxSpec spec = config.sandbox;
  if (spec.workspace_root.empty() && spec.readable_paths.empty()) {
    spec.workspace_root = config.workspace_root;
  }
  if (allow_network_override.has_value()) {
    spec.allow_network = *allow_network_override;
  }
  if (!config.artifacts_dir.empty()) {
    spec.writable_paths.push_back(config.artifacts_dir);
  }
  return spec;
}

std::string TailSnippet(std::string_view text,
                        std::size_t max_bytes = kTailRingBytes) {
  if (text.size() <= max_bytes) {
    return detail::SanitizeUtf8(text);
  }
  return detail::SanitizeUtf8(text.substr(text.size() - max_bytes));
}

void AppendTailRing(std::string& ring, std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  if (chunk.size() >= kTailRingBytes) {
    ring.assign(chunk.substr(chunk.size() - kTailRingBytes));
    return;
  }
  if (ring.size() + chunk.size() > kTailRingBytes) {
    const std::size_t drop = (ring.size() + chunk.size()) - kTailRingBytes;
    ring.erase(0, drop);
  }
  ring.append(chunk);
}

std::size_t IncompleteUtf8SuffixLength(std::string_view buf) noexcept {
  if (buf.empty()) {
    return 0;
  }
  const std::size_t max_back = std::min<std::size_t>(buf.size(), 3);
  for (std::size_t back = 1; back <= max_back; ++back) {
    const auto byte = static_cast<unsigned char>(buf[buf.size() - back]);
    if ((byte & 0x80U) == 0U) {
      return 0;
    }
    if ((byte & 0xC0U) == 0x80U) {
      continue;
    }
    std::size_t expected = 0;
    if ((byte & 0xE0U) == 0xC0U) {
      expected = 2;
    } else if ((byte & 0xF0U) == 0xE0U) {
      expected = 3;
    } else if ((byte & 0xF8U) == 0xF0U) {
      expected = 4;
    } else {
      return 0;
    }
    return back < expected ? back : 0;
  }
  return 0;
}

std::string FormatSessionOutcomeText(std::string_view session_id, bool running,
                                     int exit_code, std::string_view output) {
  std::string text;
  if (running) {
    text = "Session " + std::string{session_id} + " is running.\n";
  } else {
    text = "Session " + std::string{session_id} + " exited with code " +
           std::to_string(exit_code) + ".\n";
  }
  if (!output.empty()) {
    text += "Output:\n";
    text.append(output);
  }
  return text;
}

std::string EncodeSummaryJson(std::string_view session_id, bool running,
                              int exit_code, std::string_view output) {
  pty_wire::ExecSummaryWire wire{};
  wire.session_id = std::string{session_id};
  wire.status = running ? "running" : "exited";
  if (!running) {
    wire.exit_code = exit_code;
  }
  wire.output = std::string{output};
  std::string json;
  if (glz::write_json(wire, json)) {
    return "{}";
  }
  return json;
}

}  // namespace

struct PtySessionManager::Impl
    : std::enable_shared_from_this<PtySessionManager::Impl> {
  struct SessionEntry {
    std::string session_id{};
    std::string command{};
    std::string workdir{};
    bool tty{true};
    bool running{true};
    bool backgrounded{false};
    bool explicitly_killed{false};
    int exit_code{-1};
    pike::OpId proc_op{0};
    std::size_t max_buffer_bytes{1U << 20};
    std::string buffer{};
    std::string tail_ring{};
    std::string pending_stdin{};

    // Active foreground waiter (`exec_command` or `write_stdin`)
    std::uint64_t waiter_token{0};
    bool has_waiter{false};
    bool wake_on_output{false};
    pike::OpId yield_timer_op{0};
    pike::OpId settle_timer_op{0};
    std::move_only_function<void()> on_wait_satisfied{};
  };

  pike::EventLoop& loop;
  pike::ProcDriver procs;
  std::uint64_t next_seq{1};
  std::uint64_t next_waiter_token{1};
  std::map<std::string, std::shared_ptr<SessionEntry>> sessions{};
  ToolPipeline::BackgroundProcessObserver latest_bg_observer{};

  explicit Impl(pike::EventLoop& l) : loop(l), procs(l) {}

  [[nodiscard]] std::vector<BackgroundProcessInfo> SnapshotActiveBackground()
      const {
    std::vector<BackgroundProcessInfo> list;
    for (const auto& [id, s] : sessions) {
      (void)id;
      if (!s->backgrounded || !s->running) {
        continue;
      }
      list.push_back(BackgroundProcessInfo{
          .session_id = s->session_id,
          .command = s->command,
          .workdir = s->workdir,
          .tty = s->tty,
          .running = s->running,
          .exit_code = s->exit_code,
      });
    }
    return list;
  }

  void NotifyBackgroundObserver(
      const ToolPipeline::BackgroundProcessObserver& cfg_obs,
      const std::optional<BackgroundProcessCompletion>& completed) {
    if (cfg_obs) {
      latest_bg_observer = cfg_obs;
    }
    if (latest_bg_observer) {
      latest_bg_observer(SnapshotActiveBackground(), completed);
    }
  }

  void CancelWaiterTimers(SessionEntry& s) {
    if (s.yield_timer_op != 0) {
      (void)loop.CancelTimer(s.yield_timer_op);
      s.yield_timer_op = 0;
    }
    if (s.settle_timer_op != 0) {
      (void)loop.CancelTimer(s.settle_timer_op);
      s.settle_timer_op = 0;
    }
  }

  void TriggerWaiter(SessionEntry& s) {
    if (!s.has_waiter) {
      return;
    }
    s.has_waiter = false;
    s.wake_on_output = false;
    CancelWaiterTimers(s);
    auto cb = std::move(s.on_wait_satisfied);
    if (cb) {
      cb();
    }
  }

  void FlushPendingStdin(SessionEntry& s) {
    if (!s.running || s.proc_op == 0 || s.pending_stdin.empty()) {
      return;
    }
    auto res = procs.WriteStdin(s.proc_op, s.pending_stdin);
    if (!res.has_value()) {
      s.pending_stdin.clear();
      return;
    }
    s.pending_stdin.erase(0, *res);
  }

  void OnOutput(const std::shared_ptr<SessionEntry>& s,
                pike::ProcDriver::Stream stream, std::string_view chunk,
                const ToolPipeline::OutputObserver& output_observer,
                std::string_view active_call_id,
                std::string_view active_tool_name) {
    if (chunk.empty()) {
      return;
    }
    AppendTailRing(s->tail_ring, chunk);
    if (s->buffer.size() < s->max_buffer_bytes) {
      const std::size_t room = s->max_buffer_bytes - s->buffer.size();
      s->buffer.append(chunk.substr(0, std::min(room, chunk.size())));
    }
    if (s->has_waiter && output_observer && !active_call_id.empty()) {
      output_observer(ToolOutputChunk{
          .tool_call_id = std::string{active_call_id},
          .tool_name = std::string{active_tool_name},
          .stream = stream == pike::ProcDriver::Stream::kStdout
                        ? ToolOutputStream::kStdout
                        : ToolOutputStream::kStderr,
          .text = std::string{chunk},
      });
    }
    if (s->has_waiter && s->wake_on_output) {
      if (s->settle_timer_op != 0) {
        (void)loop.CancelTimer(s->settle_timer_op);
      }
      std::weak_ptr<Impl> weak_self = shared_from_this();
      const std::uint64_t tok = s->waiter_token;
      s->settle_timer_op = loop.ScheduleTimerAfter(
          kInteractiveOutputSettle, [weak_self, s, tok]() {
            auto self = weak_self.lock();
            if (!self || !s->has_waiter || s->waiter_token != tok) {
              return;
            }
            s->settle_timer_op = 0;
            self->TriggerWaiter(*s);
          });
    }
  }

  void OnExit(const std::shared_ptr<SessionEntry>& s,
              const pike::ProcDriver::Outcome& outcome) {
    s->running = false;
    s->proc_op = 0;
    s->pending_stdin.clear();
    if (outcome.reason == pike::ProcDriver::ExitReason::kExited) {
      s->exit_code = outcome.exit_code;
    } else if (outcome.reason == pike::ProcDriver::ExitReason::kSignaled) {
      s->exit_code = 128 + outcome.term_signal;
    } else {
      s->exit_code = -1;
    }

    const bool was_waiting = s->has_waiter;
    if (was_waiting) {
      TriggerWaiter(*s);
    }

    if (s->backgrounded) {
      std::optional<BackgroundProcessCompletion> comp{};
      if (!s->explicitly_killed && !was_waiting) {
        const std::string_view tail_src = !s->buffer.empty()
                                              ? std::string_view{s->buffer}
                                              : std::string_view{s->tail_ring};
        comp = BackgroundProcessCompletion{
            .session_id = s->session_id,
            .command = s->command,
            .exit_code = s->exit_code,
            .output_tail = TailSnippet(tail_src),
        };
      }
      NotifyBackgroundObserver({}, comp);
    }
  }

  std::string ConsumeIncrementalOutput(SessionEntry& s) {
    if (s.buffer.empty()) {
      return {};
    }
    const std::size_t keep_tail =
        s.running ? IncompleteUtf8SuffixLength(s.buffer) : 0;
    const std::size_t take_bytes = s.buffer.size() - keep_tail;
    if (take_bytes == 0) {
      return {};
    }
    std::string chunk =
        detail::SanitizeUtf8(std::string_view{s.buffer}.substr(0, take_bytes));
    s.buffer.erase(0, take_bytes);
    return chunk;
  }
};

PtySessionManager::PtySessionManager(pike::EventLoop& loop)
    : impl_(std::make_shared<Impl>(loop)) {}

PtySessionManager::~PtySessionManager() { CancelAllBackground(); }

void PtySessionManager::CancelAllBackground() noexcept {
  if (!impl_) {
    return;
  }
  for (auto& [id, s] : impl_->sessions) {
    (void)id;
    s->explicitly_killed = true;
    impl_->CancelWaiterTimers(*s);
    s->has_waiter = false;
    s->on_wait_satisfied = {};
    if (s->running && s->proc_op != 0) {
      (void)impl_->procs.Cancel(s->proc_op);
      s->running = false;
      s->proc_op = 0;
    }
  }
  impl_->sessions.clear();
}

std::vector<BackgroundProcessInfo> PtySessionManager::ListBackgroundProcesses()
    const {
  return impl_->SnapshotActiveBackground();
}

pike::AsyncOp PtySessionManager::StartExecCommand(
    const ToolCallRequest& request, const detail::ExecCommandArgs& args,
    const std::string& resolved_workdir, const ToolPipeline::Config& config,
    const BashSessionEnv& bash_env,
    std::move_only_function<void(ToolOutcome)> on_complete) {
  if (config.background_process_observer) {
    impl_->latest_bg_observer = config.background_process_observer;
  }

  auto entry = std::make_shared<Impl::SessionEntry>();
  entry->session_id = "proc-" + std::to_string(impl_->next_seq++);
  entry->command = args.cmd;
  entry->workdir = resolved_workdir;
  entry->tty = args.tty;
  entry->max_buffer_bytes = config.max_output_bytes;

  pike::ProcDriver::SpawnConfig spawn_cfg{};
  spawn_cfg.max_output_bytes = config.max_output_bytes;
  spawn_cfg.retain_output = false;
  spawn_cfg.working_directory = resolved_workdir;
  spawn_cfg.allocate_pty = args.tty;
  spawn_cfg.stdin_pipe = !args.tty;
  detail::ApplyBashSessionEnv(spawn_cfg, bash_env);
  if (args.tty && std::getenv("TERM") == nullptr) {
    spawn_cfg.env_set.emplace_back("TERM", "xterm-256color");
  }
  if (config.sandbox.enabled) {
    spawn_cfg.sandbox =
        BuildEffectiveSandboxSpec(config, args.sandbox_allow_network);
  }

  auto shared_cb = std::make_shared<std::move_only_function<void(ToolOutcome)>>(
      std::move(on_complete));
  auto call_done = std::make_shared<bool>(false);
  const ToolPipeline::OutputObserver out_obs = config.output_observer;
  std::weak_ptr<Impl> weak_impl = impl_;

  auto spawned = impl_->procs.Spawn(
      {"/bin/sh", "-c", args.cmd}, std::move(spawn_cfg),
      [weak_impl, entry, out_obs, call_done, call_id = request.id,
       tool_name = request.name](pike::ProcDriver::Stream stream,
                                 std::string_view data) {
        if (auto self = weak_impl.lock()) {
          self->OnOutput(entry, stream, data, out_obs,
                         *call_done ? std::string_view{} : call_id, tool_name);
        }
      },
      [weak_impl, entry](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        if (auto self = weak_impl.lock()) {
          self->OnExit(entry, outcome);
        }
      });

  if (!spawned.has_value()) {
    *call_done = true;
    if (*shared_cb) {
      (*shared_cb)(detail::FailOutcome(request, spawned.error()));
    }
    return {};
  }

  entry->proc_op = *spawned;
  (void)impl_->procs.SetStdinWritableCallback(
      entry->proc_op, [weak_impl, entry](pike::OpId) {
        if (auto self = weak_impl.lock()) {
          self->FlushPendingStdin(*entry);
        }
      });
  impl_->sessions.emplace(entry->session_id, entry);

  const std::string session_id_env = bash_env.session_id;
  // Outer op of the async waiter path: completes after the tool callback,
  // whether the yield elapses, output wakes the waiter, or the call cancels.
  pike::EventLoop* loop = &impl_->loop;
  auto call_op = std::make_shared<pike::OpId>(0);

  auto finish_exec = [weak_impl, entry, request, cfg_snapshot = config,
                      session_id_env, shared_cb, call_done, loop, call_op]() {
    if (*call_done) {
      return;
    }
    *call_done = true;
    auto self = weak_impl.lock();
    if (!self) {
      return;
    }
    const std::string output = self->ConsumeIncrementalOutput(*entry);
    const bool still_running = entry->running;
    const int exit_code = entry->exit_code;
    const std::string sid = entry->session_id;

    if (still_running) {
      entry->backgrounded = true;
      self->NotifyBackgroundObserver(cfg_snapshot.background_process_observer,
                                     std::nullopt);
    } else {
      self->sessions.erase(sid);
    }

    std::string text =
        FormatSessionOutcomeText(sid, still_running, exit_code, output);
    ToolOutcome outcome = detail::OkOutcome(request, std::move(text));
    outcome.structured_json =
        EncodeSummaryJson(sid, still_running, exit_code, output);
    detail::MaybeSpillToolOutput(outcome, outcome.content, cfg_snapshot,
                                 session_id_env);
    if (*shared_cb) {
      auto cb = std::move(*shared_cb);
      cb(std::move(outcome));
    }
    if (*call_op != 0) {
      loop->Complete(*call_op);
    }
  };

  if (!entry->running || args.yield_time_ms == 0) {
    finish_exec();
    return {};
  }

  const std::uint64_t tok = impl_->next_waiter_token++;
  entry->waiter_token = tok;
  entry->has_waiter = true;
  entry->wake_on_output = false;
  entry->on_wait_satisfied = std::move(finish_exec);
  entry->yield_timer_op = impl_->loop.ScheduleTimerAfter(
      pike::EventLoop::Milliseconds{static_cast<std::int64_t>(
          std::min<std::uint64_t>(args.yield_time_ms, 3'600'000ULL))},
      [weak_impl, entry, tok]() {
        auto self = weak_impl.lock();
        if (!self || !entry->has_waiter || entry->waiter_token != tok) {
          return;
        }
        entry->yield_timer_op = 0;
        self->TriggerWaiter(*entry);
      });

  *call_op = loop->CreateOp();
  return pike::AsyncOp{
      .op = *call_op,
      .cancel =
          [weak_impl, entry, tok, request, shared_cb, call_done, loop,
           call_op]() {
            if (*call_done) {
              return;
            }
            *call_done = true;
            if (auto self = weak_impl.lock()) {
              if (entry->waiter_token == tok) {
                entry->has_waiter = false;
                entry->on_wait_satisfied = {};
                self->CancelWaiterTimers(*entry);
              }
              entry->explicitly_killed = true;
              if (entry->running && entry->proc_op != 0) {
                (void)self->procs.Cancel(entry->proc_op);
                entry->running = false;
                entry->proc_op = 0;
              }
              self->sessions.erase(entry->session_id);
            }
            if (*shared_cb) {
              auto cb = std::move(*shared_cb);
              cb(detail::FailOutcome(
                  request, pike::MakeError(pike::ErrorCode::kCancelled,
                                           "Operation aborted")));
            }
            loop->Complete(*call_op);
          },
  };
}

pike::AsyncOp PtySessionManager::StartWriteStdin(
    const ToolCallRequest& request, const detail::WriteStdinArgs& args,
    const ToolPipeline::Config& config, const BashSessionEnv& bash_env,
    std::move_only_function<void(ToolOutcome)> on_complete) {
  if (config.background_process_observer) {
    impl_->latest_bg_observer = config.background_process_observer;
  }

  const auto it = impl_->sessions.find(args.session_id);
  if (it == impl_->sessions.end()) {
    if (on_complete) {
      on_complete(detail::FailOutcome(
          request, pike::MakeError(pike::ErrorCode::kNotFound,
                                   "write_stdin: unknown session_id '" +
                                       args.session_id + "'")));
    }
    return {};
  }

  const std::shared_ptr<Impl::SessionEntry> entry = it->second;
  if (entry->has_waiter) {
    if (on_complete) {
      on_complete(detail::FailOutcome(
          request, pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                   "write_stdin: session '" + args.session_id +
                                       "' already has an active wait")));
    }
    return {};
  }

  if (entry->running && !args.chars.empty()) {
    impl_->FlushPendingStdin(*entry);
    if (args.chars.size() > kMaxPendingStdinBytes ||
        entry->pending_stdin.size() + args.chars.size() >
            kMaxPendingStdinBytes) {
      if (on_complete) {
        on_complete(detail::FailOutcome(
            request,
            pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                "write_stdin: pending stdin buffer exceeded 256 KiB limit")));
      }
      return {};
    }
    entry->pending_stdin.append(args.chars);
    impl_->FlushPendingStdin(*entry);
  }

  auto shared_cb = std::make_shared<std::move_only_function<void(ToolOutcome)>>(
      std::move(on_complete));
  auto call_done = std::make_shared<bool>(false);
  std::weak_ptr<Impl> weak_impl = impl_;
  const std::string session_id_env = bash_env.session_id;

  // Outer op of the async waiter path: completes after the tool callback,
  // whether the yield elapses, output wakes the waiter, or the call cancels.
  pike::EventLoop* loop = &impl_->loop;
  auto call_op = std::make_shared<pike::OpId>(0);

  auto finish_write = [weak_impl, entry, request, cfg_snapshot = config,
                       session_id_env, shared_cb, call_done, loop, call_op]() {
    if (*call_done) {
      return;
    }
    *call_done = true;
    auto self = weak_impl.lock();
    if (!self) {
      return;
    }
    const std::string output = self->ConsumeIncrementalOutput(*entry);
    const bool still_running = entry->running;
    const int exit_code = entry->exit_code;
    const std::string sid = entry->session_id;

    if (!still_running) {
      self->sessions.erase(sid);
      self->NotifyBackgroundObserver(cfg_snapshot.background_process_observer,
                                     std::nullopt);
    }

    std::string text =
        FormatSessionOutcomeText(sid, still_running, exit_code, output);
    ToolOutcome outcome = detail::OkOutcome(request, std::move(text));
    outcome.structured_json =
        EncodeSummaryJson(sid, still_running, exit_code, output);
    detail::MaybeSpillToolOutput(outcome, outcome.content, cfg_snapshot,
                                 session_id_env);
    if (*shared_cb) {
      auto cb = std::move(*shared_cb);
      cb(std::move(outcome));
    }
    if (*call_op != 0) {
      loop->Complete(*call_op);
    }
  };

  if (!entry->running || args.yield_time_ms == 0) {
    finish_write();
    return {};
  }

  const std::uint64_t tok = impl_->next_waiter_token++;
  entry->waiter_token = tok;
  entry->has_waiter = true;
  entry->wake_on_output = true;
  entry->on_wait_satisfied = std::move(finish_write);
  entry->yield_timer_op = impl_->loop.ScheduleTimerAfter(
      pike::EventLoop::Milliseconds{static_cast<std::int64_t>(
          std::min<std::uint64_t>(args.yield_time_ms, 3'600'000ULL))},
      [weak_impl, entry, tok]() {
        auto self = weak_impl.lock();
        if (!self || !entry->has_waiter || entry->waiter_token != tok) {
          return;
        }
        entry->yield_timer_op = 0;
        self->TriggerWaiter(*entry);
      });

  *call_op = loop->CreateOp();
  return pike::AsyncOp{
      .op = *call_op,
      .cancel =
          [weak_impl, entry, tok, request, shared_cb, call_done, loop,
           call_op]() {
            if (*call_done) {
              return;
            }
            *call_done = true;
            if (auto self = weak_impl.lock()) {
              if (entry->waiter_token == tok) {
                entry->has_waiter = false;
                entry->on_wait_satisfied = {};
                self->CancelWaiterTimers(*entry);
              }
            }
            if (*shared_cb) {
              auto cb = std::move(*shared_cb);
              cb(detail::FailOutcome(
                  request, pike::MakeError(pike::ErrorCode::kCancelled,
                                           "Operation aborted")));
            }
            loop->Complete(*call_op);
          },
  };
}

ToolOutcome PtySessionManager::ExecuteManageProcess(
    const ToolCallRequest& request, const detail::ManageProcessArgs& args,
    const ToolPipeline::Config& config) {
  if (config.background_process_observer) {
    impl_->latest_bg_observer = config.background_process_observer;
  }

  if (args.action == detail::ManageProcessAction::kList) {
    pty_wire::ProcessListWire list_wire{};
    std::string text;
    if (impl_->sessions.empty()) {
      text = "No managed process sessions.";
    } else {
      for (const auto& [id, s] : impl_->sessions) {
        (void)id;
        pty_wire::ProcessListEntryWire item{};
        item.session_id = s->session_id;
        item.status = s->running ? "running" : "exited";
        item.tty = s->tty;
        if (!s->running) {
          item.exit_code = s->exit_code;
        }
        item.command = s->command;
        item.workdir = s->workdir;
        list_wire.sessions.push_back(item);

        if (!text.empty()) {
          text.push_back('\n');
        }
        text += s->session_id + " [" + item.status +
                (s->tty ? ", tty" : ", pipe") + "] " + s->command;
      }
    }
    ToolOutcome out = detail::OkOutcome(request, std::move(text));
    std::string json;
    if (!glz::write_json(list_wire, json)) {
      out.structured_json = std::move(json);
    }
    return out;
  }

  const std::string sid = args.session_id.value_or("");
  const auto it = impl_->sessions.find(sid);
  if (it == impl_->sessions.end()) {
    return detail::FailOutcome(
        request,
        pike::MakeError(pike::ErrorCode::kNotFound,
                        "manage_process: unknown session_id '" + sid + "'"));
  }
  const std::shared_ptr<Impl::SessionEntry> entry = it->second;

  if (args.action == detail::ManageProcessAction::kResize) {
    if (!entry->running || entry->proc_op == 0) {
      return detail::FailOutcome(
          request, pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                   "manage_process: session '" + sid +
                                       "' is no longer running"));
    }
    const Status st = impl_->procs.ResizePty(
        entry->proc_op, args.cols.value_or(120), args.rows.value_or(40));
    if (!st.has_value()) {
      return detail::FailOutcome(request, st.error());
    }
    return detail::OkOutcome(request,
                             "Resized PTY session " + sid + " to " +
                                 std::to_string(args.cols.value_or(120)) + "x" +
                                 std::to_string(args.rows.value_or(40)) + ".");
  }

  // Action: kill
  entry->explicitly_killed = true;
  if (entry->running && entry->proc_op != 0) {
    (void)impl_->procs.SendSignal(entry->proc_op, SIGTERM);
    (void)impl_->procs.Cancel(entry->proc_op);
    entry->running = false;
    entry->proc_op = 0;
  }
  impl_->sessions.erase(it);
  impl_->NotifyBackgroundObserver(config.background_process_observer,
                                  std::nullopt);
  return detail::OkOutcome(request, "Killed process session " + sid + ".");
}

}  // namespace pike::tools
