#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using namespace pike::test::sse;

testing::HttpResponseScript DaemonTextResponse(
    std::string_view text, std::string_view stop_reason = "end_turn") {
  return StreamBuilder{}
      .AnthropicMessageStart(17)
      .AnthropicText(0, text)
      .Event("content_block_stop", R"({"type":"content_block_stop","index":0})")
      .AnthropicMessageDelta(stop_reason, 9)
      .AnthropicMessageStop()
      .Response();
}

// Sends one NDJSON line over AF_UNIX on `loop` (so LoopbackHttpServer keeps
// pumping) and reads all NDJSON lines until a `type == "response"` line
// arrives.
std::vector<std::string> SendDaemonStreamingRequestOnLoop(
    EventLoop& loop, std::string_view sock_path,
    std::string_view request_json) {
  UniqueFd fd{::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  REQUIRE(fd.Valid());
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  REQUIRE(sock_path.size() < sizeof(addr.sun_path));
  std::memcpy(addr.sun_path, sock_path.data(), sock_path.size());
  const int rc = ::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                           sizeof(addr));
  REQUIRE((rc == 0 || errno == EINPROGRESS));
  std::string out = std::string{request_json} + "\n";
  std::string in_buf;
  std::vector<std::string> collected;
  const OpId done = loop.CreateOp();
  REQUIRE(
      loop.RegisterFd(
              fd.Get(), EPOLLIN | EPOLLOUT | EPOLLRDHUP,
              [&](std::uint32_t ev) {
                if ((ev & EPOLLOUT) != 0U && !out.empty()) {
                  const ssize_t n = ::write(fd.Get(), out.data(), out.size());
                  if (n > 0) out.erase(0, static_cast<std::size_t>(n));
                  if (out.empty()) {
                    (void)loop.ModifyFd(fd.Get(), EPOLLIN | EPOLLRDHUP);
                  }
                }
                if ((ev & EPOLLIN) != 0U) {
                  char buf[4096];
                  for (;;) {
                    const ssize_t n = ::read(fd.Get(), buf, sizeof(buf));
                    if (n > 0) {
                      in_buf.append(buf, static_cast<std::size_t>(n));
                      std::size_t nl = 0;
                      while ((nl = in_buf.find('\n')) != std::string::npos) {
                        std::string line = in_buf.substr(0, nl);
                        in_buf.erase(0, nl + 1);
                        if (line.empty()) continue;
                        collected.push_back(line);
                        if (ParseJson(line).GetString("type") == "response") {
                          loop.Complete(done);
                          return;
                        }
                      }
                      continue;
                    }
                    if (n == 0) {
                      loop.Complete(done);
                      return;
                    }
                    break;
                  }
                }
                if ((ev & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0U &&
                    !loop.IsComplete(done)) {
                  loop.Complete(done);
                }
              })
          .has_value());
  REQUIRE(loop.RunUntil(done, EventLoop::Now() + 10s).has_value());
  (void)loop.RemoveFd(fd.Get());
  return collected;
}

struct RunningTestDaemon {
  EventLoop& loop;
  ProcDriver procs;
  std::string sock{};
  OpId op{0};
  bool exited{false};
  int exit_code{-1};
  std::string stderr_text{};

  RunningTestDaemon(EventLoop& l, const IsolatedCliEnv& cli,
                    std::vector<std::string> extra_args = {})
      : loop(l), procs(l), sock(cli.Root() + "/daemon.sock") {
    ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = cli.Root();
    for (const std::string& kv : cli.Env()) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }
    cfg.retain_output = false;
    std::vector<std::string> argv{PikeBin(),  "daemon", "start",
                                  "--socket", sock,     "--offline"};
    argv.insert(argv.end(), extra_args.begin(), extra_args.end());
    auto spawned = procs.Spawn(
        std::move(argv), std::move(cfg),
        [this](ProcDriver::Stream stream, std::string_view data) {
          if (stream == ProcDriver::Stream::kStderr) {
            stderr_text.append(data);
          }
        },
        [this](OpId, const ProcDriver::Outcome& outcome) {
          exited = true;
          exit_code = outcome.exit_code;
        });
    REQUIRE(spawned.has_value());
    op = *spawned;
    const auto deadline = EventLoop::Now() + 5s;
    std::error_code ec;
    while (!std::filesystem::exists(sock, ec) && !exited &&
           EventLoop::Now() < deadline) {
      REQUIRE(PumpLoopFor(loop, 15ms, 1s).has_value());
    }
    REQUIRE_FALSE(exited);
    REQUIRE(std::filesystem::exists(sock, ec));
  }

  void Stop(const IsolatedCliEnv& cli) {
    if (exited) return;
    const auto stop = RunPikeOnLoop(loop, {"daemon", "stop", "--socket", sock},
                                    cli.Env(), cli.Root());
    CHECK(stop.exit_code == 0);
    REQUIRE(loop.RunUntil(op, EventLoop::Now() + 5s).has_value());
    CHECK(exited);
    CHECK(exit_code == 0);
  }

  ~RunningTestDaemon() {
    if (!exited) {
      (void)procs.CancelAll();
      (void)loop.RunUntil(op, EventLoop::Now() + 2s);
    }
  }
};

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

TEST_CASE("Daemon start CLI parsing: --idle-ttl and --max-sessions") {
  // Top-level ParsePikeCli forwards `daemon start` governance flags verbatim.
  const auto cli_ok = ParsePikeCli(std::vector<std::string_view>{
      "pike", "daemon", "start", "--idle-ttl", "45s", "--max-sessions", "8"});
  REQUIRE(cli_ok.has_value());
  CHECK(cli_ok->action == CliAction::kDaemon);
  CHECK(cli_ok->daemon_args == std::vector<std::string>{"start", "--idle-ttl",
                                                        "45s", "--max-sessions",
                                                        "8"});

  // Defaults: 30m idle TTL and 16 max sessions.
  const auto defaults = ParseDaemonStartArgs({});
  REQUIRE(defaults.has_value());
  CHECK_FALSE(defaults->help_requested);
  CHECK(defaults->options.idle_ttl == std::chrono::minutes{30});
  CHECK(defaults->options.max_sessions == 16U);

  // Help mentions governance flags.
  CheckHas(FormatDaemonHelp(), "--idle-ttl");
  CheckHas(FormatDaemonHelp(), "--max-sessions");

  // Valid durations and zero disabling TTL.
  struct TtlCase {
    std::string_view raw;
    std::chrono::milliseconds expected;
  };
  for (const TtlCase& tc : std::vector<TtlCase>{
           {"0", 0ms},
           {"0ms", 0ms},
           {"0s", 0ms},
           {"0m", 0ms},
           {"0h", 0ms},
           {"250ms", 250ms},
           {"5s", 5000ms},
           {"30m", 1'800'000ms},
           {"2h", 7'200'000ms},
           {"1m30s", 90'000ms},
           {"1h2m3s4ms", 3'723'004ms},
       }) {
    CAPTURE(tc.raw);
    const std::vector<std::string_view> args{"--idle-ttl", tc.raw};
    const auto parsed = ParseDaemonStartArgs(args);
    REQUIRE(parsed.has_value());
    CHECK(parsed->options.idle_ttl == tc.expected);
  }

  // Equals-form flags and positive --max-sessions.
  {
    const std::vector<std::string_view> args{"--idle-ttl=15s",
                                             "--max-sessions=1"};
    const auto parsed = ParseDaemonStartArgs(args);
    REQUIRE(parsed.has_value());
    CHECK(parsed->options.idle_ttl == 15000ms);
    CHECK(parsed->options.max_sessions == 1U);
  }
  {
    const std::vector<std::string_view> args{"--max-sessions", "64"};
    const auto parsed = ParseDaemonStartArgs(args);
    REQUIRE(parsed.has_value());
    CHECK(parsed->options.max_sessions == 64U);
  }

  // Malformed --idle-ttl values must be rejected.
  for (const std::string_view bad : std::vector<std::string_view>{
           "",
           "-1s",
           "-0",
           "+5s",
           "30",
           "10m5",
           "5d",
           "5sec",
           "ms",
           "1.5s",
           "abc",
           " 10s",
           "10s ",
           "99999999999999999999h",
       }) {
    CAPTURE(bad);
    const std::vector<std::string_view> args{"--idle-ttl", bad};
    CheckErr(ParseDaemonStartArgs(args), ErrorCode::kInvalidArgument);
  }

  // Missing value for --idle-ttl / --max-sessions.
  CheckErr(ParseDaemonStartArgs(std::vector<std::string_view>{"--idle-ttl"}),
           ErrorCode::kInvalidArgument);
  CheckErr(
      ParseDaemonStartArgs(std::vector<std::string_view>{"--max-sessions"}),
      ErrorCode::kInvalidArgument);

  // Zero, negative, and malformed --max-sessions values must be rejected.
  for (const std::string_view bad : std::vector<std::string_view>{
           "",
           "0",
           "-1",
           "+4",
           "1.5",
           "16x",
           "abc",
           " 4",
           "4 ",
           "99999999999999999999999999",
       }) {
    CAPTURE(bad);
    const std::vector<std::string_view> args{"--max-sessions", bad};
    CheckErr(ParseDaemonStartArgs(args), ErrorCode::kInvalidArgument);
  }

  // DaemonServer::Start also rejects invalid programmatic options.
  {
    TempDir dir;
    EventLoop loop;
    DaemonServer bad_ttl{
        loop, {.socket_path = dir.Path() + "/a.sock", .idle_ttl = -1ms}};
    CheckErr(bad_ttl.Start(), ErrorCode::kInvalidArgument);

    DaemonServer bad_cap{
        loop, {.socket_path = dir.Path() + "/b.sock", .max_sessions = 0U}};
    CheckErr(bad_cap.Start(), ErrorCode::kInvalidArgument);
  }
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

TEST_CASE(
    "DaemonServer: in-process idle TTL sweep, LRU cap, and armed-timer "
    "teardown") {
  IsolatedCliEnv cli;
  ScopedEnv cfg_env{"PIKE_CONFIG_DIR", cli.ConfigDir()};
  ScopedEnv data_env{"PIKE_DATA_DIR", cli.DataDir()};
  ScopedEnv state_env{"PIKE_STATE_DIR", cli.StateDir()};
  cli.WriteConfig(R"({"providers":{}})");

  EventLoop loop;
  const std::string sock = cli.Root() + "/inproc.sock";
  DaemonServer::Options opts{};
  opts.socket_path = sock;
  opts.idle_ttl = 150ms;
  opts.max_sessions = 2U;
  opts.runtime.spec.offline = true;
  opts.runtime.spec.no_tools = true;
  opts.runtime.spec.no_mcp = true;
  opts.runtime.spec.config_dir = cli.ConfigDir();
  opts.runtime.spec.no_context_files = true;
  opts.runtime.spec.no_skills = true;
  opts.runtime.spec.no_prompt_templates = true;
  opts.runtime.spec.no_themes = true;

  DaemonServer server{loop, std::move(opts)};
  REQUIRE(server.Start().has_value());

  auto open_key = [&](std::string_view key) {
    json::Writer w;
    w.BeginObject();
    w.Field("id", "open");
    w.Field("type", "daemon_open_session");
    w.Field("key", key);
    w.BeginObject("session_spec");
    w.Field("session_mode", "in_memory");
    w.Field("cwd", cli.Root());
    w.EndObject();
    w.EndObject();
    const auto lines = SendDaemonStreamingRequestOnLoop(loop, sock, w.Finish());
    REQUIRE(lines.size() == 1U);
    return ParseJson(lines[0]);
  };

  // Fill cap=2, refresh s1, then open s3 -> evicts s2 (LRU).
  CHECK(open_key("s1").GetBool("success") == true);
  CHECK(open_key("s2").GetBool("success") == true);
  CHECK(open_key("s1").GetBool("success") == true);
  CHECK(open_key("s3").GetBool("success") == true);
  CHECK(server.CurrentStats().active_sessions == 2U);

  const auto ls = SendDaemonStreamingRequestOnLoop(
      loop, sock, R"({"id":"ls","type":"daemon_list_sessions"})");
  REQUIRE(ls.size() == 1U);
  const auto ls_doc = ParseJson(ls[0]);
  const auto& arr = RequireArray(JsonPath(ls_doc, "data"), "sessions", 2U);
  std::vector<std::string> keys;
  for (const auto& item : arr) {
    keys.emplace_back(item.GetString("key").value_or(""));
  }
  CHECK(std::ranges::find(keys, "s1") != keys.end());
  CHECK(std::ranges::find(keys, "s3") != keys.end());
  CHECK(std::ranges::find(keys, "s2") == keys.end());

  // Wait for idle TTL sweep to reap both sessions cleanly.
  REQUIRE(PumpUntil(
      loop, [&] { return server.CurrentStats().active_sessions == 0U; },
      3000ms));

  // Open a session so idle_sweep_timer is armed, then destroy server directly
  // (exercises RAII timer + session teardown under ASan/UBSan).
  CHECK(open_key("s-teardown").GetBool("success") == true);
  CHECK(server.CurrentStats().active_sessions == 1U);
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

  // 1. Status ping (and verify resolved agent_dir via SendDaemonRequest)
  const auto st =
      RunPikeOnLoop(loop, {"daemon", "status", "--socket", sock, "--json"},
                    cli.Env(), cli.Root());
  CHECK(st.exit_code == 0);
  const auto st_json = ParseJson(st.stdout_text);
  CHECK(st_json.GetBool("success") == true);
  CHECK(JsonPath(st_json, "data").GetUint64("sessions") == 0U);
  const std::string expected_agent_dir =
      pike::config::CanonicalizePath(cli.ConfigDir());
  CHECK(JsonPath(st_json, "data").GetString("agent_dir") == expected_agent_dir);

  const auto ping_raw =
      SendDaemonRequest(sock, R"({"id":"ping-1","type":"daemon_ping"})", 5000);
  REQUIRE(ping_raw.has_value());
  const auto ping_json = ParseJson(*ping_raw);
  CHECK(ping_json.GetBool("success") == true);
  CHECK(JsonPath(ping_json, "data").GetString("agent_dir") ==
        expected_agent_dir);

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

TEST_CASE(
    "DaemonServer: extended daemon_run multi-prompt, images, streaming, and "
    "finish_reason") {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> seen_requests;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        seen_requests.emplace_back(req);
        if (req.find("truncate-me") != std::string_view::npos) {
          return DaemonTextResponse("cut-short", "max_tokens");
        }
        if (req.find("second-prompt") != std::string_view::npos) {
          return DaemonTextResponse("reply-two");
        }
        return DaemonTextResponse("reply-one");
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000,"input_modalities":["text","image"]}]}}})");

  RunningTestDaemon daemon{
      loop,
      cli,
      {"--provider", "local", "--model", "local/one", "--no-mcp", "--no-tools",
       "--no-context-files", "--no-skills", "--no-prompt-templates",
       "--no-themes"}};

  // 1. Multi-prompt + @image attachment + stream_events: true.
  const std::string png = Make2x2Png();
  const std::string png_b64 = Base64Encode(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(png.data()), png.size()));

  json::Writer req1;
  req1.BeginObject();
  req1.Field("id", "r1");
  req1.Field("type", "daemon_run");
  req1.Field("stream_events", true);
  req1.StrArrayField("prompts",
                     std::vector<std::string>{"first-prompt", "second-prompt"});
  req1.BeginArray("attachments");
  req1.BeginObject();
  req1.Field("data", png_b64);
  req1.Field("mime_type", "image/png");
  req1.Field("filename", "sample.png");
  req1.EndObject();
  req1.EndArray();
  req1.BeginObject("session_spec");
  req1.Field("cwd", cli.Root());
  req1.Field("session_mode", "in_memory");
  req1.EndObject();
  req1.EndObject();

  const auto lines =
      SendDaemonStreamingRequestOnLoop(loop, daemon.sock, req1.Finish());

  REQUIRE(lines.size() >= 4U);
  const auto final_resp = ParseJson(lines.back());
  CHECK(final_resp.GetString("type") == "response");
  CHECK(final_resp.GetBool("success") == true);
  CHECK(JsonPath(final_resp, "data").GetString("status") == "completed");
  CHECK(JsonPath(final_resp, "data").GetString("finish_reason") == "stop");
  CHECK(JsonPath(final_resp, "data").GetString("text") == "reply-two");
  CHECK(JsonPath(final_resp, "data").GetUint64("turns") == 2U);

  // Verify incremental snake_case Host Protocol events were streamed before the
  // final response.
  bool saw_snapshot = false;
  bool saw_prompt_admitted = false;
  bool saw_text_delta = false;
  bool saw_run_finished = false;
  for (std::size_t i = 0; i + 1 < lines.size(); ++i) {
    const auto ev = ParseJson(lines[i]);
    if (ev.GetString("type") != "event") continue;
    const auto ev_name = ev.GetString("event");
    saw_snapshot |= (ev_name == "snapshot");
    if (ev_name == "patch") {
      const auto* p = ev.Find("patch");
      const auto k = p ? p->GetString("kind") : std::nullopt;
      saw_prompt_admitted |= (k == "prompt_admitted");
      saw_text_delta |= (k == "assistant_text_delta");
      saw_run_finished |= (k == "run_finished");
    }
  }
  CHECK(saw_snapshot);
  CHECK(saw_prompt_admitted);
  CHECK(saw_text_delta);
  CHECK(saw_run_finished);

  // Verify image was attached to prompt 0 (request 0), NOT prompt 1 (request
  // 1).
  REQUIRE(seen_requests.size() == 2U);
  CheckHas(seen_requests[0], png_b64);
  CheckLacks(seen_requests[1], "truncate-me");
  CheckHas(seen_requests[1], "second-prompt");

  // 2. Length truncation reports finish_reason == "length".
  json::Writer req2;
  req2.BeginObject();
  req2.Field("id", "r2");
  req2.Field("type", "daemon_run");
  req2.Field("prompt", "truncate-me");
  req2.BeginObject("session_spec");
  req2.Field("cwd", cli.Root());
  req2.Field("session_mode", "in_memory");
  req2.EndObject();
  req2.EndObject();
  const auto trunc_lines =
      SendDaemonStreamingRequestOnLoop(loop, daemon.sock, req2.Finish());
  REQUIRE(trunc_lines.size() == 1U);
  const auto trunc_resp = ParseJson(trunc_lines.back());
  CHECK(trunc_resp.GetBool("success") == true);
  CHECK(JsonPath(trunc_resp, "data").GetString("status") == "completed");
  CHECK(JsonPath(trunc_resp, "data").GetString("finish_reason") == "length");
  CHECK(JsonPath(trunc_resp, "data").GetString("text") == "cut-short");

  daemon.Stop(cli);
}

TEST_CASE(
    "DaemonServer: exclusivity, keyed model/thinking switch, drift rejection, "
    "and disconnect cleanup") {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> seen_requests;
  bool slow_request_started = false;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        seen_requests.emplace_back(req);
        if (req.find("slow-turn") != std::string_view::npos) {
          slow_request_started = true;
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "working")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 5)
              .AnthropicMessageStop()
              .Response({0, 0, 1500, 0, 0});
        }
        return DaemonTextResponse("ok-turn");
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[)"
      R"({"id":"one","context_window":200000,"reasoning_levels":["low","medium","high"]},)"
      R"({"id":"two","context_window":200000,"reasoning_levels":["low","medium","high"]})"
      R"(]}}})");

  const std::string alt_cwd = cli.Root() + "/alt_ws";
  CreateDirectories(alt_cwd);

  RunningTestDaemon daemon{
      loop,
      cli,
      {"--provider", "local", "--model", "local/one", "--no-mcp", "--no-tools",
       "--no-context-files", "--no-skills", "--no-prompt-templates",
       "--no-themes"}};

  auto run_req = [&](std::string_view json_str) {
    return SendDaemonStreamingRequestOnLoop(loop, daemon.sock, json_str);
  };

  // 1. Create keyed session `k1` with persisted mode and --no-tools + --no-mcp.
  auto make_k1_req =
      [&](std::string_view prompt,
          const std::function<void(json::Writer&)>& extra_spec = {}) {
        json::Writer w;
        w.BeginObject();
        w.Field("id", "req");
        w.Field("type", "daemon_run");
        w.Field("key", "k1");
        w.Field("prompt", prompt);
        w.BeginObject("session_spec");
        w.Field("cwd", cli.Root());
        w.Field("session_mode", "new");
        w.Field("no_tools", true);
        w.Field("no_mcp", true);
        w.Field("no_context_files", true);
        w.Field("no_skills", true);
        w.Field("no_prompt_templates", true);
        w.Field("no_themes", true);
        if (extra_spec) extra_spec(w);
        w.EndObject();
        w.EndObject();
        return w.Finish();
      };

  const auto r_init = run_req(make_k1_req("turn-1"));
  REQUIRE(r_init.size() == 1U);
  const auto init_json = ParseJson(r_init[0]);
  CHECK(init_json.GetBool("success") == true);
  const auto sid1_view = JsonPath(init_json, "data").GetString("session_id");
  REQUIRE(sid1_view.has_value());
  const std::string sid1{*sid1_view};

  // 2. Reuse `k1` with --model local/two and --thinking high: switches cleanly.
  const auto r_switch = run_req(make_k1_req("turn-2", [](json::Writer& w) {
    w.Field("model", "local/two");
    w.Field("thinking", "high");
  }));
  REQUIRE(r_switch.size() == 1U);
  CHECK(ParseJson(r_switch[0]).GetBool("success") == true);
  CHECK(JsonPath(ParseJson(r_switch[0]), "data").GetString("session_id") ==
        sid1);
  REQUIRE(seen_requests.size() >= 2U);
  CheckHas(seen_requests.back(), R"("model":"two")");
  CheckHas(seen_requests.back(), R"("thinking")");

  // 2b. `pike daemon exec --key k1` reuses the persisted keyed session `k1`.
  {
    const auto exec_res =
        RunPikeOnLoop(loop,
                      {"daemon", "exec", "--socket", daemon.sock, "--key", "k1",
                       "--cwd", cli.Root(), "--json", "exec-reuse-persisted"},
                      cli.Env(), cli.Root());
    CHECK(exec_res.exit_code == 0);
    const auto exec_json = ParseJson(exec_res.stdout_text);
    CHECK(exec_json.GetBool("success") == true);
    CHECK(JsonPath(exec_json, "data").GetString("session_id") == sid1);
  }

  // 2c. `daemon_open_session` -> `daemon_attach` reuse succeeds when both omit
  // `allow_interactions` (inheriting daemon defaults cleanly).
  {
    json::Writer ow;
    ow.BeginObject();
    ow.Field("id", "open-reuse");
    ow.Field("type", "daemon_open_session");
    ow.Field("key", "k-open-attach");
    ow.BeginObject("session_spec");
    ow.Field("session_mode", "in_memory");
    ow.Field("cwd", cli.Root());
    ow.EndObject();
    ow.EndObject();
    const auto open_lines = run_req(ow.Finish());
    REQUIRE(open_lines.size() == 1U);
    REQUIRE(ParseJson(open_lines[0]).GetBool("success") == true);

    json::Writer aw;
    aw.BeginObject();
    aw.Field("id", "att-reuse");
    aw.Field("type", "daemon_attach");
    aw.Field("key", "k-open-attach");
    aw.Field("protocol_version", kHostProtocolVersion);
    aw.Field("history_projection", "metadata_only");
    aw.BeginObject("session_spec");
    aw.Field("session_mode", "in_memory");
    aw.Field("cwd", cli.Root());
    aw.EndObject();
    aw.EndObject();
    const auto att_resp = SendDaemonRequest(daemon.sock, aw.Finish(), 5000);
    REQUIRE(att_resp.has_value());
    const auto att_json = ParseJson(*att_resp);
    CHECK(att_json.GetBool("success") == true);
    CHECK(JsonPath(att_json, "data").GetBool("reused") == true);

    const auto close_resp = SendDaemonRequest(
        daemon.sock,
        R"({"id":"cl-oa","type":"daemon_close_session","key":"k-open-attach"})",
        5000);
    REQUIRE(close_resp.has_value());
  }

  // 3. Keyed drift rejection: cwd mismatch, explicit session targets, legacy
  // top-level fields, and creation-time tool/trust/resource/shell_env/MCP
  // mismatches must fail explicitly.
  auto check_drift_rejected = [&](std::string_view label,
                                  std::string_view raw_json) {
    CAPTURE(label);
    const auto lines = run_req(raw_json);
    REQUIRE(lines.size() == 1U);
    const auto resp = ParseJson(lines[0]);
    CHECK(resp.GetBool("success") == false);
    CHECK_FALSE(resp.GetString("error").value_or("").empty());
  };

  // Legacy flat top-level fields and non-session fork/empty fields rejected.
  check_drift_rejected(
      "legacy top-level has_runtime_flags",
      R"({"id":"leg1","type":"daemon_run","key":"k1","prompt":"hi","has_runtime_flags":true})");
  check_drift_rejected(
      "legacy top-level cwd on daemon_run",
      R"({"id":"leg2","type":"daemon_run","key":"k1","cwd":")" + cli.Root() +
          R"(","prompt":"hi"})");
  check_drift_rejected(
      "empty top-level cwd on daemon_run",
      R"({"id":"leg3","type":"daemon_run","key":"k1","cwd":"","prompt":"hi"})");
  check_drift_rejected(
      "non-session fork param source_key on daemon_run",
      R"({"id":"leg4","type":"daemon_run","key":"k1","source_key":"k1","prompt":"hi"})");

  // cwd mismatch
  {
    json::Writer w;
    w.BeginObject();
    w.Field("id", "d1");
    w.Field("type", "daemon_run");
    w.Field("key", "k1");
    w.Field("prompt", "drift-cwd");
    w.BeginObject("session_spec");
    w.Field("cwd", alt_cwd);
    w.Field("no_tools", true);
    w.Field("no_mcp", true);
    w.Field("no_context_files", true);
    w.Field("no_skills", true);
    w.Field("no_prompt_templates", true);
    w.Field("no_themes", true);
    w.EndObject();
    w.EndObject();
    check_drift_rejected("cwd mismatch", w.Finish());
  }
  // --no-session mismatch on persisted keyed session
  check_drift_rejected("no-session mismatch", [&]() {
    json::Writer w;
    w.BeginObject();
    w.Field("id", "d2");
    w.Field("type", "daemon_run");
    w.Field("key", "k1");
    w.Field("prompt", "drift-mem");
    w.BeginObject("session_spec");
    w.Field("cwd", cli.Root());
    w.Field("session_mode", "in_memory");
    w.Field("no_tools", true);
    w.Field("no_mcp", true);
    w.Field("no_context_files", true);
    w.Field("no_skills", true);
    w.Field("no_prompt_templates", true);
    w.Field("no_themes", true);
    w.EndObject();
    w.EndObject();
    return w.Finish();
  }());
  // --fork mismatch
  check_drift_rejected("fork mismatch", [&]() {
    json::Writer w;
    w.BeginObject();
    w.Field("id", "d3");
    w.Field("type", "daemon_run");
    w.Field("key", "k1");
    w.Field("prompt", "drift-fork");
    w.BeginObject("session_spec");
    w.Field("cwd", cli.Root());
    w.Field("session_mode", "fork");
    w.Field("session_arg", "other");
    w.Field("no_tools", true);
    w.Field("no_mcp", true);
    w.Field("no_context_files", true);
    w.Field("no_skills", true);
    w.Field("no_prompt_templates", true);
    w.Field("no_themes", true);
    w.EndObject();
    w.EndObject();
    return w.Finish();
  }());
  // tool flag mismatch (no_tools=false vs true)
  check_drift_rejected("tool flag mismatch", [&]() {
    json::Writer w;
    w.BeginObject();
    w.Field("id", "d4");
    w.Field("type", "daemon_run");
    w.Field("key", "k1");
    w.Field("prompt", "drift-tools");
    w.BeginObject("session_spec");
    w.Field("cwd", cli.Root());
    w.Field("no_tools", false);
    w.Field("no_mcp", true);
    w.Field("no_context_files", true);
    w.Field("no_skills", true);
    w.Field("no_prompt_templates", true);
    w.Field("no_themes", true);
    w.EndObject();
    w.EndObject();
    return w.Finish();
  }());
  // project_trust mismatch
  check_drift_rejected("trust mismatch",
                       make_k1_req("drift-trust", [](json::Writer& w) {
                         w.Field("project_trust_override", true);
                       }));
  // shell_env mismatch (previously silently ignored on keyed reuse)
  check_drift_rejected("shell_env mismatch",
                       make_k1_req("drift-shell-env", [](json::Writer& w) {
                         w.BeginObject("shell_env");
                         w.BeginObject("env_overrides");
                         w.Field("DRIFT_VAR", "1");
                         w.EndObject();
                         w.EndObject();
                       }));
  // explicit_mcp_servers mismatch (previously silently ignored on keyed reuse)
  check_drift_rejected("explicit_mcp_servers mismatch",
                       make_k1_req("drift-mcp", [](json::Writer& w) {
                         w.BeginArray("explicit_mcp_servers");
                         w.BeginObject();
                         w.Field("name", "ephem");
                         w.Field("transport", "http");
                         w.Field("url", "http://127.0.0.1:1/mcp");
                         w.EndObject();
                         w.EndArray();
                       }));

  // 4. Single-client exclusivity + keyed disconnect cleanup:
  // Start a slow run on `k1`, verify a second client targeting `k1` is
  // rejected, then drop the first client's socket and verify `k1` is
  // interrupted and kept warm for a subsequent turn.
  {
    slow_request_started = false;
    UniqueFd c1{
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    REQUIRE(c1.Valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, daemon.sock.data(), daemon.sock.size());
    const int rc = ::connect(c1.Get(), reinterpret_cast<const sockaddr*>(&addr),
                             sizeof(addr));
    REQUIRE((rc == 0 || errno == EINPROGRESS));
    const std::string wire = make_k1_req("slow-turn") + "\n";
    REQUIRE(::write(c1.Get(), wire.data(), wire.size()) ==
            static_cast<ssize_t>(wire.size()));

    const auto wait_deadline = EventLoop::Now() + 3s;
    while (!slow_request_started && EventLoop::Now() < wait_deadline) {
      REQUIRE(PumpLoopFor(loop, 15ms, 1s).has_value());
    }
    REQUIRE(slow_request_started);

    // Concurrent client targeting `k1` must be rejected cleanly.
    const auto busy_lines = run_req(make_k1_req("concurrent-turn"));
    REQUIRE(busy_lines.size() == 1U);
    CHECK(ParseJson(busy_lines[0]).GetBool("success") == false);
    CheckHas(ParseJson(busy_lines[0]).GetString("error").value_or(""), "busy");

    // Disconnect client 1 abruptly while run is in flight.
    c1.Close();
    REQUIRE(PumpLoopFor(loop, 100ms, 1s).has_value());

    // `k1` must still be alive/warm and accept a new turn cleanly.
    const auto after_drop = run_req(make_k1_req("after-disconnect"));
    REQUIRE(after_drop.size() == 1U);
    CHECK(ParseJson(after_drop[0]).GetBool("success") == true);
    CHECK(JsonPath(ParseJson(after_drop[0]), "data").GetString("session_id") ==
          sid1);
  }

  // 5. Ephemeral disconnect cleanup: drop socket mid-run -> ephemeral session
  // is interrupted and immediately destroyed (sessions count stays 1, only
  // `k1`).
  {
    slow_request_started = false;
    UniqueFd c2{
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
    REQUIRE(c2.Valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, daemon.sock.data(), daemon.sock.size());
    const int rc = ::connect(c2.Get(), reinterpret_cast<const sockaddr*>(&addr),
                             sizeof(addr));
    REQUIRE((rc == 0 || errno == EINPROGRESS));
    json::Writer ew;
    ew.BeginObject();
    ew.Field("id", "eph-drop");
    ew.Field("type", "daemon_run");
    ew.Field("prompt", "slow-turn");
    ew.BeginObject("session_spec");
    ew.Field("cwd", cli.Root());
    ew.Field("session_mode", "in_memory");
    ew.EndObject();
    ew.EndObject();
    const std::string wire = ew.Finish() + "\n";
    REQUIRE(::write(c2.Get(), wire.data(), wire.size()) ==
            static_cast<ssize_t>(wire.size()));

    const auto wait_deadline = EventLoop::Now() + 3s;
    while (!slow_request_started && EventLoop::Now() < wait_deadline) {
      REQUIRE(PumpLoopFor(loop, 15ms, 1s).has_value());
    }
    REQUIRE(slow_request_started);

    c2.Close();
    REQUIRE(PumpLoopFor(loop, 100ms, 1s).has_value());

    const auto st = RunPikeOnLoop(
        loop, {"daemon", "status", "--socket", daemon.sock, "--json"},
        cli.Env(), cli.Root());
    CHECK(st.exit_code == 0);
    CHECK(JsonPath(ParseJson(st.stdout_text), "data").GetUint64("sessions") ==
          1U);
  }

  daemon.Stop(cli);
}

TEST_CASE(
    "Daemon E2E: transparent -p and --mode json routing, fallback, bypass, "
    "and lifecycle") {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> seen_requests;
  bool slow_started = false;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        seen_requests.emplace_back(req);
        if (req.find("trigger-error") != std::string_view::npos) {
          return JsonResponse(
              R"({"error":{"type":"invalid_request_error","message":"boom"}})",
              400);
        }
        if (req.find("trigger-truncate") != std::string_view::npos) {
          return DaemonTextResponse("partial-out", "max_tokens");
        }
        if (req.find("stream-slow") != std::string_view::npos) {
          slow_started = true;
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "chunk-one")
              .AnthropicText(0, "chunk-two")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 5)
              .AnthropicMessageStop()
              .Response({0, 0, 500, 0, 0, 0});
        }
        if (req.find("resume-after-sigint") != std::string_view::npos) {
          return DaemonTextResponse("routed-ok");
        }
        if (req.find("sigint-slow") != std::string_view::npos) {
          slow_started = true;
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "working")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 5)
              .AnthropicMessageStop()
              .Response({0, 0, 1500, 0, 0});
        }
        if (req.find("second-part") != std::string_view::npos) {
          return DaemonTextResponse("multi-final");
        }
        return DaemonTextResponse("routed-ok");
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"default_model":"local/one","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[)"
      R"({"id":"one","context_window":200000,"input_modalities":["text","image"],"reasoning_levels":["low","medium","high"]},)"
      R"({"id":"two","context_window":200000,"input_modalities":["text","image"],"reasoning_levels":["low","medium","high"]})"
      R"(]}}})");

  RunningTestDaemon daemon{
      loop,
      cli,
      {"--provider", "local", "--model", "local/one", "--no-mcp", "--no-tools",
       "--no-context-files", "--no-skills", "--no-prompt-templates",
       "--no-themes"}};

  auto daemon_requests = [&]() -> std::uint64_t {
    const auto st = RunPikeOnLoop(
        loop, {"daemon", "status", "--socket", daemon.sock, "--json"},
        cli.Env(), cli.Root());
    REQUIRE(st.exit_code == 0);
    return JsonPath(ParseJson(st.stdout_text), "data")
        .GetUint64("requests_handled")
        .value_or(0U);
  };

  auto daemon_sessions = [&]() -> std::uint64_t {
    const auto st = RunPikeOnLoop(
        loop, {"daemon", "status", "--socket", daemon.sock, "--json"},
        cli.Env(), cli.Root());
    REQUIRE(st.exit_code == 0);
    return JsonPath(ParseJson(st.stdout_text), "data")
        .GetUint64("sessions")
        .value_or(0U);
  };

  SUBCASE("-p multi-prompt, @image, exit codes, and --mode json live stream") {
    // Default (off): does not touch daemon.
    const std::uint64_t before_off = daemon_requests();
    const auto r_off = RunPikeOnLoop(
        loop, {"-p", "--no-session", "--no-mcp", "--no-tools", "hello-off"},
        cli.Env(), cli.Root());
    CHECK(r_off.exit_code == 0);
    CHECK(r_off.stdout_text == "routed-ok\n");
    CHECK(daemon_requests() == before_off + 1U);  // only the status ping

    // Bare --daemon routes through daemon (requests_handled advances by
    // ping + run + our status ping = +3).
    const std::uint64_t before_auto = daemon_requests();
    const auto r_auto =
        RunPikeOnLoop(loop,
                      {"-p", "--daemon", "--daemon-socket", daemon.sock,
                       "--no-session", "--no-mcp", "--no-tools", "hello-auto"},
                      cli.Env(), cli.Root());
    CHECK(r_auto.exit_code == 0);
    CHECK(r_auto.stdout_text == "routed-ok\n");
    CHECK(r_auto.stderr_text.empty());
    CHECK(daemon_requests() >= before_auto + 3U);

    // Multi-prompt + @image through daemon.
    WriteFile(cli.Root() + "/dot.png", Make2x2Png());
    seen_requests.clear();
    const auto r_multi = RunPikeOnLoop(
        loop,
        {"-p", "--daemon=on", "--daemon-socket", daemon.sock, "--no-session",
         "--no-mcp", "--no-tools", "@dot.png", "first-part", "second-part"},
        cli.Env(), cli.Root());
    CHECK(r_multi.exit_code == 0);
    CHECK(r_multi.stdout_text == "multi-final\n");
    REQUIRE(seen_requests.size() == 2U);
    CheckHas(seen_requests[0], "image/png");
    CheckHas(seen_requests[1], "second-part");

    // Exit codes: error (exit 1) and length truncation (exit 1 + partial text).
    const auto r_err = RunPikeOnLoop(
        loop,
        {"-p", "--daemon=on", "--daemon-socket", daemon.sock, "--no-session",
         "--no-mcp", "--no-tools", "trigger-error"},
        cli.Env({"PIKE_RECOVERY_MAX_RETRIES=0"}), cli.Root());
    CHECK(r_err.exit_code == 1);
    CHECK_FALSE(r_err.stderr_text.empty());

    const auto r_trunc = RunPikeOnLoop(
        loop,
        {"-p", "--daemon=on", "--daemon-socket", daemon.sock, "--no-session",
         "--no-mcp", "--no-tools", "trigger-truncate"},
        cli.Env(), cli.Root());
    CHECK(r_trunc.exit_code == 1);
    CHECK(r_trunc.stdout_text == "partial-out\n");
    CheckHas(r_trunc.stderr_text, "truncated");

    // Forwarded --tools and --session-id honored identically through daemon.
    seen_requests.clear();
    const auto r_fwd =
        RunPikeOnLoop(loop,
                      {"--mode", "json", "--daemon=on", "--daemon-socket",
                       daemon.sock, "--no-mcp", "--tools", "read",
                       "--session-id", "custom.daemon.sid", "forwarded-flags"},
                      cli.Env(), cli.Root());
    CHECK(r_fwd.exit_code == 0);
    const auto fwd_docs = ParseJsonLines(r_fwd.stdout_text);
    REQUIRE_FALSE(fwd_docs.empty());
    CHECK(fwd_docs[0].GetString("type") == "event");
    CHECK(fwd_docs[0].GetString("event") == "snapshot");
    CHECK(RequireField(fwd_docs[0], "snapshot").GetString("session_id") ==
          "custom.daemon.sid");
    REQUIRE(seen_requests.size() == 1U);
    CheckHas(seen_requests[0], R"("name":"read")");
    CheckLacks(seen_requests[0], R"("name":"write")");

    // Aborted run via force-closing keyed session mid-flight exits non-zero
    // (1).
    {
      slow_started = false;
      ProcDriver drv{loop};
      ProcDriver::SpawnConfig cfg{};
      cfg.working_directory = cli.Root();
      for (const std::string& kv : cli.Env()) {
        if (const auto eq = kv.find('='); eq != std::string::npos) {
          cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
      }
      int ab_rc = -1;
      std::string ab_err;
      auto ab_op = drv.Spawn(
          {PikeBin(), "-p", "--daemon-key", "k-abort", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools",
           "sigint-slow"},
          std::move(cfg),
          [&](ProcDriver::Stream s, std::string_view d) {
            if (s == ProcDriver::Stream::kStderr) ab_err.append(d);
          },
          [&](OpId, const ProcDriver::Outcome& o) { ab_rc = o.exit_code; });
      REQUIRE(ab_op.has_value());
      const auto dl = EventLoop::Now() + 3s;
      while (!slow_started && EventLoop::Now() < dl) {
        REQUIRE(PumpLoopFor(loop, 15ms, 1s).has_value());
      }
      REQUIRE(slow_started);
      const auto close_lines = SendDaemonStreamingRequestOnLoop(
          loop, daemon.sock,
          R"({"id":"cls","type":"daemon_close_session","key":"k-abort","force":true})");
      REQUIRE(close_lines.size() == 1U);
      CHECK(ParseJson(close_lines[0]).GetBool("success") == true);
      REQUIRE(loop.RunUntil(*ab_op, EventLoop::Now() + 5s).has_value());
      CHECK(ab_rc == 1);
      CHECK_FALSE(ab_err.empty());
    }

    // --mode json incremental streaming: verify first JSONL events arrive on
    // stdout BEFORE the 500ms delayed second chunk finishes!
    slow_started = false;
    ProcDriver drv{loop};
    ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = cli.Root();
    for (const std::string& kv : cli.Env()) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }
    std::string streamed_out;
    bool child_exited = false;
    int child_rc = -1;
    bool saw_chunk_one_while_running = false;
    auto op = drv.Spawn(
        {PikeBin(), "--mode", "json", "--daemon=on", "--daemon-socket",
         daemon.sock, "--no-mcp", "--no-tools", "stream-slow"},
        std::move(cfg),
        [&](ProcDriver::Stream stream, std::string_view data) {
          if (stream == ProcDriver::Stream::kStdout) {
            streamed_out.append(data);
            if (!child_exited &&
                streamed_out.find("chunk-one") != std::string::npos &&
                streamed_out.find("chunk-two") == std::string::npos) {
              saw_chunk_one_while_running = true;
            }
          }
        },
        [&](OpId, const ProcDriver::Outcome& o) {
          child_exited = true;
          child_rc = o.exit_code;
        });
    REQUIRE(op.has_value());
    REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 10s).has_value());
    CHECK(child_rc == 0);
    CHECK(saw_chunk_one_while_running);
    const auto docs = ParseJsonLines(streamed_out);
    REQUIRE(docs.size() >= 4U);
    CHECK(docs[0].GetString("type") == "event");
    CHECK(docs[0].GetString("event") == "snapshot");
    CHECK(std::ranges::any_of(docs, [](const auto& d) {
      const auto* p = d.Find("patch");
      return d.GetString("event") == "patch" && p &&
             p->GetString("kind") == "run_finished";
    }));
  }

  SUBCASE(
      "auto fallback (unreachable + mismatched --agent-dir), unified "
      "SessionSpec forwarding, and require fail-fast") {
    const std::string missing_sock = cli.Root() + "/missing.sock";

    // Unreachable socket: auto silently falls back without spawning a daemon;
    // require and --daemon-key fail fast.
    const auto fb =
        RunPikeOnLoop(loop,
                      {"-p", "--daemon=auto", "--daemon-socket", missing_sock,
                       "--no-session", "--no-mcp", "--no-tools", "fallback-ok"},
                      cli.Env(), cli.Root());
    CHECK(fb.exit_code == 0);
    CHECK(fb.stdout_text == "routed-ok\n");
    CHECK(fb.stderr_text.empty());
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(missing_sock, ec));

    const auto req_fail =
        RunPikeOnLoop(loop,
                      {"-p", "--daemon=on", "--daemon-socket", missing_sock,
                       "--no-session", "fail-req"},
                      cli.Env(), cli.Root());
    CHECK(req_fail.exit_code != 0);
    CHECK_FALSE(req_fail.stderr_text.empty());

    const auto key_fail =
        RunPikeOnLoop(loop,
                      {"-p", "--daemon-key", "k-missing", "--daemon-socket",
                       missing_sock, "fail-key"},
                      cli.Env(), cli.Root());
    CHECK(key_fail.exit_code != 0);
    CHECK_FALSE(key_fail.stderr_text.empty());

    // --no-daemon overrides PIKE_DAEMON=on.
    const auto no_d = RunPikeOnLoop(
        loop,
        {"-p", "--no-daemon", "--daemon-socket", missing_sock, "--no-session",
         "--no-mcp", "--no-tools", "local-override"},
        cli.Env({"PIKE_DAEMON=on"}), cli.Root());
    CHECK(no_d.exit_code == 0);
    CHECK(no_d.stdout_text == "routed-ok\n");

    // Profile isolation (--agent-dir mismatch): auto falls back locally,
    // require fails fast.
    const std::string alt_agent = cli.Root() + "/alt_agent";
    CreateDirectories(alt_agent);
    WriteFile(
        alt_agent + "/config.json",
        R"({"default_model":"local/two","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
            server.BaseUrl() +
            R"(","models":[{"id":"two","context_window":200000}]}}})");
    {
      const std::uint64_t before_auto = daemon_requests();
      const auto r_a = RunPikeOnLoop(
          loop,
          {"-p", "--daemon=auto", "--daemon-socket", daemon.sock, "--agent-dir",
           alt_agent, "--no-session", "--no-mcp", "--no-tools", "profile-auto"},
          cli.Env(), cli.Root());
      CHECK(r_a.exit_code == 0);
      CHECK(daemon_requests() <= before_auto + 2U);

      const auto r_r =
          RunPikeOnLoop(loop,
                        {"-p", "--daemon=on", "--daemon-socket", daemon.sock,
                         "--agent-dir", alt_agent, "--no-session", "--no-mcp",
                         "--no-tools", "profile-require"},
                        cli.Env(), cli.Root());
      CHECK(r_r.exit_code != 0);
      CHECK_FALSE(r_r.stderr_text.empty());
    }

    // Unified SessionSpec forwards --system-prompt and --append-system-prompt
    // directly through the Resident Daemon (no legacy bypass list).
    seen_requests.clear();
    const std::uint64_t before_spec = daemon_requests();
    const auto r_spec = RunPikeOnLoop(
        loop,
        {"-p", "--daemon=on", "--daemon-socket", daemon.sock, "--no-session",
         "--no-mcp", "--no-tools", "--system-prompt", "UNIFIED_SYS_PROMPT",
         "--append-system-prompt", "UNIFIED_APPEND_PROMPT", "spec-fwd"},
        cli.Env(), cli.Root());
    CHECK(r_spec.exit_code == 0);
    CHECK(r_spec.stdout_text == "routed-ok\n");
    CHECK(daemon_requests() >= before_spec + 3U);
    REQUIRE(seen_requests.size() == 1U);
    CheckHas(seen_requests[0], "UNIFIED_SYS_PROMPT");
    CheckHas(seen_requests[0], "UNIFIED_APPEND_PROMPT");
  }

  SUBCASE(
      "keyed exclusion, model/thinking switch, drift rejection, and SIGINT "
      "cleanup") {
    const std::string alt_cwd = cli.Root() + "/alt_dir";
    CreateDirectories(alt_cwd);

    // 1. Create keyed session via CLI.
    const auto k_init =
        RunPikeOnLoop(loop,
                      {"-p", "--daemon-key", "cli-k1", "--daemon-socket",
                       daemon.sock, "--no-mcp", "--no-tools", "turn-1"},
                      cli.Env(), cli.Root());
    CAPTURE(k_init.stderr_text);
    CHECK(k_init.exit_code == 0);
    CHECK(k_init.stdout_text == "routed-ok\n");

    // 2. Model + thinking switch on keyed session via CLI.
    seen_requests.clear();
    const auto k_sw =
        RunPikeOnLoop(loop,
                      {"-p", "--daemon-key", "cli-k1", "--daemon-socket",
                       daemon.sock, "--no-mcp", "--no-tools", "--model",
                       "local/two", "--thinking", "high", "turn-2"},
                      cli.Env(), cli.Root());
    CHECK(k_sw.exit_code == 0);
    REQUIRE(seen_requests.size() == 1U);
    CheckHas(seen_requests[0], R"("model":"two")");
    CheckHas(seen_requests[0], R"("thinking")");

    // 3. Drift rejection via CLI (cwd, --no-session, --tools, --approve).
    CHECK(RunPikeOnLoop(loop,
                        {"-p", "--daemon-key", "cli-k1", "--daemon-socket",
                         daemon.sock, "--no-mcp", "--no-tools", "drift-cwd"},
                        cli.Env(), alt_cwd)
              .exit_code != 0);
    CHECK(RunPikeOnLoop(
              loop,
              {"-p", "--daemon-key", "cli-k1", "--daemon-socket", daemon.sock,
               "--no-session", "--no-mcp", "--no-tools", "drift-mem"},
              cli.Env(), cli.Root())
              .exit_code != 0);
    CHECK(RunPikeOnLoop(
              loop,
              {"-p", "--daemon-key", "cli-k1", "--daemon-socket", daemon.sock,
               "--no-mcp", "--tools", "read", "drift-tools"},
              cli.Env(), cli.Root())
              .exit_code != 0);
    CHECK(RunPikeOnLoop(
              loop,
              {"-p", "--daemon-key", "cli-k1", "--daemon-socket", daemon.sock,
               "--no-mcp", "--no-tools", "--approve", "drift-trust"},
              cli.Env(), cli.Root())
              .exit_code != 0);

    // 3b. Forked keyed session must reject reuse targeting the parent session
    // via --session <parent> (fork source must not leak into session_arg).
    {
      const auto parent_run =
          RunPikeOnLoop(loop,
                        {"-p", "--session-id", "parent-fork-sid", "--no-mcp",
                         "--no-tools", "parent-turn"},
                        cli.Env(), cli.Root());
      REQUIRE(parent_run.exit_code == 0);

      const auto fork_init = RunPikeOnLoop(
          loop,
          {"-p", "--daemon-key", "cli-k-fork", "--daemon-socket", daemon.sock,
           "--fork", "parent-fork-sid", "--no-mcp", "--no-tools", "fork-turn"},
          cli.Env(), cli.Root());
      REQUIRE(fork_init.exit_code == 0);

      const auto reuse_parent_session =
          RunPikeOnLoop(loop,
                        {"-p", "--daemon-key", "cli-k-fork", "--daemon-socket",
                         daemon.sock, "--session", "parent-fork-sid",
                         "--no-mcp", "--no-tools", "wrong-session"},
                        cli.Env(), cli.Root());
      CHECK(reuse_parent_session.exit_code != 0);
      CheckHas(reuse_parent_session.stderr_text, "--session");

      const auto reuse_fork = RunPikeOnLoop(
          loop,
          {"-p", "--daemon-key", "cli-k-fork", "--daemon-socket", daemon.sock,
           "--fork", "parent-fork-sid", "--no-mcp", "--no-tools", "wrong-fork"},
          cli.Env(), cli.Root());
      CHECK(reuse_fork.exit_code != 0);
      CheckHas(reuse_fork.stderr_text, "--fork");

      // Reusing the forked keyed session normally (without drifted target)
      // still succeeds; then close it so later session-count checks see only
      // `cli-k1`.
      const auto reuse_ok =
          RunPikeOnLoop(loop,
                        {"-p", "--daemon-key", "cli-k-fork", "--daemon-socket",
                         daemon.sock, "--no-mcp", "--no-tools", "fork-turn-2"},
                        cli.Env(), cli.Root());
      CHECK(reuse_ok.exit_code == 0);
      const auto close_fork = SendDaemonStreamingRequestOnLoop(
          loop, daemon.sock,
          R"({"id":"cf","type":"daemon_close_session","key":"cli-k-fork"})");
      REQUIRE(close_fork.size() == 1U);
      CHECK(ParseJson(close_fork[0]).GetBool("success") == true);
    }

    // 4. Single-client exclusion + SIGINT on keyed session keeps it warm.
    {
      slow_started = false;
      ProcDriver drv{loop};
      ProcDriver::SpawnConfig cfg{};
      cfg.working_directory = cli.Root();
      for (const std::string& kv : cli.Env()) {
        if (const auto eq = kv.find('='); eq != std::string::npos) {
          cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
      }
      int c1_rc = 0;
      auto op1 = drv.Spawn(
          {PikeBin(), "-p", "--daemon-key", "cli-k1", "--daemon-socket",
           daemon.sock, "--no-mcp", "--no-tools", "sigint-slow"},
          std::move(cfg), {},
          [&](OpId, const ProcDriver::Outcome& o) { c1_rc = o.exit_code; });
      REQUIRE(op1.has_value());
      const auto dl = EventLoop::Now() + 3s;
      while (!slow_started && EventLoop::Now() < dl) {
        REQUIRE(PumpLoopFor(loop, 15ms, 1s).has_value());
      }
      REQUIRE(slow_started);

      // Concurrent client on same key must be rejected.
      const auto busy =
          RunPikeOnLoop(loop,
                        {"-p", "--daemon-key", "cli-k1", "--daemon-socket",
                         daemon.sock, "--no-mcp", "--no-tools", "concurrent"},
                        cli.Env(), cli.Root());
      CHECK(busy.exit_code != 0);
      CheckHas(busy.stderr_text, "busy");

      // Send SIGINT to c1; daemon interrupts run and keeps `cli-k1` warm.
      REQUIRE(drv.Cancel(*op1));
      REQUIRE(loop.RunUntil(*op1, EventLoop::Now() + 5s).has_value());
      REQUIRE(PumpLoopFor(loop, 100ms, 1s).has_value());
      CHECK(daemon_sessions() == 1U);

      const auto after = RunPikeOnLoop(
          loop,
          {"-p", "--daemon-key", "cli-k1", "--daemon-socket", daemon.sock,
           "--no-mcp", "--no-tools", "resume-after-sigint"},
          cli.Env(), cli.Root());
      CHECK(after.exit_code == 0);
      CHECK(after.stdout_text == "routed-ok\n");
    }

    // 5. Ephemeral client killed mid-run: interrupted & destroyed (sessions ==
    // 1).
    {
      slow_started = false;
      ProcDriver drv{loop};
      ProcDriver::SpawnConfig cfg{};
      cfg.working_directory = cli.Root();
      for (const std::string& kv : cli.Env()) {
        if (const auto eq = kv.find('='); eq != std::string::npos) {
          cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
      }
      auto op2 = drv.Spawn(
          {PikeBin(), "-p", "--daemon=on", "--daemon-socket", daemon.sock,
           "--no-session", "--no-mcp", "--no-tools", "sigint-slow"},
          std::move(cfg), {}, [](OpId, const ProcDriver::Outcome&) {});
      REQUIRE(op2.has_value());
      const auto dl = EventLoop::Now() + 3s;
      while (!slow_started && EventLoop::Now() < dl) {
        REQUIRE(PumpLoopFor(loop, 15ms, 1s).has_value());
      }
      REQUIRE(slow_started);
      REQUIRE(drv.Cancel(*op2));
      REQUIRE(loop.RunUntil(*op2, EventLoop::Now() + 5s).has_value());
      REQUIRE(PumpLoopFor(loop, 100ms, 1s).has_value());
      CHECK(daemon_sessions() == 1U);
    }
  }

  daemon.Stop(cli);
}
