#pragma once

#include <doctest/doctest.h>

#include "TestUtils.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <cerrno>
#include <chrono>
#include <memory>
#include <sys/wait.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::test {

inline ProcDriver::Outcome RunCmd(
    EventLoop& loop, ProcDriver& driver, std::vector<std::string> argv,
    ProcDriver::SpawnConfig config = {}, std::string_view input = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
  auto outcome = std::make_shared<std::optional<ProcDriver::Outcome>>();
  auto started =
      driver.Spawn(std::move(argv), std::move(config), {},
                   [outcome](OpId, const ProcDriver::Outcome& result) {
                     *outcome = result;
                   });
  REQUIRE(started.has_value());
  if (!input.empty()) {
    REQUIRE(driver.WriteStdin(*started, input).has_value());
    REQUIRE(driver.CloseStdin(*started).has_value());
  }
  const auto status = loop.RunUntil(*started, EventLoop::Now() + timeout);
  if (!status.has_value()) {
    (void)driver.Cancel(*started);
  }
  REQUIRE(status.has_value());
  REQUIRE(outcome->has_value());
  return std::move(*outcome).value_or(ProcDriver::Outcome{});
}

// Give the reactor first refusal on each reap. Drive a final dispatch so its
// watcher can observe ECHILD if the test's waitpid reaped a ready child.
inline void PumpUntilChildrenReaped(EventLoop& loop) {
  const auto beat = [&loop] {
    (void)PumpTick(loop, EventLoop::Now() + std::chrono::seconds{1},
                   std::chrono::milliseconds{5});
  };
  int status = 0;
  for (int attempt = 0; attempt < 100; ++attempt) {
    errno = 0;
    if (::waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD) {
      break;
    }
    beat();
  }
  beat();
}

}  // namespace pike::test
