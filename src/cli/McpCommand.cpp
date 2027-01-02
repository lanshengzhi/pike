#include "pike/cli/McpCommand.hpp"

#include "CliUtils.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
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

constexpr std::chrono::milliseconds kDefaultListTimeout{10000};

constexpr std::string_view kHelpText =
    "Usage:\n"
    "  pike mcp list [--json] [--offline | --no-connect] [--approve | "
    "--no-approve] [--timeout <seconds>]\n"
    "  pike mcp add <name> [options] (--url <url> | <url> | -- <command> "
    "[args...])\n"
    "  pike mcp remove <name> [-l | --local | --project]\n"
    "  pike mcp login <name> [-l | --local | --project] [--approve | "
    "--no-approve] [--redirect-url <url>] [--timeout <seconds>]\n"
    "  pike mcp logout <name> [-l | --local | --project] [--approve | "
    "--no-approve]\n\n"
    "On HTTP 401 Pike refreshes a saved sign-in or reports auth_required. "
    "For OAuth, add an oauth block to mcp.json and run pike mcp login "
    "<name>.\n\n"
    "Options:\n"
    "  -l, --local, --project              Use ./.pike/mcp.json "
    "(default: user config-dir)\n"
    "  -a, --approve                       Trust project .pike/mcp.json for "
    "this command\n"
    "  -na, --no-approve                   Ignore project .pike/mcp.json for "
    "this command\n"
    "  --json                              Emit JSON output (list)\n"
    "  --offline, --no-connect             Inspect static config without "
    "connecting (list)\n"
    "  --url <url>                         Streamable HTTP server URL (add)\n"
    "  --transport <stdio|http>            Explicit transport (add)\n"
    "  --exposure <mode>                   codemode (default), direct, "
    "deferred, hidden\n"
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
    "  --oauth-callback-url <url>          OAuth loopback callback URL "
    "(http://localhost|127.0.0.1|[::1]...)\n"
    "  --redirect-url <url>                Override OAuth callback redirect "
    "URL (login)\n"
    "  --timeout <seconds>                 Timeout in seconds "
    "(list/add/login)\n";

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

struct LoadedMcp {
  pike::tools::McpConfig config{};
  bool project_trusted{false};
  std::string untrusted_note{};
};

std::optional<LoadedMcp> LoadMcp(std::string_view cwd,
                                 std::string_view config_dir,
                                 std::optional<bool> trust_override,
                                 std::string* err) {
  const std::string resolved_cwd = ResolveCwd(cwd);
  std::string effective_config_dir;
  if (auto cfg_dir = pike::config::ResolveConfigDir(config_dir);
      cfg_dir.has_value()) {
    effective_config_dir = std::move(*cfg_dir);
  }
  const pike::config::ResolvedProjectTrust trust =
      pike::config::ResolveProjectTrust({
          .cwd = resolved_cwd,
          .config_dir = effective_config_dir,
          .trust_override = trust_override,
          .default_project_trust = pike::config::DefaultProjectTrust::kAsk,
          .has_ui = false,
      });
  auto cfg = pike::tools::LoadMcpConfig({
      .cwd = resolved_cwd,
      .config_dir = std::string{config_dir},
      .project_trusted = trust.trusted,
  });
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return std::nullopt;
  }
  LoadedMcp out{
      .config = std::move(*cfg),
      .project_trusted = trust.trusted,
  };
  const char* env_override = std::getenv("PIKE_MCP_CONFIG");
  const bool explicit_env = env_override != nullptr && env_override[0] != '\0';
  if (!trust.trusted && !explicit_env) {
    const std::string proj_path =
        pike::config::ProjectMcpConfigPath(resolved_cwd);
    if (::access(proj_path.c_str(), F_OK) == 0) {
      out.untrusted_note =
          proj_path +
          " is ignored because the project is not trusted. Start pike in "
          "the project to trust it or pass --approve.";
    }
  }
  return out;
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

ArgSpec ApproveSpec(std::optional<bool>* dst) {
  return ArgSpec::FlagCb(
      "--approve",
      [dst](std::string_view) {
        *dst = true;
        return Ok();
      },
      "-a");
}

ArgSpec NoApproveSpec(std::optional<bool>* dst) {
  return ArgSpec::FlagCb(
      "--no-approve",
      [dst](std::string_view) {
        *dst = false;
        return Ok();
      },
      "-na");
}

struct ServerListReport {
  const pike::tools::McpServerDefinition* def{nullptr};
  std::string state{};
  std::vector<std::string> tools{};
  bool has_resources{false};
  std::string error{};
};

std::vector<ServerListReport> ProbeServersLive(
    const pike::tools::McpConfig& config, const std::string& resolved_cwd,
    std::chrono::milliseconds timeout_ms) {
  std::vector<ServerListReport> reports;
  reports.reserve(config.servers.size());

  const bool has_enabled = std::ranges::any_of(
      config.servers, [](const auto& s) { return s.enabled; });
  if (!has_enabled) {
    for (const auto& s : config.servers) {
      reports.push_back({.def = &s, .state = "disabled"});
    }
    return reports;
  }

  pike::tools::McpConfig live_cfg = config;
  for (auto& s : live_cfg.servers) {
    if (!s.enabled) continue;
    if (s.transport == pike::tools::McpTransport::kStdio) {
      s.stdio.initialize_timeout =
          std::min(s.stdio.initialize_timeout, timeout_ms);
      s.stdio.request_timeout = std::min(s.stdio.request_timeout, timeout_ms);
    } else {
      s.http.initialize_timeout =
          std::min(s.http.initialize_timeout, timeout_ms);
      s.http.request_timeout = std::min(s.http.request_timeout, timeout_ms);
    }
  }

  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = resolved_cwd,
                                      .selection = {.no_builtin_tools = true}}};
  pike::tools::McpHost host =
      pike::tools::McpHost::Create(loop, pipeline, {.fail_fast = false});
  bool done = false;
  pike::AsyncOp op =
      host.StartInitialServers(live_cfg, [&](Status) { done = true; });
  if (!done) {
    const Status wait_status =
        loop.RunUntil(op.op, pike::EventLoop::Now() + timeout_ms);
    if (!wait_status.has_value()) {
      op.Cancel();
    }
  }
  const auto snapshots = host.ServerSnapshots();
  host.Stop();

  for (std::size_t i = 0; i < config.servers.size(); ++i) {
    const auto& s = config.servers[i];
    ServerListReport rep{.def = &s};
    if (i < snapshots.size()) {
      const auto& snap = snapshots[i];
      if (snap.state == pike::tools::McpServerState::kConnecting) {
        rep.state = "error";
        rep.error = "timed out connecting after " +
                    std::to_string(timeout_ms.count()) + "ms";
      } else {
        rep.state =
            std::string{pike::tools::McpServerStateToString(snap.state)};
        rep.tools = snap.tool_names;
        rep.has_resources = snap.has_resources;
        rep.error = snap.error_message;
      }
    } else {
      rep.state = s.enabled ? "error" : "disabled";
    }
    reports.push_back(std::move(rep));
  }
  return reports;
}

int EmitListJson(const std::vector<ServerListReport>& reports,
                 std::string_view untrusted_note, bool any_failed,
                 std::string* out, std::string* err) {
  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("servers");
  for (const auto& rep : reports) {
    const auto& s = *rep.def;
    const bool stdio = s.transport == pike::tools::McpTransport::kStdio;
    w.BeginObject();
    w.Field("name", s.Name());
    w.Field("scope", ScopeName(s.scope));
    w.Field("transport", stdio ? "stdio" : "http");
    w.Field("enabled", s.enabled);
    w.Field("state", rep.state);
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
    if (rep.has_resources) w.Field("has_resources", true);
    w.BeginArray("tools");
    for (const std::string& t : rep.tools) w.Elem(t);
    w.EndArray();
    if (!rep.error.empty()) w.Field("error", rep.error);
    w.EndObject();
  }
  w.EndArray();
  if (!untrusted_note.empty()) w.Field("note", untrusted_note);
  w.EndObject();
  const std::string encoded = w.Finish();
  if (encoded.empty()) {
    EmitErr("Error: failed to serialize MCP server list as JSON", err);
    return 1;
  }
  EmitOut(encoded, out);
  return any_failed ? 1 : 0;
}

int EmitListText(const std::vector<ServerListReport>& reports,
                 std::string_view untrusted_note, bool offline_mode,
                 bool any_failed, std::string* out) {
  if (reports.empty()) {
    EmitOut("No MCP servers configured.", out);
    if (!untrusted_note.empty()) EmitOut(untrusted_note, out);
    return 0;
  }
  for (const auto& rep : reports) {
    const auto& s = *rep.def;
    const bool stdio = s.transport == pike::tools::McpTransport::kStdio;
    EmitOut(pike::StrCat(
                {s.Name(), "  [", ScopeName(s.scope), "]  ",
                 stdio ? "stdio" : "http",
                 offline_mode ? "" : pike::StrCat({"  state=", rep.state}),
                 "  exposure=", pike::tools::ToolExposureToString(s.exposure),
                 s.enabled ? "" : "  [disabled]", "  ",
                 stdio ? detail::JoinStrings(s.stdio.argv, " ") : s.http.url,
                 s.override_path.empty()
                     ? ""
                     : pike::StrCat({"  (override: ", s.override_path, ")"})}),
            out);
    if (!rep.tools.empty()) {
      EmitOut("  tools: " + detail::JoinStrings(rep.tools, ", "), out);
    }
    if (rep.has_resources) {
      EmitOut("  resources: available", out);
    }
    if (rep.state == "auth_required") {
      if (s.http.oauth) {
        EmitOut("  sign in with: pike mcp login " + s.Name(), out);
      } else {
        EmitOut(
            "  sign in: add an oauth block to mcp.json, then run "
            "pike mcp login " +
                s.Name(),
            out);
      }
    }
    if (!rep.error.empty()) {
      EmitOut("  error: " + rep.error, out);
    }
  }
  if (!untrusted_note.empty()) EmitOut(untrusted_note, out);
  return any_failed ? 1 : 0;
}

int CmdList(std::span<const std::string_view> args, std::string_view cwd,
            std::string_view config_dir, std::string* out, std::string* err) {
  bool json_mode = false;
  bool offline_mode = false;
  std::optional<bool> trust_override{};
  std::optional<double> timeout_sec{};
  const std::array<ArgSpec, 5> specs = {
      ArgSpec::Flag("--json", &json_mode),
      ArgSpec::Flag("--offline", &offline_mode, {}, {}, "--no-connect"),
      ApproveSpec(&trust_override),
      NoApproveSpec(&trust_override),
      TimeoutSpec(&timeout_sec),
  };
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
  auto loaded = LoadMcp(cwd, config_dir, trust_override, err);
  if (!loaded) return 1;

  const auto timeout_ms =
      timeout_sec ? detail::SecondsToMs(*timeout_sec) : kDefaultListTimeout;
  std::vector<ServerListReport> reports;
  if (offline_mode) {
    reports.reserve(loaded->config.servers.size());
    for (const auto& s : loaded->config.servers) {
      reports.push_back({
          .def = &s,
          .state = s.enabled ? "configured" : "disabled",
      });
    }
  } else {
    reports = ProbeServersLive(loaded->config, ResolveCwd(cwd), timeout_ms);
  }

  const bool any_failed =
      !offline_mode &&
      std::ranges::any_of(reports, [](const ServerListReport& r) {
        return r.def != nullptr && r.def->enabled && r.state != "ready";
      });

  if (json_mode) {
    return EmitListJson(reports, loaded->untrusted_note, any_failed, out, err);
  }
  return EmitListText(reports, loaded->untrusted_note, offline_mode, any_failed,
                      out);
}

struct AddOptions {
  bool project_scope{false}, enabled{true}, has_oauth{false};
  std::string transport_opt{}, url_opt{}, description{}, server_cwd{};
  pike::tools::ToolExposure exposure{pike::tools::kDefaultMcpExposure};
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

  const std::array<ArgSpec, 15> specs = {{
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
      non_empty("--oauth-callback-url", &oauth.callback_url, &has_oauth),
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
  if (project_scope) {
    const std::string resolved_cwd = ResolveCwd(cwd);
    if (auto cfg_dir = pike::config::ResolveConfigDir(config_dir);
        cfg_dir.has_value()) {
      const auto trust = pike::config::ResolveProjectTrust({
          .cwd = resolved_cwd,
          .config_dir = *cfg_dir,
          .default_project_trust = pike::config::DefaultProjectTrust::kAsk,
          .has_ui = false,
      });
      if (!trust.trusted) {
        EmitOut("Note: the project is not trusted, so " + *target_path +
                    " is ignored until you trust the project or pass "
                    "--approve.",
                out);
      }
    }
  }
  return 0;
}

struct ServerScopeArgs {
  std::string name{};
  bool local_scope{false}, help_requested{false};
  std::optional<bool> trust_override{};
  std::optional<double> timeout_sec{};
  std::optional<std::string> redirect_url{};
};

std::optional<ServerScopeArgs> ParseScopeArgs(
    std::span<const std::string_view> args, bool allow_timeout,
    bool allow_trust, bool allow_redirect_url, std::string_view sub,
    std::string* err) {
  ServerScopeArgs out;
  std::vector<ArgSpec> specs{
      ArgSpec::Flag("--local", &out.local_scope, "-l", "", "--project")};
  if (allow_trust) {
    specs.push_back(ApproveSpec(&out.trust_override));
    specs.push_back(NoApproveSpec(&out.trust_override));
  }
  if (allow_timeout) specs.push_back(TimeoutSpec(&out.timeout_sec));
  if (allow_redirect_url) {
    specs.push_back(ArgSpec::ValueCb(
        "--redirect-url", [&out](std::string_view v) -> Status {
          if (v.empty()) {
            return Fail(ErrorCode::kInvalidArgument,
                        "Error: --redirect-url must not be empty");
          }
          out.redirect_url = std::string{v};
          return Ok();
        }));
  }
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
    bool local_scope, std::optional<bool> trust_override, std::string* err) {
  auto loaded = LoadMcp(cwd, config_dir, trust_override, err);
  if (!loaded) return std::nullopt;
  for (const auto& s : loaded->config.servers) {
    if (s.Name() != name) continue;
    if (local_scope && s.scope != pike::tools::McpConfigScope::kProject) {
      EmitErr(pike::StrCat({"Error: MCP server '", name,
                            "' is not defined in local .pike/mcp.json"}),
              err);
      return std::nullopt;
    }
    return s;
  }
  EmitErr(
      pike::StrCat({"Error: MCP server '", name, "' not found",
                    loaded->untrusted_note.empty()
                        ? ""
                        : pike::StrCat({" (", loaded->untrusted_note, ")"})}),
      err);
  return std::nullopt;
}

pike::AsyncOp StartStdinRedirectProvider(
    pike::EventLoop& loop, std::string_view /*expected_redirect_uri*/,
    std::move_only_function<void(Result<std::string>)> on_url) {
  struct stat st{};
  if (::fstat(STDIN_FILENO, &st) != 0) {
    return {};
  }
  if (S_ISREG(st.st_mode)) {
    std::string line;
    char ch = '\0';
    while (true) {
      const ssize_t n = ::read(STDIN_FILENO, &ch, 1);
      if (n == 1) {
        if (ch == '\n') break;
        line.push_back(ch);
        if (line.size() >= 16384U) break;
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else {
        break;
      }
    }
    if (on_url) on_url(std::move(line));
    return {};
  }
  if (!::isatty(STDIN_FILENO) && !S_ISFIFO(st.st_mode) &&
      !S_ISSOCK(st.st_mode)) {
    return {};
  }
  struct StdinReader {
    pike::EventLoop& loop;
    std::string buffer{};
    bool active{true};
    std::move_only_function<void(Result<std::string>)> on_url{};

    void Finish(Result<std::string> res) {
      if (!active) return;
      active = false;
      (void)loop.RemoveFd(STDIN_FILENO);
      if (auto cb = std::move(on_url)) cb(std::move(res));
    }

    void OnReadable() {
      if (!active) return;
      char ch = '\0';
      const ssize_t n = ::read(STDIN_FILENO, &ch, 1);
      if (n == 1) {
        if (ch == '\n') {
          Finish(std::move(buffer));
          return;
        }
        if (ch != '\r') buffer.push_back(ch);
        if (buffer.size() >= 16384U) {
          Finish(std::move(buffer));
        }
        return;
      }
      if (n == 0) {
        Finish(std::move(buffer));
        return;
      }
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        return;
      }
      Finish(Fail(ErrorCode::kIoError, "failed to read redirect URL"));
    }
  };
  auto reader = std::make_shared<StdinReader>(
      StdinReader{loop, {}, true, std::move(on_url)});
  if (!loop.RegisterFd(STDIN_FILENO, EPOLLIN,
                       [reader](std::uint32_t) { reader->OnReadable(); })
           .has_value()) {
    reader->active = false;
    return {};
  }
  return pike::AsyncOp{
      .cancel =
          [reader]() {
            if (!reader->active) return;
            reader->active = false;
            (void)reader->loop.RemoveFd(STDIN_FILENO);
            reader->on_url = {};
          },
  };
}

int CmdRemove(std::span<const std::string_view> args, std::string_view cwd,
              std::string_view config_dir, std::string* out, std::string* err) {
  auto parsed = ParseScopeArgs(args, false, false, false, "remove", err);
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
  auto parsed = ParseScopeArgs(args, true, true, true, "login", err);
  if (!parsed) return 2;
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }
  auto found =
      LoadTargetServer(cwd, config_dir, parsed->name, parsed->local_scope,
                       parsed->trust_override, err);
  if (!found) return 1;
  if (found->transport != pike::tools::McpTransport::kHttp) {
    EmitErr("Error: MCP server '" + parsed->name + "' is not an HTTP server",
            err);
    return 1;
  }
  const bool has_static_auth =
      std::ranges::any_of(found->http.headers, [](const auto& kv) {
        return pike::EqualsIgnoreCaseAscii(kv.first, "Authorization") &&
               !kv.second.empty();
      });
  if (has_static_auth && !found->http.oauth.has_value()) {
    EmitErr("Error: MCP server '" + parsed->name +
                "' uses a static Authorization header instead of OAuth",
            err);
    return 1;
  }

  if (!found->http.oauth) {
    EmitErr("Error: MCP login requires an oauth block in mcp.json", err);
    return 1;
  }
  const auto timeout_ms = parsed->timeout_sec
                              ? detail::SecondsToMs(*parsed->timeout_sec)
                              : std::chrono::milliseconds{300000};
  auto http_cfg = found->http;
  if (parsed->redirect_url.has_value()) {
    http_cfg.oauth->callback_url = *parsed->redirect_url;
    http_cfg.oauth->callback_port.reset();
  }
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
  pike::tools::McpOAuthRedirectUrlProvider redirect_provider{};
  if (out == nullptr) {
    redirect_provider =
        [&loop](std::string_view expected_uri,
                std::move_only_function<void(Result<std::string>)> on_url) {
          return StartStdinRedirectProvider(loop, expected_uri,
                                            std::move(on_url));
        };
  }
  pike::AsyncOp op = pike::tools::McpHost::StartAuthenticateHttpServer(
      loop, *http, http_cfg, [&](Status r) { result = std::move(r); },
      [&](std::string_view url) {
        EmitOut(pike::StrCat({"Open this URL to authorize MCP server '", name,
                              "':\n", url}),
                out);
        if (out == nullptr) {
          EmitOut(
              "If the browser cannot reach this machine, paste the "
              "redirected callback URL and press Enter:",
              out);
          (void)std::fflush(stdout);
        }
      },
      std::move(redirect_provider));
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
  auto parsed = ParseScopeArgs(args, false, true, false, "logout", err);
  if (!parsed) return 2;
  if (parsed->help_requested) {
    EmitOut(kHelpText, out);
    return 0;
  }
  auto found =
      LoadTargetServer(cwd, config_dir, parsed->name, parsed->local_scope,
                       parsed->trust_override, err);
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
