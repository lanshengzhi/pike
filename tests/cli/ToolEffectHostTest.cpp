#include "HostClient.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/support/Json.hpp"

#include <chrono>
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

std::optional<pike::json::Value> FindToolRecordInJsonl(
    std::string_view jsonl, std::string_view call_id) {
  std::size_t pos = 0;
  while (pos < jsonl.size()) {
    const std::size_t nl = jsonl.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? jsonl.substr(pos)
                                      : jsonl.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? jsonl.size() : nl + 1U;
    if (line.empty()) continue;
    auto parsed = pike::json::Parse(line);
    if (!parsed.has_value()) continue;
    if (parsed->GetString("type") == "tool_result" &&
        parsed->GetString("tool_call_id") == call_id) {
      return std::move(*parsed);
    }
  }
  return std::nullopt;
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

TEST_CASE(
    "Tool effect Host Protocol: all four effect values flow through history, "
    "Host Protocol, and next request") {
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

  // Turn 0: read (definitely_no_effect)
  WriteFile(sse_dir + "/turn-0.sse",
            MakeToolCallSse("c_read", "read", R"({"path":"sample.txt"})"));
  // Turn 1: write (took_effect)
  WriteFile(sse_dir + "/turn-1.sse",
            MakeToolCallSse("c_write", "write",
                            R"({"path":"created.txt","content":"hello"})"));
  // Turn 2: bash declined at tool approval (not_started)
  WriteFile(
      sse_dir + "/turn-2.sse",
      MakeToolCallSse("c_declined", "bash",
                      R"({"command":"touch ')" + declined_path + R"('"})"));
  // Turn 3: text end of prompt 1
  WriteFile(sse_dir + "/turn-3.sse", MakeTextSse("first-done"));
  // Turn 4: bash interrupted while running (unknown)
  WriteFile(
      sse_dir + "/turn-4.sse",
      MakeToolCallSse("c_aborted", "bash",
                      R"({"command":"trap '' TERM; touch ')" + aborted_marker +
                          R"('; echo running-now; exec sleep 60"})"));
  // Turn 5: next prompt sees all four tool results in its InferenceRequest
  WriteFile(sse_dir + "/turn-5.sse", MakeTextSse("all-seen"));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_CAPTURE_DIR=" + cap_dir,
  });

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
  const std::string session_locator{RequireField(init_snap, "snapshot")
                                        .GetString("session_locator")
                                        .value_or("")};
  REQUIRE_FALSE(session_locator.empty());

  // Require approval only for bash so read/write proceed and c_declined asks.
  client.SendRequest("pol", "set_execution_policy", [](json::Writer& w) {
    w.BeginObject("policy");
    w.Field("preset", "full_access");
    w.Field("bash", "ask");
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("pol")).GetBool("success") == true);

  // Prompt 1: read -> write -> declined bash -> text
  client.SendRequest("p1", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "step 1"); });
  REQUIRE(ParseJson(client.WaitResponse("p1")).GetBool("success") == true);

  const auto tc_read = ParseJson(client.WaitPatch("tool_completed"));
  const auto read_rec = RequireField(RequireField(tc_read, "patch"), "record");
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

  // Allow bash for Prompt 2 so the command starts running, then interrupt it.
  client.SendRequest("pol2", "set_execution_policy", [](json::Writer& w) {
    w.BeginObject("policy");
    w.Field("preset", "full_access");
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("pol2")).GetBool("success") == true);

  client.SendRequest("p2", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "step 2"); });
  REQUIRE(ParseJson(client.WaitResponse("p2")).GetBool("success") == true);

  // Wait until the command actually started and emitted output.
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

  // Prompt 3: observe all four tool results in the next InferenceRequest.
  client.SendRequest("p3", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "step 3"); });
  REQUIRE(ParseJson(client.WaitResponse("p3")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  // Verify Host Protocol get_snapshot records carry all four effects.
  client.SendRequest("snap", "get_snapshot");
  const auto snap_resp = ParseJson(client.WaitResponse("snap"));
  REQUIRE(snap_resp.GetBool("success") == true);
  const auto snap_obj =
      RequireField(RequireField(snap_resp, "data"), "snapshot");
  CHECK(FindToolEffectInSnapshot(snap_obj, "c_read") ==
        std::optional<std::string>{"definitely_no_effect"});
  CHECK(FindToolEffectInSnapshot(snap_obj, "c_write") ==
        std::optional<std::string>{"took_effect"});
  CHECK(FindToolEffectInSnapshot(snap_obj, "c_declined") ==
        std::optional<std::string>{"not_started"});
  CHECK(FindToolEffectInSnapshot(snap_obj, "c_aborted") ==
        std::optional<std::string>{"unknown"});

  client.Close();

  // Verify persisted Session JSONL on disk carries all four effects.
  const std::string jsonl = ReadFileToString(session_locator).value_or("");
  REQUIRE_FALSE(jsonl.empty());
  const auto j_read = FindToolRecordInJsonl(jsonl, "c_read");
  const auto j_write = FindToolRecordInJsonl(jsonl, "c_write");
  const auto j_declined = FindToolRecordInJsonl(jsonl, "c_declined");
  const auto j_aborted = FindToolRecordInJsonl(jsonl, "c_aborted");
  REQUIRE(j_read.has_value());
  REQUIRE(j_write.has_value());
  REQUIRE(j_declined.has_value());
  REQUIRE(j_aborted.has_value());
  CHECK(j_read->GetString("effect") ==
        std::optional<std::string_view>{"definitely_no_effect"});
  CHECK(j_write->GetString("effect") ==
        std::optional<std::string_view>{"took_effect"});
  CHECK(j_declined->GetString("effect") ==
        std::optional<std::string_view>{"not_started"});
  CHECK(j_aborted->GetString("effect") ==
        std::optional<std::string_view>{"unknown"});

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

TEST_CASE(
    "Tool effect Host Protocol: reopened crash-missing tool result projects "
    "unknown outcome to real HTTP model") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string sess_dir = cli.Root() + "/sessions";
  CreateDirectories(sess_dir);
  WriteFile(cli.Root() + "/a.txt", "hello-http\n");

  std::vector<std::string> post_bodies;
  std::size_t post_count = 0;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return sse::JsonResponse(R"({"data":[]})", 200);
        }
        if (const std::size_t sep = req.find("\r\n\r\n");
            sep != std::string_view::npos) {
          post_bodies.emplace_back(req.substr(sep + 4U));
        }
        const std::size_t idx = post_count++;
        if (idx == 0U) {
          return sse::SseResponse({MakeToolCallSse(
              "c_http_w", "write", R"({"path":"w.txt","content":"ok"})")});
        }
        return sse::SseResponse({MakeTextSse("done-http")});
      }};
  REQUIRE(srv.ok());
  cli.WriteConfig(
      R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"test-m","context_window":64000}]}}})");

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

    c1.SendRequest("p1", "submit_prompt",
                   [](json::Writer& w) { w.Field("prompt", "write file"); });
    REQUIRE(ParseJson(c1.WaitResponse("p1")).GetBool("success") == true);
    (void)c1.WaitPatch("run_finished");
    c1.Close();
  }

  // Simulate process death after assistant tool call commit before tool_result.
  const std::string whole = ReadFileToString(session_locator).value_or("");
  const std::size_t tr_pos = whole.find(R"("type":"tool_result")");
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

    c2.SendRequest("p2", "submit_prompt",
                   [](json::Writer& w) { w.Field("prompt", "recover"); });
    REQUIRE(ParseJson(c2.WaitResponse("p2")).GetBool("success") == true);
    (void)c2.WaitPatch("run_finished");
    c2.Close();
  }

  REQUIRE(post_bodies.size() == 3U);
  const auto req_json = ParseJson(post_bodies[2]);
  const auto tool_msg = FindToolMessageInCapture(req_json, "c_http_w");
  REQUIRE(tool_msg.has_value());
  const std::string_view content = tool_msg->GetString("content").value_or("");
  CHECK(content != "No result provided");
  CHECK(content.contains("unknown"));
  CHECK(content.contains("may have taken effect"));
}

}  // namespace tool_effect_host_test
