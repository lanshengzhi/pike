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
  std::string out = "{\"hooks\":{\"stop\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(entries[i]);
  }
  out.append("]}");
  if (!top_fields.empty()) {
    return "{" + std::string{top_fields} + "," + out.substr(1);
  }
  return out + "}";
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
