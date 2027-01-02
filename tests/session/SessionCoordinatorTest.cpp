#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/ImageUtils.hpp"

#include <unistd.h>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::testing;
using namespace pike::tools;
using namespace std::chrono_literals;

void WaitIdle(EventLoop& loop, SessionCoordinator& c) {
  if (!c.HasActiveWork()) return;
  const OpId done = loop.CreateOp();
  auto sub = c.Subscribe([&](const ReadModelEvent&) {
    if (!c.HasActiveWork()) loop.Complete(done);
  });
  if (!c.HasActiveWork()) loop.Complete(done);
  (void)loop.RunUntil(done, EventLoop::Now() + 2s);
}

std::optional<RunFinished> RunCapture(EventLoop& loop, SessionCoordinator& c,
                                      std::string prompt, Status* out = {}) {
  std::optional<RunFinished> fin;
  auto sub = OnPatch<RunFinished>(c, [&](const RunFinished& rf) { fin = rf; });
  Status res = PromptSync(loop, c, std::move(prompt));
  sub.Reset();
  if (out) *out = std::move(res);
  return fin;
}

}  // namespace

TEST_CASE("Operator shell reports signals and incomplete output") {
  SessionHarness h{{}, "operator-shell"};
  auto run = [&](std::string command) {
    REQUIRE(SubmitUserBashAndWait(h.loop, h.coordinator,
                                  RunUserBash{.command = std::move(command)})
                .has_value());
    return std::get<UserBashRecord>(*h.Snapshot().records.back().record);
  };
  SUBCASE("a signal has no exit code") {
    const auto signaled = run("kill -TERM $$");
    CHECK_FALSE(signaled.success);
    CHECK_FALSE(signaled.exit_code.has_value());
    CHECK(signaled.signal == 15);
    CheckHas(signaled.output, "signal 15");
  }
  SUBCASE("an open pipe leaves a warning and preserves the exit code") {
    const auto orphan = run("sleep 2 & exit 0");
    CHECK(orphan.success);
    CHECK(orphan.exit_code == 0);
    CHECK(orphan.incomplete_output == true);
    CHECK_FALSE(orphan.truncated);
    CheckHas(orphan.output, "output may be incomplete");
  }
}

TEST_CASE("SessionCoordinator: patches, interrupts, and shared runtime") {
  SUBCASE("patches replay operator shell output and session close") {
    SessionHarness h{
        {.turns = {ToolTurn({BashCall("c1", "echo hi")}), TextTurn("done")}},
        "s-stream"};
    StreamRecorder sub{h.coordinator};
    REQUIRE(h.Prompt("run").has_value());
    REQUIRE(SubmitUserBashAndWait(h.loop, h.coordinator,
                                  RunUserBash{.command = "echo ub"})
                .has_value());
    REQUIRE(h.Submit(CloseSession{}).has_value());
    CHECK(h.Snapshot().status == SessionStatus::kClosed);
    CHECK(sub.Captured().saw_base);
    VerifyPatchesMatchSnapshot(sub, h.Snapshot());
  }

  SUBCASE("Interrupt stops model/bash/user-bash and isolates shared runtime") {
    EventLoop loop;
    TempDir wa, wb;
    ToolPipeline pa{loop, {.workspace_root = wa.Path()}},
        pb{loop, {.workspace_root = wb.Path()}};
    ManualStreamRuntime shared{101};
    auto ca = OpenInMemorySession(loop, shared.Runtime(), pa, "sess-a",
                                  {.model = "mock-model"});
    auto cb = OpenInMemorySession(loop, shared.Runtime(), pb, "sess-b",
                                  {.model = "mock-model"});
    REQUIRE(ca->Submit(SubmitPrompt{"a"}).has_value());
    REQUIRE(cb->Submit(SubmitPrompt{"b"}).has_value());
    const OpId oa = shared.Streams()[0].op, ob = shared.Streams()[1].op;
    REQUIRE(ca->Submit(InterruptRun{}).has_value());
    CHECK(shared.CancelledOps() == std::vector<OpId>{oa});
    CHECK(ca->Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK(cb->HasActiveWork());
    shared.CompleteStream(ob, "b survived");
    CHECK(cb->Snapshot().last_outcome == RunOutcome::kCompleted);

    auto srt = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({BashCall("slow", "sleep 20")})}});
    auto slow = OpenInMemorySession(loop, srt, pa, "s-bash-int",
                                    {.user_bash_working_directory = wa.Path()});
    REQUIRE(slow->Submit(SubmitPrompt{"go"}).has_value());
    CHECK(slow->HasActiveWork());
    REQUIRE(slow->Submit(InterruptRun{}).has_value());
    WaitIdle(loop, *slow);
    CHECK_FALSE(slow->HasActiveWork());
    CHECK(slow->Snapshot().last_outcome == RunOutcome::kAborted);

    REQUIRE(slow->Submit(RunUserBash{.command = "sleep 20"}).has_value());
    CHECK(slow->HasActiveWork());
    REQUIRE(slow->Submit(InterruptRun{}).has_value());
    WaitIdle(loop, *slow);
    CHECK_FALSE(slow->HasActiveWork());
  }
}

TEST_CASE("SessionCoordinator: model switch affinity and prompt_cache_scope") {
  EventLoop loop;
  TempDir ws;
  std::vector<std::string> bodies;
  LoopbackHttpServer srv{loop, [&](std::string_view raw) {
                           const auto s = raw.find("\r\n\r\n");
                           bodies.emplace_back(s == std::string_view::npos
                                                   ? raw
                                                   : raw.substr(s + 4));
                           return sse::OpenAiChatReply("ok");
                         }};
  REQUIRE(srv.ok());
  auto http = HttpClient::Create(loop);
  REQUIRE(http.has_value());
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  SUBCASE("keeps session affinity when switching models") {
    RuntimeConfig rcfg;
    rcfg.providers["local"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/v1"};
    rcfg.declared_models["local"] = {
        {.id = "model-a", .context_window = 100000},
        {.id = "model-b", .context_window = 200000}};
    rcfg.default_model = "local/model-a";
    auto models = ModelRuntime::FromConfig(*http, std::move(rcfg));
    auto c = OpenInMemorySession(
        loop, models, pipe, "s-router",
        {.model = "local/model-a", .thinking = ThinkingLevel::kHigh});
    REQUIRE(PromptSync(loop, *c, "first").has_value());
    REQUIRE(c->Submit(SwitchModel{.model = "local/model-b"}).has_value());
    REQUIRE(c->CurrentModelInfo().has_value());
    CHECK(c->CurrentModelInfo()->context_window == 200000);
    REQUIRE(PromptSync(loop, *c, "second").has_value());
    REQUIRE(bodies.size() == 2);
    CheckContainsAll(
        bodies[0], {R"("model":"model-a")", R"("prompt_cache_key":"pike-p-)"});
    CHECK(bodies[0].find(R"("prompt_cache_key":"s-router")") ==
          std::string::npos);
    CHECK(bodies[1].find(R"("model":"model-b")") != std::string::npos);
    CHECK_FALSE(c->Submit(SwitchModel{.model = "missing/m"}).has_value());
    CHECK(c->Snapshot().model == "local/model-b");
  }

  SUBCASE("prompt_cache_scope controls prefix, session, and off keys") {
    RuntimeConfig rcfg;
    for (const auto& [name, sc] :
         std::initializer_list<std::pair<const char*, PromptCacheScope>>{
             {"pref", PromptCacheScope::kPrefix},
             {"sess", PromptCacheScope::kSession},
             {"off", PromptCacheScope::kOff}}) {
      rcfg.providers[name] = {
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .base_url = srv.BaseUrl() + "/" + name + "/v1",
          .prompt_cache_scope = sc};
    }
    rcfg.default_model = "pref/m";
    auto models = ModelRuntime::FromConfig(*http, std::move(rcfg));
    auto run = [&](const char* id, const char* sys, const char* m,
                   std::initializer_list<const char*> ps) {
      auto s = OpenInMemorySession(loop, models, pipe, id,
                                   {.system_prompt = sys, .model = m});
      for (const char* p : ps) {
        CAPTURE(id);
        CAPTURE(p);
        REQUIRE(PromptSync(loop, *s, p).has_value());
      }
    };
    run("session-alpha", "Shared system", "pref/m", {"turn 1", "turn 2"});
    run("session-beta", "Shared system", "pref/m", {"fresh"});
    run("session-gamma", "Different system", "pref/m", {"other"});
    run("session-isolated", "Shared system", "sess/m", {"hi"});
    run("session-off", "Shared system", "off/m", {"hi"});
    REQUIRE(bodies.size() == 6);
    auto key = [&](std::size_t i) -> std::optional<std::string> {
      const auto doc = ParseJson(bodies[i]);
      const auto k = doc.GetString("prompt_cache_key");
      return k ? std::optional<std::string>{*k} : std::nullopt;
    };
    const auto k1 = key(0), k2 = key(1), kb = key(2), kg = key(3), ks = key(4),
               ko = key(5);
    REQUIRE(k1.has_value());
    CHECK_FALSE(k1->empty());
    CHECK(k1->size() <= 64);
    CHECK(*k1 != "session-alpha");
    CHECK(k2 == k1);
    CHECK(kb == k1);
    REQUIRE(kg.has_value());
    CHECK(*kg != *k1);
    CHECK(ks == std::optional<std::string>{"session-isolated"});
    CHECK_FALSE(ko.has_value());
  }

  SUBCASE(
      "configured and hot-switched cache policy updates CachePlan and "
      "protocol payloads without busting session continuity") {
    std::vector<RecordedHttpRequest> recorded;
    LoopbackHttpServer proto_srv{
        loop, [&](std::string_view raw) {
          auto req = ParseRecordedRequest(raw);
          const std::string target = req.target;
          recorded.push_back(std::move(req));
          if (target.find("/messages") != std::string::npos) {
            return sse::StreamBuilder{}
                .AnthropicMessageStart(100)
                .AnthropicText(0, "ok")
                .AnthropicMessageDelta("end_turn", 10)
                .AnthropicMessageStop()
                .Response();
          }
          if (target.find("/responses") != std::string::npos) {
            return sse::StreamBuilder{}
                .ResponsesCompleted(R"({"status":"completed"})")
                .Response();
          }
          return sse::StreamBuilder{}
              .Data(
                  R"({"candidates":[{"content":{"parts":[{"text":"ok"}]},"finishReason":"STOP"}]})")
              .Response();
        }};
    REQUIRE(proto_srv.ok());

    RuntimeConfig rcfg;
    rcfg.providers["ant"] = {.protocol = ProviderProtocol::kAnthropicMessages,
                             .base_url = proto_srv.BaseUrl() + "/ant",
                             .api_key = "sk-ant"};
    rcfg.providers["oai"] = {.protocol = ProviderProtocol::kOpenAiResponses,
                             .base_url = proto_srv.BaseUrl() + "/oai/v1",
                             .api_key = "sk-oai",
                             .prompt_cache_scope = PromptCacheScope::kOff};
    rcfg.providers["gem"] = {
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .base_url = proto_srv.BaseUrl() + "/gem/v1beta",
        .api_key = "sk-gem"};
    rcfg.declared_models["ant"] = {{.id = "claude-sonnet-4-5"}};
    rcfg.declared_models["oai"] = {{.id = "gpt-5.2"}};
    rcfg.declared_models["gem"] = {{.id = "gemini-2.5-pro"}};
    rcfg.default_model = "ant/claude-sonnet-4-5";
    auto models = ModelRuntime::FromConfig(*http, std::move(rcfg));

    auto c =
        OpenInMemorySession(loop, models, pipe, "sess-cache-policy",
                            {.system_prompt = "Stable system",
                             .model = "ant/claude-sonnet-4-5",
                             .cache_retention = CacheRetention::kLong,
                             .prompt_cache_scope = PromptCacheScope::kPrefix});
    CHECK(c->Snapshot().cache_retention == "long");
    CHECK(c->Snapshot().prompt_cache_scope == "prefix");

    // 1. Anthropic with configured kLong sends ttl:"1h" and beta header.
    REQUIRE(PromptSync(loop, *c, "turn 1").has_value());
    REQUIRE(recorded.size() == 1U);
    {
      const auto doc = ParseJson(recorded[0].body);
      CHECK(JsonPath(doc, "system", 0U, "cache_control").GetString("ttl") ==
            "1h");
      CHECK(recorded[0].Header("anthropic-beta") ==
            "extended-cache-ttl-2025-04-11");
    }

    // 2. Hot-switch to kNone omits Anthropic cache_control and beta header
    //    while preserving the same session_id and Session Genesis.
    REQUIRE(c->Submit(SetCachePolicy{.cache_retention = CacheRetention::kNone})
                .has_value());
    CHECK(c->Snapshot().cache_retention == "none");
    CHECK(c->Snapshot().session_id == "sess-cache-policy");
    REQUIRE(PromptSync(loop, *c, "turn 2").has_value());
    REQUIRE(recorded.size() == 2U);
    {
      const auto doc = ParseJson(recorded[1].body);
      CHECK_FALSE(JsonPath(doc, "system", 0U).Contains("cache_control"));
      CHECK(recorded[1].Header("anthropic-beta").empty());
    }

    // 3. Switch to OpenAI Responses (route default prompt_cache_scope=off) and
    //    hot-switch to kLong + kSession: emits session routing key + 24h TTL.
    REQUIRE(c->Submit(SwitchModel{.model = "oai/gpt-5.2"}).has_value());
    REQUIRE(c->Submit(SetCachePolicy{
                          .cache_retention = CacheRetention::kLong,
                          .prompt_cache_scope = PromptCacheScope::kSession})
                .has_value());
    CHECK(c->Snapshot().cache_retention == "long");
    CHECK(c->Snapshot().prompt_cache_scope == "session");
    REQUIRE(PromptSync(loop, *c, "turn 3").has_value());
    REQUIRE(recorded.size() == 3U);
    {
      const auto doc = ParseJson(recorded[2].body);
      CHECK(doc.GetString("prompt_cache_key") == "sess-cache-policy");
      CHECK(doc.GetString("prompt_cache_retention") == "24h");
    }

    // 4. Clear session scope override -> falls back to route default (off),
    //    omitting prompt_cache_key while keeping prompt_cache_retention="24h".
    REQUIRE(c->Submit(SetCachePolicy{.clear_prompt_cache_scope = true})
                .has_value());
    CHECK(c->Snapshot().prompt_cache_scope == "off");
    REQUIRE(PromptSync(loop, *c, "turn 4").has_value());
    REQUIRE(recorded.size() == 4U);
    {
      const auto doc = ParseJson(recorded[3].body);
      CHECK_FALSE(doc.Contains("prompt_cache_key"));
      CHECK(doc.GetString("prompt_cache_retention") == "24h");
    }

    // 5. Gemini completes cleanly under hot-switched kShort + kPrefix.
    REQUIRE(c->Submit(SwitchModel{.model = "gem/gemini-2.5-pro"}).has_value());
    REQUIRE(c->Submit(SetCachePolicy{
                          .cache_retention = CacheRetention::kShort,
                          .prompt_cache_scope = PromptCacheScope::kPrefix})
                .has_value());
    REQUIRE(PromptSync(loop, *c, "turn 5").has_value());
    REQUIRE(recorded.size() == 5U);
  }

  SUBCASE(
      "mid-run SetThinkingLevel and SetCachePolicy apply before next inference "
      "call while SwitchModel stays strictly idle-only") {
    WriteFileWithParents(ws.Path() + "/hello.txt", "world\n");
    std::vector<InferenceRequest> captured;
    std::unique_ptr<SessionCoordinator> coord;
    std::optional<Result<void>> mid_run_switch_result;
    auto models = ModelRuntime::CreateMock(
        {.models =
             {{.id = "m1",
               .provider = "mock",
               .reasoning_levels = {ThinkingLevel::kLow, ThinkingLevel::kHigh},
               .context_window = 100000},
              {.id = "m2",
               .provider = "mock",
               .reasoning_levels = {ThinkingLevel::kLow, ThinkingLevel::kHigh},
               .context_window = 200000}},
         .hook = [&](const InferenceRequest& req,
                     MockStreamControl ctrl) -> MockCancelCallback {
           captured.push_back(req);
           if (ctrl.turn_index == 0) {
             // Mid-run while call 1 is active: SwitchModel must fail
             // (kIdleOnly), while SetThinkingLevel and SetCachePolicy succeed
             // and apply to the next inference call (call 2 after tool batch).
             mid_run_switch_result = coord->Submit(SwitchModel{.model = "m2"});
             CHECK(
                 coord->Submit(SetThinkingLevel{.level = ThinkingLevel::kHigh})
                     .has_value());
             CHECK(coord
                       ->Submit(SetCachePolicy{
                           .cache_retention = CacheRetention::kLong,
                           .prompt_cache_scope = PromptCacheScope::kSession})
                       .has_value());
             ctrl.emit(ToolCall{.index = 0,
                                .id = "tc_mid",
                                .name = "read",
                                .arguments = R"({"path":"hello.txt"})"});
             ctrl.emit(StreamFinished{FinishReason::kToolCalls});
             ctrl.finish(Ok());
             return {};
           }
           if (ctrl.turn_index == 1) {
             // Transient failure triggers retry backoff; change cache policy
             // during the retry backoff and verify the retry call picks it up.
             ctrl.finish(Fail(ErrorCode::kRateLimited, "slow down"));
             return {};
           }
           ctrl.emit(TextDelta{"done"});
           ctrl.emit(StreamFinished{FinishReason::kStop});
           ctrl.finish(Ok());
           return {};
         }});

    coord = OpenInMemorySession(
        loop, models, pipe, "sess-mid-run",
        {.system_prompt = "Mid-run test",
         .model = "m1",
         .thinking = ThinkingLevel::kLow,
         .recovery = {.max_retries = 2,
                      .base_retry_delay = std::chrono::milliseconds{15},
                      .max_retry_delay = std::chrono::milliseconds{15},
                      .countdown_tick = std::chrono::milliseconds{5}},
         .cache_retention = CacheRetention::kShort,
         .prompt_cache_scope = PromptCacheScope::kPrefix});

    bool updated_on_retry = false;
    auto sub = OnPatch<RecoveryRetryScheduled>(*coord, [&](const auto&) {
      if (!updated_on_retry) {
        updated_on_retry = true;
        CHECK(coord
                  ->Submit(
                      SetCachePolicy{.cache_retention = CacheRetention::kNone})
                  .has_value());
      }
    });

    REQUIRE(PromptSync(loop, *coord, "read hello").has_value());
    REQUIRE(mid_run_switch_result.has_value());
    CHECK_FALSE(mid_run_switch_result->has_value());
    REQUIRE(captured.size() == 3U);
    // Call 1: initial settings (kLow, kShort, kPrefix)
    CHECK(captured[0].model == "m1");
    CHECK(captured[0].thinking == ThinkingLevel::kLow);
    CHECK(captured[0].cache.retention == CacheRetention::kShort);
    CHECK(captured[0].cache.routing_key.starts_with("pike-p-"));
    // Call 2 (after tool batch): mid-run updates applied immediately!
    CHECK(captured[1].model == "m1");
    CHECK(captured[1].thinking == ThinkingLevel::kHigh);
    CHECK(captured[1].cache.retention == CacheRetention::kLong);
    CHECK(captured[1].cache.routing_key == "sess-mid-run");
    CHECK(captured[1].cache.scope_override ==
          std::optional<PromptCacheScope>{PromptCacheScope::kSession});
    // Call 3 (after retry backoff): cache policy updated during backoff!
    CHECK(captured[2].model == "m1");
    CHECK(captured[2].thinking == ThinkingLevel::kHigh);
    CHECK(captured[2].cache.retention == CacheRetention::kNone);
    CHECK(captured[2].cache.routing_key.empty());
    CHECK_FALSE(captured[2].cache.cache_system);
    CHECK_FALSE(captured[2].cache.cache_tools);
    CHECK(captured[2].cache.message_breakpoints.empty());

    // Every committed AssistantTurnRecord under this turn_id uses model "m1".
    std::optional<std::string> seen_turn_id;
    for (const ReadRecord& rec : coord->Snapshot().records) {
      if (const auto* asst =
              std::get_if<AssistantTurnRecord>(rec.record.get())) {
        CHECK(asst->model == "m1");
        REQUIRE(rec.turn_id.has_value());
        if (!seen_turn_id) {
          seen_turn_id = rec.turn_id;
        } else {
          CHECK(rec.turn_id == seen_turn_id);
        }
      }
    }
    REQUIRE(seen_turn_id.has_value());
  }

  SUBCASE(
      "live dual-scope turn telemetry across Anthropic 1h, OpenAI 24h, and "
      "Gemini adapters") {
    WriteFileWithParents(ws.Path() + "/note.txt", "hello telemetry\n");
    int ant_calls = 0;
    int gem_calls = 0;
    LoopbackHttpServer tel_srv{
        loop, [&](std::string_view raw) {
          const auto req = ParseRecordedRequest(raw);
          if (req.target.find("/messages") != std::string::npos) {
            ++ant_calls;
            if (ant_calls == 1) {
              const std::string_view args[] = {R"({"path":"note.txt"})"};
              return sse::StreamBuilder{}
                  .Event(
                      "message_start",
                      R"({"type":"message_start","message":{"usage":{"input_tokens":100,"output_tokens":1,"cache_creation_input_tokens":1000,"cache_creation":{"ephemeral_5m_input_tokens":200,"ephemeral_1h_input_tokens":800}}}})")
                  .AnthropicToolUse(0, "tc_ant_1", "read", args)
                  .AnthropicMessageDelta("tool_use", 40)
                  .AnthropicMessageStop()
                  .Response();
            }
            return sse::StreamBuilder{}
                .Event(
                    "message_start",
                    R"({"type":"message_start","message":{"usage":{"input_tokens":250,"output_tokens":1,"cache_read_input_tokens":1000,"cache_creation_input_tokens":150,"cache_creation":{"ephemeral_5m_input_tokens":0,"ephemeral_1h_input_tokens":150}}}})")
                .AnthropicText(0, "all read")
                .AnthropicMessageDelta("end_turn", 60)
                .AnthropicMessageStop()
                .Response();
          }
          if (req.target.find("/responses") != std::string::npos) {
            return sse::StreamBuilder{}
                .ResponsesTextDelta("oai ok")
                .ResponsesCompleted(
                    R"({"status":"completed","usage":{"input_tokens":1200,"output_tokens":50,"total_tokens":1250,"input_tokens_details":{"cached_tokens":900}}})")
                .Response();
          }
          ++gem_calls;
          if (gem_calls == 1) {
            return sse::StreamBuilder{}
                .Data(
                    R"({"candidates":[{"content":{"parts":[{"text":"gem cached"}]},"finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":800,"cachedContentTokenCount":500,"candidatesTokenCount":30,"totalTokenCount":830}})")
                .Response();
          }
          return sse::StreamBuilder{}
              .Data(
                  R"({"candidates":[{"content":{"parts":[{"text":"gem uncached"}]},"finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":400,"candidatesTokenCount":20,"totalTokenCount":420}})")
              .Response();
        }};
    REQUIRE(tel_srv.ok());

    RuntimeConfig rcfg;
    rcfg.providers["ant"] = {.protocol = ProviderProtocol::kAnthropicMessages,
                             .base_url = tel_srv.BaseUrl() + "/ant",
                             .api_key = "sk-ant"};
    rcfg.providers["oai"] = {.protocol = ProviderProtocol::kOpenAiResponses,
                             .base_url = tel_srv.BaseUrl() + "/oai/v1",
                             .api_key = "sk-oai"};
    rcfg.providers["gem"] = {
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .base_url = tel_srv.BaseUrl() + "/gem/v1beta",
        .api_key = "sk-gem"};
    rcfg.declared_models["ant"] = {
        {.id = "claude-sonnet-4-5", .context_window = 200000}};
    rcfg.declared_models["oai"] = {{.id = "gpt-5.2", .context_window = 128000}};
    rcfg.declared_models["gem"] = {
        {.id = "gemini-2.5-pro", .context_window = 1000000}};
    rcfg.default_model = "ant/claude-sonnet-4-5";
    auto models = ModelRuntime::FromConfig(*http, std::move(rcfg));

    auto c = OpenInMemorySession(loop, models, pipe, "sess-tel",
                                 {.system_prompt = "Telemetry test",
                                  .model = "ant/claude-sonnet-4-5",
                                  .cache_retention = CacheRetention::kLong});

    ReadModelBase mirrored{};
    bool has_base = false;
    auto sub = c->Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* b = std::get_if<ReadModelBase>(&ev)) {
        mirrored = *b;
        has_base = true;
      } else {
        const auto& p = std::get<ReadModelPatch>(ev);
        REQUIRE(has_base);
        REQUIRE(p.revision == mirrored.revision + 1);
        ApplyReadModelPatchInPlace(mirrored, p);
      }
    });

    // 1. Anthropic 2-call tool loop under one turn_id with 1h cache writes.
    REQUIRE(PromptSync(loop, *c, "read note").has_value());
    CHECK(mirrored == c->Snapshot());
    REQUIRE(c->Snapshot().context_occupancy.has_value());
    REQUIRE(c->Snapshot().turn_telemetry.has_value());
    const auto& ant_occ = *c->Snapshot().context_occupancy;
    const auto& ant_tel = *c->Snapshot().turn_telemetry;
    // Latest-call occupancy = Call 2 ONLY (250 + 60 + 1000 + 150 = 1460).
    CHECK(ant_occ.used_tokens == 1460);
    CHECK(ant_occ.max_tokens == std::optional<std::int64_t>{200000});
    CHECK(ant_occ.auto_compact_threshold ==
          std::optional<std::int64_t>{200000 - 16384});
    CHECK(ant_occ.cache_read_tokens == 1000);
    CHECK(ant_occ.cache_write_tokens == 150);
    CHECK(ant_occ.cache_write_1h_tokens == std::optional<std::int64_t>{150});
    CHECK(ant_occ.prompt_cache_ttl_ms ==
          std::optional<std::int64_t>{3'600'000});
    CHECK(ant_occ.prompt_cache_expires_at.has_value());
    // Billed totals = Call 1 + Call 2 under the same turn_id.
    CHECK(ant_tel.context_occupancy == c->Snapshot().context_occupancy);
    CHECK(ant_tel.billed_usage.input_tokens == 100 + 250);
    CHECK(ant_tel.billed_usage.output_tokens == 40 + 60);
    CHECK(ant_tel.billed_usage.cache_read_tokens == 1000);
    CHECK(ant_tel.billed_usage.cache_write_tokens == 1000 + 150);
    CHECK(ant_tel.billed_usage.cache_write_1h_tokens ==
          std::optional<std::int64_t>{800 + 150});
    CHECK(ant_tel.billed_usage.total_tokens == 1140 + 1460);

    // Toggling SetAutoCompaction updates auto_compact_threshold live without
    // losing prompt_cache_ttl_ms / prompt_cache_expires_at.
    REQUIRE(c->Submit(SetAutoCompaction{.enabled = false}).has_value());
    CHECK(mirrored == c->Snapshot());
    REQUIRE(c->Snapshot().context_occupancy.has_value());
    CHECK_FALSE(
        c->Snapshot().context_occupancy->auto_compact_threshold.has_value());
    CHECK(c->Snapshot().context_occupancy->prompt_cache_ttl_ms ==
          std::optional<std::int64_t>{3'600'000});
    REQUIRE(c->Submit(SetAutoCompaction{.enabled = true}).has_value());
    CHECK(c->Snapshot().context_occupancy->auto_compact_threshold ==
          std::optional<std::int64_t>{200000 - 16384});

    // 2. OpenAI Responses with kLong projects 24h TTL on cache read.
    REQUIRE(c->Submit(SwitchModel{.model = "oai/gpt-5.2"}).has_value());
    REQUIRE(PromptSync(loop, *c, "oai turn").has_value());
    CHECK(mirrored == c->Snapshot());
    REQUIRE(c->Snapshot().context_occupancy.has_value());
    CHECK(c->Snapshot().context_occupancy->used_tokens == 1250);
    CHECK(c->Snapshot().context_occupancy->max_tokens ==
          std::optional<std::int64_t>{128000});
    CHECK(c->Snapshot().context_occupancy->prompt_cache_ttl_ms ==
          std::optional<std::int64_t>{86'400'000});
    CHECK(c->Snapshot().context_occupancy->prompt_cache_expires_at.has_value());

    // 3. Gemini cached turn projects 5m TTL; uncached turn omits TTL/expiry.
    REQUIRE(c->Submit(SwitchModel{.model = "gem/gemini-2.5-pro"}).has_value());
    REQUIRE(PromptSync(loop, *c, "gem cached turn").has_value());
    CHECK(mirrored == c->Snapshot());
    REQUIRE(c->Snapshot().context_occupancy.has_value());
    CHECK(c->Snapshot().context_occupancy->used_tokens == 830);
    CHECK(c->Snapshot().context_occupancy->cache_read_tokens == 500);
    CHECK(c->Snapshot().context_occupancy->prompt_cache_ttl_ms ==
          std::optional<std::int64_t>{300'000});
    CHECK(c->Snapshot().context_occupancy->prompt_cache_expires_at.has_value());

    REQUIRE(PromptSync(loop, *c, "gem uncached turn").has_value());
    CHECK(mirrored == c->Snapshot());
    REQUIRE(c->Snapshot().context_occupancy.has_value());
    CHECK(c->Snapshot().context_occupancy->used_tokens == 420);
    CHECK_FALSE(
        c->Snapshot().context_occupancy->prompt_cache_ttl_ms.has_value());
    CHECK_FALSE(
        c->Snapshot().context_occupancy->prompt_cache_expires_at.has_value());
  }
}

TEST_CASE(
    "SessionCoordinator: cacheable prefix is stable across working "
    "directories") {
  EventLoop loop;
  TempDir root;
  const std::string repo_a = root.Path() + "/one/repo";
  const std::string repo_b = root.Path() + "/two/repo";
  const std::string cwd_a = repo_a + "/packages/app";
  const std::string cwd_b = repo_b + "/packages/app";
  const std::string config_dir = root.Path() + "/config";
  ScopedEnv home{"HOME", root.Path() + "/home"};
  for (const std::string* repo : {&repo_a, &repo_b}) {
    CreateDirectories(*repo + "/.git");
    CreateDirectories(*repo + "/packages/app");
    WriteFileWithParents(*repo + "/AGENTS.md", "SHARED_PROJECT_RULES\n");
    WriteFileWithParents(
        *repo + "/.agents/skills/shared/SKILL.md",
        "---\nname: shared\ndescription: Shared project skill\n---\nBODY\n");
  }
  ToolPipeline pipe_a{loop, {.workspace_root = cwd_a}};
  ToolPipeline pipe_b{loop, {.workspace_root = cwd_b}};
  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("first"), TextTurn("second")}});

  auto run = [&](ToolPipeline& pipe, const std::string& cwd,
                 const char* session_id) {
    auto session =
        OpenInMemorySession(loop, models, pipe, session_id,
                            {.model = "mock-model",
                             .resources = config::ResourceLoaderOptions{
                                 .cwd = cwd,
                                 .config_dir = config_dir,
                                 .project_trust_override = true,
                                 .no_prompt_templates = true,
                                 .no_themes = true}});
    REQUIRE(PromptSync(loop, *session, "hello").has_value());
  };
  run(pipe_a, cwd_a, "cwd-prefix-a");
  run(pipe_b, cwd_b, "cwd-prefix-b");

  const auto requests = models.Inference().RecordedRequests();
  REQUIRE(requests.size() == 2);
  auto static_prefix_bytes = [](const InferenceRequest& request) {
    std::string bytes = request.system;
    for (const auto& tool : request.tools) {
      bytes.push_back('\0');
      bytes += tool.name;
      bytes.push_back('\0');
      bytes += tool.description;
      bytes.push_back('\0');
      bytes += tool.parameters_json;
    }
    return bytes;
  };
  CHECK(static_prefix_bytes(requests[0]) == static_prefix_bytes(requests[1]));
  for (std::string_view name : {"grep", "find"}) {
    CAPTURE(name);
    const auto tool =
        std::ranges::find(requests[0].tools, name, &ToolSchema::name);
    REQUIRE(tool != requests[0].tools.end());
    CheckContainsNone(tool->parameters_json, {repo_a, repo_b, cwd_a, cwd_b});
  }
  CHECK_FALSE(requests[0].cache.routing_key.empty());
  CHECK(requests[0].cache.routing_key == requests[1].cache.routing_key);
  CheckContainsAll(requests[0].system,
                   {"SHARED_PROJECT_RULES", "Shared project skill"});
  CheckContainsNone(requests[0].system,
                    {repo_a, repo_b, cwd_a, cwd_b, "<cwd>", "git_repo:"});
  CheckContainsNone(requests[1].system,
                    {repo_a, repo_b, cwd_a, cwd_b, "<cwd>", "git_repo:"});
  CheckContainsAll(requests[0].system_suffix, {cwd_a, "git_repo: true"});
  CheckContainsAll(requests[1].system_suffix, {cwd_b, "git_repo: true"});
  REQUIRE(requests[0].messages.size() == 1);
  REQUIRE(requests[1].messages.size() == 1);
  CHECK(requests[0].messages[0].content == "hello");
  CHECK(requests[1].messages[0].content == "hello");

  // Non-git workspace reports git_repo: false and top-level entries, frozen
  // across turns within the same session even if new top-level files appear.
  TempDir nongit;
  WriteFileWithParents(nongit.Path() + "/seed.txt", "seed");
  ToolPipeline pipe_ng{loop, {.workspace_root = nongit.Path()}};
  auto ng_models =
      ModelRuntime::CreateMock({.turns = {TextTurn("t1"), TextTurn("t2")}});
  auto ng_session = OpenInMemorySession(
      loop, ng_models, pipe_ng, "cwd-suffix-freeze",
      {.model = "mock-model",
       .resources = config::ResourceLoaderOptions{.cwd = nongit.Path(),
                                                  .config_dir = config_dir,
                                                  .no_prompt_templates = true,
                                                  .no_themes = true}});
  REQUIRE(PromptSync(loop, *ng_session, "turn 1").has_value());
  WriteFileWithParents(nongit.Path() + "/added_mid_session.txt", "late");
  REQUIRE(PromptSync(loop, *ng_session, "turn 2").has_value());
  const auto ng_reqs = ng_models.Inference().RecordedRequests();
  REQUIRE(ng_reqs.size() == 2);
  CheckContainsAll(ng_reqs[0].system_suffix,
                   {nongit.Path(), "git_repo: false", "entries: seed.txt"});
  CHECK(ng_reqs[0].system_suffix == ng_reqs[1].system_suffix);
  CHECK(ng_reqs[1].system_suffix.find("added_mid_session.txt") ==
        std::string::npos);
}

TEST_CASE(
    "SessionCoordinator: three-layer host context and cache routing key") {
  EventLoop loop;
  TempDir root;
  const std::string config_dir = root.Path() + "/cfg";
  const std::string cwd_a = root.Path() + "/ws-a";
  const std::string cwd_b = root.Path() + "/ws-b";
  CreateDirectories(config_dir);
  CreateDirectories(cwd_a);
  CreateDirectories(cwd_b);

  auto seed_skill = [&](const std::string& base, const std::string& name,
                        const std::string& desc) {
    WriteFileWithParents(base + "/skills/" + name + "/SKILL.md",
                         "---\nname: " + name + "\ndescription: " + desc +
                             "\n---\nUse " + name + ".\n");
  };
  seed_skill(config_dir, "kept-skill", "Kept shared skill");
  seed_skill(config_dir, "muted-skill", "Filtered host skill");

  FakeMcpHttpServer mcp_srv{loop};
  REQUIRE(mcp_srv.ok());
  mcp_srv.RequireBearer("ephemeral-secret-token");
  auto mk_mcp_def = [&] {
    auto def = MakeHttpMcpServer("t3-code", mcp_srv.McpUrl());
    def.http.headers.emplace_back("Authorization",
                                  "Bearer ephemeral-secret-token");
    def.exposure = ToolExposure::kDeferred;
    return def;
  };

  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("a-t1"), TextTurn("a-t2"), TextTurn("b-t1")}});

  auto run_session = [&](const std::string& cwd, const std::string& sid,
                         const std::string& host_suffix, bool do_reload) {
    ToolPipeline pipe{loop, {.workspace_root = cwd}};
    auto session = OpenInMemorySession(
        loop, models, pipe, sid,
        {.host_instructions = "STATIC_HOST_POLICY_V1",
         .host_system_suffix = host_suffix,
         .model = "mock-model",
         .resources =
             config::ResourceLoaderOptions{.cwd = cwd,
                                           .config_dir = config_dir,
                                           .project_trust_override = true,
                                           .disabled_skills = {"muted-skill"},
                                           .no_prompt_templates = true,
                                           .no_themes = true},
         .mcp = {.mode = SessionMcpMode::kExplicitOnly,
                 .explicit_servers = {mk_mcp_def()},
                 .fail_fast = true}});
    REQUIRE(WaitForMcpStartup(loop, *session).has_value());
    CHECK_FALSE(session->Snapshot().has_committed_genesis);
    REQUIRE(PromptSync(loop, *session, "turn 1").has_value());
    CHECK(session->Snapshot().has_committed_genesis);
    // Filtered skill is absent from both ReadModel resources and genesis.
    CHECK(std::ranges::any_of(
        session->Snapshot().resources.skills,
        [](const auto& s) { return s.name == "kept-skill"; }));
    CHECK_FALSE(std::ranges::any_of(
        session->Snapshot().resources.skills,
        [](const auto& s) { return s.name == "muted-skill"; }));
    if (do_reload) {
      WriteFileWithParents(cwd + "/AGENTS.md", "RELOADED_PROJECT_RULE\n");
      REQUIRE(SubmitAndWaitPatch<ResourcesReloaded>(loop, *session,
                                                    ReloadResources{})
                  .has_value());
      REQUIRE(PromptSync(loop, *session, "turn 2").has_value());
    }
    session.reset();
  };

  run_session(cwd_a, "host-ctx-a",
              "<runtime_info>os=linux</runtime_info>\n"
              "<workspace_folders>/ws-a</workspace_folders>",
              /*do_reload=*/true);
  run_session(cwd_b, "host-ctx-b",
              "<runtime_info>os=linux</runtime_info>\n"
              "<workspace_folders>/ws-b</workspace_folders>",
              /*do_reload=*/false);

  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 3U);

  // Layer 1 (Frozen Session Genesis): host_instructions, filtered skills,
  // secret-free MCP summaries, and frozen tool_search+tool_call are identical
  // across turns and across equivalent sessions with different cwd/suffixes.
  CheckContainsAll(
      reqs[0].system,
      {"<host_instructions>", "STATIC_HOST_POLICY_V1", "</host_instructions>",
       "kept-skill", "<mcp_servers>", "mcp__t3-code"});
  CheckContainsNone(reqs[0].system, {"muted-skill", "ephemeral-secret-token",
                                     mcp_srv.McpUrl(), "http://", "<cwd>",
                                     "<runtime_info>", "<workspace_folders>"});
  CHECK(reqs[0].system == reqs[1].system);
  CHECK(reqs[0].system == reqs[2].system);
  CHECK(reqs[0].tools == reqs[1].tools);
  CHECK(reqs[0].tools == reqs[2].tools);

  // Layer 2 (Session-static uncached system_suffix): carries <cwd> +
  // host_system_suffix, never mutates mid-session, and is excluded from the
  // Cache Routing Key so cross-session cold-start prefix caching matches.
  CheckContainsAll(reqs[0].system_suffix,
                   {"<cwd>", cwd_a, "<runtime_info>os=linux</runtime_info>",
                    "<workspace_folders>/ws-a</workspace_folders>"});
  CHECK(reqs[0].system_suffix == reqs[1].system_suffix);
  CheckContainsAll(
      reqs[2].system_suffix,
      {"<cwd>", cwd_b, "<workspace_folders>/ws-b</workspace_folders>"});
  CHECK(reqs[0].system_suffix != reqs[2].system_suffix);
  CHECK_FALSE(reqs[0].cache.routing_key.empty());
  CHECK(reqs[0].cache.routing_key == reqs[1].cache.routing_key);
  CHECK(reqs[0].cache.routing_key == reqs[2].cache.routing_key);

  // Layer 3 (Append-only tail RuntimeContextDelta): reload emits
  // <system_reminder> at message tail without mutating Layer 1 or Layer 2.
  REQUIRE(reqs[1].messages.size() >= 4U);
  CHECK(reqs[1].messages[0] == reqs[0].messages[0]);
  CheckContainsAll(reqs[1].messages[2].content,
                   {"<system_reminder>", "RELOADED_PROJECT_RULE"});
}

TEST_CASE("SessionCoordinator: Open modes, lifecycle, cwd re-rooting") {
  SUBCASE("in-memory, exact session ID, continue, and fork modes") {
    TempSessionDir sdir;
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    auto mk = [] {
      return ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
    };
    {
      auto a = mk();
      auto m = SessionCoordinator::Open(loop, a, pipe, {.model = "mock-model"},
                                        SessionOpenSpec::InMemory("mem-1"));
      REQUIRE(m.has_value());
      CHECK_FALSE((*m)->Snapshot().persisted);
      REQUIRE(PromptSync(loop, **m, "ephem").has_value());
      CHECK(ListPersistedSessions(sdir.path())->empty());
    }
    {
      auto a = mk();
      auto s = OpenDurableSession(
          loop, a, pipe,
          SessionOpenSpec::WithSessionId("prefixXabc", sdir.path()),
          {.model = "mock-model"});
      REQUIRE(PromptSync(loop, *s, "first").has_value());
    }
    {
      auto a = mk();
      CHECK(OpenDurableSession(
                loop, a, pipe,
                SessionOpenSpec::WithSessionId("prefix_ab", sdir.path()),
                {.model = "mock-model"})
                ->Snapshot()
                .records.empty());
    }
    {
      auto a = mk();
      auto cont = OpenDurableSession(loop, a, pipe,
                                     SessionOpenSpec::Continue(sdir.path()),
                                     {.model = "mock-model"});
      CHECK(cont->Snapshot().session_id == "prefixXabc");
      auto fk = OpenDurableSession(
          loop, a, pipe, SessionOpenSpec::Fork("prefixXabc", sdir.path()),
          {.model = "mock-model"});
      CHECK(fk->Snapshot().session_id != "prefixXabc");
      CHECK(fk->Snapshot().parent_session.find("prefixXabc") !=
            std::string::npos);
      CheckErr(SessionCoordinator::Open(
                   loop, a, pipe, {.model = "mock-model"},
                   SessionOpenSpec::Open("no-such-session", sdir.path())),
               ErrorCode::kNotFound);
      CheckErr(cont->Submit(SwitchBranch{.record_id = "r-missing"}),
               ErrorCode::kNotFound);
    }
  }

  SUBCASE("session commands preserve a replayable view of history") {
    TempSessionDir sdir;
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    auto rt =
        ModelRuntime::CreateMock({.turns = {TextTurn("r1"), TextTurn("r2")}});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::New("", sdir.path()),
                                {.model = "mock-model"});
    StreamRecorder stream{*c};
    CHECK(ListPersistedSessions(sdir.path())->empty());
    REQUIRE(PromptSync(loop, *c, "t1").has_value());
    REQUIRE(PromptSync(loop, *c, "t2").has_value());
    const std::string fid = c->Snapshot().session_id,
                      ffile = c->Snapshot().session_locator;
    REQUIRE_FALSE(ffile.empty());
    SUBCASE("names") {
      REQUIRE(c->Submit(SetSessionName{"Sprint 3"}).has_value());
      CHECK(c->Snapshot().session_name == "Sprint 3");
    }
    SUBCASE("label or fork") {
      const auto* e = FindRecord<UserPromptRecord>(
          c->Snapshot(), [](const auto& p) { return p.text == "t2"; });
      REQUIRE(e != nullptr);
      const auto pid = e->id;
      SUBCASE("label") {
        REQUIRE(c->Submit(SetEntryLabel{pid, "ckpt"}).has_value());
        REQUIRE(c->Snapshot().labels.size() == 1);
        CHECK(c->Snapshot().labels[0].target_id == pid);
        CHECK(c->Snapshot().labels[0].label == "ckpt");
      }
      SUBCASE("fork") {
        REQUIRE(c->Submit(ForkSession{.entry_id = pid, .at_entry = false})
                    .has_value());
        CHECK(c->Snapshot().parent_session == ffile);
        CHECK(c->Snapshot().forked_editor_text == "t2");
      }
    }
    SUBCASE("clone") {
      REQUIRE(c->Submit(CloneSession{}).has_value());
      CHECK(c->Snapshot().session_id != fid);
      CHECK(LastAssistantText(c->Snapshot()) == "r2");
    }
    SUBCASE("new and resume") {
      REQUIRE(c->Submit(NewSession{}).has_value());
      CHECK(c->Snapshot().records.empty());
      REQUIRE(c->Submit(ResumeSession{fid}).has_value());
      CHECK(c->Snapshot().session_id == fid);
      CHECK(LastAssistantText(c->Snapshot()) == "r2");
    }
    SUBCASE("branch switch") {
      REQUIRE(c->Submit(SwitchBranch{.record_id = "", .summary = "reset"})
                  .has_value());
      CHECK(std::holds_alternative<BranchSummaryRecord>(
          *c->Snapshot().records.back().record));
    }
    SUBCASE("export and import") {
      const std::string exp = ws.Path() + "/export.jsonl";
      REQUIRE(c->Submit(ExportSession{exp}).has_value());
      CHECK(ReadFile(exp).find("\"version\":4") != std::string::npos);
      REQUIRE(c->Submit(ImportSession{exp}).has_value());
      CHECK(c->Snapshot().session_id != fid);
      CHECK(LastAssistantText(c->Snapshot()) == "r2");
    }
    VerifyPatchesMatchSnapshot(stream, c->Snapshot());
  }

  SUBCASE("cwd re-rooting, fail-closed empty cwd, and bad resume rollback") {
    TempSessionDir sdir, ea, eb;
    EventLoop loop;
    TempDir wa, wb;
    auto seed = [&](const std::string& d, const std::string& cwd,
                    const std::string& sid, const std::string& nm,
                    const std::string& pr) {
      auto a = ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
      ToolPipeline p{loop, {.workspace_root = cwd}};
      auto c =
          OpenDurableSession(loop, a, p, SessionOpenSpec::WithSessionId(sid, d),
                             {.model = "mock-model"});
      REQUIRE(c->Submit(SetSessionName{nm}).has_value());
      REQUIRE(PromptSync(loop, *c, pr).has_value());
      return c->Snapshot().session_locator;
    };
    (void)seed(sdir.path(), wa.Path(), "cwd-a", "A", "a");
    (void)seed(sdir.path(), wb.Path(), "cwd-b", "B", "b");

    auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("alive")}});
    ToolPipeline pipe{loop, {.workspace_root = wb.Path()}};
    auto spec = SessionOpenSpec::WithSessionId("cwd-b", sdir.path());
    spec.cwd = wb.Path();
    auto c = OpenDurableSession(
        loop, rt, pipe, std::move(spec),
        {.model = "mock-model", .user_bash_working_directory = wb.Path()});
    REQUIRE(c->Submit(ResumeSession{"cwd-a"}).has_value());
    CHECK(pipe.WorkspaceRoot() == wa.Path());
    REQUIRE(SubmitUserBashAndWait(loop, *c, RunUserBash{.command = "pwd"})
                .has_value());
    const auto* ub =
        std::get_if<UserBashRecord>(c->Snapshot().records.back().record.get());
    REQUIRE(ub != nullptr);
    CHECK(ub->output.find(wa.Path()) != std::string::npos);

    const std::string ext =
        seed(ea.path(), wa.Path(), "ext-good", "Good", "hi");
    CreateDirectories(eb.path());
    const std::string bad = eb.path() + "/corrupt.jsonl";
    WriteFile(bad, "{not-valid-json\n");
    REQUIRE(c->Submit(ResumeSession{ext}).has_value());
    CHECK_FALSE(c->Submit(ResumeSession{bad}).has_value());
    CHECK(c->Snapshot().session_id == "ext-good");
    CHECK(PromptSync(loop, *c, "still ok").has_value());

    const std::string ecwd = eb.path() + "/empty-cwd.jsonl";
    WriteFile(ecwd, EncodeSessionHeaderJson("no-cwd",
                                            "2026-01-01T00:00:00.000Z", "") +
                        "\n");
    REQUIRE(c->Submit(ResumeSession{ecwd}).has_value());
    CHECK(pipe.WorkspaceRoot().empty());
    const auto out = ExecuteBatchSync(
        loop, pipe,
        std::vector<ToolCallRequest>{
            {.id = "w",
             .name = "write",
             .arguments = R"({"path":"x.txt","content":"x"})"}});
    REQUIRE(out.size() == 1);
    CHECK_FALSE(out[0].success);
  }
}

TEST_CASE("SessionCoordinator: settings and async resource interrupts") {
  SUBCASE("MCP updates and interrupt/destroy reaping during init") {
    auto run = [&](std::string_view label, std::optional<SessionCommand> cmd,
                   bool destroy) {
      CAPTURE(label);
      TempDir ws, cd;
      EventLoop loop;
      ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
      ManualStreamRuntime manual{42, "aborted"};
      const std::string gate = ws.Path() + "/initialize.gate",
                        rdy = ws.Path() + "/initialize.pid";
      WriteFile(gate, "open");
      const bool is_reload_case =
          cmd.has_value() && std::holds_alternative<ReloadResources>(*cmd);
      auto owned = OpenInMemorySession(
          loop, manual.Runtime(), pipe, "mcp-lifecycle",
          {.model = "mock-model",
           .resources = config::ResourceLoaderOptions{.cwd = ws.Path(),
                                                      .config_dir = cd.Path()},
           .mcp = {
               .mode = is_reload_case ? SessionMcpMode::kDiscoverConfig
                                      : SessionMcpMode::kExplicitOnly,
               .explicit_servers = {MakeFakeStdioMcpServer(
                   "demo", "gate-init", ToolExposure::kDirect, {gate, rdy})},
               .default_config_dir = cd.Path(),
               .fail_fast = true}});
      auto& c = *owned;
      StreamRecorder stream{c};
      auto conn = [&] {
        const auto& s = c.Snapshot().mcp_servers;
        return !s.empty() && std::ranges::all_of(s, [](const auto& srv) {
          return srv.state == McpServerState::kConnected && srv.tool_count == 2;
        });
      };
      REQUIRE(PumpUntil(loop, conn));
      const auto servers = c.Snapshot().mcp_servers;
      REQUIRE(::unlink(gate.c_str()) == 0);
      if (!cmd) {
        const auto prev =
            CountPatches<McpStateUpdated>(stream.Captured().patches);
        const std::string opid = ReadFile(rdy);
        REQUIRE_FALSE(opid.empty());
        REQUIRE(c.Submit(SubmitPrompt{"streaming"}).has_value());
        REQUIRE(c.Snapshot().status == SessionStatus::kRunning);
        config::UserSettingsPatch pt;
        pt.hide_thinking_block = true;
        pt.steering_mode = config::QueueDeliveryMode::kAll;
        REQUIRE(c.Submit(pike::session::UpdateUserSettings{.patch = pt})
                    .has_value());
        CHECK(c.Snapshot().resources.settings.tui.hide_thinking_block);
        CHECK(c.Snapshot().status == SessionStatus::kRunning);
        CHECK(c.Snapshot().mcp_servers == servers);
        CHECK(CountPatches<McpStateUpdated>(stream.Captured().patches) == prev);
        CHECK_FALSE(c.Submit(SwitchBranch{}).has_value());
        REQUIRE(c.Submit(InterruptRun{}).has_value());
        REQUIRE(c.Submit(ManageMcp{.action = McpAction::kStatus}).has_value());
        CHECK(c.Snapshot().mcp_servers == servers);
        CHECK(ReadFile(rdy) == opid);
        return;
      }
      REQUIRE(::unlink(rdy.c_str()) == 0);
      if (is_reload_case) {
        // Add a new gated user-config MCP server so incremental reload launches
        // it while leaving the unchanged connected `demo` server untouched.
        WriteFile(cd.Path() + "/mcp.json",
                  R"({"mcp_servers":{"reloaded":{"command":)" +
                      json::QuoteString(FakeMcpServerBin()) +
                      R"(,"args":["gate-init",)" + json::QuoteString(gate) +
                      "," + json::QuoteString(rdy) +
                      R"(],"exposure":"direct"}}})");
      }
      const auto before = c.Snapshot();
      const auto pbefore = stream.Captured().patches.size();
      REQUIRE(c.Submit(*cmd).has_value());
      const pid_t pid = WaitPid(loop, rdy);
      REQUIRE(c.HasActiveWork());
      if (destroy) {
        owned.reset();
      } else {
        REQUIRE(c.Submit(InterruptRun{}).has_value());
        CHECK_FALSE(c.HasActiveWork());
      }
      REQUIRE(WaitForPidDead(loop, pid));
      if (!is_reload_case) {
        CHECK(stream.Captured().patches.size() == pbefore);
      }
      if (!destroy) {
        if (!is_reload_case) {
          CHECK(c.Snapshot() == before);
        }
        VerifyPatchesMatchSnapshot(stream, c.Snapshot());
        WriteFile(gate, "open");
        REQUIRE(c.Submit(ReloadResources{}).has_value());
        REQUIRE(PumpUntil(loop, [&] { return !c.HasActiveWork(); }));
        CHECK(conn());
        CHECK(CountPatches<ResourcesReloaded>(stream.Captured().patches) > 0);
      }
    };
    const ManageMcp rec{.action = McpAction::kReconnect, .server = "demo"};
    run("settings_during_prompt", std::nullopt, false);
    run("interrupt_reload", ReloadResources{}, false);
    run("interrupt_reconnect", rec, false);
    run("destroy_reload", ReloadResources{}, true);
    run("destroy_reconnect", rec, true);
  }

  SUBCASE("Reloading resources with OffloadPool responds to Interrupt") {
    EventLoop loop;
    auto pool = OffloadPool::Create(loop, 1);
    REQUIRE(pool.has_value());
    TempDir ws, cd;
    WriteFileWithParents(ws.Path() + "/.pike/prompts/fast.md", "body");
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto rt = ModelRuntime::CreateMock({});
    auto c = OpenInMemorySession(
        loop, rt, pipe, "s-offload",
        {.model = "mock-model",
         .resources =
             config::ResourceLoaderOptions{.cwd = ws.Path(),
                                           .config_dir = cd.Path(),
                                           .project_trust_override = false},
         .offload_pool = pool->get()});
    REQUIRE(
        SubmitAndWaitPatch<ResourcesReloaded>(
            loop, *c,
            SetProjectTrust{.action = ProjectTrustAction::kTrustSessionOnly},
            5s)
            .has_value());
    CHECK(c->Snapshot().resources.project_trusted);
    CHECK(c->Snapshot().resources.prompt_templates.size() == 1);
    REQUIRE(c->Submit(ReloadResources{}).has_value());
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    CHECK_FALSE(c->HasActiveWork());
  }
}

TEST_CASE(
    "SessionCoordinator: InterruptRun settles foreground bash as Aborted") {
  SessionHarness h{
      {.turns = {ToolTurn({MakeToolCall(
           "c_trap_bash", "bash",
           R"({"command":"trap '' TERM; echo partial-before-abort; exec sleep 60"})")})}},
      "s-bash-adr0003",
      {.model = "mock-model"},
      {.bash = {.termination_grace = 500ms, .interrupt_settle_wait = 150ms}}};
  std::string obs;
  bool interrupted = false;
  std::optional<EventLoop::Deadline> at;
  auto sub = OnPatch<ToolOutputDelta>(h.coordinator, [&](const auto& d) {
    if (d.tool_call_id != "c_trap_bash") return;
    obs += d.text;
    if (!interrupted && obs.contains("partial-before-abort\n")) {
      at = EventLoop::Now();
      interrupted = h.Submit(InterruptRun{}).has_value();
    }
  });
  const auto res = h.Prompt("go");
  REQUIRE(interrupted);
  REQUIRE(at.has_value());
  CHECK(EventLoop::Now() - *at < 450ms);
  CheckErr(res, ErrorCode::kCancelled);
  CHECK(h.Snapshot().last_outcome == RunOutcome::kAborted);
  const auto* t = h.FindTool("c_trap_bash");
  REQUIRE(t != nullptr);
  CHECK_FALSE(t->success);
  CHECK(t->error_code == "Cancelled");
  CHECK(t->content.find("Error[") == std::string::npos);
  CHECK(t->content.find("partial-before-abort\n") != std::string::npos);
  CHECK(t->content.ends_with("Command aborted"));
  CHECK(t->details_json.find(R"("execution_stop":"aborted")") !=
        std::string::npos);
  REQUIRE(PumpLoopFor(h.loop, 650ms).has_value());
}

TEST_CASE("SessionCoordinator: stop_reason matrix and interrupt precedence") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("12-cell outcome x finish_reason matrix") {
    using F = FinishReason;
    using O = RunOutcome;
    const auto ce = MakeError(ErrorCode::kCancelled, "cancelled");
    const auto be = MakeError(ErrorCode::kUpstreamBadRequest, "bad req");
    struct Row {
      F fin;
      O out;
      std::optional<Error> err;
      std::string_view stop, label;
    };
    const Row kRows[] = {
        {F::kStop, O::kCompleted, {}, "stop", "ok/stop"},
        {F::kLength, O::kTruncated, {}, "length", "truncated/len"},
        {F::kToolCalls, O::kCompleted, {}, "tool_calls", "ok/tc"},
        {F::kContentFilter, O::kCompleted, {}, "error", "ok/cf"},
        {F::kStop, O::kAborted, ce, "aborted", "ab/stop"},
        {F::kLength, O::kAborted, ce, "aborted", "ab/len"},
        {F::kToolCalls, O::kAborted, ce, "aborted", "ab/tc"},
        {F::kContentFilter, O::kAborted, ce, "aborted", "ab/cf"},
        {F::kStop, O::kError, be, "error", "er/stop"},
        {F::kLength, O::kError, be, "error", "er/len"},
        {F::kToolCalls, O::kError, be, "error", "er/tc"},
        {F::kContentFilter, O::kError, be, "error", "er/cf"},
    };
    for (const auto& r : kRows) {
      CAPTURE(r.label);
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {{.events = {TextDelta{"partial"}, StreamFinished{r.fin}},
                      .terminal_error = r.err}}},
          "s-stop-matrix",
          {.model = "mock-model"}};
      Status res;
      const auto rf = RunCapture(loop, run.coordinator, "probe", &res);
      REQUIRE(rf.has_value());
      CHECK(rf->outcome == r.out);
      CHECK(run.coordinator.Snapshot().last_outcome == r.out);
      if (r.out == O::kCompleted || r.out == O::kTruncated) {
        CHECK(rf->finish_reason == r.fin);
      }
      CHECK(res.has_value() == (r.out == O::kCompleted));
      const auto* turn = FindRecord<AssistantTurnRecord>(
          run.coordinator.Snapshot(), [](const auto&) { return true; });
      REQUIRE(turn != nullptr);
      CHECK(std::get<AssistantTurnRecord>(*turn->record).stop_reason == r.stop);
    }
  }

  SUBCASE("Interrupt beats concurrent error; provider error vs kCancelled") {
    ManualStreamRuntime manual{1, "upstream 500",
                               ErrorCode::kUpstreamServerError};
    auto c = OpenInMemorySession(loop, manual.Runtime(), pipe,
                                 "s-int-beats-err", {.model = "mock-model"});
    std::optional<RunFinished> rf;
    auto sub = OnPatch<RunFinished>(*c, [&](const auto& f2) { rf = f2; });
    REQUIRE(c->Submit(SubmitPrompt{"go"}).has_value());
    REQUIRE(c->HasActiveWork());
    REQUIRE(manual.Streams().size() == 1);
    manual.EmitEvent(manual.Streams()[0].op, TextDelta{"partial"});
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    sub.Reset();
    REQUIRE(rf.has_value());
    CHECK(rf->outcome == RunOutcome::kAborted);
    CHECK(rf->error_code == "UpstreamServerError");
    CHECK(rf->error_message == "upstream 500");
    const auto& snap = c->Snapshot();
    CHECK(snap.last_outcome == RunOutcome::kAborted);
    CHECK(snap.last_error_code.empty());
    CHECK(snap.last_error_message.empty());
    REQUIRE(c->LastRunError().has_value());
    CHECK(c->LastRunError()->code == ErrorCode::kUpstreamServerError);
    CHECK(c->LastRunError()->message == "upstream 500");
    const auto* turn =
        FindRecord<AssistantTurnRecord>(snap, [](const auto&) { return true; });
    REQUIRE(turn != nullptr);
    CHECK(std::get<AssistantTurnRecord>(*turn->record).stop_reason ==
          "aborted");

    SessionCoordinator::Config nr{.model = "mock-model"};
    nr.recovery.max_retries = 0;
    for (const auto& [code, msg, out, en] : std::initializer_list<
             std::tuple<ErrorCode, const char*, RunOutcome, const char*>>{
             {ErrorCode::kUpstreamServerError, "500", RunOutcome::kError,
              "UpstreamServerError"},
             {ErrorCode::kCancelled, "transfer cancelled", RunOutcome::kAborted,
              ""}}) {
      CAPTURE(msg);
      SessionTestFixture::Run r{
          loop, pipe, {.turns = {ErrorTurn(code, msg)}}, "s-err", nr};
      CheckErr(PromptSync(loop, r.coordinator, "p"), code);
      CHECK(r.coordinator.Snapshot().last_outcome == out);
      CHECK(r.coordinator.Snapshot().last_error_code == en);
    }
  }
}

TEST_CASE("SessionCoordinator: CycleModel/Thinking and live CatalogUpdated") {
  auto has_diag = [](const ReadModelBase& s) {
    return std::ranges::any_of(s.resources.diagnostics, [](const auto& d) {
      return d.scope == "compaction";
    });
  };

  SUBCASE("CycleModel and CycleThinkingLevel follow catalog scopes") {
    SessionTestFixture f;
    auto models = ModelRuntime::CreateMock(
        {.models = {
             {.id = "claude-sonnet-4-5",
              .name = "Sonnet",
              .provider = "anthropic",
              .reasoning_levels = {ThinkingLevel::kLow, ThinkingLevel::kMedium,
                                   ThinkingLevel::kHigh},
              .context_window = 200000},
             {.id = "gpt-4o-mini",
              .name = "4o-mini",
              .provider = "openai",
              .context_window = 128000}}});
    const auto av = models.Catalog().AvailableModels();
    models.Catalog().SetScopedModels(
        {{av[0], ThinkingLevel::kHigh}, {av[1], {}}});
    auto c = OpenInMemorySession(f.loop, models, f.pipeline, "s-cycle",
                                 {.model = "claude-sonnet-4-5",
                                  .provider = "anthropic",
                                  .thinking = ThinkingLevel::kHigh});
    auto t1 = c->CycleThinkingLevel();
    REQUIRE(t1.has_value());
    REQUIRE(t1->has_value());
    CHECK(**t1 == ThinkingLevel::kOff);
    CHECK(c->Snapshot().thinking_level == "off");
    auto t2 = c->CycleThinkingLevel();
    REQUIRE(t2.has_value());
    REQUIRE(t2->has_value());
    CHECK(**t2 == ThinkingLevel::kLow);

    auto m1 = c->CycleModel(false);
    REQUIRE(m1.has_value());
    REQUIRE(m1->has_value());
    CHECK((*m1)->model.id == "gpt-4o-mini");
    CHECK((*m1)->thinking_level == ThinkingLevel::kOff);
    CHECK((*m1)->is_scoped);
    CHECK(c->Snapshot().model == "gpt-4o-mini");
    CHECK(c->Snapshot().provider == "openai");
    CHECK(c->Snapshot().thinking_level == "off");

    auto tn = c->CycleThinkingLevel();
    REQUIRE(tn.has_value());
    CHECK_FALSE(tn->has_value());

    auto m2 = c->CycleModel(true);
    REQUIRE(m2.has_value());
    REQUIRE(m2->has_value());
    CHECK((*m2)->model.id == "claude-sonnet-4-5");
    CHECK((*m2)->thinking_level == ThinkingLevel::kHigh);
    CHECK(c->Snapshot().thinking_level == "high");

    REQUIRE(c->Submit(CloseSession{}).has_value());
    CHECK_FALSE(c->CycleModel().has_value());
    CHECK_FALSE(c->CycleThinkingLevel().has_value());
  }

  SUBCASE("live CatalogUpdated refreshes context window and hot-add/remove") {
    EventLoop loop;
    IsolatedConfigEnv env;
    CreateDirectories(env.ConfigDir());
    CreateDirectories(env.DataDir());
    CreateDirectories(env.StateDir());
    LoopbackHttpServer srv{
        loop, [](std::string_view) {
          return sse::JsonResponse(
              R"({"data":[{"id":"custom-gw-model","context_window":131072}]})");
        }};
    REQUIRE(srv.ok());
    auto http = HttpClient::Create(loop);
    REQUIRE(http.has_value());
    {
      RuntimeConfig rc;
      rc.providers["gw"] = {
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .base_url = srv.BaseUrl() + "/v1"};
      rc.default_provider = "gw";
      rc.default_model = "gw/custom-gw-model";
      auto models = ModelRuntime::FromConfig(*http, std::move(rc));
      ToolPipeline pipe{loop, {.workspace_root = env.Root()}};
      auto c = OpenInMemorySession(
          loop, models, pipe, "s-live-meta",
          {.model = "gw/custom-gw-model", .provider = "gw"});
      REQUIRE(c->CurrentModelInfo().has_value());
      CHECK(c->CurrentModelInfo()->context_window == 0);
      CHECK(has_diag(c->Snapshot()));
      REQUIRE(RunTaskSync(loop, models.Catalog().Refresh({.provider = "gw",
                                                          .force_refresh = true,
                                                          .save_cache = false}))
                  .has_value());
      REQUIRE(c->CurrentModelInfo().has_value());
      CHECK(c->CurrentModelInfo()->context_window == 131072);
      CHECK_FALSE(has_diag(c->Snapshot()));
    }
    {
      auto oo = env.MakeOpenOptions();
      oo.project_trusted = false;
      oo.allow_env_mock = false;
      auto opened = ModelRuntime::Open(*http, oo);
      REQUIRE(opened.has_value());
      ModelRuntime models = std::move(*opened);
      ToolPipeline pipe{loop, {.workspace_root = env.Root()}};
      auto c = OpenInMemorySession(loop, models, pipe, "s-hot-sync");
      CHECK(c->Snapshot().model.empty());
      AddProviderRequest req{
          .name = "gw",
          .base_url = srv.BaseUrl() + "/v1",
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .auth_mode = ProviderAuthMode::kNoAuth,
          .allow_insecure_http = true,
          .default_model = std::string{"gw/custom-gw-model"}};
      REQUIRE(models.Providers().Add(req).has_value());
      CHECK(c->Snapshot().model == "gw/custom-gw-model");
      CHECK(c->Snapshot().provider == "gw");
      REQUIRE(models.Providers().Remove("gw").has_value());
      CHECK(c->Snapshot().model.empty());
      CHECK(c->Snapshot().provider.empty());
      c.reset();
      req.default_model.reset();
      REQUIRE(models.Providers().Add(req).has_value());
    }
  }
}

TEST_CASE(
    "SessionCoordinator: switch_branch turn_id resolution and full "
    "branch-replay hydration") {
  TempDir ws;
  EventLoop loop;
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .selection = {.cli_tools = std::vector<std::string>{
                         "read", "write", "edit", "bash", "codemode"}}}};
  auto rt = ModelRuntime::CreateMock(MockScript{
      .turns =
          {
              ToolTurn({MakeToolCall(
                  "tc_store_1", "codemode",
                  R"({"code":"store('branch_key', 'from_turn_1'); return load('branch_key');"})")}),
              TextTurn("Turn 1 complete."),
              ToolTurn({MakeToolCall(
                  "tc_store_2", "codemode",
                  R"({"code":"store('branch_key', 'from_turn_2'); return load('branch_key');"})")}),
              TextTurn("Turn 2 complete."),
              ToolTurn({
                  MakeToolCall("tc_store_check", "codemode",
                               R"({"code":"return load('branch_key');"})"),
                  MakeToolCall(
                      "tc_write_check", "write",
                      R"({"path":"restored.txt","content":"allowed after branch rollback"})"),
              }),
              TextTurn("Post-rollback turn complete."),
          },
  });

  auto coord = OpenInMemorySession(loop, rt, pipe, "s-full-hydration",
                                   {.model = "mock-model-a",
                                    .provider = "mock",
                                    .thinking = pike::ai::ThinkingLevel::kLow});

  // Turn 1 on mock-model-a / low.
  REQUIRE(coord->Submit(SessionCommand{SubmitPrompt{.prompt = "turn 1"}})
              .has_value());
  PumpUntil(loop, [&] { return coord->Snapshot().settled(); });
  const std::string turn1_id = coord->Snapshot().last_turn_id;
  const std::string turn1_last_cursor = coord->Snapshot().active_cursor;
  REQUIRE_FALSE(turn1_id.empty());

  // Rename the Session and change branch-scoped model and thinking choices.
  REQUIRE(coord->Submit(SessionCommand{SetSessionName{.name = "Branch Two"}})
              .has_value());
  REQUIRE(coord->Submit(SessionCommand{SwitchModel{.model = "mock-model-b"}})
              .has_value());
  REQUIRE(coord
              ->Submit(SessionCommand{
                  SetThinkingLevel{.level = pike::ai::ThinkingLevel::kHigh}})
              .has_value());

  REQUIRE(coord->Submit(SessionCommand{SubmitPrompt{.prompt = "turn 2"}})
              .has_value());
  PumpUntil(loop, [&] { return coord->Snapshot().settled(); });
  CHECK(coord->Snapshot().session_name == "Branch Two");
  CHECK(coord->Snapshot().model == "mock-model-b");
  CHECK(coord->Snapshot().thinking_level == "high");

  // Roll back by turn_id to Turn 1: must resolve to the last committed record
  // of turn1_id and restore EVERY branch-scoped state field.
  std::optional<BranchSwitched> switched_patch;
  auto sub = OnPatch<BranchSwitched>(
      *coord, [&](const BranchSwitched& p) { switched_patch = p; });
  REQUIRE(coord->Submit(SessionCommand{SwitchBranch{.turn_id = turn1_id}})
              .has_value());
  REQUIRE(switched_patch.has_value());
  CHECK(switched_patch->active_cursor == turn1_last_cursor);
  CHECK(switched_patch->model == std::optional<std::string>{"mock-model-a"});
  CHECK(switched_patch->thinking_level == std::optional<std::string>{"low"});
  CHECK(switched_patch->session_name ==
        std::optional<std::string>{"Branch Two"});

  const auto& snap = coord->Snapshot();
  CHECK(snap.active_cursor == turn1_last_cursor);
  CHECK(snap.model == "mock-model-a");
  CHECK(snap.thinking_level == "low");
  CHECK(snap.session_name == "Branch Two");

  // Next turn verifies ScriptStore was replayed from Turn 1 ('from_turn_1')
  // and write tool executes cleanly.
  REQUIRE(coord->Submit(SessionCommand{SubmitPrompt{.prompt = "verify state"}})
              .has_value());
  PumpUntil(loop, [&] { return coord->Snapshot().settled(); });
  const auto* store_check = FindRecord<ToolExecutionRecord>(
      coord->Snapshot(),
      [](const auto& t) { return t.tool_call_id == "tc_store_check"; });
  REQUIRE(store_check != nullptr);
  const auto& sc_rec = std::get<ToolExecutionRecord>(*store_check->record);
  CHECK(sc_rec.success);
  CHECK(sc_rec.content.find("from_turn_1") != std::string::npos);
  const auto* write_check = FindRecord<ToolExecutionRecord>(
      coord->Snapshot(),
      [](const auto& t) { return t.tool_call_id == "tc_write_check"; });
  REQUIRE(write_check != nullptr);
  CHECK(std::get<ToolExecutionRecord>(*write_check->record).success);

  // Unknown turn_id returns kNotFound.
  const auto missing =
      coord->Submit(SessionCommand{SwitchBranch{.turn_id = "turn-missing"}});
  CHECK_FALSE(missing.has_value());
  CHECK(missing.error().code == ErrorCode::kNotFound);
}

TEST_CASE(
    "SessionCoordinator: SessionReplaced reloads ResourceLoader and "
    "ProjectTrust on cwd change") {
  TempDir ws_a;
  TempDir ws_b;
  TempDir cfg_dir;
  TempDir sdir;

  // Workspace A has a local AGENTS.md and is trusted; Workspace B has a local
  // AGENTS.md and is untrusted.
  WriteFile(ws_a.Path() + "/AGENTS.md", "WORKSPACE_A_CONTEXT\n");
  WriteFile(ws_b.Path() + "/AGENTS.md", "WORKSPACE_B_CONTEXT\n");
  config::ProjectTrustStore trust_store{cfg_dir.Path()};
  REQUIRE(trust_store
              .Set(config::ResolvePath(ws_a.Path()),
                   config::TrustDecision::kTrusted)
              .has_value());
  REQUIRE(trust_store
              .Set(config::ResolvePath(ws_b.Path()),
                   config::TrustDecision::kUntrusted)
              .has_value());

  // Create a persisted session rooted in ws_b.
  const std::string sess_b_path = sdir.Path() + "/sess-ws-b.jsonl";
  WriteFile(sess_b_path,
            EncodeSessionHeaderJson("sess-ws-b", "2026-01-01T00:00:00.000Z",
                                    ws_b.Path()) +
                "\n" +
                EncodeSessionEntryJson(
                    "u1", "", "2026-01-01T00:00:01.000Z",
                    UserPromptRecord{.text = "hello b", .timestamp_ms = 1}) +
                "\n");

  EventLoop loop;
  ToolPipeline pipe{loop, {.workspace_root = ws_a.Path()}};
  auto rt = ModelRuntime::CreateMock({});
  auto coord = OpenDurableSession(
      loop, rt, pipe, SessionOpenSpec::New(sdir.Path(), ws_a.Path()),
      {.model = "mock-model",
       .resources = config::ResourceLoaderOptions{
           .cwd = ws_a.Path(), .config_dir = cfg_dir.Path()}});

  REQUIRE(coord->Snapshot().cwd == ws_a.Path());
  CHECK(coord->Snapshot().resources.project_trusted);
  CHECK_FALSE(coord->Snapshot().resources.context_files.empty());

  bool saw_reloaded = false;
  auto sub = OnPatch<ResourcesReloaded>(
      *coord, [&](const ResourcesReloaded&) { saw_reloaded = true; });

  REQUIRE(coord
              ->Submit(SessionCommand{
                  ResumeSession{.session_path_or_id = sess_b_path}})
              .has_value());

  CHECK(saw_reloaded);
  CHECK(coord->Snapshot().cwd == ws_b.Path());
  CHECK_FALSE(coord->Snapshot().resources.project_trusted);
  for (const auto& cf : coord->Snapshot().resources.context_files) {
    CHECK(cf.path.find(ws_a.Path()) == std::string::npos);
  }
}

TEST_CASE(
    "SessionCoordinator: InjectHistory atomic commit, handoff_id idempotency, "
    "and ReadModel projection") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;
  TempSessionDir sdir;
  auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("turn 1 ok")}});
  auto c = OpenDurableSession(
      loop, rt, pipe, SessionOpenSpec::New("", sdir.path()),
      {.system_prompt = "Genesis sys", .model = "mock-model"});

  ReadModelBase mirrored = c->Snapshot();
  std::size_t record_appended_count = 0;
  auto sub = c->Subscribe([&](const ReadModelEvent& ev) {
    if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
      ApplyReadModelPatchInPlace(mirrored, *p);
      if (std::holds_alternative<RecordAppended>(p->payload)) {
        ++record_appended_count;
      }
    }
  });

  // Validation rejects empty payload and invalid roles.
  CheckErr(c->InjectHistory(InjectHistory{}), ErrorCode::kInvalidArgument);
  CheckErr(c->InjectHistory(InjectHistory{
               .messages = {{.role = "system", .text = "bad role"}}}),
           ErrorCode::kInvalidArgument);
  CHECK(record_appended_count == 0U);

  // First commit succeeds atomically.
  const InjectHistory req{
      .handoff_id = std::string{"handoff-abc"},
      .context = "Cross-runtime handoff framing.",
      .messages =
          {
              {.role = "user", .text = "Imported user turn"},
              {.role = "assistant", .text = "Imported assistant turn"},
          },
  };
  const auto r1 = c->InjectHistory(req);
  REQUIRE(r1.has_value());
  CHECK_FALSE(r1->deduplicated);
  CHECK_FALSE(r1->record_id.empty());
  CHECK(r1->active_cursor == r1->record_id);
  CHECK(record_appended_count == 1U);
  CHECK(mirrored == c->Snapshot());

  // ReadModel distinguishes imported handoff from native turns.
  const auto stats_after_handoff = ComputeSessionStats(c->Snapshot());
  CHECK(stats_after_handoff.user_messages == 0);
  CHECK(stats_after_handoff.assistant_messages == 0);
  CHECK(stats_after_handoff.total_messages == 0);

  // Duplicate handoff_id on active lineage is an idempotent no-op.
  const auto r2 = c->InjectHistory(req);
  REQUIRE(r2.has_value());
  CHECK(r2->deduplicated);
  CHECK(r2->record_id == r1->record_id);
  CHECK(r2->active_cursor == r1->active_cursor);
  CHECK(record_appended_count == 1U);
  CHECK(c->Snapshot().records.size() == 1U);

  // SessionCommand variant path is also idempotent for duplicate handoff_id.
  REQUIRE(c->Submit(SessionCommand{req}).has_value());
  CHECK(record_appended_count == 1U);
  CHECK(c->Snapshot().records.size() == 1U);

  // Turn 1 sees expanded handoff messages after Genesis, unpolluted user
  // prompt.
  REQUIRE(PromptSync(loop, *c, "Native prompt 1").has_value());
  const auto reqs = rt.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 1U);
  REQUIRE(reqs[0].messages.size() == 3U);
  CHECK(reqs[0].messages[0].role == MessageRole::kUser);
  CHECK(reqs[0].messages[0].content.find("Cross-runtime handoff framing.") !=
        std::string::npos);
  CHECK(reqs[0].messages[1].role == MessageRole::kAssistant);
  CHECK(reqs[0].messages[1].content == "Imported assistant turn");
  CHECK(reqs[0].messages[2].role == MessageRole::kUser);
  CHECK(reqs[0].messages[2].content == "Native prompt 1");

  // Duplicate handoff_id still deduplicates even after subsequent turns.
  const auto r3 = c->InjectHistory(req);
  REQUIRE(r3.has_value());
  CHECK(r3->deduplicated);
  CHECK(r3->record_id == r1->record_id);
  CHECK(r3->active_cursor == c->Snapshot().active_cursor);

  // Switching back to root (off the original handoff branch) allows reusing
  // handoff_id on the new active lineage.
  REQUIRE(c->Submit(SessionCommand{SwitchBranch{.record_id = ""}}).has_value());
  const auto r4 = c->InjectHistory(req);
  REQUIRE(r4.has_value());
  CHECK_FALSE(r4->deduplicated);
  CHECK(r4->record_id != r1->record_id);
  CHECK(r4->active_cursor == r4->record_id);
}

TEST_CASE(
    "SessionCoordinator: <model> section freezes in SessionGenesis and stays "
    "immutable across SwitchModel") {
  IsolatedConfigEnv env;
  EventLoop loop;
  TempDir ws;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  auto rt = ModelRuntime::CreateMock({
      .turns = {TextTurn("reply-1"), TextTurn("reply-2")},
      .models =
          {
              {.id = "claude-sonnet-4",
               .name = "Claude Sonnet 4",
               .provider = "anthropic",
               .context_window = 200'000},
              {.id = "gpt-5",
               .name = "GPT-5",
               .provider = "openai",
               .context_window = 128'000},
          },
  });

  SessionCoordinator::Config cfg{
      .model = "claude-sonnet-4",
      .provider = "anthropic",
      .resources =
          pike::config::ResourceLoaderOptions{
              .cwd = ws.Path(),
              .config_dir = env.ConfigDir(),
              .no_context_files = true,
              .no_skills = true,
              .no_prompt_templates = true,
              .no_themes = true,
          },
  };
  auto c = OpenInMemorySession(loop, rt, pipe, "s-model-genesis", cfg);

  REQUIRE(PromptSync(loop, *c, "turn 1").has_value());
  const auto* gen1 = FindRecord<SessionGenesisRecord>(
      c->Snapshot(), [](const auto&) { return true; });
  REQUIRE(gen1 != nullptr);
  const std::string frozen_sys =
      RenderGenesis(std::get<SessionGenesisRecord>(*gen1->record));
  CheckHas(frozen_sys,
           "<model>\nYou are powered by the model Claude Sonnet 4 (id: "
           "claude-sonnet-4, provider: anthropic).\n</model>");

  // Switch model mid-session: SessionGenesis must remain immutable while the
  // next turn receives a tail RuntimeContextDeltaRecord updating `<model>`.
  REQUIRE(c->Submit(SwitchModel{.model = "gpt-5"}).has_value());
  REQUIRE(PromptSync(loop, *c, "turn 2").has_value());

  const auto* gen2 = FindRecord<SessionGenesisRecord>(
      c->Snapshot(), [](const auto&) { return true; });
  REQUIRE(gen2 != nullptr);
  CHECK(RenderGenesis(std::get<SessionGenesisRecord>(*gen2->record)) ==
        frozen_sys);

  const auto reqs = rt.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  CHECK(reqs[0].system == frozen_sys);
  CHECK(reqs[1].system == frozen_sys);
  CHECK(std::ranges::any_of(reqs[1].messages, [](const auto& m) {
    return m.role == MessageRole::kUser &&
           m.content.find("<system_reminder>") != std::string::npos &&
           m.content.find(
               "<model>\nYou are powered by the model GPT-5 (id: gpt-5, "
               "provider: openai).\n</model>") != std::string::npos;
  }));
}

TEST_CASE(
    "SessionCoordinator: ADR-0009 attachments, MediaBlobStore, lazy hydration, "
    "and modality gating") {
  auto make_png = []() {
    // Valid 1x1 PNG header + IHDR + IEND bytes.
    static constexpr std::uint8_t kBytes[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
        0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00,
        0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    return std::string{reinterpret_cast<const char*>(kBytes), sizeof(kBytes)};
  };
  auto make_pdf = [](std::uint32_t pages) {
    return "%PDF-1.4\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"
           "2 0 obj\n<< /Type /Pages /Count " +
           std::to_string(pages) + " >>\nendobj\n%%EOF\n";
  };

  SUBCASE(
      "persists MediaRef-only blobs, deduplicates by sha256, hydrates lazily, "
      "and degrades on missing blob") {
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    TempSessionDir sdir;
    TempDir data_dir;

    const std::string png_bytes = make_png();
    const std::string pdf_bytes = make_pdf(3);
    const std::string png_path = ws.Path() + "/pic.png";
    const std::string pdf_path = ws.Path() + "/spec.pdf";
    WriteFile(png_path, png_bytes);
    WriteFile(pdf_path, pdf_bytes);
    const std::string png_b64 = Base64Encode(std::span<const std::uint8_t>{
        reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
        png_bytes.size()});

    ModelInfo mm_model{
        .id = "mm-1",
        .provider = "anthropic",
        .input_modalities = {InputModality::kText, InputModality::kImage,
                             InputModality::kDocument},
        .context_window = 200000,
        .input_modalities_provenance = MetadataProvenance::kDeclared,
    };
    ModelInfo text_only_model{
        .id = "text-1",
        .provider = "anthropic",
        .input_modalities = {InputModality::kText},
        .context_window = 200000,
        .input_modalities_provenance = MetadataProvenance::kDeclared,
    };
    auto rt = ModelRuntime::CreateMock(
        {.turns = {TextTurn("saw both"), TextTurn("missing handled"),
                   TextTurn("text-only replay")},
         .models = {mm_model, text_only_model}});

    auto coord = OpenDurableSession(
        loop, rt, pipe, SessionOpenSpec::New("", sdir.path()),
        {.model = "mm-1", .data_dir = data_dir.Path()});

    // Submit duplicate PNG (once by path, once inline) + PDF by path.
    REQUIRE(SubmitPromptAndWait(
                loop, *coord,
                SubmitPrompt{
                    .prompt = "inspect attachments",
                    .attachments =
                        {
                            AttachmentInput{.path = png_path},
                            AttachmentInput{.data = png_b64,
                                            .mime_type = "image/png",
                                            .filename = "dup.png"},
                            AttachmentInput{.path = pdf_path},
                        },
                })
                .has_value());

    // ReadModel UserPromptRecord persists ONLY MediaRef (deduplicated to 2) and
    // zero inline content_blocks!
    const auto* rec_entry = FindRecord<UserPromptRecord>(
        coord->Snapshot(), [](const UserPromptRecord& u) {
          return u.text == "inspect attachments";
        });
    REQUIRE(rec_entry != nullptr);
    const auto& urec = std::get<UserPromptRecord>(*rec_entry->record);
    CHECK(urec.content_blocks.empty());
    REQUIRE(urec.attachments.size() == 2U);
    CHECK(urec.attachments[0].mime_type == "image/png");
    CHECK(urec.attachments[0].filename == "pic.png");
    CHECK(urec.attachments[1].mime_type == "application/pdf");
    CHECK(urec.attachments[1].filename == "spec.pdf");
    CHECK(urec.attachments[1].page_count == std::optional<std::uint32_t>{3U});

    // Blobs exist on disk in MediaBlobStore under `<data_dir>/blobs/<sha256>`.
    MediaBlobStore blob_store{data_dir.Path()};
    CHECK(blob_store.Contains(urec.attachments[0].sha256));
    CHECK(blob_store.Contains(urec.attachments[1].sha256));

    // Turn 1 inference request hydrated both ImageBlock and DocumentBlock.
    const auto reqs1 = rt.Inference().RecordedRequests();
    REQUIRE(reqs1.size() == 1U);
    bool saw_img = false, saw_doc = false;
    for (const auto& msg : reqs1[0].messages) {
      for (const auto& blk : msg.content_blocks) {
        if (const auto* ib = std::get_if<ImageBlock>(&blk)) {
          saw_img = (ib->mime_type == "image/png" && ib->data == png_b64);
        } else if (const auto* db = std::get_if<DocumentBlock>(&blk)) {
          saw_doc = (db->media_type == "application/pdf" &&
                     db->filename == "spec.pdf" &&
                     db->page_count == std::optional<std::uint32_t>{3U} &&
                     !db->data_base64.empty());
        }
      }
    }
    CHECK(saw_img);
    CHECK(saw_doc);

    // Delete the PNG blob on disk and run turn 2: historical turn 1 must
    // degrade gracefully to `[Attachment unavailable: pic.png]` while PDF still
    // hydrates!
    const auto png_blob_path = blob_store.BlobPath(urec.attachments[0].sha256);
    REQUIRE(png_blob_path.has_value());
    std::error_code rm_ec;
    REQUIRE(std::filesystem::remove(*png_blob_path, rm_ec));
    REQUIRE(PromptSync(loop, *coord, "follow up").has_value());

    const auto reqs2 = rt.Inference().RecordedRequests();
    REQUIRE(reqs2.size() == 2U);
    bool saw_unavailable = false;
    bool saw_doc_still = false;
    for (const auto& msg : reqs2[1].messages) {
      if (msg.content.find("[Attachment unavailable: pic.png]") !=
          std::string::npos) {
        saw_unavailable = true;
      }
      for (const auto& blk : msg.content_blocks) {
        if (std::holds_alternative<DocumentBlock>(blk)) {
          saw_doc_still = true;
        }
      }
    }
    CHECK(saw_unavailable);
    CHECK(saw_doc_still);

    // Switch to text-only model mid-session and run turn 3: historical replay
    // replaces unsupported image/PDF with compact text placeholders!
    REQUIRE(coord->Submit(SwitchModel{.model = "text-1"}).has_value());
    REQUIRE(PromptSync(loop, *coord, "after switch").has_value());
    const auto reqs3 = rt.Inference().RecordedRequests();
    REQUIRE(reqs3.size() == 3U);
    bool saw_img_omitted = false, saw_pdf_omitted = false, any_media = false;
    for (const auto& msg : reqs3[2].messages) {
      if (msg.content.find(
              "[Image omitted: model does not support image input]") !=
          std::string::npos) {
        saw_img_omitted = true;
      }
      if (msg.content.find(
              "[PDF omitted: model does not support document input]") !=
          std::string::npos) {
        saw_pdf_omitted = true;
      }
      for (const auto& blk : msg.content_blocks) {
        if (std::holds_alternative<ImageBlock>(blk) ||
            std::holds_alternative<DocumentBlock>(blk)) {
          any_media = true;
        }
      }
    }
    CHECK(saw_img_omitted);
    CHECK(saw_pdf_omitted);
    CHECK_FALSE(any_media);
  }

  SUBCASE(
      "new-submission modality gating: declared text-only fails media-only, "
      "strips mixed with notice, unknown provenance passes through") {
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    const std::string png_path = ws.Path() + "/shot.png";
    WriteFile(png_path, make_png());

    ModelInfo declared_text{
        .id = "text-declared",
        .provider = "anthropic",
        .input_modalities = {InputModality::kText},
        .context_window = 128000,
        .input_modalities_provenance = MetadataProvenance::kDeclared,
    };
    ModelInfo unknown_model{
        .id = "mystery-model",
        .provider = "anthropic",
        .input_modalities = {},
        .context_window = 128000,
        .input_modalities_provenance = MetadataProvenance::kUnknown,
    };
    auto rt = ModelRuntime::CreateMock(
        {.turns = {TextTurn("mixed ok"), TextTurn("unknown ok")},
         .models = {declared_text, unknown_model}});
    auto coord = OpenInMemorySession(loop, rt, pipe, "s-mod-gate",
                                     {.model = "text-declared"});

    // Media-only prompt against declared text-only model fails fast!
    CheckErr(coord->Submit(SubmitPrompt{
                 .prompt = "   ",
                 .attachments = {AttachmentInput{.path = png_path}},
             }),
             ErrorCode::kInvalidArgument);

    // Mixed text+media strips inline image, preserves text + path reference,
    // and emits a non-blocking `media` diagnostic!
    REQUIRE(SubmitPromptAndWait(
                loop, *coord,
                SubmitPrompt{
                    .prompt = "please check this screenshot",
                    .attachments = {AttachmentInput{.path = png_path}},
                })
                .has_value());
    const auto reqs1 = rt.Inference().RecordedRequests();
    REQUIRE(reqs1.size() == 1U);
    bool saw_text_ref = false, saw_img_block = false;
    for (const auto& msg : reqs1[0].messages) {
      if (msg.content.find("please check this screenshot") !=
              std::string::npos &&
          msg.content.find(png_path) != std::string::npos) {
        saw_text_ref = true;
      }
      for (const auto& blk : msg.content_blocks) {
        if (std::holds_alternative<ImageBlock>(blk)) saw_img_block = true;
      }
    }
    CHECK(saw_text_ref);
    CHECK_FALSE(saw_img_block);
    CHECK(std::ranges::any_of(coord->Snapshot().resources.diagnostics,
                              [](const config::ResourceDiagnostic& d) {
                                return d.scope == "media";
                              }));

    // Unknown provenance model passes media through to upstream untouched!
    REQUIRE(coord->Submit(SwitchModel{.model = "mystery-model"}).has_value());
    REQUIRE(SubmitPromptAndWait(
                loop, *coord,
                SubmitPrompt{
                    .prompt = "",
                    .attachments = {AttachmentInput{.path = png_path}},
                })
                .has_value());
    const auto reqs2 = rt.Inference().RecordedRequests();
    REQUIRE(reqs2.size() == 2U);
    bool saw_passthrough_img = false;
    for (const auto& msg : reqs2[1].messages) {
      for (const auto& blk : msg.content_blocks) {
        if (std::holds_alternative<ImageBlock>(blk)) {
          saw_passthrough_img = true;
        }
      }
    }
    CHECK(saw_passthrough_img);
  }
}

TEST_CASE(
    "SessionCoordinator: ADR-0009 invoked_skills, immutable expanded_text, "
    "and set_disabled_skills") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;
  TempDir cfg_dir;

  const std::string s1_path = ws.Path() + "/.pike/skills/alpha/SKILL.md";
  const std::string s2_path = ws.Path() + "/.pike/skills/beta/SKILL.md";
  const std::string s3_path = ws.Path() + "/.pike/skills/off-at-open/SKILL.md";
  const std::string tmpl_path = ws.Path() + "/.pike/prompts/audit.md";
  WriteFileWithParents(s1_path,
                       "---\nname: alpha\ndescription: Alpha skill\n---\n"
                       "ALPHA_INSTRUCTIONS_V1");
  WriteFileWithParents(s2_path,
                       "---\nname: beta\ndescription: Beta skill\n---\n"
                       "BETA_INSTRUCTIONS_V1");
  WriteFileWithParents(s3_path,
                       "---\nname: off-at-open\ndescription: Disabled\n---\n"
                       "OFF_BODY");
  WriteFileWithParents(tmpl_path, "---\ndescription: Audit\n---\nAUDIT_V1 $1");

  auto rt = ModelRuntime::CreateMock(
      {.turns = {TextTurn("t1"), TextTurn("t2"), TextTurn("t3")}});
  auto coord = OpenInMemorySession(loop, rt, pipe, "s-skills",
                                   {.model = "mock-model",
                                    .resources = config::ResourceLoaderOptions{
                                        .cwd = ws.Path(),
                                        .config_dir = cfg_dir.Path(),
                                        .project_trust_override = true,
                                        .disabled_skills = {"off-at-open"},
                                    }});

  // Disabled skill at open is rejected in invoked_skills[] and omitted from
  // ReadResources.skills.
  CHECK(coord->Snapshot().resources.disabled_skills ==
        std::vector<std::string>{"off-at-open"});
  CheckErr(coord->Submit(SubmitPrompt{.prompt = "try",
                                      .invoked_skills = {"off-at-open"}}),
           ErrorCode::kInvalidArgument);
  CheckErr(coord->Submit(SubmitPrompt{.prompt = "try",
                                      .invoked_skills = {"does-not-exist"}}),
           ErrorCode::kNotFound);

  // Turn 1 invokes both `alpha` and prompt template `/audit target`.
  REQUIRE(SubmitPromptAndWait(loop, *coord,
                              SubmitPrompt{.prompt = "/audit target",
                                           .invoked_skills = {"alpha"}})
              .has_value());

  const auto* gen1 = FindRecord<SessionGenesisRecord>(
      coord->Snapshot(), [](const auto&) { return true; });
  REQUIRE(gen1 != nullptr);
  const std::string frozen_sys =
      RenderGenesis(std::get<SessionGenesisRecord>(*gen1->record));
  CheckHas(frozen_sys, "<name>alpha</name>");
  CHECK(frozen_sys.find("off-at-open") == std::string::npos);

  const auto* u1_entry = FindRecord<UserPromptRecord>(
      coord->Snapshot(),
      [](const UserPromptRecord& u) { return u.text == "/audit target"; });
  REQUIRE(u1_entry != nullptr);
  const auto& u1 = std::get<UserPromptRecord>(*u1_entry->record);
  CHECK(u1.text == "/audit target");
  CHECK(u1.invoked_skills == std::vector<std::string>{"alpha"});
  CHECK(u1.template_name == std::optional<std::string>{"audit"});
  CheckHas(u1.expanded_text, "ALPHA_INSTRUCTIONS_V1");
  CheckHas(u1.expanded_text, "AUDIT_V1 target");

  // Mutate SKILL.md and prompt template on disk AFTER turn 1, then run turn 2:
  // replay of turn 1 MUST remain 100% immutable (KV-cache deterministic)!
  WriteFile(s1_path,
            "---\nname: alpha\ndescription: Alpha skill\n---\n"
            "ALPHA_INSTRUCTIONS_V2");
  WriteFile(tmpl_path, "---\ndescription: Audit\n---\nAUDIT_V2 $1");
  REQUIRE(PromptSync(loop, *coord, "turn 2").has_value());
  const auto reqs = rt.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  REQUIRE(reqs[1].messages.size() >= 3U);
  CheckHas(reqs[1].messages[0].content, "ALPHA_INSTRUCTIONS_V1");
  CheckHas(reqs[1].messages[0].content, "AUDIT_V1 target");
  CHECK(reqs[1].messages[0].content.find("ALPHA_INSTRUCTIONS_V2") ==
        std::string::npos);

  // Mid-session SetDisabledSkills disables `beta`: updates disabled_skills and
  // rejects `beta` in future invoked_skills[], while deferring the
  // RuntimeContextDeltaRecord until the next inference turn (lazy staging)
  // WITHOUT mutating frozen SessionGenesis or re-emitting `<skills>`!
  REQUIRE(coord
              ->Submit(
                  SetDisabledSkills{.disabled_skills = {"off-at-open", "beta"}})
              .has_value());
  CHECK(coord->Snapshot().resources.disabled_skills ==
        std::vector<std::string>{"beta", "off-at-open"});
  CheckErr(coord->Submit(
               SubmitPrompt{.prompt = "try beta", .invoked_skills = {"beta"}}),
           ErrorCode::kInvalidArgument);

  // Lazy staging: no eager delta record is committed before turn 3.
  CHECK(FindRecord<RuntimeContextDeltaRecord>(
            coord->Snapshot(), [](const RuntimeContextDeltaRecord& d) {
              return d.disabled_skills.has_value();
            }) == nullptr);

  // Frozen SessionGenesis is completely unchanged!
  const auto* gen2 = FindRecord<SessionGenesisRecord>(
      coord->Snapshot(), [](const auto&) { return true; });
  REQUIRE(gen2 != nullptr);
  CHECK(RenderGenesis(std::get<SessionGenesisRecord>(*gen2->record)) ==
        frozen_sys);

  // Turn 3 commits the atomic RuntimeContextDeltaRecord (with structured
  // disabled_skills, short note, and NO `<skills>` section rewrite) and
  // delivers it as a `<system_reminder>` while keeping `req.system ==
  // frozen_sys`.
  REQUIRE(PromptSync(loop, *coord, "turn 3").has_value());
  const auto* delta_entry = FindRecord<RuntimeContextDeltaRecord>(
      coord->Snapshot(), [](const RuntimeContextDeltaRecord& d) {
        return d.disabled_skills.has_value() &&
               d.content.find("beta") != std::string::npos;
      });
  REQUIRE(delta_entry != nullptr);
  const auto& delta_rec =
      std::get<RuntimeContextDeltaRecord>(*delta_entry->record);
  CHECK(delta_rec.sections.empty());
  CHECK(delta_rec.disabled_skills ==
        std::optional<std::vector<std::string>>{{"beta", "off-at-open"}});

  const auto reqs3 = rt.Inference().RecordedRequests();
  REQUIRE(reqs3.size() == 3U);
  CHECK(reqs3[2].system == frozen_sys);
  CHECK(std::ranges::any_of(reqs3[2].messages, [](const auto& m) {
    return m.role == MessageRole::kUser &&
           m.content.find("<system_reminder>") != std::string::npos &&
           m.content.find("beta") != std::string::npos &&
           m.content.find("<skills>") == std::string::npos;
  }));
}
