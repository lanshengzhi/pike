#include "pike/session/ContextCompiler.hpp"

#include "pike/session/ConversationHistory.hpp"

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
          if (!rec.tool_calls.empty() || !rec.reasoning.empty()) {
            if (!rec.reasoning.empty()) {
              message.blocks.push_back(pike::ai::ThinkingBlock{
                  .thinking = rec.reasoning,
                  .signature = rec.reasoning_signature,
              });
            }
            if (!rec.text.empty()) {
              message.blocks.push_back(
                  pike::ai::TextBlock{.text = rec.text});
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
        }
      },
      record);
  return message;
}

}  // namespace

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, std::span<const ConversationRecord> records,
    std::string_view model) const {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system.assign(system_prompt.data(), system_prompt.size());
  request.messages.reserve(records.size());
  for (const ConversationRecord& record : records) {
    request.messages.push_back(CompileRecord(record));
  }
  return request;
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, const ConversationHistory& history,
    std::string_view model) const {
  const std::vector<ConversationRecord> records = history.ActiveRecords();
  return Compile(system_prompt, records, model);
}

}  // namespace pike::session
