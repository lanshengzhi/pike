#pragma once

#include "ContextCompaction.hpp"
#include "ConversationHistory.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/CompactionConfig.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <functional>
#include <memory>
#include <string>

namespace pike::session {

struct CompactionRunSpec {
  std::string reason{};  // "manual" | "threshold" | "overflow"
  std::string model{};
  std::string custom_instructions{};
  bool force{false};
  bool will_retry_on_success{false};
  std::string nothing_to_compact_error{};
  CompactionSummarizer summarizer{};
};

struct CompactionRunCallbacks {
  std::function<bool()> is_active{};
  std::move_only_function<pike::Status(ConversationRecord)> commit{};
  std::function<void(ReadModelPatchPayload)> publish{};
  std::move_only_function<void(pike::Result<bool>)> on_done{};
};

[[nodiscard]] std::move_only_function<void()> StartCompactionCommit(
    const CompactionConfig& config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
    CompactionRunCallbacks callbacks);

// Coroutine wrapper around StartCompactionCommit() for `PromptRun` with full
// CancelToken and RAII destructor cancellation support.
[[nodiscard]] pike::Task<pike::Result<bool>> RunCompactionCommit(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
    std::function<bool()> is_active,
    std::move_only_function<pike::Status(ConversationRecord)> commit,
    std::function<void(ReadModelPatchPayload)> publish,
    pike::CancelToken token = {});

}  // namespace pike::session
