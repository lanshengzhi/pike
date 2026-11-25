#pragma once

#include "pike/support/LinuxSandbox.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::detail {

inline constexpr std::size_t kDefaultMaxLines = 2000;
inline constexpr std::size_t kDefaultMaxBytes = std::size_t{50} * 1024;
inline constexpr std::size_t kGrepMaxLineLength = 500;
inline constexpr std::size_t kDefaultGrepLimit = 100;
inline constexpr std::size_t kDefaultFindLimit = 1000;
inline constexpr std::size_t kDefaultLsLimit = 500;

enum class TruncatedBy : std::uint8_t { kNone = 0, kLines, kBytes };

struct TruncationResult {
  std::string content{};
  bool truncated{false};
  TruncatedBy truncated_by{TruncatedBy::kNone};
  std::size_t total_lines{0};
  std::size_t total_bytes{0};
  std::size_t output_lines{0};
  std::size_t output_bytes{0};
  bool last_line_partial{false};
  bool first_line_exceeds_limit{false};
  std::size_t max_lines{kDefaultMaxLines};
  std::size_t max_bytes{kDefaultMaxBytes};
};

[[nodiscard]] std::string FormatSize(std::size_t bytes);

[[nodiscard]] TruncationResult TruncateHead(
    std::string_view content, std::size_t max_lines = kDefaultMaxLines,
    std::size_t max_bytes = kDefaultMaxBytes);

[[nodiscard]] TruncationResult TruncateTail(
    std::string_view content, std::size_t max_lines = kDefaultMaxLines,
    std::size_t max_bytes = kDefaultMaxBytes);

struct LineTruncation {
  std::string text{};
  bool was_truncated{false};
};

[[nodiscard]] LineTruncation TruncateLine(
    std::string_view line, std::size_t max_chars = kGrepMaxLineLength);

// Resolves a user/model-supplied path:
// strips optional leading '@', normalizes Unicode spaces, expands leading '~',
// resolves relative paths against `cwd`, canonicalizes all existing ancestors
// via `realpath`, and appends any missing tail lexically. Does NOT reject paths
// outside `cwd`.
[[nodiscard]] pike::Result<std::string> ResolveToolPath(std::string_view path,
                                                        std::string_view cwd);

// Builds an effective `LinuxSandboxSpec` with worktree `.git` parent `hooks`
// and `config` added to `protected_paths`, defaulting `workspace_root` to
// `pipeline_workspace_root` only when both `workspace_root` and
// `readable_paths` are empty.
[[nodiscard]] pike::LinuxSandboxSpec BuildEffectiveToolSandboxSpec(
    const pike::LinuxSandboxSpec& configured,
    std::string_view pipeline_workspace_root,
    std::string_view artifacts_dir = {});

// Enforces sandbox read confinement when `configured.enabled` is true.
[[nodiscard]] pike::Status AuthorizeSandboxReadPath(
    const pike::LinuxSandboxSpec& configured,
    std::string_view pipeline_workspace_root, std::string_view artifacts_dir,
    std::string_view resolved_path, std::string_view raw_display_path);

// Unconditionally enforces protected-path write denial (including git worktree
// parent `hooks`/`config`), and when `configured.enabled` is true enforces
// writable-root confinement.
[[nodiscard]] pike::Status AuthorizeSandboxAndProtectedWritePath(
    const pike::LinuxSandboxSpec& configured,
    std::string_view pipeline_workspace_root, std::string_view artifacts_dir,
    std::string_view resolved_path, std::string_view raw_display_path);

struct GrepParams {
  std::string pattern{};
  std::optional<std::string> path{};
  std::optional<std::string> glob{};
  bool ignore_case{false};
  bool literal{false};
  std::uint64_t context{0};
  std::uint64_t limit{kDefaultGrepLimit};
};

struct FindParams {
  std::string pattern{};
  std::optional<std::string> path{};
  std::uint64_t limit{kDefaultFindLimit};
};

struct LsParams {
  std::optional<std::string> path{};
  std::uint64_t limit{kDefaultLsLimit};
};

// Executes built-in `ls` synchronously (pure POSIX opendir/readdir/stat,
// capping directory scan entries).
[[nodiscard]] pike::Result<std::string> ExecuteLs(
    const std::string& resolved_dir, std::uint64_t limit);

// Starts built-in `grep` asynchronously on the reactor using `rg` (or falls
// back cleanly to pure C++ search when `rg` is not in PATH, offloaded onto
// `offload_pool` when non-null).
[[nodiscard]] pike::AsyncOp StartGrep(
    pike::EventLoop& loop, pike::ProcDriver& procs, const GrepParams& params,
    const std::string& search_path,
    std::move_only_function<void(pike::Result<std::string>)> on_complete,
    pike::OffloadPool* offload_pool = nullptr,
    const pike::LinuxSandboxSpec* sandbox = nullptr);

// Starts built-in `find` asynchronously on the reactor using `fd` (or falls
// back cleanly to pure C++ walk when `fd` is not in PATH, offloaded onto
// `offload_pool` when non-null).
[[nodiscard]] pike::AsyncOp StartFind(
    pike::EventLoop& loop, pike::ProcDriver& procs, const FindParams& params,
    const std::string& search_path,
    std::move_only_function<void(pike::Result<std::string>)> on_complete,
    pike::OffloadPool* offload_pool = nullptr,
    const pike::LinuxSandboxSpec* sandbox = nullptr);

}  // namespace pike::tools::detail
