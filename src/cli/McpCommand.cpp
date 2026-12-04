#include "pike/cli/McpCommand.hpp"

#include "CliUtils.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::cli {
namespace {

using detail::ArgKind;
using detail::ArgSpec;
using detail::EmitErr;
using detail::EmitOut;
using detail::ParseArgs;

constexpr std::string_view kHelpText =
    "Usage:\n"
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
    "  --url <url>                         Streamable HTTP server URL (add)\n"
    "  --transport <stdio|http>            Explicit transport (add)\n"
    "  --exposure <mode>                   deferred (default), direct, hidden\n"
    "  --disabled                          Add server in disabled state\n"
    "  --description <text>                One-line server description\n"
    "  --cwd <dir>                         Working directory for stdio "
    "servers\n"
    "  --env KEY=VALUE                     Stdio env var (repeatable)\n"
    "  --header KEY=VALUE                  HTTP header (KEY=VALUE or "
    "KEY:VALUE, repeatable)\n"
    "  --bearer-token-env-var <NAME>       Send Authorization: Bearer ${NAME}\n"
    "  --oauth-client-id <id>              OAuth client id (http)\n"
    "  --oauth-client-secret <secret>      OAuth client secret (http)\n"
    "  --oauth-callback-port <port>        OAuth loopback callback port "
    "(1..65535)\n"
    "  --oauth-client-name <name>          OAuth dynamic client name\n"
    "  --oauth-client-registration <mode>  auto, cimd, or dcr\n"
    "  --timeout <seconds>                 Timeout in seconds (add/login)\n";

std::string ResolveCwd(std::string_view cwd) {
  return cwd.empty() ? pike::config::ResolvePath(".") : std::string{cwd};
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

std::optional<pike::tools::McpConfig> LoadMcp(std::string_view cwd,
                                              std::string_view config_dir,
                                              std::string* err) {
  auto cfg = pike::tools::LoadMcpConfig({.cwd = ResolveCwd(cwd),
                                         .config_dir = std::string{config_dir},
                                         .project_trusted = true});
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return std::nullopt;
  }
  return std::move(*cfg);
}

std::optional<std::string> ResolveScopePath(bool local_scope,
                                            std::string_view cwd,
                                            std::string_view config_dir,
                                            std::string* err) {
  if (local_scope) return pike::config::ProjectMcpConfigPath(ResolveCwd(cwd));
  auto cfg = pike::config::ResolveConfigDir(config_dir);
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return std::nullopt;
  }
  return pike::config::UserMcpConfigPath(*cfg);
}

ArgSpec TimeoutSpec(std::optional<double>* dst) {
  return ArgSpec::ValueCb("--timeout", [dst](std::string_view v) -> Status {
    const auto sec = detail::ParsePositiveSeconds(v);
    if (!sec) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: --timeout must be a positive number of seconds");
    }
    *dst = sec;
    return Ok();
  });
}

int CmdList(std::span<const std::string_view> args, std::string_view cwd,
            std::string_view config_dir, std::string* out, std::string* err) {
  bool json_mode = false;
  const std::array<ArgSpec, 1> specs = {ArgSpec::Flag("--json", &json_mode)};
  auto parsed = ParseArgs(args, specs,
                          {.allow_equals = false, .allow_positionals = false});
  if (!parsed) {
    EmitErr(parsed.error().message, err);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }
  auto cfg = LoadMcp(cwd, config_dir, err);
  if (!cfg) return 1;

  if (json_mode) {
    pike::json::Writer w;
    w.BeginObject();
    w.BeginArray("servers");
    for (const auto& s : cfg->servers) {
      const bool stdio = s.transport == pike::tools::McpTransport::kStdio;
      w.BeginObject();
      w.Field("name", s.Name());
      w.Field("scope", ScopeName(s.scope));
      w.Field("transport", stdio ? "stdio" : "http");
      w.Field("enabled", s.enabled);
      w.Field("state", s.enabled ? "configured" : "disabled");
      w.Field("exposure", pike::tools::ToolExposureToString(s.exposure));
      if (!s.description.empty()) w.Field("description", s.description);
      if (stdio && !s.stdio.argv.empty()) {
        w.Field("command", s.stdio.argv[0]);
        w.BeginArray("args");
        for (std::size_t i = 1; i < s.stdio.argv.size(); ++i) {
          w.Elem(s.stdio.argv[i]);
        }
        w.EndArray();
      } else if (!stdio) {
        w.Field("url", s.http.url);
      }
      w.Field("source_path", s.source_path);
      if (!s.override_path.empty()) w.Field("override_path", s.override_path);
      w.BeginArray("tools");
      w.EndArray();
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    const std::string encoded = w.Finish();
    if (encoded.empty()) {
      EmitErr("Error: failed to serialize MCP server list as JSON", err);
      return 1;
    }
    EmitOut(encoded, out);
    return 0;
  }

  if (cfg->servers.empty()) {
    EmitOut("No MCP servers configured.", out);
    return 0;
  }
  for (const auto& s : cfg->servers) {
    const bool stdio = s.transport == pike::tools::McpTransport::kStdio;
    EmitOut(pike::StrCat(
                {s.Name(), "  [", ScopeName(s.scope), "]  ",
                 stdio ? "stdio" : "http",
                 "  exposure=", pike::tools::ToolExposureToString(s.exposure),
                 s.enabled ? "" : "  [disabled]", "  ",
                 stdio ? detail::JoinStrings(s.stdio.argv, " ") : s.http.url,
                 s.override_path.empty()
                     ? ""
                     : pike::StrCat({"  (override: ", s.override_path, ")"})}),
            out);
  }
  return 0;
}

struct AddOptions {
  bool project_scope{false}, enabled{true}, has_oauth{false};
  std::string transport_opt{}, url_opt{}, description{}, server_cwd{};
  pike::tools::ToolExposure exposure{pike::tools::ToolExposure::kDeferred};
  std::vector<std::pair<std::string, std::string>> env{}, headers{};
  std::optional<std::string> bearer_env{};
  pike::tools::McpOAuthConfig oauth{};
  std::optional<double> timeout_sec{};
};

std::optional<pike::tools::McpServerDefinition> BuildMcpDef(
    const std::string& name, std::vector<std::string>& rest, AddOptions& a,
    std::string* err) {
  auto fail = [&](std::string_view msg) -> std::nullopt_t {
    EmitErr(msg, err);
    return std::nullopt;
  };
  if (!a.transport_opt.empty() && a.transport_opt != "http" &&
      a.transport_opt != "stdio") {
    return fail("Error: --transport must be 'stdio' or 'http'");
  }
  if (!a.url_opt.empty() && !rest.empty()) {
    return fail(
        "Error: --url cannot be combined with positional URL or command");
  }
  if (!a.url_opt.empty() && a.transport_opt == "stdio") {
    return fail("Error: --url cannot be used with --transport stdio");
  }
  pike::tools::McpServerDefinition def;
  def.enabled = a.enabled;
  def.exposure = a.exposure;
  def.description = std::move(a.description);
  const bool is_http =
      a.transport_opt == "http" || !a.url_opt.empty() ||
      (a.transport_opt.empty() && !rest.empty() &&
       (rest[0].starts_with("http://") || rest[0].starts_with("https://")));
  if (is_http) {
    if (!a.env.empty() || !a.server_cwd.empty()) {
      return fail("Error: --env and --cwd only apply to stdio servers");
    }
    if (a.url_opt.empty() && rest.size() > 1) {
      return fail("Error: HTTP MCP server expects a single URL");
    }
    std::string url =
        !a.url_opt.empty() ? std::move(a.url_opt) : std::move(rest[0]);
    if (!url.starts_with("http://") && !url.starts_with("https://")) {
      return fail(
          "Error: HTTP MCP server URL must start with http:// or https://");
    }
    def.transport = pike::tools::McpTransport::kHttp;
    def.http.name = name;
    def.http.url = std::move(url);
    def.http.headers = std::move(a.headers);
    if (a.bearer_env) {
      def.http.headers.emplace_back("Authorization",
                                    "Bearer ${" + *a.bearer_env + "}");
    }
    if (a.has_oauth) def.http.oauth = std::move(a.oauth);
    if (a.timeout_sec)
      def.http.request_timeout = detail::SecondsToMs(*a.timeout_sec);
  } else {
    if (!a.headers.empty() || a.bearer_env || a.has_oauth) {
      return fail(
          "Error: --header, --bearer-token-env-var, and --oauth-* options only "
          "apply to HTTP servers");
    }
    def.transport = pike::tools::McpTransport::kStdio;
    def.stdio.name = name;
    def.stdio.argv = std::move(rest);
    def.stdio.env = std::move(a.env);
    def.stdio.cwd = std::move(a.server_cwd);
    if (a.timeout_sec)
      def.stdio.request_timeout = detail::SecondsToMs(*a.timeout_sec);
  }
  return def;
}

int CmdAdd(std::span<const std::string_view> args, std::string_view cwd,
           std::string_view config_dir, std::string* out, std::string* err) {
  if (args.empty()) {
    EmitErr("Error: pike mcp add requires a server name", err);
    return 2;
  }

  AddOptions a;
  auto& [project_scope, enabled, has_oauth, transport_opt, url_opt, description,
         server_cwd, exposure, env, headers, bearer_env, oauth, timeout_sec] =
      a;

  auto non_empty = [](std::string_view flag, std::string* dst,
                      bool* mark = nullptr) {
    return ArgSpec::ValueCb(
        flag, [flag, dst, mark](std::string_view v) -> Status {
          if (v.empty()) {
            return Fail(ErrorCode::kInvalidArgument,
                        pike::StrCat({"Error: ", flag, " must not be empty"}));
          }
          *dst = std::string{v};
          if (mark) *mark = true;
          return Ok();
        });
  };
  auto on_exposure = [&](std::string_view v) -> Status {
    auto p = pike::tools::ParseToolExposure(v);
    if (!p) return Fail(p.error().code, pike::FormatError(p.error()));
    exposure = *p;
    return Ok();
  };
  auto on_env = [&](std::string_view v) -> Status {
    const std::size_t eq = v.find('=');
    if (eq == std::string_view::npos || eq == 0) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: --env expects KEY=VALUE");
    }
    env.emplace_back(v.substr(0, eq), v.substr(eq + 1));
    return Ok();
  };
  auto on_header = [&](std::string_view v) -> Status {
    const std::size_t sep = v.find_first_of(":=");
    if (sep == std::string_view::npos || sep == 0) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: --header expects KEY=VALUE or KEY:VALUE");
    }
    std::string_view val = v.substr(sep + 1);
    while (!val.empty() && val.front() == ' ') val.remove_prefix(1);
    headers.emplace_back(v.substr(0, sep), val);
    return Ok();
  };
  auto on_bearer = [&](std::string_view v) -> Status {
    if (!pike::ai::ValidateEnvVarName(v)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: --bearer-token-env-var expects a valid environment "
                  "variable name");
    }
    bearer_env = std::string{v};
    return Ok();
  };
  auto on_port = [&](std::string_view v) -> Status {
    const auto port = detail::ParsePortNumber(v);
    if (!port) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Error: --oauth-callback-port must be an integer in 1..65535");
    }
    oauth.callback_port = port;
    has_oauth = true;
    return Ok();
  };
  auto on_reg = [&](std::string_view v) -> Status {
    if (v != "auto" && v != "cimd" && v != "dcr") {
      return Fail(ErrorCode::kInvalidArgument,
                  "Error: --oauth-client-registration must be 'auto', 'cimd', "
                  "or 'dcr'");
    }
    oauth.client_registration = std::string{v};
    has_oauth = true;
    return Ok();
  };

  const std::array<ArgSpec, 16> specs = {{
      ArgSpec::Flag("--local", &project_scope, "-l", "", "--project"),
      ArgSpec::FlagCb("--disabled",
                      [&](std::string_view) {
                        enabled = false;
                        return Ok();
                      }),
      non_empty("--url", &url_opt),
      ArgSpec::Str("--transport", &transport_opt),
      ArgSpec::ValueCb("--exposure", on_exposure),
      ArgSpec::Str("--description", &description),
      ArgSpec::Str("--cwd", &server_cwd),
      ArgSpec::ValueCb("--env", on_env, ArgKind::kMultiValue),
      ArgSpec::ValueCb("--header", on_header, ArgKind::kMultiValue),
      ArgSpec::ValueCb("--bearer-token-env-var", on_bearer),
      TimeoutSpec(&timeout_sec),
      non_empty("--oauth-client-id", &oauth.client_id, &has_oauth),
      ArgSpec::ValueCb("--oauth-client-secret",
                       [&](std::string_view v) {
                         oauth.client_secret = std::string{v};
                         has_oauth = true;
                         return Ok();
                       }),
      ArgSpec::ValueCb("--oauth-callback-port", on_port),
      non_empty("--oauth-client-name", &oauth.client_name, &has_oauth),
      ArgSpec::ValueCb("--oauth-client-registration", on_reg),
  }};

  auto parsed =
      ParseArgs(args, specs, {.allow_equals = false, .allow_dashdash = true});
  if (!parsed) {
    EmitErr(parsed.error().message, err);
    return 2;
  }
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }

  if (parsed->positionals.empty() ||
      (url_opt.empty() && parsed->positionals.size() < 2)) {
    EmitErr("Error: pike mcp add requires <name> and either a URL or command",
            err);
    return 2;
  }
  const std::string name = std::move(parsed->positionals[0]);
  std::vector<std::string> rest(
      std::make_move_iterator(parsed->positionals.begin() + 1),
      std::make_move_iterator(parsed->positionals.end()));

  auto def = BuildMcpDef(name, rest, a, err);
  if (!def) return 2;

  auto target_path = ResolveScopePath(project_scope, cwd, config_dir, err);
  if (!target_path) return 1;
  if (const Status st = pike::tools::AddMcpServerConfig(*target_path, *def);
      !st) {
    EmitErr(pike::FormatError(st.error()), err);
    return 1;
  }
  EmitOut("Added MCP server '" + name + "' to " + *target_path, out);
  return 0;
}

struct ServerScopeArgs {
  std::string name{};
  bool local_scope{false}, help_requested{false};
  std::optional<double> timeout_sec{};
};

std::optional<ServerScopeArgs> ParseScopeArgs(
    std::span<const std::string_view> args, bool allow_timeout,
    std::string_view sub, std::string* err) {
  ServerScopeArgs out;
  std::vector<ArgSpec> specs{
      ArgSpec::Flag("--local", &out.local_scope, "-l", "", "--project")};
  if (allow_timeout) specs.push_back(TimeoutSpec(&out.timeout_sec));
  auto parsed = ParseArgs(args, specs, {.allow_equals = false});
  if (!parsed) {
    EmitErr(parsed.error().message, err);
    return std::nullopt;
  }
  if (parsed->help_requested) {
    out.help_requested = true;
    return out;
  }
  if (parsed->positionals.empty()) {
    EmitErr(pike::StrCat({"Error: pike mcp ", sub, " requires a server name"}),
            err);
    return std::nullopt;
  }
  if (parsed->positionals.size() > 1) {
    EmitErr("Error: unexpected argument '" + parsed->positionals[1] + "'", err);
    return std::nullopt;
  }
  out.name = std::move(parsed->positionals[0]);
  return out;
}

std::optional<pike::tools::McpServerDefinition> LoadTargetServer(
    std::string_view cwd, std::string_view config_dir, std::string_view name,
    bool local_scope, std::string* err) {
  auto cfg = LoadMcp(cwd, config_dir, err);
  if (!cfg) return std::nullopt;
  for (const auto& s : cfg->servers) {
    if (s.Name() != name) continue;
    if (local_scope && s.scope != pike::tools::McpConfigScope::kProject) {
      EmitErr(pike::StrCat({"Error: MCP server '", name,
                            "' is not defined in local .pike/mcp.json"}),
              err);
      return std::nullopt;
    }
    return s;
  }
  EmitErr(pike::StrCat({"Error: MCP server '", name, "' not found"}), err);
  return std::nullopt;
}

int CmdRemove(std::span<const std::string_view> args, std::string_view cwd,
              std::string_view config_dir, std::string* out, std::string* err) {
  auto parsed = ParseScopeArgs(args, false, "remove", err);
  if (!parsed) return 2;
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }
  auto target_path =
      ResolveScopePath(parsed->local_scope, cwd, config_dir, err);
  if (!target_path) return 1;
  auto removed = pike::tools::RemoveMcpServerConfig(*target_path, parsed->name);
  if (!removed) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  if (!*removed) {
    EmitErr(
        "Error: MCP server '" + parsed->name + "' not found in " + *target_path,
        err);
    return 1;
  }
  EmitOut("Removed MCP server '" + parsed->name + "' from " + *target_path,
          out);
  return 0;
}

int CmdLogin(std::span<const std::string_view> args, std::string_view cwd,
             std::string_view config_dir, std::string* out, std::string* err) {
  auto parsed = ParseScopeArgs(args, true, "login", err);
  if (!parsed) return 2;
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }
  auto found =
      LoadTargetServer(cwd, config_dir, parsed->name, parsed->local_scope, err);
  if (!found) return 1;
  if (found->transport != pike::tools::McpTransport::kHttp ||
      !found->http.oauth) {
    EmitErr(
        "Error: MCP server '" + parsed->name + "' is not an HTTP OAuth server",
        err);
    return 1;
  }

  const auto timeout_ms = parsed->timeout_sec
                              ? detail::SecondsToMs(*parsed->timeout_sec)
                              : std::chrono::milliseconds{300000};
  auto http_cfg = found->http;
  http_cfg.oauth->authorize_timeout = timeout_ms;
  http_cfg.oauth->token_timeout =
      std::min(http_cfg.oauth->token_timeout, timeout_ms);
  http_cfg.initialize_timeout =
      std::min(http_cfg.initialize_timeout, timeout_ms);
  http_cfg.request_timeout = std::min(http_cfg.request_timeout, timeout_ms);

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  if (!http) {
    EmitErr(pike::FormatError(http.error()), err);
    return 1;
  }
  std::optional<Status> result;
  const std::string& name = parsed->name;
  pike::AsyncOp op = pike::tools::McpHost::StartAuthenticateHttpServer(
      loop, *http, http_cfg, [&](Status r) { result = std::move(r); },
      [&](std::string_view url) {
        EmitOut(pike::StrCat({"Open this URL to authorize MCP server '", name,
                              "':\n", url}),
                out);
      });
  if (!result) {
    if (const Status p =
            loop.RunUntil(op.op, pike::EventLoop::Now() + timeout_ms);
        !p) {
      op.Cancel();
      EmitErr(pike::FormatError(p.error()), err);
      return 1;
    }
  }
  if (!result || !*result) {
    op.Cancel();
    EmitErr(result ? pike::FormatError(result->error())
                   : "Error: OAuth login completed without result",
            err);
    return 1;
  }
  EmitOut("Authenticated MCP server '" + name + "'.", out);
  return 0;
}

int CmdLogout(std::span<const std::string_view> args, std::string_view cwd,
              std::string_view config_dir, std::string* out, std::string* err) {
  auto parsed = ParseScopeArgs(args, false, "logout", err);
  if (!parsed) return 2;
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }
  auto found =
      LoadTargetServer(cwd, config_dir, parsed->name, parsed->local_scope, err);
  if (!found) return 1;
  if (found->transport != pike::tools::McpTransport::kHttp) {
    EmitErr("Error: MCP server '" + parsed->name + "' does not use HTTP/OAuth",
            err);
    return 1;
  }
  auto removed = pike::tools::McpHost::RemoveOAuthCredential(
      found->http.url, found->http.credential_store_path);
  if (!removed) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  EmitOut((*removed ? "Removed stored credentials for '"
                    : "No stored credentials for '") +
              parsed->name + "'.",
          out);
  return 0;
}

}  // namespace

int RunMcpCommand(std::span<const std::string_view> args, std::string_view cwd,
                  std::string_view config_dir, std::string* output_capture,
                  std::string* error_capture) {
  if (args.empty() || args[0] == "--help" || args[0] == "-h" ||
      args[0] == "help") {
    EmitOut(kHelpText, output_capture);
    return 0;
  }
  using Handler = int (*)(std::span<const std::string_view>, std::string_view,
                          std::string_view, std::string*, std::string*);
  constexpr std::array<std::pair<std::string_view, Handler>, 6> kSubs = {{
      {"list", CmdList},
      {"add", CmdAdd},
      {"remove", CmdRemove},
      {"rm", CmdRemove},
      {"login", CmdLogin},
      {"logout", CmdLogout},
  }};
  for (const auto& [name, fn] : kSubs) {
    if (args[0] == name) {
      return fn(args.subspan(1), cwd, config_dir, output_capture,
                error_capture);
    }
  }
  EmitErr(pike::StrCat(
              {"Error: unknown mcp subcommand '", args[0], "'\n", kHelpText}),
          error_capture);
  return 2;
}

}  // namespace pike::cli
