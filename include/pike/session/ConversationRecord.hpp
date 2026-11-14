#pragma once

#include <string>
#include <variant>

namespace pike::session {

// Session-side domain records (see GLOSSARY.md "Conversation Record").
// T09 extends this set with tool executions, user shell executions, branch
// summaries, and compaction boundaries; the variant seam is introduced here
// for the three-stage message model (ADR-0004).
struct UserPromptRecord {
  std::string text{};
};

struct AssistantTurnRecord {
  std::string text{};
};

using ConversationRecord = std::variant<UserPromptRecord, AssistantTurnRecord>;

}  // namespace pike::session
