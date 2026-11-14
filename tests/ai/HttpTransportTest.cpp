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

}  // namespace

TEST_CASE("HttpTransport: PIKE_TRACE unset records nothing and transfers normally") {
  EnvGuard guard("PIKE_TRACE");
  pike::EventLoop loop;
  auto transport = HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  CHECK(!transport->Tracing());

  LoopbackHttpServer server{
      loop, [](std::string_view) {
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

TEST_CASE("HttpTransport: PIKE_TRACE set records redacted traffic that replays through MockAdapter") {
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
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {payload.substr(0, 50), payload.substr(50)};
        script.chunk_delays_ms = {0, 15};
        return script;
      }};
  REQUIRE(server.ok());

  std::vector<StreamEvent> live_events;
  OpenAiStreamDecoder decoder{[&live_events](const StreamEvent& ev) {
    live_events.push_back(ev);
  }};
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
                     {"Content-Type", "application/json"}};
  request.body = R"({"model":"mock-model"})";
  const auto op =
      transport->Start(std::move(request), std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());

  // The wire carried the real credential; the trace must not.
  CHECK(request_seen.find("Bearer pike-secret-token") != std::string::npos);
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
  CHECK(contents->find("<redacted>") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request POST ") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response 200\n") != std::string::npos);

  // The recorded trace replays through the Mock Adapter and reproduces the
  // exact same normalized event stream offline.
  MockScript script;
  script.sse_replay = *contents;
  MockAdapter adapter{std::move(script)};
  std::vector<StreamEvent> replayed;
  const auto st = adapter.Stream({}, [&replayed](const StreamEvent& ev) {
    replayed.push_back(ev);
  });
  REQUIRE(st.has_value());
  REQUIRE(replayed.size() == live_events.size());
  for (std::size_t i = 0; i < replayed.size(); ++i) {
    CAPTURE(i);
    CHECK(replayed[i] == live_events[i]);
  }
}
