#include "TestDsl.hpp"
#include "ToolsTestHelpers.hpp"
#include "pike/support/Utf8.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <set>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using Phase = ToolPipeline::ExecutionPhase;
using TEP = ToolErrorPresentation;
using Reqs = std::vector<ToolCallRequest>;

struct ScopedChildSubreaper {
  int prev{0};
  ScopedChildSubreaper() {
    REQUIRE(::prctl(PR_GET_CHILD_SUBREAPER, &prev, 0L, 0L, 0L) == 0);
    REQUIRE(::prctl(PR_SET_CHILD_SUBREAPER, 1L, 0L, 0L, 0L) == 0);
  }
  ~ScopedChildSubreaper() {
    CHECK(::prctl(PR_SET_CHILD_SUBREAPER, static_cast<long>(prev), 0L, 0L,
                  0L) == 0);
  }
  ScopedChildSubreaper(const ScopedChildSubreaper&) = delete;
  ScopedChildSubreaper& operator=(const ScopedChildSubreaper&) = delete;
};

ToolCallRequest Req(std::string id, std::string name, std::string args = "{}") {
  return {.id = std::move(id),
          .name = std::move(name),
          .arguments = std::move(args)};
}
void CheckMode(const std::string& p, mode_t mode) {
  struct stat st{};
  REQUIRE(::stat(p.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == mode);
}

void CheckSwapToctou(std::string_view tool, std::string_view fn,
                     std::string_view in_s, std::string_view out_s,
                     std::string_view args) {
  TempDir ws, outside;
  EventLoop loop;
  const std::string inside = ws.Path() + "/" + std::string{fn},
                    secret = outside.Path() + "/secret.txt";
  WriteFile(inside, in_s);
  WriteFile(secret, out_s);
  bool swapped = false;
  ToolPipeline pipe{loop,
                    {.workspace_root = ws.Path(),
                     .observer = [&](const ToolCallRequest& c, Phase p) {
                       if (c.id == "swap" && p == Phase::kStarted && !swapped) {
                         swapped =
                             ::unlink(inside.c_str()) == 0 &&
                             ::symlink(secret.c_str(), inside.c_str()) == 0;
                       }
                     }}};
  const auto out = ExecuteBatchSync(
      loop, pipe, Reqs{Req("swap", std::string{tool}, std::string{args})});
  REQUIRE(swapped);
  REQUIRE(out.size() == 1U);
  CheckFail(out[0], ErrorCode::kInvalidArgument);
  CHECK(ReadFile(secret) == out_s);
}

}  // namespace

TEST_CASE("ToolPipeline: validation, selection, schemas, and workspace paths") {
  SUBCASE("validation errors, empty write, and batch isolation") {
    ToolHarness h;
    h.Write("keep.txt", "keep me\n");
    constexpr std::array<std::array<const char*, 3>, 12> cases{{
        {"unknown tool", "delete_everything", "{}"},
        {"legacy tool name", "read_file", R"({"path":"keep.txt"})"},
        {"malformed json", "read", R"({"path":)"},
        {"missing required path", "read", "{}"},
        {"wrong arg type", "write", R"({"path":"x.txt","content":42})"},
        {"unknown read key", "read", R"({"path":"keep.txt","truncate":true})"},
        {"legacy read key", "read", R"({"path":"keep.txt","line_offset":1})"},
        {"negative read limit", "read", R"({"path":"keep.txt","limit":-5})"},
        {"legacy bash timeout_ms", "bash",
         R"({"command":"true","timeout_ms":1000})"},
        {"edit unknown entry key", "edit",
         R"({"path":"keep.txt","edits":[{"old_text":"keep","new_text":"x","extra":1}]})"},
        {"edit empty array", "edit", R"({"path":"keep.txt","edits":[]})"},
        {"edit empty old_text", "edit",
         R"({"path":"keep.txt","edits":[{"old_text":"","new_text":"x"}]})"},
    }};
    for (const auto& [name, tool, args] : cases) {
      CAPTURE(name);
      CheckFail(h.Call(tool, args, name), ErrorCode::kToolValidationFailed);
    }
    CheckFail(h.Call("write", R"({"path":"keep.txt"})", "c_missing"),
              ErrorCode::kToolValidationFailed);
    CHECK(h.ReadDisk("keep.txt") == "keep me\n");
    CHECK(h.Call("write", R"({"path":"empty.txt","content":""})", "c_empty")
              .success);
    CHECK(h.ReadDisk("empty.txt").empty());
    const auto b = h.Batch(
        {Req("bad", "nope"), Req("ok", "read", R"({"path":"keep.txt"})")});
    REQUIRE(b.size() == 2);
    CHECK_FALSE(b[0].success);
    CHECK(b[1].success);
  }

  SUBCASE("selection modifiers and published schemas") {
    using S = std::vector<std::string>;
    ToolHarness h{{.selection = {.settings_default_tools =
                                     S{"+mcp__extra__ping", "-write"}}}};
    h.Register(MakeStaticDynamicTool("mcp__extra__ping", "pong",
                                     ToolExposure::kDeferred));

    for (std::string_view on : {"read", "edit", "bash", "grep", "find"}) {
      CAPTURE(on);
      CHECK(h.HasActive(on));
    }
    for (std::string_view off : {"write", "tool_search", "mcp__extra__ping"}) {
      CAPTURE(off);
      CHECK_FALSE(h.HasActive(off));
    }
    ToolHarness configured{{.selection = {.settings_default_tools =
                                              S{"read", "bash", "edit", "write",
                                                "+grep", "-write"}}}};
    CHECK(configured.pipeline.ActiveToolNames() ==
          S{"read", "bash", "edit", "grep"});
    ToolHarness empty{{.selection = {.settings_default_tools = S{}}}};
    CHECK(empty.pipeline.ActiveToolNames().empty());

    ToolHarness bg_default;
    const auto bg_scs = bg_default.pipeline.ToolSchemas();
    REQUIRE(bg_scs.size() == 7);
    std::set<std::string> bg_names;
    for (const auto& x : bg_scs) bg_names.insert(x.name);
    CHECK(bg_names == std::set<std::string>{"read", "bash", "edit", "write",
                                            "grep", "find", "codemode"});
    CHECK(bg_default.HasActive("codemode"));

    ToolHarness bg{{.selection = {.settings_default_tools = S{"-write"}}}};
    CHECK(bg.HasActive("read"));
    CHECK(bg.HasActive("grep"));
    CHECK(bg.HasActive("find"));
    CHECK_FALSE(bg.HasActive("write"));
    CHECK(bg.HasActive("codemode"));

    ToolHarness modified{
        {.selection = {.settings_default_tools = S{"-grep", "-find", "+ls"}}}};
    CHECK(modified.HasActive("read"));
    CHECK(modified.HasActive("ls"));
    CHECK_FALSE(modified.HasActive("grep"));
    CHECK_FALSE(modified.HasActive("find"));
    CHECK(modified.HasActive("codemode"));

    ToolHarness opt_out_cm{{.selection = {.cli_tools = S{"-codemode"}}}};
    CHECK_FALSE(opt_out_cm.HasActive("codemode"));
    CHECK(opt_out_cm.HasActive("read"));
    CHECK_FALSE(FindToolSchema(opt_out_cm.pipeline, "codemode").has_value());

    ToolHarness cfg_cm{
        {.selection = {.settings_default_tools = S{"+codemode"}}}};
    CHECK(cfg_cm.HasActive("codemode"));
    CHECK(cfg_cm.HasActive("read"));
    CHECK(cfg_cm.HasActive("find"));
    CHECK(FindToolSchema(cfg_cm.pipeline, "codemode").has_value());

    ToolHarness cfg_cm_explicit{
        {.selection = {.settings_default_tools =
                           S{"read", "bash", "codemode"}}}};
    CHECK(cfg_cm_explicit.pipeline.ActiveToolNames() ==
          S{"read", "bash", "codemode"});

    ToolHarness no_builtins{
        {.selection = {.no_builtin_tools = true,
                       .settings_default_tools = S{"+grep", "+find"}}}};
    CHECK(no_builtins.pipeline.ToolSchemas().empty());

    ToolHarness s;
    const auto scs = s.pipeline.ToolSchemas();
    REQUIRE(scs.size() == 7);
    std::set<std::string> names;
    for (const auto& x : scs) names.insert(x.name);
    CHECK(names == std::set<std::string>{"read", "bash", "edit", "write",
                                         "grep", "find", "codemode"});
    CHECK(s.HasActive("codemode"));
    CHECK(s.pipeline.HasTool("codemode"));
    CHECK(RequireField(ToolParameters(s.pipeline, "read"), "properties")
              .Contains("offset"));
    CHECK_FALSE(RequireField(ToolParameters(s.pipeline, "read"), "properties")
                    .Contains("line_offset"));
    CHECK(RequireField(ToolParameters(s.pipeline, "bash"), "properties")
              .Contains("timeout"));
    CHECK_FALSE(RequireField(ToolParameters(s.pipeline, "bash"), "properties")
                    .Contains("timeout_ms"));

    const auto edit = ToolParameters(s.pipeline, "edit");
    const auto& ep = RequireField(RequireField(edit, "properties"), "edits");
    const auto* item = &RequireField(ep, "items");
    if (const auto ref = item->GetString("$ref"))
      item = &RequireField(RequireField(edit, "$defs"),
                           ref->substr(std::string_view{"#/$defs/"}.size()));
    const auto& eip = RequireField(*item, "properties");
    CHECK(eip.Contains("old_text"));
    CHECK_FALSE(eip.Contains("oldText"));
    CheckHas(ep.GetString("description").value_or(""),
             "Each edit is matched against the original file, not "
             "incrementally.");

    // Verify canonical built-in prompt snippets, guidelines, and descriptions.
    CHECK(BuiltinToolPromptSnippet("bash") == "Execute bash commands");
    CHECK(BuiltinToolPromptSnippet("edit") ==
          "Make precise file edits with exact text replacement, including "
          "multiple disjoint edits in one call");
    CHECK(BuiltinToolPromptSnippet("grep") ==
          "Search file contents for patterns (respects .gitignore)");
    CHECK(BuiltinToolPromptSnippet("find") ==
          "Find files by glob pattern (respects .gitignore)");
    REQUIRE(BuiltinToolPromptGuidelines("read").size() == 3U);
    CHECK(BuiltinToolPromptGuidelines("read")[0] ==
          "Use read to examine files instead of cat or sed.");
    CHECK(BuiltinToolPromptGuidelines("read")[1] ==
          "Do not re-read a file solely to verify a successful edit or write.");
    CheckHas(BuiltinToolPromptGuidelines("read")[2], "anchored=true");
    REQUIRE(BuiltinToolPromptGuidelines("write").size() == 1U);
    CHECK(BuiltinToolPromptGuidelines("write")[0] ==
          "Use write only for new files or complete rewrites.");
    REQUIRE(BuiltinToolPromptGuidelines("edit").size() == 3U);
    CHECK(BuiltinToolPromptGuidelines("edit")[0] ==
          "Use edit for targeted changes. Batch changes to one file in a "
          "single call.");
    CheckHas(BuiltinToolPromptGuidelines("edit")[1], "edits[].old_text");
    CheckHas(BuiltinToolPromptGuidelines("edit")[2], "line_edits");
    REQUIRE(BuiltinToolPromptGuidelines("bash").size() == 1U);
    CHECK(BuiltinToolPromptGuidelines("bash")[0] ==
          "You can inspect PIKE_* environment variables for current model and "
          "session details.");
    REQUIRE(BuiltinToolPromptGuidelines("codemode").size() == 1U);
    CheckHas(BuiltinToolPromptGuidelines("codemode")[0],
             "parallel direct tool calls");
    CHECK(BuiltinToolPromptGuidelines("grep").empty());
    CHECK(BuiltinToolPromptGuidelines("unknown_tool").empty());

    CheckContainsAll(FindToolSchema(s.pipeline, "bash")->description,
                     {"300 lines", "12KB", "error clusters", "spill log",
                      "no default timeout"});
    CheckContainsAll(
        FindToolSchema(s.pipeline, "read")->description,
        {"Files >24KB", "500 lines", "20KB", "[Remaining symbols]"});
    CHECK(FindToolSchema(s.pipeline, "edit")->description ==
          "Edit a single file using either exact text replacement or "
          "snapshot-checked line_edits. Exact edits[].old_text must match "
          "a unique, non-overlapping region of the original file. "
          "line_edits replaces or deletes inclusive 1-based line ranges "
          "from the same snapshot returned by read anchored=true; an "
          "empty new_text deletes the range. The two modes are mutually "
          "exclusive. Merge nearby exact edits instead of emitting "
          "overlapping edits.");
    CHECK(FindToolSchema(s.pipeline, "write")->description ==
          "Write content to a file. Creates the file if it doesn't exist, "
          "overwrites if it does. Automatically creates parent directories.");

    ToolHarness ts_h{{.selection = {.cli_tools = S{"+tool_search"}}}};
    const auto ts_schema = FindToolSchema(ts_h.pipeline, "tool_search");
    REQUIRE(ts_schema.has_value());
    CHECK_FALSE(ts_schema->description.empty());

    for (std::string_view t : {"grep", "find", "ls", "tool_search"}) {
      CAPTURE(t);
      CHECK(s.pipeline.HasTool(t));
    }
    CHECK_FALSE(s.pipeline.HasTool("read_file"));

    s.pipeline.ReloadDefaultTools(S{"+ls"});
    const auto grep = ToolParameters(s.pipeline, "grep");
    const auto& gp = RequireField(grep, "properties");
    CHECK(gp.Contains("ignore_case"));
    CHECK(RequireField(gp, "limit").GetInt64("minimum") == 1);
    CHECK(RequireField(gp, "context").GetInt64("minimum") == 0);
    CHECK(grep.GetBool("additionalProperties") == false);
    for (const char* tool : {"find", "ls"}) {
      CAPTURE(tool);
      const auto sc = ToolParameters(s.pipeline, tool);
      CHECK(RequireField(RequireField(sc, "properties"), "limit")
                .GetInt64("minimum") == 1);
      CHECK(sc.GetBool("additionalProperties") == false);
    }
    CHECK(RequireArray(ToolParameters(s.pipeline, "ls"), "required").empty());
    CHECK(ep.GetInt64("minItems") == 1);
    CHECK(edit.GetBool("additionalProperties") == false);
    CHECK(item->GetBool("additionalProperties") == false);
  }

  SUBCASE("workspace updates, unconfined paths, tilde, and symlinks") {
    ToolHarness h;
    TempDir second, outside;
    h.Write("where.txt", "first\n");
    WriteFile(second.Path() + "/where.txt", "second\n");
    CheckHas(h.Read(R"({"path":"where.txt"})", "r1").content, "first\n");
    h.pipeline.UpdateWorkspaceRoot(second.Path());
    CHECK(h.pipeline.WorkspaceRoot() == second.Path());
    CheckHas(h.Read(R"({"path":"where.txt"})", "r2").content, "second\n");
    h.pipeline.UpdateWorkspaceRoot(second.Path() + "/missing");
    CheckFail(h.Read(R"({"path":"where.txt"})", "r3"),
              ErrorCode::kInvalidArgument);

    ToolHarness p;
    const std::string out_secret = outside.Path() + "/secret.txt";
    WriteFile(out_secret, "outside text\n");
    p.Write("ok.txt", "in\n");
    const std::string rel =
        "../" + outside.Path().substr(outside.Path().find_last_of('/') + 1) +
        "/secret.txt";
    CheckHas(p.Read(MakeReadArgs(rel), "rel").content, "outside text\n");
    CheckHas(p.Read(MakeReadArgs(out_secret), "abs").content, "outside text\n");
    CheckHas(p.Read(R"({"path":"@sub/../ok.txt"})", "at").content, "in\n");
    {
      const ScopedEnv home("HOME", outside.Path());
      const auto t = p.Read(R"({"path":"~/secret.txt"})", "tilde");
      CHECK(t.success);
      CheckHas(t.content, "outside text\n");
    }
    REQUIRE(::symlink(out_secret.c_str(), p.Path("link.txt").c_str()) == 0);
    REQUIRE(::symlink(outside.Path().c_str(), p.Path("linkdir").c_str()) == 0);
    REQUIRE(::symlink((outside.Path() + "/dangling_target.txt").c_str(),
                      p.Path("dangling.txt").c_str()) == 0);
    CHECK(
        p.Call(
             "edit",
             R"({"path":"link.txt","edits":[{"old_text":"outside","new_text":"sym"}]})",
             "e1")
            .success);
    CHECK(ReadFile(out_secret) == "sym text\n");
    struct stat st{};
    REQUIRE(::lstat(p.Path("link.txt").c_str(), &st) == 0);
    CHECK(S_ISLNK(st.st_mode));
    CHECK(
        p.Call(
             "edit",
             R"({"path":"linkdir/secret.txt","edits":[{"old_text":"sym","new_text":"dir"}]})",
             "e2")
            .success);
    CHECK(ReadFile(out_secret) == "dir text\n");
    CHECK(p.Call("write", R"({"path":"dangling.txt","content":"via link\n"})",
                 "w1")
              .success);
    CHECK(ReadFile(outside.Path() + "/dangling_target.txt") == "via link\n");
    REQUIRE(::lstat(p.Path("dangling.txt").c_str(), &st) == 0);
    CHECK(S_ISLNK(st.st_mode));
  }
}

TEST_CASE(
    "ToolPipeline: write & edit atomicity, modes, special files, TOCTOU") {
  SUBCASE("write parents, mode preservation, non-regular rejection, TOCTOU") {
    ToolHarness h;
    REQUIRE(h.Call("write",
                   R"({"path":"deep/nested/file.txt","content":"created\n"})",
                   "w1")
                .success);
    CHECK(h.ReadDisk("deep/nested/file.txt") == "created\n");
    const std::string sc = h.Path("run.sh");
    WriteFile(sc, "#!/bin/sh\necho old\n");
    REQUIRE(::chmod(sc.c_str(), 0755) == 0);
    REQUIRE(h.Call("write",
                   R"({"path":"run.sh","content":"#!/bin/sh\necho new\n"})",
                   "w2")
                .success);
    CheckMode(sc, 0755);
    std::error_code ec;
    std::set<std::filesystem::path> names;
    for (std::filesystem::directory_iterator it(h.workspace.Path(), ec), end;
         it != end; it.increment(ec)) {
      REQUIRE_FALSE(ec);
      names.insert(it->path().filename());
    }
    REQUIRE_FALSE(ec);
    CHECK(names == std::set<std::filesystem::path>{"deep", "run.sh"});

    const std::string fifo = h.Path("sink.fifo"), sock = h.Path("sock");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    UniqueFd rd(::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    REQUIRE(rd.Valid());
    REQUIRE(::mkdir(h.Path("dir").c_str(), 0755) == 0);
    UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(fd.Valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.c_str(), sock.size() + 1);
    REQUIRE(::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    for (const auto& [path, chk] : std::array<std::pair<const char*, bool>, 3>{
             {{"sink.fifo", true}, {"dir", false}, {"sock", true}}}) {
      CAPTURE(path);
      const auto o = h.Call(
          "write", std::string{R"({"path":")"} + path + R"(","content":"x"})",
          path);
      CHECK_FALSE(o.success);
      if (chk) CHECK(o.error.code == ErrorCode::kInvalidArgument);
    }

    TempDir ws;
    EventLoop loop;
    const std::string lfifo = ws.Path() + "/late.fifo";
    UniqueFd lrd;
    bool planted = false;
    ToolPipeline fp{loop,
                    {.workspace_root = ws.Path(),
                     .observer = [&](const ToolCallRequest& c, Phase p) {
                       if (c.id == "plant" && p == Phase::kStarted &&
                           !planted && ::mkfifo(lfifo.c_str(), 0644) == 0) {
                         lrd.Reset(::open(lfifo.c_str(),
                                          O_RDONLY | O_NONBLOCK | O_CLOEXEC));
                         planted = lrd.Valid();
                       }
                     }}};
    const auto po = ExecuteBatchSync(
        loop, fp,
        Reqs{Req("plant", "write",
                 R"({"path":"late.fifo","content":"pwned\n"})")});
    REQUIRE(planted);
    REQUIRE(po.size() == 1);
    CheckFail(po[0], ErrorCode::kInvalidArgument);
    CheckSwapToctou("write", "victim.txt", "inside\n", "outside\n",
                    R"({"path":"victim.txt","content":"pwned\n"})");
  }

  SUBCASE("edit multi-edit diff, mode, atomic failure, and TOCTOU") {
    ToolHarness h;
    std::string init;
    for (int i = 1; i <= 20; ++i) init += "line-" + std::to_string(i) + "\n";
    h.Write("multi.txt", init);
    const auto diff = h.Call(
        "edit",
        R"({"path":"multi.txt","edits":[{"old_text":"line-2\n","new_text":"LINE-2\n"},{"old_text":"line-18\n","new_text":"LINE-18\n"}]})",
        "diff");
    REQUIRE(diff.success);
    CHECK(diff.content == "edited multi.txt (2 edits)");
    CheckContainsNone(diff.content, {"@@", "--- a/", "+++ b/", "LINE-2"});
    REQUIRE(diff.structured_json.has_value());
    const auto diff_det = ParseJson(*diff.structured_json);
    CHECK(diff_det.GetInt64("first_changed_line") == 2);
    REQUIRE(diff_det.GetString("diff").has_value());
    CheckContainsAll(*diff_det.GetString("diff"),
                     {"--- a/multi.txt\n+++ b/multi.txt\n", "@@ -1,5 +1,5 @@\n",
                      "@@ -15,6 +15,6 @@\n"});
    h.Write("swap.txt", "one two\n");
    const auto swap = h.Call(
        "edit",
        R"({"path":"swap.txt","edits":[{"old_text":"one","new_text":"two"},{"old_text":"two","new_text":"three"}]})",
        "swap");
    REQUIRE(swap.success);
    CHECK(swap.content == "edited swap.txt (2 edits)");
    CHECK(h.ReadDisk("swap.txt") == "two three\n");
    const std::string sc = h.Path("run.sh");
    WriteFile(sc, "#!/bin/sh\necho old\n");
    REQUIRE(::chmod(sc.c_str(), 0755) == 0);
    const auto mode_edit = h.Call(
        "edit",
        R"({"path":"run.sh","edits":[{"old_text":"old","new_text":"new"}]})",
        "mode");
    REQUIRE(mode_edit.success);
    CHECK(mode_edit.content == "edited run.sh");
    CheckLacks(mode_edit.content, "@@");
    REQUIRE(mode_edit.structured_json.has_value());
    const auto mode_det = ParseJson(*mode_edit.structured_json);
    CHECK(mode_det.GetInt64("first_changed_line") == 2);
    REQUIRE(mode_det.GetString("diff").has_value());
    CheckContainsAll(*mode_det.GetString("diff"),
                     {"-echo old\n", "+echo new\n"});
    CheckMode(sc, 0755);

    h.Write("code.txt", "abcde\ndup\ndup\n");
    for (
        const char* args :
        {R"({"path":"code.txt","edits":[{"old_text":"missing","new_text":"x"}]})",
         R"({"path":"code.txt","edits":[{"old_text":"dup","new_text":"x"}]})",
         R"({"path":"code.txt","edits":[{"old_text":"abc","new_text":"x"},{"old_text":"bcd","new_text":"y"}]})",
         R"({"path":"code.txt","edits":[{"old_text":"abcde","new_text":"X"},{"old_text":"nope","new_text":"Y"}]})"}) {
      CAPTURE(args);
      const auto res = h.Call("edit", args, "bad");
      CheckFail(res, ErrorCode::kToolExecutionFailed);
      CheckLacks(res.error.message, "oldText");
      CHECK(h.ReadDisk("code.txt") == "abcde\ndup\ndup\n");
    }
    h.Write("near.ts",
            "describe(\"hash\", () => {\n"
            "  test.each([\"#L10\", \"#L10-L20\"])('accepts %p', (h) => {\n"
            "    expect(h).toBeTruthy()\n"
            "  })\n"
            "})\n");
    const auto near_miss = h.Call(
        "edit",
        R"({"path":"near.ts","edits":[{"old_text":"  test.each([\"#L10\", \"#L10-L20\"] )('accepts %p', (h) => {","new_text":"  test.each([\"#L10\"])(\"ok\", (h) => {"}]})",
        "near");
    CheckFail(near_miss, ErrorCode::kToolExecutionFailed);
    CheckContainsAll(near_miss.error.message,
                     {"old_text", "Actual lines ", " in near.ts:\n",
                      "  test.each([\"#L10\", "
                      "\"#L10-L20\"])('accepts %p', (h) => {"});
    CheckLacks(near_miss.error.message, "\xE2\x86\x92");
    const auto far_miss = h.Call(
        "edit",
        R"({"path":"near.ts","edits":[{"old_text":"zzzz_completely_unrelated_symbol_9999","new_text":"x"}]})",
        "far");
    CheckFail(far_miss, ErrorCode::kToolExecutionFailed);
    CheckLacks(far_miss.error.message, "Actual lines ");
    CheckLacks(far_miss.error.message, "oldText");

    // Multi-line closest match uses distinctive anchor even past line 6.
    h.Write("multi_hint.cpp",
            "void first() {\n"
            "  return;\n"
            "}\n"
            "void target_fn(int order_id) {\n"
            "  int a = 1;\n"
            "  int b = 2;\n"
            "  int c = 3;\n"
            "  int d = 4;\n"
            "  int e = 5;\n"
            "  int f = 6;\n"
            "  ProcessUniqueOrder(order_id, ctx);\n"
            "}\n");
    const auto ml_miss = h.Call(
        "edit",
        R"({"path":"multi_hint.cpp","edits":[{"old_text":"{\n  int a = 1;\n  int b = 2;\n  int c = 3;\n  int d = 4;\n  int e = 5;\n  int f = 6;\n  ProcessUniqueOrder(order_id, bad_ctx);\n}","new_text":"{\n  ok();\n}"}]})",
        "ml");
    CheckFail(ml_miss, ErrorCode::kToolExecutionFailed);
    CheckContainsAll(ml_miss.error.message,
                     {"Actual lines ", " in multi_hint.cpp:\n",
                      "  ProcessUniqueOrder(order_id, ctx);"});
    CheckLacks(ml_miss.error.message, "\xE2\x86\x92");

    // Ambiguous match reports line numbers and verbatim 5-line context blocks
    // around the first 2 occurrence sites for 1-turn self-healing.
    h.Write("ambig_ctx.cpp",
            "void alpha() {\n"
            "  int x = 1;\n"
            "  DoWork();\n"
            "  int y = 2;\n"
            "}\n"
            "void middle() {\n"
            "  int z = 3;\n"
            "}\n"
            "void beta() {\n"
            "  int p = 4;\n"
            "  DoWork();\n"
            "  int q = 5;\n"
            "}\n");
    const auto ambig_ctx = h.Call(
        "edit",
        R"({"path":"ambig_ctx.cpp","edits":[{"old_text":"  DoWork();","new_text":"  DoBetterWork();"}]})",
        "ambig_ctx");
    CheckFail(ambig_ctx, ErrorCode::kToolExecutionFailed);
    CheckContainsAll(
        ambig_ctx.error.message,
        {"2 occurrences", "(lines 3, 11)", "Occurrence 1 (lines 1-5):\n",
         "void alpha() {", "Occurrence 2 (lines 9-13):\n", "void beta() {"});
    CheckLacks(ambig_ctx.error.message, "\xE2\x86\x92");

    // Ambiguous match reports line numbers.
    const auto dup_err = h.Call(
        "edit",
        R"({"path":"code.txt","edits":[{"old_text":"dup","new_text":"x"}]})",
        "dup_lines");
    CheckFail(dup_err, ErrorCode::kToolExecutionFailed);
    CheckContainsAll(dup_err.error.message,
                     {"2 occurrences", "(lines 2, 3)", "Occurrence 1 (lines ",
                      "Occurrence 2 (lines "});
    CheckFail(
        h.Call(
            "edit",
            R"({"path":"nope.txt","edits":[{"old_text":"a","new_text":"b"}]})",
            "nope"),
        ErrorCode::kNotFound);
    CHECK(::access(h.Path("nope.txt").c_str(), F_OK) != 0);
    CheckSwapToctou(
        "edit", "code.txt", "inside text\n", "outside text\n",
        R"({"path":"code.txt","edits":[{"old_text":"outside","new_text":"pwned"}]})");
  }
}

TEST_CASE("ToolPipeline bash: exec, env isolation, spills, timeout, orphan") {
  SUBCASE("cwd, merged streams, batch isolation, CancelActive, PIKE_* env") {
    ToolHarness h;
    h.Write("here.txt", "x");
    const auto cwd = h.Bash(R"({"command":"test -f here.txt && pwd"})", "c2");
    REQUIRE(cwd.success);
    CheckHas(cwd.content, h.workspace.Path());
    const auto st = h.Bash(
        R"({"command":"printf '1:out\\n'; printf '2:err\\n' >&2; printf '3:out\\n'; printf '4:err\\n' >&2"})",
        "c3");
    REQUIRE(st.success);
    CHECK(st.content == "1:out\n2:err\n3:out\n4:err\n");
    CheckLacks(st.content, "[stderr]");

    const auto batch =
        h.Batch({Req("f", "bash", R"({"command":"exit 1"})"),
                 Req("ok", "bash", R"({"command":"echo survived"})")});
    REQUIRE(batch.size() == 2);
    CHECK_FALSE(batch[0].success);
    CHECK(batch[1].success);
    CheckHas(batch[1].content, "survived");

    bool crep = false;
    const auto tm = h.loop.ScheduleTimerAfter(
        50ms, [&] { crep = h.pipeline.CancelActive() == 1; });
    const auto can = h.Bash(R"({"command":"sleep 30","timeout":3})", "c");
    (void)h.loop.CancelTimer(tm);
    CHECK(crep);
    CheckFail(can, ErrorCode::kCancelled);
    CHECK(h.pipeline.CancelActive() == 0);

    ToolHarness eh{
        {.bash_session_env = {.session_id = "default-sess",
                              .session_locator = "/tmp/default.jsonl",
                              .model = "default-model",
                              .reasoning_level = "low",
                              .provider = "default-provider"}}};
    const std::string cmd =
        R"({"command":"printf '[%s|%s|%s|%s|%s]' \"$PIKE_SESSION_ID\" \"$PIKE_SESSION_LOCATOR\" \"$PIKE_MODEL\" \"$PIKE_REASONING_LEVEL\" \"$PIKE_PROVIDER\""})";
    const auto a = eh.Bash(
        cmd, "env",
        {.bash_session_env = BashSessionEnv{.session_id = "s-a",
                                            .session_locator = "/tmp/a.jsonl",
                                            .model = "m-a",
                                            .reasoning_level = "high",
                                            .provider = "p-a"}});
    REQUIRE(a.success);
    CheckHas(a.content, "[s-a|/tmp/a.jsonl|m-a|high|p-a]");
    CheckHas(
        eh.Bash(cmd, "env").content,
        "[default-sess|/tmp/default.jsonl|default-model|low|default-provider]");
    CheckHas(
        eh.Bash(cmd, "env", {.bash_session_env = BashSessionEnv{}}).content,
        "[||||]");

    std::optional<std::vector<ToolOutcome>> o1, o2;
    const auto op1 = eh.pipeline.StartBatch(
        Reqs{Req(
            "slow", "bash",
            R"({"command":"sleep 0.03; printf '[%s]' \"$PIKE_SESSION_ID\""})")},
        {.bash_session_env = BashSessionEnv{.session_id = "ov-1"}},
        [&](auto r) { o1 = std::move(r); });
    const auto op2 = eh.pipeline.StartBatch(
        Reqs{Req("fast", "bash",
                 R"({"command":"printf '[%s]' \"$PIKE_SESSION_ID\""})")},
        {.bash_session_env = BashSessionEnv{.session_id = "ov-2"}},
        [&](auto r) { o2 = std::move(r); });
    const auto dl = EventLoop::Now() + 10s;
    if (!o2) (void)eh.loop.RunUntil(op2, dl);
    if (!o1) (void)eh.loop.RunUntil(op1, dl);
    REQUIRE(o1.has_value());
    REQUIRE(o2.has_value());
    CheckHas((*o1)[0].content, "[ov-1]");
    CheckHas((*o2)[0].content, "[ov-2]");
  }

  SUBCASE("output governance: spills, budgets, ANSI, binary, compaction, CJK") {
    ToolHarness art{
        {.bash = {.max_output_lines = 40U, .max_output_chars = 2048U},
         .bash_session_env = {.session_id = "sess-spill"}},
        true};
    const auto ao = art.Bash(
        R"({"command":"python3 -c 'for i in range(600): print(f\"LINE_{i:04d}_\" + \"x\" * 40)'"})",
        "big");
    REQUIRE(ao.success);
    REQUIRE(ao.spilled_output_path.has_value());
    CHECK(ao.spilled_output_path->starts_with(art.artifacts.Path()));
    CHECK(ao.raw_byte_size > 16 * 1024);
    const auto ad = ParseBashDetails(ao);
    CHECK(ad.truncated);
    CHECK(ad.spill_path == ao.spilled_output_path);
    const auto ra = art.ReadSpill(*ao.spilled_output_path, 300, 1);
    REQUIRE(ra.success);
    CheckContainsAll(ra.content, {"LINE_0299_", "Showing lines 300-300 of"});
    CHECK(RequireField(ToolDetails(ra), "file_identity").GetUint64("size") ==
          static_cast<std::uint64_t>(ao.raw_byte_size));

    ToolHarness cap{
        {.bash = {.max_output_chars = 512U, .max_output_est_tokens = 128U}}};
    const auto bb = cap.Bash(
        R"({"command":"i=1; while [ $i -le 120 ]; do echo \"item-$i-abcdef\"; i=$((i+1)); done"})",
        "bb");
    REQUIRE(bb.success);
    CheckContainsAll(bb.content, {"item-1-abcdef\n", "item-120-abcdef\n"});
    REQUIRE(bb.spilled_output_path.has_value());
    CheckContainsAll(cap.ReadSpill(*bb.spilled_output_path, 60, 1).content,
                     {"item-60-abcdef\n", "Showing lines 60-60 of"});

    ToolHarness def;
    const auto bl = def.Bash(
        R"({"command":"i=1; while [ $i -le 2200 ]; do echo \"L$i\"; i=$((i+1)); done"})",
        "bl");
    REQUIRE(bl.success);
    CheckContainsAll(bl.content, {"L37\n", "L1938\n", "L2200\n"});
    CheckContainsNone(bl.content, {"L38\n", "L1937\n"});
    REQUIRE(bl.spilled_output_path.has_value());
    const auto ld = ParseBashDetails(bl);
    CHECK(ld.truncated);
    CHECK(ld.total_lines == 2200U);
    CHECK(ld.spill_path == bl.spilled_output_path);

    const auto lu = def.Bash(
        R"({"command":"python3 -c 'import sys; sys.stdout.buffer.write(b\"head\\xff\" + b\"a\" * 2100 + b\"\\nend\\n\")'"})",
        "lu");
    REQUIRE(lu.success);
    CheckContainsAll(lu.content, {"head\xEF\xBF\xBD", "\nend\n"});
    CheckLacks(lu.content, std::string(2050, 'a'));
    CHECK(ParseBashDetails(lu).lossy);

    std::string obs;
    def.pipeline.SetOutputObserver(
        [&](const ToolOutputChunk& c) { obs += c.text; });
    const auto ansi = def.Bash(
        R"({"command":"printf '\\033[31m10%%\\r\\033[32m100%%\\033[0m\\n'"})",
        "ansi_live");
    REQUIRE(ansi.success);
    CHECK(ansi.content == "100%\n");
    CHECK(obs == "100%\n");

    obs.clear();
    const auto bin = def.Bash(
        R"({"command":"printf 'abc\\000def\\000ghi'; exit 2"})", "bin");
    CheckFail(bin, ErrorCode::kSubprocessFailed);
    CheckHas(bin.content, "Command exited with code 2");
    CHECK_FALSE(bin.spilled_output_path.has_value());
    CHECK(obs.empty());
    const auto bd = ParseBashDetails(bin);
    CHECK(bd.binary);
    CHECK(bd.total_bytes == 11U);
    CHECK(bd.execution_stop == "exited");
    CHECK(bd.exit_code == std::optional<int>{2});
    CHECK_FALSE(bd.spill_path.has_value());

    ToolHarness cmp{{.bash = {.max_output_lines = 10U,
                              .max_output_chars = 512U,
                              .max_output_est_tokens = 128U,
                              .spill_compact_watermark_bytes = 8192U,
                              .spill_head_bytes = 1024U,
                              .spill_tail_bytes = 2048U},
                     .bash_session_env = {.session_id = "sess-compact"}},
                    true};
    const auto co = cmp.Bash(
        R"({"command":"python3 -c 'for i in range(1, 501): print(f\"BUILD-{i:04d}-\" + \"x\" * 40)'"})",
        "vb");
    REQUIRE(co.success);
    REQUIRE(co.spilled_output_path.has_value());
    CHECK(ParseBashDetails(co).spill_elided_bytes > 0U);
    const auto rc = cmp.ReadSpill(*co.spilled_output_path);
    REQUIRE(rc.success);
    const auto sz =
        RequireField(ToolDetails(rc), "file_identity").GetUint64("size");
    REQUIRE(sz.has_value());
    CHECK(*sz < 8192U);
    CheckHas(rc.content, "[Output file truncated:");

    ToolHarness mega{{.bash = {.max_output_lines = 40U,
                               .max_output_chars = 128U,
                               .max_output_est_tokens = 64U}}};
    const auto mo = mega.Bash(
        R"({"command":"python3 -c 'import sys; sys.stdout.write(\"HEAD-\" + \"漢字\" * 300 + \"-TAIL\\n\")'"})",
        "mega_cjk");
    REQUIRE(mo.success);
    CheckContainsAll(mo.content,
                     {"HEAD-", "chars omitted from line 1 ...]", "-TAIL\n"});
    CheckLacks(mo.content, "\xEF\xBF\xBD");
    REQUIRE(mo.spilled_output_path.has_value());
    const auto md = ParseBashDetails(mo);
    CHECK(md.truncated);
    CHECK_FALSE(md.lossy);
    CHECK(md.total_lines == 1U);
    CHECK(md.budget_used.lines == 1U);
    CHECK(md.budget_used.chars <= 128U);
    CHECK(md.budget_used.est_tokens <= 64U);

    TempDir ews;
    const std::string blk = ews.Path() + "/not_a_dir";
    WriteFile(blk, "blocker");
    ToolHarness eh{{.workspace_root = ews.Path(),
                    .bash = {.max_output_lines = 8U},
                    .artifacts_dir = blk,
                    .bash_session_env = {.session_id = "sess-err"}}};
    const auto eo = eh.Bash(
        R"({"command":"i=1; while [ $i -le 30 ]; do echo \"line-$i\"; i=$((i+1)); done"})",
        "se");
    REQUIRE(eo.success);
    CHECK_FALSE(eo.spilled_output_path.has_value());
    CheckContainsAll(eo.content, {"line-1\n", "line-30\n"});
    const auto ed = ParseBashDetails(eo);
    CHECK(ed.execution_stop == "exited");
    CHECK(ed.exit_code == std::optional<int>{0});
    CHECK(ed.truncated);
    CHECK_FALSE(ed.spill_path.has_value());
    REQUIRE(ed.spill_error.has_value());
    CHECK(!ed.spill_error->empty());
  }

  SUBCASE(
      "cooperative timeout, orphan pipe kill, and interrupt partial spill") {
    ToolHarness h;
    const auto t0 = EventLoop::Now();
    const auto to = h.Bash(
        R"({"command":"trap 'echo cleaned; exit 0' TERM; echo armed; sleep 60 >/dev/null 2>&1 & wait","timeout":0.15})",
        "t_coop");
    // Q109 requires escalation even after a cooperative leader exits.
    CHECK(EventLoop::Now() - t0 >= 2s);
    CHECK(EventLoop::Now() - t0 < 5s);
    CheckFail(to, ErrorCode::kTimeout);
    CHECK(to.error_presentation == TEP::kToolRenderedBody);
    CheckContainsAll(to.content,
                     {"armed\n", "cleaned\n", "Command timed out after"});

    {
      const ScopedChildSubreaper sr;
      const auto s = EventLoop::Now();
      const auto oo = h.Bash(
          R"({"command":"sleep 60 & echo $!; echo fail; exit 1"})", "of");
      const auto el = EventLoop::Now() - s;
      CHECK(el >= 150ms);
      CHECK(el < 1500ms);
      CheckFail(oo, ErrorCode::kSubprocessFailed);
      CHECK(oo.content.ends_with("Command exited with code 1"));
      const auto od = ToolDetails(oo);
      CHECK(od.GetString("execution_stop") == "orphaned_pipe");
      CHECK(od.GetInt64("exit_code") == 1);
      const auto pid = static_cast<pid_t>(std::atol(oo.content.c_str()));
      REQUIRE(pid > 1);
      CHECK(PumpUntil(
          h.loop,
          [pid] {
            int st = 0;
            (void)::waitpid(pid, &st, WNOHANG);
            return ::kill(pid, 0) == -1 && errno == ESRCH;
          },
          2s));
    }

    ToolHarness ih{{.bash = {.termination_grace = 600ms,
                             .interrupt_settle_wait = 150ms,
                             .max_output_chars = 256U,
                             .max_output_est_tokens = 64U}}};
    std::string obs;
    bool trig = false;
    std::optional<EventLoop::Deadline> cat;
    ih.pipeline.SetOutputObserver([&](const ToolOutputChunk& c) {
      obs += c.text;
      if (!trig && obs.find("DONE_EMIT\n") != std::string::npos) {
        trig = true;
        cat = EventLoop::Now();
        CHECK(ih.pipeline.CancelActive() == 1);
      }
    });
    const auto io = ih.Bash(
        R"({"command":"trap '' TERM; echo $$; i=1; while [ $i -le 40 ]; do echo \"line-$i-partial-data\"; i=$((i+1)); done; echo DONE_EMIT; exec sleep 60"})",
        "int_trap");
    REQUIRE(trig);
    REQUIRE(cat.has_value());
    CHECK(EventLoop::Now() - *cat < 500ms);
    CheckFail(io, ErrorCode::kCancelled);
    CheckHas(io.content, "DONE_EMIT\n");
    CHECK(io.content.ends_with("Command aborted"));
    REQUIRE(io.spilled_output_path.has_value());
    const auto back = ih.ReadSpill(*io.spilled_output_path, 1, 5);
    REQUIRE(back.success);
    CheckHas(back.content, "line-1-partial-data");
    const auto cpid = static_cast<pid_t>(std::atol(obs.c_str()));
    REQUIRE(cpid > 1);
    CHECK(WaitForPidDead(ih.loop, cpid, 2s));
  }

  SUBCASE("custom shell_path and shell_command_prefix config") {
    TempDir dir;
    const std::string custom_shell = dir.Path() + "/fake-shell.sh";
    WriteFile(custom_shell,
              "#!/bin/sh\necho CUSTOM_SHELL_USED\nexec /bin/sh \"$@\"\n");
    REQUIRE(::chmod(custom_shell.c_str(), 0755) == 0);

    ToolHarness custom_h{
        {.workspace_root = dir.Path(),
         .bash = {
             .shell_path = custom_shell,
             .shell_command_prefix = "export PIKE_PREFIX_TEST=from-prefix",
         }}};
    const auto ok = custom_h.Bash(R"({"command":"echo val=$PIKE_PREFIX_TEST"})",
                                  "custom_sh");
    REQUIRE(ok.success);
    CheckContainsAll(ok.content, {"CUSTOM_SHELL_USED", "val=from-prefix"});

    // Missing shell_path fails cleanly with kNotFound.
    ToolHarness missing_h{
        {.workspace_root = dir.Path(),
         .bash = {.shell_path = dir.Path() + "/no-such-shell"}}};
    const auto missing =
        missing_h.Bash(R"({"command":"echo hi"})", "missing_sh");
    CheckFail(missing, ErrorCode::kNotFound);
    CheckHas(missing.error.message, "does not exist");

    // Non-executable shell_path fails cleanly with kInvalidArgument.
    const std::string non_exec = dir.Path() + "/not-exec.sh";
    WriteFile(non_exec, "#!/bin/sh\n");
    REQUIRE(::chmod(non_exec.c_str(), 0644) == 0);
    ToolHarness non_exec_h{
        {.workspace_root = dir.Path(), .bash = {.shell_path = non_exec}}};
    const auto bad_perm =
        non_exec_h.Bash(R"({"command":"echo hi"})", "non_exec_sh");
    CheckFail(bad_perm, ErrorCode::kInvalidArgument);
    CheckHas(bad_perm.error.message, "not an executable");
  }
}

TEST_CASE(
    "ToolPipeline reports unstarted file calls when the worker wait expires") {
  EventLoop loop;
  TempDir ws;
  WriteFile(ws.Path() + "/source.txt", "original\n");
  auto pool = OffloadPool::Create(loop, 2, 0ms);
  REQUIRE(pool.has_value());
  ToolPipeline pipe{loop,
                    {.workspace_root = ws.Path(), .offload_pool = pool->get()}};
  const auto outcomes = ExecuteBatchSync(
      loop, pipe,
      Reqs{
          Req("read", "read", R"({"path":"source.txt"})"),
          Req("grep", "grep", R"({"pattern":"original","path":"source.txt"})"),
          Req("find", "find", R"({"pattern":"*.txt"})"),
          Req("write", "write", R"({"path":"new.txt","content":"new"})"),
          Req("edit", "edit",
              R"({"path":"source.txt","old_text":"original","new_text":"changed"})")});
  REQUIRE(outcomes.size() == 5);
  for (const auto& outcome : outcomes) {
    CAPTURE(outcome.error.message);
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == ErrorCode::kBusy);
    CHECK(outcome.effect == pike::ai::ToolEffect::kNotStarted);
    CheckHas(outcome.error.message, "did not run");
  }
  CHECK(ReadFileOrEmpty(ws.Path() + "/source.txt") == "original\n");
  CHECK(::access((ws.Path() + "/new.txt").c_str(), F_OK) != 0);
}

TEST_CASE("ToolPipeline: search, dynamic tools, scheduling, cancel, teardown") {
  SUBCASE("ls, find, grep with/without PATH, cancel, and grep spill") {
    EventLoop loop;
    auto pool = OffloadPool::Create(loop, 2);
    REQUIRE(pool.has_value());
    TempDir ws, art;
    const ToolSelectionOptions search_tools{
        .cli_tools = std::vector<std::string>{"+ls", "+find", "+grep"}};
    ToolPipeline pipe{loop,
                      {.workspace_root = ws.Path(),
                       .selection = search_tools,
                       .offload_pool = pool->get()}};
    auto call = [&](std::string id, std::string name, std::string args) {
      const auto o = ExecuteBatchSync(loop, pipe, Reqs{Req(id, name, args)});
      REQUIRE(o.size() == 1U);
      return o[0];
    };
    for (
        const auto& o : ExecuteBatchSync(
            loop, pipe,
            Reqs{
                Req("w1", "write",
                    R"json({"path":"src/calc.rs","content":"fn add(a: i32, b: i32) -> i32 {\n    a + b\n}\n"})json"),
                Req("e1", "edit",
                    R"json({"path":"src/calc.rs","edits":[{"old_text":"a + b","new_text":"a.saturating_add(b)"}]})json"),
                Req("w2", "write",
                    R"({"path":"src/helper.py","content":"NEEDLE\n"})"),
                Req("w3", "write", R"({"path":".hidden","content":"s\n"})")}))
      REQUIRE(o.success);
    CheckHas(call("ls", "ls", R"({"path":"."})").content, ".hidden");
    CheckHas(call("find", "find", R"({"pattern":"*.rs"})").content,
             "src/calc.rs");
    CheckHas(call("grep", "grep", R"({"pattern":"needle","ignore_case":true})")
                 .content,
             "helper.py:1:");

    const Reqs fbc{Req("fg", "grep", R"({"pattern":"saturating_add"})"),
                   Req("ff", "find", R"({"pattern":"*.py"})")};
    {
      const ScopedEnv path("PATH", "");
      const auto fb = ExecuteBatchSync(loop, pipe, fbc);
      REQUIRE(fb.size() == 2);
      CHECK(fb[0].success);
      CheckHas(fb[0].content, "calc.rs:2:");
      CHECK(fb[1].success);
      CheckHas(fb[1].content, "src/helper.py");
    }
    CancelSource cs;
    cs.Cancel();
    const auto can =
        RunTaskSync(loop, pipe.ExecuteBatch(fbc, {}, cs.Token()), 2s);
    REQUIRE(can.size() == 2);
    CHECK(can[0].error.code == ErrorCode::kCancelled);

    std::string big;
    for (int i = 0; i < 60; ++i)
      big += "MATCH_TOKEN_line_" + std::to_string(i) + "_" +
             std::string(40, 'z') + "\n";
    WriteFile(ws.Path() + "/big_grep.txt", big);
    ToolPipeline sp{loop,
                    {.workspace_root = ws.Path(),
                     .artifacts_dir = art.Path(),
                     .spillover_threshold_bytes = 512U,
                     .selection = search_tools,
                     .bash_session_env = {.session_id = "sess-grep-spill"},
                     .offload_pool = pool->get()}};
    const auto outs = ExecuteBatchSync(
        loop, sp,
        Reqs{Req("gs", "grep",
                 R"({"pattern":"MATCH_TOKEN_line_","path":"big_grep.txt"})")});
    REQUIRE(outs.size() == 1U);
    REQUIRE(outs[0].success);
    REQUIRE(outs[0].spilled_output_path.has_value());
    CHECK(outs[0].spilled_output_path->starts_with(art.Path()));
    CHECK(outs[0].raw_byte_size > 512U);
    CheckContainsAll(outs[0].content,
                     {"MATCH_TOKEN_line_0_", "MATCH_TOKEN_line_59_", "bytes / ",
                      "full output saved at "});
    const std::string spilled = ReadFile(*outs[0].spilled_output_path);
    CHECK(spilled.size() == outs[0].raw_byte_size);
    CheckHas(spilled, "MATCH_TOKEN_line_30_");
    CheckLacks(outs[0].content, "[Diagnostic excerpt from omitted middle");

    // Large >16 KiB grep spillover (exercising 6 KiB head/tail + omitted
    // middle) with buried error markers preserves <= 2 KiB excerpt & valid
    // UTF-8.
    std::string big_err;
    for (int i = 1; i <= 100; ++i) {
      big_err += "MATCH_ERR_row_" + std::to_string(i) + "_" +
                 std::string(64, 'a') + "\n";
    }
    for (int i = 101; i <= 150; ++i) {
      big_err += "MATCH_ERR_row_" + std::to_string(i) + ": error: fail_" +
                 std::string(60, 'b') + "_\xE6\xBC\xA2\xF0\x9F\x9A\x80\n";
    }
    for (int i = 151; i <= 260; ++i) {
      big_err += "MATCH_ERR_row_" + std::to_string(i) + "_" +
                 std::string(64, 'c') + "\n";
    }
    WriteFile(ws.Path() + "/big_grep_err.txt", big_err);
    const auto err_outs = ExecuteBatchSync(
        loop, sp,
        Reqs{Req(
            "gs_err", "grep",
            R"({"pattern":"MATCH_ERR_row_","path":"big_grep_err.txt","limit":300})")});
    REQUIRE(err_outs.size() == 1U);
    REQUIRE(err_outs[0].success);
    REQUIRE(err_outs[0].spilled_output_path.has_value());
    const std::string_view ec = err_outs[0].content;
    const std::string hdr_prefix =
        "[Diagnostic excerpt from omitted middle, lines ";
    const std::size_t hp = ec.find(hdr_prefix);
    REQUIRE(hp != std::string_view::npos);
    const std::size_t he = ec.find('\n', hp);
    REQUIRE(he != std::string_view::npos);
    CHECK(ec.substr(hp, he - hp)
              .ends_with(" of " + *err_outs[0].spilled_output_path + "]"));
    const std::size_t em =
        ec.find("[... end diagnostic excerpt ...]\n", he + 1);
    REQUIRE(em != std::string_view::npos);
    const std::string_view excerpt_body = ec.substr(he + 1U, em - (he + 1U));
    CHECK(excerpt_body.size() <= 2048U);
    CheckHas(excerpt_body, "MATCH_ERR_row_101: error: fail_");
    for (std::size_t idx = 0U; idx < ec.size();) {
      char32_t cp = 0U;
      REQUIRE(pike::utf8::DecodeNext(ec, idx, cp));
    }
  }

  SUBCASE(
      "native SIMD grep/find: gitignore, binary skip, braces, context, regex") {
    EventLoop loop;
    auto pool = OffloadPool::Create(loop, 2);
    REQUIRE(pool.has_value());
    TempDir ws;
    ToolPipeline pipe{
        loop, {.workspace_root = ws.Path(), .offload_pool = pool->get()}};
    auto call = [&](std::string id, std::string name, std::string args) {
      const auto o = ExecuteBatchSync(loop, pipe, Reqs{Req(id, name, args)});
      REQUIRE(o.size() == 1U);
      return o[0];
    };

    std::filesystem::create_directories(ws.Path() + "/.git");
    std::filesystem::create_directories(ws.Path() + "/ignored_dir");
    std::filesystem::create_directories(ws.Path() + "/src");
    std::filesystem::create_directories(ws.Path() + "/sub");
    std::filesystem::create_directories(ws.Path() + "/vendor");
    WriteFile(ws.Path() + "/.gitignore",
              "*.ignored\nignored_dir/\n!keep.ignored\n");
    WriteFile(ws.Path() + "/.git/HEAD", "ref: refs/heads/main\nMATCH_TOKEN\n");
    WriteFile(ws.Path() + "/skip.ignored", "MATCH_TOKEN\n");
    WriteFile(ws.Path() + "/keep.ignored", "MATCH_TOKEN_KEEP\n");
    WriteFile(ws.Path() + "/ignored_dir/inside.cpp", "MATCH_TOKEN\n");
    WriteFile(ws.Path() + "/root.rs", "fn root_marker() {}\n");
    WriteFile(ws.Path() + "/sub/root.rs", "fn nested_marker() {}\n");
    WriteFile(ws.Path() + "/vendor/lib.cpp", "MATCH_TOKEN_VENDOR\n");
    WriteFile(ws.Path() + "/src/a.cpp",
              "line1\n" + std::string(40, 'x') + "MiXeD_SiMd_ToKeN" +
                  std::string(40, 'y') + "\nline3\nline4\n");
    WriteFile(ws.Path() + "/src/b.hpp", "MATCH_TOKEN_HPP\n");
    WriteFile(ws.Path() + "/src/c.txt", "MATCH_TOKEN_TXT\n");
    WriteFile(ws.Path() + "/src/bin.dat",
              std::string("abc\0MATCH_TOKEN_BIN\n", 20));

    // gitignore + .git skip + binary skip in native grep.
    const auto g1 = call("g1", "grep", R"({"pattern":"MATCH_TOKEN"})");
    REQUIRE(g1.success);
    CheckContainsAll(g1.content, {"keep.ignored:1:", "src/b.hpp:1:",
                                  "src/c.txt:1:", "vendor/lib.cpp:1:"});
    CheckContainsNone(g1.content,
                      {"skip.ignored", "ignored_dir", ".git", "bin.dat"});

    // Negated & positive directory globs, plus positive glob overriding
    // .gitignore (matching ripgrep).
    const auto g_neg_dir =
        call("gnd", "grep", R"({"pattern":"MATCH_TOKEN","glob":"!vendor/"})");
    REQUIRE(g_neg_dir.success);
    CheckHas(g_neg_dir.content, "src/b.hpp:1:");
    CheckLacks(g_neg_dir.content, "vendor/lib.cpp");

    const auto g_pos_dir =
        call("gpd", "grep", R"({"pattern":"MATCH_TOKEN","glob":"vendor/"})");
    REQUIRE(g_pos_dir.success);
    CheckHas(g_pos_dir.content, "vendor/lib.cpp:1:");
    CheckLacks(g_pos_dir.content, "src/b.hpp");

    const auto g_override =
        call("gov", "grep", R"({"pattern":"MATCH_TOKEN","glob":"*.ignored"})");
    REQUIRE(g_override.success);
    CheckContainsAll(g_override.content,
                     {"skip.ignored:1:", "keep.ignored:1:"});

    // Mixed brace glob preserves per-branch anchoring.
    const auto f_mixed = call("fm", "find", R"({"pattern":"{root.rs,*.hpp}"})");
    REQUIRE(f_mixed.success);
    CheckContainsAll(f_mixed.content, {"root.rs", "src/b.hpp"});

    // Anchored glob "/root.rs" matches only root.rs, not sub/root.rs.
    const auto f_anchored = call("fa", "find", R"({"pattern":"/root.rs"})");
    REQUIRE(f_anchored.success);
    CheckHas(f_anchored.content, "root.rs");
    CheckLacks(f_anchored.content, "sub/root.rs");

    // Brace glob expansion in grep and **/*.rs in find.
    const auto g_glob =
        call("gg", "grep", R"({"pattern":"MATCH_TOKEN","glob":"*.{hpp,cpp}"})");
    REQUIRE(g_glob.success);
    CheckHas(g_glob.content, "src/b.hpp:1:");
    CheckLacks(g_glob.content, "src/c.txt");

    const auto f_root_and_nested =
        call("f1", "find", R"({"pattern":"**/*.rs"})");
    REQUIRE(f_root_and_nested.success);
    CheckContainsAll(f_root_and_nested.content, {"root.rs", "sub/root.rs"});

    const auto f_brace = call("f2", "find", R"({"pattern":"*.{cpp,hpp}"})");
    REQUIRE(f_brace.success);
    CheckContainsAll(f_brace.content, {"src/a.cpp", "src/b.hpp"});
    CheckContainsNone(f_brace.content, {"ignored_dir", "skip.ignored"});

    // Case-insensitive SIMD match across 16-byte blocks with context lines.
    const auto g_ctx = call(
        "gc", "grep",
        R"({"pattern":"mixed_simd_token","ignore_case":true,"context":1})");
    REQUIRE(g_ctx.success);
    CheckContainsAll(g_ctx.content, {"src/a.cpp-1- line1",
                                     "src/a.cpp:2: ", "src/a.cpp-3- line3"});
    CheckLacks(g_ctx.content, "line4");

    // Regex pattern still works (via rg when available) & literal treats regex
    // metacharacters verbatim.
    const auto g_lit = call(
        "gl", "grep", R"json({"pattern":"root_marker()","literal":true})json");
    REQUIRE(g_lit.success);
    CheckHas(g_lit.content, "root.rs:1:");

    const auto g_re =
        call("gr", "grep", R"json({"pattern":"MATCH_TOKEN_(HPP|TXT)"})json");
    REQUIRE(g_re.success);
    CheckContainsAll(g_re.content, {"src/b.hpp:1:", "src/c.txt:1:"});

    // Non-git directory .gitignore parity between native grep and regex rg.
    TempDir nongit;
    WriteFile(nongit.Path() + "/.gitignore", "*.skip\n");
    WriteFile(nongit.Path() + "/a.skip", "PARITY_TOK_1\n");
    WriteFile(nongit.Path() + "/b.txt", "PARITY_TOK_2\n");
    ToolPipeline ng_pipe{
        loop, {.workspace_root = nongit.Path(), .offload_pool = pool->get()}};
    const auto ng_outs = ExecuteBatchSync(
        loop, ng_pipe,
        Reqs{Req("ng1", "grep", R"({"pattern":"PARITY_TOK"})"),
             Req("ng2", "grep", R"json({"pattern":"PARITY_TOK_(1|2)"})json")});
    REQUIRE(ng_outs.size() == 2U);
    REQUIRE(ng_outs[0].success);

    // In-process PCRE2 regex works with empty PATH (no external rg), handles
    // invalid regex cleanly, and scans large multi-file trees deterministically
    // across parallel batches.
    {
      ScopedEnv no_path{"PATH", ""};
      const auto g_inproc_re =
          call("gre_np", "grep",
               R"json({"pattern":"MATCH_TOKEN_(HPP|TXT)","context":0})json");
      REQUIRE(g_inproc_re.success);
      CheckContainsAll(g_inproc_re.content, {"src/b.hpp:1:", "src/c.txt:1:"});

      const auto g_bad_re =
          call("gbad", "grep", R"json({"pattern":"[unclosed"})json");
      CHECK_FALSE(g_bad_re.success);
      CheckHas(g_bad_re.error.message, "invalid regex");
    }

    // Git-repo boundary isolation: parent .gitignore outside nested .git repo
    // must NOT hide files inside the nested repo.
    {
      TempDir outer;
      WriteFile(outer.Path() + "/.gitignore", "*.txt\n");
      const std::string inner = outer.Path() + "/child_repo";
      std::filesystem::create_directories(inner + "/.git");
      WriteFile(inner + "/visible.txt", "BOUNDARY_TOKEN\n");
      ToolPipeline inner_pipe{
          loop, {.workspace_root = inner, .offload_pool = pool->get()}};
      const auto b_grep = ExecuteBatchSync(
          loop, inner_pipe,
          Reqs{Req("bg", "grep", R"({"pattern":"BOUNDARY_TOKEN"})")});
      REQUIRE(b_grep.size() == 1U);
      REQUIRE(b_grep[0].success);
      CheckHas(b_grep[0].content, "visible.txt:1:");

      const auto b_find = ExecuteBatchSync(
          loop, inner_pipe, Reqs{Req("bf", "find", R"({"pattern":"*.txt"})")});
      REQUIRE(b_find.size() == 1U);
      REQUIRE(b_find[0].success);
      CheckHas(b_find[0].content, "visible.txt");
    }

    // Parallel batch scan across >40 files maintains strict sorted output order
    // and honors match limit.
    {
      TempDir many;
      for (int i = 0; i < 48; ++i) {
        char fname[32];
        std::snprintf(fname, sizeof(fname), "f_%02d.txt", i);
        WriteFile(many.Path() + "/" + fname,
                  (i >= 35 ? "BATCH_NEEDLE_" + std::to_string(i) + "\n"
                           : "filler line\n"));
      }
      ToolPipeline many_pipe{
          loop, {.workspace_root = many.Path(), .offload_pool = pool->get()}};
      const auto m_res = ExecuteBatchSync(
          loop, many_pipe,
          Reqs{Req("mb", "grep",
                   R"json({"pattern":"BATCH_NEEDLE_[0-9]+","limit":5})json")});
      REQUIRE(m_res.size() == 1U);
      REQUIRE(m_res[0].success);
      CheckContainsAll(
          m_res[0].content,
          {"f_35.txt:1:", "f_36.txt:1:", "f_37.txt:1:", "f_38.txt:1:",
           "f_39.txt:1:", "5 matches limit reached"});
      CheckLacks(m_res[0].content, "f_40.txt");
    }
    REQUIRE(ng_outs[1].success);
    CheckHas(ng_outs[0].content, "b.txt:1:");
    CheckLacks(ng_outs[0].content, "a.skip");
    CheckHas(ng_outs[1].content, "b.txt:1:");
    CheckLacks(ng_outs[1].content, "a.skip");

    // Live in-flight cancellation through StartGrep / StartFind offload path.
    CancelSource live_cancel;
    std::vector<ToolOutcome> cancel_outs;
    const OpId done_op = loop.CreateOp();
    auto cancel_task = [](EventLoop& lp, ToolPipeline& tp,
                          std::vector<ToolOutcome>& outs_ref, OpId finish_op,
                          CancelToken tok) -> Task<void> {
      // Keep the request vector in a named local: GCC 14 ICEs
      // (build_special_member_call) on a braced-init temporary inside an
      // awaited assignment in this coroutine.
      const Reqs cancel_reqs{Req("cg", "grep", R"({"pattern":"MATCH_TOKEN"})"),
                             Req("cf", "find", R"({"pattern":"*.cpp"})")};
      outs_ref = co_await tp.ExecuteBatch(cancel_reqs, {}, std::move(tok));
      lp.Complete(finish_op);
    };
    auto cancel_op = StartTask(loop, cancel_task(loop, pipe, cancel_outs,
                                                 done_op, live_cancel.Token()));
    live_cancel.Cancel();
    REQUIRE(loop.RunUntil(done_op, EventLoop::Now() + 2s).has_value());
    REQUIRE(cancel_outs.size() == 2U);
    CHECK(cancel_outs[0].error.code == ErrorCode::kCancelled);
    CHECK(cancel_outs[1].error.code == ErrorCode::kCancelled);
  }

  SUBCASE("deferred discovery, dynamic registration, validation, unregister") {
    using S = std::vector<std::string>;
    ToolHarness h{{.selection = {.cli_tools = S{"+grep", "+tool_search",
                                                "+tool_call", "-write"}}}};
    const std::string invoice_schema =
        R"({"type":"object","properties":{"customer":{"type":"string"},"amount":{"type":"integer","minimum":1}},"required":["customer","amount"],"additionalProperties":false})";
    h.Register({
        .schema = {.name = "mcp__t3-code__create_invoice",
                   .description = "Create a customer invoice for billing",
                   .parameters_json = invoice_schema},
        .exposure = ToolExposure::kDeferred,
        .read_only = false,
        .start = [](const ToolCallRequest& req, auto done) -> AsyncOp {
          done(DynamicToolResult{.content = "inv:" + req.arguments});
          return {};
        },
    });
    CHECK_FALSE(
        FindToolSchema(h.pipeline, "mcp__t3-code__create_invoice").has_value());

    CHECK(FindToolSchema(h.pipeline, "grep").has_value());
    CHECK(FindToolSchema(h.pipeline, "tool_search").has_value());
    CHECK(FindToolSchema(h.pipeline, "tool_call").has_value());
    CHECK_FALSE(FindToolSchema(h.pipeline, "write").has_value());
    const auto schemas_before = h.pipeline.ToolSchemas();

    // Results are summaries. The next request carries the full schemas.
    const ToolOutcome search_out =
        h.Call("tool_search", R"({"query":"customer invoice"})", "ts");
    REQUIRE(search_out.success);
    const auto schemas_after = h.pipeline.ToolSchemas();
    CHECK(schemas_after.size() == schemas_before.size() + 1);
    CHECK(schemas_after.back().parameters_json == invoice_schema);
    const auto search_json = ParseJson(search_out.content);
    const auto& tools_arr = RequireArray(search_json, "tools", 1U);
    REQUIRE(tools_arr[0].IsObject());
    CHECK(tools_arr[0].GetString("name") == "mcp__t3-code__create_invoice");
    CHECK_FALSE(tools_arr[0].Contains("inputSchema"));
    REQUIRE(h.Call("tool_search", R"({"query":"customer invoice"})").success);
    CHECK(h.pipeline.ToolSchemas() == schemas_after);
    CHECK(
        h.Call("mcp__t3-code__create_invoice", R"({"customer":"x","amount":3})")
            .success);

    // tool_call validates arguments against the target inputSchema and returns
    // inputSchema on invalid params.
    const ToolOutcome missing_req = h.Call(
        "tool_call",
        R"({"name":"mcp__t3-code__create_invoice","arguments":{"customer":"acme"}})",
        "tc_bad_req");
    CHECK_FALSE(missing_req.success);
    CHECK(missing_req.error.code == ErrorCode::kToolValidationFailed);
    CHECK(missing_req.name == "mcp__t3-code__create_invoice");
    CheckContainsAll(missing_req.error.message, {"amount"});
    CheckContainsAll(missing_req.content,
                     {"inputSchema", "\"required\"", "\"amount\""});

    const ToolOutcome bad_type = h.Call(
        "tool_call",
        R"({"name":"mcp__t3-code__create_invoice","arguments":{"customer":"acme","amount":"oops"}})",
        "tc_bad_type");
    CHECK_FALSE(bad_type.success);
    CHECK(bad_type.error.code == ErrorCode::kToolValidationFailed);
    CheckContainsAll(bad_type.content, {"inputSchema", "\"integer\""});

    const ToolOutcome bad_extra = h.Call(
        "tool_call",
        R"({"name":"mcp__t3-code__create_invoice","arguments":{"customer":"acme","amount":5,"extra":true}})",
        "tc_bad_extra");
    CHECK_FALSE(bad_extra.success);
    CHECK(bad_extra.error.code == ErrorCode::kToolValidationFailed);
    CheckContainsAll(bad_extra.error.message, {"extra"});
    CheckContainsAll(bad_extra.content, {"inputSchema"});

    // tool_call rejects model-only tools (no recursive tool_call) and unknown
    // tools.
    CHECK(h.Call("tool_call", R"({"name":"tool_call","arguments":{}})", "tc_mo")
              .error.code == ErrorCode::kToolValidationFailed);
    CHECK(h.Call("tool_call", R"({"name":"mcp__t3-code__nope","arguments":{}})",
                 "tc_unk")
              .error.code == ErrorCode::kToolValidationFailed);

    // Valid tool_call dispatches the deferred tool and projects the real
    // underlying MCP tool identity to ExecutionObserver and ToolOutcome.
    std::vector<ToolCallRequest> observed_started;
    h.pipeline.SetExecutionObserver(
        [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase phase) {
          if (phase == ToolPipeline::ExecutionPhase::kStarted) {
            observed_started.push_back(req);
          }
        });
    const ToolOutcome call_out = h.Call(
        "tool_call",
        R"({"name":"mcp__t3-code__create_invoice","arguments":{"customer":"acme","amount":42}})",
        "tc_ok");
    REQUIRE(call_out.success);
    CHECK(call_out.tool_call_id == "tc_ok");
    CHECK(call_out.name == "mcp__t3-code__create_invoice");
    REQUIRE(call_out.resolved_arguments_json.has_value());
    CHECK(*call_out.resolved_arguments_json ==
          R"({"customer":"acme","amount":42})");
    CHECK(call_out.content == R"(inv:{"customer":"acme","amount":42})");
    REQUIRE(observed_started.size() == 1U);
    CHECK(observed_started[0].id == "tc_ok");
    CHECK(observed_started[0].name == "mcp__t3-code__create_invoice");
    CHECK(observed_started[0].arguments ==
          R"({"customer":"acme","amount":42})");
    CHECK(h.pipeline.ToolSchemas() == schemas_after);

    ToolHarness late{{.selection = {.cli_tools = S{"-mcp__late__direct",
                                                   "+mcp__late__deferred"}}}};
    late.Register(MakeStaticDynamicTool("mcp__late__direct", "ok",
                                        ToolExposure::kDirect));
    late.Register(MakeStaticDynamicTool("mcp__late__deferred", "ok",
                                        ToolExposure::kDeferred));
    CHECK_FALSE(FindToolSchema(late.pipeline, "mcp__late__direct").has_value());
    CHECK(FindToolSchema(late.pipeline, "mcp__late__deferred").has_value());

    ToolHarness d;
    auto ok_start = MakeStaticDynamicTool("tmp", "ok").start;
    struct Bad {
      const char *name, *params;
      bool start;
      ErrorCode code;
    };
    for (const auto& tc : std::array<Bad, 5>{
             {{"read", "", true, ErrorCode::kAlreadyExists},
              {"", "", true, ErrorCode::kInvalidArgument},
              {"mcp__f__x", "", false, ErrorCode::kInvalidArgument},
              {"mcp__f__x", "{oops", true, ErrorCode::kInvalidArgument},
              {"mcp__f__x", "[1]", true, ErrorCode::kInvalidArgument}}}) {
      CAPTURE(tc.name);
      CAPTURE(tc.params);
      CheckErr(d.pipeline.RegisterTool(
                   {.schema = {.name = tc.name, .parameters_json = tc.params},
                    .start = tc.start ? ok_start : decltype(ok_start){}}),
               tc.code);
    }
    int calls = 0;
    d.Register({.schema = {.name = "mcp__f__echo"},
                .start = [&](const ToolCallRequest& r, auto done) -> AsyncOp {
                  ++calls;
                  done(DynamicToolResult{.content = "echo:" + r.arguments});
                  return {};
                }});
    const auto es = ToolParameters(d.pipeline, "mcp__f__echo");
    REQUIRE(es.AsObject() != nullptr);
    CHECK(es.AsObject()->size() == 1U);
    CHECK(es.GetString("type") == "object");
    CheckErr(d.pipeline.RegisterTool(
                 {.schema = {.name = "mcp__f__echo"}, .start = ok_start}),
             ErrorCode::kAlreadyExists);
    CHECK(d.Call("mcp__f__echo", "{oops", "b1").error.code ==
          ErrorCode::kToolValidationFailed);
    CHECK(d.Call("mcp__f__echo", "[1]", "b2").error.code ==
          ErrorCode::kToolValidationFailed);
    CHECK(calls == 0);
    CHECK(d.Call("mcp__f__echo", "", "e").content == "echo:");
    CHECK(d.Call("mcp__f__echo", R"({"x":1})", "ok").content ==
          R"(echo:{"x":1})");
    d.Register({.schema = {.name = "mcp__f__timeout"},
                .start = [](const auto&, auto done) -> AsyncOp {
                  done(Fail(ErrorCode::kTimeout, "timed out"));
                  return {};
                }});
    const auto b =
        d.Batch({Req("1", "mcp__f__timeout"), Req("2", "mcp__f__echo")});
    REQUIRE(b.size() == 2);
    CHECK(b[0].error.code == ErrorCode::kTimeout);
    CHECK(b[1].success);
    CHECK(d.pipeline.UnregisterTool("mcp__f__echo"));
    CHECK_FALSE(d.pipeline.UnregisterTool("mcp__f__echo"));
    CHECK_FALSE(d.pipeline.HasTool("mcp__f__echo"));
    CHECK(d.Call("mcp__f__echo", "{}", "g").error.code ==
          ErrorCode::kToolValidationFailed);

    // Single-namespace suppression in tool_search: when every deferred
    // candidate shares one namespace, shared namespace_text is suppressed so
    // namespace-only tokens do not match unrelated sibling tools; once a
    // second namespace is present, namespace_text distinguishes namespaces.
    ToolHarness ns_h;
    const ToolNamespace billing_ns{
        .name = "billing",
        .description = "Customer billing and payment ledger",
        .instructions = "Always reconcile ledger entries.",
    };
    ns_h.Register(MakeStaticDynamicTool(
        "mcp__billing__create_invoice", "ok", ToolExposure::kDeferred, false,
        billing_ns, "Create an invoice record."));
    ns_h.Register(MakeStaticDynamicTool("mcp__billing__list_customers", "ok",
                                        ToolExposure::kDeferred, true,
                                        billing_ns, "List customer profiles."));
    ns_h.pipeline.ApplyMcpAutoActivation(true);

    const auto ns_only_miss =
        ns_h.Call("tool_search", R"({"query":"ledger"})", "ns_miss");
    REQUIRE(ns_only_miss.success);
    CHECK(ns_h.pipeline.PromotedToolNames().empty());

    const auto ns_scoped =
        ns_h.Call("tool_search", R"({"query":"invoice ledger"})", "ns_one");
    REQUIRE(ns_scoped.success);
    const auto ns_scoped_json = ParseJson(ns_scoped.content);
    const auto& ns_scoped_tools = RequireArray(ns_scoped_json, "tools", 1U);
    CHECK(ns_scoped_tools[0].GetString("name") ==
          "mcp__billing__create_invoice");

    ns_h.Register(MakeStaticDynamicTool(
        "mcp__scm__status", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "scm", .description = "Source control repo"},
        "Show working tree status."));
    const auto multi_ns_hit =
        ns_h.Call("tool_search", R"({"query":"ledger"})", "ns_multi");
    REQUIRE(multi_ns_hit.success);
    const auto multi_ns_json = ParseJson(multi_ns_hit.content);
    const auto& multi_ns_tools = RequireArray(multi_ns_json, "tools", 1U);
    std::set<std::string> multi_names;
    for (const auto& t : multi_ns_tools) {
      REQUIRE(t.GetString("name").has_value());
      multi_names.emplace(*t.GetString("name"));
    }
    CHECK(multi_names == std::set<std::string>{"mcp__billing__list_customers"});
  }

  SUBCASE("scheduling waves, offloaded concurrency, cancellation, teardown") {
    ToolHarness h;
    h.Write("doc.txt", "original\n");
    const auto seq = h.Batch(
        {Req("r1", "read", R"({"path":"doc.txt"})"),
         Req("w", "write", R"({"path":"doc.txt","content":"updated\n"})"),
         Req("s", "bash", R"({"command":"echo tail >> doc.txt"})"),
         Req("r2", "read", R"({"path":"doc.txt"})")});
    REQUIRE(seq.size() == 4);
    CheckHas(seq[0].content, "original\n");
    CheckContainsAll(seq[3].content, {"updated\n", "tail\n"});

    EventLoop loop;
    auto pool = OffloadPool::Create(loop, 2);
    REQUIRE(pool.has_value());
    TempDir ws;
    WriteFile(ws.Path() + "/a.txt", "a\n");
    WriteFile(ws.Path() + "/b.txt", "b\n");
    std::vector<std::pair<std::string, Phase>> evs;
    ToolPipeline op{
        loop,
        {.workspace_root = ws.Path(),
         .observer = [&](const auto& c, Phase p) { evs.emplace_back(c.id, p); },
         .offload_pool = pool->get()}};
    const auto oo =
        ExecuteBatchSync(loop, op,
                         Reqs{Req("a", "read", R"({"path":"a.txt"})"),
                              Req("b", "read", R"({"path":"b.txt"})")});
    REQUIRE(oo.size() == 2);
    CHECK(oo[0].success);
    CHECK(oo[1].success);
    REQUIRE(evs.size() == 4);
    CHECK(evs[0] == std::pair<std::string, Phase>{"a", Phase::kStarted});
    CHECK(evs[1] == std::pair<std::string, Phase>{"b", Phase::kStarted});

    // Consecutive write/edit calls targeting distinct canonical paths execute
    // concurrently in the same wave.
    WriteFile(ws.Path() + "/ed.txt", "before\n");
    evs.clear();
    const auto par_we = ExecuteBatchSync(
        loop, op,
        Reqs{
            Req("w1", "write", R"({"path":"w1.txt","content":"one\n"})"),
            Req("e1", "edit",
                R"({"path":"ed.txt","edits":[{"old_text":"before","new_text":"after"}]})"),
            Req("w2", "write", R"({"path":"w2.txt","content":"two\n"})")});
    REQUIRE(par_we.size() == 3U);
    for (const auto& o : par_we) CHECK(o.success);
    CHECK(ReadFile(ws.Path() + "/w1.txt") == "one\n");
    CHECK(ReadFile(ws.Path() + "/ed.txt") == "after\n");
    CHECK(ReadFile(ws.Path() + "/w2.txt") == "two\n");
    REQUIRE(evs.size() == 6U);
    CHECK(evs[0] == std::pair<std::string, Phase>{"w1", Phase::kStarted});
    CHECK(evs[1] == std::pair<std::string, Phase>{"e1", Phase::kStarted});
    CHECK(evs[2] == std::pair<std::string, Phase>{"w2", Phase::kStarted});

    // Consecutive write/edit calls targeting the same canonical path (via
    // lexical normalization or symlink) serialize across waves.
    REQUIRE(::mkdir((ws.Path() + "/sub").c_str(), 0755) == 0);
    REQUIRE(::symlink((ws.Path() + "/same.txt").c_str(),
                      (ws.Path() + "/same_link.txt").c_str()) == 0);
    evs.clear();
    const auto ser_same = ExecuteBatchSync(
        loop, op,
        Reqs{
            Req("s1", "write", R"({"path":"same.txt","content":"v1\n"})"),
            Req("s2", "edit",
                R"({"path":"./sub/../same.txt","edits":[{"old_text":"v1","new_text":"v2"}]})"),
            Req("s3", "edit",
                R"({"path":"same_link.txt","edits":[{"old_text":"v2","new_text":"v3"}]})")});
    REQUIRE(ser_same.size() == 3U);
    for (const auto& o : ser_same) CHECK(o.success);
    CHECK(ReadFile(ws.Path() + "/same.txt") == "v3\n");
    CHECK(evs ==
          std::vector<std::pair<std::string, Phase>>{{"s1", Phase::kStarted},
                                                     {"s1", Phase::kFinished},
                                                     {"s2", Phase::kStarted},
                                                     {"s2", Phase::kFinished},
                                                     {"s3", Phase::kStarted},
                                                     {"s3", Phase::kFinished}});

    // Read <-> write/edit ordering on the same path is preserved, and bash
    // barriers dynamically reflect freshly created symlinks in later waves.
    WriteFile(ws.Path() + "/rw.txt", "v1\n");
    evs.clear();
    const auto rw_ord = ExecuteBatchSync(
        loop, op,
        Reqs{
            Req("r1", "read", R"({"path":"rw.txt"})"),
            Req("w1", "write", R"({"path":"rw.txt","content":"v2\n"})"),
            Req("e1", "edit",
                R"({"path":"rw.txt","edits":[{"old_text":"v2","new_text":"v3"}]})"),
            Req("r2", "read", R"({"path":"rw.txt"})")});
    REQUIRE(rw_ord.size() == 4U);
    for (const auto& o : rw_ord) CHECK(o.success);
    CheckHas(rw_ord[0].content, "v1\n");
    CheckHas(rw_ord[3].content, "v3\n");
    CHECK(evs ==
          std::vector<std::pair<std::string, Phase>>{{"r1", Phase::kStarted},
                                                     {"r1", Phase::kFinished},
                                                     {"w1", Phase::kStarted},
                                                     {"w1", Phase::kFinished},
                                                     {"e1", Phase::kStarted},
                                                     {"e1", Phase::kFinished},
                                                     {"r2", Phase::kStarted},
                                                     {"r2", Phase::kFinished}});

    evs.clear();
    const auto dyn_sym = ExecuteBatchSync(
        loop, op,
        Reqs{
            Req("b1", "bash", R"({"command":"ln -s dyn_a.txt dyn_b.txt"})"),
            Req("dw", "write", R"({"path":"dyn_a.txt","content":"first\n"})"),
            Req("de", "edit",
                R"({"path":"dyn_b.txt","edits":[{"old_text":"first","new_text":"second"}]})")});
    REQUIRE(dyn_sym.size() == 3U);
    for (const auto& o : dyn_sym) CHECK(o.success);
    CHECK(ReadFile(ws.Path() + "/dyn_a.txt") == "second\n");
    CHECK(evs ==
          std::vector<std::pair<std::string, Phase>>{{"b1", Phase::kStarted},
                                                     {"b1", Phase::kFinished},
                                                     {"dw", Phase::kStarted},
                                                     {"dw", Phase::kFinished},
                                                     {"de", Phase::kStarted},
                                                     {"de", Phase::kFinished}});

    h.Write("note.txt", "hi\n");
    std::vector<std::string> starts;
    DynamicTool::CompletionCallback f_a1, f_a2, f_b, f_rw1, f_rw2;
    int an = 0;
    auto reg = [&](const char* n, bool ro, auto cap) {
      h.Register({.schema = {.name = n},
                  .read_only = ro,
                  .start = [&, cap](const auto& r, auto d) -> AsyncOp {
                    starts.push_back(r.id);
                    cap(std::move(d));
                    return {};
                  }});
    };
    reg("mcp__w__ro_a", true,
        [&](auto d) { (++an == 1 ? f_a1 : f_a2) = std::move(d); });
    reg("mcp__w__ro_b", true, [&](auto d) { f_b = std::move(d); });
    reg("mcp__w__rw1", false, [&](auto d) { f_rw1 = std::move(d); });
    reg("mcp__w__rw2", false, [&](auto d) { f_rw2 = std::move(d); });
    std::vector<ToolOutcome> wout;
    const auto wop = h.pipeline.StartBatch(
        Reqs{Req("a1", "mcp__w__ro_a"),
             Req("r1", "read", R"({"path":"note.txt"})"),
             Req("b1", "mcp__w__ro_b"), Req("rw1", "mcp__w__rw1"),
             Req("rw2", "mcp__w__rw2"), Req("a2", "mcp__w__ro_a")},
        [&](auto r) { wout = std::move(r); });
    REQUIRE(f_a1 != nullptr);
    REQUIRE(f_b != nullptr);
    CHECK(f_rw1 == nullptr);
    CHECK(starts == std::vector<std::string>{"a1", "b1"});
    f_b(DynamicToolResult{.content = "b1"});
    CHECK(f_rw1 == nullptr);
    f_a1(DynamicToolResult{.content = "a1"});
    REQUIRE(f_rw1 != nullptr);
    CHECK(f_rw2 == nullptr);
    f_rw1(DynamicToolResult{.content = "rw1"});
    REQUIRE(f_rw2 != nullptr);
    CHECK(f_a2 == nullptr);
    f_rw2(DynamicToolResult{.content = "rw2"});
    REQUIRE(f_a2 != nullptr);
    f_a2(DynamicToolResult{.content = "a2"});
    REQUIRE(h.loop.RunUntil(wop, EventLoop::Now() + 2s).has_value());
    REQUIRE(wout.size() == 6);
    CHECK(wout[0].content == "a1");
    CHECK(wout[1].success);
    CHECK(wout[2].content == "b1");
    CHECK(wout[3].content == "rw1");
    CHECK(wout[4].content == "rw2");
    CHECK(wout[5].content == "a2");

    for (int mode = 0; mode < 3; ++mode) {
      CAPTURE(mode);
      ToolHarness ch;
      int cc = 0, ls = 0;
      std::vector<DynamicTool::CompletionCallback> pend;
      for (const char* n : {"mcp__c__a", "mcp__c__b"})
        ch.Register({.schema = {.name = n},
                     .read_only = true,
                     .start = [&](const auto&, auto d) -> AsyncOp {
                       pend.push_back(std::move(d));
                       return {.op = 0, .cancel = [&] { ++cc; }};
                     }});
      ch.Register({.schema = {.name = "mcp__c__after"},
                   .read_only = false,
                   .start = [&](const auto&, auto d) -> AsyncOp {
                     ++ls;
                     d(DynamicToolResult{.content = "bad"});
                     return {};
                   }});
      const Reqs cs{Req("1", "mcp__c__a"), Req("2", "mcp__c__b"),
                    Req("3", "mcp__c__after")};
      std::vector<ToolOutcome> outs;
      if (mode == 0) {
        const auto id =
            ch.pipeline.StartBatch(cs, [&](auto r) { outs = std::move(r); });
        CHECK(ch.pipeline.Cancel(id));
        REQUIRE(ch.loop.RunUntil(id, EventLoop::Now() + 2s).has_value());
      } else if (mode == 1) {
        CancelSource src;
        auto t =
            StartTask(ch.loop, ch.pipeline.ExecuteBatch(cs, {}, src.Token()),
                      [&](auto r) { outs = std::move(r); });
        src.Cancel();
        REQUIRE(ch.loop.RunUntil(t.op, EventLoop::Now() + 2s).has_value());
      } else {
        auto t = StartTask(ch.loop, ch.pipeline.ExecuteBatch(cs),
                           [&](auto r) { outs = std::move(r); });
        CHECK(ch.pipeline.CancelActive() == 1);
        REQUIRE(ch.loop.RunUntil(t.op, EventLoop::Now() + 2s).has_value());
      }
      REQUIRE(outs.size() == 3);
      for (const auto& o : outs) CheckFail(o, ErrorCode::kCancelled);
      CHECK(cc == 2);
      CHECK(ls == 0);
    }

    ToolHarness sh;
    std::vector<std::pair<std::string, Phase>> sobs;
    sh.pipeline.SetExecutionObserver(
        [&](const auto& r, Phase p) { sobs.emplace_back(r.id, p); });
    int s2 = 0;
    sh.Register({.schema = {.name = "mcp__c__self"},
                 .read_only = true,
                 .start = [&](const auto&, auto) -> AsyncOp {
                   (void)sh.pipeline.CancelActive();
                   return {};
                 }});
    sh.Register({.schema = {.name = "mcp__c__sib"},
                 .read_only = true,
                 .start = [&](const auto&, auto d) -> AsyncOp {
                   ++s2;
                   d(DynamicToolResult{.content = "bad"});
                   return {};
                 }});
    const auto so =
        sh.Batch({Req("s1", "mcp__c__self"), Req("s2", "mcp__c__sib")});
    CHECK(s2 == 0);
    CHECK(so[0].error.code == ErrorCode::kCancelled);
    CHECK(so[1].error.code == ErrorCode::kCancelled);
    CHECK(sobs == std::vector<std::pair<std::string, Phase>>{
                      {"s1", Phase::kStarted}, {"s1", Phase::kFinished}});

    auto mk = [&](OffloadPool* pl = nullptr) {
      return std::make_unique<ToolPipeline>(
          loop, ToolPipeline::Config{.workspace_root = ws.Path(),
                                     .offload_pool = pl});
    };
    auto add = [](ToolPipeline& p, const char* n, bool ro, auto fn) {
      REQUIRE(
          p.RegisterTool(
               {.schema = {.name = n}, .read_only = ro, .start = std::move(fn)})
              .has_value());
    };
    int cancels = 0;
    DynamicTool::CompletionCallback leaked;
    bool bdone = false;
    {
      auto p = mk();
      add(*p, "mcp__t__slow", true, [&](const auto&, auto d) -> AsyncOp {
        leaked = std::move(d);
        return {.op = 0, .cancel = [&] { ++cancels; }};
      });
      (void)p->StartBatch(Reqs{Req("t1", "mcp__t__slow")},
                          [&](auto) { bdone = true; });
      p.reset();
    }
    CHECK(cancels == 1);
    REQUIRE(static_cast<bool>(leaked));
    leaked(DynamicToolResult{.content = "late"});
    REQUIRE(PumpLoopFor(loop, 0ms, 2s).has_value());
    CHECK_FALSE(bdone);

    leaked = {};
    int st2 = 0;
    std::vector<ToolOutcome> douts;
    auto p2 = mk();
    add(*p2, "mcp__t__s1", false, [&](const auto&, auto d) -> AsyncOp {
      leaked = std::move(d);
      return {};
    });
    add(*p2, "mcp__t__s2", false, [&](const auto&, auto d) -> AsyncOp {
      ++st2;
      d(DynamicToolResult{.content = "bad"});
      return {};
    });
    const Reqs ecalls{Req("e1", "mcp__t__s1"), Req("e2", "mcp__t__s2")};
    auto tk = StartTask(loop, p2->ExecuteBatch(ecalls),
                        [&](auto r) { douts = std::move(r); });
    p2.reset();
    REQUIRE(loop.RunUntil(tk.op, EventLoop::Now() + 2s).has_value());
    REQUIRE(static_cast<bool>(leaked));
    CHECK(st2 == 0);
    REQUIRE(douts.size() == 2);
    CHECK(douts[0].error.code == ErrorCode::kCancelled);
    CHECK(douts[1].error.code == ErrorCode::kCancelled);

    auto inl = OffloadPool::CreateInline(loop);
    REQUIRE(inl.has_value());
    WriteFile(ws.Path() + "/off.txt", "d\n");
    bool rdone = false;
    auto p3 = mk(inl->get());
    add(*p3, "mcp__t__boom", true, [&](const auto&, auto) -> AsyncOp {
      p3.reset();
      return {};
    });
    (void)p3->StartBatch(Reqs{Req("o1", "read", R"({"path":"off.txt"})"),
                              Req("o2", "mcp__t__boom")},
                         [&](auto) { rdone = true; });
    CHECK(p3 == nullptr);
    REQUIRE(PumpLoopFor(loop, 0ms, 2s).has_value());
    CHECK_FALSE(rdone);

    leaked = {};
    auto p4 = mk();
    add(*p4, "mcp__t__cd", true, [&](const auto&, auto d) -> AsyncOp {
      leaked = std::move(d);
      return {.op = 0, .cancel = [&] { p4.reset(); }};
    });
    (void)p4->StartBatch(Reqs{Req("cd", "mcp__t__cd")}, [](auto) {});
    CHECK(p4->CancelActive() == 1);
    CHECK(p4 == nullptr);
    REQUIRE(static_cast<bool>(leaked));
  }
}

TEST_CASE("ToolPipeline: edit argument tolerance and read-aware bash spill") {
  SUBCASE("edit accepts stringified edits, single object, and camelCase keys") {
    ToolHarness h;
    h.Write("sample.txt", "one\ntwo\nthree\nfour\n");

    const auto r1 = h.Call(
        "edit",
        R"({"path":"sample.txt","edits":"[{\"oldText\":\"one\",\"newText\":\"ONE\"}]"})");
    REQUIRE(r1.success);
    CHECK(h.ReadDisk("sample.txt") == "ONE\ntwo\nthree\nfour\n");

    const auto r2 = h.Call(
        "edit",
        R"({"path":"sample.txt","edits":{"oldText":"two","newText":"TWO"}})");
    REQUIRE(r2.success);
    CHECK(h.ReadDisk("sample.txt") == "ONE\nTWO\nthree\nfour\n");

    const auto r3 = h.Call(
        "edit", R"({"path":"sample.txt","oldText":"three","newText":"THREE"})");
    REQUIRE(r3.success);
    CHECK(h.ReadDisk("sample.txt") == "ONE\nTWO\nTHREE\nfour\n");

    const auto r4 = h.Call(
        "edit", R"({"path":"sample.txt","old_text":"four","new_text":"FOUR"})");
    REQUIRE(r4.success);
    CHECK(h.ReadDisk("sample.txt") == "ONE\nTWO\nTHREE\nFOUR\n");
  }

  SUBCASE("bash truncation hint omits read(...) when read tool is disabled") {
    ToolHarness h{{.bash = {.max_output_lines = 4U, .max_output_chars = 200U},
                   .selection = {.exclude_tools = {"read"}}}};
    CHECK_FALSE(h.HasActive("read"));
    const auto out = h.Call("bash", R"({"command":"seq 1 50"})");
    REQUIRE(out.success);
    CheckHas(out.content, "Full output:");
    CheckLacks(out.content, "use read(");
  }

  SUBCASE(
      "edit/write silent external-modification guard, fuzzy feedback, and "
      "hardlink serialization") {
    ToolHarness h;
    h.Write("guarded.cpp", "int a = 1;\nint b = 2;\n");

    // Unread file can be written directly without forcing a read first.
    REQUIRE(
        h.Call("write", R"({"path":"fresh.txt","content":"v1\n"})").success);

    // Reading records FileIdentity; external modification blocks stale edit.
    REQUIRE(h.Call("read", R"({"path":"guarded.cpp"})").success);
    h.Write("guarded.cpp", "int a = 1;\nint b = 2;\nint c = 3;\n");
    const auto stale_edit = h.Call(
        "edit",
        R"({"path":"guarded.cpp","edits":[{"old_text":"int a = 1;","new_text":"int a = 10;"}]})");
    CHECK_FALSE(stale_edit.success);
    CheckHas(stale_edit.error.message, "modified externally");

    // Re-reading refreshes FileIdentity and allows edit + consecutive edit.
    REQUIRE(h.Call("read", R"({"path":"guarded.cpp"})").success);
    REQUIRE(
        h.Call(
             "edit",
             R"({"path":"guarded.cpp","edits":[{"old_text":"int a = 1;","new_text":"int a = 10;"}]})")
            .success);
    REQUIRE(
        h.Call(
             "edit",
             R"({"path":"guarded.cpp","edits":[{"old_text":"int b = 2;","new_text":"int b = 20;"}]})")
            .success);
    CHECK(h.ReadDisk("guarded.cpp") ==
          "int a = 10;\nint b = 20;\nint c = 3;\n");

    // Fuzzy and indent-shifted edits surface concise match feedback.
    h.Write("indented.cpp", "void f() {\n    int x = 1;\n    int y = 2;\n}\n");
    const auto ind_res = h.Call(
        "edit",
        R"({"path":"indented.cpp","edits":[{"old_text":"int x = 1;\nint y = 2;","new_text":"int x = 10;\nint y = 20;"}]})");
    REQUIRE(ind_res.success);
    CheckContainsAll(ind_res.content,
                     {"at line 2", "matched with normalized indentation"});

    h.Write("trailing.txt", "alpha   \nbeta\n");
    const auto fz_res = h.Call(
        "edit",
        R"({"path":"trailing.txt","edits":[{"old_text":"alpha","new_text":"ALPHA"}]})");
    REQUIRE(fz_res.success);
    CHECK(fz_res.content == "edited trailing.txt");

    h.Write("smartq.txt", "say \xE2\x80\x9Chi\xE2\x80\x9D\n");
    const auto sq_res = h.Call(
        "edit",
        R"({"path":"smartq.txt","edits":[{"old_text":"say \"hi\"","new_text":"say \"bye\""}]})");
    REQUIRE(sq_res.success);
    CheckContainsAll(
        sq_res.content,
        {"at line 1", "matched with fuzzy whitespace/punctuation"});

    // Hardlinked paths serialize in a batch instead of racing.
    h.Write("link_a.txt", "first\nsecond\n");
    REQUIRE(::link(h.Path("link_a.txt").c_str(),
                   h.Path("link_b.txt").c_str()) == 0);
    const auto link_outs = ExecuteBatchSync(
        h.loop, h.pipeline,
        Reqs{
            Req("la", "edit",
                R"({"path":"link_a.txt","edits":[{"old_text":"first","new_text":"FIRST"}]})"),
            Req("lb", "edit",
                R"({"path":"link_b.txt","edits":[{"old_text":"second","new_text":"SECOND"}]})"),
        });
    REQUIRE(link_outs.size() == 2U);
    CHECK(link_outs[0].success);
    CHECK(link_outs[1].success);
  }

  SUBCASE(
      "native grep/find traversal, regex prefilter soundness, and glob "
      "subtree pruning") {
    ToolHarness h;
    h.Write(".gitignore", "ignored_dir/\n");
    h.Write("ignored_dir/skip.ts", "export function hiddenFn() {}\n");
    for (int i = 0; i < 6; ++i) {
      const std::string pkg = "packages/p" + std::to_string(i);
      h.Write(pkg + "/src/mod.ts", "export async function handler_" +
                                       std::to_string(i) +
                                       "() {}\n"
                                       "const alt = \"foo_" +
                                       std::to_string(i) +
                                       "\";\n"
                                       "const opt = \"ac\";\n");
      h.Write(pkg + "/src/mod.test.ts",
              "test('t" + std::to_string(i) + "', () => {});\n");
    }
    h.Write("docs/guide.test.ts", "should be pruned by packages/** glob\n");

    // Regex with required literal prefilter ("function").
    const auto rx_fn = h.Call(
        "grep",
        R"({"pattern":"export\\s+(async\\s+)?function\\s+handler_[0-9]+\\("})");
    REQUIRE(rx_fn.success);
    CheckContainsAll(rx_fn.content, {"packages/p0/src/mod.ts:1: ",
                                     "packages/p5/src/mod.ts:1: "});
    CheckLacks(rx_fn.content, "ignored_dir");

    // Top-level alternation must NOT drop matches via prefilter.
    const auto rx_alt = h.Call("grep", R"({"pattern":"handler_0|foo_5"})");
    REQUIRE(rx_alt.success);
    CheckContainsAll(rx_alt.content, {"packages/p0/src/mod.ts:1: ",
                                      "packages/p5/src/mod.ts:2: "});

    // Optional quantifier ('b?') must NOT drop "ac".
    const auto rx_opt = h.Call("grep", R"({"pattern":"ab?c"})");
    REQUIRE(rx_opt.success);
    CheckHas(rx_opt.content, "packages/p0/src/mod.ts:3: ");

    // Leading-segment glob pruning excludes docs/ and keeps packages/** tests.
    const auto find_tests =
        h.Call("find", R"({"pattern":"packages/**/src/**/*.test.ts"})");
    REQUIRE(find_tests.success);
    CheckContainsAll(find_tests.content, {"packages/p0/src/mod.test.ts",
                                          "packages/p5/src/mod.test.ts"});
    CheckLacks(find_tests.content, "docs/guide.test.ts");
  }
}

namespace selection_tests {
using namespace pike::test;
using namespace pike::tools;
using Names = std::vector<std::string>;

TEST_CASE(
    "Tool Selection follows Pi allowlists, modifiers and hard exclusions") {
  for (bool all : {true, false}) {
    for (const std::string entry : {"read", "+read"}) {
      ToolHarness h{{.selection = {.no_tools = all,
                                   .no_builtin_tools = !all,
                                   .cli_tools = Names{entry}}}};
      h.Register(
          MakeStaticDynamicTool("extension", "ok", ToolExposure::kDirect));
      CHECK(h.HasActive("read"));
      CHECK_FALSE(h.HasActive("write"));
      CHECK(h.HasActive("extension") == (!all && entry == "+read"));
    }
  }
  ToolHarness h{{.selection = {.cli_tools = Names{"read", "tool_search"},
                               .exclude_tools = {"mcp__deny__*"}}}};
  for (auto name :
       {"mcp__demo__ping", "mcp__deny__ping", "read_mcp_resource"}) {
    h.Register(MakeStaticDynamicTool(name, "pong", ToolExposure::kDeferred));
  }
  h.Register(
      MakeStaticDynamicTool("mcp__demo__direct", "ok", ToolExposure::kDirect));
  CHECK(h.pipeline.HasTool("mcp__demo__direct"));
  CHECK_FALSE(h.HasActive("mcp__demo__direct"));
  CHECK(h.pipeline.HasTool("read_mcp_resource"));
  CHECK_FALSE(h.pipeline.HasTool("mcp__deny__ping"));
  h.pipeline.ApplyMcpAutoActivation(true, true);
  CHECK_FALSE(h.HasActive("codemode"));
  CHECK_FALSE(h.HasActive("tool_call"));
  CHECK_FALSE(h.Call("mcp__demo__ping", "{}").success);
  REQUIRE(h.Call("tool_search", R"({"query":"ping"})").success);
  CHECK(h.Call("mcp__demo__ping", "{}").success);
  CHECK_FALSE(h.Call("mcp__deny__ping", "{}").success);
  ToolHarness filtered{{.selection = {.cli_tools = Names{"mcp__demo__*"}}}};
  filtered.Register(MakeStaticDynamicTool("read_mcp_resource", "ok",
                                          ToolExposure::kDeferred));
  filtered.Register(
      MakeStaticDynamicTool("mcp__demo__direct", "ok", ToolExposure::kDirect));
  filtered.Register(
      MakeStaticDynamicTool("mcp__demo__ping", "ok", ToolExposure::kDeferred));
  CHECK_FALSE(filtered.pipeline.HasTool("read_mcp_resource"));
  CHECK(filtered.HasActive("mcp__demo__direct"));
  CHECK_FALSE(filtered.HasActive("mcp__demo__ping"));
}

TEST_CASE("Tool Selection promotes once and revokes on exposure change") {
  ToolHarness h{
      {.selection = {.cli_tools = Names{"-codemode", "-read", "+read"}}}};
  h.pipeline.ApplyMcpAutoActivation(true, true);
  CHECK(h.HasActive("read"));
  CHECK(h.HasActive("codemode"));
  h.Register(MakeStaticDynamicTool("mcp__demo__ping", "pong",
                                   ToolExposure::kCodemode));
  REQUIRE(h.Call("tool_search", R"({"query":"ping"})").success);
  const auto before = h.pipeline.ToolSchemas();
  REQUIRE(h.HasActive("mcp__demo__ping"));
  CHECK(h.pipeline.UpdateToolExposure("mcp__demo__ping",
                                      ToolExposure::kCodemode));
  CHECK(h.pipeline.ToolSchemas() == before);
  CHECK(h.Call("mcp__demo__ping", "{}").success);
  CHECK(
      h.pipeline.UpdateToolExposure("mcp__demo__ping", ToolExposure::kDirect));
  CHECK(h.pipeline.UpdateToolExposure("mcp__demo__ping",
                                      ToolExposure::kDeferred));
  CHECK_FALSE(h.Call("mcp__demo__ping", "{}").success);
  CHECK(
      h.pipeline.UpdateToolExposure("mcp__demo__ping", ToolExposure::kHidden));
  CHECK_FALSE(h.HasActive("mcp__demo__ping"));
}
TEST_CASE(
    "Tool Selection preserves order and adds only new defaults on reload") {
  ToolHarness h{
      {.selection = {.settings_default_tools = Names{"read", "bash"}}}};
  h.pipeline.ReloadDefaultTools(Names{"bash", "read", "ls", "read"});
  CHECK(h.pipeline.ActiveToolNames() == Names{"read", "bash", "ls"});

  h.pipeline.ReloadDefaultTools(Names{"read", "edit"});
  CHECK(h.pipeline.ActiveToolNames() == Names{"read", "bash", "ls", "edit"});
  h.pipeline.ReloadDefaultTools(Names{"read", "edit"});
  CHECK(h.pipeline.ActiveToolNames() == Names{"read", "bash", "ls", "edit"});
  h.Register(
      MakeStaticDynamicTool("mcp__demo__late", "ok", ToolExposure::kDirect));
  const auto outcomes =
      h.Batch({{.id = "stale", .name = "mcp__demo__late", .arguments = "{}"}},
              {.declared_tools = Names{"read", "bash", "ls", "edit"}});
  REQUIRE(outcomes.size() == 1);
  CHECK_FALSE(outcomes[0].success);
  CHECK(h.Call("mcp__demo__late", "{}").success);
}

TEST_CASE("Tool Selection respects an allowlist in codemode-only mode") {
  ToolHarness h{{.codemode = {.mode = CodemodeMode::kOnly},
                 .selection = {.cli_tools = Names{"read"},
                               .implicit_activate_codemode = true}}};
  h.pipeline.ApplyMcpAutoActivation(true, true);
  CHECK(h.pipeline.ActiveToolNames() == Names{"read"});
  CHECK(FindToolSchema(h.pipeline, "read").has_value());
  ToolHarness all{
      {.codemode = {.mode = CodemodeMode::kOnly},
       .selection = {.no_builtin_tools = true, .cli_tools = Names{"*"}}}};
  CHECK(all.HasActive("codemode"));
  CHECK(all.HasActive("read"));
  CHECK_FALSE(FindToolSchema(all.pipeline, "read").has_value());
}
TEST_CASE(
    "Tool Selection restores recorded order when MCP connects out of order") {
  ToolHarness h{
      {.selection = {.settings_default_tools = Names{"read", "bash"}}}};
  const Names order{"read", "mcp__a__lookup", "bash", "mcp__b__lookup"};
  h.pipeline.RestoreToolSelection(
      {.active = order, .promoted = {order[1], order[3]}});
  CHECK(h.pipeline.MayDeclareMcpTools(
      {.stdio = {.name = "a"}, .exposure = ToolExposure::kDeferred}));
  CHECK_FALSE(h.pipeline.MayDeclareMcpTools(
      {.stdio = {.name = "c"}, .exposure = ToolExposure::kDeferred}));
  for (const auto& name : {order[3], order[1]})
    h.Register(MakeStaticDynamicTool(name, "ok", ToolExposure::kDeferred));
  CHECK(h.pipeline.ActiveToolNames() == order);
  CHECK_FALSE(h.pipeline.MayDeclareMcpTools(
      {.stdio = {.name = "a"}, .exposure = ToolExposure::kDeferred}));
}
}  // namespace selection_tests

TEST_CASE(
    "Tool Selection honors current defaults, explicit additions and exclusions "
    "during restoration") {
  using List = std::vector<std::string>;
  ToolHarness restored{
      {.selection = {.settings_default_tools = List{"read", "ls"}}}};
  restored.pipeline.RestoreToolSelection({.active = {"bash", "read"}});
  CHECK(restored.pipeline.ActiveToolNames() == List{"read", "ls"});
  ToolHarness selected{
      {.selection = {.no_tools = true,
                     .cli_tools = List{"+mcp__docs__lookup"}}}};
  CHECK(selected.pipeline.MayDeclareMcpTools(
      {.stdio = {.name = "docs"}, .exposure = ToolExposure::kDeferred}));
  selected.Register(MakeStaticDynamicTool("mcp__docs__lookup", "ok",
                                          ToolExposure::kDeferred));
  CHECK(selected.Call("mcp__docs__lookup", "{}").success);
  CHECK(selected.pipeline.ActiveToolNames() == List{"mcp__docs__lookup"});
  ToolHarness excluded{{.selection = {.cli_tools = List{"mcp__docs__lookup"},
                                      .exclude_tools = {"mcp__docs__lookup"}}}};
  CHECK_FALSE(excluded.pipeline.MayDeclareMcpTools(
      {.stdio = {.name = "docs"}, .exposure = ToolExposure::kDirect}));
  ToolHarness spaced{{.selection = {.settings_default_tools = List{
                                        "  -mcp__docs__lookup ", " -write "}}}};
  spaced.Register(
      MakeStaticDynamicTool("mcp__docs__lookup", "ok", ToolExposure::kDirect));
  CHECK_FALSE(spaced.HasActive("mcp__docs__lookup"));
  CHECK_FALSE(spaced.HasActive("write"));
}
