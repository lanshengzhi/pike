#pragma once

#include <cstdint>
#include <string>

namespace pike::ai {

// Product-neutral role for a model-visible message. Distinct from session-side
// ConversationRecord variants: adapters only ever see these.
enum class MessageRole : std::uint8_t {
  kSystem = 0,
  kUser,
  kAssistant,
  kTool,
};

struct ModelMessage {
  MessageRole role{MessageRole::kUser};
  std::string content{};
};

}  // namespace pike::ai
