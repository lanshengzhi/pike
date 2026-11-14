#include <doctest/doctest.h>

#include "pike/ai/TraceRecorder.hpp"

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

#include "LoopbackHttpServer.hpp"

namespace {

using pike::HttpHeader;
using pike::HttpRequest;
using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::OpenAiStreamDecoder;
using pike::ai::SseParser;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::TraceRecorder;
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
  return "/tmp/pike_trace_" + std::to_string(getpid()) + ".sse";
}

}  // namespace

TEST_CASE("TraceRecorder: disabled when PIKE_TRACE is unset") {
  EnvGuard guard("PIKE_TRACE");
  const auto recorder = TraceRecorder::FromEnv();
  REQUIRE(recorder.has_value());
  CHECK(!recorder->enabled());
}

TEST_CASE("TraceRecorder: unwritable path is a structured IO error") {
  EnvGuard guard("PIKE_TRACE");
  setenv("PIKE_TRACE", "/nonexistent-dir/pike/trace.sse", 1);
  const auto recorder = TraceRecorder::FromEnv();
  REQUIRE(!recorder.has_value());
  CHECK(recorder.error().code == pike::ErrorCode::kIoError);
}

TEST_CASE("TraceRecorder: request metadata is SSE comments with credentials redacted") {
  EnvGuard guard("PIKE_TRACE");
  const std::string path = TempTracePath();
  setenv("PIKE_TRACE", path.c_str(), 1);
  auto recorder = TraceRecorder::FromEnv();
  REQUIRE(recorder.has_value());
  REQUIRE(recorder->enabled());

  const std::vector<HttpHeader> headers{
      {"Authorization", "Bearer pike-secret-token"},
      {"Proxy-Authorization", "Basic pike-secret-proxy"},
      {"X-Api-Key", "pike-secret-key"},
      {"Content-Type", "application/json"},
  };
  recorder->RecordRequest("POST", "http://127.0.0.1:9/v1/chat/completions",
                          std::span<const HttpHeader>(headers.data(),
                                                      headers.size()),
                          R"({"model":"mock"})");
  recorder->RecordResponseStart(200);
  recorder->RecordResponseBodyChunk("data: {\"x\":1}\r\n\r\n");
  recorder->Flush();

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());

  CHECK(contents->find("pike-secret-token") == std::string::npos);
  CHECK(contents->find("pike-secret-proxy") == std::string::npos);
  CHECK(contents->find("pike-secret-key") == std::string::npos);
  CHECK(contents->find("<redacted>") != std::string::npos);
  CHECK(contents->find("application/json") != std::string::npos);
  CHECK(contents->find("data: {\"x\":1}\r\n\r\n") != std::string::npos);

  CHECK(contents->starts_with(": PIKE_TRACE v1\n"));
  CHECK(contents->find(": PIKE_TRACE request POST "
                       "http://127.0.0.1:9/v1/chat/completions\n") !=
        std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response 200\n") != std::string::npos);
}

TEST_CASE("PIKE_TRACE recording replays through MockAdapter identically to the live stream") {
  EnvGuard trace_guard("PIKE_TRACE");
  EnvGuard mock_sse_guard("PIKE_MOCK_SSE");
  EnvGuard mock_err_guard("PIKE_MOCK_ERROR");
  const std::string path = TempTracePath();
  setenv("PIKE_TRACE", path.c_str(), 1);

  pike::EventLoop loop;
  std::string request_seen;
  const std::string payload =
      "data: {\"id\":\"chatcmpl-live\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\"Hello\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-live\",\"choices\":[{\"index\":0,\"delta\":{"
      "\"content\":\", world\"},\"finish_reason\":null}]}\r\n"
      "\r\n"
      "data: [DONE]\r\n"
      "\r\n"
      "data: {\"id\":\"chatcmpl-live\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\r\n"
      "\r\n";
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        request_seen.assign(request.data(), request.size());
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        // Delivered progressively so the live parse is genuinely incremental.
        script.chunks = {payload.substr(0, 40), payload.substr(40, 60),
                         payload.substr(100)};
        script.chunk_delays_ms = {0, 15, 15};
        return script;
      }};
  REQUIRE(server.ok());

  auto recorder_result = TraceRecorder::FromEnv();
  REQUIRE(recorder_result.has_value());
  TraceRecorder recorder = std::move(*recorder_result);
  REQUIRE(recorder.enabled());

  pike::CurlDriver driver{loop};
  std::vector<StreamEvent> live_events;
  OpenAiStreamDecoder decoder{[&live_events](const StreamEvent& ev) {
    live_events.push_back(ev);
  }};
  SseParser parser{[&decoder](const SseParser::Event& ev) {
    REQUIRE(decoder.FeedSseEvent(ev).has_value());
  }};

  HttpRequest request{.method = "POST",
                      .url = server.BaseUrl() + "/v1/chat/completions"};
  request.headers = {{"Authorization", "Bearer pike-secret-token"},
                     {"Content-Type", "application/json"}};
  request.body = R"({"model":"mock-model"})";
  recorder.RecordRequest(request.method, request.url,
                         std::span<const HttpHeader>(request.headers.data(),
                                                     request.headers.size()),
                         request.body);

  const auto op = driver.Start(
      std::move(request),
      pike::CurlDriver::Handlers{
          .on_headers =
              [&recorder](long status, std::span<const HttpHeader>) {
                recorder.RecordResponseStart(status);
              },
          .on_body =
              [&recorder, &parser](std::string_view chunk) {
                recorder.RecordResponseBodyChunk(chunk);
                parser.Feed(chunk);
              },
          .on_complete = [](pike::OpId, const pike::HttpTransferResult&) {},
      });
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  parser.Complete();
  recorder.Flush();

  // The wire carried the real credential; only the trace is redacted.
  CHECK(request_seen.find("Bearer pike-secret-token") != std::string::npos);
  REQUIRE(!live_events.empty());

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  CHECK(contents->find("pike-secret-token") == std::string::npos);
  CHECK(contents->find("<redacted>") != std::string::npos);

  // The recorded trace feeds directly into the Mock Adapter and reproduces
  // the exact same normalized event stream offline.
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
