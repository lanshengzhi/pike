#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::ErrorCode;
using pike::EventLoop;
using pike::test::CheckAllTrue;
using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;
using pike::test::FindToolSchema;
using pike::test::MakeCodeArgs;
using pike::test::MakeDelayedTool;
using pike::test::MakeFakeStdioMcpServer;
using pike::test::MakeStaticDynamicTool;
using pike::test::ParseCodemodeDetailsJson;
using pike::test::ParseCodemodeProgressJson;
using pike::test::ParseJson;
using pike::test::PumpLoopFor;
using pike::test::ReadPidFile;
using pike::test::RequireField;
using pike::test::StartMcpHostSync;
using pike::test::StripCodemodeHeader;
using pike::test::ToolDetails;
using pike::test::ToolHarness;
using pike::test::ToolParameters;
using pike::tools::DynamicTool;
using pike::tools::DynamicToolResult;
using pike::tools::McpConfig;
using pike::tools::ToolCallRequest;
using pike::tools::ToolErrorPresentation;
using pike::tools::ToolExposure;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;
using pike::tools::ToolProgressUpdate;
using pike::tools::ToolSelectionOptions;

void CheckCleanScriptStackFrames(std::string_view content,
                                 std::string_view expected_location) {
  CHECK(content.find(expected_location) != std::string_view::npos);
  std::size_t frames = 0U;
  for (std::size_t pos = 0U; pos < content.size();) {
    const auto nl = content.find('\n', pos);
    auto line = nl == std::string_view::npos ? content.substr(pos)
                                             : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1U;
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
      line.remove_prefix(1U);
    }
    if (line.starts_with("at ")) {
      ++frames;
      CAPTURE(line);
      CHECK(line.find("codemode.js:") != std::string_view::npos);
    }
  }
  CHECK(frames >= 1U);
}

pid_t FindCodemodeWorkerPid() {
  const auto children =
      pike::ReadFileToString("/proc/" + std::to_string(::getpid()) + "/task/" +
                             std::to_string(::gettid()) + "/children");
  if (!children.has_value()) return -1;
  const std::string_view text = *children;
  for (std::size_t pos = 0U; pos < text.size();) {
    while (pos < text.size() &&
           (text[pos] == ' ' || text[pos] == '\n' || text[pos] == '\t')) {
      ++pos;
    }
    const std::size_t start = pos;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') ++pos;
    if (pos == start) break;
    pid_t pid = -1;
    const auto [ptr, ec] =
        std::from_chars(text.data() + start, text.data() + pos, pid);
    if (ec != std::errc{} || ptr != text.data() + pos || pid <= 1) continue;
    const auto cmd =
        pike::ReadFileToString("/proc/" + std::to_string(pid) + "/cmdline");
    if (cmd.has_value() &&
        cmd->find("--internal-codemode-worker") != std::string::npos) {
      return pid;
    }
  }
  return -1;
}

bool IsPidGone(pid_t pid) {
  return pid <= 0 || (::kill(pid, 0) == -1 && errno == ESRCH);
}

}  // namespace

TEST_CASE("Codemode: default registration, Wire Struct schema, and selection") {
  SUBCASE("active by default alongside built-in tools with standard schema") {
    ToolHarness h;
    CHECK(h.pipeline.HasTool("codemode"));
    for (std::string_view t : {"codemode", "read", "bash", "edit", "write"}) {
      CAPTURE(t);
      CHECK(h.HasActive(t));
    }
    CHECK_FALSE(pike::tools::BuiltinToolPromptSnippet("codemode").empty());

    const auto schema = FindToolSchema(h.pipeline, "codemode");
    REQUIRE(schema.has_value());
    CHECK_FALSE(schema->description.empty());

    const auto params = ParseJson(schema->parameters_json);
    CHECK(params.GetString("type") == "object");
    CHECK(params.GetBool("additionalProperties") == false);
    const auto& props = RequireField(params, "properties");
    REQUIRE(props.AsObject() != nullptr);
    CHECK(RequireField(props, "code").GetString("type") == "string");
    CHECK(RequireField(props, "timeout_ms").GetString("type") == "integer");
    CHECK(RequireField(props, "max_output_tokens").GetString("type") ==
          "integer");
    CHECK(props.AsObject()->size() == 3U);
    const auto* req = params.GetArray("required");
    REQUIRE(req != nullptr);
    REQUIRE(req->size() == 1U);
    REQUIRE((*req)[0].AsString() != nullptr);
    CHECK(*(*req)[0].AsString() == "code");
  }

  SUBCASE("excluded by tool-selection filters") {
    const std::vector<std::pair<const char*, ToolSelectionOptions>> filters{
        {"exclude_tools", {.exclude_tools = {"codemode"}}},
        {"no_builtin_tools", {.no_builtin_tools = true}},
        {"no_builtin+star",
         {.no_builtin_tools = true,
          .cli_tools = std::vector<std::string>{"*"}}},
        {"no_tools", {.no_tools = true}},
        {"cli_minus", {.cli_tools = std::vector<std::string>{"-codemode"}}},
        {"settings_default",
         {.settings_default_tools = std::vector<std::string>{"read", "bash"}}},
    };
    for (const auto& [label, sel] : filters) {
      CAPTURE(label);
      ToolHarness h{{.selection = sel}};
      CHECK_FALSE(h.HasActive("codemode"));
      CHECK_FALSE(FindToolSchema(h.pipeline, "codemode").has_value());
      if (std::string_view{label} == "cli_minus") CHECK(h.HasActive("read"));
    }
  }
}

TEST_CASE("Codemode: rejects invalid wire arguments before execution") {
  ToolHarness h;
  for (std::string_view bad : {
           std::string_view{R"({})"},
           std::string_view{R"({"code":""})"},
           std::string_view{R"({"code":"   \n\t "})"},
           std::string_view{R"({"code":"return 1","timeout_ms":0})"},
           std::string_view{R"({"code":"return 1","max_output_tokens":0})"},
           std::string_view{R"({"code":"return 1","unknown_flag":true})"},
       }) {
    CAPTURE(bad);
    const auto out = h.CodeRaw(std::string{bad});
    CHECK_FALSE(out.success);
    CHECK(out.error.code == ErrorCode::kToolValidationFailed);
  }
}

TEST_CASE(
    "Codemode: pure JS execution with return, await, text, console, exit") {
  ToolHarness h;

  SUBCASE("top-level return and top-level await") {
    const auto r1 = h.Code(R"(
      const a = await Promise.resolve(20);
      const [b, c] = await Promise.all([Promise.resolve(12), Promise.resolve(10)]);
      return { sum: a + b + c, label: "ok" };
    )");
    CHECK(r1.success);
    CHECK(r1.content.starts_with("[codemode completed in "));
    CheckContainsAll(r1.content, {"\"sum\": 42", "\"label\": \"ok\""});
    CHECK(ToolDetails(r1).GetString("script_stop") == "completed");

    const auto empty = h.Code("const x = 1 + 1;");
    CHECK(empty.success);
    CHECK(StripCodemodeHeader(empty.content) == "(no output)");
  }

  SUBCASE("text(value) emits ordered items and preserves return value") {
    const auto r = h.Code(R"(
      text("first item");
      text({ count: 3 });
      return "final return";
    )");
    CHECK(r.success);
    const auto p1 = r.content.find("first item");
    const auto p2 = r.content.find("\"count\": 3");
    const auto p3 = r.content.find("final return");
    REQUIRE(p1 != std::string::npos);
    REQUIRE(p2 != std::string::npos);
    REQUIRE(p3 != std::string::npos);
    CHECK(p1 < p2);
    CHECK(p2 < p3);
  }

  SUBCASE("console.{log,info,warn,error,debug} renders in trailing block") {
    const auto r = h.Code(R"(
      console.log("m-log", 1); console.info("m-info"); console.warn("m-warn");
      console.error("m-error"); console.debug("m-debug"); text("primary-body");
    )");
    CHECK(r.success);
    const auto body = r.content.find("primary-body");
    const auto open = r.content.find("<console_output>");
    const auto close = r.content.find("</console_output>");
    REQUIRE(body != std::string::npos);
    REQUIRE(open != std::string::npos);
    REQUIRE(close != std::string::npos);
    CHECK(body < open);
    CHECK(open < close);
    CheckContainsAll(std::string_view{r.content}.substr(open, close - open),
                     {"m-log 1", "m-info", "m-warn", "m-error", "m-debug"});
  }

  SUBCASE("exit() terminates early uncatchably and keeps prior output") {
    const auto r = h.Code(R"(
      text("before-exit"); console.log("log-before-exit");
      try { exit(); } catch (e) { text("caught-exit-bug"); }
      text("after-exit-bug"); return "return-after-exit-bug";
    )");
    CHECK(r.success);
    CheckContainsAll(r.content, {"before-exit", "log-before-exit"});
    CheckContainsNone(r.content, {"caught-exit-bug", "after-exit-bug",
                                  "return-after-exit-bug"});
    const auto det = ToolDetails(r);
    CHECK(det.GetString("script_stop") == "completed");
    CHECK(det.GetBool("exited_early") == true);
  }

  SUBCASE("non-read_only scheduling serializes codemode relative to reads") {
    h.Write("a.txt", "hello\n");
    std::vector<std::string> events;
    h.pipeline.SetExecutionObserver(
        [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase phase) {
          events.push_back(req.id + ":" +
                           (phase == ToolPipeline::ExecutionPhase::kStarted
                                ? "start"
                                : "finish"));
        });
    const std::vector<ToolCallRequest> batch{
        {.id = "r1", .name = "read", .arguments = R"({"path":"a.txt"})"},
        {.id = "cm",
         .name = "codemode",
         .arguments = MakeCodeArgs("return 'serial';")},
        {.id = "r2", .name = "read", .arguments = R"({"path":"a.txt"})"},
    };
    const auto outs = h.Batch(batch);
    REQUIRE(outs.size() == 3U);
    for (const auto& o : outs) CHECK(o.success);
    CHECK(events == std::vector<std::string>{"r1:start", "r1:finish",
                                             "cm:start", "cm:finish",
                                             "r2:start", "r2:finish"});
  }
}

TEST_CASE("Codemode: sandbox lockdown blocks host capabilities and mutation") {
  ToolHarness h;

  SUBCASE(
      "disables eval, Function, WeakRef, timers, network, fs, and modules") {
    const auto out = h.CodeJson(R"(
      const throws = fn => { try { fn(); return false; } catch (_) { return true; } };
      let dynamicImportRejected = false;
      try { await import("os"); } catch (_) { dynamicImportRejected = true; }
      const asyncCtor = (async () => {}).constructor;
      const genCtor = (function* () {}).constructor;
      return {
        noEval: typeof eval === "undefined",
        noFunctionCtor: throws(() => new Function("return 1")),
        noFnProtoCtor: throws(() => (function() {}).constructor("return 1")),
        noAsyncCtor: throws(() => asyncCtor("return 1")),
        noGenCtor: throws(() => genCtor("return 1")),
        noWeakRef: typeof WeakRef === "undefined",
        noFinalizationRegistry: typeof FinalizationRegistry === "undefined",
        noSetTimeout: typeof setTimeout === "undefined",
        noSetInterval: typeof setInterval === "undefined",
        noFetch: typeof fetch === "undefined",
        noRequire: typeof require === "undefined",
        noProcess: typeof process === "undefined",
        noStd: typeof std === "undefined",
        noOs: typeof os === "undefined",
        dynamicImportRejected,
        pureJsWorks: new Map([["k", 1]]).get("k") === 1 && new Set([1, 2]).size === 2 &&
          new Uint8Array([7])[0] === 7 && (2n ** 10n) === 1024n && /abc/.test("zabc") &&
          new Proxy({ x: 9 }, {}).x === 9 && typeof new Date(0).toISOString() === "string",
      };
    )");
    CheckAllTrue(
        out,
        {"noEval", "noFunctionCtor", "noFnProtoCtor", "noAsyncCtor",
         "noGenCtor", "noWeakRef", "noFinalizationRegistry", "noSetTimeout",
         "noSetInterval", "noFetch", "noRequire", "noProcess", "noStd", "noOs",
         "dynamicImportRejected", "pureJsWorks"});
  }

  SUBCASE("freezes prototypes and globalThis while avoiding override mistake") {
    const auto out = h.CodeJson(R"(
      const throwsTE = fn => { try { fn(); return false; } catch (e) { return e instanceof TypeError; } };
      const obj = {}; obj.toString = () => "instance-ok";
      const err = new Error("boom"); err.name = "CustomErr";
      class SubErr extends Error { constructor(m) { super(m); this.name = "SubErr"; } }
      const sub = new SubErr("sub-boom");
      const unfrozen = Object.getOwnPropertyNames(globalThis).filter(name => {
        if (name === "globalThis" || name === "tools") return false;
        const val = globalThis[name];
        if (!val || (typeof val !== "object" && typeof val !== "function")) return false;
        const d = Object.getOwnPropertyDescriptor(val, "prototype");
        const p = d && "value" in d ? d.value : undefined;
        return p && (typeof p === "object" || typeof p === "function") && !Object.isFrozen(p);
      });
      return {
        globalFrozen: Object.isFrozen(globalThis),
        objectProtoFrozen: Object.isFrozen(Object.prototype),
        arrayProtoFrozen: Object.isFrozen(Array.prototype),
        promiseProtoFrozen: Object.isFrozen(Promise.prototype),
        functionProtoFrozen: Object.isFrozen(Function.prototype),
        errorProtoFrozen: Object.isFrozen(Error.prototype),
        weakMapProtoFrozen: Object.isFrozen(WeakMap.prototype),
        weakSetProtoFrozen: Object.isFrozen(WeakSet.prototype),
        aggregateErrorProtoFrozen: Object.isFrozen(AggregateError.prototype),
        internalErrorProtoFrozen: typeof InternalError === "undefined" || Object.isFrozen(InternalError.prototype),
        arrayIterProtoFrozen: Object.isFrozen(Object.getPrototypeOf([][Symbol.iterator]())),
        iterProtoFrozen: Object.isFrozen(Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()))),
        genProtoFrozen: Object.isFrozen(Object.getPrototypeOf(Object.getPrototypeOf((function* () {})()))),
        asyncGenProtoFrozen: Object.isFrozen(Object.getPrototypeOf(Object.getPrototypeOf((async function* () {})()))),
        asyncIterProtoFrozen: Object.isFrozen(Object.getPrototypeOf(Object.getPrototypeOf(Object.getPrototypeOf((async function* () {})())))),
        allGlobalProtosFrozen: unfrozen.length === 0,
        rejectsObjPollute: throwsTE(() => { Object.prototype.p = 1; }),
        rejectsArrayMutate: throwsTE(() => { Array.prototype.push = 1; }),
        rejectsPromiseMutate: throwsTE(() => { Promise.prototype.then = 1; }),
        rejectsWeakMapMutate: throwsTE(() => { WeakMap.prototype.get = 1; }),
        rejectsWeakSetMutate: throwsTE(() => { WeakSet.prototype.add = 1; }),
        rejectsGlobalWrite: throwsTE(() => { globalThis.x = 1; }),
        rejectsConsoleMutate: throwsTE(() => { console.log = 1; }),
        instanceToStringWorks: obj.toString() === "instance-ok",
        instanceErrNameWorks: err.name === "CustomErr",
        subErrWorks: sub.name === "SubErr" && sub.message === "sub-boom",
      };
    )");
    CheckAllTrue(out, {"globalFrozen",
                       "objectProtoFrozen",
                       "arrayProtoFrozen",
                       "promiseProtoFrozen",
                       "functionProtoFrozen",
                       "errorProtoFrozen",
                       "weakMapProtoFrozen",
                       "weakSetProtoFrozen",
                       "aggregateErrorProtoFrozen",
                       "internalErrorProtoFrozen",
                       "arrayIterProtoFrozen",
                       "iterProtoFrozen",
                       "genProtoFrozen",
                       "asyncGenProtoFrozen",
                       "asyncIterProtoFrozen",
                       "allGlobalProtosFrozen",
                       "rejectsObjPollute",
                       "rejectsArrayMutate",
                       "rejectsPromiseMutate",
                       "rejectsWeakMapMutate",
                       "rejectsWeakSetMutate",
                       "rejectsGlobalWrite",
                       "rejectsConsoleMutate",
                       "instanceToStringWorks",
                       "instanceErrNameWorks",
                       "subErrWorks"});
  }
}

TEST_CASE(
    "Codemode: 1-based line-preserving errors, clean stack traces, and Script "
    "Stop outcomes") {
  ToolHarness h;

  SUBCASE("syntax, runtime, async, and prototype errors preserve line frames") {
    struct ErrCase {
      const char* label;
      const char* code;
      const char* loc;
      std::vector<const char*> needles;
    };
    const std::vector<ErrCase> cases{
        {"syntax",
         "const a = 1;\nconst b = 2;\nconst c = 3;\nconst broken = ;\n",
         "codemode.js:4",
         {"SyntaxError"}},
        {"runtime_l1",
         "throw new Error('line1-boom');",
         "codemode.js:1",
         {"line1-boom", "side effects are not undone"}},
        {"async",
         "function helper() {\n  throw new Error('async-boom');\n}\n"
         "text('partial-before-throw');\nconsole.warn('warn-before-throw');\n"
         "await Promise.resolve();\nhelper();\n",
         "codemode.js:2",
         {"async-boom", "codemode.js:7", "partial-before-throw",
          "warn-before-throw"}},
        {"proto_mutate",
         "const x = 1;\nObject.prototype.toString = () => 'hijack';\n",
         "codemode.js:2",
         {"TypeError"}},
    };
    for (const auto& tc : cases) {
      CAPTURE(tc.label);
      const auto r = h.Code(tc.code);
      CAPTURE(r.content);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == ErrorCode::kToolExecutionFailed);
      CHECK(r.error_presentation == ToolErrorPresentation::kToolRenderedBody);
      CheckCleanScriptStackFrames(r.content, tc.loc);
      for (const char* n : tc.needles) {
        CAPTURE(n);
        CHECK(r.content.find(n) != std::string::npos);
      }
    }
  }

  SUBCASE("unsettled promise stalls and loops time out cleanly") {
    const auto stalled = h.Code("await new Promise(() => {});");
    CHECK_FALSE(stalled.success);
    CHECK(ToolDetails(stalled).GetString("script_stop") == "stalled");

    for (std::string_view code :
         {"while (true) {}", "while (true) { await null; }"}) {
      CAPTURE(code);
      const auto r = h.Code(code, "cm_to", std::uint64_t{150});
      CHECK_FALSE(r.success);
      CHECK(r.error.code == ErrorCode::kTimeout);
      CHECK(ToolDetails(r).GetString("script_stop") == "timed_out");
    }
  }
}

TEST_CASE(
    "Codemode: nested tool bridge, tools Proxy access, and observer "
    "isolation") {
  SUBCASE(
      "calls active built-in tools read, write, edit, grep, find, ls and "
      "bypasses top-level observers") {
    std::vector<std::string> obs_exec, obs_out;
    ToolHarness h{
        {.selection = {.cli_tools =
                           std::vector<std::string>{"+grep", "+find", "+ls"}},
         .observer =
             [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase p) {
               obs_exec.push_back(req.name + ":" +
                                  (p == ToolPipeline::ExecutionPhase::kStarted
                                       ? "start"
                                       : "finish"));
             },
         .output_observer =
             [&](const pike::tools::ToolOutputChunk& c) {
               obs_out.push_back(c.tool_name + ":" + c.text);
             }}};
    h.Write("seed.txt", "alpha line\nbeta target\ngamma line\n");

    const auto out = h.CodeJson(R"(
      const initial = await tools.read({ path: "seed.txt" });
      await tools.write({ path: "sub/created.txt", content: "hello world\nsecond line\n" });
      await tools.edit({ path: "sub/created.txt", edits: [{ old_text: "hello world", new_text: "hello codemode" }] });
      return {
        initial,
        edited: await tools.read({ path: "sub/created.txt" }),
        grepped: await tools.grep({ pattern: "codemode" }),
        found: await tools.find({ pattern: "*.txt" }),
        listed: await tools.ls({ path: "sub" }),
        sh: await tools.bash({ command: "echo nested-stdout-secret" }),
      };
    )");
    CHECK(out.GetString("initial").value_or("").find("beta target") !=
          std::string_view::npos);
    CHECK(out.GetString("edited").value_or("").find("hello codemode") !=
          std::string_view::npos);
    CHECK(out.GetString("grepped").value_or("").find("created.txt") !=
          std::string_view::npos);
    CHECK(out.GetString("found").value_or("").find("seed.txt") !=
          std::string_view::npos);
    CHECK(out.GetString("listed").value_or("").find("created.txt") !=
          std::string_view::npos);
    CHECK(h.ReadDisk("sub/created.txt") == "hello codemode\nsecond line\n");
    CHECK(obs_exec ==
          std::vector<std::string>{"codemode:start", "codemode:finish"});
    CHECK(obs_out.empty());
  }

  SUBCASE(
      "mounts normalized jsName and raw bracket aliases on frozen Proxy with "
      "first-come collisions and ranked near-match TypeError") {
    ToolHarness h;
    auto reg_echo = [&](std::string name, std::string tag) {
      h.Register(
          {.schema = {.name = std::move(name),
                      .description = "echo tool",
                      .parameters_json = R"({"type":"object"})"},
           .read_only = true,
           .start = [tag = std::move(tag)](
                        const ToolCallRequest& req,
                        DynamicTool::CompletionCallback done) -> pike::AsyncOp {
             done(DynamicToolResult{.content = tag + ":" + req.arguments});
             return {};
           }});
    };
    reg_echo("svc-alpha.get", "first");
    reg_echo("svc_alpha-get", "second");
    reg_echo("9digits-tool", "num");

    const auto out = h.CodeJson(R"(
      let mutateThrew = false, typoTypeError = false, typoMessage = "", mcpTypoMessage = "";
      try { tools.injected = () => {}; } catch (e) { mutateThrew = e instanceof TypeError; }
      try { void tools.raed; } catch (e) { typoTypeError = e instanceof TypeError; typoMessage = String(e.message || e); }
      try { void tools.svc_alpha_gte; } catch (e) { mcpTypoMessage = String(e.message || e); }
      return {
        viaJs: await tools.svc_alpha_get({ k: 1 }),
        viaRaw1: await tools["svc-alpha.get"]({ k: 2 }),
        viaRaw2: await tools["svc_alpha-get"]({ k: 3 }),
        viaNumJs: await tools._9digits_tool({ k: 4 }),
        viaNumRaw: await tools["9digits-tool"]({ k: 5 }),
        mutateThrew, typoTypeError, typoMessage, mcpTypoMessage,
      };
    )");
    CHECK(out.GetString("viaJs").value_or("").starts_with("first:"));
    CHECK(out.GetString("viaRaw1").value_or("").starts_with("first:"));
    CHECK(out.GetString("viaRaw2").value_or("").starts_with("second:"));
    CHECK(out.GetString("viaNumJs").value_or("").starts_with("num:"));
    CHECK(out.GetString("viaNumRaw").value_or("").starts_with("num:"));
    CheckAllTrue(out, {"mutateThrew", "typoTypeError"});
    CHECK(out.GetString("typoMessage").value_or("").find("read") !=
          std::string_view::npos);
    CHECK(out.GetString("mcpTypoMessage").value_or("").find("svc_alpha_get") !=
          std::string_view::npos);
  }
}

TEST_CASE(
    "Codemode: visibility checks allow direct/deferred and block "
    "model-only/hidden/excluded") {
  SUBCASE(
      "calls registered deferred MCP tools directly while blocking model-only, "
      "hidden, inactive, and excluded tools") {
    ToolHarness h{
        {.selection = {.cli_tools = std::vector<std::string>{"-edit"},
                       .exclude_tools = {"write", "mcp__blocked__*"}}}};
    h.Register(MakeStaticDynamicTool("custom_model_only", "ok",
                                     ToolExposure::kModelOnly));
    h.Register(
        MakeStaticDynamicTool("custom_hidden", "ok", ToolExposure::kHidden));

    McpConfig cfg;
    auto def = MakeFakeStdioMcpServer("def", "normal", ToolExposure::kDeferred);
    def.tool_exposure.emplace_back("fail_tool", ToolExposure::kHidden);
    cfg.servers = {
        std::move(def),
        MakeFakeStdioMcpServer("blocked", "normal", ToolExposure::kDeferred)};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK_FALSE(FindToolSchema(h.pipeline, "mcp__def__echo").has_value());

    const auto out = h.CodeJson(R"(
      const isBlocked = n => { try { void tools[n]; return false; } catch (e) { return e instanceof TypeError; } };
      return {
        deferredRes: await tools.mcp__def__echo({ text: "hello-deferred" }),
        codemodeBlocked: isBlocked("codemode"),
        toolSearchBlocked: isBlocked("tool_search"),
        customModelOnlyBlocked: isBlocked("custom_model_only"),
        customHiddenBlocked: isBlocked("custom_hidden"),
        mcpHiddenBlocked: isBlocked("mcp__def__fail_tool"),
        excludedBuiltinBlocked: isBlocked("write"),
        cliMinusBuiltinBlocked: isBlocked("edit"),
        excludedDeferredBlocked: isBlocked("mcp__blocked__echo"),
        inactiveBuiltinBlocked: isBlocked("grep"),
      };
    )");
    CHECK_FALSE(FindToolSchema(h.pipeline, "mcp__def__echo").has_value());
    CHECK(out.GetString("deferredRes").value_or("").find("hello-deferred") !=
          std::string_view::npos);
    CheckAllTrue(
        out, {"codemodeBlocked", "toolSearchBlocked", "customModelOnlyBlocked",
              "customHiddenBlocked", "mcpHiddenBlocked",
              "excludedBuiltinBlocked", "cliMinusBuiltinBlocked",
              "excludedDeferredBlocked", "inactiveBuiltinBlocked"});
    host->Stop();
  }

  SUBCASE(
      "rejects nested call if a tool becomes hidden or model-only mid-script") {
    ToolHarness h;
    h.Register(
        {.schema = {.name = "flip_hide",
                    .parameters_json = R"({"type":"object"})"},
         .read_only = false,
         .start = [&](const ToolCallRequest&,
                      DynamicTool::CompletionCallback done) -> pike::AsyncOp {
           (void)h.pipeline.UpdateToolExposure("ephemeral_tool",
                                               ToolExposure::kHidden);
           (void)h.pipeline.UpdateToolExposure("promoted_model_only",
                                               ToolExposure::kModelOnly);
           done(DynamicToolResult{.content = "flipped"});
           return {};
         }});
    h.Register(MakeStaticDynamicTool("ephemeral_tool", "ran"));
    h.Register(MakeStaticDynamicTool("promoted_model_only", "ran"));

    const auto out = h.CodeJson(R"(
      const fnH = tools.ephemeral_tool, fnM = tools.promoted_model_only;
      const before = await fnH({});
      await tools.flip_hide({});
      let hiddenErr = "", modelOnlyErr = "";
      try { await fnH({}); } catch (e) { hiddenErr = String(e.message || e); }
      try { await fnM({}); } catch (e) { modelOnlyErr = String(e.message || e); }
      return { before, hiddenErr, modelOnlyErr };
    )");
    CHECK(out.GetString("before") == "ran");
    CHECK(out.GetString("hiddenErr").value_or("").find("hidden") !=
          std::string_view::npos);
    CHECK(out.GetString("modelOnlyErr").value_or("").find("model-only") !=
          std::string_view::npos);
  }
}

TEST_CASE("Codemode: bounded concurrency, write serialization, and call cap") {
  SUBCASE(
      "runs read_only nested calls concurrently up to configured cap and "
      "serializes non-read_only nested calls") {
    ToolHarness h{{.codemode = {.max_concurrent_nested_calls = 3U}}};
    std::size_t ro_cur = 0, ro_peak = 0, rw_cur = 0, rw_peak = 0;
    std::vector<std::string> rw_log;
    h.Register(MakeDelayedTool(
        h.loop, "slow_ro", 25ms, "ro", /*read_only=*/true, false,
        [&](const auto&) { ro_peak = std::max(ro_peak, ++ro_cur); },
        [&](const auto&) { --ro_cur; }, [&] { --ro_cur; }));
    h.Register(MakeDelayedTool(
        h.loop, "slow_rw", 15ms, "rw", /*read_only=*/false, false,
        [&](const auto& req) {
          rw_peak = std::max(rw_peak, ++rw_cur);
          rw_log.push_back("start:" + req.arguments);
        },
        [&](const auto& req) {
          rw_log.push_back("end:" + req.arguments);
          --rw_cur;
        },
        [&] { --rw_cur; }));

    const auto out = h.CodeJson(R"(
      const roResults = await Promise.all([1,2,3,4,5,6,7].map(i => tools.slow_ro({ i })));
      const rwResults = await Promise.all([1,2,3].map(i => tools.slow_rw({ i })));
      await Promise.all([
        tools.write({ path: "seq.txt", content: "v1\n" }),
        tools.edit({ path: "seq.txt", edits: [{ old_text: "v1", new_text: "v2" }] }),
        tools.edit({ path: "seq.txt", edits: [{ old_text: "v2", new_text: "v3" }] }),
      ]);
      return { roCount: roResults.length, rwCount: rwResults.length, finalFile: await tools.read({ path: "seq.txt" }) };
    )");
    CHECK(ro_peak == 3U);
    CHECK(rw_peak == 1U);
    CHECK(rw_log ==
          std::vector<std::string>{R"(start:{"i":1})", R"(end:{"i":1})",
                                   R"(start:{"i":2})", R"(end:{"i":2})",
                                   R"(start:{"i":3})", R"(end:{"i":3})"});
    CHECK(out.GetInt64("roCount") == 7);
    CHECK(out.GetInt64("rwCount") == 3);
    CHECK(out.GetString("finalFile").value_or("").find("v3") !=
          std::string_view::npos);
  }

  SUBCASE(
      "enforces max_tool_calls cap and terminates uncatchably with "
      "CallLimitExceeded") {
    ToolHarness h{{.codemode = {.max_tool_calls = 4U}}};
    h.Write("f.txt", "ok\n");
    const auto at_cap = h.Code(R"(
      for (let i = 0; i < 4; ++i) await tools.read({ path: "f.txt" });
      return "exactly-4-ok";
    )");
    CHECK(at_cap.success);
    CHECK(at_cap.content.find("exactly-4-ok") != std::string::npos);

    const auto over = h.Code(R"(
      text("before-cap");
      for (let i = 0; i < 6; ++i) {
        try { await tools.read({ path: "f.txt" }); } catch (_) { text("caught-cap-bug"); }
      }
      return "sneaked-past-cap";
    )");
    CHECK_FALSE(over.success);
    CHECK(over.content.find("before-cap") != std::string::npos);
    CheckContainsNone(over.content, {"caught-cap-bug", "sneaked-past-cap"});
    CHECK(ToolDetails(over).GetString("script_stop") == "call_limit_exceeded");
  }
}

TEST_CASE(
    "Codemode: MCP structured output and nested bash programmatic contracts") {
  SUBCASE(
      "MCP tools declaring outputSchema resolve to parsed structuredContent "
      "even when isError is true; unstructured tools resolve to text or "
      "reject") {
    ToolHarness h;
    McpConfig cfg;
    cfg.servers = {
        MakeFakeStdioMcpServer("st", "structured", ToolExposure::kDeferred)};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
    REQUIRE(host.has_value());

    const auto out = h.CodeJson(R"(
      const okStruct = await tools.mcp__st__structured_ok({});
      const errStruct = await tools.mcp__st__structured_err({});
      const plainText = await tools.mcp__st__plain_echo({ hello: "world" });
      let plainFailIsError = false, plainFailMsg = "";
      try { await tools.mcp__st__plain_fail({}); } catch (e) { plainFailIsError = e instanceof Error; plainFailMsg = String(e.message || e); }
      return {
        okSum: okStruct.sum, okItemsLen: okStruct.items.length,
        errOk: errStruct.ok, errCode: errStruct.code,
        plainIsString: typeof plainText === "string",
        plainHasWorld: String(plainText).includes("world"),
        plainFailIsError, plainFailMsg,
      };
    )");
    CHECK(out.GetInt64("okSum") == 7);
    CHECK(out.GetInt64("okItemsLen") == 2);
    CHECK(out.GetBool("errOk") == false);
    CHECK(out.GetInt64("errCode") == 422);
    CheckAllTrue(out, {"plainIsString", "plainHasWorld", "plainFailIsError"});
    CHECK(out.GetString("plainFailMsg").value_or("").find("plain-boom") !=
          std::string_view::npos);

    const auto top =
        h.Call("mcp__st__plain_echo", R"({"hello":"top"})", "mcp_top_plain");
    CHECK(top.success);
    REQUIRE(top.structured_json.has_value());
    CHECK(top.structured_json->find("top") != std::string::npos);
    host->Stop();
  }

  SUBCASE(
      "nested bash resolves on zero/non-zero Exited and OrphanedPipe, rejects "
      "on TimedOut and disabled backgrounding, and uses 1 MiB output budget") {
    ToolHarness h{{.bash = {.background_tasks_enabled = true,
                            .termination_grace = 150ms,
                            .orphan_pipe_drain = 80ms,
                            .background_launch_window = 50ms}},
                  /*with_artifacts=*/true};
    const auto out = h.CodeJson(R"(
      const okRes = await tools.bash({ command: "printf 'hello\\n'" });
      const emptyRes = await tools.bash({ command: "true" });
      const nonZeroRes = await tools.bash({ command: "printf 'bad\\n'; exit 7" });
      const orphanRes = await tools.bash({ command: "(sleep 10 &) ; printf 'orphan-ok\\n'; exit 3" });
      let bgRejected = false, timeoutRejected = false, timeoutMsg = "";
      try { await tools.bash({ command: "echo hi", background: true }); } catch (e) { bgRejected = e instanceof Error; }
      try { await tools.bash({ command: "sleep 10", timeout: 0.1 }); } catch (e) { timeoutRejected = e instanceof Error; timeoutMsg = String(e.message || e); }
      const medRes = await tools.bash({ command: "head -c 120000 /dev/zero | tr '\\0' 'A'" });
      const bigRes = await tools.bash({ command: "head -c 1250000 /dev/zero | tr '\\0' 'B'" });
      const spillSnippet = bigRes.spill_path ? await tools.read({ path: bigRes.spill_path, limit: 2 }) : "";
      return {
        okOutput: okRes.output, okExit: okRes.exit_code, okStop: okRes.execution_stop,
        okTrunc: okRes.truncated, okHasSpill: "spill_path" in okRes, okWallType: typeof okRes.wall_time_ms,
        emptyOutput: emptyRes.output, nonZeroOutput: nonZeroRes.output, nonZeroExit: nonZeroRes.exit_code,
        nonZeroStop: nonZeroRes.execution_stop, orphanOutput: orphanRes.output, orphanExit: orphanRes.exit_code,
        orphanStop: orphanRes.execution_stop, bgRejected, timeoutRejected, timeoutMsg,
        medLen: medRes.output.length, medTrunc: medRes.truncated, bigTrunc: bigRes.truncated,
        bigHasSpill: typeof bigRes.spill_path === "string" && bigRes.spill_path.length > 0,
        spillReadable: spillSnippet.includes("BBBB"),
      };
    )");
    CHECK_FALSE(h.pipeline.HasActiveBackgroundJobs());
    CHECK(out.GetString("okOutput") == "hello\n");
    CHECK(out.GetInt64("okExit") == 0);
    CHECK(out.GetString("okStop") == "exited");
    CHECK(out.GetBool("okTrunc") == false);
    CHECK(out.GetBool("okHasSpill") == false);
    CHECK(out.GetString("okWallType") == "number");
    CHECK(out.GetString("emptyOutput") == "");
    CHECK(out.GetString("nonZeroOutput") == "bad\n");
    CHECK(out.GetInt64("nonZeroExit") == 7);
    CHECK(out.GetString("nonZeroStop") == "exited");
    CHECK(out.GetString("orphanOutput").value_or("").find("orphan-ok") !=
          std::string_view::npos);
    CHECK(out.GetInt64("orphanExit") == 3);
    CHECK(out.GetString("orphanStop") == "orphaned_pipe");
    CHECK(out.GetInt64("medLen") == 120000);
    CHECK(out.GetBool("medTrunc") == false);
    CHECK(out.GetString("timeoutMsg").value_or("").find("timed out") !=
          std::string_view::npos);
    CheckAllTrue(out, {"bgRejected", "timeoutRejected", "bigTrunc",
                       "bigHasSpill", "spillReadable"});
  }
}

TEST_CASE(
    "Codemode: cascading cancellation aborts in-flight nested calls and "
    "reaps child processes") {
  SUBCASE(
      "early return, exit(), and uncaught error immediately cancel unawaited "
      "in-flight nested calls") {
    for (std::string_view mode : {"return", "exit", "throw"}) {
      CAPTURE(mode);
      ToolHarness h;
      bool hang_started = false, hang_cancelled = false;
      h.Register(MakeDelayedTool(
          h.loop, "hang_ro", 30s, "late", true, false,
          [&](const auto&) { hang_started = true; }, {},
          [&] { hang_cancelled = true; }));
      h.Register(MakeDelayedTool(h.loop, "fast_ro", 20ms, "fast-ok", true));

      std::string script =
          "void tools.hang_ro({});\nawait tools.fast_ro({});\n";
      script += (mode == "return") ? "return 'ended-early';\n"
                : (mode == "exit") ? "text('exited-early');\nexit();\n"
                                   : "throw new Error('early-throw');\n";
      const auto r = h.Code(script);
      CHECK(hang_started);
      CHECK(hang_cancelled);
      if (mode == "throw") {
        CHECK_FALSE(r.success);
        CHECK(r.content.find("early-throw") != std::string::npos);
      } else {
        CHECK(r.success);
      }
    }
  }

  SUBCASE("timeout cancels in-flight nested bash subprocess with no orphan") {
    ToolHarness h{
        {.bash = {.termination_grace = 150ms, .interrupt_settle_wait = 300ms}}};
    const std::string pid_file = h.Path("timeout_child.pid");
    const auto r = h.Code("await tools.bash({ command: \"echo $$ > '" +
                              pid_file + "'; exec sleep 30\" });",
                          "cm_to", std::uint64_t{250});
    CHECK_FALSE(r.success);
    CHECK(r.error.code == ErrorCode::kTimeout);
    CHECK(ToolDetails(r).GetString("script_stop") == "timed_out");
    const auto pid = ReadPidFile(pid_file);
    REQUIRE(pid.has_value());
    CHECK(IsPidGone(*pid));
  }

  SUBCASE("outer CancelToken and early return both reap nested bash children") {
    ToolHarness h{
        {.bash = {.termination_grace = 150ms, .interrupt_settle_wait = 300ms}}};
    auto wait_pid_then = [&](const std::string& pid_file,
                             std::optional<std::vector<ToolOutcome>>& outs,
                             std::optional<pid_t>& found_pid,
                             std::function<void()> on_ready) {
      const auto dl = EventLoop::Now() + 5s;
      auto poll = std::make_shared<std::function<void()>>();
      *poll = [&, pid_file, dl, poll, on_ready = std::move(on_ready)]() {
        found_pid = ReadPidFile(pid_file);
        if (found_pid.has_value() || EventLoop::Now() >= dl ||
            outs.has_value()) {
          on_ready();
          return;
        }
        (void)h.loop.ScheduleTimerAfter(10ms, *poll);
      };
      (void)h.loop.ScheduleTimerAfter(10ms, *poll);
    };

    // 1. Outer CancelToken
    {
      const std::string pid_file = h.Path("cancel_child.pid");
      const std::vector<ToolCallRequest> calls{
          {.id = "cm_cancel",
           .name = "codemode",
           .arguments =
               MakeCodeArgs("await tools.bash({ command: \"echo $$ > '" +
                            pid_file + "'; exec sleep 30\" });")}};
      pike::CancelSource cs;
      std::optional<std::vector<ToolOutcome>> outs;
      std::optional<pid_t> pid;
      auto op = pike::StartTask(
          h.loop, h.pipeline.ExecuteBatch(calls, {}, cs.Token()),
          [&](auto res) { outs.emplace(std::move(res)); });
      wait_pid_then(pid_file, outs, pid, [&] { cs.Cancel(); });
      REQUIRE(h.loop.RunUntil(op.op, EventLoop::Now() + 10s).has_value());
      REQUIRE(outs.has_value());
      REQUIRE(outs->size() == 1U);
      CHECK_FALSE((*outs)[0].success);
      CHECK((*outs)[0].error.code == ErrorCode::kCancelled);
      CHECK(ToolDetails((*outs)[0]).GetString("script_stop") == "aborted");
      REQUIRE(pid.has_value());
      CHECK(IsPidGone(*pid));
    }

    // 2. Early return with unawaited bash
    {
      h.Register(
          MakeStaticDynamicTool("pid_ready", "ready", ToolExposure::kHidden));
      const std::string pid_file = h.Path("early_return_child.pid");
      const std::vector<ToolCallRequest> calls{
          {.id = "cm_early_return",
           .name = "codemode",
           .arguments = MakeCodeArgs(
               "void tools.bash({ command: \"echo $$ > '" + pid_file +
               "'; exec sleep 30\" });\n"
               "while (true) { const hits = await searchTools('pid_ready'); "
               "if (hits.some(h => h.name === 'pid_ready')) break; }\n"
               "return 'returned-while-bash-running';\n")}};
      std::optional<std::vector<ToolOutcome>> outs;
      std::optional<pid_t> pid;
      auto op =
          pike::StartTask(h.loop, h.pipeline.ExecuteBatch(calls),
                          [&](auto res) { outs.emplace(std::move(res)); });
      wait_pid_then(pid_file, outs, pid, [&] {
        (void)h.pipeline.UpdateToolExposure("pid_ready",
                                            ToolExposure::kDeferred);
      });
      REQUIRE(h.loop.RunUntil(op.op, EventLoop::Now() + 10s).has_value());
      REQUIRE(outs.has_value());
      REQUIRE(outs->size() == 1U);
      CHECK((*outs)[0].success);
      CHECK((*outs)[0].content.find("returned-while-bash-running") !=
            std::string::npos);
      REQUIRE(pid.has_value());
      CHECK(IsPidGone(*pid));
    }
  }
}

TEST_CASE("Codemode: memory limit, stack overflow, and output caps") {
  SUBCASE(
      "memory limit classifies single and gradual exhaustion as MemoryLimit "
      "and preserves partial output") {
    ToolHarness h{
        {.codemode = {.memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U}}};
    for (std::string_view code : {
             std::string_view{"text('before-big-oom'); try { return new "
                              "Uint8Array(16*1024*1024).length; } catch (e) { "
                              "text('caught-oom-bug:' + e); }"},
             std::string_view{"text('before-gradual-oom'); const c=[]; try { "
                              "while(true) c.push('x'.repeat(4096)); } catch "
                              "(e) { text('caught-oom-bug:' + e); }"},
         }) {
      CAPTURE(code);
      const auto r = h.Code(code);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == ErrorCode::kToolExecutionFailed);
      CHECK(r.error_presentation == ToolErrorPresentation::kToolRenderedBody);
      CHECK(r.content.find("before-") != std::string::npos);
      CHECK(r.content.find("caught-oom-bug") == std::string::npos);
      CHECK(ToolDetails(r).GetString("script_stop") == "memory_limit");
    }
  }

  SUBCASE(
      "deep recursion terminates cleanly with a stack overflow RangeError") {
    ToolHarness h;
    const auto caught = h.Code(R"(
      function r(n) { return r(n + 1) + 1; }
      try { r(0); return "unexpected"; }
      catch (e) { return e.name + ":" + (e.message.toLowerCase().includes("stack") ? "stack" : e.message); }
    )");
    CHECK(caught.success);
    CHECK(caught.content.find("RangeError:stack") != std::string::npos);

    const auto uncaught =
        h.Code("function b(n) { return b(n + 1) + 1; } return b(0);");
    CHECK_FALSE(uncaught.success);
    CHECK(uncaught.content.find("RangeError") != std::string::npos);
    CHECK(ToolDetails(uncaught).GetString("script_stop") == "script_error");
  }

  SUBCASE("worker output caps enforce max chars and max items with notice") {
    {
      ToolHarness h{{.codemode = {.worker_max_output_chars = 256U}}};
      const auto r = h.Code(
          R"(text("A".repeat(150)); text("B".repeat(200)); text("C".repeat(50));)");
      CHECK(r.success);
      CheckContainsAll(r.content, {"AAAA", "worker output cap"});
      CHECK(r.content.find("CCCC") == std::string::npos);
      CHECK(ToolDetails(r).GetBool("worker_output_truncated") == true);
    }
    {
      ToolHarness h{{.codemode = {.worker_max_output_items = 5U}}};
      const auto r =
          h.Code(R"(for (let i = 1; i <= 12; ++i) text("item-" + i);)");
      CHECK(r.success);
      CheckContainsAll(r.content, {"item-1", "item-5", "worker output cap"});
      CHECK(r.content.find("item-6") == std::string::npos);
      CHECK(ToolDetails(r).GetBool("worker_output_truncated") == true);
    }
  }
}

TEST_CASE(
    "Codemode: catastrophic RegExp timeout, partial output streaming, "
    "WorkerFailed, clamping, and executed-call summaries") {
  SUBCASE(
      "catastrophic RegExp backtracking terminates at deadline without "
      "stalling EventLoop and keeps partial output") {
    ToolHarness h;
    int ticks = 0;
    bool done = false;
    auto tick = std::make_shared<std::function<void()>>();
    *tick = [&] {
      if (done) return;
      ++ticks;
      (void)h.loop.ScheduleTimerAfter(15ms, *tick);
    };
    (void)h.loop.ScheduleTimerAfter(15ms, *tick);

    const std::vector<ToolCallRequest> calls{
        {.id = "cm_regex",
         .name = "codemode",
         .arguments = MakeCodeArgs(
             "text('before-catastrophic-regex'); console.log('regex-started'); "
             "return /^(a+)+$/.test('a'.repeat(32) + '!');",
             std::uint64_t{180})}};
    std::optional<std::vector<ToolOutcome>> outs;
    const auto t0 = EventLoop::Now();
    auto op =
        pike::StartTask(h.loop, h.pipeline.ExecuteBatch(calls), [&](auto res) {
          done = true;
          outs.emplace(std::move(res));
        });
    REQUIRE(h.loop.RunUntil(op.op, EventLoop::Now() + 5s).has_value());
    CHECK(EventLoop::Now() - t0 < 3s);
    CHECK(ticks >= 3);
    REQUIRE(outs.has_value());
    REQUIRE(outs->size() == 1U);
    const auto& r = outs->front();
    CHECK_FALSE(r.success);
    CHECK(r.error.code == ErrorCode::kTimeout);
    CHECK(r.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CheckContainsAll(r.content, {"before-catastrophic-regex", "regex-started"});
    CHECK(ToolDetails(r).GetString("script_stop") == "timed_out");
  }

  SUBCASE(
      "non-success outcomes retain partial output and executed nested-call "
      "summary stating side effects are not undone") {
    struct Case {
      std::string_view label, tail, stop;
      ErrorCode err;
      std::optional<std::uint64_t> timeout_ms{};
    };
    const std::vector<Case> cases{
        {"script_error", "throw new Error('boom-after-write');\n",
         "script_error", ErrorCode::kToolExecutionFailed},
        {"stalled", "await new Promise(() => {});\n", "stalled",
         ErrorCode::kToolExecutionFailed},
        {"memory_limit", "const b = new Uint8Array(16 * 1024 * 1024);\n",
         "memory_limit", ErrorCode::kToolExecutionFailed},
        {"call_limit",
         "await tools.read({ path: 'side.txt' });\nawait tools.read({ path: "
         "'side.txt' });\n",
         "call_limit_exceeded", ErrorCode::kToolExecutionFailed},
        {"timed_out", "await tools.bash({ command: 'sleep 30' });\n",
         "timed_out", ErrorCode::kTimeout, std::uint64_t{200}},
    };
    ToolHarness h{
        {.bash = {.termination_grace = 100ms, .interrupt_settle_wait = 250ms},
         .codemode = {.max_tool_calls = 2U,
                      .memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U}}};

    for (const auto& c : cases) {
      CAPTURE(c.label);
      const std::string lbl{c.label};
      const auto r =
          h.Code("await tools.write({ path: 'side.txt', content: 'persisted-" +
                     lbl + "' });\ntext('partial-text-" + lbl +
                     "');\nconsole.warn('partial-warn-" + lbl + "');\n" +
                     std::string{c.tail},
                 "cm_1", c.timeout_ms);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == c.err);
      CHECK(r.error_presentation == ToolErrorPresentation::kToolRenderedBody);
      CheckContainsAll(r.content, {"partial-text-" + lbl, "partial-warn-" + lbl,
                                   "side effects are not undone", "write"});
      CHECK(h.ReadDisk("side.txt") == "persisted-" + lbl);
      const auto det = ToolDetails(r);
      CHECK(det.GetString("script_stop") == c.stop);
      CHECK(det.GetUint64("nested_calls_total").value_or(0U) >= 1U);
      CHECK(det.GetUint64("nested_calls_ok").value_or(0U) >= 1U);
      if (c.stop == "timed_out") {
        CHECK(det.GetUint64("nested_calls_cancelled").value_or(0U) >= 1U);
      }
    }
  }

  SUBCASE(
      "Aborted preserves incrementally streamed partial output and executed "
      "nested-call summary") {
    ToolHarness h{
        {.bash = {.termination_grace = 100ms, .interrupt_settle_wait = 250ms}}};
    const std::string pid_file = h.Path("abort_partial.pid");
    const std::vector<ToolCallRequest> calls{
        {.id = "cm_abort_partial",
         .name = "codemode",
         .arguments = MakeCodeArgs(
             "await tools.write({ path: 'aborted_side.txt', content: 'kept' "
             "});\n"
             "text('partial-before-abort');\nconsole.log('log-before-abort');\n"
             "await tools.bash({ command: \"echo $$ > '" +
             pid_file + "'; exec sleep 30\" });\n")}};
    pike::CancelSource cs;
    std::optional<std::vector<ToolOutcome>> outs;
    auto op =
        pike::StartTask(h.loop, h.pipeline.ExecuteBatch(calls, {}, cs.Token()),
                        [&](auto res) { outs.emplace(std::move(res)); });
    const auto dl = EventLoop::Now() + 5s;
    auto poll = std::make_shared<std::function<void()>>();
    *poll = [&] {
      if (ReadPidFile(pid_file).has_value() || EventLoop::Now() >= dl ||
          outs.has_value()) {
        cs.Cancel();
        return;
      }
      (void)h.loop.ScheduleTimerAfter(10ms, *poll);
    };
    (void)h.loop.ScheduleTimerAfter(10ms, *poll);

    REQUIRE(h.loop.RunUntil(op.op, EventLoop::Now() + 10s).has_value());
    REQUIRE(outs.has_value());
    const auto& r = outs->front();
    CHECK_FALSE(r.success);
    CHECK(r.error.code == ErrorCode::kCancelled);
    CHECK(r.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CheckContainsAll(r.content,
                     {"partial-before-abort", "log-before-abort",
                      "side effects are not undone", "write", "bash"});
    CHECK(h.ReadDisk("aborted_side.txt") == "kept");
    const auto det = ToolDetails(r);
    CHECK(det.GetString("script_stop") == "aborted");
    CHECK(det.GetUint64("nested_calls_total") == 2U);
    CHECK(det.GetUint64("nested_calls_ok") == 1U);
    CHECK(det.GetUint64("nested_calls_cancelled") == 1U);
  }

  SUBCASE("timeout_ms default and clamping are enforced and disclosed") {
    ToolHarness h{
        {.codemode = {.default_timeout_ms = 140U, .max_timeout_ms = 180U}}};
    const auto def = h.Code("while (true) {}");
    CHECK_FALSE(def.success);
    CHECK(def.error.code == ErrorCode::kTimeout);
    const auto ddet = ToolDetails(def);
    CHECK(ddet.GetString("script_stop") == "timed_out");
    CHECK(ddet.GetUint64("effective_timeout_ms") == 140U);
    CHECK(ddet.GetBool("timeout_clamped") == false);

    const auto clamp =
        h.Code("return 'fast-clamped';", "cm_1", std::uint64_t{999'999U});
    CHECK(clamp.success);
    CheckContainsAll(clamp.content, {"fast-clamped", "timeout clamped"});
    const auto cdet = ToolDetails(clamp);
    CHECK(cdet.GetBool("timeout_clamped") == true);
    CHECK(cdet.GetUint64("effective_timeout_ms") == 180U);
    CHECK(cdet.GetUint64("requested_timeout_ms") == 999'999U);
  }

  SUBCASE(
      "WorkerFailed classifies SIGKILL of live worker while preserving partial "
      "output and cancelling in-flight nested calls") {
    ToolHarness h;
    bool nested_cancelled = false;
    pid_t killed_pid = -1;
    h.Register({.schema = {.name = "wait_for_worker_kill",
                           .parameters_json = R"({"type":"object"})"},
                .read_only = true,
                .start = [&](const ToolCallRequest&,
                             DynamicTool::CompletionCallback) -> pike::AsyncOp {
                  const auto op = h.loop.CreateOp();
                  (void)h.loop.ScheduleTimer(EventLoop::Now() + 1ms, [&] {
                    killed_pid = FindCodemodeWorkerPid();
                    if (killed_pid > 1) (void)::kill(killed_pid, SIGKILL);
                  });
                  return {.op = op, .cancel = [&, op] {
                            nested_cancelled = true;
                            h.loop.Complete(op);
                          }};
                }});
    const auto r = h.Code(R"JS(
      text("partial-before-sigkill"); console.warn("log-before-sigkill");
      await tools.wait_for_worker_kill({}); return "unreachable";
    )JS");
    CHECK(killed_pid > 1);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == ErrorCode::kSubprocessFailed);
    CHECK(r.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CheckContainsAll(
        r.content, {"[codemode worker_failed after ", "partial-before-sigkill",
                    "log-before-sigkill", "side effects are not undone"});
    CHECK(nested_cancelled);
    const auto det = ToolDetails(r);
    CHECK(det.GetString("script_stop") == "worker_failed");
    CHECK(det.GetUint64("nested_calls_cancelled") == 1U);
  }
}

TEST_CASE(
    "Codemode: Read Budget output shaping, max_output_tokens override, and "
    "session-scoped Output Spill with read continuation") {
  SUBCASE(
      "exceeding default 2000-line Read Budget keeps head+tail, spills to "
      "session artifacts dir, and is inspectable via read(path, offset, "
      "limit)") {
    ToolHarness h{{.bash_session_env = {.session_id = "sess-spill-42"}},
                  /*with_artifacts=*/true};
    const auto r = h.Code(
        R"(const l=[]; for (let i=1; i<=2500; ++i) l.push("LINE-"+String(i).padStart(4,"0")); return l.join("\n");)",
        "cm_spill_lines");
    CHECK(r.success);
    CheckContainsAll(r.content,
                     {"LINE-0001", "LINE-2500", "omitted", "read(path="});
    CHECK(r.content.find("LINE-0500") == std::string::npos);
    REQUIRE(r.spilled_output_path.has_value());
    CheckContainsAll(*r.spilled_output_path,
                     {"sess-spill-42", "cm_spill_lines.log"});
    CHECK(r.raw_byte_size > 20'000U);
    REQUIRE(r.structured_json.has_value());
    CheckContainsNone(*r.structured_json, {"LINE-0001", "LINE-2500"});
    const auto det = ParseJson(*r.structured_json);
    CHECK(det.GetString("script_stop") == "completed");
    CHECK(det.GetBool("truncated") == true);
    CHECK(det.GetString("spill_path") == *r.spilled_output_path);
    CHECK(det.GetUint64("total_lines") == 2500U);

    const auto rd = h.ReadSpill(*r.spilled_output_path, 500, 5, "rd_spill");
    CHECK(rd.success);
    CheckContainsAll(rd.content, {"LINE-0500", "LINE-0504"});
  }

  SUBCASE(
      "default 50000-char Read Budget spills and max_output_tokens overrides "
      "both downward and upward") {
    ToolHarness h;
    const std::string sixty_k =
        R"(const l=[]; for (let i=1; i<=120; ++i) l.push("ROW-"+String(i).padStart(3,"0")+"-"+"x".repeat(492)); return l.join("\n");)";

    const auto def_r = h.Code(sixty_k, "cm_60k_default");
    CHECK(def_r.success);
    CheckContainsAll(def_r.content, {"ROW-001-", "ROW-120-"});
    CHECK(def_r.content.find("ROW-020-") == std::string::npos);
    REQUIRE(def_r.spilled_output_path.has_value());

    const auto raised =
        h.Code(sixty_k, "cm_60k_raised", std::nullopt, std::uint64_t{20'000U});
    CHECK(raised.success);
    CHECK_FALSE(raised.spilled_output_path.has_value());
    CheckContainsAll(raised.content, {"ROW-001-", "ROW-060-", "ROW-120-"});
    CHECK(ToolDetails(raised).GetBool("truncated") == false);

    const auto low = h.Code(
        R"(const o=[]; for (let i=1; i<=40; ++i) o.push("SMALL-"+String(i).padStart(2,"0")+"-"+"y".repeat(70)); return o.join("\n");)",
        "cm_low_budget", std::nullopt, std::uint64_t{200U});
    CHECK(low.success);
    CheckContainsAll(low.content, {"SMALL-01-", "SMALL-40-"});
    CHECK(low.content.find("SMALL-20-") == std::string::npos);
    REQUIRE(low.spilled_output_path.has_value());
    const auto rd = h.ReadSpill(*low.spilled_output_path, 20, 2, "rd_low");
    CHECK(rd.success);
    CHECK(rd.content.find("SMALL-20-") != std::string::npos);

    const auto cjk = h.Code(
        "const o=[]; for (let i=1; i<=100; ++i) "
        "o.push('CJK-'+i+'-'+'\\u4e2d\\u6587'.repeat(100)); return "
        "o.join('\\n');",
        "cm_cjk_budget");
    CHECK(cjk.success);
    CheckContainsAll(cjk.content, {"CJK-1-", "CJK-100-"});
    REQUIRE(cjk.spilled_output_path.has_value());
  }

  SUBCASE(
      "oversized partial output on failing script spills cleanly while keeping "
      "diagnostics and executed nested-call summary") {
    ToolHarness h{{.bash_session_env = {.session_id = "sess-err-spill"}},
                  /*with_artifacts=*/true};
    const auto r = h.Code(R"(
      await tools.write({ path: "kept_before_err.txt", content: "ok" });
      const l = [];
      for (let i = 1; i <= 2500; ++i) l.push("PARTIAL-" + String(i).padStart(4, "0"));
      text(l.join("\n"));
      throw new Error("boom-after-big-output");
    )",
                          "cm_err_spill");
    CHECK_FALSE(r.success);
    CHECK(r.error.code == ErrorCode::kToolExecutionFailed);
    CheckContainsAll(r.content,
                     {"boom-after-big-output", "PARTIAL-0001", "PARTIAL-2500",
                      "side effects are not undone"});
    CHECK(r.content.find("PARTIAL-0500") == std::string::npos);
    REQUIRE(r.spilled_output_path.has_value());
    const auto det = ToolDetails(r);
    CHECK(det.GetString("script_stop") == "script_error");
    CHECK(det.GetBool("truncated") == true);
    CHECK(det.GetString("spill_path") == *r.spilled_output_path);
    CHECK(det.GetUint64("nested_calls_ok") == 1U);
  }
}

TEST_CASE(
    "Codemode: progress updates stream throttled body-free snapshots and "
    "terminal metadata") {
  SUBCASE(
      "coalesces rapid nested-call bursts, flushes on completion, bounds "
      "previews and call list, and stays strictly body-free") {
    std::vector<ToolProgressUpdate> updates;
    std::vector<std::string> starts;
    std::size_t out_chunks = 0U;
    ToolHarness h{
        {.observer =
             [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase p) {
               if (p == ToolPipeline::ExecutionPhase::kStarted) {
                 starts.push_back(req.name);
               }
             },
         .output_observer =
             [&](const pike::tools::ToolOutputChunk&) { ++out_chunks; },
         .progress_observer =
             [&](const ToolProgressUpdate& u) { updates.push_back(u); }}};
    h.Register(MakeStaticDynamicTool(
        "fast_echo", "SECRET_FAST_BODY_SHOULD_NOT_LEAK_TO_PROGRESS"));
    h.Register(MakeDelayedTool(h.loop, "slow_step", 140ms,
                               "SECRET_SLOW_BODY_SHOULD_NOT_LEAK", true, true));
    h.Register(
        {.schema = {.name = "big_err",
                    .parameters_json = R"({"type":"object"})"},
         .read_only = true,
         .start = [](const ToolCallRequest&,
                     DynamicTool::CompletionCallback done) -> pike::AsyncOp {
           done(pike::Fail(ErrorCode::kToolExecutionFailed,
                           "LONG_ERR_" + std::string(700U, 'E')));
           return {};
         }});

    const auto r = h.Code(R"(
      await tools.slow_step({ payload: "A".repeat(400) });
      for (let i = 0; i < 22; ++i) await tools.fast_echo({ idx: i });
      try { await tools.big_err({ reason: "check-err-trunc" }); } catch (_) {}
      return "SCRIPT_SECRET_RETURN_BODY";
    )",
                          "cm_prog_1");
    REQUIRE(r.success);
    const std::size_t at_done = updates.size();
    REQUIRE(PumpLoopFor(h.loop, 130ms, 2s).has_value());
    CHECK(updates.size() == at_done);
    CHECK(starts == std::vector<std::string>{"codemode"});
    CHECK(out_chunks == 0U);
    REQUIRE(updates.size() >= 2U);
    CHECK(updates.size() < 20U);

    CHECK(updates.front().tool_call_id == "cm_prog_1");
    CHECK(updates.front().tool_name == "codemode");
    const auto first = ParseCodemodeProgressJson(updates.front().progress_json);
    CHECK(first.nested_calls_total == 1U);
    CHECK(first.nested_calls_running == 1U);
    REQUIRE(first.calls.size() == 1U);
    CHECK(first.calls[0].id == 1U);
    CHECK(first.calls[0].name == "slow_step");
    CHECK(first.calls[0].status == "running");
    CHECK_FALSE(first.calls[0].duration_ms.has_value());
    CHECK_FALSE(first.calls[0].args_preview.empty());
    CHECK(first.calls[0].args_preview.size() <= 200U);
    CHECK(first.calls[0].args_preview.ends_with("..."));

    for (const auto& u : updates) {
      CheckContainsNone(u.progress_json,
                        {"SECRET_FAST_BODY", "SECRET_SLOW_BODY",
                         "SCRIPT_SECRET_RETURN_BODY"});
    }
    const auto last = ParseCodemodeProgressJson(updates.back().progress_json);
    CHECK(last.nested_calls_total == 24U);
    CHECK(last.nested_calls_running == 0U);
    CHECK(last.nested_calls_ok == 23U);
    CHECK(last.nested_calls_failed == 1U);
    CHECK(last.nested_calls_cancelled == 0U);
    CHECK(last.calls_truncated);
    CHECK(last.calls.size() == 20U);
    CHECK(last.calls.back().name == "big_err");
    CHECK(last.calls.back().status == "error");
    CHECK(last.calls.back().duration_ms.has_value());
    REQUIRE(last.calls.back().error_preview.has_value());
    CHECK(last.calls.back().error_preview->size() <= 500U);
    CHECK(last.calls.back().error_preview->starts_with("LONG_ERR_"));
    CHECK(last.calls.back().error_preview->ends_with("..."));

    REQUIRE(r.structured_json.has_value());
    CheckContainsNone(*r.structured_json,
                      {"SECRET_FAST_BODY", "SCRIPT_SECRET_RETURN_BODY"});
    const auto det = ParseCodemodeDetailsJson(*r.structured_json);
    CHECK(det.script_stop == "completed");
    CHECK(det.wall_time_ms >= 100U);
    CHECK(det.budget_used.lines >= 1U);
    CHECK(det.budget_used.chars > 0U);
    CHECK(det.budget_used.est_tokens > 0U);
    CHECK(det.nested_calls_total == 24U);
    CHECK(det.nested_calls_ok == 23U);
    CHECK(det.nested_calls_failed == 1U);
    CHECK(det.nested_calls_cancelled == 0U);
    CHECK(det.calls_truncated);
    CHECK(det.calls.size() == 20U);
    CHECK(det.calls.back().name == "big_err");
    CHECK(det.calls.back().status == "error");
    REQUIRE(det.calls.back().error_preview.has_value());
    CHECK(det.calls.back().error_preview->size() <= 500U);
  }

  SUBCASE(
      "cancellation immediately flushes cancelled call status and emits zero "
      "late updates") {
    ToolHarness h;
    std::vector<ToolProgressUpdate> updates;
    h.pipeline.SetProgressObserver(
        [&](const ToolProgressUpdate& u) { updates.push_back(u); });
    h.Register(
        MakeDelayedTool(h.loop, "hang_tool", 10s, "too-late", true, true));

    const std::vector<ToolCallRequest> calls{
        {.id = "cm_prog_cancel",
         .name = "codemode",
         .arguments = MakeCodeArgs("await tools.hang_tool({ k: 'v' });")}};
    std::vector<ToolOutcome> outs;
    const auto done_op = h.loop.CreateOp();
    const auto batch_op = h.pipeline.StartBatch(calls, [&](auto res) {
      outs = std::move(res);
      h.loop.Complete(done_op);
    });
    const auto dl = EventLoop::Now() + 5s;
    auto cancel_when = std::make_shared<std::function<void()>>();
    *cancel_when = [&] {
      if (!updates.empty() || EventLoop::Now() >= dl) {
        (void)h.pipeline.Cancel(batch_op);
        return;
      }
      (void)h.loop.ScheduleTimerAfter(5ms, *cancel_when);
    };
    (void)h.loop.ScheduleTimerAfter(5ms, *cancel_when);

    REQUIRE(h.loop.RunUntil(done_op, EventLoop::Now() + 5s).has_value());
    const std::size_t at_cancel = updates.size();
    REQUIRE(PumpLoopFor(h.loop, 130ms, 2s).has_value());
    CHECK(updates.size() == at_cancel);
    REQUIRE(outs.size() == 1U);
    CHECK_FALSE(outs[0].success);
    REQUIRE(updates.size() >= 2U);

    const auto last = ParseCodemodeProgressJson(updates.back().progress_json);
    CHECK(last.nested_calls_total == 1U);
    CHECK(last.nested_calls_running == 0U);
    CHECK(last.nested_calls_cancelled == 1U);
    REQUIRE(last.calls.size() == 1U);
    CHECK(last.calls[0].status == "cancelled");

    REQUIRE(outs[0].structured_json.has_value());
    const auto det = ParseCodemodeDetailsJson(*outs[0].structured_json);
    CHECK(det.script_stop == "aborted");
    CHECK(det.nested_calls_cancelled == 1U);
    REQUIRE(det.calls.size() == 1U);
    CHECK(det.calls[0].status == "cancelled");
  }

  SUBCASE(
      "destroying ToolPipeline synchronously inside ProgressObserver is safe") {
    EventLoop loop;
    pike::test::TempDir ws;
    auto p = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = ws.Path()});
    const auto destroyed_op = loop.CreateOp();
    p->SetProgressObserver([&](const ToolProgressUpdate&) {
      p.reset();
      loop.Complete(destroyed_op);
    });
    REQUIRE(p->RegisterTool(MakeStaticDynamicTool("ping", "pong")).has_value());
    const std::vector<ToolCallRequest> calls{
        {.id = "cm_prog_reentrant",
         .name = "codemode",
         .arguments = MakeCodeArgs("return await tools.ping({});")}};
    (void)p->StartBatch(calls, [](auto) {});
    REQUIRE(loop.RunUntil(destroyed_op, EventLoop::Now() + 5s).has_value());
    CHECK(p == nullptr);
  }
}

TEST_CASE(
    "Codemode: multi-chunk IPC framing and prelude edge cases "
    "(BigInt/circular/Proxy/intrinsics)") {
  ToolHarness h;

  SUBCASE(
      "large >128KiB script and >128KiB nested tool payload frame cleanly") {
    h.Register(MakeStaticDynamicTool("big_echo", std::string(140'000U, 'Z')));
    std::string script = "const pad = \"";
    script.append(135'000U, 'A');
    script += R"(";
      const got = await tools.big_echo({});
      return { padLen: pad.length, gotLen: got.length, endsZ: got.endsWith("ZZZ") };
    )";
    const auto out = h.CodeJson(script);
    CHECK(out.GetInt64("padLen") == 135'000);
    CHECK(out.GetInt64("gotLen") == 140'000);
    CHECK(out.GetBool("endsZ") == true);
  }

  SUBCASE(
      "prelude freezes hidden intrinsic prototypes, tools Proxy traps, "
      "and formats BigInt and circular graphs") {
    const auto r = h.Code(R"JS(
      const throwsTE = fn => { try { fn(); return false; } catch (e) { return e instanceof TypeError; } };
      const cyclic = { label: "loop", count: 42n }; cyclic.self = cyclic;
      text(cyclic); console.log("bigint:", 99n);
      return {
        typedArrayProtoFrozen: Object.isFrozen(Object.getPrototypeOf(Uint8Array.prototype)),
        asyncFnCtorFrozen: Object.isFrozen(Object.getPrototypeOf(async function() {}).constructor),
        genFnCtorFrozen: Object.isFrozen(Object.getPrototypeOf(function*() {}).constructor),
        asyncGenFnCtorFrozen: Object.isFrozen(Object.getPrototypeOf(async function*() {}).constructor),
        strIterFrozen: Object.isFrozen(Object.getPrototypeOf(""[Symbol.iterator]())),
        mapIterFrozen: Object.isFrozen(Object.getPrototypeOf((new Map())[Symbol.iterator]())),
        setIterFrozen: Object.isFrozen(Object.getPrototypeOf((new Set())[Symbol.iterator]())),
        reIterFrozen: Object.isFrozen(Object.getPrototypeOf("".matchAll(/a/g))),
        toolsThenUndef: tools.then === undefined,
        toolsToJsonUndef: tools.toJSON === undefined,
        toolsSetBlocked: throwsTE(() => { tools.x = 1; }),
        toolsDeleteBlocked: throwsTE(() => { delete tools.read; }),
        toolsDefineBlocked: throwsTE(() => { Object.defineProperty(tools, "x", { value: 1 }); }),
        toolsSetProtoBlocked: throwsTE(() => { Object.setPrototypeOf(tools, {}); }),
      };
    )JS");
    REQUIRE(r.success);
    CheckContainsAll(r.content, {"[Circular]", "\"42n\"", "[log] bigint: 99"});
    constexpr std::string_view kMarker = "==> text 2/2 <==\n";
    const auto m = r.content.find(kMarker);
    REQUIRE(m != std::string::npos);
    const auto s = m + kMarker.size();
    const auto e = r.content.find("\n\n<console_output>", s);
    REQUIRE(e != std::string::npos);
    const auto out = ParseJson(std::string_view{r.content}.substr(s, e - s));
    CheckAllTrue(
        out, {"typedArrayProtoFrozen", "asyncFnCtorFrozen", "genFnCtorFrozen",
              "asyncGenFnCtorFrozen", "strIterFrozen", "mapIterFrozen",
              "setIterFrozen", "reIterFrozen", "toolsThenUndef",
              "toolsToJsonUndef", "toolsSetBlocked", "toolsDeleteBlocked",
              "toolsDefineBlocked", "toolsSetProtoBlocked"});
  }
}
