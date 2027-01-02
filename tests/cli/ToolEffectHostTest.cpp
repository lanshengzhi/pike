#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/Json.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tool_effect_host_test {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;

std::string MakeToolCallSse(std::string_view call_id,
                            std::string_view tool_name,
                            std::string_view args_json) {
  auto esc = [](std::string_view s) {
    pike::json::Writer w;
    w.Elem(s);
    return w.Finish();
  };
  std::string out;
  out +=
      R"(data: {"id":"m1","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":)" +
      esc(call_id) + R"(,"type":"function","function":{"name":)" +
      esc(tool_name) + R"(,"arguments":)" + esc(args_json) +
      R"(}}]},"finish_reason":null}]})"
      "\n\n";
  out +=
      R"(data: {"id":"m1","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":40,"completion_tokens":15,"total_tokens":55}})"
      "\n\n";
  out += "data: [DONE]\n\n";
  return out;
}

std::string MakeTextSse(std::string_view text) {
  pike::json::Writer w;
  w.Elem(text);
  return R"(data: {"id":"m2","choices":[{"index":0,"delta":{"role":"assistant","content":)" +
         w.Finish() +
         R"(},"finish_reason":"stop"}],"usage":{"prompt_tokens":40,"completion_tokens":10,"total_tokens":50}})"
         "\n\n"
         "data: [DONE]\n\n";
}

std::optional<std::string> FindToolEffectInSnapshot(
    const pike::json::Value& snapshot, std::string_view call_id) {
  const auto* records = snapshot.Find("records");
  if (records == nullptr || records->AsArray() == nullptr) return std::nullopt;
  for (const auto& rec : *records->AsArray()) {
    if (rec.GetString("type") == "tool_result" &&
        rec.GetString("tool_call_id") == call_id) {
      if (auto eff = rec.GetString("effect")) return std::string{*eff};
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<pike::json::Value> FindToolMessageInCapture(
    const pike::json::Value& req_json, std::string_view call_id) {
  const auto* msgs = req_json.Find("messages");
  if (msgs == nullptr || msgs->AsArray() == nullptr) return std::nullopt;
  for (const auto& m : *msgs->AsArray()) {
    if (m.GetString("role") == "tool" &&
        m.GetString("tool_call_id") == call_id) {
      return m;
    }
  }
  return std::nullopt;
}

void StartPolicyHost(HostTestClient& client, const IsolatedCliEnv& cli) {
  const std::string sse_dir = cli.Root() + "/mock_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeToolCallSse("write-1", "write",
                            R"({"path":"pending.txt","content":"first"})"));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeToolCallSse("write-2", "write",
                            R"({"path":"next.txt","content":"second"})"));
  WriteFile(sse_dir + "/turn-2.sse", MakeTextSse("done"));

  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--no-hooks", "--provider",
       "mock", "--model", "mock/mock-effect"},
      cli.Env({"PIKE_MOCK_SSE_DIR=" + sse_dir}), cli.Root()));
  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");
}

json::Value ReplacePolicy(HostTestClient& client, std::string_view policy,
                          std::vector<std::string>* frames = nullptr) {
  client.SendRequest("policy", "set_execution_policy",
                     [&](json::Writer& w) { w.RawField("policy", policy); });
  return ParseJson(client.WaitResponse("policy", frames));
}

void SubmitWrites(HostTestClient& client) {
  client.SendRequest("prompt", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "write files"); });
  REQUIRE(ParseJson(client.WaitResponse("prompt")).GetBool("success") == true);
}

TEST_CASE("Host rejects invalid Execution Policy updates during approval") {
  IsolatedCliEnv cli;
  EventLoop loop;
  HostTestClient client{loop};
  StartPolicyHost(client, cli);
  REQUIRE(ReplacePolicy(client, R"({"preset":"approval_required"})")
              .GetBool("success") == true);
  SubmitWrites(client);
  const auto approval = ParseJson(client.WaitHostRequest("tool_approval"));
  const auto id = approval.GetString("id");
  REQUIRE(id.has_value());

  std::vector<std::string> frames;
  std::string_view invalid;
  SUBCASE("empty policy") { invalid = "{}"; }
  SUBCASE("empty preset") { invalid = R"({"preset":""})"; }
  SUBCASE("only Bash") { invalid = R"({"bash":"deny"})"; }
  SUBCASE("invalid disposition") {
    invalid = R"({"preset":"full_access","edit_workspace":"invalid"})";
  }
  SUBCASE("null restriction") {
    invalid = R"({"preset":"full_access","edit_workspace":null})";
  }
  SUBCASE("duplicate category") {
    invalid =
        R"({"preset":"full_access","edit_workspace":"allow","edit_workspace":"deny"})";
  }
  SUBCASE("empty tool rule") {
    invalid = R"({"preset":"full_access","tool_rules":{"write":{}}})";
  }
  SUBCASE("empty server rule") {
    invalid = R"({"preset":"full_access","mcp_server_rules":{"server":{}}})";
  }
  SUBCASE("preset expansion") {
    invalid = R"({"preset":"approval_required","edit_workspace":"allow"})";
  }
  SUBCASE("tool rule expands preset") {
    invalid =
        R"({"preset":"approval_required","tool_rules":{"write":"allow"}})";
  }
  SUBCASE("unknown field") {
    invalid = R"({"preset":"full_access","edit_workspce":"deny"})";
  }
  SUBCASE("unsupported preset") { invalid = R"({"preset":"read_only"})"; }
  SUBCASE("nonexistent extra root") {
    invalid = R"({"preset":"full_access","extra_roots":["missing"]})";
  }
  SUBCASE("missing path before parent component") {
    invalid = R"({"preset":"full_access","extra_roots":["missing/.."]})";
  }
  SUBCASE("conflicting server and global tool rules") {
    invalid =
        R"({"preset":"full_access","tool_rules":{"mcp__srv__write":"deny"},"mcp_server_rules":{"srv":{"tool_rules":{"write":"allow"}}}})";
  }
  SUBCASE("empty read root") {
    invalid = R"({"preset":"full_access","extra_read_roots":[""]})";
  }
  SUBCASE("nested duplicate rule") {
    invalid =
        R"({"preset":"full_access","tool_rules":{"write":"allow","write":"deny"}})";
  }
  SUBCASE("duplicate policy parameter") { invalid = {}; }
  if (invalid.empty()) {
    client.SendRequest("policy", "set_execution_policy", [](json::Writer& w) {
      w.RawField("policy", R"({"preset":"full_access"})");
      w.RawField("policy", R"({"preset":"approval_required"})");
    });
  } else {
    client.SendRequest("policy", "set_execution_policy",
                       [&](json::Writer& w) { w.RawField("policy", invalid); });
  }
  const auto rejected = ParseJson(client.WaitResponse("policy", &frames));
  CHECK(rejected.GetBool("success") == false);
  CHECK(rejected.GetString("error_code") == "invalid_argument");

  client.SendRequest("snapshot", "get_snapshot");
  const auto response = ParseJson(client.WaitResponse("snapshot", &frames));
  const auto snapshot =
      RequireField(RequireField(response, "data"), "snapshot");
  const auto policy = RequireField(snapshot, "execution_policy");
  CHECK(policy.GetString("edit_workspace").value_or("") == "ask");
  const auto pending = RequireField(snapshot, "pending_interactions");
  REQUIRE(pending.AsArray() != nullptr);
  CHECK(pending.AsArray()->size() == 1);
  if (!pending.AsArray()->empty()) {
    CHECK(pending.AsArray()->front().GetString("interaction_id") ==
          approval.GetString("interaction_id"));
    const auto decline = [](json::Writer& w) {
      w.Field("decision", "decline");
    };
    client.SendHostResponseOk(*id, decline);
    const auto next =
        ParseJson(client.WaitHostRequest("tool_approval", &frames));
    REQUIRE(next.GetString("id").has_value());
    client.SendHostResponseOk(*next.GetString("id"), decline);
  }
  if (snapshot.GetBool("turn_settled") != true) {
    (void)client.WaitPatch("run_finished", &frames);
  }
  for (const auto& frame : frames) {
    const auto event = ParseJson(frame);
    if (const auto* patch = event.Find("patch")) {
      CHECK_FALSE(patch->GetString("kind") == "execution_policy_changed");
    }
  }
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(cli.Root() + "/pending.txt", ec));
  CHECK_FALSE(std::filesystem::exists(cli.Root() + "/next.txt", ec));
  client.Close();
}

TEST_CASE("Host applies complete Execution Policy updates to pending writes") {
  IsolatedCliEnv cli;
  EventLoop loop;
  HostTestClient client{loop};
  StartPolicyHost(client, cli);
  REQUIRE(ReplacePolicy(client, R"({"preset":"approval_required"})")
              .GetBool("success") == true);
  SubmitWrites(client);
  const auto approval = ParseJson(client.WaitHostRequest("tool_approval"));
  std::string_view disposition;
  SUBCASE("allow") { disposition = "allow"; }
  SUBCASE("ask") { disposition = "ask"; }
  SUBCASE("deny") { disposition = "deny"; }
  json::Writer policy;
  policy.BeginObject();
  policy.Field("read_workspace", "allow");
  policy.Field("read_outside_workspace", "ask");
  policy.Field("edit_workspace", disposition);
  policy.Field("edit_outside_workspace", "deny");
  policy.Field("bash", "deny");
  policy.Field("mcp_read_only", "deny");
  policy.Field("mcp_mutating", "deny");
  policy.Field("other_dynamic", "deny");
  policy.EndObject();
  const auto response = ReplacePolicy(client, policy.Finish());
  REQUIRE(response.GetBool("success") == true);
  CHECK(RequireField(RequireField(response, "data"), "policy")
            .GetString("edit_workspace") == disposition);
  if (disposition == "ask") {
    client.SendHostResponseOk(
        approval.GetString("id").value_or(""),
        [](json::Writer& w) { w.Field("decision", "accept"); });
    const auto next = ParseJson(client.WaitHostRequest("tool_approval"));
    client.SendHostResponseOk(
        next.GetString("id").value_or(""),
        [](json::Writer& w) { w.Field("decision", "decline"); });
  }
  (void)client.WaitPatch("run_finished");
  CHECK(ReadFileToString(cli.Root() + "/pending.txt").value_or("") ==
        (disposition == "deny" ? "" : "first"));
  CHECK(ReadFileToString(cli.Root() + "/next.txt").value_or("") ==
        (disposition == "allow" ? "second" : ""));
  client.Close();
}

TEST_CASE(
    "Host retains denied edits after an incomplete Execution Policy update") {
  IsolatedCliEnv cli;
  EventLoop loop;
  HostTestClient client{loop};
  StartPolicyHost(client, cli);
  REQUIRE(ReplacePolicy(client,
                        R"({"preset":"full_access","edit_workspace":"deny"})")
              .GetBool("success") == true);
  CHECK(ReplacePolicy(client, R"({"bash":"deny"})").GetBool("success") ==
        false);
  SubmitWrites(client);
  (void)client.WaitPatch("run_finished");
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(cli.Root() + "/pending.txt", ec));
  CHECK_FALSE(std::filesystem::exists(cli.Root() + "/next.txt", ec));
  client.Close();
}

TEST_CASE(
    "Tool effect Host Protocol: all four effect values persist across reopen "
    "and flow to next request") {
  IsolatedCliEnv cli;
  EventLoop loop;
  WriteFile(cli.Root() + "/sample.txt", "sample-body\n");
  const std::string written_path = cli.Root() + "/created.txt";
  const std::string declined_path = cli.Root() + "/never-created.txt";
  const std::string aborted_marker = cli.Root() + "/aborted-ran.txt";

  const std::string sse_dir = cli.Root() + "/mock_sse";
  const std::string cap_dir = cli.Root() + "/mock_capture";
  const std::string sess_dir = cli.Root() + "/sessions";
  CreateDirectories(sse_dir);
  CreateDirectories(cap_dir);
  CreateDirectories(sess_dir);

  WriteFile(sse_dir + "/turn-0.sse",
            MakeToolCallSse("c_read", "read", R"({"path":"sample.txt"})"));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeToolCallSse("c_write", "write",
                            R"({"path":"created.txt","content":"hello"})"));
  WriteFile(
      sse_dir + "/turn-2.sse",
      MakeToolCallSse("c_declined", "bash",
                      R"({"command":"touch ')" + declined_path + R"('"})"));
  WriteFile(sse_dir + "/turn-3.sse", MakeTextSse("first-done"));
  WriteFile(
      sse_dir + "/turn-4.sse",
      MakeToolCallSse("c_aborted", "bash",
                      R"({"command":"trap '' TERM; touch ')" + aborted_marker +
                          R"('; echo running-now; exec sleep 60"})"));
  WriteFile(sse_dir + "/turn-5.sse", MakeTextSse("all-seen"));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_CAPTURE_DIR=" + cap_dir,
  });

  std::string session_locator;
  {
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio(
        {"--mode", "host", "--session-dir", sess_dir, "--no-mcp", "--no-hooks",
         "--provider", "mock", "--model", "mock/mock-effect"},
        env, cli.Root()));

    client.SendRequest("init", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "full");
    });
    REQUIRE(ParseJson(client.WaitResponse("init")).GetBool("success") == true);
    const auto init_snap = ParseJson(client.WaitEvent("snapshot"));
    session_locator = std::string{RequireField(init_snap, "snapshot")
                                      .GetString("session_locator")
                                      .value_or("")};
    REQUIRE_FALSE(session_locator.empty());

    client.SendRequest("pol", "set_execution_policy", [](json::Writer& w) {
      w.BeginObject("policy");
      w.Field("preset", "full_access");
      w.Field("bash", "ask");
      w.EndObject();
    });
    REQUIRE(ParseJson(client.WaitResponse("pol")).GetBool("success") == true);

    client.SendRequest("p1", "submit_prompt",
                       [](json::Writer& w) { w.Field("prompt", "step 1"); });
    REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);

    const auto tc_read = ParseJson(client.WaitPatch("tool_completed"));
    const auto read_rec =
        RequireField(RequireField(tc_read, "patch"), "record");
    CHECK(read_rec.GetString("tool_call_id") == "c_read");
    CHECK(read_rec.GetString("content") == "sample-body\n");
    CHECK(read_rec.GetString("effect") ==
          std::optional<std::string_view>{"definitely_no_effect"});

    const auto tc_write = ParseJson(client.WaitPatch("tool_completed"));
    const auto write_rec =
        RequireField(RequireField(tc_write, "patch"), "record");
    CHECK(write_rec.GetString("tool_call_id") == "c_write");
    CHECK(write_rec.GetString("effect") ==
          std::optional<std::string_view>{"took_effect"});
    CHECK(ReadFileToString(written_path).value_or("") == "hello");

    const auto hr = ParseJson(client.WaitHostRequest("tool_approval"));
    const std::string hr_id{hr.GetString("id").value_or("")};
    REQUIRE_FALSE(hr_id.empty());
    client.SendHostResponseOk(hr_id, [](json::Writer& w) {
      w.Field("decision", "decline");
      w.Field("feedback", "do not run");
    });

    const auto tc_declined = ParseJson(client.WaitPatch("tool_completed"));
    const auto declined_rec =
        RequireField(RequireField(tc_declined, "patch"), "record");
    CHECK(declined_rec.GetString("tool_call_id") == "c_declined");
    CHECK(declined_rec.GetString("effect") ==
          std::optional<std::string_view>{"not_started"});
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(declined_path, ec));

    (void)client.WaitPatch("run_finished");

    client.SendRequest("pol2", "set_execution_policy", [](json::Writer& w) {
      w.BeginObject("policy");
      w.Field("preset", "full_access");
      w.EndObject();
    });
    REQUIRE(ParseJson(client.WaitResponse("pol2")).GetBool("success") == true);

    client.SendRequest("p2", "submit_prompt",
                       [](json::Writer& w) { w.Field("prompt", "step 2"); });
    REQUIRE(ParseJson(client.WaitResponse("p2")).GetBool("success") == true);

    auto out_line = client.ReadUntil([](pike::json::View root) {
      if (root.GetString("type") != "event" ||
          root.GetString("event") != "patch") {
        return false;
      }
      const auto p = root.Find("patch");
      return p.IsObject() && p.GetString("kind") == "tool_output_delta" &&
             p.GetString("text").value_or("").contains("running-now");
    });
    REQUIRE(out_line.has_value());
    client.SendRequest("int1", "interrupt_run");
    REQUIRE(ParseJson(client.WaitResponse("int1")).GetBool("success") == true);

    const auto tc_aborted = ParseJson(client.WaitPatch("tool_completed"));
    const auto aborted_rec =
        RequireField(RequireField(tc_aborted, "patch"), "record");
    CHECK(aborted_rec.GetString("tool_call_id") == "c_aborted");
    CHECK(aborted_rec.GetString("content").value_or("").ends_with(
        "Command aborted"));
    CHECK(aborted_rec.GetString("effect") ==
          std::optional<std::string_view>{"unknown"});
    (void)client.WaitPatch("run_finished");
    CHECK(std::filesystem::exists(aborted_marker, ec));

    client.SendRequest("p3", "submit_prompt",
                       [](json::Writer& w) { w.Field("prompt", "step 3"); });
    REQUIRE(ParseJson(client.WaitResponse("p3")).GetBool("success") == true);
    (void)client.WaitPatch("run_finished");
    client.Close();
  }

  // Reopen the persisted session in a fresh `pike --mode host` process to
  // verify durable history round-trip via the public Host Protocol snapshot.
  {
    HostTestClient client2{loop};
    REQUIRE(client2.SpawnStdio(
        {"--mode", "host", "--session", session_locator, "--session-dir",
         sess_dir, "--no-mcp", "--no-hooks", "--provider", "mock", "--model",
         "mock/mock-effect"},
        env, cli.Root()));
    client2.SendRequest("init2", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "full");
    });
    REQUIRE(ParseJson(client2.WaitResponse("init2")).GetBool("success") ==
            true);
    const auto reopened_snap =
        RequireField(ParseJson(client2.WaitEvent("snapshot")), "snapshot");
    CHECK(FindToolEffectInSnapshot(reopened_snap, "c_read") ==
          std::optional<std::string>{"definitely_no_effect"});
    CHECK(FindToolEffectInSnapshot(reopened_snap, "c_write") ==
          std::optional<std::string>{"took_effect"});
    CHECK(FindToolEffectInSnapshot(reopened_snap, "c_declined") ==
          std::optional<std::string>{"not_started"});
    CHECK(FindToolEffectInSnapshot(reopened_snap, "c_aborted") ==
          std::optional<std::string>{"unknown"});
    client2.Close();
  }

  // Verify captured next model request carries all four typed effects and
  // projects unknown uncertainty explicitly for the interrupted bash call.
  const std::string cap5 =
      ReadFileToString(cap_dir + "/request-5.json").value_or("");
  REQUIRE_FALSE(cap5.empty());
  const auto req5 = ParseJson(cap5);
  const auto m_read = FindToolMessageInCapture(req5, "c_read");
  const auto m_write = FindToolMessageInCapture(req5, "c_write");
  const auto m_declined = FindToolMessageInCapture(req5, "c_declined");
  const auto m_aborted = FindToolMessageInCapture(req5, "c_aborted");
  REQUIRE(m_read.has_value());
  REQUIRE(m_write.has_value());
  REQUIRE(m_declined.has_value());
  REQUIRE(m_aborted.has_value());
  CHECK(m_read->GetString("tool_effect") ==
        std::optional<std::string_view>{"definitely_no_effect"});
  CHECK(m_read->GetString("content") == "sample-body\n");
  CHECK(m_write->GetString("tool_effect") ==
        std::optional<std::string_view>{"took_effect"});
  CHECK(m_declined->GetString("tool_effect") ==
        std::optional<std::string_view>{"not_started"});
  CHECK_FALSE(m_declined->GetString("content").value_or("").contains(
      "may have taken effect"));
  CHECK(m_aborted->GetString("tool_effect") ==
        std::optional<std::string_view>{"unknown"});
  CHECK(
      m_aborted->GetString("content").value_or("").contains("Command aborted"));
  CHECK(m_aborted->GetString("content").value_or("").contains(
      "may have taken effect"));
}

void ConfigureHttpModel(const IsolatedCliEnv& cli,
                        const std::string& base_url) {
  cli.WriteConfig(
      R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
      base_url + R"(","models":[{"id":"test-m","context_window":64000}]}}})");
}

void CapturePostBody(std::string_view request,
                     std::vector<std::string>& bodies) {
  const auto separator = request.find("\r\n\r\n");
  REQUIRE(separator != std::string_view::npos);
  bodies.emplace_back(request.substr(separator + 4U));
}

TEST_CASE(
    "Tool effect Host Protocol: interrupted and crash-missing calls project "
    "unknown outcome to real HTTP model") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string sess_dir = cli.Root() + "/sessions";
  CreateDirectories(sess_dir);
  const std::string aborted_marker = cli.Root() + "/http-aborted.txt";

  std::vector<std::string> post_bodies;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return sse::JsonResponse(R"({"data":[]})", 200);
        }
        CapturePostBody(req, post_bodies);
        const std::size_t idx = post_bodies.size() - 1U;
        if (idx == 0U) {
          return sse::SseResponse({MakeToolCallSse(
              "c_http_int", "bash",
              R"({"command":"trap '' TERM; touch ')" + aborted_marker +
                  R"('; echo http-started; exec sleep 60"})")});
        }
        if (idx == 1U) {
          return sse::SseResponse({MakeToolCallSse(
              "c_http_w", "write", R"({"path":"w.txt","content":"ok"})")});
        }
        return sse::SseResponse({MakeTextSse("done-http")});
      }};
  REQUIRE(srv.ok());
  ConfigureHttpModel(cli, srv.BaseUrl());

  std::string session_locator;
  {
    HostTestClient c1{loop};
    REQUIRE(c1.SpawnStdio(
        {"--mode", "host", "--session-dir", sess_dir, "--no-mcp", "--no-hooks",
         "--provider", "oai", "--model", "oai/test-m"},
        cli.Env(), cli.Root()));
    c1.SendRequest("init", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
    });
    REQUIRE(ParseJson(c1.WaitResponse("init")).GetBool("success") == true);
    const auto s0 = ParseJson(c1.WaitEvent("snapshot"));
    session_locator = std::string{
        RequireField(s0, "snapshot").GetString("session_locator").value_or("")};
    REQUIRE_FALSE(session_locator.empty());

    // Prompt 1: bash interrupted while running.
    c1.SendRequest("p1", "submit_prompt",
                   [](json::Writer& w) { w.Field("prompt", "run bash"); });
    REQUIRE(ParseJson(c1.WaitResponse("p1")).GetBool("success") == true);
    auto out_line = c1.ReadUntil([](pike::json::View root) {
      if (root.GetString("type") != "event" ||
          root.GetString("event") != "patch") {
        return false;
      }
      const auto p = root.Find("patch");
      return p.IsObject() && p.GetString("kind") == "tool_output_delta" &&
             p.GetString("text").value_or("").contains("http-started");
    });
    REQUIRE(out_line.has_value());
    c1.SendRequest("int1", "interrupt_run");
    REQUIRE(ParseJson(c1.WaitResponse("int1")).GetBool("success") == true);
    (void)c1.WaitPatch("run_finished");

    // Prompt 2: inspects interrupted bash in HTTP POST #1, then runs write.
    c1.SendRequest("p2", "submit_prompt",
                   [](json::Writer& w) { w.Field("prompt", "write file"); });
    REQUIRE(ParseJson(c1.WaitResponse("p2")).GetBool("success") == true);
    (void)c1.WaitPatch("run_finished");
    c1.Close();
  }

  // Real HTTP request #1 must carry both "Command aborted" and unknown-effect
  // uncertainty for the interrupted bash call.
  REQUIRE(post_bodies.size() == 3U);
  {
    const auto req1 = ParseJson(post_bodies[1]);
    const auto int_msg = FindToolMessageInCapture(req1, "c_http_int");
    REQUIRE(int_msg.has_value());
    const std::string_view content = int_msg->GetString("content").value_or("");
    CHECK(content.contains("Command aborted"));
    CHECK(content.contains("may have taken effect"));
  }

  // Simulate process death after assistant tool call commit before c_http_w's
  // tool_result line.
  const std::string whole = ReadFileToString(session_locator).value_or("");
  const std::size_t tr_pos = whole.find(R"("tool_call_id":"c_http_w")");
  REQUIRE(tr_pos != std::string::npos);
  WriteFile(session_locator, whole.substr(0, whole.rfind('\n', tr_pos) + 1U));

  {
    HostTestClient c2{loop};
    REQUIRE(c2.SpawnStdio({"--mode", "host", "--session", session_locator,
                           "--session-dir", sess_dir, "--no-mcp", "--no-hooks",
                           "--provider", "oai", "--model", "oai/test-m"},
                          cli.Env(), cli.Root()));
    c2.SendRequest("init2", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
    });
    REQUIRE(ParseJson(c2.WaitResponse("init2")).GetBool("success") == true);
    (void)c2.WaitEvent("snapshot");

    c2.SendRequest("p3", "submit_prompt",
                   [](json::Writer& w) { w.Field("prompt", "recover"); });
    REQUIRE(ParseJson(c2.WaitResponse("p3")).GetBool("success") == true);
    (void)c2.WaitPatch("run_finished");
    c2.Close();
  }

  REQUIRE(post_bodies.size() == 4U);
  const auto req_json = ParseJson(post_bodies[3]);
  const auto tool_msg = FindToolMessageInCapture(req_json, "c_http_w");
  REQUIRE(tool_msg.has_value());
  const std::string_view content = tool_msg->GetString("content").value_or("");
  CHECK(content != "No result provided");
  CHECK(content.contains("unknown"));
  CHECK(content.contains("may have taken effect"));
}

TEST_CASE("Tool effect: SIGKILL during a batch leaves both outcomes unknown") {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> requests;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return sse::JsonResponse(R"({"data":[]})", 200);
        }
        CapturePostBody(req, requests);
        if (requests.size() == 1U) {
          return sse::SseResponse({sse::ToolCallTurn({
              {.id = "write-1",
               .name = "write",
               .arguments = R"({"path":"written.txt","content":"saved"})"},
              {.id = "bash-1",
               .name = "bash",
               .arguments =
                   R"({"command":"echo ran >> marker; echo command-\"started\"; exec sleep 60"})"},
          })});
        }
        return sse::SseResponse({MakeTextSse("recovered")});
      }};
  REQUIRE(server.ok());
  ConfigureHttpModel(cli, server.BaseUrl());
  const auto env = cli.Env({"PIKE_SESSION_DIR=" + cli.Root() + "/sessions"});
  auto pike = PtyProcess::Spawn({"--mode", "json", "--session-id", "crash",
                                 "--no-mcp", "--no-hooks", "run"},
                                env, cli.Root());
  REQUIRE(pike.has_value());
  // Match the command output without matching the serialized arguments.
  REQUIRE(pike->WaitForOnLoop(loop, "command-started", EventLoop::Now() + 10s));
  const std::string written = cli.Root() + "/written.txt";
  const std::string marker = cli.Root() + "/marker";
  REQUIRE(ReadFileOrEmpty(written) == "saved");
  REQUIRE(ReadFileOrEmpty(marker) == "ran\n");
  REQUIRE(pike->Signal(SIGKILL));
  REQUIRE(pike->WaitExit(5000));
  // A repeated write would overwrite this change, and a repeated command
  // would append a second line to the marker.
  WriteFile(written, "changed after crash");

  const auto resumed = RunPikeOnLoop(
      loop,
      {"-p", "--session-id", "crash", "--no-mcp", "--no-hooks", "recover"}, env,
      cli.Root());
  REQUIRE(resumed.exit_code == 0);
  REQUIRE(requests.size() == 2U);
  const auto request = ParseJson(requests.back());
  const auto& messages = RequireArray(request, "messages");
  CHECK(std::ranges::count_if(messages, [](const auto& message) {
          return message.GetString("role") == "tool";
        }) == 2);
  for (const std::string_view id : {"write-1", "bash-1"}) {
    CAPTURE(id);
    const auto result = FindToolMessageInCapture(request, id);
    REQUIRE(result.has_value());
    const auto content = result->GetString("content").value_or("");
    CAPTURE(content);
    CHECK(content.contains("unknown"));
    CHECK(content.contains("may have taken effect"));
  }
  CHECK(ReadFileOrEmpty(written) == "changed after crash");
  CHECK(ReadFileOrEmpty(marker) == "ran\n");
}

}  // namespace tool_effect_host_test
