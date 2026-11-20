#include <doctest/doctest.h>

#include <pike/tools/McpProtocol.hpp>

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::tools::McpCallResult;
using pike::tools::McpErrorKind;
using pike::tools::McpFrameDecoder;
using pike::tools::McpIdKind;
using pike::tools::McpIncoming;
using pike::tools::McpToolDescriptor;
using pike::tools::McpToolsPage;

std::string FixturePath(std::string_view name) {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mcp/" + std::string{name};
}

std::string ReadFixture(std::string_view name) {
  const std::string path = FixturePath(name);
  std::FILE* file = std::fopen(path.c_str(), "rb");
  REQUIRE(file != nullptr);
  std::string content;
  char buffer[4096];
  while (const std::size_t n = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, n);
  }
  std::fclose(file);
  return content;
}

// Feeds a fixture through the decoder at a fixed chunk size and returns every
// decoded frame, proving framing is chunk-boundary invariant.
std::vector<McpIncoming> DecodeFixture(std::string_view name,
                                       std::size_t chunk_size) {
  const std::string bytes = ReadFixture(name);
  McpFrameDecoder decoder;
  std::vector<McpIncoming> frames;
  for (std::size_t offset = 0; offset < bytes.size();) {
    const std::size_t n = std::min(chunk_size, bytes.size() - offset);
    const auto status = decoder.Feed(
        std::string_view{bytes}.substr(offset, n),
        [&frames](McpIncoming&& frame) { frames.push_back(std::move(frame)); });
    REQUIRE(status.has_value());
    offset += n;
  }
  CHECK(decoder.buffered_bytes() == 0);
  return frames;
}

}  // namespace

TEST_CASE(
    "MCP framing decodes recorded JSON-RPC frames at 1-, 7-, and whole-chunk "
    "sizes") {
  for (const std::size_t chunk :
       {std::size_t{1}, std::size_t{7}, std::size_t{1} << 20}) {
    CAPTURE(chunk);

    const std::vector<McpIncoming> init =
        DecodeFixture("initialize_response.jsonl", chunk);
    REQUIRE(init.size() == 1);
    CHECK(init[0].kind == McpIncoming::Kind::kResponse);
    CHECK(init[0].id_kind == McpIdKind::kNumber);
    CHECK(init[0].id == "1");
    CHECK(!init[0].has_error);
    CHECK(init[0].result_json.find("\"protocolVersion\":\"2025-06-18\"") !=
          std::string::npos);
    CHECK(init[0].result_json.find("\"name\":\"fixture-mcp\"") !=
          std::string::npos);

    const std::vector<McpIncoming> page1 =
        DecodeFixture("tools_list_page1.jsonl", chunk);
    REQUIRE(page1.size() == 1);
    CHECK(page1[0].kind == McpIncoming::Kind::kResponse);
    CHECK(page1[0].result_json.find("\"nextCursor\":\"page-2\"") !=
          std::string::npos);

    const std::vector<McpIncoming> error =
        DecodeFixture("rpc_error.jsonl", chunk);
    REQUIRE(error.size() == 1);
    CHECK(error[0].has_error);
    CHECK(error[0].id == "7");
    CHECK(error[0].error_code == -32602);
    CHECK(error[0].error_message == "Invalid params");
    CHECK(error[0].error_data_json == R"({"detail":"missing text"})");
  }
}

TEST_CASE(
    "MCP recorded fixtures drive the full decode and payload-parse surface") {
  for (const std::size_t chunk :
       {std::size_t{1}, std::size_t{7}, std::size_t{1} << 20}) {
    CAPTURE(chunk);

    const std::vector<McpIncoming> page2 =
        DecodeFixture("tools_list_page2.jsonl", chunk);
    REQUIRE(page2.size() == 1);
    const auto parsed_page2 =
        pike::tools::ParseToolsListResult(page2[0].result_json);
    REQUIRE(parsed_page2.has_value());
    REQUIRE(parsed_page2->tools.size() == 1);
    CHECK(parsed_page2->tools[0].name == "fail_tool");
    CHECK(parsed_page2->next_cursor.empty());

    const std::vector<McpIncoming> call_text =
        DecodeFixture("call_tool_text.jsonl", chunk);
    REQUIRE(call_text.size() == 1);
    const auto parsed_text =
        pike::tools::ParseCallToolResult(call_text[0].result_json);
    REQUIRE(parsed_text.has_value());
    CHECK(!parsed_text->is_error);
    CHECK(parsed_text->content_text == "echo: hello\nsecond block");

    const std::vector<McpIncoming> call_error =
        DecodeFixture("call_tool_is_error.jsonl", chunk);
    REQUIRE(call_error.size() == 1);
    const auto parsed_error =
        pike::tools::ParseCallToolResult(call_error[0].result_json);
    REQUIRE(parsed_error.has_value());
    CHECK(parsed_error->is_error);
    CHECK(parsed_error->content_text == "tool exploded");

    const std::vector<McpIncoming> notification =
        DecodeFixture("server_notification.jsonl", chunk);
    REQUIRE(notification.size() == 1);
    CHECK(notification[0].kind == McpIncoming::Kind::kNotification);

    const std::vector<McpIncoming> request =
        DecodeFixture("server_request.jsonl", chunk);
    REQUIRE(request.size() == 1);
    CHECK(request[0].kind == McpIncoming::Kind::kRequest);
    CHECK(request[0].id_kind == McpIdKind::kString);
    CHECK(request[0].id == "srv-9");
    CHECK(request[0].method == "roots/list");
    CHECK(request[0].params_json == "{}");
  }

  // Recorded malformed envelopes must fail with the structured protocol error
  // rather than yielding a half-valid frame.
  for (const char* fixture : {"malformed_garbage.jsonl", "wrong_jsonrpc.jsonl",
                              "response_both_result_and_error.jsonl",
                              "response_neither_result_nor_error.jsonl"}) {
    CAPTURE(fixture);
    McpFrameDecoder decoder;
    const std::string bytes = ReadFixture(fixture);
    const auto status = decoder.Feed(bytes, [](McpIncoming&&) {});
    CHECK(!status.has_value());
    if (!status.has_value()) {
      CHECK(status.error().kind == McpErrorKind::kProtocolError);
    }
  }

  // A frame with a non-portable tool name decodes but fails payload parsing.
  const std::vector<McpIncoming> invalid =
      DecodeFixture("tools_list_invalid_name.jsonl", 4);
  REQUIRE(invalid.size() == 1);
  const auto parsed_invalid =
      pike::tools::ParseToolsListResult(invalid[0].result_json);
  CHECK(!parsed_invalid.has_value());
  if (!parsed_invalid.has_value()) {
    CHECK(parsed_invalid.error().kind == McpErrorKind::kProtocolError);
  }
}

TEST_CASE(
    "MCP framing classifies notifications and server requests distinctly") {
  auto notification = pike::tools::DecodeMcpFrame(
      R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})");
  REQUIRE(notification.has_value());
  CHECK(notification->kind == McpIncoming::Kind::kNotification);
  CHECK(notification->id_kind == McpIdKind::kNone);
  CHECK(notification->method == "notifications/tools/list_changed");
  CHECK(notification->params_json.empty());

  auto request = pike::tools::DecodeMcpFrame(
      R"({"jsonrpc":"2.0","id":"srv-9","method":"roots/list","params":{}})");
  REQUIRE(request.has_value());
  CHECK(request->kind == McpIncoming::Kind::kRequest);
  CHECK(request->id_kind == McpIdKind::kString);
  CHECK(request->id == "srv-9");
  CHECK(request->method == "roots/list");
  CHECK(request->params_json == "{}");

  // A null id on an error response is the JSON-RPC shape for "could not
  // determine the request id"; it stays a response, not a notification.
  const std::vector<McpIncoming> null_id =
      DecodeFixture("null_id_error.jsonl", 5);
  REQUIRE(null_id.size() == 1);
  CHECK(null_id[0].kind == McpIncoming::Kind::kResponse);
  CHECK(null_id[0].id_is_null);
  CHECK(null_id[0].has_error);
  CHECK(null_id[0].error_code == -32700);
}

TEST_CASE(
    "MCP framing rejects malformed frames with structured protocol errors") {
  const auto garbage =
      pike::tools::DecodeMcpFrame(R"({"jsonrpc":"2.0","id":2,"result":)");
  REQUIRE(!garbage.has_value());
  if (!garbage.has_value()) {
    CHECK(garbage.error().kind == McpErrorKind::kProtocolError);
    CHECK(garbage.error().message.find("malformed JSON-RPC frame") !=
          std::string::npos);
    CHECK(garbage.error().ToError().code == pike::ErrorCode::kProtocolError);
  }

  const std::vector<std::string> invalid_frames{
      R"({"jsonrpc":"1.0","id":2,"result":{}})",
      R"({"id":2,"result":{}})",
      R"({"jsonrpc":"2.0","id":3,"result":{},"error":{"code":-1,"message":"both"}})",
      R"({"jsonrpc":"2.0","id":4})",
      R"({"jsonrpc":"2.0","id":null,"method":"tools/list"})",
      R"({"jsonrpc":"2.0","result":{}})",
      R"({"jsonrpc":"2.0","id":5,"error":{"message":"missing code"}})",
      R"({"jsonrpc":"2.0","id":5,"error":{"code":-1}})",
      R"([{"jsonrpc":"2.0"}])",
  };
  for (const std::string& frame : invalid_frames) {
    CAPTURE(frame);
    const auto decoded = pike::tools::DecodeMcpFrame(frame);
    CHECK(!decoded.has_value());
    if (!decoded.has_value()) {
      CHECK(decoded.error().kind == McpErrorKind::kProtocolError);
    }
  }
}

TEST_CASE(
    "MCP frame decoder tolerates CRLF, blank lines, and reproduces frame "
    "order") {
  const std::vector<McpIncoming> frames =
      DecodeFixture("mixed_stream.jsonl", 3);
  REQUIRE(frames.size() == 3);
  CHECK(frames[0].kind == McpIncoming::Kind::kResponse);
  CHECK(frames[0].id == "1");
  CHECK(frames[1].kind == McpIncoming::Kind::kNotification);
  CHECK(frames[1].method == "notifications/tools/list_changed");
  CHECK(frames[2].kind == McpIncoming::Kind::kResponse);
  CHECK(frames[2].id == "2");
  CHECK(frames[2].result_json == R"({"tools":[]})");

  // Explicit CRLF variant of the same wire shape.
  McpFrameDecoder decoder;
  std::vector<std::string> ids;
  const std::string crlf =
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\r\n"
      "\r\n"
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}}\r\n";
  REQUIRE(
      decoder
          .Feed(crlf, [&ids](McpIncoming&& frame) { ids.push_back(frame.id); })
          .has_value());
  CHECK(ids == std::vector<std::string>{"1", "2"});
}

TEST_CASE(
    "MCP frame decoder fails fast when a frame exceeds its byte ceiling") {
  McpFrameDecoder decoder(32);
  int frames = 0;
  const auto status = decoder.Feed(std::string(33, 'x'),
                                   [&frames](McpIncoming&&) { ++frames; });
  REQUIRE(!status.has_value());
  CHECK(status.error().kind == McpErrorKind::kProtocolError);
  CHECK(status.error().message.find("exceeded 32 bytes") != std::string::npos);
  CHECK(frames == 0);
  CHECK(decoder.buffered_bytes() == 0);
}

TEST_CASE(
    "MCP framing surfaces the offending frame and keeps decoding after it") {
  // A malformed frame must not poison the whole stream: the decoder reports
  // the error and retains only the bytes that followed the bad frame.
  McpFrameDecoder decoder;
  std::vector<std::string> ids;
  const auto status = decoder.Feed(
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":}\n"
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}}\n",
      [&ids](McpIncoming&& frame) { ids.push_back(frame.id); });
  REQUIRE(!status.has_value());
  CHECK(status.error().kind == McpErrorKind::kProtocolError);
  CHECK(ids.empty());
  // The valid frame that followed the bad one was retained, not discarded.
  REQUIRE(
      decoder.Feed("", [&ids](McpIncoming&& frame) { ids.push_back(frame.id); })
          .has_value());
  CHECK(ids == std::vector<std::string>{"2"});
}

TEST_CASE(
    "MCP encoders emit single-line JSON-RPC 2.0 frames with validated params") {
  const auto request = pike::tools::EncodeMcpRequest(
      3, "tools/call", R"({"name":"echo","arguments":{"text":"hi"}})");
  REQUIRE(request.has_value());
  CHECK(
      *request ==
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hi"}}})");
  CHECK(request->find('\n') == std::string::npos);

  const auto notification =
      pike::tools::EncodeMcpNotification("notifications/initialized");
  REQUIRE(notification.has_value());
  CHECK(*notification ==
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})");

  const auto error = pike::tools::EncodeMcpErrorResponse(
      McpIdKind::kString, "srv-9", pike::tools::kMcpMethodNotFound,
      "method \"roots/list\" is not supported");
  REQUIRE(error.has_value());
  CHECK(
      *error ==
      R"({"jsonrpc":"2.0","id":"srv-9","error":{"code":-32601,"message":"method \"roots/list\" is not supported"}})");

  const auto bad_params =
      pike::tools::EncodeMcpRequest(1, "tools/list", "[1,2]");
  CHECK(!bad_params.has_value());
  if (!bad_params.has_value()) {
    CHECK(bad_params.error().kind == McpErrorKind::kProtocolError);
  }

  const auto bad_json = pike::tools::EncodeMcpRequest(1, "tools/list", "{oops");
  CHECK(!bad_json.has_value());
  if (!bad_json.has_value()) {
    CHECK(bad_json.error().kind == McpErrorKind::kProtocolError);
  }

  const auto empty_method = pike::tools::EncodeMcpRequest(1, "");
  CHECK(!empty_method.has_value());
  if (!empty_method.has_value()) {
    CHECK(empty_method.error().kind == McpErrorKind::kProtocolError);
  }
}

TEST_CASE("MCP tools/list parsing preserves raw input schemas and pagination") {
  const auto page1 = pike::tools::ParseToolsListResult(
      R"({"tools":[{"name":"echo","description":"Echo the supplied text back.","inputSchema":{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]}},{"name":"add","inputSchema":{"type":"object"}}],"nextCursor":"page-2"})");
  REQUIRE(page1.has_value());
  REQUIRE(page1->tools.size() == 2);
  CHECK(page1->tools[0].name == "echo");
  CHECK(page1->tools[0].description == "Echo the supplied text back.");
  CHECK(
      page1->tools[0].input_schema_json ==
      R"({"type":"object","properties":{"text":{"type":"string"}},"required":["text"]})");
  CHECK(page1->tools[1].name == "add");
  CHECK(page1->tools[1].input_schema_json == R"({"type":"object"})");
  CHECK(page1->next_cursor == "page-2");

  const auto page2 =
      pike::tools::ParseToolsListResult(R"({"tools":[{"name":"fail_tool"}]})");
  REQUIRE(page2.has_value());
  REQUIRE(page2->tools.size() == 1);
  CHECK(page2->tools[0].input_schema_json == R"({"type":"object"})");
  CHECK(page2->next_cursor.empty());

  const auto invalid_name =
      pike::tools::ParseToolsListResult(R"({"tools":[{"name":"bad name!"}]})");
  CHECK(!invalid_name.has_value());
  if (!invalid_name.has_value()) {
    CHECK(invalid_name.error().kind == McpErrorKind::kProtocolError);
  }

  const auto missing_tools = pike::tools::ParseToolsListResult("{}");
  CHECK(!missing_tools.has_value());
  if (!missing_tools.has_value()) {
    CHECK(missing_tools.error().kind == McpErrorKind::kProtocolError);
  }
}

TEST_CASE(
    "MCP tools/call parsing joins text blocks and preserves server-declared "
    "failures") {
  const auto ok = pike::tools::ParseCallToolResult(
      R"({"content":[{"type":"text","text":"echo: hello"},{"type":"image","data":"...","mimeType":"image/png"},{"type":"text","text":"second block"}],"isError":false})");
  REQUIRE(ok.has_value());
  CHECK(!ok->is_error);
  CHECK(ok->content_text == "echo: hello\nsecond block");
  CHECK(ok->raw_result_json.find("\"type\":\"image\"") != std::string::npos);

  const auto failed = pike::tools::ParseCallToolResult(
      R"({"content":[{"type":"text","text":"tool exploded"}],"isError":true})");
  REQUIRE(failed.has_value());
  CHECK(failed->is_error);
  CHECK(failed->content_text == "tool exploded");

  const auto structured = pike::tools::ParseCallToolResult(
      R"({"content":[],"structuredContent":{"temperature":21.5}})");
  REQUIRE(structured.has_value());
  CHECK(structured->structured_json == R"({"temperature":21.5})");

  const auto bad_is_error =
      pike::tools::ParseCallToolResult(R"({"content":[],"isError":"yes"})");
  CHECK(!bad_is_error.has_value());
  if (!bad_is_error.has_value()) {
    CHECK(bad_is_error.error().kind == McpErrorKind::kProtocolError);
  }
}

TEST_CASE("MCP protocol errors project onto the runtime error vocabulary") {
  pike::tools::McpProtocolError timeout{.kind = McpErrorKind::kTimeout,
                                        .server = "fake"};
  timeout.message = "tools/call timed out after 25ms";
  const pike::Error timeout_error = timeout.ToError();
  CHECK(timeout_error.code == pike::ErrorCode::kTimeout);
  CHECK(timeout_error.message == "fake: tools/call timed out after 25ms");

  pike::tools::McpProtocolError closed{.kind = McpErrorKind::kTransportClosed,
                                       .server = "fake"};
  closed.message = "server exited";
  CHECK(closed.ToError().code == pike::ErrorCode::kSubprocessFailed);

  pike::tools::McpProtocolError remote{.kind = McpErrorKind::kRemoteError,
                                       .server = "fake",
                                       .json_rpc_code = -32602};
  remote.message = "Invalid params";
  const pike::Error remote_error = remote.ToError();
  CHECK(remote_error.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(remote_error.sys_or_http_code == -32602);

  CHECK(pike::tools::IsFatalMcpError(McpErrorKind::kProtocolError));
  CHECK(pike::tools::IsFatalMcpError(McpErrorKind::kTransportClosed));
  CHECK(!pike::tools::IsFatalMcpError(McpErrorKind::kTimeout));
  CHECK(!pike::tools::IsFatalMcpError(McpErrorKind::kRemoteError));
}
