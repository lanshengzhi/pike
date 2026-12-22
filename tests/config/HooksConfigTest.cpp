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

TEST_CASE("HooksConfig: HookMatcher three-tier compilation and matching") {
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

    // Consecutive or trailing '|' are still pure alternation (empty literal
    // only matches an empty candidate, never a real tool name).
    auto trailing = HookMatcher::Compile("edit|write|");
    REQUIRE(trailing.has_value());
    CHECK(trailing->Matches("edit"));
    CHECK(trailing->Matches("write"));
    CHECK(trailing->Matches(""));
    CHECK_FALSE(trailing->Matches("|"));
  }

  SUBCASE("tier 3: regex metacharacters use PCRE2 unanchored search") {
    struct RegexCase {
      std::string_view pattern;
      std::vector<std::string_view> yes;
      std::vector<std::string_view> no;
    };
    const std::vector<RegexCase> cases{
        {.pattern = "^mcp__github__.*",
         .yes = {"mcp__github__create_issue", "mcp__github__"},
         .no = {"mcp__gitlab__create_issue", "pre_mcp__github__x"}},
        {.pattern = "^(edit|write|edit_many)$",
         .yes = {"edit", "write", "edit_many"},
         .no = {"read", "edit_more", "my_edit"}},
        {.pattern = "^edit.*_many$",
         .yes = {"edit_many", "edit_and_write_many"},
         .no = {"edit", "edit_many_more"}},
        {.pattern = "edit$",
         .yes = {"edit", "my_edit"},
         .no = {"edit_many", "edits"}},
        {.pattern = "^(bash|shell):\\d+$",
         .yes = {"bash:123", "shell:7"},
         .no = {"bash:", "bash:abc", "pre bash:12"}},
        {.pattern = "(?i)^read$", .yes = {"read", "READ"}, .no = {"read_file"}},
    };
    for (const auto& c : cases) {
      CAPTURE(c.pattern);
      auto m = HookMatcher::Compile(c.pattern);
      REQUIRE(m.has_value());
      for (std::string_view s : c.yes) {
        CAPTURE(s);
        CHECK(m->Matches(s));
      }
      for (std::string_view s : c.no) {
        CAPTURE(s);
        CHECK_FALSE(m->Matches(s));
      }
    }

    // Whitespace and '-' force tier 3; unanchored PCRE2 search semantics apply
    // unless the pattern supplies its own anchors.
    auto hyphen = HookMatcher::Compile("pre-post");
    REQUIRE(hyphen.has_value());
    CHECK(hyphen->Matches("pre-post"));
    CHECK(hyphen->Matches("xx-pre-post-yy"));
    CHECK_FALSE(hyphen->Matches("prepost"));

    auto space_pat = HookMatcher::Compile(" edit");
    REQUIRE(space_pat.has_value());
    CHECK(space_pat->Matches(" edit"));
    CHECK_FALSE(space_pat->Matches("edit"));
  }

  SUBCASE("invalid PCRE2 pattern fails compilation with kInvalidArgument") {
    for (std::string_view bad :
         {std::string_view{"("}, std::string_view{"[unterminated"},
          std::string_view{"(?P<"}, std::string_view{"*foo"},
          std::string_view{"\\"}}) {
      auto m = HookMatcher::Compile(bad);
      REQUIRE_FALSE(m.has_value());
      CHECK(m.error().code == pike::ErrorCode::kInvalidArgument);
      CHECK(m.error().message.find("invalid regex") != std::string::npos);
    }
  }

  CHECK(HookSourceName(HookSource::kUser) == "user");
  CHECK(HookSourceName(HookSource::kProject) == "project");
  CHECK(HookSourceName(HookSource::kExplicit) == "explicit");
  CHECK(pike::config::HookErrorPolicyName(HookErrorPolicy::kWarn) == "warn");
  CHECK(pike::config::HookErrorPolicyName(HookErrorPolicy::kDeny) == "deny");
  CHECK(pike::config::HookErrorPolicyName(HookErrorPolicy::kIgnore) ==
        "ignore");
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
        R"("pre_tool_use":[{"name":"u1","command":["guard"],"matcher":"edit|write"},{"command":["/bin/audit"]}],)"
        R"("post_tool_use":[{"command":["post-fmt"],"timeout_ms":1234,"status_message":"Formatting","env":{"FMT_MODE":"fast"}}],)"
        R"("user_prompt_submit":[{"command":["prompt-gate"]}],)"
        R"("pre_compact":[{"command":["compact-guide"]}],)"
        R"("stop":[{"command":["stop-gate"]}]}})");
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"max_stop_continuations":7,"hooks":{)"
        R"("pre_tool_use":[{"name":"p1","command":["p-guard"],"on_error":"deny"}],)"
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
    CHECK(cfg.pre_tool_use[0].matcher == "edit|write");
    CHECK(cfg.pre_tool_use[0].command == std::vector<std::string>{"guard"});
    CHECK(cfg.pre_tool_use[0].timeout_ms == 2000U);
    CHECK(cfg.pre_tool_use[0].on_error == HookErrorPolicy::kWarn);
    CHECK(cfg.pre_tool_use[0].Matches("write"));
    CHECK_FALSE(cfg.pre_tool_use[0].Matches("read"));

    // Omitted name defaults to basename of command[0].
    CHECK(cfg.pre_tool_use[1].name == "audit");
    CHECK(cfg.pre_tool_use[1].command ==
          std::vector<std::string>{"/bin/audit"});
    CHECK(cfg.pre_tool_use[1].matcher.empty());
    CHECK(cfg.pre_tool_use[1].Matches("bash"));

    CHECK(cfg.pre_tool_use[2].name == "p1");
    CHECK(cfg.pre_tool_use[2].source == HookSource::kProject);
    CHECK(cfg.pre_tool_use[2].source_path == ws + "/.pike/hooks.json");
    CHECK(cfg.pre_tool_use[2].on_error == HookErrorPolicy::kDeny);
    CHECK(cfg.pre_tool_use[2].timeout_ms == 2000U);

    REQUIRE(cfg.post_tool_use.size() == 1U);
    CHECK(cfg.post_tool_use[0].timeout_ms == 1234U);
    CHECK(cfg.post_tool_use[0].status_message == "Formatting");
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

    // Default max_stop_continuations 3 overridden by project file.
    CHECK(cfg.max_stop_continuations == 7U);
  }

  SUBCASE("max_stop_continuations default 3, explicit 0 unlimited, user kept") {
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

TEST_CASE("HooksConfig: default discovery fault tolerance and diagnostics") {
  using namespace pike::config;
  using namespace pike::test;
  namespace hooks = hooks_cfg_test;

  IsolatedConfigEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/ws";
  CreateDirectories(ws);
  const std::string upath = cdir + "/hooks.json";

  auto load = [&]() {
    return LoadHooksConfig(
        {.cwd = ws, .config_dir = cdir, .project_trusted = true});
  };

  SUBCASE("malformed JSON skips only that file, project file still loads") {
    WriteFileWithParents(upath, R"({"hooks":{"pre_tool_use":[)");
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"command":["ok-proj"]}]}})");
    const auto res = load();
    REQUIRE(res.has_value());
    REQUIRE(res->config.pre_tool_use.size() == 1U);
    CHECK(res->config.pre_tool_use[0].source == HookSource::kProject);
    CHECK(hooks::HasDiagnosticWithSubstr(res->diagnostics, upath));

    WriteFileWithParents(upath, "[1, 2, 3]");
    const auto arr_root = load();
    REQUIRE(arr_root.has_value());
    CHECK(hooks::HasDiagnosticWithSubstr(arr_root->diagnostics, upath));

    WriteFileWithParents(upath, R"({"hooks":{"pre_tool_use":{}}})");
    const auto non_arr = load();
    REQUIRE(non_arr.has_value());
    CHECK(hooks::HasDiagnosticWithSubstr(non_arr->diagnostics, upath));
  }

  SUBCASE("invalid entries skipped individually without dropping siblings") {
    WriteFileWithParents(
        upath,
        R"({"hooks":{"pre_tool_use":[)"
        R"({"name":"ok1","command":["echo"],"timeout_ms":50},)"
        R"({"name":"no_cmd"} ,)"
        R"({"name":"empty_arr","command":[]},)"
        R"({"name":"empty_c0","command":[""]},)"
        R"({"name":"zero_to","command":["a"],"timeout_ms":0},)"
        R"({"name":"neg_to","command":["a"],"timeout_ms":-1},)"
        R"({"name":"float_to","command":["a"],"timeout_ms":1.5},)"
        R"({"name":"str_to","command":["a"],"timeout_ms":"100"},)"
        R"({"name":"bool_to","command":["a"],"timeout_ms":true},)"
        R"({"name":"exp_to","command":["a"],"timeout_ms":1e3},)"
        R"({"name":"str_cmd","command":"ls"},)"
        R"({"name":"num_cmd","command":["ls",5]},)"
        R"({"name":"bad_re","command":["a"],"matcher":"("},)"
        R"({"name":"bad_on_err","command":["a"],"on_error":"explode"},)"
        R"({"name":"bad_env","command":["a"],"env":{"K":123}},)"
        R"({"name":"bad_status","command":["a"],"status_message":7},)"
        R"({"name":"unknown_key","command":["a"],"bogus":true},)"
        R"("not-an-object",)"
        R"({"name":"ok2","command":["echo2"],"timeout_ms":1,"on_error":"ignore"})"
        R"(]}})");
    const auto res = load();
    REQUIRE(res.has_value());
    REQUIRE(res->config.pre_tool_use.size() == 2U);
    CHECK(res->config.pre_tool_use[0].name == "ok1");
    CHECK(res->config.pre_tool_use[1].name == "ok2");
    CHECK(res->config.pre_tool_use[1].on_error == HookErrorPolicy::kIgnore);

    const auto hd = hooks::HookDiagnostics(res->diagnostics);
    // 17 invalid entries skipped individually; ok1 and ok2 survive.
    CHECK(hd.size() == 17U);
    for (const auto* d : hd) {
      CHECK(d->severity == DiagnosticSeverity::kWarning);
      CHECK(d->path == upath);
      CHECK_FALSE(d->message.empty());
    }
    CHECK(hooks::HasDiagnosticWithSubstr(res->diagnostics, "invalid regex"));
  }

  SUBCASE(
      "on_error deny downgraded with diagnostic on post_tool_use and "
      "pre_compact only") {
    WriteFileWithParents(
        upath,
        R"({"hooks":{)"
        R"("pre_tool_use":[{"name":"pt","command":["a"],"on_error":"deny"}],)"
        R"("user_prompt_submit":[{"name":"up","command":["a"],"on_error":"deny"}],)"
        R"("stop":[{"name":"st","command":["a"],"on_error":"deny"}],)"
        R"("post_tool_use":[{"name":"post_deny","command":["a"],"on_error":"deny"},{"name":"post_warn","command":["a"],"on_error":"warn"}],)"
        R"("pre_compact":[{"name":"pc_deny","command":["a"],"on_error":"deny"}]}})");
    const auto res = load();
    REQUIRE(res.has_value());
    CHECK(res->config.pre_tool_use.size() == 1U);
    CHECK(res->config.pre_tool_use[0].on_error == HookErrorPolicy::kDeny);
    CHECK(res->config.user_prompt_submit[0].on_error == HookErrorPolicy::kDeny);
    CHECK(res->config.stop[0].on_error == HookErrorPolicy::kDeny);

    REQUIRE(res->config.post_tool_use.size() == 2U);
    CHECK(res->config.post_tool_use[0].name == "post_deny");
    CHECK(res->config.post_tool_use[0].on_error == HookErrorPolicy::kWarn);
    CHECK(res->config.post_tool_use[0].timeout_ms == 5000U);
    CHECK(res->config.post_tool_use[1].on_error == HookErrorPolicy::kWarn);

    REQUIRE(res->config.pre_compact.size() == 1U);
    CHECK(res->config.pre_compact[0].name == "pc_deny");
    CHECK(res->config.pre_compact[0].on_error == HookErrorPolicy::kWarn);
    CHECK(res->config.pre_compact[0].timeout_ms == 2000U);

    CHECK(hooks::HookDiagnostics(res->diagnostics).size() == 2U);
    const bool downgrade_msg =
        hooks::HasDiagnosticWithSubstr(res->diagnostics, "post_deny") ||
        hooks::HasDiagnosticWithSubstr(res->diagnostics, "post_tool_use");
    CHECK(downgrade_msg);
  }

  SUBCASE("max_stop_continuations invalid types diagnosed") {
    for (std::string_view bad : {R"({"max_stop_continuations":-1})",
                                 R"({"max_stop_continuations":"3"})",
                                 R"({"max_stop_continuations":1.5})"}) {
      WriteFileWithParents(upath, bad);
      const auto res = load();
      REQUIRE(res.has_value());
      CHECK_FALSE(res->diagnostics.empty());
      CHECK(res->config.max_stop_continuations == 3U);
    }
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
        R"({"max_stop_continuations":5,"hooks":{"pre_tool_use":[{"command":["./rel-tool"]},{"command":["p"],"on_error":"deny"}]}})");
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
        R"({"hooks":{"pre_tool_use":[{"command":["x"],"matcher":"["}]}})",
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

  SUBCASE("explicit on_error deny downgrade still normalizes with diagnostic") {
    const std::string exp_path = env.Root() + "/downgrade.json";
    WriteFileWithParents(
        exp_path,
        R"({"hooks":{"post_tool_use":[{"command":["fmt"],"on_error":"deny"}]}})");
    const auto res = LoadHooksConfig({
        .cwd = ws,
        .config_dir = cdir,
        .explicit_path = exp_path,
    });
    REQUIRE(res.has_value());
    REQUIRE(res->config.post_tool_use.size() == 1U);
    CHECK(res->config.post_tool_use[0].on_error == HookErrorPolicy::kWarn);
    CHECK(res->diagnostics.size() == 1U);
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
    REQUIRE(explicit_disabled.has_value());
    CHECK(explicit_disabled->config.pre_tool_use.empty());
    CHECK(explicit_disabled->config.post_tool_use.empty());
    CHECK(explicit_disabled->config.user_prompt_submit.empty());
    CHECK(explicit_disabled->config.pre_compact.empty());
    CHECK(explicit_disabled->config.stop.empty());
    CHECK(explicit_disabled->diagnostics.empty());
  }
}

TEST_CASE("HooksConfig: Wire Struct JSON round-trip") {
  using namespace pike::config;
  HookDefinition def{};
  def.name = "my-hook";
  def.matcher = "^edit$";
  def.command = {"/bin/echo", "hi"};
  def.env = {{"MY_VAR", "1"}};
  def.timeout_ms = 1500;
  def.on_error = HookErrorPolicy::kDeny;
  def.status_message = "Checking";

  const std::string encoded = pike::json::ToJsonString(def);
  const auto decoded = pike::json::FromJsonString<HookDefinition>(encoded);
  REQUIRE(decoded.has_value());
  CHECK(decoded->name == def.name);
  CHECK(decoded->matcher == def.matcher);
  CHECK(decoded->command == def.command);
  CHECK(decoded->env == def.env);
  CHECK(decoded->timeout_ms == def.timeout_ms);
  CHECK(decoded->on_error == def.on_error);
  CHECK(decoded->status_message == def.status_message);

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
