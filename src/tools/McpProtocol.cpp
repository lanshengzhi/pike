#include "McpProtocol.hpp"

#include "pike/support/StringUtils.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include "pike/support/StrFormat.hpp"

#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::mcp_wire {

struct RpcErrorWire {
  std::optional<glz::raw_json> code{};
  std::optional<std::string> message{};
  std::optional<glz::raw_json> data{};
};

struct ServerInfoWire {
  std::optional<std::string> name{};
  std::optional<std::string> version{};
};

struct CapabilitiesWire {
  std::optional<glz::raw_json> resources{};
};

struct InitResultWire {
  std::optional<std::string> protocolVersion{};
  std::optional<glz::raw_json> serverInfo{};
  std::optional<std::string> instructions{};
  std::optional<glz::raw_json> capabilities{};
};

struct ToolEntryWire {
  std::optional<glz::raw_json> name{};
  std::optional<glz::raw_json> description{};
  std::optional<glz::raw_json> inputSchema{};
  std::optional<glz::raw_json> outputSchema{};
};

struct ToolsListWire {
  std::optional<std::vector<glz::raw_json>> tools{};
  std::optional<glz::raw_json> nextCursor{};
};

struct ResourceBodyWire {
  std::optional<std::string> text{};
  std::optional<std::string> blob{};
  std::optional<std::string> mimeType{};
};

struct ContentBlockWire {
  std::optional<std::string> type{};
  std::optional<glz::raw_json> text{};
  std::optional<std::string> data{};
  std::optional<std::string> mimeType{};
  std::optional<ResourceBodyWire> resource{};
};

struct CallToolResultWire {
  std::optional<bool> isError{};
  std::optional<std::vector<glz::raw_json>> content{};
  std::optional<glz::raw_json> structuredContent{};
};

struct ResourceEntryWire {
  std::optional<std::string> uri{};
  std::optional<std::string> name{};
  std::optional<std::string> title{};
  std::optional<std::string> description{};
  std::optional<std::string> mimeType{};
  std::optional<double> size{};
};

struct ResourcesListWire {
  std::optional<std::vector<glz::raw_json>> resources{};
  std::optional<std::string> nextCursor{};
};

struct ResourceTemplateEntryWire {
  std::optional<std::string> uriTemplate{};
  std::optional<std::string> name{};
  std::optional<std::string> title{};
  std::optional<std::string> description{};
  std::optional<std::string> mimeType{};
};

struct ResourceTemplatesListWire {
  std::optional<std::vector<glz::raw_json>> resourceTemplates{};
  std::optional<std::string> nextCursor{};
};

struct ReadResourceEntryWire {
  std::optional<std::string> uri{};
  std::optional<std::string> mimeType{};
  std::optional<std::string> text{};
  std::optional<std::string> blob{};
};

struct ReadResourceResultWire {
  std::optional<std::vector<glz::raw_json>> contents{};
};

}  // namespace pike::tools::mcp_wire

namespace pike::tools {
namespace {

namespace mw = mcp_wire;

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
constexpr glz::opts kWriteOpts{.skip_null_members = true};

McpProtocolError ProtocolError(std::string message) {
  return {.kind = McpErrorKind::kProtocolError, .message = std::move(message)};
}

template <typename... Args>
std::string ObjJson(Args&&... args) {
  std::string out;
  (void)glz::write<kWriteOpts>(glz::obj{std::forward<Args>(args)...}, out);
  return out;
}

template <typename Wire>
McpResult<Wire> ParseObjectWire(std::string_view json, std::string_view what) {
  const std::string_view trimmed = pike::TrimAscii(json);
  if (const auto ec = glz::validate_json(trimmed); ec) {
    return std::unexpected(
        ProtocolError(std::string{what} +
                      " is not valid JSON: " + glz::format_error(ec, trimmed)));
  }
  if (!trimmed.starts_with('{')) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be an object"));
  }
  Wire out{};
  if (const auto ec = glz::read<kReadOpts>(out, trimmed); ec) {
    return std::unexpected(ProtocolError(std::string{what} + ": " +
                                         glz::format_error(ec, trimmed)));
  }
  return out;
}

McpResult<void> ValidateJsonObject(std::string_view text,
                                   std::string_view what) {
  const std::string_view trimmed = pike::TrimAscii(text);
  if (const auto ec = glz::validate_json(trimmed); ec) {
    return std::unexpected(
        ProtocolError(std::string{what} +
                      " is not valid JSON: " + glz::format_error(ec, text)));
  }
  if (!trimmed.starts_with('{')) {
    return std::unexpected(ProtocolError(
        std::string{what} + " must be a JSON object: " + std::string{text}));
  }
  return {};
}

McpResult<std::int64_t> ParseStrictInteger(std::string_view raw,
                                           std::string_view what,
                                           std::int64_t min, std::int64_t max) {
  double value = 0.0;
  if (glz::read_json(value, raw)) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be a number"));
  }
  if (!std::isfinite(value) || std::trunc(value) != value ||
      value < static_cast<double>(min) || value > static_cast<double>(max)) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be an integer in range"));
  }
  return static_cast<std::int64_t>(value);
}

McpResult<std::string> ParseStrictString(std::string_view raw,
                                         std::string_view what) {
  std::string out;
  if (!pike::TrimAscii(raw).starts_with('"') || glz::read_json(out, raw)) {
    return std::unexpected(
        ProtocolError(std::string{what} + " must be a string"));
  }
  return out;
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

McpResult<void> ParseFrameId(const glz::raw_json* id, McpIncoming& frame) {
  if (id == nullptr) {
    return {};
  }
  const std::string_view raw = pike::TrimAscii(id->str);
  if (raw == "null") {
    frame.id_is_null = true;
    frame.id_kind = McpIdKind::kNone;
    return {};
  }
  if (raw.starts_with('"')) {
    std::string s;
    if (!glz::read_json(s, raw)) {
      frame.id_kind = McpIdKind::kString;
      frame.id = std::move(s);
      return {};
    }
  }
  if (auto num = ParseStrictInteger(raw, "id",
                                    std::numeric_limits<std::int64_t>::min(),
                                    std::numeric_limits<std::int64_t>::max());
      num.has_value()) {
    frame.id_kind = McpIdKind::kNumber;
    frame.id = std::to_string(*num);
    return {};
  }
  return std::unexpected(
      ProtocolError("frame \"id\" must be a string, number, or null"));
}

McpResult<void> DecodeErrorObject(std::string_view raw, McpIncoming& frame) {
  const std::string_view trimmed = pike::TrimAscii(raw);
  if (!trimmed.starts_with('{')) {
    return std::unexpected(ProtocolError("\"error\" must be a JSON object"));
  }
  mw::RpcErrorWire err{};
  if (glz::read<kReadOpts>(err, trimmed)) {
    return std::unexpected(ProtocolError("\"error\" must be a JSON object"));
  }
  if (!err.code.has_value()) {
    return std::unexpected(ProtocolError("\"error\" is missing \"code\""));
  }
  auto parsed_code = ParseStrictInteger(err.code->str, "error.code",
                                        std::numeric_limits<int>::min(),
                                        std::numeric_limits<int>::max());
  if (!parsed_code.has_value()) {
    return std::unexpected(parsed_code.error());
  }
  if (!err.message.has_value()) {
    return std::unexpected(ProtocolError("\"error\" is missing \"message\""));
  }
  frame.has_error = true;
  frame.error_code = *parsed_code;
  frame.error_message = std::move(*err.message);
  if (err.data.has_value()) {
    frame.error_data_json = std::move(err.data->str);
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

McpResult<void> ParseCallContentBlock(std::string_view raw,
                                      McpCallResult& result, bool& first) {
  const std::string_view trimmed = pike::TrimAscii(raw);
  if (!trimmed.starts_with('{')) {
    return std::unexpected(
        ProtocolError("tools/call content block must be an object"));
  }
  mw::ContentBlockWire block{};
  if (glz::read<kReadOpts>(block, trimmed)) {
    return std::unexpected(
        ProtocolError("tools/call content block is missing \"type\""));
  }
  if (!block.type.has_value()) {
    return std::unexpected(
        ProtocolError("tools/call content block is missing \"type\""));
  }
  const std::string_view block_type = *block.type;
  if (block_type == "text") {
    if (!block.text.has_value()) {
      return std::unexpected(
          ProtocolError("tools/call text block is missing \"text\""));
    }
    auto text = ParseStrictString(block.text->str, "tools/call text");
    if (!text.has_value()) {
      return std::unexpected(text.error());
    }
    AppendResultText(result, std::move(*text), first);
  } else if (block_type == "image") {
    if (block.data.has_value() && block.mimeType.has_value() &&
        !block.data->empty() && !block.mimeType->empty()) {
      result.content_blocks.push_back(pike::ai::ImageBlock{
          .data = std::move(*block.data),
          .mime_type = std::move(*block.mimeType),
      });
    }
  } else if (block_type == "resource" && block.resource.has_value()) {
    const auto& r = *block.resource;
    if (r.text.has_value()) {
      AppendResultText(result, *r.text, first);
    } else if (r.blob.has_value() && r.mimeType.has_value() &&
               r.mimeType->starts_with("image/")) {
      result.content_blocks.push_back(
          pike::ai::ImageBlock{.data = *r.blob, .mime_type = *r.mimeType});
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
  return next_cursor.empty() ? std::string{} : ObjJson("cursor", next_cursor);
}

std::string EncodeMcpReadResourceParams(std::string_view uri) {
  return ObjJson("uri", uri);
}

McpResult<std::string> EncodeMcpCallToolParams(
    std::string_view tool_name, std::string_view arguments_json) {
  if (auto valid = ValidateMcpArguments(arguments_json); !valid.has_value()) {
    return std::unexpected(std::move(valid.error()));
  }
  return ObjJson(
      "name", tool_name, "arguments",
      glz::raw_json{arguments_json.empty() ? "{}"
                                           : std::string{arguments_json}});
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
  const std::optional<glz::raw_json> params =
      params_json.empty() ? std::nullopt
                          : std::optional<glz::raw_json>{params_json};
  return ObjJson("jsonrpc", "2.0", "id", id, "method", method, "params",
                 params);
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
  const std::optional<glz::raw_json> params =
      params_json.empty() ? std::nullopt
                          : std::optional<glz::raw_json>{params_json};
  return ObjJson("jsonrpc", "2.0", "method", method, "params", params);
}

McpResult<std::string> EncodeMcpErrorResponse(McpIdKind id_kind,
                                              std::string_view id, int code,
                                              std::string_view message) {
  glz::raw_json encoded_id{"null"};
  if (id_kind == McpIdKind::kString) {
    std::string s;
    (void)glz::write_json(id, s);
    encoded_id = glz::raw_json{std::move(s)};
  } else if (id_kind == McpIdKind::kNumber) {
    encoded_id = glz::raw_json{std::string{id}};
  }
  return ObjJson("jsonrpc", "2.0", "id", encoded_id, "error",
                 glz::obj{"code", code, "message", message});
}

McpResult<McpIncoming> DecodeMcpFrame(std::string_view line) {
  const std::string_view trimmed = pike::TrimAscii(line);
  if (const auto ec = glz::validate_json(trimmed); ec) {
    return std::unexpected(
        ProtocolError(std::string{"malformed JSON-RPC frame: "} +
                      glz::format_error(ec, trimmed)));
  }
  if (!trimmed.starts_with('{')) {
    return std::unexpected(
        ProtocolError("malformed JSON-RPC frame: top level must be an object"));
  }
  std::map<std::string, glz::raw_json> fields;
  if (const auto ec = glz::read_json(fields, trimmed); ec) {
    return std::unexpected(
        ProtocolError(std::string{"malformed JSON-RPC frame: "} +
                      glz::format_error(ec, trimmed)));
  }
  auto find = [&](const std::string& k) -> const glz::raw_json* {
    const auto it = fields.find(k);
    return it == fields.end() ? nullptr : &it->second;
  };

  const glz::raw_json* jsonrpc = find("jsonrpc");
  std::string version;
  if (jsonrpc == nullptr || !pike::TrimAscii(jsonrpc->str).starts_with('"') ||
      glz::read_json(version, jsonrpc->str) || version != "2.0") {
    return std::unexpected(
        ProtocolError("frame is missing \"jsonrpc\":\"2.0\""));
  }

  McpIncoming frame;
  const glz::raw_json* id = find("id");
  if (auto parsed_id = ParseFrameId(id, frame); !parsed_id.has_value()) {
    return std::unexpected(parsed_id.error());
  }

  const glz::raw_json* result = find("result");
  const glz::raw_json* error = find("error");
  if (const glz::raw_json* method_raw = find("method")) {
    auto method = ParseStrictString(method_raw->str, "method");
    if (!method.has_value()) {
      return std::unexpected(method.error());
    }
    if (method->empty()) {
      return std::unexpected(
          ProtocolError("frame \"method\" must be non-empty"));
    }
    if (result != nullptr || error != nullptr) {
      return std::unexpected(
          ProtocolError("frame mixes \"method\" with a response payload"));
    }
    frame.method = std::move(*method);
    if (const glz::raw_json* params = find("params")) {
      frame.params_json = params->str;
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

  if (id == nullptr) {
    return std::unexpected(ProtocolError("response frame is missing \"id\""));
  }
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
    frame.result_json = result->str;
  } else if (auto err = DecodeErrorObject(error->str, frame);
             !err.has_value()) {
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
  auto wire =
      ParseObjectWire<mw::InitResultWire>(result_json, "initialize result");
  if (!wire.has_value()) {
    return std::unexpected(wire.error());
  }
  if (!wire->protocolVersion.has_value()) {
    return std::unexpected(
        ProtocolError("initialize result is missing \"protocolVersion\""));
  }
  constexpr std::array<std::string_view, 4> kSupported = {
      "2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
  if (std::find(kSupported.begin(), kSupported.end(), *wire->protocolVersion) ==
      kSupported.end()) {
    return std::unexpected(
        ProtocolError("server negotiated unsupported protocol version '" +
                      *wire->protocolVersion + "'"));
  }
  McpServerInfo parsed{.protocol_version = std::move(*wire->protocolVersion)};
  if (wire->serverInfo.has_value()) {
    const std::string_view raw = pike::TrimAscii(wire->serverInfo->str);
    if (!raw.starts_with('{')) {
      return std::unexpected(ProtocolError("serverInfo must be an object"));
    }
    mw::ServerInfoWire info{};
    if (!glz::read<kReadOpts>(info, raw)) {
      parsed.name = info.name.value_or("");
      parsed.version = info.version.value_or("");
    }
  }
  parsed.instructions = wire->instructions.value_or("");
  if (wire->capabilities.has_value()) {
    const std::string_view raw = pike::TrimAscii(wire->capabilities->str);
    mw::CapabilitiesWire caps{};
    if (raw.starts_with('{') && !glz::read<kReadOpts>(caps, raw) &&
        caps.resources.has_value() &&
        pike::TrimAscii(caps.resources->str) != "null") {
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
  auto wire =
      ParseObjectWire<mw::ToolsListWire>(result_json, "tools/list result");
  if (!wire.has_value()) {
    return std::unexpected(wire.error());
  }
  if (!wire->tools.has_value()) {
    return std::unexpected(
        ProtocolError("tools/list result is missing \"tools\""));
  }

  McpToolsPage page;
  page.tools.reserve(wire->tools->size());
  for (const glz::raw_json& raw_entry : *wire->tools) {
    const std::string_view trimmed = pike::TrimAscii(raw_entry.str);
    if (!trimmed.starts_with('{')) {
      return std::unexpected(
          ProtocolError("tools/list entry must be a JSON object"));
    }
    mw::ToolEntryWire entry{};
    if (glz::read<kReadOpts>(entry, trimmed)) {
      return std::unexpected(
          ProtocolError("tools/list entry is missing \"name\""));
    }
    if (!entry.name.has_value()) {
      return std::unexpected(
          ProtocolError("tools/list entry is missing \"name\""));
    }
    auto name = ParseStrictString(entry.name->str, "tools/list tool name");
    if (!name.has_value()) {
      return std::unexpected(name.error());
    }
    if (!IsPortableToolName(*name)) {
      return std::unexpected(
          ProtocolError("tools/list tool name '" + *name +
                        "' is not portable ([A-Za-z0-9_-]{1,128})"));
    }
    McpToolDescriptor desc{.name = std::move(*name)};
    if (entry.description.has_value()) {
      auto d =
          ParseStrictString(entry.description->str, "tools/list description");
      if (!d.has_value()) {
        return std::unexpected(d.error());
      }
      desc.description = std::move(*d);
    }
    if (entry.inputSchema.has_value()) {
      const std::string_view s = pike::TrimAscii(entry.inputSchema->str);
      if (!s.starts_with('{')) {
        return std::unexpected(
            ProtocolError("tools/list inputSchema must be a JSON object"));
      }
      desc.input_schema_json = std::string{s};
    }
    if (entry.outputSchema.has_value()) {
      const std::string_view s = pike::TrimAscii(entry.outputSchema->str);
      if (s.starts_with('{')) {
        desc.output_schema_json = std::string{s};
      }
    }
    page.tools.push_back(std::move(desc));
  }

  if (wire->nextCursor.has_value() &&
      pike::TrimAscii(wire->nextCursor->str) != "null") {
    auto cursor =
        ParseStrictString(wire->nextCursor->str, "tools/list nextCursor");
    if (!cursor.has_value()) {
      return std::unexpected(cursor.error());
    }
    page.next_cursor = std::move(*cursor);
  }
  return page;
}

McpResult<McpCallResult> ParseCallToolResult(std::string_view result_json) {
  auto wire =
      ParseObjectWire<mw::CallToolResultWire>(result_json, "tools/call result");
  if (!wire.has_value()) {
    return std::unexpected(wire.error());
  }
  McpCallResult result{.is_error = wire->isError.value_or(false),
                       .raw_result_json = std::string{result_json}};
  if (wire->content.has_value()) {
    bool first = true;
    for (const glz::raw_json& blk : *wire->content) {
      if (auto ok = ParseCallContentBlock(blk.str, result, first);
          !ok.has_value()) {
        return std::unexpected(ok.error());
      }
    }
  }
  if (wire->structuredContent.has_value() &&
      pike::TrimAscii(wire->structuredContent->str) != "null") {
    result.structured_json = std::move(wire->structuredContent->str);
  }
  std::map<std::string, glz::raw_json> stripped;
  if (!glz::read_json(stripped, result_json)) {
    stripped.erase("_meta");
    (void)glz::write_json(stripped, result.result_without_meta_json);
  }
  return result;
}

McpResult<McpResourcesPage> ParseResourcesListResult(
    std::string_view result_json) {
  auto wire = ParseObjectWire<mw::ResourcesListWire>(result_json,
                                                     "resources/list result");
  if (!wire.has_value()) {
    return std::unexpected(wire.error());
  }
  if (!wire->resources.has_value()) {
    return std::unexpected(
        ProtocolError("resources/list result is missing \"resources\""));
  }
  McpResourcesPage page{.next_cursor = wire->nextCursor.value_or("")};
  for (const glz::raw_json& raw : *wire->resources) {
    mw::ResourceEntryWire entry{};
    if (!pike::TrimAscii(raw.str).starts_with('{') ||
        glz::read<kReadOpts>(entry, raw.str)) {
      continue;
    }
    if (!entry.uri.has_value()) {
      continue;
    }
    page.resources.push_back({
        .uri = std::move(*entry.uri),
        .name = entry.name.value_or(""),
        .title = entry.title.value_or(""),
        .description = entry.description.value_or(""),
        .mime_type = entry.mimeType.value_or(""),
        .size = entry.size.has_value()
                    ? std::optional<std::int64_t>{static_cast<std::int64_t>(
                          *entry.size)}
                    : std::nullopt,
    });
  }
  return page;
}

McpResult<McpResourceTemplatesPage> ParseResourceTemplatesListResult(
    std::string_view result_json) {
  auto wire = ParseObjectWire<mw::ResourceTemplatesListWire>(
      result_json, "resources/templates/list result");
  if (!wire.has_value()) {
    return std::unexpected(wire.error());
  }
  if (!wire->resourceTemplates.has_value()) {
    return std::unexpected(ProtocolError(
        "resources/templates/list result is missing \"resourceTemplates\""));
  }
  McpResourceTemplatesPage page{.next_cursor = wire->nextCursor.value_or("")};
  for (const glz::raw_json& raw : *wire->resourceTemplates) {
    mw::ResourceTemplateEntryWire entry{};
    if (!pike::TrimAscii(raw.str).starts_with('{') ||
        glz::read<kReadOpts>(entry, raw.str)) {
      continue;
    }
    if (!entry.uriTemplate.has_value()) {
      continue;
    }
    page.templates.push_back({
        .uri_template = std::move(*entry.uriTemplate),
        .name = entry.name.value_or(""),
        .title = entry.title.value_or(""),
        .description = entry.description.value_or(""),
        .mime_type = entry.mimeType.value_or(""),
    });
  }
  return page;
}

McpResult<McpReadResourceResult> ParseReadResourceResult(
    std::string_view result_json) {
  auto wire = ParseObjectWire<mw::ReadResourceResultWire>(
      result_json, "resources/read result");
  if (!wire.has_value()) {
    return std::unexpected(wire.error());
  }
  if (!wire->contents.has_value()) {
    return std::unexpected(
        ProtocolError("resources/read result is missing \"contents\""));
  }
  McpReadResourceResult result;
  for (const glz::raw_json& raw : *wire->contents) {
    mw::ReadResourceEntryWire entry{};
    if (!pike::TrimAscii(raw.str).starts_with('{') ||
        glz::read<kReadOpts>(entry, raw.str)) {
      continue;
    }
    McpResourceContent item{.uri = entry.uri.value_or(""),
                            .mime_type = entry.mimeType.value_or("")};
    if (entry.text.has_value()) {
      item.text = std::move(*entry.text);
      item.is_blob = false;
    } else if (entry.blob.has_value()) {
      item.blob = std::move(*entry.blob);
      item.is_blob = true;
    }
    result.contents.push_back(std::move(item));
  }
  return result;
}

}  // namespace pike::tools
