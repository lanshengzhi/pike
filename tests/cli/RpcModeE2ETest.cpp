#include "RpcClient.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/cli/RpcMode.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/ImageUtils.hpp"

#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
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

TEST_CASE(
    "RPC mode E2E: protocol commands, settings, prompt stream, and clean EOF") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  RpcClient proc({"--mode", "rpc", "--no-session", "--no-mcp"},
                 {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                  "HOME=" + tmp.Path()},
                 tmp.Path());

  proc.SendLine(R"({"id":"r1","type":"get_state"})");
  auto r1 = proc.ReadNextJson();
  REQUIRE(r1.has_value());
  CHECK((*r1)["type"].get_string() == "response");
  CHECK((*r1)["command"].get_string() == "get_state");
  CHECK((*r1)["success"].get_boolean());
  CHECK_FALSE((*r1)["data"]["isStreaming"].get_boolean());
  CHECK((*r1)["data"]["pendingMessageCount"].get_number() == 0.0);

  for (
      const char* cmd : {
          R"({"id":"r2","type":"set_session_name","name":"RPC Test"})",
          R"({"id":"r3","type":"set_thinking_level","level":"medium"})",
          R"({"id":"r3_bad","type":"set_thinking_level","level":"med"})",
          R"({"id":"r3_case","type":"set_thinking_level","level":"HIGH"})",
          R"({"id":"r4","type":"set_steering_mode","mode":"all"})",
          R"({"id":"r5","type":"set_follow_up_mode","mode":"one-at-a-time"})",
          R"({"id":"r5_bad","type":"set_follow_up_mode","mode":"one_at_a_time"})",
          R"({"id":"r6","type":"set_auto_compaction","enabled":false})",
          R"({"id":"r7","type":"set_auto_retry","enabled":false})",
          R"({"id":"r8","type":"get_available_models"})",
          R"({"id":"r9","type":"get_available_thinking_levels"})",
          R"({"id":"r10","type":"get_commands"})",
          R"({"id":"r11","type":"unknown_op"})",
          R"({"type":"extension_ui_response","id":"ui-1","confirmed":true})",
          "not valid json secret-token-xyz",
          R"({"id":"r12","type":"export_html"})",
      }) {
    proc.SendLine(cmd);
  }
  const auto batch = proc.ReadUntil(
      [](const glz::generic& d) { return IsResponseWithId(d, "r12"); });

  for (const char* ok :
       {"r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10"}) {
    const auto* r = FindResp(batch, ok);
    REQUIRE(r != nullptr);
    CHECK((*r)["success"].get_boolean());
  }
  for (const char* bad : {"r3_bad", "r3_case", "r5_bad", "r11", "r12"}) {
    const auto* r = FindResp(batch, bad);
    REQUIRE(r != nullptr);
    CHECK_FALSE((*r)["success"].get_boolean());
  }
  const auto& m0 =
      (*FindResp(batch, "r8"))["data"]["models"].get_array()[0].get_object();
  CHECK(m0.contains("contextWindow"));
  CHECK_FALSE(m0.contains("cost"));

  bool saw_parse_err = false, saw_info = false, saw_think = false;
  for (const auto& doc : batch) {
    const std::string& t = doc["type"].get_string();
    if (t == "response" && doc["command"].get_string() == "parse" &&
        !doc["success"].get_boolean()) {
      saw_parse_err = true;
      CHECK(doc["error"].get_string().find("secret-token-xyz") ==
            std::string::npos);
    }
    saw_info = saw_info || t == "session_info_changed";
    saw_think = saw_think || t == "thinking_level_changed";
  }
  CHECK(saw_parse_err);
  CHECK(saw_info);
  CHECK(saw_think);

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
  CHECK((*FindResp(q, "p2"))["data"]["text"].get_string().find(
            "Hello, world") != std::string::npos);
  const auto* messages = FindResp(q, "p3");
  REQUIRE(messages != nullptr);
  const auto* state = FindResp(q, "p4");
  REQUIRE(state != nullptr);
  if (messages == nullptr || state == nullptr) return;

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
             R"({"id":"i1","type":"get_entries"})",
             R"({"id":"i2","type":"get_tree"})",
             R"({"id":"i3","type":"get_messages"})",
             R"({"id":"i4","type":"get_session_stats"})",
         }) {
      proc.SendLine(cmd);
    }
    const auto docs = proc.ReadUntil(
        [](const glz::generic& d) { return IsResponseWithId(d, "i4"); });
    const auto& entries =
        (*FindResp(docs, "i1"))["data"]["entries"].get_array();
    REQUIRE_FALSE(entries.empty());
    const std::string last_id = entries.back()["id"].get_string();
    CHECK((*FindResp(docs, "i2"))["data"]["leafId"].get_string() == last_id);
    CHECK_FALSE(
        (*FindResp(docs, "i3"))["data"]["messages"].get_array().empty());
    CHECK((*FindResp(docs, "i4"))["data"]["totalMessages"].get_number() >= 1.0);

    proc.SendLine(R"({"id":"i1b","type":"get_entries","since":")" + last_id +
                  R"("})");
    proc.SendLine(R"({"id":"i5","type":"clone"})");
    proc.SendLine(R"({"id":"i6","type":"new_session"})");
    proc.SendLine(
        R"({"id":"i7","type":"set_session_name","name":"Fresh RPC"})");
    proc.SendLine(R"({"id":"i8","type":"get_state"})");
    const auto tail = proc.ReadUntil(
        [](const glz::generic& d) { return IsResponseWithId(d, "i8"); });
    CHECK((*FindResp(tail, "i1b"))["data"]["entries"].get_array().empty());
    for (const char* ok : {"i5", "i6", "i7", "i8"}) {
      CHECK((*FindResp(tail, ok))["success"].get_boolean());
    }
    CHECK((*FindResp(tail, "i8"))["data"]["sessionName"].get_string() ==
          "Fresh RPC");
    CHECK(proc.CloseStdinAndWait().first == 0);
  }
}

TEST_CASE(
    "RpcSessionHost unit: exact-once compact error, re-entrant destruction, "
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

    for (const auto& [cmd, destroy_at] :
         std::vector<std::pair<std::string_view, int>>{
             {R"({"id":"d1","type":"get_state"})", 1},
             {R"({"id":"d2","type":"prompt","message":"hi"})", 2}}) {
      std::unique_ptr<pike::cli::RpcSessionHost> h;
      int calls = 0;
      h = std::make_unique<pike::cli::RpcSessionHost>(
          *ch, [&](std::string_view) {
            if (++calls == destroy_at) {
              h.reset();
            }
          });
      h->Start();
      h->HandleLine(cmd);
      CHECK(calls == destroy_at);
      CHECK(h == nullptr);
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
  const std::string png_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(png.data()), png.size()});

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
    CHECK(raw.find(png_b64) == std::string::npos);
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
    "RPC mode E2E: background_tasks_enabled streams background job events, "
    "projects get_state, and handles stop_background_job") {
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

  // First verify SessionChannel tool exposure respects
  // background_tasks_enabled (print mode false vs RPC mode true).
  {
    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_state{"PIKE_STATE_DIR", state_dir.Path()};
    pike::frontend::SessionChannel::Options print_opts;
    print_opts.session = pike::session::SessionOpenSpec::InMemory();
    print_opts.session.cwd = work.Path();
    print_opts.resources.cwd = work.Path();
    print_opts.background_tasks_enabled = false;
    auto print_ch = pike::frontend::SessionChannel::Open(std::move(print_opts));
    REQUIRE(print_ch.has_value());
    const auto print_tools = (*print_ch)->ActiveToolNames();
    CHECK(std::find(print_tools.begin(), print_tools.end(), "bash_stop") ==
          print_tools.end());

    pike::frontend::SessionChannel::Options rpc_opts;
    rpc_opts.session = pike::session::SessionOpenSpec::InMemory();
    rpc_opts.session.cwd = work.Path();
    rpc_opts.resources.cwd = work.Path();
    rpc_opts.background_tasks_enabled = true;
    auto rpc_ch = pike::frontend::SessionChannel::Open(std::move(rpc_opts));
    REQUIRE(rpc_ch.has_value());
    const auto rpc_tools = (*rpc_ch)->ActiveToolNames();
    CHECK(std::find(rpc_tools.begin(), rpc_tools.end(), "bash_stop") !=
          rpc_tools.end());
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
        return doc.contains("type") && doc["type"].get_string() == "response" &&
               doc.contains("id") && doc["id"].get_string() == "s1";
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
  CHECK(
      state_resp["data"]["active_background_jobs"][0]["job_id"].get_string() ==
      "bg_1");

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
        return doc.contains("type") && doc["type"].get_string() == "response" &&
               doc.contains("id") && doc["id"].get_string() == "s2";
      },
      5000);
  REQUIRE(!state2_docs.empty());
  CHECK(state2_docs.back()["data"]["quiescent"].get_boolean() == true);
  CHECK(
      state2_docs.back()["data"]["active_background_jobs"].get_array().empty());
  auto [rc, err_text] = proc.CloseStdinAndWait();
  INFO("stderr=" << err_text);
  CHECK(rc == 0);
}
