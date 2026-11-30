#include <doctest/doctest.h>

#include "McpProtocol.hpp"
#include "pike/support/Result.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::tools::McpErrorKind;
using pike::tools::McpFrameDecoder;
using pike::tools::McpIdKind;
using pike::tools::McpIncoming;

std::string ReadFixture(std::string_view name) {
  const auto content = pike::ReadFileToString(
      std::string{PIKE_TEST_FIXTURE_DIR} + "/mcp/" + std::string{name});
  REQUIRE(content.has_value());
  return *content;
}

std::vector<McpIncoming> DecodeFixture(std::string_view name,
                                       std::size_t chunk) {
  const std::string bytes = ReadFixture(name);
  McpFrameDecoder dec;
  std::vector<McpIncoming> frames;
  for (std::size_t off = 0; off < bytes.size(); off += chunk) {
    const std::size_t n = std::min(chunk, bytes.size() - off);
    REQUIRE(dec.Feed(std::string_view{bytes}.substr(off, n),
                     [&](McpIncoming&& f) { frames.push_back(std::move(f)); })
                .has_value());
  }
  CHECK(dec.buffered_bytes() == 0);
  return frames;
}

}  // namespace

TEST_CASE(
    "MCP protocol: recorded fixtures decode chunk-invariantly across frame "
    "kinds") {
  for (std::size_t chunk :
       {std::size_t{1}, std::size_t{7}, std::size_t{1} << 20}) {
    const auto init = DecodeFixture("initialize_response.jsonl", chunk);
    REQUIRE(init.size() == 1);
    CHECK(init[0].kind == McpIncoming::Kind::kResponse);
    CHECK(init[0].id == "1");
    CHECK(init[0].result_json.find("2025-06-18") != std::string::npos);

    const auto err = DecodeFixture("rpc_error.jsonl", chunk);
    CHECK(err[0].has_error);
    CHECK(err[0].error_code == -32602);
    CHECK(err[0].error_data_json == R"({"detail":"missing text"})");

    const auto p2 = DecodeFixture("tools_list_page2.jsonl", chunk);
    const auto parsed_p2 = pike::tools::ParseToolsListResult(p2[0].result_json);
    REQUIRE(parsed_p2.has_value());
    CHECK(parsed_p2->tools[0].name == "fail_tool");

    const auto ct = DecodeFixture("call_tool_text.jsonl", chunk);
    CHECK(pike::tools::ParseCallToolResult(ct[0].result_json)->content_text ==
          "echo: hello\nsecond block");

    const auto ce = DecodeFixture("call_tool_is_error.jsonl", chunk);
    CHECK(pike::tools::ParseCallToolResult(ce[0].result_json)->is_error);

    CHECK(DecodeFixture("server_notification.jsonl", chunk)[0].kind ==
          McpIncoming::Kind::kNotification);
    const auto req = DecodeFixture("server_request.jsonl", chunk);
    CHECK(req[0].kind == McpIncoming::Kind::kRequest);
    CHECK(req[0].id == "srv-9");
    CHECK(req[0].method == "roots/list");
  }

  // Null id error stays kResponse; mixed stream + CRLF preserve order.
  const auto null_id = DecodeFixture("null_id_error.jsonl", 5);
  CHECK(null_id[0].kind == McpIncoming::Kind::kResponse);
  CHECK(null_id[0].id_is_null);
  CHECK(DecodeFixture("mixed_stream.jsonl", 3).size() == 3);

  // Malformed fixtures & frames return kProtocolError; bad frame retains
  // trailing valid frame.
  for (const char* fx : {"malformed_garbage.jsonl", "wrong_jsonrpc.jsonl",
                         "response_both_result_and_error.jsonl",
                         "response_neither_result_nor_error.jsonl"}) {
    McpFrameDecoder dec;
    CHECK(dec.Feed(ReadFixture(fx), [](McpIncoming&&) {}).error().kind ==
          McpErrorKind::kProtocolError);
  }
  for (
      const char* bad : {
          R"({"jsonrpc":"1.0","id":2,"result":{}})",
          R"({"jsonrpc":"2.0","id":3,"result":{},"error":{"code":-1,"message":"both"}})",
          R"({"jsonrpc":"2.0","id":4})",
          R"({"jsonrpc":"2.0","id":null,"method":"tools/list"})",
          R"({"jsonrpc":"2.0","id":5,"error":{"message":"no code"}})",
          R"([{"jsonrpc":"2.0"}])",
      }) {
    CHECK(pike::tools::DecodeMcpFrame(bad).error().kind ==
          McpErrorKind::kProtocolError);
  }

  // Frame size ceiling & recovery after bad frame.
  McpFrameDecoder cap_dec(32);
  CHECK(cap_dec.Feed(std::string(33, 'x'), [](McpIncoming&&) {}).error().kind ==
        McpErrorKind::kProtocolError);
  McpFrameDecoder rec;
  std::vector<std::string> ids;
  CHECK_FALSE(rec.Feed("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":}\n"
                       "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}}\r\n",
                       [&](McpIncoming&& f) { ids.push_back(f.id); })
                  .has_value());
  REQUIRE(
      rec.Feed("", [&](McpIncoming&& f) { ids.push_back(f.id); }).has_value());
  CHECK(ids == std::vector<std::string>{"2"});
}

TEST_CASE(
    "MCP protocol: encoders, payload parsers, and runtime error projection") {
  CHECK(
      *pike::tools::EncodeMcpRequest(3, "tools/call", R"({"name":"echo"})") ==
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo"}})");
  CHECK(*pike::tools::EncodeMcpNotification("notifications/initialized") ==
        R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
  CHECK(
      *pike::tools::EncodeMcpErrorResponse(
          McpIdKind::kString, "s9", pike::tools::kMcpMethodNotFound, "nope") ==
      R"({"jsonrpc":"2.0","id":"s9","error":{"code":-32601,"message":"nope"}})");
  CHECK_FALSE(
      pike::tools::EncodeMcpRequest(1, "tools/list", "[1,2]").has_value());
  CHECK_FALSE(pike::tools::EncodeMcpRequest(1, "").has_value());

  const auto p1 = pike::tools::ParseToolsListResult(
      R"({"tools":[{"name":"echo","inputSchema":{"type":"object","properties":{"t":{"type":"string"}}}},{"name":"bare"}],"nextCursor":"p2"})");
  REQUIRE(p1.has_value());
  CHECK(p1->tools[1].input_schema_json == R"({"type":"object"})");
  CHECK(p1->next_cursor == "p2");
  CHECK_FALSE(
      pike::tools::ParseToolsListResult(R"({"tools":[{"name":"bad name!"}]})")
          .has_value());
  CHECK_FALSE(pike::tools::ParseToolsListResult("{}").has_value());

  const auto st = pike::tools::ParseCallToolResult(
      R"({"content":[],"structuredContent":{"temp":21.5}})");
  CHECK(st->structured_json == R"({"temp":21.5})");
  CHECK_FALSE(
      pike::tools::ParseCallToolResult(R"({"content":[],"isError":"yes"})")
          .has_value());

  // Error projection & fatality classification.
  CHECK(pike::tools::McpProtocolError{
            .kind = McpErrorKind::kTimeout, .message = "t", .server = "f"}
            .ToError()
            .code == pike::ErrorCode::kTimeout);
  CHECK(pike::tools::McpProtocolError{.kind = McpErrorKind::kTransportClosed}
            .ToError()
            .code == pike::ErrorCode::kSubprocessFailed);
  const auto rem =
      pike::tools::McpProtocolError{.kind = McpErrorKind::kRemoteError,
                                    .message = "bad",
                                    .json_rpc_code = -32602}
          .ToError();
  CHECK(rem.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(rem.sys_or_http_code == -32602);
  CHECK(pike::tools::IsFatalMcpError(McpErrorKind::kProtocolError));
  CHECK(pike::tools::IsFatalMcpError(McpErrorKind::kTransportClosed));
  CHECK_FALSE(pike::tools::IsFatalMcpError(McpErrorKind::kTimeout));
  CHECK_FALSE(pike::tools::IsFatalMcpError(McpErrorKind::kRemoteError));
}
