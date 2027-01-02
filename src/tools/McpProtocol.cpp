#include "McpInternal.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/McpForm.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

using pike::json::View;

McpProtocolError ProtocolError(std::string message) {
  return {.kind = McpErrorKind::kProtocolError, .message = std::move(message)};
}

McpProtocolError AbortedPeerError() {
  return {.kind = McpErrorKind::kCancelled, .message = "Operation aborted"};
}

McpResult<pike::json::Doc> ParseObjectDoc(std::string_view json,
                                          std::string_view what) {
  auto doc = pike::json::ParseDoc(pike::TrimAscii(json));
  if (!doc.has_value()) {
    return std::unexpected(ProtocolError(
        std::string{what} + " is not valid JSON: " + doc.error().message));
  }
  if (!doc->Root().IsObject()) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be an object"));
  }
  return std::move(*doc);
}

std::optional<std::int64_t> StrictInt64(View val, std::int64_t min,
                                        std::int64_t max) noexcept {
  if (!val.IsNumber()) {
    return std::nullopt;
  }
  if (const auto exact = val.AsInt64(); exact.has_value()) {
    return (*exact >= min && *exact <= max) ? exact : std::nullopt;
  }
  if (val.IsUint()) {
    return std::nullopt;
  }
  const double v = val.AsDouble().value_or(0.0);
  if (!std::isfinite(v) || std::trunc(v) != v || v < static_cast<double>(min) ||
      v > static_cast<double>(max) || v >= 9223372036854775808.0) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(v);
}

bool IsPortableIdent(std::string_view name, std::size_t max_len) noexcept {
  return !name.empty() && name.size() <= max_len &&
         std::ranges::all_of(name, [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
         });
}

// Reads an optional nullable string field: absent or null -> ok (unchanged),
// string -> assigns out, any other type -> protocol error.
McpResult<void> ReadOptString(View obj, std::string_view key, std::string& out,
                              std::string_view ctx) {
  const View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return {};
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return std::unexpected(ProtocolError(
        std::string{ctx} + ": " + std::string{key} + " must be a string"));
  }
  out.assign(*s);
  return {};
}

McpResult<std::string> EncodeJsonRpcOutbound(std::optional<std::int64_t> id,
                                             std::string_view method,
                                             std::string_view params_json,
                                             std::string_view label) {
  if (method.empty()) {
    return std::unexpected(
        ProtocolError(std::string{label} + " method must be non-empty"));
  }
  if (!params_json.empty()) {
    if (auto doc = ParseObjectDoc(params_json, "params"); !doc.has_value()) {
      return std::unexpected(std::move(doc.error()));
    }
  }
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  if (id.has_value()) {
    w.Field("id", *id);
  }
  w.Field("method", method);
  if (!params_json.empty()) {
    w.RawField("params", params_json);
  }
  w.EndObject();
  return w.Finish();
}

std::string EncodeSingleStringField(std::string_view key,
                                    std::string_view value) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field(key, value);
  w.EndObject();
  return w.Finish();
}

std::string EncodeCursorParams(std::string_view cursor) {
  return cursor.empty() ? std::string{}
                        : EncodeSingleStringField("cursor", cursor);
}

McpResult<McpServerInfo> ParseInitializeResult(std::string_view result_json) {
  auto doc = ParseObjectDoc(result_json, "initialize result");
  if (!doc.has_value()) {
    return std::unexpected(std::move(doc.error()));
  }
  const View root = doc->Root();
  const View pv = root.Find("protocolVersion");
  if (!pv || pv.IsNull()) {
    return std::unexpected(
        ProtocolError("initialize result is missing \"protocolVersion\""));
  }
  const auto version = pv.AsString();
  if (!version.has_value()) {
    return std::unexpected(ProtocolError("protocolVersion must be a string"));
  }
  constexpr std::array<std::string_view, 4> kSupported = {
      "2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
  if (std::ranges::find(kSupported, *version) == kSupported.end()) {
    return std::unexpected(
        ProtocolError("server negotiated unsupported protocol version '" +
                      std::string{*version} + "'"));
  }
  McpServerInfo info{.protocol_version = std::string{*version}};
  if (auto st =
          ReadOptString(root, "instructions", info.instructions, "initialize");
      !st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  if (const View si = root.Find("serverInfo"); si && !si.IsNull()) {
    if (!si.IsObject()) {
      return std::unexpected(ProtocolError("serverInfo must be an object"));
    }
    const View nv = si.Find("name");
    const View vv = si.Find("version");
    if ((!nv || nv.IsNull() || nv.IsString()) &&
        (!vv || vv.IsNull() || vv.IsString())) {
      if (const auto s = nv.AsString()) info.name.assign(*s);
      if (const auto s = vv.AsString()) info.version.assign(*s);
    }
  }
  if (const View caps = root.Find("capabilities"); caps.IsObject()) {
    const View rv = caps.Find("resources");
    info.has_resources = rv && !rv.IsNull();
  }
  return info;
}

McpResult<McpToolsPage> ParseToolsListResult(std::string_view result_json) {
  auto doc = ParseObjectDoc(result_json, "tools/list result");
  if (!doc.has_value()) {
    return std::unexpected(std::move(doc.error()));
  }
  const View root = doc->Root();
  const View arr = root.Find("tools");
  if (!arr.IsArray()) {
    return std::unexpected(
        ProtocolError("tools/list result must contain a \"tools\" array"));
  }
  McpToolsPage page{};
  if (auto st =
          ReadOptString(root, "nextCursor", page.next_cursor, "tools/list");
      !st.has_value()) {
    return std::unexpected(std::move(st.error()));
  }
  page.tools.reserve(arr.Size());
  for (auto it = arr.ArrayIter(); it.Next();) {
    const View item = it.Value();
    if (!item.IsObject()) {
      return std::unexpected(
          ProtocolError("tools/list entry must be an object"));
    }
    const auto name = item.GetString("name");
    if (!name.has_value()) {
      return std::unexpected(
          ProtocolError("tools/list entry is missing string \"name\""));
    }
    if (!IsPortableIdent(*name, 128)) {
      return std::unexpected(
          ProtocolError("tools/list tool name '" + std::string{*name} +
                        "' is not portable ([A-Za-z0-9_-]{1,128})"));
    }
    McpToolDescriptor desc{.name = std::string{*name}};
    if (auto st =
            ReadOptString(item, "description", desc.description, "tools/list");
        !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
    if (const View in = item.Find("inputSchema"); in && !in.IsNull()) {
      if (!in.IsObject()) {
        return std::unexpected(
            ProtocolError("tools/list inputSchema must be a JSON object"));
      }
      desc.input_schema_json = in.AsRawJson();
    }
    if (const View out = item.Find("outputSchema"); out.IsObject()) {
      desc.output_schema_json = out.AsRawJson();
    }
    if (const View ann = item.Find("annotations"); ann.IsObject()) {
      if (const View ro = ann.Find("readOnlyHint"); ro && !ro.IsNull()) {
        desc.read_only = ro.AsBool().value_or(false);
      }
    }
    page.tools.push_back(std::move(desc));
  }
  return page;
}

void AppendResultText(McpCallResult& result, std::string text, bool& first) {
  if (!first) {
    result.content_text.push_back('\n');
  }
  result.content_text += text;
  result.content_blocks.push_back(pike::ai::TextBlock{.text = std::move(text)});
  first = false;
}

void AppendEmbeddedResourceBlock(View blk, McpCallResult& result, bool& first) {
  const View res = blk.Find("resource");
  if (!res.IsObject()) return;
  if (const auto text = res.GetString("text")) {
    AppendResultText(result, std::string{*text}, first);
    return;
  }
  const auto blob = res.GetString("blob");
  if (!blob) return;
  const auto mime = res.GetString("mimeType");
  if (mime && mime->starts_with("image/")) {
    result.content_blocks.push_back(pike::ai::ImageBlock{
        .data = std::string{*blob}, .mime_type = std::string{*mime}});
    return;
  }
  result.embedded_blobs.push_back(McpResourceContent{
      .uri = std::string{res.GetString("uri").value_or("")},
      .mime_type = mime ? std::string{*mime} : std::string{},
      .blob = std::string{*blob},
      .is_blob = true,
  });
}

McpResult<McpCallResult> ParseCallToolResult(std::string_view result_json) {
  auto doc = ParseObjectDoc(result_json, "tools/call result");
  if (!doc.has_value()) {
    return std::unexpected(std::move(doc.error()));
  }
  const View root = doc->Root();
  McpCallResult result{.raw_result_json = std::string{result_json}};
  if (const View ie = root.Find("isError"); ie && !ie.IsNull()) {
    const auto b = ie.AsBool();
    if (!b.has_value()) {
      return std::unexpected(ProtocolError("tools/call isError must be bool"));
    }
    result.is_error = *b;
  }
  if (const View sc = root.Find("structuredContent"); sc && !sc.IsNull()) {
    result.structured_json = sc.AsRawJson();
  }
  if (const View content = root.Find("content"); content && !content.IsNull()) {
    if (!content.IsArray()) {
      return std::unexpected(
          ProtocolError("tools/call content must be an array"));
    }
    bool first = true;
    for (auto it = content.ArrayIter(); it.Next();) {
      const View blk = it.Value();
      if (!blk.IsObject()) {
        return std::unexpected(
            ProtocolError("tools/call content block must be an object"));
      }
      const auto type = blk.GetString("type");
      if (!type.has_value()) {
        return std::unexpected(
            ProtocolError("tools/call content block is missing \"type\""));
      }
      if (*type == "text") {
        const auto text = blk.GetString("text");
        if (!text.has_value()) {
          return std::unexpected(
              ProtocolError("tools/call text block is missing \"text\""));
        }
        AppendResultText(result, std::string{*text}, first);
      } else if (*type == "image") {
        const auto data = blk.GetString("data");
        const auto mime = blk.GetString("mimeType");
        if (data && mime && !data->empty() && !mime->empty()) {
          result.content_blocks.push_back(pike::ai::ImageBlock{
              .data = std::string{*data}, .mime_type = std::string{*mime}});
        }
      } else if (*type == "resource") {
        AppendEmbeddedResourceBlock(blk, result, first);
      }
    }
  }
  pike::json::Writer stripped;
  stripped.BeginObject();
  for (auto it = root.ObjectIter(); it.Next();) {
    if (it.Key() != "_meta") {
      stripped.RawField(it.Key(), it.Value().AsRawJson());
    }
  }
  stripped.EndObject();
  result.result_without_meta_json = stripped.Finish();
  return result;
}

template <typename ItemT, typename DecodeItemFn>
McpResult<std::pair<std::vector<ItemT>, std::string>> ParseResourceArray(
    std::string_view result_json, std::string_view what,
    std::string_view array_key, bool is_listing,
    const DecodeItemFn& decode_item) {
  auto doc = ParseObjectDoc(result_json, what);
  if (!doc.has_value()) {
    return std::unexpected(std::move(doc.error()));
  }
  const View root = doc->Root();
  std::string next_cursor;
  if (is_listing) {
    if (auto st = ReadOptString(root, "nextCursor", next_cursor, what);
        !st.has_value()) {
      return std::unexpected(std::move(st.error()));
    }
  }
  const View arr = root.Find(array_key);
  if (!arr || arr.IsNull()) {
    return std::unexpected(ProtocolError(std::string{what} + " is missing \"" +
                                         std::string{array_key} + "\""));
  }
  if (!arr.IsArray()) {
    return std::unexpected(ProtocolError(std::string{what} + ": " +
                                         std::string{array_key} +
                                         " must be an array"));
  }
  std::vector<ItemT> items;
  items.reserve(arr.Size());
  for (auto it = arr.ArrayIter(); it.Next();) {
    if (auto decoded = decode_item(it.Value()); decoded.has_value()) {
      items.push_back(std::move(*decoded));
    } else if (is_listing) {
      return std::unexpected(
          ProtocolError(std::string{what} + ": invalid list entry"));
    }
  }
  return std::pair{std::move(items), std::move(next_cursor)};
}

std::optional<std::string> OptStrStrict(View obj, std::string_view key,
                                        bool& ok) {
  const View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return std::string{};
  }
  if (const auto s = v.AsString()) {
    return std::string{*s};
  }
  ok = false;
  return std::nullopt;
}

template <typename DescT>
bool ReadResourceCommonFields(View v, DescT& d) {
  bool ok = true;
  if (auto s = OptStrStrict(v, "name", ok)) d.name = std::move(*s);
  if (auto s = OptStrStrict(v, "title", ok)) d.title = std::move(*s);
  if (auto s = OptStrStrict(v, "description", ok))
    d.description = std::move(*s);
  if (auto s = OptStrStrict(v, "mimeType", ok)) d.mime_type = std::move(*s);
  return ok;
}

McpResult<McpResourcesPage> ParseResourcesListResult(
    std::string_view result_json) {
  auto parsed = ParseResourceArray<McpResourceDescriptor>(
      result_json, "resources/list result", "resources", true,
      [](View v) -> std::optional<McpResourceDescriptor> {
        if (!v.IsObject()) return std::nullopt;
        const auto uri = v.GetString("uri");
        if (!uri.has_value() || uri->empty()) return std::nullopt;
        McpResourceDescriptor d{.uri = std::string{*uri}};
        if (!ReadResourceCommonFields(v, d) || d.name.empty())
          return std::nullopt;
        if (const View sz = v.Find("size"); sz && !sz.IsNull()) {
          d.size = StrictInt64(sz, 0, std::numeric_limits<std::int64_t>::max());
          if (!d.size) return std::nullopt;
        }
        return d;
      });
  if (!parsed.has_value()) return std::unexpected(std::move(parsed.error()));
  return McpResourcesPage{.resources = std::move(parsed->first),
                          .next_cursor = std::move(parsed->second)};
}

McpResult<McpResourceTemplatesPage> ParseResourceTemplatesListResult(
    std::string_view result_json) {
  auto parsed = ParseResourceArray<McpResourceTemplateDescriptor>(
      result_json, "resources/templates/list result", "resourceTemplates", true,
      [](View v) -> std::optional<McpResourceTemplateDescriptor> {
        if (!v.IsObject()) return std::nullopt;
        const auto ut = v.GetString("uriTemplate");
        if (!ut.has_value() || ut->empty()) return std::nullopt;
        McpResourceTemplateDescriptor d{.uri_template = std::string{*ut}};
        if (!ReadResourceCommonFields(v, d) || d.name.empty())
          return std::nullopt;
        return d;
      });
  if (!parsed.has_value()) return std::unexpected(std::move(parsed.error()));
  return McpResourceTemplatesPage{.templates = std::move(parsed->first),
                                  .next_cursor = std::move(parsed->second)};
}

McpResult<McpReadResourceResult> ParseReadResourceResult(
    std::string_view result_json) {
  auto parsed = ParseResourceArray<McpResourceContent>(
      result_json, "resources/read result", "contents", false,
      [](View v) -> std::optional<McpResourceContent> {
        if (!v.IsObject()) return std::nullopt;
        bool ok = true;
        McpResourceContent item{};
        if (auto s = OptStrStrict(v, "uri", ok)) item.uri = std::move(*s);
        if (auto s = OptStrStrict(v, "mimeType", ok)) {
          item.mime_type = std::move(*s);
        }
        if (!ok) return std::nullopt;
        if (const View t = v.Find("text"); t && !t.IsNull()) {
          const auto s = t.AsString();
          if (!s.has_value()) return std::nullopt;
          item.text.assign(*s);
        } else if (const View b = v.Find("blob"); b && !b.IsNull()) {
          const auto s = b.AsString();
          if (!s.has_value()) return std::nullopt;
          item.blob.assign(*s);
          item.is_blob = true;
        }
        return item;
      });
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  return McpReadResourceResult{.contents = std::move(parsed->first)};
}

McpResult<McpElicitationRequest> ParseElicitationCreateParams(
    std::string_view server_name, std::string tool_call_id,
    std::string_view params_json) {
  if (params_json.empty()) {
    return std::unexpected(
        ProtocolError("elicitation/create is missing \"params\""));
  }
  auto doc = ParseObjectDoc(params_json, "elicitation/create params");
  if (!doc.has_value()) {
    return std::unexpected(std::move(doc.error()));
  }
  const View root = doc->Root();
  const View msg_v = root.Find("message");
  if (!msg_v || msg_v.IsNull()) {
    return std::unexpected(
        ProtocolError("elicitation/create params is missing \"message\""));
  }
  const auto msg = msg_v.AsString();
  if (!msg.has_value()) {
    return std::unexpected(
        ProtocolError("elicitation/create \"message\" must be a string"));
  }
  if (msg->size() > 4096U) {
    return std::unexpected(ProtocolError("MCP form message exceeds 4 KiB"));
  }
  // Pike advertises form mode only, so MCP has it refuse any other.
  if (const View mode_v = root.Find("mode");
      mode_v && !mode_v.IsNull() && mode_v.AsString() != "form") {
    return std::unexpected(ProtocolError(
        "elicitation/create \"mode\" must be \"form\", the only one this "
        "client supports"));
  }
  McpElicitationRequest req{
      .server_name = std::string{server_name},
      .tool_call_id = std::move(tool_call_id),
      .message = std::string{*msg},
      .params_json = std::string{params_json},
  };
  if (const View schema_v = root.Find("requestedSchema");
      schema_v && !schema_v.IsNull()) {
    if (!schema_v.IsObject()) {
      return std::unexpected(ProtocolError(
          "elicitation/create \"requestedSchema\" must be a JSON object"));
    }
    req.requested_schema_json = schema_v.AsRawJson();
    if (req.requested_schema_json.size() > kMaxMcpFormSchemaBytes) {
      return std::unexpected(ProtocolError("MCP form schema exceeds 64 KiB"));
    }
  }
  if (RequestsCredentials(req.message, req.requested_schema_json)) {
    return std::unexpected(
        ProtocolError("MCP forms cannot request credentials"));
  }
  return req;
}

void WriteRpcId(pike::json::Writer& w, McpIdKind id_kind, std::string_view id) {
  if (id_kind == McpIdKind::kString) {
    w.Field("id", id);
  } else if (id_kind == McpIdKind::kNumber) {
    w.RawField("id", id);
  } else {
    w.NullField("id");
  }
}

std::string EncodeFileUriPath(std::string_view path) {
  static constexpr std::string_view kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(path.size() + 8U);
  for (const char raw : path) {
    const auto c = static_cast<unsigned char>(raw);
    const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                      c == '_' || c == '~' || c == '/';
    if (safe) {
      out.push_back(raw);
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4U) & 0x0FU]);
      out.push_back(kHex[c & 0x0FU]);
    }
  }
  return out;
}

McpResult<std::string> EncodeMcpElicitationResult(
    McpIdKind id_kind, std::string_view id,
    const McpElicitationResponse& response, std::string_view schema = {}) {
  std::string content_raw;
  if (response.action == McpElicitationAction::kAccept) {
    const std::string_view content =
        response.content_json.has_value()
            ? std::string_view{*response.content_json}
            : std::string_view{};
    if (auto valid = ValidateElicitationContent(schema, content); !valid) {
      return std::unexpected(ProtocolError(std::move(valid.error().message)));
    }
    content_raw = pike::TrimAscii(content);
  }
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  WriteRpcId(w, id_kind, id);
  w.BeginObject("result");
  w.Field("action", McpElicitationActionName(response.action));
  if (!content_raw.empty()) {
    w.RawField("content", content_raw);
  }
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

}  // namespace

std::optional<McpRoot> MakeMcpWorkspaceRoot(std::string_view workspace_root) {
  if (workspace_root.empty()) {
    return std::nullopt;
  }
  std::string resolved = pike::config::ResolvePath(workspace_root);
  if (resolved.empty()) {
    return std::nullopt;
  }
  while (resolved.size() > 1U && resolved.back() == '/') {
    resolved.pop_back();
  }
  if (!resolved.starts_with('/')) {
    resolved.insert(resolved.begin(), '/');
  }
  std::string name = "/";
  if (resolved.size() > 1U) {
    const std::size_t slash = resolved.rfind('/');
    name = slash == std::string::npos ? resolved : resolved.substr(slash + 1U);
  }
  return McpRoot{
      .uri = "file://" + EncodeFileUriPath(resolved),
      .name = std::move(name),
  };
}

std::string EncodeMcpInitializeParams(bool advertise_roots,
                                      bool advertise_elicitation) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("protocolVersion", kMcpProtocolVersion);
  w.BeginObject("capabilities");
  if (advertise_roots) {
    w.BeginObject("roots");
    w.Field("listChanged", false);
    w.EndObject();
  }
  if (advertise_elicitation) {
    w.BeginObject("elicitation");
    w.EndObject();
  }
  w.EndObject();
  w.BeginObject("clientInfo");
  w.Field("name", "pike");
  w.Field("version", pike::kVersion);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

bool IsMcpUiResource(std::string_view uri,
                     std::string_view mime_type) noexcept {
  if (uri.size() >= 5 &&
      pike::EqualsIgnoreCaseAscii(uri.substr(0, 5), "ui://")) {
    return true;
  }
  if (!mime_type.empty()) {
    const std::string lower = pike::ToLowerAscii(mime_type);
    return lower.find("profile=mcp-app") != std::string::npos ||
           lower.find("profile=\"mcp-app\"") != std::string::npos;
  }
  return false;
}

bool IsPortableMcpServerName(std::string_view name) noexcept {
  return IsPortableIdent(name, 64);
}

McpResult<void> ValidateMcpTimeouts(
    std::chrono::milliseconds initialize_timeout,
    std::chrono::milliseconds request_timeout) {
  if (initialize_timeout.count() <= 0 || request_timeout.count() <= 0) {
    return std::unexpected(
        ProtocolError("MCP server timeouts must be positive"));
  }
  return {};
}

pike::Error McpProtocolError::ToError() const {
  static constexpr std::array<pike::ErrorCode, 7> kCodes{
      pike::ErrorCode::kProtocolError, pike::ErrorCode::kSubprocessFailed,
      pike::ErrorCode::kTimeout,       pike::ErrorCode::kToolExecutionFailed,
      pike::ErrorCode::kAuthError,     pike::ErrorCode::kUpstreamServerError,
      pike::ErrorCode::kCancelled,
  };
  const auto idx = static_cast<std::size_t>(kind);
  pike::Error error = pike::MakeError(
      idx < kCodes.size() ? kCodes[idx] : pike::ErrorCode::kProtocolError,
      server.empty() ? message : (server + ": " + message));
  if (kind == McpErrorKind::kRemoteError) {
    error.sys_or_http_code = json_rpc_code;
  } else if (http_status != 0) {
    error.sys_or_http_code = http_status;
  }
  return error;
}

std::string EncodeCancellation(std::int64_t id) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  w.Field("method", "notifications/cancelled");
  w.BeginObject("params");
  w.Field("requestId", id);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

McpResult<std::string> EncodeMcpResultResponse(McpIdKind id_kind,
                                               std::string_view id,
                                               std::string_view result_json) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  WriteRpcId(w, id_kind, id);
  w.RawField("result",
             result_json.empty() ? std::string_view{"{}"} : result_json);
  w.EndObject();
  return w.Finish();
}

McpResult<std::string> EncodeMcpErrorResponse(McpIdKind id_kind,
                                              std::string_view id, int code,
                                              std::string_view message) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  WriteRpcId(w, id_kind, id);
  w.BeginObject("error");
  w.Field("code", code);
  w.Field("message", message);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

McpResult<McpIncoming> DecodeMcpFrame(std::string_view line) {
  auto doc = ParseObjectDoc(line, "malformed JSON-RPC frame");
  if (!doc.has_value()) {
    return std::unexpected(std::move(doc.error()));
  }
  const View root = doc->Root();
  if (root.GetString("jsonrpc") != std::optional<std::string_view>{"2.0"}) {
    return std::unexpected(
        ProtocolError("frame is missing \"jsonrpc\":\"2.0\""));
  }

  McpIncoming frame{};
  const View id_v = root.Find("id");
  if (id_v) {
    if (id_v.IsNull()) {
      frame.id_is_null = true;
    } else if (const auto s = id_v.AsString()) {
      frame.id_kind = McpIdKind::kString;
      frame.id.assign(*s);
    } else if (const auto num =
                   StrictInt64(id_v, std::numeric_limits<std::int64_t>::min(),
                               std::numeric_limits<std::int64_t>::max())) {
      frame.id_kind = McpIdKind::kNumber;
      frame.id = std::to_string(*num);
    } else {
      return std::unexpected(
          ProtocolError("frame \"id\" must be a string, number, or null"));
    }
  }

  const View res_v = root.Find("result");
  const View err_v = root.Find("error");
  if (const View m_v = root.Find("method")) {
    const auto method = m_v.AsString();
    if (!method.has_value()) {
      return std::unexpected(
          ProtocolError("frame \"method\" must be a string"));
    }
    if (method->empty()) {
      return std::unexpected(
          ProtocolError("frame \"method\" must be non-empty"));
    }
    if (res_v || err_v) {
      return std::unexpected(
          ProtocolError("frame mixes \"method\" with a response payload"));
    }
    frame.method.assign(*method);
    if (const View p_v = root.Find("params")) {
      if (!p_v.IsObject()) {
        return std::unexpected(ProtocolError(
            "MCP request or notification params must be an object"));
      }
      frame.params_json = p_v.AsRawJson();
    }
    frame.kind = (frame.id_kind == McpIdKind::kNone && !frame.id_is_null)
                     ? McpIncoming::Kind::kNotification
                     : McpIncoming::Kind::kRequest;
    if (frame.kind == McpIncoming::Kind::kRequest && frame.id_is_null) {
      return std::unexpected(
          ProtocolError("frame request \"id\" must not be null"));
    }
    return frame;
  }

  if (!id_v) {
    return std::unexpected(ProtocolError("response frame is missing \"id\""));
  }
  if (res_v && err_v) {
    return std::unexpected(
        ProtocolError("frame carries both \"result\" and \"error\""));
  }
  if (!res_v && !err_v) {
    return std::unexpected(
        ProtocolError("frame is neither a request nor a valid response"));
  }
  frame.kind = McpIncoming::Kind::kResponse;
  if (res_v) {
    frame.result_json = res_v.AsRawJson();
  } else {
    if (!err_v.IsObject()) {
      return std::unexpected(
          ProtocolError("frame \"error\" must be an object"));
    }
    const auto code =
        StrictInt64(err_v.Find("code"), std::numeric_limits<int>::min(),
                    std::numeric_limits<int>::max());
    const auto msg = err_v.GetString("message");
    if (!code.has_value() || !msg.has_value()) {
      return std::unexpected(
          ProtocolError("frame \"error\" must carry integer code and string "
                        "message"));
    }
    frame.has_error = true;
    frame.error_code = *code;
    frame.error_message.assign(*msg);
    if (const View d_v = err_v.Find("data"); d_v && !d_v.IsNull()) {
      frame.error_data_json = d_v.AsRawJson();
    }
  }
  return frame;
}

std::string FormatMcpLogNotification(std::string_view server_name,
                                     std::string_view params_json) {
  std::string level = "info";
  std::string logger;
  std::string data_text;
  if (!params_json.empty()) {
    if (auto doc = pike::json::ParseDoc(pike::TrimAscii(params_json));
        doc.has_value() && doc->Root().IsObject()) {
      const View root = doc->Root();
      if (const auto lvl = root.GetString("level");
          lvl.has_value() && !lvl->empty()) {
        level.assign(*lvl);
      }
      if (const auto log = root.GetString("logger");
          log.has_value() && !log->empty()) {
        logger.assign(*log);
      }
      if (const View data = root.Find("data"); data && !data.IsNull()) {
        if (const auto s = data.AsString()) {
          data_text.assign(*s);
        } else {
          data_text = data.AsRawJson();
        }
      }
    } else {
      data_text = std::string{pike::TrimAscii(params_json)};
    }
  }
  if (data_text.empty() && logger.empty()) {
    return {};
  }
  std::string out = "[mcp:" + std::string{server_name} + "] [" + level + "]";
  if (!logger.empty()) {
    out += " " + logger + ":";
  }
  if (!data_text.empty()) {
    out += " " + data_text;
  }
  return out;
}

// ---- McpPeer ---------------------------------------------------------------

McpPeer::McpPeer(std::string server_name, McpViolationPolicy policy)
    : server_name_(std::move(server_name)), policy_(policy) {}

void McpPeer::Reset(std::string server_name, McpViolationPolicy policy) {
  server_name_ = std::move(server_name);
  policy_ = policy;
  info_ = {};
  tools_.clear();
  next_id_ = 1;
  running_ = false;
  ended_ = false;
  terminal_error_.reset();
}

void McpPeer::Fail(McpProtocolError error) {
  if (!terminal_error_.has_value()) {
    terminal_error_ = std::move(error);
  }
  running_ = false;
  ended_ = true;
}

void McpPeer::HandleServerNotification(const McpIncoming& frame) {
  auto handler = notification_handler_;
  if (handler) {
    handler(frame);
  }
}

McpProtocolError McpPeer::Error(McpErrorKind kind, std::string message) const {
  return {.kind = kind, .message = std::move(message), .server = server_name_};
}

McpProtocolError McpPeer::Attribute(McpProtocolError error) const {
  if (error.server.empty()) {
    error.server = server_name_;
  }
  return error;
}

McpProtocolError McpPeer::RejectIncoming(McpProtocolError error) {
  error = Attribute(std::move(error));
  if (policy_ == McpViolationPolicy::kEnd) {
    Fail(error);
  }
  return error;
}

McpResult<McpIncoming> McpPeer::MatchResponse(std::int64_t pending_id,
                                              McpIncoming frame) {
  if (frame.id_kind == McpIdKind::kNone) {
    return std::unexpected(RejectIncoming(
        Error(McpErrorKind::kProtocolError,
              "response has a null id, so it names no pending request")));
  }
  const std::string expected_id = std::to_string(pending_id);
  if (frame.id != expected_id) {
    return std::unexpected(RejectIncoming(Error(
        McpErrorKind::kProtocolError,
        "response id '" + frame.id +
            "' does not match the pending request id '" + expected_id + "'")));
  }
  if (frame.has_error) {
    McpProtocolError err =
        Error(McpErrorKind::kRemoteError, std::move(frame.error_message));
    err.json_rpc_code = frame.error_code;
    err.json_rpc_data = std::move(frame.error_data_json);
    return std::unexpected(std::move(err));
  }
  return frame;
}

pike::AsyncOp McpPeer::StartRequest(
    std::string_view method, std::string_view params, McpRequestKind kind,
    std::chrono::milliseconds timeout, const McpExchange& exchange,
    McpExchangeCallback on_complete, std::string_view tool_call_id) {
  auto fail = [&](McpProtocolError err) -> pike::AsyncOp {
    if (on_complete) {
      on_complete(std::unexpected(std::move(err)));
    }
    return {};
  };
  if (ended_) {
    return fail(terminal_error_.value_or(
        Error(McpErrorKind::kTransportClosed, "client already failed")));
  }
  if (!running_ && kind != McpRequestKind::kInitialize &&
      kind != McpRequestKind::kDiscover) {
    return fail(Error(McpErrorKind::kTransportClosed, "server is not running"));
  }
  const std::int64_t id = next_id_++;
  auto frame = EncodeJsonRpcOutbound(id, method, params, "request");
  if (!frame.has_value()) {
    return fail(Attribute(std::move(frame.error())));
  }
  return exchange(id, kind, method, *frame, timeout, tool_call_id,
                  [this, cb = std::move(on_complete)](
                      McpResult<McpIncoming> reply) mutable {
                    if (!cb) return;
                    if (!reply.has_value()) {
                      cb(std::unexpected(Attribute(std::move(reply.error()))));
                    } else {
                      cb(std::move(reply));
                    }
                  });
}

pike::AsyncOp McpPeer::HandleServerRequest(
    McpIncoming frame, std::string tool_call_id,
    std::move_only_function<void(McpResult<std::string>)> send_reply) {
  auto reply_error = [&](int code, std::string_view message) -> pike::AsyncOp {
    if (send_reply) {
      send_reply(
          EncodeMcpErrorResponse(frame.id_kind, frame.id, code, message));
    }
    return {};
  };
  if (frame.method == "ping") {
    if (send_reply) {
      send_reply(EncodeMcpResultResponse(frame.id_kind, frame.id, "{}"));
    }
    return {};
  }
  if (frame.method == "roots/list") {
    if (roots_.empty()) {
      return reply_error(
          kMcpMethodNotFound,
          "method '" + frame.method + "' is not supported by this client");
    }
    pike::json::Writer w;
    w.BeginObject();
    w.BeginArray("roots");
    for (const McpRoot& root : roots_) {
      w.BeginObject();
      w.Field("uri", root.uri);
      if (!root.name.empty()) {
        w.Field("name", root.name);
      }
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    if (send_reply) {
      send_reply(EncodeMcpResultResponse(frame.id_kind, frame.id, w.Finish()));
    }
    return {};
  }
  McpElicitationHandler handler = elicitation_handler_;
  if (frame.method != "elicitation/create" || !handler) {
    return reply_error(
        kMcpMethodNotFound,
        "method '" + frame.method + "' is not supported by this client");
  }
  auto parsed = ParseElicitationCreateParams(
      server_name_, std::move(tool_call_id), frame.params_json);
  if (!parsed.has_value()) {
    return reply_error(kMcpInvalidParams, parsed.error().message);
  }
  const std::string schema = parsed->requested_schema_json;
  return handler(
      std::move(*parsed),
      [id_kind = frame.id_kind, id = std::move(frame.id), schema,
       cb = std::move(send_reply)](Result<McpElicitationResponse> res) mutable {
        if (!cb) return;
        if (!res.has_value()) {
          if (res.error().code == ErrorCode::kCancelled) {
            cb(EncodeMcpElicitationResult(
                id_kind, id,
                McpElicitationResponse{.action =
                                           McpElicitationAction::kCancel}));
            return;
          }
          cb(EncodeMcpErrorResponse(id_kind, id, kMcpInternalError,
                                    res.error().message));
          return;
        }
        auto encoded = EncodeMcpElicitationResult(id_kind, id, *res, schema);
        if (!encoded.has_value()) {
          cb(EncodeMcpErrorResponse(id_kind, id, kMcpInternalError,
                                    encoded.error().message));
          return;
        }
        cb(std::move(*encoded));
      });
}

pike::Task<McpResult<void>> McpPeer::InitializeHandshake(
    pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
    std::chrono::milliseconds initialize_timeout) {
  McpPeer* self = peer.Get();
  if (self == nullptr) co_return std::unexpected(AbortedPeerError());
  const std::string init_params = EncodeMcpInitializeParams(
      self->SupportsRoots(), self->SupportsElicitation());
  auto reply = co_await pike::AwaitAsyncOp<McpResult<McpIncoming>>(
      [self, &exchange, initialize_timeout,
       &init_params](McpExchangeCallback cb) {
        return self->StartRequest("initialize", init_params,
                                  McpRequestKind::kInitialize,
                                  initialize_timeout, exchange, std::move(cb));
      });
  self = peer.Get();
  if (self == nullptr) co_return std::unexpected(AbortedPeerError());
  if (!reply.has_value()) co_return std::unexpected(std::move(reply.error()));
  auto parsed = ParseInitializeResult(reply->result_json);
  if (!parsed.has_value()) {
    co_return std::unexpected(self->Attribute(std::move(parsed.error())));
  }
  self->info_ = std::move(*parsed);
  auto notif = EncodeJsonRpcOutbound(std::nullopt, "notifications/initialized",
                                     {}, "notification");
  if (!notif.has_value()) {
    co_return std::unexpected(self->Attribute(std::move(notif.error())));
  }
  auto sent = co_await pike::AwaitAsyncOp<McpResult<void>>(
      [&notify, frame = *notif](McpNotifyCallback cb) {
        return notify(frame, std::move(cb));
      });
  self = peer.Get();
  if (self == nullptr) co_return std::unexpected(AbortedPeerError());
  if (!sent.has_value()) {
    co_return std::unexpected(self->Attribute(std::move(sent.error())));
  }
  co_return McpResult<void>{};
}

pike::Task<McpResult<std::vector<McpToolDescriptor>>> McpPeer::DiscoverTools(
    pike::WeakHandle<McpPeer> peer, McpExchange exchange,
    std::chrono::milliseconds request_timeout) {
  std::vector<McpToolDescriptor> discovered;
  std::string cursor;
  for (std::size_t page = 0;; ++page) {
    McpPeer* self = peer.Get();
    if (self == nullptr) co_return std::unexpected(AbortedPeerError());
    if (page >= 64) {
      co_return std::unexpected(
          self->Error(McpErrorKind::kProtocolError,
                      "tools/list pagination exceeded 64 pages"));
    }
    auto reply = co_await pike::AwaitAsyncOp<McpResult<McpIncoming>>(
        [self, &exchange, request_timeout,
         params = EncodeCursorParams(cursor)](McpExchangeCallback cb) {
          return self->StartRequest("tools/list", params,
                                    McpRequestKind::kDiscover, request_timeout,
                                    exchange, std::move(cb));
        });
    self = peer.Get();
    if (self == nullptr) co_return std::unexpected(AbortedPeerError());
    if (!reply.has_value()) co_return std::unexpected(std::move(reply.error()));
    auto parsed = ParseToolsListResult(reply->result_json);
    if (!parsed.has_value()) {
      co_return std::unexpected(self->Attribute(std::move(parsed.error())));
    }
    for (McpToolDescriptor& tool : parsed->tools) {
      if (std::ranges::none_of(discovered, [&](const McpToolDescriptor& e) {
            return e.name == tool.name;
          })) {
        discovered.push_back(std::move(tool));
      }
    }
    if (parsed->next_cursor.empty()) co_return std::move(discovered);
    cursor = std::move(parsed->next_cursor);
  }
}

pike::Task<McpResult<void>> McpPeer::InitializeAndDiscover(
    pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
    std::chrono::milliseconds initialize_timeout,
    std::chrono::milliseconds request_timeout) {
  auto hs = co_await InitializeHandshake(peer, exchange, std::move(notify),
                                         initialize_timeout);
  if (!hs.has_value()) co_return std::unexpected(std::move(hs.error()));
  McpPeer* self = peer.Get();
  if (self == nullptr) co_return std::unexpected(AbortedPeerError());
  auto tools =
      co_await DiscoverTools(peer, std::move(exchange), request_timeout);
  self = peer.Get();
  if (self == nullptr) co_return std::unexpected(AbortedPeerError());
  if (!tools.has_value()) co_return std::unexpected(std::move(tools.error()));
  self->tools_ = std::move(*tools);
  self->MarkRunning();
  co_return McpResult<void>{};
}

template <typename T, typename ParseFn>
pike::AsyncOp McpToolSource::StartParsedOp(
    std::string_view method, std::string_view params, ParseFn&& parse,
    std::move_only_function<void(McpResult<T>)> on_complete,
    std::string_view tool_call_id) {
  const pike::OpId op = loop_.CreateOp();
  const McpExchange exchange = MakeExchange();
  pike::EventLoop& lp = loop_;
  pike::AsyncOp inner = peer_.StartRequest(
      method, params,
      method == "tools/call" ? McpRequestKind::kToolCall
                             : McpRequestKind::kNormal,
      request_timeout_, exchange,
      [this, &lp, op, parse = std::forward<ParseFn>(parse),
       cb = std::move(on_complete)](McpResult<McpIncoming> reply) mutable {
        if (cb) {
          if (!reply.has_value()) {
            cb(std::unexpected(std::move(reply.error())));
          } else if (auto parsed = parse(reply->result_json);
                     !parsed.has_value()) {
            cb(std::unexpected(peer_.Attribute(std::move(parsed.error()))));
          } else {
            cb(std::move(*parsed));
          }
        }
        lp.Complete(op);
      },
      tool_call_id);
  return pike::AsyncOp{.op = op, .cancel = std::move(inner.cancel)};
}

pike::AsyncOp McpToolSource::StartCallTool(std::string_view tool_name,
                                           std::string_view arguments_json,
                                           CallToolCallback on_complete,
                                           std::string_view tool_call_id) {
  auto fail = [&](McpProtocolError err) {
    return detail::CompleteNow<McpResult<McpCallResult>>(
        loop_, on_complete, std::unexpected(std::move(err)));
  };
  if (!peer_.Running()) {
    return fail(
        peer_.Error(McpErrorKind::kTransportClosed, "server is not running"));
  }
  if (tool_name.empty()) {
    return fail(peer_.Error(McpErrorKind::kProtocolError,
                            "tool name must be non-empty"));
  }
  const std::string_view raw_args =
      arguments_json.empty() ? std::string_view{"{}"} : arguments_json;
  if (auto doc = ParseObjectDoc(raw_args, "tools/call arguments");
      !doc.has_value()) {
    return fail(peer_.Attribute(std::move(doc.error())));
  }
  pike::json::Writer w;
  w.BeginObject();
  w.Field("name", tool_name);
  w.RawField("arguments", raw_args);
  w.EndObject();
  return StartParsedOp<McpCallResult>(
      "tools/call", w.Finish(), &ParseCallToolResult,
      [cb = std::move(on_complete)](McpResult<McpCallResult> result) mutable {
        if (!result && result.error().kind != McpErrorKind::kRemoteError) {
          result.error().message +=
              ". The MCP tool call may have arrived and taken effect. "
              "A new authorized call is required to try again.";
        }
        if (cb) cb(std::move(result));
      },
      tool_call_id);
}

pike::AsyncOp McpToolSource::StartListResources(
    std::string_view cursor, ListResourcesCallback on_complete) {
  return StartParsedOp<McpResourcesPage>(
      "resources/list", EncodeCursorParams(cursor), &ParseResourcesListResult,
      std::move(on_complete));
}

pike::AsyncOp McpToolSource::StartListResourceTemplates(
    std::string_view cursor, ListResourceTemplatesCallback on_complete) {
  return StartParsedOp<McpResourceTemplatesPage>(
      "resources/templates/list", EncodeCursorParams(cursor),
      &ParseResourceTemplatesListResult, std::move(on_complete));
}

pike::AsyncOp McpToolSource::StartReadResource(
    std::string_view uri, ReadResourceCallback on_complete) {
  if (uri.empty()) {
    return detail::CompleteNow<McpResult<McpReadResourceResult>>(
        loop_, on_complete,
        std::unexpected(peer_.Error(McpErrorKind::kProtocolError,
                                    "resource uri must be non-empty")));
  }
  return StartParsedOp<McpReadResourceResult>(
      "resources/read", EncodeSingleStringField("uri", uri),
      &ParseReadResourceResult, std::move(on_complete));
}

pike::AsyncOp McpToolSource::StartRefreshTools(
    RefreshToolsCallback on_complete) {
  if (!peer_.Running()) {
    return detail::CompleteNow<McpResult<void>>(
        loop_, on_complete,
        std::unexpected(peer_.Error(McpErrorKind::kTransportClosed,
                                    "server is not running")));
  }
  const auto weak = peer_.Weak();
  auto run =
      [](pike::WeakHandle<McpPeer> peer, McpExchange exchange,
         std::chrono::milliseconds timeout) -> pike::Task<McpResult<void>> {
    auto tools =
        co_await McpPeer::DiscoverTools(peer, std::move(exchange), timeout);
    McpPeer* self = peer.Get();
    if (self == nullptr || !self->Running()) {
      co_return std::unexpected(AbortedPeerError());
    }
    if (!tools.has_value()) co_return std::unexpected(std::move(tools.error()));
    self->SetTools(std::move(*tools));
    co_return McpResult<void>{};
  };
  return detail::LaunchCancelableTask<McpResult<void>>(
      loop_, run(weak, MakeExchange(), request_timeout_),
      std::move(on_complete), [weak]() -> McpResult<void> {
        if (McpPeer* self = weak.Get()) {
          return std::unexpected(
              self->Error(McpErrorKind::kCancelled, "Operation aborted"));
        }
        return std::unexpected(AbortedPeerError());
      });
}

}  // namespace pike::tools
