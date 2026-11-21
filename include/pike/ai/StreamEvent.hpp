#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace pike::ai {

struct TextDelta {
  std::string text{};
  bool operator==(const TextDelta&) const = default;
};

// Opaque provider signature associated with assistant text output. Retained
// verbatim in assistant history for multi-turn replay (ADR-0011).
struct TextSignature {
  std::string signature{};
  bool operator==(const TextSignature&) const = default;
};

struct ReasoningDelta {
  std::string text{};
  bool operator==(const ReasoningDelta&) const = default;
};

// Opaque provider signature for the current thinking block (Anthropic
// signature_delta, OpenRouter reasoning_details, or gateway reasoning
// signature). Retained verbatim in assistant history for multi-turn replay.
struct ThinkingSignature {
  std::string signature{};
  bool operator==(const ThinkingSignature&) const = default;
};

// Raw per-content-block projection of one tool call: a Start opens the
// provider's block slot and InputDeltas append its JSON fragments. Consumers
// that need complete calls should use ToolCallDelta/ToolCall instead.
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

// Per-component USD cost breakdown for one model turn (ADR-0011).
struct TokenCost {
  double input{0.0};
  double output{0.0};
  double cache_read{0.0};
  double cache_write{0.0};
  double total{0.0};
  // True when `total` was reported directly by the gateway/provider rather
  // than derived from catalog pricing.
  bool total_from_provider{false};
  bool operator==(const TokenCost&) const = default;
};

// Granular token usage, prompt-cache accounting, and optional cost breakdown
// matching pi's Usage contract (ADR-0011).
struct TokenUsage {
  // Non-cached input tokens (prompt tokens excluding cache_read/cache_write).
  std::int64_t input{0};
  // Output tokens (includes reasoning tokens when reported by OpenAI-style
  // APIs).
  std::int64_t output{0};
  std::int64_t cache_read{0};
  std::int64_t cache_write{0};
  // Subset of cache_write written with 1h retention when reported.
  std::optional<std::int64_t> cache_write_1h{};
  // Reasoning/thinking token count when reported by the gateway.
  std::optional<std::int64_t> reasoning{};
  std::int64_t total_tokens{0};
  // Per-component cost when reported by the gateway or derived from ModelInfo
  // pricing; nullopt when neither is available.
  std::optional<TokenCost> cost{};
  bool operator==(const TokenUsage&) const = default;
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
    std::variant<TextDelta, TextSignature, ReasoningDelta, ThinkingSignature,
                 ToolCallStart, ToolCallInputDelta, ToolCallDelta, ToolCall,
                 TokenUsage, StreamFinished>;

}  // namespace pike::ai
