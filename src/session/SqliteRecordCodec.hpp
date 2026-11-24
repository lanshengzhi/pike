#pragma once

#include "SqliteSessionStore.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pike::session::detail {

struct RecordMetrics {
  std::int64_t input_tokens{0};
  std::int64_t output_tokens{0};
  std::int64_t cache_read_tokens{0};
  double cost_usd{0.0};
  std::string searchable_text{};
};

std::string EncodeRecordPayloadJson(const ConversationRecord& record);

Result<ConversationRecord> DecodeRecordPayloadJson(std::string_view kind,
                                                   std::string_view json);

RecordMetrics ExtractRecordMetrics(const ConversationRecord& record);

bool IsCountedMessageKind(std::string_view kind) noexcept;

Result<std::string> ExtractFirstUserMessageTitle(std::string_view payload_json);

Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view active_cursor_id, std::string_view default_cwd,
    std::string_view output_path);

Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd);

}  // namespace pike::session::detail
