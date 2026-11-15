#include "pike/ai/HttpTransport.hpp"

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace pike::ai {
namespace {

// Deterministic per-request trace file naming: request 0 (the first started
// on this transport) reuses the PIKE_TRACE <path> itself; request N >= 1
// gets the sibling "<path>.reqN".
[[nodiscard]] std::string PerRequestTracePath(const std::string& base,
                                              std::uint64_t index) {
  return base + ".req" + std::to_string(index);
}

}  // namespace

struct HttpTransport::Impl {
  Impl(EventLoop& loop_ref, std::string trace_path,
       std::shared_ptr<TraceRecorder> primary)
      : trace_path(std::move(trace_path)),
        trace_primary(std::move(primary)),
        driver(loop_ref) {}

  // Declaration order is a lifetime contract: the trace state is declared
  // before the driver so the driver is destroyed first -- its destructor
  // cancels in-flight transfers, and those on_complete callbacks (wrapped
  // below) flush through per-request recorders they co-own via the handler
  // closures.
  std::string trace_path;                        // empty -> tracing disabled
  std::shared_ptr<TraceRecorder> trace_primary;  // request 0's recorder
  std::uint64_t next_trace_index{0};
  CurlDriver driver;
};

Result<HttpTransport> HttpTransport::Create(EventLoop& loop) {
  const char* env_value = std::getenv("PIKE_TRACE");
  const bool tracing = env_value != nullptr && *env_value != '\0';
  const std::string trace_path = tracing ? env_value : "";
  std::shared_ptr<TraceRecorder> primary;
  if (tracing) {
    // Open request 0's file eagerly so a set-but-unwritable PIKE_TRACE fails
    // Create() with kIoError instead of dropping traces silently.
    PIKE_ASSIGN_OR_RETURN(TraceRecorder opened,
                          TraceRecorder::Open(trace_path));
    primary = std::make_shared<TraceRecorder>(std::move(opened));
  }
  HttpTransport transport;
  transport.impl_ =
      std::make_unique<Impl>(loop, trace_path, std::move(primary));
  return transport;
}

HttpTransport::~HttpTransport() = default;
HttpTransport::HttpTransport(HttpTransport&& other) noexcept = default;
HttpTransport& HttpTransport::operator=(HttpTransport&& other) noexcept =
    default;

Result<OpId> HttpTransport::Start(HttpRequest request, Handlers handlers) {
  Impl& impl = *impl_;
  if (impl.trace_path.empty()) {
    return impl.driver.Start(std::move(request), std::move(handlers));
  }

  // Assign each traced request its own file in start order (the reactor is
  // single-threaded, so numbering is deterministic): request 0 -> <path>,
  // request N -> <path>.reqN. Concurrent response streams therefore never
  // interleave into one non-replayable file; every per-request file replays
  // standalone through PIKE_MOCK_SSE.
  const std::uint64_t trace_index = impl.next_trace_index++;
  std::shared_ptr<TraceRecorder> trace = impl.trace_primary;
  if (trace_index > 0) {
    PIKE_ASSIGN_OR_RETURN(
        TraceRecorder opened,
        TraceRecorder::Open(PerRequestTracePath(impl.trace_path, trace_index)));
    trace = std::make_shared<TraceRecorder>(std::move(opened));
  }

  trace->RecordRequest(
      request.method, request.url,
      std::span<const pike::HttpHeader>(request.headers.data(),
                                        request.headers.size()),
      request.body);
  // Fail fast: if the request metadata could not be written the trace is
  // already broken, so propagate the kIoError instead of running a
  // transfer whose recording is known to be truncated.
  if (const auto st = trace->status(); !st.has_value()) {
    return std::unexpected(st.error());
  }

  // Wrap the caller's handlers so the trace observes the wire stream before
  // user processing and is flushed at the terminal outcome; user callbacks
  // keep their original ordering guarantees. The closures co-own the
  // recorder so it lives until the last callback runs (a cancelled
  // transfer's on_complete may fire during driver destruction).
  Handlers wrapped;
  wrapped.on_headers =
      [trace, user = std::move(handlers.on_headers)](
          long status, std::span<const pike::HttpHeader> headers) mutable {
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
  wrapped.on_complete =
      [trace, user = std::move(handlers.on_complete)](
          OpId op, const pike::HttpTransferResult& result) mutable {
        // Flush the trace at the terminal outcome. A trace write/flush
        // failure turns an otherwise-successful transfer into a kIoError
        // terminal outcome: a silently truncated fixture would poison
        // every later offline replay, so the failure must surface here.
        // A transfer that failed on its own keeps its own error.
        const auto flush_status = trace->Flush();
        if (!flush_status.has_value() && result.ok()) {
          pike::HttpTransferResult trace_failed = result;
          trace_failed.error = flush_status.error();
          trace_failed.error.partial_output_emitted =
              result.bytes_received > 0;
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

bool HttpTransport::Cancel(OpId op) noexcept { return impl_->driver.Cancel(op); }

std::size_t HttpTransport::InFlightCount() const noexcept {
  return impl_->driver.InFlightCount();
}

bool HttpTransport::Tracing() const noexcept {
  return impl_->trace_primary != nullptr;
}

}  // namespace pike::ai
