#include <doctest/doctest.h>

#include "pike/ai/HttpTransport.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/CurlDriver.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include "LoopbackHttpServer.hpp"

namespace {

using namespace std::chrono_literals;
using pike::HttpHeader;
using pike::HttpRequest;
using pike::OpId;
using pike::ai::HttpTransport;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::OpenAiStreamDecoder;
using pike::ai::SseParser;
using pike::ai::StreamEvent;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

struct EnvGuard {
  explicit EnvGuard(const char* key) : key_(key) {
    const char* v = std::getenv(key_);
    if (v != nullptr) {
      saved_ = v;
      had_ = true;
    }
    unsetenv(key_);
  }
  ~EnvGuard() {
    if (had_) {
      setenv(key_, saved_.c_str(), 1);
    } else {
      unsetenv(key_);
    }
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;
  const char* key_;
  bool had_{false};
  std::string saved_{};
};

pike::Result<std::string> ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError, "open failed: " + path);
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  const bool read_error = std::ferror(f) != 0;
  std::fclose(f);
  if (read_error) {
    return pike::Fail(pike::ErrorCode::kIoError, "read failed: " + path);
  }
  return content;
}

std::string TempTracePath() {
  return "/tmp/pike_http_transport_" + std::to_string(getpid()) + ".sse";
}

std::string TempConcurrentTracePath() {
  return "/tmp/pike_http_transport_concurrent_" + std::to_string(getpid()) +
         ".sse";
}

struct TransferLog {
  bool completed{false};
  OpId completed_op{0};
  pike::HttpTransferResult outcome{};
  std::vector<std::string> chunks{};
};

HttpTransport::Handlers LoggingHandlers(TransferLog& log) {
  return HttpTransport::Handlers{
      .on_body =
          [&log](std::string_view chunk) { log.chunks.emplace_back(chunk); },
      .on_complete =
          [&log](OpId op, const pike::HttpTransferResult& result) {
            log.completed = true;
            log.completed_op = op;
            log.outcome = result;
          },
  };
}

std::string JoinChunks(const std::vector<std::string>& chunks) {
  std::string out;
  for (const std::string& chunk : chunks) {
    out += chunk;
  }
  return out;
}

// Per-request live observation: transfer outcome plus the normalized event
// stream decoded from the wire, for replay comparison.
struct ObservedTransfer {
  TransferLog log{};
  std::vector<StreamEvent> events{};
  OpenAiStreamDecoder decoder{
      [this](const StreamEvent& ev) { events.push_back(ev); }};
  SseParser parser{[this](const SseParser::Event& ev) {
    REQUIRE(decoder.FeedSseEvent(ev).has_value());
  }};
};

}  // namespace

TEST_CASE(
    "HttpTransport: PIKE_TRACE unset records nothing and transfers normally") {
  EnvGuard guard("PIKE_TRACE");
  pike::EventLoop loop;
  auto transport = HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  CHECK(!transport->Tracing());

  LoopbackHttpServer server{loop, [](std::string_view) {
                              HttpResponseScript script;
                              script.chunks = {"untraced-body"};
                              return script;
                            }};
  REQUIRE(server.ok());

  TransferLog log;
  const auto op = transport->Start(
      HttpRequest{.method = "GET", .url = server.BaseUrl() + "/untraced"},
      LoggingHandlers(log));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

  CHECK(log.completed);
  CHECK(log.outcome.ok());
  CHECK(JoinChunks(log.chunks) == "untraced-body");
}

TEST_CASE("HttpTransport: unwritable PIKE_TRACE fails Create with kIoError") {
  EnvGuard guard("PIKE_TRACE");
  setenv("PIKE_TRACE", "/nonexistent-dir/pike/trace.sse", 1);
  pike::EventLoop loop;
  const auto transport = HttpTransport::Create(loop);
  REQUIRE(!transport.has_value());
  CHECK(transport.error().code == pike::ErrorCode::kIoError);
}

TEST_CASE(
    "HttpTransport: a second live transport on the same PIKE_TRACE path fails "
    "Create without truncating the first") {
  EnvGuard trace_guard("PIKE_TRACE");
  const std::string path = TempTracePath() + ".collision";
  std::remove(path.c_str());
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  auto first = HttpTransport::Create(loop);
  REQUIRE(first.has_value());
  CHECK(first->Tracing());

  // Two live transports must not share one trace path: the second Create
  // fails fast instead of truncating the first transport's trace file.
  const auto second = HttpTransport::Create(loop);
  REQUIRE(!second.has_value());
  CHECK(second.error().code == pike::ErrorCode::kAlreadyExists);

  LoopbackHttpServer server{
      loop, [](std::string_view) {
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {"data: first-transport\r\n\r\n"};
        return script;
      }};
  REQUIRE(server.ok());

  TransferLog log;
  const auto op = first->Start(
      HttpRequest{.method = "POST", .url = server.BaseUrl() + "/first"},
      LoggingHandlers(log));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());
  CHECK(log.completed);
  CHECK(log.outcome.ok());

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  CHECK(contents->starts_with(": PIKE_TRACE v1\n"));
  CHECK(contents->find("data: first-transport") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response 200\n") != std::string::npos);
}

TEST_CASE(
    "HttpTransport: trace write failures surface at on_complete instead of "
    "silently truncating") {
  if (::access("/dev/full", W_OK) != 0) {
    return;  // Environment lacks /dev/full; nothing deterministic to assert.
  }
  EnvGuard trace_guard("PIKE_TRACE");
  setenv("PIKE_TRACE", "/dev/full", 1);

  pike::EventLoop loop;
  // /dev/full opens fine (fopen succeeds, the banner write buffers), so
  // Create() succeeds; the failure must surface at the terminal outcome.
  auto transport = HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  CHECK(transport->Tracing());

  std::string request_seen;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        request_seen.assign(request.data(), request.size());
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {"data: payload\r\n\r\n"};
        return script;
      }};
  REQUIRE(server.ok());

  TransferLog log;
  const auto op = transport->Start(
      HttpRequest{.method = "POST", .url = server.BaseUrl() + "/traced"},
      LoggingHandlers(log));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

  // The HTTP transfer itself succeeded -- the server saw the request and
  // the body arrived -- but the trace could not be written, so the
  // terminal outcome must say so instead of leaving a silently truncated
  // fixture behind.
  CHECK(!request_seen.empty());
  CHECK(log.completed);
  CHECK(JoinChunks(log.chunks) == "data: payload\r\n\r\n");
  REQUIRE(!log.outcome.ok());
  CHECK(log.outcome.error.code == pike::ErrorCode::kIoError);
  CHECK(log.outcome.error.message.find("TraceRecorder") != std::string::npos);
  CHECK(log.outcome.error.partial_output_emitted);
}

TEST_CASE("HttpTransport: Start fails fast when the trace cannot be written") {
  if (::access("/dev/full", W_OK) != 0) {
    return;  // Environment lacks /dev/full; nothing deterministic to assert.
  }
  EnvGuard trace_guard("PIKE_TRACE");
  setenv("PIKE_TRACE", "/dev/full", 1);

  pike::EventLoop loop;
  auto transport = HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  // A request body larger than the stdio buffer makes the trace write fail
  // during RecordRequest; Start() must propagate that kIoError instead of
  // running a transfer whose trace is already known to be broken.
  HttpRequest request{.method = "POST",
                      .url = "http://127.0.0.1:9/v1/chat/completions"};
  request.body = std::string(1 << 20, 'x');
  const auto op =
      transport->Start(std::move(request), HttpTransport::Handlers{});
  REQUIRE(!op.has_value());
  CHECK(op.error().code == pike::ErrorCode::kIoError);
  CHECK(op.error().message.find("TraceRecorder") != std::string::npos);
}

TEST_CASE(
    "HttpTransport: PIKE_TRACE set records redacted traffic that replays "
    "through MockAdapter") {
  EnvGuard trace_guard("PIKE_TRACE");
  EnvGuard mock_sse_guard("PIKE_MOCK_SSE");
  EnvGuard mock_err_guard("PIKE_MOCK_ERROR");
  const std::string path = TempTracePath();
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  auto transport = HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  CHECK(transport->Tracing());  // Automatic activation from the environment.

  const std::string payload =
      "data: {\"id\":\"chatcmpl-seam\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\"trace\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-seam\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\" via seam\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: [DONE]\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-seam\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\r\n"
      "\r\n";
  std::string request_seen;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        request_seen.assign(request.data(), request.size());
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"},
                          {"Set-Cookie", "pike-secret-set-cookie; Path=/"}};
        script.chunks = {payload.substr(0, 50), payload.substr(50)};
        script.chunk_delays_ms = {0, 15};
        return script;
      }};
  REQUIRE(server.ok());

  std::vector<StreamEvent> live_events;
  OpenAiStreamDecoder decoder{
      [&live_events](const StreamEvent& ev) { live_events.push_back(ev); }};
  SseParser parser{[&decoder](const SseParser::Event& ev) {
    REQUIRE(decoder.FeedSseEvent(ev).has_value());
  }};

  TransferLog log;
  HttpTransport::Handlers handlers = LoggingHandlers(log);
  handlers.on_body = [&parser, &log](std::string_view chunk) {
    log.chunks.emplace_back(chunk);
    parser.Feed(chunk);
  };
  handlers.on_complete = [&parser, &log](OpId op,
                                         const pike::HttpTransferResult& r) {
    log.completed = true;
    log.completed_op = op;
    log.outcome = r;
    parser.Complete();
  };

  HttpRequest request{.method = "POST",
                      .url = server.BaseUrl() + "/v1/chat/completions"};
  request.headers = {{"Authorization", "Bearer pike-secret-token"},
                     {"Cookie", "pike-secret-cookie"},
                     {"Content-Type", "application/json"}};
  request.body = R"({"model":"mock-model"})";
  const auto op = transport->Start(std::move(request), std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

  // The wire carried the real credential; the trace must not.
  CHECK(request_seen.find("Bearer pike-secret-token") != std::string::npos);
  CHECK(request_seen.find("pike-secret-cookie") != std::string::npos);
  CHECK(log.completed);
  CHECK(log.outcome.ok());
  CHECK(JoinChunks(log.chunks) == payload);
  REQUIRE(!live_events.empty());

  // The transport flushed the trace at the terminal outcome; no manual
  // wiring was involved.
  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  CHECK(contents->find("pike-secret-token") == std::string::npos);
  // Session cookies travel the wire in both directions but must never
  // reach the trace fixture.
  CHECK(contents->find("pike-secret-cookie") == std::string::npos);
  CHECK(contents->find("pike-secret-set-cookie") == std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request-header Cookie: <redacted>\n") !=
        std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header Set-Cookie: "
                       "<redacted>\n") != std::string::npos);
  CHECK(contents->find("<redacted>") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request POST ") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response 200\n") != std::string::npos);
  // Response headers are recorded next to the status line.
  CHECK(contents->find(": PIKE_TRACE response-header Content-Type: "
                       "text/event-stream\n") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header Cache-Control: "
                       "no-cache\n") != std::string::npos);

  // The recorded trace replays through the Mock Adapter and reproduces the
  // exact same normalized event stream offline.
  MockScript script;
  script.sse_replay = *contents;
  MockAdapter adapter{std::move(script)};
  std::vector<StreamEvent> replayed;
  const auto st = adapter.Stream(
      {}, [&replayed](const StreamEvent& ev) { replayed.push_back(ev); });
  REQUIRE(st.has_value());
  REQUIRE(replayed.size() == live_events.size());
  for (std::size_t i = 0; i < replayed.size(); ++i) {
    CAPTURE(i);
    CHECK(replayed[i] == live_events[i]);
  }
}

TEST_CASE(
    "HttpTransport: non-OpenAI provider stream records and replays "
    "provider-neutrally through SseParser") {
  EnvGuard trace_guard("PIKE_TRACE");
  const std::string path = TempTracePath() + ".anthropic";
  std::remove(path.c_str());
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  auto transport = HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  // Anthropic Messages SSE framing (T08's wire shape): named events with
  // provider-specific JSON schemas -- deliberately nothing like OpenAI's
  // `choices` chunks -- plus the provider's own credential header.
  const std::string payload =
      "event: message_start\r\n"
      "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_01\","
      "\"role\":\"assistant\",\"model\":\"claude-mock\"}}\r\n"
      "\r\n"
      "event: content_block_start\r\n"
      "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":"
      "{\"type\":\"text\",\"text\":\"\"}}\r\n"
      "\r\n"
      "event: content_block_delta\r\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
      "{\"type\":\"text_delta\",\"text\":\"Hello\"}}\r\n"
      "\r\n"
      "event: content_block_delta\r\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":"
      "{\"type\":\"text_delta\",\"text\":\" from Anthropic\"}}\r\n"
      "\r\n"
      "event: message_delta\r\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":"
      "\"end_turn\"}}\r\n"
      "\r\n"
      "event: message_stop\r\n"
      "data: {\"type\":\"message_stop\"}\r\n"
      "\r\n";
  std::string request_seen;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        request_seen.assign(request.data(), request.size());
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"},
                          {"Anthropic-Organization-Id", "org-pike-test"}};
        // Awkward chunk boundaries mid-JSON prove byte-safe recording.
        script.chunks = {payload.substr(0, 37), payload.substr(37, 41),
                         payload.substr(78)};
        script.chunk_delays_ms = {0, 15, 15};
        return script;
      }};
  REQUIRE(server.ok());

  std::vector<pike::ai::SseParser::Event> live_events;
  pike::ai::SseParser parser{
      [&live_events](const pike::ai::SseParser::Event& ev) {
        live_events.push_back(ev);
      }};

  TransferLog log;
  HttpTransport::Handlers handlers = LoggingHandlers(log);
  handlers.on_body = [&parser, &log](std::string_view chunk) {
    log.chunks.emplace_back(chunk);
    parser.Feed(chunk);
  };
  handlers.on_complete = [&parser, &log](OpId op,
                                         const pike::HttpTransferResult& r) {
    log.completed = true;
    log.completed_op = op;
    log.outcome = r;
    parser.Complete();
  };

  HttpRequest request{.method = "POST",
                      .url = server.BaseUrl() + "/v1/messages"};
  request.headers = {{"X-Api-Key", "pike-secret-anthropic-key"},
                     {"Anthropic-Version", "2023-06-01"},
                     {"Content-Type", "application/json"}};
  request.body = R"({"model":"claude-mock","max_tokens":64})";
  const auto op = transport->Start(std::move(request), std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

  CHECK(log.completed);
  CHECK(log.outcome.ok());
  CHECK(JoinChunks(log.chunks) == payload);
  REQUIRE(live_events.size() == 6);
  CHECK(live_events[0].name == "message_start");
  CHECK(live_events[5].name == "message_stop");

  // The wire carried the real credential; the trace must not, and the
  // provider's request/response metadata must be recorded.
  CHECK(request_seen.find("pike-secret-anthropic-key") != std::string::npos);
  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  CHECK(contents->find("pike-secret-anthropic-key") == std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request-header X-Api-Key: <redacted>\n") !=
        std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request-header Anthropic-Version: "
                       "2023-06-01\n") != std::string::npos);
  CHECK(
      contents->find(": PIKE_TRACE response-header Anthropic-Organization-Id: "
                     "org-pike-test\n") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request-body | "
                       "{\"model\":\"claude-mock\",\"max_tokens\":64}\n") !=
        std::string::npos);

  // Provider-neutral replay: the trace file feeds a fresh SseParser (one
  // byte at a time) and reproduces the exact same named SSE event stream --
  // recording is byte-verbatim and parsing is provider-agnostic, so any
  // provider's decoder (OpenAI today, Anthropic with T08) can consume it.
  std::vector<pike::ai::SseParser::Event> replayed;
  pike::ai::SseParser replay_parser{
      [&replayed](const pike::ai::SseParser::Event& ev) {
        replayed.push_back(ev);
      }};
  for (const char c : *contents) {
    replay_parser.Feed(std::string_view{&c, 1});
  }
  replay_parser.Complete();
  REQUIRE(replayed.size() == live_events.size());
  for (std::size_t i = 0; i < replayed.size(); ++i) {
    CAPTURE(i);
    CHECK(replayed[i] == live_events[i]);
  }
}

TEST_CASE(
    "HttpTransport: concurrent traced transfers write isolated per-request "
    "files that replay through MockAdapter") {
  EnvGuard trace_guard("PIKE_TRACE");
  EnvGuard mock_sse_guard("PIKE_MOCK_SSE");
  EnvGuard mock_err_guard("PIKE_MOCK_ERROR");
  const std::string path = TempConcurrentTracePath();
  const std::string alpha_path = path;  // Started first  -> <path>
  const std::string beta_path =
      path + ".req1";  // Started second -> <path>.req1
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  auto transport = HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  CHECK(transport->Tracing());

  // OpenAI-shaped SSE payloads with disjoint text so cross-contamination
  // between per-request trace files is detectable after replay.
  const std::string alpha_payload =
      "data: {\"id\":\"chatcmpl-alpha\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\"Alpha-only-content\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-alpha\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\" second\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: [DONE]\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-alpha\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\r\n"
      "\r\n";
  const std::string beta_payload =
      "data: {\"id\":\"chatcmpl-beta\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\"Beta-only-content\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-beta\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\" second\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: [DONE]\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-beta\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\r\n"
      "\r\n";

  int requests_seen = 0;
  int completions_seen = 0;
  bool overlapped = false;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        ++requests_seen;
        if (requests_seen == 2) {
          // Both transfers were started back-to-back before the loop ran, so
          // the second request must arrive while the first response is still
          // streaming: this proves the transfers multiplexed concurrently
          // rather than ran sequentially.
          overlapped = completions_seen == 0;
        }
        const bool is_alpha = request.find("/alpha") != std::string_view::npos;
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        if (is_alpha) {
          script.chunks = {alpha_payload.substr(0, 60),
                           alpha_payload.substr(60)};
          script.chunk_delays_ms = {50, 50};
        } else {
          script.chunks = {beta_payload.substr(0, 60), beta_payload.substr(60)};
          script.chunk_delays_ms = {20, 20};
        }
        return script;
      }};
  REQUIRE(server.ok());

  ObservedTransfer alpha;
  ObservedTransfer beta;

  HttpRequest alpha_request{.method = "POST",
                            .url = server.BaseUrl() + "/alpha"};
  alpha_request.headers = {{"Authorization", "Bearer pike-secret-token"},
                           {"Content-Type", "application/json"}};
  alpha_request.body = R"({"model":"mock-model","request":"alpha"})";
  HttpTransport::Handlers alpha_handlers = LoggingHandlers(alpha.log);
  alpha_handlers.on_body = [&alpha](std::string_view chunk) {
    alpha.log.chunks.emplace_back(chunk);
    alpha.parser.Feed(chunk);
  };
  alpha_handlers.on_complete = [&alpha, &completions_seen](
                                   OpId op, const pike::HttpTransferResult& r) {
    alpha.log.completed = true;
    alpha.log.completed_op = op;
    alpha.log.outcome = r;
    alpha.parser.Complete();
    ++completions_seen;
  };
  const auto alpha_op =
      transport->Start(std::move(alpha_request), std::move(alpha_handlers));
  REQUIRE(alpha_op.has_value());

  HttpRequest beta_request{.method = "POST", .url = server.BaseUrl() + "/beta"};
  beta_request.headers = {{"Authorization", "Bearer pike-secret-token"},
                          {"Content-Type", "application/json"}};
  beta_request.body = R"({"model":"mock-model","request":"beta"})";
  HttpTransport::Handlers beta_handlers = LoggingHandlers(beta.log);
  beta_handlers.on_body = [&beta](std::string_view chunk) {
    beta.log.chunks.emplace_back(chunk);
    beta.parser.Feed(chunk);
  };
  beta_handlers.on_complete = [&beta, &completions_seen](
                                  OpId op, const pike::HttpTransferResult& r) {
    beta.log.completed = true;
    beta.log.completed_op = op;
    beta.log.outcome = r;
    beta.parser.Complete();
    ++completions_seen;
  };
  const auto beta_op =
      transport->Start(std::move(beta_request), std::move(beta_handlers));
  REQUIRE(beta_op.has_value());

  // Beta's delays elapse first, so it finishes before alpha; completion order
  // is the reverse of start order, which must not matter for file naming.
  REQUIRE(loop.RunUntil(*beta_op, pike::EventLoop::Now() + 5s).has_value());
  REQUIRE(loop.RunUntil(*alpha_op, pike::EventLoop::Now() + 5s).has_value());

  CHECK(overlapped);
  CHECK(alpha.log.completed);
  CHECK(beta.log.completed);
  CHECK(alpha.log.outcome.ok());
  CHECK(beta.log.outcome.ok());
  CHECK(JoinChunks(alpha.log.chunks) == alpha_payload);
  CHECK(JoinChunks(beta.log.chunks) == beta_payload);
  REQUIRE(!alpha.events.empty());
  REQUIRE(!beta.events.empty());

  // Each concurrent transfer was recorded into its own deterministic
  // per-request file: <path> for the first started request, <path>.req1 for
  // the second. Neither file may contain the other request's stream.
  const auto alpha_trace = ReadFile(alpha_path);
  const auto beta_trace = ReadFile(beta_path);
  std::remove(alpha_path.c_str());
  std::remove(beta_path.c_str());
  std::remove((path + ".req2").c_str());
  REQUIRE(alpha_trace.has_value());
  REQUIRE(beta_trace.has_value());

  for (const std::string* trace : {&*alpha_trace, &*beta_trace}) {
    CHECK(trace->starts_with(": PIKE_TRACE v1\n"));
    CHECK(trace->find("pike-secret-token") == std::string::npos);
    CHECK(trace->find("<redacted>") != std::string::npos);
    CHECK(trace->find(": PIKE_TRACE response 200\n") != std::string::npos);
  }
  CHECK(alpha_trace->find("Alpha-only-content") != std::string::npos);
  CHECK(alpha_trace->find("Beta-only-content") == std::string::npos);
  CHECK(beta_trace->find("Beta-only-content") != std::string::npos);
  CHECK(beta_trace->find("Alpha-only-content") == std::string::npos);

  // Each per-request trace is a self-contained v1 fixture: replayed through
  // the Mock Adapter it reproduces that request's exact live event stream.
  const auto replay_matches = [](const std::string& trace,
                                 const std::vector<StreamEvent>& live) {
    MockScript script;
    script.sse_replay = trace;
    MockAdapter adapter{std::move(script)};
    std::vector<StreamEvent> replayed;
    const auto st = adapter.Stream(
        {}, [&replayed](const StreamEvent& ev) { replayed.push_back(ev); });
    if (!st.has_value() || replayed.size() != live.size()) {
      return false;
    }
    for (std::size_t i = 0; i < replayed.size(); ++i) {
      if (!(replayed[i] == live[i])) {
        return false;
      }
    }
    return true;
  };
  CHECK(replay_matches(*alpha_trace, alpha.events));
  CHECK(replay_matches(*beta_trace, beta.events));
}
