#include "McpProtocol.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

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

McpProtocolError ProtocolError(std::string message) {
  return {.kind = McpErrorKind::kProtocolError, .message = std::move(message)};
}

McpResult<pike::json::Doc> McpProtoParseObjectDoc(std::string_view json,
                                                  std::string_view what) {
  const std::string_view trimmed = pike::TrimAscii(json);
  auto doc = pike::json::ParseDoc(trimmed);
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

McpResult<void> ValidateJsonObject(std::string_view text,
                                   std::string_view what) {
  const std::string_view trimmed = pike::TrimAscii(text);
  auto doc = pike::json::ParseDoc(trimmed);
  if (!doc.has_value()) {
    return std::unexpected(ProtocolError(
        std::string{what} + " is not valid JSON: " + doc.error().message));
  }
  if (!doc->Root().IsObject()) {
    return std::unexpected(ProtocolError(
        std::string{what} + " must be a JSON object: " + std::string{text}));
  }
  return {};
}

McpResult<std::int64_t> ParseStrictInteger(pike::json::View val,
                                           std::string_view what,
                                           std::int64_t min, std::int64_t max) {
  if (!val.IsNumber()) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be a number"));
  }
  if (const auto exact = val.AsInt64(); exact.has_value()) {
    if (*exact < min || *exact > max) {
      return std::unexpected(
          ProtocolError(std::string{what} + " must be an integer in range"));
    }
    return *exact;
  }
  if (val.IsUint()) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be an integer in range"));
  }
  const double value = val.AsDouble().value_or(0.0);
  if (!std::isfinite(value) || std::trunc(value) != value ||
      value < static_cast<double>(min) || value > static_cast<double>(max) ||
      value >= 9223372036854775808.0) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be an integer in range"));
  }
  return static_cast<std::int64_t>(value);
}

McpResult<std::string> ParseStrictString(pike::json::View val,
                                         std::string_view what) {
  const auto s = val.AsString();
  if (!s.has_value()) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be a string"));
  }
  return std::string{*s};
}

bool McpProtoReadOptStr(pike::json::View obj, std::string_view key,
                        std::optional<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out = std::string{*s};
  return true;
}

bool IsPortableToolName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 128) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

McpResult<void> ParseFrameId(pike::json::View id, McpIncoming& frame) {
  if (!id) {
    return {};
  }
  if (id.IsNull()) {
    frame.id_is_null = true;
    frame.id_kind = McpIdKind::kNone;
    return {};
  }
  if (const auto s = id.AsString(); s.has_value()) {
    frame.id_kind = McpIdKind::kString;
    frame.id = std::string{*s};
    return {};
  }
  if (id.IsNumber()) {
    if (auto num = ParseStrictInteger(id, "id",
                                      std::numeric_limits<std::int64_t>::min(),
                                      std::numeric_limits<std::int64_t>::max());
        num.has_value()) {
      frame.id_kind = McpIdKind::kNumber;
      frame.id = std::to_string(*num);
      return {};
    }
  }
  return std::unexpected(
      ProtocolError("frame \"id\" must be a string, number, or null"));
}

McpResult<void> DecodeErrorObject(pike::json::View err_v, McpIncoming& frame) {
  if (!err_v.IsObject()) {
    return std::unexpected(ProtocolError("\"error\" must be a JSON object"));
  }
  const pike::json::View code_v = err_v.Find("code");
  if (!code_v || code_v.IsNull()) {
    return std::unexpected(ProtocolError("\"error\" is missing \"code\""));
  }
  auto parsed_code =
      ParseStrictInteger(code_v, "error.code", std::numeric_limits<int>::min(),
                         std::numeric_limits<int>::max());
  if (!parsed_code.has_value()) {
    return std::unexpected(parsed_code.error());
  }
  const pike::json::View msg_v = err_v.Find("message");
  if (!msg_v || msg_v.IsNull()) {
    return std::unexpected(ProtocolError("\"error\" is missing \"message\""));
  }
  const auto msg = msg_v.AsString();
  if (!msg.has_value()) {
    return std::unexpected(ProtocolError("\"error\" must be a JSON object"));
  }
  frame.has_error = true;
  frame.error_code = *parsed_code;
  frame.error_message = std::string{*msg};
  if (const pike::json::View data_v = err_v.Find("data");
      data_v && !data_v.IsNull()) {
    frame.error_data_json = data_v.AsRawJson();
  }
  return {};
}

void AppendResultText(McpCallResult& result, std::string text, bool& first) {
  if (!first) {
    result.content_text.push_back('\n');
  }
  result.content_text += text;
  result.content_blocks.push_back(pike::ai::TextBlock{.text = std::move(text)});
  first = false;
}

McpResult<void> ParseCallContentBlock(pike::json::View blk,
                                      McpCallResult& result, bool& first) {
  if (!blk.IsObject()) {
    return std::unexpected(
        ProtocolError("tools/call content block must be an object"));
  }
  const auto block_type = blk.GetString("type");
  if (!block_type.has_value()) {
    return std::unexpected(
        ProtocolError("tools/call content block is missing \"type\""));
  }
  std::optional<std::string> data;
  std::optional<std::string> mime_type;
  if (!McpProtoReadOptStr(blk, "data", data) ||
      !McpProtoReadOptStr(blk, "mimeType", mime_type)) {
    return std::unexpected(
        ProtocolError("tools/call content block is missing \"type\""));
  }
  const pike::json::View res_v = blk.Find("resource");
  std::optional<std::string> res_text;
  std::optional<std::string> res_blob;
  std::optional<std::string> res_mime;
  bool has_resource = false;
  if (res_v && !res_v.IsNull()) {
    if (!res_v.IsObject() || !McpProtoReadOptStr(res_v, "text", res_text) ||
        !McpProtoReadOptStr(res_v, "blob", res_blob) ||
        !McpProtoReadOptStr(res_v, "mimeType", res_mime)) {
      return std::unexpected(
          ProtocolError("tools/call content block is missing \"type\""));
    }
    has_resource = true;
  }

  if (*block_type == "text") {
    const pike::json::View text_v = blk.Find("text");
    if (!text_v || text_v.IsNull()) {
      return std::unexpected(
          ProtocolError("tools/call text block is missing \"text\""));
    }
    auto text = ParseStrictString(text_v, "tools/call text");
    if (!text.has_value()) {
      return std::unexpected(text.error());
    }
    AppendResultText(result, std::move(*text), first);
  } else if (*block_type == "image") {
    if (data.has_value() && mime_type.has_value() && !data->empty() &&
        !mime_type->empty()) {
      result.content_blocks.push_back(pike::ai::ImageBlock{
          .data = std::move(*data),
          .mime_type = std::move(*mime_type),
      });
    }
  } else if (*block_type == "resource" && has_resource) {
    if (res_text.has_value()) {
      AppendResultText(result, std::move(*res_text), first);
    } else if (res_blob.has_value() && res_mime.has_value() &&
               res_mime->starts_with("image/")) {
      result.content_blocks.push_back(pike::ai::ImageBlock{
          .data = std::move(*res_blob), .mime_type = std::move(*res_mime)});
    }
  }
  return {};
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
  pike::ErrorCode code = pike::ErrorCode::kProtocolError;
  switch (kind) {
    case McpErrorKind::kProtocolError:
      code = pike::ErrorCode::kProtocolError;
      break;
    case McpErrorKind::kTransportClosed:
      code = pike::ErrorCode::kSubprocessFailed;
      break;
    case McpErrorKind::kTimeout:
      code = pike::ErrorCode::kTimeout;
      break;
    case McpErrorKind::kRemoteError:
      code = pike::ErrorCode::kToolExecutionFailed;
      break;
    case McpErrorKind::kAuthRequired:
      code = pike::ErrorCode::kAuthError;
      break;
    case McpErrorKind::kHttpError:
      code = pike::ErrorCode::kUpstreamServerError;
      break;
    case McpErrorKind::kCancelled:
      code = pike::ErrorCode::kCancelled;
      break;
  }
  pike::Error error = pike::MakeError(code, message);
  if (!server.empty()) {
    error.message = server + ": " + error.message;
  }
  if (kind == McpErrorKind::kRemoteError) {
    error.sys_or_http_code = json_rpc_code;
  } else if (http_status != 0) {
    error.sys_or_http_code = http_status;
  }
  return error;
}

bool IsFatalMcpError(McpErrorKind kind) noexcept {
  return kind == McpErrorKind::kProtocolError ||
         kind == McpErrorKind::kTransportClosed;
}

std::string EncodeMcpToolsListParams(std::string_view next_cursor) {
  if (next_cursor.empty()) {
    return {};
  }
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
  pike::json::Writer w;
  w.BeginObject();
  w.Field("name", tool_name);
  w.RawField("arguments",
             arguments_json.empty() ? std::string_view{"{}"} : arguments_json);
  w.EndObject();
  return w.Finish();
}

McpResult<std::string> EncodeMcpRequest(std::int64_t id,
                                        std::string_view method,
                                        std::string_view params_json) {
  if (method.empty()) {
    return std::unexpected(ProtocolError("request method must be non-empty"));
  }
  if (!params_json.empty()) {
    if (auto valid = ValidateJsonObject(params_json, "params");
        !valid.has_value()) {
      return std::unexpected(valid.error());
    }
  }
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  w.Field("id", id);
  w.Field("method", method);
  if (!params_json.empty()) {
    w.RawField("params", params_json);
  }
  w.EndObject();
  return w.Finish();
}

McpResult<std::string> EncodeMcpNotification(std::string_view method,
                                             std::string_view params_json) {
  if (method.empty()) {
    return std::unexpected(
        ProtocolError("notification method must be non-empty"));
  }
  if (!params_json.empty()) {
    if (auto valid = ValidateJsonObject(params_json, "params");
        !valid.has_value()) {
      return std::unexpected(valid.error());
    }
  }
  pike::json::Writer w;
  w.BeginObject();
  w.Field("jsonrpc", "2.0");
  w.Field("method", method);
  if (!params_json.empty()) {
    w.RawField("params", params_json);
  }
  w.EndObject();
  return w.Finish();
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
  const std::string_view trimmed = pike::TrimAscii(line);
  auto doc = pike::json::ParseDoc(trimmed);
  if (!doc.has_value()) {
    return std::unexpected(ProtocolError(
        std::string{"malformed JSON-RPC frame: "} + doc.error().message));
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return std::unexpected(
        ProtocolError("malformed JSON-RPC frame: top level must be an object"));
  }

  const auto version = root.GetString("jsonrpc");
  if (!version.has_value() || *version != "2.0") {
    return std::unexpected(
        ProtocolError("frame is missing \"jsonrpc\":\"2.0\""));
  }

  McpIncoming frame;
  const pike::json::View id_v = root.Find("id");
  if (auto parsed_id = ParseFrameId(id_v, frame); !parsed_id.has_value()) {
    return std::unexpected(parsed_id.error());
  }

  const pike::json::View result_v = root.Find("result");
  const pike::json::View error_v = root.Find("error");
  if (const pike::json::View method_v = root.Find("method"); method_v) {
    auto method = ParseStrictString(method_v, "method");
    if (!method.has_value()) {
      return std::unexpected(method.error());
    }
    if (method->empty()) {
      return std::unexpected(
          ProtocolError("frame \"method\" must be non-empty"));
    }
    if (result_v || error_v) {
      return std::unexpected(
          ProtocolError("frame mixes \"method\" with a response payload"));
    }
    frame.method = std::move(*method);
    if (const pike::json::View params_v = root.Find("params"); params_v) {
      frame.params_json = params_v.AsRawJson();
    }
    frame.kind = frame.id_kind == McpIdKind::kNone && !frame.id_is_null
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
  if (result_v && error_v) {
    return std::unexpected(
        ProtocolError("frame carries both \"result\" and \"error\""));
  }
  if (!result_v && !error_v) {
    return std::unexpected(
        ProtocolError("frame is neither a request nor a valid response"));
  }
  frame.kind = McpIncoming::Kind::kResponse;
  if (result_v) {
    frame.result_json = result_v.AsRawJson();
  } else if (auto err = DecodeErrorObject(error_v, frame); !err.has_value()) {
    return std::unexpected(err.error());
  }
  return frame;
}

McpFrameDecoder::McpFrameDecoder(std::size_t max_frame_bytes)
    : max_frame_bytes_(max_frame_bytes == 0 ? kDefaultMaxFrameBytes
                                            : max_frame_bytes) {}

McpResult<void> McpFrameDecoder::Feed(std::string_view bytes,
                                      const FrameCallback& on_frame) {
  buffer_.append(bytes);
  std::size_t start = 0;
  while (true) {
    const std::size_t newline = buffer_.find('\n', start);
    if (newline == std::string::npos) {
      break;
    }
    std::size_t end = newline;
    if (end > start && buffer_[end - 1] == '\r') {
      --end;
    }
    if (end > start) {
      auto frame =
          DecodeMcpFrame(std::string_view{buffer_}.substr(start, end - start));
      if (!frame.has_value()) {
        buffer_.erase(0, newline + 1);
        return std::unexpected(frame.error());
      }
      on_frame(std::move(*frame));
    }
    start = newline + 1;
  }
  if (start > 0) {
    buffer_.erase(0, start);
  }
  if (buffer_.size() > max_frame_bytes_) {
    buffer_.clear();
    return std::unexpected(ProtocolError(pike::StrCat(
        {"JSON-RPC frame exceeded ", std::to_string(max_frame_bytes_),
         " bytes without a newline terminator"})));
  }
  return {};
}

McpResult<McpServerInfo> ParseInitializeResult(std::string_view result_json) {
  auto doc = McpProtoParseObjectDoc(result_json, "initialize result");
  if (!doc.has_value()) {
    return std::unexpected(doc.error());
  }
  const pike::json::View root = doc->Root();
  std::optional<std::string> protocol_version;
  if (!McpProtoReadOptStr(root, "protocolVersion", protocol_version)) {
    return std::unexpected(
        ProtocolError("initialize result: protocolVersion must be a string"));
  }
  std::optional<std::string> instructions;
  if (!McpProtoReadOptStr(root, "instructions", instructions)) {
    return std::unexpected(
        ProtocolError("initialize result: instructions must be a string"));
  }
  if (!protocol_version.has_value()) {
    return std::unexpected(
        ProtocolError("initialize result is missing \"protocolVersion\""));
  }
  constexpr std::array<std::string_view, 4> kSupported = {
      "2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
  if (std::find(kSupported.begin(), kSupported.end(), *protocol_version) ==
      kSupported.end()) {
    return std::unexpected(
        ProtocolError("server negotiated unsupported protocol version '" +
                      *protocol_version + "'"));
  }
  McpServerInfo parsed{.protocol_version = std::move(*protocol_version)};
  if (const pike::json::View si_v = root.Find("serverInfo");
      si_v && !si_v.IsNull()) {
    if (!si_v.IsObject()) {
      return std::unexpected(ProtocolError("serverInfo must be an object"));
    }
    std::optional<std::string> info_name;
    std::optional<std::string> info_version;
    if (McpProtoReadOptStr(si_v, "name", info_name) &&
        McpProtoReadOptStr(si_v, "version", info_version)) {
      parsed.name = std::move(info_name).value_or("");
      parsed.version = std::move(info_version).value_or("");
    }
  }
  parsed.instructions = std::move(instructions).value_or("");
  if (const pike::json::View caps_v = root.Find("capabilities");
      caps_v.IsObject()) {
    if (const pike::json::View res_v = caps_v.Find("resources");
        res_v && !res_v.IsNull()) {
      parsed.has_resources = true;
    }
  }
  return parsed;
}

McpResult<void> ValidateMcpArguments(std::string_view arguments_json) {
  return ValidateJsonObject(arguments_json.empty() ? "{}" : arguments_json,
                            "tools/call arguments");
}

McpResult<McpToolsPage> ParseToolsListResult(std::string_view result_json) {
  auto doc = McpProtoParseObjectDoc(result_json, "tools/list result");
  if (!doc.has_value()) {
    return std::unexpected(doc.error());
  }
  const pike::json::View root = doc->Root();
  const pike::json::View tools_v = root.Find("tools");
  if (!tools_v || tools_v.IsNull()) {
    return std::unexpected(
        ProtocolError("tools/list result is missing \"tools\""));
  }
  if (!tools_v.IsArray()) {
    return std::unexpected(
        ProtocolError("tools/list result: tools must be an array"));
  }

  McpToolsPage page;
  page.tools.reserve(tools_v.Size());
  for (auto it = tools_v.ArrayIter(); it.Next();) {
    const pike::json::View entry = it.Value();
    if (!entry.IsObject()) {
      return std::unexpected(
          ProtocolError("tools/list entry must be a JSON object"));
    }
    const pike::json::View name_v = entry.Find("name");
    if (!name_v || name_v.IsNull()) {
      return std::unexpected(
          ProtocolError("tools/list entry is missing \"name\""));
    }
    auto name = ParseStrictString(name_v, "tools/list tool name");
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    if (!IsPortableToolName(*name)) {
      return std::unexpected(
          ProtocolError("tools/list tool name '" + *name +
                        "' is not portable ([A-Za-z0-9_-]{1,128})"));
    }
    McpToolDescriptor desc{.name = std::move(*name)};
    if (const pike::json::View desc_v = entry.Find("description");
        desc_v && !desc_v.IsNull()) {
      auto d = ParseStrictString(desc_v, "tools/list description");
      if (!d.has_value()) {
        return std::unexpected(d.error());
      }
      desc.description = std::move(*d);
    }
    if (const pike::json::View in_v = entry.Find("inputSchema");
        in_v && !in_v.IsNull()) {
      if (!in_v.IsObject()) {
        return std::unexpected(
            ProtocolError("tools/list inputSchema must be a JSON object"));
      }
      desc.input_schema_json = in_v.AsRawJson();
    }
    if (const pike::json::View out_v = entry.Find("outputSchema");
        out_v.IsObject()) {
      desc.output_schema_json = out_v.AsRawJson();
    }
    page.tools.push_back(std::move(desc));
  }

  if (const pike::json::View nc_v = root.Find("nextCursor");
      nc_v && !nc_v.IsNull()) {
    auto cursor = ParseStrictString(nc_v, "tools/list nextCursor");
    if (!cursor.has_value()) {
      return std::unexpected(cursor.error());
    }
    page.next_cursor = std::move(*cursor);
  }
  return page;
}

McpResult<McpCallResult> ParseCallToolResult(std::string_view result_json) {
  auto doc = McpProtoParseObjectDoc(result_json, "tools/call result");
  if (!doc.has_value()) {
    return std::unexpected(doc.error());
  }
  const pike::json::View root = doc->Root();
  const pike::json::View is_err_v = root.Find("isError");
  if (is_err_v && !is_err_v.IsNull() && !is_err_v.IsBool()) {
    return std::unexpected(
        ProtocolError("tools/call result: isError must be a boolean"));
  }
  const pike::json::View content_v = root.Find("content");
  if (content_v && !content_v.IsNull() && !content_v.IsArray()) {
    return std::unexpected(
        ProtocolError("tools/call result: content must be an array"));
  }

  McpCallResult result{.is_error = is_err_v.AsBool().value_or(false),
                       .raw_result_json = std::string{result_json}};
  if (content_v.IsArray()) {
    bool first = true;
    for (auto it = content_v.ArrayIter(); it.Next();) {
      if (auto ok = ParseCallContentBlock(it.Value(), result, first);
          !ok.has_value()) {
        return std::unexpected(ok.error());
      }
    }
  }
  if (const pike::json::View sc_v = root.Find("structuredContent");
      sc_v && !sc_v.IsNull()) {
    result.structured_json = sc_v.AsRawJson();
  }
  pike::json::Writer stripped;
  stripped.BeginObject();
  for (auto it = root.ObjectIter(); it.Next();) {
    if (it.Key() == "_meta") {
      continue;
    }
    stripped.RawField(it.Key(), it.Value().AsRawJson());
  }
  stripped.EndObject();
  result.result_without_meta_json = stripped.Finish();
  return result;
}

McpResult<McpResourcesPage> ParseResourcesListResult(
    std::string_view result_json) {
  auto doc = McpProtoParseObjectDoc(result_json, "resources/list result");
  if (!doc.has_value()) {
    return std::unexpected(doc.error());
  }
  const pike::json::View root = doc->Root();
  std::optional<std::string> next_cursor;
  if (!McpProtoReadOptStr(root, "nextCursor", next_cursor)) {
    return std::unexpected(
        ProtocolError("resources/list result: nextCursor must be a string"));
  }
  const pike::json::View res_v = root.Find("resources");
  if (!res_v || res_v.IsNull()) {
    return std::unexpected(
        ProtocolError("resources/list result is missing \"resources\""));
  }
  if (!res_v.IsArray()) {
    return std::unexpected(
        ProtocolError("resources/list result: resources must be an array"));
  }
  McpResourcesPage page{.next_cursor = std::move(next_cursor).value_or("")};
  for (auto it = res_v.ArrayIter(); it.Next();) {
    const pike::json::View entry = it.Value();
    if (!entry.IsObject()) {
      continue;
    }
    std::optional<std::string> uri;
    std::optional<std::string> name;
    std::optional<std::string> title;
    std::optional<std::string> description;
    std::optional<std::string> mime_type;
    if (!McpProtoReadOptStr(entry, "uri", uri) ||
        !McpProtoReadOptStr(entry, "name", name) ||
        !McpProtoReadOptStr(entry, "title", title) ||
        !McpProtoReadOptStr(entry, "description", description) ||
        !McpProtoReadOptStr(entry, "mimeType", mime_type)) {
      continue;
    }
    std::optional<double> size;
    if (const pike::json::View size_v = entry.Find("size");
        size_v && !size_v.IsNull()) {
      const auto d = size_v.AsDouble();
      if (!d.has_value()) {
        continue;
      }
      size = d;
    }
    if (!uri.has_value()) {
      continue;
    }
    page.resources.push_back({
        .uri = std::move(*uri),
        .name = std::move(name).value_or(""),
        .title = std::move(title).value_or(""),
        .description = std::move(description).value_or(""),
        .mime_type = std::move(mime_type).value_or(""),
        .size =
            size.has_value()
                ? std::optional<std::int64_t>{static_cast<std::int64_t>(*size)}
                : std::nullopt,
    });
  }
  return page;
}

McpResult<McpResourceTemplatesPage> ParseResourceTemplatesListResult(
    std::string_view result_json) {
  auto doc =
      McpProtoParseObjectDoc(result_json, "resources/templates/list result");
  if (!doc.has_value()) {
    return std::unexpected(doc.error());
  }
  const pike::json::View root = doc->Root();
  std::optional<std::string> next_cursor;
  if (!McpProtoReadOptStr(root, "nextCursor", next_cursor)) {
    return std::unexpected(ProtocolError(
        "resources/templates/list result: nextCursor must be a string"));
  }
  const pike::json::View tmpl_v = root.Find("resourceTemplates");
  if (!tmpl_v || tmpl_v.IsNull()) {
    return std::unexpected(ProtocolError(
        "resources/templates/list result is missing \"resourceTemplates\""));
  }
  if (!tmpl_v.IsArray()) {
    return std::unexpected(ProtocolError(
        "resources/templates/list result: resourceTemplates must be an array"));
  }
  McpResourceTemplatesPage page{.next_cursor =
                                    std::move(next_cursor).value_or("")};
  for (auto it = tmpl_v.ArrayIter(); it.Next();) {
    const pike::json::View entry = it.Value();
    if (!entry.IsObject()) {
      continue;
    }
    std::optional<std::string> uri_template;
    std::optional<std::string> name;
    std::optional<std::string> title;
    std::optional<std::string> description;
    std::optional<std::string> mime_type;
    if (!McpProtoReadOptStr(entry, "uriTemplate", uri_template) ||
        !McpProtoReadOptStr(entry, "name", name) ||
        !McpProtoReadOptStr(entry, "title", title) ||
        !McpProtoReadOptStr(entry, "description", description) ||
        !McpProtoReadOptStr(entry, "mimeType", mime_type)) {
      continue;
    }
    if (!uri_template.has_value()) {
      continue;
    }
    page.templates.push_back({
        .uri_template = std::move(*uri_template),
        .name = std::move(name).value_or(""),
        .title = std::move(title).value_or(""),
        .description = std::move(description).value_or(""),
        .mime_type = std::move(mime_type).value_or(""),
    });
  }
  return page;
}

McpResult<McpReadResourceResult> ParseReadResourceResult(
    std::string_view result_json) {
  auto doc = McpProtoParseObjectDoc(result_json, "resources/read result");
  if (!doc.has_value()) {
    return std::unexpected(doc.error());
  }
  const pike::json::View root = doc->Root();
  const pike::json::View contents_v = root.Find("contents");
  if (!contents_v || contents_v.IsNull()) {
    return std::unexpected(
        ProtocolError("resources/read result is missing \"contents\""));
  }
  if (!contents_v.IsArray()) {
    return std::unexpected(
        ProtocolError("resources/read result: contents must be an array"));
  }
  McpReadResourceResult result;
  for (auto it = contents_v.ArrayIter(); it.Next();) {
    const pike::json::View entry = it.Value();
    if (!entry.IsObject()) {
      continue;
    }
    std::optional<std::string> uri;
    std::optional<std::string> mime_type;
    std::optional<std::string> text;
    std::optional<std::string> blob;
    if (!McpProtoReadOptStr(entry, "uri", uri) ||
        !McpProtoReadOptStr(entry, "mimeType", mime_type) ||
        !McpProtoReadOptStr(entry, "text", text) ||
        !McpProtoReadOptStr(entry, "blob", blob)) {
      continue;
    }
    McpResourceContent item{.uri = std::move(uri).value_or(""),
                            .mime_type = std::move(mime_type).value_or("")};
    if (text.has_value()) {
      item.text = std::move(*text);
      item.is_blob = false;
    } else if (blob.has_value()) {
      item.blob = std::move(*blob);
      item.is_blob = true;
    }
    result.contents.push_back(std::move(item));
  }
  return result;
}

}  // namespace pike::tools
