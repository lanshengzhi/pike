#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace pike::ai {

struct TextDelta {
  std::string text{};
  bool operator==(const TextDelta&) const = default;
};

// Opaque provider signature associated with assistant text output. Retained
// verbatim in assistant history for multi-turn replay.
struct TextSignature {
  std::string signature{};
  bool operator==(const TextSignature&) const = default;
};

struct ReasoningDelta {
  std::string text{};
  bool operator==(const ReasoningDelta&) const = default;
};

// Opaque provider signature for the current thinking block (Anthropic
// signature_delta, OpenRouter reasoning_details, or provider reasoning
// signature). Retained verbatim in assistant history for multi-turn replay.
struct ThinkingSignature {
  std::string signature{};
  bool operator==(const ThinkingSignature&) const = default;
};

// Origin of a model turn or aggregate session cost.
enum class CostSource : std::uint8_t {
  kUnknown = 0,
  kProvider,
  kEstimated,
};

[[nodiscard]] constexpr std::string_view CostSourceName(
    CostSource source) noexcept {
  switch (source) {
    case CostSource::kUnknown:
      return "unknown";
    case CostSource::kProvider:
      return "provider";
    case CostSource::kEstimated:
      return "estimated";
  }
  return "unknown";
}

// Per-component USD cost breakdown for one model turn.
struct TokenCost {
  double input{0.0};
  double output{0.0};
  double cache_read{0.0};
  double cache_write{0.0};
  double total{0.0};
  // True when `total` was reported directly by the provider rather
  // than derived from catalog pricing. Retained as the persisted compatibility
  // bit; Source() is the canonical three-state presentation contract.
  bool total_from_provider{false};
  // List-price equivalent of this turn when the provider-reported `total`
  // reflects a different billing basis (e.g. a subscription allowance that
  // reports `0`): the provider's own list cost when it sends one, otherwise
  // an estimate from catalog pricing. nullopt when unknown or when `total`
  // is itself a catalog estimate.
  std::optional<double> list_total{};

  [[nodiscard]] constexpr CostSource Source() const noexcept {
    return total_from_provider ? CostSource::kProvider : CostSource::kEstimated;
  }

  bool operator==(const TokenCost&) const = default;
};

// Granular token usage, prompt-cache accounting, and optional cost breakdown.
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

  constexpr void Accumulate(const TokenUsage& turn) noexcept {
    input += turn.input;
    output += turn.output;
    cache_read += turn.cache_read;
    cache_write += turn.cache_write;
    total_tokens += turn.total_tokens;
    if (turn.cache_write_1h) {
      cache_write_1h = cache_write_1h.value_or(0) + *turn.cache_write_1h;
    }
    if (turn.reasoning) {
      reasoning = reasoning.value_or(0) + *turn.reasoning;
    }
  }
};

enum class FinishReason : std::uint8_t {
  kStop = 0,
  kLength,
  kToolCalls,
  kContentFilter,
};

[[nodiscard]] constexpr std::string_view FinishReasonName(
    FinishReason reason) noexcept {
  switch (reason) {
    case FinishReason::kStop:
      return "stop";
    case FinishReason::kLength:
      return "length";
    case FinishReason::kToolCalls:
      return "tool_calls";
    case FinishReason::kContentFilter:
      return "content_filter";
  }
  return "stop";
}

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
  std::string item_id{};
  bool operator==(const ToolCall&) const = default;
};

struct StreamFinished {
  FinishReason reason{FinishReason::kStop};
  // Actual served model ID reported by the upstream response stream (e.g.,
  // Anthropic `message.model`, OpenAI `model` / `response.model`, Gemini
  // `modelVersion`), when available.
  std::string response_model{};
  bool operator==(const StreamFinished&) const = default;
};

using StreamEvent =
    std::variant<TextDelta, TextSignature, ReasoningDelta, ThinkingSignature,
                 ToolCallDelta, ToolCall, TokenUsage, StreamFinished>;

}  // namespace pike::ai
