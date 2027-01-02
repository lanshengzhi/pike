#include "TestDsl.hpp"
#include "TestLauncher.hpp"
#include "TestUtils.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"

#include <doctest/doctest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spill_host_test {

using namespace std::chrono_literals;
using pike::test::IsolatedSafetyEnv;
using pike::test::PikeBin;
using pike::test::PumpUntil;
using pike::test::ReadFile;
using pike::test::TempDir;
using pike::test::sse::BashTurn;
using pike::test::sse::ChatTurn;
using pike::test::sse::ToolCallTurn;
using pike::test::sse::WriteTurns;

constexpr std::string_view kSessionId = "host-spill-sess-300";

std::string BashJsonArgs(std::string_view marker) {
  const std::string command =
      "printf '%s\\n' '" + std::string{marker} +
      "'; "
      "i=1; while [ $i -le 400 ]; do printf "
      "'pad-%03d-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\\n' $i; "
      "i=$((i+1)); done";
  pike::json::Writer w;
  w.BeginObject();
  w.Field("command", command);
  w.EndObject();
  return w.Finish();
}

std::string ReadJsonArgs(std::string_view path) {
  return pike::test::MakeReadArgs(path, 1, 5);
}

std::vector<pike::json::Value> ParseFrames(std::string_view text) {
  std::vector<pike::json::Value> out;
  for (std::size_t pos = 0; pos < text.size();) {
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

bool IsPatchKind(const pike::json::Value& frame, std::string_view kind) {
  if (frame.GetString("type") != std::optional<std::string_view>{"event"} ||
      frame.GetString("event") != std::optional<std::string_view>{"patch"}) {
    return false;
  }
  const auto* patch = frame.Find("patch");
  return patch != nullptr &&
         patch->GetString("kind") == std::optional<std::string_view>{kind};
}

std::optional<pike::json::Value> FindResponse(std::string_view output,
                                              std::string_view id) {
  for (const auto& frame : ParseFrames(output)) {
    if (frame.GetString("type") ==
            std::optional<std::string_view>{"response"} &&
        frame.GetString("id") == std::optional<std::string_view>{id}) {
      return frame;
    }
  }
  return std::nullopt;
}

std::vector<pike::json::Value> CollectCompletedRecords(
    std::string_view output) {
  std::vector<pike::json::Value> out;
  for (const auto& frame : ParseFrames(output)) {
    if (!IsPatchKind(frame, "tool_completed")) continue;
    const auto* patch = frame.Find("patch");
    const auto* record = patch != nullptr ? patch->Find("record") : nullptr;
    if (record != nullptr && record->IsObject()) {
      out.push_back(*record);
    }
  }
  return out;
}

bool WriteStdinLine(pike::ProcDriver& procs, pike::OpId op,
                    std::string_view line) {
  std::string data{line};
  data.push_back('\n');
  const auto written = procs.WriteStdin(op, data);
  return written.has_value() && *written == data.size();
}

bool IsSymlinkPath(const std::string& path) {
  struct stat st{};
  return ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

bool IsRegularFilePath(const std::string& path) {
  struct stat st{};
  return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

mode_t ModeOf(const std::string& path) {
  struct stat st{};
  REQUIRE(::lstat(path.c_str(), &st) == 0);
  return st.st_mode & 0777;
}

struct HostRunResult {
  std::string stderr_text{};
  std::vector<pike::json::Value> records{};
};

HostRunResult RunHostTurn(const IsolatedSafetyEnv& env,
                          const std::string& session_dir_arg,
                          const std::string& sse_dir,
                          std::string_view session_id) {
  pike::EventLoop loop;
  pike::ProcDriver procs{loop};
  HostRunResult run;
  std::string stdout_text;
  std::optional<pike::ProcDriver::Outcome> outcome;

  auto cfg = env.SpawnConfig();
  cfg.deadline = pike::EventLoop::Now() + 45s;
  cfg.env_set.emplace_back("PIKE_PROVIDER", "mock");
  cfg.env_set.emplace_back("PIKE_MOCK_SSE_DIR", sse_dir);
  cfg.env_set.emplace_back(
      "PIKE_MOCK_MODELS",
      R"([{"id":"mock-a","provider":"mock","context_window":128000}])");
  cfg.env_unset.emplace_back("PIKE_MOCK_SSE");
  cfg.env_unset.emplace_back("PIKE_MOCK_ERROR");

  auto spawned = procs.Spawn(
      {PikeBin(), "--mode", "host", "--no-mcp", "--no-hooks", "--provider",
       "mock", "--model", "mock/mock-a", "--session-dir", session_dir_arg,
       "--session-id", std::string{session_id}},
      std::move(cfg),
      [&](pike::ProcDriver::Stream stream, std::string_view chunk) {
        if (stream == pike::ProcDriver::Stream::kStdout) {
          stdout_text.append(chunk);
        } else {
          run.stderr_text.append(chunk);
        }
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
        outcome = result;
      });
  REQUIRE(spawned.has_value());
  const pike::OpId op = *spawned;

  const auto wait_response = [&](const std::string& req_id) {
    CAPTURE(req_id);
    CAPTURE(run.stderr_text);
    REQUIRE(PumpUntil(
        loop,
        [&] {
          return FindResponse(stdout_text, req_id).has_value() ||
                 outcome.has_value();
        },
        10s));
    const auto resp = FindResponse(stdout_text, req_id);
    REQUIRE(resp.has_value());
    if (resp->GetBool("success") != std::optional<bool>{true}) {
      CAPTURE(stdout_text);
      CAPTURE(run.stderr_text);
    }
    REQUIRE(resp->GetBool("success") == std::optional<bool>{true});
    return resp;
  };

  REQUIRE(WriteStdinLine(
      procs, op,
      R"({"type":"request","id":"init","command":"initialize","params":{"protocol_version":)" +
          std::to_string(pike::cli::kHostProtocolVersion) + "}}"));
  (void)wait_response("init");

  REQUIRE(WriteStdinLine(
      procs, op,
      R"({"type":"request","id":"p1","command":"submit_prompt","params":{"prompt":"run scripted tools"}})"));
  CAPTURE(run.stderr_text);
  REQUIRE(PumpUntil(
      loop,
      [&] {
        for (const auto& frame : ParseFrames(stdout_text)) {
          if (IsPatchKind(frame, "run_finished")) return true;
        }
        return false;
      },
      30s));

  run.records = CollectCompletedRecords(stdout_text);
  REQUIRE(procs.CloseStdin(op).has_value());
  REQUIRE(PumpUntil(loop, [&] { return outcome.has_value(); }, 10s));
  REQUIRE(outcome.has_value());
  if (outcome->reason != pike::ProcDriver::ExitReason::kExited ||
      outcome->exit_code != 0) {
    CAPTURE(run.stderr_text);
    CAPTURE(stdout_text);
  }
  CHECK(outcome->reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(outcome->exit_code == 0);
  return run;
}

std::vector<std::string> BashSpillPaths(
    const std::vector<pike::json::Value>& records) {
  std::vector<std::string> paths;
  for (const auto& rec : records) {
    if (rec.GetString("tool_name") != std::optional<std::string_view>{"bash"}) {
      continue;
    }
    CHECK(rec.GetBool("success") == std::optional<bool>{true});
    paths.emplace_back(
        std::string{rec.GetString("spilled_output_path").value_or("")});
  }
  return paths;
}

}  // namespace spill_host_test

TEST_CASE("Host Session spill files use exclusive Pike-generated names") {
  using namespace spill_host_test;
  IsolatedSafetyEnv env;
  const std::string session_storage = env.root.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(session_storage, ec);
  REQUIRE_FALSE(ec);

  const std::string session_spill_dir =
      env.state + "/artifacts/" + std::string{kSessionId};
  std::filesystem::create_directories(session_spill_dir, ec);
  REQUIRE_FALSE(ec);

  const std::string sentinel_a = env.root.Path() + "/sentinel_a.txt";
  const std::string sentinel_b = env.root.Path() + "/sentinel_b.txt";
  pike::test::WriteFile(sentinel_a, "SENTINEL_A_ORIGINAL");
  pike::test::WriteFile(sentinel_b, "SENTINEL_B_ORIGINAL");
  const std::string link_a = session_spill_dir + "/dup.log";
  const std::string link_b = session_spill_dir + "/same_a.log";
  REQUIRE(::symlink(sentinel_a.c_str(), link_a.c_str()) == 0);
  REQUIRE(::symlink(sentinel_b.c_str(), link_b.c_str()) == 0);

  TempDir scripts;
  WriteTurns(scripts.Path(),
             std::vector<std::string>{
                 BashTurn("dup", BashJsonArgs("HOST_FIRST_MARKER")),
                 BashTurn("dup", BashJsonArgs("HOST_SECOND_MARKER")),
                 BashTurn("same/a", BashJsonArgs("HOST_SLASH_MARKER")),
                 BashTurn("same_a", BashJsonArgs("HOST_UNDER_MARKER")),
                 ChatTurn("done"),
             });

  const auto run =
      RunHostTurn(env, session_storage, scripts.Path(), kSessionId);

  // Prepared links were neither followed nor replaced; sentinels survive.
  CHECK(ReadFile(sentinel_a) == "SENTINEL_A_ORIGINAL");
  CHECK(ReadFile(sentinel_b) == "SENTINEL_B_ORIGINAL");
  CHECK(IsSymlinkPath(link_a));
  CHECK(IsSymlinkPath(link_b));

  const auto paths = BashSpillPaths(run.records);
  REQUIRE(paths.size() == 4U);
  for (std::size_t i = 0; i < paths.size(); ++i) {
    for (std::size_t j = i + 1U; j < paths.size(); ++j) {
      CAPTURE(i);
      CAPTURE(j);
      CHECK(paths[i] != paths[j]);
    }
  }

  // Pike-generated identity, never the call ID or sanitized call ID.
  const std::string forbidden_stems[] = {"dup", "same_a"};
  for (const auto& p : paths) {
    const auto fname = std::filesystem::path{p}.filename().string();
    CHECK(IsRegularFilePath(p));
    CHECK(ModeOf(p) == 0600);
    CHECK(std::filesystem::path{p}.parent_path() ==
          std::filesystem::path{session_spill_dir});
    for (const std::string& stem : forbidden_stems) {
      CHECK(fname != stem + ".log");
    }
  }
  CHECK(ModeOf(session_spill_dir) == 0700);
}

TEST_CASE(
    "Host Session released spill files stay readable for that Session after "
    "resume") {
  using namespace spill_host_test;
  IsolatedSafetyEnv env;
  const std::string session_storage = env.root.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(session_storage, ec);
  REQUIRE_FALSE(ec);

  TempDir scripts1;
  WriteTurns(scripts1.Path(),
             std::vector<std::string>{
                 BashTurn("rel_a", BashJsonArgs("RESUME_MARK_A")),
                 BashTurn("rel_b", BashJsonArgs("RESUME_MARK_B")),
                 BashTurn("rel_c", BashJsonArgs("RESUME_MARK_C")),
                 ChatTurn("done"),
             });
  const auto run1 =
      RunHostTurn(env, session_storage, scripts1.Path(), kSessionId);
  const auto paths = BashSpillPaths(run1.records);
  REQUIRE(paths.size() == 3U);
  REQUIRE(paths[0].size() > 1U);

  // Second real Pike process resumes the same Session and reads the paths that
  // were released in the first process.
  TempDir scripts2;
  WriteTurns(scripts2.Path(),
             std::vector<std::string>{
                 ToolCallTurn({{.id = "ra",
                                .name = "read",
                                .arguments = ReadJsonArgs(paths[0])},
                               {.id = "rb",
                                .name = "read",
                                .arguments = ReadJsonArgs(paths[1])},
                               {.id = "rc",
                                .name = "read",
                                .arguments = ReadJsonArgs(paths[2])}}),
                 ChatTurn("done"),
             });
  const auto run2 =
      RunHostTurn(env, session_storage, scripts2.Path(), kSessionId);

  const auto find_read = [&](std::string_view id) -> pike::json::Value {
    for (const auto& rec : run2.records) {
      if (rec.GetString("tool_call_id") ==
          std::optional<std::string_view>{id}) {
        return rec;
      }
    }
    INFO("missing read record: ", id);
    FAIL("missing read tool_completed record");
    return {};
  };

  const auto ra = find_read("ra");
  const auto rb = find_read("rb");
  const auto rc = find_read("rc");
  CHECK(ra.GetBool("success") == std::optional<bool>{true});
  CHECK(rb.GetBool("success") == std::optional<bool>{true});
  CHECK(rc.GetBool("success") == std::optional<bool>{true});
  pike::test::CheckContainsAll(
      std::string{ra.GetString("content").value_or("")}, {"RESUME_MARK_A"});
  pike::test::CheckContainsAll(
      std::string{rb.GetString("content").value_or("")}, {"RESUME_MARK_B"});
  pike::test::CheckContainsAll(
      std::string{rc.GetString("content").value_or("")}, {"RESUME_MARK_C"});
}
