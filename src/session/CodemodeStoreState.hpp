#pragma once

#include <string>

namespace pike::session {

class ConversationHistory;

// Replays `codemode-store` CustomEntryRecords along the active lineage of
// `history` and returns the merged JSON object string ("{}" when empty).
[[nodiscard]] std::string BuildCodemodeStoreJson(
    const ConversationHistory& history);

}  // namespace pike::session
