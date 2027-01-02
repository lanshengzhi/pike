#include "HookTestHelpers.hpp"
#include "ProcTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/HookRunner.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hook_runner_test {

using namespace std::chrono_literals;
using pike::EventLoop;
using pike::config::HookErrorPolicy;
using pike::config::HookSource;
using pike::test::ReadPidFile;
using pike::test::TempDir;
using pike::tools::HookCompleted;
using pike::tools::HookDecision;
using pike::tools::HookEntry;
using pike::tools::HookEventKind;
using pike::tools::HookRunner;
using pike::tools::HookRunRequest;
using pike::tools::HookRunSummary;
using pike::tools::HookStarted;

pike::config::HookDefinition MakeHook(const std::string& script,
                                      std::string name = {},
                                      HookSource source = HookSource::kUser) {
  pike::config::HookDefinition def{};
  def.name = std::move(name);
  def.command = {script};
  def.source = source;
  def.timeout_ms = 2000;
  return def;
}

HookRunRequest BaseRequest(HookEventKind kind,
                           std::vector<pike::config::HookDefinition> hooks,
                           const std::string& cwd) {
  HookRunRequest req{};
  req.event_kind = kind;
  req.hooks = std::move(hooks);
  req.context.session_id = "sess-hook-1";
  req.context.turn_id = "turn-hook-1";
  req.context.cwd = cwd;
  req.context.model = "mock-model";
  req.context.execution_policy = "full_access";
  return req;
}

HookRunSummary RunSync(EventLoop& loop, HookRunner& runner,
                       HookRunRequest req) {
  return pike::test::RunTaskSync(loop, runner.RunSync(std::move(req)),
                                 std::chrono::seconds{15});
}

struct ProgressLog {
  HookRunner* runner{nullptr};
  std::vector<HookStarted> started{};
  std::vector<HookCompleted> completed{};

  ProgressLog() = default;
  ProgressLog(const ProgressLog&) = delete;
  ProgressLog& operator=(const ProgressLog&) = delete;
  ~ProgressLog() {
    if (runner != nullptr) runner->SetObservers({}, {});
  }

  void Attach(HookRunner& r) {
    runner = &r;
    r.SetObservers([this](const HookStarted& s) { started.push_back(s); },
                   [this](const HookCompleted& c) { completed.push_back(c); });
  }
};

}  // namespace hook_runner_test

TEST_CASE("HookRunner: protocol exit 0 pass, JSON decisions, and trust fold") {
  using namespace hook_runner_test;
  EventLoop loop;
  TempDir dir;
  HookRunner runner{loop};
  ProgressLog log;
  log.Attach(runner);

  SUBCASE("empty and whitespace stdout map to pass") {
    auto blank = pike::test::WriteHookTestScript(dir.Path(), "blank.sh",
                                                 "cat >/dev/null\nexit 0\n");
    auto ws = pike::test::WriteHookTestScript(dir.Path(), "ws.sh",
                                              "printf '  \\n\\t\\n'\n");
    auto s = RunSync(loop, runner,
                     BaseRequest(HookEventKind::kPreToolUse,
                                 {MakeHook(blank), MakeHook(ws)}, dir.Path()));
    REQUIRE(s.outcomes.size() == 2U);
    CHECK(s.outcomes[0].decision == HookDecision::kPass);
    CHECK(s.outcomes[1].decision == HookDecision::kPass);
    CHECK_FALSE(s.outcomes[0].hook_error);
    REQUIRE(log.started.size() == 2U);
    REQUIRE(log.completed.size() == 2U);
    CHECK(log.completed[0].status == "completed");
    CHECK(log.started[0].hook_run_id == log.completed[0].hook_run_id);
    CHECK_FALSE(log.started[0].hook_run_id.empty());
  }

  SUBCASE("explicit decisions, optional fields, and project allow downgrade") {
    auto allow_u = pike::test::WriteHookTestScript(
        dir.Path(), "allow_u.sh",
        "echo '{\"decision\":\"allow\",\"reason\":\"safe cmd\","
        "\"system_message\":\"auto-approved\",\"additional_context\":"
        "\"ctx-data\"}'\n");
    auto ask_u = pike::test::WriteHookTestScript(
        dir.Path(), "ask_u.sh",
        "echo '{\"decision\":\"ask\",\"reason\":\"check please\"}'\n");
    auto deny_u = pike::test::WriteHookTestScript(
        dir.Path(), "deny_u.sh",
        "echo '{\"decision\":\"deny\",\"reason\":\"blocked cmd\"}'\n");
    auto pass_explicit = pike::test::WriteHookTestScript(
        dir.Path(), "pass.sh", "echo '{\"decision\":\"pass\"}'\n");
    auto no_dec = pike::test::WriteHookTestScript(
        dir.Path(), "nodec.sh", "echo '{\"reason\":\"only reason\"}'\n");

    auto h1 = MakeHook(allow_u, "u-allow", HookSource::kUser);
    h1.status_message = "checking safety";
    auto h2 = MakeHook(ask_u, "u-ask", HookSource::kUser);
    auto h3 = MakeHook(deny_u, "u-deny", HookSource::kUser);
    auto h4 = MakeHook(pass_explicit, "u-pass", HookSource::kUser);
    auto h5 = MakeHook(no_dec, "u-nodec", HookSource::kUser);
    auto req = BaseRequest(HookEventKind::kPreToolUse, {h1, h2, h3, h4, h5},
                           dir.Path());
    req.tool_call_id = "tc-42";
    auto s = RunSync(loop, runner, std::move(req));
    REQUIRE(s.outcomes.size() == 5U);
    CHECK(s.outcomes[0].decision == HookDecision::kAllow);
    CHECK(s.outcomes[0].reason == "safe cmd");
    CHECK(s.outcomes[0].system_message == "auto-approved");
    CHECK(s.outcomes[0].additional_context == "ctx-data");
    CHECK(s.outcomes[1].decision == HookDecision::kAsk);
    CHECK(s.outcomes[2].decision == HookDecision::kDeny);
    CHECK(s.outcomes[2].reason == "blocked cmd");
    CHECK(s.outcomes[3].decision == HookDecision::kPass);
    CHECK(s.outcomes[4].decision == HookDecision::kPass);
    CHECK(s.outcomes[4].reason == "only reason");

    REQUIRE(log.completed.size() == 5U);
    CHECK(log.completed[0].status == "completed");
    CHECK(log.completed[2].status == "blocked");
    CHECK(log.completed[0].tool_call_id == "tc-42");
    CHECK(log.completed[0].status_message == "checking safety");
    CHECK(pike::test::HookHasEntry(log.completed[0].entries, "system_message",
                                   "auto-approved"));
    CHECK(pike::test::HookHasEntry(log.completed[2].entries, "feedback",
                                   "blocked cmd"));
    // additional_context projects a context entry; system_message never does.
    CHECK(pike::test::HookHasEntry(log.completed[0].entries, "context",
                                   "ctx-data"));
    CHECK_FALSE(pike::test::HookHasEntry(log.completed[0].entries, "context",
                                         "auto-approved"));
    CHECK_FALSE(pike::test::HookHasEntry(log.completed[1].entries, "context"));

    // Project-scoped allow downgrades to pass; project ask and deny stay.
    log.started.clear();
    log.completed.clear();
    auto p_allow = MakeHook(allow_u, "p-allow", HookSource::kProject);
    auto p_ask = MakeHook(ask_u, "p-ask", HookSource::kProject);
    auto s2 = RunSync(
        loop, runner,
        BaseRequest(HookEventKind::kPreToolUse, {p_allow, p_ask}, dir.Path()));
    REQUIRE(s2.outcomes.size() == 2U);
    CHECK(s2.outcomes[0].decision == HookDecision::kPass);
    CHECK(s2.outcomes[1].decision == HookDecision::kAsk);
    CHECK(s2.outcomes[0].source == HookSource::kProject);
    REQUIRE(log.started.size() == 2U);
    CHECK(log.started[0].source == "project");
    CHECK(log.started[1].status_message.empty());
  }

  SUBCASE("deterministic order and default hook names") {
    const std::string order_file = dir.Path() + "/order.txt";
    auto mk = [&](std::string_view tag, std::string_view script_name) {
      auto p = pike::test::WriteHookTestScript(
          dir.Path(), script_name,
          "printf '%s\\n' '" + std::string{tag} + "' >> \"" + order_file +
              "\"\nexit 0\n");
      auto def = MakeHook(p, "", HookSource::kUser);
      def.env["ORDER_FILE"] = order_file;
      return def;
    };
    auto a = mk("first", "a.sh");
    auto b = mk("second", "b.sh");
    auto c = mk("third", "c.sh");
    auto s =
        RunSync(loop, runner,
                BaseRequest(HookEventKind::kPreToolUse, {a, b, c}, dir.Path()));
    REQUIRE(s.outcomes.size() == 3U);
    auto text = pike::ReadFileToString(order_file);
    REQUIRE(text.has_value());
    CHECK(*text == "first\nsecond\nthird\n");
    CHECK_FALSE(s.outcomes[0].name.empty());
  }

  SUBCASE(
      "exit 0 decodes additional_context, updated_arguments, updated_output "
      "types") {
    auto ok = pike::test::WriteHookTestScript(
        dir.Path(), "okfields.sh",
        "echo '{\"additional_context\":\"ctx\",\"updated_arguments\":"
        "{\"command\":\"ls\"},\"updated_output\":\"new out\"}'\n");
    auto s = RunSync(
        loop, runner,
        BaseRequest(HookEventKind::kPreToolUse, {MakeHook(ok)}, dir.Path()));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK_FALSE(s.outcomes[0].hook_error);
    CHECK(s.outcomes[0].additional_context == "ctx");
    REQUIRE(s.outcomes[0].updated_arguments_json.has_value());
    CHECK(s.outcomes[0].updated_arguments_json->find("\"ls\"") !=
          std::string::npos);
    REQUIRE(s.outcomes[0].updated_output.has_value());
    CHECK(*s.outcomes[0].updated_output == "new out");
  }
}

TEST_CASE("HookRunner: stdin wire fields, environment isolation, and pipes") {
  using namespace hook_runner_test;
  EventLoop loop;
  TempDir dir;
  HookRunner runner{loop};

  SUBCASE("stdin common/tool fields and PIKE_* environment are exact") {
    const std::string dump_path = dir.Path() + "/dump.json";
    const std::string py_body = R"PY(
import json, os, sys
raw = sys.stdin.read()
obj = json.loads(raw)
env = {k: os.environ.get(k) for k in [
    "PIKE_EVENT", "PIKE_SESSION_ID", "PIKE_TURN_ID", "PIKE_CWD",
    "PIKE_HOOK_SOURCE", "PIKE_HOOK_DEPTH", "PIKE_TOOL_NAME",
    "CUSTOM_OVERLAY", "LEAKY_SHELL_KEY", "OVERRIDDEN_PIKE"
]}
with open(os.environ["DUMP_FILE"], "w") as f:
    json.dump({"stdin": obj, "env": env, "cwd": os.getcwd()}, f)
print('{"decision":"pass","reason":"captured"}')
)PY";
    auto script = pike::test::WriteHookTestScript(dir.Path(), "capture.py",
                                                  py_body, true);
    auto def = MakeHook(script, "cap-hook", HookSource::kExplicit);
    def.env["DUMP_FILE"] = dump_path;
    def.env["CUSTOM_OVERLAY"] = "custom-val";
    def.env["OVERRIDDEN_PIKE"] = "from-hook-env";
    // PIKE_CWD override via hook env is allowed by spec ordering ("merged atop
    // inherited environment and Pike PIKE_* vars").

    HookRunRequest req =
        BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path());
    req.matcher_subject = "bash";
    req.tool_call_id = "tc-1";
    req.parent_tool_call_id = "tc-parent";
    req.route = "script";
    req.context.session_locator = "loc-123";
    req.context.session_id = "sess-xyz";
    req.context.turn_id = "turn-xyz";
    req.extra_env_unset = {"LEAKY_SHELL_KEY"};
    req.write_event_fields = [](pike::json::Writer& w) {
      w.BeginObject("tool");
      w.Field("name", "bash");
      w.Field("arguments", pike::json::RawJson{R"({"command":"echo hi"})"});
      w.StrArrayField("target_paths", {"/a", "/b"});
      w.Field("read_only", false);
      w.EndObject();
    };

    auto s = RunSync(loop, runner, std::move(req));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK(s.outcomes[0].decision == HookDecision::kPass);

    auto dump =
        pike::json::ParseDoc(pike::ReadFileToString(dump_path).value_or(""));
    REQUIRE(dump.has_value());
    const auto root = dump->Root();
    const auto st = root.Find("stdin");
    REQUIRE(st.IsObject());
    CHECK(st.GetString("event") ==
          std::optional<std::string_view>{"pre_tool_use"});
    CHECK(st.GetString("session_id") ==
          std::optional<std::string_view>{"sess-xyz"});
    CHECK(st.GetString("turn_id") ==
          std::optional<std::string_view>{"turn-xyz"});
    CHECK(st.GetString("cwd") == std::optional<std::string_view>{dir.Path()});
    CHECK(st.GetString("session_locator") ==
          std::optional<std::string_view>{"loc-123"});
    CHECK(st.GetString("model") ==
          std::optional<std::string_view>{"mock-model"});
    CHECK(st.GetString("execution_policy") ==
          std::optional<std::string_view>{"full_access"});
    CHECK(st.GetString("tool_call_id") ==
          std::optional<std::string_view>{"tc-1"});
    CHECK(st.GetString("parent_tool_call_id") ==
          std::optional<std::string_view>{"tc-parent"});
    CHECK(st.GetString("route") == std::optional<std::string_view>{"script"});
    const auto tool = st.Find("tool");
    REQUIRE(tool.IsObject());
    CHECK(tool.GetString("name") == std::optional<std::string_view>{"bash"});
    CHECK(tool.Find("arguments").IsObject());
    CHECK(tool.Find("arguments").GetString("command") ==
          std::optional<std::string_view>{"echo hi"});
    CHECK(tool.Find("read_only").IsBool());
    CHECK(tool.Find("target_paths").IsArray());

    const auto env = root.Find("env");
    REQUIRE(env.IsObject());
    CHECK(env.GetString("PIKE_EVENT") ==
          std::optional<std::string_view>{"pre_tool_use"});
    CHECK(env.GetString("PIKE_SESSION_ID") ==
          std::optional<std::string_view>{"sess-xyz"});
    CHECK(env.GetString("PIKE_TURN_ID") ==
          std::optional<std::string_view>{"turn-xyz"});
    CHECK(env.GetString("PIKE_CWD") ==
          std::optional<std::string_view>{dir.Path()});
    CHECK(env.GetString("PIKE_HOOK_SOURCE") ==
          std::optional<std::string_view>{"explicit"});
    CHECK(env.GetString("PIKE_HOOK_DEPTH") ==
          std::optional<std::string_view>{"1"});
    CHECK(env.GetString("PIKE_TOOL_NAME") ==
          std::optional<std::string_view>{"bash"});
    CHECK(env.GetString("CUSTOM_OVERLAY") ==
          std::optional<std::string_view>{"custom-val"});
    CHECK(env.Find("LEAKY_SHELL_KEY").IsNull());
    CHECK(root.GetString("cwd") == std::optional<std::string_view>{dir.Path()});

    // Null optionals serialize as JSON null, not strings.
    auto null_script = pike::test::WriteHookTestScript(
        dir.Path(), "nulls.py",
        "import json,sys\no=json.loads(sys.stdin.read())\n"
        "assert o['session_locator'] is None, o\n"
        "assert o['parent_tool_call_id'] is None, o\n"
        "print('{\"decision\":\"pass\"}')\n",
        true);
    auto nreq = BaseRequest(HookEventKind::kPreToolUse, {MakeHook(null_script)},
                            dir.Path());
    nreq.tool_call_id = "tc-null";
    nreq.route = "direct";
    auto ns = RunSync(loop, runner, std::move(nreq));
    REQUIRE(ns.outcomes.size() == 1U);
    CHECK_FALSE(ns.outcomes[0].hook_error);
    CHECK(ns.outcomes[0].decision == HookDecision::kPass);
  }

  SUBCASE("hook env overlays Pike PIKE_* variables last") {
    auto script = pike::test::WriteHookTestScript(
        dir.Path(), "overlay.sh",
        "printf '%s' \"$PIKE_CWD\" > \"$OUT_FILE\"\nexit 0\n");
    auto def = MakeHook(script);
    def.env["OUT_FILE"] = dir.Path() + "/cwd_override.txt";
    def.env["PIKE_CWD"] = "/hook/overridden/cwd";
    auto s =
        RunSync(loop, runner,
                BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path()));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK_FALSE(s.outcomes[0].hook_error);
    CHECK(
        pike::ReadFileToString(dir.Path() + "/cwd_override.txt").value_or("") ==
        "/hook/overridden/cwd");
  }

  SUBCASE("early stdin close is honored and child exit code still wins") {
    // Script exits immediately without reading a large stdin payload.
    auto deny_fast = pike::test::WriteHookTestScript(
        dir.Path(), "fast_deny.sh", "echo 'stop right there' >&2\nexit 2\n");
    auto allow_fast = pike::test::WriteHookTestScript(
        dir.Path(), "fast_allow.sh",
        "echo '{\"decision\":\"allow\"}'\nexit 0\n");
    const std::string big_text(256U * 1024U, 'q');
    for (const auto& script : {deny_fast, allow_fast}) {
      auto def = MakeHook(script);
      def.env["BIG_UNUSED"] = "1";
      auto req = BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path());
      req.write_event_fields = [big_text](pike::json::Writer& w) {
        w.Field("pad", big_text);
      };
      auto s = RunSync(loop, runner, std::move(req));
      REQUIRE(s.outcomes.size() == 1U);
      CHECK_FALSE(s.outcomes[0].cancelled);
      CHECK_FALSE(s.outcomes[0].hook_error);
      if (script == deny_fast) {
        CHECK(s.outcomes[0].decision == HookDecision::kDeny);
        CHECK(s.outcomes[0].reason == "stop right there");
      } else {
        CHECK(s.outcomes[0].decision == HookDecision::kAllow);
      }
    }
  }

  SUBCASE("non-blocking backpressure delivers multi-megabyte stdin") {
    auto script = pike::test::WriteHookTestScript(
        dir.Path(), "drain.py",
        "import json,sys\nraw=sys.stdin.read()\no=json.loads(raw)\n"
        "print(json.dumps({'decision':'ask','reason':str(len(o['pad']))}))\n",
        true);
    const std::string big_text(1500U * 1024U, 'z');
    auto req =
        BaseRequest(HookEventKind::kPreToolUse, {MakeHook(script)}, dir.Path());
    req.write_event_fields = [big_text](pike::json::Writer& w) {
      w.Field("pad", big_text);
    };
    auto s = RunSync(loop, runner, std::move(req));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK_FALSE(s.outcomes[0].hook_error);
    CHECK(s.outcomes[0].decision == HookDecision::kAsk);
    CHECK(s.outcomes[0].reason == std::to_string(big_text.size()));
  }
}

TEST_CASE("HookRunner: exit 2 shorthand, hook_error, and on_error policies") {
  using namespace hook_runner_test;
  EventLoop loop;
  TempDir dir;
  HookRunner runner{loop};

  SUBCASE(
      "exit 2 with stderr denies on blocking events and feeds back on "
      "post_tool_use") {
    auto ex2 = pike::test::WriteHookTestScript(
        dir.Path(), "ex2.sh", "echo '  policy violation  ' >&2\nexit 2\n");
    auto s = RunSync(
        loop, runner,
        BaseRequest(HookEventKind::kPreToolUse, {MakeHook(ex2)}, dir.Path()));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK(s.outcomes[0].decision == HookDecision::kDeny);
    CHECK(s.outcomes[0].reason == "policy violation");
    CHECK_FALSE(s.outcomes[0].hook_error);

    ProgressLog log;
    log.Attach(runner);
    auto post_s = RunSync(
        loop, runner,
        BaseRequest(HookEventKind::kPostToolUse, {MakeHook(ex2)}, dir.Path()));
    REQUIRE(post_s.outcomes.size() == 1U);
    CHECK(post_s.outcomes[0].decision == HookDecision::kPass);
    CHECK(post_s.outcomes[0].feedback == "policy violation");
    CHECK_FALSE(post_s.outcomes[0].hook_error);
    REQUIRE(log.completed.size() == 1U);
    CHECK(log.completed[0].status == "blocked");
    CHECK(pike::test::HookHasEntry(log.completed[0].entries, "feedback",
                                   "policy violation"));

    // user_prompt_submit and stop also block on exit 2 + stderr.
    for (auto kind : {HookEventKind::kUserPromptSubmit, HookEventKind::kStop}) {
      auto bs =
          RunSync(loop, runner, BaseRequest(kind, {MakeHook(ex2)}, dir.Path()));
      REQUIRE(bs.outcomes.size() == 1U);
      CHECK(bs.outcomes[0].decision == HookDecision::kDeny);
    }
  }

  SUBCASE("exit 2 blank stderr is hook_error") {
    auto ex2_blank = pike::test::WriteHookTestScript(
        dir.Path(), "ex2b.sh", "echo '   ' >&2\nexit 2\n");
    auto s = RunSync(loop, runner,
                     BaseRequest(HookEventKind::kPreToolUse,
                                 {MakeHook(ex2_blank)}, dir.Path()));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK(s.outcomes[0].hook_error);
    CHECK(s.outcomes[0].decision == HookDecision::kPass);  // default warn
    CHECK(s.outcomes[0].error_warned);
  }

  SUBCASE("a lost pre-tool status blocks even with the default policy") {
    const auto script = pike::test::WriteHookTestScript(dir.Path(), "lost.sh",
                                                        "sleep 0.05\nexit 0\n");
    const pike::test::ScopedLostChildStatus lost;
    const auto s = RunSync(loop, runner,
                           BaseRequest(HookEventKind::kPreToolUse,
                                       {MakeHook(script)}, dir.Path()));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK(s.outcomes[0].hook_error);
    CHECK(s.outcomes[0].decision == HookDecision::kDeny);
    CHECK(s.outcomes[0].error_detail.find("unknown") != std::string::npos);
  }

  SUBCASE("non-zero exit, signal, and spawn failure are hook_error") {
    auto ex1 = pike::test::WriteHookTestScript(dir.Path(), "ex1.sh",
                                               "echo out\nexit 1\n");
    auto sig = pike::test::WriteHookTestScript(dir.Path(), "sig.sh",
                                               "kill -TERM $$\n");
    auto missing = MakeHook(dir.Path() + "/does-not-exist-xyz");
    auto s = RunSync(
        loop, runner,
        BaseRequest(HookEventKind::kPreToolUse,
                    {MakeHook(ex1), MakeHook(sig), missing}, dir.Path()));
    REQUIRE(s.outcomes.size() == 3U);
    for (const auto& o : s.outcomes) {
      CHECK(o.hook_error);
      CHECK_FALSE(o.cancelled);
      CHECK(o.decision == HookDecision::kPass);
      CHECK(o.error_detail.find("timed out") == std::string::npos);
    }
  }

  SUBCASE("malformed or non-object or wrong-type stdout is hook_error") {
    const std::vector<std::string> bad_outputs = {
        "not json",
        "[1,2]",
        "\"just a string\"",
        "123",
        "null",
        "{\"decision\":\"bogus\"}",
        "{\"decision\":123}",
        "{\"reason\":42}",
        "{\"system_message\":true}",
        "{\"additional_context\":12}",
        "{\"updated_arguments\":[]}",
        "{\"updated_output\":5}",
        "{\"decision\":\"pass\",\"unknown_key\":1}",
        "{\"decision\":\"deny\"}\n{\"decision\":\"allow\"}",
        "{\"decision\":\"deny\"",
    };
    std::vector<pike::config::HookDefinition> hooks;
    for (std::size_t i = 0; i < bad_outputs.size(); ++i) {
      const std::string script_name = "bad_" + std::to_string(i) + ".py";
      hooks.push_back(MakeHook(pike::test::WriteHookTestScript(
          dir.Path(), script_name,
          "import sys\nsys.stdout.write(" +
              pike::json::QuoteString(bad_outputs[i]) + ")\n",
          true)));
    }
    ProgressLog log;
    log.Attach(runner);
    auto s =
        RunSync(loop, runner,
                BaseRequest(HookEventKind::kPreToolUse, hooks, dir.Path()));
    REQUIRE(s.outcomes.size() == bad_outputs.size());
    REQUIRE(log.completed.size() == bad_outputs.size());
    for (std::size_t i = 0; i < s.outcomes.size(); ++i) {
      CAPTURE(i);
      CHECK(s.outcomes[i].hook_error);
      CHECK(s.outcomes[i].decision == HookDecision::kPass);
      CHECK(s.outcomes[i].error_warned);
      CHECK_FALSE(s.outcomes[i].error_detail.empty());
      CHECK(log.completed[i].status == "failed");
      CHECK(pike::test::HookHasEntry(log.completed[i].entries, "warning"));
    }
  }

  SUBCASE("on_error warn, ignore, and deny map hook errors distinctly") {
    auto bad =
        pike::test::WriteHookTestScript(dir.Path(), "bad.sh", "echo broken\n");
    auto pass_marker = pike::test::WriteHookTestScript(
        dir.Path(), "after.sh",
        "touch \"$MARK\"\necho '{\"decision\":\"ask\"}'\n");

    // warn: continues to next hook, emits warning entry.
    {
      ProgressLog log;
      log.Attach(runner);
      auto w = MakeHook(bad, "w-bad");
      w.on_error = HookErrorPolicy::kWarn;
      auto after = MakeHook(pass_marker, "after");
      after.env["MARK"] = dir.Path() + "/warn_mark";
      auto s = RunSync(
          loop, runner,
          BaseRequest(HookEventKind::kPreToolUse, {w, after}, dir.Path()));
      REQUIRE(s.outcomes.size() == 2U);
      CHECK(s.outcomes[0].decision == HookDecision::kPass);
      CHECK(s.outcomes[1].decision == HookDecision::kAsk);
      REQUIRE(log.completed.size() == 2U);
      CHECK(log.completed[0].status == "failed");
      CHECK(pike::test::HookHasEntry(log.completed[0].entries, "warning"));
    }

    // ignore: continues silently with failed status and no warning entry.
    {
      ProgressLog log;
      log.Attach(runner);
      auto ig = MakeHook(bad, "ig-bad");
      ig.on_error = HookErrorPolicy::kIgnore;
      auto after = MakeHook(pass_marker, "after");
      after.env["MARK"] = dir.Path() + "/ignore_mark";
      auto s = RunSync(
          loop, runner,
          BaseRequest(HookEventKind::kPreToolUse, {ig, after}, dir.Path()));
      REQUIRE(s.outcomes.size() == 2U);
      CHECK(s.outcomes[0].decision == HookDecision::kPass);
      CHECK(s.outcomes[1].decision == HookDecision::kAsk);
      REQUIRE(log.completed.size() == 2U);
      CHECK(log.completed[0].status == "failed");
      CHECK(log.completed[0].entries.empty());
    }

    // deny: fail-closed -> kDeny and caller short-circuit stops later hooks.
    {
      auto dn = MakeHook(bad, "dn-bad");
      dn.on_error = HookErrorPolicy::kDeny;
      auto after = MakeHook(pass_marker, "after");
      const std::string deny_mark = dir.Path() + "/deny_mark";
      after.env["MARK"] = deny_mark;
      auto req =
          BaseRequest(HookEventKind::kPreToolUse, {dn, after}, dir.Path());
      req.stop_when = [](const pike::tools::HookRunOutcome& o) {
        return o.decision == HookDecision::kDeny;
      };
      auto s = RunSync(loop, runner, std::move(req));
      REQUIRE(s.outcomes.size() == 1U);
      CHECK(s.outcomes[0].decision == HookDecision::kDeny);
      CHECK(s.outcomes[0].hook_error);
      CHECK_FALSE(s.outcomes[0].reason.empty());
      std::error_code ec;
      CHECK_FALSE(std::filesystem::exists(deny_mark, ec));
    }
  }
}

TEST_CASE("HookRunner: 1 MiB stdout ceiling and 64 KiB stderr cap") {
  using namespace hook_runner_test;
  EventLoop loop;
  TempDir dir;
  HookRunner runner{loop};

  SUBCASE("exactly 1 MiB stdout parses; one byte over is hook_error") {
    constexpr std::size_t kCap = std::size_t{1} << 20;
    const std::string prefix = "{\"decision\":\"ask\",\"reason\":\"";
    const std::string suffix = "\"}";
    const std::size_t pad_len = kCap - prefix.size() - suffix.size();
    const std::string exact = prefix + std::string(pad_len, 'a') + suffix;
    REQUIRE(exact.size() == kCap);
    auto exact_script = pike::test::WriteHookTestScript(
        dir.Path(), "exact.py",
        "import sys\nsys.stdout.write(" + pike::json::QuoteString(exact) +
            ")\n",
        true);
    auto over_script = pike::test::WriteHookTestScript(
        dir.Path(), "over.py",
        "import sys\nsys.stdout.write(" + pike::json::QuoteString(exact + " ") +
            ")\n",
        true);
    auto huge_script = pike::test::WriteHookTestScript(
        dir.Path(), "huge.sh",
        "head -c 1200000 /dev/zero | tr '\\0' 'x'\necho '{\"decision\":"
        "\"deny\"}'\n");

    auto s1 = RunSync(loop, runner,
                      BaseRequest(HookEventKind::kPreToolUse,
                                  {MakeHook(exact_script)}, dir.Path()));
    REQUIRE(s1.outcomes.size() == 1U);
    CHECK_FALSE(s1.outcomes[0].hook_error);
    CHECK(s1.outcomes[0].decision == HookDecision::kAsk);

    auto s2 =
        RunSync(loop, runner,
                BaseRequest(HookEventKind::kPreToolUse,
                            {MakeHook(over_script), MakeHook(huge_script)},
                            dir.Path()));
    REQUIRE(s2.outcomes.size() == 2U);
    CHECK(s2.outcomes[0].hook_error);
    CHECK(s2.outcomes[1].hook_error);

    auto deny_cap = MakeHook(over_script);
    deny_cap.on_error = HookErrorPolicy::kDeny;
    auto s3 = RunSync(
        loop, runner,
        BaseRequest(HookEventKind::kPreToolUse, {deny_cap}, dir.Path()));
    REQUIRE(s3.outcomes.size() == 1U);
    CHECK(s3.outcomes[0].hook_error);
    CHECK(s3.outcomes[0].decision == HookDecision::kDeny);
  }

  SUBCASE("stderr ceiling bounds exit-2 reason at 64 KiB") {
    auto noisy = pike::test::WriteHookTestScript(
        dir.Path(), "noisy.sh",
        "python3 -c 'import sys; sys.stderr.write(\"e\" * 100000)'\nexit 2\n");
    auto s = RunSync(
        loop, runner,
        BaseRequest(HookEventKind::kPreToolUse, {MakeHook(noisy)}, dir.Path()));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK(s.outcomes[0].decision == HookDecision::kDeny);
    CHECK_FALSE(s.outcomes[0].hook_error);
    CHECK(s.outcomes[0].reason.size() <= 64U * 1024U);
    CHECK(s.outcomes[0].reason.size() > 1024U);
  }
}

TEST_CASE(
    "HookRunner: timeout, orphan drain, Interrupt, and Shutdown cleanup") {
  using namespace hook_runner_test;
  EventLoop loop;
  TempDir dir;
  HookRunner runner{loop};

  SUBCASE("timeout kills SIGTERM-ignoring process group and grandchildren") {
    const std::string pid_file = dir.Path() + "/pids.txt";
    const std::string body =
        "trap '' TERM\n"
        "( trap '' TERM; sleep 30 ) &\n"
        "gp=$!\n"
        "echo \"$gp\" > \"" +
        pid_file +
        "\"\n"
        "echo \"$$\" >> \"" +
        pid_file +
        "\"\n"
        "sleep 30\n";
    auto script =
        pike::test::WriteHookTestScript(dir.Path(), "timeout_ign.sh", body);
    auto def = MakeHook(script, "slow-guard");
    def.timeout_ms = 200;
    def.on_error = HookErrorPolicy::kDeny;  // timeout is hook_error, not cancel

    ProgressLog log;
    log.Attach(runner);
    const auto t0 = EventLoop::Now();
    auto s =
        RunSync(loop, runner,
                BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path()));
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t0)
            .count();
    REQUIRE(s.outcomes.size() == 1U);
    CHECK(s.outcomes[0].hook_error);
    CHECK(s.outcomes[0].error_detail.find("timed out") != std::string::npos);
    CHECK_FALSE(s.outcomes[0].cancelled);
    CHECK(s.outcomes[0].decision == HookDecision::kDeny);
    CHECK(elapsed_ms < 5000);
    REQUIRE(log.completed.size() == 1U);
    CHECK(log.completed[0].status == "failed");

    auto pids_text = pike::ReadFileToString(pid_file);
    REQUIRE(pids_text.has_value());
    const auto nl = pids_text->find('\n');
    REQUIRE(nl != std::string::npos);
    pid_t gp = 0;
    pid_t leader = 0;
    std::from_chars(pids_text->data(), pids_text->data() + nl, gp);
    std::from_chars(pids_text->data() + nl + 1,
                    pids_text->data() + pids_text->size(), leader);
    // Grandchild may receive SIGKILL from the orphan-drain path immediately
    // before RunSync settles; allow reactor/kernel scheduling for exit.
    CHECK(pike::test::PumpUntil(
        loop, [&] { return pike::test::HookProcessGone(gp); },
        std::chrono::seconds{3}));
    CHECK(pike::test::HookProcessGone(leader));
  }

  SUBCASE("orphan pipe holder killed on normal exit via 200ms drain window") {
    const std::string pid_file = dir.Path() + "/orphan.pid";
    auto script =
        pike::test::WriteHookTestScript(dir.Path(), "orphan.sh",
                                        "( trap '' TERM; sleep 30 ) &\n"
                                        "echo \"$!\" > \"" +
                                            pid_file +
                                            "\"\n"
                                            "exit 0\n");
    const auto t0 = EventLoop::Now();
    auto s = RunSync(loop, runner,
                     BaseRequest(HookEventKind::kPreToolUse, {MakeHook(script)},
                                 dir.Path()));
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t0)
            .count();
    REQUIRE(s.outcomes.size() == 1U);
    CHECK_FALSE(s.outcomes[0].hook_error);
    CHECK(s.outcomes[0].decision == HookDecision::kPass);
    CHECK(elapsed_ms < 4000);
    const auto pid = ReadPidFile(pid_file);
    REQUIRE(pid.has_value());
    CHECK(pike::test::PumpUntil(
        loop, [&] { return pike::test::HookProcessGone(*pid); }, 3s));
  }

  SUBCASE("Interrupt via CancelToken aborts promptly without on_error deny") {
    const std::string marker = dir.Path() + "/started.marker";
    const std::string pid_file = dir.Path() + "/hook.pid";
    auto script = pike::test::WriteHookTestScript(dir.Path(), "slow.sh",
                                                  "trap '' TERM\n"
                                                  "echo $$ > \"" +
                                                      pid_file +
                                                      "\"\n"
                                                      "touch \"" +
                                                      marker +
                                                      "\"\n"
                                                      "sleep 30\n");
    auto def = MakeHook(script, "slow-interrupt");
    def.timeout_ms = 30000;
    def.on_error = HookErrorPolicy::kDeny;

    pike::CancelSource cancel;
    auto req = BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path());
    req.cancel_token = cancel.Token();
    HookRunSummary summary{};
    bool done = false;
    (void)pike::StartTask(loop, runner.RunSync(std::move(req)),
                          [&](HookRunSummary s) {
                            summary = std::move(s);
                            done = true;
                          });
    REQUIRE(pike::test::PumpUntil(
        loop, [&] { return std::filesystem::exists(marker); }, 5s));
    const auto t0 = EventLoop::Now();
    cancel.Cancel();
    REQUIRE(pike::test::PumpUntil(loop, [&] { return done; }, 3s));
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t0)
            .count();
    CHECK(elapsed_ms < 2500);
    CHECK(summary.cancelled);
    REQUIRE(summary.outcomes.size() == 1U);
    CHECK(summary.outcomes[0].cancelled);
    CHECK_FALSE(summary.outcomes[0].hook_error);
    CHECK(summary.outcomes[0].decision == HookDecision::kPass);
    const auto pid = ReadPidFile(pid_file);
    REQUIRE(pid.has_value());
    CHECK(pike::test::PumpUntil(
        loop, [&] { return pike::test::HookProcessGone(*pid); }, 3s));
  }

  SUBCASE("Shutdown during run cancels cleanly and suppresses later work") {
    const std::string marker = dir.Path() + "/shutdown_started";
    auto script = pike::test::WriteHookTestScript(
        dir.Path(), "sd.sh", "touch \"" + marker + "\"\nsleep 30\n");
    auto def = MakeHook(script);
    def.timeout_ms = 30000;
    def.on_error = HookErrorPolicy::kDeny;
    auto req = BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path());
    HookRunSummary summary{};
    bool done = false;
    (void)pike::StartTask(loop, runner.RunSync(std::move(req)),
                          [&](HookRunSummary s) {
                            summary = std::move(s);
                            done = true;
                          });
    REQUIRE(pike::test::PumpUntil(
        loop, [&] { return std::filesystem::exists(marker); }, 5s));
    runner.Shutdown();
    REQUIRE(pike::test::PumpUntil(loop, [&] { return done; }, 3s));
    CHECK(summary.cancelled);
    runner.SetObservers({}, {});
    auto again =
        RunSync(loop, runner,
                BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path()));
    CHECK(again.outcomes.empty());
  }
}

TEST_CASE("HookRunner: matcher, short-circuit, depth guard, and liveness") {
  using namespace hook_runner_test;
  EventLoop loop;
  TempDir dir;

  SUBCASE("matcher matches unwrapped subject and ignores non-matches") {
    HookRunner runner{loop};
    ProgressLog log;
    log.Attach(runner);
    const std::string marker = dir.Path() + "/edit_hook_marker";
    auto script = pike::test::WriteHookTestScript(
        dir.Path(), "edit_hook.sh",
        "touch \"" + marker + "\"\necho '{\"decision\":\"deny\"}'\n");
    auto def = MakeHook(script);
    def.matcher = "edit";
    auto m = pike::config::HookMatcher::Compile("edit");
    REQUIRE(m.has_value());
    def.compiled_matcher = *m;

    auto edit_many = BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path());
    edit_many.matcher_subject = "edit_many";
    auto s1 = RunSync(loop, runner, std::move(edit_many));
    CHECK(s1.outcomes.empty());
    CHECK(log.started.empty());
    CHECK(log.completed.empty());

    auto edit_req = BaseRequest(HookEventKind::kPreToolUse, {def}, dir.Path());
    edit_req.matcher_subject = "edit";
    auto s2 = RunSync(loop, runner, std::move(edit_req));
    REQUIRE(s2.outcomes.size() == 1U);
    CHECK(s2.outcomes[0].decision == HookDecision::kDeny);
    CHECK(log.started.size() == 1U);
    CHECK(log.completed.size() == 1U);
  }

  SUBCASE("deny short-circuit via stop_when prevents later hooks running") {
    HookRunner runner{loop};
    const std::string m1 = dir.Path() + "/m1";
    const std::string m2 = dir.Path() + "/m2";
    auto h1s = pike::test::WriteHookTestScript(
        dir.Path(), "h1.sh",
        "touch \"" + m1 +
            "\"\n"
            "echo '{\"decision\":\"deny\",\"reason\":\"no\"}'\n");
    auto h2s = pike::test::WriteHookTestScript(dir.Path(), "h2.sh",
                                               "touch \"" + m2 + "\"\n");
    auto req = BaseRequest(
        HookEventKind::kPreToolUse,
        {MakeHook(h1s, "first-deny"), MakeHook(h2s, "second")}, dir.Path());
    req.stop_when = [](const pike::tools::HookRunOutcome& o) {
      return o.decision == HookDecision::kDeny;
    };
    auto s = RunSync(loop, runner, std::move(req));
    REQUIRE(s.outcomes.size() == 1U);
    std::error_code ec;
    CHECK(std::filesystem::exists(m1, ec));
    CHECK_FALSE(std::filesystem::exists(m2, ec));
  }

  SUBCASE("PIKE_HOOK_DEPTH >= 1 skips all hooks without patches or spawns") {
    HookRunner runner{loop};
    ProgressLog log;
    log.Attach(runner);
    const std::string marker = dir.Path() + "/depth_marker";
    auto script = pike::test::WriteHookTestScript(dir.Path(), "depth.sh",
                                                  "touch \"" + marker + "\"\n");
    pike::test::ScopedEnv depth_env{"PIKE_HOOK_DEPTH", "1"};
    CHECK(HookRunner::HooksDisabledByDepth());
    auto req =
        BaseRequest(HookEventKind::kPreToolUse, {MakeHook(script)}, dir.Path());
    auto s = RunSync(loop, runner, std::move(req));
    CHECK_FALSE(s.cancelled);
    CHECK(s.outcomes.empty());
    CHECK(log.started.empty());
    CHECK(log.completed.empty());
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(marker, ec));
  }

  SUBCASE(
      "invalid inherited PIKE_HOOK_DEPTH treated as zero and child gets 1") {
    HookRunner runner{loop};
    pike::test::ScopedEnv depth_env{"PIKE_HOOK_DEPTH", "garbage"};
    CHECK_FALSE(HookRunner::HooksDisabledByDepth());
    auto script = pike::test::WriteHookTestScript(
        dir.Path(), "depth_val.sh",
        "echo '{\"decision\":\"pass\",\"reason\":\"'\"$PIKE_HOOK_DEPTH\""
        "'\"}'\n");
    auto s = RunSync(loop, runner,
                     BaseRequest(HookEventKind::kPreToolUse, {MakeHook(script)},
                                 dir.Path()));
    REQUIRE(s.outcomes.size() == 1U);
    CHECK(s.outcomes[0].reason == "1");
  }

  SUBCASE("runner destroyed inside synchronous on_started observer is safe") {
    auto runner = std::make_unique<HookRunner>(loop);
    const std::string marker = dir.Path() + "/destroy_marker";
    auto script = pike::test::WriteHookTestScript(
        dir.Path(), "destroy.sh", "touch \"" + marker + "\"\nsleep 30\n");
    runner->SetObservers([&](const HookStarted&) { runner.reset(); },
                         [](const HookCompleted&) {});
    auto req =
        BaseRequest(HookEventKind::kPreToolUse, {MakeHook(script)}, dir.Path());
    auto task = runner->RunSync(std::move(req));
    auto s = pike::test::RunTaskSync(loop, std::move(task), 5s);
    CHECK(s.cancelled);
  }

  SUBCASE("runner Shutdown inside on_started observer cancels cleanly") {
    HookRunner runner{loop};
    auto script =
        pike::test::WriteHookTestScript(dir.Path(), "sd_obs.sh", "sleep 30\n");
    runner.SetObservers([&](const HookStarted&) { runner.Shutdown(); },
                        [](const HookCompleted&) {});
    auto s = RunSync(loop, runner,
                     BaseRequest(HookEventKind::kPreToolUse, {MakeHook(script)},
                                 dir.Path()));
    CHECK(s.cancelled);
  }
}
