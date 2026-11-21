#include "pike/session/ContextCompiler.hpp"

#include "ContextWindow.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

pike::ai::ModelMessage CompileRecord(const ConversationRecord& record) {
  pike::ai::ModelMessage message;
  std::visit(
      [&message](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content = rec.text;
          message.content_blocks = rec.content_blocks;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          message.role = pike::ai::MessageRole::kAssistant;
          message.content = rec.text;
          message.tool_calls.reserve(rec.tool_calls.size());
          for (const ToolCallRecord& call : rec.tool_calls) {
            message.tool_calls.push_back(pike::ai::ToolCallRef{
                .id = call.id,
                .name = call.name,
                .arguments = call.arguments,
            });
          }
          // Only structured turns need blocks; plain text stays a plain
          // content string (preserving the T04/T05 wire shape).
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
          message.content = rec.content;
          message.content_blocks = rec.content_blocks;
          message.tool_use_id = rec.tool_call_id;
          message.tool_call_id = rec.tool_call_id;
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
        } else if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          message.role = pike::ai::MessageRole::kUser;
          message.content = rec.content_text;
          message.content_blocks = rec.content_blocks;
        } else if constexpr (std::is_same_v<T, SystemMessageRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, ContextEditRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CustomEntryRecord> ||
                             std::is_same_v<T, UnknownEntryRecord>) {
          // Filtered out or replayed separately before compilation.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return message;
}

bool IsEditableRecord(const ConversationRecord& record) noexcept {
  return std::holds_alternative<UserPromptRecord>(record) ||
         std::holds_alternative<AssistantTurnRecord>(record) ||
         std::holds_alternative<ToolExecutionRecord>(record) ||
         std::holds_alternative<CustomMessageRecord>(record);
}

void ApplyContextEdit(pike::ai::ModelMessage& message,
                      const ContextEditRecord& edit) {
  message.content = edit.replacement_text;
  if (message.role == pike::ai::MessageRole::kAssistant) {
    message.blocks.clear();
    message.tool_calls.clear();
    message.content_blocks.clear();
    if (!edit.replacement_assistant_blocks.empty()) {
      message.blocks = edit.replacement_assistant_blocks;
    } else if (!edit.replacement_blocks.empty()) {
      for (const pike::ai::ContentBlock& blk : edit.replacement_blocks) {
        if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
          if (!tb->signature.empty()) {
            message.blocks.push_back(*tb);
          }
        }
      }
    }
    message.tool_calls.reserve(edit.replacement_tool_calls.size());
    for (const ToolCallRecord& call : edit.replacement_tool_calls) {
      message.tool_calls.push_back(pike::ai::ToolCallRef{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
  } else {
    message.content_blocks = edit.replacement_blocks;
  }
}

pike::ai::InferenceRequest CompileEntries(
    std::string_view system_prompt, std::string_view model,
    std::span<const detail::LineageEntry> entries) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system.assign(system_prompt.data(), system_prompt.size());

  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  const std::size_t count = entries.size();

  // Replay incremental system prompt & tool deltas matching pi's
  // buildSessionContext() / getCurrentSystemMessage().
  if (const auto replayed_sys =
          detail::ReplayActiveSystemMessage(entries, window);
      replayed_sys.has_value()) {
    const std::string rendered = detail::RenderSystemMessageText(*replayed_sys);
    if (!rendered.empty()) {
      request.system = rendered;
    }
    if (!replayed_sys->tools_added.empty()) {
      request.tools = replayed_sys->tools_added;
    }
  }

  // Collect active branch context_edit entries (latest edit per targetId wins),
  // matching pi's buildSessionProjection().
  std::unordered_map<std::string_view, const ContextEditRecord*> edits;
  for (std::size_t i = window.span_start; i < count; ++i) {
    if (const auto* edit = std::get_if<ContextEditRecord>(entries[i].record);
        edit != nullptr && !edit->target_id.empty()) {
      edits.insert_or_assign(edit->target_id, edit);
    }
  }

  request.messages.reserve((window.last_boundary < count ? 1 : 0) +
                           (count - window.span_start));

  if (window.last_boundary < count) {
    request.messages.push_back(
        CompileRecord(*entries[window.last_boundary].record));
  }
  for (std::size_t i = window.span_start; i < count; ++i) {
    const ConversationRecord& record = *entries[i].record;
    if (!detail::IsVisibleContent(record)) {
      continue;
    }
    const ContextEditRecord* edit = nullptr;
    if (!entries[i].record_id.empty() && IsEditableRecord(record)) {
      if (const auto it = edits.find(entries[i].record_id); it != edits.end()) {
        edit = it->second;
      }
    }
    if (edit != nullptr && edit->omit) {
      continue;
    }
    pike::ai::ModelMessage msg = CompileRecord(record);
    if (edit != nullptr) {
      ApplyContextEdit(msg, *edit);
    }
    request.messages.push_back(std::move(msg));
  }
  return request;
}

}  // namespace

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, std::span<const ConversationRecord> records,
    std::string_view model) const {
  std::vector<detail::LineageEntry> entries;
  entries.reserve(records.size());
  for (const ConversationRecord& record : records) {
    entries.push_back(detail::LineageEntry{.record_id = {}, .record = &record});
  }
  return CompileEntries(system_prompt, model, entries);
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, const ConversationHistory& history,
    std::string_view model) const {
  const std::vector<detail::LineageEntry> entries =
      detail::CollectLineageEntries(history);
  return CompileEntries(system_prompt, model, entries);
}

}  // namespace pike::session
