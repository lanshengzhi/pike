#include "SpillTestSupport.hpp"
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

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spill_host_test {

using namespace std::chrono_literals;
using namespace pike::test::spill;
using pike::test::IsolatedSafetyEnv;
using pike::test::PikeBin;
using pike::test::PumpUntil;
using pike::test::ReadFile;
using pike::test::TempDir;
using pike::test::sse::BashTurn;
using pike::test::sse::ChatTurn;
using pike::test::sse::CodemodeTurn;
using pike::test::sse::ScriptedToolCall;
using pike::test::sse::ToolCallTurn;
using pike::test::sse::WriteTurns;

constexpr std::string_view kSessionId = "host-spill-sess-300";

struct ExpectedRead {
  std::string path{};
  std::string want{};
  std::string forbid{};
};

std::string BashJsonArgs(std::string_view command) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("command", command);
  w.EndObject();
  return w.Finish();
}

std::string SpillBashJsonArgs(std::string_view marker) {
  return BashJsonArgs(OverflowCommand(marker));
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

struct HostRunResult {
  std::string stderr_text{};
  std::vector<pike::json::Value> records{};
};

HostRunResult RunHostTurn(const IsolatedSafetyEnv& env,
                          const std::string& session_dir_arg,
                          const std::string& sse_dir,
                          std::string_view session_id,
                          std::string_view hooks_config_path = {}) {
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

  std::vector<std::string> argv{
      PikeBin(),       "--mode",       "host",
      "--no-mcp",      "--provider",   "mock",
      "--model",       "mock/mock-a",  "--session-dir",
      session_dir_arg, "--session-id", std::string{session_id}};
  if (hooks_config_path.empty()) {
    argv.emplace_back("--no-hooks");
  } else {
    argv.emplace_back("--hooks");
    argv.emplace_back(hooks_config_path);
  }

  auto spawned = procs.Spawn(
      std::move(argv), std::move(cfg),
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

std::vector<pike::json::Value> RecordsForTool(
    const std::vector<pike::json::Value>& records, std::string_view tool_name) {
  std::vector<pike::json::Value> out;
  for (const auto& rec : records) {
    if (rec.GetString("tool_name") ==
        std::optional<std::string_view>{tool_name}) {
      out.push_back(rec);
    }
  }
  return out;
}

std::string ContentOf(const pike::json::Value& rec) {
  return std::string{rec.GetString("content").value_or("")};
}

std::string SpillPathOf(const pike::json::Value& rec) {
  return std::string{rec.GetString("spilled_output_path").value_or("")};
}

pike::json::Value FindRecordByCallId(
    const std::vector<pike::json::Value>& records, std::string_view id) {
  for (const auto& rec : records) {
    if (rec.GetString("tool_call_id") == std::optional<std::string_view>{id}) {
      return rec;
    }
  }
  INFO("missing record for tool_call_id: ", id);
  FAIL("missing tool_completed record for expected call ID");
  return {};
}

void CheckPathsReadableAfterResume(const IsolatedSafetyEnv& env,
                                   const std::string& session_storage,
                                   const std::vector<ExpectedRead>& expected) {
  std::vector<ScriptedToolCall> calls;
  for (std::size_t i = 0; i < expected.size(); ++i) {
    const std::string id = "rd_" + std::to_string(i);
    calls.push_back(
        {.id = id,
         .name = "read",
         .arguments = pike::test::MakeReadArgs(expected[i].path, 1, 200)});
  }
  TempDir scripts;
  WriteTurns(scripts.Path(), std::vector<std::string>{
                                 ChatTurn("", calls, "tool_calls"),
                                 ChatTurn("done"),
                             });
  const auto run2 =
      RunHostTurn(env, session_storage, scripts.Path(), kSessionId);
  for (std::size_t i = 0; i < expected.size(); ++i) {
    CAPTURE(i);
    const auto rec =
        FindRecordByCallId(run2.records, "rd_" + std::to_string(i));
    CHECK(rec.GetBool("success") == std::optional<bool>{true});
    const std::string content = ContentOf(rec);
    pike::test::CheckContainsAll(content, {expected[i].want});
    if (!expected[i].forbid.empty()) {
      pike::test::CheckContainsNone(content, {expected[i].forbid});
    }
  }
}

void CheckPrivateSpillFiles(const std::string& session_spill_dir,
                            const std::vector<std::string>& paths) {
  for (const auto& p : paths) {
    CHECK(IsRegularFilePath(p));
    CHECK(FileModeOf(p) == 0600);
    CHECK(std::filesystem::path{p}.parent_path() ==
          std::filesystem::path{session_spill_dir});
  }
  CHECK(FileModeOf(session_spill_dir) == 0700);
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
                 BashTurn("dup", SpillBashJsonArgs("HOST_FIRST_MARKER")),
                 BashTurn("dup", SpillBashJsonArgs("HOST_SECOND_MARKER")),
                 BashTurn("same/a", SpillBashJsonArgs("HOST_SLASH_MARKER")),
                 BashTurn("same_a", SpillBashJsonArgs("HOST_UNDER_MARKER")),
                 ChatTurn("done"),
             });

  const auto run =
      RunHostTurn(env, session_storage, scripts.Path(), kSessionId);

  CHECK(ReadFile(sentinel_a) == "SENTINEL_A_ORIGINAL");
  CHECK(ReadFile(sentinel_b) == "SENTINEL_B_ORIGINAL");
  CHECK(IsSymlinkPath(link_a));
  CHECK(IsSymlinkPath(link_b));

  const auto bash_records = RecordsForTool(run.records, "bash");
  REQUIRE(bash_records.size() == 4U);
  std::vector<std::string> paths;
  for (const auto& rec : bash_records) {
    CHECK(rec.GetBool("success") == std::optional<bool>{true});
    paths.push_back(SpillPathOf(rec));
    REQUIRE(!paths.back().empty());
  }
  for (std::size_t i = 0; i < paths.size(); ++i) {
    for (std::size_t j = i + 1U; j < paths.size(); ++j) {
      CAPTURE(i);
      CAPTURE(j);
      CHECK(paths[i] != paths[j]);
    }
  }
  CheckPrivateSpillFiles(session_spill_dir, paths);

  const std::string forbidden_stems[] = {"dup", "same_a"};
  for (const auto& p : paths) {
    const auto fname = std::filesystem::path{p}.filename().string();
    for (const std::string& stem : forbidden_stems) {
      CHECK(fname != stem + ".log");
    }
  }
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
                 BashTurn("rel_a", SpillBashJsonArgs("RESUME_MARK_A")),
                 BashTurn("rel_b", SpillBashJsonArgs("RESUME_MARK_B")),
                 BashTurn("rel_c", SpillBashJsonArgs("RESUME_MARK_C")),
                 ChatTurn("done"),
             });
  const auto run1 =
      RunHostTurn(env, session_storage, scripts1.Path(), kSessionId);
  const auto bash_records = RecordsForTool(run1.records, "bash");
  REQUIRE(bash_records.size() == 3U);
  const std::string p0 = SpillPathOf(bash_records[0]);
  const std::string p1 = SpillPathOf(bash_records[1]);
  const std::string p2 = SpillPathOf(bash_records[2]);
  REQUIRE(!p0.empty());
  REQUIRE(!p1.empty());
  REQUIRE(!p2.empty());

  CheckPathsReadableAfterResume(env, session_storage,
                                {{p0, "RESUME_MARK_A", "RESUME_MARK_B"},
                                 {p1, "RESUME_MARK_B", "RESUME_MARK_A"},
                                 {p2, "RESUME_MARK_C", "RESUME_MARK_A"}});
}

TEST_CASE("Host Codemode spills use Pike-generated exclusive names") {
  using namespace spill_host_test;
  IsolatedSafetyEnv env;
  const std::string session_storage = env.root.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(session_storage, ec);
  REQUIRE_FALSE(ec);

  const auto cm_code = [](std::string_view marker) {
    return "const a=['" + std::string{marker} +
           "']; for(let i=0;i<600;++i)a.push('row-'+i+'-'+'x'.repeat(90)); "
           "return a.join('\\n');";
  };
  TempDir scripts;
  WriteTurns(scripts.Path(),
             std::vector<std::string>{
                 CodemodeTurn("cm_dup", cm_code("CM_HOST_FIRST")),
                 CodemodeTurn("cm_dup", cm_code("CM_HOST_SECOND")),
                 ChatTurn("done"),
             });

  const auto run =
      RunHostTurn(env, session_storage, scripts.Path(), kSessionId);
  const auto records = RecordsForTool(run.records, "codemode");
  REQUIRE(records.size() == 2U);
  CHECK(ContentOf(records[0]).find("CM_HOST_FIRST") != std::string::npos);
  CHECK(ContentOf(records[1]).find("CM_HOST_SECOND") != std::string::npos);

  const std::string p0 = SpillPathOf(records[0]);
  const std::string p1 = SpillPathOf(records[1]);
  REQUIRE(!p0.empty());
  REQUIRE(!p1.empty());
  CHECK(p0 != p1);
  const std::string session_spill_dir =
      env.state + "/artifacts/" + std::string{kSessionId};
  CheckPrivateSpillFiles(session_spill_dir, {p0, p1});
  CHECK(std::filesystem::path{p0}.filename() != "cm_dup.log");
  CHECK(std::filesystem::path{p1}.filename() != "cm_dup.log");

  CheckPathsReadableAfterResume(env, session_storage,
                                {{p0, "CM_HOST_FIRST", "CM_HOST_SECOND"},
                                 {p1, "CM_HOST_SECOND", "CM_HOST_FIRST"}});
}

TEST_CASE("Host grep spills use Pike-generated exclusive names") {
  using namespace spill_host_test;
  IsolatedSafetyEnv env;
  const std::string session_storage = env.root.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(session_storage, ec);
  REQUIRE_FALSE(ec);

  std::string alpha;
  for (int i = 0; i < 200; ++i)
    alpha += "HOST_GREP_ALPHA row " + std::to_string(i) + " " +
             std::string(100, 'a') + "\n";
  std::string beta;
  for (int i = 0; i < 200; ++i)
    beta += "HOST_GREP_BETA row " + std::to_string(i) + " " +
            std::string(100, 'b') + "\n";
  pike::test::WriteFile(env.ws + "/alpha.txt", alpha);
  pike::test::WriteFile(env.ws + "/beta.txt", beta);

  const auto grep_args = [](std::string_view file) {
    pike::json::Writer w;
    w.BeginObject();
    w.Field("pattern", "HOST_GREP_");
    w.Field("path", file);
    w.Field("limit", 500);
    w.EndObject();
    return w.Finish();
  };
  TempDir scripts;
  WriteTurns(scripts.Path(),
             std::vector<std::string>{
                 ToolCallTurn({{.id = "grep_dup",
                                .name = "grep",
                                .arguments = grep_args("alpha.txt")}}),
                 ToolCallTurn({{.id = "grep_dup",
                                .name = "grep",
                                .arguments = grep_args("beta.txt")}}),
                 ChatTurn("done"),
             });

  const auto run =
      RunHostTurn(env, session_storage, scripts.Path(), kSessionId);
  const auto records = RecordsForTool(run.records, "grep");
  REQUIRE(records.size() == 2U);
  CHECK(ContentOf(records[0]).find("HOST_GREP_ALPHA") != std::string::npos);
  CHECK(ContentOf(records[1]).find("HOST_GREP_BETA") != std::string::npos);

  const std::string p0 = SpillPathOf(records[0]);
  const std::string p1 = SpillPathOf(records[1]);
  REQUIRE(!p0.empty());
  REQUIRE(!p1.empty());
  CHECK(p0 != p1);
  const std::string session_spill_dir =
      env.state + "/artifacts/" + std::string{kSessionId};
  CheckPrivateSpillFiles(session_spill_dir, {p0, p1});
  CHECK(std::filesystem::path{p0}.filename() != "grep_dup.log");

  CheckPathsReadableAfterResume(env, session_storage,
                                {{p0, "HOST_GREP_ALPHA", "HOST_GREP_BETA"},
                                 {p1, "HOST_GREP_BETA", "HOST_GREP_ALPHA"}});
}

TEST_CASE("Host Hook context spills use Pike-generated exclusive names") {
  using namespace spill_host_test;
  IsolatedSafetyEnv env;
  const std::string session_storage = env.root.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(session_storage, ec);
  REQUIRE_FALSE(ec);

  const std::string hook_py = env.root.Path() + "/hook_ctx.py";
  pike::test::WriteFile(
      hook_py,
      "import json, sys\n"
      "data = json.load(sys.stdin)\n"
      "tid = data.get('tool_call_id', '')\n"
      "txt = 'HOOK_MARK_' + tid + '\\n' + ('hook-padding-block-' * 600)\n"
      "print(json.dumps({'additional_context': txt}))\n");
  const std::string hooks_json = env.root.Path() + "/hooks.json";
  pike::test::WriteFile(
      hooks_json,
      R"({"hooks":{"post_tool_use":[{"name":"ctx-hook","command":["python3",)" +
          pike::json::QuoteString(hook_py) +
          R"(],"matcher":"bash","additional_context_limit":80}]}})");

  TempDir scripts;
  WriteTurns(scripts.Path(), std::vector<std::string>{
                                 BashTurn("hb_one", BashJsonArgs("echo one")),
                                 BashTurn("hb_two", BashJsonArgs("echo two")),
                                 ChatTurn("done"),
                             });

  const auto run1 =
      RunHostTurn(env, session_storage, scripts.Path(), kSessionId, hooks_json);
  const auto r1 = FindRecordByCallId(run1.records, "hb_one");
  const auto r2 = FindRecordByCallId(run1.records, "hb_two");
  CHECK(r1.GetBool("success") == std::optional<bool>{true});
  CHECK(r2.GetBool("success") == std::optional<bool>{true});

  const auto extract_spill = [](const std::string& content) -> std::string {
    constexpr std::string_view anchor = "full output in ";
    const std::size_t at = content.find(anchor);
    if (at == std::string::npos) return {};
    const std::size_t start = at + anchor.size();
    const std::size_t end = content.find(']', start);
    if (end == std::string::npos || end == start) return {};
    return content.substr(start, end - start);
  };
  const std::string pa = extract_spill(ContentOf(r1));
  const std::string pb = extract_spill(ContentOf(r2));
  REQUIRE(!pa.empty());
  REQUIRE(!pb.empty());
  CHECK(pa != pb);

  const std::string session_spill_dir =
      env.state + "/artifacts/" + std::string{kSessionId};
  CheckPrivateSpillFiles(session_spill_dir, {pa, pb});
  CHECK(std::filesystem::path{pa}.filename().string().starts_with("ctx-hook-"));
  CHECK(std::filesystem::path{pb}.filename().string().starts_with("ctx-hook-"));

  CheckPathsReadableAfterResume(env, session_storage,
                                {{pa, "HOOK_MARK_hb_one", "HOOK_MARK_hb_two"},
                                 {pb, "HOOK_MARK_hb_two", "HOOK_MARK_hb_one"}});
}
