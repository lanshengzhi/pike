#include <doctest/doctest.h>

#include "../session/SessionTestFixture.hpp"
#include "ConversationHistory.hpp"
#include "McpProtocol.hpp"
#include "McpStdioClient.hpp"
#include "ToolsTestHelpers.hpp"
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::tools::McpErrorKind;
using pike::tools::McpServerConfig;
using pike::tools::McpStdioClient;
using pike::tools::ToolPipeline;

McpServerConfig Config(std::string mode, std::string name = "fake") {
  McpServerConfig c;
  c.name = std::move(name);
  c.argv = {PIKE_FAKE_MCP_SERVER_BIN, std::move(mode)};
  c.initialize_timeout = 5000ms;
  c.request_timeout = 5000ms;
  return c;
}

bool HasLine(const std::vector<std::string>& lines, std::string_view needle) {
  for (const auto& l : lines) {
    if (l.find(needle) != std::string::npos) return true;
  }
  return false;
}

long LoggedPid(const std::vector<std::string>& lines) {
  for (const auto& l : lines) {
    if (const auto pos = l.find("pid="); pos != std::string::npos) {
      return std::strtol(l.c_str() + pos + 4, nullptr, 10);
    }
  }
  return -1;
}

bool ProcessIsGone(long pid) {
  std::FILE* f =
      std::fopen(("/proc/" + std::to_string(pid) + "/stat").c_str(), "re");
  if (!f) return true;
  char buf[512];
  const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  buf[n] = '\0';
  const char* rp = std::strrchr(buf, ')');
  return !rp || !rp[1] || !rp[2] || rp[2] == 'Z' || rp[2] == 'X';
}

void PumpLoop(pike::EventLoop& loop, std::chrono::milliseconds w = 10ms) {
  const pike::OpId p = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(w, [&] { loop.Complete(p); });
  REQUIRE(loop.RunUntil(p, pike::EventLoop::Now() + 2s).has_value());
}

bool WaitGone(long pid, std::chrono::milliseconds grace = 2s) {
  const auto dl = std::chrono::steady_clock::now() + grace;
  while (std::chrono::steady_clock::now() < dl && !ProcessIsGone(pid)) {
    timespec ts{.tv_sec = 0, .tv_nsec = 5'000'000L};
    (void)::nanosleep(&ts, nullptr);
  }
  return ProcessIsGone(pid);
}

}  // namespace

TEST_CASE(
    "MCP stdio client: handshake, pagination, no-tools, server-request, stderr "
    "cap, and Stop") {
  pike::EventLoop loop;

  SUBCASE(
      "normal handshake, calls, concurrent multiplex, errors, and process "
      "termination") {
    McpStdioClient client(loop);
    // Calls before Start rejected.
    CHECK(
        pike::test::CallMcpToolSync(loop, client, "echo", "{}").error().kind ==
        McpErrorKind::kTransportClosed);

    REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("normal"))
                .has_value());
    CHECK(client.Running());
    CHECK(client.Info().protocol_version == "2025-06-18");
    REQUIRE(client.Tools().size() == 2);
    // Second Start rejected.
    CHECK(pike::test::StartMcpStdioSync(loop, client, Config("normal"))
              .error()
              .kind == McpErrorKind::kProtocolError);

    // Round-trip echo, empty args, tool error, invalid args.
    CHECK(pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hi"})")
              ->content_text == R"({"name":"echo","arguments":{"text":"hi"}})");
    CHECK(pike::test::CallMcpToolSync(loop, client, "echo", "")->content_text ==
          R"({"name":"echo","arguments":{}})");
    const auto ft =
        pike::test::CallMcpToolSync(loop, client, "fail_tool", "{}");
    REQUIRE(ft.has_value());
    CHECK(ft->is_error);
    CHECK(ft->content_text == "boom");
    CHECK(pike::test::CallMcpToolSync(loop, client, "echo", "[1,2]")
              .error()
              .kind == McpErrorKind::kProtocolError);
    CHECK(client.Running());

    // Concurrent multiplexed StartCallTool calls.
    const pike::OpId op1 = loop.CreateOp(), op2 = loop.CreateOp();
    std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> r1, r2;
    (void)client.StartCallTool("echo", R"({"text":"a"})", [&](auto r) {
      r1 = std::move(r);
      loop.Complete(op1);
    });
    (void)client.StartCallTool("echo", R"({"text":"b"})", [&](auto r) {
      r2 = std::move(r);
      loop.Complete(op2);
    });
    REQUIRE(loop.RunUntil(op1, pike::EventLoop::Now() + 5s).has_value());
    REQUIRE(loop.RunUntil(op2, pike::EventLoop::Now() + 5s).has_value());
    CHECK((*r1)->content_text == R"({"name":"echo","arguments":{"text":"a"}})");
    CHECK((*r2)->content_text == R"({"name":"echo","arguments":{"text":"b"}})");

    PumpLoop(loop);
    const long pid = LoggedPid(client.StderrLines());
    REQUIRE(pid > 0);
    client.Stop(500ms);
    PumpLoop(loop, 50ms);
    CHECK_FALSE(client.Running());
    CHECK(WaitGone(pid));
  }

  SUBCASE(
      "pagination, no-tools, server-initiated request, and bounded stderr "
      "tail") {
    {
      McpStdioClient c(loop);
      REQUIRE(
          pike::test::StartMcpStdioSync(loop, c, Config("paged")).has_value());
      REQUIRE(c.Tools().size() == 2);
      CHECK(c.Tools()[1].name == "add");
      c.Stop();
    }
    {
      McpStdioClient c(loop);
      REQUIRE(pike::test::StartMcpStdioSync(loop, c, Config("no-tools"))
                  .has_value());
      CHECK(c.Tools().empty());
      c.Stop();
    }
    {
      McpStdioClient c(loop);
      REQUIRE(pike::test::StartMcpStdioSync(loop, c, Config("server-request"))
                  .has_value());
      PumpLoop(loop);
      CHECK(HasLine(c.StderrLines(), "server-request-reply -32601"));
      c.Stop();
    }
    {
      McpStdioClient c(loop);
      auto cfg = Config("oversized-stderr");
      cfg.max_stderr_bytes = 4096;
      REQUIRE(pike::test::StartMcpStdioSync(loop, c, cfg).has_value());
      c.Stop(500ms);
      PumpLoop(loop, 50ms);
      std::size_t total = 0;
      for (const auto& l : c.StderrLines()) total += l.size() + 1;
      CHECK(total <= 4096);
      CHECK(c.StderrLines().back() == "fake-mcp: request tools/list");
    }
  }
}

TEST_CASE(
    "MCP stdio client: protocol, crash, remote error, and timeout failures") {
  pike::EventLoop loop;

  // Startup failures: malformed-list, crash-on-init, bad-version.
  for (const auto& [mode, expected] :
       std::vector<std::pair<std::string, McpErrorKind>>{
           {"malformed-list", McpErrorKind::kProtocolError},
           {"crash-on-init", McpErrorKind::kTransportClosed},
           {"bad-version", McpErrorKind::kProtocolError},
       }) {
    McpStdioClient c(loop);
    const auto st = pike::test::StartMcpStdioSync(loop, c, Config(mode));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().kind == expected);
    CHECK_FALSE(c.Running());
    c.Stop();
  }

  // Remote JSON-RPC error keeps server usable.
  {
    McpStdioClient c(loop);
    REQUIRE(pike::test::StartMcpStdioSync(loop, c, Config("rpc-error"))
                .has_value());
    const auto res =
        pike::test::CallMcpToolSync(loop, c, "echo", R"({"text":"hi"})");
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().kind == McpErrorKind::kRemoteError);
    CHECK(res.error().json_rpc_code == -32602);
    CHECK(c.Running());
    c.Stop();
  }

  // Malformed tools/call & crash-call poison transport and reject subsequent
  // calls.
  for (const auto& [mode, expected] :
       std::vector<std::pair<std::string, McpErrorKind>>{
           {"malformed-call", McpErrorKind::kProtocolError},
           {"crash-call", McpErrorKind::kTransportClosed},
       }) {
    McpStdioClient c(loop);
    REQUIRE(pike::test::StartMcpStdioSync(loop, c, Config(mode)).has_value());
    const auto r1 = pike::test::CallMcpToolSync(loop, c, "echo", "{}");
    REQUIRE_FALSE(r1.has_value());
    CHECK(r1.error().kind == expected);
    CHECK_FALSE(c.Running());
    CHECK(pike::test::CallMcpToolSync(loop, c, "echo", "{}").error().kind ==
          McpErrorKind::kTransportClosed);
    c.Stop(50ms);
    PumpLoop(loop, 50ms);
  }

  // Timeout does not hang reactor and leaves client running.
  {
    McpStdioClient c(loop);
    REQUIRE(pike::test::StartMcpStdioSync(loop, c, Config("slow-call"))
                .has_value());
    const auto r = pike::test::CallMcpToolSync(loop, c, "echo", "{}", 50ms);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().kind == McpErrorKind::kTimeout);
    CHECK(c.Running());
    c.Stop(50ms);
    PumpLoop(loop, 80ms);
  }
}

TEST_CASE(
    "MCP stdio client: ToolPipeline registration, multi-turn run, and "
    "InterruptRun cancellation") {
  pike::EventLoop loop;

  SUBCASE(
      "registration, conflict check, stopped server rejection, and multi-turn "
      "Prompt Run") {
    McpStdioClient stopped(loop);
    ToolPipeline p0{loop, {.workspace_root = "/tmp"}};
    CHECK(pike::tools::RegisterMcpTools(p0, stopped).error().code ==
          pike::ErrorCode::kInvalidArgument);

    McpStdioClient client(loop);
    REQUIRE(
        pike::test::StartMcpStdioSync(loop, client, Config("normal", "demo"))
            .has_value());
    ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
    REQUIRE(pike::tools::RegisterMcpTools(pipeline, client).has_value());
    CHECK(pipeline.HasTool("mcp__demo__echo"));
    CHECK(pike::tools::RegisterMcpTools(pipeline, client).error().code ==
          pike::ErrorCode::kAlreadyExists);

    pike::ai::MockScript script;
    script.turns = {
        {.events = {pike::ai::ToolCall{.index = 0,
                                       .id = "c1",
                                       .name = "mcp__demo__echo",
                                       .arguments = R"({"text":"hi"})"},
                    pike::ai::StreamFinished{
                        pike::ai::FinishReason::kToolCalls}}},
        {.events = {pike::ai::TextDelta{"done"},
                    pike::ai::StreamFinished{pike::ai::FinishReason::kStop}}},
    };
    pike::ai::MockAdapter adapter{std::move(script)};
    pike::session::ConversationHistory history{"s-mcp"};
    pike::session::SessionCoordinator coord{
        loop, adapter, pipeline, history, {.model = "mock"}};
    REQUIRE(
        pike::test::SubmitPromptAndWait(loop, coord, {"run mcp"}).has_value());
    CHECK(coord.Snapshot().last_outcome ==
          pike::session::RunOutcome::kCompleted);
    REQUIRE(adapter.Requests().size() == 2);
    CHECK(adapter.Requests()[1].messages.back().content ==
          R"({"name":"echo","arguments":{"text":"hi"}})");
    client.Stop(50ms);
    PumpLoop(loop, 50ms);
  }

  SUBCASE("InterruptRun cancels an in-flight MCP tool call immediately") {
    McpStdioClient client(loop);
    REQUIRE(pike::test::StartMcpStdioSync(loop, client, Config("slow-call"))
                .has_value());
    ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
    REQUIRE(pike::tools::RegisterMcpTools(pipeline, client).has_value());

    pike::ai::MockScript script;
    script.turns = {
        {.events =
             {pike::ai::ToolCall{
                  .index = 0,
                  .id = "c_slow",
                  .name = pike::tools::McpQualifiedToolName("fake", "echo"),
                  .arguments = R"({"text":"wait"})"},
              pike::ai::StreamFinished{pike::ai::FinishReason::kToolCalls}}},
        {.events = {pike::ai::TextDelta{"never"},
                    pike::ai::StreamFinished{pike::ai::FinishReason::kStop}}},
    };
    pike::ai::MockAdapter adapter{std::move(script)};
    pike::session::ConversationHistory history{"s-cancel"};
    pike::session::SessionCoordinator coord{
        loop, adapter, pipeline, history, {.model = "mock"}};

    const auto t0 = pike::EventLoop::Now();
    (void)loop.ScheduleTimerAfter(
        20ms, [&] { (void)coord.Submit(pike::session::InterruptRun{}); });
    const auto res = pike::test::SubmitPromptAndWait(loop, coord, {"slow"});
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kCancelled);
    CHECK(pike::EventLoop::Now() - t0 < 1s);
    CHECK(coord.Snapshot().last_outcome == pike::session::RunOutcome::kAborted);
    CHECK(adapter.Requests().size() == 1);
    client.Stop(50ms);
    PumpLoop(loop, 80ms);
  }
}
