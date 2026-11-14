#pragma once

#include "pike/support/Result.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

// One stored MCP OAuth credential, keyed by the canonical MCP server URL.
// expires_at_unix_ms == 0 means "no expiry was advertised".
struct McpCredential {
  std::string server_url{};
  std::string access_token{};
  std::string refresh_token{};
  std::string token_type{"Bearer"};
  std::string scope{};
  std::int64_t expires_at_unix_ms{0};
  std::string client_id{};

  bool operator==(const McpCredential&) const = default;
};

// $PIKE_MCP_CREDENTIALS when set, else
// $XDG_STATE_HOME/pike/mcp-credentials.json, else
// $HOME/.local/state/pike/mcp-credentials.json.
[[nodiscard]] Result<std::string> DefaultMcpCredentialPath();

// Durable MCP OAuth credential storage backed by one JSON file:
//
//   {"credentials":[{"server_url":...,"access_token":...,"refresh_token":...,
//                    "token_type":...,"scope":...,"expires_at_unix_ms":...,
//                    "client_id":...}]}
//
// The file holds bearer and refresh tokens, so it is written atomically with
// mode 0600 inside a 0700 directory. A missing file is an empty store; a
// malformed file fails Open() with kParseError so a corrupt secret store is
// diagnosed at startup rather than silently overwritten.
class McpCredentialStore {
 public:
  // Reads (or initializes) the store. Empty `path` is kInvalidArgument.
  [[nodiscard]] static Result<McpCredentialStore> Open(std::string path);
  [[nodiscard]] static Result<McpCredentialStore> OpenDefault();

  [[nodiscard]] const std::string& path() const noexcept { return path_; }

  // std::nullopt when the server has no stored credential.
  [[nodiscard]] Result<std::optional<McpCredential>> Load(
      std::string_view server_url) const;

  // Inserts or replaces the entry for credential.server_url.
  [[nodiscard]] Status Save(const McpCredential& credential);

  // Returns false when the server had no stored credential.
  [[nodiscard]] Result<bool> Remove(std::string_view server_url);

  // True when an expiry is advertised and within `skew` of `now_unix_ms`.
  [[nodiscard]] static bool IsExpired(
      const McpCredential& credential, std::int64_t now_unix_ms,
      std::chrono::seconds skew = std::chrono::seconds{30}) noexcept;

  // Wall-clock milliseconds since the Unix epoch (token `expires_in` is
  // relative to wall time, not the reactor's monotonic clock).
  [[nodiscard]] static std::int64_t NowUnixMillis() noexcept;

  [[nodiscard]] const std::vector<McpCredential>& entries() const noexcept {
    return credentials_;
  }

 private:
  McpCredentialStore(std::string path,
                     std::vector<McpCredential> credentials)
      : path_(std::move(path)), credentials_(std::move(credentials)) {}

  [[nodiscard]] Status Flush() const;

  std::string path_{};
  std::vector<McpCredential> credentials_{};
};

}  // namespace pike::tools
