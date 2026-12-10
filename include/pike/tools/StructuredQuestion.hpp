#pragma once

#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace pike::tools {

struct StructuredQuestionOption {
  std::string label{};
  std::string description{};
  std::optional<std::string> value{};
  std::optional<std::string> preview{};

  [[nodiscard]] std::string_view EffectiveValue() const noexcept
      PIKE_LIFETIMEBOUND {
    return (value.has_value() && !value->empty()) ? std::string_view{*value}
                                                  : std::string_view{label};
  }

  bool operator==(const StructuredQuestionOption&) const = default;
};

struct StructuredQuestionInitialAnswer {
  std::variant<std::string, std::vector<std::string>> value{std::string{}};
  bool operator==(const StructuredQuestionInitialAnswer&) const = default;
};

struct StructuredQuestionItem {
  std::string id{};
  std::string header{};
  std::string question{};
  std::vector<StructuredQuestionOption> options{};
  bool multi_select{false};
  std::optional<std::uint64_t> min_selections{};
  bool allow_custom_answer{true};
  std::optional<StructuredQuestionInitialAnswer> initial_answer{};
  bool required{true};

  bool operator==(const StructuredQuestionItem&) const = default;
};

struct StructuredQuestionRequest {
  std::string tool_call_id{};
  std::vector<StructuredQuestionItem> questions{};

  bool operator==(const StructuredQuestionRequest&) const = default;
};

enum class StructuredQuestionOutcome : std::uint8_t {
  kAnswered = 0,
  kCancelled,
};

[[nodiscard]] constexpr std::string_view StructuredQuestionOutcomeName(
    StructuredQuestionOutcome outcome) noexcept {
  switch (outcome) {
    case StructuredQuestionOutcome::kAnswered:
      return "answered";
    case StructuredQuestionOutcome::kCancelled:
      return "cancelled";
  }
  return "answered";
}

[[nodiscard]] constexpr std::optional<StructuredQuestionOutcome>
ParseStructuredQuestionOutcome(std::string_view name) noexcept {
  if (name == "answered") return StructuredQuestionOutcome::kAnswered;
  if (name == "cancelled") return StructuredQuestionOutcome::kCancelled;
  return std::nullopt;
}

struct StructuredQuestionAnswer {
  std::string question_id{};
  std::vector<std::string> selected_values{};
  std::optional<std::string> custom_text{};

  bool operator==(const StructuredQuestionAnswer&) const = default;
};

struct StructuredQuestionResponse {
  StructuredQuestionOutcome outcome{StructuredQuestionOutcome::kAnswered};
  std::vector<StructuredQuestionAnswer> answers{};

  bool operator==(const StructuredQuestionResponse&) const = default;
};

// Validates a submitted Structured Question response against the open
// StructuredQuestionRequest inside Headless Core BEFORE settling/popping the
// pending interaction. Returns `ErrorCode::kValidationError` on any violation.
[[nodiscard]] inline pike::Status ValidateStructuredQuestionResponse(
    const StructuredQuestionRequest& request,
    const StructuredQuestionResponse& response) {
  if (response.outcome == StructuredQuestionOutcome::kCancelled) {
    return pike::Ok();
  }

  std::unordered_map<std::string_view, const StructuredQuestionItem*>
      questions_by_id;
  questions_by_id.reserve(request.questions.size());
  for (const auto& q : request.questions) {
    questions_by_id.emplace(q.id, &q);
  }

  std::unordered_map<std::string_view, const StructuredQuestionAnswer*>
      answers_by_id;
  answers_by_id.reserve(response.answers.size());
  for (const auto& ans : response.answers) {
    const auto q_it = questions_by_id.find(ans.question_id);
    if (q_it == questions_by_id.end()) {
      return pike::Fail(pike::ErrorCode::kValidationError,
                        "unknown question_id '" + ans.question_id + "'");
    }
    if (!answers_by_id.emplace(ans.question_id, &ans).second) {
      return pike::Fail(
          pike::ErrorCode::kValidationError,
          "duplicate answer for question_id '" + ans.question_id + "'");
    }
    const StructuredQuestionItem& q = *q_it->second;
    const bool has_custom = ans.custom_text.has_value() &&
                            !pike::TrimAscii(*ans.custom_text).empty();
    if (has_custom && !q.allow_custom_answer) {
      return pike::Fail(
          pike::ErrorCode::kValidationError,
          "custom_text is not allowed for question '" + q.id + "'");
    }
    if (!q.multi_select && ans.selected_values.size() > 1U) {
      return pike::Fail(
          pike::ErrorCode::kValidationError,
          "question '" + q.id + "' does not allow multiple selections");
    }
    if (!ans.selected_values.empty()) {
      if (q.options.empty()) {
        return pike::Fail(pike::ErrorCode::kValidationError,
                          "question '" + q.id + "' has no selectable options");
      }
      std::unordered_set<std::string_view> seen_vals;
      for (const std::string& val : ans.selected_values) {
        const bool matches = std::any_of(
            q.options.begin(), q.options.end(),
            [&val](const StructuredQuestionOption& opt) {
              return val == opt.EffectiveValue() || val == opt.label;
            });
        if (!matches) {
          return pike::Fail(pike::ErrorCode::kValidationError,
                            "unknown selected value '" + val +
                                "' for question '" + q.id + "'");
        }
        if (!seen_vals.insert(val).second) {
          return pike::Fail(pike::ErrorCode::kValidationError,
                            "duplicate selected value '" + val +
                                "' for question '" + q.id + "'");
        }
      }
    }
  }

  for (const auto& q : request.questions) {
    const auto a_it = answers_by_id.find(q.id);
    const StructuredQuestionAnswer* ans =
        a_it != answers_by_id.end() ? a_it->second : nullptr;
    const std::size_t selected_count =
        ans != nullptr ? ans->selected_values.size() : 0U;
    const bool has_custom = ans != nullptr && ans->custom_text.has_value() &&
                            !pike::TrimAscii(*ans->custom_text).empty();
    const bool has_any_answer = selected_count > 0U || has_custom;

    if (q.required && !has_any_answer) {
      return pike::Fail(pike::ErrorCode::kValidationError,
                        "missing required answer for question '" + q.id + "'");
    }
    if (q.min_selections.has_value() && *q.min_selections > 0U &&
        (q.required || ans != nullptr)) {
      if (selected_count < *q.min_selections) {
        return pike::Fail(pike::ErrorCode::kValidationError,
                          "question '" + q.id + "' requires at least " +
                              std::to_string(*q.min_selections) +
                              " selection(s)");
      }
    }
  }

  return pike::Ok();
}

}  // namespace pike::tools
