#include "McpCredentialStore.hpp"

#include "pike/config/AgentPaths.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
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

std::string DirectoryOf(const std::string& path) {
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) {
    return ".";
  }
  if (slash == 0) {
    return "/";
  }
  return path.substr(0, slash);
}

Status MakeDirectories0700(const std::string& path) {
  if (path.empty() || path == ".") {
    return Ok();
  }
  std::string prefix;
  std::size_t start = 0;
  if (path.front() == '/') {
    prefix = "/";
    start = 1;
  }
  while (start <= path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::string component = path.substr(
        start, slash == std::string::npos ? std::string::npos : slash - start);
    if (!component.empty()) {
      if (!prefix.empty() && prefix.back() != '/') {
        prefix.push_back('/');
      }
      prefix += component;
      if (::mkdir(prefix.c_str(), 0700) != 0 && errno != EEXIST) {
        return Fail(ErrorCode::kIoError,
                    "cannot create credential directory '" + prefix +
                        "': " + std::string{std::strerror(errno)});
      }
      struct stat info{};
      if (::stat(prefix.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        return Fail(ErrorCode::kIoError, "credential path component '" +
                                             prefix + "' is not a directory");
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }
  return Ok();
}

Result<std::string> ReadWholeFile(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    if (errno == ENOENT) {
      return std::string{};
    }
    return Fail(ErrorCode::kIoError,
                "cannot open MCP credential store '" + path +
                    "': " + std::string{std::strerror(errno)});
  }
  std::string content;
  char buffer[8192];
  while (const std::size_t n = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, n);
    if (n < sizeof(buffer)) {
      break;
    }
  }
  const bool read_error = std::ferror(file) != 0;
  std::fclose(file);
  if (read_error) {
    return Fail(ErrorCode::kIoError,
                "cannot read MCP credential store '" + path + "'");
  }
  return content;
}

Status WriteAll(int fd, std::string_view bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return Fail(ErrorCode::kIoError, "cannot write MCP credential store: " +
                                         std::string{std::strerror(errno)});
  }
  return Ok();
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

  PIKE_TRY(MakeDirectories0700(DirectoryOf(path)));

  const std::string temp_path = path + ".tmp";
  const int fd =
      ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError,
                "cannot open MCP credential store '" + temp_path +
                    "': " + std::string{std::strerror(errno)});
  }
  if (::fchmod(fd, 0600) != 0) {
    const int saved = errno;
    ::close(fd);
    ::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError, "cannot set MCP credential store mode: " +
                                         std::string{std::strerror(saved)});
  }
  const Status written = WriteAll(fd, json);
  if (!written.has_value()) {
    ::close(fd);
    ::unlink(temp_path.c_str());
    return written;
  }
  if (::fsync(fd) != 0) {
    const int saved = errno;
    ::close(fd);
    ::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError, "cannot flush MCP credential store: " +
                                         std::string{std::strerror(saved)});
  }
  ::close(fd);
  if (::rename(temp_path.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    ::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError,
                "cannot publish MCP credential store '" + path +
                    "': " + std::string{std::strerror(saved)});
  }
  return Ok();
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
