#include "pike/tools/McpProtocol.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <limits>
#include <string>
#include <utility>

namespace pike::tools {
namespace {

constexpr glz::opts kJsonOpts{.error_on_unknown_keys = false};

McpProtocolError ProtocolError(std::string message) {
  return McpProtocolError{.kind = McpErrorKind::kProtocolError,
                          .message = std::move(message)};
}

void AppendEscapedJsonString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      default:
        if (c < 0x20) {
          out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

// Params and result payloads must be JSON objects; empty text means "absent".
McpResult<void> ValidateJsonObject(std::string_view text,
                                   std::string_view what) {
  glz::generic doc{};
  if (const auto ec = glz::read<kJsonOpts>(doc, text); ec) {
    return std::unexpected(
        ProtocolError(std::string{what} +
                      " is not valid JSON: " + glz::format_error(ec, text)));
  }
  if (!doc.is_object()) {
    return std::unexpected(ProtocolError(
        std::string{what} + " must be a JSON object: " + std::string{text}));
  }
  return {};
}

McpResult<std::string> DumpNode(const glz::generic& node,
                                std::string_view what) {
  auto dumped = node.dump();
  if (!dumped) {
    return std::unexpected(
        ProtocolError("failed to re-encode " + std::string{what}));
  }
  return std::move(*dumped);
}

const glz::generic* FindField(const glz::generic& object,
                              std::string_view key) {
  if (!object.is_object()) {
    return nullptr;
  }
  const auto& fields = object.get_object();
  const auto it = fields.find(key);
  return it == fields.end() ? nullptr : &it->second;
}

McpResult<std::int64_t> NodeAsInteger(const glz::generic& node,
                                      std::string_view what, std::int64_t min,
                                      std::int64_t max) {
  if (!node.is_number()) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be a number"));
  }
  const double value = node.get<double>();
  if (!std::isfinite(value) || std::trunc(value) != value ||
      value < static_cast<double>(min) || value > static_cast<double>(max)) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be an integer in range"));
  }
  return static_cast<std::int64_t>(value);
}

McpResult<std::string> NodeAsString(const glz::generic& node,
                                    std::string_view what) {
  if (!node.is_string()) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be a string"));
  }
  return node.get<std::string>();
}

// MCP tool names travel into model-facing tool catalogs, whose portable
// alphabet is [A-Za-z0-9_-].
bool IsPortableToolName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 128) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

std::string AsciiLower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

McpResult<void> ParseFrameId(const glz::generic& doc, McpIncoming& frame) {
  const auto* id = FindField(doc, "id");
  if (id == nullptr) {
    return {};
  }
  if (id->is_null()) {
    frame.id_is_null = true;
    frame.id_kind = McpIdKind::kNone;
    return {};
  }
  if (id->is_string()) {
    frame.id_kind = McpIdKind::kString;
    frame.id = id->get<std::string>();
    return {};
  }
  if (id->is_number()) {
    const auto number =
        NodeAsInteger(*id, "id", std::numeric_limits<std::int64_t>::min(),
                      std::numeric_limits<std::int64_t>::max());
    if (!number.has_value()) {
      return std::unexpected(number.error());
    }
    frame.id_kind = McpIdKind::kNumber;
    frame.id = std::to_string(*number);
    return {};
  }
  return std::unexpected(
      ProtocolError("frame \"id\" must be a string, number, or null"));
}

McpResult<McpIncoming> DecodeMethodFrame(const glz::generic& doc,
                                         const glz::generic& method,
                                         McpIncoming frame) {
  auto text = NodeAsString(method, "method");
  if (!text.has_value()) {
    return std::unexpected(text.error());
  }
  if (text->empty()) {
    return std::unexpected(ProtocolError("frame \"method\" must be non-empty"));
  }
  frame.method = std::move(*text);
  if (const auto* params = FindField(doc, "params")) {
    auto dumped = DumpNode(*params, "params");
    if (!dumped.has_value()) {
      return std::unexpected(dumped.error());
    }
    frame.params_json = std::move(*dumped);
  }
  if (FindField(doc, "result") != nullptr ||
      FindField(doc, "error") != nullptr) {
    return std::unexpected(
        ProtocolError("frame mixes \"method\" with a response payload"));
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

McpResult<void> DecodeErrorObject(const glz::generic& error,
                                  McpIncoming& frame) {
  if (!error.is_object()) {
    return std::unexpected(ProtocolError("\"error\" must be a JSON object"));
  }
  const auto* code = FindField(error, "code");
  if (code == nullptr) {
    return std::unexpected(ProtocolError("\"error\" is missing \"code\""));
  }
  auto parsed_code =
      NodeAsInteger(*code, "error.code", std::numeric_limits<int>::min(),
                    std::numeric_limits<int>::max());
  if (!parsed_code.has_value()) {
    return std::unexpected(parsed_code.error());
  }
  const auto* message = FindField(error, "message");
  if (message == nullptr) {
    return std::unexpected(ProtocolError("\"error\" is missing \"message\""));
  }
  auto parsed_message = NodeAsString(*message, "error.message");
  if (!parsed_message.has_value()) {
    return std::unexpected(parsed_message.error());
  }
  frame.has_error = true;
  frame.error_code = *parsed_code;
  frame.error_message = std::move(*parsed_message);
  if (const auto* data = FindField(error, "data")) {
    auto dumped = DumpNode(*data, "error.data");
    if (!dumped.has_value()) {
      return std::unexpected(dumped.error());
    }
    frame.error_data_json = std::move(*dumped);
  }
  return {};
}

McpResult<McpIncoming> DecodeEnvelope(const glz::generic& doc) {
  McpIncoming frame;

  const auto* jsonrpc = FindField(doc, "jsonrpc");
  if (jsonrpc == nullptr || !jsonrpc->is_string() ||
      jsonrpc->get<std::string>() != "2.0") {
    return std::unexpected(
        ProtocolError("frame is missing \"jsonrpc\":\"2.0\""));
  }

  if (auto parsed_id = ParseFrameId(doc, frame); !parsed_id.has_value()) {
    return std::unexpected(parsed_id.error());
  }

  if (const auto* method = FindField(doc, "method")) {
    return DecodeMethodFrame(doc, *method, std::move(frame));
  }

  // Response: exactly one of a result payload or an error object, and the
  // id member is mandatory (null only when the request id was undetectable).
  if (FindField(doc, "id") == nullptr) {
    return std::unexpected(ProtocolError("response frame is missing \"id\""));
  }
  const auto* result = FindField(doc, "result");
  const auto* error = FindField(doc, "error");
  if (result != nullptr && error != nullptr) {
    return std::unexpected(
        ProtocolError("frame carries both \"result\" and \"error\""));
  }
  if (result == nullptr && error == nullptr) {
    return std::unexpected(
        ProtocolError("frame is neither a request nor a valid response"));
  }
  frame.kind = McpIncoming::Kind::kResponse;
  if (result != nullptr) {
    auto dumped = DumpNode(*result, "result");
    if (!dumped.has_value()) {
      return std::unexpected(dumped.error());
    }
    frame.result_json = std::move(*dumped);
  }
  if (error != nullptr) {
    if (auto decoded = DecodeErrorObject(*error, frame); !decoded.has_value()) {
      return std::unexpected(decoded.error());
    }
  }
  return frame;
}

}  // namespace

bool IsMcpUiResource(std::string_view uri,
                     std::string_view mime_type) noexcept {
  if (uri.size() >= 5) {
    std::string prefix(uri.substr(0, 5));
    for (char& c : prefix) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (prefix == "ui://") {
      return true;
    }
  }
  if (!mime_type.empty()) {
    const std::string lower = AsciiLower(mime_type);
    if (lower.find("profile=mcp-app") != std::string::npos ||
        lower.find("profile=\"mcp-app\"") != std::string::npos) {
      return true;
    }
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
  std::string params = R"({"cursor":)";
  AppendEscapedJsonString(params, next_cursor);
  params.push_back('}');
  return params;
}

std::string EncodeMcpReadResourceParams(std::string_view uri) {
  std::string params = R"({"uri":)";
  AppendEscapedJsonString(params, uri);
  params.push_back('}');
  return params;
}

McpResult<std::string> EncodeMcpCallToolParams(
    std::string_view tool_name, std::string_view arguments_json) {
  auto valid = ValidateMcpArguments(arguments_json);
  if (!valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  std::string params = R"({"name":)";
  AppendEscapedJsonString(params, tool_name);
  params += R"(,"arguments":)";
  params += arguments_json.empty() ? "{}" : arguments_json;
  params.push_back('}');
  return params;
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
  std::string out;
  out.reserve(method.size() + params_json.size() + 48);
  out += R"({"jsonrpc":"2.0","id":)";
  out += std::to_string(id);
  out += R"(,"method":)";
  AppendEscapedJsonString(out, method);
  if (!params_json.empty()) {
    out += R"(,"params":)";
    out += params_json;
  }
  out.push_back('}');
  return out;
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
  std::string out;
  out.reserve(method.size() + params_json.size() + 32);
  out += R"({"jsonrpc":"2.0","method":)";
  AppendEscapedJsonString(out, method);
  if (!params_json.empty()) {
    out += R"(,"params":)";
    out += params_json;
  }
  out.push_back('}');
  return out;
}

McpResult<std::string> EncodeMcpErrorResponse(McpIdKind id_kind,
                                              std::string_view id, int code,
                                              std::string_view message) {
  std::string out;
  out.reserve(id.size() + message.size() + 64);
  out += R"({"jsonrpc":"2.0","id":)";
  if (id_kind == McpIdKind::kString) {
    AppendEscapedJsonString(out, id);
  } else if (id_kind == McpIdKind::kNumber) {
    out += id;
  } else {
    out += "null";
  }
  out += R"(,"error":{"code":)";
  out += std::to_string(code);
  out += R"(,"message":)";
  AppendEscapedJsonString(out, message);
  out += "}}";
  return out;
}

McpResult<McpIncoming> DecodeMcpFrame(std::string_view line) {
  glz::generic doc{};
  if (const auto ec = glz::read<kJsonOpts>(doc, line); ec) {
    return std::unexpected(
        ProtocolError(std::string{"malformed JSON-RPC frame: "} +
                      glz::format_error(ec, line)));
  }
  if (!doc.is_object()) {
    return std::unexpected(
        ProtocolError("malformed JSON-RPC frame: top level must be an object"));
  }
  return DecodeEnvelope(doc);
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
      --end;  // Tolerate CRLF framing.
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
    return std::unexpected(ProtocolError(std::format(
        "JSON-RPC frame exceeded {} bytes without a newline terminator",
        max_frame_bytes_)));
  }
  return {};
}

McpResult<McpServerInfo> ParseInitializeResult(std::string_view result_json) {
  constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
  glz::generic doc{};
  if (const auto ec = glz::read<kReadOpts>(doc, result_json); ec) {
    return std::unexpected(
        ProtocolError(std::string{"initialize result is not valid JSON: "} +
                      glz::format_error(ec, result_json)));
  }
  if (!doc.is_object()) {
    return std::unexpected(
        ProtocolError("initialize result must be an object"));
  }
  const auto* version = FindField(doc, "protocolVersion");
  if (version == nullptr || !version->is_string()) {
    return std::unexpected(
        ProtocolError("initialize result is missing \"protocolVersion\""));
  }
  McpServerInfo parsed;
  parsed.protocol_version = version->get<std::string>();
  if (parsed.protocol_version != "2024-11-05" &&
      parsed.protocol_version != "2025-03-26" &&
      parsed.protocol_version != "2025-06-18" &&
      parsed.protocol_version != "2025-11-25") {
    return std::unexpected(
        ProtocolError("server negotiated unsupported protocol version '" +
                      parsed.protocol_version + "'"));
  }
  if (const auto* server_info = FindField(doc, "serverInfo")) {
    if (!server_info->is_object()) {
      return std::unexpected(ProtocolError("serverInfo must be an object"));
    }
    if (const auto* name = FindField(*server_info, "name");
        name != nullptr && name->is_string()) {
      parsed.name = name->get<std::string>();
    }
    if (const auto* info_version = FindField(*server_info, "version");
        info_version != nullptr && info_version->is_string()) {
      parsed.version = info_version->get<std::string>();
    }
  }
  if (const auto* instructions = FindField(doc, "instructions");
      instructions != nullptr && instructions->is_string()) {
    parsed.instructions = instructions->get<std::string>();
  }
  if (const auto* caps = FindField(doc, "capabilities");
      caps != nullptr && caps->is_object()) {
    if (const auto* resources = FindField(*caps, "resources");
        resources != nullptr && !resources->is_null()) {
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
  glz::generic doc{};
  if (const auto ec = glz::read<kJsonOpts>(doc, result_json); ec) {
    return std::unexpected(
        ProtocolError(std::string{"tools/list result is not valid JSON: "} +
                      glz::format_error(ec, result_json)));
  }
  if (!doc.is_object()) {
    return std::unexpected(
        ProtocolError("tools/list result must be an object"));
  }
  const auto* tools = FindField(doc, "tools");
  if (tools == nullptr || !tools->is_array()) {
    return std::unexpected(
        ProtocolError("tools/list result is missing \"tools\""));
  }

  McpToolsPage page;
  const auto& array = tools->get_array();
  page.tools.reserve(array.size());
  for (const glz::generic& entry : array) {
    if (!entry.is_object()) {
      return std::unexpected(
          ProtocolError("tools/list entry must be a JSON object"));
    }
    const auto* name = FindField(entry, "name");
    if (name == nullptr) {
      return std::unexpected(
          ProtocolError("tools/list entry is missing \"name\""));
    }
    auto parsed_name = NodeAsString(*name, "tools/list tool name");
    if (!parsed_name.has_value()) {
      return std::unexpected(parsed_name.error());
    }
    if (!IsPortableToolName(*parsed_name)) {
      return std::unexpected(
          ProtocolError("tools/list tool name '" + *parsed_name +
                        "' is not portable ([A-Za-z0-9_-]{1,128})"));
    }
    McpToolDescriptor descriptor{.name = std::move(*parsed_name)};
    if (const auto* description = FindField(entry, "description")) {
      auto parsed = NodeAsString(*description, "tools/list description");
      if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
      }
      descriptor.description = std::move(*parsed);
    }
    if (const auto* schema = FindField(entry, "inputSchema")) {
      if (!schema->is_object()) {
        return std::unexpected(
            ProtocolError("tools/list inputSchema must be a JSON object"));
      }
      auto dumped = DumpNode(*schema, "inputSchema");
      if (!dumped.has_value()) {
        return std::unexpected(dumped.error());
      }
      descriptor.input_schema_json = std::move(*dumped);
    }
    if (const auto* out_schema = FindField(entry, "outputSchema");
        out_schema != nullptr && out_schema->is_object()) {
      auto dumped = DumpNode(*out_schema, "outputSchema");
      if (dumped.has_value()) {
        descriptor.output_schema_json = std::move(*dumped);
      }
    }
    page.tools.push_back(std::move(descriptor));
  }

  if (const auto* next = FindField(doc, "nextCursor")) {
    if (!next->is_null()) {
      auto parsed = NodeAsString(*next, "tools/list nextCursor");
      if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
      }
      page.next_cursor = std::move(*parsed);
    }
  }
  return page;
}

namespace {

void AppendResultText(McpCallResult& result, std::string text, bool& first) {
  if (!first) {
    result.content_text.push_back('\n');
  }
  result.content_text += text;
  result.content_blocks.push_back(pike::ai::TextBlock{.text = std::move(text)});
  first = false;
}

void ParseResourceContentBlock(const glz::generic& block, McpCallResult& result,
                               bool& first) {
  const auto* res = FindField(block, "resource");
  if (res == nullptr || !res->is_object()) {
    return;
  }
  const auto* text = FindField(*res, "text");
  if (text != nullptr && text->is_string()) {
    AppendResultText(result, text->get<std::string>(), first);
    return;
  }
  const auto* blob = FindField(*res, "blob");
  const auto* mime = FindField(*res, "mimeType");
  if (blob != nullptr && blob->is_string() && mime != nullptr &&
      mime->is_string() && mime->get<std::string>().starts_with("image/")) {
    result.content_blocks.push_back(pike::ai::ImageBlock{
        .data = blob->get<std::string>(),
        .mime_type = mime->get<std::string>(),
    });
  }
}

McpResult<void> ParseCallContentBlock(const glz::generic& block,
                                      McpCallResult& result, bool& first) {
  if (!block.is_object()) {
    return std::unexpected(
        ProtocolError("tools/call content block must be an object"));
  }
  const auto* type = FindField(block, "type");
  if (type == nullptr || !type->is_string()) {
    return std::unexpected(
        ProtocolError("tools/call content block is missing \"type\""));
  }
  const std::string block_type = type->get<std::string>();
  if (block_type == "text") {
    const auto* text = FindField(block, "text");
    if (text == nullptr) {
      return std::unexpected(
          ProtocolError("tools/call text block is missing \"text\""));
    }
    auto parsed = NodeAsString(*text, "tools/call text");
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    AppendResultText(result, std::move(*parsed), first);
    return {};
  }
  if (block_type == "image") {
    const auto* data = FindField(block, "data");
    const auto* mime = FindField(block, "mimeType");
    if (data != nullptr && data->is_string() && mime != nullptr &&
        mime->is_string() && !data->get<std::string>().empty() &&
        !mime->get<std::string>().empty()) {
      result.content_blocks.push_back(pike::ai::ImageBlock{
          .data = data->get<std::string>(),
          .mime_type = mime->get<std::string>(),
      });
    }
    return {};
  }
  if (block_type == "resource") {
    ParseResourceContentBlock(block, result, first);
  }
  return {};
}

}  // namespace

McpResult<McpCallResult> ParseCallToolResult(std::string_view result_json) {
  glz::generic doc{};
  if (const auto ec = glz::read<kJsonOpts>(doc, result_json); ec) {
    return std::unexpected(
        ProtocolError(std::string{"tools/call result is not valid JSON: "} +
                      glz::format_error(ec, result_json)));
  }
  if (!doc.is_object()) {
    return std::unexpected(
        ProtocolError("tools/call result must be an object"));
  }

  McpCallResult result{.raw_result_json = std::string{result_json}};
  if (const auto* is_error = FindField(doc, "isError")) {
    if (!is_error->is_boolean()) {
      return std::unexpected(
          ProtocolError("tools/call isError must be a boolean"));
    }
    result.is_error = is_error->get<bool>();
  }
  if (const auto* content = FindField(doc, "content")) {
    if (!content->is_array()) {
      return std::unexpected(
          ProtocolError("tools/call content must be an array"));
    }
    bool first = true;
    for (const glz::generic& block : content->get_array()) {
      auto parsed_block = ParseCallContentBlock(block, result, first);
      if (!parsed_block.has_value()) {
        return std::unexpected(parsed_block.error());
      }
    }
  }
  if (const auto* structured = FindField(doc, "structuredContent")) {
    if (!structured->is_null()) {
      auto dumped = DumpNode(*structured, "structuredContent");
      if (!dumped.has_value()) {
        return std::unexpected(dumped.error());
      }
      result.structured_json = std::move(*dumped);
    }
  }
  {
    glz::generic stripped = doc;
    if (stripped.is_object()) {
      stripped.get_object().erase("_meta");
    }
    if (auto dumped = DumpNode(stripped, "result"); dumped.has_value()) {
      result.result_without_meta_json = std::move(*dumped);
    }
  }
  return result;
}

McpResult<McpResourcesPage> ParseResourcesListResult(
    std::string_view result_json) {
  glz::generic doc{};
  if (const auto ec = glz::read<kJsonOpts>(doc, result_json); ec) {
    return std::unexpected(
        ProtocolError(std::string{"resources/list result is not valid JSON: "} +
                      glz::format_error(ec, result_json)));
  }
  if (!doc.is_object()) {
    return std::unexpected(
        ProtocolError("resources/list result must be an object"));
  }
  const auto* resources = FindField(doc, "resources");
  if (resources == nullptr || !resources->is_array()) {
    return std::unexpected(
        ProtocolError("resources/list result is missing \"resources\""));
  }
  McpResourcesPage page;
  for (const glz::generic& entry : resources->get_array()) {
    if (!entry.is_object()) {
      continue;
    }
    const auto* uri = FindField(entry, "uri");
    if (uri == nullptr || !uri->is_string()) {
      continue;
    }
    McpResourceDescriptor desc;
    desc.uri = uri->get<std::string>();
    if (const auto* n = FindField(entry, "name");
        n != nullptr && n->is_string())
      desc.name = n->get<std::string>();
    if (const auto* t = FindField(entry, "title");
        t != nullptr && t->is_string())
      desc.title = t->get<std::string>();
    if (const auto* d = FindField(entry, "description");
        d != nullptr && d->is_string())
      desc.description = d->get<std::string>();
    if (const auto* m = FindField(entry, "mimeType");
        m != nullptr && m->is_string())
      desc.mime_type = m->get<std::string>();
    if (const auto* s = FindField(entry, "size");
        s != nullptr && s->is_number())
      desc.size = static_cast<std::int64_t>(s->get<double>());
    page.resources.push_back(std::move(desc));
  }
  if (const auto* next = FindField(doc, "nextCursor");
      next != nullptr && next->is_string()) {
    page.next_cursor = next->get<std::string>();
  }
  return page;
}

McpResult<McpResourceTemplatesPage> ParseResourceTemplatesListResult(
    std::string_view result_json) {
  glz::generic doc{};
  if (const auto ec = glz::read<kJsonOpts>(doc, result_json); ec) {
    return std::unexpected(ProtocolError(
        std::string{"resources/templates/list result is not valid JSON: "} +
        glz::format_error(ec, result_json)));
  }
  if (!doc.is_object()) {
    return std::unexpected(
        ProtocolError("resources/templates/list result must be an object"));
  }
  const auto* templates = FindField(doc, "resourceTemplates");
  if (templates == nullptr || !templates->is_array()) {
    return std::unexpected(ProtocolError(
        "resources/templates/list result is missing \"resourceTemplates\""));
  }
  McpResourceTemplatesPage page;
  for (const glz::generic& entry : templates->get_array()) {
    if (!entry.is_object()) {
      continue;
    }
    const auto* uri_tpl = FindField(entry, "uriTemplate");
    if (uri_tpl == nullptr || !uri_tpl->is_string()) {
      continue;
    }
    McpResourceTemplateDescriptor desc;
    desc.uri_template = uri_tpl->get<std::string>();
    if (const auto* n = FindField(entry, "name");
        n != nullptr && n->is_string())
      desc.name = n->get<std::string>();
    if (const auto* t = FindField(entry, "title");
        t != nullptr && t->is_string())
      desc.title = t->get<std::string>();
    if (const auto* d = FindField(entry, "description");
        d != nullptr && d->is_string())
      desc.description = d->get<std::string>();
    if (const auto* m = FindField(entry, "mimeType");
        m != nullptr && m->is_string())
      desc.mime_type = m->get<std::string>();
    page.templates.push_back(std::move(desc));
  }
  if (const auto* next = FindField(doc, "nextCursor");
      next != nullptr && next->is_string()) {
    page.next_cursor = next->get<std::string>();
  }
  return page;
}

McpResult<McpReadResourceResult> ParseReadResourceResult(
    std::string_view result_json) {
  glz::generic doc{};
  if (const auto ec = glz::read<kJsonOpts>(doc, result_json); ec) {
    return std::unexpected(
        ProtocolError(std::string{"resources/read result is not valid JSON: "} +
                      glz::format_error(ec, result_json)));
  }
  if (!doc.is_object()) {
    return std::unexpected(
        ProtocolError("resources/read result must be an object"));
  }
  const auto* contents = FindField(doc, "contents");
  if (contents == nullptr || !contents->is_array()) {
    return std::unexpected(
        ProtocolError("resources/read result is missing \"contents\""));
  }
  McpReadResourceResult result;
  for (const glz::generic& entry : contents->get_array()) {
    if (!entry.is_object()) {
      continue;
    }
    McpResourceContent item;
    if (const auto* u = FindField(entry, "uri"); u != nullptr && u->is_string())
      item.uri = u->get<std::string>();
    if (const auto* m = FindField(entry, "mimeType");
        m != nullptr && m->is_string())
      item.mime_type = m->get<std::string>();
    if (const auto* t = FindField(entry, "text");
        t != nullptr && t->is_string()) {
      item.text = t->get<std::string>();
      item.is_blob = false;
    } else if (const auto* b = FindField(entry, "blob");
               b != nullptr && b->is_string()) {
      item.blob = b->get<std::string>();
      item.is_blob = true;
    }
    result.contents.push_back(std::move(item));
  }
  return result;
}

}  // namespace pike::tools
