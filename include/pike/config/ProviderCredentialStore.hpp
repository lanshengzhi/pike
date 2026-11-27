#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace pike::config {

// Single snake_case Wire Struct for one entry in `provider-credentials.json`
// (ADR-0008).
struct ProviderCredential {
  std::string api_key{};
  std::int64_t updated_at_unix_sec{0};

  bool operator==(const ProviderCredential&) const = default;
};

// Private mode-0600 Provider Credential Store persisted at
// `<data_dir>/provider-credentials.json` (ADR-0008).
//
// - Creates missing parent directories with mode 0700 and writes the store via
//   `flock` + atomic `0600` temp-file rename (`O_EXCL | O_NOFOLLOW`).
// - Fails closed with `kPermissionDenied` (including the exact
//   `chmod 600 <path>` recovery command) if the credential file is a symlink,
//   not a regular file, or has any group/world permission bits (`mode & 077`).
class ProviderCredentialStore {
 public:
  explicit ProviderCredentialStore(std::string_view data_dir);

  [[nodiscard]] const std::string& path() const noexcept {
    return credentials_path_;
  }

  // Loads all stored provider credentials. Returns an empty map when the store
  // file does not exist yet or `data_dir` is empty.
  [[nodiscard]] pike::Result<std::map<std::string, ProviderCredential>>
  LoadAll() const;

  // Returns the stored credential for `provider_name`, or `std::nullopt` when
  // absent. Applies the same fail-closed validation as `LoadAll()`.
  [[nodiscard]] pike::Result<std::optional<ProviderCredential>> Get(
      std::string_view provider_name) const;

  // Returns true when `provider_name` has a non-empty stored API key.
  [[nodiscard]] pike::Result<bool> Has(std::string_view provider_name) const;

  // Atomically stores or replaces the API key for `provider_name`. Rejects
  // empty `data_dir`, `provider_name`, or `api_key` with `kInvalidArgument`.
  [[nodiscard]] pike::Status Set(std::string_view provider_name,
                                 std::string_view api_key) const;

  // Atomically removes the stored credential for `provider_name`. Returns
  // `true` when an entry was removed, `false` when `provider_name` was absent
  // or the file did not exist yet.
  [[nodiscard]] pike::Result<bool> Remove(std::string_view provider_name) const;

 private:
  std::string credentials_path_{};
};

}  // namespace pike::config
