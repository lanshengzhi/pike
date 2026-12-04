#include "JsonContractChecks.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/FileLock.hpp"

#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace {

using pike::test::CheckDirectoryHasPersistedFileWithoutTempArtifacts;
using pike::test::TempDir;

namespace fs = std::filesystem;

}  // namespace

TEST_CASE(
    "Provider Credential Store persists mode-restricted credentials cleanly "
    "across updates and removals") {
  TempDir tmp;
  const std::string data_dir = tmp.Path() + "/nested/data";
  const pike::config::ProviderCredentialStore store{data_dir};
  CHECK(store.path() == data_dir + "/provider-credentials.json");

  SUBCASE("missing file returns empty without creating directory or file") {
    const auto all = store.LoadAll();
    REQUIRE(all.has_value());
    CHECK(all->empty());

    const auto one = store.Get("openai");
    REQUIRE(one.has_value());
    CHECK_FALSE(one->has_value());

    const auto has = store.Has("openai");
    REQUIRE(has.has_value());
    CHECK_FALSE(*has);

    const auto removed = store.Remove("openai");
    REQUIRE(removed.has_value());
    CHECK_FALSE(*removed);

    std::error_code ec;
    CHECK_FALSE(fs::exists(fs::path{data_dir}, ec));
  }

  SUBCASE(
      "stores credentials with 0700 directory and 0600 file permissions, "
      "preserves siblings, and leaves no leftover temp files") {
    REQUIRE(store.Set("openai", "sk-openai-secret-1").has_value());

    struct stat dir_st{};
    REQUIRE(::lstat(data_dir.c_str(), &dir_st) == 0);
    CHECK(S_ISDIR(dir_st.st_mode));
    CHECK((dir_st.st_mode & 0777) == 0700);

    struct stat file_st{};
    REQUIRE(::lstat(store.path().c_str(), &file_st) == 0);
    CHECK(S_ISREG(file_st.st_mode));
    CHECK((file_st.st_mode & 0777) == 0600);

    CheckDirectoryHasPersistedFileWithoutTempArtifacts(data_dir, store.path());

    const auto got = store.Get("openai");
    REQUIRE(got.has_value());
    REQUIRE(got->has_value());
    CHECK((*got)->api_key == "sk-openai-secret-1");
    CHECK((*got)->updated_at_unix_sec > 0);
    CHECK(*store.Has("openai"));

    // Add second provider and update first; siblings stay intact.
    REQUIRE(store.Set("local_gw", "gw-token-abc").has_value());
    REQUIRE(store.Set("openai", "sk-openai-secret-2").has_value());

    const auto all = store.LoadAll();
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 2);
    CHECK(all->at("openai").api_key == "sk-openai-secret-2");
    CHECK(all->at("local_gw").api_key == "gw-token-abc");

    // Remove existing vs absent providers.
    const auto rm_missing = store.Remove("nonexistent");
    REQUIRE(rm_missing.has_value());
    CHECK_FALSE(*rm_missing);

    const auto rm_openai = store.Remove("openai");
    REQUIRE(rm_openai.has_value());
    CHECK(*rm_openai);
    CHECK_FALSE(*store.Has("openai"));
    CHECK(*store.Has("local_gw"));

    // File remains 0600 with no leftover temporary files after rewrite.
    REQUIRE(::lstat(store.path().c_str(), &file_st) == 0);
    CHECK((file_st.st_mode & 0777) == 0600);
    CheckDirectoryHasPersistedFileWithoutTempArtifacts(data_dir, store.path());

    // Removing last provider leaves valid empty store.
    const auto rm_last = store.Remove("local_gw");
    REQUIRE(rm_last.has_value());
    CHECK(*rm_last);
    const auto empty_all = store.LoadAll();
    REQUIRE(empty_all.has_value());
    CHECK(empty_all->empty());
  }

  SUBCASE("rejects empty directory, provider name, or credential value") {
    const pike::config::ProviderCredentialStore empty_store{""};
    const auto bad_dir = empty_store.Set("openai", "sk-1");
    CHECK_FALSE(bad_dir.has_value());
    CHECK(bad_dir.error().code == pike::ErrorCode::kInvalidArgument);

    const auto bad_name = store.Set("", "sk-1");
    CHECK_FALSE(bad_name.has_value());
    CHECK(bad_name.error().code == pike::ErrorCode::kInvalidArgument);

    const auto bad_key = store.Set("openai", "");
    CHECK_FALSE(bad_key.has_value());
    CHECK(bad_key.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE(
    "Provider Credential Store fails closed on unsafe permissions, symlinks, "
    "non-regular files, and malformed JSON") {
  TempDir tmp;
  const std::string data_dir = tmp.Path() + "/data";
  const pike::config::ProviderCredentialStore store{data_dir};
  const std::string expected_chmod = "chmod 600 " + store.path();

  SUBCASE("rejects any mode with group/world bits set and suggests chmod 600") {
    REQUIRE(store.Set("anthropic", "sk-ant-secret").has_value());

    for (const mode_t bad_mode : {mode_t{0644}, mode_t{0640}, mode_t{0604},
                                  mode_t{0660}, mode_t{0601}}) {
      REQUIRE(::chmod(store.path().c_str(), bad_mode) == 0);

      const auto loaded = store.LoadAll();
      REQUIRE_FALSE(loaded.has_value());
      CHECK(loaded.error().code == pike::ErrorCode::kPermissionDenied);
      CHECK(loaded.error().message.find(expected_chmod) != std::string::npos);

      const auto got = store.Get("anthropic");
      REQUIRE_FALSE(got.has_value());
      CHECK(got.error().code == pike::ErrorCode::kPermissionDenied);
      CHECK(got.error().message.find(expected_chmod) != std::string::npos);

      const auto has = store.Has("anthropic");
      REQUIRE_FALSE(has.has_value());
      CHECK(has.error().code == pike::ErrorCode::kPermissionDenied);

      const auto set_res = store.Set("openai", "sk-new");
      REQUIRE_FALSE(set_res.has_value());
      CHECK(set_res.error().code == pike::ErrorCode::kPermissionDenied);
      CHECK(set_res.error().message.find(expected_chmod) != std::string::npos);

      const auto rm_res = store.Remove("anthropic");
      REQUIRE_FALSE(rm_res.has_value());
      CHECK(rm_res.error().code == pike::ErrorCode::kPermissionDenied);
      CHECK(rm_res.error().message.find(expected_chmod) != std::string::npos);
    }

    // Restoring 0600 immediately makes the store readable again.
    REQUIRE(::chmod(store.path().c_str(), 0600) == 0);
    const auto recovered = store.Get("anthropic");
    REQUIRE(recovered.has_value());
    REQUIRE(recovered->has_value());
    CHECK((*recovered)->api_key == "sk-ant-secret");
  }

  SUBCASE(
      "rejects symlink pointing to a 0600 target file and dangling symlinks") {
    std::error_code ec;
    fs::create_directories(fs::path{data_dir}, ec);
    REQUIRE(!ec);

    // Valid 0600 regular file outside store path.
    const std::string target_path = tmp.Path() + "/real-creds.json";
    const int fd =
        ::open(target_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(fd >= 0);
    const std::string payload =
        R"({"version":1,"providers":{"openai":{"api_key":"sk-linked","updated_at_unix_sec":1}}})";
    REQUIRE(::write(fd, payload.data(), payload.size()) ==
            static_cast<ssize_t>(payload.size()));
    REQUIRE(::close(fd) == 0);
    REQUIRE(::chmod(target_path.c_str(), 0600) == 0);

    REQUIRE(::symlink(target_path.c_str(), store.path().c_str()) == 0);

    const auto loaded = store.LoadAll();
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(loaded.error().message.find(expected_chmod) != std::string::npos);

    const auto set_res = store.Set("openai", "sk-overwrite");
    REQUIRE_FALSE(set_res.has_value());
    CHECK(set_res.error().code == pike::ErrorCode::kPermissionDenied);

    const auto rm_res = store.Remove("openai");
    REQUIRE_FALSE(rm_res.has_value());
    CHECK(rm_res.error().code == pike::ErrorCode::kPermissionDenied);

    // Dangling symlink must also fail closed and never create target.
    REQUIRE(::unlink(store.path().c_str()) == 0);
    const std::string dangling_target = tmp.Path() + "/does-not-exist.json";
    REQUIRE(::symlink(dangling_target.c_str(), store.path().c_str()) == 0);

    const auto dangling_load = store.LoadAll();
    REQUIRE_FALSE(dangling_load.has_value());
    CHECK(dangling_load.error().code == pike::ErrorCode::kPermissionDenied);

    const auto dangling_set = store.Set("openai", "sk-nope");
    REQUIRE_FALSE(dangling_set.has_value());
    CHECK(dangling_set.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK_FALSE(fs::exists(fs::path{dangling_target}, ec));
  }

  SUBCASE("rejects non-regular file at credential store path") {
    std::error_code ec;
    fs::create_directories(fs::path{store.path()}, ec);
    REQUIRE(!ec);
    REQUIRE(::chmod(store.path().c_str(), 0700) == 0);

    const auto loaded = store.LoadAll();
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code == pike::ErrorCode::kPermissionDenied);

    const auto set_res = store.Set("openai", "sk-1");
    REQUIRE_FALSE(set_res.has_value());
    CHECK(set_res.error().code == pike::ErrorCode::kPermissionDenied);
  }

  SUBCASE("rejects malformed JSON in a 0600 store file") {
    std::error_code ec;
    fs::create_directories(fs::path{data_dir}, ec);
    REQUIRE(!ec);
    const int fd =
        ::open(store.path().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(fd >= 0);
    const std::string broken = "{ broken json";
    REQUIRE(::write(fd, broken.data(), broken.size()) ==
            static_cast<ssize_t>(broken.size()));
    REQUIRE(::close(fd) == 0);
    REQUIRE(::chmod(store.path().c_str(), 0600) == 0);

    const auto loaded = store.LoadAll();
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code == pike::ErrorCode::kParseError);
  }

  SUBCASE(
      "enforces advisory lock contention and schema validation on 0600 store "
      "files") {
    REQUIRE(store.Set("openai", "sk-locked").has_value());

    // Holding an exclusive advisory lock must fail closed with kBusy without
    // corrupting the 0600 credential file.
    {
      auto lock = pike::AdvisoryFileLock::Acquire(store.path() + ".lock",
                                                  {.exclusive = true,
                                                   .no_follow = true,
                                                   .enforce_mode_0600 = true,
                                                   .label = "test lock"});
      REQUIRE(lock.has_value());

      const auto contended_load = store.LoadAll();
      REQUIRE_FALSE(contended_load.has_value());
      CHECK(contended_load.error().code == pike::ErrorCode::kBusy);

      const auto contended_set = store.Set("openai", "sk-new");
      REQUIRE_FALSE(contended_set.has_value());
      CHECK(contended_set.error().code == pike::ErrorCode::kBusy);

      const auto contended_rm = store.Remove("openai");
      REQUIRE_FALSE(contended_rm.has_value());
      CHECK(contended_rm.error().code == pike::ErrorCode::kBusy);
    }

    const auto intact = store.Get("openai");
    REQUIRE(intact.has_value());
    REQUIRE(intact->has_value());
    CHECK((*intact)->api_key == "sk-locked");

    // Invalid schema field types fail with kParseError.
    auto write_0600 = [&](const std::string& content) {
      const int fd =
          ::open(store.path().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      REQUIRE(fd >= 0);
      REQUIRE(::write(fd, content.data(), content.size()) ==
              static_cast<ssize_t>(content.size()));
      REQUIRE(::close(fd) == 0);
      REQUIRE(::chmod(store.path().c_str(), 0600) == 0);
    };

    write_0600(R"({"version": "bad", "providers": {}})");
    CHECK(store.LoadAll().error().code == pike::ErrorCode::kParseError);

    write_0600(R"({"version": 1, "providers": {"openai": {"api_key": 123}}})");
    CHECK(store.LoadAll().error().code == pike::ErrorCode::kParseError);

    // Whitespace-only 0600 file loads as empty map.
    write_0600("   \n\t  ");
    const auto empty_ok = store.LoadAll();
    REQUIRE(empty_ok.has_value());
    CHECK(empty_ok->empty());
  }
}

TEST_CASE("Provider Credential Store persists snake_case wire format") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());

  const pike::config::ProviderCredentialStore store{tmp.Path()};
  REQUIRE(store.Set("local_gateway", "sk-test-token").has_value());

  pike::test::AssertJsonSnakeCase("provider-credentials.json",
                                  pike::test::ReadFile(store.path()));
}
