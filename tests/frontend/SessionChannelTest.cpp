#include "MockProviderEnvironment.hpp"
#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProviderCredentialStore.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using pike::frontend::SessionChannel;
using pike::frontend::SessionSpec;
using pike::session::SessionOpenSpec;

SessionSpec InMemSpec(std::string session_id = {}) {
  return SessionSpec{
      .session_mode = SessionOpenSpec::Mode::kInMemory,
      .session_id = std::move(session_id),
  };
}

std::size_t TotalMcpTools(const session::ReadModelBase& snap) noexcept {
  std::size_t n = 0;
  for (const auto& s : snap.mcp_servers) n += s.tool_count;
  return n;
}

std::vector<std::string> GenesisIds(const session::ReadModelBase& snap) {
  std::vector<std::string> ids;
  for (const auto& r : snap.records)
    if (r.record &&
        std::holds_alternative<session::SessionGenesisRecord>(*r.record))
      ids.push_back(r.id);
  return ids;
}

std::string MakeGatedMcpJson(std::string_view name, std::string_view gate) {
  return std::string{R"({"mcp_servers":{")"} + std::string{name} +
         R"(":{"command":)" + json::QuoteString(FakeMcpServerBin()) +
         R"(,"args":["gate-init",)" + json::QuoteString(gate) +
         R"(],"exposure":"deferred"}}})";
}

std::unique_ptr<SessionChannel> OpenCh(SessionChannel::Options opts) {
  auto ch = SessionChannel::Open(std::move(opts));
  REQUIRE(ch.has_value());
  return std::move(*ch);
}

class ThreadedLoopbackServer {
 public:
  explicit ThreadedLoopbackServer(testing::LoopbackHttpServer::RequestHandler h)
      : wake_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    REQUIRE(wake_.Valid());
    th_ = std::thread([this, h = std::move(h)]() mutable {
      EventLoop loop;
      testing::LoopbackHttpServer srv{loop, std::move(h)};
      const OpId stop = loop.CreateOp();
      (void)loop.RegisterFd(wake_.Get(), EPOLLIN, [&](std::uint32_t) {
        std::uint64_t v = 0;
        [[maybe_unused]] auto n = ::read(wake_.Get(), &v, sizeof(v));
        loop.Complete(stop);
      });
      {
        std::lock_guard lk(mu_);
        ok_ = srv.ok();
        url_ = srv.BaseUrl();
        ready_ = true;
      }
      cv_.notify_one();
      if (srv.ok()) (void)loop.RunUntil(stop, EventLoop::Now() + 30s);
      (void)loop.RemoveFd(wake_.Get());
    });
    std::unique_lock lk(mu_);
    cv_.wait(lk, [this] { return ready_; });
  }
  ~ThreadedLoopbackServer() {
    if (wake_.Valid()) {
      const std::uint64_t one = 1;
      [[maybe_unused]] auto n = ::write(wake_.Get(), &one, sizeof(one));
    }
    if (th_.joinable()) th_.join();
  }
  bool ok() const { return ok_; }
  const std::string& BaseUrl() const { return url_; }

 private:
  UniqueFd wake_{};
  std::mutex mu_{};
  std::condition_variable cv_{};
  bool ready_{false}, ok_{false};
  std::string url_{};
  std::thread th_{};
};

}  // namespace

TEST_CASE(
    "SessionChannel: open, streaming, model/thinking cycling, tool exposure") {
  SUBCASE("open, invalid retries, subscriptions, catalog refresh, tools") {
    TempDir dir;
    const std::string mcp = dir.Path() + "/mcp.json";
    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("demo", "normal")));
    MockProviderEnvironment env{
        dir.Path(), dir.Path() + "/agent", {.mcp_config = mcp}};

    for (const char* bad : {"-1", "abc"}) {
      CAPTURE(bad);
      ScopedEnv r{"PIKE_RECOVERY_MAX_RETRIES", std::string{bad}};
      CheckErr(SessionChannel::Open({.spec = InMemSpec()}),
               ErrorCode::kInvalidArgument);
    }

    ScopedEnv r{"PIKE_RECOVERY_MAX_RETRIES", std::string{"7"}};
    auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kNew,
                               .session_dir = dir.Path() + "/sessions",
                               .session_name = "rt-test"}});
    const SessionChannel& cch = *ch;
    CHECK(ch->Models().Inference().IsMock());
    CHECK(cch.Models().Inference().IsMock());
    CHECK(TotalMcpTools(ch->Snapshot()) == 2);
    CHECK(cch.Models().Catalog().AvailableModels().empty());
    REQUIRE(PumpChannelTask(*ch, ch->Models().Catalog().Refresh()).has_value());
    CHECK(ch->Models().Catalog().AvailableModels().empty());

    int bases = 0, patches = 0;
    auto sub = ch->Subscribe([&](const session::ReadModelEvent& ev) {
      if (std::holds_alternative<session::ReadModelBase>(ev))
        ++bases;
      else
        ++patches;
    });
    CHECK(bases == 1);
    REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "hello"}).has_value());
    CHECK(patches > 0);
    const int before = patches;
    sub.Reset();
    CHECK(ch->Snapshot().session_name == "rt-test");
    CHECK(LastAssistantText(ch->Snapshot()) == "Hello, world 🎉");
    REQUIRE(ch->SwitchModel("mock").has_value());
    CHECK(ch->Snapshot().model == "mock");
    CHECK(patches == before);

    {
      auto bch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .no_mcp = true}});
      CHECK(ContainsName(bch->ActiveToolNames(), "bash"));
      CHECK_FALSE(ContainsName(bch->ActiveToolNames(), "bash_stop"));
    }
  }

  SUBCASE(
      "CycleModel and CycleThinkingLevel with scoped and catalogless mock") {
    TempDir dir;
    const std::string cat = R"([
      {"id":"claude-sonnet-4-5","name":"Sonnet","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high"],"input_modalities":["text","image"]},
      {"id":"gpt-4o-mini","name":"4o-mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
    ])";
    MockProviderEnvironment env{
        dir.Path(), dir.Path() + "/agent", {.models = cat}};

    auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                               .models = {"anthropic/*:high", "openai/*"}}});
    CHECK(ch->Models().Catalog().AvailableModels().size() == 2);
    CHECK(ch->Snapshot().model == "claude-sonnet-4-5");
    CHECK(ch->Snapshot().thinking_level == "high");
    CHECK(**ch->CycleThinkingLevel() == ai::ThinkingLevel::kOff);
    CHECK(**ch->CycleThinkingLevel() == ai::ThinkingLevel::kLow);

    auto m1 = ch->CycleModel(false);
    REQUIRE(m1.has_value());
    REQUIRE(m1->has_value());
    CHECK((*m1)->model.id == "gpt-4o-mini");
    CHECK((*m1)->thinking_level == ai::ThinkingLevel::kOff);
    CHECK((*m1)->is_scoped);
    CHECK_FALSE(ch->CycleThinkingLevel()->has_value());

    auto m2 = ch->CycleModel(true);
    CHECK((*m2)->model.id == "claude-sonnet-4-5");
    CHECK((*m2)->thinking_level == ai::ThinkingLevel::kHigh);

    const auto avail = ch->Models().Catalog().AvailableModels();
    ch->Models().Catalog().SetScopedModels({
        {.model = {.id = "missing", .provider = "anthropic"},
         .thinking_level = ai::ThinkingLevel::kHigh},
        {.model = avail[1], .thinking_level = std::nullopt},
    });
    CHECK((*ch->CycleModel(false))->model.id == "gpt-4o-mini");
    CHECK_FALSE(ch->CycleModel(false)->has_value());
    REQUIRE(PumpChannelTask(*ch, ch->Models().Catalog().Refresh()).has_value());
    CHECK(ch->Models().Catalog().AvailableModels().size() == 2U);

    ScopedEnv no_models{"PIKE_MOCK_MODELS", std::nullopt};
    auto mch =
        OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                         .thinking = ai::ThinkingLevel::kHigh}});
    CHECK_FALSE(mch->CycleModel(false)->has_value());
    CHECK(mch->Snapshot().thinking_level == "high");
  }
}

TEST_CASE("SessionChannel: named model and thinking beat history and config") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent", ws = dir.Path() + "/ws";
  REQUIRE(TryWriteFileWithParents(agent + "/config.json",
                                  R"({"default_thinking":"high"})"));
  REQUIRE(TryWriteFileWithParents(ws + "/README", "x"));
  MockProviderEnvironment env{ws, agent, {.models = R"([
      {"id":"big","provider":"mock","context_window":128000,"reasoning_levels":["low","high"]},
      {"id":"small","provider":"mock","context_window":64000,"reasoning_levels":["low"]}
    ])"}};
  ScopedEnv eh{"HOME", dir.Path() + "/home"},
      es{"PIKE_SESSION_DIR", dir.Path() + "/sessions"};

  auto off = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                              .model = "big",
                              .thinking = ai::ThinkingLevel::kOff}});
  CHECK(off->Snapshot().thinking_level == "off");

  std::string locator;
  {
    auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kNew,
                               .model = "big"}});
    CHECK(ch->Snapshot().thinking_level == "high");
    REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "t1"}).has_value());
    locator = ch->Snapshot().session_locator;
  }
  const auto resume = [&](std::string model,
                          std::optional<ai::ThinkingLevel> thinking) {
    auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kOpen,
                               .session_arg = locator,
                               .model = std::move(model),
                               .thinking = thinking}});
    return ch->Snapshot().model + "/" + ch->Snapshot().thinking_level;
  };
  CHECK(resume({}, std::nullopt) == "big/high");
  CHECK(resume("big:low", std::nullopt) == "big/low");
}

TEST_CASE("SessionChannel: Project Trust, /trust, /reload, replay, cwd") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent", ws = dir.Path() + "/ws";
  REQUIRE(TryWriteFileWithParents(ws + "/AGENTS.md", "workspace context v1"));
  REQUIRE(TryWriteFileWithParents(agent + "/keybindings.json",
                                  R"({"interrupt":"escape"})"));
  REQUIRE(TryWriteFileWithParents(ws + "/.pike/config.json",
                                  R"({"default_thinking":"high"})"));
  REQUIRE(TryWriteFileWithParents(ws + "/.pike/mcp.json",
                                  MakeFakeProjectMcpJson("proj", "normal")));
  REQUIRE(TryWriteFileWithParents(ws + "/.pike/APPEND_SYSTEM.md",
                                  "project append v1"));
  REQUIRE(TryWriteFileWithParents(ws + "/.pike/skills/proj-skill/SKILL.md",
                                  "---\ndescription: P\n---\nSkill body."));
  REQUIRE(TryWriteFileWithParents(
      ws + "/.pike/prompts/greet.md",
      "---\ndescription: G\n---\nHello $1 from ${2:-pike}!"));

  MockProviderEnvironment env{ws, agent};
  ScopedEnv eh{"HOME", dir.Path() + "/home"},
      es{"PIKE_SESSION_DIR", dir.Path() + "/sessions"};
  auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kNew,
                             .project_trust_override = false}});
  const auto base = ch->Snapshot();
  CHECK_FALSE(base.resources.project_trusted);
  CHECK(base.resources.has_trust_requiring_resources);
  CHECK(base.resources.context_files.size() == 1);
  CHECK(base.resources.skills.empty());
  CHECK(TotalMcpTools(base) == 0);

  REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "t1"}).has_value());
  const auto g1 = GenesisIds(ch->Snapshot());
  REQUIRE(g1.size() == 1U);
  CHECK(FindRecord<session::UserPromptRecord>(
            ch->Snapshot(), [](const auto& p) { return p.text == "t1"; }) !=
        nullptr);
  REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "t2"}).has_value());
  CHECK(GenesisIds(ch->Snapshot()) == g1);
  CHECK(FindRecord<session::UserPromptRecord>(
            ch->Snapshot(), [](const auto& p) { return p.text == "t2"; }) !=
        nullptr);

  auto fresh =
      OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                       .no_mcp = true,
                       .project_trust_override = false}});
  CHECK(fresh->Snapshot().thinking_level == "off");
  REQUIRE(fresh
              ->Submit(session::SetProjectTrust{
                  .action = session::ProjectTrustAction::kTrust})
              .has_value());
  CHECK(fresh->Snapshot().thinking_level == "high");

  const auto pre = ch->Snapshot();
  std::vector<session::ReadModelPatch> patches;
  auto psub = ch->Subscribe([&](const session::ReadModelEvent& ev) {
    if (const auto* p = std::get_if<session::ReadModelPatch>(&ev))
      patches.push_back(*p);
  });
  CHECK(SubmitChannelAndWaitPatch<session::ResourcesReloaded>(
            *ch,
            session::SetProjectTrust{.action =
                                         session::ProjectTrustAction::kTrust})
            .has_value());
  const auto live = ch->Snapshot();
  CHECK(live.resources.project_trusted);
  CHECK(live.resources.skills.size() == 1);
  CHECK(TotalMcpTools(live) == 2);
  auto replayed = session::ApplyReadModelPatches(pre, patches);
  REQUIRE(replayed.has_value());
  CHECK(*replayed == live);

  REQUIRE(TryWriteFile(ws + "/AGENTS.md", "workspace context v2"));
  CHECK(SubmitChannelAndWaitPatch<session::ResourcesReloaded>(
            *ch, session::ReloadResources{})
            .has_value());
  REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = R"(/greet "Pike World")"})
              .has_value());
  CHECK(FindRecord<session::RuntimeContextDeltaRecord>(
            ch->Snapshot(), [](const auto& d) {
              return std::ranges::any_of(d.sections, [](const auto& s) {
                return s.value && s.value->find("workspace context v2") !=
                                      std::string::npos;
              });
            }) != nullptr);
  CHECK(
      FindRecord<session::UserPromptRecord>(ch->Snapshot(), [](const auto& p) {
        return p.text == R"(/greet "Pike World")" &&
               p.template_name == std::optional<std::string>{"greet"} &&
               p.expanded_text == "Hello Pike World from pike!";
      }) != nullptr);
  REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "check",
                                           .invoked_skills = {"proj-skill"}})
              .has_value());
  CHECK(
      FindRecord<session::UserPromptRecord>(ch->Snapshot(), [](const auto& p) {
        return p.text == "check" &&
               p.invoked_skills == std::vector<std::string>{"proj-skill"} &&
               p.expanded_text.find("<skill name=\"proj-skill\"") !=
                   std::string::npos;
      }) != nullptr);

  const std::string trusted = dir.Path() + "/trusted",
                    untrusted = dir.Path() + "/untrusted";
  CreateDirectories(trusted + "/.pike");
  REQUIRE(TryWriteFileWithParents(untrusted + "/.pike/mcp.json",
                                  MakeFakeProjectMcpJson("demo", "normal")));
  REQUIRE(config::ProjectTrustStore{agent}
              .Set(trusted, config::TrustDecision::kTrusted)
              .has_value());
  SessionChannel::Options co;
  co.spec = InMemSpec();
  co.spec.cwd = untrusted;
  co.spec.config_dir = agent;
  co.spec.offline = true;
  auto isolated = OpenCh(std::move(co));
  CHECK_FALSE(isolated->Snapshot().resources.project_trusted);
  CHECK(TotalMcpTools(isolated->Snapshot()) == 0);
}

TEST_CASE(
    "SessionChannel: MCP sync/async startup, /mcp, /reload, early close") {
  TempDir dir;
  const std::string mcp = dir.Path() + "/mcp.json";
  MockProviderEnvironment env{
      dir.Path(), dir.Path() + "/agent", {.mcp_config = mcp}};

  SUBCASE("--no-mcp, --tools, and /mcp exposure/disable") {
    REQUIRE(TryWriteFile(mcp,
                         MakeFakeProjectMcpJson("demo", "normal", "deferred")));
    auto ch0 =
        OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                         .tools = {"read,grep"},
                         .no_mcp = true}});
    CHECK(TotalMcpTools(ch0->Snapshot()) == 0);
    CHECK(ch0->ActiveToolNames() == std::vector<std::string>{"read", "grep"});

    auto ch = OpenCh({.spec = InMemSpec()});
    CHECK(TotalMcpTools(ch->Snapshot()) == 2);
    CHECK(ContainsName(ch->ActiveToolNames(), "tool_search"));
    REQUIRE(ch->Submit(
                  session::ManageMcp{.action = session::McpAction::kSetExposure,
                                     .server = "demo",
                                     .exposure = "direct"})
                .has_value());
    CHECK(ch->Snapshot().mcp_servers[0].exposure ==
          tools::ToolExposure::kDirect);
    REQUIRE(
        ch->Submit(session::ManageMcp{.action = session::McpAction::kDisable,
                                      .server = "demo"})
            .has_value());
    CHECK(TotalMcpTools(ch->Snapshot()) == 0);
    CHECK(ch->Snapshot().mcp_servers[0].state ==
          tools::McpServerState::kDisabled);
  }

  SUBCASE("async MCP startup, early disable, /reload replace, early close") {
    const std::string gate = dir.Path() + "/mcp.gate";
    REQUIRE(TryWriteFile(mcp, MakeGatedMcpJson("demo", gate)));
    auto ch = OpenCh({.spec = InMemSpec(), .async_mcp_startup = true});
    REQUIRE(ch->Snapshot().mcp_servers.size() == 1);
    CHECK(ch->Snapshot().mcp_servers[0].name == "demo");
    CHECK(ch->Snapshot().mcp_servers[0].state ==
          tools::McpServerState::kConnecting);
    CHECK(TotalMcpTools(ch->Snapshot()) == 0);
    REQUIRE(SubmitChannelAndWaitPatch<session::McpStateUpdated>(
                *ch, session::ManageMcp{.action = session::McpAction::kDisable,
                                        .server = "demo"})
                .has_value());
    REQUIRE(ch->Snapshot().mcp_servers.size() == 1);
    CHECK(ch->Snapshot().mcp_servers[0].state ==
          tools::McpServerState::kConnecting);
    REQUIRE(TryWriteFile(gate, "go\n"));
    REQUIRE(PumpUntil(ch->Loop(), [&] {
      const auto& s = ch->Snapshot().mcp_servers;
      return s.size() == 1 && s[0].name == "demo" &&
             s[0].state == tools::McpServerState::kConnected;
    }));
    CHECK(TotalMcpTools(ch->Snapshot()) == 2);

    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("hang", "slow-init")));
    auto ch2 = OpenCh({.spec = InMemSpec(), .async_mcp_startup = true});
    REQUIRE(ch2->Snapshot().mcp_servers.size() == 1);
    CHECK(ch2->Snapshot().mcp_servers[0].state ==
          tools::McpServerState::kConnecting);
    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("fast", "normal")));
    CHECK(SubmitChannelAndWaitPatch<session::ResourcesReloaded>(
              *ch2, session::ReloadResources{})
              .has_value());
    REQUIRE(ch2->Snapshot().mcp_servers.size() == 1);
    CHECK(ch2->Snapshot().mcp_servers[0].name == "fast");
    CHECK(ch2->Snapshot().mcp_servers[0].state ==
          tools::McpServerState::kConnected);
    CHECK(TotalMcpTools(ch2->Snapshot()) == 2);

    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("hang", "slow-init")));
    auto ch3 = OpenCh({.spec = InMemSpec(), .async_mcp_startup = true});
    REQUIRE(ch3->Submit(session::CloseSession{}).has_value());
    ch3.reset();
  }
}

TEST_CASE("SessionChannel: catalog discovery, 0644 fail-closed, ETag, reload") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent", data = dir.Path() + "/data",
                    state = dir.Path() + "/state";
  for (const auto& d : {agent, data, state}) CreateDirectories(d);
  IsolatedProviderEnv iso;
  ScopedEnv em{"PIKE_MODEL", std::nullopt}, ew{"PIKE_WORKSPACE", dir.Path()},
      ec{"PIKE_CONFIG_DIR", agent}, ed{"PIKE_DATA_DIR", data},
      es{"PIKE_STATE_DIR", state}, emcp{"PIKE_MCP_CONFIG", std::nullopt};

  SUBCASE("zero providers, provenance, and 0644 fail-closed") {
    auto tui =
        OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                         .no_mcp = true}});
    CHECK(tui->Models().Catalog().AvailableModels().empty());
    CHECK(tui->Models().Catalog().ProviderStatuses().size() == 4);
    CheckErr(SessionChannel::Open(
                 {.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .no_mcp = true},
                  .prepare_exec_catalog = true}),
             ErrorCode::kAuthError);

    REQUIRE(TryWriteFile(agent + "/config.json", R"({"providers":{
      "anthropic":{"protocol":"anthropic_messages","models":[{"id":"custom-sonnet","context_window":250000,"reasoning_levels":[],"pricing":{"input_per_million":2.0,"output_per_million":10.0}}]},
      "local_vllm":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:8000/v1"}}})"));
    const config::ProviderCredentialStore cred{data};
    REQUIRE(cred.Set("anthropic", "sk-ant-123").has_value());
    REQUIRE(TryWriteFile(
        config::ModelCatalogCachePath(state),
        R"({"version":1,"providers":{"local_vllm":{"endpoint_url":"http://127.0.0.1:8000/v1/models","fetched_at_unix_sec":4102444800,"models":[{"id":"qwen","context_window":65536}]}}})"));

    auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                               .models = {"anthropic/*"},
                               .no_mcp = true,
                               .offline = true}});
    const auto cat = ch->Models().Catalog();
    CHECK(cat.AvailableModels().size() == 2);
    CHECK(ch->Snapshot().model == "anthropic/custom-sonnet");
    const auto ai = cat.ResolveModel(ch->Snapshot().model);
    REQUIRE(ai.has_value());
    CHECK(ai->provenance == ai::MetadataProvenance::kDeclared);
    CHECK(ai->reasoning_levels.empty());
    CHECK(cat.AvailableThinkingLevels(ch->Snapshot().model) ==
          std::vector<ai::ThinkingLevel>{ai::ThinkingLevel::kOff});
    REQUIRE(ch->SwitchModel("local_vllm/qwen").has_value());
    CHECK(cat.ResolveModel(ch->Snapshot().model)->provenance ==
          ai::MetadataProvenance::kCached);
    CHECK_FALSE(ch->SwitchModel("missing/x").has_value());

    REQUIRE(::chmod(cred.path().c_str(), 0644) == 0);
    auto bad = SessionChannel::Open(
        {.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                  .no_mcp = true}});
    CheckErr(bad, ErrorCode::kPermissionDenied);
    CheckHas(bad.error().message, "chmod 600");
    REQUIRE(::chmod(cred.path().c_str(), 0600) == 0);
  }

  SUBCASE("headless probe, warm cache, ETag 304, timeout, hot reload") {
    std::mutex mu;
    std::atomic<int> reqs{0};
    std::atomic<bool> ret_304{false}, delay{false};
    std::string last_inm;
    ThreadedLoopbackServer srv{
        [&](std::string_view req) -> testing::HttpResponseScript {
          ++reqs;
          {
            std::lock_guard lk(mu);
            last_inm = ExtractHeaderValue(req, "if-none-match");
          }
          if (delay) {
            auto s = sse::JsonResponse(R"({"data":[{"id":"slow"}]})");
            s.chunk_delays_ms = {600};
            return s;
          }
          if (ret_304)
            return {.status = 304,
                    .status_text = "Not Modified",
                    .headers = {{"ETag", "\"e1\""}}};
          return sse::JsonResponse(
              R"({"data":[{"id":"live-coder","context_window":131072}]})", 200,
              {{"ETag", "\"e1\""}});
        }};
    REQUIRE(srv.ok());
    const std::string gw_cfg =
        R"({"providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
        srv.BaseUrl() + R"(/v1"}}})";
    REQUIRE(TryWriteFile(agent + "/config.json", gw_cfg));
    auto exec_opts = [](std::chrono::milliseconds to) {
      return SessionChannel::Options{
          .spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                   .no_mcp = true},
          .prepare_exec_catalog = true,
          .exec_cold_probe_timeout = to,
          .catalog_cache_ttl = 600s};
    };

    auto cold = OpenCh(exec_opts(1500ms));
    CHECK(reqs == 1);
    CHECK(cold->Snapshot().model == "gw/live-coder");
    auto warm = OpenCh(exec_opts(1500ms));
    CHECK(reqs == 1);
    CHECK(warm->Snapshot().model == "gw/live-coder");

    REQUIRE(TryWriteFile(
        config::ModelCatalogCachePath(state),
        R"({"version":1,"providers":{"gw":{"endpoint_url":")" + srv.BaseUrl() +
            R"(/v1/models","fetched_at_unix_sec":1000,"etag":"\"e1\"","models":[{"id":"live-coder"}]}}})"));
    ret_304 = true;
    reqs = 0;
    auto stale = OpenCh(exec_opts(1500ms));
    REQUIRE(PumpUntil(stale->Loop(), [&] { return reqs == 1; }, 2s));
    {
      std::lock_guard lk(mu);
      CheckHas(last_inm, "\"e1\"");
    }

    ret_304 = false;
    delay = true;
    REQUIRE(TryWriteFile(config::ModelCatalogCachePath(state), "{}"));
    auto to = OpenCh(exec_opts(80ms));
    CHECK_FALSE(to->StartupDiagnostics().empty());

    delay = false;
    auto ch = OpenCh(exec_opts(1500ms));
    REQUIRE(ch->Snapshot().model == "gw/live-coder");
    REQUIRE(TryWriteFile(agent + "/config.json", "{}"));
    REQUIRE(PumpChannelTask(
                *ch, ch->Models().Providers().Reload(
                         {.refresh_catalog = false, .force_refresh = false}))
                .has_value());
    CHECK(ch->Snapshot().model.empty());

    REQUIRE(TryWriteFile(agent + "/config.json", gw_cfg));
    auto ch2 = OpenCh(exec_opts(1500ms));
    REQUIRE(ch2->Models().Providers().Remove("gw").has_value());
    CHECK(ch2->Snapshot().model.empty());

    bool f1 = false, f2 = false;
    auto s1 = ch2->Models().Catalog().SubscribeUpdated([&] {
      f1 = true;
      ch2.reset();
    });
    auto s2 = ch2->Models().Catalog().SubscribeUpdated([&] { f2 = true; });
    REQUIRE(ch2->Models()
                .Providers()
                .Add({.name = "gw",
                      .base_url = srv.BaseUrl() + "/v1",
                      .protocol = ai::ProviderProtocol::kOpenAiChatCompletions,
                      .auth_mode = ai::ProviderAuthMode::kNoAuth,
                      .allow_insecure_http = true})
                .has_value());
    CHECK(f1);
    CHECK_FALSE(f2);
    CHECK(ch2 == nullptr);
    s1.Reset();
    s2.Reset();
  }
}

TEST_CASE(
    "SessionChannel: codemode mode on/only, CLI precedence, and Genesis "
    "freeze") {
  auto find_tool = [](const std::vector<ai::ToolSchema>& tools,
                      std::string_view name) -> const ai::ToolSchema* {
    const auto it = std::ranges::find(tools, name, &ai::ToolSchema::name);
    return it != tools.end() ? &*it : nullptr;
  };
  auto find_genesis = [](const session::ReadModelBase& snap)
      -> const session::SessionGenesisRecord* {
    const auto* e = FindRecord<session::SessionGenesisRecord>(
        snap, [](const auto&) { return true; });
    return (e && e->record)
               ? &std::get<session::SessionGenesisRecord>(*e->record)
               : nullptr;
  };

  SUBCASE(
      "default opt-in, settings vs CLI precedence, and implicit activation") {
    TempDir dir;
    const std::string ws = dir.Path() + "/ws", agent = dir.Path() + "/agent";
    CreateDirectories(ws);
    CreateDirectories(agent);
    const std::string mcp_path = agent + "/mcp.json";
    REQUIRE(TryWriteFile(
        mcp_path, MakeFakeProjectMcpJson("demo", "structured", "deferred")));
    MockProviderEnvironment env{ws, agent, {.mcp_config = mcp_path}};

    // 1. Default: codemode active in mode=on, no Codemode: hints on core
    // built-in tools.
    {
      auto ch = OpenCh({.spec = InMemSpec()});
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "default"}).has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      CHECK(find_tool(reqs[0].tools, "codemode") != nullptr);
      const auto* rd = find_tool(reqs[0].tools, "read");
      REQUIRE(rd != nullptr);
      CheckLacks(rd->description, "Codemode:");
    }

    // 2. Settings default_tools -codemode opts out even if codemode.mode =
    // "only" is set.
    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"default_tools":["-codemode"],"codemode":{"mode":"only","inline_budget":250}})"));
    {
      auto ch = OpenCh({.spec = InMemSpec()});
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "settings-only-inactive"})
              .has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      CHECK(find_tool(reqs[0].tools, "codemode") == nullptr);
      const auto* rd = find_tool(reqs[0].tools, "read");
      REQUIRE(rd != nullptr);
      CheckLacks(rd->description, "Codemode:");
    }

    // 3. Settings default_tools +codemode with codemode.mode = "only"
    // applies mode = "only", keeps hidden direct tools inlined even when
    // inline_budget = 0, preserves model-only tools, and omits deferred MCP
    // from inline declarations.
    auto count_direct_decls = [](std::string_view desc) {
      std::size_t count = 0U;
      for (std::string_view sig :
           {"read(", "bash(", "edit(", "write(", "grep(", "find("}) {
        if (desc.find(sig) != std::string_view::npos) ++count;
      }
      return count;
    };
    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"default_tools":["+codemode"],"codemode":{"mode":"only","inline_budget":0}})"));
    {
      auto ch = OpenCh({.spec = InMemSpec()});
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "settings-only-active"})
              .has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      const auto* cm = find_tool(reqs[0].tools, "codemode");
      REQUIRE(cm != nullptr);
      CHECK(count_direct_decls(reqs[0].system) == 6U);
      CheckHas(reqs[0].system, "<codemode>");
      CheckLacks(cm->description, "declare const tools:");
      CheckLacks(reqs[0].system, "mcp__demo__structured_ok");
      CHECK(find_tool(reqs[0].tools, "ask_user") == nullptr);
      CHECK(find_tool(reqs[0].tools, "tool_search") != nullptr);
      CHECK(find_tool(reqs[0].tools, "read") == nullptr);
      CHECK(find_tool(reqs[0].tools, "bash") == nullptr);
      CHECK(find_tool(reqs[0].tools, "mcp__demo__structured_ok") == nullptr);
    }

    // 4. CLI --codemode-mode on overrides settings codemode.mode = "only".
    {
      auto ch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .codemode = tools::CodemodePolicy::kOn}});
      REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "cli-overrides-on"})
                  .has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      CHECK(find_tool(reqs[0].tools, "codemode") != nullptr);
      const auto* rd = find_tool(reqs[0].tools, "read");
      const auto* bs = find_tool(reqs[0].tools, "bash");
      REQUIRE(rd != nullptr);
      REQUIRE(bs != nullptr);
      CheckLacks(rd->description, "Codemode:");
      CheckLacks(bs->description, "Codemode:");
    }

    // 5. CLI --codemode-mode only implicitly activates codemode without
    // --tools +codemode and keeps hidden direct tools inlined even at the
    // default inline_budget (0).
    REQUIRE(TryWriteFile(agent + "/config.json", "{}"));
    {
      auto ch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .codemode = tools::CodemodePolicy::kOnly}});
      REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "implicit-only"})
                  .has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      const auto* cm = find_tool(reqs[0].tools, "codemode");
      REQUIRE(cm != nullptr);
      CheckLacks(cm->description, "declare const tools:");
      CHECK(count_direct_decls(reqs[0].system) == 6U);
      CHECK(find_tool(reqs[0].tools, "ask_user") == nullptr);
      CHECK(find_tool(reqs[0].tools, "read") == nullptr);
      CHECK(find_tool(reqs[0].tools, "bash") == nullptr);
    }
  }

  SUBCASE("Session Genesis freezes codemode.mode across mid-session /reload") {
    TempDir dir;
    const std::string ws = dir.Path() + "/ws", agent = dir.Path() + "/agent";
    CreateDirectories(ws);
    CreateDirectories(agent);
    MockProviderEnvironment env{ws, agent};

    // Start in mode = "on", mutate config.json to mode = "only", reload.
    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"default_tools":["+codemode"],"codemode":{"mode":"on","inline_budget":3000}})"));
    {
      auto ch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .no_mcp = true}});
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "turn 1"}).has_value());
      const auto* g1_ptr = find_genesis(ch->Snapshot());
      REQUIRE(g1_ptr != nullptr);
      const session::SessionGenesisRecord g1 = *g1_ptr;
      const auto reqs1 = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs1.size() == 1U);
      const ai::InferenceRequest req0 = reqs1[0];
      CHECK(find_tool(req0.tools, "read") != nullptr);
      CHECK(find_tool(req0.tools, "codemode") != nullptr);

      REQUIRE(TryWriteFile(
          agent + "/config.json",
          R"({"default_tools":["+codemode"],"codemode":{"mode":"only","inline_budget":0}})"));
      REQUIRE(ch->Submit(session::ReloadResources{}).has_value());
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "turn 2"}).has_value());
      const auto reqs2 = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs2.size() == 2U);
      CHECK(GenesisIds(ch->Snapshot()).size() == 1U);
      REQUIRE(find_genesis(ch->Snapshot()) != nullptr);
      CHECK(*find_genesis(ch->Snapshot()) == g1);
      CHECK(reqs2[1].system == req0.system);
      CHECK(reqs2[1].tools == req0.tools);
    }

    // Start in mode = "only", mutate config.json to mode = "on", reload.
    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"default_tools":["+codemode"],"codemode":{"mode":"only","inline_budget":1500}})"));
    {
      auto ch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .no_mcp = true}});
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "turn 1"}).has_value());
      const auto* g1_ptr = find_genesis(ch->Snapshot());
      REQUIRE(g1_ptr != nullptr);
      const session::SessionGenesisRecord g1 = *g1_ptr;
      const auto reqs1 = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs1.size() == 1U);
      const ai::InferenceRequest req0 = reqs1[0];
      CHECK(find_tool(req0.tools, "read") == nullptr);
      CHECK(find_tool(req0.tools, "codemode") != nullptr);
      CHECK(find_tool(req0.tools, "ask_user") == nullptr);

      REQUIRE(TryWriteFile(
          agent + "/config.json",
          R"({"default_tools":["+codemode"],"codemode":{"mode":"on","inline_budget":5000}})"));
      REQUIRE(ch->Submit(session::ReloadResources{}).has_value());
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "turn 2"}).has_value());
      const auto reqs2 = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs2.size() == 2U);
      CHECK(GenesisIds(ch->Snapshot()).size() == 1U);
      REQUIRE(find_genesis(ch->Snapshot()) != nullptr);
      CHECK(*find_genesis(ch->Snapshot()) == g1);
      CHECK(reqs2[1].system == req0.system);
      CHECK(reqs2[1].tools == req0.tools);
    }
  }
  SUBCASE("SessionChannel forwards three-layer host context and genesis flag") {
    TempDir dir;
    const std::string ws = dir.Path() + "/ws", agent = dir.Path() + "/agent";
    CreateDirectories(ws);
    CreateDirectories(agent);
    WriteFileWithParents(
        agent + "/skills/allowed-skill/SKILL.md",
        "---\nname: allowed-skill\ndescription: Kept skill\n---\nUse it.\n");
    WriteFileWithParents(
        agent + "/skills/blocked-skill/SKILL.md",
        "---\nname: blocked-skill\ndescription: Filtered skill\n---\nSkip.\n");
    MockProviderEnvironment env{ws, agent};

    auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                               .no_mcp = true,
                               .disabled_skills = {"blocked-skill"},
                               .host_instructions = "CHANNEL_HOST_INSTRUCTIONS",
                               .host_system_suffix =
                                   "<runtime_info>channel=ok</runtime_info>"}});
    CHECK_FALSE(ch->Snapshot().has_committed_genesis);
    REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "hello"}).has_value());
    CHECK(ch->Snapshot().has_committed_genesis);
    const auto reqs = ch->Models().Inference().RecordedRequests();
    REQUIRE(reqs.size() == 1U);
    CheckContainsAll(
        reqs[0].system,
        {"<host_instructions>", "CHANNEL_HOST_INSTRUCTIONS", "allowed-skill"});
    CheckContainsNone(reqs[0].system, {"blocked-skill", "<runtime_info>", ws});
    CheckContainsAll(reqs[0].system_suffix,
                     {"<cwd>", ws, "<runtime_info>channel=ok</runtime_info>"});
  }

  SUBCASE(
      "SessionChannel::Options codemode (off|on|only) and cache policy "
      "plumbing") {
    TempDir dir;
    const std::string ws = dir.Path() + "/ws", agent = dir.Path() + "/agent";
    CreateDirectories(ws);
    CreateDirectories(agent);
    MockProviderEnvironment env{ws, agent};

    // 1. config.json enables +codemode in "only" mode and sets
    //    cache_retention="long" + prompt_cache_scope="session".
    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"default_tools":["+codemode"],"codemode":{"mode":"only"},"cache_retention":"long","prompt_cache_scope":"session"})"));

    // 1a. Omitted SessionChannel::Options inherits config.json cache policy,
    //     while codemode=kOff explicitly disables codemode.
    {
      auto ch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .session_id = "sess-cm-off",
                           .codemode = tools::CodemodePolicy::kOff,
                           .no_mcp = true}});
      CHECK(ch->Snapshot().cache_retention == "long");
      CHECK(ch->Snapshot().prompt_cache_scope == "session");
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "cm-off"}).has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      CHECK(find_tool(reqs[0].tools, "codemode") == nullptr);
      const auto* rd = find_tool(reqs[0].tools, "read");
      REQUIRE(rd != nullptr);
      CheckLacks(rd->description, "Codemode:");
      CHECK(reqs[0].cache.retention == ai::CacheRetention::kLong);
      CHECK(reqs[0].cache.routing_key == "sess-cm-off");

      // Hot-switch via SetCachePolicy takes effect on the next inference call.
      REQUIRE(ch->Submit(session::SetCachePolicy{
                             .cache_retention = ai::CacheRetention::kNone,
                             .prompt_cache_scope = ai::PromptCacheScope::kOff})
                  .has_value());
      CHECK(ch->Snapshot().cache_retention == "none");
      CHECK(ch->Snapshot().prompt_cache_scope == "off");
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "cm-off-2"}).has_value());
      const auto reqs2 = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs2.size() == 2U);
      CHECK(reqs2[1].cache.retention == ai::CacheRetention::kNone);
      CHECK(reqs2[1].cache.routing_key.empty());
    }

    // 2. Empty config.json + explicit codemode=kOn activates codemode with
    //    direct tools + Codemode hints, and explicit cache_retention/scope.
    REQUIRE(TryWriteFile(agent + "/config.json", "{}"));
    {
      auto ch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .session_id = "sess-cm-on",
                           .cache_retention = ai::CacheRetention::kLong,
                           .prompt_cache_scope = ai::PromptCacheScope::kPrefix,
                           .codemode = tools::CodemodePolicy::kOn,
                           .no_mcp = true}});
      CHECK(ch->Snapshot().cache_retention == "long");
      CHECK(ch->Snapshot().prompt_cache_scope == "prefix");
      REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "cm-on"}).has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      CHECK(find_tool(reqs[0].tools, "codemode") != nullptr);
      const auto* rd = find_tool(reqs[0].tools, "read");
      const auto* bs = find_tool(reqs[0].tools, "bash");
      REQUIRE(rd != nullptr);
      REQUIRE(bs != nullptr);
      CheckLacks(rd->description, "Codemode:");
      CheckLacks(bs->description, "Codemode:");
      CHECK(reqs[0].cache.retention == ai::CacheRetention::kLong);
      CHECK(reqs[0].cache.routing_key.starts_with("pike-p-"));
    }

    // 3. Explicit codemode=kOnly activates codemode in kOnly exposure.
    {
      auto ch =
          OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                           .session_id = "sess-cm-only",
                           .codemode = tools::CodemodePolicy::kOnly,
                           .no_mcp = true}});
      REQUIRE(
          ch->Submit(session::SubmitPrompt{.prompt = "cm-only"}).has_value());
      const auto reqs = ch->Models().Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      CHECK(find_tool(reqs[0].tools, "codemode") != nullptr);
      CHECK(find_tool(reqs[0].tools, "ask_user") == nullptr);
      CHECK(find_tool(reqs[0].tools, "read") == nullptr);
      CHECK(find_tool(reqs[0].tools, "bash") == nullptr);
    }
  }
}

TEST_CASE("SessionChannel: turn_id, ResumeRun, prompt_dropped, and lookup") {
  TempDir dir;
  MockProviderEnvironment env{dir.Path(), dir.Path() + "/agent"};
  auto ch = OpenCh({.spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                             .no_mcp = true}});

  // Pre-commit abort on PromptAdmitted reports prompt_dropped and misses
  // active-branch lookup.
  std::optional<session::RunFinished> fin;
  auto rf_sub = ch->Subscribe([&](const session::ReadModelEvent& ev) {
    if (const auto* p = std::get_if<session::ReadModelPatch>(&ev)) {
      if (const auto* r = std::get_if<session::RunFinished>(&p->payload)) {
        fin = *r;
      }
    }
  });
  bool interrupted = false;
  auto adm_sub = ch->Subscribe([&](const session::ReadModelEvent& ev) {
    if (const auto* p = std::get_if<session::ReadModelPatch>(&ev)) {
      if (!interrupted &&
          std::holds_alternative<session::PromptAdmitted>(p->payload)) {
        interrupted = true;
        CHECK(ch->Submit(session::InterruptRun{.clear_user_queue = true})
                  .has_value());
      }
    }
  });
  REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "dropped"}).has_value());
  adm_sub.Reset();
  REQUIRE(fin.has_value());
  CHECK(fin->outcome == session::RunOutcome::kAborted);
  CHECK(fin->prompt_dropped);
  const auto dropped_kept = ch->HasTurnOnActiveBranch(fin->turn_id);
  REQUIRE(dropped_kept.has_value());
  CHECK_FALSE(*dropped_kept);

  // Normal prompt commits with authoritative turn_id, then ResumeRun assigns a
  // fresh turn_id without appending an empty UserPromptRecord.
  fin.reset();
  REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "hello",
                                           .reject_if_busy = true})
              .has_value());
  REQUIRE(fin.has_value());
  CHECK(fin->outcome == session::RunOutcome::kCompleted);
  CHECK_FALSE(fin->prompt_dropped);
  const std::string t1 = fin->turn_id;
  REQUIRE_FALSE(t1.empty());
  const auto kept1 = ch->HasTurnOnActiveBranch(t1);
  REQUIRE(kept1.has_value());
  CHECK(*kept1);

  // Normal completed prompt leaves no unfinished work: ResumeRun rejects it
  // (L2 Q153, L6 Q114).
  fin.reset();
  const auto post_answer = ch->Submit(session::ResumeRun{});
  CHECK_FALSE(post_answer.has_value());
  if (!post_answer) {
    CHECK(post_answer.error().code == ErrorCode::kInvalidArgument);
  }
  CHECK_FALSE(fin.has_value());
  CHECK(GenesisIds(ch->Snapshot()).size() == 1U);
  rf_sub.Reset();
}

TEST_CASE(
    "SessionChannel: ExecutionPolicy separation from Project Trust and batch "
    "CLI defaults") {
  SUBCASE("FullAccess ExecutionPolicy never grants Project Trust") {
    TempDir dir;
    const std::string ws = dir.Path() + "/ws";
    const std::string agent = dir.Path() + "/agent";
    std::error_code ec;
    std::filesystem::create_directories(ws + "/.pike", ec);
    std::filesystem::create_directories(agent, ec);
    REQUIRE(TryWriteFile(ws + "/.pike/SYSTEM.md", "UNTRUSTED_PROJECT_PROMPT"));
    MockProviderEnvironment env{ws, agent};
    // Configure default_project_trust = never so undecided workspace is
    // untrusted.
    REQUIRE(TryWriteFile(agent + "/config.json",
                         R"({"default_project_trust":"never"})"));

    auto ch = OpenCh({
        .spec = {.session_mode = SessionOpenSpec::Mode::kInMemory,
                 .session_id = "sess-trust-sep",
                 .no_mcp = true,
                 .execution_policy = tools::ExecutionPolicy::FullAccess()},
    });
    CHECK(ch->Snapshot().execution_policy ==
          tools::ExecutionPolicy::FullAccess());
    CHECK_FALSE(ch->Snapshot().resources.project_trusted);
    CHECK(ch->Snapshot().resources.has_trust_requiring_resources);

    REQUIRE(ch->Submit(session::SubmitPrompt{.prompt = "hello"}).has_value());
    const auto reqs = ch->Models().Inference().RecordedRequests();
    REQUIRE(reqs.size() == 1U);
    CheckLacks(reqs[0].system, "UNTRUSTED_PROJECT_PROMPT");
  }

  SUBCASE(
      "batch CLI (-p, --mode json) defaults to FullAccess and fails closed on "
      "ask") {
    const std::array<std::string_view, 3> print_argv{"pike", "-p", "hello"};
    auto print_plan = cli::ParsePikeCli(print_argv);
    REQUIRE(print_plan.has_value());
    CHECK(print_plan->runtime.spec.execution_policy ==
          tools::ExecutionPolicy::FullAccess());
    CHECK_FALSE(print_plan->runtime.spec.allow_interactions);

    const std::array<std::string_view, 4> json_argv{"pike", "--mode", "json",
                                                    "hello"};
    auto json_plan = cli::ParsePikeCli(json_argv);
    REQUIRE(json_plan.has_value());
    CHECK(json_plan->runtime.spec.execution_policy ==
          tools::ExecutionPolicy::FullAccess());
    CHECK_FALSE(json_plan->runtime.spec.allow_interactions);

    // Explicitly configuring an `ask` policy on RunPrintMode fails closed
    // without hanging even when the model requests a `write` tool call.
    TempDir dir;
    const std::string ws = dir.Path() + "/ws";
    const std::string agent = dir.Path() + "/agent";
    const std::string sse_dir = dir.Path() + "/sse";
    std::error_code ec;
    std::filesystem::create_directories(ws, ec);
    std::filesystem::create_directories(agent, ec);
    std::filesystem::create_directories(sse_dir, ec);
    REQUIRE(TryWriteFile(
        sse_dir + "/turn-0.sse",
        "event: message_start\n"
        "data: "
        "{\"type\":\"message_start\",\"message\":{\"id\":\"m1\",\"type\":"
        "\"message\",\"role\":\"assistant\",\"model\":\"mock-model\",\"usage\":"
        "{\"input_tokens\":10,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\n"
        "data: "
        "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{"
        "\"type\":\"tool_use\",\"id\":\"w1\",\"name\":\"write\",\"input\":{}}}"
        "\n\n"
        "event: content_block_delta\n"
        "data: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"blocked."
        "txt\\\",\\\"content\\\":\\\"nope\\\"}\"}}\n\n"
        "event: content_block_stop\n"
        "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: message_delta\n"
        "data: "
        "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},"
        "\"usage\":{\"output_tokens\":5}}\n\n"
        "event: message_stop\n"
        "data: {\"type\":\"message_stop\"}\n\n"));
    REQUIRE(TryWriteFile(
        sse_dir + "/turn-1.sse",
        "event: message_start\n"
        "data: "
        "{\"type\":\"message_start\",\"message\":{\"id\":\"m2\",\"type\":"
        "\"message\",\"role\":\"assistant\",\"model\":\"mock-model\",\"usage\":"
        "{\"input_tokens\":10,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\n"
        "data: "
        "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{"
        "\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: content_block_delta\n"
        "data: "
        "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
        "\"text_delta\",\"text\":\"write was denied\"}}\n\n"
        "event: content_block_stop\n"
        "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: message_delta\n"
        "data: "
        "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
        "\"usage\":{\"output_tokens\":5}}\n\n"
        "event: message_stop\n"
        "data: {\"type\":\"message_stop\"}\n\n"));

    MockProviderEnvironment env{
        ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};

    cli::PrintOptions popts{};
    popts.output_mode = cli::PrintOutputMode::kText;
    popts.prompts = {"try write"};
    popts.runtime.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
    popts.runtime.spec.session_id = "print-ask-fail-closed";
    popts.runtime.spec.cwd = ws;
    popts.runtime.spec.no_mcp = true;
    popts.runtime.spec.execution_policy =
        tools::ExecutionPolicy::ApprovalRequired();
    // Even if a caller leaves allow_interactions = true, RunPrintMode forces
    // fail-closed non-interactive behavior.
    popts.runtime.spec.allow_interactions = true;

    CHECK(cli::RunPrintMode(popts) == 0);
    CHECK_FALSE(std::filesystem::exists(ws + "/blocked.txt", ec));
  }

  SUBCASE(
      "ExecutionPolicy JSON codec rejects unknown preset with "
      "kInvalidArgument") {
    const auto res = json::FromJsonString<tools::ExecutionPolicy>(
        R"({"preset":"not_a_real_preset"})");
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == ErrorCode::kInvalidArgument);
  }
}

TEST_CASE(
    "Session Channel keeps launch authority across Execution Policy updates") {
  TempDir ws;
  TempDir agent;
  MockProviderEnvironment env{ws.Path(), agent.Path()};
  const auto launch = json::FromJsonString<tools::ExecutionPolicy>(
      R"({"preset":"full_access","tool_rules":{"write":"deny","mcp__srv__write":"deny"},"mcp_server_rules":{"srv":{"mutating":"deny"}}})");
  REQUIRE(launch.has_value());
  auto spec = InMemSpec();
  spec.execution_policy = *launch;
  spec.no_mcp = true;
  auto channel = OpenCh({.spec = spec});

  // Each operation specifies the expected result independently of the codec.
  struct Update {
    std::string_view policy;
    bool accepted;
  };
  const std::vector<Update> updates{
      {R"({"preset":"full_access","edit_workspace":"deny","edit_outside_workspace":"deny","mcp_read_only":"deny","mcp_mutating":"deny"})",
       true},
      {R"({"preset":"full_access","tool_rules":{"write":"deny","mcp__srv__write":"deny"},"mcp_server_rules":{"srv":{"mutating":"deny"}}})",
       true},
      {R"({"preset":"full_access"})", false},
      {R"({"preset":"full_access","edit_outside_workspace":"deny","mcp_read_only":"deny","mcp_mutating":"deny"})",
       false},
      {R"({"preset":"full_access","tool_rules":{"write":"deny","mcp__srv__write":"deny"},"mcp_server_rules":{"srv":{"mutating":"deny","tool_rules":{"write":"allow"}}}})",
       false},
      {R"({"bash":"deny"})", false},
  };
  const property::Property<Update> transitions{
      .generate =
          [&](property::Rng& rng) {
            return updates[rng.Below(
                static_cast<std::uint32_t>(updates.size()))];
          },
      .run = [&](const std::vector<Update>& sequence)
          -> std::optional<std::string> {
        auto expected = *launch;
        if (!channel->Submit(session::SetExecutionPolicy{.policy = expected})) {
          return "cannot restore launch policy";
        }
        for (const auto& update : sequence) {
          auto candidate =
              json::FromJsonString<tools::ExecutionPolicy>(update.policy);
          const bool accepted =
              candidate && channel->Submit(session::SetExecutionPolicy{
                               .policy = *candidate});
          if (accepted != update.accepted) return "wrong policy response";
          if (update.accepted) expected = std::move(*candidate);
          if (channel->Snapshot().execution_policy != expected) {
            return "wrong published policy";
          }
        }
        return std::nullopt;
      },
      .print = [](const Update& update) { return std::string{update.policy}; },
  };
  property::Check(transitions);
  property::CheckExhaustive(transitions, updates, {.depth = 3});
}

TEST_CASE("SessionSpec: JSON Wire Struct codecs and reuse drift seam") {
  SUBCASE("strongly-typed SessionSpec JSON round-trip and codec validation") {
    SessionSpec orig{};
    orig.session_mode = SessionOpenSpec::Mode::kSessionId;
    orig.session_id = "spec-roundtrip";
    orig.session_name = "Round Trip";
    orig.cwd = "/tmp/ws";
    orig.config_dir = "/tmp/cfg";
    orig.provider = "anthropic";
    orig.api_key = "sk-mem";
    orig.model = "anthropic/sonnet";
    orig.models = {"anthropic/*", "openai/*"};
    orig.thinking = ai::ThinkingLevel::kHigh;
    orig.cache_retention = ai::CacheRetention::kLong;
    orig.prompt_cache_scope = ai::PromptCacheScope::kSession;
    orig.codemode = tools::CodemodePolicy::kOnly;
    orig.tools = {"read", "bash"};
    orig.exclude_tools = {"write"};
    orig.no_builtin_tools = true;
    orig.no_mcp = true;
    orig.offline = true;
    orig.allow_interactions = false;
    orig.project_trust_override = true;
    orig.system_prompt = "custom sys";
    orig.append_system_prompt = {"a1", "a2"};
    orig.disabled_skills = {"muted"};
    orig.mcp_mode = session::SessionMcpMode::kExplicitOnly;
    orig.host_instructions = "HOST_L1";
    orig.host_system_suffix = "HOST_L2";
    orig.history_projection = frontend::HistoryProjection::kMetadataOnly;
    orig.shell_env = tools::ShellEnv{
        .env_overrides = {{"A", "1"}, {"B", "2"}},
        .path_prepend = {"/opt/bin"},
    };
    tools::ExecutionPolicy ep = tools::ExecutionPolicy::ApprovalRequired();
    ep.bash = tools::PolicyDisposition::kDeny;
    ep.extra_roots = {"/tmp/extra"};
    ep.tool_rules.emplace(
        "mcp__srv__ping",
        tools::ToolPolicyRule{tools::PolicyDisposition::kDeny});
    orig.execution_policy = ep;

    tools::McpServerDefinition http_srv{};
    http_srv.transport = tools::McpTransport::kHttp;
    http_srv.http.name = "t3-code";
    http_srv.http.url = "http://127.0.0.1:9000/mcp";
    http_srv.http.headers = {{"Authorization", "Bearer tok"}};
    http_srv.http.initialize_timeout = 5000ms;
    http_srv.http.request_timeout = 15000ms;
    http_srv.exposure = tools::ToolExposure::kDirect;
    http_srv.tool_exposure = {{"delegate_task", tools::ToolExposure::kDirect}};
    http_srv.description = "orchestrator";
    http_srv.scope = tools::McpConfigScope::kExplicit;
    orig.explicit_mcp_servers.push_back(http_srv);

    const std::string encoded = json::ToJsonString(orig);
    const auto decoded = json::FromJsonString<SessionSpec>(encoded);
    REQUIRE(decoded.has_value());
    CHECK(*decoded == orig);

    // Declarative Wire Struct schema generation works across all nested codecs.
    const std::string schema = json::BuildJsonSchema<SessionSpec>();
    CheckContainsAll(schema, {"\"session_mode\"", "\"execution_policy\"",
                              "\"explicit_mcp_servers\"", "\"shell_env\"",
                              "\"history_projection\""});

    // L3b Q3 allows restrictions on a preset and requires a complete custom
    // policy for a more permissive category.
    const auto ep_obj = json::FromJsonString<tools::ExecutionPolicy>(
        R"({"preset":"approval_required","edit_workspace":"deny","tool_rules":{"read":{"disposition":"deny"}}})");
    REQUIRE(ep_obj.has_value());
    CHECK(ep_obj->preset == "approval_required");
    CHECK(ep_obj->edit_workspace == tools::PolicyDisposition::kDeny);
    CHECK(ep_obj->bash == tools::PolicyDisposition::kAsk);
    REQUIRE(ep_obj->tool_rules.contains("read"));
    CHECK(ep_obj->tool_rules.at("read").disposition ==
          tools::PolicyDisposition::kDeny);

    // Non-nullable container fields on ExecutionPolicy reject null fail-closed.
    CheckErr(
        json::FromJsonString<tools::ExecutionPolicy>(R"({"extra_roots":null})"),
        ErrorCode::kInvalidArgument);
    CheckErr(json::FromJsonString<tools::ExecutionPolicy>(
                 R"({"mcp_server_rules":null})"),
             ErrorCode::kInvalidArgument);
    CheckErr(
        json::FromJsonString<tools::ExecutionPolicy>(R"({"tool_rules":null})"),
        ErrorCode::kInvalidArgument);

    // Invalid enum / missing required MCP transport fields fail closed.
    CheckErr(json::FromJsonString<SessionSpec>(R"({"session_mode":"bogus"})"),
             ErrorCode::kInvalidArgument);
    CheckErr(json::FromJsonString<SessionSpec>(R"({"codemode":"invalid"})"),
             ErrorCode::kInvalidArgument);
    CheckErr(json::FromJsonString<tools::McpServerDefinition>(
                 R"({"name":"s","transport":"stdio"})"),
             ErrorCode::kInvalidArgument);
    CheckErr(json::FromJsonString<tools::McpServerDefinition>(
                 R"({"name":"s","transport":"http"})"),
             ErrorCode::kInvalidArgument);
  }

  SUBCASE(
      "CheckSessionReuseCompatibility enforces immutable vs hot-swappable") {
    TempDir dir;
    const std::string ws = dir.Path() + "/ws";
    const std::string alt_ws = dir.Path() + "/alt";
    CreateDirectories(ws);
    CreateDirectories(alt_ws);

    tools::McpServerDefinition srv_a{};
    srv_a.transport = tools::McpTransport::kHttp;
    srv_a.http.name = "ephem";
    srv_a.http.url = "http://127.0.0.1:8080/mcp";
    srv_a.http.headers = {{"X-B", "2"}, {"X-A", "1"}};
    srv_a.scope = tools::McpConfigScope::kExplicit;

    SessionSpec created{};
    created.session_mode = SessionOpenSpec::Mode::kNew;
    created.cwd = ws;
    created.provider = "mock";
    created.model = "mock/m1";
    created.offline = true;
    created.allow_interactions = true;
    created.mcp_mode = session::SessionMcpMode::kExplicitOnly;
    created.explicit_mcp_servers = {srv_a};
    created.shell_env = tools::ShellEnv{
        .env_overrides = {{"K2", "v2"}, {"K1", "v1"}},
        .path_prepend = {"/bin/a"},
    };

    const std::string locator = ws + "/sid-1.jsonl";
    const frontend::SessionReuseTarget target{
        .key = "k-reuse",
        .session_id = "sid-1",
        .session_locator = locator,
        .cwd = ws,
        .session_dir = ws,
        .persisted = true,
    };

    // Hot-swappable fields + reordered env/headers pass cleanly.
    SessionSpec hot = created;
    hot.model = "mock/m2";
    hot.provider = "anthropic";
    hot.thinking = ai::ThinkingLevel::kHigh;
    hot.cache_retention = ai::CacheRetention::kLong;
    hot.prompt_cache_scope = ai::PromptCacheScope::kPrefix;
    hot.execution_policy = tools::ExecutionPolicy::ApprovalRequired();
    hot.session_name = "Renamed";
    hot.history_projection = frontend::HistoryProjection::kMetadataOnly;
    hot.shell_env.env_overrides = {{"K1", "v1"}, {"K2", "v2"}};
    hot.explicit_mcp_servers[0].http.headers = {{"X-A", "1"}, {"X-B", "2"}};
    CHECK(frontend::CheckSessionReuseCompatibility(created, hot, target)
              .has_value());

    // Immutable fields must fail fast with kInvalidArgument.
    auto check_reject = [&](std::string_view label, auto mutate) {
      CAPTURE(label);
      SessionSpec req = created;
      mutate(req);
      CheckErr(frontend::CheckSessionReuseCompatibility(created, req, target),
               ErrorCode::kInvalidArgument);
    };

    check_reject("cwd", [&](SessionSpec& s) { s.cwd = alt_ws; });
    check_reject("config_dir", [&](SessionSpec& s) { s.config_dir = alt_ws; });
    check_reject("fork", [&](SessionSpec& s) {
      s.session_mode = SessionOpenSpec::Mode::kFork;
    });
    check_reject("in_memory on persisted", [&](SessionSpec& s) {
      s.session_mode = SessionOpenSpec::Mode::kInMemory;
    });
    check_reject("provider without model", [&](SessionSpec& s) {
      s.provider = "openai";
      s.model.clear();
    });
    check_reject("api_key", [&](SessionSpec& s) { s.api_key = "sk-other"; });
    check_reject("models", [&](SessionSpec& s) { s.models = {"openai/*"}; });
    check_reject("offline", [&](SessionSpec& s) { s.offline = false; });
    check_reject("allow_interactions",
                 [&](SessionSpec& s) { s.allow_interactions = false; });
    check_reject("shell_env env_overrides", [&](SessionSpec& s) {
      s.shell_env.env_overrides = {{"K1", "changed"}, {"K2", "v2"}};
    });
    check_reject("shell_env path_prepend", [&](SessionSpec& s) {
      s.shell_env.path_prepend = {"/bin/other"};
    });
    check_reject("explicit_mcp_servers", [&](SessionSpec& s) {
      s.explicit_mcp_servers[0].http.url = "http://127.0.0.1:9999/mcp";
    });
    check_reject("disabled_skills",
                 [&](SessionSpec& s) { s.disabled_skills = {"foo"}; });
    check_reject("host_instructions",
                 [&](SessionSpec& s) { s.host_instructions = "new"; });
  }
}
