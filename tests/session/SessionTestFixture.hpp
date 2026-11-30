#pragma once

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "TestUtils.hpp"
#include "pike/tools/ToolPipeline.hpp"
#include "ContextCompaction.hpp"
#include "ConversationHistory.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <string_view>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace pike::test {

struct SessionTestFixture {
  EventLoop loop{};
  TempDir workspace{};
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  struct Run {
    Run(EventLoop& loop, tools::ToolPipeline& pipeline, ai::MockScript script,
        std::string id, session::SessionCoordinator::Config config = {})
        : adapter(std::move(script)),
          history(std::move(id)),
          coordinator(loop, adapter, pipeline, history, std::move(config)) {}

    ai::MockAdapter adapter;
    session::ConversationHistory history;
    session::SessionCoordinator coordinator;
  };
};

inline ai::MockTurn TextTurn(std::string text) {
  return {.events = {ai::TextDelta{.text = std::move(text)},
                     ai::StreamFinished{.reason = ai::FinishReason::kStop}}};
}

inline ai::MockTurn ToolTurn(std::vector<ai::StreamEvent> events) {
  events.emplace_back(
      ai::StreamFinished{.reason = ai::FinishReason::kToolCalls});
  return {.events = std::move(events)};
}

inline ai::ToolCall BashCall(std::string id, std::string command) {
  return {.index = 0,
          .id = std::move(id),
          .name = "bash",
          .arguments = "{\"command\":\"" + command + "\"}"};
}

class HookedMockAdapter final : public ai::ProviderAdapter {
 public:
  explicit HookedMockAdapter(ai::MockScript script)
      : mock_(std::move(script)) {}

  std::function<void(std::size_t)> before_stream;
  std::function<Status(std::string_view)> validate_model;
  std::function<std::optional<ai::ModelInfo>(std::string_view)> resolve_model;

  Result<OpId> StartStream(const ai::InferenceRequest& request,
                           EventCallback emit,
                           CompletionCallback done) override {
    if (before_stream) {
      before_stream(mock_.Requests().size());
    }
    return mock_.StartStream(request, std::move(emit), std::move(done));
  }

  Status ValidateModel(std::string_view model) const override {
    return validate_model ? validate_model(model) : mock_.ValidateModel(model);
  }

  std::optional<ai::ModelInfo> ResolveModel(
      std::string_view model) const override {
    return resolve_model ? resolve_model(model) : mock_.ResolveModel(model);
  }

  const auto& Requests() const { return mock_.Requests(); }

 private:
  ai::MockAdapter mock_;
};

class ManualStreamAdapter final : public ai::ProviderAdapter {
 public:
  explicit ManualStreamAdapter(OpId first_op = 1,
                               std::string cancel_message = "stream cancelled")
      : next_op_(first_op), cancel_message_(std::move(cancel_message)) {}

  struct PendingStream {
    OpId op;
    EventCallback emit;
    CompletionCallback done;
  };

  Result<OpId> StartStream(const ai::InferenceRequest&, EventCallback emit,
                           CompletionCallback done) override {
    const OpId op = next_op_++;
    streams.push_back({op, std::move(emit), std::move(done)});
    ++started_count;
    return op;
  }

  bool Cancel(OpId op) override {
    auto pending = TakeStream(op);
    if (!pending.has_value()) {
      return false;
    }
    cancelled_ops.push_back(op);
    if (pending->done) {
      pending->done(Fail(ErrorCode::kCancelled, cancel_message_));
    }
    return true;
  }

  void CompleteStream(OpId op, std::string reply) {
    auto pending = TakeStream(op);
    REQUIRE(pending.has_value());
    if (pending->emit) {
      for (const auto& event : TextTurn(std::move(reply)).events) {
        pending->emit(event);
      }
    }
    if (pending->done) {
      pending->done(Ok());
    }
  }

  std::vector<PendingStream> streams;
  std::vector<OpId> cancelled_ops;
  int started_count{0};

 private:
  std::optional<PendingStream> TakeStream(OpId op) {
    const auto it = std::ranges::find(streams, op, &PendingStream::op);
    if (it == streams.end()) {
      return std::nullopt;
    }
    auto stream = std::move(*it);
    streams.erase(it);
    return stream;
  }

  OpId next_op_;
  std::string cancel_message_;
};

struct CapturedStream {
  session::ReadModelBase initial{};
  std::vector<session::ReadModelPatch> patches{};
  bool saw_base{false};
};

class StreamRecorder {
 public:
  StreamRecorder() = default;
  explicit StreamRecorder(
      session::SessionCoordinator& coordinator,
      std::function<void(const session::ReadModelEvent&)> on_event = {})
      : state_(std::make_shared<CapturedStream>()) {
    auto state = state_;
    sub_ = coordinator.Subscribe(
        [state = std::move(state),
         cb = std::move(on_event)](const session::ReadModelEvent& ev) {
          if (const auto* base = std::get_if<session::ReadModelBase>(&ev)) {
            state->initial = *base;
            state->saw_base = true;
          } else {
            state->patches.push_back(std::get<session::ReadModelPatch>(ev));
          }
          if (cb) {
            cb(ev);
          }
        });
  }

  [[nodiscard]] const CapturedStream& Captured() const { return *state_; }
  void Reset() noexcept { sub_.Reset(); }

 private:
  std::shared_ptr<CapturedStream> state_{};
  session::ReadModelSubscription sub_{};
};

template <typename Patch>
std::size_t CountPatches(const std::vector<session::ReadModelPatch>& patches) {
  return static_cast<std::size_t>(
      std::ranges::count_if(patches, [](const auto& patch) {
        return std::holds_alternative<Patch>(patch.payload);
      }));
}

inline std::string LastAssistantText(
    const session::ConversationHistory& history) {
  const auto records = history.ActiveRecords();
  for (std::size_t i = records.size(); i > 0; --i) {
    if (const auto* assistant =
            std::get_if<session::AssistantTurnRecord>(&records[i - 1])) {
      return assistant->text;
    }
  }
  return {};
}

inline std::vector<session::CompactionBoundaryRecord> Boundaries(
    const session::ReadModelBase& snapshot) {
  std::vector<session::CompactionBoundaryRecord> boundaries;
  for (const auto& record : snapshot.records) {
    if (const auto* boundary =
            std::get_if<session::CompactionBoundaryRecord>(&record.record)) {
      boundaries.push_back(*boundary);
    }
  }
  return boundaries;
}

inline std::string AppendRecord(session::ConversationHistory& history,
                                session::ConversationRecord record) {
  auto id = history.Append(std::move(record));
  REQUIRE(id.has_value());
  return std::move(*id);
}

inline pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>
CompactSync(pike::EventLoop& loop,
            const pike::session::ContextCompaction& compaction,
            const pike::session::ConversationHistory& history,
            pike::ai::ProviderAdapter& adapter,
            pike::session::CompactionRequest request = {},
            std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  const pike::OpId done_op = loop.CreateOp();
  std::optional<
      pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>>
      result{};
  auto op = pike::StartTask(
      loop, compaction.Compact(history, adapter, std::move(request)),
      [&loop, done_op, &result](
          pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>
              res) {
        result = std::move(res);
        loop.Complete(done_op);
      });
  if (!result.has_value()) {
    const pike::Status pumped =
        loop.RunUntil(done_op, pike::EventLoop::Now() + timeout);
    if (!pumped.has_value()) {
      op.Cancel();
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
      [&loop, done_op, &finished](const pike::session::ReadModelEvent& ev) {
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
      [&loop, done_op, &committed](const pike::session::ReadModelEvent& ev) {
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
