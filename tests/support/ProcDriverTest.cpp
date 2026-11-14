#include <doctest/doctest.h>

#include "pike/support/ProcDriver.hpp"

#include <dirent.h>
#include <signal.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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

}  // namespace

TEST_CASE("ProcDriver captures exit status and separates stdout from stderr") {
  EventLoop loop;
  ProcDriver procs(loop);

  Captured captured;
  const auto spawn =
      procs.Spawn({"/bin/sh", "-c", "printf 'hello-out'; printf 'hello-err' >&2; exit 7"},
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

TEST_CASE("ProcDriver streams concurrent children while timers keep firing") {
  EventLoop loop;
  ProcDriver procs(loop);
  const auto base = EventLoop::Now();

  // Event log lets the test assert ordering without wall-clock flakiness:
  // the timer must fire between the first and last chunks of a child whose
  // writes are separated by long sleeps.
  std::vector<std::string> events;
  (void)loop.ScheduleTimer(base + 80ms, [&events] { events.push_back("timer"); });

  Captured captured_a;
  const auto stream_a = procs.Spawn(
      {"/bin/sh", "-c", "printf 'a1'; sleep 0.2; printf 'a2'; sleep 0.2; printf 'a3'"},
      {},
      [&events](ProcDriver::Stream stream, std::string_view data) {
        events.push_back(
            std::string(stream == ProcDriver::Stream::kStdout ? "A-out:" : "A-err:") +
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
        events.push_back(
            std::string(stream == ProcDriver::Stream::kStdout ? "B-out:" : "B-err:") +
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

TEST_CASE("ProcDriver truncates at the byte cap without deadlocking the child") {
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

TEST_CASE("ProcDriver kills the process group and resolves kTimeout on deadline") {
  EventLoop loop;
  ProcDriver procs(loop);

  // The shell echoes its own pid and a backgrounded grandchild's pid, then
  // waits. The driver session-leads the shell, so the grandchild shares the
  // shell's process group; both must die when the deadline expires.
  ProcDriver::SpawnConfig config;
  config.deadline = EventLoop::Now() + 200ms;

  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c", "echo $$; sleep 60 & echo $!; wait"}, config, {},
      CaptureExit(captured));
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
  // The driver reaps the leader itself; the orphaned grandchild may linger
  // as a zombie until init reaps it, so check "not alive" rather than ESRCH.
  errno = 0;
  CHECK(kill(shell_pid, 0) == -1);
  CHECK(errno == ESRCH);
  CHECK(ProcessIsNotAlive(grandchild_pid));

  // Reap completed: cancellation is a no-op.
  CHECK(!procs.Cancel(*spawn));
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

TEST_CASE("ProcDriver explicit cancellation kills the child and releases all descriptors") {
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
  CHECK(kill(shell_pid, 0) == -1);
  CHECK(errno == ESRCH);

  // All pipe and pidfd descriptors were closed on the reactor thread before
  // the pump returned.
  const long fds_after = CountOpenFds();
  CHECK(fds_after == fds_before);
}

TEST_CASE("ProcDriver child resolves inside a nested RunUntil pump") {
  EventLoop loop;
  ProcDriver procs(loop);
  const auto base = EventLoop::Now();

  const pike::OpId outer = loop.CreateOp();
  (void)loop.ScheduleTimer(base + 20ms, [&] {
    Captured captured;
    const auto spawn = procs.Spawn({"/bin/sh", "-c", "printf nested; exit 4"},
                                   {}, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());
    const pike::Status pump = loop.RunUntil(*spawn, base + 5s);
    CHECK(pump.has_value());
    CHECK(captured.finished);
    CHECK(captured.outcome.exit_code == 4);
    CHECK(captured.outcome.stdout_data == "nested");
    loop.Complete(outer);
  });

  const pike::Status st = loop.RunUntil(outer, base + 5s);
  REQUIRE(st.has_value());
}

TEST_CASE("ProcDriver surfaces structured spawn errors") {
  EventLoop loop;
  ProcDriver procs(loop);

  const auto empty = procs.Spawn({}, {}, {}, {});
  REQUIRE(!empty.has_value());
  CHECK(empty.error().code == pike::ErrorCode::kInvalidArgument);

  const auto missing =
      procs.Spawn({"/nonexistent/pike-no-such-binary"}, {}, {}, {});
  REQUIRE(!missing.has_value());
  CHECK(missing.error().code == pike::ErrorCode::kSubprocessFailed);
}
