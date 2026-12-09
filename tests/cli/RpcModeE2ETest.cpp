#include "RpcClient.hpp"
#include "TestDsl.hpp"
#include "pike/cli/RpcMode.hpp"

#include <array>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

std::unique_ptr<frontend::SessionChannel> OpenInMemoryMockChannel() {
  frontend::SessionChannel::Options o;
  o.session.mode = session::SessionOpenSpec::Mode::kInMemory;
  o.tools.no_mcp = true;
  o.offline = true;
  auto ch = frontend::SessionChannel::Open(std::move(o));
  REQUIRE(ch.has_value());
  return std::move(*ch);
}

const json::Value& RpcData(const std::vector<json::Value>& docs,
                           std::string_view id) {
  const auto* r = FindRpcResponse(docs, id);
  REQUIRE(r != nullptr);
  return RequireField(*r, "data");
}

}  // namespace

TEST_CASE(
    "RPC mode E2E: settings, resources, invalid requests, retries, wire") {
  SUBCASE("settings, models/thinking/commands, and invalid requests") {
    TempDir tmp;
    const std::string ppath = tmp.Path() + "/prompts/greet.md";
    REQUIRE(TryWriteFileWithParents(
        ppath, "---\ndescription: Greeting\n---\nHello $1"));
    RpcClient proc(
        {"--mode", "rpc", "--no-session", "--no-mcp"},
        {"PIKE_PROVIDER=mock", "PIKE_CONFIG_DIR=" + tmp.Path(),
         R"(PIKE_MOCK_MODELS=[{"id":"demo","provider":"mock","context_window":128000,"reasoning_levels":["low","medium","high"]}])",
         "HOME=" + tmp.Path()},
        tmp.Path());

    const auto st =
        proc.Request(R"({"id":"initial","type":"get_state"})", "initial");
    CHECK(st.GetString("command") == "get_state");
    CHECK(st.GetBool("success") == true);
    const auto& sd = RequireField(st, "data");
    CheckBoolFields(sd,
                    {{"isStreaming", false}, {"autoCompactionEnabled", true}});
    CHECK(sd.GetUint64("pendingMessageCount") == 0U);
    CheckStrFields(sd, {{"steeringMode", "one-at-a-time"},
                        {"followUpMode", "one-at-a-time"}});

    proc.SendLines({
        R"({"id":"name","type":"set_session_name","name":"RPC Test"})",
        R"({"id":"thinking","type":"set_thinking_level","level":"medium"})",
        R"({"id":"steer","type":"set_steering_mode","mode":"all"})",
        R"({"id":"compact","type":"set_auto_compaction","enabled":false})",
        R"({"id":"settings","type":"get_state"})",
    });
    const auto upd = proc.ReadThroughId("settings");
    for (const char* id : {"name", "thinking", "steer", "compact"}) {
      CAPTURE(id);
      const auto* r = FindRpcResponse(upd, id);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == true);
    }
    const auto& d = RequireField(upd.back(), "data");
    CheckStrFields(d, {{"sessionName", "RPC Test"},
                       {"thinkingLevel", "medium"},
                       {"steeringMode", "all"},
                       {"followUpMode", "one-at-a-time"}});
    CHECK(d.GetBool("autoCompactionEnabled") == false);
    for (std::string_view ty :
         {"session_info_changed", "thinking_level_changed"}) {
      CAPTURE(ty);
      CHECK(std::ranges::any_of(
          upd, [&](const auto& e) { return e.GetString("type") == ty; }));
    }

    CHECK(proc.Request(
                  R"({"id":"follow","type":"set_follow_up_mode","mode":"all"})",
                  "follow")
              .GetBool("success") == true);
    CHECK(RequireField(proc.Request(R"({"id":"fs","type":"get_state"})", "fs"),
                       "data")
              .GetString("followUpMode") == "all");
    CHECK(
        proc.Request(
                R"({"id":"rf","type":"set_follow_up_mode","mode":"one-at-a-time"})",
                "rf")
            .GetBool("success") == true);
    CheckStrFields(
        RequireField(proc.Request(R"({"id":"rs","type":"get_state"})", "rs"),
                     "data"),
        {{"steeringMode", "all"}, {"followUpMode", "one-at-a-time"}});

    const auto ms = proc.Request(
        R"({"id":"models","type":"get_available_models"})", "models");
    CHECK(ms.GetBool("success") == true);
    const auto& av = RequireArray(RequireField(ms, "data"), "models", 1U);
    CHECK(av[0].GetUint64("contextWindow") == 128000U);
    CHECK_FALSE(av[0].Contains("cost"));

    const auto th = proc.Request(
        R"({"id":"th","type":"get_available_thinking_levels"})", "th");
    CHECK(th.GetBool("success") == true);
    std::vector<std::string> lvs;
    for (const auto& lv : RequireArray(RequireField(th, "data"), "levels"))
      lvs.push_back(*lv.AsString());
    CHECK(lvs == std::vector<std::string>{"off", "low", "medium", "high"});

    const auto cmds =
        proc.Request(R"({"id":"cmds","type":"get_commands"})", "cmds");
    CHECK(cmds.GetBool("success") == true);
    CHECK(std::ranges::any_of(
        RequireArray(RequireField(cmds, "data"), "commands"),
        [&](const auto& c) {
          const auto* si = c.Find("sourceInfo");
          return c.GetString("name") == "greet" &&
                 c.GetString("description") == "Greeting" &&
                 c.GetString("source") == "prompt" && si &&
                 si->GetString("path") == ppath;
        }));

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
    const auto resps = proc.ReadThroughId("unsupported");
    for (const char* id : {"abbreviated", "uppercase", "bad_queue", "unknown",
                           "no_type", "unsupported"}) {
      CAPTURE(id);
      const auto* r = FindRpcResponse(resps, id);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == false);
    }
    CHECK(FindRpcResponse(resps, "ui-1") == nullptr);
    CHECK_FALSE(std::ranges::any_of(
        resps, [](const auto& e) { return e.GetString("id") == "ui-1"; }));
    CHECK(std::ranges::any_of(resps, [](const auto& e) {
      return e.GetString("command") == "get_state" &&
             e.GetBool("success") == true && !e.Contains("id");
    }));
    CHECK(resps.size() == 9U);
    const auto parse = std::ranges::find_if(resps, [](const auto& e) {
      return e.GetString("type") == "response" &&
             e.GetString("command") == "parse";
    });
    REQUIRE(parse != resps.end());
    CHECK(parse->GetBool("success") == false);
    CheckLacks(*parse->GetString("error"), "secret-token-xyz");
    proc.CloseCleanly();
  }

  SUBCASE("auto-retry toggle and wire protocol metadata via ModelRuntime") {
    TempDir tmp;
    RpcClient proc(
        {"--mode", "rpc", "--no-session", "--no-mcp"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:try again",
         "PIKE_RECOVERY_MAX_RETRIES=1", "PIKE_MOCK_CAPTURE_DIR=" + tmp.Path(),
         "HOME=" + tmp.Path()},
        tmp.Path());
    auto prompt = [&](std::string_view cfg) {
      REQUIRE(proc.Request(cfg, "retry").GetBool("success") == true);
      proc.SendLine(R"({"id":"prompt","type":"prompt","message":"try once"})");
      return proc.ReadUntilType("agent_settled");
    };
    const auto no_r =
        prompt(R"({"id":"retry","type":"set_auto_retry","enabled":false})");
    CHECK_FALSE(std::ranges::any_of(no_r, [](const auto& e) {
      const auto t = e.GetString("type");
      return t == "auto_retry_start" || t == "auto_retry_end";
    }));
    std::error_code ec;
    CHECK(std::filesystem::is_regular_file(tmp.Path() + "/request-0.json", ec));
    CHECK_FALSE(std::filesystem::exists(tmp.Path() + "/request-1.json", ec));

    const auto yes_r =
        prompt(R"({"id":"retry","type":"set_auto_retry","enabled":true})");
    CHECK(std::filesystem::is_regular_file(tmp.Path() + "/request-2.json", ec));
    std::size_t si = yes_r.size(), ei = yes_r.size();
    for (std::size_t i = 0; i < yes_r.size(); ++i) {
      const auto t = yes_r[i].GetString("type");
      if (t == "auto_retry_start" && si == yes_r.size()) si = i;
      if (t == "auto_retry_end" && ei == yes_r.size()) ei = i;
    }
    REQUIRE(si < ei);
    REQUIRE(ei < yes_r.size());
    CHECK(yes_r[si].GetInt64("attempt") == 1);
    CHECK(yes_r[si].GetInt64("maxAttempts") == 1);
    CHECK(yes_r[si].GetInt64("delayMs").value_or(-1) >= 0);
    CHECK(yes_r[si].GetString("errorMessage") == "RateLimited");
    CHECK(yes_r[ei].GetBool("success") == false);
    CHECK(yes_r[ei].GetInt64("attempt") == 1);
    CheckHas(*yes_r[ei].GetString("finalError"), "try again");
    proc.CloseCleanly();

    IsolatedCliEnv cli;
    RpcClient wp(
        {"--mode", "rpc", "--no-session", "--no-mcp"},
        cli.Env(
            {"PIKE_PROVIDER=mock",
             R"(PIKE_MOCK_MODELS=[{"id":"claude-demo","provider":"anthropic","context_window":200000},{"id":"gpt-demo","provider":"openai","context_window":128000},{"id":"gemini-demo","provider":"gemini","context_window":1000000},{"id":"legacy-google","provider":"google","context_window":64000}])"}),
        cli.Root());
    const auto mr =
        wp.Request(R"({"id":"m","type":"get_available_models"})", "m");
    REQUIRE(mr.GetBool("success") == true);
    const auto& ms = RequireArray(RequireField(mr, "data"), "models", 4U);
    struct Row {
      const char *id, *api, *url;
    };
    for (const auto& r : std::array<Row, 4>{
             {{"claude-demo", "anthropic-messages",
               "https://api.anthropic.com"},
              {"gpt-demo", "openai-responses", "https://api.openai.com"},
              {"gemini-demo", "google-generative-ai",
               "https://generativelanguage.googleapis.com"},
              {"legacy-google", "openai-completions", ""}}}) {
      CAPTURE(r.id);
      const auto it = std::ranges::find_if(
          ms, [&](const auto& m) { return m.GetString("id") == r.id; });
      REQUIRE(it != ms.end());
      CheckStrFields(*it, {{"api", r.api}, {"baseUrl", r.url}});
    }
    const auto set_r = wp.Request(
        R"({"id":"s","type":"set_model","provider":"gemini","modelId":"gemini-demo"})",
        "s");
    REQUIRE(set_r.GetBool("success") == true);
    CHECK(RequireField(set_r, "data").GetString("api") ==
          "google-generative-ai");
    const auto st = wp.Request(R"({"id":"st","type":"get_state"})", "st");
    REQUIRE(st.GetBool("success") == true);
    CheckStrFields(JsonPath(st, "data", "model"),
                   {{"id", "gemini-demo"}, {"api", "google-generative-ai"}});
    wp.CloseCleanly(false);
  }
}

TEST_CASE("RPC mode E2E: prompt history, persisted bash/clone/new, RpcHost") {
  SUBCASE(
      "prompt streaming, get_last_assistant_text, get_messages, get_state") {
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
      saw_start |= (t == "agent_start");
      saw_entry |= (t == "entry_appended");
      saw_end |= (t == "agent_end");
      if (t == "message_start") {
        const auto* m = d.Find("message");
        saw_pending |= (m && m->GetString("role") == "assistant" &&
                        m->GetString("stopReason") == "pending");
      } else if (t == "message_update") {
        const auto* ev = d.Find("assistantMessageEvent");
        if (ev && ev->GetString("type") == "text_delta")
          delta += ev->GetString("delta").value_or("");
      }
    }
    CHECK(saw_start);
    CHECK(saw_entry);
    CHECK(saw_pending);
    CheckHas(delta, "Hello, world");
    CHECK(saw_end);

    proc.SendLines({R"({"id":"p2","type":"get_last_assistant_text"})",
                    R"({"id":"p3","type":"get_messages"})",
                    R"({"id":"p4","type":"get_state"})"});
    const auto q = proc.ReadThroughId("p4");
    CheckHas(RpcData(q, "p2").GetString("text").value_or(""), "Hello, world");
    const auto& hist = RequireArray(RpcData(q, "p3"), "messages", 3U);
    CHECK(RpcData(q, "p4").GetUint64("messageCount") == 3U);
    CHECK(hist[0].GetString("role") == "system");
    CHECK(hist[1].GetString("role") == "user");
    CHECK(hist[2].GetString("role") == "assistant");
    proc.CloseCleanly();
  }

  SUBCASE("usage and session stats expose estimated cost source") {
    TempDir tmp;
    const std::string sse_path = tmp.Path() + "/estimated.sse";
    WriteFile(
        sse_path,
        StreamBuilder{}
            .ChatDelta("priced reply")
            .ChatDelta(
                {}, {}, "stop",
                R"({"prompt_tokens":100,"completion_tokens":20,"cost":{"input":0.001,"output":0.002,"total":0.003,"totalFromProvider":false}})")
            .ChatDone()
            .Build());
    RpcClient proc({"--mode", "rpc", "--no-session", "--no-mcp"},
                   {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + sse_path,
                    "HOME=" + tmp.Path()},
                   tmp.Path());
    proc.SendLine(R"({"id":"p1","type":"prompt","message":"price this"})");
    const auto events = proc.ReadUntilType("agent_settled");
    const auto end = std::ranges::find_if(events, [](const auto& event) {
      return event.GetString("type") == "message_end" &&
             event.Find("message") &&
             event.Find("message")->GetString("role") == "assistant";
    });
    REQUIRE(end != events.end());
    CHECK(JsonPath(*end, "message", "usage", "cost").GetString("source") ==
          "estimated");
    const auto stats_response =
        proc.Request(R"({"id":"stats","type":"get_session_stats"})", "stats");
    const auto& stats = RequireField(stats_response, "data");
    CHECK(stats.GetDouble("cost") == doctest::Approx(0.003));
    CHECK(stats.GetString("cost_source") == "estimated");
    proc.CloseCleanly();
  }

  SUBCASE("persisted bash, get_entries/tree/stats, clone, and new_session") {
    TempDir tmp;
    const std::string adir = tmp.Path() + "/agent";
    const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                       "PIKE_MOCK_SSE=" + HelloFixturePath(),
                                       "HOME=" + tmp.Path()};
    {
      RpcClient p({"--agent-dir", adir, "--mode", "rpc", "--no-mcp"}, env,
                  tmp.Path());
      const auto b1 = p.Request(
          R"({"id":"b1","type":"bash","command":"printf 'rpc-bash-ok'"})",
          "b1");
      CHECK(b1.GetBool("success") == true);
      const auto& d = RequireField(b1, "data");
      CHECK(d.GetInt64("exitCode") == 0);
      CheckHas(d.GetString("output").value_or(""), "rpc-bash-ok");
      CHECK(p.CloseStdinAndWait().first == 0);
    }
    {
      RpcClient p({"--agent-dir", adir, "--mode", "rpc", "-c", "--no-mcp"}, env,
                  tmp.Path());
      p.SendLines({R"({"id":"i0","type":"get_state"})",
                   R"({"id":"i1","type":"get_entries"})",
                   R"({"id":"i2","type":"get_tree"})",
                   R"({"id":"i3","type":"get_messages"})",
                   R"({"id":"i4","type":"get_session_stats"})"});
      const auto docs = p.ReadThroughId("i4");
      const auto& i0 = RpcData(docs, "i0");
      const std::string orig_id{i0.GetString("sessionId").value_or("")},
          orig_file{i0.GetString("sessionFile").value_or("")};
      const auto orig_cnt = i0.GetUint64("messageCount");
      REQUIRE(orig_cnt.has_value());
      REQUIRE_FALSE(orig_id.empty());
      REQUIRE_FALSE(orig_file.empty());
      CHECK(*orig_cnt >= 1U);
      const auto& ents = RequireArray(RpcData(docs, "i1"), "entries");
      REQUIRE_FALSE(ents.empty());
      const std::string last_id{ents.back().GetString("id").value_or("")};
      CHECK(RpcData(docs, "i2").GetString("leafId") == last_id);
      CHECK_FALSE(RequireArray(RpcData(docs, "i3"), "messages").empty());
      CHECK(RpcData(docs, "i4").GetUint64("totalMessages").value_or(0U) >= 1U);
      CHECK(RpcData(docs, "i4").GetString("cost_source") == "unknown");

      p.SendLine(R"({"id":"i1b","type":"get_entries","since":")" + last_id +
                 R"("})");
      p.SendLines(
          {R"({"id":"i5","type":"clone"})",
           R"({"id":"i5_s","type":"get_state"})",
           R"({"id":"i5_m","type":"get_messages"})",
           R"({"id":"i6","type":"new_session"})",
           R"({"id":"i6_s","type":"get_state"})",
           R"({"id":"i6_m","type":"get_messages"})",
           R"({"id":"i7","type":"set_session_name","name":"Fresh RPC"})",
           R"({"id":"i8","type":"get_state"})"});
      const auto tail = p.ReadThroughId("i8");
      CHECK(RequireArray(RpcData(tail, "i1b"), "entries").empty());
      for (const char* id :
           {"i5", "i5_s", "i5_m", "i6", "i6_s", "i6_m", "i7", "i8"}) {
        CAPTURE(id);
        const auto* r = FindRpcResponse(tail, id);
        REQUIRE(r != nullptr);
        CHECK(r->GetBool("success") == true);
      }
      CHECK(RpcData(tail, "i5").GetBool("cancelled") == false);
      const auto& cs = RpcData(tail, "i5_s");
      const std::string cid{cs.GetString("sessionId").value_or("")},
          cf{cs.GetString("sessionFile").value_or("")};
      CHECK_FALSE(cid.empty());
      CHECK(cid != orig_id);
      CHECK_FALSE(cf.empty());
      CHECK(cf != orig_file);
      CHECK(cs.GetUint64("messageCount") == *orig_cnt);
      CheckHas(json::Write(RequireField(RpcData(tail, "i5_m"), "messages")),
               "rpc-bash-ok");

      CHECK(RpcData(tail, "i6").GetBool("cancelled") == false);
      const auto& fs = RpcData(tail, "i6_s");
      const std::string fid{fs.GetString("sessionId").value_or("")};
      CHECK_FALSE(fid.empty());
      CHECK(fid != orig_id);
      CHECK(fid != cid);
      CHECK(fs.GetUint64("messageCount") == 0U);
      CHECK(RequireArray(RpcData(tail, "i6_m"), "messages").empty());
      const auto& ns = RpcData(tail, "i8");
      CheckStrFields(ns, {{"sessionId", fid}, {"sessionName", "Fresh RPC"}});
      CHECK(ns.GetUint64("messageCount") == 0U);
      CHECK(p.CloseStdinAndWait().first == 0);
    }
  }

  SUBCASE("RpcSessionHost: compact error, re-entrant dtor, concurrent abort") {
    {
      ScopedEnv prov("PIKE_PROVIDER", "mock"),
          sse("PIKE_MOCK_SSE", HelloFixturePath());
      auto ch = OpenInMemoryMockChannel();
      std::vector<json::Value> emitted;
      cli::RpcSessionHost host(
          *ch, [&](std::string_view l) { emitted.push_back(ParseJson(l)); });
      host.Start();
      host.HandleLine(R"({"id":"c1","type":"compact"})");
      int cnt = 0;
      for (const auto& d : emitted)
        if (IsRpcResponseWithId(d, "c1")) {
          ++cnt;
          CHECK(d.GetBool("success") == false);
        }
      CHECK(cnt == 1);

      struct ReRow {
        const char *name, *line;
        bool non_resp;
      };
      for (const auto& tc : std::array<ReRow, 2>{
               {{"during response", R"({"id":"d1","type":"get_state"})", false},
                {"during stream",
                 R"({"id":"d2","type":"prompt","message":"hi"})", true}}}) {
        CAPTURE(tc.name);
        std::unique_ptr<cli::RpcSessionHost> h;
        bool dead = false;
        int after = 0;
        std::string observed_tag;
        std::string heap_tag(128, 'r');
        h = std::make_unique<cli::RpcSessionHost>(
            *ch, [&h, &dead, &after, &observed_tag, &tc,
                  tag = std::move(heap_tag)](std::string_view l) {
              if (dead) {
                ++after;
                return;
              }
              const auto d = ParseJson(l);
              const auto t = d.GetString("type");
              if (tc.non_resp ? (t && *t != "response")
                              : IsRpcResponseWithId(d, "d1")) {
                dead = true;
                h.reset();
                observed_tag = tag;
              }
            });
        h->Start();
        h->HandleLine(tc.line);
        CHECK(dead);
        CHECK(h == nullptr);
        CHECK(after == 0);
        CHECK(observed_tag.size() == 128U);
        CHECK(ch->Snapshot().settled());
      }
    }

    TempDir sdir;
    WriteTurns(sdir.Path(),
               std::array{BashTurn("tc_s", R"({"command":"sleep 5"})")});
    ScopedEnv prov2("PIKE_PROVIDER", "mock"),
        sse_dir("PIKE_MOCK_SSE_DIR", sdir.Path());
    auto ch2 = OpenInMemoryMockChannel();
    std::vector<json::Value> em2;
    const OpId done = ch2->Loop().CreateOp();
    cli::RpcSessionHost h2(
        *ch2, [&](std::string_view l) { em2.push_back(ParseJson(l)); });
    h2.SetOnIdle([&] { ch2->Loop().Complete(done); });
    h2.Start();
    h2.HandleLine(R"({"id":"p_abort","type":"prompt","message":"sleep"})");
    REQUIRE_FALSE(h2.IsIdle());
    h2.HandleLine(R"({"id":"a1","type":"abort"})");
    h2.HandleLine(R"({"id":"a2","type":"abort"})");
    if (!h2.IsIdle())
      REQUIRE(ch2->Loop().RunUntil(done, EventLoop::Now() + 5s).has_value());
    for (const char* id : {"a1", "a2"}) {
      CAPTURE(id);
      const auto* r = FindRpcResponse(em2, id);
      REQUIRE(r != nullptr);
      CHECK(r->GetBool("success") == true);
      CHECK(r->GetString("command") == "abort");
    }
    CHECK(std::ranges::any_of(em2, [](const auto& d) {
      return d.GetString("type") == "agent_settled" &&
             d.GetBool("aborted") == true;
    }));
  }
}

TEST_CASE("RPC mode E2E: resumed effective context and unsupported entries") {
  TempDir tmp;
  const std::string session_path = tmp.Path() + "/compacted.jsonl";
  const std::string custom_text(70U * 1024U, 'c');
  const std::string jsonl =
      session::EncodeSessionHeaderJson("compacted-rpc",
                                       "2026-01-01T00:00:00.000Z", "/tmp") +
      "\n" +
      session::EncodeSessionEntryJson(
          "genesis", "", "2026-01-01T00:00:01.000Z",
          session::SessionGenesisRecord{.frozen_system_prompt = "frozen",
                                        .timestamp_ms = 1}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "user-old", "genesis", "2026-01-01T00:00:02.000Z",
          session::UserPromptRecord{.text = "old question",
                                    .timestamp_ms = 2}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "assistant-old", "user-old", "2026-01-01T00:00:03.000Z",
          session::AssistantTurnRecord{.timestamp_ms = 3}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "compaction-old", "assistant-old", "2026-01-01T00:00:04.000Z",
          session::CompactionBoundaryRecord{
              .summary = "old summary",
              .first_kept_record_id = "assistant-old",
              .tokens_before = 100}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "user-middle", "compaction-old", "2026-01-01T00:00:05.000Z",
          session::UserPromptRecord{.text = "kept question",
                                    .timestamp_ms = 5}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "assistant-middle", "user-middle", "2026-01-01T00:00:06.000Z",
          session::AssistantTurnRecord{.text = "kept answer",
                                       .timestamp_ms = 6}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "custom-kept", "assistant-middle", "2026-01-01T00:00:07.000Z",
          session::CustomMessageRecord{.custom_type = "extension-update",
                                       .text = custom_text,
                                       .display = false,
                                       .timestamp_ms = 7}) +
      "\n" +
      session::EncodeSessionEntryJson("compaction-latest", "custom-kept",
                                      "2026-01-01T00:00:08.000Z",
                                      session::CompactionBoundaryRecord{
                                          .summary = "latest summary",
                                          .first_kept_record_id = "user-middle",
                                          .tokens_before = 200}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "user-tail", "compaction-latest", "2026-01-01T00:00:09.000Z",
          session::UserPromptRecord{.text = "tail question",
                                    .timestamp_ms = 9}) +
      "\n" +
      session::EncodeSessionEntryJson(
          "assistant-tail", "user-tail", "2026-01-01T00:00:10.000Z",
          session::AssistantTurnRecord{.text = "tail answer",
                                       .timestamp_ms = 10}) +
      "\n"
      R"({"type":"context_edit","id":"unsupported-edit","parent_id":"assistant-tail","timestamp":"2026-01-01T00:00:11.000Z","target_id":"assistant-tail","replacement":null})"
      "\n";
  WriteFile(session_path, jsonl);

  RpcClient proc(
      {"--mode", "rpc", "--offline", "--no-mcp", "--session", session_path},
      {"PIKE_PROVIDER=mock", "HOME=" + tmp.Path()}, tmp.Path());
  proc.SendLines(
      {R"({"id":"state","type":"get_state"})",
       R"({"id":"effective","type":"get_messages"})",
       R"({"id":"all","type":"get_messages","include_compacted":true})"});
  const auto docs = proc.ReadThroughId("all");
  CHECK(RpcData(docs, "state").GetUint64("messageCount") == 6U);
  CHECK(RpcData(docs, "state").GetUint64("unsupported_record_count") == 1U);

  const auto& effective = RequireArray(RpcData(docs, "effective"), "messages");
  REQUIRE(effective.size() == 6U);
  const std::array<std::string_view, 6> effective_roles{
      "compactionSummary", "user", "assistant", "custom", "user", "assistant"};
  for (std::size_t i = 0; i < effective.size(); ++i) {
    CAPTURE(i);
    CHECK(effective[i].GetString("role") == effective_roles[i]);
  }
  CHECK(effective[0].GetString("summary") == "latest summary");
  CHECK(effective[1].GetString("content") == "kept question");
  CHECK(effective[3].GetString("customType") == "extension-update");
  CHECK(effective[3].GetString("content") == custom_text);
  CHECK(effective[5].Find("content") != nullptr);

  const auto& all = RequireArray(RpcData(docs, "all"), "messages");
  REQUIRE(all.size() == 10U);
  CHECK(all[0].GetString("role") == "system");
  CHECK(all[1].GetString("content") == "old question");
  CHECK(all[3].GetString("summary") == "old summary");
  CHECK(all[6].GetString("role") == "custom");
  CHECK(all[7].GetString("summary") == "latest summary");
  CHECK(all[9].Find("content") != nullptr);

  // Cross-process contention: a second pike process attempting to attach the
  // same persisted session file while `proc` holds its AdvisoryFileLock fails
  // fast with a busy error; once `proc` exits, attaching succeeds.
  const auto busy =
      RunPike({"-p", "--no-mcp", "--session", session_path, "contested"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
               "HOME=" + tmp.Path()},
              tmp.Path());
  CHECK(busy.exit_code != 0);
  CheckHas(busy.stderr_text, "busy");

  proc.CloseCleanly();

  const auto ok_after =
      RunPike({"-p", "--no-mcp", "--session", session_path, "after unlock"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
               "HOME=" + tmp.Path()},
              tmp.Path());
  CHECK(ok_after.exit_code == 0);
  CheckHas(ok_after.stdout_text, "Hello, world");
}

TEST_CASE(
    "RPC mode E2E: read details, background jobs, and codemode progress") {
  SUBCASE("read text/image body-free details in events and get_messages") {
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
            ChatTurn("All read.")});
    RpcClient proc(
        {"--mode", "rpc", "--no-session"},
        {"PIKE_PROVIDER=mock",
         R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","context_window":128000,"input_modalities":["text","image"]}])",
         "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
         "PIKE_SESSION_DIR=" + fx.sessions.Path()},
        fx.workspace.Path());
    proc.SendLine(R"({"id":"p1","type":"prompt","message":"read both"})");
    const auto rdocs = proc.ReadUntilType("agent_settled");
    const auto mresp =
        proc.Request(R"({"id":"m1","type":"get_messages"})", "m1");
    CHECK(proc.CloseStdinAndWait().first == 0);
    int checked = 0;
    for (const auto& d : rdocs)
      if (d.GetString("type") == "tool_execution_end") {
        VerifyReadToolDetails(*d.GetString("toolCallId"),
                              JsonPath(d, "result", "details"), "rpc_txt",
                              "unique-rpc-body-secret", 3, true);
        ++checked;
      }
    for (const auto& m : RequireArray(RequireField(mresp, "data"), "messages"))
      if (m.GetString("role") == "toolResult") {
        VerifyReadToolDetails(*m.GetString("toolCallId"),
                              RequireField(m, "details"), "rpc_txt",
                              "unique-rpc-body-secret", 3, true);
        ++checked;
      }
    CHECK(checked == 4);
  }

  SUBCASE("observe and stop background jobs while session accepts commands") {
    TempDir work, sse_dir, state_dir;
    WriteTurns(
        sse_dir.Path(),
        std::array{
            BashTurn(
                "call_bg_rpc",
                R"({"command":"echo rpc-bg-started; sleep 10","background":true})"),
            ChatTurn("Launched background job.")});
    RpcClient proc({"--mode", "rpc", "--no-session"},
                   {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + sse_dir.Path(),
                    "PIKE_STATE_DIR=" + state_dir.Path()},
                   work.Path());
    proc.SendLine(R"({"id":"p1","type":"prompt","message":"launch bg"})");
    const auto rdocs = proc.ReadUntilType("agent_settled", 10000);
    bool saw_bg = false;
    for (const auto& d : rdocs)
      if (d.GetString("type") == "background_job_started") {
        saw_bg = true;
        CHECK(d.GetString("job_id") == "bg_1");
        CHECK(d.GetBool("running") == true);
        CHECK(d.Contains("display_command"));
        CHECK(d.Contains("started_ms"));
        CHECK(d.Contains("spill_path"));
      }
    CHECK(saw_bg);
    const auto s1 = proc.Request(R"({"id":"s1","type":"get_state"})", "s1");
    REQUIRE(s1.GetBool("success") == true);
    const auto& sd = RequireField(s1, "data");
    CheckBoolFields(sd, {{"turn_settled", true}, {"quiescent", false}});
    CHECK(RequireArray(sd, "active_background_jobs", 1U)[0].GetString(
              "job_id") == "bg_1");

    proc.SendLine(
        R"({"id":"stop1","type":"stop_background_job","job_id":"bg_1"})");
    const auto sdocs = proc.ReadUntilType("background_job_finished", 10000);
    const auto& fin = sdocs.back();
    CHECK(fin.GetString("job_id") == "bg_1");
    CHECK(fin.GetBool("stopped_by_request") == true);
    const auto& fd = RequireField(fin, "details");
    REQUIRE(fd.IsObject());
    CHECK(fd.Contains("execution_stop"));
    CHECK_FALSE(fd.Contains("output"));

    const auto s2 = proc.Request(R"({"id":"s2","type":"get_state"})", "s2");
    const auto& s2d = RequireField(s2, "data");
    CHECK(s2d.GetBool("quiescent") == true);
    CHECK(RequireArray(s2d, "active_background_jobs").empty());
    proc.CloseCleanly(false);
  }

  SUBCASE("codemode streams live progress with zero orphan nested events") {
    TempDir work, sse_dir, state_dir;
    REQUIRE(
        TryWriteFile(work.Path() + "/rpc_secret.txt", "SECRET_RPC_DISK_BODY"));
    WriteTurns(
        sse_dir.Path(),
        std::array{
            CodemodeTurn(
                "tc_rpc_cm",
                "const a=await tools.read({path:'rpc_secret.txt'});"
                "const b=await tools.bash({command:'cat rpc_secret.txt'});"
                "return 'RPC_FINAL_BODY:'+a.trim()+':'+b.output.trim();"),
            ChatTurn("RPC codemode complete.")});
    RpcClient proc(
        {"--mode", "rpc", "--no-session", "--no-mcp", "--tools", "+codemode"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + sse_dir.Path(),
         "PIKE_STATE_DIR=" + state_dir.Path()},
        work.Path());
    proc.SendLine(R"({"id":"p_cm","type":"prompt","message":"run codemode"})");
    VerifyCodemodeEventStream(proc.ReadUntilType("agent_settled"), "tc_rpc_cm",
                              {"SECRET_RPC_DISK_BODY", "RPC_FINAL_BODY"});
    proc.CloseCleanly(false);
  }

  SUBCASE("overlapping aborts keep IsIdle false until entire batch flushes") {
    TempDir sdir;
    WriteTurns(sdir.Path(),
               std::array{BashTurn("tc_flush", R"({"command":"sleep 5"})")});
    ScopedEnv prov("PIKE_PROVIDER", "mock"),
        sse_dir("PIKE_MOCK_SSE_DIR", sdir.Path());
    auto ch = OpenInMemoryMockChannel();
    std::vector<bool> idle_on_abort_emit;
    std::unique_ptr<cli::RpcSessionHost> host;
    host = std::make_unique<cli::RpcSessionHost>(*ch, [&](std::string_view ln) {
      auto d = json::Parse(ln);
      if (d && d->GetString("type") == "response" &&
          d->GetString("command") == "abort") {
        idle_on_abort_emit.push_back(host->IsIdle());
      }
    });
    host->Start();
    host->HandleLine(R"({"id":"p1","type":"prompt","message":"go"})");
    REQUIRE(PumpUntil(ch->Loop(), [&] {
      return ch->Snapshot().status == session::SessionStatus::kRunning;
    }));
    host->HandleLine(R"({"id":"ab1","type":"abort"})");
    host->HandleLine(R"({"id":"ab2","type":"abort"})");
    REQUIRE(PumpUntil(ch->Loop(), [&] { return host->IsIdle(); }, 5000ms));
    REQUIRE(idle_on_abort_emit.size() == 2U);
    CHECK(idle_on_abort_emit[0] == false);
    CHECK(idle_on_abort_emit[1] == true);
  }
}
