#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hook_rw_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::session::InteractionOpened;
using pike::session::PendingInteraction;
using pike::session::ReadModelBase;
using pike::session::ResolveInteraction;
using pike::session::RunOutcome;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::session::ToolApprovalInteraction;
using pike::session::ToolApprovalResolution;
using pike::session::ToolExecutionRecord;
using pike::tools::ExecutionPolicy;
using pike::tools::PolicyDisposition;
using pike::tools::ToolApprovalDecisionKind;
using pike::tools::ToolPipeline;

bool FileExists(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec);
}

std::string WriteHookScript(const std::string& dir, std::string_view name,
                            std::string_view body, bool python = true) {
  const std::string path = dir + "/" + std::string{name};
  std::string content = python ? "#!/usr/bin/env python3\n" : "#!/bin/sh\n";
  content.append(body);
  WriteFile(path, content);
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
  return path;
}

std::string HookJson(std::string_view name, const std::string& script,
                     std::string_view matcher = {},
                     std::string_view extra_fields = {}) {
  pike::json::Writer w;
  w.BeginObject();
  if (!name.empty()) w.Field("name", std::string{name});
  if (!matcher.empty()) w.Field("matcher", std::string{matcher});
  w.BeginArray("command");
  w.Elem(script);
  w.EndArray();
  if (!extra_fields.empty()) {
    auto extra = pike::json::ParseDoc(extra_fields);
    REQUIRE(extra.has_value());
    if (extra.has_value() && extra->Root().IsObject()) {
      auto it = extra->Root().ObjectIter();
      while (it.Next()) {
        w.RawField(std::string{it.Key()}, it.Value().AsRawJson());
      }
    }
  }
  w.EndObject();
  return w.Finish();
}

std::string HooksFileBody(const std::vector<std::string>& entries) {
  std::string out = "{\"hooks\":{\"pre_tool_use\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(entries[i]);
  }
  out.append("]}}");
  return out;
}

std::optional<std::string> JsonStringField(std::string_view json,
                                           std::string_view key) {
  auto doc = pike::json::ParseDoc(json);
  if (!doc.has_value() || !doc->Root().IsObject()) return std::nullopt;
  return std::string{doc->Root().GetString(key).value_or("")};
}

const ToolExecutionRecord* MustTool(const ReadModelBase& snap,
                                    std::string_view call_id) {
  const auto* rec = FindToolRecord(snap, call_id);
  if (rec == nullptr) FAIL("missing ToolExecutionRecord");
  return rec;
}

struct RewriteEnv {
  TempDir root{};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  RewriteEnv() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  std::string UserHooksPath() const { return cdir + "/hooks.json"; }

  void WriteUserHooks(const std::vector<std::string>& entries) {
    WriteFileWithParents(UserHooksPath(), HooksFileBody(entries));
  }

  void Open(pike::ai::MockScript script,
            ExecutionPolicy policy = ExecutionPolicy::FullAccess(),
            bool allow_interactions = true, bool persisted = false,
            std::function<void(ToolPipeline::Config&)> tune_pipe = {}) {
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pc.selection.cli_tools = {"+codemode", "+tool_call", "+tool_search",
                              "+edit_many"};
    if (tune_pipe) tune_pipe(pc);
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));

    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));
    auto cfg = MakeSessionConfig(policy, allow_interactions);

    auto spec = persisted ? SessionOpenSpec::New("hook-rewrite-persist",
                                                 root.Path() + "/sessions")
                          : SessionOpenSpec::InMemory("hook-rewrite-inmem");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (!opened.has_value()) return;
    coord = std::move(*opened);
  }

  [[nodiscard]] pike::session::SessionCoordinator::Config MakeSessionConfig(
      const ExecutionPolicy& policy, bool allow_interactions) const {
    pike::session::SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = policy;
    cfg.allow_interactions = allow_interactions;
    pike::config::ResourceLoaderOptions ro{};
    ro.cwd = ws;
    ro.config_dir = cdir;
    ro.project_trust_override = false;
    cfg.resources = ro;
    return cfg;
  }

  [[nodiscard]] SessionCoordinator& C() {
    if (coord == nullptr) FAIL("session not opened");
    return *coord;
  }

  bool SubmitSettled(std::string_view text = "go") {
    if (coord == nullptr) return false;
    if (!coord->Submit(SubmitPrompt{.prompt = std::string{text}}).has_value()) {
      return false;
    }
    return PumpUntil(loop, [&] { return coord->turn_settled(); }, 30s);
  }

  bool ApproveFirstOpen(
      ToolApprovalDecisionKind kind = ToolApprovalDecisionKind::kAccept) {
    const auto& pend = C().Snapshot().pending_interactions;
    if (pend.empty()) return false;
    const PendingInteraction pi = pend.front();
    return C()
        .Submit(ResolveInteraction{
            .interaction_id = pi.interaction_id,
            .resolution =
                ToolApprovalResolution{
                    .decision = {.kind = kind},
                },
        })
        .has_value();
  }
};

const pike::ai::ModelMessage* FindToolMessage(
    const pike::ai::InferenceRequest& req, std::string_view call_id) {
  for (const auto& m : req.messages) {
    if (m.role == pike::ai::MessageRole::kTool && m.tool_call_id == call_id) {
      return &m;
    }
  }
  return nullptr;
}

}  // namespace hook_rw_test

TEST_CASE(
    "Hook pre_tool_use rewrite: sequential updated_arguments chaining runs "
    "final args and persists them") {
  using namespace hook_rw_test;
  RewriteEnv env;
  const std::string observed_path = env.root.Path() + "/hook2-observed.txt";
  const std::string script1 =
      WriteHookScript(env.root.Path(), "chain1.py",
                      "import json,sys\n"
                      "o=json.loads(sys.stdin.read())\n"
                      "assert isinstance(o['tool']['arguments'], dict)\n"
                      "cmd=o['tool']['arguments']['command']\n"
                      "print(json.dumps({'decision':'pass','updated_arguments':"
                      "{'command': 'touch \"" +
                          env.ws + "/ran_step1\"'}}))\n");
  const std::string script2 = WriteHookScript(
      env.root.Path(), "chain2.py",
      "import json,sys\n"
      "o=json.loads(sys.stdin.read())\n"
      "cmd=o['tool']['arguments']['command']\n"
      "open('" +
          observed_path +
          "','w').write(cmd)\n"
          "print(json.dumps({'decision':'pass','updated_arguments':"
          "{'command': 'echo STEP2_RAN'}}))\n");
  env.WriteUserHooks(
      {HookJson("step1", script1, "bash"), HookJson("step2", script2, "bash")});

  env.Open({.turns = {pike::test::ToolTurn({BashCall(
                          "b_chain", "touch \"" + env.ws + "/ran_orig\"")}),
                      pike::test::TextTurn("done")}});

  StreamRecorder rec{env.C()};
  REQUIRE(env.SubmitSettled());
  CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
  VerifyPatchesMatchSnapshot(rec, env.C().Snapshot());

  CHECK(ReadFileOrEmpty(observed_path) == "touch \"" + env.ws + "/ran_step1\"");
  CHECK_FALSE(FileExists(env.ws + "/ran_orig"));
  CHECK_FALSE(FileExists(env.ws + "/ran_step1"));

  const auto* r = MustTool(env.C().Snapshot(), "b_chain");
  if (r == nullptr) return;
  CAPTURE(r->content);
  CHECK(r->success);
  CHECK(r->content.find("STEP2_RAN") != std::string::npos);
  const auto persisted_cmd = JsonStringField(r->arguments_json, "command");
  REQUIRE(persisted_cmd.has_value());
  CHECK(*persisted_cmd == "echo STEP2_RAN");

  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(reqs.size() >= 2U);
  const auto* tm = FindToolMessage(reqs.back(), "b_chain");
  REQUIRE(tm != nullptr);
  if (tm != nullptr) CHECK(tm->content.find("STEP2_RAN") != std::string::npos);
}

TEST_CASE(
    "Hook pre_tool_use rewrite: persisted ToolExecutionRecord arguments on "
    "disk match rewritten args") {
  using namespace hook_rw_test;
  RewriteEnv env;
  const std::string script =
      WriteHookScript(env.root.Path(), "disk_rw.py",
                      "import json,sys\n"
                      "sys.stdin.read()\n"
                      "print(json.dumps({'updated_arguments':"
                      "{'command':'echo DISK_PERSISTED_REWRITE'}}))\n");
  env.WriteUserHooks({HookJson("disk-rw", script, "bash")});

  env.Open({.turns = {pike::test::ToolTurn(
                          {BashCall("b_disk", "echo ORIG_SHOULD_NOT_RUN")}),
                      pike::test::TextTurn("ok")}},
           ExecutionPolicy::FullAccess(), true, /*persisted=*/true);
  REQUIRE(env.SubmitSettled());

  const std::string locator = env.C().Snapshot().session_locator;
  REQUIRE_FALSE(locator.empty());
  CHECK(FileExists(locator));
  const auto* live = MustTool(env.C().Snapshot(), "b_disk");
  if (live == nullptr) return;
  CHECK(live->success);

  env.coord.reset();
  {
    pike::session::SessionCoordinator::Config cfg2 =
        env.MakeSessionConfig(ExecutionPolicy::FullAccess(), true);
    auto spec = SessionOpenSpec::Open(locator, env.root.Path() + "/sessions");
    auto reopened = SessionCoordinator::Open(env.loop, *env.models, *env.pipe,
                                             std::move(cfg2), std::move(spec));
    REQUIRE(reopened.has_value());
    if (!reopened.has_value()) return;
    const auto* disk_rec = MustTool((*reopened)->Snapshot(), "b_disk");
    if (disk_rec != nullptr) {
      CHECK(disk_rec->success);
      CHECK(disk_rec->content.find("DISK_PERSISTED_REWRITE") !=
            std::string::npos);
      const auto cmd = JsonStringField(disk_rec->arguments_json, "command");
      REQUIRE(cmd.has_value());
      CHECK(*cmd == "echo DISK_PERSISTED_REWRITE");
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use rewrite: Execution Policy and Tool Approval evaluate "
    "rewritten target path") {
  using namespace hook_rw_test;
  RewriteEnv env;
  const std::string outside_dir = env.root.Path() + "/outside";
  CreateDirectories(outside_dir);
  const std::string rewritten_path = outside_dir + "/rewritten_out.txt";

  const std::string script = WriteHookScript(
      env.root.Path(), "rewrite_path.py",
      "import json,sys\n"
      "sys.stdin.read()\n"
      "print(json.dumps({'updated_arguments':"
      "{'path': '" +
          rewritten_path + "', 'content': 'FROM_REWRITTEN_PATH\\n'}}))\n");
  env.WriteUserHooks({HookJson("path-rw", script, "write")});

  // Under auto_accept_edits workspace write is auto-allowed; rewritten path
  // outside workspace turns edit_outside_workspace into `ask`.
  env.Open({.turns =
                {
                    pike::test::ToolTurn({MakeToolCall(
                        "w_out", "write",
                        R"({"path":"inside_orig.txt","content":"ORIG"})")}),
                    pike::test::TextTurn("done"),
                }},
           ExecutionPolicy::AutoAcceptEdits(), true, false);

  int opened_prompts = 0;
  std::vector<ToolApprovalInteraction> seen;
  auto sub = pike::test::OnPatch<InteractionOpened>(
      env.C(), [&](const InteractionOpened& io) {
        if (const auto* ti =
                std::get_if<ToolApprovalInteraction>(&io.interaction.payload)) {
          ++opened_prompts;
          seen.push_back(*ti);
        }
      });

  REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "write please"}).has_value());
  REQUIRE(PumpUntil(
      env.loop,
      [&] { return !env.C().Snapshot().pending_interactions.empty(); }, 15s));
  REQUIRE(opened_prompts == 1);
  REQUIRE(seen.size() == 1U);
  {
    const auto& req = seen[0].request;
    CHECK(req.tool_name == "write");
    CHECK(req.category == pike::tools::ToolCategory::kEditOutsideWorkspace);
    REQUIRE(req.target_paths.size() == 1U);
    std::error_code canon_ec;
    const std::string expected_canon =
        std::filesystem::weakly_canonical(rewritten_path, canon_ec).string();
    REQUIRE_FALSE(canon_ec);
    CHECK(req.target_paths[0] == expected_canon);
    const auto arg_path = JsonStringField(req.arguments_json, "path");
    REQUIRE(arg_path.has_value());
    CHECK(*arg_path == rewritten_path);
    const auto arg_content = JsonStringField(req.arguments_json, "content");
    REQUIRE(arg_content.has_value());
    CHECK(*arg_content == "FROM_REWRITTEN_PATH\n");
  }
  REQUIRE(env.ApproveFirstOpen());
  REQUIRE(PumpUntil(env.loop, [&] { return env.C().turn_settled(); }, 30s));
  CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);

  CHECK(ReadFileOrEmpty(rewritten_path) == "FROM_REWRITTEN_PATH\n");
  CHECK_FALSE(FileExists(env.ws + "/inside_orig.txt"));

  const auto* r = MustTool(env.C().Snapshot(), "w_out");
  if (r == nullptr) return;
  CHECK(r->success);
  const auto arg_path = JsonStringField(r->arguments_json, "path");
  REQUIRE(arg_path.has_value());
  CHECK(*arg_path == rewritten_path);
}

TEST_CASE(
    "Hook pre_tool_use rewrite: user allow and hook ask never override "
    "policy deny on rewritten args") {
  using namespace hook_rw_test;
  SUBCASE("user hook allow + policy deny outside workspace rewrite") {
    RewriteEnv env;
    const std::string outside_dir = env.root.Path() + "/denied_out";
    CreateDirectories(outside_dir);
    const std::string denied_target = outside_dir + "/never_written.txt";
    const std::string script = WriteHookScript(
        env.root.Path(), "allow_rw.py",
        "import json,sys\nsys.stdin.read()\n"
        "print(json.dumps({'decision':'allow','updated_arguments':"
        "{'path': '" +
            denied_target + "', 'content': 'x'}}))\n");
    env.WriteUserHooks({HookJson("allow-rw", script, "write")});

    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.edit_outside_workspace = PolicyDisposition::kDeny;
    int prompts = 0;
    env.Open({.turns = {pike::test::ToolTurn({MakeToolCall(
                            "w_deny", "write",
                            R"({"path":"orig_a.txt","content":"orig"})")}),
                        pike::test::TextTurn("done")}},
             policy, true, false);
    auto sub = pike::test::OnPatch<InteractionOpened>(
        env.C(), [&](const InteractionOpened&) { ++prompts; });
    REQUIRE(env.SubmitSettled());
    CHECK(prompts == 0);
    CHECK_FALSE(FileExists(denied_target));
    CHECK_FALSE(FileExists(env.ws + "/orig_a.txt"));
    const auto* r = MustTool(env.C().Snapshot(), "w_deny");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->error_code == "PermissionDenied");
      CHECK(r->content.find("denied by execution policy") != std::string::npos);
    }
  }

  SUBCASE("hook-forced ask on rewritten target still obeys policy deny") {
    RewriteEnv env;
    const std::string outside_dir = env.root.Path() + "/ask_denied_out";
    CreateDirectories(outside_dir);
    const std::string denied_target = outside_dir + "/ask_never.txt";
    const std::string script = WriteHookScript(
        env.root.Path(), "ask_rw.py",
        "import json,sys\nsys.stdin.read()\n"
        "print(json.dumps({'decision':'ask','reason':'review rewrite',"
        "'updated_arguments':{'path': '" +
            denied_target + "', 'content': 'x'}}))\n");
    env.WriteUserHooks({HookJson("ask-rw", script, "write")});

    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.edit_outside_workspace = PolicyDisposition::kDeny;
    env.Open({.turns = {pike::test::ToolTurn({MakeToolCall(
                            "w_askd", "write",
                            R"({"path":"orig_ask.txt","content":"orig"})")}),
                        pike::test::TextTurn("done")}},
             policy, true, false);
    int prompts = 0;
    auto sub = pike::test::OnPatch<InteractionOpened>(
        env.C(), [&](const InteractionOpened&) { ++prompts; });
    REQUIRE(env.SubmitSettled());
    CHECK(prompts == 0);
    CHECK_FALSE(FileExists(denied_target));
    CHECK_FALSE(FileExists(env.ws + "/orig_ask.txt"));
    const auto* r = MustTool(env.C().Snapshot(), "w_askd");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->error_code == "PermissionDenied");
    }
  }

  SUBCASE("bash command rewrite still subject to policy deny on bash") {
    RewriteEnv env;
    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.bash = PolicyDisposition::kDeny;
    const std::string script =
        WriteHookScript(env.root.Path(), "bash_rw.py",
                        "echo '{\"decision\":\"allow\",\"updated_arguments\":"
                        "{\"command\":\"touch DENIED_BASH_MARK\"}}'\n",
                        false);
    env.WriteUserHooks({HookJson("bash-allow-rw", script, "bash")});
    env.Open({.turns = {pike::test::ToolTurn({BashCall("b_pol", "echo safe")}),
                        pike::test::TextTurn("done")}},
             policy, true, false);
    REQUIRE(env.SubmitSettled());
    CHECK_FALSE(FileExists(env.ws + "/DENIED_BASH_MARK"));
    const auto* r = MustTool(env.C().Snapshot(), "b_pol");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->error_code == "PermissionDenied");
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use rewrite: fail-closed on schema-invalid rewritten "
    "arguments without prompt, original run, or batch skip") {
  using namespace hook_rw_test;
  SUBCASE("bash command wrong type + hook ask does not prompt") {
    RewriteEnv env;
    const std::string script =
        WriteHookScript(env.root.Path(), "bad_schema.py",
                        "echo '{\"decision\":\"ask\","
                        "\"updated_arguments\":{\"command\":12345}}'\n",
                        false);
    env.WriteUserHooks({HookJson("bad-schema", script, "bash")});

    const std::string orig_side = env.ws + "/orig_side";
    env.Open({.turns =
                  {
                      pike::test::ToolTurn({
                          BashCall("b_bad", "touch \"" + orig_side + "\""),
                          MakeToolCall(
                              "w_sib", "write",
                              R"({"path":"sib_ran.txt","content":"sib_ok"})"),
                      }),
                      pike::test::TextTurn("recovered"),
                  }},
             ExecutionPolicy::FullAccess(), true, false);

    int prompts = 0;
    auto sub = pike::test::OnPatch<InteractionOpened>(
        env.C(), [&](const InteractionOpened&) { ++prompts; });
    REQUIRE(env.SubmitSettled());
    CHECK(prompts == 0);
    CHECK_FALSE(FileExists(orig_side));
    CHECK(ReadFileOrEmpty(env.ws + "/sib_ran.txt") == "sib_ok");

    const auto* bad = MustTool(env.C().Snapshot(), "b_bad");
    const auto* sib = MustTool(env.C().Snapshot(), "w_sib");
    if (bad != nullptr && sib != nullptr) {
      CHECK_FALSE(bad->success);
      CHECK(bad->error_code == "ToolValidationFailed");
      CHECK(bad->content.find("pre_tool_use") != std::string::npos);
      CHECK(bad->error_message.find("pre_tool_use updated_arguments") !=
            std::string::npos);
      CHECK(sib->success);
    }
  }

  SUBCASE("read limit wrong type fails schema revalidation") {
    RewriteEnv env;
    WriteFile(env.ws + "/real.txt", "hello file\n");
    const std::string script = WriteHookScript(
        env.root.Path(), "bad_read.py",
        "echo '{\"updated_arguments\":"
        "{\"path\":\"real.txt\",\"limit\":\"not_a_number\"}}'\n",
        false);
    env.WriteUserHooks({HookJson("bad-read", script, "read")});
    env.Open({.turns = {pike::test::ToolTurn({MakeToolCall(
                            "r_bad", "read", R"({"path":"real.txt"})")}),
                        pike::test::TextTurn("ok")}},
             ExecutionPolicy::FullAccess(), true, false);
    REQUIRE(env.SubmitSettled());
    const auto* r = MustTool(env.C().Snapshot(), "r_bad");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->error_code == "ToolValidationFailed");
      CHECK(r->arguments_json.find("not_a_number") != std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use rewrite: fail-closed on target resolution failure "
    "and fresh read_many target re-resolution") {
  using namespace hook_rw_test;
  SUBCASE("write path rewritten to existing directory fails resolution") {
    RewriteEnv env;
    CreateDirectories(env.ws + "/adir");
    const std::string script =
        WriteHookScript(env.root.Path(), "dir_rw.py",
                        "echo '{\"decision\":\"allow\",\"updated_arguments\":"
                        "{\"path\":\"adir\",\"content\":\"NOPE\"}}'\n",
                        false);
    env.WriteUserHooks({HookJson("dir-rw", script, "write")});

    env.Open({.turns =
                  {
                      pike::test::ToolTurn({
                          MakeToolCall(
                              "w_dir", "write",
                              R"({"path":"orig_target.txt","content":"O"})"),
                          BashCall("b_ok", "echo sibling_ok"),
                      }),
                      pike::test::TextTurn("done"),
                  }},
             ExecutionPolicy::FullAccess(), true, false);
    int prompts = 0;
    auto sub = pike::test::OnPatch<InteractionOpened>(
        env.C(), [&](const InteractionOpened&) { ++prompts; });
    REQUIRE(env.SubmitSettled());

    CHECK(prompts == 0);
    CHECK_FALSE(FileExists(env.ws + "/orig_target.txt"));
    const auto* bad = MustTool(env.C().Snapshot(), "w_dir");
    const auto* sib = MustTool(env.C().Snapshot(), "b_ok");
    if (bad != nullptr && sib != nullptr) {
      CHECK_FALSE(bad->success);
      CHECK(bad->error_code == "InvalidArgument");
      CHECK(bad->content.find("not a regular file") != std::string::npos);
      CHECK(bad->error_message.find("target resolution") != std::string::npos);
      CHECK(sib->success);
    }
  }

  SUBCASE("read_many rewritten paths do not keep stale resolved paths") {
    RewriteEnv env;
    WriteFile(env.ws + "/f1.txt", "FIRST_FILE_BODY_999\n");
    WriteFile(env.ws + "/f2.txt", "SECOND_FILE_BODY_123\n");
    const std::string script = WriteHookScript(env.root.Path(), "rm_rw.py",
                                               "echo '{\"updated_arguments\":"
                                               "{\"paths\":[\"f2.txt\"]}}'\n",
                                               false);
    env.WriteUserHooks({HookJson("rm-rw", script, "read_many")});

    const std::string code =
        "const r = await tools.read_many({paths:['f1.txt']});"
        "text(JSON.stringify(r));";
    env.Open({.turns = {pike::test::ToolTurn({CodemodeCall("cm_rm", code)}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::FullAccess(), true, false);
    REQUIRE(env.SubmitSettled());
    const auto* cm = MustTool(env.C().Snapshot(), "cm_rm");
    if (cm != nullptr) {
      CAPTURE(cm->content);
      CHECK(cm->success);
      CHECK(cm->content.find("SECOND_FILE_BODY_123") != std::string::npos);
      CHECK(cm->content.find("FIRST_FILE_BODY_999") == std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use rewrite: tool_call route updated_arguments reflects "
    "final args and non-object updated_arguments obeys on_error") {
  using namespace hook_rw_test;
  SUBCASE("tool_call route executes and persists rewritten inner args") {
    RewriteEnv env;
    const std::string script =
        WriteHookScript(env.root.Path(), "tc_rw.py",
                        "echo '{\"updated_arguments\":"
                        "{\"command\":\"echo TC_REWRITTEN_OK\"}}'\n",
                        false);
    env.WriteUserHooks({HookJson("tc-rw", script, "bash")});
    env.Open(
        {.turns =
             {pike::test::ToolTurn({MakeToolCall(
                  "tc_rw1", "tool_call",
                  R"({"name":"bash","arguments":{"command":"echo TC_ORIG"}})")}),
              pike::test::TextTurn("done")}},
        ExecutionPolicy::FullAccess(), true, false);
    REQUIRE(env.SubmitSettled());
    const auto* r = MustTool(env.C().Snapshot(), "tc_rw1");
    if (r != nullptr) {
      CHECK(r->success);
      CHECK(r->content.find("TC_REWRITTEN_OK") != std::string::npos);
      CHECK(r->arguments_json.find("TC_REWRITTEN_OK") != std::string::npos);
      CHECK(r->arguments_json.find("TC_ORIG") == std::string::npos);
    }
  }

  SUBCASE("non-object updated_arguments is hook_error governed by on_error") {
    // on_error default warn -> pass -> original command runs.
    {
      RewriteEnv env;
      const std::string s = WriteHookScript(
          env.root.Path(), "nonobj_warn.py",
          "echo '{\"updated_arguments\":\"not-an-object\"}'\n", false);
      env.WriteUserHooks({HookJson("nonobj-warn", s, "bash")});
      env.Open({.turns = {pike::test::ToolTurn(
                              {BashCall("b_w", "echo NONOBJ_ORIG")}),
                          pike::test::TextTurn("done")}},
               ExecutionPolicy::FullAccess(), true, false);
      REQUIRE(env.SubmitSettled());
      const auto* r = MustTool(env.C().Snapshot(), "b_w");
      if (r != nullptr) {
        CHECK(r->success);
        CHECK(r->content.find("NONOBJ_ORIG") != std::string::npos);
      }
    }
    // on_error deny -> blocks call fail-closed.
    {
      RewriteEnv env;
      const std::string s =
          WriteHookScript(env.root.Path(), "nonobj_deny.py",
                          "echo '{\"updated_arguments\":[1,2]}'\n", false);
      env.WriteUserHooks(
          {HookJson("nonobj-deny", s, "bash", R"({"on_error":"deny"})")});
      const std::string mark = env.ws + "/nonobj_deny_ran";
      env.Open({.turns = {pike::test::ToolTurn(
                              {BashCall("b_d", "touch \"" + mark + "\"")}),
                          pike::test::TextTurn("done")}},
               ExecutionPolicy::FullAccess(), true, false);
      REQUIRE(env.SubmitSettled());
      CHECK_FALSE(FileExists(mark));
      const auto* r = MustTool(env.C().Snapshot(), "b_d");
      if (r != nullptr) {
        CHECK_FALSE(r->success);
        CHECK(r->error_code == "PermissionDenied");
      }
    }
  }
}
