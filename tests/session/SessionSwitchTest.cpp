#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <filesystem>
#include <signal.h>
#include <sys/resource.h>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::testing;
using namespace pike::tools;

// Make a real append fail, then restore writes for the next prompt.
class SessionFileLimit {
 public:
  explicit SessionFileLimit(rlim_t bytes) {
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &original_) == 0);
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;
    REQUIRE(::sigaction(SIGXFSZ, &ignore, &previous_) == 0);
    const rlimit limit{bytes, original_.rlim_max};
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &limit) == 0);
  }
  ~SessionFileLimit() {
    CHECK(::setrlimit(RLIMIT_FSIZE, &original_) == 0);
    CHECK(::sigaction(SIGXFSZ, &previous_, nullptr) == 0);
  }

 private:
  rlimit original_{};
  struct sigaction previous_{};
};

TEST_CASE("A model switch routes history only after the choice is saved") {
  EventLoop loop;
  TempDir workspace;
  TempSessionDir sessions;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  std::vector<std::string> first, second;
  LoopbackHttpServer a{loop, [&](std::string_view request) {
                         first.emplace_back(request);
                         return sse::OpenAiChatReply("reply from A");
                       }};
  LoopbackHttpServer b{loop, [&](std::string_view request) {
                         second.emplace_back(request);
                         return sse::OpenAiChatReply("reply from B");
                       }};
  REQUIRE(a.ok());
  REQUIRE(b.ok());
  auto http = HttpClient::Create(loop);
  REQUIRE(http.has_value());
  RuntimeConfig config;
  config.providers["a"] = {.protocol = ProviderProtocol::kOpenAiChatCompletions,
                           .base_url = a.BaseUrl() + "/v1"};
  config.providers["b"] = {.protocol = ProviderProtocol::kOpenAiChatCompletions,
                           .base_url = b.BaseUrl() + "/v1"};
  config.declared_models["a"] = {
      {.id = "alpha", .reasoning_levels = std::vector{ThinkingLevel::kHigh}}};
  config.declared_models["b"] = {
      {.id = "beta", .reasoning_levels = std::vector{ThinkingLevel::kLow}}};
  config.default_model = "a/alpha";
  auto models = ModelRuntime::FromConfig(*http, config);
  auto session = OpenDurableSession(
      loop, models, pipeline,
      SessionOpenSpec::WithSessionId("route", sessions.path()),
      {.model = "a/alpha", .thinking = ThinkingLevel::kHigh});
  REQUIRE(PromptSync(loop, *session, "private history").has_value());
  REQUIRE(first.size() == 1);
  REQUIRE(second.empty());
  const auto before = session->Snapshot();
  StreamRecorder stream{*session};
  bool switched = false;
  SUBCASE("no switch") {}
  SUBCASE("the save fails") {
    SessionFileLimit limit{0};
    CheckErr(session->Submit(SwitchModel{.model = "b/beta"}),
             ErrorCode::kIoError);
  }
  SUBCASE("only the model record fits") {
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(before.session_locator, ec);
    REQUIRE_FALSE(ec);
    // The model record fits, but the following thinking record does not.
    SessionFileLimit limit{bytes + 220};
    CheckErr(session->Submit(SwitchModel{.model = "b/beta"}),
             ErrorCode::kIoError);
  }
  SUBCASE("a failed thinking change keeps the original request") {
    SessionFileLimit limit{0};
    CheckErr(session->Submit(SetThinkingLevel{.level = ThinkingLevel::kOff}),
             ErrorCode::kIoError);
  }
  SUBCASE("the save succeeds") {
    REQUIRE(session->Submit(SwitchModel{.model = "b/beta"}).has_value());
    switched = true;
  }
  const auto& patches = stream.Captured().patches;
  CHECK(CountPatches<SessionSettingsChanged>(patches) == (switched ? 1U : 0U));
  CHECK(CountPatches<RecordAppended>(patches) == (switched ? 2U : 0U));
  const std::string expected_model = switched ? "b/beta" : "a/alpha";
  const std::string expected_level = switched ? "low" : "high";
  CHECK(session->Snapshot().provider == (switched ? "b" : "a"));
  CHECK(session->Snapshot().model == expected_model);
  CHECK(session->Snapshot().thinking_level == expected_level);
  if (!switched)
    CHECK(session->Snapshot().active_cursor == before.active_cursor);
  VerifyPatchesMatchSnapshot(stream, session->Snapshot());
  REQUIRE(PromptSync(loop, *session, "next prompt").has_value());
  CHECK(first.size() == (switched ? 1U : 2U));
  CHECK(second.size() == (switched ? 1U : 0U));
  const auto& requests = switched ? second : first;
  REQUIRE_FALSE(requests.empty());
  CheckContainsAll(requests.back(),
                   {switched ? R"("model":"beta")" : R"("model":"alpha")",
                    "private history", "reply from A", "next prompt"});
  const auto cursor = session->Snapshot().active_cursor;
  session.reset();
  auto fresh = ModelRuntime::FromConfig(*http, std::move(config));
  auto reopened = OpenDurableSession(
      loop, fresh, pipeline, SessionOpenSpec::Open("route", sessions.path()),
      {.model = "a/alpha"});
  CHECK(reopened->Snapshot().model == expected_model);
  CHECK(reopened->Snapshot().thinking_level == expected_level);
  CHECK(reopened->Snapshot().active_cursor == cursor);
  REQUIRE(PromptSync(loop, *reopened, "after restart"));
  CHECK(first.size() == (switched ? 1U : 3U));
  CHECK(second.size() == (switched ? 2U : 0U));
  CheckContainsAll(requests.back(),
                   {"private history", "next prompt", "after restart"});
}

TEST_CASE("A failed branch summary save preserves the active branch") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  TempSessionDir sessions;
  auto models =
      ModelRuntime::CreateMock({.turns = {TextTurn("one"), TextTurn("two")}});
  auto session = OpenDurableSession(
      loop, models, pipeline,
      SessionOpenSpec::WithSessionId("branch", sessions.path()),
      {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *session, "root"));
  const auto root = session->Snapshot().active_cursor;
  REQUIRE(PromptSync(loop, *session, "leaf"));
  const auto leaf = session->Snapshot().active_cursor;
  StreamRecorder changes{*session};
  std::error_code ec;
  const auto bytes =
      std::filesystem::file_size(session->Snapshot().session_locator, ec);
  REQUIRE_FALSE(ec);
  {
    SessionFileLimit limit{bytes + 256};
    CheckErr(session->Submit(SwitchBranch{.record_id = root,
                                          .summary = std::string(1024, 'x')}),
             ErrorCode::kIoError);
  }
  CHECK(changes.Captured().patches.empty());
  CHECK(session->Snapshot().active_cursor == leaf);
  session.reset();
  auto reopened = OpenDurableSession(
      loop, models, pipeline, SessionOpenSpec::Open("branch", sessions.path()),
      {.model = "mock-model"});
  CHECK(reopened->Snapshot().active_cursor == leaf);
}

TEST_CASE("Session Store restores only accepted model and thinking choices") {
  using namespace pike::test::property;
  enum class Action { kSwitch, kThinking, kReopen };
  struct Step {
    Action action;
    bool fail;
  };
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  const Property<Step> property{
      .generate =
          [](Rng& rng) {
            return Step{static_cast<Action>(rng.Below(3)), rng.Below(2) == 0};
          },
      .run = [&](const std::vector<Step>& steps) -> std::optional<std::string> {
        TempSessionDir sessions;
        auto models = ModelRuntime::CreateMock(
            {.turns = {TextTurn("ok")},
             .models = {{.id = "a",
                         .provider = "mock",
                         .reasoning_levels = {ThinkingLevel::kLow,
                                              ThinkingLevel::kHigh}},
                        {.id = "b",
                         .provider = "mock",
                         .reasoning_levels = {ThinkingLevel::kLow}}}});
        const auto open = [&] {
          return SessionCoordinator::Open(
              loop, models, pipeline,
              {.model = "a", .thinking = ThinkingLevel::kHigh},
              SessionOpenSpec::WithSessionId("settings", sessions.path()));
        };
        auto session = open();
        if (!session || !PromptSync(loop, **session, "start"))
          return "setup failed";
        bool small = false;
        bool high = true;
        for (const Step& step : steps) {
          if (step.action == Action::kReopen) {
            session->reset();
            session = open();
            if (!session) return "reopen failed";
          } else {
            const auto change = [&]() -> Status {
              if (step.action == Action::kSwitch) {
                return (*session)->Submit(
                    SwitchModel{.model = small ? "a" : "b"});
              }
              return (*session)->Submit(SetThinkingLevel{
                  .level = high ? ThinkingLevel::kLow : ThinkingLevel::kHigh});
            };
            if (step.fail) {
              SessionFileLimit limit{0};
              const auto result = change();
              if (result || result.error().code != ErrorCode::kIoError)
                return "expected failed save";
            } else {
              if (!change()) return "expected successful save";
              if (step.action == Action::kSwitch)
                small = !small;
              else
                high = !high;
            }
          }
          const auto& state = (*session)->Snapshot();
          if (state.model != (small ? "b" : "a")) return "model diverged";
          if (state.thinking_level != (high && !small ? "high" : "low"))
            return "thinking diverged";
        }
        return std::nullopt;
      },
      .print = [](const Step& step) -> std::string {
        if (step.action == Action::kReopen) return "reopen";
        const std::string change =
            step.action == Action::kSwitch ? "switch" : "thinking";
        return step.fail ? "fail " + change : change;
      }};
  Check(property, {.runs = 40, .max_ops = 16});
  CheckExhaustive(property,
                  {{Action::kSwitch, false},
                   {Action::kSwitch, true},
                   {Action::kThinking, false},
                   {Action::kThinking, true},
                   {Action::kReopen, false}},
                  {.depth = 3});
}

}  // namespace
