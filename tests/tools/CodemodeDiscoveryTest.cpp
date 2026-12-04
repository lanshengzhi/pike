#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::CheckAllTrue;
using pike::test::CheckBoolFields;
using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;
using pike::test::FindToolSchema;
using pike::test::MakeFakeStdioMcpServer;
using pike::test::MakeStaticDynamicTool;
using pike::test::RequireField;
using pike::test::StartMcpHostSync;
using pike::test::StripCodemodeHeader;
using pike::test::ToolHarness;
using pike::tools::McpConfig;
using pike::tools::ToolExposure;
using pike::tools::ToolNamespace;
using pike::tools::ToolSelectionOptions;

std::string JoinStringArray(const pike::json::Value& arr) {
  const auto* vec = arr.AsArray();
  REQUIRE(vec != nullptr);
  std::string joined;
  for (const auto& line : *vec) {
    if (!joined.empty()) joined.push_back('\n');
    const auto* s = line.AsString();
    REQUIRE(s != nullptr);
    joined += *s;
  }
  return joined;
}

std::string RequireFirstString(const pike::json::Value& obj,
                               std::string_view key,
                               std::optional<std::size_t> exact_size = {}) {
  const auto* arr = obj.GetArray(key);
  REQUIRE(arr != nullptr);
  if (exact_size) {
    REQUIRE(arr->size() == *exact_size);
  } else {
    REQUIRE(!arr->empty());
  }
  REQUIRE((*arr)[0].AsString() != nullptr);
  return *(*arr)[0].AsString();
}

}  // namespace

TEST_CASE(
    "Codemode discovery: ALL_TOOLS and searchTools enforce visibility rules") {
  ToolHarness h{{.selection = ToolSelectionOptions{
                     .exclude_tools = {"edit", "mcp__crm__banned"}}}};

  h.Register(MakeStaticDynamicTool(
      "mcp__crm__lookup_invoice", "invoice #99", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "crm",
                    .description = "Customer billing and invoices"},
      "Look up a customer invoice record by invoice identifier.",
      R"({"type":"object","properties":{"invoice_id":{"type":"string","description":"Customer invoice ID"}},"required":["invoice_id"]})"));
  h.Register(MakeStaticDynamicTool(
      "mcp__crm__banned", "ok", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "crm"}, "Excluded deferred tool"));
  h.Register(MakeStaticDynamicTool(
      "mcp__crm__hidden_audit", "ok", ToolExposure::kHidden, true,
      ToolNamespace{.name = "crm"}, "Hidden internal audit tool"));
  h.Register(MakeStaticDynamicTool("model_only_helper", "ok",
                                   ToolExposure::kModelOnly, true, std::nullopt,
                                   "Direct model-only helper"));
  h.Register(MakeStaticDynamicTool(
      "acme.widget-inspect", "ok", ToolExposure::kDirect, true,
      ToolNamespace{.name = "acme-ns", .aliases = {"acme"}},
      "Inspect a widget diagnostic state.",
      R"({"type":"object","properties":{"id":{"type":"string"}}})"));
  h.pipeline.ApplyMcpAutoActivation(/*has_deferred_mcp=*/true);

  SUBCASE("ALL_TOOLS is frozen and exposes callable direct + deferred tools") {
    const auto parsed = h.CodeJson(R"JS(
      const names = ALL_TOOLS.map(t => t.name);
      const invoice = ALL_TOOLS.find(t => t.name === "mcp__crm__lookup_invoice");
      const widget = ALL_TOOLS.find(t => t.name === "acme.widget-inspect");
      const readTool = ALL_TOOLS.find(t => t.name === "read");
      let arrayMutated = false, itemMutated = false;
      try { ALL_TOOLS.push({ name: "fake" }); arrayMutated = true; } catch (_) {}
      try { invoice.name = "hacked"; itemMutated = true; } catch (_) {}
      return {
        isArray: Array.isArray(ALL_TOOLS), isFrozen: Object.isFrozen(ALL_TOOLS),
        itemFrozen: Object.isFrozen(invoice), arrayMutated, itemMutated,
        hasRead: names.includes("read"), hasBash: names.includes("bash"),
        hasInvoice: names.includes("mcp__crm__lookup_invoice"),
        hasWidget: names.includes("acme.widget-inspect"),
        hasCodemode: names.includes("codemode"),
        hasToolSearch: names.includes("tool_search"),
        hasEdit: names.includes("edit"),
        hasBanned: names.includes("mcp__crm__banned"),
        hasHidden: names.includes("mcp__crm__hidden_audit"),
        hasModelOnly: names.includes("model_only_helper"),
        invoiceMeta: invoice, widgetMeta: widget,
        readNamespace: readTool && readTool.namespace,
      };
    )JS");
    CheckBoolFields(parsed, {
                                {"isArray", true},
                                {"isFrozen", true},
                                {"itemFrozen", true},
                                {"arrayMutated", false},
                                {"itemMutated", false},
                                {"hasRead", true},
                                {"hasBash", true},
                                {"hasInvoice", true},
                                {"hasWidget", true},
                                {"hasCodemode", false},
                                {"hasToolSearch", false},
                                {"hasEdit", false},
                                {"hasBanned", false},
                                {"hasHidden", false},
                                {"hasModelOnly", false},
                            });
    const auto& inv = RequireField(parsed, "invoiceMeta");
    CHECK(inv.GetString("namespace") == "crm");
    CHECK(inv.GetString("exposure") == "deferred");
    CHECK(inv.GetBool("read_only") == true);
    const auto& wid = RequireField(parsed, "widgetMeta");
    CHECK(wid.GetString("js_name") == "acme_widget_inspect");
    CHECK(wid.GetString("namespace") == "acme-ns");
    CHECK(wid.GetString("exposure") == "direct");
    CHECK(parsed.GetString("readNamespace") == "builtin");
  }

  SUBCASE(
      "searchTools ranks matching tools with limit and namespace filters "
      "without promoting deferred tools") {
    const auto active_before = h.pipeline.ActiveToolNames();
    CHECK_FALSE(h.HasActive("mcp__crm__lookup_invoice"));

    const auto parsed = h.CodeJson(R"JS(
      const invHits = await searchTools("customer invoice");
      const limited = await searchTools("file", { limit: 1 });
      const nsCrm = await searchTools("invoice", { namespace: "crm" });
      const nsAlias = await searchTools("widget", { namespace: "acme" });
      const nsMiss = await searchTools("invoice", { namespace: "builtin" });
      const hiddenHits = await searchTools("hidden_audit banned codemode tool_search");
      const modelOnlyHits = await searchTools("model_only_helper");
      const forbidden = new Set(["codemode","tool_search","edit","mcp__crm__banned","mcp__crm__hidden_audit","model_only_helper"]);
      const leaked = [...hiddenHits, ...modelOnlyHits].map(h => h.name).filter(n => forbidden.has(n));
      return {
        invNames: invHits.map(h => h.name), invTop: invHits[0] || null,
        limitedCount: limited.length, nsCrmNames: nsCrm.map(h => h.name),
        nsAliasNames: nsAlias.map(h => h.name), nsMissCount: nsMiss.length,
        hiddenCount: hiddenHits.length, leakedCount: leaked.length,
      };
    )JS");
    CHECK(RequireFirstString(parsed, "invNames") == "mcp__crm__lookup_invoice");
    const auto& inv_top = RequireField(parsed, "invTop");
    CHECK(inv_top.GetString("namespace") == "crm");
    CHECK(inv_top.GetString("exposure") == "deferred");
    CHECK(inv_top.GetDouble("score").value_or(0.0) > 0.0);
    CHECK(parsed.GetInt64("limitedCount") == 1);
    CHECK(RequireFirstString(parsed, "nsCrmNames", 1U) ==
          "mcp__crm__lookup_invoice");
    CHECK(RequireFirstString(parsed, "nsAliasNames", 1U) ==
          "acme.widget-inspect");
    CHECK(parsed.GetInt64("nsMissCount") == 0);
    CHECK(parsed.GetInt64("hiddenCount") == 0);
    CHECK(parsed.GetInt64("leakedCount") == 0);
    CHECK(h.pipeline.ActiveToolNames() == active_before);
  }
}

TEST_CASE(
    "Codemode discovery: script discovers deferred FakeMcpServer tool and "
    "invokes it immediately without top-level tool_search") {
  ToolHarness h;
  McpConfig cfg;
  cfg.servers = {MakeFakeStdioMcpServer("demo-srv", "structured",
                                        ToolExposure::kDeferred)};
  auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
  REQUIRE(host.has_value());

  CHECK(h.pipeline.HasTool("mcp__demo_srv__structured_ok"));
  CHECK_FALSE(h.HasActive("mcp__demo_srv__structured_ok"));

  const auto parsed = h.CodeJson(R"JS(
    const hits = await searchTools("structured object", { namespace: "demo-srv" });
    const match = hits.find(h => h.name === "mcp__demo_srv__structured_ok");
    if (!match) throw new Error("expected deferred MCP tool in searchTools results");
    const result = await tools[match.js_name]({});
    return { foundName: match.name, foundExposure: match.exposure, sum: result.sum, items: result.items };
  )JS");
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
  CHECK_FALSE(h.HasActive("mcp__demo_srv__structured_ok"));
  host->Stop();
}

TEST_CASE(
    "Codemode discovery: describeTool renders TypeScript declarations with "
    "$defs, recursion/oversize fallbacks, and visibility checks") {
  ToolHarness h{{.bash = {.background_tasks_enabled = true},
                 .selection = ToolSelectionOptions{
                     .exclude_tools = {"edit", "mcp__x__excl"}}}};

  const std::string rich_schema = R"JSON({
    "type":"object",
    "$defs":{"Filter/Rule~1":{"type":"object","properties":{"field":{"type":"string","description":"Field key"},"op":{"enum":["eq","ne","in"]}},"required":["field","op"]}},
    "definitions":{"Tag":{"type":"string"}},
    "properties":{
      "rule":{"$ref":"#/$defs/Filter~1Rule~01","description":"Primary filter"},
      "tags":{"type":"array","items":{"$ref":"#/definitions/Tag"}},
      "limit":{"type":"integer","minimum":1,"maximum":100,"default":20,"description":"Max rows"},
      "kind":{"const":"query"},
      "pair":{"type":"array","prefixItems":[{"type":"string"},{"type":"boolean"}]}
    },
    "required":["rule","kind"]
  })JSON";
  const std::string rich_out = R"JSON({
    "type":"object",
    "properties":{"total":{"type":"integer"},"rows":{"type":"array","items":{"type":"string"}}},
    "required":["total","rows"]
  })JSON";
  h.Register(MakeStaticDynamicTool(
      "acme.query-rows", R"({"total":0,"rows":[]})", ToolExposure::kDeferred,
      true,
      ToolNamespace{.name = "acme",
                    .aliases = {"acme-alias"},
                    .description = "Acme analytics tools",
                    .instructions = "Filter before sorting."},
      "Query rows with typed filters.", rich_schema, rich_out));

  h.Register(MakeStaticDynamicTool(
      "mcp__tree__walk", "ok", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "tree"}, "Walk a recursive tree node.",
      R"JSON({"type":"object","$defs":{"Node":{"type":"object","properties":{"id":{"type":"string"},"child":{"$ref":"#/$defs/Node"}},"required":["id"]}},"properties":{"root":{"$ref":"#/$defs/Node"}},"required":["root"]})JSON"));

  std::string fanout_props = "{";
  for (int i = 0; i < 40; ++i) {
    if (i > 0) fanout_props.push_back(',');
    fanout_props +=
        "\"r" + std::to_string(i) + "\":{\"$ref\":\"#/$defs/Leaf\"}";
  }
  fanout_props.push_back('}');
  h.Register(MakeStaticDynamicTool(
      "mcp__refs__fanout", "ok", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "refs"}, "Bounded ref expansion tool.",
      R"({"type":"object","$defs":{"Leaf":{"type":"string"}},"properties":)" +
          fanout_props + "}"));

  std::string huge_props = "{";
  for (int i = 0; i < 1200; ++i) {
    if (i > 0) huge_props.push_back(',');
    huge_props += "\"long_property_name_" + std::to_string(i) +
                  "\":{\"type\":\"string\",\"description\":\"Long property "
                  "description padding to exceed the default schema budget "
                  "cleanly\"}";
  }
  huge_props.push_back('}');
  h.Register(MakeStaticDynamicTool(
      "mcp__big__mega_tool", "ok", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "big"}, "Oversized schema tool.",
      R"({"type":"object","properties":)" + huge_props + "}"));

  h.Register(
      MakeStaticDynamicTool("mcp__x__hidden", "ok", ToolExposure::kHidden, true,
                            ToolNamespace{.name = "x"}, "Secret hidden tool"));
  h.Register(
      MakeStaticDynamicTool("mcp__x__excl", "ok", ToolExposure::kDeferred, true,
                            ToolNamespace{.name = "x"}, "Excluded tool"));

  SUBCASE(
      "raw + normalized names, $defs expansion, bash contract, and errors") {
    const auto parsed = h.CodeJson(R"JS(
      const byRaw = await describeTool("acme.query-rows");
      const byJs = await describeTool("acme_query_rows");
      const bashDecl = await describeTool("bash");
      const treeDecl = await describeTool("mcp__tree__walk");
      const fanoutDecl = await describeTool("mcp__refs__fanout");
      const hugeDecl = await describeTool("mcp__big__mega_tool");
      const rejected = {};
      for (const f of ["codemode","tool_search","edit","mcp__x__hidden","mcp__x__excl","does_not_exist"]) {
        try { await describeTool(f); rejected[f] = false; } catch (_) { rejected[f] = true; }
      }
      return { byRaw, byJs, bashDecl, treeDecl, fanoutDecl, hugeDecl, rejected };
    )JS");

    const auto by_raw = parsed.GetString("byRaw");
    const auto by_js = parsed.GetString("byJs");
    REQUIRE(by_raw.has_value());
    REQUIRE(by_js.has_value());
    CHECK(*by_raw == *by_js);
    CheckContainsAll(*by_raw,
                     {"acme_query_rows", "field", "\"eq\"", "\"ne\"", "\"in\"",
                      "tags", "kind", "\"query\"", "pair", "boolean", "limit",
                      "Promise<", "rows", "total", "number"});

    const auto bash_decl = parsed.GetString("bashDecl");
    REQUIRE(bash_decl.has_value());
    CheckContainsAll(*bash_decl,
                     {"bash", "command", "exit_code", "execution_stop"});
    CHECK(bash_decl->find("background") == std::string_view::npos);

    const auto tree_decl = parsed.GetString("treeDecl");
    REQUIRE(tree_decl.has_value());
    CheckContainsAll(*tree_decl, {"mcp__tree__walk", "id", "child", "unknown"});

    const auto fanout_decl = parsed.GetString("fanoutDecl");
    REQUIRE(fanout_decl.has_value());
    CHECK_FALSE(fanout_decl->empty());
    CHECK(fanout_decl->size() < 16'384U);
    CheckContainsAll(*fanout_decl, {"mcp__refs__fanout", "r0", "string"});

    const auto huge_decl = parsed.GetString("hugeDecl");
    REQUIRE(huge_decl.has_value());
    CHECK(huge_decl->size() < 16'384U);
    CheckContainsAll(*huge_decl, {"mcp__big__mega_tool", "unknown"});

    CheckAllTrue(RequireField(parsed, "rejected"),
                 {"codemode", "tool_search", "edit", "mcp__x__hidden",
                  "mcp__x__excl", "does_not_exist"});
  }

  SUBCASE("describeNamespace renders builtin and MCP namespaces with aliases") {
    const auto parsed = h.CodeJson(R"JS(
      const builtinNs = await describeNamespace("builtin");
      const acmeNs = await describeNamespace("acme");
      const acmeAliasNs = await describeNamespace("acme-alias");
      let unknownErr = "";
      try { await describeNamespace("nonexistent_ns"); } catch (e) { unknownErr = String(e.message || e); }
      return { builtinLines: builtinNs.split("\n"), acmeLines: acmeNs.split("\n"), acmeAliasEq: acmeNs === acmeAliasNs, unknownErr };
    )JS");
    const std::string builtin_ns =
        JoinStringArray(RequireField(parsed, "builtinLines"));
    CheckContainsAll(builtin_ns, {"read", "bash", "write"});
    CheckContainsNone(builtin_ns, {"edit(", "codemode(", "tool_search("});
    const std::string acme_ns =
        JoinStringArray(RequireField(parsed, "acmeLines"));
    CHECK(parsed.GetBool("acmeAliasEq") == true);
    CheckContainsAll(acme_ns, {"Acme analytics tools", "Filter before sorting.",
                               "acme_query_rows"});
    const auto err = parsed.GetString("unknownErr");
    REQUIRE(err.has_value());
    CheckContainsAll(*err, {"nonexistent_ns", "builtin"});
  }

  SUBCASE("anyOf, allOf, union types, remote $ref, and argument validation") {
    h.Register(MakeStaticDynamicTool(
        "mcp__combo__inspect", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "combo"}, "Inspect union and intersection types.",
        R"JSON({"type":"object","properties":{"nullable_count":{"type":["integer","null"],"minimum":0},"choice":{"anyOf":[{"type":"string"},{"type":"number"}]},"merged":{"allOf":[{"type":"object","properties":{"a":{"type":"string"}},"required":["a"]},{"type":"object","properties":{"b":{"type":"boolean"}},"required":["b"]}]},"remote":{"$ref":"https://example.com/external.json"},"extra_map":{"type":"object","additionalProperties":{"type":"number"}}},"additionalProperties":false})JSON"));

    const auto parsed = h.CodeJson(R"JS(
      const decl = await describeTool("mcp__combo__inspect");
      const emptyQuery = await searchTools("   ");
      const zeroLimit = await searchTools("read", { limit: 0 });
      const rejects = async (fn) => { try { await fn(); return false; } catch (_) { return true; } };
      return {
        decl, emptyQueryLen: emptyQuery.length, zeroLimitLen: zeroLimit.length,
        badQueryRejected: await rejects(() => searchTools(42)),
        badLimitRejected: await rejects(() => searchTools("read", { limit: -1 })),
        emptyToolRejected: await rejects(() => describeTool("")),
        emptyNsRejected: await rejects(() => describeNamespace("")),
      };
    )JS");
    const auto decl = parsed.GetString("decl");
    REQUIRE(decl.has_value());
    CheckContainsAll(*decl,
                     {"nullable_count", "null", "choice", "string", "number",
                      "merged", "boolean", "remote", "unknown", "extra_map"});
    CHECK(parsed.GetInt64("emptyQueryLen") == 0);
    CHECK(parsed.GetInt64("zeroLimitLen") == 0);
    CheckAllTrue(parsed, {"badQueryRejected", "badLimitRejected",
                          "emptyToolRejected", "emptyNsRejected"});
  }
}

TEST_CASE(
    "Codemode discovery: codemode Tool Schema stays bounded and omits deferred "
    "tools") {
  ToolHarness h;
  auto cm_desc = [&] {
    const auto s = FindToolSchema(h.pipeline, "codemode");
    return s.has_value() ? s->description : std::string{};
  };

  const std::string desc_initial = cm_desc();
  REQUIRE(!desc_initial.empty());
  CheckContainsAll(desc_initial, {"ALL_TOOLS", "searchTools", "describeTool",
                                  "describeNamespace", "read", "bash"});

  McpConfig cfg;
  cfg.servers = {
      MakeFakeStdioMcpServer("demo", "structured", ToolExposure::kDeferred)};
  auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
  REQUIRE(host.has_value());

  const std::string desc_after_mcp = cm_desc();
  CHECK(desc_after_mcp == desc_initial);
  CHECK(desc_after_mcp.find("mcp__demo__structured_ok") == std::string::npos);

  REQUIRE(h.Call("tool_search", R"({"query":"structured object"})", "ts_1")
              .success);
  CHECK(h.HasActive("mcp__demo__structured_ok"));
  const std::string desc_after_search = cm_desc();
  CHECK(desc_after_search == desc_initial);
  CHECK(desc_after_search.find("mcp__demo__structured_ok") ==
        std::string::npos);
  host->Stop();

  for (int i = 0; i < 40; ++i) {
    h.Register(MakeStaticDynamicTool(
        "direct_bulk_tool_" + std::to_string(i), "ok", ToolExposure::kDirect,
        true, std::nullopt, "Bulk direct tool number " + std::to_string(i),
        R"({"type":"object","properties":{"alpha":{"type":"string","description":"Alpha parameter description"},"beta":{"type":"integer","minimum":1,"maximum":100,"description":"Beta parameter description"}}})"));
  }
  const std::string desc_bounded = cm_desc();
  CHECK(desc_bounded.size() < 9'000U);
  CHECK(desc_bounded.find("direct_bulk_tool_0") != std::string::npos);
  CHECK(desc_bounded.find("direct_bulk_tool_39") == std::string::npos);
}

TEST_CASE(
    "Codemode discovery: positive --tools allowlist excludes non-allowlisted "
    "deferred tools") {
  ToolHarness h{
      {.selection = ToolSelectionOptions{
           .cli_tools = std::vector<std::string>{"codemode", "mcp__allowed__*",
                                                 "-mcp__allowed__denied"}}}};
  h.Register(MakeStaticDynamicTool(
      "mcp__allowed__ok", "allowed-ok", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "mcp__allowed", .aliases = {"allowed"}},
      "Allowed deferred MCP lookup tool."));
  h.Register(MakeStaticDynamicTool(
      "mcp__allowed__denied", "denied-reply", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "mcp__allowed", .aliases = {"allowed"}},
      "Modifier-denied deferred MCP tool."));
  h.Register(MakeStaticDynamicTool(
      "mcp__other__secret", "secret-reply", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "mcp__other", .aliases = {"other"}},
      "Non-allowlisted deferred MCP secret tool."));

  const auto parsed = h.CodeJson(R"JS(
    const names = ALL_TOOLS.map(t => t.name);
    const hitNames = (await searchTools("deferred MCP tool")).map(h => h.name);
    const allowedDesc = await describeTool("mcp__allowed__ok");
    const allowedNs = await describeNamespace("allowed");
    const rejects = async (fn) => { try { await fn(); return false; } catch (_) { return true; } };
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
      deniedDescribeRejected: await rejects(() => describeTool("mcp__allowed__denied")),
      otherDescribeRejected: await rejects(() => describeTool("mcp__other__secret")),
      otherNsRejected: await rejects(() => describeNamespace("other")),
      allowedReply: await tools.mcp__allowed__ok({}),
      otherPropRejected: await rejects(() => tools.mcp__other__secret({})),
      otherRawRejected: await rejects(() => tools["mcp__other__secret"]({})),
      deniedRawRejected: await rejects(() => tools["mcp__allowed__denied"]({})),
    };
  )JS");
  CheckBoolFields(parsed, {
                              {"hasAllowed", true},
                              {"hasDenied", false},
                              {"hasOther", false},
                              {"hasRead", false},
                              {"searchHasAllowed", true},
                              {"searchHasDenied", false},
                              {"searchHasOther", false},
                              {"allowedDescHasName", true},
                              {"allowedNsHasAllowed", true},
                              {"allowedNsHasDenied", false},
                              {"deniedDescribeRejected", true},
                              {"otherDescribeRejected", true},
                              {"otherNsRejected", true},
                              {"otherPropRejected", true},
                              {"otherRawRejected", true},
                              {"deniedRawRejected", true},
                          });
  CHECK(parsed.GetString("allowedReply") == "allowed-ok");
}

TEST_CASE(
    "Codemode discovery: zero-copy constraint tags, Draft-04/06 bounds, "
    "Pydantic nullable branches, and escaping") {
  ToolHarness h;
  h.Register(MakeStaticDynamicTool(
      "mcp__tags__check", "ok", ToolExposure::kDeferred, true,
      ToolNamespace{.name = "tags"},
      "Check */ comment escaping and constraint tags.",
      R"JSON({"type":"object","$defs":{"Named Item":{"type":"string","minLength":2,"maxLength":16}},"properties":{"draft4_excl":{"type":"number","minimum":0,"exclusiveMinimum":true,"maximum":10,"exclusiveMaximum":true,"multipleOf":0.5},"draft6_excl":{"type":"integer","exclusiveMinimum":1,"exclusiveMaximum":99,"deprecated":true},"pydantic_opt":{"anyOf":[{"type":"integer","minimum":3,"maximum":50},{"type":"null"}],"default":10},"items_set":{"type":"array","items":{"type":"string"},"minItems":1,"maxItems":8,"uniqueItems":true},"x-pattern":{"type":"string","pattern":"^[a-z]+$","format":"slug","description":"Pattern with */ terminator"},"uri_ref":{"$ref":"#/$defs/Named%20Item"},"always_ok":true,"never_ok":false},"required":["draft4_excl","x-pattern"]})JSON"));

  const auto out =
      h.Code(R"JS(return await describeTool("mcp__tags__check");)JS");
  CAPTURE(out.content);
  REQUIRE(out.success);
  CheckContainsAll(StripCodemodeHeader(out.content), {"@exclusiveMinimum 0",
                                                      "@exclusiveMaximum 10",
                                                      "@multipleOf 0.5",
                                                      "@integer",
                                                      "@exclusiveMinimum 1",
                                                      "@exclusiveMaximum 99",
                                                      "@deprecated",
                                                      "@minimum 3",
                                                      "@maximum 50",
                                                      "@default 10",
                                                      "@minItems 1",
                                                      "@maxItems 8",
                                                      "@uniqueItems",
                                                      "\"x-pattern\": string;",
                                                      "@pattern ^[a-z]+$",
                                                      "@format slug",
                                                      "*\\/",
                                                      "uri_ref?: string;",
                                                      "always_ok?: unknown;",
                                                      "never_ok?: never;"});
}
