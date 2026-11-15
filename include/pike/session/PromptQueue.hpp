#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace pike::session {

// Delivery class of a user message that arrives while a Prompt Run is active
// (see GLOSSARY.md "Steering Message" / "Follow-Up Message").
//
//  - kSteer is injected as soon as the current assistant response and all of
//    its tool calls have completed, before the next model request.
//  - kFollowUp is injected only when no tool work and no steering message
//    remain, i.e. when the Prompt Run would otherwise settle.
enum class PromptDelivery : std::uint8_t {
  kSteer = 0,
  kFollowUp,
};

// One user message waiting to be injected into the active Prompt Run. `id` is
// stable within the session so a frontend can follow a message across Read
// Model patches without comparing text.
struct QueuedPrompt {
  std::uint64_t id{0};
  PromptDelivery delivery{PromptDelivery::kSteer};
  std::string text{};
  bool operator==(const QueuedPrompt&) const = default;
};

// Polled by the Turn Engine at the two injection boundaries of its model loop.
// Returns the oldest queued message of `delivery` and removes it from the
// queue, or nullopt when nothing of that class is pending. The empty function
// means "this run accepts no queued work".
//
// Injection policy belongs to the Turn Engine (it owns the run lifecycle);
// the queue itself and its Read Model projection belong to the Session
// Coordinator.
using PromptIntake =
    std::function<std::optional<QueuedPrompt>(PromptDelivery delivery)>;

}  // namespace pike::session
