#include "pike/session/ContextCompiler.hpp"

#include "pike/session/ConversationHistory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

// Run outcome markers are session bookkeeping, not conversation content:
// they never reach the model (ADR-0007).
bool IsRunOutcome(const ConversationRecord& record) {
  return std::holds_alternative<RunOutcomeRecord>(record);
}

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
        } else if constexpr (std::is_same_v<T, RunOutcomeRecord>) {
          // Filtered out before compilation; it is session bookkeeping.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return message;
}

pike::ai::InferenceRequest CompileLineage(
    std::string_view system_prompt, std::string_view model,
    std::span<const ConversationRecord> records,
    std::span<const RecordId> record_ids) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system.assign(system_prompt.data(), system_prompt.size());

  const std::size_t count = records.size();
  std::size_t last_boundary = count;
  for (std::size_t i = count; i > 0; --i) {
    if (std::holds_alternative<CompactionBoundaryRecord>(records[i - 1])) {
      last_boundary = i - 1;
      break;
    }
  }

  if (last_boundary == count) {
    request.messages.reserve(count);
    for (const ConversationRecord& record : records) {
      if (IsRunOutcome(record)) {
        continue;
      }
      request.messages.push_back(CompileRecord(record));
    }
    return request;
  }

  const auto& boundary =
      std::get<CompactionBoundaryRecord>(records[last_boundary]);

  // Resolve the retained suffix. A stable id wins; the durable record count is
  // the fallback for in-memory runs, legacy boundaries, or a fork that removed
  // the identified record. Without either, only the summary is visible (the
  // pre-retention behavior).
  std::size_t kept_start = last_boundary;
  bool resolved = false;
  if (!boundary.first_kept_record_id.empty() &&
      record_ids.size() == count) {
    for (std::size_t i = 0; i < last_boundary; ++i) {
      if (record_ids[i] == boundary.first_kept_record_id) {
        kept_start = i;
        resolved = true;
        break;
      }
    }
  }
  if (!resolved && boundary.kept_record_count > 0 &&
      boundary.kept_record_count <= last_boundary) {
    kept_start = last_boundary - boundary.kept_record_count;
  }

  // Never re-emit an older boundary summary inside the retained suffix: the
  // model-visible chain is exactly one summary followed by retained records.
  for (std::size_t i = last_boundary; i > 0; --i) {
    if (std::holds_alternative<CompactionBoundaryRecord>(records[i - 1])) {
      if (kept_start <= i - 1) {
        kept_start = i;
      }
      break;
    }
  }
  // A retained suffix must not start with an orphan tool result; including
  // the assistant tool call keeps the pairing complete.
  while (kept_start > 0 && kept_start < last_boundary &&
         std::holds_alternative<ToolExecutionRecord>(records[kept_start])) {
    --kept_start;
  }

  request.messages.reserve(1 + (last_boundary - kept_start) +
                           (count - last_boundary - 1));
  request.messages.push_back(CompileRecord(records[last_boundary]));
  for (std::size_t i = kept_start; i < last_boundary; ++i) {
    if (std::holds_alternative<CompactionBoundaryRecord>(records[i]) ||
        IsRunOutcome(records[i])) {
      continue;
    }
    request.messages.push_back(CompileRecord(records[i]));
  }
  for (std::size_t i = last_boundary + 1; i < count; ++i) {
    if (IsRunOutcome(records[i])) {
      continue;
    }
    request.messages.push_back(CompileRecord(records[i]));
  }
  return request;
}

}  // namespace

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, std::span<const ConversationRecord> records,
    std::string_view model) const {
  return CompileLineage(system_prompt, model, records, {});
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, const ConversationHistory& history,
    std::string_view model) const {
  const Lineage lineage = history.LineageIds();
  std::vector<ConversationRecord> records;
  std::vector<RecordId> ids;
  records.reserve(lineage.size());
  ids.reserve(lineage.size());
  for (const RecordId& id : lineage) {
    const HistoryEntry* entry = history.Find(id);
    if (entry == nullptr) {
      continue;
    }
    records.push_back(entry->record);
    ids.push_back(id);
  }
  return CompileLineage(system_prompt, model, records, ids);
}

}  // namespace pike::session
