#include "HostClient.hpp"
#include "McpHttpFixtures.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;
using namespace pike::test::sse;

struct GoldenNormalizer {
  std::vector<std::pair<std::string, std::string>> path_replacements{};
  std::unordered_map<std::string, std::string> id_map{};
  std::size_t next_sid{0};
  std::size_t next_turn{0};
  std::size_t next_rec{0};

  std::string MapId(std::string_view raw, std::string_view prefix,
                    std::size_t& counter) {
    if (raw.empty()) return {};
    const std::string key{raw};
    if (const auto it = id_map.find(key); it != id_map.end()) {
      return it->second;
    }
    std::string mapped = std::string{prefix} + "_" + std::to_string(++counter);
    id_map.emplace(key, mapped);
    return mapped;
  }

  static bool LooksLikeHexRecordId(std::string_view s) noexcept {
    if (s.size() != 8U) return false;
    for (const char c : s) {
      const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      if (!hex) return false;
    }
    return true;
  }

  static bool LooksLikeUuid(std::string_view s) noexcept {
    return s.size() == 36U && s[8] == '-' && s[13] == '-' && s[18] == '-' &&
           s[23] == '-';
  }

  std::string ScrubString(std::string_view in) const {
    std::string out{in};
    for (const auto& [from, to] : path_replacements) {
      if (from.empty()) continue;
      std::size_t pos = 0;
      while ((pos = out.find(from, pos)) != std::string::npos) {
        out.replace(pos, from.size(), to);
        pos += to.size();
      }
    }
    // Scrub embedded volatile numeric fields inside serialized details_json
    // strings (wall_time_ms, file_identity dev/ino/mtime_ns).
    for (const std::string_view num_key :
         {std::string_view{R"("wall_time_ms":)"}, std::string_view{R"("dev":)"},
          std::string_view{R"("ino":)"}, std::string_view{R"("mtime_ns":)"}}) {
      std::size_t pos = 0;
      while ((pos = out.find(num_key, pos)) != std::string::npos) {
        const std::size_t d_start = pos + num_key.size();
        std::size_t d_end = d_start;
        while (d_end < out.size() && out[d_end] >= '0' && out[d_end] <= '9') {
          ++d_end;
        }
        if (d_end > d_start) {
          out.replace(d_start, d_end - d_start, "0");
        }
        pos = d_start + 1U;
      }
    }
    // Scrub loopback ports in URLs like http://127.0.0.1:41234
    const std::string_view lh = "127.0.0.1:";
    std::size_t pos = 0;
    while ((pos = out.find(lh, pos)) != std::string::npos) {
      const std::size_t p_start = pos + lh.size();
      std::size_t p_end = p_start;
      while (p_end < out.size() && out[p_end] >= '0' && out[p_end] <= '9') {
        ++p_end;
      }
      if (p_end > p_start) {
        out.replace(p_start, p_end - p_start, "<PORT>");
        pos = p_start + 6U;
      } else {
        pos = p_start;
      }
    }
    return out;
  }

  void WriteNormalizedValue(pike::json::Writer& w, pike::json::View val,
                            std::string_view key_hint = {}) {
    if (val.IsNull()) {
      w.Elem(nullptr);
      return;
    }
    if (val.IsBool()) {
      w.Elem(*val.AsBool());
      return;
    }
    if (val.IsInt()) {
      if (key_hint == "timestamp_ms" || key_hint == "wall_time_ms" ||
          key_hint == "started_ms" || key_hint == "uptime_ms" ||
          key_hint == "pid" || key_hint == "requests_handled") {
        w.Elem(std::int64_t{0});
      } else {
        w.Elem(*val.AsInt64());
      }
      return;
    }
    if (val.IsUint()) {
      if (key_hint == "timestamp_ms" || key_hint == "wall_time_ms" ||
          key_hint == "started_ms" || key_hint == "uptime_ms" ||
          key_hint == "pid" || key_hint == "requests_handled") {
        w.Elem(std::uint64_t{0});
      } else {
        w.Elem(*val.AsUint64());
      }
      return;
    }
    if (val.IsNumber()) {
      w.Elem(*val.AsDouble());
      return;
    }
    if (val.IsString()) {
      const std::string_view s = *val.AsString();
      if (key_hint == "timestamp" || key_hint == "session_timestamp" ||
          key_hint == "updated_at" || key_hint == "prompt_cache_expires_at") {
        w.Elem(s.empty() ? std::string_view{}
                         : std::string_view{"<TIMESTAMP>"});
        return;
      }
      if (key_hint == "session_id" && !s.empty()) {
        w.Elem(MapId(s, "sid", next_sid));
        return;
      }
      if ((key_hint == "turn_id" || key_hint == "last_turn_id" ||
           key_hint == "up_to_turn_id" ||
           key_hint == "retained_turn_ids_elem") &&
          !s.empty()) {
        w.Elem(MapId(s, "turn", next_turn));
        return;
      }
      if ((key_hint == "record_id" || key_hint == "parent_id" ||
           key_hint == "active_cursor" || key_hint == "target_id" ||
           key_hint == "first_kept_record_id" || key_hint == "up_to_entry_id" ||
           key_hint == "lineage_elem" || key_hint == "id") &&
          LooksLikeHexRecordId(s)) {
        w.Elem(MapId(s, "rec", next_rec));
        return;
      }
      if (key_hint == "id" && LooksLikeUuid(s)) {
        w.Elem(MapId(s, "turn", next_turn));
        return;
      }
      w.Elem(ScrubString(s));
      return;
    }
    if (val.IsArray()) {
      w.BeginArray();
      std::string elem_hint;
      if (key_hint == "lineage") elem_hint = "lineage_elem";
      if (key_hint == "retained_turn_ids") elem_hint = "retained_turn_ids_elem";
      for (auto it = val.ArrayIter(); it.Next();) {
        WriteNormalizedValue(w, it.Value(), elem_hint);
      }
      w.EndArray();
      return;
    }
    if (val.IsObject()) {
      w.BeginObject();
      for (auto it = val.ObjectIter(); it.Next();) {
        const std::string_view k = it.Key();
        w.Key(k);
        WriteNormalizedValue(w, it.Value(), k);
      }
      w.EndObject();
    }
  }

  std::string NormalizeJsonObject(std::string_view raw_json) {
    AssertJsonLineSnakeCase(raw_json);
    const auto doc = pike::json::ParseDoc(raw_json);
    REQUIRE(doc.has_value());
    pike::json::Writer w;
    WriteNormalizedValue(w, doc->Root());
    std::string out = w.Finish();
    out.push_back('\n');
    return out;
  }

  std::string NormalizeTranscript(
      const std::vector<RecordedHostFrame>& frames) {
    std::string out;
    for (const auto& f : frames) {
      if (f.dir == "s2c") {
        AssertJsonLineSnakeCase(f.line);
      }
      const auto doc = pike::json::ParseDoc(f.line);
      REQUIRE(doc.has_value());
      pike::json::Writer w;
      w.BeginObject();
      w.Field("dir", f.dir);
      w.Key("frame");
      WriteNormalizedValue(w, doc->Root());
      w.EndObject();
      out += w.Finish();
      out.push_back('\n');
    }
    return out;
  }
};

void VerifyOrUpdateGolden(std::string_view filename,
                          const std::string& actual_jsonl) {
  const std::filesystem::path fixture_path =
      std::filesystem::path{TestFixtureDir()} / "host_protocol" / filename;
  const char* update_env = std::getenv("PIKE_UPDATE_GOLDEN");
  if (update_env != nullptr && std::string_view{update_env} == "1") {
    std::error_code ec;
    (void)std::filesystem::create_directories(fixture_path.parent_path(), ec);
    WriteFile(fixture_path.string(), actual_jsonl);
    return;
  }
  CAPTURE(fixture_path.string());
  REQUIRE(std::filesystem::exists(fixture_path));
  const std::string expected = ReadFile(fixture_path.string());
  CHECK(actual_jsonl == expected);
}

std::string MakeGoldenMockToolCallSse(std::string_view id,
                                      std::string_view name,
                                      std::string_view args_json) {
  auto esc = [](std::string_view s) {
    pike::json::Writer w;
    w.Elem(s);
    return w.Finish();
  };
  std::string out;
  out +=
      R"(data: {"id":"g1","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":)" +
      esc(id) + R"(,"type":"function","function":{"name":)" + esc(name) +
      R"(,"arguments":)" + esc(args_json) +
      R"(}}]},"finish_reason":null}]})"
      "\n\n";
  out +=
      R"(data: {"id":"g1","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":60,"completion_tokens":20,"total_tokens":80}})"
      "\n\n";
  out += "data: [DONE]\n\n";
  return out;
}

std::string MakeGoldenMockChunkedToolCallSse(std::string_view id,
                                             std::string_view name,
                                             std::string_view args_chunk1,
                                             std::string_view args_chunk2) {
  auto esc = [](std::string_view s) {
    pike::json::Writer w;
    w.Elem(s);
    return w.Finish();
  };
  std::string out;
  out +=
      R"(data: {"id":"g1","choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":)" +
      esc(id) + R"(,"type":"function","function":{"name":)" + esc(name) +
      R"(,"arguments":)" + esc(args_chunk1) +
      R"(}}]},"finish_reason":null}]})"
      "\n\n";
  if (!args_chunk2.empty()) {
    out +=
        R"(data: {"id":"g1","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":)" +
        esc(args_chunk2) +
        R"(}}]},"finish_reason":null}]})"
        "\n\n";
  }
  out +=
      R"(data: {"id":"g1","choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":60,"completion_tokens":20,"total_tokens":80}})"
      "\n\n";
  out += "data: [DONE]\n\n";
  return out;
}

void AssertHasAllM2Capabilities(const json::Value& caps_arr) {
  const auto* arr = caps_arr.AsArray();
  REQUIRE(arr != nullptr);
  auto has = [&](std::string_view want) {
    for (const auto& elem : *arr) {
      if (const auto s = elem.AsString(); s && *s == want) return true;
    }
    return false;
  };
  CHECK(has("plan_mode"));
  CHECK(has("structured_questions"));
  CHECK(has("branch_rollback"));
  CHECK(has("fork_session"));
  CHECK(has("context_handoff"));
  CHECK_FALSE(has("concurrent_fork"));
}

std::string MakeGoldenMockTextSse(std::string_view text) {
  pike::json::Writer w;
  w.Elem(text);
  return R"(data: {"id":"g2","choices":[{"index":0,"delta":{"role":"assistant","content":)" +
         w.Finish() +
         R"(},"finish_reason":"stop"}],"usage":{"prompt_tokens":75,"completion_tokens":15,"total_tokens":90}})"
         "\n\ndata: [DONE]\n\n";
}

void WaitForMcpReady(HostTestClient& client, std::string_view server_name) {
  const auto matched = client.ReadUntil([server_name](pike::json::View root) {
    if (root.GetString("type") != "event" ||
        root.GetString("event") != "patch") {
      return false;
    }
    const auto p = root.Find("patch");
    if (!p.IsObject() || p.GetString("kind") != "mcp_state_updated") {
      return false;
    }
    const auto srvs = p.Find("servers");
    if (!srvs.IsArray()) return false;
    for (auto it = srvs.ArrayIter(); it.Next();) {
      if (it.Value().GetString("name") == server_name &&
          it.Value().GetString("status") == "ready") {
        return true;
      }
    }
    return false;
  });
  REQUIRE(matched.has_value());
}

}  // namespace

TEST_CASE(
    "Host Protocol Golden: 01 handshake, ToolCallDelta, and cache_write_1h") {
  IsolatedCliEnv cli;
  EventLoop loop;
  WriteFile(cli.Root() + "/sample.txt", "golden-sample-line\n");

  int call_num = 0;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        ++call_num;
        if (call_num == 1) {
          return StreamBuilder{}
              .Event(
                  "message_start",
                  R"({"type":"message_start","message":{"id":"msg_g1","type":"message","role":"assistant","content":[],"model":"claude-golden","usage":{"input_tokens":300,"cache_creation_input_tokens":1200,"cache_read_input_tokens":100,"cache_creation":{"ephemeral_5m_input_tokens":200,"ephemeral_1h_input_tokens":1000},"output_tokens":1}}})")
              .Event(
                  "content_block_start",
                  R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})")
              .Event(
                  "content_block_delta",
                  R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Checking sample.txt first."}})")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .Event(
                  "content_block_start",
                  R"({"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"tu_read_1","name":"read","input":{}}})")
              .Event(
                  "content_block_delta",
                  R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"path\":\"sam"}})")
              .Event(
                  "content_block_delta",
                  R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"ple.txt\"}"}})")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":1})")
              .Event(
                  "message_delta",
                  R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":32}})")
              .AnthropicMessageStop()
              .Response();
        }
        return StreamBuilder{}
            .Event(
                "message_start",
                R"({"type":"message_start","message":{"id":"msg_g2","type":"message","role":"assistant","content":[],"model":"claude-golden","usage":{"input_tokens":50,"cache_creation_input_tokens":0,"cache_read_input_tokens":1500,"output_tokens":1}}})")
            .AnthropicText(0, "Contents: golden-sample-line")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .Event(
                "message_delta",
                R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":14}})")
            .AnthropicMessageStop()
            .Response();
      }};
  REQUIRE(srv.ok());
  cli.WriteConfig(
      R"({"default_model":"anth/claude-golden","providers":{"anth":{"protocol":"anthropic_messages","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"claude-golden","context_window":200000,"reasoning_levels":["low","medium","high"],"pricing":{"input_per_million":3.0,"output_per_million":15.0,"cache_read_per_million":0.3,"cache_write_per_million":3.75,"cache_write_1h_per_million":6.0}}]}}})");

  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--tools", "read",
       "--provider", "anth", "--model", "anth/claude-golden"},
      cli.Env(), cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  REQUIRE(ParseJson(client.WaitResponse("init-1")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  client.SendRequest("cp-1", "set_cache_policy", [](json::Writer& w) {
    w.Field("cache_retention", "long");
    w.Field("prompt_cache_scope", "session");
  });
  REQUIRE(ParseJson(client.WaitResponse("cp-1")).GetBool("success") == true);
  (void)client.WaitPatch("session_settings_changed");

  client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Read sample.txt");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");
  client.Close();

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden("01_handshake_and_turn_streaming.jsonl",
                       norm.NormalizeTranscript(client.Transcript()));
}

TEST_CASE(
    "Host Protocol Golden: 02 tool_approval, decline, cancel, and "
    "mcp_elicitation") {
  IsolatedCliEnv cli;
  EventLoop loop;
  CreateDirectories(cli.Root() + "/.pike");
  WriteFile(cli.Root() + "/.pike/mcp.json",
            R"({"mcp_servers":{"elicit_srv":{"command":")" +
                std::string{FakeMcpServerBin()} +
                R"(","args":["elicitation"],"exposure":"direct"}}})");

  const std::string sse_dir = cli.Root() + "/golden_02_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeGoldenMockToolCallSse("c_b1", "bash",
                                      R"({"command":"printf 'approved-ok'"})"));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeGoldenMockToolCallSse(
                "c_b2", "bash", R"({"command":"printf 'declined-cmd'"})"));
  WriteFile(
      sse_dir + "/turn-2.sse",
      MakeGoldenMockToolCallSse("c_el1", "mcp__elicit_srv__protected_action",
                                R"({"action":"deploy"})"));
  WriteFile(sse_dir + "/turn-3.sse",
            MakeGoldenMockTextSse("All interactions handled cleanly."));
  WriteFile(sse_dir + "/turn-4.sse",
            MakeGoldenMockToolCallSse("c_b3", "bash",
                                      R"({"command":"printf 'cancel-me'"})"));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
      "\"context_window\":128000}]",
  });
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--approve", "--tools", "bash",
       "--provider", "mock", "--model", "mock/mock-golden"},
      env, cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init-1")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");
  WaitForMcpReady(client, "elicit_srv");

  client.SendRequest("ep-1", "set_execution_policy", [](json::Writer& w) {
    w.BeginObject("policy");
    w.Field("preset", "approval_required");
    w.Field("mcp_mutating", "allow");
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("ep-1")).GetBool("success") == true);
  (void)client.WaitPatch("execution_policy_changed");

  client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Run approved bash, declined bash, and elicitation.");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);

  // 1. Accept first bash tool_approval.
  const auto hr1 = ParseJson(client.WaitHostRequest("tool_approval"));
  client.SendHostResponseOk(
      hr1.GetString("id").value_or(""),
      [](json::Writer& w) { w.Field("decision", "accept"); });

  // 2. Decline second bash tool_approval with feedback via resolve_interaction.
  const auto hr2 = ParseJson(client.WaitHostRequest("tool_approval"));
  client.SendRequest("res-2", "resolve_interaction", [&](json::Writer& w) {
    w.Field("interaction_id", hr2.GetString("interaction_id").value_or(""));
    w.Field("kind", "tool_approval");
    w.Field("decision", "decline");
    w.Field("feedback", "skip destructive step");
  });
  REQUIRE(ParseJson(client.WaitResponse("res-2")).GetBool("success") == true);

  // 3. Accept mcp_elicitation via host_response.
  const auto hr3 = ParseJson(client.WaitHostRequest("mcp_elicitation"));
  client.SendHostResponseOk(hr3.GetString("id").value_or(""),
                            [](json::Writer& w) {
                              w.Field("action", "accept");
                              w.Field("content_json", R"({"confirm":true})");
                            });
  (void)client.WaitPatch("run_finished");

  // 4. Interrupt pending tool_approval -> interaction_cancelled + aborted.
  client.SendRequest("p-2", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Trigger approval then cancel.");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-2")).GetBool("success") == true);
  (void)client.WaitHostRequest("tool_approval");
  client.SendRequest("int-1", "interrupt_run", [](json::Writer& w) {
    w.Field("clear_user_queue", true);
  });
  REQUIRE(ParseJson(client.WaitResponse("int-1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");
  client.Close();

  GoldenNormalizer norm{
      .path_replacements =
          {
              {cli.Root(), "<WORKSPACE>"},
              {std::string{FakeMcpServerBin()}, "<FAKE_MCP_BIN>"},
          },
  };
  VerifyOrUpdateGolden("02_approvals_and_elicitation.jsonl",
                       norm.NormalizeTranscript(client.Transcript()));
}

TEST_CASE(
    "Host Protocol Golden: 03 steering, interrupt, prompt_dropped, and "
    "resume_run") {
  IsolatedCliEnv cli;
  EventLoop loop;
  bool answered_steer = false;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) return JsonResponse(R"({"data":[]})", 200);
        if (req.find("drop-pre-commit") != std::string_view::npos) {
          return StreamBuilder{}
              .AnthropicMessageStart(10)
              .AnthropicText(0, "late")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 2)
              .AnthropicMessageStop()
              .Response({1500, 0, 0, 0, 0});
        }
        if (req.find("run-steerable") != std::string_view::npos &&
            req.find("STEER_DIRECTIVE") == std::string_view::npos) {
          return StreamBuilder{}
              .AnthropicMessageStart(12)
              .Event(
                  "content_block_start",
                  R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"tu_st_1","name":"bash","input":{}}})")
              .Event(
                  "content_block_delta",
                  R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"command\":\"sleep 0.25 && printf 'tool-ok'\"}"}})")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("tool_use", 8)
              .AnthropicMessageStop()
              .Response();
        }
        if (!answered_steer &&
            req.find("STEER_DIRECTIVE") != std::string_view::npos) {
          answered_steer = true;
          return StreamBuilder{}
              .AnthropicMessageStart(15)
              .AnthropicText(0, "Applied steering directive.")
              .Event("content_block_stop",
                     R"({"type":"content_block_stop","index":0})")
              .AnthropicMessageDelta("end_turn", 6)
              .AnthropicMessageStop()
              .Response();
        }
        return StreamBuilder{}
            .AnthropicMessageStart(18)
            .AnthropicText(0, "Resumed from active cursor.")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .AnthropicMessageDelta("end_turn", 7)
            .AnthropicMessageStop()
            .Response();
      }};
  REQUIRE(srv.ok());
  cli.WriteConfig(
      R"({"default_model":"anth/claude-golden","providers":{"anth":{"protocol":"anthropic_messages","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"claude-golden","context_window":200000}]}}})");

  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--tools", "bash",
       "--provider", "anth", "--model", "anth/claude-golden"},
      cli.Env(), cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
  });
  REQUIRE(ParseJson(client.WaitResponse("init-1")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  // 1. Pre-commit interrupt -> prompt_dropped: true +
  // has_turn_on_active_branch: false.
  client.SendRequest("p-drop", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "drop-pre-commit");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-drop")).GetBool("success") == true);
  const auto adm = ParseJson(client.WaitPatch("prompt_admitted"));
  const std::string dropped_tid{
      JsonPath(adm, "patch").GetString("turn_id").value_or("")};
  client.SendRequest("int-drop", "interrupt_run", [](json::Writer& w) {
    w.Field("clear_user_queue", true);
  });
  REQUIRE(ParseJson(client.WaitResponse("int-drop")).GetBool("success") ==
          true);
  (void)client.WaitPatch("run_finished");
  client.SendRequest("ht-drop", "has_turn_on_active_branch",
                     [&](json::Writer& w) { w.Field("turn_id", dropped_tid); });
  REQUIRE(ParseJson(client.WaitResponse("ht-drop")).GetBool("success") == true);

  // 2. Active steer_prompt mid-tool-execution.
  client.SendRequest("p-steer", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "run-steerable");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-steer")).GetBool("success") == true);
  (void)client.WaitPatch("tool_started");
  client.SendRequest("st-1", "steer_prompt", [](json::Writer& w) {
    w.Field("prompt", "STEER_DIRECTIVE");
  });
  REQUIRE(ParseJson(client.WaitResponse("st-1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  // 3. Native resume_run.
  client.SendRequest("res-1", "resume_run");
  REQUIRE(ParseJson(client.WaitResponse("res-1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");
  client.Close();

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden("03_steering_interrupt_and_resume.jsonl",
                       norm.NormalizeTranscript(client.Transcript()));
}

TEST_CASE(
    "Host Protocol Golden: 04 daemon_attach metadata_only and MCP 401 "
    "refresh") {
  IsolatedCliEnv cli;
  EventLoop loop;
  pike::testing::FakeMcpHttpServer mcp_srv{loop};
  REQUIRE(mcp_srv.ok());
  mcp_srv.RequireBearer("golden-refreshed-tok", 401);
  const std::string mcp_url = mcp_srv.McpUrl();

  const std::string sse_dir = cli.Root() + "/golden_04_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeGoldenMockToolCallSse("c_mcp_g1", "mcp__ephem__echo",
                                      R"({"text":"golden-mcp-ok"})"));
  WriteFile(
      sse_dir + "/turn-1.sse",
      MakeGoldenMockTextSse("Ephemeral MCP succeeded after 401 refresh."));

  const std::string sock = cli.Root() + "/golden-daemon.sock";
  ProcDriver daemon_procs{loop};
  ProcDriver::SpawnConfig dcfg{};
  dcfg.working_directory = cli.Root();
  dcfg.retain_output = false;
  dcfg.termination_grace = 200ms;
  for (const std::string& kv : cli.Env({
           "PIKE_MOCK_SSE_DIR=" + sse_dir,
           "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
           "\"context_window\":128000}]",
       })) {
    if (const auto eq = kv.find('='); eq != std::string::npos) {
      dcfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
  }
  bool daemon_exited = false;
  auto spawned = daemon_procs.Spawn(
      {ResolveHostTestPikeBin(), "daemon", "start", "--socket", sock,
       "--max-sessions", "2"},
      std::move(dcfg), [](ProcDriver::Stream, std::string_view) {},
      [&](OpId, const ProcDriver::Outcome&) { daemon_exited = true; });
  REQUIRE(spawned.has_value());
  const OpId daemon_op = *spawned;

  // Wait for daemon ready.
  const auto deadline = EventLoop::Now() + 10s;
  bool ready = false;
  while (EventLoop::Now() < deadline && !ready) {
    HostTestClient probe{loop};
    if (probe.ConnectUnix(sock)) {
      probe.SendLine(R"({"id":"p","type":"daemon_ping"})", false);
      if (auto l = probe.ReadNextLine(300ms);
          l.has_value() && l->find("\"success\":true") != std::string::npos) {
        ready = true;
        break;
      }
    }
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 25ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, deadline);
  }
  REQUIRE(ready);

  HostTestClient client{loop};
  REQUIRE(client.ConnectUnix(sock));
  client.SendRequest("att-1", "daemon_attach", [&](json::Writer& w) {
    w.Field("key", "golden-ephem");
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "metadata_only");
    w.BeginObject("session_spec");
    w.Field("session_mode", "in_memory");
    w.Field("cwd", cli.Root());
    w.Field("provider", "mock");
    w.Field("model", "mock/mock-golden");
    w.Field("no_builtin_tools", true);
    w.Field("mcp_mode", "explicit_only");
    w.BeginArray("explicit_mcp_servers");
    w.BeginObject();
    w.Field("name", "ephem");
    w.Field("transport", "http");
    w.Field("url", mcp_url);
    w.Field("exposure", "direct");
    w.BeginObject("headers");
    w.Field("Authorization", "Bearer golden-expired-tok");
    w.EndObject();
    w.EndObject();
    w.EndArray();
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("att-1")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  const auto hr = ParseJson(client.WaitHostRequest("mcp_auth_refresh"));
  client.SendHostResponseOk(
      hr.GetString("id").value_or(""), [](json::Writer& w) {
        w.Field("refreshed", true);
        w.BeginObject("headers");
        w.Field("Authorization", "Bearer golden-refreshed-tok");
        w.EndObject();
      });
  WaitForMcpReady(client, "ephem");

  client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Invoke ephem echo");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  mcp_srv.RequireBearer("golden-rotated-tok", 401);
  client.SendRequest("rec-1", "reconcile_mcp_servers", [&](json::Writer& w) {
    w.BeginArray("operations");
    w.BeginObject();
    w.Field("op", "upsert");
    w.BeginObject("server");
    w.Field("name", "ephem");
    w.Field("transport", "http");
    w.Field("url", mcp_url);
    w.Field("exposure", "direct");
    w.BeginObject("headers");
    w.Field("Authorization", "Bearer golden-rotated-tok");
    w.EndObject();
    w.EndObject();
    w.EndObject();
    w.EndArray();
  });
  REQUIRE(ParseJson(client.WaitResponse("rec-1")).GetBool("success") == true);
  client.Close();

  // Cleanly stop the daemon.
  {
    HostTestClient ctl{loop};
    if (ctl.ConnectUnix(sock)) {
      ctl.SendLine(R"({"id":"sd","type":"daemon_shutdown"})", false);
      (void)ctl.ReadNextLine(1s);
    }
  }
  const auto stop_dl = EventLoop::Now() + 3s;
  while (!daemon_exited && EventLoop::Now() < stop_dl) {
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 20ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, stop_dl);
  }
  if (!daemon_exited) (void)daemon_procs.Cancel(daemon_op);

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden("04_mcp_auth_refresh.jsonl",
                       norm.NormalizeTranscript(client.Transcript()));
}

namespace {

RunResult RunGoldenProbeBin(EventLoop& loop,
                            const std::vector<std::string>& args,
                            const std::vector<std::string>& env,
                            const std::string& cwd) {
  ProcDriver drv{loop};
  std::vector<std::string> argv{ResolveHostTestPikeBin()};
  argv.insert(argv.end(), args.begin(), args.end());
  ProcDriver::SpawnConfig cfg{
      .deadline = EventLoop::Now() + 10s,
      .working_directory = cwd,
      .env_unset = {"ANTHROPIC_API_KEY", "OPENAI_API_KEY", "GEMINI_API_KEY",
                    "GOOGLE_API_KEY", "OPENROUTER_API_KEY", "PIKE_PROVIDER",
                    "PIKE_MODEL", "PIKE_OFFLINE", "PIKE_MCP_CONFIG",
                    "ALL_PROXY", "HTTP_PROXY", "HTTPS_PROXY", "all_proxy",
                    "http_proxy", "https_proxy"},
  };
  for (const std::string& kv : env) {
    if (const auto eq = kv.find('='); eq != std::string::npos) {
      cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
  }
  auto o = RunCmd(loop, drv, std::move(argv), std::move(cfg));
  return {o.exit_code, std::move(o.stdout_data), std::move(o.stderr_data)};
}

}  // namespace

TEST_CASE("Host Protocol Golden: 05 probe ready multi-provider catalog") {
  IsolatedCliEnv cli;
  EventLoop loop;
  cli.WriteConfig(
      R"({"default_model":"anth/claude-sonnet-4","enabled_models":["anth/claude-sonnet-4","oai_gw/gpt-5"],"default_tools":["+codemode"],"codemode":{"mode":"on"},"cache_retention":"long","prompt_cache_scope":"prefix","providers":{"anth":{"protocol":"anthropic_messages","base_url":"http://127.0.0.1:41001","models":[{"id":"claude-sonnet-4","name":"Claude Sonnet 4","context_window":200000,"max_output_tokens":64000,"input_modalities":["text","image"],"reasoning_levels":["low","medium","high"],"prompt_cache":{"short_ttl_seconds":300,"long_ttl_seconds":3600},"pricing":{"input_per_million":3.0,"output_per_million":15.0,"cache_read_per_million":0.3,"cache_write_per_million":3.75,"cache_write_1h_per_million":6.0}}]},"oai_gw":{"protocol":"openai_responses","base_url":"http://127.0.0.1:41002/v1"},"unready_gw":{"protocol":"openai_chat_completions","base_url":"https://unready.example.test/v1","api_key_env":"PIKE_GOLDEN_UNSET_KEY"}}})");
  CreateDirectories(cli.StateDir());
  WriteFile(
      pike::config::ModelCatalogCachePath(cli.StateDir()),
      R"({"version":1,"providers":{"oai_gw":{"endpoint_url":"http://127.0.0.1:41002/v1/models","etag":"\"golden-etag\"","fetched_at_unix_sec":1700000000,"models":[{"id":"gpt-5","name":"GPT-5","context_window":400000,"max_output_tokens":128000,"input_modalities":["text","image"],"reasoning_levels":["low","medium","high"]}]}}})");

  const RunResult res =
      RunGoldenProbeBin(loop, {"probe", "--json"}, cli.Env(), cli.Root());
  CAPTURE(res.stderr_text);
  REQUIRE(res.exit_code == 0);
  AssertHasAllM2Capabilities(
      RequireField(ParseJson(res.stdout_text), "capabilities"));

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden("05_probe_ready_catalog.json",
                       norm.NormalizeJsonObject(res.stdout_text));
}

TEST_CASE(
    "Host Protocol Golden: 06 probe unauthenticated and 0600 credential "
    "warning") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const pike::config::ProviderCredentialStore cred_store{cli.DataDir()};
  REQUIRE(cred_store.Set("anthropic", "sk-golden-secret").has_value());
  REQUIRE(::chmod(cred_store.path().c_str(), 0644) == 0);

  const RunResult res =
      RunGoldenProbeBin(loop, {"probe", "--json"}, cli.Env(), cli.Root());
  REQUIRE(::chmod(cred_store.path().c_str(), 0600) == 0);
  CAPTURE(res.stderr_text);
  REQUIRE(res.exit_code == 0);

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden("06_probe_unauthenticated_and_0600_warning.json",
                       norm.NormalizeJsonObject(res.stdout_text));
}

TEST_CASE(
    "Host Protocol Golden: 07 daemon_probe and daemon_workspace_snapshot "
    "undecided and trusted") {
  IsolatedCliEnv cli;
  EventLoop loop;
  cli.WriteConfig(
      R"({"default_model":"anth/claude-sonnet-4","providers":{"anth":{"protocol":"anthropic_messages","base_url":"http://127.0.0.1:41001","models":[{"id":"claude-sonnet-4","name":"Claude Sonnet 4","context_window":200000,"max_output_tokens":64000,"input_modalities":["text","image"],"reasoning_levels":["low","medium","high"]}]}}})");

  const std::string ws_dir = cli.Root() + "/golden-project";
  CreateDirectories(ws_dir + "/.pike/skills/repo-skill");
  WriteFile(
      ws_dir + "/.pike/skills/repo-skill/SKILL.md",
      "---\nname: repo-skill\ndescription: Golden repo skill\n---\nBody\n");
  CreateDirectories(ws_dir + "/.pike/prompts");
  WriteFile(ws_dir + "/.pike/prompts/audit.md",
            "---\ndescription: Run repo audit\n---\nAudit $ARGUMENTS\n");
  WriteFile(
      ws_dir + "/.pike/config.json",
      R"({"providers":{"local_ws":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:41009/v1","models":[{"id":"ws-coder","name":"Workspace Coder","context_window":131072,"max_output_tokens":16384}]}}})");

  const std::string sock = cli.Root() + "/golden-probe-daemon.sock";
  ProcDriver daemon_procs{loop};
  ProcDriver::SpawnConfig dcfg{};
  dcfg.working_directory = cli.Root();
  dcfg.retain_output = false;
  dcfg.termination_grace = 200ms;
  dcfg.env_unset = {"ANTHROPIC_API_KEY", "OPENAI_API_KEY",     "GEMINI_API_KEY",
                    "GOOGLE_API_KEY",    "OPENROUTER_API_KEY", "PIKE_PROVIDER",
                    "PIKE_MODEL",        "PIKE_OFFLINE"};
  for (const std::string& kv : cli.Env()) {
    if (const auto eq = kv.find('='); eq != std::string::npos) {
      dcfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
  }
  bool daemon_exited = false;
  auto spawned = daemon_procs.Spawn(
      {ResolveHostTestPikeBin(), "daemon", "start", "--socket", sock,
       "--no-mcp"},
      std::move(dcfg), [](ProcDriver::Stream, std::string_view) {},
      [&](OpId, const ProcDriver::Outcome&) { daemon_exited = true; });
  REQUIRE(spawned.has_value());
  const OpId daemon_op = *spawned;

  const auto deadline = EventLoop::Now() + 10s;
  bool ready = false;
  while (EventLoop::Now() < deadline && !ready) {
    HostTestClient ping{loop};
    if (ping.ConnectUnix(sock)) {
      ping.SendLine(R"({"id":"p","type":"daemon_ping"})", false);
      if (auto l = ping.ReadNextLine(300ms);
          l.has_value() && l->find("\"success\":true") != std::string::npos) {
        ready = true;
        break;
      }
    }
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 25ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, deadline);
  }
  REQUIRE(ready);

  HostTestClient client{loop};
  REQUIRE(client.ConnectUnix(sock));

  client.SendRequest("dp-1", "daemon_probe");
  REQUIRE(ParseJson(client.WaitResponse("dp-1")).GetBool("success") == true);

  client.SendRequest("ws-und", "daemon_workspace_snapshot",
                     [&](json::Writer& w) { w.Field("cwd", ws_dir); });
  REQUIRE(ParseJson(client.WaitResponse("ws-und")).GetBool("success") == true);

  const pike::config::ProjectTrustStore trust_store{cli.ConfigDir()};
  REQUIRE(trust_store.Set(ws_dir, pike::config::TrustDecision::kTrusted)
              .has_value());

  client.SendRequest("ws-tr", "daemon_workspace_snapshot",
                     [&](json::Writer& w) { w.Field("cwd", ws_dir); });
  REQUIRE(ParseJson(client.WaitResponse("ws-tr")).GetBool("success") == true);
  client.Close();

  {
    HostTestClient ctl{loop};
    if (ctl.ConnectUnix(sock)) {
      ctl.SendLine(R"({"id":"sd","type":"daemon_shutdown"})", false);
      (void)ctl.ReadNextLine(1s);
    }
  }
  const auto stop_dl = EventLoop::Now() + 3s;
  while (!daemon_exited && EventLoop::Now() < stop_dl) {
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 20ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, stop_dl);
  }
  if (!daemon_exited) (void)daemon_procs.Cancel(daemon_op);

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden(
      "07_daemon_workspace_snapshot_undecided_and_trusted.jsonl",
      norm.NormalizeTranscript(client.Transcript()));
}

TEST_CASE(
    "Host Protocol Golden: 08 Plan Mode toggles, /plan, and read-only "
    "ceiling") {
  IsolatedCliEnv cli;
  EventLoop loop;
  WriteFile(cli.Root() + "/sample.txt", "plan-mode-sample\n");

  const std::string sse_dir = cli.Root() + "/golden_08_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeGoldenMockToolCallSse(
                "c_w_plan", "write",
                R"({"path":"blocked.txt","content":"must-not-write"})"));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeGoldenMockToolCallSse(
                "c_b_plan", "bash", R"({"command":"printf 'plan-bash-ok'"})"));
  WriteFile(sse_dir + "/turn-2.sse",
            MakeGoldenMockTextSse("Plan mode enforced read-only ceiling."));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
      "\"context_window\":128000}]",
  });
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--tools",
       "read,write,bash", "--provider", "mock", "--model", "mock/mock-golden"},
      env, cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "metadata_only");
  });
  const auto init_resp = ParseJson(client.WaitResponse("init-1"));
  REQUIRE(init_resp.GetBool("success") == true);
  AssertHasAllM2Capabilities(
      RequireField(RequireField(init_resp, "data"), "capabilities"));
  const auto snap0 = ParseJson(client.WaitEvent("snapshot"));
  CHECK(RequireField(snap0, "snapshot").GetBool("plan_mode") == false);

  // Explicit set_plan_mode(true) + idempotent repeat.
  client.SendRequest("pm-on", "set_plan_mode",
                     [](json::Writer& w) { w.Field("plan_mode", true); });
  REQUIRE(ParseJson(client.WaitResponse("pm-on")).GetBool("success") == true);
  (void)client.WaitPatch("plan_mode_changed");

  client.SendRequest("pm-noop", "set_plan_mode",
                     [](json::Writer& w) { w.Field("plan_mode", true); });
  const auto noop_resp = ParseJson(client.WaitResponse("pm-noop"));
  REQUIRE(noop_resp.GetBool("success") == true);
  CHECK(JsonPath(noop_resp, "data").GetBool("changed") == false);

  // `/plan off` toggles off without starting a Prompt Run.
  client.SendRequest("slash-off", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "/plan off"); });
  REQUIRE(ParseJson(client.WaitResponse("slash-off")).GetBool("success") ==
          true);
  (void)client.WaitPatch("plan_mode_changed");

  // `/plan <prompt>` enables Plan Mode and runs the prompt under the read-only
  // ceiling (`write` hard-denied, `bash` downgraded to mandatory approval).
  client.SendRequest("slash-run", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "/plan Inspect and verify read-only ceiling");
  });
  REQUIRE(ParseJson(client.WaitResponse("slash-run")).GetBool("success") ==
          true);
  (void)client.WaitPatch("plan_mode_changed");

  const auto hr_bash = ParseJson(client.WaitHostRequest("tool_approval"));
  client.SendHostResponseOk(
      hr_bash.GetString("id").value_or(""),
      [](json::Writer& w) { w.Field("decision", "accept"); });
  const auto fin = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(fin, "patch").GetString("outcome") == "completed");
  CHECK_FALSE(std::filesystem::exists(cli.Root() + "/blocked.txt"));

  // metadata_only snapshot projects `plan_mode: true`.
  client.SendRequest("snap-meta", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "metadata_only");
  });
  const auto meta_resp = ParseJson(client.WaitResponse("snap-meta"));
  REQUIRE(meta_resp.GetBool("success") == true);
  CHECK(JsonPath(meta_resp, "data", "snapshot").GetBool("plan_mode") == true);

  // Bare `/plan` toggles back off without starting a run.
  client.SendRequest("slash-toggle", "submit_prompt",
                     [](json::Writer& w) { w.Field("prompt", "/plan"); });
  REQUIRE(ParseJson(client.WaitResponse("slash-toggle")).GetBool("success") ==
          true);
  const auto off_patch = ParseJson(client.WaitPatch("plan_mode_changed"));
  CHECK(JsonPath(off_patch, "patch").GetBool("plan_mode") == false);

  client.Close();

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden("08_plan_mode_and_read_only_ceiling.jsonl",
                       norm.NormalizeTranscript(client.Transcript()));
}

TEST_CASE(
    "Host Protocol Golden: 09 update_todo, streaming propose_plan, and "
    "ask_user Structured Question") {
  IsolatedCliEnv cli;
  EventLoop loop;

  const std::string ask_args =
      R"({"questions":[{"id":"q_mode","header":"Mode","question":"Select two modes","options":[{"label":"Fast","description":"Fast mode","value":"fast"},{"label":"Safe","description":"Safe mode","value":"safe"}],"multi_select":true,"min_selections":2,"allow_custom_answer":false,"initial_answer":["fast"],"required":true}]})";

  const std::string sse_dir = cli.Root() + "/golden_09_sse";
  CreateDirectories(sse_dir);
  WriteFile(
      sse_dir + "/turn-0.sse",
      MakeGoldenMockToolCallSse(
          "c_todo_1", "update_todo",
          R"({"explanation":"Milestone 2 plan","items":[{"id":"1","text":"Draft plan","status":"in_progress"},{"id":"2","text":"Confirm choices","status":"pending"}]})"));
  WriteFile(
      sse_dir + "/turn-1.sse",
      MakeGoldenMockChunkedToolCallSse(
          "c_plan_1", "propose_plan",
          R"({"title":"Golden Plan","plan_markdown":"# Golden Plan\n- Step 1\n)",
          R"(- Step 2\n"})"));
  WriteFile(sse_dir + "/turn-2.sse",
            MakeGoldenMockToolCallSse("c_ask_1", "ask_user", ask_args));
  WriteFile(sse_dir + "/turn-3.sse",
            MakeGoldenMockTextSse(
                "Checklist, proposed plan, and structured question complete."));
  WriteFile(sse_dir + "/turn-4.sse",
            MakeGoldenMockToolCallSse("c_ask_2", "ask_user", ask_args));

  const auto env = cli.Env({
      "PIKE_MOCK_SSE_DIR=" + sse_dir,
      "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
      "\"context_window\":128000}]",
  });
  HostTestClient client{loop};
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--no-session", "--no-mcp", "--tools", "read",
       "--provider", "mock", "--model", "mock/mock-golden"},
      env, cli.Root()));

  client.SendRequest("init-1", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  REQUIRE(ParseJson(client.WaitResponse("init-1")).GetBool("success") == true);
  (void)client.WaitEvent("snapshot");

  // Turn 1: update_todo -> streaming propose_plan -> ask_user
  // (validation_error retry + valid answer).
  client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Create checklist, stream plan, and ask user.");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);

  const auto hr1 = ParseJson(client.WaitHostRequest("structured_question"));
  const std::string hr1_id{hr1.GetString("id").value_or("")};
  REQUIRE_FALSE(hr1_id.empty());

  // Malformed answer (< min_selections) -> validation_error without dropping.
  client.SendHostResponseOk(hr1_id, [](json::Writer& w) {
    w.Field("outcome", "answered");
    w.BeginArray("answers");
    w.BeginObject();
    w.Field("question_id", "q_mode");
    w.StrArrayField("selected_values", std::vector<std::string>{"fast"});
    w.EndObject();
    w.EndArray();
  });
  const auto val_err = ParseJson(client.WaitResponse(hr1_id));
  CHECK(val_err.GetBool("success") == false);
  CHECK(val_err.GetString("error_code") == "validation_error");

  // Valid answer on the same host_request.id.
  client.SendHostResponseOk(hr1_id, [](json::Writer& w) {
    w.Field("outcome", "answered");
    w.BeginArray("answers");
    w.BeginObject();
    w.Field("question_id", "q_mode");
    w.StrArrayField("selected_values",
                    std::vector<std::string>{"fast", "safe"});
    w.EndObject();
    w.EndArray();
  });
  const auto fin1 = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(fin1, "patch").GetString("outcome") == "completed");

  // Turn 2: ask_user cancelled -> interaction_cancelled + Aborted.
  client.SendRequest("p-2", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "Ask user then cancel.");
  });
  REQUIRE(ParseJson(client.WaitResponse("p-2")).GetBool("success") == true);
  const auto hr2 = ParseJson(client.WaitHostRequest("structured_question"));
  client.SendHostResponseOk(
      hr2.GetString("id").value_or(""),
      [](json::Writer& w) { w.Field("outcome", "cancelled"); });
  const auto fin2 = ParseJson(client.WaitPatch("run_finished"));
  CHECK(JsonPath(fin2, "patch").GetString("outcome") == "aborted");

  // metadata_only snapshot projects latest todo_list and proposed_plan.
  client.SendRequest("snap-meta", "get_snapshot", [](json::Writer& w) {
    w.Field("history_projection", "metadata_only");
  });
  const auto snap_meta = ParseJson(client.WaitResponse("snap-meta"));
  REQUIRE(snap_meta.GetBool("success") == true);
  CHECK(JsonPath(snap_meta, "data", "snapshot", "proposed_plan")
            .GetString("plan_id") == "c_plan_1");

  client.Close();

  GoldenNormalizer norm{
      .path_replacements = {{cli.Root(), "<WORKSPACE>"}},
  };
  VerifyOrUpdateGolden("09_planning_tools_and_structured_questions.jsonl",
                       norm.NormalizeTranscript(client.Transcript()));
}

TEST_CASE(
    "Host Protocol Golden: 10 durable switch_branch rollback and restart") {
  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string sdir = cli.Root() + "/sessions";
  const std::string sse_dir1 = cli.Root() + "/golden_10_sse1";
  const std::string sse_dir2 = cli.Root() + "/golden_10_sse2";
  CreateDirectories(sse_dir1);
  CreateDirectories(sse_dir2);

  WriteFile(sse_dir1 + "/turn-0.sse",
            MakeGoldenMockTextSse("Turn 1 committed."));
  WriteFile(
      sse_dir1 + "/turn-1.sse",
      MakeGoldenMockToolCallSse("c_bg_rb", "bash",
                                R"({"command":"sleep 10","background":true})"));
  WriteFile(sse_dir1 + "/turn-2.sse",
            MakeGoldenMockTextSse("Turn 2 started background job."));
  WriteFile(sse_dir2 + "/turn-0.sse",
            MakeGoldenMockTextSse("Fresh genesis after null rollback."));

  std::string locator;
  std::string spill_path;
  std::vector<RecordedHostFrame> combined;

  {
    const auto env1 = cli.Env({
        "PIKE_MOCK_SSE_DIR=" + sse_dir1,
        "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
        "\"context_window\":128000}]",
    });
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio(
        {"--mode", "host", "--no-mcp", "--tools", "bash", "--session-dir", sdir,
         "--provider", "mock", "--model", "mock/mock-golden"},
        env1, cli.Root()));

    client.SendRequest("init-1", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "full");
    });
    REQUIRE(ParseJson(client.WaitResponse("init-1")).GetBool("success") ==
            true);
    (void)client.WaitEvent("snapshot");

    // Turn 1.
    client.SendRequest("p-1", "submit_prompt",
                       [](json::Writer& w) { w.Field("prompt", "turn 1"); });
    REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
    const auto rf1 = ParseJson(client.WaitPatch("run_finished"));
    const std::string turn1_id{
        JsonPath(rf1, "patch").GetString("turn_id").value_or("")};
    REQUIRE_FALSE(turn1_id.empty());

    client.SendRequest("snap-1", "get_snapshot", [](json::Writer& w) {
      w.Field("history_projection", "metadata_only");
    });
    const auto snap1 =
        JsonPath(ParseJson(client.WaitResponse("snap-1")), "data", "snapshot");
    locator = std::string{snap1.GetString("session_locator").value_or("")};
    REQUIRE_FALSE(locator.empty());

    // Turn 2 launches a background job and mutates branch-scoped state.
    client.SendRequest("p-2", "submit_prompt",
                       [](json::Writer& w) { w.Field("prompt", "turn 2"); });
    REQUIRE(ParseJson(client.WaitResponse("p-2")).GetBool("success") == true);
    (void)client.WaitPatch("run_finished");

    client.SendRequest("name-1", "set_session_name", [](json::Writer& w) {
      w.Field("name", "Future Branch");
    });
    REQUIRE(ParseJson(client.WaitResponse("name-1")).GetBool("success") ==
            true);
    client.SendRequest("pm-1", "set_plan_mode",
                       [](json::Writer& w) { w.Field("plan_mode", true); });
    REQUIRE(ParseJson(client.WaitResponse("pm-1")).GetBool("success") == true);
    (void)client.WaitPatch("plan_mode_changed");

    client.SendRequest("snap-pre", "get_snapshot", [](json::Writer& w) {
      w.Field("history_projection", "metadata_only");
    });
    const auto snap_pre = JsonPath(ParseJson(client.WaitResponse("snap-pre")),
                                   "data", "snapshot");
    const auto bg_jobs = RequireArray(snap_pre, "active_background_jobs");
    REQUIRE(bg_jobs.size() == 1U);
    spill_path = std::string{bg_jobs[0].GetString("spill_path").value_or("")};

    // In-place rollback to turn_1 with stop_background_jobs: true.
    client.SendRequest("rb-turn", "switch_branch", [&](json::Writer& w) {
      w.Field("turn_id", turn1_id);
      w.Field("stop_background_jobs", true);
    });
    REQUIRE(ParseJson(client.WaitResponse("rb-turn")).GetBool("success") ==
            true);

    // In-place rollback to null (pre-genesis thread_start).
    client.SendRequest("rb-null", "switch_branch",
                       [](json::Writer& w) { w.Field("record_id", nullptr); });
    REQUIRE(ParseJson(client.WaitResponse("rb-null")).GetBool("success") ==
            true);

    client.Close();
    combined.insert(combined.end(), client.Transcript().begin(),
                    client.Transcript().end());
  }

  // Reopen the SAME Session Locator in a fresh host process to verify durable
  // BranchHeadRecord(target_id: null) and fresh Session Genesis on Turn 1.
  {
    const auto env2 = cli.Env({
        "PIKE_MOCK_SSE_DIR=" + sse_dir2,
        "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
        "\"context_window\":128000}]",
    });
    HostTestClient client2{loop};
    REQUIRE(client2.SpawnStdio(
        {"--mode", "host", "--no-mcp", "--tools", "bash", "--session", locator,
         "--session-dir", sdir, "--provider", "mock", "--model",
         "mock/mock-golden"},
        env2, cli.Root()));

    client2.SendRequest("init-2", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "full");
    });
    REQUIRE(ParseJson(client2.WaitResponse("init-2")).GetBool("success") ==
            true);
    const auto snap_reopen = ParseJson(client2.WaitEvent("snapshot"));
    CHECK(RequireField(snap_reopen, "snapshot").GetString("active_cursor") ==
          "");

    client2.SendRequest("p-fresh", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "fresh genesis after rollback");
    });
    REQUIRE(ParseJson(client2.WaitResponse("p-fresh")).GetBool("success") ==
            true);
    (void)client2.WaitPatch("run_finished");
    client2.Close();
    combined.insert(combined.end(), client2.Transcript().begin(),
                    client2.Transcript().end());
  }

  GoldenNormalizer norm{
      .path_replacements =
          {
              {locator, "<WORKSPACE>/sessions/session_1.jsonl"},
              {spill_path, "<SPILL_PATH>"},
              {cli.Root(), "<WORKSPACE>"},
          },
  };
  VerifyOrUpdateGolden("10_branch_rollback_and_restart_durability.jsonl",
                       norm.NormalizeTranscript(combined));
}

TEST_CASE(
    "Host Protocol Golden: 11 concurrent daemon_fork_session and idempotent "
    "inject_history") {
  IsolatedCliEnv cli;
  TempDir wt2;
  EventLoop loop;

  const std::string sse_dir = cli.Root() + "/golden_11_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeGoldenMockTextSse("Turn 1 committed after handoff."));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeGoldenMockToolCallSse(
                "c_fork_b1", "bash",
                R"({"command":"printf 'approved-after-fork'"})"));
  WriteFile(sse_dir + "/turn-2.sse",
            MakeGoldenMockTextSse("Turn 2 finished after concurrent fork."));

  const std::string sock = cli.Root() + "/golden-fork-daemon.sock";
  ProcDriver daemon_procs{loop};
  ProcDriver::SpawnConfig dcfg{};
  dcfg.working_directory = cli.Root();
  dcfg.retain_output = false;
  dcfg.termination_grace = 200ms;
  for (const std::string& kv : cli.Env({
           "PIKE_MOCK_SSE_DIR=" + sse_dir,
           "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
           "\"context_window\":128000}]",
       })) {
    if (const auto eq = kv.find('='); eq != std::string::npos) {
      dcfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
  }
  bool daemon_exited = false;
  auto spawned = daemon_procs.Spawn(
      {ResolveHostTestPikeBin(), "daemon", "start", "--socket", sock,
       "--no-mcp", "--max-sessions", "4"},
      std::move(dcfg), [](ProcDriver::Stream, std::string_view) {},
      [&](OpId, const ProcDriver::Outcome&) { daemon_exited = true; });
  REQUIRE(spawned.has_value());
  const OpId daemon_op = *spawned;

  const auto deadline = EventLoop::Now() + 10s;
  bool ready = false;
  while (EventLoop::Now() < deadline && !ready) {
    HostTestClient probe{loop};
    if (probe.ConnectUnix(sock)) {
      probe.SendLine(R"({"id":"p","type":"daemon_ping"})", false);
      if (auto l = probe.ReadNextLine(300ms);
          l.has_value() && l->find("\"success\":true") != std::string::npos) {
        ready = true;
        break;
      }
    }
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 25ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, deadline);
  }
  REQUIRE(ready);

  std::vector<RecordedHostFrame> combined;
  std::string source_locator;
  std::string fork1_locator;
  std::string fork2_locator;

  // 1. Record daemon_ping and verify all 5 M2 capabilities.
  {
    HostTestClient ping_c{loop};
    REQUIRE(ping_c.ConnectUnix(sock));
    ping_c.SendRequest("ping-1", "daemon_ping");
    const auto ping_resp = ParseJson(ping_c.WaitResponse("ping-1"));
    REQUIRE(ping_resp.GetBool("success") == true);
    AssertHasAllM2Capabilities(
        RequireField(RequireField(ping_resp, "data"), "capabilities"));
    ping_c.Close();
    combined.insert(combined.end(), ping_c.Transcript().begin(),
                    ping_c.Transcript().end());
  }

  // 2. Attach Client A, inject idempotent Context Handoff, run Turn 1, pause
  // Turn 2 on Tool Approval, fork concurrently via daemon_fork_session +
  // fork_session, then approve and finish undisturbed.
  {
    HostTestClient client{loop};
    REQUIRE(client.ConnectUnix(sock));
    client.SendRequest("att-1", "daemon_attach", [&](json::Writer& w) {
      w.Field("key", "golden-fork-src");
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "full");
      w.BeginObject("session_spec");
      w.Field("session_mode", "new");
      w.Field("session_dir", cli.Root() + "/sessions");
      w.Field("cwd", cli.Root());
      w.Field("provider", "mock");
      w.Field("model", "mock/mock-golden");
      w.Field("no_mcp", true);
      w.BeginArray("tools");
      w.Elem("bash");
      w.EndArray();
      w.BeginObject("execution_policy");
      w.Field("preset", "approval_required");
      w.EndObject();
      w.EndObject();
    });
    const auto att = ParseJson(client.WaitResponse("att-1"));
    REQUIRE(att.GetBool("success") == true);
    AssertHasAllM2Capabilities(
        RequireField(RequireField(att, "data"), "capabilities"));
    const auto snap0 = ParseJson(client.WaitEvent("snapshot"));
    source_locator = std::string{RequireField(snap0, "snapshot")
                                     .GetString("session_locator")
                                     .value_or("")};
    REQUIRE_FALSE(source_locator.empty());

    auto write_handoff = [](json::Writer& w) {
      w.Field("handoff_id", "golden-handoff-1");
      w.Field("context", "Prior session summary handed off to Pike.");
      w.BeginArray("messages");
      w.BeginObject();
      w.Field("role", "user");
      w.Field("text", "Earlier operator request");
      w.EndObject();
      w.BeginObject();
      w.Field("role", "assistant");
      w.Field("text", "Earlier assistant conclusion");
      w.EndObject();
      w.EndArray();
    };
    client.SendRequest("ih-1", "inject_history", write_handoff);
    const auto ih1 = ParseJson(client.WaitResponse("ih-1"));
    REQUIRE(ih1.GetBool("success") == true);
    CHECK(JsonPath(ih1, "data").GetBool("deduplicated") == false);
    (void)client.WaitPatch("record_appended");

    client.SendRequest("ih-dup", "inject_history", write_handoff);
    const auto ih2 = ParseJson(client.WaitResponse("ih-dup"));
    REQUIRE(ih2.GetBool("success") == true);
    CHECK(JsonPath(ih2, "data").GetBool("deduplicated") == true);

    client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "Continue after handoff");
    });
    REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
    const auto rf1 = ParseJson(client.WaitPatch("run_finished"));
    const std::string turn1_id{
        JsonPath(rf1, "patch").GetString("turn_id").value_or("")};
    REQUIRE_FALSE(turn1_id.empty());

    client.SendRequest("p-2", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "Run bash requiring approval");
    });
    REQUIRE(ParseJson(client.WaitResponse("p-2")).GetBool("success") == true);
    const auto hr = ParseJson(client.WaitHostRequest("tool_approval"));

    // Concurrent daemon_fork_session from a separate control client while
    // Client A's run is active/paused.
    HostTestClient fork_ctl{loop};
    REQUIRE(fork_ctl.ConnectUnix(sock));
    fork_ctl.SendRequest("dfork-1", "daemon_fork_session",
                         [&](json::Writer& w) {
                           w.Field("source_key", "golden-fork-src");
                           w.Field("up_to_turn_id", turn1_id);
                           w.Field("target_cwd", wt2.Path());
                         });
    const auto df_resp = ParseJson(fork_ctl.WaitResponse("dfork-1"));
    REQUIRE(df_resp.GetBool("success") == true);
    fork1_locator = std::string{
        JsonPath(df_resp, "data").GetString("session_locator").value_or("")};
    REQUIRE_FALSE(fork1_locator.empty());
    fork_ctl.Close();

    // Attached Host Protocol fork_session while active/paused.
    client.SendRequest("fork-1", "fork_session", [&](json::Writer& w) {
      w.Field("up_to_turn_id", turn1_id);
      w.Field("target_cwd", wt2.Path());
    });
    const auto f_resp = ParseJson(client.WaitResponse("fork-1"));
    REQUIRE(f_resp.GetBool("success") == true);
    fork2_locator = std::string{
        JsonPath(f_resp, "data").GetString("session_locator").value_or("")};
    REQUIRE_FALSE(fork2_locator.empty());

    // Approve tool_approval -> source run completes undisturbed.
    client.SendHostResponseOk(
        hr.GetString("id").value_or(""),
        [](json::Writer& w) { w.Field("decision", "accept"); });
    const auto rf2 = ParseJson(client.WaitPatch("run_finished"));
    CHECK(JsonPath(rf2, "patch").GetString("outcome") == "completed");
    client.Close();

    combined.insert(combined.end(), client.Transcript().begin(),
                    client.Transcript().end());
    combined.insert(combined.end(), fork_ctl.Transcript().begin(),
                    fork_ctl.Transcript().end());
  }

  {
    HostTestClient ctl{loop};
    if (ctl.ConnectUnix(sock)) {
      ctl.SendLine(R"({"id":"sd","type":"daemon_shutdown"})", false);
      (void)ctl.ReadNextLine(1s);
    }
  }
  const auto stop_dl = EventLoop::Now() + 3s;
  while (!daemon_exited && EventLoop::Now() < stop_dl) {
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 20ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, stop_dl);
  }
  if (!daemon_exited) (void)daemon_procs.Cancel(daemon_op);

  GoldenNormalizer norm{
      .path_replacements =
          {
              {source_locator, "<WORKSPACE>/sessions/session_1.jsonl"},
              {fork1_locator, "<WORKSPACE>/sessions/session_2.jsonl"},
              {fork2_locator, "<WORKSPACE>/sessions/session_3.jsonl"},
              {wt2.Path(), "<WORKTREE>"},
              {cli.Root(), "<WORKSPACE>"},
          },
  };
  VerifyOrUpdateGolden("11_concurrent_fork_and_context_handoff.jsonl",
                       norm.NormalizeTranscript(combined));
}

TEST_CASE(
    "Host Protocol Golden: 12 Context Compaction and on-demand get_history "
    "hydration") {
  IsolatedCliEnv cli;
  EventLoop loop;
  cli.WriteConfig(R"({"compaction":{"enabled":true,"keep_recent_tokens":11}})");

  const std::string sse_dir = cli.Root() + "/golden_12_sse";
  CreateDirectories(sse_dir);
  WriteFile(sse_dir + "/turn-0.sse",
            MakeGoldenMockTextSse(std::string(200, 'A')));
  WriteFile(sse_dir + "/turn-1.sse",
            MakeGoldenMockTextSse(std::string(200, 'B')));
  WriteFile(sse_dir + "/turn-2.sse",
            MakeGoldenMockTextSse("GOLDEN-COMPACT-SUM-1"));
  WriteFile(sse_dir + "/turn-3.sse",
            MakeGoldenMockTextSse(std::string(200, 'C')));
  WriteFile(sse_dir + "/turn-4.sse",
            MakeGoldenMockTextSse("GOLDEN-SLASH-SUM-2"));

  const std::string sock = cli.Root() + "/golden-compact-daemon.sock";
  ProcDriver daemon_procs{loop};
  ProcDriver::SpawnConfig dcfg{};
  dcfg.working_directory = cli.Root();
  dcfg.retain_output = false;
  dcfg.termination_grace = 200ms;
  for (const std::string& kv : cli.Env({
           "PIKE_MOCK_SSE_DIR=" + sse_dir,
           "PIKE_MOCK_MODELS=[{\"id\":\"mock-golden\",\"provider\":\"mock\","
           "\"context_window\":128000}]",
       })) {
    if (const auto eq = kv.find('='); eq != std::string::npos) {
      dcfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
  }
  bool daemon_exited = false;
  auto spawned = daemon_procs.Spawn(
      {ResolveHostTestPikeBin(), "daemon", "start", "--socket", sock,
       "--no-mcp", "--max-sessions", "2"},
      std::move(dcfg), [](ProcDriver::Stream, std::string_view) {},
      [&](OpId, const ProcDriver::Outcome&) { daemon_exited = true; });
  REQUIRE(spawned.has_value());
  const OpId daemon_op = *spawned;

  const auto deadline = EventLoop::Now() + 10s;
  bool ready = false;
  while (EventLoop::Now() < deadline && !ready) {
    HostTestClient probe{loop};
    if (probe.ConnectUnix(sock)) {
      probe.SendLine(R"({"id":"p","type":"daemon_ping"})", false);
      if (auto l = probe.ReadNextLine(300ms);
          l.has_value() && l->find("\"success\":true") != std::string::npos) {
        ready = true;
        break;
      }
    }
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 25ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, deadline);
  }
  REQUIRE(ready);

  HostTestClient client{loop};
  REQUIRE(client.ConnectUnix(sock));
  client.SendRequest("att-1", "daemon_attach", [&](json::Writer& w) {
    w.Field("key", "golden-compact");
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "metadata_only");
    w.BeginObject("session_spec");
    w.Field("session_mode", "new");
    w.Field("session_dir", cli.Root() + "/sessions");
    w.Field("cwd", cli.Root());
    w.Field("provider", "mock");
    w.Field("model", "mock/mock-golden");
    w.Field("no_mcp", true);
    w.Field("no_builtin_tools", true);
    w.EndObject();
  });
  REQUIRE(ParseJson(client.WaitResponse("att-1")).GetBool("success") == true);
  const auto snap0 = ParseJson(client.WaitEvent("snapshot"));
  const std::string locator{RequireField(snap0, "snapshot")
                                .GetString("session_locator")
                                .value_or("")};
  REQUIRE_FALSE(locator.empty());

  // 1. Manual compact_session on empty branch -> status: "noop".
  client.SendRequest("cmp-noop", "compact_session");
  const auto noop_resp = ParseJson(client.WaitResponse("cmp-noop"));
  REQUIRE(noop_resp.GetBool("success") == true);
  CHECK(JsonPath(noop_resp, "data").GetString("status") == "noop");

  // 2. Run 2 turns, then manual compact_session -> status: "completed".
  client.SendRequest("p-1", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", std::string(200, 'x'));
  });
  REQUIRE(ParseJson(client.WaitResponse("p-1")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("p-2", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", std::string(200, 'y'));
  });
  REQUIRE(ParseJson(client.WaitResponse("p-2")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("cmp-1", "compact_session", [](json::Writer& w) {
    w.Field("instructions", "preserve endpoints");
  });
  const auto cmp1_resp = ParseJson(client.WaitResponse("cmp-1"));
  REQUIRE(cmp1_resp.GetBool("success") == true);
  CHECK(JsonPath(cmp1_resp, "data").GetString("status") == "completed");

  // 3. Turn 3 + native `/compact keep details` via submit_prompt.
  client.SendRequest("p-3", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", std::string(200, 'z'));
  });
  REQUIRE(ParseJson(client.WaitResponse("p-3")).GetBool("success") == true);
  (void)client.WaitPatch("run_finished");

  client.SendRequest("slash-cmp", "submit_prompt", [](json::Writer& w) {
    w.Field("prompt", "/compact keep details");
  });
  REQUIRE(ParseJson(client.WaitResponse("slash-cmp")).GetBool("success") ==
          true);
  const auto slash_done = ParseJson(client.WaitPatch("compaction_completed"));
  CHECK(JsonPath(slash_done, "patch").GetString("status") == "completed");

  // 4. On-demand get_history returns full active-branch history while routine
  // get_snapshot stays on metadata_only.
  client.SendRequest("hist-1", "get_history");
  const auto hist_resp = ParseJson(client.WaitResponse("hist-1"));
  REQUIRE(hist_resp.GetBool("success") == true);
  CHECK(JsonPath(hist_resp, "data").GetString("history_projection") == "full");

  client.SendRequest("snap-meta", "get_snapshot");
  const auto snap_meta = ParseJson(client.WaitResponse("snap-meta"));
  REQUIRE(snap_meta.GetBool("success") == true);
  CHECK(JsonPath(snap_meta, "data").GetString("history_projection") ==
        "metadata_only");

  client.Close();

  {
    HostTestClient ctl{loop};
    if (ctl.ConnectUnix(sock)) {
      ctl.SendLine(R"({"id":"sd","type":"daemon_shutdown"})", false);
      (void)ctl.ReadNextLine(1s);
    }
  }
  const auto stop_dl = EventLoop::Now() + 3s;
  while (!daemon_exited && EventLoop::Now() < stop_dl) {
    const OpId t = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 20ms,
                             [&loop, t] { loop.Complete(t); });
    (void)loop.RunUntil(t, stop_dl);
  }
  if (!daemon_exited) (void)daemon_procs.Cancel(daemon_op);

  GoldenNormalizer norm{
      .path_replacements =
          {
              {locator, "<WORKSPACE>/sessions/session_1.jsonl"},
              {cli.Root(), "<WORKSPACE>"},
          },
  };
  VerifyOrUpdateGolden("12_compaction_and_full_history_hydration.jsonl",
                       norm.NormalizeTranscript(client.Transcript()));
}
