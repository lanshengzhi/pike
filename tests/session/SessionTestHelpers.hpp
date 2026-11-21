#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/ContextCompaction.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <optional>
#include <utility>
#include <variant>

namespace pike::test {

inline pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>
CompactSync(pike::EventLoop& loop,
            const pike::session::ContextCompaction& compaction,
            const pike::session::ConversationHistory& history,
            pike::ai::ProviderAdapter& adapter,
            const pike::session::CompactionRequest& request = {},
            std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const pike::OpId done_op = loop.CreateOp();
  std::optional<
      pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>>
      result{};
  auto op = compaction.StartCompact(
      history, adapter,
      [&loop, done_op, &result](
          pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>
              res) {
        result = std::move(res);
        loop.Complete(done_op);
      },
      request);
  if (!result.has_value()) {
    const pike::Status pumped =
        loop.RunUntil(done_op, pike::EventLoop::Now() + timeout);
    if (!pumped.has_value()) {
      if (op.cancel) {
        op.cancel();
      }
      return std::unexpected(pumped.error());
    }
  }
  return result.has_value() ? std::move(*result)
                            : pike::Fail(pike::ErrorCode::kInternal,
                                         "compaction completed without result");
}

// Submits a Prompt Run and pumps the EventLoop until RunFinished arrives.
// Returns Ok() if the run ended kCompleted, or a Failure with the error code
// and message from RunFinished (or admission failure).
inline pike::Result<void> SubmitPromptAndWait(
    pike::EventLoop& loop, pike::session::SessionCoordinator& coordinator,
    const pike::session::SubmitPrompt& prompt,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const pike::OpId done_op = loop.CreateOp();
  std::optional<pike::session::RunFinished> finished{};
  [[maybe_unused]] auto sub = coordinator.Subscribe(
      0, [&loop, done_op, &finished](const pike::session::ReadModelEvent& ev) {
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&ev);
        if (patch == nullptr) {
          return;
        }
        if (const auto* rf =
                std::get_if<pike::session::RunFinished>(&patch->payload)) {
          finished = *rf;
          loop.Complete(done_op);
        }
      });

  const pike::Status admitted =
      coordinator.Submit(pike::session::SessionCommand{prompt});
  if (!admitted.has_value()) {
    loop.Complete(done_op);
    return std::unexpected(admitted.error());
  }
  if (!finished.has_value()) {
    const pike::Status pumped =
        loop.RunUntil(done_op, pike::EventLoop::Now() + timeout);
    if (!pumped.has_value()) {
      return std::unexpected(pumped.error());
    }
  }
  if (!finished.has_value()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "PromptRun ended without RunFinished");
  }
  if (finished->outcome == pike::session::RunOutcome::kCompleted) {
    return pike::Ok();
  }
  if (const auto err = coordinator.LastRunError(); err.has_value()) {
    return std::unexpected(*err);
  }
  const pike::ErrorCode code =
      pike::ErrorCodeFromName(finished->error_code) != pike::ErrorCode::kUnknown
          ? pike::ErrorCodeFromName(finished->error_code)
          : (finished->outcome == pike::session::RunOutcome::kAborted
                 ? pike::ErrorCode::kCancelled
                 : pike::ErrorCode::kInternal);
  return pike::Fail(code, finished->error_message);
}

// Submits a RunUserBash command and pumps the EventLoop until its
// UserBashRecord is committed.
inline pike::Result<void> SubmitUserBashAndWait(
    pike::EventLoop& loop, pike::session::SessionCoordinator& coordinator,
    const pike::session::RunUserBash& cmd,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const pike::OpId done_op = loop.CreateOp();
  bool committed = false;
  [[maybe_unused]] auto sub = coordinator.Subscribe(
      0, [&loop, done_op, &committed](const pike::session::ReadModelEvent& ev) {
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&ev);
        if (patch == nullptr) {
          return;
        }
        if (const auto* appended =
                std::get_if<pike::session::RecordAppended>(&patch->payload)) {
          if (std::holds_alternative<pike::session::UserBashRecord>(
                  appended->record)) {
            committed = true;
            loop.Complete(done_op);
          }
        }
      });

  const pike::Status admitted =
      coordinator.Submit(pike::session::SessionCommand{cmd});
  if (!admitted.has_value()) {
    loop.Complete(done_op);
    return std::unexpected(admitted.error());
  }
  if (!committed) {
    const pike::Status pumped =
        loop.RunUntil(done_op, pike::EventLoop::Now() + timeout);
    if (!pumped.has_value()) {
      return std::unexpected(pumped.error());
    }
  }
  return pike::Ok();
}

}  // namespace pike::test
