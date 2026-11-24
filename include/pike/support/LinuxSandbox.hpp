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
  std::uint32_t max_pids{0};
};

// Async-signal-safe / post-fork pre-exec sandbox enforcement.
// Returns 0 on success or a positive errno on hard failure.
[[nodiscard]] int ApplyLinuxSandboxPreExec(
    const LinuxSandboxSpec& spec) noexcept;

// Rejects mutations to protected workspace and user credential paths:
// <workspace>/.git/hooks, <workspace>/.git/config, <workspace>/.pike,
// ~/.ssh, ~/.gnupg, and any explicit entries in spec.protected_paths.
[[nodiscard]] Status CheckProtectedPathWrite(const LinuxSandboxSpec& spec,
                                             std::string_view candidate_path);

}  // namespace pike
