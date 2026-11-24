#include "pike/session/WorkspaceEngine.hpp"

#include "GeneratedId.hpp"
#include "SqliteSessionStore.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/ProcDriver.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kExploreSystemPrompt =
    "You are Pike's read-only Explore subagent. Investigate the codebase "
    "quickly using read, grep, find, ls, repo_outline, read_symbol, and "
    "session_search. Do not attempt file edits or shell mutations. Return a "
    "concise, high-signal report with exact file:line citations.";

constexpr std::string_view kWorkerSystemPrompt =
    "You are Pike's Worker subagent operating in an isolated workspace. "
    "Implement the assigned task cleanly, verify your edits with available "
    "tools, keep changes focused, and conclude with a concise summary of "
    "modified files and verification results.";

constexpr std::string_view kReviewerSystemPrompt =
    "You are Pike's independent Reviewer subagent with a clean context. "
    "Inspect the codebase and specification objectively, run non-destructive "
    "verification commands if needed, and report concrete bugs, regressions, "
    "or missing requirements ordered by severity with exact file:line "
    "citations.";

std::string TrimOutput(std::string_view raw) {
  const std::size_t begin = raw.find_first_not_of(" \t\r\n");
  if (begin == std::string_view::npos) {
    return {};
  }
  const std::size_t end = raw.find_last_not_of(" \t\r\n");
  return std::string{raw.substr(begin, end - begin + 1)};
}

struct GitExecResult {
  bool ok{false};
  int exit_code{-1};
  std::string stdout_text{};
  std::string stderr_text{};
};

class GitProcAwaiter {
 public:
  GitProcAwaiter(pike::ProcDriver& procs, std::vector<std::string> argv,
                 std::string working_dir, pike::CancelToken token)
      : procs_(procs),
        argv_(std::move(argv)),
        working_dir_(std::move(working_dir)),
        token_(std::move(token)) {}

  GitProcAwaiter(const GitProcAwaiter&) = delete;
  GitProcAwaiter& operator=(const GitProcAwaiter&) = delete;
  GitProcAwaiter(GitProcAwaiter&&) = delete;
  GitProcAwaiter& operator=(GitProcAwaiter&&) = delete;

  ~GitProcAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr && !state_->done) {
      state_->detached = true;
      if (state_->op != 0) {
        (void)procs_.Cancel(state_->op);
      }
    }
  }

  [[nodiscard]] bool await_ready() const noexcept {
    return token_.IsCancelled();
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto state = std::make_shared<SharedState>();
    state->awaiting = awaiting;
    state->suspending = true;
    state_ = state;

    pike::ProcDriver::SpawnConfig cfg{
        .max_output_bytes = std::size_t{256} * 1024U,
        .retain_output = true,
        .deadline = pike::EventLoop::Now() + std::chrono::seconds{30},
        .working_directory = working_dir_,
    };
    cfg.env_set.emplace_back("GIT_TERMINAL_PROMPT", "0");

    auto spawned = procs_.Spawn(
        argv_, std::move(cfg), pike::ProcDriver::OutputCallback{},
        [state](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
          if (state->done) {
            return;
          }
          state->done = true;
          state->result.ok =
              (outcome.reason == pike::ProcDriver::ExitReason::kExited &&
               outcome.exit_code == 0);
          state->result.exit_code = outcome.exit_code;
          state->result.stdout_text = outcome.stdout_data;
          state->result.stderr_text = outcome.stderr_data;
          if (!state->suspending && !state->detached && state->awaiting) {
            const auto h = state->awaiting;
            state->awaiting = {};
            h.resume();
          }
        });
    state->suspending = false;
    if (!spawned.has_value()) {
      state->done = true;
      state->result.ok = false;
      state->result.stderr_text = spawned.error().message;
      return false;
    }
    if (state->done) {
      return false;
    }
    state->op = *spawned;
    pike::ProcDriver* procs_ptr = &procs_;
    cancel_reg_ = token_.OnCancel([procs_ptr, state]() {
      if (!state->done && !state->detached && state->op != 0) {
        (void)procs_ptr->Cancel(state->op);
      }
    });
    if (state->done) {
      cancel_reg_.Reset();
      return false;
    }
    return true;
  }

  [[nodiscard]] GitExecResult await_resume() {
    cancel_reg_.Reset();
    if (state_ == nullptr) {
      return GitExecResult{.ok = false, .stderr_text = "cancelled"};
    }
    return std::move(state_->result);
  }

 private:
  struct SharedState {
    std::coroutine_handle<> awaiting{};
    pike::OpId op{0};
    GitExecResult result{};
    bool suspending{false};
    bool done{false};
    bool detached{false};
  };

  pike::ProcDriver& procs_;
  std::vector<std::string> argv_;
  std::string working_dir_;
  pike::CancelToken token_;
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<SharedState> state_{};
};

pike::Task<GitExecResult> RunGit(pike::ProcDriver& procs,
                                 std::vector<std::string> argv,
                                 std::string working_dir,
                                 pike::CancelToken token) {
  co_return co_await GitProcAwaiter{procs, std::move(argv),
                                    std::move(working_dir), std::move(token)};
}

class RunCompletionAwaiter {
 public:
  RunCompletionAwaiter(SessionCoordinator& coordinator, pike::CancelToken token)
      : coordinator_(coordinator), token_(std::move(token)) {}

  RunCompletionAwaiter(const RunCompletionAwaiter&) = delete;
  RunCompletionAwaiter& operator=(const RunCompletionAwaiter&) = delete;
  RunCompletionAwaiter(RunCompletionAwaiter&&) = delete;
  RunCompletionAwaiter& operator=(RunCompletionAwaiter&&) = delete;

  ~RunCompletionAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      state_->detached = true;
      state_->sub.Reset();
    }
  }

  [[nodiscard]] bool await_ready() const noexcept { return false; }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto state = std::make_shared<SharedState>();
    state->awaiting = awaiting;
    state->suspending = true;
    state_ = state;

    SessionCoordinator* coord_ptr = &coordinator_;
    state->sub = coordinator_.Subscribe(128, [state](const ReadModelEvent& ev) {
      if (state->done) {
        return;
      }
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (patch == nullptr) {
        return;
      }
      if (const auto* fin = std::get_if<RunFinished>(&patch->payload)) {
        state->done = true;
        state->outcome = *fin;
        if (!state->suspending && !state->detached && state->awaiting) {
          const auto h = state->awaiting;
          state->awaiting = {};
          h.resume();
        }
      } else if (std::holds_alternative<SessionClosed>(patch->payload)) {
        state->done = true;
        state->outcome = RunFinished{
            .outcome = RunOutcome::kAborted,
            .error_code = "Cancelled",
            .error_message = "child session closed",
        };
        if (!state->suspending && !state->detached && state->awaiting) {
          const auto h = state->awaiting;
          state->awaiting = {};
          h.resume();
        }
      }
    });

    if (!state->done &&
        coordinator_.Snapshot().status != SessionStatus::kRunning &&
        !coordinator_.HasActiveWork()) {
      const ReadModelBase snap = coordinator_.Snapshot();
      if (snap.prompt_runs > 0) {
        state->done = true;
        state->outcome = RunFinished{
            .outcome = snap.last_outcome,
            .error_code = snap.last_error_code,
            .error_message = snap.last_error_message,
        };
      }
    }

    state->suspending = false;
    if (state->done) {
      state->sub.Reset();
      return false;
    }

    cancel_reg_ = token_.OnCancel([coord_ptr, state]() {
      if (!state->done && !state->detached) {
        (void)coord_ptr->Submit(SessionCommand{InterruptRun{}});
      }
    });
    if (token_.IsCancelled() && !state->done) {
      (void)coordinator_.Submit(SessionCommand{InterruptRun{}});
    }
    return true;
  }

  [[nodiscard]] RunFinished await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      state_->sub.Reset();
      return std::move(state_->outcome);
    }
    return RunFinished{.outcome = RunOutcome::kAborted};
  }

 private:
  struct SharedState {
    std::coroutine_handle<> awaiting{};
    ReadModelSubscription sub{};
    RunFinished outcome{};
    bool suspending{false};
    bool done{false};
    bool detached{false};
  };

  SessionCoordinator& coordinator_;
  pike::CancelToken token_;
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<SharedState> state_{};
};

std::vector<std::string> ActiveToolsForSubagent(pike::tools::SubagentRole role,
                                                bool allow_nested_subagents) {
  std::vector<std::string> tools;
  switch (role) {
    case pike::tools::SubagentRole::kExplore:
      tools = {"read",         "grep",        "find",          "ls",
               "repo_outline", "read_symbol", "session_search"};
      break;
    case pike::tools::SubagentRole::kWorker:
      tools = {"read",         "write",       "edit",           "apply_patch",
               "exec_command", "write_stdin", "manage_process", "grep",
               "find",         "ls",          "repo_outline",   "read_symbol"};
      if (allow_nested_subagents) {
        tools.emplace_back("delegate_agent");
        tools.emplace_back("wait_agents");
      }
      break;
    case pike::tools::SubagentRole::kReviewer:
      tools = {"read",         "grep",         "find",
               "ls",           "repo_outline", "read_symbol",
               "exec_command", "write_stdin",  "manage_process"};
      break;
  }
  return tools;
}

std::string_view SystemPromptForSubagent(pike::tools::SubagentRole role) {
  switch (role) {
    case pike::tools::SubagentRole::kExplore:
      return kExploreSystemPrompt;
    case pike::tools::SubagentRole::kWorker:
      return kWorkerSystemPrompt;
    case pike::tools::SubagentRole::kReviewer:
      return kReviewerSystemPrompt;
  }
  return kExploreSystemPrompt;
}

}  // namespace

struct WorkspaceEngine::Impl {
  struct ManagedSession {
    std::string initial_session_id{};
    std::string parent_session_id{};
    std::string agent_role{"root"};
    std::string workspace_root{};
    std::string worktree_path{};
    std::size_t subagent_depth{0};
    std::unique_ptr<pike::tools::ToolPipeline> pipeline{};
    std::unique_ptr<SessionCoordinator> coordinator{};
  };

  struct ManagedWorktree {
    std::string parent_repo{};
    std::string worktree_path{};
    std::string child_session_id{};
  };

  struct SubagentTrack {
    std::string agent_id{};
    std::string parent_session_id{};
    pike::tools::SubagentRole role{pike::tools::SubagentRole::kExplore};
    std::string task{};
    std::string model{};
    std::string worktree_path{};
    bool finished{false};
    pike::tools::SubagentRunResult final_result{};
    pike::CancelSource cancel_src{};
    pike::AsyncOp driver_op{};
    std::vector<std::move_only_function<void(
        pike::Result<pike::tools::SubagentRunResult>)>>
        waiters{};
  };

  pike::EventLoop& loop;
  pike::ai::ProviderAdapter& adapter;
  pike::OffloadPool& offload_pool;
  Config config;
  SqliteSessionStore store;
  pike::ProcDriver git_procs;
  std::string state_dir{};
  std::vector<std::unique_ptr<ManagedSession>> sessions{};
  std::unordered_map<std::string, std::shared_ptr<SubagentTrack>> subagents{};
  std::vector<ManagedWorktree> managed_worktrees{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

  Impl(pike::EventLoop& loop_ref, pike::ai::ProviderAdapter& adapter_ref,
       pike::OffloadPool& pool_ref, Config cfg, SqliteSessionStore store_in,
       std::string resolved_state_dir)
      : loop(loop_ref),
        adapter(adapter_ref),
        offload_pool(pool_ref),
        config(std::move(cfg)),
        store(std::move(store_in)),
        git_procs(loop_ref),
        state_dir(std::move(resolved_state_dir)) {}

  ~Impl() {
    *alive = false;
    for (auto& [_, track] : subagents) {
      track->cancel_src.Cancel();
      track->driver_op.Cancel();
    }
    sessions.clear();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ManagedSession* FindManaged(std::string_view session_id) noexcept {
    if (session_id.empty()) {
      return nullptr;
    }
    for (const auto& entry : sessions) {
      if (entry->coordinator &&
          entry->coordinator->Snapshot().session_id == session_id) {
        return entry.get();
      }
    }
    for (const auto& entry : sessions) {
      if (entry->initial_session_id == session_id) {
        return entry.get();
      }
    }
    return nullptr;
  }

  const ManagedSession* FindManaged(
      std::string_view session_id) const noexcept {
    if (session_id.empty()) {
      return nullptr;
    }
    for (const auto& entry : sessions) {
      if (entry->coordinator &&
          entry->coordinator->Snapshot().session_id == session_id) {
        return entry.get();
      }
    }
    for (const auto& entry : sessions) {
      if (entry->initial_session_id == session_id) {
        return entry.get();
      }
    }
    return nullptr;
  }

  std::string WorktreesBaseDir() const {
    if (!state_dir.empty()) {
      return (fs::path{state_dir} / "worktrees").string();
    }
    std::error_code ec;
    fs::path tmp = fs::temp_directory_path(ec);
    if (ec || tmp.empty()) {
      tmp = "/tmp";
    }
    return (tmp / ("pike-worktrees-" + std::to_string(::getuid()))).string();
  }

  void WireSubagentHandlers(ManagedSession& entry) {
    ManagedSession* session_ptr = &entry;
    const std::shared_ptr<bool> is_alive = alive;

    entry.pipeline->SetSubagentHandlers(
        [this, is_alive, session_ptr](
            const pike::tools::SubagentDelegateRequest& req,
            pike::tools::ToolPipeline::SubagentDelegateCallback on_done)
            -> pike::AsyncOp {
          if (!*is_alive) {
            if (on_done) {
              on_done(Fail(ErrorCode::kCancelled, "engine shutting down"));
            }
            return {};
          }
          return StartSubagentDelegation(*session_ptr, req, std::move(on_done));
        },
        [this, is_alive, session_ptr](
            const std::vector<std::string>& agent_ids,
            pike::tools::ToolPipeline::SubagentWaitCallback on_done)
            -> pike::AsyncOp {
          if (!*is_alive) {
            if (on_done) {
              on_done(Fail(ErrorCode::kCancelled, "engine shutting down"));
            }
            return {};
          }
          return StartWaitSubagents(*session_ptr, agent_ids,
                                    std::move(on_done));
        });
  }

  Result<ManagedSession*> CreateManagedSession(
      SessionOpenSpec spec, SessionCoordinator::Config sess_cfg,
      pike::tools::ToolPipeline::Config tool_cfg, std::size_t depth) {
    std::string ws =
        !spec.worktree_path.empty()
            ? spec.worktree_path
            : (!spec.cwd.empty() ? spec.cwd : config.default_workspace_root);
    if (ws.empty()) {
      ws = detail::CurrentWorkingDirectory();
    }
    ws = detail::NormalizePath(ws);
    if (spec.cwd.empty()) {
      spec.cwd = ws;
    } else {
      spec.cwd = detail::NormalizePath(spec.cwd);
    }

    if (tool_cfg.workspace_root.empty()) {
      tool_cfg.workspace_root = ws;
    }
    if (tool_cfg.artifacts_dir.empty() && !state_dir.empty()) {
      tool_cfg.artifacts_dir = pike::config::ArtifactsDir(state_dir);
    }

    auto entry = std::make_unique<ManagedSession>();
    entry->parent_session_id = spec.parent_session_id;
    entry->agent_role = spec.agent_role.empty() ? "root" : spec.agent_role;
    entry->workspace_root = ws;
    entry->worktree_path = spec.worktree_path;
    entry->subagent_depth = depth;
    entry->pipeline =
        std::make_unique<pike::tools::ToolPipeline>(loop, std::move(tool_cfg));

    if (depth < config.max_subagent_depth) {
      WireSubagentHandlers(*entry);
    }

    std::unique_ptr<SessionCoordinator> coordinator;
    if (spec.mode == SessionOpenSpec::Mode::kInMemory && store.is_persisted()) {
      PIKE_ASSIGN_OR_RETURN(
          coordinator,
          SessionCoordinator::Open(loop, adapter, *entry->pipeline,
                                   std::move(sess_cfg), std::move(spec)));
    } else {
      PIKE_ASSIGN_OR_RETURN(coordinator,
                            SessionCoordinator::OpenWithSharedStore(
                                loop, adapter, *entry->pipeline, store,
                                std::move(sess_cfg), std::move(spec)));
    }

    entry->initial_session_id = coordinator->Snapshot().session_id;
    entry->coordinator = std::move(coordinator);
    ManagedSession* raw = entry.get();
    sessions.push_back(std::move(entry));
    return raw;
  }

  pike::AsyncOp StartSubagentDelegation(
      ManagedSession& caller, const pike::tools::SubagentDelegateRequest& req,
      pike::tools::ToolPipeline::SubagentDelegateCallback on_done) {
    if (caller.subagent_depth >= config.max_subagent_depth) {
      if (on_done) {
        on_done(
            Fail(ErrorCode::kInvalidArgument,
                 "delegate_agent exceeded maximum subagent nesting depth (" +
                     std::to_string(config.max_subagent_depth) + ")"));
      }
      return {};
    }

    const std::string caller_sid = caller.coordinator->Snapshot().session_id;
    const std::string child_id = detail::GenerateSessionId();
    const std::size_t child_depth = caller.subagent_depth + 1;

    auto track = std::make_shared<SubagentTrack>();
    track->agent_id = child_id;
    track->parent_session_id = caller_sid;
    track->role = req.role;
    track->task = req.task;
    track->model = req.model.value_or(caller.coordinator->Snapshot().model);
    subagents.emplace(child_id, track);

    auto call_done =
        std::make_shared<pike::tools::ToolPipeline::SubagentDelegateCallback>(
            std::move(on_done));
    const pike::OpId outer_op = loop.CreateOp();
    const std::shared_ptr<bool> is_alive = alive;

    if (req.mode == pike::tools::SubagentRunMode::kWait) {
      track->waiters.push_back(
          [this, is_alive, call_done,
           outer_op](pike::Result<pike::tools::SubagentRunResult> res) {
            if (*is_alive) {
              loop.Complete(outer_op);
            }
            if (auto cb = std::move(*call_done)) {
              cb(std::move(res));
            }
          });
    }

    pike::AsyncOp driver_op = pike::StartTask(
        loop,
        RunSubagentCoroutine(caller_sid, caller.workspace_root, child_depth,
                             req, track, call_done, outer_op));
    if (!track->finished) {
      track->driver_op = std::move(driver_op);
    }

    if (track->finished ||
        (req.mode == pike::tools::SubagentRunMode::kAsync && !*call_done)) {
      return {};
    }

    return pike::AsyncOp{
        .op = outer_op,
        .cancel =
            [this, is_alive, track]() {
              track->cancel_src.Cancel();
              if (*is_alive) {
                if (ManagedSession* child = FindManaged(track->agent_id);
                    child != nullptr && child->coordinator != nullptr) {
                  (void)child->coordinator->Submit(
                      SessionCommand{InterruptRun{}});
                }
              }
            },
    };
  }

  void FailSubagentEarly(
      const pike::tools::SubagentDelegateRequest& req, SubagentTrack& track,
      const std::shared_ptr<
          pike::tools::ToolPipeline::SubagentDelegateCallback>& async_start_cb,
      pike::OpId outer_op, const pike::Error& err) {
    track.finished = true;
    track.final_result = pike::tools::SubagentRunResult{
        .agent_id = track.agent_id,
        .role = req.role,
        .status = err.code == ErrorCode::kCancelled ? "aborted" : "error",
        .success = false,
        .summary = err.message,
    };
    if (req.mode == pike::tools::SubagentRunMode::kAsync &&
        async_start_cb != nullptr && *async_start_cb) {
      loop.Complete(outer_op);
      auto cb = std::move(*async_start_cb);
      cb(std::unexpected(err));
    }
    auto waiters = std::move(track.waiters);
    track.waiters.clear();
    for (auto& w : waiters) {
      if (w) {
        w(std::unexpected(err));
      }
    }
  }

  pike::Task<std::optional<std::string>> ProvisionWorkerWorktree(
      std::string parent_ws, std::string agent_id, pike::CancelToken token) {
    const std::shared_ptr<bool> is_alive = alive;
    const GitExecResult check_head = co_await RunGit(
        git_procs, {"git", "-C", parent_ws, "rev-parse", "--verify", "HEAD"},
        parent_ws, token);
    if (!*is_alive || token.IsCancelled()) {
      co_return std::nullopt;
    }
    if (!check_head.ok) {
      co_return std::string{};
    }
    const std::string wt_base = WorktreesBaseDir();
    std::error_code ec;
    fs::create_directories(fs::path{wt_base}, ec);
    if (ec) {
      co_return std::string{};
    }
    const std::string candidate = (fs::path{wt_base} / agent_id).string();
    fs::remove_all(fs::path{candidate}, ec);
    const GitExecResult add_wt =
        co_await RunGit(git_procs,
                        {"git", "-C", parent_ws, "worktree", "add", "--detach",
                         candidate, "HEAD"},
                        parent_ws, token);
    if (!*is_alive || token.IsCancelled()) {
      co_return std::nullopt;
    }
    if (!add_wt.ok) {
      co_return std::string{};
    }
    std::string normalized = detail::NormalizePath(candidate);
    managed_worktrees.push_back(ManagedWorktree{
        .parent_repo = parent_ws,
        .worktree_path = normalized,
        .child_session_id = agent_id,
    });
    co_return normalized;
  }

  pike::LinuxSandboxSpec BuildSubagentSandbox(
      pike::tools::SubagentRole role, const std::string& parent_ws,
      const std::string& child_ws) const {
    pike::LinuxSandboxSpec child_sb = config.base_session_config.sandbox;
    if (role == pike::tools::SubagentRole::kExplore) {
      child_sb.allow_network = false;
      child_sb.workspace_root.clear();
      child_sb.readable_paths = {child_ws};
      child_sb.writable_paths = {"/dev/null"};
      return child_sb;
    }
    if (role == pike::tools::SubagentRole::kReviewer) {
      child_sb.allow_network = false;
      child_sb.workspace_root = child_ws;
      return child_sb;
    }
    child_sb.workspace_root = child_ws;
    if (!parent_ws.empty() && parent_ws != child_ws) {
      child_sb.writable_paths.push_back(
          (fs::path{parent_ws} / ".git").string());
    }
    return child_sb;
  }

  struct WorktreeGitSummary {
    std::string status{};
    std::string diff_stat{};
  };

  pike::Task<std::optional<WorktreeGitSummary>> CollectWorktreeGitSummary(
      std::string worktree_path) {
    const std::shared_ptr<bool> is_alive = alive;
    WorktreeGitSummary out;
    const GitExecResult st_res = co_await RunGit(
        git_procs, {"git", "-C", worktree_path, "status", "--short"},
        worktree_path, pike::CancelToken{});
    if (!*is_alive) {
      co_return std::nullopt;
    }
    if (st_res.ok) {
      out.status = TrimOutput(st_res.stdout_text);
    }
    const GitExecResult diff_res = co_await RunGit(
        git_procs, {"git", "-C", worktree_path, "diff", "--stat", "HEAD"},
        worktree_path, pike::CancelToken{});
    if (!*is_alive) {
      co_return std::nullopt;
    }
    if (diff_res.ok) {
      out.diff_stat = TrimOutput(diff_res.stdout_text);
    }
    co_return out;
  }

  void NotifySubagentParentCompletion(
      const std::string& caller_sid, const std::string& agent_id,
      const std::string& role_name, const std::string& task,
      const std::string& model, const std::string& worktree_path,
      SubagentLifecycle lifecycle, const std::string& status_str, bool success,
      const std::string& summary, const std::string& git_status) {
    ManagedSession* parent = FindManaged(caller_sid);
    if (parent == nullptr || parent->coordinator == nullptr) {
      return;
    }
    std::string record_summary = summary;
    if (!worktree_path.empty()) {
      if (!record_summary.empty()) {
        record_summary += "\n";
      }
      record_summary += "[worktree: " + worktree_path + "]";
      if (!git_status.empty()) {
        record_summary += "\n" + git_status;
      }
    }
    parent->coordinator->PublishSubagentState(ActiveSubagent{
        .agent_id = agent_id,
        .role = role_name,
        .task = task,
        .model = model,
        .worktree_path = worktree_path,
        .status = lifecycle,
        .status_detail = status_str,
        .result_summary = summary,
    });
    (void)parent->coordinator->RecordSubagentCompletion(SubagentExecutionRecord{
        .child_session_id = agent_id,
        .agent_role = role_name,
        .task_summary = task,
        .result_summary = std::move(record_summary),
        .success = success,
        .timestamp_ms = detail::NowMs(),
    });
  }

  pike::Task<void> RunSubagentCoroutine(
      std::string caller_sid, std::string parent_ws, std::size_t child_depth,
      pike::tools::SubagentDelegateRequest req,
      std::shared_ptr<SubagentTrack> track,
      std::shared_ptr<pike::tools::ToolPipeline::SubagentDelegateCallback>
          async_start_cb,
      pike::OpId outer_op) {
    const std::shared_ptr<bool> is_alive = alive;
    pike::CancelToken token = track->cancel_src.Token();
    const std::string role_name{pike::tools::SubagentRoleName(req.role)};

    std::string child_ws = parent_ws;
    std::string worktree_path;
    if (req.role == pike::tools::SubagentRole::kWorker && !parent_ws.empty()) {
      const auto provisioned =
          co_await ProvisionWorkerWorktree(parent_ws, track->agent_id, token);
      if (!*is_alive) {
        co_return;
      }
      if (!provisioned.has_value()) {
        FailSubagentEarly(
            req, *track, async_start_cb, outer_op,
            MakeError(ErrorCode::kCancelled, "Operation aborted"));
        co_return;
      }
      if (!provisioned->empty()) {
        worktree_path = *provisioned;
        child_ws = worktree_path;
        track->worktree_path = worktree_path;
      }
    }

    pike::LinuxSandboxSpec child_sb =
        BuildSubagentSandbox(req.role, parent_ws, child_ws);

    pike::tools::ToolPipeline::Config tool_cfg = config.base_tool_config;
    tool_cfg.workspace_root = child_ws;
    tool_cfg.selection = {};
    tool_cfg.initial_active_tools = ActiveToolsForSubagent(
        req.role,
        /*allow_nested_subagents=*/child_depth < config.max_subagent_depth);
    tool_cfg.sandbox = child_sb;

    SessionCoordinator::Config sess_cfg = config.base_session_config;
    sess_cfg.system_prompt = std::string{SystemPromptForSubagent(req.role)};
    sess_cfg.system_prompt_sections.clear();
    sess_cfg.resources.reset();
    sess_cfg.initial_resources.reset();
    sess_cfg.mcp_runtime = nullptr;
    sess_cfg.user_bash_working_directory = child_ws;
    sess_cfg.sandbox = std::move(child_sb);
    sess_cfg.approval_mode = ApprovalPolicyMode::kAutoApprove;
    if (!track->model.empty()) {
      sess_cfg.model = track->model;
    }

    SessionOpenSpec child_spec;
    child_spec.mode = SessionOpenSpec::Mode::kNew;
    child_spec.session_id = track->agent_id;
    child_spec.name = role_name + ": " + req.task.substr(0, 48);
    child_spec.cwd = child_ws;
    child_spec.parent_session_id = caller_sid;
    child_spec.agent_role = role_name;
    child_spec.worktree_path = worktree_path;

    auto created =
        CreateManagedSession(std::move(child_spec), std::move(sess_cfg),
                             std::move(tool_cfg), child_depth);
    if (!created.has_value()) {
      FailSubagentEarly(req, *track, async_start_cb, outer_op, created.error());
      co_return;
    }
    ManagedSession* child = *created;

    if (ManagedSession* parent = FindManaged(caller_sid);
        parent != nullptr && parent->coordinator != nullptr) {
      parent->coordinator->PublishSubagentState(ActiveSubagent{
          .agent_id = track->agent_id,
          .role = role_name,
          .task = req.task,
          .model = child->coordinator->Snapshot().model,
          .worktree_path = worktree_path,
          .status = SubagentLifecycle::kRunning,
          .status_detail = "running",
      });
    }

    const Result<void> submitted = child->coordinator->Submit(
        SessionCommand{SubmitPrompt{.prompt = req.task}});
    if (!submitted.has_value()) {
      FailSubagentEarly(req, *track, async_start_cb, outer_op,
                        submitted.error());
      co_return;
    }

    if (req.mode == pike::tools::SubagentRunMode::kAsync &&
        async_start_cb != nullptr && *async_start_cb) {
      loop.Complete(outer_op);
      auto cb = std::move(*async_start_cb);
      cb(pike::tools::SubagentRunResult{
          .agent_id = track->agent_id,
          .role = req.role,
          .status = "running",
          .success = true,
          .worktree_path = worktree_path,
      });
    }

    const RunFinished fin =
        co_await RunCompletionAwaiter{*child->coordinator, token};
    if (!*is_alive) {
      co_return;
    }

    const ReadModelBase child_snap = child->coordinator->Snapshot();
    std::string summary =
        ExtractLastAssistantText(child_snap).value_or(std::string{});
    if (summary.empty() && !fin.error_message.empty()) {
      summary = fin.error_message;
    }

    WorktreeGitSummary git_info;
    if (req.role == pike::tools::SubagentRole::kWorker &&
        !worktree_path.empty()) {
      const auto collected = co_await CollectWorktreeGitSummary(worktree_path);
      if (!collected.has_value()) {
        co_return;
      }
      git_info = *collected;
    }

    SubagentLifecycle lifecycle = SubagentLifecycle::kCompleted;
    std::string status_str = "completed";
    bool success = true;
    if (fin.outcome == RunOutcome::kAborted) {
      lifecycle = SubagentLifecycle::kAborted;
      status_str = "aborted";
      success = false;
    } else if (fin.outcome == RunOutcome::kError) {
      lifecycle = SubagentLifecycle::kError;
      status_str = "error";
      success = false;
    }

    NotifySubagentParentCompletion(caller_sid, track->agent_id, role_name,
                                   req.task, child_snap.model, worktree_path,
                                   lifecycle, status_str, success, summary,
                                   git_info.status);

    track->finished = true;
    track->final_result = pike::tools::SubagentRunResult{
        .agent_id = track->agent_id,
        .role = req.role,
        .status = status_str,
        .success = success,
        .summary = std::move(summary),
        .worktree_path = worktree_path,
        .git_status = std::move(git_info.status),
        .git_diff_stat = std::move(git_info.diff_stat),
    };

    auto waiters = std::move(track->waiters);
    track->waiters.clear();
    const bool cancelled =
        fin.outcome == RunOutcome::kAborted && token.IsCancelled();
    for (auto& w : waiters) {
      if (!w) {
        continue;
      }
      if (cancelled) {
        w(Fail(ErrorCode::kCancelled, "Operation aborted"));
      } else {
        w(track->final_result);
      }
    }
  }

  struct WaitJoinState {
    std::vector<std::optional<pike::tools::SubagentRunResult>> results{};
    std::size_t remaining{0};
    bool completed{false};
    pike::OpId op{0};
    pike::tools::ToolPipeline::SubagentWaitCallback callback{};
  };

  static std::vector<pike::tools::SubagentRunResult> CollectWaitJoinResults(
      std::vector<std::optional<pike::tools::SubagentRunResult>>& slots) {
    std::vector<pike::tools::SubagentRunResult> out;
    out.reserve(slots.size());
    for (auto& slot : slots) {
      if (slot.has_value()) {
        out.push_back(std::move(*slot));
      }
    }
    return out;
  }

  void HandleWaitJoinSlotResult(
      const std::shared_ptr<bool>& is_alive,
      const std::shared_ptr<WaitJoinState>& join, std::size_t index,
      pike::Result<pike::tools::SubagentRunResult> res) {
    if (join->completed) {
      return;
    }
    if (!res.has_value()) {
      join->completed = true;
      if (*is_alive) {
        loop.Complete(join->op);
      }
      if (auto cb = std::move(join->callback)) {
        cb(std::unexpected(res.error()));
      }
      return;
    }
    join->results[index] = std::move(*res);
    --join->remaining;
    if (join->remaining > 0) {
      return;
    }
    join->completed = true;
    auto out = CollectWaitJoinResults(join->results);
    if (*is_alive) {
      loop.Complete(join->op);
    }
    if (auto cb = std::move(join->callback)) {
      cb(std::move(out));
    }
  }

  void CancelWaitJoin(
      const std::shared_ptr<bool>& is_alive,
      const std::shared_ptr<WaitJoinState>& join,
      const std::vector<std::shared_ptr<SubagentTrack>>& targets) {
    if (join->completed) {
      return;
    }
    join->completed = true;
    for (const auto& t : targets) {
      if (t->finished) {
        continue;
      }
      t->cancel_src.Cancel();
      if (*is_alive) {
        if (ManagedSession* child = FindManaged(t->agent_id);
            child != nullptr && child->coordinator != nullptr) {
          (void)child->coordinator->Submit(SessionCommand{InterruptRun{}});
        }
      }
    }
    if (*is_alive) {
      loop.Complete(join->op);
    }
    if (auto cb = std::move(join->callback)) {
      cb(Fail(ErrorCode::kCancelled, "Operation aborted"));
    }
  }

  pike::AsyncOp StartWaitSubagents(
      ManagedSession& /*caller*/, const std::vector<std::string>& agent_ids,
      pike::tools::ToolPipeline::SubagentWaitCallback on_done) {
    std::vector<std::shared_ptr<SubagentTrack>> targets;
    targets.reserve(agent_ids.size());
    for (const std::string& id : agent_ids) {
      const auto it = subagents.find(id);
      if (it == subagents.end()) {
        if (on_done) {
          on_done(Fail(ErrorCode::kNotFound,
                       "wait_agents: unknown subagent id '" + id + "'"));
        }
        return {};
      }
      targets.push_back(it->second);
    }

    auto join = std::make_shared<WaitJoinState>();
    join->results.resize(targets.size());
    join->callback = std::move(on_done);

    for (std::size_t i = 0; i < targets.size(); ++i) {
      if (targets[i]->finished) {
        join->results[i] = targets[i]->final_result;
      } else {
        ++join->remaining;
      }
    }

    if (join->remaining == 0) {
      auto out = CollectWaitJoinResults(join->results);
      if (auto cb = std::move(join->callback)) {
        cb(std::move(out));
      }
      return {};
    }

    const pike::OpId wait_op = loop.CreateOp();
    join->op = wait_op;
    const std::shared_ptr<bool> is_alive = alive;

    for (std::size_t i = 0; i < targets.size(); ++i) {
      if (targets[i]->finished) {
        continue;
      }
      targets[i]->waiters.push_back(
          [this, is_alive, join,
           i](pike::Result<pike::tools::SubagentRunResult> res) {
            HandleWaitJoinSlotResult(is_alive, join, i, std::move(res));
          });
    }

    return pike::AsyncOp{
        .op = wait_op,
        .cancel = [this, is_alive, join,
                   targets]() { CancelWaitJoin(is_alive, join, targets); },
    };
  }
};

WorkspaceEngine::WorkspaceEngine(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

WorkspaceEngine::~WorkspaceEngine() = default;

Result<std::unique_ptr<WorkspaceEngine>> WorkspaceEngine::Create(
    pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
    pike::OffloadPool& offload_pool, Config config) {
  std::string default_ws =
      config.default_workspace_root.empty()
          ? detail::CurrentWorkingDirectory()
          : detail::NormalizePath(config.default_workspace_root);
  config.default_workspace_root = default_ws;

  std::string resolved_state = config.state_dir;
  if (resolved_state.empty() && !config.in_memory_store) {
    if (auto st = pike::config::ResolveStateDir(); st.has_value()) {
      resolved_state = std::move(*st);
    }
  }

  std::optional<SqliteSessionStore> created_store;
  if (config.in_memory_store) {
    created_store.emplace(SqliteSessionStore::InMemory(default_ws));
  } else {
    PIKE_ASSIGN_OR_RETURN(std::string db_path,
                          ResolveSessionDatabasePath(config.session_dir));
    PIKE_ASSIGN_OR_RETURN(SqliteSessionStore opened,
                          SqliteSessionStore::Open(db_path, default_ws));
    created_store.emplace(std::move(opened));
  }

  auto impl = std::make_unique<Impl>(
      loop, adapter, offload_pool, std::move(config), std::move(*created_store),
      std::move(resolved_state));
  return std::unique_ptr<WorkspaceEngine>{new WorkspaceEngine(std::move(impl))};
}

Result<SessionCoordinator*> WorkspaceEngine::OpenSession(
    SessionOpenSpec spec,
    std::optional<SessionCoordinator::Config> session_config_override,
    std::optional<pike::tools::ToolPipeline::Config> tool_config_override) {
  if ((spec.mode == SessionOpenSpec::Mode::kOpen ||
       spec.mode == SessionOpenSpec::Mode::kSessionId) &&
      (!spec.session_arg.empty() || !spec.session_id.empty())) {
    const std::string_view probe = !spec.session_id.empty()
                                       ? std::string_view{spec.session_id}
                                       : std::string_view{spec.session_arg};
    if (SessionCoordinator* existing = GetSession(probe);
        existing != nullptr && spec.fork_record_id.empty()) {
      return existing;
    }
  }

  SessionCoordinator::Config sess_cfg =
      session_config_override.has_value() ? std::move(*session_config_override)
                                          : impl_->config.base_session_config;
  pike::tools::ToolPipeline::Config tool_cfg =
      tool_config_override.has_value() ? std::move(*tool_config_override)
                                       : impl_->config.base_tool_config;

  PIKE_ASSIGN_OR_RETURN(
      Impl::ManagedSession * entry,
      impl_->CreateManagedSession(std::move(spec), std::move(sess_cfg),
                                  std::move(tool_cfg), /*depth=*/0));
  return entry->coordinator.get();
}

SessionCoordinator* WorkspaceEngine::GetSession(
    std::string_view session_id) noexcept {
  Impl::ManagedSession* m = impl_->FindManaged(session_id);
  return m != nullptr ? m->coordinator.get() : nullptr;
}

const SessionCoordinator* WorkspaceEngine::GetSession(
    std::string_view session_id) const noexcept {
  const Impl::ManagedSession* m = impl_->FindManaged(session_id);
  return m != nullptr ? m->coordinator.get() : nullptr;
}

pike::tools::ToolPipeline* WorkspaceEngine::GetSessionPipeline(
    std::string_view session_id) noexcept {
  Impl::ManagedSession* m = impl_->FindManaged(session_id);
  return m != nullptr ? m->pipeline.get() : nullptr;
}

Status WorkspaceEngine::CloseSession(std::string_view session_id) {
  for (auto it = impl_->sessions.begin(); it != impl_->sessions.end(); ++it) {
    const std::string cur_id = (*it)->coordinator
                                   ? (*it)->coordinator->Snapshot().session_id
                                   : (*it)->initial_session_id;
    if (cur_id == session_id || (*it)->initial_session_id == session_id) {
      if ((*it)->coordinator &&
          (*it)->coordinator->Snapshot().status != SessionStatus::kClosed) {
        (void)(*it)->coordinator->Submit(SessionCommand{InterruptRun{}});
        (void)(*it)->coordinator->Submit(
            SessionCommand{pike::session::CloseSession{}});
      }
      impl_->sessions.erase(it);
      return Ok();
    }
  }
  return Fail(ErrorCode::kNotFound,
              "session '" + std::string{session_id} + "' is not open");
}

std::vector<ActiveSessionInfo> WorkspaceEngine::ListActiveSessions() const {
  std::vector<ActiveSessionInfo> out;
  out.reserve(impl_->sessions.size());
  for (const auto& entry : impl_->sessions) {
    if (!entry->coordinator) {
      continue;
    }
    const ReadModelBase snap = entry->coordinator->Snapshot();
    out.push_back(ActiveSessionInfo{
        .session_id = snap.session_id,
        .parent_session_id = entry->parent_session_id,
        .agent_role = entry->agent_role,
        .workspace_root = snap.cwd.empty() ? entry->workspace_root : snap.cwd,
        .worktree_path = entry->worktree_path,
        .status = snap.status,
        .subagent_depth = entry->subagent_depth,
    });
  }
  return out;
}

bool WorkspaceEngine::HasActiveRuns() const noexcept {
  for (const auto& entry : impl_->sessions) {
    if (entry->coordinator && entry->coordinator->HasActiveWork()) {
      return true;
    }
  }
  return false;
}

pike::Task<Status> WorkspaceEngine::CleanupWorktree(std::string worktree_path,
                                                    pike::CancelToken token) {
  const std::string norm = detail::NormalizePath(worktree_path);
  if (norm.empty()) {
    co_return Fail(ErrorCode::kInvalidArgument,
                   "worktree_path must not be empty");
  }
  std::string parent_repo;
  for (auto it = impl_->managed_worktrees.begin();
       it != impl_->managed_worktrees.end(); ++it) {
    if (detail::PathsEqual(it->worktree_path, norm)) {
      parent_repo = it->parent_repo;
      impl_->managed_worktrees.erase(it);
      break;
    }
  }
  if (!parent_repo.empty()) {
    (void)co_await RunGit(
        impl_->git_procs,
        {"git", "-C", parent_repo, "worktree", "remove", "--force", norm},
        parent_repo, std::move(token));
  }
  std::error_code ec;
  fs::remove_all(fs::path{norm}, ec);
  co_return Ok();
}

pike::Task<Status> WorkspaceEngine::CleanupCleanWorktrees(
    pike::CancelToken token) {
  std::vector<Impl::ManagedWorktree> candidates = impl_->managed_worktrees;
  for (const Impl::ManagedWorktree& wt : candidates) {
    if (token.IsCancelled()) {
      co_return Fail(ErrorCode::kCancelled, "Operation aborted");
    }
    const GitExecResult st = co_await RunGit(
        impl_->git_procs,
        {"git", "-C", wt.worktree_path, "status", "--porcelain"},
        wt.worktree_path, token);
    if (st.ok && TrimOutput(st.stdout_text).empty()) {
      if (auto rm = co_await CleanupWorktree(wt.worktree_path, token);
          !rm.has_value()) {
        co_return rm;
      }
    }
  }
  co_return Ok();
}

pike::EventLoop& WorkspaceEngine::Loop() noexcept { return impl_->loop; }

pike::ai::ProviderAdapter& WorkspaceEngine::Adapter() noexcept {
  return impl_->adapter;
}

pike::OffloadPool& WorkspaceEngine::OffloadPool() noexcept {
  return impl_->offload_pool;
}

}  // namespace pike::session
