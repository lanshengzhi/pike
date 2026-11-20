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

// Tracked complexity outlier; ratchet down when splitting RunImpl.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
pike::Result<TurnResult> TurnEngine::RunImpl(
    std::vector<pike::ai::ModelMessage> transcript,
    std::vector<ConversationRecord> context_records,
    std::vector<std::string> context_ids, std::string_view user_prompt,
    EventObserver observer, RecordObserver record_observer,
    RecoveryObserver recovery_observer) {
  if (context_ids.size() < context_records.size()) {
    context_ids.resize(context_records.size());
  }

  std::vector<ConversationRecord> new_records;
  // The opening UserPromptRecord is journaled lazily, together with the first
  // record that follows it (or at the end of a successful run). Journaling the
  // prompt by itself would make a run that aborts before the model answers
  // leave an empty, listable session behind (T09); every later record still
  // commits as soon as it is produced, so a crash mid-run never loses
  // completed work (T13). The record is captured directly rather than read
  // from `new_records.front()`: a proactive pre-run compaction can commit its
  // boundary into `new_records` before the prompt is journaled.
  const ConversationRecord prompt_record{
      UserPromptRecord{.text = std::string{user_prompt}}};
  bool prompt_pending = false;

  const auto publish =
      [&record_observer](
          const ConversationRecord& record) -> pike::Result<std::string> {
    if (record_observer) {
      return record_observer(record);
    }
    return std::string{};
  };
  const auto commit_prompt = [&prompt_record, &context_records, &context_ids,
                              &prompt_pending, &publish]() -> pike::Status {
    if (!prompt_pending) {
      return pike::Ok();
    }
    prompt_pending = false;
    context_records.push_back(prompt_record);
    PIKE_ASSIGN_OR_RETURN(std::string id, publish(prompt_record));
    context_ids.push_back(std::move(id));
    return pike::Ok();
  };
  const auto commit = [&new_records, &context_records, &context_ids,
                       &commit_prompt,
                       &publish](ConversationRecord record) -> pike::Status {
    new_records.push_back(std::move(record));
    PIKE_TRY(commit_prompt());
    context_records.push_back(new_records.back());
    PIKE_ASSIGN_OR_RETURN(std::string id, publish(new_records.back()));
    context_ids.push_back(std::move(id));
    return pike::Ok();
  };

  const RecoveryPolicy recovery_policy{config_.recovery};
  const CompactionPlanner compaction_planner{config_.compaction};
  RecoveryPolicy::State recovery_state{};
  std::uint32_t proactive_compactions_used = 0;

  // Replaces the current model-visible prefix with one committed compaction
  // boundary while retaining the recent suffix chosen by the planner. The
  // boundary is journal-first through ConversationHistory, so a resume observes
  // exactly the smaller context the retried request used. Returns false when
  // the visible context has nothing old enough to replace.
  const auto compact_context =
      [this, &commit_prompt, &commit, &context_records, &context_ids,
       &transcript, &compaction_planner](bool force) -> pike::Result<bool> {
    PIKE_TRY(commit_prompt());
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
    if (config_.summarizer) {
      PIKE_ASSIGN_OR_RETURN(summary, config_.summarizer(plan));
    } else {
      PIKE_ASSIGN_OR_RETURN(
          summary, SummarizeWithProvider(adapter_, plan, config_.model));
    }
    if (summary.empty()) {
      summary = plan.fallback_summary;
    }
    summary = TruncateUtf8(summary, config_.compaction.max_summary_bytes);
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
    PIKE_TRY(commit(ConversationRecord{std::move(boundary)}));

    const ContextCompiler compiler;
    transcript = compiler.Compile("", context_records, config_.model).messages;
    return true;
  };

  // Proactive threshold check against the context window. A non-empty
  // `prompt` projects a message that is not committed yet (the pre-run check)
  // without summarizing it. Unknown or disabled windows never trigger.
  const auto maybe_proactive_compact =
      [this, &compaction_planner, &compact_context, &transcript,
       &proactive_compactions_used](std::string_view prompt) -> pike::Status {
    if (!compaction_planner.ProactiveEnabled()) {
      return pike::Ok();
    }
    if (proactive_compactions_used >=
        compaction_planner.config().max_proactive_compactions) {
      return pike::Ok();
    }
    pike::ai::InferenceRequest probe;
    probe.model = config_.model;
    probe.system = config_.system_prompt;
    probe.messages = transcript;
    if (!prompt.empty()) {
      probe.messages.push_back(pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kUser,
          .content = std::string{prompt},
      });
    }
    probe.tools = pipeline_.ToolSchemas();
    if (!compaction_planner.ShouldCompact(
            compaction_planner.EstimateRequestTokens(probe))) {
      return pike::Ok();
    }
    PIKE_ASSIGN_OR_RETURN(const bool compacted, compact_context(false));
    if (compacted) {
      ++proactive_compactions_used;
    }
    return pike::Ok();
  };

  // Queued user messages delivered into this run, in injection order.
  std::vector<InjectedPrompt> injected;
  // Injects one queued message as the next user message of the transcript and
  // as a durable UserPromptRecord, so a resume observes exactly the context
  // the model saw. The shared commit path also appends the durable id used by
  // compaction's retained-record boundary.
  const auto inject = [&injected, &transcript, &commit](
                          const QueuedPrompt& queued,
                          std::size_t request_turn) -> pike::Status {
    transcript.push_back(pike::ai::ModelMessage{
        .role = pike::ai::MessageRole::kUser,
        .content = queued.text,
    });
    PIKE_TRY(commit(ConversationRecord{UserPromptRecord{.text = queued.text}}));
    injected.push_back(InjectedPrompt{
        .text = queued.text,
        .delivery = queued.delivery,
        .turn = request_turn,
    });
    return pike::Ok();
  };
  const auto take_queued =
      [this](PromptDelivery delivery) -> std::optional<QueuedPrompt> {
    if (!config_.prompt_intake) {
      return std::nullopt;
    }
    return config_.prompt_intake(delivery);
  };

  // True when the previous model request ended with tool work, which makes the
  // top of the next iteration a steering injection boundary.
  bool steering_boundary = false;

  // Before a new prompt: compact the existing history when the projected
  // request (history + prompt + tools) crosses the window. The prompt itself
  // is appended afterwards so it is never part of the summarized prefix.
  if (!context_records.empty()) {
    PIKE_TRY(maybe_proactive_compact(user_prompt));
  }

  new_records.push_back(prompt_record);
  prompt_pending = true;
  transcript.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = std::string{user_prompt},
  });

  for (std::size_t turn = 1;; ++turn) {
    // Interrupt boundary: an interrupt requested while a tool batch ran (or
    // from any reentrant observer) ends the run before the next model
    // request, exactly where pi's loop sees the aborted signal and stops
    // (pi agent-loop.ts:261-268). In-flight tool calls have already recorded
    // aborted results, so nothing is left dangling; the caller classifies the
    // reserved kCancelled code as the Aborted outcome.
    if (config_.cancellation_requested && config_.cancellation_requested()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted");
    }
    if (config_.max_turns.has_value() && turn > *config_.max_turns) {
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
              take_queued(PromptDelivery::kSteer)) {
        PIKE_TRY(inject(*queued, turn));
      }
    }
    recovery_state.retries_used = 0;

    // After a tool batch (turn > 1) the next request is projected from the
    // canonical context; compact before sending it when it crosses the window.
    if (turn > 1) {
      PIKE_TRY(maybe_proactive_compact({}));
    }

    pike::ai::InferenceRequest request;
    request.model = config_.model;
    request.system = config_.system_prompt;
    request.messages = transcript;
    request.tools = pipeline_.ToolSchemas();
    request.thinking = config_.thinking;

    std::string turn_text;
    std::string turn_reasoning;
    std::string turn_signature;
    std::vector<pike::ai::AssistantBlock> turn_blocks;
    std::vector<pike::ai::ToolCall> tool_calls;
    pike::ai::FinishReason turn_finish_reason{pike::ai::FinishReason::kStop};
    const auto reset_attempt = [&turn_text, &turn_reasoning, &turn_signature,
                                &turn_blocks, &tool_calls,
                                &turn_finish_reason]() {
      turn_text.clear();
      turn_reasoning.clear();
      turn_signature.clear();
      turn_blocks.clear();
      tool_calls.clear();
      turn_finish_reason = pike::ai::FinishReason::kStop;
    };

    for (;;) {
      const auto stream =
          adapter_.Stream(request, [&](const pike::ai::StreamEvent& event) {
            if (observer) {
              observer(event);
            }
            if (const auto* delta = std::get_if<pike::ai::TextDelta>(&event)) {
              turn_text += delta->text;
              if (turn_blocks.empty() ||
                  !std::holds_alternative<pike::ai::TextBlock>(
                      turn_blocks.back())) {
                turn_blocks.emplace_back(pike::ai::TextBlock{});
              }
              std::get<pike::ai::TextBlock>(turn_blocks.back()).text +=
                  delta->text;
            } else if (const auto* reasoning =
                           std::get_if<pike::ai::ReasoningDelta>(&event)) {
              turn_reasoning += reasoning->text;
              if (turn_blocks.empty() ||
                  !std::holds_alternative<pike::ai::ThinkingBlock>(
                      turn_blocks.back())) {
                turn_blocks.emplace_back(pike::ai::ThinkingBlock{});
              }
              std::get<pike::ai::ThinkingBlock>(turn_blocks.back()).thinking +=
                  reasoning->text;
            } else if (const auto* signature =
                           std::get_if<pike::ai::ThinkingSignature>(&event)) {
              turn_signature += signature->signature;
              if (turn_blocks.empty() ||
                  !std::holds_alternative<pike::ai::ThinkingBlock>(
                      turn_blocks.back())) {
                turn_blocks.emplace_back(pike::ai::ThinkingBlock{});
              }
              std::get<pike::ai::ThinkingBlock>(turn_blocks.back()).signature +=
                  signature->signature;
            } else if (const auto* call =
                           std::get_if<pike::ai::ToolCall>(&event)) {
              // The decoder emits fully reassembled calls before
              // StreamFinished.
              tool_calls.push_back(*call);
            } else if (const auto* finished =
                           std::get_if<pike::ai::StreamFinished>(&event)) {
              turn_finish_reason = finished->reason;
            }
          });
      if (stream.has_value()) {
        recovery_state.retries_used = 0;
        break;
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
        const pike::Status waited =
            WaitForRetry(loop_, config_.recovery, scheduled, recovery_observer,
                         config_.cancellation_requested, error);
        if (!waited.has_value()) {
          return std::unexpected(waited.error());
        }
        reset_attempt();
        continue;
      }

      if (decision.action == RecoveryPolicy::Action::kCompact) {
        if (!config_.compaction.enabled) {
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
                              compact_context(/*force=*/true));
        if (!compacted) {
          return pike::Fail(pike::ErrorCode::kInternal,
                            "context overflow left no records to summarize");
        }
        request.messages = transcript;
        recovery_state.retries_used = 0;
        reset_attempt();
        continue;
      }

      return std::unexpected(error);
    }

    pike::ai::ModelMessage assistant{
        .role = pike::ai::MessageRole::kAssistant,
        .content = turn_text,
    };
    assistant.tool_calls.reserve(tool_calls.size());
    turn_blocks.reserve(turn_blocks.size() + tool_calls.size());
    AssistantTurnRecord assistant_record{
        .text = turn_text,
        .reasoning = turn_reasoning,
        .reasoning_signature = turn_signature,
    };
    assistant_record.tool_calls.reserve(tool_calls.size());
    for (const pike::ai::ToolCall& call : tool_calls) {
      assistant.tool_calls.push_back(pike::ai::ToolCallRef{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
      turn_blocks.push_back(pike::ai::ToolUseBlock{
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
    assistant.blocks = std::move(turn_blocks);
    transcript.push_back(std::move(assistant));
    PIKE_TRY(commit(std::move(assistant_record)));

    if (tool_calls.empty()) {
      // Settle boundary: the model answered without tool calls, so the run
      // would finish here. Queued work takes priority over settling. Steering
      // goes first because it is injected before the next model request like
      // any other steering boundary; follow-up applies only when no tool work
      // and no steering remain. One message per boundary (one-at-a-time).
      if (std::optional<QueuedPrompt> queued =
              take_queued(PromptDelivery::kSteer)) {
        PIKE_TRY(inject(*queued, turn + 1));
        continue;
      }
      if (std::optional<QueuedPrompt> queued =
              take_queued(PromptDelivery::kFollowUp)) {
        PIKE_TRY(inject(*queued, turn + 1));
        continue;
      }
      PIKE_TRY(commit_prompt());
      return TurnResult{
          .assistant_text = turn_text,
          .turns = turn,
          .finish_reason = turn_finish_reason,
          .transcript = std::move(transcript),
          .new_records = std::move(new_records),
          .injected = std::move(injected),
      };
    }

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
        pipeline_.Execute(batch);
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
      PIKE_TRY(commit(std::move(record)));
    }

    // Next iteration starts at the steering boundary: this assistant response
    // and every tool call it requested are complete, so a queued steering
    // message is injected before the following model request.
    steering_boundary = true;
  }
}

}  // namespace pike::session
