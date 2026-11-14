#include "pike/tools/McpConfig.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

namespace pike::tools {
namespace {

constexpr glz::opts kJsonOpts{.error_on_unknown_keys = false};

struct FileServer {
  std::optional<std::string> name{};
  std::optional<std::string> transport{};
  std::optional<std::string> command{};
  std::optional<std::vector<std::string>> args{};
  std::optional<std::int64_t> initialize_timeout_ms{};
  std::optional<std::int64_t> request_timeout_ms{};
  std::optional<std::int64_t> max_frame_bytes{};
  std::optional<std::int64_t> max_stderr_bytes{};
};

struct FileConfig {
  std::optional<std::vector<FileServer>> servers{};
};

bool IsPortableServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

std::string ConfigHome() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return xdg;
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::string{home} + "/.config";
  }
  return {};
}

enum class LookupMode : std::uint8_t { kImplicit, kExplicit };

struct ConfigPath {
  std::string path{};
  LookupMode mode{LookupMode::kImplicit};
};

ConfigPath ResolvePath() {
  if (const char* explicit_path = std::getenv("PIKE_MCP_CONFIG");
      explicit_path != nullptr && explicit_path[0] != '\0') {
    return {.path = explicit_path, .mode = LookupMode::kExplicit};
  }
  const std::string home = ConfigHome();
  if (home.empty()) {
    return {};
  }
  return {.path = home + "/pike/mcp.json", .mode = LookupMode::kImplicit};
}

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

}  // namespace

Result<McpConfig> LoadMcpConfig() {
  const ConfigPath config_path = ResolvePath();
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
    return Fail(ErrorCode::kParseError,
                "failed to parse MCP config " + config_path.path + ": " +
                    glz::format_error(ec, *content));
  }
  if (!file.servers.has_value()) {
    return config;
  }

  for (std::size_t index = 0; index < file.servers->size(); ++index) {
    const FileServer& entry = (*file.servers)[index];
    const std::string position =
        "servers[" + std::to_string(index) + "]";
    if (!entry.name.has_value() || !IsPortableServerName(*entry.name)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config " + position +
                      " needs a name matching [A-Za-z0-9_-]{1,64}");
    }
    const std::string& name = *entry.name;
    for (const McpServerConfig& existing : config.servers) {
      if (existing.name == name) {
        return Fail(ErrorCode::kInvalidArgument,
                    "MCP config defines server '" + name + "' more than once");
      }
    }
    if (entry.transport.has_value() && *entry.transport != "stdio") {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP config server '" + name + "' uses unsupported transport '" +
                      *entry.transport + "' (this build supports stdio)");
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
    config.servers.push_back(std::move(server));
  }
  return config;
}

}  // namespace pike::tools
