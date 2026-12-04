#include "McpPeer.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::tools::mcp_proto_wire {

struct FrameIdState {
  bool present{false};
  bool is_null{false};
  McpIdKind kind{McpIdKind::kNone};
  std::string value{};
};

struct ServerInfoPair {
  std::string name{};
  std::string version{};
};

}  // namespace pike::tools::mcp_proto_wire

namespace pike::json {

using pike::tools::McpResourceDescriptor;
using pike::tools::McpResourceTemplateDescriptor;
using pike::tools::McpToolDescriptor;
using pike::tools::McpToolsPage;

template <>
struct JsonValueCodec<pike::tools::mcp_proto_wire::FrameIdState> {
  static Status Decode(View, pike::tools::mcp_proto_wire::FrameIdState&) {
    return Ok();
  }
  static void Encode(Writer& w,
                     const pike::tools::mcp_proto_wire::FrameIdState&) {
    w.NullElem();
  }
};

template <>
struct JsonValueCodec<pike::tools::mcp_proto_wire::ServerInfoPair> {
  static Status Decode(View val,
                       pike::tools::mcp_proto_wire::ServerInfoPair& out) {
    if (!val.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument, "serverInfo must be an object");
    }
    const View nv = val.Find("name");
    const View vv = val.Find("version");
    if ((!nv || nv.IsNull() || nv.IsString()) &&
        (!vv || vv.IsNull() || vv.IsString())) {
      if (const auto s = nv.AsString(); s.has_value()) out.name = *s;
      if (const auto s = vv.AsString(); s.has_value()) out.version = *s;
    }
    return Ok();
  }
  static void Encode(Writer& w,
                     const pike::tools::mcp_proto_wire::ServerInfoPair&) {
    w.NullElem();
  }
};

template <>
struct JsonStruct<McpToolDescriptor> {
  static Status DecodeInputSchema(View val, std::string& out) {
    if (val.IsNull()) return Ok();
    if (!val.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "tools/list inputSchema must be a JSON object");
    }
    out = val.AsRawJson();
    return Ok();
  }
  static Status DecodeOutputSchema(View val, std::string& out) {
    if (val.IsObject()) out = val.AsRawJson();
    return Ok();
  }
  static constexpr auto Fields() noexcept {
    return std::tuple{
        Field("name", &McpToolDescriptor::name, {.required = true}),
        Field("description", &McpToolDescriptor::description,
              {.nullable = true}),
        Field("inputSchema", &McpToolDescriptor::input_schema_json,
              &DecodeInputSchema),
        Field("outputSchema", &McpToolDescriptor::output_schema_json,
              &DecodeOutputSchema),
    };
  }
};

template <>
struct JsonStruct<McpToolsPage> {
  static constexpr auto Fields() noexcept {
    return std::tuple{
        Field("tools", &McpToolsPage::tools, {.required = true}),
        Field("nextCursor", &McpToolsPage::next_cursor, {.nullable = true}),
    };
  }
};

template <>
struct JsonStruct<McpResourceDescriptor> {
  static Status DecodeSize(View val, std::optional<std::int64_t>& out) {
    if (val.IsNull()) return Ok();
    const auto d = val.AsDouble();
    if (!d.has_value()) {
      return Fail(ErrorCode::kInvalidArgument, "size must be a number");
    }
    out = static_cast<std::int64_t>(*d);
    return Ok();
  }
  static constexpr auto Fields() noexcept {
    return std::tuple{
        Field("uri", &McpResourceDescriptor::uri, {.required = true}),
        Field("name", &McpResourceDescriptor::name, {.nullable = true}),
        Field("title", &McpResourceDescriptor::title, {.nullable = true}),
        Field("description", &McpResourceDescriptor::description,
              {.nullable = true}),
        Field("mimeType", &McpResourceDescriptor::mime_type,
              {.nullable = true}),
        Field("size", &McpResourceDescriptor::size, &DecodeSize),
    };
  }
};

template <>
struct JsonStruct<McpResourceTemplateDescriptor> {
  static constexpr auto Fields() noexcept {
    return std::tuple{
        Field("uriTemplate", &McpResourceTemplateDescriptor::uri_template,
              {.required = true}),
        Field("name", &McpResourceTemplateDescriptor::name, {.nullable = true}),
        Field("title", &McpResourceTemplateDescriptor::title,
              {.nullable = true}),
        Field("description", &McpResourceTemplateDescriptor::description,
              {.nullable = true}),
        Field("mimeType", &McpResourceTemplateDescriptor::mime_type,
              {.nullable = true}),
    };
  }
};

}  // namespace pike::json

namespace pike::tools {
namespace {

using mcp_proto_wire::FrameIdState;
using mcp_proto_wire::ServerInfoPair;
using pike::json::DecodePolicy;
using pike::json::Field;
using pike::json::FromJson;
using pike::json::RawJson;
using pike::json::ToJsonString;
using pike::json::UnknownKeyPolicy;
using pike::json::View;

constexpr DecodePolicy kIgnoreUnknown{.unknown_keys =
                                          UnknownKeyPolicy::kIgnore};

McpProtocolError ProtocolError(std::string message) {
  return {.kind = McpErrorKind::kProtocolError, .message = std::move(message)};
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

Status DecodeStrictInt64(View val, std::int64_t& out, std::int64_t min,
                         std::int64_t max) {
  if (!val.IsNumber()) {
    return Fail(ErrorCode::kInvalidArgument, "must be a number");
  }
  if (const auto exact = val.AsInt64(); exact.has_value()) {
    if (*exact < min || *exact > max) {
      return Fail(ErrorCode::kInvalidArgument, "must be an integer in range");
    }
    out = *exact;
    return Ok();
  }
  if (val.IsUint()) {
    return Fail(ErrorCode::kInvalidArgument, "must be an integer in range");
  }
  const double v = val.AsDouble().value_or(0.0);
  if (!std::isfinite(v) || std::trunc(v) != v || v < static_cast<double>(min) ||
      v > static_cast<double>(max) || v >= 9223372036854775808.0) {
    return Fail(ErrorCode::kInvalidArgument, "must be an integer in range");
  }
  out = static_cast<std::int64_t>(v);
  return Ok();
}

bool IsPortableToolName(std::string_view name) noexcept {
  return !name.empty() && name.size() <= 128 &&
         std::ranges::all_of(name, [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
         });
}

// ---- Outbound & Inbound JSON-RPC Wire Structs -------------------------------

struct JsonRpcOutWire {
  std::string_view jsonrpc{"2.0"};
  std::optional<std::int64_t> id{};
  std::string_view method{};
  RawJson params{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("jsonrpc", &JsonRpcOutWire::jsonrpc),
        Field("id", &JsonRpcOutWire::id),
        Field("method", &JsonRpcOutWire::method),
        Field("params", &JsonRpcOutWire::params, {.omit_empty = true}),
    };
  }
};

struct CallToolParamsWire {
  std::string_view name{};
  RawJson arguments{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{Field("name", &CallToolParamsWire::name),
                      Field("arguments", &CallToolParamsWire::arguments)};
  }
};

Status DecodeFrameIdField(View val, FrameIdState& out) {
  out.present = true;
  if (val.IsNull()) {
    out.is_null = true;
    out.kind = McpIdKind::kNone;
    return Ok();
  }
  if (const auto s = val.AsString(); s.has_value()) {
    out.kind = McpIdKind::kString;
    out.value = std::string{*s};
    return Ok();
  }
  std::int64_t num = 0;
  if (val.IsNumber() &&
      DecodeStrictInt64(val, num, std::numeric_limits<std::int64_t>::min(),
                        std::numeric_limits<std::int64_t>::max())
          .has_value()) {
    out.kind = McpIdKind::kNumber;
    out.value = std::to_string(num);
    return Ok();
  }
  return Fail(ErrorCode::kInvalidArgument,
              "frame \"id\" must be a string, number, or null");
}

Status DecodeAnyRaw(View val, std::optional<std::string>& out) {
  out = val.AsRawJson();
  return Ok();
}

Status DecodeNonNullRaw(View val, std::optional<std::string>& out) {
  if (!val.IsNull()) out = val.AsRawJson();
  return Ok();
}

struct IncomingErrorWire {
  std::int64_t code{0};
  std::string message{};
  std::optional<std::string> data{};

  static Status DecodeCode(View val, std::int64_t& out) {
    return val.IsNull()
               ? Fail(ErrorCode::kInvalidArgument, "must not be null")
               : DecodeStrictInt64(val, out, std::numeric_limits<int>::min(),
                                   std::numeric_limits<int>::max());
  }

  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("code", &IncomingErrorWire::code, {.required = true},
              &DecodeCode),
        Field("message", &IncomingErrorWire::message, {.required = true}),
        Field("data", &IncomingErrorWire::data, &DecodeNonNullRaw),
    };
  }
};

struct IncomingFrameWire {
  std::optional<std::string> jsonrpc{};
  FrameIdState id{};
  std::optional<std::string> method{};
  std::optional<std::string> params{};
  std::optional<std::string> result{};
  std::optional<IncomingErrorWire> error{};

  static Status DecodeStrictStr(View val, std::optional<std::string>& out) {
    const auto s = val.AsString();
    if (!s.has_value()) {
      return Fail(ErrorCode::kInvalidArgument, "must be a string");
    }
    out = std::string{*s};
    return Ok();
  }

  static Status DecodeError(View val, std::optional<IncomingErrorWire>& out) {
    IncomingErrorWire err{};
    PIKE_TRY(FromJson(val, err, kIgnoreUnknown));
    out = std::move(err);
    return Ok();
  }

  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("jsonrpc", &IncomingFrameWire::jsonrpc),
        Field("id", &IncomingFrameWire::id, &DecodeFrameIdField),
        Field("method", &IncomingFrameWire::method, &DecodeStrictStr),
        Field("params", &IncomingFrameWire::params, &DecodeAnyRaw),
        Field("result", &IncomingFrameWire::result, &DecodeAnyRaw),
        Field("error", &IncomingFrameWire::error, &DecodeError),
    };
  }
};

struct InitializeResultWire {
  std::optional<std::string> protocol_version{};
  std::string instructions{};
  std::optional<ServerInfoPair> server_info{};
  bool has_resources{false};

  static Status DecodeCaps(View val, bool& out) {
    if (val.IsObject()) {
      const View rv = val.Find("resources");
      out = rv && !rv.IsNull();
    }
    return Ok();
  }

  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("protocolVersion", &InitializeResultWire::protocol_version),
        Field("instructions", &InitializeResultWire::instructions,
              {.nullable = true}),
        Field("serverInfo", &InitializeResultWire::server_info),
        Field("capabilities", &InitializeResultWire::has_resources,
              &DecodeCaps),
    };
  }
};

struct EmbeddedResourceWire {
  std::optional<std::string> text{};
  std::optional<std::string> blob{};
  std::optional<std::string> mime_type{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{Field("text", &EmbeddedResourceWire::text),
                      Field("blob", &EmbeddedResourceWire::blob),
                      Field("mimeType", &EmbeddedResourceWire::mime_type)};
  }
};

struct CallContentBlockWire {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> data{};
  std::optional<std::string> mime_type{};
  std::optional<EmbeddedResourceWire> resource{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("type", &CallContentBlockWire::type, {.required = true}),
        Field("text", &CallContentBlockWire::text),
        Field("data", &CallContentBlockWire::data),
        Field("mimeType", &CallContentBlockWire::mime_type),
        Field("resource", &CallContentBlockWire::resource),
    };
  }
};

struct CallToolResultWire {
  bool is_error{false};
  std::vector<CallContentBlockWire> content{};
  std::optional<std::string> structured_content{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("isError", &CallToolResultWire::is_error, {.nullable = true}),
        Field("content", &CallToolResultWire::content, {.nullable = true}),
        Field("structuredContent", &CallToolResultWire::structured_content,
              &DecodeNonNullRaw),
    };
  }
};

struct ResourceContentWire {
  std::string uri{};
  std::string mime_type{};
  std::optional<std::string> text{};
  std::optional<std::string> blob{};
  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        Field("uri", &ResourceContentWire::uri, {.nullable = true}),
        Field("mimeType", &ResourceContentWire::mime_type, {.nullable = true}),
        Field("text", &ResourceContentWire::text),
        Field("blob", &ResourceContentWire::blob),
    };
  }
};

template <typename ItemT>
McpResult<std::pair<std::vector<ItemT>, std::string>> ParseResourceArray(
    std::string_view result_json, std::string_view what,
    std::string_view array_key, bool allow_cursor) {
  auto doc = ParseObjectDoc(result_json, what);
  if (!doc.has_value()) return std::unexpected(doc.error());
  const View root = doc->Root();

  std::string next_cursor;
  if (allow_cursor) {
    if (const View nc = root.Find("nextCursor"); nc && !nc.IsNull()) {
      const auto s = nc.AsString();
      if (!s.has_value()) {
        return std::unexpected(
            ProtocolError(std::string{what} + ": nextCursor must be a string"));
      }
      next_cursor = std::string{*s};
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
    ItemT item{};
    if (FromJson(it.Value(), item, kIgnoreUnknown).has_value()) {
      items.push_back(std::move(item));
    }
  }
  return std::pair{std::move(items), std::move(next_cursor)};
}

void AppendResultText(McpCallResult& result, std::string text, bool& first) {
  if (!first) result.content_text.push_back('\n');
  result.content_text += text;
  result.content_blocks.push_back(pike::ai::TextBlock{.text = std::move(text)});
  first = false;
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
  return ToJsonString(JsonRpcOutWire{
      .id = id, .method = method, .params = RawJson{std::string{params_json}}});
}

}  // namespace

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

pike::Error McpProtocolError::ToError() const {
  static constexpr std::array<pike::ErrorCode, 7> kCodes{
      pike::ErrorCode::kProtocolError,        // kProtocolError
      pike::ErrorCode::kSubprocessFailed,     // kTransportClosed
      pike::ErrorCode::kTimeout,              // kTimeout
      pike::ErrorCode::kToolExecutionFailed,  // kRemoteError
      pike::ErrorCode::kAuthError,            // kAuthRequired
      pike::ErrorCode::kUpstreamServerError,  // kHttpError
      pike::ErrorCode::kCancelled,            // kCancelled
  };
  const auto idx = static_cast<std::size_t>(kind);
  pike::Error error = pike::MakeError(
      idx < kCodes.size() ? kCodes[idx] : pike::ErrorCode::kProtocolError,
      message);
  if (!server.empty()) error.message = server + ": " + error.message;
  if (kind == McpErrorKind::kRemoteError) {
    error.sys_or_http_code = json_rpc_code;
  } else if (http_status != 0) {
    error.sys_or_http_code = http_status;
  }
  return error;
}

McpResult<void> ValidateMcpArguments(std::string_view arguments_json) {
  auto doc = ParseObjectDoc(arguments_json.empty() ? "{}" : arguments_json,
                            "tools/call arguments");
  if (!doc.has_value()) return std::unexpected(std::move(doc.error()));
  return {};
}

std::string EncodeMcpToolsListParams(std::string_view next_cursor) {
  if (next_cursor.empty()) return {};
  pike::json::Writer w;
  w.BeginObject();
  w.Field("cursor", next_cursor);
  w.EndObject();
  return w.Finish();
}

std::string EncodeMcpReadResourceParams(std::string_view uri) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("uri", uri);
  w.EndObject();
  return w.Finish();
}

McpResult<std::string> EncodeMcpCallToolParams(
    std::string_view tool_name, std::string_view arguments_json) {
  if (auto valid = ValidateMcpArguments(arguments_json); !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return ToJsonString(CallToolParamsWire{
      .name = tool_name,
      .arguments =
          RawJson{std::string{arguments_json.empty() ? "{}" : arguments_json}},
  });
}

McpResult<std::string> EncodeMcpRequest(std::int64_t id,
                                        std::string_view method,
                                        std::string_view params_json) {
  return EncodeJsonRpcOutbound(id, method, params_json, "request");
}

McpResult<std::string> EncodeMcpNotification(std::string_view method,
                                             std::string_view params_json) {
  return EncodeJsonRpcOutbound(std::nullopt, method, params_json,
                               "notification");
}

McpResult<std::string> EncodeMcpErrorResponse(McpIdKind id_kind,
                                              std::string_view id, int code,
                                              std::string_view message) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  if (id_kind == McpIdKind::kString) {
    w.Field("id", id);
  } else if (id_kind == McpIdKind::kNumber) {
    w.RawField("id", id);
  } else {
    w.NullField("id");
  }
  w.BeginObject("error");
  w.Field("code", code);
  w.Field("message", message);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

McpResult<McpIncoming> DecodeMcpFrame(std::string_view line) {
  auto doc = ParseObjectDoc(line, "malformed JSON-RPC frame");
  if (!doc.has_value()) return std::unexpected(std::move(doc.error()));

  IncomingFrameWire wire{};
  if (const Status st = FromJson(doc->Root(), wire, kIgnoreUnknown);
      !st.has_value()) {
    return std::unexpected(ProtocolError(st.error().message));
  }
  if (!wire.jsonrpc.has_value() || *wire.jsonrpc != "2.0") {
    return std::unexpected(
        ProtocolError("frame is missing \"jsonrpc\":\"2.0\""));
  }

  McpIncoming frame{
      .id_kind = wire.id.kind,
      .id = std::move(wire.id.value),
      .id_is_null = wire.id.is_null,
  };
  if (wire.method.has_value()) {
    if (wire.method->empty()) {
      return std::unexpected(
          ProtocolError("frame \"method\" must be non-empty"));
    }
    if (wire.result.has_value() || wire.error.has_value()) {
      return std::unexpected(
          ProtocolError("frame mixes \"method\" with a response payload"));
    }
    frame.method = std::move(*wire.method);
    if (wire.params.has_value()) frame.params_json = std::move(*wire.params);
    frame.kind = frame.id_kind == McpIdKind::kNone && !frame.id_is_null
                     ? McpIncoming::Kind::kNotification
                     : McpIncoming::Kind::kRequest;
    if (frame.kind == McpIncoming::Kind::kRequest && frame.id_is_null) {
      return std::unexpected(
          ProtocolError("frame request \"id\" must not be null"));
    }
    return frame;
  }

  if (!wire.id.present) {
    return std::unexpected(ProtocolError("response frame is missing \"id\""));
  }
  if (wire.result.has_value() && wire.error.has_value()) {
    return std::unexpected(
        ProtocolError("frame carries both \"result\" and \"error\""));
  }
  if (!wire.result.has_value() && !wire.error.has_value()) {
    return std::unexpected(
        ProtocolError("frame is neither a request nor a valid response"));
  }
  frame.kind = McpIncoming::Kind::kResponse;
  if (wire.result.has_value()) {
    frame.result_json = std::move(*wire.result);
  } else if (wire.error.has_value()) {
    frame.has_error = true;
    frame.error_code = wire.error->code;
    frame.error_message = std::move(wire.error->message);
    if (wire.error->data.has_value()) {
      frame.error_data_json = std::move(*wire.error->data);
    }
  }
  return frame;
}

McpResult<McpServerInfo> ParseInitializeResult(std::string_view result_json) {
  auto doc = ParseObjectDoc(result_json, "initialize result");
  if (!doc.has_value()) return std::unexpected(std::move(doc.error()));

  InitializeResultWire wire{};
  if (const Status st = FromJson(doc->Root(), wire, kIgnoreUnknown);
      !st.has_value()) {
    return std::unexpected(ProtocolError(st.error().message));
  }
  if (!wire.protocol_version.has_value()) {
    return std::unexpected(
        ProtocolError("initialize result is missing \"protocolVersion\""));
  }
  constexpr std::array<std::string_view, 4> kSupported = {
      "2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
  if (std::ranges::find(kSupported, *wire.protocol_version) ==
      kSupported.end()) {
    return std::unexpected(
        ProtocolError("server negotiated unsupported protocol version '" +
                      *wire.protocol_version + "'"));
  }
  ServerInfoPair info = std::move(wire.server_info).value_or(ServerInfoPair{});
  return McpServerInfo{
      .name = std::move(info.name),
      .version = std::move(info.version),
      .protocol_version = std::move(*wire.protocol_version),
      .instructions = std::move(wire.instructions),
      .has_resources = wire.has_resources,
  };
}

McpResult<McpToolsPage> ParseToolsListResult(std::string_view result_json) {
  auto doc = ParseObjectDoc(result_json, "tools/list result");
  if (!doc.has_value()) return std::unexpected(std::move(doc.error()));

  McpToolsPage page{};
  if (const Status st = FromJson(doc->Root(), page, kIgnoreUnknown);
      !st.has_value()) {
    return std::unexpected(ProtocolError(st.error().message));
  }
  for (const McpToolDescriptor& tool : page.tools) {
    if (!IsPortableToolName(tool.name)) {
      return std::unexpected(
          ProtocolError("tools/list tool name '" + tool.name +
                        "' is not portable ([A-Za-z0-9_-]{1,128})"));
    }
  }
  return page;
}

McpResult<McpCallResult> ParseCallToolResult(std::string_view result_json) {
  auto doc = ParseObjectDoc(result_json, "tools/call result");
  if (!doc.has_value()) return std::unexpected(std::move(doc.error()));
  const View root = doc->Root();

  CallToolResultWire wire{};
  if (const Status st = FromJson(root, wire, kIgnoreUnknown); !st.has_value()) {
    return std::unexpected(ProtocolError(st.error().message));
  }
  McpCallResult result{
      .is_error = wire.is_error,
      .structured_json = std::move(wire.structured_content).value_or(""),
      .raw_result_json = std::string{result_json},
  };
  bool first = true;
  for (CallContentBlockWire& blk : wire.content) {
    if (blk.type == "text") {
      if (!blk.text.has_value()) {
        return std::unexpected(
            ProtocolError("tools/call text block is missing \"text\""));
      }
      AppendResultText(result, std::move(*blk.text), first);
    } else if (blk.type == "image") {
      if (blk.data.has_value() && blk.mime_type.has_value() &&
          !blk.data->empty() && !blk.mime_type->empty()) {
        result.content_blocks.push_back(
            pike::ai::ImageBlock{.data = std::move(*blk.data),
                                 .mime_type = std::move(*blk.mime_type)});
      }
    } else if (blk.type == "resource" && blk.resource.has_value()) {
      if (blk.resource->text.has_value()) {
        AppendResultText(result, std::move(*blk.resource->text), first);
      } else if (blk.resource->blob.has_value() &&
                 blk.resource->mime_type.has_value() &&
                 blk.resource->mime_type->starts_with("image/")) {
        result.content_blocks.push_back(pike::ai::ImageBlock{
            .data = std::move(*blk.resource->blob),
            .mime_type = std::move(*blk.resource->mime_type)});
      }
    }
  }

  pike::json::Writer stripped;
  stripped.BeginObject();
  for (auto it = root.ObjectIter(); it.Next();) {
    if (it.Key() != "_meta")
      stripped.RawField(it.Key(), it.Value().AsRawJson());
  }
  stripped.EndObject();
  result.result_without_meta_json = stripped.Finish();
  return result;
}

McpResult<McpResourcesPage> ParseResourcesListResult(
    std::string_view result_json) {
  auto parsed = ParseResourceArray<McpResourceDescriptor>(
      result_json, "resources/list result", "resources", true);
  if (!parsed.has_value()) return std::unexpected(std::move(parsed.error()));
  return McpResourcesPage{.resources = std::move(parsed->first),
                          .next_cursor = std::move(parsed->second)};
}

McpResult<McpResourceTemplatesPage> ParseResourceTemplatesListResult(
    std::string_view result_json) {
  auto parsed = ParseResourceArray<McpResourceTemplateDescriptor>(
      result_json, "resources/templates/list result", "resourceTemplates",
      true);
  if (!parsed.has_value()) return std::unexpected(std::move(parsed.error()));
  return McpResourceTemplatesPage{.templates = std::move(parsed->first),
                                  .next_cursor = std::move(parsed->second)};
}

McpResult<McpReadResourceResult> ParseReadResourceResult(
    std::string_view result_json) {
  auto parsed = ParseResourceArray<ResourceContentWire>(
      result_json, "resources/read result", "contents", false);
  if (!parsed.has_value()) return std::unexpected(std::move(parsed.error()));
  McpReadResourceResult out;
  out.contents.reserve(parsed->first.size());
  for (ResourceContentWire& w : parsed->first) {
    McpResourceContent item{.uri = std::move(w.uri),
                            .mime_type = std::move(w.mime_type)};
    if (w.text.has_value()) {
      item.text = std::move(*w.text);
    } else if (w.blob.has_value()) {
      item.blob = std::move(*w.blob);
      item.is_blob = true;
    }
    out.contents.push_back(std::move(item));
  }
  return out;
}

}  // namespace pike::tools
