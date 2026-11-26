#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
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

struct EffectiveSandboxOptions {
  std::string_view fallback_workspace_root{};
  std::string_view extra_writable_dir{};
  std::optional<bool> allow_network_override{};
};

// Builds an effective `LinuxSandboxSpec` from `configured`:
// - defaults `workspace_root` to `fallback_workspace_root` only when both
//   `configured.workspace_root` and `configured.readable_paths` are empty;
// - applies `allow_network_override` when set;
// - appends `extra_writable_dir` to `writable_paths` when non-empty;
// - augments `protected_paths` with Git worktree protected roots (worktree
//   `.git` pointer file, gitdir `hooks`/`config`/`config.worktree`, and
//   commondir `hooks`/`config`) for the workspace root.
[[nodiscard]] LinuxSandboxSpec BuildEffectiveLinuxSandboxSpec(
    const LinuxSandboxSpec& configured, EffectiveSandboxOptions options = {});

// Returns the base directory used to resolve relative paths against `spec`:
// `spec.workspace_root` when non-empty, else the first entry of
// `spec.readable_paths`, else empty (meaning process current working
// directory).
[[nodiscard]] std::string_view SandboxBaseDir(
    const LinuxSandboxSpec& spec) noexcept;

struct ResolvedSandboxPath {
  std::string path{};
  bool traversed_dangling_symlink{false};
};

// Normalizes Unicode whitespace (\u00A0, \u2000..\u200A, \u202F, \u205F,
// \u3000), strips a leading '@', trims ASCII whitespace, expands '~'/'~/',
// resolves relative to `workspace_root`, and canonicalizes existing path
// prefixes (including symlinks and dangling leaf symlinks) so symlinks inside
// the workspace pointing outside cannot bypass confinement checks.
[[nodiscard]] Result<ResolvedSandboxPath> ResolveSandboxPathDetailed(
    std::string_view raw_path, std::string_view workspace_root = {});

// Convenience wrapper over `ResolveSandboxPathDetailed` returning only the
// canonical resolved path string.
[[nodiscard]] Result<std::string> ResolveSandboxPath(
    std::string_view raw_path, std::string_view workspace_root = {});

// Returns true when `raw_path` resolves to `root_path` or a descendant of it
// (both resolved against `workspace_root` via `ResolveSandboxPath`).
[[nodiscard]] bool IsSandboxPathWithinRoot(
    std::string_view raw_path, std::string_view root_path,
    std::string_view workspace_root = {});

// Rejects mutations to protected workspace and user credential paths:
// <workspace>/.git/hooks, <workspace>/.git/config (including Git worktree
// `.git` pointer file and gitdir/commondir roots), <workspace>/.pike, ~/.ssh,
// ~/.gnupg, and any explicit entries in spec.protected_paths.
[[nodiscard]] Status CheckProtectedPathWrite(const LinuxSandboxSpec& spec,
                                             std::string_view candidate_path);

// Enforces sandbox path access rules:
// - `CheckProtectedPathWrite` when `write_access` is true;
// - `writable_paths` / `workspace_root` confinement when `write_access &&
//   spec.enabled`;
// - `workspace_root` / `readable_paths` / `writable_paths` confinement when
//   `!write_access && spec.enabled`.
[[nodiscard]] Status CheckSandboxPathAccess(const LinuxSandboxSpec& spec,
                                            std::string_view raw_path,
                                            bool write_access);

// Resolves `raw_path` relative to `base_dir` (defaulting to
// `SandboxBaseDir(spec)` when empty), enforces protected-path write denial
// (preserving lexical protected prefixes even when `raw_path` traverses a
// symlink pointing inside the workspace) and writable-root confinement before
// rejecting writes through a dangling symlink with `kInvalidArgument`.
[[nodiscard]] Result<std::string> AuthorizeSandboxWritePath(
    const LinuxSandboxSpec& spec, std::string_view raw_path,
    std::string_view base_dir = {});

}  // namespace pike
