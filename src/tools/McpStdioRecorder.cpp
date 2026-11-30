#include "McpStdioRecorder.hpp"

#include "ToolWireSchemas.hpp"

#include <glaze/glaze.hpp>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <format>
#include <string>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr glz::opts kJsonOpts{.error_on_unknown_keys = false};

}  // namespace

McpStdioRecorder::~McpStdioRecorder() { Stop(); }

pike::Status McpStdioRecorder::Start(const std::string& path) {
  Stop();
  path_ = path;
  error_.reset();
  pike::UniqueFile file = pike::OpenFile(path.c_str(), "wb");
  if (file == nullptr) {
    CaptureIoError("open", errno != 0 ? errno : EIO);
    if (error_.has_value()) {
      return std::unexpected(*error_);
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot open MCP stdio recording '" + path + "'");
  }
  file_ = std::move(file);
  start_ = std::chrono::steady_clock::now();
  return pike::Ok();
}

void McpStdioRecorder::RecordFrame(std::string_view frame) {
  if (file_ == nullptr || frame.empty()) {
    return;  // Disabled (default), degraded, or nothing to record.
  }
  const auto elapsed = std::chrono::steady_clock::now() - start_;
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
  std::string line;
  line.reserve(frame.size() + 32);
  line +=
      "{\"ts\":" + std::to_string(static_cast<std::int64_t>(ms)) + ",\"msg\":";
  detail::AppendJsonEscaped(line, frame);
  line += "}\n";
  if (std::fwrite(line.data(), 1, line.size(), file_.get()) != line.size() ||
      std::fflush(file_.get()) != 0) {
    CaptureIoError("write", errno != 0 ? errno : EIO);
  }
}

pike::Status McpStdioRecorder::status() const {
  if (error_.has_value()) {
    return std::unexpected(*error_);
  }
  return pike::Ok();
}

void McpStdioRecorder::Stop() {
  if (file_ != nullptr) {
    // Best effort: a mid-stream failure is already sticky, and teardown
    // after a healthy session owes nothing further.
    (void)std::fflush(file_.get());
    file_.reset();
  }
  path_.clear();
}

void McpStdioRecorder::CaptureIoError(const char* operation, int err) {
  // Degrade: stop recording entirely rather than drop lines silently.
  file_.reset();
  if (error_.has_value()) {
    return;
  }
  pike::Error error =
      pike::MakeError(pike::ErrorCode::kIoError,
                      std::string{"McpStdioRecorder: "} + operation +
                          " failed on '" + path_ + "': " + std::strerror(err));
  error.WithSysOrHttpCode(err);
  error_ = std::move(error);
  path_.clear();
}

pike::Result<std::vector<McpRecordedFrame>> ReadMcpRecording(
    std::string_view jsonl_text) {
  std::vector<McpRecordedFrame> frames;
  std::size_t line_start = 0;
  std::size_t line_number = 0;
  while (line_start < jsonl_text.size()) {
    const std::size_t newline = jsonl_text.find('\n', line_start);
    const std::string_view line =
        newline == std::string_view::npos
            ? jsonl_text.substr(line_start)
            : jsonl_text.substr(line_start, newline - line_start);
    ++line_number;
    if (!line.empty()) {
      McpRecordedFrame frame;
      if (const auto ec = glz::read<kJsonOpts>(frame, line); ec) {
        return pike::Fail(
            pike::ErrorCode::kParseError,
            std::format("MCP recording line {} is not valid JSON: {}",
                        line_number, glz::format_error(ec, line)));
      }
      // The defaults double as validation sentinels: a missing member
      // keeps its sentinel value instead of silently passing as a frame.
      if (frame.ts < 0) {
        return pike::Fail(pike::ErrorCode::kParseError,
                          std::format("MCP recording line {} has a negative "
                                      "or missing \"ts\"",
                                      line_number));
      }
      if (frame.msg.empty()) {
        return pike::Fail(pike::ErrorCode::kParseError,
                          std::format("MCP recording line {} has an empty or "
                                      "missing \"msg\"",
                                      line_number));
      }
      frames.push_back(std::move(frame));
    }
    if (newline == std::string_view::npos) {
      break;
    }
    line_start = newline + 1;
  }
  return frames;
}

}  // namespace pike::tools
