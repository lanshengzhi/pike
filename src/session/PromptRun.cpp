#include "SessionCoordinatorImpl.hpp"

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/CompactionPlanner.hpp"
#include "pike/session/ContextCompiler.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

enum class RecoveryAction : std::uint8_t {
  kFail = 0,
  kRetry,
  kCompact,
};

struct RecoveryDecision {
  RecoveryAction action{RecoveryAction::kFail};
  std::chrono::milliseconds delay{};
  std::uint32_t attempt{0};
  std::uint32_t retry_budget{0};
};

RecoveryConfig NormalizeRecoveryConfig(RecoveryConfig config) noexcept {
  constexpr auto kZero = std::chrono::milliseconds{0};
  constexpr auto kOne = std::chrono::milliseconds{1};
  if (config.base_retry_delay < kZero) {
    config.base_retry_delay = kZero;
  }
  if (config.max_retry_delay < config.base_retry_delay) {
    config.max_retry_delay = config.base_retry_delay;
  }
  if (config.countdown_tick < kOne) {
    config.countdown_tick = kOne;
  }
  return config;
}

bool IsTransientError(pike::ErrorCode code) noexcept {
  switch (code) {
    case pike::ErrorCode::kRateLimited:
    case pike::ErrorCode::kNetworkError:
    case pike::ErrorCode::kTimeout:
    case pike::ErrorCode::kUpstreamServerError:
      return true;
    // The reserved cancellation code is terminal by contract, stated
    // explicitly instead of falling through silently: an interrupt ends
    // the run aborted and is never retried or compacted away (ADR-0007).
    case pike::ErrorCode::kCancelled:
    default:
      return false;
  }
}

bool IsContextOverflowError(pike::ErrorCode code) noexcept {
  return code == pike::ErrorCode::kContextLengthExceeded;
}

std::chrono::milliseconds ComputeRetryDelay(const RecoveryConfig& config,
                                            const pike::Error& error,
                                            std::uint32_t attempt) noexcept {
  if (error.retry_after_ms > 0) {
    constexpr auto kMaxMs = std::chrono::milliseconds::max().count();
    const auto capped = std::min<std::uint64_t>(
        error.retry_after_ms, static_cast<std::uint64_t>(kMaxMs));
    return std::chrono::milliseconds{static_cast<std::int64_t>(capped)};
  }

  std::chrono::milliseconds delay = config.base_retry_delay;
  if (delay <= std::chrono::milliseconds{0}) {
    return delay;
  }
  for (std::uint32_t i = 1; i < attempt && delay < config.max_retry_delay;
       ++i) {
    delay *= 2;
    if (delay > config.max_retry_delay) {
      delay = config.max_retry_delay;
    }
  }
  return delay;
}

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

std::uint64_t CeilMs(std::chrono::steady_clock::duration duration) noexcept {
  if (duration <= std::chrono::steady_clock::duration::zero()) {
    return 0;
  }
  const auto ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  return static_cast<std::uint64_t>((ns + 999'999) / 1'000'000);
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

}  // namespace

// Single-request lifecycle object governing one admitted user prompt from
// initial turn through tool batches, structured recovery, context compaction,
// queued message injection, and terminal completion (GLOSSARY.md "Prompt Run").
// Mutates SessionCoordinator's ConversationHistory directly as the single
// source of truth and publishes Read Model patches through the host.
struct SessionCoordinator::Impl::PromptRun {
  Impl& host;
  std::string user_prompt;

  std::vector<pike::ai::ModelMessage> transcript{};
  // The opening UserPromptRecord is journaled lazily, together with the first
  // record that follows it (or at the end of a successful run). Journaling the
  // prompt by itself would make a run that aborts before the model answers
  // leave an empty, listable session behind (T09); every later record still
  // commits as soon as it is produced, so a crash mid-run never loses
  // completed work (T13).
  ConversationRecord prompt_record{UserPromptRecord{.text = user_prompt}};
  bool prompt_pending{false};
  std::size_t committed_records{0};

  RecoveryConfig recovery_config{NormalizeRecoveryConfig(host.config.recovery)};
  CompactionPlanner compaction_planner{host.config.compaction};
  std::uint32_t retries_used{0};
  std::uint32_t compactions_used{0};
  std::uint32_t proactive_compactions_used{0};

  bool IsInterruptRequested() const noexcept {
    return host.state.interrupt_requested;
  }

  pike::Status CommitSingle(const ConversationRecord& record) {
    PIKE_ASSIGN_OR_RETURN(std::string id, host.CommitRecord(record));
    (void)id;
    ++committed_records;
    return pike::Ok();
  }

  pike::Status CommitPrompt() {
    if (!prompt_pending) {
      return pike::Ok();
    }
    prompt_pending = false;
    return CommitSingle(prompt_record);
  }

  pike::Status Commit(ConversationRecord record) {
    PIKE_TRY(CommitPrompt());
    return CommitSingle(record);
  }

  RecoveryDecision DecideRecovery(const pike::Error& error) const noexcept {
    RecoveryDecision decision;
    // Replay would duplicate provider output or tool-call fragments that were
    // already observed by the caller.
    if (error.partial_output_emitted) {
      return decision;
    }
    if (IsContextOverflowError(error.code)) {
      if (host.config.compaction.enabled &&
          compactions_used < recovery_config.max_compactions) {
        decision.action = RecoveryAction::kCompact;
      }
      return decision;
    }
    if (IsTransientError(error.code) &&
        retries_used < recovery_config.max_retries) {
      decision.action = RecoveryAction::kRetry;
      decision.attempt = retries_used + 1;
      decision.retry_budget = recovery_config.max_retries;
      decision.delay =
          ComputeRetryDelay(recovery_config, error, decision.attempt);
    }
    return decision;
  }

  // Waits on the reactor for one scheduled retry, projecting the remaining
  // countdown directly into the Read Model. When the operator interrupts
  // during backoff, the in-flight error that started the wait is returned
  // unchanged so cancellation wins with the real error preserved as detail
  // (ADR-0007).
  pike::Status WaitForRetry(const RecoveryDecision& decision,
                            const pike::Error& in_flight) {
    const std::uint64_t delay_ms =
        static_cast<std::uint64_t>(decision.delay.count());
    host.Publish(RecoveryRetryScheduled{
        .attempt = decision.attempt,
        .budget = decision.retry_budget,
        .delay_ms = delay_ms,
        .remaining_ms = delay_ms,
        .error_code = std::string{ErrorCodeName(in_flight.code)},
    });

    const auto retry_at = pike::EventLoop::Now() + decision.delay;
    std::uint64_t last_remaining = delay_ms;

    while (true) {
      if (IsInterruptRequested()) {
        return std::unexpected(in_flight);
      }
      const auto now = pike::EventLoop::Now();
      if (now >= retry_at) {
        break;
      }
      auto step = recovery_config.countdown_tick;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(retry_at - now);
      if (remaining < step) {
        step = remaining;
      }
      if (step < std::chrono::milliseconds{1}) {
        step = std::chrono::milliseconds{1};
      }

      const pike::OpId op = host.loop.CreateOp();
      const pike::OpId timer = host.loop.ScheduleTimerAfter(
          step, [this, op] { host.loop.Complete(op); });
      const pike::Status pumped =
          host.loop.RunUntil(op, retry_at + std::chrono::seconds{1});
      if (!pumped.has_value()) {
        (void)host.loop.CancelTimer(timer);
        return std::unexpected(pumped.error());
      }

      const auto after = pike::EventLoop::Now();
      std::uint64_t remaining_ms = 0;
      if (after < retry_at) {
        remaining_ms = std::min(CeilMs(retry_at - after), last_remaining);
      }
      if (remaining_ms < last_remaining) {
        last_remaining = remaining_ms;
        host.Publish(RecoveryRetryCountdown{
            .attempt = decision.attempt,
            .remaining_ms = remaining_ms,
        });
      }
    }

    host.Publish(RecoveryRetryStarted{.attempt = decision.attempt});
    return pike::Ok();
  }

  // Replaces the current model-visible prefix with one committed compaction
  // boundary while retaining the recent suffix chosen by the planner. The
  // boundary is journal-first through ConversationHistory, and transcript is
  // recompiled directly from history so record identities stay intact.
  pike::Result<bool> CompactContext(bool force) {
    PIKE_TRY(CommitPrompt());

    const Lineage lineage = host.history.LineageIds();
    std::vector<CompactionEntry> entries;
    entries.reserve(lineage.size());
    for (const RecordId& id : lineage) {
      const HistoryEntry* entry = host.history.Find(id);
      if (entry == nullptr) {
        continue;
      }
      entries.push_back(CompactionEntry{
          .record_id = entry->id,
          .record = &entry->record,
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
    if (host.config.summarizer) {
      PIKE_ASSIGN_OR_RETURN(summary, host.config.summarizer(plan));
    } else {
      PIKE_ASSIGN_OR_RETURN(summary, SummarizeWithProvider(host.adapter, plan,
                                                           host.config.model));
    }
    if (summary.empty()) {
      summary = plan.fallback_summary;
    }
    summary = TruncateUtf8(summary, host.config.compaction.max_summary_bytes);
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
    transcript = compiler.Compile("", host.history, host.config.model).messages;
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
    probe.model = host.config.model;
    probe.system = host.config.system_prompt;
    probe.messages = transcript;
    if (!prompt.empty()) {
      probe.messages.push_back(pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kUser,
          .content = std::string{prompt},
      });
    }
    probe.tools = host.pipeline.ToolSchemas();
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

  pike::Status InjectQueued(const QueuedPrompt& queued) {
    transcript.push_back(pike::ai::ModelMessage{
        .role = pike::ai::MessageRole::kUser,
        .content = queued.text,
    });
    return Commit(ConversationRecord{UserPromptRecord{.text = queued.text}});
  }

  void ProjectStreamEvent(const pike::ai::StreamEvent& event) {
    if (const auto* text = std::get_if<pike::ai::TextDelta>(&event)) {
      host.Publish(AssistantTextDelta{.text = text->text});
    } else if (const auto* reasoning =
                   std::get_if<pike::ai::ReasoningDelta>(&event)) {
      host.Publish(AssistantReasoningDelta{.text = reasoning->text});
    }
  }

  pike::Result<StreamedTurn> StreamTurnWithRecovery(
      pike::ai::InferenceRequest& request) {
    StreamedTurn streamed;
    for (;;) {
      const auto stream = host.adapter.Stream(
          request, [this, &streamed](const pike::ai::StreamEvent& event) {
            ProjectStreamEvent(event);
            streamed.ApplyEvent(event);
          });
      if (stream.has_value()) {
        retries_used = 0;
        return streamed;
      }

      const pike::Error error = stream.error();
      const RecoveryDecision decision = DecideRecovery(error);

      if (decision.action == RecoveryAction::kRetry) {
        ++retries_used;
        PIKE_TRY(WaitForRetry(decision, error));
        streamed.Reset();
        continue;
      }

      if (decision.action == RecoveryAction::kCompact) {
        ++compactions_used;
        host.Publish(CompactionStarted{
            .error_code = std::string{ErrorCodeName(error.code)},
            .compaction_attempt = compactions_used,
        });
        PIKE_ASSIGN_OR_RETURN(const bool compacted,
                              CompactContext(/*force=*/true));
        if (!compacted) {
          return pike::Fail(pike::ErrorCode::kInternal,
                            "context overflow left no records to summarize");
        }
        request.messages = transcript;
        retries_used = 0;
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
        host.pipeline.Execute(batch);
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

  pike::Result<pike::ai::FinishReason> RunTurns() {
    const ContextCompiler compiler;
    transcript = compiler.Compile("", host.history, host.config.model).messages;

    // Before a new prompt: compact the existing history when the projected
    // request (history + prompt + tools) crosses the window. The prompt itself
    // is appended afterwards so it is never part of the summarized prefix.
    if (!host.history.LineageIds().empty()) {
      PIKE_TRY(MaybeProactiveCompact(user_prompt));
    }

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
      // (ADR-0007).
      if (IsInterruptRequested()) {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          "prompt run interrupted");
      }
      if (host.config.max_turns.has_value() && turn > *host.config.max_turns) {
        return pike::Fail(pike::ErrorCode::kInternal,
                          "prompt run exceeded max_turns without the model "
                          "completing the run");
      }
      if (steering_boundary) {
        steering_boundary = false;
        if (std::optional<QueuedPrompt> queued =
                host.TakeQueuedPrompt(PromptDelivery::kSteer)) {
          PIKE_TRY(InjectQueued(*queued));
        }
      }
      retries_used = 0;

      if (turn > 1) {
        PIKE_TRY(MaybeProactiveCompact({}));
      }

      pike::ai::InferenceRequest request;
      request.model = host.config.model;
      request.system = host.config.system_prompt;
      request.messages = transcript;
      request.tools = host.pipeline.ToolSchemas();
      request.thinking = host.config.thinking;

      PIKE_ASSIGN_OR_RETURN(StreamedTurn streamed,
                            StreamTurnWithRecovery(request));
      PIKE_TRY(CommitAssistantTurn(streamed));

      if (streamed.tool_calls.empty()) {
        // Settle boundary: queued work takes priority over settling. Steering
        // goes first; follow-up applies only when no tool work and no steering
        // remain. One message per boundary (one-at-a-time).
        if (std::optional<QueuedPrompt> queued =
                host.TakeQueuedPrompt(PromptDelivery::kSteer)) {
          PIKE_TRY(InjectQueued(*queued));
          continue;
        }
        if (std::optional<QueuedPrompt> queued =
                host.TakeQueuedPrompt(PromptDelivery::kFollowUp)) {
          PIKE_TRY(InjectQueued(*queued));
          continue;
        }
        PIKE_TRY(CommitPrompt());
        return streamed.finish_reason;
      }

      PIKE_TRY(ExecuteToolBatch(streamed.tool_calls));
      steering_boundary = true;
    }
  }

  pike::Status Execute() {
    const pike::Result<pike::ai::FinishReason> result = RunTurns();

    // Three-valued terminal outcome (ADR-0007): a successful run completed;
    // a failed run ended aborted when the operator interrupted it (the
    // reserved layer-0 kCancelled code included) with any in-flight real
    // error preserved as the detail, and error otherwise.
    RunFinished finished{};
    if (result.has_value()) {
      finished.outcome = RunOutcome::kCompleted;
      finished.finish_reason = *result;
    } else {
      const pike::Error& error = result.error();
      finished.outcome = ClassifyRunOutcome(error, IsInterruptRequested());
      finished.error_code = std::string{ErrorCodeName(error.code)};
      finished.error_message = error.message;
    }

    // Journal-first mirror of the outcome, committed before the RunFinished
    // patch like every durable fact. Committed only when the run committed
    // at least one record (T09 no-empty-session discipline).
    if (committed_records > 0) {
      const auto mirrored =
          host.CommitRecord(ConversationRecord{RunOutcomeRecord{
              .outcome = std::string{RunOutcomeName(finished.outcome)},
              .finish_reason =
                  std::string{FinishReasonName(finished.finish_reason)},
              .error_code = finished.error_code,
              .error_message = finished.error_message,
          }});
      if (!mirrored.has_value() && result.has_value()) {
        host.Publish(RunFinished{
            .outcome = RunOutcome::kError,
            .error_code = std::string{ErrorCodeName(mirrored.error().code)},
            .error_message = mirrored.error().message,
        });
        return std::unexpected(mirrored.error());
      }
    }

    host.Publish(finished);
    if (!result.has_value()) {
      return std::unexpected(result.error());
    }
    return pike::Ok();
  }
};

Result<void> SessionCoordinator::Impl::ExecutePromptRun(
    std::string_view user_prompt) {
  PromptRun run{
      .host = *this,
      .user_prompt = std::string{user_prompt},
  };
  return run.Execute();
}

}  // namespace pike::session
