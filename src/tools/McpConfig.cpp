#include "pike/tools/McpConfig.hpp"

#include "McpToolSource.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tools {

// ---- Declarative mcp.json Wire Structs --------------------------------------
namespace mcp_config_wire {

template <typename V>
class OrderedStringMap {
 public:
  using Entry = std::pair<std::string, V>;
  using Storage = std::vector<Entry>;
  using Iterator = typename Storage::iterator;
  using ConstIterator = typename Storage::const_iterator;

  [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
  [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
  Iterator begin() noexcept { return entries_.begin(); }
  Iterator end() noexcept { return entries_.end(); }
  ConstIterator begin() const noexcept { return entries_.begin(); }
  ConstIterator end() const noexcept { return entries_.end(); }

  Iterator find(std::string_view key) noexcept {
    return std::find_if(entries_.begin(), entries_.end(),
                        [key](const Entry& e) { return e.first == key; });
  }
  ConstIterator find(std::string_view key) const noexcept {
    return std::find_if(entries_.begin(), entries_.end(),
                        [key](const Entry& e) { return e.first == key; });
  }

  V& operator[](const std::string& key) {
    if (auto it = find(key); it != entries_.end()) {
      return it->second;
    }
    entries_.emplace_back(key, V{});
    return entries_.back().second;
  }

  Iterator erase(Iterator it) { return entries_.erase(it); }

 private:
  Storage entries_{};
};

struct McpOAuthWire {
  std::optional<std::string> client_id{};
  std::optional<std::string> client_secret{};
  std::optional<std::string> authorization_endpoint{};
  std::optional<std::string> token_endpoint{};
  std::optional<std::string> scope{};
  std::optional<std::string> resource{};
  std::optional<double> callback_port{};
  std::optional<std::string> callback_url{};
  std::optional<std::string> client_name{};
  std::optional<std::string> client_registration{};
  std::optional<std::string> auth_server_metadata_url{};
  std::optional<double> authorize_timeout_ms{};
  std::optional<double> token_timeout_ms{};
};

struct McpServerEntryWire {
  std::optional<std::string> type{};

  // Stdio transport fields.
  std::optional<std::string> command{};
  std::optional<std::vector<std::string>> args{};
  std::optional<OrderedStringMap<std::string>> env{};
  std::optional<std::string> cwd{};
  std::optional<double> max_frame_bytes{};
  std::optional<double> max_stderr_bytes{};

  // Streamable HTTP transport fields.
  std::optional<std::string> url{};
  std::optional<OrderedStringMap<std::string>> headers{};
  std::optional<double> max_response_bytes{};
  std::optional<McpOAuthWire> oauth{};

  // Shared timeout fields.
  std::optional<double> timeout{};
  std::optional<double> initialize_timeout_ms{};
  std::optional<double> request_timeout_ms{};

  // Shared policy/exposure fields (also valid in project override-only
  // entries).
  std::optional<bool> enabled{};
  std::optional<std::string> exposure{};
  std::optional<OrderedStringMap<std::string>> tool_exposure{};
  std::optional<std::string> description{};
};

struct McpConfigFileWire {
  std::optional<std::string> schema{};
  std::optional<OrderedStringMap<McpServerEntryWire>> mcp_servers{};
};

}  // namespace mcp_config_wire

namespace {

constexpr std::chrono::milliseconds kDefaultInitTimeout{10000};
constexpr std::chrono::milliseconds kDefaultRequestTimeout{60000};
constexpr std::chrono::milliseconds kMaxDerivedInitTimeout{30000};
constexpr std::chrono::milliseconds kDefaultAuthorizeTimeout{300000};
constexpr std::chrono::milliseconds kDefaultTokenTimeout{30000};
constexpr std::size_t kDefaultMaxStderrBytes = 64u << 10;
constexpr std::size_t kDefaultMaxResponseBytes = 4u << 20;

enum class LookupMode : std::uint8_t { kImplicit, kExplicit };

bool IsValidMcpServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

std::string ExpandMcpEnvVars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '$' && i + 1 < text.size() && text[i + 1] == '{') {
      const std::size_t close = text.find('}', i + 2);
      if (close != std::string_view::npos) {
        const std::string_view expr = text.substr(i + 2, close - (i + 2));
        std::string_view var_name = expr;
        std::string_view default_val;
        bool has_default = false;
        if (const std::size_t sep = expr.find(":-");
            sep != std::string_view::npos) {
          var_name = expr.substr(0, sep);
          default_val = expr.substr(sep + 2);
          has_default = true;
        }
        bool valid_name = !var_name.empty();
        for (std::size_t k = 0; k < var_name.size(); ++k) {
          const char c = var_name[k];
          const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          c == '_' || (k > 0 && c >= '0' && c <= '9');
          if (!ok) {
            valid_name = false;
            break;
          }
        }
        if (valid_name) {
          const std::string key{var_name};
          const char* val = std::getenv(key.c_str());
          if (val != nullptr && val[0] != '\0') {
            out += val;
          } else if (has_default) {
            out += default_val;
          }
          i = close + 1;
          continue;
        }
      }
    }
    out.push_back(text[i]);
    ++i;
  }
  return out;
}

std::string_view StripUtf8Bom(std::string_view text) noexcept {
  return pike::StripUtf8BomView(text);
}

using pike::HasNonWhitespace;

std::optional<std::uint16_t> ParsePortNumber(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  std::uint32_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (ec != std::errc{} || ptr != text.data() + text.size() || parsed < 1 ||
      parsed > 65535) {
    return std::nullopt;
  }
  return static_cast<std::uint16_t>(parsed);
}

struct ParsedUrlAuthority {
  std::string_view scheme{};
  std::string_view host{};
  std::optional<std::uint16_t> port{};
  std::string_view path_and_rest{};
};

std::optional<ParsedUrlAuthority> ParseHttpUrl(std::string_view url) noexcept {
  std::string_view scheme;
  std::string_view rest;
  if (url.starts_with("http://")) {
    scheme = "http";
    rest = url.substr(7);
  } else if (url.starts_with("https://")) {
    scheme = "https";
    rest = url.substr(8);
  } else {
    return std::nullopt;
  }
  const std::size_t auth_end = rest.find_first_of("/?#");
  const std::string_view authority =
      auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
  const std::string_view path_and_rest = auth_end == std::string_view::npos
                                             ? std::string_view{}
                                             : rest.substr(auth_end);
  if (authority.empty() || authority.find('@') != std::string_view::npos ||
      std::any_of(authority.begin(), authority.end(), [](char c) {
        return static_cast<unsigned char>(c) <= 0x20;
      })) {
    return std::nullopt;
  }

  std::string_view host = authority;
  std::optional<std::uint16_t> port;
  if (authority.starts_with('[')) {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos) {
      return std::nullopt;
    }
    host = authority.substr(0, close + 1);
    const std::string_view tail = authority.substr(close + 1);
    if (!tail.empty()) {
      if (!tail.starts_with(':')) {
        return std::nullopt;
      }
      port = ParsePortNumber(tail.substr(1));
      if (!port.has_value()) {
        return std::nullopt;
      }
    }
  } else if (const std::size_t colon = authority.rfind(':');
             colon != std::string_view::npos) {
    host = authority.substr(0, colon);
    port = ParsePortNumber(authority.substr(colon + 1));
    if (host.empty() || !port.has_value()) {
      return std::nullopt;
    }
  }
  if (host.empty()) {
    return std::nullopt;
  }
  return ParsedUrlAuthority{
      .scheme = scheme,
      .host = host,
      .port = port,
      .path_and_rest = path_and_rest,
  };
}

bool IsHttpUrl(std::string_view url) noexcept {
  return ParseHttpUrl(url).has_value();
}

bool IsLoopbackHost(std::string_view host) noexcept {
  return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
}

Result<std::string> ReadConfigFile(const std::string& path, LookupMode mode) {
  if (path.empty()) {
    return std::string{};
  }
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    if (content.error().code == ErrorCode::kNotFound) {
      if (mode == LookupMode::kExplicit) {
        return Fail(ErrorCode::kNotFound,
                    "MCP config file does not exist: " + path);
      }
      return std::string{};
    }
    return Fail(ErrorCode::kIoError, "failed to read MCP config: " + path);
  }
  return content;
}

Status WriteConfigFileAtomic(const std::string& path,
                             std::string_view content) {
  return pike::WriteFileAtomically(path, content,
                                   {.mode = 0644,
                                    .create_parent_dirs = true,
                                    .fsync = false,
                                    .label = "MCP config"});
}

Status McpConfigReadOptString(pike::json::View obj, std::string_view key,
                              std::optional<std::string>& out,
                              const std::string& path) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return Ok();
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid MCP config " + path + ": field \"" + std::string{key} +
                    "\" must be a string");
  }
  out = std::string{*s};
  return Ok();
}

Status McpConfigReadOptBool(pike::json::View obj, std::string_view key,
                            std::optional<bool>& out, const std::string& path) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return Ok();
  }
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid MCP config " + path + ": field \"" + std::string{key} +
                    "\" must be a boolean");
  }
  out = b;
  return Ok();
}

Status McpConfigReadOptNumber(pike::json::View obj, std::string_view key,
                              std::optional<double>& out,
                              const std::string& path) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return Ok();
  }
  const auto d = v.AsDouble();
  if (!d.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid MCP config " + path + ": field \"" + std::string{key} +
                    "\" must be a number");
  }
  out = d;
  return Ok();
}

Status McpConfigReadOptStringArray(pike::json::View obj, std::string_view key,
                                   std::optional<std::vector<std::string>>& out,
                                   const std::string& path) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return Ok();
  }
  if (!v.IsArray()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid MCP config " + path + ": field \"" + std::string{key} +
                    "\" must be an array");
  }
  std::vector<std::string> items;
  items.reserve(v.Size());
  for (auto it = v.ArrayIter(); it.Next();) {
    const auto s = it.Value().AsString();
    if (!s.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid MCP config " + path + ": field \"" +
                      std::string{key} + "\" items must be strings");
    }
    items.emplace_back(*s);
  }
  out = std::move(items);
  return Ok();
}

Status McpConfigReadOptStringMap(
    pike::json::View obj, std::string_view key,
    std::optional<mcp_config_wire::OrderedStringMap<std::string>>& out,
    const std::string& path) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return Ok();
  }
  if (!v.IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid MCP config " + path + ": field \"" + std::string{key} +
                    "\" must be an object");
  }
  mcp_config_wire::OrderedStringMap<std::string> entries;
  for (auto it = v.ObjectIter(); it.Next();) {
    const auto s = it.Value().AsString();
    if (!s.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid MCP config " + path + ": field \"" +
                      std::string{key} + "\" values must be strings");
    }
    entries[std::string{it.Key()}] = std::string{*s};
  }
  out = std::move(entries);
  return Ok();
}

Status McpConfigDecodeOAuthWire(pike::json::View obj,
                                mcp_config_wire::McpOAuthWire& out,
                                const std::string& path) {
  if (!obj.IsObject()) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "invalid MCP config " + path + ": field \"oauth\" must be an object");
  }
  PIKE_TRY(McpConfigReadOptString(obj, "client_id", out.client_id, path));
  PIKE_TRY(
      McpConfigReadOptString(obj, "client_secret", out.client_secret, path));
  PIKE_TRY(McpConfigReadOptString(obj, "authorization_endpoint",
                                  out.authorization_endpoint, path));
  PIKE_TRY(
      McpConfigReadOptString(obj, "token_endpoint", out.token_endpoint, path));
  PIKE_TRY(McpConfigReadOptString(obj, "scope", out.scope, path));
  PIKE_TRY(McpConfigReadOptString(obj, "resource", out.resource, path));
  PIKE_TRY(
      McpConfigReadOptNumber(obj, "callback_port", out.callback_port, path));
  PIKE_TRY(McpConfigReadOptString(obj, "callback_url", out.callback_url, path));
  PIKE_TRY(McpConfigReadOptString(obj, "client_name", out.client_name, path));
  PIKE_TRY(McpConfigReadOptString(obj, "client_registration",
                                  out.client_registration, path));
  PIKE_TRY(McpConfigReadOptString(obj, "auth_server_metadata_url",
                                  out.auth_server_metadata_url, path));
  PIKE_TRY(McpConfigReadOptNumber(obj, "authorize_timeout_ms",
                                  out.authorize_timeout_ms, path));
  PIKE_TRY(McpConfigReadOptNumber(obj, "token_timeout_ms", out.token_timeout_ms,
                                  path));
  return Ok();
}

Status McpConfigDecodeServerEntryWire(pike::json::View obj,
                                      mcp_config_wire::McpServerEntryWire& out,
                                      const std::string& path) {
  if (!obj.IsObject()) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "invalid MCP config " + path + ": server entry must be a JSON object");
  }
  PIKE_TRY(McpConfigReadOptString(obj, "type", out.type, path));
  PIKE_TRY(McpConfigReadOptString(obj, "command", out.command, path));
  PIKE_TRY(McpConfigReadOptStringArray(obj, "args", out.args, path));
  PIKE_TRY(McpConfigReadOptStringMap(obj, "env", out.env, path));
  PIKE_TRY(McpConfigReadOptString(obj, "cwd", out.cwd, path));
  PIKE_TRY(McpConfigReadOptNumber(obj, "max_frame_bytes", out.max_frame_bytes,
                                  path));
  PIKE_TRY(McpConfigReadOptNumber(obj, "max_stderr_bytes", out.max_stderr_bytes,
                                  path));
  PIKE_TRY(McpConfigReadOptString(obj, "url", out.url, path));
  PIKE_TRY(McpConfigReadOptStringMap(obj, "headers", out.headers, path));
  PIKE_TRY(McpConfigReadOptNumber(obj, "max_response_bytes",
                                  out.max_response_bytes, path));
  if (const pike::json::View oauth_v = obj.Find("oauth");
      oauth_v && !oauth_v.IsNull()) {
    mcp_config_wire::McpOAuthWire oauth{};
    PIKE_TRY(McpConfigDecodeOAuthWire(oauth_v, oauth, path));
    out.oauth = std::move(oauth);
  }
  PIKE_TRY(McpConfigReadOptNumber(obj, "timeout", out.timeout, path));
  PIKE_TRY(McpConfigReadOptNumber(obj, "initialize_timeout_ms",
                                  out.initialize_timeout_ms, path));
  PIKE_TRY(McpConfigReadOptNumber(obj, "request_timeout_ms",
                                  out.request_timeout_ms, path));
  PIKE_TRY(McpConfigReadOptBool(obj, "enabled", out.enabled, path));
  PIKE_TRY(McpConfigReadOptString(obj, "exposure", out.exposure, path));
  PIKE_TRY(
      McpConfigReadOptStringMap(obj, "tool_exposure", out.tool_exposure, path));
  PIKE_TRY(McpConfigReadOptString(obj, "description", out.description, path));
  return Ok();
}

Result<mcp_config_wire::McpConfigFileWire> DecodeMcpConfigWire(
    std::string_view raw_content, const std::string& path) {
  const std::string_view content = StripUtf8Bom(raw_content);
  auto doc = pike::json::ParseDoc(content);
  if (!doc.has_value()) {
    return Fail(ErrorCode::kParseError, "failed to parse MCP config " + path +
                                            ": " + doc.error().message);
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return Fail(ErrorCode::kParseError,
                "MCP config " + path + " must be a JSON object");
  }

  // Unknown extra fields are tolerated while known field types are strictly
  // validated against the wire schema.
  mcp_config_wire::McpConfigFileWire wire{};
  PIKE_TRY(McpConfigReadOptString(root, "$schema", wire.schema, path));
  if (const pike::json::View servers_v = root.Find("mcp_servers");
      servers_v && !servers_v.IsNull()) {
    if (!servers_v.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid MCP config " + path +
                      ": field \"mcp_servers\" must be an object");
    }
    auto& servers = wire.mcp_servers.emplace();
    for (auto it = servers_v.ObjectIter(); it.Next();) {
      mcp_config_wire::McpServerEntryWire entry{};
      PIKE_TRY(McpConfigDecodeServerEntryWire(it.Value(), entry, path));
      servers[std::string{it.Key()}] = std::move(entry);
    }
  }
  return wire;
}

Result<std::chrono::milliseconds> ParsePositiveMs(double raw,
                                                  std::string_view server_name,
                                                  std::string_view field_name,
                                                  double multiplier) {
  if (!std::isfinite(raw) || raw <= 0.0) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' field \"" + std::string{field_name} +
                    "\" must be positive");
  }
  const auto ms = static_cast<std::int64_t>(std::llround(raw * multiplier));
  if (ms <= 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' field \"" + std::string{field_name} +
                    "\" must be positive");
  }
  return std::chrono::milliseconds{ms};
}

Result<std::size_t> ParsePositiveSize(double raw, std::string_view server_name,
                                      std::string_view field_name) {
  if (!std::isfinite(raw) || raw <= 0.0 || std::trunc(raw) != raw) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' field \"" + std::string{field_name} +
                    "\" must be a positive integer");
  }
  return static_cast<std::size_t>(raw);
}

std::string ExpandOptional(const std::optional<std::string>& value) {
  return value.has_value() ? ExpandMcpEnvVars(*value) : std::string{};
}

Result<McpOAuthConfig> DecodeOAuthWire(const mcp_config_wire::McpOAuthWire& w,
                                       std::string_view server_name) {
  McpOAuthConfig oauth;
  oauth.client_id = ExpandOptional(w.client_id);
  oauth.client_secret = ExpandOptional(w.client_secret);
  oauth.authorization_endpoint = ExpandOptional(w.authorization_endpoint);
  oauth.token_endpoint = ExpandOptional(w.token_endpoint);
  oauth.scope = ExpandOptional(w.scope);
  oauth.resource = ExpandOptional(w.resource);
  oauth.callback_url = ExpandOptional(w.callback_url);
  oauth.client_name = ExpandOptional(w.client_name);
  oauth.client_registration = ExpandOptional(w.client_registration);
  oauth.auth_server_metadata_url = ExpandOptional(w.auth_server_metadata_url);

  if (w.client_registration.has_value() &&
      oauth.client_registration != "auto" &&
      oauth.client_registration != "dcr") {
    if (oauth.client_registration != "cimd") {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"client_registration\" must be \"auto\", "
                      "\"dcr\", or \"cimd\"");
    }
    if (w.client_id.has_value() || w.client_name.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth.client_registration \"cimd\" cannot be combined "
                      "with oauth.client_id or oauth.client_name");
    }
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth.client_registration \"cimd\" is not supported: "
                    "there are no Client ID Metadata Documents");
  }

  if (oauth.client_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"client_id\"");
  }
  if (oauth.authorization_endpoint.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"authorization_endpoint\"");
  }
  if (oauth.token_endpoint.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"token_endpoint\"");
  }
  if (w.callback_port.has_value()) {
    const double v = *w.callback_port;
    if (!std::isfinite(v) || v < 1.0 || v > 65535.0 || std::trunc(v) != v) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"callback_port\" must be in 1..65535");
    }
    oauth.callback_port = static_cast<std::uint16_t>(v);
  }
  if (w.callback_url.has_value()) {
    const auto parsed = ParseHttpUrl(oauth.callback_url);
    const bool valid_loopback =
        parsed.has_value() && parsed->scheme == "http" &&
        IsLoopbackHost(parsed->host) &&
        parsed->path_and_rest.find_first_of("?#") == std::string_view::npos;
    if (!valid_loopback) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + std::string{server_name} +
              "' oauth \"callback_url\" must be an http URI on localhost, "
              "127.0.0.1, or [::1] without query or fragment");
    }
    if (parsed->port.has_value() && oauth.callback_port.has_value() &&
        *parsed->port != *oauth.callback_port) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"callback_url\" and \"callback_port\" name "
                      "different ports");
    }
  }
  if (w.client_name.has_value() && !HasNonWhitespace(oauth.client_name)) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth \"client_name\" must be a non-empty string");
  }
  if (w.auth_server_metadata_url.has_value()) {
    const auto parsed = ParseHttpUrl(oauth.auth_server_metadata_url);
    const bool valid_meta =
        parsed.has_value() &&
        (parsed->scheme == "https" ||
         (parsed->scheme == "http" && IsLoopbackHost(parsed->host)));
    if (!valid_meta) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"auth_server_metadata_url\" must be an https "
                      "URL, or http on localhost, 127.0.0.1, or [::1]");
    }
  }
  if (w.authorize_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(oauth.authorize_timeout,
                          ParsePositiveMs(*w.authorize_timeout_ms, server_name,
                                          "oauth.authorize_timeout_ms", 1.0));
  }
  if (w.token_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(oauth.token_timeout,
                          ParsePositiveMs(*w.token_timeout_ms, server_name,
                                          "oauth.token_timeout_ms", 1.0));
  }
  return oauth;
}

Result<std::vector<std::pair<std::string, ToolExposure>>> DecodeToolExposureMap(
    const mcp_config_wire::OrderedStringMap<std::string>& wire_map) {
  std::vector<std::pair<std::string, ToolExposure>> entries;
  entries.reserve(wire_map.size());
  for (const auto& [pattern, val] : wire_map) {
    PIKE_ASSIGN_OR_RETURN(const ToolExposure exp, ParseToolExposure(val));
    entries.emplace_back(pattern, exp);
  }
  return entries;
}

struct ParsedServerPolicy {
  std::optional<bool> enabled{};
  std::optional<ToolExposure> exposure{};
  std::optional<std::vector<std::pair<std::string, ToolExposure>>>
      tool_exposure{};
  std::optional<std::string> description{};
};

struct ParsedPolicyOverride {
  std::string name{};
  ParsedServerPolicy policy{};
  std::string source_path{};
};

struct ParsedFileResult {
  McpConfig config{};
  std::vector<ParsedPolicyOverride> overrides{};
};

bool IsOverrideOnlyEntry(
    const mcp_config_wire::McpServerEntryWire& entry) noexcept {
  return !entry.type.has_value() && !entry.command.has_value() &&
         !entry.url.has_value();
}

bool HasDisallowedOverrideFields(
    const mcp_config_wire::McpServerEntryWire& entry) noexcept {
  return entry.args.has_value() || entry.env.has_value() ||
         entry.cwd.has_value() || entry.max_frame_bytes.has_value() ||
         entry.max_stderr_bytes.has_value() || entry.headers.has_value() ||
         entry.max_response_bytes.has_value() || entry.oauth.has_value() ||
         entry.timeout.has_value() || entry.initialize_timeout_ms.has_value() ||
         entry.request_timeout_ms.has_value();
}

Result<ParsedServerPolicy> DecodeServerPolicy(
    const mcp_config_wire::McpServerEntryWire& entry) {
  ParsedServerPolicy policy;
  policy.enabled = entry.enabled;
  if (entry.exposure.has_value()) {
    PIKE_ASSIGN_OR_RETURN(policy.exposure, ParseToolExposure(*entry.exposure));
  }
  if (entry.tool_exposure.has_value()) {
    PIKE_ASSIGN_OR_RETURN(policy.tool_exposure,
                          DecodeToolExposureMap(*entry.tool_exposure));
  }
  if (entry.description.has_value()) {
    policy.description = ExpandMcpEnvVars(*entry.description);
  }
  return policy;
}

Result<McpTransport> DecodeServerTransport(
    const mcp_config_wire::McpServerEntryWire& entry, const std::string& name) {
  if (entry.type.has_value()) {
    const std::string& t = *entry.type;
    if (t == "sse") {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name +
                      "' uses deprecated transport 'sse'; use Streamable "
                      "HTTP ('http') or 'stdio'");
    }
    if (t == "stdio") {
      return McpTransport::kStdio;
    }
    if (t == "http" || t == "streamable-http") {
      return McpTransport::kHttp;
    }
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' uses unsupported transport '" + t +
                    "' (supported: stdio, http)");
  }
  return entry.url.has_value() ? McpTransport::kHttp : McpTransport::kStdio;
}

Status DecodeStdioServerWire(
    const mcp_config_wire::McpServerEntryWire& entry, const std::string& name,
    const std::optional<std::chrono::milliseconds>& timeout_sec_ms,
    McpServerDefinition& def) {
  if (entry.url.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"url\" but uses stdio transport");
  }
  if (entry.oauth.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"oauth\" but uses stdio transport");
  }
  if (entry.headers.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"headers\" which is only supported on http");
  }
  if (entry.max_response_bytes.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"max_response_bytes\" which is only supported on "
                    "http");
  }
  if (!entry.command.has_value() || entry.command->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' is missing \"command\"");
  }

  def.stdio.name = name;
  def.stdio.argv.push_back(ExpandMcpEnvVars(*entry.command));
  if (entry.args.has_value()) {
    def.stdio.argv.reserve(1 + entry.args->size());
    for (const std::string& item : *entry.args) {
      def.stdio.argv.push_back(ExpandMcpEnvVars(item));
    }
  }
  if (entry.env.has_value()) {
    def.stdio.env.reserve(entry.env->size());
    for (const auto& [k, v] : *entry.env) {
      def.stdio.env.emplace_back(k, ExpandMcpEnvVars(v));
    }
  }
  if (entry.cwd.has_value()) {
    def.stdio.cwd = ExpandMcpEnvVars(*entry.cwd);
  }
  if (timeout_sec_ms.has_value()) {
    def.stdio.request_timeout = *timeout_sec_ms;
    def.stdio.initialize_timeout =
        std::min(*timeout_sec_ms, kMaxDerivedInitTimeout);
  }
  if (entry.initialize_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.initialize_timeout,
                          ParsePositiveMs(*entry.initialize_timeout_ms, name,
                                          "initialize_timeout_ms", 1.0));
  }
  if (entry.request_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.request_timeout,
                          ParsePositiveMs(*entry.request_timeout_ms, name,
                                          "request_timeout_ms", 1.0));
  }
  if (entry.max_frame_bytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        def.stdio.max_frame_bytes,
        ParsePositiveSize(*entry.max_frame_bytes, name, "max_frame_bytes"));
  }
  if (entry.max_stderr_bytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        def.stdio.max_stderr_bytes,
        ParsePositiveSize(*entry.max_stderr_bytes, name, "max_stderr_bytes"));
  }
  return Ok();
}

Status RejectStdioOnlyFieldsOnHttp(
    const mcp_config_wire::McpServerEntryWire& entry, const std::string& name) {
  if (entry.command.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' uses http transport and must not set \"command\"");
  }
  if (entry.args.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"args\" which is only supported on stdio");
  }
  if (entry.env.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"env\" which is only supported on stdio");
  }
  if (entry.cwd.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"cwd\" which is only supported on stdio");
  }
  if (entry.max_frame_bytes.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"max_frame_bytes\" which is only supported on "
                    "stdio");
  }
  if (entry.max_stderr_bytes.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"max_stderr_bytes\" which is only supported on "
                    "stdio");
  }
  return Ok();
}

Status DecodeHttpServerWire(
    const mcp_config_wire::McpServerEntryWire& entry, const std::string& name,
    const std::optional<std::chrono::milliseconds>& timeout_sec_ms,
    McpServerDefinition& def) {
  PIKE_TRY(RejectStdioOnlyFieldsOnHttp(entry, name));
  if (!entry.url.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' needs an http(s) \"url\"");
  }
  const std::string expanded_url = ExpandMcpEnvVars(*entry.url);
  if (!IsHttpUrl(expanded_url)) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' needs an http(s) \"url\"");
  }

  def.http.name = name;
  def.http.url = expanded_url;
  if (entry.headers.has_value()) {
    def.http.headers.reserve(entry.headers->size());
    for (const auto& [k, v] : *entry.headers) {
      def.http.headers.emplace_back(k, ExpandMcpEnvVars(v));
    }
  }
  if (timeout_sec_ms.has_value()) {
    def.http.request_timeout = *timeout_sec_ms;
    def.http.initialize_timeout =
        std::min(*timeout_sec_ms, kMaxDerivedInitTimeout);
  }
  if (entry.initialize_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.initialize_timeout,
                          ParsePositiveMs(*entry.initialize_timeout_ms, name,
                                          "initialize_timeout_ms", 1.0));
  }
  if (entry.request_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.request_timeout,
                          ParsePositiveMs(*entry.request_timeout_ms, name,
                                          "request_timeout_ms", 1.0));
  }
  if (entry.max_response_bytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.max_response_bytes,
                          ParsePositiveSize(*entry.max_response_bytes, name,
                                            "max_response_bytes"));
  }
  if (entry.oauth.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.oauth, DecodeOAuthWire(*entry.oauth, name));
  }
  return Ok();
}

Status DecodeSingleServerEntry(const std::string& name,
                               const mcp_config_wire::McpServerEntryWire& entry,
                               const std::string& path, McpConfigScope scope,
                               bool allow_override_only,
                               ParsedFileResult& result) {
  if (!IsValidMcpServerName(name)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "MCP config server '" + name + "' must match [A-Za-z0-9_-]{1,64}");
  }

  PIKE_ASSIGN_OR_RETURN(ParsedServerPolicy policy, DecodeServerPolicy(entry));

  if (IsOverrideOnlyEntry(entry)) {
    const bool has_policy =
        policy.enabled.has_value() || policy.exposure.has_value() ||
        policy.tool_exposure.has_value() || policy.description.has_value();
    if (allow_override_only && has_policy) {
      if (HasDisallowedOverrideFields(entry)) {
        return Fail(
            ErrorCode::kInvalidArgument,
            "MCP config server '" + name +
                "' override can only set enabled, exposure, tool_exposure, or "
                "description");
      }
      result.overrides.push_back(ParsedPolicyOverride{
          .name = name,
          .policy = std::move(policy),
          .source_path = path,
      });
      return Ok();
    }
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' must set either \"command\" (stdio) or \"url\" (http)");
  }

  PIKE_ASSIGN_OR_RETURN(const McpTransport transport,
                        DecodeServerTransport(entry, name));

  McpServerDefinition def;
  def.transport = transport;
  def.enabled = policy.enabled.value_or(true);
  def.exposure = policy.exposure.value_or(ToolExposure::kDeferred);
  if (policy.tool_exposure.has_value()) {
    def.tool_exposure = std::move(*policy.tool_exposure);
  }
  if (policy.description.has_value()) {
    def.description = std::move(*policy.description);
  }
  def.scope = scope;
  def.source_path = path;

  std::optional<std::chrono::milliseconds> timeout_sec_ms{};
  if (entry.timeout.has_value()) {
    PIKE_ASSIGN_OR_RETURN(timeout_sec_ms, ParsePositiveMs(*entry.timeout, name,
                                                          "timeout", 1000.0));
  }

  if (transport == McpTransport::kStdio) {
    PIKE_TRY(DecodeStdioServerWire(entry, name, timeout_sec_ms, def));
  } else {
    PIKE_TRY(DecodeHttpServerWire(entry, name, timeout_sec_ms, def));
  }

  result.config.servers.push_back(std::move(def));
  return Ok();
}

Result<ParsedFileResult> ParseSingleMcpFile(const std::string& path,
                                            LookupMode mode,
                                            McpConfigScope scope,
                                            bool allow_override_only) {
  ParsedFileResult result;
  PIKE_ASSIGN_OR_RETURN(const std::string content, ReadConfigFile(path, mode));
  if (content.empty()) {
    return result;
  }
  result.config.source_path = path;

  PIKE_ASSIGN_OR_RETURN(const mcp_config_wire::McpConfigFileWire wire,
                        DecodeMcpConfigWire(content, path));

  if (!wire.mcp_servers.has_value()) {
    return result;
  }
  for (const auto& [name, entry] : *wire.mcp_servers) {
    PIKE_TRY(DecodeSingleServerEntry(name, entry, path, scope,
                                     allow_override_only, result));
  }
  return result;
}

Status ValidateNamespaceUniqueness(const McpConfig& config) {
  std::unordered_map<std::string, std::string> ns_to_name;
  for (const McpServerDefinition& server : config.servers) {
    const std::string ns = McpNamespace(server.Name());
    const auto [it, inserted] = ns_to_name.emplace(ns, server.Name());
    if (!inserted && it->second != server.Name()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP servers '" + it->second + "' and '" + server.Name() +
                      "' collide on namespace '" + ns + "'");
    }
  }
  return Ok();
}

mcp_config_wire::OrderedStringMap<mcp_config_wire::McpServerEntryWire>&
EnsureServersMap(mcp_config_wire::McpConfigFileWire& wire) {
  if (!wire.mcp_servers.has_value()) {
    return wire.mcp_servers.emplace();
  }
  return *wire.mcp_servers;
}

Result<mcp_config_wire::McpConfigFileWire> ReadOrCreateConfigWire(
    const std::string& path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content,
                        ReadConfigFile(path, LookupMode::kImplicit));
  mcp_config_wire::McpConfigFileWire wire{};
  if (!content.empty()) {
    PIKE_ASSIGN_OR_RETURN(wire, DecodeMcpConfigWire(content, path));
  }
  if (!wire.mcp_servers.has_value()) {
    wire.mcp_servers.emplace();
  }
  return wire;
}

void McpConfigWriteOptNumber(pike::json::Writer& w, std::string_view key,
                             const std::optional<double>& value) {
  if (!value.has_value()) {
    return;
  }
  const double v = *value;
  if (std::isfinite(v) && std::trunc(v) == v && v >= -9007199254740992.0 &&
      v <= 9007199254740992.0) {
    w.Field(key, static_cast<std::int64_t>(v));
  } else {
    w.Field(key, v);
  }
}

void McpConfigWriteOptStringMap(
    pike::json::Writer& w, std::string_view key,
    const std::optional<mcp_config_wire::OrderedStringMap<std::string>>& map) {
  if (!map.has_value()) {
    return;
  }
  w.BeginObject(key);
  for (const auto& [k, v] : *map) {
    w.Field(k, v);
  }
  w.EndObject();
}

void McpConfigWriteOAuthWire(pike::json::Writer& w,
                             const mcp_config_wire::McpOAuthWire& o) {
  w.BeginObject("oauth");
  w.OptField("client_id", o.client_id);
  w.OptField("client_secret", o.client_secret);
  w.OptField("authorization_endpoint", o.authorization_endpoint);
  w.OptField("token_endpoint", o.token_endpoint);
  w.OptField("scope", o.scope);
  w.OptField("resource", o.resource);
  McpConfigWriteOptNumber(w, "callback_port", o.callback_port);
  w.OptField("callback_url", o.callback_url);
  w.OptField("client_name", o.client_name);
  w.OptField("client_registration", o.client_registration);
  w.OptField("auth_server_metadata_url", o.auth_server_metadata_url);
  McpConfigWriteOptNumber(w, "authorize_timeout_ms", o.authorize_timeout_ms);
  McpConfigWriteOptNumber(w, "token_timeout_ms", o.token_timeout_ms);
  w.EndObject();
}

void McpConfigWriteServerEntryWire(
    pike::json::Writer& w, std::string_view name,
    const mcp_config_wire::McpServerEntryWire& entry) {
  w.BeginObject(name);
  w.OptField("type", entry.type);
  w.OptField("command", entry.command);
  if (entry.args.has_value()) {
    w.StrArrayField("args", *entry.args);
  }
  McpConfigWriteOptStringMap(w, "env", entry.env);
  w.OptField("cwd", entry.cwd);
  McpConfigWriteOptNumber(w, "max_frame_bytes", entry.max_frame_bytes);
  McpConfigWriteOptNumber(w, "max_stderr_bytes", entry.max_stderr_bytes);
  w.OptField("url", entry.url);
  McpConfigWriteOptStringMap(w, "headers", entry.headers);
  McpConfigWriteOptNumber(w, "max_response_bytes", entry.max_response_bytes);
  if (entry.oauth.has_value()) {
    McpConfigWriteOAuthWire(w, *entry.oauth);
  }
  McpConfigWriteOptNumber(w, "timeout", entry.timeout);
  McpConfigWriteOptNumber(w, "initialize_timeout_ms",
                          entry.initialize_timeout_ms);
  McpConfigWriteOptNumber(w, "request_timeout_ms", entry.request_timeout_ms);
  w.OptField("enabled", entry.enabled);
  w.OptField("exposure", entry.exposure);
  McpConfigWriteOptStringMap(w, "tool_exposure", entry.tool_exposure);
  w.OptField("description", entry.description);
  w.EndObject();
}

Status WriteConfigWire(const std::string& path,
                       const mcp_config_wire::McpConfigFileWire& wire) {
  pike::json::Writer w;
  w.BeginObject();
  w.OptField("$schema", wire.schema);
  if (wire.mcp_servers.has_value()) {
    w.BeginObject("mcp_servers");
    for (const auto& [name, entry] : *wire.mcp_servers) {
      McpConfigWriteServerEntryWire(w, name, entry);
    }
    w.EndObject();
  }
  w.EndObject();
  std::string out = w.FinishPretty();
  if (out.empty()) {
    return Fail(ErrorCode::kInternal, "failed to serialize MCP config");
  }
  out.push_back('\n');
  return WriteConfigFileAtomic(path, out);
}

Status MergeProjectMcpConfig(McpConfig& merged,
                             ParsedFileResult project_parsed) {
  if (project_parsed.config.source_path.empty()) {
    return Ok();
  }
  if (merged.source_path.empty()) {
    merged.source_path = project_parsed.config.source_path;
  }
  for (McpServerDefinition& server : project_parsed.config.servers) {
    auto it = std::find_if(merged.servers.begin(), merged.servers.end(),
                           [&](const McpServerDefinition& existing) {
                             return existing.Name() == server.Name();
                           });
    if (it != merged.servers.end()) {
      *it = std::move(server);
    } else {
      merged.servers.push_back(std::move(server));
    }
  }
  for (ParsedPolicyOverride& ov : project_parsed.overrides) {
    auto it = std::find_if(merged.servers.begin(), merged.servers.end(),
                           [&](const McpServerDefinition& existing) {
                             return existing.Name() == ov.name;
                           });
    if (it == merged.servers.end()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "project MCP override '" + ov.name +
                      "' does not match any user-level MCP server");
    }
    if (const auto en = ov.policy.enabled; en.has_value()) {
      it->enabled = *en;
    }
    if (const auto exp = ov.policy.exposure; exp.has_value()) {
      it->exposure = *exp;
    }
    if (auto& te = ov.policy.tool_exposure; te.has_value()) {
      it->tool_exposure = std::move(*te);
    }
    if (auto& desc = ov.policy.description; desc.has_value()) {
      it->description = std::move(*desc);
    }
    it->override_path = ov.source_path;
  }
  return Ok();
}

void PopulateTimeoutWireFields(std::chrono::milliseconds initialize_timeout,
                               std::chrono::milliseconds request_timeout,
                               mcp_config_wire::McpServerEntryWire& entry) {
  std::chrono::milliseconds implied_init = kDefaultInitTimeout;
  if (request_timeout != kDefaultRequestTimeout) {
    entry.timeout = static_cast<double>(request_timeout.count()) / 1000.0;
    implied_init = std::min(request_timeout, kMaxDerivedInitTimeout);
  }
  if (initialize_timeout != implied_init) {
    entry.initialize_timeout_ms =
        static_cast<double>(initialize_timeout.count());
  }
}

mcp_config_wire::McpOAuthWire BuildOAuthWire(const McpOAuthConfig& o) {
  mcp_config_wire::McpOAuthWire wire{};
  wire.client_id = o.client_id;
  if (!o.client_secret.empty()) {
    wire.client_secret = o.client_secret;
  }
  wire.authorization_endpoint = o.authorization_endpoint;
  wire.token_endpoint = o.token_endpoint;
  if (!o.scope.empty()) {
    wire.scope = o.scope;
  }
  if (!o.resource.empty()) {
    wire.resource = o.resource;
  }
  if (o.callback_port.has_value()) {
    wire.callback_port = static_cast<double>(*o.callback_port);
  }
  if (!o.callback_url.empty()) {
    wire.callback_url = o.callback_url;
  }
  if (!o.client_name.empty()) {
    wire.client_name = o.client_name;
  }
  if (!o.client_registration.empty()) {
    wire.client_registration = o.client_registration;
  }
  if (!o.auth_server_metadata_url.empty()) {
    wire.auth_server_metadata_url = o.auth_server_metadata_url;
  }
  if (o.authorize_timeout != kDefaultAuthorizeTimeout) {
    wire.authorize_timeout_ms =
        static_cast<double>(o.authorize_timeout.count());
  }
  if (o.token_timeout != kDefaultTokenTimeout) {
    wire.token_timeout_ms = static_cast<double>(o.token_timeout.count());
  }
  return wire;
}

Result<mcp_config_wire::McpServerEntryWire> BuildStdioServerWire(
    const McpServerConfig& stdio) {
  if (stdio.argv.empty() || stdio.argv[0].empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "stdio MCP server requires a command");
  }
  mcp_config_wire::McpServerEntryWire entry{};
  entry.command = stdio.argv[0];
  if (stdio.argv.size() > 1) {
    entry.args.emplace(stdio.argv.begin() + 1, stdio.argv.end());
  }
  if (!stdio.env.empty()) {
    auto& env_map = entry.env.emplace();
    for (const auto& [k, v] : stdio.env) {
      env_map[k] = v;
    }
  }
  if (!stdio.cwd.empty()) {
    entry.cwd = stdio.cwd;
  }
  PopulateTimeoutWireFields(stdio.initialize_timeout, stdio.request_timeout,
                            entry);
  if (stdio.max_frame_bytes != kDefaultMaxMcpFrameBytes) {
    entry.max_frame_bytes = static_cast<double>(stdio.max_frame_bytes);
  }
  if (stdio.max_stderr_bytes != kDefaultMaxStderrBytes) {
    entry.max_stderr_bytes = static_cast<double>(stdio.max_stderr_bytes);
  }
  return entry;
}

Result<mcp_config_wire::McpServerEntryWire> BuildHttpServerWire(
    const McpHttpServerConfig& http) {
  if (!IsHttpUrl(http.url)) {
    return Fail(ErrorCode::kInvalidArgument,
                "http MCP server requires an http(s) url");
  }
  mcp_config_wire::McpServerEntryWire entry{};
  entry.type = "http";
  entry.url = http.url;
  if (!http.headers.empty()) {
    auto& hdr_map = entry.headers.emplace();
    for (const auto& [k, v] : http.headers) {
      hdr_map[k] = v;
    }
  }
  PopulateTimeoutWireFields(http.initialize_timeout, http.request_timeout,
                            entry);
  if (http.max_response_bytes != kDefaultMaxResponseBytes) {
    entry.max_response_bytes = static_cast<double>(http.max_response_bytes);
  }
  if (http.oauth.has_value()) {
    entry.oauth = BuildOAuthWire(*http.oauth);
  }
  return entry;
}

}  // namespace

Result<ToolExposure> ParseToolExposure(std::string_view text) {
  if (text == "deferred") {
    return ToolExposure::kDeferred;
  }
  if (text == "direct") {
    return ToolExposure::kDirect;
  }
  if (text == "hidden") {
    return ToolExposure::kHidden;
  }
  return Fail(ErrorCode::kInvalidArgument,
              "invalid MCP exposure '" + std::string{text} +
                  "' (expected deferred, direct, or hidden)");
}

std::string_view ToolExposureToString(ToolExposure exposure) noexcept {
  switch (exposure) {
    case ToolExposure::kDirect:
      return "direct";
    case ToolExposure::kDeferred:
      return "deferred";
    case ToolExposure::kHidden:
      return "hidden";
    case ToolExposure::kModelOnly:
      return "direct";
  }
  return "deferred";
}

Result<McpConfig> LoadMcpConfigFile(const std::string& path,
                                    McpConfigScope scope) {
  PIKE_ASSIGN_OR_RETURN(
      ParsedFileResult parsed,
      ParseSingleMcpFile(path, LookupMode::kExplicit, scope, false));
  PIKE_TRY(ValidateNamespaceUniqueness(parsed.config));
  return std::move(parsed.config);
}

Result<McpConfig> LoadMcpConfig(const LoadMcpConfigOptions& options) {
  if (const char* explicit_path = std::getenv("PIKE_MCP_CONFIG");
      explicit_path != nullptr && explicit_path[0] != '\0') {
    return LoadMcpConfigFile(explicit_path, McpConfigScope::kExplicit);
  }

  McpConfig merged;
  const auto config_dir = pike::config::ResolveConfigDir(options.config_dir);
  if (config_dir.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        ParsedFileResult user_parsed,
        ParseSingleMcpFile(pike::config::UserMcpConfigPath(*config_dir),
                           LookupMode::kImplicit, McpConfigScope::kUser,
                           false));
    merged = std::move(user_parsed.config);
  }

  if (options.project_trusted && !options.cwd.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        ParsedFileResult project_parsed,
        ParseSingleMcpFile(pike::config::ProjectMcpConfigPath(options.cwd),
                           LookupMode::kImplicit, McpConfigScope::kProject,
                           true));
    PIKE_TRY(MergeProjectMcpConfig(merged, std::move(project_parsed)));
  }

  PIKE_TRY(ValidateNamespaceUniqueness(merged));
  return merged;
}

Status AddMcpServerConfig(const std::string& path,
                          const McpServerDefinition& server) {
  if (!IsValidMcpServerName(server.Name())) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP server name '" + server.Name() +
                    "' must match [A-Za-z0-9_-]{1,64}");
  }
  PIKE_ASSIGN_OR_RETURN(mcp_config_wire::McpConfigFileWire wire,
                        ReadOrCreateConfigWire(path));

  PIKE_ASSIGN_OR_RETURN(mcp_config_wire::McpServerEntryWire entry,
                        server.transport == McpTransport::kStdio
                            ? BuildStdioServerWire(server.stdio)
                            : BuildHttpServerWire(server.http));

  if (!server.enabled) {
    entry.enabled = false;
  }
  if (server.exposure != ToolExposure::kDeferred) {
    entry.exposure = std::string{ToolExposureToString(server.exposure)};
  }
  if (!server.tool_exposure.empty()) {
    auto& te_map = entry.tool_exposure.emplace();
    for (const auto& [pat, exp] : server.tool_exposure) {
      te_map[pat] = std::string{ToolExposureToString(exp)};
    }
  }
  if (!server.description.empty()) {
    entry.description = server.description;
  }

  EnsureServersMap(wire)[server.Name()] = std::move(entry);
  return WriteConfigWire(path, wire);
}

Result<bool> RemoveMcpServerConfig(const std::string& path,
                                   std::string_view server_name) {
  PIKE_ASSIGN_OR_RETURN(mcp_config_wire::McpConfigFileWire wire,
                        ReadOrCreateConfigWire(path));
  auto& servers = EnsureServersMap(wire);
  const auto it = servers.find(std::string{server_name});
  if (it == servers.end()) {
    return false;
  }
  servers.erase(it);
  PIKE_TRY(WriteConfigWire(path, wire));
  return true;
}

Status UpdateMcpServerConfig(const std::string& path,
                             std::string_view server_name,
                             std::optional<bool> enabled,
                             std::optional<ToolExposure> exposure,
                             bool allow_override_entry) {
  PIKE_ASSIGN_OR_RETURN(mcp_config_wire::McpConfigFileWire wire,
                        ReadOrCreateConfigWire(path));
  auto& servers = EnsureServersMap(wire);
  const std::string key{server_name};
  auto it = servers.find(key);
  if (it == servers.end()) {
    if (!allow_override_entry) {
      return Fail(ErrorCode::kNotFound,
                  "MCP server '" + key + "' not found in " + path);
    }
    servers[key] = mcp_config_wire::McpServerEntryWire{};
    it = servers.find(key);
  }
  auto& entry = it->second;
  const bool keep_defaults = IsOverrideOnlyEntry(entry);
  if (enabled.has_value()) {
    if (*enabled && !keep_defaults) {
      entry.enabled.reset();
    } else {
      entry.enabled = enabled;
    }
  }
  if (exposure.has_value()) {
    if (*exposure == ToolExposure::kDeferred && !keep_defaults) {
      entry.exposure.reset();
    } else {
      entry.exposure = std::string{ToolExposureToString(*exposure)};
    }
  }
  return WriteConfigWire(path, wire);
}

}  // namespace pike::tools
