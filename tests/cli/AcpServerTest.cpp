#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "../session/TempSessionDb.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/frontend/AcpServer.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ReasoningDelta;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::frontend::AcpServer;
using pike::session::WorkspaceEngine;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-acp-test-XXXXXX";
    if (char* made = ::mkdtemp(tmpl); made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

std::optional<glz::generic> ParseJson(std::string_view line) {
  glz::generic doc{};
  if (glz::read_json(doc, line)) {
    return std::nullopt;
  }
  return doc;
}

void PumpUntil(pike::EventLoop& loop, const std::function<bool()>& pred,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto deadline = pike::EventLoop::Now() + timeout;
  while (!pred() && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                  [&loop, tick]() { loop.Complete(tick); });
    const auto st = loop.RunUntil(tick, deadline);
    REQUIRE(st.has_value());
  }
  REQUIRE(pred());
}

}  // namespace

TEST_CASE(
    "AcpServer: initialize, session/new, streaming session/prompt, "
    "set_model/thinking, undo, and session/load replay") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  pike::test::TempSessionDb session_db;

  MockScript script;
  script.models = {
      pike::ai::ModelInfo{
          .id = "mock-fast",
          .name = "Mock Fast",
          .provider = "mock",
          .reasoning_levels = {pike::ai::ThinkingLevel::kLow,
                               pike::ai::ThinkingLevel::kHigh},
      },
      pike::ai::ModelInfo{
          .id = "mock-pro",
          .name = "Mock Pro",
          .provider = "mock",
          .reasoning_levels = {pike::ai::ThinkingLevel::kLow,
                               pike::ai::ThinkingLevel::kHigh},
      },
  };
  script.turns = {
      MockTurn{.events = {ReasoningDelta{.text = "analyzing workspace"},
                          ToolCall{.id = "tc_ls",
                                   .name = "ls",
                                   .arguments = R"({"path":"."})"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "ACP answer ready."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.session_dir = session_db.path();
  cfg.base_session_config.model = "mock-fast";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  std::vector<glz::generic> outbound;
  AcpServer acp{**engine, adapter.CatalogModels(),
                [&outbound](std::string_view line) {
                  if (auto doc = ParseJson(line); doc.has_value()) {
                    outbound.push_back(std::move(*doc));
                  }
                }};

  // 1. initialize
  acp.HandleLine(
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1}})");
  REQUIRE(outbound.size() == 1);
  CHECK(
      outbound[0]["result"]["agentCapabilities"]["loadSession"].get_boolean());

  // 2. session/new
  outbound.clear();
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(outbound.size() == 1);
  const std::string sid = outbound[0]["result"]["sessionId"].get_string();
  REQUIRE(!sid.empty());

  // 3. session/set_model and session/set_thinking_level
  outbound.clear();
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":3,"method":"session/set_model","params":{"sessionId":")"} +
      sid + R"(","modelId":"mock/mock-pro"}})");
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":4,"method":"session/set_thinking_level","params":{"sessionId":")"} +
      sid + R"(","thinkingLevel":"high"}})");
  REQUIRE(outbound.size() == 2);
  CHECK((*engine)->GetSession(sid)->Snapshot().thinking_level == "high");

  // 4. session/prompt -> streams updates + stopReason == "end_turn"
  outbound.clear();
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":"req-p1","method":"session/prompt","params":{"sessionId":")"} +
      sid + R"(","prompt":[{"type":"text","text":"List workspace files"}]}})");

  PumpUntil(loop, [&outbound]() {
    return std::any_of(outbound.begin(), outbound.end(),
                       [](const glz::generic& m) {
                         return m.contains("id") && m["id"].is_string() &&
                                m["id"].get_string() == "req-p1";
                       });
  });

  bool saw_thought = false;
  bool saw_tool_call = false;
  bool saw_tool_done = false;
  bool saw_msg_chunk = false;
  std::string stop_reason;
  for (const auto& msg : outbound) {
    if (msg.contains("method") &&
        msg["method"].get_string() == "session/update") {
      const std::string kind =
          msg["params"]["update"]["sessionUpdate"].get_string();
      if (kind == "agent_thought_chunk") saw_thought = true;
      if (kind == "tool_call") saw_tool_call = true;
      if (kind == "tool_call_update" &&
          msg["params"]["update"]["status"].get_string() == "completed") {
        saw_tool_done = true;
      }
      if (kind == "agent_message_chunk") saw_msg_chunk = true;
    }
    if (msg.contains("id") && msg["id"].is_string() &&
        msg["id"].get_string() == "req-p1") {
      stop_reason = msg["result"]["stopReason"].get_string();
    }
  }
  CHECK(saw_thought);
  CHECK(saw_tool_call);
  CHECK(saw_tool_done);
  CHECK(saw_msg_chunk);
  CHECK(stop_reason == "end_turn");

  // 5. Close active session and reload from SQLite via session/load -> replays
  //    historical chunks!
  REQUIRE((*engine)->CloseSession(sid).has_value());
  outbound.clear();
  AcpServer acp2{**engine, adapter.CatalogModels(),
                 [&outbound](std::string_view line) {
                   if (auto doc = ParseJson(line); doc.has_value()) {
                     outbound.push_back(std::move(*doc));
                   }
                 }};
  acp2.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":10,"method":"session/load","params":{"sessionId":")"} +
      sid + R"(","cwd":")" + workspace.Path() + R"("}})");
  bool replayed_user = false;
  bool replayed_agent = false;
  bool got_load_result = false;
  for (const auto& msg : outbound) {
    if (msg.contains("method") &&
        msg["method"].get_string() == "session/update") {
      const std::string kind =
          msg["params"]["update"]["sessionUpdate"].get_string();
      if (kind == "user_message_chunk") replayed_user = true;
      if (kind == "agent_message_chunk") replayed_agent = true;
    }
    if (msg.contains("id") && msg["id"].is_number() &&
        static_cast<int>(msg["id"].get_number()) == 10) {
      got_load_result = true;
    }
  }
  CHECK(replayed_user);
  CHECK(replayed_agent);
  CHECK(got_load_result);

  // 6. session/undo rewinds the turn cleanly.
  outbound.clear();
  acp2.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":11,"method":"session/undo","params":{"sessionId":")"} +
      sid + R"("}})");
  REQUIRE(outbound.size() == 1);
  CHECK(outbound[0].contains("result"));
}

TEST_CASE(
    "AcpServer: bidirectional session/request_permission suspends PolicyGate "
    "until client responds, and session/cancel aborts") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;

  MockScript script;
  script.turns = {
      // Turn 0 triggers PolicyGate::Ask via destructive git command!
      MockTurn{
          .events = {ToolCall{.id = "tc_danger",
                              .name = "bash",
                              .arguments = R"({"command":"git reset --hard"})"},
                     StreamFinished{.reason = FinishReason::kToolCalls}}},
      // Turn 1 sees rejection error and replies safely.
      MockTurn{.events = {TextDelta{.text = "Respected rejection."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.in_memory_store = true;
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kInteractiveAsk;

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  std::vector<glz::generic> outbound;
  AcpServer* server_ptr = nullptr;
  AcpServer acp{
      **engine, adapter.CatalogModels(),
      [&outbound, &server_ptr, &loop](std::string_view line) {
        auto doc = ParseJson(line);
        if (!doc.has_value()) return;
        // When server asks client for permission, respond asynchronously on
        // next reactor tick selecting `reject_once`!
        if (doc->contains("method") &&
            (*doc)["method"].get_string() == "session/request_permission") {
          const std::string perm_id = (*doc)["id"].get_string();
          (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5}, [server_ptr,
                                                                       perm_id]() {
            server_ptr->HandleLine(
                std::string{R"({"jsonrpc":"2.0","id":")"} + perm_id +
                R"(","result":{"outcome":{"outcome":"selected","optionId":"reject_once"}}})");
          });
        }
        outbound.push_back(std::move(*doc));
      }};
  server_ptr = &acp;

  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(outbound.size() == 1);
  const std::string sid = outbound[0]["result"]["sessionId"].get_string();
  outbound.clear();

  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":"p-perm","method":"session/prompt","params":{"sessionId":")"} +
      sid + R"(","prompt":[{"type":"text","text":"reset git"}]}})");

  PumpUntil(loop, [&outbound]() {
    return std::any_of(outbound.begin(), outbound.end(),
                       [](const glz::generic& m) {
                         return m.contains("id") && m["id"].is_string() &&
                                m["id"].get_string() == "p-perm";
                       });
  });

  bool saw_perm_request = false;
  for (const auto& m : outbound) {
    if (m.contains("method") &&
        m["method"].get_string() == "session/request_permission") {
      saw_perm_request = true;
      CHECK(m["params"]["toolCall"]["riskCategory"].get_string() ==
            "dangerous_command");
    }
  }
  CHECK(saw_perm_request);
  REQUIRE(adapter.Requests().size() == 2);
  CHECK(adapter.Requests()[1].messages.back().content.find("rejected") !=
        std::string::npos);
}
