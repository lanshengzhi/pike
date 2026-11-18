#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/CompactionPlanner.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/RecoveryPolicy.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

class EventLoop;

}  // namespace pike

namespace pike::ai {

class ProviderAdapter;

}  // namespace pike::ai

namespace pike::tools {

class ToolPipeline;

}  // namespace pike::tools

namespace pike::session {

class ConversationHistory;

// One queued user message injected into the model loop of a Prompt Run, in
// injection order. `turn` is the 1-based model request the message was
// injected before.
struct InjectedPrompt {
  std::string text{};
  PromptDelivery delivery{PromptDelivery::kSteer};
  std::size_t turn{0};
  bool operator==(const InjectedPrompt&) const = default;
};

// Outcome of one completed Turn Engine run: the final assistant text plus
// the model-visible transcript built across every turn.
struct TurnResult {
  std::string assistant_text{};
  std::size_t turns{0};
  // Structured stop reason of the final assistant turn. Print Mode uses this
  // to distinguish a normal completion from an output-token truncation
  // without re-parsing stream events or guessing from text length.
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  std::vector<pike::ai::ModelMessage> transcript{};
  // Only the records produced by this run, in commit order. A resumed run's
  // pre-existing history is not repeated here.
  std::vector<ConversationRecord> new_records{};
  // Queued Steering/Follow-Up messages delivered inside this run. A successful
  // run ends at the settle boundary where both queues were empty; anything a
  // frontend queues afterwards, and anything still pending after an
  // abort/failure, stays in the Read Model queue for the next run.
  std::vector<InjectedPrompt> injected{};
};

// Deterministic state machine driving one round of model streaming and its
// resulting batch of tool executions within a Prompt Run (see GLOSSARY.md
// "Turn Engine"). Runs the multi-turn agent loop: stream one assistant turn
// through the Provider Adapter, feed any requested tool calls through the
// five-stage Tool Pipeline, append the normalized outcomes to the transcript,
// and repeat until the model answers without tool calls. Tool failures are
// structured outcomes fed back to the model; they never abort the run.
// Adapter stream errors propagate as the Result's terminal error.
//
// One TurnEngine::Run/RunWithHistory invocation is one Prompt Run: it owns the
// structured RecoveryPolicy state (retry budget and compaction budget), the
// timer-backed retry wait, and the CompactionPlanner summarization that
// continues the same run after a context overflow. CompactionPlanner::Config
// also supplies the proactive context-window threshold: when a model runtime
// fills context_window_tokens, the engine compacts before the first request
// and again after tool results whenever the projected request crosses
// context_window_tokens - reserve_tokens.
//
// A run also owns the injection boundaries for queued user messages, so a
// message submitted while the agent works does not require a second run:
//  - steering is injected after the current assistant response and all of its
//    tool calls complete, before the next model request;
//  - follow-up is injected only when the run would otherwise settle, i.e. no
//    tool work, no steering, and the model just answered without tool calls.
// The run settles only when both classes are empty.
//
// pike_ai stays free of session concepts (ADR-0004): the transcript is a
// plain model-message list, and ConversationRecord persistence is layered on
// top in T09.
class TurnEngine {
 public:
  struct Config {
    std::string system_prompt{};
    std::string model{};
    // Optional safety bound on model requests per run. Empty (the default)
    // sets no bound: long tool chains and queued-message continuations are
    // legitimate, and the user can always interrupt. When set, every model
    // request counts (including those that carry an injected queued message)
    // and exceeding the bound fails kInternal.
    std::optional<std::size_t> max_turns{};
    // Unified thinking level for every model request in this run.
    pike::ai::ThinkingLevel thinking{pike::ai::ThinkingLevel::kOff};
    // Structured retry/compaction budgets and reactor backoff policy.
    RecoveryPolicy::Config recovery{};
    CompactionPlanner::Config compaction{};
    // Optional summarizer override (tests or a custom policy). Empty uses
    // SummarizeWithProvider through the same Provider Adapter.
    CompactionSummarizer summarizer{};
    // Polled at two boundaries so an interrupt command can end the run
    // deterministically: while waiting for a retry timer (ending the backoff
    // without waiting out the delay), and at the top of every turn iteration
    // before the next model request, where an interrupt that landed during
    // tool work ends the run aborted with those tool results already
    // recorded (ADR-0007).
    std::function<bool()> cancellation_requested{};
    // Polled at the model loop's injection boundaries for queued user
    // messages: steering before every model request that follows tool work,
    // follow-up only when the run would otherwise settle. Empty accepts none.
    // Exactly one message is delivered per boundary (default one-at-a-time).
    PromptIntake prompt_intake{};
  };

  // Observation hook for streaming frontends (e.g. Print Mode prints
  // TextDeltas as they arrive). Invoked synchronously on the reactor thread.
  using EventObserver = std::function<void(const pike::ai::StreamEvent&)>;
  // Invoked synchronously for every Conversation Record as soon as it is
  // produced, before the run continues. The Session Coordinator commits each
  // record to the journal here, so a crash mid-run never loses records that
  // were already produced. Returns the committed record identity, or an empty
  // id when the host does not persist (detached in-memory runs).
  using RecordObserver =
      std::function<pike::Result<std::string>(const ConversationRecord&)>;

  TurnEngine(pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
             pike::tools::ToolPipeline& pipeline, Config config);
  ~TurnEngine();
  TurnEngine(const TurnEngine&) = delete;
  TurnEngine& operator=(const TurnEngine&) = delete;
  TurnEngine(TurnEngine&&) = delete;
  TurnEngine& operator=(TurnEngine&&) = delete;

  [[nodiscard]] pike::Result<TurnResult> Run(std::string_view user_prompt,
                                             EventObserver observer = {},
                                             RecordObserver record_observer = {},
                                             RecoveryObserver recovery_observer = {});

  // Resumes a Prompt Run from an already-persisted branch lineage. The
  // history is compiled by the Context Compiler and prepended to the model
  // transcript; only newly produced records appear in TurnResult.
  [[nodiscard]] pike::Result<TurnResult> RunWithHistory(
      std::span<const ConversationRecord> history, std::string_view user_prompt,
      EventObserver observer = {}, RecordObserver record_observer = {},
      RecoveryObserver recovery_observer = {});

  // Structural lineage overload: compiles the Conversation History's active
  // branch directly (including resume/fork cursor state) instead of a
  // detached span snapshot.
  [[nodiscard]] pike::Result<TurnResult> RunWithHistory(
      const ConversationHistory& history, std::string_view user_prompt,
      EventObserver observer = {}, RecordObserver record_observer = {},
      RecoveryObserver recovery_observer = {});

 private:
  [[nodiscard]] pike::Result<TurnResult> RunImpl(
      std::vector<pike::ai::ModelMessage> transcript,
      std::vector<ConversationRecord> context_records,
      std::vector<std::string> context_ids, std::string_view user_prompt,
      EventObserver observer, RecordObserver record_observer,
      RecoveryObserver recovery_observer);

  pike::EventLoop& loop_;
  pike::ai::ProviderAdapter& adapter_;
  pike::tools::ToolPipeline& pipeline_;
  Config config_;
};

}  // namespace pike::session
