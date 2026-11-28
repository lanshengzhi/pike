#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "LoopbackHttpServer.hpp"
#include "pike/ai/ModelCatalog.hpp"
#include "pike/cli/McpCommand.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::frontend::FrontendRuntime;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-frontend-rt-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

class ScopedEnv {
 public:
  explicit ScopedEnv(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* existing = std::getenv(name_.c_str());
        existing != nullptr) {
      previous_ = std::string{existing};
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::string name_;
  std::optional<std::string> previous_{};
};

bool WriteFile(const std::string& path, std::string_view content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const std::size_t written =
      std::fwrite(content.data(), 1, content.size(), file);
  std::fclose(file);
  return written == content.size();
}

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

}  // namespace

TEST_CASE(
    "FrontendRuntime: Open wires provider, workspace, retry budget, MCP "
    "tools, and durable session lifecycle") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  const std::string mcp_path = dir.Path() + "/mcp.json";
  const std::string mcp_json =
      std::string{R"({"mcp_servers":{"demo":{"command":")"} +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["normal"],"exposure":"direct"}}})";
  REQUIRE(WriteFile(mcp_path, mcp_json));

  const std::string session_dir = dir.Path() + "/sessions";

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", mcp_path};
  ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"7"}};

  auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
      .session = pike::session::SessionOpenSpec::New("rt-test", session_dir),
  });
  const std::string open_err =
      runtime.has_value() ? std::string{} : pike::FormatError(runtime.error());
  INFO(open_err);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }
  CHECK((*runtime)->ProviderName() == "mock");
  CHECK((*runtime)->WorkspaceRoot() == dir.Path());
  CHECK((*runtime)->SessionDir() == session_dir);
  CHECK((*runtime)->RecoveryMaxRetries() == 7);
  CHECK((*runtime)->McpToolCount() == 2);

  const std::string first_session_id =
      (*runtime)->Session().Snapshot().session_id;
  REQUIRE_FALSE(first_session_id.empty());

  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "hello"}})
              .has_value());
  const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
  // SessionInfoRecord ("rt-test") + SessionGenesisRecord + UserPromptRecord +
  // AssistantTurnRecord.
  REQUIRE(snap.records.size() == 4);
  CHECK(snap.session_name == "rt-test");
  CHECK(std::holds_alternative<pike::session::SessionInfoRecord>(
      snap.records[0].record));
  CHECK(std::holds_alternative<pike::session::SessionGenesisRecord>(
      snap.records[1].record));
  const auto* assistant =
      std::get_if<pike::session::AssistantTurnRecord>(&snap.records[3].record);
  REQUIRE(assistant != nullptr);
  if (assistant != nullptr) {
    CHECK(assistant->text == "Hello, world 🎉");
    CHECK(assistant->stop_reason == "stop");
  }

  // SwitchModel succeeds on mock and keeps active model empty for mock.
  REQUIRE((*runtime)->SwitchModel("mock").has_value());
  CHECK((*runtime)->ActiveModel().empty());
  CHECK((*runtime)->SessionDir() == session_dir);
  CHECK((*runtime)->Session().Snapshot().session_id == first_session_id);
}

TEST_CASE(
    "FrontendRuntime: CycleModel and CycleThinkingLevel align with pi "
    "semantics") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  const std::string catalog_json = R"([
    {"id":"claude-sonnet-4-5","name":"Claude Sonnet 4.5","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high"],"input_modalities":["text","image"]},
    {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
  ])";

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", catalog_json};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  FrontendRuntime::Options opts;
  opts.session = pike::session::SessionOpenSpec::InMemory();
  opts.model_scope_patterns = {"anthropic/*:high", "openai/*"};
  auto runtime = FrontendRuntime::Open(std::move(opts));
  REQUIRE(runtime.has_value());

  // Starts on claude-sonnet-4-5 with thinking=high from scoped pattern.
  CHECK((*runtime)->Session().Snapshot().model == "claude-sonnet-4-5");
  CHECK((*runtime)->Session().Snapshot().thinking_level == "high");
  CHECK((*runtime)->AvailableThinkingLevels() ==
        std::vector<pike::ai::ThinkingLevel>{
            pike::ai::ThinkingLevel::kOff,
            pike::ai::ThinkingLevel::kLow,
            pike::ai::ThinkingLevel::kMedium,
            pike::ai::ThinkingLevel::kHigh,
        });

  // Cycle thinking wraps from high -> off -> low.
  auto t1 = (*runtime)->CycleThinkingLevel();
  REQUIRE(t1.has_value());
  REQUIRE(t1->has_value());
  CHECK(**t1 == pike::ai::ThinkingLevel::kOff);

  auto t2 = (*runtime)->CycleThinkingLevel();
  REQUIRE(t2.has_value());
  REQUIRE(t2->has_value());
  CHECK(**t2 == pike::ai::ThinkingLevel::kLow);

  // Cycle forward to non-reasoning gpt-4o-mini clamps thinking to off.
  auto m1 = (*runtime)->CycleModel(/*backward=*/false);
  REQUIRE(m1.has_value());
  REQUIRE(m1->has_value());
  CHECK((*m1)->model.id == "gpt-4o-mini");
  CHECK((*m1)->thinking_level == pike::ai::ThinkingLevel::kOff);
  CHECK((*m1)->is_scoped);

  // Non-reasoning model returns nullopt on CycleThinkingLevel.
  auto t_none = (*runtime)->CycleThinkingLevel();
  REQUIRE(t_none.has_value());
  CHECK(!t_none->has_value());

  // Cycle backward returns to claude-sonnet-4-5 and restores scoped thinking
  // level (`high`).
  auto m2 = (*runtime)->CycleModel(/*backward=*/true);
  REQUIRE(m2.has_value());
  REQUIRE(m2->has_value());
  CHECK((*m2)->model.id == "claude-sonnet-4-5");
  CHECK((*m2)->thinking_level == pike::ai::ThinkingLevel::kHigh);

  // Single scoped model plus an unavailable scoped entry: unavailable entry is
  // filtered out; when active is NOT in scope, CycleModel switches to the sole
  // available scoped model; once active IS that model, CycleModel returns
  // nullopt.
  std::vector<pike::ai::ScopedModel> filtered_scope;
  filtered_scope.push_back(pike::ai::ScopedModel{
      .model = pike::ai::ModelInfo{.id = "unavailable-model",
                                   .provider = "anthropic"},
      .thinking_level = pike::ai::ThinkingLevel::kHigh,
  });
  filtered_scope.push_back(pike::ai::ScopedModel{
      .model = (*runtime)->AvailableModels()[1],
      .thinking_level = std::nullopt,
  });
  (*runtime)->SetScopedModels(std::move(filtered_scope));

  auto m_enter_scope = (*runtime)->CycleModel(/*backward=*/false);
  REQUIRE(m_enter_scope.has_value());
  REQUIRE(m_enter_scope->has_value());
  CHECK((*m_enter_scope)->model.id == "gpt-4o-mini");

  auto m_noop = (*runtime)->CycleModel(/*backward=*/false);
  REQUIRE(m_noop.has_value());
  CHECK(!m_noop->has_value());
}

TEST_CASE(
    "FrontendRuntime: catalogless default mock CycleModel is a no-op and "
    "preserves thinking level") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  FrontendRuntime::Options opts;
  opts.session = pike::session::SessionOpenSpec::InMemory();
  opts.thinking_level = pike::ai::ThinkingLevel::kHigh;
  auto runtime = FrontendRuntime::Open(std::move(opts));
  REQUIRE(runtime.has_value());
  CHECK((*runtime)->Session().Snapshot().thinking_level == "high");

  auto cycled = (*runtime)->CycleModel(/*backward=*/false);
  REQUIRE(cycled.has_value());
  CHECK(!cycled->has_value());
  CHECK((*runtime)->Session().Snapshot().thinking_level == "high");
}

TEST_CASE(
    "FrontendRuntime: invalid PIKE_RECOVERY_MAX_RETRIES fails uniformly for "
    "all frontends") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  SUBCASE("negative value rejected") {
    ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"-1"}};
    auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
        .session = pike::session::SessionOpenSpec::New(
            "bad-retry", dir.Path() + "/sessions"),
    });
    REQUIRE_FALSE(runtime.has_value());
    CHECK(runtime.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(runtime.error().message ==
          "PIKE_RECOVERY_MAX_RETRIES must be a non-negative integer");
  }

  SUBCASE("non-numeric value rejected") {
    ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"abc"}};
    auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
        .session = pike::session::SessionOpenSpec::New(
            "bad-retry-2", dir.Path() + "/sessions"),
    });
    REQUIRE_FALSE(runtime.has_value());
    CHECK(runtime.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE(
    "FrontendRuntime: Project Trust gating, /trust, /reload, MCP reload, "
    "template/skill expansion, and incremental system deltas") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace = dir.Path() + "/workspace";
  const std::string custom_sessions = dir.Path() + "/custom-sessions";

  auto write_path = [](const std::string& p, std::string_view content) {
    const std::string mk =
        "mkdir -p '" + p.substr(0, p.find_last_of('/')) + "'";
    REQUIRE(std::system(mk.c_str()) == 0);
    REQUIRE(WriteFile(p, content));
  };

  // Context File always loads even when untrusted.
  write_path(workspace + "/AGENTS.md", "workspace context v1");
  write_path(agent_dir + "/keybindings.json", R"({"interrupt":"escape"})");
  // Trust-gated project resources: config, mcp, skill, prompt, theme,
  // SYSTEM.md, APPEND_SYSTEM.md, .agents/skills.
  write_path(workspace + "/.pike/config.json",
             R"({"retry":{"max_retries":9}})");
  write_path(workspace + "/.pike/mcp.json",
             std::string{R"({"mcp_servers":{"proj":{"command":")"} +
                 PIKE_FAKE_MCP_SERVER_BIN +
                 R"(","args":["normal"],"exposure":"direct"}}})");
  write_path(workspace + "/.pike/APPEND_SYSTEM.md", "project append v1");
  write_path(workspace + "/.pike/skills/proj-skill/SKILL.md",
             "---\ndescription: Project skill\n---\nSkill instructions body.");
  write_path(workspace + "/.agents/skills/agent-skill/SKILL.md",
             "---\ndescription: Project agents skill\n---\nAgent skill body.");
  write_path(workspace + "/.pike/prompts/greet.md",
             "---\ndescription: Greet user\n---\nHello $1 from ${2:-pike}!");
  write_path(workspace + "/.pike/themes/proj-theme.json",
             R"({"name":"proj-dark"})");

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", workspace};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_data{"PIKE_DATA_DIR", custom_sessions};
  ScopedEnv env_home{"HOME", dir.Path() + "/home"};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::nullopt};
  ScopedEnv env_session_dir{"PIKE_SESSION_DIR", std::nullopt};

  // 1. Open untrusted: XDG data_dir resolves session directory, Context File
  //    loads, all trust-gated project resources and .pike/mcp.json stay
  //    blocked.
  auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
      .session = pike::session::SessionOpenSpec::New(),
  });
  REQUIRE(runtime.has_value());
  {
    const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
    CHECK_FALSE(snap.resources.project_trusted);
    CHECK(snap.resources.has_trust_requiring_resources);
    CHECK(snap.resources.enable_skill_commands);
    CHECK(snap.resources.keybindings.exists);
    const auto expected_session_dir =
        pike::session::ResolveSessionDir({}, workspace);
    REQUIRE(expected_session_dir.has_value());
    CHECK(snap.session_dir == *expected_session_dir);
    REQUIRE(snap.resources.context_files.size() == 1);
    CHECK(snap.resources.skills.empty());
    CHECK(snap.resources.prompt_templates.empty());
    CHECK(snap.resources.themes.empty());
    CHECK((*runtime)->McpToolCount() == 0);
  }

  // Turn 1 commits initial SystemMessageRecord with all structured sections.
  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "first turn"}})
              .has_value());
  const std::size_t records_after_turn1 =
      (*runtime)->Session().Snapshot().records.size();
  REQUIRE(records_after_turn1 == 3);  // system + user + assistant

  // Turn 2 with unchanged resources commits NO redundant SystemMessageRecord.
  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "second turn"}})
              .has_value());
  CHECK((*runtime)->Session().Snapshot().records.size() == 5);

  // 2. Grant trust via /trust (`SetProjectTrust{kTrust}`) and drain reactor
  //    until async MCP reload finishes publishing `ResourcesReloaded`.
  pike::OpId reload_op = 0;
  bool saw_reloaded_patch = false;
  auto sub = (*runtime)->Session().Subscribe(
      0, [&reload_op, &saw_reloaded_patch,
          &loop = (*runtime)->Loop()](const pike::session::ReadModelEvent& ev) {
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&ev)) {
          if (std::holds_alternative<pike::session::ResourcesReloaded>(
                  patch->payload)) {
            saw_reloaded_patch = true;
            if (reload_op != 0) {
              loop.Complete(reload_op);
            }
          }
        }
      });
  (void)sub.Drain();
  reload_op = (*runtime)->Loop().CreateOp();
  REQUIRE(
      (*runtime)
          ->Session()
          .Submit(pike::session::SessionCommand{pike::session::SetProjectTrust{
              .action = pike::session::ProjectTrustAction::kTrust}})
          .has_value());
  const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
  if ((*runtime)->Session().HasActiveWork()) {
    REQUIRE((*runtime)->Loop().RunUntil(reload_op, deadline).has_value());
  } else {
    (*runtime)->Loop().Complete(reload_op);
  }
  reload_op = 0;
  REQUIRE_FALSE((*runtime)->Session().HasActiveWork());

  {
    const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
    CHECK(snap.resources.project_trusted);
    CHECK(snap.resources.reload_generation == 1);
    CHECK(snap.resources.skills.size() == 2);
    CHECK(snap.resources.prompt_templates.size() == 1);
    CHECK(snap.resources.themes.size() == 1);
    CHECK((*runtime)->McpToolCount() == 2);
  }
  CHECK(saw_reloaded_patch);

  // 3. Edit AGENTS.md and submit `/reload` (`ReloadResources{}`).
  write_path(workspace + "/AGENTS.md", "workspace context v2");
  reload_op = (*runtime)->Loop().CreateOp();
  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{
                  pike::session::ReloadResources{}})
              .has_value());
  if ((*runtime)->Session().HasActiveWork()) {
    REQUIRE((*runtime)->Loop().RunUntil(reload_op, deadline).has_value());
  } else {
    (*runtime)->Loop().Complete(reload_op);
  }
  reload_op = 0;
  CHECK((*runtime)->Session().Snapshot().resources.reload_generation == 2);

  // 4. Submit a prompt template invocation `/greet "Pike World"`.
  //    Expect a cache-monotonic RuntimeContextDeltaRecord (keeping the Turn 1
  //    SessionGenesisRecord untouched!) AND expanded user prompt text.
  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{pike::session::SubmitPrompt{
                  .prompt = R"(/greet "Pike World")"}})
              .has_value());
  {
    const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
    REQUIRE(snap.records.size() == 8);  // 5 + runtime delta + user + assistant
    const auto* genesis = std::get_if<pike::session::SessionGenesisRecord>(
        &snap.records[0].record);
    REQUIRE(genesis != nullptr);
    CHECK(genesis->frozen_system_prompt.find("workspace context v1") !=
          std::string::npos);

    const auto* rt_delta =
        std::get_if<pike::session::RuntimeContextDeltaRecord>(
            &snap.records[5].record);
    REQUIRE(rt_delta != nullptr);
    CHECK(rt_delta->kind == "resources_reload");
    CHECK(rt_delta->content.find("workspace context v2") != std::string::npos);
    CHECK(rt_delta->content.find("proj-skill") != std::string::npos);
    CHECK(rt_delta->content.find("project append v1") != std::string::npos);

    const auto* user_rec =
        std::get_if<pike::session::UserPromptRecord>(&snap.records[6].record);
    REQUIRE(user_rec != nullptr);
    CHECK(user_rec->text == "Hello Pike World from pike!");
  }

  // 5. Submit a `/skill:proj-skill` invocation and verify on-demand expansion.
  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{pike::session::SubmitPrompt{
                  .prompt = "/skill:proj-skill run checks"}})
              .has_value());
  {
    const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
    REQUIRE(snap.records.size() == 10);  // no system delta + user + assistant
    const auto* user_rec =
        std::get_if<pike::session::UserPromptRecord>(&snap.records[8].record);
    REQUIRE(user_rec != nullptr);
    CHECK(user_rec->text.find("<skill name=\"proj-skill\"") !=
          std::string::npos);
    CHECK(user_rec->text.find("Skill instructions body.") != std::string::npos);
    CHECK(user_rec->text.find("run checks") != std::string::npos);
  }
}

TEST_CASE(
    "FrontendRuntime: /trust overrides --no-approve and ReadModel replay "
    "stays exact when /reload updates defaultThinkingLevel") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace = dir.Path() + "/workspace";

  auto write_path = [](const std::string& p, std::string_view content) {
    const std::string mk =
        "mkdir -p '" + p.substr(0, p.find_last_of('/')) + "'";
    REQUIRE(std::system(mk.c_str()) == 0);
    REQUIRE(WriteFile(p, content));
  };

  write_path(workspace + "/.pike/config.json",
             R"({"default_thinking":"high"})");
  write_path(workspace + "/.pike/prompts/p.md", "trusted prompt");

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", workspace};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_home{"HOME", dir.Path() + "/home"};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_session_dir{"PIKE_SESSION_DIR", dir.Path() + "/sessions"};

  // Open with CLI `--no-approve` (`project_trust_override = false`).
  pike::config::ResourceLoaderOptions res_opts;
  res_opts.project_trust_override = false;
  auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
      .session = pike::session::SessionOpenSpec::New(),
      .resources = res_opts,
  });
  REQUIRE(runtime.has_value());

  const pike::session::ReadModelBase initial_base =
      (*runtime)->Session().Snapshot();
  CHECK_FALSE(initial_base.resources.project_trusted);
  CHECK(initial_base.resources.prompt_templates.empty());
  CHECK(initial_base.thinking_level == "off");

  std::vector<pike::session::ReadModelPatch> patches;
  auto sub = (*runtime)->Session().Subscribe(
      initial_base.revision,
      [&patches](const pike::session::ReadModelEvent& ev) {
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&ev)) {
          patches.push_back(*patch);
        }
      });
  (void)sub.Drain();

  // Explicit durable `/trust approve` clears the CLI `--no-approve` override
  // and unlocks `.pike/settings.json` (updating defaultThinkingLevel to "high")
  // and `.pike/prompts/p.md`.
  REQUIRE(
      (*runtime)
          ->Session()
          .Submit(pike::session::SessionCommand{pike::session::SetProjectTrust{
              .action = pike::session::ProjectTrustAction::kTrust}})
          .has_value());

  const pike::session::ReadModelBase live = (*runtime)->Session().Snapshot();
  CHECK(live.resources.project_trusted);
  CHECK(live.resources.prompt_templates.size() == 1);
  CHECK(live.thinking_level == "high");

  // Replaying collected patches onto initial_base must match live Snapshot()
  // exactly (zero ReadModel drift).
  const auto replayed =
      pike::session::ApplyReadModelPatches(initial_base, patches);
  REQUIRE(replayed.has_value());
  CHECK(*replayed == live);
}

TEST_CASE(
    "FrontendRuntime: tool flags, --no-mcp, /mcp SessionCommand, and pike mcp "
    "CLI subcommands") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace = dir.Path() + "/workspace";
  REQUIRE(std::system(
              ("mkdir -p '" + agent_dir + "' '" + workspace + "'").c_str()) ==
          0);

  // 1. Test `pike mcp add / list / remove` CLI subcommands.
  {
    std::string out;
    std::string err;
    const std::vector<std::string_view> add_args{
        "add",           "demo",     "--exposure", "deferred",
        "--description", "Demo MCP", "--",         PIKE_FAKE_MCP_SERVER_BIN,
        "normal"};
    CHECK(pike::cli::RunMcpCommand(add_args, workspace, agent_dir, &out,
                                   &err) == 0);
    CHECK(out.find("Added MCP server 'demo'") != std::string::npos);

    out.clear();
    err.clear();
    const std::vector<std::string_view> list_args{"list"};
    CHECK(pike::cli::RunMcpCommand(list_args, workspace, agent_dir, &out,
                                   &err) == 0);
    CHECK(out.find("demo") != std::string::npos);
    CHECK(out.find("exposure=deferred") != std::string::npos);
  }

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", workspace};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  // 2. --no-mcp skips MCP startup completely; --tools selects exact tools.
  {
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.tools.tools = {"read,grep"};
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());
    CHECK((*rt)->McpToolCount() == 0);
    CHECK((*rt)->ActiveToolNames() == std::vector<std::string>{"read", "grep"});
  }

  // 3. Normal startup connects `demo`, auto-activates `tool_search`, and
  //    supports `/mcp` SessionCommand (`kStatus`, `kSetExposure`, `kDisable`,
  //    `kEnable`).
  {
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());
    CHECK((*rt)->McpToolCount() == 2);
    const auto active = (*rt)->ActiveToolNames();
    CHECK(std::find(active.begin(), active.end(), "tool_search") !=
          active.end());

    // /mcp status
    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kStatus}})
                .has_value());
    auto snap = (*rt)->Session().Snapshot();
    REQUIRE(snap.mcp_servers.size() == 1);
    CHECK(snap.mcp_servers[0].name == "demo");
    CHECK(snap.mcp_servers[0].state == "connected");
    CHECK(snap.mcp_servers[0].exposure == "deferred");

    // /mcp exposure demo direct
    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kSetExposure,
                    .server = "demo",
                    .exposure = "direct"}})
                .has_value());
    snap = (*rt)->Session().Snapshot();
    CHECK(snap.mcp_servers[0].exposure == "direct");

    // /mcp disable demo
    REQUIRE((*rt)
                ->Session()
                .Submit(pike::session::SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kDisable,
                    .server = "demo"}})
                .has_value());
    CHECK((*rt)->McpToolCount() == 0);
    CHECK((*rt)->Session().Snapshot().mcp_servers[0].state == "disabled");
  }

  // 4. `pike mcp remove demo` removes server cleanly.
  {
    std::string out;
    std::string err;
    const std::vector<std::string_view> rm_args{"remove", "demo"};
    CHECK(pike::cli::RunMcpCommand(rm_args, workspace, agent_dir, &out, &err) ==
          0);
    CHECK(out.find("Removed MCP server 'demo'") != std::string::npos);
  }
}

TEST_CASE(
    "FrontendRuntime: async_mcp_startup returns immediately, delivers MCP "
    "tools/state once ready, and handles early shutdown and /reload "
    "cancellation") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string mcp_path = dir.Path() + "/mcp.json";

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", mcp_path};

  SUBCASE("gated MCP server completes asynchronously and updates ReadModel") {
    const std::string gate_path = dir.Path() + "/mcp-init.gate";
    const std::string mcp_json =
        std::string{R"({"mcp_servers":{"demo":{"command":")"} +
        PIKE_FAKE_MCP_SERVER_BIN + R"(","args":["gate-init",")" + gate_path +
        R"("],"exposure":"deferred"}}})";
    REQUIRE(WriteFile(mcp_path, mcp_json));

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.async_mcp_startup = true;

    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());
    CHECK((*runtime)->McpStartupPending());
    CHECK((*runtime)->McpToolCount() == 0);
    CHECK((*runtime)->Session().Snapshot().mcp_servers.empty());

    // Server-specific /mcp actions fail cleanly while startup is pending.
    pike::OpId pending_err_op = (*runtime)->Loop().CreateOp();
    std::string pending_status;
    auto err_sub = (*runtime)->Session().Subscribe(
        0, [&](const pike::session::ReadModelEvent& ev) {
          if (const auto* patch =
                  std::get_if<pike::session::ReadModelPatch>(&ev)) {
            if (const auto* mcp = std::get_if<pike::session::McpStateUpdated>(
                    &patch->payload)) {
              pending_status = mcp->status_message;
              (*runtime)->Loop().Complete(pending_err_op);
            }
          }
        });
    (void)err_sub.Drain();
    REQUIRE((*runtime)
                ->Session()
                .Submit(pike::session::SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kDisable,
                    .server = "demo",
                }})
                .has_value());
    REQUIRE((*runtime)
                ->Loop()
                .RunUntil(pending_err_op,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    CHECK(pending_status.find("still starting up") != std::string::npos);
    CHECK((*runtime)->McpStartupPending());
    err_sub.Reset();

    pike::OpId ready_op = (*runtime)->Loop().CreateOp();
    bool saw_mcp_update = false;
    auto sub = (*runtime)->Session().Subscribe(
        0, [&](const pike::session::ReadModelEvent& ev) {
          if (const auto* patch =
                  std::get_if<pike::session::ReadModelPatch>(&ev)) {
            if (std::holds_alternative<pike::session::McpStateUpdated>(
                    patch->payload)) {
              saw_mcp_update = true;
              (*runtime)->Loop().Complete(ready_op);
            }
          }
        });
    (void)sub.Drain();

    // Release the gated fake server deterministically (no wall-clock race).
    REQUIRE(WriteFile(gate_path, "go\n"));
    REQUIRE((*runtime)
                ->Loop()
                .RunUntil(ready_op,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    CHECK(saw_mcp_update);
    CHECK_FALSE((*runtime)->McpStartupPending());
    CHECK((*runtime)->McpToolCount() == 2);

    const auto active = (*runtime)->ActiveToolNames();
    CHECK(std::find(active.begin(), active.end(), "tool_search") !=
          active.end());

    const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
    REQUIRE(snap.mcp_servers.size() == 1);
    CHECK(snap.mcp_servers[0].name == "demo");
    CHECK(snap.mcp_servers[0].state == "connected");
    CHECK(snap.mcp_servers[0].tool_count == 2);

    // Subsequent prompt commits a SessionGenesisRecord including MCP Servers.
    REQUIRE((*runtime)
                ->Session()
                .Submit(pike::session::SessionCommand{
                    pike::session::SubmitPrompt{.prompt = "hello"}})
                .has_value());
    const auto after_turn = (*runtime)->Session().Snapshot();
    bool saw_mcp_section = false;
    for (const auto& rec : after_turn.records) {
      if (const auto* gen =
              std::get_if<pike::session::SessionGenesisRecord>(&rec.record)) {
        if (gen->frozen_system_prompt.find("MCP Servers:") !=
                std::string::npos &&
            gen->frozen_system_prompt.find("demo") != std::string::npos) {
          saw_mcp_section = true;
        }
      }
    }
    CHECK(saw_mcp_section);
  }

  SUBCASE("early close and destruction cancels hanging MCP startup cleanly") {
    const std::string mcp_json =
        std::string{R"({"mcp_servers":{"hang":{"command":")"} +
        PIKE_FAKE_MCP_SERVER_BIN +
        R"(","args":["slow-init"],"exposure":"direct"}}})";
    REQUIRE(WriteFile(mcp_path, mcp_json));

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.async_mcp_startup = true;

    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());
    CHECK((*runtime)->McpStartupPending());

    REQUIRE((*runtime)
                ->Session()
                .Submit(pike::session::SessionCommand{
                    pike::session::CloseSession{}})
                .has_value());
    runtime->reset();
  }

  SUBCASE("/reload cancels pending async MCP startup and loads new config") {
    const std::string slow_json =
        std::string{R"({"mcp_servers":{"hang":{"command":")"} +
        PIKE_FAKE_MCP_SERVER_BIN +
        R"(","args":["slow-init"],"exposure":"direct"}}})";
    REQUIRE(WriteFile(mcp_path, slow_json));

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.async_mcp_startup = true;
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());
    CHECK((*runtime)->McpStartupPending());

    const std::string fast_json =
        std::string{R"({"mcp_servers":{"fast":{"command":")"} +
        PIKE_FAKE_MCP_SERVER_BIN +
        R"(","args":["normal"],"exposure":"direct"}}})";
    REQUIRE(WriteFile(mcp_path, fast_json));

    pike::OpId reload_op = (*runtime)->Loop().CreateOp();
    auto sub = (*runtime)->Session().Subscribe(
        0, [&](const pike::session::ReadModelEvent& ev) {
          if (const auto* patch =
                  std::get_if<pike::session::ReadModelPatch>(&ev)) {
            if (std::holds_alternative<pike::session::ResourcesReloaded>(
                    patch->payload)) {
              (*runtime)->Loop().Complete(reload_op);
            }
          }
        });
    (void)sub.Drain();

    REQUIRE((*runtime)
                ->Session()
                .Submit(pike::session::SessionCommand{
                    pike::session::ReloadResources{}})
                .has_value());
    if ((*runtime)->Session().HasActiveWork()) {
      REQUIRE((*runtime)
                  ->Loop()
                  .RunUntil(reload_op,
                            pike::EventLoop::Now() + std::chrono::seconds{5})
                  .has_value());
    } else {
      (*runtime)->Loop().Complete(reload_op);
    }

    CHECK_FALSE((*runtime)->McpStartupPending());
    CHECK((*runtime)->McpToolCount() == 2);
    const auto snap = (*runtime)->Session().Snapshot();
    REQUIRE(snap.mcp_servers.size() == 1);
    CHECK(snap.mcp_servers[0].name == "fast");
    CHECK(snap.mcp_servers[0].state == "connected");
  }
}

TEST_CASE(
    "FrontendRuntime: discovered ModelCatalog startup, credential store, "
    "disk cache, exec readiness, and in-place ReloadProviders") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string data_dir = dir.Path() + "/data";
  const std::string state_dir = dir.Path() + "/state";
  REQUIRE(std::system(("mkdir -p '" + agent_dir + "' '" + data_dir + "' '" +
                       state_dir + "'")
                          .c_str()) == 0);

  ScopedEnv clear_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv clear_or{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv env_provider{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv env_model{"PIKE_MODEL", std::nullopt};
  ScopedEnv env_offline{"PIKE_OFFLINE", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_data{"PIKE_DATA_DIR", data_dir};
  ScopedEnv env_state{"PIKE_STATE_DIR", state_dir};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  SUBCASE(
      "zero ready providers opens cleanly for interactive use with empty "
      "catalog, while prepare_exec_catalog fails with actionable hint") {
    FrontendRuntime::Options tui_opts;
    tui_opts.session = pike::session::SessionOpenSpec::InMemory();
    tui_opts.tools.no_mcp = true;
    auto tui_rt = FrontendRuntime::Open(std::move(tui_opts));
    REQUIRE(tui_rt.has_value());
    CHECK((*tui_rt)->AvailableModels().empty());
    CHECK((*tui_rt)->ActiveModel().empty());
    CHECK((*tui_rt)->ProviderName().empty());
    const auto statuses = (*tui_rt)->ProviderStatuses();
    REQUIRE(statuses.size() == 4);
    for (const auto& st : statuses) {
      CHECK(st.is_preset);
      CHECK(!st.ready);
    }

    FrontendRuntime::Options exec_opts;
    exec_opts.session = pike::session::SessionOpenSpec::InMemory();
    exec_opts.tools.no_mcp = true;
    exec_opts.prepare_exec_catalog = true;
    auto exec_rt = FrontendRuntime::Open(std::move(exec_opts));
    REQUIRE(!exec_rt.has_value());
    CHECK(exec_rt.error().message.find("pike provider add") !=
          std::string::npos);
  }

  SUBCASE(
      "loads ProviderCredentialStore, declared models, and disk cache in 0ms "
      "and fails closed on permissive credential store permissions") {
    REQUIRE(WriteFile(agent_dir + "/config.json", R"({
      "providers": {
        "anthropic": {
          "protocol": "anthropic_messages",
          "models": [
            {
              "id": "custom-sonnet",
              "name": "Custom Sonnet",
              "context_window": 250000,
              "max_output_tokens": 32000,
              "input_modalities": ["text", "image"],
              "reasoning_levels": ["low", "high", "xhigh"],
              "pricing": {
                "input_per_million": 2.0,
                "output_per_million": 10.0,
                "cache_read_per_million": 0.2,
                "cache_write_per_million": 2.5
              }
            }
          ]
        },
        "local_vllm": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:8000/v1"
        }
      }
    })"));

    const pike::config::ProviderCredentialStore cred_store{data_dir};
    REQUIRE(cred_store.Set("anthropic", "sk-ant-stored-123").has_value());

    REQUIRE(WriteFile(pike::config::ModelCatalogCachePath(state_dir), R"({
      "version": 1,
      "providers": {
        "local_vllm": {
          "endpoint_url": "http://127.0.0.1:8000/v1/models",
          "fetched_at_unix_sec": 4102444800,
          "etag": "\"v1\"",
          "models": [
            {
              "id": "qwen-coder",
              "name": "Qwen Coder",
              "context_window": 65536,
              "max_output_tokens": 8192
            }
          ]
        }
      }
    })"));

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.offline = true;
    opts.model_scope_patterns = {"anthropic/*"};
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());

    // Ready models include declared anthropic model + cached local_vllm model,
    // and exclude uncredentialed openai/gemini/openrouter presets.
    REQUIRE((*runtime)->AvailableModels().size() == 2);
    for (const auto& m : (*runtime)->AvailableModels()) {
      CHECK(m.provider != "openai");
      CHECK(m.provider != "gemini");
      CHECK(m.provider != "openrouter");
    }
    CHECK((*runtime)->ActiveModel() == "anthropic/custom-sonnet");
    CHECK((*runtime)->ProviderName() == "anthropic");
    REQUIRE((*runtime)->CurrentModelInfo().has_value());
    CHECK((*runtime)->CurrentModelInfo()->context_window == 250000);
    CHECK((*runtime)->CurrentModelInfo()->provenance ==
          pike::ai::MetadataProvenance::kDeclared);
    REQUIRE((*runtime)->CurrentModelInfo()->pricing.has_value());
    CHECK((*runtime)->CurrentModelInfo()->pricing->input_per_million ==
          doctest::Approx(2.0));

    REQUIRE((*runtime)->SwitchModel("local_vllm/qwen-coder").has_value());
    CHECK((*runtime)->ProviderName() == "local_vllm");
    REQUIRE((*runtime)->CurrentModelInfo().has_value());
    CHECK((*runtime)->CurrentModelInfo()->context_window == 65536);
    CHECK((*runtime)->CurrentModelInfo()->provenance ==
          pike::ai::MetadataProvenance::kCached);
    CHECK_FALSE((*runtime)->SwitchModel("missing_prov/foo").has_value());

    // Permissive mode 0644 on provider-credentials.json fails closed with
    // exact chmod 600 recovery command.
    REQUIRE(::chmod(cred_store.path().c_str(), 0644) == 0);
    FrontendRuntime::Options bad_opts;
    bad_opts.session = pike::session::SessionOpenSpec::InMemory();
    bad_opts.tools.no_mcp = true;
    auto failed = FrontendRuntime::Open(std::move(bad_opts));
    REQUIRE(!failed.has_value());
    CHECK(failed.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(failed.error().message.find("chmod 600") != std::string::npos);
    REQUIRE(::chmod(cred_store.path().c_str(), 0600) == 0);
  }

  SUBCASE(
      "EnsureExecCatalogReady handles cold probe, warm fresh cache, warm stale "
      "async ETag revalidation, offline mode, and in-place ReloadProviders") {
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.catalog_cache_ttl = std::chrono::seconds{600};
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());
    CHECK((*runtime)->AvailableModels().empty());

    int models_requests = 0;
    std::string last_if_none_match;
    bool return_304 = false;
    bool delay_probe = false;
    pike::testing::LoopbackHttpServer server{
        (*runtime)->Loop(),
        [&](std::string_view req) -> pike::testing::HttpResponseScript {
          ++models_requests;
          last_if_none_match.clear();
          const std::string lower_hdr_key = "if-none-match:";
          std::string req_str{req};
          std::string req_lower = req_str;
          std::transform(req_lower.begin(), req_lower.end(), req_lower.begin(),
                         [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                         });
          if (const auto pos = req_lower.find(lower_hdr_key);
              pos != std::string::npos) {
            const auto line_end = req_str.find("\r\n", pos);
            last_if_none_match =
                req_str.substr(pos + lower_hdr_key.size(),
                               line_end - (pos + lower_hdr_key.size()));
          }
          if (delay_probe) {
            return pike::testing::HttpResponseScript{
                .status = 200,
                .headers = {{"Content-Type", "application/json"}},
                .chunks = {R"({"data":[{"id":"slow-model"}]})"},
                .chunk_delays_ms = {800},
            };
          }
          if (return_304) {
            return pike::testing::HttpResponseScript{
                .status = 304,
                .status_text = "Not Modified",
                .headers = {{"ETag", "\"etag-1\""}},
            };
          }
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"etag-1\""}},
              .chunks = {R"({
                "data": [
                  {
                    "id": "live-coder",
                    "name": "Live Coder",
                    "context_window": 131072,
                    "max_output_tokens": 16384
                  }
                ]
              })"},
          };
        }};
    REQUIRE(server.ok());

    // Add a loopback gateway route to config.json and hot-reload in place.
    REQUIRE(WriteFile(
        agent_dir + "/config.json",
        "{\"providers\":{\"gw\":{\"protocol\":\"openai_chat_completions\","
        "\"base_url\":\"" +
            server.BaseUrl() + "/v1\"}}}"));
    REQUIRE((*runtime)->ReloadProviders().has_value());
    CHECK((*runtime)->AvailableModels().empty());  // No cache yet.

    // 1. Cold probe discovers models within bounded timeout and persists cache.
    REQUIRE((*runtime)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{1500})
                .has_value());
    CHECK(models_requests == 1);
    REQUIRE((*runtime)->AvailableModels().size() == 1);
    CHECK((*runtime)->AvailableModels()[0].id == "live-coder");
    CHECK((*runtime)->ActiveModel() == "gw/live-coder");

    // 2. Warm fresh cache performs zero HTTP requests.
    REQUIRE((*runtime)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{1500})
                .has_value());
    CHECK(models_requests == 1);

    // 3. Stale cache starts immediately and kicks off non-blocking background
    // If-None-Match (304) revalidation on the EventLoop.
    REQUIRE(WriteFile(
        pike::config::ModelCatalogCachePath(state_dir),
        "{\"version\":1,\"providers\":{\"gw\":{\"endpoint_url\":\"" +
            server.BaseUrl() +
            "/v1/"
            "models\",\"fetched_at_unix_sec\":1000,\"etag\":\"\\\"etag-1\\\""
            "\",\"models\":[{\"id\":\"live-coder\",\"context_window\":131072}]"
            "}}}"));
    REQUIRE((*runtime)->ReloadProviders().has_value());
    return_304 = true;
    REQUIRE((*runtime)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{1500})
                .has_value());
    // Pump loop briefly so the non-blocking background 304 finishes.
    const pike::OpId settle_op = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        std::chrono::milliseconds{250},
        [&loop = (*runtime)->Loop(), settle_op]() {
          loop.Complete(settle_op);
        });
    REQUIRE((*runtime)
                ->Loop()
                .RunUntil(settle_op,
                          pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    CHECK(models_requests == 2);
    CHECK(last_if_none_match.find("\"etag-1\"") != std::string::npos);

    // 4. Cold probe timeout degrades gracefully with a startup diagnostic.
    return_304 = false;
    delay_probe = true;
    REQUIRE(std::remove(
                pike::config::ModelCatalogCachePath(state_dir).c_str()) == 0);
    REQUIRE((*runtime)->ReloadProviders().has_value());
    const std::size_t diags_before = (*runtime)->StartupDiagnostics().size();
    REQUIRE((*runtime)
                ->EnsureExecCatalogReady(std::chrono::milliseconds{100})
                .has_value());
    CHECK((*runtime)->StartupDiagnostics().size() > diags_before);
  }

  SUBCASE("MockAdapter refresh is a deterministic synchronous no-op") {
    ScopedEnv mock_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv mock_models{
        "PIKE_MOCK_MODELS",
        std::string{R"([{"id":"mock/a","provider":"mock"}])"}};
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());

    std::optional<pike::Result<std::size_t>> refresh_res;
    pike::AsyncOp op =
        (*runtime)->RefreshModels([&refresh_res](pike::Result<std::size_t> r) {
          refresh_res = std::move(r);
        });
    REQUIRE(refresh_res.has_value());
    REQUIRE(refresh_res->has_value());
    CHECK(**refresh_res == 1);
    CHECK((*runtime)->ModelIds() == std::vector<std::string>{"mock/a"});
    (void)op;
  }

  SUBCASE(
      "declared reasoning_levels: [] in config.json overrides cached and "
      "heuristic reasoning levels") {
    REQUIRE(WriteFile(agent_dir + "/config.json", R"({
      "default_model": "local_gw/claude-sonnet-4-5",
      "providers": {
        "local_gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:8000/v1",
          "models": [
            {
              "id": "claude-sonnet-4-5",
              "reasoning_levels": []
            }
          ]
        }
      }
    })"));
    REQUIRE(WriteFile(pike::config::ModelCatalogCachePath(state_dir), R"({
      "version": 1,
      "providers": {
        "local_gw": {
          "endpoint_url": "http://127.0.0.1:8000/v1/models",
          "fetched_at_unix_sec": 4102444800,
          "models": [
            {
              "id": "claude-sonnet-4-5",
              "has_explicit_reasoning": true,
              "reasoning_levels": ["low", "medium", "high"],
              "context_window": 200000
            }
          ]
        }
      }
    })"));

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.offline = true;
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());

    const auto info = (*runtime)->CurrentModelInfo();
    REQUIRE(info.has_value());
    CHECK(info->id == "claude-sonnet-4-5");
    CHECK(info->reasoning_levels.empty());
    CHECK(info->reasoning_provenance ==
          pike::ai::MetadataProvenance::kDeclared);
    CHECK((*runtime)->AvailableThinkingLevels() ==
          std::vector<pike::ai::ThinkingLevel>{pike::ai::ThinkingLevel::kOff});
  }

  SUBCASE(
      "ReloadProviders propagates updated context_window to active session "
      "compaction diagnostics and clears stale model when last provider is "
      "removed") {
    REQUIRE(WriteFile(agent_dir + "/config.json", R"({
      "default_model": "local_gw/opaque-model",
      "providers": {
        "local_gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:8000/v1",
          "models": [
            {
              "id": "opaque-model"
            }
          ]
        }
      }
    })"));

    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.offline = true;
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());

    auto has_compaction_warning = [](const pike::session::ReadModelBase& snap) {
      for (const auto& d : snap.resources.diagnostics) {
        if (d.scope == "compaction") {
          return true;
        }
      }
      return false;
    };

    CHECK((*runtime)->ActiveModel() == "local_gw/opaque-model");
    CHECK((*runtime)->Session().Snapshot().model == "local_gw/opaque-model");
    CHECK(has_compaction_warning((*runtime)->Session().Snapshot()));

    // Update config.json to declare context_window and hot-reload in place.
    REQUIRE(WriteFile(agent_dir + "/config.json", R"({
      "default_model": "local_gw/opaque-model",
      "providers": {
        "local_gw": {
          "protocol": "openai_chat_completions",
          "base_url": "http://127.0.0.1:8000/v1",
          "models": [
            {
              "id": "opaque-model",
              "context_window": 131072
            }
          ]
        }
      }
    })"));
    REQUIRE((*runtime)->ReloadProviders().has_value());
    REQUIRE((*runtime)->CurrentModelInfo().has_value());
    CHECK((*runtime)->CurrentModelInfo()->context_window == 131072);
    CHECK_FALSE(has_compaction_warning((*runtime)->Session().Snapshot()));

    // Remove the last ready provider and hot-reload -> active model/provider
    // must be cleared across FrontendRuntime and ReadModel.
    REQUIRE(WriteFile(agent_dir + "/config.json", R"({})"));
    REQUIRE((*runtime)->ReloadProviders().has_value());
    CHECK((*runtime)->AvailableModels().empty());
    CHECK((*runtime)->ActiveModel().empty());
    CHECK((*runtime)->ProviderName().empty());
    CHECK((*runtime)->Session().Snapshot().model.empty());
    CHECK((*runtime)->Session().Snapshot().provider.empty());
  }
}

TEST_CASE(
    "FrontendRuntime: Project Trust does not carry across directories when "
    "resources.cwd differs from session.cwd") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string trusted_ws = dir.Path() + "/trusted";
  const std::string untrusted_ws = dir.Path() + "/untrusted";
  REQUIRE(std::system(("mkdir -p '" + agent_dir + "' '" + trusted_ws +
                       "/.pike' '" + untrusted_ws + "/.pike'")
                          .c_str()) == 0);

  const std::string mcp_json =
      std::string{R"({"mcp_servers":{"demo":{"command":")"} +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["normal"],"exposure":"direct"}}})";
  REQUIRE(WriteFile(untrusted_ws + "/.pike/mcp.json", mcp_json));

  const pike::config::ProjectTrustStore trust_store{agent_dir};
  REQUIRE(trust_store.Set(trusted_ws, pike::config::TrustDecision::kTrusted)
              .has_value());

  ScopedEnv env_provider{"PIKE_PROVIDER", "mock"};
  ScopedEnv env_cfg{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_data{"PIKE_DATA_DIR", dir.Path() + "/data"};
  ScopedEnv env_state{"PIKE_STATE_DIR", dir.Path() + "/state"};

  FrontendRuntime::Options opts;
  opts.session = pike::session::SessionOpenSpec::InMemory();
  opts.session.cwd = untrusted_ws;
  opts.resources.cwd = trusted_ws;
  opts.resources.config_dir = agent_dir;
  opts.offline = true;

  auto runtime = FrontendRuntime::Open(std::move(opts));
  REQUIRE(runtime.has_value());
  CHECK_FALSE((*runtime)->Session().Snapshot().resources.project_trusted);
  CHECK((*runtime)->McpToolCount() == 0);
  CHECK((*runtime)->Session().Snapshot().mcp_servers.empty());
}

TEST_CASE("McpCommand: add/list/remove/logout parity flags and JSON output") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace = dir.Path() + "/workspace";
  ScopedEnv env_data{"PIKE_DATA_DIR", dir.Path() + "/data"};
  REQUIRE(std::system(
              ("mkdir -p '" + agent_dir + "' '" + workspace + "'").c_str()) ==
          0);
  auto run_mcp = [&](std::vector<std::string_view> args, std::string* out,
                     std::string* err) {
    return pike::cli::RunMcpCommand(args, workspace, agent_dir, out, err);
  };

  // 1. Empty `list --json` and `help` exit cleanly with valid JSON/usage.
  {
    std::string out;
    std::string err;
    CHECK(run_mcp({"list", "--json"}, &out, &err) == 0);
    glz::generic doc{};
    REQUIRE(!glz::read_json(doc, out));
    CHECK(doc["servers"].get_array().empty());

    out.clear();
    err.clear();
    CHECK(run_mcp({"help"}, &out, &err) == 0);
    CHECK(out.find("--bearer-token-env-var") != std::string::npos);
  }

  // 2. `add` with `-l` / `--url` / `--header KEY=VALUE` /
  // `--bearer-token-env-var` / `--oauth-*` writes .pike/mcp.json.
  {
    std::string out;
    std::string err;
    CHECK(run_mcp({"add",
                   "remote_oauth",
                   "-l",
                   "--url",
                   "https://mcp.example.com/mcp",
                   "--header",
                   "X-Alpha=one=two",
                   "--header",
                   "X-Beta: three",
                   "--bearer-token-env-var",
                   "MCP_API_TOKEN",
                   "--oauth-client-id",
                   "cid-1",
                   "--oauth-client-secret",
                   "sec-1",
                   "--oauth-callback-port",
                   "8765",
                   "--oauth-client-name",
                   "PikeClient",
                   "--oauth-client-registration",
                   "dcr",
                   "--description",
                   "OAuth remote"},
                  &out, &err) == 0);
    const std::string proj_cfg_path = workspace + "/.pike/mcp.json";
    std::ifstream ifs(proj_cfg_path);
    REQUIRE(ifs.good());
    std::ostringstream ss;
    ss << ifs.rdbuf();
    glz::generic cfg_doc{};
    REQUIRE(!glz::read_json(cfg_doc, ss.str()));
    const auto& srv = cfg_doc["mcp_servers"]["remote_oauth"];
    CHECK(srv["type"].get_string() == "http");
    CHECK(srv["url"].get_string() == "https://mcp.example.com/mcp");
    CHECK(srv["headers"]["X-Alpha"].get_string() == "one=two");
    CHECK(srv["headers"]["X-Beta"].get_string() == "three");
    CHECK(srv["headers"]["Authorization"].get_string() ==
          "Bearer ${MCP_API_TOKEN}");
    CHECK(srv["oauth"]["client_id"].get_string() == "cid-1");
    CHECK(srv["oauth"]["client_secret"].get_string() == "sec-1");
    CHECK(srv["oauth"]["callback_port"].get_number() == 8765);
    CHECK(srv["oauth"]["client_name"].get_string() == "PikeClient");
    CHECK(srv["oauth"]["client_registration"].get_string() == "dcr");

    // Clean up project entry before `list --json` (since DecodeOAuthWire
    // requires authorization_endpoint/token_endpoint for runtime loading).
    out.clear();
    err.clear();
    CHECK(run_mcp({"remove", "-l", "remote_oauth"}, &out, &err) == 0);
  }

  // 3. `list --json` reports enabled/disabled HTTP + stdio servers and scopes;
  // `logout` & `remove` honor `--local` / `-l`.
  {
    std::string out;
    std::string err;
    CHECK(run_mcp({"add", "local_http", "--local", "--url",
                   "https://local.example/mcp", "--header", "X-Key=val"},
                  &out, &err) == 0);
    CHECK(run_mcp({"add", "user_http", "https://user.example/mcp"}, &out,
                  &err) == 0);
    CHECK(run_mcp({"add", "user_stdio", "--disabled", "--", "/bin/echo", "hi"},
                  &out, &err) == 0);

    out.clear();
    err.clear();
    CHECK(run_mcp({"list", "--json"}, &out, &err) == 0);
    glz::generic doc{};
    REQUIRE(!glz::read_json(doc, out));
    const auto& servers = doc["servers"].get_array();
    REQUIRE(servers.size() == 3);

    bool saw_local_http = false;
    bool saw_user_stdio = false;
    for (const auto& s : servers) {
      if (s["name"].get_string() == "local_http") {
        saw_local_http = true;
        CHECK(s["scope"].get_string() == "project");
        CHECK(s["transport"].get_string() == "http");
        CHECK(s["enabled"].get_boolean() == true);
        CHECK(s["state"].get_string() == "configured");
        CHECK(s["url"].get_string() == "https://local.example/mcp");
      } else if (s["name"].get_string() == "user_stdio") {
        saw_user_stdio = true;
        CHECK(s["scope"].get_string() == "user");
        CHECK(s["transport"].get_string() == "stdio");
        CHECK(s["enabled"].get_boolean() == false);
        CHECK(s["state"].get_string() == "disabled");
        CHECK(s["command"].get_string() == "/bin/echo");
        REQUIRE(s["args"].get_array().size() == 1);
        CHECK(s["args"].get_array()[0].get_string() == "hi");
      }
    }
    CHECK(saw_local_http);
    CHECK(saw_user_stdio);

    out.clear();
    err.clear();
    CHECK(run_mcp({"logout", "local_http", "-l"}, &out, &err) == 0);
    CHECK(run_mcp({"logout", "user_http", "-l"}, &out, &err) == 1);
    CHECK(err.find("not defined in local .pike/mcp.json") != std::string::npos);

    out.clear();
    err.clear();
    CHECK(run_mcp({"remove", "--local", "local_http"}, &out, &err) == 0);
  }

  // 4. Flag validation errors return exit code 2.
  const std::vector<std::vector<std::string_view>> invalid_calls{
      {"list", "--bogus"},
      {"add", "s", "--url", "https://x.test/mcp", "--oauth-callback-port", "0"},
      {"add", "s", "--url", "https://x.test/mcp", "--oauth-callback-port",
       "70000"},
      {"add", "s", "--url", "https://x.test/mcp", "--oauth-client-registration",
       "bogus"},
      {"add", "s", "--url", "https://x.test/mcp", "--bearer-token-env-var",
       "1BAD"},
      {"add", "s", "--url", "https://x.test/mcp", "https://other.test/mcp"},
      {"add", "s", "--transport", "stdio", "--url", "https://x.test/mcp"},
      {"add", "s", "--header", "A=B", "--", "/bin/true"},
      {"add", "s", "--oauth-client-id", "c1", "--", "/bin/true"},
      {"add", "s", "--env", "K=V", "--url", "https://x.test/mcp"},
  };
  for (const auto& args : invalid_calls) {
    std::string out;
    std::string err;
    CHECK(pike::cli::RunMcpCommand(args, workspace, agent_dir, &out, &err) ==
          2);
  }
}

TEST_CASE("McpCommand: login enforces -l local scope and --timeout deadline") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace = dir.Path() + "/workspace";
  REQUIRE(std::system(("mkdir -p '" + agent_dir + "' '" + workspace + "/.pike'")
                          .c_str()) == 0);
  auto run_mcp = [&](std::vector<std::string_view> args, std::string* out,
                     std::string* err) {
    return pike::cli::RunMcpCommand(args, workspace, agent_dir, out, err);
  };

  auto write_text = [](const std::string& p, const std::string& body) {
    std::ofstream ofs(p);
    REQUIRE(ofs.good());
    ofs << body;
    REQUIRE(ofs.good());
  };
  write_text(agent_dir + "/mcp.json", R"({
    "mcp_servers": {
      "user_oauth": {
        "type": "http",
        "url": "https://user.example/mcp",
        "oauth": {
          "client_id": "u-cid",
          "authorization_endpoint": "https://user.example/authorize",
          "token_endpoint": "https://user.example/token"
        }
      }
    }
  })");
  write_text(workspace + "/.pike/mcp.json", R"({
    "mcp_servers": {
      "proj_oauth": {
        "type": "http",
        "url": "http://127.0.0.1:1/mcp",
        "oauth": {
          "client_id": "p-cid",
          "authorization_endpoint": "http://127.0.0.1:1/authorize",
          "token_endpoint": "http://127.0.0.1:1/token"
        }
      }
    }
  })");

  std::string out;
  std::string err;
  CHECK(run_mcp({"login", "user_oauth", "-l"}, &out, &err) == 1);
  CHECK(err.find("not defined in local .pike/mcp.json") != std::string::npos);

  out.clear();
  err.clear();
  CHECK(run_mcp({"login", "proj_oauth", "--timeout", "bad"}, &out, &err) == 2);

  out.clear();
  err.clear();
  const auto start = std::chrono::steady_clock::now();
  const int rc =
      run_mcp({"login", "-l", "proj_oauth", "--timeout", "0.05"}, &out, &err);
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
  CHECK(rc == 1);
  CHECK_FALSE(err.empty());
  CHECK(elapsed_ms < 5000);
}
