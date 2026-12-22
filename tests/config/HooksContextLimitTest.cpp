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
    "Hooks additional_context_limit: default 2500, custom values, and 0 "
    "accepted") {
  using namespace pike::test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string cfg = dir.Path() + "/cfg";
  WriteFileWithParents(
      cfg + "/hooks.json",
      R"({"hooks":{"pre_tool_use":[)"
      R"({"name":"defaulted","command":["h1"]},)"
      R"({"name":"custom","command":["h2"],"additional_context_limit":640},)"
      R"({"name":"unlimited","command":["h3"],"additional_context_limit":0})"
      R"(]}})");

  auto loaded =
      pike::config::LoadHooksConfig(hooks_ctx_limit_test::DefaultOpts(ws, cfg));
  REQUIRE(loaded.has_value());
  CHECK(loaded->diagnostics.empty());
  REQUIRE(loaded->config.pre_tool_use.size() == 3U);
  CHECK(loaded->config.pre_tool_use[0].additional_context_limit == 2500U);
  CHECK(loaded->config.pre_tool_use[1].additional_context_limit == 640U);
  CHECK(loaded->config.pre_tool_use[2].additional_context_limit == 0U);
}

TEST_CASE(
    "Hooks additional_context_limit: negative, string, and fractional "
    "limits skip entry in default discovery") {
  using namespace pike::test;
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string cfg = dir.Path() + "/cfg";
  WriteFileWithParents(
      cfg + "/hooks.json",
      R"({"hooks":{"pre_tool_use":[)"
      R"({"name":"good1","command":["h1"]},)"
      R"({"name":"neg","command":["h2"],"additional_context_limit":-1},)"
      R"({"name":"str","command":["h3"],"additional_context_limit":"100"},)"
      R"({"name":"frac","command":["h4"],"additional_context_limit":1.5},)"
      R"({"name":"floatint","command":["h5"],"additional_context_limit":100.0},)"
      R"({"name":"good2","command":["h6"],"additional_context_limit":77})"
      R"(]}})");

  auto loaded =
      pike::config::LoadHooksConfig(hooks_ctx_limit_test::DefaultOpts(ws, cfg));
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->config.pre_tool_use.size() == 2U);
  CHECK(loaded->config.pre_tool_use[0].name == "good1");
  CHECK(loaded->config.pre_tool_use[0].additional_context_limit == 2500U);
  CHECK(loaded->config.pre_tool_use[1].name == "good2");
  CHECK(loaded->config.pre_tool_use[1].additional_context_limit == 77U);

  int limit_diags = 0;
  for (const auto& d : loaded->diagnostics) {
    if (d.scope == "hooks" &&
        d.message.find("additional_context_limit") != std::string::npos) {
      ++limit_diags;
    }
  }
  CHECK(limit_diags == 4);
}

TEST_CASE(
    "Hooks additional_context_limit: explicit hooks path fails fast on "
    "invalid limit") {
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
