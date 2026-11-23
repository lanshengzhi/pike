#include "SessionCoordinatorImpl.hpp"

#include "CompactionRunner.hpp"
#include "ContextWindow.hpp"
#include "GeneratedId.hpp"
#include "PromptRunHost.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ContextFiles.hpp"
#include "ContextCompaction.hpp"
#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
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
#include <deque>
#include <functional>
#include <memory>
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

// Reactor-native flat state machine governing one admitted Prompt Run from
// initial turn through tool batches, structured recovery, context compaction,
// queued message injection, and terminal completion (ADR-0012, ADR-0007).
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
        }),
        recovery_config(NormalizeRecoveryConfig(host_ref.Config().recovery)),
        compaction(host_ref.Config().compaction) {}

  PromptRunHost& host;
  std::shared_ptr<bool> alive;
  std::string user_prompt;
  std::vector<pike::ai::ImageBlock> user_images{};

  std::vector<pike::ai::ModelMessage> transcript{};
  std::string compiled_system{};
  std::vector<pike::ai::ToolSchema> compiled_tools{};
  ConversationRecord prompt_record;
  bool prompt_pending{false};
  std::size_t committed_records{0};

  RecoveryConfig recovery_config;
  ContextCompaction compaction;
  std::uint32_t retries_used{0};
  std::uint32_t compactions_used{0};
  std::uint32_t proactive_compactions_used{0};

  std::size_t turn{0};
  bool steering_boundary{false};
  pike::ai::InferenceRequest current_request{};
  StreamedTurn streamed{};

  // Active cancellable operations.
  std::optional<pike::OpId> active_stream_op{};
  std::optional<pike::OpId> active_batch_op{};
  std::move_only_function<void()> active_compact_cancel{};
  pike::OpId active_retry_timer{0};
  pike::Error in_flight_retry_error{};
  bool waiting_retry{false};

  // Trampoline for synchronous completions (e.g. MockAdapter) so the C++ call
  // stack stays flat regardless of turn count.
  std::deque<std::move_only_function<void()>> pending_steps{};
  std::optional<SystemMessageRecord> pending_system_delta{};
  bool stepping{false};
  bool finished{false};

  bool IsInterruptRequested() const noexcept {
    return host.IsInterruptRequested();
  }

  void EnqueueStep(std::move_only_function<void()> step) {
    pending_steps.push_back(std::move(step));
    if (stepping) {
      return;
    }
    stepping = true;
    auto self = shared_from_this();
    while (!pending_steps.empty()) {
      std::move_only_function<void()> next = std::move(pending_steps.front());
      pending_steps.pop_front();
      if (!*alive || finished) {
        pending_steps.clear();
        break;
      }
      next();
    }
    stepping = false;
  }

  pike::Status CommitSingle(const ConversationRecord& record) {
    PIKE_ASSIGN_OR_RETURN(std::string id, host.CommitRecord(record));
    (void)id;
    ++committed_records;
    return pike::Ok();
  }

  pike::Status CommitPrompt() {
    if (pending_system_delta.has_value()) {
      SystemMessageRecord sys = std::move(*pending_system_delta);
      pending_system_delta.reset();
      PIKE_TRY(CommitSingle(ConversationRecord{std::move(sys)}));
    }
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

  void StageSystemPromptDelta() {
    pending_system_delta.reset();
    if (host.Config().system_prompt_sections.empty()) {
      return;
    }
    const std::vector<detail::LineageEntry> entries =
        detail::CollectLineageEntries(host.History());
    const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
    std::vector<pike::config::SystemPromptSection> previous_sections;
    if (const auto replayed =
            detail::ReplayActiveSystemMessage(entries, window);
        replayed.has_value()) {
      previous_sections.reserve(replayed->sections.size());
      for (const SystemSectionDelta& d : replayed->sections) {
        if (d.value.has_value()) {
          previous_sections.push_back(pike::config::SystemPromptSection{
              .name = d.name,
              .text = *d.value,
          });
        }
      }
    }
    const auto deltas = pike::config::DiffSystemPromptSections(
        previous_sections, host.Config().system_prompt_sections);
    if (!deltas.empty()) {
      SystemMessageRecord sys_rec;
      sys_rec.timestamp_ms = detail::NowMs();
      sys_rec.sections.reserve(deltas.size());
      for (const auto& d : deltas) {
        sys_rec.sections.push_back(SystemSectionDelta{
            .name = d.name,
            .value = d.value,
        });
      }
      pending_system_delta = std::move(sys_rec);
    }
    compiled_system = pike::config::RenderSystemPromptSections(
        host.Config().system_prompt_sections);
  }

  void Start() {
    const ContextCompiler compiler;
    pike::ai::InferenceRequest compiled = compiler.Compile(
        host.Config().system_prompt, host.History(), host.Config().model);
    transcript = std::move(compiled.messages);
    compiled_system = std::move(compiled.system);
    compiled_tools = std::move(compiled.tools);

    if (!transcript.empty()) {
      auto self = shared_from_this();
      MaybeProactiveCompact(user_prompt, [self](pike::Status st) {
        if (!st.has_value()) {
          self->Finish(std::unexpected(std::move(st.error())));
          return;
        }
        self->OnAfterInitialCompact();
      });
      return;
    }
    OnAfterInitialCompact();
  }

  void OnAfterInitialCompact() {
    // Stage incremental system-prompt section deltas AFTER any proactive
    // compaction so a compaction boundary never shadows a freshly reloaded
    // prompt section.
    StageSystemPromptDelta();
    prompt_pending = true;
    transcript.push_back(pike::ai::ModelMessage{
        .role = pike::ai::MessageRole::kUser,
        .content = user_prompt,
        .content_blocks = BuildUserContentBlocks(user_prompt, user_images),
    });
    turn = 1;
    steering_boundary = false;
    EnqueueStep([self = shared_from_this()]() { self->BeginTurn(); });
  }

  void BeginTurn() {
    if (finished) {
      return;
    }
    if (IsInterruptRequested()) {
      Finish(pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      return;
    }
    if (host.Config().max_turns.has_value() &&
        turn > *host.Config().max_turns) {
      Finish(pike::Fail(pike::ErrorCode::kInternal,
                        "prompt run exceeded max_turns without the model "
                        "completing the run"));
      return;
    }
    if (steering_boundary) {
      steering_boundary = false;
      const std::vector<QueuedPrompt> queued =
          host.TakeQueuedPrompts(PromptDelivery::kSteer);
      for (const QueuedPrompt& item : queued) {
        if (const pike::Status st = InjectQueued(item); !st.has_value()) {
          Finish(std::unexpected(st.error()));
          return;
        }
      }
    }
    retries_used = 0;

    if (turn > 1) {
      auto self = shared_from_this();
      MaybeProactiveCompact({}, [self](pike::Status st) {
        if (!st.has_value()) {
          self->Finish(std::unexpected(std::move(st.error())));
          return;
        }
        self->PrepareAndStartStream();
      });
      return;
    }
    PrepareAndStartStream();
  }

  void PrepareAndStartStream() {
    if (finished) {
      return;
    }
    current_request = pike::ai::InferenceRequest{};
    current_request.model = host.Config().model;
    current_request.system = !compiled_system.empty()
                                 ? compiled_system
                                 : host.Config().system_prompt;
    current_request.messages = transcript;
    current_request.tools = host.Pipeline().ToolSchemas();
    current_request.thinking = host.Config().thinking;
    StartModelStream();
  }

  void StartModelStream() {
    if (finished) {
      return;
    }
    streamed.Reset();
    auto self = shared_from_this();
    auto stream_completed = std::make_shared<bool>(false);
    auto started = host.Adapter().StartStream(
        current_request,
        [self](const pike::ai::StreamEvent& event) {
          if (!*self->alive || self->finished) {
            return;
          }
          self->ProjectStreamEvent(event);
          self->streamed.ApplyEvent(event);
        },
        [self, stream_completed](pike::Result<void> status) {
          if (!*self->alive || self->finished || *stream_completed) {
            return;
          }
          *stream_completed = true;
          self->active_stream_op.reset();
          self->EnqueueStep([self, st = std::move(status)]() mutable {
            self->OnStreamComplete(std::move(st));
          });
        });
    if (!started.has_value()) {
      EnqueueStep([self, err = std::move(started.error())]() mutable {
        self->OnStreamComplete(std::unexpected(std::move(err)));
      });
      return;
    }
    if (!*stream_completed && !finished) {
      active_stream_op = *started;
    }
  }

  bool TryStartQueuedPrompts(PromptDelivery delivery) {
    const std::vector<QueuedPrompt> queued = host.TakeQueuedPrompts(delivery);
    if (queued.empty()) {
      return false;
    }
    for (const QueuedPrompt& item : queued) {
      if (const pike::Status st = InjectQueued(item); !st.has_value()) {
        Finish(std::unexpected(st.error()));
        return true;
      }
    }
    ++turn;
    EnqueueStep([self = shared_from_this()]() { self->BeginTurn(); });
    return true;
  }

  void HandleStreamFailure(const pike::Error& error) {
    const RecoveryDecision decision = DecideRecovery(error);

    if (decision.action == RecoveryAction::kRetry) {
      ++retries_used;
      StartRetryBackoff(decision, error);
      return;
    }

    if (decision.action == RecoveryAction::kCompact) {
      ++compactions_used;
      host.Publish(CompactionStarted{
          .reason = "overflow",
          .error_code = std::string{ErrorCodeName(error.code)},
          .compaction_attempt = compactions_used,
      });
      auto self = shared_from_this();
      StartCompaction(
          /*force=*/true, "overflow", [self](pike::Result<bool> compacted) {
            if (!compacted.has_value()) {
              self->Finish(std::unexpected(std::move(compacted.error())));
              return;
            }
            if (!*compacted) {
              self->Finish(
                  pike::Fail(pike::ErrorCode::kInternal,
                             "context overflow left no records to summarize"));
              return;
            }
            self->current_request.messages = self->transcript;
            self->retries_used = 0;
            self->EnqueueStep([self]() { self->StartModelStream(); });
          });
      return;
    }

    Finish(std::unexpected(error));
  }

  void OnStreamComplete(pike::Result<void> status) {
    if (finished) {
      return;
    }
    if (!status.has_value()) {
      HandleStreamFailure(status.error());
      return;
    }

    retries_used = 0;
    if (const pike::Status committed = CommitAssistantTurn(streamed);
        !committed.has_value()) {
      Finish(std::unexpected(committed.error()));
      return;
    }

    if (streamed.tool_calls.empty()) {
      if (TryStartQueuedPrompts(PromptDelivery::kSteer) ||
          TryStartQueuedPrompts(PromptDelivery::kFollowUp)) {
        return;
      }
      if (const pike::Status st = CommitPrompt(); !st.has_value()) {
        Finish(std::unexpected(st.error()));
        return;
      }
      const pike::ai::FinishReason fr = streamed.finish_reason;
      streamed.Reset();
      Finish(fr);
      return;
    }

    std::vector<pike::ai::ToolCall> calls = std::move(streamed.tool_calls);
    streamed.Reset();
    StartToolBatch(calls);
  }

  void StartRetryBackoff(const RecoveryDecision& decision,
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

    if (IsInterruptRequested()) {
      Finish(std::unexpected(in_flight));
      return;
    }

    waiting_retry = true;
    in_flight_retry_error = in_flight;
    const auto retry_at = pike::EventLoop::Now() + decision.delay;
    ScheduleRetryTick(decision.attempt, retry_at, delay_ms);
  }

  void ScheduleRetryTick(std::uint32_t attempt,
                         pike::EventLoop::Deadline retry_at,
                         std::uint64_t last_remaining) {
    if (finished || !waiting_retry) {
      return;
    }
    if (IsInterruptRequested()) {
      waiting_retry = false;
      Finish(std::unexpected(in_flight_retry_error));
      return;
    }
    const auto now = pike::EventLoop::Now();
    if (now >= retry_at) {
      waiting_retry = false;
      host.Publish(RecoveryRetryStarted{.attempt = attempt});
      EnqueueStep([self = shared_from_this()]() { self->StartModelStream(); });
      return;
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

    auto self = shared_from_this();
    active_retry_timer = host.Loop().ScheduleTimerAfter(
        step, [self, attempt, retry_at, last_remaining]() {
          if (!*self->alive || self->finished || !self->waiting_retry) {
            return;
          }
          self->active_retry_timer = 0;
          if (self->IsInterruptRequested()) {
            self->waiting_retry = false;
            self->Finish(std::unexpected(self->in_flight_retry_error));
            return;
          }
          const auto after = pike::EventLoop::Now();
          std::uint64_t next_remaining = last_remaining;
          if (after < retry_at) {
            const std::uint64_t rem =
                std::min(CeilMs(retry_at - after), last_remaining);
            if (rem < last_remaining) {
              next_remaining = rem;
              self->host.Publish(RecoveryRetryCountdown{
                  .attempt = attempt,
                  .remaining_ms = rem,
              });
            }
            self->ScheduleRetryTick(attempt, retry_at, next_remaining);
            return;
          }
          if (last_remaining > 0) {
            self->host.Publish(RecoveryRetryCountdown{
                .attempt = attempt,
                .remaining_ms = 0,
            });
          }
          self->waiting_retry = false;
          self->host.Publish(RecoveryRetryStarted{.attempt = attempt});
          self->EnqueueStep([self]() { self->StartModelStream(); });
        });
  }

  void StartCompaction(
      bool force, std::string reason,
      std::move_only_function<void(pike::Result<bool>)> on_done) {
    if (const pike::Status st = CommitPrompt(); !st.has_value()) {
      on_done(std::unexpected(st.error()));
      return;
    }
    auto self = shared_from_this();
    const bool will_retry = (reason == "overflow");
    auto cancel = StartCompactionCommit(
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
        CompactionRunCallbacks{
            .is_active = [self]() { return *self->alive && !self->finished; },
            .commit =
                [self](ConversationRecord rec) {
                  return self->Commit(std::move(rec));
                },
            .publish =
                [self](ReadModelPatchPayload payload) {
                  self->host.Publish(std::move(payload));
                },
            .on_done =
                [self, cb = std::move(on_done)](
                    pike::Result<bool> compacted) mutable {
                  self->active_compact_cancel = {};
                  if (compacted.has_value() && *compacted) {
                    const ContextCompiler compiler;
                    pike::ai::InferenceRequest compiled = compiler.Compile(
                        self->host.Config().system_prompt, self->host.History(),
                        self->host.Config().model);
                    self->transcript = std::move(compiled.messages);
                    self->compiled_system = std::move(compiled.system);
                    self->compiled_tools = std::move(compiled.tools);
                    if (!self->host.Config().system_prompt_sections.empty()) {
                      self->StageSystemPromptDelta();
                    }
                  }
                  cb(std::move(compacted));
                },
        });
    if (cancel && !finished) {
      active_compact_cancel = std::move(cancel);
    }
  }

  void MaybeProactiveCompact(
      std::string_view prompt,
      std::move_only_function<void(pike::Status)> on_done) {
    if (!compaction.ProactiveEnabled() ||
        proactive_compactions_used >=
            compaction.config().max_proactive_compactions) {
      on_done(pike::Ok());
      return;
    }
    pike::ai::InferenceRequest probe;
    probe.model = host.Config().model;
    probe.system = host.Config().system_prompt;
    probe.messages = transcript;
    if (!prompt.empty()) {
      probe.messages.push_back(pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kUser,
          .content = std::string{prompt},
      });
    }
    probe.tools = host.Pipeline().ToolSchemas();
    if (!compaction.ShouldCompact(probe)) {
      on_done(pike::Ok());
      return;
    }
    host.Publish(CompactionStarted{
        .reason = "threshold",
        .error_code = {},
        .compaction_attempt = proactive_compactions_used + 1,
    });
    auto self = shared_from_this();
    StartCompaction(
        /*force=*/false, "threshold",
        [self, cb = std::move(on_done)](pike::Result<bool> compacted) mutable {
          if (!compacted.has_value()) {
            cb(std::unexpected(std::move(compacted.error())));
            return;
          }
          if (*compacted) {
            ++self->proactive_compactions_used;
          }
          cb(pike::Ok());
        });
  }

  pike::Status InjectQueued(const QueuedPrompt& queued) {
    auto blocks = BuildUserContentBlocks(queued.text, queued.images);
    transcript.push_back(pike::ai::ModelMessage{
        .role = pike::ai::MessageRole::kUser,
        .content = queued.text,
        .content_blocks = blocks,
    });
    return Commit(ConversationRecord{UserPromptRecord{
        .text = queued.text,
        .content_blocks = std::move(blocks),
    }});
  }

  pike::Status CommitAssistantTurn(StreamedTurn& turn_data) {
    pike::ai::ModelMessage assistant{
        .role = pike::ai::MessageRole::kAssistant,
        .content = turn_data.text,
    };
    turn_data.blocks.reserve(turn_data.blocks.size() +
                             turn_data.tool_calls.size());
    AssistantTurnRecord assistant_record{
        .text = turn_data.text,
        .text_signature = turn_data.text_signature,
        .reasoning = turn_data.reasoning,
        .reasoning_signature = turn_data.signature,
        .api = "openai-completions",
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
      turn_data.blocks.push_back(pike::ai::ToolUseBlock{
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
    // Match ContextCompiler: only structured turns populate `blocks`; plain
    // text turns stay as a plain `content` string so live transcripts and
    // recompiled histories share one ModelMessage shape.
    if (!turn_data.tool_calls.empty() || !turn_data.reasoning.empty() ||
        !turn_data.signature.empty() || !turn_data.text_signature.empty()) {
      assistant.blocks = std::move(turn_data.blocks);
    }
    transcript.push_back(std::move(assistant));
    return Commit(std::move(assistant_record));
  }

  void StartToolBatch(const std::vector<pike::ai::ToolCall>& tool_calls) {
    pike::tools::ToolBatchContext batch_ctx = host.BeginToolBatch();

    std::vector<pike::tools::ToolCallRequest> batch;
    batch.reserve(tool_calls.size());
    for (const pike::ai::ToolCall& call : tool_calls) {
      batch.push_back(pike::tools::ToolCallRequest{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    auto self = shared_from_this();
    auto batch_done = std::make_shared<bool>(false);
    const pike::OpId op = host.Pipeline().StartBatch(
        batch, std::move(batch_ctx),
        [self, batch_done,
         batch_copy = batch](std::vector<pike::tools::ToolOutcome> outcomes) {
          if (!*self->alive || self->finished || *batch_done) {
            return;
          }
          *batch_done = true;
          self->active_batch_op.reset();
          self->EnqueueStep([self, batch_copy,
                             out = std::move(outcomes)]() mutable {
            for (std::size_t i = 0; i < out.size(); ++i) {
              const pike::tools::ToolOutcome& outcome = out[i];
              const std::string normalized = NormalizeOutcome(outcome);
              self->transcript.push_back(pike::ai::ModelMessage{
                  .role = pike::ai::MessageRole::kTool,
                  .content = normalized,
                  .tool_call_id = outcome.tool_call_id,
                  .content_blocks = outcome.content_blocks,
              });
              ToolExecutionRecord record{
                  .tool_call_id = outcome.tool_call_id,
                  .tool_name = outcome.name,
                  .arguments_json = i < batch_copy.size()
                                        ? batch_copy[i].arguments
                                        : std::string{},
                  .success = outcome.success,
                  .content = normalized,
                  .content_blocks = outcome.content_blocks,
              };
              if (!outcome.success) {
                record.error_code =
                    std::string{pike::ErrorCodeName(outcome.error.code)};
                record.error_message = outcome.error.message;
              }
              if (const pike::Status st = self->Commit(std::move(record));
                  !st.has_value()) {
                self->Finish(std::unexpected(st.error()));
                return;
              }
              if (outcome.codemode_store_delta_json.has_value() &&
                  !outcome.codemode_store_delta_json->empty()) {
                CustomEntryRecord store_entry{
                    .custom_type = "codemode-store",
                    .data_json = *outcome.codemode_store_delta_json,
                };
                if (const pike::Status st =
                        self->Commit(std::move(store_entry));
                    !st.has_value()) {
                  self->Finish(std::unexpected(st.error()));
                  return;
                }
              }
            }
            std::vector<pike::ai::ToolSchema> added_tools =
                self->host.TakePendingToolsAdded();
            if (!added_tools.empty()) {
              SystemMessageRecord tools_delta{
                  .tools_added = std::move(added_tools),
                  .timestamp_ms = detail::NowMs(),
              };
              if (const pike::Status st = self->Commit(std::move(tools_delta));
                  !st.has_value()) {
                self->Finish(std::unexpected(st.error()));
                return;
              }
            }
            self->steering_boundary = true;
            ++self->turn;
            self->BeginTurn();
          });
        });
    if (!*batch_done && !finished) {
      active_batch_op = op;
    }
  }

  void Cancel() {
    if (finished) {
      return;
    }
    if (active_retry_timer != 0) {
      (void)host.Loop().CancelTimer(active_retry_timer);
      active_retry_timer = 0;
    }
    if (waiting_retry) {
      waiting_retry = false;
      Finish(std::unexpected(in_flight_retry_error));
      return;
    }
    if (active_compact_cancel) {
      auto cancel_fn = std::move(active_compact_cancel);
      active_compact_cancel = {};
      cancel_fn();
    }
    if (active_stream_op.has_value()) {
      const pike::OpId op = *active_stream_op;
      (void)host.Adapter().Cancel(op);
    }
    if (active_batch_op.has_value()) {
      const pike::OpId op = *active_batch_op;
      (void)host.Pipeline().Cancel(op);
    }
  }

  void Finish(pike::Result<pike::ai::FinishReason> result) {
    if (finished) {
      return;
    }
    finished = true;
    waiting_retry = false;
    if (active_retry_timer != 0) {
      (void)host.Loop().CancelTimer(active_retry_timer);
      active_retry_timer = 0;
    }
    active_compact_cancel = {};
    active_stream_op.reset();
    active_batch_op.reset();
    pending_steps.clear();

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

    // ADR-0009: Aborted and failed turns persist stopReason (derived via
    // PiStopReason) and errorMessage directly on the assistant message entry,
    // including empty-content turns, replacing the legacy RunOutcomeRecord.
    // Brand-new sessions with zero committed records and zero streamed output
    // still commit nothing so early startup/provider failures never create an
    // empty session file.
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
            .api = "openai-completions",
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
  active_run = std::make_shared<PromptRun>(*this, std::string{user_prompt},
                                           std::move(images));
  active_run->Start();
}

void SessionCoordinator::Impl::CancelActiveRun() {
  if (active_run != nullptr) {
    const std::shared_ptr<PromptRun> run = active_run;
    run->Cancel();
  }
}

void SessionCoordinator::Impl::AbortActiveRetry() {
  if (active_run != nullptr && active_run->waiting_retry) {
    const std::shared_ptr<PromptRun> run = active_run;
    if (run->active_retry_timer != 0) {
      (void)loop.CancelTimer(run->active_retry_timer);
      run->active_retry_timer = 0;
    }
    run->waiting_retry = false;
    run->Finish(std::unexpected(run->in_flight_retry_error));
  }
}

}  // namespace pike::session
