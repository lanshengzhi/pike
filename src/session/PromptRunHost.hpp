#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike {
class ProcDriver;
}  // namespace pike

namespace pike::session {

// Narrow internal host seam between PromptRun and SessionCoordinator::Impl.
// Keeps PromptRun decoupled from ReadModelBroker, SqliteSessionStore,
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
  [[nodiscard]] virtual pike::WeakHandle<PromptRunHost> WeakHost()
      const noexcept = 0;

  [[nodiscard]] virtual bool IsInterruptRequested() const noexcept = 0;
  virtual void Publish(ReadModelPatchPayload payload) = 0;
  [[nodiscard]] virtual pike::Result<std::string> CommitRecord(
      const ConversationRecord& record) = 0;
  [[nodiscard]] virtual pike::Result<std::vector<std::string>> CommitRecords(
      std::span<const ConversationRecord> records) = 0;
  [[nodiscard]] virtual const std::vector<pike::config::SystemPromptSection>*
  FindPromptSections(std::string_view record_id) const noexcept = 0;
  virtual void RecordPromptSections(
      std::string record_id,
      std::vector<pike::config::SystemPromptSection> sections) = 0;
  [[nodiscard]] virtual std::vector<QueuedPrompt> TakeQueuedPrompts(
      PromptDelivery delivery) = 0;

  // Resets the deferred-tool activation buffer and snapshots a fresh immutable
  // ToolBatchContext (bash session env) immediately before starting a tool
  // batch.
  [[nodiscard]] virtual pike::tools::ToolBatchContext BeginToolBatch() = 0;
  [[nodiscard]] virtual std::vector<pike::ai::ToolSchema>
  TakePendingToolsAdded() = 0;
  [[nodiscard]] virtual std::vector<SubagentExecutionRecord>
  TakePendingSubagentRecords() = 0;

  [[nodiscard]] virtual PolicyVerdict EvaluateToolPolicy(
      const pike::tools::ToolCallRequest& call) const = 0;
  [[nodiscard]] virtual std::string EnqueueLocalApproval(
      PendingApproval approval,
      std::move_only_function<void(pike::Result<ApprovalDecision>)>
          on_decision) = 0;
  virtual void CancelLocalApproval(std::string_view approval_id) = 0;
  [[nodiscard]] virtual pike::ProcDriver& SnapshotProcs() noexcept = 0;
  [[nodiscard]] virtual std::string ResolveSnapshotWorkspaceRoot() const = 0;
  [[nodiscard]] virtual const std::optional<std::string>&
  BaselineWorkspaceTree() const noexcept = 0;
  virtual void SetBaselineWorkspaceTree(std::string tree_sha) = 0;

  // Updates active-run and last-error bookkeeping when a PromptRun finishes.
  virtual void OnPromptRunFinished(const void* run_ptr,
                                   std::optional<pike::Error> error) = 0;
};

}  // namespace pike::session
