#include "CompactionRunner.hpp"

#include "ContextCompiler.hpp"

#include <coroutine>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace pike::session {

std::move_only_function<void()> StartCompactionCommit(
    const CompactionConfig& config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
    CompactionRunCallbacks callbacks) {
  const ContextCompaction compaction{config};
  const ConversationHistory* history_ptr = &history;
  std::string model_name = spec.model;
  auto done = std::make_shared<bool>(false);

  CompactionRequest request{
      .model = std::move(spec.model),
      .custom_instructions = std::move(spec.custom_instructions),
      .force = spec.force,
      .summarizer = std::move(spec.summarizer),
  };

  pike::AsyncOp op = compaction.StartCompact(
      history, adapter,
      [done, compaction, history_ptr, model_name = std::move(model_name),
       reason = std::move(spec.reason), will_retry = spec.will_retry_on_success,
       empty_err = std::move(spec.nothing_to_compact_error),
       cb = std::move(callbacks)](
          pike::Result<std::optional<CompactionBoundaryRecord>>
              boundary) mutable {
        if (*done || (cb.is_active && !cb.is_active())) {
          return;
        }
        *done = true;

        if (!boundary.has_value()) {
          const bool aborted =
              boundary.error().code == pike::ErrorCode::kCancelled;
          cb.publish(CompactionFinished{
              .reason = reason,
              .success = false,
              .aborted = aborted,
              .will_retry = false,
              .error_message = boundary.error().message,
          });
          cb.on_done(std::unexpected(std::move(boundary.error())));
          return;
        }

        if (!boundary->has_value()) {
          cb.publish(CompactionFinished{
              .reason = reason,
              .success = false,
              .aborted = false,
              .will_retry = false,
              .error_message = empty_err,
          });
          if (!empty_err.empty()) {
            cb.on_done(pike::Fail(pike::ErrorCode::kInvalidArgument,
                                  std::move(empty_err)));
          } else {
            cb.on_done(false);
          }
          return;
        }

        CompactionBoundaryRecord rec = std::move(**boundary);
        CompactionFinished finished_patch{
            .reason = reason,
            .success = true,
            .aborted = false,
            .will_retry = will_retry,
            .summary = rec.summary,
            .first_kept_record_id = rec.first_kept_record_id,
            .tokens_before = rec.tokens_before,
            .usage = rec.usage,
            .details_json = rec.details_json,
        };
        if (const pike::Status committed =
                cb.commit(ConversationRecord{std::move(rec)});
            !committed.has_value()) {
          cb.publish(CompactionFinished{
              .reason = reason,
              .success = false,
              .aborted = false,
              .will_retry = false,
              .error_message = committed.error().message,
          });
          cb.on_done(std::unexpected(committed.error()));
          return;
        }

        if (!cb.is_active || cb.is_active()) {
          const ContextCompiler compiler;
          const pike::ai::InferenceRequest rebuilt =
              compiler.Compile("", *history_ptr, model_name);
          finished_patch.estimated_tokens_after = static_cast<std::int64_t>(
              compaction.EstimateRequestTokens(rebuilt));
        }

        cb.publish(std::move(finished_patch));
        cb.on_done(true);
      },
      request);

  if (*done) {
    return {};
  }
  return std::move(op.cancel);
}

namespace {

class CompactionAwaiter {
 public:
  CompactionAwaiter(
      CompactionConfig config, const ConversationHistory& history,
      pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
      std::function<bool()> is_active,
      std::move_only_function<pike::Status(ConversationRecord)> commit,
      std::function<void(ReadModelPatchPayload)> publish,
      pike::CancelToken token)
      : config_(std::move(config)),
        history_(history),
        adapter_(adapter),
        spec_(std::move(spec)),
        is_active_(std::move(is_active)),
        commit_(std::move(commit)),
        publish_(std::move(publish)),
        token_(std::move(token)) {}

  CompactionAwaiter(const CompactionAwaiter&) = delete;
  CompactionAwaiter& operator=(const CompactionAwaiter&) = delete;
  CompactionAwaiter(CompactionAwaiter&&) = delete;
  CompactionAwaiter& operator=(CompactionAwaiter&&) = delete;

  ~CompactionAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr && !state_->completed) {
      state_->detached = true;
      if (state_->cancel_fn) {
        auto fn = std::move(state_->cancel_fn);
        state_->cancel_fn = {};
        fn();
      }
    }
  }

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      immediate_ =
          pike::Fail(pike::ErrorCode::kCancelled, "compaction cancelled");
      return true;
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto state = std::make_shared<SharedState>();
    state->awaiting = awaiting;
    state->suspending = true;
    state_ = state;

    auto cancel_fn = StartCompactionCommit(
        config_, history_, adapter_, std::move(spec_),
        CompactionRunCallbacks{
            .is_active =
                [state, active = std::move(is_active_)]() {
                  return !state->detached && (!active || active());
                },
            .commit = std::move(commit_),
            .publish = std::move(publish_),
            .on_done =
                [state](pike::Result<bool> res) {
                  if (state->completed) {
                    return;
                  }
                  state->completed = true;
                  state->result = std::move(res);
                  if (!state->suspending && !state->detached &&
                      state->awaiting) {
                    const auto h = state->awaiting;
                    state->awaiting = {};
                    h.resume();
                  }
                },
        });

    state->suspending = false;
    if (state->completed) {
      return false;
    }

    state->cancel_fn = std::move(cancel_fn);
    cancel_reg_ = token_.OnCancel([state]() {
      if (state->completed || state->detached) {
        return;
      }
      if (state->cancel_fn) {
        auto fn = std::move(state->cancel_fn);
        state->cancel_fn = {};
        fn();
      }
      if (!state->completed) {
        state->completed = true;
        state->result =
            pike::Fail(pike::ErrorCode::kCancelled, "compaction cancelled");
        if (!state->suspending && !state->detached && state->awaiting) {
          const auto h = state->awaiting;
          state->awaiting = {};
          h.resume();
        }
      }
    });
    if (state->completed) {
      cancel_reg_.Reset();
      return false;
    }
    return true;
  }

  [[nodiscard]] pike::Result<bool> await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      return std::move(state_->result);
    }
    return std::move(immediate_);
  }

 private:
  struct SharedState {
    std::coroutine_handle<> awaiting{};
    pike::Result<bool> result{false};
    std::move_only_function<void()> cancel_fn{};
    bool suspending{false};
    bool completed{false};
    bool detached{false};
  };

  CompactionConfig config_;
  const ConversationHistory& history_;
  pike::ai::ProviderAdapter& adapter_;
  CompactionRunSpec spec_;
  std::function<bool()> is_active_;
  std::move_only_function<pike::Status(ConversationRecord)> commit_;
  std::function<void(ReadModelPatchPayload)> publish_;
  pike::CancelToken token_;
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<SharedState> state_{};
  pike::Result<bool> immediate_{false};
};

}  // namespace

pike::Task<pike::Result<bool>> RunCompactionCommit(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
    std::function<bool()> is_active,
    std::move_only_function<pike::Status(ConversationRecord)> commit,
    std::function<void(ReadModelPatchPayload)> publish,
    pike::CancelToken token) {
  co_return co_await CompactionAwaiter{std::move(config),
                                       history,
                                       adapter,
                                       std::move(spec),
                                       std::move(is_active),
                                       std::move(commit),
                                       std::move(publish),
                                       std::move(token)};
}

}  // namespace pike::session
