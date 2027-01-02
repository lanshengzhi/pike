#include "PropertyTest.hpp"
#include "ScopedFileSizeLimit.hpp"
#include "TestDsl.hpp"
#include "pike/session/internal/SessionAppendFault.hpp"

#include <filesystem>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::testing;
using namespace pike::tools;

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
    ScopedFileSizeLimit limit{0};
    CheckErr(session->Submit(SwitchModel{.model = "b/beta"}),
             ErrorCode::kIoError);
  }
  SUBCASE("only a prefix of the append fits") {
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(before.session_locator, ec);
    REQUIRE_FALSE(ec);
    ScopedFileSizeLimit limit{bytes + 1};
    CheckErr(session->Submit(SwitchModel{.model = "b/beta"}),
             ErrorCode::kIoError);
  }
  SUBCASE("a failed thinking change keeps the original request") {
    ScopedFileSizeLimit limit{0};
    CheckErr(session->Submit(SetThinkingLevel{.level = ThinkingLevel::kOff}),
             ErrorCode::kIoError);
  }
  SUBCASE("a combined model and thinking choice fails") {
    ScopedFileSizeLimit limit{0};
    CheckErr(session->Submit(SwitchModel{.model = "b/beta",
                                         .thinking = ThinkingLevel::kOff}),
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
  const auto* saved = FindRecord<ModelChangeRecord>(
      reopened->Snapshot(), [](const auto& entry) {
        return entry.model_id == "b/beta" && entry.provider == "b";
      });
  CHECK((saved != nullptr) == switched);
  if (saved) {
    const auto* level = FindRecord<ThinkingLevelChangeRecord>(
        reopened->Snapshot(),
        [](const auto& entry) { return entry.thinking_level == "low"; });
    REQUIRE(level != nullptr);
    CHECK(level->parent_id == saved->id);
  }
  REQUIRE(PromptSync(loop, *reopened, "after restart"));
  CHECK(first.size() == (switched ? 1U : 3U));
  CHECK(second.size() == (switched ? 2U : 0U));
  CheckContainsAll(requests.back(),
                   {"private history", "next prompt", "after restart"});
}

TEST_CASE("An uncertain model save blocks further effects until recovery") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  TempSessionDir sessions;
  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("reply"), TextTurn("next")}});
  auto session = OpenDurableSession(
      loop, models, pipeline,
      SessionOpenSpec::WithSessionId("uncertain", sessions.path()),
      {.model = "first"});
  REQUIRE(PromptSync(loop, *session, "start"));
  const auto cursor = session->Snapshot().active_cursor;
  StreamRecorder stream{*session};
  {
    pike::session::internal::ScopedLostAppendAcknowledgement lost;
    CheckErr(session->Submit(SwitchModel{.model = "second"}),
             ErrorCode::kIoError);
  }
  CHECK(stream.Captured().patches.empty());
  CHECK(session->Snapshot().model == "first");
  CHECK(session->Snapshot().active_cursor == cursor);
  CheckErr(session->Submit(SubmitPrompt{"blocked"}), ErrorCode::kIoError);
  CheckErr(session->Submit(RunUserBash{.command = "touch unexpected"}),
           ErrorCode::kIoError);
  CheckErr(session->Submit(SetSessionName{"blocked"}), ErrorCode::kIoError);
  CheckErr(session->CycleModel(), ErrorCode::kIoError);
  CheckErr(session->CycleThinkingLevel(), ErrorCode::kIoError);
  CheckErr(session->ForkSnapshot(), ErrorCode::kIoError);
  CHECK(models.Inference().RecordedRequests().size() == 1);
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(workspace.Path() + "/unexpected", ec));
  CHECK_FALSE(ec);
  REQUIRE(session->Submit(
      ExportSession{.output_path = workspace.Path() + "/history.jsonl"}));
  REQUIRE(session->Submit(CloseSession{}));
  session.reset();
  auto reopened = OpenDurableSession(
      loop, models, pipeline,
      SessionOpenSpec::Open("uncertain", sessions.path()), {.model = "first"});
  CHECK(reopened->Snapshot().model == "second");
  REQUIRE(PromptSync(loop, *reopened, "recovered"));
}

TEST_CASE("An explicit model and thinking choice is one saved transition") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  TempSessionDir sessions;
  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("reply")}});
  auto session = OpenDurableSession(
      loop, models, pipeline,
      SessionOpenSpec::WithSessionId("combined", sessions.path()),
      {.model = "first", .thinking = ThinkingLevel::kHigh});
  REQUIRE(PromptSync(loop, *session, "start"));
  StreamRecorder stream{*session};
  REQUIRE(session->Submit(
      SwitchModel{.model = "second", .thinking = ThinkingLevel::kOff}));
  CHECK(CountPatches<SessionSettingsChanged>(stream.Captured().patches) == 1);
  CHECK(session->Snapshot().thinking_level == "off");
  session.reset();
  auto reopened = OpenDurableSession(
      loop, models, pipeline,
      SessionOpenSpec::Open("combined", sessions.path()), {.model = "first"});
  CHECK(reopened->Snapshot().model == "second");
  CHECK(reopened->Snapshot().thinking_level == "off");
}

TEST_CASE(
    "A model switch publishes each committed record once during a nested "
    "command") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  TempSessionDir sessions;
  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("reply")}});
  auto session = OpenDurableSession(
      loop, models, pipeline,
      SessionOpenSpec::WithSessionId("nested", sessions.path()),
      {.model = "first"});
  REQUIRE(PromptSync(loop, *session, "start"));
  StreamRecorder stream{*session};
  auto rename =
      OnPatch<SessionSettingsChanged>(*session, [&](const auto& patch) {
        if (patch.model) REQUIRE(session->Submit(SetSessionName{"renamed"}));
      });
  REQUIRE(session->Submit(SwitchModel{.model = "second"}));
  CHECK(CountPatches<RecordAppended>(stream.Captured().patches) == 2);
  CHECK(session->Snapshot().session_name == "renamed");
  VerifyPatchesMatchSnapshot(stream, session->Snapshot());
  const auto cursor = session->Snapshot().active_cursor;
  session.reset();
  auto reopened = OpenDurableSession(
      loop, models, pipeline, SessionOpenSpec::Open("nested", sessions.path()),
      {.model = "first"});
  CHECK(reopened->Snapshot().active_cursor == cursor);
}

TEST_CASE("A failed branch summary save preserves the active branch") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  TempSessionDir sessions;
  const std::string summary(1024, 'x');
  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("one"), TextTurn("two"),
                 UsageTurn(summary,
                           {.input = 40, .output = 20, .total_tokens = 60})}});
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
    // Allow the head to fit, but leave too little space for the summary.
    ScopedFileSizeLimit limit{bytes + summary.size() / 2};
    SUBCASE("supplied summary") {
      CheckErr(
          session->Submit(SwitchBranch{.record_id = root, .summary = summary}),
          ErrorCode::kIoError);
      CHECK(changes.Captured().patches.empty());
    }
    SUBCASE("generated summary") {
      CheckErr(session->Submit(
                   SwitchBranch{.record_id = root, .generate_summary = true}),
               ErrorCode::kIoError);
      CHECK(CountPatches<BranchSummaryFinished>(changes.Captured().patches) ==
            1);
      CHECK(CountPatches<BranchSwitched>(changes.Captured().patches) == 0);
      CHECK(ComputeSessionStats(session->Snapshot()).total_tokens == 60);
      REQUIRE(session->Snapshot().uncommitted_summary_usage.size() == 1);
      CHECK(session->Snapshot().uncommitted_summary_usage.front().model ==
            "mock-model");
    }
  }
  CHECK(session->Snapshot().active_cursor == leaf);
  session.reset();
  auto reopened = OpenDurableSession(
      loop, models, pipeline, SessionOpenSpec::Open("branch", sessions.path()),
      {.model = "mock-model"});
  CHECK(reopened->Snapshot().active_cursor == leaf);
}

TEST_CASE(
    "A reopened Session restores only accepted model and thinking choices") {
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
        bool on_model_b = false;
        bool wants_high = true;
        for (const Step& step : steps) {
          if (step.action == Action::kReopen) {
            session->reset();
            session = open();
            if (!session) return "reopen failed";
          } else {
            const auto change = [&]() -> Status {
              if (step.action == Action::kSwitch) {
                return (*session)->Submit(
                    SwitchModel{.model = on_model_b ? "a" : "b"});
              }
              return (*session)->Submit(
                  SetThinkingLevel{.level = wants_high ? ThinkingLevel::kLow
                                                       : ThinkingLevel::kHigh});
            };
            if (step.fail) {
              ScopedFileSizeLimit limit{0};
              const auto result = change();
              if (result || result.error().code != ErrorCode::kIoError)
                return "expected failed save";
            } else {
              if (!change()) return "expected successful save";
              if (step.action == Action::kSwitch)
                on_model_b = !on_model_b;
              else
                wants_high = !wants_high;
            }
          }
          const auto& state = (*session)->Snapshot();
          if (state.model != (on_model_b ? "b" : "a")) return "model diverged";
          if (state.thinking_level !=
              (wants_high && !on_model_b ? "high" : "low"))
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
