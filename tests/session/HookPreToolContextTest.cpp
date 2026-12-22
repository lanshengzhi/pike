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
#include "pike/tools/HookRunner.hpp"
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

namespace hook_ctx_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::session::InteractionOpened;
using pike::session::ReadModelBase;
using pike::session::RunOutcome;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::tools::ExecutionPolicy;
using pike::tools::HookCompleted;
using pike::tools::PolicyDisposition;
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
        w.RawField(it.Key(), it.Value().AsRawJson());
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

const ToolExecutionRecord* MustTool(const ReadModelBase& snap,
                                    std::string_view call_id) {
  const auto* rec = FindToolRecord(snap, call_id);
  if (rec == nullptr) FAIL("missing ToolExecutionRecord");
  return rec;
}

const pike::session::SessionGenesisRecord* FindGenesisRec(
    const ReadModelBase& snap) {
  const auto* e = FindRecord<pike::session::SessionGenesisRecord>(
      snap, [](const auto&) { return true; });
  return (e != nullptr && e->record != nullptr)
             ? &std::get<pike::session::SessionGenesisRecord>(*e->record)
             : nullptr;
}

const pike::ai::ModelMessage* FindToolMessage(
    const pike::ai::InferenceRequest& req, std::string_view call_id) {
  for (const auto& m : req.messages) {
    if (m.role == pike::ai::MessageRole::kTool && m.tool_call_id == call_id) {
      return &m;
    }
  }
  return nullptr;
}

bool HasContextEntry(const HookCompleted& hc, std::string_view text) {
  for (const auto& e : hc.entries) {
    if (e.kind == "context" && e.text == text) return true;
  }
  return false;
}

struct ContextEnv {
  TempDir root{};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  ContextEnv() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  void WriteUserHooks(const std::vector<std::string>& entries) {
    WriteFileWithParents(cdir + "/hooks.json", HooksFileBody(entries));
  }

  void Open(pike::ai::MockScript script,
            ExecutionPolicy policy = ExecutionPolicy::FullAccess(),
            bool allow_interactions = true) {
    ToolPipeline::Config pc{};
    pc.workspace_root = ws;
    pc.artifacts_dir = root.Path() + "/artifacts";
    pc.selection.cli_tools = {"+codemode", "+tool_call", "+tool_search",
                              "+edit_many"};
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));

    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));
    pike::session::SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = std::move(policy);
    cfg.allow_interactions = allow_interactions;
    pike::config::ResourceLoaderOptions ro{};
    ro.cwd = ws;
    ro.config_dir = cdir;
    ro.project_trust_override = false;
    cfg.resources = ro;

    auto spec = SessionOpenSpec::InMemory("hook-context-inmem");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (!opened.has_value()) return;
    coord = std::move(*opened);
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
};

}  // namespace hook_ctx_test

TEST_CASE(
    "Hook pre_tool_use context: direct allow/pass attaches budgeted block "
    "adjacent to tool result without system_message leak") {
  using namespace hook_ctx_test;
  ContextEnv env;
  const std::string script = WriteHookScript(
      env.root.Path(), "ctx_pass.py",
      "echo '{\"decision\":\"pass\",\"additional_context\":"
      "\"CTX_DIRECT_RULE_42\",\"system_message\":\"USER_ONLY_NOTE_99\"}'\n",
      false);
  env.WriteUserHooks({HookJson("ctx-pass", script, "bash")});

  env.Open({.turns = {pike::test::ToolTurn(
                          {BashCall("b_ctx", "echo direct_tool_output")}),
                      pike::test::TextTurn("seen")}},
           ExecutionPolicy::FullAccess(), true);

  std::vector<HookCompleted> completed;
  auto sub = pike::test::OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& hc) { completed.push_back(hc); });
  StreamRecorder rec{env.C()};
  REQUIRE(env.SubmitSettled());
  VerifyPatchesMatchSnapshot(rec, env.C().Snapshot());

  REQUIRE(completed.size() == 1U);
  CHECK(HasContextEntry(completed[0], "CTX_DIRECT_RULE_42"));
  CHECK_FALSE(HasContextEntry(completed[0], "USER_ONLY_NOTE_99"));

  const auto* r = MustTool(env.C().Snapshot(), "b_ctx");
  if (r == nullptr) return;
  CHECK(r->success);
  CHECK(r->content.find("direct_tool_output") != std::string::npos);
  CHECK(
      r->content.find("<hook_context>\nCTX_DIRECT_RULE_42\n</hook_context>") !=
      std::string::npos);
  CHECK(r->content.find("USER_ONLY_NOTE_99") == std::string::npos);

  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(reqs.size() >= 2U);
  const auto* tm = FindToolMessage(reqs[1], "b_ctx");
  REQUIRE(tm != nullptr);
  if (tm != nullptr) {
    CHECK(tm->content == r->content);
    CHECK(tm->content.find("direct_tool_output") != std::string::npos);
    CHECK(tm->content.find("CTX_DIRECT_RULE_42") != std::string::npos);
    CHECK(tm->content.find("USER_ONLY_NOTE_99") == std::string::npos);
  }
  const auto* genesis = FindGenesisRec(env.C().Snapshot());
  REQUIRE(genesis != nullptr);
  if (genesis != nullptr) {
    CHECK(genesis->frozen_system_prompt.find("CTX_DIRECT_RULE_42") ==
          std::string::npos);
  }
}

TEST_CASE(
    "Hook pre_tool_use context: deny text, policy deny, and tool failure "
    "all carry context without batch skip") {
  using namespace hook_ctx_test;

  SUBCASE("hook deny retains earlier hooks and denying hook context") {
    ContextEnv env;
    const std::string s1 = WriteHookScript(
        env.root.Path(), "pre_ctx.py",
        "echo '{\"additional_context\":\"EARLY_CTX_BEFORE_DENY\"}'\n", false);
    const std::string s2 = WriteHookScript(
        env.root.Path(), "deny_ctx.py",
        "echo '{\"decision\":\"deny\",\"reason\":\"DENY_REASON_X\","
        "\"additional_context\":\"DENY_CTX_Y\"}'\n",
        false);
    env.WriteUserHooks(
        {HookJson("pre-ctx", s1, "write"), HookJson("deny-ctx", s2, "write")});

    const std::string denied_file = env.ws + "/denied_file";
    env.Open(
        {.turns =
             {
                 pike::test::ToolTurn({
                     MakeToolCall("b_den", "write",
                                  std::string{"{\"path\":"} +
                                      pike::json::QuoteString(denied_file) +
                                      ",\"content\":\"bad\"}"),
                     BashCall("b_sib2", "echo sibling_survived"),
                 }),
                 pike::test::TextTurn("ok"),
             }},
        ExecutionPolicy::FullAccess(), true);

    std::vector<HookCompleted> completed;
    auto sub = pike::test::OnPatch<HookCompleted>(
        env.C(), [&](const HookCompleted& hc) { completed.push_back(hc); });
    REQUIRE(env.SubmitSettled());

    CHECK_FALSE(FileExists(denied_file));
    REQUIRE(completed.size() == 2U);
    CHECK(HasContextEntry(completed[0], "EARLY_CTX_BEFORE_DENY"));
    CHECK(HasContextEntry(completed[1], "DENY_CTX_Y"));

    const auto* denied = MustTool(env.C().Snapshot(), "b_den");
    const auto* sib = MustTool(env.C().Snapshot(), "b_sib2");
    if (denied != nullptr && sib != nullptr) {
      CHECK_FALSE(denied->success);
      CHECK(denied->error_code == "PermissionDenied");
      CHECK(denied->content.find("DENY_REASON_X") != std::string::npos);
      CHECK(denied->content.find("EARLY_CTX_BEFORE_DENY") != std::string::npos);
      CHECK(denied->content.find("DENY_CTX_Y") != std::string::npos);
      CHECK(denied->content.find("<hook_context>") != std::string::npos);
      CHECK(sib->success);
      CHECK(sib->content.find("sibling_survived") != std::string::npos);
    }
  }

  SUBCASE("policy deny after pass hook keeps hook context on denial text") {
    ContextEnv env;
    const std::string s =
        WriteHookScript(env.root.Path(), "pol_ctx.sh",
                        "echo '{\"decision\":\"pass\",\"additional_context\":"
                        "\"CTX_ON_POLICY_DENY\"}'\n",
                        false);
    env.WriteUserHooks({HookJson("pol-ctx", s, "bash")});
    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.bash = PolicyDisposition::kDeny;
    env.Open({.turns = {pike::test::ToolTurn(
                            {BashCall("b_pd", "echo should_not_run")}),
                        pike::test::TextTurn("ok")}},
             policy, true);
    REQUIRE(env.SubmitSettled());
    const auto* r = MustTool(env.C().Snapshot(), "b_pd");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->content.find("denied by execution policy") != std::string::npos);
      CHECK(r->content.find("CTX_ON_POLICY_DENY") != std::string::npos);
    }
  }

  SUBCASE("tool body failure (success false) still carries context") {
    ContextEnv env;
    const std::string s = WriteHookScript(
        env.root.Path(), "fail_ctx.sh",
        "echo '{\"additional_context\":\"CTX_ON_TOOL_FAILURE\"}'\n", false);
    env.WriteUserHooks({HookJson("fail-ctx", s, "read")});
    env.Open({.turns = {pike::test::ToolTurn({MakeToolCall(
                            "r_fail", "read",
                            R"({"path":"no_such_file_xyz.txt"})")}),
                        pike::test::TextTurn("ok")}},
             ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled());
    const auto* r = MustTool(env.C().Snapshot(), "r_fail");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->content.find("CTX_ON_TOOL_FAILURE") != std::string::npos);
      CHECK(r->content.find("<hook_context>") != std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use context: tool_call route shows context on outer "
    "result") {
  using namespace hook_ctx_test;
  ContextEnv env;
  const std::string s = WriteHookScript(
      env.root.Path(), "tc_ctx.py",
      "import json,sys\no=json.loads(sys.stdin.read())\n"
      "assert o['route']=='tool_call'\n"
      "assert o['tool']['name']=='bash'\n"
      "print(json.dumps({'additional_context':'CTX_ON_TOOL_CALL_ROUTE'}))\n");
  env.WriteUserHooks({HookJson("tc-ctx", s, "bash")});

  env.Open(
      {.turns =
           {pike::test::ToolTurn({MakeToolCall(
                "tc_wrap_ctx", "tool_call",
                R"({"name":"bash","arguments":{"command":"echo tc_body_out"}})")}),
            pike::test::TextTurn("ok")}},
      ExecutionPolicy::FullAccess(), true);
  REQUIRE(env.SubmitSettled());
  const auto* r = MustTool(env.C().Snapshot(), "tc_wrap_ctx");
  if (r != nullptr) {
    CHECK(r->success);
    CHECK(r->content.find("tc_body_out") != std::string::npos);
    CHECK(r->content.find("CTX_ON_TOOL_CALL_ROUTE") != std::string::npos);
  }
  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(reqs.size() >= 2U);
  const auto* tm = FindToolMessage(reqs[1], "tc_wrap_ctx");
  REQUIRE(tm != nullptr);
  if (tm != nullptr) {
    CHECK(tm->content.find("CTX_ON_TOOL_CALL_ROUTE") != std::string::npos);
  }
}

TEST_CASE(
    "Hook pre_tool_use context: nested Script Execution contexts aggregate "
    "onto outer codemode without polluting inner results or later runs") {
  using namespace hook_ctx_test;
  SUBCASE("parallel nested bash contexts plus outer codemode own context") {
    ContextEnv env;
    const std::string s_inner = WriteHookScript(
        env.root.Path(), "nest_inner.py",
        "import json,sys\n"
        "o=json.loads(sys.stdin.read())\n"
        "cmd=o['tool']['arguments']['command']\n"
        "if 'inner_a' in cmd:\n"
        "    print(json.dumps({'additional_context':'NEST_CTX_ALPHA'}))\n"
        "elif 'inner_b' in cmd:\n"
        "    print(json.dumps({'additional_context':'NEST_CTX_BETA'}))\n",
        true);
    const std::string s_outer = WriteHookScript(
        env.root.Path(), "nest_outer.sh",
        "echo '{\"additional_context\":\"OUTER_CM_OWN_CTX\"}'\n", false);
    env.WriteUserHooks({HookJson("inner-hook", s_inner, "bash"),
                        HookJson("outer-cm-hook", s_outer, "codemode")});

    const std::string code1 =
        "const [ra, rb] = await Promise.all(["
        "tools.bash({command:'echo inner_a_body'}),"
        "tools.bash({command:'echo inner_b_body'})]);"
        "const oa = typeof ra === 'string' ? ra : ra.output;"
        "const ob = typeof rb === 'string' ? rb : rb.output;"
        "text('PARALLEL_DONE:' + oa.trim() + ':' + ob.trim());";
    const std::string code2 =
        "const r = await tools.bash({command:'echo later_inner_only'});"
        "const o = typeof r === 'string' ? r : r.output;"
        "text('LATER_DONE:' + o.trim());";

    env.Open({.turns = {pike::test::ToolTurn({CodemodeCall("cm_par", code1)}),
                        pike::test::TextTurn("turn1 done"),
                        pike::test::ToolTurn({CodemodeCall("cm_later", code2)}),
                        pike::test::TextTurn("turn2 done")}},
             ExecutionPolicy::FullAccess(), true);

    REQUIRE(env.SubmitSettled("first prompt"));
    const auto* cm1 = MustTool(env.C().Snapshot(), "cm_par");
    if (cm1 != nullptr) {
      CAPTURE(cm1->content);
      CHECK(cm1->success);
      CHECK(cm1->content.find("PARALLEL_DONE:inner_a_body:inner_b_body") !=
            std::string::npos);
      CHECK(cm1->content.find("NEST_CTX_ALPHA") != std::string::npos);
      CHECK(cm1->content.find("NEST_CTX_BETA") != std::string::npos);
      CHECK(cm1->content.find("OUTER_CM_OWN_CTX") != std::string::npos);
      CHECK(cm1->content.find("<hook_context>") != std::string::npos);
    }

    REQUIRE(env.SubmitSettled("second prompt"));
    const auto* cm2 = MustTool(env.C().Snapshot(), "cm_later");
    if (cm2 != nullptr) {
      CAPTURE(cm2->content);
      CHECK(cm2->success);
      CHECK(cm2->content.find("LATER_DONE:later_inner_only") !=
            std::string::npos);
      CHECK(cm2->content.find("NEST_CTX_ALPHA") == std::string::npos);
      CHECK(cm2->content.find("NEST_CTX_BETA") == std::string::npos);
      // Outer hook matches codemode on every outer call, inner hooks do not.
      CHECK(cm2->content.find("OUTER_CM_OWN_CTX") != std::string::npos);
    }

    // Model-visible outer codemode tool messages carry the aggregated blocks.
    const auto& reqs = env.models->Inference().RecordedRequests();
    bool saw_cm1_ctx_in_model = false;
    for (const auto& req : reqs) {
      const auto* tm = FindToolMessage(req, "cm_par");
      if (tm != nullptr &&
          tm->content.find("NEST_CTX_ALPHA") != std::string::npos &&
          tm->content.find("NEST_CTX_BETA") != std::string::npos) {
        saw_cm1_ctx_in_model = true;
      }
    }
    CHECK(saw_cm1_ctx_in_model);
  }

  SUBCASE("inner read tool result text seen by script stays unpolluted") {
    ContextEnv env;
    WriteFile(env.ws + "/nested_read.txt", "clean body line\n");
    const std::string s = WriteHookScript(
        env.root.Path(), "nest_read_ctx.sh",
        "echo '{\"additional_context\":\"READ_NESTED_HOOK_CTX\"}'\n", false);
    env.WriteUserHooks({HookJson("read-ctx", s, "read")});
    const std::string code =
        "const content = await tools.read({path:'nested_read.txt'});"
        "const txt = typeof content === 'string' ? content : "
        "JSON.stringify(content);"
        "const ok = txt.indexOf('clean body line') === 0 && "
        "txt.indexOf('<hook_context>') === -1;"
        "text('SCRIPT_CLEAN_OK=' + ok);"
        "text('SCRIPT_TXT=' + txt);";
    env.Open({.turns = {pike::test::ToolTurn({CodemodeCall("cm_read", code)}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled());
    const auto* cm = MustTool(env.C().Snapshot(), "cm_read");
    if (cm != nullptr) {
      CAPTURE(cm->content);
      CHECK(cm->success);
      CHECK(cm->content.find("SCRIPT_CLEAN_OK=true") != std::string::npos);
      CHECK(cm->content.find("READ_NESTED_HOOK_CTX") != std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use context: Output Spill end-to-end preview, verbatim "
    "recovery file, and 0 disables spill") {
  using namespace hook_ctx_test;
  const std::string full_expected = std::string{"HEAD_CTX_MARK\n"} +
                                    std::string(20000, 'x') + "\nTAIL_CTX_MARK";

  SUBCASE("limit 100 spills 20k context and injects budgeted preview") {
    ContextEnv env;
    const std::string py = WriteHookScript(
        env.root.Path(), "big_ctx.py",
        "import json\n"
        "ctx = 'HEAD_CTX_MARK\\n' + ('x'*20000) + '\\nTAIL_CTX_MARK'\n"
        "print(json.dumps({'additional_context': ctx}))\n");
    env.WriteUserHooks(
        {HookJson("big-ctx", py, "bash",
                  R"({"additional_context_limit":100,"timeout_ms":10000})")});

    env.Open(
        {.turns = {pike::test::ToolTurn({BashCall("b_spill", "echo body_out")}),
                   pike::test::TextTurn("ok")}},
        ExecutionPolicy::FullAccess(), true);

    std::vector<HookCompleted> completed;
    auto sub = pike::test::OnPatch<HookCompleted>(
        env.C(), [&](const HookCompleted& hc) { completed.push_back(hc); });
    REQUIRE(env.SubmitSettled());

    const auto* r = MustTool(env.C().Snapshot(), "b_spill");
    if (r == nullptr) return;
    CAPTURE(r->content.size());
    CHECK(r->success);
    CHECK(r->content.find("body_out") != std::string::npos);
    CHECK(r->content.find("HEAD_CTX_MARK") != std::string::npos);
    CHECK(r->content.find("TAIL_CTX_MARK") != std::string::npos);
    CHECK(r->content.find(std::string(2000, 'x')) == std::string::npos);
    CHECK(r->content.size() < 5000U);

    const std::size_t bs = r->content.find("<hook_context>\n");
    REQUIRE(bs != std::string::npos);
    const std::size_t be = bs != std::string::npos
                               ? r->content.find("\n</hook_context>", bs)
                               : std::string::npos;
    REQUIRE(be != std::string::npos);
    if (bs != std::string::npos && be != std::string::npos) {
      const std::string block = r->content.substr(
          bs, be - bs + std::string_view{"\n</hook_context>"}.size());
      // Budget includes the <hook_context> wrapper reserve.
      CHECK(block.size() <= 100U * 4U);
      CHECK((block.size() + 3U) / 4U <= 100U);

      const std::string needle = "full output in ";
      const std::size_t p = block.find(needle);
      REQUIRE(p != std::string::npos);
      const std::size_t start =
          p != std::string::npos ? p + needle.size() : std::string::npos;
      const std::size_t end = start != std::string::npos
                                  ? block.find(']', start)
                                  : std::string::npos;
      REQUIRE(end != std::string::npos);
      if (start != std::string::npos && end != std::string::npos) {
        const std::string spill_file = block.substr(start, end - start);
        CHECK(FileExists(spill_file));
        CHECK(ReadFile(spill_file) == full_expected);
      }
    }

    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].status == "completed");
    // HookCompleted context entry records the hook's emitted context text.
    CHECK(HasContextEntry(completed[0], full_expected));
  }

  SUBCASE("limit 0 disables spill and injects full 20k context inline") {
    ContextEnv env;
    const std::string py = WriteHookScript(
        env.root.Path(), "big_ctx0.py",
        "import json\n"
        "ctx = 'HEAD_CTX_MARK\\n' + ('x'*20000) + '\\nTAIL_CTX_MARK'\n"
        "print(json.dumps({'additional_context': ctx}))\n");
    env.WriteUserHooks(
        {HookJson("big-ctx0", py, "bash",
                  R"({"additional_context_limit":0,"timeout_ms":10000})")});

    env.Open({.turns = {pike::test::ToolTurn(
                            {BashCall("b_spill0", "echo body_out")}),
                        pike::test::TextTurn("ok")}},
             ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled());
    const auto* r = MustTool(env.C().Snapshot(), "b_spill0");
    if (r != nullptr) {
      CHECK(r->content.find(full_expected) != std::string::npos);
      CHECK(r->content.find("full output in") == std::string::npos);
    }
  }

  SUBCASE("each hook budgeted by its own additional_context_limit") {
    ContextEnv env;
    const std::string py0 =
        WriteHookScript(env.root.Path(), "perhook0.py",
                        "import json\n"
                        "ctx = 'KEEP_FULL_' + ('a'*20000)\n"
                        "print(json.dumps({'additional_context': ctx}))\n");
    const std::string py100 = WriteHookScript(
        env.root.Path(), "perhook100.py",
        "import json\n"
        "ctx = 'SPILL_ME_HEAD\\n' + ('b'*20000) + '\\nSPILL_ME_TAIL'\n"
        "print(json.dumps({'additional_context': ctx}))\n");
    env.WriteUserHooks(
        {HookJson("keep-full", py0, "bash",
                  R"({"additional_context_limit":0,"timeout_ms":10000})"),
         HookJson("spill-part", py100, "bash",
                  R"({"additional_context_limit":100,"timeout_ms":10000})")});
    env.Open(
        {.turns = {pike::test::ToolTurn({BashCall("b_mix", "echo mixed_body")}),
                   pike::test::TextTurn("ok")}},
        ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled());
    const auto* r = MustTool(env.C().Snapshot(), "b_mix");
    if (r != nullptr) {
      CAPTURE(r->content.size());
      CHECK(r->content.find(std::string(20000, 'a')) != std::string::npos);
      CHECK(r->content.find("SPILL_ME_HEAD") != std::string::npos);
      CHECK(r->content.find("SPILL_ME_TAIL") != std::string::npos);
      CHECK(r->content.find(std::string(20000, 'b')) == std::string::npos);
    }
  }

  SUBCASE("small context under default 2500 limit unchanged") {
    ContextEnv env;
    const std::string s = WriteHookScript(
        env.root.Path(), "small_ctx.sh",
        "echo '{\"additional_context\":\"SMALL_UNCHANGED_CTX\"}'\n", false);
    env.WriteUserHooks({HookJson("small-ctx", s, "bash")});
    env.Open({.turns = {pike::test::ToolTurn(
                            {BashCall("b_small", "echo small_body")}),
                        pike::test::TextTurn("ok")}},
             ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled());
    const auto* r = MustTool(env.C().Snapshot(), "b_small");
    if (r != nullptr) {
      CHECK(r->content.find(
                "<hook_context>\nSMALL_UNCHANGED_CTX\n</hook_context>") !=
            std::string::npos);
      CHECK(r->content.find("full output in") == std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use context: frozen Session Genesis and prior request "
    "messages stay byte-identical across turns (KV-cache monotonicity)") {
  using namespace hook_ctx_test;
  ContextEnv env;
  const std::string s = WriteHookScript(
      env.root.Path(), "mono_ctx.sh",
      "echo '{\"additional_context\":\"MONO_HOOK_CONTEXT_TURN1\"}'\n", false);
  env.WriteUserHooks({HookJson("mono-ctx", s, "bash")});

  env.Open({.turns = {pike::test::ToolTurn(
                          {BashCall("b_mono", "echo mono_tool_out")}),
                      pike::test::TextTurn("turn one reply"),
                      pike::test::TextTurn("turn two reply")}},
           ExecutionPolicy::FullAccess(), true);

  REQUIRE(env.SubmitSettled("prompt 1"));
  const auto* g_before = FindGenesisRec(env.C().Snapshot());
  REQUIRE(g_before != nullptr);
  const pike::session::SessionGenesisRecord frozen_genesis = *g_before;

  const auto& reqs1 = env.models->Inference().RecordedRequests();
  REQUIRE(reqs1.size() >= 2U);
  const pike::ai::InferenceRequest req0_copy = reqs1[0];
  const pike::ai::InferenceRequest req1_copy = reqs1[1];

  REQUIRE(env.SubmitSettled("prompt 2"));
  CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);

  const auto* g_after = FindGenesisRec(env.C().Snapshot());
  REQUIRE(g_after != nullptr);
  if (g_after != nullptr) {
    CHECK(*g_after == frozen_genesis);
  }

  const auto& reqs2 = env.models->Inference().RecordedRequests();
  REQUIRE(reqs2.size() > reqs1.size());
  for (std::size_t i = 0; i < reqs1.size(); ++i) {
    CHECK(reqs2[i].system == req0_copy.system);
    CHECK(reqs2[i].tools == req0_copy.tools);
    REQUIRE(reqs2[i].messages.size() >= req0_copy.messages.size());
    for (std::size_t j = 0; j < req0_copy.messages.size(); ++j) {
      CHECK(reqs2[i].messages[j] == req0_copy.messages[j]);
    }
  }
  CHECK(reqs2[1].messages.size() >= req1_copy.messages.size());
  for (std::size_t j = 0; j < req1_copy.messages.size(); ++j) {
    CHECK(reqs2[1].messages[j] == req1_copy.messages[j]);
  }

  // Adjacency: assistant tool call immediately followed by tool result
  // containing both the tool output and hook context.
  bool adjacency_verified = false;
  const auto& last_msgs = reqs2.back().messages;
  for (std::size_t i = 0; i + 1 < last_msgs.size(); ++i) {
    if (last_msgs[i].role == pike::ai::MessageRole::kAssistant &&
        last_msgs[i + 1].role == pike::ai::MessageRole::kTool &&
        last_msgs[i + 1].tool_call_id == "b_mono") {
      CHECK(last_msgs[i + 1].content.find("mono_tool_out") !=
            std::string::npos);
      CHECK(last_msgs[i + 1].content.find("MONO_HOOK_CONTEXT_TURN1") !=
            std::string::npos);
      adjacency_verified = true;
    }
  }
  CHECK(adjacency_verified);
}
