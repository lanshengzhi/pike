#include "pike/session/ContextCompiler.hpp"

#include "ContextWindow.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <string>
#include <type_traits>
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
        } else if constexpr (std::is_same_v<T, RunOutcomeRecord>) {
          // Filtered out before compilation; it is session bookkeeping.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return message;
}

pike::ai::InferenceRequest CompileEntries(
    std::string_view system_prompt, std::string_view model,
    std::span<const detail::LineageEntry> entries) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system.assign(system_prompt.data(), system_prompt.size());

  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  const std::size_t count = entries.size();
  request.messages.reserve((window.last_boundary < count ? 1 : 0) +
                           (count - window.span_start));

  if (window.last_boundary < count) {
    request.messages.push_back(
        CompileRecord(*entries[window.last_boundary].record));
  }
  for (std::size_t i = window.span_start; i < count; ++i) {
    if (!detail::IsVisibleContent(*entries[i].record)) {
      continue;
    }
    request.messages.push_back(CompileRecord(*entries[i].record));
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
