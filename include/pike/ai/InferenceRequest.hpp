#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Prompt-cache retention hint forwarded to the local Model Gateway (ADR-0011).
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

struct SamplingParameters {
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};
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
// Session history types never appear here (see ADR-0004).
struct InferenceRequest {
  std::string model{};
  std::string system{};
  std::vector<ModelMessage> messages{};
  SamplingParameters sampling{};
  // Tool descriptors advertised for this request; empty when the run is
  // tool-less.
  std::vector<ToolSchema> tools{};
  // Unified thinking level. The gateway clamps this against the routed
  // model's advertised capabilities before dispatch.
  ThinkingLevel thinking{ThinkingLevel::kOff};
  // Optional prompt-cache retention override for this request; falls back to
  // gateway configuration and PIKE_CACHE_RETENTION when unset.
  std::optional<CacheRetention> cache_retention{};
};

}  // namespace pike::ai
