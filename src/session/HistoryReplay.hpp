#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "ActiveWindow.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session::detail {

// What a turn needs before it can be sent again. The records keep everything;
// these rules only shape the request. They follow Pi's `transformMessages`.

// Whether `model` of `provider` produced the turn. A record that does not say
// counts as its own.
[[nodiscard]] bool ProducedBy(const AssistantTurnRecord& turn,
                              std::string_view provider,
                              std::string_view model);

// Thinking, signatures, and provider item ids mean something only to the model
// that produced them, and thinking sent as text reads like part of the answer.
void DropModelState(pike::ai::ModelMessage& assistant);

// Tool call ids in the alphabet and length that every provider accepts.
[[nodiscard]] std::string PortableToolCallId(std::string_view id);

// Results for the calls of `assistant` that none of the records up to the next
// assistant turn answers, as after a crash. Providers reject an open call.
[[nodiscard]] std::vector<pike::ai::ModelMessage> MissingToolResults(
    const AssistantTurnRecord& assistant,
    std::span<const ActiveWindow::Entry> later);

}  // namespace pike::session::detail
