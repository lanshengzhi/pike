#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hooks_cfg_test {

using pike::config::DiagnosticSeverity;
using pike::config::HookErrorPolicy;
using pike::config::HookMatcher;
using pike::config::HooksConfig;
using pike::config::HookSource;
using pike::config::HookSourceName;
using pike::config::LoadHooksConfig;
using pike::config::LoadHooksConfigOptions;

const pike::config::HookDefinition* FindHookByName(
    const std::vector<pike::config::HookDefinition>& hooks,
    std::string_view name) {
  for (const auto& h : hooks) {
    if (h.name == name) return &h;
  }
  return nullptr;
}

bool HasDiagnosticWithSubstr(
    const std::vector<pike::config::ResourceDiagnostic>& diags,
    std::string_view needle) {
  return std::ranges::any_of(diags, [&](const auto& d) {
    return d.message.find(needle) != std::string::npos ||
           d.path.find(needle) != std::string::npos;
  });
}

std::vector<const pike::config::ResourceDiagnostic*> HookDiagnostics(
    const std::vector<pike::config::ResourceDiagnostic>& diags) {
  std::vector<const pike::config::ResourceDiagnostic*> out;
  for (const auto& d : diags) {
    if (d.scope == "hooks") out.push_back(&d);
  }
  return out;
}

}  // namespace hooks_cfg_test

TEST_CASE("HooksConfig: HookMatcher exact names and groups") {
  using namespace pike::config;
  using hooks_cfg_test::HookMatcher;
  using hooks_cfg_test::HookSourceName;

  SUBCASE("tier 1: omitted, empty, and wildcard match all targets") {
    for (std::string_view pat : {std::string_view{}, std::string_view{"*"}}) {
      auto m = HookMatcher::Compile(pat);
      REQUIRE(m.has_value());
      CHECK(m->Matches("edit"));
      CHECK(m->Matches("edit_many"));
      CHECK(m->Matches("mcp__github__create_issue"));
      CHECK(m->Matches("manual"));
      CHECK(m->Matches(""));
      CHECK(m->Matches("anything at all"));
    }
    CHECK(HookMatcher{}.Matches("bash"));
    CHECK(HookMatcher{} == HookMatcher::Compile("*").value());
  }

  SUBCASE("tier 2: exact literal and | alternation never substring-match") {
    auto single = HookMatcher::Compile("edit");
    REQUIRE(single.has_value());
    CHECK(single->Matches("edit"));
    CHECK_FALSE(single->Matches("edit_many"));
    CHECK_FALSE(single->Matches("my_edit"));
    CHECK_FALSE(single->Matches("Edit"));
    CHECK_FALSE(single->Matches("EDIT"));
    CHECK_FALSE(single->Matches(""));
    CHECK_FALSE(single->Matches(" edit"));

    auto alt = HookMatcher::Compile("edit|write|edit_many");
    REQUIRE(alt.has_value());
    CHECK(alt->Matches("edit"));
    CHECK(alt->Matches("write"));
    CHECK(alt->Matches("edit_many"));
    CHECK_FALSE(alt->Matches("edit_m"));
    CHECK_FALSE(alt->Matches("write_all"));
    CHECK_FALSE(alt->Matches("read"));

    // Boundary characters of [A-Za-z0-9_|]+: digits, case, underscores, '|'.
    auto ids = HookMatcher::Compile("A1_b2|Z9|tool_123");
    REQUIRE(ids.has_value());
    CHECK(ids->Matches("A1_b2"));
    CHECK(ids->Matches("Z9"));
    CHECK(ids->Matches("tool_123"));
    CHECK_FALSE(ids->Matches("a1_b2"));
    CHECK_FALSE(ids->Matches("tool_12"));

    CHECK_FALSE(HookMatcher::Compile("edit|write|").has_value());
  }
  SUBCASE("MCP group matches only the named service") {
    const auto group = HookMatcher::Compile("mcp__demo__*");
    REQUIRE(group.has_value());
    CHECK(group->Matches("mcp__demo__read", "demo"));
    CHECK_FALSE(group->Matches("mcp__demo2__read", "demo2"));
    CHECK_FALSE(group->Matches("mcp__demo__nested__read", "demo__nested"));
    const auto all = HookMatcher::Compile("mcp__*");
    REQUIRE(all.has_value());
    CHECK(all->Matches("mcp__demo__nested__read", "demo__nested"));
    CHECK_FALSE(all->Matches("write"));
  }
  SUBCASE("no regular expressions or arbitrary prefixes") {
    for (auto pattern : {"^edit$", "read.*", "[", "write*", "edit||write"}) {
      CHECK_FALSE(HookMatcher::Compile(pattern).has_value());
    }
  }
}

TEST_CASE("HooksConfig: error policies") {
  using pike::config::HookErrorPolicy;
  CHECK(pike::config::HookErrorPolicyName(HookErrorPolicy::kWarn) == "warn");
  CHECK(pike::config::HookErrorPolicyName(HookErrorPolicy::kDeny) == "deny");
  CHECK_FALSE(pike::config::ParseHookErrorPolicy("ignore").has_value());
}

TEST_CASE("HooksConfig: discovery merging, provenance, and defaults") {
  using namespace pike::config;
  using namespace pike::test;
  namespace hooks = hooks_cfg_test;

  IsolatedConfigEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/ws";
  CreateDirectories(ws);
  CreateDirectories(cdir);

  SUBCASE("empty config_dir resolves via PIKE_CONFIG_DIR environment") {
    ScopedEnv cfg_env{"PIKE_CONFIG_DIR", cdir};
    WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"env-cfg","command":["ec"]}]}})");
    const auto res = LoadHooksConfig({.cwd = ws, .project_trusted = false});
    REQUIRE(res.has_value());
    REQUIRE(res->config.pre_tool_use.size() == 1U);
    CHECK(res->config.pre_tool_use[0].name == "env-cfg");
    CHECK(res->config.pre_tool_use[0].source == HookSource::kUser);
  }

  SUBCASE("no hooks.json files anywhere emits zero diagnostics and no hooks") {
    const auto res = LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = true});
    REQUIRE(res.has_value());
    CHECK(res->diagnostics.empty());
    CHECK(res->config.pre_tool_use.empty());
    CHECK(res->config.post_tool_use.empty());
    CHECK(res->config.user_prompt_submit.empty());
    CHECK(res->config.pre_compact.empty());
    CHECK(res->config.stop.empty());
    CHECK(res->config.max_stop_continuations == 3U);
  }

  SUBCASE("user then project order with per-event defaults and provenance") {
    WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"hooks":{)"
        R"("pre_tool_use":[{"name":"u1","command":["guard"],"match":["edit","write"]},{"command":["/bin/audit"]}],)"
        R"("post_tool_use":[{"command":["post-fmt"],"timeout_ms":1234,"env":{"FMT_MODE":"fast"}}],)"
        R"("user_prompt_submit":[{"command":["prompt-gate"]}],)"
        R"("pre_compact":[{"command":["compact-guide"]}],)"
        R"("stop":[{"command":["stop-gate"]}]}})");
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"max_stop_continuations":7,"hooks":{)"
        R"("pre_tool_use":[{"name":"p1","command":["p-guard"]}],)"
        R"("stop":[{"command":["p-stop"]}]}})");

    const auto res = LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = true});
    REQUIRE(res.has_value());
    CHECK(res->diagnostics.empty());
    const HooksConfig& cfg = res->config;
    REQUIRE(cfg.pre_tool_use.size() == 3U);
    CHECK(cfg.pre_tool_use[0].name == "u1");
    CHECK(cfg.pre_tool_use[0].source == HookSource::kUser);
    CHECK(cfg.pre_tool_use[0].source_path == cdir + "/hooks.json");
    CHECK(cfg.pre_tool_use[0].match ==
          std::vector<std::string>{"edit", "write"});
    CHECK(cfg.pre_tool_use[0].command == std::vector<std::string>{"guard"});
    CHECK(cfg.pre_tool_use[0].timeout_ms == 2000U);
    CHECK(cfg.pre_tool_use[0].on_error == HookErrorPolicy::kDeny);
    CHECK(cfg.pre_tool_use[0].Matches("write"));
    CHECK_FALSE(cfg.pre_tool_use[0].Matches("read"));

    // Omitted name defaults to basename of command[0].
    CHECK(cfg.pre_tool_use[1].name == "audit");
    CHECK(cfg.pre_tool_use[1].command ==
          std::vector<std::string>{"/bin/audit"});
    CHECK(cfg.pre_tool_use[1].match.empty());
    CHECK(cfg.pre_tool_use[1].Matches("bash"));

    CHECK(cfg.pre_tool_use[2].name == "p1");
    CHECK(cfg.pre_tool_use[2].source == HookSource::kProject);
    CHECK(cfg.pre_tool_use[2].source_path == ws + "/.pike/hooks.json");
    CHECK(cfg.pre_tool_use[2].on_error == HookErrorPolicy::kDeny);
    CHECK(cfg.pre_tool_use[2].timeout_ms == 2000U);

    REQUIRE(cfg.post_tool_use.size() == 1U);
    CHECK(cfg.post_tool_use[0].timeout_ms == 1234U);
    CHECK(cfg.post_tool_use[0].env.at("FMT_MODE") == "fast");

    REQUIRE(cfg.user_prompt_submit.size() == 1U);
    CHECK(cfg.user_prompt_submit[0].timeout_ms == 2000U);
    REQUIRE(cfg.pre_compact.size() == 1U);
    CHECK(cfg.pre_compact[0].timeout_ms == 2000U);
    REQUIRE(cfg.stop.size() == 2U);
    CHECK(cfg.stop[0].source == HookSource::kUser);
    CHECK(cfg.stop[0].timeout_ms == 30000U);
    CHECK(cfg.stop[1].source == HookSource::kProject);
    CHECK(cfg.stop[1].timeout_ms == 30000U);

    CHECK(cfg.max_stop_continuations == 3U);
  }

  SUBCASE(
      "max_stop_continuations default 3, explicit 0 prevents continuations, "
      "user kept") {
    WriteFileWithParents(cdir + "/hooks.json",
                         R"({"max_stop_continuations":0,"hooks":{}})");
    WriteFileWithParents(ws + "/.pike/hooks.json",
                         R"({"hooks":{"stop":[{"command":["s"]}]}})");
    const auto res = LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = true});
    REQUIRE(res.has_value());
    CHECK(res->config.max_stop_continuations == 0U);
    CHECK(res->config.stop.size() == 1U);

    WriteFileWithParents(ws + "/.pike/hooks.json",
                         R"({"max_stop_continuations":0,"hooks":{}})");
    const auto zero = LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = true});
    REQUIRE(zero.has_value());
    CHECK(zero->config.max_stop_continuations == 0U);
  }

  SUBCASE("relative command[0] containing slash resolves to file base dir") {
    WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"hooks":{"pre_tool_use":[)"
        R"({"name":"rel_user","command":["./bin/check.sh","--flag"]},)"
        R"({"command":["bare_cmd","arg1"]},)"
        R"({"command":["/usr/bin/env","sh"]}]}})");
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"command":["scripts/fmt.sh"]}]}})");

    const auto res = LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = true});
    REQUIRE(res.has_value());
    const auto& pre = res->config.pre_tool_use;
    REQUIRE(pre.size() == 4U);
    CHECK(pre[0].command ==
          std::vector<std::string>{cdir + "/bin/check.sh", "--flag"});
    CHECK(pre[0].name == "rel_user");
    CHECK(pre[1].name == "bare_cmd");
    CHECK(pre[1].command == std::vector<std::string>{"bare_cmd", "arg1"});
    CHECK(pre[2].command == std::vector<std::string>{"/usr/bin/env", "sh"});
    CHECK(pre[3].command ==
          std::vector<std::string>{ws + "/.pike/scripts/fmt.sh"});
    CHECK(pre[3].name == "fmt.sh");
  }
}

TEST_CASE("HooksConfig: Project Trust gating and trust-requiring detection") {
  using namespace pike::config;
  using namespace pike::test;
  namespace hooks = hooks_cfg_test;

  IsolatedConfigEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/repo";
  CreateDirectories(ws);
  WriteFileWithParents(
      cdir + "/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"command":["user-h"]}]}})");
  const std::string proj_hooks = ws + "/.pike/hooks.json";
  WriteFileWithParents(
      proj_hooks, R"({"hooks":{"pre_tool_use":[{"command":["proj-h"]}]}})");

  CHECK(DetectTrustRequiringProjectResources(ws) ==
        std::vector<std::string>{".pike/hooks.json"});
  CHECK(HasTrustRequiringProjectResources(ws));
  const auto trust =
      ResolveProjectTrust({.cwd = ws, .config_dir = cdir, .has_ui = false});
  CHECK_FALSE(trust.trusted);
  CHECK(trust.state == "undecided");
  CHECK(trust.detected_local_resources ==
        std::vector<std::string>{".pike/hooks.json"});

  SUBCASE("untrusted project hooks skipped with diagnostic, user still load") {
    const auto res = LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = false});
    REQUIRE(res.has_value());
    REQUIRE(res->config.pre_tool_use.size() == 1U);
    CHECK(res->config.pre_tool_use[0].source == HookSource::kUser);
    const auto hd = hooks::HookDiagnostics(res->diagnostics);
    REQUIRE(hd.size() == 1U);
    CHECK(hd[0]->severity == DiagnosticSeverity::kWarning);
    CHECK(hd[0]->path == proj_hooks);
    CHECK(hd[0]->message.find("trust") != std::string::npos);
  }

  SUBCASE("trusted project hooks merge after user with source project") {
    const auto res = LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = true});
    REQUIRE(res.has_value());
    CHECK(res->diagnostics.empty());
    REQUIRE(res->config.pre_tool_use.size() == 2U);
    CHECK(res->config.pre_tool_use[0].source == HookSource::kUser);
    CHECK(res->config.pre_tool_use[1].source == HookSource::kProject);
    CHECK(res->config.pre_tool_use[1].command ==
          std::vector<std::string>{"proj-h"});
  }

  SUBCASE("only hooks.json order within kTrustResources is stable") {
    WriteFileWithParents(ws + "/.pike/config.json", R"({"default_model":"m"})");
    const auto detected = DetectTrustRequiringProjectResources(ws);
    REQUIRE(detected.size() == 2U);
    CHECK(detected[0] == ".pike/config.json");
    CHECK(detected[1] == ".pike/hooks.json");
  }
}

TEST_CASE("HooksConfig: invalid applicable documents reject the whole load") {
  using namespace hooks_cfg_test;
  using namespace pike::test;
  TempDir dir;
  const auto user = dir.Path() + "/cfg/hooks.json";
  const auto project = dir.Path() + "/.pike/hooks.json";
  const auto opts = LoadHooksConfigOptions{.cwd = dir.Path(),
                                           .config_dir = dir.Path() + "/cfg",
                                           .project_trusted = true};
  const std::string valid =
      R"({"hooks":{"pre_tool_use":[{"command":["true"]}]}})";
  for (
      const auto& invalid : std::vector<std::string>{
          "{",
          "[]",
          R"({"hooks":{"pre_tool_use":[{"command":["true"],"match":["wriet"]}]}})",
          R"({"hooks":{"pre_tool_use":[],"pre_tool_use":[]}})",
          R"({"hooks":{"pre_tool":[]}})",
          R"({"typo":true})",
          R"({"max_stop_continuations":-1})",
          R"({"hooks":{"stop":{}}})",
          R"({"max_stop_continuations":33})",
          R"({"hooks":{"stop":[{"command":["true"],"match":["write"]}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["true"],"match":[]}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["true"],"matcher":"write"}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["true"],"status_message":"check"}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["true"],"on_error":"deny"}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["true"],"command":["false"]}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["true"],"sandbox":{"writable_paths":[],"enabled":false}}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["ok"]},{"command":[]}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["x"],"on_error":"ignore"}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["x"],"on_error":"warn"}]}})",
          R"({"hooks":{"pre_tool_use":[{"command":["x"],"match":["^write$"]}]}})",
          R"({"hooks":{"stop":[{"command":["x"],"env":{"PIKE_HOOK_DEPTH":"0"}}]}})",
          std::string(1U << 20, ' ') + "{}"}) {
    WriteFileWithParents(user, invalid);
    WriteFileWithParents(project, valid);
    CHECK_FALSE(LoadHooksConfig(opts).has_value());
    WriteFile(user, valid);
    WriteFile(project, invalid);
    CHECK_FALSE(LoadHooksConfig(opts).has_value());
  }
}

TEST_CASE("HooksConfig: explicit override fail-fast and no_hooks") {
  using namespace pike::config;
  using namespace pike::test;
  namespace hooks = hooks_cfg_test;

  IsolatedConfigEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/ws";
  CreateDirectories(ws);
  WriteFileWithParents(
      cdir + "/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"command":["user-h"]}]}})");
  WriteFileWithParents(
      ws + "/.pike/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"command":["proj-h"]}]}})");

  SUBCASE("explicit file replaces user and project discovery") {
    const std::string exp_path = env.Root() + "/custom/my-hooks.json";
    WriteFileWithParents(
        exp_path,
        R"({"max_stop_continuations":5,"hooks":{"pre_tool_use":[{"command":["./rel-tool"]},{"command":["p"]}]}})");
    const auto res = LoadHooksConfig({
        .cwd = ws,
        .config_dir = cdir,
        .project_trusted = false,  // even untrusted workspace uses explicit
        .explicit_path = exp_path,
    });
    REQUIRE(res.has_value());
    CHECK(res->config.max_stop_continuations == 5U);
    REQUIRE(res->config.pre_tool_use.size() == 2U);
    CHECK(res->config.pre_tool_use[0].source == HookSource::kExplicit);
    CHECK(res->config.pre_tool_use[0].source_path ==
          pike::config::ResolvePath(exp_path));
    CHECK(res->config.pre_tool_use[0].command ==
          std::vector<std::string>{env.Root() + "/custom/rel-tool"});
    CHECK(res->config.pre_tool_use[1].on_error == HookErrorPolicy::kDeny);
    // Untrusted discovery files are not consulted at all in explicit mode.
    CHECK(res->diagnostics.empty());
  }

  SUBCASE("explicit missing file fails fast with kNotFound") {
    const auto res = LoadHooksConfig({
        .cwd = ws,
        .config_dir = cdir,
        .project_trusted = true,
        .explicit_path = env.Root() + "/does-not-exist.json",
    });
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kNotFound);
  }

  SUBCASE("explicit invalid files and entries fail fast") {
    const std::string bad_path = env.Root() + "/bad-hooks.json";
    const std::vector<std::string> bad_docs{
        R"({"hooks":{"pre_tool_use":[)",
        R"([1])",
        R"({"hooks":[]})",
        R"({"hooks":{"pre_tool_use":{}}})",
        R"({"hooks":{"pre_tool_use":[{}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":[]}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":[""]}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":["x"],"timeout_ms":0}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":["x"],"timeout_ms":-5}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":["x"],"match":["["]}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":["x"],"on_error":"bogus"}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":["x"],"extra":1}]}})",
        R"({"hooks":{"pre_tool_use":[{"command":["ok"]},{"command":[]} ]}})",
    };
    for (const auto& doc : bad_docs) {
      CAPTURE(doc);
      WriteFileWithParents(bad_path, doc);
      const auto res = LoadHooksConfig({
          .cwd = ws,
          .config_dir = cdir,
          .project_trusted = true,
          .explicit_path = bad_path,
      });
      REQUIRE_FALSE(res.has_value());
      CHECK((res.error().code == pike::ErrorCode::kInvalidArgument ||
             res.error().code == pike::ErrorCode::kParseError));
    }
  }

  SUBCASE("advisory events reject on_error deny") {
    const std::string path = env.Root() + "/advisory.json";
    WriteFileWithParents(
        path,
        R"({"hooks":{"post_tool_use":[{"command":["fmt"],"on_error":"deny"}]}})");
    CHECK_FALSE(
        LoadHooksConfig({.cwd = ws, .explicit_path = path}).has_value());
  }

  SUBCASE("no_hooks disables all hooks with empty diagnostics") {
    const auto res = LoadHooksConfig({
        .cwd = ws,
        .config_dir = cdir,
        .project_trusted = false,
        .no_hooks = true,
    });
    REQUIRE(res.has_value());
    CHECK(res->config.pre_tool_use.empty());
    CHECK(res->config.post_tool_use.empty());
    CHECK(res->config.user_prompt_submit.empty());
    CHECK(res->config.pre_compact.empty());
    CHECK(res->config.stop.empty());
    CHECK(res->diagnostics.empty());

    const auto explicit_disabled = LoadHooksConfig({
        .cwd = ws,
        .config_dir = cdir,
        .no_hooks = true,
        .explicit_path = env.Root() + "/missing-explicit.json",
    });
    CHECK_FALSE(explicit_disabled.has_value());
  }
}

TEST_CASE("HooksConfig: Wire Struct JSON round-trip") {
  using namespace pike::config;
  HookDefinition def{};
  def.name = "my-hook";
  def.match = {"edit"};
  def.command = {"/bin/echo", "hi"};
  def.env = {{"MY_VAR", "1"}};
  def.timeout_ms = 1500;
  def.on_error = HookErrorPolicy::kDeny;

  const std::string encoded = pike::json::ToJsonString(def);
  const auto decoded = pike::json::FromJsonString<HookDefinition>(encoded);
  REQUIRE(decoded.has_value());
  CHECK(decoded->name == def.name);
  CHECK(decoded->match == def.match);
  CHECK(decoded->command == def.command);
  CHECK(decoded->env == def.env);
  CHECK(decoded->timeout_ms == def.timeout_ms);
  CHECK(decoded->on_error == def.on_error);

  // Provenance and compiled matcher are not wire fields.
  CHECK(encoded.find("source_path") == std::string::npos);
  CHECK(encoded.find("compiled_matcher") == std::string::npos);

  HooksConfig cfg{};
  cfg.pre_tool_use.push_back(def);
  cfg.max_stop_continuations = 9;
  const std::string cjson = pike::json::ToJsonString(cfg);
  const auto cdec = pike::json::FromJsonString<HooksConfig>(cjson);
  REQUIRE(cdec.has_value());
  CHECK(cdec->max_stop_continuations == 9U);
  REQUIRE(cdec->pre_tool_use.size() == 1U);
  CHECK(cdec->pre_tool_use[0] == def);

  // Strict wire decode rejects invalid timeout_ms and on_error values.
  CHECK_FALSE(pike::json::FromJsonString<HookDefinition>(
                  R"({"command":["x"],"timeout_ms":0})")
                  .has_value());
  CHECK_FALSE(pike::json::FromJsonString<HookDefinition>(
                  R"({"command":["x"],"on_error":"loud"})")
                  .has_value());
}
