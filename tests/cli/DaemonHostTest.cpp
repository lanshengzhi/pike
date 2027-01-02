#include "HostClient.hpp"
#include "McpHttpFixtures.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using namespace pike::test::sse;

struct ScopedTestDaemon {
  EventLoop& loop;
  ProcDriver procs;
  std::string sock;
  OpId op{0U};
  std::optional<ProcDriver::Outcome> exit_info;
  std::string stderr_log;

  ScopedTestDaemon(EventLoop& l, const IsolatedCliEnv& cli,
                   const std::vector<std::string>& extra_args = {},
                   const std::vector<std::string>& extra_env = {},
                   std::string sock_name = "host-daemon.sock")
      : loop(l), procs(l), sock(cli.Root() + "/" + sock_name) {
    std::vector<std::string> argv{ResolveHostTestPikeBin(), "daemon", "start",
                                  "--socket", sock};
    argv.insert(argv.end(), extra_args.begin(), extra_args.end());
    ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = cli.Root();
    cfg.stdin_pipe = true;
    cfg.retain_output = false;
    cfg.termination_grace = std::chrono::milliseconds{200};
    for (const std::string& kv : cli.Env(extra_env)) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }

    auto spawned = procs.Spawn(
        std::move(argv), std::move(cfg),
        [this](ProcDriver::Stream stream, std::string_view s) {
          if (stream == ProcDriver::Stream::kStderr) stderr_log.append(s);
        },
        [this](OpId, const ProcDriver::Outcome& e) {
          exit_info = e;
          op = 0U;
        });
    REQUIRE(spawned.has_value());
    op = *spawned;
    WaitReady();
  }

  void CloseStdin() {
    if (op != 0U) (void)procs.CloseStdin(op);
  }

  void WaitReady() {
    const auto deadline = EventLoop::Now() + 10s;
    while (EventLoop::Now() < deadline) {
      REQUIRE_FALSE(exit_info.has_value());
      HostTestClient probe{loop};
      if (probe.ConnectUnix(sock)) {
        probe.SendLine(R"({"id":"p","type":"daemon_ping"})", false);
        if (auto line = probe.ReadNextLine(500ms);
            line.has_value() &&
            line->find("\"success\":true") != std::string::npos) {
          return;
        }
      }
      const OpId t = loop.CreateOp();
      (void)loop.ScheduleTimer(EventLoop::Now() + 25ms,
                               [this, t] { loop.Complete(t); });
      (void)loop.RunUntil(t, deadline);
    }
    CAPTURE(stderr_log);
    FAIL("daemon failed to become ready within 10s");
  }

  bool WaitExit(std::chrono::milliseconds timeout = 5s) {
    const auto deadline = EventLoop::Now() + timeout;
    while (!exit_info.has_value() && EventLoop::Now() < deadline) {
      const OpId t = loop.CreateOp();
      (void)loop.ScheduleTimer(EventLoop::Now() + 20ms,
                               [this, t] { loop.Complete(t); });
      (void)loop.RunUntil(t, deadline);
    }
    return exit_info.has_value();
  }

  ~ScopedTestDaemon() {
    if (!exit_info.has_value() && op != 0U) {
      HostTestClient stopper{loop};
      if (stopper.ConnectUnix(sock)) {
        stopper.SendLine(R"({"id":"sd","type":"daemon_shutdown"})", false);
        (void)stopper.ReadNextLine(1s);
      }
      if (!WaitExit(3s) && op != 0U) {
        (void)procs.Cancel(op);
        (void)WaitExit(3s);
      }
    }
  }
};

void PumpMs(EventLoop& loop, std::chrono::milliseconds ms) {
  const OpId t = loop.CreateOp();
  (void)loop.ScheduleTimer(EventLoop::Now() + ms,
                           [&loop, t] { loop.Complete(t); });
  (void)loop.RunUntil(t, EventLoop::Now() + ms + 2s);
}

std::string MakeMockBashTurn(std::string_view id, std::string_view cmd) {
  pike::json::Writer arg_w;
  arg_w.BeginObject();
  arg_w.Field("command", cmd);
  arg_w.EndObject();

  auto esc = [](std::string_view s) {
    pike::json::Writer w;
    w.Elem(s);
    return w.Finish();
  };

  std::string out;
  out +=
      R"(data: {"id":"b1","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":)" +
      esc(id) + R"(,"type":"function","function":{"name":"bash","arguments":)" +
      esc(arg_w.Finish()) +
      R"(}}]},"finish_reason":null}]})"
      "\n\n";
  out +=
      R"(data: {"id":"b1","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":40,"completion_tokens":15,"total_tokens":55}})"
      "\n\n";
  out += "data: [DONE]\n\n";
  return out;
}

std::string MakeMockMcpCallTurn(std::string_view id, std::string_view tool_name,
                                std::string_view args_json) {
  auto esc = [](std::string_view s) {
    pike::json::Writer w;
    w.Elem(s);
    return w.Finish();
  };
  std::string out;
  out +=
      R"(data: {"id":"mc1","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":)" +
      esc(id) + R"(,"type":"function","function":{"name":)" + esc(tool_name) +
      R"(,"arguments":)" + esc(args_json) +
      R"(}}]},"finish_reason":null}]})"
      "\n\n";
  out +=
      R"(data: {"id":"mc1","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":45,"completion_tokens":12,"total_tokens":57}})"
      "\n\n";
  out += "data: [DONE]\n\n";
  return out;
}

}  // namespace

TEST_CASE(
    "Resident Daemon Host Protocol: unknown fields reject control requests") {
  IsolatedCliEnv cli;
  EventLoop loop;
  ScopedTestDaemon daemon{loop, cli};
  HostTestClient client{loop};
  REQUIRE(client.ConnectUnix(daemon.sock));
  SUBCASE("unknown command fields") {
    for (const auto command :
         {"daemon_ping", "daemon_list_sessions", "daemon_open_session",
          "daemon_close_session", "daemon_run", "daemon_attach",
          "daemon_fork_session", "daemon_probe", "daemon_workspace_snapshot",
          "daemon_generate_text", "daemon_shutdown"}) {
      CAPTURE(command);
      client.SendRequest("bad", command,
                         [](json::Writer& w) { w.Field("typo", true); });
      const auto reply = ParseJson(client.WaitResponse("bad"));
      CHECK(reply.GetBool("success") == false);
      CheckHas(reply.GetString("error").value_or(""), "typo");
    }
  }
  SUBCASE("nested session spec") {
    client.SendRequest("bad", "daemon_attach", [](json::Writer& w) {
      w.BeginObject("session_spec");
      w.Field("typo", true);
      w.EndObject();
    });
    CHECK(ParseJson(client.WaitResponse("bad")).GetBool("success") == false);
  }
  SUBCASE("fields from another command or envelope") {
    client.SendRequest("bad", "daemon_ping",
                       [](json::Writer& w) { w.Field("force", true); });
    CHECK(ParseJson(client.WaitResponse("bad")).GetBool("success") == false);
    client.SendLine(
        R"({"type":"request","id":"bad","command":"daemon_ping","key":"unused"})");
    CHECK(ParseJson(client.WaitResponse("bad")).GetBool("success") == false);
    client.SendLine(R"({"type":"daemon_ping","id":"bad","params":{}})");
    CHECK(ParseJson(client.WaitResponse("bad")).GetBool("success") == false);
  }
  SUBCASE("invalid wrapped IDs") {
    for (const auto line :
         {R"({"type":"request","id":42,"command":"daemon_ping"})",
          R"({"type":"request","id":{"typo":1},"command":"daemon_ping"})"}) {
      client.SendLine(line);
      const auto reply = client.ReadNextLine();
      REQUIRE(reply.has_value());
      CHECK(ParseJson(*reply).GetBool("success") == false);
    }
  }
  client.SendRequest("ok", "daemon_ping");
  CHECK(ParseJson(client.WaitResponse("ok")).GetBool("success") == true);
}

TEST_CASE("Resident Daemon Host Protocol: EOF rejects an unfinished command") {
  IsolatedCliEnv cli;
  EventLoop loop;
  ScopedTestDaemon daemon{loop, cli};
  const auto result = RunPikeOnLoop(
      loop,
      {"--mode", "host", "--daemon=on", "--daemon-socket", daemon.sock,
       "--no-session", "--no-mcp", "--provider", "mock", "--model",
       "mock/mock-model"},
      cli.Env(), cli.Root(),
      R"({"type":"request","id":"init","command":"initialize"})"
      "\n"
      R"({"type":"request","id":"tail","command":"get_history"})");
  const auto frames = ParseJsonLines(result.stdout_text);
  REQUIRE_FALSE(frames.empty());
  CHECK(frames.front().GetString("id") == "init");
  for (const auto& frame : frames) {
    CHECK(frame.GetString("id") != "tail");
  }
  CHECK(result.exit_code == 1);
}

TEST_CASE(
    "Resident Daemon Host Protocol: private socket, capabilities, "
    "max-sessions, close_session, shutdown, and stdio bridge parity") {
  IsolatedCliEnv cli;
  EventLoop loop;
  ScopedTestDaemon daemon{
      loop,
      cli,
      {"--max-sessions", "1", "--idle-ttl", "30s", "--no-mcp"},
      {"PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
       "\"context_window\":128000}]"}};

  // 1. Scoped private Unix socket has 0600 permissions.
  struct stat st{};
  REQUIRE(::stat(daemon.sock.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);

  // 2. daemon_ping advertises pike_version, protocol_version: 1, M1 caps.
  {
    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));
    c.SendRequest("ping-1", "daemon_ping");
    const auto resp = ParseJson(c.WaitResponse("ping-1"));
    REQUIRE(resp.GetBool("success") == true);
    const auto data = RequireField(resp, "data");
    CHECK(data.GetUint64("protocol_version") == kHostProtocolVersion);
    CHECK_FALSE(data.GetString("pike_version").value_or("").empty());
    std::set<std::string> caps;
    for (const auto& cap : RequireArray(data, "capabilities")) {
      REQUIRE(cap.AsString() != nullptr);
      caps.insert(std::string{*cap.AsString()});
    }
    const std::set<std::string> kExpectedCapabilities = {
        "host_protocol_v1",      "scoped_history_projection",
        "execution_policy",      "tool_approval",
        "mcp_elicitation",       "ephemeral_mcp",
        "reconcile_mcp_servers", "mcp_auth_refresh",
        "native_turn_id",        "native_resume",
        "active_steering",       "live_tool_call_delta",
        "cache_policy",          "dual_scope_telemetry",
        "project_trust",         "fork_session",
        "context_handoff",       "branch_rollback",
    };
    CHECK(caps.size() == 18U);
    CHECK(caps == kExpectedCapabilities);
  }

  // 3. Unsupported protocol_version on daemon_attach fails fast.
  {
    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));
    c.SendRequest("att-bad", "daemon_attach", [](json::Writer& w) {
      w.Field("key", "bad-ver");
      w.Field("protocol_version", 99U);
    });
    const auto resp = ParseJson(c.WaitResponse("att-bad"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "protocol_error");
  }

  // 4. Attach s1, verify --max-sessions 1 blocks s2 while s1 is attached.
  {
    HostTestClient c1{loop};
    REQUIRE(c1.ConnectUnix(daemon.sock));
    c1.SendRequest("att-1", "daemon_attach", [&](json::Writer& w) {
      w.Field("key", "s1");
      w.Field("protocol_version", kHostProtocolVersion);
      w.BeginObject("session_spec");
      w.Field("session_mode", "in_memory");
      w.Field("cwd", cli.Root());
      w.Field("provider", "mock");
      w.Field("no_mcp", true);
      w.EndObject();
    });
    const auto att1 = ParseJson(c1.WaitResponse("att-1"));
    REQUIRE(att1.GetBool("success") == true);
    CHECK(JsonPath(att1, "data").GetUint64("protocol_version") ==
          kHostProtocolVersion);
    const auto snap1 = ParseJson(c1.WaitEvent("snapshot"));
    CHECK(JsonPath(snap1, "snapshot").GetUint64("revision") == 0U);

    // Concurrent second session exceeds max-sessions=1 -> busy.
    HostTestClient c2{loop};
    REQUIRE(c2.ConnectUnix(daemon.sock));
    c2.SendRequest("att-2", "daemon_attach", [&](json::Writer& w) {
      w.Field("key", "s2");
      w.Field("protocol_version", kHostProtocolVersion);
      w.BeginObject("session_spec");
      w.Field("session_mode", "in_memory");
      w.Field("cwd", cli.Root());
      w.Field("provider", "mock");
      w.Field("no_mcp", true);
      w.EndObject();
    });
    const auto att2 = ParseJson(c2.WaitResponse("att-2"));
    CHECK(att2.GetBool("success") == false);
    CHECK(att2.GetString("error_code") == "busy");
  }

  // 5. Explicit daemon_close_session removes s1 cleanly.
  {
    HostTestClient ctl{loop};
    REQUIRE(ctl.ConnectUnix(daemon.sock));
    ctl.SendRequest("cls-1", "daemon_close_session",
                    [](json::Writer& w) { w.Field("key", "s1"); });
    CHECK(ParseJson(ctl.WaitResponse("cls-1")).GetBool("success") == true);

    ctl.SendRequest("ls-1", "daemon_list_sessions");
    const auto ls = ParseJson(ctl.WaitResponse("ls-1"));
    CHECK(RequireArray(JsonPath(ls, "data"), "sessions").empty());
  }

  // 6. `pike --mode host --daemon=on` stdio bridge parity.
  {
    HostTestClient bridge{loop};
    REQUIRE(bridge.SpawnStdio(
        {"--mode", "host", "--daemon=on", "--daemon-socket", daemon.sock,
         "--daemon-key", "bridge-k1", "--no-session", "--no-mcp", "--provider",
         "mock", "--model", "mock/mock-a"},
        cli.Env(), cli.Root()));
    bridge.SendRequest("init-b", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
    });
    const auto init_r = ParseJson(bridge.WaitResponse("init-b"));
    REQUIRE(init_r.GetBool("success") == true);
    const auto snap = ParseJson(bridge.WaitEvent("snapshot"));
    CHECK(JsonPath(snap, "snapshot").GetUint64("revision") == 0U);

    bridge.SendRequest("p-b", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "hello bridge");
    });
    REQUIRE(ParseJson(bridge.WaitResponse("p-b")).GetBool("success") == true);
    const auto fin = ParseJson(bridge.WaitPatch("run_finished"));
    CHECK(JsonPath(fin, "patch").GetString("outcome") == "completed");
    bridge.CloseStdin();
    const auto ex = bridge.WaitForExit();
    REQUIRE(ex.has_value());
    CHECK(ex->exit_code == 0);
  }

  // 7. Clean daemon_shutdown exits daemon and unlinks socket.
  {
    HostTestClient ctl{loop};
    REQUIRE(ctl.ConnectUnix(daemon.sock));
    ctl.SendRequest("sd-1", "daemon_shutdown");
    CHECK(ParseJson(ctl.WaitResponse("sd-1")).GetBool("success") == true);
  }
  CHECK(daemon.WaitExit(5s));
  CHECK(daemon.exit_info->exit_code == 0);
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(daemon.sock, ec));
}

TEST_CASE(
    "Resident Daemon: Linux parent-death orphan protection (PR_SET_PDEATHSIG "
    "and --parent-eof-stdin)") {
  IsolatedCliEnv cli;
  EventLoop loop;

  SUBCASE("--parent-eof-stdin exits cleanly when control pipe closes") {
    ScopedTestDaemon daemon{
        loop, cli, {"--parent-eof-stdin", "--no-mcp", "--no-tools"}};
    daemon.CloseStdin();
    REQUIRE(daemon.WaitExit(5s));
    CHECK(daemon.exit_info->exit_code == 0);
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(daemon.sock, ec));
  }

  SUBCASE(
      "--parent-pid + PR_SET_PDEATHSIG exits when parent dies via SIGKILL") {
    const std::string sock = cli.Root() + "/pdeath.sock";
    // Wrapper spawns pike daemon in its own session (setsid) so cancelling
    // wrapper via ProcDriver only kills the wrapper parent (not the daemon
    // directly!), proving Linux PR_SET_PDEATHSIG kills the daemon on parent
    // SIGKILL.
    const std::string cmd =
        "setsid \"" + ResolveHostTestPikeBin() + "\" daemon start --socket \"" +
        sock +
        "\" --parent-pid \"$$\" --no-mcp --no-tools >/dev/null 2>&1 & "
        "echo $!; sleep 60";
    ProcDriver wrapper_procs{loop};
    ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = cli.Root();
    cfg.retain_output = false;
    cfg.termination_grace = std::chrono::milliseconds{0};
    for (const std::string& kv : cli.Env()) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }
    std::optional<ProcDriver::Outcome> wrapper_exit;
    auto spawned = wrapper_procs.Spawn(
        {"/bin/sh", "-c", cmd}, std::move(cfg),
        [](ProcDriver::Stream, std::string_view) {},
        [&](OpId, const ProcDriver::Outcome& e) { wrapper_exit = e; });
    REQUIRE(spawned.has_value());
    const OpId wrapper_op = *spawned;

    // Wait until the daemon socket accepts daemon_ping.
    const auto ready_deadline = EventLoop::Now() + 10s;
    bool ready = false;
    while (EventLoop::Now() < ready_deadline && !ready) {
      HostTestClient probe{loop};
      if (probe.ConnectUnix(sock)) {
        probe.SendLine(R"({"id":"p","type":"daemon_ping"})", false);
        if (auto line = probe.ReadNextLine(300ms);
            line.has_value() &&
            line->find("\"success\":true") != std::string::npos) {
          ready = true;
          break;
        }
      }
      PumpMs(loop, 25ms);
    }
    REQUIRE(ready);

    // Kill the wrapper parent abruptly with SIGKILL (termination_grace = 0).
    CHECK(wrapper_procs.Cancel(wrapper_op));

    // Wait for daemon to observe PR_SET_PDEATHSIG and unlink socket.
    const auto gone_deadline = EventLoop::Now() + 5s;
    bool gone = false;
    while (EventLoop::Now() < gone_deadline) {
      std::error_code ec;
      if (!std::filesystem::exists(sock, ec)) {
        gone = true;
        break;
      }
      PumpMs(loop, 30ms);
    }
    CHECK(gone);
    while (!wrapper_exit.has_value()) {
      PumpMs(loop, 20ms);
    }
  }
}

TEST_CASE(
    "Resident Daemon Host Protocol: per-session shell_env isolation, "
    "secret hygiene, MCP 401 mcp_auth_refresh, and reconcile_mcp_servers") {
  IsolatedCliEnv cli;
  EventLoop loop;

  // Loopback Streamable HTTP MCP server requiring refreshed bearer token.
  pike::testing::FakeMcpHttpServer mcp_srv{loop};
  REQUIRE(mcp_srv.ok());
  mcp_srv.RequireBearer("refreshed-secret-token", 401);
  const std::string mcp_url = mcp_srv.McpUrl();

  const std::string sse_dir = cli.Root() + "/daemon_mcp_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeMockMcpCallTurn("c_ephem_1", "mcp__ephem__echo",
                                R"({"text":"ephem-mcp-ok"})"));
  WriteFile(sse_dir + "/turn-1.sse", MakeMockSimpleText("MCP call complete."));
  WriteFile(
      sse_dir + "/turn-2.sse",
      MakeMockBashTurn("c_env_a", "printf 'ENV=%s' \"$T3CODE_THREAD_ID\""));
  WriteFile(sse_dir + "/turn-3.sse", MakeMockSimpleText("Env A done."));

  const std::string sse_dir_beta = cli.Root() + "/daemon_beta_sse";
  CreateDirectories(sse_dir_beta);
  WriteFile(
      sse_dir_beta + "/turn-0.sse",
      MakeMockBashTurn("c_env_b", "printf 'ENV=%s' \"$T3CODE_THREAD_ID\""));
  WriteFile(sse_dir_beta + "/turn-1.sse", MakeMockSimpleText("Env B done."));

  ScopedTestDaemon daemon{
      loop, cli, {"--max-sessions", "4"}, {"PIKE_MOCK_SSE_DIR=" + sse_dir}};

  // 1. Attach session with expired bearer token -> 401 triggers
  // host_request(mcp_auth_refresh) -> single transparent retry succeeds.
  HostTestClient c_mcp{loop};
  REQUIRE(c_mcp.ConnectUnix(daemon.sock));
  c_mcp.SendRequest("att-mcp", "daemon_attach", [&](json::Writer& w) {
    w.Field("key", "mcp-sess");
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "metadata_only");
    w.BeginObject("session_spec");
    w.Field("session_mode", "new");
    w.Field("cwd", cli.Root());
    w.Field("provider", "mock");
    w.Field("mcp_mode", "explicit_only");
    w.Field("host_instructions", "Use ephemeral tools carefully.");
    w.Field("host_system_suffix", "HOST_SUFFIX_MARKER");
    w.BeginObject("shell_env");
    w.BeginObject("env_overrides");
    w.Field("T3CODE_THREAD_ID", "thread-alpha");
    w.EndObject();
    w.EndObject();
    w.BeginArray("explicit_mcp_servers");
    w.BeginObject();
    w.Field("name", "ephem");
    w.Field("transport", "http");
    w.Field("url", mcp_url);
    w.Field("exposure", "direct");
    w.BeginObject("headers");
    w.Field("Authorization", "Bearer expired-secret-token");
    w.EndObject();
    w.EndObject();
    w.EndArray();
    w.EndObject();
  });

  const auto att_r = ParseJson(c_mcp.WaitResponse("att-mcp"));
  REQUIRE(att_r.GetBool("success") == true);
  const std::string session_locator{
      JsonPath(att_r, "data").GetString("session_locator").value_or("")};
  const auto snap0 = ParseJson(c_mcp.WaitEvent("snapshot"));
  CHECK(RequireArray(JsonPath(snap0, "snapshot"), "records").empty());

  // Wait for mcp_auth_refresh host_request triggered by HTTP 401.
  std::vector<std::string> pre_refresh;
  const auto refresh_req_raw =
      c_mcp.WaitHostRequest("mcp_auth_refresh", &pre_refresh);
  std::string pre_dump;
  for (const auto& l : pre_refresh) pre_dump += l + "\n";
  CAPTURE(pre_dump);
  CAPTURE(daemon.stderr_log);
  const auto refresh_req = ParseJson(refresh_req_raw);
  const std::string refresh_id{refresh_req.GetString("id").value_or("")};
  REQUIRE_FALSE(refresh_id.empty());
  CHECK(JsonPath(refresh_req, "payload").GetString("server_name") == "ephem");
  CHECK(JsonPath(refresh_req, "payload").GetInt64("http_status") == 401);

  c_mcp.SendHostResponseOk(refresh_id, [](json::Writer& w) {
    w.Field("refreshed", true);
    w.Field("typo", true);
  });
  CHECK(ParseJson(c_mcp.WaitResponse(refresh_id)).GetString("error_code") ==
        "invalid_argument");
  c_mcp.SendHostResponseOk(refresh_id, [](json::Writer& w) {
    w.Field("refreshed", true);
    w.BeginObject("headers");
    w.Field("Authorization", "Bearer refreshed-secret-token");
    w.EndObject();
  });

  // Submit prompt calling mcp__ephem__echo.
  c_mcp.SendRequest("p-mcp", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "call ephem echo");
  });
  REQUIRE(ParseJson(c_mcp.WaitResponse("p-mcp")).GetBool("success") == true);
  std::vector<std::string> mcp_frames;
  const auto fin = ParseJson(c_mcp.WaitPatch("run_finished", &mcp_frames));
  CHECK(JsonPath(fin, "patch").GetString("outcome") == "completed");
  bool saw_ephem_ok = false;
  for (const auto& f : mcp_frames) {
    if (f.find("ephem-mcp-ok") != std::string::npos) saw_ephem_ok = true;
  }
  CHECK(saw_ephem_ok);

  // Reconcile MCP servers with rotated bearer token (no runtime_context_delta).
  mcp_srv.RequireBearer("rotated-secret-token", 401);
  c_mcp.SendRequest("rec-1", "reconcile_mcp_servers", [&](json::Writer& w) {
    w.BeginArray("operations");
    w.BeginObject();
    w.Field("op", "upsert");
    w.BeginObject("server");
    w.Field("name", "ephem");
    w.Field("transport", "http");
    w.Field("url", mcp_url);
    w.Field("exposure", "direct");
    w.BeginObject("headers");
    w.Field("Authorization", "Bearer rotated-secret-token");
    w.EndObject();
    w.EndObject();
    w.EndObject();
    w.EndArray();
  });
  std::vector<std::string> rec_frames;
  const auto rec_resp = ParseJson(c_mcp.WaitResponse("rec-1", &rec_frames));
  CHECK(rec_resp.GetBool("success") == true);
  for (const auto& f : rec_frames) {
    CHECK(f.find("runtime_context_delta") == std::string::npos);
  }

  // Verify per-session shell_env isolation in bash tool execution on sess A.
  c_mcp.SendRequest("p-env-a", "submit_prompt",
                    [](json::Writer& w) { w.Field("prompt", "check env A"); });
  REQUIRE(ParseJson(c_mcp.WaitResponse("p-env-a")).GetBool("success") == true);
  std::vector<std::string> env_a_frames;
  (void)c_mcp.WaitPatch("run_finished", &env_a_frames);
  bool saw_alpha = false;
  for (const auto& f : env_a_frames) {
    if (f.find("ENV=thread-alpha") != std::string::npos) saw_alpha = true;
  }
  CHECK(saw_alpha);

  // Verify two concurrent sessions inside ONE Resident Daemon receive isolated
  // per-session shell_env overrides without leaking across sessions.
  ScopedTestDaemon daemon_iso{loop,
                              cli,
                              {"--max-sessions", "4", "--no-mcp"},
                              {"PIKE_MOCK_SSE_DIR=" + sse_dir_beta},
                              "iso-daemon.sock"};
  HostTestClient c_alpha{loop};
  HostTestClient c_beta{loop};
  REQUIRE(c_alpha.ConnectUnix(daemon_iso.sock));
  REQUIRE(c_beta.ConnectUnix(daemon_iso.sock));
  auto attach_env = [&](HostTestClient& cli_conn, std::string_view req_id,
                        std::string_view key, std::string_view tid) {
    cli_conn.SendRequest(req_id, "daemon_attach", [&](json::Writer& w) {
      w.Field("key", key);
      w.Field("protocol_version", kHostProtocolVersion);
      w.BeginObject("session_spec");
      w.Field("session_mode", "in_memory");
      w.Field("cwd", cli.Root());
      w.Field("provider", "mock");
      w.Field("no_mcp", true);
      w.BeginObject("shell_env");
      w.BeginObject("env_overrides");
      w.Field("T3CODE_THREAD_ID", tid);
      w.EndObject();
      w.EndObject();
      w.EndObject();
    });
    REQUIRE(ParseJson(cli_conn.WaitResponse(req_id)).GetBool("success") ==
            true);
    (void)cli_conn.WaitEvent("snapshot");
  };
  attach_env(c_alpha, "att-a", "iso-a", "thread-alpha-iso");
  attach_env(c_beta, "att-b", "iso-b", "thread-beta-iso");

  c_alpha.SendRequest("p-a", "submit_prompt",
                      [](json::Writer& w) { w.Field("prompt", "env A"); });
  c_beta.SendRequest("p-b", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "env B"); });
  REQUIRE(ParseJson(c_alpha.WaitResponse("p-a")).GetBool("success") == true);
  REQUIRE(ParseJson(c_beta.WaitResponse("p-b")).GetBool("success") == true);
  std::vector<std::string> a_frames, b_frames;
  (void)c_alpha.WaitPatch("run_finished", &a_frames);
  (void)c_beta.WaitPatch("run_finished", &b_frames);
  bool saw_a_iso = false, saw_b_iso = false;
  for (const auto& f : a_frames) {
    if (f.find("ENV=thread-alpha-iso") != std::string::npos) saw_a_iso = true;
    CHECK(f.find("thread-beta-iso") == std::string::npos);
  }
  for (const auto& f : b_frames) {
    if (f.find("ENV=thread-beta-iso") != std::string::npos) saw_b_iso = true;
    CHECK(f.find("thread-alpha-iso") == std::string::npos);
  }
  CHECK(saw_a_iso);
  CHECK(saw_b_iso);

  // Secret hygiene: bearer tokens must NEVER appear in any s2c frame or in the
  // persisted JSONL file.
  for (const auto& frame : c_mcp.Transcript()) {
    if (frame.dir != "s2c") continue;
    CHECK(frame.line.find("expired-secret-token") == std::string::npos);
    CHECK(frame.line.find("refreshed-secret-token") == std::string::npos);
    CHECK(frame.line.find("rotated-secret-token") == std::string::npos);
  }
  if (!session_locator.empty() && std::filesystem::exists(session_locator)) {
    const std::string persisted = ReadFile(session_locator);
    CHECK(persisted.find("expired-secret-token") == std::string::npos);
    CHECK(persisted.find("refreshed-secret-token") == std::string::npos);
    CHECK(persisted.find("rotated-secret-token") == std::string::npos);
  }
}

TEST_CASE("Daemon Execution Policy updates stay within launch authority") {
  IsolatedCliEnv cli;
  EventLoop loop;
  ScopedTestDaemon daemon{loop, cli, {"--no-mcp"}};
  HostTestClient client{loop};
  REQUIRE(client.ConnectUnix(daemon.sock));
  client.SendRequest("attach", "daemon_attach", [&](json::Writer& w) {
    w.Field("key", "policy");
    w.Field("protocol_version", kHostProtocolVersion);
    w.BeginObject("session_spec");
    w.Field("session_mode", "in_memory");
    w.Field("cwd", cli.Root());
    w.Field("provider", "mock");
    w.Field("no_mcp", true);
    w.RawField("execution_policy",
               R"({"preset":"approval_required","edit_workspace":"deny"})");
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("attach")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");
  const auto replace = [&](std::string_view value) {
    client.SendRequest("policy", "set_execution_policy",
                       [&](json::Writer& w) { w.RawField("policy", value); });
    return ParseJson(client.WaitResponse("policy"));
  };
  CHECK(replace(R"({"preset":"full_access"})").GetBool("success") == false);
  CHECK(replace(R"({"preset":"approval_required"})").GetBool("success") ==
        false);
  CHECK(
      replace(
          R"({"preset":"approval_required","edit_workspace":"deny","extra_read_roots":["/"]})")
          .GetBool("success") == false);
  CHECK(
      replace(
          R"({"preset":"approval_required","edit_workspace":"deny","bash":"deny"})")
          .GetBool("success") == true);
  const auto restored =
      replace(R"({"preset":"approval_required","edit_workspace":"deny"})");
  REQUIRE(restored.GetBool("success") == true);
  const auto policy = JsonPath(restored, "data", "policy");
  CHECK(policy.GetString("edit_workspace") == "deny");
  CHECK(policy.GetString("bash") == "ask");
}

TEST_CASE(
    "Resident Daemon: unexpected disconnect interrupts run and cancels "
    "interactions before idle TTL reaps the turn-settled session") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string sse_dir = cli.Root() + "/disconnect_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeMockBashTurn("cmd_1", "sleep 0.1 && echo first-done"));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeMockBashTurn("cmd_2", "echo should-be-cancelled"));
  WriteFile(sse_dir + "/turn-2.sse", MakeMockSimpleText("unreachable"));

  ScopedTestDaemon daemon{loop,
                          cli,
                          {"--idle-ttl", "400ms", "--no-mcp"},
                          {"PIKE_MOCK_SSE_DIR=" + sse_dir}};

  // Attach keyed session with approval_required.
  {
    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));
    c.SendRequest("att-1", "daemon_attach", [&](json::Writer& w) {
      w.Field("key", "disc-key");
      w.Field("protocol_version", kHostProtocolVersion);
      w.BeginObject("session_spec");
      w.Field("session_mode", "in_memory");
      w.Field("cwd", cli.Root());
      w.Field("provider", "mock");
      w.Field("no_mcp", true);
      w.BeginObject("execution_policy");
      w.Field("preset", "approval_required");
      w.EndObject();
      w.EndObject();
    });
    REQUIRE(ParseJson(c.WaitResponse("att-1")).GetBool("success") == true);
    (void)c.WaitEvent("snapshot");

    c.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "run first tool then blocked tool");
    });
    REQUIRE(ParseJson(c.WaitResponse("p-1")).GetBool("success") == true);

    const auto hr1 = ParseJson(c.WaitHostRequest("tool_approval"));
    c.SendHostResponseOk(hr1.GetString("id").value_or(""), [](json::Writer& w) {
      w.Field("decision", "accept");
    });
    (void)c.WaitPatch("tool_completed");

    // Wait for second call to block on tool_approval, then abruptly disconnect!
    const auto hr2 = ParseJson(c.WaitHostRequest("tool_approval"));
    REQUIRE_FALSE(hr2.GetString("id").value_or("").empty());
    c.AbruptClose();
  }

  // Re-attach cleanly: pending_interactions must be empty (cancelled on
  // disconnect) and run must settle as aborted rather than hanging.
  {
    HostTestClient c2{loop};
    REQUIRE(c2.ConnectUnix(daemon.sock));
    c2.SendRequest("att-re", "daemon_attach", [&](json::Writer& w) {
      w.Field("key", "disc-key");
      w.Field("protocol_version", kHostProtocolVersion);
      w.BeginObject("session_spec");
      w.Field("session_mode", "in_memory");
      w.Field("cwd", cli.Root());
      w.Field("provider", "mock");
      w.Field("no_mcp", true);
      w.BeginObject("execution_policy");
      w.Field("preset", "approval_required");
      w.EndObject();
      w.EndObject();
    });
    const auto att_re = ParseJson(c2.WaitResponse("att-re"));
    REQUIRE(att_re.GetBool("success") == true);
    CHECK(JsonPath(att_re, "data").GetBool("reused") == true);
    const auto snap = ParseJson(c2.WaitEvent("snapshot"));
    const auto s = RequireField(snap, "snapshot");
    CHECK(RequireArray(s, "pending_interactions").empty());
    CHECK(s.GetBool("turn_settled") == true);
    CHECK(s.GetString("last_outcome") == "aborted");
  }

  // Now that the session is detached and turn-settled, --idle-ttl (400ms)
  // reaps it cleanly.
  PumpMs(loop, 500ms);
  {
    HostTestClient ctl{loop};
    REQUIRE(ctl.ConnectUnix(daemon.sock));
    ctl.SendRequest("ls-end", "daemon_list_sessions");
    const auto ls = ParseJson(ctl.WaitResponse("ls-end"));
    CHECK(RequireArray(JsonPath(ls, "data"), "sessions").empty());
  }
}

TEST_CASE(
    "Resident Daemon Host Protocol: concurrent daemon_fork_session while "
    "blocked on Tool Approval and unhosted disk fork") {
  IsolatedCliEnv cli;
  TempDir wt2;
  EventLoop loop;

  const std::string sse_dir = cli.Root() + "/mock_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse", MakeMockSimpleText("Turn 1 committed."));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeMockBashTurn("call_bash_fork", "echo approved-after-fork"));
  WriteFile(sse_dir + "/turn-2.sse",
            MakeMockSimpleText("Turn 2 finished after approval."));

  ScopedTestDaemon daemon{
      loop,
      cli,
      {"--no-mcp"},
      {"PIKE_MOCK_SSE_DIR=" + sse_dir,
       "PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
       "\"context_window\":128000}]"}};

  std::string source_locator;
  std::string turn1_id;
  std::string cursor_t1;

  // Attach Client A to a keyed persisted session with approval_required.
  {
    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));
    c.SendRequest("att-src", "daemon_attach", [&](json::Writer& w) {
      w.Field("key", "src-key");
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "full");
      w.BeginObject("session_spec");
      w.Field("session_mode", "new");
      w.Field("cwd", cli.Root());
      w.Field("provider", "mock");
      w.Field("model", "mock/mock-a");
      w.Field("no_mcp", true);
      w.BeginObject("execution_policy");
      w.Field("preset", "approval_required");
      w.EndObject();
      w.EndObject();
    });
    const auto att = ParseJson(c.WaitResponse("att-src"));
    REQUIRE(att.GetBool("success") == true);
    bool has_fork_session = false;
    bool has_concurrent_fork = false;
    for (const auto& elem :
         RequireArray(RequireField(att, "data"), "capabilities")) {
      const auto sv = elem.AsString();
      if (sv && *sv == "fork_session") has_fork_session = true;
      if (sv && *sv == "concurrent_fork") has_concurrent_fork = true;
    }
    CHECK(has_fork_session);
    CHECK_FALSE(has_concurrent_fork);
    (void)c.WaitEvent("snapshot");

    // Turn 1: complete normally.
    c.SendRequest("p1", "submit_prompt",
                  [](json::Writer& w) { w.Field("prompt", "first turn"); });
    REQUIRE(ParseJson(c.WaitResponse("p1")).GetBool("success") == true);
    (void)c.WaitPatch("run_finished");

    c.SendRequest("snap-1", "get_snapshot", [](json::Writer& w) {
      w.Field("history_projection", "full");
    });
    const auto snap1 = RequireField(
        RequireField(ParseJson(c.WaitResponse("snap-1")), "data"), "snapshot");
    source_locator =
        std::string{snap1.GetString("session_locator").value_or("")};
    turn1_id = std::string{snap1.GetString("last_turn_id").value_or("")};
    cursor_t1 = std::string{snap1.GetString("active_cursor").value_or("")};
    REQUIRE_FALSE(source_locator.empty());
    REQUIRE_FALSE(turn1_id.empty());
    REQUIRE_FALSE(cursor_t1.empty());

    // Turn 2: start run and wait until blocked on Tool Approval.
    c.SendRequest("p2", "submit_prompt",
                  [](json::Writer& w) { w.Field("prompt", "second turn"); });
    REQUIRE(ParseJson(c.WaitResponse("p2")).GetBool("success") == true);
    const auto hr = ParseJson(c.WaitHostRequest("tool_approval"));
    const std::string hr_id = std::string{hr.GetString("id").value_or("")};
    REQUIRE_FALSE(hr_id.empty());

    // While Client A is blocked on Tool Approval, Client B forks concurrently
    // by source_key AND by source_locator!
    {
      HostTestClient ctl{loop};
      REQUIRE(ctl.ConnectUnix(daemon.sock));

      ctl.SendRequest("fork-key", "daemon_fork_session", [&](json::Writer& w) {
        w.Field("source_key", "src-key");
        w.Field("up_to_turn_id", turn1_id);
        w.Field("target_cwd", wt2.Path());
      });
      const auto fk = ParseJson(ctl.WaitResponse("fork-key"));
      REQUIRE(fk.GetBool("success") == true);
      const auto fk_data = RequireField(fk, "data");
      const std::string fk_loc =
          std::string{fk_data.GetString("session_locator").value_or("")};
      CHECK_FALSE(fk_data.GetString("session_id").value_or("").empty());
      CHECK_FALSE(fk_loc.empty());
      CHECK(fk_loc != source_locator);
      CHECK(fk_data.GetString("active_cursor") == cursor_t1);

      // Verify forked session metadata via public SessionDirectory seam.
      const std::string fk_id =
          std::string{fk_data.GetString("session_id").value_or("")};
      const auto listed = pike::session::ListPersistedSessions(
          std::filesystem::path{fk_loc}.parent_path().string(), wt2.Path());
      REQUIRE(listed.has_value());
      const auto it = std::find_if(listed->begin(), listed->end(),
                                   [&](const pike::session::SessionSummary& s) {
                                     return s.path == fk_loc;
                                   });
      REQUIRE(it != listed->end());
      CHECK(it->session_id == fk_id);
      CHECK(it->cwd == wt2.Path());
      CHECK(it->parent_session_path == source_locator);

      // Fork concurrently by source_locator while source is still hosted and
      // blocked on Tool Approval.
      ctl.SendRequest("fork-loc", "daemon_fork_session", [&](json::Writer& w) {
        w.Field("source_locator", source_locator);
        w.Field("target_cwd", wt2.Path());
      });
      const auto fl = ParseJson(ctl.WaitResponse("fork-loc"));
      REQUIRE(fl.GetBool("success") == true);
      CHECK_FALSE(RequireField(fl, "data")
                      .GetString("session_locator")
                      .value_or("")
                      .empty());
    }

    // Also verify attached Host Protocol `fork_session` while blocked!
    c.SendRequest("fork-attached", "fork_session", [&](json::Writer& w) {
      w.Field("up_to_turn_id", turn1_id);
      w.Field("target_cwd", wt2.Path());
    });
    const auto fa = ParseJson(c.WaitResponse("fork-attached"));
    REQUIRE(fa.GetBool("success") == true);
    CHECK(RequireField(fa, "data").GetString("active_cursor") == cursor_t1);

    // Approve the tool call and verify the source run finishes undisturbed!
    c.SendHostResponseOk(
        hr_id, [](json::Writer& w) { w.Field("decision", "accept"); });
    const auto fin2 = ParseJson(c.WaitPatch("run_finished"));
    CHECK(JsonPath(fin2, "patch").GetString("outcome") == "completed");
  }

  // Close the hosted session so source_locator is now unhosted on disk.
  {
    HostTestClient ctl{loop};
    REQUIRE(ctl.ConnectUnix(daemon.sock));
    ctl.SendRequest("close-src", "daemon_close_session",
                    [](json::Writer& w) { w.Field("key", "src-key"); });
    REQUIRE(ParseJson(ctl.WaitResponse("close-src")).GetBool("success") ==
            true);

    // Unhosted disk fork by source_locator + up_to_entry_id.
    ctl.SendRequest("fork-disk", "daemon_fork_session", [&](json::Writer& w) {
      w.Field("source_locator", source_locator);
      w.Field("up_to_entry_id", cursor_t1);
      w.Field("target_cwd", wt2.Path());
    });
    const auto fd = ParseJson(ctl.WaitResponse("fork-disk"));
    REQUIRE(fd.GetBool("success") == true);
    CHECK(RequireField(fd, "data").GetString("active_cursor") == cursor_t1);

    // Error cases: missing source, unknown source_key.
    ctl.SendRequest("fork-missing", "daemon_fork_session",
                    [](json::Writer& w) { w.Field("target_cwd", "/tmp"); });
    const auto fm = ParseJson(ctl.WaitResponse("fork-missing"));
    CHECK(fm.GetBool("success") == false);
    CHECK(fm.GetString("error_code") == "invalid_argument");

    ctl.SendRequest("fork-unknown", "daemon_fork_session", [](json::Writer& w) {
      w.Field("source_key", "no-such-session");
    });
    const auto fu = ParseJson(ctl.WaitResponse("fork-unknown"));
    CHECK(fu.GetBool("success") == false);
    CHECK(fu.GetString("error_code") == "not_found");
  }
}

TEST_CASE(
    "Resident Daemon: metadata_only attach stays lightweight while "
    "get_history hydrates deferred pre-compaction records on demand") {
  IsolatedCliEnv cli;
  EventLoop loop;

  // Build a compacted JSONL v4 session large enough to trigger lazy loading
  // (has_deferred_prefix == true) with a label.
  const std::string sdir = cli.Root() + "/sessions";
  CreateDirectories(sdir);
  const std::string locator = sdir + "/lazy-daemon-history.jsonl";
  std::string body =
      pike::session::EncodeSessionHeaderJson(
          "sess-daemon-lazy", "2026-01-01T00:00:00.000Z", cli.Root()) +
      "\n";
  std::string prev;
  auto push = [&](const std::string& id,
                  const pike::session::ConversationRecord& rec,
                  std::string_view tid = {}) {
    body += pike::session::EncodeSessionEntryJson(
        id, prev, "2026-01-01T00:00:01.000Z", rec, tid);
    body.push_back('\n');
    prev = id;
  };
  push("g0",
       pike::session::SessionGenesisRecord{.content = "sys", .timestamp_ms = 1},
       "turn-0");
  push("store",
       pike::session::CodemodeStoreRecord{.writes = {{"turn_id", "42"}}});
  const std::string payload(16384U, 'h');
  std::string first_kept;
  for (int i = 0; i < 72; ++i) {
    const std::string tid =
        i == 2 ? "escaped-\"turn" : "turn-" + std::to_string(i);
    const std::string uid = "u" + std::to_string(i);
    if (i == 70) first_kept = uid;
    push(uid,
         pike::session::UserPromptRecord{.text = "hist-p" + std::to_string(i),
                                         .timestamp_ms = 10 + i},
         tid);
    push(
        "a" + std::to_string(i),
        pike::session::AssistantTurnRecord{.text = "hist-r" + std::to_string(i),
                                           .stop_reason = "stop",
                                           .timestamp_ms = 11 + i},
        tid);
    push("t" + std::to_string(i),
         pike::session::ToolExecutionRecord{
             .tool_call_id = "c" + std::to_string(i),
             .tool_name = "read",
             .content = payload,
             .timestamp_ms = 12 + i},
         tid);
  }
  push("cmp1",
       pike::session::CompactionBoundaryRecord{
           .summary = "daemon-lazy-sum",
           .compacted_record_count = 210,
           .first_kept_record_id = first_kept,
           .tokens_before = 80000,
           .provider = "mock",
           .model = "mock-model"},
       "turn-cmp");
  push("lbl1", pike::session::LabelRecord{.target_id = "cmp1",
                                          .label = "checkpoint-1"});
  push("u_tail",
       pike::session::UserPromptRecord{.text = "tail-q", .timestamp_ms = 900},
       "turn-tail");
  push(
      "a_tail",
      pike::session::AssistantTurnRecord{.text = "tail-a", .timestamp_ms = 901},
      "turn-tail");
  WriteFile(locator, body);

  ScopedTestDaemon daemon{loop, cli, {"--max-sessions", "4"}};
  HostTestClient c{loop};
  REQUIRE(c.ConnectUnix(daemon.sock));
  c.SendRequest("att", "daemon_attach", [&](json::Writer& w) {
    w.Field("key", "lazy-hist-key");
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "metadata_only");
    w.BeginObject("session_spec");
    w.Field("session_mode", "open");
    w.Field("session_arg", locator);
    w.Field("session_dir", sdir);
    w.Field("cwd", cli.Root());
    w.Field("provider", "mock");
    w.Field("no_mcp", true);
    w.EndObject();
  });
  const auto att_r = ParseJson(c.WaitResponse("att"));
  REQUIRE(att_r.GetBool("success") == true);
  CHECK(JsonPath(att_r, "data").GetString("history_projection") ==
        "metadata_only");

  // Initial attach snapshot stays lightweight on metadata_only with deferred
  // pre-compaction prefix untouched.
  const auto snap0 = ParseJson(c.WaitEvent("snapshot"));
  CHECK(snap0.GetString("history_projection") == "metadata_only");
  const auto s0 = RequireField(snap0, "snapshot");
  CHECK(s0.GetBool("has_deferred_prefix") == true);
  CHECK(s0.GetString("active_cursor") == "a_tail");
  CHECK(RequireArray(s0, "records").empty());
  CHECK(RequireArray(s0, "lineage").empty());
  CHECK(RequireArray(s0, "labels").empty());

  const auto retained_ids = [](const json::Value& snapshot) {
    std::vector<std::string> ids;
    for (const auto& id : RequireArray(snapshot, "retained_turn_ids")) {
      REQUIRE(id.AsString() != nullptr);
      ids.push_back(*id.AsString());
    }
    return ids;
  };
  const auto first_ids = retained_ids(s0);
  c.SendRequest("window", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "active_window");
  });
  const auto window =
      JsonPath(ParseJson(c.WaitResponse("window")), "data", "snapshot");
  CHECK(window.GetBool("has_deferred_prefix") == true);
  CHECK(retained_ids(window) == first_ids);
  CHECK(std::ranges::find(first_ids, "42") == first_ids.end());

  c.SendRequest("new", "new_session");
  REQUIRE(ParseJson(c.WaitResponse("new")).GetBool("success") == true);
  const auto fresh =
      JsonPath(ParseJson(c.WaitPatch("session_replaced")), "patch");
  CHECK(retained_ids(fresh).empty());
  c.SendRequest("resume", "resume_session", [&](json::Writer& w) {
    w.Field("session_path_or_id", locator);
  });
  REQUIRE(ParseJson(c.WaitResponse("resume")).GetBool("success") == true);
  const auto resumed =
      JsonPath(ParseJson(c.WaitPatch("session_replaced")), "patch");
  CHECK(resumed.GetBool("has_deferred_prefix") == true);
  const auto resumed_ids = retained_ids(resumed);

  // On-demand get_history invokes EnsureFullHistoryLoaded() and returns full
  // active-branch records, lineage, labels, and pending_interactions.
  c.SendRequest("gh", "get_history");
  const auto gh_r = ParseJson(c.WaitResponse("gh"));
  REQUIRE(gh_r.GetBool("success") == true);
  CHECK(JsonPath(gh_r, "data").GetString("history_projection") == "full");
  const auto full_s = JsonPath(gh_r, "data", "snapshot");
  CHECK(full_s.GetBool("has_deferred_prefix") == false);
  CHECK(full_s.GetString("active_cursor") == "a_tail");
  const auto full_ids = retained_ids(full_s);
  REQUIRE(full_ids.size() == 74U);
  CHECK(full_ids[2] == "escaped-\"turn");
  CHECK(first_ids.size() == full_ids.size());
  CHECK(first_ids == full_ids);
  CHECK(resumed_ids == full_ids);
  const auto full_records = RequireArray(full_s, "records");
  const auto full_lineage = RequireArray(full_s, "lineage");
  CHECK(full_records.size() >= 218U);
  CHECK(full_lineage.size() >= 218U);
  CHECK(RequireArray(full_s, "labels").size() == 1U);
  CHECK(RequireArray(full_s, "pending_interactions").empty());

  // Routine get_snapshot without override keeps this attachment on
  // metadata_only.
  c.SendRequest("gs", "get_snapshot");
  const auto gs_r = ParseJson(c.WaitResponse("gs"));
  REQUIRE(gs_r.GetBool("success") == true);
  CHECK(JsonPath(gs_r, "data").GetString("history_projection") ==
        "metadata_only");
  const auto current = JsonPath(gs_r, "data", "snapshot");
  CHECK(RequireArray(current, "records").empty());
  CHECK(RequireArray(current, "lineage").empty());
  CHECK(retained_ids(current) == first_ids);
}
