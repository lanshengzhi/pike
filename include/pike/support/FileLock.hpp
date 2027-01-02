#pragma once

#include "pike/support/Result.hpp"
#include "pike/support/UniqueFd.hpp"

#include <string>
#include <string_view>

namespace pike {

// Non-blocking advisory flock(2) RAII guard on a lockfile. Never blocks the
// single-threaded reactor; reports ErrorCode::kBusy on lock contention.
class AdvisoryFileLock {
 public:
  struct Options {
    bool exclusive{true};
    bool no_follow{false};
    bool enforce_mode_0600{false};
    bool create_if_missing{true};
    std::string_view label{"file lock"};
  };

  AdvisoryFileLock() noexcept = default;
  ~AdvisoryFileLock() noexcept { Release(); }

  AdvisoryFileLock(const AdvisoryFileLock&) = delete;
  AdvisoryFileLock& operator=(const AdvisoryFileLock&) = delete;
  AdvisoryFileLock(AdvisoryFileLock&& other) noexcept = default;
  AdvisoryFileLock& operator=(AdvisoryFileLock&& other) noexcept;

  [[nodiscard]] static Result<AdvisoryFileLock> Acquire(
      const std::string& lock_path, Options options);

  [[nodiscard]] bool Held() const noexcept { return fd_.Valid(); }
  void Release() noexcept;

 private:
  explicit AdvisoryFileLock(UniqueFd fd) noexcept : fd_(std::move(fd)) {}

  UniqueFd fd_{};
};

}  // namespace pike
