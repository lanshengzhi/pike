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

std::string TempTracePathFor(const std::string& suffix) {
  return TempTracePath() + suffix;
}

}  // namespace

TEST_CASE("TraceRecorder: a path held by a live recorder cannot be reopened") {
  const std::string path = TempTracePathFor(".collision");
  std::remove(path.c_str());
  {
    auto first = TraceRecorder::Open(path);
    REQUIRE(first.has_value());
    first->RecordResponseStart(200);
    first->RecordResponseBodyChunk("data: first\r\n\r\n");
    // Flush real bytes to disk before the collision attempt so a rejected
    // reopen that truncated underneath us would be detectable.
    REQUIRE(first->Flush().has_value());
    const auto before = ReadFile(path);
    REQUIRE(before.has_value());

    // A second live recorder on the same path must fail fast instead of
    // truncating the first recorder's trace underneath it.
    const auto second = TraceRecorder::Open(path);
    REQUIRE(!second.has_value());
    CHECK(second.error().code == pike::ErrorCode::kAlreadyExists);

    const auto after = ReadFile(path);
    REQUIRE(after.has_value());
    CHECK(*after == *before);

    REQUIRE(first->Flush().has_value());
  }  // `first` closes here; the path becomes claimable again.

  const auto contents_after = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents_after.has_value());
  CHECK(contents_after->find("data: first") != std::string::npos);

  auto reopened = TraceRecorder::Open(path);
  REQUIRE(reopened.has_value());
  reopened->RecordResponseBodyChunk("data: second\r\n\r\n");
  REQUIRE(reopened->Flush().has_value());
  const auto contents_reopened = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents_reopened.has_value());
  CHECK(contents_reopened->find("data: second") != std::string::npos);
  // Reopening after close truncates, as a fresh `>` redirection would.
  CHECK(contents_reopened->find("data: first") == std::string::npos);
}

TEST_CASE("TraceRecorder: write and flush failures surface as sticky kIoError") {
  if (::access("/dev/full", W_OK) != 0) {
    return;  // Environment lacks /dev/full; nothing deterministic to assert.
  }
  {
    auto recorder = TraceRecorder::Open("/dev/full");
    REQUIRE(recorder.has_value());
    REQUIRE(recorder->enabled());

    recorder->RecordResponseStart(200);
    recorder->RecordResponseBodyChunk("data: buffered\r\n\r\n");
    // Small writes only buffer; the failure must surface at Flush().
    const auto flush_status = recorder->Flush();
    REQUIRE(!flush_status.has_value());
    CHECK(flush_status.error().code == pike::ErrorCode::kIoError);
    CHECK(flush_status.error().message.find("/dev/full") !=
          std::string::npos);

    // The failure is sticky: later flushes and status() keep reporting it
    // instead of pretending the trace is healthy.
    CHECK(!recorder->status().has_value());
    CHECK(!recorder->Flush().has_value());
  }
  {
    // A write larger than the stdio buffer fails immediately, no flush
    // needed. Scoped so the path is claimable again (path exclusivity).
    auto direct = TraceRecorder::Open("/dev/full");
    REQUIRE(direct.has_value());
    direct->RecordResponseBodyChunk(std::string(1 << 20, 'x'));
    CHECK(!direct->status().has_value());
    CHECK(!direct->Flush().has_value());
  }
}

TEST_CASE("TraceRecorder: response headers are recorded with credentials redacted") {
  EnvGuard guard("PIKE_TRACE");
  const std::string path = TempTracePathFor(".resp-headers");
  std::remove(path.c_str());
  auto recorder = TraceRecorder::Open(path);
  REQUIRE(recorder.has_value());

  const std::vector<HttpHeader> headers{
      {"Content-Type", "text/event-stream"},
      {"X-Api-Key", "pike-secret-response-key"},
      {"Set-Cookie", "pike-secret-response-cookie; Path=/"},
      {"X-Request-Id", "req-123"},
  };
  recorder->RecordResponseStart(
      200, std::span<const HttpHeader>(headers.data(), headers.size()));
  recorder->RecordResponseBodyChunk("data: x\r\n\r\n");
  REQUIRE(recorder->Flush().has_value());

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  CHECK(contents->find(": PIKE_TRACE response 200\n") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header Content-Type: "
                       "text/event-stream\n") != std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header X-Request-Id: req-123\n") !=
        std::string::npos);
  // Response-side credentials are redacted exactly like request-side ones,
  // including freshly issued session cookies.
  CHECK(contents->find("pike-secret-response-key") == std::string::npos);
  CHECK(contents->find("pike-secret-response-cookie") == std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header X-Api-Key: <redacted>\n") !=
        std::string::npos);
  CHECK(contents->find(": PIKE_TRACE response-header Set-Cookie: <redacted>\n") !=
        std::string::npos);
}

TEST_CASE("TraceRecorder: metadata cannot forge SSE frames through CR/LF injection") {
  EnvGuard guard("PIKE_TRACE");
  const std::string path = TempTracePathFor(".forgery");
  std::remove(path.c_str());
  auto recorder = TraceRecorder::Open(path);
  REQUIRE(recorder.has_value());

  // A hostile peer (or a mangled proxy) must not be able to break a header
  // value out of its comment line and inject a forged `data:` frame into
  // the replayable stream.
  const std::vector<HttpHeader> headers{
      {"X-Evil", "safe\r\ndata: forged-injection"},
  };
  recorder->RecordResponseStart(
      200, std::span<const HttpHeader>(headers.data(), headers.size()));
  recorder->RecordResponseBodyChunk("data: real\r\n\r\n");
  REQUIRE(recorder->Flush().has_value());

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());
  // The injected text is preserved (defanged) but never starts a line.
  CHECK(contents->find("data: forged-injection") != std::string::npos);
  CHECK(contents->find("\ndata: forged-injection") == std::string::npos);
  CHECK(contents->find("\rdata: forged-injection") == std::string::npos);
  // The genuine body frame is present at line start and replays.
  CHECK(contents->find("\ndata: real\r\n") != std::string::npos);
}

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
      {"Cookie", "pike-secret-cookie"},
      {"Content-Type", "application/json"},
  };
  recorder->RecordRequest("POST", "http://127.0.0.1:9/v1/chat/completions",
                          std::span<const HttpHeader>(headers.data(),
                                                      headers.size()),
                          R"({"model":"mock"})");
  recorder->RecordResponseStart(200);
  recorder->RecordResponseBodyChunk("data: {\"x\":1}\r\n\r\n");
  REQUIRE(recorder->Flush().has_value());

  const auto contents = ReadFile(path);
  std::remove(path.c_str());
  REQUIRE(contents.has_value());

  CHECK(contents->find("pike-secret-token") == std::string::npos);
  CHECK(contents->find("pike-secret-proxy") == std::string::npos);
  CHECK(contents->find("pike-secret-key") == std::string::npos);
  // Session cookies are credentials too: the trace must never hold them.
  CHECK(contents->find("pike-secret-cookie") == std::string::npos);
  CHECK(contents->find(": PIKE_TRACE request-header Cookie: <redacted>\n") !=
        std::string::npos);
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
  REQUIRE(recorder.Flush().has_value());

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
