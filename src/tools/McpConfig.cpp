#include "pike/tools/McpConfig.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/tools/McpToolSource.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr glz::opts kJsonOpts{.error_on_unknown_keys = false};

bool IsPortableServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

bool IsHttpUrl(std::string_view url) noexcept {
  return url.starts_with("http://") || url.starts_with("https://");
}

const glz::generic* FindField(const glz::generic& obj, std::string_view key) {
  if (!obj.is_object()) {
    return nullptr;
  }
  const auto& fields = obj.get_object();
  const auto it = fields.find(key);
  return it == fields.end() ? nullptr : &it->second;
}

enum class LookupMode : std::uint8_t { kImplicit, kExplicit };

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

Result<std::chrono::milliseconds> ParsePositiveMs(const glz::generic& node,
                                                  std::string_view server_name,
                                                  std::string_view field_name,
                                                  double multiplier) {
  if (!node.is_number()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' field \"" + std::string{field_name} +
                    "\" must be a number");
  }
  const double raw = node.get<double>();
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

Result<std::size_t> ParsePositiveSize(const glz::generic& node,
                                      std::string_view server_name,
                                      std::string_view field_name) {
  if (!node.is_number()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' field \"" + std::string{field_name} +
                    "\" must be a number");
  }
  const double raw = node.get<double>();
  if (!std::isfinite(raw) || raw <= 0.0 || std::trunc(raw) != raw) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' field \"" + std::string{field_name} +
                    "\" must be a positive integer");
  }
  return static_cast<std::size_t>(raw);
}

Result<McpOAuthConfig> ParseOAuthObject(const glz::generic& node,
                                        std::string_view server_name) {
  if (!node.is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' \"oauth\" must be an object");
  }
  auto read_str = [&](std::string_view key) -> std::string {
    const auto* f = FindField(node, key);
    if (f == nullptr || !f->is_string()) {
      return {};
    }
    return ExpandMcpEnvVars(f->get<std::string>());
  };

  McpOAuthConfig oauth;
  oauth.client_id = read_str("clientId");
  oauth.client_secret = read_str("clientSecret");
  oauth.authorization_endpoint = read_str("authorizationEndpoint");
  oauth.token_endpoint = read_str("tokenEndpoint");
  oauth.scope = read_str("scope");
  oauth.resource = read_str("resource");
  oauth.callback_url = read_str("callbackUrl");
  oauth.client_name = read_str("clientName");
  oauth.client_registration = read_str("clientRegistration");
  oauth.auth_server_metadata_url = read_str("authServerMetadataUrl");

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
  if (const auto* port = FindField(node, "callbackPort")) {
    if (!port->is_number()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"callbackPort\" must be a number");
    }
    const double v = port->get<double>();
    if (!std::isfinite(v) || v < 1.0 || v > 65535.0 || std::trunc(v) != v) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' oauth \"callbackPort\" must be in 1..65535");
    }
    oauth.callback_port = static_cast<std::uint16_t>(v);
  }
  if (const auto* auth_to = FindField(node, "authorizeTimeoutMs")) {
    PIKE_ASSIGN_OR_RETURN(oauth.authorize_timeout,
                          ParsePositiveMs(*auth_to, server_name,
                                          "oauth.authorizeTimeoutMs", 1.0));
  }
  if (const auto* tok_to = FindField(node, "tokenTimeoutMs")) {
    PIKE_ASSIGN_OR_RETURN(
        oauth.token_timeout,
        ParsePositiveMs(*tok_to, server_name, "oauth.tokenTimeoutMs", 1.0));
  }
  return oauth;
}

Result<std::vector<std::pair<std::string, ToolExposure>>> ParseToolExposureMap(
    const glz::generic& node, std::string_view server_name) {
  if (!node.is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' \"toolExposure\" must be an object");
  }
  std::vector<std::pair<std::string, ToolExposure>> entries;
  for (const auto& [pattern, val] : node.get_object()) {
    if (!val.is_string()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + std::string{server_name} +
                      "' toolExposure['" + pattern + "'] must be a string");
    }
    PIKE_ASSIGN_OR_RETURN(const ToolExposure exp,
                          ParseToolExposure(val.get<std::string>()));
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

Result<ParsedServerPolicy> ParseServerPolicyFields(const glz::generic& entry,
                                                   const std::string& name) {
  ParsedServerPolicy policy;
  if (const auto* en = FindField(entry, "enabled")) {
    if (!en->is_boolean()) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + name + "' \"enabled\" must be a boolean");
    }
    policy.enabled = en->get<bool>();
  }
  if (const auto* exp = FindField(entry, "exposure")) {
    if (!exp->is_string()) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + name + "' \"exposure\" must be a string");
    }
    PIKE_ASSIGN_OR_RETURN(policy.exposure,
                          ParseToolExposure(exp->get<std::string>()));
  }
  if (const auto* texp = FindField(entry, "toolExposure")) {
    PIKE_ASSIGN_OR_RETURN(policy.tool_exposure,
                          ParseToolExposureMap(*texp, name));
  }
  if (const auto* desc = FindField(entry, "description")) {
    if (!desc->is_string()) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + name + "' \"description\" must be a string");
    }
    policy.description = ExpandMcpEnvVars(desc->get<std::string>());
  }
  return policy;
}

Result<McpTransport> ParseServerTransport(const glz::generic* type_node,
                                          const glz::generic* url_node,
                                          const std::string& name) {
  if (type_node != nullptr) {
    if (!type_node->is_string()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name + "' \"type\" must be a string");
    }
    const std::string t = type_node->get<std::string>();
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
  return url_node != nullptr ? McpTransport::kHttp : McpTransport::kStdio;
}

Status ParseStdioServerFields(
    const glz::generic& entry, const std::string& name,
    const glz::generic* command_node, const glz::generic* url_node,
    const std::optional<std::chrono::milliseconds>& timeout_sec_ms,
    McpServerDefinition& def) {
  if (url_node != nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"url\" but uses stdio transport");
  }
  if (FindField(entry, "oauth") != nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"oauth\" but uses stdio transport");
  }
  if (command_node == nullptr || !command_node->is_string() ||
      command_node->get<std::string>().empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' is missing \"command\"");
  }
  def.stdio.name = name;
  def.stdio.argv.push_back(ExpandMcpEnvVars(command_node->get<std::string>()));
  if (const auto* args = FindField(entry, "args")) {
    if (!args->is_array()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name +
                      "' \"args\" must be an array of strings");
    }
    for (const glz::generic& item : args->get_array()) {
      if (!item.is_string()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "MCP config server '" + name +
                        "' \"args\" entries must be strings");
      }
      def.stdio.argv.push_back(ExpandMcpEnvVars(item.get<std::string>()));
    }
  }
  if (const auto* env = FindField(entry, "env")) {
    if (!env->is_object()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name + "' \"env\" must be an object");
    }
    for (const auto& [k, v] : env->get_object()) {
      if (!v.is_string()) {
        return Fail(ErrorCode::kInvalidArgument, "MCP config server '" + name +
                                                     "' env['" + k +
                                                     "'] must be a string");
      }
      def.stdio.env.emplace_back(k, ExpandMcpEnvVars(v.get<std::string>()));
    }
  }
  if (const auto* cwd = FindField(entry, "cwd")) {
    if (!cwd->is_string()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name + "' \"cwd\" must be a string");
    }
    def.stdio.cwd = ExpandMcpEnvVars(cwd->get<std::string>());
  }
  if (timeout_sec_ms.has_value()) {
    def.stdio.request_timeout = *timeout_sec_ms;
    def.stdio.initialize_timeout =
        std::min(*timeout_sec_ms, std::chrono::milliseconds{30000});
  }
  if (const auto* init_ms = FindField(entry, "initializeTimeoutMs")) {
    PIKE_ASSIGN_OR_RETURN(
        def.stdio.initialize_timeout,
        ParsePositiveMs(*init_ms, name, "initializeTimeoutMs", 1.0));
  }
  if (const auto* req_ms = FindField(entry, "requestTimeoutMs")) {
    PIKE_ASSIGN_OR_RETURN(
        def.stdio.request_timeout,
        ParsePositiveMs(*req_ms, name, "requestTimeoutMs", 1.0));
  }
  if (const auto* mf = FindField(entry, "maxFrameBytes")) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.max_frame_bytes,
                          ParsePositiveSize(*mf, name, "maxFrameBytes"));
  }
  if (const auto* ms = FindField(entry, "maxStderrBytes")) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.max_stderr_bytes,
                          ParsePositiveSize(*ms, name, "maxStderrBytes"));
  }
  if (const auto* rec = FindField(entry, "recordPath")) {
    if (!rec->is_string()) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + name + "' \"recordPath\" must be a string");
    }
    def.stdio.record_path = ExpandMcpEnvVars(rec->get<std::string>());
  }
  return Ok();
}

Status ParseHttpServerFields(
    const glz::generic& entry, const std::string& name,
    const glz::generic* command_node, const glz::generic* url_node,
    const std::optional<std::chrono::milliseconds>& timeout_sec_ms,
    McpServerDefinition& def) {
  if (command_node != nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' uses http transport and must not set \"command\"");
  }
  if (const auto* rec = FindField(entry, "recordPath");
      rec != nullptr && rec->is_string() && !rec->get<std::string>().empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"recordPath\" which is only supported on stdio");
  }
  if (url_node == nullptr || !url_node->is_string()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' needs an http(s) \"url\"");
  }
  const std::string expanded_url =
      ExpandMcpEnvVars(url_node->get<std::string>());
  if (!IsHttpUrl(expanded_url)) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' needs an http(s) \"url\"");
  }
  def.http.name = name;
  def.http.url = expanded_url;
  if (const auto* hdrs = FindField(entry, "headers")) {
    if (!hdrs->is_object()) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "MCP config server '" + name + "' \"headers\" must be an object");
    }
    for (const auto& [k, v] : hdrs->get_object()) {
      if (!v.is_string()) {
        return Fail(ErrorCode::kInvalidArgument, "MCP config server '" + name +
                                                     "' headers['" + k +
                                                     "'] must be a string");
      }
      def.http.headers.emplace_back(k, ExpandMcpEnvVars(v.get<std::string>()));
    }
  }
  if (timeout_sec_ms.has_value()) {
    def.http.request_timeout = *timeout_sec_ms;
    def.http.initialize_timeout =
        std::min(*timeout_sec_ms, std::chrono::milliseconds{30000});
  }
  if (const auto* init_ms = FindField(entry, "initializeTimeoutMs")) {
    PIKE_ASSIGN_OR_RETURN(
        def.http.initialize_timeout,
        ParsePositiveMs(*init_ms, name, "initializeTimeoutMs", 1.0));
  }
  if (const auto* req_ms = FindField(entry, "requestTimeoutMs")) {
    PIKE_ASSIGN_OR_RETURN(
        def.http.request_timeout,
        ParsePositiveMs(*req_ms, name, "requestTimeoutMs", 1.0));
  }
  if (const auto* mr = FindField(entry, "maxResponseBytes")) {
    PIKE_ASSIGN_OR_RETURN(def.http.max_response_bytes,
                          ParsePositiveSize(*mr, name, "maxResponseBytes"));
  }
  if (const auto* oauth = FindField(entry, "oauth")) {
    PIKE_ASSIGN_OR_RETURN(def.http.oauth, ParseOAuthObject(*oauth, name));
  }
  return Ok();
}

Status ParseSingleServerEntry(const std::string& name,
                              const glz::generic& entry,
                              const std::string& path, McpConfigScope scope,
                              bool allow_override_only,
                              ParsedFileResult& result) {
  if (!IsPortableServerName(name)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "MCP config server '" + name + "' must match [A-Za-z0-9_-]{1,64}");
  }
  if (!entry.is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' must be a JSON object");
  }

  const auto* type_node = FindField(entry, "type");
  const auto* command_node = FindField(entry, "command");
  const auto* url_node = FindField(entry, "url");

  PIKE_ASSIGN_OR_RETURN(ParsedServerPolicy policy,
                        ParseServerPolicyFields(entry, name));

  if (type_node == nullptr && command_node == nullptr && url_node == nullptr) {
    if (allow_override_only &&
        (policy.enabled.has_value() || policy.exposure.has_value() ||
         policy.tool_exposure.has_value() || policy.description.has_value())) {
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
                        ParseServerTransport(type_node, url_node, name));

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
  if (const auto* to = FindField(entry, "timeout")) {
    PIKE_ASSIGN_OR_RETURN(timeout_sec_ms,
                          ParsePositiveMs(*to, name, "timeout", 1000.0));
  }

  if (transport == McpTransport::kStdio) {
    PIKE_TRY(ParseStdioServerFields(entry, name, command_node, url_node,
                                    timeout_sec_ms, def));
  } else {
    PIKE_TRY(ParseHttpServerFields(entry, name, command_node, url_node,
                                   timeout_sec_ms, def));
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

  glz::generic root{};
  if (const auto ec = glz::read<kJsonOpts>(root, content); ec) {
    return Fail(ErrorCode::kParseError, "failed to parse MCP config " + path +
                                            ": " +
                                            glz::format_error(ec, content));
  }
  if (!root.is_object()) {
    return Fail(ErrorCode::kParseError,
                "MCP config " + path + " must be a JSON object");
  }

  if (const auto* legacy_servers = FindField(root, "servers");
      legacy_servers != nullptr && FindField(root, "mcpServers") == nullptr) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "MCP config " + path +
            " uses the retired legacy \"servers\" array format; migrate to "
            "\"mcpServers\" object map format");
  }

  if (const auto* auto_cm = FindField(root, "autoEnableCodemode")) {
    if (!auto_cm->is_boolean()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config \"autoEnableCodemode\" must be a boolean");
    }
    result.config.auto_enable_codemode = auto_cm->get<bool>();
    result.explicit_auto_enable_codemode = auto_cm->get<bool>();
  }

  const auto* servers = FindField(root, "mcpServers");
  if (servers == nullptr) {
    return result;
  }
  if (!servers->is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config \"mcpServers\" must be an object");
  }

  for (const auto& [name, entry] : servers->get_object()) {
    PIKE_TRY(ParseSingleServerEntry(name, entry, path, scope,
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

Result<glz::generic> ReadOrCreateConfigRoot(const std::string& path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content,
                        ReadConfigFile(path, LookupMode::kImplicit));
  glz::generic root{};
  if (content.empty()) {
    root = glz::generic::object_t{};
    root["mcpServers"] = glz::generic::object_t{};
    return root;
  }
  if (const auto ec = glz::read<kJsonOpts>(root, content); ec) {
    return Fail(ErrorCode::kParseError, "failed to parse MCP config " + path +
                                            ": " +
                                            glz::format_error(ec, content));
  }
  if (!root.is_object()) {
    return Fail(ErrorCode::kParseError,
                "MCP config " + path + " must be a JSON object");
  }
  if (!root.get_object().contains("mcpServers") ||
      !root["mcpServers"].is_object()) {
    root["mcpServers"] = glz::generic::object_t{};
  }
  return root;
}

Status WriteConfigRoot(const std::string& path, const glz::generic& root) {
  std::string out;
  constexpr glz::opts kPretty{.prettify = true};
  if (const auto ec = glz::write<kPretty>(root, out); ec) {
    return Fail(ErrorCode::kInternal, "failed to serialize MCP config");
  }
  out.push_back('\n');
  return WriteConfigFileAtomic(path, out);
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

namespace {

Status MergeProjectMcpConfig(McpConfig& merged,
                             ParsedFileResult&& project_parsed) {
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

Result<glz::generic> BuildStdioServerJson(const McpServerConfig& stdio) {
  if (stdio.argv.empty() || stdio.argv[0].empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "stdio MCP server requires a command");
  }
  glz::generic entry = glz::generic::object_t{};
  entry["command"] = stdio.argv[0];
  if (stdio.argv.size() > 1) {
    glz::generic::array_t args;
    for (std::size_t i = 1; i < stdio.argv.size(); ++i) {
      args.emplace_back(stdio.argv[i]);
    }
    entry["args"] = std::move(args);
  }
  if (!stdio.env.empty()) {
    glz::generic::object_t env_obj;
    for (const auto& [k, v] : stdio.env) {
      env_obj[k] = v;
    }
    entry["env"] = std::move(env_obj);
  }
  if (!stdio.cwd.empty()) {
    entry["cwd"] = stdio.cwd;
  }
  if (!stdio.record_path.empty()) {
    entry["recordPath"] = stdio.record_path;
  }
  if (stdio.request_timeout != std::chrono::milliseconds{60000}) {
    entry["timeout"] =
        static_cast<double>(stdio.request_timeout.count()) / 1000.0;
  }
  return entry;
}

Result<glz::generic> BuildHttpServerJson(const McpHttpServerConfig& http) {
  if (!IsHttpUrl(http.url)) {
    return Fail(ErrorCode::kInvalidArgument,
                "http MCP server requires an http(s) url");
  }
  glz::generic entry = glz::generic::object_t{};
  entry["type"] = "http";
  entry["url"] = http.url;
  if (!http.headers.empty()) {
    glz::generic::object_t hdr_obj;
    for (const auto& [k, v] : http.headers) {
      hdr_obj[k] = v;
    }
    entry["headers"] = std::move(hdr_obj);
  }
  if (http.request_timeout != std::chrono::milliseconds{60000}) {
    entry["timeout"] =
        static_cast<double>(http.request_timeout.count()) / 1000.0;
  }
  if (http.oauth.has_value()) {
    const McpOAuthConfig& o = *http.oauth;
    glz::generic::object_t o_obj;
    o_obj["clientId"] = o.client_id;
    if (!o.client_secret.empty()) o_obj["clientSecret"] = o.client_secret;
    o_obj["authorizationEndpoint"] = o.authorization_endpoint;
    o_obj["tokenEndpoint"] = o.token_endpoint;
    if (!o.scope.empty()) o_obj["scope"] = o.scope;
    if (!o.resource.empty()) o_obj["resource"] = o.resource;
    if (o.callback_port.has_value()) {
      o_obj["callbackPort"] = static_cast<double>(*o.callback_port);
    }
    if (!o.callback_url.empty()) o_obj["callbackUrl"] = o.callback_url;
    entry["oauth"] = std::move(o_obj);
  }
  return entry;
}

}  // namespace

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
  PIKE_ASSIGN_OR_RETURN(glz::generic root, ReadOrCreateConfigRoot(path));

  PIKE_ASSIGN_OR_RETURN(glz::generic entry,
                        server.transport == McpTransport::kStdio
                            ? BuildStdioServerJson(server.stdio)
                            : BuildHttpServerJson(server.http));

  if (!server.enabled) {
    entry["enabled"] = false;
  }
  if (server.exposure != ToolExposure::kCodemode) {
    entry["exposure"] = std::string{ToolExposureToString(server.exposure)};
  }
  if (!server.tool_exposure.empty()) {
    glz::generic::object_t te_obj;
    for (const auto& [pat, exp] : server.tool_exposure) {
      te_obj[pat] = std::string{ToolExposureToString(exp)};
    }
    entry["toolExposure"] = std::move(te_obj);
  }
  if (!server.description.empty()) {
    entry["description"] = server.description;
  }

  root["mcpServers"].get_object()[server.Name()] = std::move(entry);
  return WriteConfigRoot(path, root);
}

Result<bool> RemoveMcpServerConfig(const std::string& path,
                                   std::string_view server_name) {
  PIKE_ASSIGN_OR_RETURN(glz::generic root, ReadOrCreateConfigRoot(path));
  auto& servers = root["mcpServers"].get_object();
  const auto it = servers.find(std::string{server_name});
  if (it == servers.end()) {
    return false;
  }
  servers.erase(it);
  PIKE_TRY(WriteConfigRoot(path, root));
  return true;
}

Status UpdateMcpServerConfig(const std::string& path,
                             std::string_view server_name,
                             std::optional<bool> enabled,
                             std::optional<ToolExposure> exposure,
                             bool allow_override_entry) {
  PIKE_ASSIGN_OR_RETURN(glz::generic root, ReadOrCreateConfigRoot(path));
  auto& servers = root["mcpServers"].get_object();
  const std::string key{server_name};
  auto it = servers.find(key);
  if (it == servers.end()) {
    if (!allow_override_entry) {
      return Fail(ErrorCode::kNotFound,
                  "MCP server '" + key + "' not found in " + path);
    }
    servers[key] = glz::generic::object_t{};
    it = servers.find(key);
  }
  if (!it->second.is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP server '" + key + "' entry is not a JSON object");
  }
  if (enabled.has_value()) {
    it->second.get_object()["enabled"] = *enabled;
  }
  if (exposure.has_value()) {
    it->second.get_object()["exposure"] =
        std::string{ToolExposureToString(*exposure)};
  }
  return WriteConfigRoot(path, root);
}

}  // namespace pike::tools
