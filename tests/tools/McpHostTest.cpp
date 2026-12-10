#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using pike::testing::FakeMcpHttpServer;
using pike::testing::FakeOAuthTokenServer;
using pike::testing::LoopbackBrowser;
using pike::testing::UrlQueryParam;

McpServerDefinition Stdio(std::string n, std::string m,
                          ToolExposure e = ToolExposure::kDirect) {
  auto d = MakeFakeStdioMcpServer(std::move(n), std::move(m), e);
  d.stdio.initialize_timeout = d.stdio.request_timeout = 5000ms;
  return d;
}

McpConfig CfgOf(std::initializer_list<McpServerDefinition> srvs) {
  return {.servers = {srvs.begin(), srvs.end()}};
}

McpHttpServerConfig OAuthCfg(std::string n, const FakeMcpHttpServer& srv,
                             const FakeOAuthTokenServer& oa, std::string creds,
                             std::string scope = {}) {
  return {.name = std::move(n),
          .url = srv.McpUrl(),
          .initialize_timeout = 5000ms,
          .request_timeout = 5000ms,
          .oauth = McpOAuthConfig{.client_id = "pike-test-client",
                                  .authorization_endpoint =
                                      oa.AuthorizationEndpoint(),
                                  .token_endpoint = oa.TokenEndpoint(),
                                  .scope = std::move(scope),
                                  .authorize_timeout = 5000ms,
                                  .token_timeout = 5000ms},
          .credential_store_path = std::move(creds)};
}

}  // namespace

TEST_CASE("McpHost: lifecycle, rollback, exposure, resources, and toggle") {
  ToolHarness h;
  auto start = [&](const McpConfig& c, bool ff = true) {
    return StartMcpHostSync(h.loop, h.pipeline, c, nullptr, {}, 10s, ff);
  };

  SUBCASE("empty, stdio+HTTP lifecycle, rollback, permissive, and bad auth") {
    auto empty = start(McpConfig{});
    REQUIRE(empty.has_value());
    CHECK_FALSE(empty->HasTools());

    const auto base = h.pipeline.ToolSchemas().size();
    FakeMcpHttpServer srv{h.loop};
    auto host = start(CfgOf(
        {Stdio("demo", "normal"), MakeHttpMcpServer("remote", srv.McpUrl())}));
    REQUIRE(host.has_value());
    CHECK(host->ServerCount() == 2);
    const auto out = h.Batch({{.id = "c1",
                               .name = "mcp__demo__echo",
                               .arguments = R"({"text":"stdio"})"},
                              {.id = "c2",
                               .name = "mcp__remote__echo",
                               .arguments = R"({"msg":"http"})"}});
    REQUIRE(out.size() == 2);
    CHECK(out[0].content == R"({"name":"echo","arguments":{"text":"stdio"}})");
    CheckHas(out[1].content, "http");
    host->Stop();
    host->Stop();
    CHECK(h.pipeline.ToolSchemas().size() == base);

    h.Register(MakeStaticDynamicTool("mcp__second__echo", "pre"));
    CheckErr(
        start(CfgOf({Stdio("first", "normal"), Stdio("second", "normal")})),
        ErrorCode::kAlreadyExists);
    CHECK_FALSE(h.pipeline.HasTool("mcp__first__echo"));
    CHECK(h.pipeline.HasTool("mcp__second__echo"));

    McpServerDefinition broken;
    broken.transport = McpTransport::kStdio;
    broken.stdio.name = "broken";
    auto perm = start(CfgOf({broken, Stdio("healthy", "normal")}), false);
    REQUIRE(perm.has_value());
    CHECK(perm->ServerCount() == 1);
    CHECK(perm->ServerSnapshots()[0].state == McpServerState::kFailed);
    perm->Stop();

    auto http = HttpClient::Create(h.loop);
    REQUIRE(http.has_value());
    std::optional<Status> ast;
    auto aop = McpHost::StartAuthenticateHttpServer(
        h.loop, *http, {.name = "bad", .url = ""},
        [&](Status s) { ast = std::move(s); });
    REQUIRE(ast.has_value());
    CHECK_FALSE(ast->has_value());
    CHECK(h.loop.IsComplete(aop.op));
  }

  SUBCASE("exposure modes, tool_search, resources, ui:// filter, and toggle") {
    auto cm = Stdio("cm", "resources", ToolExposure::kDeferred);
    cm.tool_exposure.emplace_back("fail_tool", ToolExposure::kHidden);
    auto off = Stdio("off", "normal", ToolExposure::kDirect);
    off.enabled = false;
    auto host = start(
        CfgOf({cm, Stdio("def", "normal", ToolExposure::kDeferred), off}));
    REQUIRE(host.has_value());
    CHECK(host->ServerCount() == 2);
    CHECK(FindToolSchema(h.pipeline, "tool_search").has_value());
    CHECK(FindToolSchema(h.pipeline, "tool_call").has_value());
    CHECK_FALSE(FindToolSchema(h.pipeline, "mcp__cm__echo").has_value());
    CHECK(h.pipeline.HasTool("list_mcp_resources"));
    CHECK(h.pipeline.HasTool("read_mcp_resource"));

    const std::string sec = host->RenderMcpServersSection();
    CheckHas(sec, "Fake MCP server with resources");
    CheckLacks(sec, "Second line ignored");

    const auto ro = h.Batch(
        {{.id = "r1", .name = "list_mcp_resources", .arguments = "{}"},
         {.id = "r2", .name = "list_mcp_resource_templates", .arguments = "{}"},
         {.id = "r3",
          .name = "read_mcp_resource",
          .arguments = R"({"server":"cm","uri":"file:///docs/readme.txt"})"},
         {.id = "r4",
          .name = "read_mcp_resource",
          .arguments = R"({"server":"cm","uri":"ui://widget/panel"})"}});
    REQUIRE(ro.size() == 4);
    CheckHas(ro[0].content, "file:///docs/readme.txt");
    CheckLacks(ro[0].content, "ui://widget/panel");
    CheckHas(ro[1].content, "file:///docs/{name}");
    CheckHas(ro[2].content, "Hello from MCP resource!");
    CHECK_FALSE(ro[3].success);

    const auto ts_out =
        h.Call("tool_search", R"({"query":"mcp__cm__echo"})", "ts");
    REQUIRE(ts_out.success);
    CheckContainsAll(ts_out.content, {"mcp__cm__echo", "inputSchema"});
    CHECK_FALSE(FindToolSchema(h.pipeline, "mcp__cm__echo").has_value());
    const auto tc_out = h.Call(
        "tool_call",
        R"({"name":"mcp__cm__echo","arguments":{"text":"via-tool-call"}})",
        "tc");
    REQUIRE(tc_out.success);
    CHECK(tc_out.name == "mcp__cm__echo");
    CheckHas(tc_out.content, "via-tool-call");
    REQUIRE(host->SetServerExposure("def", ToolExposure::kDirect).has_value());
    CHECK(FindToolSchema(h.pipeline, "mcp__def__echo").has_value());
    REQUIRE(host->DisableServer("def").has_value());
    CHECK_FALSE(h.pipeline.HasTool("mcp__def__echo"));
  }

  SUBCASE("hyphenated MCP server names preserve hyphens in qualified tools") {
    FakeMcpHttpServer srv{h.loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("top-secret-bearer");
    auto def = MakeHttpMcpServer("t3-code", srv.McpUrl());
    def.http.headers.emplace_back("Authorization", "Bearer top-secret-bearer");
    def.exposure = ToolExposure::kDeferred;
    auto host = start(CfgOf({def}));
    REQUIRE(host.has_value());
    CHECK(h.pipeline.HasTool("mcp__t3-code__echo"));
    CHECK_FALSE(h.pipeline.HasTool("mcp__t3_code__echo"));
    const std::string sec = host->RenderMcpServersSection();
    CheckContainsAll(sec, {"- t3-code", "`mcp__t3-code`"});
    CheckContainsNone(sec, {"top-secret-bearer", srv.McpUrl(), "http://"});
    host->Stop();
  }
}

TEST_CASE("McpHost: HTTP SSE, paging, recovery, bearer 401, OAuth PKCE") {
  ToolHarness h;

  SUBCASE("chunked SSE, paged tools, session recovery, and 401 needs-auth") {
    FakeMcpHttpServer srv{h.loop,
                          {.mode = FakeMcpHttpServer::Mode::kSse,
                           .sse_chunk_size = 7,
                           .paged_tools = true}};
    REQUIRE(srv.ok());
    auto host = StartMcpHostSync(
        h.loop, h.pipeline, CfgOf({MakeHttpMcpServer("sse", srv.McpUrl())}));
    REQUIRE(host.has_value());
    CHECK(h.pipeline.HasTool("mcp__sse__echo"));
    REQUIRE(h.pipeline.HasTool("mcp__sse__echo_page2"));
    CHECK(host->ToolCount() >= 2);
    const auto out =
        h.Call("mcp__sse__echo_page2", R"({"text":"page-two payload"})", "c1");
    CHECK(out.success);
    CheckContainsAll(out.content, {"echo_page2:", "page-two payload"});
    srv.ExpireSession();
    const auto rec = h.Call("mcp__sse__echo", R"({"k":"after-reinit"})", "c2");
    CHECK(rec.success);
    CheckHas(rec.content, "after-reinit");
    host->Stop();

    FakeMcpHttpServer sec{h.loop};
    REQUIRE(sec.ok());
    sec.RequireBearer("secret-token");
    auto res = StartMcpHostSync(
        h.loop, h.pipeline, CfgOf({MakeHttpMcpServer("secured", sec.McpUrl())}),
        nullptr, {}, 10s, false);
    REQUIRE(res.has_value());
    REQUIRE(res->ServerSnapshots().size() == 1);
    CHECK(res->ServerSnapshots()[0].state == McpServerState::kNeedsAuth);
    res->Stop();
  }

  SUBCASE("OAuth PKCE persists, removes credentials, and rejects bad state") {
    TempDir dir;
    const std::string creds = dir.Path() + "/creds.json";
    FakeMcpHttpServer srv{h.loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("oauth-live-token");
    FakeOAuthTokenServer oauth{h.loop,
                               {.access_token = "oauth-live-token",
                                .refresh_token = "oauth-refresh-token",
                                .expires_in_seconds = 3600,
                                .scope = "tools.read"}};
    REQUIRE(oauth.ok());
    oauth.SetAuthorizationCode("auth-code-99");
    auto http = HttpClient::Create(h.loop);
    REQUIRE(http.has_value());

    auto run_auth = [&](const McpHttpServerConfig& hc, auto on_url) {
      return RunOpSync<Status>(
          h.loop,
          [&](auto d) {
            return McpHost::StartAuthenticateHttpServer(
                h.loop, *http, hc, std::move(d), std::move(on_url));
          },
          10s, Fail(ErrorCode::kTimeout, "oauth timeout"));
    };
    const auto hcfg = OAuthCfg("oauth_srv", srv, oauth, creds, "tools.read");
    LoopbackBrowser br{h.loop};
    std::string presented;
    REQUIRE(run_auth(hcfg, [&](std::string_view u) {
              presented = std::string{u};
              oauth.SetCodeChallenge(UrlQueryParam(u, "code_challenge"));
              br.Visit(UrlQueryParam(u, "redirect_uri") +
                       "?code=auth-code-99&state=" + UrlQueryParam(u, "state"));
            }).has_value());
    CHECK(br.WaitAll(2000ms));
    CHECK_FALSE(presented.empty());
    CHECK(oauth.requests().size() == 1);

    bool prompted = false;
    McpServerDefinition def;
    def.transport = McpTransport::kHttp;
    def.exposure = ToolExposure::kDirect;
    def.http = hcfg;
    auto host = StartMcpHostSync(
        h.loop, h.pipeline, CfgOf({def}), nullptr,
        [&](std::string_view, std::string_view) { prompted = true; });
    REQUIRE(host.has_value());
    CHECK_FALSE(prompted);
    CHECK(host->ServerCount() == 1);
    host->Stop();

    auto r1 = McpHost::RemoveOAuthCredential(srv.McpUrl(), creds);
    REQUIRE(r1.has_value());
    CHECK(*r1);
    auto r2 = McpHost::RemoveOAuthCredential(srv.McpUrl(), creds);
    REQUIRE(r2.has_value());
    CHECK_FALSE(*r2);

    const auto bad = OAuthCfg("bad_state", srv, oauth, dir.Path() + "/b.json");
    LoopbackBrowser bbr{h.loop};
    CheckErr(run_auth(bad,
                      [&](std::string_view u) {
                        bbr.Visit(UrlQueryParam(u, "redirect_uri") +
                                  "?code=abc&state=wrong-state");
                      }),
             ErrorCode::kAuthError);
    CHECK(bbr.WaitAll(2000ms));
    CHECK(oauth.requests().size() == 1);
  }
}

TEST_CASE("McpHost: stdio paging, faults, resource fan-out, and reconnect") {
  ToolHarness h;

  SUBCASE("paged discovery and init failures") {
    auto host =
        StartMcpHostSync(h.loop, h.pipeline, CfgOf({Stdio("paged", "paged")}));
    REQUIRE(host.has_value());
    CHECK(host->ToolCount() >= 2);
    host->Stop();
    CHECK_FALSE(StartMcpHostSync(h.loop, h.pipeline,
                                 CfgOf({Stdio("dead", "crash-on-init")}))
                    .has_value());
    CheckErr(StartMcpHostSync(h.loop, h.pipeline,
                              CfgOf({Stdio("old", "bad-version")})),
             ErrorCode::kProtocolError);
  }

  SUBCASE("stdio call faults, kEnd violations, server requests, and timeouts") {
    struct Fault {
      std::string_view name, mode, args, sub;
      bool ok, repeat;
      std::optional<ErrorCode> err;
      int to_ms;
    };
    for (const auto& tc : std::vector<Fault>{
             {"flaky", "crash-call", "{}", "", false, false, {}, 5000},
             {"badframe", "malformed-call", "{}", "", false, true, {}, 5000},
             {"srvreq",
              "server-request",
              R"({"text":"ok"})",
              "ok",
              true,
              false,
              {},
              5000},
             {"rpcerr", "rpc-error", "{}", "Invalid params", false, false,
              ErrorCode::kToolExecutionFailed, 5000},
             {"slow", "slow-call", "{}", "timed out", false, false,
              ErrorCode::kTimeout, 120}}) {
      CAPTURE(tc.name);
      auto def = Stdio(std::string{tc.name}, std::string{tc.mode});
      def.stdio.request_timeout = std::chrono::milliseconds{tc.to_ms};
      auto host = StartMcpHostSync(h.loop, h.pipeline, CfgOf({std::move(def)}));
      REQUIRE(host.has_value());
      const std::string tool = "mcp__" + std::string{tc.name} + "__echo";
      const auto out = h.Call(tool, std::string{tc.args}, "c1");
      CHECK(out.success == tc.ok);
      if (tc.err) CHECK(out.error.code == *tc.err);
      if (!tc.sub.empty())
        CheckHas(tc.ok ? out.content : out.error.message, tc.sub);
      if (tc.repeat)
        CHECK_FALSE(h.Call(tool, std::string{tc.args}, "c2").success);
      host->Stop();
    }
  }

  SUBCASE("multi-server resource fan-out and reconnect re-enables server") {
    auto host = StartMcpHostSync(
        h.loop, h.pipeline,
        CfgOf({Stdio("res_a", "resources"), Stdio("res_b", "resources")}));
    REQUIRE(host.has_value());
    const auto out = h.Batch(
        {{.id = "f1", .name = "list_mcp_resources", .arguments = "{}"},
         {.id = "f2", .name = "list_mcp_resource_templates", .arguments = "{}"},
         {.id = "f3",
          .name = "list_mcp_resources",
          .arguments = R"({"server":"res_b"})"}});
    REQUIRE(out.size() == 3);
    CHECK(out[0].success);
    CheckContainsAll(out[0].content, {"res_a: file:///docs/readme.txt",
                                      "res_b: file:///docs/readme.txt"});
    CHECK(out[1].success);
    CheckContainsAll(out[1].content, {"res_a: file:///docs/{name}",
                                      "res_b: file:///docs/{name}"});
    CHECK(out[2].success);
    CheckHas(out[2].content, "res_b: file:///docs/readme.txt");
    CheckLacks(out[2].content, "res_a:");

    REQUIRE(host->DisableServer("res_a").has_value());
    CHECK_FALSE(h.pipeline.HasTool("mcp__res_a__echo"));
    const auto st = RunOpSync<Status>(
        h.loop,
        [&](auto d) {
          return host->StartReconnect(h.loop, "res_a", std::move(d), true);
        },
        10s, Fail(ErrorCode::kTimeout, "reconnect timeout"));
    CHECK(st.has_value());
    CHECK(h.pipeline.HasTool("mcp__res_a__echo"));
    host->Stop();
  }
}

TEST_CASE("McpHost: readOnlyHint classification and resource read-only tools") {
  ToolHarness h;
  std::vector<ToolApprovalRequest> prompts;

  auto accept_task =
      [](ToolApprovalRequest req,
         pike::CancelToken) -> pike::Task<Result<ToolApprovalDecision>> {
    (void)req;
    co_return ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept};
  };
  h.pipeline.SetExecutionPolicy(ExecutionPolicy::AutoAcceptEdits());
  h.pipeline.SetApprovalHandler(
      [&prompts, accept_task](ToolApprovalRequest req,
                              pike::CancelToken token) {
        prompts.push_back(req);
        return accept_task(std::move(req), std::move(token));
      });

  FakeMcpHttpServer http_srv{h.loop, {.annotated_tools = true}};
  REQUIRE(http_srv.ok());

  auto stdio_def = Stdio("ann", "annotations", ToolExposure::kDeferred);
  auto http_def = MakeHttpMcpServer("http_ann", http_srv.McpUrl());
  http_def.exposure = ToolExposure::kDirect;

  auto host =
      StartMcpHostSync(h.loop, h.pipeline, CfgOf({stdio_def, http_def}));
  REQUIRE(host.has_value());

  // 1. Read-only MCP tools (annotations.readOnlyHint == true) auto-allow under
  // AutoAcceptEdits (mcp_read_only == kAllow, mcp_mutating == kAsk) across
  // direct calls and deferred tool_call unwrapping.
  const auto ro_http = h.Call("mcp__http_ann__inspect", "{}", "h1");
  CHECK(ro_http.success);
  CHECK(prompts.empty());

  const auto ro_deferred = h.Call(
      "tool_call", R"({"name":"mcp__ann__inspect","arguments":{}})", "s1");
  CHECK(ro_deferred.success);
  CHECK(ro_deferred.name == "mcp__ann__inspect");
  CHECK(prompts.empty());

  // 2. Built-in MCP resource read tools auto-allow as kMcpReadOnly.
  const auto res_out = h.Batch(
      {{.id = "r1", .name = "list_mcp_resources", .arguments = "{}"},
       {.id = "r2", .name = "list_mcp_resource_templates", .arguments = "{}"},
       {.id = "r3",
        .name = "read_mcp_resource",
        .arguments = R"({"server":"ann","uri":"file:///docs/readme.txt"})"}});
  REQUIRE(res_out.size() == 3U);
  for (const auto& o : res_out) {
    CHECK(o.success);
  }
  CHECK(prompts.empty());

  // 3. Mutating (readOnlyHint: false), unannotated, and non-bool readOnlyHint
  // MCP tools fail closed as kMcpMutating and trigger Tool Approval prompts.
  const auto mut_http = h.Call("mcp__http_ann__mutate", "{}", "h2");
  CHECK(mut_http.success);
  REQUIRE(prompts.size() == 1U);
  CHECK(prompts[0].category == ToolCategory::kMcpMutating);
  CHECK_FALSE(prompts[0].read_only);
  CHECK(prompts[0].mcp_server == std::optional<std::string>{"http_ann"});
  CHECK(prompts[0].mcp_tool_name == std::optional<std::string>{"mutate"});

  prompts.clear();
  const auto mut_def = h.Call(
      "tool_call", R"({"name":"mcp__ann__mutate","arguments":{}})", "s2");
  CHECK(mut_def.success);
  REQUIRE(prompts.size() == 1U);
  CHECK(prompts[0].category == ToolCategory::kMcpMutating);
  CHECK_FALSE(prompts[0].read_only);

  prompts.clear();
  const auto unann_def = h.Call(
      "tool_call", R"({"name":"mcp__ann__default_tool","arguments":{}})", "s3");
  CHECK(unann_def.success);
  REQUIRE(prompts.size() == 1U);
  CHECK(prompts[0].category == ToolCategory::kMcpMutating);
  CHECK_FALSE(prompts[0].read_only);

  prompts.clear();
  const auto bad_hint_def = h.Call(
      "tool_call", R"({"name":"mcp__ann__bad_hint","arguments":{}})", "s4");
  CHECK(bad_hint_def.success);
  REQUIRE(prompts.size() == 1U);
  CHECK(prompts[0].category == ToolCategory::kMcpMutating);
  CHECK_FALSE(prompts[0].read_only);

  // 4. Under ApprovalRequired, even readOnlyHint:true tools prompt with
  // kMcpReadOnly + read_only == true + McpServerReadOnly session grant.
  prompts.clear();
  h.pipeline.SetExecutionPolicy(ExecutionPolicy::ApprovalRequired());
  const auto ro_ask = h.Call("mcp__http_ann__inspect", "{}", "h3");
  CHECK(ro_ask.success);
  REQUIRE(prompts.size() == 1U);
  CHECK(prompts[0].category == ToolCategory::kMcpReadOnly);
  CHECK(prompts[0].read_only);
  REQUIRE(prompts[0].proposed_session_grants.size() == 1U);
  CHECK(prompts[0].proposed_session_grants[0].kind ==
        SessionGrantKind::kMcpServerReadOnly);

  host->Stop();
}

TEST_CASE(
    "McpHost: stdio elicitation capability advertisement and forwarding") {
  ToolHarness h;

  SUBCASE(
      "omits elicitation capability and rejects elicitation/create when no "
      "handler attached") {
    auto host = StartMcpHostSync(h.loop, h.pipeline,
                                 CfgOf({Stdio("elic_off", "elicitation")}));
    REQUIRE(host.has_value());

    const auto caps = h.Call("mcp__elic_off__check_caps", "{}", "c1");
    REQUIRE(caps.success);
    CHECK(caps.content == "elicitation=false");

    const auto act = h.Call("mcp__elic_off__protected_action", "{}", "c2");
    REQUIRE(act.success);
    const auto reply = ParseJson(act.content);
    CHECK(reply.Find("error") != nullptr);
    CHECK(reply.Find("error")->Find("code")->AsInt64() == -32601);
    host->Stop();
  }

  SUBCASE(
      "advertises elicitation capability and forwards accept/decline/cancel "
      "verbatim") {
    std::vector<McpElicitationRequest> received;
    McpElicitationResponse next_response{};

    auto host = RunOpSync<Result<McpHost>>(
        h.loop,
        [&](auto d) {
          return McpHost::Start(
              h.loop, h.pipeline, CfgOf({Stdio("elic_on", "elicitation")}),
              std::move(d),
              {.on_elicitation = [&](McpElicitationRequest req,
                                     McpElicitationCallback cb) -> AsyncOp {
                received.push_back(std::move(req));
                const OpId op = h.loop.CreateOp();
                auto resp = next_response;
                (void)h.loop.ScheduleTimerAfter(
                    5ms, [cb = std::move(cb), resp = std::move(resp), op,
                          &loop = h.loop]() mutable {
                      if (cb) cb(std::move(resp));
                      loop.Complete(op);
                    });
                return {.op = op};
              }});
        },
        10s, Fail(ErrorCode::kTimeout, "McpHost::Start timed out"));
    REQUIRE(host.has_value());

    const auto caps = h.Call("mcp__elic_on__check_caps", "{}", "c1");
    REQUIRE(caps.success);
    CHECK(caps.content == "elicitation=true");

    // 1. Accept with structured JSON content.
    next_response = {
        .action = McpElicitationAction::kAccept,
        .content_json = R"({"confirm":true,"note":"ship it"})",
    };
    const auto acc = h.Call("mcp__elic_on__protected_action", "{}", "call-acc");
    REQUIRE(acc.success);
    REQUIRE(received.size() == 1U);
    CHECK(received[0].server_name == "elic_on");
    CHECK(received[0].tool_call_id == "call-acc");
    CHECK(received[0].message == "Confirm protected action?");
    CheckHas(received[0].requested_schema_json, "\"confirm\"");
    CheckHas(received[0].params_json, "\"extraField\":\"keep-verbatim\"");
    const auto acc_reply = ParseJson(acc.content);
    REQUIRE(acc_reply.Find("result") != nullptr);
    CHECK(acc_reply.Find("result")->GetString("action") == "accept");
    REQUIRE(acc_reply.Find("result")->Find("content") != nullptr);
    CHECK(
        acc_reply.Find("result")->Find("content")->Find("confirm")->AsBool() ==
        true);
    CHECK(acc_reply.Find("result")->Find("content")->GetString("note") ==
          "ship it");

    // 2. Decline.
    next_response = {.action = McpElicitationAction::kDecline};
    const auto dec = h.Call("mcp__elic_on__protected_action", "{}", "call-dec");
    REQUIRE(dec.success);
    const auto dec_reply = ParseJson(dec.content);
    REQUIRE(dec_reply.Find("result") != nullptr);
    CHECK(dec_reply.Find("result")->GetString("action") == "decline");
    CHECK(dec_reply.Find("result")->Find("content") == nullptr);

    // 3. Cancel.
    next_response = {.action = McpElicitationAction::kCancel};
    const auto can = h.Call("mcp__elic_on__protected_action", "{}", "call-can");
    REQUIRE(can.success);
    const auto can_reply = ParseJson(can.content);
    REQUIRE(can_reply.Find("result") != nullptr);
    CHECK(can_reply.Find("result")->GetString("action") == "cancel");

    // 4. Malformed elicitation/create params -> JSON-RPC -32602 without calling
    // handler.
    const std::size_t before_bad = received.size();
    const auto bad = h.Call("mcp__elic_on__bad_elicitation", "{}", "call-bad");
    REQUIRE(bad.success);
    CHECK(received.size() == before_bad);
    const auto bad_reply = ParseJson(bad.content);
    REQUIRE(bad_reply.Find("error") != nullptr);
    CHECK(bad_reply.Find("error")->Find("code")->AsInt64() == -32602);

    host->Stop();
  }

  SUBCASE("stopping host or server exit cancels in-flight stdio elicitation") {
    bool elic_opened = false;
    bool elic_cancelled = false;
    McpElicitationCallback held_cb{};

    auto host = RunOpSync<Result<McpHost>>(
        h.loop,
        [&](auto d) {
          return McpHost::Start(
              h.loop, h.pipeline, CfgOf({Stdio("elic_stop", "elicitation")}),
              std::move(d),
              {.on_elicitation = [&](McpElicitationRequest,
                                     McpElicitationCallback cb) -> AsyncOp {
                elic_opened = true;
                held_cb = std::move(cb);
                return {
                    .op = h.loop.CreateOp(),
                    .cancel =
                        [&]() {
                          elic_cancelled = true;
                          held_cb = {};
                        },
                };
              }});
        },
        10s, Fail(ErrorCode::kTimeout, "McpHost::Start timed out"));
    REQUIRE(host.has_value());

    std::vector<ToolOutcome> outcomes;
    std::vector<ToolCallRequest> calls = {
        {.id = "c-stop",
         .name = "mcp__elic_stop__protected_action",
         .arguments = "{}"}};
    auto batch_op = h.pipeline.StartBatch(
        calls,
        [&](std::vector<ToolOutcome> res) { outcomes = std::move(res); });
    REQUIRE(PumpUntil(h.loop, [&]() { return elic_opened; }, 5s));
    host->Stop();
    CHECK(elic_cancelled);
    REQUIRE(PumpUntil(h.loop, [&]() { return !outcomes.empty(); }, 5s));
    CHECK_FALSE(outcomes[0].success);
    (void)batch_op;
  }
}

TEST_CASE(
    "McpHost: Streamable-HTTP POST SSE elicitation capability and forwarding") {
  ToolHarness h;

  SUBCASE(
      "omits elicitation capability and returns -32601 over HTTP SSE when no "
      "handler attached") {
    FakeMcpHttpServer srv{h.loop, {.elicitation_tools = true}};
    REQUIRE(srv.ok());
    auto host =
        StartMcpHostSync(h.loop, h.pipeline,
                         CfgOf({MakeHttpMcpServer("http_off", srv.McpUrl())}));
    REQUIRE(host.has_value());

    const auto caps = h.Call("mcp__http_off__check_caps", "{}", "c1");
    REQUIRE(caps.success);
    CHECK(caps.content == "elicitation=false");

    const auto act = h.Call("mcp__http_off__protected_action", "{}", "c2");
    REQUIRE(act.success);
    const auto reply = ParseJson(act.content);
    REQUIRE(reply.Find("error") != nullptr);
    CHECK(reply.Find("error")->Find("code")->AsInt64() == -32601);
    host->Stop();
  }

  SUBCASE(
      "advertises elicitation capability and forwards accept/decline/cancel "
      "over open POST SSE") {
    FakeMcpHttpServer srv{h.loop, {.elicitation_tools = true}};
    REQUIRE(srv.ok());
    srv.RequireBearer("http-elic-secret");

    std::vector<McpElicitationRequest> received;
    McpElicitationResponse next_response{};

    auto def = MakeHttpMcpServer("t3-code", srv.McpUrl());
    def.http.headers.emplace_back("Authorization", "Bearer http-elic-secret");

    auto host = RunOpSync<Result<McpHost>>(
        h.loop,
        [&](auto d) {
          return McpHost::Start(
              h.loop, h.pipeline, CfgOf({def}), std::move(d),
              {.on_elicitation = [&](McpElicitationRequest req,
                                     McpElicitationCallback cb) -> AsyncOp {
                received.push_back(std::move(req));
                const OpId op = h.loop.CreateOp();
                auto resp = next_response;
                (void)h.loop.ScheduleTimerAfter(
                    5ms, [cb = std::move(cb), resp = std::move(resp), op,
                          &loop = h.loop]() mutable {
                      if (cb) cb(std::move(resp));
                      loop.Complete(op);
                    });
                return {.op = op};
              }});
        },
        10s, Fail(ErrorCode::kTimeout, "McpHost::Start timed out"));
    REQUIRE(host.has_value());

    const auto caps = h.Call("mcp__t3-code__check_caps", "{}", "h-caps");
    REQUIRE(caps.success);
    CHECK(caps.content == "elicitation=true");

    // 1. Accept with structured JSON content.
    next_response = {
        .action = McpElicitationAction::kAccept,
        .content_json = R"({"confirm":true,"env":"prod"})",
    };
    const auto acc = h.Call("mcp__t3-code__protected_action", "{}", "h-acc");
    REQUIRE(acc.success);
    REQUIRE(received.size() == 1U);
    if (!received.empty()) {
      CHECK(received[0].server_name == "t3-code");
      CHECK(received[0].tool_call_id == "h-acc");
      CHECK(received[0].message == "Confirm HTTP action?");
      CheckHas(received[0].requested_schema_json, "\"env\"");
      CheckHas(received[0].params_json, "\"hostMeta\":\"verbatim-http\"");
    }
    const auto acc_reply = ParseJson(acc.content);
    REQUIRE(acc_reply.Find("result") != nullptr);
    CHECK(acc_reply.Find("result")->GetString("action") == "accept");
    REQUIRE(acc_reply.Find("result")->Find("content") != nullptr);
    CHECK(
        acc_reply.Find("result")->Find("content")->Find("confirm")->AsBool() ==
        true);
    CHECK(acc_reply.Find("result")->Find("content")->GetString("env") ==
          "prod");

    // 2. Decline.
    next_response = {.action = McpElicitationAction::kDecline};
    const auto dec = h.Call("mcp__t3-code__protected_action", "{}", "h-dec");
    REQUIRE(dec.success);
    const auto dec_reply = ParseJson(dec.content);
    REQUIRE(dec_reply.Find("result") != nullptr);
    CHECK(dec_reply.Find("result")->GetString("action") == "decline");

    // 3. Cancel.
    next_response = {.action = McpElicitationAction::kCancel};
    const auto can = h.Call("mcp__t3-code__protected_action", "{}", "h-can");
    REQUIRE(can.success);
    const auto can_reply = ParseJson(can.content);
    REQUIRE(can_reply.Find("result") != nullptr);
    CHECK(can_reply.Find("result")->GetString("action") == "cancel");

    // 4. Malformed elicitation/create params -> JSON-RPC -32602 without calling
    // handler.
    const std::size_t before_bad = received.size();
    const auto bad = h.Call("mcp__t3-code__bad_elicitation", "{}", "h-bad");
    REQUIRE(bad.success);
    CHECK(received.size() == before_bad);
    const auto bad_reply = ParseJson(bad.content);
    REQUIRE(bad_reply.Find("error") != nullptr);
    CHECK(bad_reply.Find("error")->Find("code")->AsInt64() == -32602);

    host->Stop();
  }

  SUBCASE("stopping host cancels in-flight HTTP SSE elicitation") {
    FakeMcpHttpServer srv{h.loop, {.elicitation_tools = true}};
    REQUIRE(srv.ok());
    bool elic_opened = false;
    bool elic_cancelled = false;
    McpElicitationCallback held_cb{};

    auto host = RunOpSync<Result<McpHost>>(
        h.loop,
        [&](auto d) {
          return McpHost::Start(
              h.loop, h.pipeline,
              CfgOf({MakeHttpMcpServer("http_stop", srv.McpUrl())}),
              std::move(d),
              {.on_elicitation = [&](McpElicitationRequest,
                                     McpElicitationCallback cb) -> AsyncOp {
                elic_opened = true;
                held_cb = std::move(cb);
                return {
                    .op = h.loop.CreateOp(),
                    .cancel =
                        [&]() {
                          elic_cancelled = true;
                          held_cb = {};
                        },
                };
              }});
        },
        10s, Fail(ErrorCode::kTimeout, "McpHost::Start timed out"));
    REQUIRE(host.has_value());

    std::vector<ToolOutcome> outcomes;
    std::vector<ToolCallRequest> calls = {
        {.id = "h-stop",
         .name = "mcp__http_stop__protected_action",
         .arguments = "{}"}};
    (void)h.pipeline.StartBatch(calls, [&](std::vector<ToolOutcome> res) {
      outcomes = std::move(res);
    });
    REQUIRE(PumpUntil(h.loop, [&]() { return elic_opened; }, 5s));
    host->Stop();
    CHECK(elic_cancelled);
    REQUIRE(PumpUntil(h.loop, [&]() { return !outcomes.empty(); }, 5s));
    CHECK_FALSE(outcomes[0].success);
  }

  SUBCASE(
      "mid-batch synchronous destruction settles on_complete with "
      "kCancelled") {
    std::optional<McpHost> host;
    int notify_count = 0;
    host.emplace(McpHost::Create(h.loop, h.pipeline,
                                 {.on_state_changed =
                                      [&]() {
                                        ++notify_count;
                                        // Notification 1 is
                                        // StartInitialServers' initial state
                                        // broadcast; notification 2 fires
                                        // synchronously when `sync_fail` fails
                                        // inside LaunchEntryBatch while
                                        // `second_srv` is still unstarted.
                                        if (notify_count == 2) {
                                          host.reset();
                                        }
                                      },
                                  .fail_fast = false}));

    McpServerDefinition broken;
    broken.transport = McpTransport::kStdio;
    broken.stdio.name = "sync_fail";
    McpServerDefinition second = Stdio("second_srv", "normal");

    std::optional<Status> settled;
    AsyncOp op = host->StartInitialServers(
        CfgOf({broken, second}), [&](Status st) { settled = std::move(st); });
    if (!settled.has_value() && op.op != 0) {
      (void)h.loop.RunUntil(op.op, EventLoop::Now() + 2s);
    }
    REQUIRE(settled.has_value());
    CHECK_FALSE(settled->has_value());
    CHECK(settled->error().code == ErrorCode::kCancelled);
  }
}
