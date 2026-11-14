#include "pike/ai/TraceRecorder.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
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

void WriteAll(std::FILE* file, std::string_view bytes) {
  if (file == nullptr || bytes.empty()) {
    return;
  }
  std::fwrite(bytes.data(), 1, bytes.size(), file);
}

}  // namespace

TraceRecorder::~TraceRecorder() {
  if (file_ != nullptr) {
    std::fclose(file_);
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
  std::FILE* file = std::fopen(p.c_str(), "wb");
  if (file == nullptr) {
    const int err = errno;
    return Fail(ErrorCode::kIoError,
                std::string{"TraceRecorder: cannot open '"} + p +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  TraceRecorder recorder{file};
  recorder.WriteComment("PIKE_TRACE v1");
  return recorder;
}

bool TraceRecorder::IsCredentialHeader(const std::string_view name) noexcept {
  const std::string lower = LowerAscii(name);
  return lower == "authorization" || lower == "proxy-authorization" ||
         lower == "x-api-key";
}

void TraceRecorder::RecordRequest(
    const std::string_view method, const std::string_view url,
    const std::span<const pike::HttpHeader> headers,
    const std::string_view body) {
  WriteComment("PIKE_TRACE request " + std::string{method} + " " +
               std::string{url});
  for (const pike::HttpHeader& header : headers) {
    WriteComment("PIKE_TRACE request-header " + header.name + ": " +
                 (IsCredentialHeader(header.name)
                      ? std::string{kRedacted}
                      : header.value));
  }
  if (!body.empty()) {
    WriteComment("PIKE_TRACE request-body follows");
    // Each body line is framed as an SSE comment so the trace stays
    // replayable no matter what the payload contains.
    std::size_t pos = 0;
    while (pos <= body.size()) {
      const auto end = body.find('\n', pos);
      const std::string_view line =
          end == std::string_view::npos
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

void TraceRecorder::RecordResponseStart(const long http_status) {
  WriteComment("PIKE_TRACE response " + std::to_string(http_status));
}

void TraceRecorder::RecordResponseBodyChunk(const std::string_view bytes) {
  WriteRaw(bytes);
}

void TraceRecorder::Flush() {
  if (file_ != nullptr) {
    std::fflush(file_);
  }
}

void TraceRecorder::WriteComment(const std::string_view text) {
  if (file_ == nullptr) {
    return;
  }
  WriteAll(file_, ": ");
  WriteAll(file_, text);
  WriteAll(file_, "\n");
}

void TraceRecorder::WriteRaw(const std::string_view bytes) {
  WriteAll(file_, bytes);
}

}  // namespace pike::ai
