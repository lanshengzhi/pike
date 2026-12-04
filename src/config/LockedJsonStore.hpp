#pragma once

#include "ConfigUtil.hpp"
#include "pike/config/Frontmatter.hpp"
#include "pike/support/FileLock.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <utility>

namespace pike::config::detail {

struct LockedJsonStoreOptions {
  std::string_view label{"json store"};
  std::string_view lock_label{"json store lock"};
  std::string_view dir_label{"store directory"};
  bool secure_mode_0600{false};
  bool fsync{false};
  bool allow_empty_file{false};
  bool map_busy_to_io_error{false};
  bool tolerate_readonly_read_lock{false};
};

// Shared advisory-locked atomic JSON file store used by ProjectTrustStore and
// ProviderCredentialStore (preserving strict 0600/0700 permissions and
// fail-closed symlink/mode verification when `secure_mode_0600` is enabled).
class LockedJsonFileStore {
 public:
  LockedJsonFileStore(std::string path, LockedJsonStoreOptions opts)
      : path_(std::move(path)), opts_(opts) {}

  [[nodiscard]] const std::string& path() const noexcept { return path_; }

  template <typename T, typename DecodeFn>
  [[nodiscard]] pike::Result<T> Read(T default_value,
                                     const DecodeFn& decode) const {
    PIKE_ASSIGN_OR_RETURN(const bool exists, ProbeTarget());
    if (!exists) {
      return default_value;
    }

    auto lock = AcquireLock(/*exclusive=*/false);
    if (!lock.has_value()) {
      const bool tolerate =
          opts_.tolerate_readonly_read_lock &&
          lock.error().code != pike::ErrorCode::kBusy &&
          lock.error().code != pike::ErrorCode::kPermissionDenied;
      if (!tolerate) {
        return std::unexpected(std::move(lock).error());
      }
    }

    PIKE_ASSIGN_OR_RETURN(const auto doc, ReadDocUnlocked());
    return doc.has_value() ? decode(doc->Root())
                           : pike::Result<T>{std::move(default_value)};
  }

  template <typename T, typename DecodeFn, typename EncodeFn, typename MutateFn>
  [[nodiscard]] pike::Result<bool> Update(T default_value, bool skip_if_missing,
                                          const DecodeFn& decode,
                                          const EncodeFn& encode,
                                          const MutateFn& mutate) const {
    if (opts_.secure_mode_0600 || skip_if_missing) {
      PIKE_ASSIGN_OR_RETURN(const bool exists, ProbeTarget());
      if (skip_if_missing && !exists) {
        return false;
      }
    }

    PIKE_ASSIGN_OR_RETURN(const auto lock, AcquireLock(/*exclusive=*/true));
    (void)lock;

    PIKE_ASSIGN_OR_RETURN(const auto doc, ReadDocUnlocked());
    T state = std::move(default_value);
    if (doc.has_value()) {
      PIKE_ASSIGN_OR_RETURN(state, decode(doc->Root()));
    }
    PIKE_ASSIGN_OR_RETURN(const bool dirty, mutate(state));
    if (!dirty) {
      return false;
    }
    PIKE_TRY(WriteJsonUnlocked(encode(state)));
    return true;
  }

 private:
  // Returns true if target exists (and passes 0600/regular checks when
  // `secure_mode_0600` is enabled), false if absent, or an error on unsafe
  // target.
  [[nodiscard]] pike::Result<bool> ProbeTarget() const {
    if (path_.empty()) {
      return false;
    }
    if (opts_.secure_mode_0600) {
      const pike::Status check =
          pike::VerifySecureRegularFile(path_, opts_.label);
      if (!check.has_value()) {
        if (check.error().code == pike::ErrorCode::kNotFound) {
          return false;
        }
        return std::unexpected(check.error());
      }
      return true;
    }
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path{path_}, ec);
  }

  [[nodiscard]] pike::Result<pike::AdvisoryFileLock> AcquireLock(
      bool exclusive) const {
    if (exclusive || !opts_.secure_mode_0600) {
      const std::string parent = pike::DirectoryOfPath(path_);
      if (!parent.empty() && parent != ".") {
        PIKE_TRY(pike::MakeDirectories(
            parent, opts_.secure_mode_0600 ? mode_t{0700} : mode_t{0755},
            /*enforce_mode=*/opts_.secure_mode_0600, opts_.dir_label));
      }
    }
    auto lock = pike::AdvisoryFileLock::Acquire(
        path_ + ".lock", {.exclusive = exclusive,
                          .no_follow = opts_.secure_mode_0600,
                          .enforce_mode_0600 = opts_.secure_mode_0600,
                          .label = opts_.lock_label});
    if (!lock.has_value() && opts_.map_busy_to_io_error &&
        lock.error().code == pike::ErrorCode::kBusy) {
      return pike::Fail(pike::ErrorCode::kIoError, lock.error().message);
    }
    return lock;
  }

  [[nodiscard]] pike::Result<std::optional<pike::json::Doc>> ReadDocUnlocked()
      const {
    std::string content;
    if (opts_.secure_mode_0600) {
      auto raw = pike::ReadSecureRegularFile(path_, opts_.label);
      if (!raw.has_value()) {
        if (raw.error().code == pike::ErrorCode::kNotFound) {
          return std::optional<pike::json::Doc>{std::nullopt};
        }
        return std::unexpected(std::move(raw).error());
      }
      content = StripUtf8Bom(*raw);
    } else {
      std::error_code ec;
      if (!std::filesystem::exists(std::filesystem::path{path_}, ec)) {
        return std::optional<pike::json::Doc>{std::nullopt};
      }
      std::string read_err;
      auto raw = ReadTextFile(path_, read_err, /*strip_bom=*/true);
      if (!raw.has_value()) {
        return pike::Fail(pike::ErrorCode::kIoError,
                          "failed to read " + std::string{opts_.label} + " " +
                              path_ + ": " + read_err);
      }
      content = std::move(*raw);
    }

    if (opts_.allow_empty_file && TrimAscii(content).empty()) {
      return std::optional<pike::json::Doc>{std::nullopt};
    }
    auto parsed = pike::json::ParseDoc(content);
    if (!parsed.has_value()) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "failed to parse " + std::string{opts_.label} + " '" +
                            path_ + "': " + parsed.error().message);
    }
    return std::optional<pike::json::Doc>{std::move(*parsed)};
  }

  [[nodiscard]] pike::Status WriteJsonUnlocked(std::string json) const {
    if (json.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInternal,
          "failed to serialize " + std::string{opts_.label} + " " + path_);
    }
    json.push_back('\n');
    return pike::WriteFileAtomically(
        path_, json,
        {.mode = opts_.secure_mode_0600 ? mode_t{0600} : mode_t{0644},
         .enforce_mode = opts_.secure_mode_0600,
         .create_parent_dirs = !opts_.secure_mode_0600,
         .fsync = opts_.fsync,
         .label = opts_.label});
  }

  std::string path_{};
  LockedJsonStoreOptions opts_{};
};

}  // namespace pike::config::detail
