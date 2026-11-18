#pragma once

#include "pike/session/PromptQueue.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace pike::session {

// Explicit frontend intent submitted to the Session Coordinator. Frontends
// never mutate session state directly (GLOSSARY.md "Session Command").
//
// Admission depends on session state, not on the caller: an idle session
// starts a Prompt Run immediately, while a running session queues the message
// for injection instead of rejecting it.
struct SubmitPrompt {
  std::string prompt{};
  // Only meaningful while a Prompt Run is active (GLOSSARY.md "Steering
  // Message" / "Follow-Up Message"). The default matches the interactive
  // case: text typed while the agent works steers the run in progress.
  PromptDelivery delivery{PromptDelivery::kSteer};
};

// Drops every queued Steering/Follow-Up message without starting work. The
// queued messages are frontend-owned pending intents, so clearing them is
// admissible in any session status; observers see the new queue through the
// Read Model.
struct ClearQueuedPrompts {};

// Requests cancellation of the active Prompt Run and its provider transfer /
// in-flight tool work. The pending run ends with the Aborted outcome and a
// RunFinished patch carrying the three-valued terminal state; in-flight tool
// calls record aborted results first. Queued Steering/Follow-Up messages
// are not discarded: an aborted run leaves them in the Read Model queue for
// the next run or for the frontend to clear (ADR-0007).
struct InterruptRun {};

// Re-points the active cursor at an earlier record; the next append branches
// from there.
struct SwitchBranch {
  std::string record_id{};
};

// Executes a user shell command and records it as a UserBashRecord.
struct RunUserBash {
  std::string command{};
  std::optional<std::int32_t> timeout_ms{};
};

// Replaces the model id used for subsequent Prompt Runs. Idle-only; frontend
// model selectors dispatch this instead of mutating session configuration.
struct SwitchModel {
  std::string model{};
};

// Summarizes the active branch through the Provider summarizer and appends a
// CompactionBoundaryRecord, so later context compilation sees the summary plus
// the retained recent records. `instructions` optionally focuses the summary
// (pi's `/compact [instructions]`). Idle-only; automatic PromptRun compaction
// is driven by the threshold and recovery policies.
struct CompactSession {
  std::string instructions{};
};

// Appends a BranchSummaryRecord. Empty source ids default to the active
// session/cursor, which is the summary of the branch being left behind.
struct AppendBranchSummary {
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
};

struct CloseSession {};

using SessionCommand =
    std::variant<SubmitPrompt, InterruptRun, SwitchBranch, RunUserBash,
                 SwitchModel, CompactSession, AppendBranchSummary,
                 ClearQueuedPrompts, CloseSession>;

}  // namespace pike::session
