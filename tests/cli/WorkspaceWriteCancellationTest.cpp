#include "LoopbackHttpServer.hpp"
#include "TestDsl.hpp"
#include "TestLauncher.hpp"
#include "TestUtils.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace workspace_write_cancellation_test {

using namespace std::chrono_literals;
using pike::EventLoop;
using pike::ProcDriver;
using pike::json::Value;
using pike::test::IsolatedSafetyEnv;
using pike::test::PikeBin;
using pike::test::ReadFileOrEmpty;
using pike::test::TestLauncherBin;
using pike::test::TryWriteFile;
using pike::testing::LoopbackHttpServer;
namespace testing = pike::testing;

constexpr std::string_view kBeforeContent = "before-body\n";
constexpr std::string_view kAfterContent = "after-body!\n";
constexpr std::string_view kCallId = "c_mut";

#if defined(__linux__) && defined(__NR_fsync) && \
    (defined(__x86_64__) || defined(__aarch64__))
constexpr bool kDenyFsyncSupported = true;
#else
constexpr bool kDenyFsyncSupported = false;
#endif

struct MutationVariant {
  std::string tool{};
  std::string args_json{};
};

MutationVariant WriteVariant() {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("path", "target.txt");
  w.Field("content", std::string{kAfterContent});
  w.EndObject();
  return {.tool = "write", .args_json = w.Finish()};
}

MutationVariant EditVariant() {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("path", "target.txt");
  w.Field("old_text", "before-body");
  w.Field("new_text", "after-body!");
  w.EndObject();
  return {.tool = "edit", .args_json = w.Finish()};
}

struct HostChild {
  std::string stdout_text{};
  std::string stderr_text{};
  std::optional<pike::ProcDriver::Outcome> outcome{};
  pike::OpId op{0};
};

std::vector<Value> ParseFrames(std::string_view text) {
  std::vector<Value> out;
  std::size_t pos = 0U;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) break;
    const std::string_view line = text.substr(pos, nl - pos);
    pos = nl + 1U;
    if (line.empty()) continue;
    if (auto parsed = pike::json::Parse(line); parsed.has_value()) {
      out.push_back(std::move(*parsed));
    }
  }
  return out;
}

std::optional<Value> FindResponse(std::string_view text, std::string_view id) {
  for (const auto& frame : ParseFrames(text)) {
    if (frame.GetString("type") ==
            std::optional<std::string_view>{"response"} &&
        frame.GetString("id") == std::optional<std::string_view>{id}) {
      return frame;
    }
  }
  return std::nullopt;
}

std::optional<Value> FindPatch(std::string_view text, std::string_view kind) {
  for (const auto& frame : ParseFrames(text)) {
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

std::vector<Value> FindToolCompleted(std::string_view text,
                                     std::string_view call_id) {
  std::vector<Value> out;
  for (const auto& frame : ParseFrames(text)) {
    if (frame.GetString("type") != std::optional<std::string_view>{"event"} ||
        frame.GetString("event") != std::optional<std::string_view>{"patch"}) {
      continue;
    }
    const auto* patch = frame.Find("patch");
    if (patch == nullptr ||
        patch->GetString("kind") !=
            std::optional<std::string_view>{"tool_completed"}) {
      continue;
    }
    const auto* record = patch->Find("record");
    if (record != nullptr && record->GetString("tool_call_id") ==
                                 std::optional<std::string_view>{call_id}) {
      out.push_back(*record);
    }
  }
  return out;
}

std::optional<std::string> FindSessionLocator(std::string_view text) {
  for (const auto& frame : ParseFrames(text)) {
    if (frame.GetString("type") != std::optional<std::string_view>{"event"} ||
        frame.GetString("event") !=
            std::optional<std::string_view>{"snapshot"}) {
      continue;
    }
    const auto* snap = frame.Find("snapshot");
    if (snap != nullptr) {
      if (auto loc = snap->GetString("session_locator")) {
        return std::string{*loc};
      }
    }
  }
  return std::nullopt;
}

bool FileExists(const std::string& path) {
  return ::access(path.c_str(), F_OK) == 0;
}

bool WorkspaceHasTempResidue(const std::string& ws) {
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(ws, ec)) {
    if (entry.path().filename().string().starts_with(".pike-tmp-")) {
      return true;
    }
  }
  return false;
}

bool WriteStdinLine(ProcDriver& procs, pike::OpId op, std::string_view line) {
  std::string data{line};
  data.push_back('\n');
  const auto written = procs.WriteStdin(op, data);
  return written.has_value() && *written == data.size();
}

struct LoopbackModel {
  std::vector<std::string> post_bodies{};
  std::size_t post_count{0U};
  std::string first_tool_name{};
  std::string first_tool_args{};
  bool hang_after_first{false};

  testing::HttpResponseScript Handle(std::string_view req) {
    if (req.starts_with("GET ")) {
      return pike::test::sse::JsonResponse(R"({"data":[]})");
    }
    if (const std::size_t sep = req.find("\r\n\r\n");
        sep != std::string_view::npos) {
      post_bodies.emplace_back(req.substr(sep + 4U));
    }
    const std::size_t idx = post_count++;
    if (idx == 0U) {
      return pike::test::sse::SseResponse(
          {pike::test::sse::ToolCallTurn({{.id = std::string{kCallId},
                                           .name = first_tool_name,
                                           .arguments = first_tool_args}})});
    }
    if (hang_after_first) {
      testing::HttpResponseScript hang{};
      hang.hang = true;
      hang.stream_tag = "after-first-" + std::to_string(idx);
      return hang;
    }
    return pike::test::sse::SseResponse(
        {pike::test::sse::ChatTurn("model saw tool result")});
  }

  std::optional<Value> FindToolMessage(std::string_view call_id) const {
    for (auto it = post_bodies.rbegin(); it != post_bodies.rend(); ++it) {
      auto parsed = pike::json::Parse(*it);
      if (!parsed.has_value()) continue;
      const auto* msgs = parsed->Find("messages");
      if (msgs == nullptr || msgs->AsArray() == nullptr) continue;
      for (const auto& m : *msgs->AsArray()) {
        if (m.GetString("role") == std::optional<std::string_view>{"tool"} &&
            m.GetString("tool_call_id") ==
                std::optional<std::string_view>{call_id}) {
          return m;
        }
      }
    }
    return std::nullopt;
  }
};

void WriteProviderConfig(const IsolatedSafetyEnv& env, std::string_view url) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("default_model", "oai/test-m");
  w.Key("providers");
  w.BeginObject();
  w.Key("oai");
  w.BeginObject();
  w.Field("protocol", "openai_chat_completions");
  w.Field("base_url", std::string{url});
  w.Key("models");
  w.BeginArray();
  w.BeginObject();
  w.Field("id", "test-m");
  w.Field("context_window", std::int64_t{10000000});
  w.EndObject();
  w.EndArray();
  w.EndObject();
  w.EndObject();
  w.EndObject();
  pike::test::WriteFileWithParents(env.config + "/config.json", w.Finish());
}

void StartHostChild(ProcDriver& procs, const IsolatedSafetyEnv& env,
                    HostChild& child,
                    const std::vector<std::string>& launcher_args,
                    const std::string& session_dir) {
  auto cfg = env.SpawnConfig();
  cfg.deadline = EventLoop::Now() + 30s;
  cfg.env_unset.insert(cfg.env_unset.end(),
                       {"PIKE_OFFLINE", "PIKE_MOCK_SSE_DIR",
                        "PIKE_MOCK_CAPTURE_DIR", "PIKE_MOCK_MODELS"});

  std::vector<std::string> argv;
  if (!launcher_args.empty()) {
    argv.push_back(TestLauncherBin());
    argv.insert(argv.end(), launcher_args.begin(), launcher_args.end());
    argv.push_back("--");
  }
  argv.insert(argv.end(), {PikeBin(), "--mode", "host", "--session-dir",
                           session_dir, "--no-mcp", "--no-hooks", "--provider",
                           "oai", "--model", "oai/test-m"});

  auto spawned = procs.Spawn(
      std::move(argv), std::move(cfg),
      [&](pike::ProcDriver::Stream stream, std::string_view chunk) {
        if (stream == pike::ProcDriver::Stream::kStdout) {
          child.stdout_text.append(chunk);
        } else {
          child.stderr_text.append(chunk);
        }
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
        child.outcome = result;
      });
  REQUIRE(spawned.has_value());
  child.op = *spawned;
}

void PumpBriefly(pike::EventLoop& loop, std::chrono::milliseconds ms) {
  bool done = false;
  (void)loop.ScheduleTimerAfter(ms, [&] { done = true; });
  REQUIRE(pike::test::PumpUntil(loop, [&] { return done; }, ms + 5s));
}

void OpenInitializedSession(pike::EventLoop& loop, ProcDriver& procs,
                            HostChild& child) {
  CAPTURE(child.stderr_text);
  REQUIRE(WriteStdinLine(
      procs, child.op,
      R"({"type":"request","id":"init","command":"initialize","params":{"protocol_version":)" +
          std::to_string(pike::cli::kHostProtocolVersion) +
          R"(,"history_projection":"full"}})"));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return (FindResponse(child.stdout_text, "init").has_value() &&
                FindSessionLocator(child.stdout_text).has_value()) ||
               child.outcome.has_value();
      },
      10s));
  const auto init = FindResponse(child.stdout_text, "init");
  REQUIRE(init.has_value());
  CHECK(init->GetBool("success") == std::optional<bool>{true});

  REQUIRE(WriteStdinLine(
      procs, child.op,
      R"({"type":"request","id":"pol","command":"set_execution_policy","params":{"policy":{"preset":"full_access"}}})"));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(child.stdout_text, "pol").has_value() ||
               child.outcome.has_value();
      },
      10s));
  const auto pol = FindResponse(child.stdout_text, "pol");
  REQUIRE(pol.has_value());
  REQUIRE(pol->GetBool("success") == std::optional<bool>{true});
}

void SubmitPromptOk(pike::EventLoop& loop, ProcDriver& procs, HostChild& child,
                    std::string_view id, std::string_view prompt) {
  CAPTURE(child.stderr_text);
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "request");
  w.Field("id", std::string{id});
  w.Field("command", "submit_prompt");
  w.BeginObject("params");
  w.Field("prompt", std::string{prompt});
  w.EndObject();
  w.EndObject();
  REQUIRE(WriteStdinLine(procs, child.op, w.Finish()));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(child.stdout_text, id).has_value() ||
               child.outcome.has_value();
      },
      10s));
  const auto resp = FindResponse(child.stdout_text, id);
  REQUIRE(resp.has_value());
  REQUIRE(resp->GetBool("success") == std::optional<bool>{true});
}

void InterruptRun(pike::EventLoop& loop, ProcDriver& procs, HostChild& child,
                  std::string_view id = "int1") {
  CAPTURE(child.stderr_text);
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "request");
  w.Field("id", std::string{id});
  w.Field("command", "interrupt_run");
  w.BeginObject("params");
  w.EndObject();
  w.EndObject();
  REQUIRE(WriteStdinLine(procs, child.op, w.Finish()));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(child.stdout_text, id).has_value() ||
               child.outcome.has_value();
      },
      10s));
  const auto resp = FindResponse(child.stdout_text, id);
  REQUIRE(resp.has_value());
  REQUIRE(resp->GetBool("success") == std::optional<bool>{true});
}

std::optional<Value> FetchSnapshot(pike::EventLoop& loop, ProcDriver& procs,
                                   HostChild& child, std::string_view req_id) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "request");
  w.Field("id", std::string{req_id});
  w.Field("command", "get_snapshot");
  w.BeginObject("params");
  w.Field("history_projection", "full");
  w.Field("ensure_full_history", true);
  w.EndObject();
  w.EndObject();
  REQUIRE(WriteStdinLine(procs, child.op, w.Finish()));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(child.stdout_text, req_id).has_value() ||
               child.outcome.has_value();
      },
      10s));
  return FindResponse(child.stdout_text, req_id);
}

std::vector<Value> SnapshotToolResults(const Value& response,
                                       std::string_view call_id) {
  std::vector<Value> out;
  const auto* data = response.Find("data");
  const Value* snap = data != nullptr ? data->Find("snapshot") : nullptr;
  const auto* records = snap != nullptr ? snap->Find("records") : nullptr;
  if (records == nullptr || records->AsArray() == nullptr) return out;
  for (const auto& rec : *records->AsArray()) {
    if (rec.GetString("type") ==
            std::optional<std::string_view>{"tool_result"} &&
        rec.GetString("tool_call_id") ==
            std::optional<std::string_view>{call_id}) {
      out.push_back(rec);
    }
  }
  return out;
}

void CloseChildCleanly(pike::EventLoop& loop, ProcDriver& procs,
                       HostChild& child) {
  if (child.op != 0U && !child.outcome.has_value()) {
    (void)procs.CloseStdin(child.op);
    (void)pike::test::PumpUntil(
        loop, [&] { return child.outcome.has_value(); }, 5s);
  }
}

void CheckSingleToolResult(const std::vector<Value>& completed,
                           const std::vector<Value>& persisted, bool success,
                           std::string_view effect) {
  REQUIRE(completed.size() == 1U);
  CHECK(completed[0].GetBool("success").value_or(!success) == success);
  const std::string got_effect{completed[0].GetString("effect").value_or("")};
  CAPTURE(got_effect);
  CHECK(got_effect == effect);
  REQUIRE(persisted.size() == 1U);
  CHECK(persisted[0].GetBool("success").value_or(!success) == success);
  const std::string persisted_effect{
      persisted[0].GetString("effect").value_or("")};
  CAPTURE(persisted_effect);
  CHECK(persisted_effect == effect);
}

// Real OpenAI HTTP requests carry uncertainty in the tool message content
// (the documented ContextPipeline unknown-effect note, pinned for tool_effect
// by ToolEffectHostTest; typed `effect` is pinned on Host Protocol records
// above).
void CheckNextModelToolMessage(const LoopbackModel& model, bool success,
                               bool expect_unknown) {
  const auto msg = model.FindToolMessage(kCallId);
  CAPTURE(model.post_bodies.size());
  REQUIRE(msg.has_value());
  const std::string content{msg->GetString("content").value_or("")};
  CAPTURE(content);
  CHECK(content.contains("may have taken effect") == expect_unknown);
  if (success) {
    CHECK_FALSE(content.starts_with("Error["));
  }
}

void WaitForToolReportAndRunFinished(pike::EventLoop& loop, HostChild& child) {
  CAPTURE(child.stderr_text);
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return (!FindToolCompleted(child.stdout_text, kCallId).empty() &&
                FindPatch(child.stdout_text, "run_finished").has_value()) ||
               child.outcome.has_value();
      },
      10s));
}

void VerifyNextModelCarriesToolResult(pike::EventLoop& loop, ProcDriver& procs,
                                      HostChild& child, LoopbackModel& model,
                                      bool success, bool expect_unknown) {
  SubmitPromptOk(loop, procs, child, "p2", "inspect current file bytes");
  CHECK(pike::test::PumpUntil(
      loop,
      [&] {
        return model.FindToolMessage(kCallId).has_value() ||
               child.outcome.has_value();
      },
      10s));
  CheckNextModelToolMessage(model, success, expect_unknown);
}

enum class PauseMode : std::uint8_t { kNone, kStaging, kRename };

// Shared real-program host fixture: `loop` outlives `srv` and `procs` (member
// declaration order), and `~HostScenario` closes and reaps the child cleanly.
struct HostScenario {
  IsolatedSafetyEnv env{};
  MutationVariant variant{};
  PauseMode pause_mode{PauseMode::kNone};
  std::string target{};
  std::string marker{};
  std::string arrived{};
  std::string release{};
  EventLoop loop{};
  LoopbackModel model{};
  LoopbackHttpServer srv;
  ProcDriver procs;
  HostChild child{};

  HostScenario(const MutationVariant& v, PauseMode pause,
               bool deny_fsync = false, std::string sync_subdir = "sync")
      : variant(v),
        pause_mode(pause),
        target(env.ws + "/target.txt"),
        marker(env.root.Path() + "/" + sync_subdir + "/marker"),
        arrived(env.root.Path() + "/" + sync_subdir + "/arrived"),
        release(env.root.Path() + "/" + sync_subdir + "/release"),
        srv(loop, [this](std::string_view req) { return model.Handle(req); }),
        procs(loop) {
    REQUIRE(TryWriteFile(target, kBeforeContent));
    model.first_tool_name = v.tool;
    model.first_tool_args = v.args_json;
    model.hang_after_first = true;
    REQUIRE(srv.ok());
    WriteProviderConfig(env, srv.BaseUrl());

    std::vector<std::string> launcher_args;
    if (pause_mode == PauseMode::kStaging || pause_mode == PauseMode::kRename) {
      const std::string sync_dir = env.root.Path() + "/" + sync_subdir;
      REQUIRE(std::filesystem::create_directories(sync_dir));
      launcher_args.push_back(pause_mode == PauseMode::kStaging
                                  ? "--pause-fchmod-after-file=" + marker
                                  : "--pause-rename-after-file=" + marker);
      launcher_args.insert(launcher_args.end(),
                           {"--pause-ordinal=1", "--arrived-file=" + arrived,
                            "--release-file=" + release});
    }
    if (deny_fsync) {
      launcher_args.push_back("--deny-fsync");
    }
    StartHostChild(procs, env, child, launcher_args, env.state + "/sessions");
    OpenInitializedSession(loop, procs, child);
  }

  ~HostScenario() { CloseChildCleanly(loop, procs, child); }

  HostScenario(const HostScenario&) = delete;
  HostScenario& operator=(const HostScenario&) = delete;
  HostScenario(HostScenario&&) = delete;
  HostScenario& operator=(HostScenario&&) = delete;

  void SubmitFirst(std::string_view prompt = "mutate target file") {
    if (pause_mode != PauseMode::kNone) {
      REQUIRE(TryWriteFile(marker, "go\n"));
    }
    SubmitPromptOk(loop, procs, child, "p1", prompt);
  }

  void WaitPaused() {
    CAPTURE(child.stderr_text);
    REQUIRE(pike::test::PumpUntil(
        loop, [&] { return FileExists(arrived) || child.outcome.has_value(); },
        10s));
    REQUIRE(FileExists(arrived));
  }

  void Interrupt() { InterruptRun(loop, procs, child); }

  void ReleasePause() { REQUIRE(TryWriteFile(release, "go\n")); }
};

void CheckPublicationConflict(HostScenario& s, std::string_view external) {
  s.model.hang_after_first = false;
  s.ReleasePause();
  WaitForToolReportAndRunFinished(s.loop, s.child);
  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  const auto snap = FetchSnapshot(s.loop, s.procs, s.child, "snap1");
  REQUIRE(snap.has_value());
  CheckSingleToolResult(completed, SnapshotToolResults(*snap, kCallId), false,
                        "definitely_no_effect");
  CHECK(ReadFileOrEmpty(s.target) == external);
  CHECK_FALSE(WorkspaceHasTempResidue(s.env.ws));
}

void RunVersionConflictCase(const MutationVariant& variant) {
  HostScenario s{variant, PauseMode::kStaging};
  struct stat before{};
  REQUIRE(::stat(s.target.c_str(), &before) == 0);
  s.SubmitFirst();
  s.WaitPaused();
  constexpr std::string_view external = "other-writer";
  REQUIRE(TryWriteFile(s.target, external));
  const timespec times[]{before.st_atim, before.st_mtim};
  REQUIRE(::utimensat(AT_FDCWD, s.target.c_str(), times, 0) == 0);
  struct stat changed{};
  REQUIRE(::stat(s.target.c_str(), &changed) == 0);
  REQUIRE(changed.st_ino == before.st_ino);
  REQUIRE(changed.st_size == before.st_size);
  REQUIRE(changed.st_mtim.tv_sec == before.st_mtim.tv_sec);
  REQUIRE(changed.st_mtim.tv_nsec == before.st_mtim.tv_nsec);
  REQUIRE((changed.st_ctim.tv_sec != before.st_ctim.tv_sec ||
           changed.st_ctim.tv_nsec != before.st_ctim.tv_nsec));
  CheckPublicationConflict(s, external);
}

void RunBeforeReplacementCase(const MutationVariant& variant) {
  CAPTURE(variant.tool);
  HostScenario s{variant, PauseMode::kStaging};
  s.SubmitFirst();
  s.WaitPaused();
  REQUIRE(ReadFileOrEmpty(s.target) == kBeforeContent);

  s.Interrupt();
  // Filesystem responds promptly once allowed: replacement must be skipped.
  s.ReleasePause();
  WaitForToolReportAndRunFinished(s.loop, s.child);
  PumpBriefly(s.loop, 200ms);

  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  const auto snap = FetchSnapshot(s.loop, s.procs, s.child, "snap1");
  REQUIRE(snap.has_value());
  CheckSingleToolResult(completed, SnapshotToolResults(*snap, kCallId),
                        /*success=*/false, "definitely_no_effect");
  CHECK(std::string{completed[0].GetString("error_code").value_or("")} ==
        std::string{"Cancelled"});
  CHECK(ReadFileOrEmpty(s.target) == kBeforeContent);
  CHECK_FALSE(WorkspaceHasTempResidue(s.env.ws));
  const auto finished = FindPatch(s.child.stdout_text, "run_finished");
  REQUIRE(finished.has_value());
  CHECK(finished->GetString("outcome") ==
        std::optional<std::string_view>{"aborted"});

  VerifyNextModelCarriesToolResult(s.loop, s.procs, s.child, s.model,
                                   /*success=*/false, /*expect_unknown=*/false);
}

void RunAtReplacementCase(const MutationVariant& variant) {
  CAPTURE(variant.tool);
  HostScenario s{variant, PauseMode::kRename, false, "sync-at-rename"};
  s.SubmitFirst();
  s.WaitPaused();
  REQUIRE(ReadFileOrEmpty(s.target) == kBeforeContent);

  s.Interrupt();
  // Replacement is paused in the test supervisor, but in flight: cancelling
  // must not report a definite outcome ahead of what rename will do.
  PumpBriefly(s.loop, 150ms);
  CHECK(FindToolCompleted(s.child.stdout_text, kCallId).empty());
  CHECK_FALSE(FindPatch(s.child.stdout_text, "run_finished").has_value());

  // Let the paused replacement complete within the bounded settle window.
  s.ReleasePause();
  WaitForToolReportAndRunFinished(s.loop, s.child);

  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  const auto snap = FetchSnapshot(s.loop, s.procs, s.child, "snap1");
  REQUIRE(snap.has_value());
  CheckSingleToolResult(completed, SnapshotToolResults(*snap, kCallId),
                        /*success=*/true, "took_effect");
  CHECK(ReadFileOrEmpty(s.target) == kAfterContent);
  CHECK_FALSE(WorkspaceHasTempResidue(s.env.ws));
  const auto finished = FindPatch(s.child.stdout_text, "run_finished");
  REQUIRE(finished.has_value());
  CHECK(finished->GetString("outcome") ==
        std::optional<std::string_view>{"aborted"});

  VerifyNextModelCarriesToolResult(s.loop, s.procs, s.child, s.model,
                                   /*success=*/true, /*expect_unknown=*/false);
}

void RunAfterPublicationCase(const MutationVariant& variant) {
  CAPTURE(variant.tool);
  HostScenario s{variant, PauseMode::kNone};
  s.SubmitFirst();

  CAPTURE(s.child.stderr_text);
  REQUIRE(pike::test::PumpUntil(
      s.loop,
      [&] {
        return !FindToolCompleted(s.child.stdout_text, kCallId).empty() ||
               s.child.outcome.has_value();
      },
      10s));
  REQUIRE(ReadFileOrEmpty(s.target) == kAfterContent);
  // Ensure run 1's next Inference Request (carrying the tool result) has
  // actually left Pike and is held open by the loopback server.
  REQUIRE(pike::test::PumpUntil(
      s.loop,
      [&] {
        return s.model.post_bodies.size() >= 2U || s.child.outcome.has_value();
      },
      10s));

  s.Interrupt();
  REQUIRE(pike::test::PumpUntil(
      s.loop,
      [&] {
        return FindPatch(s.child.stdout_text, "run_finished").has_value() ||
               s.child.outcome.has_value();
      },
      10s));

  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  const auto snap = FetchSnapshot(s.loop, s.procs, s.child, "snap1");
  REQUIRE(snap.has_value());
  CheckSingleToolResult(completed, SnapshotToolResults(*snap, kCallId),
                        /*success=*/true, "took_effect");
  CHECK(ReadFileOrEmpty(s.target) == kAfterContent);
  const auto finished = FindPatch(s.child.stdout_text, "run_finished");
  REQUIRE(finished.has_value());
  CHECK(finished->GetString("outcome") ==
        std::optional<std::string_view>{"aborted"});

  CheckNextModelToolMessage(s.model, /*success=*/true,
                            /*expect_unknown=*/false);
}

void RunStuckAtReplacementCase(const MutationVariant& variant) {
  CAPTURE(variant.tool);
  HostScenario s{variant, PauseMode::kRename, false, "sync-stuck"};
  s.SubmitFirst();
  s.WaitPaused();

  s.Interrupt();
  const auto after_ack = EventLoop::Now();
  // Keep the paused rename stuck in the test supervisor across the bounded
  // settle window; do not release it yet.
  REQUIRE(pike::test::PumpUntil(
      s.loop,
      [&] {
        return !FindToolCompleted(s.child.stdout_text, kCallId).empty() ||
               s.child.outcome.has_value();
      },
      10s));
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              EventLoop::Now() - after_ack)
                              .count();
  CAPTURE(elapsed_ms);

  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  REQUIRE_FALSE(completed.empty());
  CHECK(elapsed_ms >= 1500);
  CHECK(ReadFileOrEmpty(s.target) == kBeforeContent);
  CHECK(completed[0].GetBool("success") == std::optional<bool>{false});
  CHECK(completed[0].GetString("effect") ==
        std::optional<std::string_view>{"unknown"});
  CHECK(std::string{completed[0].GetString("error_code").value_or("")} !=
        std::string{"Cancelled"});

  REQUIRE(pike::test::PumpUntil(
      s.loop,
      [&] {
        return FindPatch(s.child.stdout_text, "run_finished").has_value() ||
               s.child.outcome.has_value();
      },
      5s));
  const auto finished = FindPatch(s.child.stdout_text, "run_finished");
  REQUIRE(finished.has_value());
  CHECK(finished->GetString("outcome") ==
        std::optional<std::string_view>{"aborted"});

  // Late completion after the unknown report: the write really does land
  // on disk afterwards, so reporting definite no effect earlier would lie.
  s.ReleasePause();
  REQUIRE(pike::test::PumpUntil(
      s.loop, [&] { return ReadFileOrEmpty(s.target) == kAfterContent; }, 5s));
  PumpBriefly(s.loop, 200ms);

  const auto completed_after_late =
      FindToolCompleted(s.child.stdout_text, kCallId);
  CHECK(completed_after_late.size() == 1U);
  const auto snap = FetchSnapshot(s.loop, s.procs, s.child, "snap1");
  REQUIRE(snap.has_value());
  CheckSingleToolResult(completed_after_late,
                        SnapshotToolResults(*snap, kCallId),
                        /*success=*/false, "unknown");

  s.model.hang_after_first = false;
  VerifyNextModelCarriesToolResult(s.loop, s.procs, s.child, s.model,
                                   /*success=*/false, /*expect_unknown=*/true);
}

void RunOrdinaryWriteWithoutFsyncCase(const MutationVariant& variant) {
  CAPTURE(variant.tool);
  HostScenario s{variant, PauseMode::kNone, /*deny_fsync=*/true};
  s.SubmitFirst();

  CAPTURE(s.child.stderr_text);
  REQUIRE(pike::test::PumpUntil(
      s.loop,
      [&] {
        return !FindToolCompleted(s.child.stdout_text, kCallId).empty() ||
               s.child.outcome.has_value();
      },
      10s));

  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  REQUIRE(completed.size() == 1U);
  CHECK(completed[0].GetBool("success") == std::optional<bool>{true});
  CHECK(completed[0].GetString("effect") ==
        std::optional<std::string_view>{"took_effect"});
  CHECK(ReadFileOrEmpty(s.target) == kAfterContent);
  CHECK_FALSE(WorkspaceHasTempResidue(s.env.ws));
}

void UseEditManyScript(HostScenario& s) {
  const std::string a_path = s.env.ws + "/a.txt";
  const std::string b_path = s.env.ws + "/b.txt";
  REQUIRE(TryWriteFile(a_path, "before-a\n"));
  REQUIRE(TryWriteFile(b_path, "before-b\n"));

  pike::json::Writer script;
  script.BeginObject();
  script.Field(
      "code",
      std::string{
          "return await tools.edit_many({files:[{path:'a.txt',"
          "content:'after-a\\n'},{path:'b.txt',content:'after-b\\n'}]});"});
  script.EndObject();
  s.model.first_tool_name = "codemode";
  s.model.first_tool_args = script.Finish();
}

void RunEditManyBeforePublicationCase() {
  HostScenario s{WriteVariant(), PauseMode::kStaging, false, "sync-em-before"};
  UseEditManyScript(s);
  s.SubmitFirst("edit both files");
  s.WaitPaused();

  s.Interrupt();
  s.ReleasePause();
  WaitForToolReportAndRunFinished(s.loop, s.child);
  PumpBriefly(s.loop, 300ms);

  const std::string a_path = s.env.ws + "/a.txt";
  const std::string b_path = s.env.ws + "/b.txt";
  CHECK(ReadFileOrEmpty(a_path) == "before-a\n");
  CHECK(ReadFileOrEmpty(b_path) == "before-b\n");
  CHECK_FALSE(WorkspaceHasTempResidue(s.env.ws));
  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  REQUIRE(completed.size() == 1U);
  CHECK(completed[0].GetBool("success") == std::optional<bool>{false});
  CHECK(completed[0].GetString("effect") !=
        std::optional<std::string_view>{"took_effect"});
}

void RunEditManyAfterFirstPublishedCase() {
  HostScenario s{WriteVariant(), PauseMode::kRename, false, "sync-em-after1"};
  UseEditManyScript(s);
  s.SubmitFirst("edit both files");
  s.WaitPaused();

  s.Interrupt();
  s.ReleasePause();
  const std::string a_path = s.env.ws + "/a.txt";
  const std::string b_path = s.env.ws + "/b.txt";
  // First rename completes; worker must observe cancellation before staging
  // or replacing b.txt even if script teardown detached its coroutine.
  REQUIRE(pike::test::PumpUntil(
      s.loop, [&] { return ReadFileOrEmpty(a_path) == "after-a\n"; }, 5s));
  PumpBriefly(s.loop, 300ms);

  CAPTURE(s.child.stderr_text);
  CHECK(ReadFileOrEmpty(a_path) == "after-a\n");
  CHECK(ReadFileOrEmpty(b_path) == "before-b\n");
  CHECK_FALSE(WorkspaceHasTempResidue(s.env.ws));
  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  REQUIRE(completed.size() == 1U);
  CHECK(completed[0].GetBool("success") == std::optional<bool>{false});
  CHECK(completed[0].GetString("effect") !=
        std::optional<std::string_view>{"definitely_no_effect"});
}

}  // namespace workspace_write_cancellation_test

TEST_CASE("Workspace file version changes during staging prevent replacement") {
  using namespace workspace_write_cancellation_test;
  SUBCASE("write") { RunVersionConflictCase(WriteVariant()); }
  SUBCASE("edit") { RunVersionConflictCase(EditVariant()); }
}

TEST_CASE("edit_many stops at a changed version after a partial publication") {
  using namespace workspace_write_cancellation_test;
  HostScenario s{WriteVariant(), PauseMode::kRename};
  UseEditManyScript(s);
  s.model.hang_after_first = false;
  s.SubmitFirst();
  s.WaitPaused();
  const std::string second = s.env.ws + "/b.txt";
  REQUIRE(TryWriteFile(second, "external changes"));
  s.ReleasePause();
  WaitForToolReportAndRunFinished(s.loop, s.child);
  const auto completed = FindToolCompleted(s.child.stdout_text, kCallId);
  REQUIRE(completed.size() == 1U);
  CHECK(completed[0].GetBool("success") == false);
  CHECK(completed[0].GetString("effect") == "took_effect");
  const auto content = completed[0].GetString("content").value_or("");
  CHECK(content.contains("written: a.txt"));
  CHECK(content.contains("unwritten: b.txt"));
  CHECK(ReadFileOrEmpty(s.env.ws + "/a.txt") == "after-a\n");
  CHECK(ReadFileOrEmpty(second) == "external changes");
  CHECK_FALSE(WorkspaceHasTempResidue(s.env.ws));
}

TEST_CASE("Workspace creation refuses a file appearing at atomic publication") {
  using namespace workspace_write_cancellation_test;
  HostScenario s{WriteVariant(), PauseMode::kRename};
  REQUIRE(::unlink(s.target.c_str()) == 0);
  s.SubmitFirst();
  s.WaitPaused();
  REQUIRE_FALSE(FileExists(s.target));
  REQUIRE(TryWriteFile(s.target, "created first"));
  CheckPublicationConflict(s, "created first");
}

TEST_CASE(
    "Workspace write cancellation before replacement cleans up and reports no "
    "effect") {
  using namespace workspace_write_cancellation_test;
  SUBCASE("write") { RunBeforeReplacementCase(WriteVariant()); }
  SUBCASE("edit") { RunBeforeReplacementCase(EditVariant()); }
}

TEST_CASE(
    "Workspace write cancellation at replacement reports the published write") {
  using namespace workspace_write_cancellation_test;
  SUBCASE("write") { RunAtReplacementCase(WriteVariant()); }
  SUBCASE("edit") { RunAtReplacementCase(EditVariant()); }
}

TEST_CASE("Interrupt after workspace publication keeps the reported write") {
  using namespace workspace_write_cancellation_test;
  SUBCASE("write") { RunAfterPublicationCase(WriteVariant()); }
  SUBCASE("edit") { RunAfterPublicationCase(EditVariant()); }
}

TEST_CASE(
    "Workspace write stuck at replacement reports unknown after a bounded "
    "wait") {
  using namespace workspace_write_cancellation_test;
  SUBCASE("write") { RunStuckAtReplacementCase(WriteVariant()); }
  SUBCASE("edit") { RunStuckAtReplacementCase(EditVariant()); }
}

TEST_CASE(
    "Host names an unsettled write when the shared exit deadline expires") {
  using namespace workspace_write_cancellation_test;
  HostScenario s{WriteVariant(), PauseMode::kRename};
  s.SubmitFirst();
  s.WaitPaused();
  REQUIRE(s.procs.CloseStdin(s.child.op).has_value());
  REQUIRE(pike::test::PumpUntil(
      s.loop, [&] { return s.child.outcome.has_value(); }, 5s));
  CAPTURE(s.child.stderr_text);
  CHECK(s.child.stderr_text.find("Unknown") != std::string::npos);
  CHECK(s.child.stderr_text.find("target.txt") != std::string::npos);
  CHECK(ReadFileOrEmpty(s.target) == kBeforeContent);
}

TEST_CASE("Ordinary workspace writes do not fsync before replacement") {
  using namespace workspace_write_cancellation_test;
  if constexpr (!kDenyFsyncSupported) {
    MESSAGE("--deny-fsync is only supported on Linux x86_64/aarch64");
  } else {
    SUBCASE("write") { RunOrdinaryWriteWithoutFsyncCase(WriteVariant()); }
    SUBCASE("edit") { RunOrdinaryWriteWithoutFsyncCase(EditVariant()); }
  }
}

TEST_CASE("Interrupted script edit_many stops replacing later files") {
  using namespace workspace_write_cancellation_test;
  SUBCASE("before first file replacement") {
    RunEditManyBeforePublicationCase();
  }
  SUBCASE("after first file published") {
    RunEditManyAfterFirstPublishedCase();
  }
}
