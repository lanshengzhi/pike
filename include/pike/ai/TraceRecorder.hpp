#pragma once

#include <cstdio>
#include <span>
#include <string>
#include <string_view>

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
// Credential headers (Authorization, Proxy-Authorization, X-Api-Key) are
// redacted before writing.
class TraceRecorder {
 public:
  // Replacement text for credential header values in traces.
  static constexpr std::string_view kRedacted = "<redacted>";

  TraceRecorder() = default;
  ~TraceRecorder();
  TraceRecorder(const TraceRecorder&) = delete;
  TraceRecorder& operator=(const TraceRecorder&) = delete;
  TraceRecorder(TraceRecorder&& other) noexcept : file_(other.file_) {
    other.file_ = nullptr;
  }
  TraceRecorder& operator=(TraceRecorder&& other) noexcept {
    if (this != &other) {
      if (file_ != nullptr) {
        std::fclose(file_);
      }
      file_ = other.file_;
      other.file_ = nullptr;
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
  // request metadata precedes the response stream in the file.
  void RecordRequest(std::string_view method, std::string_view url,
                     std::span<const pike::HttpHeader> headers,
                     std::string_view body = {});
  void RecordResponseStart(long http_status);
  // Response body bytes are appended verbatim (they are the replayable SSE).
  void RecordResponseBodyChunk(std::string_view bytes);

  void Flush();

  // Case-insensitive match on the header field name.
  [[nodiscard]] static bool IsCredentialHeader(std::string_view name) noexcept;

 private:
  explicit TraceRecorder(std::FILE* file) : file_(file) {}
  void WriteComment(std::string_view text);  // ": <text>\n"
  void WriteRaw(std::string_view bytes);

  std::FILE* file_{nullptr};
};

}  // namespace pike::ai
