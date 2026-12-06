#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/support/ProcDriver.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using namespace pike::test::sse;

testing::HttpResponseScript DaemonTextResponse(std::string_view text) {
  return StreamBuilder{}
      .AnthropicMessageStart(17)
      .AnthropicText(0, text)
      .Event("content_block_stop", R"({"type":"content_block_stop","index":0})")
      .AnthropicMessageDelta("end_turn", 9)
      .AnthropicMessageStop()
      .Response();
}

}  // namespace

TEST_CASE("Daemon CLI parsing and --warm-cache validation") {
  const auto parsed = ParsePikeCli(
      std::vector<std::string_view>{"pike", "daemon", "status", "--json"});
  REQUIRE(parsed.has_value());
  CHECK(parsed->action == CliAction::kDaemon);
  CHECK(parsed->daemon_args == std::vector<std::string>{"status", "--json"});

  const auto with_agent_dir = ParsePikeCli(std::vector<std::string_view>{
      "pike", "--agent-dir", "/tmp/custom-agent", "daemon", "start"});
  REQUIRE(with_agent_dir.has_value());
  CHECK(with_agent_dir->action == CliAction::kDaemon);
  CHECK(with_agent_dir->agent_dir == "/tmp/custom-agent");
  CHECK(with_agent_dir->daemon_args == std::vector<std::string>{"start"});

  const auto warm_ok = ParsePikeCli(std::vector<std::string_view>{
      "pike", "--mode", "agents", "--warm-cache"});
  REQUIRE(warm_ok.has_value());
  CHECK(warm_ok->action == CliAction::kAgents);
  CHECK(warm_ok->agent_warm_prefix_cache);

  const auto warm_bad =
      ParsePikeCli(std::vector<std::string_view>{"pike", "--warm-cache"});
  CheckErr(warm_bad, ErrorCode::kInvalidArgument);
}

TEST_CASE("DaemonServer: lifecycle, duplicate detection, and stale socket") {
  TempDir dir;
  EventLoop loop;
  const std::string sock = dir.Path() + "/pike.sock";

  // Pre-seed a stale file at the socket path and ensure Start() recovers it.
  REQUIRE(TryWriteFile(sock, "stale"));

  DaemonServer server{loop, {.socket_path = sock}};
  REQUIRE(server.Start().has_value());
  CHECK(server.IsRunning());
  CHECK(server.SocketPath() == sock);
  CHECK(server.CurrentStats().active_sessions == 0U);
  CHECK(server.CurrentStats().connected_clients == 0U);

  // Starting a second daemon on the same active socket must fail cleanly.
  DaemonServer duplicate{loop, {.socket_path = sock}};
  CheckErr(duplicate.Start(), ErrorCode::kAlreadyExists);

  server.Stop();
  CHECK_FALSE(server.IsRunning());
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(sock, ec));
}

TEST_CASE("Daemon E2E: start, status, warm multi-turn exec, sessions, stop") {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::size_t llm_requests = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        ++llm_requests;
        if (req.find("second-turn") != std::string_view::npos) {
          // Verify warm session preserved turn 1 context in turn 2 request.
          const bool has_turn_1 =
              req.find("first-turn") != std::string_view::npos;
          return DaemonTextResponse(has_turn_1 ? "daemon-turn-2-warm"
                                               : "missing-turn-1");
        }
        return DaemonTextResponse("daemon-turn-1-ok");
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000}]}}})");

  const std::string sock = cli.Root() + "/daemon.sock";
  ProcDriver procs{loop};
  bool daemon_exited = false;
  int daemon_exit_code = -1;
  std::string daemon_stderr;
  ProcDriver::SpawnConfig spawn_cfg{};
  spawn_cfg.working_directory = cli.Root();
  for (const std::string& kv : cli.Env()) {
    const auto eq = kv.find('=');
    if (eq != std::string::npos) {
      spawn_cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
  }
  spawn_cfg.retain_output = false;
  auto spawned = procs.Spawn(
      {PikeBin(), "daemon", "start", "--socket", sock, "--provider", "local",
       "--model", "local/one", "--offline", "--no-mcp", "--no-tools",
       "--no-context-files", "--no-skills", "--no-prompt-templates",
       "--no-themes"},
      std::move(spawn_cfg),
      [&](ProcDriver::Stream stream, std::string_view data) {
        if (stream == ProcDriver::Stream::kStderr) {
          daemon_stderr.append(data);
        }
      },
      [&](OpId, const ProcDriver::Outcome& outcome) {
        daemon_exited = true;
        daemon_exit_code = outcome.exit_code;
      });
  REQUIRE(spawned.has_value());

  // Wait for the daemon socket to appear on disk.
  const auto ready_deadline = EventLoop::Now() + 5s;
  std::error_code ec;
  while (!std::filesystem::exists(sock, ec) && !daemon_exited &&
         EventLoop::Now() < ready_deadline) {
    REQUIRE(PumpLoopFor(loop, 15ms, 1s).has_value());
  }
  REQUIRE_FALSE(daemon_exited);
  REQUIRE(std::filesystem::exists(sock, ec));

  // 1. Status ping
  const auto st =
      RunPikeOnLoop(loop, {"daemon", "status", "--socket", sock, "--json"},
                    cli.Env(), cli.Root());
  CHECK(st.exit_code == 0);
  const auto st_json = ParseJson(st.stdout_text);
  CHECK(st_json.GetBool("success") == true);
  CHECK(JsonPath(st_json, "data").GetUint64("sessions") == 0U);

  // 2. First turn on named warm session `work-1`
  const auto run1 = RunPikeOnLoop(loop,
                                  {"daemon", "exec", "--socket", sock, "--key",
                                   "work-1", "--json", "first-turn"},
                                  cli.Env(), cli.Root());
  CHECK(run1.exit_code == 0);
  const auto r1_json = ParseJson(run1.stdout_text);
  CHECK(r1_json.GetBool("success") == true);
  CHECK(JsonPath(r1_json, "data").GetString("status") == "completed");
  CHECK(JsonPath(r1_json, "data").GetString("text") == "daemon-turn-1-ok");
  const auto sid1 = JsonPath(r1_json, "data").GetString("session_id");
  REQUIRE(sid1.has_value());
  CHECK_FALSE(sid1->empty());

  // 3. Second turn reuses warm session `work-1` with preserved conversation
  const auto run2 = RunPikeOnLoop(loop,
                                  {"daemon", "exec", "--socket", sock, "--key",
                                   "work-1", "--json", "second-turn"},
                                  cli.Env(), cli.Root());
  CHECK(run2.exit_code == 0);
  const auto r2_json = ParseJson(run2.stdout_text);
  CHECK(r2_json.GetBool("success") == true);
  CHECK(JsonPath(r2_json, "data").GetString("text") == "daemon-turn-2-warm");
  CHECK(JsonPath(r2_json, "data").GetString("session_id") == *sid1);

  // 4. List active warm sessions
  const auto ls =
      RunPikeOnLoop(loop, {"daemon", "sessions", "--socket", sock, "--json"},
                    cli.Env(), cli.Root());
  CHECK(ls.exit_code == 0);
  const auto ls_json = ParseJson(ls.stdout_text);
  const auto& sess_arr =
      RequireArray(JsonPath(ls_json, "data"), "sessions", 1U);
  CHECK(sess_arr[0].GetString("key") == "work-1");
  CHECK(sess_arr[0].GetString("session_id") == *sid1);

  // 5. Ephemeral exec (no --key) cleans itself up
  const auto eph = RunPikeOnLoop(
      loop, {"daemon", "exec", "--socket", sock, "ephemeral-turn"}, cli.Env(),
      cli.Root());
  CHECK(eph.exit_code == 0);
  CHECK(eph.stdout_text.find("daemon-turn-1-ok") != std::string::npos);

  const auto st2 =
      RunPikeOnLoop(loop, {"daemon", "status", "--socket", sock, "--json"},
                    cli.Env(), cli.Root());
  CHECK(st2.exit_code == 0);
  CHECK(JsonPath(ParseJson(st2.stdout_text), "data").GetUint64("sessions") ==
        1U);

  // 6. Clean daemon stop + socket unlink
  const auto stop = RunPikeOnLoop(loop, {"daemon", "stop", "--socket", sock},
                                  cli.Env(), cli.Root());
  CHECK(stop.exit_code == 0);
  REQUIRE(loop.RunUntil(*spawned, EventLoop::Now() + 5s).has_value());
  CHECK(daemon_exited);
  CHECK(daemon_exit_code == 0);
  CHECK(daemon_stderr.empty());
  CHECK(llm_requests == 3U);
  CHECK_FALSE(std::filesystem::exists(sock, ec));
}
