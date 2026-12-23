#include "HostClient.hpp"
#include "HttpTestRequest.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Version.hpp"

#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace probe_e2e_detail {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using namespace pike::test::sse;

struct ProbeTestDaemon {
  EventLoop& loop;
  ProcDriver procs;
  std::string sock;
  OpId op{0U};
  std::optional<ProcDriver::Outcome> exit_info;
  std::string stderr_log;

  ProbeTestDaemon(EventLoop& l, const IsolatedCliEnv& cli,
                  const std::vector<std::string>& extra_args = {},
                  std::string sock_name = "probe-daemon.sock")
      : loop(l), procs(l), sock(cli.Root() + "/" + sock_name) {
    std::vector<std::string> argv{ResolveHostTestPikeBin(), "daemon", "start",
                                  "--socket", sock};
    argv.insert(argv.end(), extra_args.begin(), extra_args.end());
    ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = cli.Root();
    cfg.stdin_pipe = true;
    cfg.retain_output = false;
    cfg.termination_grace = 200ms;
    cfg.env_unset = {"ANTHROPIC_API_KEY",  "OPENAI_API_KEY",
                     "GEMINI_API_KEY",     "GOOGLE_API_KEY",
                     "OPENROUTER_API_KEY", "PIKE_PROVIDER",
                     "PIKE_MODEL",         "PIKE_OFFLINE"};
    for (const std::string& kv : cli.Env()) {
      if (const auto eq = kv.find('='); eq != std::string::npos) {
        cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
      }
    }
    auto spawned = procs.Spawn(
        std::move(argv), std::move(cfg),
        [this](ProcDriver::Stream stream, std::string_view s) {
          if (stream == ProcDriver::Stream::kStderr) stderr_log.append(s);
        },
        [this](OpId, const ProcDriver::Outcome& e) {
          exit_info = e;
          op = 0U;
        });
    REQUIRE(spawned.has_value());
    op = *spawned;
    WaitReady();
  }

  void WaitReady() {
    const auto deadline = EventLoop::Now() + 10s;
    while (EventLoop::Now() < deadline) {
      REQUIRE_FALSE(exit_info.has_value());
      HostTestClient probe{loop};
      if (probe.ConnectUnix(sock)) {
        probe.SendLine(R"({"id":"p","type":"daemon_ping"})", false);
        if (auto line = probe.ReadNextLine(500ms);
            line.has_value() &&
            line->find("\"success\":true") != std::string::npos) {
          return;
        }
      }
      const OpId t = loop.CreateOp();
      (void)loop.ScheduleTimer(EventLoop::Now() + 25ms,
                               [this, t] { loop.Complete(t); });
      (void)loop.RunUntil(t, deadline);
    }
    CAPTURE(stderr_log);
    FAIL("probe daemon failed to become ready");
  }

  ~ProbeTestDaemon() {
    if (!exit_info.has_value() && op != 0U) {
      HostTestClient stopper{loop};
      if (stopper.ConnectUnix(sock)) {
        stopper.SendLine(R"({"id":"sd","type":"daemon_shutdown"})", false);
        (void)stopper.ReadNextLine(1s);
      }
      const auto deadline = EventLoop::Now() + 3s;
      while (!exit_info.has_value() && EventLoop::Now() < deadline) {
        const OpId t = loop.CreateOp();
        (void)loop.ScheduleTimer(EventLoop::Now() + 20ms,
                                 [this, t] { loop.Complete(t); });
        (void)loop.RunUntil(t, deadline);
      }
      if (!exit_info.has_value() && op != 0U) {
        (void)procs.Cancel(op);
      }
    }
  }
};

}  // namespace probe_e2e_detail

TEST_CASE(
    "CLI Probe: offline-first workspace-free JSON contract, declared "
    "prompt_cache, cached models, and 0600 credential warning") {
  using namespace probe_e2e_detail;
  IsolatedCliEnv cli;
  EventLoop loop;

  // Create untrusted workspace `.pike/config.json` & `.pike/skills` in CWD to
  // prove default `pike probe --json` performs ZERO workspace inspection.
  CreateDirectories(cli.Root() + "/.pike/skills/local-skill");
  WriteFile(
      cli.Root() + "/.pike/skills/local-skill/SKILL.md",
      "---\nname: local-skill\ndescription: Workspace skill\n---\nBody\n");
  WriteFile(
      cli.Root() + "/.pike/config.json",
      R"({"default_model":"ws_only/secret-model","providers":{"ws_only":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:1/v1","models":[{"id":"secret-model"}]}}})");

  // Loopback HTTP server that counts requests: must receive ZERO requests when
  // ready providers already have declared or cached models.
  int http_hits = 0;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view) -> testing::HttpResponseScript {
        ++http_hits;
        return JsonResponse(R"({"data":[{"id":"unexpected-remote"}]})", 200);
      }};
  REQUIRE(srv.ok());

  // Configure two ready routes:
  //  - `anth` (anthropic_messages) with declared model including prompt_cache &
  //    pricing
  //  - `oai_cached` (openai_responses) with cached model in
  //    model-catalog-cache.json
  // Plus one unready custom route (`unready_gw`) missing env var.
  cli.WriteConfig(
      R"({"default_model":"anth/claude-sonnet-4","enabled_models":["anth/claude-sonnet-4","oai_cached/gpt-5"],"default_tools":["+codemode"],"codemode":{"mode":"on"},"cache_retention":"long","prompt_cache_scope":"session","providers":{"anth":{"protocol":"anthropic_messages","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"claude-sonnet-4","name":"Claude Sonnet 4","context_window":200000,"max_output_tokens":64000,"input_modalities":["text","image"],"reasoning_levels":["low","medium","high"],"prompt_cache":{"short_ttl_seconds":300,"long_ttl_seconds":3600},"pricing":{"input_per_million":3.0,"output_per_million":15.0,"cache_read_per_million":0.3,"cache_write_per_million":3.75,"cache_write_1h_per_million":6.0}}]},"oai_cached":{"protocol":"openai_responses","base_url":")" +
      srv.BaseUrl() +
      R"(/v1"},"unready_gw":{"protocol":"openai_chat_completions","base_url":"https://unready.example.test/v1","api_key_env":"PIKE_TEST_UNSET_KEY"}}})");

  // Populate local model-catalog-cache.json for `oai_cached`.
  CreateDirectories(cli.StateDir());
  const std::string cache_path =
      pike::config::ModelCatalogCachePath(cli.StateDir());
  WriteFile(
      cache_path,
      R"({"version":1,"providers":{"oai_cached":{"endpoint_url":")" +
          srv.BaseUrl() +
          R"(/v1/models","etag":"\"etag-v1\"","fetched_at_unix_sec":1000,"models":[{"id":"gpt-5","name":"GPT-5","context_window":400000,"max_output_tokens":128000,"input_modalities":["text","image"],"reasoning_levels":["low","medium","high"]}]}}})");

  // Store a valid 0600 credential for the built-in `gemini` preset? No — leave
  // presets unauthenticated so we can verify both ready custom routes and
  // unready presets, then test 0600 credential warning separately below.
  const RunResult res =
      RunPikeOnLoop(loop, {"probe", "--json"}, cli.Env(), cli.Root());
  CAPTURE(res.stderr_text);
  CAPTURE(res.stdout_text);
  REQUIRE(res.exit_code == 0);
  CHECK(http_hits == 0);

  AssertJsonLineSnakeCase(res.stdout_text);
  const auto doc = ParseJson(res.stdout_text);
  CHECK(doc.GetString("pike_version") == pike::kVersion);
  CHECK(doc.GetUint64("protocol_version") == kHostProtocolVersion);
  std::set<std::string> caps;
  for (const auto& c : RequireArray(doc, "capabilities")) {
    REQUIRE(c.AsString() != nullptr);
    caps.insert(std::string{*c.AsString()});
  }
  const std::set<std::string> kExpectedCapabilities = {
      "host_protocol_v1",      "scoped_history_projection",
      "execution_policy",      "tool_approval",
      "mcp_elicitation",       "ephemeral_mcp",
      "reconcile_mcp_servers", "mcp_auth_refresh",
      "native_turn_id",        "native_resume",
      "active_steering",       "live_tool_call_delta",
      "cache_policy",          "dual_scope_telemetry",
      "project_trust",         "fork_session",
      "context_handoff",       "branch_rollback",
  };
  CHECK(caps.size() == 18U);
  CHECK(caps == kExpectedCapabilities);
  CHECK(doc.GetString("default_model") == "anth/claude-sonnet-4");
  CHECK(doc.GetString("default_codemode") == "on");
  CHECK(doc.GetString("cache_retention") == "long");
  CHECK(doc.GetString("prompt_cache_scope") == "session");
  CHECK(doc.GetString("default_project_trust") == "ask");
  CHECK(doc.GetBool("offline") == false);
  CHECK(doc.GetBool("refreshed") == false);
  CHECK_FALSE(doc.Contains("workspace"));

  const auto enabled = RequireArray(doc, "enabled_models");
  REQUIRE(enabled.size() == 2U);
  CHECK(enabled[0].AsString() != nullptr);
  CHECK(*enabled[0].AsString() == "anth/claude-sonnet-4");
  CHECK(enabled[1].AsString() != nullptr);
  CHECK(*enabled[1].AsString() == "oai_cached/gpt-5");

  // Verify models include full metadata and NEVER include untrusted workspace
  // `ws_only/secret-model`.
  bool saw_anth = false;
  bool saw_oai = false;
  for (const auto& m : RequireArray(doc, "models")) {
    const auto key = m.GetString("key").value_or("");
    CHECK(key != "ws_only/secret-model");
    if (key == "anth/claude-sonnet-4") {
      saw_anth = true;
      CHECK(m.GetString("id") == "claude-sonnet-4");
      CHECK(m.GetString("provider") == "anth");
      CHECK(m.GetString("protocol") == "anthropic_messages");
      CHECK(m.GetInt64("context_window") == 200000);
      CHECK(m.GetInt64("max_output_tokens") == 64000);
      CHECK(m.GetBool("supports_reasoning") == true);
      CHECK(m.GetString("provenance") == "declared");
      CHECK(RequireArray(m, "reasoning_levels").size() == 3U);
      CHECK(RequireArray(m, "input_modalities").size() == 2U);
      const auto pc = RequireField(m, "prompt_cache");
      CHECK(pc.GetInt64("short_ttl_seconds") == 300);
      CHECK(pc.GetInt64("long_ttl_seconds") == 3600);
      const auto pr = RequireField(m, "pricing");
      CHECK(pr.GetDouble("input_per_million") == doctest::Approx(3.0));
      CHECK(pr.GetDouble("cache_write_1h_per_million") == doctest::Approx(6.0));
    } else if (key == "oai_cached/gpt-5") {
      saw_oai = true;
      CHECK(m.GetString("protocol") == "openai_responses");
      CHECK(m.GetString("provenance") == "cached");
      CHECK(m.GetInt64("context_window") == 400000);
    }
  }
  CHECK(saw_anth);
  CHECK(saw_oai);

  // Verify providers report ready/unready status accurately.
  bool saw_unready = false;
  for (const auto& p : RequireArray(doc, "providers")) {
    CHECK(p.GetString("name").value_or("") != "ws_only");
    if (p.GetString("name") == "unready_gw") {
      saw_unready = true;
      CHECK(p.GetBool("ready") == false);
      CHECK(p.GetBool("configured") == true);
      CHECK_FALSE(p.GetString("missing_reason").value_or("").empty());
    }
  }
  CHECK(saw_unready);

  // Verify 0600 credential store violation fails closed on stored keys and
  // surfaces a structured warning diagnostic with `chmod 600` hint.
  const pike::config::ProviderCredentialStore cred_store{cli.DataDir()};
  REQUIRE(cred_store.Set("anthropic", "sk-ant-test-secret").has_value());
  REQUIRE(::chmod(cred_store.path().c_str(), 0644) == 0);

  const RunResult warn_res =
      RunPikeOnLoop(loop, {"probe", "--json"}, cli.Env(), cli.Root());
  REQUIRE(warn_res.exit_code == 0);
  CHECK(http_hits == 0);
  AssertJsonLineSnakeCase(warn_res.stdout_text);
  const auto warn_doc = ParseJson(warn_res.stdout_text);

  // Stored anthropic key must NOT be trusted when file mode is 0644.
  for (const auto& p : RequireArray(warn_doc, "providers")) {
    if (p.GetString("name") == "anthropic") {
      CHECK(p.GetBool("ready") == false);
      CHECK(p.GetBool("has_stored_key") == false);
    }
  }
  bool saw_0600_diag = false;
  for (const auto& d : RequireArray(warn_doc, "diagnostics")) {
    if (d.GetString("code") == "credential_store_permissions") {
      saw_0600_diag = true;
      CHECK(d.GetString("severity") == "warning");
      CHECK(d.GetString("scope") == "credentials");
      CHECK(d.GetString("message").value_or("").find("chmod 600") !=
            std::string_view::npos);
    }
  }
  CHECK(saw_0600_diag);
  REQUIRE(::chmod(cred_store.path().c_str(), 0600) == 0);
}

TEST_CASE(
    "CLI Probe: bounded 1.5s cold probe, --offline, conditional ETag "
    "--refresh, and --cwd workspace evaluation") {
  using namespace probe_e2e_detail;
  IsolatedCliEnv cli;
  EventLoop loop;

  int req_count = 0;
  std::string last_if_none_match;
  bool return_304 = false;
  int delay_ms = 0;
  std::string model_id = "cold-v1";

  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view raw_req) -> testing::HttpResponseScript {
        ++req_count;
        last_if_none_match =
            pike::testing::ParseRecordedRequest(raw_req).Header(
                "if-none-match");
        if (delay_ms > 0) {
          auto slow = JsonResponse(R"({"data":[{"id":"too-slow"}]})", 200);
          slow.chunk_delays_ms = {delay_ms};
          return slow;
        }
        if (return_304) {
          return testing::HttpResponseScript{
              .status = 304,
              .status_text = "Not Modified",
              .headers = {{"ETag", "\"etag-probe-2\""}},
          };
        }
        return JsonResponse(
            R"({"data":[{"id":")" + model_id +
                R"(","context_window":131072,"max_output_tokens":8192}]})",
            200, {{"ETag", "\"etag-probe-1\""}});
      }};
  REQUIRE(srv.ok());

  // Ready loopback route with ZERO declared models and ZERO cache.
  cli.WriteConfig(
      R"({"providers":{"cold_gw":{"protocol":"openai_chat_completions","base_url":")" +
      srv.BaseUrl() + R"(/v1"}}})");

  // 1. --offline suppresses cold probe completely (zero network I/O).
  {
    const RunResult off_res = RunPikeOnLoop(
        loop, {"probe", "--json", "--offline"}, cli.Env(), cli.Root());
    REQUIRE(off_res.exit_code == 0);
    CHECK(req_count == 0);
    const auto doc = ParseJson(off_res.stdout_text);
    CHECK(doc.GetBool("offline") == true);
    CHECK(RequireArray(doc, "models").empty());
  }

  // 2. Slow uncached route bounds cold probe to ~1.5s and degrades cleanly.
  {
    delay_ms = 2600;
    const auto t0 = EventLoop::Now();
    const RunResult slow_res =
        RunPikeOnLoop(loop, {"probe", "--json"}, cli.Env(), cli.Root());
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(EventLoop::Now() -
                                                              t0)
            .count();
    REQUIRE(slow_res.exit_code == 0);
    CHECK(req_count == 1);
    CHECK(elapsed_ms < 2300);
    const auto doc = ParseJson(slow_res.stdout_text);
    bool saw_timeout = false;
    for (const auto& d : RequireArray(doc, "diagnostics")) {
      if (d.GetString("code") == "catalog_refresh_timeout") {
        saw_timeout = true;
      }
    }
    CHECK(saw_timeout);
    delay_ms = 0;
  }

  // 3. Fast cold probe populates cache; subsequent default probe does ZERO
  //    network I/O.
  {
    req_count = 0;
    const RunResult cold_res =
        RunPikeOnLoop(loop, {"probe", "--json"}, cli.Env(), cli.Root());
    REQUIRE(cold_res.exit_code == 0);
    CHECK(req_count == 1);
    const auto doc1 = ParseJson(cold_res.stdout_text);
    CHECK(doc1.GetBool("refreshed") == false);
    const auto models1 = RequireArray(doc1, "models");
    REQUIRE(models1.size() == 1U);
    CHECK(models1[0].GetString("key") == "cold_gw/cold-v1");
    CHECK(models1[0].GetString("provenance") == "discovered");

    // Second default probe reads local cache -> ZERO HTTP requests!
    const RunResult cached_res =
        RunPikeOnLoop(loop, {"probe", "--json"}, cli.Env(), cli.Root());
    REQUIRE(cached_res.exit_code == 0);
    CHECK(req_count == 1);
    const auto doc2 = ParseJson(cached_res.stdout_text);
    const auto models2 = RequireArray(doc2, "models");
    REQUIRE(models2.size() == 1U);
    CHECK(models2[0].GetString("key") == "cold_gw/cold-v1");
    CHECK(models2[0].GetString("provenance") == "cached");
  }

  // 4. Explicit --refresh sends conditional If-None-Match ETag header and
  //    handles both 304 Not Modified and 200 OK updates cleanly.
  {
    return_304 = true;
    last_if_none_match.clear();
    const RunResult r304 = RunPikeOnLoop(loop, {"probe", "--json", "--refresh"},
                                         cli.Env(), cli.Root());
    REQUIRE(r304.exit_code == 0);
    CHECK(req_count == 2);
    CHECK(last_if_none_match == "\"etag-probe-1\"");
    const auto d304 = ParseJson(r304.stdout_text);
    CHECK(d304.GetBool("refreshed") == true);
    REQUIRE(RequireArray(d304, "models").size() == 1U);
    CHECK(RequireArray(d304, "models")[0].GetString("key") ==
          "cold_gw/cold-v1");

    // Now return 200 with updated model id; If-None-Match carries updated ETag.
    return_304 = false;
    model_id = "fresh-v2";
    last_if_none_match.clear();
    const RunResult r200 = RunPikeOnLoop(loop, {"probe", "--json", "--refresh"},
                                         cli.Env(), cli.Root());
    REQUIRE(r200.exit_code == 0);
    CHECK(req_count == 3);
    CHECK(last_if_none_match == "\"etag-probe-2\"");
    const auto d200 = ParseJson(r200.stdout_text);
    CHECK(d200.GetBool("refreshed") == true);
    REQUIRE(RequireArray(d200, "models").size() == 1U);
    CHECK(RequireArray(d200, "models")[0].GetString("key") ==
          "cold_gw/fresh-v2");
  }

  // 5. `--cwd <dir>` evaluates Project Trust non-interactively without
  //    auto-trusting undecided `.pike/` resources.
  {
    const std::string ws_dir = cli.Root() + "/proj-ws";
    CreateDirectories(ws_dir + "/.pike/skills/ws-skill");
    WriteFile(ws_dir + "/.pike/skills/ws-skill/SKILL.md",
              "---\nname: ws-skill\ndescription: Project skill\n---\nBody\n");
    WriteFile(
        ws_dir + "/.pike/config.json",
        R"({"providers":{"ws_gw":{"protocol":"openai_chat_completions","base_url":")" +
            srv.BaseUrl() +
            R"(/v1","models":[{"id":"ws-model","context_window":65536}]}}})");

    const RunResult ws_undecided = RunPikeOnLoop(
        loop, {"probe", "--json", "--cwd", ws_dir}, cli.Env(), cli.Root());
    REQUIRE(ws_undecided.exit_code == 0);
    CHECK(req_count == 3);  // Zero extra HTTP requests!
    AssertJsonLineSnakeCase(ws_undecided.stdout_text);
    const auto d_und = ParseJson(ws_undecided.stdout_text);
    const auto ws = RequireField(d_und, "workspace");
    const auto pt = RequireField(ws, "project_trust");
    CHECK(pt.GetString("state") == "undecided");
    CHECK(pt.GetBool("trusted") == false);
    CHECK(pt.GetBool("has_trust_requiring_resources") == true);
    CHECK_FALSE(RequireArray(pt, "detected_local_resources").empty());
    CHECK(ws.GetBool("project_config_loaded") == false);
    CHECK_FALSE(ws.Contains("workspace_models"));
    // Verify trust.json was NOT auto-mutated!
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(
        pike::config::TrustStorePath(cli.ConfigDir()), ec));
  }
}

TEST_CASE(
    "Resident Daemon Probe: CLI parity, live reload of config/credentials/"
    "trust, ETag refresh, and daemon_workspace_snapshot") {
  using namespace probe_e2e_detail;
  IsolatedCliEnv cli;
  EventLoop loop;

  int http_hits = 0;
  std::string last_inm;
  bool return_304 = false;
  std::string remote_model = "live-m1";
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view raw_req) -> testing::HttpResponseScript {
        ++http_hits;
        last_inm = pike::testing::ParseRecordedRequest(raw_req).Header(
            "if-none-match");
        if (return_304) {
          return testing::HttpResponseScript{
              .status = 304,
              .status_text = "Not Modified",
              .headers = {{"ETag", "\"d-etag-1\""}},
          };
        }
        return JsonResponse(
            R"({"data":[{"id":")" + remote_model +
                R"(","context_window":200000,"max_output_tokens":16384}]})",
            200, {{"ETag", "\"d-etag-1\""}});
      }};
  REQUIRE(srv.ok());

  cli.WriteConfig(
      R"({"default_model":"gw/decl-1","enabled_models":["gw/decl-1"],"providers":{"gw":{"protocol":"openai_responses","base_url":")" +
      srv.BaseUrl() +
      R"(/v1","models":[{"id":"decl-1","context_window":128000,"reasoning_levels":["low","high"]}]}}})");

  // Start ONE Resident Daemon and keep it alive across ALL live file edits!
  ProbeTestDaemon daemon{loop, cli, {"--no-mcp"}};

  // 1. Exact payload parity between `pike probe --json` and `daemon_probe`
  //    (with zero HTTP hits since models are declared).
  {
    const RunResult cli_res =
        RunPikeOnLoop(loop, {"probe", "--json"}, cli.Env(), cli.Root());
    REQUIRE(cli_res.exit_code == 0);
    CHECK(http_hits == 0);

    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));
    c.SendRequest("dp-1", "daemon_probe");
    const std::string raw_resp = c.WaitResponse("dp-1");
    AssertJsonLineSnakeCase(raw_resp);
    const auto resp = ParseJson(raw_resp);
    REQUIRE(resp.GetBool("success") == true);
    CHECK(http_hits == 0);

    // Compare serialized `data` object verbatim against CLI stdout.
    CHECK(pike::json::Write(ParseJson(cli_res.stdout_text)) ==
          pike::json::Write(RequireField(resp, "data")));
  }

  // 2. Explicit `daemon_probe` with `refresh: true` performs conditional ETag
  //    discovery and updates local cache.
  {
    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));
    c.SendRequest("dp-ref1", "daemon_probe",
                  [](json::Writer& w) { w.Field("refresh", true); });
    const auto r1 = ParseJson(c.WaitResponse("dp-ref1"));
    REQUIRE(r1.GetBool("success") == true);
    CHECK(http_hits == 1);
    const auto d1 = RequireField(r1, "data");
    CHECK(d1.GetBool("refreshed") == true);
    bool saw_live_m1 = false;
    for (const auto& m : RequireArray(d1, "models")) {
      if (m.GetString("key") == "gw/live-m1") saw_live_m1 = true;
    }
    CHECK(saw_live_m1);

    // Second refresh sends If-None-Match and handles 304 cleanly.
    return_304 = true;
    last_inm.clear();
    c.SendRequest("dp-ref2", "daemon_probe",
                  [](json::Writer& w) { w.Field("refresh", true); });
    const auto r2 = ParseJson(c.WaitResponse("dp-ref2"));
    REQUIRE(r2.GetBool("success") == true);
    CHECK(http_hits == 2);
    CHECK(last_inm == "\"d-etag-1\"");
    return_304 = false;
  }

  // 3. Live reload of config.json and Provider Credential Store WITHOUT
  //    restarting the Resident Daemon!
  {
    cli.WriteConfig(
        R"({"default_model":"gw/decl-2","default_tools":["+codemode"],"codemode":{"mode":"only"},"providers":{"gw":{"protocol":"openai_responses","base_url":")" +
        srv.BaseUrl() +
        R"(/v1","models":[{"id":"decl-2","context_window":256000}]}}})");
    const pike::config::ProviderCredentialStore creds{cli.DataDir()};
    REQUIRE(creds.Set("anthropic", "sk-ant-live-reload").has_value());

    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));
    // Note: pass offline=true so anthropic preset doesn't attempt remote
    // cold probe against api.anthropic.com during test.
    c.SendRequest("dp-live1", "daemon_probe",
                  [](json::Writer& w) { w.Field("offline", true); });
    const auto r = ParseJson(c.WaitResponse("dp-live1"));
    REQUIRE(r.GetBool("success") == true);
    const auto d = RequireField(r, "data");
    CHECK(d.GetString("default_model") == "gw/decl-2");
    CHECK(d.GetString("default_codemode") == "only");
    bool ant_ready = false;
    for (const auto& p : RequireArray(d, "providers")) {
      if (p.GetString("name") == "anthropic") {
        ant_ready = p.GetBool("ready").value_or(false);
        CHECK(p.GetBool("has_stored_key") == true);
      }
    }
    CHECK(ant_ready);

    // Break 0600 permissions live -> daemon_probe immediately surfaces warning
    // and marks anthropic unready without restart!
    REQUIRE(::chmod(creds.path().c_str(), 0644) == 0);
    c.SendRequest("dp-live2", "daemon_probe",
                  [](json::Writer& w) { w.Field("offline", true); });
    const auto r_bad = ParseJson(c.WaitResponse("dp-live2"));
    REQUIRE(r_bad.GetBool("success") == true);
    const auto d_bad = RequireField(r_bad, "data");
    for (const auto& p : RequireArray(d_bad, "providers")) {
      if (p.GetString("name") == "anthropic") {
        CHECK(p.GetBool("ready") == false);
      }
    }
    bool saw_perm_warn = false;
    for (const auto& diag : RequireArray(d_bad, "diagnostics")) {
      if (diag.GetString("code") == "credential_store_permissions") {
        saw_perm_warn = true;
      }
    }
    CHECK(saw_perm_warn);
    REQUIRE(::chmod(creds.path().c_str(), 0600) == 0);
    REQUIRE(creds.Remove("anthropic").has_value());
  }

  // 4. `daemon_workspace_snapshot` + live `trust.json` reload:
  //    - Missing cwd fails with invalid_argument.
  //    - Undecided workspace reports detected `.pike/` resources without
  //      auto-trusting and omits `workspace_models`.
  //    - Trusted workspace with non-catalog `.pike/config.json` omits
  //      `workspace_models` while returning project skills & slash_commands.
  //    - Trusted workspace with catalog-altering `.pike/config.json` populates
  //      `workspace_models` live!
  {
    const std::string ws_unchanged = cli.Root() + "/ws-unchanged";
    CreateDirectories(ws_unchanged + "/.pike/skills/ws-helper");
    WriteFile(ws_unchanged + "/.pike/skills/ws-helper/SKILL.md",
              "---\nname: ws-helper\ndescription: Helper skill\n---\nBody\n");
    CreateDirectories(ws_unchanged + "/.pike/prompts");
    WriteFile(ws_unchanged + "/.pike/prompts/review.md",
              "---\ndescription: Review changes\n---\nReview $ARGUMENTS\n");
    WriteFile(ws_unchanged + "/.pike/config.json",
              R"({"default_thinking":"high"})");

    const std::string ws_override = cli.Root() + "/ws-override";
    CreateDirectories(ws_override + "/.pike");
    WriteFile(
        ws_override + "/.pike/config.json",
        R"({"providers":{"ws_custom":{"protocol":"openai_chat_completions","base_url":")" +
            srv.BaseUrl() +
            R"(/v1","models":[{"id":"ws-only-model","context_window":64000}]}}})");

    HostTestClient c{loop};
    REQUIRE(c.ConnectUnix(daemon.sock));

    // Missing cwd -> invalid_argument.
    c.SendRequest("ws-err", "daemon_workspace_snapshot");
    const auto err_r = ParseJson(c.WaitResponse("ws-err"));
    CHECK(err_r.GetBool("success") == false);
    CHECK(err_r.GetString("error_code") == "invalid_argument");

    // Undecided workspace -> state: undecided, detected resources listed,
    // workspace_models omitted, trust.json untouched.
    c.SendRequest("ws-und", "daemon_workspace_snapshot", [&](json::Writer& w) {
      w.Field("cwd", ws_override);
      w.Field("offline", true);
    });
    const std::string ws_und_raw = c.WaitResponse("ws-und");
    AssertJsonLineSnakeCase(ws_und_raw);
    const auto ws_und_r = ParseJson(ws_und_raw);
    REQUIRE(ws_und_r.GetBool("success") == true);
    const auto ws_und = RequireField(ws_und_r, "data");
    CHECK(JsonPath(ws_und, "project_trust").GetString("state") == "undecided");
    CHECK(JsonPath(ws_und, "project_trust").GetBool("trusted") == false);
    CHECK_FALSE(RequireArray(JsonPath(ws_und, "project_trust"),
                             "detected_local_resources")
                    .empty());
    CHECK(ws_und.GetBool("project_config_loaded") == false);
    CHECK_FALSE(ws_und.Contains("workspace_models"));

    // Trust BOTH workspaces live in trust.json WITHOUT restarting daemon!
    const pike::config::ProjectTrustStore trust_store{cli.ConfigDir()};
    REQUIRE(trust_store.Set(ws_unchanged, pike::config::TrustDecision::kTrusted)
                .has_value());
    REQUIRE(trust_store.Set(ws_override, pike::config::TrustDecision::kTrusted)
                .has_value());

    // Trusted workspace whose `.pike/config.json` does NOT alter the catalog ->
    // returns project skills & slash_commands, but OMITS `workspace_models`!
    c.SendRequest("ws-same", "daemon_workspace_snapshot", [&](json::Writer& w) {
      w.Field("cwd", ws_unchanged);
      w.Field("offline", true);
    });
    const auto ws_same_r = ParseJson(c.WaitResponse("ws-same"));
    REQUIRE(ws_same_r.GetBool("success") == true);
    const auto ws_same = RequireField(ws_same_r, "data");
    CHECK(JsonPath(ws_same, "project_trust").GetString("state") == "trusted");
    CHECK(ws_same.GetBool("project_config_loaded") == true);
    CHECK_FALSE(ws_same.Contains("workspace_models"));
    bool saw_skill = false;
    for (const auto& sk : RequireArray(ws_same, "skills")) {
      if (sk.GetString("name") == "ws-helper" &&
          sk.GetString("scope") == "project") {
        saw_skill = true;
      }
    }
    CHECK(saw_skill);
    bool saw_prompt = false;
    for (const auto& cmd : RequireArray(ws_same, "slash_commands")) {
      if (cmd.GetString("name") == "review" &&
          cmd.GetString("source") == "template") {
        saw_prompt = true;
      }
    }
    CHECK(saw_prompt);

    // Trusted workspace whose `.pike/config.json` DOES alter the catalog ->
    // POPULATES `workspace_models`!
    c.SendRequest("ws-chg", "daemon_workspace_snapshot", [&](json::Writer& w) {
      w.Field("cwd", ws_override);
      w.Field("offline", true);
    });
    const auto ws_chg_r = ParseJson(c.WaitResponse("ws-chg"));
    REQUIRE(ws_chg_r.GetBool("success") == true);
    const auto ws_chg = RequireField(ws_chg_r, "data");
    CHECK(JsonPath(ws_chg, "project_trust").GetString("state") == "trusted");
    CHECK(ws_chg.GetBool("project_config_loaded") == true);
    REQUIRE(ws_chg.Contains("workspace_models"));
    bool saw_ws_model = false;
    for (const auto& m : RequireArray(ws_chg, "workspace_models")) {
      if (m.GetString("key") == "ws_custom/ws-only-model") {
        saw_ws_model = true;
      }
    }
    CHECK(saw_ws_model);

    // `daemon_probe` with `cwd` also reflects live trust.json edit!
    c.SendRequest("dp-trust", "daemon_probe", [&](json::Writer& w) {
      w.Field("cwd", ws_override);
      w.Field("offline", true);
    });
    const auto dp_t_r = ParseJson(c.WaitResponse("dp-trust"));
    REQUIRE(dp_t_r.GetBool("success") == true);
    const auto dp_ws = RequireField(RequireField(dp_t_r, "data"), "workspace");
    CHECK(JsonPath(dp_ws, "project_trust").GetString("state") == "trusted");
    CHECK(dp_ws.Contains("workspace_models"));

    // Non-destructive `project_trust_override: false` overrides trust in memory
    // without mutating trust.json.
    c.SendRequest("ws-ov-false", "daemon_workspace_snapshot",
                  [&](json::Writer& w) {
                    w.Field("cwd", ws_override);
                    w.Field("offline", true);
                    w.Field("project_trust_override", false);
                  });
    const auto ws_ov_r = ParseJson(c.WaitResponse("ws-ov-false"));
    REQUIRE(ws_ov_r.GetBool("success") == true);
    const auto ws_ov = RequireField(ws_ov_r, "data");
    CHECK(JsonPath(ws_ov, "project_trust").GetBool("trusted") == false);
    CHECK_FALSE(ws_ov.Contains("workspace_models"));
    const auto saved_still = trust_store.Get(ws_override);
    REQUIRE(saved_still.has_value());
    CHECK(*saved_still == pike::config::TrustDecision::kTrusted);

    // `pike probe --json --refresh --cwd <trusted-ws>` passes refresh=true
    // through to trusted workspace providers (hitting GET /v1/models).
    const std::string ws_refresh = cli.Root() + "/ws-refresh";
    CreateDirectories(ws_refresh + "/.pike");
    WriteFile(
        ws_refresh + "/.pike/config.json",
        R"({"providers":{"ws_live":{"protocol":"openai_chat_completions","base_url":")" +
            srv.BaseUrl() + R"(/v1"}}})");
    REQUIRE(trust_store.Set(ws_refresh, pike::config::TrustDecision::kTrusted)
                .has_value());
    const int hits_before = http_hits;
    const RunResult r_ref = RunPikeOnLoop(
        loop, {"probe", "--json", "--refresh", "--cwd", ws_refresh}, cli.Env(),
        cli.Root());
    REQUIRE(r_ref.exit_code == 0);
    // Both user provider `gw` and workspace provider `ws_live` should be
    // refreshed (at least 2 hits total, proving workspace refresh=true).
    CHECK(http_hits >= hits_before + 2);
    const auto j_ref = ParseJson(r_ref.stdout_text);
    const auto ws_ref = RequireField(j_ref, "workspace");
    REQUIRE(ws_ref.Contains("workspace_models"));
    bool saw_ws_live = false;
    for (const auto& m : RequireArray(ws_ref, "workspace_models")) {
      if (m.GetString("key") == "ws_live/live-m1") saw_ws_live = true;
    }
    CHECK(saw_ws_live);
  }
}
