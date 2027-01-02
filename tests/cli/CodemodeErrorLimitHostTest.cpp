#include "HostClient.hpp"
#include "TestDsl.hpp"

#include "pike/cli/HostProtocol.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Utf8.hpp"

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

constexpr std::size_t kSpecErrorDiagnosticLimitBytes = 4U * 1024U;
constexpr std::string_view kCutNoticeMarker = "cut to fit";

bool IsStrictUtf8(std::string_view text) {
  for (std::size_t i = 0U; i < text.size();) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80U) {
      ++i;
      continue;
    }
    const std::size_t len = pike::utf8::SequenceLength(b0);
    if (len < 2U || len > 4U || i + len > text.size()) {
      return false;
    }
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data() + i);
    if (!pike::utf8::IsValidSequence(bytes, len)) {
      return false;
    }
    i += len;
  }
  return true;
}

std::string_view ExtractToolDiagnostic(std::string_view content) {
  const std::size_t header_end = content.find("\n\n");
  CHECK(header_end != std::string_view::npos);
  if (header_end == std::string_view::npos) {
    return {};
  }
  const std::size_t start = header_end + 2U;
  const std::size_t exec_pos =
      content.find("\n\nExecuted nested tool calls", start);
  CHECK(exec_pos != std::string_view::npos);
  if (exec_pos == std::string_view::npos) {
    return content.substr(start);
  }
  return content.substr(start, exec_pos - start);
}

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

struct RunFramesSummary {
  std::size_t query_replies{0};
  std::size_t query_ok{0};
  std::size_t max_frame_bytes{0};
  bool saw_codemode_done{false};
  bool saw_run_finished{false};
  std::string tool_content{};
  std::string tool_error_message{};
  std::string tool_effect{};
};

}  // namespace codemode_error_host_test

TEST_CASE(
    "Host Protocol answers queries with a bounded 16 MiB Script Execution "
    "error") {
  using namespace codemode_error_host_test;

  IsolatedCliEnv cli;
  EventLoop loop;
  const std::string sess_dir = cli.Root() + "/sessions";
  CreateDirectories(sess_dir);

  const std::string huge_script =
      "await tools.write({path: 'effect-kept.txt', content: "
      "'effect-kept-body'});\n"
      "throw new Error('A'.repeat(16 * 1024 * 1024));";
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
              {sse::CodemodeTurn("cm_huge_err", huge_script)});
        }
        if (idx == 1U) {
          return sse::SseResponse({sse::ChatTurn("turn one done")});
        }
        if (idx == 2U) {
          return sse::SseResponse(
              {sse::CodemodeTurn("cm_short_err", short_script)});
        }
        return sse::SseResponse({sse::ChatTurn("all turns done")});
      }};
  REQUIRE(srv.ok());
  cli.WriteConfig(
      R"({"default_model":"oai/test-m","providers":{"oai":{"protocol":"openai_chat_completions","base_url":")" +
      srv.BaseUrl() +
      R"(","models":[{"id":"test-m","context_window":10000000}]}}})");

  {
    HostTestClient client{loop};
    REQUIRE(client.SpawnStdio(
        {"--mode", "host", "--session-dir", sess_dir, "--no-mcp", "--no-hooks",
         "--provider", "oai", "--model", "oai/test-m"},
        cli.Env(), cli.Root()));

    client.SendRequest("init", "initialize", [](json::Writer& w) {
      w.Field("protocol_version", kHostProtocolVersion);
      w.Field("history_projection", "full");
    });
    REQUIRE(WaitForCommandOk(client, "init"));
    bool saw_init_snapshot = false;
    REQUIRE(PumpFrames(
        client, [&] { return saw_init_snapshot; },
        [&](std::string_view line) {
          const auto doc = json::ParseDoc(line);
          if (doc.has_value() && doc->Root().GetString("event") == "snapshot") {
            saw_init_snapshot = true;
          }
        },
        10s));

    client.SendRequest("pol", "set_execution_policy", [](json::Writer& w) {
      w.BeginObject("policy");
      w.Field("preset", "full_access");
      w.EndObject();
    });
    REQUIRE(WaitForCommandOk(client, "pol"));

    client.SendRequest("p1", "submit_prompt", [](json::Writer& w) {
      w.Field("prompt", "run script that throws 16 MiB message");
    });
    REQUIRE(WaitForCommandOk(client, "p1"));

    // Wait until the Codemode script is actively running its nested write so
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

    RunFramesSummary s1;
    const bool turn1_done = PumpFrames(
        client,
        [&] {
          return s1.query_replies == kLiveQueries + 1U && s1.saw_run_finished;
        },
        [&](std::string_view line) {
          s1.max_frame_bytes = std::max(s1.max_frame_bytes, line.size());
          const auto doc = json::ParseDoc(line);
          if (!doc.has_value()) return;
          const auto type = doc->Root().GetString("type").value_or("");
          if (type == "response") {
            const auto id = doc->Root().GetString("id").value_or("");
            if (id.starts_with("live_stats_") || id == "live_meta_snap") {
              ++s1.query_replies;
              if (doc->Root().GetBool("success").value_or(false)) {
                ++s1.query_ok;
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
            s1.saw_codemode_done = true;
            s1.tool_content =
                std::string{rec.GetString("content").value_or("")};
            s1.tool_error_message =
                std::string{rec.GetString("error_message").value_or("")};
            s1.tool_effect = std::string{rec.GetString("effect").value_or("")};
          } else if (kind == "run_finished") {
            s1.saw_run_finished = true;
          }
        });
    CAPTURE(s1.query_replies);
    CAPTURE(s1.query_ok);
    CAPTURE(s1.max_frame_bytes);
    CAPTURE(s1.tool_content.size());
    CAPTURE(s1.tool_error_message.size());
    CAPTURE(s1.tool_content.substr(0U, 80U));
    CHECK(turn1_done);
    CHECK(s1.query_replies == kLiveQueries + 1U);
    CHECK(s1.query_ok == kLiveQueries + 1U);
    CHECK(s1.saw_run_finished);
    CHECK(s1.max_frame_bytes < 131072U);

    REQUIRE(s1.saw_codemode_done);
    CHECK(s1.tool_content.size() < 32768U);
    CHECK(s1.tool_error_message.size() <= kSpecErrorDiagnosticLimitBytes);
    const std::string_view t1_diag = ExtractToolDiagnostic(s1.tool_content);
    CAPTURE(t1_diag.size());
    CHECK(t1_diag.size() <= kSpecErrorDiagnosticLimitBytes);
    CHECK(IsStrictUtf8(t1_diag));
    CHECK(t1_diag.find(kCutNoticeMarker) != std::string_view::npos);
    CHECK(t1_diag.find("codemode.js:") != std::string_view::npos);

    // Effect evidence is independent of the bounded diagnostic.
    CHECK(s1.tool_effect == "took_effect");
    CHECK(s1.tool_content.find("write") != std::string::npos);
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
    const std::string_view model_diag = ExtractToolDiagnostic(tool_text);
    CAPTURE(model_diag.size());
    CHECK(model_diag.size() <= kSpecErrorDiagnosticLimitBytes);
    CHECK(IsStrictUtf8(model_diag));
    CHECK(model_diag.find(kCutNoticeMarker) != std::string_view::npos);
    CHECK(model_diag.find("codemode.js:") != std::string_view::npos);

    // Short errors through the real program keep message and position.
    client.SendRequest("p2", "submit_prompt",
                       [](json::Writer& w) { w.Field("prompt", "short err"); });
    REQUIRE(WaitForCommandOk(client, "p2"));
    bool turn2_finished = false;
    REQUIRE(PumpFrames(
        client, [&] { return turn2_finished; },
        [&](std::string_view line) {
          const auto doc = json::ParseDoc(line);
          if (!doc.has_value() || doc->Root().GetString("event") != "patch") {
            return;
          }
          const auto patch = doc->Root().Find("patch");
          if (patch.IsObject() && patch.GetString("kind") == "run_finished") {
            turn2_finished = true;
          }
        }));
    REQUIRE(turn2_finished);
    REQUIRE(post_bodies.size() >= 4U);
    const auto req3 = ParseJson(post_bodies[3]);
    const auto short_msg = FindToolMessage(req3, "cm_short_err");
    REQUIRE(short_msg.has_value());
    const std::string_view short_text =
        short_msg->GetString("content").value_or("");
    CHECK(short_text.find("short-host-boom") != std::string_view::npos);
    CHECK(short_text.find("codemode.js:2") != std::string_view::npos);
    CHECK(short_text.find(kCutNoticeMarker) == std::string_view::npos);

    // Queries are still answered after both error prompts settle.
    client.SendRequest("final_stats", "get_session_stats");
    CHECK(WaitForCommandOk(client, "final_stats"));

    client.CloseStdin();
    const auto exited = client.WaitForExit(10s);
    CAPTURE(client.Stderr());
    REQUIRE(exited.has_value());
    CHECK(exited->reason == ProcDriver::ExitReason::kExited);
    CHECK(exited->exit_code == 0);
  }
}
