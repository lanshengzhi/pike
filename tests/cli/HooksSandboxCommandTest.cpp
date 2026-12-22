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

namespace hooks_sandbox_cli_test {

std::string_view StrField(const pike::json::Value& obj, std::string_view key) {
  const auto& v = pike::test::RequireField(obj, key);
  const auto* s = v.AsString();
  REQUIRE(s != nullptr);
  return *s;
}

void CheckSandbox(const pike::json::Value& obj, bool enabled, bool allow_tmp,
                  const std::vector<std::string>& writable,
                  std::uint64_t max_mem, std::uint64_t max_proc) {
  const auto& sb = pike::test::RequireField(obj, "sandbox");
  REQUIRE(sb.IsObject());
  CHECK(sb.GetBool("enabled").value_or(!enabled) == enabled);
  CHECK(sb.GetBool("allow_tmp").value_or(!allow_tmp) == allow_tmp);
  const auto& paths = pike::test::RequireArray(sb, "writable_paths");
  REQUIRE(paths.size() == writable.size());
  for (std::size_t i = 0; i < writable.size(); ++i) {
    const auto* s = paths[i].AsString();
    REQUIRE(s != nullptr);
    CHECK(*s == writable[i]);
  }
  CHECK(sb.GetUint64("max_memory_bytes") == max_mem);
  CHECK(sb.GetUint64("max_processes") == max_proc);
}

}  // namespace hooks_sandbox_cli_test

TEST_CASE(
    "HooksCommand sandbox: pike hooks list --json and human effective sandbox "
    "output") {
  using namespace pike::test;
  using namespace hooks_sandbox_cli_test;

  IsolatedCliEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/ws";
  CreateDirectories(ws);

  auto run = [&](std::vector<std::string_view> args, std::string* out,
                 std::string* err) {
    return pike::cli::RunHooksCommand(args, ws, cdir, out, err);
  };

  SUBCASE("empty config emits default top-level sandbox and human text") {
    std::string out, err;
    REQUIRE(run({"list", "--json"}, &out, &err) == 0);
    CHECK(err.empty());
    AssertJsonLineSnakeCase(out);
    const auto doc = ParseJson(out);
    CheckSandbox(doc, false, true, {}, 0, 0);

    out.clear();
    REQUIRE(run({"list"}, &out, &err) == 0);
    CheckContainsAll(out, {"sandbox", "enabled=false"});
  }

  SUBCASE(
      "effective per-hook sandbox inherits top-level or overrides as unit") {
    WriteFileWithParents(cdir + "/hooks.json",
                         R"({
          "sandbox": {
            "enabled": true,
            "allow_tmp": false,
            "writable_paths": ["/top/rw"],
            "max_memory_bytes": 536870912,
            "max_processes": 99
          },
          "hooks": {
            "pre_tool_use": [
              {"name": "inherits", "command": ["echo"]},
              {"name": "own-sandbox", "command": ["echo"], "sandbox": {"enabled": true, "writable_paths": ["/explicit/a", "/explicit/b"], "max_processes": 12}}
            ],
            "post_tool_use": [
              {"name": "turns-off", "command": ["echo"], "sandbox": {"enabled": false}}
            ]
          }
        })");

    std::string out, err;
    REQUIRE(run({"list", "--json"}, &out, &err) == 0);
    CHECK(err.empty());
    AssertJsonLineSnakeCase(out);
    const auto doc = ParseJson(out);
    CheckSandbox(doc, true, false, {"/top/rw"}, 536870912, 99);

    const auto& groups = RequireField(doc, "hooks");
    const auto& pre = RequireArray(groups, "pre_tool_use", 2);
    CheckSandbox(pre[0], true, false, {"/top/rw"}, 536870912, 99);
    CheckSandbox(pre[1], true, true, {"/explicit/a", "/explicit/b"}, 0, 12);

    const auto& post = RequireArray(groups, "post_tool_use", 1);
    CheckSandbox(post[0], false, true, {}, 0, 0);

    out.clear();
    REQUIRE(run({"list"}, &out, &err) == 0);
    CheckContainsAll(out,
                     {"sandbox=enabled", "sandbox=disabled", "allow_tmp=false",
                      "/top/rw", "/explicit/a", "max_memory_bytes=536870912"});
  }

  SUBCASE("project hook inherits effective top-level sandbox default") {
    WriteFileWithParents(cdir + "/hooks.json",
                         R"({"sandbox":{"enabled":true,"allow_tmp":false}})");
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"proj-inherit","command":["echo"]}]}})");
    REQUIRE(pike::config::ProjectTrustStore{cdir}
                .Set(ws, pike::config::TrustDecision::kTrusted)
                .has_value());

    std::string out, err;
    REQUIRE(run({"list", "--json"}, &out, &err) == 0);
    AssertJsonLineSnakeCase(out);
    const auto doc = ParseJson(out);
    CheckSandbox(doc, true, false, {}, 0, 0);
    const auto& pre =
        RequireArray(RequireField(doc, "hooks"), "pre_tool_use", 1);
    CheckSandbox(pre[0], true, false, {}, 0, 0);
  }

  SUBCASE("explicit --hooks without top-level sandbox uses built-in defaults") {
    const std::string exp = env.Root() + "/explicit.json";
    WriteFileWithParents(
        exp,
        R"({"hooks":{"pre_tool_use":[{"name":"per-only","command":["echo"],"sandbox":{"enabled":true,"allow_tmp":false,"writable_paths":["/only/this"],"max_memory_bytes":1048576,"max_processes":5}},{"name":"plain","command":["echo"]}]}})");
    std::string out, err;
    REQUIRE(run({"list", "--json", "--hooks", exp}, &out, &err) == 0);
    CHECK(err.empty());
    AssertJsonLineSnakeCase(out);
    const auto doc = ParseJson(out);
    CheckSandbox(doc, false, true, {}, 0, 0);
    const auto& pre =
        RequireArray(RequireField(doc, "hooks"), "pre_tool_use", 2);
    CheckSandbox(pre[0], true, false, {"/only/this"}, 1048576, 5);
    CheckSandbox(pre[1], false, true, {}, 0, 0);

    out.clear();
    REQUIRE(run({"list", "--hooks", exp}, &out, &err) == 0);
    CheckContainsAll(out,
                     {"sandbox=enabled", "sandbox=disabled", "/only/this"});
  }
}
