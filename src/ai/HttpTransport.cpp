#include "pike/ai/HttpTransport.hpp"

#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace pike::ai {

struct HttpTransport::Impl {
  Impl(EventLoop& loop_ref, TraceRecorder recorder)
      : trace(std::move(recorder)), driver(loop_ref) {}

  // Declaration order is a lifetime contract: the recorder is declared
  // before the driver so the driver is destroyed first -- its destructor
  // cancels in-flight transfers, and those on_complete callbacks (wrapped
  // below) still touch `trace` for the final flush.
  TraceRecorder trace;
  CurlDriver driver;
};

Result<HttpTransport> HttpTransport::Create(EventLoop& loop) {
  PIKE_ASSIGN_OR_RETURN(TraceRecorder trace, TraceRecorder::FromEnv());
  HttpTransport transport;
  transport.impl_ = std::make_unique<Impl>(loop, std::move(trace));
  return transport;
}

HttpTransport::~HttpTransport() = default;
HttpTransport::HttpTransport(HttpTransport&& other) noexcept = default;
HttpTransport& HttpTransport::operator=(HttpTransport&& other) noexcept =
    default;

Result<OpId> HttpTransport::Start(HttpRequest request, Handlers handlers) {
  Impl& impl = *impl_;
  if (!impl.trace.enabled()) {
    return impl.driver.Start(std::move(request), std::move(handlers));
  }

  impl.trace.RecordRequest(
      request.method, request.url,
      std::span<const pike::HttpHeader>(request.headers.data(),
                                        request.headers.size()),
      request.body);

  // Wrap the caller's handlers so the trace observes the wire stream before
  // user processing and is flushed at the terminal outcome; user callbacks
  // keep their original ordering guarantees.
  TraceRecorder* trace = &impl.trace;
  Handlers wrapped;
  wrapped.on_headers =
      [trace, user = std::move(handlers.on_headers)](
          long status, std::span<const pike::HttpHeader> headers) mutable {
        trace->RecordResponseStart(status);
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
        trace->Flush();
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

bool HttpTransport::Tracing() const noexcept { return impl_->trace.enabled(); }

}  // namespace pike::ai
