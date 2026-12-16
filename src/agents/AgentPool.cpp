#include "pike/agents/AgentPool.hpp"

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/ExecutionPolicy.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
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

std::string_view AgentStatusLabel(AgentStatus status) noexcept {
  switch (status) {
    case AgentStatus::kCompleted:
      return "completed";
    case AgentStatus::kError:
      return "error";
    case AgentStatus::kAborted:
      return "aborted";
  }
  return "error";
}

bool IsAllowedReadOnlyTool(std::string_view name) noexcept {
  return name == "read" || name == "grep" || name == "find";
}

std::string TruncateExploreBody(std::string_view text, std::size_t max_chars) {
  if (max_chars == 0U) return {};
  if (text.size() <= max_chars) return std::string{text};
  const std::string_view suffix = max_chars >= 32U
                                      ? std::string_view{"... [truncated]"}
                                      : std::string_view{"..."};
  if (max_chars <= suffix.size()) {
    std::size_t keep = max_chars;
    while (keep > 0U &&
           (static_cast<unsigned char>(text[keep]) & 0xC0U) == 0x80U) {
      --keep;
    }
    return std::string{text.substr(0, keep)};
  }
  std::size_t keep = max_chars - suffix.size();
  while (keep > 0U &&
         (static_cast<unsigned char>(text[keep]) & 0xC0U) == 0x80U) {
    --keep;
  }
  std::string out;
  out.reserve(keep + suffix.size());
  out.append(text.substr(0, keep));
  out.append(suffix);
  return out;
}

std::string BuildBranchSummaryBody(const ExploreBranchResult& branch) {
  const std::string_view trimmed_text = pike::TrimAscii(branch.text);
  const std::string_view trimmed_error = pike::TrimAscii(branch.error);
  if (branch.status == AgentStatus::kCompleted) {
    return trimmed_text.empty() ? std::string{"(no output)"}
                                : std::string{trimmed_text};
  }
  if (!trimmed_error.empty()) {
    std::string body = "error: " + std::string{trimmed_error};
    if (!trimmed_text.empty()) {
      body.push_back('\n');
      body.append(trimmed_text);
    }
    return body;
  }
  if (!trimmed_text.empty()) return std::string{trimmed_text};
  return std::string{AgentStatusLabel(branch.status)};
}

}  // namespace

std::string FormatExploreSummary(const ExploreReport& report,
                                 std::size_t max_chars_per_branch) {
  if (report.branches.empty()) {
    return "Explore summary: 0/0 completed.\n";
  }

  std::string out = "Explore summary (" +
                    std::to_string(report.completed_count) + "/" +
                    std::to_string(report.branches.size()) + " completed";
  if (report.error_count > 0U) {
    out += ", " + std::to_string(report.error_count) + " failed";
  }
  if (report.aborted_count > 0U) {
    out += ", " + std::to_string(report.aborted_count) + " aborted";
  }
  out += "):\n";

  for (std::size_t i = 0; i < report.branches.size(); ++i) {
    const ExploreBranchResult& branch = report.branches[i];
    const std::string label =
        branch.id.empty() ? ("branch-" + std::to_string(i + 1)) : branch.id;
    out += "- [" + label + "] " + std::string{AgentStatusLabel(branch.status)} +
           " (turns=" + std::to_string(branch.turns) + ")";
    const std::string body = TruncateExploreBody(BuildBranchSummaryBody(branch),
                                                 max_chars_per_branch);
    if (body.empty()) {
      out.push_back('\n');
    } else {
      out += ":\n" + body + "\n";
    }
  }
  return out;
}

struct AgentPool::Impl {
  enum class WarmState : std::uint8_t {
    kCold = 0,
    kWarming,
    kWarm,
  };

  struct QueuedExplore {
    std::size_t index{0};
    ExploreTask task{};
  };

  struct Active {
    Active(std::string task_id, std::string group,
           std::optional<std::size_t> branch_idx = std::nullopt,
           std::uint32_t turn_limit = 0)
        : result{.id = std::move(task_id)},
          warm_group(std::move(group)),
          explore_index(branch_idx),
          max_turns(turn_limit) {}

    AgentResult result{};
    std::vector<std::string> active_tools{};
    std::string warm_group{};
    std::optional<std::size_t> explore_index{};
    std::uint32_t max_turns{0};
    bool timed_out{false};
    bool hit_turn_limit{false};
    bool finished{false};
    std::unique_ptr<pike::frontend::SessionChannel> channel{};
    pike::session::ReadModelSubscription subscription{};
    pike::ScopedLoopTimer branch_timer{};
  };

  Impl(pike::EventLoop& event_loop, AgentPoolOptions pool_options)
      : loop(event_loop), options(std::move(pool_options)), lifetime(this) {
    options.max_concurrency = std::max<std::size_t>(1, options.max_concurrency);
  }

  ~Impl() {
    lifetime.Invalidate();
    warm_timers.clear();
    active.clear();
    pending.clear();
    explore_pending.clear();
    if (async_explore_active) {
      async_explore_active = false;
      draining = false;
      active_explore_options = nullptr;
      active_explore_options_storage.reset();
      explore_results.clear();
      const pike::OpId op = std::exchange(async_explore_op, 0);
      auto cb = std::move(async_explore_on_complete);
      async_explore_on_complete = {};
      if (op != 0) loop.Complete(op);
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled,
                      "agent pool destroyed before fan-out completed"));
      }
    }
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  pike::Status Submit(AgentTask task) {
    if (draining) {
      return pike::Fail(pike::ErrorCode::kBusy,
                        "agent pool is currently draining");
    }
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

  std::string EffectiveWarmGroup(std::string_view model) const {
    return !model.empty() ? std::string{model} : options.runtime.spec.model;
  }

  void MarkGroupWarm(const std::string& group, bool timed_out) {
    const auto it = warm_states.find(group);
    if (it == warm_states.end() || it->second != WarmState::kWarming) return;
    it->second = WarmState::kWarm;
    warm_timers.erase(group);
    if (timed_out) {
      ++stats.warm_timeouts;
    } else {
      ++stats.warm_groups_completed;
    }
    if (drain_op != 0) loop.Complete(drain_op);
    if (async_explore_active && !in_cancel_all) {
      AdvanceAsyncExplore();
    }
  }

  void StartWarmGate(const std::string& group) {
    warm_states[group] = WarmState::kWarming;
    ++stats.warm_leaders_dispatched;
    if (options.warm_timeout <= std::chrono::milliseconds::zero()) return;
    const auto weak = lifetime.Weak();
    auto& timer = warm_timers[group];
    timer.ScheduleAfter(loop, options.warm_timeout, [weak, group]() {
      if (Impl* self = weak.Get(); self != nullptr) {
        self->MarkGroupWarm(group, /*timed_out=*/true);
      }
    });
  }

  pike::frontend::SessionChannel::Options PrepareBaseChannelOptions(
      std::string_view cwd, std::string_view model) const {
    auto options_for_task = options.runtime;
    options_for_task.spec.session_mode =
        pike::session::SessionOpenSpec::Mode::kInMemory;
    options_for_task.spec.session_arg.clear();
    options_for_task.spec.session_id.clear();
    options_for_task.spec.session_dir.clear();
    options_for_task.spec.session_name.clear();
    // Shared-loop channels must not synchronously pump catalog or MCP startup:
    // doing so would drive earlier tasks while later channels are still
    // opening.
    options_for_task.prepare_exec_catalog = false;
    options_for_task.async_mcp_startup = true;
    if (!cwd.empty()) {
      options_for_task.spec.cwd = std::string{cwd};
    }
    if (!model.empty()) {
      options_for_task.spec.model = std::string{model};
    }
    return options_for_task;
  }

  pike::frontend::SessionChannel::Options BuildExploreChannelOptions(
      const ExploreTask& task, const ExploreOptions& explore_options) const {
    pike::tools::ExecutionPolicy policy{};
    policy.read_workspace = pike::tools::PolicyDisposition::kAllow;
    policy.read_outside_workspace = pike::tools::PolicyDisposition::kDeny;
    policy.edit_workspace = pike::tools::PolicyDisposition::kDeny;
    policy.edit_outside_workspace = pike::tools::PolicyDisposition::kDeny;
    policy.bash = pike::tools::PolicyDisposition::kDeny;
    policy.mcp_read_only = pike::tools::PolicyDisposition::kDeny;
    policy.mcp_mutating = pike::tools::PolicyDisposition::kDeny;
    policy.other_dynamic = pike::tools::PolicyDisposition::kDeny;
    policy.extra_read_roots = explore_options.extra_read_roots;
    policy.preset = "read_only_explore";

    auto opts = PrepareBaseChannelOptions(task.cwd, task.model);
    opts.spec.tools = {"read", "grep", "find"};
    opts.spec.exclude_tools = {"bash",        "edit",      "write",   "ls",
                               "tool_search", "tool_call", "codemode"};
    opts.spec.no_builtin_tools = false;
    opts.spec.no_tools = false;
    opts.spec.no_mcp = true;
    opts.spec.mcp_mode = pike::session::SessionMcpMode::kDisabled;
    opts.spec.explicit_mcp_servers.clear();
    opts.spec.codemode = pike::tools::CodemodePolicy::kOff;
    opts.spec.allow_interactions = false;
    opts.spec.execution_policy = std::move(policy);
    opts.has_ui = false;
    return opts;
  }

  void RecordImmediateError(std::string task_id,
                            std::optional<std::size_t> explore_index,
                            std::string error_message,
                            std::vector<std::string> active_tools = {}) {
    if (explore_index.has_value()) {
      explore_results[*explore_index] = ExploreBranchResult{
          .id = std::move(task_id),
          .status = AgentStatus::kError,
          .error = std::move(error_message),
          .active_tools = std::move(active_tools),
      };
    } else {
      results.push_back({.id = std::move(task_id),
                         .status = AgentStatus::kError,
                         .error = std::move(error_message)});
    }
  }

  void MaybeMarkGroupWarm(const std::string& group) {
    if (options.warm_prefix_cache) {
      MarkGroupWarm(group, /*timed_out=*/false);
    }
  }

  void HandleAssistantTurn(Active& slot,
                           const pike::session::AssistantTurnRecord& turn) {
    ++slot.result.turns;
    if (!slot.explore_index.has_value() || !turn.text.empty() ||
        slot.result.text.empty()) {
      slot.result.text = turn.text;
    }
    if (turn.usage) AddUsage(slot.result.usage, *turn.usage);
    MaybeMarkGroupWarm(slot.warm_group);
    if (slot.max_turns > 0U && slot.result.turns >= slot.max_turns &&
        !turn.tool_calls.empty()) {
      slot.hit_turn_limit = true;
      (void)slot.channel->Submit(pike::session::SessionCommand{
          pike::session::InterruptRun{.clear_user_queue = true}});
    }
  }

  void HandleRunFinished(Active& slot,
                         const pike::session::RunFinished& finished) {
    (void)slot.branch_timer.Cancel();
    slot.finished = true;
    if (slot.timed_out) {
      slot.result.status = AgentStatus::kError;
      slot.result.error = "exploration branch timed out";
    } else if (slot.hit_turn_limit) {
      slot.result.status = AgentStatus::kError;
      slot.result.error = "exploration branch exceeded max_turns (" +
                          std::to_string(slot.max_turns) + ")";
    } else {
      slot.result.status =
          finished.outcome == pike::session::RunOutcome::kCompleted
              ? AgentStatus::kCompleted
          : finished.outcome == pike::session::RunOutcome::kAborted
              ? AgentStatus::kAborted
              : AgentStatus::kError;
      slot.result.error = finished.error_message;
    }
    MaybeMarkGroupWarm(slot.warm_group);
    if (drain_op != 0) loop.Complete(drain_op);
    if (async_explore_active && !in_cancel_all) {
      AdvanceAsyncExplore();
    }
  }

  void OnChannelEvent(Active& slot,
                      const pike::session::ReadModelEvent& event) {
    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) return;
    if (const auto* appended =
            std::get_if<pike::session::RecordAppended>(&patch->payload)) {
      if (const auto* turn = std::get_if<pike::session::AssistantTurnRecord>(
              &appended->record)) {
        HandleAssistantTurn(slot, *turn);
      }
      return;
    }
    if (const auto* finished =
            std::get_if<pike::session::RunFinished>(&patch->payload)) {
      HandleRunFinished(slot, *finished);
    }
  }

  void StartChannelSlot(std::string task_id, std::string prompt,
                        std::string warm_group,
                        pike::frontend::SessionChannel::Options channel_options,
                        std::optional<std::size_t> explore_index,
                        std::chrono::milliseconds branch_timeout,
                        std::uint32_t max_turns) {
    auto opened = pike::frontend::SessionChannel::OpenOnLoop(
        loop, std::move(channel_options));
    if (!opened) {
      RecordImmediateError(std::move(task_id), explore_index,
                           opened.error().Format());
      MaybeMarkGroupWarm(warm_group);
      return;
    }

    std::vector<std::string> channel_tools = (*opened)->ActiveToolNames();
    if (explore_index.has_value()) {
      for (const std::string& tool_name : channel_tools) {
        if (!IsAllowedReadOnlyTool(tool_name)) {
          RecordImmediateError(std::move(task_id), explore_index,
                               "read-only exploration policy violation: "
                               "unexpected active tool '" +
                                   tool_name + "'",
                               std::move(channel_tools));
          MaybeMarkGroupWarm(warm_group);
          return;
        }
      }
    }

    auto slot = std::make_unique<Active>(std::move(task_id), warm_group,
                                         explore_index, max_turns);
    slot->active_tools = std::move(channel_tools);
    slot->channel = std::move(*opened);
    Active* const raw = slot.get();
    const auto weak = lifetime.Weak();
    slot->subscription = slot->channel->Subscribe(
        [weak, raw](const pike::session::ReadModelEvent& event) {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->OnChannelEvent(*raw, event);
          }
        });

    if (branch_timeout > std::chrono::milliseconds::zero()) {
      slot->branch_timer.ScheduleAfter(loop, branch_timeout, [weak, raw]() {
        Impl* self = weak.Get();
        if (self == nullptr || raw->finished) return;
        raw->timed_out = true;
        (void)raw->channel->Submit(pike::session::SessionCommand{
            pike::session::InterruptRun{.clear_user_queue = true}});
      });
    }

    const auto submitted = slot->channel->Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = std::move(prompt), .reject_if_busy = true}});
    if (!submitted) {
      (void)raw->branch_timer.Cancel();
      raw->finished = true;
      raw->result.status = AgentStatus::kError;
      raw->result.error = submitted.error().Format();
      MaybeMarkGroupWarm(warm_group);
    }
    active.push_back(std::move(slot));
  }

  template <typename Queue, typename GetModel, typename DispatchFn>
  void StartAvailableFrom(Queue& queue, std::size_t concurrency_limit,
                          const GetModel& get_model,
                          const DispatchFn& dispatch) {
    while (!cancel_requested && !queue.empty() &&
           active.size() < concurrency_limit) {
      if (!options.warm_prefix_cache) {
        auto item = std::move(queue.front());
        queue.pop_front();
        dispatch(std::move(item), std::string{});
        continue;
      }
      bool started_any = false;
      for (auto it = queue.begin(); it != queue.end(); ++it) {
        std::string group = EffectiveWarmGroup(get_model(*it));
        const auto state_it = warm_states.find(group);
        const WarmState state =
            state_it == warm_states.end() ? WarmState::kCold : state_it->second;
        if (state == WarmState::kWarming) continue;
        auto item = std::move(*it);
        queue.erase(it);
        if (state == WarmState::kCold) StartWarmGate(group);
        dispatch(std::move(item), std::move(group));
        started_any = true;
        break;
      }
      if (!started_any) break;
    }
  }

  void StartAvailable(std::size_t concurrency_limit, bool is_explore) {
    if (!is_explore) {
      StartAvailableFrom(
          pending, concurrency_limit,
          [](const AgentTask& task) -> std::string_view { return task.model; },
          [this](AgentTask task, std::string warm_group) {
            auto channel_options =
                PrepareBaseChannelOptions(task.cwd, task.model);
            StartChannelSlot(std::move(task.id), std::move(task.prompt),
                             std::move(warm_group), std::move(channel_options),
                             std::nullopt, std::chrono::milliseconds::zero(),
                             0U);
          });
      return;
    }
    const ExploreOptions& explore_opts = *active_explore_options;
    StartAvailableFrom(
        explore_pending, concurrency_limit,
        [](const QueuedExplore& q) -> std::string_view { return q.task.model; },
        [this, &explore_opts](QueuedExplore q, std::string warm_group) {
          auto channel_options =
              BuildExploreChannelOptions(q.task, explore_opts);
          StartChannelSlot(std::move(q.task.id), std::move(q.task.prompt),
                           std::move(warm_group), std::move(channel_options),
                           q.index, explore_opts.branch_timeout,
                           explore_opts.max_turns);
        });
  }

  void ReapFinished() {
    for (auto& slot : active) {
      if (!slot->finished) continue;
      if (slot->explore_index.has_value()) {
        explore_results[*slot->explore_index] = ExploreBranchResult{
            .id = std::move(slot->result.id),
            .status = slot->result.status,
            .turns = slot->result.turns,
            .usage = std::move(slot->result.usage),
            .text = std::move(slot->result.text),
            .error = std::move(slot->result.error),
            .active_tools = std::move(slot->active_tools),
        };
      } else {
        results.push_back(std::move(slot->result));
      }
    }
    std::erase_if(active, [](const auto& slot) { return slot->finished; });
  }

  pike::Status PumpUntilDrained(std::size_t concurrency_limit,
                                bool is_explore) {
    auto queue_empty = [this, is_explore]() {
      return is_explore ? explore_pending.empty() : pending.empty();
    };
    while (true) {
      StartAvailable(concurrency_limit, is_explore);
      ReapFinished();
      if (active.empty() && queue_empty()) break;

      drain_op = loop.CreateOp();
      const auto pumped = loop.RunUntil(
          drain_op, pike::EventLoop::Now() + std::chrono::hours{24});
      drain_op = 0;
      if (!pumped) return std::unexpected(pumped.error());
      ReapFinished();
    }
    return pike::Ok();
  }

  pike::Result<std::vector<AgentResult>> Drain() {
    if (draining) {
      return pike::Fail(pike::ErrorCode::kBusy,
                        "agent pool is already draining");
    }
    draining = true;
    const pike::Status st =
        PumpUntilDrained(options.max_concurrency, /*is_explore=*/false);
    draining = false;
    if (!st) return std::unexpected(st.error());
    cancel_requested = false;
    return std::move(results);
  }

  pike::Result<std::size_t> PrepareExploreFanOut(
      std::vector<ExploreTask>& tasks, const ExploreOptions& explore_options) {
    if (draining) {
      return pike::Fail(pike::ErrorCode::kBusy,
                        "agent pool is already draining");
    }
    if (!pending.empty() || !active.empty()) {
      return pike::Fail(pike::ErrorCode::kBusy,
                        "agent pool has pending or active tasks");
    }
    if (cancel_requested) {
      return pike::Fail(pike::ErrorCode::kCancelled,
                        "agent pool cancellation is in progress");
    }
    if (tasks.empty()) return std::size_t{0};

    std::unordered_set<std::string> branch_ids;
    branch_ids.reserve(tasks.size());
    for (std::size_t i = 0; i < tasks.size(); ++i) {
      if (tasks[i].prompt.empty()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "explore task at index " + std::to_string(i) +
                              " requires a prompt");
      }
      if (!tasks[i].id.empty() && !branch_ids.insert(tasks[i].id).second) {
        return pike::Fail(pike::ErrorCode::kAlreadyExists,
                          "duplicate explore task id '" + tasks[i].id + "'");
      }
    }
    std::size_t next_auto_id = 1;
    for (ExploreTask& task : tasks) {
      if (!task.id.empty()) continue;
      std::string candidate;
      do {
        candidate = "branch-" + std::to_string(next_auto_id++);
      } while (!branch_ids.insert(candidate).second);
      task.id = std::move(candidate);
    }

    const std::size_t concurrency_limit =
        explore_options.max_concurrency == 0U
            ? options.max_concurrency
            : std::clamp<std::size_t>(explore_options.max_concurrency, 1U,
                                      options.max_concurrency);

    explore_results.assign(tasks.size(), ExploreBranchResult{});
    explore_pending.clear();
    for (std::size_t i = 0; i < tasks.size(); ++i) {
      explore_pending.push_back(
          QueuedExplore{.index = i, .task = std::move(tasks[i])});
    }
    active_explore_options_storage = explore_options;
    active_explore_options = &*active_explore_options_storage;
    draining = true;
    return concurrency_limit;
  }

  ExploreReport FinalizeExploreReport() {
    draining = false;
    active_explore_options = nullptr;
    active_explore_options_storage.reset();
    explore_pending.clear();
    cancel_requested = false;

    ExploreReport report{};
    report.branches = std::move(explore_results);
    explore_results.clear();
    for (const ExploreBranchResult& branch : report.branches) {
      AddUsage(report.total_usage, branch.usage);
      switch (branch.status) {
        case AgentStatus::kCompleted:
          ++report.completed_count;
          break;
        case AgentStatus::kError:
          ++report.error_count;
          break;
        case AgentStatus::kAborted:
          ++report.aborted_count;
          break;
      }
    }
    return report;
  }

  void CleanupFailedExplore() {
    draining = false;
    active_explore_options = nullptr;
    active_explore_options_storage.reset();
    explore_pending.clear();
    active.clear();
    explore_results.clear();
    cancel_requested = false;
  }

  void FinishAsyncExplore(pike::Status st) {
    if (!async_explore_active) return;
    async_explore_active = false;
    const pike::OpId op = std::exchange(async_explore_op, 0);
    auto cb = std::move(async_explore_on_complete);
    async_explore_on_complete = {};

    if (!st) {
      CleanupFailedExplore();
      if (op != 0) loop.Complete(op);
      if (cb) cb(std::unexpected(st.error()));
      return;
    }

    ExploreReport report = FinalizeExploreReport();
    if (op != 0) loop.Complete(op);
    if (cb) cb(std::move(report));
  }

  void AdvanceAsyncExplore() {
    if (!async_explore_active || in_advance_async_explore || in_cancel_all) {
      return;
    }
    in_advance_async_explore = true;
    const auto weak = lifetime.Weak();
    while (true) {
      const std::size_t pending_before = explore_pending.size();
      const std::size_t active_before = active.size();
      StartAvailable(async_explore_concurrency, /*is_explore=*/true);
      ReapFinished();
      if (!weak.Alive()) return;
      if (active.empty() && explore_pending.empty()) {
        in_advance_async_explore = false;
        FinishAsyncExplore(pike::Ok());
        return;
      }
      if (cancel_requested || explore_pending.empty() ||
          active.size() >= async_explore_concurrency ||
          (explore_pending.size() == pending_before &&
           active.size() == active_before)) {
        break;
      }
    }
    in_advance_async_explore = false;
  }

  pike::Result<ExploreReport> RunReadOnlyFanOut(
      std::vector<ExploreTask> tasks, ExploreOptions explore_options) {
    PIKE_ASSIGN_OR_RETURN(const std::size_t concurrency_limit,
                          PrepareExploreFanOut(tasks, explore_options));
    if (explore_pending.empty()) return ExploreReport{};

    const pike::Status st =
        PumpUntilDrained(concurrency_limit, /*is_explore=*/true);
    if (!st) {
      CleanupFailedExplore();
      return std::unexpected(st.error());
    }
    return FinalizeExploreReport();
  }

  pike::AsyncOp StartReadOnlyFanOut(
      std::vector<ExploreTask> tasks, ExploreOptions explore_options,
      std::move_only_function<void(pike::Result<ExploreReport>)> on_complete) {
    auto prepared = PrepareExploreFanOut(tasks, explore_options);
    if (!prepared.has_value()) {
      if (on_complete) on_complete(std::unexpected(prepared.error()));
      return {};
    }
    if (explore_pending.empty()) {
      if (on_complete) on_complete(ExploreReport{});
      return {};
    }

    async_explore_active = true;
    async_explore_concurrency = *prepared;
    async_explore_on_complete = std::move(on_complete);
    async_explore_op = loop.CreateOp();

    AdvanceAsyncExplore();
    if (!async_explore_active) return {};

    const auto weak = lifetime.Weak();
    const pike::OpId op = async_explore_op;
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [weak]() {
              if (Impl* self = weak.Get(); self != nullptr) {
                self->CancelAll();
              }
            },
    };
  }

  void CancelAll() {
    if (pending.empty() && explore_pending.empty() && active.empty()) return;
    in_cancel_all = true;
    cancel_requested = true;
    warm_timers.clear();
    for (auto& task : pending) {
      results.push_back({.id = std::move(task.id),
                         .status = AgentStatus::kAborted,
                         .error = "cancelled before start"});
    }
    pending.clear();
    for (auto& q : explore_pending) {
      explore_results[q.index] = ExploreBranchResult{
          .id = std::move(q.task.id),
          .status = AgentStatus::kAborted,
          .error = "cancelled before start",
      };
    }
    explore_pending.clear();
    for (auto& slot : active) {
      if (!slot->finished) {
        (void)slot->channel->Submit(
            pike::session::SessionCommand{pike::session::InterruptRun{}});
      }
    }
    in_cancel_all = false;
    if (active.empty() && drain_op != 0) loop.Complete(drain_op);
    if (async_explore_active) AdvanceAsyncExplore();
  }

  pike::EventLoop& loop;
  AgentPoolOptions options;
  pike::LifetimeOwner<Impl> lifetime;
  std::deque<AgentTask> pending{};
  std::deque<QueuedExplore> explore_pending{};
  std::vector<std::unique_ptr<Active>> active{};
  std::vector<AgentResult> results{};
  std::vector<ExploreBranchResult> explore_results{};
  std::optional<ExploreOptions> active_explore_options_storage{};
  const ExploreOptions* active_explore_options{nullptr};
  std::unordered_set<std::string> ids{};
  std::unordered_map<std::string, WarmState> warm_states{};
  std::unordered_map<std::string, pike::ScopedLoopTimer> warm_timers{};
  AgentPoolStats stats{};
  pike::OpId drain_op{0};
  bool draining{false};
  bool cancel_requested{false};
  bool async_explore_active{false};
  bool in_advance_async_explore{false};
  bool in_cancel_all{false};
  std::size_t async_explore_concurrency{0};
  pike::OpId async_explore_op{0};
  std::move_only_function<void(pike::Result<ExploreReport>)>
      async_explore_on_complete{};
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

pike::Result<ExploreReport> AgentPool::RunReadOnlyFanOut(
    std::vector<ExploreTask> tasks, ExploreOptions explore_options) {
  return impl_->RunReadOnlyFanOut(std::move(tasks), std::move(explore_options));
}

pike::AsyncOp AgentPool::StartReadOnlyFanOut(
    std::vector<ExploreTask> tasks, ExploreOptions explore_options,
    std::move_only_function<void(pike::Result<ExploreReport>)> on_complete) {
  return impl_->StartReadOnlyFanOut(
      std::move(tasks), std::move(explore_options), std::move(on_complete));
}

void AgentPool::CancelAll() { impl_->CancelAll(); }

AgentPoolStats AgentPool::Stats() const noexcept { return impl_->stats; }

}  // namespace pike::agents
