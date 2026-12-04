#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::ErrorCode;
using pike::EventLoop;
using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;
using pike::test::ExecuteBatchSync;
using pike::test::FindToolSchema;
using pike::test::MakeReadArgs;
using pike::test::MakeStaticDynamicTool;
using pike::test::ParseBashDetails;
using pike::test::PumpLoopFor;
using pike::test::PumpUntil;
using pike::test::ReadFile;
using pike::test::RequireField;
using pike::test::RunTaskSync;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::ToolDetails;
using pike::test::ToolHarness;
using pike::test::ToolParameters;
using pike::test::WriteFile;
using pike::tools::DynamicTool;
using pike::tools::DynamicToolResult;
using pike::tools::ToolCallRequest;
using pike::tools::ToolErrorPresentation;
using pike::tools::ToolExposure;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

class ScopedChildSubreaper {
 public:
  ScopedChildSubreaper() {
    REQUIRE(::prctl(PR_GET_CHILD_SUBREAPER, &prev_, 0L, 0L, 0L) == 0);
    REQUIRE(::prctl(PR_SET_CHILD_SUBREAPER, 1L, 0L, 0L, 0L) == 0);
  }
  ~ScopedChildSubreaper() {
    CHECK(::prctl(PR_SET_CHILD_SUBREAPER, static_cast<long>(prev_), 0L, 0L,
                  0L) == 0);
  }
  ScopedChildSubreaper(const ScopedChildSubreaper&) = delete;
  ScopedChildSubreaper& operator=(const ScopedChildSubreaper&) = delete;

 private:
  int prev_{0};
};

void CheckSwapToctouRejected(std::string_view tool, std::string_view filename,
                             std::string_view init_inside,
                             std::string_view init_outside,
                             std::string_view args) {
  TempDir ws, outside;
  EventLoop loop;
  const std::string inside_path = ws.Path() + "/" + std::string{filename};
  const std::string secret_path = outside.Path() + "/secret.txt";
  WriteFile(inside_path, init_inside);
  WriteFile(secret_path, init_outside);
  bool swapped = false;
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .observer = [&](const ToolCallRequest& call,
                       ToolPipeline::ExecutionPhase phase) {
         if (call.id == "swap" &&
             phase == ToolPipeline::ExecutionPhase::kStarted && !swapped) {
           swapped = ::unlink(inside_path.c_str()) == 0 &&
                     ::symlink(secret_path.c_str(), inside_path.c_str()) == 0;
         }
       }}};
  const std::vector<ToolCallRequest> calls{{.id = "swap",
                                            .name = std::string{tool},
                                            .arguments = std::string{args}}};
  const auto out = ExecuteBatchSync(loop, pipe, calls);
  REQUIRE(swapped);
  REQUIRE(out.size() == 1U);
  CHECK_FALSE(out[0].success);
  CHECK(out[0].error.code == ErrorCode::kInvalidArgument);
  CHECK(ReadFile(secret_path) == init_outside);
}

}  // namespace

TEST_CASE(
    "ToolPipeline validation: schema, unknown tools, and batch isolation") {
  ToolHarness h;
  h.Write("keep.txt", "keep me\n");

  SUBCASE("rejects invalid arguments and unknown tool names") {
    constexpr std::array<std::array<const char*, 3>, 13> cases{{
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
        {"edit top-level snake", "edit",
         R"({"path":"keep.txt","old_text":"keep","new_text":"x"})"},
        {"edit camelCase entry", "edit",
         R"({"path":"keep.txt","edits":[{"oldText":"keep","newText":"x"}]})"},
        {"edit empty array", "edit", R"({"path":"keep.txt","edits":[]})"},
        {"edit empty old_text", "edit",
         R"({"path":"keep.txt","edits":[{"old_text":"","new_text":"x"}]})"},
    }};
    for (const auto& [name, tool, args] : cases) {
      CAPTURE(name);
      const auto out = h.Call(tool, args, name);
      CHECK_FALSE(out.success);
      CHECK(out.error.code == ErrorCode::kToolValidationFailed);
    }
  }

  SUBCASE("write requires content but accepts an empty string") {
    const auto missing = h.Call("write", R"({"path":"keep.txt"})", "c_missing");
    CHECK_FALSE(missing.success);
    CHECK(missing.error.code == ErrorCode::kToolValidationFailed);
    CHECK(h.ReadDisk("keep.txt") == "keep me\n");

    CHECK(h.Call("write", R"({"path":"empty.txt","content":""})", "c_empty")
              .success);
    CHECK(h.ReadDisk("empty.txt").empty());
  }

  SUBCASE("a validation failure does not stop later calls in the same batch") {
    const auto batch = h.Batch(
        {{.id = "bad", .name = "nope", .arguments = "{}"},
         {.id = "ok", .name = "read", .arguments = R"({"path":"keep.txt"})"}});
    REQUIRE(batch.size() == 2);
    CHECK_FALSE(batch[0].success);
    CHECK(batch[1].success);
  }
}

TEST_CASE("ToolPipeline resolves default tool selection modifiers") {
  ToolHarness h;
  h.Register(MakeStaticDynamicTool("mcp__extra__ping", "pong",
                                   ToolExposure::kDeferred));

  h.pipeline.ConfigureToolSelection(
      {.settings_default_tools =
           std::vector<std::string>{"+mcp__extra__ping", "-write"}});
  for (std::string_view on : {"read", "edit", "bash", "mcp__extra__ping"}) {
    CAPTURE(on);
    CHECK(h.HasActive(on));
  }
  for (std::string_view off : {"write", "tool_search"}) {
    CAPTURE(off);
    CHECK_FALSE(h.HasActive(off));
  }

  h.pipeline.ConfigureToolSelection(
      {.settings_default_tools = std::vector<std::string>{
           "read", "bash", "edit", "write", "+grep", "-write"}});
  CHECK(h.pipeline.ActiveToolNames() ==
        std::vector<std::string>{"read", "bash", "edit", "grep"});

  h.pipeline.ConfigureToolSelection(
      {.settings_default_tools = std::vector<std::string>{}});
  CHECK(h.pipeline.ActiveToolNames().empty());

  ToolHarness bg{{.bash = {.background_tasks_enabled = true},
                  .selection = {.settings_default_tools =
                                    std::vector<std::string>{"-write"}}}};
  CHECK(bg.HasActive("bash_stop"));
  CHECK(bg.HasActive("read"));
  CHECK_FALSE(bg.HasActive("write"));
}

TEST_CASE("ToolPipeline publishes schemas by tool name") {
  ToolHarness h;
  const auto schemas = h.pipeline.ToolSchemas();
  REQUIRE(schemas.size() == 5);
  std::set<std::string> names;
  for (const auto& s : schemas) names.insert(s.name);
  CHECK(names ==
        std::set<std::string>{"read", "bash", "edit", "write", "codemode"});

  const auto read_sc = ToolParameters(h.pipeline, "read");
  CHECK(RequireField(read_sc, "properties").Contains("offset"));
  CHECK_FALSE(RequireField(read_sc, "properties").Contains("line_offset"));

  const auto bash_sc = ToolParameters(h.pipeline, "bash");
  CHECK(RequireField(bash_sc, "properties").Contains("timeout"));
  CHECK_FALSE(RequireField(bash_sc, "properties").Contains("timeout_ms"));

  const auto edit = ToolParameters(h.pipeline, "edit");
  const auto& edits_prop =
      RequireField(RequireField(edit, "properties"), "edits");
  const auto& items = RequireField(edits_prop, "items");
  const auto* item_schema = &items;
  if (const auto ref = items.GetString("$ref")) {
    item_schema =
        &RequireField(RequireField(edit, "$defs"),
                      ref->substr(std::string_view{"#/$defs/"}.size()));
  }
  const auto& edit_item_props = RequireField(*item_schema, "properties");
  CHECK(edit_item_props.Contains("old_text"));
  CHECK_FALSE(edit_item_props.Contains("oldText"));
  for (std::string_view t : {"grep", "find", "ls", "tool_search"}) {
    CAPTURE(t);
    CHECK(h.pipeline.HasTool(t));
  }
  CHECK_FALSE(h.pipeline.HasTool("read_file"));

  h.pipeline.SetActiveTools({"read", "grep", "find", "ls"});
  const auto grep = ToolParameters(h.pipeline, "grep");
  const auto& gprops = RequireField(grep, "properties");
  CHECK(gprops.Contains("ignore_case"));
  CHECK(RequireField(gprops, "limit").GetInt64("minimum") == 1);
  CHECK(RequireField(gprops, "context").GetInt64("minimum") == 0);
  CHECK(grep.GetBool("additionalProperties") == false);

  for (const char* tool : {"find", "ls"}) {
    CAPTURE(tool);
    const auto sc = ToolParameters(h.pipeline, tool);
    CHECK(RequireField(RequireField(sc, "properties"), "limit")
              .GetInt64("minimum") == 1);
    CHECK(sc.GetBool("additionalProperties") == false);
  }
  const auto ls_sc = ToolParameters(h.pipeline, "ls");
  const auto* ls_req = ls_sc.GetArray("required");
  REQUIRE(ls_req != nullptr);
  CHECK(ls_req->empty());
  CHECK(edits_prop.GetInt64("minItems") == 1);
  CHECK(edit.GetBool("additionalProperties") == false);
  CHECK(item_schema->GetBool("additionalProperties") == false);
}

TEST_CASE(
    "ToolPipeline resolves relative paths against the updated workspace") {
  ToolHarness h;
  TempDir second;
  h.Write("where.txt", "first\n");
  WriteFile(second.Path() + "/where.txt", "second\n");
  CHECK(h.Read(R"({"path":"where.txt"})", "r1").content.find("first\n") !=
        std::string::npos);
  h.pipeline.UpdateWorkspaceRoot(second.Path());
  CHECK(h.pipeline.WorkspaceRoot() == second.Path());
  CHECK(h.Read(R"({"path":"where.txt"})", "r2").content.find("second\n") !=
        std::string::npos);

  h.pipeline.UpdateWorkspaceRoot(second.Path() + "/missing");
  const auto invalid = h.Read(R"({"path":"where.txt"})", "r3");
  CHECK_FALSE(invalid.success);
  CHECK(invalid.error.code == ErrorCode::kInvalidArgument);
}

TEST_CASE(
    "ToolPipeline path resolution: unconfined paths, tilde, and symlinks") {
  ToolHarness h;
  TempDir outside;
  const std::string out_secret = outside.Path() + "/secret.txt";
  WriteFile(out_secret, "outside text\n");
  h.Write("ok.txt", "in\n");

  SUBCASE("resolves absolute paths, parent traversal and the @ prefix") {
    const std::string rel =
        "../" + outside.Path().substr(outside.Path().find_last_of('/') + 1) +
        "/secret.txt";
    CHECK(h.Read(MakeReadArgs(rel), "rel").content.find("outside text\n") !=
          std::string::npos);
    CHECK(h.Read(MakeReadArgs(out_secret), "abs")
              .content.find("outside text\n") != std::string::npos);
    CHECK(h.Read(R"({"path":"@sub/../ok.txt"})", "at").content.find("in\n") !=
          std::string::npos);
  }

  SUBCASE("expands tilde using the current home directory") {
    const ScopedEnv home("HOME", outside.Path());
    const auto tilde = h.Read(R"({"path":"~/secret.txt"})", "tilde");
    CHECK(tilde.success);
    CHECK(tilde.content.find("outside text\n") != std::string::npos);
  }

  SUBCASE(
      "follows file and directory links and preserves dangling links on "
      "write") {
    REQUIRE(::symlink(out_secret.c_str(), h.Path("link.txt").c_str()) == 0);
    REQUIRE(::symlink(outside.Path().c_str(), h.Path("linkdir").c_str()) == 0);
    REQUIRE(::symlink((outside.Path() + "/dangling_target.txt").c_str(),
                      h.Path("dangling.txt").c_str()) == 0);

    CHECK(
        h.Call(
             "edit",
             R"({"path":"link.txt","edits":[{"old_text":"outside","new_text":"sym"}]})",
             "e1")
            .success);
    CHECK(ReadFile(out_secret) == "sym text\n");
    struct stat st{};
    REQUIRE(::lstat(h.Path("link.txt").c_str(), &st) == 0);
    CHECK(S_ISLNK(st.st_mode));

    CHECK(
        h.Call(
             "edit",
             R"({"path":"linkdir/secret.txt","edits":[{"old_text":"sym","new_text":"dir"}]})",
             "e2")
            .success);
    CHECK(ReadFile(out_secret) == "dir text\n");

    CHECK(h.Call("write", R"({"path":"dangling.txt","content":"via link\n"})",
                 "w1")
              .success);
    CHECK(ReadFile(outside.Path() + "/dangling_target.txt") == "via link\n");
    REQUIRE(::lstat(h.Path("dangling.txt").c_str(), &st) == 0);
    CHECK(S_ISLNK(st.st_mode));
  }
}

TEST_CASE(
    "ToolPipeline write: parents, overwrite, atomic mode, non-regular, and "
    "TOCTOU") {
  SUBCASE(
      "creates missing parents, overwrites, and preserves executable mode") {
    ToolHarness h;
    REQUIRE(h.Call("write",
                   R"({"path":"deep/nested/file.txt","content":"created\n"})",
                   "w1")
                .success);
    CHECK(h.ReadDisk("deep/nested/file.txt") == "created\n");

    const std::string script = h.Path("run.sh");
    WriteFile(script, "#!/bin/sh\necho old\n");
    REQUIRE(::chmod(script.c_str(), 0755) == 0);
    REQUIRE(h.Call("write",
                   R"({"path":"run.sh","content":"#!/bin/sh\necho new\n"})",
                   "w2")
                .success);
    struct stat st{};
    REQUIRE(::stat(script.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0755);

    std::error_code ec;
    std::set<std::filesystem::path> names;
    for (std::filesystem::directory_iterator it(h.workspace.Path(), ec), end;
         it != end; it.increment(ec)) {
      REQUIRE_FALSE(ec);
      names.insert(it->path().filename());
    }
    REQUIRE_FALSE(ec);
    CHECK(names == std::set<std::filesystem::path>{"deep", "run.sh"});
  }

  SUBCASE("rejects FIFO, directory, and Unix socket without blocking") {
    ToolHarness h;
    const std::string fifo = h.Path("sink.fifo");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    pike::UniqueFd reader(
        ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    REQUIRE(reader.Valid());
    REQUIRE(::mkdir(h.Path("dir").c_str(), 0755) == 0);

    const std::string sock = h.Path("sock");
    pike::UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(fd.Valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.c_str(), sock.size() + 1);
    REQUIRE(::bind(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);

    for (const auto& [path, check_code] :
         std::array<std::pair<const char*, bool>, 3>{
             {{"sink.fifo", true}, {"dir", false}, {"sock", true}}}) {
      CAPTURE(path);
      const auto out = h.Call(
          "write", std::string{R"({"path":")"} + path + R"(","content":"x"})",
          path);
      CHECK_FALSE(out.success);
      if (check_code) CHECK(out.error.code == ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE("rejects FIFO or symlink swapped after authorization") {
    TempDir ws;
    EventLoop loop;
    const std::string fifo = ws.Path() + "/late.fifo";
    pike::UniqueFd reader;
    bool planted = false;
    ToolPipeline fifo_pipe{
        loop,
        {.workspace_root = ws.Path(),
         .observer = [&](const ToolCallRequest& call,
                         ToolPipeline::ExecutionPhase phase) {
           if (call.id == "plant" &&
               phase == ToolPipeline::ExecutionPhase::kStarted && !planted &&
               ::mkfifo(fifo.c_str(), 0644) == 0) {
             reader.Reset(
                 ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
             planted = reader.Valid();
           }
         }}};
    const std::vector<ToolCallRequest> plant_c{
        {.id = "plant",
         .name = "write",
         .arguments = R"({"path":"late.fifo","content":"pwned\n"})"}};
    const auto plant_out = ExecuteBatchSync(loop, fifo_pipe, plant_c);
    REQUIRE(planted);
    REQUIRE(plant_out.size() == 1);
    CHECK_FALSE(plant_out[0].success);
    CHECK(plant_out[0].error.code == ErrorCode::kInvalidArgument);

    CheckSwapToctouRejected("write", "victim.txt", "inside\n", "outside\n",
                            R"({"path":"victim.txt","content":"pwned\n"})");
  }
}

TEST_CASE(
    "ToolPipeline edit: multi-edit, unified diff, atomic failure, mode, and "
    "TOCTOU") {
  SUBCASE(
      "applies unique & multi-edit against original content with unified "
      "diff") {
    ToolHarness h;
    std::string initial;
    for (int i = 1; i <= 20; ++i) initial += "line-" + std::to_string(i) + "\n";
    h.Write("multi.txt", initial);
    const auto diff = h.Call(
        "edit",
        R"({"path":"multi.txt","edits":[{"old_text":"line-2\n","new_text":"LINE-2\n"},{"old_text":"line-18\n","new_text":"LINE-18\n"}]})",
        "diff");
    REQUIRE(diff.success);
    CHECK(diff.content.starts_with("edited multi.txt (2 edits)\n"));
    CheckContainsAll(diff.content,
                     {"@@ -1,5 +1,5 @@\n", "@@ -15,6 +15,6 @@\n"});

    h.Write("swap.txt", "one two\n");
    REQUIRE(
        h.Call(
             "edit",
             R"({"path":"swap.txt","edits":[{"old_text":"one","new_text":"two"},{"old_text":"two","new_text":"three"}]})",
             "swap")
            .success);
    CHECK(h.ReadDisk("swap.txt") == "two three\n");

    const std::string script = h.Path("run.sh");
    WriteFile(script, "#!/bin/sh\necho old\n");
    REQUIRE(::chmod(script.c_str(), 0755) == 0);
    REQUIRE(
        h.Call(
             "edit",
             R"({"path":"run.sh","edits":[{"old_text":"old","new_text":"new"}]})",
             "mode")
            .success);
    struct stat st{};
    REQUIRE(::stat(script.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0755);
  }

  SUBCASE(
      "missing, ambiguous, overlapping, or partial-fail edits leave file "
      "untouched") {
    ToolHarness h;
    h.Write("code.txt", "abcde\ndup\ndup\n");
    for (
        const auto* args : {
            R"({"path":"code.txt","edits":[{"old_text":"missing","new_text":"x"}]})",
            R"({"path":"code.txt","edits":[{"old_text":"dup","new_text":"x"}]})",
            R"({"path":"code.txt","edits":[{"old_text":"abc","new_text":"x"},{"old_text":"bcd","new_text":"y"}]})",
            R"({"path":"code.txt","edits":[{"old_text":"abcde","new_text":"X"},{"old_text":"nope","new_text":"Y"}]})",
        }) {
      CAPTURE(args);
      const auto out = h.Call("edit", args, "bad");
      CHECK_FALSE(out.success);
      CHECK(out.error.code == ErrorCode::kToolExecutionFailed);
      CHECK(h.ReadDisk("code.txt") == "abcde\ndup\ndup\n");
    }
    const auto missing = h.Call(
        "edit",
        R"({"path":"nope.txt","edits":[{"old_text":"a","new_text":"b"}]})",
        "nope");
    CHECK_FALSE(missing.success);
    CHECK(missing.error.code == ErrorCode::kNotFound);
    CHECK(::access(h.Path("nope.txt").c_str(), F_OK) != 0);
  }

  SUBCASE("rejects target swapped after authorization") {
    CheckSwapToctouRejected(
        "edit", "code.txt", "inside text\n", "outside text\n",
        R"({"path":"code.txt","edits":[{"old_text":"outside","new_text":"pwned"}]})");
  }
}

TEST_CASE(
    "ToolPipeline bash: execution, timeout, CancelActive, env isolation, and "
    "output governance") {
  SUBCASE("runs in workspace, merges output, isolates errors, and cancels") {
    ToolHarness h;
    h.Write("here.txt", "x");
    const auto cwd = h.Bash(R"({"command":"test -f here.txt && pwd"})", "c2");
    REQUIRE(cwd.success);
    CHECK(cwd.content.find(h.workspace.Path()) != std::string::npos);

    const auto streams = h.Bash(
        R"({"command":"printf '1:out\\n'; printf '2:err\\n' >&2; printf '3:out\\n'; printf '4:err\\n' >&2"})",
        "c3");
    REQUIRE(streams.success);
    CHECK(streams.content == "1:out\n2:err\n3:out\n4:err\n");
    CHECK(streams.content.find("[stderr]") == std::string::npos);

    const auto batch = h.Batch(
        {{.id = "f", .name = "bash", .arguments = R"({"command":"exit 1"})"},
         {.id = "ok",
          .name = "bash",
          .arguments = R"({"command":"echo survived"})"}});
    REQUIRE(batch.size() == 2);
    CHECK_FALSE(batch[0].success);
    CHECK(batch[1].success);
    CHECK(batch[1].content.find("survived") != std::string::npos);

    bool cancel_reported = false;
    const auto timer = h.loop.ScheduleTimerAfter(
        50ms, [&] { cancel_reported = h.pipeline.CancelActive() == 1; });
    const auto cancelled = h.Bash(R"({"command":"sleep 30","timeout":3})", "c");
    (void)h.loop.CancelTimer(timer);
    CHECK(cancel_reported);
    CHECK_FALSE(cancelled.success);
    CHECK(cancelled.error.code == ErrorCode::kCancelled);
    CHECK(h.pipeline.CancelActive() == 0);
  }

  SUBCASE(
      "isolates PIKE_* session env vars across sequential and overlapping "
      "batches") {
    ToolHarness h{{.bash_session_env = {.session_id = "default-sess",
                                        .session_locator = "/tmp/default.jsonl",
                                        .model = "default-model",
                                        .reasoning_level = "low",
                                        .provider = "default-provider"}}};
    const std::string cmd =
        R"({"command":"printf '[%s|%s|%s|%s|%s]' \"$PIKE_SESSION_ID\" \"$PIKE_SESSION_LOCATOR\" \"$PIKE_MODEL\" \"$PIKE_REASONING_LEVEL\" \"$PIKE_PROVIDER\""})";
    const auto a = h.Bash(cmd, "env",
                          {.bash_session_env = pike::tools::BashSessionEnv{
                               .session_id = "s-a",
                               .session_locator = "/tmp/a.jsonl",
                               .model = "m-a",
                               .reasoning_level = "high",
                               .provider = "p-a"}});
    REQUIRE(a.success);
    CHECK(a.content.find("[s-a|/tmp/a.jsonl|m-a|high|p-a]") !=
          std::string::npos);
    CHECK(h.Bash(cmd, "env")
              .content.find(
                  "[default-sess|/tmp/"
                  "default.jsonl|default-model|low|default-provider]") !=
          std::string::npos);
    CHECK(
        h.Bash(cmd, "env", {.bash_session_env = pike::tools::BashSessionEnv{}})
            .content.find("[||||]") != std::string::npos);

    std::optional<std::vector<ToolOutcome>> out1, out2;
    const std::vector<ToolCallRequest> slow{
        {.id = "slow",
         .name = "bash",
         .arguments =
             R"({"command":"sleep 0.03; printf '[%s]' \"$PIKE_SESSION_ID\""})"}};
    const std::vector<ToolCallRequest> fast{
        {.id = "fast",
         .name = "bash",
         .arguments = R"({"command":"printf '[%s]' \"$PIKE_SESSION_ID\""})"}};
    const auto op1 = h.pipeline.StartBatch(
        slow,
        {.bash_session_env = pike::tools::BashSessionEnv{.session_id = "ov-1"}},
        [&](auto r) { out1 = std::move(r); });
    const auto op2 = h.pipeline.StartBatch(
        fast,
        {.bash_session_env = pike::tools::BashSessionEnv{.session_id = "ov-2"}},
        [&](auto r) { out2 = std::move(r); });
    const auto dl = EventLoop::Now() + 10s;
    if (!out2) (void)h.loop.RunUntil(op2, dl);
    if (!out1) (void)h.loop.RunUntil(op1, dl);
    REQUIRE(out1.has_value());
    REQUIRE(out2.has_value());
    CHECK((*out1)[0].content.find("[ov-1]") != std::string::npos);
    CHECK((*out2)[0].content.find("[ov-2]") != std::string::npos);
  }

  SUBCASE("output governance: artifacts, byte/line/mega spills, ANSI, binary") {
    // 1. Session artifacts spill + size match
    ToolHarness art{
        {.bash = {.max_output_lines = 40U, .max_output_chars = 2048U},
         .bash_session_env = {.session_id = "sess-spill"}},
        /*with_artifacts=*/true};
    const auto art_out = art.Bash(
        R"({"command":"python3 -c 'for i in range(600): print(f\"LINE_{i:04d}_\" + \"x\" * 40)'"})",
        "big");
    REQUIRE(art_out.success);
    REQUIRE(art_out.spilled_output_path.has_value());
    CHECK(art_out.spilled_output_path->starts_with(art.artifacts.Path()));
    CHECK(art_out.raw_byte_size > 16 * 1024);
    const auto adet = ParseBashDetails(art_out);
    CHECK(adet.truncated);
    CHECK(adet.spill_path == art_out.spilled_output_path);
    const auto read_art = art.ReadSpill(*art_out.spilled_output_path, 300, 1);
    REQUIRE(read_art.success);
    CHECK(read_art.content.find("300\xE2\x86\x92LINE_0299_") !=
          std::string::npos);
    CHECK(RequireField(ToolDetails(read_art), "file_identity")
              .GetUint64("size") ==
          static_cast<std::uint64_t>(art_out.raw_byte_size));

    // 2. Byte budget spill
    ToolHarness cap{
        {.bash = {.max_output_chars = 512U, .max_output_est_tokens = 128U}}};
    const auto big_b = cap.Bash(
        R"({"command":"i=1; while [ $i -le 120 ]; do echo \"item-$i-abcdef\"; i=$((i+1)); done"})",
        "bb");
    REQUIRE(big_b.success);
    CheckContainsAll(big_b.content, {"item-1-abcdef\n", "item-120-abcdef\n"});
    REQUIRE(big_b.spilled_output_path.has_value());
    CHECK(cap.ReadSpill(*big_b.spilled_output_path, 60, 1)
              .content.find("60\xE2\x86\x92item-60-abcdef\n") !=
          std::string::npos);

    // 3. Default line budget head+tail & long UTF-8 lossy
    ToolHarness def;
    const auto big_l = def.Bash(
        R"({"command":"i=1; while [ $i -le 2200 ]; do echo \"L$i\"; i=$((i+1)); done"})",
        "bl");
    REQUIRE(big_l.success);
    CheckContainsAll(big_l.content, {"L250\n", "L451\n", "L2200\n"});
    CheckContainsNone(big_l.content, {"L251\n", "L450\n"});
    REQUIRE(big_l.spilled_output_path.has_value());
    const auto ldet = ParseBashDetails(big_l);
    CHECK(ldet.truncated);
    CHECK(ldet.total_lines == 2200U);
    CHECK(ldet.spill_path == big_l.spilled_output_path);

    const auto long_u = def.Bash(
        R"({"command":"python3 -c 'import sys; sys.stdout.buffer.write(b\"head\\xff\" + b\"a\" * 2100 + b\"\\nend\\n\")'"})",
        "lu");
    REQUIRE(long_u.success);
    CheckContainsAll(long_u.content, {"head\xEF\xBF\xBD", "\nend\n"});
    CHECK(long_u.content.find(std::string(2050, 'a')) == std::string::npos);
    CHECK(ParseBashDetails(long_u).lossy);

    // 4. ANSI streaming & binary suppression
    std::string observed;
    def.pipeline.SetOutputObserver(
        [&](const pike::tools::ToolOutputChunk& c) { observed += c.text; });
    const auto ansi = def.Bash(
        R"({"command":"printf '\\033[31m10%%\\r\\033[32m100%%\\033[0m\\n'"})",
        "ansi_live");
    REQUIRE(ansi.success);
    CHECK(ansi.content == "100%\n");
    CHECK(observed == "100%\n");

    observed.clear();
    const auto bin = def.Bash(
        R"({"command":"printf 'abc\\000def\\000ghi'; exit 2"})", "bin");
    CHECK_FALSE(bin.success);
    CHECK(bin.error.code == ErrorCode::kSubprocessFailed);
    CHECK(bin.content.find("Command exited with code 2") != std::string::npos);
    CHECK_FALSE(bin.spilled_output_path.has_value());
    CHECK(observed.empty());
    const auto bdet = ParseBashDetails(bin);
    CHECK(bdet.binary);
    CHECK(bdet.total_bytes == 11U);
    CHECK(bdet.execution_stop == "exited");
    CHECK(bdet.exit_code == std::optional<int>{2});
    CHECK_FALSE(bdet.spill_path.has_value());

    // 5. Bounded spill compaction
    ToolHarness cmp{{.bash = {.max_output_lines = 10U,
                              .max_output_chars = 512U,
                              .max_output_est_tokens = 128U,
                              .spill_compact_watermark_bytes = 8192U,
                              .spill_head_bytes = 1024U,
                              .spill_tail_bytes = 2048U},
                     .bash_session_env = {.session_id = "sess-compact"}},
                    /*with_artifacts=*/true};
    const auto cmp_out = cmp.Bash(
        R"({"command":"python3 -c 'for i in range(1, 501): print(f\"BUILD-{i:04d}-\" + \"x\" * 40)'"})",
        "verbose_build");
    REQUIRE(cmp_out.success);
    REQUIRE(cmp_out.spilled_output_path.has_value());
    CHECK(ParseBashDetails(cmp_out).spill_elided_bytes > 0U);
    const auto read_cmp = cmp.ReadSpill(*cmp_out.spilled_output_path);
    REQUIRE(read_cmp.success);
    const auto cmp_sz =
        RequireField(ToolDetails(read_cmp), "file_identity").GetUint64("size");
    REQUIRE(cmp_sz.has_value());
    CHECK(*cmp_sz < 8192U);
    CHECK(read_cmp.content.find("[Output file truncated:") !=
          std::string::npos);

    // 6. Single mega-line UTF-8/CJK codepoint slicing
    ToolHarness mega{{.bash = {.max_output_lines = 40U,
                               .max_output_chars = 128U,
                               .max_output_est_tokens = 64U}}};
    const auto mega_out = mega.Bash(
        R"({"command":"python3 -c 'import sys; sys.stdout.write(\"HEAD-\" + \"漢字\" * 300 + \"-TAIL\\n\")'"})",
        "mega_cjk");
    REQUIRE(mega_out.success);
    CheckContainsAll(mega_out.content,
                     {"HEAD-", "chars omitted from line 1 ...]", "-TAIL\n"});
    CHECK(mega_out.content.find("\xEF\xBF\xBD") == std::string::npos);
    REQUIRE(mega_out.spilled_output_path.has_value());
    const auto mdet = ParseBashDetails(mega_out);
    CHECK(mdet.truncated);
    CHECK_FALSE(mdet.lossy);
    CHECK(mdet.total_lines == 1U);
    CHECK(mdet.budget_used.lines == 1U);
    CHECK(mdet.budget_used.chars <= 128U);
    CHECK(mdet.budget_used.est_tokens <= 64U);

    // 7. Spill failure preserves exit 0 outcome
    TempDir err_ws;
    const std::string blocker = err_ws.Path() + "/not_a_dir";
    WriteFile(blocker, "blocker");
    ToolHarness err_h{{.workspace_root = err_ws.Path(),
                       .bash = {.max_output_lines = 8U},
                       .artifacts_dir = blocker,
                       .bash_session_env = {.session_id = "sess-err"}}};
    const auto err_out = err_h.Bash(
        R"({"command":"i=1; while [ $i -le 30 ]; do echo \"line-$i\"; i=$((i+1)); done"})",
        "spill_err");
    REQUIRE(err_out.success);
    CHECK_FALSE(err_out.spilled_output_path.has_value());
    CheckContainsAll(err_out.content, {"line-1\n", "line-30\n"});
    const auto edet = ParseBashDetails(err_out);
    CHECK(edet.execution_stop == "exited");
    CHECK(edet.exit_code == std::optional<int>{0});
    CHECK(edet.truncated);
    CHECK_FALSE(edet.spill_path.has_value());
    REQUIRE(edet.spill_error.has_value());
    CHECK(!edet.spill_error->empty());
  }
}

TEST_CASE("ToolPipeline lists, finds, and searches workspace files") {
  EventLoop loop;
  auto pool = pike::OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());
  TempDir ws;
  ToolPipeline pipeline{
      loop, {.workspace_root = ws.Path(), .offload_pool = pool->get()}};
  auto call = [&](std::string id, std::string name, std::string args) {
    const std::vector<ToolCallRequest> c{{.id = std::move(id),
                                          .name = std::move(name),
                                          .arguments = std::move(args)}};
    const auto out = ExecuteBatchSync(loop, pipeline, c);
    REQUIRE(out.size() == 1U);
    return out[0];
  };

  SUBCASE(
      "search includes hidden files and sees changes made by earlier calls") {
    const std::vector<ToolCallRequest> mut_calls{
        {.id = "w1",
         .name = "write",
         .arguments =
             R"json({"path":"src/calc.rs","content":"fn add(a: i32, b: i32) -> i32 {\n    a + b\n}\n"})json"},
        {.id = "e1",
         .name = "edit",
         .arguments =
             R"json({"path":"src/calc.rs","edits":[{"old_text":"a + b","new_text":"a.saturating_add(b)"}]})json"},
        {.id = "w2",
         .name = "write",
         .arguments = R"({"path":"src/helper.py","content":"NEEDLE\n"})"},
        {.id = "w3",
         .name = "write",
         .arguments = R"({"path":".hidden","content":"s\n"})"},
    };
    for (const auto& o : ExecuteBatchSync(loop, pipeline, mut_calls)) {
      REQUIRE(o.success);
    }
    CHECK(call("ls", "ls", R"({"path":"."})").content.find(".hidden") !=
          std::string::npos);
    CHECK(call("find", "find", R"({"pattern":"*.rs"})")
              .content.find("src/calc.rs") != std::string::npos);
    CHECK(call("grep", "grep", R"({"pattern":"needle","ignore_case":true})")
              .content.find("helper.py:1:") != std::string::npos);
  }

  SUBCASE("search works without external programs and can be cancelled") {
    pike::test::WriteFileWithParents(ws.Path() + "/src/calc.rs",
                                     "line one\nsaturating_add\n");
    WriteFile(ws.Path() + "/src/helper.py", "NEEDLE\n");
    const ScopedEnv path("PATH", "");
    const std::vector<ToolCallRequest> fb_calls{
        {.id = "fg",
         .name = "grep",
         .arguments = R"({"pattern":"saturating_add"})"},
        {.id = "ff", .name = "find", .arguments = R"({"pattern":"*.py"})"},
    };
    const auto fb = ExecuteBatchSync(loop, pipeline, fb_calls);
    REQUIRE(fb.size() == 2);
    CHECK(fb[0].success);
    CHECK(fb[0].content.find("calc.rs:2:") != std::string::npos);
    CHECK(fb[1].success);
    CHECK(fb[1].content.find("src/helper.py") != std::string::npos);

    pike::CancelSource cancel_src;
    cancel_src.Cancel();
    const auto cancelled = RunTaskSync(
        loop, pipeline.ExecuteBatch(fb_calls, {}, cancel_src.Token()), 2s);
    REQUIRE(cancelled.size() == 2);
    CHECK(cancelled[0].error.code == ErrorCode::kCancelled);
  }

  SUBCASE("spills large grep output to session artifacts when threshold hits") {
    TempDir artifacts;
    std::string big_file;
    big_file.reserve(4000);
    for (int i = 0; i < 60; ++i) {
      big_file += "MATCH_TOKEN_line_" + std::to_string(i) + "_" +
                  std::string(40, 'z') + "\n";
    }
    WriteFile(ws.Path() + "/big_grep.txt", big_file);
    ToolPipeline spill_pipe{
        loop,
        {.workspace_root = ws.Path(),
         .artifacts_dir = artifacts.Path(),
         .spillover_threshold_bytes = 512U,
         .bash_session_env = {.session_id = "sess-grep-spill"},
         .offload_pool = pool->get()}};
    const std::vector<ToolCallRequest> c{
        {.id = "grep_spill_1",
         .name = "grep",
         .arguments =
             R"({"pattern":"MATCH_TOKEN_line_","path":"big_grep.txt"})"}};
    const auto outs = ExecuteBatchSync(loop, spill_pipe, c);
    REQUIRE(outs.size() == 1U);
    const auto& out = outs[0];
    REQUIRE(out.success);
    REQUIRE(out.spilled_output_path.has_value());
    CHECK(out.spilled_output_path->starts_with(artifacts.Path()));
    CHECK(out.raw_byte_size > 512U);
    CheckContainsAll(out.content,
                     {"MATCH_TOKEN_line_0_", "MATCH_TOKEN_line_59_", "bytes / ",
                      "full output saved at "});
    const std::string spilled = ReadFile(*out.spilled_output_path);
    CHECK(spilled.size() == out.raw_byte_size);
    CHECK(spilled.find("MATCH_TOKEN_line_30_") != std::string::npos);
  }
}

TEST_CASE(
    "ToolPipeline discovers deferred tools and applies selection to new "
    "registrations") {
  ToolHarness h;
  h.Register(MakeStaticDynamicTool("mcp__billing__create_invoice", "inv_001",
                                   ToolExposure::kDeferred, true, std::nullopt,
                                   "Create a customer invoice for billing"));
  CHECK_FALSE(
      FindToolSchema(h.pipeline, "mcp__billing__create_invoice").has_value());

  h.pipeline.ConfigureToolSelection({.cli_tools = std::vector<std::string>{
                                         "+grep", "+tool_search", "-write"}});
  CHECK(FindToolSchema(h.pipeline, "grep").has_value());
  CHECK(FindToolSchema(h.pipeline, "tool_search").has_value());
  CHECK_FALSE(FindToolSchema(h.pipeline, "write").has_value());

  std::vector<std::string> promoted;
  h.pipeline.SetToolsActivatedObserver(
      [&](std::vector<pike::ai::ToolSchema> a) {
        for (const auto& s : a) promoted.push_back(s.name);
      });
  REQUIRE(
      h.Call("tool_search", R"({"query":"customer invoice"})", "ts").success);
  CHECK(FindToolSchema(h.pipeline, "mcp__billing__create_invoice").has_value());
  CHECK(promoted == std::vector<std::string>{"mcp__billing__create_invoice"});

  h.pipeline.ConfigureToolSelection(
      {.cli_tools = std::vector<std::string>{"-mcp__late__direct",
                                             "+mcp__late__deferred"}});
  h.Register(
      MakeStaticDynamicTool("mcp__late__direct", "ok", ToolExposure::kDirect));
  h.Register(MakeStaticDynamicTool("mcp__late__deferred", "ok",
                                   ToolExposure::kDeferred));
  CHECK_FALSE(FindToolSchema(h.pipeline, "mcp__late__direct").has_value());
  CHECK(FindToolSchema(h.pipeline, "mcp__late__deferred").has_value());

  h.pipeline.ConfigureToolSelection({.no_tools = true});
  CHECK(h.pipeline.ToolSchemas().empty());
}

TEST_CASE(
    "ToolPipeline dynamic tools: registration, validation, failure isolation, "
    "and unregister") {
  ToolHarness h;
  auto ok_start = MakeStaticDynamicTool("tmp", "ok").start;

  struct BadReg {
    const char* name;
    const char* params;
    bool has_start;
    ErrorCode code;
  };
  for (const auto& tc : std::array<BadReg, 5>{{
           {"read", "", true, ErrorCode::kAlreadyExists},
           {"", "", true, ErrorCode::kInvalidArgument},
           {"mcp__f__x", "", false, ErrorCode::kInvalidArgument},
           {"mcp__f__x", "{oops", true, ErrorCode::kInvalidArgument},
           {"mcp__f__x", "[1]", true, ErrorCode::kInvalidArgument},
       }}) {
    CAPTURE(tc.name);
    CAPTURE(tc.params);
    CHECK(h.pipeline
              .RegisterTool(
                  {.schema = {.name = tc.name, .parameters_json = tc.params},
                   .start = tc.has_start ? ok_start : decltype(ok_start){}})
              .error()
              .code == tc.code);
  }

  int echo_calls = 0;
  h.Register(
      {.schema = {.name = "mcp__f__echo"},
       .start = [&](const ToolCallRequest& req,
                    DynamicTool::CompletionCallback done) -> pike::AsyncOp {
         ++echo_calls;
         done(DynamicToolResult{.content = "echo:" + req.arguments});
         return {};
       }});
  const auto echo_schema = ToolParameters(h.pipeline, "mcp__f__echo");
  REQUIRE(echo_schema.AsObject() != nullptr);
  CHECK(echo_schema.AsObject()->size() == 1U);
  CHECK(echo_schema.GetString("type") == "object");
  CHECK(
      h.pipeline
          .RegisterTool({.schema = {.name = "mcp__f__echo"}, .start = ok_start})
          .error()
          .code == ErrorCode::kAlreadyExists);

  CHECK(h.Call("mcp__f__echo", "{oops", "bad1").error.code ==
        ErrorCode::kToolValidationFailed);
  CHECK(h.Call("mcp__f__echo", "[1]", "bad2").error.code ==
        ErrorCode::kToolValidationFailed);
  CHECK(echo_calls == 0);
  CHECK(h.Call("mcp__f__echo", "", "empty").content == "echo:");
  CHECK(h.Call("mcp__f__echo", R"({"x":1})", "ok").content ==
        R"(echo:{"x":1})");

  h.Register(
      {.schema = {.name = "mcp__f__timeout"},
       .start = [](const ToolCallRequest&,
                   DynamicTool::CompletionCallback done) -> pike::AsyncOp {
         done(pike::Fail(ErrorCode::kTimeout, "timed out"));
         return {};
       }});
  const auto batch =
      h.Batch({{.id = "1", .name = "mcp__f__timeout", .arguments = "{}"},
               {.id = "2", .name = "mcp__f__echo", .arguments = "{}"}});
  REQUIRE(batch.size() == 2);
  CHECK(batch[0].error.code == ErrorCode::kTimeout);
  CHECK(batch[1].success);

  CHECK(h.pipeline.UnregisterTool("mcp__f__echo"));
  CHECK_FALSE(h.pipeline.UnregisterTool("mcp__f__echo"));
  CHECK_FALSE(h.pipeline.HasTool("mcp__f__echo"));
  CHECK(h.Call("mcp__f__echo", "{}", "gone").error.code ==
        ErrorCode::kToolValidationFailed);
}

TEST_CASE(
    "ToolPipeline scheduling: read-only waves run concurrently while mutations "
    "serialize") {
  SUBCASE(
      "mutations serialize in request order and reads observe prior "
      "mutations") {
    ToolHarness h;
    h.Write("doc.txt", "original\n");
    const auto seq = h.Batch(
        {{.id = "r1", .name = "read", .arguments = R"({"path":"doc.txt"})"},
         {.id = "w",
          .name = "write",
          .arguments = R"({"path":"doc.txt","content":"updated\n"})"},
         {.id = "s",
          .name = "bash",
          .arguments = R"({"command":"echo tail >> doc.txt"})"},
         {.id = "r2", .name = "read", .arguments = R"({"path":"doc.txt"})"}});
    REQUIRE(seq.size() == 4);
    CHECK(seq[0].content.find("original\n") != std::string::npos);
    CheckContainsAll(seq[3].content, {"updated\n", "tail\n"});
  }

  SUBCASE("offloaded read-only calls dispatch concurrently on the reactor") {
    EventLoop loop;
    auto pool = pike::OffloadPool::Create(loop, 2);
    REQUIRE(pool.has_value());
    TempDir ws;
    WriteFile(ws.Path() + "/a.txt", "a\n");
    WriteFile(ws.Path() + "/b.txt", "b\n");
    std::vector<std::pair<std::string, ToolPipeline::ExecutionPhase>> events;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = ws.Path(),
         .observer =
             [&](const ToolCallRequest& c, ToolPipeline::ExecutionPhase p) {
               events.emplace_back(c.id, p);
             },
         .offload_pool = pool->get()}};
    const std::vector<ToolCallRequest> calls{
        {.id = "a", .name = "read", .arguments = R"({"path":"a.txt"})"},
        {.id = "b", .name = "read", .arguments = R"({"path":"b.txt"})"}};
    const auto out = ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(out.size() == 2);
    CHECK(out[0].success);
    CHECK(out[1].success);
    using Phase = ToolPipeline::ExecutionPhase;
    REQUIRE(events.size() == 4);
    CHECK(events[0] == std::pair<std::string, Phase>{"a", Phase::kStarted});
    CHECK(events[1] == std::pair<std::string, Phase>{"b", Phase::kStarted});
  }

  SUBCASE(
      "read-only dynamic wave runs concurrently; mutating tools serialize") {
    ToolHarness h;
    h.Write("note.txt", "hi\n");
    std::vector<std::string> starts;
    DynamicTool::CompletionCallback f_a1, f_a2, f_b, f_rw1, f_rw2;
    int a_n = 0;
    auto reg = [&](const char* name, bool ro, auto capture) {
      h.Register({.schema = {.name = name},
                  .read_only = ro,
                  .start = [&, capture](const ToolCallRequest& req,
                                        DynamicTool::CompletionCallback done)
                      -> pike::AsyncOp {
                    starts.push_back(req.id);
                    capture(std::move(done));
                    return {};
                  }});
    };
    reg("mcp__w__ro_a", true,
        [&](auto d) { (++a_n == 1 ? f_a1 : f_a2) = std::move(d); });
    reg("mcp__w__ro_b", true, [&](auto d) { f_b = std::move(d); });
    reg("mcp__w__rw1", false, [&](auto d) { f_rw1 = std::move(d); });
    reg("mcp__w__rw2", false, [&](auto d) { f_rw2 = std::move(d); });

    const std::vector<ToolCallRequest> calls{
        {.id = "a1", .name = "mcp__w__ro_a", .arguments = "{}"},
        {.id = "r1", .name = "read", .arguments = R"({"path":"note.txt"})"},
        {.id = "b1", .name = "mcp__w__ro_b", .arguments = "{}"},
        {.id = "rw1", .name = "mcp__w__rw1", .arguments = "{}"},
        {.id = "rw2", .name = "mcp__w__rw2", .arguments = "{}"},
        {.id = "a2", .name = "mcp__w__ro_a", .arguments = "{}"},
    };
    std::vector<ToolOutcome> outcomes;
    const auto op =
        h.pipeline.StartBatch(calls, [&](auto r) { outcomes = std::move(r); });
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

    REQUIRE(h.loop.RunUntil(op, EventLoop::Now() + 2s).has_value());
    REQUIRE(outcomes.size() == 6);
    CHECK(outcomes[0].content == "a1");
    CHECK(outcomes[1].success);
    CHECK(outcomes[2].content == "b1");
    CHECK(outcomes[3].content == "rw1");
    CHECK(outcomes[4].content == "rw2");
    CHECK(outcomes[5].content == "a2");
  }
}

TEST_CASE(
    "ToolPipeline cancellation and teardown: waves, tokens, and re-entrant "
    "destruction") {
  SUBCASE(
      "cancelling parallel wave via Cancel(op), CancelToken, and "
      "CancelActive") {
    ToolHarness h;
    int cancelled_count = 0, later_starts = 0;
    std::vector<DynamicTool::CompletionCallback> pending;
    for (const char* name : {"mcp__c__a", "mcp__c__b"}) {
      h.Register(
          {.schema = {.name = name},
           .read_only = true,
           .start = [&](const ToolCallRequest&,
                        DynamicTool::CompletionCallback done) -> pike::AsyncOp {
             pending.push_back(std::move(done));
             return {.op = 0, .cancel = [&] { ++cancelled_count; }};
           }});
    }
    h.Register(
        {.schema = {.name = "mcp__c__after"},
         .read_only = false,
         .start = [&](const ToolCallRequest&,
                      DynamicTool::CompletionCallback done) -> pike::AsyncOp {
           ++later_starts;
           done(DynamicToolResult{.content = "bad"});
           return {};
         }});

    const std::vector<ToolCallRequest> calls{
        {.id = "1", .name = "mcp__c__a", .arguments = "{}"},
        {.id = "2", .name = "mcp__c__b", .arguments = "{}"},
        {.id = "3", .name = "mcp__c__after", .arguments = "{}"},
    };
    auto check_cancelled = [&](const std::vector<ToolOutcome>& outs) {
      REQUIRE(outs.size() == 3);
      for (const auto& o : outs) {
        CHECK_FALSE(o.success);
        CHECK(o.error.code == ErrorCode::kCancelled);
      }
      CHECK(cancelled_count == 2);
      CHECK(later_starts == 0);
    };

    SUBCASE("Cancel(op)") {
      std::vector<ToolOutcome> outs;
      const auto op =
          h.pipeline.StartBatch(calls, [&](auto r) { outs = std::move(r); });
      CHECK(h.pipeline.Cancel(op));
      REQUIRE(h.loop.RunUntil(op, EventLoop::Now() + 2s).has_value());
      check_cancelled(outs);
    }
    SUBCASE("CancelToken") {
      pike::CancelSource src;
      std::vector<ToolOutcome> outs;
      auto t = pike::StartTask(h.loop,
                               h.pipeline.ExecuteBatch(calls, {}, src.Token()),
                               [&](auto r) { outs = std::move(r); });
      src.Cancel();
      REQUIRE(h.loop.RunUntil(t.op, EventLoop::Now() + 2s).has_value());
      check_cancelled(outs);
    }
    SUBCASE("CancelActive") {
      std::vector<ToolOutcome> outs;
      auto t = pike::StartTask(h.loop, h.pipeline.ExecuteBatch(calls),
                               [&](auto r) { outs = std::move(r); });
      CHECK(h.pipeline.CancelActive() == 1);
      REQUIRE(h.loop.RunUntil(t.op, EventLoop::Now() + 2s).has_value());
      check_cancelled(outs);
    }
  }

  SUBCASE("synchronous cancel in wave sibling skips remaining siblings") {
    ToolHarness h;
    std::vector<std::pair<std::string, ToolPipeline::ExecutionPhase>> observed;
    h.pipeline.SetExecutionObserver(
        [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase p) {
          observed.emplace_back(req.id, p);
        });
    int second_starts = 0;
    h.Register({.schema = {.name = "mcp__c__self"},
                .read_only = true,
                .start = [&](const ToolCallRequest&,
                             DynamicTool::CompletionCallback) -> pike::AsyncOp {
                  (void)h.pipeline.CancelActive();
                  return {};
                }});
    h.Register(
        {.schema = {.name = "mcp__c__sib"},
         .read_only = true,
         .start = [&](const ToolCallRequest&,
                      DynamicTool::CompletionCallback done) -> pike::AsyncOp {
           ++second_starts;
           done(DynamicToolResult{.content = "bad"});
           return {};
         }});
    const auto outs =
        h.Batch({{.id = "s1", .name = "mcp__c__self", .arguments = "{}"},
                 {.id = "s2", .name = "mcp__c__sib", .arguments = "{}"}});
    CHECK(second_starts == 0);
    CHECK(outs[0].error.code == ErrorCode::kCancelled);
    CHECK(outs[1].error.code == ErrorCode::kCancelled);
    using Phase = ToolPipeline::ExecutionPhase;
    CHECK(observed == std::vector<std::pair<std::string, Phase>>{
                          {"s1", Phase::kStarted}, {"s1", Phase::kFinished}});
  }

  SUBCASE(
      "destroying pipeline cancels ops, settles awaited calls, and handles "
      "re-entrant teardown") {
    EventLoop loop;
    TempDir ws;
    auto make_pipe = [&](pike::OffloadPool* pool = nullptr) {
      return std::make_unique<ToolPipeline>(
          loop, ToolPipeline::Config{.workspace_root = ws.Path(),
                                     .offload_pool = pool});
    };

    // 1. Destroying pipeline suppresses late StartBatch callback
    int cancels = 0;
    DynamicTool::CompletionCallback leaked;
    bool batch_done = false;
    {
      auto p = make_pipe();
      REQUIRE(p->RegisterTool({.schema = {.name = "mcp__t__slow"},
                               .read_only = true,
                               .start = [&](const ToolCallRequest&,
                                            DynamicTool::CompletionCallback d)
                                   -> pike::AsyncOp {
                                 leaked = std::move(d);
                                 return {.op = 0, .cancel = [&] { ++cancels; }};
                               }})
                  .has_value());
      const std::vector<ToolCallRequest> c{
          {.id = "t1", .name = "mcp__t__slow", .arguments = "{}"}};
      (void)p->StartBatch(c, [&](auto) { batch_done = true; });
      p.reset();
    }
    CHECK(cancels == 1);
    REQUIRE(static_cast<bool>(leaked));
    leaked(DynamicToolResult{.content = "late"});
    REQUIRE(PumpLoopFor(loop, 0ms, 2s).has_value());
    CHECK_FALSE(batch_done);

    // 2. Destroying pipeline settles awaited ExecuteBatch calls
    leaked = {};
    int step2_starts = 0;
    std::vector<ToolOutcome> outs;
    auto p2 = make_pipe();
    REQUIRE(p2->RegisterTool({.schema = {.name = "mcp__t__s1"},
                              .start = [&](const ToolCallRequest&,
                                           DynamicTool::CompletionCallback d)
                                  -> pike::AsyncOp {
                                leaked = std::move(d);
                                return {};
                              }})
                .has_value());
    REQUIRE(p2->RegisterTool({.schema = {.name = "mcp__t__s2"},
                              .start = [&](const ToolCallRequest&,
                                           DynamicTool::CompletionCallback d)
                                  -> pike::AsyncOp {
                                ++step2_starts;
                                d(DynamicToolResult{.content = "bad"});
                                return {};
                              }})
                .has_value());
    const std::vector<ToolCallRequest> e_calls{
        {.id = "e1", .name = "mcp__t__s1", .arguments = "{}"},
        {.id = "e2", .name = "mcp__t__s2", .arguments = "{}"}};
    auto task = pike::StartTask(loop, p2->ExecuteBatch(e_calls),
                                [&](auto r) { outs = std::move(r); });
    p2.reset();
    REQUIRE(loop.RunUntil(task.op, EventLoop::Now() + 2s).has_value());
    REQUIRE(static_cast<bool>(leaked));
    CHECK(step2_starts == 0);
    REQUIRE(outs.size() == 2);
    CHECK(outs[0].error.code == ErrorCode::kCancelled);
    CHECK(outs[1].error.code == ErrorCode::kCancelled);

    // 3. Re-entrant destroy during tool startup suppresses batch callback
    auto pool = pike::OffloadPool::CreateInline(loop);
    REQUIRE(pool.has_value());
    WriteFile(ws.Path() + "/off.txt", "d\n");
    bool reentrant_done = false;
    auto p3 = make_pipe(pool->get());
    REQUIRE(
        p3->RegisterTool(
              {.schema = {.name = "mcp__t__boom"},
               .read_only = true,
               .start = [&](const ToolCallRequest&,
                            DynamicTool::CompletionCallback) -> pike::AsyncOp {
                 p3.reset();
                 return {};
               }})
            .has_value());
    const std::vector<ToolCallRequest> boom_c{
        {.id = "o1", .name = "read", .arguments = R"({"path":"off.txt"})"},
        {.id = "o2", .name = "mcp__t__boom", .arguments = "{}"}};
    (void)p3->StartBatch(boom_c, [&](auto) { reentrant_done = true; });
    CHECK(p3 == nullptr);
    REQUIRE(PumpLoopFor(loop, 0ms, 2s).has_value());
    CHECK_FALSE(reentrant_done);

    // 4. Cancel callback destroys pipeline
    leaked = {};
    auto p4 = make_pipe();
    REQUIRE(p4->RegisterTool({.schema = {.name = "mcp__t__cd"},
                              .read_only = true,
                              .start = [&](const ToolCallRequest&,
                                           DynamicTool::CompletionCallback d)
                                  -> pike::AsyncOp {
                                leaked = std::move(d);
                                return {.op = 0, .cancel = [&] { p4.reset(); }};
                              }})
                .has_value());
    const std::vector<ToolCallRequest> cd_c{
        {.id = "cd", .name = "mcp__t__cd", .arguments = "{}"}};
    (void)p4->StartBatch(cd_c, [](auto) {});
    CHECK(p4->CancelActive() == 1);
    CHECK(p4 == nullptr);
    REQUIRE(static_cast<bool>(leaked));
  }
}

TEST_CASE(
    "ToolPipeline bash retains output from timed-out and orphaned processes") {
  SUBCASE("timeout sends SIGTERM first and lets cooperative child flush") {
    ToolHarness h;
    const auto started = EventLoop::Now();
    const auto out = h.Bash(
        R"({"command":"trap 'echo cleaned; exit 0' TERM; echo armed; sleep 60 >/dev/null 2>&1 & wait","timeout":0.15})",
        "t_coop");
    CHECK(EventLoop::Now() - started < 1500ms);
    CHECK_FALSE(out.success);
    CHECK(out.error.code == ErrorCode::kTimeout);
    CHECK(out.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CheckContainsAll(out.content,
                     {"armed\n", "cleaned\n", "Command timed out after"});
  }

  SUBCASE(
      "a failed shell reports its exit status and stops descendants holding "
      "its output open") {
    const ScopedChildSubreaper subreaper;
    ToolHarness h;
    const auto started = EventLoop::Now();
    const auto out =
        h.Bash(R"({"command":"sleep 60 & echo $!; echo fail; exit 1"})",
               "orphan_fail");
    const auto elapsed = EventLoop::Now() - started;
    CHECK(elapsed >= 150ms);
    CHECK(elapsed < 1500ms);
    CHECK_FALSE(out.success);
    CHECK(out.error.code == ErrorCode::kSubprocessFailed);
    CHECK(out.content.ends_with("Command exited with code 1"));
    const auto det = ToolDetails(out);
    CHECK(det.GetString("execution_stop") == "orphaned_pipe");
    CHECK(det.GetInt64("exit_code") == 1);
    const auto pid = static_cast<pid_t>(std::atol(out.content.c_str()));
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
}

TEST_CASE(
    "ToolPipeline bash interruption returns partial output and a readable "
    "spill") {
  ToolHarness h{{.bash = {.termination_grace = 600ms,
                          .interrupt_settle_wait = 150ms,
                          .max_output_chars = 256U,
                          .max_output_est_tokens = 64U}}};
  std::string observed;
  bool cancel_triggered = false;
  std::optional<EventLoop::Deadline> cancel_at;
  h.pipeline.SetOutputObserver([&](const pike::tools::ToolOutputChunk& chunk) {
    observed += chunk.text;
    if (!cancel_triggered &&
        observed.find("DONE_EMIT\n") != std::string::npos) {
      cancel_triggered = true;
      cancel_at = EventLoop::Now();
      CHECK(h.pipeline.CancelActive() == 1);
    }
  });

  const auto out = h.Bash(
      R"({"command":"trap '' TERM; echo $$; i=1; while [ $i -le 40 ]; do echo \"line-$i-partial-data\"; i=$((i+1)); done; echo DONE_EMIT; exec sleep 60"})",
      "int_trap");
  REQUIRE(cancel_triggered);
  REQUIRE(cancel_at.has_value());
  CHECK(EventLoop::Now() - *cancel_at < 500ms);
  CHECK_FALSE(out.success);
  CHECK(out.error.code == ErrorCode::kCancelled);
  CHECK(out.content.find("DONE_EMIT\n") != std::string::npos);
  CHECK(out.content.ends_with("Command aborted"));
  REQUIRE(out.spilled_output_path.has_value());

  const auto back = h.ReadSpill(*out.spilled_output_path, 1, 5);
  REQUIRE(back.success);
  CHECK(back.content.find("line-1-partial-data") != std::string::npos);

  const auto child_pid = static_cast<pid_t>(std::atol(observed.c_str()));
  REQUIRE(child_pid > 1);
  CHECK(pike::test::WaitForPidDead(h.loop, child_pid, 2s));
}
