#include "pike/cli/McpCommand.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::cli {

namespace mcp_list_wire {

struct McpListServerWire {
  std::string name{};
  std::string scope{};
  std::string transport{};
  bool enabled{true};
  std::string state{};
  std::string exposure{};
  std::optional<std::string> description{};
  std::optional<std::string> command{};
  std::optional<std::vector<std::string>> args{};
  std::optional<std::string> url{};
  std::string sourcePath{};
  std::optional<std::string> override_path{};
  std::vector<std::string> tools{};
  std::optional<std::string> error{};
};

struct McpListWire {
  std::vector<McpListServerWire> servers{};
};

}  // namespace mcp_list_wire

}  // namespace pike::cli

template <>
struct glz::meta<pike::cli::mcp_list_wire::McpListServerWire> {
  using T = pike::cli::mcp_list_wire::McpListServerWire;
  static constexpr auto value =  // NOLINT(readability-identifier-naming)
      glz::object("name", &T::name, "scope", &T::scope, "transport",
                  &T::transport, "enabled", &T::enabled, "state", &T::state,
                  "exposure", &T::exposure, "description", &T::description,
                  "command", &T::command, "args", &T::args, "url", &T::url,
                  "sourcePath", &T::sourcePath, "override", &T::override_path,
                  "tools", &T::tools, "error", &T::error);
};

namespace pike::cli {
namespace {

void EmitOut(std::string_view text, std::string* capture) {
  if (capture != nullptr) {
    capture->append(text);
    capture->push_back('\n');
    return;
  }
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fputc('\n', stdout);
}

void EmitErr(std::string_view text, std::string* capture) {
  if (capture != nullptr) {
    capture->append(text);
    capture->push_back('\n');
    return;
  }
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

std::string ResolveCwd(std::string_view cwd) {
  if (!cwd.empty()) {
    return std::string{cwd};
  }
  char buf[PATH_MAX];
  if (::getcwd(buf, sizeof(buf)) != nullptr) {
    return std::string{buf};
  }
  return ".";
}

std::string HelpText() {
  return "Usage:\n"
         "  pike mcp list [--json]\n"
         "  pike mcp add <name> [options] (--url <url> | <url> | -- <command> "
         "[args...])\n"
         "  pike mcp remove <name> [-l | --local | --project]\n"
         "  pike mcp login <name> [-l | --local | --project] [--timeout "
         "<seconds>]\n"
         "  pike mcp logout <name> [-l | --local | --project]\n\n"
         "Options:\n"
         "  -l, --local, --project              Use ./.pike/mcp.json "
         "(default: user config-dir)\n"
         "  --json                              Emit JSON output (list)\n"
         "  --url <url>                         Streamable HTTP server URL "
         "(add)\n"
         "  --transport <stdio|http>            Explicit transport (add)\n"
         "  --exposure <mode>                   deferred (default), direct, "
         "hidden\n"
         "  --disabled                          Add server in disabled state\n"
         "  --description <text>                One-line server description\n"
         "  --cwd <dir>                         Working directory for stdio "
         "servers\n"
         "  --env KEY=VALUE                     Stdio env var (repeatable)\n"
         "  --header KEY=VALUE                  HTTP header (KEY=VALUE or "
         "KEY:VALUE, repeatable)\n"
         "  --bearer-token-env-var <NAME>       Send Authorization: Bearer "
         "${NAME}\n"
         "  --oauth-client-id <id>              OAuth client id (http)\n"
         "  --oauth-client-secret <secret>      OAuth client secret (http)\n"
         "  --oauth-callback-port <port>        OAuth loopback callback port "
         "(1..65535)\n"
         "  --oauth-client-name <name>          OAuth dynamic client name\n"
         "  --oauth-client-registration <mode>  auto, cimd, or dcr\n"
         "  --timeout <seconds>                 Timeout in seconds "
         "(add/login)\n";
}

bool IsLocalScopeFlag(std::string_view arg) noexcept {
  return arg == "-l" || arg == "--local" || arg == "--project";
}

bool IsValidEnvVarName(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  const auto is_alpha = [](char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
  };
  const auto is_alnum = [&](char ch) noexcept {
    return is_alpha(ch) || (ch >= '0' && ch <= '9');
  };
  if (!is_alpha(name.front())) {
    return false;
  }
  for (std::size_t i = 1; i < name.size(); ++i) {
    if (!is_alnum(name[i])) {
      return false;
    }
  }
  return true;
}

std::optional<double> ParsePositiveSeconds(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  double value = 0.0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size() ||
      !std::isfinite(value) || value <= 0.0) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::uint16_t> ParsePortNumber(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  std::uint32_t port = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), port);
  if (ec != std::errc{} || ptr != text.data() + text.size() || port < 1 ||
      port > 65535) {
    return std::nullopt;
  }
  return static_cast<std::uint16_t>(port);
}

std::optional<std::string> TakeFlagValue(std::span<const std::string_view> args,
                                         std::size_t& i, std::string_view flag,
                                         std::string* err) {
  if (i + 1 >= args.size()) {
    EmitErr("Error: missing value for " + std::string{flag}, err);
    return std::nullopt;
  }
  return std::string{args[++i]};
}

std::optional<std::string> ResolveScopeTargetPath(bool local_scope,
                                                  std::string_view cwd,
                                                  std::string_view config_dir,
                                                  std::string* err) {
  if (local_scope) {
    return pike::config::ProjectMcpConfigPath(ResolveCwd(cwd));
  }
  auto resolved_cfg = pike::config::ResolveConfigDir(config_dir);
  if (!resolved_cfg.has_value()) {
    EmitErr(pike::FormatError(resolved_cfg.error()), err);
    return std::nullopt;
  }
  return pike::config::UserMcpConfigPath(*resolved_cfg);
}

std::string_view ScopeName(pike::tools::McpConfigScope scope) noexcept {
  switch (scope) {
    case pike::tools::McpConfigScope::kProject:
      return "project";
    case pike::tools::McpConfigScope::kExplicit:
      return "explicit";
    case pike::tools::McpConfigScope::kUser:
      return "user";
  }
  return "user";
}

int CmdList(std::span<const std::string_view> args, std::string_view cwd,
            std::string_view config_dir, std::string* out, std::string* err) {
  bool json_mode = false;
  for (const std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(HelpText(), out);
      return 0;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
    return 2;
  }

  const pike::tools::LoadMcpConfigOptions opts{
      .cwd = ResolveCwd(cwd),
      .config_dir = std::string{config_dir},
      .project_trusted = true,
  };
  auto cfg = pike::tools::LoadMcpConfig(opts);
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return 1;
  }

  if (json_mode) {
    mcp_list_wire::McpListWire list_wire;
    list_wire.servers.reserve(cfg->servers.size());
    for (const pike::tools::McpServerDefinition& s : cfg->servers) {
      mcp_list_wire::McpListServerWire item;
      item.name = s.Name();
      item.scope = std::string{ScopeName(s.scope)};
      item.transport =
          s.transport == pike::tools::McpTransport::kStdio ? "stdio" : "http";
      item.enabled = s.enabled;
      item.state = s.enabled ? "configured" : "disabled";
      item.exposure =
          std::string{pike::tools::ToolExposureToString(s.exposure)};
      if (!s.description.empty()) {
        item.description = s.description;
      }
      if (s.transport == pike::tools::McpTransport::kStdio) {
        if (!s.stdio.argv.empty()) {
          item.command = s.stdio.argv[0];
          std::vector<std::string> argv_tail;
          if (s.stdio.argv.size() > 1) {
            argv_tail.assign(s.stdio.argv.begin() + 1, s.stdio.argv.end());
          }
          item.args = std::move(argv_tail);
        }
      } else {
        item.url = s.http.url;
      }
      item.sourcePath = s.source_path;
      if (!s.override_path.empty()) {
        item.override_path = s.override_path;
      }
      list_wire.servers.push_back(std::move(item));
    }
    auto encoded = glz::write_json(list_wire);
    if (!encoded.has_value()) {
      EmitErr("Error: failed to serialize MCP server list as JSON", err);
      return 1;
    }
    EmitOut(*encoded, out);
    return 0;
  }

  if (cfg->servers.empty()) {
    EmitOut("No MCP servers configured.", out);
    return 0;
  }
  for (const pike::tools::McpServerDefinition& s : cfg->servers) {
    const std::string_view scope = ScopeName(s.scope);
    const std::string_view transport =
        s.transport == pike::tools::McpTransport::kStdio ? "stdio" : "http";
    std::string target;
    if (s.transport == pike::tools::McpTransport::kStdio) {
      for (std::size_t i = 0; i < s.stdio.argv.size(); ++i) {
        if (i > 0) target.push_back(' ');
        target += s.stdio.argv[i];
      }
    } else {
      target = s.http.url;
    }
    std::string line =
        s.Name() + "  [" + std::string{scope} + "]  " + std::string{transport} +
        "  exposure=" +
        std::string{pike::tools::ToolExposureToString(s.exposure)} +
        (s.enabled ? "" : "  [disabled]") + "  " + target;
    if (!s.override_path.empty()) {
      line += "  (override: " + s.override_path + ")";
    }
    EmitOut(line, out);
  }
  return 0;
}

struct AddArgs {
  std::string name;
  bool project_scope = false;
  bool help_requested = false;
  std::string transport_opt;
  std::string url_opt;
  pike::tools::ToolExposure exposure = pike::tools::ToolExposure::kDeferred;
  bool enabled = true;
  std::string description;
  std::string server_cwd;
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::pair<std::string, std::string>> headers;
  std::optional<std::string> bearer_token_env_var;
  bool has_oauth = false;
  pike::tools::McpOAuthConfig oauth{};
  std::optional<double> timeout_sec;
  std::vector<std::string> positionals;
};

bool ParseOAuthAddFlag(std::span<const std::string_view> args, std::size_t& i,
                       AddArgs& parsed_args, std::string* err) {
  const std::string_view arg = args[i];
  if (arg == "--oauth-client-id") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    if (v->empty()) {
      EmitErr("Error: --oauth-client-id must not be empty", err);
      return false;
    }
    parsed_args.oauth.client_id = std::move(*v);
    parsed_args.has_oauth = true;
    return true;
  }
  if (arg == "--oauth-client-secret") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    parsed_args.oauth.client_secret = std::move(*v);
    parsed_args.has_oauth = true;
    return true;
  }
  if (arg == "--oauth-callback-port") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    const auto port = ParsePortNumber(*v);
    if (!port.has_value()) {
      EmitErr("Error: --oauth-callback-port must be an integer in 1..65535",
              err);
      return false;
    }
    parsed_args.oauth.callback_port = port;
    parsed_args.has_oauth = true;
    return true;
  }
  if (arg == "--oauth-client-name") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    if (v->empty()) {
      EmitErr("Error: --oauth-client-name must not be empty", err);
      return false;
    }
    parsed_args.oauth.client_name = std::move(*v);
    parsed_args.has_oauth = true;
    return true;
  }
  if (arg == "--oauth-client-registration") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    if (*v != "auto" && *v != "cimd" && *v != "dcr") {
      EmitErr(
          "Error: --oauth-client-registration must be 'auto', 'cimd', or "
          "'dcr'",
          err);
      return false;
    }
    parsed_args.oauth.client_registration = std::move(*v);
    parsed_args.has_oauth = true;
    return true;
  }
  EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
  return false;
}

bool ParseAddFlag(std::span<const std::string_view> args, std::size_t& i,
                  AddArgs& parsed_args, std::string* err) {
  const std::string_view arg = args[i];
  if (arg.starts_with("--oauth-")) {
    return ParseOAuthAddFlag(args, i, parsed_args, err);
  }
  if (arg == "-h" || arg == "--help") {
    parsed_args.help_requested = true;
    return true;
  }
  if (IsLocalScopeFlag(arg)) {
    parsed_args.project_scope = true;
    return true;
  }
  if (arg == "--disabled") {
    parsed_args.enabled = false;
    return true;
  }
  if (arg == "--url") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    if (v->empty()) {
      EmitErr("Error: --url must not be empty", err);
      return false;
    }
    parsed_args.url_opt = std::move(*v);
    return true;
  }
  if (arg == "--transport") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    parsed_args.transport_opt = std::move(*v);
    return true;
  }
  if (arg == "--exposure") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    auto parsed = pike::tools::ParseToolExposure(*v);
    if (!parsed.has_value()) {
      EmitErr(pike::FormatError(parsed.error()), err);
      return false;
    }
    parsed_args.exposure = *parsed;
    return true;
  }
  if (arg == "--description") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    parsed_args.description = std::move(*v);
    return true;
  }
  if (arg == "--cwd") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    parsed_args.server_cwd = std::move(*v);
    return true;
  }
  if (arg == "--env") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    const std::size_t eq = v->find('=');
    if (eq == std::string::npos || eq == 0) {
      EmitErr("Error: --env expects KEY=VALUE", err);
      return false;
    }
    parsed_args.env.emplace_back(v->substr(0, eq), v->substr(eq + 1));
    return true;
  }
  if (arg == "--header") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    const std::size_t sep = v->find_first_of(":=");
    if (sep == std::string::npos || sep == 0) {
      EmitErr("Error: --header expects KEY=VALUE or KEY:VALUE", err);
      return false;
    }
    std::string val = v->substr(sep + 1);
    while (!val.empty() && val.front() == ' ') val.erase(val.begin());
    parsed_args.headers.emplace_back(v->substr(0, sep), std::move(val));
    return true;
  }
  if (arg == "--bearer-token-env-var") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    if (!IsValidEnvVarName(*v)) {
      EmitErr(
          "Error: --bearer-token-env-var expects a valid environment variable "
          "name",
          err);
      return false;
    }
    parsed_args.bearer_token_env_var = std::move(*v);
    return true;
  }
  if (arg == "--timeout") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    const auto parsed = ParsePositiveSeconds(*v);
    if (!parsed.has_value()) {
      EmitErr("Error: --timeout must be a positive number of seconds", err);
      return false;
    }
    parsed_args.timeout_sec = parsed;
    return true;
  }
  EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
  return false;
}

std::optional<pike::tools::McpServerDefinition> BuildMcpServerDef(
    AddArgs& a, std::string* err) {
  if (a.name.empty() || (a.url_opt.empty() && a.positionals.empty())) {
    EmitErr("Error: pike mcp add requires <name> and either a URL or command",
            err);
    return std::nullopt;
  }
  if (!a.transport_opt.empty() && a.transport_opt != "http" &&
      a.transport_opt != "stdio") {
    EmitErr("Error: --transport must be 'stdio' or 'http'", err);
    return std::nullopt;
  }
  if (!a.url_opt.empty() && !a.positionals.empty()) {
    EmitErr("Error: --url cannot be combined with positional URL or command",
            err);
    return std::nullopt;
  }
  if (!a.url_opt.empty() && a.transport_opt == "stdio") {
    EmitErr("Error: --url cannot be used with --transport stdio", err);
    return std::nullopt;
  }

  pike::tools::McpServerDefinition def;
  def.enabled = a.enabled;
  def.exposure = a.exposure;
  def.description = a.description;

  const bool is_http = a.transport_opt == "http" || !a.url_opt.empty() ||
                       (a.transport_opt.empty() && !a.positionals.empty() &&
                        (a.positionals[0].starts_with("http://") ||
                         a.positionals[0].starts_with("https://")));
  if (is_http) {
    if (!a.env.empty() || !a.server_cwd.empty()) {
      EmitErr("Error: --env and --cwd only apply to stdio servers", err);
      return std::nullopt;
    }
    if (a.url_opt.empty() && a.positionals.size() > 1) {
      EmitErr("Error: HTTP MCP server expects a single URL", err);
      return std::nullopt;
    }
    const std::string resolved_url =
        !a.url_opt.empty() ? std::move(a.url_opt) : std::move(a.positionals[0]);
    if (!resolved_url.starts_with("http://") &&
        !resolved_url.starts_with("https://")) {
      EmitErr("Error: HTTP MCP server URL must start with http:// or https://",
              err);
      return std::nullopt;
    }
    def.transport = pike::tools::McpTransport::kHttp;
    def.http.name = a.name;
    def.http.url = resolved_url;
    def.http.headers = std::move(a.headers);
    if (a.bearer_token_env_var.has_value()) {
      def.http.headers.emplace_back(
          "Authorization", "Bearer ${" + *a.bearer_token_env_var + "}");
    }
    if (a.has_oauth) {
      def.http.oauth = std::move(a.oauth);
    }
    if (a.timeout_sec.has_value()) {
      def.http.request_timeout = std::chrono::milliseconds{
          std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(
                                        *a.timeout_sec * 1000.0)))};
    }
  } else {
    if (!a.headers.empty() || a.bearer_token_env_var.has_value() ||
        a.has_oauth) {
      EmitErr(
          "Error: --header, --bearer-token-env-var, and --oauth-* options only "
          "apply to HTTP servers",
          err);
      return std::nullopt;
    }
    def.transport = pike::tools::McpTransport::kStdio;
    def.stdio.name = a.name;
    def.stdio.argv = std::move(a.positionals);
    def.stdio.env = std::move(a.env);
    def.stdio.cwd = std::move(a.server_cwd);
    if (a.timeout_sec.has_value()) {
      def.stdio.request_timeout = std::chrono::milliseconds{
          std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(
                                        *a.timeout_sec * 1000.0)))};
    }
  }
  return def;
}

int CmdAdd(std::span<const std::string_view> args, std::string_view cwd,
           std::string_view config_dir, std::string* out, std::string* err) {
  if (args.empty()) {
    EmitErr("Error: pike mcp add requires a server name", err);
    return 2;
  }
  AddArgs parsed_args;
  bool after_dashdash = false;

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (!after_dashdash && arg == "--") {
      after_dashdash = true;
      continue;
    }
    if (!after_dashdash && arg.starts_with('-')) {
      if (!ParseAddFlag(args, i, parsed_args, err)) {
        return 2;
      }
      if (parsed_args.help_requested) {
        EmitOut(HelpText(), out);
        return 0;
      }
      continue;
    }
    if (parsed_args.name.empty()) {
      parsed_args.name = std::string{arg};
    } else {
      parsed_args.positionals.emplace_back(arg);
    }
  }

  auto def = BuildMcpServerDef(parsed_args, err);
  if (!def.has_value()) {
    return 2;
  }

  auto target_path =
      ResolveScopeTargetPath(parsed_args.project_scope, cwd, config_dir, err);
  if (!target_path.has_value()) {
    return 1;
  }

  const pike::Status st = pike::tools::AddMcpServerConfig(*target_path, *def);
  if (!st.has_value()) {
    EmitErr(pike::FormatError(st.error()), err);
    return 1;
  }
  EmitOut("Added MCP server '" + parsed_args.name + "' to " + *target_path,
          out);
  return 0;
}

int CmdRemove(std::span<const std::string_view> args, std::string_view cwd,
              std::string_view config_dir, std::string* out, std::string* err) {
  std::string name;
  bool project_scope = false;
  for (std::string_view arg : args) {
    if (arg == "-h" || arg == "--help") {
      EmitOut(HelpText(), out);
      return 0;
    }
    if (IsLocalScopeFlag(arg)) {
      project_scope = true;
    } else if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
      return 2;
    } else if (name.empty()) {
      name = std::string{arg};
    } else {
      EmitErr("Error: unexpected argument '" + std::string{arg} + "'", err);
      return 2;
    }
  }
  if (name.empty()) {
    EmitErr("Error: pike mcp remove requires a server name", err);
    return 2;
  }
  auto target_path =
      ResolveScopeTargetPath(project_scope, cwd, config_dir, err);
  if (!target_path.has_value()) {
    return 1;
  }
  auto removed = pike::tools::RemoveMcpServerConfig(*target_path, name);
  if (!removed.has_value()) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  if (!*removed) {
    EmitErr("Error: MCP server '" + name + "' not found in " + *target_path,
            err);
    return 1;
  }
  EmitOut("Removed MCP server '" + name + "' from " + *target_path, out);
  return 0;
}

struct ServerScopeArgs {
  std::string name{};
  bool local_scope{false};
  std::optional<double> timeout_sec{};
  bool help_requested{false};
};

std::optional<ServerScopeArgs> ParseServerScopeArgs(
    std::span<const std::string_view> args, bool allow_timeout,
    std::string_view subcommand, std::string* err) {
  ServerScopeArgs parsed;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "-h" || arg == "--help") {
      parsed.help_requested = true;
      return parsed;
    }
    if (IsLocalScopeFlag(arg)) {
      parsed.local_scope = true;
      continue;
    }
    if (allow_timeout && arg == "--timeout") {
      auto v = TakeFlagValue(args, i, arg, err);
      if (!v) return std::nullopt;
      const auto sec = ParsePositiveSeconds(*v);
      if (!sec.has_value()) {
        EmitErr("Error: --timeout must be a positive number of seconds", err);
        return std::nullopt;
      }
      parsed.timeout_sec = sec;
      continue;
    }
    if (arg.starts_with('-')) {
      EmitErr("Error: unknown option '" + std::string{arg} + "'", err);
      return std::nullopt;
    }
    if (parsed.name.empty()) {
      parsed.name = std::string{arg};
      continue;
    }
    EmitErr("Error: unexpected argument '" + std::string{arg} + "'", err);
    return std::nullopt;
  }
  if (parsed.name.empty()) {
    EmitErr("Error: pike mcp " + std::string{subcommand} +
                " requires a server name",
            err);
    return std::nullopt;
  }
  return parsed;
}

std::optional<pike::tools::McpServerDefinition> LoadTargetServer(
    std::string_view cwd, std::string_view config_dir, std::string_view name,
    bool local_scope, std::string* err) {
  const pike::tools::LoadMcpConfigOptions opts{
      .cwd = ResolveCwd(cwd),
      .config_dir = std::string{config_dir},
      .project_trusted = true,
  };
  auto cfg = pike::tools::LoadMcpConfig(opts);
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return std::nullopt;
  }
  for (const auto& s : cfg->servers) {
    if (s.Name() == name) {
      if (local_scope && s.scope != pike::tools::McpConfigScope::kProject) {
        EmitErr("Error: MCP server '" + std::string{name} +
                    "' is not defined in local .pike/mcp.json",
                err);
        return std::nullopt;
      }
      return s;
    }
  }
  EmitErr("Error: MCP server '" + std::string{name} + "' not found", err);
  return std::nullopt;
}

int CmdLogin(std::span<const std::string_view> args, std::string_view cwd,
             std::string_view config_dir, std::string* out, std::string* err) {
  auto parsed =
      ParseServerScopeArgs(args, /*allow_timeout=*/true, "login", err);
  if (!parsed.has_value()) {
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(HelpText(), out);
    return 0;
  }
  auto found =
      LoadTargetServer(cwd, config_dir, parsed->name, parsed->local_scope, err);
  if (!found.has_value()) {
    return 1;
  }
  if (found->transport != pike::tools::McpTransport::kHttp ||
      !found->http.oauth.has_value()) {
    EmitErr(
        "Error: MCP server '" + parsed->name + "' is not an HTTP OAuth server",
        err);
    return 1;
  }

  std::chrono::milliseconds timeout_ms = std::chrono::seconds{300};
  if (parsed->timeout_sec.has_value()) {
    timeout_ms = std::chrono::milliseconds{std::max<std::int64_t>(
        1, static_cast<std::int64_t>(
               std::llround(*parsed->timeout_sec * 1000.0)))};
  }
  pike::tools::McpHttpServerConfig http_cfg = found->http;
  http_cfg.oauth->authorize_timeout = timeout_ms;
  http_cfg.oauth->token_timeout =
      std::min(http_cfg.oauth->token_timeout, timeout_ms);
  http_cfg.initialize_timeout =
      std::min(http_cfg.initialize_timeout, timeout_ms);
  http_cfg.request_timeout = std::min(http_cfg.request_timeout, timeout_ms);

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  if (!http.has_value()) {
    EmitErr(pike::FormatError(http.error()), err);
    return 1;
  }
  std::optional<pike::Status> result;
  const std::string& name = parsed->name;
  pike::AsyncOp op = pike::tools::McpHost::StartAuthenticateHttpServer(
      loop, *http, http_cfg,
      [&result](pike::Status r) { result = std::move(r); },
      [name, out](std::string_view url) {
        EmitOut("Open this URL to authorize MCP server '" + name + "':\n" +
                    std::string{url},
                out);
      });
  if (!result.has_value()) {
    const pike::Status pumped =
        loop.RunUntil(op.op, pike::EventLoop::Now() + timeout_ms);
    if (!pumped.has_value()) {
      op.Cancel();
      EmitErr(pike::FormatError(pumped.error()), err);
      return 1;
    }
  }
  if (!result.has_value() || !result->has_value()) {
    op.Cancel();
    EmitErr(result.has_value() ? pike::FormatError(result->error())
                               : "Error: OAuth login completed without result",
            err);
    return 1;
  }
  EmitOut("Authenticated MCP server '" + name + "'.", out);
  return 0;
}

int CmdLogout(std::span<const std::string_view> args, std::string_view cwd,
              std::string_view config_dir, std::string* out, std::string* err) {
  auto parsed =
      ParseServerScopeArgs(args, /*allow_timeout=*/false, "logout", err);
  if (!parsed.has_value()) {
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(HelpText(), out);
    return 0;
  }
  auto found =
      LoadTargetServer(cwd, config_dir, parsed->name, parsed->local_scope, err);
  if (!found.has_value()) {
    return 1;
  }
  if (found->transport != pike::tools::McpTransport::kHttp) {
    EmitErr("Error: MCP server '" + parsed->name + "' does not use HTTP/OAuth",
            err);
    return 1;
  }
  auto removed = pike::tools::McpHost::RemoveOAuthCredential(
      found->http.url, found->http.credential_store_path);
  if (!removed.has_value()) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  EmitOut(*removed ? ("Removed stored credentials for '" + parsed->name + "'.")
                   : ("No stored credentials for '" + parsed->name + "'."),
          out);
  return 0;
}

}  // namespace

int RunMcpCommand(std::span<const std::string_view> args, std::string_view cwd,
                  std::string_view config_dir, std::string* output_capture,
                  std::string* error_capture) {
  if (args.empty() || args[0] == "--help" || args[0] == "-h" ||
      args[0] == "help") {
    EmitOut(HelpText(), output_capture);
    return 0;
  }
  const std::string_view sub = args[0];
  const auto rest = args.subspan(1);
  if (sub == "list") {
    return CmdList(rest, cwd, config_dir, output_capture, error_capture);
  }
  if (sub == "add") {
    return CmdAdd(rest, cwd, config_dir, output_capture, error_capture);
  }
  if (sub == "remove" || sub == "rm") {
    return CmdRemove(rest, cwd, config_dir, output_capture, error_capture);
  }
  if (sub == "login") {
    return CmdLogin(rest, cwd, config_dir, output_capture, error_capture);
  }
  if (sub == "logout") {
    return CmdLogout(rest, cwd, config_dir, output_capture, error_capture);
  }
  EmitErr(
      "Error: unknown mcp subcommand '" + std::string{sub} + "'\n" + HelpText(),
      error_capture);
  return 2;
}

}  // namespace pike::cli
