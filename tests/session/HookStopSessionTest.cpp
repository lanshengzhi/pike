#include "MockProviderEnvironment.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/HookRunner.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hook_stop_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::MessageRole;
using pike::ai::MockScript;
using pike::ai::ModelRuntime;
using pike::session::AssistantTurnRecord;
using pike::session::RunFinished;
using pike::session::RunOutcome;
using pike::session::RuntimeContextDeltaRecord;
using pike::session::SessionCoordinator;
using pike::session::SessionGenesisRecord;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::session::UserPromptRecord;
using pike::tools::ExecutionPolicy;
using pike::tools::HookCompleted;
using pike::tools::HookStarted;
using pike::tools::ToolPipeline;

bool StopPathExists(const std::string& path) {
  std::error_code ec;
  return std::filesystem::exists(std::filesystem::path{path}, ec);
}

std::string WriteStopScript(const std::string& dir, std::string_view name,
                            std::string_view body, bool python = false) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = python ? "#!/usr/bin/env python3\n" : "#!/bin/sh\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

std::string StopHookJson(std::string_view name, const std::string& script,
                         std::string_view extra_fields = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (!name.empty()) w.Field("name", std::string{name});
  w.BeginArray("command");
  w.Elem(script);
  w.EndArray();
  if (!extra_fields.empty()) {
    const auto doc = pike::json::ParseDoc(extra_fields);
    REQUIRE(doc.has_value());
    if (doc.has_value() && doc->Root().IsObject()) {
      auto it = doc->Root().ObjectIter();
      while (it.Next()) {
        w.RawField(it.Key(), it.Value().AsRawJson());
      }
    }
  }
  w.EndObject();
  return w.Finish();
}

std::string StopHooksFileBody(const std::vector<std::string>& entries,
                              std::string_view top_fields = {}) {
  std::string out = "{" + std::string{top_fields};
  if (!top_fields.empty()) out.append(",");
  out.append("\"hooks\":{\"stop\":[");
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(entries[i]);
  }
  out.append("]}}");
  return out;
}

std::vector<std::string> StopReadLines(const std::string& path) {
  std::vector<std::string> lines;
  std::string cur;
  const std::string body = ReadFileOrEmpty(path);
  for (const char ch : body) {
    if (ch == '\n') {
      if (!cur.empty()) lines.push_back(cur);
      cur.clear();
    } else if (ch != '\r') {
      cur.push_back(ch);
    }
  }
  if (!cur.empty()) lines.push_back(cur);
  return lines;
}

struct StopRig {
  TempDir root{};
  std::string ws;
  std::string cdir;
  ScopedEnv state_env;
  ScopedEnv home_env;
  ScopedEnv cfg_env;
  ScopedEnv depth_env;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  StopRig()
      : ws(root.Path() + "/ws"),
        cdir(root.Path() + "/cfg"),
        state_env("PIKE_STATE_DIR", root.Path() + "/state"),
        home_env("HOME", root.Path() + "/home"),
        cfg_env("PIKE_CONFIG_DIR", cdir),
        depth_env("PIKE_HOOK_DEPTH", std::nullopt) {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  StopRig(const StopRig&) = delete;
  StopRig& operator=(const StopRig&) = delete;

  [[nodiscard]] std::string HooksPath() const {
    return root.Path() + "/hooks.json";
  }

  void WriteHooks(const std::vector<std::string>& entries,
                  std::string_view top_fields = {}) {
    WriteFile(HooksPath(), StopHooksFileBody(entries, top_fields));
  }

  void Open(MockScript script, bool trust_project = true,
            ExecutionPolicy policy = ExecutionPolicy::FullAccess(),
            const std::function<void(SessionCoordinator::Config&)>&
                cfg_mutator = {}) {
    auto rt = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));
    ModelRuntime& rt_ref = *rt;
    OpenWithRuntime(rt_ref, trust_project, std::move(policy), cfg_mutator);
    models = std::move(rt);
  }

  void OpenWithRuntime(ModelRuntime& rt, bool trust_project = true,
                       ExecutionPolicy policy = ExecutionPolicy::FullAccess(),
                       const std::function<void(SessionCoordinator::Config&)>&
                           cfg_mutator = {}) {
    if (!StopPathExists(HooksPath())) WriteFile(HooksPath(), "{\"hooks\":{}}");
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pc.artifacts_dir = root.Path() + "/artifacts";
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));

    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = std::move(policy);
    cfg.allow_interactions = true;
    cfg.hooks_config_path = HooksPath();
    pike::config::ResourceLoaderOptions ro{};
    ro.cwd = ws;
    ro.config_dir = cdir;
    ro.project_trust_override = trust_project;
    cfg.resources = ro;
    if (cfg_mutator) cfg_mutator(cfg);

    auto spec = SessionOpenSpec::InMemory("stop-inmem");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, rt, *pipe, std::move(cfg),
                                           std::move(spec));
    INFO((opened.has_value() ? std::string{"ok"} : opened.error().Format()));
    REQUIRE(opened.has_value());
    if (opened.has_value()) coord = std::move(*opened);
  }

  [[nodiscard]] SessionCoordinator& C() {
    if (coord == nullptr) std::abort();
    return *coord;
  }
};

std::size_t CountPromptRecords(const pike::session::ReadModelBase& snap) {
  std::size_t count = 0;
  for (const auto& entry : snap.records) {
    if (entry.record &&
        std::holds_alternative<UserPromptRecord>(*entry.record)) {
      ++count;
    }
  }
  return count;
}

std::vector<SessionGenesisRecord> StopGenesisRecords(
    const pike::session::ReadModelBase& snap) {
  std::vector<SessionGenesisRecord> out;
  for (const auto& entry : snap.records) {
    if (entry.record &&
        std::holds_alternative<SessionGenesisRecord>(*entry.record)) {
      out.push_back(std::get<SessionGenesisRecord>(*entry.record));
    }
  }
  return out;
}

std::vector<const pike::session::ReadRecord*> StopDeltaRecords(
    const pike::session::ReadModelBase& snap) {
  std::vector<const pike::session::ReadRecord*> out;
  for (const auto& entry : snap.records) {
    if (entry.record &&
        std::holds_alternative<RuntimeContextDeltaRecord>(*entry.record)) {
      const auto& d = std::get<RuntimeContextDeltaRecord>(*entry.record);
      if (d.kind == "hook_context") out.push_back(&entry);
    }
  }
  return out;
}

std::string MessagesContainText(const pike::ai::InferenceRequest& req,
                                std::string_view needle) {
  for (const auto& m : req.messages) {
    if (m.content.find(needle) != std::string::npos) return m.content;
  }
  return {};
}

std::size_t CountRequestsWithText(
    const std::vector<pike::ai::InferenceRequest>& reqs,
    std::string_view needle) {
  std::size_t n = 0;
  for (const auto& r : reqs) {
    if (!MessagesContainText(r, needle).empty()) ++n;
  }
  return n;
}

// Builds a Python `stop` script that logs every stdin payload to
// `<stem>_in_<n>.json` and `<stem>.jsonl` (JSON lines log) and increments
// `<stem>.count`, then runs `body_py` (which has `o`, `n`, `raw` in scope).
std::string WriteCountingStopScript(const std::string& dir,
                                    std::string_view stem,
                                    std::string_view body_py) {
  const std::string stem_s{stem};
  std::string py =
      "import json, os, sys\n"
      "d = '" +
      dir +
      "'\n"
      "stem = '" +
      stem_s +
      "'\n"
      "raw = sys.stdin.read()\n"
      "o = json.loads(raw)\n"
      "cf = os.path.join(d, stem + '.count')\n"
      "n = int(open(cf).read()) if os.path.exists(cf) else 0\n"
      "n += 1\n"
      "open(cf, 'w').write(str(n))\n"
      "open(os.path.join(d, stem + '_in_%d.json' % n), 'w').write(raw)\n"
      "with open(os.path.join(d, stem + '.jsonl'), 'a') as f:\n"
      "    f.write(json.dumps(o) + '\\n')\n";
  py.append(body_py);
  return WriteStopScript(dir, stem_s + ".py", py, /*python=*/true);
}

std::vector<HookStarted> StopStartedPatches(
    const std::vector<pike::session::ReadModelPatch>& patches) {
  std::vector<HookStarted> out;
  for (const auto& p : patches) {
    if (const auto* s = std::get_if<HookStarted>(&p.payload)) {
      if (s->event == "stop") out.push_back(*s);
    }
  }
  return out;
}

std::vector<HookCompleted> StopCompletedPatches(
    const std::vector<pike::session::ReadModelPatch>& patches) {
  std::vector<HookCompleted> out;
  for (const auto& p : patches) {
    if (const auto* c = std::get_if<HookCompleted>(&p.payload)) {
      if (c->event == "stop") out.push_back(*c);
    }
  }
  return out;
}

}  // namespace hook_stop_test

TEST_CASE(
    "Hook stop: JSON deny blocks once, drives same-turn continuation, and "
    "settles") {
  using namespace hook_stop_test;

  StopRig rig;
  const std::string dir = rig.root.Path();
  const std::string body =
      "import json, os, sys\n"
      "d = '" +
      dir +
      "'\n"
      "raw = sys.stdin.read()\n"
      "o = json.loads(raw)\n"
      "cf = os.path.join(d, 'count.txt')\n"
      "n = int(open(cf).read()) if os.path.exists(cf) else 0\n"
      "n += 1\n"
      "open(cf, 'w').write(str(n))\n"
      "open(os.path.join(d, 'stop_in_%d.json' % n), 'w').write(raw)\n"
      "if not o['stop_hook_active']:\n"
      "    print(json.dumps({'decision': 'deny', 'reason': "
      "'tests failed: run ctest again'}))\n";
  const std::string script =
      WriteStopScript(dir, "stop-once.py", body, /*python=*/true);
  rig.WriteHooks({StopHookJson("stop-once", script)});
  rig.Open({.turns = {TextTurn("trying done"), TextTurn("fixed now")}});
  auto& coord = rig.C();
  StreamRecorder rec{coord};

  const auto res = PromptSync(rig.loop, coord, "please implement feature");
  CHECK(res.has_value());
  const auto& snap = coord.Snapshot();
  VerifyPatchesMatchSnapshot(rec, snap);

  // Exactly two model turns, then clean settle (no extra turn).
  const auto& reqs = rig.models->Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  CHECK(coord.turn_settled());
  CHECK(snap.status == pike::session::SessionStatus::kIdle);
  CHECK(snap.last_outcome == RunOutcome::kCompleted);

  // Both hook invocations carry same turn_id matching run and committed
  // records.
  const std::string in1 = ReadFileOrEmpty(dir + "/stop_in_1.json");
  const std::string in2 = ReadFileOrEmpty(dir + "/stop_in_2.json");
  CHECK(!in1.empty());
  CHECK(!in2.empty());
  CHECK_FALSE(StopPathExists(dir + "/stop_in_3.json"));
  const auto doc1 = pike::json::ParseDoc(in1);
  const auto doc2 = pike::json::ParseDoc(in2);
  REQUIRE(doc1.has_value());
  REQUIRE(doc2.has_value());
  const auto root1 = doc1->Root();
  const auto root2 = doc2->Root();
  CHECK(root1.GetString("event") == std::optional<std::string_view>{"stop"});
  CHECK(root1.GetBool("stop_hook_active") == std::optional<bool>{false});
  CHECK(root2.GetBool("stop_hook_active") == std::optional<bool>{true});
  const auto msg1 = root1.GetString("last_assistant_message");
  REQUIRE(msg1.has_value());
  CHECK(msg1->find("trying done") != std::string_view::npos);
  CHECK(root1.GetString("turn_id") == root2.GetString("turn_id"));

  // Continuation context appears in second model request inside reminder,
  // original request message prefix unchanged (KV-cache monotonic).
  CHECK(!MessagesContainText(reqs[1], "tests failed: run ctest again").empty());
  const auto reminder =
      MessagesContainText(reqs[1], "tests failed: run ctest again");
  CHECK(reminder.find("<system_reminder>") != std::string::npos);
  REQUIRE(reqs[1].messages.size() >= reqs[0].messages.size());
  for (std::size_t i = 0; i < reqs[0].messages.size(); ++i) {
    CHECK(reqs[1].messages[i].role == reqs[0].messages[i].role);
    CHECK(reqs[1].messages[i].content == reqs[0].messages[i].content);
  }

  // Committed records: trailing hook_context delta with same turn_id on
  // HistoryEntry/ReadRecord, one UserPromptRecord, frozen Session Genesis.
  const auto deltas = StopDeltaRecords(snap);
  REQUIRE(deltas.size() == 1U);
  if (deltas[0] == nullptr || !deltas[0]->record) return;
  const auto& d = std::get<RuntimeContextDeltaRecord>(*(*deltas[0]).record);
  CHECK(d.content.find("tests failed: run ctest again") != std::string::npos);
  if (!(*deltas[0]).turn_id.has_value() ||
      !root1.GetString("turn_id").has_value()) {
    return;
  }
  CHECK(*(*deltas[0]).turn_id == *root1.GetString("turn_id"));
  CHECK(CountPromptRecords(snap) == 1U);
  CHECK(StopGenesisRecords(snap).size() == 1U);
  CHECK(LastAssistantText(snap) == "fixed now");
}

TEST_CASE(
    "Hook stop: exit 2 stderr blocks and projects HookStarted/HookCompleted") {
  using namespace hook_stop_test;

  StopRig rig;
  const std::string dir = rig.root.Path();
  const std::string script =
      WriteCountingStopScript(dir, "exit2",
                              "if not o['stop_hook_active']:\n"
                              "    sys.stderr.write('lint error: fix me\\n')\n"
                              "    sys.exit(2)\n");
  rig.WriteHooks({StopHookJson("lint-gate", script,
                               R"({"matcher":"*","timeout_ms":15000})")});
  rig.Open({.turns = {TextTurn("code written"), TextTurn("lint fixed")}});
  auto& coord = rig.C();
  StreamRecorder rec{coord};

  CHECK(PromptSync(rig.loop, coord, "write code").has_value());
  const auto& snap = coord.Snapshot();
  const auto& patches = VerifyPatchesMatchSnapshot(rec, snap);

  CHECK(rig.models->Inference().RecordedRequests().size() == 2U);
  CHECK(snap.last_outcome == RunOutcome::kCompleted);
  const auto deltas = StopDeltaRecords(snap);
  REQUIRE(deltas.size() == 1U);
  if (deltas[0] == nullptr || !deltas[0]->record) return;
  CHECK(std::get<RuntimeContextDeltaRecord>(*(*deltas[0]).record)
            .content.find("lint error: fix me") != std::string::npos);

  const auto started = StopStartedPatches(patches);
  const auto completed = StopCompletedPatches(patches);
  REQUIRE(started.size() == 2U);
  REQUIRE(completed.size() == 2U);
  for (std::size_t i = 0; i < 2U; ++i) {
    CHECK(started[i].event == "stop");
    CHECK(started[i].status == "running");
    CHECK(started[i].hook_run_id == completed[i].hook_run_id);
    CHECK(completed[i].event == "stop");
  }
  CHECK(completed[0].status == "blocked");
  CHECK(completed[1].status == "completed");
  CHECK(StopGenesisRecords(snap).size() == 1U);
}

TEST_CASE("Hook stop: on_error deny blocks and default warn fails open") {
  using namespace hook_stop_test;

  SUBCASE("hook_error with opt-in on_error deny blocks with error reason") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string script =
        WriteCountingStopScript(dir, "errdeny",
                                "if n == 1:\n"
                                "    sys.stderr.write('boom failure')\n"
                                "    sys.exit(1)\n");
    rig.WriteHooks(
        {StopHookJson("strict-gate", script, R"({"on_error":"deny"})")});
    rig.Open({.turns = {TextTurn("first answer"), TextTurn("recovered")}});
    auto& coord = rig.C();
    StreamRecorder rec{coord};

    CHECK(PromptSync(rig.loop, coord, "run strict").has_value());
    CHECK(rig.models->Inference().RecordedRequests().size() == 2U);
    const auto& snap = coord.Snapshot();
    CHECK(snap.last_outcome == RunOutcome::kCompleted);
    const auto deltas = StopDeltaRecords(snap);
    REQUIRE(deltas.size() == 1U);
    if (deltas[0] != nullptr && deltas[0]->record) {
      CHECK(std::get<RuntimeContextDeltaRecord>(*(*deltas[0]).record)
                .content.find("boom failure") != std::string::npos);
    }
    const auto completed =
        StopCompletedPatches(VerifyPatchesMatchSnapshot(rec, snap));
    REQUIRE(completed.size() == 2U);
    CHECK(completed[0].status == "failed");
    CHECK(completed[1].status == "completed");
  }

  SUBCASE("default on_error warn emits HookCompleted warning and settles") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string script =
        WriteCountingStopScript(dir, "errwarn",
                                "sys.stderr.write('warn failure detail')\n"
                                "sys.exit(1)\n");
    rig.WriteHooks({StopHookJson("warn-gate", script)});
    rig.Open({.turns = {TextTurn("clean answer")}});
    auto& coord = rig.C();
    StreamRecorder rec{coord};

    CHECK(PromptSync(rig.loop, coord, "run warn").has_value());
    CHECK(rig.models->Inference().RecordedRequests().size() == 1U);
    const auto& snap = coord.Snapshot();
    VerifyPatchesMatchSnapshot(rec, snap);
    CHECK(snap.last_outcome == RunOutcome::kCompleted);
    CHECK(StopDeltaRecords(snap).empty());
    CHECK(ReadFileOrEmpty(dir + "/errwarn.count") == "1");

    const auto completed = StopCompletedPatches(rec.Captured().patches);
    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].status == "failed");
    bool saw_warning = false;
    for (const auto& e : completed[0].entries) {
      if (e.kind == "warning" &&
          e.text.find("warn failure detail") != std::string::npos) {
        saw_warning = true;
      }
    }
    CHECK(saw_warning);
  }
}

TEST_CASE(
    "Hook stop: sequential blocking reasons and additional_context concatenate "
    "in user-then-project order") {
  using namespace hook_stop_test;

  StopRig rig;
  const std::string dir = rig.root.Path();
  const std::string s_pass = WriteStopScript(
      dir, "mid-pass.py",
      "import json, sys\n"
      "sys.stdin.read()\n"
      "print(json.dumps({'decision': 'pass', 'reason': 'IGNORED_PASS_REASON', "
      "'additional_context': 'IGNORED_PASS_CTX'}))\n",
      /*python=*/true);
  const std::string s_user = WriteStopScript(
      dir, "user-deny.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "if not o['stop_hook_active']:\n"
      "    print(json.dumps({'decision': 'deny', 'reason': 'R1_USER', "
      "'additional_context': 'C1_USER'}))\n",
      /*python=*/true);
  const std::string s_proj = WriteStopScript(
      dir, "proj-deny.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "if not o['stop_hook_active']:\n"
      "    print(json.dumps({'decision': 'deny', 'reason': 'R2_PROJ', "
      "'additional_context': 'C2_PROJ'}))\n",
      /*python=*/true);

  WriteFileWithParents(rig.cdir + "/hooks.json",
                       StopHooksFileBody({StopHookJson("u-deny", s_user),
                                          StopHookJson("u-pass", s_pass)}));
  WriteFileWithParents(rig.ws + "/.pike/hooks.json",
                       StopHooksFileBody({StopHookJson("p-deny", s_proj)}));

  rig.Open(
      {.turns = {TextTurn("attempt one"), TextTurn("all checks pass")}},
      /*trust_project=*/true, ExecutionPolicy::FullAccess(),
      [](SessionCoordinator::Config& cfg) { cfg.hooks_config_path.clear(); });
  auto& coord = rig.C();
  StreamRecorder rec{coord};

  CHECK(PromptSync(rig.loop, coord, "run pipeline").has_value());
  const auto& snap = coord.Snapshot();
  const auto& patches = VerifyPatchesMatchSnapshot(rec, snap);
  CHECK(rig.models->Inference().RecordedRequests().size() == 2U);

  const auto deltas = StopDeltaRecords(snap);
  REQUIRE(deltas.size() == 1U);
  if (deltas[0] == nullptr || !deltas[0]->record) return;
  const std::string content =
      std::get<RuntimeContextDeltaRecord>(*(*deltas[0]).record).content;
  const std::size_t r1 = content.find("R1_USER");
  const std::size_t c1 = content.find("C1_USER");
  const std::size_t r2 = content.find("R2_PROJ");
  const std::size_t c2 = content.find("C2_PROJ");
  REQUIRE(r1 != std::string::npos);
  REQUIRE(c1 != std::string::npos);
  REQUIRE(r2 != std::string::npos);
  REQUIRE(c2 != std::string::npos);
  CHECK(r1 < c1);
  CHECK(c1 < r2);
  CHECK(r2 < c2);
  CHECK(content.find("IGNORED_PASS") == std::string::npos);

  // Round 1: user-deny blocked, pass completed (did NOT short-circuit u-deny's
  // neighbors or stop scanning after deny), project-deny blocked after pass.
  // Round 2: all three pass -> completed. Total 6 HookCompleted patches.
  const auto completed = StopCompletedPatches(patches);
  REQUIRE(completed.size() == 6U);
  CHECK(completed[0].status == "blocked");
  CHECK(completed[1].status == "completed");
  CHECK(completed[2].status == "blocked");
  CHECK(completed[3].status == "completed");
  CHECK(completed[4].status == "completed");
  CHECK(completed[5].status == "completed");
}

TEST_CASE(
    "Hook stop: non-blocking decisions and non-matching matchers never "
    "block or inject") {
  using namespace hook_stop_test;

  SUBCASE(
      "allow and pass outcomes settle with one model turn and zero deltas") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string s1 =
        WriteStopScript(dir, "allow.py",
                        "import json, sys\nsys.stdin.read()\n"
                        "print(json.dumps({'decision':'allow','additional_"
                        "context':'NO_ALLOW_CTX'}))\n",
                        /*python=*/true);
    const std::string s2 = WriteStopScript(
        dir, "pass.py",
        "import json, sys\nsys.stdin.read()\n"
        "print(json.dumps({'decision':'pass','reason':'NO_PASS_R'}))\n",
        /*python=*/true);
    rig.WriteHooks({StopHookJson("a", s1), StopHookJson("b", s2)});
    rig.Open({.turns = {TextTurn("done first try")}});
    CHECK(PromptSync(rig.loop, rig.C(), "go").has_value());
    CHECK(rig.models->Inference().RecordedRequests().size() == 1U);
    CHECK(StopDeltaRecords(rig.C().Snapshot()).empty());
    CHECK(LastAssistantText(rig.C().Snapshot()) == "done first try");
  }

  SUBCASE("matcher that does not match empty subject skips all patches") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string marker = dir + "/should_not_exist";
    const std::string s1 = WriteStopScript(
        dir, "nomatch.sh", "cat >/dev/null\ntouch '" + marker + "'\n");
    rig.WriteHooks({StopHookJson("strict-match", s1, R"({"matcher":"bash"})")});
    rig.Open({.turns = {TextTurn("no hooks matched")}});
    StreamRecorder rec{rig.C()};
    CHECK(PromptSync(rig.loop, rig.C(), "go").has_value());
    const auto& snap = rig.C().Snapshot();
    const auto& patches = VerifyPatchesMatchSnapshot(rec, snap);
    CHECK(rig.models->Inference().RecordedRequests().size() == 1U);
    CHECK(StopStartedPatches(patches).empty());
    CHECK(StopCompletedPatches(patches).empty());
    CHECK(StopDeltaRecords(snap).empty());
    CHECK_FALSE(StopPathExists(marker));
  }
}

TEST_CASE("Hook stop: config defaults resolve timeout and max continuations") {
  using namespace hook_stop_test;

  StopRig rig;
  WriteFile(
      rig.root.Path() + "/defaults_hooks.json",
      R"({"hooks":{"stop":[{"command":["true"]}],"user_prompt_submit":[{"command":["true"],"on_error":"deny"}]}})");
  const auto loaded =
      pike::config::LoadHooksConfig(pike::config::LoadHooksConfigOptions{
          .cwd = rig.ws,
          .explicit_path = rig.root.Path() + "/defaults_hooks.json",
      });
  REQUIRE(loaded.has_value());
  if (!loaded.has_value()) return;
  CHECK(loaded->config.max_stop_continuations == 3U);
  REQUIRE(loaded->config.stop.size() == 1U);
  CHECK(loaded->config.stop[0].timeout_ms == 30000U);
  CHECK(loaded->config.stop[0].on_error ==
        pike::config::HookErrorPolicy::kWarn);
  CHECK(loaded->config.stop[0].additional_context_limit == 2500U);
}

namespace hook_stop_test {

bool HasStopCapWarning(
    const std::vector<pike::config::ResourceDiagnostic>& diags) {
  return std::ranges::any_of(diags, [](const auto& d) {
    return d.severity == pike::config::DiagnosticSeverity::kWarning &&
           d.scope == "stop_hooks" &&
           d.message.find("stop") != std::string::npos &&
           d.message.find("max_stop_continuations") != std::string::npos;
  });
}

}  // namespace hook_stop_test

TEST_CASE(
    "Hook stop: max_stop_continuations cap bounds loops and warns publicly") {
  using namespace hook_stop_test;

  SUBCASE("default cap 3 runs hook 3 times and model 4 times then warns") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string script = WriteCountingStopScript(
        dir, "always",
        "print(json.dumps({'decision': 'deny', 'reason': "
        "'keep going'}))\n");
    rig.WriteHooks({StopHookJson("always-deny", script)});
    MockScript script_turns;
    for (int i = 0; i < 6; ++i) {
      script_turns.turns.push_back(TextTurn("attempt " + std::to_string(i)));
    }
    rig.Open(std::move(script_turns));
    auto& coord = rig.C();
    StreamRecorder rec{coord};

    const auto res = PromptSync(rig.loop, coord, "start loop");
    CHECK(res.has_value());
    const auto& snap = coord.Snapshot();
    VerifyPatchesMatchSnapshot(rec, snap);

    CHECK(rig.models->Inference().RecordedRequests().size() == 4U);
    CHECK(ReadFileOrEmpty(dir + "/always.count") == "3");
    CHECK(snap.last_outcome == RunOutcome::kCompleted);
    CHECK(coord.turn_settled());
    CHECK(HasStopCapWarning(snap.resources.diagnostics));
    CHECK(StopDeltaRecords(snap).size() == 3U);

    const auto started = StopStartedPatches(rec.Captured().patches);
    CHECK(started.size() == 3U);
    bool saw_cap_reload = false;
    for (const auto& p : rec.Captured().patches) {
      if (const auto* rr =
              std::get_if<pike::session::ResourcesReloaded>(&p.payload)) {
        if (HasStopCapWarning(rr->resources.diagnostics)) saw_cap_reload = true;
      }
    }
    CHECK(saw_cap_reload);
  }

  SUBCASE("explicit max_stop_continuations 1 allows one continuation") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string script = WriteCountingStopScript(
        dir, "cap1",
        "print(json.dumps({'decision': 'deny', 'reason': "
        "'again'}))\n");
    rig.WriteHooks({StopHookJson("cap1-hook", script)},
                   R"("max_stop_continuations":1)");
    rig.Open({.turns = {TextTurn("t0"), TextTurn("t1"), TextTurn("t2")}});
    CHECK(PromptSync(rig.loop, rig.C(), "go").has_value());
    CHECK(rig.models->Inference().RecordedRequests().size() == 2U);
    CHECK(ReadFileOrEmpty(dir + "/cap1.count") == "1");
    CHECK(HasStopCapWarning(rig.C().Snapshot().resources.diagnostics));
  }

  SUBCASE("max_stop_continuations 0 is unlimited and exceeds default cap") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string script =
        WriteCountingStopScript(dir, "unlim",
                                "if n <= 5:\n"
                                "    print(json.dumps({'decision': 'deny', "
                                "'reason': 'round %d' % n}))\n");
    rig.WriteHooks({StopHookJson("unlim-hook", script)},
                   R"("max_stop_continuations":0)");
    MockScript turns;
    for (int i = 0; i < 7; ++i) {
      turns.turns.push_back(TextTurn("unlim reply " + std::to_string(i)));
    }
    rig.Open(std::move(turns));
    CHECK(PromptSync(rig.loop, rig.C(), "go").has_value());
    CHECK(rig.models->Inference().RecordedRequests().size() == 6U);
    CHECK(ReadFileOrEmpty(dir + "/unlim.count") == "6");
    CHECK(rig.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK_FALSE(HasStopCapWarning(rig.C().Snapshot().resources.diagnostics));
  }
}

TEST_CASE(
    "Hook stop: Output Spill budgets large combined blocking reason and "
    "accompanying additional_context") {
  using namespace hook_stop_test;

  SUBCASE("30k-char stderr reason spills combined text to recovery file") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string script = WriteCountingStopScript(
        dir, "bigerr",
        "if n == 1:\n"
        "    sys.stderr.write('x' * 30000 + 'BIG_STOP_TAIL_42')\n"
        "    sys.exit(2)\n");
    rig.WriteHooks({StopHookJson("big-stderr", script)});
    rig.Open({.turns = {TextTurn("first try"), TextTurn("fixed big")}});
    CHECK(PromptSync(rig.loop, rig.C(), "go").has_value());

    const auto deltas = StopDeltaRecords(rig.C().Snapshot());
    REQUIRE(deltas.size() == 1U);
    if (deltas[0] == nullptr || !deltas[0]->record) return;
    const std::string content =
        std::get<RuntimeContextDeltaRecord>(*(*deltas[0]).record).content;
    CHECK(content.size() < 30000U);
    CHECK(content.find("<system_reminder>") == std::string::npos);
    const std::string key = "bytes omitted; full output in ";
    const std::size_t p0 = content.find(key);
    REQUIRE(p0 != std::string::npos);
    if (p0 == std::string::npos) return;
    const std::size_t p1 = content.find("] ...", p0);
    REQUIRE(p1 != std::string::npos);
    if (p1 == std::string::npos) return;
    const std::string spill_file =
        content.substr(p0 + key.size(), p1 - (p0 + key.size()));
    CHECK(StopPathExists(spill_file));
    const std::string spilled = ReadFileOrEmpty(spill_file);
    CHECK(spilled.size() > 30000U);
    CHECK(spilled.find(std::string(200, 'x')) != std::string::npos);
    CHECK(spilled.find("BIG_STOP_TAIL_42") != std::string::npos);

    // Model still saw preview + spill path inside reminder.
    const auto& reqs = rig.models->Inference().RecordedRequests();
    REQUIRE(reqs.size() == 2U);
    CHECK(!MessagesContainText(reqs[1], "full output in").empty());
  }

  SUBCASE("blocking hook additional_context respects its limit") {
    StopRig rig;
    const std::string dir = rig.root.Path();
    const std::string py = R"PY(
import json, sys
o = json.loads(sys.stdin.read())
if not o['stop_hook_active']:
    print(json.dumps({'decision': 'deny', 'reason': 'REASON_SHORT', 'additional_context': ('z' * 6000) + 'AC_TAIL_MARK'}))
)PY";
    const std::string script =
        WriteStopScript(dir, "ac-limit.py", py, /*python=*/true);
    rig.WriteHooks({StopHookJson("ac-limit", script,
                                 R"({"additional_context_limit":120})")});
    rig.Open({.turns = {TextTurn("first"), TextTurn("second")}});
    CHECK(PromptSync(rig.loop, rig.C(), "go").has_value());

    const auto deltas = StopDeltaRecords(rig.C().Snapshot());
    REQUIRE(deltas.size() == 1U);
    if (deltas[0] == nullptr || !deltas[0]->record) return;
    const std::string content =
        std::get<RuntimeContextDeltaRecord>(*(*deltas[0]).record).content;
    CHECK(content.size() < 2000U);
    CHECK(content.find("REASON_SHORT") != std::string::npos);
    CHECK(content.find("full output in ") != std::string::npos);
  }
}
