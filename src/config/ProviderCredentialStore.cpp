#include "pike/config/ProviderCredentialStore.hpp"

#include "LockedJsonStore.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/JsonCodec.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace pike::config {
namespace {

struct CredentialStoreDocument {
  std::uint32_t version{1};
  std::map<std::string, ProviderCredential> providers{};
};

constexpr detail::LockedJsonStoreOptions kCredentialStoreOptions{
    .label = "provider credential store",
    .lock_label = "provider credential store lock",
    .dir_label = "credential directory",
    .secure_mode_0600 = true,
    .fsync = true,
    .allow_empty_file = true,
    .tolerate_readonly_read_lock = true,
};

std::int64_t NowUnixSeconds() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace
}  // namespace pike::config

namespace pike::json {

template <>
struct JsonStruct<pike::config::ProviderCredential> {
  static constexpr auto Fields() noexcept {
    using T = pike::config::ProviderCredential;
    return std::tuple{
        Field("api_key", &T::api_key),
        Field("updated_at_unix_sec", &T::updated_at_unix_sec),
    };
  }
};

template <>
struct JsonStruct<pike::config::CredentialStoreDocument> {
  static constexpr auto Fields() noexcept {
    using T = pike::config::CredentialStoreDocument;
    return std::tuple{
        Field("version", &T::version),
        Field("providers", &T::providers),
    };
  }
};

}  // namespace pike::json

namespace pike::config {
namespace {

using CredentialMap = std::map<std::string, ProviderCredential>;

pike::Result<CredentialMap> DecodeCredentials(const std::string& path,
                                              pike::json::View root) {
  CredentialStoreDocument doc{};
  const pike::Status st = pike::json::FromJson(
      root, doc, {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore});
  if (!st.has_value()) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "malformed provider credential store '" + path +
                          "': " + st.error().message);
  }
  return std::move(doc.providers);
}

std::string EncodeCredentials(const CredentialMap& providers) {
  return pike::json::ToPrettyJsonString(CredentialStoreDocument{
      .version = 1,
      .providers = providers,
  });
}

detail::LockedJsonFileStore OpenStore(const std::string& path) {
  return detail::LockedJsonFileStore{path, kCredentialStoreOptions};
}

}  // namespace

ProviderCredentialStore::ProviderCredentialStore(std::string_view data_dir)
    : credentials_path_(data_dir.empty() ? std::string{}
                                         : ProviderCredentialsPath(data_dir)) {}

pike::Result<CredentialMap> ProviderCredentialStore::LoadAll() const {
  return OpenStore(credentials_path_)
      .Read(CredentialMap{}, [this](pike::json::View root) {
        return DecodeCredentials(credentials_path_, root);
      });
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

  PIKE_ASSIGN_OR_RETURN(
      const bool updated,
      OpenStore(credentials_path_)
          .Update(
              CredentialMap{}, /*skip_if_missing=*/false,
              [this](pike::json::View root) {
                return DecodeCredentials(credentials_path_, root);
              },
              EncodeCredentials,
              [&](CredentialMap& providers) -> pike::Result<bool> {
                providers[std::string{provider_name}] = ProviderCredential{
                    .api_key = std::string{api_key},
                    .updated_at_unix_sec = NowUnixSeconds(),
                };
                return true;
              }));
  (void)updated;
  return pike::Ok();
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

  return OpenStore(credentials_path_)
      .Update(
          CredentialMap{}, /*skip_if_missing=*/true,
          [this](pike::json::View root) {
            return DecodeCredentials(credentials_path_, root);
          },
          EncodeCredentials,
          [&](CredentialMap& providers) -> pike::Result<bool> {
            return providers.erase(std::string{provider_name}) > 0;
          });
}

}  // namespace pike::config
