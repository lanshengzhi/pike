#pragma once

#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pike::session::detail {

[[nodiscard]] std::string RenderHtmlDocument(
    const SessionHeader& header, const std::vector<HistoryEntry>& entries,
    std::string_view leaf_id, std::string_view system_prompt);

}  // namespace pike::session::detail
