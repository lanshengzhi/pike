#pragma once

#include <doctest/doctest.h>

#include "TestUtils.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <cerrno>
#include <csignal>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <utility>
#include <vector>

namespace pike::test {

// Simulate a status consumed before pidfd dispatch, without racing another
// waiter or changing the signal disposition for the rest of the suite.
class ScopedLostChildStatus {
 public:
  ScopedLostChildStatus() {
    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    action.sa_flags = SA_NOCLDWAIT;
    REQUIRE(::sigaction(SIGCHLD, &action, &saved_) == 0);
  }
  ~ScopedLostChildStatus() { (void)::sigaction(SIGCHLD, &saved_, nullptr); }
  ScopedLostChildStatus(const ScopedLostChildStatus&) = delete;
  ScopedLostChildStatus& operator=(const ScopedLostChildStatus&) = delete;

 private:
  struct sigaction saved_{};
};

inline ProcDriver::Outcome RunCmd(
    EventLoop& loop, ProcDriver& driver, std::vector<std::string> argv,
    ProcDriver::SpawnConfig cfg = {}, std::string_view input = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  auto out = std::make_shared<std::optional<ProcDriver::Outcome>>();
  auto op =
      driver.Spawn(std::move(argv), std::move(cfg), {},
                   [out](OpId, const ProcDriver::Outcome& r) { *out = r; });
  REQUIRE(op.has_value());
  if (!input.empty()) {
    REQUIRE(driver.WriteStdin(*op, input).has_value());
    REQUIRE(driver.CloseStdin(*op).has_value());
  }
  const auto st = loop.RunUntil(*op, EventLoop::Now() + timeout);
  if (!st.has_value()) (void)driver.Cancel(*op);
  REQUIRE(st.has_value());
  REQUIRE(out->has_value());
  return std::move(*out).value_or(ProcDriver::Outcome{});
}

inline void PumpUntilChildrenReaped(EventLoop& loop) {
  auto beat = [&loop] {
    (void)PumpTick(loop, EventLoop::Now() + std::chrono::seconds{1},
                   std::chrono::milliseconds{5});
  };
  for (int i = 0, st = 0; i < 100; ++i) {
    errno = 0;
    if (::waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD) break;
    beat();
  }
  beat();
}

}  // namespace pike::test
