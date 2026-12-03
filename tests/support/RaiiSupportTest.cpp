#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/support/FileLock.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {

using pike::test::TempDir;

namespace fs = std::filesystem;

}  // namespace

TEST_CASE("UniqueFd manages descriptor ownership and move semantics") {
  std::array<int, 2> raw_fds{-1, -1};
  REQUIRE(::pipe(raw_fds.data()) == 0);

  pike::UniqueFd read_fd{raw_fds[0]};
  pike::UniqueFd write_fd{raw_fds[1]};
  CHECK(read_fd.Valid());
  CHECK(static_cast<bool>(write_fd));

  const int moved_fd_num = read_fd.Get();
  pike::UniqueFd moved{std::move(read_fd)};
  CHECK(!read_fd.Valid());
  CHECK(read_fd.Get() == -1);
  CHECK(moved.Get() == moved_fd_num);

  CHECK(moved.Close() == 0);
  CHECK(!moved.Valid());
  CHECK(moved.Close() == 0);

  // Release transfers ownership back to caller cleanly.
  const int released = write_fd.Release();
  CHECK(!write_fd.Valid());
  CHECK(released >= 0);
  {
    pike::UniqueFd reowned{released};
    REQUIRE(::fcntl(released, F_GETFD) != -1);
  }
  CHECK(::fcntl(released, F_GETFD) == -1);
  CHECK(errno == EBADF);
}

TEST_CASE("UniqueFile flushes and closes on scope exit") {
  TempDir tmp;
  REQUIRE(!tmp.Path().empty());
  const std::string file_path =
      (std::filesystem::path{tmp.Path()} / "sample.txt").string();

  int descriptor = -1;
  {
    pike::UniqueFile out = pike::OpenFile(file_path.c_str(), "wb");
    REQUIRE(out != nullptr);
    descriptor = ::fileno(out.get());
    REQUIRE(descriptor >= 0);
    constexpr std::string_view kPayload = "pike-raii";
    CHECK(std::fwrite(kPayload.data(), 1, kPayload.size(), out.get()) ==
          kPayload.size());
  }

  CHECK(::fcntl(descriptor, F_GETFD) == -1);
  CHECK(errno == EBADF);

  {
    const auto read_back = pike::ReadFileToString(file_path);
    REQUIRE(read_back.has_value());
    CHECK(*read_back == "pike-raii");
  }

  {
    const auto missing = pike::ReadFileToString(
        (std::filesystem::path{tmp.Path()} / "does-not-exist.txt").string());
    REQUIRE(!missing.has_value());
    CHECK(missing.error().code == pike::ErrorCode::kNotFound);
  }
}

TEST_CASE(
    "AdvisoryFileLock enforces non-blocking lock contention, 0600 permissions, "
    "and scoped release") {
  TempDir tmp;
  REQUIRE(!tmp.Path().empty());
  const std::string lock_path =
      (std::filesystem::path{tmp.Path()} / "state.lock").string();

  // Pre-create lockfile with lax permissions to confirm enforce_mode_0600
  // tightens it to 0600.
  {
    pike::UniqueFd pre{::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644)};
    REQUIRE(pre.Valid());
    REQUIRE(::fchmod(pre.Get(), 0644) == 0);
  }

  {
    auto first = pike::AdvisoryFileLock::Acquire(
        lock_path,
        {.exclusive = true, .no_follow = true, .enforce_mode_0600 = true});
    REQUIRE(first.has_value());
    CHECK(first->Held());

    struct stat st{};
    REQUIRE(::stat(lock_path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    auto second_ex = pike::AdvisoryFileLock::Acquire(
        lock_path, {.exclusive = true, .label = "test lock"});
    REQUIRE(!second_ex.has_value());
    CHECK(second_ex.error().code == pike::ErrorCode::kBusy);

    auto contended_sh = pike::AdvisoryFileLock::Acquire(
        lock_path, {.exclusive = false, .label = "test lock"});
    REQUIRE(!contended_sh.has_value());
    CHECK(contended_sh.error().code == pike::ErrorCode::kBusy);
  }

  // Shared locks coexist without blocking each other while blocking exclusive
  // acquisition.
  {
    auto sh1 = pike::AdvisoryFileLock::Acquire(lock_path, {.exclusive = false});
    REQUIRE(sh1.has_value());
    auto sh2 = pike::AdvisoryFileLock::Acquire(lock_path, {.exclusive = false});
    REQUIRE(sh2.has_value());
    auto blocked_ex =
        pike::AdvisoryFileLock::Acquire(lock_path, {.exclusive = true});
    REQUIRE(!blocked_ex.has_value());
    CHECK(blocked_ex.error().code == pike::ErrorCode::kBusy);
  }

  auto third = pike::AdvisoryFileLock::Acquire(lock_path, {.exclusive = true});
  REQUIRE(third.has_value());
  third->Release();
  CHECK(!third->Held());

  const std::string symlink_path =
      (std::filesystem::path{tmp.Path()} / "state.link").string();
  REQUIRE(::symlink(lock_path.c_str(), symlink_path.c_str()) == 0);
  auto refused = pike::AdvisoryFileLock::Acquire(
      symlink_path, {.exclusive = true, .no_follow = true});
  REQUIRE(!refused.has_value());
  CHECK(refused.error().code == pike::ErrorCode::kPermissionDenied);
}

TEST_CASE(
    "LifetimeOwner automatically invalidates WeakHandles on destruction") {
  struct Dummy {
    int value{7};
    pike::LifetimeOwner<Dummy> lifetime{this};
  };

  pike::WeakHandle<Dummy> weak;
  CHECK(!weak.Alive());
  CHECK(weak.Get() == nullptr);

  {
    Dummy dummy{};
    weak = dummy.lifetime.Weak();
    CHECK(weak.Alive());
    REQUIRE(weak.Get() == &dummy);
    CHECK(weak.Get()->value == 7);
  }

  CHECK(!weak.Alive());
  CHECK(weak.Get() == nullptr);
}

TEST_CASE("LifetimeOwner explicit Invalidate and Reset isolate epochs") {
  struct Dummy {
    int value{11};
    pike::LifetimeOwner<Dummy> lifetime{this};
  };

  pike::WeakHandle<Dummy> epoch1;
  pike::WeakHandle<Dummy> epoch2;
  {
    Dummy dummy{};
    epoch1 = dummy.lifetime.Weak();
    CHECK(epoch1.Alive());

    dummy.lifetime.Invalidate();
    CHECK(!epoch1.Alive());
    CHECK(epoch1.Get() == nullptr);

    dummy.lifetime.Reset(&dummy);
    epoch2 = dummy.lifetime.Weak();
    CHECK(!epoch1.Alive());
    CHECK(epoch2.Alive());
    REQUIRE(epoch2.Get() == &dummy);
  }

  CHECK(!epoch1.Alive());
  CHECK(!epoch2.Alive());
}
