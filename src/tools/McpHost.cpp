#include "pike/tools/McpHost.hpp"

#include "McpInternal.hpp"
#include "ToolSearchRanker.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

using pike::json::BuildJsonSchema;
using pike::json::DecodePolicy;
using pike::json::Field;
using pike::json::InvalidFieldPolicy;
using pike::json::UnknownKeyPolicy;

constexpr std::size_t kMaxMcpToolNameLength = 64;

struct ListResourcesArgsWire {
  std::optional<std::string> server{};
  std::optional<std::string> cursor{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("server", &ListResourcesArgsWire::server,
              {.description = "Optional MCP server name"}),
        Field("cursor", &ListResourcesArgsWire::cursor,
              {.description = "Pagination cursor (requires server)"}),
    };
  }
};

struct ReadResourceArgsWire {
  std::string server{};
  std::string uri{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("server", &ReadResourceArgsWire::server,
              {.description = "MCP server name", .required = true}),
        Field("uri", &ReadResourceArgsWire::uri,
              {.description = "Resource URI to read", .required = true}),
    };
  }
};

std::string SanitizeIdentifierChars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    out.push_back(ok ? c : '_');
  }
  return out;
}

template <typename WireT>
Result<WireT> DecodeToolArgs(std::string_view arguments_json) {
  auto doc = pike::json::ParseDoc(
      arguments_json.empty() ? std::string_view{"{}"} : arguments_json);
  if (!doc.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid arguments JSON: " + doc.error().message);
  }
  if (!doc->Root().IsObject()) {
    return Fail(ErrorCode::kInvalidArgument, "arguments must be a JSON object");
  }
  WireT out{};
  PIKE_TRY(pike::json::FromJson(
      doc->Root(), out,
      DecodePolicy{.unknown_keys = UnknownKeyPolicy::kIgnore,
                   .invalid_fields = InvalidFieldPolicy::kWarnAndKeepDefault}));
  return out;
}

McpToolSource* FindResourceSource(const std::vector<McpToolSource*>& sources,
                                  std::string_view server_name) {
  for (McpToolSource* s : sources) {
    if (s != nullptr && s->Running() && s->ServerName() == server_name) {
      return s;
    }
  }
  return nullptr;
}

Result<DynamicToolResult> TranslateMcpCallResult(
    const std::string& server_name, const std::string& tool_name,
    McpResult<McpCallResult> result) {
  if (!result.has_value()) return std::unexpected(result.error().ToError());
  DynamicToolResult out{.content_blocks = std::move(result->content_blocks)};
  if (!result->structured_json.empty()) {
    out.structured_json = result->structured_json;
  } else if (!result->is_error && !result->result_without_meta_json.empty()) {
    out.structured_json = std::move(result->result_without_meta_json);
  }
  if (result->is_error) {
    out.content =
        "MCP tool '" + server_name + "__" + tool_name + "' reported an error" +
        (result->content_text.empty() ? "" : (": " + result->content_text));
    out.is_error = true;
    return out;
  }
  out.content = !result->content_text.empty()
                    ? std::move(result->content_text)
                    : std::move(result->structured_json);
  return out;
}

void AppendCommonItemFields(std::string_view srv, std::string_view key_name,
                            std::string_view key_val, std::string_view name,
                            std::string_view title, std::string_view desc,
                            std::string_view mime,
                            std::optional<std::int64_t> size, bool show_mime,
                            pike::json::Writer& w, std::string& text) {
  w.BeginObject();
  w.Field("server", srv);
  w.Field(key_name, key_val);
  if (!name.empty()) w.Field("name", name);
  if (!title.empty()) w.Field("title", title);
  if (!desc.empty()) w.Field("description", desc);
  if (!mime.empty()) w.Field("mimeType", mime);
  w.OptField("size", size);
  w.EndObject();
  text += std::string{srv} + ": " + std::string{key_val};
  if (!name.empty()) text += " (" + std::string{name} + ")";
  if (show_mime && !mime.empty()) text += " [" + std::string{mime} + "]";
  if (!desc.empty()) text += " — " + std::string{desc};
}

template <typename ItemT, typename PageT, typename StartFn, typename ExtractFn,
          typename FormatItemFn>
pike::AsyncOp StartListFanOutTool(
    pike::EventLoop& loop, const std::vector<McpToolSource*>& sources,
    const ToolCallRequest& request, DynamicTool::CompletionCallback on_complete,
    std::string_view json_array_key, std::string_view empty_text,
    StartFn start_fn, ExtractFn extract_fn, FormatItemFn format_item) {
  auto args = DecodeToolArgs<ListResourcesArgsWire>(request.arguments);
  if (!args.has_value()) {
    on_complete(std::unexpected(std::move(args.error())));
    return {};
  }
  std::vector<McpToolSource*> targets;
  if (const std::string server = args->server.value_or(""); !server.empty()) {
    McpToolSource* src = FindResourceSource(sources, server);
    if (src == nullptr) {
      on_complete(Fail(ErrorCode::kNotFound,
                       "MCP server '" + server +
                           "' is not connected or does not expose resources"));
      return {};
    }
    targets.push_back(src);
  } else {
    for (McpToolSource* src : sources) {
      if (src != nullptr && src->Running() && src->HasResources()) {
        targets.push_back(src);
      }
    }
  }
  if (targets.empty()) {
    on_complete(DynamicToolResult{
        .content = std::string{empty_text},
        .structured_json = R"({")" + std::string{json_array_key} + R"(":[]})",
    });
    return {};
  }

  auto run = [](std::vector<McpToolSource*> target_list, std::string cursor,
                std::string array_key, std::string empty_msg, StartFn start,
                ExtractFn extract,
                FormatItemFn fmt) -> pike::Task<Result<DynamicToolResult>> {
    const bool single = target_list.size() == 1;
    std::vector<pike::Task<std::pair<std::string, McpResult<PageT>>>> tasks;
    tasks.reserve(target_list.size());
    for (McpToolSource* src : target_list) {
      auto fetch = [](McpToolSource* s, std::string cur, StartFn st)
          -> pike::Task<std::pair<std::string, McpResult<PageT>>> {
        std::string srv = s->ServerName();
        auto page = co_await pike::AwaitAsyncOp<McpResult<PageT>>(
            [s, &cur, &st](auto cb) { return st(s, cur, std::move(cb)); });
        co_return std::pair{std::move(srv), std::move(page)};
      };
      tasks.push_back(fetch(src, single ? cursor : std::string{}, start));
    }
    auto results = co_await pike::WhenAll(std::move(tasks));
    std::vector<std::pair<std::string, ItemT>> items;
    std::string next_cursor;
    std::vector<std::string> errors;
    for (auto& [srv, page] : results) {
      if (!page.has_value()) {
        errors.push_back(page.error().ToError().message);
      } else {
        extract(srv, std::move(*page), items, next_cursor, single);
      }
    }
    pike::json::Writer w;
    w.BeginObject();
    w.BeginArray(array_key);
    std::string text;
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i > 0) text.push_back('\n');
      fmt(items[i].first, items[i].second, w, text);
    }
    w.EndArray();
    if (!next_cursor.empty()) w.Field("nextCursor", next_cursor);
    w.EndObject();
    if (text.empty())
      text = empty_msg;
    else if (!next_cursor.empty())
      text += "\n\nNext cursor: " + next_cursor;
    for (const std::string& e : errors) text += "\n[error] " + e;
    co_return DynamicToolResult{.content = std::move(text),
                                .structured_json = w.Finish()};
  };

  return detail::LaunchCancelableTask<Result<DynamicToolResult>>(
      loop,
      run(std::move(targets), std::move(args->cursor).value_or(""),
          std::string{json_array_key}, std::string{empty_text},
          std::move(start_fn), std::move(extract_fn), std::move(format_item)),
      std::move(on_complete), []() -> Result<DynamicToolResult> {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

pike::AsyncOp StartReadResourceTool(
    const std::vector<McpToolSource*>& sources, const ToolCallRequest& request,
    DynamicTool::CompletionCallback on_complete) {
  auto args = DecodeToolArgs<ReadResourceArgsWire>(request.arguments);
  if (!args.has_value()) {
    on_complete(std::unexpected(std::move(args.error())));
    return {};
  }
  if (args->server.empty() || args->uri.empty()) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "read_mcp_resource requires both 'server' and 'uri'"));
    return {};
  }
  if (IsMcpUiResource(args->uri)) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "UI resources (ui://) are not readable by tools"));
    return {};
  }
  McpToolSource* src = FindResourceSource(sources, args->server);
  if (src == nullptr) {
    on_complete(Fail(ErrorCode::kNotFound,
                     "MCP server '" + args->server +
                         "' is not connected or does not expose resources"));
    return {};
  }
  return src->StartReadResource(
      args->uri, [cb = std::move(on_complete)](
                     McpResult<McpReadResourceResult> res) mutable {
        if (!cb) return;
        if (!res.has_value()) {
          cb(std::unexpected(res.error().ToError()));
          return;
        }
        DynamicToolResult out;
        pike::json::Writer w;
        w.BeginObject();
        w.BeginArray("contents");
        for (const McpResourceContent& item : res->contents) {
          if (IsMcpUiResource(item.uri, item.mime_type)) continue;
          w.BeginObject();
          w.Field("uri", item.uri);
          if (!item.mime_type.empty()) w.Field("mimeType", item.mime_type);
          if (item.is_blob) {
            w.Field("blob", item.blob);
            if (item.mime_type.starts_with("image/")) {
              out.content_blocks.push_back(pike::ai::ImageBlock{
                  .data = item.blob, .mime_type = item.mime_type});
            } else {
              if (!out.content.empty()) out.content.push_back('\n');
              out.content +=
                  "[binary resource " + item.uri + " (" +
                  (item.mime_type.empty() ? "application/octet-stream"
                                          : item.mime_type) +
                  ", " + std::to_string(item.blob.size()) + " base64 chars)]";
            }
          } else {
            w.Field("text", item.text);
            if (!out.content.empty()) out.content.push_back('\n');
            out.content += item.text;
            out.content_blocks.push_back(
                pike::ai::TextBlock{.text = item.text});
          }
          w.EndObject();
        }
        w.EndArray();
        w.EndObject();
        out.structured_json = w.Finish();
        cb(std::move(out));
      });
}

ToolExposure ResolveMcpToolExposure(
    ToolExposure server_exposure,
    const std::vector<std::pair<std::string, ToolExposure>>& tool_exposure,
    std::string_view raw_tool_name) {
  for (const auto& [pat, exp] : tool_exposure) {
    if (pat.find('*') == std::string::npos && pat == raw_tool_name) return exp;
  }
  for (const auto& [pat, exp] : tool_exposure) {
    if (pat.find('*') != std::string::npos &&
        detail::MatchesToolPattern(pat, raw_tool_name)) {
      return exp;
    }
  }
  return server_exposure;
}

std::string McpQualifiedToolName(std::string_view server, std::string_view tool,
                                 const std::unordered_set<std::string>& taken) {
  const std::string sanitized = SanitizeIdentifierChars(
      "mcp__" + std::string{server} + "__" + std::string{tool});
  if (sanitized.size() <= kMaxMcpToolNameLength && !taken.contains(sanitized)) {
    return sanitized;
  }
  std::string key;
  key.reserve(server.size() + 1 + tool.size());
  key.append(server).push_back('\0');
  key.append(tool);
  const std::string hash = pike::Sha256Hex(key).substr(0U, 8U);
  const std::size_t prefix =
      std::min(sanitized.size(), kMaxMcpToolNameLength - hash.size() - 1);
  return sanitized.substr(0, prefix) + "_" + hash;
}

Status RegisterServerTools(ToolPipeline& pipeline, McpToolSource& source,
                           const McpServerDefinition& def,
                           std::vector<std::string>& registered_out) {
  if (!source.Running()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot register tools from a stopped MCP server '" +
                    source.ServerName() + "'");
  }
  const std::string& server = source.ServerName();
  const std::string ns = McpNamespace(server);
  std::vector<std::string> names;
  names.reserve(source.Tools().size());
  std::unordered_set<std::string> batch_names;
  for (const McpToolDescriptor& tool : source.Tools()) {
    std::string qualified =
        McpQualifiedToolName(server, tool.name, batch_names);
    if (pipeline.HasTool(qualified)) {
      return Fail(
          ErrorCode::kAlreadyExists,
          "MCP tool '" + qualified + "' conflicts with an existing tool");
    }
    batch_names.insert(qualified);
    names.push_back(std::move(qualified));
  }
  for (std::size_t i = 0; i < source.Tools().size(); ++i) {
    const McpToolDescriptor& tool = source.Tools()[i];
    ToolNamespace ns_info{.name = ns,
                          .description = def.description,
                          .instructions = source.Instructions()};
    if (server != ns) ns_info.aliases.push_back(server);
    DynamicTool dynamic{
        .schema = {.name = names[i],
                   .description = tool.description,
                   .parameters_json = tool.input_schema_json},
        .exposure =
            ResolveMcpToolExposure(def.exposure, def.tool_exposure, tool.name),
        .tool_namespace = std::move(ns_info),
        .mcp_server = server,
        .mcp_tool_name = tool.name,
        .read_only = tool.read_only,
        .output_schema_json =
            tool.output_schema_json.empty()
                ? std::nullopt
                : std::optional<std::string>{tool.output_schema_json},
        .start =
            [&source, tool_name = tool.name, server_name = server](
                const ToolCallRequest& req,
                DynamicTool::CompletionCallback on_complete) {
              return source.StartCallTool(
                  tool_name, req.arguments,
                  [server_name, tool_name, cb = std::move(on_complete)](
                      McpResult<McpCallResult> res) mutable {
                    if (cb) {
                      cb(TranslateMcpCallResult(server_name, tool_name,
                                                std::move(res)));
                    }
                  },
                  req.id);
            },
    };
    if (const Status reg = pipeline.RegisterTool(std::move(dynamic));
        !reg.has_value()) {
      for (std::size_t r = 0; r < i; ++r)
        (void)pipeline.UnregisterTool(names[r]);
      return reg;
    }
  }
  registered_out.insert(registered_out.end(), names.begin(), names.end());
  return Ok();
}

template <typename ItemT, typename PageT, typename GetItemsFn,
          typename GetUriFn>
void ExtractFilteredPage(const std::string& srv, PageT page,
                         std::vector<std::pair<std::string, ItemT>>& out,
                         std::string& next, bool single, GetItemsFn get_items,
                         GetUriFn get_uri) {
  for (auto& item : get_items(page)) {
    if (!IsMcpUiResource(get_uri(item), item.mime_type)) {
      out.emplace_back(srv, std::move(item));
    }
  }
  if (single && !page.next_cursor.empty()) next = std::move(page.next_cursor);
}

Result<std::vector<std::string>> RegisterMcpResourceTools(
    pike::EventLoop& loop, ToolPipeline& pipeline,
    std::vector<McpToolSource*> resource_sources, ToolExposure exposure) {
  if (resource_sources.empty() || exposure == ToolExposure::kHidden) {
    return std::vector<std::string>{};
  }
  auto shared = std::make_shared<std::vector<McpToolSource*>>(
      std::move(resource_sources));
  const std::string list_schema = BuildJsonSchema<ListResourcesArgsWire>();
  const std::string read_schema = BuildJsonSchema<ReadResourceArgsWire>();
  std::vector<std::string> registered;
  auto reg_one = [&](DynamicTool tool) -> Status {
    std::string name = tool.schema.name;
    if (const Status st = pipeline.RegisterTool(std::move(tool));
        !st.has_value()) {
      for (const std::string& n : registered) (void)pipeline.UnregisterTool(n);
      return st;
    }
    registered.push_back(std::move(name));
    return Ok();
  };

  PIKE_TRY(reg_one(DynamicTool{
      .schema =
          {.name = "list_mcp_resources",
           .description =
               "List available MCP resources from connected MCP servers. "
               "Optionally filter by server name and paginate with cursor.",
           .parameters_json = list_schema},
      .exposure = exposure,
      .read_only = true,
      .start =
          [&loop, shared](const ToolCallRequest& req,
                          DynamicTool::CompletionCallback cb) {
            return StartListFanOutTool<McpResourceDescriptor, McpResourcesPage>(
                loop, *shared, req, std::move(cb), "resources",
                "No MCP resources found.",
                [](McpToolSource* s, std::string_view cur, auto done) {
                  return s->StartListResources(cur, std::move(done));
                },
                [](const std::string& srv, McpResourcesPage page, auto& items,
                   std::string& next, bool single) {
                  ExtractFilteredPage(
                      srv, std::move(page), items, next, single,
                      [](auto& p) -> auto& { return p.resources; },
                      [](const auto& r) -> std::string_view { return r.uri; });
                },
                [](const std::string& srv, const McpResourceDescriptor& r,
                   pike::json::Writer& w, std::string& text) {
                  AppendCommonItemFields(srv, "uri", r.uri, r.name, r.title,
                                         r.description, r.mime_type, r.size,
                                         true, w, text);
                });
          },
  }));
  PIKE_TRY(reg_one(DynamicTool{
      .schema = {.name = "list_mcp_resource_templates",
                 .description =
                     "List available MCP resource URI templates from connected "
                     "MCP servers.",
                 .parameters_json = list_schema},
      .exposure = exposure,
      .read_only = true,
      .start =
          [&loop, shared](const ToolCallRequest& req,
                          DynamicTool::CompletionCallback cb) {
            return StartListFanOutTool<McpResourceTemplateDescriptor,
                                       McpResourceTemplatesPage>(
                loop, *shared, req, std::move(cb), "resourceTemplates",
                "No MCP resource templates found.",
                [](McpToolSource* s, std::string_view cur, auto done) {
                  return s->StartListResourceTemplates(cur, std::move(done));
                },
                [](const std::string& srv, McpResourceTemplatesPage page,
                   auto& items, std::string& next, bool single) {
                  ExtractFilteredPage(
                      srv, std::move(page), items, next, single,
                      [](auto& p) -> auto& { return p.templates; },
                      [](const auto& t) -> std::string_view {
                        return t.uri_template;
                      });
                },
                [](const std::string& srv,
                   const McpResourceTemplateDescriptor& t,
                   pike::json::Writer& w, std::string& text) {
                  AppendCommonItemFields(
                      srv, "uriTemplate", t.uri_template, t.name, t.title,
                      t.description, t.mime_type, std::nullopt, false, w, text);
                });
          },
  }));
  PIKE_TRY(reg_one(DynamicTool{
      .schema =
          {.name = "read_mcp_resource",
           .description =
               "Read a specific MCP resource by server name and resource URI.",
           .parameters_json = read_schema},
      .exposure = exposure,
      .read_only = true,
      .start =
          [shared](const ToolCallRequest& req,
                   DynamicTool::CompletionCallback cb) {
            return StartReadResourceTool(*shared, req, std::move(cb));
          },
  }));
  return registered;
}

int ExposureRank(ToolExposure exposure) noexcept {
  if (exposure == ToolExposure::kDirect) return 2;
  if (exposure == ToolExposure::kDeferred) return 1;
  return 0;
}

McpServerSnapshot MakeBaseSnapshot(const McpServerDefinition& def) {
  return {
      .name = def.Name(),
      .scope = def.scope,
      .source_path = def.source_path,
      .override_path = def.override_path,
      .transport = def.transport,
      .enabled = def.enabled,
      .exposure = def.exposure,
      .state =
          def.enabled ? McpServerState::kFailed : McpServerState::kDisabled,
      .summary = McpServerSummary(def.description, {}),
  };
}

}  // namespace

std::string McpNamespace(std::string_view server) {
  return "mcp__" + SanitizeIdentifierChars(server);
}

std::string McpServerSummary(std::string_view description,
                             std::string_view instructions) {
  std::string_view text = pike::TrimAscii(description);
  if (text.empty()) text = pike::TrimAscii(instructions);
  if (text.empty()) return {};
  if (const std::size_t nl = text.find('\n'); nl != std::string_view::npos) {
    text = text.substr(0, nl);
  }
  return std::string{pike::TrimAscii(text)};
}

// ---- McpHost ---------------------------------------------------------------

struct McpHost::Impl {
  struct ServerEntry {
    McpServerDefinition def{};
    std::unique_ptr<McpToolSource> client{};
    McpServerSnapshot snapshot{};
    std::vector<std::string> registered_tools{};
  };

  std::unique_ptr<pike::HttpClient> owned_http{};
  pike::HttpClient* shared_http{nullptr};
  OAuthPromptCallback on_oauth{};
  McpElicitationHandler on_elicitation{};
  std::vector<ServerEntry> entries{};
  ToolPipeline* pipeline{nullptr};
  pike::EventLoop* event_loop{nullptr};
  std::vector<std::string> resource_tools{};
  pike::LifetimeOwner<Impl> lifetime{this};
  std::vector<std::pair<std::uint64_t, std::move_only_function<void()>>>
      active_reconnects{};
  std::uint64_t next_reconnect_id{1};

  Impl() = default;
  ~Impl() { Stop(); }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  Result<pike::HttpClient*> EnsureHttpClient(pike::EventLoop& loop) {
    if (shared_http != nullptr) return shared_http;
    if (!owned_http) {
      PIKE_ASSIGN_OR_RETURN(pike::HttpClient created,
                            pike::HttpClient::Create(loop));
      owned_http = std::make_unique<pike::HttpClient>(std::move(created));
    }
    return owned_http.get();
  }

  Result<pike::AsyncOp> StartServerClient(
      pike::EventLoop& loop, ServerEntry& entry,
      std::move_only_function<void(McpResult<void>)> on_started) {
    if (entry.def.transport == McpTransport::kStdio) {
      auto started = StartMcpStdioClient(loop, entry.def.stdio,
                                         std::move(on_started), on_elicitation);
      entry.client = std::move(started.client);
      return std::move(started.op);
    }
    PIKE_ASSIGN_OR_RETURN(pike::HttpClient * http, EnsureHttpClient(loop));
    const std::string server_name = entry.def.http.name;
    auto started = StartMcpHttpClient(
        loop, *http, entry.def.http,
        [server_name, cb = on_oauth](std::string_view url) {
          if (cb) cb(server_name, url);
        },
        std::move(on_started), on_elicitation);
    entry.client = std::move(started.client);
    return std::move(started.op);
  }

  Status RegisterConnectedServer(ServerEntry& entry) {
    const Status reg = RegisterServerTools(*pipeline, *entry.client, entry.def,
                                           entry.registered_tools);
    if (!reg.has_value()) {
      entry.snapshot.state = McpServerState::kFailed;
      entry.snapshot.error_message = reg.error().message;
      entry.client.reset();
      return reg;
    }
    entry.snapshot.state = McpServerState::kConnected;
    entry.snapshot.tool_names = entry.registered_tools;
    entry.snapshot.tool_count = entry.registered_tools.size();
    entry.snapshot.has_resources = entry.client->HasResources();
    entry.snapshot.summary =
        McpServerSummary(entry.def.description, entry.client->Instructions());
    return Ok();
  }

  static void RecordStartFailure(ServerEntry& entry,
                                 const McpProtocolError& err) {
    const bool is_http = entry.def.transport == McpTransport::kHttp;
    entry.snapshot.state = (is_http && err.kind == McpErrorKind::kAuthRequired)
                               ? McpServerState::kNeedsAuth
                               : McpServerState::kFailed;
    entry.snapshot.error_message = err.ToError().message;
    if (is_http) entry.snapshot.authorization_url = err.authorization_url;
    entry.client.reset();
  }

  void UnregisterResourceTools() noexcept {
    if (pipeline != nullptr) {
      for (const std::string& n : resource_tools) {
        (void)pipeline->UnregisterTool(n);
      }
    }
    resource_tools.clear();
  }

  void UnregisterServerTools(ServerEntry& entry) noexcept {
    if (pipeline != nullptr) {
      for (const std::string& n : entry.registered_tools) {
        (void)pipeline->UnregisterTool(n);
      }
    }
    entry.registered_tools.clear();
    entry.snapshot.tool_names.clear();
    entry.snapshot.tool_count = 0;
  }

  void RebuildResourceToolsAndAutoActivation() noexcept {
    UnregisterResourceTools();
    if (pipeline == nullptr) return;
    bool has_deferred = false;
    std::vector<McpToolSource*> resource_sources;
    ToolExposure widest = ToolExposure::kHidden;
    for (const ServerEntry& e : entries) {
      if (e.snapshot.state != McpServerState::kConnected ||
          e.client == nullptr || !e.client->Running()) {
        continue;
      }
      if (e.def.exposure != ToolExposure::kHidden && e.client->HasResources()) {
        resource_sources.push_back(e.client.get());
        if (ExposureRank(e.def.exposure) > ExposureRank(widest)) {
          widest = e.def.exposure;
        }
      }
      for (const McpToolDescriptor& tool : e.client->Tools()) {
        if (ResolveMcpToolExposure(e.def.exposure, e.def.tool_exposure,
                                   tool.name) == ToolExposure::kDeferred) {
          has_deferred = true;
        }
      }
    }
    if (!resource_sources.empty() && widest != ToolExposure::kHidden) {
      if (auto reg = RegisterMcpResourceTools(
              *event_loop, *pipeline, std::move(resource_sources), widest);
          reg.has_value()) {
        resource_tools = std::move(*reg);
        if (widest == ToolExposure::kDeferred) has_deferred = true;
      }
    }
    pipeline->ApplyMcpAutoActivation(has_deferred);
  }

  void RemoveActiveReconnect(std::uint64_t id) noexcept {
    std::erase_if(active_reconnects,
                  [id](const auto& pair) { return pair.first == id; });
  }

  void Stop() noexcept {
    lifetime.Invalidate();
    auto cancels = std::move(active_reconnects);
    active_reconnects.clear();
    for (auto& [id, cancel] : cancels) {
      (void)id;
      if (cancel) cancel();
    }
    UnregisterResourceTools();
    if (pipeline != nullptr) {
      for (ServerEntry& entry : entries) UnregisterServerTools(entry);
      pipeline = nullptr;
    }
    entries.clear();
    owned_http.reset();
  }
};

McpHost::McpHost() noexcept = default;
McpHost::McpHost(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
McpHost::~McpHost() = default;
McpHost::McpHost(McpHost&&) noexcept = default;

McpHost& McpHost::operator=(McpHost&& other) noexcept {
  if (this != &other) {
    Stop();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

pike::AsyncOp McpHost::Start(pike::EventLoop& loop, ToolPipeline& pipeline,
                             const McpConfig& config, StartCallback on_complete,
                             StartOptions options) {
  auto run = [](pike::EventLoop& lp, ToolPipeline& pl, McpConfig cfg,
                StartOptions opts) -> pike::Task<Result<McpHost>> {
    auto impl = std::make_unique<Impl>();
    impl->pipeline = &pl;
    impl->event_loop = &lp;
    impl->shared_http = opts.shared_http;
    impl->on_oauth = std::move(opts.on_oauth);
    impl->on_elicitation = std::move(opts.on_elicitation);
    const bool fail_fast = opts.fail_fast;

    for (const McpServerDefinition& server : cfg.servers) {
      const std::size_t idx = impl->entries.size();
      impl->entries.push_back(
          {.def = server, .snapshot = MakeBaseSnapshot(server)});
      if (!server.enabled) continue;
      if (server.transport == McpTransport::kHttp) {
        if (auto http = impl->EnsureHttpClient(lp); !http.has_value()) {
          if (fail_fast) {
            impl->Stop();
            co_return std::unexpected(std::move(http.error()));
          }
          impl->entries[idx].snapshot.state = McpServerState::kFailed;
          impl->entries[idx].snapshot.error_message = http.error().message;
          continue;
        }
      }
      auto outcome = co_await pike::AwaitAsyncOp<McpResult<void>>(
          [&](auto cb) -> pike::AsyncOp {
            auto started =
                impl->StartServerClient(lp, impl->entries[idx], std::move(cb));
            return started.has_value() ? std::move(*started) : pike::AsyncOp{};
          });
      (void)co_await pike::Sleep(lp, pike::EventLoop::Milliseconds{0});
      if (!outcome.has_value()) {
        if (fail_fast) {
          pike::Error err = outcome.error().ToError();
          impl->Stop();
          co_return std::unexpected(std::move(err));
        }
        Impl::RecordStartFailure(impl->entries[idx], outcome.error());
      } else {
        impl->entries[idx].snapshot.state = McpServerState::kConnected;
      }
    }
    for (Impl::ServerEntry& entry : impl->entries) {
      if (entry.snapshot.state != McpServerState::kConnected ||
          entry.client == nullptr) {
        continue;
      }
      if (const Status reg = impl->RegisterConnectedServer(entry);
          !reg.has_value() && fail_fast) {
        impl->Stop();
        co_return std::unexpected(reg.error());
      }
    }
    impl->RebuildResourceToolsAndAutoActivation();
    co_return McpHost{std::move(impl)};
  };

  return detail::LaunchCancelableTask<Result<McpHost>>(
      loop, run(loop, pipeline, config, std::move(options)),
      std::move(on_complete), []() -> Result<McpHost> {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

pike::AsyncOp McpHost::StartFromEnv(pike::EventLoop& loop,
                                    ToolPipeline& pipeline,
                                    StartCallback on_complete,
                                    StartOptions options) {
  auto config = options.config_options != nullptr
                    ? LoadMcpConfig(*options.config_options)
                    : LoadMcpConfig();
  if (!config.has_value()) {
    return detail::CompleteNow<Result<McpHost>>(
        loop, on_complete, std::unexpected(std::move(config.error())));
  }
  return Start(loop, pipeline, *config, std::move(on_complete),
               std::move(options));
}

pike::AsyncOp McpHost::StartAuthenticateHttpServer(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpHttpServerConfig config,
    std::move_only_function<void(Status)> on_complete,
    std::function<void(std::string_view)> authorization_presenter) {
  auto run = [](pike::EventLoop& lp, pike::HttpClient& tr,
                McpHttpServerConfig cfg,
                std::function<void(std::string_view)> presenter)
      -> pike::Task<Status> {
    std::unique_ptr<McpToolSource> client;
    auto res = co_await pike::AwaitAsyncOp<McpResult<void>>(
        [&lp, &tr, &client, cfg = std::move(cfg),
         presenter = std::move(presenter)](auto cb) mutable {
          auto started = StartMcpHttpClient(
              lp, tr, std::move(cfg), std::move(presenter), std::move(cb));
          client = std::move(started.client);
          return std::move(started.op);
        });
    if (client) client->Stop();
    if (!res.has_value()) co_return std::unexpected(res.error().ToError());
    co_return Ok();
  };
  return detail::LaunchCancelableTask<Status>(
      loop,
      run(loop, transport, std::move(config),
          std::move(authorization_presenter)),
      std::move(on_complete), []() -> Status {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

Result<bool> McpHost::RemoveOAuthCredential(std::string_view server_url,
                                            std::string credential_store_path) {
  return McpOAuthSession::RemoveCredential(server_url,
                                           std::move(credential_store_path));
}

void McpHost::Stop() noexcept {
  if (impl_) impl_->Stop();
}

std::size_t McpHost::ServerCount() const noexcept {
  if (!impl_) return 0;
  return static_cast<std::size_t>(
      std::ranges::count_if(impl_->entries, [](const auto& e) {
        return e.snapshot.state == McpServerState::kConnected;
      }));
}

std::size_t McpHost::ToolCount() const noexcept {
  if (!impl_) return 0;
  std::size_t count = impl_->resource_tools.size();
  for (const auto& e : impl_->entries) count += e.registered_tools.size();
  return count;
}

std::vector<McpServerSnapshot> McpHost::ServerSnapshots() const {
  std::vector<McpServerSnapshot> out;
  if (!impl_) return out;
  out.reserve(impl_->entries.size());
  for (const auto& e : impl_->entries) out.push_back(e.snapshot);
  return out;
}

std::string McpHost::RenderMcpServersSection() const {
  if (!impl_) return {};
  std::string section;
  bool any_resources = false;
  for (const auto& e : impl_->entries) {
    if (e.snapshot.state != McpServerState::kConnected ||
        e.def.exposure == ToolExposure::kHidden) {
      continue;
    }
    if (section.empty()) section = "MCP Servers:\n";
    section += "- " + e.snapshot.name + " (namespace `" +
               McpNamespace(e.snapshot.name) + "`, " +
               std::to_string(e.snapshot.tool_count) + " tools, " +
               std::string{ToolExposureToString(e.def.exposure)} + ")";
    if (!e.snapshot.summary.empty()) section += ": " + e.snapshot.summary;
    section.push_back('\n');
    if (e.snapshot.has_resources) any_resources = true;
  }
  if (!section.empty() && any_resources) {
    section +=
        "Use `list_mcp_resources`, `list_mcp_resource_templates`, and "
        "`read_mcp_resource` to inspect server resources.\n";
  }
  return section;
}

std::optional<std::string> McpHost::ServerHttpUrl(
    std::string_view server_name) const {
  if (!impl_) return std::nullopt;
  for (const auto& e : impl_->entries) {
    if (e.def.Name() == server_name && e.def.transport == McpTransport::kHttp) {
      return e.def.http.url;
    }
  }
  return std::nullopt;
}

Status McpHost::SetServerExposure(std::string_view server_name,
                                  ToolExposure exposure) {
  if (!impl_ || impl_->pipeline == nullptr) {
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  }
  for (auto& e : impl_->entries) {
    if (e.def.Name() != server_name) continue;
    e.def.exposure = exposure;
    e.snapshot.exposure = exposure;
    if (e.client != nullptr && e.client->Running()) {
      const auto& raw_tools = e.client->Tools();
      for (std::size_t i = 0;
           i < e.registered_tools.size() && i < raw_tools.size(); ++i) {
        (void)impl_->pipeline->UpdateToolExposure(
            e.registered_tools[i],
            ResolveMcpToolExposure(exposure, e.def.tool_exposure,
                                   raw_tools[i].name));
      }
    }
    impl_->RebuildResourceToolsAndAutoActivation();
    return Ok();
  }
  return Fail(ErrorCode::kNotFound,
              "unknown MCP server '" + std::string{server_name} + "'");
}

Status McpHost::DisableServer(std::string_view server_name) {
  if (!impl_) {
    return Fail(ErrorCode::kInvalidArgument, "MCP host is not active");
  }
  for (auto& e : impl_->entries) {
    if (e.def.Name() != server_name) continue;
    impl_->UnregisterServerTools(e);
    e.client.reset();
    e.def.enabled = false;
    e.snapshot.enabled = false;
    e.snapshot.state = McpServerState::kDisabled;
    e.snapshot.has_resources = false;
    e.snapshot.error_message.clear();
    e.snapshot.authorization_url.clear();
    impl_->RebuildResourceToolsAndAutoActivation();
    return Ok();
  }
  return Fail(ErrorCode::kNotFound,
              "unknown MCP server '" + std::string{server_name} + "'");
}

pike::AsyncOp McpHost::StartReconnect(
    pike::EventLoop& loop, std::string_view server_name,
    std::move_only_function<void(Status)> on_complete,
    bool enable_if_disabled) {
  if (!impl_ || impl_->pipeline == nullptr) {
    return detail::CompleteNow<Status>(
        loop, on_complete,
        Fail(ErrorCode::kInvalidArgument, "MCP host is not active"));
  }
  std::vector<std::size_t> targets;
  for (std::size_t i = 0; i < impl_->entries.size(); ++i) {
    auto& e = impl_->entries[i];
    if (!server_name.empty()) {
      if (e.def.Name() == server_name) {
        if (enable_if_disabled) {
          e.def.enabled = true;
          e.snapshot.enabled = true;
        }
        targets.push_back(i);
        break;
      }
    } else if (e.def.enabled) {
      targets.push_back(i);
    }
  }
  if (!server_name.empty() && targets.empty()) {
    return detail::CompleteNow<Status>(
        loop, on_complete,
        Fail(ErrorCode::kNotFound,
             "unknown MCP server '" + std::string{server_name} + "'"));
  }

  const std::uint64_t reconnect_id = impl_->next_reconnect_id++;
  const auto weak = impl_->lifetime.Weak();
  auto run = [](pike::EventLoop& lp, pike::WeakHandle<Impl> owner,
                std::uint64_t id,
                std::vector<std::size_t> idxs) -> pike::Task<Status> {
    for (const std::size_t idx : idxs) {
      Impl* impl = owner.Get();
      if (impl == nullptr) {
        co_return Fail(ErrorCode::kCancelled, "Operation aborted");
      }
      if (idx >= impl->entries.size()) continue;
      Impl::ServerEntry& entry = impl->entries[idx];
      impl->UnregisterServerTools(entry);
      entry.client.reset();
      entry.snapshot.error_message.clear();
      entry.snapshot.authorization_url.clear();
      if (!entry.def.enabled) {
        entry.snapshot.state = McpServerState::kDisabled;
        continue;
      }
      if (entry.def.transport == McpTransport::kHttp) {
        if (auto http = impl->EnsureHttpClient(lp); !http.has_value()) {
          entry.snapshot.state = McpServerState::kFailed;
          entry.snapshot.error_message = http.error().message;
          continue;
        }
      }
      auto started = co_await pike::AwaitAsyncOp<McpResult<void>>(
          [impl, &lp, idx](auto cb) {
            auto r =
                impl->StartServerClient(lp, impl->entries[idx], std::move(cb));
            return r.has_value() ? std::move(*r) : pike::AsyncOp{};
          });
      impl = owner.Get();
      if (impl == nullptr || idx >= impl->entries.size()) {
        co_return Fail(ErrorCode::kCancelled, "Operation aborted");
      }
      if (!started.has_value()) {
        Impl::RecordStartFailure(impl->entries[idx], started.error());
      } else {
        (void)impl->RegisterConnectedServer(impl->entries[idx]);
      }
      (void)co_await pike::Sleep(lp, pike::EventLoop::Milliseconds{0});
    }
    if (Impl* impl = owner.Get()) {
      impl->RemoveActiveReconnect(id);
      impl->RebuildResourceToolsAndAutoActivation();
    }
    co_return Ok();
  };

  pike::AsyncOp op = detail::LaunchCancelableTask<Status>(
      loop, run(loop, weak, reconnect_id, std::move(targets)),
      std::move(on_complete), [weak, reconnect_id]() -> Status {
        if (Impl* impl = weak.Get()) {
          impl->RemoveActiveReconnect(reconnect_id);
          impl->RebuildResourceToolsAndAutoActivation();
        }
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
  if (op.cancel) {
    auto shared_cancel =
        std::make_shared<std::move_only_function<void()>>(std::move(op.cancel));
    op.cancel = [shared_cancel]() {
      if (auto fn = std::move(*shared_cancel)) fn();
    };
    impl_->active_reconnects.emplace_back(reconnect_id, [shared_cancel]() {
      if (auto fn = std::move(*shared_cancel)) fn();
    });
  }
  return op;
}

}  // namespace pike::tools
