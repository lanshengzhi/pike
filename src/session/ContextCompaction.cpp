#include "ContextCompaction.hpp"

#include "ContextCompiler.hpp"
#include "ContextWindow.hpp"
#include "ConversationHistory.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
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

constexpr std::string_view kBranchSummarySystemPrompt =
    "You are pike's context compaction summarizer. The messages you receive "
    "are a conversation to summarize, not a conversation to continue. Create "
    "a structured checkpoint summary that another model will use to understand "
    "what was explored on this branch. Never call tools. Respond with the "
    "summary only.";

constexpr std::string_view kBranchSummaryPrompt =
    "Create a structured summary of this conversation branch for context when "
    "returning later.\n\n"
    "Use this EXACT format:\n\n"
    "## Goal\n"
    "[What was the user trying to accomplish in this branch?]\n\n"
    "## Constraints & Preferences\n"
    "- [Any constraints, preferences, or requirements mentioned]\n"
    "- [Or \"(none)\" if none were mentioned]\n\n"
    "## Progress\n"
    "### Done\n"
    "- [x] [Completed tasks/changes]\n\n"
    "### In Progress\n"
    "- [ ] [Work that was started but not finished]\n\n"
    "### Blocked\n"
    "- [Issues preventing progress, if any]\n\n"
    "## Key Decisions\n"
    "- **[Decision]**: [Brief rationale]\n\n"
    "## Next Steps\n"
    "1. [What should happen next to continue this work]\n\n"
    "Keep each section concise. Preserve exact file paths, function names, "
    "and error messages.";

constexpr std::string_view kBranchSummaryPreamble =
    "The user explored a different conversation branch before returning here.\n"
    "Summary of that exploration:\n\n";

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

bool StartsWithAsciiIgnoreCase(std::string_view text, std::size_t pos,
                               std::string_view needle) noexcept {
  if (pos + needle.size() > text.size()) {
    return false;
  }
  for (std::size_t i = 0; i < needle.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(text[pos + i]);
    const unsigned char b = static_cast<unsigned char>(needle[i]);
    if (std::tolower(a) != std::tolower(b)) {
      return false;
    }
  }
  return true;
}

// Escapes literal wrapper boundary tags (case-insensitively) inside serialized
// conversation text so user or tool output cannot prematurely close the
// summarization envelope.
std::string EscapeBoundaryTags(std::string_view text) {
  constexpr auto kTags = std::to_array<std::string_view>({
      "<conversation>",
      "</conversation>",
      "<previous-summary>",
      "</previous-summary>",
  });
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '<') {
      bool matched = false;
      for (const std::string_view tag : kTags) {
        if (StartsWithAsciiIgnoreCase(text, i, tag)) {
          matched = true;
          break;
        }
      }
      if (matched) {
        out += "&lt;";
        continue;
      }
    }
    out.push_back(text[i]);
  }
  return out;
}

enum class DigestRenderMode : std::uint8_t {
  kCompaction = 0,
  kBranchSummary,
};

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
          static_assert(false, "unhandled assistant block");
        }
      },
      block);
}

std::string RenderRecord(
    const ConversationRecord& record, std::size_t max_record_bytes,
    DigestRenderMode mode = DigestRenderMode::kCompaction) {
  const bool include_runtime_and_tools =
      (mode == DigestRenderMode::kCompaction);
  std::string text;
  std::visit(
      [&text, include_runtime_and_tools](const auto& value) {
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
          if (include_runtime_and_tools && !value.content.empty()) {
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
          if (!include_runtime_and_tools) {
            return;
          }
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
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord>) {
          // Never selected into digests or token budgets.
        } else {
          static_assert(false, "unhandled conversation record");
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

std::size_t EstimateToolSchemasTokens(
    const CompactionConfig& config,
    std::span<const pike::ai::ToolSchema> tools) {
  std::size_t total = 0;
  for (const pike::ai::ToolSchema& tool : tools) {
    total += EstimateTextTokens(config, tool.name);
    total += EstimateTextTokens(config, tool.description);
    total += EstimateTextTokens(config, tool.parameters_json);
  }
  return total;
}

std::size_t EstimateRequestTokensImpl(
    const CompactionConfig& config, const pike::ai::InferenceRequest& request) {
  std::size_t total = EstimateTextTokens(config, request.system) +
                      EstimateToolSchemasTokens(config, request.tools);
  for (const pike::ai::ModelMessage& message : request.messages) {
    total += EstimateTextTokens(config, message.tool_call_id);
    if (message.role == pike::ai::MessageRole::kAssistant &&
        !message.blocks.empty()) {
      bool has_text_block = false;
      for (const pike::ai::AssistantBlock& block : message.blocks) {
        std::visit(
            [&total, &has_text_block, &config](const auto& value) {
              using T = std::decay_t<decltype(value)>;
              if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
                has_text_block = true;
                total += EstimateTextTokens(config, value.text);
              } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
                total += EstimateTextTokens(config, value.thinking);
              } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
                total += EstimateTextTokens(config, value.name);
                total += EstimateTextTokens(config, value.input_json);
              } else {
                static_assert(false, "unhandled assistant block");
              }
            },
            block);
      }
      if (!has_text_block && !message.content.empty()) {
        total += EstimateTextTokens(config, message.content);
      }
      continue;
    }
    if (!message.content_blocks.empty()) {
      bool has_text_block = false;
      for (const pike::ai::ContentBlock& block : message.content_blocks) {
        std::visit(
            [&total, &has_text_block, &config](const auto& value) {
              using T = std::decay_t<decltype(value)>;
              if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
                has_text_block = true;
                total += EstimateTextTokens(config, value.text);
              } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
                total += kEstimatedTokensPerImage;
              } else {
                static_assert(false, "unhandled content block");
              }
            },
            block);
      }
      if (!has_text_block && !message.content.empty()) {
        total += EstimateTextTokens(config, message.content);
      }
      continue;
    }
    total += EstimateTextTokens(config, message.content);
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
  } else if (const auto* delta =
                 std::get_if<RuntimeContextDeltaRecord>(&record)) {
    total += EstimateToolSchemasTokens(config, delta->added_tools);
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

// Anchors context token estimation on the latest post-compaction valid
// assistant turn's provider-measured `TokenUsage` plus estimated tokens for
// records appended after it. Returns `std::nullopt` when no post-compaction
// measured usage exists (e.g., first turn, right after compaction, or
// usage-free mocks).
std::optional<std::size_t> EstimateAnchoredContextTokens(
    const CompactionConfig& config,
    std::span<const detail::LineageEntry> entries,
    const detail::ActiveWindow& window) {
  const std::size_t count = entries.size();
  const std::size_t usage_floor = window.last_boundary < count
                                      ? (window.last_boundary + 1)
                                      : window.span_start;
  for (std::size_t i = count; i > usage_floor; --i) {
    const auto* asst = std::get_if<AssistantTurnRecord>(entries[i - 1].record);
    if (asst == nullptr || !asst->usage.has_value()) {
      continue;
    }
    if (asst->stop_reason == "aborted" || asst->stop_reason == "error") {
      continue;
    }
    const std::int64_t raw_measured =
        detail::CalculateContextTokens(*asst->usage);
    if (raw_measured <= 0) {
      continue;
    }
    const std::size_t measured = static_cast<std::size_t>(raw_measured);
    std::size_t trailing = 0;
    for (std::size_t j = i; j < count; ++j) {
      const ConversationRecord& rec = *entries[j].record;
      if (detail::IsVisibleContent(rec)) {
        trailing += EstimateRecordTokens(config, rec);
      } else if (const auto* delta =
                     std::get_if<RuntimeContextDeltaRecord>(&rec)) {
        trailing += EstimateToolSchemasTokens(config, delta->added_tools);
      }
    }
    return measured + trailing;
  }
  return std::nullopt;
}

// Digest selection: keep the newest rendered records that fit within byte and
// optional token budgets, prefixing an omission marker when older records drop.
std::string AssembleBoundedDigest(std::span<const std::string> rendered,
                                  const CompactionConfig& config,
                                  std::size_t token_budget = 0) {
  if (rendered.empty()) {
    return {};
  }
  constexpr std::string_view kOmittedMarker = "[Earlier records omitted]\n";
  const std::size_t marker_bytes = kOmittedMarker.size();
  const std::size_t byte_budget = config.max_digest_bytes > marker_bytes
                                      ? config.max_digest_bytes - marker_bytes
                                      : 0;
  std::vector<std::string> selected;
  std::size_t used_bytes = 0;
  std::size_t used_tokens = 0;
  bool omitted = false;
  for (auto it = rendered.rbegin(); it != rendered.rend(); ++it) {
    const std::size_t sep = selected.empty() ? 0 : 1;
    const std::size_t entry_tokens = EstimateTextTokens(config, *it);
    const bool over_bytes = used_bytes + sep + it->size() > byte_budget;
    const bool over_tokens =
        token_budget > 0 && used_tokens + entry_tokens > token_budget;
    if (over_bytes || over_tokens) {
      if (selected.empty()) {
        const std::size_t cap = token_budget > 0
                                    ? std::min(byte_budget, token_budget * 4)
                                    : byte_budget;
        if (cap > 0) {
          selected.push_back(TruncateUtf8(*it, cap));
        }
      }
      omitted = true;
      break;
    }
    used_bytes += sep + it->size();
    used_tokens += entry_tokens;
    selected.push_back(*it);
  }
  std::reverse(selected.begin(), selected.end());

  std::string digest;
  if (omitted && !selected.empty()) {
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

std::string BuildCompactionDigest(std::span<const detail::LineageEntry> entries,
                                  std::size_t span_start, std::size_t cut,
                                  const CompactionConfig& config) {
  std::vector<std::string> rendered;
  rendered.reserve(cut - span_start);
  for (std::size_t i = span_start; i < cut; ++i) {
    if (!detail::IsVisibleContent(*entries[i].record)) {
      continue;  // Previous summaries are passed separately; run outcome
                 // markers carry no conversation fact.
    }
    rendered.push_back(RenderRecord(*entries[i].record, config.max_record_bytes,
                                    DigestRenderMode::kCompaction));
  }
  return AssembleBoundedDigest(rendered, config);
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

Result<std::optional<CompactionPlan>> BuildCompactionPlan(
    const CompactionConfig& config, const ConversationHistory& history,
    const CompactionRequest& request) {
  const std::vector<detail::LineageEntry> entries =
      detail::CollectLineageEntries(history);
  const std::size_t count = entries.size();
  if (count == 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot compact an empty conversation");
  }

  // The newest boundary owns the retained suffix: repeated compaction starts
  // from its first kept record, using the exact same window resolution rules
  // as ContextCompiler.
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);

  std::size_t cut =
      ChooseCutPoint(config, entries, window.span_start, request.force);
  if (!request.force && cut <= window.span_start) {
    return std::optional<CompactionPlan>{std::nullopt};
  }
  if (request.force && cut <= window.span_start) {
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
  if (const auto anchored =
          EstimateAnchoredContextTokens(config, entries, window);
      anchored.has_value()) {
    plan.tokens_before = static_cast<std::int64_t>(*anchored);
  } else {
    const ContextCompiler compiler;
    const pike::ai::InferenceRequest compiled = compiler.Compile(
        request.system_prompt, history, request.model,
        ContextCompiler::Options{.fallback_tools = request.fallback_tools});
    plan.tokens_before =
        static_cast<std::int64_t>(EstimateRequestTokensImpl(config, compiled));
  }
  plan.previous_summary = window.last_boundary < cut
                              ? std::string{window.previous_summary}
                              : std::string{};
  plan.custom_instructions = request.custom_instructions;
  if (cut < count && !entries[cut].record_id.empty()) {
    plan.first_kept_record_id = std::string{entries[cut].record_id};
  }
  plan.is_split_turn = IsSplitTurnCut(entries, window.span_start, cut);

  plan.max_summary_tokens =
      std::max<std::size_t>(256, config.max_summary_bytes / 4);
  plan.transcript_digest =
      BuildCompactionDigest(entries, window.span_start, cut, config);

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

std::vector<const HistoryEntry*> CollectAbandonedBranchEntries(
    const ConversationHistory& history, std::string_view old_leaf_id,
    std::string_view target_id) {
  if (old_leaf_id.empty() || old_leaf_id == target_id) {
    return {};
  }
  const std::vector<const HistoryEntry*> old_lineage =
      history.BranchLineage(old_leaf_id);
  if (old_lineage.empty()) {
    return {};
  }
  std::string common_ancestor_id;
  if (!target_id.empty()) {
    std::unordered_set<std::string_view> old_ids;
    old_ids.reserve(old_lineage.size());
    for (const HistoryEntry* entry : old_lineage) {
      old_ids.insert(entry->id);
    }
    const std::vector<const HistoryEntry*> target_lineage =
        history.BranchLineage(target_id);
    for (auto it = target_lineage.rbegin(); it != target_lineage.rend(); ++it) {
      if (old_ids.contains((*it)->id)) {
        common_ancestor_id = (*it)->id;
        break;
      }
    }
  }
  std::size_t start_idx = 0;
  if (!common_ancestor_id.empty()) {
    bool found = false;
    for (std::size_t i = 0; i < old_lineage.size(); ++i) {
      if (old_lineage[i]->id == common_ancestor_id) {
        start_idx = i + 1;
        found = true;
        break;
      }
    }
    if (!found) {
      return {};
    }
  }
  return std::vector<const HistoryEntry*>(
      old_lineage.begin() + static_cast<std::ptrdiff_t>(start_idx),
      old_lineage.end());
}

std::optional<CompactionPlan> BuildBranchSummaryPlan(
    const CompactionConfig& config, const ConversationHistory& history,
    const BranchSummaryRequest& request) {
  const std::vector<const HistoryEntry*> abandoned =
      CollectAbandonedBranchEntries(history, request.old_leaf_id,
                                    request.target_id);
  if (abandoned.empty()) {
    return std::nullopt;
  }

  std::vector<std::string> rendered;
  rendered.reserve(abandoned.size());
  for (const HistoryEntry* entry : abandoned) {
    if (entry == nullptr) {
      continue;
    }
    std::string line = RenderRecord(entry->record, config.max_record_bytes,
                                    DigestRenderMode::kBranchSummary);
    if (!line.empty()) {
      rendered.push_back(std::move(line));
    }
  }
  if (rendered.empty()) {
    return std::nullopt;
  }

  const std::size_t context_window =
      config.context_window_tokens > 0 ? config.context_window_tokens : 128000;
  const std::size_t token_budget = context_window > request.reserve_tokens
                                       ? context_window - request.reserve_tokens
                                       : 1024;

  CompactionPlan plan;
  plan.compacted_record_count = rendered.size();
  plan.custom_instructions = request.custom_instructions;
  plan.max_summary_tokens =
      std::max<std::size_t>(256, config.max_summary_bytes / 4);
  plan.transcript_digest =
      AssembleBoundedDigest(rendered, config, token_budget);

  std::string fallback =
      "Abandoned branch summary after " +
      std::to_string(plan.compacted_record_count) +
      (plan.compacted_record_count == 1 ? " record." : " records.");
  if (!plan.transcript_digest.empty()) {
    fallback += "\n";
    fallback += plan.transcript_digest;
  }
  plan.fallback_summary = TruncateUtf8(fallback, config.max_summary_bytes);
  return plan;
}

pike::ai::InferenceRequest BuildSummaryInferenceRequest(
    std::string_view model, std::string_view system_prompt,
    std::string user_prompt, std::size_t max_summary_tokens) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system.assign(system_prompt.data(), system_prompt.size());
  request.cache.retention = pike::ai::CacheRetention::kNone;
  request.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = std::move(user_prompt),
  });
  // Bound the generation so one summary cannot consume the whole context
  // window it is trying to free.
  const std::size_t summary_tokens =
      std::max<std::size_t>(256, max_summary_tokens);
  request.sampling.max_tokens = static_cast<std::int32_t>(std::min<std::size_t>(
      summary_tokens,
      static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())));
  return request;
}

pike::ai::InferenceRequest BuildCompactionRequest(const CompactionPlan& plan,
                                                  std::string_view model) {
  std::string prompt;
  if (!plan.transcript_digest.empty()) {
    prompt += "<conversation>\n";
    prompt += EscapeBoundaryTags(plan.transcript_digest);
    prompt += "\n</conversation>\n\n";
  }
  if (!plan.previous_summary.empty()) {
    prompt += "<previous-summary>\n";
    prompt += EscapeBoundaryTags(plan.previous_summary);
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
  return BuildSummaryInferenceRequest(model, kSummarizationSystemPrompt,
                                      std::move(prompt),
                                      plan.max_summary_tokens);
}

pike::ai::InferenceRequest BuildBranchSummaryInferenceRequest(
    const CompactionPlan& plan, std::string_view model) {
  std::string prompt;
  if (!plan.transcript_digest.empty()) {
    prompt += "<conversation>\n";
    prompt += EscapeBoundaryTags(plan.transcript_digest);
    prompt += "\n</conversation>\n\n";
  }
  prompt += kBranchSummaryPrompt;
  if (!plan.custom_instructions.empty()) {
    prompt += "\n\nAdditional focus: ";
    prompt += plan.custom_instructions;
  }
  return BuildSummaryInferenceRequest(model, kBranchSummarySystemPrompt,
                                      std::move(prompt),
                                      plan.max_summary_tokens);
}

struct StreamedSummary {
  std::string text{};
  std::optional<pike::ai::TokenUsage> usage{};
};

// Single coroutine choke point for all summary LLM calls (context compaction
// and branch summarization). Captures text + TokenUsage, rejects tool-call
// preambles, and propagates CancelToken cleanly through
// ProviderAdapter::Stream.
pike::Task<Result<StreamedSummary>> StreamSummary(
    pike::ai::ProviderAdapter& adapter, pike::ai::InferenceRequest request,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "summarization cancelled");
  }
  StreamedSummary out{};
  bool saw_tool_call = false;
  const pike::Status status = co_await adapter.Stream(
      std::move(request),
      [&out, &saw_tool_call](const pike::ai::StreamEvent& event) {
        std::visit(
            [&out, &saw_tool_call](const auto& item) {
              using T = std::decay_t<decltype(item)>;
              if constexpr (std::is_same_v<T, pike::ai::TextDelta>) {
                out.text += item.text;
              } else if constexpr (std::is_same_v<T, pike::ai::TokenUsage>) {
                out.usage = item;
              } else if constexpr (std::is_same_v<T, pike::ai::ToolCallDelta> ||
                                   std::is_same_v<T, pike::ai::ToolCall>) {
                saw_tool_call = true;
              } else if constexpr (std::is_same_v<T,
                                                  pike::ai::StreamFinished>) {
                if (item.reason == pike::ai::FinishReason::kToolCalls) {
                  saw_tool_call = true;
                }
              } else if constexpr (std::is_same_v<T, pike::ai::TextSignature> ||
                                   std::is_same_v<T,
                                                  pike::ai::ReasoningDelta> ||
                                   std::is_same_v<
                                       T, pike::ai::ThinkingSignature>) {
                // Ignored for summary text capture.
              } else {
                static_assert(false, "unhandled stream event");
              }
            },
            event);
      },
      token);
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "summarization cancelled");
  }
  if (!status.has_value()) {
    co_return std::unexpected(status.error());
  }
  // Never persist tool-call preambles (e.g. "Let me check that file...") as a
  // checkpoint summary; clearing falls back deterministically to the digest.
  if (saw_tool_call) {
    out.text.clear();
  }
  co_return out;
}

pike::Task<Result<StreamedSummary>> SummarizePlanOrStream(
    const CompactionPlan& plan, const CompactionSummarizer& summarizer,
    pike::ai::ProviderAdapter& adapter, pike::ai::InferenceRequest request,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "summarization cancelled");
  }
  if (summarizer) {
    auto summary = summarizer(plan);
    if (!summary.has_value()) {
      co_return std::unexpected(std::move(summary.error()));
    }
    co_return StreamedSummary{.text = std::move(*summary),
                              .usage = std::nullopt};
  }
  co_return co_await StreamSummary(adapter, std::move(request),
                                   std::move(token));
}

Result<std::optional<CompactionBoundaryRecord>> FinalizeCompactionBoundary(
    CompactionPlan plan, std::string summary,
    std::optional<pike::ai::TokenUsage> usage, std::size_t max_summary_bytes) {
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
      .usage = std::move(usage),
  }};
}

std::string FinalizeBranchSummaryText(std::string_view raw_summary,
                                      std::string_view fallback_summary,
                                      std::size_t max_summary_bytes) {
  std::string combined;
  if (!raw_summary.empty()) {
    combined = std::string{kBranchSummaryPreamble};
    combined += raw_summary;
  } else {
    combined = std::string{fallback_summary};
  }
  return TruncateUtf8(combined, max_summary_bytes);
}

pike::Task<Result<std::optional<CompactionBoundaryRecord>>> CompactTask(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRequest request,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "compaction cancelled");
  }
  auto plan = BuildCompactionPlan(config, history, request);
  if (!plan.has_value()) {
    co_return std::unexpected(std::move(plan.error()));
  }
  if (!plan->has_value()) {
    co_return std::optional<CompactionBoundaryRecord>{std::nullopt};
  }
  CompactionPlan plan_value = std::move(**plan);
  pike::ai::InferenceRequest summary_req =
      request.summarizer ? pike::ai::InferenceRequest{}
                         : BuildCompactionRequest(plan_value, request.model);
  auto streamed =
      co_await SummarizePlanOrStream(plan_value, request.summarizer, adapter,
                                     std::move(summary_req), std::move(token));
  if (!streamed.has_value()) {
    co_return std::unexpected(std::move(streamed.error()));
  }
  co_return FinalizeCompactionBoundary(
      std::move(plan_value), std::move(streamed->text),
      std::move(streamed->usage), config.max_summary_bytes);
}

pike::Task<Result<std::optional<BranchSummaryResult>>> SummarizeBranchTask(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, BranchSummaryRequest request,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "branch summarization cancelled");
  }
  std::optional<CompactionPlan> maybe_plan =
      BuildBranchSummaryPlan(config, history, request);
  if (!maybe_plan.has_value()) {
    co_return std::optional<BranchSummaryResult>{std::nullopt};
  }
  CompactionPlan plan = std::move(*maybe_plan);
  pike::ai::InferenceRequest summary_req =
      request.summarizer
          ? pike::ai::InferenceRequest{}
          : BuildBranchSummaryInferenceRequest(plan, request.model);
  auto streamed =
      co_await SummarizePlanOrStream(plan, request.summarizer, adapter,
                                     std::move(summary_req), std::move(token));
  if (!streamed.has_value()) {
    co_return std::unexpected(std::move(streamed.error()));
  }
  co_return std::optional<BranchSummaryResult>{BranchSummaryResult{
      .summary = FinalizeBranchSummaryText(
          streamed->text, plan.fallback_summary, config.max_summary_bytes),
      .usage = std::move(streamed->usage),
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

pike::Task<Result<std::optional<CompactionBoundaryRecord>>>
ContextCompaction::Compact(const ConversationHistory& history,
                           pike::ai::ProviderAdapter& adapter,
                           CompactionRequest request,
                           pike::CancelToken token) const {
  return CompactTask(config_, history, adapter, std::move(request),
                     std::move(token));
}

pike::Task<Result<std::optional<BranchSummaryResult>>>
ContextCompaction::SummarizeBranch(const ConversationHistory& history,
                                   pike::ai::ProviderAdapter& adapter,
                                   BranchSummaryRequest request,
                                   pike::CancelToken token) const {
  return SummarizeBranchTask(config_, history, adapter, std::move(request),
                             std::move(token));
}

std::size_t ContextCompaction::EstimateRequestTokens(
    const pike::ai::InferenceRequest& request) const {
  return EstimateRequestTokensImpl(config_, request);
}

std::size_t ContextCompaction::EstimateContextTokens(
    const ConversationHistory& history,
    std::span<const ConversationRecord> trailing_records,
    const pike::ai::InferenceRequest& fallback_request) const {
  std::vector<detail::LineageEntry> entries =
      detail::CollectLineageEntries(history);
  entries.reserve(entries.size() + trailing_records.size());
  for (const ConversationRecord& rec : trailing_records) {
    entries.push_back(detail::LineageEntry{.record_id = {}, .record = &rec});
  }
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  if (const auto anchored =
          EstimateAnchoredContextTokens(config_, entries, window);
      anchored.has_value()) {
    return *anchored;
  }
  return EstimateRequestTokens(fallback_request);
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
    const ConversationHistory& history,
    std::span<const ConversationRecord> trailing_records,
    const pike::ai::InferenceRequest& fallback_request) const {
  return ProactiveEnabled() &&
         ShouldCompact(EstimateContextTokens(history, trailing_records,
                                             fallback_request));
}

}  // namespace pike::session
