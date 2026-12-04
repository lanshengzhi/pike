#include "pike/tools/McpConfig.hpp"

#include "McpPeer.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tools::mcp_config_wire {

struct JsonNumber {
  double value{0.0};
};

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
    return std::ranges::find_if(
        entries_, [key](const Entry& e) { return e.first == key; });
  }
  ConstIterator find(std::string_view key) const noexcept {
    return std::ranges::find_if(
        entries_, [key](const Entry& e) { return e.first == key; });
  }

  V& operator[](const std::string& key) {
    if (auto it = find(key); it != entries_.end()) return it->second;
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
  std::optional<JsonNumber> callback_port{};
  std::optional<std::string> callback_url{};
  std::optional<std::string> client_name{};
  std::optional<std::string> client_registration{};
  std::optional<std::string> auth_server_metadata_url{};
  std::optional<JsonNumber> authorize_timeout_ms{};
  std::optional<JsonNumber> token_timeout_ms{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::tuple{
        Field("client_id", &McpOAuthWire::client_id),
        Field("client_secret", &McpOAuthWire::client_secret),
        Field("authorization_endpoint", &McpOAuthWire::authorization_endpoint),
        Field("token_endpoint", &McpOAuthWire::token_endpoint),
        Field("scope", &McpOAuthWire::scope),
        Field("resource", &McpOAuthWire::resource),
        Field("callback_port", &McpOAuthWire::callback_port),
        Field("callback_url", &McpOAuthWire::callback_url),
        Field("client_name", &McpOAuthWire::client_name),
        Field("client_registration", &McpOAuthWire::client_registration),
        Field("auth_server_metadata_url",
              &McpOAuthWire::auth_server_metadata_url),
        Field("authorize_timeout_ms", &McpOAuthWire::authorize_timeout_ms),
        Field("token_timeout_ms", &McpOAuthWire::token_timeout_ms),
    };
  }
};

struct McpServerEntryWire {
  std::optional<std::string> type{};
  std::optional<std::string> command{};
  std::optional<std::vector<std::string>> args{};
  std::optional<OrderedStringMap<std::string>> env{};
  std::optional<std::string> cwd{};
  std::optional<JsonNumber> max_frame_bytes{};
  std::optional<JsonNumber> max_stderr_bytes{};
  std::optional<std::string> url{};
  std::optional<OrderedStringMap<std::string>> headers{};
  std::optional<JsonNumber> max_response_bytes{};
  std::optional<McpOAuthWire> oauth{};
  std::optional<JsonNumber> timeout{};
  std::optional<JsonNumber> initialize_timeout_ms{};
  std::optional<JsonNumber> request_timeout_ms{};
  std::optional<bool> enabled{};
  std::optional<std::string> exposure{};
  std::optional<OrderedStringMap<std::string>> tool_exposure{};
  std::optional<std::string> description{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::tuple{
        Field("type", &McpServerEntryWire::type),
        Field("command", &McpServerEntryWire::command),
        Field("args", &McpServerEntryWire::args),
        Field("env", &McpServerEntryWire::env),
        Field("cwd", &McpServerEntryWire::cwd),
        Field("max_frame_bytes", &McpServerEntryWire::max_frame_bytes),
        Field("max_stderr_bytes", &McpServerEntryWire::max_stderr_bytes),
        Field("url", &McpServerEntryWire::url),
        Field("headers", &McpServerEntryWire::headers),
        Field("max_response_bytes", &McpServerEntryWire::max_response_bytes),
        Field("oauth", &McpServerEntryWire::oauth),
        Field("timeout", &McpServerEntryWire::timeout),
        Field("initialize_timeout_ms",
              &McpServerEntryWire::initialize_timeout_ms),
        Field("request_timeout_ms", &McpServerEntryWire::request_timeout_ms),
        Field("enabled", &McpServerEntryWire::enabled),
        Field("exposure", &McpServerEntryWire::exposure),
        Field("tool_exposure", &McpServerEntryWire::tool_exposure),
        Field("description", &McpServerEntryWire::description),
    };
  }
};

struct McpConfigFileWire {
  std::optional<std::string> schema{};
  std::optional<OrderedStringMap<McpServerEntryWire>> mcp_servers{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::tuple{
        Field("$schema", &McpConfigFileWire::schema),
        Field("mcp_servers", &McpConfigFileWire::mcp_servers),
    };
  }
};

}  // namespace pike::tools::mcp_config_wire

namespace pike::json {

template <>
struct JsonValueCodec<pike::tools::mcp_config_wire::JsonNumber> {
  static Status Decode(View val,
                       pike::tools::mcp_config_wire::JsonNumber& out) {
    const auto d = val.AsDouble();
    if (!d.has_value() || !std::isfinite(*d)) {
      return Fail(ErrorCode::kInvalidArgument, "must be a number");
    }
    out.value = *d;
    return Ok();
  }

  static void Encode(Writer& writer,
                     const pike::tools::mcp_config_wire::JsonNumber& val) {
    const double v = val.value;
    if (std::isfinite(v) && std::trunc(v) == v && v >= -9007199254740992.0 &&
        v <= 9007199254740992.0) {
      writer.Elem(static_cast<std::int64_t>(v));
    } else {
      writer.Elem(v);
    }
  }
};

template <typename V>
struct JsonValueCodec<pike::tools::mcp_config_wire::OrderedStringMap<V>> {
  static Status Decode(View val,
                       pike::tools::mcp_config_wire::OrderedStringMap<V>& out) {
    if (!val.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument, "must be an object");
    }
    pike::tools::mcp_config_wire::OrderedStringMap<V> parsed;
    const DecodePolicy policy{.unknown_keys = UnknownKeyPolicy::kIgnore};
    for (auto it = val.ObjectIter(); it.Next();) {
      V item{};
      PIKE_TRY(FromJson(it.Value(), item, policy));
      parsed[std::string{it.Key()}] = std::move(item);
    }
    out = std::move(parsed);
    return Ok();
  }

  static void Encode(
      Writer& writer,
      const pike::tools::mcp_config_wire::OrderedStringMap<V>& map) {
    writer.BeginObject();
    for (const auto& [k, v] : map) {
      writer.Key(k);
      ToJson(writer, v);
    }
    writer.EndObject();
  }
};

}  // namespace pike::json

namespace pike::tools {
namespace {

using mcp_config_wire::JsonNumber;
using mcp_config_wire::McpConfigFileWire;
using mcp_config_wire::McpOAuthWire;
using mcp_config_wire::McpServerEntryWire;

mcp_config_wire::OrderedStringMap<McpServerEntryWire>& EnsureServersMap(
    McpConfigFileWire& wire) {
  return wire.mcp_servers.has_value() ? *wire.mcp_servers
                                      : wire.mcp_servers.emplace();
}

constexpr std::chrono::milliseconds kDefaultInitTimeout{10000};
constexpr std::chrono::milliseconds kDefaultRequestTimeout{60000};
constexpr std::chrono::milliseconds kMaxDerivedInitTimeout{30000};
constexpr std::chrono::milliseconds kDefaultAuthorizeTimeout{300000};
constexpr std::chrono::milliseconds kDefaultTokenTimeout{30000};
constexpr std::size_t kDefaultMaxStderrBytes = 64u << 10;
constexpr std::size_t kDefaultMaxResponseBytes = 4u << 20;

enum class LookupMode : std::uint8_t { kImplicit, kExplicit };

std::string ExpandMcpEnvVars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '$' && i + 1 < text.size() && text[i + 1] == '{') {
      if (const std::size_t close = text.find('}', i + 2);
          close != std::string_view::npos) {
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
        for (std::size_t k = 0; k < var_name.size() && valid_name; ++k) {
          const char c = var_name[k];
          valid_name = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                       c == '_' || (k > 0 && c >= '0' && c <= '9');
        }
        if (valid_name) {
          const std::string key{var_name};
          if (const char* val = std::getenv(key.c_str());
              val != nullptr && val[0] != '\0') {
            out += val;
          } else if (has_default) {
            out += default_val;
          }
          i = close + 1;
          continue;
        }
      }
    }
    out.push_back(text[i++]);
  }
  return out;
}

std::string ExpandOpt(const std::optional<std::string>& value) {
  return value.has_value() ? ExpandMcpEnvVars(*value) : std::string{};
}

std::optional<std::uint16_t> ParsePortNumber(std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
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
      std::ranges::any_of(authority, [](char c) {
        return static_cast<unsigned char>(c) <= 0x20;
      })) {
    return std::nullopt;
  }

  std::string_view host = authority;
  std::optional<std::uint16_t> port;
  if (authority.starts_with('[')) {
    const std::size_t close = authority.find(']');
    if (close == std::string_view::npos) return std::nullopt;
    host = authority.substr(0, close + 1);
    const std::string_view tail = authority.substr(close + 1);
    if (!tail.empty()) {
      if (!tail.starts_with(':')) return std::nullopt;
      port = ParsePortNumber(tail.substr(1));
      if (!port.has_value()) return std::nullopt;
    }
  } else if (const std::size_t colon = authority.rfind(':');
             colon != std::string_view::npos) {
    host = authority.substr(0, colon);
    port = ParsePortNumber(authority.substr(colon + 1));
    if (host.empty() || !port.has_value()) return std::nullopt;
  }
  if (host.empty()) return std::nullopt;
  return ParsedUrlAuthority{scheme, host, port, path_and_rest};
}

bool IsLoopbackHost(std::string_view host) noexcept {
  return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
}

Result<std::string> ReadConfigFile(const std::string& path, LookupMode mode) {
  if (path.empty()) return std::string{};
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

Result<McpConfigFileWire> DecodeMcpConfigWire(std::string_view raw_content,
                                              const std::string& path) {
  auto doc = pike::json::ParseDoc(pike::StripUtf8BomView(raw_content));
  if (!doc.has_value()) {
    return Fail(ErrorCode::kParseError, "failed to parse MCP config " + path +
                                            ": " + doc.error().message);
  }
  if (!doc->Root().IsObject()) {
    return Fail(ErrorCode::kParseError,
                "MCP config " + path + " must be a JSON object");
  }
  McpConfigFileWire wire{};
  const Status st = pike::json::FromJson(
      doc->Root(), wire,
      pike::json::DecodePolicy{.unknown_keys =
                                   pike::json::UnknownKeyPolicy::kIgnore});
  if (!st.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid MCP config " + path + ": " + st.error().message);
  }
  return wire;
}

Status WriteConfigWire(const std::string& path, const McpConfigFileWire& wire) {
  std::string out = pike::json::ToPrettyJsonString(wire);
  if (out.empty()) {
    return Fail(ErrorCode::kInternal, "failed to serialize MCP config");
  }
  out.push_back('\n');
  return pike::WriteFileAtomically(path, out,
                                   {.mode = 0644,
                                    .create_parent_dirs = true,
                                    .fsync = false,
                                    .label = "MCP config"});
}

Result<std::chrono::milliseconds> ParsePositiveMs(double raw,
                                                  std::string_view server_name,
                                                  std::string_view field_name,
                                                  double multiplier) {
  const auto ms = static_cast<std::int64_t>(std::llround(raw * multiplier));
  if (!std::isfinite(raw) || raw <= 0.0 || ms <= 0) {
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

Result<McpOAuthConfig> DecodeOAuthWire(const McpOAuthWire& w,
                                       std::string_view server_name) {
  const std::string srv{server_name};
  McpOAuthConfig oauth{
      .client_id = ExpandOpt(w.client_id),
      .client_secret = ExpandOpt(w.client_secret),
      .authorization_endpoint = ExpandOpt(w.authorization_endpoint),
      .token_endpoint = ExpandOpt(w.token_endpoint),
      .scope = ExpandOpt(w.scope),
      .resource = ExpandOpt(w.resource),
      .callback_url = ExpandOpt(w.callback_url),
      .client_name = ExpandOpt(w.client_name),
      .client_registration = ExpandOpt(w.client_registration),
      .auth_server_metadata_url = ExpandOpt(w.auth_server_metadata_url),
  };

  if (w.client_registration.has_value() &&
      oauth.client_registration != "auto" &&
      oauth.client_registration != "dcr") {
    if (oauth.client_registration != "cimd") {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + srv +
                      "' oauth \"client_registration\" must be \"auto\", "
                      "\"dcr\", or \"cimd\"");
    }
    if (w.client_id.has_value() || w.client_name.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + srv +
                      "' oauth.client_registration \"cimd\" cannot be combined "
                      "with oauth.client_id or oauth.client_name");
    }
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + srv +
                    "' oauth.client_registration \"cimd\" is not supported: "
                    "there are no Client ID Metadata Documents");
  }

  for (const auto& [val, key] :
       std::array<std::pair<std::string_view, std::string_view>, 3>{
           {{oauth.client_id, "client_id"},
            {oauth.authorization_endpoint, "authorization_endpoint"},
            {oauth.token_endpoint, "token_endpoint"}}}) {
    if (val.empty()) {
      return Fail(ErrorCode::kInvalidArgument, "MCP config server '" + srv +
                                                   "' oauth is missing \"" +
                                                   std::string{key} + "\"");
    }
  }
  if (w.callback_port.has_value()) {
    const double v = w.callback_port->value;
    if (!std::isfinite(v) || v < 1.0 || v > 65535.0 || std::trunc(v) != v) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + srv +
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
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + srv +
                      "' oauth \"callback_url\" must be an http URI on "
                      "localhost, 127.0.0.1, or [::1] without query or "
                      "fragment");
    }
    if (parsed->port.has_value() && oauth.callback_port.has_value() &&
        *parsed->port != *oauth.callback_port) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + srv +
                      "' oauth \"callback_url\" and \"callback_port\" name "
                      "different ports");
    }
  }
  if (w.client_name.has_value() && !pike::HasNonWhitespace(oauth.client_name)) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + srv +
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
                  "MCP config server '" + srv +
                      "' oauth \"auth_server_metadata_url\" must be an https "
                      "URL, or http on localhost, 127.0.0.1, or [::1]");
    }
  }
  if (w.authorize_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        oauth.authorize_timeout,
        ParsePositiveMs(w.authorize_timeout_ms->value, server_name,
                        "oauth.authorize_timeout_ms", 1.0));
  }
  if (w.token_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        oauth.token_timeout,
        ParsePositiveMs(w.token_timeout_ms->value, server_name,
                        "oauth.token_timeout_ms", 1.0));
  }
  return oauth;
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

bool IsOverrideOnlyEntry(const McpServerEntryWire& entry) noexcept {
  return !entry.type.has_value() && !entry.command.has_value() &&
         !entry.url.has_value();
}

bool HasDisallowedOverrideFields(const McpServerEntryWire& entry) noexcept {
  return entry.args.has_value() || entry.env.has_value() ||
         entry.cwd.has_value() || entry.max_frame_bytes.has_value() ||
         entry.max_stderr_bytes.has_value() || entry.headers.has_value() ||
         entry.max_response_bytes.has_value() || entry.oauth.has_value() ||
         entry.timeout.has_value() || entry.initialize_timeout_ms.has_value() ||
         entry.request_timeout_ms.has_value();
}

Result<ParsedServerPolicy> DecodeServerPolicy(const McpServerEntryWire& entry) {
  ParsedServerPolicy policy{.enabled = entry.enabled};
  if (entry.exposure.has_value()) {
    PIKE_ASSIGN_OR_RETURN(policy.exposure, ParseToolExposure(*entry.exposure));
  }
  if (entry.tool_exposure.has_value()) {
    std::vector<std::pair<std::string, ToolExposure>> entries;
    entries.reserve(entry.tool_exposure->size());
    for (const auto& [pat, val] : *entry.tool_exposure) {
      PIKE_ASSIGN_OR_RETURN(const ToolExposure exp, ParseToolExposure(val));
      entries.emplace_back(pat, exp);
    }
    policy.tool_exposure = std::move(entries);
  }
  if (entry.description.has_value()) {
    policy.description = ExpandMcpEnvVars(*entry.description);
  }
  return policy;
}

Result<McpTransport> DecodeServerTransport(const McpServerEntryWire& entry,
                                           const std::string& name) {
  if (entry.type.has_value()) {
    const std::string& t = *entry.type;
    if (t == "sse") {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name +
                      "' uses deprecated transport 'sse'; use Streamable "
                      "HTTP ('http') or 'stdio'");
    }
    if (t == "stdio") return McpTransport::kStdio;
    if (t == "http" || t == "streamable-http") return McpTransport::kHttp;
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' uses unsupported transport '" + t +
                    "' (supported: stdio, http)");
  }
  return entry.url.has_value() ? McpTransport::kHttp : McpTransport::kStdio;
}

Status ApplySharedTimeouts(
    const McpServerEntryWire& entry, const std::string& name,
    const std::optional<std::chrono::milliseconds>& timeout_sec_ms,
    std::chrono::milliseconds& init_timeout,
    std::chrono::milliseconds& req_timeout) {
  if (timeout_sec_ms.has_value()) {
    req_timeout = *timeout_sec_ms;
    init_timeout = std::min(*timeout_sec_ms, kMaxDerivedInitTimeout);
  }
  if (entry.initialize_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        init_timeout, ParsePositiveMs(entry.initialize_timeout_ms->value, name,
                                      "initialize_timeout_ms", 1.0));
  }
  if (entry.request_timeout_ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(req_timeout,
                          ParsePositiveMs(entry.request_timeout_ms->value, name,
                                          "request_timeout_ms", 1.0));
  }
  return Ok();
}

Status DecodeStdioServerWire(
    const McpServerEntryWire& entry, const std::string& name,
    const std::optional<std::chrono::milliseconds>& timeout_sec_ms,
    McpServerDefinition& def) {
  for (const auto& [present, field] :
       std::array<std::pair<bool, std::string_view>, 4>{
           {{entry.url.has_value(), "url"},
            {entry.oauth.has_value(), "oauth"},
            {entry.headers.has_value(), "headers"},
            {entry.max_response_bytes.has_value(), "max_response_bytes"}}}) {
    if (present) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name + "' sets \"" +
                      std::string{field} +
                      "\" which is only supported on http");
    }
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
  if (entry.cwd.has_value()) def.stdio.cwd = ExpandMcpEnvVars(*entry.cwd);
  PIKE_TRY(ApplySharedTimeouts(entry, name, timeout_sec_ms,
                               def.stdio.initialize_timeout,
                               def.stdio.request_timeout));
  if (entry.max_frame_bytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.max_frame_bytes,
                          ParsePositiveSize(entry.max_frame_bytes->value, name,
                                            "max_frame_bytes"));
  }
  if (entry.max_stderr_bytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.max_stderr_bytes,
                          ParsePositiveSize(entry.max_stderr_bytes->value, name,
                                            "max_stderr_bytes"));
  }
  return Ok();
}

Status DecodeHttpServerWire(
    const McpServerEntryWire& entry, const std::string& name,
    const std::optional<std::chrono::milliseconds>& timeout_sec_ms,
    McpServerDefinition& def) {
  for (const auto& [present, field] :
       std::array<std::pair<bool, std::string_view>, 6>{
           {{entry.command.has_value(), "command"},
            {entry.args.has_value(), "args"},
            {entry.env.has_value(), "env"},
            {entry.cwd.has_value(), "cwd"},
            {entry.max_frame_bytes.has_value(), "max_frame_bytes"},
            {entry.max_stderr_bytes.has_value(), "max_stderr_bytes"}}}) {
    if (present) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name + "' sets \"" +
                      std::string{field} +
                      "\" which is only supported on stdio");
    }
  }
  if (!entry.url.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' needs an http(s) \"url\"");
  }
  const std::string expanded_url = ExpandMcpEnvVars(*entry.url);
  if (!ParseHttpUrl(expanded_url).has_value()) {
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
  PIKE_TRY(ApplySharedTimeouts(entry, name, timeout_sec_ms,
                               def.http.initialize_timeout,
                               def.http.request_timeout));
  if (entry.max_response_bytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.max_response_bytes,
                          ParsePositiveSize(entry.max_response_bytes->value,
                                            name, "max_response_bytes"));
  }
  if (entry.oauth.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.oauth, DecodeOAuthWire(*entry.oauth, name));
  }
  return Ok();
}

Status DecodeSingleServerEntry(const std::string& name,
                               const McpServerEntryWire& entry,
                               const std::string& path, McpConfigScope scope,
                               bool allow_override_only,
                               ParsedFileResult& result) {
  if (!IsPortableMcpServerName(name)) {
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
      result.overrides.push_back(
          {.name = name, .policy = std::move(policy), .source_path = path});
      return Ok();
    }
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' must set either \"command\" (stdio) or \"url\" (http)");
  }

  PIKE_ASSIGN_OR_RETURN(const McpTransport transport,
                        DecodeServerTransport(entry, name));
  McpServerDefinition def{
      .transport = transport,
      .enabled = policy.enabled.value_or(true),
      .exposure = policy.exposure.value_or(ToolExposure::kDeferred),
      .tool_exposure = std::move(policy.tool_exposure).value_or({}),
      .description = std::move(policy.description).value_or(""),
      .scope = scope,
      .source_path = path,
  };

  std::optional<std::chrono::milliseconds> timeout_sec_ms{};
  if (entry.timeout.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        timeout_sec_ms,
        ParsePositiveMs(entry.timeout->value, name, "timeout", 1000.0));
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
  if (content.empty()) return result;
  result.config.source_path = path;
  PIKE_ASSIGN_OR_RETURN(const McpConfigFileWire wire,
                        DecodeMcpConfigWire(content, path));
  if (!wire.mcp_servers.has_value()) return result;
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

Result<McpConfigFileWire> ReadOrCreateConfigWire(const std::string& path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content,
                        ReadConfigFile(path, LookupMode::kImplicit));
  McpConfigFileWire wire{};
  if (!content.empty()) {
    PIKE_ASSIGN_OR_RETURN(wire, DecodeMcpConfigWire(content, path));
  }
  if (!wire.mcp_servers.has_value()) wire.mcp_servers.emplace();
  return wire;
}

Status MergeProjectMcpConfig(McpConfig& merged,
                             ParsedFileResult project_parsed) {
  if (project_parsed.config.source_path.empty()) return Ok();
  if (merged.source_path.empty()) {
    merged.source_path = project_parsed.config.source_path;
  }
  for (McpServerDefinition& server : project_parsed.config.servers) {
    auto it = std::ranges::find_if(merged.servers,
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
    auto it = std::ranges::find_if(merged.servers,
                                   [&](const McpServerDefinition& existing) {
                                     return existing.Name() == ov.name;
                                   });
    if (it == merged.servers.end()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "project MCP override '" + ov.name +
                      "' does not match any user-level MCP server");
    }
    if (ov.policy.enabled.has_value()) it->enabled = *ov.policy.enabled;
    if (ov.policy.exposure.has_value()) it->exposure = *ov.policy.exposure;
    if (ov.policy.tool_exposure.has_value()) {
      it->tool_exposure = std::move(*ov.policy.tool_exposure);
    }
    if (ov.policy.description.has_value()) {
      it->description = std::move(*ov.policy.description);
    }
    it->override_path = ov.source_path;
  }
  return Ok();
}

void PopulateTimeoutWireFields(std::chrono::milliseconds initialize_timeout,
                               std::chrono::milliseconds request_timeout,
                               McpServerEntryWire& entry) {
  std::chrono::milliseconds implied_init = kDefaultInitTimeout;
  if (request_timeout != kDefaultRequestTimeout) {
    entry.timeout =
        JsonNumber{static_cast<double>(request_timeout.count()) / 1000.0};
    implied_init = std::min(request_timeout, kMaxDerivedInitTimeout);
  }
  if (initialize_timeout != implied_init) {
    entry.initialize_timeout_ms =
        JsonNumber{static_cast<double>(initialize_timeout.count())};
  }
}

std::optional<std::string> OptNonEmpty(const std::string& s) {
  return s.empty() ? std::nullopt : std::optional<std::string>{s};
}

McpOAuthWire BuildOAuthWire(const McpOAuthConfig& o) {
  McpOAuthWire w{
      .client_id = o.client_id,
      .client_secret = OptNonEmpty(o.client_secret),
      .authorization_endpoint = o.authorization_endpoint,
      .token_endpoint = o.token_endpoint,
      .scope = OptNonEmpty(o.scope),
      .resource = OptNonEmpty(o.resource),
      .callback_url = OptNonEmpty(o.callback_url),
      .client_name = OptNonEmpty(o.client_name),
      .client_registration = OptNonEmpty(o.client_registration),
      .auth_server_metadata_url = OptNonEmpty(o.auth_server_metadata_url),
  };
  if (o.callback_port.has_value()) {
    w.callback_port = JsonNumber{static_cast<double>(*o.callback_port)};
  }
  if (o.authorize_timeout != kDefaultAuthorizeTimeout) {
    w.authorize_timeout_ms =
        JsonNumber{static_cast<double>(o.authorize_timeout.count())};
  }
  if (o.token_timeout != kDefaultTokenTimeout) {
    w.token_timeout_ms =
        JsonNumber{static_cast<double>(o.token_timeout.count())};
  }
  return w;
}

Result<McpServerEntryWire> BuildStdioServerWire(const McpServerConfig& stdio) {
  if (stdio.argv.empty() || stdio.argv[0].empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "stdio MCP server requires a command");
  }
  McpServerEntryWire entry{.command = stdio.argv[0],
                           .cwd = OptNonEmpty(stdio.cwd)};
  if (stdio.argv.size() > 1) {
    entry.args.emplace(stdio.argv.begin() + 1, stdio.argv.end());
  }
  if (!stdio.env.empty()) {
    auto& env_map = entry.env.emplace();
    for (const auto& [k, v] : stdio.env) env_map[k] = v;
  }
  PopulateTimeoutWireFields(stdio.initialize_timeout, stdio.request_timeout,
                            entry);
  if (stdio.max_frame_bytes != kDefaultMaxMcpFrameBytes) {
    entry.max_frame_bytes =
        JsonNumber{static_cast<double>(stdio.max_frame_bytes)};
  }
  if (stdio.max_stderr_bytes != kDefaultMaxStderrBytes) {
    entry.max_stderr_bytes =
        JsonNumber{static_cast<double>(stdio.max_stderr_bytes)};
  }
  return entry;
}

Result<McpServerEntryWire> BuildHttpServerWire(
    const McpHttpServerConfig& http) {
  if (!ParseHttpUrl(http.url).has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "http MCP server requires an http(s) url");
  }
  McpServerEntryWire entry{.type = "http", .url = http.url};
  if (!http.headers.empty()) {
    auto& hdr_map = entry.headers.emplace();
    for (const auto& [k, v] : http.headers) hdr_map[k] = v;
  }
  PopulateTimeoutWireFields(http.initialize_timeout, http.request_timeout,
                            entry);
  if (http.max_response_bytes != kDefaultMaxResponseBytes) {
    entry.max_response_bytes =
        JsonNumber{static_cast<double>(http.max_response_bytes)};
  }
  if (http.oauth.has_value()) entry.oauth = BuildOAuthWire(*http.oauth);
  return entry;
}

}  // namespace

Result<ToolExposure> ParseToolExposure(std::string_view text) {
  if (text == "deferred") return ToolExposure::kDeferred;
  if (text == "direct") return ToolExposure::kDirect;
  if (text == "hidden") return ToolExposure::kHidden;
  return Fail(ErrorCode::kInvalidArgument,
              "invalid MCP exposure '" + std::string{text} +
                  "' (expected deferred, direct, or hidden)");
}

std::string_view ToolExposureToString(ToolExposure exposure) noexcept {
  switch (exposure) {
    case ToolExposure::kDirect:
    case ToolExposure::kModelOnly:
      return "direct";
    case ToolExposure::kDeferred:
      return "deferred";
    case ToolExposure::kHidden:
      return "hidden";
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
  if (const auto config_dir =
          pike::config::ResolveConfigDir(options.config_dir);
      config_dir.has_value()) {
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
  if (!IsPortableMcpServerName(server.Name())) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP server name '" + server.Name() +
                    "' must match [A-Za-z0-9_-]{1,64}");
  }
  PIKE_ASSIGN_OR_RETURN(McpConfigFileWire wire, ReadOrCreateConfigWire(path));
  PIKE_ASSIGN_OR_RETURN(McpServerEntryWire entry,
                        server.transport == McpTransport::kStdio
                            ? BuildStdioServerWire(server.stdio)
                            : BuildHttpServerWire(server.http));
  if (!server.enabled) entry.enabled = false;
  if (server.exposure != ToolExposure::kDeferred) {
    entry.exposure = std::string{ToolExposureToString(server.exposure)};
  }
  if (!server.tool_exposure.empty()) {
    auto& te_map = entry.tool_exposure.emplace();
    for (const auto& [pat, exp] : server.tool_exposure) {
      te_map[pat] = std::string{ToolExposureToString(exp)};
    }
  }
  entry.description = OptNonEmpty(server.description);
  EnsureServersMap(wire)[server.Name()] = std::move(entry);
  return WriteConfigWire(path, wire);
}

Result<bool> RemoveMcpServerConfig(const std::string& path,
                                   std::string_view server_name) {
  PIKE_ASSIGN_OR_RETURN(McpConfigFileWire wire, ReadOrCreateConfigWire(path));
  auto& servers = EnsureServersMap(wire);
  const auto it = servers.find(server_name);
  if (it == servers.end()) return false;
  servers.erase(it);
  PIKE_TRY(WriteConfigWire(path, wire));
  return true;
}

Status UpdateMcpServerConfig(const std::string& path,
                             std::string_view server_name,
                             std::optional<bool> enabled,
                             std::optional<ToolExposure> exposure,
                             bool allow_override_entry) {
  PIKE_ASSIGN_OR_RETURN(McpConfigFileWire wire, ReadOrCreateConfigWire(path));
  auto& servers = EnsureServersMap(wire);
  const std::string key{server_name};
  auto it = servers.find(key);
  if (it == servers.end()) {
    if (!allow_override_entry) {
      return Fail(ErrorCode::kNotFound,
                  "MCP server '" + key + "' not found in " + path);
    }
    servers[key] = McpServerEntryWire{};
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
