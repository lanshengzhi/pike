#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/ContextCompaction.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <functional>
#include <memory>
#include <string>

namespace pike::session {

// Shared compaction execution, journal-first commit, and CompactionFinished
// patch publication used by both manual `/compact` (`SessionCoordinator`) and
// automatic threshold/overflow compaction (`PromptRun`).
struct CompactionRunSpec {
  std::string reason{};  // "manual" | "threshold" | "overflow"
  std::string model{};
  std::string custom_instructions{};
  bool force{false};
  bool will_retry_on_success{false};
  // When non-empty, an empty compaction plan (nothing fits below the keep-
  // recent budget) resolves with kInvalidArgument using this message instead
  // of `Result<bool>{false}`.
  std::string nothing_to_compact_error{};
  CompactionSummarizer summarizer{};
};

struct CompactionRunCallbacks {
  // Returns true while the caller still accepts completion (e.g., coordinator
  // alive and PromptRun unfinished).
  std::function<bool()> is_active{};
  // Invoked once a CompactionBoundaryRecord is ready to commit journal-first.
  std::move_only_function<pike::Status(ConversationRecord)> commit{};
  // Publishes CompactionFinished (and any failure outcome) to the Read Model.
  std::function<void(ReadModelPatchPayload)> publish{};
  // Invoked once with `true` when a boundary was committed, `false` when
  // nothing needed compaction (and `nothing_to_compact_error` was empty), or
  // an error on failure/cancellation.
  std::move_only_function<void(pike::Result<bool>)> on_done{};
};

// Runs one ContextCompaction asynchronously on the reactor. Returns a cancel
// handle when the compaction is still in flight, or an empty function if
// `on_done` already ran synchronously.
[[nodiscard]] std::move_only_function<void()> StartCompactionCommit(
    const CompactionConfig& config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
    CompactionRunCallbacks callbacks);

}  // namespace pike::session
