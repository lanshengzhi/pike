#pragma once

#include "pike/ai/ModelRuntime.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <memory>
#include <optional>
#include <utility>

namespace pike::cli::detail {

// Owns a local single-threaded EventLoop, an untraced HttpClient, and a
// disk-backed ModelRuntime for standalone CLI subcommands (`pike provider`,
// `pike --list-models`). Member order guarantees safe RAII destruction:
//   runtime -> http -> loop.
struct CliModelRuntime {
  pike::EventLoop loop{};
  pike::HttpClient http{pike::HttpClient::CreateUntraced(loop)};
  std::unique_ptr<pike::ai::ModelRuntime> runtime{};

  CliModelRuntime() = default;
  ~CliModelRuntime() = default;

  CliModelRuntime(const CliModelRuntime&) = delete;
  CliModelRuntime& operator=(const CliModelRuntime&) = delete;
  CliModelRuntime(CliModelRuntime&&) = delete;
  CliModelRuntime& operator=(CliModelRuntime&&) = delete;

  [[nodiscard]] pike::ai::ModelRuntime& Runtime() noexcept { return *runtime; }
  [[nodiscard]] const pike::ai::ModelRuntime& Runtime() const noexcept {
    return *runtime;
  }

  [[nodiscard]] static pike::Result<std::unique_ptr<CliModelRuntime>> Open(
      pike::ai::OpenOptions options = {}) {
    auto host = std::make_unique<CliModelRuntime>();
    PIKE_ASSIGN_OR_RETURN(
        pike::ai::ModelRuntime rt,
        pike::ai::ModelRuntime::Open(host->http, std::move(options)));
    host->runtime = std::make_unique<pike::ai::ModelRuntime>(std::move(rt));
    return host;
  }
};

// CLI-entry helper that synchronously drives one `pike::Task<pike::Result<T>>`
// to completion on a standalone CLI `EventLoop` via `RunUntil`.
template <typename T>
[[nodiscard]] pike::Result<T> RunTaskSync(pike::EventLoop& loop,
                                          pike::Task<pike::Result<T>> task,
                                          std::chrono::milliseconds timeout) {
  std::optional<pike::Result<T>> result;
  pike::AsyncOp op = pike::StartTask(
      loop, std::move(task),
      [&result](pike::Result<T> res) { result = std::move(res); });
  if (!result.has_value() && op.op != 0) {
    const pike::Status pumped =
        loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
    if (!pumped.has_value()) {
      op.Cancel();
      return std::unexpected(pumped.error());
    }
  }
  if (!result.has_value()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "async CLI operation finished without a result");
  }
  return std::move(*result);
}

}  // namespace pike::cli::detail
