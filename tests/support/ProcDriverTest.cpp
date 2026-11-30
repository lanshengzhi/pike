#include <doctest/doctest.h>

#include "pike/support/ProcDriver.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <unistd.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using pike::EventLoop;
using pike::ProcDriver;
using namespace std::chrono_literals;

struct Captured {
  ProcDriver::Outcome outcome{};
  bool finished{false};
  int exit_callback_count{0};
};

ProcDriver::ExitCallback CaptureExit(Captured& captured) {
  return [&captured](pike::OpId, const ProcDriver::Outcome& outcome) {
    captured.outcome = outcome;
    captured.finished = true;
    ++captured.exit_callback_count;
  };
}

// A killed grandchild outlives its parent as a zombie until init reaps it,
// so "kill(pid, 0) fails" is not a reliable death check there. Treat a
// missing /proc entry (fully reaped) or state Z/X (dead, awaiting reap) as
// "not alive"; anything else means the process is still running.
bool ProcessIsNotAlive(long pid) {
  const std::string path =
      std::string("/proc/") + std::to_string(pid) + "/stat";
  FILE* file = std::fopen(path.c_str(), "re");
  if (file == nullptr) {
    return true;
  }
  char buffer[512];
  const std::size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  std::fclose(file);
  buffer[n] = '\0';
  const char* rparen = std::strrchr(buffer, ')');
  if (rparen == nullptr || rparen[1] == '\0' || rparen[2] == '\0') {
    return true;
  }
  return rparen[2] == 'Z' || rparen[2] == 'X';
}

// SIGKILL is delivered to every group member, but an orphaned victim
// finishes its exit path (and stays visible in /proc, possibly in state R)
// on its own schedule; under load that can take milliseconds. Poll until
// the process is gone or the grace window expires.
bool WaitProcessNotAlive(long pid, std::chrono::milliseconds grace) {
  const auto deadline = std::chrono::steady_clock::now() + grace;
  while (true) {
    if (ProcessIsNotAlive(pid)) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return ProcessIsNotAlive(pid);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

long CountOpenFds() {
  DIR* dir = opendir("/proc/self/fd");
  if (dir == nullptr) {
    return -1;
  }
  long count = 0;
  while (dirent* entry = readdir(dir)) {
    if (entry->d_name[0] == '.') {
      continue;
    }
    ++count;
  }
  closedir(dir);
  return count;
}

// Reaping is reactor-owned: a killed child becomes reapable only when the
// reactor observes the pidfd on some later dispatch. This process is the
// child's parent, so waitpid(-1, WNOHANG) is the ground truth: it reports
// a pid while the child is still un-reaped (zombie or still exiting) and
// fails with ECHILD once the child is gone. (ECHILD cannot be spoofed by a
// still-running child: waitpid only returns it when the process has no
// children at all.) Between beats the reactor gets first refusal at the
// reap; a beat that beats the kernel to the exit reaps the child itself,
// which the reaper observes as ECHILD and cleans up from on the next
// dispatch.
void PumpUntilChildrenReaped(EventLoop& loop) {
  int status = 0;
  for (int beat = 0; beat < 100; ++beat) {
    errno = 0;
    const pid_t reaped = waitpid(-1, &status, WNOHANG);
    if (reaped == -1 && errno == ECHILD) {
      break;
    }
    const pike::OpId done = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 5ms,
                             [&loop, done] { loop.Complete(done); });
    (void)loop.RunUntil(done, EventLoop::Now() + 1s);
  }
  // One unconditional beat so a reaper that observed ECHILD (test-side
  // steal) or a just-exited child can self-clean on a real dispatch.
  const pike::OpId done = loop.CreateOp();
  (void)loop.ScheduleTimer(EventLoop::Now() + 5ms,
                           [&loop, done] { loop.Complete(done); });
  (void)loop.RunUntil(done, EventLoop::Now() + 1s);
}

}  // namespace

TEST_CASE("ProcDriver captures exit status and separates stdout from stderr") {
  EventLoop loop;
  ProcDriver procs(loop);

  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c", "printf 'hello-out'; printf 'hello-err' >&2; exit 7"},
      {}, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());
  CHECK(!captured.finished);

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.exit_callback_count == 1);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 7);
  CHECK(captured.outcome.stdout_data == "hello-out");
  CHECK(captured.outcome.stderr_data == "hello-err");
  CHECK(!captured.outcome.stdout_truncated);
  CHECK(!captured.outcome.stderr_truncated);
}

TEST_CASE("ProcDriver continuous output flood cannot starve timers") {
  EventLoop loop;
  ProcDriver procs(loop);

  // `yes` keeps the stdout pipe permanently full: an unbounded drain would
  // never hand control back to the reactor and the deadline timer would
  // never fire. A bounded drain yields between dispatches, so the timer
  // fires mid-flood and the cancellation it triggers tears the child down.
  ProcDriver::SpawnConfig config;
  config.max_output_bytes = 4096;

  Captured captured;
  const auto spawn =
      procs.Spawn({"/usr/bin/yes"}, config, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());

  bool timer_fired = false;
  (void)loop.ScheduleTimer(EventLoop::Now() + 100ms, [&] {
    timer_fired = true;
    CHECK(procs.Cancel(*spawn));
  });

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  CHECK(timer_fired);
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
  CHECK(captured.exit_callback_count == 1);
  CHECK(captured.outcome.stdout_truncated);
}

TEST_CASE("ProcDriver streams concurrent children while timers keep firing") {
  EventLoop loop;
  ProcDriver procs(loop);
  const auto base = EventLoop::Now();

  // Event log lets the test assert ordering without wall-clock flakiness:
  // the timer must fire between the first and last chunks of a child whose
  // writes are separated by long sleeps.
  std::vector<std::string> events;
  (void)loop.ScheduleTimer(base + 80ms,
                           [&events] { events.push_back("timer"); });

  Captured captured_a;
  const auto stream_a = procs.Spawn(
      {"/bin/sh", "-c",
       "printf 'a1'; sleep 0.2; printf 'a2'; sleep 0.2; printf 'a3'"},
      {},
      [&events](ProcDriver::Stream stream, std::string_view data) {
        events.push_back(std::string(stream == ProcDriver::Stream::kStdout
                                         ? "A-out:"
                                         : "A-err:") +
                         std::string(data));
      },
      CaptureExit(captured_a));
  REQUIRE(stream_a.has_value());

  Captured captured_b;
  const auto stream_b = procs.Spawn(
      {"/bin/sh", "-c",
       "printf 'b1' >&2; sleep 0.1; printf 'b2'; printf 'b3' >&2; exit 5"},
      {},
      [&events](ProcDriver::Stream stream, std::string_view data) {
        events.push_back(std::string(stream == ProcDriver::Stream::kStdout
                                         ? "B-out:"
                                         : "B-err:") +
                         std::string(data));
      },
      CaptureExit(captured_b));
  REQUIRE(stream_b.has_value());

  // Child A takes ~400ms total; the 80ms timer must fire mid-stream.
  const pike::Status st_a = loop.RunUntil(*stream_a, base + 5s);
  REQUIRE(st_a.has_value());
  const pike::Status st_b = loop.RunUntil(*stream_b, base + 5s);
  REQUIRE(st_b.has_value());

  auto find_event = [&events](std::string_view needle) {
    for (std::size_t i = 0; i < events.size(); ++i) {
      if (events[i] == needle) {
        return static_cast<long>(i);
      }
    }
    return -1L;
  };
  const long first_a = find_event("A-out:a1");
  const long last_a = find_event("A-out:a3");
  const long timer_at = find_event("timer");
  CHECK(first_a >= 0);
  CHECK(last_a >= 0);
  CHECK(timer_at > first_a);
  CHECK(timer_at < last_a);

  // Both children resolve independently with their own exit outcomes.
  REQUIRE(captured_a.finished);
  CHECK(captured_a.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured_a.outcome.exit_code == 0);
  CHECK(captured_a.outcome.stdout_data == "a1a2a3");
  CHECK(captured_a.outcome.stderr_data.empty());

  REQUIRE(captured_b.finished);
  CHECK(captured_b.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured_b.outcome.exit_code == 5);
  CHECK(captured_b.outcome.stdout_data == "b2");
  CHECK(captured_b.outcome.stderr_data == "b1b3");

  // Completed operations reject cancellation.
  CHECK(!procs.Cancel(*stream_a));
  CHECK(!procs.Cancel(*stream_b));
}

TEST_CASE(
    "ProcDriver truncates at the byte cap without deadlocking the child") {
  EventLoop loop;
  ProcDriver procs(loop);

  // Each stream emits 100000 deterministic bytes ('O' x 100000 on stdout,
  // 'E' x 100000 on stderr). The independent expected prefixes are plain
  // literals, not derived from the driver's chunking.
  constexpr std::size_t kCap = 4096;
  ProcDriver::SpawnConfig config;
  config.max_output_bytes = kCap;

  std::size_t callback_stdout_bytes = 0;
  std::size_t callback_stderr_bytes = 0;
  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c",
       "awk 'BEGIN{for(i=0;i<100000;i++)printf \"O\"}'; "
       "awk 'BEGIN{for(i=0;i<100000;i++)printf \"E\"}' >&2"},
      config,
      [&](ProcDriver::Stream stream, std::string_view data) {
        if (stream == ProcDriver::Stream::kStdout) {
          callback_stdout_bytes += data.size();
        } else {
          callback_stderr_bytes += data.size();
        }
      },
      CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  // Completing at all proves the pipes kept draining: a stalled reader
  // would wedge the child and blow the 5s pump deadline.
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);

  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 0);
  CHECK(captured.outcome.stdout_data.size() == kCap);
  CHECK(captured.outcome.stdout_data == std::string(kCap, 'O'));
  CHECK(captured.outcome.stdout_truncated);
  CHECK(captured.outcome.stderr_data.size() == kCap);
  CHECK(captured.outcome.stderr_data == std::string(kCap, 'E'));
  CHECK(captured.outcome.stderr_truncated);

  // The callback saw exactly the capped bytes - nothing beyond the cap.
  CHECK(callback_stdout_bytes == kCap);
  CHECK(callback_stderr_bytes == kCap);
}

TEST_CASE(
    "ProcDriver kills the process group and resolves kTimeout on deadline") {
  EventLoop loop;
  ProcDriver procs(loop);

  // The shell echoes its own pid and a backgrounded grandchild's pid, then
  // waits. The driver session-leads the shell, so the grandchild shares the
  // shell's process group; both must die when the deadline expires.
  ProcDriver::SpawnConfig config;
  config.deadline = EventLoop::Now() + 200ms;

  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/sh", "-c", "echo $$; sleep 60 & echo $!; wait"},
                  config, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);

  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kTimeout);
  CHECK(captured.outcome.exit_code == -1);

  // Parse the two pids the child printed before being killed.
  const std::string& out = captured.outcome.stdout_data;
  const std::size_t newline = out.find('\n');
  REQUIRE(newline != std::string::npos);
  const std::size_t newline2 = out.find('\n', newline + 1);
  REQUIRE(newline2 != std::string::npos);
  const long shell_pid = std::atol(out.substr(0, newline).c_str());
  const long grandchild_pid =
      std::atol(out.substr(newline + 1, newline2 - newline - 1).c_str());
  REQUIRE(shell_pid > 1);
  REQUIRE(grandchild_pid > 1);

  // Both the group leader and the grandchild in its process group are gone.
  // The driver reaps the leader itself; the orphaned grandchild finishes
  // its exit path on its own schedule, so allow a grace window there.
  errno = 0;
  const int kill_result = kill(static_cast<pid_t>(shell_pid), 0);
  const int kill_errno = errno;
  CHECK(kill_result == -1);
  CHECK(kill_errno == ESRCH);
  CHECK(WaitProcessNotAlive(grandchild_pid, 2s));

  // Reap completed: cancellation is a no-op.
  CHECK(!procs.Cancel(*spawn));
}

TEST_CASE(
    "ProcDriver cancellation kills an orphaned group after the leader is "
    "reaped") {
  EventLoop loop;
  ProcDriver procs(loop);

  // The leader backgrounds a same-group grandchild, prints its pid, and
  // exits at once. The driver reaps the leader within milliseconds while
  // the orphaned grandchild keeps running and holds the stdout pipe open.
  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/sh", "-c", "(sleep 60) & echo $!; exit 0"}, {}, {},
                  CaptureExit(captured));
  REQUIRE(spawn.has_value());

  (void)loop.ScheduleTimer(EventLoop::Now() + 100ms,
                           [&] { CHECK(procs.Cancel(*spawn)); });

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
  CHECK(captured.exit_callback_count == 1);

  const long grandchild_pid = std::atol(captured.outcome.stdout_data.c_str());
  REQUIRE(grandchild_pid > 1);
  // The orphaned victim finishes its exit path on its own schedule; allow
  // a grace window instead of racing the reap.
  CHECK(WaitProcessNotAlive(grandchild_pid, 2s));
}

TEST_CASE(
    "ProcDriver deadline kills an orphaned group after the leader is reaped") {
  EventLoop loop;
  ProcDriver procs(loop);

  // Same orphaned-group shape as the cancellation case, but the kill must
  // come from the deadline timer after the leader was already reaped.
  ProcDriver::SpawnConfig config;
  config.deadline = EventLoop::Now() + 200ms;

  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/sh", "-c", "(sleep 60) & echo $!; exit 0"}, config, {},
                  CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kTimeout);
  CHECK(captured.exit_callback_count == 1);

  const long grandchild_pid = std::atol(captured.outcome.stdout_data.c_str());
  REQUIRE(grandchild_pid > 1);
  CHECK(WaitProcessNotAlive(grandchild_pid, 2s));
}

TEST_CASE("ProcDriver reports signal death with the terminating signal") {
  EventLoop loop;
  ProcDriver procs(loop);

  Captured captured;
  const auto spawn = procs.Spawn({"/bin/sh", "-c", "kill -9 $$"}, {}, {},
                                 CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kSignaled);
  CHECK(captured.outcome.term_signal == SIGKILL);
  CHECK(captured.outcome.exit_code == -1);
}

TEST_CASE(
    "ProcDriver explicit cancellation kills the child and releases all "
    "descriptors") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();
  REQUIRE(fds_before >= 0);

  Captured captured;
  const auto spawn = procs.Spawn({"/bin/sh", "-c", "echo $$; sleep 60"}, {}, {},
                                 CaptureExit(captured));
  REQUIRE(spawn.has_value());

  bool cancel_result = false;
  bool cancel_result_valid = false;
  (void)loop.ScheduleTimer(EventLoop::Now() + 50ms, [&] {
    cancel_result = procs.Cancel(*spawn);
    cancel_result_valid = true;
  });

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  CHECK(cancel_result_valid);
  CHECK(cancel_result);

  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
  CHECK(captured.outcome.exit_code == -1);
  CHECK(!procs.Cancel(*spawn));

  // The driver reaped the child itself: the pid is fully gone.
  const long shell_pid = std::atol(captured.outcome.stdout_data.c_str());
  REQUIRE(shell_pid > 1);
  errno = 0;
  const int kill_result = kill(static_cast<pid_t>(shell_pid), 0);
  const int kill_errno = errno;
  CHECK(kill_result == -1);
  CHECK(kill_errno == ESRCH);

  // All pipe and pidfd descriptors were closed on the reactor thread before
  // the pump returned.
  const long fds_after = CountOpenFds();
  CHECK(fds_after == fds_before);
}

TEST_CASE("ProcDriver output callback may cancel its own operation safely") {
  EventLoop loop;
  ProcDriver procs(loop);

  // Cancelling from inside an output callback used to leave DrainStream
  // holding a reference into erased driver state. The driver must survive
  // the reentrancy and resolve the operation exactly once.
  pike::OpId op = 0;
  bool cancelled = false;
  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c", "printf onetwo; sleep 60"}, {},
      [&](ProcDriver::Stream, std::string_view data) {
        CHECK(data == "onetwo");
        if (!cancelled) {
          cancelled = procs.Cancel(op);
        }
      },
      CaptureExit(captured));
  REQUIRE(spawn.has_value());
  op = *spawn;

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  CHECK(cancelled);
  REQUIRE(captured.finished);
  CHECK(captured.exit_callback_count == 1);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
  CHECK(captured.outcome.stdout_data == "onetwo");
}

TEST_CASE(
    "ProcDriver child spawned inside active RunUntil resolves asynchronously "
    "while re-entrant RunUntil fails closed") {
  EventLoop loop;
  ProcDriver procs(loop);
  const auto base = EventLoop::Now();

  Captured captured;
  std::optional<pike::ErrorCode> reentrant_error;
  const pike::OpId outer = loop.CreateOp();
  (void)loop.ScheduleTimer(base + 20ms, [&] {
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c", "printf async-child; exit 4"}, {}, {},
                    [&](pike::OpId, const ProcDriver::Outcome& outcome) {
                      captured.outcome = outcome;
                      captured.finished = true;
                      ++captured.exit_callback_count;
                      loop.Complete(outer);
                    });
    REQUIRE(spawn.has_value());
    const pike::Status pump = loop.RunUntil(*spawn, base + 5s);
    REQUIRE(!pump.has_value());
    reentrant_error = pump.error().code;
  });

  const pike::Status st = loop.RunUntil(outer, base + 5s);
  REQUIRE(st.has_value());
  REQUIRE(reentrant_error.has_value());
  CHECK(*reentrant_error == pike::ErrorCode::kRecursionLimitExceeded);
  CHECK(captured.finished);
  CHECK(captured.outcome.exit_code == 4);
  CHECK(captured.outcome.stdout_data == "async-child");
}

TEST_CASE("ProcDriver destruction hands in-flight children to the reactor") {
  EventLoop loop;
  const long fds_before = CountOpenFds();

  {
    ProcDriver doomed(loop);
    ProcDriver::SpawnConfig config;
    config.deadline = EventLoop::Now() + 200ms;
    const auto spawn =
        doomed.Spawn({"/bin/sh", "-c", "sleep 60"}, config, {}, {});
    REQUIRE(spawn.has_value());
    // `doomed` dies here with the child in flight. Destruction must not
    // wait for the child (SIGKILL does not guarantee a prompt exit): it
    // kills the child, closes the pipes, and hands reaping to the reactor.
  }

  // The reactor reaps the killed child on later dispatches while the loop
  // runs; once it does, no zombie remains and every descriptor is closed.
  // `sleep 60` never exits on its own, so reaching ECHILD also proves the
  // kill was delivered. A bounded wall-clock guard documents that the
  // destructor itself never waits on the child's exit.
  PumpUntilChildrenReaped(loop);
  int status = 0;
  errno = 0;
  const pid_t reaped = waitpid(-1, &status, WNOHANG);
  const int reap_errno = errno;
  CHECK(reaped == -1);
  CHECK(reap_errno == ECHILD);
  CHECK(CountOpenFds() == fds_before);

  // A fresh driver on the same loop must be able to register newly
  // allocated descriptors; stale registrations would shadow their reused
  // fd numbers and make Spawn fail with kAlreadyExists. Pumping past the
  // destroyed child's deadline must not invoke any dangling timer either.
  bool timer_fired = false;
  const pike::OpId marker = loop.CreateOp();
  (void)loop.ScheduleTimer(EventLoop::Now() + 300ms, [&] {
    timer_fired = true;
    loop.Complete(marker);
  });

  ProcDriver procs(loop);
  Captured captured;
  const auto respawn =
      procs.Spawn({"/bin/sh", "-c", "exit 0"}, {}, {}, CaptureExit(captured));
  REQUIRE(respawn.has_value());
  const pike::Status st = loop.RunUntil(*respawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  CHECK(captured.finished);
  CHECK(captured.outcome.exit_code == 0);

  // Pump past the destroyed child's original deadline: a dangling timer
  // registration would fire into the dead driver during this window.
  const pike::Status pump = loop.RunUntil(marker, EventLoop::Now() + 5s);
  REQUIRE(pump.has_value());
  CHECK(timer_fired);
  CHECK(CountOpenFds() == fds_before);
}

TEST_CASE("ProcDriver Spawn returns non-blockingly without pumping RunUntil") {
  EventLoop loop;
  ProcDriver procs(loop);

  // ADR-0001: Spawn must never pump EventLoop::RunUntil internally. An
  // already-expired timer scheduled before Spawn must NOT fire until the
  // caller pumps the reactor.
  bool failure_timer_fired = false;
  (void)loop.ScheduleTimer(EventLoop::Now(),
                           [&] { failure_timer_fired = true; });
  Captured failed_capture;
  const auto missing = procs.Spawn({"/nonexistent/pike-no-such-binary"}, {}, {},
                                   CaptureExit(failed_capture));
  REQUIRE(missing.has_value());
  CHECK(!failure_timer_fired);
  CHECK(!failed_capture.finished);

  REQUIRE(loop.RunUntil(*missing, EventLoop::Now() + 5s).has_value());
  CHECK(failure_timer_fired);
  REQUIRE(failed_capture.finished);
  CHECK(failed_capture.exit_callback_count == 1);
  CHECK(failed_capture.outcome.reason == ProcDriver::ExitReason::kSpawnFailed);
  CHECK(failed_capture.outcome.exec_errno == ENOENT);
  REQUIRE(failed_capture.outcome.spawn_error.has_value());
  CHECK(failed_capture.outcome.spawn_error->code ==
        pike::ErrorCode::kSubprocessFailed);
  CHECK(failed_capture.outcome.spawn_error->sys_or_http_code == ENOENT);

  bool success_timer_fired = false;
  (void)loop.ScheduleTimer(EventLoop::Now(),
                           [&] { success_timer_fired = true; });
  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/sh", "-c", "exit 0"}, {}, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());
  CHECK(!success_timer_fired);
  CHECK(!captured.finished);

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  CHECK(success_timer_fired);
  CHECK(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 0);
}

TEST_CASE(
    "ProcDriver failed exec reports kSpawnFailed asynchronously and reaps the "
    "child") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();

  // Case 1: missing executable (ENOENT).
  {
    Captured captured;
    const auto missing = procs.Spawn({"/nonexistent/pike-no-such-binary"}, {},
                                     {}, CaptureExit(captured));
    REQUIRE(missing.has_value());
    REQUIRE(loop.RunUntil(*missing, EventLoop::Now() + 5s).has_value());
    REQUIRE(captured.finished);
    CHECK(captured.exit_callback_count == 1);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kSpawnFailed);
    CHECK(captured.outcome.exec_errno == ENOENT);
    REQUIRE(captured.outcome.spawn_error.has_value());
    CHECK(captured.outcome.spawn_error->code ==
          pike::ErrorCode::kSubprocessFailed);
    CHECK(captured.outcome.spawn_error->sys_or_http_code == ENOENT);
    CHECK(!procs.Cancel(*missing));

    int status = 0;
    errno = 0;
    const pid_t reaped = waitpid(-1, &status, WNOHANG);
    const int reap_errno = errno;
    CHECK(reaped == -1);
    CHECK(reap_errno == ECHILD);
    CHECK(CountOpenFds() == fds_before);
  }

  // Case 2: nonexistent working_directory (chdir fails with ENOENT).
  {
    ProcDriver::SpawnConfig config;
    config.working_directory = "/nonexistent/pike-no-such-directory";
    Captured captured;
    const auto bad_cwd = procs.Spawn({"/bin/sh", "-c", "exit 0"}, config, {},
                                     CaptureExit(captured));
    REQUIRE(bad_cwd.has_value());
    REQUIRE(loop.RunUntil(*bad_cwd, EventLoop::Now() + 5s).has_value());
    REQUIRE(captured.finished);
    CHECK(captured.exit_callback_count == 1);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kSpawnFailed);
    CHECK(captured.outcome.exec_errno == ENOENT);
    REQUIRE(captured.outcome.spawn_error.has_value());
    CHECK(captured.outcome.spawn_error->code ==
          pike::ErrorCode::kSubprocessFailed);
    CHECK(captured.outcome.spawn_error->sys_or_http_code == ENOENT);

    int status = 0;
    errno = 0;
    const pid_t reaped = waitpid(-1, &status, WNOHANG);
    const int reap_errno = errno;
    CHECK(reaped == -1);
    CHECK(reap_errno == ECHILD);
    CHECK(CountOpenFds() == fds_before);
  }

  // Driver remains fully usable after failed spawns.
  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/sh", "-c", "exit 0"}, {}, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());
  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  CHECK(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 0);
  CHECK(CountOpenFds() == fds_before);
}

TEST_CASE(
    "ProcDriver Spawn succeeds inside an active RunUntil callback without "
    "pumping RunUntil") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();

  // Inside an active RunUntil pump, any re-entrant RunUntil call fails closed
  // with kRecursionLimitExceeded, so Spawn succeeding proves it never pumps
  // RunUntil internally.
  std::optional<pike::OpId> spawned_op;
  Captured captured;
  const pike::OpId outer_op = loop.CreateOp();
  (void)loop.ScheduleTimer(EventLoop::Now(), [&] {
    const auto probe = loop.CreateOp();
    const pike::Status blocked = loop.RunUntil(probe, EventLoop::Now() + 1s);
    REQUIRE(!blocked.has_value());
    CHECK(blocked.error().code == pike::ErrorCode::kRecursionLimitExceeded);
    loop.Complete(probe);

    const auto spawn = procs.Spawn({"/bin/sh", "-c", "printf ok; exit 0"}, {},
                                   {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());
    spawned_op = *spawn;
    CHECK(!captured.finished);
    loop.Complete(outer_op);
  });
  REQUIRE(loop.RunUntil(outer_op, EventLoop::Now() + 5s).has_value());

  REQUIRE(spawned_op.has_value());
  REQUIRE(loop.RunUntil(*spawned_op, EventLoop::Now() + 5s).has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 0);
  CHECK(captured.outcome.stdout_data == "ok");

  int status = 0;
  errno = 0;
  const pid_t reaped = waitpid(-1, &status, WNOHANG);
  const int reap_errno = errno;
  CHECK(reaped == -1);
  CHECK(reap_errno == ECHILD);
  CHECK(CountOpenFds() == fds_before);
}

TEST_CASE(
    "ProcDriver Cancel during exec-confirmation resolves cleanly as "
    "kCancelled") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();

  // Case 1: Immediate Cancel() right after Spawn(), before pumping the loop.
  {
    bool timer_fired = false;
    (void)loop.ScheduleTimer(EventLoop::Now(), [&] { timer_fired = true; });
    Captured captured;
    const auto spawn = procs.Spawn({"/bin/sh", "-c", "sleep 60"}, {}, {},
                                   CaptureExit(captured));
    REQUIRE(spawn.has_value());
    CHECK(procs.Cancel(*spawn));
    CHECK(!procs.Cancel(*spawn));
    // Neither Spawn() nor Cancel() pumped the reactor.
    CHECK(!timer_fired);

    REQUIRE(loop.RunUntil(*spawn, EventLoop::Now() + 5s).has_value());
    CHECK(timer_fired);
    REQUIRE(captured.finished);
    CHECK(captured.exit_callback_count == 1);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK(captured.outcome.exit_code == -1);

    int status = 0;
    errno = 0;
    CHECK(waitpid(-1, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
    CHECK(CountOpenFds() == fds_before);
  }

  // Case 2: Cancel() during exec-confirmation even with a long
  // termination_grace immediately terminates the unconfirmed child.
  {
    const auto start = EventLoop::Now();
    ProcDriver::SpawnConfig config;
    config.termination_grace = 5000ms;
    Captured captured;
    const auto spawn = procs.Spawn({"/bin/sh", "-c", "sleep 60"}, config, {},
                                   CaptureExit(captured));
    REQUIRE(spawn.has_value());
    CHECK(procs.Cancel(*spawn));

    REQUIRE(loop.RunUntil(*spawn, EventLoop::Now() + 5s).has_value());
    CHECK(EventLoop::Now() - start < 2s);
    REQUIRE(captured.finished);
    CHECK(captured.exit_callback_count == 1);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK(CountOpenFds() == fds_before);
  }

  // Case 3: Destroying ProcDriver while a child is still confirming exec
  // cleanly removes the exec watch/timer and hands reaping to the reactor.
  {
    {
      ProcDriver doomed(loop);
      const auto spawn =
          doomed.Spawn({"/bin/sh", "-c", "sleep 60"}, {}, {}, {});
      REQUIRE(spawn.has_value());
    }
    PumpUntilChildrenReaped(loop);
    int status = 0;
    errno = 0;
    CHECK(waitpid(-1, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
    CHECK(CountOpenFds() == fds_before);
  }
}

TEST_CASE(
    "ProcDriver rejects a pidfd registration failure and cleans up the child") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long before = CountOpenFds();

  // Linux allocates the lowest unused fd numbers. Spawn opens out/err/exec
  // pipes (6 fds), closes the 3 write ends (including the second lowest free
  // fd), then opens pidfd which reuses that exact fd number. Pre-registering
  // a stale watch on that fd forces ReapEntry::Start() to fail with
  // kAlreadyExists without needing any nested pump inside Spawn().
  int probe_pipe[2] = {-1, -1};
  REQUIRE(pipe2(probe_pipe, O_NONBLOCK | O_CLOEXEC) == 0);
  const int occupied = probe_pipe[1];
  REQUIRE(loop.RegisterFd(occupied, EPOLLIN, [](std::uint32_t) {}).has_value());
  close(probe_pipe[0]);
  close(probe_pipe[1]);

  const auto spawn = procs.Spawn({"/bin/sh", "-c", "sleep 60"}, {}, {}, {});
  REQUIRE(!spawn.has_value());
  CHECK(spawn.error().code == pike::ErrorCode::kAlreadyExists);
  // The test's stale registration must be removed even though the failed spawn
  // closed its pidfd.
  (void)loop.RemoveFd(occupied);
  const auto marker = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(200ms, [&] { loop.Complete(marker); });
  REQUIRE(loop.RunUntil(marker, EventLoop::Now() + 2s).has_value());
  int status = 0;
  errno = 0;
  const pid_t reaped = waitpid(-1, &status, WNOHANG);
  const int reap_errno = errno;
  CHECK(reaped == -1);
  CHECK(reap_errno == ECHILD);
  CHECK(CountOpenFds() == before);
}

#ifdef SYS_pidfd_open
TEST_CASE("ProcDriver reaps a child when pidfd_open is unavailable") {
  // Isolate the irreversible seccomp filter from the test runner. It denies
  // only pidfd_open, leaving the actual fork, reactor and wait paths intact.
  const pid_t sandbox = fork();
  REQUIRE(sandbox >= 0);
  if (sandbox == 0) {
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_pidfd_open, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EMFILE),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog program{
        static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])),
        filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0)
      _exit(77);
    EventLoop loop;
    ProcDriver procs(loop);
    const long before = CountOpenFds();
    const auto spawn = procs.Spawn({"/bin/sh", "-c", "sleep 60"}, {}, {}, {});
    if (spawn.has_value()) _exit(1);
    const auto marker = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(200ms, [&] { loop.Complete(marker); });
    if (!loop.RunUntil(marker, EventLoop::Now() + 2s).has_value()) _exit(2);
    int status = 0;
    errno = 0;
    if (waitpid(-1, &status, WNOHANG) != -1 || errno != ECHILD) _exit(3);
    if (CountOpenFds() != before) _exit(4);
    _exit(0);
  }
  int status = 0;
  REQUIRE(waitpid(sandbox, &status, 0) == sandbox);
  REQUIRE(WIFEXITED(status));
  if (WEXITSTATUS(status) == 77) {
    WARN("seccomp filter unavailable; pidfd_open failure test skipped");
  } else {
    CHECK(WEXITSTATUS(status) == 0);
  }
}
#endif

TEST_CASE("ProcDriver spawn setup failure leaks no descriptors") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();

  // Fill the process fd table, then release exactly three slots. Spawn's
  // first pipe needs two and succeeds; its second pipe needs two more and
  // fails with EMFILE, exercising cleanup of the partially-created pipe.
  // Counting spare descriptors directly is unreliable because /proc/self/fd
  // includes the directory handle and can differ from the process limit.
  struct RlimitRestore {
    struct rlimit previous{};
    bool armed{false};
    void Engage(struct rlimit next) {
      if (!armed) {
        getrlimit(RLIMIT_NOFILE, &previous);
        armed = true;
      }
      setrlimit(RLIMIT_NOFILE, &next);
    }
    ~RlimitRestore() {
      if (armed) {
        setrlimit(RLIMIT_NOFILE, &previous);
      }
    }
  } guard;

  struct rlimit original{};
  REQUIRE(getrlimit(RLIMIT_NOFILE, &original) == 0);
  rlim_t target = original.rlim_cur > 64 ? 64 : original.rlim_cur;
  if (target < static_cast<rlim_t>(fds_before + 8)) {
    WARN("insufficient RLIMIT_NOFILE headroom to force setup failure");
    return;
  }
  original.rlim_cur = target;
  guard.Engage(original);

  std::vector<int> held;
  int fill_errno = 0;
  while (true) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      fill_errno = errno;
      break;
    }
    held.push_back(fd);
  }
  if (held.size() < 4) {
    for (const int fd : held) {
      ::close(fd);
    }
    WARN("could not fill the process fd table");
    return;
  }
  CHECK(fill_errno == EMFILE);
  for (int i = 0; i < 3; ++i) {
    ::close(held.back());
    held.pop_back();
  }

  const auto spawn = procs.Spawn({"/bin/sh", "-c", "exit 0"}, {}, {}, {});
  CHECK(!spawn.has_value());
  if (!spawn.has_value()) {
    CHECK(spawn.error().code == pike::ErrorCode::kIoError);
  }

  for (const int fd : held) {
    ::close(fd);
  }
  CHECK(CountOpenFds() == fds_before);
}

TEST_CASE("ProcDriver surfaces structured spawn errors") {
  EventLoop loop;
  ProcDriver procs(loop);

  const auto empty = procs.Spawn({}, {}, {}, {});
  REQUIRE(!empty.has_value());
  CHECK(empty.error().code == pike::ErrorCode::kInvalidArgument);

  Captured captured;
  const auto missing = procs.Spawn({"/nonexistent/pike-no-such-binary"}, {}, {},
                                   CaptureExit(captured));
  REQUIRE(missing.has_value());
  REQUIRE(loop.RunUntil(*missing, EventLoop::Now() + 5s).has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kSpawnFailed);
  CHECK(captured.outcome.exec_errno == ENOENT);
  REQUIRE(captured.outcome.spawn_error.has_value());
  CHECK(captured.outcome.spawn_error->code ==
        pike::ErrorCode::kSubprocessFailed);
  CHECK(captured.outcome.spawn_error->sys_or_http_code == ENOENT);
}

TEST_CASE(
    "ProcDriver streams stdin to a child and delivers EOF on CloseStdin") {
  EventLoop loop;
  ProcDriver procs(loop);

  // `cat` echoes stdin to stdout until EOF, so the round trip proves both
  // the write path and the stdin-pipe close.
  ProcDriver::SpawnConfig config;
  config.stdin_pipe = true;
  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/cat"}, config, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());

  REQUIRE(
      procs.SetStdinWritableCallback(*spawn, [](pike::OpId) {}).has_value());
  const auto first = procs.WriteStdin(*spawn, "hello\n");
  REQUIRE(first.has_value());
  CHECK(*first == 6);
  REQUIRE(procs.CloseStdin(*spawn).has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 0);
  CHECK(captured.outcome.stdout_data == "hello\n");
}

TEST_CASE(
    "ProcDriver retries a backpressured stdin write through the writable "
    "callback") {
  EventLoop loop;
  ProcDriver procs(loop);

  // Larger than a pipe buffer: the first write is partial, so the driver must
  // arm EPOLLOUT and re-invoke the callback until every byte is accepted.
  std::string payload;
  payload.reserve(256 * 1024);
  for (std::size_t i = 0; i < 256 * 1024; ++i) {
    payload.push_back(static_cast<char>('a' + (i % 26)));
  }

  ProcDriver::SpawnConfig config;
  config.stdin_pipe = true;
  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/cat"}, config, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());

  std::size_t offset = 0;
  int writable_calls = 0;
  std::optional<pike::Error> write_error;
  std::optional<pike::Error> close_error;
  const pike::OpId op = *spawn;
  // Assertions stay outside the data-dependent retry loop so the test's
  // assertion count does not vary with pipe-buffer scheduling.
  const auto flush = [&procs, &offset, &payload, &writable_calls, &write_error,
                      &close_error, op](pike::OpId) {
    ++writable_calls;
    while (offset < payload.size()) {
      const auto written =
          procs.WriteStdin(op, std::string_view{payload}.substr(offset));
      if (!written.has_value()) {
        write_error = written.error();
        return;
      }
      if (*written == 0) {
        return;  // Still backpressured; wait for the next notification.
      }
      offset += *written;
    }
    const pike::Status closed = procs.CloseStdin(op);
    if (!closed.has_value()) {
      close_error = closed.error();
    }
  };
  REQUIRE(procs.SetStdinWritableCallback(op, flush).has_value());
  flush(op);  // First attempt happens synchronously.

  const pike::Status st = loop.RunUntil(op, EventLoop::Now() + 10s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  REQUIRE(!write_error.has_value());
  REQUIRE(!close_error.has_value());
  CHECK(offset == payload.size());
  CHECK(writable_calls >= 1);
  CHECK(captured.outcome.stdout_data == payload);
}

TEST_CASE("ProcDriver reports a closed child stdin without raising SIGPIPE") {
  EventLoop loop;
  ProcDriver procs(loop);

  const auto spawn = procs.Spawn({"/bin/sh", "-c", "exec 0<&-; sleep 0.5"},
                                 {.stdin_pipe = true}, {}, {});
  REQUIRE(spawn.has_value());

  // Wait (without pumping the reactor) until the shell has closed its stdin;
  // the write must surface EPIPE as a structured error, never SIGPIPE.
  std::optional<pike::Error> failure;
  for (int attempt = 0; attempt < 200; ++attempt) {
    const auto written = procs.WriteStdin(*spawn, "x");
    if (!written.has_value()) {
      failure = written.error();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  REQUIRE(failure.has_value());
  CHECK(failure->code == pike::ErrorCode::kCancelled);

  // The operation is still tracked and can be cleaned up normally.
  CHECK(procs.Cancel(*spawn));
  (void)loop.RunUntil(*spawn, EventLoop::Now() + 5s);
}

TEST_CASE(
    "ProcDriver rejects stdin operations on children without a stdin pipe") {
  EventLoop loop;
  ProcDriver procs(loop);

  Captured captured;
  const auto spawn = procs.Spawn({"/bin/true"}, {}, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());
  const auto written = procs.WriteStdin(*spawn, "x");
  REQUIRE(!written.has_value());
  CHECK(written.error().code == pike::ErrorCode::kInvalidArgument);
  const auto unknown = procs.WriteStdin(999999, "x");
  REQUIRE(!unknown.has_value());
  CHECK(unknown.error().code == pike::ErrorCode::kNotFound);
  CHECK(!procs.CloseStdin(999999).has_value());
  (void)loop.RunUntil(*spawn, EventLoop::Now() + 5s);
}

TEST_CASE("ProcDriver delivers uncapped chunks when output is not retained") {
  EventLoop loop;
  ProcDriver procs(loop);

  // 2 KiB of output with a 32-byte cap: retention is disabled, so delivery
  // must keep flowing past the capture cap for a long-lived coprocess.
  ProcDriver::SpawnConfig config;
  config.retain_output = false;
  config.max_output_bytes = 32;
  std::string delivered;
  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c",
       "i=0; while [ $i -lt 200 ]; do printf '0123456789'; i=$((i+1)); done"},
      config,
      [&delivered](ProcDriver::Stream stream, std::string_view data) {
        if (stream == ProcDriver::Stream::kStdout) {
          delivered.append(data);
        }
      },
      CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(delivered.size() == 2000);
  CHECK(captured.outcome.stdout_data.empty());
  CHECK(!captured.outcome.stdout_truncated);
}

namespace {

volatile sig_atomic_t g_test_usr1_hits = 0;

void TestUsr1Handler(int) { g_test_usr1_hits = g_test_usr1_hits + 1; }

struct SignalStateGuard {
  struct sigaction old_usr1{};
  struct sigaction old_usr2{};
  sigset_t old_mask{};
  bool armed{false};

  void Save() {
    sigaction(SIGUSR1, nullptr, &old_usr1);
    sigaction(SIGUSR2, nullptr, &old_usr2);
    pthread_sigmask(SIG_SETMASK, nullptr, &old_mask);
    armed = true;
  }

  ~SignalStateGuard() {
    if (armed) {
      sigaction(SIGUSR1, &old_usr1, nullptr);
      sigaction(SIGUSR2, &old_usr2, nullptr);
      pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    }
  }
};

}  // namespace

TEST_CASE(
    "ProcDriver resets caught parent signal handlers while preserving SIG_IGN "
    "and parent mask") {
  EventLoop loop;
  ProcDriver procs(loop);

  SignalStateGuard guard;
  guard.Save();

  g_test_usr1_hits = 0;
  sigset_t unblock_usr1{};
  sigemptyset(&unblock_usr1);
  sigaddset(&unblock_usr1, SIGUSR1);
  REQUIRE(pthread_sigmask(SIG_UNBLOCK, &unblock_usr1, nullptr) == 0);

  struct sigaction caught{};
  caught.sa_handler = TestUsr1Handler;
  sigemptyset(&caught.sa_mask);
  REQUIRE(sigaction(SIGUSR1, &caught, nullptr) == 0);

  struct sigaction ignored{};
  ignored.sa_handler = SIG_IGN;
  sigemptyset(&ignored.sa_mask);
  REQUIRE(sigaction(SIGUSR2, &ignored, nullptr) == 0);

  // SIGUSR2 (SIG_IGN) must stay ignored in the child so it prints "survived";
  // SIGUSR1 (caught in parent) must be reset to SIG_DFL and unblocked so the
  // child terminates with SIGUSR1.
  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c", "kill -USR2 $$; printf survived; kill -USR1 $$"}, {},
      {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());

  // Parent signal mask must be restored immediately after fork().
  sigset_t after_spawn_mask{};
  REQUIRE(pthread_sigmask(SIG_SETMASK, nullptr, &after_spawn_mask) == 0);
  CHECK(sigismember(&after_spawn_mask, SIGUSR1) == 0);

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kSignaled);
  CHECK(captured.outcome.term_signal == SIGUSR1);
  CHECK(captured.outcome.stdout_data == "survived");

  // Parent's own caught handler and unblocked mask must remain intact.
  REQUIRE(::raise(SIGUSR1) == 0);
  CHECK(g_test_usr1_hits == 1);

  // A failed exec must also leave the parent's signal mask restored.
  Captured missing_captured;
  const auto missing = procs.Spawn({"/nonexistent/pike-no-such-binary"}, {}, {},
                                   CaptureExit(missing_captured));
  REQUIRE(missing.has_value());
  sigset_t after_fail_mask{};
  REQUIRE(pthread_sigmask(SIG_SETMASK, nullptr, &after_fail_mask) == 0);
  CHECK(sigismember(&after_fail_mask, SIGUSR1) == 0);
  REQUIRE(loop.RunUntil(*missing, EventLoop::Now() + 5s).has_value());
  CHECK(missing_captured.outcome.reason ==
        ProcDriver::ExitReason::kSpawnFailed);
  PumpUntilChildrenReaped(loop);
}

TEST_CASE(
    "ProcDriver graceful shutdown lets a SIGTERM-trapping child exit "
    "promptly") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();

  // Case 1: Cancel() with a long grace window; child traps SIGTERM and exits
  // cleanly right away without waiting for the full grace period.
  {
    ProcDriver::SpawnConfig config;
    config.termination_grace = 3000ms;

    pike::OpId op = 0;
    bool cancelled = false;
    std::string seen;
    EventLoop::Deadline cancel_at{};
    Captured captured;
    const auto spawn = procs.Spawn(
        {"/bin/sh", "-c",
         "trap 'printf cleaned; exit 0' TERM; printf armed; "
         "sleep 60 >/dev/null 2>&1 & wait"},
        config,
        [&](ProcDriver::Stream stream, std::string_view data) {
          if (stream == ProcDriver::Stream::kStdout && !cancelled) {
            seen.append(data);
            if (seen.find("armed") != std::string::npos) {
              cancel_at = EventLoop::Now();
              cancelled = procs.Cancel(op);
            }
          }
        },
        CaptureExit(captured));
    REQUIRE(spawn.has_value());
    op = *spawn;

    const pike::Status st = loop.RunUntil(op, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - cancel_at;
    CHECK(cancelled);
    CHECK(elapsed < 1500ms);
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK(captured.outcome.exit_code == -1);
    CHECK(captured.outcome.stdout_data.find("cleaned") != std::string::npos);
    CHECK(CountOpenFds() == fds_before);
  }

  // Case 2: Deadline expiry with a long grace window; child traps SIGTERM,
  // emits cleanup output, exits cleanly, and still reports kTimeout.
  {
    const auto start = EventLoop::Now();
    ProcDriver::SpawnConfig config;
    config.deadline = start + 200ms;
    config.termination_grace = 3000ms;

    Captured captured;
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c",
                     "trap 'printf cleaned; exit 0' TERM; printf armed; "
                     "sleep 60 >/dev/null 2>&1 & wait"},
                    config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, start + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - start;
    CHECK(elapsed < 1500ms);
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kTimeout);
    CHECK(captured.outcome.exit_code == -1);
    CHECK(captured.outcome.stdout_data.find("cleaned") != std::string::npos);
    CHECK(CountOpenFds() == fds_before);
  }
}

TEST_CASE(
    "ProcDriver graceful shutdown escalates to SIGKILL when child ignores "
    "SIGTERM") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();

  // Case 1: Cancel() escalation after grace window.
  {
    ProcDriver::SpawnConfig config;
    config.termination_grace = 80ms;

    pike::OpId op = 0;
    bool cancelled = false;
    bool second_cancel = true;
    std::string seen;
    EventLoop::Deadline cancel_at{};
    Captured captured;
    const auto spawn = procs.Spawn(
        {"/bin/sh", "-c", "trap '' TERM; printf '%s\n' $$; exec sleep 60"},
        config,
        [&](ProcDriver::Stream stream, std::string_view data) {
          if (stream == ProcDriver::Stream::kStdout && !cancelled) {
            seen.append(data);
            if (seen.find('\n') != std::string::npos) {
              cancel_at = EventLoop::Now();
              cancelled = procs.Cancel(op);
              second_cancel = procs.Cancel(op);
            }
          }
        },
        CaptureExit(captured));
    REQUIRE(spawn.has_value());
    op = *spawn;

    const pike::Status st = loop.RunUntil(op, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - cancel_at;
    CHECK(cancelled);
    CHECK(!second_cancel);
    CHECK(elapsed >= 50ms);
    CHECK(elapsed < 2s);
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK(captured.outcome.exit_code == -1);

    const long child_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(child_pid > 1);
    errno = 0;
    CHECK(kill(static_cast<pid_t>(child_pid), 0) == -1);
    CHECK(errno == ESRCH);
    CHECK(CountOpenFds() == fds_before);
  }

  // Case 2: Deadline expiry escalation after grace window.
  {
    const auto start = EventLoop::Now();
    ProcDriver::SpawnConfig config;
    config.deadline = start + 100ms;
    config.termination_grace = 80ms;

    Captured captured;
    const auto spawn = procs.Spawn(
        {"/bin/sh", "-c", "trap '' TERM; printf '%s\n' $$; exec sleep 60"},
        config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, start + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - start;
    CHECK(elapsed >= 140ms);
    CHECK(elapsed < 2s);
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kTimeout);
    CHECK(captured.outcome.exit_code == -1);

    const long child_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(child_pid > 1);
    errno = 0;
    CHECK(kill(static_cast<pid_t>(child_pid), 0) == -1);
    CHECK(errno == ESRCH);
    CHECK(CountOpenFds() == fds_before);
  }

  // Case 3: ~ProcDriver() kills immediately with SIGKILL even when a child is
  // mid-grace with a long grace window, and cancels the pending grace timer.
  {
    const auto start = EventLoop::Now();
    {
      ProcDriver doomed(loop);
      ProcDriver::SpawnConfig config;
      config.termination_grace = 30000ms;

      const pike::OpId ready = loop.CreateOp();
      std::string seen;
      const auto spawn = doomed.Spawn(
          {"/bin/sh", "-c", "trap '' TERM; printf '%s\n' $$; exec sleep 60"},
          config,
          [&](ProcDriver::Stream stream, std::string_view data) {
            if (stream == ProcDriver::Stream::kStdout &&
                !loop.IsComplete(ready)) {
              seen.append(data);
              if (seen.find('\n') != std::string::npos) {
                loop.Complete(ready);
              }
            }
          },
          {});
      REQUIRE(spawn.has_value());
      REQUIRE(loop.RunUntil(ready, EventLoop::Now() + 5s).has_value());
      CHECK(doomed.Cancel(*spawn));
      // `doomed` dies here while the 30s grace timer is pending.
    }
    const auto destroy_elapsed = EventLoop::Now() - start;
    CHECK(destroy_elapsed < 1500ms);

    PumpUntilChildrenReaped(loop);
    int status = 0;
    errno = 0;
    CHECK(waitpid(-1, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
    CHECK(CountOpenFds() == fds_before);
  }
}

#ifdef __linux__
TEST_CASE(
    "ProcDriver arms PR_SET_PDEATHSIG so abrupt parent death kills the child") {
  int pid_pipe[2] = {-1, -1};
  REQUIRE(pipe2(pid_pipe, O_CLOEXEC) == 0);

  const pid_t mid = fork();
  REQUIRE(mid >= 0);
  if (mid == 0) {
    close(pid_pipe[0]);
    EventLoop loop;
    ProcDriver procs(loop);

    std::string seen;
    const auto spawn = procs.Spawn(
        {"/bin/sh", "-c", "echo $$; exec sleep 60"}, {},
        [&](ProcDriver::Stream stream, std::string_view data) {
          if (stream != ProcDriver::Stream::kStdout) {
            return;
          }
          seen.append(data);
          if (seen.find('\n') != std::string::npos) {
            const pid_t child_pid = static_cast<pid_t>(std::atol(seen.c_str()));
            const ssize_t ignored =
                write(pid_pipe[1], &child_pid, sizeof(child_pid));
            (void)ignored;
            close(pid_pipe[1]);
            // Exit abruptly without running ~ProcDriver(): only
            // PR_SET_PDEATHSIG can terminate `sleep 60`.
            _exit(0);
          }
        },
        {});
    if (!spawn.has_value()) {
      _exit(2);
    }
    (void)loop.RunUntil(*spawn, EventLoop::Now() + 5s);
    _exit(3);
  }

  close(pid_pipe[1]);
  pid_t child_pid = -1;
  ssize_t total = 0;
  char* dst = reinterpret_cast<char*>(&child_pid);
  while (total < static_cast<ssize_t>(sizeof(child_pid))) {
    const ssize_t n = read(pid_pipe[0], dst + total,
                           sizeof(child_pid) - static_cast<std::size_t>(total));
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      break;
    }
    total += n;
  }
  close(pid_pipe[0]);

  int status = 0;
  REQUIRE(waitpid(mid, &status, 0) == mid);
  REQUIRE(WIFEXITED(status));
  REQUIRE(WEXITSTATUS(status) == 0);
  REQUIRE(total == static_cast<ssize_t>(sizeof(child_pid)));
  REQUIRE(child_pid > 1);

  const bool dead = WaitProcessNotAlive(child_pid, 2s);
  if (!dead) {
    (void)kill(-child_pid, SIGKILL);
    (void)kill(child_pid, SIGKILL);
  }
  CHECK(dead);
}
#endif

TEST_CASE(
    "ProcDriver merge_stderr serializes stdout and stderr on one kernel pipe") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();
  REQUIRE(fds_before >= 0);

  // Interleaved synchronous writes to fd 1 and fd 2 on a single shared kernel
  // pipe must arrive strictly in causal order through Stream::kStdout, while
  // stderr_data stays empty.
  ProcDriver::SpawnConfig config;
  config.merge_stderr = true;

  std::string streamed;
  bool saw_stderr_chunk = false;
  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c",
       "printf '1:out\\n'; printf '2:err\\n' >&2; "
       "printf '3:out\\n'; printf '4:err\\n' >&2; "
       "printf '5:out\\n'; printf '6:err\\n' >&2"},
      config,
      [&](ProcDriver::Stream stream, std::string_view data) {
        if (stream == ProcDriver::Stream::kStderr) {
          saw_stderr_chunk = true;
        }
        streamed.append(data);
      },
      CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 0);
  CHECK_FALSE(saw_stderr_chunk);
  CHECK(captured.outcome.stderr_data.empty());
  CHECK_FALSE(captured.outcome.stderr_truncated);
  const std::string expected = "1:out\n2:err\n3:out\n4:err\n5:out\n6:err\n";
  CHECK(captured.outcome.stdout_data == expected);
  CHECK(streamed == expected);
  CHECK(CountOpenFds() == fds_before);
}

TEST_CASE(
    "ProcDriver orphan_pipe_drain_window kills pipe-holding descendants and "
    "preserves shell exit code") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();
  REQUIRE(fds_before >= 0);

  SUBCASE(
      "exit 0 with lingering background sleeper resolves as orphaned_pipe") {
    const auto start = EventLoop::Now();
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 200ms;

    Captured captured;
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c", "sleep 60 & echo $!; echo ok; exit 0"},
                    config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, start + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - start;
    CHECK(elapsed >= 150ms);
    CHECK(elapsed < 1500ms);
    REQUIRE(captured.finished);
    CHECK(captured.exit_callback_count == 1);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
    CHECK(captured.outcome.exit_code == 0);
    CHECK(captured.outcome.orphaned_pipe);
    CHECK(captured.outcome.stdout_data.find("ok\n") != std::string::npos);

    const long descendant_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitProcessNotAlive(descendant_pid, 2s));

    int status = 0;
    errno = 0;
    CHECK(waitpid(-1, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
    CHECK(CountOpenFds() == fds_before);
  }

  SUBCASE("non-zero exit with lingering sleeper preserves exit code 1") {
    const auto start = EventLoop::Now();
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 200ms;

    Captured captured;
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c", "sleep 60 & echo $!; echo fail; exit 1"},
                    config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, start + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - start;
    CHECK(elapsed >= 150ms);
    CHECK(elapsed < 1500ms);
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
    CHECK(captured.outcome.exit_code == 1);
    CHECK(captured.outcome.orphaned_pipe);
    CHECK(captured.outcome.stdout_data.find("fail\n") != std::string::npos);

    const long descendant_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitProcessNotAlive(descendant_pid, 2s));
    CHECK(CountOpenFds() == fds_before);
  }

  SUBCASE("clean exit with no orphan does not trigger orphaned_pipe") {
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 200ms;

    Captured captured;
    const auto spawn = procs.Spawn({"/bin/sh", "-c", "printf clean; exit 0"},
                                   config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
    CHECK(captured.outcome.exit_code == 0);
    CHECK_FALSE(captured.outcome.orphaned_pipe);
    CHECK(captured.outcome.stdout_data == "clean");
    CHECK(CountOpenFds() == fds_before);
  }

  SUBCASE("Cancel during orphan drain window resolves as kCancelled") {
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 2000ms;

    Captured captured;
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c", "sleep 60 & echo $!; exit 0"}, config, {},
                    CaptureExit(captured));
    REQUIRE(spawn.has_value());

    (void)loop.ScheduleTimerAfter(60ms, [&] { CHECK(procs.Cancel(*spawn)); });

    const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK_FALSE(captured.outcome.orphaned_pipe);

    const long descendant_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitProcessNotAlive(descendant_pid, 2s));
    CHECK(CountOpenFds() == fds_before);
  }
}

TEST_CASE(
    "ProcDriver graceful escalation kills entire SIGTERM-trapping process "
    "group at grace expiry") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();
  REQUIRE(fds_before >= 0);

  // Both the session leader shell and its child process ignore SIGTERM.
  // Escalation via kill(-pid, SIGKILL) at grace expiry must kill the entire
  // process group and leave zero zombies or leaked fds.
  const auto start = EventLoop::Now();
  ProcDriver::SpawnConfig config;
  config.merge_stderr = true;
  config.deadline = start + 120ms;
  config.termination_grace = 100ms;

  Captured captured;
  const auto spawn = procs.Spawn({"/bin/sh", "-c",
                                  "trap '' TERM; "
                                  "/bin/sh -c \"trap '' TERM; sleep 60\" & "
                                  "printf '%s\\n%s\\n' $$ $!; wait"},
                                 config, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, start + 5s);
  REQUIRE(st.has_value());
  const auto elapsed = EventLoop::Now() - start;
  CHECK(elapsed >= 180ms);
  CHECK(elapsed < 2s);
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kTimeout);
  CHECK_FALSE(captured.outcome.orphaned_pipe);

  const std::string& out = captured.outcome.stdout_data;
  const std::size_t nl1 = out.find('\n');
  REQUIRE(nl1 != std::string::npos);
  const std::size_t nl2 = out.find('\n', nl1 + 1);
  REQUIRE(nl2 != std::string::npos);
  const long leader_pid = std::atol(out.substr(0, nl1).c_str());
  const long child_pid = std::atol(out.substr(nl1 + 1, nl2 - nl1 - 1).c_str());
  REQUIRE(leader_pid > 1);
  REQUIRE(child_pid > 1);

  errno = 0;
  CHECK(kill(static_cast<pid_t>(leader_pid), 0) == -1);
  CHECK(errno == ESRCH);
  CHECK(WaitProcessNotAlive(child_pid, 2s));

  int status = 0;
  errno = 0;
  CHECK(waitpid(-1, &status, WNOHANG) == -1);
  CHECK(errno == ECHILD);
  CHECK(CountOpenFds() == fds_before);
}
