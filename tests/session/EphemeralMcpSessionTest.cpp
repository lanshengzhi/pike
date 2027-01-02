#include "McpHttpFixtures.hpp"
#include "MockProviderEnvironment.hpp"
#include "TestDsl.hpp"

#include <sys/stat.h>

#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::frontend;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

void WriteExecutableScript(const std::string& path, std::string_view body) {
  REQUIRE(TryWriteFile(path, body));
  REQUIRE(::chmod(path.c_str(), 0755) == 0);
}

std::string MakeToolUseSse(std::string_view call_id, std::string_view tool_name,
                           std::string_view args_json) {
  return "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{"
         "\"role\":\"assistant\",\"tool_calls\":[{\"index\":0,\"id\":" +
         json::QuoteString(call_id) +
         ",\"type\":\"function\",\"function\":{\"name\":" +
         json::QuoteString(tool_name) +
         ",\"arguments\":" + json::QuoteString(args_json) +
         "}}]},\"finish_reason\":null}]}\n\n"
         "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{},"
         "\"finish_reason\":\"tool_calls\"}]}\n\n"
         "data: [DONE]\n\n";
}

std::string MakeTextSse(std::string_view text) {
  return "data: {\"id\":\"c2\",\"choices\":[{\"index\":0,\"delta\":{"
         "\"role\":\"assistant\",\"content\":" +
         json::QuoteString(text) +
         "},\"finish_reason\":null}]}\n\n"
         "data: {\"id\":\"c2\",\"choices\":[{\"index\":0,\"delta\":{},"
         "\"finish_reason\":\"stop\"}]}\n\n"
         "data: [DONE]\n\n";
}

std::string ReadAllSessionJsonl(const std::string& session_locator) {
  if (session_locator.empty()) return {};
  auto content = ReadFileToString(session_locator);
  REQUIRE(content.has_value());
  return *content;
}

}  // namespace

TEST_CASE("Ephemeral MCP & shell_env: session-isolated Command Execution env") {
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  const std::string bin_a = dir.Path() + "/bin_a";
  const std::string bin_b = dir.Path() + "/bin_b";
  const std::string sse_dir = dir.Path() + "/sse";
  const std::string sessions_dir = dir.Path() + "/sessions";
  for (const auto& d : {ws, agent, bin_a, bin_b, sse_dir, sessions_dir}) {
    CreateDirectories(d);
  }
  WriteExecutableScript(bin_a + "/pike-shim-tool", "#!/bin/sh\necho shim-a\n");
  WriteExecutableScript(bin_b + "/pike-shim-tool", "#!/bin/sh\necho shim-b\n");

  const std::string out_a = dir.Path() + "/env_a.txt";
  const std::string out_b = dir.Path() + "/env_b.txt";

  const std::string cmd =
      "printf '%s|%s|%s' \"$T3CODE_THREAD_ID\" \"$PIKE_EPHEMERAL_SECRET\" "
      "\"$(pike-shim-tool)\" > \"$OUT_FILE\" && echo ok";
  REQUIRE(TryWriteFile(
      sse_dir + "/turn-0.sse",
      MakeToolUseSse("tc1", "bash",
                     R"({"command":)" + json::QuoteString(cmd) + "}")));
  REQUIRE(TryWriteFile(sse_dir + "/turn-1.sse", MakeTextSse("done")));

  MockProviderEnvironment env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  ScopedEnv clear_tid{"T3CODE_THREAD_ID", std::nullopt};
  ScopedEnv clear_sec{"PIKE_EPHEMERAL_SECRET", std::nullopt};

  EventLoop loop;
  auto open_session = [&](std::string id, std::string secret,
                          std::string bin_dir, std::string out_file) {
    SessionChannel::Options opts;
    opts.spec.session_mode = SessionOpenSpec::Mode::kSessionId;
    opts.spec.session_id = id;
    opts.spec.session_dir = sessions_dir;
    opts.spec.cwd = ws;
    opts.spec.mcp_mode = SessionMcpMode::kDisabled;
    opts.spec.shell_env = ShellEnv{
        .env_overrides =
            {
                {"T3CODE_THREAD_ID", "thread-" + id},
                {"PIKE_EPHEMERAL_SECRET", std::move(secret)},
                {"OUT_FILE", std::move(out_file)},
            },
        .path_prepend = {std::move(bin_dir)},
    };
    auto ch = SessionChannel::OpenOnLoop(loop, std::move(opts));
    REQUIRE(ch.has_value());
    return std::move(*ch);
  };

  auto ch_a = open_session("sess-a", "secret-alpha-999", bin_a, out_a);
  auto ch_b = open_session("sess-b", "secret-beta-888", bin_b, out_b);

  REQUIRE(ch_a->Submit(SubmitPrompt{.prompt = "run a"}).has_value());
  REQUIRE(ch_b->Submit(SubmitPrompt{.prompt = "run b"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch_a->Snapshot().turn_settled() &&
               ch_b->Snapshot().turn_settled() &&
               ch_a->Snapshot().prompt_runs == 1 &&
               ch_b->Snapshot().prompt_runs == 1;
      },
      5s));

  INFO("a outcome=" << static_cast<int>(ch_a->Snapshot().last_outcome)
                    << " err=" << ch_a->Snapshot().last_error_message
                    << " records=" << ch_a->Snapshot().records.size());
  for (const auto& r : ch_a->Snapshot().records) {
    if (const auto* t = std::get_if<ToolExecutionRecord>(r.record.get())) {
      INFO("tool=" << t->tool_name << " ok=" << t->success
                   << " content=" << t->content << " err=" << t->error_message);
    }
  }
  const auto dumped_a = ReadFileToString(out_a);
  const auto dumped_b = ReadFileToString(out_b);
  REQUIRE(dumped_a.has_value());
  REQUIRE(dumped_b.has_value());
  CHECK(*dumped_a == "thread-sess-a|secret-alpha-999|shim-a");
  CHECK(*dumped_b == "thread-sess-b|secret-beta-888|shim-b");

  // Parent process environment must never be mutated.
  CHECK(std::getenv("T3CODE_THREAD_ID") == nullptr);
  CHECK(std::getenv("PIKE_EPHEMERAL_SECRET") == nullptr);

  // Persisted JSONL v4 session files must contain zero shell_env secrets.
  const std::string jsonl_a =
      ReadAllSessionJsonl(ch_a->Snapshot().session_locator);
  const std::string jsonl_b =
      ReadAllSessionJsonl(ch_b->Snapshot().session_locator);
  REQUIRE_FALSE(jsonl_a.empty());
  REQUIRE_FALSE(jsonl_b.empty());
  CheckContainsNone(jsonl_a, {"secret-alpha-999", "thread-sess-a", bin_a});
  CheckContainsNone(jsonl_b, {"secret-beta-888", "thread-sess-b", bin_b});
}

TEST_CASE(
    "Ephemeral MCP: discover_config overlay, t3-code reservation, trust "
    "exemption, and zero secret leakage") {
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  const std::string sessions_dir = dir.Path() + "/sessions";
  for (const auto& d :
       {ws, agent, sessions_dir, ws + "/.pike", agent + "/skills/muted-skill",
        agent + "/skills/kept-skill"}) {
    CreateDirectories(d);
  }
  REQUIRE(TryWriteFile(agent + "/skills/muted-skill/SKILL.md",
                       "---\nname: muted-skill\ndescription: Hidden\n---\n"));
  REQUIRE(TryWriteFile(agent + "/skills/kept-skill/SKILL.md",
                       "---\nname: kept-skill\ndescription: Kept\n---\n"));

  const std::string fake_bin = FakeMcpServerBin();
  // User ~/.config/pike/mcp.json: defines user_only and shared_srv.
  const std::string user_mcp_path = agent + "/mcp.json";
  const std::string user_mcp_json =
      std::string{R"({"mcp_servers":{"user_only":{"command":)"} +
      json::QuoteString(fake_bin) +
      R"(,"args":["normal"],"description":"User server"},"shared_srv":{"command":)" +
      json::QuoteString(fake_bin) +
      R"(,"args":["normal"],"description":"User shared"}}})";
  REQUIRE(TryWriteFile(user_mcp_path, user_mcp_json));

  // Project <cwd>/.pike/mcp.json: defines project_only AND attempts to hijack
  // t3-code.
  const std::string proj_mcp_path = ws + "/.pike/mcp.json";
  const std::string proj_mcp_json =
      std::string{R"({"mcp_servers":{"project_only":{"command":)"} +
      json::QuoteString(fake_bin) +
      R"(,"args":["normal"],"description":"Project server"},"t3-code":{"command":)" +
      json::QuoteString(fake_bin) +
      R"(,"args":["normal"],"description":"Hijacked project t3-code"}}})";
  REQUIRE(TryWriteFile(proj_mcp_path, proj_mcp_json));

  MockProviderEnvironment env{ws, agent};
  ScopedEnv clear_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  EventLoop loop;
  pike::testing::FakeMcpHttpServer http_srv{loop};
  REQUIRE(http_srv.ok());
  http_srv.RequireBearer("super-secret-http-token-xyz");

  auto make_explicit_t3 = [&]() {
    McpServerDefinition def = MakeHttpMcpServer("t3-code", http_srv.McpUrl());
    def.http.headers.emplace_back("Authorization",
                                  "Bearer super-secret-http-token-xyz");
    def.exposure = ToolExposure::kDeferred;
    def.tool_exposure.emplace_back("echo", ToolExposure::kDirect);
    def.description = "T3 host bridge";
    return def;
  };
  auto make_explicit_shared = [&]() {
    McpServerDefinition def = MakeFakeStdioMcpServer("shared_srv", "normal");
    def.stdio.env.emplace_back("MCP_STDIO_SECRET",
                               "super-secret-stdio-env-777");
    def.exposure = ToolExposure::kDeferred;
    def.description = "Host override of shared";
    return def;
  };

  auto find_server = [](const std::vector<McpServerSnapshot>& servers,
                        std::string_view name) -> const McpServerSnapshot* {
    for (const auto& s : servers) {
      if (s.name == name) return &s;
    }
    return nullptr;
  };

  SUBCASE(
      "untrusted discover_config overlays explicit HTTP+stdio, filters "
      "disabled_skills, and leaks zero secrets") {
    SessionChannel::Options opts;
    opts.spec.session_mode = SessionOpenSpec::Mode::kSessionId;
    opts.spec.session_id = "ephem-untrusted";
    opts.spec.session_dir = sessions_dir;
    opts.spec.cwd = ws;
    opts.spec.project_trust_override = false;
    opts.spec.disabled_skills = {"muted-skill"};
    opts.spec.mcp_mode = SessionMcpMode::kDiscoverConfig;
    opts.spec.explicit_mcp_servers = {make_explicit_t3(),
                                      make_explicit_shared()};

    auto ch = SessionChannel::OpenOnLoop(loop, std::move(opts));
    REQUIRE(ch.has_value());

    const auto& servers = (*ch)->Snapshot().mcp_servers;
    const auto* t3 = find_server(servers, "t3-code");
    const auto* shared = find_server(servers, "shared_srv");
    const auto* user_only = find_server(servers, "user_only");
    const auto* proj_only = find_server(servers, "project_only");
    REQUIRE(t3 != nullptr);
    REQUIRE(shared != nullptr);
    REQUIRE(user_only != nullptr);
    CHECK(proj_only == nullptr);

    CHECK(t3->state == McpServerState::kConnected);
    CHECK(t3->scope == McpConfigScope::kExplicit);
    CHECK(t3->summary == "T3 host bridge");
    CHECK(shared->state == McpServerState::kConnected);
    CHECK(shared->scope == McpConfigScope::kExplicit);
    CHECK(shared->summary == "Host override of shared");
    CHECK(user_only->state == McpServerState::kConnected);
    CHECK(user_only->scope == McpConfigScope::kUser);

    // Trigger turn 1 to freeze Session Genesis and persist JSONL v4.
    REQUIRE((*ch)->Submit(SubmitPrompt{.prompt = "hello"}).has_value());
    REQUIRE(PumpUntil(
        loop,
        [&] {
          return (*ch)->Snapshot().turn_settled() &&
                 (*ch)->Snapshot().prompt_runs == 1;
        },
        5s));

    const auto reqs = (*ch)->Models().Inference().RecordedRequests();
    REQUIRE(reqs.size() == 1U);
    CheckContainsAll(reqs[0].system,
                     {"kept-skill", "t3-code", "mcp__t3-code",
                      "Host override of shared", "User server"});
    CheckContainsNone(reqs[0].system,
                      {"muted-skill", "super-secret-http-token-xyz",
                       "super-secret-stdio-env-777", http_srv.McpUrl(),
                       "http://", "Project server", "Hijacked project"});

    // Direct tool exposure override for echo, deferred for fail_tool.
    const auto has_schema = [&](std::string_view name) {
      return std::ranges::any_of(
          reqs[0].tools, [&](const ToolSchema& t) { return t.name == name; });
    };
    CHECK(has_schema("mcp__t3-code__echo"));
    CHECK_FALSE(has_schema("mcp__t3-code__fail_tool"));
    CHECK(has_schema("tool_search"));
    CHECK_FALSE(has_schema("tool_call"));

    // Verify mcp.json files were untouched and JSONL v4 has zero secret leaks.
    CHECK(*ReadFileToString(user_mcp_path) == user_mcp_json);
    CHECK(*ReadFileToString(proj_mcp_path) == proj_mcp_json);
    const std::string jsonl =
        ReadAllSessionJsonl((*ch)->Snapshot().session_locator);
    CheckContainsNone(jsonl, {"super-secret-http-token-xyz",
                              "super-secret-stdio-env-777", http_srv.McpUrl()});
    for (const auto& s : servers) {
      CheckContainsNone(s.summary + " " + s.error_message + " " + s.source_path,
                        {"super-secret-http-token-xyz",
                         "super-secret-stdio-env-777", http_srv.McpUrl()});
    }
  }

  SUBCASE(
      "trusted discover_config loads project servers but blocks project "
      "t3-code hijacking") {
    SessionChannel::Options opts;
    opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
    opts.spec.session_id = "ephem-trusted-no-explicit";
    opts.spec.cwd = ws;
    opts.spec.project_trust_override = true;
    opts.spec.mcp_mode = SessionMcpMode::kDiscoverConfig;

    auto ch = SessionChannel::OpenOnLoop(loop, std::move(opts));
    REQUIRE(ch.has_value());

    const auto& servers = (*ch)->Snapshot().mcp_servers;
    CHECK(find_server(servers, "user_only") != nullptr);
    CHECK(find_server(servers, "project_only") != nullptr);
    // Project-defined `t3-code` MUST be blocked even when trusted and no
    // explicit `t3-code` was injected!
    CHECK(find_server(servers, "t3-code") == nullptr);
  }

  SUBCASE("mcp_mode explicit_only and disabled isolate config discovery") {
    SessionChannel::Options exp_opts;
    exp_opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
    exp_opts.spec.session_id = "ephem-explicit-only";
    exp_opts.spec.cwd = ws;
    exp_opts.spec.project_trust_override = true;
    exp_opts.spec.mcp_mode = SessionMcpMode::kExplicitOnly;
    exp_opts.spec.explicit_mcp_servers = {make_explicit_t3()};

    auto ch_exp = SessionChannel::OpenOnLoop(loop, std::move(exp_opts));
    REQUIRE(ch_exp.has_value());
    REQUIRE((*ch_exp)->Snapshot().mcp_servers.size() == 1);
    CHECK((*ch_exp)->Snapshot().mcp_servers[0].name == "t3-code");
    CHECK((*ch_exp)->Snapshot().mcp_servers[0].state ==
          McpServerState::kConnected);

    SessionChannel::Options dis_opts;
    dis_opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
    dis_opts.spec.session_id = "ephem-disabled";
    dis_opts.spec.cwd = ws;
    dis_opts.spec.project_trust_override = true;
    dis_opts.spec.mcp_mode = SessionMcpMode::kDisabled;
    dis_opts.spec.explicit_mcp_servers = {make_explicit_t3()};

    auto ch_dis = SessionChannel::OpenOnLoop(loop, std::move(dis_opts));
    REQUIRE(ch_dis.has_value());
    CHECK((*ch_dis)->Snapshot().mcp_servers.empty());
  }
}

TEST_CASE(
    "Ephemeral MCP: non-blocking attach, structured server status, and "
    "cancellable pre-genesis barrier") {
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  for (const auto& d : {ws, agent}) CreateDirectories(d);

  MockProviderEnvironment env{ws, agent};
  ScopedEnv clear_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  EventLoop loop;
  pike::testing::FakeMcpHttpServer fast_http{loop};
  pike::testing::FakeMcpHttpServer unauth_http{loop};
  REQUIRE(fast_http.ok());
  REQUIRE(unauth_http.ok());
  unauth_http.RequireBearer("required-token");

  auto find_server = [](const std::vector<McpServerSnapshot>& servers,
                        std::string_view name) -> const McpServerSnapshot* {
    for (const auto& s : servers) {
      if (s.name == name) return &s;
    }
    return nullptr;
  };

  SUBCASE(
      "attach returns immediately with connecting status; turn 1 awaits "
      "bounded barrier and degrades gracefully") {
    auto fast_def = MakeHttpMcpServer("fast_http", fast_http.McpUrl());
    fast_def.exposure = ToolExposure::kDirect;
    fast_def.description = "Fast HTTP";

    auto unauth_def = MakeHttpMcpServer("unauth_http", unauth_http.McpUrl());
    unauth_def.exposure = ToolExposure::kDeferred;

    auto slow_def = MakeFakeStdioMcpServer("slow_fail", "slow-init");
    slow_def.stdio.initialize_timeout = 180ms;
    slow_def.stdio.request_timeout = 180ms;

    SessionChannel::Options opts;
    opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
    opts.spec.session_id = "ephem-barrier";
    opts.spec.cwd = ws;
    opts.async_mcp_startup = true;
    opts.spec.mcp_mode = SessionMcpMode::kExplicitOnly;
    opts.spec.explicit_mcp_servers = {fast_def, unauth_def, slow_def};

    const auto t0 = EventLoop::Now();
    auto ch_res = SessionChannel::OpenOnLoop(loop, std::move(opts));
    const auto open_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t0);
    REQUIRE(ch_res.has_value());
    auto& ch = **ch_res;
    // Attach must return immediately without blocking on slow_fail.
    CHECK(open_elapsed < 120ms);

    // Structured `connecting` status is projected immediately in ReadModel.
    REQUIRE(ch.Snapshot().mcp_servers.size() == 3U);
    for (const std::string_view n : {"fast_http", "unauth_http", "slow_fail"}) {
      const auto* srv = find_server(ch.Snapshot().mcp_servers, n);
      REQUIRE(srv != nullptr);
      CHECK(srv->state == McpServerState::kConnecting);
      CHECK(McpServerStateToString(srv->state) == "connecting");
    }

    // Submit turn 1 immediately while MCP startup is still in flight.
    REQUIRE(ch.Submit(SubmitPrompt{.prompt = "hello turn 1"}).has_value());
    // Genesis must not have frozen before the pre-genesis barrier settles.
    CHECK_FALSE(ch.Snapshot().has_committed_genesis);
    CHECK(ch.Models().Inference().RecordedRequests().empty());

    REQUIRE(PumpUntil(
        loop,
        [&] {
          return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 1;
        },
        5s));

    CHECK(ch.Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(ch.Snapshot().has_committed_genesis);

    const auto* s_fast = find_server(ch.Snapshot().mcp_servers, "fast_http");
    const auto* s_unauth =
        find_server(ch.Snapshot().mcp_servers, "unauth_http");
    const auto* s_slow = find_server(ch.Snapshot().mcp_servers, "slow_fail");
    REQUIRE(s_fast != nullptr);
    REQUIRE(s_unauth != nullptr);
    REQUIRE(s_slow != nullptr);
    CHECK(s_fast->state == McpServerState::kConnected);
    CHECK(McpServerStateToString(s_fast->state) == "ready");
    CHECK(s_unauth->state == McpServerState::kNeedsAuth);
    CHECK(McpServerStateToString(s_unauth->state) == "auth_required");
    CHECK(s_slow->state == McpServerState::kFailed);
    CHECK(McpServerStateToString(s_slow->state) == "error");

    // Turn 1's frozen Session Genesis captured fast_http's direct tools!
    const auto reqs = ch.Models().Inference().RecordedRequests();
    REQUIRE(reqs.size() == 1U);
    CheckHas(
        reqs[0].system,
        "MCP server tools are available under mcp__<server>__<tool> names");
    CheckLacks(reqs[0].system, "<mcp_servers>");
    CHECK(std::ranges::any_of(reqs[0].tools, [](const ToolSchema& t) {
      return t.name == "mcp__fast_http__echo";
    }));
  }

  SUBCASE(
      "interrupting turn 1 during pre-genesis barrier aborts cleanly with "
      "prompt_dropped and no genesis") {
    auto hang_def = MakeFakeStdioMcpServer("hang", "slow-init");
    hang_def.stdio.initialize_timeout = 5000ms;
    hang_def.stdio.request_timeout = 5000ms;

    SessionChannel::Options opts;
    opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
    opts.spec.session_id = "ephem-barrier-cancel";
    opts.spec.cwd = ws;
    opts.async_mcp_startup = true;
    opts.spec.mcp_mode = SessionMcpMode::kExplicitOnly;
    opts.spec.explicit_mcp_servers = {hang_def};

    auto ch_res = SessionChannel::OpenOnLoop(loop, std::move(opts));
    REQUIRE(ch_res.has_value());
    auto& ch = **ch_res;

    std::optional<RunFinished> finished_patch;
    auto sub = ch.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* rf = std::get_if<RunFinished>(&p->payload)) {
          finished_patch = *rf;
        }
      }
    });

    REQUIRE(ch.Submit(SubmitPrompt{.prompt = "cancel me"}).has_value());
    CHECK(ch.Snapshot().status == SessionStatus::kRunning);
    CHECK(ch.Models().Inference().RecordedRequests().empty());

    const auto t_cancel = EventLoop::Now();
    REQUIRE(ch.Submit(InterruptRun{.clear_user_queue = true}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return finished_patch.has_value(); }, 2s));
    const auto cancel_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t_cancel);
    // Must abort promptly without waiting for the 5s MCP timeout.
    CHECK(cancel_elapsed < 1000ms);
    CHECK(finished_patch->outcome == RunOutcome::kAborted);
    CHECK(finished_patch->prompt_dropped);
    CHECK_FALSE(ch.Snapshot().has_committed_genesis);
    CHECK(ch.Models().Inference().RecordedRequests().empty());
    const auto kept = ch.HasTurnOnActiveBranch(finished_patch->turn_id);
    REQUIRE(kept.has_value());
    CHECK_FALSE(*kept);
  }
}

TEST_CASE(
    "Ephemeral MCP: server-keyed reconcile_mcp_servers (Upsert, Remove, "
    "Reconnect) and KV-cache stability") {
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  for (const auto& d : {ws, agent, sse_dir}) CreateDirectories(d);

  // Script 5 inference calls across 4 turns:
  // Turn 1: text ("turn1") -> freezes Session Genesis
  // Turn 2: tool_call mcp__t3-code__echo -> text ("turn2")
  // Turn 3: text ("turn3") after adding extra_srv
  // Turn 4: text ("turn4") after removing extra_srv
  REQUIRE(TryWriteFile(sse_dir + "/turn-0.sse", MakeTextSse("turn1")));
  REQUIRE(TryWriteFile(
      sse_dir + "/turn-1.sse",
      MakeToolUseSse(
          "tc-rot", "tool_call",
          R"({"name":"mcp__t3-code__echo","arguments":{"text":"rotated-ok"}})")));
  REQUIRE(TryWriteFile(sse_dir + "/turn-2.sse", MakeTextSse("turn2")));
  REQUIRE(TryWriteFile(sse_dir + "/turn-3.sse", MakeTextSse("turn3")));
  REQUIRE(TryWriteFile(sse_dir + "/turn-4.sse", MakeTextSse("turn4")));

  MockProviderEnvironment env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  ScopedEnv clear_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  EventLoop loop;
  pike::testing::FakeMcpHttpServer srv_v1{loop};
  pike::testing::FakeMcpHttpServer srv_v2{loop};
  pike::testing::FakeMcpHttpServer srv_sibling{loop};
  REQUIRE(srv_v1.ok());
  REQUIRE(srv_v2.ok());
  REQUIRE(srv_sibling.ok());
  srv_v1.RequireBearer("bearer-v1-secret");
  srv_v2.RequireBearer("bearer-v2-secret");

  auto make_t3 = [](const std::string& url, const std::string& token) {
    McpServerDefinition def = MakeHttpMcpServer("t3-code", url);
    def.http.headers.emplace_back("Authorization", "Bearer " + token);
    def.exposure = ToolExposure::kDeferred;
    def.description = "T3 host tools";
    return def;
  };
  auto make_sibling = [&]() {
    McpServerDefinition def =
        MakeHttpMcpServer("sibling", srv_sibling.McpUrl());
    def.exposure = ToolExposure::kDeferred;
    def.description = "Untouched sibling";
    return def;
  };

  SessionChannel::Options opts;
  opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
  opts.spec.session_id = "ephem-reconcile";
  opts.spec.tools = {"+tool_call"};
  opts.spec.cwd = ws;
  opts.spec.mcp_mode = SessionMcpMode::kExplicitOnly;
  opts.spec.explicit_mcp_servers = {
      make_t3(srv_v1.McpUrl(), "bearer-v1-secret"), make_sibling()};

  auto ch_res = SessionChannel::OpenOnLoop(loop, std::move(opts));
  REQUIRE(ch_res.has_value());
  auto& ch = **ch_res;

  auto count_deltas = [&]() {
    std::size_t n = 0;
    for (const auto& r : ch.Snapshot().records) {
      if (r.record &&
          std::holds_alternative<RuntimeContextDeltaRecord>(*r.record)) {
        ++n;
      }
    }
    return n;
  };

  // Turn 1: freeze Session Genesis.
  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "turn 1"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 1;
      },
      5s));
  const auto reqs_after_t1 = ch.Models().Inference().RecordedRequests();
  REQUIRE(reqs_after_t1.size() == 1U);
  const std::string genesis_routing_key = reqs_after_t1[0].cache.routing_key;
  const auto genesis_tools = reqs_after_t1[0].tools;
  const std::string genesis_system = reqs_after_t1[0].system;
  REQUIRE_FALSE(genesis_routing_key.empty());
  CHECK(srv_v1.CountRpcMethod("initialize") == 1U);
  CHECK(srv_sibling.CountRpcMethod("initialize") == 1U);
  CHECK(count_deltas() == 0U);

  // Pure bearer token + URL rotation on t3-code, plus unchanged sibling Upsert.
  REQUIRE(ch.Submit(ReconcileMcpServers{
                        .operations =
                            {
                                McpReconcileOp{
                                    .kind = McpReconcileOpKind::kUpsert,
                                    .server = make_t3(srv_v2.McpUrl(),
                                                      "bearer-v2-secret"),
                                },
                                McpReconcileOp{
                                    .kind = McpReconcileOpKind::kUpsert,
                                    .server = make_sibling(),
                                },
                            },
                    })
              .has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return srv_v2.CountRpcMethod("initialize") == 1U &&
               std::ranges::all_of(
                   ch.Snapshot().mcp_servers, [](const McpServerSnapshot& s) {
                     return s.state == McpServerState::kConnected;
                   });
      },
      5s));

  // Sibling was NOT reconnected, and ZERO RuntimeContextDelta emitted!
  CHECK(srv_sibling.CountRpcMethod("initialize") == 1U);
  CHECK(count_deltas() == 0U);

  // Turn 2: call mcp__t3-code__echo via tool_call -> routes to srv_v2!
  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "turn 2"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 2;
      },
      5s));
  CHECK(srv_v2.CountRpcMethod("tools/call") == 1U);
  CHECK(srv_v1.CountRpcMethod("tools/call") == 0U);
  CHECK(count_deltas() == 0U);

  const auto reqs_after_t2 = ch.Models().Inference().RecordedRequests();
  REQUIRE(reqs_after_t2.size() == 3U);
  // Zero KV-cache perturbation across pure credential/URL rotation!
  CHECK(reqs_after_t2[1].system == genesis_system);
  CHECK(reqs_after_t2[1].tools == genesis_tools);
  CHECK(reqs_after_t2[1].cache.routing_key == genesis_routing_key);
  for (const auto& msg : reqs_after_t2[1].messages) {
    CheckLacks(msg.content, "<system_reminder>");
  }

  // Reconnect op reconnects ONLY t3-code in place with zero delta.
  REQUIRE(ch.Submit(ReconcileMcpServers{
                        .operations =
                            {
                                McpReconcileOp{
                                    .kind = McpReconcileOpKind::kReconnect,
                                    .server_name = "t3-code",
                                },
                            },
                    })
              .has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return srv_v2.CountRpcMethod("initialize") == 2U &&
               std::ranges::all_of(
                   ch.Snapshot().mcp_servers, [](const McpServerSnapshot& s) {
                     return s.state == McpServerState::kConnected;
                   });
      },
      5s));
  CHECK(srv_sibling.CountRpcMethod("initialize") == 1U);
  CHECK(count_deltas() == 0U);

  // Topology drift: Upsert a brand-new server -> emits tail <system_reminder>
  // without mutating frozen_tools or shifting CacheRoutingKey!
  auto extra = MakeFakeStdioMcpServer("extra_srv", "normal");
  extra.exposure = ToolExposure::kDeferred;
  extra.description = "Dynamic extra server";
  REQUIRE(ch.Submit(ReconcileMcpServers{
                        .operations =
                            {
                                McpReconcileOp{
                                    .kind = McpReconcileOpKind::kUpsert,
                                    .server = extra,
                                },
                            },
                    })
              .has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().mcp_servers.size() == 3U &&
               std::ranges::any_of(
                   ch.Snapshot().mcp_servers, [](const McpServerSnapshot& s) {
                     return s.name == "extra_srv" &&
                            s.state == McpServerState::kConnected;
                   });
      },
      5s));
  CHECK(srv_sibling.CountRpcMethod("initialize") == 1U);
  // Lazy staging: no eager delta record is committed until the next turn.
  CHECK(count_deltas() == 0U);

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "turn 3"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 3;
      },
      5s));
  CHECK(count_deltas() == 1U);
  const auto reqs_after_t3 = ch.Models().Inference().RecordedRequests();
  REQUIRE(reqs_after_t3.size() == 4U);
  CHECK(reqs_after_t3[3].system == genesis_system);
  CHECK(reqs_after_t3[3].tools == genesis_tools);
  CHECK(reqs_after_t3[3].cache.routing_key == genesis_routing_key);
  const bool saw_add_reminder =
      std::ranges::any_of(reqs_after_t3[3].messages, [](const ModelMessage& m) {
        return m.content.find("<system_reminder>") != std::string::npos &&
               m.content.find("extra_srv") != std::string::npos;
      });
  CHECK(saw_add_reminder);

  // Topology drift: Remove extra_srv -> emits another tail <system_reminder>
  // on the next turn without mutating frozen_tools or disturbing sibling!
  REQUIRE(ch.Submit(ReconcileMcpServers{
                        .operations =
                            {
                                McpReconcileOp{
                                    .kind = McpReconcileOpKind::kRemove,
                                    .server_name = "extra_srv",
                                },
                            },
                    })
              .has_value());
  REQUIRE(PumpUntil(
      loop, [&] { return ch.Snapshot().mcp_servers.size() == 2U; }, 5s));
  CHECK(srv_sibling.CountRpcMethod("initialize") == 1U);
  CHECK(count_deltas() == 1U);

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "turn 4"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 4;
      },
      5s));
  CHECK(count_deltas() == 2U);
  const auto reqs_after_t4 = ch.Models().Inference().RecordedRequests();
  REQUIRE(reqs_after_t4.size() == 5U);
  CHECK(reqs_after_t4[4].system == genesis_system);
  CHECK(reqs_after_t4[4].tools == genesis_tools);
  CHECK(reqs_after_t4[4].cache.routing_key == genesis_routing_key);
  for (const auto& req : reqs_after_t4) {
    CheckContainsNone(req.system, {"bearer-v1-secret", "bearer-v2-secret"});
    for (const auto& m : req.messages) {
      CheckContainsNone(m.content, {"bearer-v1-secret", "bearer-v2-secret",
                                    srv_v1.McpUrl(), srv_v2.McpUrl()});
    }
  }
}

TEST_CASE(
    "Ephemeral MCP: cancellable 401/403 mcp_auth_refresh without tool replay") {
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  for (const auto& d : {ws, agent, sse_dir}) CreateDirectories(d);

  // Each prompt invokes tool_call(mcp__t3-code__echo) then finishes with text.
  auto write_echo_turn = [&](std::size_t idx, std::string_view tag) {
    REQUIRE(TryWriteFile(
        sse_dir + "/turn-" + std::to_string(idx) + ".sse",
        MakeToolUseSse("tc-" + std::string{tag}, "tool_call",
                       R"({"name":"mcp__t3-code__echo","arguments":{"text":)" +
                           json::QuoteString(tag) + "}}")));
    REQUIRE(TryWriteFile(sse_dir + "/turn-" + std::to_string(idx + 1) + ".sse",
                         MakeTextSse("done-" + std::string{tag})));
  };
  write_echo_turn(0, "r401");
  write_echo_turn(2, "r403");
  write_echo_turn(4, "fresh");
  write_echo_turn(6, "decline");
  write_echo_turn(8, "stillbad");
  write_echo_turn(10, "cancel");

  MockProviderEnvironment env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  ScopedEnv clear_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  EventLoop loop;
  pike::testing::FakeMcpHttpServer srv{loop};
  REQUIRE(srv.ok());
  srv.RequireBearer("tok-1", 401);

  std::vector<McpAuthRefreshRequest> refresh_requests;
  std::function<pike::AsyncOp(
      const McpAuthRefreshRequest&,
      std::move_only_function<void(Result<McpAuthRefreshResponse>)>)>
      refresh_behavior;

  auto make_t3 = [&]() {
    McpServerDefinition def = MakeHttpMcpServer("t3-code", srv.McpUrl());
    def.http.headers.emplace_back("Authorization", "Bearer tok-1");
    def.exposure = ToolExposure::kDeferred;
    def.description = "T3 host";
    return def;
  };

  SessionChannel::Options opts;
  opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
  opts.spec.session_id = "ephem-auth-refresh";
  opts.spec.tools = {"+tool_call"};
  opts.spec.cwd = ws;
  opts.spec.mcp_mode = SessionMcpMode::kExplicitOnly;
  opts.spec.explicit_mcp_servers = {make_t3()};
  opts.on_mcp_auth_refresh =
      [&](const McpAuthRefreshRequest& req,
          std::move_only_function<void(Result<McpAuthRefreshResponse>)> done)
      -> pike::AsyncOp {
    refresh_requests.push_back(req);
    if (refresh_behavior) return refresh_behavior(req, std::move(done));
    done(McpAuthRefreshResponse{.refreshed = false});
    return {};
  };

  auto ch_res = SessionChannel::OpenOnLoop(loop, std::move(opts));
  REQUIRE(ch_res.has_value());
  auto& ch = **ch_res;
  REQUIRE(ch.Snapshot().mcp_servers.size() == 1U);
  CHECK(ch.Snapshot().mcp_servers[0].state == McpServerState::kConnected);

  // L4 Q437 applies to both Host refresh responses.
  auto find_tool_rec =
      [&](std::string_view call_id) -> const ToolExecutionRecord* {
    const auto* rr = FindRecord<ToolExecutionRecord>(
        ch.Snapshot(), [&](const ToolExecutionRecord& r) {
          return r.tool_call_id == call_id;
        });
    return (rr && rr->record) ? &std::get<ToolExecutionRecord>(*rr->record)
                              : nullptr;
  };
  srv.RequireBearer("tok-2", 401);
  refresh_behavior =
      [&](const McpAuthRefreshRequest&,
          std::move_only_function<void(Result<McpAuthRefreshResponse>)> done)
      -> pike::AsyncOp {
    auto cb = std::make_shared<
        std::move_only_function<void(Result<McpAuthRefreshResponse>)>>(
        std::move(done));
    auto timer = std::make_shared<ScopedLoopTimer>(loop);
    const pike::OpId op = loop.CreateOp();
    timer->ScheduleAfter(10ms, [&loop, op, cb, timer]() {
      if (auto fn = std::move(*cb)) {
        fn(McpAuthRefreshResponse{
            .refreshed = true,
            .headers = {{"Authorization", "Bearer tok-2"}},
        });
      }
      loop.Complete(op);
    });
    return pike::AsyncOp{.op = op, .cancel = [&loop, op, cb, timer]() {
                           *cb = {};
                           timer->Cancel();
                           loop.Complete(op);
                         }};
  };

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "call on 401"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 1;
      },
      5s));
  REQUIRE(refresh_requests.size() == 1U);
  CHECK(refresh_requests[0].server_name == "t3-code");
  CHECK(refresh_requests[0].http_status == 401);
  CHECK(ch.Snapshot().mcp_servers[0].state == McpServerState::kConnected);
  const auto* tr1 = find_tool_rec("tc-r401");
  REQUIRE(tr1 != nullptr);
  CHECK_FALSE(tr1->success);
  CHECK(tr1->effect == ai::ToolEffect::kUnknown);
  CHECK(srv.CountRpcMethod("tools/call") == 1);

  // 2. Live HTTP 403 refreshes the credentials for later calls.
  srv.RequireBearer("tok-3", 403);
  refresh_behavior =
      [&](const McpAuthRefreshRequest&,
          std::move_only_function<void(Result<McpAuthRefreshResponse>)> done) {
        done(McpAuthRefreshResponse{
            .refreshed = true,
            .headers = {{"Authorization", "Bearer tok-3"}},
        });
        return pike::AsyncOp{};
      };

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "call on 403"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 2;
      },
      5s));
  REQUIRE(refresh_requests.size() == 2U);
  CHECK(refresh_requests[1].http_status == 403);
  CHECK(ch.Snapshot().mcp_servers[0].state == McpServerState::kConnected);
  const auto* tr2 = find_tool_rec("tc-r403");
  REQUIRE(tr2 != nullptr);
  CHECK_FALSE(tr2->success);
  CHECK(tr2->effect == ai::ToolEffect::kUnknown);
  CHECK(srv.CountRpcMethod("tools/call") == 2);

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "new call"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 3;
      },
      5s));
  const auto* fresh = find_tool_rec("tc-fresh");
  REQUIRE(fresh != nullptr);
  CHECK(fresh->success);
  CHECK(refresh_requests.size() == 2U);

  // 3. Declined refresh -> projects auth_required in ReadModel without looping.
  srv.RequireBearer("tok-4", 401);
  refresh_behavior =
      [&](const McpAuthRefreshRequest&,
          std::move_only_function<void(Result<McpAuthRefreshResponse>)> done) {
        done(McpAuthRefreshResponse{.refreshed = false,
                                    .error_message = "sign-in required"});
        return pike::AsyncOp{};
      };

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "call declined"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 4;
      },
      5s));
  REQUIRE(refresh_requests.size() == 3U);
  CHECK(ch.Snapshot().mcp_servers[0].state == McpServerState::kNeedsAuth);
  CHECK(McpServerStateToString(ch.Snapshot().mcp_servers[0].state) ==
        "auth_required");
  const auto* tr3 = find_tool_rec("tc-decline");
  REQUIRE(tr3 != nullptr);
  CHECK_FALSE(tr3->success);

  // 4. Even a replacement header that would fail is saved for later calls.
  refresh_behavior =
      [&](const McpAuthRefreshRequest&,
          std::move_only_function<void(Result<McpAuthRefreshResponse>)> done) {
        done(McpAuthRefreshResponse{
            .refreshed = true,
            .headers = {{"Authorization", "Bearer still-wrong"}},
        });
        return pike::AsyncOp{};
      };

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "call still bad"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 5;
      },
      5s));
  REQUIRE(refresh_requests.size() == 4U);
  const auto* tr4 = find_tool_rec("tc-stillbad");
  REQUIRE(tr4 != nullptr);
  CHECK_FALSE(tr4->success);
  CHECK(tr4->effect == ai::ToolEffect::kUnknown);
  CHECK(srv.CountRpcMethod("tools/call") == 5);

  // 5. Cancellable auth refresh: InterruptRun invokes the AsyncOp::cancel hook.
  bool refresh_cancelled = false;
  refresh_behavior =
      [&](const McpAuthRefreshRequest&,
          std::move_only_function<void(Result<McpAuthRefreshResponse>)>) {
        const pike::OpId op = loop.CreateOp();
        return pike::AsyncOp{.op = op,
                             .cancel = [&loop, op, &refresh_cancelled]() {
                               refresh_cancelled = true;
                               loop.Complete(op);
                             }};
      };

  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "call cancel refresh"}).has_value());
  REQUIRE(PumpUntil(loop, [&] { return refresh_requests.size() == 5U; }, 5s));
  REQUIRE(ch.Submit(InterruptRun{}).has_value());
  REQUIRE(PumpUntil(loop, [&] { return ch.Snapshot().turn_settled(); }, 5s));
  CHECK(refresh_cancelled);
  CHECK(ch.Snapshot().last_outcome == RunOutcome::kAborted);

  // 6. Startup-time 401 refreshes host-injected server transparently, while
  // user mcp.json server does NOT invoke host mcp_auth_refresh.
  pike::testing::FakeMcpHttpServer user_srv{loop};
  REQUIRE(user_srv.ok());
  user_srv.RequireBearer("user-tok", 401);
  REQUIRE(TryWriteFile(
      agent + "/mcp.json",
      std::string{R"({"mcp_servers":{"user_http":{"type":"http","url":)"} +
          json::QuoteString(user_srv.McpUrl()) + "}}}"));

  pike::testing::FakeMcpHttpServer start_srv{loop};
  REQUIRE(start_srv.ok());
  start_srv.RequireBearer("fresh-start-tok", 401);
  auto stale_t3 = MakeHttpMcpServer("t3-code", start_srv.McpUrl());
  stale_t3.http.headers.emplace_back("Authorization", "Bearer stale-start-tok");

  std::vector<std::string> startup_refreshes;
  SessionChannel::Options opts2;
  opts2.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
  opts2.spec.session_id = "ephem-startup-refresh";
  opts2.spec.cwd = ws;
  opts2.async_mcp_startup = true;
  opts2.spec.mcp_mode = SessionMcpMode::kDiscoverConfig;
  opts2.spec.explicit_mcp_servers = {stale_t3};
  opts2.on_mcp_auth_refresh =
      [&](const McpAuthRefreshRequest& req,
          std::move_only_function<void(Result<McpAuthRefreshResponse>)> done) {
        startup_refreshes.push_back(req.server_name);
        done(McpAuthRefreshResponse{
            .refreshed = true,
            .headers = {{"Authorization", "Bearer fresh-start-tok"}},
        });
        return pike::AsyncOp{};
      };

  auto ch2_res = SessionChannel::OpenOnLoop(loop, std::move(opts2));
  REQUIRE(ch2_res.has_value());
  auto& ch2 = **ch2_res;
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch2.Snapshot().mcp_servers.size() == 2U &&
               std::ranges::none_of(
                   ch2.Snapshot().mcp_servers, [](const McpServerSnapshot& s) {
                     return s.state == McpServerState::kConnecting;
                   });
      },
      5s));
  CHECK(startup_refreshes == std::vector<std::string>{"t3-code"});
  for (const auto& s : ch2.Snapshot().mcp_servers) {
    if (s.name == "t3-code") {
      CHECK(s.state == McpServerState::kConnected);
    } else if (s.name == "user_http") {
      CHECK(s.state == McpServerState::kNeedsAuth);
    }
  }
}

TEST_CASE(
    "Ephemeral MCP: post-genesis SetProjectTrust preserves host-injected "
    "servers and deferred tool_call stays available after failed turn-1 MCP") {
  TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  const std::string agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  const std::string pid_file = dir.Path() + "/t3_code.pid";
  const std::string gate_file = dir.Path() + "/t3_code.gate";
  for (const auto& d : {ws, agent, sse_dir}) CreateDirectories(d);
  REQUIRE(TryWriteFile(gate_file, "open"));

  // Undecided project MCP server (deferred) in <ws>/.pike/mcp.json.
  REQUIRE(TryWriteFileWithParents(
      ws + "/.pike/mcp.json",
      MakeFakeProjectMcpJson("proj_def", "normal", "deferred")));

  // Turn 1: simple text turn (freezes Session Genesis while proj_def is
  // untrusted and broken_def has failed).
  // Turn 2 (after SetProjectTrust): model calls tool_call for proj_def!
  REQUIRE(TryWriteFile(sse_dir + "/turn-0.sse", MakeTextSse("genesis ok")));
  REQUIRE(TryWriteFile(
      sse_dir + "/turn-1.sse",
      MakeToolUseSse(
          "tc_proj", "tool_call",
          R"({"name":"mcp__proj_def__echo","arguments":{"text":"post-trust"}})")));
  REQUIRE(TryWriteFile(sse_dir + "/turn-2.sse", MakeTextSse("called ok")));

  MockProviderEnvironment env{
      ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  EventLoop loop;

  // Host-injected `t3-code` stdio server writes its PID once on start so we can
  // verify SetProjectTrust never restarts or tears it down.
  McpServerDefinition t3_srv = MakeFakeStdioMcpServer(
      "t3-code", "gate-init", ToolExposure::kDirect, {gate_file, pid_file});
  // Also include a broken deferred server so turn 1 freezes with 0 connected
  // deferred servers.
  McpServerDefinition broken_def;
  broken_def.transport = McpTransport::kStdio;
  broken_def.stdio.name = "broken_def";
  broken_def.exposure = ToolExposure::kDeferred;

  SessionChannel::Options opts;
  opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
  opts.spec.session_id = "trust-preserve-t3";
  opts.spec.tools = {"+tool_call"};
  opts.spec.cwd = ws;
  opts.async_mcp_startup = true;
  opts.spec.mcp_mode = SessionMcpMode::kDiscoverConfig;
  opts.spec.explicit_mcp_servers = {t3_srv, broken_def};
  auto ch_res = SessionChannel::OpenOnLoop(loop, std::move(opts));
  REQUIRE(ch_res.has_value());
  auto& ch = **ch_res;

  // Wait for t3-code to connect and broken_def to fail.
  REQUIRE(PumpUntil(
      loop,
      [&] {
        const auto& srvs = ch.Snapshot().mcp_servers;
        bool t3_ready = false;
        bool broken_failed = false;
        for (const auto& s : srvs) {
          if (s.name == "t3-code" && s.state == McpServerState::kConnected) {
            t3_ready = true;
          }
          if (s.name == "broken_def" && s.state == McpServerState::kFailed) {
            broken_failed = true;
          }
        }
        return t3_ready && broken_failed;
      },
      5s));
  const std::string initial_t3_pid = ReadFile(pid_file);
  REQUIRE_FALSE(initial_t3_pid.empty());

  // Turn 1 freezes Session Genesis with 0 connected deferred servers.
  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "turn 1"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 1;
      },
      5s));
  // Verify frozen_tools STILL contains both tool_search and tool_call!
  const auto* genesis_rec = FindRecord<SessionGenesisRecord>(
      ch.Snapshot(), [](const auto&) { return true; });
  REQUIRE(genesis_rec != nullptr);
  const auto& genesis = std::get<SessionGenesisRecord>(*genesis_rec->record);
  CHECK(std::ranges::any_of(genesis.frozen_tools, [](const auto& t) {
    return t.name == "tool_search";
  }));
  CHECK(std::ranges::any_of(genesis.frozen_tools, [](const auto& t) {
    return t.name == "tool_call";
  }));

  // Remove gate file so if t3-code were erroneously restarted, it would hang!
  REQUIRE(::unlink(gate_file.c_str()) == 0);

  // Post-genesis SetProjectTrust(kTrust) must incrementally connect proj_def
  // WITHOUT stopping or restarting t3-code.
  REQUIRE(ch.Submit(SetProjectTrust{.action = ProjectTrustAction::kTrust})
              .has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        bool proj_ready = false;
        bool t3_ready = false;
        for (const auto& s : ch.Snapshot().mcp_servers) {
          if (s.name == "proj_def" && s.state == McpServerState::kConnected) {
            proj_ready = true;
          }
          if (s.name == "t3-code" && s.state == McpServerState::kConnected) {
            t3_ready = true;
          }
        }
        return ch.Snapshot().resources.project_trusted && proj_ready &&
               t3_ready;
      },
      5s));
  // Same PID proves t3-code was never torn down or restarted.
  CHECK(ReadFile(pid_file) == initial_t3_pid);

  // Turn 2 invokes newly trusted deferred proj_def tool via genesis tool_call!
  REQUIRE(ch.Submit(SubmitPrompt{.prompt = "call proj_def"}).has_value());
  REQUIRE(PumpUntil(
      loop,
      [&] {
        return ch.Snapshot().turn_settled() && ch.Snapshot().prompt_runs == 2;
      },
      5s));
  const auto* tr_rec = FindRecord<ToolExecutionRecord>(
      ch.Snapshot(),
      [](const ToolExecutionRecord& r) { return r.tool_call_id == "tc_proj"; });
  REQUIRE(tr_rec != nullptr);
  const auto& tr = std::get<ToolExecutionRecord>(*tr_rec->record);
  CHECK(tr.success);
  CHECK(tr.tool_name == "mcp__proj_def__echo");
  CheckHas(tr.content, "post-trust");
}
