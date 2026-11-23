#include "pike/tools/McpConfig.hpp"

#include "McpToolSource.hpp"
#include "pike/config/AgentPaths.hpp"

#include <glaze/containers/ordered_map.hpp>
#include <glaze/glaze.hpp>

#include <algorithm>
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

// ---- Declarative mcp.json Wire Structs (pi v1.6.0, ADR-0008 / ADR-0013) -----
// Named (not anonymous) so glaze reflection instantiates cleanly across TUs.
namespace mcp_config_wire {

struct McpOAuthWire {
  std::optional<std::string> clientId{};
  std::optional<std::string> clientSecret{};
  std::optional<std::string> authorizationEndpoint{};
  std::optional<std::string> tokenEndpoint{};
  std::optional<std::string> scope{};
  std::optional<std::string> resource{};
  std::optional<double> callbackPort{};
  std::optional<std::string> callbackUrl{};
  std::optional<std::string> clientName{};
  std::optional<std::string> clientRegistration{};
  std::optional<std::string> authServerMetadataUrl{};
  std::optional<double> authorizeTimeoutMs{};
  std::optional<double> tokenTimeoutMs{};
};

struct McpServerEntryWire {
  std::optional<std::string> type{};

  // Stdio transport fields.
  std::optional<std::string> command{};
  std::optional<std::vector<std::string>> args{};
  std::optional<glz::ordered_map<std::string, std::string>> env{};
  std::optional<std::string> cwd{};
  std::optional<double> maxFrameBytes{};
  std::optional<double> maxStderrBytes{};
  std::optional<std::string> recordPath{};

  // Streamable HTTP transport fields.
  std::optional<std::string> url{};
  std::optional<glz::ordered_map<std::string, std::string>> headers{};
  std::optional<double> maxResponseBytes{};
  std::optional<McpOAuthWire> oauth{};

  // Shared timeout fields.
  std::optional<double> timeout{};
  std::optional<double> initializeTimeoutMs{};
  std::optional<double> requestTimeoutMs{};

  // Shared policy/exposure fields (also valid in project override-only
  // entries).
  std::optional<bool> enabled{};
  std::optional<std::string> exposure{};
  std::optional<glz::ordered_map<std::string, std::string>> toolExposure{};
  std::optional<std::string> description{};
};

struct McpConfigFileWire {
  std::optional<std::string> schema{};
  std::optional<bool> autoEnableCodemode{};
  std::optional<glz::ordered_map<std::string, McpServerEntryWire>> mcpServers{};
};

// Probe used only on read failure to emit a targeted migration error when an
// operator supplies the retired Pike 0.1.0 `{"servers": [...]}` shape.
struct LegacyServersProbeWire {
  std::optional<glz::raw_json> servers{};
  std::optional<glz::raw_json> mcpServers{};
};

}  // namespace mcp_config_wire

}  // namespace pike::tools

template <>
struct glz::meta<pike::tools::mcp_config_wire::McpConfigFileWire> {
  using T = pike::tools::mcp_config_wire::McpConfigFileWire;
  static constexpr auto value =  // NOLINT(readability-identifier-naming)
      glz::object("$schema", &T::schema, "autoEnableCodemode",
                  &T::autoEnableCodemode, "mcpServers", &T::mcpServers);
};

namespace pike::tools {
namespace {

constexpr glz::opts kStrictReadOpts{.error_on_unknown_keys = true};
constexpr glz::opts kProbeReadOpts{.error_on_unknown_keys = false};
constexpr glz::opts kPrettyWriteOpts{.skip_null_members = true,
                                     .prettify = true};

constexpr std::chrono::milliseconds kDefaultInitTimeout{10000};
constexpr std::chrono::milliseconds kDefaultRequestTimeout{60000};
constexpr std::chrono::milliseconds kMaxDerivedInitTimeout{30000};
constexpr std::chrono::milliseconds kDefaultAuthorizeTimeout{300000};
constexpr std::chrono::milliseconds kDefaultTokenTimeout{30000};
constexpr std::size_t kDefaultMaxStderrBytes = 64u << 10;
constexpr std::size_t kDefaultMaxResponseBytes = 4u << 20;

enum class LookupMode : std::uint8_t { kImplicit, kExplicit };

bool IsPortableServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

std::string_view StripUtf8Bom(std::string_view text) noexcept {
  if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
      static_cast<unsigned char>(text[1]) == 0xBB &&
      static_cast<unsigned char>(text[2]) == 0xBF) {
    return text.substr(3);
  }
  return text;
}

bool HasNonWhitespace(std::string_view text) noexcept {
  return std::any_of(text.begin(), text.end(), [](char c) {
    return c != ' ' && c != '\t' && c != '\r' && c != '\n';
  });
}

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
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    if (mode == LookupMode::kExplicit) {
      return Fail(ErrorCode::kNotFound,
                  "MCP config file does not exist: " + path);
    }
    return std::string{};
  }
  std::string content;
  char buffer[4096];
  while (const std::size_t n = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, n);
    if (n < sizeof(buffer)) {
      break;
    }
  }
  const bool read_error = std::ferror(file) != 0;
  std::fclose(file);
  if (read_error) {
    return Fail(ErrorCode::kIoError, "failed to read MCP config: " + path);
  }
  return content;
}

Status WriteConfigFileAtomic(const std::string& path,
                             std::string_view content) {
  std::error_code ec;
  const std::filesystem::path fs_path(path);
  if (fs_path.has_parent_path()) {
    std::filesystem::create_directories(fs_path.parent_path(), ec);
    if (ec) {
      return Fail(ErrorCode::kIoError,
                  "failed to create directory for MCP config '" + path +
                      "': " + ec.message());
    }
  }
  const std::string tmp_path = path + ".tmp";
  std::FILE* file = std::fopen(tmp_path.c_str(), "wb");
  if (file == nullptr) {
    return Fail(ErrorCode::kIoError,
                "failed to open MCP config '" + tmp_path +
                    "': " + std::string{std::strerror(errno)});
  }
  const std::size_t written =
      std::fwrite(content.data(), 1, content.size(), file);
  const bool err = written != content.size() || std::ferror(file) != 0;
  if (std::fclose(file) != 0 || err) {
    std::remove(tmp_path.c_str());
    return Fail(ErrorCode::kIoError, "failed to write MCP config: " + path);
  }
  if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
    std::remove(tmp_path.c_str());
    return Fail(ErrorCode::kIoError,
                "failed to replace MCP config '" + path +
                    "': " + std::string{std::strerror(errno)});
  }
  return Ok();
}

Result<mcp_config_wire::McpConfigFileWire> DecodeMcpConfigWire(
    std::string_view raw_content, const std::string& path) {
  const std::string_view content = StripUtf8Bom(raw_content);
  mcp_config_wire::McpConfigFileWire wire{};
  const auto ec = glz::read<kStrictReadOpts>(wire, content);
  if (!ec) {
    return wire;
  }

  // Classify failures cleanly: JSON syntax errors and non-object roots report
  // kParseError; valid JSON objects violating the mcp.json wire contract
  // report kInvalidArgument with targeted migration or field diagnostics.
  if (const auto syntax_ec = glz::validate_json(content); syntax_ec) {
    return Fail(ErrorCode::kParseError,
                "failed to parse MCP config " + path + ": " +
                    glz::format_error(syntax_ec, content));
  }
  const std::size_t first_non_ws = content.find_first_not_of(" \t\r\n");
  if (first_non_ws == std::string_view::npos || content[first_non_ws] != '{') {
    return Fail(ErrorCode::kParseError,
                "MCP config " + path + " must be a JSON object");
  }

  mcp_config_wire::LegacyServersProbeWire probe{};
  if (!glz::read<kProbeReadOpts>(probe, content) && probe.servers.has_value() &&
      !probe.mcpServers.has_value()) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "MCP config " + path +
            " uses the retired legacy \"servers\" array format; migrate to "
            "\"mcpServers\" object map format");
  }

  if (ec.ec == glz::error_code::unknown_key) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config " + path + " contains unknown field: " +
                    glz::format_error(ec, content));
  }
  return Fail(ErrorCode::kInvalidArgument, "invalid MCP config " + path + ": " +
                                               glz::format_error(ec, content));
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
  oauth.client_id = ExpandOptional(w.clientId);
  oauth.client_secret = ExpandOptional(w.clientSecret);
  oauth.authorization_endpoint = ExpandOptional(w.authorizationEndpoint);
  oauth.token_endpoint = ExpandOptional(w.tokenEndpoint);
  oauth.scope = ExpandOptional(w.scope);
  oauth.resource = ExpandOptional(w.resource);
  oauth.callback_url = ExpandOptional(w.callbackUrl);
  oauth.client_name = ExpandOptional(w.clientName);
  oauth.client_registration = ExpandOptional(w.clientRegistration);
  oauth.auth_server_metadata_url = ExpandOptional(w.authServerMetadataUrl);

  if (oauth.client_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"clientId\"");
  }
  if (oauth.authorization_endpoint.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"authorizationEndpoint\"");
  }
  if (oauth.token_endpoint.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"tokenEndpoint\"");
  }
  if (w.callbackPort.has_value()) {
    const double v = *w.callbackPort;
    if (!std::isfinite(v) || v < 1.0 || v > 65535.0 || std::trunc(v) != v) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"callbackPort\" must be in 1..65535");
    }
    oauth.callback_port = static_cast<std::uint16_t>(v);
  }
  if (w.callbackUrl.has_value()) {
    const auto parsed = ParseHttpUrl(oauth.callback_url);
    const bool valid_loopback =
        parsed.has_value() && parsed->scheme == "http" &&
        IsLoopbackHost(parsed->host) &&
        parsed->path_and_rest.find_first_of("?#") == std::string_view::npos;
    if (!valid_loopback) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + std::string{server_name} +
              "' oauth \"callbackUrl\" must be an http URI on localhost, "
              "127.0.0.1, or [::1] without query or fragment");
    }
    if (parsed->port.has_value() && oauth.callback_port.has_value() &&
        *parsed->port != *oauth.callback_port) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"callbackUrl\" and \"callbackPort\" name "
                      "different ports");
    }
  }
  if (w.clientName.has_value() && !HasNonWhitespace(oauth.client_name)) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth \"clientName\" must be a non-empty string");
  }
  if (w.clientRegistration.has_value() && oauth.client_registration != "auto" &&
      oauth.client_registration != "dcr" &&
      oauth.client_registration != "cimd") {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth \"clientRegistration\" must be \"auto\", \"dcr\", "
                    "or \"cimd\"");
  }
  if (w.authServerMetadataUrl.has_value()) {
    const auto parsed = ParseHttpUrl(oauth.auth_server_metadata_url);
    const bool valid_meta =
        parsed.has_value() &&
        (parsed->scheme == "https" ||
         (parsed->scheme == "http" && IsLoopbackHost(parsed->host)));
    if (!valid_meta) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + std::string{server_name} +
              "' oauth \"authServerMetadataUrl\" must be an https URL, or http "
              "on localhost, 127.0.0.1, or [::1]");
    }
  }
  if (w.authorizeTimeoutMs.has_value()) {
    PIKE_ASSIGN_OR_RETURN(oauth.authorize_timeout,
                          ParsePositiveMs(*w.authorizeTimeoutMs, server_name,
                                          "oauth.authorizeTimeoutMs", 1.0));
  }
  if (w.tokenTimeoutMs.has_value()) {
    PIKE_ASSIGN_OR_RETURN(oauth.token_timeout,
                          ParsePositiveMs(*w.tokenTimeoutMs, server_name,
                                          "oauth.tokenTimeoutMs", 1.0));
  }
  return oauth;
}

Result<std::vector<std::pair<std::string, ToolExposure>>> DecodeToolExposureMap(
    const glz::ordered_map<std::string, std::string>& wire_map) {
  std::vector<std::pair<std::string, ToolExposure>> entries;
  entries.reserve(wire_map.size());
  for (const auto& [pattern, val] : wire_map) {
    PIKE_ASSIGN_OR_RETURN(const ToolExposure exp, ParseToolExposure(val));
    entries.emplace_back(pattern, exp);
  }
  return entries;
}

struct ParsedPolicyOverride {
  std::string name{};
  std::optional<bool> enabled{};
  std::optional<ToolExposure> exposure{};
  std::optional<std::vector<std::pair<std::string, ToolExposure>>>
      tool_exposure{};
  std::optional<std::string> description{};
  std::string source_path{};
};

struct ParsedFileResult {
  McpConfig config{};
  std::optional<bool> explicit_auto_enable_codemode{};
  std::vector<ParsedPolicyOverride> overrides{};
};

struct ParsedServerPolicy {
  std::optional<bool> enabled{};
  std::optional<ToolExposure> exposure{};
  std::optional<std::vector<std::pair<std::string, ToolExposure>>>
      tool_exposure{};
  std::optional<std::string> description{};
};

bool IsOverrideOnlyEntry(
    const mcp_config_wire::McpServerEntryWire& entry) noexcept {
  return !entry.type.has_value() && !entry.command.has_value() &&
         !entry.url.has_value();
}

bool HasDisallowedOverrideFields(
    const mcp_config_wire::McpServerEntryWire& entry) noexcept {
  return entry.args.has_value() || entry.env.has_value() ||
         entry.cwd.has_value() || entry.maxFrameBytes.has_value() ||
         entry.maxStderrBytes.has_value() || entry.recordPath.has_value() ||
         entry.headers.has_value() || entry.maxResponseBytes.has_value() ||
         entry.oauth.has_value() || entry.timeout.has_value() ||
         entry.initializeTimeoutMs.has_value() ||
         entry.requestTimeoutMs.has_value();
}

Result<ParsedServerPolicy> DecodeServerPolicy(
    const mcp_config_wire::McpServerEntryWire& entry) {
  ParsedServerPolicy policy;
  policy.enabled = entry.enabled;
  if (entry.exposure.has_value()) {
    PIKE_ASSIGN_OR_RETURN(policy.exposure, ParseToolExposure(*entry.exposure));
  }
  if (entry.toolExposure.has_value()) {
    PIKE_ASSIGN_OR_RETURN(policy.tool_exposure,
                          DecodeToolExposureMap(*entry.toolExposure));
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
  if (entry.maxResponseBytes.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"maxResponseBytes\" which is only supported on "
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
  if (entry.initializeTimeoutMs.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.initialize_timeout,
                          ParsePositiveMs(*entry.initializeTimeoutMs, name,
                                          "initializeTimeoutMs", 1.0));
  }
  if (entry.requestTimeoutMs.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.request_timeout,
                          ParsePositiveMs(*entry.requestTimeoutMs, name,
                                          "requestTimeoutMs", 1.0));
  }
  if (entry.maxFrameBytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        def.stdio.max_frame_bytes,
        ParsePositiveSize(*entry.maxFrameBytes, name, "maxFrameBytes"));
  }
  if (entry.maxStderrBytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        def.stdio.max_stderr_bytes,
        ParsePositiveSize(*entry.maxStderrBytes, name, "maxStderrBytes"));
  }
  if (entry.recordPath.has_value()) {
    def.stdio.record_path = ExpandMcpEnvVars(*entry.recordPath);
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
  if (entry.maxFrameBytes.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"maxFrameBytes\" which is only supported on "
                    "stdio");
  }
  if (entry.maxStderrBytes.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"maxStderrBytes\" which is only supported on "
                    "stdio");
  }
  if (entry.recordPath.has_value() && !entry.recordPath->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"recordPath\" which is only supported on stdio");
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
  if (entry.initializeTimeoutMs.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.initialize_timeout,
                          ParsePositiveMs(*entry.initializeTimeoutMs, name,
                                          "initializeTimeoutMs", 1.0));
  }
  if (entry.requestTimeoutMs.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.request_timeout,
                          ParsePositiveMs(*entry.requestTimeoutMs, name,
                                          "requestTimeoutMs", 1.0));
  }
  if (entry.maxResponseBytes.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        def.http.max_response_bytes,
        ParsePositiveSize(*entry.maxResponseBytes, name, "maxResponseBytes"));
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
  if (!IsPortableServerName(name)) {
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
                "' override can only set enabled, exposure, toolExposure, or "
                "description");
      }
      result.overrides.push_back(ParsedPolicyOverride{
          .name = name,
          .enabled = policy.enabled,
          .exposure = policy.exposure,
          .tool_exposure = std::move(policy.tool_exposure),
          .description = std::move(policy.description),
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
  def.exposure = policy.exposure.value_or(ToolExposure::kCodemode);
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

  if (wire.autoEnableCodemode.has_value()) {
    result.config.auto_enable_codemode = *wire.autoEnableCodemode;
    result.explicit_auto_enable_codemode = wire.autoEnableCodemode;
  }
  if (!wire.mcpServers.has_value()) {
    return result;
  }
  for (const auto& [name, entry] : *wire.mcpServers) {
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

glz::ordered_map<std::string, mcp_config_wire::McpServerEntryWire>&
EnsureServersMap(mcp_config_wire::McpConfigFileWire& wire) {
  if (!wire.mcpServers.has_value()) {
    return wire.mcpServers.emplace();
  }
  return *wire.mcpServers;
}

Result<mcp_config_wire::McpConfigFileWire> ReadOrCreateConfigWire(
    const std::string& path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content,
                        ReadConfigFile(path, LookupMode::kImplicit));
  mcp_config_wire::McpConfigFileWire wire{};
  if (!content.empty()) {
    PIKE_ASSIGN_OR_RETURN(wire, DecodeMcpConfigWire(content, path));
  }
  if (!wire.mcpServers.has_value()) {
    wire.mcpServers.emplace();
  }
  return wire;
}

Status WriteConfigWire(const std::string& path,
                       const mcp_config_wire::McpConfigFileWire& wire) {
  std::string out;
  if (const auto ec = glz::write<kPrettyWriteOpts>(wire, out); ec) {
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
  if (const auto auto_cm = project_parsed.explicit_auto_enable_codemode;
      auto_cm.has_value()) {
    merged.auto_enable_codemode = *auto_cm;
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
    if (const auto en = ov.enabled; en.has_value()) {
      it->enabled = *en;
    }
    if (const auto exp = ov.exposure; exp.has_value()) {
      it->exposure = *exp;
    }
    if (auto& te = ov.tool_exposure; te.has_value()) {
      it->tool_exposure = std::move(*te);
    }
    if (auto& desc = ov.description; desc.has_value()) {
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
    entry.initializeTimeoutMs = static_cast<double>(initialize_timeout.count());
  }
}

mcp_config_wire::McpOAuthWire BuildOAuthWire(const McpOAuthConfig& o) {
  mcp_config_wire::McpOAuthWire wire{};
  wire.clientId = o.client_id;
  if (!o.client_secret.empty()) {
    wire.clientSecret = o.client_secret;
  }
  wire.authorizationEndpoint = o.authorization_endpoint;
  wire.tokenEndpoint = o.token_endpoint;
  if (!o.scope.empty()) {
    wire.scope = o.scope;
  }
  if (!o.resource.empty()) {
    wire.resource = o.resource;
  }
  if (o.callback_port.has_value()) {
    wire.callbackPort = static_cast<double>(*o.callback_port);
  }
  if (!o.callback_url.empty()) {
    wire.callbackUrl = o.callback_url;
  }
  if (!o.client_name.empty()) {
    wire.clientName = o.client_name;
  }
  if (!o.client_registration.empty()) {
    wire.clientRegistration = o.client_registration;
  }
  if (!o.auth_server_metadata_url.empty()) {
    wire.authServerMetadataUrl = o.auth_server_metadata_url;
  }
  if (o.authorize_timeout != kDefaultAuthorizeTimeout) {
    wire.authorizeTimeoutMs = static_cast<double>(o.authorize_timeout.count());
  }
  if (o.token_timeout != kDefaultTokenTimeout) {
    wire.tokenTimeoutMs = static_cast<double>(o.token_timeout.count());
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
  if (!stdio.record_path.empty()) {
    entry.recordPath = stdio.record_path;
  }
  PopulateTimeoutWireFields(stdio.initialize_timeout, stdio.request_timeout,
                            entry);
  if (stdio.max_frame_bytes != kDefaultMaxMcpFrameBytes) {
    entry.maxFrameBytes = static_cast<double>(stdio.max_frame_bytes);
  }
  if (stdio.max_stderr_bytes != kDefaultMaxStderrBytes) {
    entry.maxStderrBytes = static_cast<double>(stdio.max_stderr_bytes);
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
    entry.maxResponseBytes = static_cast<double>(http.max_response_bytes);
  }
  if (http.oauth.has_value()) {
    entry.oauth = BuildOAuthWire(*http.oauth);
  }
  return entry;
}

}  // namespace

Result<ToolExposure> ParseToolExposure(std::string_view text) {
  if (text == "codemode" || text == "codemode-deferred") {
    return ToolExposure::kCodemode;
  }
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
                  "' (expected codemode, deferred, direct, or hidden)");
}

std::string_view ToolExposureToString(ToolExposure exposure) noexcept {
  switch (exposure) {
    case ToolExposure::kDirect:
      return "direct";
    case ToolExposure::kCodemode:
      return "codemode";
    case ToolExposure::kDeferred:
      return "deferred";
    case ToolExposure::kHidden:
      return "hidden";
    case ToolExposure::kModelOnly:
      return "direct";
  }
  return "codemode";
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
  const auto agent_dir = pike::config::ResolveAgentDir(options.agent_dir);
  if (agent_dir.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        ParsedFileResult user_parsed,
        ParseSingleMcpFile(pike::config::UserMcpConfigPath(*agent_dir),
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
  if (!IsPortableServerName(server.Name())) {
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
  if (server.exposure != ToolExposure::kCodemode) {
    entry.exposure = std::string{ToolExposureToString(server.exposure)};
  }
  if (!server.tool_exposure.empty()) {
    auto& te_map = entry.toolExposure.emplace();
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
    if (*exposure == ToolExposure::kCodemode && !keep_defaults) {
      entry.exposure.reset();
    } else {
      entry.exposure = std::string{ToolExposureToString(*exposure)};
    }
  }
  return WriteConfigWire(path, wire);
}

}  // namespace pike::tools
