#pragma once

#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::test {

inline std::unique_ptr<session::SessionCoordinator> OpenInMemorySession(
    EventLoop& loop, ai::ModelRuntime& models, tools::ToolPipeline& pipeline,
    std::string session_id = {},
    session::SessionCoordinator::Config config = {}) {
  auto spec = session::SessionOpenSpec::InMemory(std::move(session_id));
  spec.cwd = pipeline.WorkspaceRoot();
  auto opened = session::SessionCoordinator::Open(
      loop, models, pipeline, std::move(config), std::move(spec));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

inline std::unique_ptr<session::SessionCoordinator> OpenDurableSession(
    EventLoop& loop, ai::ModelRuntime& models, tools::ToolPipeline& pipeline,
    session::SessionOpenSpec spec,
    session::SessionCoordinator::Config config = {}) {
  if (spec.cwd.empty()) {
    spec.cwd = pipeline.WorkspaceRoot();
  }
  auto opened = session::SessionCoordinator::Open(
      loop, models, pipeline, std::move(config), std::move(spec));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

struct SessionTestFixture {
  EventLoop loop{};
  TempDir workspace{};
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  struct Run {
    Run(EventLoop& loop, tools::ToolPipeline& pipeline, ai::MockScript script,
        std::string id, session::SessionCoordinator::Config config = {})
        : models(ai::ModelRuntime::CreateMock(std::move(script))),
          owned_coordinator(OpenInMemorySession(
              loop, models, pipeline, std::move(id), std::move(config))),
          coordinator(*owned_coordinator) {}

    ai::ModelRuntime models;
    std::unique_ptr<session::SessionCoordinator> owned_coordinator;
    session::SessionCoordinator& coordinator;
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

// Concrete ModelRuntime::CreateMock wrapper powered by `MockStreamHook` so
// concurrency and interrupt tests can emit events mid-flight, suspend streams
// across turns, and settle cancelled streams without any virtual test double.
class ManualStreamRuntime {
 public:
  explicit ManualStreamRuntime(OpId first_op = 1,
                               std::string cancel_message = "stream cancelled",
                               ErrorCode cancel_code = ErrorCode::kCancelled)
      : state_(std::make_shared<State>(first_op, std::move(cancel_message),
                                       cancel_code)),
        runtime_(MakeRuntime(state_)) {}

  struct PendingStream {
    OpId op;
    ai::MockStreamControl control;
  };

  [[nodiscard]] ai::ModelRuntime& Runtime() noexcept { return runtime_; }

  void EmitEvent(OpId op, const ai::StreamEvent& event) {
    const auto it = std::ranges::find(state_->streams, op, &PendingStream::op);
    REQUIRE(it != state_->streams.end());
    if (it != state_->streams.end() && it->control.emit) {
      it->control.emit(event);
    }
  }

  void CompleteStream(OpId op, std::string reply) {
    auto pending = TakeStream(op);
    REQUIRE(pending.has_value());
    if (pending->control.emit) {
      for (const auto& event : TextTurn(std::move(reply)).events) {
        pending->control.emit(event);
      }
    }
    if (pending->control.finish) {
      pending->control.finish(Ok());
    }
  }

  [[nodiscard]] const std::vector<PendingStream>& Streams() const noexcept {
    return state_->streams;
  }
  [[nodiscard]] const std::vector<OpId>& CancelledOps() const noexcept {
    return state_->cancelled_ops;
  }
  [[nodiscard]] int StartedCount() const noexcept {
    return state_->started_count;
  }

 private:
  struct State {
    State(OpId first_op, std::string msg, ErrorCode code)
        : next_op(first_op),
          cancel_message(std::move(msg)),
          cancel_code(code) {}

    OpId next_op{1};
    std::string cancel_message{};
    ErrorCode cancel_code{ErrorCode::kCancelled};
    std::vector<PendingStream> streams{};
    std::vector<OpId> cancelled_ops{};
    int started_count{0};
  };

  static ai::ModelRuntime MakeRuntime(std::shared_ptr<State> st) {
    ai::MockScript script;
    script.hook = [st = std::move(st)](
                      const ai::InferenceRequest&,
                      ai::MockStreamControl ctrl) -> ai::MockCancelCallback {
      const OpId op = st->next_op++;
      st->streams.push_back(PendingStream{.op = op, .control = ctrl});
      ++st->started_count;
      return [st, op, finish = ctrl.finish]() {
        const auto it = std::ranges::find(st->streams, op, &PendingStream::op);
        if (it == st->streams.end()) {
          return;
        }
        st->streams.erase(it);
        st->cancelled_ops.push_back(op);
        if (finish) {
          finish(Fail(st->cancel_code, st->cancel_message));
        }
      };
    };
    return ai::ModelRuntime::CreateMock(std::move(script));
  }

  std::optional<PendingStream> TakeStream(OpId op) {
    const auto it = std::ranges::find(state_->streams, op, &PendingStream::op);
    if (it == state_->streams.end()) {
      return std::nullopt;
    }
    auto stream = std::move(*it);
    state_->streams.erase(it);
    return stream;
  }

  std::shared_ptr<State> state_;
  ai::ModelRuntime runtime_;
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

template <typename Record, typename Predicate>
const session::ReadRecord* FindRecord(const session::ReadModelBase& snapshot,
                                      Predicate matches) {
  const auto entry =
      std::ranges::find_if(snapshot.records, [&](const auto& item) {
        const auto* record = std::get_if<Record>(&item.record);
        return record != nullptr && matches(*record);
      });
  return entry == snapshot.records.end() ? nullptr : &*entry;
}

inline std::string LastAssistantText(const session::ReadModelBase& snapshot) {
  for (std::size_t i = snapshot.records.size(); i > 0; --i) {
    if (const auto* assistant = std::get_if<session::AssistantTurnRecord>(
            &snapshot.records[i - 1].record)) {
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
