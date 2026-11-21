#pragma once

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::test {

// Outer test-boundary helpers driving reactor-native async operations with
// EventLoop::RunUntil (permitted in tests/ per ADR-0012).

inline pike::Result<void> StreamSync(
    pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
    const pike::ai::InferenceRequest& request,
    pike::ai::ProviderAdapter::EventCallback on_event,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const pike::OpId done_op = loop.CreateOp();
  std::optional<pike::Result<void>> outcome{};
  auto started =
      adapter.StartStream(request, std::move(on_event),
                          [&loop, done_op, &outcome](pike::Result<void> res) {
                            outcome = std::move(res);
                            loop.Complete(done_op);
                          });
  if (!started.has_value()) {
    loop.Complete(done_op);
    return std::unexpected(std::move(started.error()));
  }
  if (!outcome.has_value()) {
    const pike::Status pumped =
        loop.RunUntil(done_op, pike::EventLoop::Now() + timeout);
    if (!pumped.has_value()) {
      (void)adapter.Cancel(*started);
      return std::unexpected(pumped.error());
    }
  }
  return outcome.has_value() ? std::move(*outcome)
                             : pike::Fail(pike::ErrorCode::kInternal,
                                          "stream completed without outcome");
}

inline pike::Result<void> StreamSync(
    pike::ai::MockAdapter& adapter, const pike::ai::InferenceRequest& request,
    pike::ai::ProviderAdapter::EventCallback on_event) {
  std::optional<pike::Result<void>> outcome{};
  auto started = adapter.StartStream(
      request, std::move(on_event),
      [&outcome](pike::Result<void> res) { outcome = std::move(res); });
  if (!started.has_value()) {
    return std::unexpected(std::move(started.error()));
  }
  return outcome.has_value()
             ? std::move(*outcome)
             : pike::Fail(pike::ErrorCode::kInternal,
                          "mock stream completed without outcome");
}

}  // namespace pike::test
