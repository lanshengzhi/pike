#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/UniqueFd.hpp"

#include <sys/inotify.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <set>

namespace {

using namespace pike;
using namespace pike::test;

TEST_CASE("Startup discovery opens only the trusted suffix of the worktree") {
  TempDir root;
  const auto repo = root.Path() + "/repo";
  const auto middle = repo + "/middle";
  const auto leaf = middle + "/leaf";
  const auto agent = root.Path() + "/agent";
  CreateDirectories(repo + "/.git");
  const std::array dirs{root.Path(), repo, middle, leaf};
  const std::array markers{"ABOVE_CONTEXT", "ROOT_CONTEXT", "MIDDLE_CONTEXT",
                           "LEAF_CONTEXT"};
  const std::array skills{"above-skill", "root-skill", "middle-skill",
                          "leaf-skill"};
  for (std::size_t i = 0; i < dirs.size(); ++i) {
    REQUIRE(TryWriteFileWithParents(dirs[i] + "/AGENTS.md", markers[i]));
    REQUIRE(TryWriteFileWithParents(
        dirs[i] + "/.agents/skills/" + skills[i] + "/SKILL.md",
        "---\ndescription: Demo\n---\nBody."));
  }
  REQUIRE(TryWriteFileWithParents(agent + "/AGENTS.md", "USER_CONTEXT"));
  const config::ProjectTrustStore store{agent};
  using config::TrustDecision;
  std::size_t first = 4;
  std::vector<std::string> args{"-p", "--no-session", "--no-mcp", "hello"};
  SUBCASE("leaf grant") {
    REQUIRE(store.Set(leaf, TrustDecision::kTrusted).has_value());
    first = 3;
  }
  SUBCASE("middle refusal separates two grants") {
    REQUIRE(store
                .SetMany({{repo, TrustDecision::kTrusted},
                          {middle, TrustDecision::kUntrusted},
                          {leaf, TrustDecision::kTrusted}})
                .has_value());
    first = 3;
  }
  SUBCASE("the repository grant covers the entire worktree") {
    REQUIRE(store.Set(root.Path(), TrustDecision::kTrusted).has_value());
    WriteFile(repo + "/.gitignore", "middle/leaf/.agents/skills/leaf-skill/\n");
    first = 1;
  }
  SUBCASE("a linked worktree stops at its own marker") {
    REQUIRE(::rmdir((repo + "/.git").c_str()) == 0);
    WriteFile(repo + "/.git", "gitdir: ../admin/worktrees/test\n");
    REQUIRE(store.Set(root.Path(), TrustDecision::kTrusted).has_value());
    first = 1;
  }
  SUBCASE("outside Git only cwd is eligible") {
    REQUIRE(::rmdir((repo + "/.git").c_str()) == 0);
    REQUIRE(store.Set(root.Path(), TrustDecision::kTrusted).has_value());
    first = 3;
  }
  SUBCASE("undecided") {}
  SUBCASE("a refusal overrides the parent grant") {
    REQUIRE(store.Set(repo, TrustDecision::kTrusted).has_value());
    REQUIRE(store.Set(middle, TrustDecision::kUntrusted).has_value());
  }
  SUBCASE("launch refusal overrides saved trust") {
    REQUIRE(store.Set(repo, TrustDecision::kTrusted).has_value());
    args.push_back("--no-approve");
  }
  SUBCASE("conflicting flags cannot override a refusal") {
    args.push_back("--no-approve");
    args.push_back("--approve");
  }
  SUBCASE("a later refusal cancels approval") {
    args.push_back("--approve");
    args.push_back("--no-approve");
  }
  SUBCASE("launch approval is local to cwd") {
    args.push_back("--approve");
    first = 3;
  }
  SUBCASE("malformed trust cannot grant access") {
    WriteFile(store.path(), "{\"" + repo + "\":true,\"" + repo + "\":false}");
    args.push_back("--approve");
  }
  SUBCASE("an invalid boundary cannot grant access") {
    REQUIRE(::rmdir((repo + "/.git").c_str()) == 0);
    WriteFile(repo + "/.git", "invalid");
    REQUIRE(store.Set(repo, TrustDecision::kTrusted).has_value());
  }

  UniqueFd events{::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)};
  REQUIRE(events.Valid());
  std::set<int> expected;
  for (std::size_t i = 0; i < dirs.size(); ++i) {
    for (const auto& path :
         {dirs[i] + "/AGENTS.md",
          dirs[i] + "/.agents/skills/" + skills[i] + "/SKILL.md"}) {
      const int watch =
          ::inotify_add_watch(events.Get(), path.c_str(), IN_OPEN);
      REQUIRE(watch >= 0);
      if (i >= first) expected.insert(watch);
    }
  }
  TempDir cap;
  const auto result =
      RunPike(args,
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_CAPTURE_DIR=" + cap.Path(),
               "PIKE_CONFIG_DIR=" + agent, "HOME=" + root.Path() + "/home"},
              leaf);
  REQUIRE(result.exit_code == 0);
  const auto request = ReadJsonFile(cap.Path() + "/request-0.json");
  REQUIRE(request.has_value());
  const auto system = request->GetString("system");
  REQUIRE(system.has_value());
  CheckHas(*system, "USER_CONTEXT");
  auto previous = system->find("USER_CONTEXT");
  auto previous_skill = system->size();
  for (std::size_t i = 0; i < dirs.size(); ++i) {
    CAPTURE(dirs[i]);
    const auto pos = system->find(markers[i]);
    CHECK((pos != std::string_view::npos) == (i >= first));
    CHECK(system->contains(skills[i]) == (i >= first));
    if (i >= first) {
      CHECK(previous < pos);
      previous = pos;
      const auto skill = system->find(skills[i]);
      CHECK(skill < previous_skill);
      previous_skill = skill;
    }
  }
  // Each watched file generates a fixed-size event without a filename.
  std::set<int> opened;
  inotify_event event{};
  while (::read(events.Get(), &event, sizeof(event)) == sizeof(event)) {
    opened.insert(event.wd);
  }
  const int read_error = errno;
  CHECK(read_error == EAGAIN);
  CHECK(opened == expected);
}

TEST_CASE("Startup discovery honors refusal when listing models") {
  IsolatedCliEnv cli;
  const config::ProjectTrustStore store{cli.ConfigDir()};
  REQUIRE(store.Set(cli.Root(), config::TrustDecision::kTrusted).has_value());
  const auto path = cli.Root() + "/.pike/config.json";
  WriteFileWithParents(path, R"({"default_model":"project-only"})");
  UniqueFd events{::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)};
  REQUIRE(events.Valid());
  REQUIRE(::inotify_add_watch(events.Get(), path.c_str(), IN_OPEN) >= 0);
  const auto result = RunPike({"--list-models", "--offline", "--no-approve"},
                              cli.Env({}), cli.Root());
  REQUIRE(result.exit_code == 0);
  inotify_event event{};
  const auto count = ::read(events.Get(), &event, sizeof(event));
  const int read_error = errno;
  CHECK(count == -1);
  CHECK(read_error == EAGAIN);
}

TEST_CASE(
    "Startup discovery resolves workspace aliases under launch approval") {
  TempDir root;
  const auto repo = root.Path() + "/repo";
  const auto agent = root.Path() + "/agent";
  const auto ws_link = root.Path() + "/ws-link";
  const auto agent_link = root.Path() + "/agent-link";
  CreateDirectories(repo + "/.git");
  CreateDirectories(agent);
  WriteFile(repo + "/AGENTS.md", "ALIAS_WS_CONTEXT");
  REQUIRE(::symlink(repo.c_str(), ws_link.c_str()) == 0);
  REQUIRE(::symlink(agent.c_str(), agent_link.c_str()) == 0);

  auto run_case = [&](const std::string& workspace, const std::string& cfg,
                      bool approve) {
    TempDir cap;
    std::vector<std::string> args{"-p", "--no-session", "hello"};
    if (approve) args.push_back("--approve");
    std::vector<std::string> env{
        "PIKE_PROVIDER=mock",
        "PIKE_MOCK_CAPTURE_DIR=" + cap.Path(),
        "PIKE_CONFIG_DIR=" + cfg,
        "HOME=" + root.Path() + "/home",
        "PIKE_DATA_DIR=" + root.Path() + "/data",
        "PIKE_STATE_DIR=" + root.Path() + "/state",
        "PIKE_SESSION_DIR=" + root.Path() + "/sessions",
        "PIKE_WORKSPACE=" + workspace};
    const auto result = RunPike(args, env, repo);
    INFO(result.stderr_text);
    REQUIRE(result.exit_code == 0);
    const auto request = ReadJsonFile(cap.Path() + "/request-0.json");
    REQUIRE(request.has_value());
    const auto system = request->GetString("system");
    REQUIRE(system.has_value());
    CheckHas(*system, "USER");
    CHECK(system->contains("ALIAS_WS_CONTEXT"));
  };

  SUBCASE("symlinked workspace loads without fatal MCP error") {
    // Give user context so CheckHas USER holds independently of project trust.
    WriteFile(agent + "/AGENTS.md", "USER_CONTEXT");
    run_case(ws_link, agent, true);
  }
  SUBCASE("trailing slash workspace keeps launch approval") {
    WriteFile(agent + "/AGENTS.md", "USER_CONTEXT");
    run_case(repo + "/", agent, true);
  }
  SUBCASE("saved trust reads through symlinked config directory") {
    WriteFile(agent + "/AGENTS.md", "USER_CONTEXT");
    REQUIRE(config::ProjectTrustStore{agent}.Set(
        repo, config::TrustDecision::kTrusted));
    run_case(repo, agent_link, false);
  }
}

TEST_CASE("Model listing applies launch trust decisions to project settings") {
  IsolatedCliEnv cli;
  const auto path = cli.Root() + "/.pike/config.json";
  WriteFileWithParents(path, R"({"default_model":"project-only"})");
  UniqueFd events{::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)};
  REQUIRE(events.Valid());
  REQUIRE(::inotify_add_watch(events.Get(), path.c_str(), IN_OPEN) >= 0);
  const auto result = RunPike({"--list-models", "--offline", "--approve"},
                              cli.Env({}), cli.Root());
  REQUIRE(result.exit_code == 0);
  inotify_event event{};
  CHECK(::read(events.Get(), &event, sizeof(event)) == sizeof(event));
}

TEST_CASE("Startup discovery keeps launch refusal across Host trust commands") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const config::ProjectTrustStore store{cli.ConfigDir()};
  REQUIRE(store.Set(cli.Root(), config::TrustDecision::kTrusted).has_value());
  WriteFile(cli.Root() + "/AGENTS.md", "PROJECT_CONTEXT");
  WriteFileWithParents(cli.Root() + "/.pike/skills/blocked/SKILL.md",
                       "---\ndescription: Blocked Skill\n---\nBody");
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--no-approve"},
      cli.Env({"PIKE_PROVIDER=mock"}), cli.Root()));
  client.SendRequest("init", "initialize",
                     [](json::Writer& w) { w.Field("protocol_version", 1U); });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  for (const auto action : {"trust", "trust_session_only", "trust_parent"}) {
    client.SendRequest(action, "set_project_trust",
                       [&](json::Writer& w) { w.Field("action", action); });
    const auto reply = ParseJson(client.WaitResponse(action));
    CHECK(reply.GetBool("success") == false);
    CHECK(reply.GetString("error_code") == "permission_denied");
  }
  client.SendRequest("snapshot", "get_snapshot");
  const auto snapshot = ParseJson(client.WaitResponse("snapshot"));
  REQUIRE(snapshot.GetBool("success") == true);
  const auto resources = JsonPath(snapshot, "data", "snapshot", "resources");
  CHECK(resources.GetBool("project_trusted") == false);
  CHECK(RequireArray(resources, "skills").empty());
}

}  // namespace
