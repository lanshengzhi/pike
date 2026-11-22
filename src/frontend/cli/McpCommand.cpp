#include "pike/cli/McpCommand.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits.h>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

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
         "  pike mcp list\n"
         "  pike mcp add <name> [options] <url | -- <command> [args...]>\n"
         "  pike mcp remove <name> [--project]\n"
         "  pike mcp login <name>\n"
         "  pike mcp logout <name>\n\n"
         "Add options:\n"
         "  --project                 Save to ./.pike/mcp.json (default: user "
         "agent-dir)\n"
         "  --transport <stdio|http>  Explicit transport (inferred from "
         "url/command)\n"
         "  --exposure <mode>         codemode (default), deferred, direct, or "
         "hidden\n"
         "  --disabled                Add server in disabled state\n"
         "  --description <text>      One-line server description\n"
         "  --cwd <dir>               Working directory for stdio servers\n"
         "  --env KEY=VALUE           Environment variable for stdio server "
         "(repeatable)\n"
         "  --header KEY:VALUE        HTTP header for http server "
         "(repeatable)\n"
         "  --timeout <seconds>       Request timeout in seconds\n";
}

int CmdList(std::string_view cwd, std::string_view agent_dir, std::string* out,
            std::string* err) {
  const pike::tools::LoadMcpConfigOptions opts{
      .cwd = ResolveCwd(cwd),
      .agent_dir = std::string{agent_dir},
      .project_trusted = true,
  };
  auto cfg = pike::tools::LoadMcpConfig(opts);
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return 1;
  }
  if (cfg->servers.empty()) {
    EmitOut("No MCP servers configured.", out);
    return 0;
  }
  for (const pike::tools::McpServerDefinition& s : cfg->servers) {
    const std::string_view scope =
        s.scope == pike::tools::McpConfigScope::kProject
            ? "project"
            : (s.scope == pike::tools::McpConfigScope::kExplicit ? "explicit"
                                                                 : "user");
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
  std::string transport_opt;
  pike::tools::ToolExposure exposure = pike::tools::ToolExposure::kCodemode;
  bool enabled = true;
  std::string description;
  std::string server_cwd;
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::pair<std::string, std::string>> headers;
  std::optional<double> timeout_sec;
  std::vector<std::string> positionals;
};

std::optional<std::string> TakeFlagValue(std::span<const std::string_view> args,
                                         std::size_t& i, std::string_view flag,
                                         std::string* err) {
  if (i + 1 >= args.size()) {
    EmitErr("Error: missing value for " + std::string{flag}, err);
    return std::nullopt;
  }
  return std::string{args[++i]};
}

bool ParseAddFlag(std::span<const std::string_view> args, std::size_t& i,
                  AddArgs& parsed_args, std::string* err) {
  const std::string_view arg = args[i];
  if (arg == "--project") {
    parsed_args.project_scope = true;
    return true;
  }
  if (arg == "--disabled") {
    parsed_args.enabled = false;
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
      EmitErr("Error: --header expects KEY:VALUE", err);
      return false;
    }
    std::string val = v->substr(sep + 1);
    while (!val.empty() && val.front() == ' ') val.erase(val.begin());
    parsed_args.headers.emplace_back(v->substr(0, sep), std::move(val));
    return true;
  }
  if (arg == "--timeout") {
    auto v = TakeFlagValue(args, i, arg, err);
    if (!v) return false;
    char* end = nullptr;
    const double parsed = std::strtod(v->c_str(), &end);
    if (end == v->c_str() || *end != '\0' || parsed <= 0.0) {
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
  if (a.name.empty() || a.positionals.empty()) {
    EmitErr("Error: pike mcp add requires <name> and either a URL or command",
            err);
    return std::nullopt;
  }
  if (!a.transport_opt.empty() && a.transport_opt != "http" &&
      a.transport_opt != "stdio") {
    EmitErr("Error: --transport must be 'stdio' or 'http'", err);
    return std::nullopt;
  }

  pike::tools::McpServerDefinition def;
  def.enabled = a.enabled;
  def.exposure = a.exposure;
  def.description = a.description;

  const bool is_http =
      a.transport_opt == "http" ||
      (a.transport_opt.empty() && (a.positionals[0].starts_with("http://") ||
                                   a.positionals[0].starts_with("https://")));
  if (is_http) {
    def.transport = pike::tools::McpTransport::kHttp;
    def.http.name = a.name;
    def.http.url = a.positionals[0];
    def.http.headers = std::move(a.headers);
    if (a.timeout_sec.has_value()) {
      def.http.request_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*a.timeout_sec * 1000.0)};
    }
  } else {
    def.transport = pike::tools::McpTransport::kStdio;
    def.stdio.name = a.name;
    def.stdio.argv = std::move(a.positionals);
    def.stdio.env = std::move(a.env);
    def.stdio.cwd = std::move(a.server_cwd);
    if (a.timeout_sec.has_value()) {
      def.stdio.request_timeout = std::chrono::milliseconds{
          static_cast<std::int64_t>(*a.timeout_sec * 1000.0)};
    }
  }
  return def;
}

int CmdAdd(std::span<const std::string_view> args, std::string_view cwd,
           std::string_view agent_dir, std::string* out, std::string* err) {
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

  std::string target_path;
  if (parsed_args.project_scope) {
    target_path = pike::config::ProjectMcpConfigPath(ResolveCwd(cwd));
  } else {
    auto resolved_agent = pike::config::ResolveAgentDir(agent_dir);
    if (!resolved_agent.has_value()) {
      EmitErr(pike::FormatError(resolved_agent.error()), err);
      return 1;
    }
    target_path = pike::config::UserMcpConfigPath(*resolved_agent);
  }

  const pike::Status st = pike::tools::AddMcpServerConfig(target_path, *def);
  if (!st.has_value()) {
    EmitErr(pike::FormatError(st.error()), err);
    return 1;
  }
  EmitOut("Added MCP server '" + parsed_args.name + "' to " + target_path, out);
  return 0;
}

int CmdRemove(std::span<const std::string_view> args, std::string_view cwd,
              std::string_view agent_dir, std::string* out, std::string* err) {
  std::string name;
  bool project_scope = false;
  for (std::string_view arg : args) {
    if (arg == "--project") {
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
  std::string target_path;
  if (project_scope) {
    target_path = pike::config::ProjectMcpConfigPath(ResolveCwd(cwd));
  } else {
    auto resolved_agent = pike::config::ResolveAgentDir(agent_dir);
    if (!resolved_agent.has_value()) {
      EmitErr(pike::FormatError(resolved_agent.error()), err);
      return 1;
    }
    target_path = pike::config::UserMcpConfigPath(*resolved_agent);
  }
  auto removed = pike::tools::RemoveMcpServerConfig(target_path, name);
  if (!removed.has_value()) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  if (!*removed) {
    EmitErr("Error: MCP server '" + name + "' not found in " + target_path,
            err);
    return 1;
  }
  EmitOut("Removed MCP server '" + name + "' from " + target_path, out);
  return 0;
}

int CmdLogin(std::span<const std::string_view> args, std::string_view cwd,
             std::string_view agent_dir, std::string* out, std::string* err) {
  if (args.empty()) {
    EmitErr("Error: pike mcp login requires a server name", err);
    return 2;
  }
  const std::string name{args[0]};
  const pike::tools::LoadMcpConfigOptions opts{
      .cwd = ResolveCwd(cwd),
      .agent_dir = std::string{agent_dir},
      .project_trusted = true,
  };
  auto cfg = pike::tools::LoadMcpConfig(opts);
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return 1;
  }
  const pike::tools::McpServerDefinition* found = nullptr;
  for (const auto& s : cfg->servers) {
    if (s.Name() == name) {
      found = &s;
      break;
    }
  }
  if (found == nullptr) {
    EmitErr("Error: MCP server '" + name + "' not found", err);
    return 1;
  }
  if (found->transport != pike::tools::McpTransport::kHttp ||
      !found->http.oauth.has_value()) {
    EmitErr("Error: MCP server '" + name + "' is not an HTTP OAuth server",
            err);
    return 1;
  }

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  if (!http.has_value()) {
    EmitErr(pike::FormatError(http.error()), err);
    return 1;
  }
  std::optional<pike::Status> result;
  pike::AsyncOp op = pike::tools::McpHost::StartAuthenticateHttpServer(
      loop, *http, found->http,
      [&result](pike::Status r) { result = std::move(r); },
      [name, out](std::string_view url) {
        EmitOut("Open this URL to authorize MCP server '" + name + "':\n" +
                    std::string{url},
                out);
      });
  if (!result.has_value()) {
    const pike::Status pumped =
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::minutes{6});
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
              std::string_view agent_dir, std::string* out, std::string* err) {
  if (args.empty()) {
    EmitErr("Error: pike mcp logout requires a server name", err);
    return 2;
  }
  const std::string name{args[0]};
  const pike::tools::LoadMcpConfigOptions opts{
      .cwd = ResolveCwd(cwd),
      .agent_dir = std::string{agent_dir},
      .project_trusted = true,
  };
  auto cfg = pike::tools::LoadMcpConfig(opts);
  if (!cfg.has_value()) {
    EmitErr(pike::FormatError(cfg.error()), err);
    return 1;
  }
  const pike::tools::McpServerDefinition* found = nullptr;
  for (const auto& s : cfg->servers) {
    if (s.Name() == name) {
      found = &s;
      break;
    }
  }
  if (found == nullptr) {
    EmitErr("Error: MCP server '" + name + "' not found", err);
    return 1;
  }
  if (found->transport != pike::tools::McpTransport::kHttp) {
    EmitErr("Error: MCP server '" + name + "' does not use HTTP/OAuth", err);
    return 1;
  }
  std::string cred_path = found->http.credential_store_path;
  if (cred_path.empty() && !agent_dir.empty()) {
    cred_path = pike::config::McpCredentialsPath(agent_dir);
  }
  auto removed =
      pike::tools::McpHost::RemoveOAuthCredential(found->http.url, cred_path);
  if (!removed.has_value()) {
    EmitErr(pike::FormatError(removed.error()), err);
    return 1;
  }
  EmitOut(*removed ? ("Removed stored credentials for '" + name + "'.")
                   : ("No stored credentials for '" + name + "'."),
          out);
  return 0;
}

}  // namespace

int RunMcpCommand(std::span<const std::string_view> args, std::string_view cwd,
                  std::string_view agent_dir, std::string* output_capture,
                  std::string* error_capture) {
  if (args.empty() || args[0] == "--help" || args[0] == "-h") {
    EmitOut(HelpText(), output_capture);
    return 0;
  }
  const std::string_view sub = args[0];
  const auto rest = args.subspan(1);
  if (sub == "list") {
    return CmdList(cwd, agent_dir, output_capture, error_capture);
  }
  if (sub == "add") {
    return CmdAdd(rest, cwd, agent_dir, output_capture, error_capture);
  }
  if (sub == "remove" || sub == "rm") {
    return CmdRemove(rest, cwd, agent_dir, output_capture, error_capture);
  }
  if (sub == "login") {
    return CmdLogin(rest, cwd, agent_dir, output_capture, error_capture);
  }
  if (sub == "logout") {
    return CmdLogout(rest, cwd, agent_dir, output_capture, error_capture);
  }
  EmitErr(
      "Error: unknown mcp subcommand '" + std::string{sub} + "'\n" + HelpText(),
      error_capture);
  return 2;
}

}  // namespace pike::cli
