#include "pike/session/TurnEngine.hpp"

#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ContextCompiler.hpp>
#include <pike/session/ConversationHistory.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Result.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

// Model-facing text for one ToolOutcome: successes pass the normalized
// content through; failures prepend a deterministic one-line error summary.
std::string NormalizeOutcome(const pike::tools::ToolOutcome& outcome) {
  if (outcome.success) {
    return outcome.content;
  }
  std::string text = "Error[" +
                     std::string{pike::ErrorCodeName(outcome.error.code)} +
                     "]: " + outcome.error.message;
  if (!outcome.content.empty()) {
    text += '\n';
    text += outcome.content;
  }
  return text;
}

std::uint64_t CeilMs(std::chrono::steady_clock::duration duration) {
  if (duration <= std::chrono::steady_clock::duration::zero()) {
    return 0;
  }
  const auto ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  return static_cast<std::uint64_t>((ns + 999'999) / 1'000'000);
}

// Waits on the reactor for one scheduled retry, projecting the remaining
// countdown through the Recovery Observer. The timer is the only thing that
// advances the wait; no thread or sleep is involved.
//
// When the operator interrupts during the backoff, the in-flight error that
// started the wait is returned unchanged: cancellation wins over that error,
// and the caller classifies the run aborted with the error preserved as the
// outcome's detail (pi: anthropic-messages.ts:1168-1169). The layer-0
// channel keeps the real error; no synthetic kCancelled is substituted.
pike::Status WaitForRetry(pike::EventLoop& loop,
                          const RecoveryPolicy::Config& config,
                          const RecoveryEvent& scheduled,
                          const RecoveryObserver& observer,
                          const std::function<bool()>& cancellation_requested,
                          const pike::Error& in_flight) {
  const auto delay =
      std::chrono::milliseconds{static_cast<std::int64_t>(scheduled.delay_ms)};
  const auto retry_at = pike::EventLoop::Now() + delay;
  std::uint64_t last_remaining = scheduled.remaining_ms;

  while (true) {
    if (cancellation_requested && cancellation_requested()) {
      return std::unexpected(in_flight);
    }
    const auto now = pike::EventLoop::Now();
    if (now >= retry_at) {
      break;
    }
    auto step = config.countdown_tick;
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(retry_at - now);
    if (remaining < step) {
      step = remaining;
    }
    if (step < std::chrono::milliseconds{1}) {
      step = std::chrono::milliseconds{1};
    }

    const pike::OpId op = loop.CreateOp();
    const pike::OpId timer =
        loop.ScheduleTimerAfter(step, [&loop, op] { loop.Complete(op); });
    const pike::Status pumped =
        loop.RunUntil(op, retry_at + std::chrono::seconds{1});
    if (!pumped.has_value()) {
      (void)loop.CancelTimer(timer);
      return std::unexpected(pumped.error());
    }

    const auto after = pike::EventLoop::Now();
    std::uint64_t remaining_ms = 0;
    if (after < retry_at) {
      remaining_ms = CeilMs(retry_at - after);
      if (remaining_ms > last_remaining) {
        remaining_ms = last_remaining;
      }
    }
    if (remaining_ms < last_remaining) {
      last_remaining = remaining_ms;
      if (observer) {
        observer(RecoveryEvent{
            .kind = RecoveryEvent::Kind::kRetryCountdown,
            .error_code = scheduled.error_code,
            .attempt = scheduled.attempt,
            .retry_budget = scheduled.retry_budget,
            .delay_ms = scheduled.delay_ms,
            .remaining_ms = remaining_ms,
            .compactions_used = scheduled.compactions_used,
        });
      }
    }
  }

  if (observer) {
    observer(RecoveryEvent{
        .kind = RecoveryEvent::Kind::kRetryStarted,
        .error_code = scheduled.error_code,
        .attempt = scheduled.attempt,
        .retry_budget = scheduled.retry_budget,
        .delay_ms = scheduled.delay_ms,
        .remaining_ms = 0,
        .compactions_used = scheduled.compactions_used,
    });
  }
  return pike::Ok();
}

struct StreamedTurn {
  std::string text{};
  std::string reasoning{};
  std::string signature{};
  std::vector<pike::ai::AssistantBlock> blocks{};
  std::vector<pike::ai::ToolCall> tool_calls{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};

  void Reset() {
    text.clear();
    reasoning.clear();
    signature.clear();
    blocks.clear();
    tool_calls.clear();
    finish_reason = pike::ai::FinishReason::kStop;
  }

  void ApplyEvent(const pike::ai::StreamEvent& event) {
    if (const auto* delta = std::get_if<pike::ai::TextDelta>(&event)) {
      text += delta->text;
      if (blocks.empty() ||
          !std::holds_alternative<pike::ai::TextBlock>(blocks.back())) {
        blocks.emplace_back(pike::ai::TextBlock{});
      }
      std::get<pike::ai::TextBlock>(blocks.back()).text += delta->text;
    } else if (const auto* reasoning_delta =
                   std::get_if<pike::ai::ReasoningDelta>(&event)) {
      reasoning += reasoning_delta->text;
      if (blocks.empty() ||
          !std::holds_alternative<pike::ai::ThinkingBlock>(blocks.back())) {
        blocks.emplace_back(pike::ai::ThinkingBlock{});
      }
      std::get<pike::ai::ThinkingBlock>(blocks.back()).thinking +=
          reasoning_delta->text;
    } else if (const auto* sig =
                   std::get_if<pike::ai::ThinkingSignature>(&event)) {
      signature += sig->signature;
      if (blocks.empty() ||
          !std::holds_alternative<pike::ai::ThinkingBlock>(blocks.back())) {
        blocks.emplace_back(pike::ai::ThinkingBlock{});
      }
      std::get<pike::ai::ThinkingBlock>(blocks.back()).signature +=
          sig->signature;
    } else if (const auto* call = std::get_if<pike::ai::ToolCall>(&event)) {
      // The decoder emits fully reassembled calls before StreamFinished.
      tool_calls.push_back(*call);
    } else if (const auto* finished =
                   std::get_if<pike::ai::StreamFinished>(&event)) {
      finish_reason = finished->reason;
    }
  }
};

struct PromptRun {
  pike::EventLoop& loop;
  pike::ai::ProviderAdapter& adapter;
  pike::tools::ToolPipeline& pipeline;
  const TurnEngine::Config& config;
  std::vector<pike::ai::ModelMessage> transcript;
  std::vector<ConversationRecord> context_records;
  std::vector<std::string> context_ids;
  std::string user_prompt;
  TurnEngine::EventObserver observer;
  TurnEngine::RecordObserver record_observer;
  RecoveryObserver recovery_observer;

  std::vector<ConversationRecord> new_records{};
  std::vector<InjectedPrompt> injected{};
  // The opening UserPromptRecord is journaled lazily, together with the first
  // record that follows it (or at the end of a successful run). Journaling the
  // prompt by itself would make a run that aborts before the model answers
  // leave an empty, listable session behind (T09); every later record still
  // commits as soon as it is produced, so a crash mid-run never loses
  // completed work (T13). The record is captured directly rather than read
  // from `new_records.front()`: a proactive pre-run compaction can commit its
  // boundary into `new_records` before the prompt is journaled.
  ConversationRecord prompt_record{UserPromptRecord{.text = user_prompt}};
  bool prompt_pending{false};
  RecoveryPolicy recovery_policy{config.recovery};
  CompactionPlanner compaction_planner{config.compaction};
  RecoveryPolicy::State recovery_state{};
  std::uint32_t proactive_compactions_used{0};

  pike::Result<std::string> Publish(const ConversationRecord& record) {
    if (record_observer) {
      return record_observer(record);
    }
    return std::string{};
  }

  pike::Status CommitPrompt() {
    if (!prompt_pending) {
      return pike::Ok();
    }
    prompt_pending = false;
    context_records.push_back(prompt_record);
    PIKE_ASSIGN_OR_RETURN(std::string id, Publish(prompt_record));
    context_ids.push_back(std::move(id));
    return pike::Ok();
  }

  pike::Status Commit(ConversationRecord record) {
    new_records.push_back(std::move(record));
    PIKE_TRY(CommitPrompt());
    context_records.push_back(new_records.back());
    PIKE_ASSIGN_OR_RETURN(std::string id, Publish(new_records.back()));
    context_ids.push_back(std::move(id));
    return pike::Ok();
  }

  // Replaces the current model-visible prefix with one committed compaction
  // boundary while retaining the recent suffix chosen by the planner. The
  // boundary is journal-first through ConversationHistory, so a resume observes
  // exactly the smaller context the retried request used. Returns false when
  // the visible context has nothing old enough to replace.
  pike::Result<bool> CompactContext(bool force) {
    PIKE_TRY(CommitPrompt());
    std::vector<CompactionEntry> entries;
    entries.reserve(context_records.size());
    for (std::size_t i = 0; i < context_records.size(); ++i) {
      entries.push_back(CompactionEntry{
          .record_id = i < context_ids.size() ? std::string_view{context_ids[i]}
                                              : std::string_view{},
          .record = &context_records[i],
      });
    }
    PIKE_ASSIGN_OR_RETURN(
        CompactionPlan plan,
        compaction_planner.Plan(std::span<const CompactionEntry>{entries},
                                CompactionPlanOptions{.force = force}));
    if (!plan.has_candidates()) {
      return false;
    }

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
      return pike::Fail(pike::ErrorCode::kInternal,
                        "context compaction produced an empty summary");
    }

    CompactionBoundaryRecord boundary{
        .summary = std::move(summary),
        .compacted_record_count = plan.compacted_record_count,
        .first_kept_record_id = std::move(plan.first_kept_record_id),
        .kept_record_count = plan.kept_record_count,
    };
    PIKE_TRY(Commit(ConversationRecord{std::move(boundary)}));

    const ContextCompiler compiler;
    transcript = compiler.Compile("", context_records, config.model).messages;
    return true;
  }

  // Proactive threshold check against the context window. A non-empty
  // `prompt` projects a message that is not committed yet (the pre-run check)
  // without summarizing it. Unknown or disabled windows never trigger.
  pike::Status MaybeProactiveCompact(std::string_view prompt) {
    if (!compaction_planner.ProactiveEnabled()) {
      return pike::Ok();
    }
    if (proactive_compactions_used >=
        compaction_planner.config().max_proactive_compactions) {
      return pike::Ok();
    }
    pike::ai::InferenceRequest probe;
    probe.model = config.model;
    probe.system = config.system_prompt;
    probe.messages = transcript;
    if (!prompt.empty()) {
      probe.messages.push_back(pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kUser,
          .content = std::string{prompt},
      });
    }
    probe.tools = pipeline.ToolSchemas();
    if (!compaction_planner.ShouldCompact(
            compaction_planner.EstimateRequestTokens(probe))) {
      return pike::Ok();
    }
    PIKE_ASSIGN_OR_RETURN(const bool compacted, CompactContext(false));
    if (compacted) {
      ++proactive_compactions_used;
    }
    return pike::Ok();
  }

  // Injects one queued message as the next user message of the transcript and
  // as a durable UserPromptRecord, so a resume observes exactly the context
  // the model saw. The shared commit path also appends the durable id used by
  // compaction's retained-record boundary.
  pike::Status InjectQueued(const QueuedPrompt& queued,
                            std::size_t request_turn) {
    transcript.push_back(pike::ai::ModelMessage{
        .role = pike::ai::MessageRole::kUser,
        .content = queued.text,
    });
    PIKE_TRY(Commit(ConversationRecord{UserPromptRecord{.text = queued.text}}));
    injected.push_back(InjectedPrompt{
        .text = queued.text,
        .delivery = queued.delivery,
        .turn = request_turn,
    });
    return pike::Ok();
  }

  std::optional<QueuedPrompt> TakeQueued(PromptDelivery delivery) const {
    if (!config.prompt_intake) {
      return std::nullopt;
    }
    return config.prompt_intake(delivery);
  }

  pike::Result<StreamedTurn> StreamTurnWithRecovery(
      pike::ai::InferenceRequest& request) {
    StreamedTurn streamed;
    for (;;) {
      const auto stream =
          adapter.Stream(request, [&](const pike::ai::StreamEvent& event) {
            if (observer) {
              observer(event);
            }
            streamed.ApplyEvent(event);
          });
      if (stream.has_value()) {
        recovery_state.retries_used = 0;
        return streamed;
      }

      const pike::Error error = stream.error();
      const RecoveryPolicy::Decision decision =
          recovery_policy.Decide(error, recovery_state);

      if (decision.action == RecoveryPolicy::Action::kRetry) {
        ++recovery_state.retries_used;
        const std::uint64_t delay_ms =
            static_cast<std::uint64_t>(decision.delay.count());
        const RecoveryEvent scheduled{
            .kind = RecoveryEvent::Kind::kRetryScheduled,
            .error_code = error.code,
            .attempt = decision.attempt,
            .retry_budget = decision.retry_budget,
            .delay_ms = delay_ms,
            .remaining_ms = delay_ms,
            .compactions_used = recovery_state.compactions_used,
        };
        if (recovery_observer) {
          recovery_observer(scheduled);
        }
        PIKE_TRY(WaitForRetry(loop, config.recovery, scheduled,
                              recovery_observer, config.cancellation_requested,
                              error));
        streamed.Reset();
        continue;
      }

      if (decision.action == RecoveryPolicy::Action::kCompact) {
        if (!config.compaction.enabled) {
          // Automatic compaction is disabled; manual /compact still works.
          return std::unexpected(error);
        }
        ++recovery_state.compactions_used;
        if (recovery_observer) {
          recovery_observer(RecoveryEvent{
              .kind = RecoveryEvent::Kind::kCompactionStarted,
              .error_code = error.code,
              .attempt = 0,
              .retry_budget = recovery_policy.config().max_retries,
              .delay_ms = 0,
              .remaining_ms = 0,
              .compactions_used = recovery_state.compactions_used,
          });
        }
        PIKE_ASSIGN_OR_RETURN(const bool compacted,
                              CompactContext(/*force=*/true));
        if (!compacted) {
          return pike::Fail(pike::ErrorCode::kInternal,
                            "context overflow left no records to summarize");
        }
        request.messages = transcript;
        recovery_state.retries_used = 0;
        streamed.Reset();
        continue;
      }

      return std::unexpected(error);
    }
  }

  pike::Status CommitAssistantTurn(StreamedTurn& streamed) {
    pike::ai::ModelMessage assistant{
        .role = pike::ai::MessageRole::kAssistant,
        .content = streamed.text,
    };
    assistant.tool_calls.reserve(streamed.tool_calls.size());
    streamed.blocks.reserve(streamed.blocks.size() +
                            streamed.tool_calls.size());
    AssistantTurnRecord assistant_record{
        .text = streamed.text,
        .reasoning = streamed.reasoning,
        .reasoning_signature = streamed.signature,
    };
    assistant_record.tool_calls.reserve(streamed.tool_calls.size());
    for (const pike::ai::ToolCall& call : streamed.tool_calls) {
      assistant.tool_calls.push_back(pike::ai::ToolCallRef{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
      streamed.blocks.push_back(pike::ai::ToolUseBlock{
          .id = call.id,
          .name = call.name,
          .input_json = call.arguments,
      });
      assistant_record.tool_calls.push_back(ToolCallRecord{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    assistant.blocks = std::move(streamed.blocks);
    transcript.push_back(std::move(assistant));
    return Commit(std::move(assistant_record));
  }

  pike::Status ExecuteToolBatch(
      const std::vector<pike::ai::ToolCall>& tool_calls) {
    std::vector<pike::tools::ToolCallRequest> batch;
    batch.reserve(tool_calls.size());
    for (const pike::ai::ToolCall& call : tool_calls) {
      batch.push_back(pike::tools::ToolCallRequest{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    const std::vector<pike::tools::ToolOutcome> outcomes =
        pipeline.Execute(batch);
    for (std::size_t i = 0; i < outcomes.size(); ++i) {
      const pike::tools::ToolOutcome& outcome = outcomes[i];
      const std::string normalized = NormalizeOutcome(outcome);
      transcript.push_back(pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kTool,
          .content = normalized,
          .tool_use_id = outcome.tool_call_id,
          .tool_call_id = outcome.tool_call_id,
      });
      ToolExecutionRecord record{
          .tool_call_id = outcome.tool_call_id,
          .tool_name = outcome.name,
          .arguments_json =
              i < batch.size() ? batch[i].arguments : std::string{},
          .success = outcome.success,
          .content = normalized,
      };
      if (!outcome.success) {
        record.error_code =
            std::string{pike::ErrorCodeName(outcome.error.code)};
        record.error_message = outcome.error.message;
      }
      PIKE_TRY(Commit(std::move(record)));
    }
    return pike::Ok();
  }

  pike::Result<TurnResult> Execute() {
    if (context_ids.size() < context_records.size()) {
      context_ids.resize(context_records.size());
    }

    // Before a new prompt: compact the existing history when the projected
    // request (history + prompt + tools) crosses the window. The prompt itself
    // is appended afterwards so it is never part of the summarized prefix.
    if (!context_records.empty()) {
      PIKE_TRY(MaybeProactiveCompact(user_prompt));
    }

    new_records.push_back(prompt_record);
    prompt_pending = true;
    transcript.push_back(pike::ai::ModelMessage{
        .role = pike::ai::MessageRole::kUser,
        .content = user_prompt,
    });

    // True when the previous model request ended with tool work, which makes
    // the top of the next iteration a steering injection boundary.
    bool steering_boundary = false;

    for (std::size_t turn = 1;; ++turn) {
      // Interrupt boundary: an interrupt requested while a tool batch ran (or
      // from any reentrant observer) ends the run before the next model
      // request, exactly where pi's loop sees the aborted signal and stops
      // (pi agent-loop.ts:261-268). In-flight tool calls have already recorded
      // aborted results, so nothing is left dangling; the caller classifies the
      // reserved kCancelled code as the Aborted outcome.
      if (config.cancellation_requested && config.cancellation_requested()) {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          "prompt run interrupted");
      }
      if (config.max_turns.has_value() && turn > *config.max_turns) {
        return pike::Fail(pike::ErrorCode::kInternal,
                          "turn engine exceeded max_turns without the model "
                          "completing the run");
      }
      // Steering boundary: the previous assistant response and all of its tool
      // calls are complete, so one queued steering message joins the transcript
      // ahead of this model request. The run start (turn 1) is not a boundary:
      // the admitted prompt is the opening user message.
      if (steering_boundary) {
        steering_boundary = false;
        if (std::optional<QueuedPrompt> queued =
                TakeQueued(PromptDelivery::kSteer)) {
          PIKE_TRY(InjectQueued(*queued, turn));
        }
      }
      recovery_state.retries_used = 0;

      // After a tool batch (turn > 1) the next request is projected from the
      // canonical context; compact before sending it when it crosses the
      // window.
      if (turn > 1) {
        PIKE_TRY(MaybeProactiveCompact({}));
      }

      pike::ai::InferenceRequest request;
      request.model = config.model;
      request.system = config.system_prompt;
      request.messages = transcript;
      request.tools = pipeline.ToolSchemas();
      request.thinking = config.thinking;

      PIKE_ASSIGN_OR_RETURN(StreamedTurn streamed,
                            StreamTurnWithRecovery(request));
      PIKE_TRY(CommitAssistantTurn(streamed));

      if (streamed.tool_calls.empty()) {
        // Settle boundary: the model answered without tool calls, so the run
        // would finish here. Queued work takes priority over settling. Steering
        // goes first because it is injected before the next model request like
        // any other steering boundary; follow-up applies only when no tool work
        // and no steering remain. One message per boundary (one-at-a-time).
        if (std::optional<QueuedPrompt> queued =
                TakeQueued(PromptDelivery::kSteer)) {
          PIKE_TRY(InjectQueued(*queued, turn + 1));
          continue;
        }
        if (std::optional<QueuedPrompt> queued =
                TakeQueued(PromptDelivery::kFollowUp)) {
          PIKE_TRY(InjectQueued(*queued, turn + 1));
          continue;
        }
        PIKE_TRY(CommitPrompt());
        return TurnResult{
            .assistant_text = std::move(streamed.text),
            .turns = turn,
            .finish_reason = streamed.finish_reason,
            .transcript = std::move(transcript),
            .new_records = std::move(new_records),
            .injected = std::move(injected),
        };
      }

      PIKE_TRY(ExecuteToolBatch(streamed.tool_calls));

      // Next iteration starts at the steering boundary: this assistant response
      // and every tool call it requested are complete, so a queued steering
      // message is injected before the following model request.
      steering_boundary = true;
    }
  }
};

}  // namespace

TurnEngine::TurnEngine(pike::EventLoop& loop,
                       pike::ai::ProviderAdapter& adapter,
                       pike::tools::ToolPipeline& pipeline, Config config)
    : loop_(loop),
      adapter_(adapter),
      pipeline_(pipeline),
      config_(std::move(config)) {}

TurnEngine::~TurnEngine() = default;

pike::Result<TurnResult> TurnEngine::Run(std::string_view user_prompt,
                                         EventObserver observer,
                                         RecordObserver record_observer,
                                         RecoveryObserver recovery_observer) {
  return RunImpl({}, {}, {}, user_prompt, std::move(observer),
                 std::move(record_observer), std::move(recovery_observer));
}

pike::Result<TurnResult> TurnEngine::RunWithHistory(
    std::span<const ConversationRecord> history, std::string_view user_prompt,
    EventObserver observer, RecordObserver record_observer,
    RecoveryObserver recovery_observer) {
  std::vector<ConversationRecord> context_records(history.begin(),
                                                  history.end());
  std::vector<std::string> context_ids(context_records.size());
  std::vector<pike::ai::ModelMessage> transcript;
  if (!context_records.empty()) {
    const ContextCompiler compiler;
    transcript = compiler.Compile("", context_records).messages;
  }
  return RunImpl(std::move(transcript), std::move(context_records),
                 std::move(context_ids), user_prompt, std::move(observer),
                 std::move(record_observer), std::move(recovery_observer));
}

pike::Result<TurnResult> TurnEngine::RunWithHistory(
    const ConversationHistory& history, std::string_view user_prompt,
    EventObserver observer, RecordObserver record_observer,
    RecoveryObserver recovery_observer) {
  const Lineage lineage = history.LineageIds();
  std::vector<ConversationRecord> context_records;
  std::vector<std::string> context_ids;
  context_records.reserve(lineage.size());
  context_ids.reserve(lineage.size());
  for (const RecordId& id : lineage) {
    const HistoryEntry* entry = history.Find(id);
    if (entry == nullptr) {
      continue;
    }
    context_records.push_back(entry->record);
    context_ids.push_back(id);
  }
  const ContextCompiler compiler;
  std::vector<pike::ai::ModelMessage> transcript =
      compiler.Compile("", history).messages;
  return RunImpl(std::move(transcript), std::move(context_records),
                 std::move(context_ids), user_prompt, std::move(observer),
                 std::move(record_observer), std::move(recovery_observer));
}

pike::Result<TurnResult> TurnEngine::RunImpl(
    std::vector<pike::ai::ModelMessage> transcript,
    std::vector<ConversationRecord> context_records,
    std::vector<std::string> context_ids, std::string_view user_prompt,
    EventObserver observer, RecordObserver record_observer,
    RecoveryObserver recovery_observer) {
  PromptRun run{
      .loop = loop_,
      .adapter = adapter_,
      .pipeline = pipeline_,
      .config = config_,
      .transcript = std::move(transcript),
      .context_records = std::move(context_records),
      .context_ids = std::move(context_ids),
      .user_prompt = std::string{user_prompt},
      .observer = std::move(observer),
      .record_observer = std::move(record_observer),
      .recovery_observer = std::move(recovery_observer),
  };
  return run.Execute();
}

}  // namespace pike::session
