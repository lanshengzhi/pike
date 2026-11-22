#include "CompactionRunner.hpp"

#include <memory>
#include <optional>
#include <utility>

namespace pike::session {

std::move_only_function<void()> StartCompactionCommit(
    const CompactionConfig& config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
    CompactionRunCallbacks callbacks) {
  const ContextCompaction compaction{config};
  auto done = std::make_shared<bool>(false);

  CompactionRequest request{
      .model = std::move(spec.model),
      .custom_instructions = std::move(spec.custom_instructions),
      .force = spec.force,
      .summarizer = std::move(spec.summarizer),
  };

  pike::AsyncOp op = compaction.StartCompact(
      history, adapter,
      [done, reason = std::move(spec.reason),
       will_retry = spec.will_retry_on_success,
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

        cb.publish(std::move(finished_patch));
        cb.on_done(true);
      },
      request);

  if (*done) {
    return {};
  }
  return std::move(op.cancel);
}

}  // namespace pike::session
