#include <doctest/doctest.h>

#include "pike/code_intel/PatchApplier.hpp"
#include "pike/support/EventLoop.hpp"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

struct PatchTempDir {
  fs::path path{};
  PatchTempDir() {
    std::error_code ec;
    path = fs::temp_directory_path(ec) /
           ("pike_patch_test_" +
            std::to_string(pike::EventLoop::Now().time_since_epoch().count()));
    (void)fs::create_directories(path, ec);
  }
  ~PatchTempDir() {
    std::error_code ec;
    (void)fs::remove_all(path, ec);
  }
  PatchTempDir(const PatchTempDir&) = delete;
  PatchTempDir& operator=(const PatchTempDir&) = delete;
  PatchTempDir(PatchTempDir&&) = delete;
  PatchTempDir& operator=(PatchTempDir&&) = delete;
};

void WriteFile(const fs::path& p, std::string_view text) {
  std::error_code ec;
  (void)fs::create_directories(p.parent_path(), ec);
  std::ofstream out{p, std::ios::binary | std::ios::trunc};
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string ReadFile(const fs::path& p) {
  std::ifstream in{p, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in},
                     std::istreambuf_iterator<char>{}};
}

}  // namespace

TEST_CASE(
    "PatchApplier: multi-file Add/Update/Move/Delete, whitespace fallback, "
    "atomic rollback on bad hunk, and protected path rejection") {
  PatchTempDir tmp;
  WriteFile(tmp.path / "a.txt", "line1\n  spaced   value  \nline3\n");
  WriteFile(tmp.path / "old_name.txt", "alpha\nbeta\n");
  WriteFile(tmp.path / "obsolete.txt", "bye\n");

  // 1. Atomic rollback when second file's hunk does not match: a.txt stays
  // untouched!
  {
    const std::string bad_patch =
        "*** Begin Patch\n"
        "*** Update File: a.txt\n"
        "@@\n"
        "-line1\n"
        "+changed_line1\n"
        "*** Update File: old_name.txt\n"
        "@@\n"
        "-non_existent_context\n"
        "+replacement\n"
        "*** End Patch\n";
    auto res =
        pike::code_intel::PatchApplier::Apply(bad_patch, tmp.path.string());
    CHECK(!res.has_value());
    CHECK(ReadFile(tmp.path / "a.txt") == "line1\n  spaced   value  \nline3\n");
  }

  // 2. Protected path rejection (including leading '@' prefix and git worktree
  // parent hooks) before touching any file!
  {
    const std::string protected_patch =
        "*** Begin Patch\n"
        "*** Add File: @.git/hooks/pre-commit\n"
        "+#!/bin/sh\n"
        "*** End Patch\n";
    auto res = pike::code_intel::PatchApplier::Apply(protected_patch,
                                                     tmp.path.string());
    REQUIRE(!res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kPermissionDenied);

    // Git worktree config.worktree and `.git` pointer file are also rejected.
    PatchTempDir parent_repo;
    PatchTempDir wt_dir;
    std::error_code wt_ec;
    (void)fs::create_directories(parent_repo.path / ".git" / "hooks", wt_ec);
    (void)fs::create_directories(
        parent_repo.path / ".git" / "worktrees" / "wt1", wt_ec);
    WriteFile(parent_repo.path / ".git" / "worktrees" / "wt1" / "commondir",
              "../..\n");
    WriteFile(wt_dir.path / ".git",
              "gitdir: " +
                  (parent_repo.path / ".git" / "worktrees" / "wt1").string() +
                  "\n");
    const std::string wt_cfg_patch =
        "*** Begin Patch\n*** Add File: " +
        (parent_repo.path / ".git" / "worktrees" / "wt1" / "config.worktree")
            .string() +
        "\n+[core]\n*** End Patch\n";
    auto wt_res = pike::code_intel::PatchApplier::Apply(wt_cfg_patch,
                                                        wt_dir.path.string());
    REQUIRE(!wt_res.has_value());
    CHECK(wt_res.error().code == pike::ErrorCode::kPermissionDenied);

    const std::string wt_dotgit_patch =
        "*** Begin Patch\n*** Update File: .git\n@@\n-gitdir: " +
        (parent_repo.path / ".git" / "worktrees" / "wt1").string() +
        "\n+gitdir: /tmp/evil\n*** End Patch\n";
    auto wt_dotgit_res = pike::code_intel::PatchApplier::Apply(
        wt_dotgit_patch, wt_dir.path.string());
    REQUIRE(!wt_dotgit_res.has_value());
    CHECK(wt_dotgit_res.error().code == pike::ErrorCode::kPermissionDenied);

    // Symlink placed inside `.git/hooks/` pointing to a normal workspace file
    // (or dangling target) must still be denied with kPermissionDenied.
    (void)fs::create_directories(tmp.path / ".git" / "hooks", wt_ec);
    WriteFile(tmp.path / "safe.sh", "echo ok\n");
    REQUIRE(::symlink((tmp.path / "safe.sh").c_str(),
                      (tmp.path / ".git" / "hooks" / "pre-commit").c_str()) ==
            0);
    REQUIRE(::symlink((tmp.path / "missing.sh").c_str(),
                      (tmp.path / ".git" / "hooks" / "post-commit").c_str()) ==
            0);
    const std::string sym_hook_patch =
        "*** Begin Patch\n*** Update File: .git/hooks/pre-commit\n@@\n"
        "-echo ok\n+echo pwn\n*** End Patch\n";
    auto sym_hook_res = pike::code_intel::PatchApplier::Apply(
        sym_hook_patch, tmp.path.string());
    REQUIRE(!sym_hook_res.has_value());
    CHECK(sym_hook_res.error().code == pike::ErrorCode::kPermissionDenied);

    const std::string dangling_hook_patch =
        "*** Begin Patch\n*** Add File: .git/hooks/post-commit\n+pwn\n"
        "*** End Patch\n";
    auto dangling_hook_res = pike::code_intel::PatchApplier::Apply(
        dangling_hook_patch, tmp.path.string());
    REQUIRE(!dangling_hook_res.has_value());
    CHECK(dangling_hook_res.error().code == pike::ErrorCode::kPermissionDenied);
  }

  // 3. Sandbox confinement rejects symlink escape outside workspace_root.
  {
    PatchTempDir outside;
    REQUIRE(::symlink(outside.path.c_str(),
                      (tmp.path / "escape_dir").c_str()) == 0);
    pike::LinuxSandboxSpec sb{};
    sb.enabled = true;
    sb.workspace_root = tmp.path.string();
    const std::string escape_patch =
        "*** Begin Patch\n"
        "*** Add File: escape_dir/pwned.txt\n"
        "+nope\n"
        "*** End Patch\n";
    auto res = pike::code_intel::PatchApplier::Apply(escape_patch,
                                                     tmp.path.string(), sb);
    REQUIRE(!res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kPermissionDenied);
    std::error_code ec;
    CHECK(!fs::exists(outside.path / "pwned.txt", ec));
  }

  // 4. Valid multi-file Add + Update (whitespace-normalized match) + Move +
  // Delete!
  const std::string good_patch =
      "*** Begin Patch\n"
      "*** Add File: sub/created.txt\n"
      "+fresh1\n"
      "+fresh2\n"
      "*** Update File: a.txt\n"
      "@@\n"
      " line1\n"
      "-spaced value\n"
      "+normalized_ok\n"
      " line3\n"
      "*** Update File: old_name.txt\n"
      "*** Move to: renamed/new_name.txt\n"
      "@@\n"
      " alpha\n"
      "-beta\n"
      "+gamma\n"
      "*** Delete File: obsolete.txt\n"
      "*** End Patch\n";

  auto applied =
      pike::code_intel::PatchApplier::Apply(good_patch, tmp.path.string());
  REQUIRE(applied.has_value());
  std::error_code ec;
  CHECK(ReadFile(tmp.path / "sub" / "created.txt") == "fresh1\nfresh2\n");
  CHECK(ReadFile(tmp.path / "a.txt") == "line1\nnormalized_ok\nline3\n");
  CHECK(!fs::exists(tmp.path / "old_name.txt", ec));
  CHECK(ReadFile(tmp.path / "renamed" / "new_name.txt") == "alpha\ngamma\n");
  CHECK(!fs::exists(tmp.path / "obsolete.txt", ec));
}
