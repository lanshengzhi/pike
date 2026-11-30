#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <pike/support/EventLoop.hpp>
#include <pike/support/UniqueFd.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "ToolsTestHelpers.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

// RAII-owned unique temporary directory (mkdtemp + recursive removal).
class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-tools-test-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup; leaks a temp dir on failure.
      }
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

ToolPipeline MakePipeline(pike::EventLoop& loop, const std::string& workspace) {
  return ToolPipeline{loop, {.workspace_root = workspace}};
}

const ToolOutcome* FindOutcome(const std::vector<ToolOutcome>& outcomes,
                               std::string_view tool_call_id) {
  for (const ToolOutcome& outcome : outcomes) {
    if (outcome.tool_call_id == tool_call_id) {
      return &outcome;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE(
    "ToolPipeline validation: unknown tool names become structured error "
    "outcomes") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{
          .id = "call_unknown", .name = "delete_everything", .arguments = "{}"},
      ToolCallRequest{.id = "call_known",
                      .name = "read",
                      .arguments = R"({"path":"notes.txt"})"},
  };
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 2);
  CHECK(outcomes[0].tool_call_id == "call_unknown");
  CHECK(outcomes[0].name == "delete_everything");
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(outcomes[0].error.message.find("unknown tool") != std::string::npos);
  // Validation failures never abort the batch: the valid call still ran.
  const ToolOutcome* known = FindOutcome(outcomes, "call_known");
  REQUIRE(known != nullptr);
}

TEST_CASE(
    "ToolPipeline validation: malformed arguments JSON is rejected at the "
    "validation stage") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = "call_bad_json", .name = "read", .arguments = R"({"path":)"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kToolValidationFailed);
}

TEST_CASE("ToolPipeline validation: missing required fields are rejected") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "call_missing", .name = "read", .arguments = "{}"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(outcomes[0].error.message.find("path") != std::string::npos);
}

TEST_CASE("ToolPipeline validation: wrong argument types are rejected") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "call_wrong_type",
                      .name = "write",
                      .arguments = R"({"path":"x.txt","content":42})"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kToolValidationFailed);
}

TEST_CASE("ResolveDefaultTools derives default-active tools from kToolSpecs") {
  const auto resolved =
      pike::tools::ResolveDefaultTools({"+mcp__extra__ping", "-write"});
  auto contains = [&](std::string_view name) {
    for (const std::string& item : resolved) {
      if (item == name) {
        return true;
      }
    }
    return false;
  };
  CHECK(contains("read"));
  CHECK(contains("edit"));
  CHECK(contains("bash"));
  CHECK(contains("mcp__extra__ping"));
  CHECK_FALSE(contains("write"));
  CHECK_FALSE(contains("tool_search"));
  CHECK_FALSE(contains("delegate_agent"));
  CHECK_FALSE(contains("wait_agents"));

  CHECK(pike::tools::ResolveDefaultTools(
            {"read", "bash", "edit", "write", "+grep", "-write"}) ==
        std::vector<std::string>{"read", "bash", "edit", "grep"});
  CHECK(pike::tools::ResolveDefaultTools({}).empty());
}

namespace {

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

std::string JoinPath(const std::string& dir, std::string_view name) {
  return dir + "/" + std::string{name};
}

std::string ReadFileText(const std::string& dir, std::string_view name) {
  const int fd = ::open(JoinPath(dir, name).c_str(), O_RDONLY);
  REQUIRE(fd >= 0);
  std::string content;
  char buf[256];
  ssize_t n;
  while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
    content.append(buf, static_cast<std::size_t>(n));
  }
  REQUIRE(::close(fd) == 0);
  return content;
}

ToolOutcome RunOne(pike::EventLoop& loop, ToolPipeline& pipeline,
                   std::string id, std::string name, std::string arguments,
                   pike::tools::ToolBatchContext context = {}) {
  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = std::move(id),
                      .name = std::move(name),
                      .arguments = std::move(arguments)}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls, std::move(context));
  REQUIRE(outcomes.size() == 1);
  return outcomes[0];
}

}  // namespace

TEST_CASE("ToolPipeline: UpdateWorkspaceRoot re-roots later calls") {
  pike::EventLoop loop;
  TempDir first;
  TempDir second;
  WriteFile(JoinPath(first.Path(), "where.txt"), "first\n");
  WriteFile(JoinPath(second.Path(), "where.txt"), "second\n");
  ToolPipeline pipeline = MakePipeline(loop, first.Path());

  ToolOutcome before =
      RunOne(loop, pipeline, "before", "read", R"({"path":"where.txt"})");
  REQUIRE(before.success);
  CHECK(before.content ==
        "File: where.txt (lines 1-1 of 1)\n"
        "1\xE2\x86\x92"
        "first\n");

  pipeline.UpdateWorkspaceRoot(second.Path());
  CHECK(pipeline.WorkspaceRoot() == second.Path());
  ToolOutcome after =
      RunOne(loop, pipeline, "after", "read", R"({"path":"where.txt"})");
  REQUIRE(after.success);
  CHECK(after.content ==
        "File: where.txt (lines 1-1 of 1)\n"
        "1\xE2\x86\x92"
        "second\n");

  pipeline.UpdateWorkspaceRoot(second.Path() + "/missing");
  const ToolOutcome invalid =
      RunOne(loop, pipeline, "invalid", "read", R"({"path":"where.txt"})");
  CHECK_FALSE(invalid.success);
}

TEST_CASE(
    "ToolPipeline validation: unknown fields are rejected by the schema") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "notes.txt"), "safe\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "call_extra",
                      .name = "read",
                      .arguments = R"({"path":"notes.txt","truncate":true})"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(outcomes[0].error.message.find("unknown") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline validation: missing required content never truncates an "
    "existing file") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "keep.txt"), "keep me\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const ToolOutcome missing =
      RunOne(loop, pipeline, "c_missing", "write", R"({"path":"keep.txt"})");
  CHECK(missing.success == false);
  CHECK(missing.error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(missing.error.message.find("content") != std::string::npos);

  // A missing required field is not the same request as an explicit empty
  // value: only the latter is allowed to produce an empty file.
  CHECK(ReadFileText(workspace.Path(), "keep.txt") == "keep me\n");
  const ToolOutcome empty = RunOne(loop, pipeline, "c_empty", "write",
                                   R"({"path":"empty.txt","content":""})");
  CHECK(empty.success == true);
  CHECK(ReadFileText(workspace.Path(), "empty.txt").empty());
}

TEST_CASE(
    "ToolPipeline validation: argument values outside the schema are "
    "rejected") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("read rejects unknown legacy keys") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c_legacy_line_offset", "read",
               R"({"path":"x.txt","line_offset":1})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(outcome.error.message.find("line_offset") != std::string::npos);
  }

  SUBCASE("read rejects negative limit") {
    const ToolOutcome outcome = RunOne(loop, pipeline, "c_neg_limit", "read",
                                       R"({"path":"x.txt","limit":-5})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
  }

  SUBCASE("bash timeout must be positive") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c_zero_bash_timeout", "bash",
               R"({"command":"true","timeout":0})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(outcome.error.message.find("timeout") != std::string::npos);
  }

  SUBCASE("bash rejects legacy timeout_ms key") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c_legacy_bash_timeout_ms", "bash",
               R"({"command":"true","timeout_ms":1000})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(outcome.error.message.find("timeout_ms") != std::string::npos);
  }
}

TEST_CASE(
    "ToolPipeline read: full content, offset, limit, directories, and empty") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "notes.txt"),
            "alpha\nbeta\ngamma\ndelta\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("reads the full file without offset or limit") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c1", "read", R"({"path":"notes.txt"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "File: notes.txt (lines 1-4 of 4)\n"
          "1\xE2\x86\x92"
          "alpha\n2\xE2\x86\x92"
          "beta\n3\xE2\x86\x92"
          "gamma\n"
          "4\xE2\x86\x92"
          "delta\n");
    CHECK(outcome.content.find("[Note:") == std::string::npos);
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find("\"file_identity\"") !=
          std::string::npos);
    CHECK(outcome.structured_json->find("\"page_hash\"") != std::string::npos);
    CHECK(outcome.structured_json->find("\"page_stop\":\"end_of_file\"") !=
          std::string::npos);
    CHECK(outcome.structured_json->find("alpha") == std::string::npos);
  }

  SUBCASE("offset selects the 1-based starting line") {
    const ToolOutcome outcome = RunOne(loop, pipeline, "c2", "read",
                                       R"({"path":"notes.txt","offset":2})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "File: notes.txt (lines 2-4 of 4, end of file)\n"
          "2\xE2\x86\x92"
          "beta\n3\xE2\x86\x92"
          "gamma\n4\xE2\x86\x92"
          "delta\n");
  }

  SUBCASE("limit caps returned lines and emits continuation cue") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c3", "read",
               R"({"path":"notes.txt","offset":2,"limit":2})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "File: notes.txt (lines 2-3 of 4, truncated)\n"
          "2\xE2\x86\x92"
          "beta\n3\xE2\x86\x92"
          "gamma\n"
          "[Line limit reached. Continue with offset=4, limit=2.]");
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(
              R"("next_read":{"path":"notes.txt","offset":4,"limit":2})") !=
          std::string::npos);
  }

  SUBCASE("reads directories with sorted entries") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c_dir", "read", R"({"path":"."})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "Directory: . (entries 1-1 of 1)\n"
          "notes.txt\n");
  }

  SUBCASE("empty file succeeds cleanly at offset=1 and offset=2") {
    WriteFile(JoinPath(workspace.Path(), "empty.txt"), "");
    const ToolOutcome ok =
        RunOne(loop, pipeline, "c_empty1", "read", R"({"path":"empty.txt"})");
    CHECK(ok.success == true);
    CHECK(ok.content == "File: empty.txt (empty file, 0 lines)");
    REQUIRE(ok.structured_json.has_value());
    CHECK(ok.structured_json->find("\"page_stop\":\"empty_file\"") !=
          std::string::npos);

    const ToolOutcome oob = RunOne(loop, pipeline, "c_empty2", "read",
                                   R"({"path":"empty.txt","offset":2})");
    CHECK(oob.success == true);
    CHECK(oob.content ==
          "File: empty.txt (offset 2 is past EOF; empty file, 0 lines)");
  }

  SUBCASE("offset past EOF returns disclosed tail fallback") {
    const ToolOutcome outcome = RunOne(loop, pipeline, "c4", "read",
                                       R"({"path":"notes.txt","offset":99})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "File: notes.txt (offset 99 is past EOF; file has 4 lines — showing "
          "lines 1-4)\n"
          "1\xE2\x86\x92"
          "alpha\n2\xE2\x86\x92"
          "beta\n3\xE2\x86\x92"
          "gamma\n4\xE2\x86\x92"
          "delta\n");
  }

  SUBCASE("a file without a trailing newline keeps its last line") {
    WriteFile(JoinPath(workspace.Path(), "bare.txt"), "one\ntwo");
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c5", "read", R"({"path":"bare.txt"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "File: bare.txt (lines 1-2 of 2)\n"
          "1\xE2\x86\x92"
          "one\n2\xE2\x86\x92"
          "two\n");
  }

  SUBCASE("reading a missing file is a structured kNotFound outcome") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c6", "read", R"({"path":"missing.txt"})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kNotFound);
  }

  SUBCASE("cancelled CancelToken aborts read with kCancelled") {
    pike::CancelSource cancel_source;
    cancel_source.Cancel();
    std::vector<ToolOutcome> outcomes;
    const std::vector<ToolCallRequest> calls{ToolCallRequest{
        .id = "c_cancel",
        .name = "read",
        .arguments = R"({"path":"notes.txt"})",
    }};
    auto op = pike::StartTask(
        loop, pipeline.ExecuteBatch(calls, {}, cancel_source.Token()),
        [&outcomes](std::vector<ToolOutcome> res) {
          outcomes = std::move(res);
        });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    REQUIRE(outcomes.size() == 1);
    CHECK(outcomes[0].success == false);
    CHECK(outcomes[0].error.code == pike::ErrorCode::kCancelled);
  }
}

TEST_CASE(
    "ToolPipeline read: non-regular files are rejected with a structured "
    "error") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("a FIFO with a live writer fails immediately instead of spinning") {
    const std::string fifo = JoinPath(workspace.Path(), "pipe.fifo");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    // A live reader+writer pair makes a naive O_NONBLOCK read report EAGAIN
    // forever, so the old executor spun 0ms timers until the 30s deadline.
    const int reader = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    REQUIRE(reader >= 0);
    const int writer = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    REQUIRE(writer >= 0);
    const auto started = std::chrono::steady_clock::now();
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "fifo", "read", R"({"path":"pipe.fifo"})");
    const auto elapsed = std::chrono::steady_clock::now() - started;
    REQUIRE(::close(writer) == 0);
    REQUIRE(::close(reader) == 0);
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(outcome.error.message.find("not a regular file") !=
          std::string::npos);
    CHECK(elapsed < std::chrono::seconds{5});
  }

  SUBCASE("an empty directory succeeds with a directory listing") {
    REQUIRE(::mkdir(JoinPath(workspace.Path(), "dir").c_str(), 0755) == 0);
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "dir", "read", R"({"path":"dir"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content == "Directory: dir (empty directory, 0 entries)");
  }

  SUBCASE("a unix socket is rejected as a non-regular file") {
    const std::string path = JoinPath(workspace.Path(), "sock");
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    REQUIRE(path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "sock", "read", R"({"path":"sock"})");
    REQUIRE(::close(fd) == 0);
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(outcome.error.message.find("not a regular file") !=
          std::string::npos);
  }

  SUBCASE("a character device node (/dev/null) is rejected as non-regular") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "devnull", "read", R"({"path":"/dev/null"})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(outcome.error.message.find("char_device") != std::string::npos);
    CHECK(outcome.error.message.find("not a regular file") !=
          std::string::npos);
  }
}

TEST_CASE(
    "ToolPipeline write: non-regular targets are rejected without opening "
    "them") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("a FIFO target with a live reader never receives a write") {
    const std::string fifo = JoinPath(workspace.Path(), "sink.fifo");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    // A live reader makes the old O_WRONLY open() succeed immediately, so a
    // regression is an observable wrong write instead of an indefinite hang.
    const int reader = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    REQUIRE(reader >= 0);
    const auto started = std::chrono::steady_clock::now();
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "fifo_write", "write",
               R"({"path":"sink.fifo","content":"pwned\n"})");
    const auto elapsed = std::chrono::steady_clock::now() - started;
    REQUIRE(::close(reader) == 0);
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(outcome.error.message.find("not a regular file") !=
          std::string::npos);
    CHECK(elapsed < std::chrono::seconds{5});
    struct stat st{};
    REQUIRE(::lstat(fifo.c_str(), &st) == 0);
    CHECK(S_ISFIFO(st.st_mode));
  }

  SUBCASE("a directory target is rejected as a non-regular file") {
    REQUIRE(::mkdir(JoinPath(workspace.Path(), "dir").c_str(), 0755) == 0);
    const ToolOutcome outcome = RunOne(loop, pipeline, "dir_write", "write",
                                       R"({"path":"dir","content":"pwned\n"})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(outcome.error.message.find("not a regular file") !=
          std::string::npos);
  }

  SUBCASE("a unix socket target is rejected as a non-regular file") {
    const std::string path = JoinPath(workspace.Path(), "sock");
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    REQUIRE(path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "sock_write", "write",
               R"({"path":"sock","content":"pwned\n"})");
    REQUIRE(::close(fd) == 0);
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(outcome.error.message.find("not a regular file") !=
          std::string::npos);
  }
}

TEST_CASE(
    "ToolPipeline write: a FIFO planted after authorization is rejected "
    "without blocking") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string fifo = JoinPath(workspace.Path(), "late.fifo");
  int reader = -1;
  bool planted = false;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .observer = [&reader, &planted, &fifo](
                       const ToolCallRequest& call,
                       ToolPipeline::ExecutionPhase phase) {
         if (call.id != "plant_fifo" ||
             phase != ToolPipeline::ExecutionPhase::kStarted || planted) {
           return;
         }
         const bool made = ::mkfifo(fifo.c_str(), 0644) == 0;
         reader = made ? ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)
                       : -1;
         planted = made && reader >= 0;
       }}};

  const auto started = std::chrono::steady_clock::now();
  const ToolOutcome outcome =
      RunOne(loop, pipeline, "plant_fifo", "write",
             R"({"path":"late.fifo","content":"pwned\n"})");
  const auto elapsed = std::chrono::steady_clock::now() - started;
  if (reader >= 0) {
    REQUIRE(::close(reader) == 0);
  }
  REQUIRE(planted);
  CHECK(outcome.success == false);
  CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
  CHECK(outcome.error.message.find("not a regular file") != std::string::npos);
  CHECK(elapsed < std::chrono::seconds{5});
  struct stat st{};
  REQUIRE(::lstat(fifo.c_str(), &st) == 0);
  CHECK(S_ISFIFO(st.st_mode));
}

TEST_CASE(
    "ToolPipeline path resolution: unconfined paths and tilde expansion work") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir outside;
  WriteFile(JoinPath(outside.Path(), "secret.txt"), "outside text\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("relative traversal to outside file is permitted") {
    const std::string rel =
        "../" + outside.Path().substr(outside.Path().find_last_of('/') + 1) +
        "/secret.txt";
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c1", "read", R"({"path":")" + rel + R"("})");
    CHECK(outcome.success == true);
    CHECK(outcome.content == "File: " + rel +
                                 " (lines 1-1 of 1)\n"
                                 "1\xE2\x86\x92"
                                 "outside text\n");
  }

  SUBCASE("absolute paths outside the workspace are permitted") {
    const std::string ext_path = JoinPath(outside.Path(), "secret.txt");
    const ToolOutcome outcome = RunOne(loop, pipeline, "c2", "read",
                                       R"({"path":")" + ext_path + R"("})");
    CHECK(outcome.success == true);
    CHECK(outcome.content == "File: " + ext_path +
                                 " (lines 1-1 of 1)\n"
                                 "1\xE2\x86\x92"
                                 "outside text\n");
  }

  SUBCASE("absolute paths inside the workspace are allowed") {
    WriteFile(JoinPath(workspace.Path(), "ok.txt"), "in\n");
    const std::string ok_path = workspace.Path() + "/ok.txt";
    const ToolOutcome outcome = RunOne(loop, pipeline, "c3", "read",
                                       R"({"path":")" + ok_path + R"("})");
    CHECK(outcome.success == true);
    CHECK(outcome.content == "File: " + ok_path +
                                 " (lines 1-1 of 1)\n"
                                 "1\xE2\x86\x92"
                                 "in\n");
  }

  SUBCASE("leading @ prefix is stripped and dot-dot resolves cleanly") {
    WriteFile(JoinPath(workspace.Path(), "ok2.txt"), "in\n");
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c4", "read", R"({"path":"@sub/../ok2.txt"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "File: @sub/../ok2.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "in\n");
  }

  SUBCASE("tilde expands against HOME") {
    const char* prev_home = std::getenv("HOME");
    std::string saved = prev_home ? prev_home : "";
    ::setenv("HOME", outside.Path().c_str(), 1);
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c5", "read", R"({"path":"~/secret.txt"})");
    if (prev_home) {
      ::setenv("HOME", saved.c_str(), 1);
    } else {
      ::unsetenv("HOME");
    }
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "File: ~/secret.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "outside text\n");
  }
}

TEST_CASE(
    "ToolPipeline path resolution: symlinks follow OS permissions for read, "
    "edit, and write") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir outside;
  WriteFile(JoinPath(outside.Path(), "secret.txt"), "outside secret\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  REQUIRE(::symlink(JoinPath(outside.Path(), "secret.txt").c_str(),
                    JoinPath(workspace.Path(), "link.txt").c_str()) == 0);
  REQUIRE(::symlink(outside.Path().c_str(),
                    JoinPath(workspace.Path(), "linkdir").c_str()) == 0);
  REQUIRE(::symlink(JoinPath(outside.Path(), "dangling_target.txt").c_str(),
                    JoinPath(workspace.Path(), "dangling.txt").c_str()) == 0);

  SUBCASE("reading and editing through a symlinked file preserves the link") {
    const ToolOutcome r =
        RunOne(loop, pipeline, "c1", "read", R"({"path":"link.txt"})");
    CHECK(r.success == true);
    CHECK(r.content ==
          "File: link.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "outside secret\n");

    const ToolOutcome e = RunOne(
        loop, pipeline, "c1e", "edit",
        R"({"path":"link.txt","edits":[{"old_text":"outside","new_text":"symlinked"}]})");
    CHECK(e.success == true);
    CHECK(ReadFileText(outside.Path(), "secret.txt") == "symlinked secret\n");
    struct stat link_st{};
    REQUIRE(::lstat(JoinPath(workspace.Path(), "link.txt").c_str(), &link_st) ==
            0);
    CHECK(S_ISLNK(link_st.st_mode));
  }

  SUBCASE("reading and editing through a symlinked directory succeeds") {
    const ToolOutcome r = RunOne(loop, pipeline, "c2", "read",
                                 R"({"path":"linkdir/secret.txt"})");
    CHECK(r.success == true);
    CHECK(r.content ==
          "File: linkdir/secret.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "outside secret\n");

    const ToolOutcome e = RunOne(
        loop, pipeline, "c3", "edit",
        R"({"path":"linkdir/secret.txt","edits":[{"old_text":"outside","new_text":"updated"}]})");
    CHECK(e.success == true);
    CHECK(ReadFileText(outside.Path(), "secret.txt") == "updated secret\n");
  }

  SUBCASE("writing through a dangling symlink creates its target") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c4", "write",
               R"({"path":"dangling.txt","content":"created via link\n"})");
    CHECK(outcome.success == true);
    CHECK(ReadFileText(outside.Path(), "dangling_target.txt") ==
          "created via link\n");
    struct stat link_st{};
    REQUIRE(::lstat(JoinPath(workspace.Path(), "dangling.txt").c_str(),
                    &link_st) == 0);
    CHECK(S_ISLNK(link_st.st_mode));
  }
}

TEST_CASE(
    "ToolPipeline write: creates missing parent directories and overwrites") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("creates missing parent directories") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c1", "write",
               R"({"path":"deep/nested/dir/file.txt","content":"created\n"})");
    CHECK(outcome.success == true);
    const int fd =
        ::open(JoinPath(workspace.Path(), "deep/nested/dir/file.txt").c_str(),
               O_RDONLY);
    REQUIRE(fd >= 0);
    char buf[64];
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    REQUIRE(::close(fd) == 0);
    REQUIRE(n > 0);
    CHECK(std::string(buf, static_cast<std::size_t>(n)) == "created\n");
  }

  SUBCASE("overwrites an existing file") {
    WriteFile(JoinPath(workspace.Path(), "existing.txt"), "before\n");
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c2", "write",
               R"({"path":"existing.txt","content":"after\n"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content.find("wrote 6 bytes") != std::string::npos);
    const int fd =
        ::open(JoinPath(workspace.Path(), "existing.txt").c_str(), O_RDONLY);
    REQUIRE(fd >= 0);
    char buf[64];
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    REQUIRE(::close(fd) == 0);
    REQUIRE(n > 0);
    CHECK(std::string(buf, static_cast<std::size_t>(n)) == "after\n");
  }
}

TEST_CASE(
    "ToolPipeline write: a target swapped after authorization is rejected") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir outside;
  WriteFile(JoinPath(workspace.Path(), "victim.txt"), "inside\n");
  WriteFile(JoinPath(outside.Path(), "secret.txt"), "outside\n");

  bool swapped = false;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .observer = [&swapped, &workspace, &outside](
                       const ToolCallRequest& call,
                       ToolPipeline::ExecutionPhase phase) {
         if (call.id != "swap_write" ||
             phase != ToolPipeline::ExecutionPhase::kStarted || swapped) {
           return;
         }
         swapped =
             ::unlink(JoinPath(workspace.Path(), "victim.txt").c_str()) == 0;
         swapped =
             swapped &&
             ::symlink(JoinPath(outside.Path(), "secret.txt").c_str(),
                       JoinPath(workspace.Path(), "victim.txt").c_str()) == 0;
       }}};

  const ToolOutcome outcome =
      RunOne(loop, pipeline, "swap_write", "write",
             R"({"path":"victim.txt","content":"pwned\n"})");
  REQUIRE(swapped);
  CHECK(outcome.success == false);
  CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
  CHECK(outcome.error.message.find("changed") != std::string::npos);
  // The swap target outside the workspace is never opened or truncated.
  CHECK(ReadFileText(outside.Path(), "secret.txt") == "outside\n");
}

TEST_CASE(
    "ToolPipeline edit: edits[] applies unique replacements against the "
    "original content") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("replaces exactly one occurrence") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"),
              "int main() {\n    return 0;\n}\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "c1", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"return 0","new_text":"return 42"}]})");
    CHECK(outcome.success == true);
    CHECK(outcome.content.starts_with("edited code.txt\n"));
    CHECK(outcome.content.find("--- a/code.txt\n+++ b/code.txt\n") !=
          std::string::npos);
    CHECK(outcome.content.find("@@ -1,3 +1,3 @@\n") != std::string::npos);
    CHECK(outcome.content.find("-    return 0;\n+    return 42;\n") !=
          std::string::npos);
    CHECK(ReadFileText(workspace.Path(), "code.txt") ==
          "int main() {\n    return 42;\n}\n");
  }

  SUBCASE("applies multiple disjoint edits in one call") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "alpha beta gamma\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "c2", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"alpha","new_text":"ALPHA"},{"old_text":"gamma","new_text":"GAMMA"}]})");
    CHECK(outcome.success == true);
    CHECK(outcome.content.starts_with("edited code.txt (2 edits)\n"));
    CHECK(outcome.content.find("-alpha beta gamma\n+ALPHA beta GAMMA\n") !=
          std::string::npos);
    CHECK(ReadFileText(workspace.Path(), "code.txt") == "ALPHA beta GAMMA\n");
  }

  SUBCASE(
      "every edit is matched against the original file, never incrementally") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "one two\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "c3", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"one","new_text":"two"},{"old_text":"two","new_text":"three"}]})");
    CHECK(outcome.success == true);
    CHECK(ReadFileText(workspace.Path(), "code.txt") == "two three\n");
  }

  SUBCASE("fails deterministically when old_text occurs zero times") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "alpha\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "c4", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"missing","new_text":"x"}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(outcome.error.message.find("Could not find the exact text") !=
          std::string::npos);
    CHECK(ReadFileText(workspace.Path(), "code.txt") == "alpha\n");
  }

  SUBCASE("fails deterministically when old_text occurs multiple times") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "dup\ndup\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "c5", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"dup","new_text":"x"}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(outcome.error.message.find("Found 2 occurrences of the text") !=
          std::string::npos);
    CHECK(ReadFileText(workspace.Path(), "code.txt") == "dup\ndup\n");
  }
}

TEST_CASE("ToolPipeline edit: rejects unschemaed top-level or camelCase keys") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "code.txt"), "before\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const ToolOutcome top_snake =
      RunOne(loop, pipeline, "top_snake", "edit",
             R"({"path":"code.txt","old_text":"before","new_text":"after"})");
  CHECK(top_snake.success == false);
  CHECK(top_snake.error.code == pike::ErrorCode::kToolValidationFailed);

  const ToolOutcome entry_camel = RunOne(
      loop, pipeline, "entry_camel", "edit",
      R"({"path":"code.txt","edits":[{"oldText":"before","newText":"after"}]})");
  CHECK(entry_camel.success == false);
  CHECK(entry_camel.error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(ReadFileText(workspace.Path(), "code.txt") == "before\n");
}

TEST_CASE(
    "ToolPipeline edit: overlaps and any failed edit leave the file "
    "untouched") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("rejects overlapping edits before writing") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "abcde\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "overlap", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"abc","new_text":"x"},{"old_text":"bcd","new_text":"y"}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(outcome.error.message.find("overlap") != std::string::npos);
    CHECK(outcome.error.message.find("edits[0]") != std::string::npos);
    CHECK(outcome.error.message.find("edits[1]") != std::string::npos);
    CHECK(ReadFileText(workspace.Path(), "code.txt") == "abcde\n");
  }

  SUBCASE("rejects duplicate edits of the same region as overlapping") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "only once\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "duplicate", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"once","new_text":"a"},{"old_text":"once","new_text":"b"}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(outcome.error.message.find("overlap") != std::string::npos);
    CHECK(ReadFileText(workspace.Path(), "code.txt") == "only once\n");
  }

  SUBCASE("a later failed edit does not commit the earlier matches") {
    WriteFile(JoinPath(workspace.Path(), "code.txt"), "first\nsecond\n");
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "partial", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"first","new_text":"FIRST"},{"old_text":"missing","new_text":"x"}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(outcome.error.message.find("edits[1]") != std::string::npos);
    CHECK(outcome.error.message.find("Could not find edits[1]") !=
          std::string::npos);
    CHECK(ReadFileText(workspace.Path(), "code.txt") == "first\nsecond\n");
  }

  SUBCASE("a missing target file is reported without creating it") {
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "missing_target", "edit",
        R"({"path":"nope.txt","edits":[{"old_text":"a","new_text":"b"}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kNotFound);
    CHECK(::access(JoinPath(workspace.Path(), "nope.txt").c_str(), F_OK) != 0);
  }
}

TEST_CASE(
    "ToolPipeline edit: unknown fields and malformed edits are schema "
    "violations") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "code.txt"), "alpha\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("rejects an unknown top-level field") {
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "top_unknown", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"alpha","new_text":"beta"}],"replace_all":true})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(outcome.error.message.find("unknown") != std::string::npos);
  }

  SUBCASE("rejects an unknown field inside an edit") {
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "entry_unknown", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"alpha","new_text":"beta","replace_all":true}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(outcome.error.message.find("unknown") != std::string::npos);
  }

  SUBCASE("requires both fields in every edit") {
    const ToolOutcome missing_new =
        RunOne(loop, pipeline, "missing_new", "edit",
               R"({"path":"code.txt","edits":[{"old_text":"alpha"}]})");
    CHECK(missing_new.success == false);
    CHECK(missing_new.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(missing_new.error.message.find("new_text") != std::string::npos);

    const ToolOutcome missing_old =
        RunOne(loop, pipeline, "missing_old", "edit",
               R"({"path":"code.txt","edits":[{"new_text":"beta"}]})");
    CHECK(missing_old.success == false);
    CHECK(missing_old.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(missing_old.error.message.find("old_text") != std::string::npos);
  }

  SUBCASE("rejects an empty edits array") {
    const ToolOutcome outcome = RunOne(loop, pipeline, "empty_edits", "edit",
                                       R"({"path":"code.txt","edits":[]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(outcome.error.message.find("at least one") != std::string::npos);
  }

  SUBCASE("rejects an empty old_text") {
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "empty_old", "edit",
        R"({"path":"code.txt","edits":[{"old_text":"","new_text":"beta"}]})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(outcome.error.message.find("non-empty") != std::string::npos);
  }

  CHECK(ReadFileText(workspace.Path(), "code.txt") == "alpha\n");
}

TEST_CASE(
    "ToolPipeline schema: default active tools are Pi coding defaults and "
    "ExecuteBatch coroutine") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const std::vector<pike::ai::ToolSchema> schemas = pipeline.ToolSchemas();
  REQUIRE(schemas.size() == 4);
  CHECK(schemas[0].name == "read");
  CHECK(schemas[1].name == "bash");
  CHECK(schemas[2].name == "edit");
  CHECK(schemas[3].name == "write");

  CHECK(schemas[0].parameters_json.find("\"offset\"") != std::string::npos);
  CHECK(schemas[0].parameters_json.find("\"line_offset\"") ==
        std::string::npos);
  CHECK(schemas[0].parameters_json.find("\"limit\"") != std::string::npos);
  CHECK(schemas[0].parameters_json.find("\"raw\"") == std::string::npos);
  CHECK(schemas[1].parameters_json.find("\"timeout\"") != std::string::npos);
  CHECK(schemas[1].parameters_json.find("timeout_ms") == std::string::npos);
  CHECK(schemas[2].description.find("non-overlapping") != std::string::npos);
  CHECK(schemas[2].parameters_json.find("\"edits\"") != std::string::npos);
  CHECK(schemas[2].parameters_json.find("\"old_text\"") != std::string::npos);
  CHECK(schemas[2].parameters_json.find("\"new_text\"") != std::string::npos);
  CHECK(schemas[2].parameters_json.find("oldText") == std::string::npos);

  CHECK(pipeline.HasTool("grep"));
  CHECK(pipeline.HasTool("find"));
  CHECK(pipeline.HasTool("ls"));
  CHECK(pipeline.HasTool("tool_search"));

  CHECK(!pipeline.HasTool("read_file"));
  CHECK(!pipeline.HasTool("write_file"));
  CHECK(!pipeline.HasTool("edit_file"));
  CHECK(!pipeline.HasTool("session_search"));
  CHECK(!pipeline.HasTool("exec_command"));
  CHECK(!pipeline.HasTool("write_stdin"));
  CHECK(!pipeline.HasTool("manage_process"));
  CHECK(!pipeline.HasTool("apply_patch"));
  CHECK(!pipeline.HasTool("repo_outline"));
  CHECK(!pipeline.HasTool("read_symbol"));
  CHECK(!pipeline.HasTool("delegate_agent"));
  CHECK(!pipeline.HasTool("wait_agents"));

  // Activating grep/find/ls exposes their snake_case schemas.
  pipeline.SetActiveTools({"read", "grep", "find", "ls"});
  const std::vector<pike::ai::ToolSchema> search_schemas =
      pipeline.ToolSchemas();
  REQUIRE(search_schemas.size() == 4);
  CHECK(search_schemas[1].name == "grep");
  CHECK(search_schemas[1].parameters_json.find("\"ignore_case\"") !=
        std::string::npos);
  CHECK(search_schemas[1].parameters_json.find("ignoreCase") ==
        std::string::npos);

  const ToolOutcome legacy =
      RunOne(loop, pipeline, "old_name", "read_file", R"({"path":"x.txt"})");
  CHECK(legacy.success == false);
  CHECK(legacy.error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(legacy.error.message.find("unknown tool") != std::string::npos);

  // Verify ExecuteBatch coroutine directly.
  WriteFile(JoinPath(workspace.Path(), "coro.txt"), "hello coro\n");
  std::vector<ToolOutcome> coro_outcomes;
  const std::vector<ToolCallRequest> coro_calls{ToolCallRequest{
      .id = "rd1",
      .name = "read",
      .arguments = R"({"path":"coro.txt"})",
  }};
  auto op = pike::StartTask(loop, pipeline.ExecuteBatch(coro_calls),
                            [&coro_outcomes](std::vector<ToolOutcome> res) {
                              coro_outcomes = std::move(res);
                            });
  REQUIRE(loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
  REQUIRE(coro_outcomes.size() == 1);
  CHECK(coro_outcomes[0].success);
  CHECK(coro_outcomes[0].content ==
        "File: coro.txt (lines 1-1 of 1)\n"
        "1\xE2\x86\x92"
        "hello coro\n");
}

TEST_CASE(
    "ToolPipeline edit: a target swapped after authorization is rejected "
    "before rewrite") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir outside;
  WriteFile(JoinPath(workspace.Path(), "code.txt"), "inside text\n");
  WriteFile(JoinPath(outside.Path(), "secret.txt"), "outside text\n");

  bool swapped = false;
  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .observer = [&swapped, &workspace, &outside](
                       const ToolCallRequest& call,
                       ToolPipeline::ExecutionPhase phase) {
         if (call.id != "swap_edit" ||
             phase != ToolPipeline::ExecutionPhase::kStarted || swapped) {
           return;
         }
         swapped =
             ::unlink(JoinPath(workspace.Path(), "code.txt").c_str()) == 0;
         swapped =
             swapped &&
             ::symlink(JoinPath(outside.Path(), "secret.txt").c_str(),
                       JoinPath(workspace.Path(), "code.txt").c_str()) == 0;
       }}};

  const ToolOutcome outcome = RunOne(
      loop, pipeline, "swap_edit", "edit",
      R"({"path":"code.txt","edits":[{"old_text":"outside","new_text":"pwned"}]})");
  REQUIRE(swapped);
  CHECK(outcome.success == false);
  CHECK(outcome.error.code == pike::ErrorCode::kInvalidArgument);
  CHECK(outcome.error.message.find("changed") != std::string::npos);
  CHECK(ReadFileText(outside.Path(), "secret.txt") == "outside text\n");
}

TEST_CASE(
    "ToolPipeline bash: asynchronous shell execution inside the workspace") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("captures stdout and exit code") {
    const ToolOutcome outcome = RunOne(loop, pipeline, "c1", "bash",
                                       R"({"command":"printf hello; exit 3"})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(outcome.error.message == "Command exited with code 3");
    CHECK(outcome.content == "hello\nCommand exited with code 3");
  }

  SUBCASE("runs with the workspace as its working directory") {
    WriteFile(JoinPath(workspace.Path(), "here.txt"), "x");
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c2", "bash",
               R"({"command":"test -f here.txt && pwd"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content.find(workspace.Path()) != std::string::npos);
  }

  SUBCASE("merges stdout and stderr in causal order without [stderr] marker") {
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "c3", "bash",
        R"({"command":"printf '1:out\\n'; printf '2:err\\n' >&2; printf '3:out\\n'; printf '4:err\\n' >&2"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content == "1:out\n2:err\n3:out\n4:err\n");
    CHECK(outcome.content.find("[stderr]") == std::string::npos);
  }

  SUBCASE(
      "a per-call timeout (seconds) kills the command with a kTimeout "
      "outcome") {
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "c4", "bash", R"({"command":"sleep 5","timeout":0.1})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kTimeout);
  }

  SUBCASE("retired timeout_ms parameter is rejected by schema validation") {
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "c4b", "bash",
               R"({"command":"echo hi","timeout_ms":100})");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolValidationFailed);
  }

  SUBCASE("a failing command does not block the batch") {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "fail",
                        .name = "bash",
                        .arguments = R"({"command":"exit 1"})"},
        ToolCallRequest{.id = "ok",
                        .name = "bash",
                        .arguments = R"({"command":"echo still-running"})"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 2);
    CHECK(outcomes[0].success == false);
    CHECK(outcomes[0].error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(outcomes[1].success == true);
    CHECK(outcomes[1].content.find("still-running") != std::string::npos);
  }
}

TEST_CASE("ToolPipeline: CancelActive stops the in-flight bash child") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  // The interrupt arrives from a reactor callback while Execute() pumps the
  // child, exactly like a Session Coordinator InterruptRun.
  bool cancel_reported = false;
  const pike::OpId timer = loop.ScheduleTimerAfter(
      pike::EventLoop::Milliseconds{50},
      [&] { cancel_reported = pipeline.CancelActive() == 1; });

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "c_cancel",
                      .name = "bash",
                      .arguments = R"({"command":"sleep 30","timeout":3})"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);
  (void)loop.CancelTimer(timer);

  REQUIRE(outcomes.size() == 1);
  CHECK(cancel_reported);
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kCancelled);
  // The interrupt is idempotent: nothing is left in flight to cancel.
  CHECK(pipeline.CancelActive() == 0);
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
    const auto elapsed = pike::EventLoop::Now() - started;
    CHECK(elapsed < std::chrono::milliseconds{1500});
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == pike::ErrorCode::kTimeout);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(outcome.content.find("armed\n") != std::string::npos);
    CHECK(outcome.content.find("cleaned\n") != std::string::npos);
    CHECK(outcome.content.find("Command timed out after") != std::string::npos);
  }

  SUBCASE(
      "timeout escalates to SIGKILL across process group when SIGTERM is "
      "ignored") {
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_termination_grace = std::chrono::milliseconds{120}}};
    const auto started = pike::EventLoop::Now();
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "t_trap", "bash",
        R"({"command":"trap '' TERM; bash -c \"trap '' TERM; sleep 60\" & printf '%s\\n%s\\n' $$ $!; wait","timeout":0.1})");
    const auto elapsed = pike::EventLoop::Now() - started;
    CHECK(elapsed >= std::chrono::milliseconds{180});
    CHECK(elapsed < std::chrono::seconds{2});
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == pike::ErrorCode::kTimeout);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);

    const std::size_t nl1 = outcome.content.find('\n');
    REQUIRE(nl1 != std::string::npos);
    const std::size_t nl2 = outcome.content.find('\n', nl1 + 1);
    REQUIRE(nl2 != std::string::npos);
    const long leader_pid = std::atol(outcome.content.substr(0, nl1).c_str());
    const long child_pid =
        std::atol(outcome.content.substr(nl1 + 1, nl2 - nl1 - 1).c_str());
    REQUIRE(leader_pid > 1);
    REQUIRE(child_pid > 1);
    CHECK(WaitBashTestProcessNotAlive(leader_pid, std::chrono::seconds{2}));
    CHECK(WaitBashTestProcessNotAlive(child_pid, std::chrono::seconds{2}));
  }

  SUBCASE(
      "echo ok; sleep 60 & resolves in ~200ms as OrphanedPipe{0} and kills "
      "descendant") {
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_orphan_pipe_drain = std::chrono::milliseconds{200}}};
    const auto started = pike::EventLoop::Now();
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "orphan_ok", "bash",
               R"({"command":"sleep 60 & echo $!; echo ok"})");
    const auto elapsed = pike::EventLoop::Now() - started;
    CHECK(elapsed >= std::chrono::milliseconds{150});
    CHECK(elapsed < std::chrono::milliseconds{1500});
    CHECK(outcome.success == true);
    CHECK(outcome.content.find("ok\n") != std::string::npos);
    CHECK(outcome.content.find(
              "[Note: shell exited with code 0, but background child processes "
              "kept stdout/stderr open and were terminated]") !=
          std::string::npos);
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(
              R"("execution_stop":"orphaned_pipe")") != std::string::npos);
    CHECK(outcome.structured_json->find(R"("exit_code":0)") !=
          std::string::npos);
    CHECK(outcome.structured_json->find(
              R"("orphaned_processes_killed":true)") != std::string::npos);

    const long descendant_pid = std::atol(outcome.content.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitBashTestProcessNotAlive(descendant_pid, std::chrono::seconds{2}));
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
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kSubprocessFailed);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(outcome.content.find("fail\n") != std::string::npos);
    CHECK(outcome.content.find(
              "[Note: shell exited with code 1, but background child processes "
              "kept stdout/stderr open and were terminated]") !=
          std::string::npos);
    CHECK(outcome.content.ends_with("Command exited with code 1"));
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(
              R"("execution_stop":"orphaned_pipe")") != std::string::npos);
    CHECK(outcome.structured_json->find(R"("exit_code":1)") !=
          std::string::npos);
    CHECK(outcome.structured_json->find(
              R"("orphaned_processes_killed":true)") != std::string::npos);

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

  SUBCASE("cooperative SIGTERM child flushes output and settles promptly") {
    std::string observed;
    bool cancel_triggered = false;
    std::optional<pike::EventLoop::Deadline> cancel_at;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_termination_grace = std::chrono::milliseconds{2000},
         .bash_interrupt_settle_wait = std::chrono::milliseconds{500}}};
    pipeline.SetOutputObserver([&](const pike::tools::ToolOutputChunk& chunk) {
      observed += chunk.text;
      if (!cancel_triggered && observed.find("armed\n") != std::string::npos) {
        cancel_triggered = true;
        cancel_at = pike::EventLoop::Now();
        CHECK(pipeline.CancelActive() == 1);
      }
    });

    const ToolOutcome outcome = RunOne(
        loop, pipeline, "int_coop", "bash",
        R"({"command":"trap 'echo cleaned; exit 0' TERM; echo armed; sleep 60 >/dev/null 2>&1 & wait"})");
    REQUIRE(cancel_triggered);
    REQUIRE(cancel_at.has_value());
    CHECK(pike::EventLoop::Now() - *cancel_at < std::chrono::milliseconds{450});
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == pike::ErrorCode::kCancelled);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(outcome.content.find("armed\n") != std::string::npos);
    CHECK(outcome.content.find("cleaned\n") != std::string::npos);
    CHECK(outcome.content.ends_with("Command aborted"));
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(R"("execution_stop":"aborted")") !=
          std::string::npos);
    CHECK(pipeline.CancelActive() == 0);
  }

  SUBCASE(
      "SIGTERM-ignoring child settles at settle window with partial output "
      "and spill file intact while reaping asynchronously at grace expiry") {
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
    const auto settle_elapsed = pike::EventLoop::Now() - *cancel_at;
    CHECK(settle_elapsed >= std::chrono::milliseconds{100});
    CHECK(settle_elapsed < std::chrono::milliseconds{500});

    CHECK_FALSE(outcome.success);
    CHECK(outcome.error.code == pike::ErrorCode::kCancelled);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(outcome.content.find("line-1-partial-data\n") != std::string::npos);
    CHECK(outcome.content.find("DONE_EMIT\n") != std::string::npos);
    CHECK(outcome.content.ends_with("Command aborted"));
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(R"("execution_stop":"aborted")") !=
          std::string::npos);
    REQUIRE(outcome.spilled_output_path.has_value());
    REQUIRE(!outcome.spilled_output_path->empty());
    CHECK(outcome.structured_json->find(*outcome.spilled_output_path) !=
          std::string::npos);

    // Spill file MUST NOT be unlinked on abort and must remain readable.
    const ToolOutcome read_back =
        RunOne(loop, pipeline, "read_aborted_spill", "read",
               R"({"path":")" + *outcome.spilled_output_path +
                   R"(","offset":1,"limit":5})");
    REQUIRE(read_back.success);
    CHECK(read_back.content.find("line-1-partial-data") != std::string::npos);

    // CancelActive is idempotent while the child is still finishing grace.
    CHECK(pipeline.CancelActive() == 0);

    // First line of captured output is the child's PID. Pump the EventLoop
    // past the 600ms grace window and confirm ProcDriver SIGKILLed and reaped
    // the child asynchronously with zero zombies.
    const long child_pid = std::atol(observed.c_str());
    REQUIRE(child_pid > 1);
    const pike::OpId reap_marker = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{750},
                                  [&] { loop.Complete(reap_marker); });
    REQUIRE(loop.RunUntil(reap_marker,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    CHECK(WaitBashTestProcessNotAlive(child_pid, std::chrono::seconds{2}));
    int status = 0;
    errno = 0;
    CHECK(waitpid(static_cast<pid_t>(child_pid), &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
  }

  SUBCASE("destroying ToolPipeline mid-interrupt-settle resumes cleanly") {
    auto pipeline = std::make_unique<ToolPipeline>(
        loop,
        ToolPipeline::Config{
            .workspace_root = workspace.Path(),
            .bash_termination_grace = std::chrono::milliseconds{2000},
            .bash_interrupt_settle_wait = std::chrono::milliseconds{1000}});
    std::string observed;
    bool cancelled = false;
    pipeline->SetOutputObserver([&](const pike::tools::ToolOutputChunk& chunk) {
      observed += chunk.text;
      if (!cancelled && observed.find("ready\n") != std::string::npos) {
        cancelled = true;
        CHECK(pipeline->CancelActive() == 1);
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{30},
                                      [&pipeline] { pipeline.reset(); });
      }
    });

    const std::vector<ToolCallRequest> calls{ToolCallRequest{
        .id = "int_teardown",
        .name = "bash",
        .arguments =
            R"({"command":"trap '' TERM; echo $$; echo ready; exec sleep 60"})",
    }};
    std::vector<ToolOutcome> outcomes;
    const pike::AsyncOp op =
        pike::StartTask(loop, pipeline->ExecuteBatch(calls),
                        [&outcomes](std::vector<ToolOutcome> res) {
                          outcomes = std::move(res);
                        });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{3})
            .has_value());
    CHECK(pipeline == nullptr);
    REQUIRE(outcomes.size() == 1);
    CHECK_FALSE(outcomes[0].success);
    CHECK(outcomes[0].error.code == pike::ErrorCode::kCancelled);

    const long child_pid = std::atol(observed.c_str());
    REQUIRE(child_pid > 1);
    const pike::OpId reap_marker = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{100},
                                  [&] { loop.Complete(reap_marker); });
    REQUIRE(loop.RunUntil(reap_marker,
                          pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    CHECK(WaitBashTestProcessNotAlive(child_pid, std::chrono::seconds{2}));
    int status = 0;
    errno = 0;
    CHECK(waitpid(static_cast<pid_t>(child_pid), &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
  }
}

TEST_CASE(
    "ToolPipeline scheduling: write and shell tools run in strict request "
    "order") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("shell commands append in request order") {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{
            .id = "s1",
            .name = "bash",
            .arguments = R"({"command":"echo first >> order.log"})"},
        ToolCallRequest{
            .id = "w1",
            .name = "write",
            .arguments = R"({"path":"order.log","content":"clobbered\n"})"},
        ToolCallRequest{
            .id = "s2",
            .name = "bash",
            .arguments = R"({"command":"echo second >> order.log"})"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 3);
    CHECK(outcomes[0].success == true);
    CHECK(outcomes[1].success == true);
    CHECK(outcomes[2].success == true);
    const int fd =
        ::open(JoinPath(workspace.Path(), "order.log").c_str(), O_RDONLY);
    REQUIRE(fd >= 0);
    std::string content;
    char buf[128];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
      content.append(buf, static_cast<std::size_t>(n));
    }
    REQUIRE(::close(fd) == 0);
    CHECK(content == "clobbered\nsecond\n");
  }

  SUBCASE("a shell tool observes mutations requested before it") {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{
            .id = "w",
            .name = "write",
            .arguments = R"({"path":"seed.txt","content":"seed\n"})"},
        ToolCallRequest{.id = "s",
                        .name = "bash",
                        .arguments = R"({"command":"cat seed.txt"})"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 2);
    CHECK(outcomes[0].success == true);
    REQUIRE(outcomes[1].success == true);
    CHECK(outcomes[1].content.find("seed") != std::string::npos);
  }
}

TEST_CASE(
    "ToolPipeline scheduling: read-only groups run concurrently at their "
    "stream position") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "doc.txt"), "original\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("reads observe every mutation requested before them") {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{
            .id = "r1", .name = "read", .arguments = R"({"path":"doc.txt"})"},
        ToolCallRequest{
            .id = "w",
            .name = "write",
            .arguments = R"({"path":"doc.txt","content":"updated\n"})"},
        ToolCallRequest{
            .id = "r2", .name = "read", .arguments = R"({"path":"doc.txt"})"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 3);
    CHECK(outcomes[0].success == true);
    CHECK(outcomes[0].content ==
          "File: doc.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "original\n");
    CHECK(outcomes[1].success == true);
    CHECK(outcomes[2].success == true);
    CHECK(outcomes[2].content ==
          "File: doc.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "updated\n");
  }

  SUBCASE(
      "reads observe a multi-edit mutation only after its request position") {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "before",
                        .name = "read",
                        .arguments = R"({"path":"doc.txt"})"},
        ToolCallRequest{
            .id = "edit",
            .name = "edit",
            .arguments =
                R"({"path":"doc.txt","edits":[{"old_text":"original","new_text":"edited"},{"old_text":"\n","new_text":"!\n"}]})"},
        ToolCallRequest{.id = "after",
                        .name = "read",
                        .arguments = R"({"path":"doc.txt"})"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 3);
    CHECK(outcomes[0].success == true);
    CHECK(outcomes[0].content ==
          "File: doc.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "original\n");
    CHECK(outcomes[1].success == true);
    CHECK(outcomes[1].content.starts_with("edited doc.txt (2 edits)\n"));
    CHECK(outcomes[1].content.find("-original\n+edited!\n") !=
          std::string::npos);
    CHECK(outcomes[2].success == true);
    CHECK(outcomes[2].content ==
          "File: doc.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "edited!\n");
  }

  SUBCASE("a failing read does not block the other reads in its group") {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "bad",
                        .name = "read",
                        .arguments = R"({"path":"missing.txt"})"},
        ToolCallRequest{
            .id = "good", .name = "read", .arguments = R"({"path":"doc.txt"})"},
        ToolCallRequest{.id = "also-good",
                        .name = "read",
                        .arguments = R"({"path":"doc.txt","limit":1})"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 3);
    CHECK(outcomes[0].success == false);
    CHECK(outcomes[0].error.code == pike::ErrorCode::kNotFound);
    CHECK(outcomes[1].success == true);
    CHECK(outcomes[1].content ==
          "File: doc.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "original\n");
    CHECK(outcomes[2].success == true);
    CHECK(outcomes[2].content ==
          "File: doc.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "original\n");
  }

  SUBCASE(
      "outcomes are normalized in request order regardless of scheduling "
      "lane") {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "r",
                        .name = "read",
                        .arguments = R"({"path":"doc.txt","limit":1})"},
        ToolCallRequest{.id = "s",
                        .name = "bash",
                        .arguments = R"({"command":"echo lane"})"},
        ToolCallRequest{
            .id = "w",
            .name = "edit",
            .arguments =
                R"({"path":"doc.txt","edits":[{"old_text":"original","new_text":"done"}]})"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 3);
    CHECK(outcomes[0].tool_call_id == "r");
    CHECK(outcomes[0].success == true);
    CHECK(outcomes[1].tool_call_id == "s");
    CHECK(outcomes[1].success == true);
    CHECK(outcomes[2].tool_call_id == "w");
    CHECK(outcomes[2].success == true);
  }
}

TEST_CASE(
    "ToolPipeline scheduling: read-only groups are dispatched concurrently on "
    "the reactor") {
  pike::EventLoop loop;
  auto pool_res = pike::OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "large.txt"),
            std::string(128 * 1024, 'L'));
  WriteFile(JoinPath(workspace.Path(), "small.txt"), "s\n");

  std::vector<std::pair<std::string, ToolPipeline::ExecutionPhase>> events;
  ToolPipeline pipeline{loop,
                        {.workspace_root = workspace.Path(),
                         .observer =
                             [&events](const ToolCallRequest& call,
                                       ToolPipeline::ExecutionPhase phase) {
                               events.emplace_back(call.id, phase);
                             },
                         .offload_pool = pool_res->get()}};

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{
          .id = "big", .name = "read", .arguments = R"({"path":"large.txt"})"},
      ToolCallRequest{.id = "small",
                      .name = "read",
                      .arguments = R"({"path":"small.txt"})"},
  };
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 2);
  CHECK(outcomes[0].success == true);
  CHECK(outcomes[0].content.starts_with(
      "File: large.txt (lines 1-1 of 1)\n1\xE2\x86\x92" +
      std::string(2000, 'L')));
  CHECK(outcomes[0].content.find("line truncated at 2000 chars") !=
        std::string::npos);
  CHECK(outcomes[1].success == true);
  CHECK(outcomes[1].content ==
        "File: small.txt (lines 1-1 of 1)\n1\xE2\x86\x92"
        "s\n");

  using Phase = ToolPipeline::ExecutionPhase;
  REQUIRE(events.size() == 4);
  // Both read-only calls start concurrently before either completion lands on
  // the reactor.
  CHECK(events[0] == std::pair<std::string, Phase>{"big", Phase::kStarted});
  CHECK(events[1] == std::pair<std::string, Phase>{"small", Phase::kStarted});
}

TEST_CASE(
    "ToolPipeline configuration: a missing workspace root fails every call "
    "deterministically") {
  pike::EventLoop loop;
  ToolPipeline pipeline = MakePipeline(loop, "/nonexistent/pike-workspace-zzz");
  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = "c", .name = "read", .arguments = R"({"path":"x"})"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success == false);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE(
    "ToolPipeline bash: RollingSpillSink spills to artifacts log without "
    "OutputSpillover duplication") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir artifacts;

  ToolPipeline::Config cfg{};
  cfg.workspace_root = workspace.Path();
  cfg.artifacts_dir = artifacts.Path();
  // Set spillover_threshold_bytes deliberately small to prove bash does NOT
  // invoke OutputSpillover::MaybeSpillToolOutput when within BashBudget.
  cfg.spillover_threshold_bytes = 256U;
  cfg.bash_max_output_chars = 16U * 1024U;
  cfg.bash_max_output_est_tokens = 4U * 1024U;
  cfg.bash_session_env.session_id = "sess-spill";

  ToolPipeline pipeline{loop, std::move(cfg)};

  // 1 KiB fits within BashBudget (16 KiB) despite exceeding
  // spillover_threshold_bytes (256B): no OutputSpillover file should be
  // created.
  const ToolOutcome inline_outcome =
      RunOne(loop, pipeline, "call_inline_ok", "bash",
             R"({"command":"python3 -c 'print(\"x\" * 500)'"})");
  REQUIRE(inline_outcome.success);
  CHECK_FALSE(inline_outcome.spilled_output_path.has_value());
  CHECK(inline_outcome.content.find("bytes / ") == std::string::npos);

  // >16 KiB bash output overflows BashBudget and streams directly to
  // <artifacts_dir>/<session_id>/<call_id>.log via RollingSpillSink.
  const std::vector<ToolCallRequest> spill_calls{ToolCallRequest{
      .id = "call_big_out",
      .name = "bash",
      .arguments =
          R"({"command":"python3 -c 'for i in range(600): print(f\"LINE_{i:04d}_\" + \"x\" * 40)'"})",
  }};
  const auto spill_outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, spill_calls);
  REQUIRE(spill_outcomes.size() == 1);
  CHECK(spill_outcomes[0].success);
  REQUIRE(spill_outcomes[0].spilled_output_path.has_value());
  CHECK(*spill_outcomes[0].spilled_output_path ==
        JoinPath(JoinPath(artifacts.Path(), "sess-spill"), "call_big_out.log"));
  CHECK(spill_outcomes[0].raw_byte_size > 16U * 1024U);
  CHECK(spill_outcomes[0].content.find("read(path=\"" +
                                       *spill_outcomes[0].spilled_output_path +
                                       "\", offset=") != std::string::npos);
  CHECK(spill_outcomes[0].content.find("LINE_0000_") != std::string::npos);
  CHECK(spill_outcomes[0].content.find("LINE_0599_") != std::string::npos);
  const auto disk_log =
      pike::ReadFileToString(*spill_outcomes[0].spilled_output_path);
  REQUIRE(disk_log.has_value());
  CHECK(disk_log->size() == spill_outcomes[0].raw_byte_size);
  CHECK(disk_log->find("LINE_0300_") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline registers dynamic tools and advertises them to the model") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
  const std::size_t base_tools = pipeline.ToolSchemas().size();

  int calls = 0;
  std::string seen_arguments;
  const pike::Status registered = pipeline.RegisterTool({
      .schema =
          {.name = "mcp__fake__echo",
           .description = "Echo text through an MCP server.",
           .parameters_json =
               R"({"type":"object","properties":{"text":{"type":"string"}},"required":["text"]})"},
      .start = [&calls, &seen_arguments](
                   const ToolCallRequest& request,
                   pike::tools::DynamicTool::CompletionCallback done)
          -> pike::AsyncOp {
        ++calls;
        seen_arguments = request.arguments;
        done(pike::tools::DynamicToolResult{.content =
                                                "echoed " + request.arguments});
        return {};
      },
  });
  REQUIRE(registered.has_value());
  CHECK(pipeline.HasTool("mcp__fake__echo"));
  CHECK(!pipeline.HasTool("mcp__fake__missing"));

  const std::vector<pike::ai::ToolSchema> schemas = pipeline.ToolSchemas();
  REQUIRE(schemas.size() == base_tools + 1);
  CHECK(schemas.back().name == "mcp__fake__echo");
  CHECK(schemas.back().description == "Echo text through an MCP server.");
  CHECK(schemas.back().parameters_json.find("\"text\"") != std::string::npos);

  const std::vector<ToolCallRequest> calls_batch{
      ToolCallRequest{.id = "call_echo",
                      .name = "mcp__fake__echo",
                      .arguments = R"({"text":"hi"})"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls_batch);
  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success);
  CHECK(outcomes[0].tool_call_id == "call_echo");
  CHECK(outcomes[0].content == R"(echoed {"text":"hi"})");
  CHECK(calls == 1);
  CHECK(seen_arguments == R"({"text":"hi"})");
}

TEST_CASE("ToolPipeline rejects invalid dynamic tool registrations") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  auto start =
      [](const ToolCallRequest&,
         pike::tools::DynamicTool::CompletionCallback done) -> pike::AsyncOp {
    done(pike::tools::DynamicToolResult{.content = "ok"});
    return {};
  };

  // Shadowing a built-in is a conflict, not an override.
  auto builtin =
      pipeline.RegisterTool({.schema = {.name = "read"}, .start = start});
  REQUIRE(!builtin.has_value());
  CHECK(builtin.error().code == pike::ErrorCode::kAlreadyExists);

  auto empty_name =
      pipeline.RegisterTool({.schema = {.name = ""}, .start = start});
  REQUIRE(!empty_name.has_value());
  CHECK(empty_name.error().code == pike::ErrorCode::kInvalidArgument);

  auto no_handler =
      pipeline.RegisterTool({.schema = {.name = "mcp__fake__x"}, .start = {}});
  REQUIRE(!no_handler.has_value());
  CHECK(no_handler.error().code == pike::ErrorCode::kInvalidArgument);

  auto bad_schema = pipeline.RegisterTool(
      {.schema = {.name = "mcp__fake__x", .parameters_json = "{oops"},
       .start = start});
  REQUIRE(!bad_schema.has_value());
  CHECK(bad_schema.error().code == pike::ErrorCode::kInvalidArgument);

  auto array_schema = pipeline.RegisterTool(
      {.schema = {.name = "mcp__fake__x", .parameters_json = "[1]"},
       .start = start});
  REQUIRE(!array_schema.has_value());
  CHECK(array_schema.error().code == pike::ErrorCode::kInvalidArgument);

  REQUIRE(
      pipeline
          .RegisterTool({.schema = {.name = "mcp__fake__x"}, .start = start})
          .has_value());
  auto duplicate = pipeline.RegisterTool(
      {.schema = {.name = "mcp__fake__x"}, .start = start});
  REQUIRE(!duplicate.has_value());
  CHECK(duplicate.error().code == pike::ErrorCode::kAlreadyExists);

  // An empty parameters_json gets the permissive object default.
  const std::vector<pike::ai::ToolSchema> schemas = pipeline.ToolSchemas();
  CHECK(schemas.back().parameters_json == R"({"type":"object"})");
}

TEST_CASE("ToolPipeline serializes dynamic tool execution in request order") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  std::vector<std::string> order;
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__fake__first"},
               .start = [&order](const ToolCallRequest&,
                                 pike::tools::DynamicTool::CompletionCallback
                                     done) -> pike::AsyncOp {
                 order.push_back("first");
                 done(pike::tools::DynamicToolResult{.content = "first done"});
                 return {};
               }})
          .has_value());
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__fake__second"},
               .start = [&order](const ToolCallRequest&,
                                 pike::tools::DynamicTool::CompletionCallback
                                     done) -> pike::AsyncOp {
                 order.push_back("second");
                 done(pike::tools::DynamicToolResult{.content = "second done"});
                 return {};
               }})
          .has_value());

  const std::vector<ToolCallRequest> calls_batch{
      ToolCallRequest{.id = "1", .name = "mcp__fake__first", .arguments = "{}"},
      ToolCallRequest{
          .id = "2",
          .name = "write",
          .arguments = R"({"path":"order.txt","content":"written"})"},
      ToolCallRequest{
          .id = "3", .name = "mcp__fake__second", .arguments = "{}"},
  };
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls_batch);
  REQUIRE(outcomes.size() == 3);
  CHECK(outcomes[0].tool_call_id == "1");
  CHECK(outcomes[0].content == "first done");
  CHECK(outcomes[1].tool_call_id == "2");
  CHECK(outcomes[1].success);
  CHECK(outcomes[2].tool_call_id == "3");
  CHECK(outcomes[2].content == "second done");
  CHECK(order == std::vector<std::string>{"first", "second"});
}

TEST_CASE(
    "ToolPipeline normalizes dynamic tool failures without aborting the "
    "batch") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__fake__timeout"},
               .start = [](const ToolCallRequest&,
                           pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 done(pike::Fail(pike::ErrorCode::kTimeout,
                                 "tools/call timed out after 25ms"));
                 return {};
               }})
          .has_value());
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__fake__ok"},
               .start = [](const ToolCallRequest&,
                           pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 done(pike::tools::DynamicToolResult{.content = "survived"});
                 return {};
               }})
          .has_value());

  const std::vector<ToolCallRequest> calls_batch{
      ToolCallRequest{
          .id = "1", .name = "mcp__fake__timeout", .arguments = "{}"},
      ToolCallRequest{.id = "2", .name = "mcp__fake__ok", .arguments = "{}"},
  };
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls_batch);
  REQUIRE(outcomes.size() == 2);
  CHECK(!outcomes[0].success);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kTimeout);
  CHECK(outcomes[0].error.message == "tools/call timed out after 25ms");
  CHECK(outcomes[1].success);
  CHECK(outcomes[1].content == "survived");
}

TEST_CASE("ToolPipeline validates dynamic tool arguments as JSON objects") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  int calls = 0;
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__fake__echo"},
               .start = [&calls](const ToolCallRequest& request,
                                 pike::tools::DynamicTool::CompletionCallback
                                     done) -> pike::AsyncOp {
                 ++calls;
                 done(pike::tools::DynamicToolResult{
                     .content = request.arguments.empty() ? std::string{"empty"}
                                                          : std::string{"args"},
                 });
                 return {};
               }})
          .has_value());

  const std::vector<ToolCallRequest> malformed_batch{ToolCallRequest{
      .id = "1", .name = "mcp__fake__echo", .arguments = "{oops"}};
  const std::vector<ToolOutcome> malformed =
      pike::test::ExecuteBatchSync(loop, pipeline, malformed_batch);
  REQUIRE(malformed.size() == 1);
  CHECK(!malformed[0].success);
  CHECK(malformed[0].error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(calls == 0);

  const std::vector<ToolCallRequest> non_object_batch{ToolCallRequest{
      .id = "2", .name = "mcp__fake__echo", .arguments = "[1]"}};
  const std::vector<ToolOutcome> non_object =
      pike::test::ExecuteBatchSync(loop, pipeline, non_object_batch);
  REQUIRE(non_object.size() == 1);
  CHECK(!non_object[0].success);
  CHECK(non_object[0].error.code == pike::ErrorCode::kToolValidationFailed);
  CHECK(calls == 0);

  const std::vector<ToolCallRequest> empty_batch{
      ToolCallRequest{.id = "3", .name = "mcp__fake__echo", .arguments = ""}};
  const std::vector<ToolOutcome> empty =
      pike::test::ExecuteBatchSync(loop, pipeline, empty_batch);
  REQUIRE(empty.size() == 1);
  CHECK(empty[0].success);
  CHECK(empty[0].content == "empty");
  CHECK(calls == 1);
}

TEST_CASE("ToolPipeline stops dispatching an unregistered dynamic tool") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__fake__gone"},
               .start = [](const ToolCallRequest&,
                           pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 done(pike::tools::DynamicToolResult{.content = "still here"});
                 return {};
               }})
          .has_value());
  CHECK(pipeline.UnregisterTool("mcp__fake__gone"));
  CHECK(!pipeline.UnregisterTool("mcp__fake__gone"));
  CHECK(!pipeline.HasTool("mcp__fake__gone"));

  const std::vector<ToolCallRequest> gone_batch{
      ToolCallRequest{.id = "1", .name = "mcp__fake__gone", .arguments = "{}"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, gone_batch);
  REQUIRE(outcomes.size() == 1);
  CHECK(!outcomes[0].success);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kToolValidationFailed);
}

TEST_CASE(
    "ToolPipeline read: vision-gated PNG/JPEG/GIF/WebP images return "
    "ImageBlock and body-free structured_json while BMP is BinaryFile") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
  const pike::tools::ToolBatchContext vision_ctx{.supports_image_input = true};

  // Minimal structurally valid 4x2 PNG (signature + IHDR + IDAT + IEND).
  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x04\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  WriteFile(JoinPath(workspace.Path(), "sample.png"), png_bytes);

  // Truncated PNG (missing IEND trailer).
  const std::string truncated_png{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x04\x00\x00\x00\x02\x08\x02\x00\x00\x00",
      29};
  WriteFile(JoinPath(workspace.Path(), "truncated.png"), truncated_png);

  // Minimal structurally valid GIF89a 3x5 header + 0x3B trailer.
  const std::string gif_bytes{"GIF89a\x03\x00\x05\x00\x00\x00\x00\x3B", 14};
  WriteFile(JoinPath(workspace.Path(), "anim.gif"), gif_bytes);

  // Minimal BMP (BITMAPINFOHEADER, 2x3, 24bpp) — must be rejected as binary.
  std::string bmp_bytes(58, '\0');
  bmp_bytes[0] = 'B';
  bmp_bytes[1] = 'M';
  bmp_bytes[2] = 58;   // file_size
  bmp_bytes[10] = 54;  // pixel_off
  bmp_bytes[14] = 40;  // dib_size (BITMAPINFOHEADER)
  bmp_bytes[18] = 2;   // width
  bmp_bytes[22] = 3;   // height
  bmp_bytes[26] = 1;   // planes
  bmp_bytes[28] = 24;  // bpp
  WriteFile(JoinPath(workspace.Path(), "icon.bmp"), bmp_bytes);

  // Minimal valid JPEG (SOI + SOF0 6x4 + SOS + scan byte + EOI).
  const std::string jpeg_bytes{
      "\xFF\xD8\xFF\xC0\x00\x0B\x08\x00\x04\x00\x06\x01\x01\x11\x00"
      "\xFF\xDA\x00\x08\x01\x01\x00\x00\x3F\x00\x00\xFF\xD9",
      28};
  WriteFile(JoinPath(workspace.Path(), "photo.jpg"), jpeg_bytes);

  // Minimal valid WebP (VP8X 8x5 + VP8L bitstream chunk, RIFF size = 36).
  std::string webp_bytes(44, '\0');
  webp_bytes.replace(0, 4, "RIFF");
  webp_bytes[4] = 36;
  webp_bytes.replace(8, 4, "WEBP");
  webp_bytes.replace(12, 4, "VP8X");
  webp_bytes[16] = 10;
  webp_bytes[24] = 7;  // width - 1 = 7 -> 8
  webp_bytes[27] = 4;  // height - 1 = 4 -> 5
  webp_bytes.replace(30, 4, "VP8L");
  webp_bytes[34] = 5;
  webp_bytes[38] = 0x2F;
  WriteFile(JoinPath(workspace.Path(), "banner.webp"), webp_bytes);

  // Oversized-dimension PNG (8001x2, structurally valid IHDR + IDAT + IEND).
  const std::string wide_png{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x1f\x41\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  WriteFile(JoinPath(workspace.Path(), "wide.png"), wide_png);

  // Default ToolBatchContext has supports_image_input == false (fail-closed).
  const ToolOutcome gated =
      RunOne(loop, pipeline, "r_gated", "read", R"({"path":"sample.png"})");
  CHECK_FALSE(gated.success);
  CHECK(gated.error.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(gated.error.message.find("image/png") != std::string::npos);
  CHECK(gated.error.message.find("4x2") != std::string::npos);
  CHECK(gated.error.message.find("does not support image input") !=
        std::string::npos);

  const ToolOutcome png = RunOne(loop, pipeline, "r_png", "read",
                                 R"({"path":"sample.png"})", vision_ctx);
  REQUIRE(png.success);
  CHECK(png.content.find("image/png") != std::string::npos);
  CHECK(png.content.find("4x2") != std::string::npos);
  REQUIRE(png.content_blocks.size() == 2);
  const auto* png_img =
      std::get_if<pike::ai::ImageBlock>(&png.content_blocks[1]);
  REQUIRE(png_img != nullptr);
  CHECK(png_img->mime_type == "image/png");
  CHECK_FALSE(png_img->data.empty());
  REQUIRE(png.structured_json.has_value());
  glz::generic parsed{};
  REQUIRE(!glz::read_json(parsed, *png.structured_json));
  REQUIRE(parsed.is_object());
  CHECK(parsed["image_meta"]["mime_type"].get_string() == "image/png");
  CHECK(parsed["image_meta"]["width"].as<std::uint32_t>() == 4U);
  CHECK(parsed["image_meta"]["height"].as<std::uint32_t>() == 2U);
  CHECK(parsed["image_meta"]["byte_size"].as<std::uint64_t>() ==
        png_bytes.size());
  CHECK(parsed["file_identity"]["size"].as<std::uint64_t>() ==
        png_bytes.size());
  CHECK(parsed["page_hash"].get_string().size() == 16U);
  CHECK(png.structured_json->find("\"data\"") == std::string::npos);
  CHECK(png.structured_json->find(png_img->data) == std::string::npos);

  const ToolOutcome gif = RunOne(loop, pipeline, "r_gif", "read",
                                 R"({"path":"anim.gif"})", vision_ctx);
  REQUIRE(gif.success);
  CHECK(gif.content.find("image/gif") != std::string::npos);
  CHECK(gif.content.find("3x5") != std::string::npos);

  const ToolOutcome bmp = RunOne(loop, pipeline, "r_bmp", "read",
                                 R"({"path":"icon.bmp"})", vision_ctx);
  CHECK_FALSE(bmp.success);
  CHECK(bmp.error.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(bmp.error.message.find("binary file") != std::string::npos);

  const ToolOutcome jpg = RunOne(loop, pipeline, "r_jpg", "read",
                                 R"({"path":"photo.jpg"})", vision_ctx);
  REQUIRE(jpg.success);
  CHECK(jpg.content.find("image/jpeg") != std::string::npos);
  CHECK(jpg.content.find("6x4") != std::string::npos);

  const ToolOutcome webp = RunOne(loop, pipeline, "r_webp", "read",
                                  R"({"path":"banner.webp"})", vision_ctx);
  REQUIRE(webp.success);
  CHECK(webp.content.find("image/webp") != std::string::npos);
  CHECK(webp.content.find("8x5") != std::string::npos);

  const ToolOutcome malformed =
      RunOne(loop, pipeline, "r_bad", "read", R"({"path":"truncated.png"})",
             vision_ctx);
  CHECK_FALSE(malformed.success);
  CHECK(malformed.error.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(malformed.error.message.find("malformed image") != std::string::npos);

  const ToolOutcome too_wide = RunOne(loop, pipeline, "r_wide", "read",
                                      R"({"path":"wide.png"})", vision_ctx);
  CHECK_FALSE(too_wide.success);
  CHECK(too_wide.error.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(too_wide.error.message.find("8001x2") != std::string::npos);
  CHECK(too_wide.error.message.find("magick") != std::string::npos);
}

TEST_CASE(
    "ToolPipeline read: host opt-in confined_read_root and "
    "read_image_processor work end-to-end") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir outside;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("confined_read_root blocks external paths and escaping symlinks") {
    WriteFile(JoinPath(workspace.Path(), "inside.txt"), "safe\n");
    const std::string ext_file = JoinPath(outside.Path(), "secret.txt");
    WriteFile(ext_file, "outside-secret\n");
    const std::string escape_link = JoinPath(workspace.Path(), "escape.txt");
    REQUIRE(::symlink(ext_file.c_str(), escape_link.c_str()) == 0);

    // Default ToolBatchContext preserves PathPolicy::Unrestricted.
    const ToolOutcome unrestricted = RunOne(loop, pipeline, "r_ext_default",
                                            "read", R"({"path":"escape.txt"})");
    REQUIRE(unrestricted.success);
    CHECK(unrestricted.content.find("outside-secret") != std::string::npos);

    const pike::tools::ToolBatchContext confined_ctx{
        .confined_read_root = workspace.Path(),
    };

    const ToolOutcome ok_inside =
        RunOne(loop, pipeline, "r_in", "read", R"({"path":"inside.txt"})",
               confined_ctx);
    REQUIRE(ok_inside.success);
    CHECK(ok_inside.content.find("safe") != std::string::npos);

    const ToolOutcome blocked_abs =
        RunOne(loop, pipeline, "r_abs", "read",
               std::string{R"({"path":")"} + ext_file + R"("})", confined_ctx);
    CHECK_FALSE(blocked_abs.success);
    CHECK(blocked_abs.error.code == pike::ErrorCode::kPermissionDenied);
    CHECK(blocked_abs.error.message.find("path policy violation") !=
          std::string::npos);

    const ToolOutcome blocked_symlink =
        RunOne(loop, pipeline, "r_sym", "read", R"({"path":"escape.txt"})",
               confined_ctx);
    CHECK_FALSE(blocked_symlink.success);
    CHECK(blocked_symlink.error.code == pike::ErrorCode::kPermissionDenied);
    CHECK(blocked_symlink.error.message.find("path policy violation") !=
          std::string::npos);
  }

  SUBCASE(
      "read_image_processor downscales oversized image end-to-end through "
      "ToolPipeline") {
    // 8001x2 PNG exceeds 8000 px limit without an image processor.
    const std::string wide_png{
        "\x89PNG\r\n\x1a\n"
        "\x00\x00\x00\x0dIHDR"
        "\x00\x00\x1f\x41\x00\x00\x00\x02\x08\x02\x00\x00\x00"
        "\x00\x00\x00\x00"
        "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
        58};
    const std::string resized_png{
        "\x89PNG\r\n\x1a\n"
        "\x00\x00\x00\x0dIHDR"
        "\x00\x00\x00\x20\x00\x00\x00\x10\x08\x02\x00\x00\x00"
        "\x00\x00\x00\x00"
        "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
        58};
    WriteFile(JoinPath(workspace.Path(), "wide.png"), wide_png);

    bool processor_invoked = false;
    auto proc = std::make_shared<const pike::tools::ReadImageProcessor>(
        [&processor_invoked, &resized_png](pike::tools::ReadImagePayload input,
                                           std::uint64_t max_bytes,
                                           std::uint32_t max_dim)
            -> pike::Result<pike::tools::ReadImagePayload> {
          processor_invoked = true;
          CHECK(input.mime_type == "image/png");
          CHECK(input.width == 8001U);
          CHECK(input.height == 2U);
          CHECK(max_bytes == 3U * 1024U * 1024U + 768U * 1024U);
          CHECK(max_dim == 8000U);
          std::vector<std::byte> out_bytes(resized_png.size());
          std::memcpy(out_bytes.data(), resized_png.data(), resized_png.size());
          return pike::tools::ReadImagePayload{
              .mime_type = "image/png",
              .width = 32U,
              .height = 16U,
              .bytes = std::move(out_bytes),
          };
        });
    const pike::tools::ToolBatchContext ctx{
        .supports_image_input = true,
        .read_image_processor = proc,
    };
    const pike::tools::ToolBatchContext ctx_copy = ctx;
    CHECK(ctx == ctx_copy);
    CHECK(ctx != pike::tools::ToolBatchContext{.supports_image_input = true});

    const ToolOutcome out =
        RunOne(loop, pipeline, "r_proc", "read", R"({"path":"wide.png"})", ctx);
    REQUIRE(processor_invoked);
    REQUIRE(out.success);
    CHECK(out.content.find("32x16") != std::string::npos);
    REQUIRE(out.content_blocks.size() == 2U);
    const auto* img_block =
        std::get_if<pike::ai::ImageBlock>(&out.content_blocks[1]);
    REQUIRE(img_block != nullptr);
    CHECK(img_block->mime_type == "image/png");
    REQUIRE(out.structured_json.has_value());
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, *out.structured_json));
    CHECK(parsed["image_meta"]["width"].as<std::uint32_t>() == 32U);
    CHECK(parsed["image_meta"]["height"].as<std::uint32_t>() == 16U);
    CHECK(parsed["page_hash"].get_string().size() == 16U);
  }

  SUBCASE(
      "mid-read cancellation through read_image_processor returns Operation "
      "aborted per ADR-0003") {
    const std::string ok_png{
        "\x89PNG\r\n\x1a\n"
        "\x00\x00\x00\x0dIHDR"
        "\x00\x00\x00\x04\x00\x00\x00\x02\x08\x02\x00\x00\x00"
        "\x00\x00\x00\x00"
        "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
        58};
    WriteFile(JoinPath(workspace.Path(), "cancel_mid.png"), ok_png);

    const pike::tools::ToolBatchContext cancel_ctx{
        .supports_image_input = true,
        .read_image_processor =
            std::make_shared<const pike::tools::ReadImageProcessor>(
                [](pike::tools::ReadImagePayload, std::uint64_t, std::uint32_t)
                    -> pike::Result<pike::tools::ReadImagePayload> {
                  return pike::Fail(pike::ErrorCode::kCancelled,
                                    "Operation aborted");
                }),
    };
    const ToolOutcome cancelled =
        RunOne(loop, pipeline, "r_cancel_mid", "read",
               R"({"path":"cancel_mid.png"})", cancel_ctx);
    CHECK_FALSE(cancelled.success);
    CHECK(cancelled.error.code == pike::ErrorCode::kCancelled);
    CHECK(cancelled.error.message == "Operation aborted");
    CHECK(cancelled.content.empty());
  }
}

TEST_CASE("ToolPipeline bash: injects PIKE_* session env vars") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = "env_check",
      .name = "bash",
      .arguments =
          R"({"command":"printf '%s|%s|%s|%s|%s' \"$PIKE_SESSION_ID\" \"$PIKE_SESSION_LOCATOR\" \"$PIKE_MODEL\" \"$PIKE_REASONING_LEVEL\" \"$PIKE_PROVIDER\""})",
  }};
  const std::vector<ToolOutcome> outcomes = pike::test::ExecuteBatchSync(
      loop, pipeline, calls,
      pike::tools::ToolBatchContext{
          .bash_session_env =
              pike::tools::BashSessionEnv{
                  .session_id = "sess-123",
                  .session_locator = "/tmp/sess-123.jsonl",
                  .model = "claude-sonnet",
                  .reasoning_level = "high",
                  .provider = "anthropic",
              },
      });
  REQUIRE(outcomes.size() == 1);
  REQUIRE(outcomes[0].success);
  CHECK(outcomes[0].content.find(
            "sess-123|/tmp/sess-123.jsonl|claude-sonnet|high|anthropic") !=
        std::string::npos);
}

TEST_CASE(
    "ToolPipeline ToolBatchContext: isolates bash_session_env across batches") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop,
                        {
                            .workspace_root = workspace.Path(),
                            .bash_session_env =
                                pike::tools::BashSessionEnv{
                                    .session_id = "default-sess",
                                    .session_locator = "/tmp/default.jsonl",
                                    .model = "default-model",
                                    .reasoning_level = "low",
                                    .provider = "default-provider",
                                },
                        }};

  const ToolCallRequest env_bash{
      .id = "b_env",
      .name = "bash",
      .arguments =
          R"({"command":"printf '[%s|%s|%s|%s|%s]' \"$PIKE_SESSION_ID\" \"$PIKE_SESSION_LOCATOR\" \"$PIKE_MODEL\" \"$PIKE_REASONING_LEVEL\" \"$PIKE_PROVIDER\""})",
  };

  SUBCASE("consecutive batches do not leak context and default falls back") {
    const std::vector<ToolCallRequest> calls{env_bash};

    const std::vector<ToolOutcome> batch_a = pike::test::ExecuteBatchSync(
        loop, pipeline, calls,
        pike::tools::ToolBatchContext{
            .bash_session_env =
                pike::tools::BashSessionEnv{
                    .session_id = "sess-alpha",
                    .session_locator = "/tmp/alpha.jsonl",
                    .model = "model-a",
                    .reasoning_level = "high",
                    .provider = "prov-a",
                },
        });
    REQUIRE(batch_a.size() == 1);
    REQUIRE(batch_a[0].success);
    CHECK(batch_a[0].content.find(
              "[sess-alpha|/tmp/alpha.jsonl|model-a|high|prov-a]") !=
          std::string::npos);

    const std::vector<ToolOutcome> batch_b = pike::test::ExecuteBatchSync(
        loop, pipeline, calls,
        pike::tools::ToolBatchContext{
            .bash_session_env =
                pike::tools::BashSessionEnv{
                    .session_id = "sess-beta",
                    .session_locator = "/tmp/beta.jsonl",
                    .model = "model-b",
                    .reasoning_level = "medium",
                    .provider = "prov-b",
                },
        });
    REQUIRE(batch_b.size() == 1);
    REQUIRE(batch_b[0].success);
    CHECK(batch_b[0].content.find(
              "[sess-beta|/tmp/beta.jsonl|model-b|medium|prov-b]") !=
          std::string::npos);

    // Default overload (ToolBatchContext{}) falls back to
    // Config::bash_session_env without any leaked state from batch_a/batch_b.
    const std::vector<ToolOutcome> batch_default =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(batch_default.size() == 1);
    REQUIRE(batch_default[0].success);
    CHECK(batch_default[0].content.find(
              "[default-sess|/tmp/default.jsonl|default-model|low|"
              "default-provider]") != std::string::npos);

    // Explicit empty BashSessionEnv overrides Config::bash_session_env cleanly.
    const std::vector<ToolCallRequest> bash_only{env_bash};
    const std::vector<ToolOutcome> batch_cleared = pike::test::ExecuteBatchSync(
        loop, pipeline, bash_only,
        pike::tools::ToolBatchContext{
            .bash_session_env = pike::tools::BashSessionEnv{},
        });
    REQUIRE(batch_cleared.size() == 1);
    REQUIRE(batch_cleared[0].success);
    CHECK(batch_cleared[0].content.find("[||||]") != std::string::npos);
  }

  SUBCASE("overlapping concurrent batches retain independent bash contexts") {
    const std::vector<ToolCallRequest> slow_call{ToolCallRequest{
        .id = "b_slow",
        .name = "bash",
        .arguments =
            R"({"command":"sleep 0.03; printf '[%s|%s]' \"$PIKE_SESSION_ID\" \"$PIKE_MODEL\""})",
    }};
    const std::vector<ToolCallRequest> fast_call{ToolCallRequest{
        .id = "b_fast",
        .name = "bash",
        .arguments =
            R"({"command":"printf '[%s|%s]' \"$PIKE_SESSION_ID\" \"$PIKE_MODEL\""})",
    }};

    std::optional<std::vector<ToolOutcome>> out1;
    std::optional<std::vector<ToolOutcome>> out2;
    const pike::OpId op1 = pipeline.StartBatch(
        slow_call,
        pike::tools::ToolBatchContext{
            .bash_session_env =
                pike::tools::BashSessionEnv{
                    .session_id = "overlap-1",
                    .model = "model-1",
                },
        },
        [&out1](std::vector<ToolOutcome> res) { out1 = std::move(res); });
    const pike::OpId op2 = pipeline.StartBatch(
        fast_call,
        pike::tools::ToolBatchContext{
            .bash_session_env =
                pike::tools::BashSessionEnv{
                    .session_id = "overlap-2",
                    .model = "model-2",
                },
        },
        [&out2](std::vector<ToolOutcome> res) { out2 = std::move(res); });

    const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{10};
    if (!out2.has_value()) {
      (void)loop.RunUntil(op2, deadline);
    }
    if (!out1.has_value()) {
      (void)loop.RunUntil(op1, deadline);
    }

    REQUIRE(out1.has_value());
    REQUIRE(out1->size() == 1);
    REQUIRE((*out1)[0].success);
    CHECK((*out1)[0].content.find("[overlap-1|model-1]") != std::string::npos);

    REQUIRE(out2.has_value());
    REQUIRE(out2->size() == 1);
    REQUIRE((*out2)[0].success);
    CHECK((*out2)[0].content.find("[overlap-2|model-2]") != std::string::npos);
  }
}

TEST_CASE("ToolPipeline built-in search tools: grep, find, and ls") {
  pike::EventLoop loop;
  TempDir workspace;
  REQUIRE(::mkdir(JoinPath(workspace.Path(), "src").c_str(), 0755) == 0);
  WriteFile(JoinPath(workspace.Path(), "src/alpha.cpp"),
            "int alpha = 1;\nint needle_value = 42;\nint omega = 9;\n");
  WriteFile(JoinPath(workspace.Path(), "src/beta.txt"),
            "hello world\nNEEDLE_VALUE here\n");
  WriteFile(JoinPath(workspace.Path(), ".hidden"), "secret\n");

  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const ToolOutcome ls_out =
      RunOne(loop, pipeline, "c_ls", "ls", R"({"path":"."})");
  REQUIRE(ls_out.success);
  CHECK(ls_out.content.find(".hidden") != std::string::npos);
  CHECK(ls_out.content.find("src/") != std::string::npos);

  const ToolOutcome find_out =
      RunOne(loop, pipeline, "c_find", "find", R"({"pattern":"*.cpp"})");
  REQUIRE(find_out.success);
  CHECK(find_out.content.find("src/alpha.cpp") != std::string::npos);
  CHECK(find_out.content.find("beta.txt") == std::string::npos);

  const ToolOutcome grep_out =
      RunOne(loop, pipeline, "c_grep", "grep",
             R"({"pattern":"needle_value","ignore_case":true,"context":1})");
  REQUIRE(grep_out.success);
  CHECK(grep_out.content.find("alpha.cpp:2:") != std::string::npos);
  CHECK(grep_out.content.find("beta.txt:2:") != std::string::npos);
  CHECK(grep_out.content.find("int alpha = 1;") != std::string::npos);
}

TEST_CASE("ToolPipeline selection and tool_search BM25 promotion") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  // Register a deferred dynamic tool.
  REQUIRE(
      pipeline
          .RegisterTool(pike::tools::DynamicTool{
              .schema = {.name = "mcp__billing__create_invoice",
                         .description = "Create a customer invoice for billing",
                         .parameters_json = R"({"type":"object"})"},
              .exposure = pike::tools::ToolExposure::kDeferred,
              .start = [](const ToolCallRequest&,
                          pike::tools::DynamicTool::CompletionCallback done)
                  -> pike::AsyncOp {
                done(pike::tools::DynamicToolResult{.content = "inv_001"});
                return {};
              },
          })
          .has_value());

  // Deferred tool is not initially declared in ToolSchemas().
  auto has_schema = [&](std::string_view name) {
    for (const auto& s : pipeline.ToolSchemas()) {
      if (s.name == name) return true;
    }
    return false;
  };
  CHECK_FALSE(has_schema("mcp__billing__create_invoice"));

  // Apply --tools modifier (+grep,+tool_search,-write).
  pike::tools::ToolSelectionOptions sel;
  sel.cli_tools = std::vector<std::string>{"+grep", "+tool_search", "-write"};
  pipeline.ConfigureToolSelection(sel);
  CHECK(has_schema("read"));
  CHECK(has_schema("grep"));
  CHECK(has_schema("tool_search"));
  CHECK_FALSE(has_schema("write"));

  // tool_search finds and activates mcp__billing__create_invoice, notifying the
  // observer.
  std::vector<std::string> observed_added;
  pipeline.SetToolsActivatedObserver(
      [&observed_added](std::vector<pike::ai::ToolSchema> added) {
        for (const auto& s : added) observed_added.push_back(s.name);
      });
  const ToolOutcome search_out = RunOne(loop, pipeline, "ts1", "tool_search",
                                        R"({"query":"customer invoice"})");
  REQUIRE(search_out.success);
  CHECK(search_out.content.find("mcp__billing__create_invoice") !=
        std::string::npos);
  CHECK(has_schema("mcp__billing__create_invoice"));
  REQUIRE(observed_added.size() == 1);
  CHECK(observed_added[0] == "mcp__billing__create_invoice");

  // `--tools` +/- deltas apply to dynamic MCP tools registered later.
  pike::tools::ToolSelectionOptions late_sel;
  late_sel.cli_tools =
      std::vector<std::string>{"-mcp__late__direct", "+mcp__late__deferred"};
  pipeline.ConfigureToolSelection(late_sel);
  auto noop_start =
      [](const ToolCallRequest&,
         pike::tools::DynamicTool::CompletionCallback done) -> pike::AsyncOp {
    done(pike::tools::DynamicToolResult{.content = "ok"});
    return {};
  };
  REQUIRE(pipeline
              .RegisterTool(pike::tools::DynamicTool{
                  .schema = {.name = "mcp__late__direct",
                             .description = "Direct tool excluded by -name",
                             .parameters_json = R"({"type":"object"})"},
                  .exposure = pike::tools::ToolExposure::kDirect,
                  .start = noop_start,
              })
              .has_value());
  REQUIRE(pipeline
              .RegisterTool(pike::tools::DynamicTool{
                  .schema = {.name = "mcp__late__deferred",
                             .description = "Deferred tool enabled by +name",
                             .parameters_json = R"({"type":"object"})"},
                  .exposure = pike::tools::ToolExposure::kDeferred,
                  .start = noop_start,
              })
              .has_value());
  CHECK_FALSE(has_schema("mcp__late__direct"));
  CHECK(has_schema("mcp__late__deferred"));

  // --no-tools yields empty declared tool set.
  pike::tools::ToolSelectionOptions no_tools_sel;
  no_tools_sel.no_tools = true;
  pipeline.ConfigureToolSelection(no_tools_sel);
  CHECK(pipeline.ToolSchemas().empty());
}

TEST_CASE(
    "ToolPipeline bash output governance: spill-to-disk, 1/8+7/8 head/tail, "
    "line cap, sanitized streaming, binary suppression, compaction, and "
    "confined read handoff") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("small output stays in memory with no spill file") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "small", "bash", R"({"command":"echo ok"})");
    REQUIRE(outcome.success);
    CHECK(outcome.content == "ok\n");
    CHECK_FALSE(outcome.spilled_output_path.has_value());
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(R"("execution_stop":"exited")") !=
          std::string::npos);
    CHECK(outcome.structured_json->find(R"("truncated":false)") !=
          std::string::npos);
    CHECK(outcome.structured_json->find(R"("output")") == std::string::npos);
    CHECK(outcome.structured_json->find("spill_path") == std::string::npos);
  }

  SUBCASE(
      "oversized output by chars spills to a readable pipeline temp file with "
      "1/8 head and 7/8 tail") {
    ToolPipeline pipeline{loop,
                          {.workspace_root = workspace.Path(),
                           .bash_max_output_chars = 512U,
                           .bash_max_output_est_tokens = 128U}};
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "big_bytes", "bash",
        R"({"command":"i=1; while [ $i -le 120 ]; do echo \"item-$i-abcdef\"; i=$((i+1)); done"})");
    REQUIRE(outcome.success);
    CHECK(outcome.content.find("item-1-abcdef\n") != std::string::npos);
    CHECK(outcome.content.find("lines omitted") != std::string::npos);
    CHECK(outcome.content.find("item-120-abcdef\n") != std::string::npos);
    CHECK(outcome.content.find("item-60-abcdef\n") == std::string::npos);

    REQUIRE(outcome.spilled_output_path.has_value());
    const std::string spill_path = *outcome.spilled_output_path;
    CHECK(spill_path.ends_with("/big_bytes.log"));
    CHECK(outcome.content.find("read(path=\"" + spill_path + "\", offset=") !=
          std::string::npos);

    // The model can inspect the spilled file using the `read` tool.
    const ToolOutcome read_back =
        RunOne(loop, pipeline, "read_spill", "read",
               R"({"path":")" + spill_path + R"(","offset":60,"limit":1})");
    REQUIRE(read_back.success);
    CHECK(read_back.content.find("60\xE2\x86\x92"
                                 "item-60-abcdef\n") != std::string::npos);
  }

  SUBCASE("oversized output by lines spills with 1/8 head and 7/8 tail") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "big_lines", "bash",
        R"({"command":"i=1; while [ $i -le 2200 ]; do echo \"L$i\"; i=$((i+1)); done"})");
    REQUIRE(outcome.success);
    CHECK(outcome.content.find("L1\n") != std::string::npos);
    CHECK(outcome.content.find("L250\n") != std::string::npos);
    CHECK(outcome.content.find("200 lines omitted (lines 251-450 of 2200)") !=
          std::string::npos);
    CHECK(outcome.content.find("L451\n") != std::string::npos);
    CHECK(outcome.content.find("L2200\n") != std::string::npos);

    REQUIRE(outcome.spilled_output_path.has_value());
    const std::string spill_path = *outcome.spilled_output_path;
    CHECK(outcome.content.find("read(path=\"" + spill_path +
                               "\", offset=251, limit=200)") !=
          std::string::npos);

    const ToolOutcome read_mid =
        RunOne(loop, pipeline, "read_mid", "read",
               R"({"path":")" + spill_path + R"(","offset":300,"limit":1})");
    REQUIRE(read_mid.success);
    CHECK(read_mid.content.find("300\xE2\x86\x92"
                                "L300\n") != std::string::npos);
  }

  SUBCASE(
      "caps lines beyond 2000 codepoints and sanitizes invalid UTF-8 bytes") {
    ToolPipeline pipeline = MakePipeline(loop, workspace.Path());
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "long_utf8", "bash",
        R"({"command":"python3 -c 'import sys; sys.stdout.buffer.write(b\"head\\xff\" + b\"a\" * 2100 + b\"\\nend\\n\")'"})");
    REQUIRE(outcome.success);
    CHECK(outcome.content.find("head\xEF\xBF\xBD") != std::string::npos);
    CHECK(outcome.content.find("... [line truncated]\nend\n") !=
          std::string::npos);
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(R"("lossy":true)") !=
          std::string::npos);
  }

  SUBCASE("live output_observer receives sanitized UTF-8 without raw ANSI") {
    std::string observed;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .output_observer =
             [&observed](const pike::tools::ToolOutputChunk& chunk) {
               observed += chunk.text;
             }}};
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "ansi_live", "bash",
        R"({"command":"printf '\\033[31m10%%\\r\\033[32m100%%\\033[0m\\n'"})");
    REQUIRE(outcome.success);
    CHECK(outcome.content == "100%\n");
    CHECK(observed == "100%\n");
    CHECK(observed.find('\x1B') == std::string::npos);
  }

  SUBCASE(
      "binary output with NUL bytes is suppressed, preserves exit status, and "
      "halts output_observer") {
    std::string observed;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .output_observer =
             [&observed](const pike::tools::ToolOutputChunk& chunk) {
               observed += chunk.text;
             }}};
    const ToolOutcome outcome =
        RunOne(loop, pipeline, "bin", "bash",
               R"({"command":"printf 'abc\\000def\\000ghi'; exit 2"})");
    CHECK_FALSE(outcome.success);
    CHECK(outcome.content.find("[binary output suppressed: 11B]") !=
          std::string::npos);
    CHECK(outcome.content.find("Command exited with code 2") !=
          std::string::npos);
    CHECK(outcome.content.find("abc") == std::string::npos);
    CHECK_FALSE(outcome.spilled_output_path.has_value());
    CHECK(observed.find('\0') == std::string::npos);
    CHECK(observed.empty());
  }

  SUBCASE(
      "verbose output crossing compaction watermark never kills child and "
      "records spill_elided_bytes") {
    TempDir artifacts;
    ToolPipeline pipeline{loop,
                          {.workspace_root = workspace.Path(),
                           .bash_max_output_lines = 10U,
                           .bash_max_output_chars = 512U,
                           .bash_max_output_est_tokens = 128U,
                           .bash_spill_compact_watermark_bytes = 8192U,
                           .bash_spill_head_bytes = 1024U,
                           .bash_spill_tail_bytes = 2048U,
                           .artifacts_dir = artifacts.Path(),
                           .bash_session_env = {.session_id = "sess-compact"}}};
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "verbose_build", "bash",
        R"({"command":"python3 -c 'for i in range(1, 501): print(f\"BUILD-{i:04d}-\" + \"x\" * 40)'"})");
    REQUIRE(outcome.success);
    REQUIRE(outcome.spilled_output_path.has_value());
    REQUIRE(outcome.structured_json.has_value());
    glz::generic_u64 det{};
    REQUIRE(!glz::read_json(det, *outcome.structured_json));
    CHECK(det["spill_elided_bytes"].as<std::uint64_t>() > 0U);
    CHECK(det["exit_code"].as<std::int64_t>() == 0);

    const auto disk = pike::ReadFileToString(*outcome.spilled_output_path);
    REQUIRE(disk.has_value());
    CHECK(disk->size() < 8192U);
    CHECK(disk->find("BUILD-0001-") == 0U);
    CHECK(disk->find("[Output file truncated:") != std::string::npos);
    CHECK(disk->find("BUILD-0500-") != std::string::npos);
  }

  SUBCASE(
      "read under confined_read_root authorizes active session spill subdir "
      "while rejecting sibling sessions and symlink escapes") {
    TempDir artifacts;
    const std::string other_sess_dir = JoinPath(artifacts.Path(), "sess-other");
    REQUIRE(::mkdir(other_sess_dir.c_str(), 0755) == 0);
    const std::string sibling_secret = JoinPath(other_sess_dir, "secret.log");
    WriteFile(sibling_secret, "other-session-secret\n");

    ToolPipeline pipeline{loop,
                          {.workspace_root = workspace.Path(),
                           .bash_max_output_lines = 8U,
                           .artifacts_dir = artifacts.Path(),
                           .bash_session_env = {.session_id = "sess-active"}}};

    const pike::tools::ToolBatchContext confined_ctx{
        .confined_read_root = workspace.Path(),
    };
    const ToolOutcome spilled = RunOne(
        loop, pipeline, "c_spill", "bash",
        R"({"command":"i=1; while [ $i -le 30 ]; do echo \"row-$i\"; i=$((i+1)); done"})",
        confined_ctx);
    REQUIRE(spilled.success);
    REQUIRE(spilled.spilled_output_path.has_value());
    const std::string spill_path = *spilled.spilled_output_path;

    // Reading the active session's spill file succeeds under confinement.
    const ToolOutcome read_ok =
        RunOne(loop, pipeline, "r_spill_ok", "read",
               R"({"path":")" + spill_path + R"(","offset":15,"limit":2})",
               confined_ctx);
    REQUIRE(read_ok.success);
    CHECK(read_ok.content.find("15\xE2\x86\x92"
                               "row-15\n") != std::string::npos);

    // Reading a sibling session's spill file is rejected.
    const ToolOutcome read_sibling =
        RunOne(loop, pipeline, "r_sibling", "read",
               R"({"path":")" + sibling_secret + R"("})", confined_ctx);
    CHECK_FALSE(read_sibling.success);
    CHECK(read_sibling.error.code == pike::ErrorCode::kPermissionDenied);

    // Symlink inside active session spill subdir escaping to sibling is
    // rejected.
    const std::string active_dir = JoinPath(artifacts.Path(), "sess-active");
    const std::string escape_link = JoinPath(active_dir, "escape.log");
    REQUIRE(::symlink(sibling_secret.c_str(), escape_link.c_str()) == 0);
    const ToolOutcome read_escape =
        RunOne(loop, pipeline, "r_escape", "read",
               R"({"path":")" + escape_link + R"("})", confined_ctx);
    CHECK_FALSE(read_escape.success);
    CHECK(read_escape.error.code == pike::ErrorCode::kPermissionDenied);
  }

  SUBCASE(
      "merged stdout/stderr preserves causal order across memory, live stream, "
      "and spill file") {
    TempDir artifacts;
    std::string live_stream;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_max_output_lines = 4U,
         .artifacts_dir = artifacts.Path(),
         .bash_session_env = {.session_id = "sess-causal"},
         .output_observer =
             [&live_stream](const pike::tools::ToolOutputChunk& chunk) {
               live_stream += chunk.text;
             }}};
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "causal_spill", "bash",
        R"({"command":"printf '1:out\\n'; printf '2:err\\n' >&2; printf '3:out\\n'; printf '4:err\\n' >&2; printf '5:out\\n'; printf '6:err\\n' >&2"})");
    REQUIRE(outcome.success);
    const std::string expected = "1:out\n2:err\n3:out\n4:err\n5:out\n6:err\n";
    CHECK(live_stream == expected);
    REQUIRE(outcome.spilled_output_path.has_value());
    const auto spilled = pike::ReadFileToString(*outcome.spilled_output_path);
    REQUIRE(spilled.has_value());
    CHECK(*spilled == expected);
  }

  SUBCASE(
      "NUL byte mid-stream after text spill halts observer and unlinks spill "
      "file") {
    TempDir artifacts;
    std::string observed;
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_max_output_lines = 4U,
         .artifacts_dir = artifacts.Path(),
         .bash_session_env = {.session_id = "sess-mid-bin"},
         .output_observer =
             [&observed](const pike::tools::ToolOutputChunk& chunk) {
               observed += chunk.text;
             }}};
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "mid_bin", "bash",
        R"({"command":"python3 -c 'import sys, time; [sys.stdout.write(f\"pre-{i}\\n\") for i in range(1, 20)]; sys.stdout.flush(); time.sleep(0.05); sys.stdout.buffer.write(b\"\\x00after-nul-never-seen\\n\"); sys.stdout.buffer.flush(); sys.exit(4)'"})");
    CHECK_FALSE(outcome.success);
    CHECK(outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody);
    CHECK(outcome.content.find("[binary output suppressed:") !=
          std::string::npos);
    CHECK(outcome.content.ends_with("Command exited with code 4"));
    CHECK_FALSE(outcome.spilled_output_path.has_value());
    CHECK(observed.find("after-nul-never-seen") == std::string::npos);
    CHECK(observed.find('\0') == std::string::npos);

    const std::string expected_spill =
        JoinPath(JoinPath(artifacts.Path(), "sess-mid-bin"), "mid_bin.log");
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(expected_spill, ec));
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(R"("binary":true)") !=
          std::string::npos);
    CHECK(outcome.structured_json->find(R"("exit_code":4)") !=
          std::string::npos);
  }

  SUBCASE(
      "single 100 KB line with no newlines slices codepoint-safely and spills "
      "full line") {
    TempDir artifacts;
    ToolPipeline pipeline{loop,
                          {.workspace_root = workspace.Path(),
                           .artifacts_dir = artifacts.Path(),
                           .bash_session_env = {.session_id = "sess-mega"}}};
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "mega_100k", "bash",
        R"({"command":"python3 -c 'import sys; sys.stdout.write(\"MEGAHEAD-\" + \"abc日\" * 17000 + \"-MEGATAIL\")'"})");
    REQUIRE(outcome.success);
    CHECK(outcome.content.find("MEGAHEAD-") == 0U);
    CHECK(outcome.content.find("chars omitted from line 1") !=
          std::string::npos);
    CHECK(outcome.content.find("-MEGATAIL") != std::string::npos);
    REQUIRE(outcome.spilled_output_path.has_value());
    const auto disk = pike::ReadFileToString(*outcome.spilled_output_path);
    REQUIRE(disk.has_value());
    CHECK(disk->size() > 100'000U);
    CHECK(disk->starts_with("MEGAHEAD-"));
    CHECK(disk->ends_with("-MEGATAIL"));
    REQUIRE(outcome.structured_json.has_value());
    CHECK(outcome.structured_json->find(R"("truncated":true)") !=
          std::string::npos);
    CHECK(outcome.structured_json->find(R"("lossy":false)") !=
          std::string::npos);
  }

  SUBCASE(
      "spill_error degrades gracefully while preserving command success and "
      "inline bounded output") {
    const std::string file_blocker =
        JoinPath(workspace.Path(), "artifacts_not_a_dir");
    WriteFile(file_blocker, "blocker");
    ToolPipeline pipeline{
        loop,
        {.workspace_root = workspace.Path(),
         .bash_max_output_lines = 8U,
         .artifacts_dir = file_blocker,
         .bash_session_env = {.session_id = "sess-spill-err"}}};
    const ToolOutcome outcome = RunOne(
        loop, pipeline, "spill_err_call", "bash",
        R"({"command":"i=1; while [ $i -le 30 ]; do echo \"line-$i\"; i=$((i+1)); done"})");
    REQUIRE(outcome.success);
    CHECK_FALSE(outcome.spilled_output_path.has_value());
    CHECK(outcome.content.find("line-1\n") != std::string::npos);
    CHECK(outcome.content.find("line-30\n") != std::string::npos);
    CHECK(outcome.content.find("[Note: full output could not be saved:") !=
          std::string::npos);
    REQUIRE(outcome.structured_json.has_value());
    glz::generic_u64 det{};
    REQUIRE(!glz::read_json(det, *outcome.structured_json));
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 0);
    CHECK(det["truncated"].get_boolean() == true);
    REQUIRE(det.contains("spill_error"));
    CHECK(!det["spill_error"].get_string().empty());
    CHECK_FALSE(det.contains("output"));
  }
}

TEST_CASE(
    "ToolPipeline edit: multi-edit unified diff shows context and hunks") {
  pike::EventLoop loop;
  TempDir workspace;
  std::string initial;
  for (int i = 1; i <= 20; ++i) {
    initial += "line-" + std::to_string(i) + "\n";
  }
  WriteFile(JoinPath(workspace.Path(), "multi.txt"), initial);
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const ToolOutcome outcome = RunOne(
      loop, pipeline, "multi_diff", "edit",
      R"({"path":"multi.txt","edits":[{"old_text":"line-2\n","new_text":"LINE-2\n"},{"old_text":"line-18\n","new_text":"LINE-18\n"}]})");
  REQUIRE(outcome.success);
  CHECK(outcome.content.starts_with("edited multi.txt (2 edits)\n"));
  CHECK(outcome.content.find("--- a/multi.txt\n+++ b/multi.txt\n") !=
        std::string::npos);
  CHECK(outcome.content.find("@@ -1,5 +1,5 @@\n") != std::string::npos);
  CHECK(outcome.content.find("@@ -15,6 +15,6 @@\n") != std::string::npos);
  CHECK(outcome.content.find(" line-1\n-line-2\n+LINE-2\n line-3\n") !=
        std::string::npos);
  CHECK(outcome.content.find(" line-17\n-line-18\n+LINE-18\n line-19\n") !=
        std::string::npos);
}

TEST_CASE(
    "ToolPipeline read: streams multi-MB text files with offset/limit, "
    "enforces 2000-line and 50,000-char caps, and rejects binary files") {
  pike::EventLoop loop;
  TempDir workspace;

  // Build a >1.6 MiB text file (25,000 lines * ~72 bytes > 1 MiB
  // max_read_bytes)
  std::string big_text;
  big_text.reserve(25000 * 72);
  for (int i = 1; i <= 25000; ++i) {
    big_text += "row_" + std::to_string(i) + "_" + std::string(58, 'x') + "\n";
  }
  REQUIRE(big_text.size() > (std::size_t{3} * 512 * 1024));
  WriteFile(JoinPath(workspace.Path(), "huge.log"), big_text);

  // Build a 2,500-line short file (< 50 KiB total, > 2,000 lines)
  std::string many_lines;
  for (int i = 1; i <= 2500; ++i) {
    many_lines += "L" + std::to_string(i) + "\n";
  }
  WriteFile(JoinPath(workspace.Path(), "many_lines.txt"), many_lines);

  // Build a >1.2 MiB binary file containing NUL bytes
  std::string big_bin(1200 * 1024, '\0');
  big_bin[0] = 'B';
  big_bin[1] = 'I';
  big_bin[2] = 'N';
  WriteFile(JoinPath(workspace.Path(), "blob.bin"), big_bin);

  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  SUBCASE("streams 50 lines from the middle of a >1.6 MiB text file") {
    const ToolOutcome out =
        RunOne(loop, pipeline, "r_mid", "read",
               R"({"path":"huge.log","offset":12000,"limit":50})");
    REQUIRE(out.success);
    CHECK(out.content.starts_with(
        "File: huge.log (lines 12000-12049 of 25000, truncated)\n"
        "12000\xE2\x86\x92"
        "row_12000_"));
    CHECK(out.content.find("12049\xE2\x86\x92"
                           "row_12049_") != std::string::npos);
    CHECK(out.content.find("row_12050_") == std::string::npos);
    CHECK(out.content.find("Continue with offset=12050, limit=50.") !=
          std::string::npos);
  }

  SUBCASE("truncates at 2000 lines with continuation cue") {
    const ToolOutcome first_page = RunOne(loop, pipeline, "r_2000", "read",
                                          R"({"path":"many_lines.txt"})");
    REQUIRE(first_page.success);
    CHECK(first_page.content.starts_with(
        "File: many_lines.txt (lines 1-2000 of 2500, truncated)\n"
        "1\xE2\x86\x92"
        "L1\n"));
    CHECK(first_page.content.find("\n2000\xE2\x86\x92"
                                  "L2000\n") != std::string::npos);
    CHECK(first_page.content.find("L2001\n") == std::string::npos);
    CHECK(first_page.content.find("Continue with offset=2001.") !=
          std::string::npos);

    const ToolOutcome second_page =
        RunOne(loop, pipeline, "r_rest", "read",
               R"({"path":"many_lines.txt","offset":2001})");
    REQUIRE(second_page.success);
    CHECK(second_page.content.starts_with(
        "File: many_lines.txt (lines 2001-2500 of 2500, end of file)\n"
        "2001\xE2\x86\x92"
        "L2001\n"));
    CHECK(
        second_page.content.ends_with("2500\xE2\x86\x92"
                                      "L2500\n"));
    CHECK(second_page.content.find("Continue with") == std::string::npos);
  }

  SUBCASE("truncates at 50,000 chars with BudgetExhausted and next_read") {
    const ToolOutcome char_capped =
        RunOne(loop, pipeline, "r_50k", "read", R"({"path":"huge.log"})");
    REQUIRE(char_capped.success);
    CHECK(char_capped.content.starts_with("File: huge.log (lines 1-"));
    CHECK(char_capped.content.find("Truncated at budget limit.") !=
          std::string::npos);
    CHECK(char_capped.content.find("Continue with offset=") !=
          std::string::npos);
    REQUIRE(char_capped.structured_json.has_value());
    CHECK(char_capped.structured_json->find(
              "\"page_stop\":\"budget_exhausted\"") != std::string::npos);
  }

  SUBCASE("rejects binary file containing NUL bytes") {
    const ToolOutcome bin_out =
        RunOne(loop, pipeline, "r_bin", "read", R"({"path":"blob.bin"})");
    CHECK_FALSE(bin_out.success);
    CHECK(bin_out.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(bin_out.error.message.find("binary file") != std::string::npos);
  }
}

TEST_CASE(
    "ToolPipeline atomic write and edit preserve executable mode and leave no "
    "temp files") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string script_path = JoinPath(workspace.Path(), "run.sh");
  WriteFile(script_path, "#!/bin/sh\necho old\n");
  REQUIRE(::chmod(script_path.c_str(), 0755) == 0);

  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  const ToolOutcome edited = RunOne(
      loop, pipeline, "e_mode", "edit",
      R"({"path":"run.sh","edits":[{"old_text":"echo old","new_text":"echo edited"}]})");
  REQUIRE(edited.success);
  struct stat st{};
  REQUIRE(::stat(script_path.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0755);

  const ToolOutcome written =
      RunOne(loop, pipeline, "w_mode", "write",
             R"({"path":"run.sh","content":"#!/bin/sh\necho rewritten\n"})");
  REQUIRE(written.success);
  REQUIRE(::stat(script_path.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0755);

  const ToolOutcome ls_out =
      RunOne(loop, pipeline, "ls_tmp", "ls", R"({"path":"."})");
  REQUIRE(ls_out.success);
  CHECK(ls_out.content.find(".pike-tmp-") == std::string::npos);
}

TEST_CASE(
    "ToolPipeline OffloadPool: executes builtin file and fallback search tools "
    "off-reactor with cancellation") {
  pike::EventLoop loop;
  auto pool_res = pike::OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  TempDir workspace;

  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(), .offload_pool = pool_res->get()}};

  // 1. Offloaded write -> edit (unified diff) -> write helper
  const std::vector<ToolCallRequest> mut_calls{
      ToolCallRequest{
          .id = "op_w",
          .name = "write",
          .arguments =
              R"json({"path":"src/calc.rs","content":"pub struct Calc {}\nimpl Calc {\n    pub fn add(&self, a: i32, b: i32) -> i32 {\n        a + b\n    }\n}\n"})json",
      },
      ToolCallRequest{
          .id = "op_e",
          .name = "edit",
          .arguments =
              R"json({"path":"src/calc.rs","edits":[{"old_text":"a + b","new_text":"a.saturating_add(b)"}]})json",
      },
      ToolCallRequest{
          .id = "op_w2",
          .name = "write",
          .arguments =
              R"json({"path":"src/helper.py","content":"def greet(\n    name: str,\n) -> str:\n    return name\n"})json",
      },
  };
  const std::vector<ToolOutcome> mut_out =
      pike::test::ExecuteBatchSync(loop, pipeline, mut_calls);
  REQUIRE(mut_out.size() == 3);
  CHECK(mut_out[0].success);
  CHECK(mut_out[1].success);
  CHECK(
      mut_out[1].content.find("-        a + b\n+        a.saturating_add(b)") !=
      std::string::npos);
  CHECK(mut_out[2].success);

  // 2. Concurrent offloaded read group: read + ls
  const std::vector<ToolCallRequest> ro_calls{
      ToolCallRequest{.id = "op_r",
                      .name = "read",
                      .arguments = R"({"path":"src/calc.rs"})"},
      ToolCallRequest{
          .id = "op_ls", .name = "ls", .arguments = R"({"path":"src"})"},
  };
  const std::vector<ToolOutcome> ro_out =
      pike::test::ExecuteBatchSync(loop, pipeline, ro_calls);
  REQUIRE(ro_out.size() == 2);
  CHECK(ro_out[0].success);
  CHECK(ro_out[0].content.find("saturating_add") != std::string::npos);
  CHECK(ro_out[1].success);
  CHECK(ro_out[1].content.find("calc.rs") != std::string::npos);

  // 3. Fallback grep & find on OffloadPool (when rg/fd are absent from PATH) +
  // cancellation support.
  const char* prev_path = std::getenv("PATH");
  const std::string saved_path = prev_path ? prev_path : "";
  ::setenv("PATH", "", 1);

  const std::vector<ToolCallRequest> fb_calls{
      ToolCallRequest{.id = "fb_grep",
                      .name = "grep",
                      .arguments = R"({"pattern":"saturating_add"})"},
      ToolCallRequest{.id = "fb_find",
                      .name = "find",
                      .arguments = R"({"pattern":"*.py"})"},
  };
  const std::vector<ToolOutcome> fb_out =
      pike::test::ExecuteBatchSync(loop, pipeline, fb_calls);
  REQUIRE(fb_out.size() == 2);
  CHECK(fb_out[0].success);
  CHECK(fb_out[0].content.find("calc.rs:4:") != std::string::npos);
  CHECK(fb_out[1].success);
  CHECK(fb_out[1].content.find("src/helper.py") != std::string::npos);

  pike::CancelSource cancel_src;
  cancel_src.Cancel();
  std::vector<ToolOutcome> cancelled_out;
  auto cancel_task = pike::StartTask(
      loop, pipeline.ExecuteBatch(fb_calls, {}, cancel_src.Token()),
      [&cancelled_out](std::vector<ToolOutcome> res) {
        cancelled_out = std::move(res);
      });
  REQUIRE(loop.RunUntil(cancel_task.op,
                        pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
  REQUIRE(cancelled_out.size() == 2);
  CHECK_FALSE(cancelled_out[0].success);
  CHECK(cancelled_out[0].error.code == pike::ErrorCode::kCancelled);

  if (prev_path) {
    ::setenv("PATH", saved_path.c_str(), 1);
  } else {
    ::unsetenv("PATH");
  }
}

TEST_CASE(
    "ToolPipeline scheduling: read-only dynamic tools run concurrently in "
    "waves while mutating tools serialize") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(JoinPath(workspace.Path(), "note.txt"), "hello wave\n");
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  std::vector<std::string> events;
  pike::tools::DynamicTool::CompletionCallback finish_a1;
  pike::tools::DynamicTool::CompletionCallback finish_a2;
  pike::tools::DynamicTool::CompletionCallback finish_b;
  pike::tools::DynamicTool::CompletionCallback finish_rw1;
  pike::tools::DynamicTool::CompletionCallback finish_rw2;
  int a_starts = 0;

  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__wave__ro_a"},
               .read_only = true,
               .start = [&](const ToolCallRequest& req,
                            pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 events.push_back("start:" + req.id);
                 if (++a_starts == 1) {
                   finish_a1 = std::move(done);
                 } else {
                   finish_a2 = std::move(done);
                 }
                 return {};
               }})
          .has_value());
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__wave__ro_b"},
               .read_only = true,
               .start = [&](const ToolCallRequest& req,
                            pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 events.push_back("start:" + req.id);
                 finish_b = std::move(done);
                 return {};
               }})
          .has_value());
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__wave__rw1"},
               .read_only = false,
               .start = [&](const ToolCallRequest& req,
                            pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 events.push_back("start:" + req.id);
                 finish_rw1 = std::move(done);
                 return {};
               }})
          .has_value());
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__wave__rw2"},
               .read_only = false,
               .start = [&](const ToolCallRequest& req,
                            pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 events.push_back("start:" + req.id);
                 finish_rw2 = std::move(done);
                 return {};
               }})
          .has_value());

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "a1", .name = "mcp__wave__ro_a", .arguments = "{}"},
      ToolCallRequest{
          .id = "r1", .name = "read", .arguments = R"({"path":"note.txt"})"},
      ToolCallRequest{.id = "b1", .name = "mcp__wave__ro_b", .arguments = "{}"},
      ToolCallRequest{.id = "rw1", .name = "mcp__wave__rw1", .arguments = "{}"},
      ToolCallRequest{.id = "rw2", .name = "mcp__wave__rw2", .arguments = "{}"},
      ToolCallRequest{.id = "a2", .name = "mcp__wave__ro_a", .arguments = "{}"},
  };

  std::vector<ToolOutcome> outcomes;
  const pike::OpId op = pipeline.StartBatch(
      calls,
      [&outcomes](std::vector<ToolOutcome> res) { outcomes = std::move(res); });

  // Wave 1 (a1, r1, b1) starts both read-only dynamic tools concurrently
  // without starting the serial `rw1`/`rw2` tools yet.
  REQUIRE(finish_a1 != nullptr);
  REQUIRE(finish_b != nullptr);
  CHECK(finish_rw1 == nullptr);
  CHECK(finish_rw2 == nullptr);
  CHECK(finish_a2 == nullptr);
  CHECK(events == std::vector<std::string>{"start:a1", "start:b1"});

  // Complete b1 before a1 (out of order); rw1 must wait for the entire wave.
  finish_b(pike::tools::DynamicToolResult{.content = "b1-out"});
  CHECK(finish_rw1 == nullptr);

  finish_a1(pike::tools::DynamicToolResult{.content = "a1-out"});
  REQUIRE(finish_rw1 != nullptr);
  // Adjacent read_only=false dynamic tools must serialize against each other.
  CHECK(finish_rw2 == nullptr);
  CHECK(finish_a2 == nullptr);

  finish_rw1(pike::tools::DynamicToolResult{.content = "rw1-out"});
  REQUIRE(finish_rw2 != nullptr);
  CHECK(finish_a2 == nullptr);

  // Wave 4 (a2) starts only after both serial rw tools finish.
  finish_rw2(pike::tools::DynamicToolResult{.content = "rw2-out"});
  REQUIRE(finish_a2 != nullptr);

  finish_a2(pike::tools::DynamicToolResult{.content = "a2-out"});
  REQUIRE(loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());

  REQUIRE(outcomes.size() == 6);
  CHECK(outcomes[0].tool_call_id == "a1");
  CHECK(outcomes[0].content == "a1-out");
  CHECK(outcomes[1].tool_call_id == "r1");
  CHECK(outcomes[1].success);
  CHECK(outcomes[1].content ==
        "File: note.txt (lines 1-1 of 1)\n"
        "1\xE2\x86\x92"
        "hello wave\n");
  CHECK(outcomes[2].tool_call_id == "b1");
  CHECK(outcomes[2].content == "b1-out");
  CHECK(outcomes[3].tool_call_id == "rw1");
  CHECK(outcomes[3].content == "rw1-out");
  CHECK(outcomes[4].tool_call_id == "rw2");
  CHECK(outcomes[4].content == "rw2-out");
  CHECK(outcomes[5].tool_call_id == "a2");
  CHECK(outcomes[5].content == "a2-out");
}

TEST_CASE(
    "ToolPipeline cancellation: cancelling a parallel read-only wave aborts "
    "all in-flight tools and skips later steps") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline = MakePipeline(loop, workspace.Path());

  int cancelled_count = 0;
  int later_starts = 0;
  std::vector<pike::tools::DynamicTool::CompletionCallback> pending_callbacks;

  auto register_ro = [&](const std::string& name) {
    REQUIRE(
        pipeline
            .RegisterTool(
                {.schema = {.name = name},
                 .read_only = true,
                 .start = [&](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                     -> pike::AsyncOp {
                   pending_callbacks.push_back(std::move(done));
                   return pike::AsyncOp{
                       .op = 0,
                       .cancel = [&cancelled_count]() { ++cancelled_count; },
                   };
                 }})
            .has_value());
  };
  register_ro("mcp__cancel__a");
  register_ro("mcp__cancel__b");
  REQUIRE(
      pipeline
          .RegisterTool(
              {.schema = {.name = "mcp__cancel__after"},
               .read_only = false,
               .start = [&](const ToolCallRequest&,
                            pike::tools::DynamicTool::CompletionCallback done)
                   -> pike::AsyncOp {
                 ++later_starts;
                 done(pike::tools::DynamicToolResult{.content = "unexpected"});
                 return {};
               }})
          .has_value());

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "c1", .name = "mcp__cancel__a", .arguments = "{}"},
      ToolCallRequest{.id = "c2", .name = "mcp__cancel__b", .arguments = "{}"},
      ToolCallRequest{
          .id = "c3", .name = "mcp__cancel__after", .arguments = "{}"},
  };

  SUBCASE("StartBatch + Cancel(batch_op)") {
    std::vector<ToolOutcome> outcomes;
    const pike::OpId op =
        pipeline.StartBatch(calls, [&outcomes](std::vector<ToolOutcome> res) {
          outcomes = std::move(res);
        });
    REQUIRE(pending_callbacks.size() == 2);
    CHECK(later_starts == 0);

    CHECK(pipeline.Cancel(op));
    CHECK(cancelled_count == 2);
    CHECK(later_starts == 0);
    REQUIRE(loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    REQUIRE(outcomes.size() == 3);
    for (const ToolOutcome& out : outcomes) {
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kCancelled);
    }
    CHECK(pipeline.CancelActive() == 0);
  }

  SUBCASE("ExecuteBatch + CancelToken") {
    pike::CancelSource cancel_src;
    std::vector<ToolOutcome> outcomes;
    pike::AsyncOp task = pike::StartTask(
        loop, pipeline.ExecuteBatch(calls, {}, cancel_src.Token()),
        [&outcomes](std::vector<ToolOutcome> res) {
          outcomes = std::move(res);
        });
    REQUIRE(pending_callbacks.size() == 2);
    CHECK(later_starts == 0);

    cancel_src.Cancel();
    CHECK(cancelled_count == 2);
    CHECK(later_starts == 0);
    REQUIRE(
        loop.RunUntil(task.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    REQUIRE(outcomes.size() == 3);
    for (const ToolOutcome& out : outcomes) {
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kCancelled);
    }
    CHECK(pipeline.CancelActive() == 0);
  }

  SUBCASE("ExecuteBatch + CancelActive") {
    std::vector<ToolOutcome> outcomes;
    pike::AsyncOp task =
        pike::StartTask(loop, pipeline.ExecuteBatch(calls),
                        [&outcomes](std::vector<ToolOutcome> res) {
                          outcomes = std::move(res);
                        });
    REQUIRE(pending_callbacks.size() == 2);
    CHECK(pipeline.CancelActive() == 1);
    CHECK(cancelled_count == 2);
    CHECK(later_starts == 0);
    CHECK(pipeline.CancelActive() == 0);
    REQUIRE(
        loop.RunUntil(task.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    REQUIRE(outcomes.size() == 3);
    for (const ToolOutcome& out : outcomes) {
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kCancelled);
    }
  }

  SUBCASE(
      "Synchronous cancel in wave sibling skips remaining siblings without "
      "observer noise") {
    std::vector<std::pair<std::string, ToolPipeline::ExecutionPhase>> observed;
    pipeline.SetExecutionObserver(
        [&observed](const ToolCallRequest& req,
                    ToolPipeline::ExecutionPhase phase) {
          observed.emplace_back(req.id, phase);
        });
    int second_starts = 0;
    REQUIRE(pipeline
                .RegisterTool(
                    {.schema = {.name = "mcp__cancel__self"},
                     .read_only = true,
                     .start = [&](const ToolCallRequest&,
                                  pike::tools::DynamicTool::CompletionCallback)
                         -> pike::AsyncOp {
                       (void)pipeline.CancelActive();
                       return {};
                     }})
                .has_value());
    REQUIRE(
        pipeline
            .RegisterTool(
                {.schema = {.name = "mcp__cancel__sibling"},
                 .read_only = true,
                 .start = [&](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                     -> pike::AsyncOp {
                   ++second_starts;
                   done(pike::tools::DynamicToolResult{.content = "bad"});
                   return {};
                 }})
            .has_value());

    const std::vector<ToolCallRequest> sync_calls{
        ToolCallRequest{
            .id = "s1", .name = "mcp__cancel__self", .arguments = "{}"},
        ToolCallRequest{
            .id = "s2", .name = "mcp__cancel__sibling", .arguments = "{}"},
    };
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, sync_calls);
    REQUIRE(outcomes.size() == 2);
    CHECK(second_starts == 0);
    for (const ToolOutcome& out : outcomes) {
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kCancelled);
    }
    using Phase = ToolPipeline::ExecutionPhase;
    CHECK(observed == std::vector<std::pair<std::string, Phase>>{
                          {"s1", Phase::kStarted}, {"s1", Phase::kFinished}});
  }
}

TEST_CASE(
    "ToolPipeline teardown: destroying pipeline while async tools are in "
    "flight cancels them safely") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("StartBatch suppresses late callbacks on destruction") {
    int cancel_calls = 0;
    pike::tools::DynamicTool::CompletionCallback leaked_cb;
    bool batch_completed = false;

    {
      auto pipeline = std::make_unique<ToolPipeline>(
          loop, ToolPipeline::Config{.workspace_root = workspace.Path()});
      REQUIRE(pipeline
                  ->RegisterTool(
                      {.schema = {.name = "mcp__teardown__slow"},
                       .read_only = true,
                       .start = [&](const ToolCallRequest&,
                                    pike::tools::DynamicTool::CompletionCallback
                                        done) -> pike::AsyncOp {
                         leaked_cb = std::move(done);
                         return pike::AsyncOp{
                             .op = 0,
                             .cancel = [&cancel_calls]() { ++cancel_calls; },
                         };
                       }})
                  .has_value());

      const std::vector<ToolCallRequest> calls{
          ToolCallRequest{
              .id = "t1", .name = "mcp__teardown__slow", .arguments = "{}"},
      };
      (void)pipeline->StartBatch(calls,
                                 [&batch_completed](std::vector<ToolOutcome>) {
                                   batch_completed = true;
                                 });
      REQUIRE(leaked_cb != nullptr);

      // Destroying the pipeline must cancel in-flight ops without crashing.
      pipeline.reset();
    }

    CHECK(cancel_calls == 1);
    // A late completion firing after destruction must be a safe no-op.
    leaked_cb(pike::tools::DynamicToolResult{.content = "too late"});
    const pike::OpId drain_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0},
        [&loop, drain_op]() { loop.Complete(drain_op); });
    REQUIRE(loop.RunUntil(drain_op,
                          pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    CHECK_FALSE(batch_completed);
  }

  SUBCASE(
      "Multi-step ExecuteBatch fills all steps with kCancelled on "
      "destruction") {
    int cancel_calls = 0;
    int second_starts = 0;
    pike::tools::DynamicTool::CompletionCallback leaked_cb;
    std::vector<ToolOutcome> outcomes;

    auto pipeline = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path()});
    REQUIRE(
        pipeline
            ->RegisterTool(
                {.schema = {.name = "mcp__teardown__step1"},
                 .read_only = false,
                 .start = [&](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                     -> pike::AsyncOp {
                   leaked_cb = std::move(done);
                   return pike::AsyncOp{
                       .op = 0,
                       .cancel = [&cancel_calls]() { ++cancel_calls; },
                   };
                 }})
            .has_value());
    REQUIRE(
        pipeline
            ->RegisterTool(
                {.schema = {.name = "mcp__teardown__step2"},
                 .read_only = false,
                 .start = [&](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                     -> pike::AsyncOp {
                   ++second_starts;
                   done(pike::tools::DynamicToolResult{.content = "bad"});
                   return {};
                 }})
            .has_value());

    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{
            .id = "e1", .name = "mcp__teardown__step1", .arguments = "{}"},
        ToolCallRequest{
            .id = "e2", .name = "mcp__teardown__step2", .arguments = "{}"},
    };
    pike::AsyncOp task =
        pike::StartTask(loop, pipeline->ExecuteBatch(calls),
                        [&outcomes](std::vector<ToolOutcome> res) {
                          outcomes = std::move(res);
                        });
    REQUIRE(leaked_cb != nullptr);

    pipeline.reset();

    REQUIRE(
        loop.RunUntil(task.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    CHECK(cancel_calls == 1);
    CHECK(second_starts == 0);
    REQUIRE(outcomes.size() == 2);
    CHECK(outcomes[0].tool_call_id == "e1");
    CHECK(outcomes[0].name == "mcp__teardown__step1");
    CHECK_FALSE(outcomes[0].success);
    CHECK(outcomes[0].error.code == pike::ErrorCode::kCancelled);
    CHECK(outcomes[1].tool_call_id == "e2");
    CHECK(outcomes[1].name == "mcp__teardown__step2");
    CHECK_FALSE(outcomes[1].success);
    CHECK(outcomes[1].error.code == pike::ErrorCode::kCancelled);
  }

  SUBCASE(
      "Re-entrant teardown during StartBatch suppresses late callback "
      "even with offloaded sibling") {
    auto pool_res = pike::OffloadPool::CreateInline(loop);
    REQUIRE(pool_res.has_value());
    WriteFile(JoinPath(workspace.Path(), "offload.txt"), "data\n");

    bool batch_completed = false;
    auto pipeline = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path(),
                                   .offload_pool = pool_res->get()});
    REQUIRE(pipeline
                ->RegisterTool(
                    {.schema = {.name = "mcp__teardown__destroy"},
                     .read_only = true,
                     .start = [&](const ToolCallRequest&,
                                  pike::tools::DynamicTool::CompletionCallback)
                         -> pike::AsyncOp {
                       pipeline.reset();
                       return {};
                     }})
                .has_value());

    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "o1",
                        .name = "read",
                        .arguments = R"({"path":"offload.txt"})"},
        ToolCallRequest{
            .id = "o2", .name = "mcp__teardown__destroy", .arguments = "{}"},
    };
    (void)pipeline->StartBatch(calls,
                               [&batch_completed](std::vector<ToolOutcome>) {
                                 batch_completed = true;
                               });
    CHECK(pipeline == nullptr);

    const pike::OpId drain_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0},
        [&loop, drain_op]() { loop.Complete(drain_op); });
    REQUIRE(loop.RunUntil(drain_op,
                          pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    CHECK_FALSE(batch_completed);
  }

  SUBCASE("Re-entrant teardown inside CancelActive callback is safe") {
    auto pipeline = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path()});
    pike::tools::DynamicTool::CompletionCallback pending;
    REQUIRE(
        pipeline
            ->RegisterTool(
                {.schema = {.name = "mcp__teardown__cancel_destroy"},
                 .read_only = true,
                 .start = [&](const ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                     -> pike::AsyncOp {
                   pending = std::move(done);
                   return pike::AsyncOp{
                       .op = 0,
                       .cancel = [&pipeline]() { pipeline.reset(); },
                   };
                 }})
            .has_value());
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{.id = "cd1",
                        .name = "mcp__teardown__cancel_destroy",
                        .arguments = "{}"},
    };
    (void)pipeline->StartBatch(calls, [](std::vector<ToolOutcome>) {});
    REQUIRE(pending != nullptr);
    CHECK(pipeline->CancelActive() == 1);
    CHECK(pipeline == nullptr);
  }
}
