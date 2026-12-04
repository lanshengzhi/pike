#include "SessionTestFixture.hpp"
#include "TestPaths.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::ai::InferenceRequest;
using pike::ai::MockScript;
using pike::ai::ModelRuntime;
using pike::ai::ToolCall;
using pike::ai::ToolSchema;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::ReloadResources;
using pike::session::ResourcesReloaded;
using pike::session::RuntimeContextDeltaRecord;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionGenesisRecord;
using pike::session::SessionMcpAttachment;
using pike::session::SessionMcpMode;
using pike::session::SessionMcpOptions;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::test::SubmitPromptAndWait;
using pike::test::TempDir;
using pike::test::TextTurn;
using pike::test::ToolTurn;
using pike::test::WriteFile;
using pike::tools::McpConfigScope;
using pike::tools::McpServerDefinition;
using pike::tools::McpTransport;
using pike::tools::ToolExposure;
using pike::tools::ToolPipeline;

ToolCall MakeCall(std::string id, std::string name, std::string args) {
  return ToolCall{.index = 0,
                  .id = std::move(id),
                  .name = std::move(name),
                  .arguments = std::move(args)};
}

std::string MakeCodemodeArgs(std::string_view code) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.EndObject();
  return w.Finish();
}

McpServerDefinition MakeFakeStdioServer(std::string name, std::string mode,
                                        ToolExposure exposure) {
  McpServerDefinition def;
  def.transport = McpTransport::kStdio;
  def.scope = McpConfigScope::kExplicit;
  def.source_path = "test";
  def.exposure = exposure;
  def.stdio.name = std::move(name);
  def.stdio.argv = {pike::test::FakeMcpServerBin(), std::move(mode)};
  return def;
}

pike::Status WaitForMcpStartup(pike::EventLoop& loop,
                               SessionMcpAttachment& mcp) {
  std::optional<pike::Status> status;
  pike::AsyncOp watch =
      mcp.WatchStartup([&status](pike::Status st) { status = std::move(st); });
  if (!status.has_value() && watch.op != 0) {
    PIKE_TRY(loop.RunUntil(watch.op,
                           pike::EventLoop::Now() + std::chrono::seconds{10}));
  }
  REQUIRE(status.has_value());
  return *status;
}

pike::Status ReloadAndWait(pike::EventLoop& loop,
                           SessionCoordinator& coordinator) {
  const pike::OpId done_op = loop.CreateOp();
  bool reloaded = false;
  [[maybe_unused]] auto sub = coordinator.Subscribe(
      [&loop, done_op, &reloaded](const ReadModelEvent& ev) {
        const auto* patch = std::get_if<ReadModelPatch>(&ev);
        if (patch == nullptr) {
          return;
        }
        if (std::holds_alternative<ResourcesReloaded>(patch->payload)) {
          reloaded = true;
          loop.Complete(done_op);
        }
      });
  PIKE_TRY(coordinator.Submit(SessionCommand{ReloadResources{}}));
  if (!reloaded) {
    PIKE_TRY(loop.RunUntil(done_op,
                           pike::EventLoop::Now() + std::chrono::seconds{10}));
  }
  return pike::Ok();
}

const SessionGenesisRecord* FindGenesis(const ReadModelBase& snap) {
  for (const auto& rec : snap.records) {
    if (const auto* g = std::get_if<SessionGenesisRecord>(&rec.record)) {
      return g;
    }
  }
  return nullptr;
}

std::size_t CountGenesis(const ReadModelBase& snap) {
  std::size_t count = 0U;
  for (const auto& rec : snap.records) {
    if (std::holds_alternative<SessionGenesisRecord>(rec.record)) {
      ++count;
    }
  }
  return count;
}

std::vector<RuntimeContextDeltaRecord> CollectDeltas(
    const ReadModelBase& snap) {
  std::vector<RuntimeContextDeltaRecord> deltas;
  for (const auto& rec : snap.records) {
    if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(&rec.record)) {
      deltas.push_back(*d);
    }
  }
  return deltas;
}

const ToolSchema* FindToolSchema(const std::vector<ToolSchema>& tools,
                                 std::string_view name) {
  for (const ToolSchema& t : tools) {
    if (t.name == name) {
      return &t;
    }
  }
  return nullptr;
}

std::string WriteProjectMcpJson(std::string_view server_name,
                                std::string_view mode,
                                std::string_view exposure) {
  const std::string bin_json =
      pike::json::QuoteString(pike::test::FakeMcpServerBin());
  return std::string{R"({"mcp_servers":{")"} + std::string{server_name} +
         R"(":{"command":)" + bin_json + R"(,"args":[")" + std::string{mode} +
         R"("],"exposure":")" + std::string{exposure} + R"("}}})";
}

}  // namespace

TEST_CASE(
    "Script Execution cache stability: Session Genesis excludes deferred tools "
    "and stays byte-identical across in-sandbox discovery and tool search") {
  pike::EventLoop loop;
  TempDir workspace;
  auto pool_res = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool_res.has_value());
  auto pool = std::move(*pool_res);

  ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path(), .offload_pool = pool.get()}};

  const std::string codemode_script = R"JS(
    const hits = await searchTools("structured object", { namespace: "demo" });
    const decl = await describeTool("mcp__demo__structured_ok");
    const res = await tools.mcp__demo__structured_ok({});
    return {
      found: hits.map(h => h.name),
      hasSumField: decl.includes("sum"),
      sum: res.sum,
    };
  )JS";

  MockScript script;
  script.turns = {
      // Prompt 1: discover & execute deferred MCP tool inside codemode directly
      // without running top-level tool_search.
      ToolTurn(
          {MakeCall("cm_1", "codemode", MakeCodemodeArgs(codemode_script))}),
      TextTurn("codemode finished"),
      // Prompt 2: top-level tool_search activates the deferred MCP tool.
      ToolTurn({MakeCall("ts_1", "tool_search",
                         R"({"query":"structured object"})")}),
      TextTurn("search finished"),
  };
  auto adapter = ModelRuntime::CreateMock(std::move(script));

  SessionMcpOptions mcp_opts;
  mcp_opts.mode = SessionMcpMode::kExplicitOnly;
  SessionMcpAttachment mcp{
      loop,
      std::move(mcp_opts),
      {MakeFakeStdioServer("demo", "structured", ToolExposure::kDeferred)}};

  SessionCoordinator::Config sess_cfg;
  sess_cfg.model = "mock-model";
  sess_cfg.provider = "mock";
  sess_cfg.user_bash_working_directory = workspace.Path();
  sess_cfg.offload_pool = pool.get();
  sess_cfg.mcp_runtime = &mcp.Port();

  SessionOpenSpec spec = SessionOpenSpec::InMemory("cm-cache-deferred");
  spec.cwd = workspace.Path();
  auto coord_res = SessionCoordinator::Open(loop, adapter, pipeline,
                                            std::move(sess_cfg), spec);
  REQUIRE(coord_res.has_value());
  auto coord = std::move(*coord_res);

  mcp.BindSession(*coord, pipeline, workspace.Path());
  REQUIRE(mcp.Start(/*project_trusted=*/false, /*fail_fast=*/true).has_value());
  REQUIRE(WaitForMcpStartup(loop, mcp).has_value());

  // Prompt 1: codemode discovers and calls deferred MCP tool directly.
  REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"run codemode"})
              .has_value());

  REQUIRE(CountGenesis(coord->Snapshot()) == 1U);
  const SessionGenesisRecord* genesis_after_p1 = FindGenesis(coord->Snapshot());
  REQUIRE(genesis_after_p1 != nullptr);
  const SessionGenesisRecord frozen_snapshot = *genesis_after_p1;

  // Session Genesis must contain codemode without inlining kDeferred MCP tools.
  const ToolSchema* frozen_cm =
      FindToolSchema(frozen_snapshot.frozen_tools, "codemode");
  REQUIRE(frozen_cm != nullptr);
  CHECK(frozen_cm->description.find("mcp__demo__structured_ok") ==
        std::string::npos);
  CHECK(FindToolSchema(frozen_snapshot.frozen_tools,
                       "mcp__demo__structured_ok") == nullptr);

  // Verify codemode tool execution actually succeeded with sum=7.
  const auto* cm_rec = pike::test::FindRecord<ToolExecutionRecord>(
      coord->Snapshot(),
      [](const ToolExecutionRecord& r) { return r.tool_call_id == "cm_1"; });
  REQUIRE(cm_rec != nullptr);
  const auto& cm_exec = std::get<ToolExecutionRecord>(cm_rec->record);
  CHECK(cm_exec.success);
  CHECK(cm_exec.content.find("\"sum\": 7") != std::string::npos);

  // Requests 0 and 1 (before and after codemode) must have byte-identical
  // system prompt, tool declarations, and append-only message prefix!
  REQUIRE(adapter.Inference().RecordedRequests().size() == 2U);
  const InferenceRequest req0 = adapter.Inference().RecordedRequests()[0];
  const InferenceRequest req1 = adapter.Inference().RecordedRequests()[1];
  CHECK(req0.system == req1.system);
  CHECK(req0.tools == req1.tools);
  CHECK(req0.cache.cache_system);
  CHECK(req0.cache.cache_tools);
  CHECK(req1.cache.cache_system);
  CHECK(req1.cache.cache_tools);
  REQUIRE(req1.messages.size() > req0.messages.size());
  CHECK(req1.messages[0] == req0.messages[0]);

  // Prompt 2: run top-level tool_search to activate mcp__demo__structured_ok.
  REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"search tools"})
              .has_value());

  // Session Genesis must NEVER be mutated or duplicated.
  CHECK(CountGenesis(coord->Snapshot()) == 1U);
  const SessionGenesisRecord* genesis_after_p2 = FindGenesis(coord->Snapshot());
  REQUIRE(genesis_after_p2 != nullptr);
  CHECK(*genesis_after_p2 == frozen_snapshot);

  // Request 2 (turn 1 of prompt 2) still matches frozen_tools; Request 3
  // (turn 2 after tool_search) keeps the entire frozen_tools prefix
  // byte-identical (including codemode!) and appends only the newly activated
  // tool via RuntimeContextDeltaRecord.
  REQUIRE(adapter.Inference().RecordedRequests().size() == 4U);
  const InferenceRequest& req2 = adapter.Inference().RecordedRequests()[2];
  const InferenceRequest& req3 = adapter.Inference().RecordedRequests()[3];
  CHECK(req2.system == req0.system);
  CHECK(req2.tools == req0.tools);
  CHECK(req3.system == req0.system);
  REQUIRE(req3.tools.size() == req0.tools.size() + 2U);
  for (std::size_t i = 0U; i < req0.tools.size(); ++i) {
    CHECK(req3.tools[i] == req0.tools[i]);
  }
  CHECK(FindToolSchema(req3.tools, "mcp__demo__structured_ok") != nullptr);
  CHECK(FindToolSchema(req3.tools, "mcp__demo__structured_err") != nullptr);
  CHECK(req3.cache.cache_system);
  CHECK(req3.cache.cache_tools);

  const auto deltas = CollectDeltas(coord->Snapshot());
  REQUIRE(deltas.size() == 1U);
  CHECK(deltas[0].kind == "tool_search");
  REQUIRE(deltas[0].added_tools.size() == 2U);
  CHECK(FindToolSchema(deltas[0].added_tools, "mcp__demo__structured_ok") !=
        nullptr);
  CHECK(FindToolSchema(deltas[0].added_tools, "mcp__demo__structured_err") !=
        nullptr);

  // Tear down in reverse ownership order.
  coord.reset();
}

TEST_CASE(
    "Script Execution cache stability: mid-session MCP reload additions and "
    "removals propagate solely via append-only Runtime Context Delta") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir config_dir;
  REQUIRE(::mkdir((workspace.Path() + "/.pike").c_str(), 0755) == 0);

  auto pool_res = pike::OffloadPool::CreateInline(loop);
  REQUIRE(pool_res.has_value());
  auto pool = std::move(*pool_res);

  ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path(), .offload_pool = pool.get()}};

  const std::string discover_and_call = R"JS(
    const hits = await searchTools("structured", { namespace: "srv_deferred" });
    const decl = await describeTool("mcp__srv_deferred__structured_ok");
    const res = await tools.mcp__srv_deferred__structured_ok({});
    return { hitCount: hits.length, hasSum: decl.includes("sum"), sum: res.sum };
  )JS";

  MockScript script;
  script.turns = {
      // Prompt 1: baseline before any MCP servers exist.
      TextTurn("baseline reply"),
      // Prompt 2: after adding deferred MCP server via reload, codemode
      // discovers and calls it immediately.
      ToolTurn({MakeCall("cm_after_reload", "codemode",
                         MakeCodemodeArgs(discover_and_call))}),
      TextTurn("used deferred server"),
      // Prompt 3: after replacing with a direct MCP server via reload.
      TextTurn("direct server visible"),
      // Prompt 4: after removing all MCP servers via reload.
      TextTurn("servers removed"),
  };
  auto adapter = ModelRuntime::CreateMock(std::move(script));

  SessionMcpOptions mcp_opts;
  mcp_opts.mode = SessionMcpMode::kDiscoverConfig;
  mcp_opts.default_config_dir = config_dir.Path();
  SessionMcpAttachment mcp{loop, std::move(mcp_opts), {}};

  SessionCoordinator::Config sess_cfg;
  sess_cfg.model = "mock-model";
  sess_cfg.provider = "mock";
  sess_cfg.user_bash_working_directory = workspace.Path();
  sess_cfg.offload_pool = pool.get();
  sess_cfg.mcp_runtime = &mcp.Port();
  sess_cfg.resources = {
      .cwd = workspace.Path(),
      .config_dir = config_dir.Path(),
      .project_trust_override = true,
  };

  SessionOpenSpec spec = SessionOpenSpec::InMemory("cm-cache-reload");
  spec.cwd = workspace.Path();
  auto coord_res = SessionCoordinator::Open(loop, adapter, pipeline,
                                            std::move(sess_cfg), spec);
  REQUIRE(coord_res.has_value());
  auto coord = std::move(*coord_res);

  mcp.BindSession(*coord, pipeline, workspace.Path());
  REQUIRE(mcp.Start(/*project_trusted=*/true, /*fail_fast=*/true).has_value());
  REQUIRE(WaitForMcpStartup(loop, mcp).has_value());

  // Turn 1 (baseline): freezes Session Genesis with no MCP servers.
  REQUIRE(
      SubmitPromptAndWait(loop, *coord, SubmitPrompt{"turn 1"}).has_value());
  REQUIRE(CountGenesis(coord->Snapshot()) == 1U);
  const SessionGenesisRecord genesis_t1 = *FindGenesis(coord->Snapshot());
  REQUIRE(adapter.Inference().RecordedRequests().size() == 1U);
  const InferenceRequest req_t1 = adapter.Inference().RecordedRequests()[0];
  CHECK(req_t1.system == genesis_t1.frozen_system_prompt);
  CHECK(req_t1.tools == genesis_t1.frozen_tools);
  CHECK(req_t1.cache.cache_system);
  CHECK(req_t1.cache.cache_tools);

  // Mid-session update 1: connect a kDeferred MCP server via .pike/mcp.json +
  // ReloadResources.
  const std::string mcp_json_path = workspace.Path() + "/.pike/mcp.json";
  WriteFile(mcp_json_path,
            WriteProjectMcpJson("srv_deferred", "structured", "deferred"));
  REQUIRE(ReloadAndWait(loop, *coord).has_value());

  REQUIRE(
      SubmitPromptAndWait(loop, *coord, SubmitPrompt{"turn 2"}).has_value());
  REQUIRE(adapter.Inference().RecordedRequests().size() == 3U);
  const InferenceRequest req_t2 = adapter.Inference().RecordedRequests()[1];
  const InferenceRequest req_t2_after =
      adapter.Inference().RecordedRequests()[2];

  // Session Genesis is untouched; system prompt is byte-identical; frozen_tools
  // prefix (including codemode!) is byte-identical; earlier Turn 1 messages are
  // untouched; new MCP server info is appended as a RuntimeContextDeltaRecord.
  CHECK(CountGenesis(coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(coord->Snapshot()) == genesis_t1);
  CHECK(req_t2.system == req_t1.system);
  CHECK(req_t2_after.system == req_t1.system);
  REQUIRE(req_t2.tools.size() >= req_t1.tools.size());
  for (std::size_t i = 0U; i < req_t1.tools.size(); ++i) {
    CHECK(req_t2.tools[i] == req_t1.tools[i]);
  }
  CHECK(FindToolSchema(req_t2.tools, "mcp__srv_deferred__structured_ok") ==
        nullptr);
  REQUIRE(req_t2.messages.size() >= 4U);
  CHECK(req_t2.messages[0] == req_t1.messages[0]);
  CHECK(req_t2.messages[2].content.find("<system_reminder>") !=
        std::string::npos);
  CHECK(req_t2.messages[2].content.find("srv_deferred") != std::string::npos);
  // CachePlan uses a single trailing message breakpoint (`[last_idx]`, aligned
  // with Pi) so KV-cache prefix matching extends smoothly across turns.
  REQUIRE(req_t2.cache.message_breakpoints.size() == 1U);
  CHECK(req_t2.cache.message_breakpoints[0] == req_t2.messages.size() - 1U);

  // Confirm codemode actually discovered & called the newly added deferred
  // tool.
  const auto* cm_rec = pike::test::FindRecord<ToolExecutionRecord>(
      coord->Snapshot(), [](const ToolExecutionRecord& r) {
        return r.tool_call_id == "cm_after_reload";
      });
  REQUIRE(cm_rec != nullptr);
  const auto& cm_exec = std::get<ToolExecutionRecord>(cm_rec->record);
  CHECK(cm_exec.success);
  CHECK(cm_exec.content.find("\"sum\": 7") != std::string::npos);

  // Mid-session update 2: replace with a kDirect MCP server via reload.
  WriteFile(mcp_json_path,
            WriteProjectMcpJson("srv_direct", "normal", "direct"));
  REQUIRE(ReloadAndWait(loop, *coord).has_value());
  REQUIRE(
      SubmitPromptAndWait(loop, *coord, SubmitPrompt{"turn 3"}).has_value());

  REQUIRE(adapter.Inference().RecordedRequests().size() == 4U);
  const InferenceRequest req_t3 = adapter.Inference().RecordedRequests()[3];
  CHECK(CountGenesis(coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(coord->Snapshot()) == genesis_t1);
  CHECK(req_t3.system == req_t1.system);
  // Frozen prefix tools (including codemode!) remain byte-identical!
  for (std::size_t i = 0U; i < req_t1.tools.size(); ++i) {
    CHECK(req_t3.tools[i] == req_t1.tools[i]);
  }
  CHECK(FindToolSchema(req_t3.tools, "mcp__srv_direct__echo") != nullptr);
  // Earlier compiled messages remain byte-identical!
  for (std::size_t i = 0U; i < req_t2_after.messages.size(); ++i) {
    CHECK(req_t3.messages[i] == req_t2_after.messages[i]);
  }

  // Mid-session update 3: remove MCP config via reload -> direct tools removed
  // solely via append-only RuntimeContextDeltaRecord::removed_tools.
  REQUIRE(::unlink(mcp_json_path.c_str()) == 0);
  REQUIRE(ReloadAndWait(loop, *coord).has_value());
  REQUIRE(
      SubmitPromptAndWait(loop, *coord, SubmitPrompt{"turn 4"}).has_value());

  REQUIRE(adapter.Inference().RecordedRequests().size() == 5U);
  const InferenceRequest& req_t4 = adapter.Inference().RecordedRequests()[4];
  CHECK(CountGenesis(coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(coord->Snapshot()) == genesis_t1);
  CHECK(req_t4.system == req_t1.system);
  CHECK(FindToolSchema(req_t4.tools, "mcp__srv_direct__echo") == nullptr);
  const ToolSchema* cm_t4 = FindToolSchema(req_t4.tools, "codemode");
  REQUIRE(cm_t4 != nullptr);
  CHECK(*cm_t4 == *FindToolSchema(genesis_t1.frozen_tools, "codemode"));
  // Earlier compiled messages remain byte-identical!
  for (std::size_t i = 0U; i < req_t3.messages.size(); ++i) {
    CHECK(req_t4.messages[i] == req_t3.messages[i]);
  }

  const auto deltas = CollectDeltas(coord->Snapshot());
  REQUIRE(deltas.size() == 3U);
  CHECK(deltas[0].kind == "resources_reload");
  CHECK(deltas[1].kind == "resources_reload");
  CHECK(FindToolSchema(deltas[1].added_tools, "mcp__srv_direct__echo") !=
        nullptr);
  CHECK(deltas[2].kind == "resources_reload");
  CHECK(std::ranges::find(deltas[2].removed_tools, "mcp__srv_direct__echo") !=
        deltas[2].removed_tools.end());

  coord.reset();
}
