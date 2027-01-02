#include "HistoryReplay.hpp"

#include "pike/support/Overloaded.hpp"

#include <algorithm>
#include <cstddef>
#include <unordered_set>
#include <utility>
#include <variant>

namespace pike::session::detail {

namespace {

// A model id may carry its provider as a prefix or leave it out.
std::string_view WithoutProvider(std::string_view model,
                                 std::string_view provider) {
  if (!provider.empty() && model.size() > provider.size() &&
      model.starts_with(provider) && model[provider.size()] == '/') {
    model.remove_prefix(provider.size() + 1);
  }
  return model;
}

}  // namespace

bool ProducedBy(const AssistantTurnRecord& turn, std::string_view provider,
                std::string_view model) {
  if (!turn.provider.empty() && !provider.empty() &&
      turn.provider != provider) {
    return false;
  }
  return turn.model.empty() || model.empty() ||
         WithoutProvider(turn.model, turn.provider) ==
             WithoutProvider(model, provider);
}

void DropModelState(pike::ai::ModelMessage& assistant) {
  std::erase_if(assistant.blocks, [](const pike::ai::AssistantBlock& block) {
    const auto* text = std::get_if<pike::ai::TextBlock>(&block);
    return std::holds_alternative<pike::ai::ThinkingBlock>(block) ||
           (text != nullptr && text->text.empty());
  });
  for (pike::ai::AssistantBlock& block : assistant.blocks) {
    std::visit(pike::Overloaded{
                   [](pike::ai::TextBlock& text) { text.signature.clear(); },
                   [](pike::ai::ThinkingBlock&) {},
                   [](pike::ai::ToolUseBlock& call) {
                     call.id = PortableToolCallId(call.id);
                     call.item_id.clear();
                   },
               },
               block);
  }
}

std::string PortableToolCallId(std::string_view id) {
  constexpr std::size_t kMaxLength = 64;
  std::string out{id.substr(0, kMaxLength)};
  std::ranges::replace_if(
      out,
      [](char c) {
        return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-');
      },
      '_');
  return out;
}

std::vector<pike::ai::ModelMessage> MissingToolResults(
    const AssistantTurnRecord& assistant,
    std::span<const ActiveWindow::Entry> later) {
  std::vector<pike::ai::ModelMessage> missing;
  if (assistant.tool_calls.empty()) {
    return missing;
  }
  std::unordered_set<std::string_view> answered;
  for (const ActiveWindow::Entry& entry : later) {
    if (std::holds_alternative<AssistantTurnRecord>(*entry.record)) {
      break;
    }
    if (const auto* result = std::get_if<ToolExecutionRecord>(entry.record)) {
      answered.insert(result->tool_call_id);
    }
  }
  for (const ToolCallRecord& call : assistant.tool_calls) {
    if (!answered.contains(call.id)) {
      missing.push_back({
          .role = pike::ai::MessageRole::kTool,
          .content =
              "Tool result missing; outcome unknown — the call may have taken "
              "effect.",
          .tool_call_id = call.id,
          .tool_effect = pike::ai::ToolEffect::kUnknown,
      });
    }
  }
  return missing;
}

}  // namespace pike::session::detail
