#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace pike::ai {

// Provider-neutral thinking/reasoning budget requested for one inference
// call. Levels are ordered: kOff < kMinimal < ... < kMax. Adapters translate
// the level into a provider-specific conservative mapping; a model's
// ThinkingCapability bounds what the runtime will actually send.
enum class ThinkingLevel : std::uint8_t {
  kOff = 0,
  kMinimal,
  kLow,
  kMedium,
  kHigh,
  kXHigh,
  kMax,
};

// How an adapter expresses a non-off thinking level on the wire.
enum class ThinkingWireFormat : std::uint8_t {
  kNone = 0,        // No provider parameter; capability is informational.
  kOpenAiEffort,    // Chat Completions "reasoning_effort".
  kAnthropicBudget,  // Messages API "thinking.budget_tokens".
};

[[nodiscard]] constexpr std::string_view ThinkingLevelName(
    ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kOff:
      return "off";
    case ThinkingLevel::kMinimal:
      return "minimal";
    case ThinkingLevel::kLow:
      return "low";
    case ThinkingLevel::kMedium:
      return "medium";
    case ThinkingLevel::kHigh:
      return "high";
    case ThinkingLevel::kXHigh:
      return "xhigh";
    case ThinkingLevel::kMax:
      return "max";
  }
  return "off";
}

namespace thinking_detail {

inline constexpr char LowerAscii(char c) noexcept {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool EqualsIgnoreCase(std::string_view lhs,
                             std::string_view rhs) noexcept {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    if (LowerAscii(lhs[i]) != LowerAscii(rhs[i])) {
      return false;
    }
  }
  return true;
}

}  // namespace thinking_detail

// Parses canonical names ("off", "minimal", "low", "medium", "high",
// "xhigh", "max"). A few friendly aliases are accepted ("x-high", "none");
// an unknown name yields nullopt so configuration errors stay explicit.
[[nodiscard]] inline std::optional<ThinkingLevel> ParseThinkingLevel(
    std::string_view name) noexcept {
  using thinking_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "off") || EqualsIgnoreCase(name, "none")) {
    return ThinkingLevel::kOff;
  }
  if (EqualsIgnoreCase(name, "minimal") || EqualsIgnoreCase(name, "min")) {
    return ThinkingLevel::kMinimal;
  }
  if (EqualsIgnoreCase(name, "low")) {
    return ThinkingLevel::kLow;
  }
  if (EqualsIgnoreCase(name, "medium") || EqualsIgnoreCase(name, "med")) {
    return ThinkingLevel::kMedium;
  }
  if (EqualsIgnoreCase(name, "high")) {
    return ThinkingLevel::kHigh;
  }
  if (EqualsIgnoreCase(name, "xhigh") || EqualsIgnoreCase(name, "x-high")) {
    return ThinkingLevel::kXHigh;
  }
  if (EqualsIgnoreCase(name, "max")) {
    return ThinkingLevel::kMax;
  }
  return std::nullopt;
}

// Lowers a requested level to the model's ceiling. kOff is never raised.
[[nodiscard]] constexpr ThinkingLevel ClampThinkingLevel(
    ThinkingLevel requested, ThinkingLevel ceiling) noexcept {
  if (requested == ThinkingLevel::kOff) {
    return ThinkingLevel::kOff;
  }
  return static_cast<std::uint8_t>(requested) <=
                 static_cast<std::uint8_t>(ceiling)
             ? requested
             : ceiling;
}

[[nodiscard]] constexpr std::string_view ThinkingWireFormatName(
    ThinkingWireFormat format) noexcept {
  switch (format) {
    case ThinkingWireFormat::kNone:
      return "none";
    case ThinkingWireFormat::kOpenAiEffort:
      return "openai_effort";
    case ThinkingWireFormat::kAnthropicBudget:
      return "anthropic_budget";
  }
  return "none";
}

[[nodiscard]] inline std::optional<ThinkingWireFormat> ParseThinkingWireFormat(
    std::string_view name) noexcept {
  using thinking_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "none") || EqualsIgnoreCase(name, "off")) {
    return ThinkingWireFormat::kNone;
  }
  if (EqualsIgnoreCase(name, "openai") ||
      EqualsIgnoreCase(name, "openai_effort") ||
      EqualsIgnoreCase(name, "openai_reasoning_effort") ||
      EqualsIgnoreCase(name, "reasoning_effort")) {
    return ThinkingWireFormat::kOpenAiEffort;
  }
  if (EqualsIgnoreCase(name, "anthropic") ||
      EqualsIgnoreCase(name, "anthropic_budget") ||
      EqualsIgnoreCase(name, "anthropic_thinking_budget") ||
      EqualsIgnoreCase(name, "thinking_budget") ||
      EqualsIgnoreCase(name, "budget_tokens")) {
    return ThinkingWireFormat::kAnthropicBudget;
  }
  return std::nullopt;
}

}  // namespace pike::ai
