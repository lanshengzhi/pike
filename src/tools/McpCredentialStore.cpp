#include "McpCredentialStore.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

// Wire shape for the 0600 credential store. Named (not anonymous): glaze's
// reflection instantiates cross-TU templates over this type, which requires
// linkage.
namespace mcp_oauth_wire {

constexpr glz::opts kStoreReadOpts{.error_on_unknown_keys = false};

struct CredentialStoreWire {
  std::vector<detail::CredentialRecord> credentials{};
};

}  // namespace mcp_oauth_wire

namespace detail {
namespace {

constexpr std::chrono::seconds kRefreshSkew{30};

Result<std::string> ReadWholeFile(const std::string& path) {
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    if (content.error().code == ErrorCode::kNotFound) {
      return std::string{};
    }
    return Fail(ErrorCode::kIoError, "cannot read MCP credential store '" +
                                         path +
                                         "': " + content.error().message);
  }
  return content;
}

}  // namespace

std::int64_t NowUnixMillis() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool IsCredentialExpired(const CredentialRecord& credential,
                         std::int64_t now_unix_ms) noexcept {
  if (credential.expires_at_unix_ms == 0) {
    return false;
  }
  const std::int64_t skew_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(kRefreshSkew)
          .count();
  return credential.expires_at_unix_ms <= now_unix_ms + skew_ms;
}

Result<std::string> ResolveCredentialStorePath(std::string explicit_path) {
  if (!explicit_path.empty()) {
    return explicit_path;
  }
  if (const char* env_path = std::getenv("PIKE_MCP_CREDENTIALS");
      env_path != nullptr && env_path[0] != '\0') {
    return std::string{env_path};
  }
  const auto data_dir = pike::config::DefaultDataDir();
  if (data_dir.has_value()) {
    return pike::config::McpCredentialsPath(*data_dir);
  }
  return Fail(ErrorCode::kNotFound,
              "cannot resolve an MCP credential store path: set "
              "PIKE_MCP_CREDENTIALS, PIKE_DATA_DIR, XDG_DATA_HOME, or HOME");
}

Result<std::vector<CredentialRecord>> ReadCredentialStore(
    const std::string& path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content, ReadWholeFile(path));
  std::vector<CredentialRecord> credentials;
  if (content.empty()) {
    return credentials;
  }
  mcp_oauth_wire::CredentialStoreWire wire;
  if (const auto ec = glz::read<mcp_oauth_wire::kStoreReadOpts>(wire, content);
      ec) {
    return Fail(ErrorCode::kParseError,
                "malformed MCP credential store '" + path +
                    "': " + glz::format_error(ec, content));
  }
  credentials.reserve(wire.credentials.size());
  for (CredentialRecord& entry : wire.credentials) {
    if (entry.server_url.empty()) {
      return Fail(ErrorCode::kParseError,
                  "malformed MCP credential store '" + path +
                      "': entry is missing \"server_url\"");
    }
    if (entry.token_type.empty()) {
      entry.token_type = "Bearer";
    }
    credentials.push_back(std::move(entry));
  }
  return credentials;
}

Status WriteCredentialStore(const std::string& path,
                            const std::vector<CredentialRecord>& credentials) {
  mcp_oauth_wire::CredentialStoreWire wire{.credentials = credentials};
  std::string json;
  if (const auto ec = glz::write_json(wire, json); ec) {
    return Fail(ErrorCode::kInternal,
                "failed to encode MCP credential store: " +
                    glz::format_error(ec, json));
  }

  return pike::WriteFileAtomically(path, json,
                                   {.mode = 0600,
                                    .enforce_mode = true,
                                    .create_parent_dirs = true,
                                    .parent_dir_mode = 0700,
                                    .fsync = true,
                                    .label = "MCP credential store"});
}

Status UpsertCredentialOnDisk(const std::string& path,
                              const CredentialRecord& updated) {
  // Re-read the store before publishing so sibling servers sharing the same
  // credential file never clobber one another's tokens.
  PIKE_ASSIGN_OR_RETURN(std::vector<CredentialRecord> credentials,
                        ReadCredentialStore(path));
  bool replaced = false;
  for (CredentialRecord& existing : credentials) {
    if (existing.server_url == updated.server_url) {
      existing = updated;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    credentials.push_back(updated);
  }
  return WriteCredentialStore(path, credentials);
}

Result<bool> RemoveCredentialFromStore(std::string_view server_url,
                                       std::string explicit_path) {
  PIKE_ASSIGN_OR_RETURN(const std::string path,
                        ResolveCredentialStorePath(std::move(explicit_path)));
  PIKE_ASSIGN_OR_RETURN(std::vector<CredentialRecord> credentials,
                        ReadCredentialStore(path));
  const std::size_t before = credentials.size();
  credentials.erase(std::remove_if(credentials.begin(), credentials.end(),
                                   [server_url](const CredentialRecord& entry) {
                                     return entry.server_url == server_url;
                                   }),
                    credentials.end());
  if (credentials.size() == before) {
    return false;
  }
  PIKE_TRY(WriteCredentialStore(path, credentials));
  return true;
}

Result<bool> HasCredentialInStore(std::string_view server_url,
                                  std::string explicit_path) {
  PIKE_ASSIGN_OR_RETURN(const std::string path,
                        ResolveCredentialStorePath(std::move(explicit_path)));
  PIKE_ASSIGN_OR_RETURN(const std::vector<CredentialRecord> credentials,
                        ReadCredentialStore(path));
  return std::any_of(credentials.begin(), credentials.end(),
                     [server_url](const CredentialRecord& entry) {
                       return entry.server_url == server_url &&
                              !entry.access_token.empty();
                     });
}

}  // namespace detail
}  // namespace pike::tools
