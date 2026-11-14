#pragma once

#include <cstdint>
#include <string>
#include <variant>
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

// Ordered structured content for multi-block assistant messages. Plain-text
// exchanges leave ModelMessage::blocks empty and use ModelMessage::content.
struct TextBlock {
  std::string text{};
  bool operator==(const TextBlock&) const = default;
};

struct ThinkingBlock {
  std::string thinking{};
  std::string signature{};  // Provider signature for history replay.
  bool operator==(const ThinkingBlock&) const = default;
};

struct ToolUseBlock {
  std::string id{};          // Provider tool-call id (answers via kTool).
  std::string name{};        // Tool name.
  std::string input_json{};  // Verbatim JSON object text.
  bool operator==(const ToolUseBlock&) const = default;
};

using AssistantBlock = std::variant<TextBlock, ThinkingBlock, ToolUseBlock>;

// One tool call requested by an assistant message.
struct ToolCallRef {
  std::string id{};
  std::string name{};
  std::string arguments{};  // Raw JSON object text.
};

struct ModelMessage {
  MessageRole role{MessageRole::kUser};
  std::string content{};
  // kAssistant only: ordered structured blocks. When empty, `content`
  // serializes as a plain string. Serializers reject non-empty blocks on
  // other roles.
  std::vector<AssistantBlock> blocks{};
  // kTool only: id of the assistant tool_use this result answers. `content`
  // carries the result text.
  std::string tool_use_id{};
  // role == kTool: the tool call this message answers.
  std::string tool_call_id{};
  // role == kAssistant: the tool calls requested by this turn.
  std::vector<ToolCallRef> tool_calls{};
};

}  // namespace pike::ai
