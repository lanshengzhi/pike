#include "pike/ai/TraceRecorder.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

namespace pike::ai {
namespace {

[[nodiscard]] std::string LowerAscii(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (const char c : in) {
    out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return out;
}

// Process-wide registry of trace paths held by live recorders. Leaked so
// recorders destroyed during static teardown never touch a dead container.
// Unsynchronized by design: all pike I/O runs on the single-threaded
// reactor (ADR 0001).
[[nodiscard]] std::set<std::string>& OpenTracePaths() {
  static auto* paths = new std::set<std::string>{};
  return *paths;
}

[[nodiscard]] bool ClaimTracePath(const std::string& path) {
  return OpenTracePaths().insert(path).second;
}

void ReleaseTracePath(const std::string& path) { OpenTracePaths().erase(path); }

}  // namespace

TraceRecorder::~TraceRecorder() { Close(); }

void TraceRecorder::Close() noexcept {
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
  if (!path_.empty()) {
    ReleaseTracePath(path_);
    path_.clear();
  }
}

Result<TraceRecorder> TraceRecorder::FromEnv(const std::string_view env_var) {
  const std::string key{env_var};
  const char* value = std::getenv(key.c_str());
  if (value == nullptr || *value == '\0') {
    return TraceRecorder{};  // disabled
  }
  return Open(value);
}

Result<TraceRecorder> TraceRecorder::Open(const std::string_view path) {
  const std::string p{path};
  // Claim before fopen: fopen("wb") truncates, so the exclusivity check
  // must happen first or a rejected open would still destroy the live
  // recorder's already-flushed bytes.
  if (!ClaimTracePath(p)) {
    return Fail(ErrorCode::kAlreadyExists,
                std::string{"TraceRecorder: trace path '"} + p +
                    "' is already held by a live recorder in this process");
  }
  std::FILE* file = std::fopen(p.c_str(), "wb");
  if (file == nullptr) {
    ReleaseTracePath(p);
    const int err = errno;
    return Fail(ErrorCode::kIoError,
                std::string{"TraceRecorder: cannot open '"} + p +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  TraceRecorder recorder{file, p};
  recorder.WriteComment("PIKE_TRACE v1");
  return recorder;
}

bool TraceRecorder::IsCredentialHeader(const std::string_view name) noexcept {
  const std::string lower = LowerAscii(name);
  // Cookie headers carry live session credentials in both directions
  // (Cookie/Cookie2 on requests, Set-Cookie/Set-Cookie2 on responses), so
  // they are redacted exactly like explicit credential headers.
  return lower == "authorization" || lower == "proxy-authorization" ||
         lower == "x-api-key" || lower == "cookie" || lower == "cookie2" ||
         lower == "set-cookie" || lower == "set-cookie2";
}

void TraceRecorder::RecordRequest(
    const std::string_view method, const std::string_view url,
    const std::span<const pike::HttpHeader> headers,
    const std::string_view body) {
  WriteComment("PIKE_TRACE request " + std::string{method} + " " +
               std::string{url});
  for (const pike::HttpHeader& header : headers) {
    WriteComment("PIKE_TRACE request-header " + header.name + ": " +
                 (IsCredentialHeader(header.name) ? std::string{kRedacted}
                                                  : header.value));
  }
  if (!body.empty()) {
    WriteComment("PIKE_TRACE request-body follows");
    // Each body line is framed as an SSE comment so the trace stays
    // replayable no matter what the payload contains.
    std::size_t pos = 0;
    while (pos <= body.size()) {
      const auto end = body.find('\n', pos);
      const std::string_view line = end == std::string_view::npos
                                        ? body.substr(pos)
                                        : body.substr(pos, end - pos);
      if (!line.empty() && line.back() == '\r') {
        WriteComment("PIKE_TRACE request-body | " +
                     std::string{line.substr(0, line.size() - 1)});
      } else {
        WriteComment("PIKE_TRACE request-body | " + std::string{line});
      }
      if (end == std::string_view::npos) {
        break;
      }
      pos = end + 1;
    }
  }
}

void TraceRecorder::RecordResponseStart(
    const long http_status, const std::span<const pike::HttpHeader> headers) {
  WriteComment("PIKE_TRACE response " + std::to_string(http_status));
  for (const pike::HttpHeader& header : headers) {
    WriteComment("PIKE_TRACE response-header " + header.name + ": " +
                 (IsCredentialHeader(header.name) ? std::string{kRedacted}
                                                  : header.value));
  }
}

void TraceRecorder::RecordResponseBodyChunk(const std::string_view bytes) {
  WriteRaw(bytes);
}

Status TraceRecorder::Flush() {
  if (file_ == nullptr) {
    return Ok();
  }
  if (error_.has_value()) {
    return std::unexpected(*error_);
  }
  if (std::fflush(file_) != 0) {
    CaptureIoError("flush");
    return std::unexpected(*error_);
  }
  return Ok();
}

Status TraceRecorder::status() const {
  if (error_.has_value()) {
    return std::unexpected(*error_);
  }
  return Ok();
}

void TraceRecorder::WriteComment(const std::string_view text) {
  if (file_ == nullptr) {
    return;
  }
  // Sanitize CR/LF so metadata (e.g. response header values from a hostile
  // peer) can never break out of the comment line and forge SSE frames in
  // the replayable stream.
  std::string sanitized{text};
  for (char& c : sanitized) {
    if (c == '\r' || c == '\n') {
      c = ' ';
    }
  }
  WriteAll(": ");
  WriteAll(sanitized);
  WriteAll("\n");
}

void TraceRecorder::WriteRaw(const std::string_view bytes) { WriteAll(bytes); }

void TraceRecorder::WriteAll(const std::string_view bytes) {
  if (file_ == nullptr || bytes.empty() || error_.has_value()) {
    return;
  }
  if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size()) {
    CaptureIoError("write");
  }
}

void TraceRecorder::CaptureIoError(const char* op) {
  if (error_.has_value()) {
    return;
  }
  const int err = errno != 0 ? errno : EIO;
  Error error = MakeError(ErrorCode::kIoError, std::string{"TraceRecorder: "} +
                                                   op + " failed on '" + path_ +
                                                   "': " + std::strerror(err));
  error.WithSysOrHttpCode(err);
  error_ = std::move(error);
}

}  // namespace pike::ai
