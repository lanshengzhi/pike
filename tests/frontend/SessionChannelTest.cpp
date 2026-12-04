#include "LoopbackHttpServer.hpp"
#include "MockProviderEnvironment.hpp"
#include "TestDsl.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::frontend::SessionChannel;
using pike::session::SessionOpenSpec;
using pike::test::ContainsName;
using pike::test::CreateDirectories;
using pike::test::ExtractHeaderValue;
using pike::test::FindRecord;
using pike::test::IsolatedProviderEnv;
using pike::test::LastAssistantText;
using pike::test::MakeFakeProjectMcpJson;
using pike::test::MockProviderEnvironment;
using pike::test::PumpChannelTask;
using pike::test::PumpUntil;
using pike::test::ScopedEnv;
using pike::test::SubmitChannelAndWaitPatch;
using pike::test::TempDir;
using pike::test::TryWriteFile;
using pike::test::TryWriteFileWithParents;
using pike::test::sse::JsonResponse;

std::size_t TotalMcpTools(const pike::session::ReadModelBase& snap) noexcept {
  std::size_t total = 0;
  for (const auto& srv : snap.mcp_servers) total += srv.tool_count;
  return total;
}

std::vector<std::string> GenesisRecordIds(
    const pike::session::ReadModelBase& snap) {
  std::vector<std::string> ids;
  for (const auto& rec : snap.records) {
    if (std::holds_alternative<pike::session::SessionGenesisRecord>(
            rec.record)) {
      ids.push_back(rec.id);
    }
  }
  return ids;
}

std::string MakeGatedMcpJson(std::string_view server_name,
                             std::string_view gate_path) {
  return std::string{R"({"mcp_servers":{")"} + std::string{server_name} +
         R"(":{"command":)" +
         pike::json::QuoteString(pike::test::FakeMcpServerBin()) +
         R"(,"args":["gate-init",)" + pike::json::QuoteString(gate_path) +
         R"(],"exposure":"deferred"}}})";
}

// Runs a LoopbackHttpServer on a dedicated EventLoop thread so tests can
// exercise SessionChannel::Open({.prepare_exec_catalog = true}) end-to-end.
class ThreadedLoopbackServer {
 public:
  explicit ThreadedLoopbackServer(
      pike::testing::LoopbackHttpServer::RequestHandler handler)
      : wake_fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    REQUIRE(wake_fd_.Valid());
    thread_ = std::thread([this, h = std::move(handler)]() mutable {
      pike::EventLoop loop;
      pike::testing::LoopbackHttpServer server{loop, std::move(h)};
      const pike::OpId stop_op = loop.CreateOp();
      (void)loop.RegisterFd(wake_fd_.Get(), EPOLLIN,
                            [this, &loop, stop_op](std::uint32_t) {
                              std::uint64_t val = 0;
                              [[maybe_unused]] const ssize_t n =
                                  ::read(wake_fd_.Get(), &val, sizeof(val));
                              loop.Complete(stop_op);
                            });
      {
        std::lock_guard<std::mutex> lk(mu_);
        ok_ = server.ok();
        base_url_ = server.BaseUrl();
        ready_ = true;
      }
      cv_.notify_one();
      if (server.ok()) {
        (void)loop.RunUntil(stop_op,
                            pike::EventLoop::Now() + std::chrono::seconds{30});
      }
      (void)loop.RemoveFd(wake_fd_.Get());
    });
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [this] { return ready_; });
  }

  ~ThreadedLoopbackServer() {
    if (wake_fd_.Valid()) {
      const std::uint64_t one = 1;
      [[maybe_unused]] const ssize_t n =
          ::write(wake_fd_.Get(), &one, sizeof(one));
    }
    if (thread_.joinable()) thread_.join();
  }

  [[nodiscard]] bool ok() const { return ok_; }
  [[nodiscard]] const std::string& BaseUrl() const { return base_url_; }

 private:
  pike::UniqueFd wake_fd_{};
  std::mutex mu_{};
  std::condition_variable cv_{};
  bool ready_{false};
  bool ok_{false};
  std::string base_url_{};
  std::thread thread_{};
};

}  // namespace

TEST_CASE(
    "SessionChannel opens sessions, streams updates, and changes models") {
  SUBCASE("open, observe, or refresh an MCP-enabled session") {
    TempDir dir;
    const std::string mcp = dir.Path() + "/mcp.json";
    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("demo", "normal")));
    MockProviderEnvironment env{
        dir.Path(), dir.Path() + "/agent", {.mcp_config = mcp}};

    SUBCASE("rejects invalid retry counts at startup") {
      for (const char* bad : {"-1", "abc"}) {
        CAPTURE(bad);
        ScopedEnv r{"PIKE_RECOVERY_MAX_RETRIES", std::string{bad}};
        auto res =
            SessionChannel::Open({.session = SessionOpenSpec::InMemory()});
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
      }
    }

    SUBCASE(
        "an open channel exposes its mock provider and connected MCP tools") {
      ScopedEnv r{"PIKE_RECOVERY_MAX_RETRIES", std::string{"7"}};
      auto ch =
          SessionChannel::Open({.session = SessionOpenSpec::New(
                                    "rt-test", dir.Path() + "/sessions")});
      REQUIRE(ch.has_value());
      CHECK((*ch)->Models().Inference().IsMock());
      CHECK(TotalMcpTools((*ch)->Snapshot()) == 2);

      SUBCASE(
          "subscribers receive the live conversation until they unsubscribe") {
        int bases_seen = 0, patches_seen = 0;
        auto sub =
            (*ch)->Subscribe([&](const pike::session::ReadModelEvent& ev) {
              if (std::holds_alternative<pike::session::ReadModelBase>(ev)) {
                ++bases_seen;
              } else {
                ++patches_seen;
              }
            });
        CHECK(bases_seen == 1);

        REQUIRE((*ch)
                    ->Submit(pike::session::SubmitPrompt{.prompt = "hello"})
                    .has_value());
        CHECK(patches_seen > 0);
        const int before_reset = patches_seen;
        sub.Reset();

        const auto& snap = (*ch)->Snapshot();
        CHECK(snap.session_name == "rt-test");
        CHECK(LastAssistantText(snap) == "Hello, world 🎉");
        REQUIRE((*ch)->SwitchModel("mock").has_value());
        CHECK((*ch)->Snapshot().model == "mock");
        CHECK(patches_seen == before_reset);
      }

      SUBCASE("exposes Models() and refreshes catalog count cleanly") {
        const SessionChannel& const_ch = **ch;
        CHECK((*ch)->Models().Inference().IsMock());
        CHECK(const_ch.Models().Inference().IsMock());
        CHECK(const_ch.Models().Catalog().AvailableModels().empty());
        REQUIRE(PumpChannelTask(**ch, (*ch)->Models().Catalog().Refresh())
                    .has_value());
        CHECK((*ch)->Models().Catalog().AvailableModels().empty());
      }
    }
  }

  SUBCASE(
      "CycleModel and CycleThinkingLevel align with scoped models and "
      "catalogless mock") {
    TempDir dir;
    const std::string catalog = R"([
      {"id":"claude-sonnet-4-5","name":"Sonnet","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high"],"input_modalities":["text","image"]},
      {"id":"gpt-4o-mini","name":"4o-mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
    ])";
    MockProviderEnvironment env{
        dir.Path(), dir.Path() + "/agent", {.models = catalog}};

    SessionChannel::Options opts;
    opts.session = SessionOpenSpec::InMemory();
    opts.model_scope_patterns = {"anthropic/*:high", "openai/*"};
    auto ch = SessionChannel::Open(std::move(opts));
    REQUIRE(ch.has_value());
    CHECK((*ch)->Models().Catalog().AvailableModels().size() == 2);
    CHECK((*ch)->Snapshot().model == "claude-sonnet-4-5");
    CHECK((*ch)->Snapshot().thinking_level == "high");
    CHECK(**(*ch)->CycleThinkingLevel() == pike::ai::ThinkingLevel::kOff);
    CHECK(**(*ch)->CycleThinkingLevel() == pike::ai::ThinkingLevel::kLow);

    auto m1 = (*ch)->CycleModel(false);
    REQUIRE(m1.has_value());
    REQUIRE(m1->has_value());
    CHECK((*m1)->model.id == "gpt-4o-mini");
    CHECK((*m1)->thinking_level == pike::ai::ThinkingLevel::kOff);
    CHECK((*m1)->is_scoped);
    CHECK_FALSE((*ch)->CycleThinkingLevel()->has_value());

    auto m2 = (*ch)->CycleModel(true);
    CHECK((*m2)->model.id == "claude-sonnet-4-5");
    CHECK((*m2)->thinking_level == pike::ai::ThinkingLevel::kHigh);

    const auto avail = (*ch)->Models().Catalog().AvailableModels();
    (*ch)->Models().Catalog().SetScopedModels({
        {.model = {.id = "missing", .provider = "anthropic"},
         .thinking_level = pike::ai::ThinkingLevel::kHigh},
        {.model = avail[1], .thinking_level = std::nullopt},
    });
    CHECK((*(*ch)->CycleModel(false))->model.id == "gpt-4o-mini");
    CHECK_FALSE((*ch)->CycleModel(false)->has_value());

    REQUIRE(
        PumpChannelTask(**ch, (*ch)->Models().Catalog().Refresh()).has_value());
    CHECK((*ch)->Models().Catalog().AvailableModels().size() == 2U);

    ScopedEnv no_models{"PIKE_MOCK_MODELS", std::nullopt};
    SessionChannel::Options mopts;
    mopts.session = SessionOpenSpec::InMemory();
    mopts.thinking_level = pike::ai::ThinkingLevel::kHigh;
    auto mch = SessionChannel::Open(std::move(mopts));
    REQUIRE(mch.has_value());
    CHECK_FALSE((*mch)->CycleModel(false)->has_value());
    CHECK((*mch)->Snapshot().thinking_level == "high");
  }
}

TEST_CASE(
    "SessionChannel: Project Trust gating, /trust, /reload, ReadModel replay, "
    "and cwd isolation") {
  SUBCASE(
      "trust gating, --no-approve override, exact ReadModel replay, and "
      "incremental deltas") {
    TempDir dir;
    const std::string agent = dir.Path() + "/agent";
    const std::string ws = dir.Path() + "/ws";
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
    ScopedEnv env_home{"HOME", dir.Path() + "/home"};
    ScopedEnv env_sdir{"PIKE_SESSION_DIR", dir.Path() + "/sessions"};

    pike::config::ResourceLoaderOptions ropts;
    ropts.project_trust_override = false;
    auto ch = SessionChannel::Open(
        {.session = SessionOpenSpec::New(), .resources = ropts});
    REQUIRE(ch.has_value());
    const auto base = (*ch)->Snapshot();
    CHECK_FALSE(base.resources.project_trusted);
    CHECK(base.resources.has_trust_requiring_resources);
    CHECK(base.resources.context_files.size() == 1);
    CHECK(base.resources.skills.empty());
    CHECK(TotalMcpTools(base) == 0);

    REQUIRE(
        (*ch)->Submit(pike::session::SubmitPrompt{.prompt = "t1"}).has_value());
    const auto genesis_after_t1 = GenesisRecordIds((*ch)->Snapshot());
    REQUIRE(genesis_after_t1.size() == 1U);
    CHECK(FindRecord<pike::session::UserPromptRecord>(
              (*ch)->Snapshot(),
              [](const auto& p) { return p.text == "t1"; }) != nullptr);

    REQUIRE(
        (*ch)->Submit(pike::session::SubmitPrompt{.prompt = "t2"}).has_value());
    CHECK(GenesisRecordIds((*ch)->Snapshot()) == genesis_after_t1);
    CHECK(FindRecord<pike::session::UserPromptRecord>(
              (*ch)->Snapshot(),
              [](const auto& p) { return p.text == "t2"; }) != nullptr);

    const auto pre_trust = (*ch)->Snapshot();
    std::vector<pike::session::ReadModelPatch> patches;
    auto psub = (*ch)->Subscribe([&](const pike::session::ReadModelEvent& ev) {
      if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev)) {
        patches.push_back(*p);
      }
    });
    CHECK(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
              **ch,
              pike::session::SetProjectTrust{
                  .action = pike::session::ProjectTrustAction::kTrust})
              .has_value());
    const auto live = (*ch)->Snapshot();
    CHECK(live.resources.project_trusted);
    CHECK(live.resources.skills.size() == 1);
    CHECK(TotalMcpTools(live) == 2);
    auto replayed = pike::session::ApplyReadModelPatches(pre_trust, patches);
    REQUIRE(replayed.has_value());
    CHECK(*replayed == live);

    SUBCASE("trust enables project thinking settings for a fresh session") {
      auto ch_fresh =
          SessionChannel::Open({.session = SessionOpenSpec::InMemory(),
                                .resources = ropts,
                                .tools = {.no_mcp = true}});
      REQUIRE(ch_fresh.has_value());
      CHECK((*ch_fresh)->Snapshot().thinking_level == "off");
      REQUIRE((*ch_fresh)
                  ->Submit(pike::session::SetProjectTrust{
                      .action = pike::session::ProjectTrustAction::kTrust})
                  .has_value());
      CHECK((*ch_fresh)->Snapshot().thinking_level == "high");
    }

    SUBCASE("reload updates context and expands project templates and skills") {
      REQUIRE(TryWriteFile(ws + "/AGENTS.md", "workspace context v2"));
      CHECK(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
                **ch, pike::session::ReloadResources{})
                .has_value());
      REQUIRE((*ch)
                  ->Submit(pike::session::SubmitPrompt{
                      .prompt = R"(/greet "Pike World")"})
                  .has_value());
      const auto& snap = (*ch)->Snapshot();
      CHECK(FindRecord<pike::session::RuntimeContextDeltaRecord>(
                snap, [](const auto& d) {
                  return d.kind == "resources_reload" &&
                         d.content.find("workspace context v2") !=
                             std::string::npos;
                }) != nullptr);
      CHECK(
          FindRecord<pike::session::UserPromptRecord>(snap, [](const auto& p) {
            return p.text == "Hello Pike World from pike!";
          }) != nullptr);

      REQUIRE((*ch)
                  ->Submit(pike::session::SubmitPrompt{
                      .prompt = "/skill:proj-skill check"})
                  .has_value());
      CHECK(FindRecord<pike::session::UserPromptRecord>(
                (*ch)->Snapshot(), [](const auto& p) {
                  return p.text.find("<skill name=\"proj-skill\"") !=
                         std::string::npos;
                }) != nullptr);
    }
  }

  SUBCASE(
      "trust does not carry across directories when resources.cwd != "
      "session.cwd") {
    TempDir dir;
    const std::string agent = dir.Path() + "/agent";
    const std::string trusted = dir.Path() + "/trusted";
    const std::string untrusted = dir.Path() + "/untrusted";
    CreateDirectories(agent);
    CreateDirectories(trusted + "/.pike");
    REQUIRE(TryWriteFileWithParents(untrusted + "/.pike/mcp.json",
                                    MakeFakeProjectMcpJson("demo", "normal")));
    REQUIRE(pike::config::ProjectTrustStore{agent}
                .Set(trusted, pike::config::TrustDecision::kTrusted)
                .has_value());
    ScopedEnv e1{"PIKE_PROVIDER", "mock"};
    ScopedEnv e2{"PIKE_CONFIG_DIR", agent};
    ScopedEnv e3{"PIKE_DATA_DIR", dir.Path() + "/data"};
    ScopedEnv e4{"PIKE_STATE_DIR", dir.Path() + "/state"};
    SessionChannel::Options opts;
    opts.session = SessionOpenSpec::InMemory();
    opts.session.cwd = untrusted;
    opts.resources.cwd = trusted;
    opts.resources.config_dir = agent;
    opts.offline = true;
    auto ch = SessionChannel::Open(std::move(opts));
    REQUIRE(ch.has_value());
    CHECK_FALSE((*ch)->Snapshot().resources.project_trusted);
    CHECK(TotalMcpTools((*ch)->Snapshot()) == 0);
  }
}

TEST_CASE(
    "SessionChannel: MCP sync/async startup, /mcp commands, early close, and "
    "/reload cancel") {
  TempDir dir;
  const std::string mcp = dir.Path() + "/mcp.json";
  MockProviderEnvironment env{
      dir.Path(), dir.Path() + "/agent", {.mcp_config = mcp}};

  SUBCASE("--no-mcp, --tools, and /mcp status/exposure/disable") {
    REQUIRE(TryWriteFile(mcp,
                         MakeFakeProjectMcpJson("demo", "normal", "deferred")));
    SessionChannel::Options no_mcp;
    no_mcp.session = SessionOpenSpec::InMemory();
    no_mcp.tools.no_mcp = true;
    no_mcp.tools.tools = {"read,grep"};
    auto ch0 = SessionChannel::Open(std::move(no_mcp));
    REQUIRE(ch0.has_value());
    CHECK(TotalMcpTools((*ch0)->Snapshot()) == 0);
    CHECK((*ch0)->ActiveToolNames() ==
          std::vector<std::string>{"read", "grep"});

    auto ch = SessionChannel::Open({.session = SessionOpenSpec::InMemory()});
    REQUIRE(ch.has_value());
    CHECK(TotalMcpTools((*ch)->Snapshot()) == 2);
    CHECK(ContainsName((*ch)->ActiveToolNames(), "tool_search"));

    REQUIRE((*ch)
                ->Submit(pike::session::ManageMcp{
                    .action = pike::session::McpAction::kSetExposure,
                    .server = "demo",
                    .exposure = "direct"})
                .has_value());
    CHECK((*ch)->Snapshot().mcp_servers[0].exposure ==
          pike::tools::ToolExposure::kDirect);
    REQUIRE(
        (*ch)
            ->Submit(pike::session::ManageMcp{
                .action = pike::session::McpAction::kDisable, .server = "demo"})
            .has_value());
    CHECK(TotalMcpTools((*ch)->Snapshot()) == 0);
    CHECK((*ch)->Snapshot().mcp_servers[0].state ==
          pike::tools::McpServerState::kDisabled);
  }

  SUBCASE(
      "MCP tools appear after startup and an early disable leaves startup "
      "intact") {
    const std::string gate = dir.Path() + "/mcp.gate";
    REQUIRE(TryWriteFile(mcp, MakeGatedMcpJson("demo", gate)));
    auto ch = SessionChannel::Open(
        {.session = SessionOpenSpec::InMemory(), .async_mcp_startup = true});
    REQUIRE(ch.has_value());
    CHECK((*ch)->Snapshot().mcp_servers.empty());
    CHECK(TotalMcpTools((*ch)->Snapshot()) == 0);

    REQUIRE(
        SubmitChannelAndWaitPatch<pike::session::McpStateUpdated>(
            **ch,
            pike::session::ManageMcp{
                .action = pike::session::McpAction::kDisable, .server = "demo"})
            .has_value());
    CHECK((*ch)->Snapshot().mcp_servers.empty());
    CHECK(TotalMcpTools((*ch)->Snapshot()) == 0);

    REQUIRE(TryWriteFile(gate, "go\n"));
    REQUIRE(PumpUntil((*ch)->Loop(), [&] {
      const auto& srvs = (*ch)->Snapshot().mcp_servers;
      return srvs.size() == 1 && srvs.front().name == "demo" &&
             srvs.front().state == pike::tools::McpServerState::kConnected;
    }));
    REQUIRE((*ch)->Snapshot().mcp_servers.size() == 1);
    CHECK((*ch)->Snapshot().mcp_servers.front().state ==
          pike::tools::McpServerState::kConnected);
    CHECK(TotalMcpTools((*ch)->Snapshot()) == 2);
  }

  SUBCASE("reloading replaces an MCP server that is still starting") {
    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("hang", "slow-init")));
    auto ch2 = SessionChannel::Open(
        {.session = SessionOpenSpec::InMemory(), .async_mcp_startup = true});
    REQUIRE(ch2.has_value());
    CHECK((*ch2)->Snapshot().mcp_servers.empty());
    CHECK(TotalMcpTools((*ch2)->Snapshot()) == 0);
    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("fast", "normal")));
    CHECK(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
              **ch2, pike::session::ReloadResources{})
              .has_value());
    REQUIRE((*ch2)->Snapshot().mcp_servers.size() == 1);
    CHECK((*ch2)->Snapshot().mcp_servers.front().name == "fast");
    CHECK((*ch2)->Snapshot().mcp_servers.front().state ==
          pike::tools::McpServerState::kConnected);
    CHECK(TotalMcpTools((*ch2)->Snapshot()) == 2);
  }

  SUBCASE("closing during MCP startup exits cleanly") {
    REQUIRE(TryWriteFile(mcp, MakeFakeProjectMcpJson("hang", "slow-init")));
    auto ch3 = SessionChannel::Open(
        {.session = SessionOpenSpec::InMemory(), .async_mcp_startup = true});
    REQUIRE(ch3.has_value());
    REQUIRE((*ch3)->Submit(pike::session::CloseSession{}).has_value());
    ch3->reset();
  }
}

TEST_CASE(
    "SessionChannel: discovered catalog, 0644 fail-closed, "
    "prepare_exec_catalog, ETag 304, and Providers().Reload()") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string data = dir.Path() + "/data";
  const std::string state = dir.Path() + "/state";
  CreateDirectories(agent);
  CreateDirectories(data);
  CreateDirectories(state);

  IsolatedProviderEnv iso_env;
  ScopedEnv e_mod{"PIKE_MODEL", std::nullopt};
  ScopedEnv e_ws{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv e_cfg{"PIKE_CONFIG_DIR", agent};
  ScopedEnv e_data{"PIKE_DATA_DIR", data};
  ScopedEnv e_state{"PIKE_STATE_DIR", state};
  ScopedEnv e_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  SUBCASE(
      "zero providers vs prepare_exec_catalog, declared/cached provenance, and "
      "0644 fail-closed") {
    SUBCASE(
        "interactive channels can open without a ready provider while headless "
        "runs require one") {
      auto tui = SessionChannel::Open(
          {.session = SessionOpenSpec::InMemory(), .tools = {.no_mcp = true}});
      REQUIRE(tui.has_value());
      CHECK((*tui)->Models().Catalog().AvailableModels().empty());
      CHECK((*tui)->Models().Catalog().ProviderStatuses().size() == 4);

      auto exec_fail =
          SessionChannel::Open({.session = SessionOpenSpec::InMemory(),
                                .tools = {.no_mcp = true},
                                .prepare_exec_catalog = true});
      REQUIRE_FALSE(exec_fail.has_value());
      CHECK(exec_fail.error().code == pike::ErrorCode::kAuthError);
    }

    SUBCASE(
        "applies declared and cached provenance and fails closed on loose "
        "credential permissions") {
      REQUIRE(TryWriteFile(agent + "/config.json", R"({
        "providers":{
          "anthropic":{"protocol":"anthropic_messages","models":[{"id":"custom-sonnet","context_window":250000,"reasoning_levels":[],"pricing":{"input_per_million":2.0,"output_per_million":10.0}}]},
          "local_vllm":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:8000/v1"}
        }})"));
      const pike::config::ProviderCredentialStore cred{data};
      REQUIRE(cred.Set("anthropic", "sk-ant-123").has_value());
      REQUIRE(TryWriteFile(pike::config::ModelCatalogCachePath(state), R"({
        "version":1,"providers":{"local_vllm":{"endpoint_url":"http://127.0.0.1:8000/v1/models","fetched_at_unix_sec":4102444800,"models":[{"id":"qwen","context_window":65536}]}}})"));

      SessionChannel::Options opts;
      opts.session = SessionOpenSpec::InMemory();
      opts.tools.no_mcp = true;
      opts.offline = true;
      opts.model_scope_patterns = {"anthropic/*"};
      auto ch = SessionChannel::Open(std::move(opts));
      REQUIRE(ch.has_value());
      const auto catalog = (*ch)->Models().Catalog();
      CHECK(catalog.AvailableModels().size() == 2);
      CHECK((*ch)->Snapshot().model == "anthropic/custom-sonnet");
      const auto active_info = catalog.ResolveModel((*ch)->Snapshot().model);
      REQUIRE(active_info.has_value());
      CHECK(active_info->provenance == pike::ai::MetadataProvenance::kDeclared);
      CHECK(active_info->reasoning_levels.empty());
      CHECK(
          catalog.AvailableThinkingLevels((*ch)->Snapshot().model) ==
          std::vector<pike::ai::ThinkingLevel>{pike::ai::ThinkingLevel::kOff});
      REQUIRE((*ch)->SwitchModel("local_vllm/qwen").has_value());
      const auto switched_info = catalog.ResolveModel((*ch)->Snapshot().model);
      REQUIRE(switched_info.has_value());
      CHECK(switched_info->provenance == pike::ai::MetadataProvenance::kCached);
      CHECK_FALSE((*ch)->SwitchModel("missing/x").has_value());

      REQUIRE(::chmod(cred.path().c_str(), 0644) == 0);
      auto bad = SessionChannel::Open(
          {.session = SessionOpenSpec::InMemory(), .tools = {.no_mcp = true}});
      REQUIRE_FALSE(bad.has_value());
      CHECK(bad.error().code == pike::ErrorCode::kPermissionDenied);
      CHECK(bad.error().message.find("chmod 600") != std::string::npos);
      REQUIRE(::chmod(cred.path().c_str(), 0600) == 0);
    }
  }

  SUBCASE("headless startup discovers and refreshes the provider catalog") {
    std::mutex srv_mu;
    int reqs = 0;
    std::string last_inm;
    bool ret_304 = false;
    bool delay = false;

    ThreadedLoopbackServer server{
        [&](std::string_view req) -> pike::testing::HttpResponseScript {
          std::lock_guard<std::mutex> lk(srv_mu);
          ++reqs;
          last_inm = ExtractHeaderValue(req, "if-none-match");
          if (delay) {
            auto s = JsonResponse(R"({"data":[{"id":"slow"}]})");
            s.chunk_delays_ms = {600};
            return s;
          }
          if (ret_304) {
            return {.status = 304,
                    .status_text = "Not Modified",
                    .headers = {{"ETag", "\"e1\""}}};
          }
          return JsonResponse(
              R"({"data":[{"id":"live-coder","context_window":131072}]})", 200,
              {{"ETag", "\"e1\""}});
        }};
    REQUIRE(server.ok());

    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
            server.BaseUrl() + R"(/v1"}}})"));

    auto make_exec_opts = [](std::chrono::milliseconds probe_timeout) {
      SessionChannel::Options opts;
      opts.session = SessionOpenSpec::InMemory();
      opts.tools.no_mcp = true;
      opts.prepare_exec_catalog = true;
      opts.exec_cold_probe_timeout = probe_timeout;
      opts.catalog_cache_ttl = std::chrono::seconds{600};
      return opts;
    };

    SUBCASE(
        "opening a channel discovers the model once and reuses the warm "
        "catalog") {
      auto cold =
          SessionChannel::Open(make_exec_opts(std::chrono::milliseconds{1500}));
      REQUIRE(cold.has_value());
      {
        std::lock_guard<std::mutex> lk(srv_mu);
        CHECK(reqs == 1);
      }
      CHECK((*cold)->Snapshot().model == "gw/live-coder");

      auto warm =
          SessionChannel::Open(make_exec_opts(std::chrono::milliseconds{1500}));
      REQUIRE(warm.has_value());
      {
        std::lock_guard<std::mutex> lk(srv_mu);
        CHECK(reqs == 1);
      }
      CHECK((*warm)->Snapshot().model == "gw/live-coder");
    }

    SUBCASE(
        "opening with a stale catalog uses cached models and revalidates with "
        "ETag") {
      REQUIRE(TryWriteFile(
          pike::config::ModelCatalogCachePath(state),
          R"({"version":1,"providers":{"gw":{"endpoint_url":")" +
              server.BaseUrl() +
              R"(/v1/models","fetched_at_unix_sec":1000,"etag":"\"e1\"","models":[{"id":"live-coder"}]}}})"));
      {
        std::lock_guard<std::mutex> lk(srv_mu);
        ret_304 = true;
      }
      auto stale =
          SessionChannel::Open(make_exec_opts(std::chrono::milliseconds{1500}));
      REQUIRE(stale.has_value());
      REQUIRE(PumpUntil((*stale)->Loop(),
                        [&]() {
                          std::lock_guard<std::mutex> lk(srv_mu);
                          return reqs == 1;
                        },
                        std::chrono::seconds{2}));
      {
        std::lock_guard<std::mutex> lk(srv_mu);
        CHECK(last_inm.find("\"e1\"") != std::string::npos);
      }
    }

    SUBCASE("catalog probe times out with a startup diagnostic") {
      {
        std::lock_guard<std::mutex> lk(srv_mu);
        delay = true;
      }
      auto timed_out =
          SessionChannel::Open(make_exec_opts(std::chrono::milliseconds{80}));
      REQUIRE(timed_out.has_value());
      CHECK_FALSE((*timed_out)->StartupDiagnostics().empty());
    }

    SUBCASE("removing a provider clears the active model on reload") {
      auto ch =
          SessionChannel::Open(make_exec_opts(std::chrono::milliseconds{1500}));
      REQUIRE(ch.has_value());
      REQUIRE((*ch)->Snapshot().model == "gw/live-coder");
      REQUIRE(TryWriteFile(agent + "/config.json", R"({})"));
      REQUIRE(PumpChannelTask(
                  **ch, (*ch)->Models().Providers().Reload(
                            {.refresh_catalog = false, .force_refresh = false}))
                  .has_value());
      CHECK((*ch)->Snapshot().model.empty());
    }

    SUBCASE(
        "channel.Models().Providers() mutations hot-reload and survive "
        "channel destruction inside SubscribeUpdated") {
      auto ch =
          SessionChannel::Open(make_exec_opts(std::chrono::milliseconds{1500}));
      REQUIRE(ch.has_value());
      REQUIRE((*ch)->Snapshot().model == "gw/live-coder");
      REQUIRE((*ch)->Models().Providers().Remove("gw").has_value());
      CHECK((*ch)->Snapshot().model.empty());

      bool first_fired = false, second_fired = false;
      auto owned = std::move(*ch);
      auto sub1 = owned->Models().Catalog().SubscribeUpdated([&]() {
        first_fired = true;
        owned.reset();
      });
      auto sub2 = owned->Models().Catalog().SubscribeUpdated(
          [&]() { second_fired = true; });
      REQUIRE(owned->Models()
                  .Providers()
                  .Add({.name = "gw",
                        .base_url = server.BaseUrl() + "/v1",
                        .protocol =
                            pike::ai::ProviderProtocol::kOpenAiChatCompletions,
                        .auth_mode = pike::ai::ProviderAuthMode::kNoAuth,
                        .allow_insecure_http = true})
                  .has_value());
      CHECK(first_fired);
      CHECK_FALSE(second_fired);
      CHECK(owned == nullptr);
      sub1.Reset();
      sub2.Reset();
    }
  }
}

TEST_CASE(
    "SessionChannel exposes bash_stop when background tasks are enabled") {
  TempDir workspace;
  MockProviderEnvironment env{workspace.Path(), workspace.Path() + "/agent"};
  for (const bool enabled : {false, true}) {
    CAPTURE(enabled);
    auto ch = SessionChannel::Open({.session = SessionOpenSpec::InMemory(),
                                    .background_tasks_enabled = enabled});
    REQUIRE(ch.has_value());
    CHECK(ContainsName((*ch)->ActiveToolNames(), "bash_stop") == enabled);
  }
}
