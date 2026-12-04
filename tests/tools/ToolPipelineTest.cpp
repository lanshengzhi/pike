#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include <pike/support/EventLoop.hpp>
#include <pike/support/Json.hpp>
#include <pike/tools/BashDetailsWire.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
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

using pike::test::ParseBashDetails;
using pike::test::ParseJson;
using pike::test::ReadFile;
using pike::test::ScopedEnv;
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

pike::json::Value ToolParameters(const ToolPipeline& pipeline,
                                 std::string_view name) {
  const auto schemas = pipeline.ToolSchemas();
  const auto schema =
      std::ranges::find(schemas, name, &pike::ai::ToolSchema::name);
  REQUIRE(schema != schemas.end());
  return ParseJson(schema->parameters_json);
}

pike::json::Value ToolDetails(const ToolOutcome& outcome) {
  REQUIRE(outcome.structured_json.has_value());
  return ParseJson(*outcome.structured_json);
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

  SUBCASE("rejects invalid arguments and unknown tool names") {
    struct InvalidCase {
      const char* name;
      const char* tool;
      const char* args;
    };
    const std::array<InvalidCase, 13> cases{{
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
    for (const auto& tc : cases) {
      CAPTURE(tc.name);
      const auto out = RunOne(loop, pipeline, tc.name, tc.tool, tc.args);
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kToolValidationFailed);
    }
  }

  SUBCASE("write requires content but accepts an empty string") {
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
  }

  SUBCASE("a validation failure does not stop later calls in the same batch") {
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
}

TEST_CASE("ToolPipeline resolves default tool selection modifiers") {
  ToolTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  REQUIRE(
      pipeline
          .RegisterTool({.schema = {.name = "mcp__extra__ping",
                                    .parameters_json = R"({"type":"object"})"},
                         .exposure = pike::tools::ToolExposure::kDeferred,
                         .start = MakeSyncTool("pong")})
          .has_value());

  auto has_active = [](const ToolPipeline& p, std::string_view name) {
    const auto active = p.ActiveToolNames();
    return std::ranges::find(active, name) != active.end();
  };

  pipeline.ConfigureToolSelection(
      {.settings_default_tools =
           std::vector<std::string>{"+mcp__extra__ping", "-write"}});
  CHECK(has_active(pipeline, "read"));
  CHECK(has_active(pipeline, "edit"));
  CHECK(has_active(pipeline, "bash"));
  CHECK(has_active(pipeline, "mcp__extra__ping"));
  CHECK_FALSE(has_active(pipeline, "write"));
  CHECK_FALSE(has_active(pipeline, "tool_search"));

  pipeline.ConfigureToolSelection(
      {.settings_default_tools = std::vector<std::string>{
           "read", "bash", "edit", "write", "+grep", "-write"}});
  CHECK(pipeline.ActiveToolNames() ==
        std::vector<std::string>{"read", "bash", "edit", "grep"});

  pipeline.ConfigureToolSelection(
      {.settings_default_tools = std::vector<std::string>{}});
  CHECK(pipeline.ActiveToolNames().empty());

  ToolPipeline bg_pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .bash = {.background_tasks_enabled = true},
       .selection = {.settings_default_tools =
                         std::vector<std::string>{"-write"}}}};
  CHECK(has_active(bg_pipeline, "bash_stop"));
  CHECK(has_active(bg_pipeline, "read"));
  CHECK_FALSE(has_active(bg_pipeline, "write"));
}

TEST_CASE("ToolPipeline publishes schemas by tool name") {
  ToolTestFixture fixture;
  auto& pipeline = fixture.pipeline;
  const auto schemas = pipeline.ToolSchemas();
  REQUIRE(schemas.size() == 5);
  std::set<std::string> names;
  for (const auto& schema : schemas) names.insert(schema.name);
  CHECK(names ==
        std::set<std::string>{"read", "bash", "edit", "write", "codemode"});
  const auto read = ToolParameters(pipeline, "read");
  const auto& read_props = pike::test::RequireField(read, "properties");
  CHECK(read_props.Contains("offset"));
  CHECK_FALSE(read_props.Contains("line_offset"));
  const auto bash = ToolParameters(pipeline, "bash");
  const auto& bash_props = pike::test::RequireField(bash, "properties");
  CHECK(bash_props.Contains("timeout"));
  CHECK_FALSE(bash_props.Contains("timeout_ms"));
  const auto edit = ToolParameters(pipeline, "edit");
  const auto& items = pike::test::RequireField(
      pike::test::RequireField(pike::test::RequireField(edit, "properties"),
                               "edits"),
      "items");
  const auto* schema_json = &items;
  if (const auto ref = items.GetString("$ref")) {
    schema_json = &pike::test::RequireField(
        pike::test::RequireField(edit, "$defs"),
        ref->substr(std::string_view{"#/$defs/"}.size()));
  }
  const auto& edit_item_props =
      pike::test::RequireField(*schema_json, "properties");
  CHECK(edit_item_props.Contains("old_text"));
  CHECK_FALSE(edit_item_props.Contains("oldText"));
  CHECK(pipeline.HasTool("grep"));
  CHECK(pipeline.HasTool("find"));
  CHECK(pipeline.HasTool("ls"));
  CHECK(pipeline.HasTool("tool_search"));
  CHECK_FALSE(pipeline.HasTool("read_file"));

  pipeline.SetActiveTools({"read", "grep", "find", "ls"});
  const auto grep = ToolParameters(pipeline, "grep");
  CHECK(pike::test::RequireField(grep, "properties").Contains("ignore_case"));
  CHECK(pike::test::RequireField(pike::test::RequireField(grep, "properties"),
                                 "limit")
            .GetInt64("minimum") == 1);
  CHECK(pike::test::RequireField(pike::test::RequireField(grep, "properties"),
                                 "context")
            .GetInt64("minimum") == 0);
  CHECK(grep.GetBool("additionalProperties") == false);

  const auto find = ToolParameters(pipeline, "find");
  CHECK(pike::test::RequireField(pike::test::RequireField(find, "properties"),
                                 "limit")
            .GetInt64("minimum") == 1);
  CHECK(find.GetBool("additionalProperties") == false);

  const auto ls = ToolParameters(pipeline, "ls");
  CHECK(pike::test::RequireField(pike::test::RequireField(ls, "properties"),
                                 "limit")
            .GetInt64("minimum") == 1);
  CHECK(ls.GetBool("additionalProperties") == false);
  const auto* ls_req = ls.GetArray("required");
  REQUIRE(ls_req != nullptr);
  CHECK(ls_req->empty());

  CHECK(pike::test::RequireField(pike::test::RequireField(edit, "properties"),
                                 "edits")
            .GetInt64("minItems") == 1);
  CHECK(edit.GetBool("additionalProperties") == false);
  CHECK(schema_json->GetBool("additionalProperties") == false);
}

TEST_CASE(
    "ToolPipeline resolves relative paths against the updated workspace") {
  ToolTestFixture fixture;
  auto& [loop, first, pipeline] = fixture;
  TempDir second;
  WriteFile(JoinPath(first.Path(), "where.txt"), "first\n");
  WriteFile(JoinPath(second.Path(), "where.txt"), "second\n");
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

  SUBCASE("resolves absolute paths, parent traversal and the @ prefix") {
    const std::string rel =
        "../" + outside.Path().substr(outside.Path().find_last_of('/') + 1) +
        "/secret.txt";
    CHECK(RunOne(loop, pipeline, "rel", "read", R"({"path":")" + rel + R"("})")
              .content.find("outside text\n") != std::string::npos);
    CHECK(RunOne(
              loop, pipeline, "abs", "read",
              R"({"path":")" + JoinPath(outside.Path(), "secret.txt") + R"("})")
              .content.find("outside text\n") != std::string::npos);
    CHECK(RunOne(loop, pipeline, "at", "read", R"({"path":"@sub/../ok.txt"})")
              .content.find("in\n") != std::string::npos);
  }

  SUBCASE("expands tilde using the current home directory") {
    const ScopedEnv home("HOME", outside.Path());
    const ToolOutcome tilde =
        RunOne(loop, pipeline, "tilde", "read", R"({"path":"~/secret.txt"})");
    CHECK(tilde.success);
    CHECK(tilde.content.find("outside text\n") != std::string::npos);
  }

  SUBCASE(
      "follows file and directory links and preserves dangling links on "
      "write") {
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
    std::error_code ec;
    std::filesystem::directory_iterator entry(workspace.Path(), ec);
    REQUIRE_FALSE(ec);
    std::set<std::filesystem::path> names;
    for (const std::filesystem::directory_iterator end; entry != end;
         entry.increment(ec)) {
      REQUIRE_FALSE(ec);
      names.insert(entry->path().filename());
    }
    REQUIRE_FALSE(ec);
    CHECK(names == std::set<std::filesystem::path>{"deep", "run.sh"});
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
    CHECK(swap_out.error.code == pike::ErrorCode::kInvalidArgument);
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

    const std::array bad_edits{
        R"({"path":"code.txt","edits":[{"old_text":"missing","new_text":"x"}]})",
        R"({"path":"code.txt","edits":[{"old_text":"dup","new_text":"x"}]})",
        R"({"path":"code.txt","edits":[{"old_text":"abc","new_text":"x"},{"old_text":"bcd","new_text":"y"}]})",
        R"({"path":"code.txt","edits":[{"old_text":"abcde","new_text":"X"},{"old_text":"nope","new_text":"Y"}]})",
    };
    for (const auto* args : bad_edits) {
      CAPTURE(args);
      const auto out = RunOne(loop, pipeline, "bad", "edit", args);
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kToolExecutionFailed);
      CHECK(ReadFile(JoinPath(workspace.Path(), "code.txt")) ==
            "abcde\ndup\ndup\n");
    }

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
    CHECK(out.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(ReadFile(JoinPath(outside.Path(), "secret.txt")) == "outside text\n");
  }
}

TEST_CASE(
    "ToolPipeline bash: execution, timeout, CancelActive, env isolation, and "
    "output governance") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("runs in the workspace and merges output in order") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    WriteFile(JoinPath(workspace.Path(), "here.txt"), "x");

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
  }

  SUBCASE("a nonzero exit does not stop later calls in a batch") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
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

  SUBCASE("saves overflowing output in the session artifacts directory") {
    TempDir artifacts;
    ToolPipeline art_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .bash = {.max_output_lines = 40U, .max_output_chars = 2048U},
         .artifacts_dir = artifacts.Path(),
         .bash_session_env = {.session_id = "sess-spill"}}};
    const ToolOutcome art_out = RunOne(
        loop, art_pipe, "big", "bash",
        R"({"command":"python3 -c 'for i in range(600): print(f\"LINE_{i:04d}_\" + \"x\" * 40)'"})");
    REQUIRE(art_out.success);
    REQUIRE(art_out.spilled_output_path.has_value());
    CHECK(art_out.spilled_output_path->starts_with(artifacts.Path()));
    CHECK(art_out.raw_byte_size > 16 * 1024);
    const auto details = ParseBashDetails(art_out);
    CHECK(details.truncated);
    CHECK(details.spill_path == art_out.spilled_output_path);
    pike::json::Writer read_w;
    read_w.BeginObject();
    read_w.Field("path", *art_out.spilled_output_path);
    read_w.Field("offset", 300);
    read_w.Field("limit", 1);
    read_w.EndObject();
    const ToolOutcome read_spill =
        RunOne(loop, art_pipe, "read_art_spill", "read", read_w.Finish());
    REQUIRE(read_spill.success);
    CHECK(read_spill.content.find("300\xE2\x86\x92LINE_0299_") !=
          std::string::npos);
    const auto read_spill_details = ToolDetails(read_spill);
    CHECK(pike::test::RequireField(read_spill_details, "file_identity")
              .GetUint64("size") ==
          static_cast<std::uint64_t>(art_out.raw_byte_size));
  }

  SUBCASE("spills output above the byte budget for later reading") {
    ToolPipeline capped{
        loop,
        {.workspace_root = workspace.Path(),
         .bash = {.max_output_chars = 512U, .max_output_est_tokens = 128U}}};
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
  }

  SUBCASE("keeps the beginning and tail when the line budget is exceeded") {
    ToolPipeline def_pipe = MakePipeline(loop, workspace.Path());
    const ToolOutcome big_lines = RunOne(
        loop, def_pipe, "bl", "bash",
        R"({"command":"i=1; while [ $i -le 2200 ]; do echo \"L$i\"; i=$((i+1)); done"})");
    REQUIRE(big_lines.success);
    CHECK(big_lines.content.find("L250\n") != std::string::npos);
    CHECK(big_lines.content.find("L251\n") == std::string::npos);
    CHECK(big_lines.content.find("L450\n") == std::string::npos);
    CHECK(big_lines.content.find("L451\n") != std::string::npos);
    CHECK(big_lines.content.find("L2200\n") != std::string::npos);
    REQUIRE(big_lines.spilled_output_path.has_value());
    const auto details = ParseBashDetails(big_lines);
    CHECK(details.truncated);
    CHECK(details.total_lines == 2200U);
    CHECK(details.spill_path == big_lines.spilled_output_path);
  }

  SUBCASE("truncates long lines and marks invalid UTF-8 as lossy") {
    ToolPipeline def_pipe = MakePipeline(loop, workspace.Path());
    const ToolOutcome long_utf8 = RunOne(
        loop, def_pipe, "lu", "bash",
        R"({"command":"python3 -c 'import sys; sys.stdout.buffer.write(b\"head\\xff\" + b\"a\" * 2100 + b\"\\nend\\n\")'"})");
    REQUIRE(long_utf8.success);
    CHECK(long_utf8.content.find("head\xEF\xBF\xBD") != std::string::npos);
    CHECK(long_utf8.content.find(std::string(2050, 'a')) == std::string::npos);
    CHECK(long_utf8.content.find("\nend\n") != std::string::npos);
    const auto details = ParseBashDetails(long_utf8);
    CHECK(details.lossy);
  }

  SUBCASE("streams sanitized output to observers") {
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
  }

  SUBCASE("suppresses binary output while preserving exit status") {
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
    CHECK(bin.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(bin.content.find("Command exited with code 2") != std::string::npos);
    CHECK_FALSE(bin.spilled_output_path.has_value());
    CHECK(observed.empty());
    const auto details = ParseBashDetails(bin);
    CHECK(details.binary);
    CHECK(details.total_bytes == 11U);
    CHECK(details.execution_stop == "exited");
    CHECK(details.exit_code == std::optional<int>{2});
    CHECK_FALSE(details.spill_path.has_value());
  }

  SUBCASE("bounds the spill file without interrupting execution") {
    TempDir compact_art;
    ToolPipeline compact_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .bash =
             {
                 .max_output_lines = 10U,
                 .max_output_chars = 512U,
                 .max_output_est_tokens = 128U,
                 .spill_compact_watermark_bytes = 8192U,
                 .spill_head_bytes = 1024U,
                 .spill_tail_bytes = 2048U,
             },
         .artifacts_dir = compact_art.Path(),
         .bash_session_env = {.session_id = "sess-compact"}}};
    const ToolOutcome compact_out = RunOne(
        loop, compact_pipe, "verbose_build", "bash",
        R"({"command":"python3 -c 'for i in range(1, 501): print(f\"BUILD-{i:04d}-\" + \"x\" * 40)'"})");
    REQUIRE(compact_out.success);
    REQUIRE(compact_out.spilled_output_path.has_value());
    const auto det = ParseBashDetails(compact_out);
    CHECK(det.spill_elided_bytes > 0U);
    pike::json::Writer read_w;
    read_w.BeginObject();
    read_w.Field("path", *compact_out.spilled_output_path);
    read_w.EndObject();
    const ToolOutcome read_compact = RunOne(
        loop, compact_pipe, "read_compact_spill", "read", read_w.Finish());
    REQUIRE(read_compact.success);
    const auto read_compact_details = ToolDetails(read_compact);
    const auto compact_size =
        pike::test::RequireField(read_compact_details, "file_identity")
            .GetUint64("size");
    REQUIRE(compact_size.has_value());
    CHECK(*compact_size < 8192U);
    CHECK(read_compact.content.find("[Output file truncated:") !=
          std::string::npos);
  }

  SUBCASE("slices single mega-line UTF-8/CJK output cleanly on codepoints") {
    ToolPipeline mega_pipe{loop,
                           {.workspace_root = workspace.Path(),
                            .bash = {.max_output_lines = 40U,
                                     .max_output_chars = 128U,
                                     .max_output_est_tokens = 64U}}};
    const ToolOutcome mega = RunOne(
        loop, mega_pipe, "mega_cjk", "bash",
        R"({"command":"python3 -c 'import sys; sys.stdout.write(\"HEAD-\" + \"漢字\" * 300 + \"-TAIL\\n\")'"})");
    REQUIRE(mega.success);
    CHECK(mega.content.find("HEAD-") != std::string::npos);
    CHECK(mega.content.find("chars omitted from line 1 ...]") !=
          std::string::npos);
    CHECK(mega.content.find("-TAIL\n") != std::string::npos);
    CHECK(mega.content.find("\xEF\xBF\xBD") == std::string::npos);
    REQUIRE(mega.spilled_output_path.has_value());
    const auto det = ParseBashDetails(mega);
    CHECK(det.truncated);
    CHECK_FALSE(det.lossy);
    CHECK(det.total_lines == 1U);
    CHECK(det.budget_used.lines == 1U);
    CHECK(det.budget_used.chars <= 128U);
    CHECK(det.budget_used.est_tokens <= 64U);
  }

  SUBCASE(
      "reports spill failure while preserving a successful command outcome") {
    const std::string blocker = JoinPath(workspace.Path(), "not_a_dir");
    WriteFile(blocker, "blocker");
    ToolPipeline err_pipe{loop,
                          {.workspace_root = workspace.Path(),
                           .bash = {.max_output_lines = 8U},
                           .artifacts_dir = blocker,
                           .bash_session_env = {.session_id = "sess-err"}}};
    const ToolOutcome err_out = RunOne(
        loop, err_pipe, "spill_err", "bash",
        R"({"command":"i=1; while [ $i -le 30 ]; do echo \"line-$i\"; i=$((i+1)); done"})");
    REQUIRE(err_out.success);
    CHECK_FALSE(err_out.spilled_output_path.has_value());
    CHECK(err_out.content.find("line-1\n") != std::string::npos);
    CHECK(err_out.content.find("line-30\n") != std::string::npos);
    const auto err_det = ParseBashDetails(err_out);
    CHECK(err_det.execution_stop == "exited");
    CHECK(err_det.exit_code == std::optional<int>{0});
    CHECK(err_det.truncated);
    CHECK_FALSE(err_det.spill_path.has_value());
    REQUIRE(err_det.spill_error.has_value());
    CHECK(!err_det.spill_error->empty());
  }
}

TEST_CASE("ToolPipeline lists, finds, and searches workspace files") {
  pike::EventLoop loop;
  auto pool_res = pike::OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  TempDir workspace;

  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(), .offload_pool = pool_res->get()}};

  SUBCASE(
      "search includes hidden files and sees changes made by earlier calls") {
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
                .arguments =
                    R"({"path":"src/helper.py","content":"NEEDLE\n"})"},
            ToolCallRequest{
                .id = "w3",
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
  }

  SUBCASE("search works without external programs and can be cancelled") {
    pike::test::WriteFileWithParents(JoinPath(workspace.Path(), "src/calc.rs"),
                                     "line one\nsaturating_add\n");
    WriteFile(JoinPath(workspace.Path(), "src/helper.py"), "NEEDLE\n");
    const ScopedEnv path("PATH", "");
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
  }

  SUBCASE("spills large grep output to session artifacts when threshold hits") {
    TempDir artifacts;
    std::string big_file;
    big_file.reserve(4000);
    for (int i = 0; i < 60; ++i) {
      big_file += "MATCH_TOKEN_line_" + std::to_string(i) + "_" +
                  std::string(40, 'z') + "\n";
    }
    WriteFile(JoinPath(workspace.Path(), "big_grep.txt"), big_file);
    ToolPipeline spill_pipe{
        loop,
        {.workspace_root = workspace.Path(),
         .artifacts_dir = artifacts.Path(),
         .spillover_threshold_bytes = 512U,
         .bash_session_env = {.session_id = "sess-grep-spill"},
         .offload_pool = pool_res->get()}};
    const ToolOutcome grep_out =
        RunOne(loop, spill_pipe, "grep_spill_1", "grep",
               R"({"pattern":"MATCH_TOKEN_line_","path":"big_grep.txt"})");
    REQUIRE(grep_out.success);
    REQUIRE(grep_out.spilled_output_path.has_value());
    CHECK(grep_out.spilled_output_path->starts_with(artifacts.Path()));
    CHECK(grep_out.raw_byte_size > 512U);
    CHECK(grep_out.content.find("MATCH_TOKEN_line_0_") != std::string::npos);
    CHECK(grep_out.content.find("MATCH_TOKEN_line_59_") != std::string::npos);
    CHECK(grep_out.content.find("bytes / ") != std::string::npos);
    CHECK(grep_out.content.find("full output saved at ") != std::string::npos);
    const std::string spilled = ReadFile(*grep_out.spilled_output_path);
    CHECK(spilled.size() == grep_out.raw_byte_size);
    CHECK(spilled.find("MATCH_TOKEN_line_30_") != std::string::npos);
  }
}

TEST_CASE(
    "ToolPipeline discovers deferred tools and applies selection to new "
    "registrations") {
  ToolTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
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
  const auto echo_schema = ToolParameters(pipeline, "mcp__f__echo");
  const auto* echo_obj = echo_schema.AsObject();
  REQUIRE(echo_obj != nullptr);
  CHECK(echo_obj->size() == 1U);
  CHECK(echo_schema.GetString("type") == "object");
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

    SUBCASE("an individual batch can be cancelled by its operation ID") {
      std::vector<ToolOutcome> o1;
      const pike::OpId op = pipeline.StartBatch(
          calls, [&](std::vector<ToolOutcome> r) { o1 = std::move(r); });
      CHECK(pipeline.Cancel(op));
      REQUIRE(
          loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
      check_all_cancelled(o1);
      CHECK(cancelled_count == 2);
      CHECK(later_starts == 0);
    }

    SUBCASE("the cancellation token settles every call in the batch") {
      pike::CancelSource src;
      std::vector<ToolOutcome> o2;
      auto t2 = pike::StartTask(
          loop, pipeline.ExecuteBatch(calls, {}, src.Token()),
          [&](std::vector<ToolOutcome> r) { o2 = std::move(r); });
      src.Cancel();
      REQUIRE(
          loop.RunUntil(t2.op, pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
      check_all_cancelled(o2);
      CHECK(cancelled_count == 2);
      CHECK(later_starts == 0);
    }

    SUBCASE("cancelling active batches settles all calls") {
      std::vector<ToolOutcome> o3;
      auto t3 = pike::StartTask(
          loop, pipeline.ExecuteBatch(calls),
          [&](std::vector<ToolOutcome> r) { o3 = std::move(r); });
      CHECK(pipeline.CancelActive() == 1);
      REQUIRE(
          loop.RunUntil(t3.op, pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
      check_all_cancelled(o3);
      CHECK(cancelled_count == 2);
      CHECK(later_starts == 0);
    }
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
    REQUIRE(static_cast<bool>(leaked));
    leaked(DynamicToolResult{.content = "late"});
    const pike::OpId drain = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0},
                                  [&]() { loop.Complete(drain); });
    REQUIRE(
        loop.RunUntil(drain, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    CHECK_FALSE(batch_done);
  }

  SUBCASE("destroying the pipeline settles all remaining awaited calls") {
    DynamicTool::CompletionCallback leaked;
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
    REQUIRE(static_cast<bool>(leaked));
    CHECK(step2_starts == 0);
    REQUIRE(outs.size() == 2);
    CHECK(outs[0].error.code == pike::ErrorCode::kCancelled);
    CHECK(outs[1].error.code == pike::ErrorCode::kCancelled);
  }

  SUBCASE(
      "destroying the pipeline during tool startup suppresses the batch "
      "callback") {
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
  }

  SUBCASE("a tool cancellation callback can destroy the pipeline") {
    DynamicTool::CompletionCallback leaked;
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
    REQUIRE(static_cast<bool>(leaked));
  }
}

namespace {

// Adopt the orphan so the test can reap it even if the system's PID 1 does not.
class ScopedChildSubreaper {
 public:
  ScopedChildSubreaper() {
    REQUIRE(::prctl(PR_GET_CHILD_SUBREAPER, &previous_, 0L, 0L, 0L) == 0);
    REQUIRE(::prctl(PR_SET_CHILD_SUBREAPER, 1L, 0L, 0L, 0L) == 0);
  }

  ~ScopedChildSubreaper() {
    CHECK(::prctl(PR_SET_CHILD_SUBREAPER, static_cast<long>(previous_), 0L, 0L,
                  0L) == 0);
  }

  ScopedChildSubreaper(const ScopedChildSubreaper&) = delete;
  ScopedChildSubreaper& operator=(const ScopedChildSubreaper&) = delete;

 private:
  int previous_{0};
};

}  // namespace

TEST_CASE(
    "ToolPipeline bash retains output from timed-out and orphaned processes") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("timeout sends SIGTERM first and lets cooperative child flush") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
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
      "a failed shell reports its exit status and stops descendants holding "
      "its output open") {
    const ScopedChildSubreaper subreaper;
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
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
    const auto details = ToolDetails(outcome);
    CHECK(details.GetString("execution_stop") == "orphaned_pipe");
    CHECK(details.GetInt64("exit_code") == 1);
    const auto pid = static_cast<pid_t>(std::atol(outcome.content.c_str()));
    REQUIRE(pid > 1);
    CHECK(pike::test::PumpUntil(
        loop,
        [pid] {
          int status = 0;
          (void)::waitpid(pid, &status, WNOHANG);
          return ::kill(pid, 0) == -1 && errno == ESRCH;
        },
        std::chrono::seconds{2}));
  }
}

TEST_CASE(
    "ToolPipeline bash interruption returns partial output and a readable "
    "spill") {
  pike::EventLoop loop;
  TempDir workspace;

  std::string observed;
  bool cancel_triggered = false;
  std::optional<pike::EventLoop::Deadline> cancel_at;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .bash = {.termination_grace = std::chrono::milliseconds{600},
                .interrupt_settle_wait = std::chrono::milliseconds{150},
                .max_output_chars = 256U,
                .max_output_est_tokens = 64U}}};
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

  const auto child_pid = static_cast<pid_t>(std::atol(observed.c_str()));
  REQUIRE(child_pid > 1);
  CHECK(pike::test::PumpUntil(
      loop,
      [child_pid] { return ::kill(child_pid, 0) == -1 && errno == ESRCH; },
      std::chrono::seconds{2}));
}
