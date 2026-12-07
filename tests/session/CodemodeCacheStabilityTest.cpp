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
  SessionMcpAttachment mcp;
  std::unique_ptr<SessionCoordinator> coord{};

  McpCodemodeHarness(std::string id, MockScript script, SessionMcpMode mode,
                     std::vector<McpServerDefinition> servers, bool trust)
      : pipeline(
            loop,
            {.workspace_root = ws.Path(),
             .selection = {.cli_tools = std::vector<std::string>{"+codemode"}},
             .offload_pool = pool.get()}),
        adapter(ModelRuntime::CreateMock(std::move(script))),
        mcp(loop,
            {.mode = mode,
             .default_config_dir =
                 mode == SessionMcpMode::kDiscoverConfig ? cfg_dir.Path() : ""},
            std::move(servers)) {
    SessionCoordinator::Config sc{.model = "mock-model",
                                  .provider = "mock",
                                  .user_bash_working_directory = ws.Path(),
                                  .mcp_runtime = &mcp.Port(),
                                  .offload_pool = pool.get()};
    if (trust)
      sc.resources =
          config::ResourceLoaderOptions{.cwd = ws.Path(),
                                        .config_dir = cfg_dir.Path(),
                                        .project_trust_override = true};
    coord = OpenInMemorySession(loop, adapter, pipeline, std::move(id),
                                std::move(sc));
    mcp.BindSession(*coord, pipeline, ws.Path());
    REQUIRE(mcp.Start(trust, true).has_value());
    REQUIRE(WaitForMcpStartup(loop, mcp).has_value());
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
  CHECK(r2[3].system == req0.system);
  REQUIRE(r2[3].tools.size() == req0.tools.size() + 2U);
  CheckPrefixEq(req0.tools, r2[3].tools);
  CHECK(FindSchema(r2[3].tools, "mcp__demo__structured_ok") != nullptr);
  CHECK(FindSchema(r2[3].tools, "mcp__demo__structured_err") != nullptr);
  CHECK(r2[3].cache.cache_system);
  CHECK(r2[3].cache.cache_tools);

  const auto ds = CollectDeltas(h.coord->Snapshot());
  REQUIRE(ds.size() == 1U);
  CHECK(ds[0].kind == "tool_search");
  REQUIRE(ds[0].added_tools.size() == 2U);
  CHECK(FindSchema(ds[0].added_tools, "mcp__demo__structured_ok") != nullptr);
  CHECK(FindSchema(ds[0].added_tools, "mcp__demo__structured_err") != nullptr);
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
  CHECK(rt1.system == g1.frozen_system_prompt);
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
  CheckPrefixEq(rt1.tools, rt2.tools);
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
  CheckPrefixEq(rt1.tools, rt3.tools);
  CHECK(FindSchema(rt3.tools, "mcp__srv_direct__echo") != nullptr);
  CheckPrefixEq(rt2a.messages, rt3.messages);

  REQUIRE(::unlink(mj.c_str()) == 0);
  reload_turn("t4");
  REQUIRE(h.adapter.Inference().RecordedRequests().size() == 5U);
  const InferenceRequest& rt4 = h.adapter.Inference().RecordedRequests()[4];
  CHECK(CountGenesis(h.coord->Snapshot()) == 1U);
  CHECK(*FindGenesis(h.coord->Snapshot()) == g1);
  CHECK(rt4.system == rt1.system);
  CHECK(FindSchema(rt4.tools, "mcp__srv_direct__echo") == nullptr);
  const auto* cm4 = FindSchema(rt4.tools, "codemode");
  REQUIRE(cm4 != nullptr);
  CHECK(*cm4 == *FindSchema(g1.frozen_tools, "codemode"));
  CheckPrefixEq(rt3.messages, rt4.messages);

  const auto ds = CollectDeltas(h.coord->Snapshot());
  REQUIRE(ds.size() == 3U);
  CHECK(ds[0].kind == "resources_reload");
  CHECK(ds[1].kind == "resources_reload");
  CHECK(FindSchema(ds[1].added_tools, "mcp__srv_direct__echo") != nullptr);
  CHECK(ds[2].kind == "resources_reload");
  CHECK(ContainsName(ds[2].removed_tools, "mcp__srv_direct__echo"));
}
