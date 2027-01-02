#include "HookTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/Interaction.hpp"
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

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hook_post_tool_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::EventLoop;
using pike::ai::ModelRuntime;
using pike::session::InterruptRun;
using pike::session::ResolveInteraction;
using pike::session::RunOutcome;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::session::ToolApprovalResolution;
using pike::session::ToolExecutionRecord;
using pike::tools::ExecutionPolicy;
using pike::tools::HookCompleted;
using pike::tools::HookStarted;
using pike::tools::PolicyDisposition;
using pike::tools::ToolApprovalDecisionKind;
using pike::tools::ToolPipeline;

std::string StdinLoggerBody(const std::string& log_path) {
  return "import os, sys\n"
         "data = sys.stdin.read()\n"
         "if not data.endswith('\\n'):\n"
         "    data += '\\n'\n"
         "fd = os.open(" +
         pike::json::QuoteString(log_path) +
         ", os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)\n"
         "os.write(fd, data.encode('utf-8'))\n"
         "os.close(fd)\n";
}

std::string JoinJsonArray(const std::vector<std::string>& items) {
  std::string out{"["};
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i != 0) out.push_back(',');
    out.append(items[i]);
  }
  out.push_back(']');
  return out;
}

const pike::json::Value* FindObj(const pike::json::Value& obj,
                                 std::string_view key) {
  const auto* v = obj.Find(key);
  return (v != nullptr && v->IsObject()) ? v : nullptr;
}

std::optional<std::string> OptStr(const pike::json::Value& obj,
                                  std::string_view key) {
  const auto* v = obj.Find(key);
  if (v == nullptr) return std::nullopt;
  const auto* s = v->AsString();
  if (s == nullptr) return std::nullopt;
  return *s;
}

std::string StrOrEmpty(const pike::json::Value& obj, std::string_view key) {
  return OptStr(obj, key).value_or(std::string{});
}

std::optional<bool> OptBool(const pike::json::Value& obj,
                            std::string_view key) {
  const auto* v = obj.Find(key);
  if (v == nullptr) return std::nullopt;
  return v->AsBool();
}

const pike::json::Value* FindLineByCallId(
    const std::vector<pike::json::Value>& lines, std::string_view id) {
  for (const auto& v : lines) {
    if (OptStr(v, "tool_call_id") == id) return &v;
  }
  return nullptr;
}

std::size_t CountOccurrences(std::string_view haystack,
                             std::string_view needle) {
  std::size_t count = 0U;
  std::size_t pos = 0U;
  while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
    ++count;
    pos += needle.size();
  }
  return count;
}

const HookCompleted* FindCompletedByName(
    const std::vector<HookCompleted>& completed, std::string_view name) {
  for (const auto& c : completed) {
    if (c.name == name) return &c;
  }
  return nullptr;
}

bool HasEntryText(const HookCompleted& c, std::string_view kind,
                  std::string_view needle) {
  for (const auto& e : c.entries) {
    if (e.kind == kind && e.text.find(needle) != std::string::npos) return true;
  }
  return false;
}

std::string WrapBashToolCallArgs(std::string_view command) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("name", "bash");
  w.BeginObject("arguments");
  w.Field("command", command);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

pike::ai::ToolCall EditCall(std::string_view id, std::string_view path,
                            std::string_view old_text,
                            std::string_view new_text) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("path", path);
  w.BeginArray("edits");
  w.BeginObject();
  w.Field("old_text", old_text);
  w.Field("new_text", new_text);
  w.EndObject();
  w.EndArray();
  w.EndObject();
  return MakeToolCall(std::string{id}, "edit", w.Finish());
}

pike::ai::ToolCall WriteCall(std::string_view id, std::string_view path,
                             std::string_view content) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("path", path);
  w.Field("content", content);
  w.EndObject();
  return MakeToolCall(std::string{id}, "write", w.Finish());
}

struct PostToolEnv {
  TempDir root{};
  std::string ws;
  std::string cdir;
  EventLoop loop{};
  std::unique_ptr<ToolPipeline> pipe{};
  std::unique_ptr<ModelRuntime> models{};
  std::unique_ptr<SessionCoordinator> coord{};

  PostToolEnv() : ws(root.Path() + "/ws"), cdir(root.Path() + "/cfg") {
    CreateDirectories(ws);
    CreateDirectories(cdir);
  }

  void WriteHooksRaw(std::string_view raw) {
    WriteFileWithParents(cdir + "/hooks.json", std::string{raw});
  }

  void WritePostHooks(const std::vector<std::string>& post_entries,
                      const std::vector<std::string>& pre_entries = {}) {
    std::string body = "{\"hooks\":{";
    if (!pre_entries.empty()) {
      body += "\"pre_tool_use\":" + JoinJsonArray(pre_entries) + ",";
    }
    body += "\"post_tool_use\":" + JoinJsonArray(post_entries) + "}}";
    WriteHooksRaw(body);
  }

  void Open(pike::ai::MockScript script,
            ExecutionPolicy policy = ExecutionPolicy::FullAccess(),
            bool allow_interactions = true,
            std::function<void(ToolPipeline::Config&)> tune_pipe = {}) {
    auto pc =
        pike::test::MakeHookToolPipelineConfig(ws, root.Path() + "/artifacts");
    if (tune_pipe) tune_pipe(pc);
    pipe = std::make_unique<ToolPipeline>(loop, std::move(pc));

    models = std::make_unique<ModelRuntime>(
        ModelRuntime::CreateMock(std::move(script)));
    auto cfg = pike::test::MakeHookSessionConfig(ws, cdir, std::move(policy),
                                                 allow_interactions);

    auto spec = SessionOpenSpec::InMemory("hook-post-tool-inmem");
    spec.cwd = ws;
    auto opened = SessionCoordinator::Open(loop, *models, *pipe, std::move(cfg),
                                           std::move(spec));
    REQUIRE(opened.has_value());
    if (!opened.has_value()) return;
    coord = std::move(*opened);
  }

  [[nodiscard]] SessionCoordinator& C() {
    REQUIRE(coord != nullptr);
    return *coord;
  }

  bool SubmitSettled(std::string_view text = "go") {
    return pike::test::SubmitHookPromptAndWait(loop, coord.get(), text);
  }
};

}  // namespace hook_post_tool_test

TEST_CASE(
    "Hook post_tool_use: config defaults 5000ms warn and on_error deny "
    "downgrade") {
  using namespace hook_post_tool_test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string cfg = dir.Path() + "/cfg";
  WriteFileWithParents(
      cfg + "/hooks.json",
      "{\"hooks\":{\"post_tool_use\":["
      "{\"name\":\"fmt-default\",\"command\":[\"fmt-cmd\"]},"
      "{\"name\":\"deny-cfg\",\"command\":[\"deny-cmd\"],\"on_error\":\"deny\"}"
      "]}}");

  pike::config::LoadHooksConfigOptions opts{};
  opts.cwd = ws;
  opts.config_dir = cfg;
  opts.project_trusted = false;
  auto loaded = pike::config::LoadHooksConfig(opts);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->config.post_tool_use.size() == 2U);
  CHECK(loaded->config.post_tool_use[0].timeout_ms == 5000U);
  CHECK(loaded->config.post_tool_use[0].on_error ==
        pike::config::HookErrorPolicy::kWarn);
  CHECK(loaded->config.post_tool_use[1].on_error ==
        pike::config::HookErrorPolicy::kWarn);
  CHECK_FALSE(loaded->diagnostics.empty());
}

TEST_CASE(
    "Hook post_tool_use: fires on success and failure across direct, "
    "tool_call, and script routes with full payload") {
  using namespace hook_post_tool_test;
  PostToolEnv env;
  const std::string log_path = env.root.Path() + "/post-inputs.jsonl";
  const std::string logger = pike::test::WriteHookTestScript(
      env.root.Path(), "post_log.py", StdinLoggerBody(log_path), true);
  env.WritePostHooks(
      {pike::test::BuildHookJsonConfig("post-logger", logger, "bash|read")});

  const std::string cm_code =
      "const a = await tools.bash({command:'printf script_ok_payload'});"
      "let readErr = '';"
      "try { await tools.read({path:'missing_script_post_xyz.txt'}); }"
      " catch (e) { readErr = String(e && e.message ? e.message : e); }"
      "const out = typeof a === 'string' ? a : a.output;"
      "text('script_saw:' + out.trim() + ':err=' + (readErr.length > 0));";

  env.Open(
      {.turns =
           {
               pike::test::ToolTurn({
                   BashCall("b_ok_d", "printf direct_ok_payload"),
                   BashCall("b_fail_d", "printf 'fail_body_777'; exit 7"),
                   MakeToolCall(
                       "b_ok_tc", "tool_call",
                       R"({"name":"bash","arguments":{"command":"printf tc_ok_payload"}})"),
                   MakeToolCall(
                       "r_fail_tc", "tool_call",
                       R"({"name":"read","arguments":{"path":"missing_post_file_abc.txt"}})"),
                   CodemodeCall("cm_routes", cm_code),
               }),
               pike::test::TextTurn("done"),
           }},
      ExecutionPolicy::FullAccess(), true);

  std::vector<HookStarted> started;
  std::vector<HookCompleted> completed;
  auto s_sub = OnPatch<HookStarted>(
      env.C(), [&](const HookStarted& h) { started.push_back(h); });
  auto c_sub = OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& h) { completed.push_back(h); });
  StreamRecorder rec{env.C()};

  REQUIRE(env.SubmitSettled("run post routes"));
  CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
  VerifyPatchesMatchSnapshot(rec, env.C().Snapshot());

  const auto lines = pike::test::ReadHookJsonLines(log_path);
  CAPTURE(lines.size());
  REQUIRE(lines.size() == 6U);

  std::set<std::string> logged_ids;
  for (const auto& v : lines) {
    CHECK(StrOrEmpty(v, "event") == "post_tool_use");
    CHECK(StrOrEmpty(v, "session_id") == env.C().Snapshot().session_id);
    CHECK_FALSE(StrOrEmpty(v, "turn_id").empty());
    CHECK(StrOrEmpty(v, "cwd") == env.ws);
    CHECK(v.Contains("session_locator"));
    CHECK(StrOrEmpty(v, "model") == "mock-model");
    CHECK(StrOrEmpty(v, "execution_policy") == "full_access");
    const std::string tcid = StrOrEmpty(v, "tool_call_id");
    CHECK_FALSE(tcid.empty());
    logged_ids.insert(tcid);

    const auto* tool = FindObj(v, "tool");
    REQUIRE(tool != nullptr);
    if (tool == nullptr) continue;
    CHECK(OptBool(*tool, "success").has_value());
    CHECK(OptBool(*tool, "read_only").has_value());
    CHECK(OptStr(*tool, "output").has_value());
    const auto* args = tool->Find("arguments");
    REQUIRE(args != nullptr);
    if (args != nullptr) CHECK(args->IsObject());
    const auto* tpaths = tool->Find("target_paths");
    REQUIRE(tpaths != nullptr);
    if (tpaths != nullptr) CHECK(tpaths->IsArray());
    if (OptBool(*tool, "success") == std::optional<bool>{false}) {
      const auto* err_obj = FindObj(*tool, "error");
      REQUIRE(err_obj != nullptr);
      if (err_obj != nullptr) {
        CHECK_FALSE(StrOrEmpty(*err_obj, "code").empty());
        CHECK_FALSE(StrOrEmpty(*err_obj, "message").empty());
      }
    } else {
      CHECK_FALSE(tool->Contains("error"));
    }
  }

  struct Row {
    std::string_view id;
    std::string_view route;
    std::string_view name;
    bool read_only;
    bool success;
    std::string_view out_needle;
    std::string_view arg_command;
  };
  const std::vector<Row> rows = {
      {"b_ok_d", "direct", "bash", false, true, "direct_ok_payload",
       "printf direct_ok_payload"},
      {"b_fail_d", "direct", "bash", false, false, "fail_body_777", "exit 7"},
      {"b_ok_tc", "tool_call", "bash", false, true, "tc_ok_payload",
       "printf tc_ok_payload"},
      {"r_fail_tc", "tool_call", "read", true, false, "", ""},
  };
  for (const auto& r : rows) {
    CAPTURE(r.id);
    const auto* v = FindLineByCallId(lines, r.id);
    REQUIRE(v != nullptr);
    if (v == nullptr) continue;
    CHECK(StrOrEmpty(*v, "route") == r.route);
    const auto* parent = v->Find("parent_tool_call_id");
    REQUIRE(parent != nullptr);
    if (parent != nullptr) CHECK(parent->IsNull());
    const auto* tool = FindObj(*v, "tool");
    REQUIRE(tool != nullptr);
    if (tool == nullptr) continue;
    CHECK(StrOrEmpty(*tool, "name") == r.name);
    CHECK(OptBool(*tool, "read_only") == std::optional<bool>{r.read_only});
    CHECK(OptBool(*tool, "success") == std::optional<bool>{r.success});
    if (!r.out_needle.empty()) {
      CHECK(OptStr(*tool, "output").value_or("").find(r.out_needle) !=
            std::string::npos);
    }
    if (!r.arg_command.empty()) {
      const auto* args = FindObj(*tool, "arguments");
      REQUIRE(args != nullptr);
      if (args != nullptr) {
        CHECK(StrOrEmpty(*args, "command").find(r.arg_command) !=
              std::string::npos);
      }
    }
    if (r.name == "bash") {
      CHECK(tool->Contains("structured_output"));
    } else {
      CHECK_FALSE(tool->Contains("structured_output"));
      const auto* tp = tool->Find("target_paths");
      REQUIRE(tp != nullptr);
      if (tp != nullptr && tp->AsArray() != nullptr) {
        CHECK(tp->AsArray()->size() >= 1U);
      }
    }
  }

  bool saw_script_bash = false;
  bool saw_script_read_fail = false;
  for (const auto& v : lines) {
    if (StrOrEmpty(v, "route") != "script") continue;
    CHECK(OptStr(v, "parent_tool_call_id") ==
          std::optional<std::string>{"cm_routes"});
    const auto* tool = FindObj(v, "tool");
    REQUIRE(tool != nullptr);
    if (tool == nullptr) continue;
    const std::string tname = StrOrEmpty(*tool, "name");
    if (tname == "bash") {
      saw_script_bash = true;
      CHECK(OptStr(*tool, "output").value_or("").find("script_ok_payload") !=
            std::string::npos);
      CHECK(OptBool(*tool, "success") == std::optional<bool>{true});
    } else if (tname == "read") {
      saw_script_read_fail = true;
      CHECK(OptBool(*tool, "success") == std::optional<bool>{false});
      CHECK(FindObj(*tool, "error") != nullptr);
    }
  }
  CHECK(saw_script_bash);
  CHECK(saw_script_read_fail);

  REQUIRE(started.size() == 6U);
  REQUIRE(completed.size() == 6U);
  for (std::size_t i = 0; i < started.size(); ++i) {
    CHECK(started[i].event == "post_tool_use");
    CHECK(started[i].status == "running");
    CHECK(logged_ids.contains(started[i].tool_call_id));
    CHECK(completed[i].event == "post_tool_use");
    CHECK(completed[i].hook_run_id == started[i].hook_run_id);
    CHECK(completed[i].tool_call_id == started[i].tool_call_id);
    CHECK(completed[i].status == "completed");
  }
}

TEST_CASE(
    "Hook post_tool_use: never fires for pre_tool_use denials, policy denials, "
    "approval declines, skips, or aborted calls") {
  using namespace hook_post_tool_test;

  SUBCASE("pre_tool_use deny and fail-closed updated_arguments rewrite") {
    PostToolEnv env;
    const std::string pre_py = pike::test::WriteHookTestScript(
        env.root.Path(), "pre_guard.py",
        "import json, sys\n"
        "o = json.loads(sys.stdin.read())\n"
        "c = o['tool']['arguments'].get('command', '')\n"
        "if 'deny_this_cmd' in c:\n"
        "    print(json.dumps({'decision': 'deny', 'reason': "
        "'GUARD_DENY_X'}))\n"
        "elif 'bad_rewrite_cmd' in c:\n"
        "    print(json.dumps({'updated_arguments': {'command': 12345}}))\n",
        true);
    const std::string post_log = env.root.Path() + "/post_fired.log";
    const std::string post_py = pike::test::WriteHookTestScript(
        env.root.Path(), "post_mark.py", StdinLoggerBody(post_log), true);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("post-mark", post_py, "*")},
        {pike::test::BuildHookJsonConfig("pre-guard", pre_py, "bash")});

    env.Open({.turns = {pike::test::ToolTurn(
                            {BashCall("b_pre_den", "echo deny_this_cmd"),
                             BashCall("b_pre_bad", "echo bad_rewrite_cmd"),
                             BashCall("b_pre_ok", "echo clean_ok_run")}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::FullAccess(), true);

    REQUIRE(env.SubmitSettled());
    const auto lines = pike::test::ReadHookJsonLines(post_log);
    REQUIRE(lines.size() == 1U);
    CHECK(FindLineByCallId(lines, "b_pre_ok") != nullptr);
    CHECK(FindLineByCallId(lines, "b_pre_den") == nullptr);
    CHECK(FindLineByCallId(lines, "b_pre_bad") == nullptr);
    CHECK(pike::test::MustHookToolRecord(env.C().Snapshot(), "b_pre_ok")
              ->success);
    CHECK_FALSE(pike::test::MustHookToolRecord(env.C().Snapshot(), "b_pre_den")
                    ->success);
    CHECK_FALSE(pike::test::MustHookToolRecord(env.C().Snapshot(), "b_pre_bad")
                    ->success);
  }

  SUBCASE("Execution Policy deny, approval decline, batch skip") {
    PostToolEnv env;
    const std::string pre_py = pike::test::WriteHookTestScript(
        env.root.Path(), "pre_ask.py",
        "import json, sys\n"
        "o = json.loads(sys.stdin.read())\n"
        "c = o['tool']['arguments'].get('command', '')\n"
        "if 'force_ask_marker' in c:\n"
        "    print(json.dumps({'decision': 'ask', 'reason': 'need "
        "human ok'}))\n",
        true);
    const std::string post_log = env.root.Path() + "/post_fired2.log";
    const std::string post_py = pike::test::WriteHookTestScript(
        env.root.Path(), "post_mark2.py", StdinLoggerBody(post_log), true);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("post-mark2", post_py, "*")},
        {pike::test::BuildHookJsonConfig("pre-ask", pre_py, "bash")});

    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.tool_rules["ls"] =
        pike::tools::ToolPolicyRule{PolicyDisposition::kDeny};

    env.Open({.turns =
                  {
                      pike::test::ToolTurn({
                          MakeToolCall("ls_pol_den", "ls", R"({"path":"."})"),
                          BashCall("b_decline", "echo force_ask_marker"),
                          BashCall("b_after_skip", "echo should_be_skipped"),
                      }),
                      pike::test::ToolTurn({BashCall(
                          "b_clean_after", "echo clean_after_decline")}),
                      pike::test::TextTurn("done"),
                  }},
             policy, true);

    REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "go"}).has_value());
    bool declined_once = false;
    const bool settled = PumpUntil(
        env.loop,
        [&]() {
          if (env.C().turn_settled()) return true;
          const auto& pending = env.C().Snapshot().pending_interactions;
          if (!pending.empty()) {
            const std::string iid = pending.front().interaction_id;
            auto st = env.C().Submit(ResolveInteraction{
                .interaction_id = iid,
                .resolution = ToolApprovalResolution{
                    .decision = {.kind = ToolApprovalDecisionKind::kDecline,
                                 .feedback = "operator_declined_feedback"}}});
            if (st.has_value()) declined_once = true;
          }
          (void)PumpLoopFor(env.loop, 5ms);
          return false;
        },
        30s);
    REQUIRE(settled);
    CHECK(declined_once);

    const auto lines = pike::test::ReadHookJsonLines(post_log);
    REQUIRE(lines.size() == 1U);
    CHECK(FindLineByCallId(lines, "b_clean_after") != nullptr);
    CHECK(FindLineByCallId(lines, "ls_pol_den") == nullptr);
    CHECK(FindLineByCallId(lines, "b_decline") == nullptr);
    CHECK(FindLineByCallId(lines, "b_after_skip") == nullptr);
  }

  SUBCASE("Aborted slow tool body never fires post_tool_use") {
    PostToolEnv env;
    const std::string post_log = env.root.Path() + "/post_abort.log";
    const std::string post_py = pike::test::WriteHookTestScript(
        env.root.Path(), "post_abort_log.py", StdinLoggerBody(post_log), true);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("post-abort-log", post_py, "bash")});

    env.Open(
        {.turns = {pike::test::ToolTurn({BashCall(
                       "b_abort", "echo abort_started_line; exec sleep 60")}),
                   pike::test::TextTurn("should not reach")}},
        ExecutionPolicy::FullAccess(), true, [](ToolPipeline::Config& pc) {
          pc.bash.termination_grace = 300ms;
          pc.bash.interrupt_settle_wait = 100ms;
        });

    bool sent_interrupt = false;
    std::string streamed;
    auto sub = OnPatch<pike::session::ToolOutputDelta>(
        env.C(), [&](const pike::session::ToolOutputDelta& d) {
          if (d.tool_call_id != "b_abort") return;
          streamed += d.text;
          if (!sent_interrupt &&
              streamed.find("abort_started_line") != std::string::npos) {
            sent_interrupt = env.C().Submit(InterruptRun{}).has_value();
          }
        });

    REQUIRE(env.C().Submit(SubmitPrompt{.prompt = "abort it"}).has_value());
    REQUIRE(PumpUntil(env.loop, [&] { return env.C().turn_settled(); }, 20s));
    REQUIRE(sent_interrupt);
    CHECK(env.C().Snapshot().last_outcome == RunOutcome::kAborted);
    const auto* rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_abort");
    CHECK_FALSE(rec->success);
    CHECK(rec->error_code == "Cancelled");
    REQUIRE(PumpLoopFor(env.loop, 500ms).has_value());
    CHECK(pike::test::ReadHookJsonLines(post_log).empty());
  }
}

namespace hook_post_tool_test {

std::string InPlaceFormatterBody(const std::string& mark_log) {
  return "import json, sys\n"
         "o = json.loads(sys.stdin.read())\n"
         "with open(" +
         pike::json::QuoteString(mark_log) +
         ", 'a') as lf:\n"
         "    lf.write(o['tool']['name'] + ':' + o['tool_call_id'] + '\\n')\n"
         "for p in o['tool'].get('target_paths', []):\n"
         "    try:\n"
         "        with open(p, 'r') as f:\n"
         "            txt = f.read()\n"
         "    except OSError:\n"
         "        continue\n"
         "    lines = [ln.rstrip(' ') for ln in txt.splitlines()]\n"
         "    out = ('\\n'.join(lines) + '\\n') if lines else ''\n"
         "    with open(p, 'w') as f:\n"
         "        f.write(out)\n";
}

std::string WriteSpillSpyHook(const std::string& dir,
                              const std::string& log_path, std::string_view tag,
                              std::string_view ret_expr) {
  std::string py =
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "t = o['tool']\n"
      "so = t.get('structured_output') or {}\n"
      "rec = {'h': " +
      pike::json::QuoteString(tag) +
      ", 'route': o.get('route'), 'out': t['output'], 'has_spill_key': "
      "'spilled_output_path' in t, 'spill_val': t.get('spilled_output_path'), "
      "'so_spill': so.get('spill_path'), 'so_secret': 'SECRET_TOKEN_12345' in "
      "json.dumps(so)}\n"
      "with open(" +
      pike::json::QuoteString(log_path) +
      ", 'a') as f:\n"
      "    f.write(json.dumps(rec) + '\\n')\n"
      "print(json.dumps({'updated_output': " +
      std::string{ret_expr} + "}))\n";
  return pike::test::WriteHookTestScript(dir, "spy_" + std::string{tag} + ".py",
                                         py, true);
}

}  // namespace hook_post_tool_test

TEST_CASE(
    "Hook post_tool_use: File Identity refresh after in-place formatter on "
    "edit, write, and edit_many") {
  using namespace hook_post_tool_test;

  SUBCASE("edit formatter output matches Turn 2 old_text only after refresh") {
    PostToolEnv env;
    const std::string mark_log = env.root.Path() + "/fmt_edit_ran.log";
    const std::string py = pike::test::WriteHookTestScript(
        env.root.Path(), "fmt_edit.py", InPlaceFormatterBody(mark_log), true);
    env.WritePostHooks({pike::test::BuildHookJsonConfig(
        "fmt-edit", py, "edit", R"({"timeout_ms":10000})")});
    WriteFile(env.ws + "/fmt_edit.txt", "alpha\n");

    env.Open({.turns = {pike::test::ToolTurn({EditCall("ed_t1", "fmt_edit.txt",
                                                       "alpha", "beta   ")}),
                        pike::test::TextTurn("turn one done"),
                        pike::test::ToolTurn({EditCall("ed_t2", "fmt_edit.txt",
                                                       "beta\n", "gamma\n")}),
                        pike::test::TextTurn("turn two done")}},
             ExecutionPolicy::FullAccess(), true);

    REQUIRE(env.SubmitSettled("first edit"));
    CHECK(ReadFileOrEmpty(env.ws + "/fmt_edit.txt") == "beta\n");
    CHECK(ReadFileOrEmpty(mark_log).find("edit:ed_t1") != std::string::npos);

    REQUIRE(env.SubmitSettled("second edit"));
    const auto* r1 =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "ed_t1");
    const auto* r2 =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "ed_t2");
    CAPTURE(r1->content);
    CAPTURE(r2->error_message);
    CHECK(r1->success);
    CHECK(r2->success);
    CHECK(r2->error_message.find("modified externally") == std::string::npos);
    CHECK(ReadFileOrEmpty(env.ws + "/fmt_edit.txt") == "gamma\n");
  }

  SUBCASE("write followed by in-place formatter allows second write") {
    PostToolEnv env;
    const std::string py = pike::test::WriteHookTestScript(
        env.root.Path(), "fmt_write.py",
        InPlaceFormatterBody(env.root.Path() + "/fmt_w_mark.log"), true);
    env.WritePostHooks({pike::test::BuildHookJsonConfig(
        "fmt-write", py, "write", R"({"timeout_ms":10000})")});

    env.Open({.turns = {pike::test::ToolTurn(
                            {WriteCall("w_t1", "fmt_w.txt", "hello   ")}),
                        pike::test::TextTurn("turn one done"),
                        pike::test::ToolTurn(
                            {WriteCall("w_t2", "fmt_w.txt", "world")}),
                        pike::test::TextTurn("turn two done")}},
             ExecutionPolicy::FullAccess(), true);

    REQUIRE(env.SubmitSettled("first write"));
    CHECK(ReadFileOrEmpty(env.ws + "/fmt_w.txt") == "hello\n");

    REQUIRE(env.SubmitSettled("second write"));
    CHECK(pike::test::MustHookToolRecord(env.C().Snapshot(), "w_t1")->success);
    const auto* r2 = pike::test::MustHookToolRecord(env.C().Snapshot(), "w_t2");
    CAPTURE(r2->error_message);
    CHECK(r2->success);
    CHECK(r2->error_message.find("modified externally") == std::string::npos);
    CHECK(ReadFileOrEmpty(env.ws + "/fmt_w.txt") == "world\n");
  }

  SUBCASE("edit_many refreshes File Identity for all formatted targets") {
    PostToolEnv env;
    const std::string py = pike::test::WriteHookTestScript(
        env.root.Path(), "fmt_many.py",
        InPlaceFormatterBody(env.root.Path() + "/fmt_many_mark.log"), true);
    env.WritePostHooks({pike::test::BuildHookJsonConfig(
        "fmt-many", py, "edit_many", R"({"timeout_ms":10000})")});
    WriteFile(env.ws + "/em1.txt", "one\n");
    WriteFile(env.ws + "/em2.txt", "two\n");

    const std::string cm_em_code =
        "const r = await tools.edit_many({files:[{path:'em1.txt',"
        "edits:[{old_text:'one',new_text:'uno   '}]},{path:'em2.txt',"
        "edits:[{old_text:'two',new_text:'dos   '}]}]});"
        "text('EM_DONE:' + JSON.stringify(r).length);";
    env.Open(
        {.turns = {pike::test::ToolTurn({CodemodeCall("cm_em_t1", cm_em_code)}),
                   pike::test::TextTurn("many turn one done"),
                   pike::test::ToolTurn(
                       {EditCall("em_ed1", "em1.txt", "uno\n", "eins\n"),
                        EditCall("em_ed2", "em2.txt", "dos\n", "zwei\n")}),
                   pike::test::TextTurn("many turn two done")}},
        ExecutionPolicy::FullAccess(), true);

    REQUIRE(env.SubmitSettled("first edit_many"));
    CHECK(ReadFileOrEmpty(env.ws + "/em1.txt") == "uno\n");
    CHECK(ReadFileOrEmpty(env.ws + "/em2.txt") == "dos\n");
    CAPTURE(pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_em_t1")
                ->content);
    CHECK(pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_em_t1")
              ->success);

    REQUIRE(env.SubmitSettled("edits after edit_many"));
    CHECK(ReadFileOrEmpty(env.root.Path() + "/fmt_many_mark.log")
              .find("edit_many") != std::string::npos);
    const auto* r1 =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "em_ed1");
    const auto* r2 =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "em_ed2");
    CAPTURE(r1->error_message);
    CAPTURE(r2->error_message);
    CHECK(r1->success);
    CHECK(r2->success);
    CHECK(ReadFileOrEmpty(env.ws + "/em1.txt") == "eins\n");
    CHECK(ReadFileOrEmpty(env.ws + "/em2.txt") == "zwei\n");
  }

  SUBCASE("genuine inter-turn external modification still rejected") {
    PostToolEnv env;
    const std::string noop_log = env.root.Path() + "/noop_hook_ran.log";
    const std::string noop_py = pike::test::WriteHookTestScript(
        env.root.Path(), "noop_post.py", StdinLoggerBody(noop_log), true);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("noop-post", noop_py, "edit")});
    WriteFile(env.ws + "/ext.txt", "start_line\n");

    env.Open(
        {.turns = {pike::test::ToolTurn({EditCall(
                       "ext_ed1", "ext.txt", "start_line", "first_version")}),
                   pike::test::TextTurn("t1 done"),
                   pike::test::ToolTurn(
                       {EditCall("ext_ed2", "ext.txt", "first_version",
                                 "second_version")}),
                   pike::test::TextTurn("t2 done")}},
        ExecutionPolicy::FullAccess(), true);

    REQUIRE(env.SubmitSettled("turn 1 external control"));
    CHECK(pike::test::ReadHookJsonLines(noop_log).size() == 1U);
    CHECK(ReadFileOrEmpty(env.ws + "/ext.txt") == "first_version\n");

    WriteFile(env.ws + "/ext.txt", "external_tamper\n");
    REQUIRE(env.SubmitSettled("turn 2 external control"));
    CHECK(pike::test::ReadHookJsonLines(noop_log).size() == 2U);
    const auto* r2 =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "ext_ed2");
    CAPTURE(r2->error_message);
    CAPTURE(r2->content);
    CHECK_FALSE(r2->success);
    CHECK((r2->error_message + r2->content).find("modified externally") !=
          std::string::npos);
    CHECK(ReadFileOrEmpty(env.ws + "/ext.txt") == "external_tamper\n");
  }

  SUBCASE("read_many File Identity snapshot is never deferred") {
    PostToolEnv env;
    const std::string target = env.ws + "/rm.txt";
    const std::string rm_py = pike::test::WriteHookTestScript(
        env.root.Path(), "rm_post.py",
        "import sys\n"
        "sys.stdin.read()\n"
        "with open(" +
            pike::json::QuoteString(target) +
            ", 'w') as f:\n"
            "    f.write('rm_changed_by_post_hook\\n')\n"
            "print('{\"additional_context\":\"READ_MANY_POST_CTX\"}')\n",
        true);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("rm-post", rm_py, "read_many")});
    WriteFile(target, "rm_initial\n");

    env.Open(
        {.turns = {pike::test::ToolTurn({CodemodeCall(
                       "cm_rm_t1",
                       "const r = await tools.read_many({paths:['rm.txt']});"
                       "text('RM_LEN:' + JSON.stringify(r).length);")}),
                   pike::test::TextTurn("read many done"),
                   pike::test::ToolTurn({EditCall("ed_after_rm", "rm.txt",
                                                  "rm_changed_by_post_hook",
                                                  "should_not_land")}),
                   pike::test::TextTurn("edit after done")}},
        ExecutionPolicy::FullAccess(), true);

    REQUIRE(env.SubmitSettled("read_many turn"));
    CHECK(ReadFileOrEmpty(target) == "rm_changed_by_post_hook\n");

    REQUIRE(env.SubmitSettled("edit after read_many turn"));
    const auto* r_edit =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "ed_after_rm");
    CAPTURE(r_edit->error_message);
    CAPTURE(r_edit->content);
    CHECK_FALSE(r_edit->success);
    CHECK(
        (r_edit->error_message + r_edit->content).find("modified externally") !=
        std::string::npos);
    CHECK(ReadFileOrEmpty(target) == "rm_changed_by_post_hook\n");
  }
}

TEST_CASE(
    "Hook post_tool_use: updated_output chains across hooks and sees final "
    "rewritten arguments") {
  using namespace hook_post_tool_test;
  PostToolEnv env;

  const std::string pre_py = pike::test::WriteHookTestScript(
      env.root.Path(), "pre_args_rw.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "if 'orig_arg_cmd' in o['tool']['arguments'].get('command', ''):\n"
      "    print(json.dumps({'updated_arguments': {'command': \"printf "
      "'SECRET_TOKEN_12345 rewritten_arg_out'\"}}))\n",
      true);
  const std::string h1_py = pike::test::WriteHookTestScript(
      env.root.Path(), "redact1.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "out = o['tool']['output'].replace('SECRET_TOKEN_12345', "
      "'STAGE1_SAFE_TOKEN')\n"
      "print(json.dumps({'updated_output': out}))\n",
      true);
  const std::string h2_log = env.root.Path() + "/h2_inputs.jsonl";
  const std::string h2_py = pike::test::WriteHookTestScript(
      env.root.Path(), "redact2.py",
      "import json, sys\n"
      "data = sys.stdin.read()\n"
      "with open(" +
          pike::json::QuoteString(h2_log) +
          ", 'a') as f:\n"
          "    f.write(data if data.endswith('\\n') else data + '\\n')\n"
          "o = json.loads(data)\n"
          "out = o['tool']['output'].replace('STAGE1_SAFE_TOKEN', "
          "'[REDACTED]')\n"
          "print(json.dumps({'updated_output': out}))\n",
      true);

  env.WritePostHooks(
      {pike::test::BuildHookJsonConfig("redact-one", h1_py, "bash"),
       pike::test::BuildHookJsonConfig("redact-two", h2_py, "bash")},
      {pike::test::BuildHookJsonConfig("pre-args-rw", pre_py, "bash")});

  pike::ai::MockScript ms;
  ms.turns = {
      pike::test::ToolTurn({
          BashCall("b_dlp_d", "printf 'SECRET_TOKEN_12345 direct_body'"),
          MakeToolCall(
              "b_dlp_tc", "tool_call",
              WrapBashToolCallArgs("printf 'SECRET_TOKEN_12345 tc_body'")),
          BashCall("b_arg_rw", "printf orig_arg_cmd"),
      }),
      pike::test::TextTurn("dlp done"),
  };
  env.Open(std::move(ms), ExecutionPolicy::FullAccess(), true);

  std::vector<HookCompleted> completed;
  auto c_sub = OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& h) { completed.push_back(h); });
  REQUIRE(env.SubmitSettled("run dlp chain"));

  for (const std::string_view hname : {"redact-one", "redact-two"}) {
    const auto* c = FindCompletedByName(completed, hname);
    REQUIRE(c != nullptr);
    if (c != nullptr) CHECK(c->status == "completed");
  }

  const auto h2_lines = pike::test::ReadHookJsonLines(h2_log);
  REQUIRE(h2_lines.size() == 3U);
  for (const auto& v : h2_lines) {
    const auto* tool = FindObj(v, "tool");
    REQUIRE(tool != nullptr);
    if (tool == nullptr) continue;
    const std::string out = OptStr(*tool, "output").value_or("");
    CHECK(out.find("SECRET_TOKEN_12345") == std::string::npos);
    CHECK(out.find("STAGE1_SAFE_TOKEN") != std::string::npos);
  }
  const auto* rw_line = FindLineByCallId(h2_lines, "b_arg_rw");
  REQUIRE(rw_line != nullptr);
  if (rw_line != nullptr) {
    const auto* tool = FindObj(*rw_line, "tool");
    REQUIRE(tool != nullptr);
    if (tool != nullptr) {
      const auto* args = FindObj(*tool, "arguments");
      REQUIRE(args != nullptr);
      if (args != nullptr) {
        CHECK(StrOrEmpty(*args, "command").find("rewritten_arg_out") !=
              std::string::npos);
        CHECK(StrOrEmpty(*args, "command").find("orig_arg_cmd") ==
              std::string::npos);
      }
    }
  }

  struct ExpectRow {
    std::string_view id;
    std::string_view body;
  };
  const std::vector<ExpectRow> expected = {
      {"b_dlp_d", "[REDACTED] direct_body"},
      {"b_dlp_tc", "[REDACTED] tc_body"},
      {"b_arg_rw", "[REDACTED] rewritten_arg_out"},
  };
  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(reqs.size() >= 2U);
  for (const auto& e : expected) {
    CAPTURE(e.id);
    const auto* rec = pike::test::MustHookToolRecord(env.C().Snapshot(), e.id);
    CHECK(rec->success);
    CHECK(rec->content == e.body);
    if (e.id == std::string_view{"b_arg_rw"}) {
      CHECK(rec->arguments_json.find("rewritten_arg_out") != std::string::npos);
    }
    const auto* tm = pike::test::FindToolResultMessage(reqs.back(), e.id);
    REQUIRE(tm != nullptr);
    if (tm != nullptr) CHECK(tm->content == e.body);
  }
}

namespace hook_post_tool_test {

std::string BigSpillCommand() {
  return "python3 -c \"import sys; sys.stdout.write('SECRET_TOKEN_12345' + "
         "'x'*80000)\"";
}

}  // namespace hook_post_tool_test

TEST_CASE(
    "Hook post_tool_use: updated_output clears spilled_output_path and "
    "structured spill_path on direct and tool_call bash spill") {
  using namespace hook_post_tool_test;

  SUBCASE("spilled direct and tool_call bash fully redacted and path cleared") {
    PostToolEnv env;
    const std::string chain_log = env.root.Path() + "/spill_chain.jsonl";
    const std::string h1_path = WriteSpillSpyHook(
        env.root.Path(), chain_log, "h1", "'CLEAN_SANITIZED_BASH_BODY'");
    const std::string h2_path =
        WriteSpillSpyHook(env.root.Path(), chain_log, "h2", "t['output']");
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("sp-h1", h1_path, "bash"),
         pike::test::BuildHookJsonConfig("sp-h2", h2_path, "bash")});

    pike::ai::MockScript ms;
    ms.turns = {
        pike::test::ToolTurn({
            BashCall("b_sp_d", BigSpillCommand()),
            MakeToolCall("b_sp_tc", "tool_call",
                         WrapBashToolCallArgs(BigSpillCommand())),
        }),
        pike::test::TextTurn("dlp spill done"),
    };
    env.Open(std::move(ms), ExecutionPolicy::FullAccess(), true);

    std::vector<HookCompleted> completed;
    auto c_sub = OnPatch<HookCompleted>(
        env.C(), [&](const HookCompleted& h) { completed.push_back(h); });
    REQUIRE(env.SubmitSettled("spilled bash redaction"));

    for (const std::string_view n : {"sp-h1", "sp-h2"}) {
      int found = 0;
      for (const auto& c : completed) {
        if (c.name == n) {
          ++found;
          CHECK(c.status == "completed");
        }
      }
      CHECK(found == 2);
    }

    const auto chain = pike::test::ReadHookJsonLines(chain_log);
    REQUIRE(chain.size() == 4U);
    int direct_entries = 0;
    int tc_entries = 0;
    std::string unredacted_spill_file;
    for (const auto& v : chain) {
      const std::string h = StrOrEmpty(v, "h");
      const std::string route = StrOrEmpty(v, "route");
      CHECK(route != "script");
      if (route == "direct") ++direct_entries;
      if (route == "tool_call") ++tc_entries;
      if (h == "h1") {
        CHECK(OptBool(v, "has_spill_key") == std::optional<bool>{true});
        const auto sv = OptStr(v, "spill_val");
        REQUIRE(sv.has_value());
        if (sv.has_value()) {
          unredacted_spill_file = *sv;
          CHECK(pike::test::HookFileExists(*sv));
          CHECK(ReadFileOrEmpty(*sv).find("SECRET_TOKEN_12345") !=
                std::string::npos);
        }
        CHECK(StrOrEmpty(v, "out").find("SECRET_TOKEN_12345") !=
              std::string::npos);
      } else if (h == "h2") {
        CHECK(OptBool(v, "has_spill_key") == std::optional<bool>{false});
        CHECK(!OptStr(v, "spill_val").has_value());
        CHECK(!OptStr(v, "so_spill").has_value());
        CHECK(OptBool(v, "so_secret") == std::optional<bool>{false});
        CHECK(StrOrEmpty(v, "out") == "CLEAN_SANITIZED_BASH_BODY");
      }
    }
    CHECK(direct_entries == 2);
    CHECK(tc_entries == 2);
    REQUIRE_FALSE(unredacted_spill_file.empty());

    const auto& reqs = env.models->Inference().RecordedRequests();
    REQUIRE(!reqs.empty());
    for (const std::string_view id : {"b_sp_d", "b_sp_tc"}) {
      CAPTURE(id);
      const auto* rec = pike::test::MustHookToolRecord(env.C().Snapshot(), id);
      CHECK(rec->success);
      CHECK(rec->spilled_output_path.empty());
      CHECK(rec->content == "CLEAN_SANITIZED_BASH_BODY");
      CHECK(rec->details_json.find("spill_path") == std::string::npos);
      CHECK(rec->details_json.find(unredacted_spill_file) == std::string::npos);
      const auto* tm = pike::test::FindToolResultMessage(reqs.back(), id);
      REQUIRE(tm != nullptr);
      if (tm != nullptr) CHECK(tm->content == "CLEAN_SANITIZED_BASH_BODY");
    }
  }

  SUBCASE("no updated_output rewrite leaves output and spill path untouched") {
    PostToolEnv env;
    const std::string ctx_only = pike::test::WriteHookTestScript(
        env.root.Path(), "ctx_only.sh",
        "echo '{\"additional_context\":\"CTX_NO_REWRITE_SPILL\"}'\n", false);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("ctx-only", ctx_only, "bash")});

    pike::ai::MockScript ms;
    ms.turns = {pike::test::ToolTurn({BashCall("b_norw", BigSpillCommand())}),
                pike::test::TextTurn("done")};
    env.Open(std::move(ms), ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled("no rewrite spill"));

    const auto* rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_norw");
    CHECK(rec->success);
    CHECK_FALSE(rec->spilled_output_path.empty());
    CHECK(pike::test::HookFileExists(rec->spilled_output_path));
    CHECK(rec->content.find("SECRET_TOKEN_12345") != std::string::npos);
    CHECK(rec->content.find("CTX_NO_REWRITE_SPILL") != std::string::npos);
    CHECK(rec->details_json.find(rec->spilled_output_path) !=
          std::string::npos);
  }
}

TEST_CASE(
    "Hook post_tool_use: updated_output redacts nested Script Execution bash "
    "structured_json and inner spill_path") {
  using namespace hook_post_tool_test;

  SUBCASE("nested bash updated_output rewrites before script_json packing") {
    PostToolEnv env;
    const std::string h1_log = env.root.Path() + "/nest_small_h1.jsonl";
    const std::string h1_py = pike::test::WriteHookTestScript(
        env.root.Path(), "nest_small_redact.py",
        "import json, sys\n"
        "o = json.loads(sys.stdin.read())\n"
        "if o['route'] != 'script':\n"
        "    sys.exit(0)\n"
        "t = o['tool']\n"
        "with open(" +
            pike::json::QuoteString(h1_log) +
            ", 'a') as f:\n"
            "    f.write(json.dumps({'out': t['output'], 'so_out': "
            "(t.get('structured_output') or {}).get('output')}) + '\\n')\n"
            "out = t['output'].replace('SECRET_TOKEN_12345', 'NEST_DLP_OK')\n"
            "print(json.dumps({'updated_output': out}))\n",
        true);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("nest-redact", h1_py, "bash")});

    const std::string code =
        "const r = await tools.bash({command:'printf SECRET_TOKEN_12345'});"
        "text('OUT=' + r.output + '|HAS_SP=' + ('spill_path' in r));";
    pike::ai::MockScript ms;
    ms.turns = {pike::test::ToolTurn({CodemodeCall("cm_nest_sm", code)}),
                pike::test::TextTurn("done")};
    env.Open(std::move(ms), ExecutionPolicy::FullAccess(), true);

    std::vector<HookCompleted> completed;
    auto c_sub = OnPatch<HookCompleted>(
        env.C(), [&](const HookCompleted& h) { completed.push_back(h); });
    REQUIRE(env.SubmitSettled("nested small redaction"));

    const auto* hc = FindCompletedByName(completed, "nest-redact");
    REQUIRE(hc != nullptr);
    if (hc != nullptr) CHECK(hc->status == "completed");

    const auto h1_lines = pike::test::ReadHookJsonLines(h1_log);
    REQUIRE(h1_lines.size() == 1U);
    CHECK(StrOrEmpty(h1_lines[0], "out") == StrOrEmpty(h1_lines[0], "so_out"));
    CHECK(StrOrEmpty(h1_lines[0], "out") == "SECRET_TOKEN_12345");

    const auto* rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_nest_sm");
    CAPTURE(rec->content);
    CHECK(rec->success);
    CHECK(rec->content.find("OUT=NEST_DLP_OK|HAS_SP=false") !=
          std::string::npos);
    CHECK(rec->content.find("SECRET_TOKEN_12345") == std::string::npos);
    const auto& reqs = env.models->Inference().RecordedRequests();
    REQUIRE(!reqs.empty());
    const auto* tm =
        pike::test::FindToolResultMessage(reqs.back(), "cm_nest_sm");
    REQUIRE(tm != nullptr);
    if (tm != nullptr) {
      CHECK(tm->content.find("OUT=NEST_DLP_OK|HAS_SP=false") !=
            std::string::npos);
      CHECK(tm->content.find("SECRET_TOKEN_12345") == std::string::npos);
    }
  }

  SUBCASE("spilling nested bash clears inner spill_path and secret") {
    PostToolEnv env;
    const std::string chain_log = env.root.Path() + "/nest_spill_chain.jsonl";
    const std::string h1_path = WriteSpillSpyHook(
        env.root.Path(), chain_log, "nh1",
        "('NEST_HEAD_SAFE' if 'SECRET_TOKEN_12345' in t['output'] else "
        "'MISSED_SECRET') + '_REDACTED_BODY'");
    const std::string h2_path = WriteSpillSpyHook(
        env.root.Path(), chain_log, "nh2", "'FINAL_NESTED_CLEAN'");
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("nest-sp-h1", h1_path, "bash"),
         pike::test::BuildHookJsonConfig("nest-sp-h2", h2_path, "bash")});

    const std::string big_cmd =
        "python3 -c \"import sys; sys.stdout.write('SECRET_TOKEN_12345' + "
        "'y'*1150000)\"";
    const std::string code =
        "const r = await tools.bash({command: " +
        pike::json::QuoteString(big_cmd) +
        "});"
        "text('OUT=' + r.output + '|SP=' + String(r.spill_path) + '|EC=' + "
        "r.exit_code);";
    pike::ai::MockScript ms;
    ms.turns = {pike::test::ToolTurn({CodemodeCall("cm_nest_sp", code)}),
                pike::test::TextTurn("done")};
    env.Open(std::move(ms), ExecutionPolicy::FullAccess(), true);

    std::vector<HookCompleted> completed;
    auto c_sub = OnPatch<HookCompleted>(
        env.C(), [&](const HookCompleted& h) { completed.push_back(h); });
    REQUIRE(env.SubmitSettled("nested spilling redaction"));

    for (const std::string_view n : {"nest-sp-h1", "nest-sp-h2"}) {
      const auto* c = FindCompletedByName(completed, n);
      REQUIRE(c != nullptr);
      if (c != nullptr) CHECK(c->status == "completed");
    }

    const auto chain = pike::test::ReadHookJsonLines(chain_log);
    REQUIRE(chain.size() == 2U);
    CHECK(StrOrEmpty(chain[0], "h") == "nh1");
    CHECK(StrOrEmpty(chain[1], "h") == "nh2");

    const auto inner_spill = OptStr(chain[0], "so_spill");
    REQUIRE(inner_spill.has_value());
    if (inner_spill.has_value()) {
      CHECK(pike::test::HookFileExists(*inner_spill));
      CHECK(ReadFileOrEmpty(*inner_spill).find("SECRET_TOKEN_12345") !=
            std::string::npos);
    }
    CHECK(StrOrEmpty(chain[0], "out").find("SECRET_TOKEN_12345") !=
          std::string::npos);

    CHECK(StrOrEmpty(chain[1], "out") == "NEST_HEAD_SAFE_REDACTED_BODY");
    CHECK(!OptStr(chain[1], "so_spill").has_value());
    CHECK(OptBool(chain[1], "so_secret") == std::optional<bool>{false});

    const auto* rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_nest_sp");
    REQUIRE(inner_spill.has_value());
    CAPTURE(rec->content);
    CHECK(rec->success);
    CHECK(rec->content.find("OUT=FINAL_NESTED_CLEAN|SP=undefined|EC=0") !=
          std::string::npos);
    CHECK(rec->content.find("SECRET_TOKEN_12345") == std::string::npos);
    CHECK(rec->content.find(*inner_spill) == std::string::npos);

    const auto& reqs = env.models->Inference().RecordedRequests();
    REQUIRE(!reqs.empty());
    const auto* tm =
        pike::test::FindToolResultMessage(reqs.back(), "cm_nest_sp");
    REQUIRE(tm != nullptr);
    if (tm != nullptr) {
      CHECK(tm->content.find("FINAL_NESTED_CLEAN") != std::string::npos);
      CHECK(tm->content.find("SECRET_TOKEN_12345") == std::string::npos);
      CHECK(tm->content.find(*inner_spill) == std::string::npos);
    }
  }
}

TEST_CASE(
    "Hook post_tool_use: updated_output on failed tools keeps failure status "
    "and redacts error text on direct and script routes") {
  using namespace hook_post_tool_test;
  PostToolEnv env;
  const std::string fail_redact = pike::test::WriteHookTestScript(
      env.root.Path(), "fail_redact.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "t = o['tool']\n"
      "if t['success']:\n"
      "    sys.exit(0)\n"
      "if t.get('output') == '' or 'sleep 5' in json.dumps(t['arguments']):\n"
      "    print(json.dumps({'updated_output': ''}))\n"
      "else:\n"
      "    print(json.dumps({'updated_output': "
      "'SAFE_REDACTED_FAILURE_TEXT'}))\n",
      true);
  env.WritePostHooks({pike::test::BuildHookJsonConfig(
      "fail-redact", fail_redact, "bash|read")});

  const std::string code =
      "try { await tools.read({path: 'SECRET_TOKEN_12345_nope_file.txt'});"
      " text('NO_THROW'); } catch (e) { text('CAUGHT=' + "
      "String(e && e.message ? e.message : e)); }";
  pike::ai::MockScript ms;
  ms.turns = {
      pike::test::ToolTurn({
          BashCall("b_fail_rw",
                   "printf 'SECRET_TOKEN_12345 before exit'; exit 9"),
          MakeToolCall(
              "b_empty_rw", "bash",
              R"({"command":"printf 'SECRET_TOKEN_12345 timeout_part'; sleep 5","timeout":1})"),
          CodemodeCall("cm_fail_rw", code),
      }),
      pike::test::TextTurn("failures done"),
  };
  env.Open(std::move(ms), ExecutionPolicy::FullAccess(), true);

  std::vector<HookCompleted> completed;
  auto c_sub = OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& h) { completed.push_back(h); });
  REQUIRE(env.SubmitSettled("failed tool redaction"));
  CHECK(completed.size() == 3U);
  for (const auto& c : completed) CHECK(c.status == "completed");

  const auto* rf =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "b_fail_rw");
  CAPTURE(rf->content);
  CHECK_FALSE(rf->success);
  CHECK(rf->content.find("SAFE_REDACTED_FAILURE_TEXT") != std::string::npos);
  CHECK(rf->content.find("SECRET_TOKEN_12345") == std::string::npos);
  CHECK(rf->error_message.find("SECRET_TOKEN_12345") == std::string::npos);

  const auto* re =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "b_empty_rw");
  CAPTURE(re->content);
  CHECK_FALSE(re->success);
  CHECK(re->content.find("SECRET_TOKEN_12345") == std::string::npos);
  CHECK(re->error_message.find("SECRET_TOKEN_12345") == std::string::npos);

  const auto* rc =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_fail_rw");
  CAPTURE(rc->content);
  CHECK(rc->success);
  CHECK(rc->content.find("CAUGHT=SAFE_REDACTED_FAILURE_TEXT") !=
        std::string::npos);
  CHECK(rc->content.find("SECRET_TOKEN_12345") == std::string::npos);
}

TEST_CASE(
    "Hook post_tool_use: additional_context and exit-2 feedback wrap in "
    "<hook_context> after updated_output without flipping success") {
  using namespace hook_post_tool_test;
  PostToolEnv env;
  const std::string h1_out_file = env.root.Path() + "/h1_out.txt";
  const std::string h2_out_file = env.root.Path() + "/h2_out.txt";

  const std::string h1_py = pike::test::WriteHookTestScript(
      env.root.Path(), "ctx_redact.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "out = o['tool']['output']\n"
      "with open(" +
          pike::json::QuoteString(h1_out_file) +
          ", 'w') as f:\n"
          "    f.write(out)\n"
          "print(json.dumps({'updated_output': "
          "out.replace('SECRET_TOKEN_12345', 'REDACTED_OK'), "
          "'additional_context': 'DIAG_1'}))\n",
      true);
  const std::string h2_py = pike::test::WriteHookTestScript(
      env.root.Path(), "exit2_feedback.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "with open(" +
          pike::json::QuoteString(h2_out_file) +
          ", 'w') as f:\n"
          "    f.write(o['tool']['output'])\n"
          "sys.stderr.write('LINT_FEEDBACK_2')\n"
          "sys.exit(2)\n",
      true);
  env.WritePostHooks(
      {pike::test::BuildHookJsonConfig("ctx-one", h1_py, "bash"),
       pike::test::BuildHookJsonConfig("ctx-two", h2_py, "bash")});

  env.Open({.turns = {pike::test::ToolTurn({BashCall(
                          "b_ctx", "printf 'SECRET_TOKEN_12345_RUN'")}),
                      pike::test::TextTurn("done")}},
           ExecutionPolicy::FullAccess(), true);

  std::vector<HookCompleted> completed;
  auto c_sub = OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& h) { completed.push_back(h); });

  REQUIRE(env.SubmitSettled("run hook context"));
  const auto* rec = pike::test::MustHookToolRecord(env.C().Snapshot(), "b_ctx");
  CHECK(rec->success);
  const std::string expected =
      "REDACTED_OK_RUN\n\n<hook_context>\nDIAG_1\n\nLINT_FEEDBACK_2\n"
      "</hook_context>";
  CAPTURE(rec->content);
  CHECK(rec->content == expected);
  CHECK(ReadFileOrEmpty(h1_out_file) == "SECRET_TOKEN_12345_RUN");
  CHECK(ReadFileOrEmpty(h2_out_file) == "REDACTED_OK_RUN");

  const auto& reqs = env.models->Inference().RecordedRequests();
  REQUIRE(reqs.size() >= 2U);
  const auto* tm = pike::test::FindToolResultMessage(reqs.back(), "b_ctx");
  REQUIRE(tm != nullptr);
  if (tm != nullptr) CHECK(tm->content == expected);

  const auto* c1 = FindCompletedByName(completed, "ctx-one");
  const auto* c2 = FindCompletedByName(completed, "ctx-two");
  REQUIRE(c1 != nullptr);
  REQUIRE(c2 != nullptr);
  if (c1 != nullptr) {
    CHECK(c1->event == "post_tool_use");
    CHECK(c1->tool_call_id == "b_ctx");
    CHECK(c1->status == "completed");
    CHECK(HasEntryText(*c1, "context", "DIAG_1"));
  }
  if (c2 != nullptr) {
    CHECK(c2->event == "post_tool_use");
    CHECK(c2->tool_call_id == "b_ctx");
    CHECK(c2->status == "blocked");
    CHECK(HasEntryText(*c2, "feedback", "LINT_FEEDBACK_2"));
  }
}

TEST_CASE(
    "Hook post_tool_use: nested codemode <hook_context> aggregates onto outer "
    "result beside #183 pre context without double-append or leaks") {
  using namespace hook_post_tool_test;
  PostToolEnv env;
  const std::string outer_seen_file = env.root.Path() + "/outer_post_seen.txt";

  const std::string pre_py = pike::test::WriteHookTestScript(
      env.root.Path(), "pre_nest_ctx.py",
      "import json\n"
      "print(json.dumps({'additional_context': 'PRE_NEST_CTX'}))\n",
      true);
  const std::string post_py = pike::test::WriteHookTestScript(
      env.root.Path(), "post_nest_ctx.py",
      "import json\n"
      "print(json.dumps({'additional_context': 'POST_NEST_CTX'}))\n",
      true);
  const std::string outer_post_py = pike::test::WriteHookTestScript(
      env.root.Path(), "outer_post_rw.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "code = o['tool']['arguments'].get('code', '')\n"
      "if 'rewrite_outer_marker' in code:\n"
      "    with open(" +
          pike::json::QuoteString(outer_seen_file) +
          ", 'w') as f:\n"
          "        f.write(o['tool']['output'])\n"
          "    print(json.dumps({'updated_output': 'OUTER_REWRITTEN'}))\n",
      true);

  env.WritePostHooks(
      {pike::test::BuildHookJsonConfig("post-nest", post_py, "bash"),
       pike::test::BuildHookJsonConfig("outer-post-rw", outer_post_py,
                                       "codemode")},
      {pike::test::BuildHookJsonConfig("pre-nest", pre_py, "bash")});

  const std::string inner_code =
      "const r = await tools.bash({command: 'printf inner_body_one'});"
      "// rewrite_outer_marker\n"
      "const r2 = await tools.bash({command: 'printf inner_body_two'});"
      "text('JS_SAW=' + r.output.trim() + ',' + r2.output.trim());";

  env.Open({.turns = {pike::test::ToolTurn(
                          {CodemodeCall("cm_nest_ctx", inner_code)}),
                      pike::test::TextTurn("outer one done"),
                      pike::test::ToolTurn({CodemodeCall(
                          "cm_clean_ctx", "text('CLEAN_OUTER');")}),
                      pike::test::TextTurn("outer two done")}},
           ExecutionPolicy::FullAccess(), true);

  REQUIRE(env.SubmitSettled("outer one"));
  const std::string outer_seen = ReadFileOrEmpty(outer_seen_file);
  CAPTURE(outer_seen);
  CHECK(outer_seen.find("JS_SAW=inner_body_one,inner_body_two") !=
        std::string::npos);
  CHECK(outer_seen.find("<hook_context>") == std::string::npos);
  CHECK(outer_seen.find("PRE_NEST_CTX") == std::string::npos);
  CHECK(outer_seen.find("POST_NEST_CTX") == std::string::npos);

  const auto* r1 =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_nest_ctx");
  CAPTURE(r1->content);
  CHECK(r1->success);
  CHECK(r1->content.find("OUTER_REWRITTEN") != std::string::npos);
  CHECK(r1->content.find("<hook_context>") != std::string::npos);
  CHECK(CountOccurrences(r1->content, "PRE_NEST_CTX") == 2U);
  CHECK(CountOccurrences(r1->content, "POST_NEST_CTX") == 2U);

  const auto& reqs1 = env.models->Inference().RecordedRequests();
  REQUIRE(reqs1.size() >= 2U);
  const auto* tm1 =
      pike::test::FindToolResultMessage(reqs1.back(), "cm_nest_ctx");
  REQUIRE(tm1 != nullptr);
  if (tm1 != nullptr) {
    CHECK(tm1->content.find("POST_NEST_CTX") != std::string::npos);
    CHECK(tm1->content.find("PRE_NEST_CTX") != std::string::npos);
  }

  REQUIRE(env.SubmitSettled("outer two"));
  const auto* r2 =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_clean_ctx");
  CAPTURE(r2->content);
  CHECK(r2->content.find("CLEAN_OUTER") != std::string::npos);
  CHECK(r2->content.find("<hook_context>") == std::string::npos);
  CHECK(r2->content.find("PRE_NEST_CTX") == std::string::npos);
  CHECK(r2->content.find("POST_NEST_CTX") == std::string::npos);
}

TEST_CASE(
    "Hook post_tool_use: <hook_context> Output Spill budgeting spills large "
    "context and keeps small context inline") {
  using namespace hook_post_tool_test;
  std::string big_ctx = "HEAD_HOOK_SPILL_CTX\n";
  for (int i = 0; i < 300; ++i) {
    big_ctx += "diagnostic line payload " + std::to_string(i) + " abcdefgh\n";
  }
  big_ctx += "TAIL_HOOK_SPILL_CTX";
  REQUIRE(big_ctx.size() > 10000U);

  const auto inner_block = [](const std::string& content) -> std::string {
    const std::size_t b = content.find("<hook_context>\n");
    if (b == std::string::npos) return "";
    const std::size_t start = b + std::string_view{"<hook_context>\n"}.size();
    const std::size_t e = content.find("\n</hook_context>", start);
    if (e == std::string::npos) return "";
    return content.substr(start, e - start);
  };
  const auto setup_big_hook = [&](PostToolEnv& env, std::string_view name) {
    const std::string payload_file =
        env.root.Path() + "/" + std::string{name} + "_payload.txt";
    WriteFile(payload_file, big_ctx);
    const std::string py = pike::test::WriteHookTestScript(
        env.root.Path(), std::string{name} + ".py",
        "import json\n"
        "with open(" +
            pike::json::QuoteString(payload_file) +
            ") as f:\n"
            "    txt = f.read()\n"
            "print(json.dumps({'additional_context': txt}))\n",
        true);
    env.WritePostHooks({pike::test::BuildHookJsonConfig(name, py, "bash")});
  };

  SUBCASE("over-budget context spills and references recovery file") {
    PostToolEnv env;
    setup_big_hook(env, "big-ctx-spill");
    env.Open({.turns = {pike::test::ToolTurn({BashCall("b_spctx", "echo ok")}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled());

    const auto* rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_spctx");
    CHECK(rec->success);
    const std::string inner = inner_block(rec->content);
    CAPTURE(inner);
    REQUIRE_FALSE(inner.empty());
    CHECK(inner.size() <= 10000U);
    CHECK(inner.find("HEAD_HOOK_SPILL_CTX") != std::string::npos);
    CHECK(inner.find("TAIL_HOOK_SPILL_CTX") != std::string::npos);

    const std::string anchor = "full output in ";
    const std::size_t ap = inner.find(anchor);
    REQUIRE(ap != std::string::npos);
    const std::size_t path_start = ap + anchor.size();
    const std::size_t path_end = inner.find(']', path_start);
    REQUIRE(path_end != std::string::npos);
    const std::string spill_path =
        inner.substr(path_start, path_end - path_start);
    CHECK(pike::test::HookFileExists(spill_path));
    CHECK(ReadFileOrEmpty(spill_path) == big_ctx);
  }

  SUBCASE("small context stays inline verbatim") {
    PostToolEnv env;
    const std::string small = "SMALL_POST_HOOK_CTX";
    const std::string py = pike::test::WriteHookTestScript(
        env.root.Path(), "small_ctx_hook.py",
        "import json\n"
        "print(json.dumps({'additional_context': 'SMALL_POST_HOOK_CTX'}))\n",
        true);
    env.WritePostHooks(
        {pike::test::BuildHookJsonConfig("small-post-ctx", py, "bash")});
    env.Open({.turns = {pike::test::ToolTurn({BashCall("b_spctx0", "echo ok")}),
                        pike::test::TextTurn("done")}},
             ExecutionPolicy::FullAccess(), true);
    REQUIRE(env.SubmitSettled());

    const auto* rec =
        pike::test::MustHookToolRecord(env.C().Snapshot(), "b_spctx0");
    CHECK(rec->success);
    CHECK(inner_block(rec->content) == small);
    CHECK(rec->content.find("bytes omitted") == std::string::npos);
  }
}

TEST_CASE(
    "Hook post_tool_use: failing hooks follow on_error warn/ignore without "
    "corrupting tool outcome and deny downgrades to warn") {
  using namespace hook_post_tool_test;
  PostToolEnv env;

  const std::string bad_json_py =
      pike::test::WriteHookTestScript(env.root.Path(), "bad_json_hook.py",
                                      "import sys\n"
                                      "sys.stdin.read()\n"
                                      "print('this is { not json')\n",
                                      true);
  const std::string exit1_ignore_py =
      pike::test::WriteHookTestScript(env.root.Path(), "exit1_ignore.py",
                                      "import sys\n"
                                      "sys.stdin.read()\n"
                                      "sys.stderr.write('silent_fail_detail')\n"
                                      "sys.exit(1)\n",
                                      true);
  const std::string exit1_deny_py = pike::test::WriteHookTestScript(
      env.root.Path(), "exit1_deny_cfg.py",
      "import sys\n"
      "sys.stdin.read()\n"
      "sys.stderr.write('deny_cfg_fail_detail')\n"
      "sys.exit(1)\n",
      true);
  const std::string good_py = pike::test::WriteHookTestScript(
      env.root.Path(), "good_after_err.py",
      "import json, sys\n"
      "sys.stdin.read()\n"
      "print(json.dumps({'updated_output': 'SURVIVED_HOOK_ERRORS'}))\n",
      true);

  env.WritePostHooks({
      pike::test::BuildHookJsonConfig("h-warn-badjson", bad_json_py, "bash"),
      pike::test::BuildHookJsonConfig("h-ignore-exit1", exit1_ignore_py, "bash",
                                      R"({"on_error":"ignore"})"),
      pike::test::BuildHookJsonConfig("h-deny-cfg", exit1_deny_py, "bash",
                                      R"({"on_error":"deny"})"),
      pike::test::BuildHookJsonConfig("h-good", good_py, "bash"),
  });

  env.Open({.turns = {pike::test::ToolTurn(
                          {BashCall("b_errs", "printf 'original_output'")}),
                      pike::test::TextTurn("done")}},
           ExecutionPolicy::FullAccess(), true);

  std::vector<HookCompleted> completed;
  auto c_sub = OnPatch<HookCompleted>(
      env.C(), [&](const HookCompleted& h) { completed.push_back(h); });

  REQUIRE(env.SubmitSettled());
  CHECK(env.C().Snapshot().last_outcome == RunOutcome::kCompleted);
  CHECK(pike::test::MustHookToolRecord(env.C().Snapshot(), "b_errs")->success);
  CHECK(pike::test::MustHookToolRecord(env.C().Snapshot(), "b_errs")->content ==
        "SURVIVED_HOOK_ERRORS");

  const auto* cw = FindCompletedByName(completed, "h-warn-badjson");
  const auto* ci = FindCompletedByName(completed, "h-ignore-exit1");
  const auto* cd = FindCompletedByName(completed, "h-deny-cfg");
  const auto* cg = FindCompletedByName(completed, "h-good");
  REQUIRE(cw != nullptr);
  REQUIRE(ci != nullptr);
  REQUIRE(cd != nullptr);
  REQUIRE(cg != nullptr);
  if (cw != nullptr) {
    CHECK(cw->status == "failed");
    CHECK(cw->event == "post_tool_use");
    CHECK(HasEntryText(*cw, "warning", "invalid hook stdout"));
  }
  if (ci != nullptr) {
    CHECK(ci->status == "failed");
    CHECK(ci->entries.empty());
  }
  if (cd != nullptr) {
    CHECK(cd->status == "failed");
    CHECK(HasEntryText(*cd, "warning", "deny_cfg_fail_detail"));
    CHECK_FALSE(HasEntryText(*cd, "error", "deny_cfg_fail_detail"));
  }
  if (cg != nullptr) CHECK(cg->status == "completed");
}

TEST_CASE(
    "Hook post_tool_use context: batch total budget caps nested script hook "
    "contexts and spills combined batch") {
  using namespace hook_post_tool_test;
  PostToolEnv env;
  const std::string inner_py = pike::test::WriteHookTestScript(
      env.root.Path(), "nested_batch_post.py",
      "import json, sys\n"
      "o = json.loads(sys.stdin.read())\n"
      "cmd = o['tool']['arguments'].get('command', '')\n"
      "tag = 'TWO' if 'second' in cmd else 'ONE'\n"
      "print(json.dumps({'additional_context': 'NEST_BATCH_HEAD_' + tag + "
      "'_' + 'n' * 5200 + '_NEST_BATCH_TAIL_' + tag}))\n",
      true);
  env.WritePostHooks(
      {pike::test::BuildHookJsonConfig("nested-batch-post", inner_py, "bash")});
  const std::string code =
      "await tools.bash({command: 'echo first_inner'});"
      "await tools.bash({command: 'echo second_inner'});"
      "text('NESTED_BATCH_DONE');";
  env.Open(
      {.turns = {pike::test::ToolTurn({CodemodeCall("cm_nested_batch", code)}),
                 pike::test::TextTurn("done")}},
      ExecutionPolicy::FullAccess(), true);
  REQUIRE(env.SubmitSettled());
  const auto* r =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_nested_batch");
  REQUIRE(r != nullptr);
  CAPTURE(r->content);
  CHECK(r->success);
  const std::size_t block_pos = r->content.find("<hook_context>");
  REQUIRE(block_pos != std::string::npos);
  CHECK(r->content.size() - block_pos <= 10000U);
  const std::string anchor = "bytes omitted; full output in ";
  const std::size_t p = r->content.find(anchor);
  REQUIRE(p != std::string::npos);
  const std::size_t start = p + anchor.size();
  const std::size_t end = r->content.find(']', start);
  REQUIRE(end != std::string::npos);
  const std::string spill_path = r->content.substr(start, end - start);
  CHECK(pike::test::HookFileExists(spill_path));
  const std::string spilled = ReadFileOrEmpty(spill_path);
  CHECK(spilled.find("NEST_BATCH_HEAD_ONE_") != std::string::npos);
  CHECK(spilled.find("_NEST_BATCH_TAIL_TWO") != std::string::npos);
  CHECK(spilled.size() > 10000U);
}

TEST_CASE(
    "Hook post_tool_use context: small nested script hook batch stays "
    "unchanged") {
  using namespace hook_post_tool_test;
  PostToolEnv env;
  const std::string inner_py = pike::test::WriteHookTestScript(
      env.root.Path(), "nested_small_post.py",
      "import json, sys\n"
      "sys.stdin.read()\n"
      "print(json.dumps({'additional_context': 'NESTED_SMALL_CTX'}))\n",
      true);
  env.WritePostHooks(
      {pike::test::BuildHookJsonConfig("nested-small-post", inner_py, "bash")});
  env.Open({.turns = {pike::test::ToolTurn({CodemodeCall(
                          "cm_nested_small",
                          "await tools.bash({command: 'echo one_inner'});"
                          "text('SMALL_NESTED_DONE');")}),
                      pike::test::TextTurn("done")}},
           ExecutionPolicy::FullAccess(), true);
  REQUIRE(env.SubmitSettled());
  const auto* r =
      pike::test::MustHookToolRecord(env.C().Snapshot(), "cm_nested_small");
  REQUIRE(r != nullptr);
  CAPTURE(r->content);
  CHECK(r->success);
  CHECK(r->content.find("NESTED_SMALL_CTX") != std::string::npos);
  CHECK(r->content.find("bytes omitted") == std::string::npos);
  CHECK(r->content.find("full output in") == std::string::npos);
}
