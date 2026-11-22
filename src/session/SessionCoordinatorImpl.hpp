#pragma once

#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/ProcDriver.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

struct SessionCoordinator::Impl {
  struct Subscriber {
    std::uint64_t id{0};
    std::size_t capacity{64};
    std::uint64_t notified_revision{0};
    std::vector<ReadModelEvent> pending{};
    bool overflowed{false};
    bool unsubscribed{false};
    std::function<void(const ReadModelEvent&)> live{};
  };

  // Journal + history owned on behalf of a frontend that opened the session
  // through SessionCoordinator::Open(). The borrowing constructor leaves
  // this empty.
  struct Owned {
    JournalWriter journal;
    ConversationHistory history{};
  };

  struct ObserverGate {
    Impl* owner;
  };
  struct PromptRun;

  Impl(pike::EventLoop& loop_ref, pike::ai::ProviderAdapter& adapter_ref,
       pike::tools::ToolPipeline& pipeline_ref,
       ConversationHistory& history_ref, Config cfg);
  Impl(pike::EventLoop& loop_ref, pike::ai::ProviderAdapter& adapter_ref,
       pike::tools::ToolPipeline& pipeline_ref, std::unique_ptr<Owned> owned_in,
       Config cfg);

  void AttachPipelineObservers();
  void ApplyModelMetadata(const pike::ai::ModelInfo& info);
  void RefreshModelMetadata();
  void RefreshBashSessionEnv();
  void SyncActiveToolsFromHistory();
  [[nodiscard]] std::string BuildCodemodeStoreJson() const;
  void EnsureResourceLoader();
  void InitResources();
  void ApplyResourceSnapshot(pike::config::ResourceSnapshot snapshot,
                             bool publish_patch);
  [[nodiscard]] std::string ExpandUserPrompt(std::string_view text);
  static ReadModelBase BuildBase(const ConversationHistory& history,
                                 const Config& config,
                                 const JournalWriter* journal);
  void PublishSessionReplaced(std::string reason,
                              std::string forked_editor_text = {});

  void Publish(ReadModelPatchPayload payload);
  void Notify(const ReadModelPatch& patch);
  Result<std::string> CommitRecord(const ConversationRecord& record);

  void PublishQueue(std::vector<QueuedPrompt> prompts);
  Result<void> EnqueuePrompt(const SubmitPrompt& command);
  std::vector<QueuedPrompt> TakeQueuedPrompts(PromptDelivery delivery);

  // Implemented in src/session/PromptRun.cpp: governs one admitted Prompt Run
  // asynchronously on the EventLoop (ADR-0012).
  void StartPromptRun(std::string_view user_prompt,
                      std::vector<pike::ai::ImageBlock> images = {});
  void CancelActiveRun();
  void AbortActiveRetry();

  Result<void> SubmitPromptRun(const SubmitPrompt& command);
  Result<void> SubmitInterruptRun();
  Result<void> SubmitSwitchBranch(const SwitchBranch& command);
  Result<void> SubmitSwitchModel(const SwitchModel& command);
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
  Result<void> Submit(const SessionCommand& command);
  [[nodiscard]] bool HasActiveWork() const noexcept;

  ReadModelSubscription Subscribe(
      std::size_t capacity, std::function<void(const ReadModelEvent&)> live);
  void Unsubscribe(std::uint64_t id) noexcept;
  std::vector<ReadModelEvent> Drain(std::uint64_t id);
  bool Overflowed(std::uint64_t id) const;

  pike::EventLoop& loop;
  pike::ai::ProviderAdapter& adapter;
  pike::tools::ToolPipeline& pipeline;
  pike::ProcDriver user_bash_procs;
  std::unique_ptr<Owned> owned{};
  ConversationHistory& history;
  std::shared_ptr<ObserverGate> gate{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  Config config;
  ReadModelBase state;
  std::shared_ptr<PromptRun> active_run{};
  std::optional<pike::Error> last_run_error{};
  std::optional<pike::OpId> active_user_bash_op{};
  std::move_only_function<void()> active_user_bash_cancel{};
  std::move_only_function<void()> active_compact_cancel{};
  bool active_reload_in_flight{false};
  bool active_mcp_in_flight{false};
  std::vector<pike::ai::ToolSchema> pending_tools_added{};
  std::unique_ptr<pike::config::ResourceLoader> resource_loader{};
  std::optional<pike::config::ResourceSnapshot> current_resources{};
  std::uint64_t reload_generation{0};
  std::deque<ReadModelPatch> outbox{};
  bool notifying{false};
  std::uint64_t next_queued_prompt_id{1};
  std::vector<std::unique_ptr<Subscriber>> subscribers;
  std::uint64_t next_subscription_id{1};
  SessionCoordinator* this_owner{nullptr};
};

}  // namespace pike::session
