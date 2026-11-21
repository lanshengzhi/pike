#pragma once

#include "pike/support/CurlDriver.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <memory>

namespace pike {

// Reactor-driven HTTP/SSE client shared by pike_ai (MagpieGateway) and
// pike_tools (McpHttpClient). Composes CurlDriver with optional PIKE_TRACE
// recording and a synchronous buffered Send() pump.
//
// Automatic trace activation: Create() reads PIKE_TRACE once. When
// PIKE_TRACE=<path> is set, every transfer started through this client is
// recorded -- request line, headers, and body as SSE comments with credential
// headers redacted (Authorization, Proxy-Authorization, X-Api-Key, Cookie,
// Cookie2, Set-Cookie, Set-Cookie2), then the response status and headers as
// comments (CR/LF sanitized), followed by the verbatim response byte stream --
// and flushed when the transfer completes.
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
class HttpClient {
 public:
  using Handlers = CurlDriver::Handlers;

  [[nodiscard]] static Result<HttpClient> Create(EventLoop& loop);

  ~HttpClient();
  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;
  HttpClient(HttpClient&& other) noexcept;
  HttpClient& operator=(HttpClient&& other) noexcept;

  // Starts a streaming transfer on the reactor (recorded when Tracing()).
  [[nodiscard]] Result<OpId> Start(HttpRequest request, Handlers handlers);
  // Starts a non-blocking buffered transfer on the reactor (recorded when
  // Tracing()). `max_response_bytes == 0` disables truncation.
  using BufferedCallback = CurlDriver::BufferedCallback;
  [[nodiscard]] Result<OpId> StartBuffered(HttpRequest request,
                                           std::size_t max_response_bytes,
                                           BufferedCallback on_complete);
  [[nodiscard]] bool Cancel(OpId op) noexcept;
  [[nodiscard]] std::size_t InFlightCount() const noexcept;

  // Synchronous buffered transfer pumped on the reactor thread (recorded when
  // Tracing()). `max_response_bytes == 0` disables truncation.
  [[nodiscard]] Result<HttpResponse> Send(HttpRequest request,
                                          std::size_t max_response_bytes = 0);

  // True exactly when PIKE_TRACE was set and writable at Create() time.
  [[nodiscard]] bool Tracing() const noexcept;

 private:
  HttpClient() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike
