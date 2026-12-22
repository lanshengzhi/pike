#include <doctest/doctest.h>

#include "HostClient.hpp"
#include "JsonTestHelpers.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/cli/HooksCommand.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;

std::string FieldStr(const pike::json::Value& obj, std::string_view key) {
  return std::string{obj.GetString(key).value_or("")};
}

void CheckStrElem(const pike::json::Value& v, std::string_view expected) {
  const auto* s = v.AsString();
  REQUIRE(s != nullptr);
  CHECK(*s == expected);
}

std::vector<std::string> HookGroupKeys(std::string_view raw_json) {
  std::vector<std::string> keys;
  const auto parsed = pike::json::ParseDoc(raw_json);
  REQUIRE(parsed.has_value());
  const auto hv = parsed->Root().Find("hooks");
  REQUIRE(hv.IsObject());
  for (auto it = hv.ObjectIter(); it.Next();) keys.emplace_back(it.Key());
  return keys;
}

}  // namespace

TEST_CASE(
    "Hooks list completeness: all events, fields, trust, and diagnostics") {
  IsolatedCliEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/ws";
  CreateDirectories(ws);

  WriteFileWithParents(cdir + "/hooks.json",
                       R"({
  "max_stop_continuations": 7,
  "sandbox": {"enabled": true, "allow_tmp": false, "writable_paths": ["/tmp/w"], "max_memory_bytes": 2048, "max_processes": 12},
  "hooks": {
    "pre_tool_use": [{"name": "u-pre", "matcher": "read|write", "command": ["/bin/echo", "hi"], "timeout_ms": 1234, "on_error": "deny", "status_message": "checking", "additional_context_limit": 1200, "env": {"HOOK_MODE": "strict"}}],
    "post_tool_use": [{"name": "u-post", "command": ["/bin/true"], "async": true, "on_error": "warn"}],
    "user_prompt_submit": [{"name": "u-ups", "command": ["/bin/true"], "sandbox": {"enabled": false}}],
    "pre_compact": [{"name": "u-precompact", "command": ["/bin/true"]}],
    "stop": [{"name": "u-stop", "command": ["/bin/true"], "timeout_ms": 45678}]
  }
})");
  WriteFileWithParents(
      ws + "/.pike/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"name":"p-pre","command":["/bin/true"]}]}})");
  REQUIRE(pike::config::ProjectTrustStore{cdir}
              .Set(ws, pike::config::TrustDecision::kTrusted)
              .has_value());

  auto run = [&](std::vector<std::string_view> args, std::string* out,
                 std::string* err) {
    return pike::cli::RunHooksCommand(args, ws, cdir, out, err);
  };

  std::string out, err;
  REQUIRE(run({"list", "--json"}, &out, &err) == 0);
  CHECK(err.empty());
  AssertJsonLineSnakeCase(out);

  const auto doc = ParseJson(out);
  CHECK(FieldStr(doc, "project_trust_state") == "trusted");
  CHECK(doc.GetBool("project_trusted") == true);
  CHECK(doc.GetUint64("max_stop_continuations") == 7U);
  const auto& sb = RequireField(doc, "sandbox");
  CHECK(sb.GetBool("enabled") == true);
  CHECK(sb.GetBool("allow_tmp") == false);
  CHECK(sb.GetUint64("max_memory_bytes") == 2048U);
  CHECK(sb.GetUint64("max_processes") == 12U);
  CheckStrElem(RequireArray(sb, "writable_paths", 1)[0], "/tmp/w");

  CHECK(HookGroupKeys(out) ==
        std::vector<std::string>{"pre_tool_use", "post_tool_use",
                                 "user_prompt_submit", "pre_compact", "stop"});

  const auto& groups = RequireField(doc, "hooks");
  const auto& pre = RequireArray(groups, "pre_tool_use", 2);
  CHECK(FieldStr(pre[0], "name") == "u-pre");
  CHECK(FieldStr(pre[0], "source") == "user");
  CHECK(FieldStr(pre[0], "source_path") == cdir + "/hooks.json");
  CHECK(FieldStr(pre[0], "matcher") == "read|write");
  CheckStrElem(RequireArray(pre[0], "command", 2)[0], "/bin/echo");
  CHECK(pre[0].GetUint64("timeout_ms") == 1234U);
  CHECK(FieldStr(pre[0], "on_error") == "deny");
  CHECK(pre[0].GetBool("async") == false);
  CHECK(FieldStr(pre[0], "status_message") == "checking");
  CHECK(pre[0].GetUint64("additional_context_limit") == 1200U);
  CHECK(RequireField(pre[0], "sandbox").GetBool("enabled") == true);
  CHECK(RequireField(pre[0], "sandbox").GetUint64("max_memory_bytes") == 2048U);
  CHECK(RequireField(pre[0], "env").IsObject());
  CHECK(FieldStr(pre[1], "name") == "p-pre");
  CHECK(FieldStr(pre[1], "source") == "project");

  CHECK(RequireArray(groups, "post_tool_use", 1)[0].GetBool("async") == true);
  CHECK(
      RequireField(RequireArray(groups, "user_prompt_submit", 1)[0], "sandbox")
          .GetBool("enabled") == false);
  CHECK(RequireArray(groups, "pre_compact", 1)[0].IsObject());
  CHECK(RequireArray(groups, "stop", 1)[0].GetUint64("timeout_ms") == 45678U);
  CHECK(RequireField(doc, "diagnostics").IsArray());

  // Text output lists all events and fields.
  out.clear();
  REQUIRE(run({"list"}, &out, &err) == 0);
  CheckContainsAll(out, {"pre_tool_use", "post_tool_use", "user_prompt_submit",
                         "pre_compact", "stop", "max_stop_continuations",
                         "project_trust_state", "async=true",
                         "sandbox=", "additional_context_limit=", "timeout_ms=",
                         "on_error=", "status_message: checking"});

  // Untrusted project .pike/hooks.json skipped with diagnostic.
  IsolatedCliEnv env2;
  const std::string ws2 = env2.Root() + "/ws2";
  WriteFileWithParents(
      ws2 + "/.pike/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"command":["/bin/true"]}]}})");
  std::string out2, err2;
  REQUIRE(pike::cli::RunHooksCommand(
              std::vector<std::string_view>{"list", "--json"}, ws2,
              env2.ConfigDir(), &out2, &err2) == 0);
  AssertJsonLineSnakeCase(out2);
  const auto doc2 = ParseJson(out2);
  CHECK(doc2.GetBool("project_trusted") == false);
  CHECK(FieldStr(doc2, "project_trust_state") == "undecided");
  CHECK(RequireArray(RequireField(doc2, "hooks"), "pre_tool_use").empty());
  CHECK_FALSE(RequireArray(doc2, "diagnostics").empty());
}

TEST_CASE("Hooks list CLI subprocess flags and LoadHooksConfig precedence") {
  IsolatedCliEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root();
  WriteFileWithParents(
      cdir + "/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"name":"u","command":["u"]}]}})");
  const std::string exp = env.Root() + "/explicit-hooks.json";
  WriteFileWithParents(exp,
                       R"({"hooks":{"stop":[{"name":"e","command":["e"]}]}})");

  const auto envp = env.Env({"PATH=/usr/bin:/bin"});
  const auto r_default = RunPike({"hooks", "list", "--json"}, envp, ws);
  REQUIRE(r_default.exit_code == 0);
  AssertJsonLineSnakeCase(pike::TrimAscii(r_default.stdout_text));
  CheckHas(r_default.stdout_text, "\"u\"");

  const auto r_exp =
      RunPike({"hooks", "list", "--hooks", exp, "--json"}, envp, ws);
  CAPTURE(r_exp.stderr_text);
  REQUIRE(r_exp.exit_code == 0);
  AssertJsonLineSnakeCase(pike::TrimAscii(r_exp.stdout_text));
  const auto doc_exp = ParseJson(r_exp.stdout_text);
  CHECK(FieldStr(RequireArray(RequireField(doc_exp, "hooks"), "stop", 1)[0],
                 "source") == "explicit");
  CHECK(RequireArray(RequireField(doc_exp, "hooks"), "pre_tool_use").empty());

  const auto r_nh =
      RunPike({"hooks", "list", "--no-hooks", "--json"}, envp, ws);
  REQUIRE(r_nh.exit_code == 0);
  CHECK(RequireArray(RequireField(ParseJson(r_nh.stdout_text), "hooks"),
                     "pre_tool_use")
            .empty());

  const auto r_both = RunPike(
      {"hooks", "list", "--hooks", exp, "--no-hooks", "--json"}, envp, ws);
  CHECK(r_both.exit_code == 0);
  CHECK(
      RequireArray(RequireField(ParseJson(r_both.stdout_text), "hooks"), "stop")
          .empty());

  // --agent-dir forwards config dir for hooks list.
  const auto r_agent =
      RunPike({"--agent-dir", cdir, "hooks", "list", "--json"}, envp, ws);
  CHECK(r_agent.exit_code == 0);
  CheckHas(r_agent.stdout_text, "\"u\"");

  // LoadHooksConfig no_hooks takes precedence over explicit_path even when
  // explicit file is missing or malformed; without no_hooks it fails fast.
  const std::string malformed = env.Root() + "/malformed-hooks.json";
  WriteFile(malformed, "{not json");
  const auto skipped = pike::config::LoadHooksConfig({
      .cwd = ws,
      .config_dir = cdir,
      .no_hooks = true,
      .explicit_path = malformed,
  });
  REQUIRE(skipped.has_value());
  CHECK(skipped->config.pre_tool_use.empty());
  CHECK(skipped->config.post_tool_use.empty());
  CHECK(skipped->config.user_prompt_submit.empty());
  CHECK(skipped->config.pre_compact.empty());
  CHECK(skipped->config.stop.empty());
  CHECK(skipped->diagnostics.empty());

  const auto checked = pike::config::LoadHooksConfig({
      .cwd = ws,
      .config_dir = cdir,
      .no_hooks = false,
      .explicit_path = malformed,
  });
  CHECK_FALSE(checked.has_value());
  CHECK(checked.error().code == ErrorCode::kParseError);
}
