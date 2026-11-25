#include <doctest/doctest.h>

#include "pike/support/HttpClient.hpp"

#include <chrono>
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
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include "AsyncTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"

namespace {

using namespace std::chrono_literals;
using pike::FindHttpHeader;
using pike::HttpClient;
using pike::HttpHeader;
using pike::HttpRequest;
using pike::OpId;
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
  return "/tmp/pike_http_client_" + std::to_string(getpid()) + ".sse";
}

struct TransferLog {
  bool completed{false};
  OpId completed_op{0};
  pike::HttpTransferResult outcome{};
  std::vector<std::string> chunks{};
};

HttpClient::Handlers LoggingHandlers(TransferLog& log) {
  return HttpClient::Handlers{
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

struct ObservedTransfer {
  TransferLog log{};
  std::vector<StreamEvent> events{};
  OpenAiStreamDecoder decoder{
      [this](const StreamEvent& ev) { events.push_back(ev); }};
  SseParser parser{[this](const SseParser::Event& ev) {
    REQUIRE(decoder.FeedSseEvent(ev).has_value());
  }};
};

pike::Result<pike::HttpResponse> RunBufferedSync(
    pike::EventLoop& loop, HttpClient& client, HttpRequest request,
    std::size_t max_response_bytes = 0) {
  std::optional<pike::Result<pike::HttpResponse>> outcome{};
  auto started =
      client.StartBuffered(std::move(request), max_response_bytes,
                           [&outcome](pike::Result<pike::HttpResponse> res) {
                             outcome = std::move(res);
                           });
  if (!started.has_value()) {
    return std::unexpected(started.error());
  }
  const pike::Status pumped =
      loop.RunUntil(*started, pike::EventLoop::Now() + 5s);
  if (!pumped.has_value()) {
    (void)client.Cancel(*started);
    return std::unexpected(pumped.error());
  }
  REQUIRE(outcome.has_value());
  return std::move(*outcome);
}

}  // namespace

TEST_CASE("FindHttpHeader: performs case-insensitive lookup") {
  const std::vector<HttpHeader> headers{
      {"Content-Type", "application/json"},
      {"Mcp-Session-Id", "sess-42"},
  };
  CHECK(FindHttpHeader(headers, "content-type") == "application/json");
  CHECK(FindHttpHeader(headers, "MCP-SESSION-ID") == "sess-42");
  CHECK(!FindHttpHeader(headers, "x-missing").has_value());
}

TEST_CASE(
    "HttpClient: StartBuffered buffers responses, enforces max_response_bytes, "
    "and honours PIKE_TRACE") {
  EnvGuard guard("PIKE_TRACE");
  pike::EventLoop loop;
  LoopbackHttpServer server{loop, [](std::string_view) {
                              HttpResponseScript script;
                              script.headers = {{"X-Custom", "value-1"}};
                              script.chunks = {"hello ", "buffered world"};
                              return script;
                            }};
  REQUIRE(server.ok());

  auto client = HttpClient::Create(loop);
  REQUIRE(client.has_value());
  CHECK(!client->Tracing());

  const auto full = RunBufferedSync(
      loop, *client,
      HttpRequest{.method = "GET", .url = server.BaseUrl() + "/full"});
  REQUIRE(full.has_value());
  CHECK(full->http_status == 200);
  CHECK(!full->truncated);
  CHECK(full->body == "hello buffered world");
  CHECK(FindHttpHeader(full->headers, "x-custom") == "value-1");

  const auto capped = RunBufferedSync(
      loop, *client,
      HttpRequest{.method = "GET", .url = server.BaseUrl() + "/capped"}, 8);
  REQUIRE(capped.has_value());
  CHECK(capped->truncated);
  CHECK(capped->body == "hello bu");
}

TEST_CASE("HttpClient: unwritable PIKE_TRACE fails Create with kIoError") {
  EnvGuard guard("PIKE_TRACE");
  setenv("PIKE_TRACE", "/nonexistent-dir/pike/trace.sse", 1);
  pike::EventLoop loop;
  const auto client = HttpClient::Create(loop);
  REQUIRE(!client.has_value());
  CHECK(client.error().code == pike::ErrorCode::kIoError);
}

TEST_CASE(
    "HttpClient: a second live client on the same PIKE_TRACE path fails "
    "Create without truncating the first") {
  EnvGuard trace_guard("PIKE_TRACE");
  const std::string path = TempTracePath() + ".collision";
  std::remove(path.c_str());
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  {
    auto first = HttpClient::Create(loop);
    REQUIRE(first.has_value());
    CHECK(first->Tracing());

    const auto second = HttpClient::Create(loop);
    REQUIRE(!second.has_value());
    CHECK(second.error().code == pike::ErrorCode::kAlreadyExists);

    LoopbackHttpServer server{
        loop, [](std::string_view) {
          HttpResponseScript script;
          script.headers = {{"Content-Type", "text/event-stream"}};
          script.chunks = {"data: first-client\r\n\r\n"};
          return script;
        }};
    REQUIRE(server.ok());

    const auto resp = RunBufferedSync(
        loop, *first,
        HttpRequest{.method = "POST", .url = server.BaseUrl() + "/first"});
    REQUIRE(resp.has_value());
  }

  const auto contents = ReadFile(path);
  REQUIRE(contents.has_value());
  CHECK(contents->starts_with(": PIKE_TRACE v1\n"));
  CHECK(contents->find("data: first-client") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response 200\n") != std::string::npos);

  // Path becomes claimable again after the first client is destroyed.
  auto reopened = HttpClient::Create(loop);
  REQUIRE(reopened.has_value());
  std::remove(path.c_str());
}

TEST_CASE(
    "HttpClient: trace write failures surface at on_complete and Start fails "
    "fast on broken traces") {
  if (::access("/dev/full", W_OK) != 0) {
    return;
  }
  EnvGuard trace_guard("PIKE_TRACE");
  setenv("PIKE_TRACE", "/dev/full", 1);

  SUBCASE("mid-stream / flush failure surfaces at on_complete") {
    pike::EventLoop loop;
    auto client = HttpClient::Create(loop);
    REQUIRE(client.has_value());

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
    const auto op = client->Start(
        HttpRequest{.method = "POST", .url = server.BaseUrl() + "/traced"},
        LoggingHandlers(log));
    REQUIRE(op.has_value());
    REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

    CHECK(!request_seen.empty());
    CHECK(log.completed);
    CHECK(JoinChunks(log.chunks) == "data: payload\r\n\r\n");
    REQUIRE(!log.outcome.ok());
    CHECK(log.outcome.error.code == pike::ErrorCode::kIoError);
    CHECK(log.outcome.error.message.find("TraceRecorder") != std::string::npos);
    CHECK(log.outcome.error.partial_output_emitted);
  }

  SUBCASE("Start fails fast when request metadata cannot be written") {
    pike::EventLoop loop;
    auto client = HttpClient::Create(loop);
    REQUIRE(client.has_value());

    HttpRequest request{.method = "POST",
                        .url = "http://127.0.0.1:9/v1/chat/completions"};
    request.body = std::string(1 << 20, 'x');
    const auto op = client->Start(std::move(request), HttpClient::Handlers{});
    REQUIRE(!op.has_value());
    CHECK(op.error().code == pike::ErrorCode::kIoError);
    CHECK(op.error().message.find("TraceRecorder") != std::string::npos);
  }
}

TEST_CASE(
    "HttpClient: PIKE_TRACE redacts request/response credentials, defangs "
    "CR/LF, and replays identically through MockAdapter") {
  EnvGuard trace_guard("PIKE_TRACE");
  const std::string path = TempTracePath() + ".replay";
  std::remove(path.c_str());
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  auto client = HttpClient::Create(loop);
  REQUIRE(client.has_value());
  CHECK(client->Tracing());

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
                          {"Set-Cookie", "pike-secret-set-cookie; Path=/"},
                          {"X-Api-Key", "pike-secret-response-key"},
                          {"X-Request-Id", "req-123"}};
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
  HttpClient::Handlers handlers = LoggingHandlers(log);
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
                     {"Proxy-Authorization", "Basic pike-secret-proxy"},
                     {"X-Api-Key", "pike-secret-req-key"},
                     {"Cookie", "pike-secret-cookie"},
                     {"Content-Type", "application/json"}};
  request.body = R"({"model":"mock-model"})";
  const auto op = client->Start(std::move(request), std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

  CHECK(request_seen.find("Bearer pike-secret-token") != std::string::npos);
  CHECK(request_seen.find("pike-secret-cookie") != std::string::npos);
  CHECK(log.completed);
  CHECK(log.outcome.ok());
  CHECK(JoinChunks(log.chunks) == payload);
  REQUIRE(!live_events.empty());

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  CHECK(contents->find("pike-secret-token") == std::string::npos);
  CHECK(contents->find("pike-secret-proxy") == std::string::npos);
  CHECK(contents->find("pike-secret-req-key") == std::string::npos);
  CHECK(contents->find("pike-secret-cookie") == std::string::npos);
  CHECK(contents->find("pike-secret-set-cookie") == std::string::npos);
  CHECK(contents->find("pike-secret-response-key") == std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request-header Cookie: <redacted>\n") !=
        std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header Set-Cookie: "
                       "<redacted>\n") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header X-Api-Key: "
                       "<redacted>\n") != std::string::npos);
  CHECK(
      contents->find(": PIKE_TRACE response-header X-Request-Id: req-123\n") !=
      std::string::npos);

  MockScript script;
  script.sse_replay = *contents;
  MockAdapter adapter{std::move(script)};
  std::vector<StreamEvent> replayed;
  const auto st = pike::test::StreamSync(
      adapter, {},
      [&replayed](const StreamEvent& ev) { replayed.push_back(ev); });
  REQUIRE(st.has_value());
  CHECK(replayed == live_events);
}

TEST_CASE(
    "HttpClient: non-OpenAI provider stream records and replays "
    "provider-neutrally through SseParser") {
  EnvGuard trace_guard("PIKE_TRACE");
  const std::string path = TempTracePath() + ".anthropic";
  std::remove(path.c_str());
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  auto client = HttpClient::Create(loop);
  REQUIRE(client.has_value());

  const std::string payload =
      "event: message_start\r\n"
      "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_01\"}}\r\n"
      "\r\n"
      "event: content_block_delta\r\n"
      "data: {\"type\":\"content_block_delta\",\"delta\":{\"text\":\"Hi\"}}\r\n"
      "\r\n"
      "event: message_stop\r\n"
      "data: {\"type\":\"message_stop\"}\r\n"
      "\r\n";
  LoopbackHttpServer server{
      loop, [&](std::string_view) {
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"},
                          {"Anthropic-Organization-Id", "org-pike-test"}};
        script.chunks = {payload.substr(0, 37), payload.substr(37)};
        return script;
      }};
  REQUIRE(server.ok());

  std::vector<SseParser::Event> live_events;
  SseParser parser([&live_events](const SseParser::Event& ev) {
    live_events.push_back(ev);
  });
  TransferLog log;
  HttpClient::Handlers handlers = LoggingHandlers(log);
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
                     {"Anthropic-Version", "2023-06-01"}};
  request.body = R"({"model":"claude-mock"})";
  const auto op = client->Start(std::move(request), std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  CHECK(contents->find("pike-secret-anthropic-key") == std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request-header X-Api-Key: <redacted>\n") !=
        std::string::npos);

  std::vector<SseParser::Event> replayed;
  SseParser replay_parser(
      [&replayed](const SseParser::Event& ev) { replayed.push_back(ev); });
  for (const char c : *contents) {
    replay_parser.Feed(std::string_view{&c, 1});
  }
  replay_parser.Complete();
  CHECK(replayed == live_events);
}

TEST_CASE(
    "HttpClient: concurrent traced transfers write isolated per-request files "
    "that replay through MockAdapter") {
  EnvGuard trace_guard("PIKE_TRACE");
  const std::string path = TempTracePath() + ".concurrent";
  const std::string alpha_path = path;
  const std::string beta_path = path + ".req1";
  std::remove(alpha_path.c_str());
  std::remove(beta_path.c_str());
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  auto client = HttpClient::Create(loop);
  REQUIRE(client.has_value());

  const std::string alpha_payload =
      "data: {\"id\":\"chatcmpl-alpha\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\"Alpha-only\"},\"finish_reason\":null}]}\r\n\r\n"
      "data: [DONE]\r\n\r\n"
      "data: {\"id\":\"chatcmpl-alpha\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\r\n\r\n";
  const std::string beta_payload =
      "data: {\"id\":\"chatcmpl-beta\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\"Beta-only\"},\"finish_reason\":null}]}\r\n\r\n"
      "data: [DONE]\r\n\r\n"
      "data: {\"id\":\"chatcmpl-beta\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\r\n\r\n";

  int requests_seen = 0;
  int completions_seen = 0;
  bool overlapped = false;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        ++requests_seen;
        if (requests_seen == 2) {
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

  auto start_traced = [&](ObservedTransfer& obs, std::string endpoint) {
    HttpRequest req{.method = "POST", .url = server.BaseUrl() + endpoint};
    req.headers = {{"Authorization", "Bearer pike-secret-token"},
                   {"Content-Type", "application/json"}};
    HttpClient::Handlers h = LoggingHandlers(obs.log);
    h.on_body = [&obs](std::string_view chunk) {
      obs.log.chunks.emplace_back(chunk);
      obs.parser.Feed(chunk);
    };
    h.on_complete = [&obs, &completions_seen](
                        OpId op, const pike::HttpTransferResult& r) {
      obs.log.completed = true;
      obs.log.completed_op = op;
      obs.log.outcome = r;
      obs.parser.Complete();
      ++completions_seen;
    };
    return client->Start(std::move(req), std::move(h));
  };

  const auto alpha_op = start_traced(alpha, "/alpha");
  REQUIRE(alpha_op.has_value());
  const auto beta_op = start_traced(beta, "/beta");
  REQUIRE(beta_op.has_value());

  REQUIRE(loop.RunUntil(*beta_op, pike::EventLoop::Now() + 5s).has_value());
  REQUIRE(loop.RunUntil(*alpha_op, pike::EventLoop::Now() + 5s).has_value());

  CHECK(overlapped);
  CHECK(alpha.log.outcome.ok());
  CHECK(beta.log.outcome.ok());

  const auto alpha_trace = ReadFile(alpha_path);
  const auto beta_trace = ReadFile(beta_path);
  std::remove(alpha_path.c_str());
  std::remove(beta_path.c_str());
  REQUIRE(alpha_trace.has_value());
  REQUIRE(beta_trace.has_value());

  CHECK(alpha_trace->find("Alpha-only") != std::string::npos);
  CHECK(alpha_trace->find("Beta-only") == std::string::npos);
  CHECK(beta_trace->find("Beta-only") != std::string::npos);
  CHECK(beta_trace->find("Alpha-only") == std::string::npos);

  const auto replay_matches = [](const std::string& trace,
                                 const std::vector<StreamEvent>& live) {
    MockScript script;
    script.sse_replay = trace;
    MockAdapter adapter{std::move(script)};
    std::vector<StreamEvent> replayed;
    const auto st = pike::test::StreamSync(
        adapter, {},
        [&replayed](const StreamEvent& ev) { replayed.push_back(ev); });
    return st.has_value() && replayed == live;
  };
  CHECK(replay_matches(*alpha_trace, alpha.events));
  CHECK(replay_matches(*beta_trace, beta.events));
}

TEST_CASE(
    "HttpClient::CreateUntraced ignores PIKE_TRACE and executes transfers") {
  EnvGuard guard{"PIKE_TRACE"};
  const std::string path = TempTracePath();
  std::remove(path.c_str());
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  LoopbackHttpServer server{loop, [](std::string_view) {
                              HttpResponseScript script;
                              script.headers = {{"Content-Type", "text/plain"}};
                              script.chunks = {"secret-token-response"};
                              return script;
                            }};
  REQUIRE(server.ok());

  HttpClient client = HttpClient::CreateUntraced(loop);
  CHECK_FALSE(client.Tracing());

  const auto resp = RunBufferedSync(
      loop, client,
      HttpRequest{
          .method = "POST",
          .url = server.BaseUrl() + "/token",
          .body = "grant_type=refresh_token&refresh_token=super-secret"});
  REQUIRE(resp.has_value());
  if (resp.has_value()) {
    CHECK(resp->http_status == 200);
    CHECK(resp->body == "secret-token-response");
  }

  // Trace file must not have been created.
  CHECK_FALSE(ReadFile(path).has_value());
}
