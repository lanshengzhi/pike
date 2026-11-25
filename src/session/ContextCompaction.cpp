#include "ContextCompaction.hpp"

#include "ContextWindow.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

// Structured checkpoint format shared by first and iterative summaries so a
// resumed agent keeps goal, constraints, progress, decisions, next steps, and
// critical context.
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

std::size_t DefaultTokenEstimate(std::string_view text) noexcept {
  return text.size() / 4 + (text.size() % 4 == 0 ? 0 : 1);
}

std::size_t EstimateTextTokens(const CompactionConfig& config,
                               std::string_view text) {
  if (config.token_estimator) {
    return config.token_estimator(text);
  }
  return DefaultTokenEstimate(text);
}

// Truncates to at most max_bytes without splitting a UTF-8 code point.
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

bool StartsTurn(const ConversationRecord& record) noexcept {
  if (const auto* bash = std::get_if<UserBashRecord>(&record)) {
    return !bash->exclude_from_context;
  }
  return std::holds_alternative<UserPromptRecord>(record) ||
         std::holds_alternative<BranchSummaryRecord>(record) ||
         std::holds_alternative<CompactionBoundaryRecord>(record);
}

void RenderAssistantBlock(const pike::ai::AssistantBlock& block,
                          std::string& text) {
  std::visit(
      [&text](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
          text += item.text;
        } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
          text += "\nAssistant tool call: ";
          text += item.name;
          text += "(";
          text += item.input_json;
          text += ")";
        } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
          // Reasoning blocks stay out of transcript digests.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled assistant block");
        }
      },
      block);
}

std::string RenderRecord(const ConversationRecord& record,
                         std::size_t max_record_bytes) {
  std::string text;
  std::visit(
      [&text](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          text = "User: ";
          if (!value.text.empty()) {
            text += value.text;
          } else {
            for (const pike::ai::ContentBlock& blk : value.content_blocks) {
              if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
                text += tb->text;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          if (!value.content.empty()) {
            text = "Runtime context (";
            text += value.kind;
            text += "): ";
            text += value.content;
          }
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          if (value.stop_reason == "aborted" || value.stop_reason == "error") {
            return;
          }
          text = "Assistant: ";
          if (value.text.empty() && value.tool_calls.empty() &&
              !value.blocks.empty()) {
            for (const pike::ai::AssistantBlock& blk : value.blocks) {
              RenderAssistantBlock(blk, text);
            }
          } else {
            text += value.text;
            for (const ToolCallRecord& call : value.tool_calls) {
              text += "\nAssistant tool call: ";
              text += call.name;
              text += "(";
              text += call.arguments;
              text += ")";
            }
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
          if (value.exclude_from_context) {
            return;
          }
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
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          text = "Subagent ";
          text += value.agent_role;
          text += ": ";
          text += value.result_summary;
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CheckpointRecord>) {
          // Never selected into digests or token budgets.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return TruncateUtf8(text, max_record_bytes);
}

std::size_t CountContentBlockImageTokens(
    std::span<const pike::ai::ContentBlock> blocks) noexcept {
  std::size_t total = 0;
  for (const pike::ai::ContentBlock& blk : blocks) {
    if (std::holds_alternative<pike::ai::ImageBlock>(blk)) {
      total += kEstimatedTokensPerImage;
    }
  }
  return total;
}

std::size_t CountAssistantThinkingTokens(
    const CompactionConfig& config,
    std::span<const pike::ai::AssistantBlock> blocks) {
  std::size_t total = 0;
  for (const pike::ai::AssistantBlock& blk : blocks) {
    if (const auto* th = std::get_if<pike::ai::ThinkingBlock>(&blk)) {
      total += EstimateTextTokens(config, th->thinking);
    }
  }
  return total;
}

std::size_t EstimateRecordTokens(const CompactionConfig& config,
                                 const ConversationRecord& record) {
  std::size_t total = EstimateTextTokens(
      config, RenderRecord(record, std::numeric_limits<std::size_t>::max()));
  if (const auto* user = std::get_if<UserPromptRecord>(&record)) {
    total += CountContentBlockImageTokens(user->content_blocks);
  } else if (const auto* tool = std::get_if<ToolExecutionRecord>(&record)) {
    total += CountContentBlockImageTokens(tool->content_blocks);
  } else if (const auto* asst = std::get_if<AssistantTurnRecord>(&record)) {
    if (asst->stop_reason != "aborted" && asst->stop_reason != "error") {
      if (!asst->blocks.empty()) {
        total += CountAssistantThinkingTokens(config, asst->blocks);
      } else if (!asst->reasoning.empty()) {
        total += EstimateTextTokens(config, asst->reasoning);
      }
    }
  }
  return total;
}

// Digest selection: keep the newest summarized records that fit, prefixing a
// marker when older records were dropped.
std::string BuildDigest(std::span<const detail::LineageEntry> entries,
                        std::size_t span_start, std::size_t cut,
                        const CompactionConfig& config) {
  std::vector<std::string> rendered;
  rendered.reserve(cut - span_start);
  for (std::size_t i = span_start; i < cut; ++i) {
    if (!detail::IsVisibleContent(*entries[i].record)) {
      continue;  // Previous summaries are passed separately; run outcome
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

std::size_t ChooseCutPoint(const CompactionConfig& config,
                           std::span<const detail::LineageEntry> entries,
                           std::size_t span_start, bool force) {
  const std::size_t count = entries.size();
  // Valid cut points are model-visible content records that are not tool
  // results (a tool result must stay paired with its tool call). Boundaries
  // and non-context metadata entries are never valid cut points.
  std::vector<std::size_t> cut_points;
  cut_points.reserve(count - span_start);
  for (std::size_t i = span_start; i < count; ++i) {
    const ConversationRecord& record = *entries[i].record;
    if (!detail::IsVisibleContent(record) || detail::IsToolResult(record)) {
      continue;
    }
    cut_points.push_back(i);
  }
  if (cut_points.empty()) {
    return count;
  }

  std::size_t accumulated = 0;
  for (std::size_t i = count; i > span_start; --i) {
    const ConversationRecord& record = *entries[i - 1].record;
    if (!detail::IsVisibleContent(record)) {
      continue;
    }
    accumulated += EstimateRecordTokens(config, record);
    if (accumulated >= config.keep_recent_tokens) {
      const auto it =
          std::lower_bound(cut_points.begin(), cut_points.end(), i - 1);
      return it != cut_points.end() ? *it : cut_points.back();
    }
  }
  // Everything is recent: a normal pass has nothing old enough to replace.
  // Overflow recovery forces progress instead.
  return force ? count : span_start;
}

bool IsSplitTurnCut(std::span<const detail::LineageEntry> entries,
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

Result<std::optional<CompactionPlan>> BuildPlan(
    const CompactionConfig& config,
    std::span<const detail::LineageEntry> entries, bool force,
    std::string_view custom_instructions) {
  const std::size_t count = entries.size();
  if (count == 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot compact an empty conversation");
  }

  // The newest boundary owns the retained suffix: repeated compaction starts
  // from its first kept record, using the exact same window resolution rules
  // as ContextCompiler.
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);

  std::size_t cut = ChooseCutPoint(config, entries, window.span_start, force);
  if (!force && cut <= window.span_start) {
    return std::optional<CompactionPlan>{std::nullopt};
  }
  if (force && cut <= window.span_start) {
    cut = count;
  }
  // The previous boundary belongs to the replaced prefix whenever there are
  // new records after it, so the summary chain never keeps two summaries.
  // Advance past any non-visible bookkeeping or orphan tool result so
  // `first_kept_record_id` always points to a valid model-visible cut point.
  if (window.last_boundary < count && cut <= window.last_boundary) {
    cut = window.last_boundary + 1;
    while (cut < count && (!detail::IsVisibleContent(*entries[cut].record) ||
                           detail::IsToolResult(*entries[cut].record))) {
      ++cut;
    }
  }

  std::size_t content_count = 0;
  for (std::size_t i = window.span_start; i < cut; ++i) {
    if (detail::IsVisibleContent(*entries[i].record)) {
      ++content_count;
    }
  }
  if (content_count == 0) {
    // Repeated compaction with no new visible records since the last boundary.
    return std::optional<CompactionPlan>{std::nullopt};
  }

  CompactionPlan plan;
  plan.compacted_record_count = content_count;
  plan.kept_record_count = count - cut;
  std::int64_t estimated_before = 0;
  for (std::size_t i = window.span_start; i < count; ++i) {
    if (detail::IsVisibleContent(*entries[i].record)) {
      estimated_before += static_cast<std::int64_t>(
          EstimateRecordTokens(config, *entries[i].record));
    }
  }
  plan.tokens_before = estimated_before;
  plan.previous_summary = window.last_boundary < cut
                              ? std::string{window.previous_summary}
                              : std::string{};
  plan.custom_instructions.assign(custom_instructions.data(),
                                  custom_instructions.size());
  if (cut < count && !entries[cut].record_id.empty()) {
    plan.first_kept_record_id = std::string{entries[cut].record_id};
  }
  plan.is_split_turn = IsSplitTurnCut(entries, window.span_start, cut);

  plan.max_summary_tokens =
      std::max<std::size_t>(256, config.max_summary_bytes / 4);
  plan.transcript_digest = BuildDigest(entries, window.span_start, cut, config);

  std::string fallback =
      "Context compacted after " + std::to_string(plan.compacted_record_count) +
      (plan.compacted_record_count == 1 ? " record." : " records.");
  if (!plan.transcript_digest.empty()) {
    fallback += "\n";
    fallback += plan.transcript_digest;
  }
  plan.fallback_summary = TruncateUtf8(fallback, config.max_summary_bytes);
  return std::optional<CompactionPlan>{std::move(plan)};
}

pike::ai::InferenceRequest BuildSummarizationRequest(const CompactionPlan& plan,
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
  return request;
}

Result<std::optional<CompactionBoundaryRecord>> FinalizeCompactionBoundary(
    CompactionPlan plan, std::string summary, std::size_t max_summary_bytes) {
  if (summary.empty()) {
    summary = plan.fallback_summary;
  }
  summary = TruncateUtf8(summary, max_summary_bytes);
  if (summary.empty()) {
    return Fail(ErrorCode::kInternal,
                "context compaction produced an empty summary");
  }
  return std::optional<CompactionBoundaryRecord>{CompactionBoundaryRecord{
      .summary = std::move(summary),
      .compacted_record_count = plan.compacted_record_count,
      .first_kept_record_id = std::move(plan.first_kept_record_id),
      .kept_record_count = plan.kept_record_count,
      .tokens_before = plan.tokens_before,
  }};
}

}  // namespace

ContextCompaction::ContextCompaction(CompactionConfig config)
    : config_(std::move(config)) {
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

pike::AsyncOp ContextCompaction::StartCompact(
    const ConversationHistory& history, pike::ai::ProviderAdapter& adapter,
    CompactionCallback on_complete, const CompactionRequest& request) const {
  const std::vector<detail::LineageEntry> entries =
      detail::CollectLineageEntries(history);
  auto plan =
      BuildPlan(config_, entries, request.force, request.custom_instructions);
  if (!plan.has_value()) {
    if (on_complete) {
      on_complete(std::unexpected(std::move(plan.error())));
    }
    return {};
  }
  auto& maybe_plan = *plan;
  if (!maybe_plan.has_value()) {
    if (on_complete) {
      on_complete(std::optional<CompactionBoundaryRecord>{std::nullopt});
    }
    return {};
  }
  CompactionPlan plan_value = std::move(*maybe_plan);

  if (request.summarizer) {
    auto summary = request.summarizer(plan_value);
    if (!summary.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(std::move(summary.error())));
      }
      return {};
    }
    if (on_complete) {
      on_complete(FinalizeCompactionBoundary(std::move(plan_value),
                                             std::move(*summary),
                                             config_.max_summary_bytes));
    }
    return {};
  }

  struct CompactState {
    CompactionPlan plan;
    std::size_t max_summary_bytes{8192};
    std::string summary{};
    CompactionCallback on_complete{};
    bool done{false};
  };

  auto state = std::make_shared<CompactState>(CompactState{
      .plan = std::move(plan_value),
      .max_summary_bytes = config_.max_summary_bytes,
      .on_complete = std::move(on_complete),
  });

  const pike::ai::InferenceRequest summary_req =
      BuildSummarizationRequest(state->plan, request.model);
  auto started = adapter.StartStream(
      summary_req,
      [state](const pike::ai::StreamEvent& event) {
        if (const auto* delta = std::get_if<pike::ai::TextDelta>(&event)) {
          state->summary += delta->text;
        }
      },
      [state](pike::Result<void> status) {
        if (state->done) {
          return;
        }
        state->done = true;
        CompactionCallback cb = std::move(state->on_complete);
        if (!cb) {
          return;
        }
        if (!status.has_value()) {
          cb(std::unexpected(std::move(status.error())));
          return;
        }
        cb(FinalizeCompactionBoundary(std::move(state->plan),
                                      std::move(state->summary),
                                      state->max_summary_bytes));
      });
  if (!started.has_value()) {
    state->done = true;
    CompactionCallback cb = std::move(state->on_complete);
    if (cb) {
      cb(std::unexpected(std::move(started.error())));
    }
    return {};
  }

  const pike::OpId op = *started;
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [&adapter, op, state]() {
            if (!state->done) {
              (void)adapter.Cancel(op);
            }
          },
  };
}

std::size_t ContextCompaction::EstimateRequestTokens(
    const pike::ai::InferenceRequest& request) const {
  std::size_t total = EstimateTextTokens(config_, request.system);
  for (const pike::ai::ToolSchema& tool : request.tools) {
    total += EstimateTextTokens(config_, tool.name);
    total += EstimateTextTokens(config_, tool.description);
    total += EstimateTextTokens(config_, tool.parameters_json);
  }
  for (const pike::ai::ModelMessage& message : request.messages) {
    total += EstimateTextTokens(config_, message.tool_call_id);
    if (message.role == pike::ai::MessageRole::kAssistant &&
        !message.blocks.empty()) {
      bool has_text_block = false;
      for (const pike::ai::AssistantBlock& block : message.blocks) {
        std::visit(
            [&total, &has_text_block, this](const auto& value) {
              using T = std::decay_t<decltype(value)>;
              if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
                has_text_block = true;
                total += EstimateTextTokens(config_, value.text);
              } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
                total += EstimateTextTokens(config_, value.thinking);
              } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
                total += EstimateTextTokens(config_, value.name);
                total += EstimateTextTokens(config_, value.input_json);
              } else {
                static_assert(kAlwaysFalse<T>, "unhandled assistant block");
              }
            },
            block);
      }
      if (!has_text_block && !message.content.empty()) {
        total += EstimateTextTokens(config_, message.content);
      }
      continue;
    }
    if (!message.content_blocks.empty()) {
      bool has_text_block = false;
      for (const pike::ai::ContentBlock& block : message.content_blocks) {
        std::visit(
            [&total, &has_text_block, this](const auto& value) {
              using T = std::decay_t<decltype(value)>;
              if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
                has_text_block = true;
                total += EstimateTextTokens(config_, value.text);
              } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
                total += kEstimatedTokensPerImage;
              } else {
                static_assert(kAlwaysFalse<T>, "unhandled content block");
              }
            },
            block);
      }
      if (!has_text_block && !message.content.empty()) {
        total += EstimateTextTokens(config_, message.content);
      }
      continue;
    }
    total += EstimateTextTokens(config_, message.content);
  }
  return total;
}

bool ContextCompaction::ProactiveEnabled() const noexcept {
  return config_.enabled && config_.context_window_tokens > 0 &&
         config_.context_window_tokens > config_.reserve_tokens;
}

std::size_t ContextCompaction::ContextTokenLimit() const noexcept {
  if (!ProactiveEnabled()) {
    return 0;
  }
  return config_.context_window_tokens - config_.reserve_tokens;
}

bool ContextCompaction::ShouldCompact(
    std::size_t estimated_tokens) const noexcept {
  const std::size_t limit = ContextTokenLimit();
  return limit > 0 && estimated_tokens > limit;
}

bool ContextCompaction::ShouldCompact(
    const pike::ai::InferenceRequest& request) const {
  return ProactiveEnabled() && ShouldCompact(EstimateRequestTokens(request));
}

}  // namespace pike::session
