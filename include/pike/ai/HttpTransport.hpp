#pragma once

#include <memory>

#include "pike/ai/TraceRecorder.hpp"
#include "pike/support/CurlDriver.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

namespace pike::ai {

// HTTP transfer seam for network Provider Adapters (T07 OpenAI-compatible,
// T08 Anthropic). Composes pike::CurlDriver with a pike::ai::TraceRecorder so
// provider adapters stream over the reactor without wiring tracing by hand.
//
// Automatic trace activation: Create() reads PIKE_TRACE once. When
// PIKE_TRACE=<path> is set, every transfer started through this transport is
// recorded -- request line, headers, and body as SSE comments with credential
// headers redacted, followed by the verbatim response byte stream -- and the
// trace is flushed when the transfer completes.
//
// Concurrent transfers never share a file: each request is numbered in start
// order on the single-threaded reactor (so the numbering is deterministic),
// request 0 is recorded to <path> itself, and request N (N >= 1) to the
// sibling "<path>.reqN". Every per-request file is a self-contained v1 trace
// whose response stream is never interleaved with another request's, so each
// one feeds directly into the Mock Adapter for offline replay:
//   PIKE_TRACE=<path> run   ->   PIKE_MOCK_SSE=<path> (or <path>.reqN) replay
// A run with a single request behaves exactly as before: <path> alone holds
// the full trace, written from Create() onward.
//
// When PIKE_TRACE is unset the transport records nothing and creates no
// file. A set-but-unwritable path fails Create() with kIoError so trace
// misconfiguration surfaces at startup instead of silently dropping traces;
// a set-but-unwritable per-request sibling fails Start() with kIoError.
//
// Threading and lifetime match pike::CurlDriver: all callbacks run on the
// reactor thread, and destroying the transport cancels in-flight transfers
// (each on_complete fires exactly once with kCancelled).
class HttpTransport {
 public:
  using Handlers = pike::CurlDriver::Handlers;

  // Opens the trace recorder from the environment; see the class comment.
  [[nodiscard]] static pike::Result<HttpTransport> Create(pike::EventLoop& loop);

  ~HttpTransport();
  HttpTransport(const HttpTransport&) = delete;
  HttpTransport& operator=(const HttpTransport&) = delete;
  HttpTransport(HttpTransport&& other) noexcept;
  HttpTransport& operator=(HttpTransport&& other) noexcept;

  // Starts one transfer: identical to pike::CurlDriver::Start plus trace
  // recording of the request and the response stream when tracing is active.
  [[nodiscard]] pike::Result<pike::OpId> Start(pike::HttpRequest request,
                                               Handlers handlers);
  [[nodiscard]] bool Cancel(pike::OpId op) noexcept;
  [[nodiscard]] std::size_t InFlightCount() const noexcept;

  // True exactly when PIKE_TRACE was set and writable at Create() time.
  [[nodiscard]] bool Tracing() const noexcept;

 private:
  HttpTransport() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
