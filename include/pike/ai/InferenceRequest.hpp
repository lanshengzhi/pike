#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"

#include <absl/container/inlined_vector.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Prompt-cache retention policy requested on an Inference Request (ADR-0014).
enum class CacheRetention : std::uint8_t {
  kNone = 0,
  kShort,
  kLong,
};

[[nodiscard]] constexpr std::string_view CacheRetentionName(
    CacheRetention retention) noexcept {
  switch (retention) {
    case CacheRetention::kNone:
      return "none";
    case CacheRetention::kShort:
      return "short";
    case CacheRetention::kLong:
      return "long";
  }
  return "short";
}

[[nodiscard]] inline std::optional<CacheRetention> ParseCacheRetention(
    std::string_view name) noexcept {
  using ai_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "none")) {
    return CacheRetention::kNone;
  }
  if (EqualsIgnoreCase(name, "short")) {
    return CacheRetention::kShort;
  }
  if (EqualsIgnoreCase(name, "long")) {
    return CacheRetention::kLong;
  }
  return std::nullopt;
}

// Provider-neutral prompt-cache breakpoint plan computed by ContextCompiler
// and projected onto provider-native cache primitives (e.g., Anthropic
// `cache_control` breakpoints and OpenAI `prompt_cache_key`).
struct CachePlan {
  CacheRetention retention{CacheRetention::kShort};
  bool cache_system{true};
  bool cache_tools{true};
  absl::InlinedVector<std::size_t, 2> message_breakpoints{};

  bool operator==(const CachePlan&) const = default;
};

struct SamplingParameters {
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};

  bool operator==(const SamplingParameters&) const = default;
};

// Product-neutral descriptor of one tool the model may call, in JSON-Schema
// shape (OpenAI function-calling compatible). `parameters_json` holds a
// complete JSON Schema object for the arguments.
struct ToolSchema {
  std::string name{};
  std::string description{};
  std::string parameters_json{};
  bool operator==(const ToolSchema&) const = default;
};

// Standardized, product-neutral model input sent to a Provider Adapter.
// Session history types never appear here (see ADR-0004, ADR-0014).
struct InferenceRequest {
  std::string model{};
  std::string system{};
  std::vector<ModelMessage> messages{};
  SamplingParameters sampling{};
  // Tool descriptors advertised for this request; empty when tool-less.
  std::vector<ToolSchema> tools{};
  // Unified thinking level clamped against the routed model's capabilities.
  ThinkingLevel thinking{ThinkingLevel::kOff};
  // Stable session correlation key used for deterministic prompt-cache routing.
  std::string session_id{};
  // Monotonic prefix cache plan computed by ContextCompiler.
  CachePlan cache{};
};

}  // namespace pike::ai
