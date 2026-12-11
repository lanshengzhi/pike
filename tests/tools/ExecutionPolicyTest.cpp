#include "TestDsl.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <unistd.h>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using Reqs = std::vector<ToolCallRequest>;

bool PathExists(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec);
}

ToolCallRequest EpReq(std::string id, std::string name,
                      std::string args = "{}") {
  return {.id = std::move(id),
          .name = std::move(name),
          .arguments = std::move(args)};
}

// Captureless coroutine helper (CP.51 compliant) returning a pre-baked
// approval decision synchronously.
pike::Task<pike::Result<ToolApprovalDecision>> ImmediateDecisionTask(
    ToolApprovalDecision decision) {
  co_return decision;
}

ToolPipeline::ToolApprovalHandler RecordingHandler(
    std::vector<ToolApprovalRequest>& log,
    std::function<ToolApprovalDecision(const ToolApprovalRequest&)> decide) {
  return [&log, decide = std::move(decide)](ToolApprovalRequest req,
                                            pike::CancelToken /*token*/) {
    log.push_back(req);
    return ImmediateDecisionTask(decide(req));
  };
}

}  // namespace

TEST_CASE(
    "ExecutionPolicy: declarative categories, canonical roots, and symlink "
    "escapes") {
  SUBCASE("approval-required, auto-accept-edits, and full-access categories") {
    TempDir ws;
    TempDir extra;
    TempDir outside;
    WriteFile(ws.Path() + "/in.txt", "hello\n");
    WriteFile(extra.Path() + "/extra.txt", "extra\n");
    WriteFile(outside.Path() + "/out.txt", "secret\n");

    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .execution_policy = ExecutionPolicy::ApprovalRequired({extra.Path()}),
         .approval_handler =
             RecordingHandler(prompts, [](const ToolApprovalRequest&) {
               return ToolApprovalDecision{
                   .kind = ToolApprovalDecisionKind::kAccept};
             })}};

    // Workspace and extra_root reads auto-allow without prompting.
    auto r_in = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("r1", "read", R"({"path":"in.txt"})")});
    REQUIRE(r_in.size() == 1U);
    CHECK(r_in[0].success);
    CHECK(prompts.empty());

    auto r_extra = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("r2", "read",
                   R"({"path":")" + extra.Path() + R"(/extra.txt"})")});
    REQUIRE(r_extra.size() == 1U);
    CHECK(r_extra[0].success);
    CHECK(prompts.empty());

    // Outside-workspace read prompts with kReadOutsideWorkspace.
    auto r_out = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("r3", "read",
                   R"({"path":")" + outside.Path() + R"(/out.txt"})")});
    REQUIRE(r_out.size() == 1U);
    CHECK(r_out[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kReadOutsideWorkspace);
    CHECK_FALSE(prompts[0].outside_root_paths.empty());

    // Workspace write prompts in ApprovalRequired, auto-allows in
    // AutoAcceptEdits.
    prompts.clear();
    auto w1 = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("w1", "write", R"({"path":"w.txt","content":"one"})")});
    REQUIRE(w1.size() == 1U);
    CHECK(w1[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kEditWorkspace);

    prompts.clear();
    pipe.SetExecutionPolicy(ExecutionPolicy::AutoAcceptEdits({extra.Path()}));
    auto w2 = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("w2", "write", R"({"path":"w.txt","content":"two"})")});
    REQUIRE(w2.size() == 1U);
    CHECK(w2[0].success);
    CHECK(prompts.empty());

    // Bash still prompts in AutoAcceptEdits, auto-allows in FullAccess.
    auto b1 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("b1", "bash", R"({"command":"echo ok"})")});
    REQUIRE(b1.size() == 1U);
    CHECK(b1[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kBash);
    CHECK(prompts[0].command == "echo ok");

    prompts.clear();
    pipe.SetExecutionPolicy(ExecutionPolicy::FullAccess());
    auto b2 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("b2", "bash", R"({"command":"echo full"})")});
    REQUIRE(b2.size() == 1U);
    CHECK(b2[0].success);
    CHECK(prompts.empty());
  }

  SUBCASE(
      "symlink escapes and prefix collisions fail closed as outside "
      "workspace") {
    TempDir ws;
    TempDir outside;
    WriteFile(outside.Path() + "/secret.txt", "top-secret\n");
    // Direct file symlink escaping workspace.
    REQUIRE(::symlink((outside.Path() + "/secret.txt").c_str(),
                      (ws.Path() + "/escape_file.txt").c_str()) == 0);
    // Directory symlink escaping workspace for new-file write target.
    REQUIRE(::symlink(outside.Path().c_str(),
                      (ws.Path() + "/escape_dir").c_str()) == 0);
    // Dangling symlink pointing outside workspace.
    REQUIRE(::symlink((outside.Path() + "/dangling_target.txt").c_str(),
                      (ws.Path() + "/dangling_link.txt").c_str()) == 0);

    EventLoop loop;
    ExecutionPolicy policy = ExecutionPolicy::AutoAcceptEdits();
    policy.read_outside_workspace = PolicyDisposition::kDeny;
    policy.edit_outside_workspace = PolicyDisposition::kDeny;

    ToolPipeline pipe{
        loop, {.workspace_root = ws.Path(), .execution_policy = policy}};

    // Direct symlink read fails closed as kPermissionDenied.
    auto r1 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("s1", "read", R"({"path":"escape_file.txt"})")});
    REQUIRE(r1.size() == 1U);
    CHECK_FALSE(r1[0].success);
    CHECK(r1[0].error.code == ErrorCode::kPermissionDenied);

    // Non-existent child under escaped directory symlink fails closed.
    auto w1 = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("s2", "write",
                   R"({"path":"escape_dir/new_escape.txt","content":"pwn"})")});
    REQUIRE(w1.size() == 1U);
    CHECK_FALSE(w1[0].success);
    CHECK(w1[0].error.code == ErrorCode::kPermissionDenied);
    CHECK_FALSE(PathExists(outside.Path() + "/new_escape.txt"));

    // Dangling symlink pointing outside fails closed.
    auto w2 = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("s3", "write",
                   R"({"path":"dangling_link.txt","content":"pwn"})")});
    REQUIRE(w2.size() == 1U);
    CHECK_FALSE(w2[0].success);
    CHECK(w2[0].error.code == ErrorCode::kPermissionDenied);
  }
}

TEST_CASE(
    "ExecutionPolicy: MCP rules, deferred tool_call, and auto-allowed "
    "builtins") {
  TempDir ws;
  EventLoop loop;
  std::vector<ToolApprovalRequest> prompts;

  ExecutionPolicy policy = ExecutionPolicy::ApprovalRequired();
  policy.read_workspace = PolicyDisposition::kDeny;
  policy.edit_workspace = PolicyDisposition::kDeny;
  policy.bash = PolicyDisposition::kDeny;
  policy.mcp_server_rules["t3-code"] = McpServerPolicyRule{
      .read_only = PolicyDisposition::kAllow,
      .mutating = PolicyDisposition::kAsk,
      .tool_rules = {{"delegate_task",
                      ToolPolicyRule{PolicyDisposition::kAllow}},
                     {"dangerous_op",
                      ToolPolicyRule{PolicyDisposition::kDeny}}},
  };

  ToolPipeline pipe{loop,
                    {.workspace_root = ws.Path(),
                     .execution_policy = policy,
                     .approval_handler = RecordingHandler(
                         prompts, [](const ToolApprovalRequest&) {
                           return ToolApprovalDecision{
                               .kind = ToolApprovalDecisionKind::kAccept};
                         })}};

  int ro_calls = 0;
  int delegate_calls = 0;
  int mutate_calls = 0;
  int dangerous_calls = 0;

  REQUIRE(
      pipe.RegisterTool(
              DynamicTool{.schema = {.name = "mcp__t3-code__list_tasks",
                                     .description = "List tasks",
                                     .parameters_json = R"({"type":"object"})"},
                          .exposure = ToolExposure::kDeferred,
                          .mcp_server = "t3-code",
                          .mcp_tool_name = "list_tasks",
                          .read_only = true,
                          .start =
                              [&](const ToolCallRequest&,
                                  DynamicTool::CompletionCallback cb) {
                                ++ro_calls;
                                cb(DynamicToolResult{.content = "tasks"});
                                return AsyncOp{};
                              }})
          .has_value());
  REQUIRE(
      pipe.RegisterTool(
              DynamicTool{.schema = {.name = "mcp__t3-code__delegate_task",
                                     .description = "Delegate task",
                                     .parameters_json = R"({"type":"object"})"},
                          .exposure = ToolExposure::kDeferred,
                          .mcp_server = "t3-code",
                          .mcp_tool_name = "delegate_task",
                          .read_only = false,
                          .start =
                              [&](const ToolCallRequest&,
                                  DynamicTool::CompletionCallback cb) {
                                ++delegate_calls;
                                cb(DynamicToolResult{.content = "delegated"});
                                return AsyncOp{};
                              }})
          .has_value());
  REQUIRE(
      pipe.RegisterTool(
              DynamicTool{.schema = {.name = "mcp__t3-code__mutate_state",
                                     .description = "Mutate state",
                                     .parameters_json = R"({"type":"object"})"},
                          .exposure = ToolExposure::kDeferred,
                          .mcp_server = "t3-code",
                          .mcp_tool_name = "mutate_state",
                          .read_only = false,
                          .start =
                              [&](const ToolCallRequest&,
                                  DynamicTool::CompletionCallback cb) {
                                ++mutate_calls;
                                cb(DynamicToolResult{.content = "mutated"});
                                return AsyncOp{};
                              }})
          .has_value());
  REQUIRE(
      pipe.RegisterTool(
              DynamicTool{.schema = {.name = "mcp__t3-code__dangerous_op",
                                     .description = "Dangerous op",
                                     .parameters_json = R"({"type":"object"})"},
                          .exposure = ToolExposure::kDeferred,
                          .mcp_server = "t3-code",
                          .mcp_tool_name = "dangerous_op",
                          .read_only = false,
                          .start =
                              [&](const ToolCallRequest&,
                                  DynamicTool::CompletionCallback cb) {
                                ++dangerous_calls;
                                cb(DynamicToolResult{.content = "boom"});
                                return AsyncOp{};
                              }})
          .has_value());
  pipe.ApplyMcpAutoActivation(true);

  // tool_search and ask_user ALWAYS auto-allow even when all categories deny.
  auto ts = ExecuteBatchSync(
      loop, pipe, Reqs{EpReq("ts1", "tool_search", R"({"query":"tasks"})")});
  REQUIRE(ts.size() == 1U);
  CHECK(ts[0].success);
  CHECK(prompts.empty());

  const std::string ask_args =
      R"({"questions":[{"id":"q1","header":"H","question":"Q?"}]})";
  auto au =
      ExecuteBatchSync(loop, pipe, Reqs{EpReq("au1", "ask_user", ask_args)});
  REQUIRE(au.size() == 1U);
  // Ran past the approval gate (no question handler installed -> soft
  // non_interactive result), never opening a Tool Approval prompt.
  CHECK(prompts.empty());
  REQUIRE(au[0].structured_json.has_value());
  CHECK(ParseJson(*au[0].structured_json).GetString("error") ==
        "non_interactive");

  // Deferred tool_call resolves target identity, mcp_server, and read_only
  // before hitting the gate.
  auto d_ro = ExecuteBatchSync(
      loop, pipe,
      Reqs{EpReq("tc1", "tool_call",
                 R"({"name":"mcp__t3-code__list_tasks","arguments":{}})")});
  REQUIRE(d_ro.size() == 1U);
  CHECK(d_ro[0].success);
  CHECK(ro_calls == 1);
  CHECK(prompts.empty());

  auto d_del = ExecuteBatchSync(
      loop, pipe,
      Reqs{EpReq("tc2", "tool_call",
                 R"({"name":"mcp__t3-code__delegate_task","arguments":{}})")});
  REQUIRE(d_del.size() == 1U);
  CHECK(d_del[0].success);
  CHECK(delegate_calls == 1);
  CHECK(prompts.empty());

  auto d_mut = ExecuteBatchSync(
      loop, pipe,
      Reqs{EpReq("tc3", "tool_call",
                 R"({"name":"mcp__t3-code__mutate_state","arguments":{}})")});
  REQUIRE(d_mut.size() == 1U);
  CHECK(d_mut[0].success);
  CHECK(mutate_calls == 1);
  REQUIRE(prompts.size() == 1U);
  CHECK(prompts[0].tool_name == "mcp__t3-code__mutate_state");
  CHECK(prompts[0].mcp_server == std::optional<std::string>{"t3-code"});
  CHECK(prompts[0].mcp_tool_name == std::optional<std::string>{"mutate_state"});
  CHECK(prompts[0].unwrapped_tool_call);
  CHECK(prompts[0].category == ToolCategory::kMcpMutating);

  auto d_deny = ExecuteBatchSync(
      loop, pipe,
      Reqs{EpReq("tc4", "tool_call",
                 R"({"name":"mcp__t3-code__dangerous_op","arguments":{}})")});
  REQUIRE(d_deny.size() == 1U);
  CHECK_FALSE(d_deny[0].success);
  CHECK(d_deny[0].error.code == ErrorCode::kPermissionDenied);
  CHECK(dangerous_calls == 0);
}

TEST_CASE(
    "ExecutionPolicy: fail-closed without handler, decline batch skip, and "
    "session grants") {
  SUBCASE("ask fails closed when no approval handler is attached") {
    TempDir ws;
    EventLoop loop;
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .execution_policy = ExecutionPolicy::ApprovalRequired()}};

    auto out = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("w1", "write",
                   R"({"path":"blocked.txt","content":"nope"})")});
    REQUIRE(out.size() == 1U);
    CHECK_FALSE(out[0].success);
    CHECK(out[0].error.code == ErrorCode::kPermissionDenied);
    CHECK_FALSE(PathExists(ws.Path() + "/blocked.txt"));
  }

  SUBCASE(
      "decline returns structured feedback and skips unstarted calls in "
      "batch") {
    TempDir ws;
    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ToolPipeline pipe{loop,
                      {.workspace_root = ws.Path(),
                       .execution_policy = ExecutionPolicy::ApprovalRequired(),
                       .approval_handler = RecordingHandler(
                           prompts, [](const ToolApprovalRequest&) {
                             return ToolApprovalDecision{
                                 .kind = ToolApprovalDecisionKind::kDecline,
                                 .feedback = "use bar.txt instead",
                             };
                           })}};

    auto out = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("w1", "write", R"({"path":"foo.txt","content":"1"})"),
             EpReq("w2", "write", R"({"path":"baz.txt","content":"2"})")});
    REQUIRE(out.size() == 2U);
    // Only w1 prompted; w2 was skipped without prompting or executing.
    CHECK(prompts.size() == 1U);
    CHECK_FALSE(out[0].success);
    CHECK(out[0].error.code == ErrorCode::kPermissionDenied);
    CHECK(out[0].error.message.find("use bar.txt instead") !=
          std::string::npos);
    CHECK_FALSE(out[1].success);
    CHECK(out[1].error.code == ErrorCode::kPermissionDenied);
    CHECK(out[1].error.message.find("Skipped") != std::string::npos);
    CHECK_FALSE(PathExists(ws.Path() + "/foo.txt"));
    CHECK_FALSE(PathExists(ws.Path() + "/baz.txt"));
  }

  SUBCASE(
      "accept_for_session grants narrow scope and clears on policy change") {
    TempDir ws;
    TempDir ext1;
    TempDir ext2;
    WriteFile(ext1.Path() + "/a.txt", "a\n");
    WriteFile(ext1.Path() + "/b.txt", "b\n");
    WriteFile(ext2.Path() + "/c.txt", "c\n");

    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .execution_policy = ExecutionPolicy::ApprovalRequired(),
         .approval_handler =
             RecordingHandler(prompts, [](const ToolApprovalRequest&) {
               return ToolApprovalDecision{
                   .kind = ToolApprovalDecisionKind::kAcceptForSession};
             })}};

    // First outside read in ext1 prompts and records narrow
    // kOutsideReadDir(ext1).
    auto r1 = ExecuteBatchSync(
        loop, pipe,
        Reqs{
            EpReq("r1", "read", R"({"path":")" + ext1.Path() + R"(/a.txt"})")});
    REQUIRE(r1.size() == 1U);
    CHECK(r1[0].success);
    CHECK(prompts.size() == 1U);

    // Second outside read in same parent dir ext1 auto-allows!
    auto r2 = ExecuteBatchSync(
        loop, pipe,
        Reqs{
            EpReq("r2", "read", R"({"path":")" + ext1.Path() + R"(/b.txt"})")});
    REQUIRE(r2.size() == 1U);
    CHECK(r2[0].success);
    CHECK(prompts.size() == 1U);

    // Outside read in DIFFERENT dir ext2 still prompts (narrow scope!).
    auto r3 = ExecuteBatchSync(
        loop, pipe,
        Reqs{
            EpReq("r3", "read", R"({"path":")" + ext2.Path() + R"(/c.txt"})")});
    REQUIRE(r3.size() == 1U);
    CHECK(r3[0].success);
    CHECK(prompts.size() == 2U);

    // Changing ExecutionPolicy clears all ephemeral session grants.
    pipe.SetExecutionPolicy(ExecutionPolicy::ApprovalRequired());
    auto r4 = ExecuteBatchSync(
        loop, pipe,
        Reqs{
            EpReq("r4", "read", R"({"path":")" + ext1.Path() + R"(/a.txt"})")});
    REQUIRE(r4.size() == 1U);
    CHECK(r4[0].success);
    CHECK(prompts.size() == 3U);
  }
}

namespace {

// Captureless coroutine helper delaying an approval decision on `loop` so we
// can test timer pausing across real wall-clock sleep > script timeout_ms.
pike::Task<pike::Result<ToolApprovalDecision>> DelayedDecisionTask(
    EventLoop& loop, std::chrono::milliseconds delay,
    ToolApprovalDecision decision, pike::CancelToken token) {
  auto st = co_await pike::Sleep(loop, delay, std::move(token));
  if (!st.has_value()) {
    co_return std::unexpected(st.error());
  }
  co_return decision;
}

}  // namespace

TEST_CASE(
    "ExecutionPolicy: codemode nested gate, atomic read_many/edit_many, "
    "timers, and decline") {
  SUBCASE(
      "nested calls enforce policy and read_many/edit_many prompt atomically") {
    TempDir ws;
    TempDir outside;
    WriteFile(ws.Path() + "/a.txt", "alpha\n");
    WriteFile(ws.Path() + "/b.txt", "beta\n");
    WriteFile(outside.Path() + "/ext1.txt", "ext1\n");
    WriteFile(outside.Path() + "/ext2.txt", "ext2\n");
    REQUIRE(::symlink((outside.Path() + "/ext1.txt").c_str(),
                      (ws.Path() + "/sneaky.txt").c_str()) == 0);

    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .selection = {.cli_tools = std::vector<std::string>{"+codemode"}},
         .execution_policy = ExecutionPolicy::ApprovalRequired(),
         .approval_handler =
             RecordingHandler(prompts, [](const ToolApprovalRequest&) {
               return ToolApprovalDecision{
                   .kind = ToolApprovalDecisionKind::kAccept};
             })}};

    // 1. Atomic read_many across 1 inside + 2 outside paths raises ONE prompt.
    const std::string rm_code =
        "const r = await tools.read_many({paths: [\"a.txt\", \"" +
        outside.Path() + "/ext1.txt\", \"" + outside.Path() +
        "/ext2.txt\"]}); return r.ok_count;";
    auto rm_out = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("cm_rm", "codemode",
                   R"({"code":)" + pike::json::QuoteString(rm_code) + "}")});
    REQUIRE(rm_out.size() == 1U);
    CHECK(rm_out[0].success);
    CHECK(rm_out[0].content.find("3") != std::string::npos);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].tool_name == "read_many");
    CHECK(prompts[0].nested_in_codemode);
    CHECK(prompts[0].parent_tool_call_id == "cm_rm");
    CHECK(prompts[0].category == ToolCategory::kReadOutsideWorkspace);
    CHECK(prompts[0].target_paths.size() == 3U);
    CHECK(prompts[0].outside_root_paths.size() == 2U);

    // 2. Atomic edit_many across 2 workspace files raises ONE prompt.
    prompts.clear();
    const std::string em_code =
        R"(const r = await tools.edit_many({files: [)"
        R"({path:"a.txt", edits:[{old_text:"alpha", new_text:"ALPHA"}]},)"
        R"({path:"b.txt", edits:[{old_text:"beta", new_text:"BETA"}]}]});)"
        R"(return r.files_edited;)";
    auto em_out = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("cm_em", "codemode",
                   R"({"code":)" + pike::json::QuoteString(em_code) + "}")});
    REQUIRE(em_out.size() == 1U);
    CHECK(em_out[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].tool_name == "edit_many");
    CHECK(prompts[0].category == ToolCategory::kEditWorkspace);
    CHECK(prompts[0].target_paths.size() == 2U);
    CHECK(ReadFile(ws.Path() + "/a.txt") == "ALPHA\n");
    CHECK(ReadFile(ws.Path() + "/b.txt") == "BETA\n");

    // 3. edit_many containing a symlink escape fails closed with ZERO files
    // modified.
    ExecutionPolicy deny_outside = ExecutionPolicy::AutoAcceptEdits();
    deny_outside.edit_outside_workspace = PolicyDisposition::kDeny;
    pipe.SetExecutionPolicy(deny_outside);
    const std::string escape_em_code =
        R"(await tools.edit_many({files: [)"
        R"({path:"a.txt", edits:[{old_text:"ALPHA", new_text:"NOPE"}]},)"
        R"({path:"sneaky.txt", edits:[{old_text:"ext1", new_text:"PWNED"}]}]});)";
    auto esc_out = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq(
            "cm_esc", "codemode",
            R"({"code":)" + pike::json::QuoteString(escape_em_code) + "}")});
    REQUIRE(esc_out.size() == 1U);
    CHECK_FALSE(esc_out[0].success);
    CHECK(ReadFile(ws.Path() + "/a.txt") == "ALPHA\n");
    CHECK(ReadFile(outside.Path() + "/ext1.txt") == "ext1\n");
  }

  SUBCASE(
      "host and worker codemode wall-clock timers pause while awaiting "
      "approval") {
    TempDir ws;
    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .selection = {.cli_tools = std::vector<std::string>{"+codemode"}},
         .execution_policy = ExecutionPolicy::ApprovalRequired(),
         .approval_handler = [&loop, &prompts](ToolApprovalRequest req,
                                               pike::CancelToken token) {
           prompts.push_back(req);
           // Delay well past the script's timeout_ms: the timeout would
           // fire mid-wait unless the codemode wall-clock timer is paused
           // while awaiting approval. Both values stay generous so slow
           // worker spawn (sanitizer legs, loaded runners) cannot exhaust
           // the timeout before the script reaches the approval request.
           return DelayedDecisionTask(
               loop, std::chrono::milliseconds{1'500},
               ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept},
               std::move(token));
         }}};

    const std::string code =
        R"(await tools.write({path:"paused.txt", content:"survived"}); return "ok";)";
    auto out = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("cm_timer", "codemode",
                   R"({"code":)" + pike::json::QuoteString(code) +
                       R"(,"timeout_ms":1000})")});
    REQUIRE(out.size() == 1U);
    CHECK(out[0].success);
    CHECK(out[0].content.find("ok") != std::string::npos);
    CHECK(ReadFile(ws.Path() + "/paused.txt") == "survived");
    CHECK(prompts.size() == 1U);
  }

  SUBCASE(
      "codemode decline: empty feedback is catchable, non-empty feedback "
      "terminates script") {
    TempDir ws;
    EventLoop loop;
    std::string next_feedback;
    std::vector<ToolApprovalRequest> prompts;
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .selection = {.cli_tools = std::vector<std::string>{"+codemode"}},
         .execution_policy = ExecutionPolicy::ApprovalRequired(),
         .approval_handler =
             RecordingHandler(prompts, [&](const ToolApprovalRequest&) {
               return ToolApprovalDecision{
                   .kind = ToolApprovalDecisionKind::kDecline,
                   .feedback = next_feedback,
               };
             })}};

    // Empty feedback inside try/catch is caught by JS and script completes.
    next_feedback.clear();
    const std::string caught_code =
        R"(try { await tools.write({path:"x.txt", content:"1"}); return "ran"; })"
        R"( catch (e) { return "caught:" + e.message; })";
    auto c1 = ExecuteBatchSync(
        loop, pipe,
        Reqs{
            EpReq("cm_d1", "codemode",
                  R"({"code":)" + pike::json::QuoteString(caught_code) + "}")});
    REQUIRE(c1.size() == 1U);
    CHECK(c1[0].success);
    CHECK(c1[0].content.find("caught:") != std::string::npos);
    CHECK_FALSE(PathExists(ws.Path() + "/x.txt"));

    // Empty feedback when unhandled terminates script as failure.
    const std::string uncaught_code =
        R"(await tools.write({path:"y.txt", content:"1"}); return "ran";)";
    auto c2 = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq(
            "cm_d2", "codemode",
            R"({"code":)" + pike::json::QuoteString(uncaught_code) + "}")});
    REQUIRE(c2.size() == 1U);
    CHECK_FALSE(c2[0].success);

    // Non-empty feedback terminates script immediately even inside try/catch!
    next_feedback = "stop and ask before writing";
    auto c3 = ExecuteBatchSync(
        loop, pipe,
        Reqs{
            EpReq("cm_d3", "codemode",
                  R"({"code":)" + pike::json::QuoteString(caught_code) + "}")});
    REQUIRE(c3.size() == 1U);
    CHECK_FALSE(c3[0].success);
    CHECK(c3[0].error.code == ErrorCode::kPermissionDenied);
    CHECK(c3[0].content.find("stop and ask before writing") !=
          std::string::npos);
  }

  SUBCASE("tool_rules honors kAsk, kAllow, and kDeny overrides on path tools") {
    TempDir ws, outside;
    WriteFile(ws.Path() + "/in.txt", "inside\n");
    WriteFile(outside.Path() + "/out.txt", "outside\n");
    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;

    // 1. tool_rules["read"] = kAsk overrides FullAccess read_workspace=kAllow.
    ExecutionPolicy ask_read = ExecutionPolicy::FullAccess();
    ask_read.tool_rules["read"] = ToolPolicyRule{PolicyDisposition::kAsk};
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .execution_policy = ask_read,
         .approval_handler = RecordingHandler(prompts, [](const auto&) {
           return ToolApprovalDecision{.kind =
                                           ToolApprovalDecisionKind::kAccept};
         })}};

    auto r1 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("r1", "read", R"({"path":"in.txt"})")});
    REQUIRE(r1.size() == 1U);
    CHECK(r1[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].tool_name == "read");

    // 2. tool_rules["write"] = kAllow overrides ApprovalRequired edit=kAsk
    // (including outside workspace) without prompting.
    prompts.clear();
    ExecutionPolicy allow_write = ExecutionPolicy::ApprovalRequired();
    allow_write.tool_rules["write"] = ToolPolicyRule{PolicyDisposition::kAllow};
    pipe.SetExecutionPolicy(allow_write);
    auto w1 = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("w1", "write",
                   R"({"path":)" +
                       pike::json::QuoteString(outside.Path() + "/w.txt") +
                       R"(,"content":"ok"})")});
    REQUIRE(w1.size() == 1U);
    CHECK(w1[0].success);
    CHECK(prompts.empty());
    CHECK(ReadFile(outside.Path() + "/w.txt") == "ok");

    // 3. tool_rules["read"] = kDeny rejects workspace reads outright.
    ExecutionPolicy deny_read = ExecutionPolicy::FullAccess();
    deny_read.tool_rules["read"] = ToolPolicyRule{PolicyDisposition::kDeny};
    pipe.SetExecutionPolicy(deny_read);
    auto r2 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("r2", "read", R"({"path":"in.txt"})")});
    REQUIRE(r2.size() == 1U);
    CHECK_FALSE(r2[0].success);
    CHECK(prompts.empty());
  }
}

TEST_CASE("ExecutionPolicy: Plan Mode read-only ceiling and exemptions") {
  SUBCASE(
      "read-only and planning tools stay allowed while write/edit hard-deny "
      "and bash downgrades to mandatory ask") {
    TempDir ws;
    TempDir outside;
    WriteFile(ws.Path() + "/file.txt", "alpha\nbeta\n");
    WriteFile(outside.Path() + "/ext.txt", "external\n");

    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.tool_rules["write"] = ToolPolicyRule{PolicyDisposition::kAllow};
    policy.tool_rules["edit"] = ToolPolicyRule{PolicyDisposition::kAllow};

    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .execution_policy = policy,
         .plan_mode = true,
         .approval_handler = RecordingHandler(prompts, [](const auto&) {
           return ToolApprovalDecision{
               .kind = ToolApprovalDecisionKind::kAcceptForSession};
         })}};

    // Pre-existing session grants must not bypass Plan Mode ceiling.
    pipe.AddSessionGrants(std::array{
        SessionGrant{.kind = SessionGrantKind::kWorkspaceEdits},
        SessionGrant{.kind = SessionGrantKind::kBash},
    });

    // Planning tool names (not yet built-in, registered dynamically for gate
    // check) remain allowed in Plan Mode.
    for (const char* name : {"update_todo", "propose_plan", "ask_user"}) {
      REQUIRE(pipe
                  .RegisterTool(DynamicTool{
                      .schema = {.name = name,
                                 .description = "planning tool",
                                 .parameters_json = R"({"type":"object"})"},
                      .exposure = ToolExposure::kModelOnly,
                      .read_only = false,
                      .start =
                          [](const ToolCallRequest&,
                             DynamicTool::CompletionCallback cb) {
                            cb(DynamicToolResult{.content = "planned"});
                            return AsyncOp{};
                          },
                  })
                  .has_value());
    }

    // Read-only built-ins and planning tools succeed without prompting.
    auto reads = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("r1", "read", R"({"path":"file.txt"})"),
             EpReq("g1", "grep", R"({"pattern":"alpha"})"),
             EpReq("f1", "find", R"({"pattern":"*.txt"})"),
             EpReq("l1", "ls", R"({})"), EpReq("p1", "update_todo", R"({})"),
             EpReq("p2", "propose_plan", R"({})"),
             EpReq("p3", "ask_user", R"({})")});
    REQUIRE(reads.size() == 7U);
    for (const auto& out : reads) {
      CHECK(out.success);
    }
    CHECK(prompts.empty());

    // write and edit hard-deny with structured plan_mode_deny even under
    // FullAccess + workspace edit grant + tool_rules["write"] = allow.
    auto writes = ExecuteBatchSync(
        loop, pipe,
        Reqs{
            EpReq("w1", "write", R"({"path":"new.txt","content":"nope"})"),
            EpReq(
                "e1", "edit",
                R"({"path":"file.txt","edits":[{"old_text":"alpha","new_text":"x"}]})")});
    REQUIRE(writes.size() == 2U);
    for (const auto& out : writes) {
      CHECK_FALSE(out.success);
      CHECK(out.error.code == ErrorCode::kPermissionDenied);
      REQUIRE(out.structured_json.has_value());
      auto doc = pike::json::ParseDoc(*out.structured_json);
      REQUIRE(doc.has_value());
      CHECK(doc->Root().GetString("decision") == "denied");
      CHECK(doc->Root().GetString("reason") == "plan_mode_deny");
    }
    CHECK_FALSE(PathExists(ws.Path() + "/new.txt"));
    CHECK(prompts.empty());

    // bash downgrades to mandatory ask even under FullAccess + kBash grant,
    // and MUST NOT propose a misleading kBash session grant in Plan Mode.
    auto b1 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("b1", "bash", R"({"command":"echo one"})")});
    REQUIRE(b1.size() == 1U);
    CHECK(b1[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kBash);
    CHECK(prompts[0].proposed_session_grants.empty());

    // A second bash call MUST still prompt even after kAcceptForSession.
    auto b2 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("b2", "bash", R"({"command":"echo two"})")});
    REQUIRE(b2.size() == 1U);
    CHECK(b2[0].success);
    REQUIRE(prompts.size() == 2U);
    CHECK(prompts[1].proposed_session_grants.empty());

    // Without an interaction handler, bash hard-denies in Plan Mode.
    pipe.SetApprovalHandler({});
    auto b3 = ExecuteBatchSync(
        loop, pipe, Reqs{EpReq("b3", "bash", R"({"command":"echo three"})")});
    REQUIRE(b3.size() == 1U);
    CHECK_FALSE(b3[0].success);
    CHECK(b3[0].error.code == ErrorCode::kPermissionDenied);

    // Turning Plan Mode off restores FullAccess behavior.
    pipe.SetPlanMode(false);
    auto w_after = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("w2", "write", R"({"path":"ok.txt","content":"yes"})")});
    REQUIRE(w_after.size() == 1U);
    CHECK(w_after[0].success);
    CHECK(ReadFile(ws.Path() + "/ok.txt") == "yes");
  }

  SUBCASE("outer codemode stays allowed while nested calls obey Plan Mode") {
    TempDir ws;
    WriteFile(ws.Path() + "/a.txt", "hello\n");
    WriteFile(ws.Path() + "/b.txt", "world\n");

    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .initial_active_tools = {"read", "write", "edit", "bash", "codemode"},
         .execution_policy = ExecutionPolicy::FullAccess(),
         .plan_mode = true,
         .approval_handler = RecordingHandler(prompts, [](const auto&) {
           return ToolApprovalDecision{.kind =
                                           ToolApprovalDecisionKind::kAccept};
         })}};

    // Nested read_many succeeds; nested write and edit_many hard-deny;
    // nested bash prompts for approval.
    const std::string script = R"js(
      const r = await tools.read_many({ paths: ["a.txt", "b.txt"] });
      let writeErr = "";
      try {
        await tools.write({ path: "nested.txt", content: "blocked" });
      } catch (e) {
        writeErr = String(e);
      }
      let editManyErr = "";
      try {
        await tools.edit_many({
          files: [{ path: "a.txt", edits: [{ old_text: "hello", new_text: "hi" }] }]
        });
      } catch (e) {
        editManyErr = String(e);
      }
      const b = await tools.bash({ command: "echo nested_ok" });
      console.log(JSON.stringify({
        readOk: !!r,
        writeDenied: writeErr.includes("Plan Mode"),
        editManyDenied: editManyErr.includes("Plan Mode"),
        bashRan: JSON.stringify(b).includes("nested_ok"),
      }));
    )js";

    auto cm = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("cm1", "codemode",
                   R"({"code":)" + pike::json::QuoteString(script) + "}")});
    REQUIRE(cm.size() == 1U);
    CHECK(cm[0].success);
    CHECK(cm[0].content.find(R"("readOk":true)") != std::string::npos);
    CHECK(cm[0].content.find(R"("writeDenied":true)") != std::string::npos);
    CHECK(cm[0].content.find(R"("editManyDenied":true)") != std::string::npos);
    CHECK(cm[0].content.find(R"("bashRan":true)") != std::string::npos);
    CHECK_FALSE(PathExists(ws.Path() + "/nested.txt"));
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].nested_in_codemode);
    CHECK(prompts[0].category == ToolCategory::kBash);
  }

  SUBCASE(
      "MCP tools allow readOnlyHint and resource tools, deny mutating unless "
      "exempted by allow_in_plan_mode") {
    TempDir ws;
    EventLoop loop;
    ExecutionPolicy policy = ExecutionPolicy::FullAccess();
    policy.mcp_server_rules["srv_exempt"].allow_in_plan_mode = true;
    policy.mcp_server_rules["srv_mixed"].tool_rules["allowed_mut"] =
        ToolPolicyRule{std::nullopt, /*allow_plan_mode=*/true};
    policy.tool_rules["mcp__srv_top__exempt_tool"] =
        ToolPolicyRule{std::nullopt, /*allow_plan_mode=*/true};

    ToolPipeline pipe{loop,
                      {.workspace_root = ws.Path(),
                       .execution_policy = policy,
                       .plan_mode = true}};

    auto reg_mcp = [&](std::string srv, std::string raw, bool read_only,
                       ToolExposure exp = ToolExposure::kDirect) {
      std::string qname = "mcp__" + srv + "__" + raw;
      REQUIRE(pipe
                  .RegisterTool(DynamicTool{
                      .schema = {.name = qname,
                                 .description = "mcp",
                                 .parameters_json = R"({"type":"object"})"},
                      .exposure = exp,
                      .mcp_server = srv,
                      .mcp_tool_name = raw,
                      .read_only = read_only,
                      .start =
                          [](const ToolCallRequest&,
                             DynamicTool::CompletionCallback cb) {
                            cb(DynamicToolResult{.content = "ok"});
                            return AsyncOp{};
                          },
                  })
                  .has_value());
    };

    reg_mcp("srv_default", "ro_tool", /*read_only=*/true);
    reg_mcp("srv_default", "mut_tool", /*read_only=*/false);
    reg_mcp("srv_default", "def_mut", /*read_only=*/false,
            ToolExposure::kDeferred);
    reg_mcp("srv_exempt", "mut_tool", /*read_only=*/false);
    reg_mcp("srv_mixed", "allowed_mut", /*read_only=*/false);
    reg_mcp("srv_mixed", "blocked_mut", /*read_only=*/false);
    reg_mcp("srv_top", "exempt_tool", /*read_only=*/false);

    // Built-in MCP resource tool (read_mcp_resource) is always read-only.
    REQUIRE(pipe
                .RegisterTool(DynamicTool{
                    .schema = {.name = "read_mcp_resource",
                               .description = "resource",
                               .parameters_json = R"({"type":"object"})"},
                    .exposure = ToolExposure::kDirect,
                    .read_only = false,
                    .start =
                        [](const ToolCallRequest&,
                           DynamicTool::CompletionCallback cb) {
                          cb(DynamicToolResult{.content = "res"});
                          return AsyncOp{};
                        },
                })
                .has_value());

    auto res = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("m1", "mcp__srv_default__ro_tool", "{}"),
             EpReq("m2", "read_mcp_resource", "{}"),
             EpReq("m3", "mcp__srv_default__mut_tool", "{}"),
             EpReq("m4", "tool_call",
                   R"({"name":"mcp__srv_default__def_mut","arguments":{}})"),
             EpReq("m5", "mcp__srv_exempt__mut_tool", "{}"),
             EpReq("m6", "mcp__srv_mixed__allowed_mut", "{}"),
             EpReq("m7", "mcp__srv_mixed__blocked_mut", "{}"),
             EpReq("m8", "mcp__srv_top__exempt_tool", "{}")});
    REQUIRE(res.size() == 8U);
    CHECK(res[0].success);        // readOnlyHint == true
    CHECK(res[1].success);        // built-in MCP resource tool
    CHECK_FALSE(res[2].success);  // mutating default denied
    CHECK_FALSE(res[3].success);  // deferred mutating via tool_call denied
    CHECK(res[4].success);        // server-level allow_in_plan_mode
    CHECK(res[5].success);        // server tool_rules allow_in_plan_mode
    CHECK_FALSE(res[6].success);  // non-exempt sibling on srv_mixed denied
    CHECK(res[7].success);        // top-level tool_rules allow_in_plan_mode
  }

  SUBCASE(
      "ExecutionPolicySpec decodes string or object tool_rules and "
      "allow_in_plan_mode while preserving M1 string encoding") {
    const std::string raw = R"({
      "preset": "full_access",
      "mcp_server_rules": {
        "t3-code": {
          "mutating": "allow",
          "allow_in_plan_mode": true,
          "tool_rules": {
            "plain_tool": "ask",
            "exempt_only": { "allow_in_plan_mode": true },
            "both": { "disposition": "deny", "allow_in_plan_mode": true }
          }
        }
      },
      "tool_rules": {
        "read": "ask",
        "mcp__x__y": { "disposition": "allow", "allow_in_plan_mode": true }
      }
    })";
    pike::frontend::ExecutionPolicySpec spec{};
    REQUIRE(pike::json::FromJsonString(raw, spec).has_value());

    auto decoded = pike::frontend::DecodeExecutionPolicySpec(spec);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded->mcp_server_rules.contains("t3-code"));
    const auto& srv = decoded->mcp_server_rules.at("t3-code");
    CHECK(srv.allow_in_plan_mode);
    CHECK(srv.tool_rules.at("plain_tool") ==
          ToolPolicyRule{PolicyDisposition::kAsk, false});
    CHECK(srv.tool_rules.at("exempt_only") ==
          ToolPolicyRule{std::nullopt, true});
    CHECK(srv.tool_rules.at("both") ==
          ToolPolicyRule{PolicyDisposition::kDeny, true});
    CHECK(decoded->tool_rules.at("read") ==
          ToolPolicyRule{PolicyDisposition::kAsk, false});
    CHECK(decoded->tool_rules.at("mcp__x__y") ==
          ToolPolicyRule{PolicyDisposition::kAllow, true});

    // Re-encode and verify plain rules stay plain strings (M1 wire compat).
    const auto reencoded = pike::frontend::EncodeExecutionPolicySpec(*decoded);
    const std::string wire = pike::json::ToJsonString(reencoded);
    auto re_doc = pike::json::ParseDoc(wire);
    REQUIRE(re_doc.has_value());
    CHECK(re_doc->Root().Find("tool_rules").Find("read").IsString());
    CHECK(re_doc->Root().Find("tool_rules").GetString("read") == "ask");
    CHECK(re_doc->Root().Find("tool_rules").Find("mcp__x__y").IsObject());
    CHECK(re_doc->Root()
              .Find("tool_rules")
              .Find("mcp__x__y")
              .GetBool("allow_in_plan_mode") == true);
    CHECK(re_doc->Root()
              .Find("mcp_server_rules")
              .Find("t3-code")
              .GetBool("allow_in_plan_mode") == true);
    CHECK(re_doc->Root()
              .Find("mcp_server_rules")
              .Find("t3-code")
              .Find("tool_rules")
              .Find("plain_tool")
              .IsString());
  }
}
