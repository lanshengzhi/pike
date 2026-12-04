#pragma once

#include "pike/support/OffloadPool.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace pike::tools::detail {

inline constexpr std::size_t kDefaultGrepLimit = 100;
inline constexpr std::size_t kDefaultFindLimit = 1000;
inline constexpr std::size_t kDefaultLsLimit = 500;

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
    pike::OffloadPool* offload_pool = nullptr);

// Starts built-in `find` asynchronously on the reactor using `fd` (or falls
// back cleanly to pure C++ walk when `fd` is not in PATH, offloaded onto
// `offload_pool` when non-null).
[[nodiscard]] pike::AsyncOp StartFind(
    pike::EventLoop& loop, pike::ProcDriver& procs, const FindParams& params,
    const std::string& search_path,
    std::move_only_function<void(pike::Result<std::string>)> on_complete,
    pike::OffloadPool* offload_pool = nullptr);

}  // namespace pike::tools::detail
