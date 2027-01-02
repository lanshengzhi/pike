#include "TestUtils.hpp"
#include "pike/config/HooksConfig.hpp"

#include <doctest/doctest.h>

#include <string>

namespace hooks_ctx_limit_test {

pike::config::LoadHooksConfigOptions DefaultOpts(const std::string& ws,
                                                 const std::string& cfg_dir) {
  pike::config::LoadHooksConfigOptions opts{};
  opts.cwd = ws;
  opts.config_dir = cfg_dir;
  opts.project_trusted = false;
  return opts;
}

}  // namespace hooks_ctx_limit_test

TEST_CASE(
    "Hooks config: retired additional_context_limit is rejected as an unknown "
    "entry field") {
  using namespace pike::test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string cfg = dir.Path() + "/cfg";
  WriteFileWithParents(
      cfg + "/hooks.json",
      R"({"hooks":{"pre_tool_use":[)"
      R"({"name":"good","command":["h1"]},)"
      R"({"name":"retired","command":["h2"],"additional_context_limit":640})"
      R"(]}})");

  auto loaded =
      pike::config::LoadHooksConfig(hooks_ctx_limit_test::DefaultOpts(ws, cfg));
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->config.pre_tool_use.size() == 1U);
  CHECK(loaded->config.pre_tool_use[0].name == "good");
  bool saw_unknown = false;
  for (const auto& d : loaded->diagnostics) {
    if (d.scope == "hooks" && d.message.find("unknown") != std::string::npos) {
      saw_unknown = true;
    }
  }
  CHECK(saw_unknown);
}

TEST_CASE(
    "Hooks config: explicit hooks path fails fast on retired "
    "additional_context_limit") {
  using namespace pike::test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string explicit_file = dir.Path() + "/explicit-hooks.json";
  WriteFile(
      explicit_file,
      R"({"hooks":{"pre_tool_use":[{"command":["h1"],"additional_context_limit":-5}]}})");

  auto opts = hooks_ctx_limit_test::DefaultOpts(ws, dir.Path() + "/empty-cfg");
  opts.explicit_path = explicit_file;
  auto loaded = pike::config::LoadHooksConfig(opts);
  REQUIRE_FALSE(loaded.has_value());
  CHECK(loaded.error().code == pike::ErrorCode::kInvalidArgument);
}
