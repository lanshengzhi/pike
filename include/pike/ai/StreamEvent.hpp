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

// Incremental tool-call reconstruction. `index` is the provider-neutral call
// slot (Anthropic content-block index, OpenAI tool_calls index): a Start
// opens the slot and InputDeltas append JSON fragments until the stream
// finishes. Introduced for T08; T05 consumes them.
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

struct StreamFinished {
  FinishReason reason{FinishReason::kStop};
  bool operator==(const StreamFinished&) const = default;
};

// Normalized, provider-neutral stream event.
using StreamEvent = std::variant<TextDelta, ReasoningDelta, ToolCallStart,
                                 ToolCallInputDelta, Usage, StreamFinished>;

}  // namespace pike::ai
