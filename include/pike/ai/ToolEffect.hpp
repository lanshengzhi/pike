#pragma once

#include "pike/support/JsonCodec.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace pike::ai {

// Typed fact describing whether a tool call took effect.
// Always set from actual execution state, never derived from message text.
enum class ToolEffect : std::uint8_t {
  kNotStarted = 0,
  kDefinitelyNoEffect,
  kTookEffect,
  kUnknown,
};

[[nodiscard]] constexpr std::string_view ToolEffectName(
    ToolEffect effect) noexcept {
  switch (effect) {
    case ToolEffect::kNotStarted:
      return "not_started";
    case ToolEffect::kDefinitelyNoEffect:
      return "definitely_no_effect";
    case ToolEffect::kTookEffect:
      return "took_effect";
    case ToolEffect::kUnknown:
      return "unknown";
  }
  return "unknown";
}

[[nodiscard]] constexpr std::optional<ToolEffect> ParseToolEffect(
    std::string_view name) noexcept {
  if (name == "not_started") return ToolEffect::kNotStarted;
  if (name == "definitely_no_effect") return ToolEffect::kDefinitelyNoEffect;
  if (name == "took_effect") return ToolEffect::kTookEffect;
  if (name == "unknown") return ToolEffect::kUnknown;
  return std::nullopt;
}

}  // namespace pike::ai

namespace pike::json {

template <>
struct JsonValueCodec<pike::ai::ToolEffect> {
  static Status Decode(View view, pike::ai::ToolEffect& out) {
    const auto raw = view.AsString();
    if (!raw.has_value()) {
      return Fail(ErrorCode::kInvalidArgument, "tool effect must be a string");
    }
    const auto parsed = pike::ai::ParseToolEffect(*raw);
    if (!parsed.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "unknown tool effect '" + std::string{*raw} + "'");
    }
    out = *parsed;
    return Ok();
  }

  static void Encode(Writer& writer, const pike::ai::ToolEffect& val) {
    writer.Elem(pike::ai::ToolEffectName(val));
  }
};

}  // namespace pike::json
