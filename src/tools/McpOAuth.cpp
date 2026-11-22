#include "pike/tools/McpOAuth.hpp"

#include "pike/config/AgentPaths.hpp"

#include "pike/support/CurlDriver.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <netinet/in.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tools {

// Wire shapes for the 0600 credential store and OAuth token endpoint. Named
// (not anonymous): glaze's reflection instantiates cross-TU templates over
// these types, which requires linkage.
namespace mcp_oauth_wire {

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

struct CredentialRecord {
  std::string server_url{};
  std::string access_token{};
  std::string refresh_token{};
  std::string token_type{"Bearer"};
  std::string scope{};
  std::int64_t expires_at_unix_ms{0};
  std::string client_id{};
};

struct CredentialStoreWire {
  std::vector<CredentialRecord> credentials{};
};

struct TokenResponseWire {
  std::optional<std::string> access_token{};
  std::optional<std::string> refresh_token{};
  std::optional<std::string> token_type{};
  std::optional<std::string> scope{};
  std::optional<std::int64_t> expires_in{};
  std::optional<std::string> error{};
  std::optional<std::string> error_description{};
};

}  // namespace mcp_oauth_wire

namespace {

using mcp_oauth_wire::CredentialRecord;
using mcp_oauth_wire::CredentialStoreWire;
using mcp_oauth_wire::kReadOpts;
using mcp_oauth_wire::TokenResponseWire;

constexpr std::chrono::seconds kRefreshSkew{30};
constexpr std::string_view kFormContentType =
    "application/x-www-form-urlencoded";
constexpr std::string_view kBase64UrlAlphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::string_view kHexDigits = "0123456789abcdef";

constexpr std::string_view kCallbackPage =
    "<!doctype html><html><body><h1>Authorization complete</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kFailurePage =
    "<!doctype html><html><body><h1>Authorization failed</h1>"
    "<p>You can close this window and return to pike.</p></body></html>";
constexpr std::string_view kNotFoundPage =
    "<!doctype html><html><body><p>Not found.</p></body></html>";

// FIPS 180-4 SHA-256 round constants.
constexpr std::array<std::uint32_t, 64> kSha256K{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
    0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
    0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
    0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
    0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
    0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
    0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
    0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
    0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

// ---- PKCE S256 & URL encoding primitives (internal) ----

constexpr std::uint32_t RotateRight(std::uint32_t value,
                                    std::uint32_t bits) noexcept {
  return (value >> bits) | (value << (32U - bits));
}

std::array<std::uint8_t, 32> Sha256(std::span<const std::uint8_t> data) {
  std::array<std::uint32_t, 8> state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U,
                                     0xa54ff53aU, 0x510e527fU, 0x9b05688cU,
                                     0x1f83d9abU, 0x5be0cd19U};

  std::vector<std::uint8_t> message(data.begin(), data.end());
  const std::uint64_t bit_length =
      static_cast<std::uint64_t>(message.size()) * 8U;
  message.push_back(0x80U);
  while ((message.size() % 64U) != 56U) {
    message.push_back(0U);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<std::uint8_t>((bit_length >> shift) & 0xffU));
  }

  for (std::size_t offset = 0; offset < message.size(); offset += 64U) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t i = 0; i < 16U; ++i) {
      const std::size_t base = offset + i * 4U;
      words[i] = (static_cast<std::uint32_t>(message[base]) << 24U) |
                 (static_cast<std::uint32_t>(message[base + 1]) << 16U) |
                 (static_cast<std::uint32_t>(message[base + 2]) << 8U) |
                 static_cast<std::uint32_t>(message[base + 3]);
    }
    for (std::size_t i = 16U; i < 64U; ++i) {
      const std::uint32_t s0 = RotateRight(words[i - 15U], 7U) ^
                               RotateRight(words[i - 15U], 18U) ^
                               (words[i - 15U] >> 3U);
      const std::uint32_t s1 = RotateRight(words[i - 2U], 17U) ^
                               RotateRight(words[i - 2U], 19U) ^
                               (words[i - 2U] >> 10U);
      words[i] = words[i - 16U] + s0 + words[i - 7U] + s1;
    }

    std::uint32_t a = state[0];
    std::uint32_t b = state[1];
    std::uint32_t c = state[2];
    std::uint32_t d = state[3];
    std::uint32_t e = state[4];
    std::uint32_t f = state[5];
    std::uint32_t g = state[6];
    std::uint32_t h = state[7];

    for (std::size_t i = 0; i < 64U; ++i) {
      const std::uint32_t s1 =
          RotateRight(e, 6U) ^ RotateRight(e, 11U) ^ RotateRight(e, 25U);
      const std::uint32_t choice = (e & f) ^ (~e & g);
      const std::uint32_t temp1 = h + s1 + choice + kSha256K[i] + words[i];
      const std::uint32_t s0 =
          RotateRight(a, 2U) ^ RotateRight(a, 13U) ^ RotateRight(a, 22U);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  std::array<std::uint8_t, 32> digest{};
  for (std::size_t i = 0; i < state.size(); ++i) {
    digest[i * 4U] = static_cast<std::uint8_t>((state[i] >> 24U) & 0xffU);
    digest[i * 4U + 1U] = static_cast<std::uint8_t>((state[i] >> 16U) & 0xffU);
    digest[i * 4U + 2U] = static_cast<std::uint8_t>((state[i] >> 8U) & 0xffU);
    digest[i * 4U + 3U] = static_cast<std::uint8_t>(state[i] & 0xffU);
  }
  return digest;
}

std::string Base64UrlEncode(std::span<const std::uint8_t> bytes) {
  std::string out;
  out.reserve((bytes.size() * 4U + 2U) / 3U);
  std::size_t i = 0;
  while (i + 3U <= bytes.size()) {
    const std::uint32_t block =
        (static_cast<std::uint32_t>(bytes[i]) << 16U) |
        (static_cast<std::uint32_t>(bytes[i + 1U]) << 8U) |
        static_cast<std::uint32_t>(bytes[i + 2U]);
    out.push_back(kBase64UrlAlphabet[(block >> 18U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 12U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 6U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[block & 0x3fU]);
    i += 3U;
  }
  const std::size_t remaining = bytes.size() - i;
  if (remaining == 1U) {
    const std::uint32_t block = static_cast<std::uint32_t>(bytes[i]) << 16U;
    out.push_back(kBase64UrlAlphabet[(block >> 18U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 12U) & 0x3fU]);
  } else if (remaining == 2U) {
    const std::uint32_t block =
        (static_cast<std::uint32_t>(bytes[i]) << 16U) |
        (static_cast<std::uint32_t>(bytes[i + 1U]) << 8U);
    out.push_back(kBase64UrlAlphabet[(block >> 18U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 12U) & 0x3fU]);
    out.push_back(kBase64UrlAlphabet[(block >> 6U) & 0x3fU]);
  }
  return out;
}

std::string PkceCodeChallenge(std::string_view code_verifier) {
  const auto digest = Sha256(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(code_verifier.data()),
      code_verifier.size()});
  return Base64UrlEncode(digest);
}

Result<void> FillRandom(std::span<std::uint8_t> out) {
  std::size_t filled = 0;
  while (filled < out.size()) {
    const ssize_t n = ::getrandom(out.data() + filled, out.size() - filled, 0);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (filled == out.size()) {
    return Ok();
  }

  const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError,
                "cannot read randomness for the OAuth flow: " +
                    std::string{std::strerror(errno)});
  }
  while (filled < out.size()) {
    const ssize_t n = ::read(fd, out.data() + filled, out.size() - filled);
    if (n > 0) {
      filled += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    const int saved = errno;
    ::close(fd);
    return Fail(ErrorCode::kIoError,
                "cannot read randomness for the OAuth flow: " +
                    std::string{std::strerror(saved)});
  }
  ::close(fd);
  return Ok();
}

Result<std::string> GenerateCodeVerifier() {
  std::array<std::uint8_t, 32> bytes{};
  PIKE_TRY(FillRandom(bytes));
  return Base64UrlEncode(bytes);
}

Result<std::string> GenerateOAuthState() {
  std::array<std::uint8_t, 16> bytes{};
  PIKE_TRY(FillRandom(bytes));
  std::string out;
  out.reserve(bytes.size() * 2U);
  for (const std::uint8_t byte : bytes) {
    out.push_back(kHexDigits[(byte >> 4U) & 0x0fU]);
    out.push_back(kHexDigits[byte & 0x0fU]);
  }
  return out;
}

int HexValue(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

std::string PercentEncode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                            c == '_' || c == '~';
    if (unreserved) {
      out.push_back(static_cast<char>(c));
      continue;
    }
    static constexpr std::string_view kUpperHex = "0123456789ABCDEF";
    out.push_back('%');
    out.push_back(kUpperHex[(c >> 4U) & 0x0fU]);
    out.push_back(kUpperHex[c & 0x0fU]);
  }
  return out;
}

Result<std::string> PercentDecode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
      continue;
    }
    if (c != '%') {
      out.push_back(c);
      continue;
    }
    if (i + 2U >= text.size()) {
      return Fail(ErrorCode::kParseError,
                  "truncated percent escape in '" + std::string{text} + "'");
    }
    const int high = HexValue(text[i + 1U]);
    const int low = HexValue(text[i + 2U]);
    if (high < 0 || low < 0) {
      return Fail(ErrorCode::kParseError,
                  "invalid percent escape in '" + std::string{text} + "'");
    }
    out.push_back(static_cast<char>((high << 4) | low));
    i += 2U;
  }
  return out;
}

void AppendQuery(std::string& url, std::string_view key, std::string_view value,
                 bool first) {
  url += first ? '?' : '&';
  url += PercentEncode(key);
  url += '=';
  url += PercentEncode(value);
}

void AppendFormField(std::string& body, std::string_view key,
                     std::string_view value, bool first) {
  if (!first) {
    body += '&';
  }
  body += PercentEncode(key);
  body += '=';
  body += PercentEncode(value);
}

// ---- Durable 0600 credential persistence (internal) ----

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
  const auto agent_dir = pike::config::DefaultAgentDir();
  if (agent_dir.has_value()) {
    return pike::config::McpCredentialsPath(*agent_dir);
  }
  return Fail(ErrorCode::kNotFound,
              "cannot resolve an MCP credential store path: set "
              "PIKE_MCP_CREDENTIALS, PIKE_AGENT_DIR, or HOME");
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

Result<std::vector<CredentialRecord>> ReadCredentialStore(
    const std::string& path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content, ReadWholeFile(path));
  std::vector<CredentialRecord> credentials;
  if (content.empty()) {
    return credentials;
  }
  CredentialStoreWire wire;
  if (const auto ec = glz::read<kReadOpts>(wire, content); ec) {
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
  CredentialStoreWire wire{.credentials = credentials};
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

// ---- Loopback redirect listener (RFC 8252 section 7.3, internal) ----

struct QueryPair {
  std::string key{};
  std::string value{};
};

Result<std::vector<QueryPair>> ParseQuery(std::string_view query) {
  std::vector<QueryPair> pairs;
  std::size_t start = 0;
  while (start <= query.size()) {
    const std::size_t amp = query.find('&', start);
    const std::string_view entry = query.substr(
        start,
        amp == std::string_view::npos ? std::string_view::npos : amp - start);
    if (!entry.empty()) {
      const std::size_t equals = entry.find('=');
      const std::string_view raw_key = entry.substr(0, equals);
      const std::string_view raw_value = equals == std::string_view::npos
                                             ? std::string_view{}
                                             : entry.substr(equals + 1);
      PIKE_ASSIGN_OR_RETURN(std::string key, PercentDecode(raw_key));
      PIKE_ASSIGN_OR_RETURN(std::string value, PercentDecode(raw_value));
      pairs.push_back(
          QueryPair{.key = std::move(key), .value = std::move(value)});
    }
    if (amp == std::string_view::npos) {
      break;
    }
    start = amp + 1;
  }
  return pairs;
}

std::string_view QueryValue(const std::vector<QueryPair>& pairs,
                            std::string_view key) {
  for (const QueryPair& pair : pairs) {
    if (pair.key == key) {
      return pair.value;
    }
  }
  return {};
}

std::string ResponsePage(int status, std::string_view status_text,
                         std::string_view body) {
  std::string response = "HTTP/1.1 " + std::to_string(status) + " ";
  response.append(status_text);
  response += "\r\nContent-Type: text/html; charset=utf-8\r\n";
  response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  response += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
  response.append(body);
  return response;
}

// Single-attempt non-blocking 127.0.0.1 redirect listener driven on the
// EventLoop reactor. Closes its listening socket immediately once a callback
// arrives, times out, or fails.
class LoopbackListener {
 public:
  [[nodiscard]] static Result<std::unique_ptr<LoopbackListener>> Bind(
      pike::EventLoop& loop) {
    auto listener =
        std::unique_ptr<LoopbackListener>(new LoopbackListener(loop));
    const int fd =
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      return Fail(ErrorCode::kIoError,
                  "cannot create the OAuth loopback socket: " +
                      std::string{std::strerror(errno)});
    }
    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
            0 ||
        ::listen(fd, 8) != 0) {
      const int saved = errno;
      ::close(fd);
      return Fail(ErrorCode::kIoError,
                  "cannot bind the OAuth loopback listener to 127.0.0.1: " +
                      std::string{std::strerror(saved)});
    }
    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) !=
        0) {
      const int saved = errno;
      ::close(fd);
      return Fail(ErrorCode::kIoError, "cannot read the OAuth loopback port: " +
                                           std::string{std::strerror(saved)});
    }
    listener->listen_fd_ = fd;
    listener->port_ = ntohs(address.sin_port);
    const Status registered = loop.RegisterFd(
        fd, EPOLLIN,
        [raw = listener.get()](std::uint32_t) { raw->AcceptReady(); });
    if (!registered.has_value()) {
      ::close(fd);
      listener->listen_fd_ = -1;
      return std::unexpected(registered.error());
    }
    return listener;
  }

  ~LoopbackListener() { CloseSockets(); }
  LoopbackListener(const LoopbackListener&) = delete;
  LoopbackListener& operator=(const LoopbackListener&) = delete;

  [[nodiscard]] std::string RedirectUri() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/callback";
  }

  using CodeCallback = std::function<void(Result<std::string>)>;

  void StartWaitForCode(pike::EventLoop::Deadline deadline,
                        std::string_view expected_state,
                        CodeCallback on_complete) {
    expected_state_ = std::string{expected_state};
    on_complete_ = std::move(on_complete);
    waiting_ = true;
    deadline_timer_ = loop_.ScheduleTimer(deadline, [this]() {
      deadline_timer_ = 0;
      if (!waiting_) {
        return;
      }
      Finish(
          Fail(ErrorCode::kTimeout,
               "timed out waiting for the OAuth redirect on " + RedirectUri()));
    });
  }

  void CancelWait() {
    if (!waiting_) {
      return;
    }
    Finish(Fail(ErrorCode::kCancelled, "Operation aborted"));
  }

 private:
  struct Connection {
    int fd{-1};
    std::string received{};
    std::string pending_write{};
    bool responded{false};
  };

  explicit LoopbackListener(pike::EventLoop& loop) : loop_(loop) {}

  void CloseListener() noexcept {
    if (listen_fd_ >= 0) {
      (void)loop_.RemoveFd(listen_fd_);
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

  void CloseConnection(int fd) noexcept {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) {
      return;
    }
    (void)loop_.RemoveFd(fd);
    ::close(fd);
    connections_.erase(it);
  }

  void CloseSockets() noexcept {
    if (deadline_timer_ != 0) {
      (void)loop_.CancelTimer(deadline_timer_);
      deadline_timer_ = 0;
    }
    CloseListener();
    while (!connections_.empty()) {
      CloseConnection(connections_.begin()->first);
    }
  }

  void Finish(Result<std::string> result) {
    if (!waiting_) {
      return;
    }
    waiting_ = false;
    CloseSockets();
    CodeCallback cb = std::move(on_complete_);
    if (cb) {
      cb(std::move(result));
    }
  }

  void MaybeComplete() {
    if (!waiting_ || (!code_.has_value() && !failure_.has_value())) {
      return;
    }
    for (const auto& [fd, conn] : connections_) {
      (void)fd;
      if (conn.responded && !conn.pending_write.empty()) {
        return;
      }
    }
    if (failure_.has_value()) {
      Finish(std::unexpected(*failure_));
      return;
    }
    if (!code_.has_value()) {
      Finish(Fail(ErrorCode::kInternal,
                  "OAuth loopback listener completed without authorization "
                  "code"));
      return;
    }
    Finish(*code_);
  }

  void SetFailure(pike::Error error) {
    if (!failure_.has_value()) {
      failure_ = std::move(error);
    }
    CloseListener();
  }

  void Respond(int fd, int status, std::string_view status_text,
               std::string_view body) {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) {
      return;
    }
    it->second.responded = true;
    it->second.pending_write = ResponsePage(status, status_text, body);
    Flush(fd);
  }

  void Flush(int fd) {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) {
      return;
    }
    Connection& conn = it->second;
    while (!conn.pending_write.empty()) {
      const ssize_t n = ::send(conn.fd, conn.pending_write.data(),
                               conn.pending_write.size(), MSG_NOSIGNAL);
      if (n > 0) {
        conn.pending_write.erase(0, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EAGAIN) {
        (void)loop_.ModifyFd(conn.fd, EPOLLIN | EPOLLOUT);
        return;
      }
      CloseConnection(fd);
      return;
    }
    CloseConnection(fd);
    MaybeComplete();
  }

  void HandleCallback(int fd, std::string_view target) {
    const std::size_t question = target.find('?');
    const std::string_view path = target.substr(0, question);
    if (path != "/callback") {
      Respond(fd, 404, "Not Found", kNotFoundPage);
      return;
    }
    const std::string_view query = question == std::string_view::npos
                                       ? std::string_view{}
                                       : target.substr(question + 1);
    auto pairs = ParseQuery(query);
    if (!pairs.has_value()) {
      SetFailure(MakeError(
          ErrorCode::kAuthError,
          "OAuth redirect has a malformed query: " + pairs.error().message));
      Respond(fd, 400, "Bad Request", kFailurePage);
      return;
    }

    const std::string_view error = QueryValue(*pairs, "error");
    if (!error.empty()) {
      std::string message = "authorization server returned error '";
      message.append(error);
      message += "'";
      const std::string_view description =
          QueryValue(*pairs, "error_description");
      if (!description.empty()) {
        message += ": ";
        message.append(description);
      }
      SetFailure(MakeError(ErrorCode::kAuthError, std::move(message)));
      Respond(fd, 200, "OK", kFailurePage);
      return;
    }

    const std::string_view state = QueryValue(*pairs, "state");
    if (state != expected_state_) {
      SetFailure(
          MakeError(ErrorCode::kAuthError,
                    "OAuth redirect state does not match the authorization "
                    "request"));
      Respond(fd, 400, "Bad Request", kFailurePage);
      return;
    }
    const std::string_view code = QueryValue(*pairs, "code");
    if (code.empty()) {
      SetFailure(MakeError(ErrorCode::kProtocolError,
                           "OAuth redirect is missing the authorization code"));
      Respond(fd, 400, "Bad Request", kFailurePage);
      return;
    }

    code_ = std::string{code};
    CloseListener();
    Respond(fd, 200, "OK", kCallbackPage);
  }

  void ConnectionReady(int fd, std::uint32_t events) {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) {
      return;
    }
    if ((events & (EPOLLERR | EPOLLHUP)) != 0 && (events & EPOLLIN) == 0) {
      CloseConnection(fd);
      return;
    }
    if ((events & EPOLLIN) != 0) {
      bool peer_closed = false;
      char buffer[4096];
      while (true) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n > 0) {
          it->second.received.append(buffer, static_cast<std::size_t>(n));
          continue;
        }
        if (n == 0) {
          peer_closed = true;
        }
        break;
      }
      if (!it->second.responded) {
        const std::size_t header_end = it->second.received.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          const std::string_view request{it->second.received.data(),
                                         header_end};
          const std::size_t line_end = request.find("\r\n");
          const std::string_view request_line = request.substr(0, line_end);
          const std::size_t first_space = request_line.find(' ');
          const std::size_t second_space =
              first_space == std::string_view::npos
                  ? std::string_view::npos
                  : request_line.find(' ', first_space + 1);
          const bool is_get = first_space != std::string_view::npos &&
                              request_line.substr(0, first_space) == "GET";
          if (!is_get || second_space == std::string_view::npos) {
            Respond(fd, 405, "Method Not Allowed", kNotFoundPage);
            return;
          }
          const std::string_view target = request_line.substr(
              first_space + 1, second_space - first_space - 1);
          HandleCallback(fd, target);
          return;
        }
      }
      if (peer_closed) {
        CloseConnection(fd);
        return;
      }
    }
    if ((events & EPOLLOUT) != 0) {
      Flush(fd);
    }
  }

  void AcceptReady() {
    while (listen_fd_ >= 0) {
      const int fd =
          ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        return;
      }
      connections_.emplace(fd, Connection{.fd = fd});
      const Status registered = loop_.RegisterFd(
          fd, EPOLLIN,
          [this, fd](std::uint32_t events) { ConnectionReady(fd, events); });
      if (!registered.has_value()) {
        CloseConnection(fd);
      }
    }
  }

  pike::EventLoop& loop_;
  int listen_fd_{-1};
  std::uint16_t port_{0};
  pike::OpId deadline_timer_{0};
  bool waiting_{false};
  CodeCallback on_complete_{};
  std::string expected_state_{};
  std::optional<std::string> code_{};
  std::optional<pike::Error> failure_{};
  std::map<int, Connection> connections_{};
};

}  // namespace

struct McpOAuthSession::Impl {
  struct FormResponse {
    long status{0};
    std::string body{};
  };

  Impl(pike::EventLoop& loop_ref, std::string name, std::string url,
       McpOAuthConfig oauth_config, std::string store_path_in,
       AuthorizationPresenter authorization_presenter)
      : loop(loop_ref),
        server_name(std::move(name)),
        server_url(std::move(url)),
        config(std::move(oauth_config)),
        store_path(std::move(store_path_in)),
        presenter(std::move(authorization_presenter)),
        driver(loop_ref) {}

  [[nodiscard]] McpProtocolError MakeError(McpErrorKind kind,
                                           std::string message) const {
    return McpProtocolError{
        .kind = kind,
        .message = std::move(message),
        .server = server_name,
    };
  }

  [[nodiscard]] McpProtocolError AuthRequired(std::string message,
                                              long http_status = 0) const {
    McpProtocolError error =
        MakeError(McpErrorKind::kAuthRequired, std::move(message));
    error.http_status = http_status;
    if (!config.authorization_endpoint.empty()) {
      error.authorization_url = config.authorization_endpoint;
      error.message += " Re-authenticate at " + error.authorization_url;
    }
    return error;
  }

  [[nodiscard]] McpProtocolError MapTokenError(const pike::Error& error) const {
    McpErrorKind kind = McpErrorKind::kProtocolError;
    if (error.code == ErrorCode::kCancelled) {
      kind = McpErrorKind::kCancelled;
    } else if (error.code == ErrorCode::kTimeout) {
      kind = McpErrorKind::kTimeout;
    } else if (error.code == ErrorCode::kNetworkError) {
      kind = McpErrorKind::kTransportClosed;
    } else if (error.code == ErrorCode::kRateLimited ||
               error.code == ErrorCode::kUpstreamServerError ||
               error.code == ErrorCode::kUpstreamBadRequest) {
      kind = McpErrorKind::kHttpError;
    }
    McpProtocolError mapped = MakeError(kind, error.message);
    mapped.http_status = static_cast<long>(error.sys_or_http_code);
    return mapped;
  }

  [[nodiscard]] Status Validate(bool needs_authorization_endpoint) const {
    if (config.client_id.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing \"client_id\"");
    }
    if (config.token_endpoint.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing \"token_endpoint\"");
    }
    if (needs_authorization_endpoint && config.authorization_endpoint.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth configuration is missing "
                  "\"authorization_endpoint\"");
    }
    if (config.authorize_timeout.count() <= 0 ||
        config.token_timeout.count() <= 0) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP OAuth timeouts must be positive");
    }
    return Ok();
  }

  [[nodiscard]] std::string ResourceIndicator() const {
    return config.resource.empty() ? server_url : config.resource;
  }

  [[nodiscard]] std::string BuildAuthorizationUrl(
      std::string_view redirect_uri, std::string_view challenge,
      std::string_view state, std::string_view resource) const {
    std::string url = config.authorization_endpoint;
    const bool first = url.find('?') == std::string::npos;
    AppendQuery(url, "response_type", "code", first);
    AppendQuery(url, "client_id", config.client_id, false);
    AppendQuery(url, "redirect_uri", redirect_uri, false);
    AppendQuery(url, "code_challenge", challenge, false);
    AppendQuery(url, "code_challenge_method", "S256", false);
    AppendQuery(url, "state", state, false);
    if (!config.scope.empty()) {
      AppendQuery(url, "scope", config.scope, false);
    }
    if (!resource.empty()) {
      AppendQuery(url, "resource", resource, false);
    }
    return url;
  }

  using FormCallback = std::function<void(Result<FormResponse>)>;

  [[nodiscard]] McpOperation StartPostForm(std::string body,
                                           FormCallback on_complete) {
    pike::HttpRequest request;
    request.method = "POST";
    request.url = config.token_endpoint;
    request.headers.push_back(pike::HttpHeader{
        .name = "Content-Type", .value = std::string{kFormContentType}});
    request.headers.push_back(
        pike::HttpHeader{.name = "Accept", .value = "application/json"});
    request.body = std::move(body);
    request.connect_timeout = config.token_timeout;
    request.total_timeout = config.token_timeout;

    auto cb_holder = std::make_shared<FormCallback>(std::move(on_complete));
    auto started = driver.StartBuffered(
        std::move(request), 0,
        [cb_holder](Result<pike::HttpResponse> response) {
          FormCallback cb = std::move(*cb_holder);
          if (!cb) {
            return;
          }
          if (!response.has_value()) {
            cb(std::unexpected(std::move(response.error())));
            return;
          }
          cb(FormResponse{.status = response->http_status,
                          .body = std::move(response->body)});
        });
    if (!started.has_value()) {
      FormCallback cb = std::move(*cb_holder);
      if (cb) {
        cb(std::unexpected(std::move(started.error())));
      }
      return {};
    }
    const pike::OpId op = *started;
    const std::shared_ptr<bool> alive_ref = alive;
    return McpOperation{
        .op = op,
        .cancel =
            [this, alive_ref, op]() {
              if (*alive_ref) {
                (void)driver.Cancel(op);
              }
            },
    };
  }

  [[nodiscard]] Result<CredentialRecord> ParseTokenResponse(
      const FormResponse& response, std::string previous_refresh) const {
    TokenResponseWire wire;
    const auto parse_status = glz::read<kReadOpts>(wire, response.body);
    const bool parsed = !parse_status;
    if (response.status < 200 || response.status >= 300) {
      std::string message = "OAuth token endpoint returned HTTP " +
                            std::to_string(response.status);
      if (parsed && wire.error.has_value() && !wire.error->empty()) {
        message += " (error '";
        message += *wire.error;
        message += "'";
        if (wire.error_description.has_value() &&
            !wire.error_description->empty()) {
          message += ": ";
          message += *wire.error_description;
        }
        message += ")";
      }
      ErrorCode code = ErrorCode::kUpstreamBadRequest;
      if (response.status == 400 || response.status == 401 ||
          response.status == 403) {
        code = ErrorCode::kAuthError;
      } else if (response.status == 429) {
        code = ErrorCode::kRateLimited;
      } else if (response.status >= 500) {
        code = ErrorCode::kUpstreamServerError;
      }
      return Fail(code, std::move(message))
          .WithSysOrHttpCode(static_cast<std::int64_t>(response.status));
    }
    if (!parsed) {
      return Fail(
          ErrorCode::kProtocolError,
          "OAuth token endpoint returned a non-JSON body: " + response.body);
    }
    if (!wire.access_token.has_value() || wire.access_token->empty()) {
      return Fail(ErrorCode::kProtocolError,
                  "OAuth token response is missing \"access_token\"");
    }

    CredentialRecord updated;
    updated.server_url = server_url;
    updated.access_token = *wire.access_token;
    updated.refresh_token =
        (wire.refresh_token.has_value() && !wire.refresh_token->empty())
            ? *wire.refresh_token
            : std::move(previous_refresh);
    updated.token_type =
        (wire.token_type.has_value() && !wire.token_type->empty())
            ? *wire.token_type
            : "Bearer";
    if (wire.scope.has_value()) {
      updated.scope = *wire.scope;
    }
    if (wire.expires_in.has_value() && *wire.expires_in > 0) {
      updated.expires_at_unix_ms = NowUnixMillis() + *wire.expires_in * 1000;
    }
    updated.client_id = config.client_id;
    return updated;
  }

  [[nodiscard]] McpResult<void> PersistCredential(CredentialRecord updated) {
    const Status saved = UpsertCredentialOnDisk(store_path, updated);
    if (!saved.has_value()) {
      return std::unexpected(MakeError(
          McpErrorKind::kProtocolError,
          "cannot persist MCP credentials: " + saved.error().message));
    }
    credential = std::move(updated);
    return {};
  }

  [[nodiscard]] McpOperation StartRefreshCredential(
      RecoverCallback on_complete) {
    if (!credential.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(
            AuthRequired("no refreshable MCP credential is stored")));
      }
      return {};
    }
    if (credential->refresh_token.empty()) {
      if (on_complete) {
        on_complete(std::unexpected(
            AuthRequired("the stored MCP credential has no refresh token")));
      }
      return {};
    }
    const Status valid = Validate(false);
    if (!valid.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(
            MakeError(McpErrorKind::kProtocolError, valid.error().message)));
      }
      return {};
    }

    const std::string previous_refresh = credential->refresh_token;
    const std::string resource = ResourceIndicator();
    std::string form;
    AppendFormField(form, "grant_type", "refresh_token", true);
    AppendFormField(form, "refresh_token", previous_refresh, false);
    AppendFormField(form, "client_id", config.client_id, false);
    if (!resource.empty()) {
      AppendFormField(form, "resource", resource, false);
    }

    const std::shared_ptr<bool> alive_ref = alive;
    return StartPostForm(
        std::move(form),
        [this, alive_ref, previous_refresh,
         cb = std::move(on_complete)](Result<FormResponse> response) mutable {
          if (!cb) {
            return;
          }
          if (!*alive_ref) {
            cb(std::unexpected(
                MakeError(McpErrorKind::kCancelled, "Operation aborted")));
            return;
          }
          if (!response.has_value()) {
            cb(std::unexpected(MapTokenError(response.error())));
            return;
          }
          auto parsed = ParseTokenResponse(*response, previous_refresh);
          if (!parsed.has_value()) {
            const pike::Error& error = parsed.error();
            if (error.code == ErrorCode::kAuthError ||
                error.code == ErrorCode::kUpstreamBadRequest) {
              cb(std::unexpected(AuthRequired(
                  "automatic MCP token refresh failed: " + error.message,
                  static_cast<long>(error.sys_or_http_code))));
              return;
            }
            cb(std::unexpected(MapTokenError(error)));
            return;
          }
          cb(PersistCredential(std::move(*parsed)));
        });
  }

  [[nodiscard]] McpOperation StartAuthorizeInteractive(
      RecoverCallback on_complete) {
    const Status valid = Validate(true);
    if (!valid.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(
            MakeError(McpErrorKind::kProtocolError, valid.error().message)));
      }
      return {};
    }
    auto verifier = GenerateCodeVerifier();
    if (!verifier.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(MapTokenError(verifier.error())));
      }
      return {};
    }
    auto state_token = GenerateOAuthState();
    if (!state_token.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(MapTokenError(state_token.error())));
      }
      return {};
    }
    auto listener = LoopbackListener::Bind(loop);
    if (!listener.has_value()) {
      if (on_complete) {
        on_complete(std::unexpected(MapTokenError(listener.error())));
      }
      return {};
    }

    struct AuthState {
      Impl* impl{nullptr};
      std::shared_ptr<bool> alive{};
      std::unique_ptr<LoopbackListener> listener{};
      std::string redirect_uri{};
      std::string verifier{};
      std::string resource{};
      RecoverCallback on_complete{};
      McpOperation token_op{};
      bool done{false};

      void Finish(McpResult<void> result) {
        if (done) {
          return;
        }
        done = true;
        listener.reset();
        token_op = {};
        RecoverCallback cb = std::move(on_complete);
        if (cb) {
          cb(std::move(result));
        }
      }
    };

    auto auth = std::make_shared<AuthState>();
    auth->impl = this;
    auth->alive = alive;
    auth->listener = std::move(*listener);
    auth->redirect_uri = auth->listener->RedirectUri();
    auth->verifier = std::move(*verifier);
    auth->resource = ResourceIndicator();
    auth->on_complete = std::move(on_complete);

    const std::string challenge = PkceCodeChallenge(auth->verifier);
    const std::string authorization_url = BuildAuthorizationUrl(
        auth->redirect_uri, challenge, *state_token, auth->resource);
    if (presenter) {
      presenter(authorization_url);
    }

    auth->listener->StartWaitForCode(
        pike::EventLoop::Now() + config.authorize_timeout, *state_token,
        [auth](Result<std::string> code) {
          if (!*auth->alive || auth->done) {
            return;
          }
          auth->listener.reset();
          if (!code.has_value()) {
            const pike::Error& error = code.error();
            if (error.code == ErrorCode::kAuthError) {
              auth->Finish(std::unexpected(auth->impl->AuthRequired(
                  "MCP OAuth authorization failed: " + error.message)));
              return;
            }
            auth->Finish(std::unexpected(auth->impl->MapTokenError(error)));
            return;
          }

          std::string form;
          AppendFormField(form, "grant_type", "authorization_code", true);
          AppendFormField(form, "code", *code, false);
          AppendFormField(form, "redirect_uri", auth->redirect_uri, false);
          AppendFormField(form, "client_id", auth->impl->config.client_id,
                          false);
          AppendFormField(form, "code_verifier", auth->verifier, false);
          if (!auth->resource.empty()) {
            AppendFormField(form, "resource", auth->resource, false);
          }

          auth->token_op = auth->impl->StartPostForm(
              std::move(form), [auth](Result<FormResponse> response) {
                if (!*auth->alive || auth->done) {
                  return;
                }
                if (!response.has_value()) {
                  auth->Finish(std::unexpected(
                      auth->impl->MapTokenError(response.error())));
                  return;
                }
                auto parsed = auth->impl->ParseTokenResponse(*response, {});
                if (!parsed.has_value()) {
                  const pike::Error& error = parsed.error();
                  if (error.code == ErrorCode::kAuthError ||
                      error.code == ErrorCode::kUpstreamBadRequest) {
                    auth->Finish(std::unexpected(auth->impl->AuthRequired(
                        "MCP OAuth authorization failed: " + error.message,
                        static_cast<long>(error.sys_or_http_code))));
                    return;
                  }
                  auth->Finish(
                      std::unexpected(auth->impl->MapTokenError(error)));
                  return;
                }
                auth->impl->authorized_once = true;
                auth->Finish(auth->impl->PersistCredential(std::move(*parsed)));
              });
        });

    return McpOperation{
        .op = 0,
        .cancel =
            [auth]() {
              if (!*auth->alive || auth->done) {
                return;
              }
              if (auth->listener != nullptr) {
                auth->listener->CancelWait();
                return;
              }
              auto cancel = std::move(auth->token_op.cancel);
              auth->token_op = {};
              if (cancel) {
                cancel();
              }
              auth->Finish(std::unexpected(auth->impl->MakeError(
                  McpErrorKind::kCancelled, "Operation aborted")));
            },
    };
  }

  [[nodiscard]] std::string FormatBearerHeader() const {
    if (!credential.has_value() || credential->access_token.empty()) {
      return {};
    }
    return "Bearer " + credential->access_token;
  }

  [[nodiscard]] McpOperation StartPrepareBearerHeader(
      BearerCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    if (credential.has_value() && !credential->access_token.empty() &&
        IsCredentialExpired(*credential, NowUnixMillis())) {
      const std::shared_ptr<bool> alive_ref = alive;
      McpOperation refresh_op = StartRefreshCredential(
          [this, alive_ref, op,
           cb = std::move(on_complete)](McpResult<void> refreshed) mutable {
            if (cb) {
              if (!refreshed.has_value()) {
                cb(std::unexpected(std::move(refreshed.error())));
              } else {
                cb(FormatBearerHeader());
              }
            }
            if (*alive_ref) {
              loop.Complete(op);
            }
          });
      return McpOperation{.op = op, .cancel = std::move(refresh_op.cancel)};
    }
    if (on_complete) {
      on_complete(FormatBearerHeader());
    }
    loop.Complete(op);
    return McpOperation{.op = op};
  }

  [[nodiscard]] McpOperation StartRecoverFromUnauthorized(
      RecoverCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    const std::shared_ptr<bool> alive_ref = alive;
    auto wrapped = [this, alive_ref, op,
                    cb = std::move(on_complete)](McpResult<void> res) mutable {
      if (cb) {
        cb(std::move(res));
      }
      if (*alive_ref) {
        loop.Complete(op);
      }
    };
    if (credential.has_value() && !credential->refresh_token.empty()) {
      McpOperation inner = StartRefreshCredential(std::move(wrapped));
      return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
    }
    if (authorized_once) {
      wrapped(std::unexpected(AuthRequired(
          "stored MCP credentials were rejected and no refresh token is "
          "available")));
      return McpOperation{.op = op};
    }
    McpOperation inner = StartAuthorizeInteractive(std::move(wrapped));
    return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
  }

  ~Impl() { *alive = false; }

  pike::EventLoop& loop;
  std::string server_name{};
  std::string server_url{};
  McpOAuthConfig config{};
  std::string store_path{};
  AuthorizationPresenter presenter{};
  pike::CurlDriver driver;
  std::optional<CredentialRecord> credential{};
  bool authorized_once{false};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

McpOperation McpOAuthSession::StartOpen(
    pike::EventLoop& loop, std::string server_name, std::string server_url,
    McpOAuthConfig config, OpenCallback on_complete,
    std::string credential_store_path, AuthorizationPresenter presenter) {
  const pike::OpId op = loop.CreateOp();
  auto finish_now = [&loop, op, &on_complete](
                        McpResult<std::unique_ptr<McpOAuthSession>> result) {
    OpenCallback cb = std::move(on_complete);
    if (cb) {
      cb(std::move(result));
    }
    loop.Complete(op);
    return McpOperation{.op = op};
  };

  auto path = ResolveCredentialStorePath(std::move(credential_store_path));
  if (!path.has_value()) {
    return finish_now(std::unexpected(McpProtocolError{
        .kind = McpErrorKind::kProtocolError,
        .message = path.error().message,
        .server = std::move(server_name),
    }));
  }
  auto stored_entries = ReadCredentialStore(*path);
  if (!stored_entries.has_value()) {
    return finish_now(std::unexpected(McpProtocolError{
        .kind = McpErrorKind::kProtocolError,
        .message = stored_entries.error().message,
        .server = std::move(server_name),
    }));
  }

  auto impl = std::make_unique<Impl>(loop, std::move(server_name),
                                     std::move(server_url), std::move(config),
                                     std::move(*path), std::move(presenter));
  for (CredentialRecord& entry : *stored_entries) {
    if (entry.server_url == impl->server_url) {
      impl->credential = std::move(entry);
      break;
    }
  }

  if (impl->credential.has_value() &&
      IsCredentialExpired(*impl->credential, NowUnixMillis())) {
    if (impl->credential->refresh_token.empty()) {
      impl->credential.reset();
    } else {
      // Keep the session alive while the proactive refresh is in flight;
      // defer completion onto a 0 ms timer so CurlDriver unwinds before
      // destroying or transferring the session.
      auto holder = std::make_shared<std::unique_ptr<McpOAuthSession>>(
          new McpOAuthSession(std::move(impl)));
      Impl* raw_impl = (*holder)->impl_.get();
      auto shared_cb = std::make_shared<OpenCallback>(std::move(on_complete));
      McpOperation refresh = raw_impl->StartRefreshCredential(
          [&loop, op, holder, shared_cb](McpResult<void> refreshed) mutable {
            auto result =
                std::make_shared<McpResult<void>>(std::move(refreshed));
            (void)loop.ScheduleTimerAfter(
                pike::EventLoop::Milliseconds{0},
                [&loop, op, holder, shared_cb, result]() mutable {
                  OpenCallback cb = std::move(*shared_cb);
                  if (cb) {
                    if (!result->has_value()) {
                      cb(std::unexpected(std::move(result->error())));
                    } else {
                      cb(std::move(*holder));
                    }
                  }
                  holder.reset();
                  loop.Complete(op);
                });
          });
      return McpOperation{.op = op, .cancel = std::move(refresh.cancel)};
    }
  }

  return finish_now(
      std::unique_ptr<McpOAuthSession>{new McpOAuthSession(std::move(impl))});
}

McpOAuthSession::McpOAuthSession(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

McpOAuthSession::~McpOAuthSession() = default;

McpOperation McpOAuthSession::StartPrepareBearerHeader(
    BearerCallback on_complete) {
  return impl_->StartPrepareBearerHeader(std::move(on_complete));
}

std::string McpOAuthSession::CurrentBearerHeader() const {
  return impl_->FormatBearerHeader();
}

McpOperation McpOAuthSession::StartRecoverFromUnauthorized(
    RecoverCallback on_complete) {
  return impl_->StartRecoverFromUnauthorized(std::move(on_complete));
}

McpProtocolError McpOAuthSession::AuthRequiredError(std::string message) const {
  return impl_->AuthRequired(std::move(message));
}

const McpOAuthConfig& McpOAuthSession::config() const noexcept {
  return impl_->config;
}

Result<bool> McpOAuthSession::RemoveCredential(
    std::string_view server_url, std::string credential_store_path) {
  PIKE_ASSIGN_OR_RETURN(
      const std::string path,
      ResolveCredentialStorePath(std::move(credential_store_path)));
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

Result<bool> McpOAuthSession::HasCredential(std::string_view server_url,
                                            std::string credential_store_path) {
  PIKE_ASSIGN_OR_RETURN(
      const std::string path,
      ResolveCredentialStorePath(std::move(credential_store_path)));
  PIKE_ASSIGN_OR_RETURN(const std::vector<CredentialRecord> credentials,
                        ReadCredentialStore(path));
  return std::any_of(credentials.begin(), credentials.end(),
                     [server_url](const CredentialRecord& entry) {
                       return entry.server_url == server_url &&
                              !entry.access_token.empty();
                     });
}

}  // namespace pike::tools
