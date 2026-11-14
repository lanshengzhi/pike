#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <span>
#include <string_view>

namespace pike::session {

// Stateless policy step that compiles a branch's Conversation Records and a
// system prompt into a product-neutral Inference Request (ADR-0004). Session
// history types never leak into pike_ai.
class ContextCompiler {
 public:
  [[nodiscard]] pike::ai::InferenceRequest Compile(
      std::string_view system_prompt,
      std::span<const ConversationRecord> records,
      std::string_view model = {}) const;
};

}  // namespace pike::session
