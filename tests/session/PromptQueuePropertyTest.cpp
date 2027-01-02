#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace prompt_queue_property {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using pike::config::QueueDeliveryMode;
using pike::test::property::Bound;
using pike::test::property::Property;
using pike::test::property::Rng;

constexpr std::size_t kMaxQueued = 3;

struct Op {
  enum class Kind : std::uint8_t {
    kSubmit,
    kClear,
    kInterrupt,
    kEndTurnText,  // The model answers without tool calls.
    kEndTurnTool,  // The model calls a tool, so the run continues.
    kFailTurn,     // A terminal provider error.
    kSetMode,
    kCompact,  // Another activity that ends at once: nothing to compact.
    kResume,
    kSwitchModel,
  };
  Kind kind{Kind::kSubmit};
  PromptDelivery delivery{PromptDelivery::kSteer};
  bool flag{false};  // reject_if_busy, clear_user_queue, or drain "all".
};

std::string Print(const Op& op) {
  const std::string lane =
      op.delivery == PromptDelivery::kSteer ? "steer" : "follow_up";
  switch (op.kind) {
    case Op::Kind::kSubmit:
      return "submit " + lane + (op.flag ? " reject_if_busy" : "");
    case Op::Kind::kClear:
      return "clear queued prompts";
    case Op::Kind::kInterrupt:
      return op.flag ? "interrupt, clearing the queue" : "interrupt";
    case Op::Kind::kEndTurnText:
      return "model turn ends with text";
    case Op::Kind::kEndTurnTool:
      return "model turn ends with a tool call";
    case Op::Kind::kFailTurn:
      return "model turn fails";
    case Op::Kind::kSetMode:
      return lane + " mode = " + (op.flag ? "all" : "one_at_a_time");
    case Op::Kind::kCompact:
      return "compact";
    case Op::Kind::kResume:
      return "resume_run";
    case Op::Kind::kSwitchModel:
      return "switch_model";
  }
  return {};
}

Op Generate(Rng& rng) {
  constexpr Op::Kind kKinds[] = {
      Op::Kind::kSubmit,      Op::Kind::kSubmit,      Op::Kind::kSubmit,
      Op::Kind::kSubmit,      Op::Kind::kSubmit,      Op::Kind::kEndTurnText,
      Op::Kind::kEndTurnText, Op::Kind::kEndTurnTool, Op::Kind::kEndTurnTool,
      Op::Kind::kClear,       Op::Kind::kInterrupt,   Op::Kind::kFailTurn,
      Op::Kind::kSetMode,     Op::Kind::kCompact,     Op::Kind::kResume,
      Op::Kind::kSwitchModel};
  Op op{.kind = kKinds[rng.Below(std::size(kKinds))]};
  op.delivery =
      rng.Below(2) == 0 ? PromptDelivery::kSteer : PromptDelivery::kFollowUp;
  op.flag = rng.Below(op.kind == Op::Kind::kSubmit ? 8 : 3) == 0;
  return op;
}

using Queue = std::vector<std::pair<std::string, PromptDelivery>>;

// The specification from the Prompt Queue glossary and PromptQueueTest.
struct Model {
  bool running{false};
  bool held{false};
  bool has_unfinished{false};
  std::string model{"mock-model"};
  Queue queue{};
  std::vector<std::string> delivered{};
  // The run's own prompt is committed when its first turn settles. A run
  // abandoned before that keeps it only if the session already has history.
  bool uncommitted{false};
  bool all[2]{false, false};

  // Moves the next batch of one lane into the conversation.
  bool Deliver(PromptDelivery lane) {
    const std::size_t before = delivered.size();
    for (auto it = queue.begin(); it != queue.end();) {
      if (it->second != lane) {
        ++it;
        continue;
      }
      delivered.push_back(it->first);
      it = queue.erase(it);
      if (!all[static_cast<int>(lane)]) break;
    }
    return delivered.size() != before;
  }
  // Returns the error the command must fail with.
  std::optional<ErrorCode> Submit(const std::string& text, const Op& op) {
    if (op.flag && (running || !queue.empty())) return ErrorCode::kBusy;
    if (!running) {
      // A new prompt starts a run at once; carried-over prompts stay queued.
      held = false;
      running = true;
      uncommitted = true;
      has_unfinished = true;
      delivered.push_back(text);
    } else if (queue.size() >= kMaxQueued) {
      return ErrorCode::kInvalidArgument;
    } else {
      held = false;
      queue.emplace_back(text, op.delivery);
    }
    return std::nullopt;
  }
  // Ends the run by interrupt or by a failure before any output. Returns
  // whether the run's prompt was dropped, which the
  // session must report as `last_prompt_dropped`.
  std::optional<bool> Abandon() {
    held = true;
    if (!running) return std::nullopt;
    running = false;
    const bool dropped =
        std::exchange(uncommitted, false) && delivered.size() == 1;
    if (dropped) {
      delivered.pop_back();
      has_unfinished = false;
    }
    return dropped;
  }
  std::optional<ErrorCode> Resume() {
    if (running || !has_unfinished) return ErrorCode::kInvalidArgument;
    running = true;
    uncommitted = false;
    return std::nullopt;
  }
  std::optional<ErrorCode> SwitchModel(std::string_view target) {
    if (running) return ErrorCode::kInvalidArgument;
    if (target != model && !queue.empty()) return ErrorCode::kBusy;
    model = target;
    return std::nullopt;
  }
  void EndTurn(bool tool_call) {
    uncommitted = false;
    // Steering goes in at every turn boundary; Follow-Up only when the run
    // would otherwise settle. Held input is never drained (e.g. ResumeRun).
    if (!held && Deliver(PromptDelivery::kSteer)) {
      has_unfinished = true;
      return;
    }
    if (tool_call) {
      has_unfinished = true;
      return;
    }
    if (!held && Deliver(PromptDelivery::kFollowUp)) {
      has_unfinished = true;
      return;
    }
    running = false;
    has_unfinished = false;
  }
};

// The model provider: holds the one in-flight request for the test to settle.
struct Provider {
  std::optional<MockStreamControl> stream{};
  std::vector<std::string> request{};  // User message texts.
  bool overlapped{false};

  static ModelRuntime Runtime(const std::shared_ptr<Provider>& self) {
    MockScript script;
    script.hook = [self](const InferenceRequest& r,
                         MockStreamControl control) -> MockCancelCallback {
      self->overlapped = self->overlapped || self->stream.has_value();
      self->stream = std::move(control);
      self->request.clear();
      for (const auto& m : r.messages) {
        if (m.role == MessageRole::kUser) self->request.push_back(m.content);
      }
      return [self] {
        if (auto live = std::exchange(self->stream, std::nullopt)) {
          live->finish(Fail(ErrorCode::kCancelled, "cancelled"));
        }
      };
    };
    script.models = {
        {.id = "mock-model", .name = "Mock", .provider = "mock"},
        {.id = "mock-model-b", .name = "Mock B", .provider = "mock"}};
    return ModelRuntime::CreateMock(std::move(script));
  }
};

std::vector<std::string> Conversation(const ReadModelBase& snapshot) {
  std::vector<std::string> out;
  for (const auto& r : snapshot.records) {
    if (const auto* user = std::get_if<UserPromptRecord>(r.record.get())) {
      out.push_back(user->text);
    }
  }
  return out;
}

std::string Join(const std::vector<std::string>& items) {
  std::string out = "[";
  for (const auto& item : items) out += (out.size() > 1 ? " " : "") + item;
  return out + "]";
}

std::string Join(const Queue& items) {
  std::vector<std::string> out;
  for (const auto& [text, lane] : items) {
    out.push_back(text +
                  (lane == PromptDelivery::kSteer ? ":steer" : ":follow_up"));
  }
  return Join(out);
}

std::optional<std::string> Run(EventLoop& loop, tools::ToolPipeline& pipeline,
                               const std::vector<Op>& ops) {
  const auto provider = std::make_shared<Provider>();
  auto runtime = Provider::Runtime(provider);
  SessionCoordinator::Config config{.model = "mock-model"};
  config.auto_retry_enabled = false;
  config.max_queued_prompts = kMaxQueued;
  const auto session =
      test::OpenInMemorySession(loop, runtime, pipeline, "s-property", config);
  Model model;
  int prompts = 0;
  int tool_calls = 0;
  for (std::size_t i = 0; i < ops.size(); ++i) {
    const Op& op = ops[i];
    const std::string when = "after op " + std::to_string(i + 1) + ": ";
    const std::size_t delivered_before = model.delivered.size();
    std::optional<ErrorCode> expected;
    std::optional<SessionCommand> command;
    std::optional<bool> dropped;
    switch (op.kind) {
      case Op::Kind::kSubmit: {
        const std::string text = "p" + std::to_string(++prompts);
        expected = model.Submit(text, op);
        command = SubmitPrompt{
            .prompt = text, .delivery = op.delivery, .reject_if_busy = op.flag};
        break;
      }
      case Op::Kind::kClear:
        model.queue.clear();
        command = ClearQueuedPrompts{};
        break;
      case Op::Kind::kInterrupt:
        if (op.flag) model.queue.clear();
        dropped = model.Abandon();
        command = InterruptRun{.clear_user_queue = op.flag};
        break;
      case Op::Kind::kSetMode: {
        model.all[static_cast<int>(op.delivery)] = op.flag;
        const auto mode =
            op.flag ? QueueDeliveryMode::kAll : QueueDeliveryMode::kOneAtATime;
        SetQueueMode set;
        (op.delivery == PromptDelivery::kSteer ? set.steering_mode
                                               : set.follow_up_mode) = mode;
        command = set;
        break;
      }
      case Op::Kind::kCompact:
        // It fails, and must neither start nor drop a queued prompt.
        (void)session->Submit(CompactSession{});
        break;
      case Op::Kind::kResume:
        expected = model.Resume();
        command = ResumeRun{};
        break;
      case Op::Kind::kSwitchModel: {
        const std::string_view target = op.flag ? "mock-model-b" : "mock-model";
        expected = model.SwitchModel(target);
        command = SwitchModel{.model = std::string{target}};
        break;
      }
      case Op::Kind::kEndTurnText:
      case Op::Kind::kEndTurnTool:
      case Op::Kind::kFailTurn: {
        if (!model.running) break;
        if (!provider->stream) return when + "running without a model request";
        const auto live = *std::exchange(provider->stream, std::nullopt);
        if (op.kind == Op::Kind::kFailTurn) {
          // Nothing was streamed, so this ends the run like an interrupt.
          dropped = model.Abandon();
          live.finish(Fail(ErrorCode::kInvalidArgument, "bad request"));
          break;
        }
        const bool tool = op.kind == Op::Kind::kEndTurnTool;
        model.EndTurn(tool);
        if (tool) {
          live.emit(test::MakeToolCall("c" + std::to_string(++tool_calls),
                                       "no_such_tool", "{}"));
        } else {
          live.emit(TextDelta{"answer"});
        }
        live.emit(StreamFinished{tool ? FinishReason::kToolCalls
                                      : FinishReason::kStop});
        live.finish(Ok());
        break;
      }
    }
    if (command) {
      const auto result = session->Submit(*command);
      const auto got =
          result ? std::nullopt : std::optional<ErrorCode>{result.error().code};
      if (got != expected) {
        return when + (got ? "rejected: " + result.error().message
                           : "accepted a command that must be rejected");
      }
    }

    const ReadModelBase& snapshot = session->Snapshot();
    if (dropped && snapshot.last_prompt_dropped != *dropped) {
      return when + "last_prompt_dropped is wrong";
    }
    Queue queued;
    for (const auto& q : snapshot.queued_prompts) {
      queued.emplace_back(q.text, q.delivery);
    }
    if (queued != model.queue) {
      return when + "queue is " + Join(queued) + ", expected " +
             Join(model.queue);
    }
    // A run commits its records as turns settle, so an active run may lag.
    auto conversation = Conversation(snapshot);
    const bool lagging = model.running &&
                         conversation.size() < model.delivered.size() &&
                         std::equal(conversation.begin(), conversation.end(),
                                    model.delivered.begin());
    if (!lagging && conversation != model.delivered) {
      return when + "conversation is " + Join(conversation) + ", expected " +
             Join(model.delivered);
    }
    if ((snapshot.status == SessionStatus::kRunning) != model.running) {
      return when + (model.running ? "run settled early" : "run still active");
    }
    if (provider->stream.has_value() != model.running || provider->overlapped) {
      return when + "model requests do not match the run state";
    }
    for (std::size_t d = delivered_before;
         model.running && d < model.delivered.size(); ++d) {
      if (std::ranges::none_of(provider->request, [&](const auto& content) {
            return content.find(model.delivered[d]) != std::string::npos;
          })) {
        return when + "request to the model omits " + model.delivered[d];
      }
    }
  }
  // Nothing delivered may be missing once the session is idle.
  (void)session->Submit(InterruptRun{});
  (void)model.Abandon();
  if (const auto conversation = Conversation(session->Snapshot());
      conversation != model.delivered) {
    return "after a final interrupt: conversation is " + Join(conversation) +
           ", expected " + Join(model.delivered);
  }
  return std::nullopt;
}

TEST_CASE("Property: PromptQueue delivers each prompt once and in order") {
  EventLoop loop;
  test::TempDir workspace;
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  pike::test::property::Check(Property<Op>{.generate = Generate,
                                           .run =
                                               [&](const std::vector<Op>& ops) {
                                                 return Run(loop, pipeline,
                                                            ops);
                                               },
                                           .print = Print},
                              {.runs = 200, .max_ops = 25});
}

// From a running turn with a Follow-Up already waiting, every short
// interleaving of the commands that race with turn boundaries: queueing on
// either lane, clearing, interrupting, failing.
TEST_CASE("Property: PromptQueue matches its model on every short run") {
  using K = Op::Kind;
  constexpr auto kSteer = PromptDelivery::kSteer;
  constexpr auto kFollowUp = PromptDelivery::kFollowUp;
  const std::vector<Op> alphabet{
      {.kind = K::kSubmit, .delivery = kSteer},
      {.kind = K::kSubmit, .delivery = kFollowUp},
      {.kind = K::kSubmit, .delivery = kSteer, .flag = true},
      {.kind = K::kClear},
      {.kind = K::kInterrupt},
      {.kind = K::kInterrupt, .flag = true},
      {.kind = K::kEndTurnText},
      {.kind = K::kEndTurnTool},
      {.kind = K::kFailTurn},
      {.kind = K::kCompact},
      {.kind = K::kResume},
      {.kind = K::kSwitchModel},
      {.kind = K::kSetMode, .delivery = kSteer, .flag = true}};
  EventLoop loop;
  test::TempDir workspace;
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  pike::test::property::CheckExhaustive(
      Property<Op>{.run =
                       [&](const std::vector<Op>& ops) {
                         return Run(loop, pipeline, ops);
                       },
                   .print = Print},
      // Depth 3 keeps this near 1 s: each sequence opens a session.
      alphabet, Bound{.depth = 3},
      {{.kind = K::kSubmit}, {.kind = K::kSubmit, .delivery = kFollowUp}});
}

}  // namespace prompt_queue_property
