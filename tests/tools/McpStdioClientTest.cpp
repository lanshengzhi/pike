#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include "ConversationHistory.hpp"
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include "McpProtocol.hpp"
#include "McpStdioClient.hpp"
#include <pike/tools/ToolPipeline.hpp>

#include "../session/SessionTestFixture.hpp"
#include "ToolsTestHelpers.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <time.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;

using pike::tools::McpErrorKind;
using pike::tools::McpServerConfig;
using pike::tools::McpStdioClient;
using pike::tools::ToolPipeline;

std::string ServerBin() { return PIKE_FAKE_MCP_SERVER_BIN; }

McpServerConfig Config(std::string mode, std::string name = "fake") {
  McpServerConfig config;
  config.name = std::move(name);
  config.argv = {ServerBin(), std::move(mode)};
  config.initialize_timeout = 5000ms;
  config.request_timeout = 5000ms;
  return config;
}

bool HasLine(const std::vector<std::string>& lines, std::string_view needle) {
  for (const std::string& line : lines) {
    if (line.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

std::size_t IndexOfLine(const std::vector<std::string>& lines,
                        std::string_view needle) {
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (lines[i].find(needle) != std::string::npos) {
      return i;
    }
  }
  return std::string::npos;
}

// The fake server logs its pid to stderr at startup so lifecycle tests can
// verify that the process group was really terminated.
long LoggedPid(const std::vector<std::string>& lines) {
  for (const std::string& line : lines) {
    const std::size_t pos = line.find("pid=");
    if (pos == std::string::npos) {
      continue;
    }
    return std::strtol(line.c_str() + pos + 4, nullptr, 10);
  }
  return -1;
}

bool ProcessIsGone(long pid) {
  const std::string path = "/proc/" + std::to_string(pid) + "/stat";
  std::FILE* file = std::fopen(path.c_str(), "re");
  if (file == nullptr) {
    return true;
  }
  char buffer[512];
  const std::size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  std::fclose(file);
  buffer[n] = '\0';
  const char* rparen = std::strrchr(buffer, ')');
  if (rparen == nullptr || rparen[1] == '\0' || rparen[2] == '\0') {
    return true;
  }
  return rparen[2] == 'Z' || rparen[2] == 'X';
}

void SleepMs(int ms) {
  timespec ts{.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
  (void)::nanosleep(&ts, nullptr);
}

// Runs the reactor briefly so every byte already sitting in the server's
// stderr pipe is captured. Level-triggered readiness drains it before the
// timer fires, so diagnostics assertions never race a response pump.
void PumpLoop(pike::EventLoop& loop, std::chrono::milliseconds window = 5ms) {
  const pike::OpId probe = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(window,
                                [&loop, probe] { loop.Complete(probe); });
  REQUIRE(loop.RunUntil(probe, pike::EventLoop::Now() + 2s).has_value());
}

bool WaitProcessGone(long pid, std::chrono::milliseconds grace) {
  const auto deadline = std::chrono::steady_clock::now() + grace;
  while (std::chrono::steady_clock::now() < deadline) {
    if (ProcessIsGone(pid)) {
      return true;
    }
    SleepMs(5);
  }
  return ProcessIsGone(pid);
}

}  // namespace

TEST_CASE(
    "MCP stdio client performs initialize -> initialized -> tools/list and "
    "captures stderr") {
  pike::EventLoop loop;
  McpStdioClient client(loop);

  const auto started =
      pike::test::StartMcpStdioSync(loop, client, Config("normal"));
  REQUIRE(started.has_value());
  CHECK(client.Running());
  CHECK(client.ServerName() == "fake");
  CHECK(client.Info().name == "fake-mcp");
  CHECK(client.Info().version == "1.0.0");
  CHECK(client.Info().protocol_version == "2025-06-18");

  REQUIRE(client.Tools().size() == 2);
  CHECK(client.Tools()[0].name == "echo");
  CHECK(client.Tools()[0].description == "Echo the params JSON back.");
  CHECK(client.Tools()[0].input_schema_json.find("\"text\"") !=
        std::string::npos);
  CHECK(client.Tools()[1].name == "fail_tool");

  // The fake server logs every request to stderr as it reads it, so the
  // captured diagnostics are independent evidence of the required handshake
  // order and that stderr never leaks into the protocol stream. The fake
  // server writes each log line before its response, so one drain captures
  // the complete handshake history.
  PumpLoop(loop);
  const std::vector<std::string>& diagnostics = client.StderrLines();
  const std::size_t initialize = IndexOfLine(diagnostics, "request initialize");
  const std::size_t initialized =
      IndexOfLine(diagnostics, "request notifications/initialized");
  const std::size_t list = IndexOfLine(diagnostics, "request tools/list");
  REQUIRE(initialize != std::string::npos);
  REQUIRE(initialized != std::string::npos);
  REQUIRE(list != std::string::npos);
  CHECK(initialize < initialized);
  CHECK(initialized < list);
  CHECK(HasLine(diagnostics, "fake-mcp: ready"));

  client.Stop();
  CHECK(!client.Running());
}

TEST_CASE("MCP stdio client Stop terminates the server process") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("normal"))
              .has_value());
  PumpLoop(loop);

  const long pid = LoggedPid(client.StderrLines());
  REQUIRE(pid > 0);
  CHECK(!ProcessIsGone(pid));

  client.Stop(500ms);
  PumpLoop(loop, 50ms);
  CHECK(!client.Running());
  PumpLoop(loop, 50ms);
  CHECK(WaitProcessGone(pid, 2s));
}

TEST_CASE("MCP stdio client follows tools/list pagination cursors") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(
      pike::test::StartMcpStdioSync(loop, client, Config("paged")).has_value());

  REQUIRE(client.Tools().size() == 2);
  CHECK(client.Tools()[0].name == "echo");
  CHECK(client.Tools()[1].name == "add");
  CHECK(client.Tools()[1].input_schema_json.find("\"a\"") != std::string::npos);
  PumpLoop(loop);
  CHECK(HasLine(client.StderrLines(), "request tools/list cursor"));

  client.Stop();
}

TEST_CASE("MCP stdio client accepts a server with no tools") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("no-tools"))
              .has_value());
  CHECK(client.Running());
  CHECK(client.Tools().empty());
  client.Stop();
}

TEST_CASE("MCP stdio client round-trips tools/call arguments and tool errors") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("normal"))
              .has_value());

  const auto echoed =
      pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hello"})");
  REQUIRE(echoed.has_value());
  CHECK(!echoed->is_error);
  // The fake server reflects the raw params object it received: this is the
  // exact newline-delimited tools/call payload that crossed the pipe.
  CHECK(echoed->content_text ==
        R"({"name":"echo","arguments":{"text":"hello"}})");
  CHECK(echoed->raw_result_json.find("\"isError\":false") != std::string::npos);

  const auto failed =
      pike::test::CallMcpToolSync(loop, client, "fail_tool", "{}");
  REQUIRE(failed.has_value());
  CHECK(failed->is_error);
  CHECK(failed->content_text == "boom");

  // An empty arguments payload is normalized to an empty JSON object.
  const auto empty = pike::test::CallMcpToolSync(loop, client, "echo", "");
  REQUIRE(empty.has_value());
  CHECK(empty->content_text == R"({"name":"echo","arguments":{}})");

  // Non-object arguments are rejected before they reach the wire.
  const auto bad = pike::test::CallMcpToolSync(loop, client, "echo", "[1,2]");
  REQUIRE(!bad.has_value());
  CHECK(bad.error().kind == McpErrorKind::kProtocolError);
  CHECK(client.Running());

  client.Stop();
}

TEST_CASE(
    "MCP stdio client surfaces JSON-RPC error objects as structured remote "
    "errors") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("rpc-error"))
              .has_value());

  const auto called =
      pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hi"})");
  REQUIRE(!called.has_value());
  CHECK(called.error().kind == McpErrorKind::kRemoteError);
  CHECK(called.error().json_rpc_code == -32602);
  CHECK(called.error().message == "Invalid params");
  CHECK(called.error().json_rpc_data.find("missing text") != std::string::npos);
  const pike::Error runtime = called.error().ToError();
  CHECK(runtime.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(runtime.sys_or_http_code == -32602);
  // A remote tool error is not a transport failure: the server stays usable.
  CHECK(client.Running());

  client.Stop();
}

TEST_CASE(
    "MCP stdio client reports malformed frames as structured protocol errors") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  const auto started =
      pike::test::StartMcpStdioSync(loop, client, Config("malformed-list"));
  REQUIRE(!started.has_value());
  CHECK(started.error().kind == McpErrorKind::kProtocolError);
  CHECK(started.error().message.find("malformed JSON-RPC frame") !=
        std::string::npos);
  CHECK(started.error().ToError().code == pike::ErrorCode::kProtocolError);
  CHECK(!client.Running());
  client.Stop();
}

TEST_CASE(
    "MCP stdio client reports a malformed tools/call response as a protocol "
    "error") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("malformed-call"))
              .has_value());

  const auto called = pike::test::CallMcpToolSync(loop, client, "echo", "{}");
  REQUIRE(!called.has_value());
  CHECK(called.error().kind == McpErrorKind::kProtocolError);
  CHECK(called.error().message.find("malformed JSON-RPC frame") !=
        std::string::npos);
  CHECK(called.error().ToError().code == pike::ErrorCode::kProtocolError);
  // A malformed frame poisons the stream: the server is torn down.
  CHECK(!client.Running());
  const auto after = pike::test::CallMcpToolSync(loop, client, "echo", "{}");
  REQUIRE(!after.has_value());
  CHECK(after.error().kind == McpErrorKind::kTransportClosed);
  client.Stop();
}

TEST_CASE(
    "MCP stdio client reports a server crash as a transport-closed error") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("crash-call"))
              .has_value());
  PumpLoop(loop);

  const long pid = LoggedPid(client.StderrLines());
  const auto called = pike::test::CallMcpToolSync(loop, client, "echo", "{}");
  REQUIRE(!called.has_value());
  CHECK(called.error().kind == McpErrorKind::kTransportClosed);
  CHECK(called.error().message.find("exited with code 3") != std::string::npos);
  CHECK(!client.Running());

  // A stopped client rejects further calls instead of hanging the reactor.
  const auto after = pike::test::CallMcpToolSync(loop, client, "echo", "{}");
  REQUIRE(!after.has_value());
  CHECK(after.error().kind == McpErrorKind::kTransportClosed);
  client.Stop(50ms);
  PumpLoop(loop, 100ms);
  if (pid > 0) {
    CHECK(WaitProcessGone(pid, 2s));
  }
}

TEST_CASE(
    "MCP stdio client fails Start when the server crashes during initialize") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  const auto started =
      pike::test::StartMcpStdioSync(loop, client, Config("crash-on-init"));
  REQUIRE(!started.has_value());
  CHECK(started.error().kind == McpErrorKind::kTransportClosed);
  CHECK(!client.Running());
  client.Stop();
}

TEST_CASE(
    "MCP stdio client times out a hung tools/call without hanging the "
    "reactor") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("slow-call"))
              .has_value());
  PumpLoop(loop);

  const long pid = LoggedPid(client.StderrLines());
  const auto begin = std::chrono::steady_clock::now();
  const auto called =
      pike::test::CallMcpToolSync(loop, client, "echo", "{}", 50ms);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  REQUIRE(!called.has_value());
  CHECK(called.error().kind == McpErrorKind::kTimeout);
  CHECK(called.error().ToError().code == pike::ErrorCode::kTimeout);
  CHECK(called.error().message.find("timed out after 50ms") !=
        std::string::npos);
  CHECK(elapsed >= 45ms);
  CHECK(elapsed < 2s);
  // The timed-out request is still an independent request: the transport is
  // not torn down, so a later call can time out again rather than deadlock.
  CHECK(client.Running());

  // The reactor is still healthy after the timeout: a timer and subsequent
  // RunUntil pump complete normally.
  const pike::OpId probe = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(10ms, [&loop, probe] { loop.Complete(probe); });
  REQUIRE(loop.RunUntil(probe, pike::EventLoop::Now() + 2s).has_value());

  client.Stop(50ms);
  PumpLoop(loop, 100ms);
  if (pid > 0) {
    CHECK(WaitProcessGone(pid, 2s));
  }
}

TEST_CASE(
    "MCP stdio client rejects an unsupported negotiated protocol version") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  const auto started =
      pike::test::StartMcpStdioSync(loop, client, Config("bad-version"));
  REQUIRE(!started.has_value());
  CHECK(started.error().kind == McpErrorKind::kProtocolError);
  CHECK(started.error().message.find(
            "unsupported protocol version '1999-01-01'") != std::string::npos);
  CHECK(!client.Running());
  client.Stop();
}

TEST_CASE(
    "MCP stdio client answers server-initiated requests with "
    "method-not-found") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("server-request"))
              .has_value());
  // The fake server sends roots/list right after the initialize response and
  // logs the client's JSON-RPC error reply. The client writes that reply while
  // pumping initialize, so one drain observes it deterministically.
  PumpLoop(loop);
  CHECK(HasLine(client.StderrLines(), "server-request-reply -32601"));
  client.Stop();
}

TEST_CASE("MCP stdio client bounds captured stderr diagnostics") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  McpServerConfig config = Config("oversized-stderr");
  config.max_stderr_bytes = 4096;
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, config).has_value());
  // Stop pumps until the child exits, guaranteeing every stderr byte has been
  // captured before the tail is inspected.
  client.Stop(500ms);
  PumpLoop(loop, 50ms);

  const std::vector<std::string>& diagnostics = client.StderrLines();
  std::size_t total = 0;
  for (const std::string& line : diagnostics) {
    total += line.size() + 1;
  }
  CHECK(total <= config.max_stderr_bytes);
  CHECK(!diagnostics.empty());
  CHECK(HasLine(diagnostics, "fake-mcp: ready"));
  CHECK(HasLine(diagnostics, "pid="));
  // The cap keeps the newest lines, not the oldest flood.
  CHECK(diagnostics.back() == "fake-mcp: request tools/list");
}

TEST_CASE("MCP stdio client rejects calls before Start and a second Start") {
  pike::EventLoop loop;
  McpStdioClient client(loop);

  const auto before = pike::test::CallMcpToolSync(loop, client, "echo", "{}");
  REQUIRE(!before.has_value());
  CHECK(before.error().kind == McpErrorKind::kTransportClosed);

  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("normal"))
              .has_value());
  const auto again =
      pike::test::StartMcpStdioSync(loop, client, Config("normal"));
  REQUIRE(!again.has_value());
  CHECK(again.error().kind == McpErrorKind::kProtocolError);
  client.Stop();
}

TEST_CASE(
    "MCP discovered tools are registered on the pipeline under "
    "mcp__<server>__<tool>") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("normal", "demo"))
              .has_value());

  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  const std::size_t base_tools = pipeline.ToolSchemas().size();
  REQUIRE(pike::tools::RegisterMcpTools(pipeline, client).has_value());
  CHECK(pipeline.HasTool("mcp__demo__echo"));
  CHECK(pipeline.HasTool("mcp__demo__fail_tool"));

  const std::vector<pike::ai::ToolSchema> schemas = pipeline.ToolSchemas();
  REQUIRE(schemas.size() == base_tools + 2);
  const auto echo_it =
      std::find_if(schemas.begin(), schemas.end(),
                   [](const auto& s) { return s.name == "mcp__demo__echo"; });
  REQUIRE(echo_it != schemas.end());
  CHECK(echo_it->description == "Echo the params JSON back.");
  CHECK(echo_it->parameters_json.find("\"text\"") != std::string::npos);

  const std::vector<pike::tools::ToolCallRequest> calls{
      pike::tools::ToolCallRequest{
          .id = "call_1",
          .name = "mcp__demo__echo",
          .arguments = R"({"text":"through the pipeline"})"},
      pike::tools::ToolCallRequest{
          .id = "call_2", .name = "mcp__demo__fail_tool", .arguments = "{}"},
  };
  const std::vector<pike::tools::ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 2);
  CHECK(outcomes[0].success);
  CHECK(outcomes[0].content ==
        R"({"name":"echo","arguments":{"text":"through the pipeline"}})");
  CHECK(!outcomes[1].success);
  CHECK(outcomes[1].error.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(outcomes[1].error.message.find("boom") != std::string::npos);

  // A second registration of the same server is a conflict, not a silent
  // overwrite; the pre-existing tools stay untouched.
  const auto conflict = pike::tools::RegisterMcpTools(pipeline, client);
  REQUIRE(!conflict.has_value());
  CHECK(conflict.error().code == pike::ErrorCode::kAlreadyExists);
  CHECK(pipeline.HasTool("mcp__demo__echo"));

  client.Stop();
}

TEST_CASE("MCP tool registration rejects a stopped server") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  const auto registered = pike::tools::RegisterMcpTools(pipeline, client);
  REQUIRE(!registered.has_value());
  CHECK(registered.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE(
    "MCP pipeline calls recover from a timed-out server without hanging the "
    "reactor") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  McpServerConfig config = Config("slow-call", "slow");
  config.request_timeout = 100ms;  // Keep the pipeline-level timeout short.
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, config).has_value());
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  REQUIRE(pike::tools::RegisterMcpTools(pipeline, client).has_value());

  const std::vector<pike::tools::ToolCallRequest> calls{
      pike::tools::ToolCallRequest{
          .id = "call_timeout", .name = "mcp__slow__echo", .arguments = "{}"}};
  const auto begin = std::chrono::steady_clock::now();
  const std::vector<pike::tools::ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  REQUIRE(outcomes.size() == 1);
  CHECK(!outcomes[0].success);
  CHECK(outcomes[0].error.code == pike::ErrorCode::kTimeout);
  CHECK(elapsed >= 95ms);
  CHECK(elapsed < 10s);

  client.Stop();
  CHECK(HasLine(client.StderrLines(), "request tools/call"));
}

TEST_CASE("MCP tools execute during a multi-turn Prompt Run") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("normal", "live"))
              .has_value());

  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  REQUIRE(pike::tools::RegisterMcpTools(pipeline, client).has_value());

  pike::ai::MockScript script;
  script.turns = {
      pike::ai::MockTurn{
          .events = {pike::ai::ToolCall{.index = 0,
                                        .id = "call_mcp",
                                        .name = "mcp__live__echo",
                                        .arguments = R"({"text":"hi"})"},
                     pike::ai::StreamFinished{
                         .reason = pike::ai::FinishReason::kToolCalls}}},
      pike::ai::MockTurn{
          .events = {pike::ai::TextDelta{.text = "done via mcp"},
                     pike::ai::StreamFinished{
                         .reason = pike::ai::FinishReason::kStop}}},
  };
  pike::ai::MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-mcp-multi-turn"};
  pike::session::SessionCoordinator coordinator{
      loop,
      adapter,
      pipeline,
      history,
      {.system_prompt = "system", .model = "mock-model"}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator,
      pike::session::SubmitPrompt{"please echo through the MCP server"});
  REQUIRE(result.has_value());
  CHECK(coordinator.Snapshot().last_outcome ==
        pike::session::RunOutcome::kCompleted);

  // The dynamic MCP tool joined the model-facing catalog for every turn.
  REQUIRE(adapter.Requests().size() == 2);
  bool advertised = false;
  for (const pike::ai::ToolSchema& schema : adapter.Requests()[0].tools) {
    if (schema.name == "mcp__live__echo") {
      advertised = true;
    }
  }
  CHECK(advertised);

  // The tool outcome crossed the pipe and was fed back to the model verbatim.
  const auto& messages = adapter.Requests()[1].messages;
  bool fed_back = false;
  for (const pike::ai::ModelMessage& message : messages) {
    if (message.role == pike::ai::MessageRole::kTool &&
        message.tool_call_id == "call_mcp") {
      fed_back = true;
      CHECK(message.content == R"({"name":"echo","arguments":{"text":"hi"}})");
    }
  }
  REQUIRE(fed_back);

  // Shut the server down before inspecting the deterministic stderr tail.
  client.Stop(500ms);
  PumpLoop(loop, 50ms);
  CHECK(HasLine(client.StderrLines(), "request tools/call"));
}

TEST_CASE(
    "MCP stdio client: concurrent StartCallTool requests multiplex cleanly on "
    "one reactor") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("normal"))
              .has_value());

  const pike::OpId op1 = loop.CreateOp();
  const pike::OpId op2 = loop.CreateOp();
  std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> res1;
  std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> res2;

  auto call1 = client.StartCallTool(
      "echo", R"({"text":"first"})",
      [&loop, op1,
       &res1](pike::tools::McpResult<pike::tools::McpCallResult> r) {
        res1 = std::move(r);
        loop.Complete(op1);
      });
  auto call2 = client.StartCallTool(
      "echo", R"({"text":"second"})",
      [&loop, op2,
       &res2](pike::tools::McpResult<pike::tools::McpCallResult> r) {
        res2 = std::move(r);
        loop.Complete(op2);
      });
  CHECK(call1.op != 0);
  CHECK(call2.op != 0);

  const auto deadline = pike::EventLoop::Now() + 5s;
  REQUIRE(loop.RunUntil(op1, deadline).has_value());
  REQUIRE(loop.RunUntil(op2, deadline).has_value());
  REQUIRE(res1.has_value());
  REQUIRE(res2.has_value());
  REQUIRE(res1->has_value());
  REQUIRE(res2->has_value());
  CHECK((*res1)->content_text ==
        R"({"name":"echo","arguments":{"text":"first"}})");
  CHECK((*res2)->content_text ==
        R"({"name":"echo","arguments":{"text":"second"}})");
  client.Stop(50ms);
  PumpLoop(loop, 50ms);
}

TEST_CASE(
    "MCP stdio client: InterruptRun cancels an in-flight MCP tool call on the "
    "same tick") {
  pike::EventLoop loop;
  McpStdioClient client(loop);
  REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("slow-call"))
              .has_value());

  pike::tools::ToolPipeline pipeline(loop, {.workspace_root = "/tmp"});
  REQUIRE(pike::tools::RegisterMcpTools(pipeline, client).has_value());

  pike::ai::MockScript script;
  script.turns = {
      pike::ai::MockTurn{
          .events =
              {
                  pike::ai::ToolCall{
                      .index = 0,
                      .id = "call_slow_mcp",
                      .name = pike::tools::McpQualifiedToolName(
                          client.ServerName(), "echo"),
                      .arguments = R"({"text":"wait"})",
                  },
                  pike::ai::StreamFinished{
                      .reason = pike::ai::FinishReason::kToolCalls},
              }},
      pike::ai::MockTurn{.events =
                             {
                                 pike::ai::TextDelta{.text = "must not run"},
                                 pike::ai::StreamFinished{
                                     .reason = pike::ai::FinishReason::kStop},
                             }},
  };
  pike::ai::MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-mcp-cancel"};
  pike::session::SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  const auto started = pike::EventLoop::Now();
  bool interrupted = false;
  const pike::OpId timer = loop.ScheduleTimerAfter(20ms, [&] {
    interrupted = coordinator
                      .Submit(pike::session::SessionCommand{
                          pike::session::InterruptRun{}})
                      .has_value();
  });

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, pike::session::SubmitPrompt{"call slow mcp"});
  const auto elapsed = pike::EventLoop::Now() - started;
  CHECK(loop.CancelTimer(timer) == false);
  CHECK(interrupted);
  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kCancelled);
  CHECK(elapsed < 1s);
  CHECK(coordinator.Snapshot().last_outcome ==
        pike::session::RunOutcome::kAborted);
  REQUIRE(adapter.Requests().size() == 1);

  bool saw_aborted_tool = false;
  for (const auto& stored : coordinator.Snapshot().records) {
    if (const auto* tool =
            std::get_if<pike::session::ToolExecutionRecord>(&stored.record)) {
      if (tool->tool_call_id == "call_slow_mcp") {
        saw_aborted_tool = true;
        CHECK(!tool->success);
        CHECK(tool->error_code == "Cancelled");
        CHECK(tool->error_message == "Operation aborted");
      }
    }
  }
  CHECK(saw_aborted_tool);
  client.Stop(50ms);
  PumpLoop(loop, 80ms);
}
