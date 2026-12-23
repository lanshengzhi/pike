#include "HostClient.hpp"
#include "JsonTestHelpers.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/cli/HooksCommand.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hooks_cli_test {

using pike::test::CheckContainsAll;
using pike::test::RequireField;

std::string_view StrOf(const pike::json::Value& v) {
  const auto* s = v.AsString();
  REQUIRE(s != nullptr);
  return std::string_view{*s};
}

std::string_view FieldStr(const pike::json::Value& obj, std::string_view key) {
  return StrOf(RequireField(obj, key));
}

}  // namespace hooks_cli_test

TEST_CASE("HooksCommand: RunHooksCommand JSON, text, trust, and diagnostics") {
  using namespace pike::test;
  using namespace hooks_cli_test;

  IsolatedCliEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/ws";
  CreateDirectories(ws);

  auto run = [&](std::vector<std::string_view> args, std::string* out,
                 std::string* err) {
    return pike::cli::RunHooksCommand(args, ws, cdir, out, err);
  };

  SUBCASE("empty config emits valid snake_case JSON with all five events") {
    std::string out, err;
    CHECK(run({"list", "--json"}, &out, &err) == 0);
    CHECK(err.empty());
    AssertJsonLineSnakeCase(out);
    const auto doc = ParseJson(out);
    CHECK(doc.IsObject());
    CHECK_FALSE(FieldStr(doc, "project_trust_state").empty());
    CHECK(doc.GetBool("project_trusted").has_value());
    CHECK(doc.GetUint64("max_stop_continuations") == 3U);

    const auto& groups = RequireField(doc, "hooks");
    REQUIRE(groups.IsObject());
    std::vector<std::string> keys;
    const auto parsed = pike::json::ParseDoc(out);
    REQUIRE(parsed.has_value());
    const auto hooks_view = parsed->Root().Find("hooks");
    REQUIRE(hooks_view.IsObject());
    for (auto it = hooks_view.ObjectIter(); it.Next();) {
      keys.emplace_back(it.Key());
    }
    CHECK(keys == std::vector<std::string>{"pre_tool_use", "post_tool_use",
                                           "user_prompt_submit", "pre_compact",
                                           "stop"});
    for (std::string_view ev : {"pre_tool_use", "post_tool_use",
                                "user_prompt_submit", "pre_compact", "stop"}) {
      CHECK(RequireArray(groups, ev).empty());
    }
    CHECK(RequireArray(doc, "diagnostics").empty());

    out.clear();
    CHECK(run({"list"}, &out, &err) == 0);
    CheckContainsAll(
        out, {"project_trust_state", "max_stop_continuations", "pre_tool_use",
              "post_tool_use", "user_prompt_submit", "pre_compact", "stop"});
  }

  SUBCASE("user before project order and full per-hook fields") {
    WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"u-hook","command":["u-guard"],"matcher":"edit","timeout_ms":1500,"on_error":"deny"}],"stop":[{"command":["u-stop"]}]}})");
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"max_stop_continuations":6,"hooks":{"pre_tool_use":[{"name":"p-hook","command":["./scripts/p-guard.sh","--x"]}]}})");
    REQUIRE(pike::config::ProjectTrustStore{cdir}
                .Set(ws, pike::config::TrustDecision::kTrusted)
                .has_value());

    std::string out, err;
    REQUIRE(run({"list", "--json"}, &out, &err) == 0);
    CHECK(err.empty());
    AssertJsonLineSnakeCase(out);
    const auto doc = ParseJson(out);
    CHECK(FieldStr(doc, "project_trust_state") == "trusted");
    CHECK(doc.GetBool("project_trusted") == true);
    CHECK(doc.GetUint64("max_stop_continuations") == 6U);

    const auto& groups = RequireField(doc, "hooks");
    const auto& pre = RequireArray(groups, "pre_tool_use", 2);
    CHECK(FieldStr(pre[0], "name") == "u-hook");
    CHECK(FieldStr(pre[0], "source") == "user");
    CHECK(FieldStr(pre[0], "source_path") == cdir + "/hooks.json");
    CHECK(FieldStr(pre[0], "matcher") == "edit");
    CHECK(pre[0].GetUint64("timeout_ms") == 1500U);
    CHECK(FieldStr(pre[0], "on_error") == "deny");
    CHECK(StrOf(RequireArray(pre[0], "command", 1)[0]) == "u-guard");

    CHECK(FieldStr(pre[1], "name") == "p-hook");
    CHECK(FieldStr(pre[1], "source") == "project");
    CHECK(FieldStr(pre[1], "source_path") == ws + "/.pike/hooks.json");
    CHECK(pre[1].GetUint64("timeout_ms") == 2000U);
    CHECK(FieldStr(pre[1], "on_error") == "warn");
    CHECK(StrOf(RequireArray(pre[1], "command")[0]) ==
          ws + "/.pike/scripts/p-guard.sh");

    const auto& stops = RequireArray(groups, "stop", 1);
    CHECK(stops[0].GetUint64("timeout_ms") == 30000U);

    out.clear();
    REQUIRE(run({"list"}, &out, &err) == 0);
    const std::size_t u_pos = out.find("u-hook");
    const std::size_t p_pos = out.find("p-hook");
    REQUIRE(u_pos != std::string::npos);
    REQUIRE(p_pos != std::string::npos);
    CHECK(u_pos < p_pos);
    CheckContainsAll(out, {"project_trust_state", "trusted", "source=user",
                           "source=project", "timeout_ms=1500", "on_error=deny",
                           "matcher=edit", ws + "/.pike/hooks.json"});
  }

  SUBCASE("untrusted project hooks skipped with diagnostic and exit 0") {
    WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"user-ok","command":["u"]}]}})");
    const std::string proj_path = ws + "/.pike/hooks.json";
    WriteFileWithParents(
        proj_path,
        R"({"hooks":{"pre_tool_use":[{"name":"proj-secret","command":["p"]}]}})");

    std::string out, err;
    REQUIRE(run({"list", "--json"}, &out, &err) == 0);
    CHECK(err.empty());
    AssertJsonLineSnakeCase(out);
    auto doc = ParseJson(out);
    CHECK(doc.GetBool("project_trusted") == false);
    CHECK(FieldStr(doc, "project_trust_state") == "undecided");
    CHECK(
        FieldStr(RequireArray(RequireField(doc, "hooks"), "pre_tool_use", 1)[0],
                 "name") == "user-ok");
    const auto& diags = RequireArray(doc, "diagnostics");
    REQUIRE_FALSE(diags.empty());
    CHECK(FieldStr(diags[0], "scope") == "hooks");

    REQUIRE(pike::config::ProjectTrustStore{cdir}
                .Set(ws, pike::config::TrustDecision::kUntrusted)
                .has_value());
    out.clear();
    REQUIRE(run({"list", "--json"}, &out, &err) == 0);
    doc = ParseJson(out);
    CHECK(FieldStr(doc, "project_trust_state") == "untrusted");
    CHECK(doc.GetBool("project_trusted") == false);
    CheckContainsAll(out, {proj_path});

    out.clear();
    REQUIRE(run({"list"}, &out, &err) == 0);
    CheckContainsAll(out, {"diagnostics", proj_path, "not trusted"});
  }

  SUBCASE("invalid entries surface in diagnostics with exit 0") {
    WriteFileWithParents(
        cdir + "/hooks.json",
        R"({"hooks":{"pre_tool_use":[{"name":"good","command":["g"]},{"name":"bad_to","command":["b"],"timeout_ms":0},{"name":"bad_re","command":["r"],"matcher":"["}]}})");
    std::string out, err;
    REQUIRE(run({"list", "--json"}, &out, &err) == 0);
    CHECK(err.empty());
    AssertJsonLineSnakeCase(out);
    const auto doc = ParseJson(out);
    CHECK(
        FieldStr(RequireArray(RequireField(doc, "hooks"), "pre_tool_use", 1)[0],
                 "name") == "good");
    CHECK(RequireArray(doc, "diagnostics").size() == 2U);

    out.clear();
    REQUIRE(run({"list"}, &out, &err) == 0);
    CheckContainsAll(out, {"good", "diagnostics", "invalid hook entry"});
  }

  SUBCASE("explicit --hooks and --no-hooks flags on list") {
    WriteFileWithParents(cdir + "/hooks.json",
                         R"({"hooks":{"pre_tool_use":[{"command":["u"]}]}})");
    const std::string exp = env.Root() + "/explicit.json";
    WriteFileWithParents(
        exp, R"({"hooks":{"pre_tool_use":[{"name":"ex","command":["e"]}]}})");
    std::string out, err;
    REQUIRE(run({"list", "--json", "--hooks", exp}, &out, &err) == 0);
    auto doc = ParseJson(out);
    const auto& pre =
        RequireArray(RequireField(doc, "hooks"), "pre_tool_use", 1);
    CHECK(FieldStr(pre[0], "source") == "explicit");
    CHECK(FieldStr(pre[0], "name") == "ex");

    out.clear();
    CHECK(run({"list", "--json", "--hooks", env.Root() + "/missing.json"}, &out,
              &err) != 0);
    CHECK_FALSE(err.empty());

    out.clear();
    err.clear();
    REQUIRE(run({"list", "--json", "--no-hooks"}, &out, &err) == 0);
    doc = ParseJson(out);
    CHECK(RequireArray(RequireField(doc, "hooks"), "pre_tool_use").empty());
  }

  SUBCASE("explicit --hooks fail-fast surfaces exit 1 on malformed async") {
    const std::string bad = env.Root() + "/bad-async-hooks.json";
    WriteFileWithParents(
        bad,
        R"({"hooks":{"pre_tool_use":[{"name":"bad","command":["x"],"async":123}]}})");
    std::string out, err;
    CHECK(run({"list", "--json", "--hooks", bad}, &out, &err) == 1);
    CheckContainsAll(err, {"async"});
  }

  SUBCASE("help and usage errors follow exit code conventions") {
    std::string out, err;
    CHECK(run({}, &out, &err) == 0);
    CheckContainsAll(out, {"Usage:", "pike hooks list"});

    out.clear();
    CHECK(run({"list", "--help"}, &out, &err) == 0);
    CheckContainsAll(out, {"Usage:"});

    CHECK(run({"bogus"}, &out, &err) == 2);
    CHECK(run({"list", "--bogus-flag"}, &out, &err) == 2);
    CHECK(run({"list", "extra-positional"}, &out, &err) == 2);
    CHECK(run({"list", "--hooks"}, &out, &err) == 2);
    CHECK_FALSE(err.empty());
  }
}

TEST_CASE(
    "HooksCommand: ParsePikeCli routes hooks subcommand without session") {
  using namespace pike::cli;
  using pike::test::CheckContainsAll;
  using Argv = std::vector<std::string>;

  auto p1 =
      ParsePikeCli(std::vector<std::string_view>{"pike", "hooks", "list"});
  REQUIRE(p1.has_value());
  CHECK(p1->action == CliAction::kHooks);
  CHECK(p1->hooks_args == Argv{"list"});

  auto p2 = ParsePikeCli(
      std::vector<std::string_view>{"pike", "hooks", "list", "--json"});
  REQUIRE(p2.has_value());
  CHECK(p2->action == CliAction::kHooks);
  CHECK(p2->hooks_args == Argv{"list", "--json"});

  auto p3 = ParsePikeCli(std::vector<std::string_view>{
      "pike", "--agent-dir", "/tmp/hooks-prof", "hooks", "list", "--json"});
  REQUIRE(p3.has_value());
  CHECK(p3->action == CliAction::kHooks);
  CHECK(p3->agent_dir == std::optional<std::string>{"/tmp/hooks-prof"});
  CHECK(p3->hooks_args == Argv{"list", "--json"});

  CheckContainsAll(FormatPikeHelp(), {"pike hooks list", "hooks"});
}

TEST_CASE("HooksCommand: real pike hooks list subprocess E2E (no network)") {
  using namespace pike::test;
  using namespace hooks_cli_test;

  IsolatedCliEnv env;
  const std::string cdir = env.ConfigDir();
  const std::string ws = env.Root() + "/repo";
  CreateDirectories(ws);

  WriteFileWithParents(
      cdir + "/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"name":"global-check","command":["guard"]}]}})");
  WriteFileWithParents(
      ws + "/.pike/hooks.json",
      R"({"hooks":{"pre_tool_use":[{"name":"repo-check","command":["./check.sh"]}]}})");

  auto untrusted = RunPike({"hooks", "list", "--json"}, env.Env(), ws);
  CHECK(untrusted.exit_code == 0);
  CHECK(untrusted.stderr_text.empty());
  AssertJsonLineSnakeCase(untrusted.stdout_text);
  const auto u_doc = ParseJson(untrusted.stdout_text);
  CHECK(u_doc.GetBool("project_trusted") == false);
  CHECK(FieldStr(u_doc, "project_trust_state") == "undecided");
  CHECK(
      FieldStr(RequireArray(RequireField(u_doc, "hooks"), "pre_tool_use", 1)[0],
               "name") == "global-check");
  CHECK_FALSE(RequireArray(u_doc, "diagnostics").empty());

  REQUIRE(pike::config::ProjectTrustStore{cdir}
              .Set(ws, pike::config::TrustDecision::kTrusted)
              .has_value());
  auto trusted = RunPike({"hooks", "list", "--json"}, env.Env(), ws);
  CHECK(trusted.exit_code == 0);
  CHECK(trusted.stderr_text.empty());
  AssertJsonLineSnakeCase(trusted.stdout_text);
  const auto t_doc = ParseJson(trusted.stdout_text);
  CHECK(FieldStr(t_doc, "project_trust_state") == "trusted");
  const auto& pre =
      RequireArray(RequireField(t_doc, "hooks"), "pre_tool_use", 2);
  CHECK(FieldStr(pre[0], "name") == "global-check");
  CHECK(FieldStr(pre[0], "source") == "user");
  CHECK(FieldStr(pre[1], "name") == "repo-check");
  CHECK(FieldStr(pre[1], "source") == "project");

  auto text_run =
      RunPike({"--agent-dir", cdir, "hooks", "list"}, env.Env(), ws);
  CHECK(text_run.exit_code == 0);
  CHECK(text_run.stderr_text.empty());
  CheckContainsAll(text_run.stdout_text,
                   {"global-check", "repo-check", "project_trust_state"});
  CHECK(text_run.stdout_text.find("Usage:\n  pike [OPTIONS]") ==
        std::string::npos);

  // Even attached to TTYs, `pike hooks list` runs the inspection command and
  // never falls through to starting an interactive TUI session.
  auto tty_run = RunPikeWithStreams(
      {"hooks", "list", "--json"}, env.Env(),
      {.cwd = ws, .stdin_text = "", .stdin_tty = true, .stdout_tty = true});
  CHECK(tty_run.exit_code == 0);
  const auto tty_doc = ParseJson(tty_run.stdout_text);
  CHECK(tty_doc.IsObject());
  CHECK(FieldStr(tty_doc, "project_trust_state") == "trusted");
  CHECK(
      RequireArray(RequireField(tty_doc, "hooks"), "pre_tool_use", 2).size() ==
      2U);
}
