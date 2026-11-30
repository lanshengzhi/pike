#pragma once

#include "JsonTestHelpers.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace pike::test {

struct StreamCollector {
  std::string text;
  std::string reasoning;
  std::string thinking_signature;
  std::string text_signature;
  std::vector<ai::ToolCall> calls;
  std::optional<ai::TokenUsage> usage;
  std::optional<ai::FinishReason> finish;

  ai::ProviderAdapter::EventCallback Callback() {
    return [this](const ai::StreamEvent& event) {
      std::visit(
          Overloaded{
              [this](const ai::TextDelta& delta) { text += delta.text; },
              [this](const ai::ReasoningDelta& delta) {
                reasoning += delta.text;
              },
              [this](const ai::TextSignature& sig) {
                text_signature += sig.signature;
              },
              [this](const ai::ThinkingSignature& sig) {
                thinking_signature += sig.signature;
              },
              [this](const ai::ToolCall& call) { calls.push_back(call); },
              [this](const ai::TokenUsage& tokens) { usage = tokens; },
              [this](const ai::StreamFinished& done) { finish = done.reason; },
              [](const auto&) {},
          },
          event);
    };
  }
};

inline Status PumpStream(
    EventLoop& loop, Task<Status> stream,
    std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  std::optional<Status> outcome;
  auto operation =
      StartTask(loop, std::move(stream),
                [&outcome](Status result) { outcome = std::move(result); });
  auto pumped = loop.RunUntil(operation.op, EventLoop::Now() + timeout);
  if (!pumped.has_value()) {
    operation.Cancel();
  }
  REQUIRE(pumped.has_value());
  REQUIRE(outcome.has_value());
  return std::move(*outcome);
}

inline void CheckMissingApiKey(EventLoop& loop, ai::ProviderAdapter& adapter,
                               const ai::InferenceRequest& request) {
  const auto status =
      PumpStream(loop, adapter.Stream(request, {}), std::chrono::seconds{2});
  REQUIRE_FALSE(status.has_value());
  CHECK(status.error().code == ErrorCode::kAuthError);
}

}  // namespace pike::test
