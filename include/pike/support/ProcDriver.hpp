#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike {

// Non-blocking child-process driver running on the single-threaded epoll
// reactor. Spawns children in their own session (process group), streams
// stdout/stderr incrementally up to a per-stream byte cap, enforces
// deadlines by killing the whole process group, and reaps exit statuses via
// pidfd readiness on the reactor thread, without worker threads or
// blocking waits. Failed spawns and destruction hand killed children to the
// reactor; if pidfd setup fails, timer-driven waitpid retries need no new
// descriptor. The reactor must continue to be pumped for reaping to finish.
// At reactor teardown only a non-blocking final reap is possible. A child
// still exiting can remain a zombie until another owner reaps it or the
// parent exits; SIGKILL does not guarantee prompt exit.
// See docs/adr/0001-single-threaded-epoll-reactor-and-nested-pump.md.
//
// All methods must be called from the reactor's single thread. Spawned
// operations resolve like any reactor operation: the returned OpId is passed
// to EventLoop::RunUntil(), and the completed Outcome is delivered through
// the exit callback and, when configured, the output callback fires with
// chunks as they arrive.
class ProcDriver {
 public:
  enum class Stream : std::uint8_t { kStdout = 0, kStderr = 1 };

  // kExited:    child reaped normally; `exit_code` is valid.
  // kSignaled:  child died from a signal; `term_signal` is valid.
  // kTimeout:   deadline expired; the process group was terminated and reaped.
  // kCancelled: Cancel() was requested; the process group was terminated and
  //             reaped.
  enum class ExitReason : std::uint8_t {
    kExited = 0,
    kSignaled,
    kTimeout,
    kCancelled,
  };

  struct Outcome {
    ExitReason reason{ExitReason::kExited};
    int exit_code{-1};   // WEXITSTATUS when reason == kExited, -1 otherwise.
    int term_signal{0};  // WTERMSIG when reason == kSignaled, 0 otherwise.
    std::string stdout_data{};
    std::string stderr_data{};
    bool stdout_truncated{false};
    bool stderr_truncated{false};
  };

  struct SpawnConfig {
    // Per-stream capture cap. Bytes beyond the cap are dropped and the
    // stream is flagged truncated, while the pipe keeps being drained so a
    // chatty child can never deadlock on a full pipe.
    std::size_t max_output_bytes{1u << 20};
    // When false, output chunks are delivered to OutputCallback but not
    // accumulated into Outcome::stdout_data/stderr_data. A long-lived
    // coprocess (e.g. an MCP stdio server) streams without ever hitting the
    // capture cap or growing the driver's memory.
    bool retain_output{true};
    // When true, the child's stdin is connected to a driver-owned
    // non-blocking pipe instead of /dev/null. Frames are written with
    // WriteStdin() and EOF is delivered with CloseStdin().
    bool stdin_pipe{false};
    // When set, the child exceeding this monotonic deadline is terminated
    // along with its process group (immediately with SIGKILL when
    // termination_grace <= 0ms, or with SIGTERM followed by SIGKILL after
    // termination_grace) and resolves with ExitReason::kTimeout.
    std::optional<EventLoop::Deadline> deadline{};
    // Optional grace window between SIGTERM and SIGKILL escalation when a
    // child times out or is cancelled. Default 0ms preserves immediate
    // SIGKILL semantics.
    EventLoop::Milliseconds termination_grace{0};
    // When set, the child chdirs into this directory before exec; a chdir
    // failure surfaces exactly like an exec failure (kSubprocessFailed with
    // the errno in sys_or_http_code).
    std::optional<std::string> working_directory{};
    // Environment variable overrides applied to the child's inherited
    // environment before exec. `env_unset` removes named keys first; `env_set`
    // then inserts or replaces each (key, value) pair.
    std::vector<std::pair<std::string, std::string>> env_set{};
    std::vector<std::string> env_unset{};
  };

  // Invoked on the reactor thread with each captured chunk as it arrives.
  // Once a stream hits its cap, later bytes are dropped and no further
  // chunks are delivered for that stream. The callback may re-enter the
  // driver (e.g. Cancel its own operation), but it must not destroy the
  // ProcDriver: the driver owns the dispatch currently executing the
  // callback.
  using OutputCallback =
      std::move_only_function<void(Stream stream, std::string_view data)>;
  // Invoked on the reactor thread exactly once with the final Outcome,
  // before the operation is marked complete.
  using ExitCallback =
      std::move_only_function<void(OpId op, const Outcome& outcome)>;
  // Invoked on the reactor thread when a previously backpressured stdin
  // write can make progress again. The callback should retry WriteStdin()
  // with the bytes it still owns; the registration is one-shot per
  // backpressure episode.
  using StdinWritableCallback = std::move_only_function<void(OpId op)>;

  explicit ProcDriver(EventLoop& loop);
  // Kills any in-flight children and closes their pipe descriptors without
  // waiting for exits; the reactor reaps the children asynchronously on
  // later dispatches. Keep pumping the reactor until cleanup completes;
  // teardown performs only a best-effort non-blocking reap.
  ~ProcDriver();

  ProcDriver(const ProcDriver&) = delete;
  ProcDriver& operator=(const ProcDriver&) = delete;
  ProcDriver(ProcDriver&&) = delete;
  ProcDriver& operator=(ProcDriver&&) = delete;

  // Spawns argv[0] with argv as its argument vector (no shell). The child's
  // stdin is connected to /dev/null unless SpawnConfig::stdin_pipe is set;
  // stdout/stderr are always streamed back.
  // Returns the reactor operation id, or a structured error (the child
  // failing to exec surfaces as ErrorCode::kSubprocessFailed). While
  // confirming the exec, Spawn drives the reactor through a nested pump so
  // timers and in-flight children stay responsive even if the kernel is slow
  // to load the child. Exceeding the internal bound abandons the child and
  // fails the spawn with ErrorCode::kTimeout; an exhausted nested-pump depth
  // (or a registration failure) propagates that error after killing the child
  // and handing reaping to the reactor.
  [[nodiscard]] Result<OpId> Spawn(std::vector<std::string> argv,
                                   SpawnConfig config, OutputCallback on_output,
                                   ExitCallback on_exit);

  // Requests termination of an in-flight child: signals its process group
  // (including orphaned group members that survived the leader) with SIGKILL
  // immediately when termination_grace <= 0ms, or SIGTERM followed by SIGKILL
  // escalation after termination_grace, and resolves the operation with
  // ExitReason::kCancelled once the child is reaped and its pipes drained.
  // Returns false when the operation is unknown or already terminating.
  [[nodiscard]] bool Cancel(OpId op) noexcept;

  // ---- stdin (spawned with SpawnConfig::stdin_pipe) ----

  // Writes as much of `data` as the non-blocking pipe accepts and returns
  // the accepted byte count (possibly 0 when the child is not reading fast
  // enough). The caller keeps the remainder and retries after the
  // StdinWritableCallback fires. A child that closed its stdin surfaces as
  // ErrorCode::kCancelled (never SIGPIPE); an unknown operation as
  // kNotFound; an operation spawned without stdin_pipe as kInvalidArgument.
  [[nodiscard]] Result<std::size_t> WriteStdin(OpId op, std::string_view data);

  // Registers (or replaces) the writable notification callback for a child
  // spawned with stdin_pipe. Invoked at most once per WriteStdin() that
  // stopped on backpressure; retrying WriteStdin() re-arms it.
  [[nodiscard]] Status SetStdinWritableCallback(OpId op,
                                                StdinWritableCallback callback);

  // Closes the child's stdin (EOF). Idempotent: closing an already closed or
  // absent stdin pipe is a no-op. Unknown operations fail with kNotFound.
  [[nodiscard]] Status CloseStdin(OpId op);

  // Cancels every in-flight child (honoring each child's termination_grace).
  // Returns how many operations were cancelled. Completions arrive through
  // the normal exit callbacks as the reactor reaps them.
  [[nodiscard]] std::size_t CancelAll() noexcept;

 private:
  struct Child;

  void DrainStream(OpId op, Stream stream);
  void OnStreamEof(OpId op, Stream stream);
  void OnStdinWritable(OpId op);
  // Registers EPOLLOUT while a write is blocked. Returns the registration
  // error when the descriptor cannot be armed.
  [[nodiscard]] Status ArmStdinWritable(OpId op);
  void CloseChildStdin(OpId op);
  void OnDeadline(OpId op);
  void BeginTermination(OpId op, ExitReason reason) noexcept;
  void OnGraceExpired(OpId op);
  void TryFinish(OpId op);
  void Finalize(OpId op);
  // Waits for the child's exec-status pipe to resolve: returns the child's
  // exec errno (0 when exec succeeded). Kills the child, abandons it to the
  // reactor for reaping, and returns an error if confirmation never
  // arrives.
  [[nodiscard]] Result<int> AwaitExecConfirmation(pid_t pid, int exec_read_fd,
                                                  int pidfd);

  EventLoop& loop_;
  // Owns the registered pipe/pidfd descriptors; keyed by reactor OpId.
  // Child is an incomplete type here; the destructor is out-of-line.
  std::unordered_map<OpId, std::unique_ptr<Child>> children_;
};

}  // namespace pike
