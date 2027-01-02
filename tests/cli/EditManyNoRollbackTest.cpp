#include "TestDsl.hpp"
#include "TestLauncher.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace edit_many_no_rollback_test {

using namespace std::chrono_literals;
using pike::test::IsolatedSafetyEnv;
using pike::test::PikeBin;
using pike::test::ReadFileOrEmpty;
using pike::test::TempDir;
using pike::test::TestLauncherBin;
using pike::test::TryWriteFile;
using pike::test::sse::ChatTurn;
using pike::test::sse::CodemodeTurn;
using pike::test::sse::WriteTurns;

struct ChmodRestore {
  std::string path{};
  mode_t mode{0755};
  ChmodRestore(std::string p, mode_t m) : path(std::move(p)), mode(m) {}
  ChmodRestore(const ChmodRestore&) = delete;
  ChmodRestore& operator=(const ChmodRestore&) = delete;
  ChmodRestore(ChmodRestore&&) = delete;
  ChmodRestore& operator=(ChmodRestore&&) = delete;
  ~ChmodRestore() noexcept {
    if (!path.empty()) {
      (void)::chmod(path.c_str(), mode);
    }
  }
};

std::vector<pike::json::Value> ParseNdjsonLines(std::string_view text) {
  std::vector<pike::json::Value> out;
  for (std::size_t pos = 0U; pos < text.size();) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? text.substr(pos)
                                      : text.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? text.size() : nl + 1U;
    if (line.empty()) continue;
    if (auto parsed = pike::json::Parse(line); parsed.has_value()) {
      out.push_back(std::move(*parsed));
    }
  }
  return out;
}

std::optional<pike::json::Value> FindResponse(std::string_view output,
                                              std::string_view id) {
  for (const auto& frame : ParseNdjsonLines(output)) {
    if (frame.GetString("type") ==
            std::optional<std::string_view>{"response"} &&
        frame.GetString("id") == std::optional<std::string_view>{id}) {
      return frame;
    }
  }
  return std::nullopt;
}

std::optional<pike::json::Value> FindPatch(std::string_view output,
                                           std::string_view kind) {
  for (const auto& frame : ParseNdjsonLines(output)) {
    if (frame.GetString("type") != std::optional<std::string_view>{"event"} ||
        frame.GetString("event") != std::optional<std::string_view>{"patch"}) {
      continue;
    }
    const auto* patch = frame.Find("patch");
    if (patch != nullptr &&
        patch->GetString("kind") == std::optional<std::string_view>{kind}) {
      return *patch;
    }
  }
  return std::nullopt;
}

bool WriteStdinLine(pike::ProcDriver& procs, pike::OpId op,
                    std::string_view line) {
  std::string data{line};
  data.push_back('\n');
  const auto written = procs.WriteStdin(op, data);
  return written.has_value() && *written == data.size();
}

struct HostRun {
  std::string stdout_text{};
  std::string stderr_text{};
  std::optional<pike::ProcDriver::Outcome> outcome{};
  std::optional<pike::json::Value> tool_completed{};
};

HostRun RunCodemodeHostTurn(const IsolatedSafetyEnv& env,
                            std::string_view js_code,
                            bool pause_second_rename = false,
                            std::function<void()> on_rename_paused = {}) {
  TempDir scripts;
  TempDir sync_dir;
  const std::string marker = sync_dir.Path() + "/marker";
  const std::string arrived = sync_dir.Path() + "/arrived";
  const std::string release = sync_dir.Path() + "/release";

  std::string script_code{js_code};
  if (pause_second_rename) {
    // Arm the rename counter via a marker file before edit_many so pausing the
    // second rename lands between publishing a.txt and publishing sub/b.txt
    // without the supervisor reading pike's (non-dumpable) memory.
    pike::json::Writer bash_w;
    bash_w.BeginObject();
    bash_w.Field("command", "touch '" + marker + "'");
    bash_w.EndObject();
    script_code =
        "await tools.bash(" + bash_w.Finish() + ");\n" + std::string{js_code};
  }
  WriteTurns(scripts.Path(), std::array{
                                 CodemodeTurn("tc_edit_many", script_code),
                                 ChatTurn("Done."),
                             });

  pike::EventLoop loop;
  pike::ProcDriver procs{loop};
  HostRun run;
  auto cfg = env.SpawnConfig();
  cfg.deadline = pike::EventLoop::Now() + 15s;
  cfg.env_set.emplace_back("PIKE_PROVIDER", "mock");
  cfg.env_set.emplace_back("PIKE_MOCK_SSE_DIR", scripts.Path());
  cfg.env_set.emplace_back(
      "PIKE_MOCK_MODELS",
      R"([{"id":"mock-a","provider":"mock","context_window":128000}])");

  std::vector<std::string> argv;
  if (pause_second_rename) {
    argv.push_back(TestLauncherBin());
    argv.push_back("--pause-rename-after-file=" + marker);
    argv.push_back("--pause-rename-ordinal=2");
    argv.push_back("--arrived-file=" + arrived);
    argv.push_back("--release-file=" + release);
    argv.push_back("--");
  }
  argv.insert(argv.end(), {PikeBin(), "--mode", "host", "--no-session",
                           "--no-mcp", "--no-hooks", "--tools", "+codemode",
                           "--provider", "mock", "--model", "mock/mock-a"});

  auto spawned = procs.Spawn(
      std::move(argv), std::move(cfg),
      [&](pike::ProcDriver::Stream stream, std::string_view chunk) {
        if (stream == pike::ProcDriver::Stream::kStdout) {
          run.stdout_text.append(chunk);
        } else {
          run.stderr_text.append(chunk);
        }
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
        run.outcome = result;
      });
  REQUIRE(spawned.has_value());
  const pike::OpId op = *spawned;

  REQUIRE(WriteStdinLine(
      procs, op,
      R"({"type":"request","id":"init","command":"initialize","params":{"protocol_version":)" +
          std::to_string(pike::cli::kHostProtocolVersion) + "}}"));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(run.stdout_text, "init").has_value() ||
               run.outcome.has_value();
      },
      5s));
  const auto init = FindResponse(run.stdout_text, "init");
  REQUIRE(init.has_value());
  REQUIRE(init->GetBool("success") == std::optional<bool>{true});

  REQUIRE(WriteStdinLine(
      procs, op,
      R"({"type":"request","id":"p1","command":"submit_prompt","params":{"prompt":"run edit_many"}})"));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(run.stdout_text, "p1").has_value() ||
               run.outcome.has_value();
      },
      5s));
  const auto submitted = FindResponse(run.stdout_text, "p1");
  REQUIRE(submitted.has_value());
  REQUIRE(submitted->GetBool("success") == std::optional<bool>{true});

  if (pause_second_rename) {
    REQUIRE(pike::test::PumpUntil(
        loop,
        [&] {
          std::error_code ec;
          return std::filesystem::exists(arrived, ec) ||
                 run.outcome.has_value();
        },
        10s));
    CAPTURE(run.stderr_text);
    CAPTURE(run.stdout_text);
    std::error_code ec;
    REQUIRE(std::filesystem::exists(arrived, ec));
    if (on_rename_paused) {
      on_rename_paused();
    }
    REQUIRE(TryWriteFile(release, "go\n"));
  }

  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindPatch(run.stdout_text, "run_finished").has_value() ||
               run.outcome.has_value();
      },
      10s));
  REQUIRE(FindPatch(run.stdout_text, "run_finished").has_value());
  if (const auto completed = FindPatch(run.stdout_text, "tool_completed");
      completed.has_value()) {
    if (const auto* record = completed->Find("record"); record != nullptr) {
      run.tool_completed = *record;
    }
  }

  CHECK(procs.CloseStdin(op).has_value());
  REQUIRE(
      pike::test::PumpUntil(loop, [&] { return run.outcome.has_value(); }, 5s));
  return run;
}

void ReplaceExternally(const std::string& path, std::string_view content) {
  const std::string tmp = path + ".external-tmp";
  REQUIRE(TryWriteFile(tmp, content));
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  REQUIRE_FALSE(ec);
}

void FailTargetRename(const std::string& sub_dir, const std::string& b_path,
                      bool non_root) {
  if (non_root) {
    REQUIRE(::chmod(sub_dir.c_str(), 0555) == 0);
    return;
  }
  std::error_code rm_ec;
  std::filesystem::remove(b_path, rm_ec);
  REQUIRE_FALSE(rm_ec);
  std::error_code mkdir_ec;
  std::filesystem::create_directory(b_path, mkdir_ec);
  REQUIRE_FALSE(mkdir_ec);
}

}  // namespace edit_many_no_rollback_test

TEST_CASE(
    "edit_many keeps external changes when a later file fails to publish") {
  using namespace edit_many_no_rollback_test;
  SUBCASE("existing file modified externally before later failure survives") {
    IsolatedSafetyEnv env;
    const std::string a_path = env.ws + "/a.txt";
    const std::string sub_dir = env.ws + "/sub";
    const std::string b_path = sub_dir + "/b.txt";
    const std::string c_path = env.ws + "/c.txt";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(sub_dir, ec));
    REQUIRE_FALSE(ec);
    REQUIRE(TryWriteFile(a_path, "before-A\n"));
    REQUIRE(TryWriteFile(b_path, "before-B\n"));
    REQUIRE(TryWriteFile(c_path, "before-C\n"));

    ChmodRestore restore_sub{sub_dir, 0755};
    const bool non_root = (::geteuid() != 0);
    bool observed_updated_a = false;

    const HostRun run = RunCodemodeHostTurn(
        env,
        R"JS(
          return await tools.edit_many({
            files: [
              { path: "a.txt", content: "updated-A\n" },
              { path: "sub/b.txt", content: "updated-B\n" },
              { path: "c.txt", content: "updated-C\n" },
            ],
          });
        )JS",
        /*pause_second_rename=*/true, [&] {
          observed_updated_a = (ReadFileOrEmpty(a_path) == "updated-A\n");
          ReplaceExternally(a_path, "later-A\n");
          FailTargetRename(sub_dir, b_path, non_root);
        });

    REQUIRE(observed_updated_a);
    REQUIRE(run.tool_completed.has_value());
    CHECK(run.tool_completed->GetBool("success") == std::optional<bool>{false});

    CHECK(ReadFileOrEmpty(a_path) == "later-A\n");
    if (non_root) {
      CHECK(ReadFileOrEmpty(b_path) == "before-B\n");
    }
    CHECK(ReadFileOrEmpty(c_path) == "before-C\n");

    const std::string output{
        run.tool_completed->GetString("content").value_or("")};
    CAPTURE(output);
    CHECK(output.find("written: a.txt") != std::string::npos);
    CHECK(output.find("unwritten: sub/b.txt, c.txt") != std::string::npos);
    CHECK(output.find("unknown: none") != std::string::npos);
  }

  SUBCASE(
      "newly created file modified externally before later failure survives") {
    IsolatedSafetyEnv env;
    const std::string a_path = env.ws + "/a.txt";
    const std::string sub_dir = env.ws + "/sub";
    const std::string b_path = sub_dir + "/b.txt";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(sub_dir, ec));
    REQUIRE_FALSE(ec);
    REQUIRE(TryWriteFile(b_path, "before-B\n"));

    ChmodRestore restore_sub{sub_dir, 0755};
    const bool non_root = (::geteuid() != 0);
    bool observed_created_a = false;

    const HostRun run = RunCodemodeHostTurn(
        env,
        R"JS(
          return await tools.edit_many({
            files: [
              { path: "a.txt", content: "created-A\n" },
              { path: "sub/b.txt", content: "updated-B\n" },
            ],
          });
        )JS",
        /*pause_second_rename=*/true, [&] {
          observed_created_a = (ReadFileOrEmpty(a_path) == "created-A\n");
          ReplaceExternally(a_path, "later-A\n");
          FailTargetRename(sub_dir, b_path, non_root);
        });

    REQUIRE(observed_created_a);
    REQUIRE(run.tool_completed.has_value());
    CHECK(run.tool_completed->GetBool("success") == std::optional<bool>{false});
    CHECK(std::filesystem::exists(a_path, ec));
    CHECK(ReadFileOrEmpty(a_path) == "later-A\n");
    if (non_root) {
      CHECK(ReadFileOrEmpty(b_path) == "before-B\n");
    }

    const std::string output{
        run.tool_completed->GetString("content").value_or("")};
    CAPTURE(output);
    CHECK(output.find("written: a.txt") != std::string::npos);
    CHECK(output.find("unwritten: sub/b.txt") != std::string::npos);
    CHECK(output.find("unknown: none") != std::string::npos);
  }
}

TEST_CASE("edit_many validates upfront and rejects removed atomic argument") {
  using namespace edit_many_no_rollback_test;
  IsolatedSafetyEnv env;
  const std::string a_path = env.ws + "/a.txt";
  const std::string b_path = env.ws + "/b.txt";
  const std::string new_path = env.ws + "/new.txt";
  REQUIRE(TryWriteFile(a_path, "before-A\n"));
  REQUIRE(TryWriteFile(b_path, "before-B\n"));

  const HostRun plan_fail = RunCodemodeHostTurn(env,
                                                R"JS(
          return await tools.edit_many({
            files: [
              { path: "a.txt", content: "should-not-write\n" },
              { path: "new.txt", content: "should-not-create\n" },
              { path: "b.txt", edits: [{ old_text: "NO_MATCH", new_text: "X" }] },
            ],
          });
        )JS");
  REQUIRE(plan_fail.tool_completed.has_value());
  CHECK(plan_fail.tool_completed->GetBool("success") ==
        std::optional<bool>{false});
  CHECK(ReadFileOrEmpty(a_path) == "before-A\n");
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(new_path, ec));

  const HostRun removed_arg = RunCodemodeHostTurn(env,
                                                  R"JS(
          return await tools.edit_many({
            atomic: false,
            files: [
              { path: "a.txt", content: "should-not-write\n" },
            ],
          });
        )JS");
  REQUIRE(removed_arg.tool_completed.has_value());
  CHECK(removed_arg.tool_completed->GetBool("success") ==
        std::optional<bool>{false});
  const std::string removed_output{
      removed_arg.tool_completed->GetString("content").value_or("")};
  CAPTURE(removed_output);
  CHECK(removed_output.find("atomic") != std::string::npos);
  CHECK(ReadFileOrEmpty(a_path) == "before-A\n");
}
