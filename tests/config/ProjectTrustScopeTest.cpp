#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ResourceLoader.hpp"

#include <unistd.h>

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
