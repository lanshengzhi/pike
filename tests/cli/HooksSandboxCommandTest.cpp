#include "HostClient.hpp"
#include "JsonTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include "pike/cli/HooksCommand.hpp"
#include "pike/config/ProjectTrust.hpp"

#include <doctest/doctest.h>

#include <string>
#include <string_view>
#include <vector>

TEST_CASE(
    "HooksCommand sandbox: pike hooks list --json and human effective sandbox "
    "output") {
  using namespace pike::test;

  IsolatedCliEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/ws";
  CreateDirectories(ws);

  auto run = [&](std::vector<std::string_view> args, std::string* out,
                 std::string* err) {
    return pike::cli::RunHooksCommand(args, ws, cdir, out, err);
  };

  WriteFileWithParents(cdir + "/hooks.json", R"({"hooks":{"pre_tool_use":[
      {"command":["true"],"sandbox":{"enabled":true,"writable_paths":["work"]}},
      {"command":["true"]}]}})");
  std::string out, err;
  REQUIRE(run({"list", "--json"}, &out, &err) == 0);
  const auto doc = ParseJson(out);
  const auto& hooks =
      RequireArray(RequireField(doc, "hooks"), "pre_tool_use", 2);
  const auto& sandbox = RequireField(hooks[0], "sandbox");
  CHECK(sandbox.GetBool("enabled") == true);
  CHECK(sandbox.GetBool("allow_tmp") == false);
  CHECK(RequireArray(sandbox, "writable_paths", 1)[0].AsString() != nullptr);
  CHECK(RequireField(hooks[1], "sandbox").GetBool("enabled") == false);
  out.clear();
  REQUIRE(run({"list"}, &out, &err) == 0);
  CheckContainsAll(out, {"sandbox=enabled", "sandbox=disabled", "work"});
}
