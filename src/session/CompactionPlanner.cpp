#include "pike/session/CompactionPlanner.hpp"

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

constexpr std::string_view kCompactionSystemPrompt =
    "You are pike's context compaction summarizer. Summarize the conversation "
    "records so the coding agent can continue the same task after the older "
    "history is discarded. Preserve user intent, decisions, file paths, tool "
    "results, errors, and unfinished work. Do not call tools. Respond with the "
    "summary only.";

std::string RenderRecord(const ConversationRecord& record,
                         std::size_t max_record_bytes) {
  std::string text;
  std::visit(
      [&text](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          text = "User: ";
          text += value.text;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          text = "Assistant: ";
          text += value.text;
          if (!value.reasoning.empty()) {
            text += "\nReasoning: ";
            text += value.reasoning;
          }
          for (const ToolCallRecord& call : value.tool_calls) {
            text += "\nTool call ";
            text += call.name;
            text += "(";
            text += call.arguments;
            text += ")";
          }
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          text = "Tool result ";
          text += value.tool_name;
          text += (value.success ? " (ok): " : " (error): ");
          text += value.content;
          if (!value.success && !value.error_message.empty()) {
            text += "\nError[";
            text += value.error_code;
            text += "]: ";
            text += value.error_message;
          }
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          text = "User shell: ";
          text += value.command;
          text += "\nOutput: ";
          text += value.output;
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          text = "Branch summary: ";
          text += value.summary;
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          text = "Previous compaction summary: ";
          text += value.summary;
        }
      },
      record);
  return TruncateUtf8(text, max_record_bytes);
}

}  // namespace

std::string TruncateUtf8(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string{text};
  }
  if (max_bytes == 0) {
    return {};
  }
  std::size_t cut = max_bytes;
  // Move back to the start of the code point straddling the cut so the
  // retained prefix is always valid UTF-8.
  while (cut > 0 &&
         (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  return std::string{text.substr(0, cut)};
}

CompactionPlanner::CompactionPlanner(Config config) : config_(config) {
  if (config_.max_record_bytes == 0) {
    config_.max_record_bytes = 1;
  }
  if (config_.max_digest_bytes == 0) {
    config_.max_digest_bytes = 1;
  }
  if (config_.max_summary_bytes == 0) {
    config_.max_summary_bytes = 1;
  }
}

Result<CompactionPlan> CompactionPlanner::Plan(
    std::span<const ConversationRecord> records) const {
  if (records.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot compact an empty conversation");
  }

  std::vector<std::string> rendered;
  rendered.reserve(records.size());
  for (const ConversationRecord& record : records) {
    rendered.push_back(RenderRecord(record, config_.max_record_bytes));
  }

  // Keep the newest context that fits: recent user intent, tool results, and
  // unfinished work matter most when the older history is discarded.
  std::vector<std::string> selected;
  std::size_t used = 0;
  bool omitted = false;
  for (auto it = rendered.rbegin(); it != rendered.rend(); ++it) {
    const std::size_t separator = selected.empty() ? 0 : 1;
    if (used + separator + it->size() > config_.max_digest_bytes) {
      // Always retain a bounded piece of the newest record: it carries the
      // current user intent even when the digest budget is very small.
      if (selected.empty()) {
        selected.push_back(
            TruncateUtf8(*it, config_.max_digest_bytes));
        used = selected.back().size();
      }
      omitted = true;
      break;
    }
    used += separator + it->size();
    selected.push_back(*it);
  }
  std::reverse(selected.begin(), selected.end());

  CompactionPlan plan;
  plan.compacted_record_count = records.size();
  if (omitted) {
    plan.transcript_digest = "[Earlier records omitted]\n";
  }
  for (const std::string& part : selected) {
    if (!plan.transcript_digest.empty() &&
        plan.transcript_digest.back() != '\n') {
      plan.transcript_digest.push_back('\n');
    }
    plan.transcript_digest += part;
  }
  plan.transcript_digest =
      TruncateUtf8(plan.transcript_digest, config_.max_digest_bytes);

  std::string fallback =
      "Context compacted after " + std::to_string(records.size()) +
      (records.size() == 1 ? " record." : " records.");
  if (!plan.transcript_digest.empty()) {
    fallback += "\n";
    fallback += plan.transcript_digest;
  }
  plan.fallback_summary =
      TruncateUtf8(fallback, config_.max_summary_bytes);
  return plan;
}

Result<std::string> SummarizeWithProvider(
    pike::ai::ProviderAdapter& adapter, const CompactionPlan& plan,
    std::string_view model) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system = std::string{kCompactionSystemPrompt};
  request.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = "Conversation records to compact:\n" + plan.transcript_digest,
  });

  std::string summary;
  const auto status =
      adapter.Stream(request, [&summary](const pike::ai::StreamEvent& event) {
        if (const auto* delta = std::get_if<pike::ai::TextDelta>(&event)) {
          summary += delta->text;
        }
      });
  if (!status.has_value()) {
    return std::unexpected(status.error());
  }
  return summary;
}

}  // namespace pike::session
