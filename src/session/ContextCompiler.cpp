#include "pike/session/ContextCompiler.hpp"

#include <type_traits>
#include <utility>

namespace pike::session {

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, std::span<const ConversationRecord> records,
    std::string_view model) const {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system.assign(system_prompt.data(), system_prompt.size());
  request.messages.reserve(records.size());

  for (const ConversationRecord& record : records) {
    std::visit(
        [&request](const auto& rec) {
          using T = std::decay_t<decltype(rec)>;
          if constexpr (std::is_same_v<T, UserPromptRecord>) {
            request.messages.push_back(
                pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                       .content = rec.text});
          } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
            request.messages.push_back(
                pike::ai::ModelMessage{.role = pike::ai::MessageRole::kAssistant,
                                       .content = rec.text});
          }
        },
        record);
  }
  return request;
}

}  // namespace pike::session
