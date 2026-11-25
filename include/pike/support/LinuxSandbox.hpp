#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

struct LinuxSandboxCapabilities {
  bool landlock_supported{false};
  int landlock_abi{0};
  bool landlock_net_supported{false};
  bool user_netns_supported{false};
};

[[nodiscard]] LinuxSandboxCapabilities ProbeLinuxSandboxCapabilities() noexcept;

struct LinuxSandboxSpec {
  bool enabled{false};
  bool allow_network{true};
  std::string workspace_root{};
  std::vector<std::string> readable_paths{};
  std::vector<std::string> writable_paths{};
  std::vector<std::string> protected_paths{};
  std::uint64_t max_memory_mb{0};
  // 0 leaves RLIMIT_NPROC unlimited; values >= 4096 enforce RLIMIT_NPROC.
  std::uint32_t max_pids{0};
};

// Async-signal-safe / post-fork pre-exec sandbox enforcement.
// Returns 0 on success or a positive errno on hard failure. Fails closed with
// EOPNOTSUPP (see LinuxSandboxFailClosedErrno) when `!allow_network` cannot be
// enforced by either an unprivileged `CLONE_NEWUSER | CLONE_NEWNET` namespace
// or Landlock ABI v4 TCP rules, or when `readable_paths` confinement is
// requested but Landlock is unavailable.
[[nodiscard]] int ApplyLinuxSandboxPreExec(
    const LinuxSandboxSpec& spec) noexcept;

// Pure, async-signal-safe fail-closed decision behind ApplyLinuxSandboxPreExec:
// returns EOPNOTSUPP when `!allow_network && !netns_isolated && landlock_abi <
// 4`, or when `has_readable_paths && landlock_abi <= 0`; otherwise 0.
[[nodiscard]] int LinuxSandboxFailClosedErrno(bool allow_network,
                                              bool netns_isolated,
                                              int landlock_abi,
                                              bool has_readable_paths) noexcept;

// Normalizes Unicode whitespace (\u00A0, \u2000..\u200A, \u202F, \u205F,
// \u3000), strips a leading '@', expands '~'/'~/', resolves relative to
// `workspace_root`, and canonicalizes existing path prefixes (including
// symlinks) so symlinks inside the workspace pointing outside cannot bypass
// confinement checks.
[[nodiscard]] Result<std::string> ResolveSandboxPath(
    std::string_view raw_path, std::string_view workspace_root = {});

// Rejects mutations to protected workspace and user credential paths:
// <workspace>/.git/hooks, <workspace>/.git/config (including Git worktree
// gitdir/commondir roots), <workspace>/.pike, ~/.ssh, ~/.gnupg, and any
// explicit entries in spec.protected_paths.
[[nodiscard]] Status CheckProtectedPathWrite(const LinuxSandboxSpec& spec,
                                             std::string_view candidate_path);

// Enforces sandbox path access rules:
// - `CheckProtectedPathWrite` when `write_access` is true;
// - `writable_paths` / `workspace_root` confinement when `write_access &&
//   spec.enabled`;
// - `readable_paths` / `workspace_root` confinement when `!write_access &&
//   spec.enabled && !spec.readable_paths.empty()`.
[[nodiscard]] Status CheckSandboxPathAccess(const LinuxSandboxSpec& spec,
                                            std::string_view raw_path,
                                            bool write_access);

}  // namespace pike
