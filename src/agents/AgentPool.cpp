#include "pike/agents/AgentPool.hpp"

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::agents {
namespace {

void AddUsage(pike::ai::TokenUsage& total, const pike::ai::TokenUsage& turn) {
  total.input += turn.input;
  total.output += turn.output;
  total.cache_read += turn.cache_read;
  total.cache_write += turn.cache_write;
  total.total_tokens += turn.total_tokens;
  if (turn.cache_write_1h) {
    total.cache_write_1h =
        total.cache_write_1h.value_or(0) + *turn.cache_write_1h;
  }
  if (turn.reasoning) {
    total.reasoning = total.reasoning.value_or(0) + *turn.reasoning;
  }
}

}  // namespace

struct AgentPool::Impl {
  struct Active {
    explicit Active(std::string task_id) : result{.id = std::move(task_id)} {}

    std::unique_ptr<pike::frontend::SessionChannel> channel{};
    pike::session::ReadModelSubscription subscription{};
    AgentResult result{};
    bool finished{false};
  };

  Impl(pike::EventLoop& event_loop, AgentPoolOptions pool_options)
      : loop(event_loop), options(std::move(pool_options)), lifetime(this) {
    options.max_concurrency = std::max<std::size_t>(1, options.max_concurrency);
  }

  ~Impl() {
    lifetime.Invalidate();
    active.clear();
    pending.clear();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  pike::Status Submit(AgentTask task) {
    if (task.id.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "agent task requires a non-empty id");
    }
    if (task.prompt.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "agent task '" + task.id + "' requires a prompt");
    }
    if (cancel_requested) {
      return pike::Fail(pike::ErrorCode::kCancelled,
                        "agent pool cancellation is in progress");
    }
    if (!ids.insert(task.id).second) {
      return pike::Fail(pike::ErrorCode::kAlreadyExists,
                        "duplicate agent task id '" + task.id + "'");
    }
    pending.push_back(std::move(task));
    return pike::Ok();
  }

  void StartNext() {
    AgentTask task = std::move(pending.front());
    pending.pop_front();

    auto options_for_task = options.runtime;
    options_for_task.session = pike::session::SessionOpenSpec::InMemory();
    // Shared-loop channels must not synchronously pump catalog or MCP startup:
    // doing so would drive earlier tasks while later channels are still
    // opening.
    options_for_task.prepare_exec_catalog = false;
    options_for_task.async_mcp_startup = true;
    if (!task.cwd.empty()) {
      options_for_task.session.cwd = task.cwd;
      options_for_task.resources.cwd = task.cwd;
    }
    if (!task.model.empty()) options_for_task.model_pattern = task.model;

    auto opened = pike::frontend::SessionChannel::OpenOnLoop(
        loop, std::move(options_for_task));
    if (!opened) {
      results.push_back({.id = std::move(task.id),
                         .status = AgentStatus::kError,
                         .error = opened.error().Format()});
      return;
    }

    auto slot = std::make_unique<Active>(std::move(task.id));
    slot->channel = std::move(*opened);
    Active* const raw = slot.get();
    const auto weak = lifetime.Weak();
    slot->subscription = slot->channel->Subscribe(
        [weak, raw](const pike::session::ReadModelEvent& event) {
          Impl* self = weak.Get();
          if (self == nullptr) return;
          const auto* patch =
              std::get_if<pike::session::ReadModelPatch>(&event);
          if (patch == nullptr) return;
          if (const auto* appended =
                  std::get_if<pike::session::RecordAppended>(&patch->payload)) {
            if (const auto* turn =
                    std::get_if<pike::session::AssistantTurnRecord>(
                        &appended->record)) {
              ++raw->result.turns;
              raw->result.text = turn->text;
              if (turn->usage) AddUsage(raw->result.usage, *turn->usage);
            }
            return;
          }
          const auto* finished =
              std::get_if<pike::session::RunFinished>(&patch->payload);
          if (finished == nullptr) return;
          raw->finished = true;
          raw->result.status =
              finished->outcome == pike::session::RunOutcome::kCompleted
                  ? AgentStatus::kCompleted
              : finished->outcome == pike::session::RunOutcome::kAborted
                  ? AgentStatus::kAborted
                  : AgentStatus::kError;
          raw->result.error = finished->error_message;
          if (self->drain_op != 0) self->loop.Complete(self->drain_op);
        });

    const auto submitted = slot->channel->Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = std::move(task.prompt), .reject_if_busy = true}});
    if (!submitted) {
      raw->finished = true;
      raw->result.status = AgentStatus::kError;
      raw->result.error = submitted.error().Format();
    }
    active.push_back(std::move(slot));
  }

  void StartAvailable() {
    while (!cancel_requested && !pending.empty() &&
           active.size() < options.max_concurrency) {
      StartNext();
    }
  }

  void ReapFinished() {
    for (auto& slot : active) {
      if (slot->finished) results.push_back(std::move(slot->result));
    }
    std::erase_if(active, [](const auto& slot) { return slot->finished; });
  }

  pike::Result<std::vector<AgentResult>> Drain() {
    if (draining) {
      return pike::Fail(pike::ErrorCode::kBusy,
                        "agent pool is already draining");
    }
    draining = true;
    while (true) {
      StartAvailable();
      ReapFinished();
      if (active.empty() && pending.empty()) break;

      drain_op = loop.CreateOp();
      const auto pumped = loop.RunUntil(
          drain_op, pike::EventLoop::Now() + std::chrono::hours{24});
      drain_op = 0;
      if (!pumped) {
        draining = false;
        return std::unexpected(pumped.error());
      }
      ReapFinished();
    }
    draining = false;
    cancel_requested = false;
    return std::move(results);
  }

  void CancelAll() {
    if (pending.empty() && active.empty()) return;
    cancel_requested = true;
    for (auto& task : pending) {
      results.push_back({.id = std::move(task.id),
                         .status = AgentStatus::kAborted,
                         .error = "cancelled before start"});
    }
    pending.clear();
    for (auto& slot : active) {
      if (!slot->finished) {
        (void)slot->channel->Submit(
            pike::session::SessionCommand{pike::session::InterruptRun{}});
      }
    }
    if (active.empty() && drain_op != 0) loop.Complete(drain_op);
  }

  pike::EventLoop& loop;
  AgentPoolOptions options;
  pike::LifetimeOwner<Impl> lifetime;
  std::deque<AgentTask> pending{};
  std::vector<std::unique_ptr<Active>> active{};
  std::vector<AgentResult> results{};
  std::unordered_set<std::string> ids{};
  pike::OpId drain_op{0};
  bool draining{false};
  bool cancel_requested{false};
};

AgentPool::AgentPool(pike::EventLoop& loop, AgentPoolOptions options)
    : impl_(std::make_unique<Impl>(loop, std::move(options))) {}
AgentPool::~AgentPool() = default;

pike::Status AgentPool::Submit(AgentTask task) {
  return impl_->Submit(std::move(task));
}

pike::Result<std::vector<AgentResult>> AgentPool::Drain() {
  return impl_->Drain();
}

void AgentPool::CancelAll() { impl_->CancelAll(); }

}  // namespace pike::agents
