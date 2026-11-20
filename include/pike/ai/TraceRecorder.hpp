#pragma once

#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "pike/support/CurlDriver.hpp"
#include "pike/support/Result.hpp"

namespace pike::ai {

// Records provider HTTP/SSE traffic into an SSE-framed trace file when
// PIKE_TRACE=<path> is set (spec #16 user story 6).
//
// Trace format: metadata lines are SSE comments (a leading ':', ignored by
// SseParser); response body bytes are appended verbatim. The result feeds
// directly into the Mock Adapter for offline replay:
//   PIKE_TRACE=<path> run   ->   PIKE_MOCK_SSE=<same path> replay
// Credential headers -- Authorization, Proxy-Authorization, X-Api-Key, and
// the cookie family (Cookie, Cookie2, Set-Cookie, Set-Cookie2), which carry
// live session credentials -- are redacted before writing, in both request
// and response headers.
//
// Path exclusivity: a trace path may be held by at most one live recorder
// per process. Open() on a path that is already held fails with
// kAlreadyExists instead of silently truncating the live recorder's trace;
// the path becomes claimable again when the holding recorder is destroyed
// or move-assigned over. Claiming is unsynchronized by design -- all pike
// I/O runs on the single-threaded reactor (ADR 0001).
//
// Write failures after a successful open (e.g. a full filesystem) never
// truncate silently: the first failure is captured as a sticky status,
// every later Record* call is a no-op, and Flush()/status() report the
// structured kIoError so callers can propagate it.
class TraceRecorder {
 public:
  // Replacement text for credential header values in traces.
  static constexpr std::string_view kRedacted = "<redacted>";

  TraceRecorder() = default;
  ~TraceRecorder();
  TraceRecorder(const TraceRecorder&) = delete;
  TraceRecorder& operator=(const TraceRecorder&) = delete;
  TraceRecorder(TraceRecorder&& other) noexcept
      : file_(other.file_), path_(std::move(other.path_)) {
    other.file_ = nullptr;
    other.path_.clear();
  }
  TraceRecorder& operator=(TraceRecorder&& other) noexcept {
    if (this != &other) {
      Close();
      file_ = other.file_;
      path_ = std::move(other.path_);
      other.file_ = nullptr;
      other.path_.clear();
    }
    return *this;
  }

  // Reads `env_var` (default "PIKE_TRACE"). Unset/empty -> disabled recorder.
  // A set-but-unwritable path is a structured kIoError so misconfiguration
  // fails fast instead of silently dropping traces.
  [[nodiscard]] static Result<TraceRecorder> FromEnv(
      std::string_view env_var = "PIKE_TRACE");
  [[nodiscard]] static Result<TraceRecorder> Open(std::string_view path);

  [[nodiscard]] bool enabled() const noexcept { return file_ != nullptr; }
  explicit operator bool() const noexcept { return enabled(); }

  // Request line, headers (redacted), and body. Written before Start() so
  // request metadata precedes the response stream in the file. No-ops once
  // a sticky write failure has been captured; see status().
  void RecordRequest(std::string_view method, std::string_view url,
                     std::span<const pike::HttpHeader> headers,
                     std::string_view body = {});
  // Response status line and headers (redacted), followed by the verbatim
  // response byte stream. Header values are sanitized so a hostile peer
  // cannot forge SSE frames inside the comment metadata.
  void RecordResponseStart(long http_status,
                           std::span<const pike::HttpHeader> headers = {});
  // Response body bytes are appended verbatim (they are the replayable SSE).
  void RecordResponseBodyChunk(std::string_view bytes);

  // Pushes buffered bytes to the OS. Fails with the sticky kIoError when
  // any earlier write or this flush failed; Ok() when the trace is healthy
  // (or the recorder is disabled).
  [[nodiscard]] Status Flush();

  // The sticky write failure since Open(), or Ok(). Callers on the
  // synchronous path (e.g. HttpTransport::Start) propagate this instead of
  // running a transfer whose trace is already known to be broken.
  [[nodiscard]] Status status() const;

  // Case-insensitive match on the header field name.
  [[nodiscard]] static bool IsCredentialHeader(std::string_view name) noexcept;

 private:
  explicit TraceRecorder(std::FILE* file, std::string path)
      : file_(file), path_(std::move(path)) {}
  void Close() noexcept;
  void WriteComment(std::string_view text);  // ": <text>\n"
  void WriteRaw(std::string_view bytes);
  void WriteAll(std::string_view bytes);
  void CaptureIoError(const char* op);

  std::FILE* file_{nullptr};
  std::string path_{};  // registry key; empty only when disabled/moved-from
  std::optional<Error> error_{};
};

}  // namespace pike::ai
