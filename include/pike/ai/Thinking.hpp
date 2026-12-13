#pragma once

#include <cstddef>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace pike::ai {

// Provider-neutral thinking/reasoning budget requested for one inference
// call. Levels are ordered: kOff < kMinimal < ... < kMax. Adapters translate
// the level into a provider-specific conservative mapping; a model's
// `reasoning_levels` bounds what the runtime will actually send.
enum class ThinkingLevel : std::uint8_t {
  kOff = 0,
  kMinimal,
  kLow,
  kMedium,
  kHigh,
  kXHigh,
  kMax,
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

namespace ai_detail {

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

}  // namespace ai_detail

// Parses canonical names ("off", "minimal", "low", "medium", "high",
// "xhigh", "max"). A few friendly aliases are accepted ("x-high", "none");
// an unknown name yields nullopt so configuration errors stay explicit.
[[nodiscard]] inline std::optional<ThinkingLevel> ParseThinkingLevel(
    std::string_view name) noexcept {
  using ai_detail::EqualsIgnoreCase;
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

// Returns the ordered reasoning levels from kMinimal through `max_level`
// (empty when `max_level == kOff`).
[[nodiscard]] inline std::vector<ThinkingLevel> ThinkingLevelsUpTo(
    ThinkingLevel max_level) {
  static constexpr std::array<ThinkingLevel, 6> kOrdered = {
      ThinkingLevel::kMinimal, ThinkingLevel::kLow,   ThinkingLevel::kMedium,
      ThinkingLevel::kHigh,    ThinkingLevel::kXHigh, ThinkingLevel::kMax,
  };
  std::vector<ThinkingLevel> levels;
  if (max_level == ThinkingLevel::kOff) {
    return levels;
  }
  for (const ThinkingLevel level : kOrdered) {
    if (static_cast<std::uint8_t>(level) <=
        static_cast<std::uint8_t>(max_level)) {
      levels.push_back(level);
    }
  }
  return levels;
}

// Clamps a requested level against the model's advertised reasoning levels.
// kOff is never raised. If the exact level is supported it is preserved;
// otherwise the highest supported level below `requested` is chosen, falling
// back to the lowest supported level when every advertised level exceeds
// `requested`. An empty list disables thinking (kOff).
[[nodiscard]] inline ThinkingLevel ClampThinkingLevel(
    ThinkingLevel requested,
    std::span<const ThinkingLevel> supported) noexcept {
  if (requested == ThinkingLevel::kOff || supported.empty()) {
    return ThinkingLevel::kOff;
  }
  std::optional<ThinkingLevel> best_le{};
  std::optional<ThinkingLevel> lowest{};
  for (const ThinkingLevel level : supported) {
    if (level == ThinkingLevel::kOff) {
      continue;
    }
    if (!lowest.has_value() ||
        static_cast<std::uint8_t>(level) < static_cast<std::uint8_t>(*lowest)) {
      lowest = level;
    }
    if (level == requested) {
      return requested;
    }
    if (static_cast<std::uint8_t>(level) <
            static_cast<std::uint8_t>(requested) &&
        (!best_le.has_value() || static_cast<std::uint8_t>(level) >
                                     static_cast<std::uint8_t>(*best_le))) {
      best_le = level;
    }
  }
  if (best_le.has_value()) {
    return *best_le;
  }
  return lowest.value_or(ThinkingLevel::kOff);
}

// Optional user-configured token budgets for budget-based reasoning levels
// (Anthropic legacy extended thinking and Gemini 2.5 `thinkingBudget`).
struct ThinkingBudgets {
  std::optional<std::int32_t> minimal{};
  std::optional<std::int32_t> low{};
  std::optional<std::int32_t> medium{};
  std::optional<std::int32_t> high{};

  bool operator==(const ThinkingBudgets&) const = default;
};

[[nodiscard]] inline ThinkingBudgets MergeThinkingBudgets(
    const ThinkingBudgets& base, const ThinkingBudgets& override_budgets) {
  ThinkingBudgets out = base;
  if (override_budgets.minimal.has_value()) {
    out.minimal = override_budgets.minimal;
  }
  if (override_budgets.low.has_value()) {
    out.low = override_budgets.low;
  }
  if (override_budgets.medium.has_value()) {
    out.medium = override_budgets.medium;
  }
  if (override_budgets.high.has_value()) {
    out.high = override_budgets.high;
  }
  return out;
}

}  // namespace pike::ai
