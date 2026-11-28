#pragma once

#include "JsonlSessionStore.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session::detail {

// Extracts searchable plain text from a ConversationRecord for session search.
[[nodiscard]] std::string ExtractSearchableText(
    const ConversationRecord& record);

// Tokenizes `query` and searches `snapshots` in memory, returning top `limit`
// hits ranked by term matches and recency.
[[nodiscard]] std::vector<SessionSearchHit> SearchSessionSnapshots(
    std::span<const SessionSnapshot> snapshots, std::string_view query,
    std::size_t limit);

}  // namespace pike::session::detail
