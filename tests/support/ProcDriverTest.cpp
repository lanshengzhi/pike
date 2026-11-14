#include <doctest/doctest.h>

#include "pike/support/ProcDriver.hpp"

#include <signal.h>

#include <string>
#include <utility>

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
