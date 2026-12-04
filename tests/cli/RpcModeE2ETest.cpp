#include "RpcClient.hpp"
#include "TestDsl.hpp"
#include "pike/cli/RpcMode.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::CheckContainsNone;
using pike::test::E2eWorkspace;
using pike::test::FindRpcResponse;
using pike::test::HelloFixturePath;
using pike::test::IsolatedCliEnv;
using pike::test::IsRpcResponseWithId;
using pike::test::Make2x2Png;
using pike::test::ParseJson;
using pike::test::RequireField;
using pike::test::RpcClient;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFile;
using pike::test::TryWriteFileWithParents;
using pike::test::VerifyCodemodeEventStream;
using pike::test::VerifyReadToolDetails;
using pike::test::sse::BashTurn;
using pike::test::sse::ChatTurn;
using pike::test::sse::CodemodeTurn;
using pike::test::sse::ToolCallTurn;
using pike::test::sse::WriteTurns;

std::unique_ptr<pike::frontend::SessionChannel> OpenInMemoryMockChannel() {
  pike::frontend::SessionChannel::Options opts;
  opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  opts.tools.no_mcp = true;
  opts.offline = true;
  auto ch = pike::frontend::SessionChannel::Open(std::move(opts));
  REQUIRE(ch.has_value());
  return std::move(*ch);
}

}  // namespace

TEST_CASE("RPC mode E2E: settings, resource commands, and invalid requests") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  const std::string prompt_path = tmp.Path() + "/prompts/greet.md";
  REQUIRE(TryWriteFileWithParents(prompt_path,
                                  "---\ndescription: Greeting\n---\nHello $1"));
  RpcClient proc(
      {"--mode", "rpc", "--no-session", "--no-mcp"},
      {"PIKE_PROVIDER=mock", "PIKE_CONFIG_DIR=" + tmp.Path(),
       R"(PIKE_MOCK_MODELS=[{"id":"demo","provider":"mock","context_window":128000,"reasoning_levels":["low","medium","high"]}])",
       "HOME=" + tmp.Path()},
      tmp.Path());

  SUBCASE("session settings change independently and appear in get_state") {
    const auto state =
        proc.Request(R"({"id":"initial","type":"get_state"})", "initial");
    CHECK(state.GetString("command") == "get_state");
    CHECK(state.GetBool("success") == true);
    const auto& sd = RequireField(state, "data");
    CHECK(sd.GetBool("isStreaming") == false);
    CHECK(sd.GetUint64("pendingMessageCount") == 0U);
    CHECK(sd.GetString("steeringMode") == "one-at-a-time");
    CHECK(sd.GetString("followUpMode") == "one-at-a-time");
    CHECK(sd.GetBool("autoCompactionEnabled") == true);

    proc.SendLines({
        R"({"id":"name","type":"set_session_name","name":"RPC Test"})",
        R"({"id":"thinking","type":"set_thinking_level","level":"medium"})",
        R"({"id":"steer","type":"set_steering_mode","mode":"all"})",
        R"({"id":"compact","type":"set_auto_compaction","enabled":false})",
        R"({"id":"settings","type":"get_state"})",
    });
    const auto updates = proc.ReadThroughId("settings");
    for (const char* id : {"name", "thinking", "steer", "compact"}) {
      CAPTURE(id);
      const auto* r = FindRpcResponse(updates, id);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == true);
    }
    const auto& data = RequireField(updates.back(), "data");
    CHECK(data.GetString("sessionName") == "RPC Test");
    CHECK(data.GetString("thinkingLevel") == "medium");
    CHECK(data.GetString("steeringMode") == "all");
    CHECK(data.GetString("followUpMode") == "one-at-a-time");
    CHECK(data.GetBool("autoCompactionEnabled") == false);
    for (std::string_view type :
         {"session_info_changed", "thinking_level_changed"}) {
      CAPTURE(type);
      CHECK(std::ranges::any_of(
          updates, [&](const auto& e) { return e.GetString("type") == type; }));
    }

    CHECK(proc.Request(
                  R"({"id":"follow","type":"set_follow_up_mode","mode":"all"})",
                  "follow")
              .GetBool("success") == true);
    CHECK(
        RequireField(proc.Request(R"({"id":"follow_state","type":"get_state"})",
                                  "follow_state"),
                     "data")
            .GetString("followUpMode") == "all");
    CHECK(
        proc.Request(
                R"({"id":"reset_follow","type":"set_follow_up_mode","mode":"one-at-a-time"})",
                "reset_follow")
            .GetBool("success") == true);
    const auto reset = proc.Request(
        R"({"id":"reset_state","type":"get_state"})", "reset_state");
    const auto& reset_data = RequireField(reset, "data");
    CHECK(reset_data.GetString("steeringMode") == "all");
    CHECK(reset_data.GetString("followUpMode") == "one-at-a-time");
  }

  SUBCASE("lists the available models, thinking levels, and prompt commands") {
    const auto models = proc.Request(
        R"({"id":"models","type":"get_available_models"})", "models");
    CHECK(models.GetBool("success") == true);
    const auto* available = RequireField(models, "data").GetArray("models");
    REQUIRE(available != nullptr);
    REQUIRE(available->size() == 1U);
    CHECK(available->front().GetUint64("contextWindow") == 128000U);
    CHECK_FALSE(available->front().Contains("cost"));

    const auto thinking = proc.Request(
        R"({"id":"thinking","type":"get_available_thinking_levels"})",
        "thinking");
    CHECK(thinking.GetBool("success") == true);
    const auto* levels_arr = RequireField(thinking, "data").GetArray("levels");
    REQUIRE(levels_arr != nullptr);
    std::vector<std::string> levels;
    for (const auto& lv : *levels_arr) {
      const auto* s = lv.AsString();
      REQUIRE(s != nullptr);
      levels.push_back(*s);
    }
    CHECK(levels == std::vector<std::string>{"off", "low", "medium", "high"});

    const auto commands =
        proc.Request(R"({"id":"commands","type":"get_commands"})", "commands");
    CHECK(commands.GetBool("success") == true);
    const auto* cmd_arr = RequireField(commands, "data").GetArray("commands");
    REQUIRE(cmd_arr != nullptr);
    CHECK(std::ranges::any_of(*cmd_arr, [&](const auto& cmd) {
      const auto* si = cmd.Find("sourceInfo");
      return cmd.GetString("name") == "greet" &&
             cmd.GetString("description") == "Greeting" &&
             cmd.GetString("source") == "prompt" && si != nullptr &&
             si->GetString("path") == prompt_path;
    }));
  }

  SUBCASE("rejects invalid requests without echoing malformed input") {
    proc.SendLines({
        R"({"id":"abbreviated","type":"set_thinking_level","level":"med"})",
        R"({"id":"uppercase","type":"set_thinking_level","level":"HIGH"})",
        R"({"id":"bad_queue","type":"set_follow_up_mode","mode":"one_at_a_time"})",
        R"({"id":"unknown","type":"unknown_op"})",
        R"({"type":"extension_ui_response","id":"ui-1","confirmed":true})",
        "not valid json secret-token-xyz",
        R"({"id":"bad_bool","type":"set_auto_compaction","enabled":"yes"})",
        R"({"id":"no_type","type":""})",
        R"({"id":null,"type":"get_state"})",
        R"({"id":"unsupported","type":"export_html"})",
    });
    const auto responses = proc.ReadThroughId("unsupported");
    for (const char* id : {"abbreviated", "uppercase", "bad_queue", "unknown",
                           "no_type", "unsupported"}) {
      CAPTURE(id);
      const auto* r = FindRpcResponse(responses, id);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == false);
    }
    CHECK(FindRpcResponse(responses, "ui-1") == nullptr);
    CHECK_FALSE(std::ranges::any_of(
        responses, [](const auto& e) { return e.GetString("id") == "ui-1"; }));
    CHECK(std::ranges::any_of(responses, [](const auto& e) {
      return e.GetString("command") == "get_state" &&
             e.GetBool("success") == true && !e.Contains("id");
    }));
    CHECK(responses.size() == 9U);
    const auto parse = std::ranges::find_if(responses, [](const auto& e) {
      return e.GetString("type") == "response" &&
             e.GetString("command") == "parse";
    });
    REQUIRE(parse != responses.end());
    CHECK(parse->GetBool("success") == false);
    const auto parse_err = parse->GetString("error");
    REQUIRE(parse_err.has_value());
    CHECK(parse_err->find("secret-token-xyz") == std::string_view::npos);
  }

  proc.CloseCleanly();
}

TEST_CASE(
    "RPC mode E2E: automatic retry controls whether transient failures are "
    "retried") {
  TempDir tmp;
  RpcClient proc({"--mode", "rpc", "--no-session", "--no-mcp"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:try again",
                  "PIKE_RECOVERY_MAX_RETRIES=1",
                  "PIKE_MOCK_CAPTURE_DIR=" + tmp.Path(), "HOME=" + tmp.Path()},
                 tmp.Path());

  auto prompt = [&](std::string_view setting) {
    REQUIRE(proc.Request(setting, "retry").GetBool("success") == true);
    proc.SendLine(R"({"id":"prompt","type":"prompt","message":"try once"})");
    return proc.ReadUntilType("agent_settled");
  };

  const auto no_retry =
      prompt(R"({"id":"retry","type":"set_auto_retry","enabled":false})");
  CHECK_FALSE(std::ranges::any_of(no_retry, [](const auto& e) {
    const auto t = e.GetString("type");
    return t == "auto_retry_start" || t == "auto_retry_end";
  }));
  std::error_code ec;
  CHECK(std::filesystem::is_regular_file(tmp.Path() + "/request-0.json", ec));
  CHECK_FALSE(std::filesystem::exists(tmp.Path() + "/request-1.json", ec));

  const auto retry =
      prompt(R"({"id":"retry","type":"set_auto_retry","enabled":true})");
  CHECK(std::filesystem::is_regular_file(tmp.Path() + "/request-2.json", ec));
  std::size_t start_idx = retry.size(), end_idx = retry.size();
  for (std::size_t i = 0; i < retry.size(); ++i) {
    const auto t = retry[i].GetString("type");
    if (t == "auto_retry_start" && start_idx == retry.size()) start_idx = i;
    if (t == "auto_retry_end" && end_idx == retry.size()) end_idx = i;
  }
  REQUIRE(start_idx < retry.size());
  REQUIRE(end_idx < retry.size());
  CHECK(start_idx < end_idx);
  const auto& rs = retry[start_idx];
  CHECK(rs.GetInt64("attempt") == 1);
  CHECK(rs.GetInt64("maxAttempts") == 1);
  const auto delay_ms = rs.GetInt64("delayMs");
  REQUIRE(delay_ms.has_value());
  CHECK(*delay_ms >= 0);
  CHECK(rs.GetString("errorMessage") == "RateLimited");
  const auto& re = retry[end_idx];
  CHECK(re.GetBool("success") == false);
  CHECK(re.GetInt64("attempt") == 1);
  const auto final_err = re.GetString("finalError");
  REQUIRE(final_err.has_value());
  CHECK(final_err->find("try again") != std::string_view::npos);
  proc.CloseCleanly();
}

TEST_CASE(
    "RPC mode E2E: prompts stream events, appear in history, and exit cleanly "
    "at EOF") {
  TempDir tmp;
  RpcClient proc({"--mode", "rpc", "--no-session", "--no-mcp"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                  "HOME=" + tmp.Path()},
                 tmp.Path());

  proc.SendLine(R"({"id":"p1","type":"prompt","message":"say hello"})");
  const auto pdocs = proc.ReadUntilType("agent_settled");
  CHECK(IsRpcResponseWithId(pdocs.front(), "p1"));
  CHECK(RequireField(pdocs.front(), "data").GetString("disposition") ==
        "started");

  bool saw_start = false, saw_entry = false, saw_pending = false,
       saw_end = false;
  std::string delta;
  for (const auto& d : pdocs) {
    const auto t = d.GetString("type");
    saw_start = saw_start || t == "agent_start";
    saw_entry = saw_entry || t == "entry_appended";
    saw_end = saw_end || t == "agent_end";
    if (t == "message_start") {
      const auto* msg = d.Find("message");
      if (msg != nullptr && msg->GetString("role") == "assistant" &&
          msg->GetString("stopReason") == "pending") {
        saw_pending = true;
      }
    } else if (t == "message_update") {
      const auto* ev = d.Find("assistantMessageEvent");
      if (ev != nullptr && ev->GetString("type") == "text_delta") {
        if (const auto s = ev->GetString("delta")) delta += *s;
      }
    }
  }
  CHECK(saw_start);
  CHECK(saw_entry);
  CHECK(saw_pending);
  CHECK(delta.find("Hello, world") != std::string::npos);
  CHECK(saw_end);

  proc.SendLines({
      R"({"id":"p2","type":"get_last_assistant_text"})",
      R"({"id":"p3","type":"get_messages"})",
      R"({"id":"p4","type":"get_state"})",
  });
  const auto q = proc.ReadThroughId("p4");
  const auto* last_text = FindRpcResponse(q, "p2");
  REQUIRE(last_text != nullptr);
  CHECK(RequireField(*last_text, "data")
            .GetString("text")
            .value_or("")
            .find("Hello, world") != std::string_view::npos);
  const auto* messages = FindRpcResponse(q, "p3");
  REQUIRE(messages != nullptr);
  const auto* state = FindRpcResponse(q, "p4");
  REQUIRE(state != nullptr);

  const auto* history = RequireField(*messages, "data").GetArray("messages");
  REQUIRE(history != nullptr);
  REQUIRE(history->size() == 3U);
  CHECK(RequireField(*state, "data").GetUint64("messageCount") == 3U);
  CHECK((*history)[0].GetString("role") == "system");
  CHECK((*history)[1].GetString("role") == "user");
  CHECK((*history)[2].GetString("role") == "assistant");
  proc.CloseCleanly();
}

TEST_CASE(
    "RPC mode E2E: persisted bash, get_entries, get_tree, stats, clone, "
    "new_session") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  const std::string agent_dir = tmp.Path() + "/agent";
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                     "HOME=" + tmp.Path()};

  {
    RpcClient proc({"--agent-dir", agent_dir, "--mode", "rpc", "--no-mcp"}, env,
                   tmp.Path());
    const auto b1 = proc.Request(
        R"({"id":"b1","type":"bash","command":"printf 'rpc-bash-ok'"})", "b1");
    CHECK(b1.GetBool("success") == true);
    const auto& b1_data = RequireField(b1, "data");
    CHECK(b1_data.GetInt64("exitCode") == 0);
    CHECK(b1_data.GetString("output").value_or("").find("rpc-bash-ok") !=
          std::string_view::npos);
    CHECK(proc.CloseStdinAndWait().first == 0);
  }

  {
    RpcClient proc(
        {"--agent-dir", agent_dir, "--mode", "rpc", "-c", "--no-mcp"}, env,
        tmp.Path());
    proc.SendLines({
        R"({"id":"i0","type":"get_state"})",
        R"({"id":"i1","type":"get_entries"})",
        R"({"id":"i2","type":"get_tree"})",
        R"({"id":"i3","type":"get_messages"})",
        R"({"id":"i4","type":"get_session_stats"})",
    });
    const auto docs = proc.ReadThroughId("i4");
    const auto* i0 = FindRpcResponse(docs, "i0");
    REQUIRE(i0 != nullptr);
    const auto& i0_data = RequireField(*i0, "data");
    const std::string orig_id{i0_data.GetString("sessionId").value_or("")};
    const std::string orig_file{i0_data.GetString("sessionFile").value_or("")};
    const auto orig_count = i0_data.GetUint64("messageCount");
    REQUIRE(orig_count.has_value());
    REQUIRE_FALSE(orig_id.empty());
    REQUIRE_FALSE(orig_file.empty());
    CHECK(*orig_count >= 1U);

    const auto* i1 = FindRpcResponse(docs, "i1");
    REQUIRE(i1 != nullptr);
    const auto* entries = RequireField(*i1, "data").GetArray("entries");
    REQUIRE(entries != nullptr);
    REQUIRE_FALSE(entries->empty());
    const std::string last_id{entries->back().GetString("id").value_or("")};
    const auto* i2 = FindRpcResponse(docs, "i2");
    REQUIRE(i2 != nullptr);
    CHECK(RequireField(*i2, "data").GetString("leafId") == last_id);
    const auto* i3 = FindRpcResponse(docs, "i3");
    REQUIRE(i3 != nullptr);
    const auto* orig_msgs = RequireField(*i3, "data").GetArray("messages");
    REQUIRE(orig_msgs != nullptr);
    REQUIRE_FALSE(orig_msgs->empty());
    const auto* i4 = FindRpcResponse(docs, "i4");
    REQUIRE(i4 != nullptr);
    CHECK(RequireField(*i4, "data").GetUint64("totalMessages").value_or(0U) >=
          1U);

    proc.SendLine(R"({"id":"i1b","type":"get_entries","since":")" + last_id +
                  R"("})");
    proc.SendLines({
        R"({"id":"i5","type":"clone"})",
        R"({"id":"i5_state","type":"get_state"})",
        R"({"id":"i5_msgs","type":"get_messages"})",
        R"({"id":"i6","type":"new_session"})",
        R"({"id":"i6_state","type":"get_state"})",
        R"({"id":"i6_msgs","type":"get_messages"})",
        R"({"id":"i7","type":"set_session_name","name":"Fresh RPC"})",
        R"({"id":"i8","type":"get_state"})",
    });
    const auto tail = proc.ReadThroughId("i8");
    const auto* i1b = FindRpcResponse(tail, "i1b");
    REQUIRE(i1b != nullptr);
    const auto* i1b_entries = RequireField(*i1b, "data").GetArray("entries");
    REQUIRE(i1b_entries != nullptr);
    CHECK(i1b_entries->empty());
    for (const char* ok : {"i5", "i5_state", "i5_msgs", "i6", "i6_state",
                           "i6_msgs", "i7", "i8"}) {
      CAPTURE(ok);
      const auto* r = FindRpcResponse(tail, ok);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == true);
    }

    CHECK(RequireField(*FindRpcResponse(tail, "i5"), "data")
              .GetBool("cancelled") == false);
    const auto& clone_state =
        RequireField(*FindRpcResponse(tail, "i5_state"), "data");
    const std::string cloned_id{
        clone_state.GetString("sessionId").value_or("")};
    const std::string cloned_file{
        clone_state.GetString("sessionFile").value_or("")};
    CHECK_FALSE(cloned_id.empty());
    CHECK(cloned_id != orig_id);
    CHECK_FALSE(cloned_file.empty());
    CHECK(cloned_file != orig_file);
    CHECK(clone_state.GetUint64("messageCount") == *orig_count);
    CHECK(pike::json::Write(
              RequireField(
                  RequireField(*FindRpcResponse(tail, "i5_msgs"), "data"),
                  "messages"))
              .find("rpc-bash-ok") != std::string::npos);

    CHECK(RequireField(*FindRpcResponse(tail, "i6"), "data")
              .GetBool("cancelled") == false);
    const auto& fresh_state =
        RequireField(*FindRpcResponse(tail, "i6_state"), "data");
    const std::string fresh_id{fresh_state.GetString("sessionId").value_or("")};
    CHECK_FALSE(fresh_id.empty());
    CHECK(fresh_id != orig_id);
    CHECK(fresh_id != cloned_id);
    CHECK(fresh_state.GetUint64("messageCount") == 0U);
    const auto* i6_msgs =
        RequireField(*FindRpcResponse(tail, "i6_msgs"), "data")
            .GetArray("messages");
    REQUIRE(i6_msgs != nullptr);
    CHECK(i6_msgs->empty());

    const auto& named_state =
        RequireField(*FindRpcResponse(tail, "i8"), "data");
    CHECK(named_state.GetString("sessionId") == fresh_id);
    CHECK(named_state.GetString("sessionName") == "Fresh RPC");
    CHECK(named_state.GetUint64("messageCount") == 0U);
    CHECK(proc.CloseStdinAndWait().first == 0);
  }
}

TEST_CASE(
    "RpcSessionHost: compact failure, re-entrant destruction safety, and "
    "concurrent abort") {
  SUBCASE("compact error and re-entrant destruction safety") {
    ScopedEnv prov("PIKE_PROVIDER", "mock");
    ScopedEnv sse("PIKE_MOCK_SSE", HelloFixturePath());
    auto ch = OpenInMemoryMockChannel();

    std::vector<pike::json::Value> emitted;
    pike::cli::RpcSessionHost host(*ch, [&](std::string_view line) {
      emitted.push_back(ParseJson(line));
    });
    host.Start();
    host.HandleLine(R"({"id":"c1","type":"compact"})");
    int count = 0;
    for (const auto& d : emitted) {
      if (IsRpcResponseWithId(d, "c1")) {
        ++count;
        CHECK(d.GetBool("success") == false);
      }
    }
    CHECK(count == 1);

    struct ReentrantCase {
      const char* name;
      const char* line;
      bool on_non_response;
    };
    for (const auto& tc : std::array<ReentrantCase, 2>{{
             {"during command response", R"({"id":"d1","type":"get_state"})",
              false},
             {"during prompt event stream",
              R"({"id":"d2","type":"prompt","message":"hi"})", true},
         }}) {
      CAPTURE(tc.name);
      std::unique_ptr<pike::cli::RpcSessionHost> h;
      bool destroyed = false;
      int callbacks_after_destroy = 0;
      h = std::make_unique<pike::cli::RpcSessionHost>(
          *ch, [&](std::string_view line) {
            if (destroyed) {
              ++callbacks_after_destroy;
              return;
            }
            const auto d = ParseJson(line);
            const auto type = d.GetString("type");
            const bool trigger = tc.on_non_response
                                     ? (type.has_value() && *type != "response")
                                     : IsRpcResponseWithId(d, "d1");
            if (trigger) {
              destroyed = true;
              h.reset();
            }
          });
      h->Start();
      h->HandleLine(tc.line);
      CHECK(destroyed);
      CHECK(h == nullptr);
      CHECK(callbacks_after_destroy == 0);
      CHECK(ch->Snapshot().settled());
    }
  }

  SUBCASE("concurrent abort commands all receive responses") {
    TempDir script_dir;
    WriteTurns(script_dir.Path(),
               std::array{BashTurn("tc_s", R"({"command":"sleep 5"})")});
    ScopedEnv prov("PIKE_PROVIDER", "mock");
    ScopedEnv sse_dir("PIKE_MOCK_SSE_DIR", script_dir.Path());
    auto ch = OpenInMemoryMockChannel();

    std::vector<pike::json::Value> emitted;
    const pike::OpId done_op = ch->Loop().CreateOp();
    pike::cli::RpcSessionHost host(*ch, [&](std::string_view line) {
      emitted.push_back(ParseJson(line));
    });
    host.SetOnIdle([&]() { ch->Loop().Complete(done_op); });
    host.Start();

    host.HandleLine(R"({"id":"p_abort","type":"prompt","message":"sleep"})");
    REQUIRE_FALSE(host.IsIdle());
    host.HandleLine(R"({"id":"a1","type":"abort"})");
    host.HandleLine(R"({"id":"a2","type":"abort"})");
    if (!host.IsIdle()) {
      REQUIRE(ch->Loop()
                  .RunUntil(done_op,
                            pike::EventLoop::Now() + std::chrono::seconds{5})
                  .has_value());
    }
    for (const char* id : {"a1", "a2"}) {
      CAPTURE(id);
      const auto* r = FindRpcResponse(emitted, id);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == true);
      CHECK(r->GetString("command") == "abort");
    }
    CHECK(std::ranges::any_of(emitted, [](const auto& d) {
      return d.GetString("type") == "agent_settled" &&
             d.GetBool("aborted") == true;
    }));
  }
}

TEST_CASE(
    "RPC mode E2E: read text and image carry body-free details in events and "
    "get_messages") {
  E2eWorkspace fx;
  REQUIRE(TryWriteFile(fx.workspace.Path() + "/notes.txt",
                       "unique-rpc-body-secret\nline-two\nline-three\n"));
  REQUIRE(TryWriteFile(fx.workspace.Path() + "/dot.png", Make2x2Png()));

  WriteTurns(
      fx.scripts.Path(),
      std::array{
          ToolCallTurn({{.id = "rpc_txt",
                         .name = "read",
                         .arguments = R"({"path":"notes.txt","limit":2})"},
                        {.id = "rpc_img",
                         .name = "read",
                         .arguments = R"({"path":"dot.png"})"}}),
          ChatTurn("All read."),
      });

  RpcClient proc(
      {"--mode", "rpc", "--no-session"},
      {"PIKE_PROVIDER=mock",
       R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
       "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
       "PIKE_SESSION_DIR=" + fx.sessions.Path()},
      fx.workspace.Path());
  proc.SendLine(R"({"id":"p1","type":"prompt","message":"read both"})");
  const auto run_docs = proc.ReadUntilType("agent_settled");
  const auto msg_resp =
      proc.Request(R"({"id":"m1","type":"get_messages"})", "m1");
  CHECK(proc.CloseStdinAndWait().first == 0);

  auto verify = [&](std::string_view cid, const pike::json::Value& det) {
    VerifyReadToolDetails(cid, det, "rpc_txt", "unique-rpc-body-secret", 3,
                          /*check_extended=*/true);
  };

  int checked = 0;
  for (const auto& d : run_docs) {
    if (d.GetString("type") == "tool_execution_end") {
      const auto cid = d.GetString("toolCallId");
      REQUIRE(cid.has_value());
      verify(*cid, RequireField(RequireField(d, "result"), "details"));
      ++checked;
    }
  }
  const auto* msgs = RequireField(msg_resp, "data").GetArray("messages");
  REQUIRE(msgs != nullptr);
  for (const auto& m : *msgs) {
    if (m.GetString("role") == "toolResult") {
      const auto cid = m.GetString("toolCallId");
      REQUIRE(cid.has_value());
      verify(*cid, RequireField(m, "details"));
      ++checked;
    }
  }
  CHECK(checked == 4);
}

TEST_CASE(
    "RPC mode E2E: clients can observe and stop background jobs "
    "while the session accepts commands") {
  TempDir work, sse_dir, state_dir;
  REQUIRE(!work.Path().empty());
  REQUIRE(!sse_dir.Path().empty());
  REQUIRE(!state_dir.Path().empty());

  WriteTurns(
      sse_dir.Path(),
      std::array{
          BashTurn(
              "call_bg_rpc",
              R"({"command":"echo rpc-bg-started; sleep 10","background":true})"),
          ChatTurn("Launched background job."),
      });

  RpcClient proc({"--mode", "rpc", "--no-session"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + sse_dir.Path(),
                  "PIKE_STATE_DIR=" + state_dir.Path()},
                 work.Path());

  proc.SendLine(R"({"id":"p1","type":"prompt","message":"launch bg"})");
  const auto run_docs = proc.ReadUntilType("agent_settled", 10000);

  SUBCASE("a detached job is reported while the prompt run is settled") {
    bool saw_bg_started = false;
    for (const auto& doc : run_docs) {
      if (doc.GetString("type") == "background_job_started") {
        saw_bg_started = true;
        CHECK(doc.GetString("job_id") == "bg_1");
        CHECK(doc.GetBool("running") == true);
        CHECK(doc.Contains("display_command"));
        CHECK(doc.Contains("started_ms"));
        CHECK(doc.Contains("spill_path"));
      }
    }
    CHECK(saw_bg_started);

    const auto state_resp =
        proc.Request(R"({"id":"s1","type":"get_state"})", "s1");
    REQUIRE(state_resp.GetBool("success") == true);
    const auto& sd = RequireField(state_resp, "data");
    CHECK(sd.GetBool("turn_settled") == true);
    CHECK(sd.GetBool("quiescent") == false);
    const auto* active_jobs = sd.GetArray("active_background_jobs");
    REQUIRE(active_jobs != nullptr);
    REQUIRE(active_jobs->size() == 1U);
    CHECK((*active_jobs)[0].GetString("job_id") == "bg_1");
  }

  SUBCASE(
      "stopping a job emits a completion event and makes the session "
      "quiescent") {
    proc.SendLine(
        R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
    const auto stop_docs = proc.ReadUntilType("background_job_finished", 10000);
    const auto& fin = stop_docs.back();
    CHECK(fin.GetString("job_id") == "bg_1");
    CHECK(fin.GetBool("stopped_by_request") == true);
    const auto* fin_details = fin.Find("details");
    REQUIRE(fin_details != nullptr);
    REQUIRE(fin_details->IsObject());
    CHECK(fin_details->Contains("execution_stop"));
    CHECK_FALSE(fin_details->Contains("output"));

    const auto s2_resp =
        proc.Request(R"({"id":"s2","type":"get_state"})", "s2");
    const auto& s2_data = RequireField(s2_resp, "data");
    CHECK(s2_data.GetBool("quiescent") == true);
    const auto* jobs2 = s2_data.GetArray("active_background_jobs");
    REQUIRE(jobs2 != nullptr);
    CHECK(jobs2->empty());
  }

  proc.CloseCleanly(/*require_empty_stderr=*/false);
}

TEST_CASE(
    "RPC mode E2E: codemode streams live progress in tool_execution_update "
    "partialResult.details with zero orphan nested tool events") {
  TempDir work, sse_dir, state_dir;
  REQUIRE(
      TryWriteFile(work.Path() + "/rpc_secret.txt", "SECRET_RPC_DISK_BODY"));
  WriteTurns(
      sse_dir.Path(),
      std::array{
          CodemodeTurn(
              "tc_rpc_cm",
              "const a = await tools.read({ path: 'rpc_secret.txt' });\n"
              "const b = await tools.bash({ command: 'cat rpc_secret.txt' });\n"
              "return 'RPC_FINAL_BODY:' + a.trim() + ':' + b.output.trim();\n"),
          ChatTurn("RPC codemode complete."),
      });

  RpcClient proc({"--mode", "rpc", "--no-session", "--no-mcp"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + sse_dir.Path(),
                  "PIKE_STATE_DIR=" + state_dir.Path()},
                 work.Path());
  proc.SendLine(R"({"id":"p_cm","type":"prompt","message":"run codemode"})");
  const auto docs = proc.ReadUntilType("agent_settled");
  VerifyCodemodeEventStream(docs, "tc_rpc_cm",
                            {"SECRET_RPC_DISK_BODY", "RPC_FINAL_BODY"});
  proc.CloseCleanly(/*require_empty_stderr=*/false);
}

TEST_CASE(
    "RPC mode E2E: resolves wire protocol metadata via ModelRuntime without "
    "private fallbacks") {
  IsolatedCliEnv cli;
  REQUIRE_FALSE(cli.Root().empty());
  RpcClient proc(
      {"--mode", "rpc", "--no-session", "--no-mcp"},
      cli.Env(
          {"PIKE_PROVIDER=mock",
           R"(PIKE_MOCK_MODELS=[{"id":"claude-demo","provider":"anthropic","context_window":200000},{"id":"gpt-demo","provider":"openai","context_window":128000},{"id":"gemini-demo","provider":"gemini","context_window":1000000},{"id":"legacy-google","provider":"google","context_window":64000}])"}),
      cli.Root());

  const auto models_resp = proc.Request(
      R"({"id":"models","type":"get_available_models"})", "models");
  REQUIRE(models_resp.GetBool("success") == true);
  const auto* models = RequireField(models_resp, "data").GetArray("models");
  REQUIRE(models != nullptr);
  REQUIRE(models->size() == 4U);

  struct ProtoRow {
    const char* id;
    const char* api;
    const char* base_url;
  };
  for (const auto& row : std::array<ProtoRow, 4>{{
           {"claude-demo", "anthropic-messages", "https://api.anthropic.com"},
           {"gpt-demo", "openai-responses", "https://api.openai.com"},
           {"gemini-demo", "google-generative-ai",
            "https://generativelanguage.googleapis.com"},
           {"legacy-google", "openai-completions", ""},
       }}) {
    CAPTURE(row.id);
    const auto it = std::ranges::find_if(
        *models, [&](const auto& m) { return m.GetString("id") == row.id; });
    REQUIRE(it != models->end());
    CHECK(it->GetString("api") == row.api);
    CHECK(it->GetString("baseUrl") == row.base_url);
  }

  const auto set_resp = proc.Request(
      R"({"id":"set","type":"set_model","provider":"gemini","modelId":"gemini-demo"})",
      "set");
  REQUIRE(set_resp.GetBool("success") == true);
  CHECK(RequireField(set_resp, "data").GetString("api") ==
        "google-generative-ai");

  const auto state_resp =
      proc.Request(R"({"id":"state","type":"get_state"})", "state");
  REQUIRE(state_resp.GetBool("success") == true);
  const auto& state_model =
      RequireField(RequireField(state_resp, "data"), "model");
  CHECK(state_model.GetString("id") == "gemini-demo");
  CHECK(state_model.GetString("api") == "google-generative-ai");
  proc.CloseCleanly(/*require_empty_stderr=*/false);
}
