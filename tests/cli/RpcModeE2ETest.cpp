#include "RpcClient.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/cli/RpcMode.hpp"
#include "pike/frontend/SessionChannel.hpp"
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

bool IsResponseWithId(const glz::generic& doc, std::string_view id) {
  if (!doc.is_object()) {
    return false;
  }
  const auto& obj = doc.get_object();
  const auto t = obj.find("type");
  const auto i = obj.find("id");
  return t != obj.end() && t->second.is_string() &&
         t->second.get_string() == "response" && i != obj.end() &&
         i->second.is_string() && i->second.get_string() == id;
}

const glz::generic* FindResp(const std::vector<glz::generic>& docs,
                             std::string_view id) {
  for (const auto& doc : docs) {
    if (IsResponseWithId(doc, id)) {
      return &doc;
    }
  }
  return nullptr;
}

std::vector<glz::generic_u64> ReadU64Until(
    RpcClient& proc, const std::function<bool(const glz::generic_u64&)>& pred) {
  std::vector<glz::generic_u64> docs;
  const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (std::chrono::steady_clock::now() < dl) {
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                         dl - std::chrono::steady_clock::now())
                         .count();
    if (rem <= 0) {
      break;
    }
    auto line = proc.ReadNextLine(static_cast<int>(rem));
    if (!line.has_value()) {
      break;
    }
    glz::generic_u64 doc{};
    REQUIRE(!glz::read_json(doc, *line));
    const bool done = pred(doc);
    docs.push_back(std::move(doc));
    if (done) {
      break;
    }
  }
  return docs;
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
    auto events = proc.ReadUntil(
        [&](const glz::generic& event) { return IsResponseWithId(event, id); });
    REQUIRE_FALSE(events.empty());
    REQUIRE(IsResponseWithId(events.back(), id));
    return events;
  };

  SUBCASE("session settings change independently and appear in get_state") {
    proc.SendLine(R"({"id":"initial","type":"get_state"})");
    const auto initial = read_through("initial");
    const auto& state = initial.back();
    CHECK(state["command"].get_string() == "get_state");
    CHECK(state["success"].get_boolean());
    CHECK_FALSE(state["data"]["isStreaming"].get_boolean());
    CHECK(state["data"]["pendingMessageCount"].get_number() == 0.0);
    CHECK(state["data"]["steeringMode"].get_string() == "one-at-a-time");
    CHECK(state["data"]["followUpMode"].get_string() == "one-at-a-time");
    CHECK(state["data"]["autoCompactionEnabled"].get_boolean());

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
      CHECK((*response)["success"].get_boolean());
    }
    const auto& data = updates.back()["data"];
    CHECK(data["sessionName"].get_string() == "RPC Test");
    CHECK(data["thinkingLevel"].get_string() == "medium");
    CHECK(data["steeringMode"].get_string() == "all");
    CHECK(data["followUpMode"].get_string() == "one-at-a-time");
    CHECK_FALSE(data["autoCompactionEnabled"].get_boolean());
    for (const std::string_view type :
         {"session_info_changed", "thinking_level_changed"}) {
      CHECK(std::ranges::any_of(updates, [&](const auto& event) {
        return event["type"].get_string() == type;
      }));
    }

    proc.SendLine(
        R"({"id":"follow","type":"set_follow_up_mode","mode":"all"})");
    CHECK(read_through("follow").back()["success"].get_boolean());
    proc.SendLine(R"({"id":"follow_state","type":"get_state"})");
    CHECK(read_through("follow_state")
              .back()["data"]["followUpMode"]
              .get_string() == "all");
    proc.SendLine(
        R"({"id":"reset_follow","type":"set_follow_up_mode","mode":"one-at-a-time"})");
    CHECK(read_through("reset_follow").back()["success"].get_boolean());
    proc.SendLine(R"({"id":"reset_state","type":"get_state"})");
    const auto reset = read_through("reset_state");
    CHECK(reset.back()["data"]["steeringMode"].get_string() == "all");
    CHECK(reset.back()["data"]["followUpMode"].get_string() == "one-at-a-time");
  }

  SUBCASE("lists the available models, thinking levels, and prompt commands") {
    proc.SendLine(R"({"id":"models","type":"get_available_models"})");
    const auto models = read_through("models");
    CHECK(models.back()["success"].get_boolean());
    const auto& available = models.back()["data"]["models"].get_array();
    REQUIRE(available.size() == 1);
    CHECK(available.front()["contextWindow"].get_number() == 128000);
    CHECK_FALSE(available.front().contains("cost"));

    proc.SendLine(
        R"({"id":"thinking","type":"get_available_thinking_levels"})");
    const auto thinking = read_through("thinking");
    CHECK(thinking.back()["success"].get_boolean());
    std::vector<std::string> levels;
    for (const auto& level : thinking.back()["data"]["levels"].get_array()) {
      levels.push_back(level.get_string());
    }
    CHECK(levels == std::vector<std::string>{"off", "low", "medium", "high"});

    proc.SendLine(R"({"id":"commands","type":"get_commands"})");
    const auto commands = read_through("commands");
    CHECK(commands.back()["success"].get_boolean());
    CHECK(std::ranges::any_of(
        commands.back()["data"]["commands"].get_array(),
        [&](const auto& command) {
          return command["name"].get_string() == "greet" &&
                 command["description"].get_string() == "Greeting" &&
                 command["source"].get_string() == "prompt" &&
                 command["sourceInfo"]["path"].get_string() == prompt_path;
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
         R"({"id":"unsupported","type":"export_html"})"}) {
      proc.SendLine(request);
    }
    const auto responses = read_through("unsupported");
    for (const char* id :
         {"abbreviated", "uppercase", "bad_queue", "unknown", "unsupported"}) {
      const auto* response = FindResp(responses, id);
      REQUIRE(response != nullptr);
      CHECK_FALSE((*response)["success"].get_boolean());
    }
    // extension_ui_response is accepted and ignored without emitting a
    // response frame or disrupting subsequent requests.
    CHECK(FindResp(responses, "ui-1") == nullptr);
    CHECK_FALSE(std::ranges::any_of(responses, [](const auto& event) {
      return event.is_object() && event.contains("id") &&
             event["id"].is_string() && event["id"].get_string() == "ui-1";
    }));
    CHECK(responses.size() == 6U);
    const auto parse = std::ranges::find_if(responses, [](const auto& event) {
      return event["type"].get_string() == "response" &&
             event["command"].get_string() == "parse";
    });
    REQUIRE(parse != responses.end());
    CHECK_FALSE((*parse)["success"].get_boolean());
    CHECK((*parse)["error"].get_string().find("secret-token-xyz") ==
          std::string::npos);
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
    const auto configured = proc.ReadUntil([](const glz::generic& event) {
      return IsResponseWithId(event, "retry");
    });
    REQUIRE_FALSE(configured.empty());
    REQUIRE(configured.back()["success"].get_boolean());
    proc.SendLine(R"({"id":"prompt","type":"prompt","message":"try once"})");
    auto events = proc.ReadUntil([](const glz::generic& event) {
      return event["type"].get_string() == "agent_settled";
    });
    REQUIRE_FALSE(events.empty());
    CHECK(events.back()["type"].get_string() == "agent_settled");
    return events;
  };
  const auto no_retry_events =
      prompt(R"({"id":"retry","type":"set_auto_retry","enabled":false})");
  CHECK_FALSE(std::ranges::any_of(no_retry_events, [](const auto& event) {
    const std::string& type = event["type"].get_string();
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
    const std::string& type = retry_events[i]["type"].get_string();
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
  CHECK(retry_start["attempt"].get_number() == 1.0);
  CHECK(retry_start["maxAttempts"].get_number() == 1.0);
  CHECK(retry_start["delayMs"].get_number() >= 0.0);
  CHECK(retry_start["errorMessage"].get_string() == "RateLimited");
  const auto& retry_end = retry_events[retry_end_idx];
  CHECK_FALSE(retry_end["success"].get_boolean());
  CHECK(retry_end["attempt"].get_number() == 1.0);
  CHECK(retry_end["finalError"].get_string().find("try again") !=
        std::string::npos);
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
  const auto pdocs = proc.ReadUntil([](const glz::generic& d) {
    return d.is_object() && d["type"].get_string() == "agent_settled";
  });
  REQUIRE_FALSE(pdocs.empty());
  CHECK(IsResponseWithId(pdocs.front(), "p1"));
  CHECK(pdocs.front()["data"]["disposition"].get_string() == "started");

  bool saw_start = false, saw_entry = false, saw_pending = false,
       saw_end = false;
  std::string delta;
  for (const auto& d : pdocs) {
    const std::string& t = d["type"].get_string();
    saw_start = saw_start || t == "agent_start";
    saw_entry = saw_entry || t == "entry_appended";
    saw_end = saw_end || t == "agent_end";
    if (t == "message_start" &&
        d["message"]["role"].get_string() == "assistant" &&
        d["message"]["stopReason"].get_string() == "pending") {
      saw_pending = true;
    } else if (t == "message_update" && d.contains("assistantMessageEvent") &&
               d["assistantMessageEvent"]["type"].get_string() ==
                   "text_delta") {
      delta += d["assistantMessageEvent"]["delta"].get_string();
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
      [](const glz::generic& d) { return IsResponseWithId(d, "p4"); });
  const auto* last_text = FindResp(q, "p2");
  REQUIRE(last_text != nullptr);
  CHECK((*last_text)["data"]["text"].get_string().find("Hello, world") !=
        std::string::npos);
  const auto* messages = FindResp(q, "p3");
  REQUIRE(messages != nullptr);
  const auto* state = FindResp(q, "p4");
  REQUIRE(state != nullptr);

  // The first prompt adds a system message for Session Genesis.
  const auto& history = (*messages)["data"]["messages"].get_array();
  CHECK(history.size() == 3);
  CHECK((*state)["data"]["messageCount"].get_number() == 3);
  if (history.size() == 3) {
    CHECK(history[0]["role"].get_string() == "system");
    CHECK(history[1]["role"].get_string() == "user");
    CHECK(history[2]["role"].get_string() == "assistant");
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
        [](const glz::generic& d) { return IsResponseWithId(d, "b1"); });
    const auto* b1 = FindResp(docs, "b1");
    REQUIRE(b1 != nullptr);
    CHECK((*b1)["success"].get_boolean());
    CHECK((*b1)["data"]["exitCode"].get_number() == 0.0);
    CHECK((*b1)["data"]["output"].get_string().find("rpc-bash-ok") !=
          std::string::npos);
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
        [](const glz::generic& d) { return IsResponseWithId(d, "i4"); });
    const auto* i0 = FindResp(docs, "i0");
    REQUIRE(i0 != nullptr);
    const std::string orig_session_id = (*i0)["data"]["sessionId"].get_string();
    const std::string orig_session_file =
        (*i0)["data"]["sessionFile"].get_string();
    const double orig_msg_count = (*i0)["data"]["messageCount"].get_number();
    REQUIRE_FALSE(orig_session_id.empty());
    REQUIRE_FALSE(orig_session_file.empty());
    CHECK(orig_msg_count >= 1.0);

    const auto& entries =
        (*FindResp(docs, "i1"))["data"]["entries"].get_array();
    REQUIRE_FALSE(entries.empty());
    const std::string last_id = entries.back()["id"].get_string();
    CHECK((*FindResp(docs, "i2"))["data"]["leafId"].get_string() == last_id);
    const auto& orig_messages =
        (*FindResp(docs, "i3"))["data"]["messages"].get_array();
    REQUIRE_FALSE(orig_messages.empty());
    CHECK((*FindResp(docs, "i4"))["data"]["totalMessages"].get_number() >= 1.0);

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
        [](const glz::generic& d) { return IsResponseWithId(d, "i8"); });
    CHECK((*FindResp(tail, "i1b"))["data"]["entries"].get_array().empty());
    for (const char* ok : {"i5", "i5_state", "i5_msgs", "i6", "i6_state",
                           "i6_msgs", "i7", "i8"}) {
      const auto* resp = FindResp(tail, ok);
      REQUIRE(resp != nullptr);
      CHECK((*resp)["success"].get_boolean());
    }

    // clone produces a distinct persisted session with preserved history.
    CHECK_FALSE((*FindResp(tail, "i5"))["data"]["cancelled"].get_boolean());
    const auto& clone_state = (*FindResp(tail, "i5_state"))["data"];
    const std::string cloned_session_id = clone_state["sessionId"].get_string();
    const std::string cloned_session_file =
        clone_state["sessionFile"].get_string();
    CHECK_FALSE(cloned_session_id.empty());
    CHECK(cloned_session_id != orig_session_id);
    CHECK_FALSE(cloned_session_file.empty());
    CHECK(cloned_session_file != orig_session_file);
    CHECK(clone_state["messageCount"].get_number() == orig_msg_count);
    std::string cloned_msgs_raw;
    REQUIRE(!glz::write_json((*FindResp(tail, "i5_msgs"))["data"]["messages"],
                             cloned_msgs_raw));
    CHECK(cloned_msgs_raw.find("rpc-bash-ok") != std::string::npos);

    // new_session switches to a fresh session identity with empty history.
    CHECK_FALSE((*FindResp(tail, "i6"))["data"]["cancelled"].get_boolean());
    const auto& fresh_state = (*FindResp(tail, "i6_state"))["data"];
    const std::string fresh_session_id = fresh_state["sessionId"].get_string();
    CHECK_FALSE(fresh_session_id.empty());
    CHECK(fresh_session_id != orig_session_id);
    CHECK(fresh_session_id != cloned_session_id);
    CHECK(fresh_state["messageCount"].get_number() == 0.0);
    CHECK((*FindResp(tail, "i6_msgs"))["data"]["messages"].get_array().empty());

    const auto& named_state = (*FindResp(tail, "i8"))["data"];
    CHECK(named_state["sessionId"].get_string() == fresh_session_id);
    CHECK(named_state["sessionName"].get_string() == "Fresh RPC");
    CHECK(named_state["messageCount"].get_number() == 0.0);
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

    std::vector<glz::generic> emitted;
    pike::cli::RpcSessionHost host(*ch, [&](std::string_view line) {
      glz::generic d{};
      REQUIRE(!glz::read_json(d, line));
      emitted.push_back(std::move(d));
    });
    host.Start();
    host.HandleLine(R"({"id":"c1","type":"compact"})");
    int count = 0;
    for (const auto& d : emitted) {
      if (IsResponseWithId(d, "c1")) {
        ++count;
        CHECK_FALSE(d["success"].get_boolean());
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
            glz::generic d{};
            REQUIRE(!glz::read_json(d, line));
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
            glz::generic d{};
            REQUIRE(!glz::read_json(d, line));
            if (d.contains("type") && d["type"].get_string() != "response") {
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

    std::vector<glz::generic> emitted;
    const pike::OpId done_op = ch->Loop().CreateOp();
    pike::cli::RpcSessionHost host(*ch, [&](std::string_view line) {
      glz::generic d{};
      REQUIRE(!glz::read_json(d, line));
      emitted.push_back(std::move(d));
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
      CHECK((*r)["success"].get_boolean());
      CHECK((*r)["command"].get_string() == "abort");
    }
    bool saw_aborted = false;
    for (const auto& d : emitted) {
      if (d["type"].get_string() == "agent_settled" &&
          d["aborted"].get_boolean()) {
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
  const auto run_docs = ReadU64Until(proc, [](const glz::generic_u64& d) {
    return d.contains("type") && d["type"].get_string() == "agent_settled";
  });
  proc.SendLine(R"({"id":"m1","type":"get_messages"})");
  const auto msg_docs = ReadU64Until(proc, [](const glz::generic_u64& d) {
    return d.contains("id") && d["id"].get_string() == "m1";
  });
  CHECK(proc.CloseStdinAndWait().first == 0);

  auto verify = [&](std::string_view cid, const glz::generic_u64& det) {
    REQUIRE(det.is_object());
    std::string raw;
    REQUIRE(!glz::write_json(det, raw));
    CHECK(raw.find("unique-rpc-body-secret") == std::string::npos);
    CHECK(raw.find(kPngBase64Prefix) == std::string::npos);
    CHECK(det["file_kind"].get_string() == "regular");
    CHECK(det["page_hash"].get_string().size() == 16U);
    if (cid == "rpc_txt") {
      CHECK(det["page_stop"].get_string() == "line_limit_reached");
      REQUIRE(det.contains("next_read"));
      CHECK(det["next_read"]["offset"].as<std::int64_t>() == 3);
    } else {
      CHECK_FALSE(det.contains("data"));
      CHECK(det["image_meta"]["mime_type"].get_string() == "image/png");
      CHECK(det["image_meta"]["width"].as<std::uint64_t>() == 2U);
    }
  };

  int checked = 0;
  for (const auto& d : run_docs) {
    if (d.contains("type") && d["type"].get_string() == "tool_execution_end") {
      verify(d["toolCallId"].get_string(), d["result"]["details"]);
      ++checked;
    }
  }
  for (const auto& d : msg_docs) {
    if (d.contains("id") && d["id"].get_string() == "m1") {
      for (const auto& m : d["data"]["messages"].get_array()) {
        if (m["role"].get_string() == "toolResult") {
          verify(m["toolCallId"].get_string(), m["details"]);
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
      [](const glz::generic& doc) {
        return doc.contains("type") &&
               doc["type"].get_string() == "agent_settled";
      },
      10000);

  REQUIRE_FALSE(run_docs.empty());
  REQUIRE(run_docs.back()["type"].get_string() == "agent_settled");

  SUBCASE("a detached job is reported while the prompt run is settled") {
    bool saw_bg_started = false;
    for (const glz::generic& doc : run_docs) {
      if (doc.contains("type") &&
          doc["type"].get_string() == "background_job_started") {
        saw_bg_started = true;
        CHECK(doc["job_id"].get_string() == "bg_1");
        CHECK(doc["running"].get_boolean() == true);
        CHECK(doc.contains("display_command"));
        CHECK(doc.contains("started_ms"));
        CHECK(doc.contains("spill_path"));
      }
    }
    CHECK(saw_bg_started);

    // Query state while bg_1 is running: turn_settled is true, quiescent is
    // false, and active_background_jobs contains bg_1.
    proc.SendLine(R"({"id":"s1","type":"get_state"})");
    auto state_docs = proc.ReadUntil(
        [](const glz::generic& doc) {
          return doc.contains("type") &&
                 doc["type"].get_string() == "response" && doc.contains("id") &&
                 doc["id"].get_string() == "s1";
        },
        5000);
    REQUIRE(!state_docs.empty());
    const glz::generic& state_resp = state_docs.back();
    REQUIRE(state_resp["success"].get_boolean());
    CHECK(state_resp["data"]["turn_settled"].get_boolean() == true);
    CHECK(state_resp["data"]["quiescent"].get_boolean() == false);
    REQUIRE(state_resp["data"]["active_background_jobs"].is_array());
    REQUIRE(state_resp["data"]["active_background_jobs"].get_array().size() ==
            1U);
    CHECK(state_resp["data"]["active_background_jobs"][0]["job_id"]
              .get_string() == "bg_1");
  }

  SUBCASE(
      "stopping a job emits a completion event and makes the session "
      "quiescent") {
    // Stop bg_1 via RPC stop_background_job command.
    proc.SendLine(
        R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
    auto stop_docs = proc.ReadUntil(
        [](const glz::generic& doc) {
          return doc.contains("type") &&
                 doc["type"].get_string() == "background_job_finished";
        },
        10000);
    REQUIRE(!stop_docs.empty());
    const glz::generic& fin = stop_docs.back();
    CHECK(fin["job_id"].get_string() == "bg_1");
    CHECK(fin["stopped_by_request"].get_boolean() == true);
    REQUIRE(fin.contains("details"));
    REQUIRE(fin["details"].is_object());
    CHECK(fin["details"].contains("execution_stop"));
    CHECK_FALSE(fin["details"].contains("output"));

    // State is now quiescent.
    proc.SendLine(R"({"id":"s2","type":"get_state"})");
    auto state2_docs = proc.ReadUntil(
        [](const glz::generic& doc) {
          return doc.contains("type") &&
                 doc["type"].get_string() == "response" && doc.contains("id") &&
                 doc["id"].get_string() == "s2";
        },
        5000);
    REQUIRE(!state2_docs.empty());
    CHECK(state2_docs.back()["data"]["quiescent"].get_boolean() == true);
    CHECK(state2_docs.back()["data"]["active_background_jobs"]
              .get_array()
              .empty());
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

  std::string code_args;
  (void)glz::write_json(
      glz::obj{
          "code",
          "const a = await tools.read({ path: 'rpc_secret.txt' });\n"
          "const b = await tools.bash({ command: 'cat rpc_secret.txt' });\n"
          "return 'RPC_FINAL_BODY:' + a.trim() + ':' + b.output.trim();\n",
      },
      code_args);

  std::string escaped_args;
  REQUIRE(!glz::write_json(code_args, escaped_args));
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
  auto docs = ReadU64Until(proc, [](const glz::generic_u64& doc) {
    return doc.contains("type") && doc["type"].get_string() == "agent_settled";
  });
  REQUIRE_FALSE(docs.empty());
  REQUIRE(docs.back()["type"].get_string() == "agent_settled");

  std::vector<std::string> started_tools;
  std::vector<std::string> ended_tools;
  std::vector<CodemodeProgressWire> progress_updates;
  std::optional<CodemodeDetailsWire> terminal_details;

  for (const glz::generic_u64& d : docs) {
    if (!d.contains("type")) {
      continue;
    }
    const std::string& type = d["type"].get_string();
    if (type == "tool_execution_start") {
      started_tools.push_back(d["toolName"].get_string());
    } else if (type == "tool_execution_update") {
      CHECK(d["toolCallId"].get_string() == "tc_rpc_cm");
      CHECK(d["toolName"].get_string() == "codemode");
      const auto& partial = d["partialResult"];
      REQUIRE(partial.is_object());
      REQUIRE(partial["content"].is_array());
      CHECK(partial["content"].get_array().empty());
      std::string det_raw;
      REQUIRE(!glz::write_json(partial["details"], det_raw));
      CHECK(det_raw.find("SECRET_RPC_DISK_BODY") == std::string::npos);
      CHECK(det_raw.find("RPC_FINAL_BODY") == std::string::npos);
      CodemodeProgressWire prog{};
      REQUIRE(!glz::read_json(prog, det_raw));
      progress_updates.push_back(std::move(prog));
    } else if (type == "tool_execution_end") {
      ended_tools.push_back(d["toolName"].get_string());
      CHECK(d["toolCallId"].get_string() == "tc_rpc_cm");
      CHECK(d["isError"].get_boolean() == false);
      std::string det_raw;
      REQUIRE(!glz::write_json(d["result"]["details"], det_raw));
      CHECK(det_raw.find("SECRET_RPC_DISK_BODY") == std::string::npos);
      CHECK(det_raw.find("RPC_FINAL_BODY") == std::string::npos);
      CodemodeDetailsWire det{};
      REQUIRE(!glz::read_json(det, det_raw));
      terminal_details = std::move(det);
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
    auto events = proc.ReadUntil(
        [&](const glz::generic& event) { return IsResponseWithId(event, id); });
    REQUIRE_FALSE(events.empty());
    REQUIRE(IsResponseWithId(events.back(), id));
    return events;
  };

  proc.SendLine(R"({"id":"models","type":"get_available_models"})");
  const auto models_resp = read_through("models");
  REQUIRE(models_resp.back()["success"].get_boolean());
  const auto& models = models_resp.back()["data"]["models"].get_array();
  REQUIRE(models.size() == 4);

  auto find_model = [&](std::string_view id) -> const glz::generic* {
    for (const auto& m : models) {
      if (m["id"].get_string() == id) {
        return &m;
      }
    }
    return nullptr;
  };

  const auto* anth = find_model("claude-demo");
  REQUIRE(anth != nullptr);
  CHECK((*anth)["api"].get_string() == "anthropic-messages");
  CHECK((*anth)["baseUrl"].get_string() == "https://api.anthropic.com");

  const auto* oai = find_model("gpt-demo");
  REQUIRE(oai != nullptr);
  CHECK((*oai)["api"].get_string() == "openai-responses");
  CHECK((*oai)["baseUrl"].get_string() == "https://api.openai.com");

  const auto* gem = find_model("gemini-demo");
  REQUIRE(gem != nullptr);
  CHECK((*gem)["api"].get_string() == "google-generative-ai");
  CHECK((*gem)["baseUrl"].get_string() ==
        "https://generativelanguage.googleapis.com");

  // Unconfigured non-preset "google" provider must NOT use a hardcoded
  // CLI-private fallback to "google-generative-ai".
  const auto* google = find_model("legacy-google");
  REQUIRE(google != nullptr);
  CHECK((*google)["api"].get_string() == "openai-completions");
  CHECK((*google)["baseUrl"].get_string().empty());

  proc.SendLine(
      R"({"id":"set","type":"set_model","provider":"gemini","modelId":"gemini-demo"})");
  const auto set_resp = read_through("set");
  REQUIRE(set_resp.back()["success"].get_boolean());
  CHECK(set_resp.back()["data"]["api"].get_string() == "google-generative-ai");

  proc.SendLine(R"({"id":"state","type":"get_state"})");
  const auto state_resp = read_through("state");
  REQUIRE(state_resp.back()["success"].get_boolean());
  CHECK(state_resp.back()["data"]["model"]["id"].get_string() == "gemini-demo");
  CHECK(state_resp.back()["data"]["model"]["api"].get_string() ==
        "google-generative-ai");

  auto [rc, err_text] = proc.CloseStdinAndWait();
  INFO("stderr=" << err_text);
  CHECK(rc == 0);
}
