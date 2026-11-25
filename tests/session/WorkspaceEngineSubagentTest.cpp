#include <doctest/doctest.h>

#include "SessionTestHelpers.hpp"
#include "TempSessionDb.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/ProcDriver.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::session::ActiveSubagent;
using pike::session::AssistantTurnRecord;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RunOutcome;
using pike::session::SessionOpenSpec;
using pike::session::SubagentExecutionRecord;
using pike::session::SubagentLifecycle;
using pike::session::SubagentStateChanged;
using pike::session::SubmitPrompt;
using pike::session::WorkspaceEngine;

class TempDir {
 public:
  explicit TempDir(const char* prefix = "/tmp/pike-ws-engine-XXXXXX") {
    std::vector<char> tmpl(prefix, prefix + std::strlen(prefix) + 1);
    if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

void WriteTextFile(const std::string& path, std::string_view content) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  REQUIRE(f != nullptr);
  if (!content.empty()) {
    REQUIRE(std::fwrite(content.data(), 1, content.size(), f) ==
            content.size());
  }
  REQUIRE(std::fclose(f) == 0);
}

std::string ReadTextFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  REQUIRE(f != nullptr);
  std::string out;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    out.append(buf, n);
  }
  REQUIRE(std::fclose(f) == 0);
  return out;
}

bool RunProcSync(pike::EventLoop& loop, std::vector<std::string> argv,
                 const std::string& cwd) {
  pike::ProcDriver procs{loop};
  pike::ProcDriver::SpawnConfig cfg{
      .max_output_bytes = 65536,
      .retain_output = true,
      .deadline = pike::EventLoop::Now() + std::chrono::seconds{15},
      .working_directory = cwd,
  };
  cfg.env_set.emplace_back("GIT_TERMINAL_PROMPT", "0");

  const pike::OpId done_op = loop.CreateOp();
  bool ok = false;
  auto spawned = procs.Spawn(
      std::move(argv), std::move(cfg), pike::ProcDriver::OutputCallback{},
      [&loop, done_op, &ok](pike::OpId,
                            const pike::ProcDriver::Outcome& outcome) {
        ok = (outcome.reason == pike::ProcDriver::ExitReason::kExited &&
              outcome.exit_code == 0);
        loop.Complete(done_op);
      });
  if (!spawned.has_value()) {
    loop.Complete(done_op);
    return false;
  }
  const auto st =
      loop.RunUntil(done_op, pike::EventLoop::Now() + std::chrono::seconds{15});
  return st.has_value() && ok;
}

bool HasToolNamed(const InferenceRequest& req, std::string_view name) {
  return std::any_of(
      req.tools.begin(), req.tools.end(),
      [name](const pike::ai::ToolSchema& s) { return s.name == name; });
}

template <typename T>
T RunTaskSync(pike::EventLoop& loop, pike::Task<T> task) {
  std::optional<T> out;
  pike::AsyncOp started = pike::StartTask(
      loop, std::move(task), [&out](T val) { out.emplace(std::move(val)); });
  if (!out.has_value() && started.op != 0) {
    const auto st = loop.RunUntil(
        started.op, pike::EventLoop::Now() + std::chrono::seconds{15});
    REQUIRE(st.has_value());
  }
  REQUIRE(out.has_value());
  return std::move(*out);
}

}  // namespace

TEST_CASE(
    "WorkspaceEngine: explore subagent runs with read-only toolset and "
    "persists lineage + SubagentExecutionRecord") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  TempDir state_dir;
  pike::test::TempSessionDb session_db;
  WriteTextFile(workspace.Path() + "/note.txt", "greeting = alpha-42\n");

  MockScript script;
  script.turns = {
      // Turn 0 (root): delegate explore subagent synchronously.
      MockTurn{
          .events =
              {ToolCall{
                   .id = "call_deg",
                   .name = "delegate_agent",
                   .arguments =
                       R"({"role":"explore","task":"Find greeting in note.txt","mode":"wait"})"},
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      // Turn 1 (explore child): read note.txt.
      MockTurn{.events = {ToolCall{.id = "child_read",
                                   .name = "read",
                                   .arguments = R"({"path":"note.txt"})"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      // Turn 2 (explore child): concise summary.
      MockTurn{.events = {TextDelta{.text = "Found alpha-42 at note.txt:1."},
                          StreamFinished{.reason = FinishReason::kStop}}},
      // Turn 3 (root): synthesize final answer.
      MockTurn{.events = {TextDelta{.text = "Root confirmed alpha-42."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.session_dir = session_db.path();
  cfg.state_dir = state_dir.Path();
  cfg.max_subagent_depth = 1;
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  SessionOpenSpec spec;
  spec.mode = SessionOpenSpec::Mode::kNew;
  spec.cwd = workspace.Path();
  auto root_res = (*engine)->OpenSession(spec);
  REQUIRE(root_res.has_value());
  pike::session::SessionCoordinator& root = **root_res;

  std::vector<SubagentLifecycle> observed_states;
  auto sub = root.Subscribe(64, [&observed_states](const ReadModelEvent& ev) {
    if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
      if (const auto* sc = std::get_if<SubagentStateChanged>(&patch->payload)) {
        observed_states.push_back(sc->subagent.status);
      }
    }
  });

  const auto run_st = pike::test::SubmitPromptAndWait(
      loop, root, SubmitPrompt{.prompt = "Inspect note.txt via explore"});
  REQUIRE(run_st.has_value());

  REQUIRE(adapter.Requests().size() == 4);
  const InferenceRequest& child_req = adapter.Requests()[1];
  CHECK(HasToolNamed(child_req, "read"));
  CHECK(HasToolNamed(child_req, "grep"));
  CHECK(HasToolNamed(child_req, "find"));
  CHECK_FALSE(HasToolNamed(child_req, "write"));
  CHECK_FALSE(HasToolNamed(child_req, "edit"));
  CHECK_FALSE(HasToolNamed(child_req, "bash"));
  CHECK_FALSE(HasToolNamed(child_req, "exec_command"));
  CHECK_FALSE(HasToolNamed(child_req, "apply_patch"));
  // max_subagent_depth = 1 prevents nested delegation at depth 1.
  CHECK_FALSE(HasToolNamed(child_req, "delegate_agent"));

  REQUIRE(observed_states.size() >= 2);
  CHECK(observed_states.front() == SubagentLifecycle::kRunning);
  CHECK(observed_states.back() == SubagentLifecycle::kCompleted);

  const auto snap = root.Snapshot();
  bool found_subagent_record = false;
  for (const auto& rec : snap.records) {
    if (const auto* sr = std::get_if<SubagentExecutionRecord>(&rec.record)) {
      found_subagent_record = true;
      CHECK(sr->agent_role == "explore");
      CHECK(sr->success);
      CHECK(sr->result_summary.find("alpha-42") != std::string::npos);
    }
  }
  CHECK(found_subagent_record);

  auto sessions = pike::session::ListAllPersistedSessions(session_db.path());
  REQUIRE(sessions.has_value());
  REQUIRE(sessions->size() == 2);
  bool saw_child_in_db = false;
  for (const auto& s : *sessions) {
    if (s.session_id != snap.session_id) {
      saw_child_in_db = true;
      CHECK(s.agent_role == "explore");
      CHECK(s.parent_session_path.find(snap.session_id) != std::string::npos);
    }
  }
  CHECK(saw_child_in_db);
}

TEST_CASE(
    "WorkspaceEngine: async delegate_agent fan-out and wait_agents fan-in") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  TempDir state_dir;

  // Turn 0 (root): spawn 2 async explore agents in one batch!
  // Turn 1 & 2 (children A & B): complete concurrently on timers.
  // Turn 3 (root): wait_agents? Wait — root doesn't know random generated IDs
  // ahead of time unless extracted or we pass deterministic turns! Let's
  // inspect tool result in custom adapter!
  class DynamicFanOutAdapter final : public pike::ai::ProviderAdapter {
   public:
    explicit DynamicFanOutAdapter(pike::EventLoop& loop_ref)
        : loop_(loop_ref) {}

    pike::Result<pike::OpId> StartStream(
        const InferenceRequest& request, EventCallback on_event,
        CompletionCallback on_complete) override {
      const pike::OpId op = next_op_++;
      // Child sessions have system prompt mentioning "focused read-only
      // explore"
      if (request.system.find("read-only Explore") != std::string::npos) {
        const std::string task_text =
            request.messages.empty() ? "" : request.messages.front().content;
        const std::string reply = task_text.find("Alpha") != std::string::npos
                                      ? "Alpha finding: module A ok"
                                      : "Beta finding: module B ok";
        (void)loop_.ScheduleTimerAfter(
            std::chrono::milliseconds{10},
            [reply, on_event = std::move(on_event),
             on_complete = std::move(on_complete)]() mutable {
              on_event(TextDelta{.text = reply});
              on_event(StreamFinished{.reason = FinishReason::kStop});
              on_complete(pike::Ok());
            });
        return op;
      }

      const std::size_t root_step = root_turn_++;
      if (root_step == 0) {
        on_event(ToolCall{
            .id = "c_a",
            .name = "delegate_agent",
            .arguments =
                R"({"role":"explore","task":"Inspect Alpha","mode":"async"})"});
        on_event(ToolCall{
            .id = "c_b",
            .name = "delegate_agent",
            .arguments =
                R"({"role":"explore","task":"Inspect Beta","mode":"async"})"});
        on_event(StreamFinished{.reason = FinishReason::kToolCalls});
        on_complete(pike::Ok());
        return op;
      }

      if (root_step == 1) {
        // Extract agent_id values from the two tool result messages.
        std::vector<std::string> ids;
        for (const auto& msg : request.messages) {
          if (msg.role != pike::ai::MessageRole::kTool) continue;
          const std::string key = R"("agent_id":")";
          const auto pos = msg.content.find(key);
          if (pos != std::string::npos) {
            const std::size_t start = pos + key.size();
            const std::size_t end = msg.content.find('"', start);
            if (end != std::string::npos) {
              ids.push_back(msg.content.substr(start, end - start));
            }
          }
        }
        std::string args = R"({"agent_ids":[)";
        for (std::size_t i = 0; i < ids.size(); ++i) {
          if (i > 0) args += ',';
          args += '"' + ids[i] + '"';
        }
        args += "]}";
        on_event(
            ToolCall{.id = "c_wait", .name = "wait_agents", .arguments = args});
        on_event(StreamFinished{.reason = FinishReason::kToolCalls});
        on_complete(pike::Ok());
        return op;
      }

      for (const auto& msg : request.messages) {
        if (msg.role == pike::ai::MessageRole::kTool &&
            msg.tool_call_id == "c_wait") {
          last_wait_tool_output_ = msg.content;
        }
      }
      on_event(TextDelta{.text = "Both async subagents joined."});
      on_event(StreamFinished{.reason = FinishReason::kStop});
      on_complete(pike::Ok());
      return op;
    }

    bool Cancel(pike::OpId) override { return false; }
    pike::Result<void> ValidateModel(std::string_view) const override {
      return pike::Ok();
    }
    pike::Result<void> SelectModel(std::string_view) override {
      return pike::Ok();
    }

    [[nodiscard]] const std::string& LastWaitOutput() const noexcept {
      return last_wait_tool_output_;
    }

   private:
    pike::EventLoop& loop_;
    std::size_t root_turn_{0};
    pike::OpId next_op_{1};
    std::string last_wait_tool_output_{};
  };

  DynamicFanOutAdapter adapter{loop};
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.in_memory_store = true;
  cfg.state_dir = state_dir.Path();
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  SessionOpenSpec root_spec = SessionOpenSpec::InMemory();
  root_spec.cwd = workspace.Path();
  auto root_res = (*engine)->OpenSession(std::move(root_spec));
  REQUIRE(root_res.has_value());

  const auto st = pike::test::SubmitPromptAndWait(
      loop, **root_res, SubmitPrompt{.prompt = "Fan out Alpha and Beta"});
  REQUIRE(st.has_value());

  CHECK(adapter.LastWaitOutput().find("Alpha finding: module A ok") !=
        std::string::npos);
  CHECK(adapter.LastWaitOutput().find("Beta finding: module B ok") !=
        std::string::npos);
  CHECK((*root_res)->Snapshot().active_subagents.size() == 2);
}

TEST_CASE(
    "WorkspaceEngine: locators distinguish identical IDs across databases") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  TempDir state;
  pike::test::TempSessionDb primary_db;
  pike::test::TempSessionDb other_db;
  MockAdapter adapter{MockScript{}};
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.state_dir = state.Path();
  cfg.base_session_config.model = "mock-model";
  cfg.session_dir = other_db.path();
  auto other_engine = WorkspaceEngine::Create(loop, adapter, **pool, cfg);
  REQUIRE(other_engine.has_value());
  auto other =
      (*other_engine)->OpenSession(SessionOpenSpec::WithSessionId("shared-id"));
  REQUIRE(other.has_value());
  REQUIRE((*other)
              ->Submit(pike::session::SetSessionName{.name = "other"})
              .has_value());
  auto other_sessions_initial =
      pike::session::ListAllPersistedSessions(other_db.path());
  REQUIRE(other_sessions_initial.has_value());
  REQUIRE(other_sessions_initial->size() == 1);
  const std::string other_locator = other_sessions_initial->front().path;
  REQUIRE((*other_engine)->CloseSession(*other).has_value());

  cfg.session_dir = primary_db.path();
  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());
  auto primary =
      (*engine)->OpenSession(SessionOpenSpec::WithSessionId("shared-id"));
  REQUIRE(primary.has_value());
  REQUIRE((*primary)
              ->Submit(pike::session::SetSessionName{.name = "primary"})
              .has_value());
  auto primary_sessions_initial =
      pike::session::ListAllPersistedSessions(primary_db.path());
  REQUIRE(primary_sessions_initial.has_value());
  REQUIRE(primary_sessions_initial->size() == 1);
  const std::string primary_locator = primary_sessions_initial->front().path;
  CHECK((*engine)->GetSession(other_locator) == nullptr);

  auto opened = (*engine)->OpenSession(SessionOpenSpec::Open(other_locator));
  REQUIRE(opened.has_value());
  CHECK(*opened != *primary);
  CHECK((*opened)->Snapshot().session_locator == other_locator);
  CHECK((*opened)->Snapshot().session_name == "other");
  CHECK((*engine)->GetSession(primary_locator) == *primary);
  CHECK((*engine)->GetSession(other_locator) == *opened);
  REQUIRE((*opened)
              ->Submit(pike::session::SetSessionName{.name = "updated"})
              .has_value());
  auto primary_sessions =
      pike::session::ListAllPersistedSessions(primary_db.path());
  auto other_sessions =
      pike::session::ListAllPersistedSessions(other_db.path());
  REQUIRE(primary_sessions.has_value());
  REQUIRE(other_sessions.has_value());
  REQUIRE(primary_sessions->size() == 1);
  REQUIRE(other_sessions->size() == 1);
  CHECK(primary_sessions->front().name == "primary");
  CHECK(other_sessions->front().name == "updated");

  if (*opened == *primary) {
    return;
  }
  REQUIRE((*engine)->CloseSession(*opened).has_value());
  REQUIRE((*primary)
              ->Submit(pike::session::ResumeSession{.session_path_or_id =
                                                        other_locator})
              .has_value());
  CHECK((*engine)->GetSession(primary_locator) == nullptr);
  CHECK((*engine)->GetSession(other_locator) == *primary);
  CHECK((*primary)->Snapshot().session_name == "updated");
}

TEST_CASE(
    "WorkspaceEngine: worker subagent provisions isolated git worktree via "
    "ProcDriver and reviewer runs with clean context") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir repo;
  pike::test::TempSessionDb session_db;

  REQUIRE(RunProcSync(loop, {"git", "init"}, repo.Path()));
  REQUIRE(RunProcSync(loop, {"git", "config", "user.email", "pike@test.local"},
                      repo.Path()));
  REQUIRE(
      RunProcSync(loop, {"git", "config", "user.name", "Pike"}, repo.Path()));
  WriteTextFile(repo.Path() + "/service.txt", "version=1\n");
  REQUIRE(RunProcSync(loop, {"git", "add", "service.txt"}, repo.Path()));
  REQUIRE(RunProcSync(loop, {"git", "commit", "-m", "initial"}, repo.Path()));

  MockScript script;
  script.turns = {
      // Turn 0 (root): delegate worker to edit service.txt in isolated
      // worktree.
      MockTurn{
          .events =
              {ToolCall{
                   .id = "call_worker",
                   .name = "delegate_agent",
                   .arguments =
                       R"({"role":"worker","task":"Update service.txt to version=2","mode":"wait"})"},
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      // Turn 1 (worker): write service.txt inside its isolated worktree.
      MockTurn{
          .events =
              {ToolCall{
                   .id = "w_write",
                   .name = "write",
                   .arguments =
                       R"({"path":"service.txt","content":"version=2\n"})"},
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      // Turn 2 (worker): report completion.
      MockTurn{.events = {TextDelta{.text = "Updated service.txt in worktree."},
                          StreamFinished{.reason = FinishReason::kStop}}},
      // Turn 3 (root): delegate reviewer to check with zero parent bias.
      MockTurn{
          .events =
              {ToolCall{
                   .id = "call_rev",
                   .name = "delegate_agent",
                   .arguments =
                       R"({"role":"reviewer","task":"Audit service.txt","mode":"wait"})"},
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      // Turn 4 (reviewer): shell access must not permit a workspace write.
      MockTurn{
          .events =
              {ToolCall{
                   .id = "reviewer_write",
                   .name = "exec_command",
                   .arguments =
                       R"({"cmd":"printf 'reviewer-write\\n' > reviewer-escape.txt; printf 'artifact-write\\n' > artifacts/reviewer-escape.txt; printf 'default-artifact-write\\n' > state/artifacts/reviewer-escape.txt","yield_time_ms":1000})"},
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      // Turn 5 (reviewer): clean context turn.
      MockTurn{.events = {TextDelta{.text = "LGTM: independent review clean."},
                          StreamFinished{.reason = FinishReason::kStop}}},
      // Turn 6 (root): finish.
      MockTurn{.events = {TextDelta{.text = "Worker and reviewer completed."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = repo.Path();
  cfg.session_dir = session_db.path();
  cfg.state_dir = repo.Path() + "/state";
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  cfg.base_session_config.sandbox.enabled = false;
  cfg.base_session_config.sandbox.allow_network = true;
  cfg.base_session_config.sandbox.workspace_root = repo.Path();
  cfg.base_tool_config.artifacts_dir = repo.Path() + "/artifacts";
  std::error_code artifacts_ec;
  std::filesystem::create_directories(cfg.base_tool_config.artifacts_dir,
                                      artifacts_ec);
  REQUIRE(!artifacts_ec);
  std::filesystem::create_directories(repo.Path() + "/state/artifacts",
                                      artifacts_ec);
  REQUIRE(!artifacts_ec);
  WriteTextFile(cfg.base_tool_config.artifacts_dir + "/keep.txt", "keep\n");

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  SessionOpenSpec spec;
  spec.mode = SessionOpenSpec::Mode::kNew;
  spec.cwd = repo.Path();
  auto root_res = (*engine)->OpenSession(spec);
  REQUIRE(root_res.has_value());

  const auto st = pike::test::SubmitPromptAndWait(
      loop, **root_res,
      SubmitPrompt{.prompt = "PARENT_SECRET_BIAS: run worker then reviewer"});
  REQUIRE(st.has_value());

  // Parent repo file MUST remain untouched ("version=1\n")!
  CHECK(ReadTextFile(repo.Path() + "/service.txt") == "version=1\n");

  const auto snap = (*root_res)->Snapshot();
  std::string worker_wt;
  for (const ActiveSubagent& sub : snap.active_subagents) {
    if (sub.role == "worker") {
      worker_wt = sub.worktree_path;
    }
  }
  REQUIRE(!worker_wt.empty());
  CHECK(ReadTextFile(worker_wt + "/service.txt") == "version=2\n");

  // Reviewer request (index 4) has zero parent transcript leakage!
  REQUIRE(adapter.Requests().size() == 7);
  const InferenceRequest& reviewer_req = adapter.Requests()[4];
  REQUIRE(reviewer_req.messages.size() == 1);
  CHECK(reviewer_req.messages[0].content.find("PARENT_SECRET_BIAS") ==
        std::string::npos);
  CHECK_FALSE(HasToolNamed(reviewer_req, "write"));
  CHECK_FALSE(HasToolNamed(reviewer_req, "edit"));
  const InferenceRequest& reviewer_followup = adapter.Requests()[5];
  CHECK(std::any_of(reviewer_followup.messages.begin(),
                    reviewer_followup.messages.end(), [](const auto& message) {
                      return message.role == pike::ai::MessageRole::kTool &&
                             message.tool_call_id == "reviewer_write";
                    }));
  std::error_code reviewer_ec;
  CHECK_FALSE(std::filesystem::exists(repo.Path() + "/reviewer-escape.txt",
                                      reviewer_ec));
  CHECK_FALSE(std::filesystem::exists(
      repo.Path() + "/artifacts/reviewer-escape.txt", reviewer_ec));
  CHECK_FALSE(std::filesystem::exists(
      repo.Path() + "/state/artifacts/reviewer-escape.txt", reviewer_ec));

  // CleanupWorktree removes the worker git worktree cleanly via ProcDriver.
  const auto clean_st =
      RunTaskSync(loop, (*engine)->CleanupWorktree(worker_wt));
  CHECK(clean_st.has_value());
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(worker_wt, ec));
}

TEST_CASE(
    "WorkspaceEngine: subagents inherit ApprovalPolicyMode and relay "
    "kInteractiveAsk approvals through parent ReadModel") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir repo;
  TempDir ext;
  TempDir state_dir;
  pike::test::TempSessionDb session_db;
  REQUIRE(!repo.Path().empty());
  REQUIRE(!ext.Path().empty());

  REQUIRE(RunProcSync(loop, {"git", "init"}, repo.Path()));
  REQUIRE(RunProcSync(loop, {"git", "config", "user.email", "pike@test.local"},
                      repo.Path()));
  REQUIRE(
      RunProcSync(loop, {"git", "config", "user.name", "Pike"}, repo.Path()));
  WriteTextFile(repo.Path() + "/tracked.txt", "safe\n");
  REQUIRE(RunProcSync(loop, {"git", "add", "tracked.txt"}, repo.Path()));
  REQUIRE(RunProcSync(loop, {"git", "commit", "-m", "initial"}, repo.Path()));

  auto pump_until = [&loop](const std::function<bool()>& pred) {
    const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
    while (!pred() && pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = loop.CreateOp();
      (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                    [&loop, tick]() { loop.Complete(tick); });
      (void)loop.RunUntil(
          tick, pike::EventLoop::Now() + std::chrono::milliseconds{25});
    }
    REQUIRE(pred());
  };

  SUBCASE(
      "kFailClosedDeny blocks dangerous worker shell commands without "
      "privilege escalation") {
    MockScript script;
    script.turns = {
        MockTurn{
            .events =
                {ToolCall{
                     .id = "deg_deny",
                     .name = "delegate_agent",
                     .arguments =
                         R"({"role":"worker","task":"Attempt reset","mode":"wait"})"},
                 StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{
            .events = {ToolCall{
                           .id = "w_reset",
                           .name = "exec_command",
                           .arguments = R"({"cmd":"git reset --hard HEAD"})"},
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{.events = {TextDelta{.text = "Reset was denied by policy."},
                            StreamFinished{.reason = FinishReason::kStop}}},
        MockTurn{.events = {TextDelta{.text = "Worker respected policy."},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter adapter{std::move(script)};

    WorkspaceEngine::Config cfg;
    cfg.default_workspace_root = repo.Path();
    cfg.session_dir = session_db.path();
    cfg.state_dir = state_dir.Path();
    cfg.base_session_config.model = "mock-model";
    cfg.base_session_config.provider = "mock";
    cfg.base_session_config.approval_mode =
        pike::session::ApprovalPolicyMode::kFailClosedDeny;
    cfg.base_session_config.sandbox.enabled = true;

    auto engine =
        WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
    REQUIRE(engine.has_value());

    SessionOpenSpec spec;
    spec.mode = SessionOpenSpec::Mode::kNew;
    spec.cwd = repo.Path();
    auto root_res = (*engine)->OpenSession(spec);
    REQUIRE(root_res.has_value());

    REQUIRE(pike::test::SubmitPromptAndWait(
                loop, **root_res, SubmitPrompt{.prompt = "run worker deny"})
                .has_value());

    REQUIRE(adapter.Requests().size() == 4);
    const InferenceRequest& child_second_req = adapter.Requests()[2];
    bool saw_perm_denied = false;
    for (const auto& msg : child_second_req.messages) {
      if (msg.role == pike::ai::MessageRole::kTool &&
          msg.content.find("PermissionDenied") != std::string::npos) {
        saw_perm_denied = true;
      }
    }
    CHECK(saw_perm_denied);

    // Finished worker session was reclaimed from active sessions.
    const auto active = (*engine)->ListActiveSessions();
    REQUIRE(active.size() == 1);
    CHECK(active[0].session_id == (*root_res)->Snapshot().session_id);
  }

  SUBCASE(
      "kInteractiveAsk forwards subagent ApprovalRequested to parent and "
      "resumes child on parent ResolveApproval") {
    const std::string ext_target = ext.Path() + "/relayed.txt";
    const std::string write_args =
        R"({"path":")" + ext_target + R"(","content":"relayed-ok"})";

    MockScript script;
    script.turns = {
        MockTurn{
            .events =
                {ToolCall{
                     .id = "deg_ask",
                     .name = "delegate_agent",
                     .arguments =
                         R"({"role":"worker","task":"Write outside","mode":"wait"})"},
                 StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{
            .events = {ToolCall{.id = "w_ext",
                                .name = "write",
                                .arguments = write_args},
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{.events = {TextDelta{.text = "External write completed."},
                            StreamFinished{.reason = FinishReason::kStop}}},
        MockTurn{.events = {TextDelta{.text = "Parent received completion."},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter adapter{std::move(script)};

    WorkspaceEngine::Config cfg;
    cfg.default_workspace_root = repo.Path();
    cfg.session_dir = session_db.path();
    cfg.state_dir = state_dir.Path();
    cfg.base_session_config.model = "mock-model";
    cfg.base_session_config.provider = "mock";
    cfg.base_session_config.approval_mode =
        pike::session::ApprovalPolicyMode::kInteractiveAsk;
    cfg.base_session_config.sandbox.enabled = false;

    auto engine =
        WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
    REQUIRE(engine.has_value());

    SessionOpenSpec spec;
    spec.mode = SessionOpenSpec::Mode::kNew;
    spec.cwd = repo.Path();
    auto root_res = (*engine)->OpenSession(spec);
    REQUIRE(root_res.has_value());
    pike::session::SessionCoordinator& root = **root_res;

    REQUIRE(root.Submit(pike::session::SessionCommand{
                            SubmitPrompt{.prompt = "delegate external write"}})
                .has_value());

    pump_until([&]() { return root.Snapshot().pending_approval.has_value(); });
    const auto pending = root.Snapshot().pending_approval;
    REQUIRE(pending.has_value());
    CHECK(pending->tool_name == "write");
    CHECK(pending->risk_category == "outside_workspace");
    CHECK(pending->summary.find("[subagent worker:") == 0);

    REQUIRE(
        root.Submit(
                pike::session::SessionCommand{pike::session::ResolveApproval{
                    .approval_id = pending->approval_id,
                    .decision = pike::session::ApprovalDecision::kApproveOnce,
                }})
            .has_value());

    pump_until([&]() { return !root.HasActiveWork(); });
    CHECK_FALSE(root.Snapshot().pending_approval.has_value());
    CHECK(root.Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(ReadTextFile(ext_target) == "relayed-ok");
    CHECK((*engine)->ListActiveSessions().size() == 1);
  }
}

TEST_CASE(
    "WorkspaceEngine: worker worktree materializes uncommitted parent edits, "
    "auto-cleans unmodified worktrees, and isolates multi-workspace context") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir repo_a;
  TempDir repo_b;
  TempDir config_dir;
  TempDir state_dir;
  pike::test::TempSessionDb session_db;

  REQUIRE(RunProcSync(loop, {"git", "init"}, repo_a.Path()));
  REQUIRE(RunProcSync(loop, {"git", "config", "user.email", "pike@test.local"},
                      repo_a.Path()));
  REQUIRE(
      RunProcSync(loop, {"git", "config", "user.name", "Pike"}, repo_a.Path()));
  WriteTextFile(repo_a.Path() + "/tracked.txt", "committed-v0\n");
  WriteTextFile(repo_a.Path() + "/AGENTS.md", "REPO_A_CONTEXT_MARKER\n");
  REQUIRE(RunProcSync(loop, {"git", "add", "tracked.txt", "AGENTS.md"},
                      repo_a.Path()));
  REQUIRE(RunProcSync(loop, {"git", "commit", "-m", "initial"}, repo_a.Path()));

  // Uncommitted dirty tracked edit + untracked file in repo_a!
  WriteTextFile(repo_a.Path() + "/tracked.txt", "dirty-parent-v1\n");
  WriteTextFile(repo_a.Path() + "/untracked_draft.txt", "draft-body-42\n");

  // Second independent workspace repo_b with its own AGENTS.md and file.
  WriteTextFile(repo_b.Path() + "/AGENTS.md", "REPO_B_CONTEXT_MARKER\n");
  WriteTextFile(repo_b.Path() + "/only_in_b.txt", "repo-b-payload\n");

  MockScript script;
  script.turns = {
      // repo_a Turn 0 (root): delegate read-only inspection to worker (no edits
      // inside worktree -> worktree should auto-clean upon completion!).
      MockTurn{
          .events =
              {ToolCall{
                   .id = "deg_w1",
                   .name = "delegate_agent",
                   .arguments =
                       R"({"role":"worker","task":"Verify dirty files","mode":"wait"})"},
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      // repo_a Turn 1 (worker): read both dirty tracked.txt and
      // untracked_draft.txt.
      MockTurn{
          .events = {ToolCall{.id = "w1_r1",
                              .name = "read",
                              .arguments = R"({"path":"tracked.txt"})"},
                     ToolCall{.id = "w1_r2",
                              .name = "read",
                              .arguments = R"({"path":"untracked_draft.txt"})"},
                     StreamFinished{.reason = FinishReason::kToolCalls}}},
      // repo_a Turn 2 (worker): summarize without mutating worktree.
      MockTurn{.events = {TextDelta{.text = "Verified dirty parent tree."},
                          StreamFinished{.reason = FinishReason::kStop}}},
      // repo_a Turn 3 (root): finish.
      MockTurn{.events = {TextDelta{.text = "Root A done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
      // repo_b Turn 4 (root_b): read only_in_b.txt.
      MockTurn{.events = {ToolCall{.id = "rb_read",
                                   .name = "read",
                                   .arguments = R"({"path":"only_in_b.txt"})"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      // repo_b Turn 5 (root_b): finish.
      MockTurn{.events = {TextDelta{.text = "Root B done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = repo_a.Path();
  cfg.session_dir = session_db.path();
  cfg.state_dir = state_dir.Path();
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  // Simulate daemon startup with resources->cwd baked to repo_a.
  cfg.base_session_config.resources = pike::config::ResourceLoaderOptions{
      .cwd = repo_a.Path(),
      .config_dir = config_dir.Path(),
  };

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  SessionOpenSpec spec_a;
  spec_a.mode = SessionOpenSpec::Mode::kNew;
  spec_a.cwd = repo_a.Path();
  auto root_a = (*engine)->OpenSession(spec_a);
  REQUIRE(root_a.has_value());

  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, **root_a, SubmitPrompt{.prompt = "check dirty worktree"})
              .has_value());

  REQUIRE(adapter.Requests().size() == 4);
  // Worker system prompt includes repo_a's AGENTS.md context!
  CHECK(adapter.Requests()[1].system.find("REPO_A_CONTEXT_MARKER") !=
        std::string::npos);
  // Worker read tool saw both uncommitted tracked edit and untracked file!
  const InferenceRequest& worker_followup = adapter.Requests()[2];
  bool saw_dirty_tracked = false;
  bool saw_untracked_draft = false;
  for (const auto& m : worker_followup.messages) {
    if (m.role == pike::ai::MessageRole::kTool) {
      if (m.content.find("dirty-parent-v1") != std::string::npos) {
        saw_dirty_tracked = true;
      }
      if (m.content.find("draft-body-42") != std::string::npos) {
        saw_untracked_draft = true;
      }
    }
  }
  CHECK(saw_dirty_tracked);
  CHECK(saw_untracked_draft);

  // Unmodified worker worktree was auto-cleaned on completion, and finished
  // child ManagedSession was closed!
  const auto& snap_a = (*root_a)->Snapshot();
  REQUIRE(snap_a.active_subagents.size() == 1);
  CHECK(snap_a.active_subagents[0].worktree_path.empty());
  CHECK((*engine)->ListActiveSessions().size() == 1);

  // Opening a second session in repo_b isolates cwd, ToolPipeline, and
  // ResourceLoader without inheriting repo_a's baked resources->cwd!
  SessionOpenSpec spec_b;
  spec_b.mode = SessionOpenSpec::Mode::kNew;
  spec_b.cwd = repo_b.Path();
  auto root_b = (*engine)->OpenSession(spec_b);
  REQUIRE(root_b.has_value());

  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, **root_b, SubmitPrompt{.prompt = "inspect repo b"})
              .has_value());

  REQUIRE(adapter.Requests().size() == 6);
  CHECK(adapter.Requests()[4].system.find("REPO_B_CONTEXT_MARKER") !=
        std::string::npos);
  CHECK(adapter.Requests()[4].system.find("REPO_A_CONTEXT_MARKER") ==
        std::string::npos);
  bool saw_b_file = false;
  for (const auto& m : adapter.Requests()[5].messages) {
    if (m.role == pike::ai::MessageRole::kTool &&
        m.content.find("repo-b-payload") != std::string::npos) {
      saw_b_file = true;
    }
  }
  CHECK(saw_b_file);
  CHECK((*engine)->ListActiveSessions().size() == 2);
}
