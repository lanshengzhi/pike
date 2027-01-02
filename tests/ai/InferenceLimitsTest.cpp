#include "TestDsl.hpp"

#include "pike/config/Diagnostics.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/Settings.hpp"
#include "pike/ai/internal/ModelRuntimeTimerHooks.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/internal/HttpClientTimerHooks.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using namespace pike::testing;

using Ms = std::chrono::milliseconds;
namespace cfgns = pike::config;

ProviderRouteConfig RouteFor(ProviderProtocol proto, const std::string& url,
                             std::string key) {
  return {.protocol = proto, .base_url = url, .api_key = std::move(key)};
}

void PumpFor(EventLoop& loop, Ms duration) {
  (void)PumpUntil(loop, [] { return false; }, duration);
}

// Monotonic timer queue driven by an injected clock. Deadlines fire in
// (deadline, schedule order) sequence; re-armed timers use the virtual fire
// time of the callback that schedules them.
class FakeClock {
 public:
  struct Entry {
    Ms at{};
    std::uint64_t seq{};
    EventLoop::TimerCallback cb{};
  };

  TimerHooks Hooks() {
    return {
        .schedule = [this](Ms delay, EventLoop::TimerCallback cb) -> OpId {
          const OpId id = next_id_++;
          timers_.emplace(id, Entry{now_ + delay, next_seq_++, std::move(cb)});
          return id;
        },
        .cancel = [this](OpId id) { timers_.erase(id); },
    };
  }

  void Advance(Ms delta) {
    const Ms target = now_ + delta;
    std::size_t fired = 0;
    while (true) {
      OpId best = 0;
      for (const auto& [id, entry] : timers_) {
        if (entry.at > target) continue;
        if (best == 0 || entry.at < timers_.at(best).at ||
            (entry.at == timers_.at(best).at &&
             entry.seq < timers_.at(best).seq)) {
          best = id;
        }
      }
      if (best == 0) break;
      auto it = timers_.find(best);
      now_ = it->second.at;
      auto cb = std::move(it->second.cb);
      timers_.erase(it);
      if (cb) cb();
      ++fired;
      if (fired > 10000U) FAIL("fake clock timer loop did not converge");
    }
    now_ = target;
  }

  [[nodiscard]] std::size_t PendingCount() const noexcept {
    return timers_.size();
  }

 private:
  Ms now_{0};
  std::uint64_t next_id_{1};
  std::uint64_t next_seq_{0};
  std::map<OpId, Entry> timers_{};
};

struct StreamRun {
  std::shared_ptr<std::string> text{std::make_shared<std::string>()};
  std::shared_ptr<std::optional<Status>> outcome{
      std::make_shared<std::optional<Status>>()};
  AsyncOp op{};

  [[nodiscard]] bool Settled() const { return outcome->has_value(); }
  [[nodiscard]] bool Succeeded() const {
    return outcome->has_value() && (*outcome)->has_value();
  }
  [[nodiscard]] ErrorCode FailureCode() const {
    if (!Settled() || (*outcome)->has_value()) return ErrorCode::kUnknown;
    return (*outcome)->error().code;
  }
  [[nodiscard]] bool PartialOutput() const {
    return Settled() && !(*outcome)->has_value() &&
           (*outcome)->error().partial_output_emitted;
  }
  [[nodiscard]] std::string FailureMessage() const {
    if (!Settled()) return "stream has not settled";
    if ((*outcome)->has_value()) return "stream succeeded";
    return std::string{ErrorCodeName((*outcome)->error().code)} + ": " +
           (*outcome)->error().message;
  }
};

struct FakeStreamFixture {
  IsolatedProviderEnv isolated{};
  EventLoop loop{};
  HttpClient http{HttpClient::CreateUntraced(loop)};
  std::size_t requests{0};
  LoopbackHttpServer srv{loop, [this](std::string_view) -> HttpResponseScript {
                           const std::size_t n = ++requests;
                           return HttpResponseScript{
                               .hang = true,
                               .stream_tag = "conn-" + std::to_string(n)};
                         }};
  FakeClock clock{};

  [[nodiscard]] bool ok() const { return srv.ok(); }

  RuntimeConfig MakeCfg() {
    const std::string url = srv.BaseUrl();
    RuntimeConfig cfg{};
    cfg.providers["gw"] =
        RouteFor(ProviderProtocol::kOpenAiChatCompletions, url, "k-gw");
    cfg.providers["ant"] =
        RouteFor(ProviderProtocol::kAnthropicMessages, url, "sk-ant");
    cfg.providers["resp"] =
        RouteFor(ProviderProtocol::kOpenAiResponses, url, "k-resp");
    cfg.providers["gem"] =
        RouteFor(ProviderProtocol::kGeminiGenerateContent, url, "k-gem");
    return cfg;
  }

  ModelRuntime MakeRt(RuntimeConfig cfg) {
    SetHttpClientTimerHooksForTests(http, clock.Hooks());
    ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(cfg));
    SetModelRuntimeTimerHooksForTests(rt, clock.Hooks());
    return rt;
  }

  static std::string Tag(std::size_t n = 1) {
    return "conn-" + std::to_string(n);
  }

  bool SendHead(std::string_view tag) {
    return srv.SendRaw(tag,
                       "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                       "Connection: close\r\n\r\n",
                       false);
  }

  void Pump(Ms d = Ms{8}) { PumpFor(loop, d); }

  void Advance(Ms d) {
    clock.Advance(d);
    Pump();
  }

  void Start(ModelRuntime& rt, std::string model, StreamRun& run) {
    auto text = run.text;
    auto outcome = run.outcome;
    run.op = StartTask(
        loop,
        rt.Inference().Stream(
            {.model = std::move(model),
             .messages = {{.role = MessageRole::kUser, .content = "hi"}}},
            [text](const StreamEvent& ev) {
              if (const auto* d = std::get_if<TextDelta>(&ev)) {
                text->append(d->text);
              }
            }),
        [outcome](Status st) { *outcome = std::move(st); });
  }
};

bool HasWarningFor(std::span<const cfgns::ResourceDiagnostic> diags,
                   std::string_view needle) {
  for (const auto& d : diags) {
    if (d.severity == cfgns::DiagnosticSeverity::kWarning &&
        d.message.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

ModelRuntime OpenRtOrFail(HttpClient& http, const OpenOptions& o) {
  auto opened = ModelRuntime::Open(http, o);
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

void CheckHeartbeatScenario(ProviderProtocol proto, std::string_view provider,
                            std::string key, std::string_view model,
                            std::string_view heartbeat,
                            std::string_view final_frames,
                            std::string_view expected_text) {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::size_t requests = 0;
  LoopbackHttpServer srv{
      loop, [&](std::string_view) -> HttpResponseScript {
        ++requests;
        return {.headers = {{"Content-Type", "text/event-stream"}},
                .keep_open_after_chunks = true,
                .stream_tag = "hb"};
      }};
  REQUIRE(srv.ok());

  RuntimeConfig cfg{};
  cfg.providers[std::string{provider}] =
      RouteFor(proto, srv.BaseUrl(), std::move(key));
  cfg.idle_timeout = Ms{120};
  ModelRuntime rt = ModelRuntime::FromConfig(http, cfg);

  StreamEventCollector col;
  std::optional<Status> outcome;
  auto op = StartTask(
      loop,
      rt.Inference().Stream(
          {.model = std::string{model},
           .messages = {{.role = MessageRole::kUser, .content = "hi"}}},
          col.Callback()),
      [&](Status st) { outcome = std::move(st); });

  REQUIRE(PumpUntil(loop, [&] { return requests == 1; }));
  for (int i = 0; i < 8 && !outcome.has_value(); ++i) {
    (void)srv.PushToStream("hb", std::string{heartbeat}, false);
    PumpFor(loop, Ms{45});
  }
  const std::string early_error =
      outcome.has_value() && !outcome->has_value()
          ? std::string{ErrorCodeName(outcome->error().code)} + ": " +
                outcome->error().message
          : std::string{};
  CAPTURE(early_error);
  REQUIRE_FALSE(outcome.has_value());
  REQUIRE(srv.PushToStream("hb", std::string{final_frames}, true));
  REQUIRE(PumpUntil(loop, [&] { return outcome.has_value(); }));
  if (!outcome->has_value()) {
    FAIL("stream failed: ", outcome->error().message);
  }
  CHECK(col.text == expected_text);
  CHECK(http.InFlightCount() == 0U);
  op.Cancel();
}
}  // namespace

TEST_CASE("Inference stream treats valid heartbeats as activity") {
  IsolatedProviderEnv env;
  SUBCASE("complete SSE comments keep a thinking Chat model alive") {
    CheckHeartbeatScenario(
        ProviderProtocol::kOpenAiChatCompletions, "gw", "k", "gw/m",
        ": keepalive\n\n",
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"awake\"}}]}\n\n"
        "data: "
        "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}"
        "\n\n",
        "awake");
  }

  SUBCASE("Anthropic ping events keep a thinking model alive") {
    CheckHeartbeatScenario(
        ProviderProtocol::kAnthropicMessages, "ant", "sk-ant", "ant/m",
        "event: ping\ndata: {\"type\":\"ping\"}\n\n",
        "event: content_block_start\ndata: "
        "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{"
        "\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\","
        "\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"awake\"}}"
        "\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{"
        "\"stop_reason\":\"end_turn\"}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
        "awake");
  }
}

TEST_CASE("Inference stream ends after 120 s of complete silence by default") {
  FakeStreamFixture f;
  REQUIRE(f.ok());
  ModelRuntime rt = f.MakeRt(f.MakeCfg());

  SUBCASE("silence before origin headers ends on injected clock") {
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    f.Pump();

    f.Advance(Ms{119'000});
    CHECK_FALSE(run.Settled());
    f.Advance(Ms{1'001});

    INFO("outcome: ", run.FailureMessage());
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
    CHECK_FALSE(run.PartialOutput());
    CHECK(run.text->empty());
    CHECK(f.http.InFlightCount() == 0U);
    CHECK(f.clock.PendingCount() == 0U);
  }

  SUBCASE("silence after origin headers ends at 120 s") {
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    f.Pump();

    f.Advance(Ms{119'999});
    CHECK_FALSE(run.Settled());
    f.Advance(Ms{2});

    INFO("outcome: ", run.FailureMessage());
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
    CHECK(f.http.InFlightCount() == 0U);
    CHECK(f.clock.PendingCount() == 0U);
  }
}

TEST_CASE("Inference stream renews idle only on eligible protocol activity") {
  FakeStreamFixture f;
  REQUIRE(f.ok());
  RuntimeConfig base_cfg = f.MakeCfg();
  base_cfg.idle_timeout = Ms{120'000};

  SUBCASE("delayed origin headers reset valid-activity idle") {
    ModelRuntime rt = f.MakeRt(base_cfg);
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    f.Pump();

    f.Advance(Ms{60'000});
    REQUIRE_FALSE(run.Settled());
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    f.Pump();

    f.Advance(Ms{119'000});
    CHECK_FALSE(run.Settled());
    f.Advance(Ms{1'001});
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
  }

  SUBCASE(
      "valid progress events without StreamEvent emission count as activity") {
    RuntimeConfig long_transfer = base_cfg;
    long_transfer.total_timeout = Ms{600'000};
    ModelRuntime rt = f.MakeRt(long_transfer);
    StreamRun run;
    f.Start(rt, "ant/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    f.Pump();

    for (int i = 0; i < 4; ++i) {
      CAPTURE(i);
      f.Advance(Ms{100'000});
      INFO("progress outcome: ", run.FailureMessage());
      REQUIRE_FALSE(run.Settled());
      REQUIRE(f.srv.SendRaw(
          FakeStreamFixture::Tag(1),
          "event: message_start\ndata: {\"type\":\"message_start\",\"message\":"
          "{\"id\":\"m1\",\"model\":\"claude\",\"usage\":{\"input_tokens\":5}}}"
          "\n\n",
          false));
      f.Pump();
    }
    f.Advance(Ms{121'000});
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
  }

  SUBCASE("partial data lines and partial comments do not sustain liveness") {
    ModelRuntime rt = f.MakeRt(base_cfg);
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    f.Pump();

    for (int i = 0; i < 5; ++i) {
      f.Advance(Ms{20'000});
      REQUIRE_FALSE(run.Settled());
      REQUIRE(f.srv.SendRaw(FakeStreamFixture::Tag(1),
                            "data: {\"choices\":[{\"delta\":{\"content\":\"ab",
                            false));
      REQUIRE(
          f.srv.SendRaw(FakeStreamFixture::Tag(1), ": partial-keeps", false));
      f.Pump();
    }
    f.Advance(Ms{19'999});
    CHECK_FALSE(run.Settled());
    f.Advance(Ms{2});
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
  }

  SUBCASE("interim 100 Continue headers do not reset valid-activity idle") {
    ModelRuntime rt = f.MakeRt(base_cfg);
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    f.Pump();

    f.Advance(Ms{100'000});
    REQUIRE(f.srv.SendRaw(FakeStreamFixture::Tag(1),
                          "HTTP/1.1 100 Continue\r\n\r\n", false));
    f.Pump();
    f.Advance(Ms{21'000});
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
  }

  SUBCASE(
      "malformed business events fail with parse error, not masked by "
      "timeout") {
    ModelRuntime rt = f.MakeRt(base_cfg);
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    f.Pump();

    f.Advance(Ms{5'000});
    REQUIRE(f.srv.SendRaw(FakeStreamFixture::Tag(1), "data: {not-json}\n\n",
                          false));
    f.Pump();
    for (int i = 0; i < 6 && !run.Settled(); ++i) {
      f.Advance(Ms{25'000});
      if (run.Settled()) break;
      (void)f.srv.SendRaw(FakeStreamFixture::Tag(1), ": hb\n\n", false);
      f.Pump();
    }
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kParseError);
  }
}

TEST_CASE("Inference stream ends after 300 s per transfer despite activity") {
  FakeStreamFixture f;
  REQUIRE(f.ok());
  ModelRuntime rt = f.MakeRt(f.MakeCfg());

  SUBCASE(
      "steady content and heartbeats cannot extend the 300 s transfer limit") {
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    f.Pump();

    for (int step = 0; step < 9; ++step) {
      CAPTURE(step);
      f.Advance(Ms{30'000});
      REQUIRE(f.srv.SendRaw(
          FakeStreamFixture::Tag(1),
          "data: "
          "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"x\"}}]}\n\n"
          ": hb\n\n",
          false));
      f.Pump();
      REQUIRE_FALSE(run.Settled());
    }
    CHECK(*run.text == std::string(9, 'x'));

    f.Advance(Ms{29'000});
    CHECK_FALSE(run.Settled());
    f.Advance(Ms{1'001});

    INFO("outcome: ", run.FailureMessage());
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
    CHECK(run.PartialOutput());
    CHECK(f.http.InFlightCount() == 0U);
    CHECK(f.clock.PendingCount() == 0U);
  }
}

TEST_CASE("Inference stream applies a nonrenewable 5 s semantic tail") {
  struct ProtoCase {
    const char* name;
    const char* model;
    std::string terminal;
    std::string tail_allowed;
  };

  FakeStreamFixture f;
  REQUIRE(f.ok());
  RuntimeConfig cfg = f.MakeCfg();
  ModelRuntime rt = f.MakeRt(cfg);

  SUBCASE("first provisional terminal bounds open HTTP body to 5 s") {
    const ProtoCase cases[] = {
        {"chat", "gw/m",
         "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hi\"},"
         "\"finish_reason\":\"stop\"}]}\n\n",
         "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1,"
         "\"completion_tokens\":2,\"total_tokens\":3}}\n\n"
         "data: [DONE]\n\n: tail-heartbeat\n\n"},
        {"anthropic", "ant/m",
         "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
         "event: ping\ndata: {\"type\":\"ping\"}\n\n: tail-comment\n\n"},
        {"responses", "resp/m",
         "data: {\"type\":\"response.completed\",\"response\":{}}\n\n",
         "data: [DONE]\n\n: tail-comment\n\n"},
        {"gemini", "gem/m",
         "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"hi\"}]},"
         "\"finishReason\":\"STOP\"}]}\n\n",
         "data: [DONE]\n\n: tail-comment\n\n"},
    };
    for (std::size_t i = 0; i < std::size(cases); ++i) {
      const auto& tc = cases[i];
      CAPTURE(std::string_view{tc.name});
      const std::string tag = FakeStreamFixture::Tag(i + 1);
      StreamRun run;
      f.Start(rt, tc.model, run);
      REQUIRE(PumpUntil(f.loop, [&] { return f.requests == i + 1; }));
      REQUIRE(f.SendHead(tag));
      REQUIRE(f.srv.SendRaw(tag, tc.terminal, false));
      f.Pump();
      CHECK_FALSE(run.Settled());

      f.Advance(Ms{2'000});
      REQUIRE(f.srv.SendRaw(tag, tc.tail_allowed, false));
      f.Pump();
      CHECK_FALSE(run.Settled());

      // Just before the nonrenewable tail deadline from first terminal.
      f.Advance(Ms{2'900});
      CHECK_FALSE(run.Settled());

      // Even heartbeats sent inside the tail cannot extend it.
      REQUIRE(f.srv.SendRaw(tag, ": late-heartbeat\n\n", false));
      f.Pump();
      f.Advance(Ms{150});
      INFO("tail outcome: ", run.FailureMessage());
      CHECK(run.Settled());
      CHECK(run.FailureCode() == ErrorCode::kTimeout);
      CHECK(run.PartialOutput());
      CHECK(f.http.InFlightCount() == 0U);
      CHECK(f.clock.PendingCount() == 0U);
    }
  }

  SUBCASE(
      "normal HTTP body completion within 5 s succeeds and cancels timers") {
    const ProtoCase cases[] = {
        {"chat", "gw/m",
         "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},"
         "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n",
         ""},
        {"anthropic", "ant/m",
         "event: content_block_delta\ndata: {\"type\":\"content_block_delta\","
         "\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
         "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{"
         "\"stop_reason\":\"end_turn\"}}\n\n"
         "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
         ""},
        {"responses", "resp/m",
         "data: {\"type\":\"response.completed\",\"response\":{}}\n\n"
         "data: [DONE]\n\n",
         ""},
        {"gemini", "gem/m",
         "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"ok\"}]},"
         "\"finishReason\":\"STOP\"}]}\n\n",
         ""},
    };
    for (std::size_t i = 0; i < std::size(cases); ++i) {
      const auto& tc = cases[i];
      CAPTURE(std::string_view{tc.name});
      const std::string tag = FakeStreamFixture::Tag(i + 1);
      StreamRun run;
      f.Start(rt, tc.model, run);
      REQUIRE(PumpUntil(f.loop, [&] { return f.requests == i + 1; }));
      REQUIRE(f.SendHead(tag));
      REQUIRE(f.srv.SendRaw(tag, tc.terminal, false));
      f.Pump();
      f.Advance(Ms{500});
      REQUIRE(f.srv.SendRaw(tag, "", true));
      REQUIRE(PumpUntil(f.loop, [&] { return run.Settled(); }));
      INFO("outcome: ", run.FailureMessage());
      CHECK(run.Succeeded());
      if (std::string_view{tc.name} != "responses") {
        CHECK(*run.text == "ok");
      }
      CHECK(f.http.InFlightCount() == 0U);
      CHECK(f.clock.PendingCount() == 0U);

      f.clock.Advance(Ms{600'000});
      f.Pump();
      CHECK(run.Succeeded());
    }
  }

  SUBCASE("conflicting terminal evidence after first terminal fails") {
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    REQUIRE(f.srv.SendRaw(FakeStreamFixture::Tag(1),
                          "data: "
                          "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
                          "reason\":\"stop\"}]}\n\n",
                          false));
    f.Pump();
    CHECK_FALSE(run.Settled());

    f.Advance(Ms{1'000});
    REQUIRE(f.srv.SendRaw(FakeStreamFixture::Tag(1),
                          "data: "
                          "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
                          "reason\":\"length\"}]}\n\n",
                          false));
    f.Pump();
    f.Advance(Ms{4'200});

    INFO("conflict outcome: ", run.FailureMessage());
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kProtocolError);
    CHECK(f.http.InFlightCount() == 0U);
    CHECK(f.clock.PendingCount() == 0U);
  }

  SUBCASE("subsequent error event after terminal is reported") {
    StreamRun run;
    f.Start(rt, "ant/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    REQUIRE(f.srv.SendRaw(
        FakeStreamFixture::Tag(1),
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n", false));
    f.Pump();

    f.Advance(Ms{1'000});
    REQUIRE(f.srv.SendRaw(
        FakeStreamFixture::Tag(1),
        "event: error\ndata: "
        "{\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
        "\"message\":\"Overloaded after terminal\"}}\n\n",
        false));
    f.Pump();
    f.Advance(Ms{4'200});

    INFO("error outcome: ", run.FailureMessage());
    REQUIRE(run.Settled());
    CHECK_FALSE(run.Succeeded());
    CHECK(run.FailureCode() == ErrorCode::kRateLimited);
    CHECK(run.FailureMessage().contains("overloaded_error"));
    CHECK_FALSE(run.FailureMessage().contains("Overloaded after terminal"));
  }

  SUBCASE("heartbeats during tail cannot extend it past a shorter idle limit") {
    RuntimeConfig short_idle = f.MakeCfg();
    short_idle.idle_timeout = Ms{1'000};
    ModelRuntime short_rt = f.MakeRt(short_idle);
    StreamRun run;
    f.Start(short_rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    REQUIRE(f.srv.SendRaw(FakeStreamFixture::Tag(1),
                          "data: "
                          "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
                          "reason\":\"stop\"}]}\n\n",
                          false));
    f.Pump();

    // Heartbeats keep the 1 s idle guard from firing, yet tail still fires at 5
    // s.
    for (int i = 0; i < 9; ++i) {
      CAPTURE(i);
      f.Advance(Ms{500});
      REQUIRE(f.srv.SendRaw(FakeStreamFixture::Tag(1), ": hb\n\n", false));
      f.Pump();
      CHECK_FALSE(run.Settled());
    }
    f.Advance(Ms{600});
    CHECK(run.Settled());
    CHECK(run.FailureCode() == ErrorCode::kTimeout);
  }
}

TEST_CASE(
    "Gateway timeout settings accept only positive integer milliseconds") {
  TempDir dir("pike-gw-settings-XXXXXX");
  REQUIRE_FALSE(dir.Path().empty());
  const std::string cdir = dir.Path() + "/cfg";
  const std::string cwd = dir.Path() + "/work";
  const std::string ucfg = cdir + "/config.json";
  const std::string pcfg = cwd + "/.pike/config.json";

  SUBCASE("valid gateway values map to inference idle and transfer timeouts") {
    WriteFileWithParents(
        ucfg,
        R"({"gateway":{"idle_timeout_ms":45000,"request_timeout_ms":600000}})");
    const auto user_only = cfgns::LoadSettings(cwd, cdir, false);
    CHECK(user_only.diagnostics.empty());
    const RuntimeConfig uc = RuntimeConfigFromSettings(user_only.merged, {});
    CHECK(uc.idle_timeout == Ms{45'000});
    CHECK(uc.total_timeout == Ms{600'000});

    WriteFileWithParents(pcfg, R"({"gateway":{"request_timeout_ms":90000}})");
    const auto merged = cfgns::LoadSettings(cwd, cdir, true);
    CHECK(merged.diagnostics.empty());
    const RuntimeConfig mc = RuntimeConfigFromSettings(merged.merged, {});
    CHECK(mc.idle_timeout == Ms{45'000});
    CHECK(mc.total_timeout == Ms{90'000});
  }

  SUBCASE("defaults are 120 s idle and 300 s request without settings") {
    const auto empty = cfgns::LoadSettings(cwd, cdir, false);
    const RuntimeConfig c = RuntimeConfigFromSettings(empty.merged, {});
    CHECK(c.idle_timeout == Ms{120'000});
    CHECK(c.total_timeout == Ms{300'000});
  }

  SUBCASE(
      "zero, negatives, fractions, overflow and disabled markers rejected") {
    const std::vector<std::string> bad_values = {"0",
                                                 "-5",
                                                 "1.5",
                                                 "100.25",
                                                 "\"disabled\"",
                                                 "\"5000\"",
                                                 "true",
                                                 "null",
                                                 "9223372036854775807",
                                                 "18446744073709551615"};
    for (const char* key : {"idle_timeout_ms", "request_timeout_ms"}) {
      for (const std::string& v : bad_values) {
        CAPTURE(std::string{key});
        CAPTURE(v);
        WriteFileWithParents(
            ucfg, std::string{"{\"gateway\":{\""} + key + "\":" + v + "}}");
        const auto loaded = cfgns::LoadSettings(cwd, cdir, false);
        const std::string field_path = std::string{"gateway."} + key;
        CHECK(HasWarningFor(loaded.diagnostics, field_path));
        const RuntimeConfig c = RuntimeConfigFromSettings(loaded.merged, {});
        CHECK(c.idle_timeout == Ms{120'000});
        CHECK(c.total_timeout == Ms{300'000});
      }
    }

    WriteFileWithParents(ucfg, R"({"gateway":{"idle_timeout_ms":5000}})");
    WriteFileWithParents(pcfg, R"({"gateway":{"idle_timeout_ms":0}})");
    const auto proj_bad = cfgns::LoadSettings(cwd, cdir, true);
    CHECK(RuntimeConfigFromSettings(proj_bad.merged, {}).idle_timeout ==
          Ms{5'000});
  }

  SUBCASE(
      "maximum representable integer ms is accepted; one above is rejected") {
    constexpr Ms kMaxSafeMs{std::numeric_limits<std::int64_t>::max() /
                            1'000'000LL};
    WriteFileWithParents(
        ucfg,
        R"({"gateway":{"idle_timeout_ms":9223372036854,"request_timeout_ms":9223372036854}})");
    const auto at_max = cfgns::LoadSettings(cwd, cdir, false);
    CHECK(at_max.diagnostics.empty());
    const RuntimeConfig mc = RuntimeConfigFromSettings(at_max.merged, {});
    CHECK(mc.idle_timeout == kMaxSafeMs);
    CHECK(mc.total_timeout == kMaxSafeMs);

    WriteFileWithParents(
        ucfg,
        R"({"gateway":{"idle_timeout_ms":9223372036855,"request_timeout_ms":9223372036855}})");
    const auto above = cfgns::LoadSettings(cwd, cdir, false);
    CHECK(HasWarningFor(above.diagnostics, "gateway.idle_timeout_ms"));
    CHECK(HasWarningFor(above.diagnostics, "gateway.request_timeout_ms"));
    const RuntimeConfig above_c = RuntimeConfigFromSettings(above.merged, {});
    CHECK(above_c.idle_timeout == Ms{120'000});
    CHECK(above_c.total_timeout == Ms{300'000});
  }

  SUBCASE(
      "removed http_idle_timeout_ms is an unknown key and never configures "
      "idle") {
    WriteFileWithParents(ucfg, R"({"http_idle_timeout_ms":5000})");
    const auto legacy = cfgns::LoadSettings(cwd, cdir, false);
    CHECK(HasWarningFor(legacy.diagnostics, "http_idle_timeout_ms"));
    CHECK(RuntimeConfigFromSettings(legacy.merged, {}).idle_timeout ==
          Ms{120'000});

    WriteFileWithParents(
        ucfg,
        R"({"http_idle_timeout_ms":"disabled","gateway":{"idle_timeout_ms":8000}})");
    const auto both = cfgns::LoadSettings(cwd, cdir, false);
    CHECK(HasWarningFor(both.diagnostics, "http_idle_timeout_ms"));
    CHECK(RuntimeConfigFromSettings(both.merged, {}).idle_timeout == Ms{8'000});
  }
}

TEST_CASE("Inference timer deadlines saturate without overflow at maximum ms") {
  const Ms max_ms{std::numeric_limits<std::int64_t>::max() / 1'000'000LL};

  SUBCASE("EventLoop and ScopedLoopTimer deadlines do not wrap into the past") {
    EventLoop loop;
    bool fired = false;
    const OpId id = loop.ScheduleTimerAfter(max_ms, [&] { fired = true; });
    REQUIRE(id != 0U);
    ScopedLoopTimer scoped;
    bool scoped_fired = false;
    scoped.ScheduleAfter(loop, max_ms, [&] { scoped_fired = true; });
    REQUIRE(scoped.Active());

    PumpFor(loop, Ms{20});
    CHECK_FALSE(fired);
    CHECK_FALSE(scoped_fired);
    CHECK(loop.CancelTimer(id));
    CHECK(scoped.Cancel());
  }

  SUBCASE(
      "maximum configured idle and transfer timers do not fire immediately") {
    FakeStreamFixture f;
    REQUIRE(f.ok());
    RuntimeConfig cfg = f.MakeCfg();
    cfg.idle_timeout = max_ms;
    cfg.total_timeout = max_ms;
    ModelRuntime rt = f.MakeRt(std::move(cfg));
    StreamRun run;
    f.Start(rt, "gw/m", run);
    REQUIRE(PumpUntil(f.loop, [&] { return f.requests == 1; }));
    REQUIRE(f.SendHead(FakeStreamFixture::Tag(1)));
    f.Pump();

    f.Advance(Ms{86'400'000});  // One full day of silence.
    CHECK_FALSE(run.Settled());
    run.op.Cancel();
    f.Pump();
  }
}

namespace {

std::string OpenConfig(std::string_view gateway_json,
                       const std::string& base_url) {
  return std::string{"{"} +
         (gateway_json.empty()
              ? std::string{}
              : std::string{"\"gateway\":"} + std::string{gateway_json} + ",") +
         "\"providers\":{\"gw\":{\"protocol\":\"openai_chat_completions\","
         "\"base_url\":\"" +
         base_url + "\",\"models\":[{\"id\":\"m\"}]}}}";
}

}  // namespace

TEST_CASE(
    "Opened ModelRuntime applies gateway timeouts on real EventLoop timers") {
  IsolatedConfigEnv env;
  SUBCASE(
      "gateway.idle_timeout_ms bounds real silence and ignores legacy key") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    LoopbackHttpServer srv{
        loop, [](std::string_view) -> HttpResponseScript {
          return {.headers = {{"Content-Type", "text/event-stream"}},
                  .keep_open_after_chunks = true,
                  .stream_tag = "silence"};
        }};
    REQUIRE(srv.ok());
    env.WriteUserConfig(
        std::string{"{\"http_idle_timeout_ms\":20000,"} +
        OpenConfig(R"({"idle_timeout_ms":150,"request_timeout_ms":30000})",
                   srv.BaseUrl() + "/v1")
            .substr(1));

    ModelRuntime rt = OpenRtOrFail(http, env.MakeOpenOptions(true));

    const auto t0 = EventLoop::Now();
    const Status st = RunTaskSync(
        loop,
        rt.Inference().Stream(
            {.model = "gw/m",
             .messages = {{.role = MessageRole::kUser, .content = "hi"}}},
            {}),
        Ms{2'000});
    const auto elapsed = std::chrono::duration_cast<Ms>(EventLoop::Now() - t0);
    CHECK_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kTimeout);
    CHECK(elapsed >= Ms{100});
    CHECK(elapsed < Ms{1'500});
    CHECK(http.InFlightCount() == 0U);
  }

  SUBCASE("gateway.request_timeout_ms bounds real active stream") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    std::size_t requests = 0;
    LoopbackHttpServer srv{
        loop, [&](std::string_view) -> HttpResponseScript {
          ++requests;
          return {.headers = {{"Content-Type", "text/event-stream"}},
                  .keep_open_after_chunks = true,
                  .stream_tag = "long"};
        }};
    REQUIRE(srv.ok());
    env.WriteUserConfig(
        OpenConfig(R"({"idle_timeout_ms":5000,"request_timeout_ms":250})",
                   srv.BaseUrl() + "/v1"));
    ModelRuntime rt = OpenRtOrFail(http, env.MakeOpenOptions(true));

    StreamEventCollector col;
    std::optional<Status> outcome;
    auto op = StartTask(
        loop,
        rt.Inference().Stream(
            {.model = "gw/m",
             .messages = {{.role = MessageRole::kUser, .content = "hi"}}},
            col.Callback()),
        [&](Status st) { outcome = std::move(st); });
    REQUIRE(PumpUntil(loop, [&] { return requests == 1; }));

    const auto t0 = EventLoop::Now();
    for (int i = 0; i < 20 && !outcome.has_value(); ++i) {
      (void)srv.PushToStream(
          "long",
          "data: "
          "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"z\"}}]}\n\n",
          false);
      PumpFor(loop, Ms{35});
    }
    REQUIRE(outcome.has_value());
    const auto elapsed = std::chrono::duration_cast<Ms>(EventLoop::Now() - t0);
    CHECK(outcome->has_value() == false);
    CHECK(outcome->error().code == ErrorCode::kTimeout);
    CHECK(col.text.size() >= 1U);
    CHECK(elapsed >= Ms{180});
    CHECK(elapsed < Ms{1'000});
    CHECK(http.InFlightCount() == 0U);
    op.Cancel();
  }
}

TEST_CASE(
    "Model discovery keeps its own timeout limits with gateway settings") {
  IsolatedConfigEnv env;

  SUBCASE("discovery slower than gateway request timeout still succeeds") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    LoopbackHttpServer srv{
        loop, [](std::string_view raw) -> HttpResponseScript {
          if (raw.find("/models") != std::string::npos) {
            return {.headers = {{"Content-Type", "application/json"}},
                    .chunks = {R"({"data":[{"id":"disc-slow"}]})"},
                    .chunk_delays_ms = {250}};
          }
          return {.status = 404};
        }};
    REQUIRE(srv.ok());
    env.WriteUserConfig(
        OpenConfig(R"({"idle_timeout_ms":40,"request_timeout_ms":70})",
                   srv.BaseUrl() + "/v1"));
    auto opened = ModelRuntime::Open(http, env.MakeOpenOptions(false));
    REQUIRE(opened.has_value());
    ModelRuntime& rt = *opened;

    const auto report = RunTaskSync(
        loop, rt.Catalog().Refresh({.provider = "gw", .force_refresh = true}),
        Ms{3'000});
    REQUIRE(report.has_value());
    REQUIRE(report->providers.size() == 1U);
    CHECK(report->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    CHECK(rt.Catalog().ResolveModel("gw/disc-slow").has_value());
  }

  SUBCASE("hanging discovery still stops at its own discovery deadline") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    LoopbackHttpServer srv{loop, [](std::string_view) -> HttpResponseScript {
                             return HttpResponseScript{.hang = true};
                           }};
    REQUIRE(srv.ok());
    env.WriteUserConfig(
        OpenConfig(R"({"idle_timeout_ms":600000,"request_timeout_ms":600000})",
                   srv.BaseUrl() + "/v1"));
    auto opened = ModelRuntime::Open(http, env.MakeOpenOptions(false));
    REQUIRE(opened.has_value());
    ModelRuntime& rt = *opened;

    const auto t0 = EventLoop::Now();
    const auto report =
        RunTaskSync(loop,
                    rt.Catalog().Refresh({.provider = "gw",
                                          .force_refresh = true,
                                          .connect_timeout = Ms{1'000},
                                          .total_timeout = Ms{200}}),
                    Ms{3'000});
    const auto elapsed = std::chrono::duration_cast<Ms>(EventLoop::Now() - t0);
    REQUIRE(report.has_value());
    REQUIRE(report->providers.size() == 1U);
    CHECK(report->providers[0].outcome == ProviderRefreshOutcome::kFailed);
    CHECK(elapsed < Ms{2'000});
  }
}
