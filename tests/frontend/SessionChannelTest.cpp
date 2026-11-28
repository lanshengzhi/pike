#include <doctest/doctest.h>

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/frontend/DaemonServer.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/EventLoop.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace {

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-channel-XXXXXX";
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

class FakeSessionTransport final : public pike::frontend::SessionTransport {
 public:
  FakeSessionTransport(pike::EventLoop& loop, InitialState init)
      : loop_(loop), init_(std::move(init)) {}

  pike::EventLoop& Loop() noexcept override { return loop_; }
  bool IsRemote() const noexcept override { return true; }
  bool IsConnected() const noexcept override { return connected_; }

  InitialState LoadInitialState() const override { return init_; }

  void Start(EventSink sink) override { sink_ = std::move(sink); }

  pike::Result<std::uint64_t> Submit(
      const pike::session::SessionCommand& command) override {
    if (!connected_) {
      return pike::Fail(pike::ErrorCode::kIoError, "disconnected");
    }
    const std::uint64_t id = next_req_id_++;
    submitted.push_back({id, command});
    return id;
  }

  pike::AsyncOp RefreshModels(ModelRefreshCallback on_complete) override {
    if (on_complete) {
      on_complete(refreshed_models);
    }
    return {};
  }

  void Disconnect() override { connected_ = false; }

  void EmitEvent(const pike::session::ReadModelEvent& ev) {
    if (sink_.on_event) {
      sink_.on_event(ev);
    }
  }

  void EmitPatch(pike::session::ReadModelPatchPayload payload) {
    EmitEvent(pike::session::ReadModelEvent{pike::session::ReadModelPatch{
        .revision = ++rev_, .payload = std::move(payload)}});
  }

  void EmitAck(std::uint64_t req_id, bool ok,
               std::optional<pike::Error> err = std::nullopt) {
    if (sink_.on_command_ack) {
      sink_.on_command_ack(req_id, ok, err);
    }
  }

  void EmitTransportError(const pike::Error& err, bool disconnected) {
    if (disconnected) {
      connected_ = false;
    }
    if (sink_.on_error) {
      sink_.on_error(err, disconnected);
    }
  }

  struct Submitted {
    std::uint64_t req_id{0};
    pike::session::SessionCommand command{};
  };

  std::vector<Submitted> submitted{};
  std::vector<pike::ai::ModelInfo> refreshed_models{};

 private:
  pike::EventLoop& loop_;
  InitialState init_{};
  EventSink sink_{};
  bool connected_{true};
  std::uint64_t next_req_id_{1};
  std::uint64_t rev_{1};
};

pike::frontend::SessionTransport::InitialState MakeSampleRemoteState() {
  pike::frontend::SessionTransport::InitialState init{};
  init.snapshot.session_id = "sess-opt-1";
  init.snapshot.cwd = "/tmp/ws";
  init.snapshot.provider = "anthropic";
  init.snapshot.model = "anthropic/claude-sonnet-4-5";
  init.snapshot.thinking_level = "low";
  init.available_models = {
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
      pike::ai::ModelInfo{
          .id = "gemini-2.5-pro",
          .name = "Gemini 2.5 Pro",
          .provider = "google",
          .reasoning_levels = {pike::ai::ThinkingLevel::kLow,
                               pike::ai::ThinkingLevel::kMedium,
                               pike::ai::ThinkingLevel::kHigh},
      },
  };
  return init;
}

void RunDualTransportConformance(bool remote) {
  CAPTURE(remote);
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  const std::string workspace = dir.Path() + "/ws";
  const std::string session_dir = dir.Path() + "/sessions";
  const std::string sock_path = dir.Path() + "/daemon.sock";
  const std::string sse_path =
      std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
  std::error_code ec;
  std::filesystem::create_directories(workspace, ec);

  const std::string mock_models = R"([
    {"id":"claude-sonnet-4-5","name":"Claude Sonnet 4.5","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","high"],"input_modalities":["text"]},
    {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
  ])";
  ScopedEnvVar env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnvVar env_models{"PIKE_MOCK_MODELS", mock_models};
  ScopedEnvVar env_sse{"PIKE_MOCK_SSE", sse_path};
  ScopedEnvVar env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnvVar env_ws{"PIKE_WORKSPACE", workspace};

  pike::frontend::FrontendRuntime::Options opts;
  opts.session = pike::session::SessionOpenSpec::New("conf-sess", session_dir);
  opts.session.cwd = workspace;
  opts.tools.no_mcp = true;
  opts.offline = true;
  opts.approval_mode = pike::session::ApprovalPolicyMode::kAutoApprove;

  auto runtime = pike::frontend::FrontendRuntime::Open(std::move(opts));
  if (!runtime.has_value()) {
    FAIL(pike::FormatError(runtime.error()));
    return;
  }

  std::unique_ptr<pike::frontend::DaemonServer> daemon;
  std::unique_ptr<pike::frontend::SessionChannel> channel;

  if (remote) {
    auto started = pike::frontend::DaemonServer::Start(
        **runtime, {.socket_path = sock_path});
    REQUIRE(started.has_value());
    daemon = std::move(*started);

    pike::session::SessionOpenSpec attach_spec =
        pike::session::SessionOpenSpec::Open(
            (*runtime)->Session().Snapshot().session_id, session_dir);
    attach_spec.cwd = workspace;
    auto connected = pike::frontend::SessionChannel::ConnectUnixSocket(
        (*runtime)->Loop(), sock_path, attach_spec);
    REQUIRE(connected.has_value());
    channel = std::move(*connected);
  } else {
    channel = pike::frontend::SessionChannel::CreateInProcess(**runtime);
  }

  REQUIRE(channel != nullptr);
  CHECK(channel->IsRemote() == remote);
  CHECK(channel->IsConnected());
  CHECK(!channel->Snapshot().session_id.empty());
  CHECK(channel->AvailableModels().size() == 2);

  // 1. Live Subscribe receives events and Reset() stops further delivery.
  int events_seen = 0;
  auto sub = channel->Subscribe(
      [&events_seen](const pike::session::ReadModelEvent&) { ++events_seen; });
  REQUIRE(channel
              ->Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "hello conformance"}})
              .has_value());
  PumpUntil(channel->Loop(), [&channel]() {
    return channel->Snapshot().status == pike::session::SessionStatus::kIdle &&
           channel->Snapshot().prompt_runs == 1;
  });
  CHECK(events_seen > 0);

  const int events_before_reset = events_seen;
  sub.Reset();

  // 2. Scoped model cycling + thinking cycling behave identically.
  const auto models = channel->AvailableModels();
  channel->SetScopedModels({
      pike::ai::ScopedModel{
          .model = models[0],
          .thinking_level = pike::ai::ThinkingLevel::kHigh,
      },
      pike::ai::ScopedModel{
          .model = models[1],
          .thinking_level = std::nullopt,
      },
  });
  CHECK(channel->ScopedModels().size() == 2);

  auto cyc_fwd = channel->CycleModel(/*backward=*/false);
  REQUIRE(cyc_fwd.has_value());
  REQUIRE(cyc_fwd->has_value());
  CHECK((*cyc_fwd)->model.id == "gpt-4o-mini");
  CHECK((*cyc_fwd)->thinking_level == pike::ai::ThinkingLevel::kOff);
  CHECK((*cyc_fwd)->is_scoped);

  auto cyc_back = channel->CycleModel(/*backward=*/true);
  REQUIRE(cyc_back.has_value());
  REQUIRE(cyc_back->has_value());
  CHECK((*cyc_back)->model.id == "claude-sonnet-4-5");
  CHECK((*cyc_back)->thinking_level == pike::ai::ThinkingLevel::kHigh);

  auto cyc_think = channel->CycleThinkingLevel();
  REQUIRE(cyc_think.has_value());
  REQUIRE(cyc_think->has_value());
  CHECK(*cyc_think == pike::ai::ThinkingLevel::kOff);

  PumpUntil(channel->Loop(), [&channel]() {
    return channel->Snapshot().thinking_level == "off" &&
           channel->Snapshot().model.find("claude-sonnet-4-5") !=
               std::string::npos;
  });
  CHECK(events_seen == events_before_reset);

  // 3. RefreshModels completes cleanly.
  std::optional<pike::Result<std::size_t>> refreshed;
  auto refresh_op =
      channel->RefreshModels([&refreshed](pike::Result<std::size_t> res) {
        refreshed = std::move(res);
      });
  (void)refresh_op;
  PumpUntil(channel->Loop(), [&refreshed]() { return refreshed.has_value(); });
  REQUIRE(refreshed->has_value());
  CHECK(**refreshed == 2);

  // 4. Disconnect flips connection state and rejects subsequent Submit().
  channel->Disconnect();
  CHECK_FALSE(channel->IsConnected());
  CHECK_FALSE(
      channel
          ->Submit(pike::session::SessionCommand{
              pike::session::SubmitPrompt{.prompt = "after disconnect"}})
          .has_value());

  channel.reset();
  if (daemon) {
    daemon->Stop();
  }
}

}  // namespace

TEST_CASE(
    "SessionChannel: remote optimistic SwitchModel and SetThinkingLevel roll "
    "back on Ack failure") {
  pike::EventLoop loop;
  auto owned =
      std::make_unique<FakeSessionTransport>(loop, MakeSampleRemoteState());
  FakeSessionTransport& transport = *owned;
  auto channel = pike::frontend::SessionChannel::Create(std::move(owned));

  std::string model_seen_in_error_cb;
  std::string thinking_seen_in_error_cb;
  int error_count = 0;
  auto err_sub = channel->SubscribeErrors(
      [&](const pike::Error& /*err*/, bool disconnected) {
        CHECK_FALSE(disconnected);
        ++error_count;
        model_seen_in_error_cb = channel->Snapshot().model;
        thinking_seen_in_error_cb = channel->Snapshot().thinking_level;
      });

  // Optimistic SwitchModel updates immediately, then rolls back on failed Ack.
  REQUIRE(channel->SwitchModel("openai/gpt-4o-mini").has_value());
  REQUIRE(transport.submitted.size() == 1);
  CHECK(channel->Snapshot().model == "openai/gpt-4o-mini");
  CHECK(channel->ActiveModel() == "openai/gpt-4o-mini");

  transport.EmitAck(
      transport.submitted[0].req_id, /*ok=*/false,
      pike::MakeError(pike::ErrorCode::kInvalidArgument, "model unavailable"));
  CHECK(error_count == 1);
  CHECK(model_seen_in_error_cb == "anthropic/claude-sonnet-4-5");
  CHECK(channel->Snapshot().model == "anthropic/claude-sonnet-4-5");
  CHECK(channel->ActiveModel() == "anthropic/claude-sonnet-4-5");
  CHECK(channel->Snapshot().last_error_message == "model unavailable");

  // Optimistic CycleThinkingLevel ("low" -> "high") rolls back to "low".
  auto next = channel->CycleThinkingLevel();
  REQUIRE(next.has_value());
  REQUIRE(next->has_value());
  CHECK(*next == pike::ai::ThinkingLevel::kHigh);
  CHECK(channel->Snapshot().thinking_level == "high");
  REQUIRE(transport.submitted.size() == 2);

  transport.EmitAck(
      transport.submitted[1].req_id, /*ok=*/false,
      pike::MakeError(pike::ErrorCode::kInvalidArgument, "session busy"));
  CHECK(error_count == 2);
  CHECK(thinking_seen_in_error_cb == "low");
  CHECK(channel->Snapshot().thinking_level == "low");

  err_sub.Reset();
}

TEST_CASE(
    "SessionChannel: rapid remote model cycles reconcile partial Ack failures, "
    "server normalization, disconnect, and full base snapshots") {
  pike::EventLoop loop;
  auto owned =
      std::make_unique<FakeSessionTransport>(loop, MakeSampleRemoteState());
  FakeSessionTransport& transport = *owned;
  auto channel = pike::frontend::SessionChannel::Create(std::move(owned));

  // Case A: 2x CycleModel in flight -> 1st succeeds, 2nd fails -> rolls back
  // to the 1st accepted model (NOT the original pre-cycle model).
  auto c1 = channel->CycleModel(/*backward=*/false);
  REQUIRE(c1.has_value());
  REQUIRE(c1->has_value());
  CHECK((*c1)->model.id == "gpt-4o-mini");
  CHECK(channel->Snapshot().model == "openai/gpt-4o-mini");
  CHECK(channel->Snapshot().thinking_level == "off");

  auto c2 = channel->CycleModel(/*backward=*/false);
  REQUIRE(c2.has_value());
  REQUIRE(c2->has_value());
  CHECK((*c2)->model.id == "gemini-2.5-pro");
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");

  // Submitted commands: [0] SwitchModel(gpt-4o-mini), [1] SetThinking(kOff),
  // [2] SwitchModel(gemini-2.5-pro).
  REQUIRE(transport.submitted.size() == 3);

  transport.EmitPatch(pike::session::SessionSettingsChanged{
      .model = std::string{"openai/gpt-4o-mini"},
  });
  transport.EmitAck(transport.submitted[0].req_id, /*ok=*/true);
  transport.EmitPatch(pike::session::SessionSettingsChanged{
      .thinking_level = std::string{"off"},
  });
  transport.EmitAck(transport.submitted[1].req_id, /*ok=*/true);
  // While req 2 is still in flight, UI still shows the latest optimistic model.
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");

  // Req 2 fails -> rolls back to accepted "openai/gpt-4o-mini".
  transport.EmitAck(
      transport.submitted[2].req_id, /*ok=*/false,
      pike::MakeError(pike::ErrorCode::kInvalidArgument, "quota exceeded"));
  CHECK(channel->Snapshot().model == "openai/gpt-4o-mini");

  // Case B: 1st fails, 2nd succeeds with server-normalized model name.
  transport.submitted.clear();
  REQUIRE(channel->SwitchModel("google/gemini-2.5-pro").has_value());
  REQUIRE(channel->SwitchModel("claude-sonnet-4-5").has_value());
  REQUIRE(transport.submitted.size() == 2);

  transport.EmitAck(
      transport.submitted[0].req_id, /*ok=*/false,
      pike::MakeError(pike::ErrorCode::kInvalidArgument, "first rejected"));
  // Pending req 1 still owns optimistic state.
  CHECK(channel->Snapshot().model == "claude-sonnet-4-5");

  transport.EmitPatch(pike::session::SessionSettingsChanged{
      .model = std::string{"anthropic/claude-sonnet-4-5"},
  });
  transport.EmitAck(transport.submitted[1].req_id, /*ok=*/true);
  // Snaps to server-normalized canonical name once no pending updates remain.
  CHECK(channel->Snapshot().model == "anthropic/claude-sonnet-4-5");

  // Case C: Full ReadModelBase snapshot supersedes pending optimistic state.
  transport.submitted.clear();
  REQUIRE(channel->SwitchModel("openai/gpt-4o-mini").has_value());
  CHECK(channel->Snapshot().model == "openai/gpt-4o-mini");

  pike::session::ReadModelBase reset_snap = channel->Snapshot();
  reset_snap.model = "google/gemini-2.5-pro";
  transport.EmitEvent(pike::session::ReadModelEvent{reset_snap});
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");
  transport.EmitAck(
      transport.submitted[0].req_id, /*ok=*/false,
      pike::MakeError(pike::ErrorCode::kInvalidArgument, "stale"));
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");

  // Case D: SessionReplaced patch supersedes pending optimistic state.
  transport.submitted.clear();
  REQUIRE(channel->SwitchModel("openai/gpt-4o-mini").has_value());
  CHECK(channel->Snapshot().model == "openai/gpt-4o-mini");
  transport.EmitPatch(pike::session::SessionReplaced{
      .reason = "new",
      .session_id = "sess-replaced-2",
      .cwd = "/tmp/ws",
      .provider = "anthropic",
      .model = "anthropic/claude-sonnet-4-5",
      .thinking_level = "high",
  });
  CHECK(channel->Snapshot().model == "anthropic/claude-sonnet-4-5");
  CHECK(channel->Snapshot().thinking_level == "high");
  transport.EmitAck(
      transport.submitted[0].req_id, /*ok=*/false,
      pike::MakeError(pike::ErrorCode::kInvalidArgument, "stale after reset"));
  CHECK(channel->Snapshot().model == "anthropic/claude-sonnet-4-5");

  // Case E: Real DaemonServer wire order (Ack BEFORE 0ms-pumped ReadModelPatch)
  // across 2x back-to-back switches: req 1's Patch arrives between Ack(1, true)
  // and Ack(2, true). Successful Ack(2, true) MUST NOT revert model back to
  // req 1!
  transport.submitted.clear();
  REQUIRE(channel->SwitchModel("openai/gpt-4o-mini").has_value());
  REQUIRE(channel->SwitchModel("google/gemini-2.5-pro").has_value());
  REQUIRE(transport.submitted.size() == 2);

  transport.EmitAck(transport.submitted[0].req_id, /*ok=*/true);
  transport.EmitPatch(pike::session::SessionSettingsChanged{
      .model = std::string{"openai/gpt-4o-mini"},
  });
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");
  transport.EmitAck(transport.submitted[1].req_id, /*ok=*/true);
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");
  transport.EmitPatch(pike::session::SessionSettingsChanged{
      .model = std::string{"google/gemini-2.5-pro"},
  });
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");

  // Case F: Explicit Disconnect() rolls back unacknowledged optimistic state.
  transport.submitted.clear();
  REQUIRE(channel->SwitchModel("openai/gpt-4o-mini").has_value());
  REQUIRE(channel
              ->Submit(
                  pike::session::SessionCommand{pike::session::SetThinkingLevel{
                      .level = pike::ai::ThinkingLevel::kLow}})
              .has_value());
  CHECK(channel->Snapshot().model == "openai/gpt-4o-mini");
  CHECK(channel->Snapshot().thinking_level == "low");
  channel->Disconnect();
  CHECK_FALSE(channel->IsConnected());
  CHECK(channel->Snapshot().model == "google/gemini-2.5-pro");
  CHECK(channel->Snapshot().thinking_level == "high");

  // Case G: Unexpected disconnect also rolls back unacknowledged optimistic
  // state.
  auto owned2 =
      std::make_unique<FakeSessionTransport>(loop, MakeSampleRemoteState());
  FakeSessionTransport& transport2 = *owned2;
  auto channel2 = pike::frontend::SessionChannel::Create(std::move(owned2));
  REQUIRE(channel2->SwitchModel("openai/gpt-4o-mini").has_value());
  CHECK(channel2->Snapshot().model == "openai/gpt-4o-mini");
  transport2.EmitTransportError(
      pike::MakeError(pike::ErrorCode::kIoError, "peer closed"),
      /*disconnected=*/true);
  CHECK(channel2->Snapshot().model == "anthropic/claude-sonnet-4-5");
  CHECK_FALSE(channel2->IsConnected());
}

TEST_CASE(
    "SessionChannel: UnixSocketSessionTransport preserves events arriving in "
    "the same recv burst as DaemonServerAttached") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string sock_path = dir.Path() + "/burst.sock";

  const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  REQUIRE(listen_fd >= 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
  REQUIRE(::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr),
                 sizeof(addr)) == 0);
  REQUIRE(::listen(listen_fd, 2) == 0);

  const pid_t pid = ::fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    const int cfd = ::accept(listen_fd, nullptr, nullptr);
    if (cfd >= 0) {
      char ch = '\0';
      while (::recv(cfd, &ch, 1, 0) == 1 && ch != '\n') {
      }
      pike::session::ReadModelBase snap{};
      snap.session_id = "burst-sid";
      snap.cwd = dir.Path();
      snap.model = "initial-model";
      const std::string attached = pike::frontend::SerializeDaemonServerFrame(
          pike::frontend::DaemonServerFrame{
              pike::frontend::DaemonServerAttached{
                  .ok = true,
                  .snapshot = snap,
              }});
      const std::string patch_event =
          pike::frontend::SerializeDaemonServerFrame(
              pike::frontend::DaemonServerFrame{
                  pike::frontend::DaemonServerEvent{
                      .event =
                          pike::session::ReadModelEvent{
                              pike::session::ReadModelPatch{
                                  .revision = 2,
                                  .payload =
                                      pike::session::SessionSettingsChanged{
                                          .model = std::string{"burst-model"},
                                      },
                              }},
                  }});
      // Deliver Attached + follow-up Event in ONE send() burst!
      const std::string combined = attached + "\n" + patch_event + "\n";
      (void)::send(cfd, combined.data(), combined.size(), MSG_NOSIGNAL);
      // Wait for client detach/close.
      while (::recv(cfd, &ch, 1, 0) > 0) {
      }
      (void)::close(cfd);
    }
    (void)::close(listen_fd);
    _exit(0);
  }
  (void)::close(listen_fd);

  pike::EventLoop loop;
  pike::session::SessionOpenSpec spec;
  spec.cwd = dir.Path();
  auto channel =
      pike::frontend::SessionChannel::ConnectUnixSocket(loop, sock_path, spec);
  REQUIRE(channel.has_value());
  CHECK((*channel)->Snapshot().session_id == "burst-sid");
  CHECK((*channel)->Snapshot().model == "burst-model");

  (*channel)->Disconnect();
  channel->reset();
  int wstatus = 0;
  (void)::waitpid(pid, &wstatus, 0);
  (void)::unlink(sock_path.c_str());
}

TEST_CASE("SessionChannel conformance: in-process transport") {
  RunDualTransportConformance(/*remote=*/false);
}

TEST_CASE("SessionChannel conformance: unix-socket daemon transport") {
  RunDualTransportConformance(/*remote=*/true);
}

TEST_CASE(
    "SessionChannel: RefreshModels survives synchronous channel destruction "
    "from catalog subscriber") {
  pike::EventLoop loop;
  auto owned =
      std::make_unique<FakeSessionTransport>(loop, MakeSampleRemoteState());
  owned->refreshed_models = {
      pike::ai::ModelInfo{
          .id = "claude-sonnet-4-5",
          .name = "Claude Sonnet 4.5",
          .provider = "anthropic",
      },
      pike::ai::ModelInfo{
          .id = "gpt-4o-mini",
          .name = "GPT-4o mini",
          .provider = "openai",
      },
      pike::ai::ModelInfo{
          .id = "gpt-4o",
          .name = "GPT-4o",
          .provider = "openai",
      },
  };
  auto channel = pike::frontend::SessionChannel::Create(std::move(owned));

  bool subscriber_fired = false;
  pike::frontend::ChannelSubscription sub =
      channel->SubscribeCatalogUpdated([&]() {
        subscriber_fired = true;
        channel.reset();
      });

  std::optional<pike::Result<std::size_t>> observed;
  (void)channel->RefreshModels(
      [&](pike::Result<std::size_t> count) { observed = std::move(count); });

  CHECK(subscriber_fired);
  CHECK(channel == nullptr);
  REQUIRE(observed.has_value());
  REQUIRE(observed->has_value());
  CHECK(**observed == 3U);
}
