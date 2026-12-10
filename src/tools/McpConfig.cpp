#include "pike/tools/McpConfig.hpp"

#include "McpInternal.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::chrono::milliseconds kDefaultInitTimeout{10000};
constexpr std::chrono::milliseconds kDefaultRequestTimeout{60000};
constexpr std::chrono::milliseconds kMaxDerivedInitTimeout{30000};
constexpr std::chrono::milliseconds kDefaultAuthorizeTimeout{300000};
constexpr std::chrono::milliseconds kDefaultTokenTimeout{30000};
constexpr std::size_t kDefaultMaxStderrBytes = 64u << 10;
constexpr std::size_t kDefaultMaxResponseBytes = 4u << 20;

pike::Error ServerConfigErr(std::string_view srv, std::string_view detail) {
  return MakeError(
      ErrorCode::kInvalidArgument,
      "MCP config server '" + std::string{srv} + "' " + std::string{detail});
}

std::string ExpandMcpEnvVars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '$' && i + 1 < text.size() && text[i + 1] == '{') {
      if (const std::size_t close = text.find('}', i + 2);
          close != std::string_view::npos) {
        const std::string_view expr = text.substr(i + 2, close - (i + 2));
        const std::size_t sep = expr.find(":-");
        const std::string_view var =
            sep == std::string_view::npos ? expr : expr.substr(0, sep);
        bool valid = !var.empty();
        for (std::size_t k = 0; k < var.size() && valid; ++k) {
          const char c = var[k];
          valid = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  c == '_' || (k > 0 && c >= '0' && c <= '9');
        }
        if (valid) {
          const std::string key{var};
          if (const char* val = std::getenv(key.c_str());
              val != nullptr && val[0] != '\0') {
            out += val;
          } else if (sep != std::string_view::npos) {
            out += expr.substr(sep + 2);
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

std::optional<std::uint16_t> ParsePortNumber(std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  std::uint32_t parsed = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  return (ec == std::errc{} && ptr == text.data() + text.size() &&
          parsed >= 1 && parsed <= 65535)
             ? std::optional{static_cast<std::uint16_t>(parsed)}
             : std::nullopt;
}

struct ParsedUrlAuthority {
  std::string_view scheme{};
  std::string_view host{};
  std::optional<std::uint16_t> port{};
  std::string_view path_and_rest{};
};

std::optional<ParsedUrlAuthority> ParseHttpUrl(std::string_view url) noexcept {
  std::string_view scheme, rest;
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
  const std::string_view auth =
      auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
  const std::string_view tail_path = auth_end == std::string_view::npos
                                         ? std::string_view{}
                                         : rest.substr(auth_end);
  if (auth.empty() || auth.find('@') != std::string_view::npos ||
      std::ranges::any_of(
          auth, [](char c) { return static_cast<unsigned char>(c) <= 0x20; })) {
    return std::nullopt;
  }
  std::string_view host = auth;
  std::optional<std::uint16_t> port;
  if (auth.starts_with('[')) {
    const std::size_t close = auth.find(']');
    if (close == std::string_view::npos) return std::nullopt;
    host = auth.substr(0, close + 1);
    const std::string_view pp = auth.substr(close + 1);
    if (!pp.empty()) {
      if (!pp.starts_with(':')) return std::nullopt;
      port = ParsePortNumber(pp.substr(1));
      if (!port.has_value()) return std::nullopt;
    }
  } else if (const std::size_t colon = auth.rfind(':');
             colon != std::string_view::npos) {
    host = auth.substr(0, colon);
    port = ParsePortNumber(auth.substr(colon + 1));
    if (host.empty() || !port.has_value()) return std::nullopt;
  }
  return host.empty()
             ? std::nullopt
             : std::optional{ParsedUrlAuthority{scheme, host, port, tail_path}};
}

bool IsLoopbackHost(std::string_view host) noexcept {
  return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
}

Result<std::string> ReadConfigFile(const std::string& path,
                                   bool explicit_path) {
  if (path.empty()) return std::string{};
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    if (content.error().code == ErrorCode::kNotFound) {
      return explicit_path ? Fail(ErrorCode::kNotFound,
                                  "MCP config file does not exist: " + path)
                           : Result<std::string>{std::string{}};
    }
    return Fail(ErrorCode::kIoError, "failed to read MCP config: " + path);
  }
  return content;
}

// Typed View field extractors returning kInvalidArgument on type mismatch.
Result<std::optional<std::string_view>> ReadOptStr(pike::json::View obj,
                                                   std::string_view key,
                                                   const std::string& ctx) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return std::optional<std::string_view>{};
  if (const auto s = v.AsString()) return s;
  return Fail(ErrorCode::kInvalidArgument,
              ctx + ": field \"" + std::string{key} + "\" must be a string");
}

Result<std::optional<double>> ReadOptNum(pike::json::View obj,
                                         std::string_view key,
                                         const std::string& ctx) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return std::optional<double>{};
  if (const auto d = v.AsDouble(); d.has_value() && std::isfinite(*d)) return d;
  return Fail(ErrorCode::kInvalidArgument,
              ctx + ": field \"" + std::string{key} + "\" must be a number");
}

Result<std::optional<bool>> ReadOptBool(pike::json::View obj,
                                        std::string_view key,
                                        const std::string& ctx) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return std::optional<bool>{};
  if (const auto b = v.AsBool()) return b;
  return Fail(ErrorCode::kInvalidArgument,
              ctx + ": field \"" + std::string{key} + "\" must be a boolean");
}

Result<std::optional<std::vector<std::pair<std::string, std::string>>>>
ReadOptStrMap(pike::json::View obj, std::string_view key,
              const std::string& ctx) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return std::nullopt;
  if (!v.IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                ctx + ": field \"" + std::string{key} + "\" must be an object");
  }
  std::vector<std::pair<std::string, std::string>> out;
  for (auto it = v.ObjectIter(); it.Next();) {
    const auto s = it.Value().AsString();
    if (!s.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  ctx + ": field \"" + std::string{key} + "." +
                      std::string{it.Key()} + "\" must be a string");
    }
    out.emplace_back(std::string{it.Key()}, std::string{*s});
  }
  return out;
}

Result<std::chrono::milliseconds> ParsePositiveMs(double raw,
                                                  std::string_view srv,
                                                  std::string_view field,
                                                  double mult = 1.0) {
  const auto ms = static_cast<std::int64_t>(std::llround(raw * mult));
  if (!std::isfinite(raw) || raw <= 0.0 || ms <= 0) {
    return std::unexpected(ServerConfigErr(
        srv, "field \"" + std::string{field} + "\" must be positive"));
  }
  return std::chrono::milliseconds{ms};
}

Result<std::size_t> ParsePositiveSize(double raw, std::string_view srv,
                                      std::string_view field) {
  if (!std::isfinite(raw) || raw <= 0.0 || std::trunc(raw) != raw) {
    return std::unexpected(ServerConfigErr(
        srv,
        "field \"" + std::string{field} + "\" must be a positive integer"));
  }
  return static_cast<std::size_t>(raw);
}

Result<McpOAuthConfig> DecodeOAuthView(pike::json::View obj,
                                       std::string_view srv,
                                       const std::string& ctx) {
  if (!obj.IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                ctx + ": field \"oauth\" must be an object");
  }
  McpOAuthConfig oauth{};
  auto read_str = [&](std::string_view k, std::string& dst,
                      bool* present = nullptr) -> Status {
    PIKE_ASSIGN_OR_RETURN(const auto s, ReadOptStr(obj, k, ctx));
    if (present != nullptr) *present = s.has_value();
    if (s.has_value()) dst = ExpandMcpEnvVars(*s);
    return Ok();
  };
  bool has_cid = false, has_cname = false, has_reg = false, has_cb_url = false,
       has_meta_url = false;
  PIKE_TRY(read_str("client_id", oauth.client_id, &has_cid));
  PIKE_TRY(read_str("client_secret", oauth.client_secret));
  PIKE_TRY(read_str("authorization_endpoint", oauth.authorization_endpoint));
  PIKE_TRY(read_str("token_endpoint", oauth.token_endpoint));
  PIKE_TRY(read_str("scope", oauth.scope));
  PIKE_TRY(read_str("resource", oauth.resource));
  PIKE_TRY(read_str("callback_url", oauth.callback_url, &has_cb_url));
  PIKE_TRY(read_str("client_name", oauth.client_name, &has_cname));
  PIKE_TRY(
      read_str("client_registration", oauth.client_registration, &has_reg));
  PIKE_TRY(read_str("auth_server_metadata_url", oauth.auth_server_metadata_url,
                    &has_meta_url));

  if (has_reg && oauth.client_registration != "auto" &&
      oauth.client_registration != "dcr") {
    if (oauth.client_registration != "cimd") {
      return std::unexpected(ServerConfigErr(
          srv,
          "oauth \"client_registration\" must be \"auto\", \"dcr\", or "
          "\"cimd\""));
    }
    if (has_cid || has_cname) {
      return std::unexpected(ServerConfigErr(
          srv,
          "oauth.client_registration \"cimd\" cannot be combined with "
          "oauth.client_id or oauth.client_name"));
    }
    return std::unexpected(ServerConfigErr(
        srv,
        "oauth.client_registration \"cimd\" is not supported: there are "
        "no Client ID Metadata Documents"));
  }
  for (const auto& [val, key] :
       std::array<std::pair<std::string_view, std::string_view>, 3>{
           {{oauth.client_id, "client_id"},
            {oauth.authorization_endpoint, "authorization_endpoint"},
            {oauth.token_endpoint, "token_endpoint"}}}) {
    if (val.empty()) {
      return std::unexpected(ServerConfigErr(
          srv, "oauth is missing \"" + std::string{key} + "\""));
    }
  }
  PIKE_ASSIGN_OR_RETURN(const auto port, ReadOptNum(obj, "callback_port", ctx));
  if (port.has_value()) {
    if (*port < 1.0 || *port > 65535.0 || std::trunc(*port) != *port) {
      return std::unexpected(
          ServerConfigErr(srv, "oauth \"callback_port\" must be in 1..65535"));
    }
    oauth.callback_port = static_cast<std::uint16_t>(*port);
  }
  if (has_cb_url) {
    const auto parsed = ParseHttpUrl(oauth.callback_url);
    if (!parsed.has_value() || parsed->scheme != "http" ||
        !IsLoopbackHost(parsed->host) ||
        parsed->path_and_rest.find_first_of("?#") != std::string_view::npos) {
      return std::unexpected(ServerConfigErr(
          srv,
          "oauth \"callback_url\" must be an http URI on localhost, "
          "127.0.0.1, or [::1] without query or fragment"));
    }
    if (parsed->port.has_value() && oauth.callback_port.has_value() &&
        *parsed->port != *oauth.callback_port) {
      return std::unexpected(ServerConfigErr(
          srv,
          "oauth \"callback_url\" and \"callback_port\" name different "
          "ports"));
    }
  }
  if (has_cname && !pike::HasNonWhitespace(oauth.client_name)) {
    return std::unexpected(ServerConfigErr(
        srv, "oauth \"client_name\" must be a non-empty string"));
  }
  if (has_meta_url) {
    const auto parsed = ParseHttpUrl(oauth.auth_server_metadata_url);
    if (!parsed.has_value() ||
        !(parsed->scheme == "https" ||
          (parsed->scheme == "http" && IsLoopbackHost(parsed->host)))) {
      return std::unexpected(ServerConfigErr(
          srv,
          "oauth \"auth_server_metadata_url\" must be an https URL, or "
          "http on localhost, 127.0.0.1, or [::1]"));
    }
  }
  PIKE_ASSIGN_OR_RETURN(const auto at,
                        ReadOptNum(obj, "authorize_timeout_ms", ctx));
  if (at.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        oauth.authorize_timeout,
        ParsePositiveMs(*at, srv, "oauth.authorize_timeout_ms"));
  }
  PIKE_ASSIGN_OR_RETURN(const auto tt,
                        ReadOptNum(obj, "token_timeout_ms", ctx));
  if (tt.has_value()) {
    PIKE_ASSIGN_OR_RETURN(oauth.token_timeout,
                          ParsePositiveMs(*tt, srv, "oauth.token_timeout_ms"));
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

bool HasNonNullField(pike::json::View obj, std::string_view key) noexcept {
  const pike::json::View v = obj.Find(key);
  return static_cast<bool>(v) && !v.IsNull();
}

Status ApplySharedTimeouts(pike::json::View obj, std::string_view name,
                           const std::string& ctx,
                           std::chrono::milliseconds& init_timeout,
                           std::chrono::milliseconds& req_timeout) {
  PIKE_ASSIGN_OR_RETURN(const auto t_sec, ReadOptNum(obj, "timeout", ctx));
  if (t_sec.has_value()) {
    PIKE_ASSIGN_OR_RETURN(const auto ms,
                          ParsePositiveMs(*t_sec, name, "timeout", 1000.0));
    req_timeout = ms;
    init_timeout = std::min(ms, kMaxDerivedInitTimeout);
  }
  PIKE_ASSIGN_OR_RETURN(const auto init_v,
                        ReadOptNum(obj, "initialize_timeout_ms", ctx));
  if (init_v.has_value()) {
    PIKE_ASSIGN_OR_RETURN(
        init_timeout, ParsePositiveMs(*init_v, name, "initialize_timeout_ms"));
  }
  PIKE_ASSIGN_OR_RETURN(const auto req_v,
                        ReadOptNum(obj, "request_timeout_ms", ctx));
  if (req_v.has_value()) {
    PIKE_ASSIGN_OR_RETURN(req_timeout,
                          ParsePositiveMs(*req_v, name, "request_timeout_ms"));
  }
  return Ok();
}

Status DecodeStdioFields(const std::string& name, pike::json::View obj,
                         const std::string& ctx,
                         const std::optional<std::string_view>& cmd_opt,
                         McpServerDefinition& def) {
  for (const std::string_view k :
       {"url", "oauth", "headers", "max_response_bytes"}) {
    if (HasNonNullField(obj, k)) {
      return std::unexpected(ServerConfigErr(
          name,
          "sets \"" + std::string{k} + "\" which is only supported on http"));
    }
  }
  if (!cmd_opt.has_value() || cmd_opt->empty()) {
    return std::unexpected(ServerConfigErr(name, "is missing \"command\""));
  }
  def.stdio.name = name;
  def.stdio.argv.push_back(ExpandMcpEnvVars(*cmd_opt));
  if (const pike::json::View args_v = obj.Find("args");
      args_v && !args_v.IsNull()) {
    if (!args_v.IsArray()) {
      return Fail(ErrorCode::kInvalidArgument,
                  ctx + ": field \"args\" must be an array");
    }
    for (auto it = args_v.ArrayIter(); it.Next();) {
      const auto s = it.Value().AsString();
      if (!s.has_value()) {
        return Fail(ErrorCode::kInvalidArgument,
                    ctx + ": field \"args\" elements must be strings");
      }
      def.stdio.argv.push_back(ExpandMcpEnvVars(*s));
    }
  }
  PIKE_ASSIGN_OR_RETURN(const auto env, ReadOptStrMap(obj, "env", ctx));
  if (env.has_value()) {
    for (const auto& [k, v] : *env) {
      def.stdio.env.emplace_back(k, ExpandMcpEnvVars(v));
    }
  }
  PIKE_ASSIGN_OR_RETURN(const auto cwd, ReadOptStr(obj, "cwd", ctx));
  if (cwd.has_value()) def.stdio.cwd = ExpandMcpEnvVars(*cwd);
  PIKE_TRY(ApplySharedTimeouts(obj, name, ctx, def.stdio.initialize_timeout,
                               def.stdio.request_timeout));
  PIKE_ASSIGN_OR_RETURN(const auto mf, ReadOptNum(obj, "max_frame_bytes", ctx));
  if (mf.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.max_frame_bytes,
                          ParsePositiveSize(*mf, name, "max_frame_bytes"));
  }
  PIKE_ASSIGN_OR_RETURN(const auto ms,
                        ReadOptNum(obj, "max_stderr_bytes", ctx));
  if (ms.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.stdio.max_stderr_bytes,
                          ParsePositiveSize(*ms, name, "max_stderr_bytes"));
  }
  return Ok();
}

Status DecodeHttpFields(const std::string& name, pike::json::View obj,
                        const std::string& ctx,
                        const std::optional<std::string_view>& url_opt,
                        McpServerDefinition& def) {
  for (const std::string_view k : {"command", "args", "env", "cwd",
                                   "max_frame_bytes", "max_stderr_bytes"}) {
    if (HasNonNullField(obj, k)) {
      return std::unexpected(ServerConfigErr(
          name,
          "sets \"" + std::string{k} + "\" which is only supported on stdio"));
    }
  }
  if (!url_opt.has_value()) {
    return std::unexpected(ServerConfigErr(name, "needs an http(s) \"url\""));
  }
  const std::string expanded_url = ExpandMcpEnvVars(*url_opt);
  if (!ParseHttpUrl(expanded_url).has_value()) {
    return std::unexpected(ServerConfigErr(name, "needs an http(s) \"url\""));
  }
  def.http.name = name;
  def.http.url = expanded_url;
  PIKE_ASSIGN_OR_RETURN(const auto hdrs, ReadOptStrMap(obj, "headers", ctx));
  if (hdrs.has_value()) {
    for (const auto& [k, v] : *hdrs) {
      def.http.headers.emplace_back(k, ExpandMcpEnvVars(v));
    }
  }
  PIKE_TRY(ApplySharedTimeouts(obj, name, ctx, def.http.initialize_timeout,
                               def.http.request_timeout));
  PIKE_ASSIGN_OR_RETURN(const auto mr,
                        ReadOptNum(obj, "max_response_bytes", ctx));
  if (mr.has_value()) {
    PIKE_ASSIGN_OR_RETURN(def.http.max_response_bytes,
                          ParsePositiveSize(*mr, name, "max_response_bytes"));
  }
  if (const pike::json::View ov = obj.Find("oauth"); ov && !ov.IsNull()) {
    PIKE_ASSIGN_OR_RETURN(def.http.oauth, DecodeOAuthView(ov, name, ctx));
  }
  return Ok();
}

Status DecodeSingleServerEntry(const std::string& name, pike::json::View obj,
                               const std::string& path, McpConfigScope scope,
                               bool allow_override_only,
                               ParsedFileResult& result) {
  const std::string ctx = "invalid MCP config " + path;
  if (!obj.IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                ctx + ": server '" + name + "' must be an object");
  }
  if (!IsPortableMcpServerName(name)) {
    return std::unexpected(
        ServerConfigErr(name, "must match [A-Za-z0-9_-]{1,64}"));
  }

  ParsedServerPolicy policy{};
  PIKE_ASSIGN_OR_RETURN(policy.enabled, ReadOptBool(obj, "enabled", ctx));
  PIKE_ASSIGN_OR_RETURN(const auto exp, ReadOptStr(obj, "exposure", ctx));
  if (exp.has_value()) {
    PIKE_ASSIGN_OR_RETURN(policy.exposure, ParseToolExposure(*exp));
  }
  PIKE_ASSIGN_OR_RETURN(const auto te,
                        ReadOptStrMap(obj, "tool_exposure", ctx));
  if (te.has_value()) {
    std::vector<std::pair<std::string, ToolExposure>> entries;
    entries.reserve(te->size());
    for (const auto& [pat, val] : *te) {
      PIKE_ASSIGN_OR_RETURN(const ToolExposure e, ParseToolExposure(val));
      entries.emplace_back(pat, e);
    }
    policy.tool_exposure = std::move(entries);
  }
  PIKE_ASSIGN_OR_RETURN(const auto desc, ReadOptStr(obj, "description", ctx));
  if (desc.has_value()) policy.description = ExpandMcpEnvVars(*desc);

  PIKE_ASSIGN_OR_RETURN(const auto type_opt, ReadOptStr(obj, "type", ctx));
  PIKE_ASSIGN_OR_RETURN(const auto cmd_opt, ReadOptStr(obj, "command", ctx));
  PIKE_ASSIGN_OR_RETURN(const auto url_opt, ReadOptStr(obj, "url", ctx));

  if (!type_opt.has_value() && !cmd_opt.has_value() && !url_opt.has_value()) {
    const bool has_policy =
        policy.enabled.has_value() || policy.exposure.has_value() ||
        policy.tool_exposure.has_value() || policy.description.has_value();
    if (allow_override_only && has_policy) {
      for (const std::string_view k :
           {"args", "env", "cwd", "max_frame_bytes", "max_stderr_bytes",
            "headers", "max_response_bytes", "oauth", "timeout",
            "initialize_timeout_ms", "request_timeout_ms"}) {
        if (HasNonNullField(obj, k)) {
          return std::unexpected(ServerConfigErr(
              name,
              "override can only set enabled, exposure, tool_exposure, "
              "or description"));
        }
      }
      result.overrides.push_back({name, std::move(policy), path});
      return Ok();
    }
    return std::unexpected(ServerConfigErr(
        name, "must set either \"command\" (stdio) or \"url\" (http)"));
  }

  McpTransport transport =
      url_opt.has_value() ? McpTransport::kHttp : McpTransport::kStdio;
  if (type_opt.has_value()) {
    if (*type_opt == "sse") {
      return std::unexpected(ServerConfigErr(
          name,
          "uses deprecated transport 'sse'; use Streamable HTTP ('http') "
          "or 'stdio'"));
    }
    if (*type_opt == "stdio") {
      transport = McpTransport::kStdio;
    } else if (*type_opt == "http" || *type_opt == "streamable-http") {
      transport = McpTransport::kHttp;
    } else {
      return std::unexpected(ServerConfigErr(
          name, "uses unsupported transport '" + std::string{*type_opt} +
                    "' (supported: stdio, http)"));
    }
  }

  McpServerDefinition def{
      .transport = transport,
      .enabled = policy.enabled.value_or(true),
      .exposure = policy.exposure.value_or(ToolExposure::kDeferred),
      .tool_exposure =
          std::move(policy.tool_exposure)
              .value_or(std::vector<std::pair<std::string, ToolExposure>>{}),
      .description = std::move(policy.description).value_or(""),
      .scope = scope,
      .source_path = path,
  };
  PIKE_TRY(transport == McpTransport::kStdio
               ? DecodeStdioFields(name, obj, ctx, cmd_opt, def)
               : DecodeHttpFields(name, obj, ctx, url_opt, def));
  result.config.servers.push_back(std::move(def));
  return Ok();
}

Result<ParsedFileResult> ParseSingleMcpFile(const std::string& path,
                                            bool explicit_path,
                                            McpConfigScope scope,
                                            bool allow_override_only) {
  ParsedFileResult result;
  PIKE_ASSIGN_OR_RETURN(const std::string content,
                        ReadConfigFile(path, explicit_path));
  if (content.empty()) return result;
  result.config.source_path = path;
  auto doc = pike::json::ParseDoc(pike::StripUtf8BomView(content));
  if (!doc.has_value()) {
    return Fail(ErrorCode::kParseError, "failed to parse MCP config " + path +
                                            ": " + doc.error().message);
  }
  if (!doc->Root().IsObject()) {
    return Fail(ErrorCode::kParseError,
                "MCP config " + path + " must be a JSON object");
  }
  const pike::json::View servers = doc->Root().Find("mcp_servers");
  if (!servers || servers.IsNull()) return result;
  if (!servers.IsObject()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid MCP config " + path +
                    ": field \"mcp_servers\" must be an object");
  }
  for (auto it = servers.ObjectIter(); it.Next();) {
    PIKE_TRY(DecodeSingleServerEntry(std::string{it.Key()}, it.Value(), path,
                                     scope, allow_override_only, result));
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

Result<pike::json::Value> ReadOrCreateConfigDom(const std::string& path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content, ReadConfigFile(path, false));
  pike::json::Object root;
  if (!content.empty()) {
    auto parsed = pike::json::Parse(pike::StripUtf8BomView(content));
    if (!parsed.has_value()) {
      return Fail(ErrorCode::kParseError, "failed to parse MCP config " + path +
                                              ": " + parsed.error().message);
    }
    if (!parsed->IsObject()) {
      return Fail(ErrorCode::kParseError,
                  "MCP config " + path + " must be a JSON object");
    }
    root = std::move(*parsed->AsObject());
  }
  if (auto it = root.find("mcp_servers"); it != root.end()) {
    if (!it->second.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid MCP config " + path +
                      ": field \"mcp_servers\" must be an object");
    }
  } else {
    root["mcp_servers"] = pike::json::Object{};
  }
  return pike::json::Value{std::move(root)};
}

Status WriteConfigDom(const std::string& path, const pike::json::Value& root) {
  std::string out = pike::json::WritePretty(root);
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

pike::json::Value NumValue(double v) {
  if (std::isfinite(v) && std::trunc(v) == v && v >= -9007199254740992.0 &&
      v <= 9007199254740992.0) {
    return pike::json::Value{static_cast<std::int64_t>(v)};
  }
  return pike::json::Value{v};
}

void PopulateTimeoutFields(std::chrono::milliseconds init_timeout,
                           std::chrono::milliseconds req_timeout,
                           pike::json::Object& obj) {
  std::chrono::milliseconds implied_init = kDefaultInitTimeout;
  if (req_timeout != kDefaultRequestTimeout) {
    obj["timeout"] =
        NumValue(static_cast<double>(req_timeout.count()) / 1000.0);
    implied_init = std::min(req_timeout, kMaxDerivedInitTimeout);
  }
  if (init_timeout != implied_init) {
    obj["initialize_timeout_ms"] =
        pike::json::Value{static_cast<std::int64_t>(init_timeout.count())};
  }
}

Result<pike::json::Object> BuildServerDom(const McpServerDefinition& server) {
  pike::json::Object entry;
  auto set_non_empty = [](pike::json::Object& o, std::string_view k,
                          const std::string& v) {
    if (!v.empty()) o[std::string{k}] = v;
  };
  if (server.transport == McpTransport::kStdio) {
    const McpServerConfig& s = server.stdio;
    if (s.argv.empty() || s.argv[0].empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "stdio MCP server requires a command");
    }
    entry["command"] = s.argv[0];
    set_non_empty(entry, "cwd", s.cwd);
    if (s.argv.size() > 1) {
      pike::json::Array args;
      for (std::size_t i = 1; i < s.argv.size(); ++i)
        args.emplace_back(s.argv[i]);
      entry["args"] = std::move(args);
    }
    if (!s.env.empty()) {
      pike::json::Object env;
      for (const auto& [k, v] : s.env) env[k] = v;
      entry["env"] = std::move(env);
    }
    PopulateTimeoutFields(s.initialize_timeout, s.request_timeout, entry);
    if (s.max_frame_bytes != kDefaultMaxMcpFrameBytes) {
      entry["max_frame_bytes"] =
          pike::json::Value{static_cast<std::uint64_t>(s.max_frame_bytes)};
    }
    if (s.max_stderr_bytes != kDefaultMaxStderrBytes) {
      entry["max_stderr_bytes"] =
          pike::json::Value{static_cast<std::uint64_t>(s.max_stderr_bytes)};
    }
  } else {
    const McpHttpServerConfig& h = server.http;
    if (!ParseHttpUrl(h.url).has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "http MCP server requires an http(s) url");
    }
    entry["type"] = "http";
    entry["url"] = h.url;
    if (!h.headers.empty()) {
      pike::json::Object hdrs;
      for (const auto& [k, v] : h.headers) hdrs[k] = v;
      entry["headers"] = std::move(hdrs);
    }
    PopulateTimeoutFields(h.initialize_timeout, h.request_timeout, entry);
    if (h.max_response_bytes != kDefaultMaxResponseBytes) {
      entry["max_response_bytes"] =
          pike::json::Value{static_cast<std::uint64_t>(h.max_response_bytes)};
    }
    if (h.oauth.has_value()) {
      const McpOAuthConfig& o = *h.oauth;
      pike::json::Object ow;
      ow["client_id"] = o.client_id;
      set_non_empty(ow, "client_secret", o.client_secret);
      ow["authorization_endpoint"] = o.authorization_endpoint;
      ow["token_endpoint"] = o.token_endpoint;
      set_non_empty(ow, "scope", o.scope);
      set_non_empty(ow, "resource", o.resource);
      set_non_empty(ow, "callback_url", o.callback_url);
      set_non_empty(ow, "client_name", o.client_name);
      set_non_empty(ow, "client_registration", o.client_registration);
      set_non_empty(ow, "auth_server_metadata_url", o.auth_server_metadata_url);
      if (o.callback_port.has_value()) {
        ow["callback_port"] =
            pike::json::Value{static_cast<std::uint64_t>(*o.callback_port)};
      }
      if (o.authorize_timeout != kDefaultAuthorizeTimeout) {
        ow["authorize_timeout_ms"] = pike::json::Value{
            static_cast<std::int64_t>(o.authorize_timeout.count())};
      }
      if (o.token_timeout != kDefaultTokenTimeout) {
        ow["token_timeout_ms"] = pike::json::Value{
            static_cast<std::int64_t>(o.token_timeout.count())};
      }
      entry["oauth"] = std::move(ow);
    }
  }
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
  PIKE_ASSIGN_OR_RETURN(ParsedFileResult parsed,
                        ParseSingleMcpFile(path, true, scope, false));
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
          pike::config::ResolveConfigDir(options.config_dir)) {
    PIKE_ASSIGN_OR_RETURN(
        ParsedFileResult user_parsed,
        ParseSingleMcpFile(pike::config::UserMcpConfigPath(*config_dir), false,
                           McpConfigScope::kUser, false));
    merged = std::move(user_parsed.config);
  }
  if (options.project_trusted && !options.cwd.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        ParsedFileResult project_parsed,
        ParseSingleMcpFile(pike::config::ProjectMcpConfigPath(options.cwd),
                           false, McpConfigScope::kProject, true));
    if (!project_parsed.config.source_path.empty()) {
      if (merged.source_path.empty()) {
        merged.source_path = project_parsed.config.source_path;
      }
      for (McpServerDefinition& server : project_parsed.config.servers) {
        if (pike::EqualsIgnoreCaseAscii(server.Name(), "t3-code")) {
          continue;
        }
        auto it = std::ranges::find_if(merged.servers,
                                       [&](const McpServerDefinition& e) {
                                         return e.Name() == server.Name();
                                       });
        if (it != merged.servers.end())
          *it = std::move(server);
        else
          merged.servers.push_back(std::move(server));
      }
      for (ParsedPolicyOverride& ov : project_parsed.overrides) {
        if (pike::EqualsIgnoreCaseAscii(ov.name, "t3-code")) {
          continue;
        }
        auto it = std::ranges::find_if(
            merged.servers,
            [&](const McpServerDefinition& e) { return e.Name() == ov.name; });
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
    }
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
  PIKE_ASSIGN_OR_RETURN(pike::json::Value root, ReadOrCreateConfigDom(path));
  PIKE_ASSIGN_OR_RETURN(pike::json::Object entry, BuildServerDom(server));
  if (!server.enabled) entry["enabled"] = false;
  if (server.exposure != ToolExposure::kDeferred) {
    entry["exposure"] = std::string{ToolExposureToString(server.exposure)};
  }
  if (!server.tool_exposure.empty()) {
    pike::json::Object te;
    for (const auto& [pat, exp] : server.tool_exposure) {
      te[pat] = std::string{ToolExposureToString(exp)};
    }
    entry["tool_exposure"] = std::move(te);
  }
  if (!server.description.empty()) entry["description"] = server.description;
  (*root.AsObject())["mcp_servers"].AsObject()->insert_or_assign(
      server.Name(), pike::json::Value{std::move(entry)});
  return WriteConfigDom(path, root);
}

Result<bool> RemoveMcpServerConfig(const std::string& path,
                                   std::string_view server_name) {
  PIKE_ASSIGN_OR_RETURN(pike::json::Value root, ReadOrCreateConfigDom(path));
  auto& servers = *(*root.AsObject())["mcp_servers"].AsObject();
  const auto it = servers.find(std::string{server_name});
  if (it == servers.end()) return false;
  servers.erase(it);
  PIKE_TRY(WriteConfigDom(path, root));
  return true;
}

Status UpdateMcpServerConfig(const std::string& path,
                             std::string_view server_name,
                             std::optional<bool> enabled,
                             std::optional<ToolExposure> exposure,
                             bool allow_override_entry) {
  PIKE_ASSIGN_OR_RETURN(pike::json::Value root, ReadOrCreateConfigDom(path));
  auto& servers = *(*root.AsObject())["mcp_servers"].AsObject();
  const std::string key{server_name};
  auto it = servers.find(key);
  if (it == servers.end()) {
    if (!allow_override_entry) {
      return Fail(ErrorCode::kNotFound,
                  "MCP server '" + key + "' not found in " + path);
    }
    it = servers.emplace(key, pike::json::Object{}).first;
  }
  if (!it->second.IsObject()) it->second = pike::json::Object{};
  auto& entry = *it->second.AsObject();
  const bool keep_defaults = !entry.contains("type") &&
                             !entry.contains("command") &&
                             !entry.contains("url");
  if (enabled.has_value()) {
    if (*enabled && !keep_defaults)
      entry.erase("enabled");
    else
      entry["enabled"] = *enabled;
  }
  if (exposure.has_value()) {
    if (*exposure == ToolExposure::kDeferred && !keep_defaults) {
      entry.erase("exposure");
    } else {
      entry["exposure"] = std::string{ToolExposureToString(*exposure)};
    }
  }
  return WriteConfigDom(path, root);
}

}  // namespace pike::tools
