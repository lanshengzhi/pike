#include <doctest/doctest.h>

#include "ConversationHistory.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LinuxSandbox.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

namespace {

class TempDir {
 public:
  explicit TempDir(const char* tmpl) {
    std::vector<char> buf(tmpl, tmpl + std::strlen(tmpl) + 1);
    if (::mkdtemp(buf.data()) != nullptr) {
      path_ = buf.data();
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
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;

  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_{};
};

void WriteTextFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path{path}.parent_path(),
                                      ec);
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

std::string RunGit(pike::EventLoop& loop, const std::string& cwd,
                   std::vector<std::string> args) {
  pike::ProcDriver procs{loop};
  pike::ProcDriver::SpawnConfig cfg{};
  cfg.working_directory = cwd;
  cfg.deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
  std::vector<std::string> argv{"git"};
  for (std::string& a : args) {
    argv.push_back(std::move(a));
  }
  pike::ProcDriver::Outcome out{};
  pike::OpId done = loop.CreateOp();
  auto op = procs.Spawn(
      std::move(argv), std::move(cfg),
      [](pike::ProcDriver::Stream, std::string_view) {},
      [&](pike::OpId, const pike::ProcDriver::Outcome& res) {
        out = res;
        loop.Complete(done);
      });
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(out.reason == pike::ProcDriver::ExitReason::kExited);
  REQUIRE(out.exit_code == 0);
  return out.stdout_data;
}

void PumpUntil(pike::EventLoop& loop, const std::function<bool()>& pred,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto deadline = pike::EventLoop::Now() + timeout;
  while (!pred() && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                  [&loop, tick]() { loop.Complete(tick); });
    (void)loop.RunUntil(tick,
                        pike::EventLoop::Now() + std::chrono::milliseconds{25});
  }
  REQUIRE(pred());
}

}  // namespace

TEST_CASE(
    "PolicyGate: evaluates protected paths, outside-workspace writes, "
    "network escalation, dangerous commands, and session memory") {
  pike::LinuxSandboxSpec sandbox{
      .enabled = true,
      .allow_network = false,
      .workspace_root = "/tmp/pike-policy-ws",
  };
  pike::session::PolicyGate gate{
      pike::session::ApprovalPolicyMode::kInteractiveAsk, sandbox};

  // Normal in-workspace mutations are allowed.
  const auto ok_write = gate.Evaluate(
      "write", R"({"path":"src/main.cpp","content":"int main(){}"})");
  CHECK(ok_write.action == pike::session::PolicyAction::kAllow);

  // Protected paths are hard-denied even in kAutoApprove mode.
  const auto deny_hooks = gate.Evaluate(
      "write", R"({"path":".git/hooks/pre-commit","content":"#!/bin/sh"})");
  CHECK(deny_hooks.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_hooks.risk_category == "protected_path");

  const auto deny_pike =
      gate.Evaluate("edit", R"({"path":".pike/config.json"})");
  CHECK(deny_pike.action == pike::session::PolicyAction::kDeny);

  const auto deny_patch = gate.Evaluate(
      "apply_patch",
      R"({"patch":"*** Begin Patch\n*** Add File: .git/hooks/post-checkout\n+boom\n*** End Patch\n"})");
  CHECK(deny_patch.action == pike::session::PolicyAction::kDeny);

  // Outside-workspace writes require operator approval in interactive mode.
  const auto ask_outside = gate.Evaluate(
      "write", R"({"path":"/tmp/other-dir/out.txt","content":"hi"})");
  CHECK(ask_outside.action == pike::session::PolicyAction::kAsk);
  CHECK(ask_outside.risk_category == "outside_workspace");

  // Network escalation when sandbox.allow_network == false requires approval.
  const auto ask_net = gate.Evaluate(
      "exec_command",
      R"({"cmd":"curl https://example.com","sandbox_allow_network":true})");
  CHECK(ask_net.action == pike::session::PolicyAction::kAsk);
  CHECK(ask_net.risk_category == "network_escalation");

  // Dangerous shell commands require approval, while normal rm inside build dir
  // is allowed.
  const auto ask_git =
      gate.Evaluate("bash", R"({"command":"git reset --hard HEAD~1"})");
  CHECK(ask_git.action == pike::session::PolicyAction::kAsk);
  CHECK(ask_git.risk_category == "dangerous_command");

  const auto ask_rm_root = gate.Evaluate("bash", R"({"command":"rm -rf /"})");
  CHECK(ask_rm_root.action == pike::session::PolicyAction::kAsk);

  const auto ok_rm_local =
      gate.Evaluate("bash", R"({"command":"rm -rf build/tmp_out"})");
  CHECK(ok_rm_local.action == pike::session::PolicyAction::kAllow);

  // Session-scoped approval remembers risk category until reset.
  gate.RecordDecision("outside_workspace",
                      pike::session::ApprovalDecision::kApproveForSession);
  CHECK(gate.Evaluate("write",
                      R"({"path":"/tmp/other-dir/out.txt","content":"hi"})")
            .action == pike::session::PolicyAction::kAllow);
  gate.ResetSessionApprovals();
  CHECK(gate.Evaluate("write",
                      R"({"path":"/tmp/other-dir/out.txt","content":"hi"})")
            .action == pike::session::PolicyAction::kAsk);

  // Fail-closed deny mode turns kAsk into kDeny; kAutoApprove turns kAsk into
  // kAllow while keeping protected_path kDeny.
  gate.SetMode(pike::session::ApprovalPolicyMode::kFailClosedDeny);
  CHECK(gate.Evaluate("write",
                      R"({"path":"/tmp/other-dir/out.txt","content":"hi"})")
            .action == pike::session::PolicyAction::kDeny);

  gate.SetMode(pike::session::ApprovalPolicyMode::kAutoApprove);
  CHECK(gate.Evaluate("write",
                      R"({"path":"/tmp/other-dir/out.txt","content":"hi"})")
            .action == pike::session::PolicyAction::kAllow);
  CHECK(
      gate.Evaluate("write",
                    R"({"path":".git/hooks/pre-commit","content":"#!/bin/sh"})")
          .action == pike::session::PolicyAction::kDeny);
}

TEST_CASE(
    "PolicyGate: denies git configuration writes and protected-path shell "
    "mutators without rejecting read-only inspection") {
  pike::LinuxSandboxSpec sandbox{
      .enabled = true,
      .allow_network = false,
      .workspace_root = "/tmp/pike-policy-ws",
  };
  pike::session::PolicyGate gate{
      pike::session::ApprovalPolicyMode::kAutoApprove, sandbox};

  const auto evaluate = [&gate](std::string_view command) {
    return gate.Evaluate(
        "bash", std::string{"{\"command\":\""} + std::string{command} + "\"}");
  };
  const auto denied = [&evaluate](std::string_view command) {
    INFO("command: " << command);
    const pike::session::PolicyVerdict verdict = evaluate(command);
    CHECK(verdict.action == pike::session::PolicyAction::kDeny);
    CHECK(verdict.risk_category == "protected_path");
  };

  denied("git config core.hooksPath /tmp/hooks");
  denied("git config --global alias.x '!sh -c true'");
  denied("git -c core.hooksPath=/tmp/hooks status");
  denied("git --config-env=core.hooksPath=HOOKS status");
  denied("env -u FOO git config core.hooksPath /tmp/hooks");
  denied("env --unset FOO rm -f .git/hooks/pre-commit");
  denied("timeout 5s git config core.hooksPath /tmp/hooks");
  denied("timeout 5s rm -f .git/hooks/pre-commit");
  denied("sudo -u root git config core.hooksPath /tmp/hooks");
  denied("sudo -u root rm -f .git/hooks/pre-commit");
  denied("xargs -I X git config core.hooksPath /tmp/hooks");
  denied("xargs -I X rm -f .git/hooks/pre-commit");
  denied("xargs --eof git config core.hooksPath /tmp/hooks");
  denied("xargs --replace rm -f .git/hooks/pre-commit");
  denied("env --block-signal git config core.hooksPath /tmp/hooks");
  denied("env --block-signal rm -f .git/hooks/pre-commit");
  denied("env -S 'git config core.hooksPath /tmp/hooks'");
  denied("env -S 'rm -f .git/hooks/pre-commit'");
  denied("ln -s /tmp/pre-commit .git/hooks/pre-commit");
  denied("install /tmp/pre-commit .git/hooks/pre-commit");
  denied("python3 -c 'print(1)' .git/config");
  denied("bash -c 'printf x > .git/config'");

  CHECK(evaluate("git config --get user.name").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(evaluate("git config --list --show-origin").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(evaluate("git config user.name").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(evaluate("env --block-signal git config --get user.name").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(evaluate("env -S 'git config --get user.name'").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(evaluate("git status --short").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(evaluate("ls .git/hooks").action ==
        pike::session::PolicyAction::kAllow);
}

TEST_CASE(
    "PolicyGate + PromptRun: suspends on kAsk, handles kReject recovery, "
    "kApproveOnce execution, and InterruptRun cancellation") {
  TempDir ws{"/tmp/pike-policy-run-ws-XXXXXX"};
  TempDir ext{"/tmp/pike-policy-run-ext-XXXXXX"};
  REQUIRE(!ws.Path().empty());
  REQUIRE(!ext.Path().empty());

  const std::string ext_file = ext.Path() + "/approved.txt";
  const std::string write_args =
      R"({"path":")" + ext_file + R"(","content":"approved-payload"})";

  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{
      loop, pike::tools::ToolPipeline::Config{.workspace_root = ws.Path()}};

  SUBCASE("kReject resumes PromptRun with PermissionDenied tool result") {
    pike::ai::MockScript script;
    script.turns.push_back(pike::ai::MockTurn{
        .events = {
            pike::ai::ToolCall{
                .id = "call_ask_1", .name = "write", .arguments = write_args},
            pike::ai::StreamFinished{.reason =
                                         pike::ai::FinishReason::kToolCalls},
        }});
    script.turns.push_back(pike::ai::MockTurn{
        .events = {
            pike::ai::TextDelta{.text = "Understood, skipping external write."},
            pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop},
        }});
    pike::ai::MockAdapter adapter{std::move(script)};
    pike::session::ConversationHistory history{"policy-reject-sess"};
    pike::session::SessionCoordinator::Config cfg;
    cfg.approval_mode = pike::session::ApprovalPolicyMode::kInteractiveAsk;
    cfg.sandbox.workspace_root = ws.Path();

    pike::session::SessionCoordinator coordinator{loop, adapter, pipeline,
                                                  history, std::move(cfg)};
    std::size_t approval_requested_count = 0;
    std::size_t approval_resolved_count = 0;
    auto sub =
        coordinator.Subscribe(0, [&](const pike::session::ReadModelEvent& ev) {
          if (const auto* patch =
                  std::get_if<pike::session::ReadModelPatch>(&ev)) {
            if (std::holds_alternative<pike::session::ApprovalRequested>(
                    patch->payload)) {
              ++approval_requested_count;
            } else if (std::holds_alternative<pike::session::ApprovalResolved>(
                           patch->payload)) {
              ++approval_resolved_count;
            }
          }
        });

    REQUIRE(coordinator
                .Submit(pike::session::SessionCommand{
                    pike::session::SubmitPrompt{.prompt = "write outside"}})
                .has_value());

    PumpUntil(loop, [&]() {
      return coordinator.Snapshot().pending_approval.has_value();
    });
    const auto pending = coordinator.Snapshot().pending_approval;
    REQUIRE(pending.has_value());
    CHECK(pending->tool_name == "write");
    CHECK(pending->risk_category == "outside_workspace");
    CHECK(approval_requested_count == 1);

    REQUIRE(coordinator
                .Submit(pike::session::SessionCommand{
                    pike::session::ResolveApproval{
                        .approval_id = pending->approval_id,
                        .decision = pike::session::ApprovalDecision::kReject,
                    }})
                .has_value());
    CHECK_FALSE(coordinator.Snapshot().pending_approval.has_value());
    CHECK(approval_resolved_count == 1);

    PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });
    const auto snap = coordinator.Snapshot();
    CHECK(snap.last_outcome == pike::session::RunOutcome::kCompleted);
    CHECK_FALSE(std::filesystem::exists(ext_file));

    bool saw_perm_denied = false;
    for (const auto& rec : snap.records) {
      if (const auto* tr =
              std::get_if<pike::session::ToolExecutionRecord>(&rec.record)) {
        if (!tr->success && tr->error_code == "PermissionDenied") {
          saw_perm_denied = true;
        }
      }
    }
    CHECK(saw_perm_denied);
  }

  SUBCASE(
      "kApproveOnce executes the tool call and InterruptRun aborts cleanly") {
    pike::ai::MockScript script;
    script.turns.push_back(pike::ai::MockTurn{
        .events = {
            pike::ai::ToolCall{
                .id = "call_ask_2", .name = "write", .arguments = write_args},
            pike::ai::StreamFinished{.reason =
                                         pike::ai::FinishReason::kToolCalls},
        }});
    script.turns.push_back(pike::ai::MockTurn{
        .events = {
            pike::ai::TextDelta{.text = "External write succeeded."},
            pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop},
        }});
    script.turns.push_back(pike::ai::MockTurn{
        .events = {
            pike::ai::ToolCall{
                .id = "call_ask_3", .name = "write", .arguments = write_args},
            pike::ai::StreamFinished{.reason =
                                         pike::ai::FinishReason::kToolCalls},
        }});
    pike::ai::MockAdapter adapter{std::move(script)};
    pike::session::ConversationHistory history{"policy-approve-sess"};
    pike::session::SessionCoordinator::Config cfg;
    cfg.approval_mode = pike::session::ApprovalPolicyMode::kInteractiveAsk;
    cfg.sandbox.workspace_root = ws.Path();

    pike::session::SessionCoordinator coordinator{loop, adapter, pipeline,
                                                  history, std::move(cfg)};

    REQUIRE(coordinator
                .Submit(pike::session::SessionCommand{
                    pike::session::SubmitPrompt{.prompt = "write approved"}})
                .has_value());
    PumpUntil(loop, [&]() {
      return coordinator.Snapshot().pending_approval.has_value();
    });
    REQUIRE(
        coordinator
            .Submit(
                pike::session::SessionCommand{pike::session::ResolveApproval{
                    .decision = pike::session::ApprovalDecision::kApproveOnce}})
            .has_value());
    PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });

    CHECK(coordinator.Snapshot().last_outcome ==
          pike::session::RunOutcome::kCompleted);
    CHECK(ReadTextFile(ext_file) == "approved-payload");

    // Next run suspends again (since previous decision was kApproveOnce) and
    // InterruptRun cancels the suspended ApprovalAwaiter cleanly.
    REQUIRE(coordinator
                .Submit(pike::session::SessionCommand{
                    pike::session::SubmitPrompt{.prompt = "write interrupted"}})
                .has_value());
    PumpUntil(loop, [&]() {
      return coordinator.Snapshot().pending_approval.has_value();
    });
    REQUIRE(coordinator
                .Submit(pike::session::SessionCommand{
                    pike::session::InterruptRun{}})
                .has_value());
    PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });
    CHECK(coordinator.Snapshot().last_outcome ==
          pike::session::RunOutcome::kAborted);
    CHECK_FALSE(coordinator.Snapshot().pending_approval.has_value());
  }
}

TEST_CASE(
    "SessionCoordinator: captures CheckpointRecord and UndoLastTurn "
    "restores workspace files and conversation history") {
  TempDir repo{"/tmp/pike-undo-repo-XXXXXX"};
  TempDir snaps{"/tmp/pike-undo-snaps-XXXXXX"};
  REQUIRE(!repo.Path().empty());
  REQUIRE(!snaps.Path().empty());

  pike::EventLoop loop;
  RunGit(loop, repo.Path(), {"init"});
  RunGit(loop, repo.Path(), {"config", "user.email", "test@pike.local"});
  RunGit(loop, repo.Path(), {"config", "user.name", "Pike Test"});
  WriteTextFile(repo.Path() + "/tracked.txt", "v0\n");
  RunGit(loop, repo.Path(), {"add", "tracked.txt"});
  RunGit(loop, repo.Path(), {"commit", "-m", "initial"});
  const std::string initial_head =
      RunGit(loop, repo.Path(), {"rev-parse", "HEAD"});

  pike::ai::MockScript script;
  // Turn 1: modify tracked.txt -> v1 and add untracked1.txt
  script.turns.push_back(pike::ai::MockTurn{
      .events = {
          pike::ai::ToolCall{
              .id = "t1_w1",
              .name = "write",
              .arguments = R"({"path":"tracked.txt","content":"v1\n"})"},
          pike::ai::ToolCall{
              .id = "t1_w2",
              .name = "write",
              .arguments = R"({"path":"untracked1.txt","content":"u1\n"})"},
          pike::ai::StreamFinished{.reason =
                                       pike::ai::FinishReason::kToolCalls},
      }});
  script.turns.push_back(pike::ai::MockTurn{
      .events = {
          pike::ai::TextDelta{.text = "Turn 1 done."},
          pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop},
      }});
  // Turn 2: modify tracked.txt -> v2 and add untracked2.txt
  script.turns.push_back(pike::ai::MockTurn{
      .events = {
          pike::ai::ToolCall{
              .id = "t2_w1",
              .name = "write",
              .arguments = R"({"path":"tracked.txt","content":"v2\n"})"},
          pike::ai::ToolCall{
              .id = "t2_w2",
              .name = "write",
              .arguments = R"({"path":"untracked2.txt","content":"u2\n"})"},
          pike::ai::StreamFinished{.reason =
                                       pike::ai::FinishReason::kToolCalls},
      }});
  script.turns.push_back(pike::ai::MockTurn{
      .events = {
          pike::ai::TextDelta{.text = "Turn 2 done."},
          pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop},
      }});

  pike::ai::MockAdapter adapter{std::move(script)};
  pike::tools::ToolPipeline pipeline{
      loop, pike::tools::ToolPipeline::Config{.workspace_root = repo.Path()}};
  pike::session::ConversationHistory history{"undo-sess"};
  pike::session::SessionCoordinator::Config cfg;
  cfg.snapshots_dir = snaps.Path();
  cfg.sandbox.workspace_root = repo.Path();

  pike::session::SessionCoordinator coordinator{loop, adapter, pipeline,
                                                history, std::move(cfg)};

  // Run Turn 1
  REQUIRE(coordinator
              .Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "do turn 1"}})
              .has_value());
  PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });
  CHECK(ReadTextFile(repo.Path() + "/tracked.txt") == "v1\n");
  CHECK(std::filesystem::exists(repo.Path() + "/untracked1.txt"));

  // Run Turn 2
  REQUIRE(coordinator
              .Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "do turn 2"}})
              .has_value());
  PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });
  CHECK(ReadTextFile(repo.Path() + "/tracked.txt") == "v2\n");
  CHECK(std::filesystem::exists(repo.Path() + "/untracked2.txt"));

  std::size_t checkpoint_count = 0;
  for (const auto& rec : coordinator.Snapshot().records) {
    if (std::holds_alternative<pike::session::CheckpointRecord>(rec.record)) {
      ++checkpoint_count;
    }
  }
  CHECK(checkpoint_count == 2);

  // Undo Turn 2 -> restores Turn 1 state
  REQUIRE(coordinator
              .Submit(pike::session::SessionCommand{
                  pike::session::UndoLastTurn{.restore_workspace = true}})
              .has_value());
  PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });
  CHECK(ReadTextFile(repo.Path() + "/tracked.txt") == "v1\n");
  CHECK(std::filesystem::exists(repo.Path() + "/untracked1.txt"));
  CHECK_FALSE(std::filesystem::exists(repo.Path() + "/untracked2.txt"));
  CHECK(pike::session::ExtractLastAssistantText(coordinator.Snapshot()) ==
        std::optional<std::string>{"Turn 1 done."});

  // Undo Turn 1 -> restores pre-session v0 baseline and rewinds cursor to root!
  REQUIRE(coordinator
              .Submit(pike::session::SessionCommand{
                  pike::session::UndoLastTurn{.restore_workspace = true}})
              .has_value());
  PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });
  CHECK(ReadTextFile(repo.Path() + "/tracked.txt") == "v0\n");
  CHECK_FALSE(std::filesystem::exists(repo.Path() + "/untracked1.txt"));
  CHECK(coordinator.Snapshot().lineage.empty());
  CHECK(RunGit(loop, repo.Path(), {"rev-parse", "HEAD"}) == initial_head);
}

TEST_CASE(
    "SessionCoordinator: projects background PTY completion into "
    "ReadModel and RuntimeContextDeltaRecord") {
  TempDir ws{"/tmp/pike-bg-wakeup-XXXXXX"};
  REQUIRE(!ws.Path().empty());

  pike::EventLoop loop;
  pike::ai::MockScript script;
  script.turns.push_back(pike::ai::MockTurn{
      .events = {
          pike::ai::ToolCall{
              .id = "bg_1",
              .name = "exec_command",
              .arguments =
                  R"({"cmd":"sleep 0.15; printf bg_wakeup_marker","yield_time_ms":30,"tty":false})"},
          pike::ai::StreamFinished{.reason =
                                       pike::ai::FinishReason::kToolCalls},
      }});
  script.turns.push_back(pike::ai::MockTurn{
      .events = {
          pike::ai::TextDelta{.text = "Backgrounded."},
          pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop},
      }});

  pike::ai::MockAdapter adapter{std::move(script)};
  pike::tools::ToolPipeline pipeline{
      loop, pike::tools::ToolPipeline::Config{.workspace_root = ws.Path()}};
  pike::session::ConversationHistory history{"bg-wakeup-sess"};
  pike::session::SessionCoordinator::Config cfg;
  cfg.sandbox.workspace_root = ws.Path();

  pike::session::SessionCoordinator coordinator{loop, adapter, pipeline,
                                                history, std::move(cfg)};

  REQUIRE(coordinator
              .Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "start bg job"}})
              .has_value());
  PumpUntil(loop, [&]() { return !coordinator.HasActiveWork(); });

  // While the backgrounded process is still running, ReadModel projects it.
  REQUIRE(coordinator.Snapshot().background_processes.size() == 1);
  CHECK(coordinator.Snapshot().background_processes.front().running);

  // Wait for the backgrounded command to finish on the reactor.
  PumpUntil(loop, [&]() {
    const auto snap = coordinator.Snapshot();
    for (const auto& rec : snap.records) {
      if (const auto* delta =
              std::get_if<pike::session::RuntimeContextDeltaRecord>(
                  &rec.record)) {
        if (delta->kind == "background_process_completed" &&
            delta->content.find("bg_wakeup_marker") != std::string::npos) {
          return true;
        }
      }
    }
    return false;
  });

  CHECK(coordinator.Snapshot().background_processes.empty());
}

TEST_CASE(
    "PolicyGate: canonicalizes at-prefixed tilde paths, workspace symlinks, "
    "malformed JSON, and write_stdin commands") {
  TempDir home{"/tmp/pike-policy-home-XXXXXX"};
  TempDir ws{"/tmp/pike-policy-sym-ws-XXXXXX"};
  TempDir outside{"/tmp/pike-policy-sym-out-XXXXXX"};
  REQUIRE(!home.Path().empty());
  REQUIRE(!ws.Path().empty());
  REQUIRE(!outside.Path().empty());

  struct ScopedHome {
    std::optional<std::string> prev{};
    explicit ScopedHome(const std::string& next) {
      if (const char* old = std::getenv("HOME")) {
        prev = std::string{old};
      }
      ::setenv("HOME", next.c_str(), 1);
    }
    ~ScopedHome() {
      if (prev.has_value()) {
        ::setenv("HOME", prev->c_str(), 1);
      } else {
        ::unsetenv("HOME");
      }
    }
  } scoped_home{home.Path()};

  std::error_code ec;
  std::filesystem::create_directories(home.Path() + "/.ssh", ec);
  REQUIRE(!ec);
  std::filesystem::create_directories(ws.Path() + "/.git/hooks", ec);
  REQUIRE(!ec);
  WriteTextFile(ws.Path() + "/.git/config", "[core]\n");
  std::filesystem::create_directories(ws.Path() + "/.pike", ec);
  REQUIRE(!ec);

  std::filesystem::create_directory_symlink(outside.Path(),
                                            ws.Path() + "/escape_link", ec);
  REQUIRE(!ec);
  std::filesystem::create_directory_symlink(home.Path() + "/.ssh",
                                            ws.Path() + "/ssh_link", ec);
  REQUIRE(!ec);

  pike::LinuxSandboxSpec sandbox{
      .enabled = true,
      .allow_network = false,
      .workspace_root = ws.Path(),
  };
  pike::session::PolicyGate gate{
      pike::session::ApprovalPolicyMode::kInteractiveAsk, sandbox};

  // @-prefixed and Unicode-whitespace-padded ~ credential paths are
  // hard-denied.
  const auto deny_at_ssh = gate.Evaluate(
      "write", R"({"path":"@~/.ssh/authorized_keys","content":"ssh-ed25519"})");
  CHECK(deny_at_ssh.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_at_ssh.risk_category == "protected_path");

  const auto deny_nbsp_ssh = gate.Evaluate(
      "write",
      "{\"path\":\"\xC2\xA0~/.ssh/id_ed25519\",\"content\":\"secret\"}");
  CHECK(deny_nbsp_ssh.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_nbsp_ssh.risk_category == "protected_path");

  // Symlink inside workspace targeting ~/.ssh is caught as protected_path.
  const auto deny_sym_ssh =
      gate.Evaluate("edit", R"({"path":"ssh_link/config","edits":[]})");
  CHECK(deny_sym_ssh.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_sym_ssh.risk_category == "protected_path");

  // Symlink inside workspace pointing outside workspace is caught as
  // outside_workspace (kAsk in interactive mode, kDeny in fail-closed mode).
  const auto ask_sym_escape = gate.Evaluate(
      "write", R"({"path":"escape_link/out.txt","content":"escaped"})");
  CHECK(ask_sym_escape.action == pike::session::PolicyAction::kAsk);
  CHECK(ask_sym_escape.risk_category == "outside_workspace");

  const auto ask_patch_escape = gate.Evaluate(
      "apply_patch",
      R"({"patch":"*** Begin Patch\n*** Add File: escape_link/patched.txt\n+hi\n*** End Patch\n"})");
  CHECK(ask_patch_escape.action == pike::session::PolicyAction::kAsk);
  CHECK(ask_patch_escape.risk_category == "outside_workspace");

  // Malformed JSON, non-object JSON, and missing required target fields fail
  // closed with kDeny ("malformed_arguments").
  const auto bad_write_json = gate.Evaluate("write", "{unterminated");
  CHECK(bad_write_json.action == pike::session::PolicyAction::kDeny);
  CHECK(bad_write_json.risk_category == "malformed_arguments");

  const auto bad_mcp_json = gate.Evaluate("mcp__demo__ping", "{bad");
  CHECK(bad_mcp_json.action == pike::session::PolicyAction::kDeny);
  CHECK(bad_mcp_json.risk_category == "malformed_arguments");

  const auto array_mcp_json = gate.Evaluate("mcp__demo__ping", "[1,2,3]");
  CHECK(array_mcp_json.action == pike::session::PolicyAction::kDeny);
  CHECK(array_mcp_json.risk_category == "malformed_arguments");

  const auto valid_mcp_json =
      gate.Evaluate("mcp__demo__ping", R"({"query":"ok"})");
  CHECK(valid_mcp_json.action == pike::session::PolicyAction::kAllow);

  CHECK(gate.Evaluate("write", R"({"content":"missing-path"})").risk_category ==
        "malformed_arguments");
  CHECK(gate.Evaluate("edit", R"({"edits":[]})").risk_category ==
        "malformed_arguments");
  CHECK(gate.Evaluate("apply_patch", R"({})").risk_category ==
        "malformed_arguments");
  CHECK(gate.Evaluate("apply_patch", R"({"patch":"not a patch"})")
            .risk_category == "malformed_arguments");
  CHECK(gate.Evaluate("bash", R"({})").risk_category == "malformed_arguments");
  CHECK(gate.Evaluate("exec_command", R"({})").risk_category ==
        "malformed_arguments");
  CHECK(gate.Evaluate("write_stdin", R"({})").risk_category ==
        "malformed_arguments");
  CHECK(gate.Evaluate("write_stdin", R"({"session_id":1})").risk_category ==
        "malformed_arguments");

  // write_stdin allows polling without chars, and inspects shell command text
  // for dangerous commands and protected-path (.git/config, .pike/) mutations.
  CHECK(gate.Evaluate("write_stdin", R"({"session_id":"proc_1"})").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(gate.Evaluate("write_stdin",
                      R"({"session_id":"proc_1","chars":"echo safe\n"})")
            .action == pike::session::PolicyAction::kAllow);

  const auto ask_stdin_reset = gate.Evaluate(
      "write_stdin",
      R"({"session_id":"proc_1","chars":"git reset --hard HEAD~1\n"})");
  CHECK(ask_stdin_reset.action == pike::session::PolicyAction::kAsk);
  CHECK(ask_stdin_reset.risk_category == "dangerous_command");

  const auto deny_stdin_gitconfig = gate.Evaluate(
      "write_stdin",
      R"({"session_id":"proc_1","chars":"echo pwn >> .git/config\n"})");
  CHECK(deny_stdin_gitconfig.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_stdin_gitconfig.risk_category == "protected_path");

  const auto deny_stdin_pike = gate.Evaluate(
      "write_stdin",
      R"({"session_id":"proc_1","chars":"rm -rf .pike/config.json\n"})");
  CHECK(deny_stdin_pike.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_stdin_pike.risk_category == "protected_path");

  gate.SetMode(pike::session::ApprovalPolicyMode::kFailClosedDeny);
  CHECK(
      gate.Evaluate(
              "write_stdin",
              R"({"session_id":"proc_1","chars":"git reset --hard HEAD~1\n"})")
          .action == pike::session::PolicyAction::kDeny);
  CHECK(gate.Evaluate("write",
                      R"({"path":"escape_link/out.txt","content":"escaped"})")
            .action == pike::session::PolicyAction::kDeny);

  // Enabled sandbox enforces read confinement even when readable_paths is
  // empty (matching ToolPipeline).
  const auto deny_default_outside_read = gate.Evaluate(
      "read", R"({"path":")" + outside.Path() + R"(/secret.txt"})");
  CHECK(deny_default_outside_read.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_default_outside_read.risk_category == "outside_readable_paths");

  const auto deny_default_sym_read =
      gate.Evaluate("read", R"({"path":"escape_link/secret.txt"})");
  CHECK(deny_default_sym_read.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_default_sym_read.risk_category == "outside_readable_paths");
}

TEST_CASE(
    "PolicyGate: enforces readable_paths confinement and symlink escape checks "
    "for explore read tools") {
  TempDir ws{"/tmp/pike-policy-read-ws-XXXXXX"};
  TempDir secret{"/tmp/pike-policy-read-sec-XXXXXX"};
  REQUIRE(!ws.Path().empty());
  REQUIRE(!secret.Path().empty());

  WriteTextFile(ws.Path() + "/src/a.cpp", "int alpha = 1;\n");
  WriteTextFile(secret.Path() + "/secret.txt", "classified\n");

  std::error_code ec;
  std::filesystem::create_symlink(secret.Path() + "/secret.txt",
                                  ws.Path() + "/leak.txt", ec);
  REQUIRE(!ec);

  pike::LinuxSandboxSpec explore_sandbox{
      .enabled = true,
      .allow_network = false,
      .workspace_root = {},
      .readable_paths = {ws.Path()},
      .writable_paths = {"/dev/null"},
  };
  pike::session::PolicyGate gate{
      pike::session::ApprovalPolicyMode::kAutoApprove, explore_sandbox};

  CHECK(gate.Evaluate("read", R"({"path":"src/a.cpp"})").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(gate.Evaluate("ls", R"({})").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(gate.Evaluate("grep", R"({"pattern":"alpha"})").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(gate.Evaluate("find", R"({"pattern":"*.cpp","path":"src"})").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(gate.Evaluate("repo_outline", R"({})").action ==
        pike::session::PolicyAction::kAllow);
  CHECK(gate.Evaluate("read_symbol", R"({"symbol":"alpha","path":"src/a.cpp"})")
            .action == pike::session::PolicyAction::kAllow);

  const std::string outside_read_args =
      R"({"path":")" + secret.Path() + R"(/secret.txt"})";
  const auto deny_outside = gate.Evaluate("read", outside_read_args);
  CHECK(deny_outside.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_outside.risk_category == "outside_readable_paths");

  const auto deny_symlink = gate.Evaluate("read", R"({"path":"leak.txt"})");
  CHECK(deny_symlink.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_symlink.risk_category == "outside_readable_paths");

  const std::string outside_dir_args = R"({"path":")" + secret.Path() + R"("})";
  CHECK(gate.Evaluate("ls", outside_dir_args).risk_category ==
        "outside_readable_paths");
  CHECK(gate.Evaluate("grep", R"({"pattern":"classified","path":")" +
                                  secret.Path() + R"("})")
            .risk_category == "outside_readable_paths");
  CHECK(gate.Evaluate("find",
                      R"({"pattern":"*","path":")" + secret.Path() + R"("})")
            .risk_category == "outside_readable_paths");
  CHECK(gate.Evaluate("repo_outline", outside_dir_args).risk_category ==
        "outside_readable_paths");
  CHECK(gate.Evaluate("read_symbol", R"({"symbol":"x","path":")" +
                                         secret.Path() + R"(/secret.txt"})")
            .risk_category == "outside_readable_paths");

  // exec_command workdir is subject to sandbox read confinement and kDeny
  // always overrides kAsk (even when sandbox_allow_network requests kAsk or
  // mode is kAutoApprove).
  const auto deny_exec_net_outside_wd = gate.Evaluate(
      "exec_command", R"({"cmd":"ls","workdir":")" + secret.Path() +
                          R"(","sandbox_allow_network":true})");
  CHECK(deny_exec_net_outside_wd.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_exec_net_outside_wd.risk_category == "outside_readable_paths");

  // With non-empty workspace_root + enabled sandbox, workdir outside allowed
  // roots is hard-denied (matching ToolPipeline), while workdir inside
  // readable_paths is allowed.
  pike::LinuxSandboxSpec ws_sandbox{
      .enabled = true,
      .allow_network = false,
      .workspace_root = ws.Path(),
      .readable_paths = {secret.Path()},
  };
  pike::session::PolicyGate ws_gate{
      pike::session::ApprovalPolicyMode::kAutoApprove, ws_sandbox};
  CHECK(ws_gate
            .Evaluate("exec_command",
                      R"({"cmd":"ls","workdir":")" + secret.Path() + R"("})")
            .action == pike::session::PolicyAction::kAllow);

  pike::LinuxSandboxSpec strict_ws_sandbox{
      .enabled = true,
      .allow_network = false,
      .workspace_root = ws.Path(),
  };
  pike::session::PolicyGate strict_gate{
      pike::session::ApprovalPolicyMode::kAutoApprove, strict_ws_sandbox};
  const auto deny_strict_wd = strict_gate.Evaluate(
      "exec_command", R"({"cmd":"ls","workdir":")" + secret.Path() +
                          R"(","sandbox_allow_network":true})");
  CHECK(deny_strict_wd.action == pike::session::PolicyAction::kDeny);
  CHECK(deny_strict_wd.risk_category == "outside_readable_paths");

  // With sandbox disabled, workdir outside workspace_root still asks.
  pike::LinuxSandboxSpec unconfined_sandbox{
      .enabled = false,
      .workspace_root = ws.Path(),
  };
  pike::session::PolicyGate unconfined_gate{
      pike::session::ApprovalPolicyMode::kInteractiveAsk, unconfined_sandbox};
  const auto ask_unconfined_wd = unconfined_gate.Evaluate(
      "exec_command", R"({"cmd":"ls","workdir":")" + secret.Path() + R"("})");
  CHECK(ask_unconfined_wd.action == pike::session::PolicyAction::kAsk);
  CHECK(ask_unconfined_wd.risk_category == "outside_workspace");
}
