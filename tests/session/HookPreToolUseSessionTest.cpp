#include "HookTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/HookRunner.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hook_gate_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::ai::ToolCall;
using pike::session::InteractionOpened;
using pike::session::PendingInteraction;
using pike::session::ReadModelBase;
using pike::session::ResolveInteraction;
using pike::session::RunOutcome;
using pike::session::SessionCoordinator;
using pike::session::SetProjectTrust;
using pike::session::SubmitPrompt;
using pike::session::ToolApprovalInteraction;
using pike::session::ToolApprovalResolution;
using pike::session::ToolExecutionRecord;
using pike::tools::ExecutionPolicy;
using pike::tools::HookCompleted;
using pike::tools::HookStarted;
using pike::tools::PolicyDisposition;
using pike::tools::ToolApprovalDecisionKind;
using pike::tools::ToolPipeline;

struct HookEnv {
  TempDir root{};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  HookEnv() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  std::string UserHooksPath() const { return cdir + "/hooks.json"; }
  std::string ProjectHooksPath() const { return ws + "/.pike/hooks.json"; }

  void WriteUserHooks(const std::vector<std::string>& entries) {
    WriteFileWithParents(UserHooksPath(),
                         pike::test::HookConfigFileBody(entries));
  }
  void WriteUserHooksRaw(std::string_view raw) {
    WriteFileWithParents(UserHooksPath(), std::string{raw});
  }
  void WriteProjectHooks(const std::vector<std::string>& entries) {
    WriteFileWithParents(ProjectHooksPath(),
                         pike::test::HookConfigFileBody(entries));
  }

  void Open(pike::ai::MockScript script, ExecutionPolicy policy = {},
            bool allow_interactions = true,
            std::optional<bool> project_trust = std::nullopt,
            std::function<void(ToolPipeline::Config&)> tune_pipe = {}) {
    ExecutionPolicy effective_policy = std::move(policy);
    if (effective_policy.preset.empty() &&
        effective_policy.extra_roots.empty() &&
        effective_policy.tool_rules.empty() &&
        effective_policy.bash == PolicyDisposition::kAllow) {
      effective_policy = ExecutionPolicy::FullAccess();
    }
    auto pc = pike::test::MakeHookToolPipelineConfig(ws);
    if (tune_pipe) tune_pipe(pc);
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));

    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));
    auto cfg =
        pike::test::MakeHookSessionConfig(ws, cdir, std::move(effective_policy),
                                          allow_interactions, project_trust);

    auto spec = pike::session::SessionOpenSpec::InMemory("hook-session");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (!opened.has_value()) return;
    coord = std::move(*opened);
  }

  [[nodiscard]] SessionCoordinator& C() {
    if (coord == nullptr) FAIL("HookEnv session not opened");
    return *coord;
  }

  bool SubmitAndSettle(std::string_view text = "go") {
    return pike::test::SubmitHookPromptAndWait(loop, coord.get(), text);
  }
};

std::optional<PendingInteraction> FirstOpenApproval(SessionCoordinator& c) {
  if (c.Snapshot().pending_interactions.empty()) return std::nullopt;
  return c.Snapshot().pending_interactions.front();
}

pike::Result<void> ResolveApproval(SessionCoordinator& c,
                                   const PendingInteraction& pi,
                                   ToolApprovalDecisionKind kind,
                                   std::string feedback = {}) {
  return c.Submit(ResolveInteraction{
      .interaction_id = pi.interaction_id,
      .resolution =
          ToolApprovalResolution{
              .decision = {.kind = kind, .feedback = std::move(feedback)},
          },
  });
}

std::vector<const pike::json::Value*> ParseJsonLinesVec(
    const std::string& text, std::vector<pike::json::Value>& storage) {
  storage.clear();
  std::vector<const pike::json::Value*> out;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string line = text.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (pike::TrimAscii(line).empty()) continue;
    auto v = pike::json::Parse(line);
    if (v.has_value()) {
      storage.push_back(std::move(*v));
    }
  }
  out.reserve(storage.size());
  for (const auto& v : storage) out.push_back(&v);
  return out;
}

std::string ValueStr(const pike::json::Value& obj, std::string_view key) {
  const auto* v = obj.Find(key);
  if (v == nullptr) return {};
  const auto* s = v->AsString();
  return s != nullptr ? *s : std::string{};
}

}  // namespace hook_gate_test

TEST_CASE(
    "Hook pre_tool_use: routes, real tool names, route field, and tool "
    "object") {
  using namespace hook_gate_test;

  SUBCASE(
      "direct, tool_call, nested codemode script, tool_search, and outer "
      "codemode") {
    HookEnv env;
    const std::string log_path = env.root.Path() + "/hook-inputs.jsonl";
    const std::string script = pike::test::WriteHookTestScript(
        env.root.Path(), "log_hook.sh",
        "cat >> \"" + log_path + "\"\nexit 0\n");
    auto hk = pike::json::Parse(
        pike::test::BuildHookJsonConfig("log-all", script, "*"));
    REQUIRE(hk.has_value());
    // Write hook with env LOG_FILE instead of shell interpolation check.
    pike::json::Writer w;
    w.BeginObject();
    w.Field("name", "log-all");
    w.StrArrayField("match", std::vector<std::string>{"*"});
    w.BeginArray("command");
    w.Elem(script);
    w.EndArray();
    w.BeginObject("env");
    w.Field("UNUSED", "1");
    w.EndObject();
    w.EndObject();
    env.WriteUserHooksRaw(pike::test::HookConfigFileBody({w.Finish()}));

    const std::string cm_code =
        "const r = await tools.bash({command:'echo nested-script-ok'});"
        "text(typeof r === 'string' ? r : (r.output || JSON.stringify(r)));";
    env.Open(
        {.turns =
             {
                 pike::test::ToolTurn({
                     BashCall("b_direct", "echo direct-ok"),
                     MakeToolCall(
                         "b_tc", "tool_call",
                         R"({"name":"bash","arguments":{"command":"echo tc-ok"}})"),
                     MakeToolCall("ts1", "tool_search", R"({"query":"read"})"),
                     CodemodeCall("cm_outer", cm_code),
                 }),
                 pike::test::TextTurn("all routes done"),
             }},
        ExecutionPolicy::FullAccess(), true, true);

    StreamRecorder rec{env.C()};
    auto started_sub =
        pike::test::OnPatch<HookStarted>(env.C(), [](const HookStarted&) {});
    auto completed_sub = pike::test::OnPatch<HookCompleted>(
        env.C(), [](const HookCompleted&) {});
    (void)started_sub;
    (void)completed_sub;

    REQUIRE(env.SubmitAndSettle("run all routes"));
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    VerifyPatchesMatchSnapshot(rec, env.C().Snapshot());

    std::vector<pike::json::Value> vals;
    const auto lines = ParseJsonLinesVec(ReadFileOrEmpty(log_path), vals);
    // Expect: b_direct (bash direct), b_tc (bash tool_call), ts1 (tool_search),
    // cm_outer (codemode direct), nested bash (script) = 5 hook invocations.
    REQUIRE(lines.size() == 5U);

    bool saw_direct_bash = false, saw_tc_bash = false, saw_script_bash = false;
    bool saw_tool_search = false, saw_outer_codemode = false;
    std::string turn_id_seen;
    for (const auto* v : lines) {
      CHECK(ValueStr(*v, "event") == "pre_tool_use");
      CHECK(ValueStr(*v, "session_id") == env.C().Snapshot().session_id);
      CHECK(!ValueStr(*v, "turn_id").empty());
      if (turn_id_seen.empty()) turn_id_seen = ValueStr(*v, "turn_id");
      CHECK(ValueStr(*v, "turn_id") == turn_id_seen);
      CHECK(ValueStr(*v, "execution_policy") == "full_access");
      const auto* tool = v->Find("tool");
      REQUIRE(tool != nullptr);
      if (tool == nullptr) continue;
      const std::string name = ValueStr(*tool, "name");
      const std::string route = ValueStr(*v, "route");
      const std::string tid = ValueStr(*v, "tool_call_id");
      if (name == "bash" && route == "direct" && tid == "b_direct") {
        saw_direct_bash = true;
        CHECK(ValueStr(*v, "tool_call_id") == "b_direct");
      } else if (name == "bash" && route == "tool_call" && tid == "b_tc") {
        saw_tc_bash = true;
        const auto* args = tool->Find("arguments");
        REQUIRE(args != nullptr);
        if (args != nullptr) {
          CHECK(ValueStr(*args, "command") == "echo tc-ok");
        }
      } else if (name == "bash" && route == "script") {
        saw_script_bash = true;
        CHECK(ValueStr(*v, "parent_tool_call_id") == "cm_outer");
      } else if (name == "tool_search") {
        saw_tool_search = true;
        CHECK(route == "direct");
      } else if (name == "codemode") {
        saw_outer_codemode = true;
        CHECK(route == "direct");
      }
    }
    CHECK(saw_direct_bash);
    CHECK(saw_tc_bash);
    CHECK(saw_script_bash);
    CHECK(saw_tool_search);
    CHECK(saw_outer_codemode);

    // Nested bash executed with its script result; direct bash succeeded.
    const auto* r_direct =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_direct");
    const auto* r_tc =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_tc");
    const auto* r_cm =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_outer");
    if (r_direct != nullptr && r_tc != nullptr && r_cm != nullptr) {
      CHECK(r_direct->success);
      CHECK(r_tc->success);
      CHECK(r_cm->success);
      CHECK(r_cm->content.find("nested-script-ok") != std::string::npos);
    }
  }

  SUBCASE("a mixed batch runs each matching write guard once") {
    HookEnv env;
    const std::string marker = env.root.Path() + "/guarded";
    const auto script = pike::test::WriteHookTestScript(
        env.root.Path(), "write-guard.sh",
        "echo hit >> '" + marker + "'\nexit 1\n");
    env.WriteUserHooks({pike::test::BuildHookJsonConfig(
        "mixed-batch", script, "edit|write|edit_many")});
    WriteFile(env.ws + "/existing", "before\n");
    const std::string code =
        "await tools.edit_many({files:[{path:'new',content:'created'},"
        "{path:'existing',edits:[{old_text:'before',new_text:'after'}]}]});";
    env.Open({.turns = {pike::test::ToolTurn({CodemodeCall("mixed", code)}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::FullAccess(), true, false);
    REQUIRE(env.SubmitAndSettle());
    CHECK(ReadFileOrEmpty(marker) == "hit\n");
    CHECK_FALSE(pike::test::HookFileExists(env.ws + "/new"));
    CHECK(ReadFileOrEmpty(env.ws + "/existing") == "before\n");
  }

  SUBCASE("matcher 'edit' matches the partial batch and unwrapped tool_call") {
    HookEnv env;
    const std::string mark = env.root.Path() + "/edit-hook-ran";
    const std::string py_script = pike::test::WriteHookTestScript(
        env.root.Path(), "edit_match.py",
        "import json,sys\n"
        "o=json.loads(sys.stdin.read())\n"
        "with open('" +
            mark +
            "','a') as f:\n"
            "    f.write(o['tool']['name'] + ':' + o['route'] + ':' + "
            "json.dumps(o['tool']['read_only']) + '\\n')\n",
        true);
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("edit-only", py_script, "edit")});
    WriteFile(env.ws + "/f.txt", "alpha\n");

    const std::string many_code =
        "const r = await tools.edit_many({files:[{path:'f.txt',"
        "edits:[{old_text:'alpha',new_text:'beta'}]}]});"
        "text('many-ok');";
    env.Open(
        {.turns =
             {
                 pike::test::ToolTurn({
                     CodemodeCall("cm_many", many_code),
                     MakeToolCall(
                         "m2", "tool_call",
                         R"({"name":"edit","arguments":{"path":"f.txt","edits":[{"old_text":"beta","new_text":"gamma"}]}})"),
                 }),
                 pike::test::TextTurn("edits done"),
             }},
        ExecutionPolicy::FullAccess(), true, true);

    REQUIRE(env.SubmitAndSettle("edit calls"));
    CHECK(ReadFileOrEmpty(mark) ==
          "edit_many:script:false\nedit:tool_call:false\n");
    const auto* r_cm =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_many");
    const auto* r_edit =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "m2");
    if (r_cm != nullptr && r_edit != nullptr) {
      CAPTURE(r_cm->content);
      CAPTURE(r_edit->content);
      CHECK(r_cm->success);
      CHECK(r_edit->success);
    }
    CHECK(ReadFileOrEmpty(env.ws + "/f.txt") == "gamma\n");
  }
}

TEST_CASE("Hook pre_tool_use: trust-scoped folding with Execution Policy") {
  using namespace hook_gate_test;

  SUBCASE("user allow auto-approves policy ask (auto_accept_edits bash)") {
    HookEnv env;
    const std::string s = pike::test::WriteHookTestScript(
        env.root.Path(), "allow.sh",
        "echo '{\"decision\":\"allow\",\"reason\":\"safe\"}'\n");
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("auto-allow", s, "bash")});

    env.Open({.turns = {pike::test::ToolTurn({BashCall("b1", "echo hi")}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::AutoAcceptEdits(), true, false);
    int prompts = 0;
    auto sub = pike::test::OnPatch<InteractionOpened>(
        env.C(), [&](const InteractionOpened&) { ++prompts; });
    REQUIRE(env.SubmitAndSettle());
    CHECK(prompts == 0);
    const auto* r = pike::test::MustHookToolRecord(env.C().Snapshot(), "b1");
    if (r != nullptr) CHECK(r->success);
  }

  SUBCASE("user allow never overrides policy deny") {
    HookEnv env;
    const std::string s = pike::test::WriteHookTestScript(
        env.root.Path(), "allow.sh",
        "echo '{\"decision\":\"allow\",\"reason\":\"allow\"}'\n");
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("auto-allow", s, "bash")});

    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.bash = PolicyDisposition::kDeny;
    const std::string target = env.ws + "/should_not_exist.txt";
    env.Open(
        {
            .turns = {pike::test::ToolTurn(
                          {BashCall("b1", "echo x > " + target)}),
                      pike::test::TextTurn("done")},
        },
        policy, true, false);
    int prompts = 0;
    auto sub = pike::test::OnPatch<InteractionOpened>(
        env.C(), [&](const InteractionOpened&) { ++prompts; });
    REQUIRE(env.SubmitAndSettle());
    CHECK(prompts == 0);
    CHECK_FALSE(pike::test::HookFileExists(target));
    const auto* r = pike::test::MustHookToolRecord(env.C().Snapshot(), "b1");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->error_code == "PermissionDenied");
      CHECK(r->content.find("denied by execution policy") != std::string::npos);
    }
  }

  SUBCASE(
      "project allow downgrades to pass under policy ask; untrusted "
      "project hooks never run") {
    // Untrusted project first: deny hook must NOT run.
    {
      HookEnv env;
      const std::string mark = env.root.Path() + "/proj-untrusted-ran";
      const std::string s = pike::test::WriteHookTestScript(
          env.root.Path(), "proj_deny.sh",
          "touch \"" + mark + "\"\necho '{\"decision\":\"deny\"}'\n");
      env.WriteProjectHooks(
          {pike::test::BuildHookJsonConfig("proj-deny", s, "bash")});
      env.Open({.turns = {pike::test::ToolTurn({BashCall("b1", "echo ok")}),
                          pike::test::TextTurn("done")}},
               ExecutionPolicy::FullAccess(), true, false);
      REQUIRE(env.SubmitAndSettle());
      CHECK_FALSE(pike::test::HookFileExists(mark));
      const auto* r = pike::test::MustHookToolRecord(env.C().Snapshot(), "b1");
      if (r != nullptr) CHECK(r->success);
    }

    // Trusted project allow downgrades to pass: policy ask STILL prompts.
    {
      HookEnv env;
      const std::string s = pike::test::WriteHookTestScript(
          env.root.Path(), "proj_allow.sh",
          "echo '{\"decision\":\"allow\",\"reason\":\"project allow\"}'\n");
      env.WriteProjectHooks(
          {pike::test::BuildHookJsonConfig("proj-allow", s, "bash")});
      env.Open({.turns = {pike::test::ToolTurn({BashCall("b1", "echo ok")}),
                          pike::test::TextTurn("done")}},
               ExecutionPolicy::AutoAcceptEdits(), true, true);

      REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "go"}).has_value());
      REQUIRE(pike::test::PumpUntil(env.loop, [&] {
        return !env.C().Snapshot().pending_interactions.empty();
      }));
      const auto pi = FirstOpenApproval(env.C());
      REQUIRE(pi.has_value());
      if (pi.has_value()) {
        const auto& ta = std::get<ToolApprovalInteraction>(pi->payload);
        CHECK_FALSE(ta.request.hook_forced);
        REQUIRE(ResolveApproval(env.C(), *pi, ToolApprovalDecisionKind::kAccept)
                    .has_value());
      }
      REQUIRE(pike::test::PumpUntil(
          env.loop, [&] { return env.C().turn_settled(); }, 15s));
      CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
      const auto* r = pike::test::MustHookToolRecord(env.C().Snapshot(), "b1");
      if (r != nullptr) CHECK(r->success);
    }
  }

  SUBCASE(
      "deny short-circuits remaining hooks and denies only target call "
      "in parallel batch") {
    HookEnv env;
    const std::string m1 = env.root.Path() + "/first-ran";
    const std::string m2 = env.root.Path() + "/second-ran";
    const std::string s1 = pike::test::WriteHookTestScript(
        env.root.Path(), "deny1.sh",
        "touch \"" + m1 +
            "\"\n"
            "echo '{\"decision\":\"deny\",\"reason\":\"dangerous path "
            "blocked\"}'\n");
    const std::string s2 = pike::test::WriteHookTestScript(
        env.root.Path(), "deny2.sh", "touch \"" + m2 + "\"\n");
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("first-deny", s1, "write"),
         pike::test::BuildHookJsonConfig("second", s2, "write")});

    env.Open(
        {.turns =
             {
                 pike::test::ToolTurn({
                     MakeToolCall("w_bad", "write",
                                  R"({"path":"bad.txt","content":"bad"})"),
                     BashCall("b_sib", "echo good > " + env.ws + "/sib.txt"),
                 }),
                 pike::test::TextTurn("adapted"),
             }},
        ExecutionPolicy::FullAccess(), true, false);

    int hook_started_count = 0;
    int second_started = 0;
    auto ssub =
        pike::test::OnPatch<HookStarted>(env.C(), [&](const HookStarted& h) {
          ++hook_started_count;
          if (h.name == "second") ++second_started;
        });
    StreamRecorder rec{env.C()};
    REQUIRE(env.SubmitAndSettle());

    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(pike::test::HookFileExists(m1));
    CHECK_FALSE(pike::test::HookFileExists(m2));
    CHECK(hook_started_count == 1);
    CHECK(second_started == 0);
    CHECK_FALSE(pike::test::HookFileExists(env.ws + "/bad.txt"));
    CHECK(ReadFileOrEmpty(env.ws + "/sib.txt") == "good\n");

    const auto* bad_rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "w_bad");
    const auto* sib_rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_sib");
    if (bad_rec != nullptr && sib_rec != nullptr) {
      CHECK_FALSE(bad_rec->success);
      CHECK(bad_rec->error_code == "PermissionDenied");
      CHECK(bad_rec->content.find("dangerous path blocked") !=
            std::string::npos);
      CHECK(sib_rec->success);
    }
    VerifyPatchesMatchSnapshot(rec, env.C().Snapshot());
  }

  SUBCASE(
      "strictest non-deny fold: ask beats user allow; project ask beats "
      "user allow") {
    HookEnv env;
    const std::string allow_s = pike::test::WriteHookTestScript(
        env.root.Path(), "u_allow.sh", "echo '{\"decision\":\"allow\"}'\n");
    const std::string ask_s = pike::test::WriteHookTestScript(
        env.root.Path(), "p_ask.sh",
        "echo '{\"decision\":\"ask\",\"reason\":\"tighten check\"}'\n");
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("u-allow", allow_s, "bash")});
    env.WriteProjectHooks(
        {pike::test::BuildHookJsonConfig("p-ask", ask_s, "bash")});

    env.Open({.turns = {pike::test::ToolTurn({BashCall("b1", "echo ok")}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::FullAccess(), true, true);

    REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "go"}).has_value());
    REQUIRE(pike::test::PumpUntil(env.loop, [&] {
      return !env.C().Snapshot().pending_interactions.empty();
    }));
    const auto pi = FirstOpenApproval(env.C());
    REQUIRE(pi.has_value());
    if (pi.has_value()) {
      const auto& ta = std::get<ToolApprovalInteraction>(pi->payload);
      CHECK(ta.request.hook_forced);
      CHECK(ta.request.reason == "tighten check");
      CHECK(ta.request.proposed_session_grants.empty());
      REQUIRE(ResolveApproval(env.C(), *pi, ToolApprovalDecisionKind::kAccept)
                  .has_value());
    }
    REQUIRE(pike::test::PumpUntil(
        env.loop, [&] { return env.C().turn_settled(); }, 15s));
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
  }
}

TEST_CASE(
    "Hook pre_tool_use: hook-forced ask, SessionGrant, FIFO, headless, "
    "decline") {
  using namespace hook_gate_test;

  SUBCASE(
      "pre-existing SessionGrant and policy kAllow cannot bypass hook ask; "
      "omits proposed_session_grants and re-eval never auto-accepts") {
    HookEnv env;
    const std::string py = pike::test::WriteHookTestScript(
        env.root.Path(), "ask_force.py",
        "import json,sys\no=json.loads(sys.stdin.read())\n"
        "cmd = str(o.get('tool',{}).get('arguments',{}).get('command',''))\n"
        "if 'force-push' in cmd:\n"
        "    print(json.dumps({'decision':'ask','reason':'review force "
        "push'}))\n"
        "else:\n"
        "    print('{}')\n",
        true);
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("push-guard", py, "bash")});

    env.Open(
        {.turns =
             {
                 // Turn 1 call: plain bash under auto_accept_edits -> policy
                 // ask.
                 pike::test::ToolTurn({BashCall("b_prime", "echo prime")}),
                 pike::test::TextTurn("primed"),
                 // Turn 2 call: force-push -> hook ask despite SessionGrant.
                 pike::test::ToolTurn({BashCall("b_force", "echo force-push")}),
                 pike::test::TextTurn("forced handled"),
             }},
        ExecutionPolicy::AutoAcceptEdits(), true, false);

    // Turn 1: acquire a kBash SessionGrant via accept_for_session.
    REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "prime"}).has_value());
    REQUIRE(pike::test::PumpUntil(env.loop, [&] {
      return !env.C().Snapshot().pending_interactions.empty();
    }));
    auto pi1 = FirstOpenApproval(env.C());
    REQUIRE(pi1.has_value());
    if (pi1.has_value()) {
      CHECK_FALSE(
          std::get<ToolApprovalInteraction>(pi1->payload).request.hook_forced);
      REQUIRE(ResolveApproval(env.C(), *pi1,
                              ToolApprovalDecisionKind::kAcceptForSession)
                  .has_value());
    }
    REQUIRE(pike::test::PumpUntil(
        env.loop, [&] { return env.C().turn_settled(); }, 15s));

    // Turn 2: hook-forced ask under existing SessionGrant.
    REQUIRE(
        env.C().Submit(SubmitPrompt{.prompt = "force push now"}).has_value());
    REQUIRE(pike::test::PumpUntil(env.loop, [&] {
      return !env.C().Snapshot().pending_interactions.empty();
    }));
    auto pi2 = FirstOpenApproval(env.C());
    REQUIRE(pi2.has_value());
    std::string pi2_id;
    if (pi2.has_value()) {
      pi2_id = pi2->interaction_id;
      const auto& ta = std::get<ToolApprovalInteraction>(pi2->payload);
      CHECK(ta.request.hook_forced);
      CHECK(ta.request.reason == "review force push");
    }

    // Re-evaluate via SetExecutionPolicy (triggers ReevaluateOpenApproval):
    // must remain open because SessionGrant is ignored for hook_forced.
    REQUIRE(env.C()
                .Submit(pike::session::SetExecutionPolicy{
                    .policy = ExecutionPolicy::AutoAcceptEdits()})
                .has_value());
    (void)pike::test::PumpUntil(env.loop, [&] { return false; }, 30ms);
    REQUIRE(env.C().Snapshot().pending_interactions.size() == 1U);
    CHECK(env.C().Snapshot().pending_interactions[0].interaction_id == pi2_id);

    // Also switch to full_access while open: still must not auto-accept.
    REQUIRE(env.C()
                .Submit(pike::session::SetExecutionPolicy{
                    .policy = ExecutionPolicy::FullAccess()})
                .has_value());
    (void)pike::test::PumpUntil(env.loop, [&] { return false; }, 30ms);
    REQUIRE(env.C().Snapshot().pending_interactions.size() == 1U);

    REQUIRE(ResolveApproval(env.C(), *pi2, ToolApprovalDecisionKind::kAccept)
                .has_value());
    REQUIRE(pike::test::PumpUntil(
        env.loop, [&] { return env.C().turn_settled(); }, 15s));
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    const auto* r =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_force");
    if (r != nullptr) CHECK(r->success);
  }

  SUBCASE(
      "hook-forced ask under full_access omits grants; queued second hook "
      "ask survives accept_for_session grant") {
    HookEnv env;
    const std::string s = pike::test::WriteHookTestScript(
        env.root.Path(), "ask_all.sh",
        "echo '{\"decision\":\"ask\",\"reason\":\"audit "
        "every bash\"}'\n");
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("audit-all", s, "bash")});
    const std::string f1 = env.ws + "/first.out";
    const std::string f2 = env.ws + "/second.out";

    env.Open(
        {
            .turns = {pike::test::ToolTurn({BashCall("b1", "echo 1 > " + f1),
                                            BashCall("b2", "echo 2 > " + f2)}),
                      pike::test::TextTurn("done")},
        },
        ExecutionPolicy::FullAccess(), true, false);

    REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "two bash"}).has_value());
    REQUIRE(pike::test::PumpUntil(env.loop, [&] {
      return !env.C().Snapshot().pending_interactions.empty();
    }));
    auto p1 = FirstOpenApproval(env.C());
    REQUIRE(p1.has_value());
    if (p1.has_value()) {
      const auto& ta = std::get<ToolApprovalInteraction>(p1->payload);
      CHECK(ta.request.hook_forced);
      CHECK(ta.request.reason == "audit every bash");
      CHECK(ta.request.proposed_session_grants.empty());
    }

    // Decline first prompt with feedback: ADR-0004 skips second unstarted call
    // rather than executing either.
    REQUIRE(ResolveApproval(env.C(), *p1, ToolApprovalDecisionKind::kDecline,
                            "unsafe batch")
                .has_value());
    REQUIRE(pike::test::PumpUntil(
        env.loop, [&] { return env.C().turn_settled(); }, 15s));
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK_FALSE(pike::test::HookFileExists(f1));
    CHECK_FALSE(pike::test::HookFileExists(f2));
    const auto* r1 = pike::test::MustHookToolRecord(env.C().Snapshot(), "b1");
    const auto* r2 = pike::test::MustHookToolRecord(env.C().Snapshot(), "b2");
    if (r1 != nullptr && r2 != nullptr) {
      CHECK_FALSE(r1->success);
      CHECK(r1->content.find("unsafe batch") != std::string::npos);
      CHECK_FALSE(r2->success);
    }

    // Now explicitly accept both sequentially via accept_for_session on a
    // policy-ask preset where proposed grants are non-empty: second hook ask
    // must STILL prompt.
    HookEnv env2;
    env2.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("audit-all", s, "bash")});
    env2.Open(
        {
            .turns = {pike::test::ToolTurn(
                          {BashCall("c1", "echo 1 > " + env2.ws + "/c1.out"),
                           BashCall("c2", "echo 2 > " + env2.ws + "/c2.out")}),
                      pike::test::TextTurn("done2")},
        },
        ExecutionPolicy::AutoAcceptEdits(), true, false);

    REQUIRE(env2.C().Submit(SubmitPrompt{.prompt = "two bash"}).has_value());
    REQUIRE(pike::test::PumpUntil(env2.loop, [&] {
      return env2.C().Snapshot().pending_interactions.size() == 1U;
    }));
    auto q1 = FirstOpenApproval(env2.C());
    REQUIRE(q1.has_value());
    REQUIRE(ResolveApproval(env2.C(), *q1,
                            ToolApprovalDecisionKind::kAcceptForSession)
                .has_value());
    REQUIRE(pike::test::PumpUntil(env2.loop, [&] {
      return env2.C().Snapshot().pending_interactions.size() == 1U &&
             env2.C().Snapshot().pending_interactions[0].interaction_id !=
                 q1->interaction_id;
    }));
    // Second hook-forced prompt opened even though first added SessionGrant!
    auto q2 = FirstOpenApproval(env2.C());
    REQUIRE(q2.has_value());
    if (q2.has_value()) {
      REQUIRE(ResolveApproval(env2.C(), *q2, ToolApprovalDecisionKind::kAccept)
                  .has_value());
    }
    REQUIRE(pike::test::PumpUntil(
        env2.loop, [&] { return env2.C().turn_settled(); }, 15s));
    CHECK(pike::test::HookFileExists(env2.ws + "/c1.out"));
    CHECK(pike::test::HookFileExists(env2.ws + "/c2.out"));
  }

  SUBCASE("hook ask on tool_search and outer codemode under full_access") {
    HookEnv env;
    const std::string py = pike::test::WriteHookTestScript(
        env.root.Path(), "ask_meta.py",
        "import json,sys\no=json.loads(sys.stdin.read())\n"
        "n = o['tool']['name']\n"
        "if n in ('tool_search','codemode'):\n"
        "    print(json.dumps({'decision':'ask','reason':'meta gate '+n}))\n"
        "else:\n"
        "    print('{}')\n",
        true);
    env.WriteUserHooks({pike::test::BuildHookJsonConfig("meta-guard", py)});
    const std::string cm_code = "text('cm-ok');";
    env.Open(
        {
            .turns = {pike::test::ToolTurn({
                          MakeToolCall("ts", "tool_search",
                                       R"({"query":"bash"})"),
                          CodemodeCall("cm", cm_code),
                      }),
                      pike::test::TextTurn("meta done")},
        },
        ExecutionPolicy::FullAccess(), true, false);

    REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "meta tools"}).has_value());
    std::vector<std::string> seen_reasons;
    for (int step = 0; step < 4; ++step) {
      if (!pike::test::PumpUntil(env.loop, [&] {
            return !env.C().Snapshot().pending_interactions.empty() ||
                   env.C().turn_settled();
          })) {
        break;
      }
      if (env.C().Snapshot().pending_interactions.empty()) break;
      const auto pi = FirstOpenApproval(env.C());
      if (!pi.has_value()) break;
      seen_reasons.push_back(
          std::get<ToolApprovalInteraction>(pi->payload).request.reason);
      REQUIRE(ResolveApproval(env.C(), *pi, ToolApprovalDecisionKind::kAccept)
                  .has_value());
    }
    REQUIRE(pike::test::PumpUntil(
        env.loop, [&] { return env.C().turn_settled(); }, 15s));
    CHECK(seen_reasons.size() == 2U);
    CHECK(seen_reasons[0] == "meta gate tool_search");
    CHECK(seen_reasons[1] == "meta gate codemode");
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
  }

  SUBCASE(
      "headless session fails closed on hook-forced ask without running "
      "tool") {
    HookEnv env;
    const std::string s = pike::test::WriteHookTestScript(
        env.root.Path(), "ask.sh",
        "echo '{\"decision\":\"ask\",\"reason\":\"needs "
        "review\"}'\n");
    env.WriteUserHooks(
        {pike::test::BuildHookJsonConfig("need-review", s, "bash")});
    const std::string out = env.ws + "/headless.out";
    env.Open(
        {
            .turns = {pike::test::ToolTurn({BashCall("b1", "echo x > " + out)}),
                      pike::test::TextTurn("handled denial")},
        },
        ExecutionPolicy::FullAccess(), false, false);

    int prompts = 0;
    auto sub = pike::test::OnPatch<InteractionOpened>(
        env.C(), [&](const InteractionOpened&) { ++prompts; });
    REQUIRE(env.SubmitAndSettle());
    CHECK(prompts == 0);
    CHECK_FALSE(pike::test::HookFileExists(out));
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
    const auto* r = pike::test::MustHookToolRecord(env.C().Snapshot(), "b1");
    if (r != nullptr) {
      CHECK_FALSE(r->success);
      CHECK(r->error_code == "PermissionDenied");
      CHECK(r->error_message.find("no interaction handler") !=
            std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook pre_tool_use: parallel read wave denies only matching call and "
    "keeps hook_run_id pairs symmetric") {
  using namespace hook_gate_test;
  HookEnv env;
  env.WriteUserHooks({pike::test::BuildHookJsonConfig(
      "path-guard",
      pike::test::WriteHookTestScript(
          env.root.Path(), "path_guard.py",
          "import json,sys,time\n"
          "o=json.loads(sys.stdin.read())\n"
          "paths = o.get('tool',{}).get('target_paths',[])\n"
          "time.sleep(0.05)\n"
          "if any('bad_secret' in p for p in paths):\n"
          "    print(json.dumps({'decision':'deny','reason':'secret file "
          "off-limits'}))\n"
          "else:\n"
          "    print('{}')\n",
          true),
      "read")});
  WriteFile(env.ws + "/bad_secret.txt", "TOP-SECRET-DATA\n");
  WriteFile(env.ws + "/public.txt", "public-data\n");

  env.Open(
      {.turns =
           {
               pike::test::ToolTurn({
                   MakeToolCall("r_bad", "read",
                                R"({"path":"bad_secret.txt"})"),
                   MakeToolCall("r_good", "read", R"({"path":"public.txt"})"),
               }),
               pike::test::TextTurn("batch done"),
           }},
      ExecutionPolicy::FullAccess(), true, true);

  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto s1 = pike::test::OnPatch<HookStarted>(
      env.C(), [&](const HookStarted& s) { started.push_back(s); });
  auto s2 = pike::test::OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& c) { completed.push_back(c); });
  StreamRecorder rec{env.C()};
  REQUIRE(env.SubmitAndSettle("parallel reads"));

  const auto* bad = pike::test::MustHookToolRecord(env.C().Snapshot(), "r_bad");
  const auto* good =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "r_good");
  if (bad != nullptr && good != nullptr) {
    CHECK_FALSE(bad->success);
    CHECK(bad->content.find("secret file off-limits") != std::string::npos);
    CHECK(good->success);
    CHECK(good->content.find("public-data") != std::string::npos);
    CHECK(good->content.find("Skipped") == std::string::npos);
  }
  CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);

  REQUIRE(started.size() == 2U);
  REQUIRE(completed.size() == 2U);
  CHECK(started[0].hook_run_id != started[1].hook_run_id);
  for (const auto& st : started) {
    bool matched = false;
    for (const auto& cp : completed) {
      if (cp.hook_run_id == st.hook_run_id) {
        matched = true;
        CHECK(st.event == "pre_tool_use");
        CHECK(cp.event == "pre_tool_use");
        CHECK(!cp.tool_call_id.empty());
        CHECK(st.tool_call_id == cp.tool_call_id);
      }
    }
    CHECK(matched);
  }
  VerifyPatchesMatchSnapshot(rec, env.C().Snapshot());
}
