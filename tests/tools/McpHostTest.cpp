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
