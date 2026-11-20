#include "pike/tools/McpCredentials.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tools {

// Credential-store wire shapes. Named (not anonymous): glaze's reflection
// instantiates cross-TU templates over these types, which requires linkage.
namespace mcp_credentials_wire {

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

struct CredentialWire {
  std::string server_url{};
  std::string access_token{};
  std::string refresh_token{};
  std::string token_type{"Bearer"};
  std::string scope{};
  std::int64_t expires_at_unix_ms{0};
  std::string client_id{};
};

struct StoreWire {
  std::vector<CredentialWire> credentials{};
};

}  // namespace mcp_credentials_wire

namespace {

using namespace mcp_credentials_wire;

McpCredential ToCredential(const CredentialWire& wire) {
  McpCredential credential;
  credential.server_url = wire.server_url;
  credential.access_token = wire.access_token;
  credential.refresh_token = wire.refresh_token;
  credential.token_type = wire.token_type.empty() ? "Bearer" : wire.token_type;
  credential.scope = wire.scope;
  credential.expires_at_unix_ms = wire.expires_at_unix_ms;
  credential.client_id = wire.client_id;
  return credential;
}

CredentialWire ToWire(const McpCredential& credential) {
  CredentialWire wire;
  wire.server_url = credential.server_url;
  wire.access_token = credential.access_token;
  wire.refresh_token = credential.refresh_token;
  wire.token_type = credential.token_type;
  wire.scope = credential.scope;
  wire.expires_at_unix_ms = credential.expires_at_unix_ms;
  wire.client_id = credential.client_id;
  return wire;
}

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

// Creates every missing component of `path` with mode 0700.
Status MakeDirectories(const std::string& path) {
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

std::int64_t McpCredentialStore::NowUnixMillis() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool McpCredentialStore::IsExpired(const McpCredential& credential,
                                   std::int64_t now_unix_ms,
                                   std::chrono::seconds skew) noexcept {
  if (credential.expires_at_unix_ms == 0) {
    return false;
  }
  const std::int64_t skew_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(skew).count();
  return credential.expires_at_unix_ms <= now_unix_ms + skew_ms;
}

Result<std::string> DefaultMcpCredentialPath() {
  if (const char* explicit_path = std::getenv("PIKE_MCP_CREDENTIALS");
      explicit_path != nullptr && explicit_path[0] != '\0') {
    return std::string{explicit_path};
  }
  if (const char* state_home = std::getenv("XDG_STATE_HOME");
      state_home != nullptr && state_home[0] != '\0') {
    return std::string{state_home} + "/pike/mcp-credentials.json";
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::string{home} + "/.local/state/pike/mcp-credentials.json";
  }
  return Fail(ErrorCode::kNotFound,
              "cannot resolve an MCP credential store path: set "
              "PIKE_MCP_CREDENTIALS, XDG_STATE_HOME, or HOME");
}

Result<McpCredentialStore> McpCredentialStore::Open(std::string path) {
  if (path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP credential store path must be non-empty");
  }
  auto content = ReadWholeFile(path);
  if (!content.has_value()) {
    return std::unexpected(content.error());
  }
  std::vector<McpCredential> credentials;
  if (!content->empty()) {
    StoreWire wire;
    if (const auto ec = glz::read<kReadOpts>(wire, *content); ec) {
      return Fail(ErrorCode::kParseError,
                  "malformed MCP credential store '" + path +
                      "': " + glz::format_error(ec, *content));
    }
    credentials.reserve(wire.credentials.size());
    for (const CredentialWire& entry : wire.credentials) {
      if (entry.server_url.empty()) {
        return Fail(ErrorCode::kParseError,
                    "malformed MCP credential store '" + path +
                        "': entry is missing \"server_url\"");
      }
      credentials.push_back(ToCredential(entry));
    }
  }
  return McpCredentialStore{std::move(path), std::move(credentials)};
}

Result<McpCredentialStore> McpCredentialStore::OpenDefault() {
  auto path = DefaultMcpCredentialPath();
  if (!path.has_value()) {
    return std::unexpected(path.error());
  }
  return Open(std::move(*path));
}

Result<std::optional<McpCredential>> McpCredentialStore::Load(
    std::string_view server_url) const {
  for (const McpCredential& credential : credentials_) {
    if (credential.server_url == server_url) {
      return std::optional<McpCredential>{credential};
    }
  }
  return std::optional<McpCredential>{};
}

Status McpCredentialStore::Save(const McpCredential& credential) {
  if (credential.server_url.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP credential needs a non-empty server URL");
  }
  if (credential.access_token.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP credential needs a non-empty access token");
  }
  bool replaced = false;
  for (McpCredential& existing : credentials_) {
    if (existing.server_url == credential.server_url) {
      existing = credential;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    credentials_.push_back(credential);
  }
  const Status flushed = Flush();
  if (!flushed.has_value() && !replaced) {
    credentials_.pop_back();
  }
  return flushed;
}

Result<bool> McpCredentialStore::Remove(std::string_view server_url) {
  const auto it = std::find_if(credentials_.begin(), credentials_.end(),
                               [server_url](const McpCredential& entry) {
                                 return entry.server_url == server_url;
                               });
  if (it == credentials_.end()) {
    return false;
  }
  McpCredential removed = *it;
  credentials_.erase(it);
  const Status flushed = Flush();
  if (!flushed.has_value()) {
    credentials_.push_back(std::move(removed));
    return std::unexpected(flushed.error());
  }
  return true;
}

Status McpCredentialStore::Flush() const {
  StoreWire wire;
  wire.credentials.reserve(credentials_.size());
  for (const McpCredential& credential : credentials_) {
    wire.credentials.push_back(ToWire(credential));
  }
  std::string json;
  if (const auto ec = glz::write_json(wire, json); ec) {
    return Fail(ErrorCode::kInternal,
                "failed to encode MCP credential store: " +
                    glz::format_error(ec, json));
  }

  const std::string directory = DirectoryOf(path_);
  PIKE_TRY(MakeDirectories(directory));

  const std::string temp_path = path_ + ".tmp";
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
  if (::rename(temp_path.c_str(), path_.c_str()) != 0) {
    const int saved = errno;
    ::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError,
                "cannot publish MCP credential store '" + path_ +
                    "': " + std::string{std::strerror(saved)});
  }
  return Ok();
}

}  // namespace pike::tools
