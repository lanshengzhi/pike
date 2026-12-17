#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "TestDsl.hpp"

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;

constexpr auto kOff = ThinkingLevel::kOff;
constexpr auto kLow = ThinkingLevel::kLow;
constexpr auto kHigh = ThinkingLevel::kHigh;

// A durable workspace with a user config and two models: `big` reaches `high`,
// `small` stops at `low`.
struct SettingsRig {
  IsolatedConfigEnv env{};
  EventLoop loop{};
  TempSessionDir sessions{};
  tools::ToolPipeline pipeline{
      loop,
      {.workspace_root = env.Root(), .artifacts_dir = env.Root() + "/art"}};
  ModelRuntime models;

  explicit SettingsRig(std::string_view config,
                       std::vector<MockTurn> turns = {})
      : models(ModelRuntime::CreateMock(
            MockScript{.turns = turns.empty() ? Texts(8) : std::move(turns),
                       .models = {{.id = "big",
                                   .provider = "mock",
                                   .reasoning_levels = {kLow, kHigh},
                                   .context_window = 128000},
                                  {.id = "small",
                                   .provider = "mock",
                                   .reasoning_levels = {kLow},
                                   .context_window = 64000}}})) {
    env.WriteUserConfig(config);
  }

  static std::vector<MockTurn> Texts(int n) {
    std::vector<MockTurn> turns;
    for (int i = 0; i < n; ++i) turns.push_back(TextTurn("ok"));
    return turns;
  }

  std::unique_ptr<SessionCoordinator> Open(
      SessionOpenSpec spec = SessionOpenSpec::InMemory("s"),
      SessionCoordinator::Config cfg = {}) {
    if (cfg.model.empty()) cfg.model = "big";
    cfg.provider = "mock";
    cfg.resources = config::ResourceLoaderOptions{
        .cwd = env.Root(), .config_dir = env.ConfigDir()};
    return OpenDurableSession(loop, models, pipeline, std::move(spec),
                              std::move(cfg));
  }
  std::unique_ptr<SessionCoordinator> OpenNew() {
    return Open(SessionOpenSpec::New({}, sessions.path()));
  }
  std::unique_ptr<SessionCoordinator> Resume(
      const std::string& locator, SessionCoordinator::Config cfg = {}) {
    SessionOpenSpec spec;
    spec.mode = SessionOpenSpec::Mode::kOpen;
    spec.session_arg = locator;
    spec.session_dir = sessions.path();
    return Open(std::move(spec), std::move(cfg));
  }
  // Runs `action` as soon as the next run streams its first text.
  Status PromptWithMidRun(SessionCoordinator& c,
                          const std::function<void()>& action) {
    bool fired = false;
    [[maybe_unused]] auto sub = c.Subscribe([&](const ReadModelEvent& ev) {
      const auto* p = std::get_if<ReadModelPatch>(&ev);
      if (p == nullptr || fired ||
          !std::holds_alternative<AssistantTextDelta>(p->payload)) {
        return;
      }
      fired = true;
      action();
    });
    Status st = PromptSync(loop, c, "go");
    CHECK(fired);
    return st;
  }
  void Reload(SessionCoordinator& c) {
    REQUIRE(SubmitAndWaitPatch<ResourcesReloaded>(loop, c, ReloadResources{}));
  }
  ThinkingLevel LastRequestThinking() const {
    return models.Inference().RecordedRequests().back().thinking;
  }
};

Status SaveSetting(SessionCoordinator& c, config::UserSettingsPatch patch) {
  return c.Submit(session::UpdateUserSettings{.patch = std::move(patch)});
}

bool HasCompactionWarning(const SessionCoordinator& c) {
  return std::ranges::any_of(c.Snapshot().resources.diagnostics,
                             [](const config::ResourceDiagnostic& d) {
                               return d.scope == "compaction";
                             });
}

TEST_CASE("Session settings: session commands outlive resource events") {
  SettingsRig r{
      R"({"retry":{"enabled":true},"compaction":{"enabled":true},"cache_retention":"short"})"};
  auto c = r.Open();
  REQUIRE(c->Submit(SetAutoRetry{.enabled = false}));
  REQUIRE(c->Submit(SetAutoCompaction{.enabled = false}));
  REQUIRE(c->Submit(
      SetQueueMode{.steering_mode = config::QueueDeliveryMode::kAll,
                   .follow_up_mode = config::QueueDeliveryMode::kAll}));
  REQUIRE(c->Submit(SetCachePolicy{.cache_retention = CacheRetention::kNone}));

  const auto check = [&] {
    const ReadModelBase& s = c->Snapshot();
    CHECK_FALSE(s.auto_retry_enabled);
    CHECK_FALSE(s.auto_compaction_enabled);
    CHECK(s.steering_mode == "all");
    CHECK(s.follow_up_mode == "all");
    CHECK(s.cache_retention == "none");
  };
  check();
  SUBCASE("an unrelated resource event") {
    REQUIRE(c->Submit(SetDisabledSkills{.disabled_skills = {"foo"}}));
    check();
  }
  SUBCASE("/reload") {
    r.Reload(*c);
    check();
    // The session commands never touched the user's file.
    CHECK(config::LoadSettings(r.env.Root(), r.env.ConfigDir(), false)
              .merged.retry.enabled);
  }
}

TEST_CASE(
    "Session settings: session commands do not leak into the next session") {
  SettingsRig r{R"({"retry":{"enabled":true},"cache_retention":"short"})"};
  auto c = r.OpenNew();
  REQUIRE(PromptSync(r.loop, *c, "one"));
  REQUIRE(c->Submit(SetAutoRetry{.enabled = false}));
  REQUIRE(c->Submit(
      SetQueueMode{.steering_mode = config::QueueDeliveryMode::kAll}));
  REQUIRE(c->Submit(SetCachePolicy{.cache_retention = CacheRetention::kNone}));

  SUBCASE("new") { REQUIRE(c->Submit(NewSession{})); }
  SUBCASE("resume") {
    const std::string locator = c->Snapshot().session_locator;
    REQUIRE(c->Submit(ResumeSession{.session_path_or_id = locator}));
  }
  const ReadModelBase& s = c->Snapshot();
  CHECK(s.auto_retry_enabled);
  CHECK(s.steering_mode == "one_at_a_time");
  CHECK(s.cache_retention == "short");
}

TEST_CASE("Session settings: auto-compaction off sticks without a window") {
  SessionHarness h{{.turns = {TextTurn("x")}}, "no-window"};
  REQUIRE(h.Submit(SetAutoCompaction{.enabled = false}));
  CHECK_FALSE(h.Snapshot().auto_compaction_enabled);
}

TEST_CASE("Session settings: turning retry on restores its budget") {
  const std::string off = R"({"retry":{"enabled":false,"base_delay_ms":1}})";
  const MockTurn blip = ErrorTurn(ErrorCode::kNetworkError, "blip");

  SUBCASE("between runs") {
    SettingsRig r{off, {blip, TextTurn("ok")}};
    auto c = r.Open();
    CHECK_FALSE(c->Snapshot().auto_retry_enabled);
    REQUIRE(c->Submit(SetAutoRetry{.enabled = true}));
    CHECK(c->Snapshot().auto_retry_enabled);
    CHECK(PromptSync(r.loop, *c, "go").has_value());
  }
  SUBCASE("after the run started") {
    const MockTurn look =
        ToolTurn({TextDelta{.text = "looking"},
                  MakeToolCall("t1", "read", R"({"path":"x"})")});
    SettingsRig r{off, {look, blip, TextTurn("ok")}};
    auto c = r.Open();
    CHECK(r.PromptWithMidRun(*c, [&] {
             REQUIRE(SaveSetting(*c, {.auto_retry_enabled = true}).has_value());
           }).has_value());
    CHECK(r.models.Inference().RecordedRequests().size() == 3U);
  }
}

TEST_CASE("Session settings: thinking off is a choice, not a missing value") {
  SettingsRig r{R"({"default_thinking":"high"})"};
  auto c = r.OpenNew();
  REQUIRE(PromptSync(r.loop, *c, "one"));
  CHECK(r.LastRequestThinking() == kHigh);
  REQUIRE(c->Submit(SetThinkingLevel{.level = kOff}));

  SUBCASE("/reload keeps it, and the request agrees with the Read Model") {
    r.Reload(*c);
    CHECK(c->Snapshot().thinking_level == "off");
    REQUIRE(PromptSync(r.loop, *c, "two"));
    CHECK(r.LastRequestThinking() == kOff);
  }
  SUBCASE("resume keeps it") {
    const std::string locator = c->Snapshot().session_locator;
    c.reset();
    CHECK(r.Resume(locator)->Snapshot().thinking_level == "off");
  }
  SUBCASE("a branch that never recorded a level uses the default") {
    REQUIRE(c->Submit(SwitchBranch{}));
    CHECK(c->Snapshot().thinking_level == "high");
  }
}

TEST_CASE("Session settings: a level picked mid-run survives resume") {
  SettingsRig r{R"({"default_thinking":"high"})"};
  auto c = r.OpenNew();
  REQUIRE(PromptSync(r.loop, *c, "one"));
  // The assistant turn that started at `high` commits after this record.
  REQUIRE(r.PromptWithMidRun(*c, [&] {
    REQUIRE(c->Submit(SetThinkingLevel{.level = kLow}).has_value());
  }));
  const std::string locator = c->Snapshot().session_locator;
  c.reset();
  CHECK(r.Resume(locator)->Snapshot().thinking_level == "low");
}

TEST_CASE(
    "Session settings: launch choices beat history, history beats config") {
  SettingsRig r{R"({"default_thinking":"low"})"};
  std::string locator;
  {
    auto c = r.OpenNew();
    REQUIRE(c->Submit(SetThinkingLevel{.level = kHigh}));
    REQUIRE(PromptSync(r.loop, *c, "one"));
    locator = c->Snapshot().session_locator;
  }
  SUBCASE("nothing named at launch") {
    auto c = r.Resume(locator, {.model = "small"});
    CHECK(c->Snapshot().model == "big");
    CHECK(c->Snapshot().thinking_level == "high");
  }
  SUBCASE("thinking named at launch") {
    auto c = r.Resume(locator, {.thinking = kOff, .explicit_thinking = true});
    CHECK(c->Snapshot().model == "big");
    CHECK(c->Snapshot().thinking_level == "off");
    REQUIRE(PromptSync(r.loop, *c, "two"));
    CHECK(r.LastRequestThinking() == kOff);
    c.reset();
    CHECK(r.Resume(locator)->Snapshot().thinking_level == "off");
  }
  SUBCASE("model named at launch") {
    auto c = r.Resume(locator, {.model = "small", .explicit_model = true});
    CHECK(c->Snapshot().model == "small");
    CHECK(c->Snapshot().thinking_level == "low");
    REQUIRE(c->Submit(SwitchModel{.model = "big"}));
    CHECK(c->Snapshot().thinking_level == "high");
  }
}

TEST_CASE("Session settings: a model switch resolves thinking in the core") {
  SUBCASE("shows the clamped level and restores the choice later") {
    SettingsRig r{R"({"default_thinking":"low"})"};
    auto c = r.OpenNew();
    REQUIRE(c->Submit(SetThinkingLevel{.level = kHigh}));
    REQUIRE(PromptSync(r.loop, *c, "one"));
    bool resume = false;
    SUBCASE("in one process") {}
    SUBCASE("across resume") { resume = true; }
    const auto reopen = [&] {
      if (!resume) return;
      const std::string locator = c->Snapshot().session_locator;
      c.reset();
      c = r.Resume(locator);
    };
    reopen();
    REQUIRE(c->Submit(SwitchModel{.model = "small"}));
    CHECK(c->Snapshot().thinking_level == "low");
    REQUIRE(PromptSync(r.loop, *c, "two"));
    CHECK(r.LastRequestThinking() == kLow);
    reopen();
    CHECK(c->Snapshot().thinking_level == "low");
    REQUIRE(c->Submit(SwitchModel{.model = "big"}));
    CHECK(c->Snapshot().thinking_level == "high");
  }
  SUBCASE("the model's own setting beats the choice, until the next choice") {
    SettingsRig r{
        R"({"tui":{"model_thinking_levels":{"mock/small":"off","mock/big":"low"}}})"};
    auto c = r.OpenNew();
    REQUIRE(c->Submit(SetThinkingLevel{.level = kHigh}));
    CHECK(c->Snapshot().thinking_level == "high");
    REQUIRE(PromptSync(r.loop, *c, "one"));
    REQUIRE(c->Submit(SwitchModel{.model = "small"}));
    CHECK(c->Snapshot().thinking_level == "off");
    REQUIRE(c->Submit(SwitchModel{.model = "big"}));
    CHECK(c->Snapshot().thinking_level == "low");
  }
  SUBCASE("a level named in the scoped model list beats both") {
    SettingsRig r{R"({"tui":{"model_thinking_levels":{"mock/big":"off"}}})"};
    auto c = r.Open(SessionOpenSpec::InMemory("scoped"), {.model = "small"});
    const auto models = r.models.Catalog().AvailableModels();
    const auto big = std::ranges::find(models, "big", &ModelInfo::id);
    const auto small = std::ranges::find(models, "small", &ModelInfo::id);
    r.models.Catalog().SetScopedModels(
        {{.model = *small}, {.model = *big, .thinking_level = kHigh}});
    const auto cycled = c->CycleModel();
    REQUIRE(cycled.has_value());
    REQUIRE(cycled->has_value());
    CHECK((*cycled)->model.id == "big");
    CHECK((*cycled)->thinking_level == kHigh);
    CHECK(c->Snapshot().thinking_level == "high");
  }
}

TEST_CASE("Session settings: hand edits apply on /reload only") {
  SettingsRig r{R"({"retry":{"enabled":true},"cache_retention":"short"})"};
  auto c = r.Open();
  r.env.WriteUserConfig(
      R"({"retry":{"enabled":false},"cache_retention":"long"})");
  REQUIRE(SaveSetting(*c, {.follow_up_mode = config::QueueDeliveryMode::kAll}));
  CHECK(c->Snapshot().follow_up_mode == "all");
  CHECK(c->Snapshot().cache_retention == "short");
  CHECK(c->Snapshot().auto_retry_enabled);
  CHECK(c->Snapshot().resources.settings.retry.enabled);
  REQUIRE(PromptSync(r.loop, *c, "one"));
  CHECK(r.models.Inference().RecordedRequests()[0].cache.retention ==
        CacheRetention::kShort);
  // Saving one item keeps the hand edits that are already in the file.
  const auto disk =
      config::LoadSettings(r.env.Root(), r.env.ConfigDir(), false).merged;
  CHECK_FALSE(disk.retry.enabled);
  CHECK(disk.follow_up_mode == config::QueueDeliveryMode::kAll);

  r.Reload(*c);
  CHECK(c->Snapshot().cache_retention == "long");
  CHECK_FALSE(c->Snapshot().auto_retry_enabled);
  CHECK(c->Snapshot().follow_up_mode == "all");
}

TEST_CASE("Session settings: saving a setting the project overrides") {
  SettingsRig r{R"({"retry":{"enabled":false}})"};
  r.env.WriteProjectConfig(R"({"retry":{"enabled":false}})");
  r.env.TrustProject();
  auto c = r.Open();
  REQUIRE(c->Snapshot().resources.project_trusted);
  REQUIRE(SaveSetting(*c, {.auto_retry_enabled = true}));
  CHECK(c->Snapshot().auto_retry_enabled);
  CHECK_FALSE(c->Snapshot().resources.settings.retry.enabled);
  CHECK(config::LoadSettings(r.env.Root(), r.env.ConfigDir(), false)
            .merged.retry.enabled);
  r.Reload(*c);
  CHECK(c->Snapshot().auto_retry_enabled);
}

TEST_CASE("Session settings: saving a setting drops its session override") {
  SettingsRig r{R"({"retry":{"enabled":true}})"};
  auto c = r.Open();
  REQUIRE(c->Submit(SetAutoRetry{.enabled = false}));
  REQUIRE(SaveSetting(*c, {.auto_retry_enabled = true}));
  CHECK(c->Snapshot().auto_retry_enabled);
  r.env.WriteUserConfig(R"({"retry":{"enabled":false}})");
  r.Reload(*c);
  CHECK_FALSE(c->Snapshot().auto_retry_enabled);
}

TEST_CASE("Session settings: an unknown model has an unknown window") {
  SettingsRig r{"{}"};
  auto c = r.Open(SessionOpenSpec::InMemory("ghost"), {.model = "ghost"});
  CHECK(HasCompactionWarning(*c));
  REQUIRE(c->Submit(SwitchModel{.model = "big"}));
  CHECK_FALSE(HasCompactionWarning(*c));
  REQUIRE(PromptSync(r.loop, *c, "one"));
  REQUIRE(c->Submit(SwitchBranch{}));
  CHECK(c->Snapshot().model == "ghost");
  CHECK(HasCompactionWarning(*c));
}

}  // namespace
