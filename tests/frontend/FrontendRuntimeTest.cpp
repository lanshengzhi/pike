#include "LoopbackHttpServer.hpp"
#include "MockProviderEnvironment.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/ai/ModelCatalog.hpp"
#include "pike/cli/McpCommand.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <variant>
#include <vector>

namespace {

using pike::frontend::FrontendRuntime;
using pike::test::MockProviderEnvironment;
using pike::test::ReadFileOrEmpty;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFile;
using pike::test::TryWriteFileWithParents;

template <typename PatchT>
bool RunUntilPatch(FrontendRuntime& rt, pike::session::SessionCommand cmd,
                   std::string* mcp_status_out = nullptr) {
  pike::OpId op = rt.Loop().CreateOp();
  bool saw = false;
  auto sub = rt.Session().Subscribe(0, [&](const pike::session::ReadModelEvent&
                                               ev) {
    if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev)) {
      if (const auto* payload = std::get_if<PatchT>(&p->payload)) {
        saw = true;
        if constexpr (std::is_same_v<PatchT, pike::session::McpStateUpdated>) {
          if (mcp_status_out != nullptr) {
            *mcp_status_out = payload->status_message;
          }
        }
        rt.Loop().Complete(op);
      }
    }
  });
  (void)sub.Drain();
  REQUIRE(rt.Session().Submit(std::move(cmd)).has_value());
  if (!saw && rt.Session().HasActiveWork()) {
    REQUIRE(rt.Loop()
                .RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
  } else if (!saw) {
    rt.Loop().Complete(op);
  }
  return saw;
}

std::string MakeFakeMcpJson(std::string_view server_name,
                            std::string_view args_json,
                            std::string_view exposure = "direct") {
  return std::string{R"({"mcp_servers":{")"} + std::string{server_name} +
         R"(":{"command":")" + PIKE_FAKE_MCP_SERVER_BIN + R"(","args":[)" +
         std::string{args_json} + R"(],"exposure":")" + std::string{exposure} +
         R"("}}})";
}

}  // namespace

TEST_CASE(
    "FrontendRuntime: Open wiring, durable session, invalid retries, and "
    "model/thinking cycling") {
  SUBCASE(
      "Open wires provider, MCP, retry budget, and rejects invalid "
      "PIKE_RECOVERY_MAX_RETRIES") {
    TempDir dir;
    const std::string mcp = dir.Path() + "/mcp.json";
    REQUIRE(TryWriteFile(mcp, MakeFakeMcpJson("demo", R"("normal")")));
    MockProviderEnvironment env{
        dir.Path(), dir.Path() + "/agent", {.mcp_config = mcp}};

    for (const char* bad : {"-1", "abc"}) {
      ScopedEnv r{"PIKE_RECOVERY_MAX_RETRIES", std::string{bad}};
      auto res = FrontendRuntime::Open(
          {.session = pike::session::SessionOpenSpec::InMemory()});
      REQUIRE_FALSE(res.has_value());
      CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
    }

    ScopedEnv r{"PIKE_RECOVERY_MAX_RETRIES", std::string{"7"}};
    auto rt =
        FrontendRuntime::Open({.session = pike::session::SessionOpenSpec::New(
                                   "rt-test", dir.Path() + "/sessions")});
    REQUIRE(rt.has_value());
    CHECK((*rt)->ProviderName() == "mock");
    CHECK((*rt)->RecoveryMaxRetries() == 7);
    CHECK((*rt)->McpToolCount() == 2);

    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SubmitPrompt{.prompt = "hello"})
                .has_value());
    const auto snap = (*rt)->Session().Snapshot();
    REQUIRE(snap.records.size() == 4);
    CHECK(snap.session_name == "rt-test");
    const auto* asst = std::get_if<pike::session::AssistantTurnRecord>(
        &snap.records[3].record);
    REQUIRE(asst != nullptr);
    CHECK(asst->text == "Hello, world 🎉");
    REQUIRE((*rt)->SwitchModel("mock").has_value());
    CHECK((*rt)->ActiveModel().empty());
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

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.model_scope_patterns = {"anthropic/*:high", "openai/*"};
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());
    CHECK((*rt)->Session().Snapshot().model == "claude-sonnet-4-5");
    CHECK((*rt)->Session().Snapshot().thinking_level == "high");
    CHECK(**(*rt)->CycleThinkingLevel() == pike::ai::ThinkingLevel::kOff);
    CHECK(**(*rt)->CycleThinkingLevel() == pike::ai::ThinkingLevel::kLow);

    auto m1 = (*rt)->CycleModel(false);
    REQUIRE(m1.has_value());
    REQUIRE(m1->has_value());
    CHECK((*m1)->model.id == "gpt-4o-mini");
    CHECK((*m1)->thinking_level == pike::ai::ThinkingLevel::kOff);
    CHECK_FALSE((*rt)->CycleThinkingLevel()->has_value());

    auto m2 = (*rt)->CycleModel(true);
    CHECK((*m2)->model.id == "claude-sonnet-4-5");
    CHECK((*m2)->thinking_level == pike::ai::ThinkingLevel::kHigh);

    // Unavailable scoped entry filtered out; single available scoped model
    // enters then no-ops.
    (*rt)->SetScopedModels({
        {.model = {.id = "missing", .provider = "anthropic"},
         .thinking_level = pike::ai::ThinkingLevel::kHigh},
        {.model = (*rt)->AvailableModels()[1], .thinking_level = std::nullopt},
    });
    CHECK((*(*rt)->CycleModel(false))->model.id == "gpt-4o-mini");
    CHECK_FALSE((*rt)->CycleModel(false)->has_value());

    // Catalogless mock: CycleModel is no-op and preserves thinking level.
    ScopedEnv no_models{"PIKE_MOCK_MODELS", std::nullopt};
    FrontendRuntime::Options mopts;
    mopts.session = pike::session::SessionOpenSpec::InMemory();
    mopts.thinking_level = pike::ai::ThinkingLevel::kHigh;
    auto mrt = FrontendRuntime::Open(std::move(mopts));
    REQUIRE(mrt.has_value());
    CHECK_FALSE((*mrt)->CycleModel(false)->has_value());
    CHECK((*mrt)->Session().Snapshot().thinking_level == "high");
  }
}

TEST_CASE(
    "FrontendRuntime: Project Trust gating, /trust, /reload, ReadModel replay, "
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
                                    MakeFakeMcpJson("proj", R"("normal")")));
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
    ropts.project_trust_override = false;  // --no-approve
    auto rt = FrontendRuntime::Open(
        {.session = pike::session::SessionOpenSpec::New(), .resources = ropts});
    REQUIRE(rt.has_value());
    const auto base = (*rt)->Session().Snapshot();
    CHECK_FALSE(base.resources.project_trusted);
    CHECK(base.resources.has_trust_requiring_resources);
    CHECK(base.resources.context_files.size() == 1);
    CHECK(base.resources.skills.empty());
    CHECK((*rt)->McpToolCount() == 0);

    // Turn 1 commits genesis; Turn 2 adds no redundant system record.
    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SubmitPrompt{.prompt = "t1"})
                .has_value());
    REQUIRE((*rt)->Session().Snapshot().records.size() == 3);
    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SubmitPrompt{.prompt = "t2"})
                .has_value());
    CHECK((*rt)->Session().Snapshot().records.size() == 5);

    // Record ReadModel patches across /trust (overrides --no-approve and
    // unlocks project).
    const auto pre_trust = (*rt)->Session().Snapshot();
    std::vector<pike::session::ReadModelPatch> patches;
    auto psub = (*rt)->Session().Subscribe(
        pre_trust.revision, [&](const pike::session::ReadModelEvent& ev) {
          if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev)) {
            patches.push_back(*p);
          }
        });
    (void)psub.Drain();
    CHECK(RunUntilPatch<pike::session::ResourcesReloaded>(
        **rt, pike::session::SetProjectTrust{
                  .action = pike::session::ProjectTrustAction::kTrust}));
    const auto live = (*rt)->Session().Snapshot();
    CHECK(live.resources.project_trusted);
    CHECK(live.resources.skills.size() == 1);
    CHECK((*rt)->McpToolCount() == 2);
    auto replayed = pike::session::ApplyReadModelPatches(pre_trust, patches);
    REQUIRE(replayed.has_value());
    CHECK(*replayed == live);

    // Fresh session opened with --no-approve updates default_thinking upon
    // /trust.
    {
      auto rt_fresh = FrontendRuntime::Open(
          {.session = pike::session::SessionOpenSpec::InMemory(),
           .resources = ropts,
           .tools = {.no_mcp = true}});
      REQUIRE(rt_fresh.has_value());
      CHECK((*rt_fresh)->Session().Snapshot().thinking_level == "off");
      REQUIRE((*rt_fresh)
                  ->Session()
                  .Submit(pike::session::SetProjectTrust{
                      .action = pike::session::ProjectTrustAction::kTrust})
                  .has_value());
      CHECK((*rt_fresh)->Session().Snapshot().thinking_level == "high");
    }

    // Edit AGENTS.md + /reload -> next prompt commits RuntimeContextDeltaRecord
    // & expands template/skill.
    REQUIRE(TryWriteFile(ws + "/AGENTS.md", "workspace context v2"));
    CHECK(RunUntilPatch<pike::session::ResourcesReloaded>(
        **rt, pike::session::ReloadResources{}));
    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SubmitPrompt{
                    .prompt = R"(/greet "Pike World")"})
                .has_value());
    const auto s_tmpl = (*rt)->Session().Snapshot();
    REQUIRE(s_tmpl.records.size() == 8);
    const auto* delta = std::get_if<pike::session::RuntimeContextDeltaRecord>(
        &s_tmpl.records[5].record);
    REQUIRE(delta != nullptr);
    CHECK(delta->content.find("workspace context v2") != std::string::npos);
    const auto* urec =
        std::get_if<pike::session::UserPromptRecord>(&s_tmpl.records[6].record);
    REQUIRE(urec != nullptr);
    CHECK(urec->text == "Hello Pike World from pike!");

    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SubmitPrompt{
                    .prompt = "/skill:proj-skill check"})
                .has_value());
    const auto* srec = std::get_if<pike::session::UserPromptRecord>(
        &(*rt)->Session().Snapshot().records[8].record);
    REQUIRE(srec != nullptr);
    CHECK(srec->text.find("<skill name=\"proj-skill\"") != std::string::npos);
  }

  SUBCASE(
      "trust does not carry across directories when resources.cwd != "
      "session.cwd") {
    TempDir dir;
    const std::string agent = dir.Path() + "/agent";
    const std::string trusted = dir.Path() + "/trusted";
    const std::string untrusted = dir.Path() + "/untrusted";
    std::filesystem::create_directories(agent);
    std::filesystem::create_directories(trusted + "/.pike");
    REQUIRE(TryWriteFileWithParents(untrusted + "/.pike/mcp.json",
                                    MakeFakeMcpJson("demo", R"("normal")")));
    REQUIRE(pike::config::ProjectTrustStore{agent}
                .Set(trusted, pike::config::TrustDecision::kTrusted)
                .has_value());
    ScopedEnv e1{"PIKE_PROVIDER", "mock"};
    ScopedEnv e2{"PIKE_CONFIG_DIR", agent};
    ScopedEnv e3{"PIKE_DATA_DIR", dir.Path() + "/data"};
    ScopedEnv e4{"PIKE_STATE_DIR", dir.Path() + "/state"};
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.session.cwd = untrusted;
    opts.resources.cwd = trusted;
    opts.resources.config_dir = agent;
    opts.offline = true;
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());
    CHECK_FALSE((*rt)->Session().Snapshot().resources.project_trusted);
    CHECK((*rt)->McpToolCount() == 0);
  }
}

TEST_CASE(
    "FrontendRuntime: MCP sync/async startup, /mcp commands, early close, and "
    "/reload cancel") {
  TempDir dir;
  const std::string mcp = dir.Path() + "/mcp.json";
  MockProviderEnvironment env{
      dir.Path(), dir.Path() + "/agent", {.mcp_config = mcp}};

  SUBCASE("--no-mcp, --tools, and /mcp status/exposure/disable") {
    REQUIRE(
        TryWriteFile(mcp, MakeFakeMcpJson("demo", R"("normal")", "deferred")));
    FrontendRuntime::Options no_mcp;
    no_mcp.session = pike::session::SessionOpenSpec::InMemory();
    no_mcp.tools.no_mcp = true;
    no_mcp.tools.tools = {"read,grep"};
    auto rt0 = FrontendRuntime::Open(std::move(no_mcp));
    REQUIRE(rt0.has_value());
    CHECK((*rt0)->McpToolCount() == 0);
    CHECK((*rt0)->ActiveToolNames() ==
          std::vector<std::string>{"read", "grep"});

    auto rt = FrontendRuntime::Open(
        {.session = pike::session::SessionOpenSpec::InMemory()});
    REQUIRE(rt.has_value());
    CHECK((*rt)->McpToolCount() == 2);
    const auto active = (*rt)->ActiveToolNames();
    CHECK(std::find(active.begin(), active.end(), "tool_search") !=
          active.end());

    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::ManageMcp{
                    .action = pike::session::McpAction::kSetExposure,
                    .server = "demo",
                    .exposure = "direct"})
                .has_value());
    CHECK((*rt)->Session().Snapshot().mcp_servers[0].exposure == "direct");
    REQUIRE(
        (*rt)
            ->Session()
            .Submit(pike::session::ManageMcp{
                .action = pike::session::McpAction::kDisable, .server = "demo"})
            .has_value());
    CHECK((*rt)->McpToolCount() == 0);
    CHECK((*rt)->Session().Snapshot().mcp_servers[0].state == "disabled");
  }

  SUBCASE(
      "async_mcp_startup gates init, rejects mid-startup disable, and cancels "
      "on close or /reload") {
    const std::string gate = dir.Path() + "/mcp.gate";
    REQUIRE(TryWriteFile(
        mcp, MakeFakeMcpJson("demo", R"("gate-init",")" + gate + R"(")",
                             "deferred")));
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.async_mcp_startup = true;
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());
    CHECK((*rt)->McpStartupPending());

    std::string status_msg;
    CHECK(RunUntilPatch<pike::session::McpStateUpdated>(
        **rt,
        pike::session::ManageMcp{.action = pike::session::McpAction::kDisable,
                                 .server = "demo"},
        &status_msg));
    CHECK(status_msg.find("still starting up") != std::string::npos);

    // Release gate -> MCP connects and populates ReadModel.
    pike::OpId ready = (*rt)->Loop().CreateOp();
    auto sub = (*rt)->Session().Subscribe(
        0, [&](const pike::session::ReadModelEvent& ev) {
          if (const auto* p = std::get_if<pike::session::ReadModelPatch>(&ev);
              p != nullptr &&
              std::holds_alternative<pike::session::McpStateUpdated>(
                  p->payload)) {
            (*rt)->Loop().Complete(ready);
          }
        });
    (void)sub.Drain();
    REQUIRE(TryWriteFile(gate, "go\n"));
    REQUIRE(
        (*rt)
            ->Loop()
            .RunUntil(ready, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    CHECK_FALSE((*rt)->McpStartupPending());
    CHECK((*rt)->McpToolCount() == 2);

    // Slow-init cancelled cleanly by /reload and by early close.
    REQUIRE(TryWriteFile(mcp, MakeFakeMcpJson("hang", R"("slow-init")")));
    auto rt2 = FrontendRuntime::Open(
        {.session = pike::session::SessionOpenSpec::InMemory(),
         .async_mcp_startup = true});
    REQUIRE(rt2.has_value());
    CHECK((*rt2)->McpStartupPending());
    REQUIRE(TryWriteFile(mcp, MakeFakeMcpJson("fast", R"("normal")")));
    CHECK(RunUntilPatch<pike::session::ResourcesReloaded>(
        **rt2, pike::session::ReloadResources{}));
    CHECK((*rt2)->Session().Snapshot().mcp_servers[0].name == "fast");

    REQUIRE(TryWriteFile(mcp, MakeFakeMcpJson("hang", R"("slow-init")")));
    auto rt3 = FrontendRuntime::Open(
        {.session = pike::session::SessionOpenSpec::InMemory(),
         .async_mcp_startup = true});
    REQUIRE(rt3.has_value());
    REQUIRE(
        (*rt3)->Session().Submit(pike::session::CloseSession{}).has_value());
    rt3->reset();
  }
}

TEST_CASE(
    "FrontendRuntime: discovered ModelCatalog, 0644 fail-closed, ETag 304, and "
    "ReloadProviders") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string data = dir.Path() + "/data";
  const std::string state = dir.Path() + "/state";
  std::filesystem::create_directories(agent);
  std::filesystem::create_directories(data);
  std::filesystem::create_directories(state);

  ScopedEnv c1{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv c2{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv c3{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv c4{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv c5{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv e_prov{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv e_mod{"PIKE_MODEL", std::nullopt};
  ScopedEnv e_off{"PIKE_OFFLINE", std::nullopt};
  ScopedEnv e_ws{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv e_cfg{"PIKE_CONFIG_DIR", agent};
  ScopedEnv e_data{"PIKE_DATA_DIR", data};
  ScopedEnv e_state{"PIKE_STATE_DIR", state};
  ScopedEnv e_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  SUBCASE(
      "zero providers vs prepare_exec_catalog, declared/cached provenance, and "
      "0644 fail-closed") {
    auto tui = FrontendRuntime::Open(
        {.session = pike::session::SessionOpenSpec::InMemory(),
         .tools = {.no_mcp = true}});
    REQUIRE(tui.has_value());
    CHECK((*tui)->AvailableModels().empty());
    CHECK((*tui)->ProviderStatuses().size() == 4);

    auto exec_fail = FrontendRuntime::Open(
        {.session = pike::session::SessionOpenSpec::InMemory(),
         .tools = {.no_mcp = true},
         .prepare_exec_catalog = true});
    REQUIRE_FALSE(exec_fail.has_value());
    CHECK(exec_fail.error().message.find("pike provider add") !=
          std::string::npos);

    REQUIRE(TryWriteFile(agent + "/config.json", R"({
      "providers":{
        "anthropic":{"protocol":"anthropic_messages","models":[{"id":"custom-sonnet","context_window":250000,"reasoning_levels":[],"pricing":{"input_per_million":2.0,"output_per_million":10.0}}]},
        "local_vllm":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:8000/v1"}
      }})"));
    const pike::config::ProviderCredentialStore cred{data};
    REQUIRE(cred.Set("anthropic", "sk-ant-123").has_value());
    REQUIRE(TryWriteFile(pike::config::ModelCatalogCachePath(state), R"({
      "version":1,"providers":{"local_vllm":{"endpoint_url":"http://127.0.0.1:8000/v1/models","fetched_at_unix_sec":4102444800,"models":[{"id":"qwen","context_window":65536}]}}})"));

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.offline = true;
    opts.model_scope_patterns = {"anthropic/*"};
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());
    CHECK((*rt)->AvailableModels().size() == 2);
    CHECK((*rt)->ActiveModel() == "anthropic/custom-sonnet");
    CHECK((*rt)->CurrentModelInfo()->provenance ==
          pike::ai::MetadataProvenance::kDeclared);
    CHECK((*rt)->CurrentModelInfo()->reasoning_levels.empty());
    CHECK((*rt)->AvailableThinkingLevels() ==
          std::vector<pike::ai::ThinkingLevel>{pike::ai::ThinkingLevel::kOff});
    REQUIRE((*rt)->SwitchModel("local_vllm/qwen").has_value());
    CHECK((*rt)->CurrentModelInfo()->provenance ==
          pike::ai::MetadataProvenance::kCached);
    CHECK_FALSE((*rt)->SwitchModel("missing/x").has_value());

    REQUIRE(::chmod(cred.path().c_str(), 0644) == 0);
    auto bad = FrontendRuntime::Open(
        {.session = pike::session::SessionOpenSpec::InMemory(),
         .tools = {.no_mcp = true}});
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(bad.error().message.find("chmod 600") != std::string::npos);
    REQUIRE(::chmod(cred.path().c_str(), 0600) == 0);
  }

  SUBCASE(
      "EnsureExecCatalogReady cold/warm/stale-304/timeout and ReloadProviders "
      "propagation") {
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.catalog_cache_ttl = std::chrono::seconds{600};
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());

    int reqs = 0;
    std::string last_inm;
    bool ret_304 = false;
    bool delay = false;
    pike::testing::LoopbackHttpServer server{
        (*rt)->Loop(),
        [&](std::string_view req) -> pike::testing::HttpResponseScript {
          ++reqs;
          last_inm.clear();
          std::string lo{req};
          std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
          });
          if (const auto pos = lo.find("if-none-match:");
              pos != std::string::npos) {
            last_inm = std::string{
                req.substr(pos + 14, req.find("\r\n", pos) - (pos + 14))};
          }
          if (delay) {
            return {.status = 200,
                    .headers = {{"Content-Type", "application/json"}},
                    .chunks = {R"({"data":[{"id":"slow"}]})"},
                    .chunk_delays_ms = {600}};
          }
          if (ret_304) {
            return {.status = 304,
                    .status_text = "Not Modified",
                    .headers = {{"ETag", "\"e1\""}}};
          }
          return {
              .status = 200,
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"e1\""}},
              .chunks = {
                  R"({"data":[{"id":"live-coder","context_window":131072}]})"}};
        }};
    REQUIRE(server.ok());

    REQUIRE(TryWriteFile(
        agent + "/config.json",
        R"({"providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
            server.BaseUrl() + R"(/v1"}}})"));
    REQUIRE((*rt)->ReloadProviders().has_value());
    REQUIRE((*rt)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{1500})
                .has_value());
    CHECK(reqs == 1);
    CHECK((*rt)->ActiveModel() == "gw/live-coder");

    // Warm cache -> 0 HTTP requests.
    REQUIRE((*rt)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{1500})
                .has_value());
    CHECK(reqs == 1);

    // Stale cache -> background 304 with If-None-Match.
    REQUIRE(TryWriteFile(
        pike::config::ModelCatalogCachePath(state),
        R"({"version":1,"providers":{"gw":{"endpoint_url":")" +
            server.BaseUrl() +
            R"(/v1/models","fetched_at_unix_sec":1000,"etag":"\"e1\"","models":[{"id":"live-coder"}]}}})"));
    REQUIRE((*rt)->ReloadProviders().has_value());
    ret_304 = true;
    REQUIRE((*rt)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{1500})
                .has_value());
    const pike::OpId settle = (*rt)->Loop().CreateOp();
    (void)(*rt)->Loop().ScheduleTimerAfter(
        std::chrono::milliseconds{200},
        [&]() { (*rt)->Loop().Complete(settle); });
    REQUIRE(
        (*rt)
            ->Loop()
            .RunUntil(settle, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    CHECK(reqs == 2);
    CHECK(last_inm.find("\"e1\"") != std::string::npos);

    // Cold probe timeout adds diagnostic; clearing config clears active
    // model/compaction warning.
    ret_304 = false;
    delay = true;
    REQUIRE(std::remove(pike::config::ModelCatalogCachePath(state).c_str()) ==
            0);
    REQUIRE((*rt)->ReloadProviders().has_value());
    const std::size_t d0 = (*rt)->StartupDiagnostics().size();
    REQUIRE((*rt)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{80})
                .has_value());
    CHECK((*rt)->StartupDiagnostics().size() > d0);

    REQUIRE(TryWriteFile(agent + "/config.json", R"({})"));
    REQUIRE((*rt)->ReloadProviders().has_value());
    CHECK((*rt)->ActiveModel().empty());
    CHECK((*rt)->Session().Snapshot().model.empty());
  }
}

TEST_CASE(
    "McpCommand: add/list/remove/logout/login parity flags, JSON output, and "
    "validation") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string ws = dir.Path() + "/ws";
  ScopedEnv env_data{"PIKE_DATA_DIR", dir.Path() + "/data"};
  std::filesystem::create_directories(agent);
  std::filesystem::create_directories(ws);
  auto run = [&](std::vector<std::string_view> args, std::string* out,
                 std::string* err) {
    out->clear();
    err->clear();
    return pike::cli::RunMcpCommand(args, ws, agent, out, err);
  };

  std::string out, err;
  CHECK(run({"list", "--json"}, &out, &err) == 0);
  glz::generic doc{};
  REQUIRE(!glz::read_json(doc, out));
  CHECK(doc["servers"].get_array().empty());
  CHECK(run({"help"}, &out, &err) == 0);
  CHECK(out.find("--bearer-token-env-var") != std::string::npos);

  CHECK(run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
             "--header", "X-A=1=2", "--header", "X-B: 3",
             "--bearer-token-env-var", "MCP_TOK", "--oauth-client-id", "cid",
             "--oauth-callback-port", "8765", "--oauth-client-registration",
             "dcr"},
            &out, &err) == 0);
  glz::generic cfg{};
  REQUIRE(!glz::read_json(cfg, ReadFileOrEmpty(ws + "/.pike/mcp.json")));
  CHECK(cfg["mcp_servers"]["remote_oauth"]["headers"]["Authorization"]
            .get_string() == "Bearer ${MCP_TOK}");
  CHECK(cfg["mcp_servers"]["remote_oauth"]["oauth"]["callback_port"]
            .get_number() == 8765);
  CHECK(run({"remove", "-l", "remote_oauth"}, &out, &err) == 0);

  CHECK(run({"add", "local_http", "--local", "--url", "https://l.example/mcp"},
            &out, &err) == 0);
  CHECK(run({"add", "user_stdio", "--disabled", "--", "/bin/echo", "hi"}, &out,
            &err) == 0);
  CHECK(run({"list", "--json"}, &out, &err) == 0);
  REQUIRE(!glz::read_json(doc, out));
  CHECK(doc["servers"].get_array().size() == 2);
  CHECK(run({"logout", "local_http", "-l"}, &out, &err) == 0);
  CHECK(run({"logout", "user_stdio", "-l"}, &out, &err) == 1);
  CHECK(err.find("not defined in local .pike/mcp.json") != std::string::npos);

  for (const std::vector<std::string_view>& bad :
       std::vector<std::vector<std::string_view>>{
           {"list", "--bogus"},
           {"add", "s", "--url", "https://x/m", "--oauth-callback-port", "0"},
           {"add", "s", "--url", "https://x/m", "--oauth-client-registration",
            "bad"},
           {"add", "s", "--url", "https://x/m", "--bearer-token-env-var",
            "1BAD"},
           {"add", "s", "--transport", "stdio", "--url", "https://x/m"},
           {"add", "s", "--header", "A=B", "--", "/bin/true"},
           {"add", "s", "--env", "K=V", "--url", "https://x/m"},
       }) {
    CHECK(run(bad, &out, &err) == 2);
  }

  // login -l scope and --timeout enforcement.
  REQUIRE(TryWriteFileWithParents(
      ws + "/.pike/mcp.json",
      R"({"mcp_servers":{"proj_oauth":{"type":"http","url":"http://127.0.0.1:1/mcp","oauth":{"client_id":"p","authorization_endpoint":"http://127.0.0.1:1/a","token_endpoint":"http://127.0.0.1:1/t"}}}})"));
  CHECK(run({"login", "proj_oauth", "--timeout", "bad"}, &out, &err) == 2);
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(run({"login", "-l", "proj_oauth", "--timeout", "0.05"}, &out, &err) ==
        1);
  CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count() < 5000);
}
