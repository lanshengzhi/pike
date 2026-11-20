#include "pike/session/SessionCoordinator.hpp"

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/TurnEngine.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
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
  // through SessionCoordinator::Open(). The borrowing constructor below
  // leaves this empty.
  struct Owned {
    JournalWriter journal;
    ConversationHistory history{};
  };

  Impl(pike::EventLoop& loop_ref, pike::ai::ProviderAdapter& adapter_ref,
       pike::tools::ToolPipeline& pipeline_ref,
       ConversationHistory& history_ref, Config cfg)
      : loop(loop_ref),
        adapter(adapter_ref),
        pipeline(pipeline_ref),
        history(history_ref),
        config(std::move(cfg)),
        state(BuildBase(history)) {
    AttachPipelineObservers();
    RefreshModelMetadata();
  }

  Impl(pike::EventLoop& loop_ref, pike::ai::ProviderAdapter& adapter_ref,
       pike::tools::ToolPipeline& pipeline_ref, std::unique_ptr<Owned> owned_in,
       Config cfg)
      : loop(loop_ref),
        adapter(adapter_ref),
        pipeline(pipeline_ref),
        owned(std::move(owned_in)),
        history(owned->history),
        config(std::move(cfg)),
        state(BuildBase(history)) {
    AttachPipelineObservers();
    RefreshModelMetadata();
  }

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

  void AttachPipelineObservers() {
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

  // Applies one resolved model's metadata to the session's compaction
  // budget. A zero window is meaningful: proactive compaction is disabled
  // until a model with a known window is selected.
  void ApplyModelMetadata(const pike::ai::ModelInfo& info) {
    if (config.model.empty()) {
      config.model = info.id;
    }
    config.compaction.context_window_tokens =
        info.context_window > 0 ? static_cast<std::size_t>(info.context_window)
                                : 0;
  }

  // Refreshes the metadata that session compaction can read. Adapters that
  // do not manage models return nullopt, leaving caller-provided defaults.
  void RefreshModelMetadata() {
    const std::optional<pike::ai::ModelInfo> info =
        adapter.ResolveModel(config.model);
    if (info.has_value()) {
      ApplyModelMetadata(*info);
    }
  }

  static ReadModelBase BuildBase(const ConversationHistory& history) {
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

  void Publish(ReadModelPatchPayload payload) {
    // State transitions are applied synchronously in call order, so a live
    // observer that Submits reentrantly (the way a frontend queues a steering
    // message from inside a running turn) always reads an up-to-date Base.
    // Only the notifications are buffered, and the outermost frame emits them
    // so every subscriber observes one strictly increasing revision sequence.
    ReadModelPatch patch{.revision = state.revision + 1,
                         .payload = std::move(payload)};
    state = ApplyReadModelPatch(state, patch);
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

  void Notify(const ReadModelPatch& patch) {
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

  // Projects structured recovery progress from the Turn Engine into the one
  // Read Model stream. The retry timer's countdown is a first-class patch so
  // a late joiner sees the remaining wait in its Base snapshot.
  void PublishRecovery(const RecoveryEvent& event) {
    switch (event.kind) {
      case RecoveryEvent::Kind::kRetryScheduled:
        Publish(RecoveryRetryScheduled{
            .attempt = event.attempt,
            .budget = event.retry_budget,
            .delay_ms = event.delay_ms,
            .remaining_ms = event.remaining_ms,
            .error_code = std::string{ErrorCodeName(event.error_code)},
        });
        break;
      case RecoveryEvent::Kind::kRetryCountdown:
        Publish(RecoveryRetryCountdown{
            .attempt = event.attempt,
            .remaining_ms = event.remaining_ms,
        });
        break;
      case RecoveryEvent::Kind::kRetryStarted:
        Publish(RecoveryRetryStarted{.attempt = event.attempt});
        break;
      case RecoveryEvent::Kind::kCompactionStarted:
        Publish(CompactionStarted{
            .error_code = std::string{ErrorCodeName(event.error_code)},
            .compaction_attempt = event.compactions_used,
        });
        break;
    }
  }

  // Commits one produced Conversation Record through the journal-first
  // history, then projects the commit. `ToolExecutionRecord`s use the
  // ToolCompleted transition so live ActiveToolExecution state clears in the
  // same patch that makes the result durable. Returns the durable record id so
  // the Turn Engine can keep compaction boundaries identity-stable.
  Result<std::string> CommitRecord(const ConversationRecord& record) {
    const std::string parent_id{history.active_cursor()};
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

  // Publishes the authoritative queued-message set. The queue lives in the
  // Read Model projection itself, so there is exactly one source of truth.
  void PublishQueue(std::vector<QueuedPrompt> prompts) {
    Publish(QueuedPromptsChanged{.prompts = std::move(prompts)});
  }

  // Queues one submitted message behind the active run, preserving submission
  // order within its delivery class.
  Result<void> EnqueuePrompt(const SubmitPrompt& command) {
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

  // Turn Engine injection boundary: hands it the oldest queued message of one
  // delivery class and publishes the shrunken queue in the same patch. Nullopt
  // means "nothing of that class is pending".
  std::optional<QueuedPrompt> TakeQueuedPrompt(PromptDelivery delivery) {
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

  Result<void> SubmitPromptRun(const SubmitPrompt& command) {
    if (state.status == SessionStatus::kClosed) {
      return Fail(ErrorCode::kInvalidArgument, "session is closed");
    }
    if (state.status == SessionStatus::kRunning) {
      return EnqueuePrompt(command);
    }
    Publish(PromptAdmitted{.prompt = command.prompt});

    TurnEngine engine{
        loop,
        adapter,
        pipeline,
        {.system_prompt = config.system_prompt,
         .model = config.model,
         .max_turns = config.max_turns,
         .thinking = config.thinking,
         .recovery = config.recovery,
         .compaction = config.compaction,
         .summarizer = config.summarizer,
         .cancellation_requested =
             [this]() { return state.interrupt_requested; },
         .prompt_intake =
             [this](PromptDelivery delivery) {
               return TakeQueuedPrompt(delivery);
             }},
    };
    // Conversation Records this run committed. The terminal RunOutcomeRecord
    // mirrors the run's outcome into the journal only when the run committed
    // at least one record: a run that ends before its first commit still
    // journals nothing, preserving the no-empty-session discipline (T09);
    // with records committed, the mirror lands after them, so aborted and
    // failed runs are distinguishable in the record shape (ADR-0007).
    std::size_t committed_records = 0;
    const auto result = engine.RunWithHistory(
        history, command.prompt,
        [this](const pike::ai::StreamEvent& event) {
          if (const auto* text = std::get_if<pike::ai::TextDelta>(&event)) {
            Publish(AssistantTextDelta{.text = text->text});
          } else if (const auto* reasoning =
                         std::get_if<pike::ai::ReasoningDelta>(&event)) {
            Publish(AssistantReasoningDelta{.text = reasoning->text});
          }
        },
        [this, &committed_records](const ConversationRecord& record) {
          ++committed_records;
          return CommitRecord(record);
        },
        [this](const RecoveryEvent& event) { PublishRecovery(event); });

    // Three-valued terminal outcome (ADR-0007): a successful run completed;
    // a failed run ended aborted when the operator interrupted it (the
    // reserved layer-0 kCancelled code included) with any in-flight real
    // error preserved as the detail, and error otherwise.
    RunFinished finished{};
    if (result.has_value()) {
      finished.outcome = RunOutcome::kCompleted;
      finished.finish_reason = result->finish_reason;
    } else {
      const pike::Error& error = result.error();
      finished.outcome = ClassifyRunOutcome(error, state.interrupt_requested);
      finished.error_code = std::string{ErrorCodeName(error.code)};
      finished.error_message = error.message;
    }

    // Journal-first mirror of the outcome, committed before the RunFinished
    // patch like every durable fact. A mirror-commit failure after a
    // completed run fails the run (the durable record would misreport it);
    // after a failed or aborted run the already-decided outcome stands and
    // the run's terminal error is returned.
    if (committed_records > 0) {
      const auto mirrored = CommitRecord(ConversationRecord{RunOutcomeRecord{
          .outcome = std::string{RunOutcomeName(finished.outcome)},
          .finish_reason =
              std::string{FinishReasonName(finished.finish_reason)},
          .error_code = finished.error_code,
          .error_message = finished.error_message,
      }});
      if (!mirrored.has_value() && result.has_value()) {
        Publish(RunFinished{
            .outcome = RunOutcome::kError,
            .error_code = std::string{ErrorCodeName(mirrored.error().code)},
            .error_message = mirrored.error().message,
        });
        return std::unexpected(mirrored.error());
      }
    }

    Publish(finished);
    if (!result.has_value()) {
      return std::unexpected(result.error());
    }
    return Ok();
  }

  Result<void> SubmitSwitchModel(const SwitchModel& command) {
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

  Result<void> SubmitCompact(const CompactSession& command) {
    if (state.status == SessionStatus::kClosed) {
      return Fail(ErrorCode::kInvalidArgument, "session is closed");
    }
    if (state.status == SessionStatus::kRunning) {
      return Fail(ErrorCode::kInvalidArgument,
                  "cannot compact during a prompt run");
    }

    const Lineage lineage = history.LineageIds();
    std::vector<CompactionEntry> entries;
    entries.reserve(lineage.size());
    for (const RecordId& id : lineage) {
      const HistoryEntry* entry = history.Find(id);
      if (entry == nullptr) {
        continue;
      }
      entries.push_back(CompactionEntry{
          .record_id = entry->id,
          .record = &entry->record,
      });
    }
    const CompactionPlanner planner{config.compaction};
    PIKE_ASSIGN_OR_RETURN(
        CompactionPlan plan,
        planner.Plan(std::span<const CompactionEntry>{entries}));
    if (!plan.has_candidates()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "nothing to compact: the active context already fits the "
                  "keep-recent budget");
    }

    // `/compact [instructions]` focuses the summary; the same Provider
    // summarizer used by overflow recovery produces it.
    plan.custom_instructions = command.instructions;
    std::string summary;
    if (config.summarizer) {
      PIKE_ASSIGN_OR_RETURN(summary, config.summarizer(plan));
    } else {
      PIKE_ASSIGN_OR_RETURN(summary,
                            SummarizeWithProvider(adapter, plan, config.model));
    }
    if (summary.empty()) {
      summary = plan.fallback_summary;
    }
    summary = TruncateUtf8(summary, config.compaction.max_summary_bytes);
    if (summary.empty()) {
      return Fail(ErrorCode::kInternal,
                  "context compaction produced an empty summary");
    }

    CompactionBoundaryRecord record{
        .summary = std::move(summary),
        .compacted_record_count = plan.compacted_record_count,
        .first_kept_record_id = std::move(plan.first_kept_record_id),
        .kept_record_count = plan.kept_record_count,
    };
    PIKE_ASSIGN_OR_RETURN(std::string id,
                          CommitRecord(ConversationRecord{std::move(record)}));
    (void)id;
    return Ok();
  }

  Result<void> SubmitUserBash(const RunUserBash& command) {
    if (state.status == SessionStatus::kClosed) {
      return Fail(ErrorCode::kInvalidArgument, "session is closed");
    }
    if (state.status == SessionStatus::kRunning) {
      return Fail(ErrorCode::kInvalidArgument,
                  "cannot run user bash while a prompt run is active");
    }
    if (command.command.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "user bash command must not be empty");
    }
    const auto timeout = command.timeout_ms.has_value()
                             ? std::chrono::milliseconds{*command.timeout_ms}
                             : config.user_bash_timeout;
    pike::ProcDriver procs{loop};
    pike::ProcDriver::Outcome outcome{};
    pike::ProcDriver::SpawnConfig spawn{
        .deadline = pike::EventLoop::Now() + timeout,
    };
    if (!config.user_bash_working_directory.empty()) {
      spawn.working_directory = config.user_bash_working_directory;
    }
    auto spawned = procs.Spawn(
        {"/bin/sh", "-c", command.command}, std::move(spawn), {},
        [&outcome](pike::OpId, const pike::ProcDriver::Outcome& final) {
          outcome = final;
        });
    if (!spawned.has_value()) {
      return std::unexpected(spawned.error());
    }
    auto pump = loop.RunUntil(
        *spawned, pike::EventLoop::Now() + timeout + std::chrono::seconds{30});
    if (!pump.has_value()) {
      return std::unexpected(pump.error());
    }
    UserBashRecord record{
        .command = command.command,
        .output = UserBashOutput(outcome),
        .exit_code = outcome.reason == pike::ProcDriver::ExitReason::kExited
                         ? outcome.exit_code
                         : -1,
        .success = outcome.reason == pike::ProcDriver::ExitReason::kExited &&
                   outcome.exit_code == 0,
    };
    PIKE_ASSIGN_OR_RETURN(std::string id,
                          CommitRecord(ConversationRecord{std::move(record)}));
    (void)id;
    return Ok();
  }

  Result<void> Submit(const SessionCommand& command) {
    return std::visit(
        [this](const auto& value) -> Result<void> {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<T, SubmitPrompt>) {
            return SubmitPromptRun(value);
          } else if constexpr (std::is_same_v<T, InterruptRun>) {
            if (state.status != SessionStatus::kRunning) {
              return Ok();
            }
            Publish(InterruptRequested{});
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

  ReadModelSubscription Subscribe(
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

  std::vector<ReadModelEvent> Drain(std::uint64_t id) {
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

  bool Overflowed(std::uint64_t id) const {
    for (const auto& subscriber : subscribers) {
      if (subscriber->id == id) {
        return subscriber->overflowed;
      }
    }
    return false;
  }

  pike::EventLoop& loop;
  pike::ai::ProviderAdapter& adapter;
  pike::tools::ToolPipeline& pipeline;
  // Non-null when the session was opened through SessionCoordinator::Open();
  // must be declared before `history` so the reference binds to a live
  // history and destruction order stays safe.
  std::unique_ptr<Owned> owned{};
  ConversationHistory& history;
  std::shared_ptr<ObserverGate> gate{};
  Config config;
  ReadModelBase state;
  // Notifications awaiting emission; see Publish().
  std::deque<ReadModelPatch> outbox{};
  bool notifying{false};
  // Identity source for queued prompts (never reused within a session).
  std::uint64_t next_queued_prompt_id{1};
  std::vector<std::unique_ptr<Subscriber>> subscribers;
  std::uint64_t next_subscription_id{1};
  SessionCoordinator* this_owner{nullptr};
};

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
  // The pipeline may outlive the coordinator: the installed callbacks
  // capture the observer gate, so nulling it turns them into no-ops instead
  // of dangling calls (and never disturbs a successor coordinator that
  // already attached its own observers to the single observer slot).
  impl_->gate->owner = nullptr;
}

Result<void> SessionCoordinator::Submit(const SessionCommand& command) {
  return impl_->Submit(command);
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
