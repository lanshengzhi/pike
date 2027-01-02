#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/internal/PromptPrefix.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::config;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

Skill MakeSkill(std::string name, std::string desc, std::string path) {
  return Skill{.name = std::move(name),
               .description = std::move(desc),
               .file_path = std::move(path),
               .base_dir = "/ws/.pike/skills",
               .scope = ResourceScope::kProject,
               .disable_model_invocation = false};
}

ToolSchema MakeSchema(std::string name, std::string desc = "desc") {
  return ToolSchema{.name = std::move(name),
                    .description = std::move(desc),
                    .parameters_json = R"({"type":"object"})"};
}

PrefixInput MakeBaseStructuredInput() {
  PrefixInput input;
  input.structured = true;
  input.cwd = "/ws";
  input.model_id = "claude-sonnet-4";
  input.model_name = "Claude Sonnet 4";
  input.model_provider = "anthropic";
  input.context_files = {
      ContextFile{.path = "/ws/AGENTS.md", .content = "RULE-ALPHA"}};
  input.discovered_skills = {
      MakeSkill("alpha", "Alpha skill description",
                "/ws/.pike/skills/alpha/SKILL.md"),
      MakeSkill("beta", "Beta skill description",
                "/ws/.pike/skills/beta/SKILL.md"),
      MakeSkill("gamma", "Gamma skill description",
                "/ws/.pike/skills/gamma/SKILL.md"),
  };
  input.tool_schemas = {MakeSchema("read", "Read a file")};
  input.active_tools = {"read"};
  return input;
}

ResourceLoaderOptions TrustedResources(const TempDir& workspace,
                                       const TempDir& config_dir) {
  return {.cwd = workspace.Path(),
          .config_dir = config_dir.Path(),
          .project_trust_override = true};
}

PromptPrefix::TurnStage StageOf(const PromptPrefix& prefix,
                                const PrefixInput& live) {
  PromptPrefix::TurnStage stage;
  stage.Stage(prefix, live, 100);
  return stage;
}

std::vector<ConversationRecord> StageAndCommitOk(PromptPrefix& prefix,
                                                 const PrefixInput& live) {
  PromptPrefix::TurnStage stage = StageOf(prefix, live);
  std::vector<ConversationRecord> committed;
  const auto res = stage.Commit(
      prefix, {}, [&](std::span<const ConversationRecord> batch) -> Status {
        committed.assign(batch.begin(), batch.end());
        return Ok();
      });
  REQUIRE(res.has_value());
  return committed;
}

// Commits the only delta `live` calls for.
RuntimeContextDeltaRecord CommitDelta(PromptPrefix& prefix,
                                      const PrefixInput& live) {
  const auto batch = StageAndCommitOk(prefix, live);
  REQUIRE(batch.size() == 1U);
  REQUIRE(std::holds_alternative<RuntimeContextDeltaRecord>(batch[0]));
  return std::get<RuntimeContextDeltaRecord>(batch[0]);
}

void Sync(PromptPrefix& prefix, std::span<const ConversationRecord> branch) {
  EventLoop loop{};
  ToolPipeline pipeline{loop, {}};
  std::vector<const ConversationRecord*> refs;
  for (const auto& record : branch) refs.push_back(&record);
  prefix.SyncBranch(refs, pipeline);
}

void WriteSkillFile(const std::string& ws, std::string_view name,
                    std::string_view description) {
  const std::string dir = ws + "/.pike/skills/" + std::string{name};
  CreateDirectories(dir);
  WriteFile(dir + "/SKILL.md",
            "---\nname: " + std::string{name} +
                "\ndescription: " + std::string{description} +
                "\n---\nBody for " + std::string{name} + "\n");
}

std::vector<RuntimeContextDeltaRecord> CollectAllDeltas(
    const ReadModelBase& snap) {
  std::vector<RuntimeContextDeltaRecord> out;
  for (const auto& r : snap.records) {
    if (r.record &&
        std::holds_alternative<RuntimeContextDeltaRecord>(*r.record)) {
      out.push_back(std::get<RuntimeContextDeltaRecord>(*r.record));
    }
  }
  return out;
}

}  // namespace

TEST_CASE("PromptPrefix: the first record is a structured Session Genesis") {
  PromptPrefix prefix;
  const auto batch = StageAndCommitOk(prefix, MakeBaseStructuredInput());
  REQUIRE(batch.size() == 1U);
  const auto& g = std::get<SessionGenesisRecord>(batch[0]);
  CHECK(prefix.HasGenesis());
  CHECK(g.content.empty());
  CHECK(g.listed_skills == std::vector<std::string>{"alpha", "beta", "gamma"});
  CheckContainsAll(RenderGenesis(g),
                   {"RULE-ALPHA", "<name>alpha</name>", "Claude Sonnet 4"});
}

TEST_CASE("PromptPrefix: staging is idempotent and leaves the prefix alone") {
  PromptPrefix prefix;
  const PrefixInput live = MakeBaseStructuredInput();
  PromptPrefix::TurnStage stage = StageOf(prefix, live);
  REQUIRE(stage.StagedRecord().size() == 1U);
  const ConversationRecord first = stage.StagedRecord()[0];
  stage.Stage(prefix, live, 100);
  REQUIRE(stage.StagedRecord().size() == 1U);
  CHECK(stage.StagedRecord()[0] == first);
  CHECK_FALSE(prefix.HasGenesis());
}

TEST_CASE("PromptPrefix: a failed commit keeps the record staged") {
  PromptPrefix prefix;
  PromptPrefix::TurnStage stage = StageOf(prefix, MakeBaseStructuredInput());
  const auto failed = stage.Commit(
      prefix, {}, [](std::span<const ConversationRecord>) -> Status {
        return Fail(ErrorCode::kIoError, "disk full");
      });
  CHECK_FALSE(failed.has_value());
  CHECK_FALSE(prefix.HasGenesis());
  CHECK(stage.StagedRecord().size() == 1U);
}

TEST_CASE("PromptPrefix: an opaque custom prompt is replaced by a delta") {
  PromptPrefix prefix;
  PrefixInput live;
  live.opaque_prompt = "Custom prompt v1";
  live.tool_schemas = {MakeSchema("read")};
  live.active_tools = {"read"};

  const auto genesis = StageAndCommitOk(prefix, live);
  REQUIRE(genesis.size() == 1U);
  const auto& g = std::get<SessionGenesisRecord>(genesis[0]);
  CHECK(g.sections.empty());
  CHECK(g.content == "Custom prompt v1");

  live.opaque_prompt = "Custom prompt v2";
  const auto d = CommitDelta(prefix, live);
  CHECK(d.sections == std::vector<SystemPromptSectionDelta>{
                          {.name = "preamble", .value = "Custom prompt v2"}});
  CHECK(StageOf(prefix, live).StagedRecord().empty());

  PromptPrefix::Replay replay;
  replay.FoldPreWindow(genesis[0]);
  replay.FoldPreWindow(d);
  CHECK(replay.RenderSystem() == "Custom prompt v2");
}

TEST_CASE("PromptPrefix: disabling a listed skill sends only a note") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  (void)StageAndCommitOk(prefix, live);
  live.disabled_skills = {"beta"};
  const auto d = CommitDelta(prefix, live);
  CHECK(d.sections.empty());
  CHECK(d.disabled_skills == std::optional{live.disabled_skills});
  CheckHas(d.content, "beta");
}

TEST_CASE("PromptPrefix: re-enabling a listed skill sends only a note") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  (void)StageAndCommitOk(prefix, live);
  live.disabled_skills = {"beta"};
  (void)CommitDelta(prefix, live);
  live.disabled_skills = {};
  const auto d = CommitDelta(prefix, live);
  CHECK(d.sections.empty());
  CHECK(d.introduced_skills.empty());
  CHECK(d.disabled_skills == std::optional{live.disabled_skills});
  CheckHas(d.content, "beta");
}

TEST_CASE("PromptPrefix: re-enabling a skill Genesis left out introduces it") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  live.disabled_skills = {"gamma"};
  const auto genesis = StageAndCommitOk(prefix, live);
  REQUIRE(genesis.size() == 1U);
  const auto& g = std::get<SessionGenesisRecord>(genesis[0]);
  CHECK(g.listed_skills == std::vector<std::string>{"alpha", "beta"});
  CheckLacks(RenderGenesis(g), "<name>gamma</name>");

  live.disabled_skills = {};
  const auto d = CommitDelta(prefix, live);
  CHECK(d.sections.empty());
  REQUIRE(d.introduced_skills.size() == 1U);
  CHECK(d.introduced_skills[0].name == "gamma");
  CheckContainsAll(FormatContextDelta(d), {"re-enabled", "<name>gamma</name>",
                                           "Gamma skill description"});
}

TEST_CASE("PromptPrefix: editing an introduced skill reaches the model") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  live.disabled_skills = {"gamma"};
  (void)StageAndCommitOk(prefix, live);
  live.disabled_skills = {};
  (void)CommitDelta(prefix, live);
  live.discovered_skills[2].description = "Gamma UPDATED";
  CheckHas(FormatContextDelta(CommitDelta(prefix, live)), "Gamma UPDATED");
}

TEST_CASE("PromptPrefix: deleting an introduced skill reaches the model") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  live.disabled_skills = {"gamma"};
  (void)StageAndCommitOk(prefix, live);
  live.disabled_skills = {};
  (void)CommitDelta(prefix, live);
  live.discovered_skills.pop_back();
  const auto d = CommitDelta(prefix, live);
  REQUIRE(d.sections.size() == 1U);
  CHECK(d.sections[0].name == "skills");
  CheckLacks(d.sections[0].value.value_or(""), "gamma");
}

TEST_CASE("PromptPrefix: editing a disabled skill sends nothing") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  (void)StageAndCommitOk(prefix, live);
  live.disabled_skills = {"beta"};
  (void)CommitDelta(prefix, live);
  live.discovered_skills[1].description = "Beta UPDATED";
  CHECK(StageOf(prefix, live).StagedRecord().empty());
}

TEST_CASE("PromptPrefix: editing a listed skill resends <skills>") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  (void)StageAndCommitOk(prefix, live);
  live.disabled_skills = {"beta"};
  (void)CommitDelta(prefix, live);
  live.discovered_skills[0].description = "Alpha UPDATED";
  const auto d = CommitDelta(prefix, live);
  REQUIRE(d.sections.size() == 1U);
  CHECK(d.sections[0].name == "skills");
  CHECK(d.listed_skills == std::vector<std::string>{"alpha", "gamma"});
  CheckHas(d.sections[0].value.value_or(""), "Alpha UPDATED");
  CheckLacks(d.sections[0].value.value_or(""), "<name>beta</name>");
}

TEST_CASE("PromptPrefix: an enabled-again skill set survives a reopen") {
  TempDir dir{};
  const std::string file = dir.Path() + "/roundtrip.jsonl";
  const RuntimeContextDeltaRecord delta{
      .kind = "prefix_update",
      .content = "note",
      .disabled_skills = std::vector<std::string>{},
      .listed_skills = {"alpha"},
      .introduced_skills = {
          {.name = "gamma", .description = "G", .location = "g/SKILL.md"}}};
  const std::string entry =
      EncodeSessionEntryJson("d1", "", "2026-01-01T00:00:00.000Z", delta);
  WriteFile(file, EncodeSessionHeaderJson("s-rt", "2026-01-01T00:00:00.000Z",
                                          dir.Path()) +
                      "\n" + entry + "\n");
  EventLoop loop{};
  ToolPipeline pipeline(loop, {.workspace_root = dir.Path()});
  ModelRuntime models = ModelRuntime::CreateMock({});
  const auto coord = OpenDurableSession(loop, models, pipeline,
                                        SessionOpenSpec::Open(file, dir.Path()),
                                        {.model = "mock-model"});
  const auto deltas = CollectAllDeltas(coord->Snapshot());
  REQUIRE(deltas.size() == 1U);
  CHECK(deltas[0].disabled_skills == delta.disabled_skills);
  CHECK(deltas[0].listed_skills == delta.listed_skills);
  CHECK(deltas[0].introduced_skills == delta.introduced_skills);
}

TEST_CASE("PromptPrefix: simultaneous changes share one delta") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  (void)StageAndCommitOk(prefix, live);
  live.context_files[0].content = "RULE-BETA";
  live.disabled_skills = {"beta"};
  live.tool_schemas.push_back(MakeSchema("grep", "Search files"));
  live.active_tools.push_back("grep");
  const auto d = CommitDelta(prefix, live);
  CHECK(d.disabled_skills == std::optional{live.disabled_skills});
  CHECK(d.tool_selection.has_value());
  CheckHas(FormatContextDelta(d), "RULE-BETA");
}

TEST_CASE("PromptPrefix: a tool-only change has no visible text") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  (void)StageAndCommitOk(prefix, live);
  live.promoted_tools = {"read"};
  const auto d = CommitDelta(prefix, live);
  REQUIRE(d.tool_selection.has_value());
  CHECK(d.tool_selection->promoted == live.promoted_tools);
  CHECK_FALSE(HasVisibleText(d));
}

TEST_CASE("PromptPrefix: hook context does not affect the prefix") {
  PromptPrefix prefix;
  const PrefixInput live = MakeBaseStructuredInput();
  auto branch = StageAndCommitOk(prefix, live);
  branch.push_back(RuntimeContextDeltaRecord{
      .kind = "hook_context", .content = "<hook_context>note</hook_context>"});
  PromptPrefix reopened;
  Sync(reopened, branch);
  CHECK(StageOf(reopened, live).StagedRecord().empty());
}

TEST_CASE("PromptPrefix: switching branches replaces all prefix state") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  live.disabled_skills = {"gamma"};
  const auto trunk = StageAndCommitOk(prefix, live);

  PrefixInput changed = live;
  changed.disabled_skills = {"beta"};
  changed.context_files[0].content = "RULE-BETA";
  changed.promoted_tools = {"read"};
  auto branch = trunk;
  branch.push_back(CommitDelta(prefix, changed));

  Sync(prefix, trunk);
  CHECK(StageOf(prefix, live).StagedRecord().empty());
  Sync(prefix, branch);
  CHECK(StageOf(prefix, changed).StagedRecord().empty());
  Sync(prefix, {});
  CHECK_FALSE(prefix.HasGenesis());
}

TEST_CASE("PromptPrefix Replay: folded patches replace the old section") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  PromptPrefix::Replay replay;
  replay.FoldPreWindow(StageAndCommitOk(prefix, live)[0]);
  live.context_files[0].content = "RULE-BETA";
  replay.FoldPreWindow(CommitDelta(prefix, live));
  CheckHas(replay.RenderSystem(), "RULE-BETA");
  CheckLacks(replay.RenderSystem(), "RULE-ALPHA");
  CHECK(replay.PostCompactionReminder().empty());
}

TEST_CASE("PromptPrefix Replay: the reminder omits a re-enabled skill") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  live.disabled_skills = {"gamma"};
  PromptPrefix::Replay replay;
  replay.FoldPreWindow(StageAndCommitOk(prefix, live)[0]);
  live.disabled_skills = {"beta"};
  replay.FoldPreWindow(CommitDelta(prefix, live));
  CheckContainsAll(replay.PostCompactionReminder(),
                   {"must not be used: beta.", "<name>gamma</name>"});
  live.disabled_skills = {};
  replay.FoldPreWindow(CommitDelta(prefix, live));
  CheckHas(replay.PostCompactionReminder(), "<name>gamma</name>");
  CheckLacks(replay.PostCompactionReminder(), "beta");
}

TEST_CASE(
    "PromptPrefix E2E regression: AGENTS.md /reload + "
    "reconcile_mcp_servers never drops AGENTS.md update") {
  EventLoop loop{};
  TempDir ws{}, cfg_dir{};
  WriteFile(ws.Path() + "/AGENTS.md", "RULE-ALPHA\n");
  std::unique_ptr<OffloadPool> pool{*OffloadPool::CreateInline(loop)};
  ToolPipeline pipeline(
      loop, {.workspace_root = ws.Path(), .offload_pool = pool.get()});
  ModelRuntime rt = ModelRuntime::CreateMock(
      {.turns = {TextTurn("t1 ok"), TextTurn("t2 ok")}});

  SessionCoordinator::Config cfg{
      .model = "mock-model",
      .provider = "mock",
      .user_bash_working_directory = ws.Path(),
      .mcp = {.mode = SessionMcpMode::kExplicitOnly, .fail_fast = true},
      .offload_pool = pool.get(),
  };
  cfg.resources = TrustedResources(ws, cfg_dir);
  auto coord =
      OpenInMemorySession(loop, rt, pipeline, "e2e-reload-reconcile", cfg);
  REQUIRE(WaitForMcpStartup(loop, *coord).has_value());

  // Turn 1 freezes Genesis with RULE-ALPHA.
  REQUIRE(PromptSync(loop, *coord, "turn 1").has_value());
  REQUIRE(rt.Inference().RecordedRequests().size() == 1U);
  CheckHas(rt.Inference().RecordedRequests()[0].system, "RULE-ALPHA");

  // Edit AGENTS.md -> /reload -> reconcile_mcp_servers adding a server.
  WriteFile(ws.Path() + "/AGENTS.md", "RULE-BETA\n");
  REQUIRE(SubmitAndWaitPatch<ResourcesReloaded>(loop, *coord, ReloadResources{})
              .has_value());
  auto extra = MakeFakeStdioMcpServer("dyn_srv", "normal");
  extra.exposure = ToolExposure::kDeferred;
  extra.description = "Dynamic MCP server";
  REQUIRE(coord
              ->Submit(ReconcileMcpServers{
                  .operations = {McpReconcileOp{
                      .kind = McpReconcileOpKind::kUpsert, .server = extra}}})
              .has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return std::ranges::any_of(
            coord->Snapshot().mcp_servers, [](const McpServerSnapshot& s) {
              return s.name == "dyn_srv" &&
                     s.state == McpServerState::kConnected;
            });
      },
      5s));

  // Lazy staging: zero eager deltas before turn 2.
  CHECK(CollectAllDeltas(coord->Snapshot()).empty());

  // Turn 2 delivers ONE atomic RuntimeContextDeltaRecord containing BOTH
  // RULE-BETA and dyn_srv!
  REQUIRE(PromptSync(loop, *coord, "turn 2").has_value());
  const auto deltas = CollectAllDeltas(coord->Snapshot());
  REQUIRE(deltas.size() == 1U);
  const auto reqs = rt.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  CHECK(reqs[1].system == reqs[0].system);
  const bool saw_both =
      std::ranges::any_of(reqs[1].messages, [](const ModelMessage& m) {
        return m.role == MessageRole::kUser &&
               m.content.find("<system_reminder>") != std::string::npos &&
               m.content.find("RULE-BETA") != std::string::npos &&
               m.content.find("dyn_srv") != std::string::npos;
      });
  CHECK(saw_both);
}

TEST_CASE(
    "PromptPrefix E2E regression: reconcile_mcp_servers + session reopen "
    "emits zero spurious RuntimeContextDelta") {
  EventLoop loop{};
  TempDir ws{}, cfg_dir{}, sessions_dir{};
  std::unique_ptr<OffloadPool> pool{*OffloadPool::CreateInline(loop)};
  auto srv = MakeFakeStdioMcpServer("reopen_srv", "normal");
  srv.exposure = ToolExposure::kDeferred;
  srv.description = "Reopen test MCP server";

  const std::string sid = "e2e-reconcile-reopen";
  {
    ToolPipeline pipeline(
        loop, {.workspace_root = ws.Path(), .offload_pool = pool.get()});
    ModelRuntime rt = ModelRuntime::CreateMock(
        {.turns = {TextTurn("t1 ok"), TextTurn("t2 ok")}});
    SessionCoordinator::Config cfg{
        .model = "mock-model",
        .provider = "mock",
        .user_bash_working_directory = ws.Path(),
        .mcp = {.mode = SessionMcpMode::kExplicitOnly, .fail_fast = true},
        .offload_pool = pool.get(),
    };
    cfg.resources = TrustedResources(ws, cfg_dir);
    auto coord = OpenDurableSession(
        loop, rt, pipeline,
        SessionOpenSpec::WithSessionId(sid, sessions_dir.Path()), cfg);
    REQUIRE(WaitForMcpStartup(loop, *coord).has_value());
    REQUIRE(PromptSync(loop, *coord, "turn 1").has_value());

    // Add MCP server mid-session and run turn 2 (commits structured delta).
    REQUIRE(coord
                ->Submit(ReconcileMcpServers{
                    .operations = {McpReconcileOp{
                        .kind = McpReconcileOpKind::kUpsert, .server = srv}}})
                .has_value());
    REQUIRE(PumpUntil(
        loop,
        [&] {
          return std::ranges::any_of(
              coord->Snapshot().mcp_servers, [](const McpServerSnapshot& s) {
                return s.name == "reopen_srv" &&
                       s.state == McpServerState::kConnected;
              });
        },
        5s));
    REQUIRE(PromptSync(loop, *coord, "turn 2").has_value());
    CHECK(CollectAllDeltas(coord->Snapshot()).size() == 1U);
  }

  // Reopen the persisted session with the EXACT same MCP server list.
  {
    ToolPipeline pipeline(
        loop, {.workspace_root = ws.Path(), .offload_pool = pool.get()});
    ModelRuntime rt = ModelRuntime::CreateMock({.turns = {TextTurn("t3 ok")}});
    SessionCoordinator::Config cfg{
        .model = "mock-model",
        .provider = "mock",
        .user_bash_working_directory = ws.Path(),
        .mcp = {.mode = SessionMcpMode::kExplicitOnly,
                .explicit_servers = {srv},
                .fail_fast = true},
        .offload_pool = pool.get(),
    };
    cfg.resources = TrustedResources(ws, cfg_dir);
    auto coord = OpenDurableSession(
        loop, rt, pipeline,
        SessionOpenSpec::WithSessionId(sid, sessions_dir.Path()), cfg);
    REQUIRE(WaitForMcpStartup(loop, *coord).has_value());
    const std::size_t deltas_before =
        CollectAllDeltas(coord->Snapshot()).size();
    REQUIRE(deltas_before == 1U);

    REQUIRE(PromptSync(loop, *coord, "turn 3").has_value());
    // ZERO spurious delta emitted on reopen!
    CHECK(CollectAllDeltas(coord->Snapshot()).size() == deltas_before);
  }
}

TEST_CASE(
    "PromptPrefix E2E regression: disabling 1 of 20 skills mid-session "
    "never re-emits <skills> (live or after reopen)") {
  EventLoop loop{};
  TempDir ws{}, cfg_dir{}, sessions_dir{};
  for (int i = 1; i <= 20; ++i) {
    const std::string idx = (i < 10 ? "0" : "") + std::to_string(i);
    WriteSkillFile(ws.Path(), "skill-" + idx,
                   "Detailed description for skill-" + idx +
                       " covering workflow step " + idx);
  }

  const std::string sid = "e2e-20-skills-disable";
  {
    ToolPipeline pipeline(loop, {.workspace_root = ws.Path()});
    ModelRuntime rt = ModelRuntime::CreateMock(
        {.turns = {TextTurn("t1 ok"), TextTurn("t2 ok")}});
    SessionCoordinator::Config cfg{
        .model = "mock-model",
        .provider = "mock",
        .user_bash_working_directory = ws.Path(),
        .mcp = {.mode = SessionMcpMode::kDisabled},
    };
    cfg.resources = TrustedResources(ws, cfg_dir);
    auto coord = OpenDurableSession(
        loop, rt, pipeline,
        SessionOpenSpec::WithSessionId(sid, sessions_dir.Path()), cfg);
    REQUIRE(coord->Snapshot().resources.skills.size() == 20U);

    REQUIRE(PromptSync(loop, *coord, "turn 1").has_value());

    // Disable 1 of 20 skills mid-session (lazy: zero eager deltas).
    REQUIRE(coord->Submit(SetDisabledSkills{.disabled_skills = {"skill-03"}})
                .has_value());
    CHECK(coord->Snapshot().resources.skills.size() == 19U);
    CHECK(CollectAllDeltas(coord->Snapshot()).empty());

    REQUIRE(PromptSync(loop, *coord, "turn 2").has_value());

    const auto deltas = CollectAllDeltas(coord->Snapshot());
    REQUIRE(deltas.size() == 1U);
    CHECK(deltas[0].sections.empty());
    CHECK(deltas[0].disabled_skills ==
          std::optional<std::vector<std::string>>{{"skill-03"}});
    CHECK(deltas[0].content.size() < 256U);
    CheckHas(deltas[0].content, "skill-03");
    CheckLacks(deltas[0].content, "<skills>");
    CheckLacks(deltas[0].content, "skill-01");

    const auto reqs = rt.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 2U);
    CHECK(reqs[1].system == reqs[0].system);
    for (const auto& m : reqs[1].messages) {
      CheckLacks(m.content, "<skills>");
    }
  }

  // Reopen with `disabled_skills = {"skill-03"}`: ZERO spurious delta!
  {
    ToolPipeline pipeline(loop, {.workspace_root = ws.Path()});
    ModelRuntime rt = ModelRuntime::CreateMock({.turns = {TextTurn("t3 ok")}});
    SessionCoordinator::Config cfg{
        .model = "mock-model",
        .provider = "mock",
        .user_bash_working_directory = ws.Path(),
        .mcp = {.mode = SessionMcpMode::kDisabled},
    };
    cfg.resources = TrustedResources(ws, cfg_dir);
    cfg.resources->disabled_skills = {"skill-03"};
    auto coord = OpenDurableSession(
        loop, rt, pipeline,
        SessionOpenSpec::WithSessionId(sid, sessions_dir.Path()), cfg);
    REQUIRE(CollectAllDeltas(coord->Snapshot()).size() == 1U);

    REQUIRE(PromptSync(loop, *coord, "turn 3").has_value());
    CHECK(CollectAllDeltas(coord->Snapshot()).size() == 1U);
  }
}

TEST_CASE("PromptPrefix E2E: compaction keeps the state of older deltas") {
  EventLoop loop{};
  TempDir ws{}, cfg_dir{};
  WriteFile(ws.Path() + "/AGENTS.md", "RULE-BEFORE-COMPACT\n");
  WriteFile(cfg_dir.Path() + "/config.json",
            R"({"compaction":{"keep_recent_tokens":10}})");
  WriteSkillFile(ws.Path(), "alpha", "Alpha skill");
  WriteSkillFile(ws.Path(), "beta", "Beta skill");

  ToolPipeline pipeline(loop, {.workspace_root = ws.Path()});
  ModelRuntime rt = ModelRuntime::CreateMock(
      {.turns = {TextTurn("reply 1"), TextTurn("reply 2"),
                 TextTurn("reply 3 with enough words to fill keep window"),
                 TextTurn("compaction summary"), TextTurn("reply 4")}});

  SessionCoordinator::Config cfg{
      .model = "mock-model",
      .provider = "mock",
      .user_bash_working_directory = ws.Path(),
      .mcp = {.mode = SessionMcpMode::kDisabled},
  };
  cfg.compaction.keep_recent_tokens = 10;
  cfg.resources = TrustedResources(ws, cfg_dir);
  auto coord = OpenInMemorySession(loop, rt, pipeline, "e2e-compact-fold", cfg);

  REQUIRE(PromptSync(loop, *coord, "turn 1").has_value());
  WriteFile(ws.Path() + "/AGENTS.md", "RULE-AFTER-RELOAD\n");
  REQUIRE(SubmitAndWaitPatch<ResourcesReloaded>(loop, *coord, ReloadResources{})
              .has_value());
  REQUIRE(coord->Submit(SetDisabledSkills{.disabled_skills = {"beta"}})
              .has_value());
  REQUIRE(PromptSync(loop, *coord, "turn 2").has_value());
  REQUIRE(PromptSync(loop, *coord,
                     "turn 3 with enough text so turn 2 delta becomes "
                     "strictly pre-window during compaction")
              .has_value());

  // Compact the conversation, then run turn 4.
  REQUIRE(SubmitAndWaitPatch<CompactionFinished>(loop, *coord, CompactSession{})
              .has_value());
  REQUIRE(std::ranges::any_of(coord->Snapshot().records, [](const auto& r) {
    return r.record &&
           std::holds_alternative<CompactionBoundaryRecord>(*r.record);
  }));
  REQUIRE(PromptSync(loop, *coord, "turn 4").has_value());

  const auto reqs = rt.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 5U);
  const InferenceRequest& post_compact = reqs.back();
  SUBCASE("a section patch is folded into the system prompt") {
    CheckHas(post_compact.system, "RULE-AFTER-RELOAD");
    CheckLacks(post_compact.system, "RULE-BEFORE-COMPACT");
  }
  SUBCASE("a disabled skill stays announced") {
    REQUIRE_FALSE(post_compact.messages.empty());
    CheckContainsAll(post_compact.messages[0].content,
                     {"[Compaction summary]", "<system_reminder>", "beta"});
  }
}

TEST_CASE("PromptPrefix: a renamed or late-resolved model adds no delta") {
  PrefixInput before = MakeBaseStructuredInput();
  PrefixInput after = before;
  SUBCASE("the name resolves late") { before.model_name.clear(); }
  SUBCASE("the name is lost") { after.model_name.clear(); }
  SUBCASE("the name changes") { before.model_name = "Sonnet"; }
  SUBCASE("name and provider resolve late") {
    before.model_name.clear();
    before.model_provider.clear();
  }
  SUBCASE("name and provider are lost") {
    after.model_name.clear();
    after.model_provider.clear();
  }
  PromptPrefix prefix;
  (void)StageAndCommitOk(prefix, before);
  CHECK(StageOf(prefix, after).StagedRecord().empty());
}

TEST_CASE("PromptPrefix: a model or provider switch updates <model>") {
  PromptPrefix prefix;
  PrefixInput live = MakeBaseStructuredInput();
  (void)StageAndCommitOk(prefix, live);
  SUBCASE("another model") {
    live.model_id = "gpt-5";
    live.model_name = "GPT-5";
    live.model_provider = "openai";
  }
  SUBCASE("another provider") { live.model_provider = "bedrock"; }
  SUBCASE("another id of the same name") { live.model_id = "sonnet-4"; }
  const auto d = CommitDelta(prefix, live);
  REQUIRE(d.sections.size() == 1U);
  CHECK(d.sections[0].name == "model");
  REQUIRE(d.sections[0].value.has_value());
  CheckContainsAll(*d.sections[0].value, {live.model_id, live.model_provider});
}

TEST_CASE(
    "PromptPrefix E2E: changes during and after a tool batch share one delta") {
  SessionTestFixture f;
  REQUIRE(f.pipeline
              .RegisterTool(
                  MakeStaticDynamicTool("probe", "ok", ToolExposure::kDirect))
              .has_value());
  SessionTestFixture::Run run{
      f.loop,
      f.pipeline,
      {.turns = {ToolTurn({MakeToolCall("c1", "probe", "{}")}),
                 TextTurn("done")}},
      "one-delta-per-inference"};
  const auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
    const auto* patch = std::get_if<ReadModelPatch>(&ev);
    if (patch == nullptr) return;
    if (std::holds_alternative<ToolStarted>(patch->payload)) {
      CHECK(run.coordinator
                .Submit(SetDisabledSkills{.disabled_skills = {"alpha"}})
                .has_value());
    } else if (std::holds_alternative<ToolCompleted>(patch->payload)) {
      CHECK(run.coordinator
                .Submit(SetDisabledSkills{.disabled_skills = {"alpha", "beta"}})
                .has_value());
    }
  });
  REQUIRE(PromptSync(f.loop, run.coordinator, "go").has_value());
  const auto deltas = CollectAllDeltas(run.coordinator.Snapshot());
  REQUIRE(deltas.size() == 1U);
  CHECK(deltas[0].disabled_skills ==
        std::optional<std::vector<std::string>>{{"alpha", "beta"}});
}

TEST_CASE("PromptPrefix E2E: a failed branch switch keeps the old prefix") {
  SessionTestFixture f;
  TempDir sessions{};
  auto models =
      ModelRuntime::CreateMock({.turns = {TextTurn("one"), TextTurn("two")}});
  const auto coord =
      OpenDurableSession(f.loop, models, f.pipeline,
                         SessionOpenSpec::New("switch", sessions.Path()),
                         {.system_prompt = "SYS", .model = "mock-model"});
  REQUIRE(PromptSync(f.loop, *coord, "one").has_value());
  const std::string file = coord->Snapshot().session_locator;
  const std::string kept = file + ".kept";
  REQUIRE(::rename(file.c_str(), kept.c_str()) == 0);
  REQUIRE(::mkdir(file.c_str(), 0700) == 0);
  CHECK_FALSE(coord->Submit(SwitchBranch{.record_id = ""}).has_value());
  REQUIRE(::rmdir(file.c_str()) == 0);
  REQUIRE(::rename(kept.c_str(), file.c_str()) == 0);

  REQUIRE(PromptSync(f.loop, *coord, "two").has_value());
  const auto requests = models.Inference().RecordedRequests();
  REQUIRE(requests.size() == 2U);
  CHECK(requests[1].system == "SYS");
  CHECK(requests[1].tools == requests[0].tools);
  CHECK(requests[1].messages.size() == 3U);
}

namespace {

ToolPipeline::Config SearchConfig(const TempDir& ws) {
  return {.workspace_root = ws.Path(),
          .selection = {.cli_tools = std::vector<std::string>{
                            "read", "tool_search", "mcp__shop__order"}}};
}

DynamicTool MakeOrderTool(std::string description) {
  DynamicTool tool =
      MakeStaticDynamicTool("mcp__shop__order", "ok", ToolExposure::kDeferred);
  tool.schema.description = std::move(description);
  return tool;
}

MockTurn SearchTurn() {
  return ToolTurn(
      {MakeToolCall("ts", "tool_search", R"({"query":"customer order"})")});
}

}  // namespace

TEST_CASE("PromptPrefix E2E: an interrupted run keeps its promoted tool") {
  EventLoop loop{};
  TempDir ws{}, sessions{};
  std::string file;
  {
    ToolPipeline pipeline{loop, SearchConfig(ws)};
    REQUIRE(pipeline.RegisterTool(MakeOrderTool("customer order")).has_value());
    auto models = ModelRuntime::CreateMock({.turns = {SearchTurn()}});
    const auto coord = OpenDurableSession(
        loop, models, pipeline, SessionOpenSpec::New("abort", sessions.Path()),
        {.model = "mock-model"});
    const auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (patch && std::holds_alternative<ToolCompleted>(patch->payload)) {
        CHECK(coord->Submit(InterruptRun{}).has_value());
      }
    });
    CHECK_FALSE(PromptSync(loop, *coord, "find").has_value());
    file = coord->Snapshot().session_locator;
  }
  ToolPipeline pipeline{loop, SearchConfig(ws)};
  REQUIRE(pipeline.RegisterTool(MakeOrderTool("customer order")).has_value());
  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
  const auto coord = OpenDurableSession(
      loop, models, pipeline, SessionOpenSpec::Open(file, sessions.Path()),
      {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *coord, "again").has_value());
  CHECK(std::ranges::contains(models.Inference().RecordedRequests()[0].tools,
                              "mcp__shop__order", &ToolSchema::name));
}

TEST_CASE("PromptPrefix E2E: proactive compaction counts a promoted tool") {
  EventLoop loop{};
  TempDir ws{};
  ToolPipeline pipeline{loop, SearchConfig(ws)};
  REQUIRE(pipeline
              .RegisterTool(
                  MakeOrderTool("customer order " + std::string(48000, 'x')))
              .has_value());
  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("one"), SearchTurn(), TextTurn("summary"),
                 TextTurn("done")}});
  SessionCoordinator::Config cfg{.model = "mock-model"};
  cfg.compaction.context_window_tokens = 12000;
  cfg.compaction.reserve_tokens = 2000;
  cfg.compaction.keep_recent_tokens = 10;
  const auto coord =
      OpenInMemorySession(loop, models, pipeline, "count-tools", cfg);
  REQUIRE(PromptSync(loop, *coord, "one").has_value());
  REQUIRE(PromptSync(loop, *coord, "find").has_value());
  CHECK(std::ranges::any_of(coord->Snapshot().records, [](const auto& r) {
    return r.record &&
           std::holds_alternative<CompactionBoundaryRecord>(*r.record);
  }));
}

TEST_CASE("PromptPrefix E2E: rotating an MCP token mid-run adds no delta") {
  SessionTestFixture f;
  pike::testing::FakeMcpHttpServer http{f.loop};
  REQUIRE(http.ok());
  http.RequireBearer("first");
  auto server =
      MakeHttpMcpServer("rot", http.McpUrl(), ToolExposure::kDeferred);
  server.http.headers = {{"Authorization", "Bearer first"}};
  REQUIRE(f.pipeline
              .RegisterTool(
                  MakeStaticDynamicTool("probe", "ok", ToolExposure::kDirect))
              .has_value());
  TempDir cfg_dir{};
  SessionCoordinator::Config cfg{.model = "mock-model",
                                 .mcp = {.mode = SessionMcpMode::kExplicitOnly,
                                         .explicit_servers = {server}}};
  cfg.resources = TrustedResources(f.workspace, cfg_dir);
  SessionTestFixture::Run run{
      f.loop,
      f.pipeline,
      {.turns = {ToolTurn({MakeToolCall("c1", "probe", "{}")}),
                 TextTurn("done"), TextTurn("next")}},
      "rotate",
      cfg};
  REQUIRE(WaitForMcpStartup(f.loop, run.coordinator).has_value());
  const auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
    const auto* patch = std::get_if<ReadModelPatch>(&ev);
    if (!patch || !std::holds_alternative<ToolCompleted>(patch->payload)) {
      return;
    }
    http.RequireBearer("second");
    server.http.headers = {{"Authorization", "Bearer second"}};
    CHECK(run.coordinator
              .Submit(ReconcileMcpServers{
                  .operations = {McpReconcileOp{.server = server}}})
              .has_value());
  });
  REQUIRE(PromptSync(f.loop, run.coordinator, "go").has_value());
  REQUIRE(PumpUntil(
      f.loop,
      [&] {
        return http.CountRpcMethod("initialize") == 2 &&
               run.coordinator.Snapshot().mcp_servers[0].state ==
                   McpServerState::kConnected;
      },
      5s));
  REQUIRE(PromptSync(f.loop, run.coordinator, "next").has_value());
  CheckHas(run.models.Inference().RecordedRequests()[0].system, "mcp__rot");
  CHECK(CollectAllDeltas(run.coordinator.Snapshot()).empty());
}

TEST_CASE("PromptPrefix E2E: closing mid-run saves a promoted tool once") {
  using ClosesOn = bool (*)(const ReadModelPatchPayload&);
  ClosesOn closes_on = nullptr;
  SUBCASE("while the tool result is published") {
    closes_on = [](const ReadModelPatchPayload& p) {
      return std::holds_alternative<ToolCompleted>(p);
    };
  }
  SUBCASE("during the next inference") {
    closes_on = [](const ReadModelPatchPayload& p) {
      return std::holds_alternative<AssistantTextDelta>(p);
    };
  }
  SUBCASE("while the delta is published") {
    closes_on = [](const ReadModelPatchPayload& p) {
      const auto* added = std::get_if<RecordAppended>(&p);
      return added != nullptr &&
             std::holds_alternative<RuntimeContextDeltaRecord>(added->record);
    };
  }
  EventLoop loop{};
  TempDir ws{}, sessions{};
  std::string file;
  {
    ToolPipeline pipeline{loop, SearchConfig(ws)};
    REQUIRE(pipeline.RegisterTool(MakeOrderTool("customer order")).has_value());
    auto models =
        ModelRuntime::CreateMock({.turns = {SearchTurn(), TextTurn("done")}});
    auto coord = OpenDurableSession(
        loop, models, pipeline, SessionOpenSpec::New("quit", sessions.Path()),
        {.model = "mock-model"});
    const auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (coord && patch && closes_on(patch->payload)) {
        file = coord->Snapshot().session_locator;
        coord.reset();
      }
    });
    REQUIRE(coord->Submit(SubmitPrompt{.prompt = "find"}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return coord == nullptr; }, 5s));
  }
  ToolPipeline pipeline{loop, SearchConfig(ws)};
  REQUIRE(pipeline.RegisterTool(MakeOrderTool("customer order")).has_value());
  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
  const auto coord = OpenDurableSession(
      loop, models, pipeline, SessionOpenSpec::Open(file, sessions.Path()),
      {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *coord, "again").has_value());
  CHECK(std::ranges::contains(models.Inference().RecordedRequests()[0].tools,
                              "mcp__shop__order", &ToolSchema::name));
  CHECK(CollectAllDeltas(coord->Snapshot()).size() == 1U);
}

TEST_CASE(
    "PromptPrefix E2E: an interrupted MCP connect does not hide later "
    "servers") {
  SessionTestFixture f;
  pike::testing::FakeMcpHttpServer http{f.loop};
  REQUIRE(http.ok());
  const auto slow =
      MakeFakeStdioMcpServer("slow", "slow-init", ToolExposure::kDeferred);
  TempDir cfg_dir{};
  SessionCoordinator::Config cfg{
      .model = "mock-model", .mcp = {.mode = SessionMcpMode::kExplicitOnly}};
  cfg.resources = TrustedResources(f.workspace, cfg_dir);
  SessionTestFixture::Run run{f.loop,
                              f.pipeline,
                              {.turns = {TextTurn("one"), TextTurn("two")}},
                              "interrupted-connect",
                              cfg};
  REQUIRE(PromptSync(f.loop, run.coordinator, "one").has_value());
  REQUIRE(run.coordinator
              .Submit(ReconcileMcpServers{
                  .operations = {McpReconcileOp{.server = slow}}})
              .has_value());
  REQUIRE(run.coordinator.Submit(InterruptRun{}).has_value());

  REQUIRE(run.coordinator
              .Submit(ReconcileMcpServers{
                  .operations = {McpReconcileOp{
                      .server = MakeHttpMcpServer("good", http.McpUrl(),
                                                  ToolExposure::kDeferred)}}})
              .has_value());
  REQUIRE(PumpUntil(
      f.loop,
      [&] {
        return std::ranges::contains(run.coordinator.Snapshot().mcp_servers,
                                     McpServerState::kConnected,
                                     &McpServerSnapshot::state);
      },
      5s));
  CHECK(std::ranges::contains(run.coordinator.Snapshot().mcp_servers,
                              McpServerState::kFailed,
                              &McpServerSnapshot::state));
  REQUIRE(PromptSync(f.loop, run.coordinator, "two").has_value());
  const auto deltas = CollectAllDeltas(run.coordinator.Snapshot());
  REQUIRE(deltas.size() == 1U);
  CHECK(std::ranges::contains(deltas[0].sections, "mcp_servers",
                              &SystemPromptSectionDelta::name));
}

TEST_CASE(
    "PromptPrefix E2E: a prompt sent while switching to root has a prefix") {
  SessionTestFixture f;
  SessionTestFixture::Run run{f.loop,
                              f.pipeline,
                              {.turns = {TextTurn("one"), TextTurn("two")}},
                              "switch-reentry",
                              {.system_prompt = "SYS", .model = "mock-model"}};
  REQUIRE(PromptSync(f.loop, run.coordinator, "one").has_value());
  const auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
    const auto* patch = std::get_if<ReadModelPatch>(&ev);
    if (patch == nullptr) return;
    const auto* added = std::get_if<RecordAppended>(&patch->payload);
    if (added && std::holds_alternative<BranchHeadRecord>(added->record)) {
      CHECK(run.coordinator.Submit(SubmitPrompt{.prompt = "two"}).has_value());
    }
  });
  REQUIRE(run.coordinator.Submit(SwitchBranch{.record_id = ""}).has_value());
  REQUIRE(
      PumpUntil(f.loop, [&] { return !run.coordinator.HasActiveWork(); }, 5s));
  const auto requests = run.models.Inference().RecordedRequests();
  REQUIRE(requests.size() == 2U);
  CHECK(requests[1].system == "SYS");
  CHECK(requests[1].tools == requests[0].tools);
}

TEST_CASE(
    "PromptPrefix E2E: stopping while an MCP server reconnects keeps its "
    "tools") {
  bool destroy = false;
  SUBCASE("interrupt") {}
  SUBCASE("destroy") { destroy = true; }
  EventLoop loop{};
  TempDir ws{}, sessions{};
  pike::testing::FakeMcpHttpServer http{loop};
  REQUIRE(http.ok());
  http.RequireBearer("first");
  auto server = MakeHttpMcpServer("rot", http.McpUrl());
  server.http.headers = {{"Authorization", "Bearer first"}};
  const auto config = [&] {
    return SessionCoordinator::Config{
        .model = "mock-model",
        .mcp = {.mode = SessionMcpMode::kExplicitOnly,
                .explicit_servers = {server}}};
  };
  std::string file;
  {
    ToolPipeline pipeline{loop, {.workspace_root = ws.Path()}};
    REQUIRE(pipeline
                .RegisterTool(
                    MakeStaticDynamicTool("probe", "ok", ToolExposure::kDirect))
                .has_value());
    auto models = ModelRuntime::CreateMock(
        {.turns = {TextTurn("one"),
                   ToolTurn({MakeToolCall("c1", "probe", "{}")})}});
    auto coord = OpenDurableSession(
        loop, models, pipeline, SessionOpenSpec::New("rot", sessions.Path()),
        config());
    REQUIRE(WaitForMcpStartup(loop, *coord).has_value());
    REQUIRE(PromptSync(loop, *coord, "one").has_value());
    file = coord->Snapshot().session_locator;
    bool stopped = false;
    const auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (stopped || !patch ||
          !std::holds_alternative<ToolCompleted>(patch->payload)) {
        return;
      }
      stopped = true;
      http.RequireBearer("second");
      server.http.headers = {{"Authorization", "Bearer second"}};
      CHECK(coord
                ->Submit(ReconcileMcpServers{
                    .operations = {McpReconcileOp{.server = server}}})
                .has_value());
      if (destroy) {
        coord.reset();
      } else {
        CHECK(coord->Submit(InterruptRun{}).has_value());
      }
    });
    REQUIRE(coord->Submit(SubmitPrompt{.prompt = "go"}).has_value());
    REQUIRE(PumpUntil(
        loop, [&] { return stopped && (!coord || !coord->HasActiveWork()); },
        5s));
  }
  ToolPipeline pipeline{loop, {.workspace_root = ws.Path()}};
  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
  const auto coord = OpenDurableSession(
      loop, models, pipeline, SessionOpenSpec::Open(file, sessions.Path()),
      config());
  REQUIRE(WaitForMcpStartup(loop, *coord).has_value());
  REQUIRE(PromptSync(loop, *coord, "again").has_value());
  CHECK(std::ranges::contains(models.Inference().RecordedRequests()[0].tools,
                              "mcp__rot__echo", &ToolSchema::name));
}

TEST_CASE(
    "PromptPrefix E2E: a server that is still connecting does not hide "
    "others") {
  SessionTestFixture f;
  pike::testing::FakeMcpHttpServer http{f.loop};
  REQUIRE(http.ok());
  const auto deferred = [&](std::string name) {
    return MakeHttpMcpServer(std::move(name), http.McpUrl(),
                             ToolExposure::kDeferred);
  };
  TempDir cfg_dir{};
  SessionCoordinator::Config cfg{
      .model = "mock-model",
      .mcp = {
          .mode = SessionMcpMode::kExplicitOnly,
          .explicit_servers = {deferred("old"), MakeFakeStdioMcpServer(
                                                    "slow", "slow-init",
                                                    ToolExposure::kDeferred)}}};
  cfg.resources = TrustedResources(f.workspace, cfg_dir);
  SessionTestFixture::Run run{f.loop,
                              f.pipeline,
                              {.turns = {TextTurn("one"), TextTurn("two")}},
                              "slow-neighbour",
                              cfg};
  REQUIRE(PromptSync(f.loop, run.coordinator, "one").has_value());
  REQUIRE(run.coordinator
              .Submit(ReconcileMcpServers{
                  .operations = {{.kind = McpReconcileOpKind::kRemove,
                                  .server_name = "old"},
                                 {.server = deferred("good")}}})
              .has_value());
  const auto state_of = [&](std::string_view name) {
    const auto servers = run.coordinator.Snapshot().mcp_servers;
    const auto it = std::ranges::find(servers, name, &McpServerSnapshot::name);
    return it == servers.end() ? McpServerState::kDisabled : it->state;
  };
  REQUIRE(PumpUntil(
      f.loop, [&] { return state_of("good") == McpServerState::kConnected; },
      5s));
  REQUIRE(state_of("slow") == McpServerState::kConnecting);
  REQUIRE(PromptSync(f.loop, run.coordinator, "two").has_value());
  const auto deltas = CollectAllDeltas(run.coordinator.Snapshot());
  REQUIRE(deltas.size() == 1U);
  const std::string told = FormatContextDelta(deltas[0]);
  CheckContainsAll(told, {"mcp__good", "mcp__slow"});
  CheckLacks(told, "mcp__old");
}

TEST_CASE("PromptPrefix E2E: closing before an overflow compaction is safe") {
  SessionTestFixture f;
  auto pipeline = std::make_unique<ToolPipeline>(
      f.loop, ToolPipeline::Config{.workspace_root = f.workspace.Path()});
  auto models = std::make_unique<ModelRuntime>(ModelRuntime::CreateMock(
      {.turns = {MockTurn::Fail(ErrorCode::kContextLengthExceeded, "too long"),
                 TextTurn("summary")}}));
  auto coord = OpenInMemorySession(f.loop, *models, *pipeline, "overflow",
                                   {.model = "mock-model"});
  const auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
    const auto* patch = std::get_if<ReadModelPatch>(&ev);
    if (coord && patch &&
        std::holds_alternative<RecordAppended>(patch->payload)) {
      coord.reset();
      pipeline.reset();
      models.reset();
    }
  });
  REQUIRE(coord->Submit(SubmitPrompt{.prompt = "go"}).has_value());
  CHECK(PumpUntil(f.loop, [&] { return coord == nullptr; }, 5s));
}

TEST_CASE("PromptPrefix E2E: closing while an MCP connect is cancelled") {
  SessionTestFixture f;
  const auto slow = [](std::string name) {
    return McpReconcileOp{
        .server = MakeFakeStdioMcpServer(std::move(name), "slow-init",
                                         ToolExposure::kDeferred)};
  };
  auto models = ModelRuntime::CreateMock({});
  auto coord = OpenInMemorySession(
      f.loop, models, f.pipeline, "cancel-close",
      {.model = "mock-model", .mcp = {.mode = SessionMcpMode::kExplicitOnly}});
  REQUIRE(coord
              ->Submit(ReconcileMcpServers{
                  .operations = {slow("slow"), slow("other")}})
              .has_value());
  REQUIRE(coord
              ->Submit(
                  ManageMcp{.action = McpAction::kReconnect, .server = "other"})
              .has_value());
  const auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
    if (coord && std::holds_alternative<ReadModelPatch>(ev)) coord.reset();
  });
  (void)coord->Submit(InterruptRun{});
  CHECK(coord == nullptr);
}
