#pragma once

#include "JsonlSessionStore.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <span>
#include <string>
#include <string_view>

namespace pike::session::detail {

// Encodes line 1 (`{"type":"session","version":3,...}`) without trailing `\n`.
[[nodiscard]] std::string EncodeSessionHeaderLine(const SessionHeader& header);

// Encodes one session JSONL entry line without trailing `\n`.
[[nodiscard]] std::string EncodeSessionEntryLine(
    std::string_view id, std::string_view parent_id, std::string_view timestamp,
    const ConversationRecord& record);

// Reads and validates only the leading `type: "session"` header line from
// `file_path` (bounded prefix scan for fast discovery).
[[nodiscard]] Result<SessionHeader> ReadSessionHeaderOnly(
    std::string_view file_path);

// Parses complete session JSONL content into a SessionSnapshot.
[[nodiscard]] Result<SessionSnapshot> ParseJsonlContent(
    std::string_view content, std::string_view file_path,
    std::string_view fallback_cwd);

// Reads and parses a JSONL session file from disk.
[[nodiscard]] Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd);

// Writes a complete session JSONL file atomically and returns the target path.
// Rejects overwriting `source_session_path` when non-empty.
[[nodiscard]] Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view default_cwd, std::string_view output_path,
    std::string_view source_session_path = {});

// True for conversation message records counted in
// `SessionSummary::message_count`.
[[nodiscard]] bool IsCountedMessageRecord(
    const ConversationRecord& record) noexcept;

}  // namespace pike::session::detail
