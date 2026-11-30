#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using pike::test::ReadFile;
using pike::test::TempDir;
using pike::test::WriteFile;
using pike::tools::DynamicTool;
using pike::tools::DynamicToolResult;
using pike::tools::ToolBatchContext;
using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

std::string JoinPath(const std::string& dir, std::string_view name) {
  return dir + "/" + std::string{name};
}

struct ToolTestFixture {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
};

ToolPipeline MakePipeline(pike::EventLoop& loop, const std::string& workspace) {
  return ToolPipeline{loop, {.workspace_root = workspace}};
}

std::vector<ToolOutcome> RunBatch(pike::EventLoop& loop, ToolPipeline& pipeline,
                                  const std::vector<ToolCallRequest>& calls,
                                  ToolBatchContext context = {}) {
  return pike::test::ExecuteBatchSync(loop, pipeline, calls,
                                      std::move(context));
}

ToolOutcome RunOne(pike::EventLoop& loop, ToolPipeline& pipeline,
                   std::string id, std::string name, std::string arguments,
                   ToolBatchContext context = {}) {
  const std::vector<ToolOutcome> outcomes =
      RunBatch(loop, pipeline,
               {ToolCallRequest{.id = std::move(id),
                                .name = std::move(name),
                                .arguments = std::move(arguments)}},
               std::move(context));
  REQUIRE(outcomes.size() == 1);
  return outcomes[0];
}

decltype(DynamicTool::start) MakeSyncTool(std::string output) {
  return [output = std::move(output)](
             const ToolCallRequest&,
             DynamicTool::CompletionCallback done) -> pike::AsyncOp {
    done(DynamicToolResult{.content = output});
    return {};
  };
}

}  // namespace

TEST_CASE(
    "ToolPipeline validation: schema, unknown tools, and batch isolation") {
  ToolTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  WriteFile(JoinPath(workspace.Path(), "keep.txt"), "keep me\n");

  struct InvalidCase {
    const char* name;
    const char* tool;
    const char* args;
    const char* expected_msg;
  };
  const std::array<InvalidCase, 13> cases{{
      {"unknown tool", "delete_everything", "{}", "unknown tool"},
      {"legacy tool name", "read_file", R"({"path":"keep.txt"})",
       "unknown tool"},
      {"malformed json", "read", R"({"path":)", ""},
      {"missing required path", "read", "{}", "path"},
      {"wrong arg type", "write", R"({"path":"x.txt","content":42})", ""},
      {"unknown read key", "read", R"({"path":"keep.txt","truncate":true})",
       "unknown"},
      {"legacy read key", "read", R"({"path":"keep.txt","line_offset":1})",
       "line_offset"},
      {"negative read limit", "read", R"({"path":"keep.txt","limit":-5})", ""},
      {"legacy bash timeout_ms", "bash",
       R"({"command":"true","timeout_ms":1000})", "timeout_ms"},
      {"edit top-level snake", "edit",
       R"({"path":"keep.txt","old_text":"keep","new_text":"x"})", ""},
      {"edit camelCase entry", "edit",
       R"({"path":"keep.txt","edits":[{"oldText":"keep","newText":"x"}]})", ""},
      {"edit empty array", "edit", R"({"path":"keep.txt","edits":[]})",
       "at least one"},
      {"edit empty old_text", "edit",
       R"({"path":"keep.txt","edits":[{"old_text":"","new_text":"x"}]})",
       "non-empty"},
  }};
  for (const auto& tc : cases) {
    CAPTURE(tc.name);
    const ToolOutcome out = RunOne(loop, pipeline, tc.name, tc.tool, tc.args);
    CHECK_FALSE(out.success);
    CHECK(out.error.code == pike::ErrorCode::kToolValidationFailed);
    if (tc.expected_msg[0] != '\0') {
      CHECK(out.error.message.find(tc.expected_msg) != std::string::npos);
    }
  }
  const ToolOutcome zero_timeout =
      RunOne(loop, pipeline, "zero bash timeout", "bash",
             R"({"command":"true","timeout":0})");
  CHECK_FALSE(zero_timeout.success);
  CHECK(zero_timeout.error.code == pike::ErrorCode::kInvalidArgument);
  CHECK(zero_timeout.error.message.find("timeout") != std::string::npos);

  // Missing required content never truncates existing file; explicit "" creates
  // empty file.
  const ToolOutcome missing_content =
      RunOne(loop, pipeline, "c_missing", "write", R"({"path":"keep.txt"})");
  CHECK_FALSE(missing_content.success);
  CHECK(missing_content.error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(ReadFile(JoinPath(workspace.Path(), "keep.txt")) == "keep me\n");

  const ToolOutcome empty_write =
      RunOne(loop, pipeline, "c_empty", "write",
             R"({"path":"empty.txt","content":""})");
  CHECK(empty_write.success);
  CHECK(ReadFile(JoinPath(workspace.Path(), "empty.txt")).empty());

  // Validation failures never abort subsequent calls in the same batch.
  const std::vector<ToolOutcome> batch = RunBatch(
      loop, pipeline,
      {
          ToolCallRequest{.id = "bad", .name = "nope", .arguments = "{}"},
          ToolCallRequest{.id = "ok",
                          .name = "read",
                          .arguments = R"({"path":"keep.txt"})"},
      });
  REQUIRE(batch.size() == 2);
  CHECK_FALSE(batch[0].success);
  CHECK(batch[1].success);
}

TEST_CASE(
    "ToolPipeline schema: ResolveDefaultTools, defaults, and "
    "UpdateWorkspaceRoot") {
  const auto resolved =
      pike::tools::ResolveDefaultTools({"+mcp__extra__ping", "-write"});
  auto has = [](const std::vector<std::string>& v, std::string_view name) {
    return std::find(v.begin(), v.end(), name) != v.end();
  };
  CHECK(has(resolved, "read"));
  CHECK(has(resolved, "edit"));
  CHECK(has(resolved, "bash"));
  CHECK(has(resolved, "mcp__extra__ping"));
  CHECK_FALSE(has(resolved, "write"));
  CHECK_FALSE(has(resolved, "tool_search"));
  CHECK(pike::tools::ResolveDefaultTools(
            {"read", "bash", "edit", "write", "+grep", "-write"}) ==
        std::vector<std::string>{"read", "bash", "edit", "grep"});
  CHECK(pike::tools::ResolveDefaultTools({}).empty());

  pike::EventLoop loop;
  TempDir first;
  TempDir second;
  WriteFile(JoinPath(first.Path(), "where.txt"), "first\n");
  WriteFile(JoinPath(second.Path(), "where.txt"), "second\n");
  ToolPipeline pipeline = MakePipeline(loop, first.Path());

  const auto schemas = pipeline.ToolSchemas();
  REQUIRE(schemas.size() == 4);
  CHECK(schemas[0].name == "read");
  CHECK(schemas[1].name == "bash");
  CHECK(schemas[2].name == "edit");
  CHECK(schemas[3].name == "write");
  CHECK(schemas[0].parameters_json.find("\"offset\"") != std::string::npos);
  CHECK(schemas[0].parameters_json.find("\"line_offset\"") ==
        std::string::npos);
  CHECK(schemas[1].parameters_json.find("\"timeout\"") != std::string::npos);
  CHECK(schemas[1].parameters_json.find("timeout_ms") == std::string::npos);
  CHECK(schemas[2].parameters_json.find("\"old_text\"") != std::string::npos);
  CHECK(schemas[2].parameters_json.find("oldText") == std::string::npos);
  CHECK(pipeline.HasTool("grep"));
  CHECK(pipeline.HasTool("find"));
  CHECK(pipeline.HasTool("ls"));
  CHECK(pipeline.HasTool("tool_search"));
  CHECK_FALSE(pipeline.HasTool("read_file"));

  pipeline.SetActiveTools({"read", "grep", "find", "ls"});
  CHECK(pipeline.ToolSchemas()[1].parameters_json.find("\"ignore_case\"") !=
        std::string::npos);

  CHECK(RunOne(loop, pipeline, "r1", "read", R"({"path":"where.txt"})")
            .content.find("first\n") != std::string::npos);
  pipeline.UpdateWorkspaceRoot(second.Path());
  CHECK(pipeline.WorkspaceRoot() == second.Path());
  CHECK(RunOne(loop, pipeline, "r2", "read", R"({"path":"where.txt"})")
            .content.find("second\n") != std::string::npos);

  pipeline.UpdateWorkspaceRoot(second.Path() + "/missing");
  const ToolOutcome invalid =
      RunOne(loop, pipeline, "r3", "read", R"({"path":"where.txt"})");
  CHECK_FALSE(invalid.success);
  CHECK(invalid.error.code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE(
    "ToolPipeline path resolution: unconfined paths, tilde, and symlinks") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir outside;
  WriteFile(JoinPath(outside.Path(), "secret.txt"), "outside text\n");
  WriteFile(JoinPath(workspace.Path(), "ok.txt"), "in\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const std::string rel =
      "../" + outside.Path().substr(outside.Path().find_last_of('/') + 1) +
      "/secret.txt";
  CHECK(RunOne(loop, pipeline, "rel", "read", R"({"path":")" + rel + R"("})")
            .content.find("outside text\n") != std::string::npos);
  CHECK(
      RunOne(loop, pipeline, "abs", "read",
             R"({"path":")" + JoinPath(outside.Path(), "secret.txt") + R"("})")
          .content.find("outside text\n") != std::string::npos);
  CHECK(RunOne(loop, pipeline, "at", "read", R"({"path":"@sub/../ok.txt"})")
            .content.find("in\n") != std::string::npos);

  const char* prev_home = std::getenv("HOME");
  const std::string saved = prev_home ? prev_home : "";
  ::setenv("HOME", outside.Path().c_str(), 1);
  const ToolOutcome tilde =
      RunOne(loop, pipeline, "tilde", "read", R"({"path":"~/secret.txt"})");
  if (prev_home) {
    ::setenv("HOME", saved.c_str(), 1);
  } else {
    ::unsetenv("HOME");
  }
  CHECK(tilde.success);
  CHECK(tilde.content.find("outside text\n") != std::string::npos);

  // Symlinks (file, dir, dangling) follow OS permissions and preserve links.
  REQUIRE(::symlink(JoinPath(outside.Path(), "secret.txt").c_str(),
                    JoinPath(workspace.Path(), "link.txt").c_str()) == 0);
  REQUIRE(::symlink(outside.Path().c_str(),
                    JoinPath(workspace.Path(), "linkdir").c_str()) == 0);
  REQUIRE(::symlink(JoinPath(outside.Path(), "dangling_target.txt").c_str(),
                    JoinPath(workspace.Path(), "dangling.txt").c_str()) == 0);

  CHECK(
      RunOne(
          loop, pipeline, "e1", "edit",
          R"({"path":"link.txt","edits":[{"old_text":"outside","new_text":"sym"}]})")
          .success);
  CHECK(ReadFile(JoinPath(outside.Path(), "secret.txt")) == "sym text\n");
  struct stat st{};
  REQUIRE(::lstat(JoinPath(workspace.Path(), "link.txt").c_str(), &st) == 0);
  CHECK(S_ISLNK(st.st_mode));

  CHECK(
      RunOne(
          loop, pipeline, "e2", "edit",
          R"({"path":"linkdir/secret.txt","edits":[{"old_text":"sym","new_text":"dir"}]})")
          .success);
  CHECK(ReadFile(JoinPath(outside.Path(), "secret.txt")) == "dir text\n");

  CHECK(RunOne(loop, pipeline, "w1", "write",
               R"({"path":"dangling.txt","content":"via link\n"})")
            .success);
  CHECK(ReadFile(JoinPath(outside.Path(), "dangling_target.txt")) ==
        "via link\n");
  REQUIRE(::lstat(JoinPath(workspace.Path(), "dangling.txt").c_str(), &st) ==
          0);
  CHECK(S_ISLNK(st.st_mode));
}

TEST_CASE(
    "ToolPipeline write: parents, overwrite, atomic mode, non-regular, and "
    "TOCTOU") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "creates missing parents, overwrites, and preserves executable mode") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    REQUIRE(RunOne(loop, pipeline, "w1", "write",
                   R"({"path":"deep/nested/file.txt","content":"created\n"})")
                .success);
    CHECK(ReadFile(JoinPath(workspace.Path(), "deep/nested/file.txt")) ==
          "created\n");

    const std::string script = JoinPath(workspace.Path(), "run.sh");
    WriteFile(script, "#!/bin/sh\necho old\n");
    REQUIRE(::chmod(script.c_str(), 0755) == 0);

    REQUIRE(RunOne(loop, pipeline, "w2", "write",
                   R"({"path":"run.sh","content":"#!/bin/sh\necho new\n"})")
                .success);
    struct stat st{};
    REQUIRE(::stat(script.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0755);
    CHECK(RunOne(loop, pipeline, "ls", "ls", R"({"path":"."})")
              .content.find(".pike-tmp-") == std::string::npos);
  }

  SUBCASE("rejects FIFO, directory, and Unix socket without blocking") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    const std::string fifo = JoinPath(workspace.Path(), "sink.fifo");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    const int reader = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    REQUIRE(reader >= 0);
    const ToolOutcome fifo_out =
        RunOne(loop, pipeline, "fifo", "write",
               R"({"path":"sink.fifo","content":"pwned\n"})");
    REQUIRE(::close(reader) == 0);
    CHECK_FALSE(fifo_out.success);
    CHECK(fifo_out.error.code == pike::ErrorCode::kInvalidArgument);

    REQUIRE(::mkdir(JoinPath(workspace.Path(), "dir").c_str(), 0755) == 0);
    CHECK_FALSE(RunOne(loop, pipeline, "dir", "write",
                       R"({"path":"dir","content":"x"})")
                    .success);

    const std::string sock = JoinPath(workspace.Path(), "sock");
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.c_str(), sock.size() + 1);
    REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    const ToolOutcome sock_out = RunOne(loop, pipeline, "sock", "write",
                                        R"({"path":"sock","content":"x"})");
    REQUIRE(::close(fd) == 0);
    CHECK_FALSE(sock_out.success);
    CHECK(sock_out.error.code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("rejects FIFO or symlink swapped after authorization") {
    const std::string fifo = JoinPath(workspace.Path(), "late.fifo");
    int reader = -1;
    bool planted = false;
    ToolPipeline fifo_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .observer = [&](const ToolCallRequest& call,
                         ToolPipeline::ExecutionPhase phase) {
           if (call.id == "plant" &&
               phase == ToolPipeline::ExecutionPhase::kStarted && !planted) {
             planted = (::mkfifo(fifo.c_str(), 0644) == 0) &&
                       ((reader = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK |
                                                           O_CLOEXEC)) >= 0);
           }
         }}};
    const ToolOutcome plant_out =
        RunOne(loop, fifo_pipe, "plant", "write",
               R"({"path":"late.fifo","content":"pwned\n"})");
    if (reader >= 0) REQUIRE(::close(reader) == 0);
    REQUIRE(planted);
    CHECK_FALSE(plant_out.success);
    CHECK(plant_out.error.code == pike::ErrorCode::kInvalidArgument);

    TempDir outside;
    WriteFile(JoinPath(workspace.Path(), "victim.txt"), "inside\n");
    WriteFile(JoinPath(outside.Path(), "secret.txt"), "outside\n");
    bool swapped = false;
    ToolPipeline swap_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .observer = [&](const ToolCallRequest& call,
                         ToolPipeline::ExecutionPhase phase) {
           if (call.id == "swap" &&
               phase == ToolPipeline::ExecutionPhase::kStarted && !swapped) {
             swapped =
                 ::unlink(JoinPath(workspace.Path(), "victim.txt").c_str()) ==
                     0 &&
                 ::symlink(JoinPath(outside.Path(), "secret.txt").c_str(),
                           JoinPath(workspace.Path(), "victim.txt").c_str()) ==
                     0;
           }
         }}};
    const ToolOutcome swap_out =
        RunOne(loop, swap_pipe, "swap", "write",
               R"({"path":"victim.txt","content":"pwned\n"})");
    REQUIRE(swapped);
    CHECK_FALSE(swap_out.success);
    CHECK(swap_out.error.message.find("changed") != std::string::npos);
    CHECK(ReadFile(JoinPath(outside.Path(), "secret.txt")) == "outside\n");
  }
}

TEST_CASE(
    "ToolPipeline edit: multi-edit, unified diff, atomic failure, mode, and "
    "TOCTOU") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "applies unique & multi-edit against original content with unified "
      "diff") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    std::string initial;
    for (int i = 1; i <= 20; ++i) {
      initial += "line-" + std::to_string(i) + "\n";
    }
    WriteFile(JoinPath(workspace.Path(), "multi.txt"), initial);
    const ToolOutcome diff = RunOne(
        loop, pipeline, "diff", "edit",
        R"({"path":"multi.txt","edits":[{"old_text":"line-2\n","new_text":"LINE-2\n"},{"old_text":"line-18\n","new_text":"LINE-18\n"}]})");
    REQUIRE(diff.success);
    CHECK(diff.content.starts_with("edited multi.txt (2 edits)\n"));
    CHECK(diff.content.find("@@ -1,5 +1,5 @@\n") != std::string::npos);
    CHECK(diff.content.find("@@ -15,6 +15,6 @@\n") != std::string::npos);

    // Non-incremental matching against original content.
    WriteFile(JoinPath(workspace.Path(), "swap.txt"), "one two\n");
    REQUIRE(
        RunOne(
            loop, pipeline, "swap", "edit",
            R"({"path":"swap.txt","edits":[{"old_text":"one","new_text":"two"},{"old_text":"two","new_text":"three"}]})")
            .success);
    CHECK(ReadFile(JoinPath(workspace.Path(), "swap.txt")) == "two three\n");

    // Preserves executable mode.
    const std::string script = JoinPath(workspace.Path(), "run.sh");
    WriteFile(script, "#!/bin/sh\necho old\n");
    REQUIRE(::chmod(script.c_str(), 0755) == 0);
    REQUIRE(
        RunOne(
            loop, pipeline, "mode", "edit",
            R"({"path":"run.sh","edits":[{"old_text":"old","new_text":"new"}]})")
            .success);
    struct stat st{};
    REQUIRE(::stat(script.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0755);
  }

  SUBCASE(
      "missing, ambiguous, overlapping, or partial-fail edits leave file "
      "untouched") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "abcde\ndup\ndup\n");

    const std::array<std::pair<const char*, const char*>, 4> bad_edits{{
        {R"({"path":"code.txt","edits":[{"old_text":"missing","new_text":"x"}]})",
         "Could not find"},
        {R"({"path":"code.txt","edits":[{"old_text":"dup","new_text":"x"}]})",
         "Found 2 occurrences"},
        {R"({"path":"code.txt","edits":[{"old_text":"abc","new_text":"x"},{"old_text":"bcd","new_text":"y"}]})",
         "overlap"},
        {R"({"path":"code.txt","edits":[{"old_text":"abcde","new_text":"X"},{"old_text":"nope","new_text":"Y"}]})",
         "edits[1]"},
    }};
    for (const auto& [args, expected] : bad_edits) {
      const ToolOutcome out = RunOne(loop, pipeline, "bad", "edit", args);
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kToolExecutionFailed);
      CHECK(out.error.message.find(expected) != std::string::npos);
    }
    CHECK(ReadFile(JoinPath(workspace.Path(), "code.txt")) ==
          "abcde\ndup\ndup\n");

    const ToolOutcome missing = RunOne(
        loop, pipeline, "nope", "edit",
        R"({"path":"nope.txt","edits":[{"old_text":"a","new_text":"b"}]})");
    CHECK_FALSE(missing.success);
    CHECK(missing.error.code == pike::ErrorCode::kNotFound);
    CHECK(::access(JoinPath(workspace.Path(), "nope.txt").c_str(), F_OK) != 0);
  }

  SUBCASE("rejects target swapped after authorization") {
    TempDir outside;
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "inside text\n");
    WriteFile(JoinPath(outside.Path(), "secret.txt"), "outside text\n");
    bool swapped = false;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .observer = [&](const ToolCallRequest& call,
                         ToolPipeline::ExecutionPhase phase) {
           if (call.id == "swap_edit" &&
               phase == ToolPipeline::ExecutionPhase::kStarted && !swapped) {
             swapped =
                 ::unlink(JoinPath(workspace.Path(), "code.txt").c_str()) ==
                     0 &&
                 ::symlink(JoinPath(outside.Path(), "secret.txt").c_str(),
                           JoinPath(workspace.Path(), "code.txt").c_str()) == 0;
           }
         }}};
    const ToolOutcome out = RunOne(
        loop, pipeline, "swap_edit", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"outside","new_text":"pwned"}]})");
    REQUIRE(swapped);
    CHECK_FALSE(out.success);
    CHECK(out.error.message.find("changed") != std::string::npos);
    CHECK(ReadFile(JoinPath(outside.Path(), "secret.txt")) == "outside text\n");
  }
}

TEST_CASE(
    "ToolPipeline bash: execution, timeout, CancelActive, env isolation, and "
    "output governance") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("stdout/stderr/exit code, cwd, timeout, and batch survival") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    WriteFile(JoinPath(workspace.Path(), "here.txt"), "x");

    const ToolOutcome fail = RunOne(loop, pipeline, "c1", "bash",
                                    R"({"command":"printf hello; exit 3"})");
    CHECK_FALSE(fail.success);
    CHECK(fail.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(fail.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(fail.error.message == "Command exited with code 3");
    CHECK(fail.content == "hello\nCommand exited with code 3");

    const ToolOutcome cwd = RunOne(loop, pipeline, "c2", "bash",
                                   R"({"command":"test -f here.txt && pwd"})");
    REQUIRE(cwd.success);
    CHECK(cwd.content.find(workspace.Path()) != std::string::npos);

    const ToolOutcome streams = RunOne(
        loop, pipeline, "c3", "bash",
        R"({"command":"printf '1:out\\n'; printf '2:err\\n' >&2; printf '3:out\\n'; printf '4:err\\n' >&2"})");
    REQUIRE(streams.success);
    CHECK(streams.content == "1:out\n2:err\n3:out\n4:err\n");
    CHECK(streams.content.find("[stderr]") == std::string::npos);

    const ToolOutcome timeout = RunOne(
        loop, pipeline, "c4", "bash", R"({"command":"sleep 5","timeout":0.1})");
    CHECK_FALSE(timeout.success);
    CHECK(timeout.error.code == pike::ErrorCode::kTimeout);

    const auto batch = RunBatch(
        loop, pipeline,
        {ToolCallRequest{
             .id = "f", .name = "bash", .arguments = R"({"command":"exit 1"})"},
         ToolCallRequest{.id = "ok",
                         .name = "bash",
                         .arguments = R"({"command":"echo survived"})"}});
    REQUIRE(batch.size() == 2);
    CHECK_FALSE(batch[0].success);
    CHECK(batch[1].success);
    CHECK(batch[1].content.find("survived") != std::string::npos);
  }

  SUBCASE("CancelActive stops an in-flight bash child") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    bool cancel_reported = false;
    const pike::OpId timer = loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{50},
        [&] { cancel_reported = pipeline.CancelActive() == 1; });
    const auto outcomes =
        RunBatch(loop, pipeline,
                 {ToolCallRequest{
                     .id = "c",
                     .name = "bash",
                     .arguments = R"({"command":"sleep 30","timeout":3})"}});
    (void)loop.CancelTimer(timer);
    REQUIRE(outcomes.size() == 1);
    CHECK(cancel_reported);
    CHECK_FALSE(outcomes[0].success);
    CHECK(outcomes[0].error.code == pike::ErrorCode::kCancelled);
    CHECK(pipeline.CancelActive() == 0);
  }

  SUBCASE(
      "isolates PIKE_* session env vars across sequential and overlapping "
      "batches") {
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_session_env = {.session_id = "default-sess",
                              .session_locator = "/tmp/default.jsonl",
                              .model = "default-model",
                              .reasoning_level = "low",
                              .provider = "default-provider"}}};
    const ToolCallRequest env_cmd{
        .id = "env",
        .name = "bash",
        .arguments =
            R"({"command":"printf '[%s|%s|%s|%s|%s]' \"$PIKE_SESSION_ID\" \"$PIKE_SESSION_LOCATOR\" \"$PIKE_MODEL\" \"$PIKE_REASONING_LEVEL\" \"$PIKE_PROVIDER\""})"};

    const auto a = RunBatch(loop, pipeline, {env_cmd},
                            {.bash_session_env = pike::tools::BashSessionEnv{
                                 .session_id = "s-a",
                                 .session_locator = "/tmp/a.jsonl",
                                 .model = "m-a",
                                 .reasoning_level = "high",
                                 .provider = "p-a"}});
    REQUIRE(a[0].success);
    CHECK(a[0].content.find("[s-a|/tmp/a.jsonl|m-a|high|p-a]") !=
          std::string::npos);

    // Fallback to config default and explicit empty override.
    CHECK(RunBatch(loop, pipeline, {env_cmd})[0].content.find(
              "[default-sess|/tmp/"
              "default.jsonl|default-model|low|default-provider]") !=
          std::string::npos);
    CHECK(RunBatch(loop, pipeline, {env_cmd},
                   {.bash_session_env = pike::tools::BashSessionEnv{}})[0]
              .content.find("[||||]") != std::string::npos);

    // Overlapping batches retain independent envs.
    std::optional<std::vector<ToolOutcome>> out1;
    std::optional<std::vector<ToolOutcome>> out2;
    const std::vector<ToolCallRequest> slow_req{ToolCallRequest{
        .id = "slow",
        .name = "bash",
        .arguments =
            R"({"command":"sleep 0.03; printf '[%s]' \"$PIKE_SESSION_ID\""})"}};
    const std::vector<ToolCallRequest> fast_req{ToolCallRequest{
        .id = "fast",
        .name = "bash",
        .arguments = R"({"command":"printf '[%s]' \"$PIKE_SESSION_ID\""})"}};
    const pike::OpId op1 = pipeline.StartBatch(
        slow_req,
        {.bash_session_env = pike::tools::BashSessionEnv{.session_id = "ov-1"}},
        [&out1](std::vector<ToolOutcome> r) { out1 = std::move(r); });
    const pike::OpId op2 = pipeline.StartBatch(
        fast_req,
        {.bash_session_env = pike::tools::BashSessionEnv{.session_id = "ov-2"}},
        [&out2](std::vector<ToolOutcome> r) { out2 = std::move(r); });
    const auto dl = pike::EventLoop::Now() + std::chrono::seconds{10};
    if (!out2.has_value()) (void)loop.RunUntil(op2, dl);
    if (!out1.has_value()) (void)loop.RunUntil(op1, dl);
    REQUIRE(out1.has_value());
    REQUIRE(out2.has_value());
    CHECK((*out1)[0].content.find("[ov-1]") != std::string::npos);
    CHECK((*out2)[0].content.find("[ov-2]") != std::string::npos);
  }

  SUBCASE(
      "output governance: spillover, line cap, UTF-8, ANSI, binary, rolling "
      "compaction, mega-line, and spill_error") {
    // Artifacts-dir spillover.
    TempDir artifacts;
    ToolPipeline art_pipe{loop,
                          {.workspace_root = workspace.Path(),
                           .bash_max_output_lines = 40U,
                           .bash_max_output_chars = 2048U,
                           .artifacts_dir = artifacts.Path(),
                           .bash_session_env = {.session_id = "sess-spill"}}};
    const ToolOutcome art_out = RunOne(
        loop, art_pipe, "big", "bash",
        R"({"command":"python3 -c 'for i in range(600): print(f\"LINE_{i:04d}_\" + \"x\" * 40)'"})");
    REQUIRE(art_out.success);
    REQUIRE(art_out.spilled_output_path.has_value());
    CHECK(art_out.raw_byte_size > 16 * 1024);
    const auto disk_log = pike::ReadFileToString(*art_out.spilled_output_path);
    REQUIRE(disk_log.has_value());
    CHECK(disk_log->size() == art_out.raw_byte_size);

    // Byte & line spillover readable by `read`.
    ToolPipeline capped{loop,
                        {.workspace_root = workspace.Path(),
                         .bash_max_output_chars = 512U,
                         .bash_max_output_est_tokens = 128U}};
    const ToolOutcome big_bytes = RunOne(
        loop, capped, "bb", "bash",
        R"({"command":"i=1; while [ $i -le 120 ]; do echo \"item-$i-abcdef\"; i=$((i+1)); done"})");
    REQUIRE(big_bytes.success);
    CHECK(big_bytes.content.find("item-1-abcdef\n") != std::string::npos);
    CHECK(big_bytes.content.find("item-120-abcdef\n") != std::string::npos);
    REQUIRE(big_bytes.spilled_output_path.has_value());
    CHECK(RunOne(loop, capped, "rb", "read",
                 R"({"path":")" + *big_bytes.spilled_output_path +
                     R"(","offset":60,"limit":1})")
              .content.find("60\xE2\x86\x92item-60-abcdef\n") !=
          std::string::npos);

    ToolPipeline def_pipe = MakePipeline(loop, workspace.Path());
    const ToolOutcome big_lines = RunOne(
        loop, def_pipe, "bl", "bash",
        R"({"command":"i=1; while [ $i -le 2200 ]; do echo \"L$i\"; i=$((i+1)); done"})");
    REQUIRE(big_lines.success);
    CHECK(big_lines.content.find("L250\n") != std::string::npos);
    CHECK(big_lines.content.find("200 lines omitted (lines 251-450 of 2200)") !=
          std::string::npos);
    CHECK(big_lines.content.find("L451\n") != std::string::npos);
    REQUIRE(big_lines.spilled_output_path.has_value());

    const ToolOutcome long_utf8 = RunOne(
        loop, def_pipe, "lu", "bash",
        R"({"command":"python3 -c 'import sys; sys.stdout.buffer.write(b\"head\\xff\" + b\"a\" * 2100 + b\"\\nend\\n\")'"})");
    REQUIRE(long_utf8.success);
    CHECK(long_utf8.content.find("head\xEF\xBF\xBD") != std::string::npos);
    CHECK(long_utf8.content.find("... [line truncated]\nend\n") !=
          std::string::npos);
    REQUIRE(long_utf8.structured_json.has_value());
    CHECK(long_utf8.structured_json->find(R"("lossy":true)") !=
          std::string::npos);

    // Live output_observer receives sanitized UTF-8 without raw ANSI.
    std::string ansi_obs;
    ToolPipeline ansi_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .output_observer = [&](const pike::tools::ToolOutputChunk& c) {
           ansi_obs += c.text;
         }}};
    const ToolOutcome ansi_out = RunOne(
        loop, ansi_pipe, "ansi_live", "bash",
        R"({"command":"printf '\\033[31m10%%\\r\\033[32m100%%\\033[0m\\n'"})");
    REQUIRE(ansi_out.success);
    CHECK(ansi_out.content == "100%\n");
    CHECK(ansi_obs == "100%\n");

    // Binary suppression preserves exit status and halts observer.
    std::string observed;
    ToolPipeline bin_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .output_observer = [&](const pike::tools::ToolOutputChunk& c) {
           observed += c.text;
         }}};
    const ToolOutcome bin =
        RunOne(loop, bin_pipe, "bin", "bash",
               R"({"command":"printf 'abc\\000def\\000ghi'; exit 2"})");
    CHECK_FALSE(bin.success);
    CHECK(bin.content.find("[binary output suppressed: 11B]") !=
          std::string::npos);
    CHECK(bin.content.find("Command exited with code 2") != std::string::npos);
    CHECK_FALSE(bin.spilled_output_path.has_value());
    CHECK(observed.empty());

    // Rolling compaction watermark never kills child and records elided bytes.
    TempDir compact_art;
    ToolPipeline compact_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_max_output_lines = 10U,
         .bash_max_output_chars = 512U,
         .bash_max_output_est_tokens = 128U,
         .bash_spill_compact_watermark_bytes = 8192U,
         .bash_spill_head_bytes = 1024U,
         .bash_spill_tail_bytes = 2048U,
         .artifacts_dir = compact_art.Path(),
         .bash_session_env = {.session_id = "sess-compact"}}};
    const ToolOutcome compact_out = RunOne(
        loop, compact_pipe, "verbose_build", "bash",
        R"({"command":"python3 -c 'for i in range(1, 501): print(f\"BUILD-{i:04d}-\" + \"x\" * 40)'"})");
    REQUIRE(compact_out.success);
    REQUIRE(compact_out.spilled_output_path.has_value());
    REQUIRE(compact_out.structured_json.has_value());
    glz::generic_u64 det{};
    REQUIRE(!glz::read_json(det, *compact_out.structured_json));
    CHECK(det["spill_elided_bytes"].as<std::uint64_t>() > 0U);
    const auto compact_disk =
        pike::ReadFileToString(*compact_out.spilled_output_path);
    REQUIRE(compact_disk.has_value());
    CHECK(compact_disk->size() < 8192U);
    CHECK(compact_disk->find("[Output file truncated:") != std::string::npos);

    // spill_error degrades gracefully while preserving output & success.
    const std::string blocker = JoinPath(workspace.Path(), "not_a_dir");
    WriteFile(blocker, "blocker");
    ToolPipeline err_pipe{loop,
                          {.workspace_root = workspace.Path(),
                           .bash_max_output_lines = 8U,
                           .artifacts_dir = blocker,
                           .bash_session_env = {.session_id = "sess-err"}}};
    const ToolOutcome err_out = RunOne(
        loop, err_pipe, "spill_err", "bash",
        R"({"command":"i=1; while [ $i -le 30 ]; do echo \"line-$i\"; i=$((i+1)); done"})");
    REQUIRE(err_out.success);
    CHECK_FALSE(err_out.spilled_output_path.has_value());
    CHECK(err_out.content.find("[Note: full output could not be saved:") !=
          std::string::npos);
    REQUIRE(err_out.structured_json.has_value());
    glz::generic_u64 err_det{};
    REQUIRE(!glz::read_json(err_det, *err_out.structured_json));
    REQUIRE(err_det.contains("spill_error"));
    CHECK(!err_det["spill_error"].get_string().empty());
  }
}

TEST_CASE(
    "ToolPipeline built-in search, OffloadPool, and tool_search BM25 "
    "promotion") {
  pike::EventLoop loop;
  auto pool_res = pike::OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  TempDir workspace;

  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(), .offload_pool = pool_res->get()}};

  // Offloaded write -> edit -> read -> ls -> grep -> find (including fallback
  // PATH="").
  const auto mut = RunBatch(
      loop, pipeline,
      {
          ToolCallRequest{
              .id = "w1",
              .name = "write",
              .arguments =
                  R"json({"path":"src/calc.rs","content":"fn add(a: i32, b: i32) -> i32 {\n    a + b\n}\n"})json"},
          ToolCallRequest{
              .id = "e1",
              .name = "edit",
              .arguments =
                  R"json({"path":"src/calc.rs","edits":[{"old_text":"a + b","new_text":"a.saturating_add(b)"}]})json"},
          ToolCallRequest{
              .id = "w2",
              .name = "write",
              .arguments = R"({"path":"src/helper.py","content":"NEEDLE\n"})"},
          ToolCallRequest{.id = "w3",
                          .name = "write",
                          .arguments = R"({"path":".hidden","content":"s\n"})"},
      });
  for (const auto& o : mut) REQUIRE(o.success);

  CHECK(RunOne(loop, pipeline, "ls", "ls", R"({"path":"."})")
            .content.find(".hidden") != std::string::npos);
  CHECK(RunOne(loop, pipeline, "find", "find", R"({"pattern":"*.rs"})")
            .content.find("src/calc.rs") != std::string::npos);
  CHECK(RunOne(loop, pipeline, "grep", "grep",
               R"({"pattern":"needle","ignore_case":true})")
            .content.find("helper.py:1:") != std::string::npos);

  // Fallback grep/find on OffloadPool when PATH is empty + cancellation.
  const char* prev_path = std::getenv("PATH");
  const std::string saved_path = prev_path ? prev_path : "";
  ::setenv("PATH", "", 1);
  const std::vector<ToolCallRequest> fb_calls{
      ToolCallRequest{.id = "fg",
                      .name = "grep",
                      .arguments = R"({"pattern":"saturating_add"})"},
      ToolCallRequest{
          .id = "ff", .name = "find", .arguments = R"({"pattern":"*.py"})"},
  };
  const auto fb = pike::test::ExecuteBatchSync(loop, pipeline, fb_calls);
  REQUIRE(fb.size() == 2);
  CHECK(fb[0].success);
  CHECK(fb[0].content.find("calc.rs:2:") != std::string::npos);
  CHECK(fb[1].success);
  CHECK(fb[1].content.find("src/helper.py") != std::string::npos);

  pike::CancelSource cancel_src;
  cancel_src.Cancel();
  std::vector<ToolOutcome> cancelled;
  auto cancel_task = pike::StartTask(
      loop, pipeline.ExecuteBatch(fb_calls, {}, cancel_src.Token()),
      [&cancelled](std::vector<ToolOutcome> res) {
        cancelled = std::move(res);
      });
  REQUIRE(loop.RunUntil(cancel_task.op,
                        pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
  REQUIRE(cancelled.size() == 2);
  CHECK(cancelled[0].error.code == pike::ErrorCode::kCancelled);

  if (prev_path) {
    ::setenv("PATH", saved_path.c_str(), 1);
  } else {
    ::unsetenv("PATH");
  }

  // Deferred tool registration + CLI selection + tool_search BM25 promotion.
  REQUIRE(
      pipeline
          .RegisterTool({.schema = {.name = "mcp__billing__create_invoice",
                                    .description =
                                        "Create a customer invoice for billing",
                                    .parameters_json = R"({"type":"object"})"},
                         .exposure = pike::tools::ToolExposure::kDeferred,
                         .start = MakeSyncTool("inv_001")})
          .has_value());
  auto has_schema = [&](std::string_view name) {
    for (const auto& s : pipeline.ToolSchemas()) {
      if (s.name == name) return true;
    }
    return false;
  };
  CHECK_FALSE(has_schema("mcp__billing__create_invoice"));

  pipeline.ConfigureToolSelection({.cli_tools = std::vector<std::string>{
                                       "+grep", "+tool_search", "-write"}});
  CHECK(has_schema("grep"));
  CHECK(has_schema("tool_search"));
  CHECK_FALSE(has_schema("write"));

  std::vector<std::string> promoted;
  pipeline.SetToolsActivatedObserver(
      [&](std::vector<pike::ai::ToolSchema> added) {
        for (const auto& s : added) promoted.push_back(s.name);
      });
  const ToolOutcome ts = RunOne(loop, pipeline, "ts", "tool_search",
                                R"({"query":"customer invoice"})");
  REQUIRE(ts.success);
  CHECK(has_schema("mcp__billing__create_invoice"));
  CHECK(promoted == std::vector<std::string>{"mcp__billing__create_invoice"});

  pipeline.ConfigureToolSelection(
      {.cli_tools = std::vector<std::string>{"-mcp__late__direct",
                                             "+mcp__late__deferred"}});
  REQUIRE(
      pipeline
          .RegisterTool({.schema = {.name = "mcp__late__direct",
                                    .parameters_json = R"({"type":"object"})"},
                         .exposure = pike::tools::ToolExposure::kDirect,
                         .start = MakeSyncTool("ok")})
          .has_value());
  REQUIRE(
      pipeline
          .RegisterTool({.schema = {.name = "mcp__late__deferred",
                                    .parameters_json = R"({"type":"object"})"},
                         .exposure = pike::tools::ToolExposure::kDeferred,
                         .start = MakeSyncTool("ok")})
          .has_value());
  CHECK_FALSE(has_schema("mcp__late__direct"));
  CHECK(has_schema("mcp__late__deferred"));

  pipeline.ConfigureToolSelection({.no_tools = true});
  CHECK(pipeline.ToolSchemas().empty());
}

TEST_CASE(
    "ToolPipeline dynamic tools: registration, validation, failure isolation, "
    "and unregister") {
  ToolTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  auto ok_start = MakeSyncTool("ok");

  CHECK(pipeline.RegisterTool({.schema = {.name = "read"}, .start = ok_start})
            .error()
            .code == pike::ErrorCode::kAlreadyExists);
  CHECK(pipeline.RegisterTool({.schema = {.name = ""}, .start = ok_start})
            .error()
            .code == pike::ErrorCode::kInvalidArgument);
  CHECK(pipeline.RegisterTool({.schema = {.name = "mcp__f__x"}, .start = {}})
            .error()
            .code == pike::ErrorCode::kInvalidArgument);
  CHECK(pipeline
            .RegisterTool(
                {.schema = {.name = "mcp__f__x", .parameters_json = "{oops"},
                 .start = ok_start})
            .error()
            .code == pike::ErrorCode::kInvalidArgument);
  CHECK(pipeline
            .RegisterTool(
                {.schema = {.name = "mcp__f__x", .parameters_json = "[1]"},
                 .start = ok_start})
            .error()
            .code == pike::ErrorCode::kInvalidArgument);

  int echo_calls = 0;
  REQUIRE(pipeline
              .RegisterTool({.schema = {.name = "mcp__f__echo"},
                             .start = [&](const ToolCallRequest& req,
                                          DynamicTool::CompletionCallback done)
                                 -> pike::AsyncOp {
                               ++echo_calls;
                               done(DynamicToolResult{
                                   .content = "echo:" + req.arguments});
                               return {};
                             }})
              .has_value());
  CHECK(pipeline.ToolSchemas().back().parameters_json ==
        R"({"type":"object"})");
  CHECK(
      pipeline
          .RegisterTool({.schema = {.name = "mcp__f__echo"}, .start = ok_start})
          .error()
          .code == pike::ErrorCode::kAlreadyExists);

  // Validates JSON object arguments; empty arguments allowed.
  CHECK(RunOne(loop, pipeline, "bad1", "mcp__f__echo", "{oops").error.code ==
        pike::ErrorCode::kToolValidationFailed);
  CHECK(RunOne(loop, pipeline, "bad2", "mcp__f__echo", "[1]").error.code ==
        pike::ErrorCode::kToolValidationFailed);
  CHECK(echo_calls == 0);
  CHECK(RunOne(loop, pipeline, "empty", "mcp__f__echo", "").content == "echo:");
  CHECK(RunOne(loop, pipeline, "ok", "mcp__f__echo", R"({"x":1})").content ==
        R"(echo:{"x":1})");

  // Failures don't abort the batch.
  REQUIRE(pipeline
              .RegisterTool({.schema = {.name = "mcp__f__timeout"},
                             .start = [](const ToolCallRequest&,
                                         DynamicTool::CompletionCallback done)
                                 -> pike::AsyncOp {
                               done(pike::Fail(pike::ErrorCode::kTimeout,
                                               "timed out"));
                               return {};
                             }})
              .has_value());
  const auto batch = RunBatch(
      loop, pipeline,
      {ToolCallRequest{.id = "1", .name = "mcp__f__timeout", .arguments = "{}"},
       ToolCallRequest{.id = "2", .name = "mcp__f__echo", .arguments = "{}"}});
  REQUIRE(batch.size() == 2);
  CHECK(batch[0].error.code == pike::ErrorCode::kTimeout);
  CHECK(batch[1].success);

  // Unregister stops dispatching.
  CHECK(pipeline.UnregisterTool("mcp__f__echo"));
  CHECK_FALSE(pipeline.UnregisterTool("mcp__f__echo"));
  CHECK_FALSE(pipeline.HasTool("mcp__f__echo"));
  CHECK(RunOne(loop, pipeline, "gone", "mcp__f__echo", "{}").error.code ==
        pike::ErrorCode::kToolValidationFailed);
}

TEST_CASE(
    "ToolPipeline scheduling: read-only waves run concurrently while mutations "
    "serialize") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "mutations serialize in request order and reads observe prior "
      "mutations") {
    WriteFile(JoinPath(workspace.Path(), "doc.txt"), "original\n");
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

    const auto seq = RunBatch(
        loop, pipeline,
        {
            ToolCallRequest{.id = "r1",
                            .name = "read",
                            .arguments = R"({"path":"doc.txt"})"},
            ToolCallRequest{
                .id = "w",
                .name = "write",
                .arguments = R"({"path":"doc.txt","content":"updated\n"})"},
            ToolCallRequest{
                .id = "s",
                .name = "bash",
                .arguments = R"({"command":"echo tail >> doc.txt"})"},
            ToolCallRequest{.id = "r2",
                            .name = "read",
                            .arguments = R"({"path":"doc.txt"})"},
        });
    REQUIRE(seq.size() == 4);
    CHECK(seq[0].content.find("original\n") != std::string::npos);
    CHECK(seq[3].content.find("updated\n") != std::string::npos);
    CHECK(seq[3].content.find("tail\n") != std::string::npos);
  }

  SUBCASE("offloaded read-only calls dispatch concurrently on the reactor") {
    auto pool_res = pike::OffloadPool::Create(loop, 2);
    REQUIRE(pool_res.has_value());
    WriteFile(JoinPath(workspace.Path(), "a.txt"), "a\n");
    WriteFile(JoinPath(workspace.Path(), "b.txt"), "b\n");
    std::vector<std::pair<std::string, ToolPipeline::ExecutionPhase>> events;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .observer =
             [&](const ToolCallRequest& c, ToolPipeline::ExecutionPhase p) {
               events.emplace_back(c.id, p);
             },
         .offload_pool = pool_res->get()}};
    const auto out = RunBatch(
        loop, pipeline,
        {ToolCallRequest{
             .id = "a", .name = "read", .arguments = R"({"path":"a.txt"})"},
         ToolCallRequest{
             .id = "b", .name = "read", .arguments = R"({"path":"b.txt"})"}});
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
    WriteFile(JoinPath(workspace.Path(), "note.txt"), "hi\n");
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    std::vector<std::string> starts;
    DynamicTool::CompletionCallback f_a1;
    DynamicTool::CompletionCallback f_a2;
    DynamicTool::CompletionCallback f_b;
    DynamicTool::CompletionCallback f_rw1;
    DynamicTool::CompletionCallback f_rw2;
    int a_n = 0;

    auto reg = [&](const char* name, bool ro, auto capture) {
      REQUIRE(
          pipeline
              .RegisterTool(
                  {.schema = {.name = name},
                   .read_only = ro,
                   .start = [&, capture](const ToolCallRequest& req,
                                         DynamicTool::CompletionCallback done)
                       -> pike::AsyncOp {
                     starts.push_back(req.id);
                     capture(std::move(done));
                     return {};
                   }})
              .has_value());
    };
    reg("mcp__w__ro_a", true,
        [&](auto d) { (++a_n == 1 ? f_a1 : f_a2) = std::move(d); });
    reg("mcp__w__ro_b", true, [&](auto d) { f_b = std::move(d); });
    reg("mcp__w__rw1", false, [&](auto d) { f_rw1 = std::move(d); });
    reg("mcp__w__rw2", false, [&](auto d) { f_rw2 = std::move(d); });

    const std::vector<ToolCallRequest> wave_calls{
        ToolCallRequest{.id = "a1", .name = "mcp__w__ro_a", .arguments = "{}"},
        ToolCallRequest{
            .id = "r1", .name = "read", .arguments = R"({"path":"note.txt"})"},
        ToolCallRequest{.id = "b1", .name = "mcp__w__ro_b", .arguments = "{}"},
        ToolCallRequest{.id = "rw1", .name = "mcp__w__rw1", .arguments = "{}"},
        ToolCallRequest{.id = "rw2", .name = "mcp__w__rw2", .arguments = "{}"},
        ToolCallRequest{.id = "a2", .name = "mcp__w__ro_a", .arguments = "{}"},
    };
    std::vector<ToolOutcome> outcomes;
    const pike::OpId op = pipeline.StartBatch(
        wave_calls,
        [&](std::vector<ToolOutcome> r) { outcomes = std::move(r); });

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

    REQUIRE(loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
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
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE(
      "cancelling parallel wave via Cancel(op), CancelToken, and "
      "CancelActive") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    int cancelled_count = 0;
    int later_starts = 0;
    std::vector<DynamicTool::CompletionCallback> pending;
    auto reg_ro = [&](const char* name) {
      REQUIRE(
          pipeline
              .RegisterTool({.schema = {.name = name},
                             .read_only = true,
                             .start = [&](const ToolCallRequest&,
                                          DynamicTool::CompletionCallback done)
                                 -> pike::AsyncOp {
                               pending.push_back(std::move(done));
                               return {.op = 0,
                                       .cancel = [&]() { ++cancelled_count; }};
                             }})
              .has_value());
    };
    reg_ro("mcp__c__a");
    reg_ro("mcp__c__b");
    REQUIRE(
        pipeline
            .RegisterTool({.schema = {.name = "mcp__c__after"},
                           .read_only = false,
                           .start = [&](const ToolCallRequest&,
                                        DynamicTool::CompletionCallback done)
                               -> pike::AsyncOp {
                             ++later_starts;
                             done(DynamicToolResult{.content = "bad"});
                             return {};
                           }})
            .has_value());

    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "1", .name = "mcp__c__a", .arguments = "{}"},
        ToolCallRequest{.id = "2", .name = "mcp__c__b", .arguments = "{}"},
        ToolCallRequest{.id = "3", .name = "mcp__c__after", .arguments = "{}"},
    };
    auto check_all_cancelled = [](const std::vector<ToolOutcome>& outs) {
      REQUIRE(outs.size() == 3);
      for (const auto& o : outs) {
        CHECK_FALSE(o.success);
        CHECK(o.error.code == pike::ErrorCode::kCancelled);
      }
    };

    // 1. StartBatch + Cancel(op)
    std::vector<ToolOutcome> o1;
    const pike::OpId op = pipeline.StartBatch(
        calls, [&](std::vector<ToolOutcome> r) { o1 = std::move(r); });
    CHECK(pipeline.Cancel(op));
    REQUIRE(loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    check_all_cancelled(o1);
    CHECK(cancelled_count == 2);

    // 2. ExecuteBatch + CancelToken
    cancelled_count = 0;
    pike::CancelSource src;
    std::vector<ToolOutcome> o2;
    auto t2 =
        pike::StartTask(loop, pipeline.ExecuteBatch(calls, {}, src.Token()),
                        [&](std::vector<ToolOutcome> r) { o2 = std::move(r); });
    src.Cancel();
    REQUIRE(
        loop.RunUntil(t2.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    check_all_cancelled(o2);
    CHECK(cancelled_count == 2);

    // 3. ExecuteBatch + CancelActive
    cancelled_count = 0;
    std::vector<ToolOutcome> o3;
    auto t3 =
        pike::StartTask(loop, pipeline.ExecuteBatch(calls),
                        [&](std::vector<ToolOutcome> r) { o3 = std::move(r); });
    CHECK(pipeline.CancelActive() == 1);
    REQUIRE(
        loop.RunUntil(t3.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    check_all_cancelled(o3);
    CHECK(cancelled_count == 2);
    CHECK(later_starts == 0);
  }

  SUBCASE(
      "synchronous cancel in wave sibling skips remaining siblings cleanly") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    std::vector<std::pair<std::string, ToolPipeline::ExecutionPhase>> observed;
    pipeline.SetExecutionObserver(
        [&](const ToolCallRequest& req, ToolPipeline::ExecutionPhase p) {
          observed.emplace_back(req.id, p);
        });
    int second_starts = 0;
    REQUIRE(pipeline
                .RegisterTool({.schema = {.name = "mcp__c__self"},
                               .read_only = true,
                               .start = [&](const ToolCallRequest&,
                                            DynamicTool::CompletionCallback)
                                   -> pike::AsyncOp {
                                 (void)pipeline.CancelActive();
                                 return {};
                               }})
                .has_value());
    REQUIRE(
        pipeline
            .RegisterTool({.schema = {.name = "mcp__c__sib"},
                           .read_only = true,
                           .start = [&](const ToolCallRequest&,
                                        DynamicTool::CompletionCallback done)
                               -> pike::AsyncOp {
                             ++second_starts;
                             done(DynamicToolResult{.content = "bad"});
                             return {};
                           }})
            .has_value());
    const auto outs = RunBatch(
        loop, pipeline,
        {ToolCallRequest{.id = "s1", .name = "mcp__c__self", .arguments = "{}"},
         ToolCallRequest{
             .id = "s2", .name = "mcp__c__sib", .arguments = "{}"}});
    CHECK(second_starts == 0);
    CHECK(outs[0].error.code == pike::ErrorCode::kCancelled);
    CHECK(outs[1].error.code == pike::ErrorCode::kCancelled);
    using Phase = ToolPipeline::ExecutionPhase;
    CHECK(observed == std::vector<std::pair<std::string, Phase>>{
                          {"s1", Phase::kStarted}, {"s1", Phase::kFinished}});
  }

  SUBCASE(
      "destroying pipeline cancels in-flight ops and suppresses late "
      "callbacks") {
    int cancels = 0;
    DynamicTool::CompletionCallback leaked;
    bool batch_done = false;
    {
      auto pipeline = std::make_unique<ToolPipeline>(
          loop, ToolPipeline::Config{.workspace_root = workspace.Path()});
      REQUIRE(pipeline
                  ->RegisterTool(
                      {.schema = {.name = "mcp__t__slow"},
                       .read_only = true,
                       .start = [&](const ToolCallRequest&,
                                    DynamicTool::CompletionCallback done)
                           -> pike::AsyncOp {
                         leaked = std::move(done);
                         return {.op = 0, .cancel = [&]() { ++cancels; }};
                       }})
                  .has_value());
      const std::vector<ToolCallRequest> slow_c{ToolCallRequest{
          .id = "t1", .name = "mcp__t__slow", .arguments = "{}"}};
      (void)pipeline->StartBatch(
          slow_c, [&](std::vector<ToolOutcome>) { batch_done = true; });
      pipeline.reset();
    }
    CHECK(cancels == 1);
    leaked(DynamicToolResult{.content = "late"});
    const pike::OpId drain = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                  [&]() { loop.Complete(drain); });
    REQUIRE(
        loop.RunUntil(drain, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    CHECK_FALSE(batch_done);

    // ExecuteBatch fills all remaining steps with kCancelled on destruction.
    int step2_starts = 0;
    std::vector<ToolOutcome> outs;
    auto p2 = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path()});
    REQUIRE(p2->RegisterTool({.schema = {.name = "mcp__t__s1"},
                              .start = [&](const ToolCallRequest&,
                                           DynamicTool::CompletionCallback done)
                                  -> pike::AsyncOp {
                                leaked = std::move(done);
                                return {};
                              }})
                .has_value());
    REQUIRE(p2->RegisterTool({.schema = {.name = "mcp__t__s2"},
                              .start = [&](const ToolCallRequest&,
                                           DynamicTool::CompletionCallback done)
                                  -> pike::AsyncOp {
                                ++step2_starts;
                                done(DynamicToolResult{.content = "bad"});
                                return {};
                              }})
                .has_value());
    const std::vector<ToolCallRequest> e_calls{
        ToolCallRequest{.id = "e1", .name = "mcp__t__s1", .arguments = "{}"},
        ToolCallRequest{.id = "e2", .name = "mcp__t__s2", .arguments = "{}"}};
    auto task = pike::StartTask(
        loop, p2->ExecuteBatch(e_calls),
        [&](std::vector<ToolOutcome> r) { outs = std::move(r); });
    p2.reset();
    REQUIRE(
        loop.RunUntil(task.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    CHECK(step2_starts == 0);
    REQUIRE(outs.size() == 2);
    CHECK(outs[0].error.code == pike::ErrorCode::kCancelled);
    CHECK(outs[1].error.code == pike::ErrorCode::kCancelled);

    // Re-entrant teardown inside StartBatch and CancelActive is safe.
    auto pool_res = pike::OffloadPool::CreateInline(loop);
    REQUIRE(pool_res.has_value());
    WriteFile(JoinPath(workspace.Path(), "off.txt"), "d\n");
    bool reentrant_done = false;
    auto p3 = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path(),
                                   .offload_pool = pool_res->get()});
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
    const std::vector<ToolCallRequest> boom_calls{
        ToolCallRequest{
            .id = "o1", .name = "read", .arguments = R"({"path":"off.txt"})"},
        ToolCallRequest{.id = "o2", .name = "mcp__t__boom", .arguments = "{}"}};
    (void)p3->StartBatch(
        boom_calls, [&](std::vector<ToolOutcome>) { reentrant_done = true; });
    CHECK(p3 == nullptr);
    const pike::OpId drain2 = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                  [&]() { loop.Complete(drain2); });
    REQUIRE(
        loop.RunUntil(drain2, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    CHECK_FALSE(reentrant_done);

    auto p4 = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path()});
    REQUIRE(p4->RegisterTool({.schema = {.name = "mcp__t__cd"},
                              .read_only = true,
                              .start = [&](const ToolCallRequest&,
                                           DynamicTool::CompletionCallback done)
                                  -> pike::AsyncOp {
                                leaked = std::move(done);
                                return {.op = 0,
                                        .cancel = [&]() { p4.reset(); }};
                              }})
                .has_value());
    const std::vector<ToolCallRequest> cd_calls{
        ToolCallRequest{.id = "cd", .name = "mcp__t__cd", .arguments = "{}"}};
    (void)p4->StartBatch(cd_calls, [](std::vector<ToolOutcome>) {});
    CHECK(p4->CancelActive() == 1);
    CHECK(p4 == nullptr);
  }
}

namespace {

bool BashTestProcessIsNotAlive(long pid) {
  const std::string path = "/proc/" + std::to_string(pid) + "/stat";
  FILE* file = std::fopen(path.c_str(), "re");
  if (file == nullptr) {
    return true;
  }
  char buffer[512];
  const std::size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  std::fclose(file);
  buffer[n] = '\0';
  const char* rparen = std::strrchr(buffer, ')');
  if (rparen == nullptr || rparen[1] == '\0' || rparen[2] == '\0') {
    return true;
  }
  return rparen[2] == 'Z' || rparen[2] == 'X';
}

bool WaitBashTestProcessNotAlive(long pid, std::chrono::milliseconds grace) {
  const auto deadline = std::chrono::steady_clock::now() + grace;
  while (true) {
    if (BashTestProcessIsNotAlive(pid)) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return BashTestProcessIsNotAlive(pid);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
}

}  // namespace

TEST_CASE(
    "ToolPipeline bash: uniform SIGTERM->SIGKILL timeout grace and "
    "OrphanedPipe cleanup") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("timeout sends SIGTERM first and lets cooperative child flush") {
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_termination_grace = std::chrono::milliseconds{2000}}};
    const auto started = pike::EventLoop::Now();
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "t_coop", "bash",
        R"({"command":"trap 'echo cleaned; exit 0' TERM; echo armed; sleep 60 >/dev/null 2>&1 & wait","timeout":0.15})");
    CHECK(pike::EventLoop::Now() - started < std::chrono::milliseconds{1500});
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == pike::ErrorCode::kTimeout);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(outcome.content.find("armed\n") != std::string::npos);
    CHECK(outcome.content.find("cleaned\n") != std::string::npos);
    CHECK(outcome.content.find("Command timed out after") != std::string::npos);
  }

  SUBCASE(
      "echo fail; sleep 60 &; exit 1 resolves in ~200ms as OrphanedPipe{1}") {
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_orphan_pipe_drain = std::chrono::milliseconds{200}}};
    const auto started = pike::EventLoop::Now();
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "orphan_fail", "bash",
               R"({"command":"sleep 60 & echo $!; echo fail; exit 1"})");
    const auto elapsed = pike::EventLoop::Now() - started;
    CHECK(elapsed >= std::chrono::milliseconds{150});
    CHECK(elapsed < std::chrono::milliseconds{1500});
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(outcome.content.ends_with("Command exited with code 1"));
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(
              R"("execution_stop":"orphaned_pipe")") != std::string::npos);
    const long descendant_pid = std::atol(outcome.content.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitBashTestProcessNotAlive(descendant_pid, std::chrono::seconds{2}));
  }
}

TEST_CASE(
    "ToolPipeline bash: ADR-0003 fast Interrupt settle preserves partial "
    "output, spill path, and async reaping") {
  pike::EventLoop loop;
  TempDir workspace;

  std::string observed;
  bool cancel_triggered = false;
  std::optional<pike::EventLoop::Deadline> cancel_at;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .bash_termination_grace = std::chrono::milliseconds{600},
       .bash_interrupt_settle_wait = std::chrono::milliseconds{150},
       .bash_max_output_chars = 256U,
       .bash_max_output_est_tokens = 64U}};
  pipeline.SetOutputObserver([&](const pike::tools::ToolOutputChunk& chunk) {
    observed += chunk.text;
    if (!cancel_triggered &&
        observed.find("DONE_EMIT\n") != std::string::npos) {
      cancel_triggered = true;
      cancel_at = pike::EventLoop::Now();
      CHECK(pipeline.CancelActive() == 1);
    }
  });

  const ToolOutcome outcome = RunOne(
      loop, pipeline, "int_trap", "bash",
      R"({"command":"trap '' TERM; echo $$; i=1; while [ $i -le 40 ]; do echo \"line-$i-partial-data\"; i=$((i+1)); done; echo DONE_EMIT; exec sleep 60"})");
  REQUIRE(cancel_triggered);
  REQUIRE(cancel_at.has_value());
  CHECK(pike::EventLoop::Now() - *cancel_at < std::chrono::milliseconds{500});
  CHECK_FALSE(outcome.success);
  CHECK(outcome.error.code == pike::ErrorCode::kCancelled);
  CHECK(outcome.content.find("DONE_EMIT\n") != std::string::npos);
  CHECK(outcome.content.ends_with("Command aborted"));
  REQUIRE(outcome.spilled_output_path.has_value());

  const ToolOutcome read_back =
      RunOne(loop, pipeline, "read_aborted_spill", "read",
             R"({"path":")" + *outcome.spilled_output_path +
                 R"(","offset":1,"limit":5})");
  REQUIRE(read_back.success);
  CHECK(read_back.content.find("line-1-partial-data") != std::string::npos);

  const long child_pid = std::atol(observed.c_str());
  REQUIRE(child_pid > 1);
  const pike::OpId reap_marker = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{750},
                                [&] { loop.Complete(reap_marker); });
  REQUIRE(loop.RunUntil(reap_marker,
                        pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  CHECK(WaitBashTestProcessNotAlive(child_pid, std::chrono::seconds{2}));
}
