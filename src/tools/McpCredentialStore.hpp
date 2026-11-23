#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::detail {

struct CredentialRecord {
  std::string server_url{};
  std::string access_token{};
  std::string refresh_token{};
  std::string token_type{"Bearer"};
  std::string scope{};
  std::int64_t expires_at_unix_ms{0};
  std::string client_id{};
};

[[nodiscard]] std::int64_t NowUnixMillis() noexcept;

[[nodiscard]] bool IsCredentialExpired(const CredentialRecord& credential,
                                       std::int64_t now_unix_ms) noexcept;

[[nodiscard]] Result<std::string> ResolveCredentialStorePath(
    std::string explicit_path);

[[nodiscard]] Result<std::vector<CredentialRecord>> ReadCredentialStore(
    const std::string& path);

[[nodiscard]] Status WriteCredentialStore(
    const std::string& path, const std::vector<CredentialRecord>& credentials);

[[nodiscard]] Status UpsertCredentialOnDisk(const std::string& path,
                                            const CredentialRecord& updated);

[[nodiscard]] Result<bool> RemoveCredentialFromStore(
    std::string_view server_url, std::string explicit_path);

[[nodiscard]] Result<bool> HasCredentialInStore(std::string_view server_url,
                                                std::string explicit_path);

}  // namespace pike::tools::detail
