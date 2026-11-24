#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "LoopbackHttpServer.hpp"
#include "pike/cli/McpCommand.hpp"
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

// Single-threaded forked loopback HTTP server serving /api/hello and reading
// /v1/models dynamically from `catalog_path` on disk (and counting hits in
// `counter_path`), so FrontendRuntime::Open + RefreshModels can exercise real
// loopback MagpieGateway HTTP refreshes without worker threads.
class ForkedLoopbackGateway {
 public:
  ForkedLoopbackGateway(std::string catalog_path, std::string counter_path)
      : catalog_path_(std::move(catalog_path)),
        counter_path_(std::move(counter_path)) {
    int port_pipe[2]{-1, -1};
    if (::pipe(port_pipe) != 0) {
      return;
    }
    const pid_t child = ::fork();
    if (child < 0) {
      ::close(port_pipe[0]);
      ::close(port_pipe[1]);
      return;
    }
    if (child == 0) {
      ::close(port_pipe[0]);
      pike::EventLoop loop;
      int models_hits = 0;
      pike::testing::LoopbackHttpServer server(
          loop, [&](std::string_view request) {
            pike::testing::HttpResponseScript response;
            if (request.starts_with("GET /api/hello ")) {
              response.chunks = {R"({"name":"magpie","version":"1"})"};
              return response;
            }
            if (request.starts_with("GET /v1/models ")) {
              ++models_hits;
              (void)WriteFile(counter_path_, std::to_string(models_hits));
              std::ifstream in(catalog_path_);
              std::ostringstream buf;
              buf << in.rdbuf();
              response.chunks = {buf.str()};
              return response;
            }
            response.status = 404;
            response.status_text = "Not Found";
            response.chunks = {R"({"error":"not found"})"};
            return response;
          });
      const std::uint16_t port = server.ok() ? server.port() : 0;
      [[maybe_unused]] const ssize_t n =
          ::write(port_pipe[1], &port, sizeof(port));
      ::close(port_pipe[1]);
      if (!server.ok()) {
        ::_exit(1);
      }
      const pike::OpId forever = loop.CreateOp();
      (void)loop.RunUntil(forever,
                          pike::EventLoop::Now() + std::chrono::seconds{60});
      ::_exit(0);
    }

    ::close(port_pipe[1]);
    pid_ = child;
    std::uint16_t port = 0;
    if (::read(port_pipe[0], &port, sizeof(port)) ==
        static_cast<ssize_t>(sizeof(port))) {
      port_ = port;
    }
    ::close(port_pipe[0]);
  }

  ~ForkedLoopbackGateway() {
    if (pid_ > 0) {
      (void)::kill(pid_, SIGTERM);
      int status = 0;
      while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
      }
      pid_ = -1;
    }
  }

  ForkedLoopbackGateway(const ForkedLoopbackGateway&) = delete;
  ForkedLoopbackGateway& operator=(const ForkedLoopbackGateway&) = delete;

  [[nodiscard]] bool ok() const noexcept { return pid_ > 0 && port_ != 0; }
  [[nodiscard]] std::string BaseUrl() const {
    return "http://127.0.0.1:" + std::to_string(port_);
  }

 private:
  std::string catalog_path_{};
  std::string counter_path_{};
  pid_t pid_{-1};
  std::uint16_t port_{0};
};

int ReadIntFile(const std::string& path) {
  std::ifstream in(path);
  int val = 0;
  in >> val;
  return val;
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
        pike::session::DefaultSessionDirForCwd(workspace, custom_sessions);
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
        std::string{R"({"mcpServers":{"demo":{"command":")"} +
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

    // Subsequent prompt commits a SystemMessageRecord including MCP Servers.
    REQUIRE((*runtime)
                ->Session()
                .Submit(pike::session::SessionCommand{
                    pike::session::SubmitPrompt{.prompt = "hello"}})
                .has_value());
    const auto after_turn = (*runtime)->Session().Snapshot();
    bool saw_mcp_section = false;
    for (const auto& rec : after_turn.records) {
      if (const auto* sys =
              std::get_if<pike::session::SystemMessageRecord>(&rec.record)) {
        for (const auto& sec : sys->sections) {
          if (sec.value.has_value() &&
              sec.value->find("MCP Servers:") != std::string::npos &&
              sec.value->find("demo") != std::string::npos) {
            saw_mcp_section = true;
          }
        }
      }
    }
    CHECK(saw_mcp_section);
  }

  SUBCASE("early close and destruction cancels hanging MCP startup cleanly") {
    const std::string mcp_json =
        std::string{R"({"mcpServers":{"hang":{"command":")"} +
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
        std::string{R"({"mcpServers":{"hang":{"command":")"} +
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
        std::string{R"({"mcpServers":{"fast":{"command":")"} +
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
    "FrontendRuntime: RefreshModels updates catalog, scoped models, and "
    "adapter routing while respecting offline mode") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string catalog_path = dir.Path() + "/models.json";
  const std::string counter_path = dir.Path() + "/hits.txt";

  const std::string catalog_v1 = R"({"data":[
    {"id":"anthropic/claude-v1","provider":"anthropic","context_window":200000,"reasoning_levels":["low","high"]}
  ]})";
  const std::string catalog_v2 = R"({"data":[
    {"id":"anthropic/claude-v1","provider":"anthropic","context_window":200000,"reasoning_levels":["low","high"]},
    {"id":"anthropic/claude-v2","provider":"anthropic","context_window":256000,"reasoning_levels":["medium","high","max"]},
    {"id":"openai/gpt-new","provider":"openai","context_window":128000}
  ]})";
  REQUIRE(WriteFile(catalog_path, catalog_v1));

  ForkedLoopbackGateway gateway{catalog_path, counter_path};
  REQUIRE(gateway.ok());

  ScopedEnv env_provider{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv env_gw_url{"PIKE_GATEWAY_URL", std::nullopt};
  ScopedEnv env_gw_key{"PIKE_GATEWAY_KEY", std::nullopt};
  ScopedEnv env_magpie_url{"PIKE_MAGPIE_URL", gateway.BaseUrl()};
  ScopedEnv env_magpie_key{"PIKE_MAGPIE_KEY", std::string{"test-key"}};
  ScopedEnv env_model{"PIKE_MODEL", std::nullopt};
  ScopedEnv env_offline{"PIKE_OFFLINE", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  SUBCASE("online refresh discovers newly added gateway models") {
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.model_scope_patterns = {"anthropic/*"};
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());

    REQUIRE((*runtime)->AvailableModels().size() == 1);
    CHECK((*runtime)->ModelIds() ==
          std::vector<std::string>{"anthropic/claude-v1"});
    REQUIRE((*runtime)->ScopedModels().size() == 1);
    CHECK_FALSE((*runtime)->SwitchModel("anthropic/claude-v2").has_value());
    const int hits_before = ReadIntFile(counter_path);
    CHECK(hits_before == 1);

    REQUIRE(WriteFile(catalog_path, catalog_v2));

    std::optional<pike::Result<std::size_t>> refresh_res;
    pike::AsyncOp op =
        (*runtime)->RefreshModels([&refresh_res](pike::Result<std::size_t> r) {
          refresh_res = std::move(r);
        });
    REQUIRE(
        (*runtime)
            ->Loop()
            .RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(refresh_res.has_value());
    REQUIRE(refresh_res->has_value());
    CHECK(**refresh_res == 3);
    CHECK(ReadIntFile(counter_path) == hits_before + 1);

    REQUIRE((*runtime)->AvailableModels().size() == 3);
    CHECK((*runtime)->ModelIds().size() == 3);
    REQUIRE((*runtime)->ScopedModels().size() == 2);
    CHECK((*runtime)->ScopedModels()[0].model.id == "anthropic/claude-v1");
    CHECK((*runtime)->ScopedModels()[1].model.id == "anthropic/claude-v2");

    // Routing adapter metadata was updated so switching to the new model works.
    REQUIRE((*runtime)->SwitchModel("anthropic/claude-v2").has_value());
    CHECK((*runtime)->ActiveModel() == "anthropic/claude-v2");
    const auto info = (*runtime)->CurrentModelInfo();
    REQUIRE(info.has_value());
    CHECK(info->context_window == 256000);

    // Superseding an in-flight RefreshModels completes the first OpId cleanly.
    const std::string catalog_v3 = R"({"data":[
      {"id":"openai/gpt-new","provider":"openai","context_window":128000}
    ]})";
    REQUIRE(WriteFile(catalog_path, catalog_v3));
    pike::AsyncOp first_op = (*runtime)->RefreshModels({});
    std::optional<pike::Result<std::size_t>> second_res;
    pike::AsyncOp second_op =
        (*runtime)->RefreshModels([&second_res](pike::Result<std::size_t> r) {
          second_res = std::move(r);
        });
    REQUIRE((*runtime)
                ->Loop()
                .RunUntil(first_op.op,
                          pike::EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    REQUIRE((*runtime)
                ->Loop()
                .RunUntil(second_op.op,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    REQUIRE(second_res.has_value());
    REQUIRE(second_res->has_value());
    CHECK(**second_res == 1);
    // Removed active model ("anthropic/claude-v2") falls back and syncs both
    // FrontendRuntime and SessionCoordinator.
    CHECK((*runtime)->ActiveModel() == "openai/gpt-new");
    CHECK((*runtime)->Session().Snapshot().model == "openai/gpt-new");
  }

  SUBCASE("offline mode skips network refresh and preserves cached snapshot") {
    REQUIRE(WriteFile(catalog_path, catalog_v1));
    FrontendRuntime::Options opts;
    opts.session = pike::session::SessionOpenSpec::InMemory();
    opts.tools.no_mcp = true;
    opts.offline = true;
    auto runtime = FrontendRuntime::Open(std::move(opts));
    REQUIRE(runtime.has_value());
    const int hits_before = ReadIntFile(counter_path);

    REQUIRE(WriteFile(catalog_path, catalog_v2));

    std::optional<pike::Result<std::size_t>> refresh_res;
    pike::AsyncOp op =
        (*runtime)->RefreshModels([&refresh_res](pike::Result<std::size_t> r) {
          refresh_res = std::move(r);
        });
    REQUIRE(refresh_res.has_value());
    REQUIRE(refresh_res->has_value());
    CHECK(**refresh_res == 1);
    CHECK(ReadIntFile(counter_path) == hits_before);
    CHECK((*runtime)->AvailableModels().size() == 1);
    (void)op;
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
    const auto& srv = cfg_doc["mcpServers"]["remote_oauth"];
    CHECK(srv["type"].get_string() == "http");
    CHECK(srv["url"].get_string() == "https://mcp.example.com/mcp");
    CHECK(srv["headers"]["X-Alpha"].get_string() == "one=two");
    CHECK(srv["headers"]["X-Beta"].get_string() == "three");
    CHECK(srv["headers"]["Authorization"].get_string() ==
          "Bearer ${MCP_API_TOKEN}");
    CHECK(srv["oauth"]["clientId"].get_string() == "cid-1");
    CHECK(srv["oauth"]["clientSecret"].get_string() == "sec-1");
    CHECK(srv["oauth"]["callbackPort"].get_number() == 8765);
    CHECK(srv["oauth"]["clientName"].get_string() == "PikeClient");
    CHECK(srv["oauth"]["clientRegistration"].get_string() == "dcr");

    // Clean up project entry before `list --json` (since DecodeOAuthWire
    // requires authorizationEndpoint/tokenEndpoint for runtime loading).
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
    "mcpServers": {
      "user_oauth": {
        "type": "http",
        "url": "https://user.example/mcp",
        "oauth": {
          "clientId": "u-cid",
          "authorizationEndpoint": "https://user.example/authorize",
          "tokenEndpoint": "https://user.example/token"
        }
      }
    }
  })");
  write_text(workspace + "/.pike/mcp.json", R"({
    "mcpServers": {
      "proj_oauth": {
        "type": "http",
        "url": "http://127.0.0.1:1/mcp",
        "oauth": {
          "clientId": "p-cid",
          "authorizationEndpoint": "http://127.0.0.1:1/authorize",
          "tokenEndpoint": "http://127.0.0.1:1/token"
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
