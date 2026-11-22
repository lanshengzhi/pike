#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Result.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace pike::session::detail {

// ---- JSONL v3 wire serialization (implemented in JournalSerializer.cpp) ----

void AppendJsonString(std::string& out, std::string_view text);
[[nodiscard]] std::string SerializeHeaderLine(const SessionHeader& header);
[[nodiscard]] std::string SerializeEntryLine(std::string_view id,
                                             std::string_view parent_id,
                                             std::string_view timestamp,
                                             const ConversationRecord& record);

// ---- JSONL v3 wire parsing & summary (implemented in JournalParser.cpp) ----

[[nodiscard]] std::optional<SessionHeader> ReadSessionHeaderFast(
    const std::string& path);
[[nodiscard]] Result<SessionSnapshot> ParseSessionFileContent(
    const std::string& file_path, std::string_view content);
[[nodiscard]] std::optional<SessionSummary> SummarizeSessionFile(
    const std::string& path);

}  // namespace pike::session::detail
