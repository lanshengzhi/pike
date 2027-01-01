#pragma once

#include "pike/ai/ToolEffect.hpp"

#include <cstdint>
#include <optional>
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
// or Gemini text signatures) across multi-turn history replay.
struct TextBlock {
  std::string text{};
  std::string signature{};
  bool operator==(const TextBlock&) const = default;
};

// Inline base64-encoded image carried in user messages and tool results.
struct ImageBlock {
  std::string data{};       // Base64-encoded image bytes.
  std::string mime_type{};  // e.g. "image/png", "image/jpeg", "image/webp".
  bool operator==(const ImageBlock&) const = default;
};

// Inline base64-encoded PDF document carried in user messages.
struct DocumentBlock {
  std::string media_type{"application/pdf"};
  std::string data_base64{};
  std::string filename{};
  std::optional<std::uint32_t> page_count{};
  bool operator==(const DocumentBlock&) const = default;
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
  std::string item_id{};     // Optional provider item id (e.g. fc_*/ctc_*).
  bool operator==(const ToolUseBlock&) const = default;
};

// Mixed multimodal content item for kUser and kTool messages.
using ContentBlock = std::variant<TextBlock, ImageBlock, DocumentBlock>;

// Ordered structured content for multi-block assistant messages.
using AssistantBlock = std::variant<TextBlock, ThinkingBlock, ToolUseBlock>;

struct ModelMessage {
  MessageRole role{MessageRole::kUser};
  std::string content{};
  // kAssistant only: ordered structured blocks (TextBlock, ThinkingBlock,
  // ToolUseBlock). Tool calls live here as ToolUseBlock entries; when empty,
  // `content` serializes as a plain string.
  std::vector<AssistantBlock> blocks{};
  // role == kTool: the tool call id this result answers.
  std::string tool_call_id{};
  // role == kTool: typed effect fact for this tool result.
  std::optional<ToolEffect> tool_effect{};
  // kUser and kTool: mixed TextBlock and ImageBlock content array. When
  // non-empty and containing any ImageBlock, gateways encode structured
  // multimodal content arrays rather than a plain string.
  std::vector<ContentBlock> content_blocks{};

  bool operator==(const ModelMessage&) const = default;
};

}  // namespace pike::ai
