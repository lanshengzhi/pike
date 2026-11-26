#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "../session/TempSessionDb.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/frontend/DaemonServer.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-daemon-XXXXXX";
    if (char* made = ::mkdtemp(tmpl); made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

// Delayed stream adapter so tests can detach client 1 mid-run while streaming
// is genuinely in flight on the daemon's EventLoop, then reattach client 2!
class DelayedReplyAdapter final : public pike::ai::ProviderAdapter {
 public:
  DelayedReplyAdapter(pike::EventLoop& loop, std::chrono::milliseconds delay,
                      std::string reply)
      : loop_(loop), delay_(delay), reply_(std::move(reply)) {}

  pike::Result<pike::OpId> StartStream(
      const pike::ai::InferenceRequest& /*request*/, EventCallback on_event,
      CompletionCallback on_complete) override {
    const pike::OpId op = next_op_++;
    (void)loop_.ScheduleTimerAfter(
        delay_, [reply = reply_, on_event = std::move(on_event),
                 on_complete = std::move(on_complete)]() mutable {
          on_event(pike::ai::TextDelta{.text = reply});
          on_event(pike::ai::StreamFinished{.reason =
                                                pike::ai::FinishReason::kStop});
          on_complete(pike::Ok());
        });
    return op;
  }

  bool Cancel(pike::OpId) override { return false; }
  pike::Result<void> ValidateModel(std::string_view) const override {
    return pike::Ok();
  }
  pike::Result<void> SelectModel(std::string_view) override {
    return pike::Ok();
  }

 private:
  pike::EventLoop& loop_;
  std::chrono::milliseconds delay_;
  std::string reply_;
  pike::OpId next_op_{1};
};

void PumpUntil(pike::EventLoop& loop, const std::function<bool()>& pred,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto deadline = pike::EventLoop::Now() + timeout;
  while (!pred() && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                  [&loop, tick]() { loop.Complete(tick); });
    const auto st = loop.RunUntil(tick, deadline);
    REQUIRE(st.has_value());
  }
  REQUIRE(pred());
}

}  // namespace

TEST_CASE(
    "DaemonServer: 0600 AF_UNIX socket, live duplicate rejection, stale-socket "
    "recovery, mid-run client detach/reattach, ACP multiplexing, and idle "
    "shutdown") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir runtime_dir;
  TempDir workspace;
  pike::test::TempSessionDb session_db;

  const std::string sock_path = runtime_dir.Path() + "/daemon.sock";

  // Create a stale closed AF_UNIX socket file on disk first to verify stale
  // recovery.
  {
    const int stale_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(stale_fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
    REQUIRE(::bind(stale_fd, reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    (void)::close(stale_fd);
    std::error_code ec;
    REQUIRE(std::filesystem::exists(sock_path, ec));
  }

  DelayedReplyAdapter adapter{loop, std::chrono::milliseconds{40},
                              "Daemon survived client detach!"};

  pike::session::WorkspaceEngine::Config eng_cfg;
  eng_cfg.default_workspace_root = workspace.Path();
  eng_cfg.session_dir = session_db.path();
  eng_cfg.base_session_config.model = "mock-model";
  eng_cfg.base_session_config.provider = "mock";
  eng_cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;

  auto engine =
      pike::session::WorkspaceEngine::Create(loop, adapter, **pool, eng_cfg);
  REQUIRE(engine.has_value());

  bool idle_fired = false;
  pike::frontend::DaemonServer::Config dcfg{
      .socket_path = sock_path,
      .idle_timeout = std::chrono::milliseconds{30},
      .on_idle_shutdown = [&idle_fired]() { idle_fired = true; },
  };
  auto daemon = pike::frontend::DaemonServer::Start(**engine, {}, dcfg);
  REQUIRE(daemon.has_value());

  // 1. Socket permissions are 0600 and a duplicate live daemon is rejected.
  struct stat st{};
  REQUIRE(::stat(sock_path.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);

  auto dup = pike::frontend::DaemonServer::Start(**engine, {},
                                                 {.socket_path = sock_path});
  CHECK_FALSE(dup.has_value());

  // 2. Client 1 attaches over SessionChannel::ConnectUnixSocket, starts a
  // prompt, and
  //    detaches MID-RUN before the 40ms reply completes!
  pike::session::SessionOpenSpec spec1;
  spec1.mode = pike::session::SessionOpenSpec::Mode::kNew;
  spec1.cwd = workspace.Path();
  auto client1 =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec1);
  REQUIRE(client1.has_value());
  CHECK((*client1)->IsRemote());
  const std::string sid = (*client1)->Snapshot().session_id;
  REQUIRE(!sid.empty());

  bool saw_admitted = false;
  auto sub1 = (*client1)->Subscribe(
      [&saw_admitted](const pike::session::ReadModelEvent& ev) {
        if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev)) {
          if (std::holds_alternative<pike::session::PromptAdmitted>(
                  p->payload)) {
            saw_admitted = true;
          }
        }
      });

  REQUIRE((*client1)
              ->Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "Run across detach"}})
              .has_value());
  PumpUntil(loop, [&saw_admitted]() { return saw_admitted; });
  CHECK((*engine)->GetSession(sid)->Snapshot().status ==
        pike::session::SessionStatus::kRunning);

  // Detach Client 1 while run is STILL in progress!
  sub1.Reset();
  (*client1)->Disconnect();
  client1->reset();

  // Daemon MUST NOT idle-shutdown while the detached prompt run is still
  // active!
  CHECK_FALSE(idle_fired);

  // 3. Client 2 reattaches to `sid` and observes convergence to idle with the
  //    completed assistant turn!
  pike::session::SessionOpenSpec spec2;
  spec2.mode = pike::session::SessionOpenSpec::Mode::kOpen;
  spec2.session_arg = sid;
  spec2.cwd = workspace.Path();
  auto client2 =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec2);
  REQUIRE(client2.has_value());

  PumpUntil(loop, [&client2]() {
    return (*client2)->Snapshot().status ==
               pike::session::SessionStatus::kIdle &&
           (*client2)->Snapshot().prompt_runs == 1;
  });

  const auto final_text =
      pike::session::ExtractLastAssistantText((*client2)->Snapshot());
  REQUIRE(final_text.has_value());
  CHECK(*final_text == "Daemon survived client detach!");

  // 4. Multiplexing: a raw ACP JSON-RPC 2.0 client connects to the SAME socket!
  const int acp_fd =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  REQUIRE(acp_fd >= 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
  REQUIRE(::connect(acp_fd, reinterpret_cast<const sockaddr*>(&addr),
                    sizeof(addr)) == 0);
  const std::string init_line =
      "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"initialize\",\"params\":{"
      "\"protocolVersion\":1}}\n";
  REQUIRE(::send(acp_fd, init_line.data(), init_line.size(), MSG_NOSIGNAL) ==
          static_cast<ssize_t>(init_line.size()));

  std::string acp_reply;
  PumpUntil(loop, [acp_fd, &acp_reply]() {
    char buf[4096];
    const ssize_t n = ::recv(acp_fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n > 0) {
      acp_reply.append(buf, static_cast<std::size_t>(n));
    }
    return acp_reply.find('\n') != std::string::npos;
  });
  (void)::close(acp_fd);
  CHECK(acp_reply.find("\"protocolVersion\"") != std::string::npos);

  // 5. Once Client 2 disconnects and 0 active runs remain, idle_timeout shuts
  //    down the daemon automatically!
  (*client2)->Disconnect();
  client2->reset();
  PumpUntil(loop, [&idle_fired]() { return idle_fired; });
  CHECK(idle_fired);
}

namespace {

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* prev = std::getenv(name_.c_str()); prev != nullptr) {
      prev_ = prev;
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ~ScopedEnvVar() {
    if (prev_.has_value()) {
      ::setenv(name_.c_str(), prev_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

 private:
  std::string name_;
  std::optional<std::string> prev_{};
};

bool WriteTestFile(const std::string& path, std::string_view body) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path{path}.parent_path(),
                                      ec);
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(body.data(), 1, body.size(), f);
  std::fclose(f);
  return n == body.size();
}

class BurstDeltaAdapter final : public pike::ai::ProviderAdapter {
 public:
  explicit BurstDeltaAdapter(int chunk_count) : chunk_count_(chunk_count) {}

  pike::Result<pike::OpId> StartStream(
      const pike::ai::InferenceRequest& /*request*/, EventCallback on_event,
      CompletionCallback on_complete) override {
    for (int i = 0; i < chunk_count_; ++i) {
      on_event(pike::ai::TextDelta{.text = "x"});
    }
    on_event(pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop});
    on_complete(pike::Ok());
    return next_op_++;
  }

  bool Cancel(pike::OpId) override { return false; }
  pike::Result<void> ValidateModel(std::string_view) const override {
    return pike::Ok();
  }
  pike::Result<void> SelectModel(std::string_view) override {
    return pike::Ok();
  }

 private:
  int chunk_count_;
  pike::OpId next_op_{1};
};

}  // namespace

TEST_CASE(
    "DaemonServer: multi-session MCP with open_initial_session false and "
    "settings HTTP wiring") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace_a = dir.Path() + "/ws-a";
  const std::string workspace_b = dir.Path() + "/ws-b";
  const std::string session_dir = dir.Path() + "/sessions";
  const std::string sock_path = dir.Path() + "/rt/daemon.sock";
  const std::string mcp_path = dir.Path() + "/mcp.json";
  const std::string sse_path =
      std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";

  std::error_code ec;
  std::filesystem::create_directories(workspace_a, ec);
  std::filesystem::create_directories(workspace_b, ec);
  REQUIRE(WriteTestFile(
      agent_dir + "/settings.json",
      R"({"http_proxy":"http://127.0.0.1:18080","http_idle_timeout_ms":2500})"));
  REQUIRE(WriteTestFile(mcp_path,
                        std::string{R"({"mcp_servers":{"demo":{"command":")"} +
                            PIKE_FAKE_MCP_SERVER_BIN +
                            R"(","args":["normal"],"exposure":"direct"}}})"));

  ScopedEnvVar env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnvVar env_sse{"PIKE_MOCK_SSE", sse_path};
  ScopedEnvVar env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnvVar env_ws{"PIKE_WORKSPACE", workspace_a};
  ScopedEnvVar env_cfg{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnvVar env_mcp{"PIKE_MCP_CONFIG", mcp_path};

  pike::frontend::FrontendRuntime::Options opts;
  opts.open_initial_session = false;
  opts.session.session_dir = session_dir;
  auto runtime = pike::frontend::FrontendRuntime::Open(std::move(opts));
  REQUIRE(runtime.has_value());
  CHECK((*runtime)->Engine().ListActiveSessions().empty());

  auto daemon = pike::frontend::DaemonServer::Start(**runtime,
                                                    {.socket_path = sock_path});
  REQUIRE(daemon.has_value());

  pike::session::SessionOpenSpec spec_a =
      pike::session::SessionOpenSpec::New("sess-a", session_dir);
  spec_a.cwd = workspace_a;
  auto client_a = pike::frontend::SessionChannel::ConnectUnixSocket(
      (*runtime)->Loop(), sock_path, spec_a);
  REQUIRE(client_a.has_value());

  pike::session::SessionOpenSpec spec_b =
      pike::session::SessionOpenSpec::New("sess-b", session_dir);
  spec_b.cwd = workspace_b;
  auto client_b = pike::frontend::SessionChannel::ConnectUnixSocket(
      (*runtime)->Loop(), sock_path, spec_b);
  REQUIRE(client_b.has_value());
  CHECK((*client_a)->Snapshot().session_id !=
        (*client_b)->Snapshot().session_id);

  PumpUntil((*runtime)->Loop(), [&runtime, &client_a, &client_b]() {
    if ((*runtime)->McpStartupPending()) {
      return false;
    }
    const auto tools_a = (*client_a)->ActiveToolNames();
    const auto tools_b = (*client_b)->ActiveToolNames();
    return std::find(tools_a.begin(), tools_a.end(), "mcp__demo__echo") !=
               tools_a.end() &&
           std::find(tools_b.begin(), tools_b.end(), "mcp__demo__echo") !=
               tools_b.end();
  });

  CHECK((*runtime)->McpToolCount() == 4);
  REQUIRE(!(*client_a)->Snapshot().mcp_servers.empty());
  CHECK((*client_a)->Snapshot().mcp_servers[0].name == "demo");
  REQUIRE(!(*client_b)->Snapshot().mcp_servers.empty());
  CHECK((*client_b)->Snapshot().mcp_servers[0].name == "demo");

  (*client_a)->Disconnect();
  (*client_b)->Disconnect();
  client_a->reset();
  client_b->reset();
  (*daemon)->Stop();
}

TEST_CASE(
    "DaemonServer: exclusive lockfile, oversized NDJSON frame guard, and "
    "backpressure snapshot convergence") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir runtime_dir;
  TempDir workspace;
  pike::test::TempSessionDb session_db;

  const std::string sock_path = runtime_dir.Path() + "/daemon.sock";
  const std::string lock_path = sock_path + ".lock";

  // Burst 320 deltas (> 256 subscription capacity) in one turn so the native
  // subscription overflows cleanly and converges via ReadModelBase!
  BurstDeltaAdapter adapter{320};

  pike::session::WorkspaceEngine::Config eng_cfg;
  eng_cfg.default_workspace_root = workspace.Path();
  eng_cfg.session_dir = session_db.path();
  eng_cfg.base_session_config.model = "mock-model";
  eng_cfg.base_session_config.provider = "mock";
  eng_cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;

  auto engine =
      pike::session::WorkspaceEngine::Create(loop, adapter, **pool, eng_cfg);
  REQUIRE(engine.has_value());

  auto daemon = pike::frontend::DaemonServer::Start(**engine, {},
                                                    {.socket_path = sock_path});
  REQUIRE(daemon.has_value());

  // 1. Exclusive flock on `<socket_path>.lock` blocks concurrent acquisition.
  std::error_code ec;
  CHECK(std::filesystem::exists(lock_path, ec));
  const int probe_lock_fd = ::open(lock_path.c_str(), O_RDWR | O_CLOEXEC);
  REQUIRE(probe_lock_fd >= 0);
  CHECK(::flock(probe_lock_fd, LOCK_EX | LOCK_NB) != 0);
  (void)::close(probe_lock_fd);

  // 2. Oversized inbound line (> kMaxDaemonFrameBytes without '\n') disconnects
  //    the offending socket without crashing or stalling the daemon.
  {
    const int bad_fd =
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    REQUIRE(bad_fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
    REQUIRE(::connect(bad_fd, reinterpret_cast<const sockaddr*>(&addr),
                      sizeof(addr)) == 0);
    PumpUntil(loop,
              [&daemon]() { return (*daemon)->ConnectedClientCount() == 1; });

    const std::string chunk(256 * 1024, 'x');
    std::size_t sent_total = 0;
    const std::size_t target_bytes =
        pike::frontend::kMaxDaemonFrameBytes + 65536;
    PumpUntil(
        loop,
        [&]() {
          while (sent_total < target_bytes &&
                 (*daemon)->ConnectedClientCount() > 0) {
            const ssize_t n = ::send(bad_fd, chunk.data(), chunk.size(),
                                     MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n > 0) {
              sent_total += static_cast<std::size_t>(n);
              continue;
            }
            break;
          }
          return (*daemon)->ConnectedClientCount() == 0;
        },
        std::chrono::seconds{10});
    (void)::close(bad_fd);
    CHECK((*daemon)->ConnectedClientCount() == 0);
  }

  // 3. Valid client attaches and converges cleanly across subscription
  // overflow.
  pike::session::SessionOpenSpec spec =
      pike::session::SessionOpenSpec::New("overflow-test", session_db.path());
  spec.cwd = workspace.Path();
  auto client =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec);
  REQUIRE(client.has_value());

  bool saw_base_convergence = false;
  auto sub = (*client)->Subscribe(
      [&saw_base_convergence](const pike::session::ReadModelEvent& ev) {
        if (std::holds_alternative<pike::session::ReadModelBase>(ev)) {
          saw_base_convergence = true;
        }
      });

  REQUIRE((*client)
              ->Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "burst"}})
              .has_value());
  PumpUntil(loop, [&client]() {
    return (*client)->Snapshot().status ==
               pike::session::SessionStatus::kIdle &&
           (*client)->Snapshot().prompt_runs == 1;
  });
  CHECK(saw_base_convergence);
  const auto text =
      pike::session::ExtractLastAssistantText((*client)->Snapshot());
  REQUIRE(text.has_value());
  CHECK(text->size() == 320);

  sub.Reset();
  (*client)->Disconnect();
  client->reset();
  (*daemon)->Stop();
  CHECK_FALSE(std::filesystem::exists(sock_path, ec));
  CHECK_FALSE(std::filesystem::exists(lock_path, ec));
}

TEST_CASE(
    "DaemonServer: per-client session switching isolation, remote CycleModel "
    "and RefreshModels, SubscribeErrors, and RunPrintMode fail-fast") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir runtime_dir;
  TempDir workspace;
  pike::test::TempSessionDb session_db;

  const std::string sock_path = runtime_dir.Path() + "/daemon.sock";
  DelayedReplyAdapter adapter{loop, std::chrono::milliseconds{1},
                              "initial-history-reply"};

  pike::session::WorkspaceEngine::Config eng_cfg;
  eng_cfg.default_workspace_root = workspace.Path();
  eng_cfg.session_dir = session_db.path();
  eng_cfg.base_session_config.model = "claude-sonnet-4-5";
  eng_cfg.base_session_config.provider = "anthropic";
  eng_cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;

  auto engine =
      pike::session::WorkspaceEngine::Create(loop, adapter, **pool, eng_cfg);
  REQUIRE(engine.has_value());

  const std::vector<pike::ai::ModelInfo> initial_models{
      pike::ai::ModelInfo{
          .id = "claude-sonnet-4-5",
          .name = "Claude Sonnet 4.5",
          .provider = "anthropic",
          .reasoning_levels = {pike::ai::ThinkingLevel::kLow,
                               pike::ai::ThinkingLevel::kHigh},
      },
      pike::ai::ModelInfo{
          .id = "gpt-4o-mini",
          .name = "GPT-4o mini",
          .provider = "openai",
      },
  };

  auto daemon = pike::frontend::DaemonServer::Start(
      **engine, initial_models,
      pike::frontend::DaemonServer::Config{
          .socket_path = sock_path,
          .refresh_models = [&loop,
                             initial_models](auto done) -> pike::AsyncOp {
            const pike::OpId op = loop.CreateOp();
            (void)loop.ScheduleTimerAfter(
                std::chrono::milliseconds{5},
                [&loop, op, initial_models, done = std::move(done)]() mutable {
                  auto refreshed = initial_models;
                  refreshed.push_back(pike::ai::ModelInfo{
                      .id = "gemini-2.5-pro",
                      .name = "Gemini 2.5 Pro",
                      .provider = "google",
                  });
                  done(std::move(refreshed));
                  loop.Complete(op);
                });
            return pike::AsyncOp{.op = op};
          },
      });
  REQUIRE(daemon.has_value());

  // 1. Co-attach client1 and client2 to the same durable session and seed one
  //    turn of history.
  pike::session::SessionOpenSpec spec1 =
      pike::session::SessionOpenSpec::New("shared-root", session_db.path());
  spec1.cwd = workspace.Path();
  auto client1 =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec1);
  REQUIRE(client1.has_value());
  const std::string sid_orig = (*client1)->Snapshot().session_id;

  pike::session::SessionOpenSpec spec2 =
      pike::session::SessionOpenSpec::Open(sid_orig, session_db.path());
  spec2.cwd = workspace.Path();
  auto client2 =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec2);
  REQUIRE(client2.has_value());
  CHECK((*client2)->Snapshot().session_id == sid_orig);

  REQUIRE((*client1)
              ->Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "seed history"}})
              .has_value());
  PumpUntil(loop, [&client1, &client2]() {
    return (*client1)->Snapshot().prompt_runs == 1 &&
           (*client2)->Snapshot().prompt_runs == 1 &&
           (*client1)->Snapshot().status == pike::session::SessionStatus::kIdle;
  });

  // 2. Per-client ForkSession, ResumeSession, CloneSession, and NewSession
  //    never hijack co-attached client2!
  REQUIRE(
      (*client1)
          ->Submit(pike::session::SessionCommand{pike::session::ForkSession{}})
          .has_value());
  PumpUntil(loop, [&client1, &sid_orig]() {
    return (*client1)->Snapshot().session_id != sid_orig;
  });
  const std::string sid_fork = (*client1)->Snapshot().session_id;
  CHECK(!(*client1)->Snapshot().records.empty());
  CHECK((*client2)->Snapshot().session_id == sid_orig);

  REQUIRE((*client1)
              ->Submit(pike::session::SessionCommand{
                  pike::session::ResumeSession{.session_path_or_id = sid_orig}})
              .has_value());
  PumpUntil(loop, [&client1, &sid_orig]() {
    return (*client1)->Snapshot().session_id == sid_orig;
  });

  REQUIRE(
      (*client1)
          ->Submit(pike::session::SessionCommand{pike::session::CloneSession{}})
          .has_value());
  PumpUntil(loop, [&client1, &sid_orig]() {
    return (*client1)->Snapshot().session_id != sid_orig;
  });
  const std::string sid_clone = (*client1)->Snapshot().session_id;
  CHECK(sid_clone != sid_fork);
  CHECK((*client2)->Snapshot().session_id == sid_orig);

  REQUIRE((*client1)
              ->Submit(pike::session::SessionCommand{
                  pike::session::NewSession{.name = "isolated-fresh"}})
              .has_value());
  PumpUntil(loop, [&client1, &sid_clone]() {
    return (*client1)->Snapshot().session_id != sid_clone;
  });
  CHECK((*client1)->Snapshot().session_name == "isolated-fresh");
  CHECK((*client2)->Snapshot().session_id == sid_orig);

  // 3. SubscribeErrors surfaces DaemonServerAck{.ok = false} without dropping
  //    the connection.
  std::optional<pike::Error> observed_err;
  bool observed_disconnected = true;
  auto err_sub = (*client2)->SubscribeErrors(
      [&](const pike::Error& err, bool disconnected) {
        observed_err = err;
        observed_disconnected = disconnected;
      });
  REQUIRE((*client2)
              ->Submit(pike::session::SessionCommand{
                  pike::session::SwitchBranch{.record_id = "missing-rec-id"}})
              .has_value());
  PumpUntil(loop, [&observed_err]() { return observed_err.has_value(); });
  CHECK_FALSE(observed_disconnected);
  CHECK((*client2)->IsConnected());
  CHECK((*client2)->Snapshot().last_error_message.find("missing-rec-id") !=
        std::string::npos);

  // 4. Remote CycleModel with SetScopedModels + async RefreshModels.
  (*client2)->SetScopedModels({
      pike::ai::ScopedModel{
          .model = initial_models[0],
          .thinking_level = pike::ai::ThinkingLevel::kHigh,
      },
      pike::ai::ScopedModel{
          .model = initial_models[1],
          .thinking_level = std::nullopt,
      },
  });
  auto cyc1 = (*client2)->CycleModel(/*backward=*/false);
  REQUIRE(cyc1.has_value());
  REQUIRE(cyc1->has_value());
  CHECK((*cyc1)->model.id == "gpt-4o-mini");
  CHECK((*cyc1)->thinking_level == pike::ai::ThinkingLevel::kOff);

  auto cyc2 = (*client2)->CycleModel(/*backward=*/true);
  REQUIRE(cyc2.has_value());
  REQUIRE(cyc2->has_value());
  CHECK((*cyc2)->model.id == "claude-sonnet-4-5");
  CHECK((*cyc2)->thinking_level == pike::ai::ThinkingLevel::kHigh);

  std::optional<pike::Result<std::size_t>> refresh_res;
  auto refresh_op =
      (*client2)->RefreshModels([&refresh_res](pike::Result<std::size_t> res) {
        refresh_res = std::move(res);
      });
  (void)refresh_op;
  PumpUntil(loop, [&refresh_res]() { return refresh_res.has_value(); });
  REQUIRE(refresh_res->has_value());
  CHECK(**refresh_res == 3);
  CHECK((*client2)->AvailableModels().size() == 3);

  err_sub.Reset();
  (*client1)->Disconnect();
  (*client2)->Disconnect();
  client1->reset();
  client2->reset();
  (*daemon)->Stop();

  // 5. RunPrintMode over `--connect` fails fast on remote command rejection and
  //    unexpected mid-run daemon EOF instead of hanging for 24 hours.
  const std::string mock_sock = runtime_dir.Path() + "/failfast.sock";
  const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  REQUIRE(listen_fd >= 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, mock_sock.c_str(), mock_sock.size() + 1);
  REQUIRE(::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr),
                 sizeof(addr)) == 0);
  REQUIRE(::listen(listen_fd, 4) == 0);

  const pid_t server_pid = ::fork();
  REQUIRE(server_pid >= 0);
  if (server_pid == 0) {
    auto read_line = [](int cfd) {
      std::string out;
      char ch = '\0';
      while (::recv(cfd, &ch, 1, 0) == 1) {
        if (ch == '\n') {
          break;
        }
        out.push_back(ch);
      }
      return out;
    };
    auto send_line = [](int cfd, const std::string& s) {
      const std::string line = s + "\n";
      (void)::send(cfd, line.data(), line.size(), MSG_NOSIGNAL);
    };
    pike::session::ReadModelBase snap;
    snap.session_id = "mock-remote-sid";
    snap.cwd = workspace.Path();
    const std::string attached = pike::frontend::SerializeDaemonServerFrame(
        pike::frontend::DaemonServerFrame{pike::frontend::DaemonServerAttached{
            .ok = true,
            .snapshot = snap,
        }});

    // Connection 1: send DaemonServerAck{.ok = false} on prompt submission.
    const int c1 = ::accept(listen_fd, nullptr, nullptr);
    if (c1 >= 0) {
      (void)read_line(c1);
      send_line(c1, attached);
      (void)read_line(c1);
      send_line(
          c1,
          pike::frontend::SerializeDaemonServerFrame(
              pike::frontend::DaemonServerFrame{pike::frontend::DaemonServerAck{
                  .req_id = 1,
                  .ok = false,
                  .error_code = "InvalidArgument",
                  .error_message = "remote rejected prompt",
              }}));
      (void)read_line(c1);
      (void)::close(c1);
    }

    // Connection 2: accept prompt then close socket abruptly before
    // RunFinished.
    const int c2 = ::accept(listen_fd, nullptr, nullptr);
    if (c2 >= 0) {
      (void)read_line(c2);
      send_line(c2, attached);
      (void)read_line(c2);
      (void)::close(c2);
    }
    (void)::close(listen_fd);
    _exit(0);
  }
  (void)::close(listen_fd);

  pike::cli::PrintOptions print_opts;
  print_opts.prompts = {"hello remote"};
  print_opts.connect_socket = mock_sock;
  print_opts.runtime.session.cwd = workspace.Path();

  const auto t0 = std::chrono::steady_clock::now();
  const int rc_nack = pike::cli::RunPrintMode(print_opts);
  const int rc_eof = pike::cli::RunPrintMode(print_opts);
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();

  int wstatus = 0;
  (void)::waitpid(server_pid, &wstatus, 0);
  (void)::unlink(mock_sock.c_str());

  CHECK(rc_nack == 1);
  CHECK(rc_eof == 1);
  CHECK(elapsed_ms < 5000);
}

TEST_CASE(
    "DaemonServer: failed co-attached ForkSession closes only the isolated "
    "carrier and leaves the shared session and both clients live") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir runtime_dir;
  TempDir workspace;
  pike::test::TempSessionDb session_db;

  const std::string sock_path = runtime_dir.Path() + "/daemon.sock";
  DelayedReplyAdapter adapter{loop, std::chrono::milliseconds{1}, "reply"};

  pike::session::WorkspaceEngine::Config eng_cfg;
  eng_cfg.default_workspace_root = workspace.Path();
  eng_cfg.session_dir = session_db.path();
  eng_cfg.base_session_config.model = "mock-model";
  eng_cfg.base_session_config.provider = "mock";
  eng_cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  auto engine =
      pike::session::WorkspaceEngine::Create(loop, adapter, **pool, eng_cfg);
  REQUIRE(engine.has_value());
  auto daemon = pike::frontend::DaemonServer::Start(**engine, {},
                                                    {.socket_path = sock_path});
  REQUIRE(daemon.has_value());

  pike::session::SessionOpenSpec spec1 =
      pike::session::SessionOpenSpec::New("shared", session_db.path());
  spec1.cwd = workspace.Path();
  auto client1 =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec1);
  REQUIRE(client1.has_value());
  const std::string sid = (*client1)->Snapshot().session_id;
  pike::session::SessionCoordinator* const shared = (*engine)->GetSession(sid);
  REQUIRE(shared != nullptr);

  pike::session::SessionOpenSpec spec2 =
      pike::session::SessionOpenSpec::Open(sid, session_db.path());
  spec2.cwd = workspace.Path();
  auto client2 =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec2);
  REQUIRE(client2.has_value());

  REQUIRE((*client1)
              ->Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "seed"}})
              .has_value());
  PumpUntil(loop, [&]() {
    return (*client1)->Snapshot().prompt_runs == 1 &&
           (*client2)->Snapshot().prompt_runs == 1 &&
           shared->Snapshot().status == pike::session::SessionStatus::kIdle;
  });

  // The isolated carrier opened for client1's fork shares `sid`; its failure
  // must close the carrier by identity, never the co-attached session.
  std::optional<pike::Error> fork_err;
  auto err_sub = (*client1)->SubscribeErrors(
      [&fork_err](const pike::Error& err, bool /*disconnected*/) {
        fork_err = err;
      });
  REQUIRE((*client1)
              ->Submit(pike::session::SessionCommand{
                  pike::session::ForkSession{.entry_id = "missing-entry"}})
              .has_value());
  PumpUntil(loop, [&fork_err]() { return fork_err.has_value(); });
  CHECK(fork_err->code == pike::ErrorCode::kNotFound);
  CHECK((*engine)->GetSession(sid) == shared);
  CHECK((*engine)->ListActiveSessions().size() == 1);
  CHECK((*client1)->IsConnected());
  CHECK((*client1)->Snapshot().session_id == sid);

  // Both clients still drive and observe the shared session.
  REQUIRE((*client2)
              ->Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "after failed fork"}})
              .has_value());
  PumpUntil(loop, [&]() {
    return (*client1)->Snapshot().prompt_runs == 2 &&
           (*client2)->Snapshot().prompt_runs == 2 &&
           shared->Snapshot().status == pike::session::SessionStatus::kIdle;
  });

  err_sub.Reset();
  (*client1)->Disconnect();
  (*client2)->Disconnect();
  client1->reset();
  client2->reset();
  (*daemon)->Stop();
}

TEST_CASE(
    "DaemonServer: ACP peer hangup with a pending prompt defers client "
    "teardown instead of re-entering CloseClient") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir runtime_dir;
  TempDir workspace;

  const std::string sock_path = runtime_dir.Path() + "/daemon.sock";
  DelayedReplyAdapter adapter{loop, std::chrono::milliseconds{60},
                              "late reply"};

  pike::session::WorkspaceEngine::Config eng_cfg;
  eng_cfg.default_workspace_root = workspace.Path();
  eng_cfg.in_memory_store = true;
  eng_cfg.base_session_config.model = "mock-model";
  eng_cfg.base_session_config.provider = "mock";
  eng_cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  auto engine =
      pike::session::WorkspaceEngine::Create(loop, adapter, **pool, eng_cfg);
  REQUIRE(engine.has_value());
  auto daemon = pike::frontend::DaemonServer::Start(**engine, {},
                                                    {.socket_path = sock_path});
  REQUIRE(daemon.has_value());

  const auto send_all = [](int fd, const std::string& line) {
    REQUIRE(::send(fd, line.data(), line.size(), MSG_NOSIGNAL) ==
            static_cast<ssize_t>(line.size()));
  };

  // SHUT_RD: the daemon's next streamed write hits EPIPE inside an AcpServer
  // subscription callback (deferred close). Full close: recv() == 0 tears the
  // client down while `~AcpServer` still answers the pending prompt.
  for (const bool full_close : {false, true}) {
    CAPTURE(full_close);
    const int acp_fd =
        ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    REQUIRE(acp_fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
    REQUIRE(::connect(acp_fd, reinterpret_cast<const sockaddr*>(&addr),
                      sizeof(addr)) == 0);

    send_all(acp_fd,
             std::string{R"({"jsonrpc":"2.0","id":1,"method":"session/new",)"
                         R"("params":{"cwd":")"} +
                 workspace.Path() + "\"}}\n");
    std::string reply;
    PumpUntil(loop, [acp_fd, &reply]() {
      char buf[4096];
      const ssize_t n = ::recv(acp_fd, buf, sizeof(buf), MSG_DONTWAIT);
      if (n > 0) {
        reply.append(buf, static_cast<std::size_t>(n));
      }
      return reply.find('\n') != std::string::npos;
    });
    glz::generic doc{};
    REQUIRE_FALSE(glz::read_json(doc, reply.substr(0, reply.find('\n'))));
    const std::string sid = doc["result"]["sessionId"].get_string();
    REQUIRE(!sid.empty());

    send_all(acp_fd,
             std::string{R"({"jsonrpc":"2.0","id":"hang-1","method":)"
                         R"("session/prompt","params":{"sessionId":")"} +
                 sid + R"(","prompt":[{"type":"text","text":"hi"}]}})" + "\n");
    PumpUntil(loop, [&engine, &sid]() {
      const auto* coord = (*engine)->GetSession(sid);
      return coord != nullptr &&
             coord->Snapshot().status == pike::session::SessionStatus::kRunning;
    });
    REQUIRE((*daemon)->ConnectedClientCount() == 1);

    if (full_close) {
      (void)::close(acp_fd);
    } else {
      REQUIRE(::shutdown(acp_fd, SHUT_RD) == 0);
    }
    PumpUntil(loop,
              [&daemon]() { return (*daemon)->ConnectedClientCount() == 0; });
    PumpUntil(loop, [&engine, &sid]() {
      return (*engine)->GetSession(sid)->Snapshot().status ==
             pike::session::SessionStatus::kIdle;
    });
    if (!full_close) {
      (void)::close(acp_fd);
    }
  }
  (*daemon)->Stop();
}
