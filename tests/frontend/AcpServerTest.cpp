#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "../session/TempSessionDb.hpp"
#include "SqliteSessionStore.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/AcpServer.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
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
  REQUIRE((*engine)->CloseSession((*engine)->GetSession(sid)).has_value());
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
  CHECK(acp.PendingPermissionCount() == 0);
  REQUIRE(adapter.Requests().size() == 2);
  CHECK(adapter.Requests()[1].messages.back().content.find("rejected") !=
        std::string::npos);
}

namespace {

class ScopedEnvAcp {
 public:
  ScopedEnvAcp(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* prev = std::getenv(name_.c_str()); prev != nullptr) {
      prev_ = prev;
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ~ScopedEnvAcp() {
    if (prev_.has_value()) {
      ::setenv(name_.c_str(), prev_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnvAcp(const ScopedEnvAcp&) = delete;
  ScopedEnvAcp& operator=(const ScopedEnvAcp&) = delete;

 private:
  std::string name_;
  std::optional<std::string> prev_{};
};

bool WriteAcpTestFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path{path}.parent_path(),
                                      ec);
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(content.data(), 1, content.size(), f);
  std::fclose(f);
  return n == content.size();
}

// Controllable adapter that queues in-flight streams and accepts arbitrary
// model IDs (including quotes/newlines) for testing queued prompts & escaping.
class ControllableStreamAdapter final : public pike::ai::ProviderAdapter {
 public:
  struct PendingStream {
    pike::OpId op{0};
    EventCallback on_event{};
    CompletionCallback on_complete{};
  };

  pike::Result<pike::OpId> StartStream(
      const pike::ai::InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override {
    const pike::OpId op = next_op_++;
    prompts.push_back(request.messages.empty()
                          ? std::string{}
                          : request.messages.back().content);
    streams.push_back(PendingStream{
        .op = op,
        .on_event = std::move(on_event),
        .on_complete = std::move(on_complete),
    });
    return op;
  }

  void CompleteFront(std::string text) {
    REQUIRE(!streams.empty());
    PendingStream cur = std::move(streams.front());
    streams.pop_front();
    cur.on_event(pike::ai::TextDelta{.text = std::move(text)});
    cur.on_event(
        pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop});
    cur.on_complete(pike::Ok());
  }

  void FailFront(std::string message) {
    REQUIRE(!streams.empty());
    PendingStream cur = std::move(streams.front());
    streams.pop_front();
    cur.on_complete(
        pike::Fail(pike::ErrorCode::kInvalidArgument, std::move(message)));
  }

  bool Cancel(pike::OpId op) override {
    auto it = std::find_if(streams.begin(), streams.end(),
                           [op](const PendingStream& s) { return s.op == op; });
    if (it == streams.end()) {
      return false;
    }
    streams.erase(it);
    return true;
  }

  pike::Result<void> ValidateModel(std::string_view) const override {
    return pike::Ok();
  }
  pike::Result<void> SelectModel(std::string_view) override {
    return pike::Ok();
  }

  std::deque<PendingStream> streams{};
  std::vector<std::string> prompts{};

 private:
  pike::OpId next_op_{1};
};

}  // namespace

TEST_CASE(
    "AcpServer: session/new attaches explicit mcpServers when "
    "open_initial_session is false") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string ws = dir.Path() + "/ws";
  const std::string script_dir = dir.Path() + "/script";
  const std::string session_dir = dir.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(ws, ec);

  // Script Turn 0 -> calls `mcp__demo__echo`; Turn 1 -> final text response.
  REQUIRE(WriteAcpTestFile(
      script_dir + "/turn-0.sse",
      "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":"
      "\"tc_mcp_1\",\"type\":\"function\",\"function\":{\"name\":"
      "\"mcp__demo__echo\",\"arguments\":\"{\\\"text\\\":\\\"hello-acp-mcp\\\"}"
      "\"}}]},\"finish_reason\":null}]}\n\n"
      "data: "
      "{\"choices\":[{\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n"));
  REQUIRE(WriteAcpTestFile(
      script_dir + "/turn-1.sse",
      "data: {\"choices\":[{\"delta\":{\"content\":\"MCP tool succeeded.\"},"
      "\"finish_reason\":null}]}\n\n"
      "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n"));

  ScopedEnvAcp env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnvAcp env_script{"PIKE_MOCK_SSE_DIR", script_dir};
  ScopedEnvAcp env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnvAcp env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnvAcp env_ws{"PIKE_WORKSPACE", ws};
  ScopedEnvAcp env_cfg{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnvAcp env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  pike::frontend::FrontendRuntime::Options opts;
  opts.open_initial_session = false;
  opts.tools.no_mcp = true;
  opts.approval_mode = pike::session::ApprovalPolicyMode::kAutoApprove;
  opts.session.session_dir = session_dir;
  auto runtime = pike::frontend::FrontendRuntime::Open(std::move(opts));
  REQUIRE(runtime.has_value());
  CHECK((*runtime)->Engine().ListActiveSessions().empty());

  std::vector<glz::generic> outbound;
  AcpServer acp{(*runtime)->Engine(), (*runtime)->AvailableModels(),
                [&outbound](std::string_view line) {
                  if (auto doc = ParseJson(line); doc.has_value()) {
                    outbound.push_back(std::move(*doc));
                  }
                },
                &(*runtime)->McpController()};

  // 1. Standard ACP array `mcpServers` format on session/new.
  const std::string new_arr =
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      ws + R"(","mcpServers":[{"name":"demo","command":")" +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["normal"],"exposure":"direct","env":[{"name":"ACP_TEST","value":"1"}]}]}})";
  acp.HandleLine(new_arr);
  REQUIRE(outbound.size() == 1);
  const std::string sid1 = outbound[0]["result"]["sessionId"].get_string();
  REQUIRE(!sid1.empty());

  PumpUntil((*runtime)->Loop(),
            [&runtime]() { return !(*runtime)->McpStartupPending(); });
  CHECK((*runtime)->McpToolCount() == 2);

  outbound.clear();
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":"mcp-run-1","method":"session/prompt","params":{"sessionId":")"} +
      sid1 + R"(","prompt":[{"type":"text","text":"invoke echo"}]}})");
  PumpUntil((*runtime)->Loop(), [&outbound]() {
    return std::any_of(outbound.begin(), outbound.end(),
                       [](const glz::generic& m) {
                         return m.contains("id") && m["id"].is_string() &&
                                m["id"].get_string() == "mcp-run-1";
                       });
  });

  bool saw_mcp_completed = false;
  for (const auto& msg : outbound) {
    if (msg.contains("method") &&
        msg["method"].get_string() == "session/update" &&
        msg["params"]["update"]["sessionUpdate"].get_string() ==
            "tool_call_update" &&
        msg["params"]["update"]["status"].get_string() == "completed") {
      saw_mcp_completed = true;
    }
  }
  CHECK(saw_mcp_completed);

  // 2. Map-shaped `mcpServers` format on a second independent session.
  outbound.clear();
  const std::string new_map =
      std::string{
          R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":")"} +
      ws + R"(","mcpServers":{"demo2":{"command":")" +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["normal"],"exposure":"direct"}}}})";
  acp.HandleLine(new_map);
  REQUIRE(outbound.size() == 1);
  const std::string sid2 = outbound[0]["result"]["sessionId"].get_string();
  CHECK(sid2 != sid1);

  PumpUntil((*runtime)->Loop(),
            [&runtime]() { return !(*runtime)->McpStartupPending(); });
  CHECK((*runtime)->McpToolCount() == 4);
  auto* pipe2 = (*runtime)->Engine().GetSessionPipeline(
      (*runtime)->Engine().GetSession(sid2));
  REQUIRE(pipe2 != nullptr);
  const auto names2 = pipe2->ActiveToolNames();
  CHECK(std::find(names2.begin(), names2.end(), "mcp__demo2__echo") !=
        names2.end());
}

TEST_CASE(
    "AcpServer: FIFO pending_prompt_rpc_ids, Glaze escaping, permission "
    "cleanup on external resolution, and rich session/load replay") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  pike::test::TempSessionDb session_db;

  ControllableStreamAdapter adapter;
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.session_dir = session_db.path();
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  std::vector<glz::generic> outbound;
  std::vector<std::string> raw_lines;
  AcpServer acp{**engine, adapter.CatalogModels(),
                [&outbound, &raw_lines](std::string_view line) {
                  raw_lines.emplace_back(line);
                  if (auto doc = ParseJson(line); doc.has_value()) {
                    outbound.push_back(std::move(*doc));
                  }
                }};

  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(outbound.size() == 1);
  const std::string sid = outbound[0]["result"]["sessionId"].get_string();
  outbound.clear();
  raw_lines.clear();

  // 1. Special JSON characters in `modelId` serialize cleanly through Glaze.
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":2,"method":"session/set_model","params":{"sessionId":")"} +
      sid + R"(","modelId":"mock/quote\"back\\line\nx"}})");
  REQUIRE(raw_lines.size() == 1);
  REQUIRE(outbound.size() == 1);
  CHECK(outbound[0]["result"]["modelId"].get_string() ==
        "mock/quote\"back\\line\nx");

  // 2. Concurrent/queued `session/prompt` RPC IDs resolve in strict FIFO order
  //    without overwriting or orphaning `"fifo-1"`.
  outbound.clear();
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":"fifo-1","method":"session/prompt","params":{"sessionId":")"} +
      sid + R"(","prompt":[{"type":"text","text":"first prompt"}]}})");
  REQUIRE(adapter.streams.size() == 1);

  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":"fifo-2","method":"session/prompt","params":{"sessionId":")"} +
      sid + R"(","prompt":[{"type":"text","text":"second queued prompt"}]}})");

  // Finish Turn 0 -> SessionCoordinator drains `"fifo-2"` into Turn 1 -> finish
  // Turn 1 -> RunFinished resolves both RPC IDs in FIFO order!
  adapter.CompleteFront("reply one");
  PumpUntil(loop, [&adapter]() { return adapter.streams.size() == 1; });
  adapter.CompleteFront("reply two");
  PumpUntil(loop, [&outbound]() {
    int count = 0;
    for (const auto& m : outbound) {
      if (m.contains("id") && m["id"].is_string() &&
          (m["id"].get_string() == "fifo-1" ||
           m["id"].get_string() == "fifo-2")) {
        ++count;
      }
    }
    return count == 2;
  });

  std::vector<std::string> resolved_ids;
  for (const auto& m : outbound) {
    if (m.contains("id") && m["id"].is_string()) {
      resolved_ids.push_back(m["id"].get_string());
      CHECK(m["result"]["stopReason"].get_string() == "end_turn");
    }
  }
  CHECK(resolved_ids == std::vector<std::string>{"fifo-1", "fifo-2"});

  // 3. `session/cancel` resolves both active and queued prompt RPC IDs with
  //    `cancelled`.
  outbound.clear();
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":"can-1","method":"session/prompt","params":{"sessionId":")"} +
      sid + R"(","prompt":[{"type":"text","text":"cancel active"}]}})");
  REQUIRE(adapter.streams.size() == 1);
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":"can-2","method":"session/prompt","params":{"sessionId":")"} +
      sid + R"(","prompt":[{"type":"text","text":"cancel queued"}]}})");
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":99,"method":"session/cancel","params":{"sessionId":")"} +
      sid + R"("}})");
  PumpUntil(loop, [&outbound]() {
    int cancelled_prompts = 0;
    for (const auto& m : outbound) {
      if (m.contains("id") && m["id"].is_string() &&
          (m["id"].get_string() == "can-1" ||
           m["id"].get_string() == "can-2")) {
        CHECK(m["result"]["stopReason"].get_string() == "cancelled");
        ++cancelled_prompts;
      }
    }
    return cancelled_prompts == 2;
  });

  // 4. `PendingPermissionCount()` is cleaned up when an approval is resolved
  //    directly on the coordinator (`ApprovalResolved` patch).
  {
    MockScript perm_script;
    perm_script.turns = {
        MockTurn{
            .events = {ToolCall{
                           .id = "tc_rm",
                           .name = "bash",
                           .arguments = R"({"command":"git reset --hard"})"},
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{.events = {TextDelta{.text = "done"},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter perm_adapter{std::move(perm_script)};
    WorkspaceEngine::Config pcfg;
    pcfg.default_workspace_root = workspace.Path();
    pcfg.in_memory_store = true;
    pcfg.base_session_config.model = "mock-model";
    pcfg.base_session_config.provider = "mock";
    pcfg.base_session_config.approval_mode =
        pike::session::ApprovalPolicyMode::kInteractiveAsk;
    auto pengine =
        WorkspaceEngine::Create(loop, perm_adapter, **pool, std::move(pcfg));
    REQUIRE(pengine.has_value());

    std::vector<glz::generic> pout;
    AcpServer pacp{**pengine, perm_adapter.CatalogModels(),
                   [&pout](std::string_view line) {
                     if (auto doc = ParseJson(line); doc.has_value()) {
                       pout.push_back(std::move(*doc));
                     }
                   }};
    pacp.HandleLine(
        std::string{
            R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
        workspace.Path() + R"("}})");
    const std::string psid = pout[0]["result"]["sessionId"].get_string();
    pout.clear();

    pacp.HandleLine(
        std::string{
            R"({"jsonrpc":"2.0","id":"p-ext","method":"session/prompt","params":{"sessionId":")"} +
        psid + R"(","prompt":[{"type":"text","text":"reset"}]}})");
    PumpUntil(loop, [&pacp]() { return pacp.PendingPermissionCount() == 1; });

    auto* pcoord = (*pengine)->GetSession(psid);
    REQUIRE(pcoord != nullptr);
    const auto& psnap = pcoord->Snapshot();
    REQUIRE(psnap.pending_approval.has_value());
    REQUIRE(pcoord
                ->Submit(pike::session::SessionCommand{
                    pike::session::ResolveApproval{
                        .approval_id = psnap.pending_approval->approval_id,
                        .decision = pike::session::ApprovalDecision::kReject,
                    }})
                .has_value());
    PumpUntil(loop, [&pacp]() { return pacp.PendingPermissionCount() == 0; });
    CHECK(pacp.PendingPermissionCount() == 0);
  }

  // 5. `session/load` replays UserPromptRecord images, ordered
  // AssistantTurnRecord
  //    blocks, and `"failed"` status on failed historical tool executions.
  {
    auto store = pike::session::SqliteSessionStore::Open(session_db.path(),
                                                         workspace.Path());
    REQUIRE(store.has_value());
    const std::string rich_sid = "sess-rich-replay-01";
    REQUIRE(store
                ->CreateSessionWithRecord(
                    rich_sid, "rich",
                    pike::session::ConversationRecord{
                        pike::session::UserPromptRecord{
                            .text = "inspect image",
                            .content_blocks =
                                {pike::ai::ContentBlock{pike::ai::ImageBlock{
                                     .data = "AAAA",
                                     .mime_type = "image/png",
                                 }},
                                 pike::ai::ContentBlock{pike::ai::TextBlock{
                                     .text = "inspect image",
                                 }}},
                        }},
                    {}, "r1", "2026-01-01T00:00:01Z", workspace.Path())
                .has_value());
    REQUIRE(
        store
            ->Append(
                rich_sid, "r1",
                pike::session::ConversationRecord{
                    pike::session::AssistantTurnRecord{
                        .text = "after tool",
                        .reasoning = "before tool",
                        .tool_calls = {pike::session::ToolCallRecord{
                            .id = "tc_fail_1",
                            .name = "bash",
                            .arguments = R"({"command":"false"})",
                        }},
                        .stop_reason = "tool_calls",
                        .blocks =
                            {pike::ai::AssistantBlock{pike::ai::ThinkingBlock{
                                 .thinking = "before tool"}},
                             pike::ai::AssistantBlock{pike::ai::ToolUseBlock{
                                 .id = "tc_fail_1",
                                 .name = "bash",
                                 .input_json = R"({"command":"false"})"}},
                             pike::ai::AssistantBlock{
                                 pike::ai::TextBlock{.text = "after tool"}}},
                    }},
                "r2", "2026-01-01T00:00:02Z")
            .has_value());
    REQUIRE(store
                ->Append(rich_sid, "r2",
                         pike::session::ConversationRecord{
                             pike::session::ToolExecutionRecord{
                                 .tool_call_id = "tc_fail_1",
                                 .tool_name = "bash",
                                 .success = false,
                                 .content = "exit status 1",
                             }},
                         "r3", "2026-01-01T00:00:03Z")
                .has_value());

    outbound.clear();
    acp.HandleLine(
        std::string{
            R"({"jsonrpc":"2.0","id":77,"method":"session/load","params":{"sessionId":")"} +
        rich_sid + R"(","cwd":")" + workspace.Path() + R"("}})");

    std::vector<std::string> seq;
    bool saw_image_replay = false;
    std::string initial_tool_status;
    std::string final_tool_status;
    for (const auto& m : outbound) {
      if (!m.contains("method") ||
          m["method"].get_string() != "session/update") {
        continue;
      }
      const auto& upd = m["params"]["update"];
      const std::string kind = upd["sessionUpdate"].get_string();
      seq.push_back(kind);
      if (kind == "user_message_chunk" &&
          upd["content"]["type"].get_string() == "image") {
        saw_image_replay =
            (upd["content"]["mimeType"].get_string() == "image/png" &&
             upd["content"]["data"].get_string() == "AAAA");
      }
      if (kind == "tool_call") {
        initial_tool_status = upd["status"].get_string();
      }
      if (kind == "tool_call_update") {
        final_tool_status = upd["status"].get_string();
      }
    }
    CHECK(saw_image_replay);
    CHECK(initial_tool_status == "failed");
    CHECK(final_tool_status == "failed");
    CHECK(seq ==
          std::vector<std::string>{"user_message_chunk", "user_message_chunk",
                                   "agent_thought_chunk", "tool_call",
                                   "agent_message_chunk", "tool_call_update"});
  }
}

namespace {

std::optional<std::string> FindStopReason(const std::vector<glz::generic>& out,
                                          std::string_view rpc_id) {
  for (const auto& m : out) {
    if (m.contains("id") && m["id"].is_string() &&
        m["id"].get_string() == rpc_id && m.contains("result")) {
      return m["result"]["stopReason"].get_string();
    }
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE(
    "AcpServer: queued prompt RPC ids resolve by QueuedPrompt id, and an "
    "errored run re-kicks queued ACP prompts from their raw text") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;

  ControllableStreamAdapter adapter;
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.in_memory_store = true;
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  cfg.base_session_config.recovery.max_retries = 0;
  // `/relay` expands to `/target`; expanding twice would yield TARGET-BODY.
  cfg.base_session_config.resources = pike::config::ResourceLoaderOptions{
      .cwd = workspace.Path(),
      .config_dir = workspace.Path() + "/agent",
  };
  pike::config::ResourceSnapshot resources;
  resources.cwd = workspace.Path();
  resources.prompt_templates = {
      pike::config::PromptTemplate{.name = "relay", .content = "/target"},
      pike::config::PromptTemplate{.name = "target", .content = "TARGET-BODY"},
  };
  cfg.base_session_config.initial_resources = std::move(resources);

  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  std::vector<glz::generic> outbound;
  AcpServer acp{**engine, adapter.CatalogModels(),
                [&outbound](std::string_view line) {
                  if (auto doc = ParseJson(line); doc.has_value()) {
                    outbound.push_back(std::move(*doc));
                  }
                }};
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(outbound.size() == 1);
  const std::string sid = outbound[0]["result"]["sessionId"].get_string();
  pike::session::SessionCoordinator* coord = (*engine)->GetSession(sid);
  REQUIRE(coord != nullptr);
  const auto prompt_line = [&sid](std::string_view rpc_id,
                                  std::string_view text) {
    return std::string{R"({"jsonrpc":"2.0","id":")"} + std::string{rpc_id} +
           R"(","method":"session/prompt","params":{"sessionId":")" + sid +
           R"(","prompt":[{"type":"text","text":")" + std::string{text} +
           R"("}]}})";
  };

  // 1. A non-ACP follow-up (background notification / other client) sharing
  //    the queue must not skew which ACP prompts the errored run absorbed.
  outbound.clear();
  acp.HandleLine(prompt_line("q-1", "first"));
  REQUIRE(adapter.streams.size() == 1);
  acp.HandleLine(prompt_line("q-2", "steer me"));
  REQUIRE(
      coord
          ->Submit(pike::session::SessionCommand{pike::session::SubmitPrompt{
              .prompt = "side note",
              .delivery = pike::session::PromptDelivery::kFollowUp,
              .queue_only = true,
          }})
          .has_value());
  REQUIRE(coord->Snapshot().queued_prompts.size() == 2);

  adapter.CompleteFront("turn one");  // drains steering "q-2" into turn two
  PumpUntil(loop, [&adapter]() { return adapter.streams.size() == 1; });
  adapter.FailFront("boom");
  PumpUntil(loop, [&outbound]() {
    return FindStopReason(outbound, "q-1").has_value() &&
           FindStopReason(outbound, "q-2").has_value();
  });
  CHECK(FindStopReason(outbound, "q-1") == "error");
  CHECK(FindStopReason(outbound, "q-2") == "error");
  CHECK(adapter.streams.empty());
  REQUIRE(coord->Snapshot().queued_prompts.size() == 1);
  CHECK(coord->Snapshot().queued_prompts[0].text == "side note");
  REQUIRE(coord
              ->Submit(pike::session::SessionCommand{
                  pike::session::ClearQueuedPrompts{}})
              .has_value());

  // 2. Re-kicking an unabsorbed queued ACP prompt after an errored run
  //    re-submits its raw text, expanding the template exactly once.
  outbound.clear();
  acp.HandleLine(prompt_line("x-1", "start"));
  REQUIRE(adapter.streams.size() == 1);
  acp.HandleLine(prompt_line("x-2", "/relay"));
  REQUIRE(coord->Snapshot().queued_prompts.size() == 1);
  CHECK(coord->Snapshot().queued_prompts[0].text == "/target");

  adapter.FailFront("boom again");
  PumpUntil(loop, [&outbound, &adapter]() {
    return FindStopReason(outbound, "x-1").has_value() &&
           adapter.streams.size() == 1 && adapter.prompts.size() == 4 &&
           adapter.prompts.back().ends_with("/target");
  });
  CHECK(FindStopReason(outbound, "x-1") == "error");
  CHECK_FALSE(FindStopReason(outbound, "x-2").has_value());
  REQUIRE(adapter.prompts.size() == 4);
  CHECK(adapter.prompts.back().ends_with("/target"));
  CHECK(adapter.prompts.back().find("TARGET-BODY") == std::string::npos);

  adapter.CompleteFront("relayed");
  PumpUntil(loop, [&outbound]() {
    return FindStopReason(outbound, "x-2").has_value();
  });
  CHECK(FindStopReason(outbound, "x-2") == "end_turn");

  // 3. Rebuilding a shared queue preserves FIFO and raw text. The earlier
  //    native `/relay` must run before the later ACP prompt, and neither may
  //    be expanded twice into TARGET-BODY.
  outbound.clear();
  acp.HandleLine(prompt_line("y-1", "start shared rebuild"));
  REQUIRE(adapter.streams.size() == 1);
  REQUIRE(
      coord
          ->Submit(pike::session::SessionCommand{pike::session::SubmitPrompt{
              .prompt = "/relay",
              .delivery = pike::session::PromptDelivery::kSteer,
              .queue_only = true,
          }})
          .has_value());
  acp.HandleLine(prompt_line("y-2", "ACP re-kick"));
  REQUIRE(coord->Snapshot().queued_prompts.size() == 2);
  CHECK(coord->Snapshot().queued_prompts[0].text == "/target");

  adapter.FailFront("shared rebuild failure");
  PumpUntil(loop, [&outbound, &adapter]() {
    return FindStopReason(outbound, "y-1").has_value() &&
           adapter.streams.size() == 1 && adapter.prompts.size() == 6;
  });
  REQUIRE(adapter.prompts.size() == 6);
  CHECK(adapter.prompts[5].ends_with("/target"));
  CHECK(adapter.prompts[5].find("TARGET-BODY") == std::string::npos);
  adapter.CompleteFront("native prompt complete");
  PumpUntil(loop, [&adapter]() { return adapter.prompts.size() == 7; });
  REQUIRE(adapter.prompts.size() == 7);
  CHECK(adapter.prompts.back() == "ACP re-kick");

  adapter.CompleteFront("ACP re-kick complete");
  PumpUntil(loop, [&outbound]() {
    return FindStopReason(outbound, "y-2").has_value();
  });
  CHECK(FindStopReason(outbound, "y-2") == "end_turn");
}

TEST_CASE(
    "AcpServer: shared queue rebuild preserves other client RPC ownership") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  ControllableStreamAdapter adapter;
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.in_memory_store = true;
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  cfg.base_session_config.recovery.max_retries = 0;
  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  std::vector<glz::generic> out_a;
  std::vector<glz::generic> out_b;
  AcpServer acp_a{**engine, adapter.CatalogModels(),
                  [&out_a](std::string_view line) {
                    if (auto doc = ParseJson(line); doc.has_value()) {
                      out_a.push_back(std::move(*doc));
                    }
                  }};
  AcpServer acp_b{**engine, adapter.CatalogModels(),
                  [&out_b](std::string_view line) {
                    if (auto doc = ParseJson(line); doc.has_value()) {
                      out_b.push_back(std::move(*doc));
                    }
                  }};
  acp_a.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(out_a.size() == 1);
  const std::string sid = out_a[0]["result"]["sessionId"].get_string();
  acp_b.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":2,"method":"session/load","params":{"sessionId":")"} +
      sid + R"(","replayHistory":false}})");
  pike::session::SessionCoordinator* coord = (*engine)->GetSession(sid);
  REQUIRE(coord != nullptr);
  const auto prompt_line = [&sid](std::string_view rpc_id,
                                  std::string_view text) {
    return std::string{R"({"jsonrpc":"2.0","id":")"} + std::string{rpc_id} +
           R"(","method":"session/prompt","params":{"sessionId":")" + sid +
           R"(","prompt":[{"type":"text","text":")" + std::string{text} +
           R"("}]}})";
  };

  acp_a.HandleLine(prompt_line("a-root", "root"));
  REQUIRE(adapter.streams.size() == 1);
  acp_a.HandleLine(prompt_line("a-next", "A queued"));
  acp_b.HandleLine(prompt_line("b-next", "B queued"));
  REQUIRE(coord->Snapshot().queued_prompts.size() == 2);
  const std::uint64_t b_queued_id = coord->Snapshot().queued_prompts[1].id;

  adapter.FailFront("root failure");
  PumpUntil(loop, [&adapter]() { return adapter.streams.size() == 1; });
  CHECK(FindStopReason(out_a, "a-root") == "error");
  CHECK_FALSE(FindStopReason(out_b, "b-next").has_value());
  REQUIRE(coord->Snapshot().queued_prompts.size() == 1);
  CHECK(coord->Snapshot().queued_prompts[0].id == b_queued_id);

  adapter.CompleteFront("A complete");
  PumpUntil(loop, [&adapter]() { return adapter.prompts.size() == 3; });
  REQUIRE(adapter.streams.size() == 1);
  CHECK(adapter.prompts.back() == "B queued");
  adapter.CompleteFront("B complete");
  PumpUntil(loop, [&out_a, &out_b]() {
    return FindStopReason(out_a, "a-next").has_value() &&
           FindStopReason(out_b, "b-next").has_value();
  });
  CHECK(FindStopReason(out_a, "a-next") == "end_turn");
  CHECK(FindStopReason(out_b, "b-next") == "end_turn");
}

TEST_CASE("AcpServer: admission id survives a reentrant queue subscriber") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  ControllableStreamAdapter adapter;
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.in_memory_store = true;
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  cfg.base_session_config.recovery.max_retries = 0;
  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  std::vector<glz::generic> outbound;
  AcpServer acp{**engine, adapter.CatalogModels(),
                [&outbound](std::string_view line) {
                  if (auto doc = ParseJson(line); doc.has_value()) {
                    outbound.push_back(std::move(*doc));
                  }
                }};
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(outbound.size() == 1);
  const std::string sid = outbound[0]["result"]["sessionId"].get_string();
  pike::session::SessionCoordinator* coord = (*engine)->GetSession(sid);
  REQUIRE(coord != nullptr);
  const auto prompt_line = [&sid](std::string_view rpc_id,
                                  std::string_view text) {
    return std::string{R"({"jsonrpc":"2.0","id":")"} + std::string{rpc_id} +
           R"(","method":"session/prompt","params":{"sessionId":")" + sid +
           R"(","prompt":[{"type":"text","text":")" + std::string{text} +
           R"("}]}})";
  };
  bool inject_follow_up = false;
  const auto injection_sub = coord->Subscribe(
      0,
      [&inject_follow_up, coord](const pike::session::ReadModelEvent& event) {
        if (!inject_follow_up) {
          return;
        }
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        const auto* queue =
            std::get_if<pike::session::QueuedPromptsChanged>(&patch->payload);
        if (queue == nullptr || queue->prompts.size() != 1 ||
            queue->prompts[0].raw_text != "A queued") {
          return;
        }
        inject_follow_up = false;
        REQUIRE(
            coord
                ->Submit(
                    pike::session::SessionCommand{pike::session::SubmitPrompt{
                        .prompt = "native follow-up",
                        .delivery = pike::session::PromptDelivery::kFollowUp,
                        .queue_only = true,
                    }})
                .has_value());
      });

  acp.HandleLine(prompt_line("a-root", "root"));
  inject_follow_up = true;
  acp.HandleLine(prompt_line("a-next", "A queued"));
  REQUIRE(coord->Snapshot().queued_prompts.size() == 2);
  adapter.FailFront("root failure");
  PumpUntil(loop, [&adapter]() { return adapter.streams.size() == 1; });
  CHECK(adapter.prompts.back() == "A queued");

  adapter.FailFront("re-kick failure");
  PumpUntil(loop, [&outbound, &adapter]() {
    return FindStopReason(outbound, "a-next").has_value() ||
           adapter.streams.size() == 1;
  });
  CHECK(FindStopReason(outbound, "a-next") == "error");
  CHECK(adapter.streams.empty());
  const auto& remaining = coord->Snapshot().queued_prompts;
  CHECK(remaining.size() == 1);
  if (remaining.size() == 1) {
    CHECK(remaining[0].raw_text == "native follow-up");
  }
}

TEST_CASE(
    "AcpServer: queue restoration failure is diagnostic and fail closed") {
  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  TempDir workspace;
  ControllableStreamAdapter adapter;
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = workspace.Path();
  cfg.in_memory_store = true;
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  cfg.base_session_config.approval_mode =
      pike::session::ApprovalPolicyMode::kAutoApprove;
  cfg.base_session_config.recovery.max_retries = 0;
  cfg.base_session_config.max_queued_prompts = 2;
  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  std::vector<glz::generic> outbound;
  AcpServer acp{**engine, adapter.CatalogModels(),
                [&outbound](std::string_view line) {
                  if (auto doc = ParseJson(line); doc.has_value()) {
                    outbound.push_back(std::move(*doc));
                  }
                }};
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(outbound.size() == 1);
  const std::string sid = outbound[0]["result"]["sessionId"].get_string();
  pike::session::SessionCoordinator* coord = (*engine)->GetSession(sid);
  REQUIRE(coord != nullptr);
  const auto prompt_line = [&sid](std::string_view rpc_id,
                                  std::string_view text) {
    return std::string{R"({"jsonrpc":"2.0","id":")"} + std::string{rpc_id} +
           R"(","method":"session/prompt","params":{"sessionId":")" + sid +
           R"(","prompt":[{"type":"text","text":")" + std::string{text} +
           R"("}]}})";
  };
  bool inject_on_clear = false;
  const auto injection_sub = coord->Subscribe(
      0, [&inject_on_clear, coord](const pike::session::ReadModelEvent& event) {
        if (!inject_on_clear) {
          return;
        }
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        const auto* queue =
            std::get_if<pike::session::QueuedPromptsChanged>(&patch->payload);
        if (queue == nullptr || !queue->prompts.empty()) {
          return;
        }
        inject_on_clear = false;
        for (const std::string_view text : {"injected one", "injected two"}) {
          const pike::Status st = coord->Submit(
              pike::session::SessionCommand{pike::session::SubmitPrompt{
                  .prompt = std::string{text},
                  .queue_only = true,
              }});
          INFO("injection: " << text);
          INFO("queue size: " << coord->Snapshot().queued_prompts.size());
          if (!st.has_value()) {
            INFO("injection error: " << st.error().message);
          }
          REQUIRE(st.has_value());
        }
      });

  acp.HandleLine(prompt_line("a-root", "root"));
  acp.HandleLine(prompt_line("a-next", "A queued"));
  REQUIRE(
      coord
          ->Submit(pike::session::SessionCommand{pike::session::SubmitPrompt{
              .prompt = "native queued",
              .queue_only = true,
          }})
          .has_value());
  REQUIRE(coord->Snapshot().queued_prompts.size() == 2);
  inject_on_clear = true;
  adapter.FailFront("root failure");
  PumpUntil(loop, [&adapter, coord]() {
    return coord->Snapshot().status == pike::session::SessionStatus::kClosed ||
           adapter.streams.size() == 1;
  });

  const bool restoration_diagnostic =
      std::any_of(outbound.begin(), outbound.end(), [](const auto& message) {
        return message.contains("error") &&
               message["error"].contains("message") &&
               message["error"]["message"].get_string().find(
                   "queue restoration failed") != std::string::npos;
      });
  CHECK(restoration_diagnostic);
  CHECK(coord->Snapshot().status == pike::session::SessionStatus::kClosed);
  CHECK(FindStopReason(outbound, "a-root") == "error");
  CHECK(FindStopReason(outbound, "a-next") == "cancelled");
  CHECK(adapter.streams.empty());

  // Repeat with an ACP-owned later entry. All queue entries share the same
  // deferred restoration path; an owned-entry regression must also close and
  // cancel rather than merely answering that one RPC.
  outbound.clear();
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":")"} +
      workspace.Path() + R"("}})");
  REQUIRE(outbound.size() == 1);
  const std::string owned_sid = outbound[0]["result"]["sessionId"].get_string();
  pike::session::SessionCoordinator* owned_coord =
      (*engine)->GetSession(owned_sid);
  REQUIRE(owned_coord != nullptr);
  const auto owned_prompt_line = [&owned_sid](std::string_view rpc_id,
                                              std::string_view text) {
    return std::string{R"({"jsonrpc":"2.0","id":")"} + std::string{rpc_id} +
           R"(","method":"session/prompt","params":{"sessionId":")" +
           owned_sid + R"(","prompt":[{"type":"text","text":")" +
           std::string{text} + R"("}]}})";
  };
  bool inject_owned_on_clear = false;
  const auto owned_injection_sub = owned_coord->Subscribe(
      0, [&inject_owned_on_clear,
          owned_coord](const pike::session::ReadModelEvent& event) {
        if (!inject_owned_on_clear) {
          return;
        }
        const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        const auto* queue =
            std::get_if<pike::session::QueuedPromptsChanged>(&patch->payload);
        if (queue == nullptr || !queue->prompts.empty()) {
          return;
        }
        inject_owned_on_clear = false;
        for (const std::string_view text :
             {"owned injected one", "owned injected two"}) {
          REQUIRE(owned_coord
                      ->Submit(pike::session::SessionCommand{
                          pike::session::SubmitPrompt{
                              .prompt = std::string{text},
                              .queue_only = true,
                          }})
                      .has_value());
        }
      });
  acp.HandleLine(owned_prompt_line("owned-root", "owned root"));
  acp.HandleLine(owned_prompt_line("owned-next-1", "owned one"));
  acp.HandleLine(owned_prompt_line("owned-next-2", "owned two"));
  REQUIRE(owned_coord->Snapshot().queued_prompts.size() == 2);
  inject_owned_on_clear = true;
  adapter.FailFront("owned root failure");
  PumpUntil(loop, [&adapter, owned_coord]() {
    return owned_coord->Snapshot().status ==
               pike::session::SessionStatus::kClosed ||
           adapter.streams.size() == 1;
  });
  CHECK(owned_coord->Snapshot().status ==
        pike::session::SessionStatus::kClosed);
  CHECK(FindStopReason(outbound, "owned-next-1") == "cancelled");
  CHECK(FindStopReason(outbound, "owned-next-2") == "cancelled");
  CHECK(adapter.streams.empty());
}

TEST_CASE(
    "AcpServer: standalone SessionMcpController wires the session "
    "McpRuntimePort without a base_session_config") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string ws = dir.Path() + "/ws";
  std::error_code ec;
  std::filesystem::create_directories(ws, ec);
  ScopedEnvAcp env_cfg{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnvAcp env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  pike::EventLoop loop;
  auto pool = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool.has_value());
  MockAdapter adapter{MockScript{}};
  WorkspaceEngine::Config cfg;
  cfg.default_workspace_root = ws;
  cfg.in_memory_store = true;
  cfg.base_session_config.model = "mock-model";
  cfg.base_session_config.provider = "mock";
  auto engine = WorkspaceEngine::Create(loop, adapter, **pool, std::move(cfg));
  REQUIRE(engine.has_value());

  // No controller passed: AcpServer owns one built without
  // `base_session_config`, which must still wire `mcp_runtime`.
  std::vector<glz::generic> outbound;
  AcpServer acp{**engine, {}, [&outbound](std::string_view line) {
                  if (auto doc = ParseJson(line); doc.has_value()) {
                    outbound.push_back(std::move(*doc));
                  }
                }};
  acp.HandleLine(
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{"cwd":")"} +
      ws + R"(","mcpServers":[{"name":"demo","command":")" +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["normal"],"exposure":"direct"}]}})");
  REQUIRE(outbound.size() == 1);
  const std::string sid = outbound[0]["result"]["sessionId"].get_string();
  auto* coord = (*engine)->GetSession(sid);
  REQUIRE(coord != nullptr);

  auto* pipe = (*engine)->GetSessionPipeline(coord);
  REQUIRE(pipe != nullptr);
  const auto names = pipe->ActiveToolNames();
  CHECK(std::find(names.begin(), names.end(), "mcp__demo__echo") !=
        names.end());
  REQUIRE(!coord->Snapshot().mcp_servers.empty());
  CHECK(coord->Snapshot().mcp_servers[0].name == "demo");
}
