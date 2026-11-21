#pragma once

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

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

namespace pike {

// One HTTP header as a name/value pair.
struct HttpHeader {
  std::string name{};
  std::string value{};
  bool operator==(const HttpHeader&) const = default;
};

// Case-insensitive lookup on HTTP header field names.
[[nodiscard]] std::optional<std::string_view> FindHttpHeader(
    std::span<const HttpHeader> headers, std::string_view name) noexcept;

// Buffered outcome of one synchronous HTTP transfer (CurlDriver::Send or
// HttpClient::Send).
struct HttpResponse {
  long http_status{0};
  std::vector<HttpHeader> headers{};
  std::string body{};
  bool truncated{false};
};

// A single HTTP/SSE transfer driven to completion on the EventLoop.
struct HttpRequest {
  std::string method{"POST"};
  std::string url{};
  std::vector<HttpHeader> headers{};
  std::string body{};
  // Hard caps enforced by the reactor; breaching one aborts the transfer
  // promptly with kTimeout and cleans up socket watches and timers.
  std::chrono::milliseconds connect_timeout{10'000};
  std::chrono::milliseconds total_timeout{60'000};
  // Streaming guard: abort with kTimeout when fewer than 1 byte/s flow for
  // this long (libcurl LOW_SPEED limit). Zero disables the idle guard.
  std::chrono::milliseconds idle_timeout{0};
};

// Terminal outcome of one transfer, delivered to OnComplete exactly once.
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

// Drives any number of concurrent HTTP/SSE transfers on the single-threaded
// EventLoop via libcurl's multi-socket interface. All callbacks run on the
// reactor thread. <curl/curl.h> never appears in this header; the CURLM
// handle lives behind Impl in the .cpp translation unit.
class CurlDriver {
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

  explicit CurlDriver(EventLoop& loop);
  // Destruction cancels every in-flight transfer: each pending on_complete
  // fires exactly once with kCancelled (http_status carries any headers
  // already received) and the transfer's RunUntil pump is released, so host
  // teardown never strands a nested pump. Destroy only from host code
  // outside the driver's own callbacks.
  ~CurlDriver();
  CurlDriver(const CurlDriver&) = delete;
  CurlDriver& operator=(const CurlDriver&) = delete;
  CurlDriver(CurlDriver&&) = delete;
  CurlDriver& operator=(CurlDriver&&) = delete;

  // Starts a transfer. The returned OpId completes (see EventLoop::RunUntil)
  // after the terminal outcome has been delivered to on_complete.
  [[nodiscard]] Result<OpId> Start(HttpRequest request, Handlers handlers);

  // Starts a non-blocking buffered transfer on the reactor. `on_complete`
  // fires exactly once with the buffered HttpResponse or terminal Error.
  // `max_response_bytes == 0` disables truncation.
  using BufferedCallback = std::move_only_function<void(Result<HttpResponse>)>;
  [[nodiscard]] Result<OpId> StartBuffered(HttpRequest request,
                                           std::size_t max_response_bytes,
                                           BufferedCallback on_complete);

  // Synchronous buffered transfer pumped on the reactor thread until
  // completion or timeout. `max_response_bytes == 0` disables truncation.
  [[nodiscard]] Result<HttpResponse> Send(HttpRequest request,
                                          std::size_t max_response_bytes = 0);

  // Aborts an in-flight transfer: socket watches are removed, timers are
  // cancelled, and on_complete fires with kCancelled. Call from reactor
  // callbacks or host code only -- never from inside the transfer's own
  // body/header callbacks.
  [[nodiscard]] bool Cancel(OpId op) noexcept;

  [[nodiscard]] std::size_t InFlightCount() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike
