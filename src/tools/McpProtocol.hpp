#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Version.hpp"
#include "pike/tools/McpConfig.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools {

// Structured MCP transport/protocol failure. The kind is preserved end to
// end; ToError() projects it onto the runtime's pike::ErrorCode vocabulary
// so the Tool Pipeline and Turn Engine can feed it back to the model.
//
//   kProtocolError    malformed frame, invalid handshake data, frame/id
//                     mismatch, or any other protocol violation.
//   kTransportClosed  the server process exited or its pipes are gone.
//   kTimeout          no reply inside the request deadline.
//   kRemoteError      a JSON-RPC error object returned by the server.
enum class McpErrorKind : std::uint8_t {
  kProtocolError = 0,
  kTransportClosed,
  kTimeout,
  kRemoteError,
  // The server (or the token endpoint) rejected the credentials and no
  // automatic refresh succeeded: the caller must re-authenticate.
  kAuthRequired,
  // A non-2xx Streamable-HTTP response that is not an authentication failure.
  kHttpError,
  // The operation was cancelled by the caller on the reactor thread.
  kCancelled,
};

struct McpProtocolError {
  McpErrorKind kind{McpErrorKind::kProtocolError};
  std::string message{};
  std::string server{};           // Server name when known.
  std::int64_t json_rpc_code{0};  // error.code for kRemoteError.
  std::string json_rpc_data{};    // Raw error.data JSON text, may be empty.
  long http_status{0};            // HTTP status for kHttpError/kAuthRequired.
  // Where the user must go to re-authenticate (kAuthRequired); empty when the
  // server has no OAuth configuration.
  std::string authorization_url{};

  [[nodiscard]] pike::Error ToError() const;
};

template <typename T>
using McpResult = std::expected<T, McpProtocolError>;

// Protocol version this client speaks during initialize.
inline constexpr std::string_view kMcpProtocolVersion = "2025-06-18";

inline constexpr int kMcpParseError = -32700;
inline constexpr int kMcpInvalidRequest = -32600;
inline constexpr int kMcpMethodNotFound = -32601;
inline constexpr int kMcpInvalidParams = -32602;
inline constexpr int kMcpInternalError = -32603;

// JSON-RPC id type; the type is preserved so a server-request error reply can
// echo the id with its original JSON type.
enum class McpIdKind : std::uint8_t { kNone = 0, kString, kNumber };

// One tool advertised by a server's tools/list result.
struct McpToolDescriptor {
  std::string name{};
  std::string description{};
  std::string input_schema_json{R"({"type":"object"})"};
  std::string output_schema_json{};
};

// Handshake result of the initialize exchange.
struct McpServerInfo {
  std::string name{};
  std::string version{};
  std::string protocol_version{};
  std::string instructions{};
  bool has_resources{false};
};

// One parsed tools/list page.
struct McpToolsPage {
  std::vector<McpToolDescriptor> tools{};
  std::string next_cursor{};  // Empty when no further page exists.
};

// Result payload of one tools/call.
struct McpCallResult {
  bool is_error{false};
  std::string content_text{};  // Text blocks joined with '\n'.
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::string structured_json{};  // result.structuredContent, raw JSON.
  std::string result_without_meta_json{};  // Full result object without _meta.
  std::string raw_result_json{};           // Full result object text.
};

// One resource advertised by resources/list.
struct McpResourceDescriptor {
  std::string uri{};
  std::string name{};
  std::string title{};
  std::string description{};
  std::string mime_type{};
  std::optional<std::int64_t> size{};
};

// One resource template advertised by resources/templates/list.
struct McpResourceTemplateDescriptor {
  std::string uri_template{};
  std::string name{};
  std::string title{};
  std::string description{};
  std::string mime_type{};
};

// One item returned by resources/read.
struct McpResourceContent {
  std::string uri{};
  std::string mime_type{};
  std::string text{};
  std::string blob{};
  bool is_blob{false};
};

struct McpResourcesPage {
  std::vector<McpResourceDescriptor> resources{};
  std::string next_cursor{};
};

struct McpResourceTemplatesPage {
  std::vector<McpResourceTemplateDescriptor> templates{};
  std::string next_cursor{};
};

struct McpReadResourceResult {
  std::vector<McpResourceContent> contents{};
};

// True for MCP App UI resources (`ui://` scheme or `profile=mcp-app` MIME type)
// that are excluded from model-facing MCP resource listings and reads.
[[nodiscard]] bool IsMcpUiResource(std::string_view uri,
                                   std::string_view mime_type = {}) noexcept;

// One decoded newline-delimited JSON-RPC 2.0 message.
struct McpIncoming {
  enum class Kind : std::uint8_t { kResponse = 0, kRequest, kNotification };

  Kind kind{Kind::kResponse};
  McpIdKind id_kind{McpIdKind::kNone};
  std::string id{};  // Decoded string value or decimal number text.
  bool id_is_null{false};
  std::string method{};       // Requests and notifications.
  std::string params_json{};  // Raw params text (may be empty).
  std::string result_json{};  // Raw result text (responses).
  bool has_error{false};
  std::int64_t error_code{0};
  std::string error_message{};
  std::string error_data_json{};
};

// ---- Encoding (single-line JSON, no trailing newline) ----

namespace detail {

inline constexpr std::string_view kMcpInitPrefix =
    R"({"protocolVersion":"2025-06-18","capabilities":{"roots":{"listChanged":true}},"clientInfo":{"name":"pike","version":")";
inline constexpr std::string_view kMcpInitSuffix = R"("}})";

inline constexpr auto kMcpInitParamsBuf = [] {
  std::array<char, kMcpInitPrefix.size() + pike::kVersion.size() +
                       kMcpInitSuffix.size()>
      buf{};
  std::size_t pos = 0;
  for (const char c : kMcpInitPrefix) buf[pos++] = c;
  for (const char c : pike::kVersion) buf[pos++] = c;
  for (const char c : kMcpInitSuffix) buf[pos++] = c;
  return buf;
}();

}  // namespace detail

// The client's initialize params: the negotiated protocol version, the
// roots capability, and pike's implementation identity. One constant so
// every transport offers the same capability surface byte-for-byte.
inline constexpr std::string_view kMcpInitializeParams{
    detail::kMcpInitParamsBuf.data(), detail::kMcpInitParamsBuf.size()};

// Params objects for the fixed client->server methods: the single place
// the member order and string escaping live, so both transports put the
// same bytes on the wire. Empty text means the params member is absent.

// A tools/list (or resources/list) page request: `{"cursor":...}` from the
// second page on, nothing for the first.
[[nodiscard]] std::string EncodeMcpToolsListParams(
    std::string_view next_cursor);

// A resources/read request: `{"uri":...}`.
[[nodiscard]] std::string EncodeMcpReadResourceParams(std::string_view uri);

// A tools/call request: `arguments_json` follows ValidateMcpArguments (empty
// text means "{}"); `tool_name` is escaped as one JSON string.
[[nodiscard]] McpResult<std::string> EncodeMcpCallToolParams(
    std::string_view tool_name, std::string_view arguments_json);

[[nodiscard]] McpResult<std::string> EncodeMcpRequest(
    std::int64_t id, std::string_view method,
    std::string_view params_json = {});
[[nodiscard]] McpResult<std::string> EncodeMcpNotification(
    std::string_view method, std::string_view params_json = {});
[[nodiscard]] McpResult<std::string> EncodeMcpErrorResponse(
    McpIdKind id_kind, std::string_view id, int code, std::string_view message);

// ---- Decoding ----

// Decodes one complete frame (the trailing newline already removed).
[[nodiscard]] McpResult<McpIncoming> DecodeMcpFrame(std::string_view line);

// Accumulates stream bytes and yields complete newline-delimited frames.
// Frames may be split across arbitrary chunk boundaries; CRLF line endings and
// blank lines are tolerated; a single frame growing past max_frame_bytes fails
// fast with kProtocolError instead of buffering without bound.
class McpFrameDecoder {
 public:
  static constexpr std::size_t kDefaultMaxFrameBytes = kDefaultMaxMcpFrameBytes;

  using FrameCallback = std::function<void(McpIncoming&&)>;

  explicit McpFrameDecoder(std::size_t max_frame_bytes = kDefaultMaxFrameBytes);

  // Feeds bytes and invokes `on_frame` for every complete frame, in order.
  // On a decode error the offending frame is discarded and the error is
  // returned; the decoder keeps the bytes that follow it unparsed.
  [[nodiscard]] McpResult<void> Feed(std::string_view bytes,
                                     const FrameCallback& on_frame);

  [[nodiscard]] std::size_t buffered_bytes() const noexcept {
    return buffer_.size();
  }

 private:
  std::string buffer_{};
  std::size_t max_frame_bytes_{kDefaultMaxFrameBytes};
};

// Parses an initialize result and validates the negotiated protocolVersion.
[[nodiscard]] McpResult<McpServerInfo> ParseInitializeResult(
    std::string_view result_json);

// Validates tools/call arguments: empty text means "{}"; anything else must
// be a JSON object.
[[nodiscard]] McpResult<void> ValidateMcpArguments(
    std::string_view arguments_json);

// Parses a tools/list result payload.
[[nodiscard]] McpResult<McpToolsPage> ParseToolsListResult(
    std::string_view result_json);

// Parses a tools/call result payload. A result whose `isError` is true is a
// successful JSON-RPC exchange carrying a server-declared tool failure.
[[nodiscard]] McpResult<McpCallResult> ParseCallToolResult(
    std::string_view result_json);

// Parses resources/list, resources/templates/list, and resources/read payloads.
[[nodiscard]] McpResult<McpResourcesPage> ParseResourcesListResult(
    std::string_view result_json);
[[nodiscard]] McpResult<McpResourceTemplatesPage>
ParseResourceTemplatesListResult(std::string_view result_json);
[[nodiscard]] McpResult<McpReadResourceResult> ParseReadResourceResult(
    std::string_view result_json);

// True for the kinds that mean the transport must be torn down.
[[nodiscard]] bool IsFatalMcpError(McpErrorKind kind) noexcept;

}  // namespace pike::tools
