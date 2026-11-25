#include "pike/session/ConversationRecord.hpp"

namespace pike::session {

std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept {
  return kConversationRecordKinds[record.index()];
}

}  // namespace pike::session
