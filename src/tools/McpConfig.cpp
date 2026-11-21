#include "pike/tools/McpConfig.hpp"

#include "pike/config/AgentPaths.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

namespace pike::tools {

// Wire shape of mcp.json. Named (not anonymous): glaze's reflection
// instantiates cross-TU templates over these types, which requires linkage.
namespace mcp_config_file {

constexpr glz::opts kJsonOpts{.error_on_unknown_keys = false};

struct FileOAuth {
  std::optional<std::string> client_id{};
  std::optional<std::string> authorization_endpoint{};
  std::optional<std::string> token_endpoint{};
  std::optional<std::string> scope{};
  std::optional<std::string> resource{};
  std::optional<std::int64_t> authorize_timeout_ms{};
  std::optional<std::int64_t> token_timeout_ms{};
};

struct FileServer {
  std::optional<std::string> name{};
  std::optional<std::string> transport{};
  std::optional<std::string> command{};
  std::optional<std::vector<std::string>> args{};
  std::optional<std::int64_t> initialize_timeout_ms{};
  std::optional<std::int64_t> request_timeout_ms{};
  std::optional<std::int64_t> max_frame_bytes{};
  std::optional<std::int64_t> max_stderr_bytes{};
  std::optional<std::string> record_path{};
  std::optional<std::string> url{};
  std::optional<std::int64_t> max_response_bytes{};
  std::optional<FileOAuth> oauth{};
};

struct FileConfig {
  std::optional<std::vector<FileServer>> servers{};
};

}  // namespace mcp_config_file

namespace {

using namespace mcp_config_file;

bool IsPortableServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

enum class LookupMode : std::uint8_t { kImplicit, kExplicit };

struct ConfigPath {
  std::string path{};
  LookupMode mode{LookupMode::kImplicit};
};

Result<std::string> ReadConfigFile(const ConfigPath& config_path) {
  if (config_path.path.empty()) {
    return std::string{};
  }
  std::FILE* file = std::fopen(config_path.path.c_str(), "rb");
  if (file == nullptr) {
    if (config_path.mode == LookupMode::kExplicit) {
      return Fail(ErrorCode::kNotFound,
                  "MCP config file named by PIKE_MCP_CONFIG does not exist: " +
                      config_path.path);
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
    return Fail(ErrorCode::kIoError,
                "failed to read MCP config: " + config_path.path);
  }
  return content;
}

void AppendFieldError(std::string& errors, std::string_view field) {
  if (!errors.empty()) {
    errors += "; ";
  }
  errors += field;
  errors += " must be positive";
}

void ApplyOptionalTimeout(const std::optional<std::int64_t>& wire,
                          std::chrono::milliseconds& target,
                          std::string_view field, std::string& errors) {
  if (!wire.has_value()) {
    return;
  }
  if (*wire <= 0) {
    AppendFieldError(errors, field);
    return;
  }
  target = std::chrono::milliseconds{*wire};
}

void ApplyOptionalSize(const std::optional<std::int64_t>& wire,
                       std::size_t& target, std::string_view field,
                       std::string& errors) {
  if (!wire.has_value()) {
    return;
  }
  if (*wire <= 0) {
    AppendFieldError(errors, field);
    return;
  }
  target = static_cast<std::size_t>(*wire);
}

bool IsHttpUrl(std::string_view url) noexcept {
  return url.starts_with("http://") || url.starts_with("https://");
}

Result<McpOAuthConfig> BuildOAuth(const FileOAuth& file,
                                  std::string_view server_name) {
  if (!file.client_id.has_value() || file.client_id->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"client_id\"");
  }
  if (!file.authorization_endpoint.has_value() ||
      file.authorization_endpoint->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"authorization_endpoint\"");
  }
  if (!file.token_endpoint.has_value() || file.token_endpoint->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + std::string{server_name} +
                    "' oauth is missing \"token_endpoint\"");
  }
  McpOAuthConfig oauth;
  oauth.client_id = *file.client_id;
  oauth.authorization_endpoint = *file.authorization_endpoint;
  oauth.token_endpoint = *file.token_endpoint;
  if (file.scope.has_value()) {
    oauth.scope = *file.scope;
  }
  if (file.resource.has_value()) {
    oauth.resource = *file.resource;
  }
  std::string errors;
  ApplyOptionalTimeout(file.authorize_timeout_ms, oauth.authorize_timeout,
                       "authorize_timeout_ms", errors);
  ApplyOptionalTimeout(file.token_timeout_ms, oauth.token_timeout,
                       "token_timeout_ms", errors);
  if (!errors.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "MCP config server '" +
                                                 std::string{server_name} +
                                                 "' oauth: " + errors);
  }
  return oauth;
}

McpTransport ParseTransport(const FileServer& entry) {
  if (!entry.transport.has_value() || *entry.transport == "stdio") {
    return McpTransport::kStdio;
  }
  if (*entry.transport == "http") {
    return McpTransport::kHttp;
  }
  return McpTransport::kStdio;
}

Result<McpServerConfig> BuildStdioServer(const FileServer& entry,
                                         const std::string& name) {
  if (entry.url.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"url\" but the stdio transport does not use it");
  }
  if (entry.oauth.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"oauth\" but the stdio transport does not use it");
  }
  if (!entry.command.has_value() || entry.command->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' is missing \"command\"");
  }
  McpServerConfig server;
  server.name = name;
  server.argv.push_back(*entry.command);
  if (entry.args.has_value()) {
    server.argv.insert(server.argv.end(), entry.args->begin(),
                       entry.args->end());
  }
  std::string errors;
  ApplyOptionalTimeout(entry.initialize_timeout_ms, server.initialize_timeout,
                       "initialize_timeout_ms", errors);
  ApplyOptionalTimeout(entry.request_timeout_ms, server.request_timeout,
                       "request_timeout_ms", errors);
  ApplyOptionalSize(entry.max_frame_bytes, server.max_frame_bytes,
                    "max_frame_bytes", errors);
  ApplyOptionalSize(entry.max_stderr_bytes, server.max_stderr_bytes,
                    "max_stderr_bytes", errors);
  if (!errors.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "': " + errors);
  }
  if (entry.record_path.has_value()) {
    // Empty means disabled, matching the McpServerConfig default.
    server.record_path = *entry.record_path;
  }
  return server;
}

Result<McpHttpServerConfig> BuildHttpServer(const FileServer& entry,
                                            const std::string& name) {
  if (entry.command.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' uses the http transport and must not set \"command\"");
  }
  if (entry.record_path.has_value() && !entry.record_path->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name +
                    "' sets \"record_path\" but this build records only "
                    "the stdio transport");
  }
  if (!entry.url.has_value() || !IsHttpUrl(*entry.url)) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "' needs an http(s) \"url\"");
  }
  McpHttpServerConfig server;
  server.name = name;
  server.url = *entry.url;
  std::string errors;
  ApplyOptionalTimeout(entry.initialize_timeout_ms, server.initialize_timeout,
                       "initialize_timeout_ms", errors);
  ApplyOptionalTimeout(entry.request_timeout_ms, server.request_timeout,
                       "request_timeout_ms", errors);
  ApplyOptionalSize(entry.max_response_bytes, server.max_response_bytes,
                    "max_response_bytes", errors);
  if (!errors.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP config server '" + name + "': " + errors);
  }
  if (entry.oauth.has_value()) {
    auto oauth = BuildOAuth(*entry.oauth, name);
    if (!oauth.has_value()) {
      return std::unexpected(oauth.error());
    }
    server.oauth = std::move(*oauth);
  }
  return server;
}

Result<McpConfig> LoadSingleMcpFile(const ConfigPath& config_path) {
  McpConfig config;
  auto content = ReadConfigFile(config_path);
  if (!content.has_value()) {
    return std::unexpected(content.error());
  }
  if (content->empty()) {
    return config;
  }
  config.source_path = config_path.path;

  FileConfig file;
  if (const auto ec = glz::read<kJsonOpts>(file, *content); ec) {
    return Fail(ErrorCode::kParseError, "failed to parse MCP config " +
                                            config_path.path + ": " +
                                            glz::format_error(ec, *content));
  }
  if (!file.servers.has_value()) {
    return config;
  }

  for (std::size_t index = 0; index < file.servers->size(); ++index) {
    const FileServer& entry = (*file.servers)[index];
    const std::string position = "servers[" + std::to_string(index) + "]";
    if (!entry.name.has_value() || !IsPortableServerName(*entry.name)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config " + position +
                      " needs a name matching [A-Za-z0-9_-]{1,64}");
    }
    const std::string& name = *entry.name;
    for (const McpServerDefinition& existing : config.servers) {
      if (existing.Name() == name) {
        return Fail(ErrorCode::kInvalidArgument,
                    "MCP config defines server '" + name + "' more than once");
      }
    }

    if (entry.transport.has_value() && *entry.transport != "stdio" &&
        *entry.transport != "http") {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name +
                      "' uses unsupported transport '" + *entry.transport +
                      "' (this build supports stdio and http)");
    }

    const McpTransport transport = ParseTransport(entry);
    McpServerDefinition definition;
    definition.transport = transport;
    if (transport == McpTransport::kStdio) {
      PIKE_ASSIGN_OR_RETURN(definition.stdio, BuildStdioServer(entry, name));
    } else {
      PIKE_ASSIGN_OR_RETURN(definition.http, BuildHttpServer(entry, name));
    }
    config.servers.push_back(std::move(definition));
  }
  return config;
}

}  // namespace

Result<McpConfig> LoadMcpConfig(const LoadMcpConfigOptions& options) {
  if (const char* explicit_path = std::getenv("PIKE_MCP_CONFIG");
      explicit_path != nullptr && explicit_path[0] != '\0') {
    return LoadSingleMcpFile(
        ConfigPath{.path = explicit_path, .mode = LookupMode::kExplicit});
  }

  McpConfig merged;
  const auto agent_dir = pike::config::ResolveAgentDir(options.agent_dir);
  if (agent_dir.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        McpConfig user_cfg,
        LoadSingleMcpFile(ConfigPath{
            .path = pike::config::UserMcpConfigPath(*agent_dir),
            .mode = LookupMode::kImplicit,
        }));
    merged = std::move(user_cfg);
  }

  if (options.project_trusted && !options.cwd.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        McpConfig project_cfg,
        LoadSingleMcpFile(ConfigPath{
            .path = pike::config::ProjectMcpConfigPath(options.cwd),
            .mode = LookupMode::kImplicit,
        }));
    if (!project_cfg.source_path.empty()) {
      if (merged.source_path.empty()) {
        merged.source_path = project_cfg.source_path;
      }
      for (McpServerDefinition& server : project_cfg.servers) {
        bool replaced = false;
        for (McpServerDefinition& existing : merged.servers) {
          if (existing.Name() == server.Name()) {
            existing = std::move(server);
            replaced = true;
            break;
          }
        }
        if (!replaced) {
          merged.servers.push_back(std::move(server));
        }
      }
    }
  }
  return merged;
}

}  // namespace pike::tools
