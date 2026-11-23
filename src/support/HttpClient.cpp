#include "pike/support/HttpClient.hpp"

#include "CurlDriver.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace pike {
namespace {

constexpr std::string_view kRedacted = "<redacted>";

[[nodiscard]] constexpr char LowerAsciiChar(char c) noexcept {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] std::string LowerAscii(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (const char c : in) {
    out.push_back(LowerAsciiChar(c));
  }
  return out;
}

[[nodiscard]] bool IsCredentialHeader(std::string_view name) noexcept {
  const std::string lower = LowerAscii(name);
  return lower == "authorization" || lower == "proxy-authorization" ||
         lower == "x-api-key" || lower == "cookie" || lower == "cookie2" ||
         lower == "set-cookie" || lower == "set-cookie2";
}

// Process-wide registry of trace paths held by live recorders. Leaked so
// recorders destroyed during static teardown never touch a dead container.
// Unsynchronized by design: all pike I/O runs on the single-threaded reactor.
[[nodiscard]] std::set<std::string>& OpenTracePaths() {
  static auto* paths = new std::set<std::string>{};
  return *paths;
}

[[nodiscard]] bool ClaimTracePath(const std::string& path) {
  return OpenTracePaths().insert(path).second;
}

void ReleaseTracePath(const std::string& path) { OpenTracePaths().erase(path); }

[[nodiscard]] std::string PerRequestTracePath(const std::string& base,
                                              std::uint64_t index) {
  return base + ".req" + std::to_string(index);
}

// Internal SSE-framed trace file writer owned by HttpClient.
class TraceFile {
 public:
  TraceFile() = default;
  ~TraceFile() { Close(); }
  TraceFile(const TraceFile&) = delete;
  TraceFile& operator=(const TraceFile&) = delete;
  TraceFile(TraceFile&& other) noexcept
      : file_(std::exchange(other.file_, nullptr)),
        path_(std::move(other.path_)),
        error_(std::move(other.error_)) {
    other.path_.clear();
    other.error_.reset();
  }
  TraceFile& operator=(TraceFile&& other) noexcept {
    if (this != &other) {
      Close();
      file_ = std::exchange(other.file_, nullptr);
      path_ = std::move(other.path_);
      error_ = std::move(other.error_);
      other.path_.clear();
      other.error_.reset();
    }
    return *this;
  }

  [[nodiscard]] static Result<TraceFile> Open(std::string_view path) {
    const std::string p{path};
    // Claim before fopen: fopen("wb") truncates, so the exclusivity check must
    // happen first or a rejected open would destroy the live recorder's bytes.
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
    TraceFile recorder{file, p};
    recorder.WriteComment("PIKE_TRACE v1");
    return recorder;
  }

  void RecordRequest(std::string_view method, std::string_view url,
                     std::span<const HttpHeader> headers,
                     std::string_view body) {
    WriteComment("PIKE_TRACE request " + std::string{method} + " " +
                 std::string{url});
    for (const HttpHeader& header : headers) {
      WriteComment("PIKE_TRACE request-header " + header.name + ": " +
                   (IsCredentialHeader(header.name) ? std::string{kRedacted}
                                                    : header.value));
    }
    if (!body.empty()) {
      WriteComment("PIKE_TRACE request-body follows");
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

  void RecordResponseStart(long http_status,
                           std::span<const HttpHeader> headers) {
    WriteComment("PIKE_TRACE response " + std::to_string(http_status));
    for (const HttpHeader& header : headers) {
      WriteComment("PIKE_TRACE response-header " + header.name + ": " +
                   (IsCredentialHeader(header.name) ? std::string{kRedacted}
                                                    : header.value));
    }
  }

  void RecordResponseBodyChunk(std::string_view bytes) { WriteAll(bytes); }

  [[nodiscard]] Status Flush() {
    if (file_ == nullptr) {
      return Ok();
    }
    if (error_.has_value()) {
      return std::unexpected(*error_);
    }
    if (std::fflush(file_) != 0) {
      CaptureIoError("flush");
      return status();
    }
    return Ok();
  }

  [[nodiscard]] Status status() const {
    if (error_.has_value()) {
      return std::unexpected(*error_);
    }
    return Ok();
  }

 private:
  TraceFile(std::FILE* file, std::string path)
      : file_(file), path_(std::move(path)) {}

  void Close() noexcept {
    if (file_ != nullptr) {
      std::fclose(file_);
      file_ = nullptr;
    }
    if (!path_.empty()) {
      ReleaseTracePath(path_);
      path_.clear();
    }
  }

  void WriteComment(std::string_view text) {
    if (file_ == nullptr) {
      return;
    }
    // Sanitize CR/LF so hostile metadata can never forge SSE frames.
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

  void WriteAll(std::string_view bytes) {
    if (file_ == nullptr || bytes.empty() || error_.has_value()) {
      return;
    }
    if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size()) {
      CaptureIoError("write");
    }
  }

  void CaptureIoError(const char* op) {
    if (error_.has_value()) {
      return;
    }
    const int err = errno != 0 ? errno : EIO;
    Error error =
        MakeError(ErrorCode::kIoError, std::string{"TraceRecorder: "} + op +
                                           " failed on '" + path_ +
                                           "': " + std::strerror(err));
    error.WithSysOrHttpCode(err);
    error_ = std::move(error);
  }

  std::FILE* file_{nullptr};
  std::string path_{};
  std::optional<Error> error_{};
};

}  // namespace

struct HttpClient::Impl {
  Impl(EventLoop& loop_ref, std::string path,
       std::shared_ptr<TraceFile> primary)
      : loop(loop_ref),
        trace_path(std::move(path)),
        trace_primary(std::move(primary)),
        driver(loop_ref) {}

  // Declaration order is a lifetime contract: trace state is declared before
  // `driver` so the driver destroys first and cancels in-flight transfers
  // while the wrapped on_complete callbacks still co-own their TraceFile.
  EventLoop& loop;
  std::string trace_path;
  std::shared_ptr<TraceFile> trace_primary;
  std::uint64_t next_trace_index{0};
  CurlDriver driver;
};

Result<HttpClient> HttpClient::Create(EventLoop& loop) {
  const char* env_value = std::getenv("PIKE_TRACE");
  const bool tracing = env_value != nullptr && *env_value != '\0';
  const std::string trace_path = tracing ? env_value : "";
  std::shared_ptr<TraceFile> primary;
  if (tracing) {
    PIKE_ASSIGN_OR_RETURN(TraceFile opened, TraceFile::Open(trace_path));
    primary = std::make_shared<TraceFile>(std::move(opened));
  }
  HttpClient client;
  client.impl_ = std::make_unique<Impl>(loop, trace_path, std::move(primary));
  return client;
}

HttpClient HttpClient::CreateUntraced(EventLoop& loop) {
  HttpClient client;
  client.impl_ = std::make_unique<Impl>(loop, std::string{}, nullptr);
  return client;
}

HttpClient::~HttpClient() = default;
HttpClient::HttpClient(HttpClient&& other) noexcept = default;
HttpClient& HttpClient::operator=(HttpClient&& other) noexcept = default;

Result<OpId> HttpClient::Start(HttpRequest request, Handlers handlers) {
  Impl& impl = *impl_;
  if (impl.trace_path.empty()) {
    return impl.driver.Start(std::move(request), std::move(handlers));
  }

  const std::uint64_t trace_index = impl.next_trace_index++;
  std::shared_ptr<TraceFile> trace = impl.trace_primary;
  if (trace_index > 0) {
    PIKE_ASSIGN_OR_RETURN(TraceFile opened, TraceFile::Open(PerRequestTracePath(
                                                impl.trace_path, trace_index)));
    trace = std::make_shared<TraceFile>(std::move(opened));
  }

  trace->RecordRequest(request.method, request.url,
                       std::span<const HttpHeader>(request.headers.data(),
                                                   request.headers.size()),
                       request.body);
  if (const auto st = trace->status(); !st.has_value()) {
    return std::unexpected(st.error());
  }

  Handlers wrapped;
  wrapped.on_headers = [trace, user = std::move(handlers.on_headers)](
                           long status,
                           std::span<const HttpHeader> headers) mutable {
    trace->RecordResponseStart(status, headers);
    if (user) {
      user(status, headers);
    }
  };
  wrapped.on_body = [trace, user = std::move(handlers.on_body)](
                        std::string_view chunk) mutable {
    trace->RecordResponseBodyChunk(chunk);
    if (user) {
      user(chunk);
    }
  };
  wrapped.on_complete = [trace, user = std::move(handlers.on_complete)](
                            OpId op, const HttpTransferResult& result) mutable {
    const auto flush_status = trace->Flush();
    if (!flush_status.has_value() && result.ok()) {
      HttpTransferResult trace_failed = result;
      trace_failed.error = flush_status.error();
      trace_failed.error.partial_output_emitted = result.bytes_received > 0;
      if (user) {
        user(op, trace_failed);
      }
      return;
    }
    if (user) {
      user(op, result);
    }
  };
  return impl.driver.Start(std::move(request), std::move(wrapped));
}

bool HttpClient::Cancel(OpId op) noexcept { return impl_->driver.Cancel(op); }

std::size_t HttpClient::InFlightCount() const noexcept {
  return impl_->driver.InFlightCount();
}

Result<OpId> HttpClient::StartBuffered(HttpRequest request,
                                       std::size_t max_response_bytes,
                                       BufferedCallback on_complete) {
  struct BufferedState {
    HttpResponse response{};
    std::size_t max_bytes{0};
    BufferedCallback on_complete{};
  };
  auto state = std::make_shared<BufferedState>();
  state->max_bytes = max_response_bytes;
  state->on_complete = std::move(on_complete);

  Handlers handlers;
  handlers.on_headers = [state](long, std::span<const HttpHeader> headers) {
    state->response.headers.assign(headers.begin(), headers.end());
  };
  handlers.on_body = [state](std::string_view chunk) {
    if (state->max_bytes == 0) {
      state->response.body.append(chunk);
      return;
    }
    if (state->response.truncated) {
      return;
    }
    const std::size_t remaining =
        state->response.body.size() < state->max_bytes
            ? state->max_bytes - state->response.body.size()
            : 0;
    if (chunk.size() > remaining) {
      state->response.truncated = true;
      state->response.body.append(chunk.substr(0, remaining));
      return;
    }
    state->response.body.append(chunk);
  };
  handlers.on_complete = [state](OpId, const HttpTransferResult& result) {
    state->response.http_status = result.http_status;
    auto cb = std::move(state->on_complete);
    if (!cb) {
      return;
    }
    if (result.error.code != ErrorCode::kUnknown) {
      cb(std::unexpected(result.error));
      return;
    }
    cb(std::move(state->response));
  };
  return Start(std::move(request), std::move(handlers));
}

Result<HttpResponse> HttpClient::Send(HttpRequest request,
                                      std::size_t max_response_bytes) {
  const std::chrono::milliseconds timeout =
      request.total_timeout > std::chrono::milliseconds::zero()
          ? request.total_timeout
          : std::chrono::seconds{60};
  const std::string target_url = request.url;

  std::optional<Result<HttpResponse>> outcome{};
  PIKE_ASSIGN_OR_RETURN(const OpId op,
                        StartBuffered(std::move(request), max_response_bytes,
                                      [&outcome](Result<HttpResponse> result) {
                                        outcome = std::move(result);
                                      }));
  const Status pumped = impl_->loop.RunUntil(
      op, EventLoop::Now() + timeout + std::chrono::seconds{1});
  if (!outcome.has_value()) {
    (void)Cancel(op);
    if (!pumped.has_value() && pumped.error().code != ErrorCode::kTimeout) {
      return std::unexpected(pumped.error());
    }
    return Fail(ErrorCode::kTimeout,
                "HTTP request to '" + target_url + "' did not respond in time");
  }
  return std::move(*outcome);
}

bool HttpClient::Tracing() const noexcept {
  return impl_->trace_primary != nullptr;
}

std::optional<std::string_view> FindHttpHeader(
    std::span<const HttpHeader> headers, std::string_view name) noexcept {
  for (const HttpHeader& header : headers) {
    if (header.name.size() != name.size()) {
      continue;
    }
    bool equal = true;
    for (std::size_t i = 0; i < name.size(); ++i) {
      if (LowerAsciiChar(header.name[i]) != LowerAsciiChar(name[i])) {
        equal = false;
        break;
      }
    }
    if (equal) {
      return header.value;
    }
  }
  return std::nullopt;
}

}  // namespace pike
