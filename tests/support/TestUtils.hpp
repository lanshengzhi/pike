#pragma once

#include "TestPaths.hpp"

#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/UniqueFd.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace pike::test {

class TempDir {
 public:
  explicit TempDir(std::string pattern = "/tmp/pike-test-XXXXXX") {
    if (const char* created = ::mkdtemp(pattern.data()); created != nullptr) {
      path_ = created;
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
    if (const char* old = std::getenv(name_.c_str()); old != nullptr) {
      previous_ = old;
    }
    SetOrUnset(value);
  }

  ~ScopedEnv() { SetOrUnset(previous_); }

  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

  void Set(const std::string& value) const {
    (void)::setenv(name_.c_str(), value.c_str(), 1);
  }

  void Unset() const { (void)::unsetenv(name_.c_str()); }

 private:
  void SetOrUnset(const std::optional<std::string>& value) const {
    if (value.has_value()) {
      Set(*value);
    } else {
      Unset();
    }
  }

  std::string name_;
  std::optional<std::string> previous_;
};

inline bool TryWriteFile(const std::filesystem::path& path,
                         std::string_view content) {
  auto file = pike::OpenFile(path.c_str(), "wb");
  if (!file) {
    return false;
  }
  const auto written =
      std::fwrite(content.data(), 1, content.size(), file.get());
  return pike::CloseFile(file) == 0 && written == content.size();
}

inline bool TryWriteFileWithParents(const std::filesystem::path& path,
                                    std::string_view content) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  return !ec && TryWriteFile(path, content);
}

inline void WriteFile(const std::filesystem::path& path,
                      std::string_view content) {
  INFO(path.string());
  REQUIRE(TryWriteFile(path, content));
}

inline void WriteFileWithParents(const std::filesystem::path& path,
                                 std::string_view content) {
  INFO(path.string());
  REQUIRE(TryWriteFileWithParents(path, content));
}

inline std::string ReadFile(const std::string& path) {
  auto result = pike::ReadFileToString(path);
  INFO(path);
  REQUIRE(result.has_value());
  return std::move(*result);
}

inline std::string ReadFileOrEmpty(const std::string& path) {
  return pike::ReadFileToString(path).value_or(std::string{});
}

inline void CheckDirectoryHasPersistedFileWithoutTempArtifacts(
    const std::filesystem::path& dir,
    const std::filesystem::path& expected_file) {
  std::error_code ec;
  bool saw_expected = false;
  std::filesystem::directory_iterator it(dir, ec);
  REQUIRE_FALSE(ec);
  for (const std::filesystem::directory_iterator end; it != end;
       it.increment(ec)) {
    REQUIRE_FALSE(ec);
    const std::filesystem::path entry = it->path();
    if (entry == expected_file) {
      saw_expected = true;
    }
    const std::string name = entry.filename().string();
    CAPTURE(name);
    CHECK(name.find(".tmp") == std::string::npos);
  }
  REQUIRE_FALSE(ec);
  CHECK(saw_expected);
}

inline bool IsEventLoopIdle(const EventLoop& loop) {
  const EventLoop idle;
  return loop.DescribePending() == idle.DescribePending();
}

inline Status PumpTick(EventLoop& loop, EventLoop::Deadline deadline,
                       std::chrono::milliseconds tick_interval) {
  const OpId tick = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(tick_interval,
                                [&loop, tick] { loop.Complete(tick); });
  return loop.RunUntil(tick, deadline);
}

template <typename Predicate>
bool PumpUntil(EventLoop& loop, Predicate predicate,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto deadline = EventLoop::Now() + timeout;
  while (!predicate() && EventLoop::Now() < deadline) {
    if (!PumpTick(loop, deadline, std::chrono::milliseconds{5}).has_value()) {
      break;
    }
  }
  return predicate();
}

inline std::string HelloFixturePath() {
  return std::string{TestFixtureDir()} + "/mock_openai_hello.sse";
}

}  // namespace pike::test
