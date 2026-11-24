#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "../session/TempSessionDb.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/frontend/DaemonServer.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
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
  bool CancelActive() override { return false; }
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

  // 2. Client 1 attaches over UnixSocketSessionChannel, starts a prompt, and
  //    detaches MID-RUN before the 40ms reply completes!
  pike::session::SessionOpenSpec spec1;
  spec1.mode = pike::session::SessionOpenSpec::Mode::kNew;
  spec1.cwd = workspace.Path();
  auto client1 =
      pike::frontend::UnixSocketSessionChannel::Connect(loop, sock_path, spec1);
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
      pike::frontend::UnixSocketSessionChannel::Connect(loop, sock_path, spec2);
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
