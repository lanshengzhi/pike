#include "PikeE2ERunner.hpp"
#include "RpcClient.hpp"
#include "TestDsl.hpp"
#include "pike/cli/DaemonCommand.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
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

testing::HttpResponseScript RpcDaemonTextResponse(
    std::string_view text, std::string_view stop_reason = "end_turn") {
  return StreamBuilder{}
      .AnthropicMessageStart(17)
      .AnthropicText(0, text)
      .Event("content_block_stop", R"({"type":"content_block_stop","index":0})")
      .AnthropicMessageDelta(stop_reason, 9)
      .AnthropicMessageStop()
      .Response();
}

testing::HttpResponseScript RpcDaemonBashToolResponse(
    std::string_view tool_id, std::string_view json_args) {
  const std::array<std::string_view, 1> parts{json_args};
  return StreamBuilder{}
      .AnthropicMessageStart(17)
      .AnthropicToolUse(0, tool_id, "bash", parts)
      .AnthropicMessageDelta("tool_use", 9)
      .AnthropicMessageStop()
      .Response();
}

struct RunningRpcTestDaemon {
  EventLoop& loop;
  ProcDriver procs;
  std::string sock{};
  OpId op{0};
  bool exited{false};
  int exit_code{-1};
  std::string stderr_text{};

  RunningRpcTestDaemon(EventLoop& l, const IsolatedCliEnv& cli,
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

  ~RunningRpcTestDaemon() {
    if (!exited) {
      (void)procs.CancelAll();
      (void)loop.RunUntil(op, EventLoop::Now() + 2s);
    }
  }
};

// Non-blocking AF_UNIX client driven on the test's EventLoop so in-process
// DaemonServer and LoopbackHttpServer keep pumping while waiting for replies.
class LoopUnixClient {
 public:
  LoopUnixClient(EventLoop& loop, std::string_view sock_path) : loop_(loop) {
    fd_.Reset(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    REQUIRE(fd_.Valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    REQUIRE(sock_path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, sock_path.data(), sock_path.size());
    const int rc = ::connect(
        fd_.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    REQUIRE((rc == 0 || errno == EINPROGRESS));
  }

  ~LoopUnixClient() { Close(); }
  LoopUnixClient(const LoopUnixClient&) = delete;
  LoopUnixClient& operator=(const LoopUnixClient&) = delete;

  void SendLine(std::string_view line) {
    REQUIRE(fd_.Valid());
    out_.append(line);
    out_.push_back('\n');
    FlushPending();
  }

  void ShutdownWrite() {
    FlushPending();
    if (fd_.Valid()) {
      (void)::shutdown(fd_.Get(), SHUT_WR);
    }
  }

  void Close() noexcept { fd_.Close(); }

  std::optional<std::string> ReadLine(std::chrono::milliseconds timeout = 5s) {
    if (auto cached = TakeBufferedLine()) return cached;
    if (!fd_.Valid()) return std::nullopt;
    std::optional<std::string> result;
    const OpId done = loop_.CreateOp();
    const auto reg = loop_.RegisterFd(
        fd_.Get(), EPOLLIN | EPOLLRDHUP | (!out_.empty() ? EPOLLOUT : 0U),
        [&](std::uint32_t ev) {
          if ((ev & EPOLLOUT) != 0U) {
            TryWriteOnce();
            if (out_.empty()) {
              (void)loop_.ModifyFd(fd_.Get(), EPOLLIN | EPOLLRDHUP);
            }
          }
          if ((ev & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) != 0U) {
            char buf[8192];
            for (;;) {
              const ssize_t n = ::read(fd_.Get(), buf, sizeof(buf));
              if (n > 0) {
                in_.append(buf, static_cast<std::size_t>(n));
                if (!result.has_value()) {
                  result = TakeBufferedLine();
                  if (result.has_value()) {
                    loop_.Complete(done);
                    return;
                  }
                }
                continue;
              }
              if (n == 0) {
                if (!result.has_value()) result = TakeBufferedLine();
                loop_.Complete(done);
                return;
              }
              if (errno == EINTR) continue;
              if (errno == EAGAIN || errno == EWOULDBLOCK) break;
              loop_.Complete(done);
              return;
            }
          }
          if ((ev & EPOLLERR) != 0U && !loop_.IsComplete(done)) {
            loop_.Complete(done);
          }
        });
    REQUIRE(reg.has_value());
    (void)loop_.RunUntil(done, EventLoop::Now() + timeout);
    (void)loop_.RemoveFd(fd_.Get());
    return result;
  }

  std::vector<json::Value> ReadUntil(
      const std::function<bool(const json::Value&)>& pred,
      std::chrono::milliseconds timeout = 5s) {
    std::vector<json::Value> docs;
    const auto dl = EventLoop::Now() + timeout;
    while (EventLoop::Now() < dl) {
      const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
          dl - EventLoop::Now());
      auto line = ReadLine(rem.count() > 0 ? rem : 1ms);
      if (!line.has_value()) break;
      auto doc = ParseJson(*line);
      const bool done = pred(doc);
      docs.push_back(std::move(doc));
      if (done) break;
    }
    return docs;
  }

 private:
  void TryWriteOnce() {
    while (!out_.empty() && fd_.Valid()) {
      const ssize_t n = ::write(fd_.Get(), out_.data(), out_.size());
      if (n > 0) {
        out_.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      break;
    }
  }

  void FlushPending() {
    TryWriteOnce();
    if (out_.empty() || !fd_.Valid()) return;
    const OpId done = loop_.CreateOp();
    REQUIRE(loop_
                .RegisterFd(fd_.Get(), EPOLLOUT,
                            [&](std::uint32_t) {
                              TryWriteOnce();
                              if (out_.empty()) loop_.Complete(done);
                            })
                .has_value());
    REQUIRE(loop_.RunUntil(done, EventLoop::Now() + 5s).has_value());
    (void)loop_.RemoveFd(fd_.Get());
  }

  std::optional<std::string> TakeBufferedLine() {
    while (true) {
      const auto nl = in_.find('\n');
      if (nl == std::string::npos) return std::nullopt;
      std::string line = in_.substr(0, nl);
      in_.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) return line;
    }
  }

  EventLoop& loop_;
  UniqueFd fd_{};
  std::string out_{};
  std::string in_{};
};

}  // namespace

TEST_CASE("DaemonServer in-process: daemon_attach_rpc lifecycle and teardown") {
  IsolatedCliEnv cli;
  ScopedEnv cfg_env("PIKE_CONFIG_DIR", cli.ConfigDir());
  ScopedEnv data_env("PIKE_DATA_DIR", cli.DataDir());
  ScopedEnv state_env("PIKE_STATE_DIR", cli.StateDir());
  ScopedEnv home_env("HOME", cli.Root());

  EventLoop loop;
  bool hang_seen = false;
  testing::LoopbackHttpServer http{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        if (req.find("hang-forever") != std::string_view::npos) {
          hang_seen = true;
          return testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .hang = true,
          };
        }
        return RpcDaemonTextResponse("rpc-inproc-ok");
      }};
  REQUIRE(http.ok());
  cli.WriteConfig(
      R"({"default_model":"local/one","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      http.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000},{"id":"two","context_window":200000}]}}})");

  const std::string sock = cli.Root() + "/inproc-rpc.sock";
  DaemonServer::Options opts{};
  opts.socket_path = sock;
  opts.runtime.offline = true;
  opts.runtime.tools.no_mcp = true;
  opts.runtime.tools.no_tools = true;
  opts.runtime.resources.no_context_files = true;
  opts.runtime.resources.no_skills = true;
  opts.runtime.resources.no_prompt_templates = true;
  opts.runtime.resources.no_themes = true;

  DaemonServer server{loop, std::move(opts)};
  REQUIRE(server.Start().has_value());

  SUBCASE("attach, RPC passthrough, keyed exclusivity, and clean half-close") {
    LoopUnixClient c1{loop, sock};
    c1.SendLine(
        R"({"id":"a1","type":"daemon_attach_rpc","key":"k-rpc","cwd":")" +
        cli.Root() + R"(","session_mode":"in_memory"})");
    const auto ack_line = c1.ReadLine();
    REQUIRE(ack_line.has_value());
    const auto ack = ParseJson(*ack_line);
    CHECK(ack.GetString("command") == "daemon_attach_rpc");
    CHECK(ack.GetBool("success") == true);
    CHECK(JsonPath(ack, "data").GetString("key") == "k-rpc");
    CHECK(JsonPath(ack, "data").GetBool("reused") == false);

    // Raw RPC v1 passthrough: get_state + prompt.
    c1.SendLine(R"({"id":"st1","type":"get_state"})");
    const auto st_line = c1.ReadLine();
    REQUIRE(st_line.has_value());
    const auto st = ParseJson(*st_line);
    CHECK(st.GetString("command") == "get_state");
    CHECK(st.GetBool("success") == true);

    c1.SendLine(R"({"id":"p1","type":"prompt","message":"hello rpc"})");
    const auto pdocs = c1.ReadUntil([](const json::Value& d) {
      return d.GetString("type") == "agent_settled";
    });
    REQUIRE_FALSE(pdocs.empty());
    CHECK(pdocs.back().GetString("type") == "agent_settled");

    // Second concurrent client attaching to same key must be rejected as busy.
    LoopUnixClient c2{loop, sock};
    c2.SendLine(
        R"({"id":"a2","type":"daemon_attach_rpc","key":"k-rpc","cwd":")" +
        cli.Root() + R"(","session_mode":"in_memory"})");
    const auto busy_line = c2.ReadLine();
    REQUIRE(busy_line.has_value());
    const auto busy = ParseJson(*busy_line);
    CHECK(busy.GetBool("success") == false);
    CheckHas(*busy.GetString("error"), "busy");
    c2.Close();

    // Send a final get_messages and immediately half-close (SHUT_WR):
    // server must flush the response before closing the socket!
    c1.SendLine(R"({"id":"m1","type":"get_messages"})");
    c1.ShutdownWrite();
    const auto msg_line = c1.ReadLine();
    REQUIRE(msg_line.has_value());
    const auto msg = ParseJson(*msg_line);
    CHECK(msg.GetString("command") == "get_messages");
    CHECK(msg.GetBool("success") == true);
    CHECK(RequireArray(RequireField(msg, "data"), "messages").size() >= 2U);
    // Server closes socket cleanly after flushing on half-close.
    CHECK_FALSE(c1.ReadLine(2000ms).has_value());
    c1.Close();
    REQUIRE(PumpLoopFor(loop, 30ms, 1s).has_value());
    // Keyed session stays warm after client detach.
    CHECK(server.CurrentStats().active_sessions == 1U);
  }

  SUBCASE("teardown while RPC clients are attached with active in-flight run") {
    // Attach both an ephemeral and a keyed RPC client, start an active
    // streaming prompt on the keyed client, then destroy/Stop DaemonServer
    // directly (exercising RAII teardown order under ASan/UBSan).
    LoopUnixClient keyed{loop, sock};
    keyed.SendLine(
        R"({"id":"a1","type":"daemon_attach_rpc","key":"k-teardown","cwd":")" +
        cli.Root() + R"(","session_mode":"in_memory"})");
    const auto k_ack = keyed.ReadLine();
    REQUIRE(k_ack.has_value());
    REQUIRE(ParseJson(*k_ack).GetBool("success") == true);

    LoopUnixClient eph{loop, sock};
    eph.SendLine(R"({"id":"a2","type":"daemon_attach_rpc","cwd":")" +
                 cli.Root() + R"(","session_mode":"in_memory"})");
    const auto e_ack = eph.ReadLine();
    REQUIRE(e_ack.has_value());
    REQUIRE(ParseJson(*e_ack).GetBool("success") == true);

    keyed.SendLine(R"({"id":"p1","type":"prompt","message":"hang-forever"})");
    REQUIRE(PumpUntil(loop, [&] { return hang_seen; }, 3000ms));
    CHECK(server.CurrentStats().active_sessions == 2U);
    CHECK(server.CurrentStats().connected_clients == 2U);

    // Direct server Stop() while both RPC hosts and in-flight HTTP run exist.
    server.Stop();
    CHECK_FALSE(server.IsRunning());
    CHECK(server.CurrentStats().active_sessions == 0U);
    CHECK(server.CurrentStats().connected_clients == 0U);
  }

  SUBCASE("force-closing keyed session detaches attached RPC client safely") {
    LoopUnixClient attached{loop, sock};
    attached.SendLine(
        R"({"id":"a1","type":"daemon_attach_rpc","key":"k-force","cwd":")" +
        cli.Root() + R"(","session_mode":"in_memory"})");
    const auto ack = attached.ReadLine();
    REQUIRE(ack.has_value());
    REQUIRE(ParseJson(*ack).GetBool("success") == true);

    hang_seen = false;
    attached.SendLine(
        R"({"id":"p1","type":"prompt","message":"hang-forever"})");
    REQUIRE(PumpUntil(loop, [&] { return hang_seen; }, 3000ms));

    // Without force, daemon_close_session rejects while RPC client is attached.
    LoopUnixClient ctrl{loop, sock};
    ctrl.SendLine(
        R"({"id":"c1","type":"daemon_close_session","key":"k-force"})");
    const auto rej = ctrl.ReadLine();
    REQUIRE(rej.has_value());
    CHECK(ParseJson(*rej).GetBool("success") == false);

    // With force: true, daemon detaches the RPC client and closes the session
    // cleanly with zero use-after-free.
    ctrl.SendLine(
        R"({"id":"c2","type":"daemon_close_session","key":"k-force","force":true})");
    const auto ok = ctrl.ReadLine();
    REQUIRE(ok.has_value());
    CHECK(ParseJson(*ok).GetBool("success") == true);
    CHECK(server.CurrentStats().active_sessions == 0U);
    // Drain any events already written before force-close and confirm server
    // closed the attached client socket cleanly (reaches EOF).
    bool saw_eof = false;
    for (int i = 0; i < 32; ++i) {
      if (!attached.ReadLine(1000ms).has_value()) {
        saw_eof = true;
        break;
      }
    }
    CHECK(saw_eof);
  }

  server.Stop();
}

TEST_CASE(
    "Daemon RPC E2E: full --mode rpc command and streaming event parity") {
  IsolatedCliEnv cli;
  EventLoop loop;
  bool slow_started = false;
  std::vector<std::string> seen_requests;
  testing::LoopbackHttpServer http{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        seen_requests.emplace_back(req);
        // Check newest prompt markers first since session history accumulates.
        if (req.find("launch-bg") != std::string_view::npos) {
          if (req.find("tool_result") != std::string_view::npos) {
            return RpcDaemonTextResponse("bg-launched-ok");
          }
          return RpcDaemonBashToolResponse(
              "call_daemon_bg",
              R"({"command":"echo daemon-bg-started; sleep 10","background":true})");
        }
        if (req.find("steer-trigger") != std::string_view::npos) {
          if (req.find("follow-later") != std::string_view::npos) {
            return RpcDaemonTextResponse("followup-reply");
          }
          if (req.find("steer-now") != std::string_view::npos) {
            return RpcDaemonTextResponse("steered-reply");
          }
          // Slow second chunk so client can queue steer + follow_up mid-run.
          const std::string c1 =
              StreamBuilder{}.AnthropicMessageStart(17).Build();
          const std::string c2 =
              StreamBuilder{}
                  .AnthropicText(0, "initial-slow-reply")
                  .Event("content_block_stop",
                         R"({"type":"content_block_stop","index":0})")
                  .AnthropicMessageDelta("end_turn", 9)
                  .AnthropicMessageStop()
                  .Build();
          return testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks = {c1, c2},
              .chunk_delays_ms = {0, 250},
          };
        }
        if (req.find("abort-slow") != std::string_view::npos) {
          slow_started = true;
          return testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .hang = true,
          };
        }
        return RpcDaemonTextResponse("daemon-rpc-ok");
      }};
  REQUIRE(http.ok());
  cli.WriteConfig(
      R"({"default_model":"local/one","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      http.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000,"reasoning_levels":["low","medium","high"]},{"id":"two","context_window":200000,"reasoning_levels":["low","medium","high"]}]}}})");

  RunningRpcTestDaemon daemon{loop, cli};
  auto daemon_requests = [&]() -> std::uint64_t {
    const auto st = RunPikeOnLoop(
        loop, {"daemon", "status", "--socket", daemon.sock, "--json"},
        cli.Env(), cli.Root());
    REQUIRE(st.exit_code == 0);
    return JsonPath(ParseJson(st.stdout_text), "data")
        .GetUint64("requests_handled")
        .value_or(0U);
  };

  const std::uint64_t before = daemon_requests();

  RpcClient proc({"--mode", "rpc", "--daemon=on", "--daemon-socket",
                  daemon.sock, "--no-session", "--no-mcp"},
                 cli.Env(), cli.Root(), &loop);

  // 1. State query + prompt + streaming events + get_messages.
  const auto st = proc.Request(R"({"id":"st1","type":"get_state"})", "st1");
  REQUIRE(st.GetBool("success") == true);
  CHECK(JsonPath(st, "data").GetBool("isStreaming") == false);

  proc.SendLine(R"({"id":"p1","type":"prompt","message":"hello daemon rpc"})");
  const auto pdocs = proc.ReadUntilType("agent_settled", 10000);
  CHECK(std::ranges::any_of(pdocs, [](const auto& d) {
    return d.GetString("type") == "message_update";
  }));
  const auto msgs = proc.Request(R"({"id":"m1","type":"get_messages"})", "m1");
  REQUIRE(msgs.GetBool("success") == true);
  CHECK(RequireArray(RequireField(msgs, "data"), "messages").size() >= 2U);

  // 2. Abort an in-flight prompt cleanly.
  slow_started = false;
  proc.SendLine(R"({"id":"p_ab","type":"prompt","message":"abort-slow"})");
  REQUIRE(PumpUntil(loop, [&] { return slow_started; }, 3000ms));
  proc.SendLine(R"({"id":"ab1","type":"abort"})");
  const auto ab_docs = proc.ReadThroughId("ab1", 10000);
  CHECK(ab_docs.back().GetBool("success") == true);
  CHECK(std::ranges::any_of(ab_docs, [](const auto& d) {
    return d.GetString("type") == "agent_settled" &&
           d.GetBool("aborted") == true;
  }));

  // 3. Steering & follow-up during an active prompt.
  proc.SendLine(R"({"id":"p_st","type":"prompt","message":"steer-trigger"})");
  (void)proc.ReadThroughId("p_st", 5000);
  proc.SendLines({
      R"({"id":"st_q","type":"steer","message":"steer-now"})",
      R"({"id":"fu_q","type":"follow_up","message":"follow-later"})",
  });
  const auto q_docs = proc.ReadUntilType("agent_settled", 10000);
  const auto* st_ack = FindRpcResponse(q_docs, "st_q");
  const auto* fu_ack = FindRpcResponse(q_docs, "fu_q");
  REQUIRE(st_ack != nullptr);
  REQUIRE(fu_ack != nullptr);
  CHECK(st_ack->GetBool("success") == true);
  CHECK(fu_ack->GetBool("success") == true);
  const auto after_q =
      proc.Request(R"({"id":"m_q","type":"get_messages"})", "m_q");
  REQUIRE(after_q.GetBool("success") == true);
  const std::string after_q_str = json::Write(after_q);
  CheckHas(after_q_str, "steered-reply");
  CheckHas(after_q_str, "followup-reply");

  // 4. Background jobs: launch via bash(background: true), observe in
  // get_state, and stop via stop_background_job.
  proc.SendLine(R"({"id":"p_bg","type":"prompt","message":"launch-bg"})");
  const auto bg_docs = proc.ReadUntilType("agent_settled", 10000);
  CHECK(std::ranges::any_of(bg_docs, [](const auto& d) {
    return d.GetString("type") == "background_job_started" &&
           d.GetString("job_id") == "bg_1";
  }));
  const auto s_bg = proc.Request(R"({"id":"sbg","type":"get_state"})", "sbg");
  REQUIRE(s_bg.GetBool("success") == true);
  CheckBoolFields(RequireField(s_bg, "data"),
                  {{"turn_settled", true}, {"quiescent", false}});
  CHECK(
      RequireArray(RequireField(s_bg, "data"), "active_background_jobs", 1U)[0]
          .GetString("job_id") == "bg_1");

  proc.SendLine(
      R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
  const auto stop_docs = proc.ReadUntilType("background_job_finished", 10000);
  CHECK(stop_docs.back().GetString("job_id") == "bg_1");
  CHECK(stop_docs.back().GetBool("stopped_by_request") == true);

  const auto s_done =
      proc.Request(R"({"id":"sbg2","type":"get_state"})", "sbg2");
  CHECK(JsonPath(s_done, "data").GetBool("quiescent") == true);

  proc.CloseCleanly(false);
  // Verify the daemon actually served ping + daemon_attach_rpc (plus status
  // query itself, so >= before + 3).
  CHECK(daemon_requests() >= before + 3U);
  daemon.Stop(cli);
}

TEST_CASE(
    "Daemon RPC E2E: routing fallback, bypass, exclusivity, drift, cleanup, "
    "and backpressure") {
  IsolatedCliEnv cli;
  EventLoop loop;
  bool slow_started = false;
  std::vector<std::string> seen_requests;
  testing::LoopbackHttpServer http{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        seen_requests.emplace_back(req);
        if (req.find("resume-after-interrupt") != std::string_view::npos) {
          return RpcDaemonTextResponse("resumed-warm-ok");
        }
        if (req.find("hang-forever") != std::string_view::npos) {
          slow_started = true;
          return testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .hang = true,
          };
        }
        return RpcDaemonTextResponse("rpc-routed-ok");
      }};
  REQUIRE(http.ok());
  cli.WriteConfig(
      R"({"default_model":"local/one","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      http.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000,"reasoning_levels":["low","medium","high"]},{"id":"two","context_window":200000,"reasoning_levels":["low","medium","high"]}]}}})");

  RunningRpcTestDaemon daemon{loop, cli};
  auto daemon_requests = [&]() -> std::uint64_t {
    const auto st = RunPikeOnLoop(
        loop, {"daemon", "status", "--socket", daemon.sock, "--json"},
        cli.Env(), cli.Root());
    REQUIRE(st.exit_code == 0);
    return JsonPath(ParseJson(st.stdout_text), "data")
        .GetUint64("requests_handled")
        .value_or(0U);
  };
  auto daemon_sessions = [&]() -> std::size_t {
    const auto st = RunPikeOnLoop(
        loop, {"daemon", "sessions", "--socket", daemon.sock, "--json"},
        cli.Env(), cli.Root());
    REQUIRE(st.exit_code == 0);
    const auto data = JsonPath(ParseJson(st.stdout_text), "data");
    return RequireArray(data, "sessions").size();
  };

  SUBCASE(
      "auto fallback (unreachable + every bypass trigger) and require/"
      "--daemon-key fail-fast") {
    const std::string missing_sock = cli.Root() + "/missing-rpc.sock";

    // Unreachable socket: auto silently falls back locally without spawning.
    {
      RpcClient fb(
          {"--mode", "rpc", "--offline", "--daemon=auto", "--daemon-socket",
           missing_sock, "--no-session", "--no-mcp", "--no-tools"},
          cli.Env(), cli.Root(), &loop);
      const auto st = fb.Request(R"({"id":"s1","type":"get_state"})", "s1");
      CHECK(st.GetBool("success") == true);
      fb.CloseCleanly();
      std::error_code ec;
      CHECK_FALSE(std::filesystem::exists(missing_sock, ec));
    }

    // require (--daemon=on) and --daemon-key fail fast on unreachable socket.
    {
      RpcClient req_fail({"--mode", "rpc", "--daemon=on", "--daemon-socket",
                          missing_sock, "--no-session"},
                         cli.Env(), cli.Root(), &loop);
      const auto [rc, err] = req_fail.CloseStdinAndWait();
      CHECK(rc == 2);
      CHECK_FALSE(err.empty());
    }
    {
      RpcClient key_fail({"--mode", "rpc", "--daemon-key", "k-missing",
                          "--daemon-socket", missing_sock},
                         cli.Env(), cli.Root(), &loop);
      const auto [rc, err] = key_fail.CloseStdinAndWait();
      CHECK(rc == 2);
      CHECK_FALSE(err.empty());
    }

    // --no-daemon overrides PIKE_DAEMON=on.
    {
      RpcClient no_d(
          {"--mode", "rpc", "--offline", "--no-daemon", "--daemon-socket",
           missing_sock, "--no-session", "--no-mcp", "--no-tools"},
          cli.Env({"PIKE_DAEMON=on"}), cli.Root(), &loop);
      const auto st = no_d.Request(R"({"id":"s2","type":"get_state"})", "s2");
      CHECK(st.GetBool("success") == true);
      no_d.CloseCleanly();
    }

    // Prepare bypass fixtures.
    const std::string mock_dir = cli.Root() + "/mock_sse_dir";
    CreateDirectories(mock_dir);
    WriteFile(mock_dir + "/turn-0.sse", ChatTurn("mock-dir-ans"));
    const std::string skill_file = cli.Root() + "/extra-skill.md";
    WriteFile(skill_file, "---\ndescription: extra\n---\nBody.\n");
    const std::string tmpl_file = cli.Root() + "/extra-tmpl.md";
    WriteFile(tmpl_file, "Template $1\n");
    const std::string theme_file = cli.Root() + "/extra-theme.json";
    WriteFile(theme_file, R"({"name":"extra"})");
    const std::string alt_agent = cli.Root() + "/alt_agent";
    CreateDirectories(alt_agent);
    WriteFile(
        alt_agent + "/config.json",
        R"({"default_model":"local/two","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
            http.BaseUrl() +
            R"(","models":[{"id":"two","context_window":200000}]}}})");
    const std::string trace_path = cli.Root() + "/trace.jsonl";

    struct BypassCase {
      const char* name;
      std::vector<std::string> extra_args;
      std::vector<std::string> extra_env;
    };
    const std::vector<BypassCase> cases{
        {"--api-key", {"--model", "local/one", "--api-key", "sk-secret"}, {}},
        {"PIKE_MOCK_SSE", {}, {"PIKE_MOCK_SSE=" + HelloFixturePath()}},
        {"PIKE_MOCK_SSE_DIR", {}, {"PIKE_MOCK_SSE_DIR=" + mock_dir}},
        {"PIKE_TRACE", {}, {"PIKE_TRACE=" + trace_path}},
        {"mismatched --agent-dir", {"--agent-dir", alt_agent}, {}},
        {"--system-prompt", {"--system-prompt", "CUSTOM"}, {}},
        {"--append-system-prompt", {"--append-system-prompt", "APPEND"}, {}},
        {"--skill", {"--skill", skill_file}, {}},
        {"--prompt-template", {"--prompt-template", tmpl_file}, {}},
        {"--theme", {"--theme", theme_file}, {}},
    };
    for (const auto& bc : cases) {
      CAPTURE(bc.name);
      const std::uint64_t before_auto = daemon_requests();
      std::vector<std::string> auto_args{
          "--mode",    "rpc",          "--daemon=auto", "--daemon-socket",
          daemon.sock, "--no-session", "--no-mcp",      "--no-tools"};
      auto_args.insert(auto_args.end(), bc.extra_args.begin(),
                       bc.extra_args.end());
      {
        RpcClient ra(auto_args, cli.Env(bc.extra_env), cli.Root(), &loop);
        const auto st = ra.Request(R"({"id":"s","type":"get_state"})", "s");
        CHECK(st.GetBool("success") == true);
        ra.CloseCleanly(false);
      }
      // At most +2 (1 status ping + 1 daemon_ping for agent_dir check; never
      // +3 for ping + daemon_attach_rpc + status).
      CHECK(daemon_requests() <= before_auto + 2U);

      std::vector<std::string> req_args{
          "--mode",    "rpc",          "--daemon=on", "--daemon-socket",
          daemon.sock, "--no-session", "--no-mcp",    "--no-tools"};
      req_args.insert(req_args.end(), bc.extra_args.begin(),
                      bc.extra_args.end());
      RpcClient rr(req_args, cli.Env(bc.extra_env), cli.Root(), &loop);
      const auto [rc, err] = rr.CloseStdinAndWait();
      CHECK(rc != 0);
      CHECK_FALSE(err.empty());
    }
  }

  SUBCASE(
      "single-client exclusivity (RPC + daemon_run), keyed reuse/switch, and "
      "drift rejection") {
    const std::string alt_cwd = cli.Root() + "/alt_rpc_dir";
    CreateDirectories(alt_cwd);

    // 1. First RPC client creates keyed persisted session `rpc-k1`.
    {
      RpcClient c1({"--mode", "rpc", "--daemon-key", "rpc-k1",
                    "--daemon-socket", daemon.sock, "--no-mcp", "--no-tools"},
                   cli.Env(), cli.Root(), &loop);
      c1.SendLine(R"({"id":"p1","type":"prompt","message":"first-rpc-turn"})");
      (void)c1.ReadUntilType("agent_settled", 10000);

      // Concurrent RPC client targeting the same key must fail as busy.
      {
        RpcClient c2({"--mode", "rpc", "--daemon-key", "rpc-k1",
                      "--daemon-socket", daemon.sock, "--no-mcp", "--no-tools"},
                     cli.Env(), cli.Root(), &loop);
        const auto [rc, err] = c2.CloseStdinAndWait();
        CHECK(rc != 0);
        CheckHas(err, "busy");
      }

      // Concurrent print/daemon_run targeting the same key must also fail busy.
      const auto print_busy = RunPikeOnLoop(
          loop,
          {"-p", "--daemon-key", "rpc-k1", "--daemon-socket", daemon.sock,
           "--no-mcp", "--no-tools", "concurrent-print"},
          cli.Env(), cli.Root());
      CHECK(print_busy.exit_code != 0);
      CheckHas(print_busy.stderr_text, "busy");

      c1.CloseCleanly();
    }
    REQUIRE(PumpLoopFor(loop, 50ms, 1s).has_value());
    CHECK(daemon_sessions() == 1U);

    // 2. Subsequent RPC client reattaches to `rpc-k1` with --model and
    // --thinking switch and sees turn 1 history preserved.
    {
      RpcClient c2({"--mode", "rpc", "--daemon-key", "rpc-k1",
                    "--daemon-socket", daemon.sock, "--no-mcp", "--no-tools",
                    "--model", "local/two", "--thinking", "high"},
                   cli.Env(), cli.Root(), &loop);
      const auto st = c2.Request(R"({"id":"st","type":"get_state"})", "st");
      REQUIRE(st.GetBool("success") == true);
      const auto& d = RequireField(st, "data");
      CHECK(JsonPath(d, "model").GetString("id") == "two");
      CHECK(d.GetString("thinkingLevel") == "high");
      const auto msgs =
          c2.Request(R"({"id":"ms","type":"get_messages"})", "ms");
      REQUIRE(msgs.GetBool("success") == true);
      CheckHas(json::Write(msgs), "first-rpc-turn");
      c2.CloseCleanly();
    }

    // 3. Drift rejection on `rpc-k1` (cwd, --no-session, --tools, --approve,
    // --no-context-files).
    auto check_drift = [&](std::vector<std::string> extra,
                           const std::string& cwd) {
      std::vector<std::string> args{"--mode",          "rpc",
                                    "--daemon-key",    "rpc-k1",
                                    "--daemon-socket", daemon.sock};
      args.insert(args.end(), extra.begin(), extra.end());
      RpcClient bad(args, cli.Env(), cwd, &loop);
      const auto [rc, err] = bad.CloseStdinAndWait();
      CHECK(rc != 0);
      CHECK_FALSE(err.empty());
    };
    check_drift({"--no-mcp", "--no-tools"}, alt_cwd);
    check_drift({"--no-session", "--no-mcp", "--no-tools"}, cli.Root());
    check_drift({"--no-mcp", "--tools", "read"}, cli.Root());
    check_drift({"--no-mcp", "--no-tools", "--approve"}, cli.Root());
    check_drift({"--no-mcp", "--no-tools", "--no-context-files"}, cli.Root());

    // Cross-mode tool-exposure drift: keyed session created via --mode rpc
    // (background_tasks=true) must reject reuse via -p
    // (background_tasks=false).
    const auto print_cross = RunPikeOnLoop(
        loop,
        {"-p", "--daemon-key", "rpc-k1", "--daemon-socket", daemon.sock,
         "--no-mcp", "--no-tools", "drift-cross-mode"},
        cli.Env(), cli.Root());
    CHECK(print_cross.exit_code != 0);
    CheckHas(print_cross.stderr_text, "background");
  }

  SUBCASE(
      "EOF and SIGINT disconnect cleanup (ephemeral reaped, keyed interrupted "
      "and reusable)") {
    // 1. Ephemeral EOF mid-run -> interrupted & immediately reaped.
    {
      slow_started = false;
      RpcClient eph_eof({"--mode", "rpc", "--daemon=on", "--daemon-socket",
                         daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
                        cli.Env(), cli.Root(), &loop);
      eph_eof.SendLine(
          R"({"id":"p1","type":"prompt","message":"hang-forever"})");
      REQUIRE(PumpUntil(loop, [&] { return slow_started; }, 3000ms));
      CHECK(daemon_sessions() == 1U);
      const auto [rc, err] = eph_eof.CloseStdinAndWait();
      INFO("stderr=" << err);
      CHECK(rc == 0);
      REQUIRE(PumpUntil(loop, [&] { return daemon_sessions() == 0U; }, 3000ms));
    }

    // 2. Ephemeral SIGINT mid-run -> exit 130, interrupted & reaped.
    {
      slow_started = false;
      RpcClient eph_sig({"--mode", "rpc", "--daemon=on", "--daemon-socket",
                         daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
                        cli.Env(), cli.Root(), &loop);
      eph_sig.SendLine(
          R"({"id":"p1","type":"prompt","message":"hang-forever"})");
      REQUIRE(PumpUntil(loop, [&] { return slow_started; }, 3000ms));
      CHECK(daemon_sessions() == 1U);
      eph_sig.SendSignal(SIGINT);
      const auto [rc, err] = eph_sig.WaitForExit(/*close_stdin=*/false);
      CHECK(rc == 128 + SIGINT);
      REQUIRE(PumpUntil(loop, [&] { return daemon_sessions() == 0U; }, 3000ms));
    }

    // 3. Keyed SIGINT mid-run -> exit 130, interrupted, detached, kept warm,
    // and reusable by a subsequent RPC client.
    {
      slow_started = false;
      RpcClient k_sig(
          {"--mode", "rpc", "--daemon-key", "k-sig", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
          cli.Env(), cli.Root(), &loop);
      k_sig.SendLine(R"({"id":"p1","type":"prompt","message":"hang-forever"})");
      REQUIRE(PumpUntil(loop, [&] { return slow_started; }, 3000ms));
      k_sig.SendSignal(SIGINT);
      const auto [rc, err] = k_sig.WaitForExit(/*close_stdin=*/false);
      CHECK(rc == 128 + SIGINT);
      REQUIRE(PumpLoopFor(loop, 100ms, 1s).has_value());
      CHECK(daemon_sessions() == 1U);

      // Subsequent RPC client reattaches to `k-sig` and runs cleanly.
      RpcClient k_next(
          {"--mode", "rpc", "--daemon-key", "k-sig", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
          cli.Env(), cli.Root(), &loop);
      k_next.SendLine(
          R"({"id":"p2","type":"prompt","message":"resume-after-interrupt"})");
      const auto docs = k_next.ReadUntilType("agent_settled", 10000);
      CHECK_FALSE(docs.empty());
      const auto msgs =
          k_next.Request(R"({"id":"m2","type":"get_messages"})", "m2");
      CheckHas(json::Write(msgs), "resumed-warm-ok");
      k_next.CloseCleanly();
    }

    // 4. Keyed EOF mid-run -> exit 0, interrupted, detached, kept warm and
    // reusable.
    {
      slow_started = false;
      RpcClient k_eof(
          {"--mode", "rpc", "--daemon-key", "k-eof", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
          cli.Env(), cli.Root(), &loop);
      k_eof.SendLine(R"({"id":"p3","type":"prompt","message":"hang-forever"})");
      REQUIRE(PumpUntil(loop, [&] { return slow_started; }, 3000ms));
      const auto [rc, err] = k_eof.CloseStdinAndWait();
      INFO("stderr=" << err);
      CHECK(rc == 0);
      REQUIRE(PumpLoopFor(loop, 100ms, 1s).has_value());
      CHECK(daemon_sessions() == 2U);

      RpcClient k_check(
          {"--mode", "rpc", "--daemon-key", "k-eof", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
          cli.Env(), cli.Root(), &loop);
      const auto st =
          k_check.Request(R"({"id":"st","type":"get_state"})", "st");
      CHECK(st.GetBool("success") == true);
      CHECK(JsonPath(st, "data").GetBool("isStreaming") == false);
      k_check.CloseCleanly();
    }
  }

  SUBCASE("half-close (SHUT_WR) and large-payload backpressure without loss") {
    // Seed a persisted JSONL session containing > 2 MiB of message text so
    // `get_messages` exceeds Linux pipe buffers (64 KiB) and the bridge
    // high-water mark (256 KiB), forcing non-blocking EAGAIN backpressure on
    // both the daemon Unix socket and the thin-client stdout pipe.
    const std::string big_session = cli.Root() + "/big-session.jsonl";
    const std::string big_payload(std::size_t{2} * 1024U * 1024U, 'X');
    const std::string jsonl =
        session::EncodeSessionHeaderJson("big-sid", "2026-01-01T00:00:00.000Z",
                                         cli.Root()) +
        "\n" +
        session::EncodeSessionEntryJson(
            "u1", "", "2026-01-01T00:00:01.000Z",
            session::UserPromptRecord{.text = "big-question",
                                      .timestamp_ms = 1}) +
        "\n" +
        session::EncodeSessionEntryJson(
            "a1", "u1", "2026-01-01T00:00:02.000Z",
            session::AssistantTurnRecord{.text = big_payload,
                                         .timestamp_ms = 2}) +
        "\n";
    WriteFile(big_session, jsonl);

    // Send `get_messages` WITHOUT a trailing newline and immediately close
    // stdin (half-close SHUT_WR): daemon must flush the trailing line, stream
    // the entire > 2 MiB response under backpressure, and close cleanly.
    RpcClient bp(
        {"--mode", "rpc", "--daemon=on", "--daemon-socket", daemon.sock,
         "--session", big_session, "--no-mcp", "--no-tools"},
        cli.Env(), cli.Root(), &loop);
    bp.SendRaw(R"({"id":"big","type":"get_messages"})");
    bp.CloseStdin();

    // Pause briefly before reading stdout so pipe/socket buffers actually fill
    // and trigger EAGAIN backpressure in both daemon and thin-client bridge.
    REQUIRE(PumpLoopFor(loop, 80ms, 1s).has_value());

    const auto big_line = bp.ReadNextLine(10000);
    REQUIRE(big_line.has_value());
    CHECK(big_line->size() > big_payload.size());
    const auto big_doc = ParseJson(*big_line);
    CHECK(big_doc.GetString("id") == "big");
    CHECK(big_doc.GetString("command") == "get_messages");
    CHECK(big_doc.GetBool("success") == true);
    const auto& msgs = RequireArray(RequireField(big_doc, "data"), "messages");
    REQUIRE(msgs.size() == 2U);
    CHECK(RequireArray(msgs[1], "content")[0].GetString("text") == big_payload);

    const auto [rc, err] = bp.WaitForExit(/*close_stdin=*/false);
    INFO("stderr=" << err);
    CHECK(rc == 0);
    CHECK(err.empty());
  }

  daemon.Stop(cli);
}

TEST_CASE("Daemon E2E: idle TTL expiration and Quiescent-only eviction") {
  IsolatedCliEnv cli;
  EventLoop loop;
  bool slow_started = false;
  bool bg_launched = false;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        if (!bg_launched &&
            req.find("launch-bg-job") != std::string_view::npos) {
          bg_launched = true;
          return RpcDaemonBashToolResponse(
              "call_bg_ttl",
              R"({"command":"echo ttl-bg-started; sleep 30","background":true})");
        }
        if (req.find("slow-queue-turn") != std::string_view::npos) {
          slow_started = true;
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "holding")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 5)
              .AnthropicMessageStop()
              .Response({0, 0, 15000, 0, 0});
        }
        return RpcDaemonTextResponse("ttl-ok");
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"default_model":"local/one","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000}]}}})");

  auto list_session_keys = [&](const std::string& sock) {
    const auto ls =
        RunPikeOnLoop(loop, {"daemon", "sessions", "--socket", sock, "--json"},
                      cli.Env(), cli.Root());
    REQUIRE(ls.exit_code == 0);
    const auto doc = ParseJson(ls.stdout_text);
    const auto* arr = JsonPath(doc, "data").GetArray("sessions");
    std::vector<std::string> keys;
    if (arr != nullptr) {
      for (const auto& item : *arr) {
        if (auto k = item.GetString("key"); k.has_value()) {
          keys.emplace_back(*k);
        }
      }
    }
    return keys;
  };
  auto has_key = [&](const std::string& sock, std::string_view key) {
    const auto keys = list_session_keys(sock);
    return std::ranges::find(keys, key) != keys.end();
  };

  SUBCASE(
      "detached Quiescent keyed session expires while attached stays live") {
    RunningRpcTestDaemon daemon{
        loop,
        cli,
        {"--idle-ttl", "200ms", "--provider", "local", "--model", "local/one",
         "--no-mcp", "--no-tools", "--no-context-files", "--no-skills",
         "--no-prompt-templates", "--no-themes"}};

    // 1. Keep `k-attached` attached via RPC (Quiescent, but attached).
    RpcClient attached(
        {"--mode", "rpc", "--daemon-key", "k-attached", "--daemon-socket",
         daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
        cli.Env(), cli.Root(), &loop);
    const auto st0 =
        attached.Request(R"({"id":"st0","type":"get_state"})", "st0");
    CHECK(st0.GetBool("success") == true);

    // 2. Create detached Quiescent keyed session `k-idle`.
    const auto r_idle = RunPikeOnLoop(
        loop,
        {"-p", "--daemon-key", "k-idle", "--daemon-socket", daemon.sock,
         "--no-session", "--no-mcp", "--no-tools", "hello-idle"},
        cli.Env(), cli.Root());
    CHECK(r_idle.exit_code == 0);
    CHECK(has_key(daemon.sock, "k-idle"));
    CHECK(has_key(daemon.sock, "k-attached"));

    // 3. `k-idle` must be automatically reaped after TTL expiry, while
    // `k-attached` remains live and responsive.
    REQUIRE(PumpUntil(
        loop, [&] { return !has_key(daemon.sock, "k-idle"); }, 4000ms));
    CHECK(has_key(daemon.sock, "k-attached"));
    const auto st1 =
        attached.Request(R"({"id":"st1","type":"get_state"})", "st1");
    CHECK(st1.GetBool("success") == true);

    // 4. Once `k-attached` detaches, it becomes eligible and expires after TTL.
    attached.CloseCleanly();
    REQUIRE(PumpUntil(
        loop, [&] { return !has_key(daemon.sock, "k-attached"); }, 4000ms));

    daemon.Stop(cli);
  }

  SUBCASE(
      "detached session with Background Job or queued prompt is not evicted "
      "until Quiescent") {
    RunningRpcTestDaemon daemon{
        loop,
        cli,
        {"--idle-ttl", "200ms", "--provider", "local", "--model", "local/one",
         "--no-mcp", "--no-context-files", "--no-skills",
         "--no-prompt-templates", "--no-themes"}};

    // 1. Launch a Background Job on keyed session `k-bg`, wait for foreground
    // turn to settle, then detach the RPC client while the Background Job runs.
    {
      bg_launched = false;
      RpcClient bg_client(
          {"--mode", "rpc", "--daemon-key", "k-bg", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-context-files",
           "--no-skills", "--no-prompt-templates", "--no-themes"},
          cli.Env(), cli.Root(), &loop);
      bg_client.SendLine(
          R"({"id":"bg-p","type":"prompt","message":"launch-bg-job"})");
      const auto docs = bg_client.ReadUntilType("agent_settled", 10000);
      CHECK(std::ranges::any_of(docs, [](const auto& d) {
        return d.GetString("type") == "background_job_started";
      }));
      bg_client.CloseCleanly();
    }

    // 2. Also create a detached session `k-queued` with a queued follow-up left
    // behind after interrupting an in-flight run.
    {
      slow_started = false;
      RpcClient q_client(
          {"--mode", "rpc", "--daemon-key", "k-queued", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools",
           "--no-context-files", "--no-skills", "--no-prompt-templates",
           "--no-themes"},
          cli.Env(), cli.Root(), &loop);
      q_client.SendLine(
          R"({"id":"qp1","type":"prompt","message":"slow-queue-turn"})");
      REQUIRE(PumpUntil(loop, [&] { return slow_started; }, 3000ms));
      const auto q_ack = q_client.Request(
          R"({"id":"qf1","type":"follow_up","message":"pending-work"})", "qf1");
      CHECK(q_ack.GetBool("success") == true);
      const auto [rc, err] = q_client.CloseStdinAndWait();
      INFO("stderr=" << err);
      CHECK(rc == 0);
    }

    // 3. Create a Quiescent detached witness session `k-witness` AFTER both
    // `k-bg` and `k-queued` have detached, and wait for `k-witness` to expire.
    // Its expiration proves the idle TTL sweep fired past the TTL window.
    const auto r_wit = RunPikeOnLoop(
        loop,
        {"-p", "--daemon-key", "k-witness", "--daemon-socket", daemon.sock,
         "--no-session", "--no-mcp", "--no-tools", "--no-context-files",
         "--no-skills", "--no-prompt-templates", "--no-themes", "witness"},
        cli.Env(), cli.Root());
    CHECK(r_wit.exit_code == 0);
    REQUIRE(PumpUntil(
        loop, [&] { return !has_key(daemon.sock, "k-witness"); }, 4000ms));

    // Neither `k-bg` (running Background Job) nor `k-queued` (queued message)
    // may be evicted while non-Quiescent.
    CHECK(has_key(daemon.sock, "k-bg"));
    CHECK(has_key(daemon.sock, "k-queued"));

    // 4. Stop the Background Job on `k-bg` and detach -> now Quiescent, so TTL
    // reaps `k-bg`.
    {
      RpcClient bg_stop(
          {"--mode", "rpc", "--daemon-key", "k-bg", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-context-files",
           "--no-skills", "--no-prompt-templates", "--no-themes"},
          cli.Env(), cli.Root(), &loop);
      bg_stop.SendLine(
          R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
      const auto sdocs =
          bg_stop.ReadUntilType("background_job_finished", 10000);
      CHECK_FALSE(sdocs.empty());
      bg_stop.CloseCleanly();
    }
    REQUIRE(
        PumpUntil(loop, [&] { return !has_key(daemon.sock, "k-bg"); }, 4000ms));

    // 5. Clear the queued message on `k-queued` and detach -> now Quiescent, so
    // TTL reaps `k-queued`.
    {
      RpcClient q_clear({"--mode", "rpc", "--daemon-key", "k-queued",
                         "--daemon-socket", daemon.sock, "--no-session",
                         "--no-mcp", "--no-tools", "--no-context-files",
                         "--no-skills", "--no-prompt-templates", "--no-themes"},
                        cli.Env(), cli.Root(), &loop);
      const auto clr =
          q_clear.Request(R"({"id":"cq","type":"clear_queue"})", "cq");
      CHECK(clr.GetBool("success") == true);
      q_clear.CloseCleanly();
    }
    REQUIRE(PumpUntil(
        loop, [&] { return !has_key(daemon.sock, "k-queued"); }, 4000ms));

    daemon.Stop(cli);
  }

  SUBCASE("--idle-ttl 0 disables idle expiration") {
    RunningRpcTestDaemon daemon{
        loop,
        cli,
        {"--idle-ttl", "0", "--provider", "local", "--model", "local/one",
         "--no-mcp", "--no-tools", "--no-context-files", "--no-skills",
         "--no-prompt-templates", "--no-themes"}};

    const auto ping_raw = SendDaemonRequest(
        daemon.sock, R"({"id":"p","type":"daemon_ping"})", 5000);
    REQUIRE(ping_raw.has_value());
    CHECK(JsonPath(ParseJson(*ping_raw), "data").GetInt64("idle_ttl_ms") == 0);

    const auto r = RunPikeOnLoop(
        loop,
        {"-p", "--daemon-key", "k-keep", "--daemon-socket", daemon.sock,
         "--no-session", "--no-mcp", "--no-tools", "keep-alive"},
        cli.Env(), cli.Root());
    CHECK(r.exit_code == 0);
    REQUIRE(PumpLoopFor(loop, 250ms, 1s).has_value());
    CHECK(has_key(daemon.sock, "k-keep"));

    daemon.Stop(cli);
  }
}

TEST_CASE(
    "Daemon E2E: --max-sessions Quiescent-only LRU eviction and busy "
    "rejection") {
  IsolatedCliEnv cli;
  EventLoop loop;
  bool bg_launched = false;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        if (!bg_launched &&
            req.find("launch-cap-bg") != std::string_view::npos) {
          bg_launched = true;
          return RpcDaemonBashToolResponse(
              "call_bg_cap",
              R"({"command":"echo cap-bg-started; sleep 30","background":true})");
        }
        return RpcDaemonTextResponse("cap-ok");
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"default_model":"local/one","providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000}]}}})");

  auto list_session_keys = [&](const std::string& sock) {
    const auto ls =
        RunPikeOnLoop(loop, {"daemon", "sessions", "--socket", sock, "--json"},
                      cli.Env(), cli.Root());
    REQUIRE(ls.exit_code == 0);
    const auto doc = ParseJson(ls.stdout_text);
    const auto* arr = JsonPath(doc, "data").GetArray("sessions");
    std::vector<std::string> keys;
    if (arr != nullptr) {
      for (const auto& item : *arr) {
        if (auto k = item.GetString("key"); k.has_value()) {
          keys.emplace_back(*k);
        }
      }
    }
    return keys;
  };
  auto has_key = [&](const std::string& sock, std::string_view key) {
    const auto keys = list_session_keys(sock);
    return std::ranges::find(keys, key) != keys.end();
  };

  SUBCASE(
      "LRU eviction evicts oldest idle detached session and skips attached") {
    RunningRpcTestDaemon daemon{
        loop,
        cli,
        {"--max-sessions", "2", "--idle-ttl", "0", "--provider", "local",
         "--model", "local/one", "--no-mcp", "--no-tools", "--no-context-files",
         "--no-skills", "--no-prompt-templates", "--no-themes"}};

    const auto ping_raw = SendDaemonRequest(
        daemon.sock, R"({"id":"p","type":"daemon_ping"})", 5000);
    REQUIRE(ping_raw.has_value());
    CHECK(JsonPath(ParseJson(*ping_raw), "data").GetUint64("max_sessions") ==
          2U);

    auto run_keyed = [&](std::string_view key, std::string_view prompt) {
      return RunPikeOnLoop(
          loop,
          {"-p", "--daemon-key", std::string{key}, "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools",
           "--no-context-files", "--no-skills", "--no-prompt-templates",
           "--no-themes", std::string{prompt}},
          cli.Env(), cli.Root());
    };

    // 1. Fill both slots: k1 (older), then k2 (newer).
    CHECK(run_keyed("k1", "t1").exit_code == 0);
    CHECK(run_keyed("k2", "t2").exit_code == 0);
    CHECK(list_session_keys(daemon.sock).size() == 2U);

    // 2. Reusing k1 refreshes its recency without evicting k2.
    CHECK(run_keyed("k1", "t3").exit_code == 0);
    CHECK(list_session_keys(daemon.sock).size() == 2U);
    CHECK(has_key(daemon.sock, "k1"));
    CHECK(has_key(daemon.sock, "k2"));

    // 3. Creating k3 must evict k2 (least recently used), keeping k1 and k3.
    CHECK(run_keyed("k3", "t4").exit_code == 0);
    CHECK(list_session_keys(daemon.sock).size() == 2U);
    CHECK(has_key(daemon.sock, "k1"));
    CHECK_FALSE(has_key(daemon.sock, "k2"));
    CHECK(has_key(daemon.sock, "k3"));

    // 4. Attach an RPC client on `k-att` (evicts older `k1`, leaving `k3` and
    // `k-att`), then refresh `k3` so `k-att` is strictly older than `k3`.
    // Creating `k4` must skip attached `k-att` and evict detached `k3` instead.
    RpcClient attached_k(
        {"--mode", "rpc", "--daemon-key", "k-att", "--daemon-socket",
         daemon.sock, "--no-session", "--no-mcp", "--no-tools",
         "--no-context-files", "--no-skills", "--no-prompt-templates",
         "--no-themes"},
        cli.Env(), cli.Root(), &loop);
    CHECK(attached_k.Request(R"({"id":"s1","type":"get_state"})", "s1")
              .GetBool("success") == true);

    // Refresh k3 so k3 is strictly newer than attached k-att before creating
    // k4.
    CHECK(run_keyed("k3", "t5").exit_code == 0);

    CHECK(run_keyed("k4", "t6").exit_code == 0);
    CHECK(list_session_keys(daemon.sock).size() == 2U);
    CHECK(has_key(daemon.sock, "k-att"));
    CHECK_FALSE(has_key(daemon.sock, "k3"));
    CHECK(has_key(daemon.sock, "k4"));
    CHECK(attached_k.Request(R"({"id":"s2","type":"get_state"})", "s2")
              .GetBool("success") == true);

    attached_k.CloseCleanly();
    daemon.Stop(cli);
  }

  SUBCASE(
      "busy-cap rejection when all slots are attached or running a Background "
      "Job") {
    RunningRpcTestDaemon daemon{
        loop,
        cli,
        {"--max-sessions", "1", "--idle-ttl", "0", "--provider", "local",
         "--model", "local/one", "--no-mcp", "--no-context-files",
         "--no-skills", "--no-prompt-templates", "--no-themes"}};

    // 1. Attached RPC client holds the single slot -> new keyed, ephemeral, and
    // RPC attach requests are rejected with an explicit busy error.
    {
      RpcClient attached(
          {"--mode", "rpc", "--daemon-key", "k-att", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools",
           "--no-context-files", "--no-skills", "--no-prompt-templates",
           "--no-themes"},
          cli.Env(), cli.Root(), &loop);
      CHECK(attached.Request(R"({"id":"st","type":"get_state"})", "st")
                .GetBool("success") == true);

      const auto keyed_busy = RunPikeOnLoop(
          loop,
          {"-p", "--daemon-key", "k-other", "--daemon-socket", daemon.sock,
           "--no-session", "--no-mcp", "--no-tools", "blocked-keyed"},
          cli.Env(), cli.Root());
      CHECK(keyed_busy.exit_code != 0);
      CheckHas(keyed_busy.stderr_text, "Busy");
      CheckHas(keyed_busy.stderr_text, "max_sessions");

      const auto eph_busy = RunPikeOnLoop(
          loop,
          {"-p", "--daemon=on", "--daemon-socket", daemon.sock, "--no-session",
           "--no-mcp", "--no-tools", "blocked-ephemeral"},
          cli.Env(), cli.Root());
      CHECK(eph_busy.exit_code != 0);
      CheckHas(eph_busy.stderr_text, "Busy");

      const auto rpc_busy = RunPikeOnLoop(
          loop,
          {"--mode", "rpc", "--daemon-key", "k-rpc2", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-tools"},
          cli.Env(), cli.Root());
      CHECK(rpc_busy.exit_code != 0);
      CheckHas(rpc_busy.stderr_text, "Busy");

      // Original attached session remains live and unaffected.
      CHECK(has_key(daemon.sock, "k-att"));
      CHECK(attached.Request(R"({"id":"st2","type":"get_state"})", "st2")
                .GetBool("success") == true);
      attached.CloseCleanly();
    }

    // 2. Once `k-att` detaches and is Quiescent, attaching `k-bg` evicts it.
    // Launch a Background Job on `k-bg` and detach: while the Background Job
    // runs, `k-bg` is non-Quiescent so new session creation must fail busy.
    {
      bg_launched = false;
      RpcClient bg_client(
          {"--mode", "rpc", "--daemon-key", "k-bg", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-context-files",
           "--no-skills", "--no-prompt-templates", "--no-themes"},
          cli.Env(), cli.Root(), &loop);
      bg_client.SendLine(
          R"({"id":"p-bg","type":"prompt","message":"launch-cap-bg"})");
      const auto docs = bg_client.ReadUntilType("agent_settled", 10000);
      CHECK(std::ranges::any_of(docs, [](const auto& d) {
        return d.GetString("type") == "background_job_started";
      }));
      bg_client.CloseCleanly();
    }

    CHECK(list_session_keys(daemon.sock) == std::vector<std::string>{"k-bg"});

    const auto bg_blocked = RunPikeOnLoop(
        loop,
        {"-p", "--daemon-key", "k-blocked", "--daemon-socket", daemon.sock,
         "--no-session", "--no-mcp", "--no-tools", "blocked-by-bg"},
        cli.Env(), cli.Root());
    CHECK(bg_blocked.exit_code != 0);
    CheckHas(bg_blocked.stderr_text, "Busy");
    CHECK(has_key(daemon.sock, "k-bg"));

    // 3. Stop the Background Job and detach -> `k-bg` becomes Quiescent and can
    // now be evicted by a new session.
    {
      RpcClient bg_stop(
          {"--mode", "rpc", "--daemon-key", "k-bg", "--daemon-socket",
           daemon.sock, "--no-session", "--no-mcp", "--no-context-files",
           "--no-skills", "--no-prompt-templates", "--no-themes"},
          cli.Env(), cli.Root(), &loop);
      bg_stop.SendLine(
          R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
      const auto sdocs =
          bg_stop.ReadUntilType("background_job_finished", 10000);
      CHECK_FALSE(sdocs.empty());
      bg_stop.CloseCleanly();
    }

    const auto after_bg = RunPikeOnLoop(
        loop,
        {"-p", "--daemon-key", "k-after-bg", "--daemon-socket", daemon.sock,
         "--no-session", "--no-mcp", "--no-tools", "now-evictable"},
        cli.Env(), cli.Root());
    CHECK(after_bg.exit_code == 0);
    CHECK(list_session_keys(daemon.sock) ==
          std::vector<std::string>{"k-after-bg"});

    daemon.Stop(cli);
  }
}
