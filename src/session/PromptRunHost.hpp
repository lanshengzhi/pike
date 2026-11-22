#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pike::session {

// Narrow internal host seam between PromptRun and SessionCoordinator::Impl.
// Keeps PromptRun decoupled from ReadModelBroker, JournalWriter,
// ResourceLoader, McpRuntimePort, and coordinator command-admission state.
class PromptRunHost {
 public:
  virtual ~PromptRunHost() = default;

  [[nodiscard]] virtual pike::EventLoop& Loop() noexcept = 0;
  [[nodiscard]] virtual pike::ai::ProviderAdapter& Adapter() noexcept = 0;
  [[nodiscard]] virtual pike::tools::ToolPipeline& Pipeline() noexcept = 0;
  [[nodiscard]] virtual const ConversationHistory& History() const noexcept = 0;
  [[nodiscard]] virtual const SessionCoordinator::Config& Config()
      const noexcept = 0;
  [[nodiscard]] virtual std::shared_ptr<bool> AliveToken() const noexcept = 0;

  [[nodiscard]] virtual bool IsInterruptRequested() const noexcept = 0;
  virtual void Publish(ReadModelPatchPayload payload) = 0;
  [[nodiscard]] virtual pike::Result<std::string> CommitRecord(
      const ConversationRecord& record) = 0;
  [[nodiscard]] virtual std::vector<QueuedPrompt> TakeQueuedPrompts(
      PromptDelivery delivery) = 0;

  // Prepares pipeline runtime context (bash session env, codemode store, and
  // deferred-tool activation buffer) immediately before starting a tool batch.
  virtual void PrepareToolBatch() = 0;
  [[nodiscard]] virtual std::vector<pike::ai::ToolSchema>
  TakePendingToolsAdded() = 0;

  // Updates active-run and last-error bookkeeping when a PromptRun finishes.
  virtual void OnPromptRunFinished(const void* run_ptr,
                                   std::optional<pike::Error> error) = 0;
};

}  // namespace pike::session
