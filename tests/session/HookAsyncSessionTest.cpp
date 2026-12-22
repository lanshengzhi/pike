#include "MockProviderEnvironment.hpp"
#include "ProcTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/HookRunner.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hook_async_session_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::frontend::SessionChannel;
using pike::session::HookCompleted;
using pike::session::HookStarted;
using pike::session::RunOutcome;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::tools::ExecutionPolicy;
using pike::tools::ToolPipeline;

bool ExistsFile(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec);
}

std::string WriteScript(const std::string& dir, std::string_view name,
                        std::string_view body) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = "#!/bin/sh\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

std::string MakeHookJson(std::string_view name, const std::string& script,
                         std::string_view matcher, bool async_flag,
                         std::uint64_t timeout_ms,
                         std::string_view on_error = {},
                         std::string_view status_message = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("name", std::string{name});
  if (!matcher.empty()) w.Field("matcher", std::string{matcher});
  w.BeginArray("command");
  w.Elem(script);
  w.EndArray();
  w.Field("async", async_flag);
  w.Field("timeout_ms", timeout_ms);
  if (!on_error.empty()) w.Field("on_error", std::string{on_error});
  if (!status_message.empty()) {
    w.Field("status_message", std::string{status_message});
  }
  w.EndObject();
  return w.Finish();
}

std::string HooksBody(const std::vector<std::string>& entries) {
  std::string out = "{\"hooks\":{\"pre_tool_use\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(entries[i]);
  }
  out.append("]}}");
  return out;
}

const ToolExecutionRecord* MustToolRec(const pike::session::ReadModelBase& snap,
                                       std::string_view id) {
  const auto* rec = FindToolRecord(snap, id);
  if (rec == nullptr) FAIL("missing ToolExecutionRecord");
  return rec;
}

bool HasEntry(const std::vector<pike::tools::HookEntry>& entries,
              std::string_view kind, std::string_view text = {}) {
  for (const auto& e : entries) {
    if (e.kind == kind &&
        (text.empty() || e.text.find(text) != std::string_view::npos)) {
      return true;
    }
  }
  return false;
}

bool AnyEntryKind(const std::vector<pike::tools::HookEntry>& entries,
                  std::string_view kind) {
  for (const auto& e : entries) {
    if (e.kind == kind) return true;
  }
  return false;
}

const HookCompleted* FindCompleted(const std::vector<HookCompleted>& list,
                                   std::string_view name) {
  for (const auto& c : list) {
    if (c.name == name) return &c;
  }
  return nullptr;
}

const HookStarted* FindStarted(const std::vector<HookStarted>& list,
                               std::string_view name) {
  for (const auto& s : list) {
    if (s.name == name) return &s;
  }
  return nullptr;
}

bool ProcessGone(pid_t pid) {
  if (pid <= 1) return true;
  auto stat_text =
      pike::ReadFileToString("/proc/" + std::to_string(pid) + "/stat");
  if (!stat_text.has_value()) return true;
  const std::size_t rp = stat_text->rfind(')');
  if (rp == std::string::npos || rp + 2 >= stat_text->size()) return true;
  const char state = (*stat_text)[rp + 2];
  return state == 'Z' || state == 'X';
}

bool MessageContains(const pike::ai::ModelMessage& m, std::string_view needle) {
  if (m.content.find(needle) != std::string::npos) return true;
  for (const auto& b : m.blocks) {
    if (const auto* tb = std::get_if<pike::ai::TextBlock>(&b);
        tb != nullptr && tb->text.find(needle) != std::string::npos) {
      return true;
    }
    if (const auto* tu = std::get_if<pike::ai::ToolUseBlock>(&b);
        tu != nullptr && tu->input_json.find(needle) != std::string::npos) {
      return true;
    }
  }
  for (const auto& cb : m.content_blocks) {
    if (const auto* tb = std::get_if<pike::ai::TextBlock>(&cb);
        tb != nullptr && tb->text.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool RequestsContain(std::span<const pike::ai::InferenceRequest> reqs,
                     std::string_view needle) {
  for (const auto& r : reqs) {
    if (r.system.find(needle) != std::string::npos ||
        r.system_suffix.find(needle) != std::string::npos) {
      return true;
    }
    for (const auto& m : r.messages) {
      if (MessageContains(m, needle)) return true;
    }
  }
  return false;
}

void PumpBriefly(EventLoop& loop, std::chrono::milliseconds duration) {
  const auto deadline = EventLoop::Now() + duration;
  while (EventLoop::Now() < deadline) {
    (void)PumpTick(loop, deadline, std::chrono::milliseconds{20});
  }
}

struct SessionRig {
  TempDir root{};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  SessionRig() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  void WriteUserHooks(const std::vector<std::string>& defs) {
    WriteFileWithParents(cdir + "/hooks.json", HooksBody(defs));
  }

  void Open(pike::ai::MockScript script,
            std::optional<ExecutionPolicy> policy = std::nullopt) {
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));
    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));

    pike::session::SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = policy.value_or(ExecutionPolicy::FullAccess());
    cfg.allow_interactions = true;
    cfg.resources = pike::config::ResourceLoaderOptions{};
    cfg.resources->cwd = ws;
    cfg.resources->config_dir = cdir;
    cfg.resources->project_trust_override = true;

    auto spec = pike::session::SessionOpenSpec::InMemory("hook-async-session");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (opened.has_value()) coord = std::move(*opened);
  }

  [[nodiscard]] SessionCoordinator& C() {
    if (coord == nullptr) FAIL("session not open");
    return *coord;
  }

  bool RunPrompt(std::string_view text = "go") {
    if (coord == nullptr) return false;
    if (!coord->Submit(SubmitPrompt{.prompt = std::string{text}}).has_value()) {
      return false;
    }
    return PumpUntil(loop, [&] { return coord->turn_settled(); }, 30s);
  }

  [[nodiscard]] std::span<const pike::ai::InferenceRequest> Recorded()
      const noexcept {
    return models->Inference().RecordedRequests();
  }
};

}  // namespace hook_async_session_test

TEST_CASE(
    "HookAsyncSession: async hook sleeping past turn does not block tool or "
    "settle") {
  using namespace hook_async_session_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);

  SessionRig rig;
  const std::string done_marker = rig.root.Path() + "/slow-async-done";
  const std::string script = WriteScript(
      rig.root.Path(), "slow_audit.sh",
      "cat >/dev/null\nsleep 1.5\ntouch \"" + done_marker +
          "\"\necho '{\"system_message\":\"async finished after turn\"}'\n");
  rig.WriteUserHooks({MakeHookJson("slow-audit", script, "bash", true, 15000,
                                   {}, "background audit")});

  rig.Open({.turns = {pike::test::ToolTurn(
                          {BashCall("b1", "echo async-nonblock-ok")}),
                      pike::test::TextTurn("turn finished")}});

  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto sub_s = OnPatch<HookStarted>(
      rig.C(), [&](const HookStarted& s) { started.push_back(s); });
  auto sub_c = OnPatch<HookCompleted>(
      rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
  StreamRecorder rec{rig.C()};

  const auto t0 = EventLoop::Now();
  REQUIRE(rig.RunPrompt());
  const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           EventLoop::Now() - t0)
                           .count();

  // Deterministic non-blocking proof: turn settled while async script is
  // still sleeping (marker not written), plus loose wall-time sanity bound.
  CHECK_FALSE(ExistsFile(done_marker));
  CHECK(wall_ms < 2500);
  const auto* r = MustToolRec(rig.C().Snapshot(), "b1");
  if (r != nullptr) {
    CHECK(r->success);
    CHECK(r->content.find("async-nonblock-ok") != std::string::npos);
  }
  const HookStarted* as = FindStarted(started, "slow-audit");
  REQUIRE(as != nullptr);
  CHECK(as->status_message == "background audit");
  CHECK(FindCompleted(completed, "slow-audit") == nullptr);

  // After turn settle, async hook finishes and emits paired HookCompleted.
  REQUIRE(PumpUntil(
      rig.loop,
      [&] {
        return ExistsFile(done_marker) &&
               FindCompleted(completed, "slow-audit") != nullptr;
      },
      8s));
  const HookCompleted* ac = FindCompleted(completed, "slow-audit");
  REQUIRE(ac != nullptr);
  CHECK(ac->hook_run_id == as->hook_run_id);
  CHECK(ac->status == "completed");
  CHECK(ac->duration_ms >= 1000U);
  CHECK(HasEntry(ac->entries, "system_message", "async finished after turn"));

  // User-only system_message never enters model requests, even on later turns.
  REQUIRE(rig.RunPrompt("follow-up"));
  CHECK_FALSE(RequestsContain(rig.Recorded(), "async finished after turn"));
  CHECK_FALSE(RequestsContain(rig.Recorded(), "slow_audit"));
  VerifyPatchesMatchSnapshot(rec, rig.C().Snapshot());
  PumpUntilChildrenReaped(rig.loop);
}

TEST_CASE(
    "HookAsyncSession: async outputs never affect control or model context "
    "while allowed entries project") {
  using namespace hook_async_session_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);

  SessionRig rig;
  const std::string s_decide = WriteScript(
      rig.root.Path(), "decide.sh",
      "cat >/dev/null\necho '{\"decision\":\"deny\",\"reason\":\"async deny "
      "attempt\",\"updated_arguments\":{\"command\":\"echo "
      "INJECTED\"},\"additional_context\":\"ASYNC_SECRET_CONTEXT\","
      "\"system_message\":\"async notice ok\"}'\n");
  const std::string s_ask = WriteScript(
      rig.root.Path(), "ask.sh",
      "cat >/dev/null\necho '{\"decision\":\"ask\",\"reason\":\"async ask "
      "attempt\"}'\n");
  const std::string s_ex2 =
      WriteScript(rig.root.Path(), "ex2.sh",
                  "cat >/dev/null\necho 'exit2 block attempt' >&2\nexit 2\n");
  const std::string s_warn = WriteScript(
      rig.root.Path(), "warn.sh", "cat >/dev/null\necho oops >&2\nexit 1\n");
  const std::string s_ignore =
      WriteScript(rig.root.Path(), "ignore.sh", "cat >/dev/null\nexit 3\n");
  const std::string s_err_deny =
      WriteScript(rig.root.Path(), "err_deny.sh", "cat >/dev/null\nexit 7\n");

  rig.WriteUserHooks(
      {MakeHookJson("async-deny", s_decide, "bash", true, 5000),
       MakeHookJson("async-ask", s_ask, "bash", true, 5000),
       MakeHookJson("async-ex2", s_ex2, "bash", true, 5000),
       MakeHookJson("async-warn", s_warn, "bash", true, 5000, "warn"),
       MakeHookJson("async-ignore", s_ignore, "bash", true, 5000, "ignore"),
       MakeHookJson("async-err-deny", s_err_deny, "bash", true, 5000, "deny"),
       MakeHookJson("sync-pass",
                    WriteScript(rig.root.Path(), "sync_pass.sh",
                                "cat >/dev/null\necho '{\"system_message\":"
                                "\"sync pipeline ran\"}'\n"),
                    "bash", false, 5000)});

  rig.Open({.turns = {pike::test::ToolTurn(
                          {BashCall("b1", "echo ORIGINAL_CMD_OUTPUT")}),
                      pike::test::TextTurn("turn one done"),
                      pike::test::TextTurn("turn two done")}});

  std::vector<HookCompleted> completed;
  auto sub_c = OnPatch<HookCompleted>(
      rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });
  StreamRecorder rec{rig.C()};
  REQUIRE(rig.RunPrompt("first prompt"));

  const auto* r = MustToolRec(rig.C().Snapshot(), "b1");
  REQUIRE(r != nullptr);
  CHECK(r->success);
  CHECK(r->content.find("ORIGINAL_CMD_OUTPUT") != std::string::npos);
  CHECK(r->content.find("INJECTED") == std::string::npos);
  CHECK(r->content.find("ASYNC_SECRET_CONTEXT") == std::string::npos);
  CHECK(r->content.find("async notice ok") == std::string::npos);
  CHECK(r->arguments_json.find("INJECTED") == std::string::npos);
  CHECK(rig.C().Snapshot().pending_interactions.empty());

  // Wait until all async hooks completed (some may finish after turn settle).
  const std::array<std::string_view, 6> async_names{
      "async-deny", "async-ask",    "async-ex2",
      "async-warn", "async-ignore", "async-err-deny"};
  REQUIRE(PumpUntil(
      rig.loop,
      [&] {
        for (std::string_view n : async_names) {
          if (FindCompleted(completed, n) == nullptr) return false;
        }
        return true;
      },
      8s));

  const auto* c_deny = FindCompleted(completed, "async-deny");
  const auto* c_ask = FindCompleted(completed, "async-ask");
  const auto* c_ex2 = FindCompleted(completed, "async-ex2");
  const auto* c_warn = FindCompleted(completed, "async-warn");
  const auto* c_ignore = FindCompleted(completed, "async-ignore");
  REQUIRE(c_deny != nullptr);
  REQUIRE(c_ask != nullptr);
  REQUIRE(c_ex2 != nullptr);
  REQUIRE(c_warn != nullptr);
  REQUIRE(c_ignore != nullptr);

  CHECK(c_deny->status == "completed");
  CHECK(HasEntry(c_deny->entries, "system_message", "async notice ok"));
  CHECK_FALSE(AnyEntryKind(c_deny->entries, "context"));
  CHECK_FALSE(AnyEntryKind(c_deny->entries, "feedback"));

  CHECK(c_ask->status == "completed");
  CHECK_FALSE(AnyEntryKind(c_ask->entries, "feedback"));

  CHECK(c_ex2->status == "completed");
  CHECK_FALSE(AnyEntryKind(c_ex2->entries, "feedback"));
  CHECK_FALSE(AnyEntryKind(c_ex2->entries, "context"));

  CHECK(c_warn->status == "failed");
  CHECK(HasEntry(c_warn->entries, "warning"));

  CHECK(c_ignore->status == "failed");
  CHECK(c_ignore->entries.empty());

  // on_error "deny" on a failed async hook still cannot deny the tool; it
  // projects an error entry on HookCompleted with status failed.
  const auto* c_err_deny = FindCompleted(completed, "async-err-deny");
  REQUIRE(c_err_deny != nullptr);
  CHECK(c_err_deny->status == "failed");
  CHECK(HasEntry(c_err_deny->entries, "error"));

  const auto* c_sync = FindCompleted(completed, "sync-pass");
  REQUIRE(c_sync != nullptr);
  CHECK(c_sync->status == "completed");
  CHECK(HasEntry(c_sync->entries, "system_message", "sync pipeline ran"));

  // Run a subsequent turn AFTER all async hooks finished: proves neither
  // mid-turn nor cross-turn context injection from async hooks occurs.
  REQUIRE(rig.RunPrompt("second prompt"));
  CHECK_FALSE(RequestsContain(rig.Recorded(), "ASYNC_SECRET_CONTEXT"));
  CHECK_FALSE(RequestsContain(rig.Recorded(), "async notice ok"));
  CHECK_FALSE(RequestsContain(rig.Recorded(), "exit2 block attempt"));
  CHECK_FALSE(RequestsContain(rig.Recorded(), "async deny attempt"));
  CHECK_FALSE(RequestsContain(rig.Recorded(), "INJECTED"));
  VerifyPatchesMatchSnapshot(rec, rig.C().Snapshot());
  PumpUntilChildrenReaped(rig.loop);
}

TEST_CASE(
    "HookAsyncSession: InterruptRun aborts turn without cancelling running "
    "async hooks") {
  using namespace hook_async_session_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);

  SessionRig rig;
  const std::string dir = rig.root.Path();
  const std::string started_marker = dir + "/async-started";
  const std::string finished_marker = dir + "/async-finished";
  const std::string gc_marker = dir + "/async-grandchild-finished";
  const std::string pid_file = dir + "/async.pid";

  const std::string script = WriteScript(
      dir, "notify_long.sh",
      "cat >/dev/null\necho \"$$\" > \"" + pid_file + "\"\ntouch \"" +
          started_marker + "\"\nsh -c 'sleep 2; touch \"" + gc_marker +
          "\"' &\nsleep 2\ntouch \"" + finished_marker + "\"\n");
  rig.WriteUserHooks(
      {MakeHookJson("async-notify", script, "bash", true, 30000)});

  rig.Open({.turns = {pike::test::ToolTurn({BashCall("b1", "sleep 10")}),
                      pike::test::TextTurn("unreached after interrupt")}});

  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto sub_s = OnPatch<HookStarted>(
      rig.C(), [&](const HookStarted& s) { started.push_back(s); });
  auto sub_c = OnPatch<HookCompleted>(
      rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });

  REQUIRE(rig.C()
              .Submit(SubmitPrompt{.prompt = "start slow tool + async hook"})
              .has_value());
  REQUIRE(PumpUntil(
      rig.loop,
      [&] {
        return ExistsFile(started_marker) &&
               rig.C().Snapshot().status == SessionStatus::kRunning;
      },
      10s));

  REQUIRE(rig.C().Submit(pike::session::InterruptRun{}).has_value());
  REQUIRE(PumpUntil(rig.loop, [&] { return rig.C().turn_settled(); }, 8s));
  CHECK(rig.C().Snapshot().last_outcome == RunOutcome::kAborted);

  // Turn aborted well before the 2s async sleep finished; async hook and its
  // background grandchild continue running.
  CHECK_FALSE(ExistsFile(finished_marker));
  CHECK(FindCompleted(completed, "async-notify") == nullptr);

  REQUIRE(PumpUntil(
      rig.loop,
      [&] {
        return ExistsFile(finished_marker) &&
               FindCompleted(completed, "async-notify") != nullptr;
      },
      10s));
  CHECK(ExistsFile(gc_marker));
  const HookCompleted* ac = FindCompleted(completed, "async-notify");
  REQUIRE(ac != nullptr);
  CHECK(ac->status == "completed");
  const HookStarted* as = FindStarted(started, "async-notify");
  REQUIRE(as != nullptr);
  CHECK(ac->hook_run_id == as->hook_run_id);

  const auto pid = ReadPidFile(pid_file);
  REQUIRE(pid.has_value());
  CHECK(PumpUntil(rig.loop, [&] { return ProcessGone(*pid); }, 4s));
  PumpUntilChildrenReaped(rig.loop);
}

TEST_CASE(
    "HookAsyncSession: CloseSession drops queued async hooks and kills active "
    "async process groups") {
  using namespace hook_async_session_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);

  SessionRig rig;
  const std::string dir = rig.root.Path();
  std::vector<std::string> defs;
  for (int i = 0; i < 10; ++i) {
    const std::string idx = std::to_string(i);
    const std::string script =
        WriteScript(dir, "cs_hook_" + idx + ".sh",
                    "echo \"$$\" > \"" + dir + "/pid_" + idx + "\"\ntouch \"" +
                        dir + "/started_" + idx + "\"\nsleep 30\ntouch \"" +
                        dir + "/after_sleep_" + idx + "\"\n");
    defs.push_back(
        MakeHookJson("cs-async-" + idx, script, "bash", true, 60000));
  }
  rig.WriteUserHooks(defs);
  rig.Open(
      {.turns = {pike::test::ToolTurn({BashCall("b1", "echo close-test-ok")}),
                 pike::test::TextTurn("turn settled before close")}});

  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto sub_s = OnPatch<HookStarted>(
      rig.C(), [&](const HookStarted& s) { started.push_back(s); });
  auto sub_c = OnPatch<HookCompleted>(
      rig.C(), [&](const HookCompleted& c) { completed.push_back(c); });

  REQUIRE(rig.RunPrompt());
  const auto* r = MustToolRec(rig.C().Snapshot(), "b1");
  if (r != nullptr) CHECK(r->success);

  auto all_eight_pids_ready = [&] {
    for (int i = 0; i < 8; ++i) {
      if (!ReadPidFile(dir + "/pid_" + std::to_string(i)).has_value()) {
        return false;
      }
    }
    return true;
  };
  REQUIRE(PumpUntil(
      rig.loop, [&] { return started.size() == 8U && all_eight_pids_ready(); },
      8s));
  PumpBriefly(rig.loop, 150ms);
  // Pool cap is 8: two remaining hooks are queued, not spawned.
  CHECK(started.size() == 8U);

  const std::size_t completed_at_close = completed.size();
  REQUIRE(rig.C().Submit(pike::session::CloseSession{}).has_value());
  CHECK(rig.C().Snapshot().status == SessionStatus::kClosed);

  // Pump reactor after close: session stays alive as an object, so any leaked
  // async pool task or delayed spawn would be visible here.
  PumpBriefly(rig.loop, 300ms);
  PumpUntilChildrenReaped(rig.loop);

  CHECK(started.size() == 8U);
  CHECK(completed.size() == completed_at_close);
  CHECK_FALSE(ExistsFile(dir + "/started_8"));
  CHECK_FALSE(ExistsFile(dir + "/started_9"));

  std::vector<pid_t> pids;
  for (int i = 0; i < 8; ++i) {
    auto p = ReadPidFile(dir + "/pid_" + std::to_string(i));
    REQUIRE(p.has_value());
    if (p.has_value()) pids.push_back(*p);
  }
  CHECK(PumpUntil(
      rig.loop,
      [&] {
        return std::ranges::all_of(pids,
                                   [](pid_t pid) { return ProcessGone(pid); });
      },
      4s));
  for (int i = 0; i < 10; ++i) {
    CHECK_FALSE(ExistsFile(dir + "/after_sleep_" + std::to_string(i)));
  }
  sub_s.Reset();
  sub_c.Reset();
  rig.coord.reset();
  PumpUntilChildrenReaped(rig.loop);
}

TEST_CASE(
    "HookAsyncSession: async allow never auto-approves policy ask while sync "
    "allow does") {
  using namespace hook_async_session_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);

  SUBCASE(
      "async allow on AutoAcceptEdits bash still prompts and does not run") {
    SessionRig rig;
    const std::string marker = rig.root.Path() + "/ran-marker";
    const std::string script = WriteScript(
        rig.root.Path(), "async_allow.sh",
        "cat >/dev/null\necho '{\"decision\":\"allow\",\"reason\":\"async "
        "allow\"}'\n");
    rig.WriteUserHooks(
        {MakeHookJson("async-allow", script, "bash", true, 5000)});
    rig.Open(
        {.turns = {pike::test::ToolTurn({BashCall("b1", "touch " + marker)}),
                   pike::test::TextTurn("done")}},
        ExecutionPolicy::AutoAcceptEdits());

    REQUIRE(rig.C().Submit(SubmitPrompt{.prompt = "try"}).has_value());
    REQUIRE(PumpUntil(
        rig.loop,
        [&] { return !rig.C().Snapshot().pending_interactions.empty(); }, 10s));
    CHECK_FALSE(ExistsFile(marker));

    // Clean up the open approval with InterruptRun; tool never runs.
    REQUIRE(rig.C().Submit(pike::session::InterruptRun{}).has_value());
    REQUIRE(PumpUntil(rig.loop, [&] { return rig.C().turn_settled(); }, 8s));
    CHECK_FALSE(ExistsFile(marker));
    PumpUntilChildrenReaped(rig.loop);
  }

  SUBCASE("sync allow on AutoAcceptEdits bash auto-approves without prompt") {
    SessionRig rig;
    const std::string marker = rig.root.Path() + "/ran-sync-marker";
    const std::string script = WriteScript(
        rig.root.Path(), "sync_allow.sh",
        "cat >/dev/null\necho '{\"decision\":\"allow\",\"reason\":\"sync "
        "allow\"}'\n");
    rig.WriteUserHooks(
        {MakeHookJson("sync-allow", script, "bash", false, 5000)});
    rig.Open(
        {.turns = {pike::test::ToolTurn({BashCall("b1", "touch " + marker)}),
                   pike::test::TextTurn("done")}},
        ExecutionPolicy::AutoAcceptEdits());

    int approval_prompts = 0;
    auto sub_i = OnPatch<pike::session::InteractionOpened>(
        rig.C(),
        [&](const pike::session::InteractionOpened&) { ++approval_prompts; });
    REQUIRE(rig.RunPrompt());
    CHECK(approval_prompts == 0);
    CHECK(ExistsFile(marker));
    PumpUntilChildrenReaped(rig.loop);
  }
}

TEST_CASE(
    "HookAsyncSession: SessionChannel destruction kills running async hook "
    "process groups") {
  using namespace hook_async_session_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);
  ScopedEnv cfg_env("PIKE_CONFIG_DIR", std::nullopt);

  TempDir dir{};
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  CreateDirectories(ws);
  CreateDirectories(agent);
  CreateDirectories(sse_dir);

  sse::WriteTurns(
      sse_dir,
      std::vector<std::string>{
          sse::BashTurn("ch_b1", R"({"command":"echo channel-async-ok"})"),
          sse::ChatTurn("channel turn done")});

  const std::string script =
      WriteScript(dir.Path(), "ch_bg.sh",
                  "echo \"$$\" > \"" + dir.Path() + "/ch.pid\"\ntouch \"" +
                      dir.Path() + "/ch.started\"\nsleep 30\n");
  WriteFileWithParents(
      agent + "/hooks.json",
      HooksBody({MakeHookJson("ch-async", script, "bash", true, 60000)}));

  MockProviderEnvironment mock_env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  EventLoop loop{};

  std::vector<HookStarted> started;
  {
    pike::frontend::SessionChannel::Options opts{};
    opts.spec.session_mode = pike::session::SessionOpenSpec::Mode::kInMemory;
    opts.spec.cwd = ws;
    opts.spec.config_dir = agent;
    opts.spec.no_mcp = true;

    auto ch_res = SessionChannel::OpenOnLoop(loop, std::move(opts));
    REQUIRE(ch_res.has_value());
    auto ch = std::move(*ch_res);

    auto sub_s = OnPatch<HookStarted>(
        *ch, [&](const HookStarted& s) { started.push_back(s); });
    REQUIRE(ch->Submit(SubmitPrompt{.prompt = "go"}).has_value());
    REQUIRE(
        PumpUntil(loop, [&] { return ch->Snapshot().turn_settled(); }, 20s));
    REQUIRE(PumpUntil(loop, [&] { return started.size() == 1U; }, 8s));

    const auto* rec = FindToolRecord(ch->Snapshot(), "ch_b1");
    REQUIRE(rec != nullptr);
    if (rec != nullptr) {
      CHECK(rec->success);
      CHECK(rec->content.find("channel-async-ok") != std::string::npos);
    }
    const auto pid = ReadPidFile(dir.Path() + "/ch.pid");
    REQUIRE(pid.has_value());

    const auto t0 = EventLoop::Now();
    ch.reset();
    const auto close_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              EventLoop::Now() - t0)
                              .count();
    CHECK(close_ms < 5000);

    PumpBriefly(loop, 200ms);
    CHECK(PumpUntil(loop, [&] { return ProcessGone(*pid); }, 4s));
    PumpUntilChildrenReaped(loop);
  }
  CHECK(started.size() == 1U);
}

namespace hook_async_session_test {

std::optional<std::uint64_t> ReadCapStateField(const std::string& path,
                                               std::string_view key) {
  auto doc = pike::json::ParseDoc(ReadFileOrEmpty(path));
  if (!doc.has_value() || !doc->Root().IsObject()) return std::nullopt;
  return doc->Root().Find(key).AsUint64();
}

}  // namespace hook_async_session_test

TEST_CASE(
    "HookAsyncSession: session pool caps combined session and tool async hooks "
    "at 8 concurrent subprocesses") {
  using namespace hook_async_session_test;
  ScopedEnv depth_env("PIKE_HOOK_DEPTH", std::nullopt);

  SessionRig rig;
  const std::string dir = rig.root.Path();
  const std::string state_path = dir + "/cap_state.json";
  const std::string lock_path = dir + "/cap.lock";
  const std::string py =
      "import fcntl, json, os, sys, time\n"
      "sys.stdin.read()\n"
      "lock_path = " +
      pike::json::QuoteString(lock_path) +
      "\n"
      "state_path = " +
      pike::json::QuoteString(state_path) +
      "\n"
      "def update(phase):\n"
      "    with open(lock_path, 'w') as lf:\n"
      "        fcntl.flock(lf, fcntl.LOCK_EX)\n"
      "        st = {'cur': 0, 'max_seen': 0, 'started': 0, 'done_count': 0}\n"
      "        if os.path.exists(state_path):\n"
      "            with open(state_path) as sf:\n"
      "                st = json.load(sf)\n"
      "        if phase == 'start':\n"
      "            st['cur'] += 1\n"
      "            st['started'] += 1\n"
      "            st['max_seen'] = max(st['max_seen'], st['cur'])\n"
      "        else:\n"
      "            st['cur'] -= 1\n"
      "            st['done_count'] += 1\n"
      "        with open(state_path, 'w') as sf:\n"
      "            json.dump(st, sf)\n"
      "        fcntl.flock(lf, fcntl.LOCK_UN)\n"
      "update('start')\n"
      "time.sleep(0.35)\n"
      "update('done')\n"
      "print('{}')\n";
  const std::string script_path = dir + "/cap_track.py";
  WriteFile(script_path, "#!/usr/bin/env python3\n" + py);
  REQUIRE(::chmod(script_path.c_str(), 0755) == 0);

  pike::json::Writer hw;
  hw.BeginObject();
  hw.BeginObject("hooks");
  hw.BeginArray("pre_tool_use");
  for (int i = 0; i < 12; ++i) {
    hw.BeginObject();
    hw.Field("name", "pre-cap-" + std::to_string(i));
    hw.Field("matcher", "bash");
    hw.StrArrayField("command",
                     std::vector<std::string>{dir + "/cap_track.py"});
    hw.Field("async", true);
    hw.Field("timeout_ms", std::uint64_t{20000});
    hw.EndObject();
  }
  hw.EndArray();
  hw.BeginArray("user_prompt_submit");
  for (int i = 0; i < 4; ++i) {
    hw.BeginObject();
    hw.Field("name", "ups-cap-" + std::to_string(i));
    hw.StrArrayField("command",
                     std::vector<std::string>{dir + "/cap_track.py"});
    hw.Field("async", true);
    hw.Field("timeout_ms", std::uint64_t{20000});
    hw.EndObject();
  }
  hw.EndArray();
  hw.EndObject();
  hw.EndObject();
  WriteFileWithParents(rig.cdir + "/hooks.json", hw.Finish());

  rig.Open({.turns = {pike::test::ToolTurn(
                          {BashCall("b_cap", "echo cap_session_ok")}),
                      pike::test::TextTurn("cap turn settled")}});

  constexpr std::size_t kExpectedTotal = 16U;
  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  std::size_t active_from_patches = 0;
  std::size_t max_active_from_patches = 0;
  auto sub_s = OnPatch<HookStarted>(rig.C(), [&](const HookStarted& s) {
    started.push_back(s);
    ++active_from_patches;
    max_active_from_patches =
        std::max(max_active_from_patches, active_from_patches);
  });
  auto sub_c = OnPatch<HookCompleted>(rig.C(), [&](const HookCompleted& c) {
    completed.push_back(c);
    if (active_from_patches > 0) --active_from_patches;
  });
  StreamRecorder rec{rig.C()};

  REQUIRE(rig.RunPrompt("run async cap batch"));
  CHECK(rig.C().Snapshot().last_outcome == RunOutcome::kCompleted);
  // Turn settled without waiting for every queued fire-and-forget sleep.
  CHECK(completed.size() < kExpectedTotal);
  const auto* tool_rec = MustToolRec(rig.C().Snapshot(), "b_cap");
  CHECK(tool_rec->success);
  CHECK(tool_rec->content.find("cap_session_ok") != std::string::npos);

  REQUIRE(PumpUntil(
      rig.loop,
      [&] {
        const auto done = ReadCapStateField(state_path, "done_count");
        return done == std::optional<std::uint64_t>{kExpectedTotal} &&
               completed.size() == kExpectedTotal;
      },
      20s));

  CHECK(started.size() == kExpectedTotal);
  CHECK(completed.size() == kExpectedTotal);
  CHECK(active_from_patches == 0U);
  CHECK(max_active_from_patches <= 8U);
  CHECK(max_active_from_patches >= 2U);

  std::set<std::string> started_ids;
  std::set<std::string> completed_ids;
  for (const auto& s : started) started_ids.insert(s.hook_run_id);
  for (const auto& c : completed) {
    completed_ids.insert(c.hook_run_id);
    CHECK(c.status == "completed");
  }
  CHECK(started_ids == completed_ids);
  CHECK(started_ids.size() == kExpectedTotal);

  const auto max_seen = ReadCapStateField(state_path, "max_seen");
  REQUIRE(max_seen.has_value());
  CHECK(*max_seen <= 8U);
  CHECK(*max_seen >= 2U);
  CHECK(ReadCapStateField(state_path, "cur") ==
        std::optional<std::uint64_t>{0U});
  CHECK(ReadCapStateField(state_path, "started") ==
        std::optional<std::uint64_t>{kExpectedTotal});
  VerifyPatchesMatchSnapshot(rec, rig.C().Snapshot());

  rig.coord.reset();
  PumpUntilChildrenReaped(rig.loop);
}
