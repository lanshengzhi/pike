#include "ImageTestData.hpp"
#include "TestDsl.hpp"
#include "pike/support/ImageUtils.hpp"

#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using Phase = ToolPipeline::ExecutionPhase;
using TEP = ToolErrorPresentation;

void CheckCleanFrames(std::string_view content, std::string_view loc) {
  CheckHas(content, loc);
  std::size_t frames = 0U;
  for (std::size_t p = 0U; p < content.size();) {
    const auto nl = content.find('\n', p);
    auto line = nl == std::string_view::npos ? content.substr(p)
                                             : content.substr(p, nl - p);
    p = nl == std::string_view::npos ? content.size() : nl + 1U;
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
      line.remove_prefix(1U);
    if (line.starts_with("at ")) {
      ++frames;
      CAPTURE(line);
      CheckHas(line, "codemode.js:");
    }
  }
  CHECK(frames >= 1U);
}

void CheckStop(const ToolOutcome& r, ErrorCode err, std::string_view stop,
               std::initializer_list<std::string_view> has = {},
               std::initializer_list<std::string_view> lacks = {}) {
  CHECK_FALSE(r.success);
  CHECK(r.error.code == err);
  CHECK(r.error_presentation == TEP::kToolRenderedBody);
  CheckContainsAll(r.content, has);
  CheckContainsNone(r.content, lacks);
  CHECK(ToolDetails(r).GetString("script_stop") == stop);
}

pid_t FindWorkerPid() {
  const auto ch =
      ReadFileToString("/proc/" + std::to_string(::getpid()) + "/task/" +
                       std::to_string(::gettid()) + "/children");
  if (!ch) return -1;
  const std::string_view t = *ch;
  for (std::size_t p = 0U; p < t.size();) {
    while (p < t.size() && (t[p] == ' ' || t[p] == '\n' || t[p] == '\t')) ++p;
    const std::size_t s = p;
    while (p < t.size() && t[p] >= '0' && t[p] <= '9') ++p;
    if (p == s) break;
    pid_t pid = -1;
    const auto [ptr, ec] = std::from_chars(t.data() + s, t.data() + p, pid);
    if (ec != std::errc{} || ptr != t.data() + p || pid <= 1) continue;
    const auto cmd =
        ReadFileToString("/proc/" + std::to_string(pid) + "/cmdline");
    if (cmd && cmd->find("--internal-codemode-worker") != std::string::npos)
      return pid;
  }
  return -1;
}

bool IsPidGone(pid_t pid) {
  return pid <= 0 || (::kill(pid, 0) == -1 && errno == ESRCH);
}

void WaitPidThen(EventLoop& loop, const std::string& pf,
                 std::optional<std::vector<ToolOutcome>>& outs,
                 std::optional<pid_t>& found, std::function<void()> cb) {
  const auto dl = EventLoop::Now() + 5s;
  auto poll = std::make_shared<std::function<void()>>();
  *poll = [&, pf, dl, poll, cb = std::move(cb)]() mutable {
    found = ReadPidFile(pf);
    if (found || EventLoop::Now() >= dl || outs) {
      auto self = poll;
      auto fn = std::move(cb);
      *self = nullptr;
      fn();
      return;
    }
    (void)loop.ScheduleTimerAfter(10ms, *poll);
  };
  (void)loop.ScheduleTimerAfter(10ms, *poll);
}

}  // namespace

TEST_CASE("Codemode: schema, selection, validation, pure JS, and lockdown") {
  SUBCASE("schema, selection filters, and invalid argument rejection") {
    using S = std::vector<std::string>;
    ToolHarness def;
    CHECK(def.pipeline.HasTool("codemode"));
    CHECK(def.HasActive("codemode"));
    CHECK(FindToolSchema(def.pipeline, "codemode").has_value());
    for (std::string_view t :
         {"read", "bash", "edit", "write", "grep", "find"}) {
      CAPTURE(t);
      CHECK(def.HasActive(t));
      const auto s = FindToolSchema(def.pipeline, t);
      REQUIRE(s.has_value());
      CheckLacks(s->description, "Codemode:");
    }
    CHECK_FALSE(BuiltinToolPromptSnippet("codemode").empty());

    // Explicitly opted-out codemode with mode = kOnly leaves direct tools
    // untouched.
    ToolHarness inactive_only{{.codemode = {.mode = CodemodeMode::kOnly},
                               .selection = {.cli_tools = S{"-codemode"}}}};
    CHECK_FALSE(inactive_only.HasActive("codemode"));
    CHECK(FindToolSchema(inactive_only.pipeline, "read").has_value());
    CHECK(FindToolSchema(inactive_only.pipeline, "bash").has_value());
    CheckLacks(FindToolSchema(inactive_only.pipeline, "read")->description,
               "Codemode:");

    ToolHarness h{{.selection = {.cli_tools = S{"+codemode"}}}};
    h.Register(MakeStaticDynamicTool(
        "acme.widget-inspect", "ok", ToolExposure::kDirect, true, std::nullopt,
        "Inspect widget status.", R"({"type":"object"})",
        R"({"type":"object","properties":{"id":{"type":"string"},"count":{"type":"integer"}},"required":["id"]})"));
    h.Register(MakeStaticDynamicTool("plain_direct", "ok",
                                     ToolExposure::kDirect, true, std::nullopt,
                                     "Plain direct tool."));
    h.Register(MakeStaticDynamicTool("model_only_ctrl", "ok",
                                     ToolExposure::kModelOnly, true,
                                     std::nullopt, "Model-only control tool."));
    CHECK(h.HasActive("codemode"));
    const auto sc = FindToolSchema(h.pipeline, "codemode");
    REQUIRE(sc.has_value());
    CHECK_FALSE(sc->description.empty());
    CheckLacks(sc->description, "Codemode:");
    CheckContainsAll(sc->description,
                     {"\"max_output_tokens\": 10000", "// @options:",
                      "tools.read(", "tools.read_many(", "tools.edit_many(",
                      "tools.bash(", "batch(", "store(", "load(", "ENV"});
    CheckLacks(sc->description, "4000");
    // Mode = "on": core built-in tools (including bash) skip redundant
    // Codemode: decoration, while non-built-in dynamic tools with output
    // schemas still carry Codemode: return hints.
    for (std::string_view t :
         {"read", "bash", "edit", "write", "find", "grep"}) {
      CAPTURE(t);
      const auto s = FindToolSchema(h.pipeline, t);
      REQUIRE(s.has_value());
      CheckLacks(s->description, "Codemode:");
    }
    const auto acme_on = FindToolSchema(h.pipeline, "acme.widget-inspect");
    REQUIRE(acme_on.has_value());
    CheckContainsAll(acme_on->description,
                     {"Codemode: `tools.acme_widget_inspect(args)` resolves to",
                      "id", "count?"});
    const auto plain_on = FindToolSchema(h.pipeline, "plain_direct");
    REQUIRE(plain_on.has_value());
    CheckLacks(plain_on->description, "Codemode:");
    // Model-only tools (model_only_ctrl) never receive Codemode: hints and
    // cannot be called from scripts.
    const auto mo_on = FindToolSchema(h.pipeline, "model_only_ctrl");
    REQUIRE(mo_on.has_value());
    CheckLacks(mo_on->description, "Codemode:");
    const auto mo_res = h.CodeJson(R"JS(
      let blocked = false;
      try { await tools.model_only_ctrl({}); } catch (e) { blocked = /Unknown tool|model-only/i.test(String(e)); }
      let descRejected = false;
      try { await describeTool("model_only_ctrl"); } catch (_) { descRejected = true; }
      return {
        blocked,
        descRejected,
        inAll: ALL_TOOLS.some(t => t.name === "model_only_ctrl")
      };
    )JS");
    CHECK(mo_res.GetBool("blocked") == true);
    CHECK(mo_res.GetBool("descRejected") == true);
    CHECK(mo_res.GetBool("inAll") == false);

    // Mode = "only": callable direct tools omitted from top-level ToolSchemas,
    // listed inside codemode's description, while model-only tools stay
    // declared directly and scripts can still invoke hidden direct tools.
    ToolHarness only_h{{.codemode = {.mode = CodemodeMode::kOnly},
                        .selection = {.implicit_activate_codemode = true}}};
    only_h.Register(MakeStaticDynamicTool(
        "direct_dyn_only", "dyn-reply", ToolExposure::kDirect, true,
        std::nullopt, "Direct dynamic tool."));
    only_h.Register(
        MakeStaticDynamicTool("model_only_ctrl", "ok", ToolExposure::kModelOnly,
                              true, std::nullopt, "Model-only control tool."));
    CHECK(only_h.HasActive("codemode"));
    const auto only_schemas = only_h.pipeline.ToolSchemas();
    CHECK(FindToolSchema(only_h.pipeline, "codemode").has_value());
    CHECK_FALSE(FindToolSchema(only_h.pipeline, "ask_user").has_value());
    CHECK_FALSE(FindToolSchema(only_h.pipeline, "update_todo").has_value());
    CHECK_FALSE(FindToolSchema(only_h.pipeline, "propose_plan").has_value());
    CHECK(FindToolSchema(only_h.pipeline, "model_only_ctrl").has_value());
    CHECK(only_schemas.size() == 2U);
    for (std::string_view hidden_direct :
         {"read", "bash", "edit", "write", "grep", "find", "direct_dyn_only"}) {
      CAPTURE(hidden_direct);
      CHECK(only_h.HasActive(hidden_direct));
      CHECK_FALSE(FindToolSchema(only_h.pipeline, hidden_direct).has_value());
    }
    const auto sc_only = FindToolSchema(only_h.pipeline, "codemode");
    REQUIRE(sc_only.has_value());
    CHECK(sc_only->description == sc->description);
    const std::string only_sec = only_h.pipeline.RenderCodemodeSection();
    CheckContainsAll(
        only_sec, {"read(", "bash(", "direct_dyn_only(", "structured?: boolean",
                   "lines", "entries", "next_offset", "truncated"});
    CheckLacks(only_sec, "model_only_ctrl(");
    only_h.Write("mode_only.txt", "hello-only");
    const auto only_run = only_h.CodeJson(R"JS(
      const txt = await tools.read({ path: "mode_only.txt", structured: true });
      const dyn = await tools.direct_dyn_only({});
      return { line: txt.lines[0], dyn };
    )JS");
    CHECK(only_run.GetString("line") == "hello-only");
    CHECK(only_run.GetString("dyn") == "dyn-reply");

    const auto p = ParseJson(sc->parameters_json);
    CHECK(p.GetString("type") == "object");
    CHECK(p.GetBool("additionalProperties") == false);
    const auto& props = RequireField(p, "properties");
    REQUIRE(props.AsObject() != nullptr);
    // Exposed schema stays minimal (only `code`); per-call options travel via
    // `// @options: {...}` while JSON fields remain accepted for compatibility.
    CHECK(props.AsObject()->size() == 1U);
    CHECK(RequireField(props, "code").GetString("type") == "string");
    CHECK(CodemodeConfig{}.inline_budget == 0U);
    CHECK(CodemodeConfig{}.max_output_est_tokens == 10'000U);
    CHECK(CodemodeConfig{}.max_output_chars == 40'000U);
    const auto& req = RequireArray(p, "required", 1U);
    REQUIRE(req[0].AsString() != nullptr);
    CHECK(*req[0].AsString() == "code");
    REQUIRE(sc->openai_lark_grammar.has_value());
    CheckContainsAll(
        *sc->openai_lark_grammar,
        {"start: options_source | plain_source",
         "options_source: options_line NEWLINE plain_source",
         "plain_source: (HWS? NEWLINE)* HWS? CODE_LINE (NEWLINE HWS? "
         "CODE_LINE?)*",
         R"(OPTIONS_PREFIX: "// @options:")",
         R"LARK(OPTION_KEY: /"(timeout_ms|max_output_tokens)"/)LARK",
         "POS_INT: /[1-9][0-9]{0,9}/", "CODE_LINE:"});
    CheckLacks(*sc->openai_lark_grammar, "plain_source: SOURCE");
    CheckLacks(*sc->openai_lark_grammar, R"(SOURCE: /[\s\S]+/)");
    const auto read_sc = FindToolSchema(h.pipeline, "read");
    REQUIRE(read_sc.has_value());
    CHECK_FALSE(read_sc->openai_lark_grammar.has_value());

    ToolHarness cfg_opt_in{
        {.selection = {.settings_default_tools = S{"+codemode"}}}};
    CHECK(cfg_opt_in.HasActive("codemode"));
    CHECK(FindToolSchema(cfg_opt_in.pipeline, "codemode").has_value());

    for (const auto& [lbl, sel] :
         std::vector<std::pair<const char*, ToolSelectionOptions>>{
             {"exclude_tools",
              {.exclude_tools = {"codemode"},
               .settings_default_tools = S{"+codemode"}}},
             {"no_builtin_tools", {.no_builtin_tools = true}},

             {"no_tools", {.no_tools = true}},
             {"cli_minus",
              {.cli_tools = S{"-codemode"},
               .settings_default_tools = S{"+codemode"}}},
             {"settings_default",
              {.settings_default_tools = S{"read", "bash"}}},
             {"implicit_blocked_no_tools",
              {.no_tools = true, .implicit_activate_codemode = true}},
             {"implicit_blocked_no_builtin",
              {.no_builtin_tools = true, .implicit_activate_codemode = true}},
             {"implicit_blocked_exclude",
              {.exclude_tools = {"codemode"},
               .implicit_activate_codemode = true}},
             {"implicit_blocked_cli_minus",
              {.cli_tools = S{"-codemode"},
               .implicit_activate_codemode = true}}}) {
      CAPTURE(lbl);
      ToolHarness fh{{.selection = sel}};
      CHECK_FALSE(fh.HasActive("codemode"));
      CHECK_FALSE(FindToolSchema(fh.pipeline, "codemode").has_value());
      if (std::string_view{lbl} == "cli_minus") CHECK(fh.HasActive("read"));
    }
    for (std::string_view bad :
         {R"({})", R"({"code":""})", R"({"code":"   \n\t "})",
          R"({"code":"return 1","timeout_ms":0})",
          R"({"code":"return 1","max_output_tokens":0})",
          R"({"code":"return 1","unknown_flag":true})"}) {
      CAPTURE(bad);
      const auto o = h.CodeRaw(std::string{bad});
      CHECK_FALSE(o.success);
      CHECK(o.error.code == ErrorCode::kToolValidationFailed);
    }
  }

  SUBCASE("pure JS return, await, text, console, exit, and scheduling") {
    ToolHarness h;
    const auto r1 = h.Code(
        "const a=await Promise.resolve(20);"
        "const [b,c]=await "
        "Promise.all([Promise.resolve(12),Promise.resolve(10)]);"
        "return {sum:a+b+c,label:'ok'};");
    CHECK(r1.success);
    CHECK(r1.content.starts_with("[codemode completed in "));
    CheckContainsAll(r1.content, {"\"sum\": 42", "\"label\": \"ok\""});
    CHECK(ToolDetails(r1).GetString("script_stop") == "completed");
    const auto empty = h.Code("const x = 1 + 1;");
    CHECK(empty.success);
    CHECK(StripCodemodeHeader(empty.content) == "(no output)");

    const auto rt = h.Code(
        R"(text("first item"); text({ count: 3 }); return "final return";)");
    CHECK(rt.success);
    const auto p1 = rt.content.find("first item"),
               p2 = rt.content.find("\"count\": 3"),
               p3 = rt.content.find("final return");
    REQUIRE(p1 != std::string::npos);
    REQUIRE(p2 != std::string::npos);
    REQUIRE(p3 != std::string::npos);
    CHECK(p1 < p2);
    CHECK(p2 < p3);

    const auto rc = h.Code(
        "console.log('m-log',1);console.info('m-info');console.warn('m-warn');"
        "console.error('m-error');console.debug('m-debug');text('primary-body')"
        ";");
    CHECK(rc.success);
    const auto body = rc.content.find("primary-body"),
               open = rc.content.find("<console_output>"),
               close = rc.content.find("</console_output>");
    REQUIRE(body != std::string::npos);
    REQUIRE(open != std::string::npos);
    REQUIRE(close != std::string::npos);
    CHECK(body < open);
    CHECK(open < close);
    CheckContainsAll(std::string_view{rc.content}.substr(open, close - open),
                     {"m-log 1", "m-info", "m-warn", "m-error", "m-debug"});

    const auto re = h.Code(
        "text('before-exit');console.log('log-before-exit');"
        "try{exit();}catch(e){text('caught-exit-bug');}"
        "text('after-exit-bug');return 'return-after-exit-bug';");
    CHECK(re.success);
    CheckContainsAll(re.content, {"before-exit", "log-before-exit"});
    CheckContainsNone(re.content, {"caught-exit-bug", "after-exit-bug",
                                   "return-after-exit-bug"});
    const auto red = ToolDetails(re);
    CHECK(red.GetString("script_stop") == "completed");
    CHECK(red.GetBool("exited_early") == true);

    h.Write("a.txt", "hello\n");
    std::vector<std::string> evs;
    h.pipeline.SetExecutionObserver([&](const auto& req, Phase ph) {
      evs.push_back(req.id + (ph == Phase::kStarted ? ":start" : ":finish"));
    });
    const auto outs = h.Batch(
        {{.id = "r1", .name = "read", .arguments = R"({"path":"a.txt"})"},
         {.id = "cm",
          .name = "codemode",
          .arguments = MakeCodeArgs("return 'serial';")},
         {.id = "r2", .name = "read", .arguments = R"({"path":"a.txt"})"}});
    REQUIRE(outs.size() == 3U);
    for (const auto& o : outs) CHECK(o.success);
    CHECK(evs == std::vector<std::string>{"r1:start", "r1:finish", "cm:start",
                                          "cm:finish", "r2:start",
                                          "r2:finish"});
  }

  SUBCASE("sandbox lockdown, frozen intrinsics, BigInt, circular, and errors") {
    ToolHarness h;
    const auto lock = h.CodeJson(R"JS(
      const th=f=>{try{f();return false;}catch(_){return true;}};
      let dynImp=false; try{await import("os");}catch(_){dynImp=true;}
      return {
        noEval:typeof eval==="undefined", noFn:th(()=>new Function("return 1")),
        noFnP:th(()=>(function(){}).constructor("return 1")),
        noAFn:th(()=>(async()=>{}).constructor("return 1")),
        noGFn:th(()=>(function*(){}).constructor("return 1")),
        noWR:typeof WeakRef==="undefined", noFR:typeof FinalizationRegistry==="undefined",
        noST:typeof setTimeout==="undefined", noSI:typeof setInterval==="undefined",
        noFetch:typeof fetch==="undefined", noReq:typeof require==="undefined",
        noProc:typeof process==="undefined", noStd:typeof std==="undefined",
        noOs:typeof os==="undefined", dynImp,
        pureJs:new Map([["k",1]]).get("k")===1 && new Set([1,2]).size===2 &&
          new Uint8Array([7])[0]===7 && (2n**10n)===1024n && /abc/.test("zabc") &&
          new Proxy({x:9},{}).x===9 && typeof new Date(0).toISOString()==="string"};
    )JS");
    CheckAllBoolFieldsTrue(lock, 16U);

    const auto frz = h.Code(R"JS(
      const te=f=>{try{f();return false;}catch(e){return e instanceof TypeError;}};
      const gp=Object.getPrototypeOf, fr=Object.isFrozen;
      const obj={}; obj.toString=()=>"ok";
      const err=new Error("boom"); err.name="CustomErr";
      class SubErr extends Error{constructor(m){super(m);this.name="SubErr";}}
      const sub=new SubErr("sub-boom");
      const unfrozen=Object.getOwnPropertyNames(globalThis).filter(n=>{
        if(n==="globalThis"||n==="tools") return false;
        const v=globalThis[n]; if(!v||(typeof v!=="object"&&typeof v!=="function")) return false;
        const d=Object.getOwnPropertyDescriptor(v,"prototype");
        const p=d&&"value" in d?d.value:undefined;
        return p&&(typeof p==="object"||typeof p==="function")&&!fr(p);
      });
      const cyc={label:"loop",count:42n}; cyc.self=cyc;
      text(cyc); console.log("bigint:",99n);
      const ai=gp([][Symbol.iterator]()), gi=gp(gp((function*(){})()));
      const agi=gp(gp((async function*(){})()));
      return {
        g:fr(globalThis), obj:fr(Object.prototype), arr:fr(Array.prototype),
        prm:fr(Promise.prototype), fn:fr(Function.prototype), err:fr(Error.prototype),
        wm:fr(WeakMap.prototype), ws:fr(WeakSet.prototype), ae:fr(AggregateError.prototype),
        ie:typeof InternalError==="undefined"||fr(InternalError.prototype),
        ai:fr(ai), it:fr(gp(ai)), gi:fr(gi), agi:fr(agi), aii:fr(gp(agi)),
        allG:unfrozen.length===0,
        pObj:te(()=>{Object.prototype.p=1;}), pArr:te(()=>{Array.prototype.push=1;}),
        pPrm:te(()=>{Promise.prototype.then=1;}), pWm:te(()=>{WeakMap.prototype.get=1;}),
        pWs:te(()=>{WeakSet.prototype.add=1;}), pGl:te(()=>{globalThis.x=1;}),
        pCon:te(()=>{console.log=1;}),
        iStr:obj.toString()==="ok", iErr:err.name==="CustomErr",
        iSub:sub.name==="SubErr"&&sub.message==="sub-boom",
        ta:fr(gp(Uint8Array.prototype)), afc:fr(gp(async function(){}).constructor),
        gfc:fr(gp(function*(){}).constructor), agfc:fr(gp(async function*(){}).constructor),
        si:fr(gp(""[Symbol.iterator]())), mi:fr(gp((new Map())[Symbol.iterator]())),
        sei:fr(gp((new Set())[Symbol.iterator]())), ri:fr(gp("".matchAll(/a/g))),
        tThen:tools.then===undefined, tJson:tools.toJSON===undefined,
        tSet:te(()=>{tools.x=1;}), tDel:te(()=>{delete tools.read;}),
        tDef:te(()=>{Object.defineProperty(tools,"x",{value:1});}),
        tPro:te(()=>{Object.setPrototypeOf(tools,{});})};
    )JS");
    REQUIRE(frz.success);
    CheckContainsAll(frz.content,
                     {"[Circular]", "\"42n\"", "[log] bigint: 99"});
    constexpr std::string_view kMk = "==> text 2/2 <==\n";
    const auto m = frz.content.find(kMk);
    REQUIRE(m != std::string::npos);
    const auto s = m + kMk.size(),
               e = frz.content.find("\n\n<console_output>", s);
    REQUIRE(e != std::string::npos);
    CheckAllBoolFieldsTrue(
        ParseJson(std::string_view{frz.content}.substr(s, e - s)), 40U);

    struct ErrCase {
      const char *lbl, *code, *loc;
      // Own the needles: an initializer_list member would dangle once the
      // ErrCase temporaries die at the end of the vector's init expression
      // (gcc-14 reused the stack and ASan flagged stack-use-after-scope).
      std::vector<std::string_view> has;
    };
    for (const auto& tc : std::vector<ErrCase>{
             {"syntax",
              "const a=1;\nconst b=2;\nconst c=3;\nconst broken=;\n",
              "codemode.js:4",
              {"SyntaxError"}},
             {"runtime_l1",
              "throw new Error('line1-boom');",
              "codemode.js:1",
              {"line1-boom", "side effects are not undone"}},
             {"async",
              "function helper(){\n  throw new Error('async-boom');\n}\n"
              "text('partial-before-throw');\nconsole.warn('warn-before-throw')"
              ";\n"
              "await Promise.resolve();\nhelper();\n",
              "codemode.js:2",
              {"async-boom", "codemode.js:7", "partial-before-throw",
               "warn-before-throw"}},
             {"proto_mutate",
              "const x=1;\nObject.prototype.toString=()=>'hijack';\n",
              "codemode.js:2",
              {"TypeError"}}}) {
      CAPTURE(tc.lbl);
      const auto r = h.Code(tc.code);
      CAPTURE(r.content);
      CHECK_FALSE(r.success);
      CHECK(r.error.code == ErrorCode::kToolExecutionFailed);
      CHECK(r.error_presentation == TEP::kToolRenderedBody);
      CheckCleanFrames(r.content, tc.loc);
      for (const std::string_view n : tc.has) {
        CAPTURE(n);
        CHECK(r.content.find(n) != std::string_view::npos);
      }
    }

    CheckStop(h.Code("await new Promise(() => {});"),
              ErrorCode::kToolExecutionFailed, "stalled");
    for (std::string_view code :
         {"while (true) {}", "while (true) { await null; }"}) {
      CAPTURE(code);
      CheckStop(h.Code(code, "cm_to", std::uint64_t{150}), ErrorCode::kTimeout,
                "timed_out");
    }
  }
}

TEST_CASE("Codemode: nested bridge, visibility, concurrency, MCP, and bash") {
  SUBCASE("built-ins, observer isolation, Proxy aliases, and visibility") {
    std::vector<std::string> oex, oout;
    ToolHarness h{
        {.selection = {.cli_tools =
                           std::vector<std::string>{"+grep", "+find", "+ls"}},
         .observer =
             [&](const auto& r, Phase p) {
               oex.push_back(r.name +
                             (p == Phase::kStarted ? ":start" : ":finish"));
             },
         .output_observer =
             [&](const auto& c) {
               oout.push_back(c.tool_name + ":" + c.text);
             }}};
    h.Write("seed.txt", "alpha line\nbeta target\ngamma line\n");
    const auto out = h.CodeJson(R"(
      const initial = await tools.read({ path: "seed.txt" });
      await tools.write({ path: "sub/created.txt", content: "hello world\nsecond line\n" });
      await tools.edit({ path: "sub/created.txt", edits: [{ old_text: "hello world", new_text: "hello codemode" }] });
      return { initial, edited: await tools.read({ path: "sub/created.txt" }),
        grepped: await tools.grep({ pattern: "codemode" }),
        found: await tools.find({ pattern: "*.txt" }),
        listed: await tools.ls({ path: "sub" }),
        sh: await tools.bash({ command: "echo nested-stdout-secret" }) };
    )");
    for (const auto& [k, v] :
         std::array<std::pair<const char*, const char*>, 5>{
             {{"initial", "beta target"},
              {"edited", "hello codemode"},
              {"grepped", "created.txt"},
              {"found", "seed.txt"},
              {"listed", "created.txt"}}}) {
      CAPTURE(k);
      CheckHas(out.GetString(k).value_or(""), v);
    }
    CHECK(h.ReadDisk("sub/created.txt") == "hello codemode\nsecond line\n");
    CHECK(oex == std::vector<std::string>{"codemode:start", "codemode:finish"});
    CHECK(oout.empty());

    ToolHarness p;
    auto reg = [&](std::string name, std::string tag) {
      p.Register(
          {.schema = {.name = std::move(name),
                      .description = "echo",
                      .parameters_json = R"({"type":"object"})"},
           .read_only = true,
           .start = [t = std::move(tag)](const auto& r, auto d) -> AsyncOp {
             d(DynamicToolResult{.content = t + ":" + r.arguments});
             return {};
           }});
    };
    reg("svc-alpha.get", "first");
    reg("svc_alpha-get", "second");
    reg("9digits-tool", "num");
    const auto po = p.CodeJson(R"(
      let mut=false, tte=false, tmsg="", mmsg="";
      try{tools.injected=()=>{};}catch(e){mut=e instanceof TypeError;}
      try{void tools.raed;}catch(e){tte=e instanceof TypeError;tmsg=String(e.message||e);}
      try{void tools.svc_alpha_gte;}catch(e){mmsg=String(e.message||e);}
      return {viaJs:await tools.svc_alpha_get({k:1}), viaRaw1:await tools["svc-alpha.get"]({k:2}),
        viaRaw2:await tools["svc_alpha-get"]({k:3}), viaNumJs:await tools._9digits_tool({k:4}),
        viaNumRaw:await tools["9digits-tool"]({k:5}), mut, tte, tmsg, mmsg};
    )");
    for (const auto& [k, pfx] :
         std::array<std::pair<const char*, const char*>, 5>{
             {{"viaJs", "first:"},
              {"viaRaw1", "first:"},
              {"viaRaw2", "second:"},
              {"viaNumJs", "num:"},
              {"viaNumRaw", "num:"}}}) {
      CAPTURE(k);
      CHECK(po.GetString(k).value_or("").starts_with(pfx));
    }
    CheckAllTrue(po, {"mut", "tte"});
    CheckHas(po.GetString("tmsg").value_or(""), "read");
    CheckHas(po.GetString("mmsg").value_or(""), "svc_alpha_get");

    ToolHarness v{
        {.selection = {.cli_tools = std::vector<std::string>{"-edit"},
                       .exclude_tools = {"write", "grep", "mcp__blocked__*"}}}};
    v.Register(MakeStaticDynamicTool("custom_model_only", "ok",
                                     ToolExposure::kModelOnly));
    v.Register(
        MakeStaticDynamicTool("custom_hidden", "ok", ToolExposure::kHidden));
    McpConfig cfg;
    auto def = MakeFakeStdioMcpServer("def", "normal", ToolExposure::kDeferred);
    def.tool_exposure.emplace_back("fail_tool", ToolExposure::kHidden);
    cfg.servers = {
        std::move(def),
        MakeFakeStdioMcpServer("blocked", "normal", ToolExposure::kDeferred)};
    auto host = StartMcpHostSync(v.loop, v.pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK_FALSE(FindToolSchema(v.pipeline, "mcp__def__echo").has_value());
    const auto vo = v.CodeJson(R"(
      const blk=n=>{try{void tools[n];return false;}catch(e){return e instanceof TypeError;}};
      return {res:await tools.mcp__def__echo({text:"hello-deferred"}),
        b:{cm:blk("codemode"),ts:blk("tool_search"),mo:blk("custom_model_only"),
           hd:blk("custom_hidden"),mh:blk("mcp__def__fail_tool"),
           wr:blk("write"),ed:blk("edit"),bl:blk("mcp__blocked__echo"),gr:blk("grep")}};
    )");
    CHECK_FALSE(FindToolSchema(v.pipeline, "mcp__def__echo").has_value());
    CheckHas(vo.GetString("res").value_or(""), "hello-deferred");
    CheckAllBoolFieldsTrue(RequireField(vo, "b"), 9U);
    host->Stop();

    ToolHarness fl;
    fl.Register({.schema = {.name = "flip_hide",
                            .parameters_json = R"({"type":"object"})"},
                 .read_only = false,
                 .start = [&](const auto&, auto d) -> AsyncOp {
                   (void)fl.pipeline.UpdateToolExposure("ephemeral_tool",
                                                        ToolExposure::kHidden);
                   (void)fl.pipeline.UpdateToolExposure(
                       "promoted_model_only", ToolExposure::kModelOnly);
                   d(DynamicToolResult{.content = "flipped"});
                   return {};
                 }});
    fl.Register(MakeStaticDynamicTool("ephemeral_tool", "ran"));
    fl.Register(MakeStaticDynamicTool("promoted_model_only", "ran"));
    const auto fo = fl.CodeJson(R"(
      const fnH=tools.ephemeral_tool, fnM=tools.promoted_model_only;
      const before=await fnH({}); await tools.flip_hide({});
      let hErr="", mErr="";
      try{await fnH({});}catch(e){hErr=String(e.message||e);}
      try{await fnM({});}catch(e){mErr=String(e.message||e);}
      return {before, hErr, mErr};
    )");
    CHECK(fo.GetString("before") == "ran");
    CheckHas(fo.GetString("hErr").value_or(""), "hidden");
    CheckHas(fo.GetString("mErr").value_or(""), "model-only");
  }

  SUBCASE("normalized aliases report ambiguity instead of rerouting") {
    ToolHarness a;
    auto reg = [&](std::string name, std::string tag) {
      a.Register(
          {.schema = {.name = std::move(name),
                      .description = "echo",
                      .parameters_json = R"({"type":"object"})"},
           .read_only = true,
           .start = [t = std::move(tag)](const auto&, auto d) -> AsyncOp {
             d(DynamicToolResult{.content = t});
             return {};
           }});
    };
    reg("alpha.one", "dotted");
    reg("alpha_one", "plain");
    reg("svc__fooBar", "svc-camel");
    reg("svc__foo_bar", "svc-snake");
    McpConfig cfg;
    cfg.servers = {
        MakeFakeStdioMcpServer("acme", "normal", ToolExposure::kDeferred),
        MakeFakeStdioMcpServer("Acme", "normal", ToolExposure::kDeferred)};
    auto host = StartMcpHostSync(a.loop, a.pipeline, cfg);
    REQUIRE(host.has_value());
    a.pipeline.SetPendingNamespaceHooks(
        []() -> std::vector<std::string> { return {"pend", "Pend", "PEND"}; },
        [&](std::string_view ns,
            std::move_only_function<void(bool)> done) -> AsyncOp {
          if (ns == "pend") {
            a.Register({
                .schema = {.name = "mcp__pend__ping",
                           .description = "pending ping",
                           .parameters_json = R"({"type":"object"})"},
                .exposure = ToolExposure::kCodemode,
                .tool_namespace = ToolNamespace{.name = "mcp__pend"},
                .read_only = true,
                .start = [](const auto&, auto d) -> AsyncOp {
                  d(DynamicToolResult{.content = "pend-ok"});
                  return {};
                },
            });
          }
          if (done) done(ns == "pend");
          return {};
        });
    const auto out = a.CodeJson(R"(
      let amb="", nsAmb="", nsNormAmb="", nsMemAmb="", pendTie="";
      try { void tools.ALPHA_ONE; } catch(e) { amb = String(e.message||e); }
      try { void tools.acme.echo; } catch(e) { nsAmb = String(e.message||e); }
      try { void tools.acme.ECHO; } catch(e) { nsNormAmb = String(e.message||e); }
      try { void tools.svc.FOO_BAR; } catch(e) { nsMemAmb = String(e.message||e); }
      try { void tools.pe_nd.ping; } catch(e) { pendTie = String(e.message||e); }
      return {amb, nsAmb, nsNormAmb, nsMemAmb, pendTie,
        plain: await tools.alpha_one({}),
        dotted: await tools["alpha.one"]({}),
        svcSnake: await tools.svc.foo_bar({}),
        svcCamel: await tools.svc.fooBar({}),
        nsExact: await tools.mcp__acme__echo({text:"hi"}),
        pendExact: await tools.pend.ping({})};
    )");
    CheckHas(out.GetString("amb").value_or(""), "ambiguous");
    CheckHas(out.GetString("amb").value_or(""), "alpha.one");
    CheckHas(out.GetString("amb").value_or(""), "alpha_one");
    CheckHas(out.GetString("nsAmb").value_or(""), "ambiguous");
    CheckHas(out.GetString("nsAmb").value_or(""), "mcp__acme__echo");
    CheckHas(out.GetString("nsAmb").value_or(""), "mcp__Acme__echo");
    CheckHas(out.GetString("nsNormAmb").value_or(""), "ambiguous");
    CheckHas(out.GetString("nsNormAmb").value_or(""), "mcp__acme__echo");
    CheckHas(out.GetString("nsNormAmb").value_or(""), "mcp__Acme__echo");
    CheckHas(out.GetString("nsMemAmb").value_or(""), "ambiguous");
    CheckHas(out.GetString("nsMemAmb").value_or(""), "fooBar");
    CheckHas(out.GetString("nsMemAmb").value_or(""), "foo_bar");
    CheckHas(out.GetString("pendTie").value_or(""), "ambiguous");
    CheckHas(out.GetString("pendTie").value_or(""), "mcp__pend");
    CheckHas(out.GetString("pendTie").value_or(""), "mcp__Pend");
    CheckHas(out.GetString("pendTie").value_or(""), "mcp__PEND");
    CHECK(out.GetString("plain") == "plain");
    CHECK(out.GetString("dotted") == "dotted");
    CHECK(out.GetString("svcSnake") == "svc-snake");
    CHECK(out.GetString("svcCamel") == "svc-camel");
    CheckHas(out.GetString("nsExact").value_or(""), "hi");
    CHECK(out.GetString("pendExact") == "pend-ok");
    host->Stop();
  }

  SUBCASE("bounded concurrency, write serialization, call cap, and big IPC") {
    ToolHarness h{{.codemode = {.max_concurrent_nested_calls = 3U}}};
    std::size_t rc = 0, rp = 0, wc = 0, wp = 0;
    std::vector<std::string> wlog;
    h.Register(MakeDelayedTool(
        h.loop, "slow_ro", 25ms, "ro", true, false,
        [&](const auto&) { rp = std::max(rp, ++rc); },
        [&](const auto&) { --rc; }, [&] { --rc; }));
    h.Register(MakeDelayedTool(
        h.loop, "slow_rw", 15ms, "rw", false, false,
        [&](const auto& r) {
          wp = std::max(wp, ++wc);
          wlog.push_back("start:" + r.arguments);
        },
        [&](const auto& r) {
          wlog.push_back("end:" + r.arguments);
          --wc;
        },
        [&] { --wc; }));
    const auto out = h.CodeJson(R"(
      const ro=await Promise.all([1,2,3,4,5,6,7].map(i=>tools.slow_ro({i})));
      const rw=await Promise.all([1,2,3].map(i=>tools.slow_rw({i})));
      await Promise.all([
        tools.write({path:"seq.txt",content:"v1\n"}),
        tools.edit({path:"seq.txt",edits:[{old_text:"v1",new_text:"v2"}]}),
        tools.edit({path:"seq.txt",edits:[{old_text:"v2",new_text:"v3"}]})]);
      return {roCount:ro.length, rwCount:rw.length, finalFile:await tools.read({path:"seq.txt"})};
    )");
    CHECK(rp == 3U);
    CHECK(wp == 1U);
    CHECK(wlog == std::vector<std::string>{
                      R"(start:{"i":1})", R"(end:{"i":1})", R"(start:{"i":2})",
                      R"(end:{"i":2})", R"(start:{"i":3})", R"(end:{"i":3})"});
    CheckIntFields(out, {{"roCount", 7}, {"rwCount", 3}});
    CheckHas(out.GetString("finalFile").value_or(""), "v3");

    ToolHarness cap{{.codemode = {.max_tool_calls = 4U}}};
    cap.Write("f.txt", "ok\n");
    const auto ok = cap.Code(
        R"(for(let i=0;i<4;++i)await tools.read({path:"f.txt"});return "exactly-4-ok";)");
    CHECK(ok.success);
    CheckHas(ok.content, "exactly-4-ok");
    const auto ov = cap.Code(
        "text('before-cap');"
        "for(let i=0;i<6;++i){try{await "
        "tools.read({path:'f.txt'});}catch(_){text('caught-cap-bug');}}"
        "return 'sneaked-past-cap';");
    CheckStop(ov, ErrorCode::kToolExecutionFailed, "call_limit_exceeded",
              {"before-cap"}, {"caught-cap-bug", "sneaked-past-cap"});

    h.Register(MakeStaticDynamicTool("big_echo", std::string(140'000U, 'Z')));
    const auto big = h.CodeJson(
        "const pad=\"" + std::string(135'000U, 'A') +
        R"(";const got=await tools.big_echo({});return {padLen:pad.length,gotLen:got.length,endsZ:got.endsWith("ZZZ")};)");
    CheckIntFields(big, {{"padLen", 135'000}, {"gotLen", 140'000}});
    CHECK(big.GetBool("endsZ") == true);
  }

  SUBCASE("MCP structured output and nested bash contracts") {
    ToolHarness h;
    McpConfig cfg;
    cfg.servers = {
        MakeFakeStdioMcpServer("st", "structured", ToolExposure::kDeferred)};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
    REQUIRE(host.has_value());
    const auto out = h.CodeJson(R"(
      const okS=await tools.mcp__st__structured_ok({});
      const errS=await tools.mcp__st__structured_err({});
      const pt=await tools.mcp__st__plain_echo({hello:"world"});
      let pfErr=false, pfMsg="";
      try{await tools.mcp__st__plain_fail({});}catch(e){pfErr=e instanceof Error;pfMsg=String(e.message||e);}
      return {okSum:okS.sum, okItemsLen:okS.items.length, errOk:errS.ok, errCode:errS.code,
        plainIsString:typeof pt==="string", plainHasWorld:String(pt).includes("world"),
        plainFailIsError:pfErr, plainFailMsg:pfMsg};
    )");
    CheckIntFields(out, {{"okSum", 7}, {"okItemsLen", 2}, {"errCode", 422}});
    CHECK(out.GetBool("errOk") == false);
    CheckAllTrue(out, {"plainIsString", "plainHasWorld", "plainFailIsError"});
    CheckHas(out.GetString("plainFailMsg").value_or(""), "plain-boom");
    REQUIRE(
        h.Call("tool_search", R"({"query":"mcp__st__plain_echo"})").success);
    const auto top =
        h.Call("mcp__st__plain_echo", R"({"hello":"top"})", "mcp_top");
    CHECK(top.success);
    REQUIRE(top.structured_json.has_value());
    CheckHas(*top.structured_json, "top");
    host->Stop();

    ToolHarness bh{
        {.bash = {.termination_grace = 150ms, .orphan_pipe_drain = 80ms}},
        true};
    const auto bo = bh.CodeJson(R"(
      const ok=await tools.bash({command:"printf 'hello\\n'"});
      const em=await tools.bash({command:"true"});
      const nz=await tools.bash({command:"printf 'bad\\n'; exit 7"});
      const orp=await tools.bash({command:"(sleep 10 &) ; printf 'orphan-ok\\n'; exit 3"});
      let bgRej=false, toRej=false, toMsg="";
      try{await tools.bash({command:"echo hi",background:true});}catch(e){bgRej=e instanceof Error;}
      try{await tools.bash({command:"sleep 10",timeout:0.1});}catch(e){toRej=e instanceof Error;toMsg=String(e.message||e);}
      const med=await tools.bash({command:"head -c 120000 /dev/zero | tr '\\0' 'A'"});
      const big=await tools.bash({command:"head -c 1250000 /dev/zero | tr '\\0' 'B'"});
      const sp=big.spill_path?await tools.read({path:big.spill_path,limit:2}):"";
      return {okOutput:ok.output, okExit:ok.exit_code, okStop:ok.execution_stop,
        okTrunc:ok.truncated, okHasSpill:"spill_path" in ok, okWallType:typeof ok.wall_time_ms,
        emptyOutput:em.output, nonZeroOutput:nz.output, nonZeroExit:nz.exit_code,
        nonZeroStop:nz.execution_stop, orphanOutput:orp.output, orphanExit:orp.exit_code,
        orphanStop:orp.execution_stop, bgRej, toRej, toMsg, medLen:med.output.length,
        medTrunc:med.truncated, bigTrunc:big.truncated,
        bigHasSpill:typeof big.spill_path==="string"&&big.spill_path.length>0,
        spillOk:sp.includes("BBBB")};
    )");
    CheckStrFields(bo, {{"okOutput", "hello\n"},
                        {"okStop", "exited"},
                        {"okWallType", "number"},
                        {"emptyOutput", ""},
                        {"nonZeroOutput", "bad\n"},
                        {"nonZeroStop", "exited"},
                        {"orphanStop", "orphaned_pipe"}});
    CheckIntFields(bo, {{"okExit", 0},
                        {"nonZeroExit", 7},
                        {"orphanExit", 3},
                        {"medLen", 120000}});
    CheckBoolFields(bo, {{"okTrunc", false},
                         {"okHasSpill", false},
                         {"medTrunc", false},
                         {"bgRej", true},
                         {"toRej", true},
                         {"bigTrunc", true},
                         {"bigHasSpill", true},
                         {"spillOk", true}});
    CheckHas(bo.GetString("orphanOutput").value_or(""), "orphan-ok");
    CheckHas(bo.GetString("toMsg").value_or(""), "timed out");
  }
}

TEST_CASE("Codemode: structured read returns raw file lines and Read Cursor") {
  ToolHarness h;
  h.Write("tree/alpha.ts", "export function alpha() {\n  return 1;\n}\n");
  const auto out = h.CodeJson(R"JS(
    const first = await tools.read({
      path: "tree/alpha.ts", offset: 1, limit: 2, structured: true
    });
    const second = await tools.read({
      path: "tree/alpha.ts", offset: first.next_offset, limit: 2,
      structured: true
    });
    return { first, second };
  )JS");

  const auto& first = RequireField(out, "first");
  CheckStrFields(first, {{"path", "tree/alpha.ts"}, {"kind", "file"}});
  CheckUintFields(
      first, {{"total_lines", 3U}, {"start_line", 1U}, {"next_offset", 3U}});
  CHECK(first.GetBool("truncated") == true);
  const auto& first_lines = RequireArray(first, "lines", 2U);
  REQUIRE(first_lines[0].AsString() != nullptr);
  REQUIRE(first_lines[1].AsString() != nullptr);
  CHECK(*first_lines[0].AsString() == "export function alpha() {");
  CHECK(*first_lines[1].AsString() == "  return 1;");

  const auto& second = RequireField(out, "second");
  CheckStrFields(second, {{"path", "tree/alpha.ts"}, {"kind", "file"}});
  CheckUintFields(second, {{"total_lines", 3U}, {"start_line", 3U}});
  CHECK(second.GetBool("truncated") == false);
  CHECK_FALSE(second.Contains("next_offset"));
  const auto& second_lines = RequireArray(second, "lines", 1U);
  REQUIRE(second_lines[0].AsString() != nullptr);
  CHECK(*second_lines[0].AsString() == "}");
}

TEST_CASE("Codemode: structured read lists directory entries and cursors") {
  ToolHarness h;
  h.Write("tree/a.ts", "a\n");
  h.Write("tree/b.ts", "b\n");
  CreateDirectories(h.Path("tree/nested"));

  const auto out = h.CodeJson(R"JS(
    const first = await tools.read({
      path: "tree", limit: 2, structured: true
    });
    const second = await tools.read({
      path: "tree", offset: first.next_offset, structured: true
    });
    return { first, second };
  )JS");

  const auto& first = RequireField(out, "first");
  CheckStrFields(first, {{"path", "tree"}, {"kind", "directory"}});
  CheckUintFields(
      first, {{"total_entries", 3U}, {"start_entry", 1U}, {"next_offset", 3U}});
  CHECK(first.GetBool("truncated") == true);
  const auto& entries = RequireArray(first, "entries", 2U);
  CheckStrFields(entries[0], {{"name", "nested"}});
  CheckStrFields(entries[1], {{"name", "a.ts"}});
  CHECK(entries[0].GetBool("is_dir") == true);
  CHECK(entries[1].GetBool("is_dir") == false);

  const auto& second = RequireField(out, "second");
  CheckUintFields(second, {{"total_entries", 3U}, {"start_entry", 3U}});
  CHECK(second.GetBool("truncated") == false);
  CHECK_FALSE(second.Contains("next_offset"));
  const auto& remaining = RequireArray(second, "entries", 1U);
  CheckStrFields(remaining[0], {{"name", "b.ts"}});
  CHECK(remaining[0].GetBool("is_dir") == false);
}

TEST_CASE(
    "Codemode: structured read is opt-in and default read returns raw text") {
  ToolHarness h;
  h.Write("nested/value.txt", "alpha\nbeta\n");
  h.Write("nested/pkg.json", "{\"name\":\"pike\",\"lines\":2}\n");

  const auto out = h.CodeJson(R"JS(
    const implicit = await tools.read({ path: "nested/value.txt" });
    const explicitFalse = await tools.read({
      path: "nested/value.txt", structured: false
    });
    const parsed = JSON.parse(await tools.read({ path: "nested/pkg.json" }));
    return {
      implicit,
      explicitFalse,
      lineCount: implicit.split("\n").length,
      pkgName: parsed.name
    };
  )JS");
  CHECK(out.GetString("implicit") == "alpha\nbeta");
  CHECK(out.GetString("explicitFalse") == "alpha\nbeta");
  CHECK(out.GetInt64("lineCount") == 2);
  CHECK(out.GetString("pkgName") == "pike");

  // Direct top-level read emits raw lines without header or line-number arrows.
  const auto direct = h.Read(R"({"path":"nested/value.txt"})");
  REQUIRE(direct.success);
  CHECK(direct.content == "alpha\nbeta\n");
  CheckContainsNone(direct.content, {"File:", "\xE2\x86\x92"});

  const auto top_level =
      h.Read(R"({"path":"nested/value.txt","structured":true})");
  CHECK_FALSE(top_level.success);
  CHECK(top_level.error.code == ErrorCode::kToolValidationFailed);
  CheckLacks(FindToolSchema(h.pipeline, "read")->parameters_json, "structured");
}

TEST_CASE("Codemode: cancellation, limits, worker faults, spills, progress") {
  SUBCASE("cascading cancel, timeout/token/early-return bash reaping") {
    for (std::string_view mode : {"return", "exit", "throw"}) {
      CAPTURE(mode);
      ToolHarness h;
      bool hs = false, hc = false;
      h.Register(MakeDelayedTool(
          h.loop, "hang_ro", 30s, "late", true, false,
          [&](const auto&) { hs = true; }, {}, [&] { hc = true; }));
      h.Register(MakeDelayedTool(h.loop, "fast_ro", 20ms, "fast-ok", true));
      std::string s = "void tools.hang_ro({});\nawait tools.fast_ro({});\n";
      s += mode == "return" ? "return 'ended-early';"
           : mode == "exit" ? "text('exited-early');exit();"
                            : "throw new Error('early-throw');";
      const auto r = h.Code(s);
      CHECK(hs);
      CHECK(hc);
      if (mode == "throw") {
        CHECK_FALSE(r.success);
        CheckHas(r.content, "early-throw");
      } else {
        CHECK(r.success);
      }
    }

    ToolHarness h{
        {.bash = {.termination_grace = 150ms, .interrupt_settle_wait = 300ms}}};
    const std::string tpf = h.Path("timeout_child.pid");
    // Generous tool timeout: `sleep 30` still outlasts it, but slow process
    // spawn (sanitizer legs, loaded CI runners) must not win the race against
    // the child writing its pid file.
    CheckStop(h.Code("await tools.bash({command:\"echo $$ > '" + tpf +
                         "'; exec sleep 30\"});",
                     "cm_to", std::uint64_t{2500}),
              ErrorCode::kTimeout, "timed_out");
    const auto tpid = ReadPidFile(tpf);
    REQUIRE(tpid.has_value());
    CHECK(IsPidGone(*tpid));

    // Outer CancelToken + partial output & summary
    {
      const std::string pf = h.Path("cancel_child.pid");
      CancelSource cs;
      std::optional<std::vector<ToolOutcome>> outs;
      std::optional<pid_t> pid;
      const std::vector<ToolCallRequest> calls{
          {.id = "cm_cancel",
           .name = "codemode",
           .arguments = MakeCodeArgs(
               "await tools.write({path:'aborted_side.txt',content:'kept'});"
               "text('partial-before-abort');console.log('log-before-abort');"
               "await tools.bash({command:\"echo $$ > '" +
               pf + "'; exec sleep 30\"});")}};
      auto op =
          StartTask(h.loop, h.pipeline.ExecuteBatch(calls, {}, cs.Token()),
                    [&](auto r) { outs.emplace(std::move(r)); });
      WaitPidThen(h.loop, pf, outs, pid, [&] { cs.Cancel(); });
      REQUIRE(h.loop.RunUntil(op.op, EventLoop::Now() + 10s).has_value());
      REQUIRE(outs.has_value());
      REQUIRE(outs->size() == 1U);
      const auto& r = (*outs)[0];
      CheckStop(r, ErrorCode::kCancelled, "aborted",
                {"partial-before-abort", "log-before-abort",
                 "side effects are not undone", "write", "bash"});
      CHECK(h.ReadDisk("aborted_side.txt") == "kept");
      CheckUintFields(ToolDetails(r), {{"nested_calls_total", 2U},
                                       {"nested_calls_ok", 1U},
                                       {"nested_calls_cancelled", 1U}});
      REQUIRE(pid.has_value());
      CHECK(IsPidGone(*pid));
    }

    // Early return with unawaited bash
    {
      h.Register(
          MakeStaticDynamicTool("pid_ready", "ready", ToolExposure::kHidden));
      const std::string pf = h.Path("early_return_child.pid");
      std::optional<std::vector<ToolOutcome>> outs;
      std::optional<pid_t> pid;
      const std::vector<ToolCallRequest> calls{
          {.id = "cm_er",
           .name = "codemode",
           .arguments = MakeCodeArgs(
               "void tools.bash({command:\"echo $$ > '" + pf +
               "'; exec sleep 30\"});"
               "while(true){const hs=await searchTools('pid_ready');"
               "if(hs.some(h=>h.name==='pid_ready'))break;}"
               "return 'returned-while-bash-running';")}};
      auto op = StartTask(h.loop, h.pipeline.ExecuteBatch(calls),
                          [&](auto r) { outs.emplace(std::move(r)); });
      WaitPidThen(h.loop, pf, outs, pid, [&] {
        (void)h.pipeline.UpdateToolExposure("pid_ready",
                                            ToolExposure::kDeferred);
      });
      REQUIRE(h.loop.RunUntil(op.op, EventLoop::Now() + 10s).has_value());
      REQUIRE(outs.has_value());
      REQUIRE(outs->size() == 1U);
      CHECK((*outs)[0].success);
      CheckHas((*outs)[0].content, "returned-while-bash-running");
      REQUIRE(pid.has_value());
      CHECK(IsPidGone(*pid));
    }
  }

  SUBCASE(
      "memory limit, stack overflow, worker caps, regex, clamping, SIGKILL") {
    ToolHarness mh{{.codemode = {.memory_limit_bytes = 4ULL << 20}}};
    for (const char* code : {"text('before-big-oom');try{return new "
                             "Uint8Array(16*1024*1024).length;}"
                             "catch(e){text('caught-oom-bug:'+e);}",
                             "text('before-gradual-oom');const "
                             "c=[];try{while(true)c.push('x'.repeat(4096));}"
                             "catch(e){text('caught-oom-bug:'+e);}"}) {
      CAPTURE(code);
      CheckStop(mh.Code(code), ErrorCode::kToolExecutionFailed, "memory_limit",
                {"before-"}, {"caught-oom-bug"});
    }

    ToolHarness h;
    const auto caught = h.Code(
        "function r(n){return r(n+1)+1;}"
        "try{r(0);return 'x';}catch(e){return "
        "e.name+':'+(e.message.toLowerCase().includes('stack')?'stack':e."
        "message);}");
    CHECK(caught.success);
    CheckHas(caught.content, "RangeError:stack");
    CheckStop(h.Code("function b(n){return b(n+1)+1;}return b(0);"),
              ErrorCode::kToolExecutionFailed, "script_error", {"RangeError"});

    {
      ToolHarness ch{{.codemode = {.worker_max_output_chars = 256U}}};
      const auto r = ch.Code(
          "text('A'.repeat(150));text('B'.repeat(200));text('C'.repeat(50));");
      CHECK(r.success);
      CheckContainsAll(r.content, {"AAAA", "worker output cap"});
      CheckLacks(r.content, "CCCC");
      CHECK(ToolDetails(r).GetBool("worker_output_truncated") == true);
    }
    {
      ToolHarness ih{{.codemode = {.worker_max_output_items = 5U}}};
      const auto r = ih.Code("for(let i=1;i<=12;++i)text('item-'+i);");
      CHECK(r.success);
      CheckContainsAll(r.content, {"item-1", "item-5", "worker output cap"});
      CheckLacks(r.content, "item-6");
      CHECK(ToolDetails(r).GetBool("worker_output_truncated") == true);
    }

    int ticks = 0;
    bool rdone = false;
    auto tick = std::make_shared<std::function<void()>>();
    *tick = [&] {
      if (rdone) return;
      ++ticks;
      (void)h.loop.ScheduleTimerAfter(15ms, *tick);
    };
    (void)h.loop.ScheduleTimerAfter(15ms, *tick);
    std::optional<std::vector<ToolOutcome>> ro;
    const auto t0 = EventLoop::Now();
    const std::vector<ToolCallRequest> rcalls{
        {.id = "cm_rx",
         .name = "codemode",
         .arguments = MakeCodeArgs(
             "text('before-catastrophic-regex');console.log('regex-started');"
             "return /^(a+)+$/.test('a'.repeat(32)+'!');",
             std::uint64_t{180})}};
    auto op = StartTask(h.loop, h.pipeline.ExecuteBatch(rcalls), [&](auto res) {
      rdone = true;
      ro.emplace(std::move(res));
    });
    REQUIRE(h.loop.RunUntil(op.op, EventLoop::Now() + 5s).has_value());
    CHECK(EventLoop::Now() - t0 < 3s);
    CHECK(ticks >= 3);
    REQUIRE(ro.has_value());
    REQUIRE(ro->size() == 1U);
    CheckStop((*ro)[0], ErrorCode::kTimeout, "timed_out",
              {"before-catastrophic-regex", "regex-started"});

    {
      struct StopCase {
        std::string_view lbl, tail, stop;
        ErrorCode err;
        std::optional<std::uint64_t> to{};
      };
      ToolHarness sh{
          {.bash = {.termination_grace = 100ms, .interrupt_settle_wait = 250ms},
           .codemode = {.max_tool_calls = 2U,
                        .memory_limit_bytes = 4ULL << 20}}};
      for (const auto& c : std::vector<StopCase>{
               {"script_error", "throw new Error('boom-after-write');",
                "script_error", ErrorCode::kToolExecutionFailed},
               {"stalled", "await new Promise(()=>{});", "stalled",
                ErrorCode::kToolExecutionFailed},
               {"memory_limit", "const b=new Uint8Array(16*1024*1024);",
                "memory_limit", ErrorCode::kToolExecutionFailed},
               {"call_limit",
                "await tools.read({path:'side.txt'});await "
                "tools.read({path:'side.txt'});",
                "call_limit_exceeded", ErrorCode::kToolExecutionFailed},
               // Generous timeout: 'sleep 30' still outlasts it, but slow
               // worker/tool startup (sanitizer legs, loaded runners) must
               // not fire before the preamble's partial output is emitted.
               {"timed_out", "await tools.bash({command:'sleep 30'});",
                "timed_out", ErrorCode::kTimeout, std::uint64_t{2'000}}}) {
        CAPTURE(c.lbl);
        const std::string l{c.lbl};
        const auto r =
            sh.Code("await tools.write({path:'side.txt',content:'persisted-" +
                        l + "'});text('partial-text-" + l +
                        "');console.warn('partial-warn-" + l + "');" +
                        std::string{c.tail},
                    "cm_1", c.to);
        CheckStop(r, c.err, c.stop,
                  {"partial-text-" + l, "partial-warn-" + l,
                   "side effects are not undone", "write"});
        CHECK(sh.ReadDisk("side.txt") == "persisted-" + l);
        const auto det = ToolDetails(r);
        CHECK(det.GetUint64("nested_calls_total").value_or(0U) >= 1U);
        CHECK(det.GetUint64("nested_calls_ok").value_or(0U) >= 1U);
        if (c.stop == "timed_out")
          CHECK(det.GetUint64("nested_calls_cancelled").value_or(0U) >= 1U);
      }

      // NOTE: keep the clamp ceiling well above worker startup cost; on
      // sanitizer legs / loaded CI runners spawn alone can exceed ~200 ms,
      // and this case asserts clamping of a fast script, not a timeout.
      ToolHarness cl{
          {.codemode = {.default_timeout_ms = 140U, .max_timeout_ms = 5'000U}}};
      const auto def = cl.Code("while(true){}");
      CheckStop(def, ErrorCode::kTimeout, "timed_out");
      CHECK(ToolDetails(def).GetUint64("effective_timeout_ms") == 140U);
      CHECK(ToolDetails(def).GetBool("timeout_clamped") == false);
      const auto cmp =
          cl.Code("return 'fast-clamped';", "cm_1", std::uint64_t{999'999U});
      CHECK(cmp.success);
      CheckContainsAll(cmp.content, {"fast-clamped", "timeout clamped"});
      const auto cd = ToolDetails(cmp);
      CHECK(cd.GetBool("timeout_clamped") == true);
      CheckUintFields(cd, {{"effective_timeout_ms", 5'000U},
                           {"requested_timeout_ms", 999'999U}});
    }

    bool nc = false;
    pid_t kpid = -1;
    h.Register({.schema = {.name = "wait_for_worker_kill",
                           .parameters_json = R"({"type":"object"})"},
                .read_only = true,
                .start = [&](const auto&, auto) -> AsyncOp {
                  const auto id = h.loop.CreateOp();
                  (void)h.loop.ScheduleTimer(EventLoop::Now() + 1ms, [&] {
                    kpid = FindWorkerPid();
                    if (kpid > 1) (void)::kill(kpid, SIGKILL);
                  });
                  return {.op = id, .cancel = [&, id] {
                            nc = true;
                            h.loop.Complete(id);
                          }};
                }});
    const auto wf = h.Code(
        "text('partial-before-sigkill');console.warn('log-before-sigkill');"
        "await tools.wait_for_worker_kill({});return 'unreachable';");
    CHECK(kpid > 1);
    CheckStop(wf, ErrorCode::kSubprocessFailed, "worker_failed",
              {"[codemode worker_failed after ", "partial-before-sigkill",
               "log-before-sigkill", "side effects are not undone"});
    CHECK(nc);
    CHECK(ToolDetails(wf).GetUint64("nested_calls_cancelled") == 1U);
  }

  SUBCASE("Read Budget shaping, max_output_tokens, and Output Spill") {
    ToolHarness h{{.bash_session_env = {.session_id = "sess-spill-42"}}, true};
    const auto r = h.Code(
        "const l=[];for(let "
        "i=1;i<=2500;++i)l.push('LINE-'+String(i).padStart(4,'0'));return "
        "l.join('\\n');",
        "cm_spill_lines");
    CHECK(r.success);
    CheckContainsAll(r.content,
                     {"LINE-0001", "LINE-2500", "omitted", "read(path="});
    CheckLacks(r.content, "LINE-0500");
    REQUIRE(r.spilled_output_path.has_value());
    // L6 Q82 / L5 Q253: Pike-generated spill name, never the call ID.
    CheckContainsAll(*r.spilled_output_path, {"/sess-spill-42/"});
    CHECK(r.spilled_output_path->find("cm_spill_lines") == std::string::npos);
    CHECK(r.raw_byte_size > 20'000U);
    REQUIRE(r.structured_json.has_value());
    CheckContainsNone(*r.structured_json, {"LINE-0001", "LINE-2500"});
    const auto det = ParseJson(*r.structured_json);
    CheckStrFields(det, {{"script_stop", "completed"},
                         {"spill_path", *r.spilled_output_path}});
    CHECK(det.GetBool("truncated") == true);
    CHECK(det.GetUint64("total_lines") == 2500U);
    const auto rd = h.ReadSpill(*r.spilled_output_path, 500, 5, "rd_spill");
    CHECK(rd.success);
    CheckContainsAll(rd.content, {"LINE-0500", "LINE-0504"});

    const std::string sk =
        "const l=[];for(let "
        "i=1;i<=120;++i)l.push('ROW-'+String(i).padStart(3,'0')+'-'+'x'.repeat("
        "492));return l.join('\\n');";
    const auto dr = h.Code(sk, "cm_60k_default");
    CHECK(dr.success);
    CheckContainsAll(dr.content, {"ROW-001-", "ROW-120-"});
    CheckLacks(dr.content, "ROW-020-");
    REQUIRE(dr.spilled_output_path.has_value());

    // Unified 10,000-token (40,000 ASCII char) default: 36k fits inline, 44k
    // spills, and zero-config falls back to the same 10,000-token default.
    const auto fit_36k = h.Code(
        "const l=[];for(let "
        "i=1;i<=90;++i)l.push('OK-'+String(i).padStart(3,'0')"
        "+'-'+'a'.repeat(392));return l.join('\\n');",
        "cm_36k_fit");
    CHECK(fit_36k.success);
    CHECK_FALSE(fit_36k.spilled_output_path.has_value());
    CHECK(ToolDetails(fit_36k).GetBool("truncated") == false);

    const std::string spill_44k_js =
        "const l=[];for(let "
        "i=1;i<=110;++i)l.push('OV-'+String(i).padStart(3,'0')"
        "+'-'+'b'.repeat(392));return l.join('\\n');";
    const auto ov_44k = h.Code(spill_44k_js, "cm_44k_default");
    CHECK(ov_44k.success);
    REQUIRE(ov_44k.spilled_output_path.has_value());
    CHECK(ToolDetails(ov_44k).GetBool("truncated") == true);

    ToolHarness h_zero_budget{
        {.codemode = {.max_output_chars = 0U, .max_output_est_tokens = 0U}},
        true};
    const auto zero_ov = h_zero_budget.Code(spill_44k_js, "cm_44k_zero_cfg");
    CHECK(zero_ov.success);
    REQUIRE(zero_ov.spilled_output_path.has_value());
    CHECK(ToolDetails(zero_ov).GetBool("truncated") == true);

    const auto up = h.Code(sk, "cm_60k_raised", std::nullopt, 20'000U);
    CHECK(up.success);
    CHECK_FALSE(up.spilled_output_path.has_value());
    CheckContainsAll(up.content, {"ROW-001-", "ROW-060-", "ROW-120-"});
    CHECK(ToolDetails(up).GetBool("truncated") == false);

    const auto lo = h.Code(
        "const o=[];for(let "
        "i=1;i<=40;++i)o.push('SMALL-'+String(i).padStart(2,'0')+'-'+'y'."
        "repeat(70));return o.join('\\n');",
        "cm_low_budget", std::nullopt, 200U);
    CHECK(lo.success);
    CheckContainsAll(lo.content, {"SMALL-01-", "SMALL-40-"});
    CheckLacks(lo.content, "SMALL-20-");
    REQUIRE(lo.spilled_output_path.has_value());
    const auto lrd = h.ReadSpill(*lo.spilled_output_path, 20, 2, "rd_low");
    CHECK(lrd.success);
    CheckHas(lrd.content, "SMALL-20-");

    const auto cjk = h.Code(
        "const o=[];for(let "
        "i=1;i<=100;++i)o.push('CJK-'+i+'-'+'\\u4e2d\\u6587'.repeat(100));"
        "return o.join('\\n');",
        "cm_cjk_budget");
    CHECK(cjk.success);
    CheckContainsAll(cjk.content, {"CJK-1-", "CJK-100-"});
    REQUIRE(cjk.spilled_output_path.has_value());

    const auto er = h.Code(
        "await tools.write({path:'kept_before_err.txt',content:'ok'});"
        "const l=[];for(let "
        "i=1;i<=2500;++i)l.push('PARTIAL-'+String(i).padStart(4,'0'));"
        "text(l.join('\\n'));throw new Error('boom-after-big-output');",
        "cm_err_spill");
    CheckStop(er, ErrorCode::kToolExecutionFailed, "script_error",
              {"boom-after-big-output", "PARTIAL-0001", "PARTIAL-2500",
               "side effects are not undone"},
              {"PARTIAL-0500"});
    REQUIRE(er.spilled_output_path.has_value());
    const auto ed = ToolDetails(er);
    CHECK(ed.GetString("spill_path") == *er.spilled_output_path);
    CHECK(ed.GetBool("truncated") == true);
    CHECK(ed.GetUint64("nested_calls_ok") == 1U);
  }

  SUBCASE("progress streaming, cancel flush, and re-entrant destroy") {
    std::vector<ToolProgressUpdate> upd;
    std::vector<std::string> starts;
    std::size_t och = 0U;
    ToolHarness h{
        {.observer =
             [&](const auto& r, Phase p) {
               if (p == Phase::kStarted) starts.push_back(r.name);
             },
         .output_observer = [&](const auto&) { ++och; },
         .progress_observer = [&](const auto& u) { upd.push_back(u); }}};
    h.Register(MakeStaticDynamicTool("fast_echo", "SECRET_FAST_BODY_NO_LEAK"));
    h.Register(MakeDelayedTool(h.loop, "slow_step", 140ms,
                               "SECRET_SLOW_BODY_NO_LEAK", true, true));
    h.Register({.schema = {.name = "big_err",
                           .parameters_json = R"({"type":"object"})"},
                .read_only = true,
                .start = [](const auto&, auto d) -> AsyncOp {
                  d(Fail(ErrorCode::kToolExecutionFailed,
                         "LONG_ERR_" + std::string(700U, 'E')));
                  return {};
                }});
    const auto r = h.Code(
        "await tools.slow_step({payload:'A'.repeat(400)});"
        "for(let i=0;i<22;++i)await tools.fast_echo({idx:i});"
        "try{await tools.big_err({reason:'check-err-trunc'});}catch(_){}"
        "return 'SCRIPT_SECRET_RETURN_BODY';",
        "cm_prog_1");
    REQUIRE(r.success);
    const std::size_t at_done = upd.size();
    REQUIRE(PumpLoopFor(h.loop, 130ms, 2s).has_value());
    CHECK(upd.size() == at_done);
    CHECK(starts == std::vector<std::string>{"codemode"});
    CHECK(och == 0U);
    REQUIRE(upd.size() >= 2U);
    CHECK(upd.size() < 20U);
    CHECK(upd.front().tool_call_id == "cm_prog_1");
    CHECK(upd.front().tool_name == "codemode");

    const auto f = ParseCodemodeProgressJson(upd.front().progress_json);
    CHECK(f.nested_calls_total == 1U);
    CHECK(f.nested_calls_running == 1U);
    REQUIRE(f.calls.size() == 1U);
    CHECK(f.calls[0].id == 1U);
    CHECK(f.calls[0].name == "slow_step");
    CHECK(f.calls[0].status == "running");
    CHECK_FALSE(f.calls[0].duration_ms.has_value());
    CHECK_FALSE(f.calls[0].args_preview.empty());
    CHECK(f.calls[0].args_preview.size() <= 200U);
    CHECK(f.calls[0].args_preview.ends_with("..."));
    for (const auto& u : upd)
      CheckContainsNone(u.progress_json,
                        {"SECRET_FAST_BODY", "SECRET_SLOW_BODY",
                         "SCRIPT_SECRET_RETURN_BODY"});
    auto chk_final = [](const auto& x) {
      CHECK(x.nested_calls_total == 24U);
      CHECK(x.nested_calls_ok == 23U);
      CHECK(x.nested_calls_failed == 1U);
      CHECK(x.nested_calls_cancelled == 0U);
      CHECK(x.calls_truncated);
      CHECK(x.calls.size() == 20U);
      CHECK(x.calls.back().name == "big_err");
      CHECK(x.calls.back().status == "error");
      REQUIRE(x.calls.back().error_preview.has_value());
      CHECK(x.calls.back().error_preview->size() <= 500U);
    };
    const auto l = ParseCodemodeProgressJson(upd.back().progress_json);
    CHECK(l.nested_calls_running == 0U);
    CHECK(l.calls.back().duration_ms.has_value());
    chk_final(l);
    CHECK(l.calls.back().error_preview->starts_with("LONG_ERR_"));
    CHECK(l.calls.back().error_preview->ends_with("..."));

    REQUIRE(r.structured_json.has_value());
    CheckContainsNone(*r.structured_json,
                      {"SECRET_FAST_BODY", "SCRIPT_SECRET_RETURN_BODY"});
    const auto d = ParseCodemodeDetailsJson(*r.structured_json);
    CHECK(d.script_stop == "completed");
    CHECK(d.wall_time_ms >= 100U);
    CHECK(d.budget_used.lines >= 1U);
    CHECK(d.budget_used.chars > 0U);
    CHECK(d.budget_used.est_tokens > 0U);
    chk_final(d);

    ToolHarness ch;
    std::vector<ToolProgressUpdate> cupd;
    ch.pipeline.SetProgressObserver([&](const auto& u) { cupd.push_back(u); });
    ch.Register(
        MakeDelayedTool(ch.loop, "hang_tool", 10s, "too-late", true, true));
    std::vector<ToolOutcome> couts;
    const auto dop = ch.loop.CreateOp();
    const std::vector<ToolCallRequest> ccalls{
        {.id = "cm_pc",
         .name = "codemode",
         .arguments = MakeCodeArgs("await tools.hang_tool({k:'v'});")}};
    const auto bop = ch.pipeline.StartBatch(ccalls, [&](auto res) {
      couts = std::move(res);
      ch.loop.Complete(dop);
    });
    const auto dl = EventLoop::Now() + 5s;
    auto cw = std::make_shared<std::function<void()>>();
    *cw = [&] {
      if (!cupd.empty() || EventLoop::Now() >= dl) {
        (void)ch.pipeline.Cancel(bop);
        return;
      }
      (void)ch.loop.ScheduleTimerAfter(5ms, *cw);
    };
    (void)ch.loop.ScheduleTimerAfter(5ms, *cw);
    REQUIRE(ch.loop.RunUntil(dop, EventLoop::Now() + 5s).has_value());
    const std::size_t ac = cupd.size();
    REQUIRE(PumpLoopFor(ch.loop, 130ms, 2s).has_value());
    CHECK(cupd.size() == ac);
    REQUIRE(couts.size() == 1U);
    CHECK_FALSE(couts[0].success);
    REQUIRE(cupd.size() >= 2U);
    const auto clast = ParseCodemodeProgressJson(cupd.back().progress_json);
    CHECK(clast.nested_calls_total == 1U);
    CHECK(clast.nested_calls_running == 0U);
    CHECK(clast.nested_calls_cancelled == 1U);
    REQUIRE(clast.calls.size() == 1U);
    CHECK(clast.calls[0].status == "cancelled");
    REQUIRE(couts[0].structured_json.has_value());
    const auto cdet = ParseCodemodeDetailsJson(*couts[0].structured_json);
    CHECK(cdet.script_stop == "aborted");
    CHECK(cdet.nested_calls_cancelled == 1U);
    REQUIRE(cdet.calls.size() == 1U);
    CHECK(cdet.calls[0].status == "cancelled");

    EventLoop loop;
    TempDir ws;
    auto p = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = ws.Path()});
    const auto dest = loop.CreateOp();
    p->SetProgressObserver([&](const auto&) {
      p.reset();
      loop.Complete(dest);
    });
    REQUIRE(p->RegisterTool(MakeStaticDynamicTool("ping", "pong")).has_value());
    const std::vector<ToolCallRequest> pcalls{
        {.id = "cm_pr",
         .name = "codemode",
         .arguments = MakeCodeArgs("return await tools.ping({});")}};
    (void)p->StartBatch(pcalls, [](auto) {});
    REQUIRE(loop.RunUntil(dest, EventLoop::Now() + 5s).has_value());
    CHECK(p == nullptr);
  }

  SUBCASE("Codemode 2.0: batch/parallel helpers and warm worker isolation") {
    ToolHarness h;
    for (int i = 0; i < 6; ++i) {
      h.Write("f" + std::to_string(i) + ".txt", "value-" + std::to_string(i));
    }
    // First call spawns worker; verifies batch() preserves order with bounded
    // concurrency across nested read calls.
    const auto r1 = h.Code(
        "const names = ['f0.txt','f1.txt','f2.txt','f3.txt','f4.txt','f5.txt'];"
        "const out = await batch(names, async (p, i) => {"
        "  const res = await tools.read({path: p, structured: true});"
        "  return i + ':' + res.lines[0];"
        "}, 3);"
        "return out.join(',');",
        "cm_batch_1");
    REQUIRE(r1.success);
    CheckHas(r1.content,
             "0:value-0,1:value-1,2:value-2,3:value-3,4:value-4,5:value-5");

    // Second call reuses the warm worker; verifies parallel() and zero state
    // leak (local variables / globals do not bleed across scripts).
    const auto r2 = h.Code(
        "const vals = await parallel(["
        "  () => tools.read({path: 'f0.txt', structured: true}).then(r => "
        "r.lines[0]),"
        "  () => tools.read({path: 'f5.txt', structured: true}).then(r => "
        "r.lines[0]),"
        "  'literal'"
        "], 2);"
        "return vals.join('|') + '|names=' + typeof names;",
        "cm_parallel_2");
    REQUIRE(r2.success);
    CheckHas(r2.content, "value-0|value-5|literal|names=undefined");

    // Third call after a script error still runs cleanly on the warm worker.
    const auto r3 =
        h.Code("throw new Error('expected-script-err');", "cm_err_3");
    CheckStop(r3, ErrorCode::kToolExecutionFailed, "script_error",
              {"expected-script-err"});
    const auto r4 =
        h.Code("return (await batch([], x => x)).length;", "cm_ok_4");
    REQUIRE(r4.success);
    CheckHas(r4.content, "0");
  }
}

TEST_CASE("Codemode: Script Store globals, delta, deletion, and batch merge") {
  SUBCASE("schema advertises store/load and globals are frozen") {
    using S = std::vector<std::string>;
    ToolHarness h{{.selection = {.cli_tools = S{"+codemode"}}}};
    const auto sc = FindToolSchema(h.pipeline, "codemode");
    REQUIRE(sc.has_value());
    CheckContainsAll(sc->description, {"store(k, v)", "load(k)"});

    const auto r = h.Code(
        "const storeDesc = Object.getOwnPropertyDescriptor(globalThis, "
        "'store');"
        "const loadDesc = Object.getOwnPropertyDescriptor(globalThis, 'load');"
        "return {"
        "  storeFrozen: Object.isFrozen(store) && !storeDesc.writable && "
        "!storeDesc.configurable,"
        "  loadFrozen: Object.isFrozen(load) && !loadDesc.writable && "
        "!loadDesc.configurable,"
        "  missing: load('absent') === undefined"
        "};",
        "cm_store_frozen");
    REQUIRE(r.success);
    const auto v = ParseJson(StripCodemodeHeader(r.content));
    CHECK(v.GetBool("storeFrozen") == true);
    CHECK(v.GetBool("loadFrozen") == true);
    CHECK(v.GetBool("missing") == true);
    CHECK(r.codemode_store_writes.empty());
  }

  SUBCASE(
      "intra-script deep clone, initial_store, null vs undefined delete, "
      "exit(), and warm worker isolation") {
    ToolHarness h;
    ToolBatchContext ctx{};
    ctx.codemode_store = {
        {"existing", R"({"count":1})"},
        {"to_delete", R"("bye")"},
        {"unchanged", R"(42)"},
    };

    const auto r1 = h.Call(
        "codemode",
        MakeCodeArgs(
            "const e1 = load('existing');"
            "e1.count = 999;"
            "const e2 = load('existing');"
            "store('existing', {count: e2.count + 1});"
            "store('null_val', null);"
            "store('to_delete', undefined);"
            "store('temp', [1,2,3]);"
            "const tempCopy = load('temp');"
            "store('temp', undefined);"
            "store('never_existed', undefined);"
            "return {"
            "  cloned: e2.count === 1,"
            "  updated: load('existing').count === 2,"
            "  nullValIsNull: load('null_val') === null,"
            "  deletedIsUndef: load('to_delete') === undefined,"
            "  tempWasSeen: Array.isArray(tempCopy) && tempCopy.length === 3,"
            "  tempNowUndef: load('temp') === undefined,"
            "  unchanged: load('unchanged')"
            "};"),
        "cm_store_ops", ctx);
    CAPTURE(r1.content);
    REQUIRE(r1.success);
    const auto v1 = ParseJson(StripCodemodeHeader(r1.content));
    CHECK(v1.GetBool("cloned") == true);
    CHECK(v1.GetBool("updated") == true);
    CHECK(v1.GetBool("nullValIsNull") == true);
    CHECK(v1.GetBool("deletedIsUndef") == true);
    CHECK(v1.GetBool("tempWasSeen") == true);
    CHECK(v1.GetBool("tempNowUndef") == true);
    CHECK(v1.GetInt64("unchanged") == 42);

    // Only changed keys relative to initial_store appear in writes delta.
    REQUIRE(r1.codemode_store_writes.size() == 3U);
    CHECK(r1.codemode_store_writes.at("existing") ==
          std::optional<std::string>{R"({"count":2})"});
    CHECK(r1.codemode_store_writes.at("null_val") ==
          std::optional<std::string>{"null"});
    CHECK_FALSE(r1.codemode_store_writes.at("to_delete").has_value());

    // Warm worker reuse without initial_store must NOT leak previous keys.
    const auto r_iso = h.Code(
        "return {existing: load('existing') === undefined, "
        "nullVal: load('null_val') === undefined};",
        "cm_store_iso");
    REQUIRE(r_iso.success);
    const auto v_iso = ParseJson(StripCodemodeHeader(r_iso.content));
    CHECK(v_iso.GetBool("existing") == true);
    CHECK(v_iso.GetBool("nullVal") == true);
    CHECK(r_iso.codemode_store_writes.empty());

    // Early exit() completes with ScriptStop::kCompleted and keeps writes.
    const auto r_exit = h.Code(
        "store('from_exit', {ok: true}); text('before-exit'); exit(); "
        "store('after_exit', 1);",
        "cm_store_exit");
    REQUIRE(r_exit.success);
    CheckHas(r_exit.content, "before-exit");
    REQUIRE(r_exit.codemode_store_writes.size() == 1U);
    CHECK(r_exit.codemode_store_writes.at("from_exit") ==
          std::optional<std::string>{R"({"ok":true})"});
  }

  SUBCASE("sequential codemode calls in one batch share store writes") {
    ToolHarness h;
    ToolBatchContext ctx{};
    ctx.codemode_store = {{"seed", "10"}};
    const auto outs = h.Batch(
        {
            {.id = "cm_b1",
             .name = "codemode",
             .arguments = MakeCodeArgs(
                 "store('step1', load('seed') + 5); store('seed', undefined); "
                 "return 'one';")},
            {.id = "cm_b2",
             .name = "codemode",
             .arguments =
                 MakeCodeArgs("const s1 = load('step1');"
                              "const seedGone = load('seed') === undefined;"
                              "store('step2', s1 * 2);"
                              "return {s1, seedGone, step2: load('step2')};")},
        },
        ctx);
    REQUIRE(outs.size() == 2U);
    REQUIRE(outs[0].success);
    REQUIRE(outs[1].success);
    REQUIRE(outs[0].codemode_store_writes.size() == 2U);
    CHECK(outs[0].codemode_store_writes.at("step1") ==
          std::optional<std::string>{"15"});
    CHECK_FALSE(outs[0].codemode_store_writes.at("seed").has_value());

    const auto v2 = ParseJson(StripCodemodeHeader(outs[1].content));
    CHECK(v2.GetInt64("s1") == 15);
    CHECK(v2.GetBool("seedGone") == true);
    CHECK(v2.GetInt64("step2") == 30);
    REQUIRE(outs[1].codemode_store_writes.size() == 1U);
    CHECK(outs[1].codemode_store_writes.at("step2") ==
          std::optional<std::string>{"30"});
  }

  SUBCASE(
      "key validation, non-JSON rejection, and 256 KiB / 1 MiB UTF-8 caps") {
    ToolHarness h;
    const auto r = h.Code(
        "function catchName(fn) {"
        "  try { fn(); return 'ok'; }"
        "  catch (e) { return e.name + ':' + e.message; }"
        "}"
        "store('keep', 'original');"
        "const badEmptyKey = catchName(() => store('', 1));"
        "const badNumKey = catchName(() => store(123, 1));"
        "const badLoadKey = catchName(() => load(''));"
        "const badFn = catchName(() => store('keep', () => {}));"
        "const badSym = catchName(() => store('keep', Symbol('s')));"
        "const badBigInt = catchName(() => store('keep', 1n));"
        "const cyc = {}; cyc.self = cyc;"
        "const badCyc = catchName(() => store('keep', cyc));"
        // Exact 256 KiB serialized JSON: '"' + 262142 chars + '"' == 262144.
        "const exact256k = 'a'.repeat(262142);"
        "store('ok256', exact256k);"
        "const over256k = catchName(() => store('ok256', 'a'.repeat(262143)));"
        // Multibyte UTF-8: 90,000 euro signs = 90,000 UTF-16 chars < 262144,
        // but 270,002 UTF-8 bytes > 262144.
        "const overUtf8 = catchName(() => store('euro', "
        "'\\u20ac'.repeat(90000)));"
        // Fill near 1 MiB total (4 * 260000 = 1,040,000 + small keys <
        // 1,048,576).
        "store('ok256', undefined);"
        "store('keep', undefined);"
        "store('k1', 'b'.repeat(259996));"
        "store('k2', 'b'.repeat(259996));"
        "store('k3', 'b'.repeat(259996));"
        "store('k4', 'b'.repeat(259996));"
        // Over 1 MiB fails without mutating store.
        "const overTotal = catchName(() => store('k5', 'c'.repeat(20000)));"
        // Updating existing key in place within 1 MiB succeeds.
        "store('k4', 'd'.repeat(259996));"
        // Deleting a key frees budget immediately for a new key.
        "store('k1', undefined);"
        "store('k5', 'e'.repeat(100000));"
        "return {"
        "  badEmptyKey, badNumKey, badLoadKey, badFn, badSym, badBigInt, "
        "badCyc,"
        "  over256k, overUtf8, overTotal,"
        "  k4Prefix: load('k4').slice(0, 3),"
        "  k5Len: load('k5').length,"
        "  k1Gone: load('k1') === undefined"
        "};",
        "cm_store_caps");
    CAPTURE(r.content);
    REQUIRE(r.success);
    const auto v = ParseJson(StripCodemodeHeader(r.content));
    CheckHas(*v.GetString("badEmptyKey"), "TypeError:");
    CheckHas(*v.GetString("badNumKey"), "TypeError:");
    CheckHas(*v.GetString("badLoadKey"), "TypeError:");
    CheckHas(*v.GetString("badFn"), "TypeError:");
    CheckHas(*v.GetString("badSym"), "TypeError:");
    CheckHas(*v.GetString("badBigInt"), "TypeError:");
    CheckHas(*v.GetString("badCyc"), "TypeError:");
    CheckContainsAll(*v.GetString("over256k"), {"RangeError:", "256 KiB"});
    CheckContainsAll(*v.GetString("overUtf8"), {"RangeError:", "256 KiB"});
    CheckContainsAll(*v.GetString("overTotal"), {"RangeError:", "1 MiB"});
    CHECK(v.GetString("k4Prefix") == "ddd");
    CHECK(v.GetInt64("k5Len") == 100000);
    CHECK(v.GetBool("k1Gone") == true);
    CHECK(r.codemode_store_writes.contains("k5"));
    CHECK_FALSE(r.codemode_store_writes.contains("k1"));
  }

  SUBCASE("non-completed ScriptStop paths discard all store writes") {
    ToolHarness h{{.codemode = {
                       .max_tool_calls = 1U,
                       .memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U,
                   }}};
    h.Register(MakeStaticDynamicTool("ping", "pong"));
    h.Register(MakeDelayedTool(h.loop, "slow_tool", 10s, "late", true, true));

    const auto r_err = h.Code(
        "store('x', 1); throw new Error('boom-after-store');", "cm_s_err");
    CheckStop(r_err, ErrorCode::kToolExecutionFailed, "script_error");
    CHECK(r_err.codemode_store_writes.empty());

    const auto r_to = h.Code("store('x', 1); while (true) {}", "cm_s_to", 120U);
    CheckStop(r_to, ErrorCode::kTimeout, "timed_out");
    CHECK(r_to.codemode_store_writes.empty());

    const auto r_stall =
        h.Code("store('x', 1); await new Promise(() => {});", "cm_s_stall");
    CheckStop(r_stall, ErrorCode::kToolExecutionFailed, "stalled");
    CHECK(r_stall.codemode_store_writes.empty());

    const auto r_oom =
        h.Code("store('x', 1); const b = new Uint8Array(16 * 1024 * 1024);",
               "cm_s_oom");
    CheckStop(r_oom, ErrorCode::kToolExecutionFailed, "memory_limit");
    CHECK(r_oom.codemode_store_writes.empty());

    const auto r_lim =
        h.Code("store('x', 1); await tools.ping({}); await tools.ping({});",
               "cm_s_lim");
    CheckStop(r_lim, ErrorCode::kToolExecutionFailed, "call_limit_exceeded");
    CHECK(r_lim.codemode_store_writes.empty());

    // Abort mid-execution via batch cancellation.
    std::vector<ToolProgressUpdate> upd;
    h.pipeline.SetProgressObserver([&](const auto& u) { upd.push_back(u); });
    std::vector<ToolOutcome> outs;
    const auto dop = h.loop.CreateOp();
    const std::vector<ToolCallRequest> calls{{
        .id = "cm_s_abort",
        .name = "codemode",
        .arguments =
            MakeCodeArgs("store('x', 1); await tools.slow_tool({k:1});"),
    }};
    const auto bop = h.pipeline.StartBatch(calls, [&](auto res) {
      outs = std::move(res);
      h.loop.Complete(dop);
    });
    const auto dl = EventLoop::Now() + 5s;
    auto cw = std::make_shared<std::function<void()>>();
    *cw = [&] {
      if (!upd.empty() || EventLoop::Now() >= dl) {
        (void)h.pipeline.Cancel(bop);
        return;
      }
      (void)h.loop.ScheduleTimerAfter(5ms, *cw);
    };
    (void)h.loop.ScheduleTimerAfter(5ms, *cw);
    REQUIRE(h.loop.RunUntil(dop, EventLoop::Now() + 5s).has_value());
    REQUIRE(outs.size() == 1U);
    CheckStop(outs[0], ErrorCode::kCancelled, "aborted");
    CHECK(outs[0].codemode_store_writes.empty());
  }
}

TEST_CASE("Codemode: raw JS input and strict // @options: validation") {
  SUBCASE("valid raw JS and first-line // @options: execute and apply limits") {
    ToolHarness h{{.bash_session_env = {.session_id = "sess-opts-1"}}, true};

    // Plain raw JS (not JSON-wrapped), including a leading block statement.
    const auto plain = h.CodeRaw("const a = 40;\nreturn { answer: a + 2 };");
    REQUIRE(plain.success);
    CheckHas(plain.content, "\"answer\": 42");
    const auto block_js = h.CodeRaw("{ const b = 7; return b * 6; }");
    REQUIRE(block_js.success);
    CheckHas(block_js.content, "42");

    // Raw JS with leading spaces/tabs and CRLF on // @options: line applies
    // timeout_ms.
    const auto timed =
        h.CodeRaw("  \t// @options: {\"timeout_ms\": 150}\r\nwhile (true) {}");
    CheckStop(timed, ErrorCode::kTimeout, "timed_out");
    CHECK(ToolDetails(timed).GetUint64("effective_timeout_ms") == 150U);

    // Raw JS with // @options: max_output_tokens applies output budget.
    const auto capped = h.CodeRaw(
        "// @options: {\"max_output_tokens\": 40}\n"
        "return 'X'.repeat(4000);");
    REQUIRE(capped.success);
    CHECK(ToolDetails(capped).GetBool("truncated") == true);

    // JSON-wrapped raw source (OpenAI Responses custom_tool_call contract)
    // parses // @options: and preserves line numbers in error traces.
    const auto wrapped_err = h.Code(
        "// @options: {\"timeout_ms\": 5000}\n"
        "throw new Error('line2-boom');");
    CheckStop(wrapped_err, ErrorCode::kToolExecutionFailed, "script_error",
              {"line2-boom"});
    CheckCleanFrames(wrapped_err.content, "codemode.js:2");

    // Complementary JSON object + // @options: fields merge cleanly.
    const auto merged = h.CodeRaw(
        R"({"code":"// @options: {\"max_output_tokens\": 40}\nreturn 'Y'.repeat(4000);","timeout_ms":5000})");
    REQUIRE(merged.success);
    CHECK(ToolDetails(merged).GetBool("truncated") == true);
  }

  SUBCASE("invalid // @options: fails fast without spawning a worker") {
    ToolHarness h;
    std::size_t executions = 0U;
    h.pipeline.SetExecutionObserver([&](const auto&, Phase ph) {
      if (ph == Phase::kStarted) ++executions;
    });

    const std::vector<std::pair<const char*, std::string>> bad_raw_cases = {
        {"empty", ""},
        {"whitespace_only", "   \n\t\r\n  "},
        {"misplaced_after_code",
         "const x = 1;\n// @options: {\"timeout_ms\": 1000}\nreturn x;"},
        {"misplaced_after_blank_line",
         "\n// @options: {\"timeout_ms\": 1000}\nreturn 1;"},
        {"duplicate_options_line",
         "// @options: {\"timeout_ms\": 1000}\nconst x = 1;\n  // @options: "
         "{\"max_output_tokens\": 100}\nreturn x;"},
        {"empty_payload", "// @options:\nreturn 1;"},
        {"whitespace_payload", "// @options:   \nreturn 1;"},
        {"malformed_json", "// @options: {timeout_ms: 1000}\nreturn 1;"},
        {"array_json", "// @options: [1, 2]\nreturn 1;"},
        {"scalar_json", "// @options: 123\nreturn 1;"},
        {"null_json", "// @options: null\nreturn 1;"},
        {"unknown_key", "// @options: {\"foo\": 1}\nreturn 1;"},
        {"timeout_zero", "// @options: {\"timeout_ms\": 0}\nreturn 1;"},
        {"timeout_negative", "// @options: {\"timeout_ms\": -1}\nreturn 1;"},
        {"timeout_float", "// @options: {\"timeout_ms\": 1.5}\nreturn 1;"},
        {"timeout_string", "// @options: {\"timeout_ms\": \"100\"}\nreturn 1;"},
        {"timeout_bool", "// @options: {\"timeout_ms\": true}\nreturn 1;"},
        {"timeout_null", "// @options: {\"timeout_ms\": null}\nreturn 1;"},
        {"timeout_too_large",
         "// @options: {\"timeout_ms\": 2147483648}\nreturn 1;"},
        {"tokens_zero", "// @options: {\"max_output_tokens\": 0}\nreturn 1;"},
        {"tokens_negative",
         "// @options: {\"max_output_tokens\": -5}\nreturn 1;"},
        {"tokens_float",
         "// @options: {\"max_output_tokens\": 10.5}\nreturn 1;"},
        {"tokens_string",
         "// @options: {\"max_output_tokens\": \"50\"}\nreturn 1;"},
        {"no_body_after_options", "// @options: {\"timeout_ms\": 1000}"},
        {"blank_body_after_options",
         "// @options: {\"timeout_ms\": 1000}\n   \n\t "},
    };

    for (const auto& [label, src] : bad_raw_cases) {
      CAPTURE(label);
      const auto raw_out = h.CodeRaw(src);
      CHECK_FALSE(raw_out.success);
      CHECK(raw_out.error.code == ErrorCode::kToolValidationFailed);

      // Same invalid source wrapped in JSON {"code": ...} must also fail fast.
      const auto json_out = h.Code(src);
      CHECK_FALSE(json_out.success);
      CHECK(json_out.error.code == ErrorCode::kToolValidationFailed);
    }

    // Non-object JSON and malformed JSON object payloads must fail fast
    // instead of falling through to raw-JS execution.
    for (const auto& [label, bad_json] :
         std::vector<std::pair<const char*, std::string>>{
             {"truncated_json_object", R"({"code":"return 1)"},
             {"spaced_truncated_json_object", R"(  { "code": "return 1)"},
             {"json_array", "[1,2]"},
             {"json_string", R"("foo")"},
             {"json_number", "123"},
             {"json_bool", "true"},
             {"json_null", "null"},
         }) {
      CAPTURE(label);
      const auto bad_out = h.CodeRaw(bad_json);
      CHECK_FALSE(bad_out.success);
      CHECK(bad_out.error.code == ErrorCode::kToolValidationFailed);
    }

    // Explicit conflict between JSON field and // @options: field.
    const auto conflict_to = h.CodeRaw(
        R"({"code":"// @options: {\"timeout_ms\": 100}\nreturn 1;","timeout_ms":5000})");
    CHECK_FALSE(conflict_to.success);
    CHECK(conflict_to.error.code == ErrorCode::kToolValidationFailed);

    const auto conflict_tok = h.CodeRaw(
        R"({"code":"// @options: {\"max_output_tokens\": 50}\nreturn 1;","max_output_tokens":100})");
    CHECK_FALSE(conflict_tok.success);
    CHECK(conflict_tok.error.code == ErrorCode::kToolValidationFailed);

    // No worker was ever started during any validation failure.
    CHECK(executions == 0U);
    CHECK(FindWorkerPid() == -1);
  }
}

TEST_CASE("Codemode default limits allow high fan-out and long timeouts") {
  const CodemodeConfig defaults{};
  CHECK(defaults.max_tool_calls == 0U);
  CHECK(defaults.max_concurrent_nested_calls == 0U);
  CHECK(defaults.default_timeout_ms == 0U);
  CHECK(defaults.max_timeout_ms == 2'147'483'647U);
  CHECK(defaults.memory_limit_bytes == std::uint64_t{256} * 1024U * 1024U);

  ToolHarness h{};
  std::size_t in_flight = 0U;
  std::size_t max_in_flight = 0U;
  std::size_t total_calls = 0U;
  h.Register(MakeDelayedTool(
      h.loop, "ro_probe", 5ms, "ok", true, false,
      [&](const auto&) {
        ++total_calls;
        max_in_flight = std::max(max_in_flight, ++in_flight);
      },
      [&](const auto&) { --in_flight; }, [&] { --in_flight; }));

  // Unlimited concurrent read-only calls (> 8) and > 200 total nested calls
  // succeed under default config, with no default timeout armed.
  const auto res = h.Code(
      "const wave = await Promise.all(Array.from({length: 12}, () => "
      "tools.ro_probe({})));"
      "let count = wave.length;"
      "for (let b = 0; b < 10; ++b) {"
      "  const batch = await Promise.all(Array.from({length: 20}, () => "
      "  tools.ro_probe({})));"
      "  count += batch.length;"
      "}"
      "return { count };");
  REQUIRE(res.success);
  CHECK(total_calls == 212U);
  CHECK(max_in_flight >= 12U);
  const auto det = ToolDetails(res);
  CHECK(det.GetUint64("effective_timeout_ms") == 0U);
  CHECK(det.GetBool("timeout_clamped") == false);

  // Explicit timeout_ms above the old 600s cap is not clamped under the
  // INT32_MAX upper bound.
  const auto long_to =
      h.Code("return 'unclamped';", "cm_long", std::uint64_t{900'000U});
  REQUIRE(long_to.success);
  CheckLacks(long_to.content, "timeout clamped");
  const auto long_det = ToolDetails(long_to);
  CHECK(long_det.GetUint64("effective_timeout_ms") == 900'000U);
  CHECK(long_det.GetBool("timeout_clamped") == false);

  // Early Promise.all rejection while many nested tool results are still
  // arriving must report kScriptError (never clobbering it with kWorkerFailed /
  // "invalid start frame" on warm-worker loop reuse), and the next script must
  // run cleanly.
  const auto fanout_err = h.Code(
      "await Promise.all(Array.from({length: 60}, (_, i) => "
      "tools.read({path: `missing_dir/file_${i}.hpp`})));"
      "return 'unreachable';");
  CheckStop(fanout_err, ErrorCode::kToolExecutionFailed, "script_error",
            {"missing_dir/file_"});
  CheckLacks(fanout_err.content, "invalid start frame");
  const auto after_err = h.Code("return 'recovered';");
  REQUIRE(after_err.success);
  CheckHas(after_err.content, "recovered");
}

TEST_CASE("Codemode nested Bash discloses an open pipe on signal termination") {
  ToolHarness h{{.bash = {.orphan_pipe_drain = std::chrono::milliseconds{50}}}};
  const auto result = h.CodeJson(R"(
    try {
      await tools.bash({command: "setsid sleep 1 & kill -TERM $$"});
    } catch (error) {
      return {message: String(error.message)};
    }
    return {message: "unexpected success"};
  )");
  const auto message = result.GetString("message").value_or("");
  CheckHas(message, "SIGTERM (15)");
  CheckHas(message, "output may be incomplete");
}

TEST_CASE(
    "Codemode structured search, batch IO, ENV, grouped errors, and auto-store "
    "overflow") {
  ToolHarness h{};
  h.Write(".gitignore", "build/\n");
  h.Write("build/ignored.hpp", "SENTINEL_TOKEN\n");
  h.Write("packages/p1/a.hpp", "int a = 1;\n// SENTINEL_TOKEN\n");
  h.Write("packages/p2/b.hpp", "int b = 2;\n// SENTINEL_TOKEN\nint c = 3;\n");
  h.Write("packages/p1/README.md", "# P1\nHello\n");
  h.Write("packages/p2/README.md", "# P2\nWorld\n");

  SUBCASE(
      "structured find/grep return workspace paths and respect .gitignore") {
    // Direct model calls still reject structured: true on find/grep.
    const auto bad_find =
        h.Call("find", R"({"pattern":"*.hpp","structured":true})");
    CHECK_FALSE(bad_find.success);
    CHECK(bad_find.error.code == ErrorCode::kToolValidationFailed);
    const auto bad_grep =
        h.Call("grep", R"({"pattern":"SENTINEL","structured":true})");
    CHECK_FALSE(bad_grep.success);
    CHECK(bad_grep.error.code == ErrorCode::kToolValidationFailed);

    const auto out = h.CodeJson(R"JS(
      const f = await tools.find({ path: "packages", pattern: "**/*.hpp", structured: true });
      const gLit = await tools.grep({ pattern: "SENTINEL_TOKEN", path: "packages", structured: true });
      const gRe = await tools.grep({ pattern: "SENTINEL_[A-Z]+", path: "packages", structured: true });
      const rm = await tools.read_many({ paths: f.files.map(x => x.path) });
      return {
        root: f.root,
        paths: f.files.map(x => x.path),
        relPaths: f.files.map(x => x.rel_path),
        totalFiles: f.total,
        litPaths: gLit.matches.map(m => `${m.path}:${m.line}`),
        litFilesMatched: gLit.files_matched,
        reTotal: gRe.total_matches,
        rmOk: rm.ok_count,
        rmErr: rm.error_count,
        rmLines: rm.files.map(x => x.total_lines),
        envGit: ENV.is_git_repo,
        envHasPackages: ENV.top_entries.includes("packages/"),
        envFrozen: Object.isFrozen(ENV) && Object.isFrozen(ENV.top_entries),
      };
    )JS");
    CHECK(out.GetString("root") == "packages");
    CHECK(out.GetUint64("totalFiles") == 2U);
    CHECK(out.GetUint64("litFilesMatched") == 2U);
    CHECK(out.GetUint64("reTotal") == 2U);
    CHECK(out.GetUint64("rmOk") == 2U);
    CHECK(out.GetUint64("rmErr") == 0U);
    CHECK(out.GetBool("envGit") == false);
    CHECK(out.GetBool("envHasPackages") == true);
    CHECK(out.GetBool("envFrozen") == true);
    const auto* paths = out.Find("paths");
    REQUIRE(paths != nullptr);
    REQUIRE(paths->IsArray());
    REQUIRE(paths->AsArray()->size() == 2U);
    REQUIRE((*paths->AsArray())[0].AsString() != nullptr);
    REQUIRE((*paths->AsArray())[1].AsString() != nullptr);
    CHECK(*(*paths->AsArray())[0].AsString() == "packages/p1/a.hpp");
    CHECK(*(*paths->AsArray())[1].AsString() == "packages/p2/b.hpp");
    const auto* rm_lines = out.Find("rmLines");
    REQUIRE(rm_lines != nullptr);
    REQUIRE(rm_lines->IsArray());
    REQUIRE(rm_lines->AsArray()->size() == 2U);
    CHECK((*rm_lines->AsArray())[0].AsUint64() == 2U);
    CHECK((*rm_lines->AsArray())[1].AsUint64() == 3U);
  }

  SUBCASE("edit_many validates upfront and stops without rollback on failure") {
    // Planning failure: second file fails match -> first file stays untouched.
    const auto fail_plan = h.Code(R"JS(
      return await tools.edit_many({
        files: [
          { path: "packages/p1/README.md", edits: [{ old_text: "Hello", new_text: "Hello!" }] },
          { path: "packages/p2/README.md", edits: [{ old_text: "MISSING_TEXT", new_text: "X" }] },
        ],
      });
    )JS");
    CHECK_FALSE(fail_plan.success);
    CHECK(h.ReadDisk("packages/p1/README.md") == "# P1\nHello\n");

    const auto ok_edit = h.CodeJson(R"JS(
      return await tools.edit_many({
        files: [
          { path: "packages/p1/README.md", edits: [{ old_text: "Hello", new_text: "Hello_V2" }] },
          { path: "packages/p2/README.md", edits: [{ old_text: "World", new_text: "World_V2" }] },
        ],
      });
    )JS");
    CHECK(ok_edit.GetUint64("total_files") == 2U);
    CHECK(ok_edit.GetUint64("total_edits") == 2U);
    CHECK(h.ReadDisk("packages/p1/README.md") == "# P1\nHello_V2\n");
    CHECK(h.ReadDisk("packages/p2/README.md") == "# P2\nWorld_V2\n");

    // Wire Struct validation rejects unknown keys (edits[].extra and removed
    // `atomic`) and empty paths in read_many.
    const auto bad_extra_key = h.Code(R"JS(
      return await tools.edit_many({
        files: [
          { path: "packages/p1/README.md", edits: [{ old_text: "Hello_V2", new_text: "X", extra: 1 }] },
        ],
      });
    )JS");
    CHECK_FALSE(bad_extra_key.success);
    CHECK(h.ReadDisk("packages/p1/README.md") == "# P1\nHello_V2\n");

    const auto bad_atomic_key = h.Code(R"JS(
      return await tools.edit_many({
        atomic: true,
        files: [{ path: "packages/p1/README.md", edits: [{ old_text: "Hello_V2", new_text: "X" }] }],
      });
    )JS");
    CHECK_FALSE(bad_atomic_key.success);
    CHECK(h.ReadDisk("packages/p1/README.md") == "# P1\nHello_V2\n");

    const auto bad_empty_paths = h.Code(R"JS(
      return await tools.read_many({ paths: [] });
    )JS");
    CHECK_FALSE(bad_empty_paths.success);

    // Phase-2 publication failure: stops without rollback and discloses
    // written, unwritten, and unknown files (first file remains updated).
    if (::geteuid() != 0) {
      h.Write("ro_dir/second.txt", "before_2\n");
      const std::string ro_dir = h.Path("ro_dir");
      struct ChmodRestore {
        std::string dir;
        explicit ChmodRestore(std::string d) : dir(std::move(d)) {}
        ChmodRestore(const ChmodRestore&) = delete;
        ChmodRestore& operator=(const ChmodRestore&) = delete;
        ChmodRestore(ChmodRestore&&) = delete;
        ChmodRestore& operator=(ChmodRestore&&) = delete;
        ~ChmodRestore() noexcept { (void)::chmod(dir.c_str(), 0755); }
      } const restore_guard{ro_dir};
      REQUIRE(::chmod(ro_dir.c_str(), 0555) == 0);

      const auto fail_phase2 = h.Code(R"JS(
        return await tools.edit_many({
          files: [
            { path: "packages/p1/README.md", edits: [{ old_text: "Hello_V2", new_text: "Hello_V3" }] },
            { path: "ro_dir/second.txt", edits: [{ old_text: "before_2", new_text: "after_2" }] },
          ],
        });
      )JS");
      CHECK_FALSE(fail_phase2.success);
      CheckContainsAll(fail_phase2.content,
                       {"written: packages/p1/README.md",
                        "unwritten: ro_dir/second.txt", "unknown: none"});
      CHECK(h.ReadDisk("packages/p1/README.md") == "# P1\nHello_V3\n");
      CHECK(h.ReadDisk("ro_dir/second.txt") == "before_2\n");
    }
  }

  SUBCASE(
      "structured grep stays valid JSON when spillover_threshold_bytes is "
      "exceeded") {
    ToolHarness sh{{.spillover_threshold_bytes = 128U}, /*with_art=*/true};
    std::string body;
    for (int i = 0; i < 30; ++i) {
      body += "line_" + std::to_string(i) + "_SPILL_NEEDLE_" +
              std::string(40, 'z') + "\n";
    }
    sh.Write("big.txt", body);

    const auto res = sh.CodeJson(R"JS(
      const g = await tools.grep({ pattern: "SPILL_NEEDLE", path: "big.txt", structured: true });
      return {
        isObj: typeof g === "object" && g !== null,
        total: g.total_matches,
        firstLine: g.matches[0].line,
      };
    )JS");
    CHECK(res.GetBool("isObj") == true);
    CHECK(res.GetUint64("total") == 30U);
    CHECK(res.GetUint64("firstLine") == 1U);
  }

  SUBCASE(
      "compact multiline JSON stays under per-line cap and honors toJSON()") {
    const auto nested = h.Code(R"JS(
      return Array.from({length: 3}, (_, i) => ({
        id: i,
        items: Array.from({length: 30}, (_, j) => ({ idx: j, val: "v".repeat(60) })),
      }));
    )JS",
                               "cm_nested", std::nullopt, std::uint64_t{8000U});
    REQUIRE(nested.success);
    std::size_t max_line = 0U;
    for (std::size_t pos = 0U; pos < nested.content.size();) {
      const std::size_t nl = nested.content.find('\n', pos);
      const std::size_t end =
          nl == std::string::npos ? nested.content.size() : nl;
      max_line = std::max(max_line, end - pos);
      pos = nl == std::string::npos ? nested.content.size() : nl + 1U;
    }
    CHECK(max_line <= 2000U);

    const auto with_tojson = h.CodeJson(R"JS(
      const custom = {
        secret: "hidden",
        toJSON() { return { tag: "from_tojson", items: Array.from({length: 10}, (_, i) => ({ i, s: "p".repeat(120) })) }; },
      };
      return {
        custom,
        dt: new Date("2026-01-02T03:04:05.000Z"),
        extra: Array.from({length: 10}, (_, i) => "q".repeat(120)),
      };
    )JS");
    REQUIRE(with_tojson.Find("custom") != nullptr);
    CHECK(with_tojson.Find("custom")->GetString("tag") == "from_tojson");
    CHECK(with_tojson.Find("custom")->Find("secret") == nullptr);
    CHECK(with_tojson.GetString("dt") == "2026-01-02T03:04:05.000Z");
  }

  SUBCASE(
      "grouped error summary collapses repeated errors (including unquoted "
      "paths), preserves ok calls, and overflow includes schema summary") {
    const auto fanout_err = h.Code(R"JS(
      await tools.read({ path: "packages/p1/README.md" });
      await tools.read({ path: "packages/p2/README.md" });
      await Promise.all(Array.from({length: 10}, (_, i) =>
        tools.find({ path: `missing_dir_${i}`, pattern: "*" })));
      return "unreachable";
    )JS");
    CHECK_FALSE(fanout_err.success);
    // Successful calls stay individual with durations.
    CheckContainsAll(fanout_err.content, {"#1 read [ok, ", "#2 read [ok, ",
                                          "10x find [error, first #"});

    // Truncated JSON return automatically saves to Script Store `_overflow`
    // with a compact schema summary even when console.log also ran.
    const auto big = h.Code(
        "console.log('preparing'); "
        "return Array.from({length: 80}, (_, i) => ({id: i, pad: "
        "'x'.repeat(80)}));",
        "cm_ovf", std::nullopt, std::uint64_t{60U});
    REQUIRE(big.success);
    CheckContainsAll(big.content,
                     {"load(\"_overflow\")",
                      "schema: Array<80> of {id: number, pad: string}"});
    REQUIRE(big.codemode_store_writes.contains("_overflow"));
    REQUIRE(big.codemode_store_writes.at("_overflow").has_value());
    // Large arrays use 1-element-per-line compact JSON (much smaller than
    // 2-space pretty JSON while staying under per-line caps).
    CHECK(big.codemode_store_writes.at("_overflow")->size() < 9000U);
  }

  SUBCASE(
      "ToolExposure::kCodemode dynamic tools: hidden from top-level schemas, "
      "discoverable/callable in scripts, searchable via tool_search, and "
      "listed in codemode description in mode==kOn") {
    auto register_cm_tool = [](ToolPipeline& p, std::string name,
                               std::string ns_name, std::string ns_desc,
                               std::string tool_desc) {
      DynamicTool t;
      t.schema = {
          .name = std::move(name),
          .description = std::move(tool_desc),
          .parameters_json =
              R"({"type":"object","properties":{"q":{"type":"string"}},"required":["q"]})",
      };
      t.exposure = ToolExposure::kCodemode;
      t.tool_namespace = ToolNamespace{.name = std::move(ns_name),
                                       .description = std::move(ns_desc)};
      t.read_only = true;
      t.start = [](const ToolCallRequest& req,
                   DynamicTool::CompletionCallback done) -> pike::AsyncOp {
        done(DynamicToolResult{.content = "cm-reply:" + req.arguments});
        return {};
      };
      REQUIRE(p.RegisterTool(std::move(t)).has_value());
    };

    ToolHarness ch{
        {.codemode = {.mode = CodemodeMode::kOn, .inline_budget = 2000U},
         .selection = {
             .cli_tools =
                 std::vector<std::string>{"+mcp__docs__search", "+tool_search"},
             .implicit_activate_codemode = true}}};
    register_cm_tool(ch.pipeline, "mcp__docs__search", "mcp__docs",
                     "Documentation search server", "Search project docs");
    register_cm_tool(ch.pipeline, "mcp__docs__get-page", "mcp__docs",
                     "Documentation search server", "Fetch one doc page");

    // Explicit activation promotes only the requested tool.
    const auto schemas = ch.pipeline.ToolSchemas();
    CHECK(FindToolSchema(ch.pipeline, "mcp__docs__search").has_value());
    CHECK_FALSE(std::ranges::any_of(schemas, [](const auto& s) {
      return s.name == "mcp__docs__get-page";
    }));

    // Listed in RenderCodemodeSection() even in mode == kOn while codemode's
    // tool description stays static.
    const auto cm_it = std::ranges::find_if(
        schemas, [](const auto& s) { return s.name == "codemode"; });
    REQUIRE(cm_it != schemas.end());
    CheckLacks(cm_it->description, "mcp__docs__search");
    const std::string cm_sec = ch.pipeline.RenderCodemodeSection();
    CheckContainsAll(
        cm_sec, {"Namespaces of tools scripts can call", "mcp__docs (2 tools)",
                 "Documentation search server", "mcp__docs__search",
                 "mcp__docs__get_page"});

    // Callable via jsName and raw bracket name, discoverable via ALL_TOOLS,
    // searchTools, describeTool, describeNamespace.
    const auto script = ch.CodeJson(R"JS(
      const r1 = await tools.mcp__docs__search({ q: "oauth" });
      const r2 = await tools["mcp__docs__get-page"]({ q: "intro" });
      const hits = await searchTools("docs", { namespace: "mcp__docs" });
      const desc = await describeTool("mcp__docs__search");
      const ns = await describeNamespace("mcp__docs");
      const hasAll = ALL_TOOLS.some(t => t.name === "mcp__docs__search" && t.exposure === "codemode");
      return {
        r1,
        r2,
        hitCount: hits.length,
        hitExposure: hits[0]?.exposure ?? "",
        descHasCodemode: desc.includes("codemode"),
        nsHasBoth: ns.includes("mcp__docs__search") && ns.includes("mcp__docs__get_page"),
        hasAll,
      };
    )JS");
    CheckHas(script.GetString("r1").value_or(""), "oauth");
    CheckHas(script.GetString("r2").value_or(""), "intro");
    CHECK(script.GetUint64("hitCount").value_or(0) >= 1U);
    CHECK(script.GetString("hitExposure") == "codemode");
    CHECK(script.GetBool("descHasCodemode") == true);
    CHECK(script.GetBool("nsHasBoth") == true);
    CHECK(script.GetBool("hasAll") == true);

    // Also searchable via tool_search when tool_search is active.

    const auto ts =
        ch.Call("tool_search", R"({"query":"project docs"})", "ts1");
    REQUIRE(ts.success);
    CheckLacks(ts.content, "mcp__docs__search");
    CheckHas(ts.content, "mcp__docs__get-page");

    // inline_budget = 0 still lists namespaces while omitting inline
    // signatures.
    ToolHarness zch{
        {.codemode = {.mode = CodemodeMode::kOn, .inline_budget = 0U},
         .selection = {
             .cli_tools =
                 std::vector<std::string>{"+mcp__docs__search", "+tool_search"},
             .implicit_activate_codemode = true}}};
    register_cm_tool(zch.pipeline, "mcp__docs__search", "mcp__docs",
                     "Documentation search server", "Search project docs");
    const std::string zsec = zch.pipeline.RenderCodemodeSection();
    CheckContainsAll(zsec, {"mcp__docs (1 tool)", "inline_budget = 0"});
    CheckLacks(zsec, "declare const tools:");
  }
}

TEST_CASE(
    "Codemode: image() media, outputSchema error, pendingNamespaces, and "
    "parallel edits") {
  SUBCASE("nested read returns image object and image() attaches ImageBlock") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    const std::string png = MakeMinimalPng(4, 2);
    h.Write("shot.png", png);

    const auto out = h.Code(R"JS(
      const img = await tools.read({ path: "shot.png" });
      image(img);
      return { type: img.type, mime: img.mimeType, hasData: img.data.length > 0 };
    )JS");
    REQUIRE(out.success);
    CheckContainsAll(
        out.content,
        {R"("type": "image")", R"("mime": "image/png")", R"("hasData": true)"});
    REQUIRE(out.content_blocks.size() == 2U);
    const auto* ib = std::get_if<ai::ImageBlock>(&out.content_blocks[1]);
    REQUIRE(ib != nullptr);
    CHECK(ib->mime_type == "image/png");
    const auto decoded = Base64Decode(ib->data);
    REQUIRE(decoded.has_value());
    CHECK(*decoded == png);

    // Data URL input also works directly.
    const std::string b64 = Base64Encode(std::span<const std::uint8_t>{
        reinterpret_cast<const std::uint8_t*>(png.data()), png.size()});
    const auto out2 = h.Code("image('data:image/png;base64," + b64 + "');");
    REQUIRE(out2.success);
    CheckHas(out2.content, "[attached 1 image]");
    REQUIRE(out2.content_blocks.size() == 2U);
    const auto* ib2 = std::get_if<ai::ImageBlock>(&out2.content_blocks[1]);
    REQUIRE(ib2 != nullptr);
    CHECK(ib2->mime_type == "image/png");
    CHECK(ib2->data == b64);
  }

  SUBCASE("outputSchema tool with is_error=true resolves to structured JSON") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    h.Register({
        .schema = {.name = "structured_fail",
                   .description = "Returns structured error JSON",
                   .parameters_json = R"({"type":"object"})"},
        .exposure = ToolExposure::kCodemode,
        .read_only = true,
        .output_schema_json =
            R"({"type":"object","properties":{"ok":{"type":"boolean"},"code":{"type":"string"}}})",
        .start = [](const ToolCallRequest&, auto done) -> AsyncOp {
          done(DynamicToolResult{
              .content = "not found",
              .structured_json = R"({"ok":false,"code":"NOT_FOUND"})",
              .is_error = true,
          });
          return {};
        },
    });
    const auto res =
        h.CodeJson("const r = await tools.structured_fail({}); return r;");
    CHECK(res.GetBool("ok") == false);
    CHECK(res.GetString("code") == "NOT_FOUND");
  }

  SUBCASE("pendingNamespaces transparently awaits connecting MCP server") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    bool still_connecting = true;
    std::vector<std::move_only_function<void(bool)>> waiters;
    h.pipeline.SetPendingNamespaceHooks(
        [&]() -> std::vector<std::string> {
          return still_connecting ? std::vector<std::string>{"slowsrv"}
                                  : std::vector<std::string>{};
        },
        [&](std::string_view ns,
            std::move_only_function<void(bool)> done) -> AsyncOp {
          if (!still_connecting || ns != "slowsrv") {
            if (done) done(!still_connecting);
            return {};
          }
          waiters.push_back(std::move(done));
          return {};
        });

    (void)h.loop.ScheduleTimer(EventLoop::Now() + 25ms, [&] {
      still_connecting = false;
      h.Register({
          .schema =
              {.name = "mcp__slowsrv__ping",
               .description = "Ping slow server",
               .parameters_json =
                   R"({"type":"object","properties":{"n":{"type":"integer"}}})"},
          .exposure = ToolExposure::kCodemode,
          .tool_namespace = ToolNamespace{.name = "mcp__slowsrv"},
          .read_only = true,
          .start = [](const ToolCallRequest& req, auto done) -> AsyncOp {
            done(DynamicToolResult{.content = "pong:" + req.arguments});
            return {};
          },
      });
      auto to_wake = std::move(waiters);
      waiters.clear();
      for (auto& cb : to_wake) {
        if (cb) cb(true);
      }
    });

    const auto out = h.CodeJson(R"JS(
      const a = await tools.mcp__slowsrv__ping({ n: 7 });
      const b = await tools.slowsrv.ping({ n: 8 });
      return { a, b };
    )JS");
    CheckHas(out.GetString("a").value_or(""), "7");
    CheckHas(out.GetString("b").value_or(""), "8");
  }

  SUBCASE("parallel file-scoped edits in codemode run cleanly") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    h.Write("p1.txt", "alpha\n");
    h.Write("p2.txt", "beta\n");
    const auto out = h.CodeJson(R"JS(
      const [e1, e2] = await Promise.all([
        tools.edit({ path: "p1.txt", edits: [{ old_text: "alpha", new_text: "ALPHA" }] }),
        tools.edit({ path: "p2.txt", edits: [{ old_text: "beta", new_text: "BETA" }] }),
      ]);
      return { e1, e2 };
    )JS");
    CheckHas(out.GetString("e1").value_or(""), "edited p1.txt");
    CheckHas(out.GetString("e2").value_or(""), "edited p2.txt");
    CHECK(h.ReadDisk("p1.txt") == "ALPHA\n");
    CHECK(h.ReadDisk("p2.txt") == "BETA\n");
  }
}

TEST_CASE(
    "Codemode: proxy ergonomics, TDZ hints, image persistence, nested caps, "
    "and TS validation errors") {
  SUBCASE("case/punctuation normalization and multi-level namespace chaining") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    h.Write("hello.txt", "world\n");
    h.Register(MakeStaticDynamicTool(
        "mcp__acme__get_status", "ok-status", ToolExposure::kCodemode, true,
        ToolNamespace{.name = "mcp__acme", .description = "Acme ops"},
        "Get acme status."));
    const auto out = h.CodeJson(R"JS(
      const b = await tools.Bash({ command: "printf hi" });
      const r = await tools.READ({ path: "hello.txt" });
      const rm = await tools.readMany({ paths: ["hello.txt"] });
      const n1 = await tools.mcp.acme.get_status({});
      const n2 = await tools.mcp__acme.get_status({});
      const n3 = await tools.MCP.Acme.GetStatus({});
      const n4 = await tools.acme.get_status({});
      let nsErr = "";
      try { tools.mcp.acme({}); } catch (e) { nsErr = String(e); }
      return { b: b.output, r, rmOk: rm.ok_count, n1, n2, n3, n4, nsErr };
    )JS");
    CHECK(out.GetString("b") == "hi");
    CHECK(out.GetString("r") == "world");
    CHECK(out.GetUint64("rmOk") == 1U);
    CHECK(out.GetString("n1") == "ok-status");
    CHECK(out.GetString("n2") == "ok-status");
    CHECK(out.GetString("n3") == "ok-status");
    CHECK(out.GetString("n4") == "ok-status");
    CheckContainsAll(out.GetString("nsErr").value_or(""),
                     {"is a namespace, not a tool", "api("});
  }

  SUBCASE("QuickJS TDZ shadowing error explains global hiding") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    const auto res = h.CodeRaw(R"JS(
      const api = await api("read");
      return api;
    )JS");
    CHECK_FALSE(res.success);
    CheckContainsAll(res.content, {"ReferenceError", "hides the global api",
                                   "name the variable differently"});
  }

  SUBCASE(
      "image() supports image_url, persists to disk, and survives script "
      "failure") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    // 1x1 transparent PNG
    constexpr std::string_view kPngB64 =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+"
        "M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";
    const std::string code = "image({ image_url: \"data:image/png;base64," +
                             std::string{kPngB64} +
                             "\" });\nthrow new Error(\"boom after image\");\n";
    const auto res = h.CodeRaw(code);
    CHECK_FALSE(res.success);
    CheckContainsAll(res.content, {"boom after image", "[image saved to "});
    // Must preserve the emitted ImageBlock + saved path block even on failure.
    bool saw_image = false;
    bool saw_path_block = false;
    std::string saved_path;
    for (const auto& blk : res.content_blocks) {
      if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
        const std::size_t pos = tb->text.find("[image saved to ");
        if (pos != std::string::npos) {
          saw_path_block = true;
          const std::size_t end = tb->text.find(']', pos);
          if (end != std::string::npos) {
            saved_path = tb->text.substr(pos + 16U, end - (pos + 16U));
          }
        }
      } else if (const auto* ib = std::get_if<pike::ai::ImageBlock>(&blk)) {
        saw_image = (ib->mime_type == "image/png" && ib->data == kPngB64);
      }
    }
    CHECK(saw_image);
    CHECK(saw_path_block);
    REQUIRE(!saved_path.empty());
    CHECK(std::filesystem::exists(saved_path));
    CHECK(std::filesystem::file_size(saved_path) > 20U);
  }

  SUBCASE("nested read inside codemode honors 1 MiB cap beyond 50KB") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    std::string big;
    big.reserve(90'000U);
    for (int i = 0; i < 900; ++i) {
      big += "LINE_" + std::to_string(i) + "_" + std::string(85U, 'x') + "\n";
    }
    h.Write("big.txt", big);
    const auto out = h.CodeJson(R"JS(
      const raw = await tools.read({ path: "big.txt" });
      const st = await tools.read({ path: "big.txt", structured: true });
      return { rawLen: raw.length, lines: st.lines.length, truncated: st.truncated };
    )JS");
    CHECK(out.GetUint64("rawLen") == big.size() - 1U);
    CHECK(out.GetUint64("lines") == 900U);
    CHECK(out.GetBool("truncated") == false);
  }

  SUBCASE("nested tool validation failure includes compact TS signature") {
    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    const auto out = h.CodeJson(R"JS(
      let err = "";
      try { await tools.read({}); } catch (e) { err = String(e); }
      return { err };
    )JS");
    CheckContainsAll(out.GetString("err").value_or(""),
                     {"Expected signature: tools.read(", "path: string"});
  }

  SUBCASE(
      "failure hints guide unknown tools, not-a-function, validation, "
      "ReferenceError, and SyntaxError without affecting valid scripts") {
    auto extract_hint = [](std::string_view content) -> std::string_view {
      const std::size_t pos = content.rfind("\n\nHint: ");
      if (pos == std::string_view::npos) {
        return {};
      }
      return content.substr(pos + 2U);
    };
    auto check_single_line_hint =
        [&](const ToolOutcome& r) -> std::string_view {
      const std::string_view hint = extract_hint(r.content);
      REQUIRE_FALSE(hint.empty());
      CHECK(hint.size() <= 240U);
      CHECK(hint.find('\n') == std::string_view::npos);
      CHECK(hint.find('\r') == std::string_view::npos);
      return hint;
    };

    ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
    h.Register(MakeStaticDynamicTool(
        "session_probe", "ok", ToolExposure::kCodemode, true,
        ToolNamespace{.name = "probe"}, "Probe tool.",
        R"({"type":"object","properties":{"id":{"type":"string"}},"required":["id"]})"));
    h.Register(
        MakeStaticDynamicTool("hidden_probe", "ok", ToolExposure::kHidden));
    h.Register(MakeStaticDynamicTool("model_only_probe", "ok",
                                     ToolExposure::kModelOnly));

    // (a) Calling nonexistent tools.foo() / tools.search() / tools.editFile()
    // and calling tools as a function returns an error containing the exact
    // session-available tools.* names hint within <= 240 chars.
    for (std::string_view bad_code :
         {"await tools.foo();", "await tools.search({ pattern: 'x' });",
          "await tools.editFile({ path: 'x' });",
          "await tools('read', { path: 'x' });",
          "await tools.read.foo({ path: 'x' });"}) {
      CAPTURE(bad_code);
      const auto r = h.Code(bad_code);
      CheckStop(r, ErrorCode::kToolExecutionFailed, "script_error");
      const std::string_view hint = check_single_line_hint(r);
      CheckContainsAll(
          hint, {"Hint: Available tools.*:", "read", "bash", "edit", "write",
                 "grep", "find", "read_many", "edit_many", "session_probe"});
      CheckContainsNone(hint, {"hidden_probe", "model_only_probe"});
    }

    // Session tool selection is reflected exactly in the hint.
    ToolHarness restricted{{.selection = {.cli_tools = std::vector<std::string>{
                                              "codemode", "read", "grep"}}}};
    const auto r_sub = restricted.Code("await tools.foo();");
    CheckStop(r_sub, ErrorCode::kToolExecutionFailed, "script_error");
    const std::string_view sub_hint = check_single_line_hint(r_sub);
    CheckContainsAll(sub_hint,
                     {"Hint: Available tools.*:", "read", "grep", "read_many"});
    CheckContainsNone(sub_hint, {"bash", "edit", "write", "find", "edit_many"});

    // Deterministic across repeated runs.
    CHECK(extract_hint(h.Code("await tools.foo();").content) ==
          extract_hint(h.Code("await tools.foo();").content));

    // Batch helpers and dynamic tools with required schema properties return
    // compact TS signatures on invalid argument shapes.
    for (const auto& [code, sig] :
         std::vector<std::pair<std::string_view, std::string_view>>{
             {"await tools.read_many({});",
              "Expected signature: tools.read_many("},
             {"await tools.edit_many({});",
              "Expected signature: tools.edit_many("},
             {"await tools.session_probe({});",
              "Expected signature: tools.session_probe("}}) {
      CAPTURE(code);
      const auto r = h.Code(code);
      CheckStop(r, ErrorCode::kToolExecutionFailed, "script_error", {sig});
      const std::string_view hint = check_single_line_hint(r);
      CheckHas(hint, "expected signature");
    }

    // ReferenceError & SyntaxError guidance.
    const auto ref_tool = h.Code("await read({ path: 'a.txt' });");
    CheckStop(ref_tool, ErrorCode::kToolExecutionFailed, "script_error");
    CheckContainsAll(check_single_line_hint(ref_tool),
                     {"'read' is a tool on tools", "await tools.read(args)"});

    const auto ref_node = h.Code("fs.readFileSync('a.txt');");
    CheckStop(ref_node, ErrorCode::kToolExecutionFailed, "script_error");
    CheckContainsAll(check_single_line_hint(ref_node),
                     {"No Node/browser globals", "tools.*:"});

    const auto syn_fence = h.Code("```js\nreturn 1;\n```");
    CheckStop(syn_fence, ErrorCode::kToolExecutionFailed, "script_error",
              {"SyntaxError"});
    CheckHas(check_single_line_hint(syn_fence), "code fences");

    const auto syn_import = h.Code("import fs from 'fs';");
    CheckStop(syn_import, ErrorCode::kToolExecutionFailed, "script_error",
              {"SyntaxError"});
    CheckHas(check_single_line_hint(syn_import), "import/export");

    const auto syn_bad = h.Code("const broken = ;");
    CheckStop(syn_bad, ErrorCode::kToolExecutionFailed, "script_error",
              {"SyntaxError"});
    CheckHas(check_single_line_hint(syn_bad), "async function body");

    // (b) Valid codemode scripts remain unaffected (exact output, no Hint).
    h.Write("valid.txt", "ok-line\n");
    const auto ok_ret = h.Code("return { sum: 21 + 21 };");
    REQUIRE(ok_ret.success);
    CHECK(StripCodemodeHeader(ok_ret.content) == "{\n  \"sum\": 42\n}");
    CheckLacks(ok_ret.content, "Hint:");

    const auto ok_tool = h.Code(
        "const txt = await tools.read({ path: 'valid.txt' });\n"
        "text(txt);");
    REQUIRE(ok_tool.success);
    CHECK(StripCodemodeHeader(ok_tool.content) == "ok-line");
    CheckLacks(ok_tool.content, "Hint:");
  }

  SUBCASE(
      "positional JS shorthands, read_many C++ pre-filtering, and >256 KiB / "
      "plain-text overflow summaries") {
    ToolHarness h;
    h.Write("a.txt", "line1\nmatch_alpha here\nline3\nmatch_beta here\n");
    h.Write("b.txt", "first\nsecond\nmatch_alpha again\nfourth\n");

    const auto shorthands = h.CodeJson(R"JS(
      await tools.write("written.txt", "hello positional\nsecond line\n");
      const r1 = await tools.read("written.txt");
      const r2 = await tools.read("written.txt", { offset: 2, limit: 1 });
      const rm = await tools.read_many(["a.txt", "b.txt"], {
        offset: 1,
        limit: 10,
        pattern: "match_alpha",
      });
      const gr = await tools.grep("match_alpha", "a.txt");
      const fn = await tools.find("*.txt", ".");
      const sh = await tools.bash("echo hi-pos", 5);
      const em = await tools.edit_many([
        { path: "written.txt", edits: [{ old_text: "hello positional", new_text: "edited positional" }] }
      ]);
      const rAfter = await tools.read("written.txt");
      return {
        r1,
        r2,
        rmOk: rm.ok_count,
        aHasLines: "lines" in rm.files[0],
        aMatchCount: rm.files[0].match_count,
        aFirstLine: rm.files[0].matches[0].line,
        bMatchCount: rm.files[1].match_count,
        bFirstLine: rm.files[1].matches[0].line,
        grHas: gr.includes("match_alpha"),
        fnHas: fn.includes("written.txt"),
        shOut: sh.output.trim(),
        emEdits: em.total_edits,
        rAfter,
      };
    )JS");
    CHECK(shorthands.GetString("r1") == "hello positional\nsecond line");
    CHECK(shorthands.GetString("r2") == "second line");
    CHECK(shorthands.GetInt64("rmOk") == 2);
    CHECK(shorthands.GetBool("aHasLines") == false);
    CHECK(shorthands.GetInt64("aMatchCount") == 1);
    CHECK(shorthands.GetInt64("aFirstLine") == 2);
    CHECK(shorthands.GetInt64("bMatchCount") == 1);
    CHECK(shorthands.GetInt64("bFirstLine") == 3);
    CHECK(shorthands.GetBool("grHas") == true);
    CHECK(shorthands.GetBool("fnHas") == true);
    CHECK(shorthands.GetString("shOut") == "hi-pos");
    CHECK(shorthands.GetInt64("emEdits") == 1);
    CHECK(shorthands.GetString("rAfter") == "edited positional\nsecond line");

    // Oversized JSON return > 256 KiB emits schema summary without crashing.
    const auto big_json = h.Code(R"JS(
      const rows = [];
      const pad = "x".repeat(120);
      for (let i = 0; i < 2400; ++i) rows.push({ id: i, payload: pad });
      return rows;
    )JS");
    REQUIRE(big_json.success);
    CheckContainsAll(big_json.content,
                     {"[Oversized JSON return (",
                      "exceeded Script Store cap | schema: Array<2400>",
                      "filter/map/slice inside script before returning]"});

    // Oversized plain-text output emits plain-text truncation summary.
    const auto big_text = h.Code(R"JS(
      const lines = [];
      for (let i = 0; i < 2500; ++i) lines.push("plain-row-" + i + "-" + "y".repeat(30));
      return lines.join("\n");
    )JS");
    REQUIRE(big_text.success);
    CheckContainsAll(big_text.content,
                     {"[Oversized script output (", "lines) truncated",
                      "filter/slice inside script before returning]"});
  }

  SUBCASE(
      "codemode single-line >2KB JSON preserved, read_many array/text bridge, "
      "and edit_many full-file content + upfront validation") {
    ToolHarness h;
    h.Write("f1.txt", "alpha\nbeta\n");
    h.Write("f2.txt", "gamma\ndelta\n");

    // 1. Single-line JSON output >2KB is NOT chopped at bash's 2KB
    // per_line_cap.
    const auto wide_line = h.Code(R"JS(
      const blob = "z".repeat(4500);
      return JSON.stringify({ blob, tail: "END_MARKER" });
    )JS");
    REQUIRE(wide_line.success);
    CheckContainsAll(wide_line.content, {"END_MARKER"});
    CHECK_FALSE(wide_line.spilled_output_path.has_value());

    const auto wide_opt = h.Code(R"JS(// @options: {"max_output_tokens": 2000}
      return JSON.stringify({ blob: "q".repeat(5000), tail: "OPT_END" });
    )JS");
    REQUIRE(wide_opt.success);
    CheckContainsAll(wide_opt.content, {"OPT_END"});
    CHECK_FALSE(wide_opt.spilled_output_path.has_value());

    // 2. read_many exposes .text, non-enumerable length/indexers/iterator,
    //    and toString() while keeping Object.keys & JSON.stringify clean.
    const auto rm_bridge = h.CodeJson(R"JS(
      const r = await tools.read_many(["f1.txt", "f2.txt"]);
      const iterated = [];
      for (const f of r) iterated.push(f.path + ":" + f.text);
      const serialized = JSON.parse(JSON.stringify(r));
      return {
        len: r.length,
        idx0Text: r[0].text,
        idx1Str: `${r[1]}`,
        iterated,
        keys: Object.keys(r),
        serializedHasLen: "length" in serialized,
        serializedHas0: "0" in serialized,
        okCount: r.ok_count,
      };
    )JS");
    CHECK(rm_bridge.GetInt64("len") == 2);
    CHECK(rm_bridge.GetString("idx0Text") == "alpha\nbeta");
    CHECK(rm_bridge.GetString("idx1Str") == "gamma\ndelta");
    CHECK(rm_bridge.GetBool("serializedHasLen") == false);
    CHECK(rm_bridge.GetBool("serializedHas0") == false);
    CHECK(rm_bridge.GetInt64("okCount") == 2);
    const auto& keys_v = RequireField(rm_bridge, "keys");
    REQUIRE(keys_v.AsArray() != nullptr);
    CHECK(keys_v.AsArray()->size() == 3U);

    // 3. edit_many supports full-file { path, content } (overwrite + create
    //    with nested dirs) mixed with { path, edits }.
    const auto em_mixed = h.CodeJson(R"JS(
      return await tools.edit_many({
        files: [
          { path: "f1.txt", content: "replaced-f1\n" },
          { path: "nested/dir/created.txt", content: "brand-new\n" },
          { path: "f2.txt", edits: [{ old_text: "gamma", new_text: "GAMMA" }] }
        ]
      });
    )JS");
    CHECK(em_mixed.GetInt64("total_files") == 3);
    CHECK(em_mixed.GetInt64("total_edits") == 3);
    CHECK(h.ReadDisk("f1.txt") == "replaced-f1\n");
    CHECK(h.ReadDisk("nested/dir/created.txt") == "brand-new\n");
    CHECK(h.ReadDisk("f2.txt") == "GAMMA\ndelta\n");

    // 4. edit_many rejects entries with both edits+content or neither.
    const auto em_both = h.Code(R"JS(
      await tools.edit_many({
        files: [{ path: "f1.txt", content: "x", edits: [{ old_text: "replaced", new_text: "y" }] }]
      });
    )JS");
    CheckStop(em_both, ErrorCode::kToolExecutionFailed, "script_error",
              {"either 'edits' or 'content', not both"});

    const auto em_neither = h.Code(R"JS(
      await tools.edit_many({ files: [{ path: "f1.txt" }] });
    )JS");
    CheckStop(em_neither, ErrorCode::kToolExecutionFailed, "script_error",
              {"either non-empty 'edits' or 'content'"});

    // 5. edit_many planning failure leaves existing files untouched and does
    //    not leave newly created files behind.
    const auto em_fail = h.Code(R"JS(
      await tools.edit_many({
        files: [
          { path: "f1.txt", content: "should-not-persist\n" },
          { path: "should_not_exist.txt", content: "temp\n" },
          { path: "f2.txt", edits: [{ old_text: "MISSING_TEXT", new_text: "X" }] }
        ]
      });
    )JS");
    CheckStop(em_fail, ErrorCode::kToolExecutionFailed, "script_error");
    CHECK(h.ReadDisk("f1.txt") == "replaced-f1\n");
    CHECK_FALSE(std::filesystem::exists(h.Path("should_not_exist.txt")));
  }
}
