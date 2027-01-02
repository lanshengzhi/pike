#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileLock.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pike::config {

// Single snake_case Wire Struct for one entry in `provider-credentials.json`.
// Preserves backwards compatibility with legacy API-key-only entries
// (`{ "api_key": "...", "updated_at_unix_sec": ... }`, where `auth_type` is
// empty or `"api_key"`).
struct ProviderCredential {
  std::string auth_type{};  // "" / "api_key" | "oauth"
  std::string api_key{};
  std::string access_token{};
  std::string refresh_token{};
  std::int64_t expires_at_unix_sec{0};
  std::string token_endpoint{};
  std::string client_id{};
  std::string scope{};
  std::string account_id{};
  bool is_subscription{false};
  std::int64_t updated_at_unix_sec{0};

  [[nodiscard]] bool IsOAuth() const noexcept { return auth_type == "oauth"; }

  [[nodiscard]] bool HasToken() const noexcept {
    return IsOAuth() ? !access_token.empty() : !api_key.empty();
  }

  [[nodiscard]] bool NeedsRefresh(std::int64_t now_unix_sec,
                                  std::int64_t skew_sec = 300) const noexcept {
    return IsOAuth() && !refresh_token.empty() && !token_endpoint.empty() &&
           expires_at_unix_sec > 0 &&
           (expires_at_unix_sec - now_unix_sec) < skew_sec;
  }

  bool operator==(const ProviderCredential&) const = default;
};

// Exclusive `flock`-guarded view over `provider-credentials.json` for atomic
// read-modify-write and async OAuth token refresh + rotation across concurrent
// processes.
class LockedCredentialStore {
 public:
  LockedCredentialStore() noexcept = default;
  ~LockedCredentialStore() noexcept = default;

  LockedCredentialStore(const LockedCredentialStore&) = delete;
  LockedCredentialStore& operator=(const LockedCredentialStore&) = delete;
  LockedCredentialStore(LockedCredentialStore&&) noexcept = default;
  LockedCredentialStore& operator=(LockedCredentialStore&&) noexcept = default;

  [[nodiscard]] pike::Result<std::map<std::string, ProviderCredential>>
  LoadAll() const;

  [[nodiscard]] pike::Result<std::optional<ProviderCredential>> Get(
      std::string_view provider_name) const;

  [[nodiscard]] pike::Status SetCredential(std::string_view provider_name,
                                           ProviderCredential credential) const;

  void Release() noexcept { lock_.Release(); }

 private:
  friend class ProviderCredentialStore;
  LockedCredentialStore(std::string credentials_path,
                        pike::AdvisoryFileLock lock) noexcept
      : credentials_path_(std::move(credentials_path)),
        lock_(std::move(lock)) {}

  std::string credentials_path_{};
  pike::AdvisoryFileLock lock_{};
};

// Private mode-0600 Provider Credential Store persisted at
// `<data_dir>/provider-credentials.json`.
//
// - Creates missing parent directories with mode 0700 and writes the store via
//   `flock` + atomic `0600` temp-file rename (`O_EXCL | O_NOFOLLOW`).
// - Fails closed with `kPermissionDenied` (including the exact
//   `chmod 600 <path>` recovery command) if the credential file is a symlink,
//   not a regular file, or has any group/world permission bits (`mode & 077`).
class ProviderCredentialStore {
 public:
  using MutateCredentialFn =
      std::function<pike::Result<std::optional<ProviderCredential>>(
          const std::optional<ProviderCredential>&)>;
  using RefreshOAuthFn = std::function<pike::Result<ProviderCredential>(
      const ProviderCredential&)>;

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

  // Returns true when `provider_name` has a non-empty stored API key or OAuth
  // access token.
  [[nodiscard]] pike::Result<bool> Has(std::string_view provider_name) const;

  // Atomically stores or replaces the API key for `provider_name`. Rejects
  // empty `data_dir`, `provider_name`, or `api_key` with `kInvalidArgument`.
  [[nodiscard]] pike::Status Set(std::string_view provider_name,
                                 std::string_view api_key) const;

  // Atomically stores or replaces an OAuth credential for `provider_name`.
  // Rejects empty `data_dir`, `provider_name`, or `credential.access_token`
  // with `kInvalidArgument`.
  [[nodiscard]] pike::Status SetOAuth(std::string_view provider_name,
                                      ProviderCredential credential) const;

  // Acquires an exclusive non-blocking `flock` on the store lockfile and
  // validates fail-closed mode-0600 invariants on the credential file.
  [[nodiscard]] pike::Result<LockedCredentialStore> AcquireExclusiveLock()
      const;

  // Atomically reads the latest credential for `provider_name` under an
  // exclusive `flock`, invokes `mutate`, and persists the returned credential
  // when engaged. Returns the post-operation credential.
  [[nodiscard]] pike::Result<std::optional<ProviderCredential>>
  UpdateCredential(std::string_view provider_name,
                   const MutateCredentialFn& mutate) const;

  // Double-checked atomic OAuth refresh under exclusive `flock`: re-reads the
  // latest credential from disk, skips `refresh_fn` if another process already
  // rotated it beyond `min_validity_sec`, otherwise invokes `refresh_fn` and
  // atomically persists the rotated credential.
  [[nodiscard]] pike::Result<ProviderCredential> RefreshWithLock(
      std::string_view provider_name, std::int64_t now_unix_sec,
      std::int64_t min_validity_sec, const RefreshOAuthFn& refresh_fn) const;

  // Atomically removes the stored credential for `provider_name`. Returns
  // `true` when an entry was removed, `false` when `provider_name` was absent
  // or the file did not exist yet.
  [[nodiscard]] pike::Result<bool> Remove(std::string_view provider_name) const;

 private:
  std::string credentials_path_{};
};

// Check template references without reading values or running commands.
[[nodiscard]] bool ConfigValueReferencesEnv(std::string_view raw_value,
                                            std::string_view name);

// Resolves a provider secret or header config value synchronously:
// - Non-command values interpolate `$VAR` / `${VAR}` from the environment
//   (returning `std::nullopt` if any referenced variable is unset or empty),
//   with `$$` escaping literal `$` and `$!` escaping literal `!`.
// - Values starting with `!` consult the per-process command cache without
//   blocking (use `ResolveConfigValueAsync` on an `EventLoop` to evaluate
//   uncached `!command` entries with a bounded 10-second timeout).
// - Plain literals are returned unchanged.
[[nodiscard]] std::optional<std::string> ResolveConfigValue(
    std::string_view raw_value);

// Asynchronously resolves a provider secret or header config value on `loop`:
// - Values starting with `!` run `/bin/sh -c <command>` via `ProcDriver` with
//   a bounded 10-second timeout, trim stdout, and cache results per process.
// - Non-command values delegate to `ResolveConfigValue`.
[[nodiscard]] pike::Task<std::optional<std::string>> ResolveConfigValueAsync(
    pike::EventLoop& loop, std::string raw_value, pike::CancelToken token = {});

// Returns whether a `!command` value has already been evaluated in the
// process-wide cache (if cached, `cached_out` receives its resolved value or
// `std::nullopt` when the command failed).
[[nodiscard]] bool LookupCachedConfigCommand(
    std::string_view raw_value, std::optional<std::string>& cached_out);

// Resolves all values in `headers` using `ResolveConfigValue`, dropping any
// entries that fail to resolve or resolve to an empty string.
[[nodiscard]] std::map<std::string, std::string> ResolveConfigHeaders(
    const std::map<std::string, std::string>& headers);

// Clears the process-wide cache for `!command` config value evaluations.
void ClearConfigValueCache() noexcept;

}  // namespace pike::config
