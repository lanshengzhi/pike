#include "CompactionRunner.hpp"

#include "ContextCompiler.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace pike::session {

pike::Task<pike::Result<bool>> RunCompactionCommit(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRunSpec spec,
    std::function<bool()> is_active,
    std::move_only_function<pike::Status(ConversationRecord)> commit,
    std::function<void(ReadModelPatchPayload)> publish,
    pike::CancelToken token) {
  const ContextCompaction compaction{config};
  const std::string model_name = spec.model;
  const std::string system_prompt = spec.system_prompt;
  const std::string reason = spec.reason;
  const bool will_retry = spec.will_retry_on_success;
  std::string empty_err = std::move(spec.nothing_to_compact_error);

  CompactionRequest request{
      .model = std::move(spec.model),
      .custom_instructions = std::move(spec.custom_instructions),
      .force = spec.force,
      .summarizer = std::move(spec.summarizer),
  };

  auto boundary =
      co_await compaction.Compact(history, adapter, std::move(request), token);

  if (is_active && !is_active()) {
    co_return false;
  }

  if (!boundary.has_value()) {
    const bool aborted = boundary.error().code == pike::ErrorCode::kCancelled;
    publish(CompactionFinished{
        .reason = reason,
        .success = false,
        .aborted = aborted,
        .will_retry = false,
        .error_message = boundary.error().message,
    });
    co_return std::unexpected(std::move(boundary.error()));
  }

  if (!boundary->has_value()) {
    publish(CompactionFinished{
        .reason = reason,
        .success = false,
        .aborted = false,
        .will_retry = false,
        .error_message = empty_err,
    });
    if (!empty_err.empty()) {
      co_return pike::Fail(pike::ErrorCode::kInvalidArgument,
                           std::move(empty_err));
    }
    co_return false;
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
  const pike::Status committed = commit(ConversationRecord{std::move(rec)});
  if (is_active && !is_active()) {
    co_return committed.has_value()
        ? pike::Result<bool>{false}
        : pike::Result<bool>{std::unexpected(committed.error())};
  }
  if (!committed.has_value()) {
    publish(CompactionFinished{
        .reason = reason,
        .success = false,
        .aborted = false,
        .will_retry = false,
        .error_message = committed.error().message,
    });
    co_return std::unexpected(committed.error());
  }

  const ContextCompiler compiler;
  const ContextCompiler::Options compile_opts{
      .mask_stale_tool_outputs = true,
      .keep_recent_tokens = compaction.config().keep_recent_tokens,
      .observation_mask_step_tokens =
          compaction.config().observation_mask_step_tokens,
      .token_estimator = compaction.config().token_estimator,
  };
  const pike::ai::InferenceRequest rebuilt =
      compiler.Compile(system_prompt, history, model_name, compile_opts);
  finished_patch.estimated_tokens_after =
      static_cast<std::int64_t>(compaction.EstimateRequestTokens(rebuilt));

  publish(std::move(finished_patch));
  co_return true;
}

}  // namespace pike::session
