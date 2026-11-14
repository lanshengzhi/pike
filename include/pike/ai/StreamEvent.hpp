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

// Normalized, provider-neutral stream event. Tool-call deltas join in T05.
using StreamEvent = std::variant<TextDelta, ReasoningDelta, Usage, StreamFinished>;

}  // namespace pike::ai
