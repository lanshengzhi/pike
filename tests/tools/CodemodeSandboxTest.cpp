#include <doctest/doctest.h>

#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "ToolsTestHelpers.hpp"

#include <chrono>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-codemode-test-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

void WriteFile(const std::string& path, std::string_view content) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE(fd >= 0);
  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    REQUIRE(n > 0);
    written += static_cast<std::size_t>(n);
  }
  REQUIRE(::close(fd) == 0);
}

std::string ReadFileText(const std::string& dir, std::string_view name) {
  const int fd = ::open((dir + "/" + std::string{name}).c_str(), O_RDONLY);
  REQUIRE(fd >= 0);
  std::string content;
  char buf[256];
  ssize_t n = 0;
  while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
    content.append(buf, static_cast<std::size_t>(n));
  }
  REQUIRE(::close(fd) == 0);
  return content;
}

std::string JsonEscape(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 8);
  for (const char c : value) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out += c;
        break;
    }
  }
  return out;
}

std::string CodemodeArguments(std::string_view script,
                              std::optional<std::uint64_t> timeout_ms = {}) {
  std::string full;
  if (timeout_ms.has_value()) {
    full =
        "// @options: {\"timeout_ms\": " + std::to_string(*timeout_ms) + "}\n";
  }
  full += script;
  return "{\"code\":\"" + JsonEscape(full) + "\"}";
}

ToolOutcome RunCodemode(pike::EventLoop& loop, ToolPipeline& pipeline,
                        std::string_view script,
                        std::optional<std::uint64_t> timeout_ms = {},
                        pike::tools::ToolBatchContext context = {}) {
  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = "call_codemode",
      .name = "codemode",
      .arguments = CodemodeArguments(script, timeout_ms),
  }};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls, std::move(context));
  REQUIRE(outcomes.size() == 1);
  return outcomes[0];
}

}  // namespace

TEST_CASE(
    "ToolPipeline codemode: awaits host tools sequentially and consolidates a "
    "result") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path() + "/note.txt", "alpha\nbeta\n");
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const first = await tools.read({ path: "note.txt", limit: 1 });
    const second = await tools.bash({ command: "printf 'from-bash'" });
    return JSON.stringify({
      first: first.trim(),
      second: second.output.trim(),
      exit_code: second.exit_code,
    });
  )");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == true);
  CHECK(outcome.content.find("Script completed") != std::string::npos);
  CHECK(outcome.content.find(
            R"({"first":"alpha","second":"from-bash","exit_code":0})") !=
        std::string::npos);
}
TEST_CASE(
    "ToolPipeline codemode: tools.edit applies multiple edits and call() "
    "exposes the same catalog") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const write = await tools.call("write", { path: "note.txt", content: "alpha beta\n" });
    const direct = await tools.edit({
      path: "note.txt",
      edits: [
        { oldText: "alpha", newText: "ALPHA" },
        { oldText: "beta", newText: "BETA" },
      ],
    });
    const via_call = await tools.call("edit", {
      path: "note.txt",
      edits: [{ oldText: "ALPHA BETA", newText: "done" }],
    });
    const via_read = await tools.call("read", { path: "note.txt" });
    return JSON.stringify({
      write: write.trim(),
      direct: direct.trim(),
      via_call: via_call.trim(),
      text: via_read.trim(),
    });
  )");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == true);
  CHECK(outcome.content.find(R"("write":"wrote 11 bytes to note.txt")") !=
        std::string::npos);
  CHECK(outcome.content.find(std::string{
            "\"direct\":\"edited note.txt (2 edits)\\n"}) != std::string::npos);
  CHECK(outcome.content.find(R"("via_call":"edited note.txt\n)") !=
        std::string::npos);
  CHECK(outcome.content.find(R"("text":"done")") != std::string::npos);
  CHECK(ReadFileText(workspace.Path(), "note.txt") == "done\n");
}

TEST_CASE("ToolPipeline codemode: legacy tool names are not exposed") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path() + "/note.txt", "alpha\n");
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const current = ["read", "write", "edit", "bash", "call"]
      .map((name) => typeof tools[name]);
    const legacy = ["read_file", "write_file", "edit_file"].map((name) => {
      try {
        void tools[name];
        return "present";
      } catch (e) {
        return e.name;
      }
    });
    let code = "none";
    try {
      await tools.call("read_file", { path: "note.txt" });
    } catch (error) {
      code = error.code;
    }
    return JSON.stringify({ current, legacy, code });
  )");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == true);
  CHECK(
      outcome.content.find(
          R"("current":["function","function","function","function","function"])") !=
      std::string::npos);
  CHECK(outcome.content.find(
            R"("legacy":["TypeError","TypeError","TypeError"])") !=
        std::string::npos);
  CHECK(outcome.content.find(R"("code":"ToolValidationFailed")") !=
        std::string::npos);
}

TEST_CASE(
    "ToolPipeline codemode: a failed multi-edit never leaves a partial "
    "result") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path() + "/note.txt", "first\nsecond\n");
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    try {
      await tools.edit({
        path: "note.txt",
        edits: [
          { oldText: "first", newText: "FIRST" },
          { oldText: "missing", newText: "x" },
        ],
      });
      return "accepted";
    } catch (error) {
      return error.code + ":" + error.message;
    }
  )");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == true);
  CHECK(outcome.content.find("ToolExecutionFailed") != std::string::npos);
  CHECK(outcome.content.find("matched 0") != std::string::npos);
  CHECK(ReadFileText(workspace.Path(), "note.txt") == "first\nsecond\n");
}

TEST_CASE(
    "ToolPipeline codemode: Promise.allSettled runs host tools concurrently "
    "and filters failures") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path() + "/note.txt", "alpha\n");
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const settled = await Promise.allSettled([
      tools.read({ path: "note.txt" }),
      tools.read({ path: "missing.txt" }),
      tools.bash({ command: "printf ok" }),
    ]);
    const values = settled
      .filter((entry) => entry.status === "fulfilled")
      .map((entry) => typeof entry.value === "string"
        ? entry.value.trim()
        : entry.value.exit_code + ":" + entry.value.output.trim());
    const failures = settled
      .filter((entry) => entry.status === "rejected")
      .map((entry) => entry.reason.code);
    return JSON.stringify({ values, failures });
  )");

  CHECK(outcome.success == true);
  CHECK(outcome.content.find(R"("alpha")") != std::string::npos);
  CHECK(outcome.content.find(R"("0:ok")") != std::string::npos);
  CHECK(outcome.content.find(R"("failures":["NotFound"])") !=
        std::string::npos);
}

TEST_CASE(
    "ToolPipeline codemode: concurrent bash host calls overlap on the "
    "reactor") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const started = Date.now();
    const settled = await Promise.allSettled([
      tools.bash({ command: "sleep 0.3; printf a" }),
      tools.bash({ command: "sleep 0.3; printf b" }),
    ]);
    return JSON.stringify({
      elapsed_ms: Date.now() - started,
      values: settled.map((entry) => entry.value.output.trim()),
    });
  )");

  CHECK(outcome.success == true);
  CHECK(outcome.content.find(R"("values":["a","b"])") != std::string::npos);
  // Sequential execution would take >= 600ms; the nested pump overlaps them.
  const std::size_t elapsed_pos = outcome.content.find("elapsed_ms\":");
  REQUIRE(elapsed_pos != std::string::npos);
  long elapsed = -1;
  const char* begin = outcome.content.data() + elapsed_pos + 12;
  const auto parsed = std::from_chars(
      begin, outcome.content.data() + outcome.content.size(), elapsed);
  REQUIRE(parsed.ec == std::errc{});
  CHECK(elapsed < 520);
}

TEST_CASE(
    "ToolPipeline codemode: raw JS input and return value emit pi envelope") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path() + "/note.txt", "alpha\n");
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = "raw_js",
      .name = "codemode",
      .arguments =
          "const t = await tools.read({ path: 'note.txt' }); return t.trim();",
  }};
  const auto outcomes = pike::test::ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success == true);
  CHECK(outcomes[0].content.find("Script completed") != std::string::npos);
  CHECK(outcomes[0].content.find("Output:\nalpha") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline codemode: an infinite script is interrupted with "
    "SandboxTimeout") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .codemode_default_timeout = std::chrono::milliseconds{100}}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, "while (true) {}");

  CHECK(outcome.success == false);
  CHECK(outcome.error.code == pike::ErrorCode::kSandboxTimeout);
  CHECK(outcome.error.message.find("wall-clock") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline codemode: waiting on a host tool past the deadline times "
    "out") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .codemode_default_timeout = std::chrono::milliseconds{120}}};

  const ToolOutcome outcome = RunCodemode(
      loop, pipeline, "return await tools.bash({ command: 'sleep 5' });");

  CHECK(outcome.success == false);
  CHECK(outcome.error.code == pike::ErrorCode::kSandboxTimeout);
}

TEST_CASE(
    "ToolPipeline codemode: a microtask storm still hits the wall-clock "
    "deadline") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .codemode_default_timeout = std::chrono::milliseconds{100}}};

  // An endless `.then` chain never returns to the reactor pump: the drain loop
  // keeps finding jobs, so only the QuickJS interrupt handler can end it.
  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    function spin() { Promise.resolve().then(spin); }
    spin();
    await new Promise(() => {});
  )");

  CHECK(outcome.success == false);
  CHECK(outcome.error.code == pike::ErrorCode::kSandboxTimeout);
}

TEST_CASE(
    "ToolPipeline codemode: allocation past the memory ceiling fails with "
    "SandboxMemoryLimit") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop,
                        {.workspace_root = workspace.Path(),
                         .codemode_memory_limit_bytes = 4u << 20,
                         .codemode_default_timeout = std::chrono::seconds{5}}};

  const ToolOutcome outcome =
      RunCodemode(loop, pipeline,
                  "const chunks = []; while (true) { chunks.push(new "
                  "Array(65536).fill(7)); }");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == false);
  CHECK(outcome.error.code == pike::ErrorCode::kSandboxMemoryLimit);
  CHECK(outcome.error.message.find("memory limit") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline codemode: validation rejects empty code and invalid "
    "@options") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "missing", .name = "codemode", .arguments = "{}"},
      ToolCallRequest{
          .id = "zero_timeout",
          .name = "codemode",
          .arguments =
              R"({"code":"// @options: {\"timeout_ms\": 0}\nreturn 1;"})"},
      ToolCallRequest{.id = "legacy_script",
                      .name = "codemode",
                      .arguments = R"({"script":"return 1;"})"},
  };
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 3);
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(outcomes[1].success == false);
  CHECK(outcomes[1].error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(outcomes[1].error.message.find("timeout_ms") != std::string::npos);
  CHECK(outcomes[2].success == false);
  CHECK(outcomes[2].error.code == pike::ErrorCode::kToolValidationFailed);
}

// The pipeline's Schedule stage keeps mutating and shell tools in one serial
// lane. Guest host calls must preserve that contract inside a single
// Promise.allSettled: a shell command sees the workspace as of its request
// position, so a mutation requested after it cannot leak backwards.
TEST_CASE("ToolPipeline codemode: host calls keep strict guest request order") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const settled = await Promise.allSettled([
      tools.write({ path: "race.txt", content: "first" }),
      tools.write({ path: "race.txt", content: "second" }),
      tools.bash({ command: "sleep 0.1; cat race.txt" }),
      tools.write({ path: "race.txt", content: "third" }),
    ]);
    const rejected = settled.filter((entry) => entry.status === "rejected");
    if (rejected.length > 0) throw rejected[0].reason;
    return settled[2].value.output.trim();
  )");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == true);
  CHECK(outcome.content.find("Output:\nsecond") != std::string::npos);
  CHECK(ReadFileText(workspace.Path(), "race.txt") == "third");
}

TEST_CASE(
    "ToolPipeline codemode: dynamically registered async tools run "
    "concurrently under the shared sandbox budget") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  int calls = 0;
  int in_flight = 0;
  int max_in_flight = 0;
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__fake__echo"},
               .start = [&loop, &calls, &in_flight, &max_in_flight](
                            const ToolCallRequest& req,
                            pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 ++calls;
                 ++in_flight;
                 if (in_flight > max_in_flight) {
                   max_in_flight = in_flight;
                 }
                 struct PendingState {
                   bool cancelled{false};
                   pike::tools::DynamicTool::CompletionCallback done{};
                 };
                 auto state = std::make_shared<PendingState>(
                     PendingState{.done = std::move(done)});
                 const pike::OpId timer = loop.ScheduleTimerAfter(
                     std::chrono::milliseconds{40}, [req, state, &in_flight]() {
                       if (state->cancelled) {
                         return;
                       }
                       --in_flight;
                       auto cb = std::move(state->done);
                       if (cb) {
                         cb(pike::tools::DynamicToolResult{
                             .content = "dyn:" + req.arguments});
                       }
                     });
                 return pike::AsyncOp{
                     .op = timer,
                     .cancel =
                         [&loop, timer, state, &in_flight]() {
                           if (state->cancelled) {
                             return;
                           }
                           state->cancelled = true;
                           --in_flight;
                           (void)loop.CancelTimer(timer);
                           auto cb = std::move(state->done);
                           if (cb) {
                             cb(pike::Fail(pike::ErrorCode::kCancelled,
                                           "Operation aborted"));
                           }
                         },
                 };
               }})
          .has_value());

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const settled = await Promise.allSettled([
      tools.call("mcp__fake__echo", { id: 1 }),
      tools.call("mcp__fake__echo", { id: 2 }),
    ]);
    return JSON.stringify(settled.map((entry) => entry.value));
  )");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == true);
  CHECK(calls == 2);
  CHECK(max_in_flight == 2);
  CHECK(outcome.content.find("dyn:") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline codemode: a timed-out run leaves no queued host calls "
    "behind") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .codemode_default_timeout = std::chrono::milliseconds{120}}};

  // The write is queued behind the slow shell command and must be cancelled
  // with the run instead of firing into the next one.
  const ToolOutcome timed_out = RunCodemode(loop, pipeline, R"(
    await Promise.allSettled([
      tools.bash({ command: "sleep 5" }),
      tools.write({ path: "abandoned.txt", content: "never" }),
    ]);
  )");
  CHECK(timed_out.success == false);
  CHECK(timed_out.error.code == pike::ErrorCode::kSandboxTimeout);

  const ToolOutcome next_run = RunCodemode(loop, pipeline, R"(
    await tools.write({ path: "kept.txt", content: "kept" });
    return (await tools.read({ path: "kept.txt" })).trim();
  )");
  CAPTURE(next_run.error.message);
  CHECK(next_run.success == true);
  CHECK(next_run.content.find("Output:\nkept") != std::string::npos);
  CHECK(ReadFileText(workspace.Path(), "kept.txt") == "kept");
}

TEST_CASE(
    "ToolPipeline codemode: reads observe the mutations requested before "
    "them") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path() + "/note.txt", "original\n");
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const ToolOutcome outcome = RunCodemode(loop, pipeline, R"(
    const settled = await Promise.allSettled([
      tools.write({ path: "note.txt", content: "first" }),
      tools.edit({ path: "note.txt", edits: [{ oldText: "first", newText: "second" }] }),
      tools.read({ path: "note.txt" }),
    ]);
    return settled[2].value.trim();
  )");

  CAPTURE(outcome.error.message);
  CHECK(outcome.success == true);
  CHECK(outcome.content.find("Output:\nsecond") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline codemode: text(), image(), console.*, exit(), store/load, "
    "introspection helpers, and models.* forwarding") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  // Register a dynamic tool in an MCP namespace for describeNamespace().
  REQUIRE(
      pipeline
          .RegisterTool(pike::tools::DynamicTool{
              .schema =
                  {.name = "mcp__demo__ping",
                   .description = "Ping remote demo service",
                   .parameters_json =
                       R"({"type":"object","properties":{"msg":{"type":"string"}}})"},
              .exposure = pike::tools::ToolExposure::kCodemode,
              .tool_namespace =
                  pike::tools::ToolNamespace{
                      .name = "mcp__demo",
                      .description = "Demo MCP namespace",
                  },
              .start = [](const ToolCallRequest& req,
                          pike::tools::DynamicTool::CompletionCallback done)
                  -> pike::AsyncOp {
                done(pike::tools::DynamicToolResult{.content = "pong:" +
                                                               req.arguments});
                return {};
              },
          })
          .has_value());

  // Wire a mock CodemodeModelBridge for classifier + image models.
  pike::tools::CodemodeModelBridge bridge;
  bridge.models.push_back(pike::ai::ModelInfo{
      .id = "clf-1",
      .name = "Classifier 1",
      .provider = "mock",
      .kind = pike::ai::ModelKind::kClassifier,
  });
  bridge.models.push_back(pike::ai::ModelInfo{
      .id = "img-1",
      .name = "Image Gen 1",
      .provider = "mock",
      .kind = pike::ai::ModelKind::kImage,
  });
  bridge.classify = [](std::string_view, std::string_view model_id,
                       std::string_view,
                       pike::tools::CodemodeHostCallback cb) -> pike::AsyncOp {
    cb(pike::tools::CodemodeHostOutcome{
        .success = true,
        .structured_json = R"({"model":")" + std::string{model_id} +
                           R"(","label":"positive","score":0.99})",
        .has_structured_json = true,
    });
    return {};
  };
  bridge.generate_images =
      [](std::string_view, std::string_view model_id, std::string_view,
         pike::tools::CodemodeHostCallback cb) -> pike::AsyncOp {
    cb(pike::tools::CodemodeHostOutcome{
        .success = true,
        .structured_json =
            R"({"model":")" + std::string{model_id} +
            R"(","images":[{"data":"iVBORw==","mimeType":"image/png"}]})",
        .has_structured_json = true,
    });
    return {};
  };
  pipeline.SetCodemodeModelBridge(std::move(bridge));

  const ToolOutcome outcome = RunCodemode(
      loop, pipeline, R"(
    text("hello text");
    console.log("console line");
    image("data:image/png;base64,iVBORw0KGgo=");
    const seeded = load("seeded");
    store("saved", { v: seeded + 1 });
    store("seeded", undefined);
    const hits = await searchTools("ping demo");
    const bigLimitHits = await searchTools("ping demo", { limit: 1e30 });
    const desc = await describeTool("mcp__demo__ping");
    const ns = await describeNamespace("mcp__demo");
    const hasAll = Array.isArray(ALL_TOOLS) && ALL_TOOLS.some((t) => t.name === "read");
    const clf = await models.classify(
      { provider: "mock", id: "clf-1" },
      { state: { text: "great" }, questions: { sentiment: "positive?" } }
    );
    const gen = await models.generateImages(
      { provider: "mock", id: "img-1" },
      { input: [{ type: "text", text: "cat" }] }
    );
    text(JSON.stringify({
      seeded,
      hit0: hits[0]?.name,
      bigLimitOk: bigLimitHits.length >= 1,
      hasDesc: typeof desc === "string" && desc.includes("Ping remote"),
      hasNs: typeof ns === "object" && ns !== null && JSON.stringify(ns).includes("mcp__demo__ping"),
      hasAll,
      clfLabel: clf.label,
      genMime: gen.images[0].mimeType,
    }));
    exit();
    text("unreachable after exit");
  )",
      /*timeout_ms=*/std::nullopt,
      pike::tools::ToolBatchContext{.codemode_store_json = R"({"seeded":42})"});

  CAPTURE(outcome.error.message);
  REQUIRE(outcome.success == true);
  CHECK(outcome.content.find("hello text") != std::string::npos);
  CHECK(outcome.content.find("console line") != std::string::npos);
  CHECK(outcome.content.find("unreachable after exit") == std::string::npos);
  CHECK(outcome.content.find(R"("seeded":42)") != std::string::npos);
  CHECK(outcome.content.find(R"("hit0":"mcp__demo__ping")") !=
        std::string::npos);
  CHECK(outcome.content.find(R"("hasDesc":true)") != std::string::npos);
  CHECK(outcome.content.find(R"("hasNs":true)") != std::string::npos);
  CHECK(outcome.content.find(R"("hasAll":true)") != std::string::npos);
  CHECK(outcome.content.find(R"("clfLabel":"positive")") != std::string::npos);
  CHECK(outcome.content.find(R"("genMime":"image/png")") != std::string::npos);

  // Image emitted via image() is attached as an ImageBlock.
  bool saw_image_block = false;
  for (const auto& block : outcome.content_blocks) {
    if (const auto* img = std::get_if<pike::ai::ImageBlock>(&block)) {
      saw_image_block = true;
      CHECK(img->mime_type == "image/png");
      CHECK(img->data == "iVBORw0KGgo=");
    }
  }
  CHECK(saw_image_block);

  // Branch-scoped store delta records both set and delete.
  REQUIRE(outcome.codemode_store_delta_json.has_value());
  if (outcome.codemode_store_delta_json.has_value()) {
    CHECK(outcome.codemode_store_delta_json->find(R"("saved":{"v":43})") !=
          std::string::npos);
    CHECK(outcome.codemode_store_delta_json->find(R"("seeded")") !=
          std::string::npos);
  }
}
