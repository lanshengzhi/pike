#include <doctest/doctest.h>

#include "pike/cli/McpCommand.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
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
      std::string{R"({"mcpServers":{"demo":{"command":")"} +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["normal"],"exposure":"direct"}}})";
  REQUIRE(WriteFile(mcp_path, mcp_json));

  const std::string session_dir = dir.Path() + "/sessions";

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};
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
  // SessionInfoRecord ("rt-test") + initial SystemMessageRecord +
  // UserPromptRecord + AssistantTurnRecord.
  REQUIRE(snap.records.size() == 4);
  CHECK(std::holds_alternative<pike::session::SystemMessageRecord>(
      snap.records[1].record));
  const auto* assistant =
      std::get_if<pike::session::AssistantTurnRecord>(&snap.records[3].record);
  REQUIRE(assistant != nullptr);
  CHECK(assistant->text == "Hello, world 🎉");
  CHECK(assistant->stop_reason == "stop");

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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};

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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};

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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};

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
  // Trust-gated project resources: settings, mcp, skill, prompt, theme,
  // SYSTEM.md, APPEND_SYSTEM.md, .agents/skills.
  write_path(workspace + "/.pike/settings.json",
             std::string{R"({"sessionDir":")"} + custom_sessions +
                 R"(","retry":{"maxRetries":9}})");
  write_path(workspace + "/.pike/mcp.json",
             std::string{R"({"mcpServers":{"proj":{"command":")"} +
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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", agent_dir};
  ScopedEnv env_home{"HOME", dir.Path() + "/home"};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::nullopt};
  ScopedEnv env_session_dir{"PIKE_SESSION_DIR", std::nullopt};

  // 1. Open untrusted: sessionDir from settings.json still resolves prior to
  //    trust gating, Context File loads, all trust-gated project resources and
  //    .pike/mcp.json stay blocked.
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
    CHECK(snap.session_dir == custom_sessions);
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
  //    Expect an incremental SystemMessageRecord delta (addendum + updated
  //    project_context + skills + rules) AND expanded user prompt text.
  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{pike::session::SubmitPrompt{
                  .prompt = R"(/greet "Pike World")"}})
              .has_value());
  {
    const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
    REQUIRE(snap.records.size() == 8);  // 5 + system delta + user + assistant
    const auto* sys_delta = std::get_if<pike::session::SystemMessageRecord>(
        &snap.records[5].record);
    REQUIRE(sys_delta != nullptr);
    bool has_updated_context = false;
    bool has_skills = false;
    bool has_addendum = false;
    bool has_unchanged_preamble = false;
    for (const auto& sec : sys_delta->sections) {
      if (sec.name == "project_context" && sec.value.has_value() &&
          sec.value->find("workspace context v2") != std::string::npos) {
        has_updated_context = true;
      }
      if (sec.name == "skills" && sec.value.has_value() &&
          sec.value->find("proj-skill") != std::string::npos) {
        has_skills = true;
      }
      if (sec.name == "addendum" && sec.value.has_value() &&
          sec.value->find("project append v1") != std::string::npos) {
        has_addendum = true;
      }
      if (sec.name == "preamble") {
        has_unchanged_preamble = true;
      }
    }
    CHECK(has_updated_context);
    CHECK(has_skills);
    CHECK(has_addendum);
    // Unchanged preamble section is omitted from the incremental delta!
    CHECK_FALSE(has_unchanged_preamble);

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

  write_path(workspace + "/.pike/settings.json",
             R"({"defaultThinkingLevel":"high"})");
  write_path(workspace + "/.pike/prompts/p.md", "trusted prompt");

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", workspace};
  ScopedEnv env_agent{"PIKE_AGENT_DIR", agent_dir};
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
        "add",           "demo",     "--exposure", "codemode",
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
    CHECK(out.find("exposure=codemode") != std::string::npos);
  }

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", workspace};
  ScopedEnv env_agent{"PIKE_AGENT_DIR", agent_dir};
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

  // 3. Normal startup connects `demo`, auto-activates `codemode`, and supports
  //    `/mcp` SessionCommand (`kStatus`, `kSetExposure`, `kDisable`,
  //    `kEnable`).
  {
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    auto rt = FrontendRuntime::Open(std::move(opts));
    REQUIRE(rt.has_value());
    CHECK((*rt)->McpToolCount() == 2);
    const auto active = (*rt)->ActiveToolNames();
    CHECK(std::find(active.begin(), active.end(), "codemode") != active.end());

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
    CHECK(snap.mcp_servers[0].exposure == "codemode");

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
