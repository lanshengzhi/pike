#include "SessionCoordinatorImpl.hpp"

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/ContextCompaction.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

// The Read Model is a frontend-facing DTO: project the history's absl-backed
// Lineage into a plain vector so ReadModel.hpp stays free of third-party
// headers and observers never depend on ConversationHistory internals.
std::vector<std::string> ProjectLineage(const Lineage& lineage) {
  return std::vector<std::string>(lineage.begin(), lineage.end());
}

std::string UserBashOutput(const pike::ProcDriver::Outcome& outcome) {
  std::string output = outcome.stdout_data;
  if (!outcome.stderr_data.empty()) {
    if (!output.empty() && output.back() != '\n') {
      output += '\n';
    }
    output += "[stderr]\n";
    output += outcome.stderr_data;
  }
  if (outcome.stdout_truncated || outcome.stderr_truncated) {
    output += "\n[output truncated]\n";
  }
  return output;
}

}  // namespace

SessionCoordinator::Impl::Impl(pike::EventLoop& loop_ref,
                               pike::ai::ProviderAdapter& adapter_ref,
                               pike::tools::ToolPipeline& pipeline_ref,
                               ConversationHistory& history_ref, Config cfg)
    : loop(loop_ref),
      adapter(adapter_ref),
      pipeline(pipeline_ref),
      user_bash_procs(loop_ref),
      history(history_ref),
      config(std::move(cfg)),
      state(BuildBase(history)) {
  AttachPipelineObservers();
  RefreshModelMetadata();
}

SessionCoordinator::Impl::Impl(pike::EventLoop& loop_ref,
                               pike::ai::ProviderAdapter& adapter_ref,
                               pike::tools::ToolPipeline& pipeline_ref,
                               std::unique_ptr<Owned> owned_in, Config cfg)
    : loop(loop_ref),
      adapter(adapter_ref),
      pipeline(pipeline_ref),
      user_bash_procs(loop_ref),
      owned(std::move(owned_in)),
      history(owned->history),
      config(std::move(cfg)),
      state(BuildBase(history)) {
  AttachPipelineObservers();
  RefreshModelMetadata();
}

void SessionCoordinator::Impl::AttachPipelineObservers() {
  gate = std::make_shared<ObserverGate>(ObserverGate{this});
  const std::shared_ptr<ObserverGate> gate_ref = gate;
  adapter.SetSessionAffinity(state.session_id);
  pipeline.SetExecutionObserver(
      [gate_ref](const pike::tools::ToolCallRequest& call,
                 pike::tools::ToolPipeline::ExecutionPhase phase) {
        Impl* self = gate_ref->owner;
        if (self == nullptr) {
          return;
        }
        if (phase == pike::tools::ToolPipeline::ExecutionPhase::kStarted) {
          self->Publish(ToolStarted{.tool = ActiveToolExecution{
                                        .tool_call_id = call.id,
                                        .tool_name = call.name,
                                        .arguments_json = call.arguments,
                                    }});
        } else {
          self->Publish(
              ToolPhaseChanged{.tool_call_id = call.id, .running = false});
        }
      });
  pipeline.SetOutputObserver(
      [gate_ref](const pike::tools::ToolOutputChunk& chunk) {
        Impl* self = gate_ref->owner;
        if (self == nullptr) {
          return;
        }
        self->Publish(ToolOutputDelta{
            .tool_call_id = chunk.tool_call_id,
            .stream = chunk.stream == pike::tools::ToolOutputStream::kStdout
                          ? ReadToolStream::kStdout
                          : ReadToolStream::kStderr,
            .text = chunk.text,
        });
      });
}

void SessionCoordinator::Impl::ApplyModelMetadata(
    const pike::ai::ModelInfo& info) {
  if (config.model.empty()) {
    config.model = info.id;
  }
  config.compaction.context_window_tokens =
      info.context_window > 0 ? static_cast<std::size_t>(info.context_window)
                              : 0;
}

void SessionCoordinator::Impl::RefreshModelMetadata() {
  const std::optional<pike::ai::ModelInfo> info =
      adapter.ResolveModel(config.model);
  if (info.has_value()) {
    ApplyModelMetadata(*info);
  }
}

ReadModelBase SessionCoordinator::Impl::BuildBase(
    const ConversationHistory& history) {
  ReadModelBase base;
  base.session_id = std::string{history.session_id()};
  base.active_cursor = std::string{history.active_cursor()};
  base.lineage = ProjectLineage(history.LineageIds());
  base.records.reserve(history.entries().size());
  for (const HistoryEntry& entry : history.entries()) {
    base.records.push_back(ReadRecord{
        .id = entry.id,
        .parent_id = entry.parent_id,
        .record = entry.record,
    });
  }
  return base;
}

void SessionCoordinator::Impl::Publish(ReadModelPatchPayload payload) {
  // State transitions are applied synchronously in call order, so a live
  // observer that Submits reentrantly (the way a frontend queues a steering
  // message from inside a running turn) always reads an up-to-date Base.
  // Only the notifications are buffered, and the outermost frame emits them
  // so every subscriber observes one strictly increasing revision sequence.
  ReadModelPatch patch{.revision = state.revision + 1,
                       .payload = std::move(payload)};
  ApplyReadModelPatchInPlace(state, patch);
  outbox.push_back(std::move(patch));
  if (notifying) {
    return;
  }
  notifying = true;
  // Deque pop: a live observer's reentrant Publish must not invalidate the
  // patch being delivered.
  while (!outbox.empty()) {
    ReadModelPatch next = std::move(outbox.front());
    outbox.pop_front();
    Notify(next);
  }
  notifying = false;
}

void SessionCoordinator::Impl::Notify(const ReadModelPatch& patch) {
  // The subscriber set may change reentrantly. Revision filtering, rather
  // than a snapshot of its size, prevents a new subscriber from receiving a
  // patch already included in its initial Base (or an older queued patch).
  for (std::size_t i = 0; i < subscribers.size(); ++i) {
    // The pointee stays stable if a live callback appends a subscriber and
    // reallocates the unique_ptr vector; re-read the vector on each index.
    Subscriber* subscriber = subscribers[i].get();
    if (patch.revision <= subscriber->notified_revision) {
      continue;
    }
    subscriber->notified_revision = patch.revision;
    if (subscriber->live) {
      subscriber->live(ReadModelEvent{patch});
    }
    if (subscriber->overflowed) {
      continue;
    }
    if (subscriber->pending.size() >= subscriber->capacity) {
      subscriber->pending.clear();
      subscriber->overflowed = true;
      continue;
    }
    subscriber->pending.push_back(ReadModelEvent{patch});
  }
}

Result<std::string> SessionCoordinator::Impl::CommitRecord(
    const ConversationRecord& record) {
  PIKE_ASSIGN_OR_RETURN(const std::string id, history.Append(record));
  const HistoryEntry& entry = history.entries()[history.entries().size() - 1];
  if (const auto* tool = std::get_if<ToolExecutionRecord>(&entry.record)) {
    Publish(ToolCompleted{
        .tool_call_id = tool->tool_call_id,
        .record_id = entry.id,
        .parent_id = entry.parent_id,
        .record = entry.record,
    });
  } else {
    Publish(RecordAppended{
        .record_id = entry.id,
        .parent_id = entry.parent_id,
        .record = entry.record,
    });
  }
  return id;
}

void SessionCoordinator::Impl::PublishQueue(std::vector<QueuedPrompt> prompts) {
  Publish(QueuedPromptsChanged{.prompts = std::move(prompts)});
}

Result<void> SessionCoordinator::Impl::EnqueuePrompt(
    const SubmitPrompt& command) {
  if (state.queued_prompts.size() >= config.max_queued_prompts) {
    return Fail(ErrorCode::kInvalidArgument, "prompt queue is full");
  }
  std::vector<QueuedPrompt> queued = state.queued_prompts;
  queued.push_back(QueuedPrompt{
      .id = next_queued_prompt_id++,
      .delivery = command.delivery,
      .text = command.prompt,
  });
  PublishQueue(std::move(queued));
  return Ok();
}

std::optional<QueuedPrompt> SessionCoordinator::Impl::TakeQueuedPrompt(
    PromptDelivery delivery) {
  std::vector<QueuedPrompt> queued = state.queued_prompts;
  for (auto it = queued.begin(); it != queued.end(); ++it) {
    if (it->delivery != delivery) {
      continue;
    }
    QueuedPrompt taken = *it;
    queued.erase(it);
    PublishQueue(std::move(queued));
    return taken;
  }
  return std::nullopt;
}

Result<void> SessionCoordinator::Impl::SubmitPromptRun(
    const SubmitPrompt& command) {
  if (state.status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (state.status == SessionStatus::kRunning) {
    return EnqueuePrompt(command);
  }
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = command.prompt});
  StartPromptRun(command.prompt);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchModel(
    const SwitchModel& command) {
  if (state.status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (state.status == SessionStatus::kRunning) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot switch models during a prompt run");
  }
  // Resolve both sides before mutating adapter or session state. A managed
  // adapter must describe the target model; plain adapters return nullopt
  // for both and keep their pass-through behavior. A failed metadata
  // refresh is therefore atomic: the old model, route, and compaction
  // budget remain in effect.
  const std::optional<pike::ai::ModelInfo> previous_info =
      adapter.ResolveModel(config.model);
  const std::optional<pike::ai::ModelInfo> selected_info =
      adapter.ResolveModel(command.model);
  if (previous_info.has_value() && !selected_info.has_value()) {
    return Fail(ErrorCode::kNotFound,
                "model '" + command.model +
                    "' has no resolvable metadata on the active adapter");
  }
  PIKE_TRY(adapter.SelectModel(command.model));
  config.model = command.model;
  if (selected_info.has_value()) {
    ApplyModelMetadata(*selected_info);
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitCompact(
    const CompactSession& command) {
  if (state.status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (state.status == SessionStatus::kRunning || active_compact_cancel) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot compact during a prompt run");
  }

  const ContextCompaction compaction{config.compaction};
  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  auto done = std::make_shared<bool>(false);
  const std::shared_ptr<bool> alive_ref = alive;

  CompactionOp op = compaction.StartCompact(
      history, adapter,
      [this, alive_ref, sync_result,
       done](Result<std::optional<CompactionBoundaryRecord>> record) {
        if (!*alive_ref || *done) {
          return;
        }
        *done = true;
        active_compact_cancel = {};
        if (!record.has_value()) {
          *sync_result = std::unexpected(std::move(record.error()));
          return;
        }
        if (!record->has_value()) {
          *sync_result = Fail(ErrorCode::kInvalidArgument,
                              "nothing to compact: the active context already "
                              "fits the keep-recent budget");
          return;
        }
        auto committed = CommitRecord(ConversationRecord{std::move(**record)});
        if (!committed.has_value()) {
          *sync_result = std::unexpected(std::move(committed.error()));
          return;
        }
        *sync_result = Ok();
      },
      CompactionRequest{
          .model = config.model,
          .custom_instructions = command.instructions,
          .force = false,
          .summarizer = config.summarizer,
      });

  if (*done) {
    return sync_result->has_value() ? std::move(**sync_result) : Ok();
  }
  active_compact_cancel = std::move(op.cancel);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitUserBash(
    const RunUserBash& command) {
  if (state.status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (state.status == SessionStatus::kRunning) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot run user bash while a prompt run is active");
  }
  if (active_user_bash_op.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "a user bash command is already running");
  }
  if (command.command.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "user bash command must not be empty");
  }
  const auto timeout = command.timeout_ms.has_value()
                           ? std::chrono::milliseconds{*command.timeout_ms}
                           : config.user_bash_timeout;
  pike::ProcDriver::SpawnConfig spawn{
      .deadline = pike::EventLoop::Now() + timeout,
  };
  if (!config.user_bash_working_directory.empty()) {
    spawn.working_directory = config.user_bash_working_directory;
  }
  const std::shared_ptr<bool> alive_ref = alive;
  auto done = std::make_shared<bool>(false);
  std::string cmd_copy = command.command;
  auto spawned = user_bash_procs.Spawn(
      {"/bin/sh", "-c", command.command}, std::move(spawn), {},
      [this, alive_ref, done, cmd = cmd_copy](
          pike::OpId op, const pike::ProcDriver::Outcome& outcome) {
        if (!*alive_ref || *done) {
          return;
        }
        *done = true;
        if (active_user_bash_op.has_value() && *active_user_bash_op == op) {
          active_user_bash_op.reset();
          active_user_bash_cancel = {};
        }
        std::string output = UserBashOutput(outcome);
        if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
          if (!output.empty() && output.back() != '\n') {
            output += '\n';
          }
          output += "Operation aborted";
        }
        UserBashRecord record{
            .command = cmd,
            .output = std::move(output),
            .exit_code = outcome.reason == pike::ProcDriver::ExitReason::kExited
                             ? outcome.exit_code
                             : -1,
            .success =
                outcome.reason == pike::ProcDriver::ExitReason::kExited &&
                outcome.exit_code == 0,
        };
        (void)CommitRecord(ConversationRecord{std::move(record)});
      });
  if (!spawned.has_value()) {
    return std::unexpected(spawned.error());
  }
  const pike::OpId op = *spawned;
  active_user_bash_op = op;
  active_user_bash_cancel = [this, alive_ref, done, op,
                             cmd = std::move(cmd_copy)]() {
    if (!*alive_ref || *done) {
      return;
    }
    *done = true;
    if (active_user_bash_op.has_value() && *active_user_bash_op == op) {
      active_user_bash_op.reset();
    }
    (void)user_bash_procs.Cancel(op);
    UserBashRecord record{
        .command = cmd,
        .output = "Operation aborted",
        .exit_code = -1,
        .success = false,
    };
    (void)CommitRecord(ConversationRecord{std::move(record)});
  };
  return Ok();
}

bool SessionCoordinator::Impl::HasActiveWork() const noexcept {
  return state.status == SessionStatus::kRunning ||
         active_user_bash_op.has_value() ||
         static_cast<bool>(active_compact_cancel);
}

Result<void> SessionCoordinator::Impl::Submit(const SessionCommand& command) {
  return std::visit(
      [this](const auto& value) -> Result<void> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, SubmitPrompt>) {
          return SubmitPromptRun(value);
        } else if constexpr (std::is_same_v<T, InterruptRun>) {
          if (active_user_bash_cancel) {
            auto cancel_fn = std::move(active_user_bash_cancel);
            active_user_bash_cancel = {};
            cancel_fn();
          } else if (active_user_bash_op.has_value()) {
            const pike::OpId op = *active_user_bash_op;
            active_user_bash_op.reset();
            (void)user_bash_procs.Cancel(op);
          }
          if (active_compact_cancel) {
            auto cancel_fn = std::move(active_compact_cancel);
            active_compact_cancel = {};
            cancel_fn();
          }
          if (state.status != SessionStatus::kRunning) {
            return Ok();
          }
          Publish(InterruptRequested{});
          CancelActiveRun();
          (void)adapter.CancelActive();
          (void)pipeline.CancelActive();
          return Ok();
        } else if constexpr (std::is_same_v<T, SwitchBranch>) {
          if (state.status == SessionStatus::kRunning) {
            return Fail(ErrorCode::kInvalidArgument,
                        "cannot switch branches during a prompt run");
          }
          if (state.status == SessionStatus::kClosed) {
            return Fail(ErrorCode::kInvalidArgument, "session is closed");
          }
          PIKE_TRY(history.Fork(value.record_id));
          Publish(BranchSwitched{
              .active_cursor = std::string{history.active_cursor()},
              .lineage = ProjectLineage(history.LineageIds()),
          });
          return Ok();
        } else if constexpr (std::is_same_v<T, RunUserBash>) {
          return SubmitUserBash(value);
        } else if constexpr (std::is_same_v<T, SwitchModel>) {
          return SubmitSwitchModel(value);
        } else if constexpr (std::is_same_v<T, CompactSession>) {
          return SubmitCompact(value);
        } else if constexpr (std::is_same_v<T, ClearQueuedPrompts>) {
          if (state.queued_prompts.empty()) {
            return Ok();
          }
          PublishQueue({});
          return Ok();
        } else if constexpr (std::is_same_v<T, AppendBranchSummary>) {
          if (state.status == SessionStatus::kClosed) {
            return Fail(ErrorCode::kInvalidArgument, "session is closed");
          }
          if (state.status == SessionStatus::kRunning) {
            return Fail(ErrorCode::kInvalidArgument,
                        "cannot summarize a branch during a prompt run");
          }
          BranchSummaryRecord record{
              .summary = value.summary,
              .source_branch_id = value.source_branch_id.empty()
                                      ? std::string{history.session_id()}
                                      : value.source_branch_id,
              .source_record_id = value.source_record_id.empty()
                                      ? std::string{history.active_cursor()}
                                      : value.source_record_id,
          };
          PIKE_TRY(CommitRecord(ConversationRecord{std::move(record)}));
          return Ok();
        } else if constexpr (std::is_same_v<T, CloseSession>) {
          if (state.status == SessionStatus::kRunning) {
            return Fail(ErrorCode::kInvalidArgument,
                        "cannot close a session during a prompt run");
          }
          Publish(SessionClosed{});
          return Ok();
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled session command variant");
        }
      },
      command);
}

ReadModelSubscription SessionCoordinator::Impl::Subscribe(
    std::size_t capacity, std::function<void(const ReadModelEvent&)> live) {
  auto subscriber = std::make_unique<Subscriber>();
  subscriber->id = next_subscription_id++;
  subscriber->capacity =
      capacity == 0 ? config.subscription_capacity : capacity;
  if (subscriber->capacity == 0) {
    subscriber->capacity = 1;
  }
  subscriber->live = std::move(live);
  subscriber->notified_revision = state.revision;
  const ReadModelEvent initial = ReadModelEvent{state};
  const std::uint64_t id = subscriber->id;
  // Register the subscriber (with its Base already queued for Drain) BEFORE
  // delivering the initial Base: a live observer may publish reentrantly, and
  // those patches must still reach this subscription. Registering after the
  // callback would drop every revision the observer produced from its first
  // Base, so its stream would gap and ApplyReadModelPatches would reject it.
  subscribers.push_back(std::move(subscriber));
  Subscriber& registered = *subscribers.back();
  registered.pending.push_back(initial);
  if (registered.live) {
    registered.live(initial);
  }
  return ReadModelSubscription{this_owner, id};
}

std::vector<ReadModelEvent> SessionCoordinator::Impl::Drain(std::uint64_t id) {
  for (std::size_t i = 0; i < subscribers.size(); ++i) {
    Subscriber& subscriber = *subscribers[i];
    if (subscriber.id != id) {
      continue;
    }
    if (subscriber.overflowed) {
      subscriber.overflowed = false;
      subscriber.pending.clear();
      subscriber.notified_revision = state.revision;
      return {ReadModelEvent{state}};
    }
    std::vector<ReadModelEvent> drained = std::move(subscriber.pending);
    subscriber.pending.clear();
    return drained;
  }
  return {};
}

bool SessionCoordinator::Impl::Overflowed(std::uint64_t id) const {
  for (const auto& subscriber : subscribers) {
    if (subscriber->id == id) {
      return subscriber->overflowed;
    }
  }
  return false;
}

SessionCoordinator::SessionCoordinator(pike::EventLoop& loop,
                                       pike::ai::ProviderAdapter& adapter,
                                       pike::tools::ToolPipeline& pipeline,
                                       ConversationHistory& history,
                                       Config config)
    : impl_(std::make_unique<Impl>(loop, adapter, pipeline, history,
                                   std::move(config))) {
  impl_->this_owner = this;
}

SessionCoordinator::SessionCoordinator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {
  impl_->this_owner = this;
}

Result<std::unique_ptr<SessionCoordinator>> SessionCoordinator::Open(
    pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
    pike::tools::ToolPipeline& pipeline, Config config, SessionOpenSpec spec) {
  std::string db_path = spec.journal_path;
  if (db_path.empty()) {
    PIKE_ASSIGN_OR_RETURN(db_path, DefaultSessionDatabasePath());
  }
  PIKE_ASSIGN_OR_RETURN(JournalWriter journal, JournalWriter::Open(db_path));

  // Stable heap address for the journal BEFORE the history binds to it:
  // ConversationHistory keeps a raw JournalWriter*, so the journal's final
  // address must be fixed first and the history created/loaded against it.
  auto owned =
      std::make_unique<Impl::Owned>(Impl::Owned{.journal = std::move(journal)});

  ConversationHistory history{""};
  if (spec.resume_session_id.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        history, ConversationHistory::Create(owned->journal, spec.title));
  } else {
    PIKE_ASSIGN_OR_RETURN(history, ConversationHistory::Load(
                                       owned->journal, spec.resume_session_id));
    // Fork before the first Base snapshot: the resumed session observes the
    // forked cursor exactly as if SwitchBranch had been its first command.
    if (!spec.fork_record_id.empty()) {
      PIKE_TRY(history.Fork(spec.fork_record_id));
    }
  }
  owned->history = std::move(history);

  auto impl = std::make_unique<Impl>(loop, adapter, pipeline, std::move(owned),
                                     std::move(config));
  return std::unique_ptr<SessionCoordinator>{
      new SessionCoordinator(std::move(impl))};
}

SessionCoordinator::~SessionCoordinator() {
  *impl_->alive = false;
  impl_->CancelActiveRun();
  if (impl_->active_compact_cancel) {
    auto cancel_fn = std::move(impl_->active_compact_cancel);
    impl_->active_compact_cancel = {};
    cancel_fn();
  }
  (void)impl_->user_bash_procs.CancelAll();
  // The pipeline may outlive the coordinator: the installed callbacks
  // capture the observer gate, so nulling it turns them into no-ops instead
  // of dangling calls (and never disturbs a successor coordinator that
  // already attached its own observers to the single observer slot).
  impl_->gate->owner = nullptr;
}

Result<void> SessionCoordinator::Submit(const SessionCommand& command) {
  return impl_->Submit(command);
}

bool SessionCoordinator::HasActiveWork() const noexcept {
  return impl_->HasActiveWork();
}

std::optional<pike::Error> SessionCoordinator::LastRunError() const {
  return impl_->last_run_error;
}

ReadModelBase SessionCoordinator::Snapshot() const { return impl_->state; }

std::optional<pike::ai::ModelInfo> SessionCoordinator::CurrentModelInfo()
    const {
  return impl_->adapter.ResolveModel(impl_->config.model);
}

ReadModelSubscription SessionCoordinator::Subscribe(
    std::size_t queue_capacity,
    std::function<void(const ReadModelEvent&)> live) {
  return impl_->Subscribe(queue_capacity, std::move(live));
}

std::vector<ReadModelEvent> ReadModelSubscription::Drain() {
  if (owner_ == nullptr) {
    return {};
  }
  return owner_->impl_->Drain(id_);
}

bool ReadModelSubscription::overflowed() const {
  if (owner_ == nullptr) {
    return false;
  }
  return owner_->impl_->Overflowed(id_);
}

}  // namespace pike::session
