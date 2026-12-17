// Runs the same case over every way a file tool can be called, so no route can
// skip a check the others make.

#include "TestDsl.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;

enum class Route { kDirect, kToolCall, kNested, kNestedMany };
enum class Op { kRead, kEdit, kWrite };

constexpr Route kAllRoutes[] = {Route::kDirect, Route::kToolCall,
                                Route::kNested, Route::kNestedMany};
constexpr Op kAllOps[] = {Op::kRead, Op::kEdit, Op::kWrite};

std::string_view RouteName(Route route) {
  switch (route) {
    case Route::kDirect:
      return "direct";
    case Route::kToolCall:
      return "tool_call";
    case Route::kNested:
      return "nested";
    case Route::kNestedMany:
      return "nested *_many";
  }
  return "?";
}

std::string_view OpName(Op op) {
  switch (op) {
    case Op::kRead:
      return "read";
    case Op::kEdit:
      return "edit";
    case Op::kWrite:
      return "write";
  }
  return "?";
}

// Reads `path`, replaces "alpha" with "MUTATED" in it, or overwrites it.
ToolOutcome RunOp(ToolHarness& h, Route route, Op op, std::string_view path) {
  const std::string quoted = pike::json::QuoteString(path);
  std::string args = R"({"path":)" + quoted;
  std::string many;
  switch (op) {
    case Op::kRead:
      many = R"(read_many({"paths":[)" + quoted + "]})";
      break;
    case Op::kEdit:
      args += R"(,"edits":[{"old_text":"alpha","new_text":"MUTATED"}])";
      break;
    case Op::kWrite:
      args += R"(,"content":"MUTATED\n")";
      break;
  }
  args += "}";
  if (op != Op::kRead) many = R"(edit_many({"files":[)" + args + "]})";
  const std::string name{OpName(op)};
  switch (route) {
    case Route::kDirect:
      return h.Call(name, args);
    case Route::kToolCall:
      return h.Call("tool_call",
                    R"({"name":")" + name + R"(","arguments":)" + args + "}");
    case Route::kNested:
      return h.Code("return await tools." + name + "(" + args + ");");
    case Route::kNestedMany:
      return h.Code("return await tools." + many + ";");
  }
  return {};
}

ToolPipeline::Config AllRoutesConfig() {
  return {.selection = {.cli_tools = std::vector<std::string>{"+codemode",
                                                              "+tool_call"}}};
}

ToolPolicyRule Rule(PolicyDisposition d) { return ToolPolicyRule{d}; }

pike::Task<pike::Result<ToolApprovalDecision>> AcceptTask() {
  co_return ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept};
}

// Accepts every prompt after recording it and running `on_prompt`.
ToolPipeline::ToolApprovalHandler AcceptingHandler(
    std::vector<ToolApprovalRequest>& prompts,
    std::function<void()> on_prompt = {}) {
  return [&prompts, on_prompt = std::move(on_prompt)](
             ToolApprovalRequest req, pike::CancelToken /*token*/) {
    prompts.push_back(std::move(req));
    if (on_prompt) on_prompt();
    return AcceptTask();
  };
}

// Counts approvals that are pending at the same time. Calls wait for approval
// only once the scheduler has started them, so this shows which calls overlap.
struct OverlapProbe {
  int pending{0};
  int max_pending{0};
};

pike::Task<pike::Result<ToolApprovalDecision>> AcceptLaterTask(
    EventLoop& loop, OverlapProbe& probe) {
  probe.max_pending = std::max(probe.max_pending, ++probe.pending);
  (void)co_await pike::Sleep(loop, std::chrono::milliseconds{30});
  --probe.pending;
  co_return ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept};
}

}  // namespace

TEST_CASE("Tool routes: every route applies the same checks to a file call") {
  for (const Route route : kAllRoutes) {
    for (const Op op : kAllOps) {
      CAPTURE(RouteName(route));
      CAPTURE(OpName(op));
      const std::string name{OpName(op)};

      {
        INFO("an unrestricted call runs");
        ToolHarness h{AllRoutesConfig()};
        h.Write("a.txt", "alpha\n");
        const auto out = RunOp(h, route, op, "a.txt");
        CAPTURE(out.content);
        CHECK(out.success);
        CHECK(h.ReadDisk("a.txt") ==
              (op == Op::kRead ? "alpha\n" : "MUTATED\n"));
      }
      {
        INFO("a deny rule for the tool rejects the call");
        ToolHarness h{AllRoutesConfig()};
        ExecutionPolicy policy = ExecutionPolicy::FullAccess();
        policy.tool_rules[name] = Rule(PolicyDisposition::kDeny);
        h.pipeline.SetExecutionPolicy(policy);
        h.Write("a.txt", "alpha\n");
        CHECK_FALSE(RunOp(h, route, op, "a.txt").success);
        CHECK(h.ReadDisk("a.txt") == "alpha\n");
      }
      {
        INFO("an ask rule for the tool prompts exactly once");
        std::vector<ToolApprovalRequest> prompts;
        auto cfg = AllRoutesConfig();
        cfg.execution_policy = ExecutionPolicy::FullAccess();
        cfg.execution_policy.tool_rules[name] = Rule(PolicyDisposition::kAsk);
        cfg.approval_handler = AcceptingHandler(prompts);
        ToolHarness h{std::move(cfg)};
        h.Write("a.txt", "alpha\n");
        CHECK(RunOp(h, route, op, "a.txt").success);
        CHECK(prompts.size() == 1U);
      }
      {
        INFO("an excluded tool is rejected");
        auto cfg = AllRoutesConfig();
        cfg.selection.exclude_tools = {name};
        // `read_many` / `edit_many` follow `read` / `edit` visibility.
        ToolHarness h{std::move(cfg)};
        h.Write("a.txt", "alpha\n");
        CHECK_FALSE(RunOp(h, route, op, "a.txt").success);
        CHECK(h.ReadDisk("a.txt") == "alpha\n");
      }
      if (op != Op::kRead) {
        INFO("a file modified externally since it was read is not changed");
        ToolHarness h{AllRoutesConfig()};
        h.Write("a.txt", "alpha\n");
        REQUIRE(h.Read(R"({"path":"a.txt"})").success);
        h.Write("a.txt", "alpha\nexternal\n");
        const auto out = RunOp(h, route, op, "a.txt");
        CHECK_FALSE(out.success);
        CheckHas(out.error.message + out.content, "modified externally");
        CHECK(h.ReadDisk("a.txt") == "alpha\nexternal\n");
      }
    }
  }
}

TEST_CASE("Tool routes: direct calls honor tool selection and activation") {
  for (const Op op : kAllOps) {
    CAPTURE(OpName(op));
    ToolHarness h{{.selection = {.no_tools = true}}};
    h.Write("a.txt", "alpha\n");
    const auto out = RunOp(h, Route::kDirect, op, "a.txt");
    CheckFail(out, ErrorCode::kToolValidationFailed);
    CHECK(h.ReadDisk("a.txt") == "alpha\n");
  }

  ToolHarness h;
  REQUIRE_FALSE(h.HasActive("ls"));
  CheckFail(h.Call("ls", R"({"path":"."})"), ErrorCode::kToolValidationFailed);
  const std::vector<std::string> ls{"ls"};
  (void)h.pipeline.ActivateTools(ls);
  CHECK(h.Call("ls", R"({"path":"."})").success);
}

TEST_CASE("Tool routes: edit_many combines rules and checks per file") {
  std::vector<ToolApprovalRequest> prompts;
  auto cfg = AllRoutesConfig();
  cfg.approval_handler = AcceptingHandler(prompts);
  ToolHarness h{std::move(cfg)};
  h.Write("a.txt", "alpha\n");
  h.Write("b.txt", "beta\n");
  constexpr std::string_view kEditOnly =
      R"(return await tools.edit_many({files:[)"
      R"({path:"a.txt",edits:[{old_text:"alpha",new_text:"A"}]}]});)";
  constexpr std::string_view kMixed =
      R"(return await tools.edit_many({files:[)"
      R"({path:"a.txt",edits:[{old_text:"alpha",new_text:"A"}]},)"
      R"({path:"new.txt",content:"n\n"}]});)";
  using enum PolicyDisposition;

  SUBCASE("the strictest rule wins and unwritten rules do not take part") {
    struct Case {
      std::string_view label;
      ExecutionPolicy base;
      std::vector<std::pair<std::string, PolicyDisposition>> rules;
      std::string_view code;
      bool runs;
      std::size_t prompts;
    };
    const Case cases[] = {
        {"edit deny beats edit_many allow",
         ExecutionPolicy::FullAccess(),
         {{"edit", kDeny}, {"edit_many", kAllow}},
         kEditOnly,
         false,
         0U},
        {"edit_many deny beats edit allow",
         ExecutionPolicy::FullAccess(),
         {{"edit", kAllow}, {"edit_many", kDeny}},
         kEditOnly,
         false,
         0U},
        {"edit ask beats edit_many allow",
         ExecutionPolicy::FullAccess(),
         {{"edit", kAsk}, {"edit_many", kAllow}},
         kEditOnly,
         true,
         1U},
        {"edit_many allow alone skips the category prompt",
         ExecutionPolicy::ApprovalRequired(),
         {{"edit_many", kAllow}},
         kMixed,
         true,
         0U},
        {"write deny rejects a call with a content entry",
         ExecutionPolicy::FullAccess(),
         {{"write", kDeny}},
         kMixed,
         false,
         0U},
        {"write deny does not reach an edits-only call",
         ExecutionPolicy::FullAccess(),
         {{"write", kDeny}},
         kEditOnly,
         true,
         0U},
        {"edit allow does not relax a content entry",
         ExecutionPolicy::ApprovalRequired(),
         {{"edit", kAllow}},
         kMixed,
         true,
         1U},
    };
    for (const Case& c : cases) {
      CAPTURE(c.label);
      h.Write("a.txt", "alpha\n");
      std::filesystem::remove(h.Path("new.txt"));
      // Make the rewrite above this pipeline's latest view of the file.
      h.pipeline.SetExecutionPolicy(ExecutionPolicy::FullAccess());
      REQUIRE(h.Read(R"({"path":"a.txt"})").success);
      ExecutionPolicy policy = c.base;
      for (const auto& [tool, disposition] : c.rules) {
        policy.tool_rules[tool] = Rule(disposition);
      }
      h.pipeline.SetExecutionPolicy(policy);
      prompts.clear();
      const auto out = h.Code(c.code);
      CAPTURE(out.content);
      CHECK(out.success == c.runs);
      CHECK(prompts.size() == c.prompts);
      CHECK(h.ReadDisk("a.txt") == (c.runs ? "A\n" : "alpha\n"));
    }
  }

  SUBCASE("an externally modified file fails per `atomic`") {
    REQUIRE(h.Read(R"({"path":"a.txt"})").success);
    h.Write("a.txt", "alpha\nexternal\n");
    constexpr std::string_view kFiles =
        R"(files:[{path:"b.txt",edits:[{old_text:"beta",new_text:"B"}]},)"
        R"({path:"a.txt",content:"clobbered\n"}])";
    const auto whole =
        h.Code("return await tools.edit_many({" + std::string{kFiles} + "});");
    CHECK_FALSE(whole.success);
    CheckHas(whole.content, "modified externally");
    CHECK(h.ReadDisk("b.txt") == "beta\n");

    const auto partial = h.Code("return await tools.edit_many({" +
                                std::string{kFiles} + ",atomic:false});");
    CHECK(partial.success);
    CheckHas(partial.content, "modified externally");
    CHECK(h.ReadDisk("b.txt") == "B\n");
    CHECK(h.ReadDisk("a.txt") == "alpha\nexternal\n");
  }
}

TEST_CASE("Tool routes: edit_many without write runs only edits") {
  auto cfg = AllRoutesConfig();
  cfg.selection.exclude_tools = {"write"};
  ToolHarness h{std::move(cfg)};
  h.Write("a.txt", "alpha\n");
  const auto mixed =
      h.Code(R"(return await tools.edit_many({atomic:false,files:[)"
             R"({path:"a.txt",edits:[{old_text:"alpha",new_text:"A"}]},)"
             R"({path:"new.txt",content:"n\n"}]});)");
  CHECK_FALSE(mixed.success);
  CheckHas(mixed.content, "requires write");
  CHECK(h.ReadDisk("a.txt") == "alpha\n");
  CHECK_FALSE(std::filesystem::exists(h.Path("new.txt")));
  CHECK(RunOp(h, Route::kNestedMany, Op::kEdit, "a.txt").success);
  CHECK(h.ReadDisk("a.txt") == "MUTATED\n");
}

TEST_CASE("Tool routes: edit_many writes only the targets that were approved") {
  TempDir outside;
  const std::string secret = outside.Path() + "/secret.txt";
  const std::string planted = outside.Path() + "/planted.txt";
  std::function<void()> swap;
  std::vector<ToolApprovalRequest> prompts;
  auto cfg = AllRoutesConfig();
  cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
  cfg.approval_handler = AcceptingHandler(prompts, [&swap] { swap(); });
  ToolHarness h{std::move(cfg)};
  h.Write("a.txt", "alpha\n");
  WriteFile(secret, "alpha\n");

  SUBCASE("an existing file replaced by a symlink while approval is pending") {
    swap = [&] {
      std::filesystem::remove(h.Path("a.txt"));
      REQUIRE(::symlink(secret.c_str(), h.Path("a.txt").c_str()) == 0);
    };
    for (const Op op : {Op::kEdit, Op::kWrite}) {
      CAPTURE(OpName(op));
      std::filesystem::remove(h.Path("a.txt"));
      h.Write("a.txt", "alpha\n");
      CHECK_FALSE(RunOp(h, Route::kNestedMany, op, "a.txt").success);
      CHECK(ReadFile(secret) == "alpha\n");
    }
    CHECK(prompts.size() == 2U);
  }

  SUBCASE("a missing file that became a symlink while approval is pending") {
    for (const std::string& destination : {secret, planted}) {
      CAPTURE(destination);
      std::filesystem::remove(h.Path("new.txt"));
      swap = [&] {
        REQUIRE(::symlink(destination.c_str(), h.Path("new.txt").c_str()) == 0);
      };
      CHECK_FALSE(RunOp(h, Route::kNestedMany, Op::kWrite, "new.txt").success);
    }
    CHECK(ReadFile(secret) == "alpha\n");
    CHECK_FALSE(std::filesystem::exists(planted));
    CHECK(prompts.size() == 2U);
  }
}

TEST_CASE("Tool routes: only writes that cannot conflict overlap") {
  struct Case {
    std::string_view label;
    std::string_view first;
    std::string_view second;
    int max_pending;
  };
  const Case cases[] = {
      {"unrelated files", "x.txt", "y.txt", 2},
      {"sibling files in a new directory", "d/x.txt", "d/y.txt", 2},
      {"names sharing only a prefix", "dir", "dir2", 2},
      {"the same file", "x.txt", "./x.txt", 1},
      {"a hard link to the same file", "a.txt", "linked.txt", 1},
      {"a path and a file below it", "d", "d/x.txt", 1},
      {"a file and the path above it", "d/x.txt", "d", 1},
  };
  for (const Case& c : cases) {
    for (const bool nested : {false, true}) {
      CAPTURE(c.label);
      CAPTURE(nested);
      ToolHarness h{AllRoutesConfig()};
      OverlapProbe probe;
      h.pipeline.SetExecutionPolicy(ExecutionPolicy::ApprovalRequired());
      h.pipeline.SetApprovalHandler(
          [&](ToolApprovalRequest, pike::CancelToken) {
            return AcceptLaterTask(h.loop, probe);
          });
      h.Write("a.txt", "alpha\n");
      REQUIRE(::link(h.Path("a.txt").c_str(), h.Path("linked.txt").c_str()) ==
              0);
      const std::string one =
          R"({"path":)" + json::QuoteString(c.first) + R"(,"content":"1"})";
      const std::string two =
          R"({"path":)" + json::QuoteString(c.second) + R"(,"content":"2"})";
      if (nested) {
        (void)h.Code("return await Promise.allSettled([tools.write(" + one +
                     "), tools.write(" + two + ")]);");
      } else {
        (void)h.Batch({{.id = "w1", .name = "write", .arguments = one},
                       {.id = "w2", .name = "write", .arguments = two}});
      }
      CHECK(probe.max_pending == c.max_pending);
    }
  }
}

namespace {

constexpr Route kSingleCallRoutes[] = {Route::kDirect, Route::kToolCall,
                                       Route::kNested};

// Calls the dynamic tool `name` with JSON `args`.
ToolOutcome RunDynamic(ToolHarness& h, Route route, const std::string& name,
                       const std::string& args) {
  switch (route) {
    case Route::kDirect:
      return h.Call(name, args);
    case Route::kToolCall:
      return h.Call("tool_call",
                    R"({"name":")" + name + R"(","arguments":)" + args + "}");
    case Route::kNested:
    case Route::kNestedMany:
      return h.Code("return await tools." + name + "(" + args + ");");
  }
  return {};
}

DynamicTool PingTool(std::string name, std::vector<std::string>& runs) {
  return {
      .schema =
          {.name = name,
           .description = "Ping",
           .parameters_json =
               R"({"type":"object","properties":{"n":{"type":"integer"}},"required":["n"]})"},
      .exposure = ToolExposure::kDeferred,
      .read_only = true,
      .start = [name, &runs](const ToolCallRequest& req, auto done) -> AsyncOp {
        runs.push_back(name);
        done(DynamicToolResult{.content = "pong:" + req.arguments});
        return {};
      },
  };
}

// An MCP server `slow` that connects when told to.
struct SlowServer {
  bool connecting{true};
  std::vector<std::move_only_function<void(bool)>> waiters{};

  void Attach(ToolHarness& h) {
    h.pipeline.SetPendingNamespaceHooks(
        [this] {
          return connecting ? std::vector<std::string>{"slow"}
                            : std::vector<std::string>{};
        },
        [this](std::string_view ns,
               std::move_only_function<void(bool)> done) -> AsyncOp {
          CHECK(ns == "slow");
          waiters.push_back(std::move(done));
          return {.cancel = [this] { waiters.clear(); }};
        });
  }
  void Settle(bool connected) {
    connecting = false;
    for (auto& wake : std::exchange(waiters, {})) wake(connected);
  }
};

}  // namespace

TEST_CASE("Tool routes: dynamic tool arguments are checked before the call") {
  for (const Route route : kSingleCallRoutes) {
    CAPTURE(RouteName(route));
    ToolHarness h{AllRoutesConfig()};
    std::vector<std::string> runs;
    h.Register(PingTool("mcp__srv__ping", runs));
    const auto bad = RunDynamic(h, route, "mcp__srv__ping", R"({"n":"x"})");
    CHECK_FALSE(bad.success);
    CHECK(runs.empty());
    // The caller is shown what the tool expects.
    CheckHas(bad.content, route == Route::kNested ? "Expected signature"
                                                  : "Expected inputSchema");
    CheckHas(bad.content, "integer");
    CHECK(RunDynamic(h, route, "mcp__srv__ping", R"({"n":1})").success);
    CHECK(runs.size() == 1U);
  }
}

TEST_CASE("Tool routes: a call waits for its MCP server to connect") {
  for (const Route route : kSingleCallRoutes) {
    for (const bool connects : {true, false}) {
      CAPTURE(RouteName(route));
      CAPTURE(connects);
      // `tool_call` is activated only once the server is known.
      ToolHarness h;
      SlowServer server;
      server.Attach(h);
      std::vector<std::string> runs;
      (void)h.loop.ScheduleTimer(
          EventLoop::Now() + std::chrono::milliseconds{25}, [&] {
            if (connects) h.Register(PingTool("mcp__slow__ping", runs));
            h.pipeline.ApplyMcpAutoActivation(true);
            server.Settle(connects);
          });
      const auto out = RunDynamic(h, route, "mcp__slow__ping", R"({"n":1})");
      CAPTURE(out.content);
      CHECK(out.success == connects);
      CHECK(runs.size() == (connects ? 1U : 0U));
      if (!connects) {
        CheckHas(out.error.message + out.content,
                 "unknown tool 'mcp__slow__ping'");
      }
    }
  }
}

TEST_CASE("Tool routes: a direct call that waits for a server runs alone") {
  ToolHarness h{AllRoutesConfig()};
  SlowServer server;
  server.Attach(h);
  std::vector<std::string> runs;
  h.Register(PingTool("mcp__fast__ping", runs));
  h.Write("a.txt", "alpha\n");
  std::vector<std::string> finished;
  h.pipeline.SetExecutionObserver(
      [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase phase) {
        if (phase == ToolPipeline::ExecutionPhase::kFinished) {
          finished.push_back(req.id);
        }
      });
  const ToolCallRequest calls[] = {
      {.id = "r1", .name = "read", .arguments = R"({"path":"a.txt"})"},
      {.id = "slow", .name = "mcp__slow__ping", .arguments = R"({"n":1})"},
      {.id = "fast", .name = "mcp__fast__ping", .arguments = R"({"n":2})"},
      {.id = "r2", .name = "read", .arguments = R"({"path":"a.txt"})"},
  };

  SUBCASE("earlier calls finish first and later ones wait") {
    (void)h.loop.ScheduleTimer(
        EventLoop::Now() + std::chrono::milliseconds{25}, [&] {
          CHECK(finished == std::vector<std::string>{"r1"});
          // Another server replacing its tools meanwhile is harmless.
          CHECK(h.pipeline.UnregisterTool("mcp__fast__ping"));
          h.Register(PingTool("mcp__fast__ping", runs));
          h.Register(PingTool("mcp__slow__ping", runs));
          server.Settle(true);
        });
    for (const auto& out : h.Batch(calls)) CHECK(out.success);
    CHECK(runs ==
          std::vector<std::string>{"mcp__slow__ping", "mcp__fast__ping"});
    REQUIRE(finished.size() == 4U);
    CHECK(finished[1] == "slow");
  }

  SUBCASE("cancelling the batch ends the wait") {
    CancelSource cancel;
    (void)h.loop.ScheduleTimer(EventLoop::Now() + std::chrono::milliseconds{25},
                               [&] { cancel.Cancel(); });
    const auto out =
        RunTaskSync(h.loop, h.pipeline.ExecuteBatch(calls, {}, cancel.Token()));
    REQUIRE(out.size() == 4U);
    CHECK(out[0].success);
    for (std::size_t i = 1U; i < out.size(); ++i) {
      CheckFail(out[i], ErrorCode::kCancelled);
      CHECK(out[i].tool_call_id == calls[i].id);
    }
    CHECK(runs.empty());
  }
}
