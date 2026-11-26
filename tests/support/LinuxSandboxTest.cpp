#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/LinuxSandbox.hpp"
#include "pike/support/ProcDriver.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

struct HomeEnvGuard {
  std::string saved{};
  bool had{false};

  explicit HomeEnvGuard(const fs::path& temp_home) {
    if (const char* v = std::getenv("HOME"); v != nullptr) {
      saved = v;
      had = true;
    }
    ::setenv("HOME", temp_home.c_str(), 1);
  }
  ~HomeEnvGuard() {
    if (had) {
      ::setenv("HOME", saved.c_str(), 1);
    } else {
      ::unsetenv("HOME");
    }
  }
  HomeEnvGuard(const HomeEnvGuard&) = delete;
  HomeEnvGuard& operator=(const HomeEnvGuard&) = delete;
};

struct SandboxTempDir {
  fs::path path{};

  SandboxTempDir() {
    std::error_code ec;
    path = fs::temp_directory_path(ec) /
           ("pike_sandbox_test_" +
            std::to_string(pike::EventLoop::Now().time_since_epoch().count()));
    (void)fs::create_directories(path, ec);
  }
  ~SandboxTempDir() {
    std::error_code ec;
    (void)fs::remove_all(path, ec);
  }
  SandboxTempDir(const SandboxTempDir&) = delete;
  SandboxTempDir& operator=(const SandboxTempDir&) = delete;
  SandboxTempDir(SandboxTempDir&&) = delete;
  SandboxTempDir& operator=(SandboxTempDir&&) = delete;
};

}  // namespace

TEST_CASE("LinuxSandbox: capability probing and protected path checks") {
  const pike::LinuxSandboxCapabilities caps =
      pike::ProbeLinuxSandboxCapabilities();
  if (caps.landlock_supported) {
    CHECK(caps.landlock_abi >= 1);
    CHECK(caps.landlock_net_supported == (caps.landlock_abi >= 4));
  } else {
    CHECK(caps.landlock_abi == 0);
    CHECK(!caps.landlock_net_supported);
  }

  pike::LinuxSandboxSpec default_spec{};
  CHECK(default_spec.max_pids == 0);

  SandboxTempDir tmp;
  const fs::path fake_home = tmp.path / "home";
  const fs::path ws = tmp.path / "workspace";
  std::error_code ec;
  (void)fs::create_directories(fake_home / ".ssh", ec);
  (void)fs::create_directories(ws / ".git" / "hooks", ec);
  (void)fs::create_directories(ws / ".pike", ec);
  (void)fs::create_directories(ws / "src", ec);
  HomeEnvGuard home_guard{fake_home};

  pike::LinuxSandboxSpec spec{};
  spec.workspace_root = ws.string();

  CHECK(pike::CheckProtectedPathWrite(spec, "src/main.cpp").has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, ".git/hooks/pre-commit")
             .has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, ".git/config").has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, ".pike/config.json").has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, "~/.ssh/authorized_keys")
             .has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, "@~/.ssh/authorized_keys")
             .has_value());
  CHECK(!pike::CheckProtectedPathWrite(
             spec, "\u00A0@\u202F~/.ssh/authorized_keys\u3000")
             .has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, "~/.gnupg/gpg.conf").has_value());
}

TEST_CASE(
    "LinuxSandbox: ResolveSandboxPath, CheckSandboxPathAccess, symlink "
    "escapes, "
    "readable_paths confinement, and git worktree commondir protection") {
  SandboxTempDir tmp;
  const fs::path fake_home = tmp.path / "home";
  const fs::path parent_repo = tmp.path / "parent_repo";
  const fs::path worktree = tmp.path / "wt";
  const fs::path extra_read = tmp.path / "extra_read";
  const fs::path extra_write = tmp.path / "extra_write";
  const fs::path outside = tmp.path / "outside";

  std::error_code ec;
  (void)fs::create_directories(fake_home / ".ssh", ec);
  (void)fs::create_directories(parent_repo / ".git" / "hooks", ec);
  (void)fs::create_directories(parent_repo / ".git" / "worktrees" / "wt1", ec);
  (void)fs::create_directories(worktree / "src", ec);
  (void)fs::create_directories(extra_read, ec);
  (void)fs::create_directories(extra_write, ec);
  (void)fs::create_directories(outside, ec);
  HomeEnvGuard home_guard{fake_home};

  // Set up Git worktree .git file + commondir pointing to parent_repo/.git.
  {
    std::ofstream commondir_out{
        parent_repo / ".git" / "worktrees" / "wt1" / "commondir",
        std::ios::binary | std::ios::trunc};
    commondir_out << "../..\n";

    std::ofstream dot_git_out{worktree / ".git",
                              std::ios::binary | std::ios::trunc};
    dot_git_out << "gitdir: ../parent_repo/.git/worktrees/wt1\n";
  }

  // Create symlinks inside worktree pointing outside (both existing dir and
  // dangling file symlinks).
  fs::create_directory_symlink(outside, worktree / "escape_dir", ec);
  REQUIRE(!ec);
  fs::create_symlink(outside / "dangling_escape.txt",
                     worktree / "dangling_link.txt", ec);
  REQUIRE(!ec);
  fs::create_symlink(fake_home / ".ssh" / "authorized_keys",
                     worktree / "ssh_key_link", ec);
  REQUIRE(!ec);
  fs::create_symlink(parent_repo / ".git" / "hooks" / "post-checkout",
                     worktree / "wt_hook_link", ec);
  REQUIRE(!ec);

  // 1. ResolveSandboxPath normalizes Unicode whitespace, strips '@', expands
  // '~', and resolves symlinks (including dangling leaf symlinks).
  const auto resolved_ssh = pike::ResolveSandboxPath(
      "\u2003@\u00A0~/.ssh/authorized_keys\u205F", worktree.string());
  REQUIRE(resolved_ssh.has_value());
  const auto expected_ssh = pike::ResolveSandboxPath(
      (fake_home / ".ssh" / "authorized_keys").string());
  REQUIRE(expected_ssh.has_value());
  CHECK(*resolved_ssh == *expected_ssh);

  const auto resolved_dangling =
      pike::ResolveSandboxPathDetailed("dangling_link.txt", worktree.string());
  REQUIRE(resolved_dangling.has_value());
  CHECK(resolved_dangling->traversed_dangling_symlink);
  const auto expected_outside = pike::ResolveSandboxPath(
      (outside / "dangling_escape.txt").string(), worktree.string());
  REQUIRE(expected_outside.has_value());
  CHECK(resolved_dangling->path == *expected_outside);

  const auto resolved_normal =
      pike::ResolveSandboxPathDetailed("src/ok.cpp", worktree.string());
  REQUIRE(resolved_normal.has_value());
  CHECK_FALSE(resolved_normal->traversed_dangling_symlink);

  // Symlinked directory followed by `..` resolves relative to the symlink
  // target (POSIX semantics), not lexically back into the workspace.
  const auto symlink_parent_escape = pike::ResolveSandboxPath(
      "escape_dir/../outside/secret.txt", worktree.string());
  REQUIRE(symlink_parent_escape.has_value());
  CHECK(
      pike::IsSandboxPathWithinRoot(*symlink_parent_escape, outside.string()));
  CHECK_FALSE(
      pike::IsSandboxPathWithinRoot(*symlink_parent_escape, worktree.string()));

  // 2. Git worktree commondir hooks, config, config.worktree, and the `.git`
  // pointer file are protected against writes!
  pike::LinuxSandboxSpec spec{};
  spec.enabled = true;
  spec.workspace_root = worktree.string();
  spec.readable_paths = {extra_read.string()};
  spec.writable_paths = {extra_write.string()};

  CHECK(pike::CheckSandboxPathAccess(spec, "src/ok.cpp", true).has_value());
  CHECK(pike::CheckSandboxPathAccess(spec, "@src/ok.cpp", true).has_value());
  CHECK(pike::CheckSandboxPathAccess(
            spec, (extra_write / "artifact.txt").string(), true)
            .has_value());

  const auto dot_git_file_write =
      pike::CheckSandboxPathAccess(spec, ".git", true);
  REQUIRE(!dot_git_file_write.has_value());
  CHECK(dot_git_file_write.error().code == pike::ErrorCode::kPermissionDenied);

  const auto parent_hook_write = pike::CheckSandboxPathAccess(
      spec, (parent_repo / ".git" / "hooks" / "pre-commit").string(), true);
  REQUIRE(!parent_hook_write.has_value());
  CHECK(parent_hook_write.error().code == pike::ErrorCode::kPermissionDenied);

  const auto parent_cfg_write = pike::CheckSandboxPathAccess(
      spec, (parent_repo / ".git" / "config").string(), true);
  REQUIRE(!parent_cfg_write.has_value());
  CHECK(parent_cfg_write.error().code == pike::ErrorCode::kPermissionDenied);

  const auto wt_cfg_write = pike::CheckSandboxPathAccess(
      spec,
      (parent_repo / ".git" / "worktrees" / "wt1" / "config.worktree").string(),
      true);
  REQUIRE(!wt_cfg_write.has_value());
  CHECK(wt_cfg_write.error().code == pike::ErrorCode::kPermissionDenied);

  // Symlink inside worktree targeting parent_repo/.git/hooks or ~/.ssh is
  // blocked!
  CHECK(!pike::CheckSandboxPathAccess(spec, "wt_hook_link", true).has_value());
  CHECK(!pike::CheckSandboxPathAccess(spec, "ssh_key_link", true).has_value());
  CHECK(!pike::CheckSandboxPathAccess(spec, "@~/.ssh/authorized_keys", true)
             .has_value());

  // 3. Symlink escapes outside writable_paths/workspace_root are blocked!
  const auto dir_sym_write =
      pike::CheckSandboxPathAccess(spec, "escape_dir/pwned.txt", true);
  REQUIRE(!dir_sym_write.has_value());
  CHECK(dir_sym_write.error().code == pike::ErrorCode::kPermissionDenied);

  const auto dangling_sym_write =
      pike::CheckSandboxPathAccess(spec, "dangling_link.txt", true);
  REQUIRE(!dangling_sym_write.has_value());
  CHECK(dangling_sym_write.error().code == pike::ErrorCode::kPermissionDenied);

  // 4. Read confinement blocks reads outside workspace_root + readable_paths +
  // writable_paths (including via symlinks) whenever enabled, even when
  // readable_paths is empty.
  CHECK(pike::CheckSandboxPathAccess(spec, "src/ok.cpp", false).has_value());
  CHECK(pike::CheckSandboxPathAccess(spec, (extra_read / "doc.md").string(),
                                     false)
            .has_value());
  const auto outside_read = pike::CheckSandboxPathAccess(
      spec, (outside / "secret.txt").string(), false);
  REQUIRE(!outside_read.has_value());
  CHECK(outside_read.error().code == pike::ErrorCode::kPermissionDenied);

  const auto sym_outside_read =
      pike::CheckSandboxPathAccess(spec, "escape_dir/secret.txt", false);
  REQUIRE(!sym_outside_read.has_value());
  CHECK(sym_outside_read.error().code == pike::ErrorCode::kPermissionDenied);

  pike::LinuxSandboxSpec default_confined{};
  default_confined.enabled = true;
  default_confined.workspace_root = worktree.string();
  CHECK(pike::CheckSandboxPathAccess(default_confined, "src/ok.cpp", false)
            .has_value());
  const auto empty_readable_outside = pike::CheckSandboxPathAccess(
      default_confined, (outside / "secret.txt").string(), false);
  REQUIRE(!empty_readable_outside.has_value());
  CHECK(empty_readable_outside.error().code ==
        pike::ErrorCode::kPermissionDenied);

  // 5. BuildEffectiveLinuxSandboxSpec fills fallback workspace_root only when
  // both workspace_root and readable_paths are empty, preserves network
  // override & extra writable dir, and populates worktree protected roots.
  pike::LinuxSandboxSpec base_empty{};
  base_empty.enabled = true;
  base_empty.allow_network = false;
  const pike::LinuxSandboxSpec eff = pike::BuildEffectiveLinuxSandboxSpec(
      base_empty, pike::EffectiveSandboxOptions{
                      .fallback_workspace_root = worktree.string(),
                      .extra_writable_dir = extra_write.string(),
                      .allow_network_override = true,
                  });
  CHECK(eff.workspace_root == worktree.string());
  CHECK(eff.allow_network == true);
  CHECK(pike::CheckSandboxPathAccess(
            eff, (extra_write / "spilled.log").string(), true)
            .has_value());
  CHECK(!pike::CheckSandboxPathAccess(
             eff,
             (parent_repo / ".git" / "worktrees" / "wt1" / "config.worktree")
                 .string(),
             true)
             .has_value());

  pike::LinuxSandboxSpec explore_base{};
  explore_base.enabled = true;
  explore_base.readable_paths = {worktree.string()};
  explore_base.writable_paths = {"/dev/null"};
  const pike::LinuxSandboxSpec explore_eff =
      pike::BuildEffectiveLinuxSandboxSpec(
          explore_base, pike::EffectiveSandboxOptions{
                            .fallback_workspace_root = worktree.string(),
                        });
  CHECK(explore_eff.workspace_root.empty());
  CHECK(pike::CheckSandboxPathAccess(explore_eff, "src/ok.cpp", false)
            .has_value());
  CHECK(!pike::CheckSandboxPathAccess(explore_eff, "src/ok.cpp", true)
             .has_value());
  CHECK(!pike::CheckProtectedPathWrite(
             explore_eff,
             (parent_repo / ".git" / "worktrees" / "wt1" / "config.worktree")
                 .string())
             .has_value());

  // 6. AuthorizeSandboxWritePath preserves lexical protected prefixes even
  // when a symlink inside `.git/hooks/` points to an ordinary workspace file
  // (existing or dangling), returning kPermissionDenied before dangling checks.
  {
    const fs::path repo_ws = tmp.path / "symlink_hook_ws";
    (void)fs::create_directories(repo_ws / ".git" / "hooks", ec);
    {
      std::ofstream out{repo_ws / "safe.sh",
                        std::ios::binary | std::ios::trunc};
      out << "#!/bin/sh\n";
    }
    fs::create_symlink(repo_ws / "safe.sh",
                       repo_ws / ".git" / "hooks" / "pre-commit", ec);
    REQUIRE(!ec);
    fs::create_symlink(repo_ws / "missing_hook.sh",
                       repo_ws / ".git" / "hooks" / "post-commit", ec);
    REQUIRE(!ec);

    pike::LinuxSandboxSpec repo_sb{};
    repo_sb.workspace_root = repo_ws.string();
    const auto live_hook = pike::AuthorizeSandboxWritePath(
        repo_sb, ".git/hooks/pre-commit", repo_ws.string());
    REQUIRE(!live_hook.has_value());
    CHECK(live_hook.error().code == pike::ErrorCode::kPermissionDenied);

    const auto dangling_hook = pike::AuthorizeSandboxWritePath(
        repo_sb, ".git/hooks/post-commit", repo_ws.string());
    REQUIRE(!dangling_hook.has_value());
    CHECK(dangling_hook.error().code == pike::ErrorCode::kPermissionDenied);

    // BuildEffectiveLinuxSandboxSpec also protects fallback_workspace_root's
    // standard `.git/hooks`, `.git/config`, and `.pike` when configured
    // workspace_root differs.
    pike::LinuxSandboxSpec other_sb{};
    other_sb.workspace_root = extra_write.string();
    const pike::LinuxSandboxSpec combined =
        pike::BuildEffectiveLinuxSandboxSpec(
            other_sb, pike::EffectiveSandboxOptions{
                          .fallback_workspace_root = repo_ws.string(),
                      });
    CHECK(!pike::CheckProtectedPathWrite(
               combined, (repo_ws / ".git" / "hooks" / "pre-commit").string())
               .has_value());
    CHECK(!pike::CheckProtectedPathWrite(
               combined, (repo_ws / ".pike" / "config.json").string())
               .has_value());
  }
}

TEST_CASE("LinuxSandbox: blocks outbound TCP when allow_network is false") {
  const auto caps = pike::ProbeLinuxSandboxCapabilities();
  if (!caps.landlock_net_supported && !caps.user_netns_supported) {
    MESSAGE(
        "Neither Landlock v4 TCP nor unprivileged netns supported; skipping");
    return;
  }

  // Bind a local TCP listener so an unrestricted process can connect to it.
  const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  REQUIRE(listen_fd >= 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) ==
          0);
  REQUIRE(::listen(listen_fd, 4) == 0);
  socklen_t addr_len = sizeof(addr);
  REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr),
                        &addr_len) == 0);
  const int port = ntohs(addr.sin_port);

  SandboxTempDir tmp;
  pike::EventLoop loop;
  pike::ProcDriver driver{loop};

  pike::LinuxSandboxSpec blocked_sb{};
  blocked_sb.enabled = true;
  blocked_sb.allow_network = false;
  blocked_sb.workspace_root = tmp.path.string();

  pike::ProcDriver::SpawnConfig blocked_cfg{};
  blocked_cfg.working_directory = tmp.path.string();
  blocked_cfg.sandbox = blocked_sb;

  const std::string py_connect =
      "import socket, sys; s = socket.socket(socket.AF_INET, "
      "socket.SOCK_STREAM); s.settimeout(2.0); s.connect(('127.0.0.1', " +
      std::to_string(port) + ")); s.close()";

  pike::ProcDriver::Outcome blocked_out{};
  auto blocked_op = driver.Spawn(
      {"python3", "-c", py_connect}, std::move(blocked_cfg), nullptr,
      [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
        blocked_out = out;
      });
  REQUIRE(blocked_op.has_value());
  REQUIRE(loop.RunUntil(*blocked_op,
                        loop.Now() + pike::EventLoop::Milliseconds{5000})
              .has_value());
  CHECK(blocked_out.exit_code != 0);

  ::close(listen_fd);
}

TEST_CASE(
    "LinuxSandbox: fail-closed decision covers unenforceable network and "
    "readable-path isolation") {
  // Network isolation is satisfied by either a user+network namespace or
  // Landlock ABI v4 TCP rules; neither available fails closed.
  CHECK(pike::LinuxSandboxFailClosedErrno(/*allow_network=*/false,
                                          /*netns_isolated=*/false,
                                          /*landlock_abi=*/3,
                                          /*has_readable_paths=*/false) ==
        EOPNOTSUPP);
  CHECK(pike::LinuxSandboxFailClosedErrno(false, false, 0, false) ==
        EOPNOTSUPP);
  CHECK(pike::LinuxSandboxFailClosedErrno(false, true, 0, false) == 0);
  CHECK(pike::LinuxSandboxFailClosedErrno(false, false, 4, false) == 0);
  CHECK(pike::LinuxSandboxFailClosedErrno(true, false, 0, false) == 0);

  // readable_paths confinement is only enforceable by Landlock.
  CHECK(pike::LinuxSandboxFailClosedErrno(true, false, 0, true) == EOPNOTSUPP);
  CHECK(pike::LinuxSandboxFailClosedErrno(false, true, 0, true) == EOPNOTSUPP);
  CHECK(pike::LinuxSandboxFailClosedErrno(true, false, 1, true) == 0);
  CHECK(pike::LinuxSandboxFailClosedErrno(false, true, 1, true) == 0);
}

TEST_CASE("LinuxSandbox: Landlock blocks writes outside writable directories") {
  const auto caps = pike::ProbeLinuxSandboxCapabilities();
  // The spec below disables networking, which fails closed unless a
  // user+network namespace or Landlock ABI v4 TCP rules can enforce it.
  if (!caps.landlock_supported ||
      (!caps.landlock_net_supported && !caps.user_netns_supported)) {
    MESSAGE(
        "Landlock or network isolation unsupported on running kernel; "
        "skipping enforcement subcheck");
    return;
  }

  SandboxTempDir tmp;
  const fs::path allowed = tmp.path / "allowed";
  const fs::path forbidden = tmp.path / "forbidden";
  std::error_code ec;
  (void)fs::create_directories(allowed, ec);
  (void)fs::create_directories(forbidden, ec);

  pike::EventLoop loop;
  pike::ProcDriver driver{loop};

  pike::LinuxSandboxSpec sb{};
  sb.enabled = true;
  sb.allow_network = false;
  sb.workspace_root = allowed.string();
  sb.writable_paths = {allowed.string()};
  sb.readable_paths = {forbidden.string()};
  sb.max_memory_mb = 512;

  pike::ProcDriver::SpawnConfig ok_cfg{};
  ok_cfg.working_directory = allowed.string();
  ok_cfg.sandbox = sb;

  pike::ProcDriver::Outcome ok_outcome{};
  auto ok_op = driver.Spawn(
      {"/bin/sh", "-c", "echo ok > inside.txt"}, std::move(ok_cfg), nullptr,
      [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
        ok_outcome = out;
      });
  REQUIRE(ok_op.has_value());
  REQUIRE(
      loop.RunUntil(*ok_op, loop.Now() + pike::EventLoop::Milliseconds{5000})
          .has_value());
  CHECK(ok_outcome.reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(ok_outcome.exit_code == 0);
  CHECK(fs::exists(allowed / "inside.txt", ec));

  pike::ProcDriver::SpawnConfig deny_cfg{};
  deny_cfg.working_directory = allowed.string();
  deny_cfg.sandbox = sb;
  const std::string outside_target = (forbidden / "escape.txt").string();

  pike::ProcDriver::Outcome deny_outcome{};
  auto deny_op =
      driver.Spawn({"/bin/sh", "-c", "echo nope > '" + outside_target + "'"},
                   std::move(deny_cfg), nullptr,
                   [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
                     deny_outcome = out;
                   });
  REQUIRE(deny_op.has_value());
  REQUIRE(
      loop.RunUntil(*deny_op, loop.Now() + pike::EventLoop::Milliseconds{5000})
          .has_value());
  CHECK(deny_outcome.reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(deny_outcome.exit_code != 0);
  CHECK(!fs::exists(forbidden / "escape.txt", ec));
}

TEST_CASE("ProcDriver PTY: interactive echo, resize, and clean EIO EOF") {
  pike::EventLoop loop;
  pike::ProcDriver driver{loop};

  pike::ProcDriver::SpawnConfig cfg{};
  cfg.allocate_pty = true;
  cfg.pty_cols = 100;
  cfg.pty_rows = 30;

  std::string captured;
  pike::ProcDriver::Outcome final_outcome{};
  bool exited = false;

  auto spawned = driver.Spawn(
      {"/bin/sh", "-c", "read line; stty size; printf 'REPLY:%s\\n' \"$line\""},
      std::move(cfg),
      [&](pike::ProcDriver::Stream, std::string_view chunk) {
        captured.append(chunk);
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
        final_outcome = out;
        exited = true;
      });
  REQUIRE(spawned.has_value());

  // Pump briefly so exec confirmation completes, then resize & send stdin.
  const pike::OpId settle_timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{30}, [&]() {
        CHECK(driver.ResizePty(*spawned, 132, 42).has_value());
        auto wrote = driver.WriteStdin(*spawned, "hello_pty\n");
        CHECK(wrote.has_value());
      });
  (void)settle_timer;

  REQUIRE(
      loop.RunUntil(*spawned, loop.Now() + pike::EventLoop::Milliseconds{5000})
          .has_value());
  CHECK(exited);
  CHECK(final_outcome.reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(final_outcome.exit_code == 0);
  CHECK(captured.find("42 132") != std::string::npos);
  CHECK(captured.find("REPLY:hello_pty") != std::string::npos);
}
