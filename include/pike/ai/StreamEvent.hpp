#pragma once

#include <cstdint>
#include <string>
#include <variant>

namespace pike::ai {

struct TextDelta {
  std::string text{};
  bool operator==(const TextDelta&) const = default;
};

struct ReasoningDelta {
  std::string text{};
  bool operator==(const ReasoningDelta&) const = default;
};

// Provider signature for the current thinking block (Anthropic
// signature_delta). It must be retained verbatim in assistant history for
// extended-thinking/tool-use round trips.
struct ThinkingSignature {
  std::string signature{};
  bool operator==(const ThinkingSignature&) const = default;
};

// Raw per-content-block projection of one tool call: a Start opens the
// provider's block slot and InputDeltas append its JSON fragments. Anthropic
// emits this sequence alongside the normalized ToolCallDelta/ToolCall pair;
// consumers that need complete calls should use those instead.
struct ToolCallStart {
  std::int64_t index{0};
  std::string id{};
  std::string name{};
  bool operator==(const ToolCallStart&) const = default;
};

struct ToolCallInputDelta {
  std::int64_t index{0};
  std::string partial_json{};
  bool operator==(const ToolCallInputDelta&) const = default;
};

struct Usage {
  std::int64_t prompt_tokens{0};
  std::int64_t completion_tokens{0};
  std::int64_t total_tokens{0};
  bool operator==(const Usage&) const = default;
};

enum class FinishReason : std::uint8_t {
  kStop = 0,
  kLength,
  kToolCalls,
  kContentFilter,
};

// Incremental fragment of one tool call, keyed by the provider's stream
// index. `id` and `name` are set only on the first fragment for an index;
// later fragments carry `arguments_fragment` appends only. Consumers that
// need complete calls should wait for the reassembled ToolCall event.
struct ToolCallDelta {
  std::size_t index{0};
  std::string id{};
  std::string name{};
  std::string arguments_fragment{};
  bool operator==(const ToolCallDelta&) const = default;
};

// One fully reassembled tool call: the provider's per-index JSON argument
// fragments concatenated and validated. Emitted when the stream finishes so
// downstream consumers never join JSON fragments themselves.
struct ToolCall {
  std::size_t index{0};
  std::string id{};
  std::string name{};
  std::string arguments{};
  bool operator==(const ToolCall&) const = default;
};

struct StreamFinished {
  FinishReason reason{FinishReason::kStop};
  bool operator==(const StreamFinished&) const = default;
};

using StreamEvent =
    std::variant<TextDelta, ReasoningDelta, ThinkingSignature, ToolCallStart,
                 ToolCallInputDelta, ToolCallDelta, ToolCall, Usage,
                 StreamFinished>;

}  // namespace pike::ai
