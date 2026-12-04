#include "McpToolSource.hpp"

#include "ToolSearchRanker.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/ToolPipeline.hpp"
#include "pike_json/JsonWrite.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::size_t kMaxMcpToolNameLength = 64;
constexpr glz::opts kMcpToolArgsReadOpts{.error_on_unknown_keys = false};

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

Result<glz::generic> ParseObjectArgs(std::string_view arguments_json) {
  if (arguments_json.empty()) {
    glz::generic obj{};
    obj = glz::generic::object_t{};
    return obj;
  }
  glz::generic doc{};
  if (const auto ec = glz::read<kMcpToolArgsReadOpts>(doc, arguments_json);
      ec) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "invalid arguments JSON: " + glz::format_error(ec, arguments_json));
  }
  if (!doc.is_object()) {
    return Fail(ErrorCode::kInvalidArgument, "arguments must be a JSON object");
  }
  return doc;
}

std::string OptionalStringArg(const glz::generic& obj, std::string_view key) {
  const auto& fields = obj.get_object();
  const auto it = fields.find(key);
  return (it != fields.end() && it->second.is_string())
             ? it->second.get<std::string>()
             : std::string{};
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
  if (!result->content_text.empty())
    out.content = std::move(result->content_text);
  else if (!result->structured_json.empty())
    out.content = std::move(result->structured_json);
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
                            std::optional<std::uint64_t> size,
                            bool show_mime_in_text, std::string& json,
                            std::string& text) {
  json += R"({"server":)" + pike::json::WriteOrEmpty(srv) + R"(,")" +
          std::string{key_name} + R"(":)" + pike::json::WriteOrEmpty(key_val);
  if (!name.empty()) json += R"(,"name":)" + pike::json::WriteOrEmpty(name);
  if (!title.empty()) json += R"(,"title":)" + pike::json::WriteOrEmpty(title);
  if (!desc.empty())
    json += R"(,"description":)" + pike::json::WriteOrEmpty(desc);
  if (!mime.empty()) json += R"(,"mimeType":)" + pike::json::WriteOrEmpty(mime);
  if (size.has_value()) json += R"(,"size":)" + std::to_string(*size);
  json.push_back('}');

  text += std::string{srv} + ": " + std::string{key_val};
  if (!name.empty()) text += " (" + std::string{name} + ")";
  if (show_mime_in_text && !mime.empty())
    text += " [" + std::string{mime} + "]";
  if (!desc.empty()) text += " — " + std::string{desc};
}

// Generic multi-server fan-out for `list_mcp_resources` and
// `list_mcp_resource_templates`.
template <typename ItemT, typename PageT, typename StartFn, typename ExtractFn,
          typename FormatItemFn>
pike::AsyncOp StartListFanOutTool(
    pike::EventLoop& loop, const std::vector<McpToolSource*>& sources,
    const ToolCallRequest& request, DynamicTool::CompletionCallback on_complete,
    std::string_view json_array_key, std::string_view empty_text,
    const StartFn& start_fn, const ExtractFn& extract_fn,
    FormatItemFn&& format_item) {
  auto parsed = ParseObjectArgs(request.arguments);
  if (!parsed.has_value()) {
    on_complete(std::unexpected(parsed.error()));
    return {};
  }
  const std::string server = OptionalStringArg(*parsed, "server");
  const std::string cursor = OptionalStringArg(*parsed, "cursor");
  auto targets = CollectResourceTargets(sources, server);
  if (!targets.has_value()) {
    on_complete(std::unexpected(targets.error()));
    return {};
  }
  if (targets->empty()) {
    on_complete(DynamicToolResult{
        .content = std::string{empty_text},
        .structured_json =
            R"({")" + std::string{json_array_key} + R"(":[])" + "}",
    });
    return {};
  }

  struct FanOutState {
    std::size_t remaining{0};
    bool cancelled{false};
    bool finished{false};
    std::string array_key{};
    std::string empty_msg{};
    std::vector<std::pair<std::string, ItemT>> items{};
    std::string next_cursor{};
    std::vector<std::string> errors{};
    std::vector<pike::AsyncOp> ops{};
    DynamicTool::CompletionCallback cb{};
    std::decay_t<FormatItemFn> fmt;
    pike::EventLoop* loop{nullptr};
    pike::OpId outer_op{0};

    void CompleteIfDone() {
      if (finished || remaining > 0) return;
      finished = true;
      std::string json = R"({")" + array_key + R"(":[)";
      std::string text;
      for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
          json.push_back(',');
          text.push_back('\n');
        }
        fmt(items[i].first, items[i].second, json, text);
      }
      json += "]";
      if (!next_cursor.empty())
        json += R"(,"nextCursor":)" + pike::json::WriteOrEmpty(next_cursor);
      json.push_back('}');
      if (text.empty())
        text = empty_msg;
      else if (!next_cursor.empty())
        text += "\n\nNext cursor: " + next_cursor;
      for (const std::string& e : errors) text += "\n[error] " + e;
      if (auto done = std::move(cb)) {
        done(DynamicToolResult{.content = std::move(text),
                               .structured_json = std::move(json)});
      }
      loop->Complete(outer_op);
    }
  };

  auto state = std::make_shared<FanOutState>(FanOutState{
      .remaining = targets->size(),
      .array_key = std::string{json_array_key},
      .empty_msg = std::string{empty_text},
      .cb = std::move(on_complete),
      .fmt = std::forward<FormatItemFn>(format_item),
      .loop = &loop,
      .outer_op = loop.CreateOp(),
  });

  const bool single = targets->size() == 1;
  for (McpToolSource* src : *targets) {
    std::string srv = src->ServerName();
    pike::AsyncOp op = start_fn(
        src, single ? std::string_view{cursor} : std::string_view{},
        [state, srv, single, extract = extract_fn](McpResult<PageT> page) {
          if (state->cancelled) return;
          if (!page.has_value()) {
            state->errors.push_back(page.error().ToError().message);
          } else {
            extract(srv, std::move(*page), state->items, state->next_cursor,
                    single);
          }
          --state->remaining;
          state->CompleteIfDone();
        });
    state->ops.push_back(std::move(op));
  }

  const pike::OpId outer_op = state->outer_op;
  if (state->finished) return pike::AsyncOp{.op = outer_op};
  return pike::AsyncOp{
      .op = outer_op,
      .cancel =
          [state = std::move(state)]() {
            if (state->finished || state->cancelled) return;
            state->cancelled = true;
            state->finished = true;
            for (pike::AsyncOp& op : state->ops) op.Cancel();
            if (auto done = std::move(state->cb)) {
              done(Fail(ErrorCode::kCancelled, "Operation aborted"));
            }
            state->loop->Complete(state->outer_op);
          },
  };
}

DynamicToolResult FormatReadResourceResult(const McpReadResourceResult& res) {
  DynamicToolResult out;
  std::string json = R"({"contents":[)";
  bool first = true;
  for (const McpResourceContent& item : res.contents) {
    if (IsMcpUiResource(item.uri, item.mime_type)) continue;
    if (!first) json.push_back(',');
    first = false;
    json += R"({"uri":)" + pike::json::WriteOrEmpty(item.uri);
    if (!item.mime_type.empty()) {
      json += R"(,"mimeType":)" + pike::json::WriteOrEmpty(item.mime_type);
    }
    if (item.is_blob) {
      json += R"(,"blob":)" + pike::json::WriteOrEmpty(item.blob);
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
      json += R"(,"text":)" + pike::json::WriteOrEmpty(item.text);
      if (!out.content.empty()) out.content.push_back('\n');
      out.content += item.text;
      out.content_blocks.push_back(pike::ai::TextBlock{.text = item.text});
    }
    json.push_back('}');
  }
  json += "]}";
  out.structured_json = std::move(json);
  return out;
}

pike::AsyncOp StartReadResourceTool(
    const std::vector<McpToolSource*>& sources, const ToolCallRequest& request,
    DynamicTool::CompletionCallback on_complete) {
  auto parsed = ParseObjectArgs(request.arguments);
  if (!parsed.has_value()) {
    on_complete(std::unexpected(parsed.error()));
    return {};
  }
  const std::string server = OptionalStringArg(*parsed, "server");
  const std::string uri = OptionalStringArg(*parsed, "uri");
  if (server.empty() || uri.empty()) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "read_mcp_resource requires both 'server' and 'uri'"));
    return {};
  }
  if (IsMcpUiResource(uri)) {
    on_complete(Fail(ErrorCode::kInvalidArgument,
                     "UI resources (ui://) are not readable by tools"));
    return {};
  }
  McpToolSource* src = FindResourceSource(sources, server);
  if (src == nullptr) {
    on_complete(Fail(ErrorCode::kNotFound,
                     "MCP server '" + server +
                         "' is not connected or does not expose resources"));
    return {};
  }
  pike::AsyncOp op = src->StartReadResource(
      uri, [cb = std::move(on_complete)](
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
      for (std::size_t r = 0; r < i; ++r)
        (void)pipeline.UnregisterTool(names[r]);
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
  static constexpr std::string_view kListParams =
      R"json({"type":"object","properties":{"server":{"type":"string","description":"Optional MCP server name"},"cursor":{"type":"string","description":"Pagination cursor (requires server)"}},"additionalProperties":false})json";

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
           .parameters_json = std::string{kListParams}},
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
                   std::string& json, std::string& text) {
                  AppendCommonItemFields(srv, "uri", r.uri, r.name, r.title,
                                         r.description, r.mime_type, r.size,
                                         true, json, text);
                });
          },
  }));

  PIKE_TRY(reg_one(DynamicTool{
      .schema = {.name = "list_mcp_resource_templates",
                 .description =
                     "List available MCP resource URI templates from "
                     "connected MCP servers.",
                 .parameters_json = std::string{kListParams}},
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
                   const McpResourceTemplateDescriptor& t, std::string& json,
                   std::string& text) {
                  AppendCommonItemFields(srv, "uriTemplate", t.uri_template,
                                         t.name, t.title, t.description,
                                         t.mime_type, std::nullopt, false, json,
                                         text);
                });
          },
  }));

  PIKE_TRY(reg_one(DynamicTool{
      .schema =
          {.name = "read_mcp_resource",
           .description =
               "Read a specific MCP resource by server name and resource URI.",
           .parameters_json =
               R"({"type":"object","properties":{"server":{"type":"string","description":"MCP server name"},"uri":{"type":"string","description":"Resource URI to read"}},"required":["server","uri"],"additionalProperties":false})"},
      .exposure = exposure,
      .start =
          [shared](const ToolCallRequest& req,
                   DynamicTool::CompletionCallback cb) {
            return StartReadResourceTool(*shared, req, std::move(cb));
          },
  }));

  return registered;
}

bool McpPeerClientBase::Running() const noexcept { return Peer().Running(); }
const std::string& McpPeerClientBase::ServerName() const noexcept {
  return Peer().ServerName();
}
const McpServerInfo& McpPeerClientBase::Info() const noexcept {
  return Peer().Info();
}
bool McpPeerClientBase::HasResources() const noexcept {
  return Peer().HasResources();
}
const std::string& McpPeerClientBase::Instructions() const noexcept {
  return Peer().Instructions();
}
const std::vector<McpToolDescriptor>& McpPeerClientBase::Tools()
    const noexcept {
  return Peer().Tools();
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
