#include "JsonContractChecks.hpp"
#include "TestDsl.hpp"
#include "pike/config/ProviderCredentialStore.hpp"

#include <deque>
#include <functional>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using namespace pike::testing;
namespace sse = pike::test::sse;

using P = ProviderProtocol;
using TL = ThinkingLevel;
using MP = MetadataProvenance;

ModelMessage User(std::string t, std::vector<ContentBlock> b = {}) {
  return {.role = MessageRole::kUser,
          .content = std::move(t),
          .content_blocks = std::move(b)};
}
ModelMessage Asst(std::vector<AssistantBlock> b) {
  return {.role = MessageRole::kAssistant, .blocks = std::move(b)};
}
ModelMessage Tool(std::string id, std::string t,
                  std::vector<ContentBlock> b = {}) {
  return {.role = MessageRole::kTool,
          .content = std::move(t),
          .tool_call_id = std::move(id),
          .content_blocks = std::move(b)};
}
ContentBlock Img(std::string d, std::string m = "image/png") {
  return ImageBlock{.data = std::move(d), .mime_type = std::move(m)};
}
AssistantBlock Think(std::string t, std::string s = {}) {
  return ThinkingBlock{.thinking = std::move(t), .signature = std::move(s)};
}
AssistantBlock ToolUse(std::string id, std::string n, std::string j) {
  return ToolUseBlock{
      .id = std::move(id), .name = std::move(n), .input_json = std::move(j)};
}
ProviderRouteConfig Route(std::optional<P> p, std::string u, std::string k = {},
                          std::string pn = {}) {
  return {.protocol = p,
          .protocol_name = std::move(pn),
          .base_url = std::move(u),
          .api_key = std::move(k)};
}
RuntimeConfig FourProtoCfg(const std::string& url, bool gw_v1 = false,
                           bool gw_key = true) {
  RuntimeConfig c{};
  c.providers["ant"] = Route(P::kAnthropicMessages, url, "sk-ant");
  c.providers["oai"] = Route(P::kOpenAiResponses, url, "sk-oai");
  c.providers["gem"] = Route(P::kGeminiGenerateContent, url, "sk-gem");
  c.providers["gw"] = Route(P::kOpenAiChatCompletions,
                            gw_v1 ? url + "/v1" : url, gw_key ? "sk-gw" : "");
  return c;
}
InferenceRequest UReq(std::string m, std::string t = "hi") {
  return {.model = std::move(m), .messages = {User(std::move(t))}};
}
Status StreamSync(EventLoop& loop, ModelRuntime& rt, const InferenceRequest& r,
                  StreamEventCollector* col = nullptr) {
  return RunTaskSync(
      loop, rt.Inference().Stream(
                r, col ? col->Callback() : ModelRuntime::EventCallback{}));
}

template <typename R, typename Mk>
void VerifyCancel(EventLoop& loop, HttpClient& http, const RuntimeConfig& cfg,
                  Mk mk, bool destroy_owner = false) {
  {
    ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
    CancelSource cs;
    std::optional<R> out;
    auto op =
        StartTask(loop, mk(rt, cs.Token()), [&](R r) { out = std::move(r); });
    CHECK(http.InFlightCount() == 1U);
    cs.Cancel();
    REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    REQUIRE(out.has_value());
    CheckErr(*out, ErrorCode::kCancelled);
    CHECK(http.InFlightCount() == 0U);
  }
  {
    ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
    auto op = StartTask(loop, mk(rt, CancelToken{}), [](R) {});
    CHECK(http.InFlightCount() == 1U);
    op.Cancel();
    CHECK(http.InFlightCount() == 0U);
  }
  if (destroy_owner) {
    auto rt = std::make_optional(ModelRuntime::FromConfig(http, cfg));
    std::optional<R> out;
    auto op = StartTask(loop, mk(*rt, CancelToken{}),
                        [&](R r) { out = std::move(r); });
    CHECK(http.InFlightCount() == 1U);
    rt.reset();
    REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + std::chrono::seconds{2})
                .has_value());
    REQUIRE(out.has_value());
    REQUIRE_FALSE(out->has_value());
    CHECK(http.InFlightCount() == 0U);
  }
}

}  // namespace

TEST_CASE(
    "ProviderTypes: presets, validation, loopback, inference, provenance") {
  SUBCASE("wire names, presets, validation") {
    constexpr std::tuple<std::string_view, P, std::string_view,
                         std::string_view, std::string_view, std::string_view>
        kP[] = {
            {"anthropic", P::kAnthropicMessages, "anthropic-messages",
             "https://api.anthropic.com", "ANTHROPIC_API_KEY", ""},
            {"openai", P::kOpenAiResponses, "openai-responses",
             "https://api.openai.com", "OPENAI_API_KEY", ""},
            {"gemini", P::kGeminiGenerateContent, "google-generative-ai",
             "https://generativelanguage.googleapis.com", "GEMINI_API_KEY",
             "GOOGLE_API_KEY"},
            {"openrouter", P::kOpenAiChatCompletions, "openai-completions",
             "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY", ""},
    };
    REQUIRE(ProviderPresets().size() == 4);
    for (const auto& [name, proto, api, url, e1, e2] : kP) {
      CAPTURE(name);
      CHECK(ProtocolWireApiName(proto) == api);
      CHECK(DefaultBaseUrlForProtocol(proto) == url);
      const auto* p = FindProviderPreset(name);
      REQUIRE(p != nullptr);
      CHECK(p->protocol == proto);
      CHECK(p->primary_api_key_env == e1);
      CHECK(p->fallback_api_key_env == e2);
    }
    CHECK(FindProviderPreset("unknown_vendor") == nullptr);
    for (const auto& [n, ok] :
         std::initializer_list<std::pair<std::string_view, bool>>{
             {"my-gw_1.local", true},
             {"", false},
             {" lead", false},
             {"bad/name", false}}) {
      CAPTURE(n);
      CHECK(ValidateProviderName(n).has_value() == ok);
    }
    for (const auto& [n, ok] :
         std::initializer_list<std::pair<std::string_view, bool>>{
             {"MY_API_KEY_2", true},
             {"", false},
             {"1STARTS_DIGIT", false},
             {"BAD-DASH", false}}) {
      CAPTURE(n);
      CHECK(ValidateEnvVarName(n).has_value() == ok);
    }
    constexpr std::tuple<std::string_view, bool, std::string_view, bool, bool>
        kU[] = {
            {"  HTTPS://api.example.com/v1///  ", false,
             "https://api.example.com/v1", false, false},
            {"http://127.0.0.1:8080/v1/", false, "http://127.0.0.1:8080/v1",
             true, false},
            {"http://gw.internal:8080/v1", true, "http://gw.internal:8080/v1",
             false, true},
    };
    for (const auto& [raw, allow, norm, lb, ins] : kU) {
      CAPTURE(raw);
      const auto r = ValidateAndNormalizeUrl(raw, allow);
      REQUIRE(r.has_value());
      CHECK(r->normalized_url == norm);
      CHECK(r->is_loopback == lb);
      CHECK(r->is_insecure_http == ins);
    }
    for (std::string_view bad : {"http://gw.internal:8080/v1", "ftp://host",
                                 "https://", "https://a b.com"}) {
      CAPTURE(bad);
      CheckErr(ValidateAndNormalizeUrl(bad), ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE("inference, loopback, MetadataProvenance") {
    for (const auto& [pr, u, exp] : std::initializer_list<
             std::tuple<std::string_view, std::string_view, P>>{
             {"anthropic", "https://custom.local", P::kAnthropicMessages},
             {"custom", "https://api.openai.com/v1", P::kOpenAiResponses},
             {"custom", "https://generativelanguage.googleapis.com",
              P::kGeminiGenerateContent},
             {"custom", "http://127.0.0.1:8000", P::kOpenAiChatCompletions}}) {
      CAPTURE(pr);
      CAPTURE(u);
      CHECK(InferDefaultProtocol(pr, u) == exp);
    }
    for (const auto& [id, exp] :
         std::initializer_list<std::pair<std::string_view, std::string_view>>{
             {"claude-sonnet-4-6", "anthropic"},
             {"GPT-5.2", "openai"},
             {"o3-mini", "openai"},
             {"codex-mini", "openai"},
             {"gemini-2.5-pro", "gemini"},
             {"llama-3.3-70b", ""}}) {
      CAPTURE(id);
      CHECK(InferProviderPresetFromModelId(id) == exp);
    }
    for (const auto& [u, ok] :
         std::initializer_list<std::pair<std::string_view, bool>>{
             {"http://localhost", true},
             {"http://localhost:8080/v1", true},
             {"https://LOCALHOST:8443/v1", true},
             {"http://localhost?foo=bar", true},
             {"http://127.0.0.1", true},
             {"http://127.0.0.1:11434/v1", true},
             {"https://127.0.0.1:8443", true},
             {"http://[::1]", true},
             {"http://[::1]:8080/v1", true},
             {"https://[::1]:8443/v1", true},
             {"", false},
             {"http://localhost.evil.com/v1", false},
             {"https://localhost.evil.com:8080/v1", false},
             {"http://127.0.0.1.evil.com/v1", false},
             {"http://127.0.0.10:8080/v1", false},
             {"http://localhost@evil.com/v1", false},
             {"http://[::1].evil.com/v1", false},
             {"http://[::1]evil/v1", false},
             {"http://192.168.1.5:8080/v1", false},
             {"https://api.openai.com/v1", false},
             {"ftp://localhost:8080/v1", false}}) {
      CAPTURE(u);
      CHECK(IsLoopbackUrl(u) == ok);
    }
    for (const auto& [p, n] :
         std::initializer_list<std::pair<MP, std::string_view>>{
             {MP::kUnknown, "unknown"},
             {MP::kDeclared, "declared"},
             {MP::kDiscovered, "discovered"},
             {MP::kCached, "cached"},
             {MP::kHeuristic, "heuristic"}}) {
      CAPTURE(n);
      CHECK(MetadataProvenanceName(p) == n);
      CHECK(ParseMetadataProvenance(p == MP::kDiscovered ? "DISCOVERED" : n) ==
            p);
    }
    CHECK_FALSE(ParseMetadataProvenance("bogus").has_value());
  }
}

TEST_CASE("ModelRuntime::CreateMock: turns, hooks, env, cancel, teardown") {
  SUBCASE("builders, SSE replay, RecordedRequests, const views") {
    const auto sse_text = ReadFileToString(std::string{TestFixtureDir()} +
                                           "/mock_openai_hello.sse");
    REQUIRE(sse_text.has_value());
    ModelRuntime rt = ModelRuntime::CreateMock({
        .turns = {MockTurn::Text("first reply"),
                  MockTurn::ToolCall("call_1", "read", R"({"path":"a.txt"})",
                                     "checking "),
                  MockTurn::Sse(*sse_text),
                  MockTurn::Fail(ErrorCode::kRateLimited, "slow down")},
        .models = {{.id = "mock-fast",
                    .name = "Mock Fast",
                    .provider = "mock",
                    .reasoning_levels = {TL::kLow, TL::kHigh}}},
    });
    const ModelRuntime& crt = rt;
    auto cat = rt.Catalog();
    auto inf = rt.Inference();
    ModelRuntime::ConstCatalogView ccat = cat;
    const ModelRuntime::ConstCatalogView& ccat_ref = cat;
    ModelRuntime::ConstInferenceView cinf = inf;
    CHECK(inf.IsMock());
    CHECK(crt.Inference().IsMock());
    CHECK(cinf.IsMock());
    CHECK(cinf.RecordedRequests().empty());
    CHECK(ccat.HasReadyProvider());
    CHECK(ccat.AvailableModels().size() == 1U);
    CHECK(ccat.DefaultModel() == "mock-fast");
    CHECK(ccat_ref.IsOffline());
    CHECK(ccat_ref.ResolveModel("mock-fast").has_value());

    struct Turn {
      const char *name, *prompt, *text;
      std::optional<FinishReason> fin;
      bool call{false};
      std::optional<ErrorCode> err{};
    };
    constexpr Turn kT[] = {
        {"text", "hi", "first reply", FinishReason::kStop},
        {"tool", "read a", "checking ", FinishReason::kToolCalls, true},
        {"sse", "", "Hello, world \xf0\x9f\x8e\x89", FinishReason::kStop},
        {"fail", "", "", std::nullopt, false, ErrorCode::kRateLimited},
    };
    for (const auto& tc : kT) {
      CAPTURE(tc.name);
      StreamEventCollector col;
      InferenceRequest req{.model = "mock-fast"};
      if (*tc.prompt) req.messages = {User(tc.prompt)};
      auto r = DriveTask(rt.Inference().Stream(req, col.Callback()));
      REQUIRE(r.Done());
      const Status st = r.TakeOutcome();
      if (tc.err) {
        CheckErr(st, *tc.err);
        CHECK_FALSE(st.error().partial_output_emitted);
      } else {
        REQUIRE(st.has_value());
        CHECK(col.text == tc.text);
        CHECK(col.finish == tc.fin);
      }
      if (tc.call) {
        REQUIRE(col.calls.size() == 1);
        CHECK(col.calls[0].id == "call_1");
        CHECK(col.calls[0].name == "read");
        CHECK(col.calls[0].arguments == R"({"path":"a.txt"})");
      }
    }
    const auto rec = crt.Inference().RecordedRequests();
    REQUIRE(rec.size() == 4);
    CHECK(rec[0].messages[0].content == "hi");
    CHECK(rec[1].messages[0].content == "read a");
  }

  SUBCASE("MockStreamHook replay, mid-flight error, CancelToken, RAII") {
    std::optional<MockStreamControl> susp;
    int cancels = 0;
    ModelRuntime rt = ModelRuntime::CreateMock({
        .turns = {MockTurn::Text("scripted-turn-0")},
        .hook = [&](const InferenceRequest&,
                    MockStreamControl ctl) -> MockCancelCallback {
          if (ctl.turn_index == 0) {
            ctl.replay_scripted();
            return {};
          }
          susp = ctl;
          return [&]() { ++cancels; };
        },
    });
    {
      StreamEventCollector col;
      auto r =
          DriveTask(rt.Inference().Stream({.model = "mock"}, col.Callback()));
      REQUIRE(r.Done());
      REQUIRE(r.TakeOutcome().has_value());
      CHECK(col.text == "scripted-turn-0");
    }
    {
      StreamEventCollector col;
      auto r =
          DriveTask(rt.Inference().Stream({.model = "mock"}, col.Callback()));
      CHECK_FALSE(r.Done());
      REQUIRE(susp.has_value());
      susp->emit(TextDelta{"half-"});
      CHECK(col.text == "half-");
      CHECK_FALSE(r.Done());
      susp->finish(Fail(ErrorCode::kUpstreamServerError, "drop"));
      REQUIRE(r.Done());
      const Status st = r.TakeOutcome();
      CheckErr(st, ErrorCode::kUpstreamServerError);
      CHECK(st.error().partial_output_emitted);
      susp.reset();
    }
    {
      CancelSource cs;
      StreamEventCollector col;
      auto r = DriveTask(
          rt.Inference().Stream({.model = "mock"}, col.Callback(), cs.Token()));
      CHECK_FALSE(r.Done());
      REQUIRE(susp.has_value());
      susp->emit(TextDelta{"before-cancel"});
      cs.Cancel();
      REQUIRE(r.Done());
      CHECK(cancels == 1);
      CheckErr(r.TakeOutcome(), ErrorCode::kCancelled);
      susp->emit(TextDelta{"ignored"});
      susp->finish(Ok());
      CHECK(col.text == "before-cancel");
      susp.reset();
    }
    {
      StreamEventCollector col;
      {
        auto r =
            DriveTask(rt.Inference().Stream({.model = "mock"}, col.Callback()));
        CHECK_FALSE(r.Done());
        REQUIRE(susp.has_value());
      }
      CHECK(cancels == 2);
      susp->emit(TextDelta{"late"});
      susp->finish(Ok());
      CHECK(col.text.empty());
    }
  }

  SUBCASE(
      "rich SSE replay, partial failure, exhaustion, env, capture, cancel") {
    const auto rich = ReadFileToString(std::string{TestFixtureDir()} +
                                       "/mock_openai_reasoning_usage.sse");
    REQUIRE(rich.has_value());
    ModelRuntime rt = ModelRuntime::CreateMock({.sse_replay = *rich});
    std::vector<StreamEvent> evs;
    auto r = DriveTask(rt.Inference().Stream(
        {}, [&](const StreamEvent& e) { evs.push_back(e); }));
    REQUIRE(r.Done());
    REQUIRE(r.TakeOutcome().has_value());
    REQUIRE(evs.size() == 6);
    CHECK(std::get<ReasoningDelta>(evs[0]).text ==
          "Checking the image and files. ");
    CHECK(std::get<ThinkingSignature>(evs[1]).signature ==
          "sig_think_opaque_v2");
    CHECK(std::get<TextDelta>(evs[2]).text == "All clear.");
    CHECK(std::get<TextSignature>(evs[3]).signature == "sig_text_opaque_v2");
    const auto& u = std::get<TokenUsage>(evs[5]);
    CHECK(u.input == 100);
    CHECK(u.cache_read == 900);
    CHECK(u.cache_write_1h == std::optional<std::uint64_t>{50});
    CHECK(u.reasoning == std::optional<std::uint64_t>{30});
    REQUIRE(u.cost.has_value());
    CHECK(u.cost->total == doctest::Approx(0.00252));
    CHECK(u.cost->total_from_provider);

    ModelRuntime partial = ModelRuntime::CreateMock(
        {.events = {TextDelta{"p1"}},
         .terminal_error = Fail(ErrorCode::kRateLimited, "limit")
                               .WithSysOrHttpCode(429)
                               .WithRetryAfterMs(500)});
    const Status st1 =
        DriveTask(partial.Inference().Stream({}, [](const auto&) {
        })).TakeOutcome();
    CheckErr(st1, ErrorCode::kRateLimited);
    CHECK(st1.error().partial_output_emitted);
    CHECK(st1.error().sys_or_http_code == 429);
    CHECK(st1.error().retry_after_ms == 500);

    ModelRuntime one =
        ModelRuntime::CreateMock({.turns = {MockTurn::Text("only")}});
    REQUIRE(
        DriveTask(one.Inference().Stream({}, {})).TakeOutcome().has_value());
    CheckErr(DriveTask(one.Inference().Stream({}, {})).TakeOutcome(),
             ErrorCode::kInternal);

    ScopedEnv sse("PIKE_MOCK_SSE"), sse_dir("PIKE_MOCK_SSE_DIR"),
        err("PIKE_MOCK_ERROR"), cap("PIKE_MOCK_CAPTURE_DIR");
    CHECK_FALSE(MockScriptFromEnv()->events.empty());
    err.Set("NoSuchCode");
    CheckErr(MockScriptFromEnv(), ErrorCode::kInvalidArgument);
    err.Set("RateLimited:limit hit");
    CHECK(MockScriptFromEnv()->terminal_error->code == ErrorCode::kRateLimited);
    err.Unset();
    sse.Set("/nonexistent/fix.sse");
    CheckErr(MockScriptFromEnv(), ErrorCode::kIoError);
    sse.Unset();

    TempDir dir;
    sse_dir.Set(dir.Path());
    CheckErr(MockScriptFromEnv(), ErrorCode::kInvalidArgument);
    const std::string turn_sse = sse::StreamBuilder{}
                                     .ChatDelta("ok")
                                     .ChatDone()
                                     .ChatDelta({}, {}, "stop")
                                     .Build();
    REQUIRE(TryWriteFile(dir.Path() + "/turn-0.sse", turn_sse));
    REQUIRE(TryWriteFile(dir.Path() + "/turn-1.sse", turn_sse));
    err.Set("RateLimited:last");
    const auto sc = MockScriptFromEnv();
    REQUIRE(sc.has_value());
    REQUIRE(sc->turns.size() == 2);
    CHECK_FALSE(sc->turns[0].terminal_error.has_value());
    CHECK(sc->turns[1].terminal_error->code == ErrorCode::kRateLimited);

    TempDir cap_dir;
    REQUIRE_FALSE(cap_dir.Path().empty());
    cap.Set(cap_dir.Path());
    ModelRuntime crt2 = ModelRuntime::CreateMock(
        {.events = {StreamFinished{FinishReason::kStop}}});
    InferenceRequest req{
        .model = "anthropic/claude-opus-4-6",
        .messages = {User("", {Img("iVBORw==")}), Asst({Think("r", "sig-t")})},
        .thinking = TL::kXHigh,
        .cache = {.retention = CacheRetention::kLong}};
    REQUIRE(
        DriveTask(crt2.Inference().Stream(req, {})).TakeOutcome().has_value());
    const auto c = ParseJson(ReadFile(cap_dir.Path() + "/request-0.json"));
    CHECK(c.GetString("thinking") == "xhigh");
    CHECK(c.GetString("cache_retention") == "long");
    const auto& msgs = RequireArray(c, "messages", 2U);
    CHECK(JsonPath(msgs[0], "content_blocks", 0U).GetString("data") ==
          "iVBORw==");
    CHECK(JsonPath(msgs[1], "blocks", 0U).GetString("signature") == "sig-t");

    EventLoop loop;
    for (const bool via_ev : {false, true}) {
      CAPTURE(via_ev);
      CancelSource cs;
      int cb = 0, ev_n = 0, dn = 0;
      MockScript ms{};
      ms.hook = [&](const InferenceRequest&,
                    MockStreamControl ctl) -> MockCancelCallback {
        if (via_ev)
          ctl.emit(TextDelta{"partial"});
        else
          cs.Cancel();
        return [&]() { ++cb; };
      };
      ModelRuntime mr = ModelRuntime::CreateMock(std::move(ms));
      std::optional<Status> res;
      const OpId done = loop.CreateOp();
      auto h = StartTask(
          loop,
          mr.Inference().Stream(
              {.model = "mock"},
              via_ev ? ModelRuntime::EventCallback{[&](const StreamEvent&) {
                ++ev_n;
                cs.Cancel();
              }}
                     : ModelRuntime::EventCallback{},
              cs.Token()),
          [&](Status st) {
            ++dn;
            res = std::move(st);
            loop.Complete(done);
          });
      if (!res)
        REQUIRE(loop.RunUntil(done, EventLoop::Now() + std::chrono::seconds{2})
                    .has_value());
      h.Cancel();
      REQUIRE(res.has_value());
      CHECK(dn == 1);
      CHECK(cb == 1);
      if (via_ev) CHECK(ev_n == 1);
      CheckErr(*res, ErrorCode::kCancelled);
      CHECK(res->error().partial_output_emitted == via_ev);
    }

    for (const auto& [name, turn] :
         std::initializer_list<std::pair<const char*, MockTurn>>{
             {"scripted",
              {.events = {TextDelta{"first"}, TextDelta{"second"},
                          StreamFinished{FinishReason::kStop}}}},
             {"sse_replay", MockTurn::Sse(sse::StreamBuilder{}
                                              .ChatDelta("one")
                                              .ChatDelta("two")
                                              .ChatDone()
                                              .Build())}}) {
      CAPTURE(name);
      auto dr = std::make_optional(ModelRuntime::CreateMock({.turns = {turn}}));
      int seen = 0;
      const Status st = RunTaskSync(
          loop,
          dr->Inference().Stream({.model = "mock"}, [&](const StreamEvent&) {
            ++seen;
            dr.reset();
          }));
      CHECK(seen == 1);
      CHECK_FALSE(dr.has_value());
      CheckErr(st, ErrorCode::kCancelled);
      CHECK(st.error().partial_output_emitted);
    }

    ModelRuntime orig = ModelRuntime::CreateMock({});
    ModelRuntime moved = std::move(orig);
    (void)moved;
    CheckErr(StreamSync(loop, orig, {.model = "mock"}), ErrorCode::kInternal);
    CheckErr(RunTaskSync(loop, orig.Catalog().Refresh()), ErrorCode::kInternal);
    CheckErr(RunTaskSync(loop, orig.Catalog().PrepareForExecution()),
             ErrorCode::kInternal);
    CheckErr(RunTaskSync(loop,
                         orig.Providers().Probe(SavedProviderTarget{"openai"})),
             ErrorCode::kInternal);
    CheckErr(RunTaskSync(loop, orig.Providers().Reload()),
             ErrorCode::kInternal);
  }
}

TEST_CASE("ModelRuntime::FromConfig: four-protocol streaming & wire encoding") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::string last_body;
  bool rich = true;
  LoopbackHttpServer srv(loop, [&](std::string_view raw) -> HttpResponseScript {
    auto p = ParseRecordedRequest(raw);
    last_body = p.body;
    if (p.target == "/v1/messages") {
      if (!rich) return sse::StreamBuilder{}.AnthropicMessageStop().Response();
      constexpr std::string_view kParts[] = {R"({"path":)", R"("a.cpp"})"};
      return sse::StreamBuilder{}
          .AnthropicMessageStart(1000, 500)
          .AnthropicThinking(0, "plan", "sig_ant")
          .AnthropicText(1, "hello ant")
          .AnthropicToolUse(2, "tu_1", "read", kParts)
          .AnthropicMessageDelta("tool_use", 200)
          .AnthropicMessageStop()
          .Response();
    }
    if (p.target == "/v1/responses") {
      if (!rich) return sse::StreamBuilder{}.ResponsesCompleted().Response();
      return sse::StreamBuilder{}
          .ResponsesReasoningDelta("think-oai")
          .ResponsesReasoningDone(0, "enc_sig_1")
          .ResponsesTextDelta("hello oai")
          .ResponsesFunctionCallAdded(1, "fc_1", "bash")
          .ResponsesFunctionCallArgsDelta(1, R"({"cmd":"ls"})")
          .ResponsesFunctionCallDone(1, "fc_1", "bash")
          .ResponsesCompleted(
              R"({"usage":{"input_tokens":500,"output_tokens":100,"input_tokens_details":{"cached_tokens":100},"output_tokens_details":{"reasoning_tokens":40}}})")
          .Response();
    }
    if (p.target.find(":streamGenerateContent") != std::string::npos) {
      if (!rich) return sse::StreamBuilder{}.GeminiStop().Response();
      return sse::StreamBuilder{}
          .GeminiCandidate(
              R"([{"thought":true,"text":"gem-plan","thoughtSignature":"gem_ts"},{"text":"hello gem","thoughtSignature":"gem_txt"},{"functionCall":{"id":"gc_1","name":"read","args":{"path":"x"}}}])",
              "STOP",
              R"({"promptTokenCount":300,"candidatesTokenCount":50,"cachedContentTokenCount":50,"thoughtsTokenCount":20})")
          .Response();
    }
    if (p.target == "/v1/chat/completions") {
      if (!rich) return sse::StreamBuilder{}.ChatDone().Response();
      return sse::StreamBuilder{}
          .ChatToolCallDelta(0, "cc_1", "bash", R"({"cmd":"pwd"})",
                             "hello compat", "compat-think")
          .ChatDelta({}, {}, "tool_calls",
                     R"({"prompt_tokens":400,"completion_tokens":100})")
          .ChatDone()
          .Response();
    }
    return {.status = 404, .chunks = {"not found"}};
  });
  REQUIRE(srv.ok());

  RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl());
  cfg.providers["openrouter"] =
      Route(P::kOpenAiChatCompletions, srv.BaseUrl() + "/v1", "sk-or");
  cfg.declared_models["ant"] = {
      {.id = "claude-sonnet-4",
       .reasoning_levels = std::vector<TL>{TL::kLow, TL::kMedium},
       .pricing = ModelPricing{3.0, 15.0, 0.3, 0.0}}};
  cfg.declared_models["oai"] = {
      {.id = "gpt-5",
       .reasoning_levels = std::vector<TL>{TL::kLow, TL::kHigh},
       .pricing = ModelPricing{}}};
  cfg.declared_models["gem"] = {
      {.id = "gemini-2.5-pro", .reasoning_levels = std::vector<TL>{TL::kHigh}}};
  cfg.declared_models["gw"] = {
      {.id = "local-chat", .reasoning_levels = std::vector<TL>{TL::kMedium}}};
  cfg.declared_models["openrouter"] = {
      {.id = "anthropic/claude-sonnet-4-5",
       .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)}};
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  SUBCASE("streaming deltas, reasoning, tools, thinking clamp, pricing") {
    CHECK_FALSE(rt.Inference().IsMock());
    CHECK(rt.Inference().RecordedRequests().empty());
    const ToolSchema schema{
        "read", "read file",
        R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","additionalProperties":false})"};
    struct Case {
      const char *name, *reas, *tsig, *txt, *txtsig, *cid, *args;
      InferenceRequest req;
      std::optional<double> cost;
      std::function<void(const StreamEventCollector&, const json::Value&)>
          check;
    };
    const Case kCases[] = {
        {"anthropic",
         "plan",
         "sig_ant",
         "hello ant",
         "",
         "tu_1",
         R"({"path":"a.cpp"})",
         {.model = "ant/claude-sonnet-4",
          .system = "sys",
          .messages = {User("hi"),
                       Asst({Think("old", "old_sig"), TextBlock{"prev"}}),
                       User("next")},
          .tools = {schema},
          .thinking = TL::kMax,
          .cache = {.retention = CacheRetention::kLong,
                    .message_breakpoints = {2}}},
         1000 * 3.0 / 1e6 + 200 * 15.0 / 1e6 + 500 * 0.3 / 1e6,
         [](const StreamEventCollector& c, const json::Value& b) {
           CHECK(c.finish == FinishReason::kToolCalls);
           CHECK(b.GetString("model") == "claude-sonnet-4");
           const auto bt =
               RequireField(b, "thinking").GetDouble("budget_tokens");
           REQUIRE(bt.has_value());
           CHECK(*bt == doctest::Approx(8192));
         }},
        {"openai_responses",
         "think-oai",
         "enc_sig_1",
         "hello oai",
         "",
         "fc_1",
         R"({"cmd":"ls"})",
         {.model = "oai/gpt-5",
          .system = "sys",
          .messages = {User("go")},
          .tools = {schema},
          .thinking = TL::kHigh,
          .session_id = "sess-123"},
         0.0,
         [](const StreamEventCollector& c, const json::Value&) {
           CHECK(c.usage->input == 400);
           CHECK(c.usage->cache_read == 100);
           CHECK(c.usage->reasoning == std::optional<std::int64_t>{40});
         }},
        {"gemini",
         "gem-plan",
         "gem_ts",
         "hello gem",
         "gem_txt",
         "gc_1",
         nullptr,
         {.model = "gem/gemini-2.5-pro",
          .system = "sys",
          .messages = {User("go")},
          .tools = {schema},
          .thinking = TL::kHigh},
         std::nullopt,
         [](const StreamEventCollector&, const json::Value& b) {
           const auto& p = JsonPath(b, "tools", 0U, "functionDeclarations", 0U,
                                    "parameters");
           CHECK_FALSE(p.Contains("$schema"));
           CHECK_FALSE(p.Contains("additionalProperties"));
         }},
        {"openai_chat",
         "compat-think",
         "",
         "hello compat",
         "",
         "cc_1",
         R"({"cmd":"pwd"})",
         {.model = "gw/local-chat",
          .system = "sys",
          .messages = {User("go")},
          .tools = {schema},
          .thinking = TL::kMax,
          .session_id = "sess-compat"},
         std::nullopt,
         [](const StreamEventCollector&, const json::Value& b) {
           CHECK(b.GetString("reasoning_effort") == "medium");
         }},
    };
    for (const auto& tc : kCases) {
      CAPTURE(tc.name);
      StreamEventCollector col;
      REQUIRE(StreamSync(loop, rt, tc.req, &col).has_value());
      CHECK(col.reasoning == tc.reas);
      CHECK(col.thinking_signature == tc.tsig);
      CHECK(col.text == tc.txt);
      CHECK(col.text_signature == tc.txtsig);
      REQUIRE(col.calls.size() == 1);
      CHECK(col.calls[0].id == tc.cid);
      if (tc.args) CHECK(col.calls[0].arguments == tc.args);
      REQUIRE(col.usage.has_value());
      if (tc.cost) {
        REQUIRE(col.usage->cost.has_value());
        CHECK(col.usage->cost->total == doctest::Approx(*tc.cost));
      } else {
        CHECK_FALSE(col.usage->cost.has_value());
      }
      tc.check(col, ParseJson(last_body));
    }
  }

  SUBCASE(
      "detailed wire encoding across all 4 protocols & OpenAiStreamDecoder") {
    rich = false;
    auto send = [&](const InferenceRequest& r) {
      REQUIRE(StreamSync(loop, rt, r).has_value());
      return ParseJson(last_body);
    };
    // Anthropic
    {
      const auto d = send(
          {.model = "ant/claude-sonnet-4-5",
           .system = "Frozen system prompt.",
           .system_suffix = "<cwd>\n/tmp/worktree-a\n</cwd>",
           .messages = {User("Inspect",
                             {TextBlock{"Inspect"}, Img("iVBORw0KGgo=")}),
                        Asst({Think("Checking...", "sig_abc"),
                              Think("", "redacted_thinking:enc_redacted"),
                              TextBlock{"Running tools."},
                              ToolUse("tu_1", "read", R"({"path":"a.txt"})"),
                              ToolUse("tu_2", "bash", R"({"command":"ls"})")}),
                        Tool("tu_1", "alpha"),
                        Tool("tu_2", "shot",
                             {TextBlock{"shot"}, Img("AAAA", "image/jpeg")})},
           .sampling = {.temperature = 0.7, .max_tokens = 2048},
           .tools = {{"read", "Read", R"({"type":"object"})"},
                     {"bash", "Run", R"({"type":"object"})"}},
           .thinking = TL::kMedium,
           .cache = {.retention = CacheRetention::kLong,
                     .cache_system = true,
                     .cache_tools = true,
                     .message_breakpoints = {0, 3}}});
      CHECK(d.GetInt64("max_tokens") == 12288);
      CHECK_FALSE(d.Contains("temperature"));
      CHECK(JsonPath(d, "system", 0U, "cache_control").GetString("ttl") ==
            "1h");
      const auto& system_blocks = RequireArray(d, "system", 2U);
      CHECK(system_blocks[1].GetString("text") ==
            "<cwd>\n/tmp/worktree-a\n</cwd>");
      CHECK_FALSE(system_blocks[1].Contains("cache_control"));
      const auto& tv = RequireField(d, "tools");
      CHECK_FALSE(RequireAt(tv, 0U).Contains("cache_control"));
      CHECK(JsonPath(tv, 1U, "cache_control").GetString("ttl") == "1h");
      const auto& m = RequireArray(d, "messages", 3U);
      CHECK(JsonPath(m[0], "content", 1U, "cache_control").GetString("type") ==
            "ephemeral");
      const auto& b1 = JsonPath(m[1], "content", 1U);
      CHECK(b1.GetString("type") == "redacted_thinking");
      CHECK(b1.GetString("data") == "enc_redacted");
      const auto& tr = RequireArray(m[2], "content", 2U);
      CHECK(tr[0].GetString("tool_use_id") == "tu_1");
      CHECK(tr[1].GetString("tool_use_id") == "tu_2");
      CHECK(RequireField(tr[1], "cache_control").GetString("ttl") == "1h");

      const auto ed =
          send({.model = "ant/claude-sonnet-4",
                .system = "Frozen system prompt.",
                .system_suffix = "<cwd>\n/tmp/worktree-a\n</cwd>",
                .messages = {Asst({TextBlock{"visible"}, Think("tail", "sig")}),
                             Tool("tu_img", "fallback text", {Img("AAAA")})},
                .cache = {.retention = CacheRetention::kShort,
                          .cache_system = true,
                          .cache_tools = false,
                          .message_breakpoints = {0}}});
      const auto& esys = RequireArray(ed, "system", 2U);
      CHECK(esys[0].Contains("cache_control"));
      CHECK(esys[1].Contains("cache_control"));
      const auto& em = RequireArray(ed, "messages", 2U);
      const auto& m0 = RequireArray(em[0], "content", 2U);
      CHECK(m0[0].Contains("cache_control"));
      CHECK_FALSE(m0[1].Contains("cache_control"));
      const auto& etr =
          RequireArray(JsonPath(em[1], "content", 0U), "content", 2U);
      CHECK(etr[0].GetString("text") == "fallback text");
      CHECK(etr[1].GetString("type") == "image");
    }
    // Gate incremental declarations by explicit transport capabilities.
    {
      InferenceRequest update{
          .model = "oai/gpt-5",
          .messages = {User("lookup")},
          .tools = {{"read", "Read", "{}"}, {"lookup", "Lookup", "{}"}},
          .tool_additions = {{.message_index = 1, .first_tool = 1}},
          .tool_prefix_key = "base",
          .cache = {.routing_key = "current"}};
      auto snapshot = send(update);
      CHECK(snapshot.GetString("prompt_cache_key") == "current");
      CHECK(RequireArray(snapshot, "tools", 2).size() == 2);
      update.compat.tool_updates = pike::ai::ToolUpdateMode::kAdditions;
      auto appended = send(update);
      CHECK(appended.GetString("prompt_cache_key") == "base");
      CHECK(RequireArray(appended, "tools", 1).size() == 1);
      CHECK(JsonPath(appended, "input", 1U).GetString("type") ==
            "tool_search_call");
      CHECK(JsonPath(appended, "input", 2U, "tools", 0U).GetString("name") ==
            "lookup");
      CHECK(JsonPath(appended, "input", 2U, "tools", 0U)
                .GetBool("defer_loading") == true);
      update.compat.tool_updates = pike::ai::ToolUpdateMode::kChanges;
      auto replaced = send(update);
      CHECK_FALSE(replaced.Contains("tools"));
      CHECK(JsonPath(replaced, "input", 0U).GetString("type") ==
            "additional_tools");
      CHECK(JsonPath(replaced, "input", 2U, "tools", 0U).GetString("name") ==
            "lookup");
      update.model = "ant/claude-sonnet-4-5";
      update.initial_tools = {update.tools.front()};
      update.tool_changes = {{.message_index = 1,
                              .added = {update.tools.back()},
                              .removed = {"read"}}};
      update.tools.erase(update.tools.begin());
      update.tool_additions.clear();
      auto native = send(update);
      CHECK(JsonPath(native, "tools", 0U).GetString("name") == "read");
      CHECK(JsonPath(native, "messages", 1U, "content", 0U).GetString("type") ==
            "tool_removal");
      CHECK(
          JsonPath(native, "messages", 1U, "content", 1U, "tool", "definition")
              .GetString("name") == "lookup");
      update.compat.tool_updates = pike::ai::ToolUpdateMode::kSnapshot;
      auto fallback = send(update);
      CHECK(JsonPath(fallback, "tools", 0U).GetString("name") == "lookup");
      CHECK(RequireArray(fallback, "messages", 1).size() == 1);
    }
    // OpenAI Responses
    {
      const auto d = send(
          {.model = "oai/gpt-5.2-codex",
           .system = "System instructions",
           .system_suffix = "<cwd>\n/tmp/worktree-a\n</cwd>",
           .messages = {User("", {TextBlock{"check img"}, Img("BBBB")}),
                        Asst({Think("summary", "gAAAA_encrypted"),
                              TextBlock{"calling read"},
                              ToolUse("call_1", "read", R"({"path":"x"})")}),
                        Tool("call_1", "file data")},
           .thinking = TL::kHigh,
           .session_id = "sess-openai-42",
           .cache = {.routing_key = "pike-p-openai-42"}});
      CHECK(d.GetBool("store") == false);
      CHECK(d.GetString("instructions") == "System instructions");
      CHECK(d.GetString("prompt_cache_key") == "pike-p-openai-42");
      const auto* inc0 = JsonPath(d, "include", 0U).AsString();
      REQUIRE(inc0 != nullptr);
      CHECK(*inc0 == "reasoning.encrypted_content");
      const auto& in = RequireArray(d, "input", 6U);
      CHECK(in[0].GetString("role") == "developer");
      CHECK(JsonPath(in[0], "content", 0U).GetString("text") ==
            "<cwd>\n/tmp/worktree-a\n</cwd>");
      CHECK(JsonPath(in[1], "content", 1U).GetString("image_url") ==
            "data:image/png;base64,BBBB");
      CHECK(in[2].GetString("encrypted_content") == "gAAAA_encrypted");
      CHECK(in[4].GetString("call_id") == "call_1");
      CHECK(in[5].GetString("output") == "file data");

      InferenceRequest nk = UReq("oai/gpt-5.2-codex");
      nk.session_id = "sess-openai-42";
      CHECK_FALSE(send(nk).Contains("prompt_cache_key"));

      const auto ed = send(
          {.model = "oai/gpt-5",
           .messages = {{.role = MessageRole::kSystem, .content = "dev note"},
                        Tool("call_m", "tool summary",
                             {Img("BBBB", "image/webp")})},
           .cache = {.retention = CacheRetention::kLong,
                     .routing_key = std::string(80, 'k')}});
      CHECK(ed.GetString("prompt_cache_key") == std::string(64, 'k'));
      CHECK(ed.GetString("prompt_cache_retention") == "24h");
      const auto& ein = RequireArray(ed, "input", 2U);
      CHECK(ein[0].GetString("role") == "developer");
      const auto& oa = RequireArray(ein[1], "output", 2U);
      CHECK(oa[0].GetString("text") == "tool summary");
      CHECK(oa[1].GetString("image_url") == "data:image/webp;base64,BBBB");
    }
    // Gemini
    {
      const auto d =
          send({.model = "gem/gemini-2.5-pro",
                .system = "Be concise.",
                .system_suffix = "<cwd>\n/tmp/worktree-a\n</cwd>",
                .messages = {User("", {TextBlock{"read file"}, Img("CCCC")}),
                             Asst({Think("reasoning", "thought_sig_1"),
                                   TextBlock{"ok", "text_sig_1"},
                                   ToolUse("g_call_1", "read",
                                           R"({"path":"main.cpp"})")}),
                             Tool("g_call_1", "int main() {}")},
                .thinking = TL::kHigh});
      CHECK(JsonPath(d, "systemInstruction", "parts", 0U).GetString("text") ==
            "Be concise.");
      const auto& c = RequireArray(d, "contents", 3U);
      CHECK(JsonPath(c[0], "parts", 0U).GetString("text") ==
            "<cwd>\n/tmp/worktree-a\n</cwd>");
      CHECK(JsonPath(c[0], "parts", 1U).GetString("text") == "read file");
      CHECK(JsonPath(c[0], "parts", 2U, "inlineData").GetString("mimeType") ==
            "image/png");
      CHECK(JsonPath(c[1], "parts", 0U).GetString("thoughtSignature") ==
            "thought_sig_1");
      CHECK(JsonPath(c[1], "parts", 1U).GetString("thoughtSignature") ==
            "text_sig_1");
      CHECK(JsonPath(c[2], "parts", 0U, "functionResponse").GetString("name") ==
            "read");

      const auto ed = send(
          {.model = "gem/gemini-2.5-pro",
           .messages = {Asst({Think("", "pending_sig"),
                              ToolUse("gc_9", "nested_tool", R"({"a":1})")}),
                        Tool("gc_9", "ok", {Img("CCCC")})},
           .tools = {
               {"nested_tool", "Nested",
                R"({"$schema":"x","type":"object","additionalProperties":false,"properties":{"items":{"type":"array","items":{"type":"object","additionalProperties":false,"properties":{"a":{"type":"string"}}}}}})"}}});
      const auto& p =
          JsonPath(ed, "tools", 0U, "functionDeclarations", 0U, "parameters");
      CHECK_FALSE(p.Contains("$schema"));
      CHECK_FALSE(p.Contains("additionalProperties"));
      CHECK_FALSE(JsonPath(p, "properties", "items", "items")
                      .Contains("additionalProperties"));
      const auto& ec = RequireArray(ed, "contents", 2U);
      CHECK(JsonPath(ec[0], "parts", 0U).GetString("thoughtSignature") ==
            "pending_sig");
      const auto& tp = RequireArray(ec[1], "parts", 2U);
      CHECK(tp[0].Contains("functionResponse"));
      CHECK(tp[1].Contains("inlineData"));
    }
    // OpenAI Chat Completions + OpenAiStreamDecoder
    {
      for (const auto& [lvl, exp] : std::initializer_list<
               std::pair<TL, std::optional<std::string_view>>>{
               {TL::kOff, std::nullopt},
               {TL::kMinimal, "minimal"},
               {TL::kLow, "low"},
               {TL::kMedium, "medium"},
               {TL::kHigh, "high"},
               {TL::kXHigh, "xhigh"},
               {TL::kMax, "max"}}) {
        CAPTURE(lvl);
        InferenceRequest r =
            UReq("openrouter/anthropic/claude-sonnet-4-5", "solve");
        r.thinking = lvl;
        r.system = "Stable instructions";
        r.system_suffix = "<cwd>\n/tmp/worktree-a\n</cwd>";
        r.session_id = "compat-sess-1";
        r.cache.routing_key = "pike-p-compat-1";
        const auto d = send(r);
        CHECK(d.GetString("model") == "anthropic/claude-sonnet-4-5");
        CHECK(JsonPath(d, "messages", 0U).GetString("content") ==
              "Stable instructions");
        CHECK(JsonPath(d, "messages", 1U).GetString("role") == "user");
        CHECK(JsonPath(d, "messages", 1U).GetString("content") ==
              "<cwd>\n/tmp/worktree-a\n</cwd>\n\nsolve");
        CHECK(d.GetString("prompt_cache_key") == "pike-p-compat-1");
        if (!exp)
          CHECK_FALSE(d.Contains("reasoning_effort"));
        else
          CHECK(d.GetString("reasoning_effort") == *exp);
      }
      const auto d = send(
          {.model = "gw/local-model",
           .messages = {
               Asst({Think("step1"), ToolUse("c1", "bash", R"({"cmd":"ls"})")}),
               Tool("c1", "img output", {Img("DDDD")})}});
      const auto& m = RequireArray(d, "messages", 2U);
      CHECK(RequireField(m[0], "content").IsNull());
      CHECK(m[0].GetString("reasoning_content") == "step1");
      CHECK(RequireArray(m[0], "tool_calls", 1U).size() == 1U);
      CHECK(RequireArray(m[1], "content", 2U)[0].GetString("text") ==
            "img output");

      auto replay = [&](std::string s, StreamEventCollector* col) {
        ModelRuntime mr =
            ModelRuntime::CreateMock({.sse_replay = std::move(s)});
        return StreamSync(loop, mr, {.model = "mock"}, col);
      };
      {
        StreamEventCollector col;
        REQUIRE(
            replay(
                "data: {\"choices\":[{\"delta\":{\"reasoning_details\":["
                "{\"type\":\"reasoning.text\",\"id\":\"r1\",\"text\":\"a\","
                "\"index\":0},"
                "{\"type\":\"reasoning.text\",\"text\":\"b\",\"signature\":"
                "\"sig1\"},"
                "{\"type\":\"reasoning.summary\",\"summary\":\"sum\"},"
                "{\"type\":\"reasoning.encrypted\",\"data\":\"enc\"}]}}]}\n\n"
                "data: "
                "{\"choices\":[{\"delta\":{\"content\":\"done\"},\"finish_"
                "reason\":\"stop\"}],"
                "\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":20,"
                "\"cost\":{\"input\":0.1,\"output\":0.2,\"cacheRead\":0.05,"
                "\"cacheWrite\":0.01},"
                "\"cost_details\":{\"upstream_inference_cost\":0.36}}}\n\n"
                "data: [DONE]\n\n",
                &col)
                .has_value());
        CHECK(col.text == "done");
        const auto sig = ParseJson(col.thinking_signature);
        REQUIRE(sig.IsArray());
        REQUIRE(sig.AsArray()->size() == 3U);
        CHECK((*sig.AsArray())[0].GetString("text") == "ab");
        CHECK((*sig.AsArray())[0].GetString("signature") == "sig1");
        REQUIRE(col.usage.has_value());
        REQUIRE(col.usage->cost.has_value());
        CHECK(col.usage->cost->cache_read == doctest::Approx(0.05));
        CHECK(col.usage->cost->total == doctest::Approx(0.36));
      }
      {
        StreamEventCollector col;
        REQUIRE(
            replay("data: "
                   "{\"choices\":[{\"delta\":{\"content\":\"hi\"},\"finish_"
                   "reason\":\"stop\"}],"
                   "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5,"
                   "\"cost\":{\"input\":\"not-a-number\"}}}\n\n"
                   "data: [DONE]\n\n",
                   &col)
                .has_value());
        REQUIRE(col.usage.has_value());
        CHECK_FALSE(col.usage->cost.has_value());
      }
      CheckErr(
          replay("data: {\"choices\":[{\"delta\":{\"content\":12345}}]}\n\n",
                 nullptr),
          ErrorCode::kParseError);
    }
  }

  SUBCASE("cross-worktree prefix invariance across all 4 protocols") {
    rich = false;
    auto send = [&](const InferenceRequest& r) {
      REQUIRE(StreamSync(loop, rt, r).has_value());
      return ParseJson(last_body);
    };
    const std::vector<ToolSchema> tools{
        {"read", "Read files", R"({"type":"object"})"},
        {"grep", "Search files", R"({"type":"object"})"}};

    // OpenAI Responses: instructions + tools stay identical across worktrees.
    {
      InferenceRequest a{.model = "oai/gpt-5.2-codex",
                         .system = "Frozen global prompt.",
                         .system_suffix = "<cwd>\n/tmp/wt-a\n</cwd>",
                         .messages = {User("hi")},
                         .tools = tools,
                         .cache = {.routing_key = "pike-p-shared"}};
      InferenceRequest b = a;
      b.system_suffix = "<cwd>\n/tmp/wt-b\n</cwd>";
      const auto da = send(a);
      const auto db = send(b);
      CHECK(da.GetString("instructions") == "Frozen global prompt.");
      CHECK(da.GetString("instructions") == db.GetString("instructions"));
      CHECK(RequireField(da, "tools") == RequireField(db, "tools"));
      CHECK(JsonPath(da, "input", 0U, "content", 0U).GetString("text") ==
            "<cwd>\n/tmp/wt-a\n</cwd>");
      CHECK(JsonPath(db, "input", 0U, "content", 0U).GetString("text") ==
            "<cwd>\n/tmp/wt-b\n</cwd>");
    }

    // Gemini: systemInstruction + tools stay identical across worktrees;
    // leading model turn still gets a valid leading user message for suffix.
    {
      InferenceRequest a{.model = "gem/gemini-2.5-pro",
                         .system = "Frozen global prompt.",
                         .system_suffix = "<cwd>\n/tmp/wt-a\n</cwd>",
                         .messages = {User("hi")},
                         .tools = tools};
      InferenceRequest b = a;
      b.system_suffix = "<cwd>\n/tmp/wt-b\n</cwd>";
      const auto da = send(a);
      const auto db = send(b);
      CHECK(RequireField(da, "systemInstruction") ==
            RequireField(db, "systemInstruction"));
      CHECK(RequireField(da, "tools") == RequireField(db, "tools"));
      CHECK(JsonPath(da, "contents", 0U, "parts", 0U).GetString("text") ==
            "<cwd>\n/tmp/wt-a\n</cwd>");
      CHECK(JsonPath(db, "contents", 0U, "parts", 0U).GetString("text") ==
            "<cwd>\n/tmp/wt-b\n</cwd>");

      InferenceRequest model_first{.model = "gem/gemini-2.5-pro",
                                   .system = "Frozen global prompt.",
                                   .system_suffix = "<cwd>\n/tmp/wt-c\n</cwd>",
                                   .messages = {Asst({TextBlock{"prior"}})}};
      const auto dc = send(model_first);
      const auto& cc = RequireArray(dc, "contents", 2U);
      CHECK(cc[0].GetString("role") == "user");
      CHECK(JsonPath(cc[0], "parts", 0U).GetString("text") ==
            "<cwd>\n/tmp/wt-c\n</cwd>");
      CHECK(cc[1].GetString("role") == "model");
    }

    // OpenAI Chat Completions: messages[0] (system) + tools stay identical,
    // including multimodal user messages with content_blocks.
    {
      InferenceRequest a{
          .model = "openrouter/anthropic/claude-sonnet-4-5",
          .system = "Frozen global prompt.",
          .system_suffix = "<cwd>\n/tmp/wt-a\n</cwd>",
          .messages = {User("check", {TextBlock{"check"}, Img("AAAA")})},
          .tools = tools,
          .cache = {.routing_key = "pike-p-shared"}};
      InferenceRequest b = a;
      b.system_suffix = "<cwd>\n/tmp/wt-b\n</cwd>";
      const auto da = send(a);
      const auto db = send(b);
      CHECK(JsonPath(da, "messages", 0U) == JsonPath(db, "messages", 0U));
      CHECK(RequireField(da, "tools") == RequireField(db, "tools"));
      CHECK(JsonPath(da, "messages", 1U, "content", 0U).GetString("text") ==
            "<cwd>\n/tmp/wt-a\n</cwd>");
      CHECK(JsonPath(db, "messages", 1U, "content", 0U).GetString("text") ==
            "<cwd>\n/tmp/wt-b\n</cwd>");
    }

    // Across all four Provider Adapters, multi-turn tool_search + tool_call
    // (invoking hyphenated mcp__t3-code__<tool>) + <system_reminder> deltas
    // keep encoded system instructions and declared Tool Schemas byte-identical
    // across turns, with <cwd> + host_system_suffix outside the cached prefix.
    {
      const std::vector<ToolSchema> genesis_tools{
          {"tool_search", "Search deferred tools",
           R"({"type":"object","properties":{"query":{"type":"string"}},"required":["query"]})"},
          {"tool_call", "Invoke a deferred tool",
           R"({"type":"object","properties":{"name":{"type":"string"},"arguments":{"type":"object"}},"required":["name"]})"},
          {"mcp__t3-code__delegate-task", "Delegate a task",
           R"({"type":"object","properties":{"prompt":{"type":"string"}},"required":["prompt"]})"},
      };
      const std::string frozen_sys =
          "Frozen "
          "genesis.\n\n<host_instructions>\nHOST_POLICY\n</host_instructions>";
      const std::string suffix =
          "<cwd>\n/tmp/wt-a\n</cwd>\n\n<runtime_info>os=linux</runtime_info>";
      const std::vector<ModelMessage> turn1_msgs{User("find and call tool")};
      const std::vector<ModelMessage> turn2_msgs{
          User("find and call tool"),
          Asst({ToolUseBlock{
              .id = "c1",
              .name = "tool_call",
              .input_json =
                  R"({"name":"mcp__t3-code__list-items","arguments":{"limit":5}})"}}),
          ModelMessage{.role = MessageRole::kTool,
                       .content = R"({"items":["a"]})",
                       .tool_call_id = "c1"},
          User("<system_reminder>\nMCP topology updated\n</system_reminder>"),
          User("continue"),
      };
      struct AdapterCase {
        const char* model;
        const char* label;
      };
      for (const AdapterCase& tc : std::array<AdapterCase, 4>{{
               {"ant/claude-sonnet-4-5", "anthropic"},
               {"oai/gpt-5.2-codex", "openai-responses"},
               {"gem/gemini-2.5-pro", "gemini"},
               {"openrouter/anthropic/claude-sonnet-4-5", "openai-chat"},
           }}) {
        CAPTURE(tc.label);
        InferenceRequest r1{.model = tc.model,
                            .system = frozen_sys,
                            .system_suffix = suffix,
                            .messages = turn1_msgs,
                            .tools = genesis_tools,
                            .cache = {.routing_key = "pike-p-immutable"}};
        InferenceRequest r2 = r1;
        r2.messages = turn2_msgs;
        const auto d1 = send(r1);
        const std::string body1 = last_body;
        const auto d2 = send(r2);
        CHECK(RequireField(d1, "tools") == RequireField(d2, "tools"));
        CheckContainsAll(
            body1, {"tool_search", "tool_call", "mcp__t3-code__delegate-task"});
        if (std::string_view{tc.label} == "anthropic") {
          CHECK(RequireField(d1, "system") == RequireField(d2, "system"));
          CHECK(JsonPath(d1, "system", 0U).GetString("text") == frozen_sys);
          CHECK(JsonPath(d1, "system", 0U).Contains("cache_control"));
          CHECK(JsonPath(d1, "system", 1U).GetString("text") == suffix);
          CHECK(JsonPath(d1, "system", 1U).Contains("cache_control"));
        } else if (std::string_view{tc.label} == "openai-responses") {
          CHECK(d1.GetString("instructions") == frozen_sys);
          CHECK(d1.GetString("instructions") == d2.GetString("instructions"));
          CHECK(d1.GetString("prompt_cache_key") ==
                d2.GetString("prompt_cache_key"));
          CHECK(JsonPath(d1, "input", 0U, "content", 0U).GetString("text") ==
                suffix);
          CHECK(JsonPath(d2, "input", 0U, "content", 0U).GetString("text") ==
                suffix);
        } else if (std::string_view{tc.label} == "gemini") {
          CHECK(RequireField(d1, "systemInstruction") ==
                RequireField(d2, "systemInstruction"));
          CHECK(JsonPath(d1, "contents", 0U, "parts", 0U).GetString("text") ==
                suffix);
          CHECK(JsonPath(d2, "contents", 0U, "parts", 0U).GetString("text") ==
                suffix);
        } else {
          CHECK(JsonPath(d1, "messages", 0U) == JsonPath(d2, "messages", 0U));
          CHECK(JsonPath(d1, "messages", 0U).GetString("content") ==
                frozen_sys);
          CHECK(d1.GetString("prompt_cache_key") ==
                d2.GetString("prompt_cache_key"));
          CheckHas(*JsonPath(d1, "messages", 1U).GetString("content"), suffix);
          CheckHas(*JsonPath(d2, "messages", 1U).GetString("content"), suffix);
        }
      }
    }
  }
}

TEST_CASE(
    "ModelRuntime::FromConfig: OpenAI Responses custom tool grammar & "
    "cross-adapter parity") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::string last_body;
  std::size_t request_count = 0U;
  std::function<HttpResponseScript(std::string_view)> responder;
  LoopbackHttpServer srv(loop, [&](std::string_view raw) -> HttpResponseScript {
    ++request_count;
    auto p = ParseRecordedRequest(raw);
    last_body = p.body;
    if (responder) return responder(p.target);
    return {.status = 404, .chunks = {"not found"}};
  });
  REQUIRE(srv.ok());

  RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl());
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  const std::string kGrammar =
      "start: options_source | plain_source\n"
      "options_source: options_line NEWLINE plain_source\n"
      "plain_source: (HWS? NEWLINE)* HWS? CODE_LINE (NEWLINE HWS? "
      "CODE_LINE?)*\n"
      "\n"
      "options_line: HWS? OPTIONS_PREFIX HWS? options_json HWS?\n"
      "options_json: \"{\" HWS? (option_entry (HWS? \",\" HWS? option_entry)* "
      "HWS?)? \"}\"\n"
      "option_entry: OPTION_KEY HWS? \":\" HWS? POS_INT\n"
      "\n"
      "OPTIONS_PREFIX: \"// @options:\"\n"
      "OPTION_KEY: /\"(timeout_ms|max_output_tokens)\"/\n"
      "POS_INT: /[1-9][0-9]{0,9}/\n"
      "HWS: /[ \\t]+/\n"
      "NEWLINE: /\\r?\\n/\n"
      "CODE_LINE: /([^ \\t\\r\\n\\/]|\\/[^\\/\\r\\n]|\\/\\/[^ \\r\\n]|"
      "\\/\\/ [^@\\r\\n]|\\/\\/ @[^o\\r\\n]|\\/\\/ @o[^p\\r\\n]|"
      "\\/\\/ @op[^t\\r\\n]|\\/\\/ @opt[^i\\r\\n]|\\/\\/ @opti[^o\\r\\n]|"
      "\\/\\/ @optio[^n\\r\\n]|\\/\\/ @option[^s\\r\\n]|"
      "\\/\\/ @options[^:\\r\\n])[^\\r\\n]*|\\/|\\/\\/|\\/\\/ |\\/\\/ @|"
      "\\/\\/ @o|\\/\\/ @op|\\/\\/ @opt|\\/\\/ @opti|\\/\\/ @optio|"
      "\\/\\/ @option|\\/\\/ @options/\n";
  const ToolSchema read_tool{
      .name = "read",
      .description = "Read a file",
      .parameters_json =
          R"({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})",
  };
  const ToolSchema codemode_tool{
      .name = "codemode",
      .description = "Run JavaScript",
      .parameters_json =
          R"({"type":"object","properties":{"code":{"type":"string"},"timeout_ms":{"type":"integer"},"max_output_tokens":{"type":"integer"}},"required":["code"]})",
      .openai_lark_grammar = kGrammar,
  };
  const std::vector<ToolSchema> tools{read_tool, codemode_tool};
  const std::string raw_js = "// @options: {\"timeout_ms\": 5000}\nreturn 42;";

  SUBCASE(
      "OpenAI Responses serializes custom tool, decodes custom_tool_call, and "
      "replays custom_tool_call_output") {
    responder = [&](std::string_view target) -> HttpResponseScript {
      REQUIRE(target == "/v1/responses");
      return sse::StreamBuilder{}
          .Data(
              R"({"type":"response.output_item.added","output_index":0,"item":{"type":"custom_tool_call","id":"ctc_1","call_id":"call_cm_1","name":"codemode","input":""}})")
          .Data(
              R"({"type":"response.custom_tool_call_input.delta","output_index":0,"item_id":"ctc_1","delta":"// @options: {\"timeout_ms\": 5000}\n"})")
          .Data(
              R"({"type":"response.custom_tool_call_input.delta","output_index":0,"item_id":"ctc_1","delta":"return 42;"})")
          .Data(
              R"({"type":"response.custom_tool_call_input.done","output_index":0,"item_id":"ctc_1","input":"// @options: {\"timeout_ms\": 5000}\nreturn 42;"})")
          .Data(
              R"({"type":"response.output_item.done","output_index":0,"item":{"type":"custom_tool_call","id":"ctc_1","call_id":"call_cm_1","name":"codemode","input":"// @options: {\"timeout_ms\": 5000}\nreturn 42;"}})")
          .ResponsesCompleted()
          .Response();
    };

    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt,
                       {.model = "oai/gpt-5.2-codex",
                        .system = "sys",
                        .messages = {User("run script")},
                        .tools = tools},
                       &col)
                .has_value());

    // Wire serialization of tools[]: function vs custom grammar tool.
    const auto req1 = ParseJson(last_body);
    const auto& wire_tools = RequireArray(req1, "tools", 2U);
    CHECK(wire_tools[0].GetString("type") == "function");
    CHECK(wire_tools[0].GetString("name") == "read");
    CHECK(wire_tools[0].Contains("parameters"));
    CHECK_FALSE(wire_tools[0].Contains("format"));

    CHECK(wire_tools[1].GetString("type") == "custom");
    CHECK(wire_tools[1].GetString("name") == "codemode");
    CHECK(wire_tools[1].GetString("description") == "Run JavaScript");
    CHECK_FALSE(wire_tools[1].Contains("parameters"));
    const auto& fmt = RequireField(wire_tools[1], "format");
    CHECK(fmt.GetString("type") == "grammar");
    CHECK(fmt.GetString("syntax") == "lark");
    CHECK(fmt.GetString("definition") == kGrammar);

    // Decoded ToolCall wraps raw JS in {"code":"..."} for lossless storage.
    CHECK(col.finish == FinishReason::kToolCalls);
    CHECK(col.tool_call_arg_deltas >= 2U);
    REQUIRE(col.calls.size() == 1U);
    CHECK(col.calls[0].id == "call_cm_1");
    CHECK(col.calls[0].item_id == "ctc_1");
    CHECK(col.calls[0].name == "codemode");
    const auto decoded_args = ParseJson(col.calls[0].arguments);
    CHECK(decoded_args.GetString("code") == raw_js);

    // Multi-turn replay unwraps code into custom_tool_call + emits
    // custom_tool_call_output, while keeping read as function_call(_output).
    responder = [&](std::string_view) {
      return sse::StreamBuilder{}.ResponsesCompleted().Response();
    };
    REQUIRE(StreamSync(
                loop, rt,
                {.model = "oai/gpt-5.2-codex",
                 .system = "sys",
                 .messages =
                     {User("run script"),
                      Asst({ToolUseBlock{.id = "call_cm_1",
                                         .name = "codemode",
                                         .input_json = col.calls[0].arguments,
                                         .item_id = col.calls[0].item_id},
                            ToolUseBlock{.id = "call_rd_1",
                                         .name = "read",
                                         .input_json = R"({"path":"a.txt"})",
                                         .item_id = "fc_rd_1"},
                            ToolUse("call_cm_raw", "codemode", "return 7;")}),
                      Tool("call_cm_1", "[codemode completed] 42"),
                      Tool("call_rd_1", "file body"),
                      Tool("call_cm_raw", "[codemode completed] 7")},
                 .tools = tools})
                .has_value());

    const auto req2 = ParseJson(last_body);
    const auto& in = RequireArray(req2, "input", 7U);
    CHECK(in[1].GetString("type") == "custom_tool_call");
    CHECK(in[1].GetString("id") == "ctc_1");
    CHECK(in[1].GetString("status") == "completed");
    CHECK(in[1].GetString("call_id") == "call_cm_1");
    CHECK(in[1].GetString("name") == "codemode");
    CHECK(in[1].GetString("input") == raw_js);
    CHECK_FALSE(in[1].Contains("arguments"));

    CHECK(in[2].GetString("type") == "function_call");
    CHECK(in[2].GetString("id") == "fc_rd_1");
    CHECK(in[2].GetString("status") == "completed");
    CHECK(in[2].GetString("call_id") == "call_rd_1");
    CHECK(in[2].GetString("arguments") == R"({"path":"a.txt"})");

    CHECK(in[3].GetString("type") == "custom_tool_call");
    CHECK(in[3].GetString("status") == "completed");
    CHECK(in[3].GetString("call_id") == "call_cm_raw");
    CHECK(in[3].GetString("input") == "return 7;");

    CHECK(in[4].GetString("type") == "custom_tool_call_output");
    CHECK(in[4].GetString("call_id") == "call_cm_1");
    CHECK(in[4].GetString("output") == "[codemode completed] 42");

    CHECK(in[5].GetString("type") == "function_call_output");
    CHECK(in[5].GetString("call_id") == "call_rd_1");
    CHECK(in[5].GetString("output") == "file body");

    CHECK(in[6].GetString("type") == "custom_tool_call_output");
    CHECK(in[6].GetString("call_id") == "call_cm_raw");
    CHECK(in[6].GetString("output") == "[codemode completed] 7");

    // Replaying a withdrawn tool must retain the recorded Responses item type.
    REQUIRE(StreamSync(loop, rt,
                       {.model = "oai/gpt-5.2-codex",
                        .messages = {User("run script"),
                                     Asst({ToolUseBlock{
                                         .id = "call_cm_1",
                                         .name = "codemode",
                                         .input_json = col.calls[0].arguments,
                                         .item_id = col.calls[0].item_id}}),
                                     Tool("call_cm_1", "42")}})
                .has_value());
    const auto withdrawn = ParseJson(last_body);
    CHECK_FALSE(withdrawn.Contains("tools"));
    const auto& replay = RequireArray(withdrawn, "input", 3U);
    CHECK(replay[1].GetString("type") == "custom_tool_call");
    CHECK(replay[1].GetString("id") == "ctc_1");
    CHECK(replay[1].GetString("input") == raw_js);
    CHECK(replay[2].GetString("type") == "custom_tool_call_output");

    // A gateway without item IDs can use the historical declaration instead.
    REQUIRE(
        StreamSync(loop, rt,
                   {.model = "oai/gpt-5.2-codex",
                    .messages = {User("run script"),
                                 Asst({ToolUse("cm_old", "codemode",
                                               col.calls[0].arguments)}),
                                 Tool("cm_old", "42"),
                                 Asst({ToolUse("cm_new", "codemode", "{}")}),
                                 Tool("cm_new", "done")},
                    .tools = {{.name = "codemode"}},
                    .initial_tools = tools,
                    .tool_changes = {{.message_index = 2,
                                      .added = {{.name = "codemode"}}}}})
            .has_value());
    const auto changed = ParseJson(last_body);
    const auto& history = RequireArray(changed, "input", 5U);
    CHECK(history[1].GetString("type") == "custom_tool_call");
    CHECK(history[2].GetString("type") == "custom_tool_call_output");
    CHECK(history[3].GetString("type") == "function_call");
    CHECK(history[4].GetString("type") == "function_call_output");

    // Deltas-only custom_tool_call without input on output_item.done still
    // reconstructs the complete raw JS source.
    responder = [&](std::string_view) {
      return sse::StreamBuilder{}
          .Data(
              R"({"type":"response.output_item.added","output_index":0,"item":{"type":"custom_tool_call","call_id":"call_cm_2","name":"codemode"}})")
          .Data(
              R"({"type":"response.custom_tool_call_input.delta","output_index":0,"delta":"return 'delta-only';"})")
          .Data(
              R"({"type":"response.output_item.done","output_index":0,"item":{"type":"custom_tool_call","call_id":"call_cm_2","name":"codemode"}})")
          .ResponsesCompleted()
          .Response();
    };
    StreamEventCollector col2;
    REQUIRE(StreamSync(loop, rt,
                       {.model = "oai/gpt-5.2-codex",
                        .messages = {User("go")},
                        .tools = tools},
                       &col2)
                .has_value());
    REQUIRE(col2.calls.size() == 1U);
    CHECK(col2.calls[0].id == "call_cm_2");
    CHECK(ParseJson(col2.calls[0].arguments).GetString("code") ==
          "return 'delta-only';");
  }

  SUBCASE(
      "Anthropic, Gemini, and OpenAI Chat ignore grammar and keep JSON Tool "
      "Schema") {
    responder = [&](std::string_view target) -> HttpResponseScript {
      if (target == "/v1/messages")
        return sse::StreamBuilder{}.AnthropicMessageStop().Response();
      if (target.find(":streamGenerateContent") != std::string_view::npos)
        return sse::StreamBuilder{}.GeminiStop().Response();
      if (target == "/v1/chat/completions")
        return sse::StreamBuilder{}.ChatDone().Response();
      return {.status = 404, .chunks = {"not found"}};
    };
    const std::string wrapped_args =
        R"({"code":"// @options: {\"timeout_ms\": 5000}\nreturn 42;"})";
    const std::vector<ModelMessage> history = {
        User("run"), Asst({ToolUse("cm_1", "codemode", wrapped_args)}),
        Tool("cm_1", "42")};

    // Anthropic
    {
      REQUIRE(StreamSync(loop, rt,
                         {.model = "ant/claude-sonnet-4",
                          .messages = history,
                          .tools = tools})
                  .has_value());
      const auto d = ParseJson(last_body);
      const auto& t = RequireArray(d, "tools", 2U)[1];
      CHECK(t.GetString("name") == "codemode");
      CHECK(t.Contains("input_schema"));
      CHECK_FALSE(t.Contains("format"));
      CHECK_FALSE(t.Contains("type"));
      CHECK(JsonPath(d, "messages", 1U, "content", 0U, "input")
                .GetString("code") == raw_js);
    }
    // Gemini
    {
      REQUIRE(StreamSync(loop, rt,
                         {.model = "gem/gemini-2.5-pro",
                          .messages = history,
                          .tools = tools})
                  .has_value());
      const auto d = ParseJson(last_body);
      const auto& fn = JsonPath(d, "tools", 0U, "functionDeclarations", 1U);
      CHECK(fn.GetString("name") == "codemode");
      CHECK(fn.Contains("parameters"));
      CHECK_FALSE(fn.Contains("format"));
      CHECK(JsonPath(d, "contents", 1U, "parts", 0U, "functionCall", "args")
                .GetString("code") == raw_js);
    }
    // OpenAI Chat Completions
    {
      REQUIRE(
          StreamSync(
              loop, rt,
              {.model = "gw/local-chat", .messages = history, .tools = tools})
              .has_value());
      const auto d = ParseJson(last_body);
      const auto& t = RequireArray(d, "tools", 2U)[1];
      CHECK(t.GetString("type") == "function");
      CHECK_FALSE(t.Contains("format"));
      CHECK(JsonPath(t, "function").GetString("name") == "codemode");
      CHECK(JsonPath(t, "function").Contains("parameters"));
      CHECK(JsonPath(d, "messages", 1U, "tool_calls", 0U, "function")
                .GetString("arguments") == wrapped_args);
    }
  }

  SUBCASE(
      "OpenAI Responses upstream rejection of custom tool performs no implicit "
      "downgrade retry") {
    request_count = 0U;
    responder = [&](std::string_view) {
      return sse::JsonResponse(
          R"({"error":{"type":"invalid_request_error","message":"custom tools are not supported by this endpoint"}})",
          400, {}, "Bad Request");
    };
    const Status st = StreamSync(loop, rt,
                                 {.model = "oai/gpt-5.2-codex",
                                  .messages = {User("run")},
                                  .tools = tools});
    CHECK_FALSE(st.has_value());
    CHECK(request_count == 1U);
  }
}

TEST_CASE("ModelRuntime::FromConfig: cost source and pricing fallback") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  HttpResponseScript reply;
  LoopbackHttpServer srv(loop, [&](std::string_view) { return reply; });
  REQUIRE(srv.ok());

  RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl());
  cfg.declared_models["gw"] = {
      {.id = "priced",
       .pricing = ModelPricing{.input_per_million = 2.0,
                               .output_per_million = 10.0,
                               .cache_read_per_million = 0.5,
                               .cache_write_per_million = 4.0,
                               .cache_write_1h_per_million = 8.0}}};
  cfg.declared_models["ant"] = {
      {.id = "priced",
       .pricing = ModelPricing{.input_per_million = 2.0,
                               .output_per_million = 10.0,
                               .cache_read_per_million = 0.5,
                               .cache_write_per_million = 4.0,
                               .cache_write_1h_per_million = 8.0}}};
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  SUBCASE(
      "Anthropic streaming parses cache_creation.ephemeral_1h_input_tokens "
      "without losing 5m counts") {
    // 1. Mixed 5m + 1h writes reported in message_start, output_tokens updated
    //    in message_delta (cache_creation omitted in message_delta).
    reply =
        sse::StreamBuilder{}
            .Event(
                "message_start",
                R"({"type":"message_start","message":{"usage":{"input_tokens":1000,"output_tokens":1,"cache_read_input_tokens":200,"cache_creation_input_tokens":300,"cache_creation":{"ephemeral_5m_input_tokens":100,"ephemeral_1h_input_tokens":200}}}})")
            .Event(
                "content_block_start",
                R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})")
            .Event(
                "content_block_delta",
                R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"ok"}})")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .Event(
                "message_delta",
                R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":50}})")
            .Event("message_stop", R"({"type":"message_stop"})")
            .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "ant/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    CHECK(col.usage->input == 1000);
    CHECK(col.usage->output == 50);
    CHECK(col.usage->cache_read == 200);
    CHECK(col.usage->cache_write == 300);
    CHECK(col.usage->cache_write_1h == std::optional<std::int64_t>{200});
    CHECK(col.usage->total_tokens == 1550);
    REQUIRE(col.usage->cost.has_value());
    // 1000*2 + 50*10 + 200*0.5 + (100*4 + 200*8) = 2000 + 500 + 100 + 2000
    // = 4600 / 1e6 = 0.0046
    CHECK(col.usage->cost->cache_write == doctest::Approx(0.0020));
    CHECK(col.usage->cost->total == doctest::Approx(0.0046));

    // 2. cache_creation breakdown without top-level cache_creation_input_tokens
    //    preserves both 5m and 1h write counts in cache_write and
    //    cache_write_1h.
    reply =
        sse::StreamBuilder{}
            .Event(
                "message_start",
                R"({"type":"message_start","message":{"usage":{"input_tokens":400,"output_tokens":0,"cache_creation":{"ephemeral_5m_input_tokens":120,"ephemeral_1h_input_tokens":80}}}})")
            .Event(
                "message_delta",
                R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":20}})")
            .Event("message_stop", R"({"type":"message_stop"})")
            .Response();
    col = {};
    REQUIRE(StreamSync(loop, rt, {.model = "ant/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    CHECK(col.usage->cache_write == 200);
    CHECK(col.usage->cache_write_1h == std::optional<std::int64_t>{80});
    CHECK(col.usage->total_tokens == 620);

    // 3. 5m-only write does not set a positive cache_write_1h count.
    reply =
        sse::StreamBuilder{}
            .Event(
                "message_start",
                R"({"type":"message_start","message":{"usage":{"input_tokens":400,"output_tokens":0,"cache_creation_input_tokens":150,"cache_creation":{"ephemeral_5m_input_tokens":150,"ephemeral_1h_input_tokens":0}}}})")
            .Event(
                "message_delta",
                R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":10}})")
            .Event("message_stop", R"({"type":"message_stop"})")
            .Response();
    col = {};
    REQUIRE(StreamSync(loop, rt, {.model = "ant/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    CHECK(col.usage->cache_write == 150);
    CHECK(col.usage->cache_write_1h.value_or(0) == 0);
  }

  SUBCASE("known prices estimate every token component") {
    reply =
        sse::StreamBuilder{}
            .ChatDelta("ok")
            .ChatDelta(
                {}, {}, "stop",
                R"({"prompt_tokens":1300,"completion_tokens":50,"total_tokens":1350,"prompt_tokens_details":{"cached_tokens":200,"cache_write_tokens":100,"cache_write_1h_tokens":25}})")
            .ChatDone()
            .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "gw/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->input == doctest::Approx(0.002));
    CHECK(col.usage->cost->output == doctest::Approx(0.0005));
    CHECK(col.usage->cost->cache_read == doctest::Approx(0.0001));
    CHECK(col.usage->cost->cache_write == doctest::Approx(0.0005));
    CHECK(col.usage->cost->total == doctest::Approx(0.0031));
    CHECK(col.usage->cost->Source() == CostSource::kEstimated);
  }

  SUBCASE("provider-reported cost wins over known prices") {
    reply =
        sse::StreamBuilder{}
            .ChatDelta("ok")
            .ChatDelta(
                {}, {}, "stop",
                R"({"prompt_tokens":1300,"completion_tokens":50,"cost":0.125})")
            .ChatDone()
            .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "gw/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->total == doctest::Approx(0.125));
    CHECK(col.usage->cost->Source() == CostSource::kProvider);
  }

  SUBCASE("plan-billed zero cost keeps actual cost and adds a list price") {
    reply = sse::StreamBuilder{}
                .ChatDelta("ok")
                .ChatDelta(
                    {}, {}, "stop",
                    R"({"prompt_tokens":1300,"completion_tokens":50,"cost":0})")
                .ChatDone()
                .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "gw/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->total == doctest::Approx(0.0));
    CHECK(col.usage->cost->Source() == CostSource::kProvider);
    REQUIRE(col.usage->cost->list_total.has_value());
    CHECK(*col.usage->cost->list_total == doctest::Approx(0.0031));
  }

  SUBCASE("gateway-reported list cost wins over the catalog estimate") {
    reply =
        sse::StreamBuilder{}
            .ChatDelta("ok")
            .ChatDelta(
                {}, {}, "stop",
                R"({"prompt_tokens":32,"completion_tokens":18,"cost":0,"opencode":{"billing_source":"go","list_cost":0.0000156}})")
            .ChatDone()
            .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "gw/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->total == doctest::Approx(0.0));
    REQUIRE(col.usage->cost->list_total.has_value());
    CHECK(*col.usage->cost->list_total == doctest::Approx(0.0000156));
  }

  SUBCASE("anthropic protocol keeps provider cost and gateway list price") {
    reply =
        sse::StreamBuilder{}
            .Event(
                "message_start",
                R"({"type":"message_start","message":{"usage":{"input_tokens":10,"cost":0,"opencode":{"billing_source":"go","list_cost":0.000012}}}})")
            .AnthropicText(0, "ok")
            .AnthropicMessageDelta("end_turn", 5)
            .AnthropicMessageStop()
            .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "ant/priced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->total == doctest::Approx(0.0));
    CHECK(col.usage->cost->Source() == CostSource::kProvider);
    REQUIRE(col.usage->cost->list_total.has_value());
    CHECK(*col.usage->cost->list_total == doctest::Approx(0.000012));
  }

  SUBCASE("unknown prices leave cost unknown") {
    reply = sse::StreamBuilder{}
                .ChatDelta("ok")
                .ChatDelta({}, {}, "stop",
                           R"({"prompt_tokens":10,"completion_tokens":5})")
                .ChatDone()
                .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "gw/unpriced"}, &col).has_value());
    REQUIRE(col.usage.has_value());
    CHECK_FALSE(col.usage->cost.has_value());
  }
}

TEST_CASE("ModelRuntime::FromConfig: errors, overflow caps, timeouts, cancel") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  HttpResponseScript reply;
  LoopbackHttpServer srv(loop, [&](std::string_view) { return reply; });
  REQUIRE(srv.ok());

  RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl(), true, false);
  cfg.max_sse_buffer_bytes = 256;
  cfg.declared_models["gw"] = {
      {.id = "paid-model", .pricing = ModelPricing{5.0, 20.0, 0.0, 0.0}}};
  ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);

  SUBCASE("protocol errors, Retry-After, $0.00 cost, overflow caps") {
    struct Err {
      const char *name, *model;
      HttpResponseScript sc;
      ErrorCode code;
      bool partial{false};
      std::optional<std::int64_t> retry{};
    };
    const Err kE[] = {
        {"ant_429",
         "ant/m",
         {.status = 429,
          .status_text = "Too Many Requests",
          .headers = {{"content-type", "application/json"},
                      {"retry-after", "3"}},
          .chunks =
              {R"({"error":{"type":"rate_limit_error","message":"slow"}})"}},
         ErrorCode::kRateLimited,
         false,
         3000},
        {"ant_400",
         "ant/m",
         {.status = 400,
          .status_text = "Bad Request",
          .chunks =
              {R"({"type":"error","error":{"type":"invalid_request_error","message":"prompt is too long: 210000 tokens > 200000 maximum"}})"}},
         ErrorCode::kContextLengthExceeded},
        {"ant_mid", "ant/m",
         sse::StreamBuilder{}
             .AnthropicText(0, "partial", false)
             .AnthropicError("overloaded_error", "Overloaded")
             .Response(),
         ErrorCode::kRateLimited, true},
        {"oai_fail", "oai/m",
         sse::StreamBuilder{}
             .ResponsesFailed("context_length_exceeded", "too long")
             .Response(),
         ErrorCode::kContextLengthExceeded},
        {"oai_429",
         "oai/m",
         {.status = 429,
          .status_text = "Too Many Requests",
          .headers = {{"Retry-After-Ms", "750"}},
          .chunks =
              {R"({"error":{"code":"rate_limit_exceeded","message":"w"}})"}},
         ErrorCode::kRateLimited,
         false,
         750},
        {"gem_429",
         "gem/m",
         {.status = 429,
          .status_text = "Too Many Requests",
          .chunks =
              {R"([{"error":{"code":429,"message":"Quota exceeded","status":"RESOURCE_EXHAUSTED"}}])"}},
         ErrorCode::kRateLimited},
        {"chat_bad",
         "gw/paid-model",
         {.headers = {{"Content-Type", "text/event-stream"}},
          .chunks = {"data: {not-json\n\n"}},
         ErrorCode::kParseError},
    };
    for (const auto& tc : kE) {
      CAPTURE(tc.name);
      reply = tc.sc;
      StreamEventCollector col;
      const Status st = StreamSync(loop, rt, {.model = tc.model}, &col);
      CheckErr(st, tc.code);
      CHECK(st.error().partial_output_emitted == tc.partial);
      if (tc.retry) CHECK(st.error().retry_after_ms == *tc.retry);
    }

    reply =
        sse::StreamBuilder{}
            .ChatToolCallDelta(0, "call_1", "read", R"({"path":)")
            .ChatToolCallDelta(0, {}, {}, R"("a.txt"})")
            .ChatDelta(
                {}, {}, "tool_calls",
                R"({"prompt_tokens":1000,"completion_tokens":500,"total_tokens":1500,"prompt_tokens_details":{"cached_tokens":40},"completion_tokens_details":{"reasoning_tokens":8},"cost":0})")
            .ChatDone()
            .Response();
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt, {.model = "gw/paid-model"}, &col).has_value());
    REQUIRE(col.calls.size() == 1);
    CHECK(col.calls[0].arguments == R"({"path":"a.txt"})");
    REQUIRE(col.usage.has_value());
    CHECK(col.usage->cache_read == 40);
    CHECK(col.usage->reasoning == 8);
    REQUIRE(col.usage->cost.has_value());
    CHECK(col.usage->cost->total == doctest::Approx(0.0));
    CHECK(col.usage->cost->total_from_provider);

    reply = {.headers = {{"Content-Type", "text/event-stream"}},
             .chunks = {"data: {\"p\":\"" + std::string(512, 'A') + "\"}\n\n"}};
    for (const char* m : {"oai/m", "gem/m", "gw/paid-model"}) {
      CAPTURE(m);
      const Status st = StreamSync(loop, rt, {.model = m});
      CheckErr(st, ErrorCode::kProtocolError);
      CHECK_FALSE(st.error().partial_output_emitted);
    }

    const std::string big(200, 'x');
    const std::string_view ap[] = {big};
    reply = sse::StreamBuilder{}
                .AnthropicToolUse(0, "tu_1", "bash", ap, false)
                .Response();
    RuntimeConfig small = FourProtoCfg(srv.BaseUrl());
    small.max_sse_buffer_bytes = 128;
    ModelRuntime srt = ModelRuntime::FromConfig(http, std::move(small));
    StreamEventCollector scol;
    const Status ast = StreamSync(loop, srt, {.model = "ant/m"}, &scol);
    CheckErr(ast, ErrorCode::kProtocolError);
    CHECK(ast.error().partial_output_emitted);

    const std::string arg80(80, 'x');
    const std::string gp = R"([{"functionCall":{"name":"write","args":{"a":")" +
                           std::string(70, 'x') + R"("}}}])";
    sse::StreamBuilder ov, gv, cv;
    ov.ResponsesFunctionCallAdded(0, "fc_1", "write");
    cv.ChatToolCallDelta(0, "c1", "write", "");
    for (int i = 0; i < 4; ++i) {
      ov.ResponsesFunctionCallArgsDelta(0, arg80);
      gv.GeminiCandidate(gp);
      cv.ChatToolCallDelta(0, {}, {}, arg80);
    }
    for (const auto& [m, sc] :
         std::initializer_list<std::pair<const char*, HttpResponseScript>>{
             {"oai/m", ov.Response()},
             {"gem/m", gv.Response()},
             {"gw/paid-model", cv.Response()}}) {
      CAPTURE(m);
      reply = sc;
      StreamEventCollector c;
      const Status st = StreamSync(loop, rt, {.model = m}, &c);
      CheckErr(st, ErrorCode::kProtocolError);
      CHECK(st.error().partial_output_emitted);
      CHECK(c.tool_call_arg_deltas == 3);
    }
  }

  SUBCASE("idle_timeout and hanging cancel/teardown") {
    RuntimeConfig ic = FourProtoCfg(srv.BaseUrl());
    ic.idle_timeout = std::chrono::milliseconds{120};
    ModelRuntime irt = ModelRuntime::FromConfig(http, ic);
    struct Idle {
      std::string_view name;
      HttpResponseScript sc;
      bool ok, partial;
      std::string_view txt;
    };
    const Idle kI[] = {
        {"stall_zero", {.hang = true}, false, false, ""},
        {"stall_partial",
         sse::StreamBuilder{}.ChatDelta("hi").ChatDone().Response({0, 400}),
         false, true, "hi"},
        {"steady",
         sse::StreamBuilder{}.ChatDelta("a").ChatDelta("b").ChatDone().Response(
             {10, 20, 20}),
         true, false, "ab"},
    };
    for (const auto& tc : kI) {
      CAPTURE(tc.name);
      reply = tc.sc;
      StreamEventCollector col;
      const Status st = StreamSync(loop, irt, {.model = "gw/m"}, &col);
      CHECK(st.has_value() == tc.ok);
      if (!tc.ok) {
        CHECK(st.error().code == ErrorCode::kTimeout);
        CHECK(st.error().partial_output_emitted == tc.partial);
      }
      CHECK(col.text == tc.txt);
    }

    reply = {.hang = true};
    RuntimeConfig hc{};
    hc.providers["gw"] =
        Route(P::kOpenAiChatCompletions, srv.BaseUrl(), "sk-gw");
    VerifyCancel<Status>(loop, http, hc, [](ModelRuntime& r, CancelToken t) {
      return r.Inference().Stream({.model = "gw/m"}, {}, t);
    });
    VerifyCancel<Result<CatalogRefreshReport>>(
        loop, http, hc,
        [](ModelRuntime& r, CancelToken t) {
          return r.Catalog().Refresh({.provider = "gw"}, t);
        },
        true);
    VerifyCancel<Result<ProviderProbeResult>>(
        loop, http, hc,
        [](ModelRuntime& r, CancelToken t) {
          return r.Providers().Probe(SavedProviderTarget{"gw"}, {}, t);
        },
        true);
  }
}

TEST_CASE("ModelRuntime::FromConfig: auth, concurrency, prompt_cache_scope") {
  IsolatedProviderEnv env;
  ScopedEnv prec_env{"PIKE_TEST_PREC_KEY", std::nullopt};
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  SUBCASE("zero ready and 4-protocol auth precedence") {
    ModelRuntime empty = ModelRuntime::FromConfig(http, {});
    CHECK(empty.Catalog().AvailableModels().empty());
    CheckErr(StreamSync(loop, empty, UReq("")), ErrorCode::kAuthError);

    struct Spec {
      const char* name;
      P proto;
      const char *hdr, *pfx;
    };
    constexpr Spec kSpecs[] = {
        {"p_ant", P::kAnthropicMessages, "x-api-key", ""},
        {"p_oai", P::kOpenAiResponses, "authorization", "Bearer "},
        {"p_gem", P::kGeminiGenerateContent, "x-goog-api-key", ""},
        {"p_compat", P::kOpenAiChatCompletions, "authorization", "Bearer "},
    };
    for (const auto& s : kSpecs) {
      CAPTURE(s.name);
      RecordedHttpRequest last;
      const std::string frame = sse::MinimalStopFrame(s.proto);
      LoopbackHttpServer srv(loop, [&](std::string_view raw) {
        last = ParseRecordedRequest(raw);
        return sse::SseResponse({frame});
      });
      REQUIRE(srv.ok());
      const std::string model = std::string{s.name} + "/m";

      RuntimeConfig bad{};
      bad.providers[s.name] = {.protocol = s.proto,
                               .base_url = "http://localhost.evil.com",
                               .api_key_env = "PIKE_TEST_PREC_KEY",
                               .extra_headers = {{"Authorization", "   "}}};
      ModelRuntime brt = ModelRuntime::FromConfig(http, std::move(bad));
      const Status fail = StreamSync(loop, brt, {.model = model});
      CheckErr(fail, ErrorCode::kAuthError);
      CheckHas(fail.error().message, "PIKE_TEST_PREC_KEY");

      const char* ch = std::string_view{s.hdr} == "authorization"
                           ? "api-key"
                           : "authorization";
      struct Step {
        const char* lbl;
        std::optional<std::string> ev;
        std::string stored;
        std::map<std::string, std::string> ex;
        ProviderAuthSource src;
        std::string eh, eval;
        bool abs;
      };
      for (const Step& st : {Step{"env",
                                  "env-k",
                                  "stored-k",
                                  {},
                                  ProviderAuthSource::kEnv,
                                  s.hdr,
                                  std::string{s.pfx} + "env-k",
                                  false},
                             Step{"stored",
                                  std::nullopt,
                                  "stored-k",
                                  {{"X-Api-Key", "hdr-k"}},
                                  ProviderAuthSource::kStored,
                                  s.hdr,
                                  std::string{s.pfx} + "stored-k",
                                  false},
                             Step{"header",
                                  std::nullopt,
                                  "",
                                  {{ch, "gw-tok"}},
                                  ProviderAuthSource::kHeader,
                                  ch,
                                  "gw-tok",
                                  true}}) {
        CAPTURE(st.lbl);
        ScopedEnv ek{"PIKE_TEST_PREC_KEY", st.ev};
        RuntimeConfig c{};
        c.providers[s.name] = {.protocol = s.proto,
                               .base_url = srv.BaseUrl(),
                               .api_key_env = "PIKE_TEST_PREC_KEY",
                               .stored_api_key = st.stored,
                               .extra_headers = st.ex};
        CHECK(ResolveProviderAuth(s.name, c.providers[s.name]).source ==
              st.src);
        ModelRuntime r = ModelRuntime::FromConfig(http, std::move(c));
        REQUIRE(StreamSync(loop, r, {.model = model}).has_value());
        if (st.abs) CHECK_FALSE(last.HasHeader(s.hdr));
        CHECK(last.Header(st.eh) == st.eval);
      }
    }
    for (const char* h :
         {"Authorization", "x-api-key", "X-Goog-Api-Key", "API-Key"}) {
      CAPTURE(h);
      CHECK(ResolveProviderAuth("h", {.protocol = P::kAnthropicMessages,
                                      .base_url = "https://gw.example",
                                      .extra_headers = {{h, "tok"}}})
                .source == ProviderAuthSource::kHeader);
    }
  }

  SUBCASE("concurrent prompt_cache_key isolation and prompt_cache_scope") {
    std::vector<RecordedHttpRequest> reqs;
    LoopbackHttpServer srv(loop, [&](std::string_view raw) {
      auto rec = ParseRecordedRequest(raw);
      const bool resp = rec.target.find("/responses") != std::string::npos;
      reqs.push_back(std::move(rec));
      return resp ? sse::StreamBuilder{}
                        .ResponsesCompleted(R"({"status":"completed"})")
                        .Response()
                  : sse::StreamBuilder{}
                        .ChatDelta("p1-")
                        .ChatDelta("p2", {}, "stop")
                        .ChatDone()
                        .Response({0, 10, 0});
    });
    REQUIRE(srv.ok());
    RuntimeConfig cfg{};
    cfg.providers["local_a"] =
        Route(P::kOpenAiChatCompletions, srv.BaseUrl() + "/a/v1");
    cfg.providers["local_b"] =
        Route(P::kOpenAiChatCompletions, srv.BaseUrl() + "/b/v1");
    cfg.providers["chat_off"] = {.protocol = P::kOpenAiChatCompletions,
                                 .base_url = srv.BaseUrl() + "/chat/v1",
                                 .prompt_cache_scope = PromptCacheScope::kOff};
    cfg.providers["resp_off"] = {.protocol = P::kOpenAiResponses,
                                 .base_url = srv.BaseUrl() + "/resp/v1",
                                 .prompt_cache_scope = PromptCacheScope::kOff};
    cfg.providers["chat_sess"] = {
        .protocol = P::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/sess/v1",
        .prompt_cache_scope = PromptCacheScope::kSession};
    cfg.default_provider = "chat_sess";
    cfg.default_model = "chat_sess/m";
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    std::string oa, ob;
    int rem = 2;
    const OpId done = loop.CreateOp();
    auto start = [&](InferenceRequest r, std::string& out) {
      return StartTask(loop,
                       rt.Inference().Stream(
                           std::move(r),
                           [&](const StreamEvent& e) {
                             if (const auto* t = std::get_if<TextDelta>(&e))
                               out += t->text;
                           }),
                       [&](Status st) {
                         CHECK(st.has_value());
                         if (--rem == 0) loop.Complete(done);
                       });
    };
    auto op_a = start({.model = "local_a/m",
                       .session_id = "sess-a",
                       .cache = {.routing_key = "pike-p-route-a"}},
                      oa);
    auto op_b = start({.model = "local_b/m", .session_id = "sess-b"}, ob);
    REQUIRE(loop.RunUntil(done, EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    CHECK(oa == "p1-p2");
    CHECK(ob == "p1-p2");
    REQUIRE(reqs.size() == 2);
    bool saw_a = false, saw_b = false;
    for (const auto& r : reqs) {
      CAPTURE(r.target);
      const auto b = ParseJson(r.body);
      if (r.target == "/a/v1/chat/completions") {
        saw_a = true;
        CHECK(b.GetString("prompt_cache_key") == "pike-p-route-a");
      } else if (r.target == "/b/v1/chat/completions") {
        saw_b = true;
        CHECK_FALSE(b.Contains("prompt_cache_key"));
      }
    }
    CHECK(saw_a);
    CHECK(saw_b);

    for (const auto& [sp, hint, exp] : std::initializer_list<
             std::tuple<const char*, const char*, PromptCacheScope>>{
             {"chat_off/m", "", PromptCacheScope::kOff},
             {"resp_off/m", "", PromptCacheScope::kOff},
             {"chat_sess/m", "", PromptCacheScope::kSession},
             {"", "", PromptCacheScope::kSession},
             {"bare-model", "", PromptCacheScope::kSession},
             {"org/slash-model", "chat_sess", PromptCacheScope::kSession},
             {"unknown/m", "", PromptCacheScope::kPrefix}}) {
      CAPTURE(sp);
      CAPTURE(hint);
      CHECK(rt.Catalog().PromptCacheScopeFor(sp, hint) == exp);
    }
    reqs.clear();
    for (const char* m : {"chat_off/m", "resp_off/m"}) {
      CAPTURE(m);
      InferenceRequest r = UReq(m);
      r.cache.routing_key = "pike-p-abc";
      REQUIRE(StreamSync(loop, rt, r).has_value());
    }
    REQUIRE(reqs.size() == 2);
    CHECK_FALSE(ParseJson(reqs[0].body).Contains("prompt_cache_key"));
    CHECK_FALSE(ParseJson(reqs[1].body).Contains("prompt_cache_key"));

    // Explicit CachePlan::scope_override overrides a route's kOff default,
    // and OpenAI Responses emits prompt_cache_retention: "24h" for kLong even
    // when routing_key is omitted (scope_override == kOff).
    reqs.clear();
    {
      InferenceRequest r = UReq("resp_off/m");
      r.cache.retention = CacheRetention::kLong;
      r.cache.routing_key = "pike-p-override";
      r.cache.scope_override = PromptCacheScope::kPrefix;
      REQUIRE(StreamSync(loop, rt, r).has_value());
    }
    {
      InferenceRequest r = UReq("resp_off/m");
      r.cache.retention = CacheRetention::kLong;
      r.cache.scope_override = PromptCacheScope::kOff;
      REQUIRE(StreamSync(loop, rt, r).has_value());
    }
    {
      InferenceRequest r = UReq("local_a/m");
      r.cache.routing_key = "pike-p-blocked";
      r.cache.scope_override = PromptCacheScope::kOff;
      REQUIRE(StreamSync(loop, rt, r).has_value());
    }
    REQUIRE(reqs.size() == 3);
    CHECK(ParseJson(reqs[0].body).GetString("prompt_cache_key") ==
          "pike-p-override");
    CHECK(ParseJson(reqs[0].body).GetString("prompt_cache_retention") == "24h");
    CHECK_FALSE(ParseJson(reqs[1].body).Contains("prompt_cache_key"));
    CHECK(ParseJson(reqs[1].body).GetString("prompt_cache_retention") == "24h");
    CHECK_FALSE(ParseJson(reqs[2].body).Contains("prompt_cache_key"));
  }

  SUBCASE(
      "OpenAI Responses item-replay fidelity, parallel_tool_calls, and "
      "session affinity headers") {
    std::vector<RecordedHttpRequest> reqs;
    std::function<HttpResponseScript(const RecordedHttpRequest&)> responder =
        [](const RecordedHttpRequest&) {
          return sse::StreamBuilder{}.ResponsesCompleted().Response();
        };
    LoopbackHttpServer srv(loop, [&](std::string_view raw) {
      auto rec = ParseRecordedRequest(raw);
      auto resp = responder(rec);
      reqs.push_back(std::move(rec));
      return resp;
    });
    REQUIRE(srv.ok());

    RuntimeConfig cfg{};
    cfg.providers["oai"] = Route(P::kOpenAiResponses, srv.BaseUrl() + "/v1");
    cfg.providers["oai_hdr"] = {
        .protocol = P::kOpenAiResponses,
        .base_url = srv.BaseUrl() + "/v1",
        .extra_headers = {{"Session-Id", "override-sess"},
                          {"X-Client-Request-Id", "override-req"}}};
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    // 1. Decode rs_* reasoning id, msg_* + phase, and guard duplicate
    // output_item.done.
    responder = [](const RecordedHttpRequest&) {
      return sse::StreamBuilder{}
          .Data(
              R"({"type":"response.output_item.done","output_index":0,"item":{"type":"reasoning","id":"rs_abc123","encrypted_content":"gAAAA_enc"}})")
          .Data(
              R"({"type":"response.output_text.delta","delta":"Checking..."})")
          .Data(
              R"({"type":"response.output_item.done","output_index":1,"item":{"type":"message","id":"msg_1","phase":"commentary","status":"completed"}})")
          .Data(
              R"({"type":"response.output_item.done","output_index":1,"item":{"type":"message","id":"msg_1","phase":"commentary","status":"completed"}})")
          .Data(
              R"({"type":"response.output_item.done","output_index":2,"item":{"type":"message","id":"msg_2","phase":"final_answer","status":"completed"}})")
          .Data(
              R"({"type":"response.output_item.done","output_index":3,"item":{"type":"message","id":"msg_3","phase":"unknown_phase","status":"completed"}})")
          .Data(
              R"({"type":"response.output_item.done","output_index":4,"item":{"type":"reasoning","id":"non_rs_id","encrypted_content":"gAAAA_plain"}})")
          .ResponsesCompleted()
          .Response();
    };
    StreamEventCollector col;
    REQUIRE(StreamSync(loop, rt,
                       {.model = "oai/gpt-5.4",
                        .messages = {User("hi")},
                        .session_id = "sess-affinity-1"},
                       &col)
                .has_value());

    std::vector<std::string> think_sigs, text_sigs;
    for (const auto& ev : col.raw) {
      if (const auto* ts = std::get_if<ThinkingSignature>(&ev)) {
        think_sigs.push_back(ts->signature);
      } else if (const auto* tx = std::get_if<TextSignature>(&ev)) {
        text_sigs.push_back(tx->signature);
      }
    }
    REQUIRE(think_sigs.size() == 2U);
    CHECK(think_sigs[0] == "rs_abc123|gAAAA_enc");
    CHECK(think_sigs[1] == "gAAAA_plain");
    REQUIRE(text_sigs.size() == 3U);
    CHECK(text_sigs[0] == "msg_1|commentary");
    CHECK(text_sigs[1] == "msg_2|final_answer");
    CHECK(text_sigs[2] == "msg_3");

    // Session affinity headers emitted when session_id is non-empty, and
    // parallel_tool_calls omitted when tools is empty.
    REQUIRE(reqs.size() == 1U);
    CHECK(reqs[0].Header("session-id") == "sess-affinity-1");
    CHECK(reqs[0].Header("x-client-request-id") == "sess-affinity-1");
    CHECK_FALSE(ParseJson(reqs[0].body).Contains("parallel_tool_calls"));

    // 2. Replay reasoning id, assistant message status/id/phase/annotations,
    // function_call status, parallel_tool_calls: true, and empty-blocks
    // assistant message.
    reqs.clear();
    responder = [](const RecordedHttpRequest&) {
      return sse::StreamBuilder{}.ResponsesCompleted().Response();
    };
    REQUIRE(
        StreamSync(
            loop, rt,
            {.model = "oai/gpt-5.4",
             .messages = {User("check"),
                          Asst({Think("plan", "rs_abc123|gAAAA_enc"),
                                Think("legacy", "gAAAA_legacy"),
                                TextBlock{.text = "Checking...",
                                          .signature = "msg_1|commentary"},
                                TextBlock{.text = "Done.",
                                          .signature = "msg_2|final_answer"},
                                ToolUse("call_1", "read",
                                        R"({"path":"a.txt"})")}),
                          Tool("call_1", "contents"),
                          ModelMessage{.role = MessageRole::kAssistant,
                                       .content = "plain reply"}},
             .tools = {{.name = "read",
                        .description = "Read file",
                        .parameters_json = R"({"type":"object"})"}}})
            .has_value());
    REQUIRE(reqs.size() == 1U);
    CHECK(reqs[0].Header("session-id").empty());
    CHECK(reqs[0].Header("x-client-request-id").empty());
    const auto body = ParseJson(reqs[0].body);
    CHECK(body.GetBool("parallel_tool_calls") == true);

    const auto& in = RequireArray(body, "input", 8U);
    // input[0]: user message (input_text has no annotations)
    CHECK(JsonPath(in[0], "content", 0U).GetString("type") == "input_text");
    CHECK_FALSE(JsonPath(in[0], "content", 0U).Contains("annotations"));
    // input[1]: reasoning with rs_* id
    CHECK(in[1].GetString("type") == "reasoning");
    CHECK(in[1].GetString("id") == "rs_abc123");
    CHECK(in[1].GetString("encrypted_content") == "gAAAA_enc");
    CHECK_FALSE(JsonPath(in[1], "summary", 0U).Contains("annotations"));
    // input[2]: legacy reasoning without rs_* prefix
    CHECK(in[2].GetString("type") == "reasoning");
    CHECK_FALSE(in[2].Contains("id"));
    CHECK(in[2].GetString("encrypted_content") == "gAAAA_legacy");
    // input[3]: commentary assistant message
    CHECK(in[3].GetString("type") == "message");
    CHECK(in[3].GetString("role") == "assistant");
    CHECK(in[3].GetString("status") == "completed");
    CHECK(in[3].GetString("id") == "msg_1");
    CHECK(in[3].GetString("phase") == "commentary");
    const auto& c3 = JsonPath(in[3], "content", 0U);
    CHECK(c3.GetString("type") == "output_text");
    CHECK(c3.GetString("text") == "Checking...");
    RequireArray(c3, "annotations", 0U);
    // input[4]: final_answer assistant message
    CHECK(in[4].GetString("type") == "message");
    CHECK(in[4].GetString("status") == "completed");
    CHECK(in[4].GetString("id") == "msg_2");
    CHECK(in[4].GetString("phase") == "final_answer");
    RequireArray(JsonPath(in[4], "content", 0U), "annotations", 0U);
    // input[5]: function_call with status completed
    CHECK(in[5].GetString("type") == "function_call");
    CHECK(in[5].GetString("status") == "completed");
    // input[7]: empty-blocks assistant message
    CHECK(in[7].GetString("type") == "message");
    CHECK(in[7].GetString("status") == "completed");
    CHECK_FALSE(in[7].Contains("id"));
    CHECK_FALSE(in[7].Contains("phase"));
    RequireArray(JsonPath(in[7], "content", 0U), "annotations", 0U);

    // 3. User extra_headers override session-id / x-client-request-id
    // case-insensitively without duplicates.
    reqs.clear();
    REQUIRE(StreamSync(loop, rt,
                       {.model = "oai_hdr/gpt-5.4",
                        .messages = {User("hi")},
                        .session_id = "sess-should-be-overridden"})
                .has_value());
    REQUIRE(reqs.size() == 1U);
    CHECK(reqs[0].Header("session-id") == "override-sess");
    CHECK(reqs[0].Header("x-client-request-id") == "override-req");
    int sess_hdr_count = 0, req_hdr_count = 0;
    for (const auto& [k, _] : reqs[0].headers) {
      std::string lk = k;
      for (char& ch : lk) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
      }
      if (lk == "session-id") ++sess_hdr_count;
      if (lk == "x-client-request-id") ++req_hdr_count;
    }
    CHECK(sess_hdr_count == 1);
    CHECK(req_hdr_count == 1);
  }

  SUBCASE(
      "openai_responses defaults to PromptCacheScope::kSession on loaded "
      "config and built-in preset") {
    // Built-in openai preset defaults to kSession when not explicitly
    // overridden in config.providers, while raw FromConfig routes keep kPrefix.
    RuntimeConfig raw_cfg{};
    raw_cfg.providers["resp_raw"] = {.protocol = P::kOpenAiResponses,
                                     .base_url = "https://example.invalid/v1"};
    ModelRuntime raw_rt = ModelRuntime::FromConfig(http, std::move(raw_cfg));
    CHECK(raw_rt.Catalog().PromptCacheScopeFor("openai/gpt-5", "") ==
          PromptCacheScope::kSession);
    CHECK(raw_rt.Catalog().PromptCacheScopeFor(
              "anthropic/claude-sonnet-4-5", "") == PromptCacheScope::kPrefix);
    CHECK(raw_rt.Catalog().PromptCacheScopeFor("resp_raw/m", "") ==
          PromptCacheScope::kPrefix);

    // Loaded disk config defaults openai_responses providers to kSession while
    // keeping kPrefix for other protocols and respecting explicit overrides.
    IsolatedConfigEnv cfg_env;
    std::filesystem::create_directories(cfg_env.ConfigDir());
    WriteFile(cfg_env.ConfigDir() + "/config.json",
              R"({
          "providers": {
            "resp_default": {
              "protocol": "openai_responses",
              "base_url": "https://resp.example.invalid/v1"
            },
            "resp_off": {
              "protocol": "openai_responses",
              "base_url": "https://resp.example.invalid/v1",
              "prompt_cache_scope": "off"
            },
            "chat_default": {
              "protocol": "openai_chat_completions",
              "base_url": "https://chat.example.invalid/v1"
            },
            "anth_default": {
              "protocol": "anthropic_messages",
              "base_url": "https://anth.example.invalid/v1"
            },
            "gem_default": {
              "protocol": "gemini_generate_content",
              "base_url": "https://gem.example.invalid/v1beta"
            }
          }
        })");
    auto opened =
        ModelRuntime::Open(http, {.cwd = cfg_env.Root(),
                                  .config_dir = cfg_env.ConfigDir(),
                                  .data_dir = cfg_env.DataDir(),
                                  .state_dir = cfg_env.Root() + "/state",
                                  .offline = true});
    REQUIRE(opened.has_value());
    CHECK(opened->Catalog().PromptCacheScopeFor("resp_default/m", "") ==
          PromptCacheScope::kSession);
    CHECK(opened->Catalog().PromptCacheScopeFor("resp_off/m", "") ==
          PromptCacheScope::kOff);
    CHECK(opened->Catalog().PromptCacheScopeFor("chat_default/m", "") ==
          PromptCacheScope::kPrefix);
    CHECK(opened->Catalog().PromptCacheScopeFor("anth_default/m", "") ==
          PromptCacheScope::kPrefix);
    CHECK(opened->Catalog().PromptCacheScopeFor("gem_default/m", "") ==
          PromptCacheScope::kPrefix);
    CHECK(opened->Catalog().PromptCacheScopeFor("openai/gpt-5", "") ==
          PromptCacheScope::kSession);

    // Global prompt_cache_scope explicitly set to "prefix" overrides the
    // openai_responses default.
    WriteFile(cfg_env.ConfigDir() + "/config.json",
              R"({
          "prompt_cache_scope": "prefix",
          "providers": {
            "resp_default": {
              "protocol": "openai_responses",
              "base_url": "https://resp.example.invalid/v1"
            }
          }
        })");
    auto opened_global =
        ModelRuntime::Open(http, {.cwd = cfg_env.Root(),
                                  .config_dir = cfg_env.ConfigDir(),
                                  .data_dir = cfg_env.DataDir(),
                                  .state_dir = cfg_env.Root() + "/state",
                                  .offline = true});
    REQUIRE(opened_global.has_value());
    CHECK(opened_global->Catalog().PromptCacheScopeFor("resp_default/m", "") ==
          PromptCacheScope::kPrefix);
  }
}

TEST_CASE(
    "ModelRuntime::Catalog: provenance, ETag/TTL, selection, heuristics") {
  IsolatedProviderEnv env;
  EventLoop loop;

  SUBCASE(
      "provenance, ETag 304, trace=false, selection, cycling, offline, sub") {
    TempDir tmp;
    const std::string cp = tmp.Path() + "/model-catalog-cache.json";
    const std::string tp = tmp.Path() + "/pike-trace.sse";
    ScopedEnv trace_env("PIKE_TRACE", tp.c_str());
    auto hr = HttpClient::Create(loop);
    REQUIRE(hr.has_value());
    HttpClient& http = *hr;
    REQUIRE(http.Tracing());

    int reqs = 0;
    std::string inm;
    LoopbackHttpServer srv(loop, [&](std::string_view raw) -> HttpResponseScript {
      auto req = ParseRecordedRequest(raw);
      if (req.target == "/v1/models") {
        ++reqs;
        inm = req.Header("if-none-match");
        if (inm == "\"etag-v1\"")
          return {.status = 304,
                  .status_text = "Not Modified",
                  .headers = {{"etag", "\"etag-v1\""}}};
        return sse::JsonResponse(
            R"({"data":[{"id":"claude-sonnet-4","name":"Sonnet 4","context_length":200000,"pricing":{"prompt":"0.000003","completion":"0.000015"}},{"id":"custom-mystery","name":"Mystery Model"}]})",
            200, {{"etag", "\"etag-v1\""}});
      }
      if (req.target == "/v1/chat/completions")
        return sse::OpenAiChatReply("ok");
      return {.status = 404};
    });
    REQUIRE(srv.ok());

    std::int64_t now = 1'700'000'000;
    auto mk = [&]() {
      RuntimeConfig c{};
      c.cache_path = cp;
      c.cache_ttl = std::chrono::seconds{600};
      c.clock = [&]() { return now; };
      c.providers["gw"] =
          Route(P::kOpenAiChatCompletions, srv.BaseUrl(), "sk-gw");
      c.providers["bad"] = Route(std::nullopt, "https://bad.example.com",
                                 "sk-bad", "bogus_wire");
      c.providers["anthropic"] =
          Route(std::nullopt, "https://custom-anthropic.example.com/v1",
                "sk-ant-bad", "invalid_preset_proto");
      c.declared_models["gw"] = {
          {.id = "claude-sonnet-4", .context_window = 250'000},
          {.id = "free-local", .pricing = ModelPricing{}}};
      return c;
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, mk());
    const auto bad = rt.Catalog().FindProvider("bad");
    REQUIRE(bad.has_value());
    CHECK_FALSE(bad->protocol.has_value());
    CHECK(bad->protocol_name == "bogus_wire");
    CHECK_FALSE(bad->ready);
    CHECK_FALSE(bad->missing_reason.empty());
    CHECK_FALSE(rt.Catalog().Diagnostics().empty());
    CheckErr(rt.Catalog().ValidateModel("bad/m"), ErrorCode::kInvalidArgument);
    CheckErr(StreamSync(loop, rt, {.model = "bad/m"}),
             ErrorCode::kInvalidArgument);
    for (const auto& [pr, u] :
         std::initializer_list<std::pair<const char*, const char*>>{
             {"bad", "https://bad.example.com"},
             {"anthropic", "https://custom-anthropic.example.com/v1"}}) {
      CAPTURE(pr);
      const auto w = rt.Catalog().ResolveWireInfo(pr);
      CHECK(w.api.empty());
      CHECK(w.base_url == u);
    }
    CHECK(rt.Catalog().ResolveWireInfo("openai").api == "openai-responses");
    CHECK_FALSE(rt.Catalog().ResolveWireInfo("openai").base_url.empty());
    CHECK(rt.Catalog().HasReadyProvider());
    CHECK_FALSE(rt.Catalog().IsOffline());
    const auto gww = rt.Catalog().ResolveWireInfo("gw");
    CHECK(gww.api == "openai-completions");
    CHECK(gww.base_url == srv.BaseUrl());
    CHECK(rt.Catalog().ExtractProviderPrefix("gw/claude-sonnet-4:high") ==
          "gw");

    int s1 = 0, s2 = 0;
    CatalogSubscription sub1, sub2;
    sub1 = rt.Catalog().SubscribeUpdated([&]() {
      ++s1;
      sub2.Reset();
    });
    sub2 = rt.Catalog().SubscribeUpdated([&]() { ++s2; });

    auto ref_gw = [&](bool force = false) {
      return RunTaskSync(loop, rt.Catalog().Refresh(
                                   {.provider = "gw", .force_refresh = force}));
    };
    const auto rep = ref_gw();
    REQUIRE(rep.has_value());
    REQUIRE(rep->providers.size() == 1);
    CHECK(rep->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    CHECK(reqs == 1);
    CHECK(s1 == 1);
    CHECK(s2 == 0);
    CHECK(ReadFile(tp).empty());
    CHECK(rt.Catalog().DefaultModel() == "gw/claude-sonnet-4");

    const auto son = rt.Catalog().ResolveModel("gw/claude-sonnet-4");
    REQUIRE(son.has_value());
    CHECK(son->context_window == 250'000);
    CHECK(son->context_window_provenance == MP::kDeclared);
    REQUIRE(son->pricing.has_value());
    CHECK(son->pricing_provenance == MP::kDiscovered);
    CHECK(son->SupportsReasoning());
    CHECK(son->reasoning_provenance == MP::kHeuristic);
    const auto mys = rt.Catalog().ResolveModel("gw/custom-mystery");
    REQUIRE(mys.has_value());
    CHECK_FALSE(mys->pricing.has_value());
    CHECK(mys->pricing_provenance == MP::kUnknown);
    const auto fm = rt.Catalog().ResolveModel("gw/free-local");
    REQUIRE(fm.has_value());
    REQUIRE(fm->pricing.has_value());
    CHECK(fm->pricing->IsFree());
    CHECK(fm->pricing_provenance == MP::kDeclared);

    CHECK(ref_gw()->providers[0].outcome ==
          ProviderRefreshOutcome::kSkippedFresh);
    CHECK(reqs == 1);
    now += 700;
    CHECK(rt.Catalog().IsProviderCacheStale("gw"));
    CHECK(ref_gw()->providers[0].outcome ==
          ProviderRefreshOutcome::kNotModified);
    CHECK(inm == "\"etag-v1\"");
    CHECK(reqs == 2);
    CHECK_FALSE(rt.Catalog().IsProviderCacheStale("gw"));

    REQUIRE(StreamSync(loop, rt, {.model = "gw/claude-sonnet-4"}).has_value());
    const std::string tb = ReadFile(tp);
    CheckHas(tb, "/v1/chat/completions");
    CHECK(tb.find("/v1/models") == std::string::npos);

    const auto filt = rt.Catalog().FilterModels("sonnet");
    REQUIRE(filt.size() == 1);
    CHECK(filt[0].id == "claude-sonnet-4");
    const auto sm = rt.Catalog().SelectModel("gw/claude-sonnet-4");
    REQUIRE(sm.has_value());
    REQUIRE(sm->has_value());
    CHECK((*sm)->id == "claude-sonnet-4");
    const auto sel = rt.Catalog().ResolveSelection(
        {.model_pattern = "sonnet:high",
         .scope_patterns = {"gw/claude-sonnet-4:medium", "gw/free-local"}});
    REQUIRE(sel.has_value());
    REQUIRE(sel->model.has_value());
    CHECK(sel->model->id == "claude-sonnet-4");
    CHECK(sel->thinking_level == TL::kHigh);
    REQUIRE(sel->scoped_models.size() == 2);
    rt.Catalog().SetScopedModels(sel->scoped_models);
    CHECK(rt.Catalog().ScopedModels().size() == 2);

    const auto nxt = rt.Catalog().PlanModelCycle("gw/claude-sonnet-4", false);
    REQUIRE(nxt.has_value());
    CHECK(nxt->model.id == "free-local");
    CHECK(nxt->is_scoped);
    CHECK_FALSE(nxt->scoped_thinking.has_value());
    const auto prv = rt.Catalog().PlanModelCycle("gw/free-local", true);
    REQUIRE(prv.has_value());
    CHECK(prv->model.id == "claude-sonnet-4");
    CHECK(prv->scoped_thinking == TL::kMedium);
    CHECK(rt.Catalog().PlanThinkingCycle("gw/claude-sonnet-4", TL::kOff) ==
          TL::kMinimal);
    CHECK_FALSE(rt.Catalog().PlanThinkingCycle("gw/free-local", TL::kOff));
    CHECK(rt.Catalog().AvailableThinkingLevels("gw/free-local").size() == 1);

    {
      RuntimeConfig off = mk();
      off.offline = true;
      ModelRuntime ort = ModelRuntime::FromConfig(http, std::move(off));
      CHECK(ort.Catalog().IsOffline());
      CHECK(ort.Catalog().LastCacheLoadReport().loaded);
      const auto cm = ort.Catalog().ResolveModel("gw/custom-mystery");
      REQUIRE(cm.has_value());
      CHECK(cm->provenance == MP::kCached);
      const int before = reqs;
      REQUIRE(RunTaskSync(loop, ort.Catalog().Refresh()).has_value());
      CHECK(reqs == before);
    }
    CatalogSubscription dangling;
    {
      ModelRuntime orig = ModelRuntime::FromConfig(http, mk());
      int mc = 0;
      dangling = orig.Catalog().SubscribeUpdated([&]() { ++mc; });
      ModelRuntime moved = std::move(orig);
      REQUIRE(RunTaskSync(loop, moved.Catalog().Refresh(
                                    {.provider = "gw", .force_refresh = true}))
                  .has_value());
      CHECK(mc == 1);
      CHECK(static_cast<bool>(dangling));
    }
    dangling.Reset();
    CHECK_FALSE(static_cast<bool>(dangling));
  }

  SUBCASE(
      "heuristics, cache corruption, provider_hint, multi-provider refresh") {
    HttpClient http = HttpClient::CreateUntraced(loop);
    {
      RuntimeConfig c{};
      c.providers["local_gw"] =
          Route(P::kOpenAiChatCompletions, "http://127.0.0.1:4000/v1");
      c.providers["second"] =
          Route(P::kOpenAiChatCompletions, "http://127.0.0.1:18082/v1");
      c.declared_models["local_gw"] = {{.id = "alpha"}};
      c.declared_models["second"] = {{.id = "beta"}};
      c.default_model = "local_gw/alpha";
      ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(c));
      CHECK(rt.Catalog().DefaultModel() == "local_gw/alpha");
      for (const auto& [hint, pr, key] : std::initializer_list<
               std::tuple<const char*, const char*, const char*>>{
               {"second", "second", "second/beta"},
               {"", "local_gw", "local_gw/alpha"}}) {
        CAPTURE(hint);
        const auto sel = rt.Catalog().ResolveSelection({.provider_hint = hint});
        REQUIRE(sel.has_value());
        CHECK(sel->provider == pr);
        CHECK(sel->model_key == key);
      }
      for (const auto& [id, ctx, out, lvl] : std::initializer_list<
               std::tuple<std::string_view, std::int64_t, std::int64_t, TL>>{
               {"claude-sonnet-4-5", 200'000, 64'000, TL::kMax},
               {"anthropic/claude-opus-4-6", 200'000, 64'000, TL::kMax},
               {"gpt-5.2-codex", 400'000, 128'000, TL::kHigh},
               {"o3-mini", 200'000, 100'000, TL::kHigh},
               {"google/gemini-2.5-pro", 1'048'576, 65'536, TL::kMax}}) {
        CAPTURE(id);
        const auto m = rt.Catalog().ResolveModel("local_gw/" + std::string{id});
        REQUIRE(m.has_value());
        CHECK(m->context_window == ctx);
        CHECK(m->max_output_tokens == out);
        REQUIRE_FALSE(m->reasoning_levels.empty());
        CHECK(m->reasoning_levels.back() == lvl);
        CHECK(m->provenance == MP::kHeuristic);
        CHECK_FALSE(m->pricing.has_value());
      }
      for (std::string_view id : {"custom-local-7b", "o100-custom"}) {
        CAPTURE(id);
        const auto m = rt.Catalog().ResolveModel("local_gw/" + std::string{id});
        REQUIRE(m.has_value());
        CHECK(m->context_window == 0);
        CHECK(m->max_output_tokens == 0);
        CHECK(m->reasoning_levels.empty());
        CHECK(m->provenance == MP::kUnknown);
      }
    }
    {
      TempDir tmp;
      const auto cf = std::filesystem::path{tmp.Path()} / "cache.json";
      for (const auto& [content, miss] : std::initializer_list<
               std::pair<std::optional<std::string_view>, bool>>{
               {std::nullopt, true},
               {"{bad json", false},
               {R"({"version":999,"providers":{}})", false}}) {
        CAPTURE(miss);
        if (content) WriteFileWithParents(cf, *content);
        RuntimeConfig c{};
        c.cache_path = cf.string();
        const auto rep = ModelRuntime::FromConfig(http, std::move(c))
                             .Catalog()
                             .LastCacheLoadReport();
        CHECK(rep.missing == miss);
        CHECK(rep.corrupted == !miss);
      }
    }

    TempDir tmp;
    const auto cf =
        std::filesystem::path{tmp.Path()} / "state/model-catalog-cache.json";
    std::int64_t now = 1'700'000'000;
    std::deque<HttpResponseScript> gw_q{sse::JsonResponse(
        R"({"data":[{"id":"deepseek/deepseek-r1","name":"DeepSeek R1","context_length":163840,"top_provider":{"max_completion_tokens":32768},"architecture":{"input_modalities":["text","image"]},"supported_parameters":["reasoning"],"pricing":{"prompt":"0.00000055","completion":"0.00000219","input_cache_read":"0.00000014"}},{"id":"free-only","reasoning":true,"reasoning_levels":[],"pricing":{"prompt":"0","completion":"0"}},{"id":"unknown-price","pricing":{"input_per_million":-1,"output_per_million":-1}},{"id":"removed"}]})",
        200, {{"ETag", "\"e1\""}})};
    LoopbackHttpServer gw_srv(loop, [&](std::string_view) {
      REQUIRE_FALSE(gw_q.empty());
      auto r = std::move(gw_q.front());
      gw_q.pop_front();
      return r;
    });
    LoopbackHttpServer gem_srv(loop, [](std::string_view) {
      return sse::JsonResponse(
          R"({"models":[{"name":"models/gemini-2.5-pro-exp","displayName":"Gemini 2.5 Pro Exp","inputTokenLimit":2097152,"outputTokenLimit":65536,"thinking":true,"supportedGenerationMethods":["generateContent"]},{"name":"models/text-embedding-004","supportedGenerationMethods":["embedContent"]}]})");
    });
    LoopbackHttpServer brk_srv(loop, [](std::string_view) {
      return sse::JsonResponse(R"({"error":{"message":"unavailable"}})", 503);
    });
    REQUIRE(gw_srv.ok());
    REQUIRE(gem_srv.ok());
    REQUIRE(brk_srv.ok());

    RuntimeConfig cfg{};
    cfg.cache_path = cf.string();
    cfg.cache_ttl = std::chrono::seconds{600};
    cfg.clock = [&]() { return now; };
    cfg.providers["openrouter"] =
        Route(P::kOpenAiChatCompletions, gw_srv.BaseUrl() + "/or/v1", "or-k");
    cfg.providers["gemini"] =
        Route(P::kGeminiGenerateContent, gem_srv.BaseUrl() + "/gem", "gem-k");
    cfg.providers["broken"] =
        Route(P::kOpenAiChatCompletions, brk_srv.BaseUrl() + "/broken/v1");
    cfg.declared_models["broken"] = {
        {.id = "fallback", .context_window = 32768}};

    ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);
    REQUIRE(RunTaskSync(loop, rt.Catalog().Refresh()).has_value());
    const auto r1 =
        rt.Catalog().ResolveModel("openrouter/deepseek/deepseek-r1");
    REQUIRE(r1.has_value());
    CHECK(r1->context_window == 163840);
    CHECK(r1->SupportsImageInput());
    CHECK(r1->SupportsReasoning());
    REQUIRE(r1->pricing.has_value());
    CHECK(r1->pricing->input_per_million == doctest::Approx(0.55));
    const auto fm = rt.Catalog().ResolveModel("openrouter/free-only");
    REQUIRE(fm.has_value());
    REQUIRE(fm->pricing.has_value());
    CHECK(fm->reasoning_levels.empty());
    CHECK(fm->pricing->IsFree());
    CHECK_FALSE(rt.Catalog()
                    .ResolveModel("openrouter/unknown-price")
                    ->pricing.has_value());
    CHECK(rt.Catalog()
              .ResolveModel("gemini/gemini-2.5-pro-exp")
              ->context_window == 2097152);
    for (const auto& m : rt.Catalog().AvailableModels()) {
      CAPTURE(m.id);
      CHECK(m.id != "text-embedding-004");
    }
    CHECK(rt.Catalog().ResolveModel("broken/fallback")->context_window ==
          32768);

    std::size_t files = 0;
    for (const auto& _ :
         std::filesystem::directory_iterator(cf.parent_path())) {
      (void)_;
      ++files;
    }
    CHECK(files == 1);
    AssertJsonSnakeCase("model-catalog-cache.json", ReadFile(cf.string()));

    struct Retry {
      const char* name;
      std::optional<HttpResponseScript> rep;
      CatalogRefreshOptions opts;
      ProviderRefreshOutcome exp;
    };
    const Retry kR[] = {
        {"500",
         HttpResponseScript{.status = 500, .chunks = {"{}"}},
         {.provider = "openrouter", .force_refresh = true},
         ProviderRefreshOutcome::kFailed},
        {"timeout",
         HttpResponseScript{.hang = true},
         {.provider = "openrouter",
          .force_refresh = true,
          .total_timeout = std::chrono::milliseconds{100}},
         ProviderRefreshOutcome::kFailed},
        {"unready",
         std::nullopt,
         {.provider = "anthropic", .force_refresh = true},
         ProviderRefreshOutcome::kSkippedNotReady},
    };
    for (const auto& tc : kR) {
      CAPTURE(tc.name);
      if (tc.rep) gw_q.push_back(*tc.rep);
      const auto r = RunTaskSync(loop, rt.Catalog().Refresh(tc.opts));
      REQUIRE(r.has_value());
      CHECK(r->providers[0].outcome == tc.exp);
      CHECK(rt.Catalog().ResolveModel("openrouter/removed")->provenance ==
            MP::kDiscovered);
    }

    gw_q.push_back(
        sse::JsonResponse(R"({"data":[{"id":"added","context_window":64000}]})",
                          200, {{"ETag", "\"e2\""}}));
    const auto rep2 =
        RunTaskSync(loop, rt.Catalog().Refresh({.provider = "openrouter",
                                                .force_refresh = true}));
    REQUIRE(rep2.has_value());
    CHECK(rep2->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    for (const auto& m : rt.Catalog().AvailableModels()) {
      CAPTURE(m.id);
      CHECK(m.id != "removed");
    }
    CHECK(rt.Catalog().ResolveModel("openrouter/removed")->provenance ==
          MP::kUnknown);
    CHECK(rt.Catalog().ResolveModel("openrouter/added")->provenance ==
          MP::kDiscovered);

    cfg.providers["openrouter"].base_url = "http://127.0.0.1:4300/v1";
    ModelRuntime changed = ModelRuntime::FromConfig(http, cfg);
    CHECK_FALSE(changed.Catalog().HasProviderCache("openrouter"));
    CHECK(changed.Catalog().HasProviderCache("gemini"));
  }
}

TEST_CASE(
    "ModelRuntime: ProviderCompat, adaptive thinking, Gemini thinkingLevel, "
    "and OpenAI Responses efforts") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::string last_body;
  LoopbackHttpServer srv(loop, [&](std::string_view raw) -> HttpResponseScript {
    const auto p = ParseRecordedRequest(raw);
    last_body = p.body;
    if (p.target == "/v1/messages") {
      return sse::StreamBuilder{}.AnthropicMessageStop().Response();
    }
    if (p.target == "/v1/responses") {
      return sse::StreamBuilder{}.ResponsesCompleted().Response();
    }
    if (p.target.find(":streamGenerateContent") != std::string::npos) {
      return sse::StreamBuilder{}.GeminiStop().Response();
    }
    return sse::StreamBuilder{}.ChatDone().Response();
  });
  REQUIRE(srv.ok());

  auto send = [&](ModelRuntime& rt, const InferenceRequest& r) {
    REQUIRE(StreamSync(loop, rt, r).has_value());
    return ParseJson(last_body);
  };

  SUBCASE("Anthropic adaptive thinking vs legacy budget_tokens and budgets") {
    RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl());
    cfg.thinking_budgets = {
        .minimal = 512, .low = 1500, .medium = 6000, .high = 20000};
    cfg.declared_models["ant"] = {
        {.id = "claude-opus-4-6",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "claude-sonnet-4.6",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "claude-opus-5",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "claude-sonnet-4-5",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "claude-sonnet-4-20250514",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "custom-adaptive",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax),
         .compat = ProviderCompat{.force_adaptive_thinking = true}},
        {.id = "claude-opus-4-6-legacy",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax),
         .compat = ProviderCompat{.force_adaptive_thinking = false}},
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    // Adaptive models emit thinking.type = "adaptive" + output_config.effort.
    for (const auto& [lvl, exp_effort] :
         std::initializer_list<std::pair<TL, std::string_view>>{
             {TL::kMinimal, "low"},
             {TL::kLow, "low"},
             {TL::kMedium, "medium"},
             {TL::kHigh, "high"},
             {TL::kXHigh, "max"},
             {TL::kMax, "max"}}) {
      CAPTURE(lvl);
      const auto d =
          send(rt, {.model = "ant/claude-opus-4-6",
                    .messages = {User("go")},
                    .sampling = {.temperature = 0.5, .max_tokens = 4096},
                    .thinking = lvl});
      CHECK(RequireField(d, "thinking").GetString("type") == "adaptive");
      CHECK_FALSE(RequireField(d, "thinking").Contains("budget_tokens"));
      CHECK(RequireField(d, "output_config").GetString("effort") == exp_effort);
      CHECK(d.GetInt64("max_tokens") == 4096);
      CHECK_FALSE(d.Contains("temperature"));
    }

    // Adaptive models with kOff explicitly emit thinking.type = "disabled".
    {
      const auto d = send(rt, {.model = "ant/claude-opus-4-6",
                               .messages = {User("go")},
                               .sampling = {.temperature = 0.4},
                               .thinking = TL::kOff});
      CHECK(RequireField(d, "thinking").GetString("type") == "disabled");
      CHECK_FALSE(d.Contains("output_config"));
      CHECK(d.GetDouble("temperature") == doctest::Approx(0.4));
    }

    // Dot minor version (4.6) and Claude 5+ also activate adaptive thinking.
    for (std::string_view m : {"ant/claude-sonnet-4.6", "ant/claude-opus-5",
                               "ant/custom-adaptive"}) {
      CAPTURE(m);
      const auto d = send(rt, {.model = std::string{m},
                               .messages = {User("go")},
                               .thinking = TL::kHigh});
      CHECK(RequireField(d, "thinking").GetString("type") == "adaptive");
      CHECK(RequireField(d, "output_config").GetString("effort") == "high");
    }

    // Legacy models and force_adaptive_thinking = false use budget_tokens +
    // thinking_budgets overrides (and ignore 8-digit release dates).
    for (std::string_view m :
         {"ant/claude-sonnet-4-5", "ant/claude-sonnet-4-20250514",
          "ant/claude-opus-4-6-legacy"}) {
      CAPTURE(m);
      const auto d = send(rt, {.model = std::string{m},
                               .messages = {User("go")},
                               .sampling = {.max_tokens = 2048},
                               .thinking = TL::kMedium});
      CHECK(RequireField(d, "thinking").GetString("type") == "enabled");
      CHECK(RequireField(d, "thinking").GetInt64("budget_tokens") == 6000);
      CHECK(d.GetInt64("max_tokens") == 10096);
      CHECK_FALSE(d.Contains("output_config"));
    }

    // Legacy model with kOff omits thinking cleanly.
    {
      const auto d = send(rt, {.model = "ant/claude-sonnet-4-5",
                               .messages = {User("go")},
                               .thinking = TL::kOff});
      CHECK_FALSE(d.Contains("thinking"));
    }

    // Per-request thinking_budgets override runtime defaults.
    {
      const auto d = send(rt, {.model = "ant/claude-sonnet-4-5",
                               .messages = {User("go")},
                               .thinking = TL::kHigh,
                               .thinking_budgets = {.high = 12345}});
      CHECK(RequireField(d, "thinking").GetInt64("budget_tokens") == 12345);
    }
  }

  SUBCASE("OpenAI Responses preserves all effort levels and honors compat") {
    RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl());
    cfg.declared_models["oai"] = {
        {.id = "gpt-5.2-codex",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "gpt-5-nostore",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax),
         .compat = ProviderCompat{.supports_developer_role = false,
                                  .supports_store = false}},
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    for (const auto& [lvl, exp] :
         std::initializer_list<std::pair<TL, std::string_view>>{
             {TL::kMinimal, "minimal"},
             {TL::kLow, "low"},
             {TL::kMedium, "medium"},
             {TL::kHigh, "high"},
             {TL::kXHigh, "xhigh"},
             {TL::kMax, "max"}}) {
      CAPTURE(lvl);
      const auto d = send(rt, {.model = "oai/gpt-5.2-codex",
                               .messages = {User("solve")},
                               .thinking = lvl});
      CHECK(RequireField(d, "reasoning").GetString("effort") == exp);
      CHECK(d.GetBool("store") == false);
    }

    // supports_store = false omits store; supports_developer_role = false uses
    // system role for system messages / system_suffix.
    const auto d = send(
        rt,
        {.model = "oai/gpt-5-nostore",
         .system_suffix = "runtime ctx",
         .messages = {{.role = MessageRole::kSystem, .content = "extra sys"},
                      User("go")},
         .thinking = TL::kXHigh});
    CHECK_FALSE(d.Contains("store"));
    CHECK(RequireField(d, "reasoning").GetString("effort") == "xhigh");
    const auto& in = RequireArray(d, "input", 3U);
    CHECK(in[0].GetString("role") == "system");
    CHECK(in[1].GetString("role") == "system");
    CHECK(in[2].GetString("role") == "user");
  }

  SUBCASE("Gemini 3+/4+/Gemma 4 thinkingLevel vs Gemini 2.5 thinkingBudget") {
    RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl());
    cfg.declared_models["gem"] = {
        {.id = "gemini-3-pro",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "gemini-3.1-pro-preview",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "gemini-4-pro",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "gemma-4-27b-it",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kHigh)},
        {.id = "gemini-2.5-pro",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
        {.id = "gemini-2.5-flash-lite",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kMax)},
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    // Discrete thinkingLevel for Gemini 3+/4+/Gemma 4.
    for (const auto& [lvl, exp] :
         std::initializer_list<std::pair<TL, std::string_view>>{
             {TL::kMinimal, "MINIMAL"},
             {TL::kLow, "LOW"},
             {TL::kMedium, "MEDIUM"},
             {TL::kHigh, "HIGH"},
             {TL::kXHigh, "XHIGH"},
             {TL::kMax, "XHIGH"}}) {
      CAPTURE(lvl);
      const auto d = send(rt, {.model = "gem/gemini-3.1-pro-preview",
                               .messages = {User("go")},
                               .thinking = lvl});
      const auto& tc = JsonPath(d, "generationConfig", "thinkingConfig");
      CHECK(tc.GetBool("includeThoughts") == true);
      CHECK(tc.GetString("thinkingLevel") == exp);
      CHECK_FALSE(tc.Contains("thinkingBudget"));
    }
    for (std::string_view m :
         {"gem/gemini-3-pro", "gem/gemini-4-pro", "gem/gemma-4-27b-it"}) {
      CAPTURE(m);
      const auto d = send(rt, {.model = std::string{m},
                               .messages = {User("go")},
                               .thinking = TL::kHigh});
      const auto& tc = JsonPath(d, "generationConfig", "thinkingConfig");
      CHECK(tc.GetString("thinkingLevel") == "HIGH");
      CHECK_FALSE(tc.Contains("thinkingBudget"));
    }

    // Budget-based Gemini 2.5 models use model defaults and thinking_budgets.
    {
      const auto d_pro = send(rt, {.model = "gem/gemini-2.5-pro",
                                   .messages = {User("go")},
                                   .thinking = TL::kHigh});
      const auto& tc = JsonPath(d_pro, "generationConfig", "thinkingConfig");
      CHECK(tc.GetInt64("thinkingBudget") == 32768);
      CHECK_FALSE(tc.Contains("thinkingLevel"));

      const auto d_lite = send(rt, {.model = "gem/gemini-2.5-flash-lite",
                                    .messages = {User("go")},
                                    .thinking = TL::kMinimal});
      CHECK(JsonPath(d_lite, "generationConfig", "thinkingConfig")
                .GetInt64("thinkingBudget") == 512);

      const auto d_override = send(rt, {.model = "gem/gemini-2.5-pro",
                                        .messages = {User("go")},
                                        .thinking = TL::kMedium,
                                        .thinking_budgets = {.medium = 4096}});
      CHECK(JsonPath(d_override, "generationConfig", "thinkingConfig")
                .GetInt64("thinkingBudget") == 4096);
    }
  }

  SUBCASE("OpenAI Chat Completions ProviderCompat & per-model override") {
    RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl(), /*gw_v1=*/true);
    cfg.providers["gw"].compat = ProviderCompat{
        .max_tokens_field = "max_completion_tokens",
        .thinking_format = "openrouter",
        .supports_developer_role = true,
        .supports_store = true,
        .supports_usage_in_streaming = false,
        .cache_control_format = "anthropic",
    };
    cfg.declared_models["gw"] = {
        {.id = "default-or", .reasoning_levels = ThinkingLevelsUpTo(TL::kHigh)},
        {.id = "deepseek-r1",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kHigh),
         .compat = ProviderCompat{.max_tokens_field = "max_tokens",
                                  .thinking_format = "deepseek",
                                  .supports_usage_in_streaming = true,
                                  .cache_control_format = "none"}},
        {.id = "qwen-thinking",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kHigh),
         .compat = ProviderCompat{.thinking_format = "qwen"}},
        {.id = "zai-glm",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kHigh),
         .compat = ProviderCompat{.thinking_format = "zai"}},
        {.id = "no-thinking-wire",
         .reasoning_levels = ThinkingLevelsUpTo(TL::kHigh),
         .compat = ProviderCompat{.thinking_format = "none"}},
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    // Provider-level compat: max_completion_tokens, openrouter reasoning,
    // developer role, store=false, no stream_options, anthropic cache_control.
    {
      const auto d =
          send(rt, {.model = "gw/default-or",
                    .system = "System prompt",
                    .messages = {User("hello")},
                    .sampling = {.max_tokens = 1024},
                    .tools = {{"read", "Read file", R"({"type":"object"})"}},
                    .thinking = TL::kHigh,
                    .cache = {.retention = CacheRetention::kLong,
                              .cache_system = true,
                              .cache_tools = true,
                              .message_breakpoints = {0}}});
      CHECK_FALSE(d.Contains("stream_options"));
      CHECK(d.GetBool("store") == false);
      CHECK(d.GetInt64("max_completion_tokens") == 1024);
      CHECK_FALSE(d.Contains("max_tokens"));
      CHECK(RequireField(d, "reasoning").GetString("effort") == "high");
      CHECK_FALSE(d.Contains("reasoning_effort"));
      const auto& msgs = RequireArray(d, "messages", 2U);
      CHECK(msgs[0].GetString("role") == "developer");
      CHECK(
          JsonPath(msgs[0], "content", 0U, "cache_control").GetString("ttl") ==
          "1h");
      CHECK(
          JsonPath(msgs[1], "content", 0U, "cache_control").GetString("type") ==
          "ephemeral");
      CHECK(JsonPath(d, "tools", 0U, "cache_control").GetString("ttl") == "1h");
    }

    // Per-model override merges onto provider compat (inherits developer role,
    // overrides max_tokens_field, thinking_format, stream_options, cache).
    {
      const auto d = send(rt, {.model = "gw/deepseek-r1",
                               .system = "Sys",
                               .messages = {User("solve")},
                               .sampling = {.max_tokens = 512},
                               .thinking = TL::kMedium});
      CHECK(RequireField(d, "stream_options").GetBool("include_usage") == true);
      CHECK(d.GetInt64("max_tokens") == 512);
      CHECK_FALSE(d.Contains("max_completion_tokens"));
      CHECK(d.GetBool("enable_thinking") == true);
      CHECK_FALSE(d.Contains("reasoning"));
      CHECK_FALSE(d.Contains("reasoning_effort"));
      const auto& msgs = RequireArray(d, "messages", 2U);
      CHECK(msgs[0].GetString("role") == "developer");
      CHECK(msgs[0].GetString("content") == "Sys");
    }

    // Qwen enable_thinking, Z.ai thinking.type="enabled", and "none" omission.
    {
      const auto dq = send(rt, {.model = "gw/qwen-thinking",
                                .messages = {User("go")},
                                .thinking = TL::kLow});
      CHECK(dq.GetBool("enable_thinking") == true);

      const auto dz = send(rt, {.model = "gw/zai-glm",
                                .messages = {User("go")},
                                .thinking = TL::kLow});
      CHECK(RequireField(dz, "thinking").GetString("type") == "enabled");

      const auto dn = send(rt, {.model = "gw/no-thinking-wire",
                                .messages = {User("go")},
                                .thinking = TL::kHigh});
      CHECK_FALSE(dn.Contains("reasoning_effort"));
      CHECK_FALSE(dn.Contains("reasoning"));
      CHECK_FALSE(dn.Contains("enable_thinking"));
      CHECK_FALSE(dn.Contains("thinking"));
    }
  }

  SUBCASE(
      "ModelRuntime::Open threads config.json compat and thinking_budgets") {
    TempDir tmp;
    const std::string cdir = tmp.Path() + "/cfg";
    const std::string ddir = tmp.Path() + "/data";
    const std::string sdir = tmp.Path() + "/state";
    WriteFileWithParents(
        cdir + "/config.json",
        "{"
        "\"thinking_budgets\":{\"medium\":3333},"
        "\"providers\":{"
        "\"gw\":{"
        "\"protocol\":\"openai_chat_completions\","
        "\"base_url\":\"" +
            srv.BaseUrl() +
            "/v1\","
            "\"compat\":{\"max_tokens_field\":\"max_completion_tokens\","
            "\"thinking_format\":\"openrouter\","
            "\"supports_usage_in_streaming\":false},"
            "\"models\":[{\"id\":\"m1\",\"reasoning_levels\":[\"high\"],"
            "\"compat\":{\"thinking_format\":\"zai\"}}]},"
            "\"ant\":{"
            "\"protocol\":\"anthropic_messages\","
            "\"base_url\":\"" +
            srv.BaseUrl() +
            "\","
            "\"models\":[{\"id\":\"claude-sonnet-4-5\","
            "\"reasoning_levels\":[\"medium\"]}]"
            "}}"
            "}");
    auto opened = ModelRuntime::Open(http, {.cwd = tmp.Path(),
                                            .config_dir = cdir,
                                            .data_dir = ddir,
                                            .state_dir = sdir,
                                            .project_trusted = false,
                                            .offline = true});
    REQUIRE(opened.has_value());

    const auto d_gw = send(*opened, {.model = "gw/m1",
                                     .messages = {User("go")},
                                     .sampling = {.max_tokens = 256},
                                     .thinking = TL::kHigh});
    CHECK(d_gw.GetInt64("max_completion_tokens") == 256);
    CHECK_FALSE(d_gw.Contains("stream_options"));
    CHECK(RequireField(d_gw, "thinking").GetString("type") == "enabled");

    const auto d_ant = send(*opened, {.model = "ant/claude-sonnet-4-5",
                                      .messages = {User("go")},
                                      .thinking = TL::kMedium});
    CHECK(RequireField(d_ant, "thinking").GetInt64("budget_tokens") == 3333);
  }
}

TEST_CASE(
    "ModelRuntime: OpenRouter BYOK cost, Responses/Gemini provider cost, "
    "and response_model capture") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::deque<HttpResponseScript> q;
  LoopbackHttpServer srv(loop, [&](std::string_view) -> HttpResponseScript {
    REQUIRE_FALSE(q.empty());
    auto r = std::move(q.front());
    q.pop_front();
    return r;
  });
  REQUIRE(srv.ok());

  RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl(), /*gw_v1=*/true);
  const ModelPricing kFallbackPrice{.input_per_million = 2.0,
                                    .output_per_million = 10.0};
  cfg.declared_models["gw"] = {{.id = "or-model", .pricing = kFallbackPrice}};
  cfg.declared_models["ant"] = {
      {.id = "claude-alias", .pricing = kFallbackPrice}};
  cfg.declared_models["oai"] = {{.id = "gpt-alias", .pricing = kFallbackPrice}};
  cfg.declared_models["gem"] = {
      {.id = "gemini-alias", .pricing = kFallbackPrice}};
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

  auto run_capture = [&](const InferenceRequest& req,
                         std::optional<TokenUsage>& out_usage,
                         std::string& out_response_model) {
    out_usage.reset();
    out_response_model.clear();
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream(req, [&](const StreamEvent&
                                                                 ev) {
              if (const auto* u = std::get_if<TokenUsage>(&ev)) {
                out_usage = *u;
              } else if (const auto* fin = std::get_if<StreamFinished>(&ev)) {
                out_response_model = fin->response_model;
              }
            })).has_value());
  };

  SUBCASE("OpenRouter BYOK sums fee + upstream_inference_cost") {
    q.push_back(sse::SseResponse(
        {"data: "
         R"({"model":"anthropic/claude-sonnet-4-5-20250929","choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1000,"completion_tokens":200,"cost":0.005,"is_byok":true,"cost_details":{"upstream_inference_cost":0.045,"upstream_inference_prompt_cost":0.015,"upstream_inference_completions_cost":0.030}}})"
         "\n\ndata: [DONE]\n\n"}));
    std::optional<TokenUsage> usage;
    std::string response_model;
    run_capture(UReq("gw/or-model"), usage, response_model);
    CHECK(response_model == "anthropic/claude-sonnet-4-5-20250929");
    REQUIRE(usage.has_value());
    REQUIRE(usage->cost.has_value());
    CHECK(usage->cost->total == doctest::Approx(0.05));
    CHECK(usage->cost->total_from_provider);
    CHECK(usage->cost->Source() == CostSource::kProvider);
  }

  SUBCASE("OpenRouter BYOK falls back to prompt + completions upstream sum") {
    q.push_back(sse::SseResponse(
        {"data: "
         R"({"model":"openai/gpt-5","choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1000,"completion_tokens":200,"cost":0.002,"is_byok":true,"cost_details":{"upstream_inference_cost":null,"upstream_inference_prompt_cost":0.01,"upstream_inference_completions_cost":0.02}}})"
         "\n\ndata: [DONE]\n\n"}));
    std::optional<TokenUsage> usage;
    std::string response_model;
    run_capture(UReq("gw/or-model"), usage, response_model);
    REQUIRE(usage.has_value());
    REQUIRE(usage->cost.has_value());
    CHECK(usage->cost->total == doctest::Approx(0.032));
    CHECK(usage->cost->total_from_provider);
  }

  SUBCASE("OpenRouter BYOK without upstream details falls back to catalog") {
    q.push_back(sse::SseResponse(
        {"data: "
         R"({"model":"openai/gpt-5","choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1000,"completion_tokens":200,"cost":0.001,"is_byok":true,"cost_details":null}})"
         "\n\ndata: [DONE]\n\n"}));
    std::optional<TokenUsage> usage;
    std::string response_model;
    run_capture(UReq("gw/or-model"), usage, response_model);
    REQUIRE(usage.has_value());
    REQUIRE(usage->cost.has_value());
    // Catalog fallback: 1000 * 2/1e6 + 200 * 10/1e6 = 0.004
    CHECK(usage->cost->total == doctest::Approx(0.004));
    CHECK_FALSE(usage->cost->total_from_provider);
    CHECK(usage->cost->Source() == CostSource::kEstimated);
  }

  SUBCASE("OpenAI Responses parses provider cost and captures response.model") {
    q.push_back(sse::SseResponse(
        {"event: response.created\ndata: "
         R"({"type":"response.created","response":{"id":"resp_1","model":"gpt-5.2-codex-2026-01"}})"
         "\n\nevent: response.completed\ndata: "
         R"({"type":"response.completed","response":{"id":"resp_1","model":"gpt-5.2-codex-2026-01","usage":{"input_tokens":1000,"output_tokens":200,"cost":0.003,"is_byok":true,"cost_details":{"upstream_inference_cost":0.027}}}})"
         "\n\n"}));
    std::optional<TokenUsage> usage;
    std::string response_model;
    run_capture(UReq("oai/gpt-alias"), usage, response_model);
    CHECK(response_model == "gpt-5.2-codex-2026-01");
    REQUIRE(usage.has_value());
    REQUIRE(usage->cost.has_value());
    CHECK(usage->cost->total == doctest::Approx(0.03));
    CHECK(usage->cost->total_from_provider);
  }

  SUBCASE("Gemini parses provider cost and captures modelVersion") {
    q.push_back(sse::SseResponse(
        {"data: "
         R"({"modelVersion":"gemini-3.1-pro-preview-05-06","candidates":[{"content":{"parts":[{"text":"hi"}]},"finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":500,"candidatesTokenCount":100,"cost":0.0125}})"
         "\n\n"}));
    std::optional<TokenUsage> usage;
    std::string response_model;
    run_capture(UReq("gem/gemini-alias"), usage, response_model);
    CHECK(response_model == "gemini-3.1-pro-preview-05-06");
    REQUIRE(usage.has_value());
    REQUIRE(usage->cost.has_value());
    CHECK(usage->cost->total == doctest::Approx(0.0125));
    CHECK(usage->cost->total_from_provider);
  }

  SUBCASE("Anthropic captures message.model as response_model") {
    q.push_back(sse::SseResponse(
        {"event: message_start\ndata: "
         R"({"type":"message_start","message":{"model":"claude-opus-4-6-20260205","usage":{"input_tokens":100,"output_tokens":1}}})"
         "\n\nevent: message_delta\ndata: "
         R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":50}})"
         "\n\nevent: message_stop\ndata: "
         R"({"type":"message_stop"})"
         "\n\n"}));
    std::optional<TokenUsage> usage;
    std::string response_model;
    run_capture(UReq("ant/claude-alias"), usage, response_model);
    CHECK(response_model == "claude-opus-4-6-20260205");
    REQUIRE(usage.has_value());
  }
}

TEST_CASE(
    "ModelRuntime: DocumentBlock, input_modalities_provenance, and "
    "output_schema across all 4 adapters") {
  SUBCASE("InputModality::kDocument and input_modalities_provenance tiers") {
    CHECK(InputModalityName(InputModality::kDocument) == "document");
    CHECK(ParseInputModality("document") == InputModality::kDocument);
    CHECK(ParseInputModality("DOCUMENT") == InputModality::kDocument);

    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);

    LoopbackHttpServer srv(loop, [](std::string_view raw) -> HttpResponseScript {
      const auto req = pike::testing::ParseRecordedRequest(raw);
      if (req.target == "/v1/models") {
        return HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks = {
                R"({"data":[{"id":"openrouter/doc-model","architecture":{"input_modalities":["text","image","file"]}},{"id":"openrouter/mod-str","architecture":{"modality":"text+image+file->text"}},{"id":"custom-mystery-9b"}]})"}};
      }
      return HttpResponseScript{.status = 404, .chunks = {"not found"}};
    });
    REQUIRE(srv.ok());

    RuntimeConfig cfg{};
    cfg.providers["gw"] = {.protocol = ProviderProtocol::kOpenAiChatCompletions,
                           .base_url = srv.BaseUrl() + "/v1",
                           .stored_api_key = "k"};
    cfg.declared_models["gw"] = {
        DeclaredModelEntry{.id = "declared-doc",
                           .input_modalities = {InputModality::kText,
                                                InputModality::kDocument}},
    };
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
    const auto rep =
        RunTaskSync(loop, rt.Catalog().Refresh({.provider = "gw"}));
    REQUIRE(rep.has_value());

    const auto decl = rt.Catalog().ResolveModel("gw/declared-doc");
    REQUIRE(decl.has_value());
    CHECK(decl->SupportsDocumentInput());
    CHECK_FALSE(decl->SupportsImageInput());
    CHECK(decl->input_modalities_provenance == MP::kDeclared);

    const auto disc = rt.Catalog().ResolveModel("gw/openrouter/doc-model");
    REQUIRE(disc.has_value());
    CHECK(disc->SupportsImageInput());
    CHECK(disc->SupportsDocumentInput());
    CHECK(disc->input_modalities_provenance == MP::kDiscovered);

    const auto mod_str = rt.Catalog().ResolveModel("gw/openrouter/mod-str");
    REQUIRE(mod_str.has_value());
    CHECK(mod_str->SupportsImageInput());
    CHECK(mod_str->SupportsDocumentInput());
    CHECK(mod_str->input_modalities_provenance == MP::kDiscovered);

    const auto heur = rt.Catalog().ResolveModel("gw/claude-sonnet-4-5");
    REQUIRE(heur.has_value());
    CHECK(heur->SupportsImageInput());
    CHECK(heur->SupportsDocumentInput());
    CHECK(heur->input_modalities_provenance == MP::kHeuristic);

    const auto unk = rt.Catalog().ResolveModel("gw/custom-mystery-9b");
    REQUIRE(unk.has_value());
    CHECK(unk->input_modalities_provenance == MP::kUnknown);
  }

  SUBCASE("DocumentBlock and output_schema wire encoding on all 4 adapters") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);

    std::string captured_body;
    std::deque<HttpResponseScript> q;
    LoopbackHttpServer srv(
        loop, [&](std::string_view raw) -> HttpResponseScript {
          captured_body = pike::testing::ParseRecordedRequest(raw).body;
          REQUIRE_FALSE(q.empty());
          auto resp = std::move(q.front());
          q.pop_front();
          return resp;
        });
    REQUIRE(srv.ok());

    RuntimeConfig cfg = FourProtoCfg(srv.BaseUrl(), /*gw_v1=*/true);
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));

    const std::string schema_str =
        R"({"type":"object","properties":{"summary":{"type":"string"}},"required":["summary"],"additionalProperties":false})";
    auto make_doc_req = [&](std::string model,
                            ThinkingLevel thinking = ThinkingLevel::kOff) {
      InferenceRequest req{};
      req.model = std::move(model);
      req.thinking = thinking;
      req.output_schema = OutputSchema{
          .name = "review_summary",
          .json_schema = schema_str,
          .strict = true,
      };
      ModelMessage msg{.role = MessageRole::kUser, .content = "Summarize"};
      msg.content_blocks.push_back(TextBlock{.text = "Summarize"});
      msg.content_blocks.push_back(DocumentBlock{
          .media_type = "application/pdf",
          .data_base64 = "JVBERi0xLjc=",
          .filename = "spec.pdf",
          .page_count = 2U,
      });
      req.messages.push_back(std::move(msg));
      return req;
    };

    // 1. Anthropic with adaptive thinking + output_schema merged in one
    //    `output_config` object AND native `document` block.
    q.push_back(sse::SseResponse(
        {"event: message_start\ndata: "
         R"({"type":"message_start","message":{"model":"claude-sonnet-4-6","usage":{"input_tokens":10,"output_tokens":1}}})"
         "\n\nevent: message_delta\ndata: "
         R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}})"
         "\n\nevent: message_stop\ndata: {\"type\":\"message_stop\"}\n\n"}));
    REQUIRE(
        StreamSync(loop, rt,
                   make_doc_req("ant/claude-sonnet-4-6", ThinkingLevel::kHigh))
            .has_value());
    {
      const auto doc = pike::json::ParseDoc(captured_body);
      REQUIRE(doc.has_value());
      const auto root = doc->Root();
      CHECK(root.Find("thinking").GetString("type") == "adaptive");
      const auto oc = root.Find("output_config");
      REQUIRE(oc.IsObject());
      CHECK(oc.GetString("effort") == "high");
      const auto fmt = oc.Find("format");
      REQUIRE(fmt.IsObject());
      CHECK(fmt.GetString("type") == "json_schema");
      CHECK(fmt.Find("schema").GetString("type") == "object");

      const auto content = root.Find("messages").At(0).Find("content");
      REQUIRE(content.IsArray());
      REQUIRE(content.Size() == 2U);
      const auto dblk = content.At(1);
      CHECK(dblk.GetString("type") == "document");
      CHECK(dblk.GetString("title") == "spec.pdf");
      CHECK(dblk.Find("source").GetString("type") == "base64");
      CHECK(dblk.Find("source").GetString("media_type") == "application/pdf");
      CHECK(dblk.Find("source").GetString("data") == "JVBERi0xLjc=");
    }

    // 2. OpenAI Responses: `input_file` + `text.format`.
    q.push_back(sse::SseResponse(
        {"event: response.completed\ndata: "
         R"({"type":"response.completed","response":{"id":"r1","usage":{"input_tokens":10,"output_tokens":5}}})"
         "\n\n"}));
    REQUIRE(StreamSync(loop, rt, make_doc_req("oai/gpt-5")).has_value());
    {
      const auto doc = pike::json::ParseDoc(captured_body);
      REQUIRE(doc.has_value());
      const auto root = doc->Root();
      const auto fmt = root.Find("text").Find("format");
      REQUIRE(fmt.IsObject());
      CHECK(fmt.GetString("type") == "json_schema");
      CHECK(fmt.GetString("name") == "review_summary");
      CHECK(fmt.GetBool("strict") == true);
      CHECK(fmt.Find("schema").GetString("type") == "object");

      const auto content = root.Find("input").At(0).Find("content");
      REQUIRE(content.IsArray());
      REQUIRE(content.Size() == 2U);
      const auto fblk = content.At(1);
      CHECK(fblk.GetString("type") == "input_file");
      CHECK(fblk.GetString("filename") == "spec.pdf");
      CHECK(fblk.GetString("file_data") ==
            "data:application/pdf;base64,JVBERi0xLjc=");
    }

    // 3. Gemini: `inlineData` + `generationConfig.responseMimeType` /
    //    `responseJsonSchema`.
    q.push_back(sse::SseResponse(
        {"data: "
         R"({"candidates":[{"content":{"parts":[{"text":"{\"summary\":\"ok\"}"}]},"finishReason":"STOP"}]})"
         "\n\n"}));
    REQUIRE(
        StreamSync(loop, rt, make_doc_req("gem/gemini-2.5-pro")).has_value());
    {
      const auto doc = pike::json::ParseDoc(captured_body);
      REQUIRE(doc.has_value());
      const auto root = doc->Root();
      const auto gc = root.Find("generationConfig");
      REQUIRE(gc.IsObject());
      CHECK(gc.GetString("responseMimeType") == "application/json");
      CHECK(gc.Find("responseJsonSchema").GetString("type") == "object");

      const auto parts = root.Find("contents").At(0).Find("parts");
      REQUIRE(parts.IsArray());
      REQUIRE(parts.Size() == 2U);
      const auto inline_data = parts.At(1).Find("inlineData");
      REQUIRE(inline_data.IsObject());
      CHECK(inline_data.GetString("mimeType") == "application/pdf");
      CHECK(inline_data.GetString("data") == "JVBERi0xLjc=");
    }

    // 4. OpenAI Chat Completions: graceful text downgrade for DocumentBlock +
    //    `response_format.json_schema`.
    q.push_back(sse::SseResponse(
        {"data: "
         R"({"choices":[{"delta":{"content":"{\"summary\":\"ok\"}"},"finish_reason":"stop"}]})"
         "\n\ndata: [DONE]\n\n"}));
    REQUIRE(StreamSync(loop, rt, make_doc_req("gw/my-model")).has_value());
    {
      const auto doc = pike::json::ParseDoc(captured_body);
      REQUIRE(doc.has_value());
      const auto root = doc->Root();
      const auto rf = root.Find("response_format");
      REQUIRE(rf.IsObject());
      CHECK(rf.GetString("type") == "json_schema");
      const auto js = rf.Find("json_schema");
      REQUIRE(js.IsObject());
      CHECK(js.GetString("name") == "review_summary");
      CHECK(js.GetBool("strict") == true);
      CHECK(js.Find("schema").GetString("type") == "object");

      const auto content = root.Find("messages").At(0).Find("content");
      REQUIRE(content.IsArray());
      REQUIRE(content.Size() == 2U);
      CHECK(content.At(1).GetString("type") == "text");
      CHECK(content.At(1).GetString("text") ==
            "[PDF attachment: spec.pdf (not natively supported on chat "
            "completions)]");
    }
  }

  SUBCASE(
      "OAuth Bearer headers, automatic pre-expiry refresh persistence, and "
      "$VAR/!cmd secret resolution") {
    pike::EventLoop loop;
    auto http = pike::HttpClient::CreateUntraced(loop);

    int refresh_hits = 0;
    std::string refresh_req_body;
    pike::testing::RecordedHttpRequest last_infer_req;
    pike::testing::LoopbackHttpServer srv{
        loop, [&](std::string_view raw) -> pike::testing::HttpResponseScript {
          const auto parsed = pike::testing::ParseRecordedRequest(raw);
          if (parsed.target == "/oauth/token") {
            ++refresh_hits;
            refresh_req_body = parsed.body;
            return sse::JsonResponse(
                R"({"access_token":"sk-ant-oat-fresh-2","refresh_token":"rt-rotated-2","expires_in":3600})");
          }
          last_infer_req = parsed;
          return sse::SseResponse(
              {"event: message_start\ndata: "
               R"({"type":"message_start","message":{"model":"claude-sonnet-4","usage":{"input_tokens":5,"output_tokens":1}}})"
               "\n\nevent: content_block_delta\ndata: "
               R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"ok"}})"
               "\n\nevent: message_delta\ndata: "
               R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})"
               "\n\nevent: message_stop\ndata: "
               "{\"type\":\"message_stop\"}\n\n"});
        }};
    REQUIRE(srv.ok());

    // 1. Stored OAuth credential on disk makes provider ready, auto-refreshes
    //    within 300s of expiry, persists rotated token under flock, and sends
    //    Anthropic `Authorization: Bearer` (not `x-api-key`) + OAuth beta.
    TempDir tmp;
    const std::string cdir = tmp.Path() + "/cfg";
    const std::string ddir = tmp.Path() + "/data";
    const std::string sdir = tmp.Path() + "/state";
    WriteFileWithParents(
        cdir + "/config.json",
        R"({"providers":{"anthropic":{"protocol":"anthropic_messages","base_url":")" +
            srv.BaseUrl() + R"("}}})");

    const std::int64_t now_sec =
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    const pike::config::ProviderCredentialStore cred_store{ddir};
    REQUIRE(cred_store
                .SetOAuth("anthropic",
                          {.auth_type = "oauth",
                           .access_token = "sk-ant-oat-expiring-1",
                           .refresh_token = "rt-initial-1",
                           .expires_at_unix_sec = now_sec + 60,
                           .token_endpoint = srv.BaseUrl() + "/oauth/token",
                           .client_id = "ant-client",
                           .scope = "user:inference",
                           .is_subscription = true})
                .has_value());

    ScopedEnv clear_ant{"ANTHROPIC_API_KEY"};
    auto opened = ModelRuntime::Open(http, {.cwd = tmp.Path(),
                                            .config_dir = cdir,
                                            .data_dir = ddir,
                                            .state_dir = sdir,
                                            .project_trusted = false});
    REQUIRE(opened.has_value());
    const auto pst = opened->Catalog().FindProvider("anthropic");
    REQUIRE(pst.has_value());
    CHECK(pst->ready);
    CHECK(pst->has_stored_key);
    CHECK(pst->auth_source == ProviderAuthSource::kStored);

    InferenceRequest req{.model = "anthropic/claude-sonnet-4",
                         .messages = {User("hello")}};
    REQUIRE(StreamSync(loop, *opened, req).has_value());
    CHECK(refresh_hits == 1);
    CheckHas(refresh_req_body, "rt-initial-1");
    CheckHas(refresh_req_body, "refresh_token");
    CHECK(last_infer_req.Header("Authorization") ==
          "Bearer sk-ant-oat-fresh-2");
    CHECK(last_infer_req.Header("x-api-key").empty());
    CheckHas(last_infer_req.Header("anthropic-beta"), "oauth-2025-04-20");
    CheckHas(last_infer_req.Header("anthropic-beta"), "claude-code-20250219");
    CHECK(last_infer_req.Header("x-app") == "cli");

    // Verify rotated token was persisted back to disk.
    const auto persisted = cred_store.Get("anthropic");
    REQUIRE(persisted.has_value());
    REQUIRE(persisted->has_value());
    CHECK((*persisted)->access_token == "sk-ant-oat-fresh-2");
    CHECK((*persisted)->refresh_token == "rt-rotated-2");
    CHECK((*persisted)->expires_at_unix_sec >= now_sec + 3000);

    // Second request reuses fresh token without refreshing again.
    REQUIRE(StreamSync(loop, *opened, req).has_value());
    CHECK(refresh_hits == 1);
    CHECK(last_infer_req.Header("Authorization") ==
          "Bearer sk-ant-oat-fresh-2");

    // 2. Direct `sk-ant-oat...` token via `$VAR` and `!command` extra_headers
    //    resolves dynamically before request transmission.
    pike::config::ClearConfigValueCache();
    ScopedEnv env_tok{"PIKE_TEST_ANT_OAT", "sk-ant-oat-from-env"};
    RuntimeConfig cfg{};
    cfg.providers["ant_tpl"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kAnthropicMessages,
        .base_url = srv.BaseUrl(),
        .api_key = "$PIKE_TEST_ANT_OAT",
        .extra_headers = {{"x-cmd-hdr", "!printf 'cmd-header-val'"}},
    };
    ModelRuntime tpl_rt = ModelRuntime::FromConfig(http, std::move(cfg));
    REQUIRE(StreamSync(
                loop, tpl_rt,
                {.model = "ant_tpl/claude-sonnet-4", .messages = {User("hi")}})
                .has_value());
    CHECK(last_infer_req.Header("Authorization") ==
          "Bearer sk-ant-oat-from-env");
    CHECK(last_infer_req.Header("x-api-key").empty());
    CHECK(last_infer_req.Header("x-cmd-hdr") == "cmd-header-val");
  }
}
