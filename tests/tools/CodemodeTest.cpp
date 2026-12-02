#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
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

bool ContainsName(const std::vector<std::string>& names,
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

std::string MakeCodeArgs(std::string_view code) {
  std::string out;
  (void)glz::write_json(glz::obj{"code", code}, out);
  return out;
}

ToolOutcome RunCode(pike::EventLoop& loop, ToolPipeline& pipeline,
                    std::string_view code, std::string id = "cm_1") {
  return RunCodemode(loop, pipeline, MakeCodeArgs(code), std::move(id));
}

}  // namespace

TEST_CASE("Codemode: default registration, Wire Struct schema, and selection") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("active by default alongside built-in tools with standard schema") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    CHECK(pipeline.HasTool("codemode"));
    CHECK(ContainsName(pipeline.ActiveToolNames(), "codemode"));
    CHECK(ContainsName(pipeline.ActiveToolNames(), "read"));
    CHECK(ContainsName(pipeline.ActiveToolNames(), "bash"));
    CHECK(ContainsName(pipeline.ActiveToolNames(), "edit"));
    CHECK(ContainsName(pipeline.ActiveToolNames(), "write"));
    CHECK_FALSE(pike::tools::BuiltinToolPromptSnippet("codemode").empty());

    const auto schema = FindSchema(pipeline, "codemode");
    REQUIRE(schema.has_value());
    if (!schema.has_value()) {
      return;
    }
    CHECK_FALSE(schema->description.empty());

    glz::generic params{};
    REQUIRE(!glz::read_json(params, schema->parameters_json));
    CHECK(params["type"].get_string() == "object");
    CHECK(params["additionalProperties"].get_boolean() == false);

    const auto& props = params["properties"].get_object();
    REQUIRE(props.contains("code"));
    CHECK(props.at("code")["type"].get_string() == "string");
    REQUIRE(props.contains("timeout_ms"));
    CHECK(props.at("timeout_ms")["type"].get_string() == "integer");
    REQUIRE(props.contains("max_output_tokens"));
    CHECK(props.at("max_output_tokens")["type"].get_string() == "integer");
    CHECK(props.size() == 3U);

    const auto& req = params["required"].get_array();
    REQUIRE(req.size() == 1U);
    CHECK(req[0].get_string() == "code");
  }

  SUBCASE("excluded by tool-selection filters") {
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{.exclude_tools = {"codemode"}}}};
      CHECK_FALSE(ContainsName(pipeline.ActiveToolNames(), "codemode"));
      CHECK_FALSE(FindSchema(pipeline, "codemode").has_value());
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{.no_builtin_tools = true}}};
      CHECK_FALSE(ContainsName(pipeline.ActiveToolNames(), "codemode"));
    }
    {
      ToolPipeline pipeline{loop,
                            {.workspace_root = workspace.Path(),
                             .selection = ToolSelectionOptions{
                                 .no_builtin_tools = true,
                                 .cli_tools = std::vector<std::string>{"*"}}}};
      CHECK_FALSE(ContainsName(pipeline.ActiveToolNames(), "codemode"));
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{.no_tools = true}}};
      CHECK_FALSE(ContainsName(pipeline.ActiveToolNames(), "codemode"));
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{
               .cli_tools = std::vector<std::string>{"-codemode"}}}};
      CHECK_FALSE(ContainsName(pipeline.ActiveToolNames(), "codemode"));
      CHECK(ContainsName(pipeline.ActiveToolNames(), "read"));
    }
    {
      ToolPipeline pipeline{
          loop,
          {.workspace_root = workspace.Path(),
           .selection = ToolSelectionOptions{
               .settings_default_tools =
                   std::vector<std::string>{"read", "bash"}}}};
      CHECK_FALSE(ContainsName(pipeline.ActiveToolNames(), "codemode"));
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
    CHECK(r1.content.find("\"sum\": 42") != std::string::npos);
    CHECK(r1.content.find("\"label\": \"ok\"") != std::string::npos);
    REQUIRE(r1.structured_json.has_value());
    if (r1.structured_json.has_value()) {
      glz::generic details{};
      REQUIRE(!glz::read_json(details, *r1.structured_json));
      CHECK(details["script_stop"].get_string() == "completed");
    }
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
      glz::generic details{};
      REQUIRE(!glz::read_json(details, *r.structured_json));
      CHECK(details["script_stop"].get_string() == "completed");
      CHECK(details["exited_early"].get_boolean() == true);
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
    glz::generic out{};
    REQUIRE(!glz::read_json(out, r.content));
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
      CHECK(out[std::string{key}].get_boolean() == true);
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
      return {
        globalFrozen: Object.isFrozen(globalThis),
        objectProtoFrozen: Object.isFrozen(Object.prototype),
        arrayProtoFrozen: Object.isFrozen(Array.prototype),
        promiseProtoFrozen: Object.isFrozen(Promise.prototype),
        functionProtoFrozen: Object.isFrozen(Function.prototype),
        errorProtoFrozen: Object.isFrozen(Error.prototype),
        rejectsObjPollute: throwsTypeError(() => { Object.prototype.p = 1; }),
        rejectsArrayMutate: throwsTypeError(() => { Array.prototype.push = 1; }),
        rejectsPromiseMutate: throwsTypeError(() => { Promise.prototype.then = 1; }),
        rejectsGlobalWrite: throwsTypeError(() => { globalThis.x = 1; }),
        rejectsConsoleMutate: throwsTypeError(() => { console.log = 1; }),
        instanceToStringWorks: obj.toString() === "instance-ok",
        instanceErrNameWorks: err.name === "CustomErr",
        subErrWorks: sub.name === "SubErr" && sub.message === "sub-boom",
      };
    )");
    CAPTURE(r.content);
    REQUIRE(r.success);
    glz::generic out{};
    REQUIRE(!glz::read_json(out, r.content));
    for (const std::string_view key : {
             std::string_view{"globalFrozen"},
             std::string_view{"objectProtoFrozen"},
             std::string_view{"arrayProtoFrozen"},
             std::string_view{"promiseProtoFrozen"},
             std::string_view{"functionProtoFrozen"},
             std::string_view{"errorProtoFrozen"},
             std::string_view{"rejectsObjPollute"},
             std::string_view{"rejectsArrayMutate"},
             std::string_view{"rejectsPromiseMutate"},
             std::string_view{"rejectsGlobalWrite"},
             std::string_view{"rejectsConsoleMutate"},
             std::string_view{"instanceToStringWorks"},
             std::string_view{"instanceErrNameWorks"},
             std::string_view{"subErrWorks"},
         }) {
      CAPTURE(key);
      CHECK(out[std::string{key}].get_boolean() == true);
    }
  }
}

TEST_CASE(
    "Codemode: 1-based line-preserving errors, prelude filtering, and stops") {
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
    CHECK(r.content.find("codemode.js:4") != std::string::npos);
    CHECK(r.content.find("<pike-prelude>") == std::string::npos);
  }

  SUBCASE(
      "runtime error on line 1 reports codemode.js:1 with no prelude frame") {
    const ToolOutcome r =
        RunCode(loop, pipeline, "throw new Error('line1-boom');");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.content.find("line1-boom") != std::string::npos);
    CHECK(r.content.find("codemode.js:1") != std::string::npos);
    CHECK(r.content.find("<pike-prelude>") == std::string::npos);
  }

  SUBCASE(
      "async runtime error preserves line numbers, filters prelude, keeps "
      "partial output") {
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
    CHECK(r.content.find("codemode.js:2") != std::string::npos);
    CHECK(r.content.find("codemode.js:7") != std::string::npos);
    CHECK(r.content.find("<pike-prelude>") == std::string::npos);
    CHECK(r.content.find("partial-before-throw") != std::string::npos);
    CHECK(r.content.find("warn-before-throw") != std::string::npos);
  }

  SUBCASE("prototype mutation error filters prelude frames") {
    const ToolOutcome r =
        RunCode(loop, pipeline,
                "const x = 1;\n"
                "Object.prototype.toString = () => 'hijack';\n");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    CHECK(r.content.find("TypeError") != std::string::npos);
    CHECK(r.content.find("codemode.js:2") != std::string::npos);
    CHECK(r.content.find("<pike-prelude>") == std::string::npos);
  }

  SUBCASE("unsettled promise fails immediately as stalled") {
    const ToolOutcome r =
        RunCode(loop, pipeline, "await new Promise(() => {});");
    CAPTURE(r.content);
    CHECK_FALSE(r.success);
    REQUIRE(r.structured_json.has_value());
    if (r.structured_json.has_value()) {
      glz::generic details{};
      REQUIRE(!glz::read_json(details, *r.structured_json));
      CHECK(details["script_stop"].get_string() == "stalled");
    }
  }

  SUBCASE("tight loop and microtask loop time out cleanly") {
    for (const std::string_view loop_code : {
             std::string_view{"while (true) {}"},
             std::string_view{"while (true) { await null; }"},
         }) {
      CAPTURE(loop_code);
      std::string args;
      (void)glz::write_json(
          glz::obj{"code", loop_code, "timeout_ms", std::uint64_t{150}}, args);
      const ToolOutcome r = RunCodemode(loop, pipeline, std::move(args));
      CAPTURE(r.content);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == pike::ErrorCode::kTimeout);
      REQUIRE(r.structured_json.has_value());
      if (r.structured_json.has_value()) {
        glz::generic details{};
        REQUIRE(!glz::read_json(details, *r.structured_json));
        CHECK(details["script_stop"].get_string() == "timed_out");
      }
    }
  }
}
