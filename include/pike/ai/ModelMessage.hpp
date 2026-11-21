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

// Text segment carried in structured user/tool content arrays or assistant
// turns. `signature` retains opaque provider metadata (e.g., OpenAI Responses
// or Gemini text signatures) across multi-turn history replay (ADR-0011).
struct TextBlock {
  std::string text{};
  std::string signature{};
  bool operator==(const TextBlock&) const = default;
};

// Inline base64-encoded image carried in user messages and tool results
// (ADR-0011).
struct ImageBlock {
  std::string data{};       // Base64-encoded image bytes.
  std::string mime_type{};  // e.g. "image/png", "image/jpeg", "image/webp".
  bool operator==(const ImageBlock&) const = default;
};

struct ThinkingBlock {
  std::string thinking{};
  std::string signature{};  // Opaque provider signature / replay payload.
  bool operator==(const ThinkingBlock&) const = default;
};

struct ToolUseBlock {
  std::string id{};          // Provider tool-call id (answers via kTool).
  std::string name{};        // Tool name.
  std::string input_json{};  // Verbatim JSON object text.
  bool operator==(const ToolUseBlock&) const = default;
};

// Mixed multimodal content item for kUser and kTool messages.
using ContentBlock = std::variant<TextBlock, ImageBlock>;

// Ordered structured content for multi-block assistant messages.
using AssistantBlock = std::variant<TextBlock, ThinkingBlock, ToolUseBlock>;

// One tool call requested by an assistant message.
struct ToolCallRef {
  std::string id{};
  std::string name{};
  std::string arguments{};  // Raw JSON object text.
  bool operator==(const ToolCallRef&) const = default;
};

struct ModelMessage {
  MessageRole role{MessageRole::kUser};
  std::string content{};
  // kAssistant only: ordered structured blocks. When empty, `content`
  // serializes as a plain string.
  std::vector<AssistantBlock> blocks{};
  // kTool only: id of the assistant tool_use this result answers.
  std::string tool_use_id{};
  // role == kTool: the tool call this message answers.
  std::string tool_call_id{};
  // role == kAssistant: the tool calls requested by this turn.
  std::vector<ToolCallRef> tool_calls{};
  // kUser and kTool: mixed TextBlock and ImageBlock content array. When
  // non-empty and containing any ImageBlock, gateways encode structured
  // multimodal content arrays rather than a plain string.
  std::vector<ContentBlock> content_blocks{};
};

}  // namespace pike::ai
