#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace pike::session {

// Explicit frontend intent submitted to the Session Coordinator. Frontends
// never mutate session state directly (GLOSSARY.md "Session Command").
struct SubmitPrompt {
  std::string prompt{};
};

// Requests cancellation of the active Prompt Run and its provider transfer /
// in-flight tool work. The pending run publishes a failed RunFinished patch.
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

// Appends a CompactionBoundaryRecord summarizing the active branch so later
// context compilation can treat everything before it as compacted. Idle-only
// (automatic PromptRun compaction belongs to the recovery policy).
struct CompactSession {};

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
                 CloseSession>;

}  // namespace pike::session
