#include "McpPeer.hpp"

#include "ToolSearchRanker.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StringUtils.hpp"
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
                    (c >= '0' && c <= '9') || c == '_';
    out.push_back(ok ? c : '_');
  }
  return out;
}

template <typename WireT>
Result<WireT> DecodeToolArgs(std::string_view arguments_json) {
  const std::string_view raw =
      arguments_json.empty() ? std::string_view{"{}"} : arguments_json;
  auto doc = pike::json::ParseDoc(raw);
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
  DynamicToolResult out;
  out.content_blocks = std::move(result->content_blocks);
  if (!result->structured_json.empty()) {
    out.structured_json = result->structured_json;
  } else if (!result->is_error && !result->result_without_meta_json.empty()) {
    out.structured_json = std::move(result->result_without_meta_json);
  }
  if (result->is_error) {
    std::string msg =
        "MCP tool '" + server_name + "__" + tool_name + "' reported an error";
    if (!result->content_text.empty()) msg += ": " + result->content_text;
    out.content = std::move(msg);
    out.is_error = true;
    return out;
  }
  if (!result->content_text.empty()) {
    out.content = std::move(result->content_text);
  } else if (!result->structured_json.empty()) {
    out.content = std::move(result->structured_json);
  }
  return out;
}

Result<std::vector<McpToolSource*>> CollectResourceTargets(
    const std::vector<McpToolSource*>& sources, const std::string& server) {
  std::vector<McpToolSource*> targets;
  if (!server.empty()) {
    McpToolSource* src = FindResourceSource(sources, server);
    if (src == nullptr) {
      return Fail(ErrorCode::kNotFound,
                  "MCP server '" + server +
                      "' is not connected or does not expose resources");
    }
    targets.push_back(src);
    return targets;
  }
  for (McpToolSource* src : sources) {
    if (src != nullptr && src->Running() && src->HasResources()) {
      targets.push_back(src);
    }
  }
  return targets;
}

void AppendCommonItemFields(std::string_view srv, std::string_view key_name,
                            std::string_view key_val, std::string_view name,
                            std::string_view title, std::string_view desc,
                            std::string_view mime,
                            std::optional<std::int64_t> size,
                            bool show_mime_in_text, pike::json::Writer& w,
                            std::string& text) {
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
  if (show_mime_in_text && !mime.empty()) {
    text += " [" + std::string{mime} + "]";
  }
  if (!desc.empty()) text += " — " + std::string{desc};
}

// Multi-server fan-out via pike::WhenAll for `list_mcp_resources` and
// `list_mcp_resource_templates`.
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
  auto targets = CollectResourceTargets(sources, args->server.value_or(""));
  if (!targets.has_value()) {
    on_complete(std::unexpected(std::move(targets.error())));
    return {};
  }
  if (targets->empty()) {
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
    std::string json = w.Finish();

    if (text.empty()) {
      text = empty_msg;
    } else if (!next_cursor.empty()) {
      text += "\n\nNext cursor: " + next_cursor;
    }
    for (const std::string& e : errors) text += "\n[error] " + e;
    co_return DynamicToolResult{.content = std::move(text),
                                .structured_json = std::move(json)};
  };

  return detail::LaunchCancelableTask<Result<DynamicToolResult>>(
      loop,
      run(std::move(*targets), std::move(args->cursor).value_or(""),
          std::string{json_array_key}, std::string{empty_text},
          std::move(start_fn), std::move(extract_fn), std::move(format_item)),
      std::move(on_complete), []() -> Result<DynamicToolResult> {
        return Fail(ErrorCode::kCancelled, "Operation aborted");
      });
}

DynamicToolResult FormatReadResourceResult(const McpReadResourceResult& res) {
  DynamicToolResult out;
  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("contents");
  for (const McpResourceContent& item : res.contents) {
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
        out.content += "[binary resource " + item.uri + " (" +
                       (item.mime_type.empty() ? "application/octet-stream"
                                               : item.mime_type) +
                       ", " + std::to_string(item.blob.size()) +
                       " base64 chars)]";
      }
    } else {
      w.Field("text", item.text);
      if (!out.content.empty()) out.content.push_back('\n');
      out.content += item.text;
      out.content_blocks.push_back(pike::ai::TextBlock{.text = item.text});
    }
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  out.structured_json = w.Finish();
  return out;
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
  pike::AsyncOp op = src->StartReadResource(
      args->uri, [cb = std::move(on_complete)](
                     McpResult<McpReadResourceResult> res) mutable {
        if (!cb) return;
        if (!res.has_value()) {
          cb(std::unexpected(res.error().ToError()));
          return;
        }
        cb(FormatReadResourceResult(*res));
      });
  return pike::AsyncOp{.op = op.op, .cancel = std::move(op.cancel)};
}

template <typename ResultT, typename StartFn>
pike::AsyncOp WrapPeerOp(pike::EventLoop& loop,
                         std::move_only_function<void(ResultT)> on_complete,
                         StartFn&& start_fn) {
  const pike::OpId op = loop.CreateOp();
  pike::AsyncOp inner = std::forward<StartFn>(start_fn)(
      [&loop, op, cb = std::move(on_complete)](ResultT result) mutable {
        if (cb) cb(std::move(result));
        loop.Complete(op);
      });
  return pike::AsyncOp{.op = op, .cancel = std::move(inner.cancel)};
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

std::string McpQualifiedToolName(
    std::string_view server, std::string_view tool,
    const std::function<bool(std::string_view)>& is_taken) {
  const std::string sanitized = SanitizeIdentifierChars(
      "mcp__" + std::string{server} + "__" + std::string{tool});
  if (sanitized.size() <= kMaxMcpToolNameLength &&
      !(is_taken && is_taken(sanitized))) {
    return sanitized;
  }
  std::string key;
  key.reserve(server.size() + 1 + tool.size());
  key.append(server);
  key.push_back('\0');
  key.append(tool);
  const std::string hash = pike::Sha256Hex(key).substr(0U, 8U);
  const std::size_t prefix =
      std::min(sanitized.size(), kMaxMcpToolNameLength - hash.size() - 1);
  return sanitized.substr(0, prefix) + "_" + hash;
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

Status RegisterMcpTools(ToolPipeline& pipeline, McpToolSource& source,
                        const McpToolRegistrationOptions& options) {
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
    std::string qualified = McpQualifiedToolName(
        server, tool.name, [&batch_names](std::string_view c) {
          return batch_names.contains(std::string{c});
        });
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
                          .description = options.server_description,
                          .instructions = source.Instructions()};
    if (server != ns) ns_info.aliases.push_back(server);
    DynamicTool dynamic{
        .schema = {.name = names[i],
                   .description = tool.description,
                   .parameters_json = tool.input_schema_json},
        .exposure = ResolveMcpToolExposure(options.default_exposure,
                                           options.tool_exposure, tool.name),
        .tool_namespace = std::move(ns_info),
        .output_schema_json =
            tool.output_schema_json.empty()
                ? std::nullopt
                : std::optional<std::string>{tool.output_schema_json},
        .start =
            [&source, tool_name = tool.name, server_name = server](
                const ToolCallRequest& req,
                DynamicTool::CompletionCallback on_complete) {
              pike::AsyncOp op = source.StartCallTool(
                  tool_name, req.arguments,
                  [server_name, tool_name, cb = std::move(on_complete)](
                      McpResult<McpCallResult> res) mutable {
                    if (cb) {
                      cb(TranslateMcpCallResult(server_name, tool_name,
                                                std::move(res)));
                    }
                  });
              return pike::AsyncOp{.op = op.op, .cancel = std::move(op.cancel)};
            },
    };
    if (const Status reg = pipeline.RegisterTool(std::move(dynamic));
        !reg.has_value()) {
      for (std::size_t r = 0; r < i; ++r) {
        (void)pipeline.UnregisterTool(names[r]);
      }
      return reg;
    }
  }
  if (options.registered_names_out != nullptr) {
    options.registered_names_out->insert(options.registered_names_out->end(),
                                         names.begin(), names.end());
  }
  return Ok();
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
    const Status st = pipeline.RegisterTool(std::move(tool));
    if (!st.has_value()) {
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
                  for (auto& r : page.resources) {
                    if (!IsMcpUiResource(r.uri, r.mime_type)) {
                      items.emplace_back(srv, std::move(r));
                    }
                  }
                  if (single && !page.next_cursor.empty()) {
                    next = std::move(page.next_cursor);
                  }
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
                     "List available MCP resource URI templates from "
                     "connected MCP servers.",
                 .parameters_json = list_schema},
      .exposure = exposure,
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
                  for (auto& t : page.templates) {
                    if (!IsMcpUiResource(t.uri_template, t.mime_type)) {
                      items.emplace_back(srv, std::move(t));
                    }
                  }
                  if (single && !page.next_cursor.empty()) {
                    next = std::move(page.next_cursor);
                  }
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
      .start =
          [shared](const ToolCallRequest& req,
                   DynamicTool::CompletionCallback cb) {
            return StartReadResourceTool(*shared, req, std::move(cb));
          },
  }));

  return registered;
}

pike::AsyncOp McpPeerClientBase::StartCallTool(
    std::string_view tool_name, std::string_view arguments_json,
    CallToolCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpCallResult>>(
      PeerLoop(), std::move(on_complete), [&](CallToolCallback cb) {
        return Peer().StartCallTool(tool_name, arguments_json,
                                    timeout.value_or(DefaultRequestTimeout()),
                                    MakePeerExchange(), std::move(cb));
      });
}

pike::AsyncOp McpPeerClientBase::StartListResources(
    std::string_view cursor, ListResourcesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpResourcesPage>>(
      PeerLoop(), std::move(on_complete), [&](ListResourcesCallback cb) {
        return Peer().StartListResources(
            cursor, timeout.value_or(DefaultRequestTimeout()),
            MakePeerExchange(), std::move(cb));
      });
}

pike::AsyncOp McpPeerClientBase::StartListResourceTemplates(
    std::string_view cursor, ListResourceTemplatesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpResourceTemplatesPage>>(
      PeerLoop(), std::move(on_complete),
      [&](ListResourceTemplatesCallback cb) {
        return Peer().StartListResourceTemplates(
            cursor, timeout.value_or(DefaultRequestTimeout()),
            MakePeerExchange(), std::move(cb));
      });
}

pike::AsyncOp McpPeerClientBase::StartReadResource(
    std::string_view uri, ReadResourceCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  return WrapPeerOp<McpResult<McpReadResourceResult>>(
      PeerLoop(), std::move(on_complete), [&](ReadResourceCallback cb) {
        return Peer().StartReadResource(
            uri, timeout.value_or(DefaultRequestTimeout()), MakePeerExchange(),
            std::move(cb));
      });
}

}  // namespace pike::tools
