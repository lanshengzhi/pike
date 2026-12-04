#include "pike/config/ProviderCredentialStore.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"
#include "pike/support/FileLock.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pike::config {
namespace {

constexpr std::string_view kStoreLabel = "provider credential store";

std::int64_t NowUnixSeconds() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

pike::Result<pike::AdvisoryFileLock> AcquireCredentialLock(
    const std::string& store_path, bool exclusive) {
  return pike::AdvisoryFileLock::Acquire(
      store_path + ".lock", {.exclusive = exclusive,
                             .no_follow = true,
                             .enforce_mode_0600 = true,
                             .label = "provider credential store lock"});
}

pike::Result<std::map<std::string, ProviderCredential>> ReadStoreUnlocked(
    const std::string& path) {
  auto content = pike::ReadSecureRegularFile(path, kStoreLabel);
  if (!content.has_value()) {
    if (content.error().code == pike::ErrorCode::kNotFound) {
      return std::map<std::string, ProviderCredential>{};
    }
    return std::unexpected(std::move(content).error());
  }

  const std::string stripped = StripUtf8Bom(*content);
  if (detail::TrimAscii(stripped).empty()) {
    return std::map<std::string, ProviderCredential>{};
  }

  const auto doc = pike::json::ParseDoc(stripped);
  if (!doc.has_value()) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "malformed provider credential store '" + path +
                          "': " + doc.error().message);
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "malformed provider credential store '" + path +
                          "': expected a JSON object");
  }
  if (const pike::json::View ver = root.Find("version")) {
    const auto num = ver.AsUint64();
    if (!num.has_value() ||
        *num > static_cast<std::uint64_t>(
                   std::numeric_limits<std::uint32_t>::max())) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "malformed provider credential store '" + path +
                            "': 'version' must be a uint32");
    }
  }
  std::map<std::string, ProviderCredential> providers;
  if (const pike::json::View providers_view = root.Find("providers")) {
    if (!providers_view.IsObject()) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "malformed provider credential store '" + path +
                            "': 'providers' must be a JSON object");
    }
    for (auto it = providers_view.ObjectIter(); it.Next();) {
      const std::string provider_name{it.Key()};
      const pike::json::View entry_view = it.Value();
      if (!entry_view.IsObject()) {
        return pike::Fail(pike::ErrorCode::kParseError,
                          "malformed provider credential store '" + path +
                              "': provider '" + provider_name +
                              "' must be a JSON object");
      }
      ProviderCredential cred{};
      if (const pike::json::View key_view = entry_view.Find("api_key")) {
        const auto s = key_view.AsString();
        if (!s.has_value()) {
          return pike::Fail(pike::ErrorCode::kParseError,
                            "malformed provider credential store '" + path +
                                "': 'api_key' must be a string");
        }
        cred.api_key = std::string{*s};
      }
      if (const pike::json::View ts_view =
              entry_view.Find("updated_at_unix_sec")) {
        const auto n = ts_view.AsInt64();
        if (!n.has_value()) {
          return pike::Fail(pike::ErrorCode::kParseError,
                            "malformed provider credential store '" + path +
                                "': 'updated_at_unix_sec' must be an integer");
        }
        cred.updated_at_unix_sec = *n;
      }
      providers.insert_or_assign(provider_name, std::move(cred));
    }
  }
  return providers;
}

pike::Status WriteStoreAtomicUnlocked(
    const std::string& path,
    const std::map<std::string, ProviderCredential>& providers) {
  pike::json::Writer writer;
  writer.BeginObject();
  writer.Field("version", std::uint32_t{1});
  writer.BeginObject("providers");
  for (const auto& [name, cred] : providers) {
    writer.BeginObject(name);
    writer.Field("api_key", cred.api_key);
    writer.Field("updated_at_unix_sec", cred.updated_at_unix_sec);
    writer.EndObject();
  }
  writer.EndObject();
  writer.EndObject();
  std::string json = writer.FinishPretty();
  if (json.empty()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to encode provider credential store");
  }
  json.push_back('\n');
  return pike::WriteFileAtomically(path, json,
                                   {.mode = 0600,
                                    .enforce_mode = true,
                                    .fsync = true,
                                    .label = kStoreLabel});
}

}  // namespace

ProviderCredentialStore::ProviderCredentialStore(std::string_view data_dir)
    : credentials_path_(data_dir.empty() ? std::string{}
                                         : ProviderCredentialsPath(data_dir)) {}

pike::Result<std::map<std::string, ProviderCredential>>
ProviderCredentialStore::LoadAll() const {
  if (credentials_path_.empty()) {
    return std::map<std::string, ProviderCredential>{};
  }

  // Fast path & fail-closed pre-check before touching the lock file: avoid
  // creating directories or `.lock` files when the store does not exist yet or
  // fails security validation.
  if (const pike::Status check =
          pike::VerifySecureRegularFile(credentials_path_, kStoreLabel);
      !check.has_value()) {
    if (check.error().code == pike::ErrorCode::kNotFound) {
      return std::map<std::string, ProviderCredential>{};
    }
    return std::unexpected(check.error());
  }

  auto lock = AcquireCredentialLock(credentials_path_, /*exclusive=*/false);
  if (!lock.has_value()) {
    // Propagate contention (`kBusy`) and security errors; tolerate read-only
    // directories where `.lock` cannot be created only if the store itself is
    // readable.
    if (lock.error().code == pike::ErrorCode::kBusy ||
        lock.error().code == pike::ErrorCode::kPermissionDenied) {
      return std::unexpected(std::move(lock).error());
    }
  }
  return ReadStoreUnlocked(credentials_path_);
}

pike::Result<std::optional<ProviderCredential>> ProviderCredentialStore::Get(
    std::string_view provider_name) const {
  PIKE_ASSIGN_OR_RETURN(const auto all, LoadAll());
  if (provider_name.empty()) {
    return std::optional<ProviderCredential>{std::nullopt};
  }
  const auto it = all.find(std::string{provider_name});
  if (it == all.end()) {
    return std::optional<ProviderCredential>{std::nullopt};
  }
  return std::optional<ProviderCredential>{it->second};
}

pike::Result<bool> ProviderCredentialStore::Has(
    std::string_view provider_name) const {
  PIKE_ASSIGN_OR_RETURN(const auto cred, Get(provider_name));
  return cred.has_value() && !cred->api_key.empty();
}

pike::Status ProviderCredentialStore::Set(std::string_view provider_name,
                                          std::string_view api_key) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credentials: data_dir is empty");
  }
  if (provider_name.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot write provider credential: provider_name is empty");
  }
  if (api_key.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credential: api_key is empty");
  }

  PIKE_TRY(pike::MakeDirectories(pike::DirectoryOfPath(credentials_path_), 0700,
                                 /*enforce_mode=*/true,
                                 "credential directory"));
  PIKE_ASSIGN_OR_RETURN(
      const auto lock,
      AcquireCredentialLock(credentials_path_, /*exclusive=*/true));
  (void)lock;

  PIKE_ASSIGN_OR_RETURN(auto providers, ReadStoreUnlocked(credentials_path_));
  providers[std::string{provider_name}] = ProviderCredential{
      .api_key = std::string{api_key},
      .updated_at_unix_sec = NowUnixSeconds(),
  };
  return WriteStoreAtomicUnlocked(credentials_path_, providers);
}

pike::Result<bool> ProviderCredentialStore::Remove(
    std::string_view provider_name) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot remove provider credential: data_dir is empty");
  }
  if (provider_name.empty()) {
    return false;
  }

  if (const pike::Status check =
          pike::VerifySecureRegularFile(credentials_path_, kStoreLabel);
      !check.has_value()) {
    if (check.error().code == pike::ErrorCode::kNotFound) {
      return false;
    }
    return std::unexpected(check.error());
  }

  PIKE_ASSIGN_OR_RETURN(
      const auto lock,
      AcquireCredentialLock(credentials_path_, /*exclusive=*/true));
  (void)lock;

  PIKE_ASSIGN_OR_RETURN(auto providers, ReadStoreUnlocked(credentials_path_));
  if (providers.erase(std::string{provider_name}) == 0) {
    return false;
  }
  PIKE_TRY(WriteStoreAtomicUnlocked(credentials_path_, providers));
  return true;
}

}  // namespace pike::config
