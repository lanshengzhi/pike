#include "ContextCompiler.hpp"

#include "ContextWindow.hpp"
#include "ConversationHistory.hpp"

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

std::size_t EstimateContentBlocksTokens(
    const CompactionConfig::TokenEstimator& estimator,
    std::string_view fallback_text,
    std::span<const pike::ai::ContentBlock> content_blocks) {
  if (content_blocks.empty()) {
    return EstimateTokens(estimator, fallback_text);
  }
  std::size_t total = 0;
  bool has_text_block = false;
  for (const pike::ai::ContentBlock& block : content_blocks) {
    std::visit(
        [&estimator, &total, &has_text_block](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            has_text_block = true;
            total += EstimateTokens(estimator, item.text);
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            total += kEstimatedTokensPerImage;
          } else {
            static_assert(false, "unhandled content block");
          }
        },
        block);
  }
  if (!has_text_block && !fallback_text.empty()) {
    total += EstimateTokens(estimator, fallback_text);
  }
  return total;
}

std::size_t EstimateAssistantBlocksTokens(
    const CompactionConfig::TokenEstimator& estimator,
    std::string_view fallback_text,
    std::span<const pike::ai::AssistantBlock> blocks) {
  std::size_t total = 0;
  bool has_text_block = false;
  for (const pike::ai::AssistantBlock& block : blocks) {
    std::visit(
        [&estimator, &total, &has_text_block](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            has_text_block = true;
            total += EstimateTokens(estimator, item.text);
          } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
            total += EstimateTokens(estimator, item.thinking);
          } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
            total += EstimateTokens(estimator, item.name) +
                     EstimateTokens(estimator, item.input_json);
          } else {
            static_assert(false, "unhandled assistant block");
          }
        },
        block);
  }
  if (!has_text_block && !fallback_text.empty()) {
    total += EstimateTokens(estimator, fallback_text);
  }
  return total;
}

std::size_t EstimateVisibleRecordTokens(
    const CompactionConfig::TokenEstimator& estimator,
    const ConversationRecord& record) {
  return std::visit(
      [&estimator](const auto& rec) -> std::size_t {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          return EstimateContentBlocksTokens(estimator, rec.text,
                                             rec.content_blocks);
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          return EstimateTokens(estimator, rec.content);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          return EstimateContentBlocksTokens(estimator, rec.content,
                                             rec.content_blocks);
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          if (!rec.blocks.empty()) {
            return EstimateAssistantBlocksTokens(estimator, rec.text,
                                                 rec.blocks);
          }
          std::size_t total = EstimateTokens(estimator, rec.text) +
                              EstimateTokens(estimator, rec.reasoning);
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
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
}

pike::ai::ModelMessage CompileAssistantTurn(const AssistantTurnRecord& rec) {
  pike::ai::ModelMessage message;
  message.role = pike::ai::MessageRole::kAssistant;
  message.content = rec.text;
  if (!rec.blocks.empty()) {
    message.blocks = rec.blocks;
    if (message.content.empty()) {
      for (const pike::ai::AssistantBlock& blk : rec.blocks) {
        if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
          message.content += tb->text;
        }
      }
    }
    return message;
  }
  if (rec.tool_calls.empty() && rec.reasoning.empty() &&
      rec.reasoning_signature.empty() && rec.text_signature.empty()) {
    return message;
  }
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
    if (!call.thought_signature.empty()) {
      message.blocks.push_back(pike::ai::ThinkingBlock{
          .thinking = {},
          .signature = call.thought_signature,
      });
    }
    message.blocks.push_back(pike::ai::ToolUseBlock{
        .id = call.id,
        .name = call.name,
        .input_json = call.arguments,
    });
  }
  return message;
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
          message = CompileAssistantTurn(rec);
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
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
  return message;
}

void MergeUserMessage(pike::ai::ModelMessage& dst, pike::ai::ModelMessage src) {
  const bool has_blocks =
      !dst.content_blocks.empty() || !src.content_blocks.empty();
  if (has_blocks) {
    if (dst.content_blocks.empty() && !dst.content.empty()) {
      dst.content_blocks.push_back(pike::ai::TextBlock{.text = dst.content});
    }
    if (!src.content_blocks.empty()) {
      if (!dst.content_blocks.empty()) {
        if (auto* last_text =
                std::get_if<pike::ai::TextBlock>(&dst.content_blocks.back());
            last_text != nullptr && !last_text->text.empty() &&
            !last_text->text.ends_with('\n')) {
          last_text->text += "\n\n";
        } else if (std::holds_alternative<pike::ai::TextBlock>(
                       src.content_blocks.front())) {
          dst.content_blocks.push_back(pike::ai::TextBlock{.text = "\n"});
        }
      }
      for (pike::ai::ContentBlock& blk : src.content_blocks) {
        dst.content_blocks.push_back(std::move(blk));
      }
    } else if (!src.content.empty()) {
      if (!dst.content_blocks.empty()) {
        if (auto* last_text =
                std::get_if<pike::ai::TextBlock>(&dst.content_blocks.back());
            last_text != nullptr) {
          if (!last_text->text.empty() && !last_text->text.ends_with('\n')) {
            last_text->text += "\n\n";
          }
          last_text->text += src.content;
        } else {
          dst.content_blocks.push_back(
              pike::ai::TextBlock{.text = "\n\n" + src.content});
        }
      } else {
        dst.content_blocks.push_back(pike::ai::TextBlock{.text = src.content});
      }
    }
  }

  if (dst.content.empty()) {
    dst.content = std::move(src.content);
  } else if (!src.content.empty()) {
    if (!dst.content.ends_with('\n')) {
      dst.content += "\n\n";
    }
    dst.content += src.content;
  }
}

std::size_t ResolveObservationMaskStepTokens(
    const ContextCompiler::Options& options) noexcept {
  if (options.observation_mask_step_tokens > 0) {
    return options.observation_mask_step_tokens;
  }
  if (options.keep_recent_tokens < 512) {
    return 1;
  }
  return std::min<std::size_t>(
      ContextCompiler::kDefaultObservationMaskStepTokens,
      std::max<std::size_t>(1, options.keep_recent_tokens / 2));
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
    std::size_t cursor = last_idx;
    while (cursor > 0 &&
           messages[cursor].role == pike::ai::MessageRole::kUser) {
      --cursor;
    }
    prev_turn_end =
        messages[cursor].role != pike::ai::MessageRole::kUser ? cursor : 0;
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

void ResolveFrozenSystemAndTools(std::string_view system_prompt,
                                 std::span<const detail::LineageEntry> entries,
                                 const ContextCompiler::Options& options,
                                 pike::ai::InferenceRequest& request) {
  const SessionGenesisRecord* genesis = nullptr;
  for (const detail::LineageEntry& entry : entries) {
    if (const auto* g = std::get_if<SessionGenesisRecord>(entry.record)) {
      genesis = g;
      break;
    }
  }

  std::unordered_set<std::string> active_tools;
  auto append_tools_monotonic =
      [&](const std::vector<pike::ai::ToolSchema>& tools) {
        for (const pike::ai::ToolSchema& t : tools) {
          if (!t.name.empty() && active_tools.insert(t.name).second) {
            request.tools.push_back(t);
          }
        }
      };
  auto remove_tools_stable = [&](const std::vector<std::string>& names) {
    if (names.empty()) {
      return;
    }
    std::unordered_set<std::string_view> drop;
    drop.reserve(names.size());
    for (const std::string& name : names) {
      if (!name.empty()) {
        drop.insert(name);
        active_tools.erase(name);
      }
    }
    if (drop.empty()) {
      return;
    }
    std::erase_if(request.tools, [&](const pike::ai::ToolSchema& schema) {
      return drop.contains(schema.name);
    });
  };

  if (genesis != nullptr) {
    request.system = genesis->frozen_system_prompt;
    append_tools_monotonic(genesis->frozen_tools);
  } else {
    request.system.assign(system_prompt.data(), system_prompt.size());
    append_tools_monotonic(options.fallback_tools);
  }

  for (const detail::LineageEntry& entry : entries) {
    if (const auto* delta =
            std::get_if<RuntimeContextDeltaRecord>(entry.record)) {
      remove_tools_stable(delta->removed_tools);
      append_tools_monotonic(delta->added_tools);
    }
  }
}

std::vector<bool> ComputeObservationMasking(
    std::span<const detail::LineageEntry> entries,
    const detail::ActiveWindow& window,
    const ContextCompiler::Options& options) {
  const std::size_t count = entries.size();
  std::vector<bool> mask_entry(count, false);
  if (!options.mask_stale_tool_outputs || count <= window.span_start) {
    return mask_entry;
  }

  if (options.keep_recent_tokens == 0) {
    for (std::size_t i = window.span_start; i < count; ++i) {
      const ConversationRecord& rec = *entries[i].record;
      if (!detail::IsVisibleContent(rec)) {
        continue;
      }
      if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec);
          tool != nullptr &&
          tool->content.size() > options.stale_tool_bytes_threshold) {
        mask_entry[i] = true;
      }
    }
    return mask_entry;
  }

  std::vector<std::size_t> cum_before_at(count, 0);
  std::size_t total_visible_tokens = 0;
  for (std::size_t i = window.span_start; i < count; ++i) {
    const ConversationRecord& rec = *entries[i].record;
    if (!detail::IsVisibleContent(rec)) {
      continue;
    }
    cum_before_at[i] = total_visible_tokens;
    total_visible_tokens +=
        EstimateVisibleRecordTokens(options.token_estimator, rec);
  }

  // Never mask a trailing in-flight batch of tool results that the model
  // has not yet consumed on a subsequent turn.
  std::size_t protected_tail_start = count;
  for (std::size_t i = count; i > window.span_start; --i) {
    const ConversationRecord& rec = *entries[i - 1].record;
    if (!detail::IsVisibleContent(rec)) {
      continue;
    }
    if (std::holds_alternative<ToolExecutionRecord>(rec)) {
      protected_tail_start = i - 1;
      continue;
    }
    break;
  }

  if (total_visible_tokens <= options.keep_recent_tokens) {
    return mask_entry;
  }

  const std::size_t step = ResolveObservationMaskStepTokens(options);
  const std::size_t raw_excess =
      total_visible_tokens - options.keep_recent_tokens;
  const std::size_t mask_cutoff_tokens =
      step <= 1 ? raw_excess : ((raw_excess / step) * step);
  if (mask_cutoff_tokens == 0) {
    return mask_entry;
  }

  for (std::size_t i = window.span_start; i < protected_tail_start; ++i) {
    const ConversationRecord& rec = *entries[i].record;
    if (!detail::IsVisibleContent(rec) ||
        cum_before_at[i] >= mask_cutoff_tokens) {
      continue;
    }
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec);
        tool != nullptr &&
        tool->content.size() > options.stale_tool_bytes_threshold) {
      mask_entry[i] = true;
    }
  }
  return mask_entry;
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
  // from the branch's SessionGenesisRecord (if present), then apply any
  // RuntimeContextDeltaRecord tool removals (keeping stable relative order) and
  // additions in chronological order.
  ResolveFrozenSystemAndTools(system_prompt, entries, options, request);

  // 2. Active post-compaction window resolution.
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);

  // 3. Step-Quantized Observation Masking (`MaskStaleToolOutputs`): walk
  // forward from `window.span_start` accumulating visible record tokens, and
  // advance the maskable prefix cutoff only in discrete `step` multiples once
  // total visible tokens exceed `keep_recent_tokens` so small turns within a
  // step leave historical tool outputs byte-for-byte identical.
  const std::vector<bool> mask_entry =
      ComputeObservationMasking(entries, window, options);

  // 4. Emit compiled messages, coalescing consecutive `kUser` messages across
  // elided aborted/error assistant turns, and track the masked prefix anchor.
  request.messages.reserve((window.last_boundary < count ? 1 : 0) +
                           (count - window.span_start));

  const bool has_boundary_msg = window.last_boundary < count;
  std::optional<std::size_t> prefix_anchor;
  if (has_boundary_msg) {
    request.messages.push_back(CompileRecord(
        *entries[window.last_boundary].record, /*mask_stale_tool=*/false));
    prefix_anchor = 0;
  }

  bool saw_elided_assistant = false;
  for (std::size_t i = window.span_start; i < count; ++i) {
    const ConversationRecord& record = *entries[i].record;
    if (!detail::IsVisibleContent(record)) {
      if (detail::IsAbortedOrErrorAssistant(record)) {
        saw_elided_assistant = true;
      }
      continue;
    }
    const bool masked = mask_entry[i];
    pike::ai::ModelMessage compiled = CompileRecord(record, masked);
    const bool can_coalesce_user =
        saw_elided_assistant && compiled.role == pike::ai::MessageRole::kUser &&
        !request.messages.empty() &&
        request.messages.back().role == pike::ai::MessageRole::kUser &&
        !(has_boundary_msg && request.messages.size() == 1);
    if (can_coalesce_user) {
      MergeUserMessage(request.messages.back(), std::move(compiled));
      if (std::holds_alternative<UserPromptRecord>(record)) {
        saw_elided_assistant = false;
      }
    } else {
      request.messages.push_back(std::move(compiled));
      saw_elided_assistant = false;
      if (masked) {
        prefix_anchor = request.messages.size() - 1;
      }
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
