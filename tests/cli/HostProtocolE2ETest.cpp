#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/Json.hpp"

#include <algorithm>
#include <chrono>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using namespace pike::test::sse;

// Builds a deterministic OpenAI-compatible SSE stream with reasoning delta,
// incremental tool_calls argument deltas (emitting live ToolCallDelta), and
// usage.
std::string MakeMockToolCallTurnSse(std::string_view call_id,
                                    std::string_view tool_name,
                                    std::string_view arg_part1,
                                    std::string_view arg_part2) {
  auto escape = [](std::string_view s) {
    pike::json::Writer w;
    w.Elem(s);
    return w.Finish();
  };
  std::string out;
  out +=
      R"(data: {"id":"m1","choices":[{"index":0,"delta":{"role":"assistant","reasoning_content":"Inspecting file first."},"finish_reason":null}]})"
      "\n\n";
  out +=
      R"(data: {"id":"m1","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":)" +
      escape(call_id) + R"(,"type":"function","function":{"name":)" +
      escape(tool_name) + R"(,"arguments":)" + escape(arg_part1) +
      R"(}}]},"finish_reason":null}]})"
      "\n\n";
  out +=
      R"(data: {"id":"m1","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":)" +
      escape(arg_part2) +
      R"(}}]},"finish_reason":null}]})"
      "\n\n";
  out +=
      R"(data: {"id":"m1","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":120,"completion_tokens":35,"total_tokens":155}})"
      "\n\n";
  out += "data: [DONE]\n\n";
  return out;
}

std::string MakeMockTextTurnSse(std::string_view chunk1,
                                std::string_view chunk2 = {}) {
  auto escape = [](std::string_view s) {
    pike::json::Writer w;
    w.Elem(s);
    return w.Finish();
  };
  std::string out;
  out +=
      R"(data: {"id":"m2","choices":[{"index":0,"delta":{"role":"assistant","content":)" +
      escape(chunk1) +
      R"(},"finish_reason":null}]})"
      "\n\n";
  if (!chunk2.empty()) {
    out += R"(data: {"id":"m2","choices":[{"index":0,"delta":{"content":)" +
           escape(chunk2) +
           R"(},"finish_reason":null}]})"
           "\n\n";
  }
  out +=
      R"(data: {"id":"m2","choices":[{"index":0,"delta":{},"finish_reason":"stop"}],"usage":{"prompt_tokens":180,"completion_tokens":24,"total_tokens":204}})"
      "\n\n";
  out += "data: [DONE]\n\n";
  return out;
}

std::set<std::string> ExtractStringSet(const pike::json::Value& arr) {
  std::set<std::string> out;
  const auto* items = arr.AsArray();
  if (items == nullptr) return out;
  for (const auto& elem : *items) {
    if (const auto* s = elem.AsString()) {
      out.emplace(*s);
    }
  }
  return out;
}

testing::HttpResponseScript Anthropic1hCacheResponse(std::string_view text) {
  return StreamBuilder{}
      .Event(
          "message_start",
          R"({"type":"message_start","message":{"id":"msg_1h","type":"message","role":"assistant","content":[],"model":"claude-test","usage":{"input_tokens":400,"cache_creation_input_tokens":1200,"cache_read_input_tokens":300,"cache_creation":{"ephemeral_5m_input_tokens":200,"ephemeral_1h_input_tokens":1000},"output_tokens":1}}})")
      .AnthropicText(0, text)
      .Event("content_block_stop", R"({"type":"content_block_stop","index":0})")
      .Event(
          "message_delta",
          R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":42}})")
      .AnthropicMessageStop()
      .Response();
}

}  // namespace

TEST_CASE("Host Protocol E2E: unknown fields reject every request") {
  IsolatedCliEnv cli;
  EventLoop loop;
  HostTestClient client{loop};
  REQUIRE(
      client.SpawnStdio({"--mode", "host", "--no-session", "--no-mcp",
                         "--provider", "mock", "--model", "mock/mock-model"},
                        cli.Env(), cli.Root()));
  const auto reject = [&](std::string_view command, std::string_view params,
                          std::string_view unknown = "typo") {
    CAPTURE(command);
    CAPTURE(params);
    client.SendLine(std::string{R"({"type":"request","id":"bad","command":")"} +
                    std::string{command} + R"(","params":)" +
                    std::string{params} + "}");
    const auto reply = ParseJson(client.WaitResponse("bad"));
    CHECK(reply.GetBool("success") == false);
    CHECK(reply.GetString("error_code") == "invalid_argument");
    CheckHas(reply.GetString("error").value_or(""), unknown);
  };
  reject("initialize", R"({"protocol_version":1,"typo":true})");
  client.SendRequest("init", "initialize");
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);

  SUBCASE("command parameters") {
    for (const auto command : {"get_snapshot",
                               "get_history",
                               "has_turn_on_active_branch",
                               "get_session_stats",
                               "get_available_models",
                               "get_available_thinking_levels",
                               "get_commands",
                               "submit_prompt",
                               "steer_prompt",
                               "follow_up_prompt",
                               "interrupt_run",
                               "resume_run",
                               "clear_queued_prompts",
                               "switch_model",
                               "cycle_model",
                               "set_thinking_level",
                               "cycle_thinking_level",
                               "set_cache_policy",
                               "set_execution_policy",
                               "set_disabled_skills",
                               "reconcile_mcp_servers",
                               "manage_mcp",
                               "set_project_trust",
                               "reload_resources",
                               "set_queue_mode",
                               "set_auto_compaction",
                               "set_auto_retry",
                               "abort_retry",
                               "run_user_bash",
                               "abort_user_bash",
                               "compact_session",
                               "set_session_name",
                               "set_entry_label",
                               "new_session",
                               "resume_session",
                               "switch_branch",
                               "fork_session",
                               "clone_session",
                               "export_session",
                               "import_session",
                               "inject_history",
                               "close_session"}) {
      reject(command, R"({"typo":true})");
    }
    reject(
        "resolve_interaction",
        R"({"interaction_id":"1","kind":"tool_approval","decision":"decline","typo":1})");
  }
  SUBCASE("nested fields") {
    reject("inject_history",
           R"({"context":"prior","messages":[{"role":"user","typo":"lost"}]})");
    reject("submit_prompt",
           R"({"prompt":"hello","attachments":[{"path":"x","typo":1}]})");
    reject("set_execution_policy",
           R"({"policy":{"preset":"approval_required","typo":1}})");
    reject(
        "reconcile_mcp_servers",
        R"({"operations":[{"op":"upsert","server":{"name":"s","typo":1}}]})");
    reject(
        "resolve_interaction",
        R"({"kind":"tool_approval","interaction_id":"1","decision":"accept","session_grants":[{"kind":"bash","typo":1}]})");
    reject(
        "resolve_interaction",
        R"({"kind":"tool_approval","interaction_id":"1","decision":"accept","action":"cancel"})",
        "action");
  }
  SUBCASE("wrong envelope fields and repeated keys") {
    for (
        const auto frame :
        {R"({"type":"request","id":"bad","command":"get_history","ok":true})",
         R"({"type":"request","id":"bad","command":"inject_history","params":{"context":"first"},"params":{"typo":"lost"}})",
         R"({"type":"request","id":"bad","command":"inject_history","params":{"messages":[{"role":"user","role":"assistant","text":"x"}]}})"}) {
      client.SendLine(frame);
      CHECK(ParseJson(client.WaitResponse("bad")).GetBool("success") == false);
    }
  }
  SUBCASE("malformed parameters and incompatible command fields") {
    for (
        const auto frame :
        {R"({"type":"request","id":"bad","command":"get_history","params":null})",
         R"({"type":"request","id":"bad","command":"cycle_model","params":{"backward":{"typo":1}}})",
         R"({"type":"request","id":"bad","command":"export_session","params":{"output_path":{"typo":1}}})",
         R"({"type":"request","id":"bad","command":"compact_session","params":{"instructions":null}})"}) {
      client.SendLine(frame);
      CHECK(ParseJson(client.WaitResponse("bad")).GetBool("success") == false);
    }
    reject("steer_prompt", R"({"prompt":"hi","reject_if_busy":true})",
           "reject_if_busy");
    reject("follow_up_prompt", R"({"prompt":"hi","delivery":"steer"})",
           "delivery");
  }
  client.SendRequest("history", "get_history");
  CHECK(ParseJson(client.WaitResponse("history")).GetBool("success") == true);
}

TEST_CASE("Host Protocol E2E: EOF rejects an unfinished command") {
  IsolatedCliEnv cli;
  const std::string init =
      R"({"type":"request","id":"init","command":"initialize"})"
      "\r\n";
  const std::string command =
      R"({"type":"request","id":"tail","command":"get_history"})";
  for (const std::string& tail :
       {command, command + "\r", command.substr(0, 10), std::string{"\r"}}) {
    CAPTURE(tail);
    const auto result =
        RunPike({"--mode", "host", "--no-session", "--no-mcp", "--provider",
                 "mock", "--model", "mock/mock-model"},
                cli.Env(), cli.Root(), init + tail);
    CHECK(result.exit_code == 1);
    CHECK_FALSE(result.stderr_text.empty());
    const auto frames = ParseJsonLines(result.stdout_text);
    REQUIRE_FALSE(frames.empty());
    CHECK(frames.front().GetString("id") == "init");
    CHECK(frames.front().GetBool("success") == true);
    for (const auto& frame : frames) {
      CHECK(frame.GetString("id") != "tail");
    }
  }
}

TEST_CASE(
    "Host Protocol E2E: handshake, M1 capabilities, streaming ToolCallDelta, "
    "and project trust") {
  IsolatedCliEnv cli;
  EventLoop loop;
  WriteFile(cli.Root() + "/note.txt", "hello-from-note\n");
  // Place an unapproved local project resource to verify project_trust_state
  // and detected_local_resources projection.
  CreateDirectories(cli.Root() + "/.pike");
  WriteFile(cli.Root() + "/.pike/mcp.json", R"({"servers":{}})");

  const std::string sse_dir = cli.Root() + "/mock_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeMockToolCallTurnSse("call_read_1", "read", R"({"path":"no)",
                                    R"(te.txt"})"));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeMockTextTurnSse("Read complete: ", "hello-from-note"));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
      "\"context_window\":128000,\"reasoning_levels\":[\"low\",\"high\"]},"
      "{\"id\":\"mock-b\",\"provider\":\"mock\",\"context_window\":64000}]",
  });

  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio({"--mode", "host", "--no-session", "--no-mcp",
                             "--provider", "mock", "--model", "mock/mock-a"},
                            env, cli.Root()));

  // Commands before initialize must be rejected cleanly.
  client.SendRequest("pre-1", "get_session_stats");
  {
    const auto resp = ParseJson(client.WaitResponse("pre-1"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "protocol_error");
  }

  // Unsupported protocol_version must fail fast.
  client.SendRequest("init-bad", "initialize",
                     [](json::Writer& w) { w.Field("protocol_version", 99U); });
  {
    const auto resp = ParseJson(client.WaitResponse("init-bad"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "protocol_error");
  }

  // Valid initialize negotiates protocol_version: 1 and honest M1 capabilities.
  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  const auto init_resp = ParseJson(client.WaitResponse("init-1"));
  REQUIRE(init_resp.GetBool("success") == true);
  const auto init_data = RequireField(init_resp, "data");
  CHECK(init_data.GetUint64("protocol_version") == kHostProtocolVersion);
  CHECK_FALSE(init_data.GetString("pike_version").value_or("").empty());

  const auto caps = ExtractStringSet(RequireField(init_data, "capabilities"));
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
  // Unimplemented M2–M4 flags (and forbidden `concurrent_fork`) MUST NOT be
  // advertised.
  for (std::string_view future_cap :
       {"concurrent_fork", "media_blob_store", "daemon_generate_text",
        "background_wait"}) {
    CAPTURE(future_cap);
    CHECK_FALSE(caps.contains(std::string{future_cap}));
  }

  // Initial snapshot follows initialize immediately.
  const auto snap_ev = ParseJson(client.WaitEvent("snapshot"));
  const auto snap = RequireField(snap_ev, "snapshot");
  CHECK(snap.GetUint64("revision") == 0U);
  CHECK(snap.GetBool("has_committed_genesis") == false);
  const auto res = RequireField(snap, "resources");
  CHECK(res.GetString("project_trust_state") == "undecided");
  CHECK(res.GetBool("project_trusted") == false);
  const auto detected =
      ExtractStringSet(RequireField(res, "detected_local_resources"));
  CHECK(detected.contains(".pike/mcp.json"));

  // Unknown command returns structured unknown_command error.
  client.SendRequest("unk-1", "totally_unknown_cmd");
  {
    const auto resp = ParseJson(client.WaitResponse("unk-1"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "invalid_argument");
  }

  // Submit prompt and verify streaming patches + monotonic revisions.
  client.SendRequest("p1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Please read note.txt");
  });
  std::vector<std::string> frames;
  const auto p1_resp = ParseJson(client.WaitResponse("p1", &frames));
  REQUIRE(p1_resp.GetBool("success") == true);
  const auto finished_line = client.WaitPatch("run_finished", &frames);
  const auto finished_doc = ParseJson(finished_line);
  CHECK(JsonPath(finished_doc, "patch").GetString("outcome") == "completed");
  CHECK(JsonPath(finished_doc, "patch").GetBool("prompt_dropped") == false);

  std::uint64_t last_rev = 0;
  bool saw_prompt_admitted = false;
  bool saw_reasoning_delta = false;
  int first_tool_call_delta_idx = -1;
  int first_assistant_record_idx = -1;
  bool saw_tool_started = false;
  bool saw_tool_completed = false;
  bool saw_text_delta = false;
  std::string admitted_turn_id;

  for (std::size_t i = 0; i < frames.size(); ++i) {
    const auto doc = ParseJson(frames[i]);
    if (doc.GetString("type") != "event" || doc.GetString("event") != "patch") {
      continue;
    }
    const auto patch = RequireField(doc, "patch");
    const auto rev = doc.GetUint64("revision");
    REQUIRE(rev.has_value());
    CHECK(*rev == last_rev + 1U);
    last_rev = *rev;

    const auto kind = patch.GetString("kind").value_or("");
    if (kind == "prompt_admitted") {
      saw_prompt_admitted = true;
      admitted_turn_id = std::string{patch.GetString("turn_id").value_or("")};
    } else if (kind == "assistant_reasoning_delta") {
      saw_reasoning_delta = true;
    } else if (kind == "assistant_tool_call_delta") {
      if (first_tool_call_delta_idx < 0) {
        first_tool_call_delta_idx = static_cast<int>(i);
        CHECK(patch.GetString("name") == "read");
      }
    } else if (kind == "record_appended") {
      const auto rec = RequireField(patch, "record");
      if (rec.GetString("type") == "assistant" &&
          first_assistant_record_idx < 0) {
        first_assistant_record_idx = static_cast<int>(i);
      }
    } else if (kind == "tool_started") {
      saw_tool_started = true;
      CHECK(JsonPath(patch, "tool").GetString("tool_name") == "read");
    } else if (kind == "tool_completed") {
      saw_tool_completed = true;
    } else if (kind == "assistant_text_delta") {
      saw_text_delta = true;
    }
  }

  CHECK(saw_prompt_admitted);
  CHECK_FALSE(admitted_turn_id.empty());
  CHECK(saw_reasoning_delta);
  CHECK(first_tool_call_delta_idx >= 0);
  CHECK(first_assistant_record_idx > first_tool_call_delta_idx);
  CHECK(saw_tool_started);
  CHECK(saw_tool_completed);
  CHECK(saw_text_delta);

  // Verify has_turn_on_active_branch returns present: true for committed turn.
  client.SendRequest("ht-1", "has_turn_on_active_branch", [&](json::Writer& w) {
    w.Field("turn_id", admitted_turn_id);
  });
  {
    const auto resp = ParseJson(client.WaitResponse("ht-1"));
    CHECK(resp.GetBool("success") == true);
    CHECK(JsonPath(resp, "data").GetBool("present") == true);
  }

  // Control commands: models, thinking, cache policy, stats, commands, user
  // bash.
  client.SendRequest("m-list", "get_available_models");
  {
    const auto resp = ParseJson(client.WaitResponse("m-list"));
    CHECK(resp.GetBool("success") == true);
    CHECK(RequireArray(JsonPath(resp, "data"), "models").size() >= 2U);
  }
  client.SendRequest("m-sw", "switch_model",
                     [](json::Writer& w) { w.Field("model", "mock/mock-b"); });
  CHECK(ParseJson(client.WaitResponse("m-sw")).GetBool("success") == true);

  client.SendRequest("t-set", "set_thinking_level",
                     [](json::Writer& w) { w.Field("level", "low"); });
  CHECK(ParseJson(client.WaitResponse("t-set")).GetBool("success") == true);

  client.SendRequest("c-set", "set_cache_policy", [](json::Writer& w) {
    w.Field("cache_retention", "long");
    w.Field("prompt_cache_scope", "session");
  });
  CHECK(ParseJson(client.WaitResponse("c-set")).GetBool("success") == true);

  client.SendRequest("trust-1", "set_project_trust",
                     [](json::Writer& w) { w.Field("action", "trust"); });
  CHECK(ParseJson(client.WaitResponse("trust-1")).GetBool("success") == true);

  client.SendRequest("cmds-1", "get_commands");
  CHECK(ParseJson(client.WaitResponse("cmds-1")).GetBool("success") == true);

  client.SendRequest("stats-1", "get_session_stats");
  CHECK(ParseJson(client.WaitResponse("stats-1")).GetBool("success") == true);

  client.SendRequest("ub-1", "run_user_bash", [](json::Writer& w) {
    w.Field("command", "printf 'host-bash-ok'");
  });
  const auto ub_resp = ParseJson(client.WaitResponse("ub-1"));
  CHECK(ub_resp.GetBool("success") == true);
  CHECK(JsonPath(ub_resp, "data").GetInt64("exit_code") == 0);
  CHECK(JsonPath(ub_resp, "data").GetString("output") == "host-bash-ok");

  client.CloseStdin();
  const auto exit = client.WaitForExit();
  REQUIRE(exit.has_value());
  CHECK(exit->exit_code == 0);
}

TEST_CASE(
    "Host Protocol E2E: scoped history_projection (full, active_window, "
    "metadata_only) and cache_write_1h telemetry") {
  IsolatedCliEnv cli;
  EventLoop loop;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        return Anthropic1hCacheResponse("cached-1h-reply");
      }};
  REQUIRE(srv.ok());
  cli.WriteConfig(
      R"({"default_model":"anth/claude-test","providers":{"anth":{"protocol":"anthropic_messages","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"claude-test","context_window":200000,"prompt_cache":{"short_ttl_seconds":300,"long_ttl_seconds":3600},"pricing":{"input_per_million":3.0,"output_per_million":15.0,"cache_read_per_million":0.3,"cache_write_per_million":3.75,"cache_write_1h_per_million":6.0}}]}}})");

  std::string session_locator;
  {
    HostTestClient c1{loop};
    REQUIRE(c1.SpawnStdio({"--mode", "host", "--no-mcp", "--no-tools",
                           "--provider", "anth", "--model", "anth/claude-test"},
                          cli.Env(), cli.Root()));
    c1.SendRequest("init", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
    });
    REQUIRE(ParseJson(c1.WaitResponse("init")).GetBool("success") == true);
    const auto s0 = ParseJson(c1.WaitEvent("snapshot"));
    session_locator = std::string{
        JsonPath(s0, "snapshot").GetString("session_locator").value_or("")};
    REQUIRE_FALSE(session_locator.empty());

    c1.SendRequest("cp", "set_cache_policy",
                   [](json::Writer& w) { w.Field("cache_retention", "long"); });
    REQUIRE(ParseJson(c1.WaitResponse("cp")).GetBool("success") == true);

    c1.SendRequest("p1", "submit_prompt",
                   [](json::Writer& w) { w.Field("prompt", "first turn"); });
    REQUIRE(ParseJson(c1.WaitResponse("p1")).GetBool("success") == true);
    std::vector<std::string> frames;
    (void)c1.WaitPatch("run_finished", &frames);

    bool saw_1h_telemetry = false;
    for (const auto& line : frames) {
      const auto doc = ParseJson(line);
      if (doc.GetString("event") != "patch") continue;
      const auto p = RequireField(doc, "patch");
      if (p.GetString("kind") != "turn_telemetry_updated") continue;
      const auto tel = RequireField(p, "turn_telemetry");
      const auto occ = RequireField(tel, "context_occupancy");
      const auto billed = RequireField(tel, "billed_usage");
      CHECK(occ.GetInt64("cache_write_1h_tokens") == 1000);
      CHECK(occ.GetInt64("prompt_cache_ttl_ms") == 3600000);
      CHECK(billed.GetInt64("cache_write_1h_tokens") == 1000);
      CHECK_FALSE(billed.GetString("turn_id").value_or("").empty());
      saw_1h_telemetry = true;
    }
    CHECK(saw_1h_telemetry);
    c1.Close();
  }

  // Reopen persisted session under all three history_projection modes.
  auto check_projection = [&](std::string_view proj_name) {
    HostTestClient c{loop};
    REQUIRE(c.SpawnStdio(
        {"--mode", "host", "--no-mcp", "--no-tools", "--session",
         session_locator, "--provider", "anth", "--model", "anth/claude-test"},
        cli.Env(), cli.Root()));
    c.SendRequest("init", "initialize", [&](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", proj_name);
    });
    REQUIRE(ParseJson(c.WaitResponse("init")).GetBool("success") == true);
    const auto ev = ParseJson(c.WaitEvent("snapshot"));
    const auto snap = RequireField(ev, "snapshot");
    CHECK(snap.GetBool("has_committed_genesis") == true);
    CHECK(snap.GetUint64("record_count").value_or(0U) >= 3U);
    CHECK_FALSE(snap.GetString("active_cursor").value_or("").empty());
    CHECK(RequireArray(snap, "retained_turn_ids").size() >= 1U);
    if (proj_name == "metadata_only") {
      CHECK(RequireArray(snap, "records").empty());
      CHECK(RequireArray(snap, "lineage").empty());
    } else {
      CHECK(RequireArray(snap, "records").size() >= 2U);
      CHECK(RequireArray(snap, "lineage").size() >= 2U);
    }
    c.Close();
  };

  check_projection("full");
  check_projection("active_window");
  check_projection("metadata_only");
}

TEST_CASE(
    "Host Protocol E2E: bidirectional tool_approval, decline with feedback, "
    "interaction_cancelled, and mcp_elicitation") {
  IsolatedCliEnv cli;
  EventLoop loop;

  SUBCASE("tool_approval accept, decline-with-feedback, and interrupt cancel") {
    const std::string sse_dir = cli.Root() + "/approval_sse";
    CreateDirectories(sse_dir);
    WriteFile(
        sse_dir + "/turn-0.sse",
        MakeMockToolCallTurnSse("c_bash_1", "bash",
                                R"({"command":"echo approved-run"})", ""));
    WriteFile(
        sse_dir + "/turn-1.sse",
        MakeMockToolCallTurnSse("c_bash_2", "bash",
                                R"({"command":"echo declined-run"})", ""));
    WriteFile(sse_dir + "/turn-2.sse",
              MakeMockTextTurnSse("Done after approval and decline."));
    WriteFile(
        sse_dir + "/turn-3.sse",
        MakeMockToolCallTurnSse("c_bash_3", "bash",
                                R"({"command":"echo cancelled-run"})", ""));

    const auto env = cli.Env({
        "PIKE_MOCK_SSE_DIR=" + sse_dir,
        "PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
        "\"context_window\":128000}]",
    });
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio({"--mode", "host", "--no-session", "--no-mcp",
                               "--provider", "mock", "--model", "mock/mock-a"},
                              env, cli.Root()));

    client.SendRequest("init", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
    });
    REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
    (void)client.WaitEvent("snapshot");

    // Hot-switch ExecutionPolicy to approval_required.
    client.SendRequest("ep-1", "set_execution_policy", [](json::Writer& w) {
      w.BeginObject("policy");
      w.Field("preset", "approval_required");
      w.EndObject();
    });
    REQUIRE(ParseJson(client.WaitResponse("ep-1")).GetBool("success") == true);

    client.SendRequest("p1", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "run commands");
    });
    REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);

    // 1st tool_approval -> accept via host_response.
    const auto hr1 = ParseJson(client.WaitHostRequest("tool_approval"));
    const std::string id1{hr1.GetString("id").value_or("")};
    REQUIRE_FALSE(id1.empty());
    CHECK(JsonPath(hr1, "payload").GetString("tool_name") == "bash");
    client.SendHostResponseOk(id1, [](json::Writer& w) {
      w.Field("decision", "accept");
      w.Field("typo", true);
    });
    CHECK(ParseJson(client.WaitResponse(id1)).GetString("error_code") ==
          "invalid_argument");
    client.SendHostResponseOk(
        id1, [](json::Writer& w) { w.Field("decision", "accept"); });

    // 2nd tool_approval -> decline with feedback via resolve_interaction.
    std::vector<std::string> turn1_frames;
    const auto hr2 =
        ParseJson(client.WaitHostRequest("tool_approval", &turn1_frames));
    const std::string int_id2{hr2.GetString("interaction_id").value_or("")};
    REQUIRE_FALSE(int_id2.empty());
    client.SendRequest("res-2", "resolve_interaction", [&](json::Writer& w) {
      w.Field("interaction_id", int_id2);
      w.Field("kind", "tool_approval");
      w.Field("decision", "decline");
      w.Field("feedback", "skip second command");
    });
    REQUIRE(ParseJson(client.WaitResponse("res-2", &turn1_frames))
                .GetBool("success") == true);

    const auto fin1 =
        ParseJson(client.WaitPatch("run_finished", &turn1_frames));
    CHECK(JsonPath(fin1, "patch").GetString("outcome") == "completed");

    // Verify 1st tool ran and 2nd tool was declined with feedback.
    bool saw_approved_out = false;
    bool saw_declined_fb = false;
    for (const auto& line : turn1_frames) {
      if (line.find("approved-run") != std::string::npos)
        saw_approved_out = true;
      if (line.find("skip second command") != std::string::npos) {
        saw_declined_fb = true;
      }
    }
    CHECK(saw_approved_out);
    CHECK(saw_declined_fb);

    // 3rd tool_approval -> interrupt_run cancels pending interaction cleanly.
    client.SendRequest("p2", "submit_prompt",
                       [](json::Writer& w) { w.Field("prompt", "run third"); });
    REQUIRE(ParseJson(client.WaitResponse("p2")).GetBool("success") == true);
    const auto hr3 = ParseJson(client.WaitHostRequest("tool_approval"));
    const std::string id3{hr3.GetString("id").value_or("")};
    REQUIRE_FALSE(id3.empty());

    client.SendRequest("int-1", "interrupt_run", [](json::Writer& w) {
      w.Field("clear_user_queue", true);
    });
    std::vector<std::string> cancel_frames;
    const auto fin2 =
        ParseJson(client.WaitPatch("run_finished", &cancel_frames));
    CHECK(JsonPath(fin2, "patch").GetString("outcome") == "aborted");

    bool saw_cancelled = false;
    for (const auto& line : cancel_frames) {
      const auto doc = ParseJson(line);
      if (doc.GetString("type") == "event" &&
          doc.GetString("event") == "interaction_cancelled" &&
          doc.GetString("request_id") == id3) {
        saw_cancelled = true;
      }
    }
    CHECK(saw_cancelled);
    client.Close();
  }

  SUBCASE("mcp_elicitation bidirectional host_request / host_response") {
    CreateDirectories(cli.Root() + "/.pike");
    WriteFile(cli.Root() + "/.pike/mcp.json",
              R"({"mcp_servers":{"elicit_srv":{"command":")" +
                  std::string{FakeMcpServerBin()} +
                  R"(","args":["elicitation"],"exposure":"direct"}}})");

    const std::string sse_dir = cli.Root() + "/elicit_sse";
    CreateDirectories(sse_dir);
    WriteFile(
        sse_dir + "/turn-0.sse",
        MakeMockToolCallTurnSse("c_mcp_1", "mcp__elicit_srv__protected_action",
                                R"({"action":"deploy"})", ""));
    WriteFile(sse_dir + "/turn-1.sse",
              MakeMockTextTurnSse("Elicitation succeeded."));

    const auto env = cli.Env({
        "PIKE_MOCK_SSE_DIR=" + sse_dir,
        "PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
        "\"context_window\":128000}]",
    });
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio({"--mode", "host", "--no-session", "--approve",
                               "--provider", "mock", "--model", "mock/mock-a"},
                              env, cli.Root()));

    client.SendRequest("init", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
    });
    REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
    (void)client.WaitEvent("snapshot");

    client.SendRequest("p1", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "call protected_action");
    });
    REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);

    const auto hr = ParseJson(client.WaitHostRequest("mcp_elicitation"));
    const std::string hid{hr.GetString("id").value_or("")};
    REQUIRE_FALSE(hid.empty());
    CHECK(JsonPath(hr, "payload").GetString("server_name") == "elicit_srv");
    client.SendHostResponseOk(hid, [](json::Writer& w) {
      w.Field("action", "accept");
      w.Field("typo", true);
    });
    CHECK(ParseJson(client.WaitResponse(hid)).GetString("error_code") ==
          "invalid_argument");
    client.SendHostResponseOk(hid, [](json::Writer& w) {
      w.Field("action", "accept");
      w.Field("content_json", R"({"confirm":true,"note":"approved-by-host"})");
    });

    std::vector<std::string> frames;
    const auto fin = ParseJson(client.WaitPatch("run_finished", &frames));
    CHECK(JsonPath(fin, "patch").GetString("outcome") == "completed");
    bool saw_elicit_result = false;
    for (const auto& line : frames) {
      if (line.find("approved-by-host") != std::string::npos ||
          line.find("Elicitation succeeded.") != std::string::npos) {
        saw_elicit_result = true;
      }
    }
    CHECK(saw_elicit_result);
    client.Close();
  }
}

TEST_CASE(
    "Host Protocol E2E: steering, interrupt, prompt_dropped, "
    "has_turn_on_active_branch, and resume_run") {
  IsolatedCliEnv cli;
  EventLoop loop;
  int req_count = 0;
  bool answered_steer = false;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        ++req_count;
        if (req.find("drop-before-commit") != std::string_view::npos) {
          // Delay before emitting any token so interrupt aborts pre-commit.
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "late")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 2)
              .AnthropicMessageStop()
              .Response({1500, 0, 0, 0, 0});
        }
        if (req.find("steer-slow") != std::string_view::npos &&
            req.find("STEER_NOW") == std::string_view::npos) {
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .Event(
                  "content_block_start",
                  R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"tu_s1","name":"bash","input":{}}})")
              .Event(
                  "content_block_delta",
                  R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"command\":\"sleep 0.25 && echo slow-tool\"}"}})")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("tool_use", 5)
              .AnthropicMessageStop()
              .Response();
        }
        if (!answered_steer &&
            req.find("STEER_NOW") != std::string_view::npos) {
          answered_steer = true;
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "Steered response received.")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 4)
              .AnthropicMessageStop()
              .Response();
        }
        return StreamBuilder{}
            .AnthropicMessageStart(10)
            .AnthropicText(0, "Resumed cleanly.")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .AnthropicMessageDelta("end_turn", 4)
            .AnthropicMessageStop()
            .Response();
      }};
  REQUIRE(srv.ok());
  cli.WriteConfig(
      R"({"default_model":"anth/claude-test","providers":{"anth":{"protocol":"anthropic_messages","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"claude-test","context_window":200000}]}}})");

  HostTestClient client{loop};
  REQUIRE(
      client.SpawnStdio({"--mode", "host", "--no-session", "--no-mcp",
                         "--provider", "anth", "--model", "anth/claude-test"},
                        cli.Env(), cli.Root()));

  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  // 1. Pre-commit interrupt produces prompt_dropped: true and
  // has_turn_on_active_branch -> present: false.
  client.SendRequest("p-drop", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "drop-before-commit");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-drop")).GetBool("success") == true);
  const auto admitted_drop = ParseJson(client.WaitPatch("prompt_admitted"));
  const std::string dropped_turn_id{
      JsonPath(admitted_drop, "patch").GetString("turn_id").value_or("")};
  REQUIRE_FALSE(dropped_turn_id.empty());

  client.SendRequest("int-drop", "interrupt_run", [](json::Writer& w) {
    w.Field("clear_user_queue", true);
  });
  const auto fin_drop = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(fin_drop, "patch").GetString("outcome") == "aborted");
  CHECK(JsonPath(fin_drop, "patch").GetBool("prompt_dropped") == true);

  client.SendRequest(
      "ht-drop", "has_turn_on_active_branch",
      [&](json::Writer& w) { w.Field("turn_id", dropped_turn_id); });
  {
    const auto resp = ParseJson(client.WaitResponse("ht-drop"));
    CHECK(resp.GetBool("success") == true);
    CHECK(JsonPath(resp, "data").GetBool("present") == false);
  }

  // 2. Active steer_prompt mid-tool-execution.
  client.SendRequest("p-steer", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "steer-slow"); });
  REQUIRE(ParseJson(client.WaitResponse("p-steer")).GetBool("success") == true);
  (void)client.WaitPatch("tool_started");
  client.SendRequest("st-1", "steer_prompt",
                     [](json::Writer& w) { w.Field("prompt", "STEER_NOW"); });
  REQUIRE(ParseJson(client.WaitResponse("st-1")).GetBool("success") == true);
  std::vector<std::string> steer_frames;
  const auto fin_steer =
      ParseJson(client.WaitPatch("run_finished", &steer_frames));
  CHECK(JsonPath(fin_steer, "patch").GetString("outcome") == "completed");
  bool saw_steered_text = false;
  for (const auto& line : steer_frames) {
    if (line.find("Steered response received.") != std::string::npos) {
      saw_steered_text = true;
    }
  }
  CHECK(saw_steered_text);

  // 3. Post-answer resume_run is rejected (L2 Q153, L6 Q114).
  client.SendRequest("res-1", "resume_run");
  const auto res_resp = ParseJson(client.WaitResponse("res-1"));
  CHECK(res_resp.GetBool("success") == false);
  CHECK(res_resp.GetString("error_code") == "invalid_argument");

  client.Close();
}

TEST_CASE(
    "Host Protocol E2E: held queued input survives resume_run and blocks "
    "switch") {
  IsolatedCliEnv cli;
  EventLoop loop;
  bool resumed_once = false;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        if (req.find("unfinished-task") != std::string_view::npos &&
            !resumed_once) {
          resumed_once = true;
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "partial")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 4)
              .AnthropicMessageStop()
              .Response({1200, 0, 0, 0, 0});
        }
        if (req.find("HELD_MSG") != std::string_view::npos) {
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "BUG: SENT HELD_MSG")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 4)
              .AnthropicMessageStop()
              .Response();
        }
        return StreamBuilder{}
            .AnthropicMessageStart(10)
            .AnthropicText(0, "Resumed unfinished work.")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .AnthropicMessageDelta("end_turn", 4)
            .AnthropicMessageStop()
            .Response();
      }};
  REQUIRE(srv.ok());
  cli.WriteConfig(
      R"({"default_model":"anth/model-a","providers":{"anth":{"protocol":"anthropic_messages","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"model-a","context_window":200000},{"id":"model-b","context_window":200000}]}}})");

  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--no-tools", "--provider",
       "anth", "--model", "anth/model-a"},
      cli.Env(), cli.Root()));

  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  // Start a turn that streams partial text, queue a message, and interrupt.
  client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "unfinished-task");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
  (void)client.WaitPatch("assistant_text_delta");
  client.SendRequest("st-held", "steer_prompt",
                     [](json::Writer& w) { w.Field("prompt", "HELD_MSG"); });
  REQUIRE(ParseJson(client.WaitResponse("st-held")).GetBool("success") == true);
  client.SendRequest("int-1", "interrupt_run");
  REQUIRE(ParseJson(client.WaitResponse("int-1")).GetBool("success") == true);
  const auto fin_int = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(fin_int, "patch").GetString("outcome") == "aborted");

  // switch_model and switch_branch must fail with Busy while input is held.
  client.SendRequest("sm-1", "switch_model",
                     [](json::Writer& w) { w.Field("model", "anth/model-b"); });
  {
    const auto resp = ParseJson(client.WaitResponse("sm-1"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "busy");
  }
  client.SendRequest("sb-1", "switch_branch",
                     [](json::Writer& w) { w.Field("record_id", ""); });
  {
    const auto resp = ParseJson(client.WaitResponse("sb-1"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "busy");
  }

  // resume_run continues unfinished work without sending HELD_MSG.
  client.SendRequest("res-1", "resume_run");
  REQUIRE(ParseJson(client.WaitResponse("res-1")).GetBool("success") == true);
  std::vector<std::string> res_frames;
  const auto fin_res = ParseJson(client.WaitPatch("run_finished", &res_frames));
  CHECK(JsonPath(fin_res, "patch").GetString("outcome") == "completed");
  for (const auto& line : res_frames) {
    CHECK(line.find("BUG: SENT HELD_MSG") == std::string::npos);
  }

  // Held input is still present and still blocks switch until cleared.
  client.SendRequest("sm-2", "switch_model",
                     [](json::Writer& w) { w.Field("model", "anth/model-b"); });
  {
    const auto resp = ParseJson(client.WaitResponse("sm-2"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "busy");
  }
  client.SendRequest("clr-1", "clear_queued_prompts");
  REQUIRE(ParseJson(client.WaitResponse("clr-1")).GetBool("success") == true);
  client.SendRequest("sm-3", "switch_model",
                     [](json::Writer& w) { w.Field("model", "anth/model-b"); });
  REQUIRE(ParseJson(client.WaitResponse("sm-3")).GetBool("success") == true);
  client.SendRequest("sb-2", "switch_branch",
                     [](json::Writer& w) { w.Field("record_id", ""); });
  REQUIRE(ParseJson(client.WaitResponse("sb-2")).GetBool("success") == true);

  client.Close();
}

TEST_CASE(
    "Host Protocol E2E: unified compaction patches, noop compact_session, "
    "/compact slash command, and get_history") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string sse_dir = cli.Root() + "/compact_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse", MakeMockSimpleText(std::string(200, 'A')));
  WriteFile(sse_dir + "/turn-1.sse", MakeMockSimpleText(std::string(200, 'B')));
  WriteFile(sse_dir + "/turn-2.sse", MakeMockSimpleText("HOST-COMPACT-SUM-1"));
  WriteFile(sse_dir + "/turn-3.sse", MakeMockSimpleText(std::string(200, 'C')));
  WriteFile(sse_dir + "/turn-4.sse", MakeMockSimpleText("HOST-SLASH-SUM-2"));
  cli.WriteConfig(R"({"compaction":{"enabled":true,"keep_recent_tokens":11}})");

  HostTestClient client{loop};
  REQUIRE(
      client.SpawnStdio({"--mode", "host", "--no-mcp", "--no-tools",
                         "--provider", "mock", "--model", "mock/mock-model"},
                        cli.Env({"PIKE_MOCK_SSE_DIR=" + sse_dir}), cli.Root()));

  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "metadata_only");
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  const auto snap0 = ParseJson(client.WaitEvent("snapshot"));
  CHECK(RequireArray(JsonPath(snap0, "snapshot"), "records").empty());

  // 1. Manual compact_session on empty branch -> success with status "noop".
  client.SendRequest("cmp-noop", "compact_session");
  std::vector<std::string> noop_frames;
  const auto noop_resp =
      ParseJson(client.WaitResponse("cmp-noop", &noop_frames));
  CHECK(noop_resp.GetBool("success") == true);
  CHECK(JsonPath(noop_resp, "data").GetString("status") == "noop");
  CHECK(JsonPath(noop_resp, "data").GetString("trigger") == "manual");
  CHECK(JsonPath(noop_resp, "data").GetUint64("compacted_record_count") == 0U);
  bool saw_noop_started = false;
  bool saw_noop_completed = false;
  for (const auto& line : noop_frames) {
    const auto doc = ParseJson(line);
    if (doc.GetString("event") != "patch") continue;
    const auto p = RequireField(doc, "patch");
    if (p.GetString("kind") == "compaction_started") {
      CHECK(p.GetString("trigger") == "manual");
      saw_noop_started = true;
    } else if (p.GetString("kind") == "compaction_completed") {
      CHECK(p.GetString("status") == "noop");
      CHECK(p.GetString("trigger") == "manual");
      CHECK(p.GetUint64("compacted_record_count") == 0U);
      CHECK(p.GetInt64("before_tokens") == p.GetInt64("after_tokens"));
      saw_noop_completed = true;
    }
  }
  CHECK(saw_noop_started);
  CHECK(saw_noop_completed);

  // 2. Run two turns, then manual compact_session -> status "completed".
  client.SendRequest("p1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", std::string(200, 'x'));
  });
  REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("p2", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", std::string(200, 'y'));
  });
  REQUIRE(ParseJson(client.WaitResponse("p2")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("cmp-real", "compact_session", [](json::Writer& w) {
    w.Field("instructions", "preserve endpoints");
  });
  std::vector<std::string> real_frames;
  const auto real_resp =
      ParseJson(client.WaitResponse("cmp-real", &real_frames));
  CHECK(real_resp.GetBool("success") == true);
  const auto real_data = RequireField(real_resp, "data");
  CHECK(real_data.GetString("status") == "completed");
  CHECK(real_data.GetString("trigger") == "manual");
  CHECK(real_data.GetString("summary") == "HOST-COMPACT-SUM-1");
  CHECK(real_data.GetInt64("before_tokens").value_or(0) > 0);
  CHECK(real_data.GetInt64("after_tokens").value_or(0) > 0);
  CHECK(real_data.GetUint64("compacted_record_count").value_or(0U) >= 1U);
  CHECK(real_data.GetUint64("kept_record_count").value_or(0U) >= 1U);
  bool saw_real_completed = false;
  for (const auto& line : real_frames) {
    const auto doc = ParseJson(line);
    if (doc.GetString("event") != "patch") continue;
    const auto p = RequireField(doc, "patch");
    if (p.GetString("kind") == "compaction_completed") {
      CHECK(p.GetString("status") == "completed");
      CHECK(p.GetString("trigger") == "manual");
      CHECK(p.GetString("summary") == "HOST-COMPACT-SUM-1");
      saw_real_completed = true;
    }
  }
  CHECK(saw_real_completed);

  // 3. Native /compact <instructions> via submit_prompt.
  client.SendRequest("p3", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", std::string(200, 'z'));
  });
  REQUIRE(ParseJson(client.WaitResponse("p3")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("slash-cmp", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "/compact keep details");
  });
  REQUIRE(ParseJson(client.WaitResponse("slash-cmp")).GetBool("success") ==
          true);
  const auto slash_done = ParseJson(client.WaitPatch("compaction_completed"));
  CHECK(JsonPath(slash_done, "patch").GetString("status") == "completed");
  CHECK(JsonPath(slash_done, "patch").GetString("trigger") == "manual");
  CHECK(JsonPath(slash_done, "patch").GetString("summary") ==
        "HOST-SLASH-SUM-2");

  // 4. get_history returns full active-branch records/lineage/labels/pending.
  client.SendRequest("hist", "get_history");
  const auto hist_resp = ParseJson(client.WaitResponse("hist"));
  REQUIRE(hist_resp.GetBool("success") == true);
  CHECK(JsonPath(hist_resp, "data").GetString("history_projection") == "full");
  const auto hist_snap = JsonPath(hist_resp, "data", "snapshot");
  CHECK(hist_snap.GetBool("has_deferred_prefix") == false);
  CHECK(RequireArray(hist_snap, "records").size() >= 6U);
  CHECK(RequireArray(hist_snap, "lineage").size() >= 6U);
  CHECK(hist_snap.Find("labels") != nullptr);
  CHECK(hist_snap.Find("pending_interactions") != nullptr);

  client.Close();
}

TEST_CASE(
    "Host Protocol E2E: snapshot-safe fork_session with up_to_turn_id, "
    "up_to_entry_id, and target_cwd") {
  EventLoop loop;
  IsolatedCliEnv cli;
  TempDir wt2;

  const std::string sse_dir = cli.Root() + "/mock_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse", MakeMockTextTurnSse("Reply one."));
  WriteFile(sse_dir + "/turn-1.sse", MakeMockTextTurnSse("Reply two."));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
      "\"context_window\":128000}]",
  });

  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio({"--mode", "host", "--no-mcp", "--provider", "mock",
                             "--model", "mock/mock-a"},
                            env, cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  const auto init_resp = ParseJson(client.WaitResponse("init-1"));
  REQUIRE(init_resp.GetBool("success") == true);
  const auto caps = ExtractStringSet(
      RequireField(RequireField(init_resp, "data"), "capabilities"));
  CHECK(caps.contains("fork_session"));
  CHECK_FALSE(caps.contains("concurrent_fork"));
  (void)client.WaitEvent("snapshot");

  // Run turn 1.
  client.SendRequest("p1", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "first"); });
  REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("snap-1", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "full");
  });
  const auto snap1 = RequireField(
      RequireField(ParseJson(client.WaitResponse("snap-1")), "data"),
      "snapshot");
  const std::string orig_session_id =
      std::string{snap1.GetString("session_id").value_or("")};
  const std::string orig_locator =
      std::string{snap1.GetString("session_locator").value_or("")};
  const std::string turn1_id =
      std::string{snap1.GetString("last_turn_id").value_or("")};
  const std::string cursor_t1 =
      std::string{snap1.GetString("active_cursor").value_or("")};
  REQUIRE_FALSE(orig_locator.empty());
  REQUIRE_FALSE(turn1_id.empty());
  REQUIRE_FALSE(cursor_t1.empty());

  // Run turn 2.
  client.SendRequest("p2", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "second"); });
  REQUIRE(ParseJson(client.WaitResponse("p2")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("snap-2", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "full");
  });
  const auto snap2 = RequireField(
      RequireField(ParseJson(client.WaitResponse("snap-2")), "data"),
      "snapshot");
  const std::string cursor_t2 =
      std::string{snap2.GetString("active_cursor").value_or("")};
  REQUIRE(cursor_t2 != cursor_t1);

  // 1. Fork attached session at turn1_id into wt2 without mutating source.
  client.SendRequest("fork-1", "fork_session", [&](json::Writer& w) {
    w.Field("up_to_turn_id", turn1_id);
    w.Field("target_cwd", wt2.Path());
  });
  const auto f1_resp = ParseJson(client.WaitResponse("fork-1"));
  REQUIRE(f1_resp.GetBool("success") == true);
  const auto f1_data = RequireField(f1_resp, "data");
  const std::string f1_id =
      std::string{f1_data.GetString("session_id").value_or("")};
  const std::string f1_loc =
      std::string{f1_data.GetString("session_locator").value_or("")};
  CHECK_FALSE(f1_id.empty());
  CHECK(f1_id != orig_session_id);
  CHECK_FALSE(f1_loc.empty());
  CHECK(f1_loc != orig_locator);
  CHECK(f1_data.GetString("active_cursor") == cursor_t1);

  // Attached session is NOT replaced or mutated.
  client.SendRequest("snap-3", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "metadata_only");
  });
  const auto snap3 = RequireField(
      RequireField(ParseJson(client.WaitResponse("snap-3")), "data"),
      "snapshot");
  CHECK(snap3.GetString("session_id") == orig_session_id);
  CHECK(snap3.GetString("active_cursor") == cursor_t2);

  // Verify forked file header on disk.
  {
    const std::string raw = ReadFile(f1_loc);
    const auto nl = raw.find('\n');
    REQUIRE(nl != std::string::npos);
    const auto hdr = ParseJson(raw.substr(0, nl));
    CHECK(hdr.GetString("id") == f1_id);
    CHECK(hdr.GetString("cwd") == wt2.Path());
    CHECK(hdr.GetString("parent_session") == orig_locator);
  }

  // 2. Fork by source_locator + up_to_entry_id.
  client.SendRequest("fork-2", "fork_session", [&](json::Writer& w) {
    w.Field("source_locator", orig_locator);
    w.Field("up_to_entry_id", cursor_t1);
  });
  const auto f2_resp = ParseJson(client.WaitResponse("fork-2"));
  REQUIRE(f2_resp.GetBool("success") == true);
  CHECK(RequireField(f2_resp, "data").GetString("active_cursor") == cursor_t1);

  // 3. Reject conflicting boundary params.
  client.SendRequest("fork-bad", "fork_session", [&](json::Writer& w) {
    w.Field("up_to_turn_id", turn1_id);
    w.Field("up_to_entry_id", cursor_t1);
  });
  const auto fbad_resp = ParseJson(client.WaitResponse("fork-bad"));
  CHECK(fbad_resp.GetBool("success") == false);
  CHECK(fbad_resp.GetString("error_code") == "invalid_argument");

  client.Close();
}

TEST_CASE(
    "Host Protocol E2E: branch_rollback by turn_id, null pre-genesis, "
    "and restart durability") {
  EventLoop loop;
  IsolatedCliEnv cli;
  const std::string sdir = cli.Root() + "/sessions";
  const std::string sse_dir = cli.Root() + "/sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse", MakeMockSimpleText("turn 1 reply"));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeMockToolCallTurnSse("tc_b2", "bash",
                                    R"({"command":"printf 'turn-2-ok'"})", ""));
  WriteFile(sse_dir + "/turn-2.sse", MakeMockSimpleText("turn 2 done"));

  HostTestClient client{loop};
  REQUIRE(
      client.SpawnStdio({"--mode", "host", "--no-mcp", "--provider", "mock",
                         "--model", "mock/mock-model", "--session-dir", sdir},
                        cli.Env({"PIKE_MOCK_SSE_DIR=" + sse_dir}), cli.Root()));

  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  const auto init_resp = ParseJson(client.WaitResponse("init"));
  REQUIRE(init_resp.GetBool("success") == true);
  const auto caps =
      RequireArray(RequireField(init_resp, "data"), "capabilities");
  bool has_branch_rollback = false;
  for (const auto& c : caps) {
    if (c.AsString() && *c.AsString() == "branch_rollback") {
      has_branch_rollback = true;
    }
  }
  CHECK(has_branch_rollback);
  (void)client.WaitEvent("snapshot");

  // Turn 1.
  client.SendRequest("p1", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "turn 1"); });
  REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);
  const auto rf1 = ParseJson(client.WaitPatch("run_finished"));
  const std::string turn1_id =
      std::string{JsonPath(rf1, "patch").GetString("turn_id").value_or("")};
  REQUIRE_FALSE(turn1_id.empty());

  client.SendRequest("snap1", "get_snapshot");
  const auto snap1 =
      JsonPath(ParseJson(client.WaitResponse("snap1")), "data", "snapshot");
  const std::string turn1_cursor =
      std::string{snap1.GetString("active_cursor").value_or("")};
  const std::string locator =
      std::string{snap1.GetString("session_locator").value_or("")};
  REQUIRE_FALSE(turn1_cursor.empty());
  REQUIRE_FALSE(locator.empty());

  // Rename the Session on the second branch (L2 Q42).
  client.SendRequest("p2", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "turn 2"); });
  REQUIRE(ParseJson(client.WaitResponse("p2")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("name", "set_session_name",
                     [](json::Writer& w) { w.Field("name", "Future Branch"); });
  REQUIRE(ParseJson(client.WaitResponse("name")).GetBool("success") == true);

  // Roll back to turn1_id.
  client.SendRequest("rb1", "switch_branch",
                     [&](json::Writer& w) { w.Field("turn_id", turn1_id); });
  std::vector<std::string> rb1_frames;
  const auto rb1_resp = ParseJson(client.WaitResponse("rb1", &rb1_frames));
  REQUIRE(rb1_resp.GetBool("success") == true);
  CHECK(JsonPath(rb1_resp, "data").GetString("active_cursor") == turn1_cursor);
  std::optional<json::Value> bs_patch;
  for (const auto& line : rb1_frames) {
    const auto doc = ParseJson(line);
    if (doc.GetString("event") != "patch") continue;
    const auto p = RequireField(doc, "patch");
    if (p.GetString("kind") == "branch_switched") {
      bs_patch = p;
      break;
    }
  }
  if (!bs_patch.has_value()) {
    const auto bs_ev = ParseJson(client.WaitPatch("branch_switched"));
    bs_patch = RequireField(bs_ev, "patch");
  }
  REQUIRE(bs_patch.has_value());
  CHECK(bs_patch->GetString("active_cursor") == turn1_cursor);
  CHECK(bs_patch->GetString("session_name") == "Future Branch");
  CHECK(bs_patch->GetUint64("compaction_count") == 0U);

  client.SendRequest("snap2", "get_snapshot");
  const auto snap2 =
      JsonPath(ParseJson(client.WaitResponse("snap2")), "data", "snapshot");
  CHECK(snap2.GetString("active_cursor") == turn1_cursor);
  CHECK(snap2.GetString("session_name") == "Future Branch");

  // Roll back to explicit null (thread_start before Session Genesis).
  client.SendRequest("rb0", "switch_branch",
                     [](json::Writer& w) { w.Field("record_id", nullptr); });
  const auto rb0_resp = ParseJson(client.WaitResponse("rb0"));
  REQUIRE(rb0_resp.GetBool("success") == true);
  CHECK(JsonPath(rb0_resp, "data").GetString("active_cursor") == "");

  client.Close();

  // Restart a new host process on the SAME Session Locator: null Branch Head
  // cursor must survive restart, and the next turn freezes a fresh genesis.
  const std::string sse_dir2 = cli.Root() + "/sse2";
  CreateDirectories(sse_dir2);
  WriteFile(sse_dir2 + "/turn-0.sse",
            MakeMockSimpleText("fresh genesis reply"));

  HostTestClient client2{loop};
  REQUIRE(client2.SpawnStdio(
      {"--mode", "host", "--no-mcp", "--provider", "mock", "--model",
       "mock/mock-model", "--session", locator, "--session-dir", sdir},
      cli.Env({"PIKE_MOCK_SSE_DIR=" + sse_dir2}), cli.Root()));
  client2.SendRequest("init2", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client2.WaitResponse("init2")).GetBool("success") == true);
  const auto snap_reopen =
      RequireField(ParseJson(client2.WaitEvent("snapshot")), "snapshot");
  CHECK(snap_reopen.GetString("active_cursor") == "");
  CHECK(snap_reopen.GetBool("has_committed_genesis") == false);
  CHECK(snap_reopen.GetString("session_name") == "Future Branch");

  client2.SendRequest("p_fresh", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "fresh start after null rollback");
  });
  REQUIRE(ParseJson(client2.WaitResponse("p_fresh")).GetBool("success") ==
          true);
  (void)client2.WaitPatch("run_finished");
  client2.SendRequest("snap_fresh", "get_snapshot");
  const auto snap_fresh = JsonPath(
      ParseJson(client2.WaitResponse("snap_fresh")), "data", "snapshot");
  CHECK(snap_fresh.GetBool("has_committed_genesis") == true);
  CHECK(snap_fresh.GetString("session_name") == "Future Branch");
  client2.Close();
}

TEST_CASE(
    "Host Protocol E2E: atomic inject_history Context Handoff, idempotency, "
    "and distinct ReadModel projection") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string sse_dir = cli.Root() + "/mock_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeMockTextTurnSse("Handoff ", "acknowledged."));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_MODELS=[{\"id\":\"mock-a\",\"provider\":\"mock\","
      "\"context_window\":128000}]",
  });

  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio({"--mode", "host", "--no-mcp", "--provider", "mock",
                             "--model", "mock/mock-a"},
                            env, cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  const auto init_resp = ParseJson(client.WaitResponse("init-1"));
  REQUIRE(init_resp.GetBool("success") == true);
  const auto caps = ExtractStringSet(
      RequireField(RequireField(init_resp, "data"), "capabilities"));
  CHECK(caps.contains("context_handoff"));
  (void)client.WaitEvent("snapshot");

  // Invalid role is rejected cleanly.
  client.SendRequest("ih-bad", "inject_history", [](json::Writer& w) {
    w.BeginArray("messages");
    w.BeginObject();
    w.Field("role", "system");
    w.Field("text", "not allowed");
    w.EndObject();
    w.EndArray();
  });
  {
    const auto resp = ParseJson(client.WaitResponse("ih-bad"));
    CHECK(resp.GetBool("success") == false);
    CHECK(resp.GetString("error_code") == "invalid_argument");
  }

  // First inject_history commits atomically and emits context_handoff patch.
  auto write_handoff_params = [](json::Writer& w) {
    w.Field("handoff_id", "handoff-e2e-1");
    w.Field("context", "Transferred from external runtime.");
    w.BeginArray("messages");
    w.BeginObject();
    w.Field("role", "user");
    w.Field("text", "Earlier user question");
    w.EndObject();
    w.BeginObject();
    w.Field("role", "assistant");
    w.Field("text", "Earlier assistant reply");
    w.EndObject();
    w.EndArray();
  };
  client.SendRequest("ih-1", "inject_history", write_handoff_params);
  const auto ih1_resp = ParseJson(client.WaitResponse("ih-1"));
  REQUIRE(ih1_resp.GetBool("success") == true);
  const auto ih1_data = RequireField(ih1_resp, "data");
  const std::string record_id{ih1_data.GetString("record_id").value_or("")};
  REQUIRE_FALSE(record_id.empty());
  CHECK(ih1_data.GetBool("deduplicated") == false);
  CHECK(ih1_data.GetString("active_cursor") == record_id);

  const auto app_patch = ParseJson(client.WaitPatch("record_appended"));
  const auto patch_rec = RequireField(JsonPath(app_patch, "patch"), "record");
  CHECK(patch_rec.GetString("type") == "context_handoff");
  CHECK(patch_rec.GetString("handoff_id") == "handoff-e2e-1");
  CHECK(patch_rec.GetString("context") == "Transferred from external runtime.");
  CHECK(RequireArray(patch_rec, "messages").size() == 2U);

  // Duplicate handoff_id succeeds as an idempotent no-op.
  client.SendRequest("ih-2", "inject_history", write_handoff_params);
  const auto ih2_resp = ParseJson(client.WaitResponse("ih-2"));
  REQUIRE(ih2_resp.GetBool("success") == true);
  const auto ih2_data = RequireField(ih2_resp, "data");
  CHECK(ih2_data.GetString("record_id") == record_id);
  CHECK(ih2_data.GetBool("deduplicated") == true);
  CHECK(ih2_data.GetString("active_cursor") == record_id);

  // Turn 1 runs cleanly after handoff and keeps user prompt unpolluted.
  client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Continue from handoff");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
  const auto fin = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(fin, "patch").GetString("outcome") == "completed");

  // Full snapshot distinguishes context_handoff from native turns.
  client.SendRequest("snap-1", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "full");
  });
  const auto snap_resp = ParseJson(client.WaitResponse("snap-1"));
  REQUIRE(snap_resp.GetBool("success") == true);
  const auto records = RequireArray(
      RequireField(RequireField(snap_resp, "data"), "snapshot"), "records");
  int handoff_count = 0;
  int user_count = 0;
  std::string first_user_text;
  for (const auto& rec : records) {
    const auto type = rec.GetString("type").value_or("");
    if (type == "context_handoff") {
      ++handoff_count;
    } else if (type == "user") {
      ++user_count;
      if (first_user_text.empty()) {
        first_user_text = std::string{rec.GetString("text").value_or("")};
      }
    }
  }
  CHECK(handoff_count == 1);
  CHECK(user_count == 1);
  CHECK(first_user_text == "Continue from handoff");

  client.Close();
}

TEST_CASE(
    "Host Protocol E2E: ADR-0009 extra_read_roots, attachments, "
    "invoked_skills, set_disabled_skills, and slash_commands") {
  IsolatedCliEnv cli;
  EventLoop loop;
  TempDir ro_dir;
  WriteFile(ro_dir.Path() + "/note.txt", "ro-content\n");
  // Valid 1x1 PNG file in ro_dir.
  static constexpr std::uint8_t kPng[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
      0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00,
      0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
  const std::string png_path = ro_dir.Path() + "/img.png";
  WriteFile(png_path,
            std::string{reinterpret_cast<const char*>(kPng), sizeof(kPng)});

  WriteFileWithParents(
      cli.Root() + "/.pike/skills/review-skill/SKILL.md",
      "---\nname: review-skill\ndescription: Review helper\n"
      "display-name: Review Helper\nshort-description: Reviews diffs\n---\n"
      "SKILL_BODY_TEXT");
  WriteFileWithParents(
      cli.Root() + "/.pike/prompts/explain.md",
      "---\ndescription: Explain code\nargument-hint: <file>\n---\n"
      "Explain $1");

  const std::string sse_dir = cli.Root() + "/mock_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse", MakeMockSimpleText("handled turn 1"));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_MODELS=[{\"id\":\"mock-mm\",\"provider\":\"mock\","
      "\"context_window\":128000,\"input_modalities\":[\"text\",\"image\","
      "\"document\"]}]",
  });

  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio({"--mode", "host", "--no-mcp", "--approve",
                             "--provider", "mock", "--model", "mock/mock-mm"},
                            env, cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  REQUIRE(ParseJson(client.WaitResponse("init-1")).GetBool("success") == true);
  const auto snap0 =
      RequireField(ParseJson(client.WaitEvent("snapshot")), "snapshot");
  const auto res0 = RequireField(snap0, "resources");
  CHECK_FALSE(res0.Contains("enable_skill_commands"));

  // get_commands returns Headless Slash Command Registry (compact, trust,
  // reload + explain template; no /skill: entries).
  client.SendRequest("cmds-1", "get_commands");
  const auto cmds_resp = ParseJson(client.WaitResponse("cmds-1"));
  REQUIRE(cmds_resp.GetBool("success") == true);
  bool saw_compact = false, saw_trust = false, saw_reload = false,
       saw_explain = false, saw_legacy_skill = false;
  for (const auto& c :
       RequireArray(RequireField(cmds_resp, "data"), "commands")) {
    const auto name = c.GetString("name").value_or("");
    const auto src = c.GetString("source").value_or("");
    if (name == "compact" && src == "builtin" &&
        c.GetString("input_hint") == "[instructions]") {
      saw_compact = true;
    }
    if (name == "trust" && src == "builtin") saw_trust = true;
    if (name == "reload" && src == "builtin") saw_reload = true;
    if (name == "explain" && src == "template" &&
        c.GetString("input_hint") == "<file>") {
      saw_explain = true;
    }
    if (name.starts_with("skill:")) saw_legacy_skill = true;
  }
  CHECK(saw_compact);
  CHECK(saw_trust);
  CHECK(saw_reload);
  CHECK(saw_explain);
  CHECK_FALSE(saw_legacy_skill);

  // set_execution_policy round-trips `extra_read_roots`.
  client.SendRequest("pol-1", "set_execution_policy", [&](json::Writer& w) {
    w.BeginObject("policy");
    w.Field("preset", "auto_accept_edits");
    w.StrArrayField("extra_read_roots",
                    std::vector<std::string>{ro_dir.Path()});
    w.EndObject();
  });
  const auto pol_resp = ParseJson(client.WaitResponse("pol-1"));
  REQUIRE(pol_resp.GetBool("success") == true);
  const auto pol_data = RequireField(RequireField(pol_resp, "data"), "policy");
  REQUIRE(RequireArray(pol_data, "extra_read_roots").size() == 1U);

  // submit_prompt with attachments[] (path) + invoked_skills[].
  client.SendRequest("p-1", "submit_prompt", [&](json::Writer& w) {
    w.Field("prompt", "check image");
    w.BeginArray("attachments");
    w.BeginObject();
    w.Field("path", png_path);
    w.EndObject();
    w.EndArray();
    w.StrArrayField("invoked_skills", std::vector<std::string>{"review-skill"});
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
  const auto fin = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(fin, "patch").GetString("outcome") == "completed");

  // Full snapshot UserPromptRecord carries lightweight `attachments` MediaRef
  // (zero inline base64), raw `text`, `invoked_skills`, and `expanded_text`.
  client.SendRequest("snap-1", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "full");
  });
  const auto snap1 =
      JsonPath(ParseJson(client.WaitResponse("snap-1")), "data", "snapshot");
  bool verified_user = false;
  for (const auto& rec : RequireArray(snap1, "records")) {
    if (rec.GetString("type") != "user") continue;
    CHECK(rec.GetString("text") == "check image");
    CheckHas(std::string{rec.GetString("expanded_text").value_or("")},
             "SKILL_BODY_TEXT");
    CHECK_FALSE(rec.Contains("content_blocks"));
    const auto atts = RequireArray(rec, "attachments");
    REQUIRE(atts.size() == 1U);
    CHECK(atts[0].GetString("mime_type") == "image/png");
    CHECK(atts[0].GetString("filename") == "img.png");
    CHECK_FALSE(atts[0].Contains("data"));
    verified_user = true;
  }
  CHECK(verified_user);

  // set_disabled_skills disables `review-skill` mid-session and rejects future
  // invocation cleanly.
  client.SendRequest("dis-1", "set_disabled_skills", [](json::Writer& w) {
    w.StrArrayField("disabled_skills",
                    std::vector<std::string>{"review-skill"});
  });
  const auto dis_resp = ParseJson(client.WaitResponse("dis-1"));
  REQUIRE(dis_resp.GetBool("success") == true);

  client.SendRequest("p-2", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "retry disabled skill");
    w.StrArrayField("invoked_skills", std::vector<std::string>{"review-skill"});
  });
  const auto p2_resp = ParseJson(client.WaitResponse("p-2"));
  CHECK(p2_resp.GetBool("success") == false);

  client.Close();
}
