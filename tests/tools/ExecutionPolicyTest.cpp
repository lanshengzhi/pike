#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <functional>
#include <optional>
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

enum class ExternalChange : std::uint8_t { kReplace, kRemove, kExtend };

std::optional<std::string> CheckApprovalSequence(
    bool initially_present, const std::vector<ExternalChange>& changes) {
  TempDir ws;
  const std::string path = ws.Path() + "/target.txt";
  const std::string replacement = ws.Path() + "/replacement";
  std::string bytes = initially_present ? "original" : "";
  // Keep the original inode alive across unlink and recreation.
  if (initially_present &&
      (!TryWriteFile(path, bytes) ||
       ::link(path.c_str(), (ws.Path() + "/original").c_str()) != 0)) {
    return "setup failed";
  }

  EventLoop loop;
  std::vector<ToolApprovalRequest> prompts;
  bool changed = false;
  bool io_failed = false;
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .execution_policy = ExecutionPolicy::ApprovalRequired(),
       .approval_handler = RecordingHandler(prompts, [&](const auto&) {
         for (const auto change : changes) {
           switch (change) {
             case ExternalChange::kReplace:
               bytes = "original";
               io_failed = !TryWriteFile(replacement, bytes) ||
                           ::rename(replacement.c_str(), path.c_str()) != 0;
               break;
             case ExternalChange::kRemove:
               if (bytes.empty()) continue;
               io_failed = ::unlink(path.c_str()) != 0;
               bytes.clear();
               break;
             case ExternalChange::kExtend:
               bytes += "more";
               io_failed = !TryWriteFile(path, bytes);
               break;
           }
           changed = true;
           if (io_failed) break;
         }
         return ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept};
       })}};
  const auto results = ExecuteBatchSync(
      loop, pipe,
      Reqs{EpReq("w", "write", R"({"path":"target.txt","content":"pike"})")});
  if (io_failed || prompts.size() != 1U || results.size() != 1U) {
    return "approval scenario failed";
  }
  // A missing target may be created if it is still absent. An existing
  // target must survive the entire approval without any external change.
  const bool publish = initially_present ? !changed : bytes.empty();
  if (results[0].success != publish ||
      results[0].effect != (publish ? ai::ToolEffect::kTookEffect
                                    : ai::ToolEffect::kDefinitelyNoEffect)) {
    return "wrong publication result";
  }
  if (ReadFileOrEmpty(path) != (publish ? "pike" : bytes)) {
    return "wrong final file content";
  }
  if (!publish && bytes.empty() && PathExists(path)) {
    return "expected missing file, found empty file";
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("Property: publication respects changes during Tool Approval") {
  using namespace pike::test::property;
  const std::vector alphabet{ExternalChange::kReplace, ExternalChange::kRemove,
                             ExternalChange::kExtend};
  for (const bool initially_present : {false, true}) {
    CAPTURE(initially_present);
    const Property<ExternalChange> property{
        .generate =
            [](Rng& rng) { return static_cast<ExternalChange>(rng.Below(3U)); },
        .run =
            [initially_present](const auto& changes) {
              return CheckApprovalSequence(initially_present, changes);
            },
        .print = [](ExternalChange change) -> std::string {
          switch (change) {
            case ExternalChange::kReplace:
              return "replace";
            case ExternalChange::kRemove:
              return "remove";
            case ExternalChange::kExtend:
              return "extend";
          }
          return "unknown";
        }};
    Check(property, Budget{.runs = 24, .max_ops = 8});
    CheckExhaustive(property, alphabet, Bound{.depth = 3});
  }
}

TEST_CASE("Tool Approval binds each write to the authorized file version") {
  TempDir ws;
  const std::string path = ws.Path() + "/target.txt";
  const std::string sibling = ws.Path() + "/sibling.txt";
  WriteFile(sibling, "original");
  auto call = EpReq("w", "write", R"({"path":"target.txt","content":"pike"})");
  std::function<void()> change;
  bool direct_call = true;
  SUBCASE("size") {
    WriteFile(path, "original");
    change = [&] { WriteFile(path, "longer external content"); };
  }
  SUBCASE("mtime") {
    WriteFile(path, "original");
    change = [&] {
      const timespec times[]{{0, UTIME_OMIT}, {1, 0}};
      REQUIRE(::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0);
    };
  }
  SUBCASE("identity") {
    WriteFile(path, "original");
    WriteFile(ws.Path() + "/replacement", "external");
    change = [&] {
      REQUIRE(::rename((ws.Path() + "/replacement").c_str(), path.c_str()) ==
              0);
    };
  }
  SUBCASE("creation") {
    change = [&] { WriteFile(path, "external"); };
  }
  SUBCASE("edit still matches original text") {
    WriteFile(path, "original");
    call = EpReq(
        "e", "edit",
        R"({"path":"target.txt","old_text":"original","new_text":"pike"})");
    change = [&] { WriteFile(path, "original plus external content"); };
  }
  SUBCASE("edit_many validates all entries before publishing") {
    WriteFile(path, "original");
    const std::string code =
        "return await "
        "tools.edit_many({files:[{path:'sibling.txt',content:'pike'},"
        "{path:'target.txt',content:'pike'}]})";
    call = EpReq("m", "codemode",
                 R"({"code":)" + pike::json::QuoteString(code) + "}");
    direct_call = false;
    change = [&] { WriteFile(path, "external changes"); };
  }

  EventLoop loop;
  std::vector<ToolApprovalRequest> prompts;
  std::string external;
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .selection = {.cli_tools = std::vector<std::string>{"+codemode"}},
       .execution_policy = ExecutionPolicy::ApprovalRequired(),
       .approval_handler = RecordingHandler(prompts, [&](const auto&) {
         change();
         external = ReadFileOrEmpty(path);
         return ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept};
       })}};
  const auto results = ExecuteBatchSync(loop, pipe, Reqs{call});
  REQUIRE(prompts.size() == 1U);
  REQUIRE(results.size() == 1U);
  CHECK_FALSE(results[0].success);
  if (direct_call) {
    CHECK(results[0].error.code == ErrorCode::kInvalidArgument);
    CHECK(results[0].effect == ai::ToolEffect::kDefinitelyNoEffect);
  }
  CHECK(ReadFile(path) == external);
  CHECK(ReadFile(sibling) == "original");
}

TEST_CASE("An edit target removed during approval is not recreated") {
  TempDir ws;
  const std::string path = ws.Path() + "/target.txt";
  WriteFile(path, "original");

  EventLoop loop;
  std::vector<ToolApprovalRequest> prompts;
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .execution_policy = ExecutionPolicy::ApprovalRequired(),
       .approval_handler = RecordingHandler(prompts, [&](const auto&) {
         REQUIRE(::unlink(path.c_str()) == 0);
         return ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept};
       })}};
  const auto results = ExecuteBatchSync(
      loop, pipe,
      Reqs{EpReq(
          "e", "edit",
          R"({"path":"target.txt","old_text":"original","new_text":"pike"})")});
  REQUIRE(prompts.size() == 1U);
  REQUIRE(results.size() == 1U);
  CHECK_FALSE(results[0].success);
  CHECK(results[0].error.code == ErrorCode::kNotFound);
  CHECK(results[0].effect == ai::ToolEffect::kDefinitelyNoEffect);
  CHECK_FALSE(PathExists(path));
}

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
  pipe.ReloadDefaultTools(std::vector<std::string>{"+tool_call"});

  // tool_search ALWAYS auto-allows even when all categories deny.
  auto ts = ExecuteBatchSync(
      loop, pipe, Reqs{EpReq("ts1", "tool_search", R"({"query":"tasks"})")});
  REQUIRE(ts.size() == 1U);
  CHECK(ts[0].success);
  CHECK(prompts.empty());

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

  SUBCASE("an allow rule skips the prompt even outside the workspace") {
    TempDir ws, outside;
    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;
    ExecutionPolicy allow_write = ExecutionPolicy::ApprovalRequired();
    allow_write.tool_rules["write"] = ToolPolicyRule{PolicyDisposition::kAllow};
    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .execution_policy = allow_write,
         .approval_handler = RecordingHandler(prompts, [](const auto&) {
           return ToolApprovalDecision{.kind =
                                           ToolApprovalDecisionKind::kAccept};
         })}};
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
  }

  SUBCASE(
      "extra_read_roots allows reads as read_workspace while writes stay "
      "edit_outside_workspace") {
    TempDir ws, ro_dir, outside;
    WriteFile(ro_dir.Path() + "/att.txt", "attachment body\n");
    WriteFile(outside.Path() + "/secret.txt", "secret\n");
    REQUIRE(::symlink((outside.Path() + "/secret.txt").c_str(),
                      (ro_dir.Path() + "/escape.txt").c_str()) == 0);

    EventLoop loop;
    std::vector<ToolApprovalRequest> prompts;

    ExecutionPolicy policy =
        ExecutionPolicy::AutoAcceptEdits({}, {ro_dir.Path()});
    // JSON round-trip preserves `extra_read_roots`.
    const std::string encoded = pike::json::ToJsonString(policy);
    ExecutionPolicy decoded{};
    REQUIRE(pike::json::FromJsonString(encoded, decoded).has_value());
    CHECK(decoded.extra_read_roots == std::vector<std::string>{ro_dir.Path()});
    CHECK(decoded == policy);

    ToolPipeline pipe{
        loop,
        {.workspace_root = ws.Path(),
         .selection = {.cli_tools = std::vector<std::string>{"+ls"}},
         .execution_policy = policy,
         .approval_handler = RecordingHandler(prompts, [](const auto&) {
           return ToolApprovalDecision{.kind =
                                           ToolApprovalDecisionKind::kAccept};
         })}};

    // read / ls / grep / find inside extra_read_roots auto-allow without
    // prompting (evaluated as read_workspace).
    auto r_ro = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("r_ro", "read",
                   R"({"path":)" +
                       pike::json::QuoteString(ro_dir.Path() + "/att.txt") +
                       "}")});
    REQUIRE(r_ro.size() == 1U);
    CHECK(r_ro[0].success);
    CHECK(prompts.empty());

    auto ls_ro = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq(
            "ls_ro", "ls",
            R"({"path":)" + pike::json::QuoteString(ro_dir.Path()) + "}")});
    REQUIRE(ls_ro.size() == 1U);
    CHECK(ls_ro[0].success);
    CHECK(prompts.empty());

    // Write and edit targeting paths ONLY in extra_read_roots MUST still
    // evaluate as edit_outside_workspace (prompting even in AutoAcceptEdits!).
    auto w_ro = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("w_ro", "write",
                   R"({"path":)" +
                       pike::json::QuoteString(ro_dir.Path() + "/new.txt") +
                       R"(,"content":"blocked"})")});
    REQUIRE(w_ro.size() == 1U);
    CHECK(w_ro[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kEditOutsideWorkspace);
    CHECK_FALSE(prompts[0].outside_root_paths.empty());

    prompts.clear();
    auto e_ro = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq(
            "e_ro", "edit",
            R"({"path":)" +
                pike::json::QuoteString(ro_dir.Path() + "/att.txt") +
                R"(,"edits":[{"old_text":"attachment","new_text":"mutated"}]})")});
    REQUIRE(e_ro.size() == 1U);
    CHECK(e_ro[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kEditOutsideWorkspace);

    // Symlink inside extra_read_roots pointing outside fails closed as
    // read_outside_workspace.
    prompts.clear();
    auto esc = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("esc", "read",
                   R"({"path":)" +
                       pike::json::QuoteString(ro_dir.Path() + "/escape.txt") +
                       "}")});
    REQUIRE(esc.size() == 1U);
    CHECK(esc[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kReadOutsideWorkspace);

    // When read_workspace == kAsk, reads in extra_read_roots classify as
    // kReadWorkspace (with no outside_root_paths).
    prompts.clear();
    policy.read_workspace = PolicyDisposition::kAsk;
    pipe.SetExecutionPolicy(policy);
    auto r_ask = ExecuteBatchSync(
        loop, pipe,
        Reqs{EpReq("r_ask", "read",
                   R"({"path":)" +
                       pike::json::QuoteString(ro_dir.Path() + "/att.txt") +
                       "}")});
    REQUIRE(r_ask.size() == 1U);
    CHECK(r_ask[0].success);
    REQUIRE(prompts.size() == 1U);
    CHECK(prompts[0].category == ToolCategory::kReadWorkspace);
    CHECK(prompts[0].outside_root_paths.empty());
  }
}
