#include "CodemodeErrorTestSupport.hpp"
#include "HostClient.hpp"
#include "TestDsl.hpp"

#include "pike/cli/HostProtocol.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace codemode_error_host_test {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::cli;
using namespace pike::test;

template <typename Pred, typename OnLine>
bool PumpFrames(HostTestClient& client, Pred pred, OnLine on_line,
                std::chrono::milliseconds timeout = 30s) {
  const auto deadline = EventLoop::Now() + timeout;
  while (true) {
    if (pred()) {
      return true;
    }
    const auto now = EventLoop::Now();
    if (now >= deadline) {
      return false;
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    auto line = client.ReadNextLine(
        remaining.count() > 0 ? remaining : std::chrono::milliseconds{1});
    if (!line.has_value()) {
      return false;
    }
    on_line(*line);
  }
}

bool WaitForCommandOk(HostTestClient& client, std::string_view id) {
  bool ok = false;
  const bool found = PumpFrames(
      client, [&] { return ok; },
      [&](std::string_view line) {
        const auto doc = json::ParseDoc(line);
        if (!doc.has_value() || doc->Root().GetString("type") != "response" ||
            doc->Root().GetString("id") != id) {
          return;
        }
        ok = doc->Root().GetBool("success").value_or(false);
      },
      10s);
  return found && ok;
}

void WriteHostProviderConfig(const IsolatedCliEnv& cli,
                             std::string_view base_url) {
  // Large context window prevents auto-compaction from inserting a summary
  // POST between the tool call and the follow-up Inference Request POST.
  cli.WriteConfig(
      R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
      std::string{base_url} +
      R"(","models":[{"id":"test-m","context_window":10000000}]}}})");
}

void OpenFullAccessHost(HostTestClient& client, const IsolatedCliEnv& cli,
                        const std::string& sess_dir) {
  CreateDirectories(sess_dir);
  REQUIRE(client.SpawnStdio(
      {"--mode", "host", "--session-dir", sess_dir, "--no-mcp", "--no-hooks",
       "--provider", "oai", "--model", "oai/test-m"},
      cli.Env(), cli.Root()));
  client.SendRequest("init", "initialize", [](json::Writer& w) {
    w.Field("protocol_version", kHostProtocolVersion);
    w.Field("history_projection", "full");
  });
  REQUIRE(WaitForCommandOk(client, "init"));
  bool saw_snapshot = false;
  REQUIRE(PumpFrames(
      client, [&] { return saw_snapshot; },
      [&](std::string_view line) {
        const auto doc = json::ParseDoc(line);
        if (doc.has_value() && doc->Root().GetString("event") == "snapshot") {
          saw_snapshot = true;
        }
      },
      10s));

  client.SendRequest("pol", "set_execution_policy", [](json::Writer& w) {
    w.BeginObject("policy");
    w.Field("preset", "full_access");
    w.EndObject();
  });
  REQUIRE(WaitForCommandOk(client, "pol"));
}

void RequireCleanHostExit(HostTestClient& client) {
  client.CloseStdin();
  const auto exited = client.WaitForExit(10s);
  CAPTURE(client.Stderr());
  REQUIRE(exited.has_value());
  CHECK(exited->reason == ProcDriver::ExitReason::kExited);
  CHECK(exited->exit_code == 0);
}

std::optional<json::Value> FindToolMessage(const json::Value& req_json,
                                           std::string_view call_id) {
  const auto* msgs = req_json.Find("messages");
  if (msgs == nullptr || msgs->AsArray() == nullptr) {
    return std::nullopt;
  }
  for (const auto& m : *msgs->AsArray()) {
    if (m.GetString("role") == "tool" &&
        m.GetString("tool_call_id") == call_id) {
      return m;
    }
  }
  return std::nullopt;
}

bool SubmitAndWaitRunFinished(HostTestClient& client, std::string_view req_id,
                              std::string_view prompt) {
  client.SendRequest(req_id, "submit_prompt",
                     [&](json::Writer& w) { w.Field("prompt", prompt); });
  if (!WaitForCommandOk(client, req_id)) {
    return false;
  }
  bool finished = false;
  return PumpFrames(
      client, [&] { return finished; },
      [&](std::string_view line) {
        const auto doc = json::ParseDoc(line);
        if (!doc.has_value() || doc->Root().GetString("event") != "patch") {
          return;
        }
        const auto patch = doc->Root().Find("patch");
        if (patch.IsObject() && patch.GetString("kind") == "run_finished") {
          finished = true;
        }
      });
}

}  // namespace codemode_error_host_test

TEST_CASE(
    "Host Protocol answers queries with a bounded 16 MiB Script Execution "
    "error") {
  using namespace codemode_error_host_test;

  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string huge_script =
      "await tools.write({path: 'effect-kept.txt', content: "
      "'effect-kept-body'});\n"
      "throw new Error('A'.repeat(16 * 1024 * 1024));";

  std::vector<std::string> post_bodies;
  std::size_t post_count = 0U;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return sse::JsonResponse(R"({"data":[]})");
        }
        if (const std::size_t sep = req.find("\r\n\r\n");
            sep != std::string_view::npos) {
          post_bodies.emplace_back(req.substr(sep + 4U));
        }
        const std::size_t idx = post_count++;
        if (idx == 0U) {
          return sse::SseResponse(
              {sse::CodemodeTurn("cm_huge_err", huge_script)});
        }
        return sse::SseResponse({sse::ChatTurn("turn one done")});
      }};
  REQUIRE(srv.ok());
  WriteHostProviderConfig(cli, srv.BaseUrl());

  {
    HostTestClient client{loop};
    OpenFullAccessHost(client, cli, cli.Root() + "/sessions");

    client.SendRequest("p1", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "run script that throws 16 MiB message");
    });
    REQUIRE(WaitForCommandOk(client, "p1"));

    // Wait until the Script Execution is actively running its nested write so
    // queries are in flight while the script works and then throws 16 MiB.
    bool saw_in_flight_progress = false;
    REQUIRE(PumpFrames(
        client, [&] { return saw_in_flight_progress; },
        [&](std::string_view line) {
          const auto doc = json::ParseDoc(line);
          if (!doc.has_value() || doc->Root().GetString("event") != "patch") {
            return;
          }
          const auto patch = doc->Root().Find("patch");
          if (!patch.IsObject() ||
              patch.GetString("kind") != "tool_progress_updated" ||
              patch.GetString("tool_call_id") != "cm_huge_err") {
            return;
          }
          const auto progress = patch.GetString("progress_json").value_or("");
          if (progress.find("write") != std::string_view::npos) {
            saw_in_flight_progress = true;
          }
        },
        15s));

    constexpr std::size_t kLiveQueries = 16U;
    for (std::size_t i = 0U; i < kLiveQueries; ++i) {
      client.SendRequest("live_stats_" + std::to_string(i),
                         "get_session_stats");
    }
    client.SendRequest("live_meta_snap", "get_snapshot", [](json::Writer& w) {
      w.Field("history_projection", "metadata_only");
    });

    std::size_t query_replies = 0U;
    std::size_t query_ok = 0U;
    std::size_t max_frame_bytes = 0U;
    bool saw_run_finished = false;
    bool saw_codemode_done = false;
    std::string tool_content{};
    std::string tool_error_message{};
    std::string tool_effect{};
    const bool turn1_done = PumpFrames(
        client,
        [&] { return query_replies == kLiveQueries + 1U && saw_run_finished; },
        [&](std::string_view line) {
          max_frame_bytes = std::max(max_frame_bytes, line.size());
          const auto doc = json::ParseDoc(line);
          if (!doc.has_value()) return;
          const auto type = doc->Root().GetString("type").value_or("");
          if (type == "response") {
            const auto id = doc->Root().GetString("id").value_or("");
            if (id.starts_with("live_stats_") || id == "live_meta_snap") {
              ++query_replies;
              if (doc->Root().GetBool("success").value_or(false)) {
                ++query_ok;
              }
            }
            return;
          }
          if (doc->Root().GetString("event") != "patch") return;
          const auto patch = doc->Root().Find("patch");
          if (!patch.IsObject()) return;
          const auto kind = patch.GetString("kind").value_or("");
          if (kind == "tool_completed" &&
              patch.GetString("tool_call_id") == "cm_huge_err") {
            const auto rec = patch.Find("record");
            saw_codemode_done = true;
            tool_content = std::string{rec.GetString("content").value_or("")};
            tool_error_message =
                std::string{rec.GetString("error_message").value_or("")};
            tool_effect = std::string{rec.GetString("effect").value_or("")};
          } else if (kind == "run_finished") {
            saw_run_finished = true;
          }
        });
    CAPTURE(query_replies);
    CAPTURE(query_ok);
    CAPTURE(max_frame_bytes);
    CAPTURE(tool_content.size());
    CAPTURE(tool_error_message.size());
    CHECK(turn1_done);
    CHECK(query_replies == kLiveQueries + 1U);
    CHECK(query_ok == kLiveQueries + 1U);
    CHECK(saw_run_finished);
    // No multi-megabyte Host NDJSON frame (record_appended / snapshot) was
    // emitted to the External Host for the 16 MiB error.
    CHECK(max_frame_bytes < 131072U);

    REQUIRE(saw_codemode_done);
    CHECK(tool_content.size() < 32768U);
    CheckBoundedCutDiagnostic(tool_content);
    const std::string_view t1_diag = ExtractScriptErrorDiagnostic(tool_content);
    CHECK(t1_diag.find("Error:") != std::string_view::npos);
    CHECK(t1_diag.find("codemode.js:") != std::string_view::npos);
    CAPTURE(tool_error_message.size());
    CHECK(tool_error_message.size() <= kSpecScriptErrorSummaryBytes);
    CHECK(IsStrictUtf8(tool_error_message));
    CHECK(tool_error_message.find("cut") != std::string::npos);

    // Effect evidence is independent of the bounded diagnostic.
    CHECK(tool_effect == "took_effect");
    CHECK(tool_content.find("write") != std::string::npos);
    CHECK(ReadFileOrEmpty(cli.Root() + "/effect-kept.txt") ==
          "effect-kept-body");

    // A full-history snapshot query stays bounded once the error is in
    // Conversation History, so subsequent queries remain cheap to answer.
    client.SendRequest("after_full_snap", "get_snapshot", [](json::Writer& w) {
      w.Field("history_projection", "full");
    });
    std::size_t full_snap_bytes = 0U;
    bool full_snap_ok = false;
    REQUIRE(PumpFrames(
        client, [&] { return full_snap_bytes > 0U; },
        [&](std::string_view line) {
          const auto doc = json::ParseDoc(line);
          if (doc.has_value() && doc->Root().GetString("type") == "response" &&
              doc->Root().GetString("id") == "after_full_snap") {
            full_snap_ok = doc->Root().GetBool("success").value_or(false);
            full_snap_bytes = line.size();
          }
        },
        15s));
    CAPTURE(full_snap_bytes);
    CHECK(full_snap_ok);
    CHECK(full_snap_bytes < 262144U);

    // Next model request (Inference Request POST #1) carries the bounded
    // error diagnostic instead of the 16 MiB message.
    REQUIRE(post_bodies.size() >= 2U);
    const std::size_t post1_bytes = post_bodies[1].size();
    CAPTURE(post1_bytes);
    CHECK(post1_bytes < 65536U);
    const auto req1 = ParseJson(post_bodies[1]);
    const auto msg1 = FindToolMessage(req1, "cm_huge_err");
    REQUIRE(msg1.has_value());
    const std::string tool_text{msg1->GetString("content").value_or("")};
    CAPTURE(tool_text.size());
    CHECK(tool_text.size() < 32768U);
    CheckBoundedCutDiagnostic(tool_text);
    const std::string_view model_diag = ExtractScriptErrorDiagnostic(tool_text);
    CHECK(model_diag.find("Error:") != std::string_view::npos);
    CHECK(model_diag.find("codemode.js:") != std::string_view::npos);

    RequireCleanHostExit(client);
  }
}

TEST_CASE(
    "Host Protocol delivers short Script Execution error with its position "
    "to the model") {
  using namespace codemode_error_host_test;

  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string short_script =
      "const x = 1;\nthrow new Error('short-host-boom');";

  std::vector<std::string> post_bodies;
  std::size_t post_count = 0U;
  testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return sse::JsonResponse(R"({"data":[]})");
        }
        if (const std::size_t sep = req.find("\r\n\r\n");
            sep != std::string_view::npos) {
          post_bodies.emplace_back(req.substr(sep + 4U));
        }
        const std::size_t idx = post_count++;
        if (idx == 0U) {
          return sse::SseResponse(
              {sse::CodemodeTurn("cm_short_err", short_script)});
        }
        return sse::SseResponse({sse::ChatTurn("short turn done")});
      }};
  REQUIRE(srv.ok());
  WriteHostProviderConfig(cli, srv.BaseUrl());

  {
    HostTestClient client{loop};
    OpenFullAccessHost(client, cli, cli.Root() + "/sessions");
    REQUIRE(SubmitAndWaitRunFinished(client, "p_short", "short err"));

    REQUIRE(post_bodies.size() >= 2U);
    const auto req1 = ParseJson(post_bodies[1]);
    const auto short_msg = FindToolMessage(req1, "cm_short_err");
    REQUIRE(short_msg.has_value());
    const std::string_view short_text =
        short_msg->GetString("content").value_or("");
    CHECK(short_text.find("short-host-boom") != std::string_view::npos);
    CHECK(short_text.find("codemode.js:2") != std::string_view::npos);
    CHECK(ExtractScriptErrorDiagnostic(short_text).find("cut") ==
          std::string_view::npos);

    RequireCleanHostExit(client);
  }
}
