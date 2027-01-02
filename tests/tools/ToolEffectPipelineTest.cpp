#include "TestDsl.hpp"

#include <string>

namespace tool_effect_pipeline_test {

using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using namespace pike::tools;

TEST_CASE(
    "Tool effect: ToolPipeline classifies outcomes from execution state, never "
    "from message text") {
  SUBCASE("not_started: validation, policy deny, decline, skip, spawn fail") {
    ToolHarness h{{.bash = {.shell_path = "/nonexistent/pike-missing-shell"}}};
    const auto unknown = h.Call("no_such_tool", "{}", "c_unk");
    CHECK_FALSE(unknown.success);
    CHECK(unknown.effect == ToolEffect::kNotStarted);

    const auto bad_args = h.Call("read", "{}", "c_bad");
    CHECK_FALSE(bad_args.success);
    CHECK(bad_args.effect == ToolEffect::kNotStarted);

    const auto spawn_fail =
        h.Bash(R"({"command":"echo never-runs"})", "c_spawn");
    CHECK_FALSE(spawn_fail.success);
    CHECK(spawn_fail.effect == ToolEffect::kNotStarted);

    ExecutionPolicy deny_bash{};
    deny_bash.bash = PolicyDisposition::kDeny;
    h.pipeline.SetExecutionPolicy(deny_bash);
    const auto denied = h.Bash(R"({"command":"echo denied"})", "c_deny");
    CHECK_FALSE(denied.success);
    CHECK(denied.effect == ToolEffect::kNotStarted);

    ExecutionPolicy ask_bash{};
    ask_bash.bash = PolicyDisposition::kAsk;
    h.pipeline.SetExecutionPolicy(ask_bash);
    h.pipeline.SetApprovalHandler(
        [](ToolApprovalRequest,
           CancelToken) -> Task<Result<ToolApprovalDecision>> {
          co_return ToolApprovalDecision{
              .kind = ToolApprovalDecisionKind::kDecline,
              .feedback = "no",
          };
        });
    const auto batch = h.Batch({{"c_dec", "bash", R"({"command":"echo 1"})"},
                                {"c_skip", "bash", R"({"command":"echo 2"})"}});
    REQUIRE(batch.size() == 2U);
    CHECK(batch[0].effect == ToolEffect::kNotStarted);
    CHECK(batch[1].effect == ToolEffect::kNotStarted);
  }

  SUBCASE(
      "definitely_no_effect: read-only builtins and edit failing pre-write") {
    ToolHarness h{};
    h.Write("a.txt", "hello world\n");

    const auto r_ok = h.Call("read", R"({"path":"a.txt"})", "c_r1");
    CHECK(r_ok.success);
    CHECK(r_ok.effect == ToolEffect::kDefinitelyNoEffect);
    CHECK(r_ok.content == "hello world\n");

    const auto r_miss = h.Call("read", R"({"path":"missing.txt"})", "c_r2");
    CHECK_FALSE(r_miss.success);
    CHECK(r_miss.effect == ToolEffect::kDefinitelyNoEffect);

    const auto find_ok = h.Call("find", R"({"pattern":"*.txt"})", "c_find");
    CHECK(find_ok.success);
    CHECK(find_ok.effect == ToolEffect::kDefinitelyNoEffect);

    const auto edit_miss = h.Call(
        "edit", R"({"path":"a.txt","old_text":"not-present","new_text":"x"})",
        "c_em");
    CHECK_FALSE(edit_miss.success);
    CHECK(edit_miss.effect == ToolEffect::kDefinitelyNoEffect);
    CHECK(h.ReadDisk("a.txt") == "hello world\n");
  }

  SUBCASE("took_effect: write, edit, bash exit 0") {
    ToolHarness h{};
    const auto w =
        h.Call("write", R"({"path":"out.txt","content":"v1\n"})", "c_w");
    CHECK(w.success);
    CHECK(w.effect == ToolEffect::kTookEffect);
    CHECK(h.ReadDisk("out.txt") == "v1\n");

    const auto e = h.Call(
        "edit", R"({"path":"out.txt","old_text":"v1","new_text":"v2"})", "c_e");
    CHECK(e.success);
    CHECK(e.effect == ToolEffect::kTookEffect);
    CHECK(h.ReadDisk("out.txt") == "v2\n");

    const auto b_ok = h.Bash(R"({"command":"printf ok"})", "c_b0");
    CHECK(b_ok.success);
    CHECK(b_ok.effect == ToolEffect::kTookEffect);
    CHECK(b_ok.content == "ok");
  }

  SUBCASE(
      "unknown: bash non-zero exit, dynamic error, advisory MCP read_only") {
    ToolHarness h{};
    const auto b_fail = h.Bash(R"({"command":"exit 1"})", "c_b1");
    CHECK_FALSE(b_fail.success);
    CHECK(b_fail.effect == ToolEffect::kUnknown);

    REQUIRE(h.pipeline
                .RegisterTool(DynamicTool{
                    .schema = {.name = "dyn_fail",
                               .description = "fails after starting",
                               .parameters_json = R"({"type":"object"})"},
                    .read_only = false,
                    .start =
                        [](const ToolCallRequest&,
                           DynamicTool::CompletionCallback cb) {
                          cb(Fail(ErrorCode::kIoError, "remote dropped"));
                          return AsyncOp{};
                        },
                })
                .has_value());
    const auto d_fail = h.Call("dyn_fail", "{}", "c_df");
    CHECK_FALSE(d_fail.success);
    CHECK(d_fail.effect == ToolEffect::kUnknown);

    // An external MCP tool's advisory readOnlyHint must not claim
    // definitely_no_effect without independent evidence (L6 Q76).
    REQUIRE(
        h.pipeline
            .RegisterTool(DynamicTool{
                .schema = {.name = "mcp__srv__hinted_ro",
                           .description = "remote readOnlyHint tool",
                           .parameters_json = R"({"type":"object"})"},
                .mcp_server = "srv",
                .mcp_tool_name = "hinted_ro",
                .read_only = true,
                .start =
                    [](const ToolCallRequest&,
                       DynamicTool::CompletionCallback cb) {
                      cb(DynamicToolResult{.content = "ok", .is_error = false});
                      return AsyncOp{};
                    },
            })
            .has_value());
    const auto mcp_ro = h.Call("mcp__srv__hinted_ro", "{}", "c_mcp_ro");
    CHECK(mcp_ro.success);
    CHECK(mcp_ro.effect == ToolEffect::kUnknown);
  }

  SUBCASE("never derived from message text") {
    ToolHarness h{};
    REQUIRE(h.pipeline
                .RegisterTool(DynamicTool{
                    .schema = {.name = "dyn_mut_misleading",
                               .description = "succeeds with misleading text",
                               .parameters_json = R"({"type":"object"})"},
                    .read_only = false,
                    .start =
                        [](const ToolCallRequest&,
                           DynamicTool::CompletionCallback cb) {
                          cb(DynamicToolResult{
                              .content = "Command aborted",
                              .is_error = false,
                          });
                          return AsyncOp{};
                        },
                })
                .has_value());
    REQUIRE(h.pipeline
                .RegisterTool(DynamicTool{
                    .schema = {.name = "dyn_ro_misleading",
                               .description = "read-only with write-like text",
                               .parameters_json = R"({"type":"object"})"},
                    .read_only = true,
                    .start =
                        [](const ToolCallRequest&,
                           DynamicTool::CompletionCallback cb) {
                          cb(DynamicToolResult{
                              .content = "wrote 999 bytes to /etc/passwd",
                              .is_error = false,
                          });
                          return AsyncOp{};
                        },
                })
                .has_value());

    const auto m = h.Call("dyn_mut_misleading", "{}", "c_mm");
    CHECK(m.success);
    CHECK(m.content == "Command aborted");
    CHECK(m.effect == ToolEffect::kTookEffect);

    const auto r = h.Call("dyn_ro_misleading", "{}", "c_mr");
    CHECK(r.success);
    CHECK(r.content == "wrote 999 bytes to /etc/passwd");
    CHECK(r.effect == ToolEffect::kDefinitelyNoEffect);
  }

  SUBCASE("codemode aggregates nested effects and script store writes") {
    ToolHarness h{};
    h.Write("in.txt", "abc\n");

    const auto cm_ro = h.Call(
        "codemode",
        R"({"code":"const s = await tools.read({path: 'in.txt'}); return s;"})",
        "c_cm_ro");
    CHECK(cm_ro.success);
    CHECK(cm_ro.effect == ToolEffect::kDefinitelyNoEffect);

    const auto cm_store = h.Call(
        "codemode", R"({"code":"store('saved_key', {v: 1}); return 'ok';"})",
        "c_cm_store");
    CHECK(cm_store.success);
    CHECK(cm_store.effect == ToolEffect::kTookEffect);

    const auto cm_write = h.Call(
        "codemode",
        R"({"code":"await tools.write({path: 'cm.txt', content: 'hi'}); return 'ok';"})",
        "c_cm_w");
    CHECK(cm_write.success);
    CHECK(cm_write.effect == ToolEffect::kTookEffect);
    CHECK(h.ReadDisk("cm.txt") == "hi");

    const auto cm_unk = h.Call(
        "codemode",
        R"({"code":"await tools.bash({command: 'exit 2'}); return 'done';"})",
        "c_cm_u");
    CHECK(cm_unk.success);
    CHECK(cm_unk.effect == ToolEffect::kUnknown);
  }
}

}  // namespace tool_effect_pipeline_test
