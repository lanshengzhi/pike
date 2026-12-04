#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::ExecuteBatchSync;
using pike::test::TempDir;
using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;
using pike::tools::ToolSelectionOptions;

std::optional<pike::ai::ToolSchema> FindSchema(const ToolPipeline& pipeline,
                                               std::string_view name) {
  for (const auto& schema : pipeline.ToolSchemas()) {
    if (schema.name == name) {
      return schema;
    }
  }
  return std::nullopt;
}

bool ContainsCodemodeName(const std::vector<std::string>& names,
                          std::string_view target) {
  return std::ranges::find(names, target) != names.end();
}

ToolOutcome RunCodemode(pike::EventLoop& loop, ToolPipeline& pipeline,
                        std::string arguments, std::string id = "cm_1") {
  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = std::move(id),
                      .name = "codemode",
                      .arguments = std::move(arguments)},
  };
  auto outcomes = ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1U);
  return std::move(outcomes.front());
}

std::string MakeCodeArgs(std::string_view code,
                         std::optional<std::uint64_t> timeout_ms = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.OptField("timeout_ms", timeout_ms);
  w.EndObject();
  return w.Finish();
}

ToolOutcome RunCode(pike::EventLoop& loop, ToolPipeline& pipeline,
                    std::string_view code, std::string id = "cm_1") {
  return RunCodemode(loop, pipeline, MakeCodeArgs(code), std::move(id));
}

std::string_view StripCompletedHeader(std::string_view content) {
  const std::size_t sep = content.find("\n\n");
  REQUIRE(sep != std::string_view::npos);
  const std::string_view header = content.substr(0U, sep);
  CHECK(header.starts_with("[codemode completed in "));
  CHECK(header.ends_with("ms]"));
  return content.substr(sep + 2U);
}

void CheckCleanScriptStackFrames(std::string_view content,
                                 std::string_view expected_location) {
  CHECK(content.find(expected_location) != std::string_view::npos);
  std::size_t frame_count = 0U;
  std::size_t pos = 0U;
  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? content.substr(pos)
                                : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1U;
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
      line.remove_prefix(1U);
    }
    if (line.starts_with("at ")) {
      ++frame_count;
      CAPTURE(line);
      CHECK(line.find("codemode.js:") != std::string_view::npos);
    }
  }
  CHECK(frame_count >= 1U);
}

}  // namespace

TEST_CASE("Codemode: default registration, Wire Struct schema, and selection") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("active by default alongside built-in tools with standard schema") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    CHECK(pipeline.HasTool("codemode"));
    CHECK(ContainsCodemodeName(pipeline.ActiveToolNames(), "codemode"));
    CHECK(ContainsCodemodeName(pipeline.ActiveToolNames(), "read"));
    CHECK(ContainsCodemodeName(pipeline.ActiveToolNames(), "bash"));
    CHECK(ContainsCodemodeName(pipeline.ActiveToolNames(), "edit"));
    CHECK(ContainsCodemodeName(pipeline.ActiveToolNames(), "write"));
    CHECK_FALSE(pike::tools::BuiltinToolPromptSnippet("codemode").empty());

    const auto schema = FindSchema(pipeline, "codemode");
    REQUIRE(schema.has_value());
    if (!schema.has_value()) {
      return;
    }
    CHECK_FALSE(schema->description.empty());

    const auto params = pike::test::ParseJson(schema->parameters_json);
    CHECK(params.GetString("type") == "object");
    CHECK(params.GetBool("additionalProperties") == false);

    const auto& props_val = pike::test::RequireField(params, "properties");
    const auto* props = props_val.AsObject();
    REQUIRE(props != nullptr);
    CHECK(pike::test::RequireField(props_val, "code").GetString("type") ==
          "string");
    CHECK(pike::test::RequireField(props_val, "timeout_ms").GetString("type") ==
          "integer");
    CHECK(pike::test::RequireField(props_val, "max_output_tokens")
              .GetString("type") == "integer");
    CHECK(props->size() == 3U);

    const auto* req = params.GetArray("required");
    REQUIRE(req != nullptr);
    REQUIRE(req->size() == 1U);
    REQUIRE((*req)[0].AsString() != nullptr);
    CHECK(*(*req)[0].AsString() == "code");
  }

  SUBCASE("excluded by tool-selection filters") {
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{.exclude_tools = {"codemode"}}}};
      CHECK_FALSE(ContainsCodemodeName(pipeline.ActiveToolNames(), "codemode"));
      CHECK_FALSE(FindSchema(pipeline, "codemode").has_value());
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{.no_builtin_tools = true}}};
      CHECK_FALSE(ContainsCodemodeName(pipeline.ActiveToolNames(), "codemode"));
    }
    {
      ToolPipeline pipeline{loop,
                            {.workspace_root = workspace.Path(),
                             .selection = ToolSelectionOptions{
                                 .no_builtin_tools = true,
                                 .cli_tools = std::vector<std::string>{"*"}}}};
      CHECK_FALSE(ContainsCodemodeName(pipeline.ActiveToolNames(), "codemode"));
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{.no_tools = true}}};
      CHECK_FALSE(ContainsCodemodeName(pipeline.ActiveToolNames(), "codemode"));
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{
               .cli_tools = std::vector<std::string>{"-codemode"}}}};
      CHECK_FALSE(ContainsCodemodeName(pipeline.ActiveToolNames(), "codemode"));
      CHECK(ContainsCodemodeName(pipeline.ActiveToolNames(), "read"));
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{
               .settings_default_tools =
                   std::vector<std::string>{"read", "bash"}}}};
      CHECK_FALSE(ContainsCodemodeName(pipeline.ActiveToolNames(), "codemode"));
    }
  }
}

TEST_CASE("Codemode: rejects invalid wire arguments before execution") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  for (const std::string_view bad_args : {
           std::string_view{R"({})"},
           std::string_view{R"({"code":""})"},
           std::string_view{R"({"code":"   \n\t "})"},
           std::string_view{R"({"code":"return 1","timeout_ms":0})"},
           std::string_view{R"({"code":"return 1","max_output_tokens":0})"},
           std::string_view{R"({"code":"return 1","unknown_flag":true})"},
       }) {
    CAPTURE(bad_args);
    const ToolOutcome outcome =
        RunCodemode(loop, pipeline, std::string{bad_args});
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
  }
}

TEST_CASE(
    "Codemode: pure JS execution with return, await, text, console, exit") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  SUBCASE("top-level return and top-level await") {
    const ToolOutcome r1 = RunCode(loop, pipeline, R"(
      const a = await Promise.resolve(20);
      const [b, c] = await Promise.all([Promise.resolve(12), Promise.resolve(10)]);
      return { sum: a + b + c, label: "ok" };
    )");
    CHECK(r1.success);
    CHECK(r1.content.starts_with("[codemode completed in "));
    CHECK(r1.content.find("\"sum\": 42") != std::string::npos);
    CHECK(r1.content.find("\"label\": \"ok\"") != std::string::npos);
    REQUIRE(r1.structured_json.has_value());
    if (r1.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r1.structured_json);
      CHECK(details.GetString("script_stop") == "completed");
    }

    const ToolOutcome r_empty = RunCode(loop, pipeline, "const x = 1 + 1;");
    CHECK(r_empty.success);
    CHECK(StripCompletedHeader(r_empty.content) == "(no output)");
  }

  SUBCASE("text(value) emits ordered items and preserves return value") {
    const ToolOutcome r = RunCode(loop, pipeline, R"(
      text("first item");
      text({ count: 3 });
      return "final return";
    )");
    CHECK(r.success);
    const std::size_t p1 = r.content.find("first item");
    const std::size_t p2 = r.content.find("\"count\": 3");
    const std::size_t p3 = r.content.find("final return");
    REQUIRE(p1 != std::string::npos);
    REQUIRE(p2 != std::string::npos);
    REQUIRE(p3 != std::string::npos);
    CHECK(p1 < p2);
    CHECK(p2 < p3);
  }

  SUBCASE("console.{log,info,warn,error,debug} renders in trailing block") {
    const ToolOutcome r = RunCode(loop, pipeline, R"(
      console.log("m-log", 1);
      console.info("m-info");
      console.warn("m-warn");
      console.error("m-error");
      console.debug("m-debug");
      text("primary-body");
    )");
    CHECK(r.success);
    const std::size_t body_pos = r.content.find("primary-body");
    const std::size_t open_pos = r.content.find("<console_output>");
    const std::size_t close_pos = r.content.find("</console_output>");
    REQUIRE(body_pos != std::string::npos);
    REQUIRE(open_pos != std::string::npos);
    REQUIRE(close_pos != std::string::npos);
    CHECK(body_pos < open_pos);
    CHECK(open_pos < close_pos);
    const std::string_view console_block =
        std::string_view{r.content}.substr(open_pos, close_pos - open_pos);
    CHECK(console_block.find("m-log 1") != std::string_view::npos);
    CHECK(console_block.find("m-info") != std::string_view::npos);
    CHECK(console_block.find("m-warn") != std::string_view::npos);
    CHECK(console_block.find("m-error") != std::string_view::npos);
    CHECK(console_block.find("m-debug") != std::string_view::npos);
  }

  SUBCASE("exit() terminates early uncatchably and keeps prior output") {
    const ToolOutcome r = RunCode(loop, pipeline, R"(
      text("before-exit");
      console.log("log-before-exit");
      try {
        exit();
      } catch (e) {
        text("caught-exit-bug");
      }
      text("after-exit-bug");
      return "return-after-exit-bug";
    )");
    CHECK(r.success);
    CHECK(r.content.find("before-exit") != std::string::npos);
    CHECK(r.content.find("log-before-exit") != std::string::npos);
    CHECK(r.content.find("caught-exit-bug") == std::string::npos);
    CHECK(r.content.find("after-exit-bug") == std::string::npos);
    CHECK(r.content.find("return-after-exit-bug") == std::string::npos);
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "completed");
      CHECK(details.GetBool("exited_early") == true);
    }
  }

  SUBCASE("non-read_only scheduling serializes codemode relative to reads") {
    pike::test::WriteFile(workspace.Path() + "/a.txt", "hello\n");
    std::vector<std::string> events;
    pipeline.SetExecutionObserver(
        [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase phase) {
          events.push_back(req.id + ":" +
                           (phase == ToolPipeline::ExecutionPhase::kStarted
                                ? "start"
                                : "finish"));
        });
    const std::vector<ToolCallRequest> batch{
        ToolCallRequest{
            .id = "r1", .name = "read", .arguments = R"({"path":"a.txt"})"},
        ToolCallRequest{.id = "cm",
                        .name = "codemode",
                        .arguments = MakeCodeArgs("return 'serial';")},
        ToolCallRequest{
            .id = "r2", .name = "read", .arguments = R"({"path":"a.txt"})"},
    };
    const auto outcomes = ExecuteBatchSync(loop, pipeline, batch);
    REQUIRE(outcomes.size() == 3U);
    CHECK(outcomes[0].success);
    CHECK(outcomes[1].success);
    CHECK(outcomes[2].success);
    CHECK(events == std::vector<std::string>{"r1:start", "r1:finish",
                                             "cm:start", "cm:finish",
                                             "r2:start", "r2:finish"});
  }
}

TEST_CASE("Codemode: sandbox lockdown blocks host capabilities and mutation") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  SUBCASE(
      "disables eval, Function, WeakRef, timers, network, fs, and modules") {
    const ToolOutcome r = RunCode(loop, pipeline, R"(
      function throws(fn) {
        try {
          fn();
          return false;
        } catch (_e) {
          return true;
        }
      }
      let dynamicImportRejected = false;
      try {
        await import("os");
      } catch (_e) {
        dynamicImportRejected = true;
      }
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
        pureJsWorks:
          new Map([["k", 1]]).get("k") === 1 &&
          new Set([1, 2]).size === 2 &&
          new Uint8Array([7])[0] === 7 &&
          (2n ** 10n) === 1024n &&
          /abc/.test("zabc") &&
          new Proxy({ x: 9 }, {}).x === 9 &&
          typeof new Date(0).toISOString() === "string",
      };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);
    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    for (const std::string_view key : {
             std::string_view{"noEval"},
             std::string_view{"noFunctionCtor"},
             std::string_view{"noFnProtoCtor"},
             std::string_view{"noAsyncCtor"},
             std::string_view{"noGenCtor"},
             std::string_view{"noWeakRef"},
             std::string_view{"noFinalizationRegistry"},
             std::string_view{"noSetTimeout"},
             std::string_view{"noSetInterval"},
             std::string_view{"noFetch"},
             std::string_view{"noRequire"},
             std::string_view{"noProcess"},
             std::string_view{"noStd"},
             std::string_view{"noOs"},
             std::string_view{"dynamicImportRejected"},
             std::string_view{"pureJsWorks"},
         }) {
      CAPTURE(key);
      CHECK(out.GetBool(key) == true);
    }
  }

  SUBCASE("freezes prototypes and globalThis while avoiding override mistake") {
    const ToolOutcome r = RunCode(loop, pipeline, R"(
      function throwsTypeError(fn) {
        try {
          fn();
          return false;
        } catch (e) {
          return e instanceof TypeError;
        }
      }
      const obj = {};
      obj.toString = () => "instance-ok";
      const err = new Error("boom");
      err.name = "CustomErr";
      class SubErr extends Error {
        constructor(msg) {
          super(msg);
          this.name = "SubErr";
        }
      }
      const sub = new SubErr("sub-boom");
      const unfrozenGlobalProtos = Object.getOwnPropertyNames(globalThis).filter(name => {
        if (name === "globalThis" || name === "tools") return false;
        const val = globalThis[name];
        if (!val || (typeof val !== "object" && typeof val !== "function")) return false;
        const pDesc = Object.getOwnPropertyDescriptor(val, "prototype");
        const proto = pDesc && "value" in pDesc ? pDesc.value : undefined;
        return proto && (typeof proto === "object" || typeof proto === "function") && !Object.isFrozen(proto);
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
        internalErrorProtoFrozen:
          typeof InternalError === "undefined" || Object.isFrozen(InternalError.prototype),
        arrayIterProtoFrozen: Object.isFrozen(Object.getPrototypeOf([][Symbol.iterator]())),
        iterProtoFrozen: Object.isFrozen(
          Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()))
        ),
        genProtoFrozen: Object.isFrozen(
          Object.getPrototypeOf(Object.getPrototypeOf((function* () {})()))
        ),
        asyncGenProtoFrozen: Object.isFrozen(
          Object.getPrototypeOf(Object.getPrototypeOf((async function* () {})()))
        ),
        asyncIterProtoFrozen: Object.isFrozen(
          Object.getPrototypeOf(
            Object.getPrototypeOf(Object.getPrototypeOf((async function* () {})()))
          )
        ),
        allGlobalProtosFrozen: unfrozenGlobalProtos.length === 0,
        unfrozenGlobalProtos,
        rejectsObjPollute: throwsTypeError(() => { Object.prototype.p = 1; }),
        rejectsArrayMutate: throwsTypeError(() => { Array.prototype.push = 1; }),
        rejectsPromiseMutate: throwsTypeError(() => { Promise.prototype.then = 1; }),
        rejectsWeakMapMutate: throwsTypeError(() => { WeakMap.prototype.get = 1; }),
        rejectsWeakSetMutate: throwsTypeError(() => { WeakSet.prototype.add = 1; }),
        rejectsGlobalWrite: throwsTypeError(() => { globalThis.x = 1; }),
        rejectsConsoleMutate: throwsTypeError(() => { console.log = 1; }),
        instanceToStringWorks: obj.toString() === "instance-ok",
        instanceErrNameWorks: err.name === "CustomErr",
        subErrWorks: sub.name === "SubErr" && sub.message === "sub-boom",
      };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);
    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    for (const std::string_view key : {
             std::string_view{"globalFrozen"},
             std::string_view{"objectProtoFrozen"},
             std::string_view{"arrayProtoFrozen"},
             std::string_view{"promiseProtoFrozen"},
             std::string_view{"functionProtoFrozen"},
             std::string_view{"errorProtoFrozen"},
             std::string_view{"weakMapProtoFrozen"},
             std::string_view{"weakSetProtoFrozen"},
             std::string_view{"aggregateErrorProtoFrozen"},
             std::string_view{"internalErrorProtoFrozen"},
             std::string_view{"arrayIterProtoFrozen"},
             std::string_view{"iterProtoFrozen"},
             std::string_view{"genProtoFrozen"},
             std::string_view{"asyncGenProtoFrozen"},
             std::string_view{"asyncIterProtoFrozen"},
             std::string_view{"allGlobalProtosFrozen"},
             std::string_view{"rejectsObjPollute"},
             std::string_view{"rejectsArrayMutate"},
             std::string_view{"rejectsPromiseMutate"},
             std::string_view{"rejectsWeakMapMutate"},
             std::string_view{"rejectsWeakSetMutate"},
             std::string_view{"rejectsGlobalWrite"},
             std::string_view{"rejectsConsoleMutate"},
             std::string_view{"instanceToStringWorks"},
             std::string_view{"instanceErrNameWorks"},
             std::string_view{"subErrWorks"},
         }) {
      CAPTURE(key);
      CHECK(out.GetBool(key) == true);
    }
  }
}

TEST_CASE(
    "Codemode: 1-based line-preserving errors, clean stack traces, and Script "
    "Stop outcomes") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  SUBCASE("syntax error preserves exact 1-based line number") {
    const ToolOutcome r = RunCode(loop, pipeline,
                                  "const a = 1;\n"
                                  "const b = 2;\n"
                                  "const c = 3;\n"
                                  "const broken = ;\n");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(r.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(r.content.find("SyntaxError") != std::string::npos);
    CheckCleanScriptStackFrames(r.content, "codemode.js:4");
  }

  SUBCASE(
      "runtime error on line 1 reports exact script line with clean stack "
      "frames") {
    const ToolOutcome r =
        RunCode(loop, pipeline, "throw new Error('line1-boom');");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.content.find("line1-boom") != std::string::npos);
    CheckCleanScriptStackFrames(r.content, "codemode.js:1");
    CHECK(r.content.find("side effects are not undone") != std::string::npos);
  }

  SUBCASE(
      "async runtime error preserves script line numbers, clean stack frames, "
      "and partial output") {
    const ToolOutcome r = RunCode(loop, pipeline,
                                  "function helper() {\n"
                                  "  throw new Error('async-boom');\n"
                                  "}\n"
                                  "text('partial-before-throw');\n"
                                  "console.warn('warn-before-throw');\n"
                                  "await Promise.resolve();\n"
                                  "helper();\n");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.content.find("async-boom") != std::string::npos);
    CheckCleanScriptStackFrames(r.content, "codemode.js:2");
    CHECK(r.content.find("codemode.js:7") != std::string::npos);
    CHECK(r.content.find("partial-before-throw") != std::string::npos);
    CHECK(r.content.find("warn-before-throw") != std::string::npos);
  }

  SUBCASE(
      "prototype mutation error reports exact script line with clean stack "
      "frames") {
    const ToolOutcome r =
        RunCode(loop, pipeline,
                "const x = 1;\n"
                "Object.prototype.toString = () => 'hijack';\n");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.content.find("TypeError") != std::string::npos);
    CheckCleanScriptStackFrames(r.content, "codemode.js:2");
  }

  SUBCASE("unsettled promise fails immediately as stalled") {
    const ToolOutcome r =
        RunCode(loop, pipeline, "await new Promise(() => {});");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "stalled");
    }
  }

  SUBCASE("tight loop and microtask loop time out cleanly") {
    for (const std::string_view loop_code : {
             std::string_view{"while (true) {}"},
             std::string_view{"while (true) { await null; }"},
         }) {
      CAPTURE(loop_code);
      const ToolOutcome r = RunCodemode(
          loop, pipeline, MakeCodeArgs(loop_code, std::uint64_t{150}));
      CAPTURE(r.content);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == pike::ErrorCode::kTimeout);
      REQUIRE(r.structured_json.has_value());
      if (r.structured_json.has_value()) {
        const auto details = pike::test::ParseJson(*r.structured_json);
        CHECK(details.GetString("script_stop") == "timed_out");
      }
    }
  }
}

TEST_CASE(
    "Codemode: nested tool bridge, tools Proxy access, and observer "
    "isolation") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "calls active built-in tools read, write, edit, grep, find, ls and "
      "bypasses top-level observers") {
    pike::test::WriteFile(workspace.Path() + "/seed.txt",
                          "alpha line\nbeta target\ngamma line\n");

    std::vector<std::string> observed_exec;
    std::vector<std::string> observed_output;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .selection = ToolSelectionOptions{.cli_tools =
                                                  std::vector<std::string>{
                                                      "+grep", "+find", "+ls"}},
            .observer =
                [&](const ToolCallRequest& req,
                    ToolPipeline::ExecutionPhase phase) {
                  observed_exec.push_back(
                      req.name + ":" +
                      (phase == ToolPipeline::ExecutionPhase::kStarted
                           ? "start"
                           : "finish"));
                },
            .output_observer =
                [&](const pike::tools::ToolOutputChunk& chunk) {
                  observed_output.push_back(chunk.tool_name + ":" + chunk.text);
                },
        }};

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      const initial = await tools.read({ path: "seed.txt" });
      await tools.write({ path: "sub/created.txt", content: "hello world\nsecond line\n" });
      await tools.edit({
        path: "sub/created.txt",
        edits: [{ old_text: "hello world", new_text: "hello codemode" }],
      });
      const edited = await tools.read({ path: "sub/created.txt" });
      const grepped = await tools.grep({ pattern: "codemode" });
      const found = await tools.find({ pattern: "*.txt" });
      const listed = await tools.ls({ path: "sub" });
      const sh = await tools.bash({ command: "echo nested-stdout-secret" });
      return { initial, edited, grepped, found, listed, sh };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);

    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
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

    CHECK(pike::test::ReadFile(workspace.Path() + "/sub/created.txt") ==
          "hello codemode\nsecond line\n");

    // Top-level observers must only see `codemode`, never nested calls or
    // nested bash output chunks.
    CHECK(observed_exec ==
          std::vector<std::string>{"codemode:start", "codemode:finish"});
    CHECK(observed_output.empty());
  }

  SUBCASE(
      "mounts normalized jsName and raw bracket aliases on frozen Proxy with "
      "first-come collisions and ranked near-match TypeError") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    auto make_echo = [](std::string name, std::string tag) {
      pike::tools::DynamicTool tool;
      tool.schema = {.name = std::move(name),
                     .description = "echo tool",
                     .parameters_json = R"({"type":"object"})"};
      tool.read_only = true;
      tool.start = [tag = std::move(tag)](
                       const ToolCallRequest& req,
                       pike::tools::DynamicTool::CompletionCallback done)
          -> pike::AsyncOp {
        done(pike::tools::DynamicToolResult{.content =
                                                tag + ":" + req.arguments});
        return {};
      };
      return tool;
    };

    REQUIRE(
        pipeline.RegisterTool(make_echo("svc-alpha.get", "first")).has_value());
    REQUIRE(pipeline.RegisterTool(make_echo("svc_alpha-get", "second"))
                .has_value());
    REQUIRE(
        pipeline.RegisterTool(make_echo("9digits-tool", "num")).has_value());

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      const viaJs = await tools.svc_alpha_get({ k: 1 });
      const viaRaw1 = await tools["svc-alpha.get"]({ k: 2 });
      const viaRaw2 = await tools["svc_alpha-get"]({ k: 3 });
      const viaNumJs = await tools._9digits_tool({ k: 4 });
      const viaNumRaw = await tools["9digits-tool"]({ k: 5 });

      let mutateThrew = false;
      try {
        tools.injected = () => {};
      } catch (e) {
        mutateThrew = e instanceof TypeError;
      }

      let typoTypeError = false;
      let typoMessage = "";
      try {
        void tools.raed;
      } catch (e) {
        typoTypeError = e instanceof TypeError;
        typoMessage = String(e.message || e);
      }

      let mcpTypoMessage = "";
      try {
        void tools.svc_alpha_gte;
      } catch (e) {
        mcpTypoMessage = String(e.message || e);
      }

      return {
        viaJs,
        viaRaw1,
        viaRaw2,
        viaNumJs,
        viaNumRaw,
        mutateThrew,
        typoTypeError,
        typoMessage,
        mcpTypoMessage,
      };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);

    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    CHECK(out.GetString("viaJs").value_or("").starts_with("first:"));
    CHECK(out.GetString("viaRaw1").value_or("").starts_with("first:"));
    CHECK(out.GetString("viaRaw2").value_or("").starts_with("second:"));
    CHECK(out.GetString("viaNumJs").value_or("").starts_with("num:"));
    CHECK(out.GetString("viaNumRaw").value_or("").starts_with("num:"));
    CHECK(out.GetBool("mutateThrew") == true);
    CHECK(out.GetBool("typoTypeError") == true);
    CHECK(out.GetString("typoMessage").value_or("").find("read") !=
          std::string_view::npos);
    CHECK(out.GetString("mcpTypoMessage").value_or("").find("svc_alpha_get") !=
          std::string_view::npos);
  }
}

TEST_CASE(
    "Codemode: visibility checks allow direct/deferred and block "
    "model-only/hidden/excluded") {
  using namespace std::chrono_literals;
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "calls registered deferred MCP tools directly while blocking model-only, "
      "hidden, inactive, and excluded tools") {
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .selection =
                ToolSelectionOptions{
                    .cli_tools = std::vector<std::string>{"-edit"},
                    .exclude_tools = {"write", "mcp__blocked__*"},
                },
        }};

    // Register a custom kModelOnly dynamic tool and a kHidden dynamic tool.
    auto make_simple = [](std::string name, pike::tools::ToolExposure exp) {
      pike::tools::DynamicTool tool;
      tool.schema = {.name = std::move(name),
                     .description = "test dynamic tool",
                     .parameters_json = R"({"type":"object"})"};
      tool.exposure = exp;
      tool.read_only = true;
      tool.start = [](const ToolCallRequest&,
                      pike::tools::DynamicTool::CompletionCallback done)
          -> pike::AsyncOp {
        done(pike::tools::DynamicToolResult{.content = "ok"});
        return {};
      };
      return tool;
    };
    REQUIRE(pipeline
                .RegisterTool(make_simple(
                    "custom_model_only", pike::tools::ToolExposure::kModelOnly))
                .has_value());
    REQUIRE(pipeline
                .RegisterTool(make_simple("custom_hidden",
                                          pike::tools::ToolExposure::kHidden))
                .has_value());

    // Start two fake MCP servers: one deferred with `fail_tool` hidden, and one
    // deferred server excluded by `exclude_tools`.
    pike::tools::McpConfig mcp_cfg;
    {
      pike::tools::McpServerDefinition def;
      def.transport = pike::tools::McpTransport::kStdio;
      def.exposure = pike::tools::ToolExposure::kDeferred;
      def.tool_exposure.emplace_back("fail_tool",
                                     pike::tools::ToolExposure::kHidden);
      def.stdio = {.name = "def",
                   .argv = {pike::test::FakeMcpServerBin(), "normal"},
                   .initialize_timeout = 5000ms,
                   .request_timeout = 5000ms};
      mcp_cfg.servers.push_back(std::move(def));
    }
    {
      pike::tools::McpServerDefinition blocked;
      blocked.transport = pike::tools::McpTransport::kStdio;
      blocked.exposure = pike::tools::ToolExposure::kDeferred;
      blocked.stdio = {.name = "blocked",
                       .argv = {pike::test::FakeMcpServerBin(), "normal"},
                       .initialize_timeout = 5000ms,
                       .request_timeout = 5000ms};
      mcp_cfg.servers.push_back(std::move(blocked));
    }

    auto host = pike::test::StartMcpHostSync(loop, pipeline, mcp_cfg);
    REQUIRE(host.has_value());
    // Deferred tool is NOT in top-level ToolSchemas().
    CHECK_FALSE(FindSchema(pipeline, "mcp__def__echo").has_value());

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      function isBlocked(name) {
        try {
          void tools[name];
          return false;
        } catch (e) {
          return e instanceof TypeError;
        }
      }

      const deferredRes = await tools.mcp__def__echo({ text: "hello-deferred" });
      return {
        deferredRes,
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
    CAPTURE(r.content);
    REQUIRE(r.success);
    // Calling a deferred MCP tool inside codemode must not mutate top-level
    // ToolSchemas().
    CHECK_FALSE(FindSchema(pipeline, "mcp__def__echo").has_value());

    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    CHECK(out.GetString("deferredRes").value_or("").find("hello-deferred") !=
          std::string_view::npos);
    CHECK(out.GetBool("codemodeBlocked") == true);
    CHECK(out.GetBool("toolSearchBlocked") == true);
    CHECK(out.GetBool("customModelOnlyBlocked") == true);
    CHECK(out.GetBool("customHiddenBlocked") == true);
    CHECK(out.GetBool("mcpHiddenBlocked") == true);
    CHECK(out.GetBool("excludedBuiltinBlocked") == true);
    CHECK(out.GetBool("cliMinusBuiltinBlocked") == true);
    CHECK(out.GetBool("excludedDeferredBlocked") == true);
    CHECK(out.GetBool("inactiveBuiltinBlocked") == true);
    host->Stop();
  }

  SUBCASE(
      "rejects nested call if a tool becomes hidden or model-only mid-script") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    pike::tools::DynamicTool flip_hide;
    flip_hide.schema = {.name = "flip_hide",
                        .description = "hides target mid-script",
                        .parameters_json = R"({"type":"object"})"};
    flip_hide.read_only = false;
    flip_hide.start = [&pipeline](
                          const ToolCallRequest&,
                          pike::tools::DynamicTool::CompletionCallback done)
        -> pike::AsyncOp {
      (void)pipeline.UpdateToolExposure("ephemeral_tool",
                                        pike::tools::ToolExposure::kHidden);
      (void)pipeline.UpdateToolExposure("promoted_model_only",
                                        pike::tools::ToolExposure::kModelOnly);
      done(pike::tools::DynamicToolResult{.content = "flipped"});
      return {};
    };
    REQUIRE(pipeline.RegisterTool(std::move(flip_hide)).has_value());

    auto make_target = [](std::string name) {
      pike::tools::DynamicTool t;
      t.schema = {.name = std::move(name),
                  .description = "target",
                  .parameters_json = R"({"type":"object"})"};
      t.read_only = true;
      t.start = [](const ToolCallRequest&,
                   pike::tools::DynamicTool::CompletionCallback done)
          -> pike::AsyncOp {
        done(pike::tools::DynamicToolResult{.content = "ran"});
        return {};
      };
      return t;
    };
    REQUIRE(pipeline.RegisterTool(make_target("ephemeral_tool")).has_value());
    REQUIRE(
        pipeline.RegisterTool(make_target("promoted_model_only")).has_value());

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      const fnHidden = tools.ephemeral_tool;
      const fnModelOnly = tools.promoted_model_only;
      const before = await fnHidden({});
      await tools.flip_hide({});
      let hiddenErr = "";
      try {
        await fnHidden({});
      } catch (e) {
        hiddenErr = String(e.message || e);
      }
      let modelOnlyErr = "";
      try {
        await fnModelOnly({});
      } catch (e) {
        modelOnlyErr = String(e.message || e);
      }
      return { before, hiddenErr, modelOnlyErr };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);

    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    CHECK(out.GetString("before") == "ran");
    CHECK(out.GetString("hiddenErr").value_or("").find("hidden") !=
          std::string_view::npos);
    CHECK(out.GetString("modelOnlyErr").value_or("").find("model-only") !=
          std::string_view::npos);
  }
}

TEST_CASE("Codemode: bounded concurrency, write serialization, and call cap") {
  using namespace std::chrono_literals;
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "runs read_only nested calls concurrently up to configured cap and "
      "serializes non-read_only nested calls") {
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .codemode = {.max_concurrent_nested_calls = 3U},
                          }};

    std::size_t ro_in_flight = 0U;
    std::size_t ro_peak = 0U;
    pike::tools::DynamicTool slow_ro;
    slow_ro.schema = {.name = "slow_ro",
                      .description = "async read-only tool",
                      .parameters_json = R"({"type":"object"})"};
    slow_ro.read_only = true;
    slow_ro.start = [&loop, &ro_in_flight, &ro_peak](
                        const ToolCallRequest& req,
                        pike::tools::DynamicTool::CompletionCallback done)
        -> pike::AsyncOp {
      ++ro_in_flight;
      ro_peak = std::max(ro_peak, ro_in_flight);
      auto shared_done =
          std::make_shared<pike::tools::DynamicTool::CompletionCallback>(
              std::move(done));
      const std::string args = req.arguments;
      const pike::OpId timer_op =
          loop.ScheduleTimerAfter(25ms, [&ro_in_flight, shared_done, args]() {
            --ro_in_flight;
            if (*shared_done) {
              auto cb = std::move(*shared_done);
              cb(pike::tools::DynamicToolResult{.content = "ro:" + args});
            }
          });
      return pike::AsyncOp{
          .op = timer_op,
          .cancel =
              [&loop, &ro_in_flight, timer_op, shared_done]() {
                if (loop.CancelTimer(timer_op)) {
                  --ro_in_flight;
                }
                *shared_done = {};
              },
      };
    };
    REQUIRE(pipeline.RegisterTool(std::move(slow_ro)).has_value());

    std::size_t rw_in_flight = 0U;
    std::size_t rw_peak = 0U;
    std::vector<std::string> rw_log;
    pike::tools::DynamicTool slow_rw;
    slow_rw.schema = {.name = "slow_rw",
                      .description = "async mutating tool",
                      .parameters_json = R"({"type":"object"})"};
    slow_rw.read_only = false;
    slow_rw.start = [&loop, &rw_in_flight, &rw_peak, &rw_log](
                        const ToolCallRequest& req,
                        pike::tools::DynamicTool::CompletionCallback done)
        -> pike::AsyncOp {
      ++rw_in_flight;
      rw_peak = std::max(rw_peak, rw_in_flight);
      rw_log.push_back("start:" + req.arguments);
      auto shared_done =
          std::make_shared<pike::tools::DynamicTool::CompletionCallback>(
              std::move(done));
      const std::string args = req.arguments;
      const pike::OpId timer_op = loop.ScheduleTimerAfter(
          15ms, [&rw_in_flight, &rw_log, shared_done, args]() {
            rw_log.push_back("end:" + args);
            --rw_in_flight;
            if (*shared_done) {
              auto cb = std::move(*shared_done);
              cb(pike::tools::DynamicToolResult{.content = "rw:" + args});
            }
          });
      return pike::AsyncOp{
          .op = timer_op,
          .cancel =
              [&loop, &rw_in_flight, timer_op, shared_done]() {
                if (loop.CancelTimer(timer_op)) {
                  --rw_in_flight;
                }
                *shared_done = {};
              },
      };
    };
    REQUIRE(pipeline.RegisterTool(std::move(slow_rw)).has_value());

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      const roResults = await Promise.all([
        tools.slow_ro({ i: 1 }),
        tools.slow_ro({ i: 2 }),
        tools.slow_ro({ i: 3 }),
        tools.slow_ro({ i: 4 }),
        tools.slow_ro({ i: 5 }),
        tools.slow_ro({ i: 6 }),
        tools.slow_ro({ i: 7 }),
      ]);
      const rwResults = await Promise.all([
        tools.slow_rw({ i: 1 }),
        tools.slow_rw({ i: 2 }),
        tools.slow_rw({ i: 3 }),
      ]);
      // Chained file write -> edit -> read inside Promise.all stays safe via
      // host FIFO write serialization.
      await Promise.all([
        tools.write({ path: "seq.txt", content: "v1\n" }),
        tools.edit({ path: "seq.txt", edits: [{ old_text: "v1", new_text: "v2" }] }),
        tools.edit({ path: "seq.txt", edits: [{ old_text: "v2", new_text: "v3" }] }),
      ]);
      const finalFile = await tools.read({ path: "seq.txt" });
      return {
        roCount: roResults.length,
        rwCount: rwResults.length,
        finalFile,
      };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);

    CHECK(ro_peak == 3U);
    CHECK(rw_peak == 1U);
    CHECK(rw_log == std::vector<std::string>{
                        R"(start:{"i":1})",
                        R"(end:{"i":1})",
                        R"(start:{"i":2})",
                        R"(end:{"i":2})",
                        R"(start:{"i":3})",
                        R"(end:{"i":3})",
                    });

    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    CHECK(out.GetInt64("roCount") == 7);
    CHECK(out.GetInt64("rwCount") == 3);
    CHECK(out.GetString("finalFile").value_or("").find("v3") !=
          std::string_view::npos);
  }

  SUBCASE(
      "enforces max_tool_calls cap and terminates uncatchably with "
      "CallLimitExceeded") {
    pike::test::WriteFile(workspace.Path() + "/f.txt", "ok\n");
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .codemode = {.max_tool_calls = 4U},
                          }};

    const ToolOutcome at_cap = RunCode(loop, pipeline, R"(
      for (let i = 0; i < 4; ++i) {
        await tools.read({ path: "f.txt" });
      }
      return "exactly-4-ok";
    )");
    CAPTURE(at_cap.content);
    CHECK(at_cap.success);
    CHECK(at_cap.content.find("exactly-4-ok") != std::string::npos);

    const ToolOutcome over_cap = RunCode(loop, pipeline, R"(
      text("before-cap");
      for (let i = 0; i < 6; ++i) {
        try {
          await tools.read({ path: "f.txt" });
        } catch (_e) {
          text("caught-cap-bug");
        }
      }
      return "sneaked-past-cap";
    )");
    CAPTURE(over_cap.content);
    CHECK_FALSE(over_cap.success);
    CHECK(over_cap.content.find("before-cap") != std::string::npos);
    CHECK(over_cap.content.find("caught-cap-bug") == std::string::npos);
    CHECK(over_cap.content.find("sneaked-past-cap") == std::string::npos);
    REQUIRE(over_cap.structured_json.has_value());
    if (over_cap.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*over_cap.structured_json);
      CHECK(details.GetString("script_stop") == "call_limit_exceeded");
    }
  }
}

TEST_CASE(
    "Codemode: MCP structured output and nested bash programmatic contracts") {
  using namespace std::chrono_literals;
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "MCP tools declaring outputSchema resolve to parsed structuredContent "
      "even when isError is true; unstructured tools resolve to text or "
      "reject") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    pike::tools::McpConfig cfg;
    pike::tools::McpServerDefinition srv;
    srv.transport = pike::tools::McpTransport::kStdio;
    srv.exposure = pike::tools::ToolExposure::kDeferred;
    srv.stdio = {.name = "st",
                 .argv = {pike::test::FakeMcpServerBin(), "structured"},
                 .initialize_timeout = 5000ms,
                 .request_timeout = 5000ms};
    cfg.servers.push_back(std::move(srv));

    auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
    REQUIRE(host.has_value());

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      const okStruct = await tools.mcp__st__structured_ok({});
      const errStruct = await tools.mcp__st__structured_err({});
      const plainText = await tools.mcp__st__plain_echo({ hello: "world" });
      let plainFailIsError = false;
      let plainFailMsg = "";
      try {
        await tools.mcp__st__plain_fail({});
      } catch (e) {
        plainFailIsError = e instanceof Error;
        plainFailMsg = String(e.message || e);
      }
      return {
        okSum: okStruct.sum,
        okItemsLen: okStruct.items.length,
        errOk: errStruct.ok,
        errCode: errStruct.code,
        plainIsString: typeof plainText === "string",
        plainHasWorld: String(plainText).includes("world"),
        plainFailIsError,
        plainFailMsg,
      };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);

    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    CHECK(out.GetInt64("okSum") == 7);
    CHECK(out.GetInt64("okItemsLen") == 2);
    CHECK(out.GetBool("errOk") == false);
    CHECK(out.GetInt64("errCode") == 422);
    CHECK(out.GetBool("plainIsString") == true);
    CHECK(out.GetBool("plainHasWorld") == true);
    CHECK(out.GetBool("plainFailIsError") == true);
    CHECK(out.GetString("plainFailMsg").value_or("").find("plain-boom") !=
          std::string_view::npos);

    // Top-level unstructured MCP calls must still populate `structured_json`
    // (`details_json`) from the `_meta`-stripped MCP result while nested
    // codemode calls gate JSON parsing strictly on `output_schema_json`.
    const std::vector<ToolCallRequest> top_calls{
        ToolCallRequest{.id = "mcp_top_plain",
                        .name = "mcp__st__plain_echo",
                        .arguments = R"({"hello":"top"})"},
    };
    const auto top_outcomes = ExecuteBatchSync(loop, pipeline, top_calls);
    REQUIRE(top_outcomes.size() == 1U);
    CHECK(top_outcomes[0].success);
    REQUIRE(top_outcomes[0].structured_json.has_value());
    if (top_outcomes[0].structured_json.has_value()) {
      CHECK(top_outcomes[0].structured_json->find("top") != std::string::npos);
    }
    host->Stop();
  }

  SUBCASE(
      "nested bash resolves on zero/non-zero Exited and OrphanedPipe, rejects "
      "on TimedOut and disabled backgrounding, and uses 1 MiB output budget") {
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .bash =
                                  {
                                      .background_tasks_enabled = true,
                                      .termination_grace = 150ms,
                                      .orphan_pipe_drain = 80ms,
                                      .background_launch_window = 50ms,
                                  },
                              .artifacts_dir = workspace.Path() + "/artifacts",
                          }};

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      const okRes = await tools.bash({ command: "printf 'hello\\n'" });
      const emptyRes = await tools.bash({ command: "true" });
      const nonZeroRes = await tools.bash({ command: "printf 'bad\\n'; exit 7" });
      const orphanRes = await tools.bash({
        command: "(sleep 10 &) ; printf 'orphan-ok\\n'; exit 3",
      });

      let bgRejected = false;
      try {
        await tools.bash({ command: "echo hi", background: true });
      } catch (e) {
        bgRejected = e instanceof Error;
      }

      let timeoutRejected = false;
      let timeoutMsg = "";
      try {
        await tools.bash({ command: "sleep 10", timeout: 0.1 });
      } catch (e) {
        timeoutRejected = e instanceof Error;
        timeoutMsg = String(e.message || e);
      }

      // ~120 KiB exceeds top-level 50 KiB Read Budget but stays well inside
      // nested bash's 1 MiB script-visible budget -> must NOT truncate.
      const medRes = await tools.bash({
        command: "head -c 120000 /dev/zero | tr '\\0' 'A'",
      });

      // ~1.2 MiB exceeds 1 MiB script-visible budget -> must truncate & spill.
      const bigRes = await tools.bash({
        command: "head -c 1250000 /dev/zero | tr '\\0' 'B'",
      });
      const spillSnippet = bigRes.spill_path
        ? await tools.read({ path: bigRes.spill_path, limit: 2 })
        : "";

      return {
        okOutput: okRes.output,
        okExit: okRes.exit_code,
        okStop: okRes.execution_stop,
        okTrunc: okRes.truncated,
        okHasSpill: "spill_path" in okRes,
        okWallType: typeof okRes.wall_time_ms,
        emptyOutput: emptyRes.output,
        nonZeroOutput: nonZeroRes.output,
        nonZeroExit: nonZeroRes.exit_code,
        nonZeroStop: nonZeroRes.execution_stop,
        orphanOutput: orphanRes.output,
        orphanExit: orphanRes.exit_code,
        orphanStop: orphanRes.execution_stop,
        bgRejected,
        timeoutRejected,
        timeoutMsg,
        medLen: medRes.output.length,
        medTrunc: medRes.truncated,
        bigTrunc: bigRes.truncated,
        bigHasSpill: typeof bigRes.spill_path === "string" && bigRes.spill_path.length > 0,
        spillReadable: spillSnippet.includes("BBBB"),
      };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());

    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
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
    CHECK(out.GetBool("bgRejected") == true);
    CHECK(out.GetBool("timeoutRejected") == true);
    CHECK(out.GetString("timeoutMsg").value_or("").find("timed out") !=
          std::string_view::npos);
    CHECK(out.GetInt64("medLen") == 120000);
    CHECK(out.GetBool("medTrunc") == false);
    CHECK(out.GetBool("bigTrunc") == true);
    CHECK(out.GetBool("bigHasSpill") == true);
    CHECK(out.GetBool("spillReadable") == true);
  }
}

TEST_CASE(
    "Codemode: cascading cancellation aborts in-flight nested calls and "
    "reaps child processes") {
  using namespace std::chrono_literals;
  pike::EventLoop loop;
  TempDir workspace;

  auto wait_pid_dead = [](pid_t pid) -> bool {
    if (pid <= 0) {
      return true;
    }
    return ::kill(pid, 0) == -1 && errno == ESRCH;
  };

  auto parse_pid_file = [](const std::string& path) -> pid_t {
    const auto text = pike::ReadFileToString(path);
    if (!text.has_value() || text->empty()) {
      return 0;
    }
    char* end = nullptr;
    const long val = std::strtol(text->c_str(), &end, 10);
    return (end != text->c_str() && val > 0) ? static_cast<pid_t>(val) : 0;
  };

  SUBCASE(
      "early return, exit(), and uncaught error immediately cancel unawaited "
      "in-flight nested calls") {
    for (const std::string_view mode : {
             std::string_view{"return"},
             std::string_view{"exit"},
             std::string_view{"throw"},
         }) {
      CAPTURE(mode);
      ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

      bool hang_started = false;
      bool hang_cancelled = false;
      pike::tools::DynamicTool hang_ro;
      hang_ro.schema = {.name = "hang_ro",
                        .description = "never finishes until cancelled",
                        .parameters_json = R"({"type":"object"})"};
      hang_ro.read_only = true;
      hang_ro.start = [&loop, &hang_started, &hang_cancelled](
                          const ToolCallRequest&,
                          pike::tools::DynamicTool::CompletionCallback done)
          -> pike::AsyncOp {
        hang_started = true;
        auto shared_done =
            std::make_shared<pike::tools::DynamicTool::CompletionCallback>(
                std::move(done));
        const pike::OpId timer_op =
            loop.ScheduleTimerAfter(30s, [shared_done]() {
              if (*shared_done) {
                auto cb = std::move(*shared_done);
                cb(pike::tools::DynamicToolResult{.content = "late"});
              }
            });
        return pike::AsyncOp{
            .op = timer_op,
            .cancel =
                [&loop, &hang_cancelled, timer_op, shared_done]() {
                  hang_cancelled = true;
                  (void)loop.CancelTimer(timer_op);
                  *shared_done = {};
                },
        };
      };
      REQUIRE(pipeline.RegisterTool(std::move(hang_ro)).has_value());

      pike::tools::DynamicTool fast_ro;
      fast_ro.schema = {.name = "fast_ro",
                        .description = "resolves after 20ms",
                        .parameters_json = R"({"type":"object"})"};
      fast_ro.read_only = true;
      fast_ro.start = [&loop](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
          -> pike::AsyncOp {
        auto shared_done =
            std::make_shared<pike::tools::DynamicTool::CompletionCallback>(
                std::move(done));
        const pike::OpId timer_op =
            loop.ScheduleTimerAfter(20ms, [shared_done]() {
              if (*shared_done) {
                auto cb = std::move(*shared_done);
                cb(pike::tools::DynamicToolResult{.content = "fast-ok"});
              }
            });
        return pike::AsyncOp{
            .op = timer_op,
            .cancel =
                [&loop, timer_op, shared_done]() {
                  (void)loop.CancelTimer(timer_op);
                  *shared_done = {};
                },
        };
      };
      REQUIRE(pipeline.RegisterTool(std::move(fast_ro)).has_value());

      std::string script =
          "void tools.hang_ro({});\n"
          "await tools.fast_ro({});\n";
      if (mode == "return") {
        script += "return 'ended-early';\n";
      } else if (mode == "exit") {
        script += "text('exited-early');\nexit();\n";
      } else {
        script += "throw new Error('early-throw');\n";
      }

      const ToolOutcome r = RunCode(loop, pipeline, script);
      CAPTURE(r.content);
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
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .bash = {.termination_grace = 150ms,
                                       .interrupt_settle_wait = 300ms},
                          }};
    const std::string pid_file = workspace.Path() + "/timeout_child.pid";
    const std::string code = "await tools.bash({ command: \"echo $$ > '" +
                             pid_file + "'; exec sleep 30\" });";
    const ToolOutcome r =
        RunCodemode(loop, pipeline, MakeCodeArgs(code, std::uint64_t{250}));
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == pike::ErrorCode::kTimeout);
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "timed_out");
    }
    const pid_t child_pid = parse_pid_file(pid_file);
    REQUIRE(child_pid > 0);
    CHECK(wait_pid_dead(child_pid));
  }

  SUBCASE(
      "outer CancelToken immediately cancels in-flight nested bash subprocess "
      "and settles as Aborted") {
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .bash = {.termination_grace = 150ms,
                                       .interrupt_settle_wait = 300ms},
                          }};
    const std::string pid_file = workspace.Path() + "/cancel_child.pid";
    const std::string code = "await tools.bash({ command: \"echo $$ > '" +
                             pid_file + "'; exec sleep 30\" });";
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "cm_cancel",
                        .name = "codemode",
                        .arguments = MakeCodeArgs(code)},
    };

    pike::CancelSource cancel_source;
    std::optional<std::vector<ToolOutcome>> outcomes;
    pike::AsyncOp batch_op = pike::StartTask(
        loop, pipeline.ExecuteBatch(calls, {}, cancel_source.Token()),
        [&outcomes](std::vector<ToolOutcome> res) {
          outcomes.emplace(std::move(res));
        });

    // Wait via EventLoop timers until the nested bash child has actually
    // started and written its PID file, then cancel the outer token.
    pid_t child_pid = 0;
    const auto poll_deadline = pike::EventLoop::Now() + 5s;
    std::function<void()> poll_pid;
    poll_pid = [&]() {
      child_pid = parse_pid_file(pid_file);
      if (child_pid > 0 || pike::EventLoop::Now() >= poll_deadline ||
          outcomes.has_value()) {
        cancel_source.Cancel();
        return;
      }
      (void)loop.ScheduleTimerAfter(10ms, poll_pid);
    };
    (void)loop.ScheduleTimerAfter(10ms, poll_pid);

    REQUIRE(
        loop.RunUntil(batch_op.op, pike::EventLoop::Now() + 10s).has_value());
    REQUIRE(outcomes.has_value());
    REQUIRE(outcomes->size() == 1U);
    const ToolOutcome& r = outcomes->front();
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == pike::ErrorCode::kCancelled);
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "aborted");
    }
    REQUIRE(child_pid > 0);
    CHECK(wait_pid_dead(child_pid));
  }

  SUBCASE(
      "early return with unawaited nested bash subprocess kills child before "
      "returning") {
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .bash = {.termination_grace = 150ms,
                                       .interrupt_settle_wait = 300ms},
                          }};
    pike::tools::DynamicTool pid_ready_signal;
    pid_ready_signal.schema = {.name = "pid_ready",
                               .description = "Signals when child PID exists.",
                               .parameters_json = R"({"type":"object"})"};
    pid_ready_signal.exposure = pike::tools::ToolExposure::kHidden;
    pid_ready_signal.read_only = true;
    pid_ready_signal.start =
        [](const ToolCallRequest&,
           pike::tools::DynamicTool::CompletionCallback done) -> pike::AsyncOp {
      done(pike::tools::DynamicToolResult{.content = "ready"});
      return {};
    };
    REQUIRE(pipeline.RegisterTool(std::move(pid_ready_signal)).has_value());

    const std::string pid_file = workspace.Path() + "/early_return_child.pid";
    const std::string code = "void tools.bash({ command: \"echo $$ > '" +
                             pid_file +
                             "'; exec sleep 30\" });\n"
                             "while (true) {\n"
                             "  const hits = await searchTools('pid_ready');\n"
                             "  if (hits.some(h => h.name === 'pid_ready')) {\n"
                             "    break;\n"
                             "  }\n"
                             "}\n"
                             "return 'returned-while-bash-running';\n";

    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "cm_early_return",
                        .name = "codemode",
                        .arguments = MakeCodeArgs(code)},
    };
    std::optional<std::vector<ToolOutcome>> outcomes;
    pike::AsyncOp batch_op =
        pike::StartTask(loop, pipeline.ExecuteBatch(calls),
                        [&outcomes](std::vector<ToolOutcome> res) {
                          outcomes.emplace(std::move(res));
                        });

    pid_t child_pid = 0;
    const auto poll_deadline = pike::EventLoop::Now() + 5s;
    std::function<void()> poll_pid;
    poll_pid = [&]() {
      child_pid = parse_pid_file(pid_file);
      if (child_pid > 0 || pike::EventLoop::Now() >= poll_deadline ||
          outcomes.has_value()) {
        (void)pipeline.UpdateToolExposure("pid_ready",
                                          pike::tools::ToolExposure::kDeferred);
        return;
      }
      (void)loop.ScheduleTimerAfter(5ms, poll_pid);
    };
    (void)loop.ScheduleTimerAfter(5ms, poll_pid);

    REQUIRE(
        loop.RunUntil(batch_op.op, pike::EventLoop::Now() + 10s).has_value());
    REQUIRE(outcomes.has_value());
    REQUIRE(outcomes->size() == 1U);
    const ToolOutcome& r = outcomes->front();
    CAPTURE(r.content);
    CHECK(r.success);
    CHECK(r.content.find("returned-while-bash-running") != std::string::npos);
    REQUIRE(child_pid > 0);
    CHECK(wait_pid_dead(child_pid));
  }
}

TEST_CASE("Codemode: memory limit, stack overflow, and output caps") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "memory limit classifies single and gradual exhaustion as MemoryLimit "
      "and preserves partial output") {
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .codemode = {.memory_limit_bytes =
                             std::uint64_t{4} * 1024U * 1024U},
        }};

    for (const std::string_view oom_code : {
             // Single huge allocation exceeding memory_limit_bytes.
             std::string_view{
                 "text('before-big-oom');\n"
                 "try {\n"
                 "  const buf = new Uint8Array(16 * 1024 * 1024);\n"
                 "  return buf.length;\n"
                 "} catch (e) {\n"
                 "  text('caught-oom-bug:' + e);\n"
                 "}\n"},
             // Gradual heap exhaustion filling memory right up to the limit.
             std::string_view{"text('before-gradual-oom');\n"
                              "const chunks = [];\n"
                              "try {\n"
                              "  while (true) {\n"
                              "    chunks.push('x'.repeat(4096));\n"
                              "  }\n"
                              "} catch (e) {\n"
                              "  text('caught-oom-bug:' + e);\n"
                              "}\n"},
         }) {
      CAPTURE(oom_code);
      const ToolOutcome r = RunCode(loop, pipeline, oom_code);
      CAPTURE(r.content);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == pike::ErrorCode::kToolExecutionFailed);
      CHECK(r.error_presentation ==
            pike::tools::ToolErrorPresentation::kToolRenderedBody);
      CHECK(r.content.find("before-") != std::string::npos);
      CHECK(r.content.find("caught-oom-bug") == std::string::npos);
      REQUIRE(r.structured_json.has_value());
      if (r.structured_json.has_value()) {
        const auto details = pike::test::ParseJson(*r.structured_json);
        CHECK(details.GetString("script_stop") == "memory_limit");
      }
    }
  }

  SUBCASE(
      "deep recursion terminates cleanly with a stack overflow RangeError") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    const ToolOutcome caught = RunCode(loop, pipeline, R"(
      function recurse(n) { return recurse(n + 1) + 1; }
      try {
        recurse(0);
        return "unexpected";
      } catch (err) {
        return err.name + ":" + (err.message.toLowerCase().includes("stack") ? "stack" : err.message);
      }
    )");
    CAPTURE(caught.content);
    CHECK(caught.success);
    CHECK(caught.content.find("RangeError:stack") != std::string::npos);

    const ToolOutcome uncaught = RunCode(loop, pipeline, R"(
      function boom(n) { return boom(n + 1) + 1; }
      return boom(0);
    )");
    CAPTURE(uncaught.content);
    CHECK_FALSE(uncaught.success);
    CHECK(uncaught.content.find("RangeError") != std::string::npos);
    REQUIRE(uncaught.structured_json.has_value());
    if (uncaught.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*uncaught.structured_json);
      CHECK(details.GetString("script_stop") == "script_error");
    }
  }

  SUBCASE("worker output caps enforce max chars and max items with notice") {
    {
      ToolPipeline pipeline{loop,
                            {
                                .workspace_root = workspace.Path(),
                                .codemode = {.worker_max_output_chars = 256U},
                            }};
      const ToolOutcome r = RunCode(loop, pipeline, R"(
        text("A".repeat(150));
        text("B".repeat(200));
        text("C".repeat(50));
      )");
      CAPTURE(r.content);
      CHECK(r.success);
      CHECK(r.content.find("AAAA") != std::string::npos);
      CHECK(r.content.find("CCCC") == std::string::npos);
      CHECK(r.content.find("worker output cap") != std::string::npos);
      REQUIRE(r.structured_json.has_value());
      if (r.structured_json.has_value()) {
        const auto details = pike::test::ParseJson(*r.structured_json);
        CHECK(details.GetBool("worker_output_truncated") == true);
      }
    }

    {
      ToolPipeline pipeline{loop,
                            {
                                .workspace_root = workspace.Path(),
                                .codemode = {.worker_max_output_items = 5U},
                            }};
      const ToolOutcome r = RunCode(loop, pipeline, R"(
        for (let i = 1; i <= 12; ++i) {
          text("item-" + i);
        }
      )");
      CAPTURE(r.content);
      CHECK(r.success);
      CHECK(r.content.find("item-1") != std::string::npos);
      CHECK(r.content.find("item-5") != std::string::npos);
      CHECK(r.content.find("item-6") == std::string::npos);
      CHECK(r.content.find("worker output cap") != std::string::npos);
      REQUIRE(r.structured_json.has_value());
      if (r.structured_json.has_value()) {
        const auto details = pike::test::ParseJson(*r.structured_json);
        CHECK(details.GetBool("worker_output_truncated") == true);
      }
    }
  }
}

TEST_CASE(
    "Codemode: catastrophic RegExp timeout, partial output streaming, "
    "WorkerFailed, clamping, and executed-call summaries") {
  using namespace std::chrono_literals;
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "catastrophic RegExp backtracking terminates at deadline without "
      "stalling EventLoop and keeps partial output") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    int reactor_ticks = 0;
    bool script_done = false;
    std::function<void()> tick;
    tick = [&]() {
      if (script_done) {
        return;
      }
      ++reactor_ticks;
      (void)loop.ScheduleTimerAfter(15ms, tick);
    };
    (void)loop.ScheduleTimerAfter(15ms, tick);

    std::string args = MakeCodeArgs(
        "text('before-catastrophic-regex');\n"
        "console.log('regex-started');\n"
        "return /^(a+)+$/.test('a'.repeat(32) + '!');\n",
        std::uint64_t{180});
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{
            .id = "cm_regex", .name = "codemode", .arguments = std::move(args)},
    };
    std::optional<std::vector<ToolOutcome>> outcomes;
    const auto t0 = pike::EventLoop::Now();
    pike::AsyncOp batch_op = pike::StartTask(
        loop, pipeline.ExecuteBatch(calls),
        [&outcomes, &script_done](std::vector<ToolOutcome> res) {
          script_done = true;
          outcomes.emplace(std::move(res));
        });
    REQUIRE(
        loop.RunUntil(batch_op.op, pike::EventLoop::Now() + 5s).has_value());
    const auto elapsed = pike::EventLoop::Now() - t0;
    CHECK(elapsed < 3s);
    CHECK(reactor_ticks >= 3);
    REQUIRE(outcomes.has_value());
    REQUIRE(outcomes->size() == 1U);
    const ToolOutcome& r = outcomes->front();
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == pike::ErrorCode::kTimeout);
    CHECK(r.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(r.content.find("before-catastrophic-regex") != std::string::npos);
    CHECK(r.content.find("regex-started") != std::string::npos);
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "timed_out");
    }
  }

  SUBCASE(
      "non-success outcomes retain partial output and executed nested-call "
      "summary stating side effects are not undone") {
    struct Case {
      std::string_view label;
      std::string_view tail_code;
      std::string_view expected_stop;
      pike::ErrorCode expected_err;
      std::optional<std::uint64_t> timeout_ms{};
    };
    const std::vector<Case> cases{
        {.label = "script_error",
         .tail_code = "throw new Error('boom-after-write');\n",
         .expected_stop = "script_error",
         .expected_err = pike::ErrorCode::kToolExecutionFailed},
        {.label = "stalled",
         .tail_code = "await new Promise(() => {});\n",
         .expected_stop = "stalled",
         .expected_err = pike::ErrorCode::kToolExecutionFailed},
        {.label = "memory_limit",
         .tail_code = "const b = new Uint8Array(16 * 1024 * 1024);\n",
         .expected_stop = "memory_limit",
         .expected_err = pike::ErrorCode::kToolExecutionFailed},
        {.label = "call_limit",
         .tail_code = "await tools.read({ path: 'side.txt' });\n"
                      "await tools.read({ path: 'side.txt' });\n",
         .expected_stop = "call_limit_exceeded",
         .expected_err = pike::ErrorCode::kToolExecutionFailed},
        {.label = "timed_out",
         .tail_code = "await tools.bash({ command: 'sleep 30' });\n",
         .expected_stop = "timed_out",
         .expected_err = pike::ErrorCode::kTimeout,
         .timeout_ms = std::uint64_t{200}},
    };

    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash = {.termination_grace = 100ms,
                     .interrupt_settle_wait = 250ms},
            .codemode =
                {
                    .max_tool_calls = 2U,
                    .memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U,
                },
        }};

    for (const Case& c : cases) {
      CAPTURE(c.label);
      const std::string code =
          "await tools.write({ path: 'side.txt', content: 'persisted-" +
          std::string{c.label} +
          "' });\n"
          "text('partial-text-" +
          std::string{c.label} +
          "');\n"
          "console.warn('partial-warn-" +
          std::string{c.label} + "');\n" + std::string{c.tail_code};
      const ToolOutcome r =
          RunCodemode(loop, pipeline, MakeCodeArgs(code, c.timeout_ms));
      CAPTURE(r.content);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == c.expected_err);
      CHECK(r.error_presentation ==
            pike::tools::ToolErrorPresentation::kToolRenderedBody);
      CHECK(r.content.find("partial-text-" + std::string{c.label}) !=
            std::string::npos);
      CHECK(r.content.find("partial-warn-" + std::string{c.label}) !=
            std::string::npos);
      CHECK(r.content.find("side effects are not undone") != std::string::npos);
      CHECK(r.content.find("write") != std::string::npos);

      const auto persisted =
          pike::ReadFileToString(workspace.Path() + "/side.txt");
      REQUIRE(persisted.has_value());
      CHECK(*persisted == "persisted-" + std::string{c.label});

      REQUIRE(r.structured_json.has_value());
      if (r.structured_json.has_value()) {
        const auto details = pike::test::ParseJson(*r.structured_json);
        CHECK(details.GetString("script_stop") == c.expected_stop);
        CHECK(details.GetUint64("nested_calls_total").value_or(0U) >= 1U);
        CHECK(details.GetUint64("nested_calls_ok").value_or(0U) >= 1U);
        if (c.expected_stop == "timed_out") {
          CHECK(details.GetUint64("nested_calls_cancelled").value_or(0U) >= 1U);
        }
      }
    }
  }

  SUBCASE(
      "Aborted preserves incrementally streamed partial output and executed "
      "nested-call summary") {
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .bash = {.termination_grace = 100ms,
                                       .interrupt_settle_wait = 250ms},
                          }};
    const std::string pid_file = workspace.Path() + "/abort_partial.pid";
    const std::string code =
        "await tools.write({ path: 'aborted_side.txt', content: 'kept' });\n"
        "text('partial-before-abort');\n"
        "console.log('log-before-abort');\n"
        "await tools.bash({ command: \"echo $$ > '" +
        pid_file + "'; exec sleep 30\" });\n";
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "cm_abort_partial",
                        .name = "codemode",
                        .arguments = MakeCodeArgs(code)},
    };
    pike::CancelSource cancel_source;
    std::optional<std::vector<ToolOutcome>> outcomes;
    pike::AsyncOp batch_op = pike::StartTask(
        loop, pipeline.ExecuteBatch(calls, {}, cancel_source.Token()),
        [&outcomes](std::vector<ToolOutcome> res) {
          outcomes.emplace(std::move(res));
        });

    const auto poll_deadline = pike::EventLoop::Now() + 5s;
    std::function<void()> poll_pid;
    poll_pid = [&]() {
      const auto txt = pike::ReadFileToString(pid_file);
      if ((txt.has_value() && !txt->empty()) ||
          pike::EventLoop::Now() >= poll_deadline || outcomes.has_value()) {
        cancel_source.Cancel();
        return;
      }
      (void)loop.ScheduleTimerAfter(10ms, poll_pid);
    };
    (void)loop.ScheduleTimerAfter(10ms, poll_pid);

    REQUIRE(
        loop.RunUntil(batch_op.op, pike::EventLoop::Now() + 10s).has_value());
    REQUIRE(outcomes.has_value());
    const ToolOutcome& r = outcomes->front();
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == pike::ErrorCode::kCancelled);
    CHECK(r.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(r.content.find("partial-before-abort") != std::string::npos);
    CHECK(r.content.find("log-before-abort") != std::string::npos);
    CHECK(r.content.find("side effects are not undone") != std::string::npos);
    CHECK(r.content.find("write") != std::string::npos);
    CHECK(r.content.find("bash") != std::string::npos);
    const auto persisted =
        pike::ReadFileToString(workspace.Path() + "/aborted_side.txt");
    REQUIRE(persisted.has_value());
    CHECK(*persisted == "kept");
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "aborted");
      CHECK(details.GetUint64("nested_calls_total") == 2U);
      CHECK(details.GetUint64("nested_calls_ok") == 1U);
      CHECK(details.GetUint64("nested_calls_cancelled") == 1U);
    }
  }

  SUBCASE("timeout_ms default and clamping are enforced and disclosed") {
    ToolPipeline pipeline{loop,
                          {
                              .workspace_root = workspace.Path(),
                              .codemode =
                                  {
                                      .default_timeout_ms = 140U,
                                      .max_timeout_ms = 180U,
                                  },
                          }};

    // Omitting timeout_ms uses default_timeout_ms.
    const ToolOutcome def_r = RunCode(loop, pipeline, "while (true) {}");
    CAPTURE(def_r.content);
    CHECK_FALSE(def_r.success);
    CHECK(def_r.error.code == pike::ErrorCode::kTimeout);
    REQUIRE(def_r.structured_json.has_value());
    if (def_r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*def_r.structured_json);
      CHECK(details.GetString("script_stop") == "timed_out");
      CHECK(details.GetUint64("effective_timeout_ms") == 140U);
      CHECK(details.GetBool("timeout_clamped") == false);
    }

    // Requesting timeout_ms > max_timeout_ms clamps and discloses.
    const ToolOutcome clamp_r = RunCodemode(
        loop, pipeline,
        MakeCodeArgs("return 'fast-clamped';", std::uint64_t{999'999U}));
    CAPTURE(clamp_r.content);
    CHECK(clamp_r.success);
    CHECK(clamp_r.content.find("fast-clamped") != std::string::npos);
    CHECK(clamp_r.content.find("timeout clamped") != std::string::npos);
    REQUIRE(clamp_r.structured_json.has_value());
    if (clamp_r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*clamp_r.structured_json);
      CHECK(details.GetBool("timeout_clamped") == true);
      CHECK(details.GetUint64("effective_timeout_ms") == 180U);
      CHECK(details.GetUint64("requested_timeout_ms") == 999'999U);
    }
  }

  SUBCASE(
      "WorkerFailed classifies SIGKILL of live worker while preserving partial "
      "output and cancelling in-flight nested calls") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    auto find_codemode_worker_pid = []() -> pid_t {
      const std::string children_path = "/proc/" + std::to_string(::getpid()) +
                                        "/task/" + std::to_string(::gettid()) +
                                        "/children";
      const auto children = pike::ReadFileToString(children_path);
      if (!children.has_value()) {
        return -1;
      }
      const std::string_view text = *children;
      std::size_t pos = 0U;
      while (pos < text.size()) {
        while (pos < text.size() &&
               (text[pos] == ' ' || text[pos] == '\n' || text[pos] == '\t')) {
          ++pos;
        }
        const std::size_t start = pos;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
          ++pos;
        }
        if (pos == start) {
          break;
        }
        pid_t child_pid = -1;
        const auto [ptr, ec] =
            std::from_chars(text.data() + start, text.data() + pos, child_pid);
        if (ec != std::errc{} || ptr != text.data() + pos || child_pid <= 1) {
          continue;
        }
        const auto cmdline = pike::ReadFileToString(
            "/proc/" + std::to_string(child_pid) + "/cmdline");
        if (cmdline.has_value() &&
            cmdline->find("--internal-codemode-worker") != std::string::npos) {
          return child_pid;
        }
      }
      return -1;
    };

    bool nested_cancelled = false;
    pid_t killed_worker_pid = -1;
    pike::tools::DynamicTool gate_tool;
    gate_tool.schema = {.name = "wait_for_worker_kill",
                        .description = "Holds until the worker is killed.",
                        .parameters_json = R"({"type":"object"})"};
    gate_tool.read_only = true;
    gate_tool.start =
        [&](const ToolCallRequest&,
            pike::tools::DynamicTool::CompletionCallback) -> pike::AsyncOp {
      const pike::OpId op = loop.CreateOp();
      (void)loop.ScheduleTimer(
          pike::EventLoop::Now() + std::chrono::milliseconds{1}, [&]() {
            killed_worker_pid = find_codemode_worker_pid();
            if (killed_worker_pid > 1) {
              (void)::kill(killed_worker_pid, SIGKILL);
            }
          });
      return pike::AsyncOp{
          .op = op,
          .cancel =
              [&loop, op, &nested_cancelled]() {
                nested_cancelled = true;
                loop.Complete(op);
              },
      };
    };
    REQUIRE(pipeline.RegisterTool(std::move(gate_tool)).has_value());

    const ToolOutcome r = RunCode(loop, pipeline, R"JS(
      text("partial-before-sigkill");
      console.warn("log-before-sigkill");
      await tools.wait_for_worker_kill({});
      return "unreachable";
    )JS");
    CAPTURE(r.content);
    CHECK(killed_worker_pid > 1);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(r.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(r.content.find("[codemode worker_failed after ") !=
          std::string::npos);
    CHECK(r.content.find("partial-before-sigkill") != std::string::npos);
    CHECK(r.content.find("log-before-sigkill") != std::string::npos);
    CHECK(r.content.find("side effects are not undone") != std::string::npos);
    CHECK(nested_cancelled);
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "worker_failed");
      CHECK(details.GetUint64("nested_calls_cancelled") == 1U);
    }
  }
}

TEST_CASE(
    "Codemode: Read Budget output shaping, max_output_tokens override, and "
    "session-scoped Output Spill with read continuation") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "exceeding default 2000-line Read Budget keeps head+tail, spills to "
      "session artifacts dir, and is inspectable via read(path, offset, "
      "limit)") {
    const std::string artifacts_dir = workspace.Path() + "/artifacts";
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .artifacts_dir = artifacts_dir,
            .bash_session_env = {.session_id = "sess-spill-42"},
        }};

    const ToolOutcome r = RunCode(loop, pipeline,
                                  R"(
          const lines = [];
          for (let i = 1; i <= 2500; ++i) {
            lines.push("LINE-" + String(i).padStart(4, "0"));
          }
          return lines.join("\n");
        )",
                                  "cm_spill_lines");
    CAPTURE(r.content);
    CHECK(r.success);
    CHECK(r.content.find("LINE-0001") != std::string::npos);
    CHECK(r.content.find("LINE-2500") != std::string::npos);
    CHECK(r.content.find("LINE-0500") == std::string::npos);
    CHECK(r.content.find("omitted") != std::string::npos);
    CHECK(r.content.find("read(path=") != std::string::npos);
    REQUIRE(r.spilled_output_path.has_value());
    CHECK(r.spilled_output_path->find("sess-spill-42") != std::string::npos);
    CHECK(r.spilled_output_path->find("cm_spill_lines.log") !=
          std::string::npos);
    CHECK(r.raw_byte_size > 20'000U);

    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      CHECK(r.structured_json->find("LINE-0001") == std::string::npos);
      CHECK(r.structured_json->find("LINE-2500") == std::string::npos);
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "completed");
      REQUIRE(details.Contains("truncated"));
      CHECK(details.GetBool("truncated") == true);
      REQUIRE(details.Contains("spill_path"));
      CHECK(details.GetString("spill_path") == *r.spilled_output_path);
      REQUIRE(details.Contains("total_lines"));
      CHECK(details.GetUint64("total_lines") == 2500U);
    }

    // Directly inspect the elided window of the spilled file using `read`.
    pike::json::Writer read_w;
    read_w.BeginObject();
    read_w.Field("path", *r.spilled_output_path);
    read_w.Field("offset", 500);
    read_w.Field("limit", 5);
    read_w.EndObject();
    const std::string read_args = read_w.Finish();
    const std::vector<ToolCallRequest> read_calls{
        ToolCallRequest{
            .id = "rd_spill", .name = "read", .arguments = read_args},
    };
    const auto read_outcomes = ExecuteBatchSync(loop, pipeline, read_calls);
    REQUIRE(read_outcomes.size() == 1U);
    CAPTURE(read_outcomes[0].content);
    CHECK(read_outcomes[0].success);
    CHECK(read_outcomes[0].content.find("LINE-0500") != std::string::npos);
    CHECK(read_outcomes[0].content.find("LINE-0504") != std::string::npos);
  }

  SUBCASE(
      "default 50000-char Read Budget spills and max_output_tokens overrides "
      "both downward and upward") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

    const std::string sixty_k_script = R"(
      const lines = [];
      for (let i = 1; i <= 120; ++i) {
        lines.push("ROW-" + String(i).padStart(3, "0") + "-" + "x".repeat(492));
      }
      return lines.join("\n");
    )";

    // 1. Default budget (~50,000 chars / 12,500 est tokens) spills 60,000
    // chars.
    const ToolOutcome def_r =
        RunCode(loop, pipeline, sixty_k_script, "cm_60k_default");
    CAPTURE(def_r.content);
    CHECK(def_r.success);
    CHECK(def_r.content.find("ROW-001-") != std::string::npos);
    CHECK(def_r.content.find("ROW-120-") != std::string::npos);
    CHECK(def_r.content.find("ROW-020-") == std::string::npos);
    REQUIRE(def_r.spilled_output_path.has_value());

    // 2. Raising max_output_tokens to 20,000 keeps all 60,000 chars inline.
    pike::json::Writer raised_w;
    raised_w.BeginObject();
    raised_w.Field("code", sixty_k_script);
    raised_w.Field("max_output_tokens", std::uint64_t{20'000U});
    raised_w.EndObject();
    const ToolOutcome raised_r =
        RunCodemode(loop, pipeline, raised_w.Finish(), "cm_60k_raised");
    CHECK(raised_r.success);
    CHECK_FALSE(raised_r.spilled_output_path.has_value());
    CHECK(raised_r.content.find("ROW-001-") != std::string::npos);
    CHECK(raised_r.content.find("ROW-060-") != std::string::npos);
    CHECK(raised_r.content.find("ROW-120-") != std::string::npos);
    REQUIRE(raised_r.structured_json.has_value());
    if (raised_r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*raised_r.structured_json);
      CHECK(details.GetBool("truncated") == false);
    }

    // 3. Lowering max_output_tokens to 200 spills small 40-line output into
    //    pipeline fallback spill dir and `read` inspects it directly.
    pike::json::Writer small_w;
    small_w.BeginObject();
    small_w.Field("code",
                  "const out = [];\n"
                  "for (let i = 1; i <= 40; ++i) {\n"
                  "  out.push('SMALL-' + String(i).padStart(2, '0') + '-' + "
                  "'y'.repeat(70));\n"
                  "}\n"
                  "return out.join('\\n');\n");
    small_w.Field("max_output_tokens", std::uint64_t{200U});
    small_w.EndObject();
    const ToolOutcome low_r =
        RunCodemode(loop, pipeline, small_w.Finish(), "cm_low_budget");
    CAPTURE(low_r.content);
    CHECK(low_r.success);
    CHECK(low_r.content.find("SMALL-01-") != std::string::npos);
    CHECK(low_r.content.find("SMALL-40-") != std::string::npos);
    CHECK(low_r.content.find("SMALL-20-") == std::string::npos);
    REQUIRE(low_r.spilled_output_path.has_value());

    pike::json::Writer read_w;
    read_w.BeginObject();
    read_w.Field("path", *low_r.spilled_output_path);
    read_w.Field("offset", 20);
    read_w.Field("limit", 2);
    read_w.EndObject();
    const auto read_outcomes = ExecuteBatchSync(
        loop, pipeline,
        std::vector<ToolCallRequest>{
            {.id = "rd_low", .name = "read", .arguments = read_w.Finish()}});
    REQUIRE(read_outcomes.size() == 1U);
    CHECK(read_outcomes[0].success);
    CHECK(read_outcomes[0].content.find("SMALL-20-") != std::string::npos);

    // 4. CJK text exceeding default 12,500 est. tokens while well under
    //    50,000 chars and 2,000 lines also spills cleanly.
    const ToolOutcome cjk_r =
        RunCode(loop, pipeline,
                "const out = [];\n"
                "for (let i = 1; i <= 100; ++i) {\n"
                "  out.push('CJK-' + i + '-' + '\\u4e2d\\u6587'.repeat(100));\n"
                "}\n"
                "return out.join('\\n');\n",
                "cm_cjk_budget");
    CHECK(cjk_r.success);
    CHECK(cjk_r.content.find("CJK-1-") != std::string::npos);
    CHECK(cjk_r.content.find("CJK-100-") != std::string::npos);
    REQUIRE(cjk_r.spilled_output_path.has_value());
  }

  SUBCASE(
      "oversized partial output on failing script spills cleanly while keeping "
      "diagnostics and executed nested-call summary") {
    const std::string artifacts_dir = workspace.Path() + "/artifacts";
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .artifacts_dir = artifacts_dir,
            .bash_session_env = {.session_id = "sess-err-spill"},
        }};

    const ToolOutcome r = RunCode(loop, pipeline,
                                  R"(
          await tools.write({ path: "kept_before_err.txt", content: "ok" });
          const lines = [];
          for (let i = 1; i <= 2500; ++i) {
            lines.push("PARTIAL-" + String(i).padStart(4, "0"));
          }
          text(lines.join("\n"));
          throw new Error("boom-after-big-output");
        )",
                                  "cm_err_spill");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(r.content.find("boom-after-big-output") != std::string::npos);
    CHECK(r.content.find("PARTIAL-0001") != std::string::npos);
    CHECK(r.content.find("PARTIAL-2500") != std::string::npos);
    CHECK(r.content.find("PARTIAL-0500") == std::string::npos);
    CHECK(r.content.find("side effects are not undone") != std::string::npos);
    REQUIRE(r.spilled_output_path.has_value());
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      const auto details = pike::test::ParseJson(*r.structured_json);
      CHECK(details.GetString("script_stop") == "script_error");
      CHECK(details.GetBool("truncated") == true);
      CHECK(details.GetString("spill_path") == *r.spilled_output_path);
      CHECK(details.GetUint64("nested_calls_ok") == 1U);
    }
  }
}

TEST_CASE(
    "Codemode: progress updates stream throttled body-free snapshots and "
    "terminal metadata") {
  using namespace std::chrono_literals;
  using pike::tools::ToolProgressUpdate;
  using pike::tools::codemode::CodemodeDetailsWire;
  using pike::tools::codemode::CodemodeProgressWire;

  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "coalesces rapid nested-call bursts, flushes on completion, bounds "
      "previews and call list, and stays strictly body-free") {
    std::vector<ToolProgressUpdate> updates;
    std::vector<std::string> observed_exec_starts;
    std::size_t output_chunks = 0U;

    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .observer =
                [&](const ToolCallRequest& req,
                    ToolPipeline::ExecutionPhase phase) {
                  if (phase == ToolPipeline::ExecutionPhase::kStarted) {
                    observed_exec_starts.push_back(req.name);
                  }
                },
            .output_observer =
                [&](const pike::tools::ToolOutputChunk&) { ++output_chunks; },
            .progress_observer =
                [&](const ToolProgressUpdate& update) {
                  updates.push_back(update);
                },
        }};

    pike::tools::DynamicTool fast_echo;
    fast_echo.schema = {.name = "fast_echo",
                        .description = "fast read-only tool",
                        .parameters_json = R"({"type":"object"})"};
    fast_echo.read_only = true;
    fast_echo.start =
        [](const ToolCallRequest&,
           pike::tools::DynamicTool::CompletionCallback done) -> pike::AsyncOp {
      done(pike::tools::DynamicToolResult{
          .content = "SECRET_FAST_BODY_SHOULD_NOT_LEAK_TO_PROGRESS"});
      return {};
    };
    REQUIRE(pipeline.RegisterTool(std::move(fast_echo)).has_value());

    pike::tools::DynamicTool slow_step;
    slow_step.schema = {.name = "slow_step",
                        .description = "slow read-only tool",
                        .parameters_json = R"({"type":"object"})"};
    slow_step.read_only = true;
    slow_step.start = [&loop](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
        -> pike::AsyncOp {
      auto shared_done =
          std::make_shared<pike::tools::DynamicTool::CompletionCallback>(
              std::move(done));
      const pike::OpId tid = loop.ScheduleTimerAfter(140ms, [shared_done]() {
        if (*shared_done) {
          auto cb = std::move(*shared_done);
          cb(pike::tools::DynamicToolResult{
              .content = "SECRET_SLOW_BODY_SHOULD_NOT_LEAK"});
        }
      });
      return pike::AsyncOp{
          .op = tid, .cancel = [&loop, tid, shared_done]() {
            (void)loop.CancelTimer(tid);
            if (*shared_done) {
              auto cb = std::move(*shared_done);
              cb(pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
            }
          }};
    };
    REQUIRE(pipeline.RegisterTool(std::move(slow_step)).has_value());

    pike::tools::DynamicTool big_err;
    big_err.schema = {.name = "big_err",
                      .description = "failing tool with long error",
                      .parameters_json = R"({"type":"object"})"};
    big_err.read_only = true;
    big_err.start =
        [](const ToolCallRequest&,
           pike::tools::DynamicTool::CompletionCallback done) -> pike::AsyncOp {
      done(pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "LONG_ERR_" + std::string(700U, 'E')));
      return {};
    };
    REQUIRE(pipeline.RegisterTool(std::move(big_err)).has_value());

    const ToolOutcome r = RunCode(loop, pipeline, R"(
      // 1. Trigger a long-arg call (leading emit while running) + slow call
      //    (>100ms so trailing timer fires mid-run).
      const longArg = "A".repeat(400);
      await tools.slow_step({ payload: longArg });
      // 2. Rapid burst of 22 fast calls within <100ms (coalesced + bounded).
      for (let i = 0; i < 22; ++i) {
        await tools.fast_echo({ idx: i });
      }
      // 3. Failing call with >500 char error message.
      try {
        await tools.big_err({ reason: "check-err-trunc" });
      } catch (_) {}
      return "SCRIPT_SECRET_RETURN_BODY";
    )",
                                  "cm_prog_1");
    CAPTURE(r.content);
    REQUIRE(r.success);

    // Pump loop briefly to prove zero late progress emissions fire after
    // completion.
    const std::size_t count_at_completion = updates.size();
    const pike::OpId settle_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(
        130ms, [&loop, settle_op]() { loop.Complete(settle_op); });
    REQUIRE(loop.RunUntil(settle_op, pike::EventLoop::Now() + 2s).has_value());
    CHECK(updates.size() == count_at_completion);

    // Top-level observers must stay isolated from nested calls.
    CHECK(observed_exec_starts == std::vector<std::string>{"codemode"});
    CHECK(output_chunks == 0U);

    // 24 nested calls => 48 state transitions; ~100ms throttle must emit far
    // fewer updates while still capturing leading + trailing + final flush.
    REQUIRE(updates.size() >= 2U);
    CHECK(updates.size() < 20U);

    // Inspect first (leading) update: slow_step running, no duration_ms yet,
    // args_preview bounded <= 200 chars.
    {
      CHECK(updates.front().tool_call_id == "cm_prog_1");
      CHECK(updates.front().tool_name == "codemode");
      const CodemodeProgressWire first =
          pike::test::ParseCodemodeProgressJson(updates.front().progress_json);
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
    }

    // Every progress update must be strictly body-free.
    for (const ToolProgressUpdate& u : updates) {
      CHECK(u.progress_json.find("SECRET_FAST_BODY") == std::string::npos);
      CHECK(u.progress_json.find("SECRET_SLOW_BODY") == std::string::npos);
      CHECK(u.progress_json.find("SCRIPT_SECRET_RETURN_BODY") ==
            std::string::npos);
    }

    // Final flushed progress snapshot reflects all 24 settled calls, bounded
    // call window (<= 20, calls_truncated == true), and bounded error_preview.
    {
      const CodemodeProgressWire last =
          pike::test::ParseCodemodeProgressJson(updates.back().progress_json);
      CHECK(last.nested_calls_total == 24U);
      CHECK(last.nested_calls_running == 0U);
      CHECK(last.nested_calls_ok == 23U);
      CHECK(last.nested_calls_failed == 1U);
      CHECK(last.nested_calls_cancelled == 0U);
      CHECK(last.calls_truncated);
      CHECK(last.calls.size() == 20U);
      const auto& err_call = last.calls.back();
      CHECK(err_call.name == "big_err");
      CHECK(err_call.status == "error");
      CHECK(err_call.duration_ms.has_value());
      REQUIRE(err_call.error_preview.has_value());
      CHECK(err_call.error_preview->size() <= 500U);
      CHECK(err_call.error_preview->starts_with("LONG_ERR_"));
      CHECK(err_call.error_preview->ends_with("..."));
    }

    // Terminal structured_json deserializes directly into SSOT
    // CodemodeDetailsWire with budget_used and bounded calls.
    REQUIRE(r.structured_json.has_value());
    CHECK(r.structured_json->find("SECRET_FAST_BODY") == std::string::npos);
    CHECK(r.structured_json->find("SCRIPT_SECRET_RETURN_BODY") ==
          std::string::npos);
    const CodemodeDetailsWire details =
        pike::test::ParseCodemodeDetailsJson(*r.structured_json);
    CHECK(details.script_stop == "completed");
    CHECK(details.wall_time_ms >= 100U);
    CHECK(details.budget_used.lines >= 1U);
    CHECK(details.budget_used.chars > 0U);
    CHECK(details.budget_used.est_tokens > 0U);
    CHECK(details.nested_calls_total == 24U);
    CHECK(details.nested_calls_ok == 23U);
    CHECK(details.nested_calls_failed == 1U);
    CHECK(details.nested_calls_cancelled == 0U);
    CHECK(details.calls_truncated);
    CHECK(details.calls.size() == 20U);
    CHECK(details.calls.back().name == "big_err");
    CHECK(details.calls.back().status == "error");
    REQUIRE(details.calls.back().error_preview.has_value());
    CHECK(details.calls.back().error_preview->size() <= 500U);
  }

  SUBCASE(
      "cancellation immediately flushes cancelled call status and emits zero "
      "late updates") {
    std::vector<ToolProgressUpdate> updates;
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    pipeline.SetProgressObserver(
        [&](const ToolProgressUpdate& u) { updates.push_back(u); });

    pike::tools::DynamicTool hang_tool;
    hang_tool.schema = {.name = "hang_tool",
                        .description = "waits until cancelled",
                        .parameters_json = R"({"type":"object"})"};
    hang_tool.read_only = true;
    hang_tool.start = [&loop](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
        -> pike::AsyncOp {
      auto shared_done =
          std::make_shared<pike::tools::DynamicTool::CompletionCallback>(
              std::move(done));
      const pike::OpId tid = loop.ScheduleTimerAfter(10s, [shared_done]() {
        if (*shared_done) {
          auto cb = std::move(*shared_done);
          cb(pike::tools::DynamicToolResult{.content = "too-late"});
        }
      });
      return pike::AsyncOp{
          .op = tid, .cancel = [&loop, tid, shared_done]() {
            (void)loop.CancelTimer(tid);
            if (*shared_done) {
              auto cb = std::move(*shared_done);
              cb(pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
            }
          }};
    };
    REQUIRE(pipeline.RegisterTool(std::move(hang_tool)).has_value());

    const std::string args = MakeCodeArgs("await tools.hang_tool({ k: 'v' });");
    const std::vector<ToolCallRequest> calls{
        {.id = "cm_prog_cancel", .name = "codemode", .arguments = args}};

    std::vector<ToolOutcome> outcomes;
    const pike::OpId done_op = loop.CreateOp();
    const pike::OpId batch_op = pipeline.StartBatch(
        calls, [&loop, done_op, &outcomes](std::vector<ToolOutcome> res) {
          outcomes = std::move(res);
          loop.Complete(done_op);
        });

    // Wait until leading progress shows hang_tool running, then cancel.
    const auto dl = pike::EventLoop::Now() + 5s;
    std::function<void()> cancel_when_running;
    cancel_when_running = [&]() {
      if (!updates.empty() || pike::EventLoop::Now() >= dl) {
        (void)pipeline.Cancel(batch_op);
        return;
      }
      (void)loop.ScheduleTimerAfter(5ms, cancel_when_running);
    };
    (void)loop.ScheduleTimerAfter(5ms, cancel_when_running);

    REQUIRE(loop.RunUntil(done_op, pike::EventLoop::Now() + 5s).has_value());
    const std::size_t count_at_cancel = updates.size();
    const pike::OpId settle_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(
        130ms, [&loop, settle_op]() { loop.Complete(settle_op); });
    REQUIRE(loop.RunUntil(settle_op, pike::EventLoop::Now() + 2s).has_value());
    CHECK(updates.size() == count_at_cancel);

    REQUIRE(outcomes.size() == 1U);
    CHECK_FALSE(outcomes[0].success);
    REQUIRE(updates.size() >= 2U);

    const CodemodeProgressWire last =
        pike::test::ParseCodemodeProgressJson(updates.back().progress_json);
    CHECK(last.nested_calls_total == 1U);
    CHECK(last.nested_calls_running == 0U);
    CHECK(last.nested_calls_cancelled == 1U);
    REQUIRE(last.calls.size() == 1U);
    CHECK(last.calls[0].status == "cancelled");

    REQUIRE(outcomes[0].structured_json.has_value());
    const CodemodeDetailsWire details =
        pike::test::ParseCodemodeDetailsJson(*outcomes[0].structured_json);
    CHECK(details.script_stop == "aborted");
    CHECK(details.nested_calls_cancelled == 1U);
    REQUIRE(details.calls.size() == 1U);
    CHECK(details.calls[0].status == "cancelled");
  }

  SUBCASE(
      "destroying ToolPipeline synchronously inside ProgressObserver is safe") {
    auto pipeline = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path()});
    const pike::OpId destroyed_op = loop.CreateOp();
    pipeline->SetProgressObserver([&](const ToolProgressUpdate&) {
      pipeline.reset();
      loop.Complete(destroyed_op);
    });

    pike::tools::DynamicTool ping;
    ping.schema = {.name = "ping",
                   .description = "ping",
                   .parameters_json = R"({"type":"object"})"};
    ping.read_only = true;
    ping.start =
        [](const ToolCallRequest&,
           pike::tools::DynamicTool::CompletionCallback done) -> pike::AsyncOp {
      done(pike::tools::DynamicToolResult{.content = "pong"});
      return {};
    };
    REQUIRE(pipeline->RegisterTool(std::move(ping)).has_value());

    const std::string args = MakeCodeArgs("return await tools.ping({});");
    const std::vector<ToolCallRequest> calls{
        {.id = "cm_prog_reentrant", .name = "codemode", .arguments = args}};
    (void)pipeline->StartBatch(calls, [](std::vector<ToolOutcome>) {});
    REQUIRE(
        loop.RunUntil(destroyed_op, pike::EventLoop::Now() + 5s).has_value());
    CHECK(pipeline == nullptr);
  }
}

TEST_CASE(
    "Codemode: multi-chunk IPC framing and prelude edge cases "
    "(BigInt/circular/Proxy/intrinsics)") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  SUBCASE(
      "large >128KiB script and >128KiB nested tool payload frame cleanly") {
    std::string large_reply(140'000U, 'Z');
    pike::tools::DynamicTool big_echo;
    big_echo.schema = {.name = "big_echo",
                       .description = "Returns a large payload",
                       .parameters_json = R"({"type":"object"})"};
    big_echo.read_only = true;
    big_echo.start = [large_reply](
                         const ToolCallRequest&,
                         pike::tools::DynamicTool::CompletionCallback done)
        -> pike::AsyncOp {
      done(pike::tools::DynamicToolResult{.content = large_reply});
      return {};
    };
    REQUIRE(pipeline.RegisterTool(std::move(big_echo)).has_value());

    // Pad script > 130 KiB so Host -> Worker start frame spans multiple pipe
    // chunks, and Worker -> Host + Host -> Worker tool_result also spans
    // multiple pipe chunks.
    std::string script = "const pad = \"";
    script.append(135'000U, 'A');
    script += R"(";
      const got = await tools.big_echo({});
      return { padLen: pad.length, gotLen: got.length, endsZ: got.endsWith("ZZZ") };
    )";
    const ToolOutcome r = RunCode(loop, pipeline, script);
    CAPTURE(r.content);
    REQUIRE(r.success);
    const auto out = pike::test::ParseJson(StripCompletedHeader(r.content));
    CHECK(out.GetInt64("padLen") == 135'000);
    CHECK(out.GetInt64("gotLen") == 140'000);
    CHECK(out.GetBool("endsZ") == true);
  }

  SUBCASE(
      "prelude freezes hidden intrinsic prototypes, tools Proxy traps, "
      "and formats BigInt and circular graphs") {
    const ToolOutcome r = RunCode(loop, pipeline, R"JS(
      function throwsTypeError(fn) {
        try { fn(); return false; } catch (e) { return e instanceof TypeError; }
      }
      const typedArrayProto = Object.getPrototypeOf(Uint8Array.prototype);
      const asyncFnProto = Object.getPrototypeOf(async function() {});
      const genFnProto = Object.getPrototypeOf(function*() {});
      const asyncGenFnProto = Object.getPrototypeOf(async function*() {});
      const strIterProto = Object.getPrototypeOf(""[Symbol.iterator]());
      const mapIterProto = Object.getPrototypeOf((new Map())[Symbol.iterator]());
      const setIterProto = Object.getPrototypeOf((new Set())[Symbol.iterator]());
      const reIterProto = Object.getPrototypeOf("".matchAll(/a/g));

      const cyclic = { label: "loop", count: 42n };
      cyclic.self = cyclic;
      text(cyclic);
      console.log("bigint:", 99n);

      return {
        typedArrayProtoFrozen: Object.isFrozen(typedArrayProto),
        asyncFnCtorFrozen: Object.isFrozen(asyncFnProto.constructor),
        genFnCtorFrozen: Object.isFrozen(genFnProto.constructor),
        asyncGenFnCtorFrozen: Object.isFrozen(asyncGenFnProto.constructor),
        strIterFrozen: Object.isFrozen(strIterProto),
        mapIterFrozen: Object.isFrozen(mapIterProto),
        setIterFrozen: Object.isFrozen(setIterProto),
        reIterFrozen: Object.isFrozen(reIterProto),
        toolsThenUndef: tools.then === undefined,
        toolsToJsonUndef: tools.toJSON === undefined,
        toolsSetBlocked: throwsTypeError(() => { tools.x = 1; }),
        toolsDeleteBlocked: throwsTypeError(() => { delete tools.read; }),
        toolsDefineBlocked: throwsTypeError(() => {
          Object.defineProperty(tools, "x", { value: 1 });
        }),
        toolsSetProtoBlocked: throwsTypeError(() => {
          Object.setPrototypeOf(tools, {});
        }),
      };
    )JS");
    CAPTURE(r.content);
    REQUIRE(r.success);
    CHECK(r.content.find("[Circular]") != std::string::npos);
    CHECK(r.content.find("\"42n\"") != std::string::npos);
    CHECK(r.content.find("[log] bigint: 99") != std::string::npos);

    // Extract the second text item (the return value JSON) from rendered
    // output.
    const std::size_t marker = r.content.find("==> text 2/2 <==\n");
    REQUIRE(marker != std::string::npos);
    const std::size_t json_start =
        marker + std::string_view{"==> text 2/2 <==\n"}.size();
    const std::size_t console_start =
        r.content.find("\n\n<console_output>", json_start);
    REQUIRE(console_start != std::string::npos);
    const auto out = pike::test::ParseJson(std::string_view{r.content}.substr(
        json_start, console_start - json_start));
    for (const std::string_view key : {
             std::string_view{"typedArrayProtoFrozen"},
             std::string_view{"asyncFnCtorFrozen"},
             std::string_view{"genFnCtorFrozen"},
             std::string_view{"asyncGenFnCtorFrozen"},
             std::string_view{"strIterFrozen"},
             std::string_view{"mapIterFrozen"},
             std::string_view{"setIterFrozen"},
             std::string_view{"reIterFrozen"},
             std::string_view{"toolsThenUndef"},
             std::string_view{"toolsToJsonUndef"},
             std::string_view{"toolsSetBlocked"},
             std::string_view{"toolsDeleteBlocked"},
             std::string_view{"toolsDefineBlocked"},
             std::string_view{"toolsSetProtoBlocked"},
         }) {
      CAPTURE(key);
      CHECK(out.GetBool(key) == true);
    }
  }
}
