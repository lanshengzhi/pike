#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/support/FileLock.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {

using namespace pike;
using namespace pike::test;

}  // namespace

TEST_CASE(
    "RAII support: UniqueFd, UniqueFile, AdvisoryFileLock, LifetimeOwner") {
  SUBCASE("UniqueFd ownership, move, Close, and Release") {
    std::array<int, 2> raw{-1, -1};
    REQUIRE(::pipe(raw.data()) == 0);
    UniqueFd r{raw[0]}, w{raw[1]};
    CHECK(r.Valid());
    CHECK(static_cast<bool>(w));
    const int rnum = r.Get();
    UniqueFd m{std::move(r)};
    CHECK(!r.Valid());
    CHECK(r.Get() == -1);
    CHECK(m.Get() == rnum);
    CHECK(m.Close() == 0);
    CHECK(!m.Valid());
    CHECK(m.Close() == 0);
    const int rel = w.Release();
    CHECK(!w.Valid());
    CHECK(rel >= 0);
    {
      UniqueFd re{rel};
      REQUIRE(::fcntl(rel, F_GETFD) != -1);
    }
    CHECK(::fcntl(rel, F_GETFD) == -1);
    CHECK(errno == EBADF);
  }

  SUBCASE("UniqueFile flush/close, ReadFileToString, and AdvisoryFileLock") {
    TempDir tmp;
    const std::string fp = tmp.Path() + "/sample.txt";
    int fd = -1;
    {
      UniqueFile out = OpenFile(fp.c_str(), "wb");
      REQUIRE(out != nullptr);
      fd = ::fileno(out.get());
      REQUIRE(fd >= 0);
      constexpr std::string_view kP = "pike-raii";
      CHECK(std::fwrite(kP.data(), 1, kP.size(), out.get()) == kP.size());
    }
    CHECK(::fcntl(fd, F_GETFD) == -1);
    CHECK(errno == EBADF);
    CHECK(ReadFileToString(fp) == std::string{"pike-raii"});
    CheckErr(ReadFileToString(tmp.Path() + "/missing.txt"),
             ErrorCode::kNotFound);

    const std::string lp = tmp.Path() + "/state.lock";
    {
      UniqueFd pre{::open(lp.c_str(), O_CREAT | O_RDWR, 0644)};
      REQUIRE(pre.Valid());
      REQUIRE(::fchmod(pre.Get(), 0644) == 0);
    }
    {
      auto l1 = AdvisoryFileLock::Acquire(
          lp,
          {.exclusive = true, .no_follow = true, .enforce_mode_0600 = true});
      REQUIRE(l1.has_value());
      CHECK(l1->Held());
      struct stat st{};
      REQUIRE(::stat(lp.c_str(), &st) == 0);
      CHECK((st.st_mode & 0777) == 0600);
      CheckErr(AdvisoryFileLock::Acquire(lp, {.exclusive = true, .label = "t"}),
               ErrorCode::kBusy);
      CheckErr(
          AdvisoryFileLock::Acquire(lp, {.exclusive = false, .label = "t"}),
          ErrorCode::kBusy);
    }
    {
      auto s1 = AdvisoryFileLock::Acquire(lp, {.exclusive = false});
      auto s2 = AdvisoryFileLock::Acquire(lp, {.exclusive = false});
      REQUIRE(s1.has_value());
      REQUIRE(s2.has_value());
      CheckErr(AdvisoryFileLock::Acquire(lp, {.exclusive = true}),
               ErrorCode::kBusy);
    }
    auto l3 = AdvisoryFileLock::Acquire(lp, {.exclusive = true});
    REQUIRE(l3.has_value());
    l3->Release();
    CHECK(!l3->Held());

    const std::string sym = tmp.Path() + "/state.link";
    REQUIRE(::symlink(lp.c_str(), sym.c_str()) == 0);
    CheckErr(
        AdvisoryFileLock::Acquire(sym, {.exclusive = true, .no_follow = true}),
        ErrorCode::kPermissionDenied);
  }

  SUBCASE(
      "LifetimeOwner invalidates WeakHandles on dtor and Invalidate/Reset") {
    struct Dummy {
      int v{7};
      LifetimeOwner<Dummy> life{this};
    };
    WeakHandle<Dummy> w, e1, e2;
    CHECK(!w.Alive());
    CHECK(w.Get() == nullptr);
    {
      Dummy d{};
      w = d.life.Weak();
      CHECK(w.Alive());
      REQUIRE(w.Get() == &d);
      CHECK(w.Get()->v == 7);
    }
    CHECK(!w.Alive());
    CHECK(w.Get() == nullptr);
    {
      Dummy d{.v = 11};
      e1 = d.life.Weak();
      CHECK(e1.Alive());
      d.life.Invalidate();
      CHECK(!e1.Alive());
      CHECK(e1.Get() == nullptr);
      d.life.Reset(&d);
      e2 = d.life.Weak();
      CHECK(!e1.Alive());
      CHECK(e2.Alive());
      REQUIRE(e2.Get() == &d);
    }
    CHECK(!e1.Alive());
    CHECK(!e2.Alive());
  }
}
