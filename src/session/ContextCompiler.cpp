#include "ContextCompiler.hpp"

#include "ContextWindow.hpp"
#include "ConversationHistory.hpp"
#include "pike/support/Sha256.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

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

pike::ai::ModelMessage CompileRecord(const ConversationRecord& record) {
  pike::ai::ModelMessage message;
  std::visit(
      [&message](const auto& rec) {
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
          message.content = rec.content;
          message.content_blocks = rec.content_blocks;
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
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord>) {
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

std::string ComputePrefixRoutingKey(
    std::string_view system, const std::vector<pike::ai::ToolSchema>& tools) {
  if (system.empty() && tools.empty()) {
    return {};
  }
  auto append_field = [](std::string& out, std::string_view tag,
                         std::string_view value) {
    out.append(tag);
    out.push_back(':');
    out.append(std::to_string(value.size()));
    out.push_back(':');
    out.append(value);
    out.push_back('\n');
  };

  std::size_t reserve_bytes = system.size() + 32;
  for (const pike::ai::ToolSchema& t : tools) {
    reserve_bytes +=
        t.name.size() + t.description.size() + t.parameters_json.size() + 48;
  }
  std::string canonical;
  canonical.reserve(reserve_bytes);
  append_field(canonical, "s", system);
  for (const pike::ai::ToolSchema& t : tools) {
    append_field(canonical, "tn", t.name);
    append_field(canonical, "td", t.description);
    append_field(canonical, "tp", t.parameters_json);
  }
  return "pike-p-" + pike::Sha256Hex(canonical).substr(0, 32);
}

pike::ai::CachePlan ComputeCachePlan(
    std::string_view system,
    const std::vector<pike::ai::ModelMessage>& messages,
    const std::vector<pike::ai::ToolSchema>& tools, std::string_view session_id,
    pike::ai::CacheRetention retention, pike::ai::PromptCacheScope scope) {
  pike::ai::CachePlan plan;
  plan.retention = retention;
  plan.cache_system = true;
  plan.cache_tools = !tools.empty();

  if (retention == pike::ai::CacheRetention::kNone) {
    return plan;
  }

  switch (scope) {
    case pike::ai::PromptCacheScope::kPrefix:
      plan.routing_key = ComputePrefixRoutingKey(system, tools);
      break;
    case pike::ai::PromptCacheScope::kSession:
      if (!session_id.empty()) {
        plan.routing_key = std::string{session_id.substr(0, 64)};
      }
      break;
    case pike::ai::PromptCacheScope::kOff:
      break;
  }

  if (messages.empty()) {
    return plan;
  }

  plan.message_breakpoints.push_back(messages.size() - 1);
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

  // 3. Emit compiled messages strictly append-only (no mid-trajectory mutation
  // of historical tool outputs), coalescing consecutive `kUser` messages across
  // elided aborted/error assistant turns.
  request.messages.reserve((window.last_boundary < count ? 1 : 0) +
                           (count - window.span_start));

  const bool has_boundary_msg = window.last_boundary < count;
  if (has_boundary_msg) {
    request.messages.push_back(
        CompileRecord(*entries[window.last_boundary].record));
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
    pike::ai::ModelMessage compiled = CompileRecord(record);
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
    }
  }

  // 4. Compute CachePlan breakpoint and routing key.
  request.cache = ComputeCachePlan(
      request.system, request.messages, request.tools, request.session_id,
      options.cache_retention, options.cache_scope);
  return request;
}

}  // namespace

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
