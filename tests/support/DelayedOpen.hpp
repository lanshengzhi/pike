#pragma once

#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <signal.h>

#include <string>

namespace pike::test {

// Hold a Linux write lease until the test explicitly lets the reader proceed.
// SIGURG is ignored by default. A read open requests a downgrade to F_RDLCK.
class DelayedOpen {
 public:
  explicit DelayedOpen(const std::string& path)
      : fd_(::open(path.c_str(), O_RDWR | O_CLOEXEC)) {}

  [[nodiscard]] bool Hold() const {
    return fd_.Get() >= 0 && ::fcntl(fd_.Get(), F_SETSIG, SIGURG) == 0 &&
           ::fcntl(fd_.Get(), F_SETLEASE, F_WRLCK) == 0;
  }
  [[nodiscard]] bool ReaderWaiting() const {
    return ::fcntl(fd_.Get(), F_GETLEASE) == F_RDLCK;
  }
  [[nodiscard]] bool Release() { return fd_.Close() == 0; }

 private:
  UniqueFd fd_;
};

}  // namespace pike::test
