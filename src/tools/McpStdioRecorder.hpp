#pragma once

#include "pike/support/Result.hpp"
#include "pike/support/UniqueFd.hpp"

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools {

// One recorded client->server frame exactly as the JSONL recording stores
// it. Member names mirror the wire keys ("ts", "msg") because the reader
// reflects over them.
//
// `ts` is milliseconds since the recording started: steady_clock-relative
// (reproducible within a run, never a wall-clock date) and for pacing and
// debugging only. `msg` is the frame byte-for-byte.
struct McpRecordedFrame {
  std::int64_t ts{-1};
  std::string msg{};
};

// Opt-in record/replay seam for the MCP stdio transport.
//
// McpStdioClient hands the recorder every complete client->server JSON-RPC
// frame on its way from the frame encoder to the child's stdin pipe (its
// AppendOutbound path, before any backpressure-driven partial write), and
// the recorder appends one JSONL line per message:
//   {"ts":<ms since Start>,"msg":"<frame>"}
// The frame is embedded as a JSON string without reinterpretation, so the
// recorded content is byte-faithful to what crossed the pipe; the recorder
// never parses or interprets the payload beyond that framing (framing is
// the client's job). The inbound direction needs no seam of its own:
// server->client frames already replay through McpFrameDecoder fixtures.
//
// Failure discipline: recording is diagnostics, never protocol. A path
// that cannot be opened, or a write that fails mid-session, permanently
// disables the recorder and the MCP session continues undisturbed; the
// first failure is kept as a structured sticky error (status()) because no
// error channel exists below the frontends. All I/O is blocking stdio on
// the reactor thread, matching TraceRecorder and McpConfig.
class McpStdioRecorder {
 public:
  McpStdioRecorder() = default;
  ~McpStdioRecorder();
  McpStdioRecorder(const McpStdioRecorder&) = delete;
  McpStdioRecorder& operator=(const McpStdioRecorder&) = delete;
  McpStdioRecorder(McpStdioRecorder&&) = delete;
  McpStdioRecorder& operator=(McpStdioRecorder&&) = delete;

  // Opens `path` truncated (one file is one session) and starts the
  // relative steady clock. A failure leaves the recorder disabled with the
  // sticky error set; the caller simply continues without recording.
  [[nodiscard]] pike::Status Start(const std::string& path);

  [[nodiscard]] bool active() const noexcept { return file_ != nullptr; }

  // Records one complete framed client->server message and flushes it, so
  // a hung or crashed session still leaves a complete recording on disk.
  // No-op while disabled; a write failure disables recording for good.
  void RecordFrame(std::string_view frame);

  // The first failure that stopped recording (open or write), or Ok().
  // Survives Stop(); cleared by the next successful Start().
  [[nodiscard]] pike::Status status() const;

  // Flushes and closes the recording. Idempotent.
  void Stop();

 private:
  void CaptureIoError(const char* operation, int err);

  pike::UniqueFile file_{};
  std::string path_{};
  std::chrono::steady_clock::time_point start_{};
  std::optional<pike::Error> error_{};
};

// Parses a JSONL recording (one {"ts":..,"msg":".."} object per line, blank
// lines tolerated) back into its frames, in order. The reader is production
// code on purpose: recordings replay through the same parser any consumer
// uses, the same discipline as the recorded .sse fixtures. It stays at the
// recording format level and never interprets a frame as JSON-RPC. A line
// that is not valid JSON, has a negative or missing "ts", or an empty or
// missing "msg" is kParseError.
[[nodiscard]] pike::Result<std::vector<McpRecordedFrame>> ReadMcpRecording(
    std::string_view jsonl_text);

}  // namespace pike::tools
