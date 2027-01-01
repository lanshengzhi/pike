#pragma once

#include "TestPaths.hpp"

#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace pike::test {

inline void RegisterExternalTempDir(const std::string& path) {
  const char* cleanup_file = std::getenv("PIKE_TEST_CLEANUP_DIRS_FILE");
  if (cleanup_file == nullptr || *cleanup_file == '\0' || path.empty()) return;
  if (const char* root_env = std::getenv("PIKE_TEST_TMPDIR");
      root_env != nullptr && *root_env != '\0') {
    const std::string_view root{root_env};
    if (path == root || (path.size() > root.size() && path.starts_with(root) &&
                         path[root.size()] == '/')) {
      return;
    }
  }
  const int fd =
      ::open(cleanup_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0) return;
  const std::string line = path + "\n";
  std::size_t offset = 0;
  while (offset < line.size()) {
    const ssize_t n = ::write(fd, line.data() + offset, line.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  ::close(fd);
}

class TempDir {
 public:
  explicit TempDir(std::string pattern = {}) {
    if (pattern.empty()) {
      const char* base = std::getenv("TMPDIR");
      pattern = std::string{base != nullptr && *base != '\0' ? base : "/tmp"} +
                "/pike-test-XXXXXX";
    }
    if (const char* p = ::mkdtemp(pattern.data())) {
      path_ = p;
      RegisterExternalTempDir(path_);
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_{};
};

class ScopedEnv {
 public:
  explicit ScopedEnv(std::string name,
                     std::optional<std::string> value = std::nullopt)
      : name_(std::move(name)) {
    if (const char* old = std::getenv(name_.c_str())) previous_ = old;
    SetOrUnset(value);
  }
  ~ScopedEnv() { SetOrUnset(previous_); }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

  void Set(const std::string& v) const {
    (void)::setenv(name_.c_str(), v.c_str(), 1);
  }
  void Unset() const { (void)::unsetenv(name_.c_str()); }

 private:
  void SetOrUnset(const std::optional<std::string>& v) const {
    if (v)
      Set(*v);
    else
      Unset();
  }
  std::string name_;
  std::optional<std::string> previous_;
};

inline bool TryWriteFile(const std::filesystem::path& p,
                         std::string_view data) {
  auto f = pike::OpenFile(p.c_str(), "wb");
  if (!f) return false;
  const auto n = std::fwrite(data.data(), 1, data.size(), f.get());
  return pike::CloseFile(f) == 0 && n == data.size();
}
inline bool TryWriteFileWithParents(const std::filesystem::path& p,
                                    std::string_view data) {
  std::error_code ec;
  if (p.has_parent_path())
    std::filesystem::create_directories(p.parent_path(), ec);
  return !ec && TryWriteFile(p, data);
}
inline void WriteFile(const std::filesystem::path& p, std::string_view data) {
  INFO(p.string());
  REQUIRE(TryWriteFile(p, data));
}
inline void WriteFileWithParents(const std::filesystem::path& p,
                                 std::string_view data) {
  INFO(p.string());
  REQUIRE(TryWriteFileWithParents(p, data));
}
inline std::string ReadFile(const std::string& p) {
  auto r = pike::ReadFileToString(p);
  INFO(p);
  REQUIRE(r.has_value());
  return std::move(*r);
}
inline std::string ReadFileOrEmpty(const std::string& p) {
  return pike::ReadFileToString(p).value_or(std::string{});
}

inline void CheckDirectoryHasPersistedFileWithoutTempArtifacts(
    const std::filesystem::path& dir, const std::filesystem::path& expected) {
  std::error_code ec;
  bool saw = false;
  std::filesystem::directory_iterator it(dir, ec);
  REQUIRE_FALSE(ec);
  for (const std::filesystem::directory_iterator end; it != end;
       it.increment(ec)) {
    REQUIRE_FALSE(ec);
    const auto entry = it->path();
    if (entry == expected) saw = true;
    const std::string name = entry.filename().string();
    CAPTURE(name);
    CHECK(name.find(".tmp") == std::string::npos);
  }
  REQUIRE_FALSE(ec);
  CHECK(saw);
}

inline bool IsEventLoopIdle(const EventLoop& loop) {
  const EventLoop idle;
  return loop.DescribePending() == idle.DescribePending();
}
inline Status PumpTick(EventLoop& loop, EventLoop::Deadline dl,
                       std::chrono::milliseconds interval) {
  const OpId tick = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(interval,
                                [&loop, tick] { loop.Complete(tick); });
  return loop.RunUntil(tick, dl);
}
template <typename Pred>
bool PumpUntil(EventLoop& loop, Pred pred,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto dl = EventLoop::Now() + timeout;
  while (!pred() && EventLoop::Now() < dl)
    if (!PumpTick(loop, dl, std::chrono::milliseconds{5}).has_value()) break;
  return pred();
}
inline std::string HelloFixturePath() {
  return std::string{TestFixtureDir()} + "/mock_openai_hello.sse";
}

}  // namespace pike::test
