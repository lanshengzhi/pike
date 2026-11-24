#include "ContextCompiler.hpp"

#include "ContextWindow.hpp"
#include "ConversationHistory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

std::size_t EstimateTokens(const CompactionConfig::TokenEstimator& estimator,
                           std::string_view text) {
  if (estimator) {
    return estimator(text);
  }
  return text.size() / 4 + (text.size() % 4 == 0 ? 0 : 1);
}

std::size_t CountLines(std::string_view text) noexcept {
  if (text.empty()) {
    return 0;
  }
  std::size_t newlines = 0;
  for (const char c : text) {
    if (c == '\n') {
      ++newlines;
    }
  }
  return text.back() == '\n' ? newlines : (newlines + 1);
}

std::size_t EstimateVisibleRecordTokens(
    const CompactionConfig::TokenEstimator& estimator,
    const ConversationRecord& record) {
  return std::visit(
      [&estimator](const auto& rec) -> std::size_t {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          return EstimateTokens(estimator, rec.text);
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord> ||
                             std::is_same_v<T, ToolExecutionRecord>) {
          return EstimateTokens(estimator, rec.content);
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          std::size_t total = EstimateTokens(estimator, rec.text);
          for (const ToolCallRecord& tc : rec.tool_calls) {
            total += EstimateTokens(estimator, tc.name) +
                     EstimateTokens(estimator, tc.arguments);
          }
          return total;
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return EstimateTokens(estimator, rec.command) +
                 EstimateTokens(estimator, rec.output);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord>) {
          return EstimateTokens(estimator, rec.summary);
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          return EstimateTokens(estimator, rec.task_summary) +
                 EstimateTokens(estimator, rec.result_summary);
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CheckpointRecord>) {
          return 0;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

pike::ai::ModelMessage CompileRecord(const ConversationRecord& record,
                                     bool mask_stale_tool) {
  pike::ai::ModelMessage message;
  std::visit(
      [&message, mask_stale_tool](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content = rec.text;
          message.content_blocks = rec.content_blocks;
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content =
              "<system_reminder>\n" + rec.content + "\n</system_reminder>";
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          message.role = pike::ai::MessageRole::kAssistant;
          message.content = rec.text;
          if (!rec.tool_calls.empty() || !rec.reasoning.empty() ||
              !rec.reasoning_signature.empty() || !rec.text_signature.empty()) {
            if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
              message.blocks.push_back(pike::ai::ThinkingBlock{
                  .thinking = rec.reasoning,
                  .signature = rec.reasoning_signature,
              });
            }
            if (!rec.text.empty() || !rec.text_signature.empty()) {
              message.blocks.push_back(pike::ai::TextBlock{
                  .text = rec.text,
                  .signature = rec.text_signature,
              });
            }
            for (const ToolCallRecord& call : rec.tool_calls) {
              message.blocks.push_back(pike::ai::ToolUseBlock{
                  .id = call.id,
                  .name = call.name,
                  .input_json = call.arguments,
              });
            }
          }
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          message.role = pike::ai::MessageRole::kTool;
          message.tool_call_id = rec.tool_call_id;
          if (mask_stale_tool) {
            message.content = ContextCompiler::FormatMaskedToolSummary(rec);
          } else {
            message.content = rec.content;
            message.content_blocks = rec.content_blocks;
          }
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content = "User ran a shell command:\n" + rec.command +
                            "\n\nOutput:\n" + rec.output;
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content = "[Branch summary] " + rec.summary;
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content = "[Compaction summary] " + rec.summary;
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content = "[Subagent '" + rec.agent_role + "' (" +
                            (rec.success ? "completed" : "failed") + ")";
          if (!rec.task_summary.empty()) {
            message.content += " \xe2\x80\x94 " + rec.task_summary;
          }
          message.content += "] " + rec.result_summary;
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CheckpointRecord>) {
          // Non-message records.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return message;
}

pike::ai::CachePlan ComputeCachePlan(
    const std::vector<pike::ai::ModelMessage>& messages,
    const std::vector<pike::ai::ToolSchema>& tools,
    pike::ai::CacheRetention retention,
    std::optional<std::size_t> prefix_anchor) {
  pike::ai::CachePlan plan;
  plan.retention = retention;
  plan.cache_system = true;
  plan.cache_tools = !tools.empty();

  if (retention == pike::ai::CacheRetention::kNone || messages.empty()) {
    return plan;
  }

  const std::size_t last_idx = messages.size() - 1;
  if (messages.size() == 1) {
    plan.message_breakpoints.push_back(0);
    return plan;
  }

  // Find the stable turn boundary right before the current trailing input turn
  // so multi-turn tool loops hit the previous turn's cached prefix while
  // extending the cache to `last_idx`.
  std::size_t prev_turn_end = last_idx;
  if (messages[last_idx].role == pike::ai::MessageRole::kTool) {
    std::size_t cursor = last_idx;
    while (cursor > 0 &&
           messages[cursor].role == pike::ai::MessageRole::kTool) {
      --cursor;
    }
    if (cursor > 0 &&
        messages[cursor].role == pike::ai::MessageRole::kAssistant) {
      prev_turn_end = cursor - 1;
    } else if (cursor < last_idx) {
      prev_turn_end = cursor;
    }
  } else if (messages[last_idx].role == pike::ai::MessageRole::kUser) {
    prev_turn_end = last_idx - 1;
  }

  const std::size_t first_bp =
      prefix_anchor.has_value() && *prefix_anchor < last_idx
          ? *prefix_anchor
          : (prev_turn_end < last_idx ? prev_turn_end : 0);

  plan.message_breakpoints.push_back(first_bp);
  if (last_idx != first_bp) {
    plan.message_breakpoints.push_back(last_idx);
  }
  return plan;
}

pike::ai::InferenceRequest CompileEntries(
    std::string_view system_prompt, std::string_view model,
    std::span<const detail::LineageEntry> entries,
    const ContextCompiler::Options& options) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.session_id = options.session_id;

  const std::size_t count = entries.size();

  // 1. Strict Prefix Monotonicity: resolve frozen system prompt & base tools
  // from the branch's SessionGenesisRecord (if present), then append any
  // RuntimeContextDeltaRecord::added_tools in chronological first-seen order.
  const SessionGenesisRecord* genesis = nullptr;
  for (std::size_t i = 0; i < count; ++i) {
    if (const auto* g = std::get_if<SessionGenesisRecord>(entries[i].record)) {
      genesis = g;
      break;
    }
  }

  std::unordered_set<std::string> seen_tools;
  auto append_tools_monotonic =
      [&](const std::vector<pike::ai::ToolSchema>& tools) {
        for (const pike::ai::ToolSchema& t : tools) {
          if (!t.name.empty() && seen_tools.insert(t.name).second) {
            request.tools.push_back(t);
          }
        }
      };

  if (genesis != nullptr) {
    request.system = genesis->frozen_system_prompt;
    append_tools_monotonic(genesis->frozen_tools);
  } else {
    request.system.assign(system_prompt.data(), system_prompt.size());
    append_tools_monotonic(options.fallback_tools);
  }

  for (std::size_t i = 0; i < count; ++i) {
    if (const auto* delta =
            std::get_if<RuntimeContextDeltaRecord>(entries[i].record)) {
      append_tools_monotonic(delta->added_tools);
    }
  }

  // 2. Active post-compaction window resolution.
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);

  // 3. Deterministic Observation Masking (`MaskStaleToolOutputs`): identify the
  // protected recent suffix (`keep_recent_tokens`) walking backwards across
  // visible records in `[window.span_start, count)`.
  std::vector<bool> mask_entry(count, false);
  if (options.mask_stale_tool_outputs && count > window.span_start) {
    std::size_t recent_tokens = 0;
    bool outside_protected_suffix = (options.keep_recent_tokens == 0);
    for (std::size_t i = count; i > window.span_start; --i) {
      const std::size_t idx = i - 1;
      const ConversationRecord& rec = *entries[idx].record;
      if (!detail::IsVisibleContent(rec)) {
        continue;
      }
      if (!outside_protected_suffix) {
        const std::size_t tok =
            EstimateVisibleRecordTokens(options.token_estimator, rec);
        if (recent_tokens > 0 &&
            recent_tokens + tok > options.keep_recent_tokens) {
          outside_protected_suffix = true;
        } else {
          recent_tokens += tok;
          if (recent_tokens >= options.keep_recent_tokens) {
            outside_protected_suffix = true;
          }
          continue;
        }
      }
      if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec)) {
        if (tool->content.size() > options.stale_tool_bytes_threshold) {
          mask_entry[idx] = true;
        }
      }
    }
  }

  // 4. Emit compiled messages and track compaction / masked prefix anchor.
  request.messages.reserve((window.last_boundary < count ? 1 : 0) +
                           (count - window.span_start));

  std::optional<std::size_t> prefix_anchor;
  if (window.last_boundary < count) {
    request.messages.push_back(CompileRecord(
        *entries[window.last_boundary].record, /*mask_stale_tool=*/false));
    prefix_anchor = 0;
  }

  for (std::size_t i = window.span_start; i < count; ++i) {
    const ConversationRecord& record = *entries[i].record;
    if (!detail::IsVisibleContent(record)) {
      continue;
    }
    const bool masked = mask_entry[i];
    request.messages.push_back(CompileRecord(record, masked));
    if (masked) {
      prefix_anchor = request.messages.size() - 1;
    }
  }

  // 5. Compute CachePlan breakpoints.
  request.cache = ComputeCachePlan(request.messages, request.tools,
                                   options.cache_retention, prefix_anchor);
  return request;
}

}  // namespace

std::string ContextCompiler::FormatMaskedToolSummary(
    const ToolExecutionRecord& rec) {
  const std::size_t bytes =
      rec.raw_byte_size > 0 ? rec.raw_byte_size : rec.content.size();
  const std::size_t lines = CountLines(rec.content);
  const std::string_view tool = rec.tool_name.empty()
                                    ? std::string_view{"tool"}
                                    : std::string_view{rec.tool_name};
  std::string out = "[Output masked: ";
  out += std::to_string(bytes);
  out += " bytes, ";
  out += std::to_string(lines);
  out += " lines from ";
  out += tool;
  out += " (status=";
  out += rec.success ? "ok" : "error";
  if (!rec.spilled_output_path.empty()) {
    out += ") \xe2\x80\x94 full output at ";
    out += rec.spilled_output_path;
    out += "]";
  } else {
    out += ") \xe2\x80\x94 re-run tool if needed]";
  }
  return out;
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, std::span<const ConversationRecord> records,
    std::string_view model, const Options& options) const {
  std::vector<detail::LineageEntry> entries;
  entries.reserve(records.size());
  for (const ConversationRecord& record : records) {
    entries.push_back(detail::LineageEntry{.record_id = {}, .record = &record});
  }
  return CompileEntries(system_prompt, model, entries, options);
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, std::span<const ConversationRecord> records,
    std::string_view model) const {
  return Compile(system_prompt, records, model, Options{});
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, const ConversationHistory& history,
    std::string_view model, const Options& options) const {
  const std::vector<detail::LineageEntry> entries =
      detail::CollectLineageEntries(history);
  Options effective = options;
  if (effective.session_id.empty() && !history.session_id().empty()) {
    effective.session_id = std::string{history.session_id()};
  }
  return CompileEntries(system_prompt, model, entries, effective);
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, const ConversationHistory& history,
    std::string_view model) const {
  return Compile(system_prompt, history, model, Options{});
}

}  // namespace pike::session
