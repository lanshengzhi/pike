#pragma once

#include <doctest/doctest.h>
#include <signal.h>
#include <sys/resource.h>

namespace pike::test {

// Ignore SIGXFSZ so an over-limit regular-file write returns EFBIG. Pipes and
// sockets still work. Restore the signal disposition and limit on scope exit.
class ScopedFileSizeLimit {
 public:
  explicit ScopedFileSizeLimit(rlim_t max_bytes) {
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &old_limit_) == 0);
    const struct rlimit lim{max_bytes, old_limit_.rlim_max};
    struct sigaction ign{};
    ign.sa_handler = SIG_IGN;
    ::sigemptyset(&ign.sa_mask);
    REQUIRE(::sigaction(SIGXFSZ, &ign, &old_action_) == 0);
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &lim) == 0);
  }
  ScopedFileSizeLimit(const ScopedFileSizeLimit&) = delete;
  ScopedFileSizeLimit& operator=(const ScopedFileSizeLimit&) = delete;
  ~ScopedFileSizeLimit() noexcept {
    CHECK(::setrlimit(RLIMIT_FSIZE, &old_limit_) == 0);
    CHECK(::sigaction(SIGXFSZ, &old_action_, nullptr) == 0);
  }

 private:
  struct rlimit old_limit_{};
  struct sigaction old_action_{};
};

}  // namespace pike::test
