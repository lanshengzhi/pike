#pragma once

#include "pike/ai/ModelMessage.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace pike::session {

// Delivery class of a user message that arrives while a Prompt Run is active:
// Steering interrupts at the next turn boundary; Follow-Up waits until the
// current run finishes.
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
  // Original submitted text, retained so queue rebuilding can re-submit it
  // without expanding an already-expanded skill or prompt template again.
  std::string raw_text{};
  std::vector<pike::ai::ImageBlock> images{};
  // True for runtime-injected notifications (e.g. completed Background Jobs)
  // that bypass user prompt expansion and commit as RuntimeContextDeltaRecord
  // rather than UserPromptRecord.
  bool synthetic{false};
  std::string synthetic_kind{};
  std::string details_json{};
  bool operator==(const QueuedPrompt&) const = default;
};

}  // namespace pike::session
