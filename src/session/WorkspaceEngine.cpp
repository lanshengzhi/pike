#include "pike/session/WorkspaceEngine.hpp"

#include "GeneratedId.hpp"
#include "ReadModelBroker.hpp"
#include "SessionMcpAttachment.hpp"
#include "SqliteSessionStore.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/WorkspaceSnapshotter.hpp"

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

GitProcAwaiter RunGit(pike::ProcDriver& procs, std::vector<std::string> argv,
                      std::string working_dir, pike::CancelToken token) {
  return GitProcAwaiter{procs, std::move(argv), std::move(working_dir),
                        std::move(token)};
}

class RunCompletionAwaiter {
 public:
  RunCompletionAwaiter(pike::EventLoop& loop, SessionCoordinator& coordinator,
                       pike::CancelToken token)
      : loop_(loop), coordinator_(coordinator), token_(std::move(token)) {}

  RunCompletionAwaiter(const RunCompletionAwaiter&) = delete;
  RunCompletionAwaiter& operator=(const RunCompletionAwaiter&) = delete;
  RunCompletionAwaiter(RunCompletionAwaiter&&) = delete;
  RunCompletionAwaiter& operator=(RunCompletionAwaiter&&) = delete;

  ~RunCompletionAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      state_->detached = true;
      state_->sub.Reset();
      if (state_->resume_timer != 0) {
        (void)loop_.CancelTimer(state_->resume_timer);
        state_->resume_timer = 0;
      }
    }
  }

  [[nodiscard]] bool await_ready() const noexcept { return false; }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto state = std::make_shared<SharedState>();
    state->awaiting = awaiting;
    state->suspending = true;
    state_ = state;

    pike::EventLoop* loop_ptr = &loop_;
    SessionCoordinator* coord_ptr = &coordinator_;

    state->sub = coordinator_.Subscribe(
        kLiveOnlySubscription, [loop_ptr, state](const ReadModelEvent& ev) {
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
            ScheduleResume(*loop_ptr, state);
          } else if (std::holds_alternative<SessionClosed>(patch->payload)) {
            state->done = true;
            state->outcome = RunFinished{
                .outcome = RunOutcome::kAborted,
                .error_code = "Cancelled",
                .error_message = "child session closed",
            };
            ScheduleResume(*loop_ptr, state);
          }
        });

    const ReadModelBase& snap = coordinator_.Snapshot();
    if (!state->done && snap.status != SessionStatus::kRunning &&
        !coordinator_.HasActiveWork()) {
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
      if (state_->resume_timer != 0) {
        (void)loop_.CancelTimer(state_->resume_timer);
        state_->resume_timer = 0;
      }
      return std::move(state_->outcome);
    }
    return RunFinished{.outcome = RunOutcome::kAborted};
  }

 private:
  struct SharedState {
    std::coroutine_handle<> awaiting{};
    ReadModelSubscription sub{};
    pike::OpId resume_timer{0};
    RunFinished outcome{};
    bool suspending{false};
    bool done{false};
    bool detached{false};
  };

  static void ScheduleResume(pike::EventLoop& loop,
                             std::shared_ptr<SharedState> st) {
    st->sub.Reset();
    if (!st->suspending && !st->detached && st->awaiting) {
      SharedState* const raw = st.get();
      raw->resume_timer = loop.ScheduleTimerAfter(
          pike::EventLoop::Milliseconds{0}, [st = std::move(st)]() {
            st->resume_timer = 0;
            if (!st->detached && st->awaiting) {
              const auto h = st->awaiting;
              st->awaiting = {};
              h.resume();
            }
          });
    }
  }

  pike::EventLoop& loop_;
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
    std::string parent_session_id{};
    std::string agent_role{"root"};
    std::string workspace_root{};
    std::string worktree_path{};
    std::size_t subagent_depth{0};
    // Declaration order enforces RAII destruction in exact reverse order:
    //   coordinator -> mcp (stops McpHost while ToolPipeline is alive) ->
    //   pipeline.
    std::unique_ptr<pike::tools::ToolPipeline> pipeline{};
    std::unique_ptr<detail::SessionMcpAttachment> mcp{};
    std::unique_ptr<SessionCoordinator> coordinator{};
  };

  struct ManagedWorktree {
    std::string parent_repo{};
    std::string worktree_path{};
    std::string child_session_id{};
    std::string base_tree_sha{};
    std::string base_head_sha{};
  };

  struct SubagentTrack {
    std::string agent_id{};
    std::string parent_session_id{};
    pike::tools::SubagentRole role{pike::tools::SubagentRole::kExplore};
    std::string task{};
    std::string model{};
    std::string worktree_path{};
    std::string base_tree_sha{};
    std::string base_head_sha{};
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
  pike::LifetimeOwner<Impl> lifetime{this};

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
    lifetime.Invalidate();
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

  template <typename Self>
  static auto FindManagedIn(Self& self, std::string_view session_id) noexcept {
    using Entry = std::conditional_t<std::is_const_v<Self>,
                                     const ManagedSession, ManagedSession>;
    if (session_id.empty()) {
      return static_cast<Entry*>(nullptr);
    }
    const auto locator = SplitSessionLocator(session_id);
    const std::string_view id =
        locator ? std::string_view{locator->second} : session_id;
    for (const auto& entry : self.sessions) {
      if (entry->coordinator == nullptr) {
        continue;
      }
      const auto& snapshot = entry->coordinator->Snapshot();
      if (snapshot.session_id != id) {
        continue;
      }
      if (locator.has_value()) {
        // A Session Locator is canonical across stores (GLOSSARY.md): the
        // database component must match too. A session that has not yet
        // published its locator belongs to the engine's own store.
        const auto active = SplitSessionLocator(snapshot.session_locator);
        const bool db_matches =
            active.has_value()
                ? detail::PathsEqual(active->first, locator->first)
                : (snapshot.persisted &&
                   detail::PathsEqual(self.store.db_path(), locator->first));
        if (!db_matches) {
          continue;
        }
      }
      return static_cast<Entry*>(entry.get());
    }
    return static_cast<Entry*>(nullptr);
  }

  ManagedSession* FindManaged(std::string_view session_id) noexcept {
    return FindManagedIn(*this, session_id);
  }

  const ManagedSession* FindManaged(
      std::string_view session_id) const noexcept {
    return FindManagedIn(*this, session_id);
  }

  ManagedSession* FindManaged(const SessionCoordinator* coord) noexcept {
    if (coord == nullptr) {
      return nullptr;
    }
    for (const auto& entry : sessions) {
      if (entry->coordinator.get() == coord) {
        return entry.get();
      }
    }
    return nullptr;
  }

  Status CloseManagedSession(
      std::vector<std::unique_ptr<ManagedSession>>::iterator it) {
    if ((*it)->coordinator &&
        (*it)->coordinator->Snapshot().status != SessionStatus::kClosed) {
      (void)(*it)->coordinator->Submit(SessionCommand{InterruptRun{}});
      (void)(*it)->coordinator->Submit(
          SessionCommand{pike::session::CloseSession{}});
    }
    sessions.erase(it);
    return Ok();
  }

  Status CloseManagedSession(std::string_view session_id) {
    if (ManagedSession* entry = FindManaged(session_id); entry != nullptr) {
      return CloseManagedSession(entry->coordinator.get());
    }
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' is not open");
  }

  Status CloseManagedSession(const SessionCoordinator* coord) {
    for (auto it = sessions.begin(); it != sessions.end(); ++it) {
      if (coord != nullptr && (*it)->coordinator.get() == coord) {
        return CloseManagedSession(it);
      }
    }
    return Fail(ErrorCode::kNotFound, "session coordinator is not open");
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

  std::string SnapshotsDirForWorktrees() const {
    if (!state_dir.empty()) {
      return pike::config::SnapshotsDir(state_dir);
    }
    return (fs::path{WorktreesBaseDir()} / ".snapshots").string();
  }

  void WireSubagentHandlers(ManagedSession& entry) {
    ManagedSession* session_ptr = &entry;
    const auto weak = lifetime.Weak();

    entry.pipeline->SetSubagentHandlers(
        [weak, session_ptr](
            const pike::tools::SubagentDelegateRequest& req,
            pike::tools::ToolPipeline::SubagentDelegateCallback on_done)
            -> pike::AsyncOp {
          Impl* self = weak.Get();
          if (self == nullptr) {
            if (on_done) {
              on_done(Fail(ErrorCode::kCancelled, "engine shutting down"));
            }
            return {};
          }
          return self->StartSubagentDelegation(*session_ptr, req,
                                               std::move(on_done));
        },
        [weak, session_ptr](
            const std::vector<std::string>& agent_ids,
            pike::tools::ToolPipeline::SubagentWaitCallback on_done)
            -> pike::AsyncOp {
          Impl* self = weak.Get();
          if (self == nullptr) {
            if (on_done) {
              on_done(Fail(ErrorCode::kCancelled, "engine shutting down"));
            }
            return {};
          }
          return self->StartWaitSubagents(*session_ptr, agent_ids,
                                          std::move(on_done));
        });
  }

  Result<ManagedSession*> CreateManagedSession(
      SessionOpenSpec spec, SessionCoordinator::Config sess_cfg,
      pike::tools::ToolPipeline::Config tool_cfg, std::size_t depth,
      McpOpenOptions mcp_options = {}) {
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

    tool_cfg.workspace_root = ws;
    const bool read_only_role =
        spec.agent_role == "explore" || spec.agent_role == "reviewer";
    // Read-only roles keep an empty sandbox workspace_root so their
    // readable_paths confinement (BuildSubagentSandbox) stays authoritative.
    if (!read_only_role) {
      tool_cfg.sandbox.workspace_root = ws;
    }
    if (tool_cfg.offload_pool == nullptr) {
      tool_cfg.offload_pool = &offload_pool;
    }
    if (tool_cfg.artifacts_dir.empty() && !state_dir.empty() &&
        !read_only_role) {
      tool_cfg.artifacts_dir = pike::config::ArtifactsDir(state_dir);
    }

    sess_cfg.sandbox.workspace_root = tool_cfg.sandbox.workspace_root;
    sess_cfg.user_bash_working_directory = ws;
    if (sess_cfg.offload_pool == nullptr) {
      sess_cfg.offload_pool = &offload_pool;
    }
    if (sess_cfg.resources.has_value() &&
        detail::NormalizePath(sess_cfg.resources->cwd) != ws) {
      sess_cfg.resources->cwd = ws;
      sess_cfg.initial_resources.reset();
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

    WorkspaceMcpMode effective_mcp_mode = config.mcp.mode;
    if (effective_mcp_mode == WorkspaceMcpMode::kDisabled) {
      if (mcp_options.discover_if_unconfigured) {
        effective_mcp_mode = WorkspaceMcpMode::kDiscoverConfig;
      } else if (!mcp_options.explicit_servers.empty()) {
        effective_mcp_mode = WorkspaceMcpMode::kExplicitOnly;
      }
    }
    const bool attach_mcp = depth == 0 && sess_cfg.mcp_runtime == nullptr &&
                            effective_mcp_mode != WorkspaceMcpMode::kDisabled;
    if (attach_mcp) {
      entry->mcp = std::make_unique<detail::SessionMcpAttachment>(
          loop, config.mcp, effective_mcp_mode,
          std::move(mcp_options.explicit_servers));
      sess_cfg.mcp_runtime = &entry->mcp->Port();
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

    // A loaded session that belongs to another directory moves the runtime
    // there (the coordinator re-roots its sandbox, user bash, policy gate, and
    // pipeline on construction); keep the engine's workspace record in step.
    if (const std::string& runtime_cwd =
            coordinator->CurrentConfig().user_bash_working_directory;
        !runtime_cwd.empty() && detail::NormalizePath(runtime_cwd) != ws) {
      entry->workspace_root = detail::NormalizePath(runtime_cwd);
    }

    entry->coordinator = std::move(coordinator);
    if (entry->mcp != nullptr) {
      const bool project_trusted =
          entry->coordinator->Snapshot().resources.project_trusted;
      entry->mcp->BindSession(*entry->coordinator, *entry->pipeline,
                              entry->workspace_root);
      PIKE_TRY(entry->mcp->Start(project_trusted, mcp_options.fail_fast));
    }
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

    const ReadModelBase& caller_snap = caller.coordinator->Snapshot();
    const std::string caller_sid = caller_snap.session_id;
    const std::string child_id = detail::GenerateSessionId();
    const std::size_t child_depth = caller.subagent_depth + 1;

    auto track = std::make_shared<SubagentTrack>();
    track->agent_id = child_id;
    track->parent_session_id = caller_sid;
    track->role = req.role;
    track->task = req.task;
    track->model = req.model.value_or(caller_snap.model);
    subagents.emplace(child_id, track);

    auto call_done =
        std::make_shared<pike::tools::ToolPipeline::SubagentDelegateCallback>(
            std::move(on_done));
    const pike::OpId outer_op = loop.CreateOp();
    const auto weak = lifetime.Weak();

    if (req.mode == pike::tools::SubagentRunMode::kWait) {
      track->waiters.push_back(
          [weak, call_done,
           outer_op](pike::Result<pike::tools::SubagentRunResult> res) {
            if (Impl* self = weak.Get()) {
              self->loop.Complete(outer_op);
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
            [weak, track]() {
              track->cancel_src.Cancel();
              if (Impl* self = weak.Get()) {
                if (ManagedSession* child = self->FindManaged(track->agent_id);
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

  struct ProvisionedWorktree {
    std::string path{};
    std::string base_tree_sha{};
    std::string base_head_sha{};
  };

  pike::Task<std::optional<ProvisionedWorktree>> ProvisionWorkerWorktree(
      std::string parent_ws, std::string agent_id, pike::CancelToken token) {
    const auto weak = lifetime.Weak();
    const GitExecResult check_head = co_await RunGit(
        git_procs, {"git", "-C", parent_ws, "rev-parse", "--verify", "HEAD"},
        parent_ws, token);
    if (!weak.Alive() || token.IsCancelled()) {
      co_return std::nullopt;
    }
    if (!check_head.ok) {
      co_return ProvisionedWorktree{};
    }
    std::string base_head_sha = TrimOutput(check_head.stdout_text);

    const std::string wt_base = WorktreesBaseDir();
    std::error_code ec;
    fs::create_directories(fs::path{wt_base}, ec);
    if (ec) {
      co_return ProvisionedWorktree{};
    }

    const std::string snapshots_dir = SnapshotsDirForWorktrees();
    std::string base_tree_sha;
    {
      pike::WorkspaceSnapshotter parent_snap{loop, git_procs, parent_ws,
                                             snapshots_dir, &offload_pool};
      auto cap = co_await parent_snap.CaptureTree(token);
      if (!weak.Alive() || token.IsCancelled()) {
        co_return std::nullopt;
      }
      if (cap.has_value() && cap->has_value() && !(*cap)->empty()) {
        base_tree_sha = std::move(**cap);
      }
    }

    const std::string candidate = (fs::path{wt_base} / agent_id).string();
    fs::remove_all(fs::path{candidate}, ec);
    const GitExecResult add_wt =
        co_await RunGit(git_procs,
                        {"git", "-C", parent_ws, "worktree", "add", "--detach",
                         candidate, "HEAD"},
                        parent_ws, token);
    if (!weak.Alive() || token.IsCancelled()) {
      co_return std::nullopt;
    }
    if (!add_wt.ok) {
      co_return ProvisionedWorktree{};
    }

    std::string normalized = detail::NormalizePath(candidate);
    if (!base_tree_sha.empty()) {
      pike::WorkspaceSnapshotter child_snap{loop, git_procs, normalized,
                                            snapshots_dir, &offload_pool};
      const Status restored =
          co_await child_snap.RestoreTree(base_tree_sha, token);
      if (!weak.Alive() || token.IsCancelled()) {
        (void)co_await RunGit(git_procs,
                              {"git", "-C", parent_ws, "worktree", "remove",
                               "--force", normalized},
                              parent_ws, pike::CancelToken{});
        fs::remove_all(fs::path{normalized}, ec);
        co_return std::nullopt;
      }
      if (!restored.has_value()) {
        base_tree_sha.clear();
      }
    }

    managed_worktrees.push_back(ManagedWorktree{
        .parent_repo = parent_ws,
        .worktree_path = normalized,
        .child_session_id = agent_id,
        .base_tree_sha = base_tree_sha,
        .base_head_sha = base_head_sha,
    });
    co_return ProvisionedWorktree{
        .path = std::move(normalized),
        .base_tree_sha = std::move(base_tree_sha),
        .base_head_sha = std::move(base_head_sha),
    };
  }

  pike::Task<Status> CleanupWorktreeImpl(std::string worktree_path,
                                         pike::CancelToken token) {
    std::vector<ManagedWorktree> snapshot = managed_worktrees;
    const std::string norm = detail::NormalizePath(worktree_path);
    if (norm.empty()) {
      co_return Fail(ErrorCode::kInvalidArgument,
                     "worktree_path must not be empty");
    }
    std::string parent_repo;
    for (const ManagedWorktree& wt : snapshot) {
      if (detail::PathsEqual(wt.worktree_path, norm)) {
        parent_repo = wt.parent_repo;
        break;
      }
    }
    std::erase_if(managed_worktrees, [&](const ManagedWorktree& wt) {
      return detail::PathsEqual(wt.worktree_path, norm);
    });
    if (!parent_repo.empty()) {
      (void)co_await RunGit(
          git_procs,
          {"git", "-C", parent_repo, "worktree", "remove", "--force", norm},
          parent_repo, std::move(token));
    }
    std::error_code ec;
    fs::remove_all(fs::path{norm}, ec);
    co_return Ok();
  }

  pike::LinuxSandboxSpec BuildSubagentSandbox(
      pike::tools::SubagentRole role, const std::string& parent_ws,
      const std::string& child_ws) const {
    pike::LinuxSandboxSpec child_sb = config.base_session_config.sandbox;
    if (role == pike::tools::SubagentRole::kExplore) {
      child_sb.enabled = true;
      child_sb.allow_network = false;
      child_sb.workspace_root.clear();
      child_sb.readable_paths = {child_ws};
      child_sb.writable_paths = {"/dev/null"};
      return child_sb;
    }
    if (role == pike::tools::SubagentRole::kReviewer) {
      // Reviewers read the workspace and may run checks, but never mutate it:
      // writes are confined to scratch space outside the workspace.
      child_sb.enabled = true;
      child_sb.allow_network = false;
      child_sb.workspace_root.clear();
      child_sb.readable_paths = {child_ws};
      child_sb.writable_paths = {"/dev/null"};
      if (!state_dir.empty()) {
        const std::string scratch =
            (fs::path{state_dir} / "reviewer-scratch").string();
        std::error_code ec;
        fs::create_directories(scratch, ec);
        // Landlock write access on an ancestor overrides read-only access on
        // its descendants. Grant scratch only when it and the reviewed tree
        // are disjoint in both directions.
        if (!ec && !pike::config::IsPathWithinCanonical(child_ws, scratch) &&
            !pike::config::IsPathWithinCanonical(scratch, child_ws)) {
          child_sb.writable_paths.push_back(scratch);
        }
      }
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
    bool clean{true};
  };

  pike::Task<std::optional<WorktreeGitSummary>> CollectWorktreeGitSummary(
      std::string worktree_path, std::string base_tree_sha,
      std::string base_head_sha, pike::CancelToken token) {
    const auto weak = lifetime.Weak();
    WorktreeGitSummary out;

    const GitExecResult head_res = co_await RunGit(
        git_procs,
        {"git", "-C", worktree_path, "rev-parse", "--verify", "HEAD"},
        worktree_path, token);
    if (!weak.Alive() || token.IsCancelled()) {
      co_return std::nullopt;
    }
    const std::string cur_head =
        head_res.ok ? TrimOutput(head_res.stdout_text) : std::string{};
    const bool head_moved = !base_head_sha.empty() && !cur_head.empty() &&
                            cur_head != base_head_sha;

    if (!base_tree_sha.empty()) {
      pike::WorkspaceSnapshotter wt_snap{loop, git_procs, worktree_path,
                                         SnapshotsDirForWorktrees(),
                                         &offload_pool};
      auto cur_tree = co_await wt_snap.CaptureTree(token);
      if (!weak.Alive() || token.IsCancelled()) {
        co_return std::nullopt;
      }
      if (cur_tree.has_value() && cur_tree->has_value() &&
          !(*cur_tree)->empty()) {
        const std::string now_sha = std::move(**cur_tree);
        if (now_sha == base_tree_sha) {
          out.clean = !head_moved;
          co_return out;
        }
        out.clean = false;
        const GitExecResult st_res =
            co_await RunGit(git_procs,
                            {"git", "-C", worktree_path, "diff",
                             "--name-status", base_tree_sha, now_sha},
                            worktree_path, token);
        if (!weak.Alive() || token.IsCancelled()) {
          co_return std::nullopt;
        }
        if (st_res.ok) {
          out.status = TrimOutput(st_res.stdout_text);
        }
        const GitExecResult diff_res =
            co_await RunGit(git_procs,
                            {"git", "-C", worktree_path, "diff", "--stat",
                             base_tree_sha, now_sha},
                            worktree_path, token);
        if (!weak.Alive() || token.IsCancelled()) {
          co_return std::nullopt;
        }
        if (diff_res.ok) {
          out.diff_stat = TrimOutput(diff_res.stdout_text);
        }
        co_return out;
      }
    }

    const GitExecResult st_res = co_await RunGit(
        git_procs, {"git", "-C", worktree_path, "status", "--short"},
        worktree_path, token);
    if (!weak.Alive() || token.IsCancelled()) {
      co_return std::nullopt;
    }
    if (st_res.ok) {
      out.status = TrimOutput(st_res.stdout_text);
    }
    const GitExecResult diff_res = co_await RunGit(
        git_procs, {"git", "-C", worktree_path, "diff", "--stat", "HEAD"},
        worktree_path, token);
    if (!weak.Alive() || token.IsCancelled()) {
      co_return std::nullopt;
    }
    if (diff_res.ok) {
      out.diff_stat = TrimOutput(diff_res.stdout_text);
    }
    out.clean = out.status.empty() && out.diff_stat.empty() && !head_moved;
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

  struct DelegatedApprovalRelay {
    pike::WeakHandle<Impl> engine{};
    std::string parent_sid{};
    std::string child_sid{};
    std::string summary_prefix{};
    std::unordered_map<std::string, std::string> parent_id_by_child_id{};

    void CancelAllOnParent() {
      Impl* eng = engine.Get();
      if (eng == nullptr || parent_id_by_child_id.empty()) {
        parent_id_by_child_id.clear();
        return;
      }
      auto pending = std::move(parent_id_by_child_id);
      parent_id_by_child_id.clear();
      if (ManagedSession* parent = eng->FindManaged(parent_sid);
          parent != nullptr && parent->coordinator != nullptr) {
        for (const auto& [_, parent_appr_id] : pending) {
          parent->coordinator->CancelDelegatedApproval(parent_appr_id);
        }
      }
    }
  };

  ReadModelSubscription AttachSubagentApprovalRelay(
      SessionCoordinator& child_coord, const std::string& caller_sid,
      const std::string& child_sid, const std::string& role_name,
      std::shared_ptr<DelegatedApprovalRelay>& out_relay) {
    auto relay =
        std::make_shared<DelegatedApprovalRelay>(DelegatedApprovalRelay{
            .engine = lifetime.Weak(),
            .parent_sid = caller_sid,
            .child_sid = child_sid,
            .summary_prefix =
                "[subagent " + role_name + ":" + child_sid.substr(0, 8) + "] ",
        });
    out_relay = relay;

    return child_coord.Subscribe(
        kLiveOnlySubscription, [relay](const ReadModelEvent& ev) {
          Impl* eng = relay->engine.Get();
          if (eng == nullptr) {
            return;
          }
          const auto* patch = std::get_if<ReadModelPatch>(&ev);
          if (patch == nullptr) {
            return;
          }
          if (const auto* req_patch =
                  std::get_if<ApprovalRequested>(&patch->payload)) {
            const std::string child_appr_id = req_patch->approval.approval_id;
            ManagedSession* parent = eng->FindManaged(relay->parent_sid);
            if (parent == nullptr || parent->coordinator == nullptr) {
              (void)eng->loop.ScheduleTimerAfter(
                  pike::EventLoop::Milliseconds{0}, [relay, child_appr_id]() {
                    Impl* cur = relay->engine.Get();
                    if (cur == nullptr) {
                      return;
                    }
                    if (ManagedSession* child =
                            cur->FindManaged(relay->child_sid);
                        child != nullptr && child->coordinator != nullptr) {
                      (void)child->coordinator->Submit(
                          SessionCommand{ResolveApproval{
                              .approval_id = child_appr_id,
                              .decision = ApprovalDecision::kReject,
                          }});
                    }
                  });
              return;
            }

            PendingApproval forwarded = req_patch->approval;
            forwarded.approval_id.clear();
            forwarded.summary = relay->summary_prefix + forwarded.summary;

            const std::string parent_appr_id =
                parent->coordinator->EnqueueDelegatedApproval(
                    std::move(forwarded),
                    [relay, child_appr_id](pike::Result<ApprovalDecision> dec) {
                      relay->parent_id_by_child_id.erase(child_appr_id);
                      Impl* cur = relay->engine.Get();
                      if (cur == nullptr) {
                        return;
                      }
                      const ApprovalDecision effective =
                          dec.has_value() ? *dec : ApprovalDecision::kReject;
                      if (ManagedSession* child =
                              cur->FindManaged(relay->child_sid);
                          child != nullptr && child->coordinator != nullptr) {
                        (void)child->coordinator->Submit(
                            SessionCommand{ResolveApproval{
                                .approval_id = child_appr_id,
                                .decision = effective,
                            }});
                      }
                    });
            relay->parent_id_by_child_id[child_appr_id] = parent_appr_id;
          } else if (const auto* res_patch =
                         std::get_if<ApprovalResolved>(&patch->payload)) {
            const auto it =
                relay->parent_id_by_child_id.find(res_patch->approval_id);
            if (it == relay->parent_id_by_child_id.end()) {
              return;
            }
            const std::string parent_appr_id = std::move(it->second);
            relay->parent_id_by_child_id.erase(it);
            if (ManagedSession* parent = eng->FindManaged(relay->parent_sid);
                parent != nullptr && parent->coordinator != nullptr) {
              parent->coordinator->CancelDelegatedApproval(parent_appr_id);
            }
          }
        });
  }

  struct SubagentPreparedConfigs {
    SessionCoordinator::Config session_cfg{};
    pike::tools::ToolPipeline::Config tool_cfg{};
    ApprovalPolicyMode approval_mode{ApprovalPolicyMode::kAutoApprove};
  };

  SubagentPreparedConfigs PrepareSubagentConfigs(
      const std::string& caller_sid, const std::string& parent_ws,
      const std::string& child_ws, std::size_t child_depth,
      pike::tools::SubagentRole role, const std::string& model_override) {
    ApprovalPolicyMode inherited_approval_mode =
        config.base_session_config.approval_mode;
    std::string parent_config_dir;
    std::vector<pike::config::SystemPromptSection> inherited_ctx_sections;
    if (ManagedSession* parent_sess = FindManaged(caller_sid);
        parent_sess != nullptr && parent_sess->coordinator != nullptr) {
      inherited_approval_mode = parent_sess->coordinator->ApprovalMode();
      const SessionCoordinator::Config& pcfg =
          parent_sess->coordinator->CurrentConfig();
      parent_config_dir =
          pcfg.resources.has_value()
              ? pcfg.resources->config_dir
              : parent_sess->coordinator->Snapshot().resources.config_dir;
      for (const pike::config::SystemPromptSection& sec :
           pcfg.system_prompt_sections) {
        if (sec.name == "project_context" || sec.name == "context_files") {
          inherited_ctx_sections.push_back(sec);
        }
      }
    }

    pike::LinuxSandboxSpec child_sb =
        BuildSubagentSandbox(role, parent_ws, child_ws);

    pike::tools::ToolPipeline::Config tool_cfg = config.base_tool_config;
    tool_cfg.workspace_root = child_ws;
    if (role == pike::tools::SubagentRole::kExplore ||
        role == pike::tools::SubagentRole::kReviewer) {
      // Exec/search tools otherwise add artifacts_dir as an independent write
      // root, which can re-open a workspace confined by child_sb.
      tool_cfg.artifacts_dir.clear();
    }
    tool_cfg.selection = {};
    tool_cfg.initial_active_tools = ActiveToolsForSubagent(
        role,
        /*allow_nested_subagents=*/child_depth < config.max_subagent_depth);
    tool_cfg.sandbox = child_sb;

    SessionCoordinator::Config sess_cfg = config.base_session_config;
    std::vector<pike::config::ContextFile> ctx_files =
        pike::config::DiscoverContextFiles(child_ws, parent_config_dir);
    if (!ctx_files.empty()) {
      sess_cfg.system_prompt_sections =
          pike::config::BuildSystemPromptSections({
              .custom_prompt = std::string{SystemPromptForSubagent(role)},
              .context_files = std::move(ctx_files),
          });
    } else {
      sess_cfg.system_prompt_sections.clear();
      sess_cfg.system_prompt_sections.push_back(
          pike::config::SystemPromptSection{
              .name = "preamble",
              .text = std::string{SystemPromptForSubagent(role)},
          });
      for (pike::config::SystemPromptSection& sec : inherited_ctx_sections) {
        sess_cfg.system_prompt_sections.push_back(std::move(sec));
      }
    }
    sess_cfg.system_prompt = pike::config::RenderSystemPromptSections(
        sess_cfg.system_prompt_sections);
    sess_cfg.resources.reset();
    sess_cfg.initial_resources.reset();
    sess_cfg.mcp_runtime = nullptr;
    sess_cfg.user_bash_working_directory = child_ws;
    sess_cfg.sandbox = std::move(child_sb);
    sess_cfg.approval_mode = inherited_approval_mode;
    if (!model_override.empty()) {
      sess_cfg.model = model_override;
    }

    return SubagentPreparedConfigs{
        .session_cfg = std::move(sess_cfg),
        .tool_cfg = std::move(tool_cfg),
        .approval_mode = inherited_approval_mode,
    };
  }

  std::pair<std::string, std::string> ExtractFinishedSubagentOutput(
      std::string_view agent_id, const std::string& fallback_model,
      const RunFinished& fin) {
    std::string child_model = fallback_model;
    std::string summary;
    if (ManagedSession* finished_child = FindManaged(agent_id);
        finished_child != nullptr && finished_child->coordinator != nullptr) {
      const ReadModelBase& child_snap = finished_child->coordinator->Snapshot();
      child_model = child_snap.model;
      summary = ExtractLastAssistantText(child_snap).value_or(std::string{});
    }
    if (summary.empty() && !fin.error_message.empty()) {
      summary = fin.error_message;
    }
    return {std::move(child_model), std::move(summary)};
  }

  static void DispatchSubagentCompletionWaiters(
      SubagentTrack& track, const RunFinished& fin,
      const pike::CancelToken& token) {
    auto waiters = std::move(track.waiters);
    track.waiters.clear();
    const bool cancelled =
        fin.outcome == RunOutcome::kAborted && token.IsCancelled();
    for (auto& w : waiters) {
      if (!w) {
        continue;
      }
      if (cancelled) {
        w(Fail(ErrorCode::kCancelled, "Operation aborted"));
      } else {
        w(track.final_result);
      }
    }
  }

  pike::Task<void> RunSubagentCoroutine(
      std::string caller_sid, std::string parent_ws, std::size_t child_depth,
      pike::tools::SubagentDelegateRequest req,
      std::shared_ptr<SubagentTrack> track,
      std::shared_ptr<pike::tools::ToolPipeline::SubagentDelegateCallback>
          async_start_cb,
      pike::OpId outer_op) {
    const auto weak = lifetime.Weak();
    pike::CancelToken token = track->cancel_src.Token();
    const std::string role_name{pike::tools::SubagentRoleName(req.role)};

    std::string child_ws = parent_ws;
    std::string worktree_path;
    if (req.role == pike::tools::SubagentRole::kWorker && !parent_ws.empty()) {
      const auto provisioned =
          co_await ProvisionWorkerWorktree(parent_ws, track->agent_id, token);
      if (!weak.Alive()) {
        co_return;
      }
      if (!provisioned.has_value()) {
        FailSubagentEarly(
            req, *track, async_start_cb, outer_op,
            MakeError(ErrorCode::kCancelled, "Operation aborted"));
        co_return;
      }
      if (!provisioned->path.empty()) {
        worktree_path = provisioned->path;
        child_ws = worktree_path;
        track->worktree_path = worktree_path;
        track->base_tree_sha = provisioned->base_tree_sha;
        track->base_head_sha = provisioned->base_head_sha;
      }
    }

    SubagentPreparedConfigs prepared = PrepareSubagentConfigs(
        caller_sid, parent_ws, child_ws, child_depth, req.role, track->model);

    SessionOpenSpec child_spec;
    child_spec.mode = SessionOpenSpec::Mode::kNew;
    child_spec.session_id = track->agent_id;
    child_spec.name = role_name + ": " + req.task.substr(0, 48);
    child_spec.cwd = child_ws;
    child_spec.parent_session_id = caller_sid;
    child_spec.agent_role = role_name;
    child_spec.worktree_path = worktree_path;

    auto created = CreateManagedSession(
        std::move(child_spec), std::move(prepared.session_cfg),
        std::move(prepared.tool_cfg), child_depth);
    if (!created.has_value()) {
      if (!worktree_path.empty()) {
        (void)co_await CleanupWorktreeImpl(worktree_path, pike::CancelToken{});
        if (!weak.Alive()) {
          co_return;
        }
        track->worktree_path.clear();
      }
      FailSubagentEarly(req, *track, async_start_cb, outer_op, created.error());
      co_return;
    }
    ManagedSession* child = *created;

    std::shared_ptr<DelegatedApprovalRelay> approval_relay;
    ReadModelSubscription approval_sub;
    if (prepared.approval_mode == ApprovalPolicyMode::kInteractiveAsk) {
      approval_sub = AttachSubagentApprovalRelay(*child->coordinator,
                                                 caller_sid, track->agent_id,
                                                 role_name, approval_relay);
    }

    class SubagentCleanupGuard {
     public:
      SubagentCleanupGuard(ReadModelSubscription& sub,
                           std::shared_ptr<DelegatedApprovalRelay>& relay)
          : sub_(sub), relay_(relay) {}
      ~SubagentCleanupGuard() {
        sub_.Reset();
        if (relay_ != nullptr) {
          relay_->CancelAllOnParent();
        }
      }
      SubagentCleanupGuard(const SubagentCleanupGuard&) = delete;
      SubagentCleanupGuard& operator=(const SubagentCleanupGuard&) = delete;
      SubagentCleanupGuard(SubagentCleanupGuard&&) = delete;
      SubagentCleanupGuard& operator=(SubagentCleanupGuard&&) = delete;

     private:
      ReadModelSubscription& sub_;
      std::shared_ptr<DelegatedApprovalRelay>& relay_;
    } cleanup_guard{approval_sub, approval_relay};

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
      approval_sub.Reset();
      if (approval_relay != nullptr) {
        approval_relay->CancelAllOnParent();
      }
      (void)CloseManagedSession(track->agent_id);
      if (!worktree_path.empty()) {
        (void)co_await CleanupWorktreeImpl(worktree_path, pike::CancelToken{});
        if (!weak.Alive()) {
          co_return;
        }
        track->worktree_path.clear();
      }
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
        co_await RunCompletionAwaiter{loop, *child->coordinator, token};
    if (!weak.Alive()) {
      co_return;
    }

    approval_sub.Reset();
    if (approval_relay != nullptr) {
      approval_relay->CancelAllOnParent();
    }

    auto [child_model, summary] =
        ExtractFinishedSubagentOutput(track->agent_id, track->model, fin);
    (void)CloseManagedSession(track->agent_id);

    WorktreeGitSummary git_info;
    if (req.role == pike::tools::SubagentRole::kWorker &&
        !worktree_path.empty()) {
      const auto collected = co_await CollectWorktreeGitSummary(
          worktree_path, track->base_tree_sha, track->base_head_sha,
          pike::CancelToken{});
      if (!collected.has_value()) {
        co_return;
      }
      git_info = *collected;
      if (git_info.clean) {
        (void)co_await CleanupWorktreeImpl(worktree_path, pike::CancelToken{});
        if (!weak.Alive()) {
          co_return;
        }
        worktree_path.clear();
        track->worktree_path.clear();
      }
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
                                   req.task, child_model, worktree_path,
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
    DispatchSubagentCompletionWaiters(*track, fin, token);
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

  static void HandleWaitJoinSlotResult(
      const pike::WeakHandle<Impl>& owner,
      const std::shared_ptr<WaitJoinState>& join, std::size_t index,
      pike::Result<pike::tools::SubagentRunResult> res) {
    if (join->completed) {
      return;
    }
    if (!res.has_value()) {
      join->completed = true;
      if (Impl* self = owner.Get()) {
        self->loop.Complete(join->op);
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
    if (Impl* self = owner.Get()) {
      self->loop.Complete(join->op);
    }
    if (auto cb = std::move(join->callback)) {
      cb(std::move(out));
    }
  }

  static void CancelWaitJoin(
      const pike::WeakHandle<Impl>& owner,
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
      if (Impl* self = owner.Get()) {
        if (ManagedSession* child = self->FindManaged(t->agent_id);
            child != nullptr && child->coordinator != nullptr) {
          (void)child->coordinator->Submit(SessionCommand{InterruptRun{}});
        }
      }
    }
    if (Impl* self = owner.Get()) {
      self->loop.Complete(join->op);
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
    const auto weak = lifetime.Weak();

    for (std::size_t i = 0; i < targets.size(); ++i) {
      if (targets[i]->finished) {
        continue;
      }
      targets[i]->waiters.push_back(
          [weak, join, i](pike::Result<pike::tools::SubagentRunResult> res) {
            HandleWaitJoinSlotResult(weak, join, i, std::move(res));
          });
    }

    return pike::AsyncOp{
        .op = wait_op,
        .cancel = [weak, join,
                   targets]() { CancelWaitJoin(weak, join, targets); },
    };
  }
};

WorkspaceEngine::WorkspaceEngine(PassKey, std::unique_ptr<Impl> impl)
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
  return std::make_unique<WorkspaceEngine>(PassKey{}, std::move(impl));
}

Result<SessionCoordinator*> WorkspaceEngine::OpenSession(
    SessionOpenSpec spec,
    std::optional<SessionCoordinator::Config> session_config_override,
    std::optional<pike::tools::ToolPipeline::Config> tool_config_override,
    McpOpenOptions mcp_options) {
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
                                  std::move(tool_cfg), /*depth=*/0,
                                  std::move(mcp_options)));
  return entry->coordinator.get();
}

void WorkspaceEngine::UpdateBaseModel(std::string model, std::string provider) {
  impl_->config.base_session_config.model = std::move(model);
  if (!provider.empty() || impl_->config.base_session_config.model.empty()) {
    impl_->config.base_session_config.provider = std::move(provider);
  }
}

void WorkspaceEngine::RefreshSessionModelMetadata() {
  for (const auto& entry : impl_->sessions) {
    if (entry->coordinator) {
      entry->coordinator->RefreshModelMetadata();
    }
  }
}

void WorkspaceEngine::ClearActiveModels() {
  impl_->config.base_session_config.model.clear();
  impl_->config.base_session_config.provider.clear();
  impl_->config.base_session_config.compaction.context_window_tokens = 0;
  for (const auto& entry : impl_->sessions) {
    if (entry->coordinator && !entry->coordinator->HasActiveWork()) {
      entry->coordinator->ClearActiveModel();
    }
  }
}

pike::AsyncOp WorkspaceEngine::WatchSessionMcpStartup(
    const SessionCoordinator* session,
    std::move_only_function<void(Status)> on_complete) {
  if (Impl::ManagedSession* m = impl_->FindManaged(session);
      m != nullptr && m->mcp != nullptr) {
    return m->mcp->WatchStartup(std::move(on_complete));
  }
  if (on_complete) {
    on_complete(Ok());
  }
  return {};
}

std::size_t WorkspaceEngine::McpToolCount() const noexcept {
  std::size_t total = 0;
  for (const auto& entry : impl_->sessions) {
    if (entry->mcp != nullptr) {
      total += entry->mcp->ToolCount();
    }
  }
  return total;
}

bool WorkspaceEngine::McpStartupPending() const noexcept {
  for (const auto& entry : impl_->sessions) {
    if (entry->mcp != nullptr && entry->mcp->IsStartupPending()) {
      return true;
    }
  }
  return false;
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
    const SessionCoordinator* session) noexcept {
  Impl::ManagedSession* m = impl_->FindManaged(session);
  return m != nullptr ? m->pipeline.get() : nullptr;
}

const SessionCoordinator::Config& WorkspaceEngine::BaseSessionConfig()
    const noexcept {
  return impl_->config.base_session_config;
}

Status WorkspaceEngine::CloseSession(SessionCoordinator* session) {
  return impl_->CloseManagedSession(session);
}

std::vector<ActiveSessionInfo> WorkspaceEngine::ListActiveSessions() const {
  std::vector<ActiveSessionInfo> out;
  out.reserve(impl_->sessions.size());
  for (const auto& entry : impl_->sessions) {
    if (!entry->coordinator) {
      continue;
    }
    const ReadModelBase& snap = entry->coordinator->Snapshot();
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
  std::vector<Impl::ManagedWorktree> snapshot = impl_->managed_worktrees;
  const std::string norm = detail::NormalizePath(worktree_path);
  if (norm.empty()) {
    co_return Fail(ErrorCode::kInvalidArgument,
                   "worktree_path must not be empty");
  }
  std::string parent_repo;
  for (const Impl::ManagedWorktree& wt : snapshot) {
    if (detail::PathsEqual(wt.worktree_path, norm)) {
      parent_repo = wt.parent_repo;
      break;
    }
  }
  std::erase_if(impl_->managed_worktrees, [&](const Impl::ManagedWorktree& wt) {
    return detail::PathsEqual(wt.worktree_path, norm);
  });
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
    if (impl_->FindManaged(wt.child_session_id) != nullptr) {
      continue;
    }
    const auto summary = co_await impl_->CollectWorktreeGitSummary(
        wt.worktree_path, wt.base_tree_sha, wt.base_head_sha, token);
    if (!summary.has_value()) {
      co_return Fail(ErrorCode::kCancelled, "Operation aborted");
    }
    if (summary->clean) {
      if (auto rm =
              co_await impl_->CleanupWorktreeImpl(wt.worktree_path, token);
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
