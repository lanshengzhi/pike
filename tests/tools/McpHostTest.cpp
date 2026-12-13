#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"
#include "pike/support/ImageUtils.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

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
    REQUIRE(host->SetServerExposure("cm", ToolExposure::kDirect).has_value());
    const auto read_res_schema =
        FindToolSchema(h.pipeline, "read_mcp_resource");
    REQUIRE(read_res_schema.has_value());
    CheckContainsAll(read_res_schema->description,
                     {"20KB", "truncated", "artifact file",
                      "non-image binary blobs", "saved to a file"});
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

namespace {

std::uint16_t PickFreeLoopbackPort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return 0;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  socklen_t len = sizeof(addr);
  std::uint16_t port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), len) == 0 &&
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
    port = ntohs(addr.sin_port);
  }
  ::close(fd);
  return port;
}

std::string ExtractArtifactPath(std::string_view text, std::string_view prefix,
                                std::string_view suffix) {
  const std::size_t start = text.find(prefix);
  if (start == std::string_view::npos) return {};
  const std::size_t path_start = start + prefix.size();
  const std::size_t end = text.find(suffix, path_start);
  if (end == std::string_view::npos) return {};
  return std::string{text.substr(path_start, end - path_start)};
}

}  // namespace

TEST_CASE("McpHost: server-initiated ping and roots/list handling") {
  ToolHarness h;

  auto run_server_request_test = [&](std::optional<std::string> ws_override) {
    struct State {
      bool saw_roots_cap{false};
      std::map<std::string, std::string> pending_calls{};
      std::uint64_t seq{0};
    } st;

    testing::LoopbackHttpServer* srv_ptr = nullptr;
    testing::LoopbackHttpServer srv{
        h.loop, [&](std::string_view raw) -> testing::HttpResponseScript {
          const auto req = testing::ParseRecordedRequest(raw);
          if (req.method == "DELETE")
            return {.status = 200, .status_text = "OK"};
          if (req.method != "POST") {
            return {.status = 405, .status_text = "Method Not Allowed"};
          }
          const auto doc = json::Parse(req.body);
          const std::string m =
              doc ? std::string{doc->GetString("method").value_or("")} : "";
          std::string id = "0";
          if (doc && doc->Find("id")) id = json::Write(*doc->Find("id"));
          if (m == "initialize") {
            const auto* caps = doc && doc->Find("params")
                                   ? doc->Find("params")->Find("capabilities")
                                   : nullptr;
            st.saw_roots_cap =
                caps != nullptr && caps->Find("roots") != nullptr;
            return sse::JsonResponse(
                R"({"jsonrpc":"2.0","id":)" + id +
                    R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"req-srv","version":"1.0"}}})",
                200, {{"Mcp-Session-Id", "s-req"}});
          }
          if (m.starts_with("notifications/")) {
            return {.status = 202, .status_text = "Accepted"};
          }
          if (m == "tools/list") {
            return sse::JsonResponse(
                R"({"jsonrpc":"2.0","id":)" + id +
                R"(,"result":{"tools":[{"name":"send_ping","description":"Trigger server ping","inputSchema":{"type":"object"}},{"name":"send_roots","description":"Trigger server roots/list","inputSchema":{"type":"object"}}]}})");
          }
          if (m.empty() && doc && doc->Find("id") &&
              (doc->Find("result") || doc->Find("error"))) {
            std::string rid;
            if (const auto s = doc->Find("id")->AsString()) {
              rid = std::string{*s};
            } else {
              rid = json::Write(*doc->Find("id"));
            }
            if (const auto it = st.pending_calls.find(rid);
                it != st.pending_calls.end()) {
              const std::string call_id = std::move(it->second);
              st.pending_calls.erase(it);
              const std::string final_rpc =
                  R"({"jsonrpc":"2.0","id":)" + call_id +
                  R"(,"result":{"content":[{"type":"text","text":)" +
                  json::QuoteString(req.body) + R"(}],"isError":false}})";
              (void)srv_ptr->PushToStream(
                  rid, "event: message\ndata: " + final_rpc + "\n\n", true);
            }
            return {.status = 202, .status_text = "Accepted"};
          }
          if (m == "tools/call") {
            const auto* par = doc ? doc->Find("params") : nullptr;
            const std::string tool =
                par ? std::string{par->GetString("name").value_or("")} : "";
            const std::string rid = "srv-req-" + std::to_string(++st.seq);
            st.pending_calls[rid] = id;
            const std::string method =
                tool == "send_ping" ? "ping" : "roots/list";
            const std::string server_req =
                R"({"jsonrpc":"2.0","id":)" + json::QuoteString(rid) +
                R"(,"method":)" + json::QuoteString(method) + "}";
            testing::HttpResponseScript s = sse::SseResponse(
                {"event: message\ndata: " + server_req + "\n\n"});
            s.keep_open_after_chunks = true;
            s.stream_tag = rid;
            return s;
          }
          return sse::JsonResponse(
              R"({"jsonrpc":"2.0","id":)" + id +
              R"(,"error":{"code":-32601,"message":"not found"}})");
        }};
    srv_ptr = &srv;
    REQUIRE(srv.ok());

    auto def = MakeHttpMcpServer("reqsrv", srv.BaseUrl() + "/mcp");
    auto host = RunOpSync<Result<McpHost>>(
        h.loop,
        [&](auto d) {
          return McpHost::Start(h.loop, h.pipeline, CfgOf({def}), std::move(d),
                                {.workspace_root = ws_override});
        },
        10s, Fail(ErrorCode::kTimeout, "McpHost::Start timed out"));
    REQUIRE(host.has_value());

    const auto ping_out = h.Call("mcp__reqsrv__send_ping", "{}", "p1");
    REQUIRE(ping_out.success);
    const auto ping_reply = ParseJson(ping_out.content);
    REQUIRE(ping_reply.Find("result") != nullptr);
    CHECK(ping_reply.Find("result")->IsObject());
    CHECK(ping_reply.Find("error") == nullptr);

    const auto roots_out = h.Call("mcp__reqsrv__send_roots", "{}", "r1");
    REQUIRE(roots_out.success);
    const auto roots_reply = ParseJson(roots_out.content);
    host->Stop();
    return std::pair{st.saw_roots_cap, roots_reply};
  };

  SUBCASE("advertises roots and serves encoded file:// URI when configured") {
    TempDir special_parent;
    const std::string ws = special_parent.Path() + "/my project#1";
    CreateDirectories(ws);
    auto [saw_cap, roots_reply] = run_server_request_test(ws);
    CHECK(saw_cap);
    REQUIRE(roots_reply.Find("result") != nullptr);
    const auto* arr = roots_reply.Find("result")->GetArray("roots");
    REQUIRE(arr != nullptr);
    REQUIRE(arr->size() == 1U);
    const std::string uri =
        std::string{(*arr)[0].GetString("uri").value_or("")};
    CHECK(uri.starts_with("file://"));
    CheckHas(uri, "/my%20project%231");
    CHECK((*arr)[0].GetString("name") == "my project#1");
  }

  SUBCASE("omits roots capability and rejects roots/list when unconfigured") {
    auto [saw_cap, roots_reply] = run_server_request_test(std::string{});
    CHECK_FALSE(saw_cap);
    REQUIRE(roots_reply.Find("error") != nullptr);
    CHECK(roots_reply.Find("error")->Find("code")->AsInt64() == -32601);
  }
}

TEST_CASE("McpHost: 20 KiB output truncation and binary blob spilling") {
  ToolHarness h;
  TempDir art_dir;

  // Prepare deterministic oversized UTF-8 text (> 20 KiB, multi-byte glyphs
  // near the cut boundaries) and binary payloads.
  std::string huge_text;
  huge_text.reserve(30000);
  for (int i = 0; i < 700; ++i) {
    huge_text +=
        "line-" + std::to_string(i) + "-caf\xC3\xA9-payload-0123456789\n";
  }
  REQUIRE(huge_text.size() > 20U * 1024U);

  const std::string raw_pdf = std::string{"%PDF-1.7\n"} +
                              std::string{"\x00\x01\x02\xFF\xFE", 5} +
                              "binary-body";
  const std::string pdf_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(raw_pdf.data()), raw_pdf.size()});
  const std::string json_blob = R"({"hello":"from-base64-json"})";
  const std::string json_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(json_blob.data()),
      json_blob.size()});

  testing::LoopbackHttpServer srv{
      h.loop, [&](std::string_view raw) -> testing::HttpResponseScript {
        const auto req = testing::ParseRecordedRequest(raw);
        if (req.method == "DELETE") return {.status = 200, .status_text = "OK"};
        const auto doc = json::Parse(req.body);
        const std::string m =
            doc ? std::string{doc->GetString("method").value_or("")} : "";
        std::string id = "0";
        if (doc && doc->Find("id")) id = json::Write(*doc->Find("id"));
        if (m == "initialize") {
          return sse::JsonResponse(
              R"({"jsonrpc":"2.0","id":)" + id +
                  R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{},"resources":{}},"serverInfo":{"name":"big-srv","version":"1.0"}}})",
              200, {{"Mcp-Session-Id", "s-big"}});
        }
        if (m.starts_with("notifications/")) {
          return {.status = 202, .status_text = "Accepted"};
        }
        if (m == "tools/list") {
          return sse::JsonResponse(
              R"({"jsonrpc":"2.0","id":)" + id +
              R"(,"result":{"tools":[{"name":"big_text","description":"Returns >20KiB text","inputSchema":{"type":"object"}},{"name":"embedded_bin","description":"Returns embedded binary resource","inputSchema":{"type":"object"}}]}})");
        }
        if (m == "tools/call") {
          const auto* par = doc ? doc->Find("params") : nullptr;
          const std::string tool =
              par ? std::string{par->GetString("name").value_or("")} : "";
          if (tool == "big_text") {
            return sse::JsonResponse(
                R"({"jsonrpc":"2.0","id":)" + id +
                R"(,"result":{"content":[{"type":"text","text":)" +
                json::QuoteString(huge_text) + R"(}],"isError":false}})");
          }
          return sse::JsonResponse(
              R"({"jsonrpc":"2.0","id":)" + id +
              R"(,"result":{"content":[{"type":"resource","resource":{"uri":"file:///out/archive.dat","mimeType":"application/octet-stream","blob":)" +
              json::QuoteString(pdf_b64) + R"(}}],"isError":false}})");
        }
        if (m == "resources/read") {
          const auto* par = doc ? doc->Find("params") : nullptr;
          const std::string uri =
              par ? std::string{par->GetString("uri").value_or("")} : "";
          if (uri == "file:///docs/huge.txt") {
            return sse::JsonResponse(
                R"({"jsonrpc":"2.0","id":)" + id +
                R"(,"result":{"contents":[{"uri":"file:///docs/huge.txt","mimeType":"text/plain","text":)" +
                json::QuoteString(huge_text) + R"(}]}})");
          }
          if (uri == "file:///reports/q4.pdf") {
            return sse::JsonResponse(
                R"({"jsonrpc":"2.0","id":)" + id +
                R"(,"result":{"contents":[{"uri":"file:///reports/q4.pdf","mimeType":"application/pdf","blob":)" +
                json::QuoteString(pdf_b64) + R"(}]}})");
          }
          return sse::JsonResponse(
              R"({"jsonrpc":"2.0","id":)" + id +
              R"(,"result":{"contents":[{"uri":"file:///data/info.json","mimeType":"application/json","blob":)" +
              json::QuoteString(json_b64) + R"(}]}})");
        }
        return sse::JsonResponse(
            R"({"jsonrpc":"2.0","id":)" + id +
            R"(,"error":{"code":-32601,"message":"not found"}})");
      }};
  REQUIRE(srv.ok());

  auto def = MakeHttpMcpServer("big", srv.BaseUrl() + "/mcp");
  auto host = RunOpSync<Result<McpHost>>(
      h.loop,
      [&](auto d) {
        return McpHost::Start(h.loop, h.pipeline, CfgOf({def}), std::move(d),
                              {.artifacts_dir = art_dir.Path()});
      },
      10s, Fail(ErrorCode::kTimeout, "McpHost::Start timed out"));
  REQUIRE(host.has_value());

  // 1. Oversized tool text output is middle-truncated and spilled to
  // artifacts_dir.
  const auto tool_out = h.Call("mcp__big__big_text", "{}", "t1");
  REQUIRE(tool_out.success);
  CheckContainsAll(tool_out.content,
                   {"Warning: truncated output", "Total output lines: 700",
                    "chars truncated", "line-0-caf\xC3\xA9",
                    "line-699-caf\xC3\xA9", "[Full output: "});
  const std::string tool_path = ExtractArtifactPath(
      tool_out.content, "[Full output: ", " (read it with offset/limit)]");
  REQUIRE_FALSE(tool_path.empty());
  CHECK(tool_path.starts_with(art_dir.Path()));
  CHECK(ReadFile(tool_path) == huge_text);

  // 2. Oversized read_mcp_resource text output is middle-truncated & spilled.
  const auto res_txt =
      h.Call("read_mcp_resource",
             R"({"server":"big","uri":"file:///docs/huge.txt"})", "r1");
  REQUIRE(res_txt.success);
  CheckContainsAll(res_txt.content, {"Warning: truncated output",
                                     "chars truncated", "[Full output: "});
  const std::string res_txt_path = ExtractArtifactPath(
      res_txt.content, "[Full output: ", " (read it with offset/limit)]");
  REQUIRE_FALSE(res_txt_path.empty());
  CHECK(ReadFile(res_txt_path) == huge_text);

  // 3. Binary read_mcp_resource blob is decoded to disk with URI extension
  //    and structured_json references path/size instead of raw base64 blob.
  const auto res_bin =
      h.Call("read_mcp_resource",
             R"({"server":"big","uri":"file:///reports/q4.pdf"})", "r2");
  REQUIRE(res_bin.success);
  CheckContainsAll(res_bin.content,
                   {"[Binary resource file:///reports/q4.pdf (application/pdf,",
                    "saved to "});
  const std::string bin_path =
      ExtractArtifactPath(res_bin.content, "saved to ", "]");
  REQUIRE_FALSE(bin_path.empty());
  CHECK(bin_path.starts_with(art_dir.Path()));
  CHECK(bin_path.ends_with(".pdf"));
  CHECK(ReadFile(bin_path) == raw_pdf);
  REQUIRE(res_bin.structured_json.has_value());
  const auto res_bin_json = ParseJson(*res_bin.structured_json);
  const auto* contents = res_bin_json.GetArray("contents");
  REQUIRE(contents != nullptr);
  REQUIRE(contents->size() == 1U);
  CHECK((*contents)[0].GetString("path") == bin_path);
  CHECK((*contents)[0].GetInt64("size") ==
        static_cast<std::int64_t>(raw_pdf.size()));
  CHECK((*contents)[0].Find("blob") == nullptr);

  // 4. Text-MIME base64 resource blob is decoded inline as text.
  const auto res_json =
      h.Call("read_mcp_resource",
             R"({"server":"big","uri":"file:///data/info.json"})", "r3");
  REQUIRE(res_json.success);
  CHECK(res_json.content == json_blob);

  // 5. Embedded non-image binary resource inside tools/call is saved to disk.
  const auto emb_out = h.Call("mcp__big__embedded_bin", "{}", "t2");
  REQUIRE(emb_out.success);
  CheckContainsAll(emb_out.content,
                   {"[Binary resource file:///out/archive.dat", "saved to "});
  const std::string emb_path =
      ExtractArtifactPath(emb_out.content, "saved to ", "]");
  REQUIRE_FALSE(emb_path.empty());
  CHECK(emb_path.ends_with(".dat"));
  CHECK(ReadFile(emb_path) == raw_pdf);

  host->Stop();
}

TEST_CASE(
    "McpHost: OAuth client_secret, callback_port/url, and headless paste") {
  ToolHarness h;

  SUBCASE("client_secret_post and HTTP Basic fallback on token & refresh") {
    TempDir dir;
    const std::string creds = dir.Path() + "/creds.json";
    FakeMcpHttpServer srv{h.loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("secret-access-1");

    const std::string expected_secret = "s3cr3t+val";
    bool require_basic = false;
    std::vector<testing::RecordedHttpRequest> token_reqs;
    testing::LoopbackHttpServer token_srv{
        h.loop, [&](std::string_view raw) -> testing::HttpResponseScript {
          token_reqs.push_back(testing::ParseRecordedRequest(raw));
          const auto& req = token_reqs.back();
          const auto form = testing::ParseFormBody(req.body);
          const std::string grant = testing::FormValue(form, "grant_type");
          const std::string auth = req.Header("authorization");
          const bool ok_auth =
              require_basic ? auth.starts_with("Basic ")
                            : (testing::FormValue(form, "client_secret") ==
                               expected_secret);
          if (!ok_auth) {
            return sse::JsonResponse(
                R"({"error":"invalid_client","error_description":"client auth required"})",
                401, {}, "Unauthorized");
          }
          const std::string tok =
              grant == "refresh_token" ? "secret-access-2" : "secret-access-1";
          return sse::JsonResponse(
              R"({"access_token":")" + tok +
              R"(","token_type":"Bearer","refresh_token":"ref-1","expires_in":3600})");
        }};
    REQUIRE(token_srv.ok());

    auto http = HttpClient::Create(h.loop);
    REQUIRE(http.has_value());
    McpHttpServerConfig hcfg{
        .name = "sec_oauth",
        .url = srv.McpUrl(),
        .initialize_timeout = 5000ms,
        .request_timeout = 5000ms,
        .oauth =
            McpOAuthConfig{
                .client_id = "my-client",
                .client_secret = expected_secret,
                .authorization_endpoint = token_srv.BaseUrl() + "/authorize",
                .token_endpoint = token_srv.BaseUrl() + "/token",
                .authorize_timeout = 5000ms,
                .token_timeout = 5000ms,
            },
        .credential_store_path = creds,
    };

    // 1. Initial auth uses client_secret_post.
    LoopbackBrowser br{h.loop};
    const auto st1 = RunOpSync<Status>(
        h.loop,
        [&](auto d) {
          return McpHost::StartAuthenticateHttpServer(
              h.loop, *http, hcfg, std::move(d), [&](std::string_view u) {
                br.Visit(UrlQueryParam(u, "redirect_uri") +
                         "?code=c1&state=" + UrlQueryParam(u, "state"));
              });
        },
        10s, Fail(ErrorCode::kTimeout, "oauth timeout"));
    REQUIRE(st1.has_value());
    CHECK(br.WaitAll(2000ms));
    REQUIRE(token_reqs.size() == 1U);
    CHECK(testing::FormValue(testing::ParseFormBody(token_reqs[0].body),
                             "client_secret") == expected_secret);

    // 2. Refresh against a server requiring HTTP Basic auth falls back
    //    automatically after 401 and succeeds.
    require_basic = true;
    srv.RequireBearer("secret-access-2");
    REQUIRE(testing::WriteSeededCredentialStore(creds, srv.McpUrl(), "expired",
                                                "ref-1", 1, "my-client"));
    McpServerDefinition def;
    def.transport = McpTransport::kHttp;
    def.exposure = ToolExposure::kDirect;
    def.http = hcfg;
    auto host = StartMcpHostSync(h.loop, h.pipeline, CfgOf({def}));
    REQUIRE(host.has_value());
    CHECK(host->ServerCount() == 1U);
    REQUIRE(token_reqs.size() == 3U);
    CHECK(token_reqs[1].Header("authorization").empty());
    CHECK(token_reqs[2].Header("authorization").starts_with("Basic "));
    host->Stop();
  }

  SUBCASE("callback_port and callback_url bind requested port and path") {
    TempDir dir;
    FakeMcpHttpServer srv{h.loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("cb-token");
    FakeOAuthTokenServer oauth{
        h.loop, {.access_token = "cb-token", .refresh_token = "cb-ref"}};
    REQUIRE(oauth.ok());
    auto http = HttpClient::Create(h.loop);
    REQUIRE(http.has_value());

    const std::uint16_t port = PickFreeLoopbackPort();
    REQUIRE(port != 0);
    const std::string custom_cb =
        "http://127.0.0.1:" + std::to_string(port) + "/custom/oauth";
    McpHttpServerConfig hcfg =
        OAuthCfg("cb_srv", srv, oauth, dir.Path() + "/c.json");
    hcfg.oauth->callback_port = port;
    hcfg.oauth->callback_url = custom_cb;

    LoopbackBrowser br{h.loop};
    std::string seen_redirect_uri;
    const auto st = RunOpSync<Status>(
        h.loop,
        [&](auto d) {
          return McpHost::StartAuthenticateHttpServer(
              h.loop, *http, hcfg, std::move(d), [&](std::string_view u) {
                seen_redirect_uri = UrlQueryParam(u, "redirect_uri");
                br.Visit(seen_redirect_uri +
                         "?code=cb-code&state=" + UrlQueryParam(u, "state"));
              });
        },
        10s, Fail(ErrorCode::kTimeout, "oauth timeout"));
    REQUIRE(st.has_value());
    CHECK(br.WaitAll(2000ms));
    CHECK(seen_redirect_uri == custom_cb);
  }

  SUBCASE("headless pasted redirect URL completes OAuth without browser hit") {
    TempDir dir;
    FakeMcpHttpServer srv{h.loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("pasted-token");
    FakeOAuthTokenServer oauth{
        h.loop, {.access_token = "pasted-token", .refresh_token = "p-ref"}};
    REQUIRE(oauth.ok());
    oauth.SetAuthorizationCode("pasted-code-77");
    auto http = HttpClient::Create(h.loop);
    REQUIRE(http.has_value());

    const auto hcfg = OAuthCfg("paste_srv", srv, oauth, dir.Path() + "/p.json");
    std::string presented_state;
    const auto st = RunOpSync<Status>(
        h.loop,
        [&](auto d) {
          return McpHost::StartAuthenticateHttpServer(
              h.loop, *http, hcfg, std::move(d),
              [&](std::string_view u) {
                presented_state = UrlQueryParam(u, "state");
                oauth.SetCodeChallenge(UrlQueryParam(u, "code_challenge"));
              },
              [&](std::string_view expected_redirect,
                  std::move_only_function<void(Result<std::string>)> on_url) {
                const OpId op = h.loop.CreateOp();
                const std::string pasted =
                    std::string{expected_redirect} +
                    "?code=pasted-code-77&state=" + presented_state;
                (void)h.loop.ScheduleTimerAfter(
                    10ms, [cb = std::move(on_url), pasted, op,
                           &lp = h.loop]() mutable {
                      if (cb) cb(pasted);
                      lp.Complete(op);
                    });
                return AsyncOp{.op = op};
              });
        },
        10s, Fail(ErrorCode::kTimeout, "oauth paste timeout"));
    REQUIRE(st.has_value());

    // Wrong redirect URI is rejected.
    const auto bad_uri = RunOpSync<Status>(
        h.loop,
        [&](auto d) {
          return McpHost::StartAuthenticateHttpServer(
              h.loop, *http,
              OAuthCfg("bad_paste", srv, oauth, dir.Path() + "/p2.json"),
              std::move(d),
              [&](std::string_view u) {
                presented_state = UrlQueryParam(u, "state");
              },
              [&](std::string_view,
                  std::move_only_function<void(Result<std::string>)> on_url) {
                const OpId op = h.loop.CreateOp();
                const std::string wrong =
                    "http://127.0.0.1:9999/wrong?code=x&state=" +
                    presented_state;
                (void)h.loop.ScheduleTimerAfter(
                    10ms, [cb = std::move(on_url), wrong, op,
                           &lp = h.loop]() mutable {
                      if (cb) cb(wrong);
                      lp.Complete(op);
                    });
                return AsyncOp{.op = op};
              });
        },
        10s, Fail(ErrorCode::kTimeout, "oauth bad paste timeout"));
    CheckErr(bad_uri, ErrorCode::kAuthError);

    // Non-interactive McpHost::Start without on_oauth fails fast to kNeedsAuth.
    McpServerDefinition def;
    def.transport = McpTransport::kHttp;
    def.http = OAuthCfg("no_ui_oauth", srv, oauth, dir.Path() + "/empty.json");
    auto host = StartMcpHostSync(h.loop, h.pipeline, CfgOf({def}), nullptr, {},
                                 10s, false);
    REQUIRE(host.has_value());
    REQUIRE(host->ServerSnapshots().size() == 1U);
    CHECK(host->ServerSnapshots()[0].state == McpServerState::kNeedsAuth);
    host->Stop();
  }
}
