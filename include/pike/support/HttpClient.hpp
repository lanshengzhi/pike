#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

struct TimerHooks;

// One HTTP header as a name/value pair.
struct HttpHeader {
  std::string name{};
  std::string value{};
  bool operator==(const HttpHeader&) const = default;
};

// Case-insensitive lookup on HTTP header field names.
[[nodiscard]] std::optional<std::string_view> FindHttpHeader(
    std::span<const HttpHeader> headers, std::string_view name) noexcept;

// Buffered outcome of one HTTP transfer (HttpClient::StartBuffered).
struct HttpResponse {
  long http_status{0};
  std::vector<HttpHeader> headers{};
  std::string body{};
  bool truncated{false};
};

// Shared with the caller so cancellation can distinguish an unsent POST from
// one whose body libcurl has started reading.
struct HttpUpload {
  bool started{false};
};

// A single HTTP/SSE transfer driven to completion on the EventLoop.
struct HttpRequest {
  std::string method{"POST"};
  std::string url{};
  std::vector<HttpHeader> headers{};
  std::string body{};
  // Hard caps enforced by the reactor/libcurl; breaching total_timeout aborts
  // the transfer promptly with kTimeout and cleans up socket watches and
  // timers. total_timeout is nonrenewable by received bytes.
  std::chrono::milliseconds connect_timeout{10'000};
  std::chrono::milliseconds total_timeout{60'000};
  // When false, a traced HttpClient omits this transfer from PIKE_TRACE
  // (neither writing to the primary trace file nor opening a .reqN sibling).
  bool record_trace{true};
  // Refuse a second upload even if libcurl tries to rewind a failed POST.
  std::shared_ptr<HttpUpload> single_send{};
};

// Terminal outcome of one transfer, delivered to on_complete exactly once.
// `error.code == kUnknown` means success; kTimeout and kCancelled identify
// the prompt-abort paths.
struct HttpTransferResult {
  long http_status{0};
  std::uint64_t bytes_received{0};
  Error error{};
  [[nodiscard]] bool ok() const noexcept {
    return error.code == ErrorCode::kUnknown;
  }
};

// Reactor-driven HTTP/SSE client shared by pike_ai provider adapters and
// pike_tools (McpHttpClient, McpOAuth). Composes libcurl's multi-socket
// interface with optional PIKE_TRACE recording and buffered transfer helpers.
// <curl/curl.h> never appears in this header.
//
// Automatic trace activation: Create() reads PIKE_TRACE once. When
// PIKE_TRACE=<path> is set, every transfer with `record_trace == true` started
// through this client is recorded -- request line, headers, and body as SSE
// comments with credential headers redacted (Authorization,
// Proxy-Authorization, X-Api-Key, Cookie, Cookie2, Set-Cookie, Set-Cookie2),
// then the response status and headers as comments (CR/LF sanitized), followed
// by the verbatim response byte stream -- and flushed when the transfer
// completes. Transfers with `record_trace == false` bypass PIKE_TRACE without
// mutating trace files or advancing the per-request numbering.
//
// Concurrent transfers never share a file: each request is numbered in start
// order on the single-threaded reactor, request 0 writes to <path>, and
// request N (N >= 1) writes to "<path>.reqN". Every per-request file is a
// self-contained v1 trace replayable through PIKE_MOCK_SSE.
//
// Trace paths are process-exclusive across live clients: a second live client
// on the same path fails Create() with kAlreadyExists instead of truncating
// the first client's trace. When PIKE_TRACE is unset, no file is created; an
// unwritable path fails Create() with kIoError, and trace write/flush failures
// propagate as kIoError rather than silently truncating fixtures.
//
// Callers handling secrets that must never land in PIKE_TRACE (such as OAuth
// token exchanges) should construct an untraced client via CreateUntraced().
class HttpClient {
 public:
  struct Handlers {
    // Invoked once when the response status line and headers arrive.
    std::move_only_function<void(long http_status,
                                 std::span<const HttpHeader> headers)>
        on_headers{};
    // Invoked with incremental body bytes; chunk boundaries are arbitrary.
    std::move_only_function<void(std::string_view chunk)> on_body{};
    // Invoked exactly once with the terminal outcome.
    std::move_only_function<void(OpId op, const HttpTransferResult& result)>
        on_complete{};
  };

  using BufferedCallback = std::move_only_function<void(Result<HttpResponse>)>;

  [[nodiscard]] static Result<HttpClient> Create(EventLoop& loop);
  // Creates an HTTP client with PIKE_TRACE unconditionally disabled (never
  // reads PIKE_TRACE and never opens trace files).
  [[nodiscard]] static HttpClient CreateUntraced(EventLoop& loop);

  // Destruction cancels every in-flight transfer: each pending on_complete
  // fires exactly once with kCancelled and the transfer's RunUntil pump is
  // released, so host teardown never strands an outer RunUntil waiter. Destroy
  // only from host code outside the client's own callbacks.
  ~HttpClient();
  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;
  HttpClient(HttpClient&& other) noexcept;
  HttpClient& operator=(HttpClient&& other) noexcept;

  // Starts a streaming transfer on the reactor (recorded when Tracing() and
  // request.record_trace). The returned OpId completes (see
  // EventLoop::RunUntil) after the terminal outcome has been delivered to
  // on_complete.
  [[nodiscard]] Result<OpId> Start(HttpRequest request, Handlers handlers);

  // Starts a non-blocking buffered transfer on the reactor (recorded when
  // Tracing() and request.record_trace). `max_response_bytes == 0` disables
  // truncation.
  [[nodiscard]] Result<OpId> StartBuffered(HttpRequest request,
                                           std::size_t max_response_bytes,
                                           BufferedCallback on_complete);

  // Aborts an in-flight transfer: socket watches are removed, timers are
  // cancelled, and on_complete fires with kCancelled. Call from reactor
  // callbacks or host code only -- never from inside the transfer's own
  // body/header callbacks.
  [[nodiscard]] bool Cancel(OpId op) noexcept;
  [[nodiscard]] std::size_t InFlightCount() const noexcept;

  // True exactly when PIKE_TRACE was set and writable at Create() time.
  [[nodiscard]] bool Tracing() const noexcept;

  // Reactor driving this client's transfers; multi-step callers allocate
  // their own outer OpIds here (EventLoop::CreateOp) so the AsyncOp they
  // return completes only after their terminal callback.
  [[nodiscard]] EventLoop& Loop() noexcept;

 private:
  friend void SetHttpClientTimerHooksForTests(HttpClient& client,
                                              TimerHooks hooks);

  HttpClient() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike
