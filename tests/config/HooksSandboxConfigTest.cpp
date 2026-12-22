#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include "pike/config/HooksConfig.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <string>
#include <vector>

namespace hooks_sandbox_cfg_test {

using pike::config::DiagnosticSeverity;
using pike::config::EffectiveHookSandbox;
using pike::config::HookDefinition;
using pike::config::HookSandboxConfig;
using pike::config::HooksConfig;
using pike::config::HookSource;
using pike::config::LoadHooksConfig;

pike::config::LoadedHooksConfig LoadDefault(const std::string& cwd,
                                            const std::string& config_dir) {
  auto loaded = LoadHooksConfig(
      {.cwd = cwd, .config_dir = config_dir, .project_trusted = true});
  REQUIRE(loaded.has_value());
  return std::move(*loaded);
}

pike::Result<pike::config::LoadedHooksConfig> LoadExplicit(
    const std::string& cwd, const std::string& path) {
  return LoadHooksConfig({.cwd = cwd, .explicit_path = path});
}

std::vector<std::string> HookNames(const std::vector<HookDefinition>& hooks) {
  std::vector<std::string> names;
  for (const auto& h : hooks) names.push_back(h.name);
  return names;
}

std::size_t CountHookDiagnostics(
    const std::vector<pike::config::ResourceDiagnostic>& diags) {
  std::size_t count = 0;
  for (const auto& d : diags) {
    if (d.scope == "hooks") ++count;
  }
  return count;
}

}  // namespace hooks_sandbox_cfg_test

TEST_CASE("HooksConfig sandbox: defaults and top-level parse") {
  using namespace hooks_sandbox_cfg_test;

  SUBCASE("omitted sandbox leaves optional disengaged and defaults apply") {
    pike::test::TempDir dir;
    const std::string ws = dir.Path() + "/ws", cdir = dir.Path() + "/cfg";
    pike::test::CreateDirectories(ws);
    pike::test::WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"h1","command":["echo","hi"]}]}})");

    const auto loaded = LoadDefault(ws, cdir);
    CHECK_FALSE(loaded.config.sandbox.has_value());
    REQUIRE(loaded.config.pre_tool_use.size() == 1U);
    const HookDefinition& def = loaded.config.pre_tool_use[0];
    CHECK_FALSE(def.sandbox.has_value());

    const HookSandboxConfig eff =
        EffectiveHookSandbox(def, loaded.config.sandbox);
    CHECK_FALSE(eff.enabled);
    CHECK(eff.allow_tmp);
    CHECK(eff.writable_paths.empty());
    CHECK(eff.max_memory_bytes == 0U);
    CHECK(eff.max_processes == 0U);
    CHECK(eff == HookSandboxConfig{});
  }

  SUBCASE("top-level sandbox fields parse with per-field defaults") {
    pike::test::TempDir dir;
    const std::string ws = dir.Path() + "/ws", cdir = dir.Path() + "/cfg";
    pike::test::CreateDirectories(ws);
    pike::test::WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"sandbox":{"enabled":true},"hooks":{"pre_tool_use":[{"name":"h1","command":["echo"]}]}})");

    const auto loaded = LoadDefault(ws, cdir);
    REQUIRE(loaded.config.sandbox.has_value());
    CHECK(loaded.config.sandbox->enabled);
    CHECK(loaded.config.sandbox->allow_tmp);
    CHECK(loaded.config.sandbox->writable_paths.empty());
    CHECK(loaded.config.sandbox->max_memory_bytes == 0U);
    CHECK(loaded.config.sandbox->max_processes == 0U);

    const HookSandboxConfig eff = EffectiveHookSandbox(
        loaded.config.pre_tool_use.at(0), loaded.config.sandbox);
    CHECK(eff.enabled);
    CHECK(eff.allow_tmp);

    pike::test::WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"sandbox":{"enabled":true,"allow_tmp":false,"writable_paths":["/abs/path","rel/path"],"max_memory_bytes":1073741824,"max_processes":64},"hooks":{"pre_tool_use":[{"command":["echo"]}]}})");
    const auto full = LoadDefault(ws, cdir);
    REQUIRE(full.config.sandbox.has_value());
    CHECK(full.config.sandbox->enabled);
    CHECK_FALSE(full.config.sandbox->allow_tmp);
    CHECK(full.config.sandbox->writable_paths ==
          std::vector<std::string>{"/abs/path", "rel/path"});
    CHECK(full.config.sandbox->max_memory_bytes == 1073741824U);
    CHECK(full.config.sandbox->max_processes == 64U);

    const HookSandboxConfig eff_full = EffectiveHookSandbox(
        full.config.pre_tool_use.at(0), full.config.sandbox);
    CHECK(eff_full == *full.config.sandbox);
  }

  SUBCASE("zero limits explicitly allowed and JsonFields round-trip") {
    const auto sb = pike::json::FromJsonString<HookSandboxConfig>(
        R"({"enabled":true,"allow_tmp":false,"writable_paths":[],"max_memory_bytes":0,"max_processes":0})");
    REQUIRE(sb.has_value());
    CHECK(sb->enabled);
    CHECK_FALSE(sb->allow_tmp);
    CHECK(sb->writable_paths.empty());
    CHECK(sb->max_memory_bytes == 0U);
    CHECK(sb->max_processes == 0U);

    const std::string encoded = pike::json::ToJsonString(*sb);
    const auto decoded = pike::json::FromJsonString<HookSandboxConfig>(encoded);
    REQUIRE(decoded.has_value());
    CHECK(*decoded == *sb);

    HookDefinition def{};
    def.command = {"/bin/echo"};
    def.sandbox = *sb;
    const std::string def_json = pike::json::ToJsonString(def);
    const auto def_rt = pike::json::FromJsonString<HookDefinition>(def_json);
    REQUIRE(def_rt.has_value());
    CHECK(def_rt->sandbox.has_value());
    CHECK(*def_rt->sandbox == *sb);
  }
}

TEST_CASE("HooksConfig sandbox: per-hook override replaces top-level as unit") {
  using namespace hooks_sandbox_cfg_test;

  pike::test::TempDir dir;
  const std::string ws = dir.Path() + "/ws", cdir = dir.Path() + "/cfg";
  pike::test::CreateDirectories(ws);
  pike::test::WriteFileWithParents(cdir + "/hooks.json",
                                   R"({
        "sandbox": {
          "enabled": true,
          "allow_tmp": false,
          "writable_paths": ["/top-only"],
          "max_memory_bytes": 4096,
          "max_processes": 11
        },
        "hooks": {
          "pre_tool_use": [
            {"name": "inherit", "command": ["echo"]},
            {"name": "disable", "command": ["echo"], "sandbox": {"enabled": false}},
            {"name": "empty-override", "command": ["echo"], "sandbox": {}},
            {"name": "tune", "command": ["echo"], "sandbox": {"enabled": true, "writable_paths": ["rel/child"], "max_processes": 5}}
          ]
        }
      })");

  const auto loaded = LoadDefault(ws, cdir);
  REQUIRE(loaded.config.pre_tool_use.size() == 4U);
  const auto& hooks = loaded.config.pre_tool_use;

  // Raw per-hook `sandbox` is not overwritten by the loader.
  CHECK_FALSE(hooks[0].sandbox.has_value());
  REQUIRE(hooks[1].sandbox.has_value());
  REQUIRE(hooks[2].sandbox.has_value());
  CHECK(hooks[2].sandbox->allow_tmp);

  const HookSandboxConfig inherit_eff =
      EffectiveHookSandbox(hooks[0], loaded.config.sandbox);
  CHECK(inherit_eff.enabled);
  CHECK_FALSE(inherit_eff.allow_tmp);
  CHECK(inherit_eff.writable_paths == std::vector<std::string>{"/top-only"});
  CHECK(inherit_eff.max_memory_bytes == 4096U);
  CHECK(inherit_eff.max_processes == 11U);

  // Per-hook object overrides top-level object as a unit: fields omitted in
  // the per-hook object get their own defaults, not top-level's values.
  const HookSandboxConfig disable_eff =
      EffectiveHookSandbox(hooks[1], loaded.config.sandbox);
  CHECK_FALSE(disable_eff.enabled);
  CHECK(disable_eff.allow_tmp);
  CHECK(disable_eff.writable_paths.empty());
  CHECK(disable_eff.max_memory_bytes == 0U);
  CHECK(disable_eff.max_processes == 0U);

  const HookSandboxConfig empty_eff =
      EffectiveHookSandbox(hooks[2], loaded.config.sandbox);
  CHECK(empty_eff == HookSandboxConfig{});

  const HookSandboxConfig tune_eff =
      EffectiveHookSandbox(hooks[3], loaded.config.sandbox);
  CHECK(tune_eff.enabled);
  CHECK(tune_eff.allow_tmp);
  CHECK(tune_eff.writable_paths == std::vector<std::string>{"rel/child"});
  CHECK(tune_eff.max_memory_bytes == 0U);
  CHECK(tune_eff.max_processes == 5U);

  // Without top-level default, EffectiveHookSandbox handles nullopt top.
  const HookSandboxConfig no_top = EffectiveHookSandbox(hooks[0], std::nullopt);
  CHECK_FALSE(no_top.enabled);
  CHECK(no_top.allow_tmp);
}

TEST_CASE("HooksConfig sandbox: invalid per-hook sandbox fault tolerance") {
  using namespace hooks_sandbox_cfg_test;

  pike::test::TempDir dir;
  const std::string ws = dir.Path() + "/ws", cdir = dir.Path() + "/cfg";
  pike::test::CreateDirectories(ws);
  const std::string bad_entries = R"(
    {"name": "bad-enabled", "command": ["echo"], "sandbox": {"enabled": "yes"}},
    {"name": "bad-mem-neg", "command": ["echo"], "sandbox": {"max_memory_bytes": -1}},
    {"name": "bad-proc-neg", "command": ["echo"], "sandbox": {"max_processes": -5}},
    {"name": "bad-paths-scalar", "command": ["echo"], "sandbox": {"writable_paths": "not-an-array"}},
    {"name": "bad-paths-elem", "command": ["echo"], "sandbox": {"writable_paths": [123]}},
    {"name": "bad-sandbox-array", "command": ["echo"], "sandbox": [true]},
    {"name": "bad-sandbox-unknown", "command": ["echo"], "sandbox": {"enabled": true, "bogus": 1}},
  )";
  const std::string file_body =
      std::string{"{\"hooks\":{\"pre_tool_use\":["} +
      R"({"name":"ok-plain","command":["echo"]},)" + bad_entries +
      R"({"name":"ok-second","command":["echo"],"sandbox":{"max_memory_bytes":0,"max_processes":0}}]}})";

  SUBCASE("default discovery skips only invalid entries with diagnostics") {
    pike::test::WriteFileWithParents(cdir + "/hooks.json", file_body);
    const auto loaded = LoadDefault(ws, cdir);
    CHECK(HookNames(loaded.config.pre_tool_use) ==
          std::vector<std::string>{"ok-plain", "ok-second"});
    CHECK(CountHookDiagnostics(loaded.diagnostics) == 7U);
    CHECK(loaded.diagnostics.size() == 7U);
    for (const auto& d : loaded.diagnostics) {
      CHECK(d.scope == "hooks");
      CHECK(d.severity == DiagnosticSeverity::kWarning);
      CHECK(d.path == cdir + "/hooks.json");
    }
    CHECK(loaded.config.pre_tool_use[1].sandbox.has_value());
    CHECK(loaded.config.pre_tool_use[1].sandbox->max_memory_bytes == 0U);
  }

  SUBCASE("explicit --hooks path fails fast on any invalid sandbox") {
    const std::string explicit_file = dir.Path() + "/explicit-hooks.json";
    pike::test::WriteFileWithParents(explicit_file, file_body);
    const auto res = LoadExplicit(ws, explicit_file);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);

    // Valid explicit file parses sandbox and sets explicit provenance.
    pike::test::WriteFileWithParents(
        explicit_file,
        R"({"sandbox":{"enabled":true,"allow_tmp":false},"hooks":{"pre_tool_use":[{"name":"ex","command":["echo"],"sandbox":{"max_processes":42}}]}})");
    const auto ok = LoadExplicit(ws, explicit_file);
    REQUIRE(ok.has_value());
    REQUIRE(ok->config.sandbox.has_value());
    CHECK(ok->config.sandbox->enabled);
    CHECK_FALSE(ok->config.sandbox->allow_tmp);
    REQUIRE(ok->config.pre_tool_use.size() == 1U);
    CHECK(ok->config.pre_tool_use[0].source == HookSource::kExplicit);
    REQUIRE(ok->config.pre_tool_use[0].sandbox.has_value());
    CHECK(ok->config.pre_tool_use[0].sandbox->max_processes == 42U);
  }
}

TEST_CASE("HooksConfig sandbox: invalid top-level sandbox and merge order") {
  using namespace hooks_sandbox_cfg_test;

  SUBCASE(
      "invalid top-level sandbox rejects file in discovery and fails "
      "explicit") {
    pike::test::TempDir dir;
    const std::string ws = dir.Path() + "/ws", cdir = dir.Path() + "/cfg";
    pike::test::CreateDirectories(ws);
    pike::test::WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"sandbox":{"enabled":true,"allow_tmp":"no"},"hooks":{"pre_tool_use":[{"name":"dropped","command":["echo"]}]}})");

    const auto loaded = LoadDefault(ws, cdir);
    CHECK(loaded.config.pre_tool_use.empty());
    CHECK_FALSE(loaded.config.sandbox.has_value());
    CHECK(CountHookDiagnostics(loaded.diagnostics) == 1U);

    const auto explicit_res = LoadExplicit(ws, cdir + "/hooks.json");
    REQUIRE_FALSE(explicit_res.has_value());

    pike::test::WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"sandbox":"enabled","hooks":{"pre_tool_use":[{"command":["echo"]}]}})");
    const auto non_obj = LoadDefault(ws, cdir);
    CHECK(non_obj.config.pre_tool_use.empty());
    CHECK(CountHookDiagnostics(non_obj.diagnostics) == 1U);
  }

  SUBCASE("user then project top-level sandbox and explicit replacement") {
    pike::test::TempDir dir;
    const std::string ws = dir.Path() + "/ws", cdir = dir.Path() + "/cfg";
    pike::test::CreateDirectories(ws);
    pike::test::WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"sandbox":{"enabled":true,"allow_tmp":false},"hooks":{"pre_tool_use":[{"command":["u"]}]}})");
    pike::test::WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"command":["p"]}]}})");

    // Project omits top-level sandbox -> inherits user's top-level sandbox.
    auto merged = LoadDefault(ws, cdir);
    REQUIRE(merged.config.sandbox.has_value());
    CHECK(merged.config.sandbox->enabled);
    CHECK_FALSE(merged.config.sandbox->allow_tmp);

    // Project top-level sandbox present -> replaces top-level object.
    pike::test::WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"sandbox":{"enabled":false,"writable_paths":["/proj"]},"hooks":{"pre_tool_use":[{"command":["p"]}]}})");
    merged = LoadDefault(ws, cdir);
    REQUIRE(merged.config.sandbox.has_value());
    CHECK_FALSE(merged.config.sandbox->enabled);
    CHECK(merged.config.sandbox->allow_tmp);
    CHECK(merged.config.sandbox->writable_paths ==
          std::vector<std::string>{"/proj"});

    // Explicit file without sandbox replaces discovery entirely (nullopt).
    const std::string exp = dir.Path() + "/exp.json";
    pike::test::WriteFileWithParents(
        exp, R"({"hooks":{"pre_tool_use":[{"command":["e"]}]}})");
    auto explicit_loaded = LoadExplicit(ws, exp);
    REQUIRE(explicit_loaded.has_value());
    CHECK_FALSE(explicit_loaded->config.sandbox.has_value());
    REQUIRE(explicit_loaded->config.pre_tool_use.size() == 1U);
  }
}
