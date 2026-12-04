#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::ExecuteBatchSync;
using pike::test::StartMcpHostSync;
using pike::test::TempDir;
using pike::tools::DynamicTool;
using pike::tools::DynamicToolResult;
using pike::tools::McpConfig;
using pike::tools::McpConfigScope;
using pike::tools::McpServerDefinition;
using pike::tools::McpTransport;
using pike::tools::ToolCallRequest;
using pike::tools::ToolExposure;
using pike::tools::ToolNamespace;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;
using pike::tools::ToolSelectionOptions;

std::string MakeDiscoveryCodeArgs(std::string_view code) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.EndObject();
  return w.Finish();
}

ToolOutcome RunDiscoveryCode(pike::EventLoop& loop, ToolPipeline& pipeline,
                             std::string_view code,
                             std::string id = "cm_disc_1") {
  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = std::move(id),
                      .name = "codemode",
                      .arguments = MakeDiscoveryCodeArgs(code)},
  };
  auto outcomes = ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1U);
  return std::move(outcomes.front());
}

DynamicTool MakeStaticDynamicTool(
    std::string name, std::string description, std::string parameters_json,
    ToolExposure exposure, std::optional<ToolNamespace> ns = std::nullopt,
    bool read_only = true,
    std::optional<std::string> output_schema = std::nullopt,
    std::string reply = "ok") {
  return DynamicTool{
      .schema = {.name = std::move(name),
                 .description = std::move(description),
                 .parameters_json = std::move(parameters_json)},
      .exposure = exposure,
      .tool_namespace = std::move(ns),
      .read_only = read_only,
      .output_schema_json = std::move(output_schema),
      .start = [reply = std::move(reply)](
                   const ToolCallRequest&,
                   DynamicTool::CompletionCallback done) -> pike::AsyncOp {
        done(DynamicToolResult{.content = reply});
        return {};
      },
  };
}

McpServerDefinition MakeFakeMcpServerDef(std::string name, std::string mode,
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

bool ContainsDiscoveryName(const std::vector<std::string>& names,
                           std::string_view target) {
  return std::ranges::find(names, target) != names.end();
}

std::string_view StripDiscoveryCompletedHeader(std::string_view content) {
  const std::size_t sep = content.find("\n\n");
  REQUIRE(sep != std::string_view::npos);
  const std::string_view header = content.substr(0U, sep);
  CHECK(header.starts_with("[codemode completed in "));
  CHECK(header.ends_with("ms]"));
  return content.substr(sep + 2U);
}

}  // namespace

TEST_CASE(
    "Codemode discovery: ALL_TOOLS and searchTools enforce visibility rules") {
  pike::EventLoop loop;
  TempDir workspace;

  ToolPipeline pipeline{loop,
                        {.workspace_root = workspace.Path(),
                         .selection = ToolSelectionOptions{
                             .exclude_tools = {"edit", "mcp__crm__banned"}}}};

  REQUIRE(
      pipeline
          .RegisterTool(MakeStaticDynamicTool(
              "mcp__crm__lookup_invoice",
              "Look up a customer invoice record by invoice identifier.",
              R"({"type":"object","properties":{"invoice_id":{"type":"string","description":"Customer invoice ID"}},"required":["invoice_id"]})",
              ToolExposure::kDeferred,
              ToolNamespace{.name = "crm",
                            .description = "Customer billing and invoices"},
              /*read_only=*/true, std::nullopt, "invoice #99"))
          .has_value());
  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__crm__banned", "Excluded deferred tool",
                  R"({"type":"object"})", ToolExposure::kDeferred,
                  ToolNamespace{.name = "crm"}))
              .has_value());
  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__crm__hidden_audit", "Hidden internal audit tool",
                  R"({"type":"object"})", ToolExposure::kHidden,
                  ToolNamespace{.name = "crm"}))
              .has_value());
  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "model_only_helper", "Direct model-only helper",
                  R"({"type":"object"})", ToolExposure::kModelOnly))
              .has_value());
  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "acme.widget-inspect", "Inspect a widget diagnostic state.",
                  R"({"type":"object","properties":{"id":{"type":"string"}}})",
                  ToolExposure::kDirect,
                  ToolNamespace{.name = "acme-ns", .aliases = {"acme"}}))
              .has_value());

  pipeline.ApplyMcpAutoActivation(/*has_deferred_mcp=*/true);

  SUBCASE("ALL_TOOLS is frozen and exposes callable direct + deferred tools") {
    const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
      const names = ALL_TOOLS.map(t => t.name);
      const invoice = ALL_TOOLS.find(t => t.name === "mcp__crm__lookup_invoice");
      const widget = ALL_TOOLS.find(t => t.name === "acme.widget-inspect");
      const readTool = ALL_TOOLS.find(t => t.name === "read");

      let arrayMutated = false;
      try { ALL_TOOLS.push({ name: "fake" }); arrayMutated = true; } catch (_) {}
      let itemMutated = false;
      try { invoice.name = "hacked"; itemMutated = true; } catch (_) {}

      return {
        isArray: Array.isArray(ALL_TOOLS),
        isFrozen: Object.isFrozen(ALL_TOOLS),
        itemFrozen: Object.isFrozen(invoice),
        arrayMutated,
        itemMutated,
        hasRead: names.includes("read"),
        hasBash: names.includes("bash"),
        hasInvoice: names.includes("mcp__crm__lookup_invoice"),
        hasWidget: names.includes("acme.widget-inspect"),
        hasCodemode: names.includes("codemode"),
        hasToolSearch: names.includes("tool_search"),
        hasEdit: names.includes("edit"),
        hasBanned: names.includes("mcp__crm__banned"),
        hasHidden: names.includes("mcp__crm__hidden_audit"),
        hasModelOnly: names.includes("model_only_helper"),
        invoiceMeta: invoice,
        widgetMeta: widget,
        readNamespace: readTool && readTool.namespace,
      };
    )JS");
    REQUIRE(out.success);

    const auto parsed =
        pike::test::ParseJson(StripDiscoveryCompletedHeader(out.content));
    CHECK(parsed.GetBool("isArray") == true);
    CHECK(parsed.GetBool("isFrozen") == true);
    CHECK(parsed.GetBool("itemFrozen") == true);
    CHECK(parsed.GetBool("arrayMutated") == false);
    CHECK(parsed.GetBool("itemMutated") == false);
    CHECK(parsed.GetBool("hasRead") == true);
    CHECK(parsed.GetBool("hasBash") == true);
    CHECK(parsed.GetBool("hasInvoice") == true);
    CHECK(parsed.GetBool("hasWidget") == true);
    CHECK(parsed.GetBool("hasCodemode") == false);
    CHECK(parsed.GetBool("hasToolSearch") == false);
    CHECK(parsed.GetBool("hasEdit") == false);
    CHECK(parsed.GetBool("hasBanned") == false);
    CHECK(parsed.GetBool("hasHidden") == false);
    CHECK(parsed.GetBool("hasModelOnly") == false);

    const auto& inv_meta = pike::test::RequireField(parsed, "invoiceMeta");
    CHECK(inv_meta.GetString("namespace") == "crm");
    CHECK(inv_meta.GetString("exposure") == "deferred");
    CHECK(inv_meta.GetBool("read_only") == true);
    const auto& widget_meta = pike::test::RequireField(parsed, "widgetMeta");
    CHECK(widget_meta.GetString("js_name") == "acme_widget_inspect");
    CHECK(widget_meta.GetString("namespace") == "acme-ns");
    CHECK(widget_meta.GetString("exposure") == "direct");
    CHECK(parsed.GetString("readNamespace") == "builtin");
  }

  SUBCASE(
      "searchTools ranks matching tools with limit and namespace filters "
      "without promoting deferred tools") {
    const std::vector<std::string> active_before = pipeline.ActiveToolNames();
    CHECK_FALSE(
        ContainsDiscoveryName(active_before, "mcp__crm__lookup_invoice"));

    const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
      const invHits = await searchTools("customer invoice");
      const limited = await searchTools("file", { limit: 1 });
      const nsCrm = await searchTools("invoice", { namespace: "crm" });
      const nsAlias = await searchTools("widget", { namespace: "acme" });
      const nsMiss = await searchTools("invoice", { namespace: "builtin" });
      const hiddenHits = await searchTools("hidden_audit banned codemode tool_search");
      const modelOnlyHits = await searchTools("model_only_helper");
      const forbiddenNames = new Set([
        "codemode",
        "tool_search",
        "edit",
        "mcp__crm__banned",
        "mcp__crm__hidden_audit",
        "model_only_helper",
      ]);
      const leaked = [...hiddenHits, ...modelOnlyHits]
        .map(h => h.name)
        .filter(n => forbiddenNames.has(n));
      return {
        invNames: invHits.map(h => h.name),
        invTop: invHits[0] || null,
        limitedCount: limited.length,
        nsCrmNames: nsCrm.map(h => h.name),
        nsAliasNames: nsAlias.map(h => h.name),
        nsMissCount: nsMiss.length,
        hiddenCount: hiddenHits.length,
        leakedCount: leaked.length,
      };
    )JS");
    REQUIRE(out.success);
    if (!out.success) {
      return;
    }

    const auto parsed =
        pike::test::ParseJson(StripDiscoveryCompletedHeader(out.content));
    const auto* inv_names = parsed.GetArray("invNames");
    REQUIRE(inv_names != nullptr);
    REQUIRE(!inv_names->empty());
    REQUIRE((*inv_names)[0].AsString() != nullptr);
    CHECK(*(*inv_names)[0].AsString() == "mcp__crm__lookup_invoice");
    const auto& inv_top = pike::test::RequireField(parsed, "invTop");
    CHECK(inv_top.GetString("namespace") == "crm");
    CHECK(inv_top.GetString("exposure") == "deferred");
    CHECK(inv_top.GetDouble("score").value_or(0.0) > 0.0);

    CHECK(parsed.GetInt64("limitedCount") == 1);
    const auto* ns_crm = parsed.GetArray("nsCrmNames");
    REQUIRE(ns_crm != nullptr);
    REQUIRE(ns_crm->size() == 1U);
    REQUIRE((*ns_crm)[0].AsString() != nullptr);
    CHECK(*(*ns_crm)[0].AsString() == "mcp__crm__lookup_invoice");
    const auto* ns_alias = parsed.GetArray("nsAliasNames");
    REQUIRE(ns_alias != nullptr);
    REQUIRE(ns_alias->size() == 1U);
    REQUIRE((*ns_alias)[0].AsString() != nullptr);
    CHECK(*(*ns_alias)[0].AsString() == "acme.widget-inspect");
    CHECK(parsed.GetInt64("nsMissCount") == 0);
    CHECK(parsed.GetInt64("hiddenCount") == 0);
    CHECK(parsed.GetInt64("leakedCount") == 0);

    // Discovering via searchTools must NOT promote kDeferred tools into
    // top-level active tools (preserves Session Genesis / Cache Plan
    // stability).
    CHECK(pipeline.ActiveToolNames() == active_before);
  }
}

TEST_CASE(
    "Codemode discovery: script discovers deferred FakeMcpServer tool and "
    "invokes it immediately without top-level tool_search") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  McpConfig cfg;
  cfg.servers.push_back(
      MakeFakeMcpServerDef("demo-srv", "structured", ToolExposure::kDeferred));
  auto host_res = StartMcpHostSync(loop, pipeline, cfg);
  REQUIRE(host_res.has_value());
  auto host = std::move(*host_res);

  // Confirm the MCP tools are registered as kDeferred (not in active tools).
  CHECK(pipeline.HasTool("mcp__demo_srv__structured_ok"));
  CHECK_FALSE(ContainsDiscoveryName(pipeline.ActiveToolNames(),
                                    "mcp__demo_srv__structured_ok"));

  const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
    const hits = await searchTools("structured object", { namespace: "demo-srv" });
    const match = hits.find(h => h.name === "mcp__demo_srv__structured_ok");
    if (!match) {
      throw new Error("expected deferred MCP tool in searchTools results");
    }
    const result = await tools[match.js_name]({});
    return {
      foundName: match.name,
      foundExposure: match.exposure,
      sum: result.sum,
      items: result.items,
    };
  )JS");
  REQUIRE(out.success);

  const auto parsed =
      pike::test::ParseJson(StripDiscoveryCompletedHeader(out.content));
  CHECK(parsed.GetString("foundName") == "mcp__demo_srv__structured_ok");
  CHECK(parsed.GetString("foundExposure") == "deferred");
  CHECK(parsed.GetInt64("sum") == 7);
  const auto* items = parsed.GetArray("items");
  REQUIRE(items != nullptr);
  REQUIRE(items->size() == 2U);
  REQUIRE((*items)[0].AsString() != nullptr);
  REQUIRE((*items)[1].AsString() != nullptr);
  CHECK(*(*items)[0].AsString() == "a");
  CHECK(*(*items)[1].AsString() == "b");

  // Still not promoted to top-level active tools!
  CHECK_FALSE(ContainsDiscoveryName(pipeline.ActiveToolNames(),
                                    "mcp__demo_srv__structured_ok"));

  host.Stop();
}

TEST_CASE(
    "Codemode discovery: describeTool renders TypeScript declarations with "
    "$defs, recursion/oversize fallbacks, and visibility checks") {
  pike::EventLoop loop;
  TempDir workspace;

  ToolPipeline pipeline{loop,
                        {.workspace_root = workspace.Path(),
                         .bash = {.background_tasks_enabled = true},
                         .selection = ToolSelectionOptions{
                             .exclude_tools = {"edit", "mcp__x__excl"}}}};

  // Schema exercising $defs, definitions, JSON Pointer ~1/~0, enum, const,
  // arrays/tuples, constraint tags, and output_schema_json.
  const std::string rich_schema = R"JSON({
    "type": "object",
    "$defs": {
      "Filter/Rule~1": {
        "type": "object",
        "properties": {
          "field": { "type": "string", "description": "Field key" },
          "op": { "enum": ["eq", "ne", "in"] }
        },
        "required": ["field", "op"]
      }
    },
    "definitions": {
      "Tag": { "type": "string" }
    },
    "properties": {
      "rule": { "$ref": "#/$defs/Filter~1Rule~01", "description": "Primary filter" },
      "tags": { "type": "array", "items": { "$ref": "#/definitions/Tag" } },
      "limit": {
        "type": "integer",
        "minimum": 1,
        "maximum": 100,
        "default": 20,
        "description": "Max rows"
      },
      "kind": { "const": "query" },
      "pair": { "type": "array", "prefixItems": [{ "type": "string" }, { "type": "boolean" }] }
    },
    "required": ["rule", "kind"]
  })JSON";

  const std::string rich_output_schema = R"JSON({
    "type": "object",
    "properties": {
      "total": { "type": "integer" },
      "rows": { "type": "array", "items": { "type": "string" } }
    },
    "required": ["total", "rows"]
  })JSON";

  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "acme.query-rows", "Query rows with typed filters.",
                  rich_schema, ToolExposure::kDeferred,
                  ToolNamespace{.name = "acme",
                                .aliases = {"acme-alias"},
                                .description = "Acme analytics tools",
                                .instructions = "Filter before sorting."},
                  /*read_only=*/true, rich_output_schema,
                  R"({"total":0,"rows":[]})"))
              .has_value());

  // Recursive $ref schema.
  const std::string recursive_schema = R"JSON({
    "type": "object",
    "$defs": {
      "Node": {
        "type": "object",
        "properties": {
          "id": { "type": "string" },
          "child": { "$ref": "#/$defs/Node" }
        },
        "required": ["id"]
      }
    },
    "properties": {
      "root": { "$ref": "#/$defs/Node" }
    },
    "required": ["root"]
  })JSON";

  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__tree__walk", "Walk a recursive tree node.",
                  recursive_schema, ToolExposure::kDeferred,
                  ToolNamespace{.name = "tree"}))
              .has_value());

  // Schema with repeated local $ref fields stays bounded when described.
  std::string fanout_props = "{";
  for (int i = 0; i < 40; ++i) {
    if (i > 0) fanout_props.push_back(',');
    fanout_props +=
        "\"r" + std::to_string(i) + "\":{\"$ref\":\"#/$defs/Leaf\"}";
  }
  fanout_props.push_back('}');
  const std::string fanout_schema =
      R"({"type":"object","$defs":{"Leaf":{"type":"string"}},"properties":)" +
      fanout_props + "}";
  REQUIRE(
      pipeline
          .RegisterTool(MakeStaticDynamicTool(
              "mcp__refs__fanout", "Bounded ref expansion tool.", fanout_schema,
              ToolExposure::kDeferred, ToolNamespace{.name = "refs"}))
          .has_value());

  // Oversized schema (>16 KiB even without descriptions/tags) that must fall
  // back cleanly to `unknown`.
  std::string huge_props = "{";
  for (int i = 0; i < 1200; ++i) {
    if (i > 0) huge_props.push_back(',');
    huge_props += "\"long_property_name_" + std::to_string(i) +
                  "\":{\"type\":\"string\",\"description\":\"Long property "
                  "description padding to exceed the default schema budget "
                  "cleanly\"}";
  }
  huge_props.push_back('}');
  const std::string huge_schema =
      R"({"type":"object","properties":)" + huge_props + "}";

  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__big__mega_tool", "Oversized schema tool.", huge_schema,
                  ToolExposure::kDeferred, ToolNamespace{.name = "big"}))
              .has_value());

  // Hidden, excluded, and model-only tools must be rejected by describeTool.
  REQUIRE(
      pipeline
          .RegisterTool(MakeStaticDynamicTool(
              "mcp__x__hidden", "Secret hidden tool", R"({"type":"object"})",
              ToolExposure::kHidden, ToolNamespace{.name = "x"}))
          .has_value());
  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__x__excl", "Excluded tool", R"({"type":"object"})",
                  ToolExposure::kDeferred, ToolNamespace{.name = "x"}))
              .has_value());

  SUBCASE(
      "raw + normalized names, $defs expansion, bash contract, and errors") {
    const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
      const byRaw = await describeTool("acme.query-rows");
      const byJs = await describeTool("acme_query_rows");
      const bashDecl = await describeTool("bash");
      const treeDecl = await describeTool("mcp__tree__walk");
      const fanoutDecl = await describeTool("mcp__refs__fanout");
      const hugeDecl = await describeTool("mcp__big__mega_tool");

      const rejected = {};
      for (const forbidden of ["codemode", "tool_search", "edit", "mcp__x__hidden", "mcp__x__excl", "does_not_exist"]) {
        try {
          await describeTool(forbidden);
          rejected[forbidden] = false;
        } catch (e) {
          rejected[forbidden] = true;
        }
      }
      return { byRaw, byJs, bashDecl, treeDecl, fanoutDecl, hugeDecl, rejected };
    )JS");
    REQUIRE(out.success);
    if (!out.success) {
      return;
    }

    const auto parsed =
        pike::test::ParseJson(StripDiscoveryCompletedHeader(out.content));

    const auto by_raw_opt = parsed.GetString("byRaw");
    const auto by_js_opt = parsed.GetString("byJs");
    REQUIRE(by_raw_opt.has_value());
    REQUIRE(by_js_opt.has_value());
    const std::string by_raw{*by_raw_opt};
    const std::string by_js{*by_js_opt};
    CHECK(by_raw == by_js);
    CHECK(by_raw.find("acme_query_rows") != std::string::npos);
    CHECK(by_raw.find("field") != std::string::npos);
    CHECK(by_raw.find("\"eq\"") != std::string::npos);
    CHECK(by_raw.find("\"ne\"") != std::string::npos);
    CHECK(by_raw.find("\"in\"") != std::string::npos);
    CHECK(by_raw.find("tags") != std::string::npos);
    CHECK(by_raw.find("kind") != std::string::npos);
    CHECK(by_raw.find("\"query\"") != std::string::npos);
    CHECK(by_raw.find("pair") != std::string::npos);
    CHECK(by_raw.find("boolean") != std::string::npos);
    CHECK(by_raw.find("limit") != std::string::npos);
    CHECK(by_raw.find("Promise<") != std::string::npos);
    CHECK(by_raw.find("rows") != std::string::npos);
    CHECK(by_raw.find("total") != std::string::npos);
    CHECK(by_raw.find("number") != std::string::npos);

    // Nested bash exposes its programmatic return object and hides
    // `background`.
    const auto bash_decl_opt = parsed.GetString("bashDecl");
    REQUIRE(bash_decl_opt.has_value());
    const std::string bash_decl{*bash_decl_opt};
    CHECK(bash_decl.find("bash") != std::string::npos);
    CHECK(bash_decl.find("command") != std::string::npos);
    CHECK(bash_decl.find("background") == std::string::npos);
    CHECK(bash_decl.find("exit_code") != std::string::npos);
    CHECK(bash_decl.find("execution_stop") != std::string::npos);

    // Recursive $ref terminates cleanly and collapses the cycle to `unknown`.
    const auto tree_decl_opt = parsed.GetString("treeDecl");
    REQUIRE(tree_decl_opt.has_value());
    const std::string tree_decl{*tree_decl_opt};
    CHECK(tree_decl.find("mcp__tree__walk") != std::string::npos);
    CHECK(tree_decl.find("id") != std::string::npos);
    CHECK(tree_decl.find("child") != std::string::npos);
    CHECK(tree_decl.find("unknown") != std::string::npos);

    // Schema with many repeated local $refs stays bounded and expands
    // referenced types cleanly without coupling to internal cap constants.
    const auto fanout_decl_opt = parsed.GetString("fanoutDecl");
    REQUIRE(fanout_decl_opt.has_value());
    const std::string fanout_decl{*fanout_decl_opt};
    CHECK_FALSE(fanout_decl.empty());
    CHECK(fanout_decl.size() < 16'384U);
    CHECK(fanout_decl.find("mcp__refs__fanout") != std::string::npos);
    CHECK(fanout_decl.find("r0") != std::string::npos);
    CHECK(fanout_decl.find("string") != std::string::npos);

    // Oversized schema stays bounded and degrades cleanly to `unknown`.
    const auto huge_decl_opt = parsed.GetString("hugeDecl");
    REQUIRE(huge_decl_opt.has_value());
    const std::string huge_decl{*huge_decl_opt};
    CHECK(huge_decl.size() < 16'384U);
    CHECK(huge_decl.find("mcp__big__mega_tool") != std::string::npos);
    CHECK(huge_decl.find("unknown") != std::string::npos);

    // All hidden/excluded/model-only/unknown tools reject.
    const auto& rejected_obj = pike::test::RequireField(parsed, "rejected");
    for (const char* name :
         {"codemode", "tool_search", "edit", "mcp__x__hidden", "mcp__x__excl",
          "does_not_exist"}) {
      CHECK(rejected_obj.GetBool(name) == true);
    }
  }

  SUBCASE("describeNamespace renders builtin and MCP namespaces with aliases") {
    const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
      const builtinNs = await describeNamespace("builtin");
      const acmeNs = await describeNamespace("acme");
      const acmeAliasNs = await describeNamespace("acme-alias");
      let unknownErr = "";
      try {
        await describeNamespace("nonexistent_ns");
      } catch (e) {
        unknownErr = String(e.message || e);
      }
      return {
        builtinLines: builtinNs.split("\n"),
        acmeLines: acmeNs.split("\n"),
        acmeAliasEq: acmeNs === acmeAliasNs,
        unknownErr,
      };
    )JS");
    REQUIRE(out.success);
    if (!out.success) {
      return;
    }

    const auto parsed_res =
        pike::json::Parse(StripDiscoveryCompletedHeader(out.content));
    REQUIRE(parsed_res.has_value());
    if (!parsed_res.has_value()) {
      return;
    }
    const auto& parsed = *parsed_res;

    auto join_lines = [](const pike::json::Value& arr) {
      std::string joined;
      const auto* vec = arr.AsArray();
      REQUIRE(vec != nullptr);
      for (const pike::json::Value& line : *vec) {
        if (!joined.empty()) {
          joined.push_back('\n');
        }
        const auto* s = line.AsString();
        REQUIRE(s != nullptr);
        joined += *s;
      }
      return joined;
    };

    const std::string builtin_ns =
        join_lines(pike::test::RequireField(parsed, "builtinLines"));
    CHECK(builtin_ns.find("read") != std::string::npos);
    CHECK(builtin_ns.find("bash") != std::string::npos);
    CHECK(builtin_ns.find("write") != std::string::npos);
    CHECK(builtin_ns.find("edit(") == std::string::npos);
    CHECK(builtin_ns.find("codemode(") == std::string::npos);
    CHECK(builtin_ns.find("tool_search(") == std::string::npos);

    const std::string acme_ns =
        join_lines(pike::test::RequireField(parsed, "acmeLines"));
    CHECK(parsed.GetBool("acmeAliasEq") == true);
    CHECK(acme_ns.find("Acme analytics tools") != std::string::npos);
    CHECK(acme_ns.find("Filter before sorting.") != std::string::npos);
    CHECK(acme_ns.find("acme_query_rows") != std::string::npos);

    const auto unknown_err_opt = parsed.GetString("unknownErr");
    REQUIRE(unknown_err_opt.has_value());
    const std::string unknown_err{*unknown_err_opt};
    CHECK(unknown_err.find("nonexistent_ns") != std::string::npos);
    CHECK(unknown_err.find("builtin") != std::string::npos);
  }

  SUBCASE("anyOf, allOf, union types, remote $ref, and argument validation") {
    const std::string combo_schema = R"JSON({
      "type": "object",
      "properties": {
        "nullable_count": { "type": ["integer", "null"], "minimum": 0 },
        "choice": { "anyOf": [{ "type": "string" }, { "type": "number" }] },
        "merged": {
          "allOf": [
            { "type": "object", "properties": { "a": { "type": "string" } }, "required": ["a"] },
            { "type": "object", "properties": { "b": { "type": "boolean" } }, "required": ["b"] }
          ]
        },
        "remote": { "$ref": "https://example.com/external.json" },
        "extra_map": { "type": "object", "additionalProperties": { "type": "number" } }
      },
      "additionalProperties": false
    })JSON";
    REQUIRE(pipeline
                .RegisterTool(MakeStaticDynamicTool(
                    "mcp__combo__inspect",
                    "Inspect union and intersection types.", combo_schema,
                    ToolExposure::kDeferred, ToolNamespace{.name = "combo"}))
                .has_value());

    const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
      const decl = await describeTool("mcp__combo__inspect");
      const emptyQuery = await searchTools("   ");
      const zeroLimit = await searchTools("read", { limit: 0 });
      let badQueryRejected = false;
      try { await searchTools(42); } catch (_) { badQueryRejected = true; }
      let badLimitRejected = false;
      try { await searchTools("read", { limit: -1 }); } catch (_) { badLimitRejected = true; }
      let emptyToolRejected = false;
      try { await describeTool(""); } catch (_) { emptyToolRejected = true; }
      let emptyNsRejected = false;
      try { await describeNamespace(""); } catch (_) { emptyNsRejected = true; }
      return {
        decl,
        emptyQueryLen: emptyQuery.length,
        zeroLimitLen: zeroLimit.length,
        badQueryRejected,
        badLimitRejected,
        emptyToolRejected,
        emptyNsRejected,
      };
    )JS");
    REQUIRE(out.success);
    if (!out.success) {
      return;
    }
    const auto parsed =
        pike::test::ParseJson(StripDiscoveryCompletedHeader(out.content));
    const auto decl_opt = parsed.GetString("decl");
    REQUIRE(decl_opt.has_value());
    const std::string decl{*decl_opt};
    CHECK(decl.find("nullable_count") != std::string::npos);
    CHECK(decl.find("null") != std::string::npos);
    CHECK(decl.find("choice") != std::string::npos);
    CHECK(decl.find("string") != std::string::npos);
    CHECK(decl.find("number") != std::string::npos);
    CHECK(decl.find("merged") != std::string::npos);
    CHECK(decl.find("boolean") != std::string::npos);
    CHECK(decl.find("remote") != std::string::npos);
    CHECK(decl.find("unknown") != std::string::npos);
    CHECK(decl.find("extra_map") != std::string::npos);
    CHECK(parsed.GetInt64("emptyQueryLen") == 0);
    CHECK(parsed.GetInt64("zeroLimitLen") == 0);
    CHECK(parsed.GetBool("badQueryRejected") == true);
    CHECK(parsed.GetBool("badLimitRejected") == true);
    CHECK(parsed.GetBool("emptyToolRejected") == true);
    CHECK(parsed.GetBool("emptyNsRejected") == true);
  }
}

TEST_CASE(
    "Codemode discovery: codemode Tool Schema stays bounded and omits deferred "
    "tools") {
  pike::EventLoop loop;
  TempDir workspace;

  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  auto find_codemode_desc = [&]() -> std::string {
    for (const auto& s : pipeline.ToolSchemas()) {
      if (s.name == "codemode") {
        return s.description;
      }
    }
    return {};
  };

  const std::string desc_initial = find_codemode_desc();
  REQUIRE(!desc_initial.empty());
  CHECK(desc_initial.find("ALL_TOOLS") != std::string::npos);
  CHECK(desc_initial.find("searchTools") != std::string::npos);
  CHECK(desc_initial.find("describeTool") != std::string::npos);
  CHECK(desc_initial.find("describeNamespace") != std::string::npos);
  CHECK(desc_initial.find("read") != std::string::npos);
  CHECK(desc_initial.find("bash") != std::string::npos);

  // Registering a deferred MCP server and activating a deferred tool via
  // tool_search must leave codemode's Tool Schema description byte-identical.
  McpConfig cfg;
  cfg.servers.push_back(
      MakeFakeMcpServerDef("demo", "structured", ToolExposure::kDeferred));
  auto host_res = StartMcpHostSync(loop, pipeline, cfg);
  REQUIRE(host_res.has_value());
  auto host = std::move(*host_res);

  const std::string desc_after_mcp = find_codemode_desc();
  CHECK(desc_after_mcp == desc_initial);
  CHECK(desc_after_mcp.find("mcp__demo__structured_ok") == std::string::npos);

  // Run top-level tool_search to promote mcp__demo__structured_ok into
  // active_tools — codemode's description must still stay byte-identical.
  const std::vector<ToolCallRequest> search_calls{
      ToolCallRequest{.id = "ts_1",
                      .name = "tool_search",
                      .arguments = R"({"query":"structured object"})"},
  };
  const auto search_outcomes = ExecuteBatchSync(loop, pipeline, search_calls);
  REQUIRE(search_outcomes.size() == 1U);
  REQUIRE(search_outcomes[0].success);
  CHECK(ContainsDiscoveryName(pipeline.ActiveToolNames(),
                              "mcp__demo__structured_ok"));

  const std::string desc_after_search = find_codemode_desc();
  CHECK(desc_after_search == desc_initial);
  CHECK(desc_after_search.find("mcp__demo__structured_ok") ==
        std::string::npos);

  host.Stop();

  // Registering many direct tools keeps codemode's inline tool documentation
  // strictly bounded by omitting excess direct tools.
  for (int i = 0; i < 40; ++i) {
    REQUIRE(
        pipeline
            .RegisterTool(MakeStaticDynamicTool(
                "direct_bulk_tool_" + std::to_string(i),
                "Bulk direct tool number " + std::to_string(i),
                R"({"type":"object","properties":{"alpha":{"type":"string","description":"Alpha parameter description"},"beta":{"type":"integer","minimum":1,"maximum":100,"description":"Beta parameter description"}}})",
                ToolExposure::kDirect))
            .has_value());
  }
  const std::string desc_bounded = find_codemode_desc();
  CHECK(desc_bounded.size() < 9'000U);
  CHECK(desc_bounded.find("direct_bulk_tool_0") != std::string::npos);
  CHECK(desc_bounded.find("direct_bulk_tool_39") == std::string::npos);
}

TEST_CASE(
    "Codemode discovery: positive --tools allowlist excludes non-allowlisted "
    "deferred tools") {
  pike::EventLoop loop;
  TempDir workspace;

  ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .selection = ToolSelectionOptions{
           .cli_tools = std::vector<std::string>{"codemode", "mcp__allowed__*",
                                                 "-mcp__allowed__denied"}}}};

  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__allowed__ok", "Allowed deferred MCP lookup tool.",
                  R"({"type":"object"})", ToolExposure::kDeferred,
                  ToolNamespace{.name = "mcp__allowed", .aliases = {"allowed"}},
                  /*read_only=*/true, std::nullopt, "allowed-ok"))
              .has_value());
  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__allowed__denied", "Modifier-denied deferred MCP tool.",
                  R"({"type":"object"})", ToolExposure::kDeferred,
                  ToolNamespace{.name = "mcp__allowed", .aliases = {"allowed"}},
                  /*read_only=*/true, std::nullopt, "denied-reply"))
              .has_value());
  REQUIRE(
      pipeline
          .RegisterTool(MakeStaticDynamicTool(
              "mcp__other__secret", "Non-allowlisted deferred MCP secret tool.",
              R"({"type":"object"})", ToolExposure::kDeferred,
              ToolNamespace{.name = "mcp__other", .aliases = {"other"}},
              /*read_only=*/true, std::nullopt, "secret-reply"))
          .has_value());

  const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
    const names = ALL_TOOLS.map(t => t.name);
    const searchHits = await searchTools("deferred MCP tool");
    const hitNames = searchHits.map(h => h.name);

    const allowedDesc = await describeTool("mcp__allowed__ok");
    const allowedNs = await describeNamespace("allowed");

    let deniedDescribeRejected = false;
    try { await describeTool("mcp__allowed__denied"); } catch (_) { deniedDescribeRejected = true; }
    let otherDescribeRejected = false;
    try { await describeTool("mcp__other__secret"); } catch (_) { otherDescribeRejected = true; }
    let otherNsRejected = false;
    try { await describeNamespace("other"); } catch (_) { otherNsRejected = true; }

    const allowedReply = await tools.mcp__allowed__ok({});

    let otherPropRejected = false;
    try { await tools.mcp__other__secret({}); } catch (_) { otherPropRejected = true; }
    let otherRawRejected = false;
    try { await tools["mcp__other__secret"]({}); } catch (_) { otherRawRejected = true; }
    let deniedRawRejected = false;
    try { await tools["mcp__allowed__denied"]({}); } catch (_) { deniedRawRejected = true; }

    return {
      hasAllowed: names.includes("mcp__allowed__ok"),
      hasDenied: names.includes("mcp__allowed__denied"),
      hasOther: names.includes("mcp__other__secret"),
      hasRead: names.includes("read"),
      searchHasAllowed: hitNames.includes("mcp__allowed__ok"),
      searchHasDenied: hitNames.includes("mcp__allowed__denied"),
      searchHasOther: hitNames.includes("mcp__other__secret"),
      allowedDescHasName: allowedDesc.includes("mcp__allowed__ok"),
      allowedNsHasAllowed: allowedNs.includes("mcp__allowed__ok"),
      allowedNsHasDenied: allowedNs.includes("mcp__allowed__denied"),
      deniedDescribeRejected,
      otherDescribeRejected,
      otherNsRejected,
      allowedReply,
      otherPropRejected,
      otherRawRejected,
      deniedRawRejected,
    };
  )JS");
  CAPTURE(out.content);
  REQUIRE(out.success);

  const auto parsed =
      pike::test::ParseJson(StripDiscoveryCompletedHeader(out.content));
  CHECK(parsed.GetBool("hasAllowed") == true);
  CHECK(parsed.GetBool("hasDenied") == false);
  CHECK(parsed.GetBool("hasOther") == false);
  CHECK(parsed.GetBool("hasRead") == false);
  CHECK(parsed.GetBool("searchHasAllowed") == true);
  CHECK(parsed.GetBool("searchHasDenied") == false);
  CHECK(parsed.GetBool("searchHasOther") == false);
  CHECK(parsed.GetBool("allowedDescHasName") == true);
  CHECK(parsed.GetBool("allowedNsHasAllowed") == true);
  CHECK(parsed.GetBool("allowedNsHasDenied") == false);
  CHECK(parsed.GetBool("deniedDescribeRejected") == true);
  CHECK(parsed.GetBool("otherDescribeRejected") == true);
  CHECK(parsed.GetBool("otherNsRejected") == true);
  CHECK(parsed.GetString("allowedReply") == "allowed-ok");
  CHECK(parsed.GetBool("otherPropRejected") == true);
  CHECK(parsed.GetBool("otherRawRejected") == true);
  CHECK(parsed.GetBool("deniedRawRejected") == true);
}

TEST_CASE(
    "Codemode discovery: zero-copy constraint tags, Draft-04/06 bounds, "
    "Pydantic nullable branches, and escaping") {
  pike::EventLoop loop;
  TempDir workspace;

  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const std::string constraint_schema = R"JSON({
    "type": "object",
    "$defs": {
      "Named Item": { "type": "string", "minLength": 2, "maxLength": 16 }
    },
    "properties": {
      "draft4_excl": {
        "type": "number",
        "minimum": 0,
        "exclusiveMinimum": true,
        "maximum": 10,
        "exclusiveMaximum": true,
        "multipleOf": 0.5
      },
      "draft6_excl": {
        "type": "integer",
        "exclusiveMinimum": 1,
        "exclusiveMaximum": 99,
        "deprecated": true
      },
      "pydantic_opt": {
        "anyOf": [
          { "type": "integer", "minimum": 3, "maximum": 50 },
          { "type": "null" }
        ],
        "default": 10
      },
      "items_set": {
        "type": "array",
        "items": { "type": "string" },
        "minItems": 1,
        "maxItems": 8,
        "uniqueItems": true
      },
      "x-pattern": {
        "type": "string",
        "pattern": "^[a-z]+$",
        "format": "slug",
        "description": "Pattern with */ terminator"
      },
      "uri_ref": { "$ref": "#/$defs/Named%20Item" },
      "always_ok": true,
      "never_ok": false
    },
    "required": ["draft4_excl", "x-pattern"]
  })JSON";

  REQUIRE(pipeline
              .RegisterTool(MakeStaticDynamicTool(
                  "mcp__tags__check",
                  "Check */ comment escaping and constraint tags.",
                  constraint_schema, ToolExposure::kDeferred,
                  ToolNamespace{.name = "tags"}))
              .has_value());

  const ToolOutcome out = RunDiscoveryCode(loop, pipeline, R"JS(
    return await describeTool("mcp__tags__check");
  )JS");
  CAPTURE(out.content);
  REQUIRE(out.success);

  const std::string decl{StripDiscoveryCompletedHeader(out.content)};
  // Draft-04 boolean exclusiveMinimum/exclusiveMaximum rewrites bounds.
  CHECK(decl.find("@exclusiveMinimum 0") != std::string::npos);
  CHECK(decl.find("@exclusiveMaximum 10") != std::string::npos);
  CHECK(decl.find("@multipleOf 0.5") != std::string::npos);
  // Draft-06 numeric bounds + @integer + @deprecated.
  CHECK(decl.find("@integer") != std::string::npos);
  CHECK(decl.find("@exclusiveMinimum 1") != std::string::npos);
  CHECK(decl.find("@exclusiveMaximum 99") != std::string::npos);
  CHECK(decl.find("@deprecated") != std::string::npos);
  // Pydantic nullable anyOf pulls bounds from single non-null branch.
  CHECK(decl.find("@minimum 3") != std::string::npos);
  CHECK(decl.find("@maximum 50") != std::string::npos);
  CHECK(decl.find("@default 10") != std::string::npos);
  // Array constraints.
  CHECK(decl.find("@minItems 1") != std::string::npos);
  CHECK(decl.find("@maxItems 8") != std::string::npos);
  CHECK(decl.find("@uniqueItems") != std::string::npos);
  // Non-identifier key quoting, pattern/format tags, and doc comment escaping.
  CHECK(decl.find("\"x-pattern\": string;") != std::string::npos);
  CHECK(decl.find("@pattern ^[a-z]+$") != std::string::npos);
  CHECK(decl.find("@format slug") != std::string::npos);
  CHECK(decl.find("*\\/") != std::string::npos);
  // URI-decoded $ref and boolean schemas.
  CHECK(decl.find("uri_ref?: string;") != std::string::npos);
  CHECK(decl.find("always_ok?: unknown;") != std::string::npos);
  CHECK(decl.find("never_ok?: never;") != std::string::npos);
}
