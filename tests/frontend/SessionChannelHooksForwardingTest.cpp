#include <doctest/doctest.h>

#include "MockProviderEnvironment.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"

#include <sys/stat.h>

#include <filesystem>
#include <memory>
#include <string>

namespace {

using namespace pike;
using namespace pike::test;

struct ChannelHookEnv {
  TempDir dir{};
  std::string ws;
  std::string agent;
  std::string hits;
  MockProviderEnvironment mock_env;
  ScopedEnv home_env;
  ScopedEnv sess_env;
  ScopedEnv agent_dir_env;
  ScopedEnv depth_env;

  ChannelHookEnv()
      : ws(dir.Path() + "/ws"),
        agent(dir.Path() + "/agent"),
        hits(dir.Path() + "/hits.log"),
        mock_env(ws, agent),
        home_env("HOME", dir.Path() + "/home"),
        sess_env("PIKE_SESSION_DIR", dir.Path() + "/sessions"),
        agent_dir_env("PIKE_AGENT_DIR"),
        depth_env("PIKE_HOOK_DEPTH", std::nullopt) {
    CreateDirectories(ws);
  }

  std::string WriteMarkerScript(std::string_view name,
                                std::string_view marker) const {
    const std::string path = dir.Path() + "/" + std::string{name} + ".sh";
    WriteFile(path, "#!/bin/sh\nprintf '" + std::string{marker} + "\\n' >> \"" +
                        hits + "\"\nexit 0\n");
    REQUIRE(::chmod(path.c_str(), 0755) == 0);
    return path;
  }

  void WriteUserHooks(const std::string& script) const {
    WriteFileWithParents(
        agent + "/hooks.json",
        R"({"hooks":{"user_prompt_submit":[{"name":"user-h","command":[")" +
            script + R"("]}]}})");
  }

  void WriteProjectHooks(const std::string& script) const {
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"hooks":{"user_prompt_submit":[{"name":"proj-h","command":[")" +
            script + R"("]}]}})");
    REQUIRE(pike::config::ProjectTrustStore{agent}
                .Set(ws, pike::config::TrustDecision::kTrusted)
                .has_value());
  }

  std::unique_ptr<pike::frontend::SessionChannel> OpenOk(
      const pike::frontend::SessionSpec& spec) const {
    pike::frontend::SessionChannel::Options opts{};
    opts.spec = spec;
    auto ch = pike::frontend::SessionChannel::Open(std::move(opts));
    if (!ch.has_value()) {
      FAIL("SessionChannel::Open failed: " << ch.error().Format());
    }
    return std::move(*ch);
  }

  pike::frontend::SessionSpec BaseSpec() const {
    pike::frontend::SessionSpec spec{};
    spec.session_mode = pike::session::SessionOpenSpec::Mode::kInMemory;
    spec.cwd = ws;
    spec.config_dir = agent;
    spec.no_mcp = true;
    return spec;
  }
};

}  // namespace

TEST_CASE(
    "SessionChannel hooks: no_hooks rejects conflicts and survives reload") {
  ChannelHookEnv e;
  e.WriteUserHooks(e.WriteMarkerScript("user", "user"));
  e.WriteProjectHooks(e.WriteMarkerScript("proj", "project"));
  const std::string exp_script = e.WriteMarkerScript("exp", "explicit");
  const std::string exp_json = e.dir.Path() + "/explicit-hooks.json";
  WriteFile(exp_json,
            R"({"hooks":{"user_prompt_submit":[{"name":"exp-h","command":[")" +
                exp_script + R"("]}]}})");

  SUBCASE("no_hooks alone suppresses discovery across reload") {
    auto spec = e.BaseSpec();
    spec.no_hooks = true;
    auto ch = e.OpenOk(spec);
    REQUIRE(pike::test::PromptSync(ch->Loop(), *ch, "first").has_value());
    CHECK_FALSE(std::filesystem::exists(e.hits));

    // Reload and trust changes preserve the explicit opt-out.
    REQUIRE(
        pike::test::SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
            *ch, pike::session::ReloadResources{})
            .has_value());
    REQUIRE(
        pike::test::SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
            *ch,
            pike::session::SetProjectTrust{
                .action = pike::session::ProjectTrustAction::kTrust})
            .has_value());
    REQUIRE(pike::test::PromptSync(ch->Loop(), *ch, "second").has_value());
    CHECK_FALSE(std::filesystem::exists(e.hits));
  }

  SUBCASE("no_hooks conflicts with an explicit file") {
    for (const auto& path : {exp_json, e.dir.Path() + "/missing.json"}) {
      pike::frontend::SessionChannel::Options opts{};
      opts.spec = e.BaseSpec();
      opts.spec.no_hooks = true;
      opts.spec.hooks_config_path = path;
      const auto channel =
          pike::frontend::SessionChannel::Open(std::move(opts));
      REQUIRE_FALSE(channel.has_value());
      CHECK(channel.error().code == pike::ErrorCode::kInvalidArgument);
      CHECK_FALSE(std::filesystem::exists(e.hits));
    }
  }
}

TEST_CASE(
    "SessionChannel hooks: explicit hooks_config_path overrides discovery") {
  ChannelHookEnv e;
  e.WriteUserHooks(e.WriteMarkerScript("user", "user"));
  e.WriteProjectHooks(e.WriteMarkerScript("proj", "project"));
  const std::string exp_script = e.WriteMarkerScript("exp", "explicit");
  const std::string exp_json = e.ws + "/explicit-hooks.json";
  WriteFile(exp_json,
            R"({"hooks":{"user_prompt_submit":[{"name":"exp-h","command":[")" +
                exp_script + R"("]}]}})");

  // Relative hooks_config_path resolves against session cwd (workspace root).
  auto spec = e.BaseSpec();
  spec.hooks_config_path = "./explicit-hooks.json";
  auto ch = e.OpenOk(spec);
  REQUIRE(pike::test::PromptSync(ch->Loop(), *ch, "run explicit").has_value());
  CHECK(pike::test::ReadFileOrEmpty(e.hits) == "explicit\n");

  // Mutate default user hooks.json on disk and /reload: explicit override is
  // immutable creation config so explicit hook still runs and user never does.
  e.WriteUserHooks(e.WriteMarkerScript("user2", "user-after-reload"));
  REQUIRE(
      pike::test::SubmitChannelAndWaitPatch<pike::session::ResourcesReloaded>(
          *ch, pike::session::ReloadResources{})
          .has_value());
  REQUIRE(pike::test::PromptSync(ch->Loop(), *ch, "run explicit again")
              .has_value());
  CHECK(pike::test::ReadFileOrEmpty(e.hits) == "explicit\nexplicit\n");
}

TEST_CASE(
    "SessionChannel hooks: invalid hooks_config_path fails fast on open") {
  ChannelHookEnv e;
  e.WriteUserHooks(e.WriteMarkerScript("user", "user"));
  const std::string capture_dir = e.dir.Path() + "/capture";
  ScopedEnv cap_env{"PIKE_MOCK_CAPTURE_DIR", capture_dir};

  const std::string missing = e.dir.Path() + "/missing-hooks.json";
  const std::string malformed = e.dir.Path() + "/malformed-hooks.json";
  WriteFile(malformed, "{not valid json!!");
  const std::string bad_entry = e.dir.Path() + "/bad-entry-hooks.json";
  WriteFile(bad_entry, R"({"hooks":{"user_prompt_submit":[{"command":[]}]}})");
  const std::string bad_matcher = e.dir.Path() + "/bad-matcher-hooks.json";
  WriteFile(bad_matcher,
            R"({"hooks":{"pre_tool_use":[{"command":["x"],"match":["("]}]}})");

  for (const auto& [path, code] :
       std::initializer_list<std::pair<std::string, pike::ErrorCode>>{
           {missing, pike::ErrorCode::kNotFound},
           {malformed, pike::ErrorCode::kParseError},
           {bad_entry, pike::ErrorCode::kInvalidArgument},
           {bad_matcher, pike::ErrorCode::kInvalidArgument},
       }) {
    CAPTURE(path);
    auto spec = e.BaseSpec();
    spec.hooks_config_path = path;
    pike::frontend::SessionChannel::Options opts{};
    opts.spec = std::move(spec);
    auto ch = pike::frontend::SessionChannel::Open(std::move(opts));
    REQUIRE_FALSE(ch.has_value());
    CHECK(ch.error().code == code);
    CHECK_FALSE(std::filesystem::exists(e.hits));
  }

  // Fail-fast happened before any model inference request was sent.
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(capture_dir, ec));
}
