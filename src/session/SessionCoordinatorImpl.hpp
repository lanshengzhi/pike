#pragma once

#include "ConversationHistory.hpp"
#include "PromptRunHost.hpp"
#include "ReadModelBroker.hpp"
#include "SqliteSessionStore.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/WorkspaceSnapshotter.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::session {

namespace detail {

[[nodiscard]] std::vector<std::string> ProjectLineage(const Lineage& lineage);
[[nodiscard]] std::vector<ReadLabel> ProjectLabels(
    const ConversationHistory& history);
[[nodiscard]] std::vector<ReadRecord> ProjectRecords(
    const ConversationHistory& history);
[[nodiscard]] std::string QueueDeliveryModeName(
    pike::config::QueueDeliveryMode mode);

// Implemented in src/session/SessionResourceSync.cpp.
[[nodiscard]] ReadResources ProjectResources(
    const pike::config::ResourceSnapshot& snap,
    std::uint64_t reload_generation);
[[nodiscard]] std::optional<std::string> InitializeResourcesForReadModel(
    const ConversationHistory& history, pike::tools::ToolPipeline& pipeline,
    SessionCoordinator::Config& config,
    std::unique_ptr<pike::config::ResourceLoader>& resource_loader,
    std::optional<pike::config::ResourceSnapshot>& current_resources,
    std::vector<std::string>& base_sandbox_writable_paths);
void SyncUnknownContextWindowDiagnostic(
    ReadResources& resources, const SessionCoordinator::Config& config);

}  // namespace detail

struct SessionCoordinator::Impl final : public PromptRunHost {
  // Store + history owned on behalf of a frontend or WorkspaceEngine that
  // opened the session through Open() / OpenWithSharedStore().
  struct Owned {
    std::optional<SqliteSessionStore> owned_store{};
    std::unique_ptr<SqliteSessionStore> external_store{};
    SqliteSessionStore* store{nullptr};
    ConversationHistory history{};

    Result<void> BindStoreFor(std::string_view db_path);
    Result<ConversationHistory> LoadHistory(std::string_view source);
    Result<ConversationHistory> OpenHistory(const SessionOpenSpec& spec,
                                            std::string_view session_dir_arg);
    Result<ConversationHistory> OpenExistingHistory(
        const SessionOpenSpec& spec);
  };

  struct QueuedApprovalWait {
    PendingApproval approval{};
    bool record_local_policy_decision{true};
    std::move_only_function<void(pike::Result<ApprovalDecision>)> complete{};
  };
  struct CancellableTask {
    bool active{false};
    std::uint64_t generation{0};
    pike::CancelSource cancel{};
    pike::AsyncOp op{};

    [[nodiscard]] std::uint64_t Begin() {
      Cancel();
      ++generation;
      active = true;
      cancel = pike::CancelSource{};
      op = {};
      return generation;
    }

    void AttachOp(std::uint64_t gen, pike::AsyncOp pending) noexcept {
      if (active && generation == gen) {
        op = std::move(pending);
      }
    }

    void Clear(std::uint64_t gen) noexcept {
      if (generation == gen) {
        active = false;
        op = {};
      }
    }

    void Cancel() {
      if (!active) {
        return;
      }
      // Detach all member state onto the stack BEFORE signalling cancellation:
      // synchronous cancellation callbacks (e.g. ReadModel observers) may
      // destroy SessionCoordinator or start a new task re-entrantly.
      active = false;
      ++generation;
      auto local_cancel = std::move(cancel);
      auto local_op = std::move(op);
      cancel = pike::CancelSource{};
      op = {};
      local_cancel.Cancel();
      local_op.Cancel();
    }
  };
  struct PromptRun;

  Impl(pike::EventLoop& loop_ref, pike::ai::ProviderAdapter& adapter_ref,
       pike::tools::ToolPipeline& pipeline_ref,
       ConversationHistory& history_ref, SessionCoordinator::Config cfg);
  Impl(pike::EventLoop& loop_ref, pike::ai::ProviderAdapter& adapter_ref,
       pike::tools::ToolPipeline& pipeline_ref, std::unique_ptr<Owned> owned_in,
       SessionCoordinator::Config cfg);

  // ---- PromptRunHost implementation -------------------------------------
  pike::EventLoop& Loop() noexcept override { return loop; }
  pike::ai::ProviderAdapter& Adapter() noexcept override { return adapter; }
  pike::tools::ToolPipeline& Pipeline() noexcept override { return pipeline; }
  const ConversationHistory& History() const noexcept override {
    return history;
  }
  const SessionCoordinator::Config& Config() const noexcept override {
    return config;
  }
  pike::WeakHandle<PromptRunHost> WeakHost() const noexcept override {
    return host_lifetime.Weak();
  }
  bool IsInterruptRequested() const noexcept override {
    return broker.State().interrupt_requested;
  }
  void Publish(ReadModelPatchPayload payload) override;
  Result<std::string> CommitRecord(const ConversationRecord& record) override;
  Result<std::vector<std::string>> CommitRecords(
      std::span<const ConversationRecord> records) override;
  const std::vector<pike::config::SystemPromptSection>* FindPromptSections(
      std::string_view record_id) const noexcept override;
  void RecordPromptSections(
      std::string record_id,
      std::vector<pike::config::SystemPromptSection> sections) override;
  std::vector<QueuedPrompt> TakeQueuedPrompts(PromptDelivery delivery) override;
  pike::tools::ToolBatchContext BeginToolBatch() override;
  std::vector<pike::ai::ToolSchema> TakePendingToolsAdded() override;
  std::vector<SubagentExecutionRecord> TakePendingSubagentRecords() override;
  PolicyVerdict EvaluateToolPolicy(
      const pike::tools::ToolCallRequest& call) const override;
  std::string EnqueueLocalApproval(
      PendingApproval approval,
      std::move_only_function<void(pike::Result<ApprovalDecision>)> on_decision)
      override;
  void CancelLocalApproval(std::string_view approval_id) override;
  pike::ProcDriver& SnapshotProcs() noexcept override { return snapshot_procs; }
  std::string ResolveSnapshotWorkspaceRoot() const override {
    return ResolveWorkspaceRootForSnapshots();
  }
  const std::optional<std::string>& BaselineWorkspaceTree()
      const noexcept override {
    return baseline_workspace_tree;
  }
  void SetBaselineWorkspaceTree(std::string tree_sha) override {
    baseline_workspace_tree = std::move(tree_sha);
  }
  void OnPromptRunFinished(const void* run_ptr,
                           std::optional<pike::Error> error) override;

  // ---- Coordinator lifecycle & helpers ----------------------------------
  void FinishConstruction();
  void AttachPipelineObservers();
  void AttachBackgroundProcessObserver();
  void EnqueueBackgroundNotification(std::string message);
  [[nodiscard]] std::string EnqueueApprovalWait(
      PendingApproval approval, bool record_local_policy_decision,
      std::move_only_function<void(pike::Result<ApprovalDecision>)>
          on_decision);
  void CancelApprovalWait(std::string_view approval_id);
  void CancelAllApprovals(bool include_local);
  void RepublishPendingApprovalIfNeeded();
  [[nodiscard]] std::string ResolveWorkspaceRootForSnapshots() const;
  [[nodiscard]] std::optional<std::string> ResolveTargetTreeShaForLineage(
      const std::vector<const HistoryEntry*>& target_lineage) const;
  void StartWorkspaceRestore(std::string tree_sha);
  void CancelActiveWorkspaceRestore();
  [[nodiscard]] pike::tools::BashSessionEnv BuildBashSessionEnv() const;
  void SyncActiveToolsFromHistory();
  // Re-roots the runtime (sandbox workspace_root unless the role is confined
  // to readable_paths, user bash working directory, policy gate, and tool
  // pipeline) on `cwd`; a missing directory becomes a pipeline config error
  // instead of leaving tools rooted in the previous workspace.
  void SyncRuntimeWorkspace(std::string_view cwd);
  // Pushes the current sandbox spec to the tool pipeline, keeping its root.
  void SyncPipelineSandbox();

  // Implemented in src/session/SessionResourceSync.cpp.
  void EnsureResourceLoader();
  void ApplySettingsToRuntime(const pike::config::Settings& merged);
  void RebuildSystemPromptSections();
  void ApplyResourceSnapshot(pike::config::ResourceSnapshot snapshot);
  void PublishUnknownContextDiagnosticIfChanged();
  void FinishReloadWithSnapshot(pike::config::ResourceSnapshot next,
                                std::shared_ptr<bool> cancelled);
  [[nodiscard]] std::string ExpandUserPrompt(std::string_view text);

  // Implemented in src/session/SessionLifecycleOps.cpp.
  void PublishSessionReplaced(std::string reason,
                              std::string forked_editor_text = {});

  void PublishQueue(std::vector<QueuedPrompt> prompts);
  Result<void> EnqueuePrompt(const SubmitPrompt& command);

  // Implemented in src/session/PromptRun.cpp: governs one admitted Prompt Run
  // asynchronously on the EventLoop (ADR-0001).
  void StartPromptRun(std::string_view user_prompt,
                      std::vector<pike::ai::ImageBlock> images = {});
  void CancelActiveRun();
  void ShutdownActiveRun();
  void AbortActiveRetry();
  void CancelInFlightMcpWork();

  Result<void> SubmitPromptRun(const SubmitPrompt& command);
  Result<void> SubmitInterruptRun();
  Result<void> SubmitSwitchBranch(const SwitchBranch& command);
  Result<void> SubmitResolveApproval(const ResolveApproval& command);
  Result<void> SubmitUndoLastTurn(const UndoLastTurn& command);
  Result<void> SubmitSwitchModel(const SwitchModel& command);
  void RefreshModelMetadata();
  void ClearActiveModel();
  Result<void> SubmitSetThinkingLevel(const SetThinkingLevel& command);
  Result<void> SubmitCompact(const CompactSession& command);
  Result<void> SubmitSetAutoCompaction(const SetAutoCompaction& command);
  Result<void> SubmitSetQueueMode(const SetQueueMode& command);
  Result<void> SubmitSetAutoRetry(const SetAutoRetry& command);
  Result<void> SubmitAppendBranchSummary(const AppendBranchSummary& command);
  Result<void> SubmitSetSessionName(const SetSessionName& command);
  Result<void> SubmitSetEntryLabel(const SetEntryLabel& command);
  Result<void> SubmitCloseSession();
  Result<void> SubmitUserBash(const RunUserBash& command);
  Result<void> SubmitAbortUserBash();
  Result<void> SubmitNewSession(const NewSession& command);
  Result<void> SubmitResumeSession(const ResumeSession& command);
  Result<void> SubmitForkSession(const ForkSession& command);
  Result<void> SubmitCloneSession(const CloneSession& command);
  Result<void> SubmitImportSession(const ImportSession& command);
  Result<void> SubmitExportSession(const ExportSession& command);
  Result<void> SubmitSetProjectTrust(const SetProjectTrust& command);
  Result<void> SubmitReloadResources(const ReloadResources& command);
  Result<void> SubmitManageMcp(const ManageMcp& command);
  Result<void> SubmitUpdateUserSettings(const UpdateUserSettings& command);
  Result<void> Submit(const SessionCommand& command);
  [[nodiscard]] bool HasActiveWork() const noexcept;

  ReadModelSubscription Subscribe(
      std::size_t capacity, std::function<void(const ReadModelEvent&)> live);

  pike::EventLoop& loop;
  pike::ai::ProviderAdapter& adapter;
  pike::tools::ToolPipeline& pipeline;
  pike::ProcDriver user_bash_procs;
  pike::ProcDriver snapshot_procs;
  std::unique_ptr<Owned> owned{};
  ConversationHistory& history;
  pike::LifetimeOwner<Impl> lifetime{this};
  pike::LifetimeOwner<PromptRunHost> host_lifetime{this};
  pike::LifetimeOwner<SessionCoordinator> coordinator_lifetime{nullptr};
  SessionCoordinator::Config config;
  // Host-provided sandbox writable_paths before any settings are merged; each
  // settings application resets to this base so revoked project paths (for
  // example after /untrust) never stick.
  std::vector<std::string> base_sandbox_writable_paths;
  PolicyGate policy_gate;
  std::unique_ptr<pike::config::ResourceLoader> resource_loader{};
  std::optional<pike::config::ResourceSnapshot> current_resources{};
  std::optional<bool> session_trust_override{};
  std::uint64_t reload_generation{0};
  ReadModelBroker broker;
  std::shared_ptr<PromptRun> active_run{};
  std::optional<pike::Error> last_run_error{};
  std::optional<pike::OpId> active_user_bash_op{};
  std::move_only_function<void()> active_user_bash_cancel{};
  CancellableTask active_compact{};
  CancellableTask active_branch_summary{};
  bool active_reload_in_flight{false};
  pike::CancelSource active_reload_cancel_src{};
  pike::AsyncOp active_reload_task_op{};
  std::move_only_function<void()> active_reload_cancel{};
  std::shared_ptr<bool> active_reload_cancelled{};
  bool active_mcp_in_flight{false};
  std::move_only_function<void()> active_mcp_cancel{};
  std::shared_ptr<bool> active_mcp_cancelled{};
  std::vector<pike::ai::ToolSchema> pending_tools_added{};
  std::vector<SubagentExecutionRecord> pending_subagent_records{};
  std::deque<QueuedApprovalWait> approval_queue{};
  std::uint64_t next_approval_seq{0};
  std::optional<std::string> baseline_workspace_tree{};
  bool active_workspace_restore_in_flight{false};
  pike::AsyncOp active_workspace_restore_op{};
  std::unordered_map<std::string,
                     std::vector<pike::config::SystemPromptSection>>
      prompt_sections_by_record_id{};
  std::uint64_t next_queued_prompt_id{1};
};

}  // namespace pike::session
