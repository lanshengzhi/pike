#include <doctest/doctest.h>

#include "pike/support/FileLock.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {

namespace fs = std::filesystem;

struct TempDirGuard {
  fs::path path{};
  TempDirGuard() {
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    std::string tmpl = (base / "pike-raii-test-XXXXXX").string();
    if (char* created = ::mkdtemp(tmpl.data()); created != nullptr) {
      path = created;
    }
  }
  ~TempDirGuard() {
    if (!path.empty()) {
      std::error_code ec;
      (void)fs::remove_all(path, ec);
    }
  }
  TempDirGuard(const TempDirGuard&) = delete;
  TempDirGuard& operator=(const TempDirGuard&) = delete;
  TempDirGuard(TempDirGuard&&) = delete;
  TempDirGuard& operator=(TempDirGuard&&) = delete;
};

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
  pike::UniqueFd reowned{released};
  CHECK(reowned.Close() == 0);
}

TEST_CASE("UniqueFile opens, writes, closes, and guards early exit") {
  TempDirGuard tmp;
  REQUIRE(!tmp.path.empty());
  const std::string file_path = (tmp.path / "sample.txt").string();

  {
    pike::UniqueFile out = pike::OpenFile(file_path.c_str(), "wb");
    REQUIRE(out != nullptr);
    constexpr std::string_view kPayload = "pike-raii";
    CHECK(std::fwrite(kPayload.data(), 1, kPayload.size(), out.get()) ==
          kPayload.size());
    CHECK(pike::CloseFile(out) == 0);
    CHECK(out == nullptr);
  }

  {
    const auto read_back = pike::ReadFileToString(file_path);
    REQUIRE(read_back.has_value());
    CHECK(*read_back == "pike-raii");
  }

  {
    const auto missing =
        pike::ReadFileToString((tmp.path / "does-not-exist.txt").string());
    REQUIRE(!missing.has_value());
    CHECK(missing.error().code == pike::ErrorCode::kNotFound);
  }
}

TEST_CASE(
    "AdvisoryFileLock enforces exclusive lock contention, 0600 mode, and RAII "
    "unlock") {
  TempDirGuard tmp;
  REQUIRE(!tmp.path.empty());
  const std::string lock_path = (tmp.path / "state.lock").string();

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

    auto second = pike::AdvisoryFileLock::Acquire(
        lock_path, {.exclusive = true, .label = "test lock"});
    REQUIRE(!second.has_value());
    CHECK(second.error().code == pike::ErrorCode::kBusy);
  }

  auto third = pike::AdvisoryFileLock::Acquire(lock_path, {.exclusive = true});
  REQUIRE(third.has_value());
  third->Release();
  CHECK(!third->Held());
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
