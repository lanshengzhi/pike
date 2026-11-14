#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pike::ai {

// Product-neutral role for a model-visible message. Distinct from session-side
// ConversationRecord variants: adapters only ever see these.
enum class MessageRole : std::uint8_t {
  kSystem = 0,
  kUser,
  kAssistant,
  kTool,
};

// One tool call requested by an assistant message.
struct ToolCallRef {
  std::string id{};
  std::string name{};
  std::string arguments{};  // Raw JSON object text.
};

struct ModelMessage {
  MessageRole role{MessageRole::kUser};
  std::string content{};
  // role == kTool: the tool call this message answers.
  std::string tool_call_id{};
  // role == kAssistant: the tool calls requested by this turn.
  std::vector<ToolCallRef> tool_calls{};
};

}  // namespace pike::ai
