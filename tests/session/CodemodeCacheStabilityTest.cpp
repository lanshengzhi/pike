#include "TestDsl.hpp"

#include <unistd.h>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;

const SessionGenesisRecord* FindGenesis(const ReadModelBase& s) {
  const auto* e =
      FindRecord<SessionGenesisRecord>(s, [](const auto&) { return true; });
  return (e && e->record) ? &std::get<SessionGenesisRecord>(*e->record)
                          : nullptr;
}
std::size_t CountGenesis(const ReadModelBase& s) {
  return static_cast<std::size_t>(
      std::ranges::count_if(s.records, [](const auto& r) {
        return r.record &&
               std::holds_alternative<SessionGenesisRecord>(*r.record);
      }));
}
std::vector<RuntimeContextDeltaRecord> CollectDeltas(const ReadModelBase& s) {
  std::vector<RuntimeContextDeltaRecord> out;
  for (const auto& r : s.records)
    if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(r.record.get()))
      out.push_back(*d);
  return out;
}
const ToolSchema* FindSchema(const std::vector<ToolSchema>& ts,
                             std::string_view n) {
  const auto it = std::ranges::find(ts, n, &ToolSchema::name);
  return it != ts.end() ? &*it : nullptr;
}
template <typename T>
void CheckPrefixEq(const std::vector<T>& base, const std::vector<T>& next) {
  REQUIRE(next.size() >= base.size());
  for (std::size_t i = 0U; i < base.size(); ++i) {
    CAPTURE(i);
    CHECK(next[i] == base[i]);
  }
}

struct McpCodemodeHarness {
  EventLoop loop{};
  TempDir ws{}, cfg_dir{};
  std::unique_ptr<OffloadPool> pool{*OffloadPool::CreateInline(loop)};
  ToolPipeline pipeline;
  ModelRuntime adapter;
  std::unique_ptr<SessionCoordinator> coord{};

  McpCodemodeHarness(std::string id, MockScript script, SessionMcpMode mode,
                     std::vector<McpServerDefinition> servers, bool trust)
      : pipeline(
            loop,
            {.workspace_root = ws.Path(),
             .selection = {.cli_tools = std::vector<std::string>{"+codemode"}},
             .offload_pool = pool.get()}),
        adapter(ModelRuntime::CreateMock(std::move(script))) {
    SessionCoordinator::Config sc{
        .model = "mock-model",
        .provider = "mock",
        .user_bash_working_directory = ws.Path(),
        .mcp = {.mode = mode,
                .explicit_servers = std::move(servers),
                .default_config_dir = mode == SessionMcpMode::kDiscoverConfig
                                          ? cfg_dir.Path()
                                          : "",
                .fail_fast = true},
        .offload_pool = pool.get()};
    if (trust)
      sc.resources =
          config::ResourceLoaderOptions{.cwd = ws.Path(),
                                        .config_dir = cfg_dir.Path(),
                                        .project_trust_override = true};
    coord = OpenInMemorySession(loop, adapter, pipeline, std::move(id),
                                std::move(sc));
    REQUIRE(WaitForMcpStartup(loop, *coord).has_value());
  }
  ~McpCodemodeHarness() { coord.reset(); }
};

}  // namespace

TEST_CASE("Script Execution cache stability: Genesis excludes deferred tools") {
  const std::string code =
      "const hits=await searchTools('structured object',{namespace:'demo'});"
      "const decl=await describeTool('mcp__demo__structured_ok');"
      "const res=await tools.mcp__demo__structured_ok({});"
      "return "
      "{found:hits.map(h=>h.name),hasSumField:decl.includes('sum'),sum:res.sum}"
      ";";
  McpCodemodeHarness h{
      "cm-cache-deferred",
      {.turns = {ToolTurn({CodemodeCall("cm_1", code)}),
                 TextTurn("codemode finished"),
                 ToolTurn({MakeToolCall("ts_1", "tool_search",
                                        R"({"query":"structured object"})")}),
                 TextTurn("search finished")}},
      SessionMcpMode::kExplicitOnly,
      {MakeFakeStdioMcpServer("demo", "structured", ToolExposure::kDeferred)},
      false};

  REQUIRE(PromptSync(h.loop, *h.coord, "run codemode").has_value());
  REQUIRE(CountGenesis(h.coord->Snapshot()) == 1U);
  const auto* g1 = FindGenesis(h.coord->Snapshot());
  REQUIRE(g1 != nullptr);
  const SessionGenesisRecord frozen = *g1;
  const auto* fcm = FindSchema(frozen.frozen_tools, "codemode");
  REQUIRE(fcm != nullptr);
  CHECK(fcm->description.find("mcp__demo__structured_ok") == std::string::npos);
  CHECK(FindSchema(frozen.frozen_tools, "mcp__demo__structured_ok") == nullptr);
  const auto* cm = FindToolRecord(h.coord->Snapshot(), "cm_1");
  REQUIRE(cm != nullptr);
  CHECK(cm->success);
  CHECK(cm->content.find("\"sum\": 7") != std::string::npos);

  const auto r1 = h.adapter.Inference().RecordedRequests();
  REQUIRE(r1.size() == 2U);
  const InferenceRequest req0 = r1[0], req1 = r1[1];
  CHECK(req0.system == req1.system);
  CHECK(req0.tools == req1.tools);
  CHECK(req0.cache.cache_system);
  CHECK(req0.cache.cache_tools);
  CHECK(req1.cache.cache_system);
  CHECK(req1.cache.cache_tools);
  REQUIRE(req1.messages.size() > req0.messages.size());
  CHECK(req1.messages[0] == req0.messages[0]);

  REQUIRE(PromptSync(h.loop, *h.coord, "search tools").has_value());
  CHECK(CountGenesis(h.coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(h.coord->Snapshot()) == frozen);
  const auto r2 = h.adapter.Inference().RecordedRequests();
  REQUIRE(r2.size() == 4U);
  CHECK(r2[2].system == req0.system);
  CHECK(r2[2].tools == req0.tools);
  CHECK(r2[2].cache.routing_key == req0.cache.routing_key);
  CHECK(r2[3].system == req0.system);
  CHECK(r2[3].tools.size() > req0.tools.size());
  CHECK(r2[3].tool_prefix_key == req0.cache.routing_key);
  CHECK(r2[3].cache.routing_key != req0.cache.routing_key);
  CHECK(FindSchema(r2[3].tools, "mcp__demo__structured_ok") != nullptr);
  CHECK(FindSchema(r2[3].tools, "tool_search") != nullptr);
  CHECK(FindSchema(r2[3].tools, "tool_call") == nullptr);
  CHECK(r2[3].cache.cache_system);
  CHECK(r2[3].cache.cache_tools);
  const auto* ts = FindToolRecord(h.coord->Snapshot(), "ts_1");
  REQUIRE(ts != nullptr);
  CHECK(ts->success);
  CheckHas(ts->content, "mcp__demo__structured_ok");
  CheckLacks(ts->content, "inputSchema");
  const auto changes = CollectDeltas(h.coord->Snapshot());
  REQUIRE(changes.size() == 1);
  REQUIRE(changes.front().tool_selection.has_value());
  CHECK_FALSE(changes.front().tool_selection->added.empty());
}

TEST_CASE("Script Execution cache stability: MCP reload via context deltas") {
  const std::string code =
      "const hits=await searchTools('structured',{namespace:'srv_deferred'});"
      "const decl=await describeTool('mcp__srv_deferred__structured_ok');"
      "const res=await tools.mcp__srv_deferred__structured_ok({});"
      "return {hitCount:hits.length,hasSum:decl.includes('sum'),sum:res.sum};";
  McpCodemodeHarness h{
      "cm-cache-reload",
      {.turns = {TextTurn("baseline"),
                 ToolTurn({CodemodeCall("cm_after_reload", code)}),
                 TextTurn("used deferred"), TextTurn("direct visible"),
                 TextTurn("removed")}},
      SessionMcpMode::kDiscoverConfig,
      {},
      true};
  CreateDirectories(h.ws.Path() + "/.pike");
  const std::string mj = h.ws.Path() + "/.pike/mcp.json";
  auto reload_turn = [&](std::string p) {
    REQUIRE(SubmitAndWaitPatch<ResourcesReloaded>(h.loop, *h.coord,
                                                  ReloadResources{})
                .has_value());
    REQUIRE(PromptSync(h.loop, *h.coord, std::move(p)).has_value());
  };

  REQUIRE(PromptSync(h.loop, *h.coord, "t1").has_value());
  REQUIRE(CountGenesis(h.coord->Snapshot()) == 1U);
  const SessionGenesisRecord g1 = *FindGenesis(h.coord->Snapshot());
  REQUIRE(h.adapter.Inference().RecordedRequests().size() == 1U);
  const InferenceRequest rt1 = h.adapter.Inference().RecordedRequests()[0];
  CHECK(rt1.system == RenderGenesis(g1));
  CHECK(rt1.tools == g1.frozen_tools);
  CHECK(rt1.cache.cache_system);
  CHECK(rt1.cache.cache_tools);

  WriteFile(mj,
            MakeFakeProjectMcpJson("srv_deferred", "structured", "deferred"));
  reload_turn("t2");
  REQUIRE(h.adapter.Inference().RecordedRequests().size() == 3U);
  const InferenceRequest rt2 = h.adapter.Inference().RecordedRequests()[1],
                         rt2a = h.adapter.Inference().RecordedRequests()[2];
  CHECK(CountGenesis(h.coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(h.coord->Snapshot()) == g1);
  CHECK(rt2.system == rt1.system);
  CHECK(rt2a.system == rt1.system);
  CHECK(FindSchema(rt2.tools, "tool_search") != nullptr);
  CHECK(rt2a.tools == rt2.tools);
  CHECK(rt2.tool_prefix_key == rt1.cache.routing_key);
  CHECK(FindSchema(rt2.tools, "mcp__srv_deferred__structured_ok") == nullptr);
  REQUIRE(rt2.messages.size() >= 4U);
  CHECK(rt2.messages[0] == rt1.messages[0]);
  CheckContainsAll(rt2.messages[2].content,
                   {"<system_reminder>", "srv_deferred"});
  REQUIRE(rt2.cache.message_breakpoints.size() == 1U);
  CHECK(rt2.cache.message_breakpoints[0] == rt2.messages.size() - 1U);
  const auto* cm = FindToolRecord(h.coord->Snapshot(), "cm_after_reload");
  REQUIRE(cm != nullptr);
  CHECK(cm->success);
  CHECK(cm->content.find("\"sum\": 7") != std::string::npos);

  WriteFile(mj, MakeFakeProjectMcpJson("srv_direct", "normal", "direct"));
  reload_turn("t3");
  REQUIRE(h.adapter.Inference().RecordedRequests().size() == 4U);
  const InferenceRequest rt3 = h.adapter.Inference().RecordedRequests()[3];
  CHECK(CountGenesis(h.coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(h.coord->Snapshot()) == g1);
  CHECK(rt3.system == rt1.system);
  CHECK(FindSchema(rt3.tools, "mcp__srv_direct__echo") != nullptr);
  CHECK(FindSchema(rt3.tools, "tool_search") == nullptr);
  CHECK(rt3.cache.routing_key != rt1.cache.routing_key);
  CheckPrefixEq(rt2a.messages, rt3.messages);

  REQUIRE(::unlink(mj.c_str()) == 0);
  reload_turn("t4");
  REQUIRE(h.adapter.Inference().RecordedRequests().size() == 5U);
  const InferenceRequest& rt4 = h.adapter.Inference().RecordedRequests()[4];
  CHECK(CountGenesis(h.coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(h.coord->Snapshot()) == g1);
  CHECK(rt4.system == rt1.system);
  CHECK(rt4.tools == rt1.tools);
  CHECK(rt4.cache.routing_key == rt1.cache.routing_key);
  const auto* cm4 = FindSchema(rt4.tools, "codemode");
  REQUIRE(cm4 != nullptr);
  CHECK(*cm4 == *FindSchema(g1.frozen_tools, "codemode"));
  CheckPrefixEq(rt3.messages, rt4.messages);

  // Each MCP reload transition emits ONE atomic RuntimeContextDeltaRecord
  // combining structured section patches and tool_selection.
  const auto ds = CollectDeltas(h.coord->Snapshot());
  REQUIRE(ds.size() == 3U);
  CHECK(ds[0].tool_selection.has_value());
  CheckContainsAll(
      FormatContextDelta(ds[0]),
      {"Updated system prompt section \"codemode\":",
       "Updated system prompt section \"mcp_servers\":", "srv_deferred"});
  CHECK(ds[1].tool_selection.has_value());
  CheckContainsAll(FormatContextDelta(ds[1]),
                   {"Updated system prompt section \"rules\":",
                    "MCP server tools are available under",
                    "Removed system prompt section \"codemode\".",
                    "Removed system prompt section \"mcp_servers\"."});
  CHECK(ds[2].tool_selection.has_value());
  CheckContainsAll(FormatContextDelta(ds[2]),
                   {"Updated system prompt section \"rules\":"});
  CheckLacks(FormatContextDelta(ds[2]), "MCP server tools are available under");
}

TEST_CASE(
    "Script Execution cache stability: mode=only hides direct tools and keeps "
    "Genesis stable") {
  const std::string code =
      "const f=await tools.read({path:'hello.txt',structured:true});"
      "const hits=await searchTools('structured object',{namespace:'demo'});"
      "const res=await tools.mcp__demo__structured_ok({});"
      "return {line:f.lines[0],found:hits.map(h=>h.name),sum:res.sum};";
  EventLoop loop{};
  TempDir ws{}, cfg_dir{};
  WriteFile(ws.Path() + "/hello.txt", "mode-only-content\n");
  std::unique_ptr<OffloadPool> pool{*OffloadPool::CreateInline(loop)};
  ToolPipeline pipeline(
      loop, {.workspace_root = ws.Path(),
             .codemode = {.mode = CodemodeMode::kOnly, .inline_budget = 3'000U},
             .selection = {.implicit_activate_codemode = true},
             .offload_pool = pool.get()});
  ModelRuntime adapter = ModelRuntime::CreateMock(
      {.turns = {ToolTurn({CodemodeCall("cm_only_1", code)}),
                 TextTurn("mode-only done"),
                 ToolTurn({MakeToolCall("ts_only_1", "tool_search",
                                        R"({"query":"structured object"})")}),
                 TextTurn("after search")}});
  SessionCoordinator::Config sc{
      .model = "mock-model",
      .provider = "mock",
      .user_bash_working_directory = ws.Path(),
      .mcp = {.mode = SessionMcpMode::kExplicitOnly,
              .explicit_servers = {MakeFakeStdioMcpServer(
                  "demo", "structured", ToolExposure::kDeferred)},
              .fail_fast = true},
      .offload_pool = pool.get()};
  sc.resources = config::ResourceLoaderOptions{.cwd = ws.Path(),
                                               .config_dir = cfg_dir.Path(),
                                               .project_trust_override = false};
  auto coord = OpenInMemorySession(loop, adapter, pipeline, "cm-cache-only",
                                   std::move(sc));
  REQUIRE(WaitForMcpStartup(loop, *coord).has_value());

  REQUIRE(PromptSync(loop, *coord, "run mode-only script").has_value());
  REQUIRE(CountGenesis(coord->Snapshot()) == 1U);
  const auto* g1 = FindGenesis(coord->Snapshot());
  REQUIRE(g1 != nullptr);
  const SessionGenesisRecord frozen = *g1;
  CHECK(FindSchema(frozen.frozen_tools, "codemode") != nullptr);
  CHECK(FindSchema(frozen.frozen_tools, "ask_user") == nullptr);
  CHECK(FindSchema(frozen.frozen_tools, "tool_search") != nullptr);
  for (std::string_view hidden : {"read", "bash", "edit", "write", "grep",
                                  "find", "mcp__demo__structured_ok"}) {
    CAPTURE(hidden);
    CHECK(FindSchema(frozen.frozen_tools, hidden) == nullptr);
  }
  const auto* fcm = FindSchema(frozen.frozen_tools, "codemode");
  REQUIRE(fcm != nullptr);
  CheckContainsNone(fcm->description,
                    {"declare const tools:", "mcp__demo__structured_ok"});
  const std::string frozen_rendered = RenderGenesis(frozen);
  CheckContainsAll(frozen_rendered,
                   {"- codemode:", "<codemode>", "read(", "bash("});
  CheckLacks(frozen_rendered, "mcp__demo__structured_ok");
  CheckContainsNone(frozen_rendered, {"- read:", "- bash:"});

  const auto* cm = FindToolRecord(coord->Snapshot(), "cm_only_1");
  REQUIRE(cm != nullptr);
  CHECK(cm->success);
  CheckContainsAll(cm->content, {"mode-only-content",
                                 "mcp__demo__structured_ok", "\"sum\": 7"});

  const auto r1 = adapter.Inference().RecordedRequests();
  REQUIRE(r1.size() == 2U);
  const InferenceRequest req0 = r1[0], req1 = r1[1];
  CHECK(req0.system == req1.system);
  CHECK(req0.tools == req1.tools);

  // Even after tool_search in mode = "only", deferred tools do not leak into
  // top-level Tool Schemas and Session Genesis stays frozen.
  REQUIRE(PromptSync(loop, *coord, "search in mode-only").has_value());
  CHECK(CountGenesis(coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(coord->Snapshot()) == frozen);
  const auto r2 = adapter.Inference().RecordedRequests();
  REQUIRE(r2.size() == 4U);
  CHECK(r2[2].system == req0.system);
  CHECK(r2[2].tools == req0.tools);
  CHECK(r2[3].system == req0.system);
  CHECK(r2[3].tools == req0.tools);
  const auto changes = CollectDeltas(coord->Snapshot());
  REQUIRE(changes.size() == 1);
  REQUIRE(changes.front().tool_selection.has_value());
  CHECK(changes.front().tool_selection->added.empty());
  coord.reset();
}

TEST_CASE(
    "Tool Selection replays a reordered branch without reporting schema "
    "replacements") {
  ToolHarness h{{.selection = {.no_builtin_tools = true}}};
  auto make = [](std::string name) {
    return MakeStaticDynamicTool(std::move(name), "ok", ToolExposure::kDirect);
  };
  h.Register(make("alpha"));
  h.Register(make("beta"));
  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("first"), TextTurn("next"), TextTurn("replay")}});
  auto coord = OpenInMemorySession(h.loop, models, h.pipeline,
                                   "selection-order", {.model = "mock-model"});
  REQUIRE(PromptSync(h.loop, *coord, "first").has_value());
  REQUIRE(h.pipeline.UnregisterTool("alpha"));
  h.Register(make("alpha"));
  REQUIRE(PromptSync(h.loop, *coord, "next").has_value());
  const auto deltas = CollectDeltas(coord->Snapshot());
  REQUIRE(deltas.size() == 1U);
  REQUIRE(deltas[0].tool_selection);
  const auto& change = *deltas[0].tool_selection;
  CHECK(change.removed.empty());
  CHECK(change.added.empty());
  CHECK(change.active == std::vector<std::string>{"beta", "alpha"});
  REQUIRE(PromptSync(h.loop, *coord, "replay").has_value());
  const auto& reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 3U);
  REQUIRE(reqs[1].tools.size() == 2U);
  CHECK(reqs[1].tools[0].name == "beta");
  CHECK(reqs[1].tools[1].name == "alpha");
  CHECK(reqs[1].tools == reqs[2].tools);
  CHECK(reqs[1].tool_additions.empty());
  CHECK(CollectDeltas(coord->Snapshot()).size() == 1U);
}
