#pragma once

#include "pike/support/Result.hpp"

#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>

namespace pike {

// Move-only RAII owner for a POSIX file descriptor (-1 denotes empty).
class UniqueFd {
 public:
  UniqueFd() noexcept = default;
  explicit UniqueFd(int fd) noexcept : fd_(fd) {}

  ~UniqueFd() noexcept { (void)Close(); }

  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;

  UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

  UniqueFd& operator=(UniqueFd&& other) noexcept {
    if (this != &other) {
      (void)Close();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  [[nodiscard]] int Get() const noexcept { return fd_; }
  [[nodiscard]] bool Valid() const noexcept { return fd_ >= 0; }
  [[nodiscard]] explicit operator bool() const noexcept { return Valid(); }

  [[nodiscard]] int Release() noexcept { return std::exchange(fd_, -1); }

  void Reset(int fd = -1) noexcept {
    if (fd_ == fd) {
      return;
    }
    (void)Close();
    fd_ = fd;
  }

  // Closes the owned descriptor if valid and returns ::close()'s status (0 on
  // success or when already empty, -1 with errno set on failure).
  int Close() noexcept {
    const int fd = std::exchange(fd_, -1);
    if (fd < 0) {
      return 0;
    }
    return ::close(fd);
  }

 private:
  int fd_{-1};
};

struct FileCloser {
  void operator()(std::FILE* file) const noexcept {
    if (file != nullptr) {
      (void)std::fclose(file);
    }
  }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

[[nodiscard]] inline UniqueFile OpenFile(const char* path,
                                         const char* mode) noexcept {
  return UniqueFile{std::fopen(path, mode)};
}

// Closes the owned std::FILE* if non-null and returns std::fclose()'s status
// (0 on success or when already empty, EOF on failure).
[[nodiscard]] inline int CloseFile(UniqueFile& file) noexcept {
  std::FILE* raw = file.release();
  if (raw == nullptr) {
    return 0;
  }
  return std::fclose(raw);
}

// Reads an entire file into a string using RAII file management.
// Returns ErrorCode::kNotFound when `path` does not exist (ENOENT) and
// ErrorCode::kIoError for other open/read failures, with errno in
// `sys_or_http_code` and `std::strerror(errno)` in `message`.
[[nodiscard]] Result<std::string> ReadFileToString(
    const std::string& path,
    std::size_t max_bytes = std::numeric_limits<std::size_t>::max());

}  // namespace pike
