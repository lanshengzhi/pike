#include <doctest/doctest.h>

#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/Json.hpp"

#include <sys/stat.h>

#include <filesystem>
#include <string>
#include <vector>

namespace {

using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using pike::test::sse::ChatTurn;

struct CliHooksFixture {
  IsolatedCliEnv cli{};
  std::string ws;
  std::string hits;
  std::string sse_file;

  CliHooksFixture() : ws(cli.Root()), hits(cli.Root() + "/hits.log") {
    sse_file = cli.Root() + "/reply.sse";
    WriteFile(sse_file, ChatTurn("mock reply ok"));
  }

  std::string WriteScript(std::string_view name, std::string_view body) const {
    const std::string path = cli.Root() + "/" + std::string{name} + "-hook.sh";
    WriteFile(path, "#!/bin/sh\n" + std::string{body} + "\n");
    REQUIRE(::chmod(path.c_str(), 0755) == 0);
    return path;
  }

  std::string MarkerScript(std::string_view name, std::string_view tag) const {
    return WriteScript(name, "printf '" + std::string{tag} + "\\n' >> \"" +
                                 hits + "\"\nexit 0\n");
  }

  void WriteUserHooks(const std::string& script) const {
    WriteFileWithParents(
        cli.ConfigDir() + "/hooks.json",
        R"({"hooks":{"user_prompt_submit":[{"name":"u-h","command":[")" +
            script + R"("]}]}})");
  }

  void WriteTrustedProjectHooks(const std::string& script) const {
    WriteFileWithParents(
        ws + "/.pike/hooks.json",
        R"({"hooks":{"user_prompt_submit":[{"name":"p-h","command":[")" +
            script + R"("]}]}})");
    REQUIRE(pike::config::ProjectTrustStore{cli.ConfigDir()}
                .Set(ws, pike::config::TrustDecision::kTrusted)
                .has_value());
  }

  std::string WriteHooksFile(std::string_view name,
                             const std::string& command_path) const {
    const std::string path = cli.Root() + "/" + std::string{name};
    WriteFile(
        path,
        R"({"hooks":{"user_prompt_submit":[{"name":"exp-h","command":[")" +
            command_path + R"("]}]}})");
    return path;
  }

  std::vector<std::string> Env(std::vector<std::string> extra = {}) const {
    std::vector<std::string> base = cli.Env({
        "PATH=/usr/bin:/bin",
        "PIKE_PROVIDER=mock",
        "PIKE_MOCK_SSE=" + sse_file,
    });
    for (auto& e : extra) base.push_back(std::move(e));
    return base;
  }

  RunResult RunPrint(std::vector<std::string> args,
                     std::vector<std::string> extra_env = {}) const {
    std::vector<std::string> full{"-p", "--no-session", "--no-mcp"};
    for (auto& a : args) full.push_back(std::move(a));
    full.push_back("say hi");
    return RunPike(full, Env(std::move(extra_env)), ws);
  }
};

}  // namespace

TEST_CASE(
    "Hooks CLI: ParsePikeCli --hooks and --no-hooks flags and conflicts") {
  const CliEnvironment headless{};
  auto no_h = ParsePikeCli(
      std::vector<std::string_view>{"pike", "-p", "--no-hooks", "hi"},
      headless);
  REQUIRE(no_h.has_value());
  CHECK(no_h->action == CliAction::kPrint);
  CHECK(no_h->runtime.spec.no_hooks);
  CHECK(no_h->runtime.spec.hooks_config_path.empty());

  auto with_h =
      ParsePikeCli(std::vector<std::string_view>{"pike", "-p", "--hooks",
                                                 "/tmp/my-hooks.json", "hi"},
                   headless);
  REQUIRE(with_h.has_value());
  CHECK_FALSE(with_h->runtime.spec.no_hooks);
  CHECK(with_h->runtime.spec.hooks_config_path == "/tmp/my-hooks.json");

  auto host_h = ParsePikeCli(
      std::vector<std::string_view>{"pike", "--mode", "host",
                                    "--hooks=/tmp/host-hooks.json"},
      headless);
  REQUIRE(host_h.has_value());
  CHECK(host_h->action == CliAction::kHost);
  CHECK(host_h->runtime.spec.hooks_config_path == "/tmp/host-hooks.json");

  auto host_nh = ParsePikeCli(
      std::vector<std::string_view>{"pike", "--mode", "host", "--no-hooks"},
      headless);
  REQUIRE(host_nh.has_value());
  CHECK(host_nh->action == CliAction::kHost);
  CHECK(host_nh->runtime.spec.no_hooks);

  for (const auto& bad :
       {std::vector<std::string_view>{"pike", "-p", "--hooks", "a",
                                      "--no-hooks", "hi"},
        std::vector<std::string_view>{"pike", "-p", "--no-hooks", "--hooks=a",
                                      "hi"},
        std::vector<std::string_view>{"pike", "-p", "--hooks", "", "hi"},
        std::vector<std::string_view>{"pike", "-p", "--hooks="},
        std::vector<std::string_view>{"pike", "-p", "--hooks"}}) {
    CAPTURE(bad.back());
    const auto r = ParsePikeCli(bad, headless);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == ErrorCode::kInvalidArgument);
  }

  // Leading `pike hooks` subcommand still forwards its own flags untouched.
  auto list_h = ParsePikeCli(
      std::vector<std::string_view>{"pike", "hooks", "list", "--hooks",
                                    "/tmp/x.json", "--json"},
      headless);
  REQUIRE(list_h.has_value());
  CHECK(list_h->action == CliAction::kHooks);
  CHECK(list_h->hooks_args ==
        std::vector<std::string>{"list", "--hooks", "/tmp/x.json", "--json"});

  auto list_nh =
      ParsePikeCli(std::vector<std::string_view>{"pike", "hooks", "list",
                                                 "--no-hooks", "--json"},
                   headless);
  REQUIRE(list_nh.has_value());
  CHECK(list_nh->action == CliAction::kHooks);
  CHECK(list_nh->hooks_args ==
        std::vector<std::string>{"list", "--no-hooks", "--json"});

  CheckHas(FormatPikeHelp(), "--hooks");
  CheckHas(FormatPikeHelp(), "--no-hooks");
}

TEST_CASE("Hooks CLI: local pike -p hooks overrides and fail-fast E2E") {
  CliHooksFixture f;
  f.WriteUserHooks(f.MarkerScript("user", "user"));
  f.WriteTrustedProjectHooks(f.MarkerScript("proj", "project"));

  SUBCASE("default discovery runs user then project hooks") {
    const auto r = f.RunPrint({});
    CAPTURE(r.stderr_text);
    REQUIRE(r.exit_code == 0);
    CheckHas(r.stdout_text, "mock reply ok");
    CHECK(ReadFileOrEmpty(f.hits) == "user\nproject\n");
  }

  SUBCASE("--no-hooks suppresses user and project hooks") {
    const auto r = f.RunPrint({"--no-hooks"});
    CAPTURE(r.stderr_text);
    REQUIRE(r.exit_code == 0);
    CheckHas(r.stdout_text, "mock reply ok");
    CHECK_FALSE(std::filesystem::exists(f.hits));
  }

  SUBCASE("--hooks explicit replaces user and project discovery") {
    const std::string exp_script = f.MarkerScript("explicit", "explicit");
    const std::string exp_file = f.WriteHooksFile("exp.json", exp_script);
    const auto r = f.RunPrint({"--hooks", exp_file});
    CAPTURE(r.stderr_text);
    REQUIRE(r.exit_code == 0);
    CheckHas(r.stdout_text, "mock reply ok");
    CHECK(ReadFileOrEmpty(f.hits) == "explicit\n");
  }

  SUBCASE("explicit invalid files fail fast with zero model or hook effects") {
    const std::string malformed = f.cli.Root() + "/malformed.json";
    WriteFile(malformed, "{broken json");
    const std::string bad_entry = f.cli.Root() + "/bad-entry.json";
    WriteFile(
        bad_entry,
        R"({"hooks":{"user_prompt_submit":[{"command":["x"],"timeout_ms":0}]}})");
    const std::string capture = f.cli.Root() + "/model-capture";

    for (const auto& path : {std::string{f.cli.Root() + "/absent-hooks.json"},
                             malformed, bad_entry}) {
      CAPTURE(path);
      const auto r =
          f.RunPrint({"--hooks", path}, {"PIKE_MOCK_CAPTURE_DIR=" + capture});
      CHECK(r.exit_code == 2);
      CHECK_FALSE(r.stderr_text.empty());
      CHECK(ReadFileOrEmpty(f.hits).empty());
      std::error_code ec;
      CHECK_FALSE(std::filesystem::exists(capture + "/request-0.json", ec));
    }
  }

  SUBCASE("same invalid entry under default discovery is non-fatal") {
    WriteFileWithParents(
        f.cli.ConfigDir() + "/hooks.json",
        R"({"hooks":{"user_prompt_submit":[{"command":["x"],"timeout_ms":0}]}})");
    const auto r = f.RunPrint({});
    CAPTURE(r.stderr_text);
    CHECK(r.exit_code == 0);
    CheckHas(r.stdout_text, "mock reply ok");
    // Invalid user entry skipped with diagnostic; trusted project hook still
    // runs.
    CHECK(ReadFileOrEmpty(f.hits) == "project\n");
  }

  SUBCASE("conflicting or empty global hook flags exit 2") {
    CHECK(f.RunPrint({"--hooks", "/tmp/x.json", "--no-hooks"}).exit_code == 2);
    CHECK(f.RunPrint({"--hooks", ""}).exit_code == 2);
    CHECK(ReadFileOrEmpty(f.hits).empty());
  }
}

namespace {

void RunHostPromptAndWait(HostTestClient& client) {
  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  const auto init_resp = ParseJson(client.WaitResponse("init"));
  REQUIRE(init_resp.GetBool("success") == true);
  client.SendRequest("p1", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "hi"); });
  std::vector<std::string> frames;
  const auto resp = ParseJson(client.WaitResponse("p1", &frames));
  REQUIRE(resp.GetBool("success") == true);
  const auto finished = client.WaitPatch("run_finished", &frames);
  CHECK_FALSE(finished.empty());
}

std::size_t CountHookFrames(const HostTestClient& client) {
  std::size_t count = 0;
  for (const auto& f : client.Transcript()) {
    if (f.dir != "s2c") continue;
    const auto doc = pike::json::ParseDoc(f.line);
    if (!doc.has_value() || doc->Root().GetString("event") != "patch") continue;
    const auto kind = doc->Root().Find("patch").GetString("kind");
    if (kind == "hook_started" || kind == "hook_completed") ++count;
  }
  return count;
}

}  // namespace

TEST_CASE("Hooks CLI: --mode host --no-hooks and --hooks E2E") {
  SUBCASE("--mode host --no-hooks suppresses user and project hooks") {
    CliHooksFixture f;
    f.WriteUserHooks(f.MarkerScript("user", "user"));
    f.WriteTrustedProjectHooks(f.MarkerScript("proj", "project"));
    EventLoop loop;
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio(
        {"--mode", "host", "--no-session", "--no-mcp", "--no-hooks"}, f.Env(),
        f.ws));
    RunHostPromptAndWait(client);
    client.Close();
    CHECK(CountHookFrames(client) == 0U);
    CHECK_FALSE(std::filesystem::exists(f.hits));
  }

  SUBCASE("--mode host --hooks runs explicit hook instead of discovery") {
    CliHooksFixture f;
    f.WriteUserHooks(f.MarkerScript("user", "user"));
    f.WriteTrustedProjectHooks(f.MarkerScript("proj", "project"));
    const std::string exp_script = f.MarkerScript("exp", "explicit");
    const std::string exp_file = f.WriteHooksFile("host-exp.json", exp_script);
    EventLoop loop;
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio(
        {"--mode", "host", "--no-session", "--no-mcp", "--hooks", exp_file},
        f.Env(), f.ws));
    RunHostPromptAndWait(client);
    client.Close();
    CHECK(ReadFileOrEmpty(f.hits) == "explicit\n");
  }

  SUBCASE("--mode host with missing --hooks exits 2 before opening session") {
    CliHooksFixture f;
    const std::string missing = f.cli.Root() + "/missing-host-hooks.json";
    EventLoop loop;
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio(
        {"--mode", "host", "--no-session", "--no-mcp", "--hooks", missing},
        f.Env(), f.ws));
    const auto out = client.WaitForExit(std::chrono::seconds{10});
    REQUIRE(out.has_value());
    CHECK(out->exit_code == 2);
    CheckHas(client.Stderr(), "missing-host-hooks.json");
  }
}
