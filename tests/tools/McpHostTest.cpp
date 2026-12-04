#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::ErrorCode;
using pike::EventLoop;
using pike::test::CheckContainsAll;
using pike::test::ExecuteBatchSync;
using pike::test::FindToolSchema;
using pike::test::MakeFakeStdioMcpServer;
using pike::test::MakeHttpMcpServer;
using pike::test::MakeStaticDynamicTool;
using pike::test::RunOpSync;
using pike::test::StartMcpHostSync;
using pike::test::ToolHarness;
using pike::testing::FakeMcpHttpServer;
using pike::tools::McpConfig;
using pike::tools::McpHost;
using pike::tools::McpServerDefinition;
using pike::tools::McpServerState;
using pike::tools::McpTransport;
using pike::tools::ToolCallRequest;
using pike::tools::ToolExposure;

McpServerDefinition Stdio(std::string name, std::string mode,
                          ToolExposure exp = ToolExposure::kDirect) {
  auto d = MakeFakeStdioMcpServer(std::move(name), std::move(mode), exp);
  d.stdio.initialize_timeout = 5000ms;
  d.stdio.request_timeout = 5000ms;
  return d;
}

pike::tools::McpHttpServerConfig OAuthHttpCfg(
    std::string name, const FakeMcpHttpServer& srv,
    const pike::testing::FakeOAuthTokenServer& oauth, std::string creds,
    std::string scope = {}) {
  return {.name = std::move(name),
          .url = srv.McpUrl(),
          .initialize_timeout = 5000ms,
          .request_timeout = 5000ms,
          .oauth =
              pike::tools::McpOAuthConfig{
                  .client_id = "pike-test-client",
                  .authorization_endpoint = oauth.AuthorizationEndpoint(),
                  .token_endpoint = oauth.TokenEndpoint(),
                  .scope = std::move(scope),
                  .authorize_timeout = 5000ms,
                  .token_timeout = 5000ms,
              },
          .credential_store_path = std::move(creds)};
}

}  // namespace

TEST_CASE(
    "McpHost: empty, stdio/HTTP lifecycle, conflict rollback, and "
    "fail_fast=false") {
  ToolHarness h;

  SUBCASE("empty configuration starts without tools") {
    auto empty = StartMcpHostSync(h.loop, h.pipeline, McpConfig{});
    REQUIRE(empty.has_value());
    CHECK_FALSE(empty->HasTools());
  }

  SUBCASE("stdio and HTTP tools execute and unregister when the host stops") {
    const auto base = h.pipeline.ToolSchemas().size();
    FakeMcpHttpServer srv{h.loop};
    McpConfig cfg;
    cfg.servers = {Stdio("demo", "normal"),
                   MakeHttpMcpServer("remote", srv.McpUrl())};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK(host->ServerCount() == 2);
    const std::vector<ToolCallRequest> calls{
        {.id = "c1",
         .name = "mcp__demo__echo",
         .arguments = R"({"text":"stdio"})"},
        {.id = "c2",
         .name = "mcp__remote__echo",
         .arguments = R"({"msg":"http"})"},
    };
    const auto out = h.Batch(calls);
    REQUIRE(out.size() == 2);
    CHECK(out[0].content == R"({"name":"echo","arguments":{"text":"stdio"}})");
    CHECK(out[1].content.find("http") != std::string::npos);
    host->Stop();
    host->Stop();
    CHECK(h.pipeline.ToolSchemas().size() == base);
  }

  SUBCASE("a registration conflict rolls back tools from earlier servers") {
    h.Register(MakeStaticDynamicTool("mcp__second__echo", "pre"));
    McpConfig cfg;
    cfg.servers = {Stdio("first", "normal"), Stdio("second", "normal")};
    CHECK(StartMcpHostSync(h.loop, h.pipeline, cfg).error().code ==
          ErrorCode::kAlreadyExists);
    CHECK_FALSE(h.pipeline.HasTool("mcp__first__echo"));
    CHECK(h.pipeline.HasTool("mcp__second__echo"));
  }

  SUBCASE("permissive startup retains healthy servers after validation fails") {
    McpServerDefinition broken;
    broken.transport = McpTransport::kStdio;
    broken.stdio.name = "broken";
    McpConfig cfg;
    cfg.servers = {broken, Stdio("healthy", "normal")};
    auto res = StartMcpHostSync(h.loop, h.pipeline, cfg, nullptr, {}, 10s,
                                /*fail_fast=*/false);
    REQUIRE(res.has_value());
    CHECK(res->ServerCount() == 1);
    CHECK(res->ServerSnapshots()[0].state == McpServerState::kFailed);
    res->Stop();
  }

  SUBCASE("authentication rejects an invalid URL before starting") {
    auto http = pike::HttpClient::Create(h.loop);
    REQUIRE(http.has_value());
    std::optional<pike::Status> auth_st;
    auto aop = McpHost::StartAuthenticateHttpServer(
        h.loop, *http, {.name = "bad", .url = ""},
        [&](pike::Status s) { auth_st = std::move(s); });
    REQUIRE(auth_st.has_value());
    CHECK_FALSE(auth_st->has_value());
    CHECK(h.loop.IsComplete(aop.op));
  }
}

TEST_CASE(
    "McpHost: exposure modes, tool_search, MCP resources, ui:// filtering, and "
    "live toggle") {
  ToolHarness h;
  McpConfig cfg;
  auto cm = Stdio("cm", "resources", ToolExposure::kDeferred);
  cm.tool_exposure.emplace_back("fail_tool", ToolExposure::kHidden);
  auto off = Stdio("off", "normal", ToolExposure::kDirect);
  off.enabled = false;
  cfg.servers = {cm, Stdio("def", "normal", ToolExposure::kDeferred), off};

  auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
  REQUIRE(host.has_value());
  CHECK(host->ServerCount() == 2);
  CHECK(FindToolSchema(h.pipeline, "tool_search").has_value());
  CHECK_FALSE(FindToolSchema(h.pipeline, "mcp__cm__echo").has_value());
  CHECK(h.pipeline.HasTool("list_mcp_resources"));
  CHECK(h.pipeline.HasTool("read_mcp_resource"));

  const std::string sec = host->RenderMcpServersSection();
  CHECK(sec.find("Fake MCP server with resources") != std::string::npos);
  CHECK(sec.find("Second line ignored") == std::string::npos);

  SUBCASE("lists and reads text resources while hiding UI resources") {
    const std::vector<ToolCallRequest> rcalls{
        {.id = "r1", .name = "list_mcp_resources", .arguments = "{}"},
        {.id = "r2", .name = "list_mcp_resource_templates", .arguments = "{}"},
        {.id = "r3",
         .name = "read_mcp_resource",
         .arguments = R"({"server":"cm","uri":"file:///docs/readme.txt"})"},
        {.id = "r4",
         .name = "read_mcp_resource",
         .arguments = R"({"server":"cm","uri":"ui://widget/panel"})"},
    };
    const auto ro = h.Batch(rcalls);
    REQUIRE(ro.size() == 4);
    CHECK(ro[0].content.find("file:///docs/readme.txt") != std::string::npos);
    CHECK(ro[0].content.find("ui://widget/panel") == std::string::npos);
    CHECK(ro[1].content.find("file:///docs/{name}") != std::string::npos);
    CHECK(ro[2].content.find("Hello from MCP resource!") != std::string::npos);
    CHECK_FALSE(ro[3].success);
  }

  SUBCASE("tool search exposes a matching deferred tool") {
    CHECK(h.Call("tool_search", R"({"query":"mcp__cm__echo"})", "ts").success);
    CHECK(FindToolSchema(h.pipeline, "mcp__cm__echo").has_value());
  }

  SUBCASE("changing exposure or disabling a server updates tool availability") {
    REQUIRE(host->SetServerExposure("def", ToolExposure::kDirect).has_value());
    CHECK(FindToolSchema(h.pipeline, "mcp__def__echo").has_value());
    REQUIRE(host->DisableServer("def").has_value());
    CHECK_FALSE(h.pipeline.HasTool("mcp__def__echo"));
  }
}

TEST_CASE(
    "McpHost: HTTP SSE framing, paged tool discovery, session recovery, and "
    "bearer auth") {
  ToolHarness h;

  SUBCASE("chunked SSE stream and paged tools execute end-to-end") {
    FakeMcpHttpServer srv{h.loop,
                          {.mode = FakeMcpHttpServer::Mode::kSse,
                           .sse_chunk_size = 7,
                           .paged_tools = true}};
    REQUIRE(srv.ok());
    McpConfig cfg;
    cfg.servers = {MakeHttpMcpServer("sse", srv.McpUrl())};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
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
    CHECK(rec.content.find("after-reinit") != std::string::npos);
    host->Stop();
  }

  SUBCASE("HTTP 401 marks server needs-auth when fail_fast is false") {
    FakeMcpHttpServer srv{h.loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("secret-token");
    McpConfig cfg;
    cfg.servers = {MakeHttpMcpServer("secured", srv.McpUrl())};
    auto res = StartMcpHostSync(h.loop, h.pipeline, cfg, nullptr, {}, 10s,
                                /*fail_fast=*/false);
    REQUIRE(res.has_value());
    REQUIRE(res->ServerSnapshots().size() == 1);
    CHECK(res->ServerSnapshots()[0].state == McpServerState::kNeedsAuth);
    res->Stop();
  }

  SUBCASE(
      "OAuth loopback PKCE S256 interactive flow persists, removes "
      "credentials, and rejects mismatched state") {
    pike::test::TempDir dir;
    const std::string creds = dir.Path() + "/creds.json";
    FakeMcpHttpServer srv{h.loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("oauth-live-token");
    pike::testing::FakeOAuthTokenServer oauth{
        h.loop,
        {.access_token = "oauth-live-token",
         .refresh_token = "oauth-refresh-token",
         .expires_in_seconds = 3600,
         .scope = "tools.read"}};
    REQUIRE(oauth.ok());
    oauth.SetAuthorizationCode("auth-code-99");
    auto http = pike::HttpClient::Create(h.loop);
    REQUIRE(http.has_value());

    const auto hcfg =
        OAuthHttpCfg("oauth_srv", srv, oauth, creds, "tools.read");
    pike::testing::LoopbackBrowser browser{h.loop};
    std::string presented_url;
    const auto auth_st = RunOpSync<pike::Status>(
        h.loop,
        [&](auto done) {
          return McpHost::StartAuthenticateHttpServer(
              h.loop, *http, hcfg, std::move(done),
              [&](std::string_view auth_url) {
                presented_url = std::string{auth_url};
                oauth.SetCodeChallenge(
                    pike::testing::UrlQueryParam(auth_url, "code_challenge"));
                browser.Visit(
                    pike::testing::UrlQueryParam(auth_url, "redirect_uri") +
                    "?code=auth-code-99&state=" +
                    pike::testing::UrlQueryParam(auth_url, "state"));
              });
        },
        10s, pike::Fail(ErrorCode::kTimeout, "oauth timeout"));
    REQUIRE(auth_st.has_value());
    CHECK(browser.WaitAll(2000ms));
    CHECK_FALSE(presented_url.empty());
    CHECK(oauth.requests().size() == 1);

    bool prompted_again = false;
    McpConfig cfg;
    McpServerDefinition def;
    def.transport = McpTransport::kHttp;
    def.exposure = ToolExposure::kDirect;
    def.http = hcfg;
    cfg.servers = {def};
    auto host = StartMcpHostSync(
        h.loop, h.pipeline, cfg, nullptr,
        [&](std::string_view, std::string_view) { prompted_again = true; });
    REQUIRE(host.has_value());
    CHECK_FALSE(prompted_again);
    CHECK(host->ServerCount() == 1);
    host->Stop();

    auto removed = McpHost::RemoveOAuthCredential(srv.McpUrl(), creds);
    REQUIRE(removed.has_value());
    CHECK(*removed);
    auto removed_again = McpHost::RemoveOAuthCredential(srv.McpUrl(), creds);
    REQUIRE(removed_again.has_value());
    CHECK_FALSE(*removed_again);

    // Mismatched state is rejected without calling the token endpoint.
    const auto bad_cfg =
        OAuthHttpCfg("bad_state", srv, oauth, dir.Path() + "/bad.json");
    pike::testing::LoopbackBrowser bad_browser{h.loop};
    const auto bad_st = RunOpSync<pike::Status>(
        h.loop,
        [&](auto done) {
          return McpHost::StartAuthenticateHttpServer(
              h.loop, *http, bad_cfg, std::move(done),
              [&](std::string_view auth_url) {
                bad_browser.Visit(
                    pike::testing::UrlQueryParam(auth_url, "redirect_uri") +
                    "?code=abc&state=wrong-state");
              });
        },
        10s, pike::Fail(ErrorCode::kTimeout, "oauth timeout"));
    REQUIRE_FALSE(bad_st.has_value());
    CHECK(bad_st.error().code == ErrorCode::kAuthError);
    CHECK(bad_browser.WaitAll(2000ms));
    CHECK(oauth.requests().size() == 1);
  }
}

TEST_CASE(
    "McpHost: stdio paged discovery, protocol violations, multi-server "
    "resource fan-out, and reconnect") {
  ToolHarness h;

  SUBCASE("paged stdio server discovers all pages") {
    McpConfig cfg;
    cfg.servers = {Stdio("paged", "paged")};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK(host->ToolCount() >= 2);
    host->Stop();
  }

  SUBCASE("stdio server crash or bad version during init fails Start cleanly") {
    McpConfig dead;
    dead.servers = {Stdio("dead", "crash-on-init")};
    CHECK_FALSE(StartMcpHostSync(h.loop, h.pipeline, dead).has_value());

    McpConfig bad_ver;
    bad_ver.servers = {Stdio("old", "bad-version")};
    auto ver_res = StartMcpHostSync(h.loop, h.pipeline, bad_ver);
    REQUIRE_FALSE(ver_res.has_value());
    CHECK(ver_res.error().code == ErrorCode::kProtocolError);
  }

  SUBCASE("stdio call faults, kEnd violations, server requests, and timeouts") {
    struct FaultCase {
      std::string_view name;
      std::string_view mode;
      std::string_view args;
      bool expect_ok;
      std::optional<ErrorCode> err_code;
      std::string_view substr;
      int timeout_ms;
      bool repeat_call;
    };
    const std::vector<FaultCase> cases{
        {"flaky", "crash-call", "{}", false, std::nullopt, "", 5000, false},
        {"badframe", "malformed-call", "{}", false, std::nullopt, "", 5000,
         true},
        {"srvreq", "server-request", R"({"text":"ok"})", true, std::nullopt,
         "ok", 5000, false},
        {"rpcerr", "rpc-error", "{}", false, ErrorCode::kToolExecutionFailed,
         "Invalid params", 5000, false},
        {"slow", "slow-call", "{}", false, ErrorCode::kTimeout, "timed out",
         120, false},
    };
    for (const auto& tc : cases) {
      CAPTURE(tc.name);
      McpConfig cfg;
      auto def = Stdio(std::string{tc.name}, std::string{tc.mode});
      def.stdio.request_timeout = std::chrono::milliseconds{tc.timeout_ms};
      cfg.servers = {std::move(def)};
      auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
      REQUIRE(host.has_value());
      const std::string tool = "mcp__" + std::string{tc.name} + "__echo";
      const auto out = h.Call(tool, std::string{tc.args}, "c1");
      CHECK(out.success == tc.expect_ok);
      if (tc.err_code.has_value()) CHECK(out.error.code == *tc.err_code);
      if (!tc.substr.empty()) {
        const auto& haystack = tc.expect_ok ? out.content : out.error.message;
        CHECK(haystack.find(tc.substr) != std::string::npos);
      }
      if (tc.repeat_call) {
        CHECK_FALSE(h.Call(tool, std::string{tc.args}, "c2").success);
      }
      host->Stop();
    }
  }

  SUBCASE(
      "multi-server resource fan-out aggregates across servers and reconnect "
      "re-enables a disabled server") {
    McpConfig cfg;
    cfg.servers = {Stdio("res_a", "resources"), Stdio("res_b", "resources")};
    auto host = StartMcpHostSync(h.loop, h.pipeline, cfg);
    REQUIRE(host.has_value());

    const std::vector<ToolCallRequest> fanout{
        {.id = "f1", .name = "list_mcp_resources", .arguments = "{}"},
        {.id = "f2", .name = "list_mcp_resource_templates", .arguments = "{}"},
        {.id = "f3",
         .name = "list_mcp_resources",
         .arguments = R"({"server":"res_b"})"},
    };
    const auto out = h.Batch(fanout);
    REQUIRE(out.size() == 3);
    CHECK(out[0].success);
    CheckContainsAll(out[0].content, {"res_a: file:///docs/readme.txt",
                                      "res_b: file:///docs/readme.txt"});
    CHECK(out[1].success);
    CheckContainsAll(out[1].content, {"res_a: file:///docs/{name}",
                                      "res_b: file:///docs/{name}"});
    CHECK(out[2].success);
    CHECK(out[2].content.find("res_b: file:///docs/readme.txt") !=
          std::string::npos);
    CHECK(out[2].content.find("res_a:") == std::string::npos);

    REQUIRE(host->DisableServer("res_a").has_value());
    CHECK_FALSE(h.pipeline.HasTool("mcp__res_a__echo"));
    const auto rec_st = RunOpSync<pike::Status>(
        h.loop,
        [&](auto done) {
          return host->StartReconnect(h.loop, "res_a", std::move(done),
                                      /*enable_if_disabled=*/true);
        },
        10s, pike::Fail(ErrorCode::kTimeout, "reconnect timeout"));
    CHECK(rec_st.has_value());
    CHECK(h.pipeline.HasTool("mcp__res_a__echo"));
    host->Stop();
  }
}
