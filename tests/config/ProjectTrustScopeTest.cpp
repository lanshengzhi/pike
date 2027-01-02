#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ResourceLoader.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace pike::config;
using namespace pike::test;

TEST_CASE("Project Trust grants only a continuous suffix of the worktree") {
  using Decision = TrustDecision;
  const std::vector alphabet{Decision::kUndecided, Decision::kTrusted,
                             Decision::kUntrusted};
  const property::Property<Decision> prop{
      .generate = [&](property::Rng& rng) { return alphabet[rng.Below(3)]; },
      .run = [](const std::vector<Decision>& decisions)
          -> std::optional<std::string> {
        TempDir base;
        const std::string agent = base.Path() + "/agent";
        std::string cwd = base.Path() + "/repo";
        CreateDirectories(cwd + "/.git");
        std::vector<ProjectTrustUpdate> updates;
        std::vector<std::string> expected;
        bool authorized = false;
        for (const auto decision : decisions) {
          CreateDirectories(cwd);
          updates.push_back({cwd, decision});
          if (decision == Decision::kUntrusted) {
            expected.clear();
            authorized = false;
          } else if (decision == Decision::kTrusted) {
            authorized = true;
          }
          if (authorized) expected.insert(expected.begin(), cwd);
          if (updates.size() < decisions.size()) cwd += "/child";
        }
        const ProjectTrustStore store{agent};
        if (!store.SetMany(updates)) return "failed to persist decisions";
        const auto trust =
            ResolveProjectTrust({.cwd = cwd, .config_dir = agent});
        std::vector<std::string> actual;
        for (const auto& dir : trust.project_dirs) actual.push_back(dir.path);
        if (trust.trusted != authorized || actual != expected) {
          return "wrong authorized directories";
        }
        return std::nullopt;
      },
      .print =
          [](Decision decision) {
            return std::string{
                std::array{"undecided", "grant",
                           "refuse"}[static_cast<std::size_t>(decision)]};
          }};
  property::CheckExhaustive(prop, alphabet);
  property::Check(prop, {.max_ops = 12});
}

TEST_CASE("Project Trust fails closed when the worktree exceeds 64 levels") {
  TempDir base;
  auto cwd = base.Path() + "/repo";
  CreateDirectories(cwd + "/.git");
  for (int i = 1; i < 64; ++i) cwd += "/a";
  CreateDirectories(cwd + "/a");
  const auto agent = base.Path() + "/agent";
  REQUIRE(ProjectTrustStore{agent}.Set(base.Path(), TrustDecision::kTrusted));
  const auto within = ResolveProjectTrust({.cwd = cwd, .config_dir = agent});
  CHECK(within.project_dirs.size() == 64);
  const auto beyond =
      ResolveProjectTrust({.cwd = cwd + "/a", .config_dir = agent});
  CHECK_FALSE(beyond.trusted);
  CHECK(beyond.project_dirs.empty());
  CHECK_FALSE(beyond.diagnostics.empty());
}

TEST_CASE("Project Trust rejects invalid saved inputs before approval") {
  TempDir base;
  const auto cwd = base.Path() + "/repo";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(cwd);
  CreateDirectories(agent);
  const ProjectTrustStore store{agent};
  const auto valid = "{\"" + cwd + "\":true}";
  SUBCASE("empty") { WriteFile(store.path(), ""); }
  SUBCASE("malformed") { WriteFile(store.path(), "{"); }
  SUBCASE("invalid value") { WriteFile(store.path(), "{\"" + cwd + "\":1}"); }
  SUBCASE("oversized") {
    WriteFile(store.path(), valid + std::string(4U * 1024U * 1024U, ' '));
  }
  SUBCASE("symlink") {
    const auto outside = base.Path() + "/outside";
    WriteFile(outside, valid);
    REQUIRE(::symlink(outside.c_str(), store.path().c_str()) == 0);
  }
  SUBCASE("hard link") {
    const auto outside = base.Path() + "/outside";
    WriteFile(outside, valid);
    REQUIRE(::link(outside.c_str(), store.path().c_str()) == 0);
  }
  const auto trust = ResolveProjectTrust(
      {.cwd = cwd, .config_dir = agent, .trust_override = true});
  CHECK_FALSE(trust.trusted);
  CHECK(trust.state == "untrusted");
  CHECK_FALSE(trust.diagnostics.empty());
  std::error_code ec;
  std::filesystem::directory_iterator entries{agent, ec};
  REQUIRE_FALSE(ec);
  REQUIRE(entries != std::filesystem::directory_iterator{});
  CHECK(entries->path() == store.path());
  entries.increment(ec);
  REQUIRE_FALSE(ec);
  CHECK(entries == std::filesystem::directory_iterator{});
}

TEST_CASE("Project Trust reads through a symlinked config directory") {
  TempDir base;
  const auto repo = base.Path() + "/repo";
  const auto cwd = repo + "/leaf";
  const auto real_agent = base.Path() + "/agent";
  const auto link_agent = base.Path() + "/agent-link";
  CreateDirectories(repo + "/.git");
  CreateDirectories(cwd);
  CreateDirectories(real_agent);
  REQUIRE(::symlink(real_agent.c_str(), link_agent.c_str()) == 0);

  SUBCASE("absent trust file still allows launch approval") {
    const auto trust = ResolveProjectTrust(
        {.cwd = cwd, .config_dir = link_agent, .trust_override = true});
    CHECK(trust.trusted);
    REQUIRE(trust.project_dirs.size() == 1);
    CHECK(trust.project_dirs.front().path == cwd);
  }
  SUBCASE("saved decision applies through symlinked config directory") {
    REQUIRE(ProjectTrustStore{real_agent}.Set(cwd, TrustDecision::kTrusted));
    const auto trust =
        ResolveProjectTrust({.cwd = cwd, .config_dir = link_agent});
    CHECK(trust.trusted);
    CHECK(trust.diagnostics.empty());
  }
}

TEST_CASE("Project Trust tolerates stale non-existent decision paths") {
  TempDir base;
  const auto repo = base.Path() + "/repo";
  const auto cwd = repo + "/leaf";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(repo + "/.git");
  CreateDirectories(cwd);
  CreateDirectories(agent + "/real-parent");
  REQUIRE(::symlink((agent + "/real-parent").c_str(),
                    (agent + "/link-parent").c_str()) == 0);
  WriteFileWithParents(agent + "/trust.json",
                       "{\"" + base.Path() + "/moved-away\":true,\"" + agent +
                           "/link-parent/gone\":true,\"" + cwd + "\":true}");
  const auto trust = ResolveProjectTrust({.cwd = cwd, .config_dir = agent});
  CHECK(trust.trusted);
  CHECK(trust.diagnostics.empty());
}

TEST_CASE("Project Trust approval keeps saved ancestors within limits") {
  TempDir base;
  const auto repo = base.Path() + "/repo";
  const auto leaf = repo + "/leaf";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(repo + "/.git");
  CreateDirectories(leaf);
  const ProjectTrustStore store{agent};

  SUBCASE("approval does not narrow an existing parent grant") {
    REQUIRE(store.Set(repo, TrustDecision::kTrusted));
    const auto plain = ResolveProjectTrust({.cwd = leaf, .config_dir = agent});
    const auto approved = ResolveProjectTrust(
        {.cwd = leaf, .config_dir = agent, .trust_override = true});
    std::vector<std::string> plain_paths, approved_paths;
    for (const auto& d : plain.project_dirs) plain_paths.push_back(d.path);
    for (const auto& d : approved.project_dirs)
      approved_paths.push_back(d.path);
    CHECK(plain_paths == std::vector<std::string>{leaf, repo});
    CHECK(approved_paths == plain_paths);
  }
  SUBCASE("approval never skips an intervening refusal") {
    const auto mid = repo + "/mid";
    const auto deep = mid + "/deep";
    CreateDirectories(deep);
    REQUIRE(store.SetMany({{repo, TrustDecision::kTrusted},
                           {mid, TrustDecision::kUntrusted},
                           {deep, TrustDecision::kTrusted}}));
    const auto approved = ResolveProjectTrust(
        {.cwd = deep, .config_dir = agent, .trust_override = true});
    REQUIRE(approved.trusted);
    REQUIRE(approved.project_dirs.size() == 1);
    CHECK(approved.project_dirs.front().path == deep);
  }
}

TEST_CASE("Project Trust recognizes a symlinked git directory marker") {
  TempDir base;
  const auto git_admin = base.Path() + "/git-admin";
  const auto repo = base.Path() + "/repo";
  const auto cwd = repo + "/leaf";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(git_admin);
  CreateDirectories(cwd);
  REQUIRE(::symlink(git_admin.c_str(), (repo + "/.git").c_str()) == 0);
  const ProjectTrustStore store{agent};
  REQUIRE(store.Set(base.Path(), TrustDecision::kTrusted));
  REQUIRE(store.Set(repo, TrustDecision::kTrusted));
  const auto trust = ResolveProjectTrust({.cwd = cwd, .config_dir = agent});
  REQUIRE(trust.trusted);
  std::vector<std::string> paths;
  for (const auto& d : trust.project_dirs) paths.push_back(d.path);
  CHECK(paths == std::vector<std::string>{cwd, repo});
}

TEST_CASE("Skill discovery follows aliases within each source's authority") {
  TempDir base;
  const auto cwd = base.Path() + "/repo";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(cwd + "/.git");
  WriteFileWithParents(
      base.Path() + "/external-user/demo/SKILL.md",
      "---\nname: user-demo\ndescription: External user\n---\nUser body");
  CreateDirectories(agent + "/skills");
  REQUIRE(::symlink((base.Path() + "/external-user/demo").c_str(),
                    (agent + "/skills/linked-user").c_str()) == 0);
  WriteFileWithParents(
      cwd + "/real-skills/inner/SKILL.md",
      "---\nname: project-demo\ndescription: Inside\n---\nInside body");
  CreateDirectories(cwd + "/.agents/skills");
  REQUIRE(::symlink((cwd + "/real-skills/inner").c_str(),
                    (cwd + "/.agents/skills/inner-link").c_str()) == 0);
  WriteFileWithParents(
      base.Path() + "/outside-skill/SKILL.md",
      "---\nname: outside-demo\ndescription: Outside\n---\nOutside body");
  REQUIRE(::symlink((base.Path() + "/outside-skill").c_str(),
                    (cwd + "/.agents/skills/outside-link").c_str()) == 0);

  auto has_skill = [](const std::vector<Skill>& skills, std::string_view name) {
    return std::ranges::any_of(skills,
                               [&](const Skill& s) { return s.name == name; });
  };

  SUBCASE("user Skill symlink loads without project trust") {
    ResourceLoader loader({.cwd = cwd, .config_dir = agent});
    const auto snapshot = loader.Reload();
    REQUIRE(snapshot.has_value());
    CHECK(has_skill(snapshot->skills, "user-demo"));
    CHECK_FALSE(has_skill(snapshot->skills, "project-demo"));
    CHECK_FALSE(has_skill(snapshot->skills, "outside-demo"));
  }
  SUBCASE("project Skill symlinks stay inside authorized root") {
    ResourceLoader loader(
        {.cwd = cwd, .config_dir = agent, .project_trust_override = true});
    const auto snapshot = loader.Reload();
    REQUIRE(snapshot.has_value());
    CHECK(has_skill(snapshot->skills, "user-demo"));
    CHECK(has_skill(snapshot->skills, "project-demo"));
    CHECK_FALSE(has_skill(snapshot->skills, "outside-demo"));
  }
}

TEST_CASE("Project context rejects aliases into refused sibling paths") {
  TempDir base;
  const auto repo = base.Path() + "/repo";
  const auto app = repo + "/app";
  const auto vendor = repo + "/vendor";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(repo + "/.git");
  CreateDirectories(app);
  CreateDirectories(vendor);
  WriteFile(vendor + "/AGENTS.md", "VENDOR_REFUSED_CONTEXT");
  REQUIRE(::symlink((vendor + "/AGENTS.md").c_str(),
                    (app + "/AGENTS.md").c_str()) == 0);
  const ProjectTrustStore store{agent};
  REQUIRE(store.SetMany(
      {{repo, TrustDecision::kTrusted}, {vendor, TrustDecision::kUntrusted}}));
  ResourceLoader loader({.cwd = app, .config_dir = agent});
  const auto snapshot = loader.Reload();
  REQUIRE(snapshot.has_value());
  CHECK(snapshot->trust.trusted);
  CHECK(snapshot->context_files.empty());
  CHECK_FALSE(snapshot->diagnostics.empty());
}

TEST_CASE("Project Trust binds Skill discovery to the authorized directory") {
  TempDir base;
  const auto cwd = base.Path() + "/repo";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(cwd);
  const auto trust = ResolveProjectTrust(
      {.cwd = cwd, .config_dir = agent, .trust_override = true});
  REQUIRE(trust.trusted);
  REQUIRE(::rename(cwd.c_str(), (base.Path() + "/original").c_str()) == 0);
  WriteFileWithParents(cwd + "/.pike/skills/replaced/SKILL.md",
                       "---\ndescription: Replaced\n---\nBody");
  const auto result = LoadSkills(
      {.cwd = cwd, .config_dir = agent, .project_dirs = trust.project_dirs});
  CHECK(result.skills.empty());
  CHECK_FALSE(result.diagnostics.empty());
}

TEST_CASE("Project Trust refuses a noncanonical decision key") {
  TempDir base;
  const auto repo = base.Path() + "/repo";
  const auto cwd = repo + "/leaf";
  const auto alias = repo + "/alias";
  const auto agent = base.Path() + "/agent";
  CreateDirectories(repo + "/.git");
  CreateDirectories(cwd);
  REQUIRE(::symlink(cwd.c_str(), alias.c_str()) == 0);
  WriteFileWithParents(agent + "/trust.json",
                       "{\"" + repo + "\":true,\"" + alias + "\":false}");
  const auto trust = ResolveProjectTrust({.cwd = cwd, .config_dir = agent});
  CHECK_FALSE(trust.trusted);
  CHECK_FALSE(trust.diagnostics.empty());
}

TEST_CASE("Project Trust keeps configured Skill paths inside the grant") {
  TempDir base;
  const auto cwd = base.Path() + "/repo/leaf";
  const auto agent = base.Path() + "/agent";
  WriteFileWithParents(cwd + "/.pike/config.json",
                       R"({"skill_dirs":["../../private"]})");
  WriteFileWithParents(base.Path() + "/repo/private/demo/SKILL.md",
                       "---\ndescription: Outside\n---\nBody");
  WriteFileWithParents(agent + "/skills/user/SKILL.md",
                       "---\ndescription: User\n---\nBody");
  ResourceLoader loader(
      {.cwd = cwd, .config_dir = agent, .project_trust_override = true});
  const auto snapshot = loader.Reload();
  REQUIRE(snapshot.has_value());
  REQUIRE(snapshot->skills.size() == 1);
  CHECK(snapshot->skills.front().name == "user");
  CHECK_FALSE(snapshot->diagnostics.empty());
}

TEST_CASE("Project Trust refuses aliases outside the authorized directory") {
  TempDir base;
  const std::string agent = base.Path() + "/agent";
  const std::string repo = base.Path() + "/repo";
  const std::string cwd = repo + "/leaf";
  CreateDirectories(repo + "/.git");
  CreateDirectories(cwd + "/.agents/skills");
  const auto outside = repo + "/AGENTS.md";
  WriteFile(outside, "outside");
  WriteFile(cwd + "/CLAUDE.md", "fallback");
  SUBCASE("symlink") {
    REQUIRE(::symlink(outside.c_str(), (cwd + "/AGENTS.md").c_str()) == 0);
  }
  SUBCASE("hard link") {
    REQUIRE(::link(outside.c_str(), (cwd + "/AGENTS.md").c_str()) == 0);
  }
  WriteFileWithParents(repo + "/private/SKILL.md",
                       "---\ndescription: outside\n---\nbody");
  REQUIRE(::symlink((repo + "/private").c_str(),
                    (cwd + "/.agents/skills/private").c_str()) == 0);
  ResourceLoader loader(
      {.cwd = cwd, .config_dir = agent, .project_trust_override = true});
  const auto snapshot = loader.Reload();
  REQUIRE(snapshot.has_value());
  CHECK(snapshot->context_files.empty());
  CHECK(snapshot->skills.empty());
  CHECK_FALSE(snapshot->diagnostics.empty());
}

}  // namespace
