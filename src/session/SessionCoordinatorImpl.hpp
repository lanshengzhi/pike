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
    // Revision already represented by the Base/Patches delivered to this
    // subscriber. A reentrant subscription starts at the current Base and
    // must not receive an older or duplicate patch from the pending outbox.
    std::uint64_t notified_revision{0};
    std::vector<ReadModelEvent> pending{};
    bool overflowed{false};
    std::function<void(const ReadModelEvent&)> live{};
  };

  // Journal + history owned on behalf of a frontend that opened the session
  // through SessionCoordinator::Open(). The borrowing constructor leaves
  // this empty.
  struct Owned {
    JournalWriter journal;
    ConversationHistory history{};
  };

  // Indirection for the pipeline observer callbacks: they capture this
  // gate instead of `this` so that a coordinator whose successor already
  // attached its own observers (TUI session switching opens the new session
  // before releasing the old one) never calls into a dead Impl, and its
  // destructor never clears the single observer slot out from under the
  // successor. Destruction nulls `owner`, turning stale callbacks into
  // no-ops.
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
  static ReadModelBase BuildBase(const ConversationHistory& history);

  void Publish(ReadModelPatchPayload payload);
  void Notify(const ReadModelPatch& patch);
  Result<std::string> CommitRecord(const ConversationRecord& record);

  void PublishQueue(std::vector<QueuedPrompt> prompts);
  Result<void> EnqueuePrompt(const SubmitPrompt& command);
  std::optional<QueuedPrompt> TakeQueuedPrompt(PromptDelivery delivery);

  // Implemented in src/session/PromptRun.cpp: governs one admitted Prompt Run
  // asynchronously on the EventLoop (ADR-0012).
  void StartPromptRun(std::string_view user_prompt);
  void CancelActiveRun();

  Result<void> SubmitPromptRun(const SubmitPrompt& command);
  Result<void> SubmitSwitchModel(const SwitchModel& command);
  Result<void> SubmitCompact(const CompactSession& command);
  Result<void> SubmitUserBash(const RunUserBash& command);
  Result<void> Submit(const SessionCommand& command);
  [[nodiscard]] bool HasActiveWork() const noexcept;

  ReadModelSubscription Subscribe(
      std::size_t capacity, std::function<void(const ReadModelEvent&)> live);
  std::vector<ReadModelEvent> Drain(std::uint64_t id);
  bool Overflowed(std::uint64_t id) const;

  pike::EventLoop& loop;
  pike::ai::ProviderAdapter& adapter;
  pike::tools::ToolPipeline& pipeline;
  pike::ProcDriver user_bash_procs;
  // Non-null when the session was opened through SessionCoordinator::Open();
  // must be declared before `history` so the reference binds to a live
  // history and destruction order stays safe.
  std::unique_ptr<Owned> owned{};
  ConversationHistory& history;
  std::shared_ptr<ObserverGate> gate{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  Config config;
  ReadModelBase state;
  std::shared_ptr<PromptRun> active_run{};
  std::optional<pike::Error> last_run_error{};
  std::optional<pike::OpId> active_user_bash_op{};
  std::function<void()> active_user_bash_cancel{};
  std::function<void()> active_compact_cancel{};
  // Notifications awaiting emission; see Publish().
  std::deque<ReadModelPatch> outbox{};
  bool notifying{false};
  // Identity source for queued prompts (never reused within a session).
  std::uint64_t next_queued_prompt_id{1};
  std::vector<std::unique_ptr<Subscriber>> subscribers;
  std::uint64_t next_subscription_id{1};
  SessionCoordinator* this_owner{nullptr};
};

}  // namespace pike::session
