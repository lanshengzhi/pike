#include <doctest/doctest.h>

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/EventLoop.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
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

  InitialState LoadInitialState() const override { return init_; }

  void Start(EventSink sink) override { sink_ = std::move(sink); }

  pike::Status Submit(const pike::session::SessionCommand& command) override {
    submitted.push_back(command);
    return pike::Ok();
  }

  pike::AsyncOp RefreshModels(ModelRefreshCallback on_complete) override {
    if (on_complete) {
      on_complete(refreshed_models);
    }
    return {};
  }

  std::vector<pike::session::SessionCommand> submitted{};
  std::vector<pike::ai::ModelInfo> refreshed_models{};

 private:
  pike::EventLoop& loop_;
  InitialState init_{};
  EventSink sink_{};
};

pike::frontend::SessionTransport::InitialState MakeSampleState() {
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

}  // namespace

TEST_CASE("SessionChannel conformance: in-process transport") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  const std::string workspace = dir.Path() + "/ws";
  const std::string session_dir = dir.Path() + "/sessions";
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

  auto runtime = pike::frontend::FrontendRuntime::Open(std::move(opts));
  if (!runtime.has_value()) {
    FAIL(pike::FormatError(runtime.error()));
    return;
  }

  auto channel = pike::frontend::SessionChannel::CreateInProcess(**runtime);
  REQUIRE(channel != nullptr);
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

  // 2. Scoped model cycling + thinking cycling update session settings.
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
}

TEST_CASE(
    "SessionChannel: RefreshModels survives synchronous channel destruction "
    "from catalog subscriber") {
  pike::EventLoop loop;
  auto owned = std::make_unique<FakeSessionTransport>(loop, MakeSampleState());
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
