#include "pike/session/CompactionPlanner.hpp"

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

// Structured checkpoint format shared by first and iterative summaries. It
// mirrors pi's compaction output so a resumed agent keeps goal, constraints,
// progress, decisions, next steps, and critical context.
constexpr std::string_view kSummaryFormat =
    "Use this EXACT format:\n"
    "## Goal\n"
    "[What the user is trying to accomplish]\n\n"
    "## Constraints & Preferences\n"
    "- [Requirements mentioned by the user]\n\n"
    "## Progress\n"
    "### Done\n"
    "- [x] [Completed tasks]\n\n"
    "### In Progress\n"
    "- [ ] [Current work]\n\n"
    "### Blocked\n"
    "- [Issues, if any]\n\n"
    "## Key Decisions\n"
    "- **[Decision]**: [Rationale]\n\n"
    "## Next Steps\n"
    "1. [What should happen next]\n\n"
    "## Critical Context\n"
    "- [Data needed to continue: file paths, function names, errors]\n";

constexpr std::string_view kSummarizationSystemPrompt =
    "You are pike's context compaction summarizer. The messages you receive "
    "are a conversation to summarize, not a conversation to continue. Create "
    "a structured checkpoint summary that another model will use to continue "
    "the same coding task after the older history is discarded. Preserve exact "
    "file paths, function names, commands, tool results, decisions, errors, "
    "and unfinished work. Never call tools. Respond with the summary only.";

constexpr std::string_view kInitialSummarizationPrompt =
    "Create a structured context checkpoint summary from the conversation "
    "above.";

constexpr std::string_view kUpdateSummarizationPrompt =
    "The conversation above contains NEW messages to incorporate into the "
    "existing summary provided in <previous-summary> tags. Update the existing "
    "summary instead of replacing it: preserve all still-relevant information, "
    "move completed work to Done, refresh Next Steps, and keep exact file "
    "paths, function names, and error messages.";

constexpr std::string_view kTurnPrefixPrompt =
    "The conversation ends in the middle of a user turn. Keep the original "
    "request and the progress made before the cut, because the later messages "
    "in that turn are retained verbatim after the summary.";

bool IsBoundary(const ConversationRecord& record) {
  return std::holds_alternative<CompactionBoundaryRecord>(record);
}

// Run outcome markers are session bookkeeping, not conversation facts; they
// are skipped by digests like boundaries (ADR-0007).
bool IsRunOutcome(const ConversationRecord& record) {
  return std::holds_alternative<RunOutcomeRecord>(record);
}

bool IsToolResult(const ConversationRecord& record) {
  return std::holds_alternative<ToolExecutionRecord>(record);
}

bool StartsTurn(const ConversationRecord& record) {
  return std::holds_alternative<UserPromptRecord>(record) ||
         std::holds_alternative<UserBashRecord>(record) ||
         std::holds_alternative<BranchSummaryRecord>(record) ||
         std::holds_alternative<CompactionBoundaryRecord>(record);
}

// Renders one record for the summarizer. Thinking is omitted like pi: replayed
// reasoning is usually not part of the live model context, and including it can
// make the summary request larger than the context it summarizes.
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
          for (const ToolCallRecord& call : value.tool_calls) {
            text += "\nAssistant tool call: ";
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
        } else if constexpr (std::is_same_v<T, RunOutcomeRecord>) {
          // Never selected into digests (see IsRunOutcome); rendered only so
          // token estimation sees a determined value for every record kind.
          text = "Run outcome: ";
          text += value.outcome;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return TruncateUtf8(text, max_record_bytes);
}

// Digest selection: keep the newest summarized records that fit, prefixing a
// marker when older records were dropped.
std::string BuildDigest(std::span<const CompactionEntry> entries,
                        std::size_t span_start, std::size_t cut,
                        const CompactionPlanner::Config& config) {
  std::vector<std::string> rendered;
  rendered.reserve(cut - span_start);
  for (std::size_t i = span_start; i < cut; ++i) {
    if (IsBoundary(*entries[i].record) || IsRunOutcome(*entries[i].record)) {
      continue;  // The previous summary is passed separately; run outcome
                 // markers carry no conversation fact.
    }
    rendered.push_back(
        RenderRecord(*entries[i].record, config.max_record_bytes));
  }

  // Reserve room for the omission marker up front so the final truncation
  // never cuts into the newest record that must survive.
  constexpr std::string_view kOmittedMarker = "[Earlier records omitted]\n";
  const std::size_t marker_bytes = kOmittedMarker.size();
  const std::size_t budget = config.max_digest_bytes > marker_bytes
                                 ? config.max_digest_bytes - marker_bytes
                                 : 0;
  std::vector<std::string> selected;
  std::size_t used = 0;
  bool omitted = false;
  for (auto it = rendered.rbegin(); it != rendered.rend(); ++it) {
    const std::size_t separator = selected.empty() ? 0 : 1;
    if (used + separator + it->size() > budget) {
      if (selected.empty()) {
        selected.push_back(TruncateUtf8(*it, budget));
      }
      omitted = true;
      break;
    }
    used += separator + it->size();
    selected.push_back(*it);
  }
  std::reverse(selected.begin(), selected.end());

  std::string digest;
  if (omitted) {
    digest = std::string{kOmittedMarker};
  }
  for (const std::string& part : selected) {
    if (!digest.empty() && digest.back() != '\n') {
      digest.push_back('\n');
    }
    digest += part;
  }
  return TruncateUtf8(digest, config.max_digest_bytes);
}

}  // namespace

std::size_t DefaultTokenEstimate(std::string_view text) noexcept {
  return text.size() / 4 + (text.size() % 4 == 0 ? 0 : 1);
}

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
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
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

std::size_t CompactionPlanner::EstimateTextTokens(std::string_view text) const {
  if (config_.token_estimator) {
    return config_.token_estimator(text);
  }
  return DefaultTokenEstimate(text);
}

std::size_t CompactionPlanner::EstimateRecordTokens(
    const ConversationRecord& record) const {
  return EstimateTextTokens(
      RenderRecord(record, std::numeric_limits<std::size_t>::max()));
}

std::size_t CompactionPlanner::EstimateRequestTokens(
    const pike::ai::InferenceRequest& request) const {
  std::size_t total = EstimateTextTokens(request.system);
  for (const pike::ai::ToolSchema& tool : request.tools) {
    total += EstimateTextTokens(tool.name);
    total += EstimateTextTokens(tool.description);
    total += EstimateTextTokens(tool.parameters_json);
  }
  for (const pike::ai::ModelMessage& message : request.messages) {
    total += EstimateTextTokens(message.tool_use_id);
    if (message.role == pike::ai::MessageRole::kAssistant &&
        !message.blocks.empty()) {
      for (const pike::ai::AssistantBlock& block : message.blocks) {
        std::visit(
            [&total, this](const auto& value) {
              using T = std::decay_t<decltype(value)>;
              if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
                total += EstimateTextTokens(value.text);
              } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
                total += EstimateTextTokens(value.thinking);
              } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
                total += EstimateTextTokens(value.name);
                total += EstimateTextTokens(value.input_json);
              } else {
                static_assert(kAlwaysFalse<T>, "unhandled assistant block");
              }
            },
            block);
      }
      continue;
    }
    total += EstimateTextTokens(message.content);
    for (const pike::ai::ToolCallRef& call : message.tool_calls) {
      total += EstimateTextTokens(call.name);
      total += EstimateTextTokens(call.arguments);
    }
  }
  return total;
}

bool CompactionPlanner::ProactiveEnabled() const noexcept {
  return config_.enabled && config_.context_window_tokens > 0 &&
         config_.context_window_tokens > config_.reserve_tokens;
}

std::size_t CompactionPlanner::ContextTokenLimit() const noexcept {
  if (!ProactiveEnabled()) {
    return 0;
  }
  return config_.context_window_tokens - config_.reserve_tokens;
}

bool CompactionPlanner::ShouldCompact(
    std::size_t estimated_tokens) const noexcept {
  const std::size_t limit = ContextTokenLimit();
  return limit > 0 && estimated_tokens > limit;
}

Result<CompactionPlan> CompactionPlanner::Plan(
    std::span<const ConversationRecord> records,
    CompactionPlanOptions options) const {
  std::vector<CompactionEntry> entries;
  entries.reserve(records.size());
  for (const ConversationRecord& record : records) {
    entries.push_back(CompactionEntry{.record_id = {}, .record = &record});
  }
  return Plan(std::span<const CompactionEntry>{entries}, options);
}

namespace {

std::size_t FindLastBoundary(std::span<const CompactionEntry> entries) {
  for (std::size_t i = entries.size(); i > 0; --i) {
    if (IsBoundary(*entries[i - 1].record)) {
      return i - 1;
    }
  }
  return entries.size();
}

std::size_t ResolveSpanStart(std::span<const CompactionEntry> entries,
                             std::size_t last_boundary,
                             std::string& previous_summary) {
  std::size_t span_start = 0;
  if (last_boundary < entries.size()) {
    const auto& boundary =
        std::get<CompactionBoundaryRecord>(*entries[last_boundary].record);
    previous_summary = boundary.summary;
    bool resolved = false;
    if (!boundary.first_kept_record_id.empty()) {
      for (std::size_t i = 0; i < last_boundary; ++i) {
        if (entries[i].record_id == boundary.first_kept_record_id) {
          span_start = i;
          resolved = true;
          break;
        }
      }
    }
    if (!resolved && boundary.kept_record_count > 0 &&
        boundary.kept_record_count <= last_boundary) {
      span_start = last_boundary - boundary.kept_record_count;
      resolved = true;
    }
    if (!resolved) {
      // Legacy or count-less boundary: only its summary is known, so the
      // replacement starts at the boundary itself.
      span_start = last_boundary;
    }
    // Never reopen a span that still contains an older boundary summary; the
    // model-visible chain must stay summary -> retained records.
    for (std::size_t i = last_boundary; i > 0; --i) {
      if (IsBoundary(*entries[i - 1].record)) {
        if (span_start <= i - 1) {
          span_start = i;
        }
        break;
      }
    }
  }

  // A summarized prefix must not begin with an orphan tool result. Walking
  // backwards adds the assistant tool call that produced it.
  while (span_start > 0 && IsToolResult(*entries[span_start].record)) {
    --span_start;
  }
  return span_start;
}

std::size_t ChooseCutPoint(const CompactionPlanner& planner,
                           std::span<const CompactionEntry> entries,
                           std::size_t span_start,
                           std::size_t keep_recent_tokens, bool force) {
  const std::size_t count = entries.size();
  // Valid cut points are model-visible records that are not tool results (a
  // tool result must stay with its tool call) and not boundaries (the previous
  // summary is carried separately).
  std::vector<std::size_t> cut_points;
  cut_points.reserve(count - span_start);
  for (std::size_t i = span_start; i < count; ++i) {
    const ConversationRecord& record = *entries[i].record;
    if (IsToolResult(record) || IsBoundary(record)) {
      continue;
    }
    cut_points.push_back(i);
  }
  if (cut_points.empty()) {
    return count;
  }

  std::size_t accumulated = 0;
  for (std::size_t i = count; i > span_start; --i) {
    accumulated += planner.EstimateRecordTokens(*entries[i - 1].record);
    if (accumulated >= keep_recent_tokens) {
      const auto it =
          std::lower_bound(cut_points.begin(), cut_points.end(), i - 1);
      return it != cut_points.end() ? *it : cut_points.back();
    }
  }
  // Everything is recent: a normal pass has nothing old enough to replace.
  // Overflow recovery forces progress instead.
  return force ? count : cut_points.front();
}

bool IsSplitTurnCut(std::span<const CompactionEntry> entries,
                    std::size_t span_start, std::size_t cut) {
  if (cut >= entries.size() || StartsTurn(*entries[cut].record)) {
    return false;
  }
  for (std::size_t i = cut; i > span_start; --i) {
    if (StartsTurn(*entries[i - 1].record)) {
      return true;
    }
  }
  return false;
}

}  // namespace

Result<CompactionPlan> CompactionPlanner::Plan(
    std::span<const CompactionEntry> entries,
    CompactionPlanOptions options) const {
  const std::size_t count = entries.size();
  if (count == 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot compact an empty conversation");
  }
  for (const CompactionEntry& entry : entries) {
    if (entry.record == nullptr) {
      return Fail(ErrorCode::kInvalidArgument,
                  "compaction entry has no conversation record");
    }
  }

  // The newest boundary owns the retained suffix: repeated compaction starts
  // from its first kept record, not from the session start.
  const std::size_t last_boundary = FindLastBoundary(entries);
  std::string previous_summary;
  const std::size_t span_start =
      ResolveSpanStart(entries, last_boundary, previous_summary);

  std::size_t cut = ChooseCutPoint(*this, entries, span_start,
                                   config_.keep_recent_tokens, options.force);
  if (!options.force && cut <= span_start) {
    return CompactionPlan{};
  }
  if (options.force && cut <= span_start) {
    cut = count;
  }
  // The previous boundary belongs to the replaced prefix whenever there are
  // new records after it, so the summary chain never keeps two summaries.
  if (last_boundary < count && cut <= last_boundary) {
    cut = last_boundary + 1;
  }

  std::size_t content_count = 0;
  for (std::size_t i = span_start; i < cut; ++i) {
    if (!IsBoundary(*entries[i].record)) {
      ++content_count;
    }
  }
  if (content_count == 0) {
    // Repeated compaction with nothing new since the last boundary.
    return CompactionPlan{};
  }

  CompactionPlan plan;
  plan.compacted_record_count = cut - span_start;
  plan.kept_record_count = count - cut;
  plan.previous_summary =
      last_boundary < cut ? previous_summary : std::string{};
  if (cut < count && !entries[cut].record_id.empty()) {
    plan.first_kept_record_id = std::string{entries[cut].record_id};
  }
  plan.is_split_turn = IsSplitTurnCut(entries, span_start, cut);

  plan.max_summary_tokens =
      std::max<std::size_t>(256, config_.max_summary_bytes / 4);
  plan.transcript_digest = BuildDigest(entries, span_start, cut, config_);

  std::string fallback =
      "Context compacted after " + std::to_string(plan.compacted_record_count) +
      (plan.compacted_record_count == 1 ? " record." : " records.");
  if (!plan.transcript_digest.empty()) {
    fallback += "\n";
    fallback += plan.transcript_digest;
  }
  plan.fallback_summary = TruncateUtf8(fallback, config_.max_summary_bytes);
  return plan;
}

Result<std::string> SummarizeWithProvider(pike::ai::ProviderAdapter& adapter,
                                          const CompactionPlan& plan,
                                          std::string_view model) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system = std::string{kSummarizationSystemPrompt};

  std::string prompt;
  if (!plan.transcript_digest.empty()) {
    prompt += "<conversation>\n";
    prompt += plan.transcript_digest;
    prompt += "\n</conversation>\n\n";
  }
  if (!plan.previous_summary.empty()) {
    prompt += "<previous-summary>\n";
    prompt += plan.previous_summary;
    prompt += "\n</previous-summary>\n\n";
  }
  prompt += plan.previous_summary.empty() ? kInitialSummarizationPrompt
                                          : kUpdateSummarizationPrompt;
  prompt += "\n\n";
  prompt += kSummaryFormat;
  if (plan.is_split_turn) {
    prompt += "\n";
    prompt += kTurnPrefixPrompt;
    prompt += "\n";
  }
  if (!plan.custom_instructions.empty()) {
    prompt += "\nAdditional focus for this summary: ";
    prompt += plan.custom_instructions;
  }

  request.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = std::move(prompt),
  });
  // Bound the generation so one summary cannot consume the whole context
  // window it is trying to free.
  const std::size_t summary_tokens =
      std::max<std::size_t>(256, plan.max_summary_tokens);
  request.sampling.max_tokens = static_cast<std::int32_t>(std::min<std::size_t>(
      summary_tokens,
      static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())));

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
