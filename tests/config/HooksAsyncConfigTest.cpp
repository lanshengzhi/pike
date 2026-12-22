#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/Result.hpp"

#include <doctest/doctest.h>

#include <string>
#include <string_view>
#include <vector>

namespace hooks_async_cfg_test {

using namespace pike::test;
using pike::config::LoadHooksConfig;
using pike::config::LoadHooksConfigOptions;

const pike::config::HookDefinition* FindNamed(
    const std::vector<pike::config::HookDefinition>& hooks,
    std::string_view name) {
  for (const auto& h : hooks) {
    if (h.name == name) return &h;
  }
  return nullptr;
}

std::size_t CountHookWarnings(
    const std::vector<pike::config::ResourceDiagnostic>& diags) {
  std::size_t count = 0;
  for (const auto& d : diags) {
    if (d.scope == "hooks" &&
        d.severity == pike::config::DiagnosticSeverity::kWarning) {
      ++count;
    }
  }
  return count;
}

}  // namespace hooks_async_cfg_test

TEST_CASE(
    "HooksConfig async field defaults, bool validation, and fault policy") {
  using namespace hooks_async_cfg_test;

  SUBCASE("omitted defaults to false; true and false parse explicitly") {
    TempDir root{};
    const std::string cdir = root.Path() + "/cfg";
    CreateDirectories(cdir);
    WriteFile(cdir + "/hooks.json",
              R"({"hooks":{"pre_tool_use":[)"
              R"({"name":"plain","command":["plain-cmd"]},)"
              R"({"name":"bg","command":["bg-cmd"],"async":true},)"
              R"({"name":"fg","command":["fg-cmd"],"async":false})"
              R"(]}})");

    auto loaded = LoadHooksConfig(LoadHooksConfigOptions{
        .cwd = root.Path(), .config_dir = cdir, .project_trusted = false});
    REQUIRE(loaded.has_value());
    CHECK(loaded->diagnostics.empty());
    const auto& pre = loaded->config.pre_tool_use;
    REQUIRE(pre.size() == 3U);
    const auto* plain = FindNamed(pre, "plain");
    const auto* bg = FindNamed(pre, "bg");
    const auto* fg = FindNamed(pre, "fg");
    REQUIRE(plain != nullptr);
    REQUIRE(bg != nullptr);
    REQUIRE(fg != nullptr);
    CHECK_FALSE(plain->is_async);
    CHECK(bg->is_async);
    CHECK_FALSE(fg->is_async);
  }

  SUBCASE(
      "wrong async type skips only bad entry with diagnostic in default mode") {
    for (std::string_view bad_value :
         {std::string_view{R"("yes")"}, std::string_view{"1"},
          std::string_view{"null"}}) {
      TempDir root{};
      const std::string cdir = root.Path() + "/cfg";
      CreateDirectories(cdir);
      WriteFile(cdir + "/hooks.json",
                "{\"hooks\":{\"pre_tool_use\":["
                "{\"name\":\"bad\",\"command\":[\"bad-cmd\"],\"async\":" +
                    std::string{bad_value} +
                    "},"
                    "{\"name\":\"good\",\"command\":[\"good-cmd\"],"
                    "\"async\":true}]}}");

      auto loaded = LoadHooksConfig(LoadHooksConfigOptions{
          .cwd = root.Path(), .config_dir = cdir, .project_trusted = false});
      REQUIRE(loaded.has_value());
      INFO("bad_value=" << bad_value);
      const auto& pre = loaded->config.pre_tool_use;
      REQUIRE(pre.size() == 1U);
      CHECK(pre[0].name == "good");
      CHECK(pre[0].is_async);
      CHECK(CountHookWarnings(loaded->diagnostics) == 1U);
    }
  }

  SUBCASE("wrong async type fails fast on explicit hooks path") {
    TempDir root{};
    const std::string explicit_path = root.Path() + "/explicit-hooks.json";
    WriteFile(explicit_path,
              R"({"hooks":{"pre_tool_use":[)"
              R"({"name":"bad","command":["bad-cmd"],"async":"yes"})"
              R"(]}})");
    auto loaded = LoadHooksConfig(
        LoadHooksConfigOptions{.cwd = root.Path(),
                               .config_dir = root.Path() + "/empty-cfg",
                               .explicit_path = explicit_path});
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("all event arrays accept async field") {
    TempDir root{};
    const std::string cdir = root.Path() + "/cfg";
    CreateDirectories(cdir);
    WriteFile(cdir + "/hooks.json",
              R"json({"hooks":{
                "pre_tool_use":[{"command":["a"],"async":true}],
                "post_tool_use":[{"command":["b"],"async":true}],
                "user_prompt_submit":[{"command":["c"],"async":true}],
                "pre_compact":[{"command":["d"],"async":true}],
                "stop":[{"command":["e"],"async":true}]
              }})json");
    auto loaded = LoadHooksConfig(LoadHooksConfigOptions{
        .cwd = root.Path(), .config_dir = cdir, .project_trusted = false});
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->diagnostics.empty());
    const auto& cfg = loaded->config;
    REQUIRE(cfg.pre_tool_use.size() == 1U);
    REQUIRE(cfg.post_tool_use.size() == 1U);
    REQUIRE(cfg.user_prompt_submit.size() == 1U);
    REQUIRE(cfg.pre_compact.size() == 1U);
    REQUIRE(cfg.stop.size() == 1U);
    CHECK(cfg.pre_tool_use[0].is_async);
    CHECK(cfg.post_tool_use[0].is_async);
    CHECK(cfg.user_prompt_submit[0].is_async);
    CHECK(cfg.pre_compact[0].is_async);
    CHECK(cfg.stop[0].is_async);
  }
}
