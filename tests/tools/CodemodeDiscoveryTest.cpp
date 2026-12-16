#include "TestDsl.hpp"

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;

std::string JoinStrings(const json::Value& arr) {
  const auto* v = arr.AsArray();
  REQUIRE(v != nullptr);
  std::string out;
  for (const auto& line : *v) {
    if (!out.empty()) out.push_back('\n');
    REQUIRE(line.AsString() != nullptr);
    out += *line.AsString();
  }
  return out;
}

std::string FirstStr(const json::Value& obj, std::string_view key,
                     std::optional<std::size_t> exact = {}) {
  const auto& a = RequireArray(obj, key, exact);
  REQUIRE(!a.empty());
  REQUIRE(a[0].AsString() != nullptr);
  return *a[0].AsString();
}

}  // namespace

TEST_CASE("Codemode discovery: ALL_TOOLS, searchTools, and MCP execution") {
  SUBCASE("ALL_TOOLS and searchTools enforce visibility without promotion") {
    ToolHarness h{
        {.selection = {.exclude_tools = {"edit", "mcp__crm__banned"}}}};
    h.Register(MakeStaticDynamicTool(
        "mcp__crm__lookup_invoice", "invoice #99", ToolExposure::kDeferred,
        true,
        ToolNamespace{.name = "crm",
                      .description = "Customer billing and invoices"},
        "Look up a customer invoice record by invoice identifier.",
        R"({"type":"object","properties":{"invoice_id":{"type":"string","description":"Customer invoice ID"}},"required":["invoice_id"]})"));
    h.Register(MakeStaticDynamicTool("mcp__crm__banned", "ok",
                                     ToolExposure::kDeferred, true,
                                     ToolNamespace{.name = "crm"}, "Excluded"));
    h.Register(MakeStaticDynamicTool("mcp__crm__hidden_audit", "ok",
                                     ToolExposure::kHidden, true,
                                     ToolNamespace{.name = "crm"}, "Hidden"));
    h.Register(MakeStaticDynamicTool("model_only_helper", "ok",
                                     ToolExposure::kModelOnly, true,
                                     std::nullopt, "Model-only"));
    h.Register(MakeStaticDynamicTool(
        "acme.widget-inspect", "ok", ToolExposure::kDirect, true,
        ToolNamespace{.name = "acme-ns", .aliases = {"acme"}},
        "Inspect a widget diagnostic state.",
        R"({"type":"object","properties":{"id":{"type":"string"}}})"));
    h.pipeline.ApplyMcpAutoActivation(true);

    const auto p = h.CodeJson(R"JS(
      const ns=ALL_TOOLS.map(t=>t.name);
      const inv=ALL_TOOLS.find(t=>t.name==="mcp__crm__lookup_invoice");
      const wid=ALL_TOOLS.find(t=>t.name==="acme.widget-inspect");
      const rd=ALL_TOOLS.find(t=>t.name==="read");
      let am=false,im=false;
      try{ALL_TOOLS.push({name:"fake"});am=true;}catch(_){}
      try{inv.name="hacked";im=true;}catch(_){}
      return {checks:{
        isArr:Array.isArray(ALL_TOOLS), frz:Object.isFrozen(ALL_TOOLS),
        iFrz:Object.isFrozen(inv), noAm:!am, noIm:!im,
        rd:ns.includes("read"), bs:ns.includes("bash"),
        inv:ns.includes("mcp__crm__lookup_invoice"),
        wid:ns.includes("acme.widget-inspect"),
        noCm:!ns.includes("codemode"), noTs:!ns.includes("tool_search"),
        noEd:!ns.includes("edit"), noBan:!ns.includes("mcp__crm__banned"),
        noHid:!ns.includes("mcp__crm__hidden_audit"),
        noMo:!ns.includes("model_only_helper")},
        inv, wid, rns:rd&&rd.namespace};
    )JS");
    CheckAllBoolFieldsTrue(RequireField(p, "checks"), 15U);
    const auto& inv = RequireField(p, "inv");
    CheckStrFields(inv, {{"namespace", "crm"}, {"exposure", "deferred"}});
    CHECK(inv.GetBool("read_only") == true);
    CheckStrFields(RequireField(p, "wid"), {{"js_name", "acme_widget_inspect"},
                                            {"namespace", "acme-ns"},
                                            {"exposure", "direct"}});
    CHECK(p.GetString("rns") == "builtin");

    const auto active_before = h.pipeline.ActiveToolNames();
    CHECK_FALSE(h.HasActive("mcp__crm__lookup_invoice"));
    const auto s = h.CodeJson(R"JS(
      const ih=await searchTools("customer invoice");
      const lim=await searchTools("file",{limit:1});
      const nc=await searchTools("invoice",{namespace:"crm"});
      const na=await searchTools("widget",{namespace:"acme"});
      const nm=await searchTools("invoice",{namespace:"builtin"});
      const hh=await searchTools("hidden_audit banned codemode tool_search");
      const mh=await searchTools("model_only_helper");
      const fb=new Set(["codemode","tool_search","edit","mcp__crm__banned","mcp__crm__hidden_audit","model_only_helper"]);
      return {invNames:ih.map(h=>h.name), invTop:ih[0]||null, lim:lim.length,
        nc:nc.map(h=>h.name), na:na.map(h=>h.name), nm:nm.length,
        lk:[...hh,...mh].filter(h=>fb.has(h.name)).length};
    )JS");
    CHECK(FirstStr(s, "invNames") == "mcp__crm__lookup_invoice");
    const auto& top = RequireField(s, "invTop");
    CheckStrFields(top, {{"namespace", "crm"}, {"exposure", "deferred"}});
    CHECK(top.GetDouble("score").value_or(0.0) > 0.0);
    CheckIntFields(s, {{"lim", 1}, {"nm", 0}, {"lk", 0}});
    CHECK(FirstStr(s, "nc", 1U) == "mcp__crm__lookup_invoice");
    CHECK(FirstStr(s, "na", 1U) == "acme.widget-inspect");
    CHECK(h.pipeline.ActiveToolNames() == active_before);

    // Scoped searchTools({namespace}) suppresses shared namespace_text so
    // namespace-only tokens do not match unrelated sibling tools.
    h.Register(MakeStaticDynamicTool(
        "mcp__crm__list_contacts", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "crm",
                      .description = "Customer billing and invoices"},
        "List directory contacts for an account."));
    const auto ns_sup = h.CodeJson(R"JS(
      const allBilling = await searchTools("billing");
      const scopedBilling = await searchTools("billing", {namespace: "crm"});
      const scopedInv = await searchTools("invoice billing", {namespace: "crm"});
      return {
        allCount: allBilling.length,
        scopedCount: scopedBilling.length,
        scopedInvNames: scopedInv.map(h => h.name),
      };
    )JS");
    CHECK(ns_sup.GetInt64("allCount").value_or(0) >= 2);
    CHECK(ns_sup.GetInt64("scopedCount") == 0);
    CHECK(FirstStr(ns_sup, "scopedInvNames", 1U) == "mcp__crm__lookup_invoice");
  }

  SUBCASE("discovers and calls deferred FakeMcpServer tool without promotion") {
    ToolHarness h;
    McpConfig cfg;
    cfg.servers = {MakeFakeStdioMcpServer("demo-srv", "structured",
                                          ToolExposure::kDeferred)};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK(h.pipeline.HasTool("mcp__demo-srv__structured_ok"));
    CHECK_FALSE(h.HasActive("mcp__demo-srv__structured_ok"));
    const auto p = h.CodeJson(R"JS(
      const hs=await searchTools("structured object",{namespace:"demo-srv"});
      const m=hs.find(h=>h.name==="mcp__demo-srv__structured_ok");
      if(!m) throw new Error("missing");
      const r=await tools[m.js_name]({});
      return {name:m.name, js_name:m.js_name, exp:m.exposure, sum:r.sum, items:r.items};
    )JS");
    CheckStrFields(p, {{"name", "mcp__demo-srv__structured_ok"},
                       {"js_name", "mcp__demo_srv__structured_ok"},
                       {"exp", "deferred"}});
    CHECK(p.GetInt64("sum") == 7);
    const auto& items = RequireArray(p, "items", 2U);
    REQUIRE(items[0].AsString() != nullptr);
    REQUIRE(items[1].AsString() != nullptr);
    CHECK(*items[0].AsString() == "a");
    CHECK(*items[1].AsString() == "b");
    CHECK_FALSE(h.HasActive("mcp__demo-srv__structured_ok"));
    host->Stop();
  }
}

TEST_CASE(
    "Codemode discovery: describeTool, describeNamespace, schema bounds") {
  SUBCASE(
      "TypeScript declarations, $defs, recursion/oversize, aliases, unions") {
    ToolHarness h{{.selection = {.exclude_tools = {"edit", "mcp__x__excl"}}}};
    h.Register(MakeStaticDynamicTool(
        "acme.query-rows", R"({"total":0,"rows":[]})", ToolExposure::kDeferred,
        true,
        ToolNamespace{.name = "acme",
                      .aliases = {"acme-alias"},
                      .description = "Acme analytics tools",
                      .instructions = "Filter before sorting."},
        "Query rows with typed filters.",
        R"JSON({"type":"object","$defs":{"Filter/Rule~1":{"type":"object","properties":{"field":{"type":"string","description":"Field key"},"op":{"enum":["eq","ne","in"]}},"required":["field","op"]}},"definitions":{"Tag":{"type":"string"}},"properties":{"rule":{"$ref":"#/$defs/Filter~1Rule~01","description":"Primary filter"},"tags":{"type":"array","items":{"$ref":"#/definitions/Tag"}},"limit":{"type":"integer","minimum":1,"maximum":100,"default":20,"description":"Max rows"},"kind":{"const":"query"},"pair":{"type":"array","prefixItems":[{"type":"string"},{"type":"boolean"}]}},"required":["rule","kind"]})JSON",
        R"JSON({"type":"object","properties":{"total":{"type":"integer"},"rows":{"type":"array","items":{"type":"string"}}},"required":["total","rows"]})JSON"));
    h.Register(MakeStaticDynamicTool(
        "mcp__tree__walk", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "tree"}, "Walk a recursive tree node.",
        R"JSON({"type":"object","$defs":{"Node":{"type":"object","properties":{"id":{"type":"string"},"child":{"$ref":"#/$defs/Node"}},"required":["id"]}},"properties":{"root":{"$ref":"#/$defs/Node"}},"required":["root"]})JSON"));

    std::string fan = "{", huge = "{";
    for (int i = 0; i < 40; ++i)
      fan += (i ? "," : "") +
             ("\"r" + std::to_string(i) + "\":{\"$ref\":\"#/$defs/Leaf\"}");
    for (int i = 0; i < 1200; ++i)
      huge +=
          (i ? "," : "") +
          ("\"long_property_name_" + std::to_string(i) +
           "\":{\"type\":\"string\",\"description\":\"Long property "
           "description padding to exceed default schema budget cleanly\"}");
    h.Register(MakeStaticDynamicTool(
        "mcp__refs__fanout", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "refs"}, "Fanout",
        R"({"type":"object","$defs":{"Leaf":{"type":"string"}},"properties":)" +
            fan + "}}"));
    h.Register(MakeStaticDynamicTool(
        "mcp__big__mega_tool", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "big"}, "Oversized",
        R"({"type":"object","properties":)" + huge + "}}"));
    h.Register(MakeStaticDynamicTool("mcp__x__hidden", "ok",
                                     ToolExposure::kHidden, true,
                                     ToolNamespace{.name = "x"}, "Hidden"));
    h.Register(MakeStaticDynamicTool("mcp__x__excl", "ok",
                                     ToolExposure::kDeferred, true,
                                     ToolNamespace{.name = "x"}, "Excluded"));
    h.Register(MakeStaticDynamicTool(
        "mcp__combo__inspect", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "combo"}, "Inspect union and intersection types.",
        R"JSON({"type":"object","properties":{"nullable_count":{"type":["integer","null"],"minimum":0},"choice":{"anyOf":[{"type":"string"},{"type":"number"}]},"merged":{"allOf":[{"type":"object","properties":{"a":{"type":"string"}},"required":["a"]},{"type":"object","properties":{"b":{"type":"boolean"}},"required":["b"]}]},"remote":{"$ref":"https://example.com/external.json"},"extra_map":{"type":"object","additionalProperties":{"type":"number"}}},"additionalProperties":false})JSON"));

    const auto p = h.CodeJson(R"JS(
      const rj=async f=>{try{await f();return false;}catch(_){return true;}};
      const byRaw=await describeTool("acme.query-rows"), byJs=await describeTool("acme_query_rows");
      const bashD=await describeTool("bash"), readD=await describeTool("read");
      const treeD=await describeTool("mcp__tree__walk");
      const fanD=await describeTool("mcp__refs__fanout"), hugeD=await describeTool("mcp__big__mega_tool");
      const comboD=await describeTool("mcp__combo__inspect");
      const rej={};
      for(const f of ["codemode","tool_search","edit","mcp__x__hidden","mcp__x__excl","does_not_exist"])
        rej[f]=await rj(()=>describeTool(f));
      const bNs=await describeNamespace("builtin"), aNs=await describeNamespace("acme"), aaNs=await describeNamespace("acme-alias");
      let unk=""; try{await describeNamespace("nonexistent_ns");}catch(e){unk=String(e.message||e);}
      return {byRaw, byJs, bashD, readD, treeD, fanD, hugeD, comboD, rej,
        bLines:bNs.split("\n"), aLines:aNs.split("\n"), aliasEq:aNs===aaNs, unk,
        eQ:(await searchTools("   ")).length, zL:(await searchTools("read",{limit:0})).length,
        bad:{q:await rj(()=>searchTools(42)), l:await rj(()=>searchTools("read",{limit:-1})),
             t:await rj(()=>describeTool("")), n:await rj(()=>describeNamespace(""))}};
    )JS");

    const auto by_raw = p.GetString("byRaw"), by_js = p.GetString("byJs");
    REQUIRE(by_raw.has_value());
    REQUIRE(by_js.has_value());
    CHECK(*by_raw == *by_js);
    CheckContainsAll(*by_raw,
                     {"acme_query_rows", "field", "\"eq\"", "\"ne\"", "\"in\"",
                      "tags", "kind", "\"query\"", "pair", "boolean", "limit",
                      "Promise<", "rows", "total", "number"});
    const auto bash_d = p.GetString("bashD");
    REQUIRE(bash_d.has_value());
    CheckContainsAll(*bash_d,
                     {"bash", "command", "exit_code", "execution_stop"});
    CheckLacks(*bash_d, "background");
    const auto read_d = p.GetString("readD");
    REQUIRE(read_d.has_value());
    CheckContainsAll(*read_d,
                     {"structured?: boolean;", "Promise<string | {",
                      "kind: \"file\" | \"directory\"", "lines?: string[]",
                      "entries?: Array<{ name: string; is_dir: boolean; }>",
                      "next_offset?: number;", "truncated: boolean;"});
    const auto tree_d = p.GetString("treeD");
    REQUIRE(tree_d.has_value());
    CheckContainsAll(*tree_d, {"mcp__tree__walk", "id", "child", "unknown"});
    const auto fan_d = p.GetString("fanD"), huge_d = p.GetString("hugeD"),
               combo_d = p.GetString("comboD");
    REQUIRE(fan_d.has_value());
    CHECK_FALSE(fan_d->empty());
    CHECK(fan_d->size() < 16'384U);
    CheckContainsAll(*fan_d, {"mcp__refs__fanout", "r0", "string"});
    REQUIRE(huge_d.has_value());
    CHECK(huge_d->size() < 16'384U);
    CheckContainsAll(*huge_d, {"mcp__big__mega_tool", "unknown"});
    CheckAllBoolFieldsTrue(RequireField(p, "rej"), 6U);

    const std::string bns = JoinStrings(RequireField(p, "bLines"));
    CheckContainsAll(bns, {"read", "bash", "write"});
    CheckContainsNone(bns, {"edit(", "codemode(", "tool_search("});
    const std::string ans = JoinStrings(RequireField(p, "aLines"));
    CHECK(p.GetBool("aliasEq") == true);
    CheckContainsAll(ans, {"Acme analytics tools", "Filter before sorting.",
                           "acme_query_rows"});
    REQUIRE(p.GetString("unk").has_value());
    CheckContainsAll(*p.GetString("unk"), {"nonexistent_ns", "builtin"});
    REQUIRE(combo_d.has_value());
    CheckContainsAll(*combo_d,
                     {"nullable_count", "null", "choice", "string", "number",
                      "merged", "boolean", "remote", "unknown", "extra_map"});
    CheckIntFields(p, {{"eQ", 0}, {"zL", 0}});
    CheckAllBoolFieldsTrue(RequireField(p, "bad"), 4U);
  }

  SUBCASE(
      "codemode description stays static while RenderCodemodeSection respects "
      "mode, inline_budget, and omits deferred tools") {
    // Mode = "on": codemode tool description stays fixed and never lists
    // deferred tools; RenderCodemodeSection lists deferred namespaces without
    // naming deferred tools.
    ToolHarness h_on{
        {.selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
    auto desc_of = [](ToolPipeline& pipe) {
      const auto s = FindToolSchema(pipe, "codemode");
      return s ? s->description : std::string{};
    };
    const std::string d_on0 = desc_of(h_on.pipeline);
    REQUIRE(!d_on0.empty());
    CheckContainsAll(d_on0, {"tools.read(", "tools.read_many(", "tools.bash("});
    CheckContainsNone(d_on0,
                      {"declare const tools:", "mcp__demo__structured_ok"});
    CHECK(h_on.pipeline.RenderCodemodeSection().empty());
    {
      McpConfig cfg;
      cfg.servers = {MakeFakeStdioMcpServer("demo", "structured",
                                            ToolExposure::kDeferred)};
      auto host = StartMcpHostSync(h_on.loop, h_on.pipeline, cfg);
      REQUIRE(host.has_value());
      CHECK(desc_of(h_on.pipeline) == d_on0);
      CheckLacks(desc_of(h_on.pipeline), "mcp__demo__structured_ok");
      const std::string sec_on = h_on.pipeline.RenderCodemodeSection();
      CheckContainsAll(sec_on, {"mcp__demo (4 tools)", "api(\"<namespace>\")"});
      CheckLacks(sec_on, "mcp__demo__structured_ok");
      const auto ts_on =
          h_on.Call("tool_search", R"({"query":"structured object"})", "ts_on");
      REQUIRE(ts_on.success);
      CheckContainsAll(ts_on.content,
                       {"mcp__demo__structured_ok", "inputSchema"});
      CHECK_FALSE(h_on.HasActive("mcp__demo__structured_ok"));
      CHECK(desc_of(h_on.pipeline) == d_on0);
      CHECK(h_on.pipeline.RenderCodemodeSection() == sec_on);
      CHECK_FALSE(FindToolSchema(h_on.pipeline, "mcp__demo__structured_ok")
                      .has_value());
      host->Stop();
    }

    // Mode = "only": direct tools are hidden from top-level schemas and listed
    // inside RenderCodemodeSection() up to inline_budget; codemode's tool
    // description remains identical and deferred tools stay omitted.
    ToolHarness h_only{
        {.codemode = {.mode = CodemodeMode::kOnly, .inline_budget = 3'000U},
         .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
    CHECK(desc_of(h_only.pipeline) == d_on0);
    const std::string s0 = h_only.pipeline.RenderCodemodeSection();
    REQUIRE(!s0.empty());
    CheckContainsAll(s0, {"declare const tools:", "read(", "bash("});
    CHECK_FALSE(FindToolSchema(h_only.pipeline, "read").has_value());
    CHECK_FALSE(FindToolSchema(h_only.pipeline, "bash").has_value());
    {
      McpConfig cfg;
      cfg.servers = {MakeFakeStdioMcpServer("demo", "structured",
                                            ToolExposure::kDeferred)};
      auto host = StartMcpHostSync(h_only.loop, h_only.pipeline, cfg);
      REQUIRE(host.has_value());
      CHECK(desc_of(h_only.pipeline) == d_on0);
      const std::string s_mcp = h_only.pipeline.RenderCodemodeSection();
      CheckHas(s_mcp, "mcp__demo (4 tools)");
      CheckLacks(s_mcp, "mcp__demo__structured_ok");
      CHECK_FALSE(FindToolSchema(h_only.pipeline, "mcp__demo__structured_ok")
                      .has_value());
      const auto ts_only = h_only.Call(
          "tool_search", R"({"query":"structured object"})", "ts_only");
      REQUIRE(ts_only.success);
      CheckContainsAll(ts_only.content,
                       {"mcp__demo__structured_ok", "inputSchema"});
      CHECK_FALSE(FindToolSchema(h_only.pipeline, "mcp__demo__structured_ok")
                      .has_value());
      CHECK(h_only.pipeline.RenderCodemodeSection() == s_mcp);
      host->Stop();
    }

    // Codemode-exposed tools across namespaces obey inline_budget with fair
    // round-robin selection (so no single large namespace starves others),
    // while direct tools hidden by mode = "only" stay force-inlined even at
    // inline_budget = 0 and carry their prompt_guidelines.
    ToolHarness h_budget{
        {.codemode = {.mode = CodemodeMode::kOnly, .inline_budget = 350U},
         .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
    for (int i = 0; i < 30; ++i) {
      h_budget.Register(MakeStaticDynamicTool(
          "mcp__alpha__op_" + std::to_string(i), "ok", ToolExposure::kCodemode,
          true,
          ToolNamespace{.name = "mcp__alpha", .description = "Alpha tools"},
          "Alpha codemode tool " + std::to_string(i),
          R"({"type":"object","properties":{"alpha":{"type":"string","description":"Alpha param"},"beta":{"type":"integer","minimum":1,"maximum":100,"description":"Beta param"}}})"));
    }
    h_budget.Register(MakeStaticDynamicTool(
        "mcp__zeta__ping", "pong", ToolExposure::kCodemode, true,
        ToolNamespace{.name = "mcp__zeta", .description = "Zeta tools"},
        "Zeta ping.",
        R"({"type":"object","properties":{"id":{"type":"string"}}})"));
    const std::string sb = h_budget.pipeline.RenderCodemodeSection();
    CheckContainsAll(
        sb, {"read(", "bash(", "Use read to examine files", "mcp__alpha__op_0",
             "mcp__zeta__ping", "more tool(s) omitted"});
    CheckLacks(sb, "mcp__alpha__op_29");

    ToolHarness h_zero{
        {.codemode = {.mode = CodemodeMode::kOnly, .inline_budget = 0U},
         .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
    h_zero.Register(MakeStaticDynamicTool(
        "mcp__zeta__ping", "pong", ToolExposure::kCodemode, true,
        ToolNamespace{.name = "mcp__zeta", .description = "Zeta tools"},
        "Zeta ping.",
        R"({"type":"object","properties":{"id":{"type":"string"}}})"));
    const std::string sz = h_zero.pipeline.RenderCodemodeSection();
    CheckContainsAll(sz, {"declare const tools:", "read(", "bash(",
                          "Use edit for targeted changes", "mcp__zeta (1 tool)",
                          "more tool(s) omitted", "api(...)"});
    CheckLacks(sz, "mcp__zeta__ping(");
  }

  SUBCASE("unified api() global inspects namespaces, tools, and searches") {
    ToolHarness h;
    h.Register(MakeStaticDynamicTool(
        "mcp__crm__lookup_invoice", "invoice #99", ToolExposure::kDeferred,
        true,
        ToolNamespace{.name = "mcp__crm",
                      .aliases = {"crm"},
                      .description = "Customer billing and invoices"},
        "Look up a customer invoice record by invoice identifier.",
        R"({"type":"object","properties":{"invoice_id":{"type":"string"}},"required":["invoice_id"]})"));
    h.Register(MakeStaticDynamicTool(
        "mcp__crm__list_contacts", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "mcp__crm",
                      .aliases = {"crm"},
                      .description = "Customer billing and invoices"},
        "List directory contacts for an account."));

    const auto p = h.CodeJson(R"JS(
      const nsView = await api("crm");
      const toolView = await api("lookup_invoice");
      const searchView = await api({ query: "invoice", namespace: "crm" });
      const fallbackView = await api("directory contacts");
      const emptyView = await api();
      const combined = await api("crm", "read");
      return {
        nsView,
        toolView,
        searchView,
        fallbackHead: fallbackView.slice(0, 500),
        emptyView,
        combined,
      };
    )JS");
    CheckContainsAll(
        *p.GetString("nsView"),
        {"mcp__crm", "mcp__crm__lookup_invoice", "mcp__crm__list_contacts"});
    CheckContainsAll(*p.GetString("toolView"),
                     {"mcp__crm__lookup_invoice", "invoice_id"});
    CheckContainsAll(
        *p.GetString("searchView"),
        {"best matches for \"invoice\" in crm", "mcp__crm__lookup_invoice"});
    CheckContainsAll(*p.GetString("fallbackHead"),
                     {"no namespace or tool named \"directory contacts\"",
                      "mcp__crm__list_contacts"});
    CheckHas(*p.GetString("emptyView"), "api() takes tool and namespace names");
    CheckContainsAll(*p.GetString("combined"),
                     {"mcp__crm__lookup_invoice", "read("});
  }

  SUBCASE("positive --tools allowlist and constraint tags / escaping") {
    ToolHarness h{{.selection = {.cli_tools = std::vector<std::string>{
                                     "codemode", "mcp__allowed__*",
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

    const auto p = h.CodeJson(R"JS(
      const ns=ALL_TOOLS.map(t=>t.name);
      const hs=(await searchTools("deferred MCP tool")).map(h=>h.name);
      const ad=await describeTool("mcp__allowed__ok"), ans=await describeNamespace("allowed");
      const rj=async f=>{try{await f();return false;}catch(_){return true;}};
      return {reply:await tools.mcp__allowed__ok({}), checks:{
        a:ns.includes("mcp__allowed__ok"), noD:!ns.includes("mcp__allowed__denied"),
        noO:!ns.includes("mcp__other__secret"), noR:!ns.includes("read"),
        sA:hs.includes("mcp__allowed__ok"), noSD:!hs.includes("mcp__allowed__denied"),
        noSO:!hs.includes("mcp__other__secret"), dN:ad.includes("mcp__allowed__ok"),
        nsA:ans.includes("mcp__allowed__ok"), noNsD:!ans.includes("mcp__allowed__denied"),
        rD:await rj(()=>describeTool("mcp__allowed__denied")),
        rO:await rj(()=>describeTool("mcp__other__secret")),
        rON:await rj(()=>describeNamespace("other")),
        rOP:await rj(()=>tools.mcp__other__secret({})),
        rOR:await rj(()=>tools["mcp__other__secret"]({})),
        rDR:await rj(()=>tools["mcp__allowed__denied"]({}))}};
    )JS");
    CheckAllBoolFieldsTrue(RequireField(p, "checks"), 16U);
    CHECK(p.GetString("reply") == "allowed-ok");

    ToolHarness h2;
    h2.Register(MakeStaticDynamicTool(
        "mcp__tags__check", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "tags"}, "Check */ comment escaping and tags.",
        R"JSON({"type":"object","$defs":{"Named Item":{"type":"string","minLength":2,"maxLength":16}},"properties":{"draft4_excl":{"type":"number","minimum":0,"exclusiveMinimum":true,"maximum":10,"exclusiveMaximum":true,"multipleOf":0.5},"draft6_excl":{"type":"integer","exclusiveMinimum":1,"exclusiveMaximum":99,"deprecated":true},"pydantic_opt":{"anyOf":[{"type":"integer","minimum":3,"maximum":50},{"type":"null"}],"default":10},"items_set":{"type":"array","items":{"type":"string"},"minItems":1,"maxItems":8,"uniqueItems":true},"x-pattern":{"type":"string","pattern":"^[a-z]+$","format":"slug","description":"Pattern with */ terminator"},"uri_ref":{"$ref":"#/$defs/Named%20Item"},"always_ok":true,"never_ok":false},"required":["draft4_excl","x-pattern"]})JSON"));
    const auto out =
        h2.Code(R"JS(return await describeTool("mcp__tags__check");)JS");
    CAPTURE(out.content);
    REQUIRE(out.success);
    CheckContainsAll(StripCodemodeHeader(out.content),
                     {"@exclusiveMinimum 0",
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

  SUBCASE("Unicode and CJK queries rank Chinese, Japanese, and Korean tools") {
    ToolHarness h;
    h.Register(MakeStaticDynamicTool(
        "mcp__docs__zh_code_search", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "docs"},
        "在代码仓库中搜索源文件和函数定义，支持正则表达式过滤。"));
    h.Register(MakeStaticDynamicTool(
        "mcp__docs__zh_weather", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "docs"}, "查询城市实时天气预报和空气质量指数。"));
    h.Register(MakeStaticDynamicTool(
        "mcp__docs__ja_invoice", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "docs"},
        "顧客の請求書・領収書データをデータベースから検索します。"));
    h.Register(MakeStaticDynamicTool(
        "mcp__docs__ja_calendar", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "docs"},
        "会議の予定表とカレンダー通知を管理します。"));
    h.Register(MakeStaticDynamicTool(
        "mcp__docs__ko_deploy", "ok", ToolExposure::kDeferred, true,
        ToolNamespace{.name = "docs"},
        "서버배포상태를확인하고롤백을실행합니다。"));
    h.pipeline.ApplyMcpAutoActivation(true);

    const auto res = h.CodeJson(R"JS(
      const zh = await searchTools("搜索文件");
      const zhWeather = await searchTools("天气预报");
      const ja = await searchTools("請求書検索");
      const jaKana = await searchTools("カレンダー予定");
      const ko = await searchTools("서버배포");
      return {
        zh: zh.map(t => t.name),
        zhWeather: zhWeather.map(t => t.name),
        ja: ja.map(t => t.name),
        jaKana: jaKana.map(t => t.name),
        ko: ko.map(t => t.name),
      };
    )JS");
    CHECK(FirstStr(res, "zh") == "mcp__docs__zh_code_search");
    CHECK(FirstStr(res, "zhWeather") == "mcp__docs__zh_weather");
    CHECK(FirstStr(res, "ja") == "mcp__docs__ja_invoice");
    CHECK(FirstStr(res, "jaKana") == "mcp__docs__ja_calendar");
    CHECK(FirstStr(res, "ko") == "mcp__docs__ko_deploy");

    // Also verify direct `tool_search` tool handles Chinese & Japanese queries.
    const auto ts_zh = h.Call("tool_search", R"({"query":"搜索源文件"})");
    REQUIRE(ts_zh.success);
    CheckHas(ts_zh.content, "mcp__docs__zh_code_search");

    const auto ts_ja = h.Call("tool_search", R"({"query":"請求書データ"})");
    REQUIRE(ts_ja.success);
    CheckHas(ts_ja.content, "mcp__docs__ja_invoice");
  }
}
