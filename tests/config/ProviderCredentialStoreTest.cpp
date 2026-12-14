#include "JsonContractChecks.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileLock.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace {

using pike::ErrorCode;
using pike::config::ProviderCredentialStore;
using pike::test::CheckDirectoryHasPersistedFileWithoutTempArtifacts;
using pike::test::CheckErr;
using pike::test::CheckHas;
using pike::test::CreateDirectories;
using pike::test::TempDir;
namespace fs = std::filesystem;

void WriteMode0600(const std::string& path, std::string_view payload) {
  pike::UniqueFd fd{::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600)};
  REQUIRE(fd.Valid());
  REQUIRE(::write(fd.Get(), payload.data(), payload.size()) ==
          static_cast<ssize_t>(payload.size()));
  REQUIRE(fd.Close() == 0);
  REQUIRE(::chmod(path.c_str(), 0600) == 0);
}

void CheckAllOpsFail(const ProviderCredentialStore& store, ErrorCode code,
                     std::string_view msg_needle = {}) {
  const auto check = [&](const auto& r) {
    CheckErr(r, code);
    if (!msg_needle.empty()) CheckHas(r.error().message, msg_needle);
  };
  check(store.LoadAll());
  check(store.Get("anthropic"));
  CheckErr(store.Has("anthropic"), code);
  check(store.Set("openai", "sk-new"));
  check(store.Remove("anthropic"));
}

}  // namespace

TEST_CASE("Provider Credential Store: persistence, perms, and validation") {
  TempDir tmp;
  const std::string data_dir = tmp.Path() + "/nested/data";
  const ProviderCredentialStore store{data_dir};
  CHECK(store.path() == data_dir + "/provider-credentials.json");

  SUBCASE("missing file, 0700/0600 CRUD, snake_case format, invalid args") {
    const auto all0 = store.LoadAll();
    REQUIRE(all0.has_value());
    CHECK(all0->empty());
    const auto one0 = store.Get("openai");
    REQUIRE(one0.has_value());
    CHECK_FALSE(one0->has_value());
    CHECK_FALSE(*store.Has("openai"));
    CHECK_FALSE(*store.Remove("openai"));
    std::error_code ec;
    CHECK_FALSE(fs::exists(fs::path{data_dir}, ec));

    REQUIRE(store.Set("openai", "sk-openai-secret-1").has_value());
    struct stat st{};
    REQUIRE(::lstat(data_dir.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK((st.st_mode & 0777) == 0700);
    REQUIRE(::lstat(store.path().c_str(), &st) == 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK((st.st_mode & 0777) == 0600);
    CheckDirectoryHasPersistedFileWithoutTempArtifacts(data_dir, store.path());
    pike::test::AssertJsonSnakeCase("provider-credentials.json",
                                    pike::test::ReadFile(store.path()));

    const auto got = store.Get("openai");
    REQUIRE(got.has_value());
    REQUIRE(got->has_value());
    CHECK((*got)->api_key == "sk-openai-secret-1");
    CHECK((*got)->updated_at_unix_sec > 0);
    CHECK(*store.Has("openai"));

    REQUIRE(store.Set("local_gw", "gw-token-abc").has_value());
    REQUIRE(store.Set("openai", "sk-openai-secret-2").has_value());
    const auto all = store.LoadAll();
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 2);
    CHECK(all->at("openai").api_key == "sk-openai-secret-2");
    CHECK(all->at("local_gw").api_key == "gw-token-abc");

    CHECK_FALSE(*store.Remove("nonexistent"));
    CHECK(*store.Remove("openai"));
    CHECK_FALSE(*store.Has("openai"));
    CHECK(*store.Has("local_gw"));
    REQUIRE(::lstat(store.path().c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    CheckDirectoryHasPersistedFileWithoutTempArtifacts(data_dir, store.path());
    CHECK(*store.Remove("local_gw"));
    CHECK(store.LoadAll()->empty());

    struct InvalidArg {
      std::string_view label;
      std::string dir, prov, key;
    };
    for (const auto& tc : {InvalidArg{"empty dir", "", "openai", "sk-1"},
                           InvalidArg{"empty provider", data_dir, "", "sk-1"},
                           InvalidArg{"empty value", data_dir, "openai", ""}}) {
      CAPTURE(tc.label);
      CheckErr(ProviderCredentialStore{tc.dir}.Set(tc.prov, tc.key),
               ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE("fail-closed: loose modes, symlinks, non-regular, locks, bad JSON") {
    const std::string chmod_hint = "chmod 600 " + store.path();
    REQUIRE(store.Set("anthropic", "sk-ant-secret").has_value());
    for (mode_t bad : {mode_t{0644}, mode_t{0640}, mode_t{0604}, mode_t{0660},
                       mode_t{0601}}) {
      CAPTURE(bad);
      REQUIRE(::chmod(store.path().c_str(), bad) == 0);
      CheckAllOpsFail(store, ErrorCode::kPermissionDenied, chmod_hint);
    }
    REQUIRE(::chmod(store.path().c_str(), 0600) == 0);
    CHECK((*store.Get("anthropic"))->api_key == "sk-ant-secret");

    // Lock contention fails closed with kBusy without corrupting credentials.
    {
      auto lock = pike::AdvisoryFileLock::Acquire(store.path() + ".lock",
                                                  {.exclusive = true,
                                                   .no_follow = true,
                                                   .enforce_mode_0600 = true,
                                                   .label = "test lock"});
      REQUIRE(lock.has_value());
      CheckErr(store.LoadAll(), ErrorCode::kBusy);
      CheckErr(store.Set("openai", "sk-new"), ErrorCode::kBusy);
      CheckErr(store.Remove("anthropic"), ErrorCode::kBusy);
    }
    CHECK((*store.Get("anthropic"))->api_key == "sk-ant-secret");

    // Malformed JSON and invalid schema types -> kParseError; whitespace ->
    // empty.
    for (std::string_view bad :
         {"{ broken json", R"({"version":"bad","providers":{}})",
          R"({"version":1,"providers":{"openai":{"api_key":123}}})"}) {
      CAPTURE(bad);
      WriteMode0600(store.path(), bad);
      CheckErr(store.LoadAll(), ErrorCode::kParseError);
    }
    WriteMode0600(store.path(), "   \n\t  ");
    const auto empty = store.LoadAll();
    REQUIRE(empty.has_value());
    CHECK(empty->empty());

    // Symlink to valid 0600 file and dangling symlink fail closed.
    REQUIRE(::unlink(store.path().c_str()) == 0);
    const std::string target = tmp.Path() + "/real-creds.json";
    WriteMode0600(
        target,
        R"({"version":1,"providers":{"openai":{"api_key":"sk-linked","updated_at_unix_sec":1}}})");
    REQUIRE(::symlink(target.c_str(), store.path().c_str()) == 0);
    CheckAllOpsFail(store, ErrorCode::kPermissionDenied, chmod_hint);

    REQUIRE(::unlink(store.path().c_str()) == 0);
    const std::string dangling = tmp.Path() + "/does-not-exist.json";
    REQUIRE(::symlink(dangling.c_str(), store.path().c_str()) == 0);
    CheckErr(store.LoadAll(), ErrorCode::kPermissionDenied);
    CheckErr(store.Set("openai", "sk-nope"), ErrorCode::kPermissionDenied);
    std::error_code ec;
    CHECK_FALSE(fs::exists(fs::path{dangling}, ec));

    // Non-regular file (directory) fails closed.
    REQUIRE(::unlink(store.path().c_str()) == 0);
    CreateDirectories(store.path());
    REQUIRE(::chmod(store.path().c_str(), 0700) == 0);
    CheckErr(store.LoadAll(), ErrorCode::kPermissionDenied);
    CheckErr(store.Set("openai", "sk-1"), ErrorCode::kPermissionDenied);
  }

  SUBCASE(
      "OAuth credentials, legacy API-key compatibility, and RefreshWithLock") {
    // Legacy API-key entry without auth_type loads cleanly as non-OAuth.
    CreateDirectories(data_dir);
    REQUIRE(::chmod(data_dir.c_str(), 0700) == 0);
    WriteMode0600(
        store.path(),
        R"({"version":1,"providers":{"legacy":{"api_key":"sk-legacy-1","updated_at_unix_sec":100}}})");
    const auto legacy = store.Get("legacy");
    REQUIRE(legacy.has_value());
    REQUIRE(legacy->has_value());
    CHECK_FALSE((*legacy)->IsOAuth());
    CHECK((*legacy)->HasToken());
    CHECK((*legacy)->api_key == "sk-legacy-1");
    CHECK(*store.Has("legacy"));

    // Persist OAuth credential with 0600 permissions and snake_case JSON.
    pike::config::ProviderCredential oauth{
        .auth_type = "oauth",
        .access_token = "sk-ant-oat-initial",
        .refresh_token = "rt-initial-1",
        .expires_at_unix_sec = 2000,
        .token_endpoint = "https://platform.claude.com/v1/oauth/token",
        .client_id = "cid-1",
        .scope = "user:inference",
        .account_id = "acct-1",
        .is_subscription = true,
    };
    REQUIRE(store.SetOAuth("anthropic", oauth).has_value());
    struct stat st{};
    REQUIRE(::lstat(store.path().c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    pike::test::AssertJsonSnakeCase("provider-credentials.json",
                                    pike::test::ReadFile(store.path()));
    CHECK(*store.Has("anthropic"));
    CHECK(*store.Has("legacy"));

    const auto loaded = store.Get("anthropic");
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    CHECK((*loaded)->IsOAuth());
    CHECK((*loaded)->HasToken());
    CHECK((*loaded)->api_key.empty());
    CHECK((*loaded)->access_token == "sk-ant-oat-initial");
    CHECK((*loaded)->refresh_token == "rt-initial-1");
    CHECK((*loaded)->expires_at_unix_sec == 2000);
    CHECK((*loaded)->token_endpoint ==
          "https://platform.claude.com/v1/oauth/token");
    CHECK((*loaded)->client_id == "cid-1");
    CHECK((*loaded)->scope == "user:inference");
    CHECK((*loaded)->account_id == "acct-1");
    CHECK((*loaded)->is_subscription);

    // RefreshWithLock skips refresh callback when token is still fresh.
    int refresh_calls = 0;
    const auto fresh_res = store.RefreshWithLock(
        "anthropic", /*now_unix_sec=*/1500, /*min_validity_sec=*/300,
        [&](const pike::config::ProviderCredential&)
            -> pike::Result<pike::config::ProviderCredential> {
          ++refresh_calls;
          return pike::Fail(ErrorCode::kInternal, "should not refresh");
        });
    REQUIRE(fresh_res.has_value());
    CHECK(refresh_calls == 0);
    CHECK(fresh_res->access_token == "sk-ant-oat-initial");

    // RefreshWithLock rotates and persists when within skew window.
    const auto rotated = store.RefreshWithLock(
        "anthropic", /*now_unix_sec=*/1800, /*min_validity_sec=*/300,
        [&](const pike::config::ProviderCredential& cur)
            -> pike::Result<pike::config::ProviderCredential> {
          ++refresh_calls;
          CHECK(cur.refresh_token == "rt-initial-1");
          return pike::config::ProviderCredential{
              .access_token = "sk-ant-oat-rotated-2",
              .refresh_token = "rt-rotated-2",
              .expires_at_unix_sec = 5400,
          };
        });
    REQUIRE(rotated.has_value());
    CHECK(refresh_calls == 1);
    CHECK(rotated->access_token == "sk-ant-oat-rotated-2");
    CHECK(rotated->refresh_token == "rt-rotated-2");
    CHECK(rotated->expires_at_unix_sec == 5400);
    CHECK(rotated->token_endpoint ==
          "https://platform.claude.com/v1/oauth/token");
    CHECK(rotated->client_id == "cid-1");
    CHECK(rotated->is_subscription);

    // Second RefreshWithLock at same timestamp double-checks disk and skips.
    const auto second = store.RefreshWithLock(
        "anthropic", /*now_unix_sec=*/1800, /*min_validity_sec=*/300,
        [&](const pike::config::ProviderCredential&)
            -> pike::Result<pike::config::ProviderCredential> {
          ++refresh_calls;
          return pike::Fail(ErrorCode::kInternal, "should not double refresh");
        });
    REQUIRE(second.has_value());
    CHECK(refresh_calls == 1);
    CHECK(second->access_token == "sk-ant-oat-rotated-2");

    // RefreshWithLock rejects non-OAuth entries and lock contention fails
    // closed with kBusy.
    CheckErr(store.RefreshWithLock(
                 "legacy", 1800, 300,
                 [](const pike::config::ProviderCredential& c) { return c; }),
             ErrorCode::kInvalidArgument);
    {
      auto held = store.AcquireExclusiveLock();
      REQUIRE(held.has_value());
      CheckErr(store.SetOAuth("anthropic", oauth), ErrorCode::kBusy);
    }
  }

  SUBCASE("config value interpolation ($VAR, ${VAR}, escapes) and !command") {
    pike::config::ClearConfigValueCache();
    pike::test::ScopedEnv e1{"PIKE_TEST_SECRET_A", "alpha"},
        e2{"PIKE_TEST_SECRET_B", "beta"}, e3{"PIKE_TEST_SECRET_UNSET"};

    CHECK(pike::config::ResolveConfigValue("plain-literal") == "plain-literal");
    CHECK(pike::config::ResolveConfigValue("$PIKE_TEST_SECRET_A") == "alpha");
    CHECK(pike::config::ResolveConfigValue(
              "Bearer ${PIKE_TEST_SECRET_A}-${PIKE_TEST_SECRET_B}") ==
          "Bearer alpha-beta");
    CHECK(pike::config::ResolveConfigValue("$$LITERAL-$!BANG") ==
          "$LITERAL-!BANG");
    CHECK_FALSE(pike::config::ResolveConfigValue("$PIKE_TEST_SECRET_UNSET")
                    .has_value());
    CHECK_FALSE(pike::config::ResolveConfigValue("x-${PIKE_TEST_SECRET_UNSET}")
                    .has_value());

    const auto hdrs = pike::config::ResolveConfigHeaders({
        {"X-Token", "Bearer $PIKE_TEST_SECRET_A"},
        {"X-Missing", "$PIKE_TEST_SECRET_UNSET"},
        {"X-Static", "ok"},
    });
    CHECK(hdrs.size() == 2U);
    CHECK(hdrs.at("X-Token") == "Bearer alpha");
    CHECK(hdrs.at("X-Static") == "ok");

    // `!command` runs asynchronously on EventLoop, trims stdout, and caches per
    // process.
    pike::EventLoop loop;
    auto run_async = [&](std::string raw) {
      std::optional<std::optional<std::string>> out;
      const auto op = pike::StartTask(
          loop, pike::config::ResolveConfigValueAsync(loop, std::move(raw)),
          [&](std::optional<std::string> res) { out = std::move(res); });
      if (!out.has_value() && op.op != 0) {
        REQUIRE(loop.RunUntil(op.op,
                              pike::EventLoop::Now() + std::chrono::seconds{5})
                    .has_value());
      }
      REQUIRE(out.has_value());
      return *out;
    };

    const std::string count_file = tmp.Path() + "/cmd_count.txt";
    const std::string cmd =
        "!printf x >> '" + count_file + "' && printf '  cmd-secret-42\\n'";
    CHECK(run_async(cmd) == "cmd-secret-42");
    CHECK(pike::test::ReadFile(count_file) == "x");
    // Second call hits cache without re-running the command.
    CHECK(run_async(cmd) == "cmd-secret-42");
    CHECK(pike::config::ResolveConfigValue(cmd) == "cmd-secret-42");
    CHECK(pike::test::ReadFile(count_file) == "x");
    // Failing command caches std::nullopt.
    CHECK_FALSE(run_async("!exit 1").has_value());
    pike::config::ClearConfigValueCache();
    CHECK(run_async(cmd) == "cmd-secret-42");
    CHECK(pike::test::ReadFile(count_file) == "xx");
  }
}
