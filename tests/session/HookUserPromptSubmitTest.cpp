#include "HookTestHelpers.hpp"
#include "MockProviderEnvironment.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/ResourceLoader.hpp"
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
#ifdef __linux__
#include <sys/syscall.h>
#endif
#if defined(__linux__) && __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#endif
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

namespace hook_ups_test {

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

std::string UpsHookJson(std::string_view name, const std::string& script,
                        std::string_view extra_fields = {}) {
  return pike::test::BuildHookJsonConfig(name, script, {}, extra_fields);
}

std::string UpsHooksFileBody(const std::vector<std::string>& entries) {
  return pike::test::HookConfigFileBody(entries, "user_prompt_submit");
}

std::vector<std::string> UpsReadLines(const std::string& path) {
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

std::size_t CountUpsPromptRecords(const pike::session::ReadModelBase& snap) {
  std::size_t count = 0;
  for (const auto& entry : snap.records) {
    if (entry.record &&
        std::holds_alternative<UserPromptRecord>(*entry.record)) {
      ++count;
    }
  }
  return count;
}

std::vector<SessionGenesisRecord> UpsGenesisRecords(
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

struct UpsRig {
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

  UpsRig()
      : ws(root.Path() + "/ws"),
        cdir(root.Path() + "/cfg"),
        state_env("PIKE_STATE_DIR", root.Path() + "/state"),
        home_env("HOME", root.Path() + "/home"),
        cfg_env("PIKE_CONFIG_DIR", cdir),
        depth_env("PIKE_HOOK_DEPTH", std::nullopt) {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  UpsRig(const UpsRig&) = delete;
  UpsRig& operator=(const UpsRig&) = delete;

  void WriteUserHooks(const std::vector<std::string>& defs) {
    WriteFileWithParents(cdir + "/hooks.json", UpsHooksFileBody(defs));
  }

  void WriteProjectHooks(const std::vector<std::string>& defs) {
    WriteFileWithParents(ws + "/.pike/hooks.json", UpsHooksFileBody(defs));
  }

  void Open(MockScript script, bool trust_project = true, bool durable = false,
            ExecutionPolicy policy = ExecutionPolicy::FullAccess(),
            const std::function<void(SessionCoordinator::Config&)>&
                cfg_mutator = {}) {
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pc.artifacts_dir = root.Path() + "/artifacts";
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));
    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));

    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = std::move(policy);
    cfg.allow_interactions = true;
    pike::config::ResourceLoaderOptions ro{};
    ro.cwd = ws;
    ro.config_dir = cdir;
    ro.project_trust_override = trust_project;
    cfg.resources = ro;
    if (cfg_mutator) cfg_mutator(cfg);

    auto spec =
        durable ? SessionOpenSpec::New("ups-durable", root.Path() + "/sessions")
                : SessionOpenSpec::InMemory("ups-inmem");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (opened.has_value()) coord = std::move(*opened);
  }

  [[nodiscard]] SessionCoordinator& C() {
    if (coord == nullptr) FAIL("session not opened");
    return *coord;
  }
};

std::optional<std::string_view> OptStr(const pike::json::View& v,
                                       std::string_view key) {
  return v.GetString(key);
}

}  // namespace hook_ups_test

TEST_CASE(
    "Hook user_prompt_submit: normal allow appends adjacent hook_context "
    "delta") {
  using namespace hook_ups_test;

  UpsRig rig;
  const std::string s1 = pike::test::WriteHookTestScript(
      rig.root.Path(), "h1.sh",
      "cat > '" + rig.root.Path() +
          "/stdin1.json'\n"
          "printf '%s\\n' "
          "'{\"additional_context\":\"CTX_ALPHA\",\"system_"
          "message\":\"user only note\"}'\n");
  const std::string s2 = pike::test::WriteHookTestScript(
      rig.root.Path(), "h2.sh",
      "cat > '" + rig.root.Path() +
          "/stdin2.json'\n"
          "printf '%s\\n' '{\"additional_context\":\"CTX_BETA\"}'\n");
  rig.WriteUserHooks({UpsHookJson("h-one", s1), UpsHookJson("h-two", s2)});
  rig.Open({.turns = {TextTurn("assistant reply")}});
  auto& coord = rig.C();
  StreamRecorder rec{coord};

  const auto res = PromptSync(rig.loop, coord, "raw operator prompt");
  CHECK(res.has_value());
  const auto& snap = coord.Snapshot();
  VerifyPatchesMatchSnapshot(rec, snap);

  // stdin payloads for both hooks are identical and carry common + event
  // fields.
  std::vector<std::string> turn_ids;
  for (const auto& p : rec.Captured().patches) {
    if (const auto* rf = std::get_if<RunFinished>(&p.payload)) {
      turn_ids.push_back(rf->turn_id);
    }
  }
  CHECK(turn_ids.size() == 1U);
  if (turn_ids.empty()) return;
  const std::string run_turn_id = turn_ids.front();
  REQUIRE_FALSE(run_turn_id.empty());

  for (const std::string& name :
       {std::string{"stdin1.json"}, std::string{"stdin2.json"}}) {
    const std::string file_path = rig.root.Path() + "/" + name;
    CHECK(pike::test::HookFileExists(file_path));
    if (!pike::test::HookFileExists(file_path)) continue;
    const auto doc = pike::json::ParseDoc(ReadFileOrEmpty(file_path));
    CHECK(doc.has_value());
    if (!doc.has_value()) continue;
    const auto root = doc->Root();
    CHECK(OptStr(root, "event") ==
          std::optional<std::string_view>{"user_prompt_submit"});
    CHECK(OptStr(root, "session_id") ==
          std::optional<std::string_view>{snap.session_id});
    CHECK(OptStr(root, "turn_id") ==
          std::optional<std::string_view>{run_turn_id});
    CHECK(OptStr(root, "cwd") == std::optional<std::string_view>{rig.ws});
    CHECK(root.Find("session_locator").IsNull());
    CHECK(OptStr(root, "model") ==
          std::optional<std::string_view>{"mock-model"});
    CHECK(OptStr(root, "execution_policy") ==
          std::optional<std::string_view>{"full_access"});
    CHECK(OptStr(root, "prompt") ==
          std::optional<std::string_view>{"raw operator prompt"});
    CHECK(OptStr(root, "delivery") ==
          std::optional<std::string_view>{"normal"});
    const auto skills = root.Find("invoked_skills");
    CHECK(skills.IsArray());
    CHECK(skills.Size() == 0U);
    CHECK(!root.Contains("template_name"));
    CHECK(!root.Contains("tool_call_id"));
    CHECK(!root.Contains("route"));
  }

  // Adjacent committed records: UserPromptRecord immediately followed by
  // RuntimeContextDeltaRecord(kind="hook_context").
  const auto& records = snap.records;
  std::size_t prompt_idx = records.size();
  for (std::size_t i = 0; i < records.size(); ++i) {
    if (!records[i].record) continue;
    if (const auto* u =
            std::get_if<UserPromptRecord>(records[i].record.get())) {
      if (u->text == "raw operator prompt") prompt_idx = i;
    }
  }
  CHECK(prompt_idx + 1U < records.size());
  if (prompt_idx + 1U >= records.size()) return;
  const auto& u_entry = records[prompt_idx];
  const auto& d_entry = records[prompt_idx + 1U];
  const auto& u_rec = std::get<UserPromptRecord>(*u_entry.record);
  CHECK(u_rec.text == "raw operator prompt");
  CHECK(u_rec.expanded_text.empty());
  CHECK(d_entry.record != nullptr);
  if (d_entry.record == nullptr) return;
  const auto* delta =
      std::get_if<RuntimeContextDeltaRecord>(d_entry.record.get());
  CHECK(delta != nullptr);
  if (delta == nullptr) return;
  CHECK(delta->kind == "hook_context");
  CHECK(delta->content ==
        "<hook_context>\nCTX_ALPHA\n\nCTX_BETA\n</hook_context>");
  CHECK(delta->content.find("user only note") == std::string::npos);
  CHECK_FALSE(delta->tool_selection.has_value());
  CHECK(u_entry.turn_id.has_value());
  CHECK(*u_entry.turn_id == run_turn_id);
  CHECK(d_entry.turn_id == u_entry.turn_id);

  // Session Genesis frozen and unchanged by hook context.
  const auto gens = UpsGenesisRecords(snap);
  CHECK(gens.size() == 1U);
  if (gens.empty()) return;
  const std::string frozen_sys = pike::test::RenderGenesis(gens[0]);
  CHECK(frozen_sys.find("CTX_ALPHA") == std::string::npos);
  CHECK(frozen_sys.find("hook_context") == std::string::npos);

  // Model request sees original prompt and then trailing <system_reminder>.
  const auto& reqs = rig.models->Inference().RecordedRequests();
  CHECK(reqs.size() == 1U);
  if (reqs.empty()) return;
  const auto& msgs = reqs[0].messages;
  if (msgs.size() < 2U) {
    CHECK(msgs.size() >= 2U);
    return;
  }
  const auto& last = msgs[msgs.size() - 1U];
  const auto& prev = msgs[msgs.size() - 2U];
  CHECK(prev.role == MessageRole::kUser);
  CHECK(prev.content == "raw operator prompt");
  CHECK(last.role == MessageRole::kUser);
  CHECK(last.content ==
        "<system_reminder>\n" + delta->content + "\n</system_reminder>");
  CHECK(reqs[0].system.find("CTX_ALPHA") == std::string::npos);
  for (const auto& m : msgs) {
    CHECK(m.content.find("user only note") == std::string::npos);
  }

  // HookStarted/HookCompleted patches pair up in order with expected fields.
  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  for (const auto& p : rec.Captured().patches) {
    if (const auto* hs = std::get_if<HookStarted>(&p.payload)) {
      started.push_back(*hs);
    } else if (const auto* hc = std::get_if<HookCompleted>(&p.payload)) {
      completed.push_back(*hc);
    }
  }
  CHECK(started.size() == 2U);
  CHECK(completed.size() == 2U);
  if (started.size() < 2U || completed.size() < 2U) return;
  CHECK(started[0].name == "h-one");
  CHECK(started[1].name == "h-two");
  for (std::size_t i = 0; i < 2U; ++i) {
    CHECK(started[i].event == "user_prompt_submit");
    CHECK(started[i].status == "running");
    CHECK(started[i].tool_call_id.empty());
    CHECK(completed[i].hook_run_id == started[i].hook_run_id);
    CHECK(completed[i].event == "user_prompt_submit");
    CHECK(completed[i].tool_call_id.empty());
    CHECK(completed[i].status == "completed");
  }
  bool saw_sys_entry = false;
  bool saw_ctx_a = false;
  for (const auto& e : completed[0].entries) {
    if (e.kind == "system_message" && e.text == "user only note")
      saw_sys_entry = true;
    if (e.kind == "context" && e.text == "CTX_ALPHA") saw_ctx_a = true;
  }
  CHECK(saw_sys_entry);
  CHECK(saw_ctx_a);
}

TEST_CASE(
    "Hook user_prompt_submit: initial denial drops prompt and sets "
    "prompt_dropped") {
  using namespace hook_ups_test;

  SUBCASE(
      "JSON deny sets kPermissionDenied, prompt_dropped, and clean next turn") {
    UpsRig rig;
    const std::string py = R"PY(
import json, sys
obj = json.loads(sys.stdin.read())
with open('LOG_PATH', 'a') as f:
    f.write(obj['prompt'] + "\n")
if 'block-me' in obj['prompt']:
    print(json.dumps({
        'decision': 'deny',
        'reason': 'policy says no',
        'additional_context': 'SHOULD_NOT_APPEAR',
    }))
)PY";
    std::string body = py;
    const std::string log_path = rig.root.Path() + "/calls.log";
    body.replace(body.find("LOG_PATH"), std::string("LOG_PATH").size(),
                 log_path);
    const std::string script =
        pike::test::WriteHookTestScript(rig.root.Path(), "guard.py", body,
                                        /*python=*/true);
    rig.WriteUserHooks({UpsHookJson("json-deny", script)});
    rig.Open({.turns = {TextTurn("SHOULD_NOT_RUN"), TextTurn("clean reply")}});
    auto& coord = rig.C();
    StreamRecorder rec{coord};
    std::vector<RunFinished> fins;
    auto sub = OnPatch<RunFinished>(
        coord, [&](const auto& rf) { fins.push_back(rf); });

    const auto r1 = PromptSync(rig.loop, coord, "block-me please");
    CHECK_FALSE(r1.has_value());
    if (r1.has_value()) return;
    CHECK(r1.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(r1.error().message.find("policy says no") != std::string::npos);
    CHECK(r1.error().Format().find("policy says no") != std::string::npos);
    CHECK(fins.size() == 1U);
    if (fins.size() != 1U) return;
    CHECK(fins[0].outcome == RunOutcome::kError);
    CHECK(fins[0].prompt_dropped);
    CHECK(fins[0].error_code == "PermissionDenied");
    CHECK(fins[0].error_message.find("policy says no") != std::string::npos);
    CHECK_FALSE(fins[0].turn_id.empty());

    const auto& snap1 = coord.Snapshot();
    CHECK(snap1.last_prompt_dropped);
    CHECK(snap1.last_outcome == RunOutcome::kError);
    CHECK(snap1.last_error_code == "PermissionDenied");
    CHECK(snap1.last_error_message.find("policy says no") != std::string::npos);
    CHECK(snap1.records.empty());
    CHECK(snap1.status == pike::session::SessionStatus::kIdle);
    CHECK(coord.turn_settled());
    CHECK_FALSE(coord.HasActiveWork());
    CHECK(coord.HasTurnOnActiveBranch(fins[0].turn_id).value_or(true) == false);
    CHECK(coord.LastRunError().has_value());
    if (!coord.LastRunError().has_value()) return;
    CHECK(coord.LastRunError()->code == pike::ErrorCode::kPermissionDenied);
    CHECK(rig.models->Inference().RecordedRequests().empty());
    CHECK(VerifyPatchesMatchSnapshot(rec, snap1).size() >= 2U);

    std::vector<HookCompleted> completed;
    for (const auto& p : rec.Captured().patches) {
      if (const auto* hc = std::get_if<HookCompleted>(&p.payload)) {
        completed.push_back(*hc);
      }
    }
    CHECK(completed.size() == 1U);
    if (completed.empty()) return;
    CHECK(completed[0].status == "blocked");
    CHECK(completed[0].event == "user_prompt_submit");
    CHECK(completed[0].tool_call_id.empty());
    bool saw_reason_entry = false;
    for (const auto& e : completed[0].entries) {
      if (e.kind == "feedback" && e.text == "policy says no") {
        saw_reason_entry = true;
      }
    }
    CHECK(saw_reason_entry);

    // A subsequent clean prompt works normally after the drop.
    const auto r2 = PromptSync(rig.loop, coord, "clean prompt");
    CHECK(r2.has_value());
    if (!r2.has_value()) return;
    sub.Reset();
    const auto& snap2 = coord.Snapshot();
    VerifyPatchesMatchSnapshot(rec, snap2);
    CHECK_FALSE(snap2.last_prompt_dropped);
    CHECK(snap2.last_outcome == RunOutcome::kCompleted);
    CHECK_FALSE(coord.LastRunError().has_value());
    CHECK(CountUpsPromptRecords(snap2) == 1U);
    CHECK(UpsGenesisRecords(snap2).size() == 1U);
    CHECK(FindRecord<UserPromptRecord>(snap2, [](const auto& u) {
            return u.text == "block-me please";
          }) == nullptr);
    CHECK(coord.HasTurnOnActiveBranch(fins[1].turn_id).value_or(false));
    CHECK_FALSE(coord.HasTurnOnActiveBranch(fins[0].turn_id).value_or(true));
    const auto& reqs = rig.models->Inference().RecordedRequests();
    CHECK(reqs.size() == 1U);
    if (reqs.empty()) return;
    bool found_clean = false;
    for (const auto& m : reqs[0].messages) {
      if (m.content == "clean prompt") found_clean = true;
      CHECK(m.content.find("block-me") == std::string::npos);
      CHECK(m.content.find("SHOULD_NOT_APPEAR") == std::string::npos);
    }
    CHECK(found_clean);
    CHECK(UpsReadLines(log_path) ==
          std::vector<std::string>{"block-me please", "clean prompt"});
  }

  SUBCASE("exit 2 with stderr blocks with trimmed stderr reason") {
    UpsRig rig;
    const std::string script = pike::test::WriteHookTestScript(
        rig.root.Path(), "ex2.sh",
        "cat >/dev/null\nprintf '  exit2 guard reason  \\n' >&2\nexit 2\n");
    rig.WriteUserHooks({UpsHookJson("ex2", script)});
    rig.Open({.turns = {TextTurn("SHOULD_NOT_RUN")}});
    auto& coord = rig.C();
    std::optional<RunFinished> fin;
    auto sub = OnPatch<RunFinished>(coord, [&](const auto& rf) { fin = rf; });

    const auto r = PromptSync(rig.loop, coord, "blocked by exit 2");
    CHECK_FALSE(r.has_value());
    if (r.has_value()) return;
    CHECK(r.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(r.error().message == "exit2 guard reason");
    CHECK(fin.has_value());
    if (!fin.has_value()) return;
    CHECK(fin->outcome == RunOutcome::kError);
    CHECK(fin->prompt_dropped);
    CHECK(fin->error_code == "PermissionDenied");
    CHECK(coord.Snapshot().last_prompt_dropped);
    CHECK(coord.Snapshot().records.empty());
    CHECK(rig.models->Inference().RecordedRequests().empty());
  }

  SUBCASE("durable session denial emits session_locator and persists nothing") {
    UpsRig rig;
    const std::string script = pike::test::WriteHookTestScript(
        rig.root.Path(), "capdeny.py",
        "import json, sys\n"
        "o = json.loads(sys.stdin.read())\n"
        "open('" +
            rig.root.Path() +
            "/stdin.json', 'w').write(json.dumps(o))\n"
            "print(json.dumps({'decision':'deny','reason':'no durable'}))\n",
        /*python=*/true);
    rig.WriteUserHooks({UpsHookJson("d-deny", script)});
    rig.Open({.turns = {TextTurn("SHOULD_NOT_RUN")}}, /*trust_project=*/true,
             /*durable=*/true);
    auto& coord = rig.C();
    const auto r = PromptSync(rig.loop, coord, "persist me not");
    CHECK_FALSE(r.has_value());
    if (r.has_value()) return;
    CHECK(r.error().code == pike::ErrorCode::kPermissionDenied);
    const auto& snap = coord.Snapshot();
    CHECK(snap.persisted);
    CHECK_FALSE(snap.session_locator.empty());
    CHECK(snap.records.empty());
    CHECK(pike::test::HookFileExists(rig.root.Path() + "/stdin.json"));
    if (!pike::test::HookFileExists(rig.root.Path() + "/stdin.json")) return;
    const auto doc =
        pike::json::ParseDoc(ReadFileOrEmpty(rig.root.Path() + "/stdin.json"));
    CHECK(doc.has_value());
    if (!doc.has_value()) return;
    CHECK(OptStr(doc->Root(), "session_locator") ==
          std::optional<std::string_view>{snap.session_locator});
  }
}

TEST_CASE(
    "Hook user_prompt_submit: on_error policies, short-circuit, order, and "
    "skips") {
  using namespace hook_ups_test;

  SUBCASE("on_error deny blocks on hook_error with error entry") {
    UpsRig rig;
    const std::string script = pike::test::WriteHookTestScript(
        rig.root.Path(), "exit7.sh", "echo 'boom detail' >&2\nexit 7\n");
    rig.WriteUserHooks(
        {UpsHookJson("strict-guard", script, R"({"on_error":"deny"})")});
    rig.Open({.turns = {TextTurn("SHOULD_NOT_RUN")}});
    auto& coord = rig.C();
    std::vector<HookCompleted> completed;
    auto hc_sub = OnPatch<HookCompleted>(
        coord, [&](const auto& hc) { completed.push_back(hc); });

    const auto r = PromptSync(rig.loop, coord, "bad hook input");
    CHECK_FALSE(r.has_value());
    if (r.has_value()) return;
    CHECK(r.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(r.error().message.find("strict-guard") != std::string::npos);
    CHECK(r.error().message.find("boom detail") != std::string::npos);
    CHECK(coord.Snapshot().last_prompt_dropped);
    CHECK(coord.Snapshot().records.empty());
    CHECK(rig.models->Inference().RecordedRequests().empty());
    CHECK(completed.size() == 1U);
    if (completed.empty()) return;
    CHECK(completed[0].status == "failed");
    bool saw_error = false;
    for (const auto& e : completed[0].entries) {
      if (e.kind == "error" &&
          e.text.find("strict-guard") != std::string::npos) {
        saw_error = true;
      }
    }
    CHECK(saw_error);
  }

  SUBCASE("default on_error warn allows on exit 1, bad JSON, blank exit 2") {
    UpsRig rig;
    const std::string e1 = pike::test::WriteHookTestScript(
        rig.root.Path(), "e1.sh", "cat >/dev/null\nexit 1\n");
    const std::string bad = pike::test::WriteHookTestScript(
        rig.root.Path(), "bad.sh", "cat >/dev/null\necho 'not json'\n");
    const std::string blank2 = pike::test::WriteHookTestScript(
        rig.root.Path(), "blank2.sh", "cat >/dev/null\nexit 2\n");
    rig.WriteUserHooks({UpsHookJson("warn-1", e1),
                        UpsHookJson("warn-json", bad),
                        UpsHookJson("warn-blank2", blank2)});
    rig.Open({.turns = {TextTurn("survived warnings")}});
    auto& coord = rig.C();
    std::vector<HookCompleted> completed;
    auto hc_sub = OnPatch<HookCompleted>(
        coord, [&](const auto& hc) { completed.push_back(hc); });

    CHECK(PromptSync(rig.loop, coord, "let me through").has_value());
    const auto& snap = coord.Snapshot();
    CHECK_FALSE(snap.last_prompt_dropped);
    CHECK(CountUpsPromptRecords(snap) == 1U);
    CHECK(LastAssistantText(snap) == "survived warnings");
    CHECK(completed.size() == 3U);
    if (completed.size() != 3U) return;
    for (const auto& hc : completed) {
      CHECK(hc.status == "failed");
      CHECK(hc.event == "user_prompt_submit");
      bool has_warn = false;
      for (const auto& e : hc.entries) {
        if (e.kind == "warning" && !e.text.empty()) has_warn = true;
      }
      CHECK(has_warn);
    }
    CHECK(FindRecord<RuntimeContextDeltaRecord>(snap, [](const auto& d) {
            return d.kind == "hook_context";
          }) == nullptr);
    CHECK(rig.models->Inference().RecordedRequests().size() == 1U);
  }

  SUBCASE("user hooks run before trusted project hooks in order") {
    UpsRig rig;
    const std::string order_log = rig.root.Path() + "/order.log";
    const std::string u1 = pike::test::WriteHookTestScript(
        rig.root.Path(), "u1.sh",
        "cat >/dev/null\necho user1 >> '" + order_log +
            "'\n"
            "echo '{\"additional_context\":\"U1\"}'\n");
    const std::string u2 = pike::test::WriteHookTestScript(
        rig.root.Path(), "u2.sh",
        "cat >/dev/null\necho user2 >> '" + order_log +
            "'\n"
            "echo '{\"additional_context\":\"U2\"}'\n");
    const std::string p1 = pike::test::WriteHookTestScript(
        rig.root.Path(), "p1.sh",
        "cat >/dev/null\necho proj1 >> '" + order_log +
            "'\n"
            "echo '{\"additional_context\":\"P1\"}'\n");
    rig.WriteUserHooks({UpsHookJson("u1", u1), UpsHookJson("u2", u2)});
    rig.WriteProjectHooks({UpsHookJson("p1", p1)});
    rig.Open({.turns = {TextTurn("ordered ok")}}, /*trust_project=*/true);
    auto& coord = rig.C();

    CHECK(PromptSync(rig.loop, coord, "ordered prompt").has_value());
    CHECK(UpsReadLines(order_log) ==
          std::vector<std::string>{"user1", "user2", "proj1"});
    const auto* d = FindRecord<RuntimeContextDeltaRecord>(
        coord.Snapshot(),
        [](const auto& r) { return r.kind == "hook_context"; });
    CHECK(d != nullptr);
    if (d == nullptr || !d->record) return;
    CHECK(std::get<RuntimeContextDeltaRecord>(*d->record).content ==
          "<hook_context>\nU1\n\nU2\n\nP1\n</hook_context>");
  }

  SUBCASE("any deny short-circuits later user and project hooks immediately") {
    UpsRig rig;
    const std::string order_log = rig.root.Path() + "/order.log";
    const std::string d1 = pike::test::WriteHookTestScript(
        rig.root.Path(), "d1.sh",
        "cat >/dev/null\necho first >> '" + order_log +
            "'\n"
            "echo '{\"decision\":\"deny\",\"reason\":\"first denial\"}'\n");
    const std::string d2 = pike::test::WriteHookTestScript(
        rig.root.Path(), "d2.sh",
        "cat >/dev/null\necho second >> '" + order_log +
            "'\n"
            "echo '{\"decision\":\"deny\",\"reason\":\"second denial\"}'\n");
    const std::string dp = pike::test::WriteHookTestScript(
        rig.root.Path(), "dp.sh",
        "cat >/dev/null\necho proj >> '" + order_log + "'\n");
    rig.WriteUserHooks({UpsHookJson("d1", d1), UpsHookJson("d2", d2)});
    rig.WriteProjectHooks({UpsHookJson("dp", dp)});
    rig.Open({.turns = {TextTurn("SHOULD_NOT_RUN")}}, /*trust_project=*/true);
    auto& coord = rig.C();
    std::vector<HookStarted> started;
    auto hs_sub = OnPatch<HookStarted>(
        coord, [&](const auto& hs) { started.push_back(hs); });

    const auto r = PromptSync(rig.loop, coord, "short circuit");
    CHECK_FALSE(r.has_value());
    if (r.has_value()) return;
    CHECK(r.error().message == "first denial");
    CHECK(coord.Snapshot().last_prompt_dropped);
    CHECK(UpsReadLines(order_log) == std::vector<std::string>{"first"});
    CHECK(started.size() == 1U);
    CHECK(started[0].name == "d1");
  }

  SUBCASE("matcher literal not matching empty subject is skipped; star runs") {
    UpsRig rig;
    const std::string s_match = pike::test::WriteHookTestScript(
        rig.root.Path(), "m-star.sh", "cat >/dev/null\necho '{}'\n");
    const std::string s_skip = pike::test::WriteHookTestScript(
        rig.root.Path(), "m-lit.sh", "cat >/dev/null\necho '{}'\n");
    std::string star_extra = R"({"matcher":"*"})";
    std::string lit_extra = R"({"matcher":"specific_tool_only"})";
    rig.WriteUserHooks({UpsHookJson("skip-lit", s_skip, lit_extra),
                        UpsHookJson("match-star", s_match, star_extra)});
    rig.Open({.turns = {TextTurn("done")}});
    auto& coord = rig.C();
    std::vector<HookStarted> started;
    auto hs_sub = OnPatch<HookStarted>(
        coord, [&](const auto& hs) { started.push_back(hs); });

    CHECK(PromptSync(rig.loop, coord, "matcher test").has_value());
    CHECK(started.size() == 1U);
    if (started.empty()) return;
    CHECK(started[0].name == "match-star");
  }

  SUBCASE("PIKE_HOOK_DEPTH >= 1 skips all user_prompt_submit execution") {
    UpsRig rig;
    const std::string marker = rig.root.Path() + "/depth-ran";
    const std::string script = pike::test::WriteHookTestScript(
        rig.root.Path(), "depth.sh",
        "cat >/dev/null\ntouch '" + marker +
            "'\n"
            "echo '{\"decision\":\"deny\",\"reason\":\"should never run\"}'\n");
    rig.WriteUserHooks({UpsHookJson("depth-guard", script)});
    rig.Open({.turns = {TextTurn("ran without hooks")}});
    rig.depth_env.Set("1");
    auto& coord = rig.C();
    std::vector<HookStarted> started;
    auto hs_sub = OnPatch<HookStarted>(
        coord, [&](const auto& hs) { started.push_back(hs); });

    CHECK(PromptSync(rig.loop, coord, "under nested hook depth").has_value());
    CHECK_FALSE(pike::test::HookFileExists(marker));
    CHECK(started.empty());
    CHECK(CountUpsPromptRecords(coord.Snapshot()) == 1U);
  }
}

TEST_CASE("Hook user_prompt_submit: Output Spill budgets additional_context") {
  using namespace hook_ups_test;

  SUBCASE("over-limit context spills verbatim payload and embeds preview") {
    UpsRig rig;
    const std::string py = R"PY(
import json, sys
sys.stdin.read()
print(json.dumps({'additional_context': ('a' * 5000) + 'TAIL_MARKER_99'}))
)PY";
    const std::string script = pike::test::WriteHookTestScript(
        rig.root.Path(), "big.py", py, /*python=*/true);
    rig.WriteUserHooks({UpsHookJson("big-ctx", script,
                                    R"({"additional_context_limit":100})")});
    rig.Open({.turns = {TextTurn("saw preview")}});
    auto& coord = rig.C();

    CHECK(PromptSync(rig.loop, coord, "big context").has_value());
    const auto* d = FindRecord<RuntimeContextDeltaRecord>(
        coord.Snapshot(),
        [](const auto& r) { return r.kind == "hook_context"; });
    CHECK(d != nullptr);
    if (d == nullptr || !d->record) return;
    const auto& content =
        std::get<RuntimeContextDeltaRecord>(*d->record).content;
    CHECK(content.size() < 1000U);
    CHECK(content.find("bytes omitted; full output in ") != std::string::npos);
    CHECK(content.starts_with("<hook_context>\n"));
    CHECK(content.ends_with("\n</hook_context>"));

    const std::string key = "full output in ";
    const std::size_t p0 = content.find(key);
    CHECK(p0 != std::string::npos);
    if (p0 == std::string::npos) return;
    const std::size_t p1 = content.find("] ...", p0);
    CHECK(p1 != std::string::npos);
    if (p1 == std::string::npos) return;
    const std::string spill_file =
        content.substr(p0 + key.size(), p1 - (p0 + key.size()));
    CHECK(pike::test::HookFileExists(spill_file));
    const std::string expected_full(5000U, 'a');
    CHECK(ReadFileOrEmpty(spill_file) == expected_full + "TAIL_MARKER_99");
  }

  SUBCASE("additional_context_limit 0 disables spill and keeps full text") {
    UpsRig rig;
    const std::string py = R"PY(
import json, sys
sys.stdin.read()
print(json.dumps({'additional_context': 'b' * 12000}))
)PY";
    const std::string script = pike::test::WriteHookTestScript(
        rig.root.Path(), "nolimit.py", py, /*python=*/true);
    rig.WriteUserHooks(
        {UpsHookJson("no-spill", script, R"({"additional_context_limit":0})")});
    rig.Open({.turns = {TextTurn("saw full")}});
    auto& coord = rig.C();

    CHECK(PromptSync(rig.loop, coord, "unspilled context").has_value());
    const auto* d = FindRecord<RuntimeContextDeltaRecord>(
        coord.Snapshot(),
        [](const auto& r) { return r.kind == "hook_context"; });
    CHECK(d != nullptr);
    if (d == nullptr || !d->record) return;
    CHECK(std::get<RuntimeContextDeltaRecord>(*d->record).content ==
          "<hook_context>\n" + std::string(12000U, 'b') + "\n</hook_context>");
  }
}

namespace hook_ups_test {

std::string WriteJsonlSpyHook(const std::string& dir, std::string_view name,
                              const std::string& log_path,
                              std::string_view extra_py = {}) {
  std::string body =
      "import json, sys\n"
      "raw = sys.stdin.read()\n"
      "obj = json.loads(raw)\n"
      "with open('" +
      log_path + "', 'a') as f:\n    f.write(json.dumps(obj) + '\\n')\n";
  body.append(extra_py);
  return pike::test::WriteHookTestScript(dir, name, body, /*python=*/true);
}

std::vector<pike::json::Doc> ReadJsonlDocs(const std::string& path) {
  std::vector<pike::json::Doc> docs;
  for (const auto& line : UpsReadLines(path)) {
    auto doc = pike::json::ParseDoc(line);
    if (doc.has_value()) docs.push_back(std::move(*doc));
  }
  return docs;
}

}  // namespace hook_ups_test

TEST_CASE(
    "Hook user_prompt_submit: Steering and Follow-Up delivery in-run and "
    "next-run") {
  using namespace hook_ups_test;

  SUBCASE("in-run Steering Message gets delivery steer and adjacent delta") {
    UpsRig rig;
    const std::string log_path = rig.root.Path() + "/stdin.jsonl";
    const std::string script = WriteJsonlSpyHook(
        rig.root.Path(), "spy.py", log_path,
        "if obj.get('delivery') == 'steer':\n"
        "    print(json.dumps({'additional_context': 'STEER_CTX'}))\n");
    rig.WriteUserHooks({UpsHookJson("steer-spy", script)});
    rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                        TextTurn("steered answer")}});
    auto& coord = rig.C();
    auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
      CHECK(coord
                .Submit(SubmitPrompt{
                    .prompt = "steer text",
                    .delivery = pike::session::PromptDelivery::kSteer})
                .has_value());
    });
    CHECK(PromptSync(rig.loop, coord, "go").has_value());
    sub.Reset();

    const auto docs = ReadJsonlDocs(log_path);
    CHECK(docs.size() == 2U);
    if (docs.size() != 2U) return;
    CHECK(OptStr(docs[0].Root(), "delivery") ==
          std::optional<std::string_view>{"normal"});
    CHECK(OptStr(docs[0].Root(), "prompt") ==
          std::optional<std::string_view>{"go"});
    CHECK(OptStr(docs[1].Root(), "delivery") ==
          std::optional<std::string_view>{"steer"});
    CHECK(OptStr(docs[1].Root(), "prompt") ==
          std::optional<std::string_view>{"steer text"});
    const auto t0 = OptStr(docs[0].Root(), "turn_id");
    CHECK(t0.has_value());
    CHECK(OptStr(docs[1].Root(), "turn_id") == t0);
    CHECK(t0 == coord.Snapshot().last_turn_id);

    const auto& recs = coord.Snapshot().records;
    std::size_t s_idx = recs.size();
    for (std::size_t i = 0; i < recs.size(); ++i) {
      if (!recs[i].record) continue;
      if (const auto* u = std::get_if<UserPromptRecord>(recs[i].record.get())) {
        if (u->text == "steer text") s_idx = i;
      }
    }
    CHECK(s_idx + 1U < recs.size());
    if (s_idx + 1U >= recs.size()) return;
    const auto* sd =
        std::get_if<RuntimeContextDeltaRecord>(recs[s_idx + 1U].record.get());
    CHECK(sd != nullptr);
    if (sd == nullptr) return;
    CHECK(sd->kind == "hook_context");
    CHECK(sd->content == "<hook_context>\nSTEER_CTX\n</hook_context>");
    CHECK(recs[s_idx].turn_id == recs[s_idx + 1U].turn_id);

    const auto& reqs = rig.models->Inference().RecordedRequests();
    CHECK(reqs.size() == 2U);
    if (reqs.size() != 2U || reqs[1].messages.size() < 2U) return;
    const auto& m = reqs[1].messages;
    CHECK(m[m.size() - 2U].content == "steer text");
    CHECK(m[m.size() - 1U].content ==
          "<system_reminder>\n<hook_context>\nSTEER_CTX\n</hook_context>\n</"
          "system_reminder>");
  }

  SUBCASE("in-run Follow-Up Message gets delivery follow_up") {
    UpsRig rig;
    const std::string log_path = rig.root.Path() + "/stdin.jsonl";
    const std::string script = WriteJsonlSpyHook(
        rig.root.Path(), "fu-spy.py", log_path,
        "if obj.get('delivery') == 'follow_up':\n"
        "    print(json.dumps({'additional_context': 'FU_CTX'}))\n");
    rig.WriteUserHooks({UpsHookJson("fu-spy", script)});
    rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                        TextTurn("after tool"), TextTurn("after follow-up")}});
    auto& coord = rig.C();
    auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
      CHECK(coord
                .Submit(SubmitPrompt{
                    .prompt = "follow text",
                    .delivery = pike::session::PromptDelivery::kFollowUp})
                .has_value());
    });
    CHECK(PromptSync(rig.loop, coord, "go").has_value());
    sub.Reset();

    const auto docs = ReadJsonlDocs(log_path);
    CHECK(docs.size() == 2U);
    if (docs.size() != 2U) return;
    CHECK(OptStr(docs[1].Root(), "delivery") ==
          std::optional<std::string_view>{"follow_up"});
    CHECK(OptStr(docs[1].Root(), "prompt") ==
          std::optional<std::string_view>{"follow text"});

    const auto& reqs = rig.models->Inference().RecordedRequests();
    CHECK(reqs.size() == 3U);
    if (reqs.size() != 3U || reqs[2].messages.size() < 2U) return;
    const auto& m = reqs[2].messages;
    CHECK(m[m.size() - 2U].content == "follow text");
    CHECK(m[m.size() - 1U].content ==
          "<system_reminder>\n<hook_context>\nFU_CTX\n</hook_context>\n</"
          "system_reminder>");
    CHECK(LastAssistantText(coord.Snapshot()) == "after follow-up");
  }

  SUBCASE(
      "queued prompts starting next run via MaybeStartNextQueuedPrompt get "
      "exact delivery") {
    for (const bool is_steer : {true, false}) {
      CAPTURE(is_steer);
      UpsRig rig;
      const std::string log_path = rig.root.Path() + "/stdin.jsonl";
      const std::string script =
          WriteJsonlSpyHook(rig.root.Path(), "next-spy.py", log_path, "");
      rig.WriteUserHooks({UpsHookJson("next-spy", script)});
      rig.Open(
          {.turns = {TextTurn("base reply"), TextTurn("handled next run")}});
      auto& coord = rig.C();
      EventLoop& loop = rig.loop;

      CHECK(PromptSync(loop, coord, "base prompt").has_value());
      CHECK(coord.Submit(pike::session::RunUserBash{.command = "sleep 0.2"})
                .has_value());
      CHECK(coord.HasActiveWork());

      int run_finished_count = 0;
      auto rf_sub = OnPatch<RunFinished>(
          coord, [&](const auto&) { ++run_finished_count; });
      const pike::session::PromptDelivery pd =
          is_steer ? pike::session::PromptDelivery::kSteer
                   : pike::session::PromptDelivery::kFollowUp;
      CHECK(coord
                .Submit(SubmitPrompt{.prompt = "queued next run text",
                                     .delivery = pd})
                .has_value());
      CHECK(coord.Snapshot().queued_prompts.size() == 1U);

      CHECK(PumpUntil(
          loop, [&] { return run_finished_count == 1 && coord.turn_settled(); },
          10s));
      rf_sub.Reset();
      CHECK(LastAssistantText(coord.Snapshot()) == "handled next run");

      const auto docs = ReadJsonlDocs(log_path);
      CHECK(docs.size() == 2U);
      if (docs.size() != 2U) continue;
      const auto& last_root = docs[1].Root();
      const std::string_view expected_delivery =
          is_steer ? std::string_view{"steer"} : std::string_view{"follow_up"};
      CHECK(OptStr(last_root, "delivery") ==
            std::optional<std::string_view>{expected_delivery});
      CHECK(OptStr(last_root, "prompt") ==
            std::optional<std::string_view>{"queued next run text"});
      CHECK(OptStr(last_root, "turn_id") ==
            std::optional<std::string_view>{coord.Snapshot().last_turn_id});
      CHECK(OptStr(last_root, "turn_id") != OptStr(docs[0].Root(), "turn_id"));
    }
  }
}

TEST_CASE(
    "Hook user_prompt_submit: queued Steering and Follow-Up denial drops "
    "message cleanly") {
  using namespace hook_ups_test;

  SUBCASE(
      "denied in-run Steering Message drops item and fails with "
      "kPermissionDenied") {
    UpsRig rig;
    const std::string log_path = rig.root.Path() + "/stdin.jsonl";
    const std::string script =
        WriteJsonlSpyHook(rig.root.Path(), "sdeny.py", log_path,
                          "if obj.get('delivery') == 'steer':\n"
                          "    print(json.dumps({'decision': 'deny', 'reason': "
                          "'bad steer blocked', "
                          "'additional_context': 'DENIED_STEER_CTX'}))\n");
    rig.WriteUserHooks({UpsHookJson("sdeny", script)});
    rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                        TextTurn("after clean next")}});
    auto& coord = rig.C();
    std::vector<RunFinished> fins;
    auto rf_sub = OnPatch<RunFinished>(
        coord, [&](const auto& rf) { fins.push_back(rf); });
    auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
      CHECK(coord
                .Submit(SubmitPrompt{
                    .prompt = "bad steer text",
                    .delivery = pike::session::PromptDelivery::kSteer})
                .has_value());
    });

    const auto r = SubmitPromptAndWait(rig.loop, coord,
                                       SubmitPrompt{.prompt = "initial go"});
    sub.Reset();
    CHECK_FALSE(r.has_value());
    if (r.has_value()) return;
    CHECK(r.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(r.error().message.find("bad steer blocked") != std::string::npos);
    CHECK(fins.size() == 1U);
    if (fins.size() != 1U) return;
    CHECK(fins[0].outcome == RunOutcome::kError);
    CHECK(fins[0].error_code == "PermissionDenied");
    CHECK(fins[0].error_message.find("bad steer blocked") != std::string::npos);
    CHECK_FALSE(fins[0].prompt_dropped);

    const auto& snap = coord.Snapshot();
    CHECK(snap.queued_prompts.empty());
    CHECK(coord.turn_settled());
    CHECK(CountUpsPromptRecords(snap) == 1U);
    CHECK(FindRecord<UserPromptRecord>(snap, [](const auto& u) {
            return u.text == "initial go";
          }) != nullptr);
    CHECK(FindRecord<UserPromptRecord>(snap, [](const auto& u) {
            return u.text == "bad steer text";
          }) == nullptr);
    CHECK(FindToolRecord(snap, "c1") != nullptr);
    CHECK(UpsGenesisRecords(snap).size() == 1U);
    CHECK(FindRecord<RuntimeContextDeltaRecord>(snap, [](const auto& d) {
            return d.content.find("DENIED_STEER_CTX") != std::string::npos;
          }) == nullptr);
    const auto* err_asst = FindRecord<AssistantTurnRecord>(
        snap, [](const auto& a) { return a.stop_reason == "error"; });
    CHECK(err_asst != nullptr);
    if (err_asst != nullptr && err_asst->record != nullptr) {
      CHECK(std::get<AssistantTurnRecord>(*err_asst->record)
                .error_message.find("bad steer blocked") != std::string::npos);
    }
    CHECK(rig.models->Inference().RecordedRequests().size() == 1U);

    CHECK(PromptSync(rig.loop, coord, "clean next").has_value());
    CHECK(LastAssistantText(coord.Snapshot()) == "after clean next");
    CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
            return u.text == "bad steer text";
          }) == nullptr);
    for (const auto& req : rig.models->Inference().RecordedRequests()) {
      for (const auto& m : req.messages) {
        CHECK(m.content.find("bad steer text") == std::string::npos);
      }
    }
  }

  SUBCASE(
      "denied in-run Follow-Up Message drops item without corrupting prior "
      "history") {
    UpsRig rig;
    const std::string log_path = rig.root.Path() + "/stdin.jsonl";
    const std::string script =
        WriteJsonlSpyHook(rig.root.Path(), "fuden.py", log_path,
                          "if obj.get('delivery') == 'follow_up':\n"
                          "    print(json.dumps({'decision': 'deny', 'reason': "
                          "'follow-up rejected'}))\n");
    rig.WriteUserHooks({UpsHookJson("fuden", script)});
    rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                        TextTurn("between tool and follow-up"),
                        TextTurn("SHOULD_NOT_RUN")}});
    auto& coord = rig.C();
    auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
      CHECK(coord
                .Submit(SubmitPrompt{
                    .prompt = "bad follow text",
                    .delivery = pike::session::PromptDelivery::kFollowUp})
                .has_value());
    });

    const auto r = SubmitPromptAndWait(rig.loop, coord,
                                       SubmitPrompt{.prompt = "initial fu go"});
    sub.Reset();
    CHECK_FALSE(r.has_value());
    if (r.has_value()) return;
    CHECK(r.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(r.error().message.find("follow-up rejected") != std::string::npos);
    CHECK(coord.Snapshot().queued_prompts.empty());
    CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
            return u.text == "bad follow text";
          }) == nullptr);
    CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
            return u.text == "initial fu go";
          }) != nullptr);
    CHECK(FindRecord<AssistantTurnRecord>(coord.Snapshot(), [](const auto& a) {
            return a.text == "between tool and follow-up";
          }) != nullptr);
    CHECK(FindToolRecord(coord.Snapshot(), "c1") != nullptr);
    const auto& reqs = rig.models->Inference().RecordedRequests();
    CHECK(reqs.size() == 2U);
    for (const auto& req : reqs) {
      for (const auto& m : req.messages) {
        CHECK(m.content.find("bad follow text") == std::string::npos);
      }
    }
  }

  SUBCASE(
      "denied next-run queued Follow-Up drops item with prompt_dropped and "
      "keeps prior turns") {
    UpsRig rig;
    const std::string log_path = rig.root.Path() + "/stdin.jsonl";
    const std::string script =
        WriteJsonlSpyHook(rig.root.Path(), "next-deny.py", log_path,
                          "if obj.get('delivery') == 'follow_up':\n"
                          "    print(json.dumps({'decision': 'deny', 'reason': "
                          "'next fu blocked'}))\n");
    rig.WriteUserHooks({UpsHookJson("next-deny", script)});
    rig.Open({.turns = {TextTurn("base reply"), TextTurn("SHOULD_NOT_RUN")}});
    auto& coord = rig.C();
    EventLoop& loop = rig.loop;
    CHECK(PromptSync(loop, coord, "base prompt").has_value());

    std::optional<RunFinished> fu_fin;
    auto rf_sub = OnPatch<RunFinished>(coord, [&](const auto& rf) {
      if (rf.error_code == "PermissionDenied") fu_fin = rf;
    });
    CHECK(coord.Submit(pike::session::RunUserBash{.command = "sleep 0.2"})
              .has_value());
    CHECK(coord.HasActiveWork());
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "next fu block",
                  .delivery = pike::session::PromptDelivery::kFollowUp})
              .has_value());

    CHECK(PumpUntil(
        loop, [&] { return fu_fin.has_value() && coord.turn_settled(); }, 10s));
    rf_sub.Reset();

    CHECK(fu_fin.has_value());
    if (!fu_fin.has_value()) return;
    CHECK(fu_fin->outcome == RunOutcome::kError);
    CHECK(fu_fin->prompt_dropped);
    CHECK(fu_fin->error_message.find("next fu blocked") != std::string::npos);
    CHECK(coord.Snapshot().last_prompt_dropped);
    CHECK(coord.Snapshot().queued_prompts.empty());
    CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
            return u.text == "next fu block";
          }) == nullptr);
    CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
            return u.text == "base prompt";
          }) != nullptr);
    CHECK(LastAssistantText(coord.Snapshot()) == "base reply");
    CHECK(coord.Snapshot().last_outcome == RunOutcome::kError);
    CHECK(rig.models->Inference().RecordedRequests().size() == 1U);
    for (const auto& req : rig.models->Inference().RecordedRequests()) {
      for (const auto& m : req.messages) {
        CHECK(m.content.find("next fu block") == std::string::npos);
      }
    }
  }
}

TEST_CASE(
    "Hook user_prompt_submit: Prompt Template and invoked_skills metadata with "
    "raw prompt") {
  using namespace hook_ups_test;

  UpsRig rig;
  WriteFileWithParents(
      rig.ws + "/.pike/skills/alpha/SKILL.md",
      "---\nname: alpha\ndescription: Alpha skill\n---\nALPHA_INSTRUCTIONS_V1");
  WriteFileWithParents(rig.ws + "/.pike/prompts/audit.md",
                       "---\ndescription: Audit\n---\nAUDIT_V1 $1");

  const std::string log_path = rig.root.Path() + "/stdin.jsonl";
  const std::string script = WriteJsonlSpyHook(
      rig.root.Path(), "tpl-spy.py", log_path,
      "print(json.dumps({'additional_context': 'TPL_CTX'}))\n");
  rig.WriteUserHooks({UpsHookJson("tpl-spy", script)});
  rig.Open({.turns = {TextTurn("tpl reply")}}, /*trust_project=*/true);
  auto& coord = rig.C();

  const auto r = SubmitPromptAndWait(
      rig.loop, coord,
      SubmitPrompt{.prompt = "/audit target", .invoked_skills = {"alpha"}});
  CHECK(r.has_value());
  if (!r.has_value()) return;

  const auto docs = ReadJsonlDocs(log_path);
  CHECK(docs.size() == 1U);
  if (docs.size() != 1U) return;
  const auto root = docs[0].Root();
  CHECK(OptStr(root, "prompt") ==
        std::optional<std::string_view>{"/audit target"});
  CHECK(OptStr(root, "delivery") == std::optional<std::string_view>{"normal"});
  CHECK(OptStr(root, "template_name") ==
        std::optional<std::string_view>{"audit"});
  const auto skills = root.Find("invoked_skills");
  CHECK(skills.IsArray());
  CHECK(skills.Size() == 1U);
  if (skills.IsArray() && skills.Size() == 1U) {
    CHECK(skills.At(0).AsString() == std::optional<std::string_view>{"alpha"});
  }

  const auto& snap = coord.Snapshot();
  const auto& records = snap.records;
  std::size_t u_idx = records.size();
  for (std::size_t i = 0; i < records.size(); ++i) {
    if (records[i].record &&
        std::holds_alternative<UserPromptRecord>(*records[i].record)) {
      u_idx = i;
    }
  }
  CHECK(u_idx + 1U < records.size());
  if (u_idx + 1U >= records.size()) return;
  const auto& u_rec = std::get<UserPromptRecord>(*records[u_idx].record);
  CHECK(u_rec.text == "/audit target");
  CHECK(u_rec.template_name == std::optional<std::string>{"audit"});
  CHECK(u_rec.invoked_skills == std::vector<std::string>{"alpha"});
  CHECK(u_rec.expanded_text.find("AUDIT_V1 target") != std::string::npos);
  CHECK(u_rec.expanded_text.find("ALPHA_INSTRUCTIONS_V1") != std::string::npos);
  CHECK(u_rec.expanded_text.find("TPL_CTX") == std::string::npos);
  CHECK(u_rec.text.find("TPL_CTX") == std::string::npos);

  const auto* delta =
      std::get_if<RuntimeContextDeltaRecord>(records[u_idx + 1U].record.get());
  CHECK(delta != nullptr);
  if (delta == nullptr) return;
  CHECK(delta->kind == "hook_context");
  CHECK(delta->content == "<hook_context>\nTPL_CTX\n</hook_context>");
  CHECK(records[u_idx].turn_id == records[u_idx + 1U].turn_id);

  const auto gens = UpsGenesisRecords(snap);
  CHECK(gens.size() == 1U);
  if (!gens.empty()) {
    CHECK(pike::test::RenderGenesis(gens[0]).find("TPL_CTX") ==
          std::string::npos);
  }
  const auto& reqs = rig.models->Inference().RecordedRequests();
  CHECK(reqs.size() == 1U);
  if (reqs.empty() || reqs[0].messages.size() < 2U) return;
  const auto& m = reqs[0].messages;
  CHECK(m[m.size() - 2U].content == u_rec.expanded_text);
  CHECK(m.back().content ==
        "<system_reminder>\n<hook_context>\nTPL_CTX\n</hook_context>\n</"
        "system_reminder>");
}

TEST_CASE(
    "Hook user_prompt_submit: built-in slash commands, ResumeRun, Context "
    "Handoff, and trust skips") {
  using namespace hook_ups_test;

  SUBCASE(
      "built-in /compact, /reload, /trust, ResumeRun, and InjectHistory never "
      "run hook") {
    UpsRig rig;
    const std::string log_path = rig.root.Path() + "/ran.log";
    const std::string script = pike::test::WriteHookTestScript(
        rig.root.Path(), "log-only.sh",
        "cat >/dev/null\necho ran >> '" + log_path + "'\n");
    rig.WriteUserHooks({UpsHookJson("log-only", script)});
    rig.Open(
        {.turns = {TextTurn(std::string(300, 's')),
                   TextTurn("compact summary output"),
                   TextTurn("resumed reply"), TextTurn("post handoff reply")}},
        /*trust_project=*/true, /*durable=*/false,
        ExecutionPolicy::FullAccess(), [](SessionCoordinator::Config& cfg) {
          cfg.compaction.keep_recent_tokens = 1;
        });
    auto& coord = rig.C();
    EventLoop& loop = rig.loop;

    CHECK(PromptSync(loop, coord, "seed prompt").has_value());
    CHECK(UpsReadLines(log_path).size() == 1U);

    // /compact via SubmitPrompt built-in path.
    CHECK(coord.Submit(SubmitPrompt{.prompt = "/compact keep details"})
              .has_value());
    CHECK(PumpUntil(
        loop, [&] { return !coord.HasActiveWork() && coord.turn_settled(); },
        15s));
    CHECK(UpsReadLines(log_path).size() == 1U);

    // /reload via SubmitPrompt built-in path.
    CHECK(coord.Submit(SubmitPrompt{.prompt = "/reload"}).has_value());
    CHECK(PumpUntil(
        loop, [&] { return !coord.HasActiveWork() && coord.turn_settled(); },
        10s));
    CHECK(UpsReadLines(log_path).size() == 1U);

    // /trust via SubmitPrompt built-in path.
    CHECK(coord.Submit(SubmitPrompt{.prompt = "/trust session"}).has_value());
    CHECK(PumpUntil(
        loop, [&] { return !coord.HasActiveWork() && coord.turn_settled(); },
        10s));
    CHECK(UpsReadLines(log_path).size() == 1U);

    // Context Handoff via InjectHistory.
    const auto hand = coord.InjectHistory(pike::session::InjectHistory{
        .handoff_id = std::string{"ups-handoff-1"},
        .context = "Handoff context body",
        .messages = {{.role = "user", .text = "imported user text"},
                     {.role = "assistant", .text = "imported asst text"}}});
    CHECK(hand.has_value());
    CHECK(UpsReadLines(log_path).size() == 1U);
    CHECK(FindRecord<pike::session::ContextHandoffRecord>(
              coord.Snapshot(), [](const auto&) { return true; }) != nullptr);

    // ResumeRun after completed answer is rejected and never runs hook
    // (L2 Q153, L6 Q114).
    const auto post_answer_res = coord.Submit(pike::session::ResumeRun{});
    CHECK_FALSE(post_answer_res.has_value());
    if (!post_answer_res) {
      CHECK(post_answer_res.error().code == pike::ErrorCode::kInvalidArgument);
    }
    CHECK(UpsReadLines(log_path).size() == 1U);
    CHECK(CountUpsPromptRecords(coord.Snapshot()) == 1U);
    CHECK(UpsGenesisRecords(coord.Snapshot()).size() == 1U);
  }

  SUBCASE("untrusted project hooks and no_hooks skip execution") {
    {
      UpsRig rig;
      const std::string marker = rig.root.Path() + "/proj-ran";
      const std::string script = pike::test::WriteHookTestScript(
          rig.root.Path(), "proj.sh",
          "cat >/dev/null\ntouch '" + marker + "'\n");
      rig.WriteProjectHooks({UpsHookJson("proj-only", script)});
      rig.Open({.turns = {TextTurn("ok untrusted")}}, /*trust_project=*/false);
      CHECK(PromptSync(rig.loop, rig.C(), "prompt untrusted").has_value());
      CHECK_FALSE(pike::test::HookFileExists(marker));
    }
    {
      UpsRig rig;
      const std::string marker = rig.root.Path() + "/user-nohooks-ran";
      const std::string script = pike::test::WriteHookTestScript(
          rig.root.Path(), "unh.sh",
          "cat >/dev/null\ntouch '" + marker + "'\n");
      rig.WriteUserHooks({UpsHookJson("u-nohooks", script)});
      rig.Open({.turns = {TextTurn("ok no hooks")}}, /*trust_project=*/true,
               /*durable=*/false, ExecutionPolicy::FullAccess(),
               [](SessionCoordinator::Config& cfg) { cfg.no_hooks = true; });
      CHECK(PromptSync(rig.loop, rig.C(), "prompt with no_hooks").has_value());
      CHECK_FALSE(pike::test::HookFileExists(marker));
    }
  }
}

namespace hook_ups_test {}  // namespace hook_ups_test

TEST_CASE(
    "Hook user_prompt_submit: Interrupt cancels in-flight hook and drops "
    "uncommitted prompt") {
  using namespace hook_ups_test;

  UpsRig rig;
  const std::string started_marker = rig.root.Path() + "/started";
  const std::string late_marker = rig.root.Path() + "/late-grandchild";
  const std::string pids_file = rig.root.Path() + "/pids.txt";

  const std::string sh_body = "( sleep 1.5; touch '" + late_marker +
                              "' ) &\n"
                              "child=$!\n"
                              "echo \"$$ $child\" > '" +
                              pids_file +
                              "'\n"
                              "cat > /dev/null &\n"
                              "touch '" +
                              started_marker +
                              "'\n"
                              "sleep 30\n";
  const std::string script =
      pike::test::WriteHookTestScript(rig.root.Path(), "slow-hook.sh", sh_body);
  rig.WriteUserHooks(
      {UpsHookJson("slow-prompt-hook", script, R"({"timeout_ms":60000})")});
  rig.Open({.turns = {TextTurn("SHOULD_NOT_INFER")}});
  auto& coord = rig.C();
  EventLoop& loop = rig.loop;

  std::optional<RunFinished> fin;
  auto rf_sub = OnPatch<RunFinished>(coord, [&](const auto& rf) { fin = rf; });
  std::vector<HookStarted> started;
  auto hs_sub = OnPatch<HookStarted>(
      coord, [&](const auto& hs) { started.push_back(hs); });

  CHECK(
      coord.Submit(SubmitPrompt{.prompt = "interrupt slow hook"}).has_value());
  CHECK(PumpUntil(
      loop, [&] { return pike::test::HookFileExists(started_marker); }, 5s));
  CHECK(pike::test::HookFileExists(started_marker));
  CHECK(coord.Snapshot().status == pike::session::SessionStatus::kRunning);

  const auto t_intr = std::chrono::steady_clock::now();
  CHECK(coord.Submit(pike::session::InterruptRun{}).has_value());
  const bool finished_ok = PumpUntil(
      loop, [&] { return fin.has_value() && coord.turn_settled(); }, 4s);
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t_intr)
                              .count();
  CHECK(finished_ok);
  CHECK(elapsed_ms < 4000);
  rf_sub.Reset();

  CHECK(fin.has_value());
  if (!fin.has_value()) return;
  CHECK(fin->outcome == RunOutcome::kAborted);
  CHECK(fin->prompt_dropped);
  CHECK(coord.Snapshot().last_outcome == RunOutcome::kAborted);
  CHECK(coord.Snapshot().last_prompt_dropped);
  CHECK(coord.Snapshot().status == pike::session::SessionStatus::kIdle);
  CHECK(CountUpsPromptRecords(coord.Snapshot()) == 0U);
  CHECK(FindRecord<UserPromptRecord>(
            coord.Snapshot(), [](const auto&) { return true; }) == nullptr);
  CHECK(rig.models->Inference().RecordedRequests().empty());

  // Process group (including grandchild) is killed and no post-sleep marker
  // appears.
  CHECK(pike::test::HookFileExists(pids_file));
  int parent_raw = -1;
  int child_raw = -1;
  if (pike::test::HookFileExists(pids_file)) {
    const std::string pid_text = ReadFileOrEmpty(pids_file);
    CHECK(!pid_text.empty());
    const std::size_t sp = pid_text.find(' ');
    if (sp != std::string::npos) {
      (void)std::from_chars(pid_text.data(), pid_text.data() + sp, parent_raw);
      const char* end_ptr = pid_text.data() + pid_text.size();
      (void)std::from_chars(pid_text.data() + sp + 1, end_ptr, child_raw);
    }
  }
  const pid_t parent_pid = static_cast<pid_t>(parent_raw);
  const pid_t child_pid = static_cast<pid_t>(child_raw);
  CHECK(parent_pid > 1);
  CHECK(child_pid > 1);
  CHECK(PumpUntil(
      loop,
      [&] {
        return pike::test::HookProcessGone(parent_pid) &&
               pike::test::HookProcessGone(child_pid);
      },
      4s));
  CHECK(pike::test::HookProcessGone(parent_pid));
  CHECK(pike::test::HookProcessGone(child_pid));

  // Pump past the 1.5s grandchild timer window to prove grandchild died.
  (void)PumpUntil(loop, [] { return false; }, 1700ms);
  CHECK_FALSE(pike::test::HookFileExists(late_marker));
  CHECK(started.size() == 1U);
}

TEST_CASE(
    "Hook user_prompt_submit: SessionChannel end-to-end allow, exit-2 deny, "
    "and builtin skip") {
  using namespace hook_ups_test;

  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  CreateDirectories(ws);
  CreateDirectories(agent);
  ScopedEnv state_env{"PIKE_STATE_DIR", dir.Path() + "/state"};
  ScopedEnv home_env{"HOME", dir.Path() + "/home"};
  ScopedEnv depth_env{"PIKE_HOOK_DEPTH", std::nullopt};

  MockProviderEnvironment env{ws, agent};

  const std::string log_path = dir.Path() + "/ch-hooks.log";
  const std::string script = pike::test::WriteHookTestScript(
      dir.Path(), "ch-ups.py",
      "import json, sys\n"
      "obj = json.loads(sys.stdin.read())\n"
      "with open('" +
          log_path +
          "', 'a') as f:\n"
          "    f.write(obj['prompt'] + '|' + obj['delivery'] + '\\n')\n"
          "if 'deny-me' in obj['prompt']:\n"
          "    print('channel deny reason', file=sys.stderr)\n"
          "    sys.exit(2)\n"
          "print(json.dumps({'additional_context': 'CH_CTX'}))\n",
      /*python=*/true);
  WriteFileWithParents(agent + "/hooks.json",
                       UpsHooksFileBody({UpsHookJson("ch-ups", script)}));

  pike::frontend::SessionSpec spec{};
  spec.session_mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  spec.cwd = ws;
  spec.config_dir = agent;
  spec.no_mcp = true;
  pike::frontend::SessionChannel::Options opts{};
  opts.spec = spec;
  auto ch_res = pike::frontend::SessionChannel::Open(std::move(opts));
  CHECK(ch_res.has_value());
  if (!ch_res.has_value()) return;
  auto ch = std::move(*ch_res);

  const auto r1 = SubmitPromptAndWait(
      ch->Loop(), *ch, SubmitPrompt{.prompt = "channel allow prompt"});
  CHECK(r1.has_value());
  if (!r1.has_value()) return;
  CHECK_FALSE(ch->Snapshot().last_prompt_dropped);
  CHECK(FindRecord<UserPromptRecord>(ch->Snapshot(), [](const auto& u) {
          return u.text == "channel allow prompt";
        }) != nullptr);
  const auto* d = FindRecord<RuntimeContextDeltaRecord>(
      ch->Snapshot(), [](const auto& r) { return r.kind == "hook_context"; });
  CHECK(d != nullptr);
  const auto& reqs = ch->Models().Inference().RecordedRequests();
  CHECK(!reqs.empty());
  if (!reqs.empty() && reqs.back().messages.size() >= 2U) {
    const auto& m = reqs.back().messages;
    CHECK(m[m.size() - 2U].content == "channel allow prompt");
    CHECK(m.back().content.find("CH_CTX") != std::string::npos);
  }

  // Built-in /reload skips hooks.
  const auto reload_st =
      SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
          *ch, SubmitPrompt{.prompt = "/reload"});
  CHECK(reload_st.has_value());
  CHECK(UpsReadLines(log_path).size() == 1U);

  // Exit-2 denial via SessionChannel.
  const auto r2 = PromptSync(ch->Loop(), *ch, "deny-me please");
  CHECK_FALSE(r2.has_value());
  if (r2.has_value()) return;
  CHECK(r2.error().code == pike::ErrorCode::kPermissionDenied);
  CHECK(r2.error().message.find("channel deny reason") != std::string::npos);
  CHECK(ch->Snapshot().last_prompt_dropped);
  CHECK(ch->LastRunError().has_value());
  CHECK(FindRecord<UserPromptRecord>(ch->Snapshot(), [](const auto& u) {
          return u.text == "deny-me please";
        }) == nullptr);
  CHECK(UpsReadLines(log_path).size() == 2U);
}

TEST_CASE(
    "Hook user_prompt_submit: Interrupt during in-run steer hook requeues "
    "uncommitted items") {
  using namespace hook_ups_test;

  UpsRig rig;
  const std::string started_marker = rig.root.Path() + "/steer-started";
  const std::string log_path = rig.root.Path() + "/deliveries.log";
  std::string body =
      "import json, sys, time\n"
      "o = json.loads(sys.stdin.read())\n"
      "with open('" +
      log_path +
      "', 'a') as f:\n"
      "    f.write(o['delivery'] + ':' + o['prompt'] + '\\n')\n"
      "if o['delivery'] == 'steer':\n"
      "    open('" +
      started_marker +
      "', 'w').write('1')\n"
      "    time.sleep(30)\n";
  const std::string script = pike::test::WriteHookTestScript(
      rig.root.Path(), "slow-steer.py", body, /*python=*/true);
  rig.WriteUserHooks(
      {UpsHookJson("slow-steer", script, R"({"timeout_ms":60000})")});
  rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                      TextTurn("unused after abort")}});
  auto& coord = rig.C();
  EventLoop& loop = rig.loop;
  CHECK(coord
            .Submit(pike::session::SetQueueMode{
                .steering_mode = pike::config::QueueDeliveryMode::kAll})
            .has_value());

  std::optional<RunFinished> fin;
  auto rf_sub = OnPatch<RunFinished>(coord, [&](const auto& rf) { fin = rf; });
  auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer one",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer two",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
  });

  CHECK(
      coord.Submit(SubmitPrompt{.prompt = "initial before steer"}).has_value());
  CHECK(PumpUntil(
      loop, [&] { return pike::test::HookFileExists(started_marker); }, 5s));
  sub.Reset();
  CHECK(pike::test::HookFileExists(started_marker));
  CHECK(coord.Snapshot().queued_prompts.empty());

  CHECK(coord.Submit(pike::session::InterruptRun{}).has_value());
  CHECK(PumpUntil(loop, [&] { return fin.has_value(); }, 4s));
  rf_sub.Reset();

  CHECK(fin.has_value());
  if (!fin.has_value()) return;
  CHECK(fin->outcome == RunOutcome::kAborted);
  CHECK(coord.Snapshot().last_outcome == RunOutcome::kAborted);
  CHECK_FALSE(coord.turn_settled());
  CHECK(coord.Snapshot().queued_prompts.size() == 2U);
  if (coord.Snapshot().queued_prompts.size() == 2U) {
    CHECK(coord.Snapshot().queued_prompts[0].text == "steer one");
    CHECK(coord.Snapshot().queued_prompts[1].text == "steer two");
  }
  CHECK(CountUpsPromptRecords(coord.Snapshot()) == 1U);
  CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
          return u.text == "initial before steer";
        }) != nullptr);
  CHECK(rig.models->Inference().RecordedRequests().size() == 1U);
}

namespace hook_ups_test {}  // namespace hook_ups_test

TEST_CASE(
    "Hook user_prompt_submit: sandbox default and Execution Policy extra_roots "
    "apply") {
  using namespace hook_ups_test;

  if (!pike::test::HookLandlockAbiSupported()) {
    return;
  }

  UpsRig rig;
  const std::string outside_rw = rig.root.Path() + "/outside-rw";
  CreateDirectories(outside_rw);
  const std::string target_file = outside_rw + "/probe-out.txt";

  const std::string py = R"PY(
import json, sys
sys.stdin.read()
out = ""
try:
    with open(TARGET_FILE_PLACEHOLDER, "w") as f:
        f.write("landlock-write-ok")
    out = "write-ok"
except PermissionError:
    out = "write-denied"
print(json.dumps({"additional_context": out}))
)PY";
  std::string body = py;
  const std::string quoted_target = "\"" + target_file + "\"";
  body.replace(body.find("TARGET_FILE_PLACEHOLDER"),
               std::string("TARGET_FILE_PLACEHOLDER").size(), quoted_target);
  const std::string script = pike::test::WriteHookTestScript(
      rig.root.Path(), "sbprobe.py", body, /*python=*/true);
  const std::string hook_def = UpsHookJson("sb-probe", script);
  WriteFileWithParents(
      rig.cdir + "/hooks.json",
      "{\"sandbox\":{\"enabled\":true,\"allow_tmp\":false},\"hooks\":"
      "{\"user_prompt_submit\":[" +
          hook_def + "]}}");

  ExecutionPolicy policy = ExecutionPolicy::FullAccess();
  rig.Open({.turns = {TextTurn("t1"), TextTurn("t2")}}, /*trust_project=*/true,
           /*durable=*/false, policy);
  auto& coord = rig.C();

  // 1. Default roots only -> write outside cwd and outside /tmp is denied by
  // Landlock; hook reports via additional_context (exit 0 JSON).
  CHECK(PromptSync(rig.loop, coord, "before extra root").has_value());
  CHECK_FALSE(pike::test::HookFileExists(target_file));
  const auto* d1 = FindRecord<RuntimeContextDeltaRecord>(
      coord.Snapshot(), [](const auto& r) { return r.kind == "hook_context"; });
  CHECK(d1 != nullptr);
  if (d1 != nullptr && d1->record) {
    CHECK(std::get<RuntimeContextDeltaRecord>(*d1->record).content ==
          "<hook_context>\nwrite-denied\n</hook_context>");
  }

  // 2. Hot-switch Execution Policy with extra_roots containing outside_rw ->
  // user_prompt_submit receives updated sandbox_writable_roots and write works.
  ExecutionPolicy widened = ExecutionPolicy::FullAccess();
  widened.extra_roots = {outside_rw};
  CHECK(coord.Submit(pike::session::SetExecutionPolicy{.policy = widened})
            .has_value());
  CHECK(PromptSync(rig.loop, coord, "with extra root").has_value());
  CHECK(pike::test::HookFileExists(target_file));
  if (pike::test::HookFileExists(target_file)) {
    CHECK(ReadFileOrEmpty(target_file) == "landlock-write-ok");
  }
}

TEST_CASE(
    "Hook user_prompt_submit: kAll multi-item drain keeps per-item delta "
    "adjacency") {
  using namespace hook_ups_test;

  UpsRig rig;
  const std::string script = pike::test::WriteHookTestScript(
      rig.root.Path(), "per-item.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "if o['delivery'] == 'steer':\n"
      "    print(json.dumps({'additional_context': 'CTX_FOR:' + "
      "o['prompt']}))\n",
      /*python=*/true);
  rig.WriteUserHooks({UpsHookJson("per-item", script)});
  rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                      TextTurn("after all steers"), TextTurn("extra turn")}});
  auto& coord = rig.C();
  CHECK(coord
            .Submit(pike::session::SetQueueMode{
                .steering_mode = pike::config::QueueDeliveryMode::kAll})
            .has_value());

  auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer-A",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer-B",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
  });
  CHECK(PromptSync(rig.loop, coord, "go multi").has_value());
  sub.Reset();

  const auto& recs = coord.Snapshot().records;
  std::size_t a_idx = recs.size();
  for (std::size_t i = 0; i < recs.size(); ++i) {
    if (!recs[i].record) continue;
    if (const auto* u = std::get_if<UserPromptRecord>(recs[i].record.get())) {
      if (u->text == "steer-A") a_idx = i;
    }
  }
  CHECK(a_idx + 3U < recs.size());
  if (a_idx + 3U >= recs.size()) return;
  const auto* u_a = std::get_if<UserPromptRecord>(recs[a_idx].record.get());
  const auto* d_a =
      std::get_if<RuntimeContextDeltaRecord>(recs[a_idx + 1U].record.get());
  const auto* u_b =
      std::get_if<UserPromptRecord>(recs[a_idx + 2U].record.get());
  const auto* d_b =
      std::get_if<RuntimeContextDeltaRecord>(recs[a_idx + 3U].record.get());
  CHECK(u_a != nullptr);
  CHECK(d_a != nullptr);
  CHECK(u_b != nullptr);
  CHECK(d_b != nullptr);
  if (!u_a || !d_a || !u_b || !d_b) return;
  CHECK(u_a->text == "steer-A");
  CHECK(d_a->kind == "hook_context");
  CHECK(d_a->content == "<hook_context>\nCTX_FOR:steer-A\n</hook_context>");
  CHECK(u_b->text == "steer-B");
  CHECK(d_b->kind == "hook_context");
  CHECK(d_b->content == "<hook_context>\nCTX_FOR:steer-B\n</hook_context>");
}

TEST_CASE(
    "Hook user_prompt_submit: async hooks never block or inject context and "
    "still project") {
  using namespace hook_ups_test;

  UpsRig rig;
  const std::string async_marker = rig.root.Path() + "/async-ran";
  const std::string sync_script = pike::test::WriteHookTestScript(
      rig.root.Path(), "sync-ctx.sh",
      "cat >/dev/null\necho '{\"additional_context\":\"SYNC_ONLY_CTX\"}'\n");
  std::string async_body =
      "import json, sys\n"
      "sys.stdin.read()\n"
      "open('" +
      async_marker +
      "', 'w').write('ran')\n"
      "print(json.dumps({'decision': 'deny', 'reason': 'async deny ignored', "
      "'additional_context': 'ASYNC_MUST_NOT_INJECT', "
      "'system_message': 'async sys message'}))\n";
  const std::string async_script = pike::test::WriteHookTestScript(
      rig.root.Path(), "async-deny.py", async_body, /*python=*/true);
  rig.WriteUserHooks(
      {UpsHookJson("sync-ctx", sync_script),
       UpsHookJson("async-deny", async_script, R"({"async":true})")});
  rig.Open({.turns = {TextTurn("async pass reply")}});
  auto& coord = rig.C();
  EventLoop& loop = rig.loop;

  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto hs_sub = OnPatch<HookStarted>(
      coord, [&](const auto& hs) { started.push_back(hs); });
  auto hc_sub = OnPatch<HookCompleted>(
      coord, [&](const auto& hc) { completed.push_back(hc); });

  CHECK(PromptSync(loop, coord, "prompt with async guard").has_value());
  CHECK(PumpUntil(
      loop,
      [&] {
        if (!pike::test::HookFileExists(async_marker)) return false;
        for (const auto& hc : completed) {
          if (hc.name == "async-deny") return true;
        }
        return false;
      },
      5s));
  hs_sub.Reset();
  hc_sub.Reset();

  const auto& snap = coord.Snapshot();
  CHECK(snap.last_outcome == RunOutcome::kCompleted);
  CHECK_FALSE(snap.last_prompt_dropped);
  CHECK(pike::test::HookFileExists(async_marker));
  CHECK(CountUpsPromptRecords(snap) == 1U);

  const auto* d = FindRecord<RuntimeContextDeltaRecord>(
      snap, [](const auto& r) { return r.kind == "hook_context"; });
  CHECK(d != nullptr);
  if (d != nullptr && d->record) {
    const auto& content =
        std::get<RuntimeContextDeltaRecord>(*d->record).content;
    CHECK(content == "<hook_context>\nSYNC_ONLY_CTX\n</hook_context>");
    CHECK(content.find("ASYNC_MUST_NOT_INJECT") == std::string::npos);
  }

  const auto& reqs = rig.models->Inference().RecordedRequests();
  CHECK(reqs.size() == 1U);
  for (const auto& req : reqs) {
    for (const auto& m : req.messages) {
      CHECK(m.content.find("ASYNC_MUST_NOT_INJECT") == std::string::npos);
      CHECK(m.content.find("async deny ignored") == std::string::npos);
      CHECK(m.content.find("async sys message") == std::string::npos);
    }
  }

  bool saw_async_started = false;
  std::optional<std::string> async_hook_run_id;
  for (const auto& hs : started) {
    if (hs.name == "async-deny") {
      saw_async_started = true;
      async_hook_run_id = hs.hook_run_id;
      CHECK(hs.event == "user_prompt_submit");
    }
  }
  CHECK(saw_async_started);
  bool saw_async_completed = false;
  for (const auto& hc : completed) {
    if (async_hook_run_id.has_value() && hc.hook_run_id == *async_hook_run_id) {
      saw_async_completed = true;
    }
  }
  CHECK(saw_async_completed);
}

TEST_CASE(
    "Hook user_prompt_submit: ClearQueuedPrompts discards input awaiting a "
    "hook without aborting the run") {
  using namespace hook_ups_test;

  UpsRig rig;
  const std::string started_marker = rig.root.Path() + "/steer-started";
  const std::string log_path = rig.root.Path() + "/deliveries.log";
  std::string body =
      "import json, sys, time\n"
      "o = json.loads(sys.stdin.read())\n"
      "with open('" +
      log_path +
      "', 'a') as f:\n"
      "    f.write(o['delivery'] + ':' + o['prompt'] + '\\n')\n"
      "if o['delivery'] == 'steer':\n"
      "    open('" +
      started_marker +
      "', 'w').write('1')\n"
      "    time.sleep(30)\n";
  const std::string script = pike::test::WriteHookTestScript(
      rig.root.Path(), "slow-steer-clear.py", body, /*python=*/true);
  rig.WriteUserHooks(
      {UpsHookJson("slow-steer-clear", script, R"({"timeout_ms":60000})")});
  rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                      TextTurn("completed without cleared steers")}});
  auto& coord = rig.C();
  EventLoop& loop = rig.loop;
  CHECK(coord
            .Submit(pike::session::SetQueueMode{
                .steering_mode = pike::config::QueueDeliveryMode::kAll})
            .has_value());

  std::optional<RunFinished> fin;
  auto rf_sub = OnPatch<RunFinished>(coord, [&](const auto& rf) { fin = rf; });
  auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer one",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer two",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
  });

  CHECK(coord.Submit(SubmitPrompt{.prompt = "initial"}).has_value());
  REQUIRE(PumpUntil(
      loop, [&] { return pike::test::HookFileExists(started_marker); }, 5s));
  sub.Reset();
  CHECK(coord.Snapshot().queued_prompts.empty());

  REQUIRE(coord.Submit(pike::session::ClearQueuedPrompts{}).has_value());
  REQUIRE(PumpUntil(loop, [&] { return fin.has_value(); }, 5s));
  rf_sub.Reset();

  CHECK(fin->outcome == RunOutcome::kCompleted);
  CHECK(coord.turn_settled());
  CHECK(coord.Snapshot().queued_prompts.empty());
  CHECK(CountUpsPromptRecords(coord.Snapshot()) == 1U);
  CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
          return u.text == "steer one";
        }) == nullptr);
  CHECK(FindRecord<UserPromptRecord>(coord.Snapshot(), [](const auto& u) {
          return u.text == "steer two";
        }) == nullptr);
  for (const auto& req : rig.models->Inference().RecordedRequests()) {
    for (const auto& m : req.messages) {
      CHECK(m.content.find("steer one") == std::string::npos);
      CHECK(m.content.find("steer two") == std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook user_prompt_submit: interrupt with clear_user_queue drops input "
    "awaiting a hook") {
  using namespace hook_ups_test;

  UpsRig rig;
  const std::string started_marker = rig.root.Path() + "/steer-started";
  std::string body =
      "import json, sys, time\n"
      "o = json.loads(sys.stdin.read())\n"
      "if o['delivery'] == 'steer':\n"
      "    open('" +
      started_marker +
      "', 'w').write('1')\n"
      "    time.sleep(30)\n";
  const std::string script = pike::test::WriteHookTestScript(
      rig.root.Path(), "slow-steer-int-clear.py", body, /*python=*/true);
  rig.WriteUserHooks(
      {UpsHookJson("slow-steer-int-clear", script, R"({"timeout_ms":60000})")});
  rig.Open({.turns = {ToolTurn({BashCall("c1", "true")}),
                      TextTurn("unused after abort")}});
  auto& coord = rig.C();
  EventLoop& loop = rig.loop;
  CHECK(coord
            .Submit(pike::session::SetQueueMode{
                .steering_mode = pike::config::QueueDeliveryMode::kAll})
            .has_value());

  std::optional<RunFinished> fin;
  auto rf_sub = OnPatch<RunFinished>(coord, [&](const auto& rf) { fin = rf; });
  auto sub = OnFirstPatch<pike::session::ToolStarted>(coord, [&] {
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer one",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
    CHECK(coord
              .Submit(SubmitPrompt{
                  .prompt = "steer two",
                  .delivery = pike::session::PromptDelivery::kSteer})
              .has_value());
  });

  CHECK(coord.Submit(SubmitPrompt{.prompt = "initial"}).has_value());
  REQUIRE(PumpUntil(
      loop, [&] { return pike::test::HookFileExists(started_marker); }, 5s));
  sub.Reset();
  CHECK(coord.Snapshot().queued_prompts.empty());

  REQUIRE(coord.Submit(pike::session::InterruptRun{.clear_user_queue = true})
              .has_value());
  REQUIRE(PumpUntil(loop, [&] { return fin.has_value(); }, 5s));
  rf_sub.Reset();

  CHECK(fin->outcome == RunOutcome::kAborted);
  CHECK(coord.turn_settled());
  CHECK(coord.Snapshot().queued_prompts.empty());
  CHECK(CountUpsPromptRecords(coord.Snapshot()) == 1U);
}
