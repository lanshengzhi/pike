#include "SessionCoordinatorImpl.hpp"

#include "CompactionRunner.hpp"
#include "ContextCompaction.hpp"
#include "ContextCompiler.hpp"
#include "ContextWindow.hpp"
#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "PromptRunHost.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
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
  std::string text_signature{};
  std::string reasoning{};
  std::string signature{};
  std::vector<pike::ai::AssistantBlock> blocks{};
  std::vector<pike::ai::ToolCall> tool_calls{};
  std::optional<pike::ai::TokenUsage> usage{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};

  void Reset() {
    text.clear();
    text_signature.clear();
    reasoning.clear();
    signature.clear();
    blocks.clear();
    tool_calls.clear();
    usage.reset();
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
    } else if (const auto* text_sig =
                   std::get_if<pike::ai::TextSignature>(&event)) {
      text_signature += text_sig->signature;
      if (blocks.empty() ||
          !std::holds_alternative<pike::ai::TextBlock>(blocks.back())) {
        blocks.emplace_back(pike::ai::TextBlock{});
      }
      std::get<pike::ai::TextBlock>(blocks.back()).signature +=
          text_sig->signature;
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
      tool_calls.push_back(*call);
    } else if (const auto* tok = std::get_if<pike::ai::TokenUsage>(&event)) {
      usage = *tok;
    } else if (const auto* finished =
                   std::get_if<pike::ai::StreamFinished>(&event)) {
      finish_reason = finished->reason;
    }
  }
};

bool IsMutatingToolName(std::string_view name) noexcept {
  return name == "write" || name == "edit" || name == "apply_patch" ||
         name == "bash" || name == "exec_command" || name == "write_stdin";
}

bool HasCheckpointInHistory(const ConversationHistory& history) noexcept {
  for (const HistoryEntry& entry : history.entries()) {
    if (std::holds_alternative<CheckpointRecord>(entry.record)) {
      return true;
    }
  }
  return false;
}

pike::tools::ToolOutcome MakePermissionDeniedOutcome(
    const pike::tools::ToolCallRequest& call, std::string message,
    std::string content = {}) {
  return pike::tools::ToolOutcome{
      .tool_call_id = call.id,
      .name = call.name,
      .success = false,
      .content = std::move(content),
      .error =
          pike::Error{
              .code = pike::ErrorCode::kPermissionDenied,
              .message = std::move(message),
          },
  };
}

std::vector<pike::ai::ContentBlock> BuildUserContentBlocks(
    const std::string& text, const std::vector<pike::ai::ImageBlock>& images) {
  if (images.empty()) {
    return {};
  }
  std::vector<pike::ai::ContentBlock> blocks;
  blocks.reserve(1 + images.size());
  if (!text.empty()) {
    blocks.push_back(pike::ai::TextBlock{.text = text});
  }
  for (const pike::ai::ImageBlock& img : images) {
    blocks.push_back(img);
  }
  return blocks;
}

}  // namespace

// C++23 `pike::Task<void>` coroutine state machine governing one admitted
// Prompt Run across `SessionGenesisRecord` prefix freezing, streaming turns,
// tool batches, `RuntimeContextDeltaRecord` updates, Steering/Follow-Up queues,
// `RecoveryPolicy` retry countdowns, proactive/overflow compaction, and
// terminal `RunOutcome` publication (ADR-0007, ADR-0014).
struct SessionCoordinator::Impl::PromptRun
    : std::enable_shared_from_this<PromptRun> {
  PromptRun(PromptRunHost& host_ref, std::string prompt_in,
            std::vector<pike::ai::ImageBlock> images_in = {})
      : host(host_ref),
        alive(host_ref.AliveToken()),
        user_prompt(std::move(prompt_in)),
        user_images(std::move(images_in)),
        prompt_record(UserPromptRecord{
            .text = user_prompt,
            .content_blocks = BuildUserContentBlocks(user_prompt, user_images),
            .timestamp_ms = detail::NowMs(),
        }),
        recovery_config(NormalizeRecoveryConfig(host_ref.Config().recovery)),
        compaction(host_ref.Config().compaction) {}

  PromptRunHost& host;
  std::shared_ptr<bool> alive;
  std::string user_prompt;
  std::vector<pike::ai::ImageBlock> user_images{};

  ConversationRecord prompt_record;
  std::optional<SessionGenesisRecord> pending_genesis{};
  std::optional<RuntimeContextDeltaRecord> pending_delta{};
  bool prompt_pending{false};
  std::size_t committed_records{0};

  RecoveryConfig recovery_config;
  ContextCompaction compaction;
  std::uint32_t retries_used{0};
  std::uint32_t compactions_used{0};
  std::uint32_t proactive_compactions_used{0};

  pike::ai::InferenceRequest current_request{};
  StreamedTurn streamed{};

  pike::CancelSource run_cancel{};
  pike::CancelSource retry_cancel{};
  pike::AsyncOp task_op{};
  bool waiting_retry{false};
  bool retry_aborted{false};
  bool finished{false};

  bool IsInterruptRequested() const noexcept {
    return host.IsInterruptRequested();
  }

  pike::Status CommitSingle(const ConversationRecord& record) {
    PIKE_ASSIGN_OR_RETURN(std::string id, host.CommitRecord(record));
    (void)id;
    ++committed_records;
    return pike::Ok();
  }

  pike::Status CommitPendingPrefixAndPrompt() {
    if (pending_genesis.has_value()) {
      SessionGenesisRecord gen = std::move(*pending_genesis);
      pending_genesis.reset();
      PIKE_TRY(CommitSingle(ConversationRecord{std::move(gen)}));
    }
    if (pending_delta.has_value()) {
      RuntimeContextDeltaRecord delta = std::move(*pending_delta);
      pending_delta.reset();
      PIKE_TRY(CommitSingle(ConversationRecord{std::move(delta)}));
    }
    if (prompt_pending) {
      prompt_pending = false;
      PIKE_TRY(CommitSingle(prompt_record));
    }
    return pike::Ok();
  }

  pike::Status Commit(ConversationRecord record) {
    PIKE_TRY(CommitPendingPrefixAndPrompt());
    return CommitSingle(record);
  }

  // Stages SessionGenesisRecord (if none exists on the active branch) or a
  // RuntimeContextDeltaRecord (when `/reload` or `/mcp` added tools or updated
  // the system prompt since genesis) without mutating frozen prefixes.
  void StagePrefixRecords() {
    pending_genesis.reset();
    pending_delta.reset();

    const std::vector<const HistoryEntry*> lineage =
        host.History().ActiveLineage();
    const SessionGenesisRecord* genesis = nullptr;
    std::string latest_system;
    std::unordered_set<std::string> known_tools;

    for (const HistoryEntry* entry : lineage) {
      if (entry == nullptr) {
        continue;
      }
      if (const auto* g = std::get_if<SessionGenesisRecord>(&entry->record)) {
        if (genesis == nullptr) {
          genesis = g;
          latest_system = g->frozen_system_prompt;
          for (const pike::ai::ToolSchema& t : g->frozen_tools) {
            known_tools.insert(t.name);
          }
        }
      } else if (const auto* d =
                     std::get_if<RuntimeContextDeltaRecord>(&entry->record)) {
        if (d->kind == "resources_reload" && !d->content.empty()) {
          latest_system = d->content;
        }
        for (const pike::ai::ToolSchema& t : d->added_tools) {
          known_tools.insert(t.name);
        }
      }
    }

    const std::vector<pike::ai::ToolSchema> current_tools =
        host.Pipeline().ToolSchemas();
    if (genesis == nullptr) {
      pending_genesis = SessionGenesisRecord{
          .frozen_system_prompt = host.Config().system_prompt,
          .frozen_tools = current_tools,
          .timestamp_ms = detail::NowMs(),
      };
      return;
    }

    std::vector<pike::ai::ToolSchema> newly_added_tools;
    for (const pike::ai::ToolSchema& t : current_tools) {
      if (!t.name.empty() && !known_tools.contains(t.name)) {
        newly_added_tools.push_back(t);
      }
    }

    const bool sys_changed = !host.Config().system_prompt.empty() &&
                             host.Config().system_prompt != latest_system;
    if (sys_changed || !newly_added_tools.empty()) {
      pending_delta = RuntimeContextDeltaRecord{
          .kind = "resources_reload",
          .content = sys_changed ? host.Config().system_prompt : std::string{},
          .added_tools = std::move(newly_added_tools),
          .timestamp_ms = detail::NowMs(),
      };
    }
  }

  ContextCompiler::Options MakeCompilerOptions() const {
    return ContextCompiler::Options{
        .fallback_tools = host.Pipeline().ToolSchemas(),
        .session_id = std::string{host.History().session_id()},
        .cache_retention = pike::ai::CacheRetention::kShort,
        .mask_stale_tool_outputs = true,
        .keep_recent_tokens = host.Config().compaction.keep_recent_tokens,
        .token_estimator = host.Config().compaction.token_estimator,
    };
  }

  pike::ai::InferenceRequest BuildTurnRequest() const {
    const ContextCompiler compiler;
    const ContextCompiler::Options opts = MakeCompilerOptions();

    pike::ai::InferenceRequest req;
    if (pending_genesis.has_value() || pending_delta.has_value() ||
        prompt_pending) {
      std::vector<ConversationRecord> staged = host.History().ActiveRecords();
      if (pending_genesis.has_value()) {
        staged.push_back(*pending_genesis);
      }
      if (pending_delta.has_value()) {
        staged.push_back(*pending_delta);
      }
      if (prompt_pending) {
        staged.push_back(prompt_record);
      }
      req = compiler.Compile(host.Config().system_prompt, staged,
                             host.Config().model, opts);
    } else {
      req = compiler.Compile(host.Config().system_prompt, host.History(),
                             host.Config().model, opts);
    }
    req.thinking = host.Config().thinking;
    return req;
  }

  RecoveryDecision DecideRecovery(const pike::Error& error) const noexcept {
    RecoveryDecision decision;
    if (error.partial_output_emitted) {
      return decision;
    }
    if (IsContextOverflowError(error.code)) {
      if (host.Config().compaction.enabled &&
          compactions_used < recovery_config.max_compactions) {
        decision.action = RecoveryAction::kCompact;
      }
      return decision;
    }
    if (host.Config().auto_retry_enabled && IsTransientError(error.code) &&
        retries_used < recovery_config.max_retries) {
      decision.action = RecoveryAction::kRetry;
      decision.attempt = retries_used + 1;
      decision.retry_budget = recovery_config.max_retries;
      decision.delay =
          ComputeRetryDelay(recovery_config, error, decision.attempt);
    }
    return decision;
  }

  void ProjectStreamEvent(const pike::ai::StreamEvent& event) {
    if (const auto* text = std::get_if<pike::ai::TextDelta>(&event)) {
      host.Publish(AssistantTextDelta{.text = text->text});
    } else if (const auto* reasoning =
                   std::get_if<pike::ai::ReasoningDelta>(&event)) {
      host.Publish(AssistantReasoningDelta{.text = reasoning->text});
    }
  }

  pike::Task<pike::Result<bool>> ExecuteCompaction(bool force,
                                                   std::string reason) {
    if (force) {
      if (const pike::Status st = CommitPendingPrefixAndPrompt();
          !st.has_value()) {
        co_return std::unexpected(st.error());
      }
    }
    auto self = shared_from_this();
    const bool will_retry = (reason == "overflow");
    co_return co_await RunCompactionCommit(
        host.Config().compaction, host.History(), host.Adapter(),
        CompactionRunSpec{
            .reason = std::move(reason),
            .model = host.Config().model,
            .custom_instructions = {},
            .force = force,
            .will_retry_on_success = will_retry,
            .nothing_to_compact_error = {},
            .summarizer = host.Config().summarizer,
        },
        [self]() { return *self->alive && !self->finished; },
        [self, force](ConversationRecord rec) {
          return force ? self->Commit(std::move(rec)) : self->CommitSingle(rec);
        },
        [self](ReadModelPatchPayload payload) {
          self->host.Publish(std::move(payload));
        },
        run_cancel.Token());
  }

  pike::Task<pike::Status> MaybeProactiveCompact() {
    if (!compaction.ProactiveEnabled() ||
        proactive_compactions_used >=
            compaction.config().max_proactive_compactions) {
      co_return pike::Ok();
    }
    const pike::ai::InferenceRequest probe = BuildTurnRequest();
    if (!compaction.ShouldCompact(probe)) {
      co_return pike::Ok();
    }
    host.Publish(CompactionStarted{
        .reason = "threshold",
        .error_code = {},
        .compaction_attempt = proactive_compactions_used + 1,
    });
    auto compacted = co_await ExecuteCompaction(/*force=*/false, "threshold");
    if (!compacted.has_value()) {
      co_return std::unexpected(std::move(compacted.error()));
    }
    if (*compacted) {
      ++proactive_compactions_used;
    }
    co_return pike::Ok();
  }

  // Sleeps through `decision.delay` in `countdown_tick` increments using
  // `pike::Sleep`, publishing `RecoveryRetryCountdown` patches and aborting
  // immediately on either `InterruptRun` or `AbortRetry`.
  pike::Task<bool> WaitRetryBackoff(const RecoveryDecision& decision,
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

    if (IsInterruptRequested() || run_cancel.IsCancelled()) {
      co_return false;
    }

    retry_cancel = pike::CancelSource{};
    retry_aborted = false;
    waiting_retry = true;

    const auto retry_at = pike::EventLoop::Now() + decision.delay;
    std::uint64_t last_remaining = delay_ms;

    while (true) {
      if (IsInterruptRequested() || run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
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

      const pike::Status slept =
          co_await pike::Sleep(host.Loop(), step, retry_cancel.Token());
      if (!*alive || finished) {
        waiting_retry = false;
        co_return false;
      }
      if (!slept.has_value() || IsInterruptRequested() ||
          run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
      }

      const auto after = pike::EventLoop::Now();
      if (after < retry_at) {
        const std::uint64_t rem =
            std::min(CeilMs(retry_at - after), last_remaining);
        if (rem < last_remaining) {
          last_remaining = rem;
          host.Publish(RecoveryRetryCountdown{
              .attempt = decision.attempt,
              .remaining_ms = rem,
          });
        }
      } else {
        if (last_remaining > 0) {
          host.Publish(RecoveryRetryCountdown{
              .attempt = decision.attempt,
              .remaining_ms = 0,
          });
        }
        break;
      }
    }

    waiting_retry = false;
    host.Publish(RecoveryRetryStarted{.attempt = decision.attempt});
    co_return true;
  }

  pike::Status InjectQueued(const QueuedPrompt& queued) {
    auto blocks = BuildUserContentBlocks(queued.text, queued.images);
    return Commit(ConversationRecord{UserPromptRecord{
        .text = queued.text,
        .content_blocks = std::move(blocks),
        .timestamp_ms = detail::NowMs(),
    }});
  }

  bool TryDrainQueued(PromptDelivery delivery, pike::Status& out_err) {
    const std::vector<QueuedPrompt> queued = host.TakeQueuedPrompts(delivery);
    if (queued.empty()) {
      return false;
    }
    for (const QueuedPrompt& item : queued) {
      if (const pike::Status st = InjectQueued(item); !st.has_value()) {
        out_err = st;
        return true;
      }
    }
    out_err = pike::Ok();
    return true;
  }

  pike::Status CommitAssistantTurn(StreamedTurn& turn_data) {
    AssistantTurnRecord assistant_record{
        .text = turn_data.text,
        .text_signature = turn_data.text_signature,
        .reasoning = turn_data.reasoning,
        .reasoning_signature = turn_data.signature,
        .provider = host.Config().provider,
        .model = host.Config().model,
        .thinking_level =
            std::string{pike::ai::ThinkingLevelName(current_request.thinking)},
        .usage = turn_data.usage,
        .stop_reason = std::string{PiStopReason(turn_data.finish_reason,
                                                RunOutcome::kCompleted)},
        .timestamp_ms = detail::NowMs(),
    };
    assistant_record.tool_calls.reserve(turn_data.tool_calls.size());
    for (const pike::ai::ToolCall& call : turn_data.tool_calls) {
      assistant_record.tool_calls.push_back(ToolCallRecord{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    return Commit(ConversationRecord{std::move(assistant_record)});
  }

  pike::Task<bool> StreamTurnWithRecovery() {
    auto self = shared_from_this();
    retries_used = 0;
    current_request = BuildTurnRequest();

    while (!finished && *alive) {
      streamed.Reset();
      pike::Status stream_st = co_await host.Adapter().Stream(
          current_request,
          [self](const pike::ai::StreamEvent& event) {
            if (!*self->alive || self->finished) {
              return;
            }
            self->ProjectStreamEvent(event);
            self->streamed.ApplyEvent(event);
          },
          run_cancel.Token());

      if (!*alive || finished) {
        co_return false;
      }
      if (stream_st.has_value()) {
        co_return true;
      }

      const pike::Error err = std::move(stream_st.error());
      const RecoveryDecision decision = DecideRecovery(err);

      if (decision.action == RecoveryAction::kRetry) {
        ++retries_used;
        const bool ready_to_retry = co_await WaitRetryBackoff(decision, err);
        if (!*alive || finished) {
          co_return false;
        }
        if (!ready_to_retry) {
          Finish(std::unexpected(err));
          co_return false;
        }
        continue;
      }

      if (decision.action == RecoveryAction::kCompact) {
        ++compactions_used;
        host.Publish(CompactionStarted{
            .reason = "overflow",
            .error_code = std::string{ErrorCodeName(err.code)},
            .compaction_attempt = compactions_used,
        });
        auto compacted = co_await ExecuteCompaction(/*force=*/true, "overflow");
        if (!*alive || finished) {
          co_return false;
        }
        if (!compacted.has_value()) {
          Finish(std::unexpected(std::move(compacted.error())));
          co_return false;
        }
        if (!*compacted) {
          Finish(pike::Fail(pike::ErrorCode::kInternal,
                            "context overflow left no records to summarize"));
          co_return false;
        }
        retries_used = 0;
        current_request = BuildTurnRequest();
        continue;
      }

      Finish(std::unexpected(err));
      co_return false;
    }

    co_return false;
  }

  bool HandleTurnWithoutToolCalls(std::size_t& turn) {
    pike::Status queue_st = pike::Ok();
    if (TryDrainQueued(PromptDelivery::kSteer, queue_st)) {
      if (!queue_st.has_value()) {
        Finish(std::unexpected(queue_st.error()));
        return false;
      }
      ++turn;
      return true;
    }
    if (TryDrainQueued(PromptDelivery::kFollowUp, queue_st)) {
      if (!queue_st.has_value()) {
        Finish(std::unexpected(queue_st.error()));
        return false;
      }
      ++turn;
      return true;
    }
    if (const pike::Status st = CommitPendingPrefixAndPrompt();
        !st.has_value()) {
      Finish(std::unexpected(st.error()));
      return false;
    }
    std::vector<SubagentExecutionRecord> subagent_records =
        host.TakePendingSubagentRecords();
    for (SubagentExecutionRecord& sub_rec : subagent_records) {
      if (const pike::Status st = Commit(std::move(sub_rec)); !st.has_value()) {
        Finish(std::unexpected(st.error()));
        return false;
      }
    }
    const pike::ai::FinishReason fr = streamed.finish_reason;
    streamed.Reset();
    Finish(fr);
    return false;
  }

  pike::Task<bool> EvaluateBatchPolicies(
      const std::vector<pike::tools::ToolCallRequest>& batch,
      std::vector<std::optional<pike::tools::ToolOutcome>>& resolved_outcomes,
      std::vector<pike::tools::ToolCallRequest>& approved_calls,
      std::vector<std::size_t>& approved_indices) {
    resolved_outcomes.assign(batch.size(), std::nullopt);
    approved_calls.clear();
    approved_indices.clear();

    for (std::size_t i = 0; i < batch.size(); ++i) {
      const pike::tools::ToolCallRequest& call = batch[i];
      const PolicyVerdict verdict = host.EvaluateToolPolicy(call);
      if (verdict.action == PolicyAction::kDeny) {
        resolved_outcomes[i] = MakePermissionDeniedOutcome(
            call, verdict.reason.empty() ? "tool call denied by policy gate"
                                         : verdict.reason);
        continue;
      }
      if (verdict.action == PolicyAction::kAsk) {
        auto decision = co_await host.AwaitToolApproval(
            PendingApproval{
                .tool_call_id = call.id,
                .tool_name = call.name,
                .summary =
                    verdict.summary.empty() ? call.name : verdict.summary,
                .risk_category = verdict.risk_category,
                .reason = verdict.reason,
            },
            run_cancel.Token());
        if (!*alive || finished) {
          co_return false;
        }
        if (!decision.has_value()) {
          Finish(std::unexpected(decision.error()));
          co_return false;
        }
        if (*decision == ApprovalDecision::kReject) {
          resolved_outcomes[i] = MakePermissionDeniedOutcome(
              call,
              verdict.reason.empty()
                  ? "tool call rejected by operator"
                  : ("rejected by operator: " + verdict.reason),
              "Tool execution rejected by operator policy approval.");
          continue;
        }
      }
      approved_calls.push_back(call);
      approved_indices.push_back(i);
    }
    co_return true;
  }

  pike::Task<bool> ExecuteAndCommitToolBatch() {
    std::vector<pike::tools::ToolCallRequest> batch;
    batch.reserve(streamed.tool_calls.size());
    for (const pike::ai::ToolCall& call : streamed.tool_calls) {
      batch.push_back(pike::tools::ToolCallRequest{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    streamed.Reset();

    std::vector<std::optional<pike::tools::ToolOutcome>> resolved_outcomes;
    std::vector<pike::tools::ToolCallRequest> approved_calls;
    std::vector<std::size_t> approved_indices;
    if (!(co_await EvaluateBatchPolicies(batch, resolved_outcomes,
                                         approved_calls, approved_indices))) {
      co_return false;
    }

    const bool has_mutating_approved =
        std::any_of(approved_calls.begin(), approved_calls.end(),
                    [](const pike::tools::ToolCallRequest& c) {
                      return IsMutatingToolName(c.name);
                    });
    std::string captured_baseline;
    if (has_mutating_approved && !host.Config().snapshots_dir.empty() &&
        !host.BaselineWorkspaceTree().has_value() &&
        !HasCheckpointInHistory(host.History())) {
      auto pre_tree = co_await host.CaptureWorkspaceTree(run_cancel.Token());
      if (!*alive || finished) {
        co_return false;
      }
      if (pre_tree.has_value() && pre_tree->has_value() &&
          !(*pre_tree)->empty()) {
        captured_baseline = **pre_tree;
        host.SetBaselineWorkspaceTree(captured_baseline);
      }
    }

    pike::tools::ToolBatchContext batch_ctx = host.BeginToolBatch();
    if (!approved_calls.empty()) {
      std::vector<pike::tools::ToolOutcome> executed =
          co_await host.Pipeline().ExecuteBatch(
              approved_calls, std::move(batch_ctx), run_cancel.Token());
      if (!*alive || finished) {
        co_return false;
      }
      for (std::size_t j = 0;
           j < executed.size() && j < approved_indices.size(); ++j) {
        resolved_outcomes[approved_indices[j]] = std::move(executed[j]);
      }
    }

    for (std::size_t i = 0; i < batch.size(); ++i) {
      std::optional<pike::tools::ToolOutcome>& slot = resolved_outcomes[i];
      const pike::tools::ToolOutcome outcome =
          slot.has_value()
              ? std::move(*slot)
              : MakePermissionDeniedOutcome(batch[i], "missing tool outcome");
      const std::string normalized = NormalizeOutcome(outcome);
      ToolExecutionRecord record{
          .tool_call_id = outcome.tool_call_id,
          .tool_name = outcome.name,
          .arguments_json = batch[i].arguments,
          .success = outcome.success,
          .content = normalized,
          .content_blocks = outcome.content_blocks,
          .spilled_output_path =
              outcome.spilled_output_path.value_or(std::string{}),
          .raw_byte_size = outcome.raw_byte_size > 0 ? outcome.raw_byte_size
                                                     : normalized.size(),
          .timestamp_ms = detail::NowMs(),
      };
      if (!outcome.success) {
        record.error_code =
            std::string{pike::ErrorCodeName(outcome.error.code)};
        record.error_message = outcome.error.message;
      }
      if (const pike::Status st = Commit(std::move(record)); !st.has_value()) {
        Finish(std::unexpected(st.error()));
        co_return false;
      }
    }

    std::vector<SubagentExecutionRecord> subagent_records =
        host.TakePendingSubagentRecords();
    for (SubagentExecutionRecord& sub_rec : subagent_records) {
      if (const pike::Status st = Commit(std::move(sub_rec)); !st.has_value()) {
        Finish(std::unexpected(st.error()));
        co_return false;
      }
    }

    if (has_mutating_approved && !host.Config().snapshots_dir.empty()) {
      auto post_tree = co_await host.CaptureWorkspaceTree(run_cancel.Token());
      if (!*alive || finished) {
        co_return false;
      }
      if (post_tree.has_value() && post_tree->has_value() &&
          !(*post_tree)->empty()) {
        std::string label = "post-tool-batch";
        if (!captured_baseline.empty()) {
          label += ";baseline=" + captured_baseline;
        }
        CheckpointRecord cp{
            .git_tree_sha = **post_tree,
            .label = std::move(label),
            .timestamp_ms = detail::NowMs(),
        };
        if (const pike::Status st = Commit(std::move(cp)); !st.has_value()) {
          Finish(std::unexpected(st.error()));
          co_return false;
        }
      }
    }

    std::vector<pike::ai::ToolSchema> added_tools =
        host.TakePendingToolsAdded();
    if (!added_tools.empty()) {
      RuntimeContextDeltaRecord tools_delta{
          .kind = "tool_search",
          .added_tools = std::move(added_tools),
          .timestamp_ms = detail::NowMs(),
      };
      if (const pike::Status st = Commit(std::move(tools_delta));
          !st.has_value()) {
        Finish(std::unexpected(st.error()));
        co_return false;
      }
    }
    co_return true;
  }

  pike::Task<void> RunCoroutine() {
    auto self = shared_from_this();
    (void)self;

    StagePrefixRecords();
    prompt_pending = true;

    if (!host.History().ActiveLineage().empty()) {
      const pike::Status compact_st = co_await MaybeProactiveCompact();
      if (!*alive || finished) {
        co_return;
      }
      if (!compact_st.has_value()) {
        Finish(std::unexpected(compact_st.error()));
        co_return;
      }
      StagePrefixRecords();
    }

    std::size_t turn = 1;
    bool steering_boundary = false;

    while (!finished && *alive) {
      if (IsInterruptRequested() || run_cancel.IsCancelled()) {
        Finish(
            pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
        co_return;
      }
      if (host.Config().max_turns.has_value() &&
          turn > *host.Config().max_turns) {
        Finish(pike::Fail(pike::ErrorCode::kInternal,
                          "prompt run exceeded max_turns without the model "
                          "completing the run"));
        co_return;
      }

      if (steering_boundary) {
        steering_boundary = false;
        pike::Status steer_st = pike::Ok();
        if (TryDrainQueued(PromptDelivery::kSteer, steer_st) &&
            !steer_st.has_value()) {
          Finish(std::unexpected(steer_st.error()));
          co_return;
        }
      }

      if (turn > 1) {
        const pike::Status compact_st = co_await MaybeProactiveCompact();
        if (!*alive || finished) {
          co_return;
        }
        if (!compact_st.has_value()) {
          Finish(std::unexpected(compact_st.error()));
          co_return;
        }
      }

      if (!(co_await StreamTurnWithRecovery()) || !*alive || finished) {
        co_return;
      }

      retries_used = 0;
      if (const pike::Status committed = CommitAssistantTurn(streamed);
          !committed.has_value()) {
        Finish(std::unexpected(committed.error()));
        co_return;
      }

      if (streamed.tool_calls.empty()) {
        if (HandleTurnWithoutToolCalls(turn)) {
          continue;
        }
        co_return;
      }

      if (!(co_await ExecuteAndCommitToolBatch())) {
        co_return;
      }

      steering_boundary = true;
      ++turn;
    }
  }

  void Start() {
    const std::shared_ptr<PromptRun> self = shared_from_this();
    pike::AsyncOp op = pike::StartTask(host.Loop(), RunCoroutine());
    if (!self->finished) {
      self->task_op = std::move(op);
    }
  }

  void Cancel() {
    if (finished) {
      return;
    }
    retry_cancel.Cancel();
    run_cancel.Cancel();
  }

  void AbortRetryOnly() {
    if (!finished && waiting_retry) {
      retry_aborted = true;
      retry_cancel.Cancel();
    }
  }

  void Shutdown() {
    finished = true;
    waiting_retry = false;
    retry_cancel.Cancel();
    run_cancel.Cancel();
    task_op.Cancel();
  }

  void Finish(pike::Result<pike::ai::FinishReason> result) {
    if (finished) {
      return;
    }
    finished = true;
    waiting_retry = false;

    RunFinished finish_patch{};
    std::optional<pike::Error> terminal_error{};
    if (result.has_value()) {
      finish_patch.outcome = RunOutcome::kCompleted;
      finish_patch.finish_reason = *result;
    } else {
      const pike::Error& error = result.error();
      finish_patch.outcome = ClassifyRunOutcome(error, IsInterruptRequested());
      finish_patch.error_code = std::string{ErrorCodeName(error.code)};
      finish_patch.error_message = error.message;
      terminal_error = error;
    }
    host.OnPromptRunFinished(this, std::move(terminal_error));

    // Aborted and failed turns persist stop_reason and error_message on the
    // assistant entry unless this was an empty session failing before any
    // output or committed record.
    if (!result.has_value()) {
      const bool has_partial = !streamed.text.empty() ||
                               !streamed.reasoning.empty() ||
                               !streamed.tool_calls.empty();
      if (committed_records > 0 || has_partial ||
          !host.History().entries().empty()) {
        const pike::ai::ThinkingLevel effective_thinking =
            !current_request.messages.empty() ? current_request.thinking
                                              : host.Config().thinking;
        AssistantTurnRecord failed_turn{
            .text = streamed.text,
            .text_signature = streamed.text_signature,
            .reasoning = streamed.reasoning,
            .reasoning_signature = streamed.signature,
            .provider = host.Config().provider,
            .model = host.Config().model,
            .thinking_level =
                std::string{pike::ai::ThinkingLevelName(effective_thinking)},
            .usage = streamed.usage,
            .stop_reason = std::string{PiStopReason(finish_patch.finish_reason,
                                                    finish_patch.outcome)},
            .error_message = finish_patch.error_message,
            .timestamp_ms = detail::NowMs(),
        };
        failed_turn.tool_calls.reserve(streamed.tool_calls.size());
        for (const pike::ai::ToolCall& call : streamed.tool_calls) {
          failed_turn.tool_calls.push_back(ToolCallRecord{
              .id = call.id,
              .name = call.name,
              .arguments = call.arguments,
          });
        }
        (void)Commit(ConversationRecord{std::move(failed_turn)});
      }
    }

    host.Publish(finish_patch);
  }
};

void SessionCoordinator::Impl::StartPromptRun(
    std::string_view user_prompt, std::vector<pike::ai::ImageBlock> images) {
  const std::shared_ptr<PromptRun> run = std::make_shared<PromptRun>(
      *this, std::string{user_prompt}, std::move(images));
  active_run = run;
  run->Start();
}

void SessionCoordinator::Impl::CancelActiveRun() {
  if (active_run != nullptr) {
    const std::shared_ptr<PromptRun> run = active_run;
    run->Cancel();
  }
}

void SessionCoordinator::Impl::ShutdownActiveRun() {
  if (active_run != nullptr) {
    const std::shared_ptr<PromptRun> run = std::move(active_run);
    run->Shutdown();
  }
}

void SessionCoordinator::Impl::AbortActiveRetry() {
  if (active_run != nullptr) {
    const std::shared_ptr<PromptRun> run = active_run;
    run->AbortRetryOnly();
  }
}

}  // namespace pike::session
