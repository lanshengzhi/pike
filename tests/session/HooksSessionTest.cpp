#include "MockProviderEnvironment.hpp"
#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace hooks_sess_test {

std::size_t CountHookDiagnostics(
    const std::vector<pike::config::ResourceDiagnostic>& diags) {
  return static_cast<std::size_t>(std::ranges::count_if(
      diags, [](const auto& d) { return d.scope == "hooks"; }));
}

bool HasHookDiagContaining(
    const std::vector<pike::config::ResourceDiagnostic>& diags,
    std::string_view needle) {
  return std::ranges::any_of(diags, [&](const auto& d) {
    return d.scope == "hooks" && (d.message.find(needle) != std::string::npos ||
                                  d.path.find(needle) != std::string::npos);
  });
}

bool HasResource(const std::vector<std::string>& resources,
                 std::string_view needle) {
  return std::ranges::find(resources, needle) != resources.end();
}

std::vector<pike::session::SessionGenesisRecord> GenesisRecords(
    const pike::session::ReadModelBase& snap) {
  std::vector<pike::session::SessionGenesisRecord> out;
  for (const auto& entry : snap.records) {
    if (entry.record &&
        std::holds_alternative<pike::session::SessionGenesisRecord>(
            *entry.record)) {
      out.push_back(
          std::get<pike::session::SessionGenesisRecord>(*entry.record));
    }
  }
  return out;
}

std::vector<std::string> GenesisIds(const pike::session::ReadModelBase& snap) {
  std::vector<std::string> out;
  for (const auto& entry : snap.records) {
    if (entry.record &&
        std::holds_alternative<pike::session::SessionGenesisRecord>(
            *entry.record)) {
      out.push_back(entry.id);
    }
  }
  return out;
}

pike::frontend::SessionSpec BaseChannelSpec(const std::string& ws,
                                            const std::string& config_dir) {
  pike::frontend::SessionSpec spec{};
  spec.session_mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  spec.cwd = ws;
  spec.config_dir = config_dir;
  spec.no_mcp = true;
  return spec;
}

}  // namespace hooks_sess_test

TEST_CASE(
    "HooksSession: SessionChannel open, reload, and set_project_trust "
    "diagnostics keep genesis frozen") {
  using namespace pike::test;
  using namespace hooks_sess_test;

  TempDir dir;
  const std::string ws = dir.Path() + "/ws", agent = dir.Path() + "/agent";
  CreateDirectories(ws);
  MockProviderEnvironment env{ws, agent};
  ScopedEnv home_env{"HOME", dir.Path() + "/home"};
  ScopedEnv sess_env{"PIKE_SESSION_DIR", dir.Path() + "/sessions"};
  ScopedEnv agent_dir_env{"PIKE_AGENT_DIR"};

  const std::string proj_hooks = ws + "/.pike/hooks.json";

  SUBCASE("no hooks files anywhere keeps ReadResources diagnostics clean") {
    pike::frontend::SessionChannel::Options opts{};
    opts.spec = BaseChannelSpec(ws, agent);
    auto ch = pike::frontend::SessionChannel::Open(std::move(opts));
    REQUIRE(ch.has_value());
    CHECK((*ch)->Snapshot().resources.diagnostics.empty());
    CHECK(CountHookDiagnostics((*ch)->Snapshot().resources.diagnostics) == 0U);

    REQUIRE(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
                **ch, pike::session::ReloadResources{})
                .has_value());
    CHECK((*ch)->Snapshot().resources.diagnostics.empty());
  }

  SUBCASE("untrusted skip, trust grant, invalid reload, untrust") {
    WriteFileWithParents(
        proj_hooks,
        R"({"hooks":{"pre_tool_use":[{"name":"p-ok","command":["ok"]}]}})");

    pike::frontend::SessionChannel::Options opts{};
    opts.spec = BaseChannelSpec(ws, agent);
    auto ch_res = pike::frontend::SessionChannel::Open(std::move(opts));
    REQUIRE(ch_res.has_value());
    auto ch = std::move(*ch_res);

    // At open: untrusted .pike/hooks.json skipped with diagnostic, trust state
    // undecided, detected local resource includes .pike/hooks.json.
    const auto& open_res = ch->Snapshot().resources;
    CHECK_FALSE(open_res.project_trusted);
    CHECK(open_res.project_trust_state == "undecided");
    CHECK(HasResource(open_res.detected_local_resources, ".pike/hooks.json"));
    CHECK(HasHookDiagContaining(open_res.diagnostics, proj_hooks));
    CHECK(HasHookDiagContaining(open_res.diagnostics, "not trusted"));
    CHECK_FALSE(HasHookDiagContaining(open_res.diagnostics, "invalid hook"));

    // Commit a prompt turn so SessionGenesisRecord is frozen.
    REQUIRE(SubmitPromptAndWait(ch->Loop(), *ch,
                                pike::session::SubmitPrompt{
                                    .prompt = "hello before trust changes"})
                .has_value());
    const auto genesis_before = GenesisRecords(ch->Snapshot());
    const auto genesis_ids_before = GenesisIds(ch->Snapshot());
    REQUIRE_FALSE(genesis_before.empty());
    const bool had_genesis_before = ch->Snapshot().has_committed_genesis;

    // set_project_trust untrusted -> trusted: project file now parsed, its
    REQUIRE(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
                *ch,
                pike::session::SetProjectTrust{
                    .action = pike::session::ProjectTrustAction::kTrust})
                .has_value());
    {
      const auto& r = ch->Snapshot().resources;
      CHECK(r.project_trusted);
      CHECK(r.project_trust_state == "trusted");
      CHECK(HasResource(r.detected_local_resources, ".pike/hooks.json"));
      CHECK_FALSE(HasHookDiagContaining(r.diagnostics, "not trusted"));
      CHECK_FALSE(HasHookDiagContaining(r.diagnostics, "invalid hook entry"));
    }

    // Fix project hooks.json on disk and /reload via slash command.
    WriteFileWithParents(
        proj_hooks,
        R"({"hooks":{"pre_tool_use":[{"name":"p-ok","command":["ok"]}]}})");
    REQUIRE(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
                *ch, pike::session::SubmitPrompt{.prompt = "/reload"})
                .has_value());
    CHECK(CountHookDiagnostics(ch->Snapshot().resources.diagnostics) == 0U);

    // Write invalid user hooks.json and /reload via ReloadResources command.
    WriteFileWithParents(
        agent + "/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"u-bad","command":[]}]}})");
    const auto generation = ch->Snapshot().resources.reload_generation;
    std::optional<pike::Status> status;
    const auto admitted = ch->Submit(pike::session::ReloadResources{
        .on_validated = [&](auto result) { status = std::move(result); }});
    if (admitted) {
      REQUIRE(PumpUntil(ch->Loop(), [&] { return status.has_value(); }));
      CHECK_FALSE(status->has_value());
    } else {
      CHECK(admitted.error().message.contains("invalid hook entry"));
    }
    CHECK(ch->Snapshot().resources.reload_generation == generation);
    WriteFile(agent + "/hooks.json", "{}");

    // set_project_trust trusted -> untrusted: project hooks skipped again.
    REQUIRE(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
                *ch,
                pike::session::SetProjectTrust{
                    .action = pike::session::ProjectTrustAction::kUntrust})
                .has_value());
    {
      const auto& r = ch->Snapshot().resources;
      CHECK_FALSE(r.project_trusted);
      CHECK(r.project_trust_state == "untrusted");
      CHECK(HasHookDiagContaining(r.diagnostics, "not trusted"));
    }

    // Session Genesis was never mutated by any hook reload / trust change.
    CHECK(GenesisRecords(ch->Snapshot()) == genesis_before);
    CHECK(GenesisIds(ch->Snapshot()) == genesis_ids_before);
    CHECK(ch->Snapshot().has_committed_genesis == had_genesis_before);
  }

  SUBCASE("session-only trust override transitions reload hook trust gate") {
    WriteFileWithParents(
        proj_hooks,
        R"({"hooks":{"pre_tool_use":[{"name":"only-proj","command":["./p.sh"]}]}})");
    pike::frontend::SessionChannel::Options opts{};
    opts.spec = BaseChannelSpec(ws, agent);
    auto ch_res = pike::frontend::SessionChannel::Open(std::move(opts));
    REQUIRE(ch_res.has_value());
    auto ch = std::move(*ch_res);
    CHECK(CountHookDiagnostics(ch->Snapshot().resources.diagnostics) == 1U);

    REQUIRE(
        SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
            *ch,
            pike::session::SetProjectTrust{
                .action = pike::session::ProjectTrustAction::kTrustSessionOnly})
            .has_value());
    CHECK(ch->Snapshot().resources.project_trusted);
    CHECK(ch->Snapshot().resources.project_trust_state == "trusted");
    CHECK(CountHookDiagnostics(ch->Snapshot().resources.diagnostics) == 0U);

    REQUIRE(SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
                *ch,
                pike::session::SetProjectTrust{
                    .action =
                        pike::session::ProjectTrustAction::kUntrustSessionOnly})
                .has_value());
    CHECK_FALSE(ch->Snapshot().resources.project_trusted);
    CHECK(ch->Snapshot().resources.project_trust_state == "untrusted");
    CHECK(CountHookDiagnostics(ch->Snapshot().resources.diagnostics) == 1U);
  }
}

TEST_CASE("HooksSession: invalid reloads retain the last working guard") {
  using namespace pike::test;
  using namespace pike::session;
  enum class Op : std::uint8_t { kInstall, kRemove, kCorrupt, kRevoke };
  property::Property<Op> property;
  property.generate = [](property::Rng& rng) {
    return static_cast<Op>(rng.Below(4));
  };
  property.print = [](Op op) {
    return std::string{op == Op::kInstall  ? "install"
                       : op == Op::kRemove ? "remove"
                       : op == Op::kRevoke ? "revoke"
                                           : "corrupt"};
  };
  property.run = [](const std::vector<Op>& ops) -> std::optional<std::string> {
    TempDir root;
    const auto config_dir = root.Path() + "/cfg";
    const auto path = config_dir + "/hooks.json";
    const auto project = root.Path() + "/.pike/hooks.json";
    CreateDirectories(config_dir);
    pike::config::ProjectTrustStore trust{config_dir};
    if (!trust.Set(root.Path(), pike::config::TrustDecision::kTrusted))
      return "cannot grant trust";
    WriteFileWithParents(
        project,
        R"({"hooks":{"pre_tool_use":[{"match":["write"],"command":["/bin/false"]}]}})");
    pike::EventLoop loop;
    pike::tools::ToolPipeline pipe{loop, {.workspace_root = root.Path()}};
    auto models = pike::ai::ModelRuntime::CreateMock({});
    auto spec = SessionOpenSpec::InMemory("guard-reload");
    spec.cwd = root.Path();
    SessionCoordinator::Config config{.model = "mock-model"};
    config.execution_policy = pike::tools::ExecutionPolicy::FullAccess();
    config.resources = pike::config::ResourceLoaderOptions{
        .cwd = root.Path(), .config_dir = config_dir};
    auto session = SessionCoordinator::Open(loop, models, pipe,
                                            std::move(config), std::move(spec));
    if (!session) return session.error().message;
    bool user_blocks = false;
    bool project_blocks = true;
    std::size_t step = 0;
    for (auto op : ops) {
      if (op == Op::kRevoke) {
        if (!trust.Set(root.Path(), pike::config::TrustDecision::kUntrusted))
          return "cannot revoke trust";
        project_blocks = false;
      }
      const bool invalid = op == Op::kCorrupt || op == Op::kRevoke;
      if (invalid) {
        WriteFile(path, "{");
      } else {
        user_blocks = op == Op::kInstall;
        WriteFile(
            path,
            user_blocks
                ? R"({"hooks":{"pre_tool_use":[{"match":["write"],"command":["/bin/false"]}]}})"
                : "{}");
      }
      const auto result = (*session)->Submit(ReloadResources{});
      if (result.has_value() == invalid) return "wrong reload result";
      const bool blocked = user_blocks || project_blocks;
      const auto name = std::to_string(++step);
      const std::vector<pike::tools::ToolCallRequest> calls{
          {.id = name,
           .name = "write",
           .arguments = "{\"path\":\"" + name + "\",\"content\":\"ok\"}"}};
      const auto outcomes = RunTaskSync(loop, pipe.ExecuteBatch(calls));
      if (outcomes.size() != 1 || outcomes.front().success == blocked ||
          std::filesystem::exists(root.Path() + "/" + name) == blocked) {
        return "write disagrees with the last valid configuration";
      }
    }
    return std::nullopt;
  };
  property::Check(property, {.runs = 30, .max_ops = 8});
  property::CheckExhaustive<Op>(
      property, {Op::kInstall, Op::kRemove, Op::kCorrupt, Op::kRevoke},
      {.depth = 3});
}

TEST_CASE(
    "HooksSession: SessionCoordinator direct open/reload/trust and hook "
    "overrides") {
  using namespace pike::test;
  using namespace hooks_sess_test;

  TempDir dir;
  const std::string ws = dir.Path() + "/ws", cdir = dir.Path() + "/config";
  CreateDirectories(ws);
  CreateDirectories(cdir);
  ScopedEnv home_env{"HOME", dir.Path() + "/home"};
  ScopedEnv cfg_env{"PIKE_CONFIG_DIR", cdir};
  ScopedEnv agent_dir_env{"PIKE_AGENT_DIR"};

  auto open_coord = [](pike::EventLoop& loop, pike::ai::ModelRuntime& models,
                       pike::tools::ToolPipeline& pipe,
                       pike::session::SessionCoordinator::Config cfg)
      -> std::unique_ptr<pike::session::SessionCoordinator> {
    auto spec = pike::session::SessionOpenSpec::InMemory("hooks-direct");
    spec.cwd = pipe.WorkspaceRoot();
    auto res = pike::session::SessionCoordinator::Open(
        loop, models, pipe, std::move(cfg), std::move(spec));
    return res.has_value() ? std::move(*res) : nullptr;
  };

  SUBCASE("cfg.resources unset: open and reload surface hook diagnostics") {
    WriteFileWithParents(cdir + "/hooks.json",
                         R"({"hooks":{"pre_tool_use":[{"command":[]}]}})");
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"ph","command":["ph"]}]}})");

    pike::EventLoop loop;
    pike::tools::ToolPipeline pipe{loop, {.workspace_root = ws}};
    auto models = pike::ai::ModelRuntime::CreateMock(
        {.turns = {TextTurn("ok"), TextTurn("ok again")}});
    CHECK(open_coord(loop, models, pipe, {.model = "mock-model"}) == nullptr);
    WriteFile(cdir + "/hooks.json", "{}");
    auto coord = open_coord(loop, models, pipe, {.model = "mock-model"});
    REQUIRE(coord != nullptr);
    CHECK(CountHookDiagnostics(coord->Snapshot().resources.diagnostics) == 1U);
    CHECK(HasHookDiagContaining(coord->Snapshot().resources.diagnostics,
                                "not trusted"));

    // Trust project via set_project_trust command.
    REQUIRE(SubmitAndWaitPatch<pike::session::ResourcesReloaded>(
                loop, *coord,
                pike::session::SetProjectTrust{
                    .action = pike::session::ProjectTrustAction::kTrust})
                .has_value());
    CHECK(coord->Snapshot().resources.project_trust_state == "trusted");
    CHECK_FALSE(HasHookDiagContaining(coord->Snapshot().resources.diagnostics,
                                      "not trusted"));
    CHECK_FALSE(HasHookDiagContaining(coord->Snapshot().resources.diagnostics,
                                      "invalid hook entry"));

    // Fix user file on disk and /reload clears diagnostics.
    WriteFileWithParents(cdir + "/hooks.json",
                         R"({"hooks":{"pre_tool_use":[{"command":["u"]}]}})");
    REQUIRE(SubmitAndWaitPatch<pike::session::ResourcesReloaded>(
                loop, *coord, pike::session::ReloadResources{})
                .has_value());
    CHECK(CountHookDiagnostics(coord->Snapshot().resources.diagnostics) == 0U);
  }

  SUBCASE("cfg.no_hooks suppresses hook loading and all hook diagnostics") {
    WriteFileWithParents(cdir + "/hooks.json", "not json");
    WriteFileWithParents(ws + "/.pike/hooks.json",
                         R"({"hooks":{"pre_tool_use":[{"command":["x"]}]}})");
    pike::EventLoop loop;
    pike::tools::ToolPipeline pipe{loop, {.workspace_root = ws}};
    auto models =
        pike::ai::ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
    pike::session::SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.no_hooks = true;
    auto coord = open_coord(loop, models, pipe, std::move(cfg));
    REQUIRE(coord != nullptr);
    CHECK(CountHookDiagnostics(coord->Snapshot().resources.diagnostics) == 0U);

    REQUIRE(SubmitAndWaitPatch<pike::session::ResourcesReloaded>(
                loop, *coord, pike::session::ReloadResources{})
                .has_value());
    CHECK(CountHookDiagnostics(coord->Snapshot().resources.diagnostics) == 0U);
  }

  SUBCASE("cfg.hooks_config_path explicit fail-fast on missing or invalid") {
    pike::EventLoop loop;
    pike::tools::ToolPipeline pipe{loop, {.workspace_root = ws}};
    auto models =
        pike::ai::ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});

    pike::session::SessionCoordinator::Config missing_cfg{};
    missing_cfg.model = "mock-model";
    missing_cfg.hooks_config_path = dir.Path() + "/absent-hooks.json";
    auto spec = pike::session::SessionOpenSpec::InMemory("hooks-missing");
    spec.cwd = ws;
    auto missing = pike::session::SessionCoordinator::Open(
        loop, models, pipe, std::move(missing_cfg), std::move(spec));
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == pike::ErrorCode::kNotFound);

    const std::string bad_file = dir.Path() + "/bad-hooks.json";
    WriteFileWithParents(
        bad_file,
        R"({"hooks":{"pre_tool_use":[{"command":["x"],"match":["("]}]}})");
    pike::session::SessionCoordinator::Config bad_cfg{};
    bad_cfg.model = "mock-model";
    bad_cfg.hooks_config_path = bad_file;
    auto spec2 = pike::session::SessionOpenSpec::InMemory("hooks-invalid");
    spec2.cwd = ws;
    auto bad = pike::session::SessionCoordinator::Open(
        loop, models, pipe, std::move(bad_cfg), std::move(spec2));
    REQUIRE_FALSE(bad.has_value());

    // Valid explicit path loads cleanly with zero diagnostics.
    WriteFileWithParents(
        bad_file,
        R"({"hooks":{"pre_tool_use":[{"name":"ex-ok","command":["ok"]}]}})");
    pike::session::SessionCoordinator::Config ok_cfg{};
    ok_cfg.model = "mock-model";
    ok_cfg.hooks_config_path = bad_file;
    auto spec3 = pike::session::SessionOpenSpec::InMemory("hooks-valid-ex");
    spec3.cwd = ws;
    auto ok = pike::session::SessionCoordinator::Open(
        loop, models, pipe, std::move(ok_cfg), std::move(spec3));
    REQUIRE(ok.has_value());
    CHECK(CountHookDiagnostics((*ok)->Snapshot().resources.diagnostics) == 0U);
  }

  SUBCASE("ResourceLoader fails fast on invalid hooks_config_path") {
    pike::config::ResourceLoaderOptions opts{};
    opts.cwd = ws;
    opts.config_dir = cdir;
    opts.hooks_config_path = dir.Path() + "/missing-explicit-hooks.json";
    pike::config::ResourceLoader loader{std::move(opts)};
    auto snap = loader.Reload();
    REQUIRE_FALSE(snap.has_value());
    CHECK(snap.error().code == pike::ErrorCode::kNotFound);
  }
}
