#include "RpcClient.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/cli/RpcMode.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace {

using pike::test::HelloFixturePath;
using pike::test::RpcClient;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFile;

bool IsResponseWithId(const pike::json::Value& doc, std::string_view id) {
  return doc.GetString("type") == "response" && doc.GetString("id") == id;
}

const pike::json::Value* FindResp(const std::vector<pike::json::Value>& docs,
                                  std::string_view id) {
  for (const auto& doc : docs) {
    if (IsResponseWithId(doc, id)) {
      return &doc;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("RPC mode E2E: settings, resource commands, and invalid requests") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  const std::string prompt_path = tmp.Path() + "/prompts/greet.md";
  REQUIRE(pike::test::TryWriteFileWithParents(
      prompt_path, "---\ndescription: Greeting\n---\nHello $1"));
  RpcClient proc(
      {"--mode", "rpc", "--no-session", "--no-mcp"},
      {"PIKE_PROVIDER=mock", "PIKE_CONFIG_DIR=" + tmp.Path(),
       R"(PIKE_MOCK_MODELS=[{"id":"demo","provider":"mock","context_window":128000,"reasoning_levels":["low","medium","high"]}])",
       "HOME=" + tmp.Path()},
      tmp.Path());

  const auto read_through = [&](std::string_view id) {
    auto events = proc.ReadUntil([&](const pike::json::Value& event) {
      return IsResponseWithId(event, id);
    });
    REQUIRE_FALSE(events.empty());
    REQUIRE(IsResponseWithId(events.back(), id));
    return events;
  };

  SUBCASE("session settings change independently and appear in get_state") {
    proc.SendLine(R"({"id":"initial","type":"get_state"})");
    const auto initial = read_through("initial");
    const auto& state = initial.back();
    CHECK(state.GetString("command") == "get_state");
    CHECK(state.GetBool("success") == true);
    const auto& state_data = pike::test::RequireField(state, "data");
    CHECK(state_data.GetBool("isStreaming") == false);
    CHECK(state_data.GetUint64("pendingMessageCount") == 0U);
    CHECK(state_data.GetString("steeringMode") == "one-at-a-time");
    CHECK(state_data.GetString("followUpMode") == "one-at-a-time");
    CHECK(state_data.GetBool("autoCompactionEnabled") == true);

    for (const char* request :
         {R"({"id":"name","type":"set_session_name","name":"RPC Test"})",
          R"({"id":"thinking","type":"set_thinking_level","level":"medium"})",
          R"({"id":"steer","type":"set_steering_mode","mode":"all"})",
          R"({"id":"compact","type":"set_auto_compaction","enabled":false})",
          R"({"id":"settings","type":"get_state"})"}) {
      proc.SendLine(request);
    }
    const auto updates = read_through("settings");
    for (const char* id : {"name", "thinking", "steer", "compact"}) {
      const auto* response = FindResp(updates, id);
      REQUIRE(response != nullptr);
      CHECK(response->GetBool("success") == true);
    }
    const auto& data = pike::test::RequireField(updates.back(), "data");
    CHECK(data.GetString("sessionName") == "RPC Test");
    CHECK(data.GetString("thinkingLevel") == "medium");
    CHECK(data.GetString("steeringMode") == "all");
    CHECK(data.GetString("followUpMode") == "one-at-a-time");
    CHECK(data.GetBool("autoCompactionEnabled") == false);
    for (const std::string_view type :
         {"session_info_changed", "thinking_level_changed"}) {
      CHECK(std::ranges::any_of(updates, [&](const auto& event) {
        return event.GetString("type") == type;
      }));
    }

    proc.SendLine(
        R"({"id":"follow","type":"set_follow_up_mode","mode":"all"})");
    CHECK(read_through("follow").back().GetBool("success") == true);
    proc.SendLine(R"({"id":"follow_state","type":"get_state"})");
    const auto follow_state = read_through("follow_state");
    CHECK(pike::test::RequireField(follow_state.back(), "data")
              .GetString("followUpMode") == "all");
    proc.SendLine(
        R"({"id":"reset_follow","type":"set_follow_up_mode","mode":"one-at-a-time"})");
    CHECK(read_through("reset_follow").back().GetBool("success") == true);
    proc.SendLine(R"({"id":"reset_state","type":"get_state"})");
    const auto reset = read_through("reset_state");
    const auto& reset_data = pike::test::RequireField(reset.back(), "data");
    CHECK(reset_data.GetString("steeringMode") == "all");
    CHECK(reset_data.GetString("followUpMode") == "one-at-a-time");
  }

  SUBCASE("lists the available models, thinking levels, and prompt commands") {
    proc.SendLine(R"({"id":"models","type":"get_available_models"})");
    const auto models = read_through("models");
    CHECK(models.back().GetBool("success") == true);
    const auto* available =
        pike::test::RequireField(models.back(), "data").GetArray("models");
    REQUIRE(available != nullptr);
    REQUIRE(available->size() == 1U);
    CHECK(available->front().GetUint64("contextWindow") == 128000U);
    CHECK_FALSE(available->front().Contains("cost"));

    proc.SendLine(
        R"({"id":"thinking","type":"get_available_thinking_levels"})");
    const auto thinking = read_through("thinking");
    CHECK(thinking.back().GetBool("success") == true);
    const auto* levels_arr =
        pike::test::RequireField(thinking.back(), "data").GetArray("levels");
    REQUIRE(levels_arr != nullptr);
    std::vector<std::string> levels;
    for (const auto& level : *levels_arr) {
      const auto* s = level.AsString();
      REQUIRE(s != nullptr);
      levels.push_back(*s);
    }
    CHECK(levels == std::vector<std::string>{"off", "low", "medium", "high"});

    proc.SendLine(R"({"id":"commands","type":"get_commands"})");
    const auto commands = read_through("commands");
    CHECK(commands.back().GetBool("success") == true);
    const auto* cmd_arr =
        pike::test::RequireField(commands.back(), "data").GetArray("commands");
    REQUIRE(cmd_arr != nullptr);
    CHECK(std::ranges::any_of(*cmd_arr, [&](const auto& command) {
      const auto* source_info = command.Find("sourceInfo");
      return command.GetString("name") == "greet" &&
             command.GetString("description") == "Greeting" &&
             command.GetString("source") == "prompt" &&
             source_info != nullptr &&
             source_info->GetString("path") == prompt_path;
    }));
  }

  SUBCASE("rejects invalid requests without echoing malformed input") {
    for (
        const char* request :
        {R"({"id":"abbreviated","type":"set_thinking_level","level":"med"})",
         R"({"id":"uppercase","type":"set_thinking_level","level":"HIGH"})",
         R"({"id":"bad_queue","type":"set_follow_up_mode","mode":"one_at_a_time"})",
         R"({"id":"unknown","type":"unknown_op"})",
         R"({"type":"extension_ui_response","id":"ui-1","confirmed":true})",
         "not valid json secret-token-xyz",
         R"({"id":"bad_bool","type":"set_auto_compaction","enabled":"yes"})",
         R"({"id":"no_type","type":""})", R"({"id":null,"type":"get_state"})",
         R"({"id":"unsupported","type":"export_html"})"}) {
      proc.SendLine(request);
    }
    const auto responses = read_through("unsupported");
    for (const char* id : {"abbreviated", "uppercase", "bad_queue", "unknown",
                           "no_type", "unsupported"}) {
      const auto* response = FindResp(responses, id);
      REQUIRE(response != nullptr);
      CHECK(response->GetBool("success") == false);
    }
    // extension_ui_response is accepted and ignored without emitting a
    // response frame or disrupting subsequent requests.
    CHECK(FindResp(responses, "ui-1") == nullptr);
    CHECK_FALSE(std::ranges::any_of(responses, [](const auto& event) {
      return event.GetString("id") == "ui-1";
    }));
    CHECK(std::ranges::any_of(responses, [](const auto& event) {
      return event.GetString("command") == "get_state" &&
             event.GetBool("success") == true && !event.Contains("id");
    }));
    CHECK(responses.size() == 9U);
    const auto parse = std::ranges::find_if(responses, [](const auto& event) {
      return event.GetString("type") == "response" &&
             event.GetString("command") == "parse";
    });
    REQUIRE(parse != responses.end());
    CHECK(parse->GetBool("success") == false);
    const auto parse_err = parse->GetString("error");
    REQUIRE(parse_err.has_value());
    CHECK(parse_err->find("secret-token-xyz") == std::string_view::npos);
  }

  const auto [code, err] = proc.CloseStdinAndWait();
  CHECK(code == 0);
  CHECK(err.empty());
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

  const auto prompt = [&](std::string_view setting) {
    proc.SendLine(setting);
    const auto configured = proc.ReadUntil([](const pike::json::Value& event) {
      return IsResponseWithId(event, "retry");
    });
    REQUIRE_FALSE(configured.empty());
    REQUIRE(configured.back().GetBool("success") == true);
    proc.SendLine(R"({"id":"prompt","type":"prompt","message":"try once"})");
    auto events = proc.ReadUntil([](const pike::json::Value& event) {
      return event.GetString("type") == "agent_settled";
    });
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().GetString("type") == "agent_settled");
    return events;
  };
  const auto no_retry_events =
      prompt(R"({"id":"retry","type":"set_auto_retry","enabled":false})");
  CHECK_FALSE(std::ranges::any_of(no_retry_events, [](const auto& event) {
    const auto type = event.GetString("type");
    return type == "auto_retry_start" || type == "auto_retry_end";
  }));
  std::error_code ec;
  CHECK(std::filesystem::is_regular_file(tmp.Path() + "/request-0.json", ec));
  CHECK_FALSE(std::filesystem::exists(tmp.Path() + "/request-1.json", ec));

  const auto retry_events =
      prompt(R"({"id":"retry","type":"set_auto_retry","enabled":true})");
  CHECK(std::filesystem::is_regular_file(tmp.Path() + "/request-2.json", ec));
  std::size_t retry_start_idx = retry_events.size();
  std::size_t retry_end_idx = retry_events.size();
  for (std::size_t i = 0; i < retry_events.size(); ++i) {
    const auto type = retry_events[i].GetString("type");
    if (type == "auto_retry_start" && retry_start_idx == retry_events.size()) {
      retry_start_idx = i;
    } else if (type == "auto_retry_end" &&
               retry_end_idx == retry_events.size()) {
      retry_end_idx = i;
    }
  }
  REQUIRE(retry_start_idx < retry_events.size());
  REQUIRE(retry_end_idx < retry_events.size());
  CHECK(retry_start_idx < retry_end_idx);
  const auto& retry_start = retry_events[retry_start_idx];
  CHECK(retry_start.GetInt64("attempt") == 1);
  CHECK(retry_start.GetInt64("maxAttempts") == 1);
  const auto delay_ms = retry_start.GetInt64("delayMs");
  REQUIRE(delay_ms.has_value());
  CHECK(*delay_ms >= 0);
  CHECK(retry_start.GetString("errorMessage") == "RateLimited");
  const auto& retry_end = retry_events[retry_end_idx];
  CHECK(retry_end.GetBool("success") == false);
  CHECK(retry_end.GetInt64("attempt") == 1);
  const auto final_err = retry_end.GetString("finalError");
  REQUIRE(final_err.has_value());
  CHECK(final_err->find("try again") != std::string_view::npos);
  const auto [code, err] = proc.CloseStdinAndWait();
  CHECK(code == 0);
  CHECK(err.empty());
}

TEST_CASE(
    "RPC mode E2E: prompts stream events, appear in history, and exit cleanly "
    "at EOF") {
  TempDir tmp;
  RpcClient proc({"--mode", "rpc", "--no-session", "--no-mcp"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                  "HOME=" + tmp.Path()},
                 tmp.Path());

  // Prompt emits preflight response first, then full event stream +
  // agent_settled.
  proc.SendLine(R"({"id":"p1","type":"prompt","message":"say hello"})");
  const auto pdocs = proc.ReadUntil([](const pike::json::Value& d) {
    return d.GetString("type") == "agent_settled";
  });
  REQUIRE_FALSE(pdocs.empty());
  CHECK(IsResponseWithId(pdocs.front(), "p1"));
  CHECK(pike::test::RequireField(pdocs.front(), "data")
            .GetString("disposition") == "started");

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
        if (const auto s = ev->GetString("delta")) {
          delta += *s;
        }
      }
    }
  }
  CHECK(saw_start);
  CHECK(saw_entry);
  CHECK(saw_pending);
  CHECK(delta.find("Hello, world") != std::string::npos);
  CHECK(saw_end);

  proc.SendLine(R"({"id":"p2","type":"get_last_assistant_text"})");
  proc.SendLine(R"({"id":"p3","type":"get_messages"})");
  proc.SendLine(R"({"id":"p4","type":"get_state"})");
  const auto q = proc.ReadUntil(
      [](const pike::json::Value& d) { return IsResponseWithId(d, "p4"); });
  const auto* last_text = FindResp(q, "p2");
  REQUIRE(last_text != nullptr);
  CHECK(pike::test::RequireField(*last_text, "data")
            .GetString("text")
            .value_or("")
            .find("Hello, world") != std::string_view::npos);
  const auto* messages = FindResp(q, "p3");
  REQUIRE(messages != nullptr);
  const auto* state = FindResp(q, "p4");
  REQUIRE(state != nullptr);

  // The first prompt adds a system message for Session Genesis.
  const auto* history =
      pike::test::RequireField(*messages, "data").GetArray("messages");
  REQUIRE(history != nullptr);
  CHECK(history->size() == 3U);
  CHECK(pike::test::RequireField(*state, "data").GetUint64("messageCount") ==
        3U);
  if (history->size() == 3U) {
    CHECK((*history)[0].GetString("role") == "system");
    CHECK((*history)[1].GetString("role") == "user");
    CHECK((*history)[2].GetString("role") == "assistant");
  }

  const auto [code, err] = proc.CloseStdinAndWait();
  CHECK(code == 0);
  CHECK(err.empty());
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
    proc.SendLine(
        R"({"id":"b1","type":"bash","command":"printf 'rpc-bash-ok'"})");
    const auto docs = proc.ReadUntil(
        [](const pike::json::Value& d) { return IsResponseWithId(d, "b1"); });
    const auto* b1 = FindResp(docs, "b1");
    REQUIRE(b1 != nullptr);
    CHECK(b1->GetBool("success") == true);
    const auto& b1_data = pike::test::RequireField(*b1, "data");
    CHECK(b1_data.GetInt64("exitCode") == 0);
    CHECK(b1_data.GetString("output").value_or("").find("rpc-bash-ok") !=
          std::string_view::npos);
    CHECK(proc.CloseStdinAndWait().first == 0);
  }

  {
    RpcClient proc(
        {"--agent-dir", agent_dir, "--mode", "rpc", "-c", "--no-mcp"}, env,
        tmp.Path());
    for (const char* cmd : {
             R"({"id":"i0","type":"get_state"})",
             R"({"id":"i1","type":"get_entries"})",
             R"({"id":"i2","type":"get_tree"})",
             R"({"id":"i3","type":"get_messages"})",
             R"({"id":"i4","type":"get_session_stats"})",
         }) {
      proc.SendLine(cmd);
    }
    const auto docs = proc.ReadUntil(
        [](const pike::json::Value& d) { return IsResponseWithId(d, "i4"); });
    const auto* i0 = FindResp(docs, "i0");
    REQUIRE(i0 != nullptr);
    const auto& i0_data = pike::test::RequireField(*i0, "data");
    const std::string orig_session_id{
        i0_data.GetString("sessionId").value_or("")};
    const std::string orig_session_file{
        i0_data.GetString("sessionFile").value_or("")};
    const auto orig_msg_count_opt = i0_data.GetUint64("messageCount");
    REQUIRE(orig_msg_count_opt.has_value());
    const std::uint64_t orig_msg_count = *orig_msg_count_opt;
    REQUIRE_FALSE(orig_session_id.empty());
    REQUIRE_FALSE(orig_session_file.empty());
    CHECK(orig_msg_count >= 1U);

    const auto* i1 = FindResp(docs, "i1");
    REQUIRE(i1 != nullptr);
    const auto* entries =
        pike::test::RequireField(*i1, "data").GetArray("entries");
    REQUIRE(entries != nullptr);
    REQUIRE_FALSE(entries->empty());
    const std::string last_id{entries->back().GetString("id").value_or("")};
    const auto* i2 = FindResp(docs, "i2");
    REQUIRE(i2 != nullptr);
    CHECK(pike::test::RequireField(*i2, "data").GetString("leafId") == last_id);
    const auto* i3 = FindResp(docs, "i3");
    REQUIRE(i3 != nullptr);
    const auto* orig_messages =
        pike::test::RequireField(*i3, "data").GetArray("messages");
    REQUIRE(orig_messages != nullptr);
    REQUIRE_FALSE(orig_messages->empty());
    const auto* i4 = FindResp(docs, "i4");
    REQUIRE(i4 != nullptr);
    CHECK(pike::test::RequireField(*i4, "data")
              .GetUint64("totalMessages")
              .value_or(0U) >= 1U);

    proc.SendLine(R"({"id":"i1b","type":"get_entries","since":")" + last_id +
                  R"("})");
    proc.SendLine(R"({"id":"i5","type":"clone"})");
    proc.SendLine(R"({"id":"i5_state","type":"get_state"})");
    proc.SendLine(R"({"id":"i5_msgs","type":"get_messages"})");
    proc.SendLine(R"({"id":"i6","type":"new_session"})");
    proc.SendLine(R"({"id":"i6_state","type":"get_state"})");
    proc.SendLine(R"({"id":"i6_msgs","type":"get_messages"})");
    proc.SendLine(
        R"({"id":"i7","type":"set_session_name","name":"Fresh RPC"})");
    proc.SendLine(R"({"id":"i8","type":"get_state"})");
    const auto tail = proc.ReadUntil(
        [](const pike::json::Value& d) { return IsResponseWithId(d, "i8"); });
    const auto* i1b = FindResp(tail, "i1b");
    REQUIRE(i1b != nullptr);
    const auto* i1b_entries =
        pike::test::RequireField(*i1b, "data").GetArray("entries");
    REQUIRE(i1b_entries != nullptr);
    CHECK(i1b_entries->empty());
    for (const char* ok : {"i5", "i5_state", "i5_msgs", "i6", "i6_state",
                           "i6_msgs", "i7", "i8"}) {
      const auto* resp = FindResp(tail, ok);
      REQUIRE(resp != nullptr);
      CHECK(resp->GetBool("success") == true);
    }

    // clone produces a distinct persisted session with preserved history.
    CHECK(pike::test::RequireField(*FindResp(tail, "i5"), "data")
              .GetBool("cancelled") == false);
    const auto& clone_state =
        pike::test::RequireField(*FindResp(tail, "i5_state"), "data");
    const std::string cloned_session_id{
        clone_state.GetString("sessionId").value_or("")};
    const std::string cloned_session_file{
        clone_state.GetString("sessionFile").value_or("")};
    CHECK_FALSE(cloned_session_id.empty());
    CHECK(cloned_session_id != orig_session_id);
    CHECK_FALSE(cloned_session_file.empty());
    CHECK(cloned_session_file != orig_session_file);
    CHECK(clone_state.GetUint64("messageCount") == orig_msg_count);
    const std::string cloned_msgs_raw =
        pike::json::Write(pike::test::RequireField(
            pike::test::RequireField(*FindResp(tail, "i5_msgs"), "data"),
            "messages"));
    CHECK(cloned_msgs_raw.find("rpc-bash-ok") != std::string::npos);

    // new_session switches to a fresh session identity with empty history.
    CHECK(pike::test::RequireField(*FindResp(tail, "i6"), "data")
              .GetBool("cancelled") == false);
    const auto& fresh_state =
        pike::test::RequireField(*FindResp(tail, "i6_state"), "data");
    const std::string fresh_session_id{
        fresh_state.GetString("sessionId").value_or("")};
    CHECK_FALSE(fresh_session_id.empty());
    CHECK(fresh_session_id != orig_session_id);
    CHECK(fresh_session_id != cloned_session_id);
    CHECK(fresh_state.GetUint64("messageCount") == 0U);
    const auto* i6_msgs =
        pike::test::RequireField(*FindResp(tail, "i6_msgs"), "data")
            .GetArray("messages");
    REQUIRE(i6_msgs != nullptr);
    CHECK(i6_msgs->empty());

    const auto& named_state =
        pike::test::RequireField(*FindResp(tail, "i8"), "data");
    CHECK(named_state.GetString("sessionId") == fresh_session_id);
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
    pike::frontend::SessionChannel::Options opts;
    opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
    opts.tools.no_mcp = true;
    opts.offline = true;
    auto ch_res = pike::frontend::SessionChannel::Open(std::move(opts));
    REQUIRE(ch_res.has_value());
    auto ch = std::move(*ch_res);

    std::vector<pike::json::Value> emitted;
    pike::cli::RpcSessionHost host(*ch, [&](std::string_view line) {
      emitted.push_back(pike::test::ParseJson(line));
    });
    host.Start();
    host.HandleLine(R"({"id":"c1","type":"compact"})");
    int count = 0;
    for (const auto& d : emitted) {
      if (IsResponseWithId(d, "c1")) {
        ++count;
        CHECK(d.GetBool("success") == false);
      }
    }
    CHECK(count == 1);

    // Re-entrant destruction during a command response stops further delivery.
    {
      std::unique_ptr<pike::cli::RpcSessionHost> h;
      bool destroyed = false;
      int callbacks_after_destroy = 0;
      h = std::make_unique<pike::cli::RpcSessionHost>(
          *ch, [&](std::string_view line) {
            if (destroyed) {
              ++callbacks_after_destroy;
              return;
            }
            const auto d = pike::test::ParseJson(line);
            if (IsResponseWithId(d, "d1")) {
              destroyed = true;
              h.reset();
            }
          });
      h->Start();
      h->HandleLine(R"({"id":"d1","type":"get_state"})");
      CHECK(destroyed);
      CHECK(h == nullptr);
      CHECK(callbacks_after_destroy == 0);
      CHECK(ch->Snapshot().settled());
    }

    // Re-entrant destruction during a live prompt event stream stops further
    // host callbacks while allowing the underlying session to settle cleanly.
    {
      std::unique_ptr<pike::cli::RpcSessionHost> h;
      bool destroyed = false;
      int callbacks_after_destroy = 0;
      h = std::make_unique<pike::cli::RpcSessionHost>(
          *ch, [&](std::string_view line) {
            if (destroyed) {
              ++callbacks_after_destroy;
              return;
            }
            const auto d = pike::test::ParseJson(line);
            const auto type = d.GetString("type");
            if (type.has_value() && *type != "response") {
              destroyed = true;
              h.reset();
            }
          });
      h->Start();
      h->HandleLine(R"({"id":"d2","type":"prompt","message":"hi"})");
      CHECK(destroyed);
      CHECK(h == nullptr);
      CHECK(callbacks_after_destroy == 0);
      CHECK(ch->Snapshot().settled());
    }
  }

  SUBCASE("concurrent abort commands all receive responses") {
    TempDir script_dir;
    REQUIRE(TryWriteFile(
        script_dir.Path() + "/turn-0.sse",
        "data: {\"id\":\"c0\",\"choices\":[{\"index\":0,\"delta\":{\"role\":"
        "\"assistant\",\"tool_calls\":[{\"index\":0,\"id\":\"tc_s\",\"type\":"
        "\"function\",\"function\":{\"name\":\"bash\",\"arguments\":"
        "\"{\\\"command\\\":\\\"sleep "
        "5\\\"}\"}}]},\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"c0\",\"choices\":[{\"index\":0,\"delta\":{},"
        "\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n"));
    ScopedEnv prov("PIKE_PROVIDER", "mock");
    ScopedEnv sse_dir("PIKE_MOCK_SSE_DIR", script_dir.Path());

    pike::frontend::SessionChannel::Options opts;
    opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
    opts.tools.no_mcp = true;
    opts.offline = true;
    auto ch_res = pike::frontend::SessionChannel::Open(std::move(opts));
    REQUIRE(ch_res.has_value());
    auto ch = std::move(*ch_res);

    std::vector<pike::json::Value> emitted;
    const pike::OpId done_op = ch->Loop().CreateOp();
    pike::cli::RpcSessionHost host(*ch, [&](std::string_view line) {
      emitted.push_back(pike::test::ParseJson(line));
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
      const auto* r = FindResp(emitted, id);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == true);
      CHECK(r->GetString("command") == "abort");
    }
    bool saw_aborted = false;
    for (const auto& d : emitted) {
      if (d.GetString("type") == "agent_settled" &&
          d.GetBool("aborted") == true) {
        saw_aborted = true;
      }
    }
    CHECK(saw_aborted);
  }
}

TEST_CASE(
    "RPC mode E2E: read text and image carry body-free details in events and "
    "get_messages") {
  pike::test::E2eWorkspace fx;
  REQUIRE(TryWriteFile(fx.workspace.Path() + "/notes.txt",
                       "unique-rpc-body-secret\nline-two\nline-three\n"));
  const std::string png{
      "\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR\x00\x00\x00\x02\x00\x00\x00\x02"
      "\x08\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01IDAT\x00\x00\x00"
      "\x00\x00\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  REQUIRE(TryWriteFile(fx.workspace.Path() + "/dot.png", png));
  // Independent known base64 prefix of the 8-byte PNG signature
  // (\x89PNG\r\n\x1a\n).
  constexpr std::string_view kPngBase64Prefix = "iVBORw0KGgo";

  REQUIRE(TryWriteFile(
      fx.scripts.Path() + "/turn-0.sse",
      "data: {\"id\":\"r0\",\"choices\":[{\"index\":0,\"delta\":{\"role\":"
      "\"assistant\",\"tool_calls\":[{\"index\":0,\"id\":\"rpc_txt\",\"type\":"
      "\"function\",\"function\":{\"name\":\"read\",\"arguments\":"
      "\"{\\\"path\\\":\\\"notes.txt\\\",\\\"limit\\\":2}\"}},{\"index\":1,"
      "\"id\":\"rpc_img\",\"type\":\"function\",\"function\":{\"name\":"
      "\"read\","
      "\"arguments\":\"{\\\"path\\\":\\\"dot.png\\\"}\"}}]},\"finish_reason\":"
      "null}]}\n\n"
      "data: {\"id\":\"r0\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n"));
  REQUIRE(TryWriteFile(
      fx.scripts.Path() + "/turn-1.sse",
      "data: {\"id\":\"r1\",\"choices\":[{\"index\":0,\"delta\":{\"role\":"
      "\"assistant\",\"content\":\"All read.\"},\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"r1\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n"));

  RpcClient proc(
      {"--mode", "rpc", "--no-session"},
      {"PIKE_PROVIDER=mock",
       R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
       "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
       "PIKE_SESSION_DIR=" + fx.sessions.Path()},
      fx.workspace.Path());
  proc.SendLine(R"({"id":"p1","type":"prompt","message":"read both"})");
  const auto run_docs = proc.ReadUntil([](const pike::json::Value& d) {
    return d.GetString("type") == "agent_settled";
  });
  proc.SendLine(R"({"id":"m1","type":"get_messages"})");
  const auto msg_docs = proc.ReadUntil(
      [](const pike::json::Value& d) { return d.GetString("id") == "m1"; });
  CHECK(proc.CloseStdinAndWait().first == 0);

  auto verify = [&](std::string_view cid, const pike::json::Value& det) {
    REQUIRE(det.IsObject());
    const std::string raw = pike::json::Write(det);
    CHECK(raw.find("unique-rpc-body-secret") == std::string::npos);
    CHECK(raw.find(kPngBase64Prefix) == std::string::npos);
    CHECK(det.GetString("file_kind") == "regular");
    const auto page_hash = det.GetString("page_hash");
    REQUIRE(page_hash.has_value());
    CHECK(page_hash->size() == 16U);
    if (cid == "rpc_txt") {
      CHECK(det.GetString("page_stop") == "line_limit_reached");
      const auto* next_read = det.Find("next_read");
      REQUIRE(next_read != nullptr);
      CHECK(next_read->GetInt64("offset") == 3);
    } else {
      CHECK_FALSE(det.Contains("data"));
      const auto& img_meta = pike::test::RequireField(det, "image_meta");
      CHECK(img_meta.GetString("mime_type") == "image/png");
      CHECK(img_meta.GetUint64("width") == 2U);
    }
  };

  int checked = 0;
  for (const auto& d : run_docs) {
    if (d.GetString("type") == "tool_execution_end") {
      const auto cid = d.GetString("toolCallId");
      REQUIRE(cid.has_value());
      verify(*cid, pike::test::RequireField(
                       pike::test::RequireField(d, "result"), "details"));
      ++checked;
    }
  }
  for (const auto& d : msg_docs) {
    if (d.GetString("id") == "m1") {
      const auto* msgs =
          pike::test::RequireField(d, "data").GetArray("messages");
      REQUIRE(msgs != nullptr);
      for (const auto& m : *msgs) {
        if (m.GetString("role") == "toolResult") {
          const auto cid = m.GetString("toolCallId");
          REQUIRE(cid.has_value());
          verify(*cid, pike::test::RequireField(m, "details"));
          ++checked;
        }
      }
    }
  }
  CHECK(checked == 4);
}

TEST_CASE(
    "RPC mode E2E: clients can observe and stop background jobs "
    "while the session accepts commands") {
  TempDir work;
  TempDir sse_dir;
  TempDir state_dir;
  REQUIRE(!work.Path().empty());
  REQUIRE(!sse_dir.Path().empty());
  REQUIRE(!state_dir.Path().empty());

  const std::string turn0 =
      "data: {\"id\":\"chatcmpl-bg-0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_bg_rpc\",\"type\":"
      "\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"echo rpc-bg-started; sleep 10\\\","
      "\\\"background\\\":true}\"}}]},"
      "\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn1 =
      "data: {\"id\":\"chatcmpl-bg-1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Launched background job.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";

  {
    std::ofstream f0(sse_dir.Path() + "/turn-0.sse");
    f0 << turn0;
    std::ofstream f1(sse_dir.Path() + "/turn-1.sse");
    f1 << turn1;
  }

  RpcClient proc({"--mode", "rpc", "--no-session"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + sse_dir.Path(),
                  "PIKE_STATE_DIR=" + state_dir.Path()},
                 work.Path());

  proc.SendLine(R"({"id":"p1","type":"prompt","message":"launch bg"})");
  auto run_docs = proc.ReadUntil(
      [](const pike::json::Value& doc) {
        return doc.GetString("type") == "agent_settled";
      },
      10000);

  REQUIRE_FALSE(run_docs.empty());
  REQUIRE(run_docs.back().GetString("type") == "agent_settled");

  SUBCASE("a detached job is reported while the prompt run is settled") {
    bool saw_bg_started = false;
    for (const pike::json::Value& doc : run_docs) {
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

    // Query state while bg_1 is running: turn_settled is true, quiescent is
    // false, and active_background_jobs contains bg_1.
    proc.SendLine(R"({"id":"s1","type":"get_state"})");
    auto state_docs = proc.ReadUntil(
        [](const pike::json::Value& doc) {
          return IsResponseWithId(doc, "s1");
        },
        5000);
    REQUIRE(!state_docs.empty());
    const pike::json::Value& state_resp = state_docs.back();
    REQUIRE(state_resp.GetBool("success") == true);
    const auto& state_data = pike::test::RequireField(state_resp, "data");
    CHECK(state_data.GetBool("turn_settled") == true);
    CHECK(state_data.GetBool("quiescent") == false);
    const auto* active_jobs = state_data.GetArray("active_background_jobs");
    REQUIRE(active_jobs != nullptr);
    REQUIRE(active_jobs->size() == 1U);
    CHECK((*active_jobs)[0].GetString("job_id") == "bg_1");
  }

  SUBCASE(
      "stopping a job emits a completion event and makes the session "
      "quiescent") {
    // Stop bg_1 via RPC stop_background_job command.
    proc.SendLine(
        R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
    auto stop_docs = proc.ReadUntil(
        [](const pike::json::Value& doc) {
          return doc.GetString("type") == "background_job_finished";
        },
        10000);
    REQUIRE(!stop_docs.empty());
    const pike::json::Value& fin = stop_docs.back();
    CHECK(fin.GetString("job_id") == "bg_1");
    CHECK(fin.GetBool("stopped_by_request") == true);
    const auto* fin_details = fin.Find("details");
    REQUIRE(fin_details != nullptr);
    REQUIRE(fin_details->IsObject());
    CHECK(fin_details->Contains("execution_stop"));
    CHECK_FALSE(fin_details->Contains("output"));

    // State is now quiescent.
    proc.SendLine(R"({"id":"s2","type":"get_state"})");
    auto state2_docs = proc.ReadUntil(
        [](const pike::json::Value& doc) {
          return IsResponseWithId(doc, "s2");
        },
        5000);
    REQUIRE(!state2_docs.empty());
    const auto& state2_data =
        pike::test::RequireField(state2_docs.back(), "data");
    CHECK(state2_data.GetBool("quiescent") == true);
    const auto* jobs2 = state2_data.GetArray("active_background_jobs");
    REQUIRE(jobs2 != nullptr);
    CHECK(jobs2->empty());
  }

  auto [rc, err_text] = proc.CloseStdinAndWait();
  INFO("stderr=" << err_text);
  CHECK(rc == 0);
}

TEST_CASE(
    "RPC mode E2E: codemode streams live progress in tool_execution_update "
    "partialResult.details with zero orphan nested tool events") {
  using pike::tools::codemode::CodemodeDetailsWire;
  using pike::tools::codemode::CodemodeProgressWire;

  TempDir work;
  TempDir sse_dir;
  TempDir state_dir;
  REQUIRE(
      TryWriteFile(work.Path() + "/rpc_secret.txt", "SECRET_RPC_DISK_BODY"));

  const std::string code_args =
      pike::json::Write(pike::json::Value::MakeObject({
          {"code",
           "const a = await tools.read({ path: 'rpc_secret.txt' });\n"
           "const b = await tools.bash({ command: 'cat rpc_secret.txt' });\n"
           "return 'RPC_FINAL_BODY:' + a.trim() + ':' + b.output.trim();\n"},
      }));

  const std::string escaped_args = pike::json::QuoteString(code_args);
  const std::string turn0 =
      "data: {\"id\":\"chatcmpl-cm-0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"tc_rpc_cm\",\"type\":\"function\","
      "\"function\":{\"name\":\"codemode\",\"arguments\":" +
      escaped_args +
      "}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn1 =
      "data: {\"id\":\"chatcmpl-cm-1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"RPC codemode complete.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(TryWriteFile(sse_dir.Path() + "/turn-0.sse", turn0));
  REQUIRE(TryWriteFile(sse_dir.Path() + "/turn-1.sse", turn1));

  RpcClient proc({"--mode", "rpc", "--no-session", "--no-mcp"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + sse_dir.Path(),
                  "PIKE_STATE_DIR=" + state_dir.Path()},
                 work.Path());

  proc.SendLine(R"({"id":"p_cm","type":"prompt","message":"run codemode"})");
  auto docs = proc.ReadUntil([](const pike::json::Value& doc) {
    return doc.GetString("type") == "agent_settled";
  });
  REQUIRE_FALSE(docs.empty());
  REQUIRE(docs.back().GetString("type") == "agent_settled");

  std::vector<std::string> started_tools;
  std::vector<std::string> ended_tools;
  std::vector<CodemodeProgressWire> progress_updates;
  std::optional<CodemodeDetailsWire> terminal_details;

  for (const pike::json::Value& d : docs) {
    const auto type_opt = d.GetString("type");
    if (!type_opt.has_value()) {
      continue;
    }
    const std::string_view type = *type_opt;
    if (type == "tool_execution_start") {
      const auto tn = d.GetString("toolName");
      REQUIRE(tn.has_value());
      started_tools.emplace_back(*tn);
    } else if (type == "tool_execution_update") {
      CHECK(d.GetString("toolCallId") == "tc_rpc_cm");
      CHECK(d.GetString("toolName") == "codemode");
      const auto& partial = pike::test::RequireField(d, "partialResult");
      REQUIRE(partial.IsObject());
      const auto* partial_content = partial.GetArray("content");
      REQUIRE(partial_content != nullptr);
      CHECK(partial_content->empty());
      const auto& det_val = pike::test::RequireField(partial, "details");
      const std::string det_raw = pike::json::Write(det_val);
      CHECK(det_raw.find("SECRET_RPC_DISK_BODY") == std::string::npos);
      CHECK(det_raw.find("RPC_FINAL_BODY") == std::string::npos);
      progress_updates.push_back(
          pike::test::ParseCodemodeProgressValue(det_val));
    } else if (type == "tool_execution_end") {
      const auto tn = d.GetString("toolName");
      REQUIRE(tn.has_value());
      ended_tools.emplace_back(*tn);
      CHECK(d.GetString("toolCallId") == "tc_rpc_cm");
      CHECK(d.GetBool("isError") == false);
      const auto& det_val = pike::test::RequireField(
          pike::test::RequireField(d, "result"), "details");
      const std::string det_raw = pike::json::Write(det_val);
      CHECK(det_raw.find("SECRET_RPC_DISK_BODY") == std::string::npos);
      CHECK(det_raw.find("RPC_FINAL_BODY") == std::string::npos);
      terminal_details = pike::test::ParseCodemodeDetailsValue(det_val);
    }
  }

  CHECK(started_tools == std::vector<std::string>{"codemode"});
  CHECK(ended_tools == std::vector<std::string>{"codemode"});
  REQUIRE(progress_updates.size() >= 2U);
  if (!progress_updates.empty()) {
    const auto& last = progress_updates.back();
    CHECK(last.nested_calls_total == 2U);
    CHECK(last.nested_calls_running == 0U);
    CHECK(last.nested_calls_ok == 2U);
    REQUIRE(last.calls.size() == 2U);
    CHECK(last.calls[0].name == "read");
    CHECK(last.calls[1].name == "bash");
  }
  REQUIRE(terminal_details.has_value());
  if (terminal_details.has_value()) {
    CHECK(terminal_details->script_stop == "completed");
    CHECK(terminal_details->nested_calls_total == 2U);
    CHECK(terminal_details->nested_calls_ok == 2U);
    REQUIRE(terminal_details->calls.size() == 2U);
    CHECK(terminal_details->calls[0].name == "read");
    CHECK(terminal_details->calls[1].name == "bash");
  }

  auto [rc, err_text] = proc.CloseStdinAndWait();
  INFO("stderr=" << err_text);
  CHECK(rc == 0);
}

TEST_CASE(
    "RPC mode E2E: resolves wire protocol metadata via ModelRuntime without "
    "private fallbacks") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  RpcClient proc(
      {"--mode", "rpc", "--no-session", "--no-mcp"},
      {"PIKE_PROVIDER=mock", "PIKE_CONFIG_DIR=" + tmp.Path() + "/config",
       "PIKE_DATA_DIR=" + tmp.Path() + "/data",
       "PIKE_STATE_DIR=" + tmp.Path() + "/state",
       R"(PIKE_MOCK_MODELS=[{"id":"claude-demo","provider":"anthropic","context_window":200000},{"id":"gpt-demo","provider":"openai","context_window":128000},{"id":"gemini-demo","provider":"gemini","context_window":1000000},{"id":"legacy-google","provider":"google","context_window":64000}])",
       "HOME=" + tmp.Path()},
      tmp.Path());

  const auto read_through = [&](std::string_view id) {
    auto events = proc.ReadUntil([&](const pike::json::Value& event) {
      return IsResponseWithId(event, id);
    });
    REQUIRE_FALSE(events.empty());
    REQUIRE(IsResponseWithId(events.back(), id));
    return events;
  };

  proc.SendLine(R"({"id":"models","type":"get_available_models"})");
  const auto models_resp = read_through("models");
  REQUIRE(models_resp.back().GetBool("success") == true);
  const auto* models =
      pike::test::RequireField(models_resp.back(), "data").GetArray("models");
  REQUIRE(models != nullptr);
  REQUIRE(models->size() == 4U);

  auto find_model = [&](std::string_view id) -> const pike::json::Value* {
    for (const auto& m : *models) {
      if (m.GetString("id") == id) {
        return &m;
      }
    }
    return nullptr;
  };

  const auto* anth = find_model("claude-demo");
  REQUIRE(anth != nullptr);
  CHECK(anth->GetString("api") == "anthropic-messages");
  CHECK(anth->GetString("baseUrl") == "https://api.anthropic.com");

  const auto* oai = find_model("gpt-demo");
  REQUIRE(oai != nullptr);
  CHECK(oai->GetString("api") == "openai-responses");
  CHECK(oai->GetString("baseUrl") == "https://api.openai.com");

  const auto* gem = find_model("gemini-demo");
  REQUIRE(gem != nullptr);
  CHECK(gem->GetString("api") == "google-generative-ai");
  CHECK(gem->GetString("baseUrl") ==
        "https://generativelanguage.googleapis.com");

  // Unconfigured non-preset "google" provider must NOT use a hardcoded
  // CLI-private fallback to "google-generative-ai".
  const auto* google = find_model("legacy-google");
  REQUIRE(google != nullptr);
  CHECK(google->GetString("api") == "openai-completions");
  CHECK(google->GetString("baseUrl") == "");

  proc.SendLine(
      R"({"id":"set","type":"set_model","provider":"gemini","modelId":"gemini-demo"})");
  const auto set_resp = read_through("set");
  REQUIRE(set_resp.back().GetBool("success") == true);
  CHECK(pike::test::RequireField(set_resp.back(), "data").GetString("api") ==
        "google-generative-ai");

  proc.SendLine(R"({"id":"state","type":"get_state"})");
  const auto state_resp = read_through("state");
  REQUIRE(state_resp.back().GetBool("success") == true);
  const auto& state_model = pike::test::RequireField(
      pike::test::RequireField(state_resp.back(), "data"), "model");
  CHECK(state_model.GetString("id") == "gemini-demo");
  CHECK(state_model.GetString("api") == "google-generative-ai");

  auto [rc, err_text] = proc.CloseStdinAndWait();
  INFO("stderr=" << err_text);
  CHECK(rc == 0);
}
